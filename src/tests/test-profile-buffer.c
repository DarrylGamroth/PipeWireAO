/* SPDX-License-Identifier: MIT */
#include <pipewire/private.h>
#include <pipewire/profile-buffer.h>
#include <spa/pod/iter.h>

struct results {
	uint64_t first, end;
	int calls;
	size_t latency_words;
};

static void observe(void *data, const struct spa_event *event)
{
	struct results *r = data;
	const struct spa_pod_prop *p = spa_pod_find_prop(&event->pod, NULL, SPA_EVENT_NODE_profile);
	const void *bytes;
	uint32_t size;
	spa_assert_se(SPA_NODE_EVENT_ID(event) == SPA_NODE_EVENT_User);
	spa_assert_se(p && spa_pod_get_bytes(&p->value, &bytes, &size) == 0);
	const uint64_t *batch = bytes;
	if (batch[0] == SPA_PROFILER_TIMING_LATENCY) {
		spa_assert_se(size == 8 * r->latency_words);
		spa_assert_se(batch[1] == 2 && batch[24] == 80000 && batch[160] == 80000);
		if (r->latency_words == SPA_PROFILER_LATENCY_EXTENDED_WORDS)
			spa_assert_se(batch[r->latency_words - 1] == 17);
		r->calls++;
		return;
	}
	r->first = batch[1];
	r->end = batch[3];
	if (batch[0] == SPA_PROFILER_TIMING_WFS) {
		spa_assert_se(batch[2] == 2000000 && size == 160 + (r->end - r->first) * 40);
		for (uint64_t i = r->first; i < r->end; ++i)
			spa_assert_se(batch[20 + (i - r->first) * 5] == i + 1);
		r->calls++;
		return;
	}
	spa_assert_se(batch[0] == SPA_PROFILER_TIMING_JULIA || batch[0] == SPA_PROFILER_TIMING_FGN);
	spa_assert_se(batch[2] == 2 && size == 416 + (batch[3] - batch[1]) * 40);
	for (uint64_t i = r->first; i < r->end; ++i)
		spa_assert_se(batch[52 + (i - r->first) * 5] == i / 3 + 1);
	r->calls++;
}

int main(int argc, char **argv)
{
	static const struct pw_impl_node_events events = {
		PW_VERSION_IMPL_NODE_EVENTS,
		.event = observe,
	};
	struct pw_node_activation activation = { 0 };
	struct pw_impl_node node = { 0 }, *ptr = &node;
	struct spa_hook listener;
	struct results seen = { 0 };
	struct pw_profile_source *source = NULL;
	struct pw_main_loop *main;
	struct pw_loop *loop;
	uint64_t *words = calloc(SPA_PROFILER_TIMING_WORDS, sizeof(uint64_t));

	pw_init(&argc, &argv);
	main = pw_main_loop_new(NULL);
	spa_assert_se(main && words);
	loop = pw_main_loop_get_loop(main);
	node.rt.target.activation = &activation;
	spa_hook_list_init(&node.listener_list);
	pw_impl_node_add_listener(&node, &listener, &events, &seen);

	words[0] = SPA_PROFILER_TIMING_JULIA;
	words[2] = 65;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_TIMING_WORDS, words + 1) == -EINVAL);
	words[2] = 2;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_TIMING_WORDS, words + 1) == 0);
	spa_assert_se(words[1] == 1);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_LATENCY, true);
	words[3] = 3;
	profile_flush(source, 1);
	spa_assert_se(!seen.calls && source->cursor == 3);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_TIMING, true);
	profile_flush(source, 1);
	spa_assert_se(words[1] == 0);
	for (uint64_t i = 3; i < 1503; ++i)
		words[SPA_PROFILER_TIMING_HEADER + i * 5] = i / 3 + 1;
	/* Coalesce small invocations, including when the timer missed ticks.
	 * A final partial batch must arrive even if the producer stops. */
	words[3] = 6;
	profile_flush(source, 1);
	words[3] = 9;
	profile_flush(source, 18);
	spa_assert_se(!seen.calls && source->cursor == 3);
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 1 && seen.first == 3 && seen.end == 9);
	seen.calls = 0;
	/* Flush under pressure and drain a split batch on the next tick. */
	words[3] = 1500;
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 1 && seen.first == 9 && seen.end % 3 == 0 && seen.end < 1500);
	uint64_t end = seen.end;
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 2 && seen.first == end && seen.end == 1500);
	words[3] = 1503;
	profile_flush(source, 19);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_TIMING, false);
	profile_flush(source, 1);
	spa_assert_se(words[1] == 1 && source->cursor == 1503 && seen.calls == 2);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_TIMING, true);
	profile_flush(source, 1);
	spa_assert_se(words[1] == 0 && seen.calls == 2);
	for (uint64_t i = 1503; i < 21000; ++i)
		words[SPA_PROFILER_TIMING_HEADER + (i % SPA_PROFILER_TIMING_SLOTS) * 5] = i / 3 + 1;
	words[3] = 21000;
	profile_flush(source, 1);
	spa_assert_se(seen.first == 21000 - SPA_PROFILER_TIMING_SLOTS + 67);
	/* FGN can append 64 algorithm intervals and four phase records
	 * before the next release. Do not read those slots on wrap. */
	words[0] = SPA_PROFILER_TIMING_FGN;
	source->cursor = 1503;
	profile_flush(source, 1);
	spa_assert_se(seen.first == 21000 - SPA_PROFILER_TIMING_SLOTS + 67 + 64 + 4);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_TIMING, false);
	profile_flush(source, 1);
	spa_assert_se(words[1] == 1 && source->cursor == words[3]);
	spa_assert_se(profile_source_set(&source, loop, &ptr, NULL, 0, NULL) == 0 && source == NULL);
	/* Five WFS records per 10 ms tick at 500 Hz. */
	seen.calls = 0;
	words[0] = SPA_PROFILER_TIMING_WFS;
	words[2] = 2000000;
	words[3] = 0;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_TIMING_WORDS, words + 1) == 0);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_TIMING, true);
	profile_flush(source, 1);
	for (uint64_t i = 0; i < 200; ++i) {
		words[SPA_PROFILER_TIMING_HEADER + i * 5] = i + 1;
		words[3]++;
		if (words[3] % 5 == 0)
			profile_flush(source, 1);
	}
	spa_assert_se(seen.calls == 2 && seen.first == 100 && seen.end == 200);
	spa_assert_se(profile_source_set(&source, loop, &ptr, NULL, 0, NULL) == 0 && words[1] == 1);
	words[0] = SPA_PROFILER_TIMING_LATENCY;
	seen.latency_words = SPA_PROFILER_LATENCY_WORDS;
	words[1] = 1;
	words[24] = words[160] = 80000;
	seen.calls = 0;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_LATENCY_WORDS - 1, NULL) == -EINVAL);
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_LATENCY_WORDS, NULL) == 0);
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 0);
	words[1] = 2;
	profile_flush(source, 1);
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 2);
	seen.latency_words = SPA_PROFILER_LATENCY_EXTENDED_WORDS;
	words[seen.latency_words - 1] = 17;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, seen.latency_words - 1, NULL) == -EINVAL);
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, seen.latency_words, NULL) == 0);
	seen.calls = 0;
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 1);
	seen.calls = 0;
	seen.latency_words = SPA_PROFILER_LATENCY_EXTENDED_WORDS + 17;
	spa_assert_se(profile_source_set(&source, loop, &ptr, words, SPA_PROFILER_LATENCY_HDR_WORDS, NULL) == 0);
	words[SPA_PROFILER_LATENCY_EXTENDED_WORDS] = SPA_PROFILER_LATENCY_HDR_WORDS + 1;
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 0);
	words[SPA_PROFILER_LATENCY_EXTENDED_WORDS] = seen.latency_words;
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 1);
	pw_node_activation_update_flag(&activation, PW_NODE_ACTIVATION_FLAG_LATENCY, false);
	profile_flush(source, 1);
	spa_assert_se(seen.calls == 1);
	profile_source_clear(&source);
	spa_hook_remove(&listener);
	free(words);
	pw_main_loop_destroy(main);
	pw_deinit();
	return 0;
}
