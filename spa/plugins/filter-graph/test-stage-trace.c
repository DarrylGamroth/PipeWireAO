/* SPDX-License-Identifier: MIT */
#include "config.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include "stage-trace.h"

static atomic_bool release_reader;
static unsigned consumed;

static uint64_t begin(uint32_t arm)
{
	assert(arm == 1);
	return 0;
}

static const void *take(void)
{
	return &consumed;
}

static uint64_t collect(const void *token)
{
	assert(token == &consumed);
	assert(sched_getscheduler(0) == SCHED_OTHER);
	while (!atomic_load(&release_reader))
		nanosleep(&(struct timespec){ .tv_nsec = 100000 }, NULL);
	consumed++;
	return 101;
}

static uint64_t layout = 2;

static uint64_t spans(const void *token, uint64_t *out, uint32_t capacity)
{
	assert(token == &consumed && capacity >= 13);
	uint64_t sample[] = { 2, layout, 100, 105, 198, 0, 10, 75, 80, 10, 50, 50, 75 };
	memcpy(out, sample, sizeof(sample));
	return 81;
}

int main(void)
{
	struct stage_trace *trace = calloc(1, sizeof(*trace));
	assert(trace);
	trace->every = 3;
	trace->buffer = calloc(1, sizeof(*trace->buffer));
	assert(trace->buffer);
	atomic_init(&trace->buffer->published, 0);
	for (unsigned i = 0; i <= TRACE_STAGES; i++)
		trace->gpu[i] = (struct stage_timer){ begin, take, collect, NULL };
	assert(stage_start_reader(trace) == 0);

	/* Group retry and every individual dispatch fill one batch. */
	trace->buffer->paused = 1;
	assert(stage_sample(trace) == NULL && trace->invocation == 0);
	trace->monitor = true;
	assert(stage_sample(trace) == trace && !trace->recording);
	stage_record(trace, 1, stage_begin(trace, 1), 0);
	stage_commit(trace);
	assert(trace->buffer->durations[1] > 0 && trace->invocation == 0);
	assert(!trace->reader->count && !atomic_load(&trace->buffer->published));
	trace->monitor = false;
	trace->buffer->paused = 0;
	assert(stage_sample(trace) == trace);
	trace->buffer->signal = 12004;
	trace->buffer->awake = 12006;
	stage_frame(trace, 3, 777, 12000);
	for (unsigned i = 0; i <= TRACE_STAGES; i++)
		stage_record(trace, i, stage_begin(trace, i), i == 0 ? 4 : 0);
	stage_commit(trace);
	for (unsigned i = 0; i < 5; i++)
		assert(stage_sample(trace) == NULL);
	assert(trace->dropped == 1);
	assert(atomic_load(&trace->buffer->published) == 0);

	atomic_store(&release_reader, true);
	for (unsigned i = 0; atomic_load(&trace->reader->pending); i++) {
		assert(i < 2000);
		nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
	}
	assert(atomic_load(&trace->buffer->published) == TRACE_STAGES + 3);
	struct stage_event *frame = trace->buffer->events;
	assert(frame->invocation == 1 && frame->stage == 777 && frame->start == 12000 &&
			frame->end == 3 && frame->result == 9);
	assert(frame[1].result == 10 && frame[1].start == 12004 && frame[1].end == 12006);
	for (unsigned i = 0; i <= TRACE_STAGES; i++) {
		struct stage_event *event = &trace->buffer->events[i+2];
		assert(event->invocation == 1 && event->stage == i);
		assert(event->result == (i == 0 ? 4 : ((100 << 8) | 7)));
	}
	assert(stage_sample(trace) == trace && trace->invocation == 7);
	stage_record(trace, 1, stage_begin(trace, 1), 2);
	stage_record(trace, 2, 0, 5);
	stage_commit(trace);
	stage_trace_free(trace);
	assert(consumed == TRACE_STAGES + 2);

	struct stage_buffer buffer = { .stages = 3 };
	struct stage_trace sample = { .buffer = &buffer };
	sample.gpu[1].spans = spans;
	stage_replay(&sample, (struct stage_event){ 1, 1, 99, 200, 0 }, take());
	assert(sample.cursor == 7 && buffer.events[0].result == ((80 << 8) | 7));
	assert(buffer.events[1].stage == 1 && buffer.events[1].result == ((2 << 8) | 8));
	assert(buffer.events[2].stage == 3 && buffer.events[2].start == 50);
	assert(buffer.events[3].result == 11 && buffer.events[3].end == 105);
	assert(buffer.events[6].result == 14 && buffer.events[6].end == 80);
	sample.gpu_records = SPA_PROFILER_FGN_GPU_RECORDS - 1;
	stage_replay(&sample, (struct stage_event){ 1, 1, 201, 300, 0 }, take());
	assert(sample.cursor == 8); /* no partial children */
	stage_publish(&sample);
	sample.gpu[3].spans = spans;
	stage_replay(&sample, (struct stage_event){ 2, 3, 99, 200, 0 }, take());
	assert(sample.cursor == 15 && buffer.events[9].stage == 1);
	layout = (UINT64_C(1) << 63) | 2;
	stage_replay(&sample, (struct stage_event){ 3, 1, 99, 200, 0 }, take());
	assert(sample.cursor == 22 && buffer.events[16].result == ((1 << 8) | 8));
	assert(buffer.events[17].stage == 2 && buffer.events[17].result == ((3 << 8) | 8));
	layout = (UINT64_C(1) << 63) | 4; /* no fourth stage */
	stage_replay(&sample, (struct stage_event){ 4, 1, 99, 200, 0 }, take());
	assert(sample.cursor == 23);
	return 0;
}
