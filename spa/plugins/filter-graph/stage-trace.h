/* SPDX-License-Identifier: MIT */
/* One serialized writer publishes complete invocations to the node profiler. */
#include <spa/param/profiler.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>

#define TRACE_STAGES 64u
#define TRACE_SLOTS SPA_PROFILER_TIMING_SLOTS

struct stage_event {
	uint64_t invocation, stage, start, end, result;
};

struct stage_buffer {
	uint64_t kind, paused, stages;
	_Atomic uint64_t published;
	char owner[128];
	char names[TRACE_STAGES][128];
	struct stage_event events[TRACE_SLOTS];
	uint64_t signal, awake;
	uint64_t durations[TRACE_STAGES + 1];
};
_Static_assert(sizeof(struct stage_buffer) == SPA_PROFILER_STAGE_HISTOGRAM_WORDS * 8, "stage callback layout");

_Static_assert(offsetof(struct stage_buffer, events) == SPA_PROFILER_TIMING_HEADER * 8, "stage trace layout");
_Static_assert(sizeof(struct stage_event) == 40, "stage event layout");

/* Optional synchronous CUDA replay extension. A zero result means no pair. */
typedef uint64_t (*stage_gpu_timer)(uint32_t begin);

struct stage_timer {
	stage_gpu_timer scope;
	const void *(*take)(void);
	uint64_t (*read)(const void *token);
	uint64_t (*spans)(const void *token, uint64_t *out, uint32_t capacity);
};

/* One group attempt plus one dispatch per stage, including retry. The
 * reader owns this batch and all its event references while pending. */
struct stage_reader {
	pthread_t thread;
	atomic_bool pending, stop;
	uint32_t count;
	struct stage_event batch[TRACE_STAGES + 3];
	const void *tokens[TRACE_STAGES + 3];
};

struct stage_trace {
	struct stage_timer gpu[TRACE_STAGES + 1];
	struct stage_buffer *buffer;
	struct stage_reader *reader;
	uint64_t invocation, cursor, dropped;
	uint32_t every, remaining, gpu_records;
	bool monitor, recording;
};

static inline void stage_duration(struct stage_event *event, uint64_t duration)
{
	/* The extension returns ns plus one. Tag 7 carries elapsed ns. */
	if (event->result == 0 && duration > 0 && duration <= UINT64_C(10000000001))
		event->result = ((duration - 1) << 8) | 7;
}

static inline void stage_store(struct stage_trace *trace, const struct stage_event *event)
{
	struct stage_event *dst = &trace->buffer->events[trace->cursor++ % TRACE_SLOTS];
	__atomic_store_n(&dst->invocation, event->invocation, __ATOMIC_RELEASE);
	__atomic_store_n(&dst->stage, event->stage, __ATOMIC_RELEASE);
	__atomic_store_n(&dst->start, event->start, __ATOMIC_RELEASE);
	__atomic_store_n(&dst->end, event->end, __ATOMIC_RELEASE);
	__atomic_store_n(&dst->result, event->result, __ATOMIC_RELEASE);
}

/* One token owns all events for a replay. Append children before publishing
 * the batch. Algorithm slots are one-based and a step can span several nodes. */
static inline void stage_replay(struct stage_trace *trace, struct stage_event event,
		const void *token)
{
	if (!token) {
		stage_store(trace, &event);
		return;
	}
	const struct stage_timer *timer = &trace->gpu[event.stage];
	uint64_t words[9 + 2 * TRACE_STAGES];
	words[0] = 0;
	stage_duration(&event, timer->spans ?
			timer->spans(token, words, 9 + 2 * TRACE_STAGES) : timer->read(token));
	stage_store(trace, &event);
	uint64_t count = words[0], first = event.stage ? event.stage : 1;
	if ((event.result & 255) != 7 || !count || count > TRACE_STAGES ||
			!words[1] ||
			trace->gpu_records + count + 4 > SPA_PROFILER_FGN_GPU_RECORDS)
		return;
	/* Legacy timers return a prefix width. A tagged mask joins adjacent
	 * logical slots, including private pairs later in the same replay. */
	uint64_t joins;
	if (words[1] >> 63)
		joins = words[1] & (UINT64_MAX >> 1);
	else if (words[1] <= TRACE_STAGES)
		joins = (UINT64_C(1) << (words[1] - 1)) - 1;
	else
		return;
	uint64_t width = count + __builtin_popcountll(joins);
	if (width > TRACE_STAGES || (joins >> (width - 1)) != 0)
		return;
	/* A fused sensor can launch the whole chain from an intermediate
	 * callback (e.g. the chopped-image pair becomes ready at slot 3). */
	if (width == trace->buffer->stages)
		first = 1;
	if (first + width - 1 > trace->buffer->stages)
		return;
	trace->gpu_records += count + 4;
	for (uint32_t i = 0; i < count; i++) {
		uint64_t last = first;
		while (joins & 1) {
			last++;
			joins >>= 1;
		}
		joins >>= 1;
		stage_store(trace, &(struct stage_event){ event.invocation, first,
				words[9+2*i], words[10+2*i], (last << 8) | 8 });
		first = last + 1;
	}
	/* Launch and synchronization use CLOCK_MONOTONIC. Setup and readback
	 * are offsets on the device clock, just like algorithm records. */
	for (unsigned i = 0; i < 4; i++) {
		unsigned j = i < 2 ? 2 + i : 5 + 2 * (i - 2);
		stage_store(trace, &(struct stage_event){ event.invocation, event.stage,
				words[j], words[j+1], 11 + i });
	}
}

static inline void stage_marker(struct stage_trace *trace, struct stage_event event)
{
	if (trace->reader) {
		uint32_t i = trace->reader->count++;
		trace->reader->batch[i] = event;
		trace->reader->tokens[i] = NULL;
	} else {
		stage_store(trace, &event);
	}
}

static inline void stage_frame(struct stage_trace *trace, uint64_t generation,
		uint64_t sequence, uint64_t pts)
{
	struct stage_buffer *b = trace->buffer;
	if (!trace->recording) return;
	stage_marker(trace, (struct stage_event){ trace->invocation, sequence, pts, generation, 9 });
	if (b->signal && b->signal <= b->awake)
		stage_marker(trace, (struct stage_event){ trace->invocation, 0, b->signal, b->awake, 10 });
}

static inline void stage_publish(struct stage_trace *trace)
{
	trace->gpu_records = 0;
	atomic_store_explicit(&trace->buffer->published, trace->cursor, memory_order_release);
}

static void *stage_collect(void *data)
{
	struct stage_trace *trace = data;
	struct stage_reader *reader = trace->reader;
#if defined(__linux__) && defined(HAVE_PTHREAD_SETNAME_NP)
	pthread_setname_np(pthread_self(), "fgn-gpu-reader");
#endif
	for (;;) {
		if (!atomic_load_explicit(&reader->pending, memory_order_acquire)) {
			if (atomic_load_explicit(&reader->stop, memory_order_acquire)) {
				/* Stop follows the final submission. */
				if (!atomic_load_explicit(&reader->pending, memory_order_acquire))
					break;
			} else {
				nanosleep(&(struct timespec){ .tv_nsec = 500000 }, NULL);
				continue;
			}
		}
		for (uint32_t i = 0; i < reader->count; i++) {
			struct stage_event event = reader->batch[i];
			const void *token = reader->tokens[i];
			stage_replay(trace, event, token);
		}
		stage_publish(trace);
		atomic_store_explicit(&reader->pending, false, memory_order_release);
	}
	return NULL;
}

static int stage_start_reader(struct stage_trace *trace)
{
	pthread_attr_t attr;
	int res;
	struct stage_reader *reader = calloc(1, sizeof(*reader));
	if (!reader)
		return -ENOMEM;
	atomic_init(&reader->pending, false);
	atomic_init(&reader->stop, false);
	trace->reader = reader;
	/* Never inherit a realtime scheduling policy from the controller. */
	if ((res = pthread_attr_init(&attr)) == 0) {
		if ((res = pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED)) == 0 &&
				(res = pthread_attr_setschedpolicy(&attr, SCHED_OTHER)) == 0)
			res = pthread_create(&reader->thread, &attr, stage_collect, trace);
		pthread_attr_destroy(&attr);
	}
	if (res) {
		trace->reader = NULL;
		free(reader);
	}
	return -res;
}

static void stage_trace_free(struct stage_trace *trace)
{
	if (!trace)
		return;
	if (trace->reader) {
		atomic_store_explicit(&trace->reader->stop, true, memory_order_release);
		pthread_join(trace->reader->thread, NULL);
		free(trace->reader);
		if (trace->dropped)
			fprintf(stderr, "FGN GPU reader busy: %llu samples skipped\n",
					(unsigned long long)trace->dropped);
	}
	free(trace->buffer);
	free(trace);
}

static inline struct stage_trace *stage_sample(struct stage_trace *trace)
{
	trace->recording = false;
	if (__atomic_load_n(&trace->buffer->paused, __ATOMIC_RELAXED))
		return trace->monitor ? trace : NULL;
	trace->invocation++;
	if (trace->remaining) {
		trace->remaining--;
		return trace->monitor ? trace : NULL;
	}
	trace->remaining = trace->every - 1;
	if (trace->reader) {
		if (atomic_load_explicit(&trace->reader->pending, memory_order_acquire)) {
			trace->dropped++;
			return trace->monitor ? trace : NULL;
		}
		trace->reader->count = 0;
	}
	trace->recording = true;
	return trace;
}

static inline void stage_commit(struct stage_trace *trace)
{
	if (!trace->recording) return;
	if (trace->reader) {
		if (trace->reader->count)
			atomic_store_explicit(&trace->reader->pending, true, memory_order_release);
	} else {
		stage_publish(trace);
	}
}

static inline uint64_t stage_now(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

static inline uint64_t stage_begin(struct stage_trace *trace, uint32_t index)
{
	uint64_t start = stage_now();
	if (trace->recording && start && trace->gpu[index].scope)
		trace->gpu[index].scope(1);
	return start;
}

static inline void stage_record(struct stage_trace *trace, uint32_t index,
		uint64_t start, uint64_t result)
{
	struct stage_event event = {
		trace->invocation, index, start, start ? stage_now() : 0, result
	};
	if (trace->monitor && result == 0 && start && event.end >= start)
		trace->buffer->durations[index] = event.end - start + 1;
	if (!trace->recording) return;
	const struct stage_timer *timer = &trace->gpu[index];
	if (trace->reader) {
		struct stage_reader *reader = trace->reader;
		uint32_t i = reader->count++;
		reader->batch[i] = event;
		reader->tokens[i] = start && timer->scope ? timer->take() : NULL;
	} else if (start && timer->spans) {
		stage_replay(trace, event, timer->take());
	} else {
		if (start && timer->scope)
			stage_duration(&event, timer->scope(0));
		stage_store(trace, &event);
	}
}
