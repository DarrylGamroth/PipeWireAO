/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Compile the helper into this test to control its RT-side queues without a
 * scheduler race or a production fault-injection interface. */
#ifdef __linux__
#include <spa/utils/defs.h>
#include <stdint.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/dma-buf.h>
#include <fcntl.h>
#include <unistd.h>

static unsigned sync_calls, fail_at;
static uint64_t sync_flags[4];

static int mock_sync(int fd, unsigned long request, struct dma_buf_sync *sync)
{
	spa_assert_se(fd >= 0 && request == DMA_BUF_IOCTL_SYNC && sync_calls < 4);
	sync_flags[sync_calls++] = sync->flags;
	if (sync_calls == fail_at) {
		errno = EIO;
		return -1;
	}
	return 0;
}
#define ioctl mock_sync
#endif
#define pw_filter_dequeue_buffer test_filter_dequeue_buffer
#define pw_filter_queue_buffer test_filter_queue_buffer
#define pw_filter_trigger_process test_filter_trigger_process
#include "../pipewire/ndarray-filter.c"
#undef ioctl
#undef pw_filter_trigger_process
#undef pw_filter_queue_buffer
#undef pw_filter_dequeue_buffer

#define TEST_CAPACITY 8u

struct test_queue {
	struct pw_buffer *available[TEST_CAPACITY];
	struct pw_buffer *returned[TEST_CAPACITY];
	uint32_t n_available;
	uint32_t next_available;
	uint32_t n_returned;
};

struct test_buffer {
	struct pw_buffer pw;
	struct spa_buffer spa;
	struct spa_data data;
	struct spa_chunk chunk;
	struct spa_meta meta;
	struct spa_meta_header header;
	float value;
};

struct test_fixture {
	struct pw_ndarray_filter filter;
	struct ndarray_port input;
	struct ndarray_port output;
	struct ndarray_port *inputs[2];
	struct ndarray_port *data_inputs[2];
	struct ndarray_port *outputs[1];
	struct pw_buffer *input_buffers[2];
	bool input_available[2];
	struct pw_buffer *output_buffers[1];
	struct pw_ndarray_filter_buffer process_inputs[2];
	struct pw_ndarray_filter_buffer process_outputs[1];
	struct memory_region regions[3 * MAX_BUFFER_REGIONS];
	uint32_t n_regions[3];
	struct test_queue input_queue;
	struct test_queue output_queue;
	float observed[TEST_CAPACITY];
	void *first_output;
	uint32_t callbacks;
	uint32_t trigger_calls;
	bool retain_first_output;
};

static struct test_fixture *active_fixture;

struct pw_buffer *test_filter_dequeue_buffer(void *port_data)
{
	struct test_queue *queue = port_data;

	if (queue->next_available == queue->n_available)
		return NULL;
	return queue->available[queue->next_available++];
}

int test_filter_queue_buffer(void *port_data, struct pw_buffer *buffer)
{
	struct test_queue *queue = port_data;

	spa_assert_se(queue->n_returned < TEST_CAPACITY);
	queue->returned[queue->n_returned++] = buffer;
	return 0;
}

int test_filter_trigger_process(struct pw_filter *filter SPA_UNUSED)
{
	active_fixture->trigger_calls++;
	return 0;
}

static int owner_process(void *data,
		const struct pw_ndarray_filter_buffer *inputs, uint32_t n_inputs,
		struct pw_ndarray_filter_buffer *outputs, uint32_t n_outputs)
{
	struct test_fixture *fixture = data;

	spa_assert_se(n_inputs == 1);
	spa_assert_se(n_outputs == 1);
	spa_assert_se(inputs[0].data != NULL);
	spa_assert_se(outputs[0].data != NULL);
	spa_assert_se(fixture->callbacks < TEST_CAPACITY);
	memcpy(&fixture->observed[fixture->callbacks], inputs[0].data,
			sizeof(float));
	if (fixture->callbacks == 0) {
		fixture->first_output = outputs[0].data;
		if (fixture->retain_first_output)
			outputs[0].flags |=
				PW_NDARRAY_FILTER_BUFFER_FLAG_OUTPUT_UNAVAILABLE;
	} else if (fixture->retain_first_output) {
		spa_assert_se(outputs[0].data == fixture->first_output);
	}
	memcpy(outputs[0].data, inputs[0].data, sizeof(float));
	fixture->callbacks++;
	return 0;
}

static void init_buffer(struct test_buffer *buffer, float value)
{
	spa_zero(*buffer);
	buffer->value = value;
	buffer->chunk.size = sizeof(value);
	buffer->meta = (struct spa_meta){SPA_META_Header,sizeof(buffer->header),&buffer->header};
	buffer->spa.n_metas = 1;
	buffer->spa.metas = &buffer->meta;
	buffer->spa.n_datas = 1;
	buffer->spa.datas = &buffer->data;
	buffer->data.data = &buffer->value;
	buffer->data.maxsize = sizeof(buffer->value);
	buffer->data.chunk = &buffer->chunk;
	buffer->pw.buffer = &buffer->spa;
}

static void make_available(struct test_queue *queue,
		struct test_buffer *buffer)
{
	spa_assert_se(queue->n_available < TEST_CAPACITY);
	queue->available[queue->n_available++] = &buffer->pw;
}

static void init_fixture(struct test_fixture *fixture, uint32_t flags)
{
	static const uint32_t shape[] = { 1 };
	static const struct pw_ndarray_filter_events events = {
		PW_VERSION_NDARRAY_FILTER_EVENTS,
		.process = owner_process,
	};

	spa_zero(*fixture);
	fixture->input = (struct ndarray_port) {
		.filter = &fixture->filter,
		.data_index = 0,
		.direction = SPA_DIRECTION_INPUT,
		.format = {
			.element_type = SPA_ELEMENT_TYPE_F32_LE,
			.layout = SPA_NDARRAY_LAYOUT_COLUMN_MAJOR,
			.n_dimensions = 1,
			.shape = (uint32_t *)shape,
		},
		.size = sizeof(float),
		.stride = sizeof(float),
		.filter_port = &fixture->input_queue,
	};
	fixture->output = fixture->input;
	fixture->output.direction = SPA_DIRECTION_OUTPUT;
	fixture->output.filter_port = &fixture->output_queue;
	fixture->inputs[0] = &fixture->input;
	fixture->data_inputs[0] = &fixture->input;
	fixture->outputs[0] = &fixture->output;
	fixture->filter.filter = (struct pw_filter *)(uintptr_t)1;
	fixture->filter.main_loop = pw_main_loop_new(NULL);
	spa_assert_se(fixture->filter.main_loop != NULL);
	if (flags & PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS) {
		fixture->filter.fifo_process_event = pw_loop_add_event(
				pw_main_loop_get_loop(fixture->filter.main_loop),
				fifo_process_event, &fixture->filter);
		spa_assert_se(fixture->filter.fifo_process_event != NULL);
	}
	fixture->filter.events = events;
	fixture->filter.user_data = fixture;
	fixture->filter.flags = flags;
	fixture->filter.inputs = fixture->inputs;
	fixture->filter.data_inputs = fixture->data_inputs;
	fixture->filter.outputs = fixture->outputs;
	fixture->filter.n_inputs = 1;
	fixture->filter.n_data_inputs = 1;
	fixture->filter.n_outputs = 1;
	fixture->filter.input_buffers = fixture->input_buffers;
	fixture->filter.input_available = fixture->input_available;
	fixture->filter.output_buffers = fixture->output_buffers;
	fixture->filter.process_inputs = fixture->process_inputs;
	fixture->filter.process_outputs = fixture->process_outputs;
	fixture->filter.buffer_regions = fixture->regions;
	fixture->filter.n_buffer_regions = fixture->n_regions;
	atomic_init(&fixture->filter.error, 0);
	atomic_init(&fixture->filter.prepared, true);
	atomic_init(&fixture->filter.destroying, false);
	atomic_init(&fixture->filter.fifo_process_scheduled, false);
	active_fixture = fixture;
}

static void dispatch_fifo_event(struct test_fixture *fixture)
{
	struct pw_loop *loop = pw_main_loop_get_loop(fixture->filter.main_loop);

	pw_loop_enter(loop);
	spa_assert_se(pw_loop_iterate(loop, 0) >= 0);
	pw_loop_leave(loop);
}

static void clear_fixture(struct test_fixture *fixture)
{
	if (fixture->filter.fifo_process_event != NULL)
		pw_loop_destroy_source(pw_main_loop_get_loop(
				fixture->filter.main_loop),
				fixture->filter.fifo_process_event);
	pw_main_loop_destroy(fixture->filter.main_loop);
}

static void test_default_admission_keeps_latest(void)
{
	struct test_fixture fixture;
	struct test_buffer input1, input2, output;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_NONE);
	init_buffer(&input1, 1.0f);
	init_buffer(&input2, 2.0f);
	init_buffer(&output, 0.0f);
	make_available(&fixture.input_queue, &input1);
	make_available(&fixture.input_queue, &input2);
	make_available(&fixture.output_queue, &output);

	process(&fixture.filter, NULL);

	spa_assert_se(fixture.callbacks == 1);
	spa_assert_se(fixture.observed[0] == 2.0f);
	spa_assert_se(fixture.input_queue.n_returned == 2);
	spa_assert_se(fixture.trigger_calls == 0);
	clear_fixture(&fixture);
}

static void test_fifo_admission_preserves_order_and_progress(void)
{
	struct test_fixture fixture;
	struct test_buffer input1, input2, output1, output2;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	init_buffer(&input1, 1.0f);
	init_buffer(&input2, 2.0f);
	init_buffer(&output1, 0.0f);
	init_buffer(&output2, 0.0f);
	make_available(&fixture.input_queue, &input1);
	make_available(&fixture.input_queue, &input2);
	make_available(&fixture.output_queue, &output1);
	make_available(&fixture.output_queue, &output2);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 1);
	spa_assert_se(fixture.observed[0] == 1.0f);
	spa_assert_se(fixture.filter.input_buffers[0] == &input2.pw);
	spa_assert_se(fixture.trigger_calls == 0);
	spa_assert_se(atomic_load_explicit(
			&fixture.filter.fifo_process_scheduled,
			memory_order_acquire));

	dispatch_fifo_event(&fixture);
	spa_assert_se(fixture.trigger_calls == 1);
	spa_assert_se(!atomic_load_explicit(
			&fixture.filter.fifo_process_scheduled,
			memory_order_acquire));

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 2);
	spa_assert_se(fixture.observed[1] == 2.0f);
	spa_assert_se(fixture.input_queue.n_returned == 2);
	spa_assert_se(fixture.trigger_calls == 1);
	clear_fixture(&fixture);
}

static void test_fifo_retains_input_while_output_is_unavailable(void)
{
	struct test_fixture fixture;
	struct test_buffer input, output;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	init_buffer(&input, 1.0f);
	init_buffer(&output, 0.0f);
	make_available(&fixture.input_queue, &input);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 0);
	spa_assert_se(fixture.filter.input_buffers[0] == &input.pw);
	spa_assert_se(fixture.input_queue.n_returned == 0);

	make_available(&fixture.output_queue, &output);
	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 1);
	spa_assert_se(fixture.observed[0] == 1.0f);
	spa_assert_se(fixture.input_queue.n_returned == 1);
	clear_fixture(&fixture);
}

static void test_fifo_progressive_output_reuses_buffer(void)
{
	struct test_fixture fixture;
	struct test_buffer input1, input2, output;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	fixture.retain_first_output = true;
	init_buffer(&input1, 1.0f);
	init_buffer(&input2, 2.0f);
	init_buffer(&output, 0.0f);
	make_available(&fixture.input_queue, &input1);
	make_available(&fixture.input_queue, &input2);
	make_available(&fixture.output_queue, &output);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 1);
	spa_assert_se(fixture.output_queue.n_returned == 0);

	dispatch_fifo_event(&fixture);
	spa_assert_se(fixture.trigger_calls == 1);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 2);
	spa_assert_se(fixture.observed[0] == 1.0f);
	spa_assert_se(fixture.observed[1] == 2.0f);
	spa_assert_se(fixture.output_queue.n_returned == 1);
	clear_fixture(&fixture);
}

static void test_removed_fifo_input_fails_instead_of_becoming_stale(void)
{
	struct test_fixture fixture;
	struct test_buffer input;
	struct port_data port_data;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	init_buffer(&input, 1.0f);
	make_available(&fixture.input_queue, &input);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.filter.input_buffers[0] == &input.pw);
	port_data.port = &fixture.input;
	fixture.filter.filter = NULL;
	filter_remove_buffer(&fixture.filter, &port_data, &input.pw);
	spa_assert_se(fixture.filter.input_buffers[0] == NULL);
	spa_assert_se(!fixture.filter.input_available[0]);
	spa_assert_se(!atomic_load_explicit(&fixture.filter.prepared,
			memory_order_acquire));
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == -EPIPE);
	clear_fixture(&fixture);
}

static void test_removed_retained_output_fails_instead_of_becoming_stale(void)
{
	struct test_fixture fixture;
	struct test_buffer input, output;
	struct port_data port_data;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	fixture.retain_first_output = true;
	init_buffer(&input, 1.0f);
	init_buffer(&output, 0.0f);
	make_available(&fixture.input_queue, &input);
	make_available(&fixture.output_queue, &output);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.filter.output_buffers[0] == &output.pw);
	port_data.port = &fixture.output;
	fixture.filter.filter = NULL;
	filter_remove_buffer(&fixture.filter, &port_data, &output.pw);
	spa_assert_se(fixture.filter.output_buffers[0] == NULL);
	spa_assert_se(!atomic_load_explicit(&fixture.filter.prepared,
			memory_order_acquire));
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == -EPIPE);
	clear_fixture(&fixture);
}

static void test_removed_stopped_prefetched_output_is_invalidated(void)
{
	struct test_fixture fixture;
	struct test_buffer output, replacement_input, replacement_output;
	struct port_data port_data;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	init_buffer(&output, 0.0f);
	make_available(&fixture.output_queue, &output);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 0);
	spa_assert_se(fixture.filter.input_buffers[0] == NULL);
	spa_assert_se(fixture.filter.output_buffers[0] == &output.pw);
	spa_assert_se(deactivate(&fixture.filter) == 0);
	fixture.filter.actual_state = PW_AO_RUN_CONTROL_STATE_STOPPED;
	port_data.port = &fixture.output;
	fixture.filter.filter = NULL;
	filter_remove_buffer(&fixture.filter, &port_data, &output.pw);
	spa_assert_se(fixture.filter.output_buffers[0] == NULL);
	spa_assert_se(!atomic_load_explicit(&fixture.filter.prepared,
			memory_order_acquire));
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == 0);
	spa_assert_se(fixture.output_queue.n_returned == 0);

	init_buffer(&replacement_input, 2.0f);
	init_buffer(&replacement_output, 0.0f);
	make_available(&fixture.input_queue, &replacement_input);
	make_available(&fixture.output_queue, &replacement_output);
	spa_assert_se(prepare_process_thread(NULL, false, 0, NULL, 0,
			&fixture.filter) == 0);
	fixture.filter.actual_state = PW_AO_RUN_CONTROL_STATE_RUNNING;
	process(&fixture.filter, NULL);
	spa_assert_se(fixture.callbacks == 1);
	spa_assert_se(fixture.observed[0] == 2.0f);
	spa_assert_se(fixture.first_output == &replacement_output.value);
	spa_assert_se(fixture.first_output != &output.value);
	spa_assert_se(fixture.input_queue.n_returned == 1);
	spa_assert_se(fixture.input_queue.returned[0] == &replacement_input.pw);
	spa_assert_se(fixture.output_queue.n_returned == 1);
	spa_assert_se(fixture.output_queue.returned[0] == &replacement_output.pw);
	spa_assert_se(fixture.filter.input_buffers[0] == NULL);
	spa_assert_se(fixture.filter.output_buffers[0] == NULL);
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == 0);
	clear_fixture(&fixture);
}

static void test_removed_stopped_unavailable_output_still_fails(void)
{
	struct test_fixture fixture;
	struct test_buffer input, output;
	struct port_data port_data;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	fixture.retain_first_output = true;
	init_buffer(&input, 1.0f);
	init_buffer(&output, 0.0f);
	make_available(&fixture.input_queue, &input);
	make_available(&fixture.output_queue, &output);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.filter.process_outputs[0].flags &
			PW_NDARRAY_FILTER_BUFFER_FLAG_OUTPUT_UNAVAILABLE);
	spa_assert_se(deactivate(&fixture.filter) == 0);
	fixture.filter.actual_state = PW_AO_RUN_CONTROL_STATE_STOPPED;
	port_data.port = &fixture.output;
	fixture.filter.filter = NULL;
	filter_remove_buffer(&fixture.filter, &port_data, &output.pw);
	spa_assert_se(fixture.filter.output_buffers[0] == NULL);
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == -EPIPE);
	clear_fixture(&fixture);
}

static void test_removed_stopped_retained_input_still_fails(void)
{
	struct test_fixture fixture;
	struct test_buffer input;
	struct port_data port_data;

	init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
	init_buffer(&input, 1.0f);
	make_available(&fixture.input_queue, &input);

	process(&fixture.filter, NULL);
	spa_assert_se(fixture.filter.input_buffers[0] == &input.pw);
	spa_assert_se(deactivate(&fixture.filter) == 0);
	fixture.filter.actual_state = PW_AO_RUN_CONTROL_STATE_STOPPED;
	port_data.port = &fixture.input;
	fixture.filter.filter = NULL;
	filter_remove_buffer(&fixture.filter, &port_data, &input.pw);
	spa_assert_se(fixture.filter.input_buffers[0] == NULL);
	spa_assert_se(!fixture.filter.input_available[0]);
	spa_assert_se(atomic_load_explicit(&fixture.filter.error,
			memory_order_acquire) == -EPIPE);
	clear_fixture(&fixture);
}

static void test_removed_prefetched_output_requires_stopped_unprepared(void)
{
	static const struct {
		bool prepared;
		enum pw_ao_run_control_state state;
	} cases[] = {
		{ true, PW_AO_RUN_CONTROL_STATE_RUNNING },
		{ true, PW_AO_RUN_CONTROL_STATE_STOPPED },
		{ false, PW_AO_RUN_CONTROL_STATE_RUNNING },
		{ false, PW_AO_RUN_CONTROL_STATE_UNKNOWN },
	};

	for (uint32_t i = 0; i < SPA_N_ELEMENTS(cases); i++) {
		struct test_fixture fixture;
		struct test_buffer output;
		struct port_data port_data;

		init_fixture(&fixture, PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS);
		init_buffer(&output, 0.0f);
		make_available(&fixture.output_queue, &output);
		process(&fixture.filter, NULL);
		spa_assert_se(fixture.callbacks == 0);
		spa_assert_se(fixture.filter.output_buffers[0] == &output.pw);
		if (!cases[i].prepared)
			spa_assert_se(deactivate(&fixture.filter) == 0);
		fixture.filter.actual_state = cases[i].state;
		port_data.port = &fixture.output;
		fixture.filter.filter = NULL;
		filter_remove_buffer(&fixture.filter, &port_data, &output.pw);
		spa_assert_se(fixture.filter.output_buffers[0] == NULL);
		spa_assert_se(atomic_load_explicit(&fixture.filter.error,
				memory_order_acquire) == -EPIPE);
		clear_fixture(&fixture);
	}
}


#ifdef __linux__
static void test_mapped_dmabuf(void)
{
	struct test_fixture fixture;
	struct test_buffer input, output;
	FILE *in = tmpfile(), *out = tmpfile();
	spa_assert_se(in && out);
	spa_assert_se(ftruncate(fileno(in), 4096) == 0 && ftruncate(fileno(out), 4096) == 0);
	spa_assert_se(!(ndarray_memory_types(false) & (1u << SPA_DATA_DmaBuf)));
	spa_assert_se(ndarray_memory_types(true) & (1u << SPA_DATA_DmaBuf));

	for (fail_at = 0; fail_at <= 4; fail_at++) {
		init_fixture(&fixture, 0);
		fixture.filter.mapped_dmabuf = true;
		init_buffer(&input, 3.0f);
		init_buffer(&output, 0.0f);
		input.data.type = output.data.type = SPA_DATA_DmaBuf;
		input.data.fd = fileno(in);
		output.data.fd = fileno(out);
		input.data.flags = SPA_DATA_FLAG_MAPPABLE | SPA_DATA_FLAG_READABLE;
		output.data.flags = SPA_DATA_FLAG_MAPPABLE | SPA_DATA_FLAG_READWRITE;
		make_available(&fixture.input_queue, &input);
		make_available(&fixture.output_queue, &output);
		sync_calls = 0;
		process(&fixture.filter, NULL);
		spa_assert_se(fixture.callbacks == (fail_at != 1 && fail_at != 2));
		spa_assert_se(fixture.output_queue.n_returned == (fail_at == 0));
		spa_assert_se(atomic_load(&fixture.filter.error) == (fail_at ? -EIO : 0));
		spa_assert_se(sync_calls == (fail_at == 1 ? 1 : fail_at == 2 ? 3 : 4));
		spa_assert_se(sync_flags[0] == (DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ));
		if (fail_at != 1) {
			spa_assert_se(sync_flags[1] == (DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW));
			spa_assert_se(sync_flags[sync_calls-1] == (DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ));
		}
		if (sync_calls == 4)
			spa_assert_se(sync_flags[2] == (DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW));
		clear_fixture(&fixture);
	}
	struct ndarray_access access = { 0 };
	struct pw_buffer *inputs[] = { &input.pw }, *outputs[] = { &output.pw };
	output.data.fd = dup(input.data.fd);
	spa_assert_se(output.data.fd >= 0);
	sync_calls = 0;
	spa_assert_se(ndarray_begin_access(&access, inputs, 1, outputs, 1) == -EINVAL);
	spa_assert_se(sync_calls == 2 && access.n_inputs == 0 && access.n_outputs == 0);
	close(output.data.fd);
	input.data.mapoffset = 4094;
	spa_assert_se(ndarray_sync_plane(&input.pw, false, &access) == -ERANGE);
	input.data.flags = SPA_DATA_FLAG_READABLE;
	spa_assert_se(ndarray_sync_plane(&input.pw, false, &access) == -ENOTSUP);
	fclose(in);
	fclose(out);
}
#endif

#ifdef PW_TEST_RDMA
int test_peer_transfer(int fd, void *payload, size_t bytes, bool write);

static int device_copy(void *data, uint64_t stream,
		const struct pw_ndarray_filter_buffer *inputs, uint32_t n_inputs,
		struct pw_ndarray_filter_buffer *outputs, uint32_t n_outputs)
{
	struct test_fixture *fixture = data;
	spa_assert_se(stream && n_inputs == 1 && n_outputs == 1);
	if (inputs->flags & PW_NDARRAY_FILTER_BUFFER_FLAG_INPUT_UNAVAILABLE) {
		spa_assert_se(!inputs->data && fixture->callbacks == 2);
		fixture->callbacks++;
		outputs->flags |= PW_NDARRAY_FILTER_BUFFER_FLAG_OUTPUT_UNAVAILABLE;
		return 0;
	}
	if (fixture->callbacks++ == 0) {
		outputs->flags |= PW_NDARRAY_FILTER_BUFFER_FLAG_OUTPUT_UNAVAILABLE;
		return 0;
	}
	return pw_rdma_device_copy(stream, (uintptr_t)outputs->data,
			(uintptr_t)inputs->data, inputs->size);
}

static int sparse_copy(void *data, uint64_t stream,
		const struct pw_ndarray_filter_buffer *inputs, uint32_t n_inputs,
		struct pw_ndarray_filter_buffer *outputs, uint32_t n_outputs)
{
	struct test_fixture *f = data;
	uint32_t camera = f->callbacks++;
	spa_assert_se(camera < 2 && n_inputs == 2 && n_outputs == 1);
	spa_assert_se(inputs[1 - camera].flags & PW_NDARRAY_FILTER_BUFFER_FLAG_INPUT_UNAVAILABLE);
	spa_assert_se(!inputs[1 - camera].data && inputs[camera].size == 4);
	return pw_rdma_device_copy(stream, (uintptr_t)outputs->data,
			(uintptr_t)inputs[camera].data, 4);
}

static void test_sparse_device(bool fifo)
{
	struct test_fixture f;
	struct test_buffer input[2], output, gap;
	struct test_queue second = { 0 };
	struct pw_rdma_pool *pool;
	uint32_t sizes[] = { 4, 4, 4, 4, 4, 4 };

	init_fixture(&f, PW_NDARRAY_FILTER_FLAG_INDEPENDENT_INPUTS |
			(fifo ? PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS : 0));
	struct ndarray_port camera = f.input;
	camera.data_index = camera.index = 1;
	camera.filter_port = &second;
	f.inputs[1] = f.data_inputs[1] = &camera;
	f.filter.n_inputs = f.filter.n_data_inputs = 2;
	f.filter.device_process = sparse_copy;
	spa_assert_se(pw_rdma_pool_new(sizes, 6, &pool) == 0);
	int fd[] = { pw_rdma_pool_export(pool, 3), pw_rdma_pool_export(pool, 4) };
	spa_assert_se(pw_rdma_stage_new(pool, 2, 1, &f.filter.stage) == 0);
	pw_rdma_stage_device(f.filter.stage, true);
	for (unsigned i = 0; i < 3; i++)
		spa_assert_se(pw_rdma_stage_port(f.filter.stage, i, 4) == 0);
	init_buffer(&output, 0);
	struct port_data port = { .port = &f.output };
	output.data.type = 1u << SPA_DATA_DmaBuf;
	filter_add_buffer(&f.filter, &port, &output.pw);
	init_buffer(&gap, 0);
	gap.data.type = SPA_DATA_DmaBuf;
	gap.data.data = NULL;
	gap.chunk.size = 0;
	make_available(&second, &gap);
	for (unsigned i = 0; i < 2; i++) {
		float value = 1.5f + i, observed;
		init_buffer(&input[i], 0);
		input[i].data.type = SPA_DATA_DmaBuf;
		input[i].data.data = NULL;
		input[i].data.flags = SPA_DATA_FLAG_READABLE;
		input[i].data.fd = fd[i];
		spa_assert_se(test_peer_transfer(input[i].data.fd, &value, 4, true) == 0);
		if (i == 1) {
			if (fifo)
				input[0].header.flags = SPA_META_HEADER_FLAG_GAP;
			else
				input[0].chunk.flags = SPA_CHUNK_FLAG_CORRUPTED;
			make_available(&f.input_queue, &input[0]);
		}
		make_available(i ? &second : &f.input_queue, &input[i]);
		if (i == 1)
			make_available(&second, &gap);
		make_available(&f.output_queue, &output);
		process(&f.filter, NULL);
		spa_assert_se(f.callbacks == i + 1 && f.output_queue.n_returned == i + 1);
		spa_assert_se(test_peer_transfer(output.data.fd, &observed, 4, false) == 0);
		spa_assert_se(observed == value);
	}
	spa_assert_se(second.n_returned == 3 && f.input_queue.n_returned == 2);
	close(fd[0]);
	close(fd[1]);
	pw_rdma_stage_remove(f.filter.stage, &output.pw);
	pw_rdma_stage_destroy(f.filter.stage);
	spa_assert_se(pw_rdma_pool_destroy(pool) == 0);
	clear_fixture(&f);
}

static void test_rdma(bool device)
{
	extern int test_failure;
	struct test_fixture fixture;
	struct test_buffer input, output;
	struct pw_rdma_pool *pool;
	uint32_t sizes[] = { 4, 4, 4, 4 };
	float value = 2.5f, observed;

	init_fixture(&fixture, device ? PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS : 0);
	init_buffer(&input, 0);
	init_buffer(&output, 0);
	spa_assert_se(pw_rdma_pool_new(sizes, 4, &pool) == 0);
	input.data.type = SPA_DATA_DmaBuf;
	input.data.data = NULL;
	input.data.flags = SPA_DATA_FLAG_READABLE;
	input.data.fd = pw_rdma_pool_export(pool, 2);
	spa_assert_se(test_peer_transfer(input.data.fd, &value, 4, true) == 0);
	spa_assert_se(pw_rdma_stage_new(pool, 1, 1, &fixture.filter.stage) == 0);
	extern int test_pinned, test_host_copies, test_device_copies;
	test_pinned = test_host_copies = test_device_copies = 0;
	if (device) {
		pw_rdma_stage_device(fixture.filter.stage, false);
		fixture.filter.device_process = device_copy;
	}
	spa_assert_se(pw_rdma_stage_port(fixture.filter.stage, 0, 4) == 0);
	spa_assert_se(pw_rdma_stage_port(fixture.filter.stage, 1, 4) == 0);
	spa_assert_se(pw_rdma_pool_destroy(pool) == -EBUSY);
	struct port_data port = { .port = &fixture.output };
	output.data.type = 1u << SPA_DATA_DmaBuf;
	filter_add_buffer(&fixture.filter, &port, &output.pw);
	spa_assert_se(output.data.type == SPA_DATA_DmaBuf && !output.data.data);
	int fd = output.data.fd;
	make_available(&fixture.output_queue, &output);
	fixture.retain_first_output = true;
	for (unsigned i = 0; i < 5; i++) {
		input.chunk.flags = i == 2 ? SPA_CHUNK_FLAG_CORRUPTED : 0;
		if (i == 2 || i == 4)
			make_available(&fixture.output_queue, &output);
		if (i == 4)
			test_failure = device ? 8 : 10;
		make_available(&fixture.input_queue, &input);
		process(&fixture.filter, NULL);
		spa_assert_se(input.pw.buffer == &input.spa && output.pw.buffer == &output.spa);
		spa_assert_se(output.chunk.size == (i == 1 || i == 3 ? 4 : 0));
		spa_assert_se(fixture.output_queue.n_returned == (i == 0 ? 0 : i < 3 ? 1 : 2));
		spa_assert_se(test_peer_transfer(fd, &observed, 4, false) == 0);
		spa_assert_se(observed == (i == 0 ? 0 : value));
	}
	spa_assert_se(fixture.callbacks == (device ? 5u : 4u) && fixture.input_queue.n_returned == 4);
	spa_assert_se(atomic_load(&fixture.filter.error) == -EIO);
	test_failure = 0;
	if (device)
		spa_assert_se(test_device_copies == 3 && !test_pinned && !test_host_copies);
	pw_rdma_stage_remove(fixture.filter.stage, &output.pw);
	spa_assert_se(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
	pw_rdma_stage_destroy(fixture.filter.stage);
	close(input.data.fd);
	spa_assert_se(pw_rdma_pool_destroy(pool) == 0);
	clear_fixture(&fixture);
}
#endif

int main(int argc SPA_UNUSED, char *argv[] SPA_UNUSED)
{
	pw_init(NULL, NULL);
#ifdef PW_TEST_RDMA
	test_rdma(false);
	test_rdma(true);
	test_sparse_device(false);
	test_sparse_device(true);
#endif
#ifdef __linux__
	test_mapped_dmabuf();
#endif
	test_default_admission_keeps_latest();
	test_fifo_admission_preserves_order_and_progress();
	test_fifo_retains_input_while_output_is_unavailable();
	test_fifo_progressive_output_reuses_buffer();
	test_removed_fifo_input_fails_instead_of_becoming_stale();
	test_removed_retained_output_fails_instead_of_becoming_stale();
	test_removed_stopped_unavailable_output_still_fails();
	test_removed_stopped_retained_input_still_fails();
	test_removed_prefetched_output_requires_stopped_unprepared();
	test_removed_stopped_prefetched_output_is_invalidated();
	pw_deinit();
	return 0;
}
