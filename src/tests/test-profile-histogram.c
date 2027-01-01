/* SPDX-License-Identifier: MIT */
#include <math.h>
#include <stdatomic.h>
#include <pipewire/private.h>
#include <pipewire/profile-histogram.h>

/* Compare each published interval with a single uninterrupted recorder. */
static void check_intervals(struct pw_stage_monitor *m, uint64_t *words)
{
	static const uint64_t examples[][6] = {
		{ 200001, 200001, 200002, 200004, 200015, 200075 },
		{ 0, 1, 1023, 1024, 2047, 2048 },
		{ 3, 65535, 65536, 999999, STAGE_LIMIT_NS, STAGE_LIMIT_NS + 1 },
		{ STAGE_LIMIT_NS, STAGE_LIMIT_NS, STAGE_LIMIT_NS, STAGE_LIMIT_NS, STAGE_LIMIT_NS, STAGE_LIMIT_NS },
	};
	struct hdr_histogram *reference;
	uint64_t overflow = 0;
	spa_assert_se(hdr_init(1, STAGE_LIMIT_NS, 3, &reference) == 0);
	for (unsigned round = 0; round < 12; round++) {
		const uint64_t *values = examples[round % SPA_N_ELEMENTS(examples)];
		uint64_t bins[266] = { 0 };
		struct hdr_iter iter;
		for (unsigned j = 0; j < 100; j++) {
			uint64_t ns = values[j % SPA_N_ELEMENTS(examples[0])];
			words[SPA_PROFILER_STAGE_WORDS] = ns + 1;
			monitor_record(m, words, 0, 0);
			if (ns <= STAGE_LIMIT_NS)
				spa_assert_se(hdr_record_value(reference, ns));
			else
				overflow++;
		}
		monitor_collect(m, 1);
		uint64_t *out = m->summaries[2].result;
		spa_assert_se(out[4] == (uint64_t)reference->total_count && out[9] == overflow);
		spa_assert_se(out[8] == (uint64_t)reference->max_value);
		const double ranks[] = { 50, 99, 99.9 };
		for (unsigned k = 0; k < SPA_N_ELEMENTS(ranks); k++) {
			uint64_t value = hdr_value_at_percentile(reference, ranks[k]);
			spa_assert_se(out[5 + k] == SPA_MIN(value, out[8]));
		}
		hdr_iter_recorded_init(&iter, reference);
		while (hdr_iter_next(&iter)) {
			unsigned bin = (unsigned)(8 * log2(SPA_MAX(INT64_C(1), iter.lowest_equivalent_value)));
			bins[bin] += iter.count;
		}
		spa_assert_se(memcmp(out + 42, bins, sizeof(bins)) == 0);
		spa_assert_se(memcmp(m->summaries[2].total->counts, reference->counts,
				reference->counts_len * sizeof(int64_t)) == 0);
		monitor_publish(m, 1);
	}
	hdr_close(reference);
}

int main(int argc, char **argv)
{
	static uint64_t words[SPA_PROFILER_STAGE_HISTOGRAM_WORDS] = {
		SPA_PROFILER_TIMING_FGN, 1, 1 };
	struct pw_impl_node *node = NULL;
	struct pw_stage_monitor *m = NULL;
	struct pw_main_loop *main;

	pw_init(&argc, &argv);
	main = pw_main_loop_new(NULL);
	spa_assert_se(main != NULL);
	strcpy((char *)(words + 4), "controller");
	strcpy((char *)(words + 20), "slopes");
	spa_assert_se(monitor_new(&m, pw_main_loop_get_loop(main), &node, words) == 0);
	pw_thread_loop_stop(m->worker);
	/* Drive both sides synchronously, including a delayed publication. */
	uint64_t *out = m->summaries[3].result;
	uint64_t *duration = words + SPA_PROFILER_STAGE_WORDS + 1;
	words[SPA_PROFILER_TIMING_WORDS] = 10;
	words[SPA_PROFILER_TIMING_WORDS + 1] = 15;
	*duration = 38;
	monitor_record(m, words, 20, 70);
	spa_assert_se(!*duration);
	monitor_record(m, words, 70, 80);
	monitor_collect(m, 1);
	spa_assert_se(m->summaries[0].result[4] == 1 && m->summaries[0].result[8] == 50);
	spa_assert_se(m->summaries[1].result[8] == 5 && m->summaries[2].result[4] == 0);
	spa_assert_se(out[4] == 1 && out[5] == 37 && out[8] == 37 && out[9] == 0);
	spa_assert_se(!strcmp((char *)(out + 26), "slopes"));
	*duration = 1;
	monitor_record(m, words, 80, 90);
	*duration = STAGE_LIMIT_NS + 2;
	monitor_record(m, words, 90, 100);
	monitor_collect(m, 1);
	spa_assert_se(out[4] == 1);
	monitor_publish(m, 1);
	monitor_collect(m, 1);
	spa_assert_se(out[4] == 2 && out[8] == 37 && out[9] == 1 && out[42] == 1);
	monitor_publish(m, 1);
	check_intervals(m, words);
	monitor_free(m);
	pw_main_loop_destroy(main);
	pw_deinit();
	return 0;
}
