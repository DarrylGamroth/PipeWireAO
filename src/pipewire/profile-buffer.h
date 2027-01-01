/* SPDX-License-Identifier: MIT */
#ifndef PW_PROFILE_BUFFER_H
#define PW_PROFILE_BUFFER_H

#include <spa/param/profiler.h>
#include <spa/node/event.h>
#include <spa/pod/builder.h>

struct pw_profile_source {
	struct pw_loop *loop;
	struct spa_source *timer;
	struct pw_impl_node **node;
	const uint64_t *words;
	uint64_t *paused;
	uint64_t cursor;
	uint64_t pending_ticks;
	size_t header;
	uint64_t pod[SPA_PROFILER_TIMING_MAX_BYTES / 8 + 8];
};

/* Main loop only. The data thread never calls the protocol or waits for
 * a subscriber. Leave room for one unpublished invocation on wrap. */
static void profile_flush(void *data, uint64_t expirations)
{
	struct pw_profile_source *s = data;
	struct pw_impl_node *node = *s->node;
	const uint64_t *words = s->words;
	const uint64_t safe = SPA_PROFILER_TIMING_SLOTS - 67 -
			(words[0] == SPA_PROFILER_TIMING_FGN ? SPA_PROFILER_FGN_GPU_RECORDS : 0);
	uint64_t end = __atomic_load_n(words + 3, __ATOMIC_ACQUIRE);
	uint64_t first = s->cursor, count, *out;
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(s->pod, sizeof(s->pod));
	struct spa_pod_frame f;

	if (words[0] == SPA_PROFILER_TIMING_LATENCY) {
		uint64_t revision, used = s->header;
		if (!node || !node->rt.target.activation ||
				!pw_node_activation_has_flag(node->rt.target.activation, PW_NODE_ACTIVATION_FLAG_LATENCY))
			return;
		revision = __atomic_load_n(words + 1, __ATOMIC_ACQUIRE);
		if (!revision || (revision & 1))
			return;
		if (used == SPA_PROFILER_LATENCY_HDR_WORDS) {
			used = __atomic_load_n(words + SPA_PROFILER_LATENCY_EXTENDED_WORDS, __ATOMIC_ACQUIRE);
			if (used <= SPA_PROFILER_LATENCY_EXTENDED_WORDS || used > s->header)
				return;
		}
		spa_pod_builder_push_object(&b, &f, SPA_TYPE_EVENT_Node, SPA_NODE_EVENT_User);
		spa_pod_builder_prop(&b, SPA_EVENT_NODE_profile, 0);
		out = spa_pod_builder_reserve_bytes(&b, used * 8);
		if (!out)
			return;
		for (size_t i = 0; i < used; i++)
			out[i] = __atomic_load_n(words + i, __ATOMIC_ACQUIRE);
		if (__atomic_load_n(words + 1, __ATOMIC_ACQUIRE) == revision)
			pw_impl_node_emit_event(node, (struct spa_event *)spa_pod_builder_pop(&b, &f));
		return;
	}
	bool enabled = node && node->rt.target.activation &&
			pw_node_activation_has_flag(node->rt.target.activation, PW_NODE_ACTIVATION_FLAG_TIMING);
	if (__atomic_load_n(s->paused, __ATOMIC_RELAXED) != !enabled)
		__atomic_store_n(s->paused, !enabled, __ATOMIC_RELAXED);
	if (!enabled || end == first) {
		s->cursor = end;
		s->pending_ticks = 0;
		return;
	}
	/* Keep polling the subscription every 10 ms, but amortize protocol
	 * wakeups over one display interval. Flush early at half a packet
	 * and drain any backlog on consecutive ticks. */
	const uint64_t batch_ticks = 20;
	const size_t capacity = (SPA_PROFILER_TIMING_MAX_BYTES / 8 - s->header) / 5;
	s->pending_ticks += expirations;
	if (s->pending_ticks < batch_ticks && end - first < capacity / 2)
		return;
	if (end - first > safe)
		first = end - safe;
	count = SPA_MIN(end - first, capacity);
	if (first + count < end && words[0] != SPA_PROFILER_TIMING_WFS) {
		/* Never split a captured replay from its children. */
		const uint64_t *records = words + SPA_PROFILER_TIMING_HEADER;
		uint64_t next = __atomic_load_n(records + (first + count) % SPA_PROFILER_TIMING_SLOTS * 5,
				__ATOMIC_ACQUIRE);
		while (count > 0 && next == __atomic_load_n(records +
				(first + count - 1) % SPA_PROFILER_TIMING_SLOTS * 5, __ATOMIC_ACQUIRE))
			count--;
		if (!count) {
			s->cursor = end;
			return;
		}
	}
	spa_pod_builder_push_object(&b, &f, SPA_TYPE_EVENT_Node, SPA_NODE_EVENT_User);
	spa_pod_builder_prop(&b, SPA_EVENT_NODE_profile, 0);
	out = spa_pod_builder_reserve_bytes(&b, (s->header + count * 5) * 8);
	if (!out)
		return;
	out[0] = words[0];
	out[2] = words[2];
	out[1] = first;
	out[3] = first + count;
	memcpy(out + 4, words + 4, (s->header - 4) * 8);
	for (uint64_t i = 0; i < count; i++) {
		const uint64_t *record = words + SPA_PROFILER_TIMING_HEADER +
				(first + i) % SPA_PROFILER_TIMING_SLOTS * 5;
		for (size_t j = 0; j < 5; j++)
			out[s->header + i * 5 + j] = __atomic_load_n(record + j, __ATOMIC_ACQUIRE);
	}
	if (__atomic_load_n(words + 3, __ATOMIC_ACQUIRE) - first > safe)
		return;
	s->cursor = first + count;
	s->pending_ticks = s->cursor < end ? batch_ticks : 0;
	pw_impl_node_emit_event(node, (struct spa_event *)spa_pod_builder_pop(&b, &f));
}

static void profile_source_clear(struct pw_profile_source **slot)
{
	struct pw_profile_source *s = *slot;
	if (s) {
		pw_loop_destroy_source(s->loop, s->timer);
		if (s->paused)
			__atomic_store_n(s->paused, 1, __ATOMIC_RELAXED);
		free(s);
		*slot = NULL;
	}
}

static int profile_source_set(struct pw_profile_source **slot, struct pw_loop *loop,
		struct pw_impl_node **node, const uint64_t *words, size_t n_words, uint64_t *paused)
{
	struct timespec interval = { .tv_nsec = 10000000 };
	struct pw_profile_source *s;
	int res;

	if (!words && !n_words) {
		profile_source_clear(slot);
		return 0;
	}
	if (!paused && words &&
			(n_words == SPA_PROFILER_LATENCY_WORDS || n_words == SPA_PROFILER_LATENCY_EXTENDED_WORDS ||
				n_words == SPA_PROFILER_LATENCY_HDR_WORDS) &&
			words[0] == SPA_PROFILER_TIMING_LATENCY && words[2])
		interval.tv_nsec = 200000000;
	else if (!paused || !words || n_words != SPA_PROFILER_TIMING_WORDS ||
			words[0] < SPA_PROFILER_TIMING_WFS || words[0] > SPA_PROFILER_TIMING_JULIA ||
			!words[2] || (words[0] != SPA_PROFILER_TIMING_WFS && words[2] > 64))
		return -EINVAL;
	if ((s = calloc(1, sizeof(*s))) == NULL)
		return -ENOMEM;
	s->loop = loop;
	s->node = node;
	s->words = words;
	s->header = !paused ? n_words : 20 + (words[0] == SPA_PROFILER_TIMING_FGN ||
			words[0] == SPA_PROFILER_TIMING_JULIA ? words[2] * 16 : 0);
	if (!(s->timer = pw_loop_add_timer(loop, profile_flush, s))) {
		free(s);
		return -errno;
	}
	if ((res = pw_loop_update_timer(loop, s->timer, &interval, &interval, false)) < 0) {
		profile_source_clear(&s);
		return res;
	}
	profile_source_clear(slot);
	s->paused = paused;
	if (paused)
		__atomic_store_n(paused, 1, __ATOMIC_RELAXED);
	*slot = s;
	return 0;
}
#endif
