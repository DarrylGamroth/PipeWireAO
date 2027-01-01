/* SPDX-License-Identifier: MIT */
#pragma once

#include <pipewire/thread-loop.h>
#include <spa/param/profiler.h>

struct pw_stage_monitor;
#ifdef HAVE_HDR_HISTOGRAM
#include <hdr/hdr_histogram.h>
#include <hdr/hdr_writer_reader_phaser.h>

#define STAGE_LIMIT_NS INT64_C(10000000000)
/* Controller callback, scheduling delay, fused call, then named algorithms. */
#define STAGE_SERIES 67

struct stage_interval {
	struct hdr_histogram *hist;
	uint64_t overflow;
};

struct stage_summary {
	struct hdr_histogram *total;
	uint64_t result[SPA_PROFILER_HISTOGRAM_WORDS];
};

struct pw_stage_monitor {
	struct pw_loop *main;
	struct pw_impl_node **node;
	struct pw_thread_loop *worker;
	struct spa_source *event, *timer;
	struct hdr_writer_reader_phaser phaser;
	unsigned count;
	_Atomic bool pending;
	struct stage_interval * _Atomic active;
	struct stage_interval *spare;
	struct stage_interval banks[2][STAGE_SERIES];
	struct stage_summary summaries[STAGE_SERIES];
};

static inline void stage_value(struct stage_interval *s, uint64_t ns)
{
	if (ns > STAGE_LIMIT_NS || !hdr_record_value(s->hist, ns))
		s->overflow++;
}

/* A single data loop writes one complete invocation under one HDR phaser.
 * Only the reader can block. Do not count the empty feedback activation. */
static inline void monitor_record(struct pw_stage_monitor *m, uint64_t *words,
		uint64_t start, uint64_t stop)
{
	uint64_t *duration = words + SPA_PROFILER_STAGE_WORDS;
	uint64_t *times = words + SPA_PROFILER_TIMING_WORDS;
	unsigned i;
	for (i = 0; i < m->count - 2 && duration[i] == 0; i++);
	if (i == m->count - 2)
		return;
	int64_t epoch = hdr_phaser_writer_enter(&m->phaser);
	struct stage_interval *bank = atomic_load_explicit(&m->active, memory_order_seq_cst);
	if (start && stop >= start)
		stage_value(&bank[0], stop - start);
	if (times[0] && times[1] >= times[0])
		stage_value(&bank[1], times[1] - times[0]);
	for (; i < m->count - 2; i++) {
		if (duration[i]) {
			stage_value(&bank[i + 2], duration[i] - 1);
			duration[i] = 0;
		}
	}
	hdr_phaser_writer_exit(&m->phaser, epoch);
}

static void monitor_publish(void *data, uint64_t count)
{
	struct pw_stage_monitor *m = data;
	struct pw_impl_node *node = *m->node;
	if (!atomic_load_explicit(&m->pending, memory_order_acquire))
		return;
	if (node && node->rt.target.activation && pw_node_activation_has_flag(
			node->rt.target.activation, PW_NODE_ACTIVATION_FLAG_LATENCY)) {
		for (unsigned i = 0; i < m->count; i++) {
			uint64_t *result = m->summaries[i].result;
			uint64_t pod[SPA_PROFILER_HISTOGRAM_WORDS + 8];
			struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof(pod));
			struct spa_pod_frame f;
			if (!result[4] && !result[9])
				continue;
			spa_pod_builder_push_object(&b, &f, SPA_TYPE_EVENT_Node, SPA_NODE_EVENT_User);
			spa_pod_builder_prop(&b, SPA_EVENT_NODE_profile, 0);
			spa_pod_builder_bytes(&b, result, sizeof(m->summaries[i].result));
			pw_impl_node_emit_event(node, (struct spa_event *)spa_pod_builder_pop(&b, &f));
		}
	}
	atomic_store_explicit(&m->pending, false, memory_order_release);
}

/* hdr_add and the recorded iterator both walk up from zero. Locate the
 * first populated HDR bucket once, then merge and plot in the same pass. */
static void merge_stage_interval(struct stage_summary *summary, const struct hdr_histogram *interval)
{
	int64_t minimum = hdr_min(interval);
	int64_t remaining = interval->total_count;
	int32_t first = 0, end = interval->counts_len;
	while (first < end) {
		int32_t mid = first + (end - first) / 2;
		if (hdr_value_at_index(interval, mid) < minimum)
			first = mid + 1;
		else
			end = mid;
	}
	for (int32_t i = first; remaining && i < interval->counts_len; i++) {
		int64_t n = hdr_count_at_index(interval, i);
		if (!n)
			continue;
		remaining -= n;
		int64_t value = hdr_value_at_index(interval, i);
		if (!hdr_record_values(summary->total, value, n)) {
			summary->result[9] += n;
			continue;
		}
		unsigned bin = (unsigned)(8 * log2(SPA_MAX(INT64_C(1), value)));
		summary->result[42 + SPA_MIN(bin, 265u)] += n;
	}
}

static void monitor_collect(void *data, uint64_t count)
{
	struct pw_stage_monitor *m = data;
	/* A slow main loop delays collection, never the writer. */
	if (atomic_load_explicit(&m->pending, memory_order_acquire))
		return;
	hdr_phaser_reader_lock(&m->phaser);
	m->spare = atomic_exchange_explicit(&m->active, m->spare, memory_order_seq_cst);
	hdr_phaser_flip_phase(&m->phaser, 0);
	hdr_phaser_reader_unlock(&m->phaser);
	for (unsigned i = 0; i < m->count; i++) {
		struct stage_interval *s = &m->spare[i];
		struct hdr_histogram *h = m->summaries[i].total;
		uint64_t *out = m->summaries[i].result;
		out[9] += s->overflow;
		s->overflow = 0;
		if (!s->hist->total_count)
			continue;
		out[8] = SPA_MAX(out[8], (uint64_t)s->hist->max_value);
		merge_stage_interval(&m->summaries[i], s->hist);
		hdr_reset(s->hist);
		out[4] = h->total_count;
		const double ranks[] = { 50, 99, 99.9 };
		int64_t values[3];
		hdr_value_at_percentiles(h, ranks, values, 3);
		for (unsigned j = 0; j < 3; j++)
			out[5 + j] = SPA_MIN((uint64_t)values[j], out[8]);
	}
	atomic_store_explicit(&m->pending, true, memory_order_release);
	if (pw_loop_signal_event(m->main, m->event) < 0)
		atomic_store_explicit(&m->pending, false, memory_order_release);
}

static void monitor_free(struct pw_stage_monitor *m)
{
	if (!m)
		return;
	if (m->worker) {
		pw_thread_loop_stop(m->worker);
		if (m->timer)
			pw_loop_destroy_source(pw_thread_loop_get_loop(m->worker), m->timer);
		pw_thread_loop_destroy(m->worker);
	}
	if (m->event)
		pw_loop_destroy_source(m->main, m->event);
	for (unsigned i = 0; i < m->count; i++) {
		for (unsigned b = 0; b < 2; b++)
			if (m->banks[b][i].hist)
				hdr_close(m->banks[b][i].hist);
		if (m->summaries[i].total)
			hdr_close(m->summaries[i].total);
	}
	hdr_writer_reader_phaser_destroy(&m->phaser);
	free(m);
}

static int monitor_new(struct pw_stage_monitor **slot, struct pw_loop *main,
		struct pw_impl_node **node, const uint64_t *words)
{
	static const char *names[] = { "Controller processing", "Scheduling delay", "Fused group" };
	struct timespec period = { .tv_nsec = SPA_NSEC_PER_SEC / 2 };
	struct pw_stage_monitor *m = calloc(1, sizeof(*m));
	if (!m)
		return -ENOMEM;
	if (hdr_writer_reader_phaser_init(&m->phaser)) {
		free(m);
		return -ENOMEM;
	}
	m->main = main;
	m->node = node;
	m->count = words[2] + 3;
	atomic_init(&m->pending, false);
	atomic_init(&m->active, m->banks[0]);
	m->spare = m->banks[1];
	for (unsigned i = 0; i < m->count; i++) {
		uint64_t *out = m->summaries[i].result;
		for (unsigned b = 0; b < 2; b++) {
			struct hdr_histogram **h = &m->banks[b][i].hist;
			if (hdr_init(1, STAGE_LIMIT_NS, 3, h))
				goto fail;
			hdr_reset(*h);
		}
		if (hdr_init(1, STAGE_LIMIT_NS, 3, &m->summaries[i].total))
			goto fail;
		out[0] = SPA_PROFILER_TIMING_HISTOGRAM;
		out[1] = words[0];
		out[2] = i;
		out[3] = m->count;
		memcpy(out + 10, words + 4, 128);
		if (i < 3)
			strcpy((char *)(out + 26), names[i]);
		else
			memcpy(out + 26, words + 20 + (i - 3) * 16, 128);
	}
	m->event = pw_loop_add_event(main, monitor_publish, m);
	m->worker = pw_thread_loop_new("pw-histogram", NULL);
	if (!m->event || !m->worker)
		goto fail;
	struct pw_loop *loop = pw_thread_loop_get_loop(m->worker);
	m->timer = pw_loop_add_timer(loop, monitor_collect, m);
	if (!m->timer || pw_loop_update_timer(loop, m->timer, &period, &period, false) < 0 ||
			pw_thread_loop_start(m->worker) < 0)
		goto fail;
	*slot = m;
	return 0;
fail:
	monitor_free(m);
	return -ENOMEM;
}
#else
static inline void monitor_free(struct pw_stage_monitor *m) {}
static inline void monitor_record(struct pw_stage_monitor *m, uint64_t *words,
		uint64_t start, uint64_t stop) {}
static inline int monitor_new(struct pw_stage_monitor **slot, struct pw_loop *main,
		struct pw_impl_node **node, const uint64_t *words) { return -ENOTSUP; }
#endif
