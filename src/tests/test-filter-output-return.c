/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Exercise the actual filter output reuse method after a FIFO process kept
 * its input because no output buffer was available. */
#include <pipewire/log.h>

PW_LOG_TOPIC(log_filter, "pw.filter");

#include "../pipewire/filter.c"

void pw_log_log_object(enum spa_log_level level SPA_UNUSED,
		const struct spa_log_topic *topic SPA_UNUSED,
		const char *file SPA_UNUSED, int line SPA_UNUSED,
		const char *func SPA_UNUSED, uint32_t flags SPA_UNUSED,
		const void *object SPA_UNUSED)
{
	spa_assert_not_reached();
}

int pw_impl_node_trigger(struct pw_impl_node *node SPA_UNUSED)
{
	spa_assert_not_reached();
	return -ENOTSUP;
}

static bool waiting;
static unsigned finished;

void pw_impl_node_defer_completion(struct pw_impl_node *node SPA_UNUSED)
{
	waiting = true;
}

bool pw_impl_node_completion_current(struct pw_impl_node *node SPA_UNUSED)
{
	return waiting;
}

void pw_impl_node_complete(struct pw_impl_node *node SPA_UNUSED, int status)
{
	spa_assert(waiting && status == SPA_STATUS_NEED_DATA);
	waiting = false;
	finished++;
}

static void test_timeout(void)
{
	struct filter filter = { 0 };
	struct completion *c = &filter.completion;
	struct pw_impl_node node = { 0 };
	struct pw_node_activation follower = { .driver_id = 42, .active_driver_id = 42 };

	filter.this.node = &node;
	node.rt.target.activation = &follower;
	c->driver_id = 42;
	atomic_init(&c->generation, 1);
	atomic_init(&c->pending, true);
	c->waiting = true;
	c->submitted = 1;
	c->margin = 100;
	c->deadline = UINT64_MAX;
	pw_impl_node_defer_completion(NULL);
	spa_assert(!pw_filter_can_publish(&filter.this));
	follower.publication_window = PW_PUBLICATION_REQUESTED;
	spa_assert(!completion_eligible(&filter.this));
	spa_assert(!pw_filter_can_publish(&filter.this));
	pw_node_activation_open_window(&follower);
	follower.active_driver_id++;
	spa_assert(!pw_filter_can_publish(&filter.this));
	follower.active_driver_id--;
	spa_assert(pw_filter_can_publish(&filter.this));
	spa_assert(c->claim == &follower);
	spa_assert(!pw_node_activation_close_window(&follower));
	follower.publication_window = PW_PUBLICATION_OPEN;
	c->claim = NULL;
	spa_assert(pw_node_activation_close_window(&follower));
	spa_assert(!pw_filter_can_publish(&filter.this));
	pw_node_activation_open_window(&follower);
	completion_timeout(&filter, 1);
	spa_assert(finished == 0);
	atomic_fetch_add(&c->generation, 1);
	spa_assert(!pw_filter_can_publish(&filter.this));
	c->submitted = 2;
	c->deadline = completion_now();
	spa_assert(!pw_filter_can_publish(&filter.this));
	completion_timeout(&filter, 1);
	completion_timeout(&filter, 1);
	spa_assert(finished == 1 && c->pending && !c->waiting);
	spa_assert(pw_node_activation_close_window(&follower));
	/* A driver reset supersedes an outstanding deadline. The expired
	 * cycle cannot signal its old peers during the reset. */
	c->waiting = true;
	waiting = true;
	completion_timeout(&filter, 1);
	spa_assert(finished == 1 && !c->waiting && c->pending);
}

static int arm_timer(void *data SPA_UNUSED, struct spa_source *source SPA_UNUSED,
		struct timespec *value, struct timespec *interval SPA_UNUSED, bool absolute)
{
	spa_assert((value != NULL) == absolute);
	return value && value->tv_sec == 0 ? -EIO : 0;
}

static void drained_result(void *data, bool current)
{
	unsigned *calls = data;
	spa_assert(!current);
	(*calls)++;
}

static void test_reservation(void)
{
	static const struct spa_loop_utils_methods methods = {
		SPA_VERSION_LOOP_UTILS_METHODS, .update_timer = arm_timer,
	};
	struct spa_loop_utils utils = {
		.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils,
				SPA_VERSION_LOOP_UTILS, &methods, NULL),
	};
	struct pw_loop loop = { .utils = &utils };
	struct spa_source timer = { 0 }, io = { 0 };
	struct filter filter = { .data_loop = &loop };
	struct pw_impl_node node = { 0 };
	struct pw_node_activation follower = { .publication_window = PW_PUBLICATION_OPEN };
	struct completion *c = &filter.completion;

	unsigned calls = 0;
	int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

	spa_assert(fd >= 0);
	waiting = false;
	filter.this.node = &node;
	c->ready = drained_result;
	c->data = &calls;
	node.rt.target.activation = &follower;
	c->timer = &timer;
	c->io = &io;
	c->processing = true;
	c->deadline = 1;
	spa_assert_se(pw_filter_defer(&filter.this) == -EIO);
	spa_assert(!c->pending && !c->waiting);
	c->deadline = completion_now() + SPA_NSEC_PER_SEC;
	spa_assert_se(pw_filter_defer(&filter.this) == 0);
	spa_assert(c->pending && c->waiting);
	/* Submission can still fail synchronously in the process callback. */
	spa_assert(!waiting);
	pw_filter_cancel_defer(&filter.this);
	spa_assert(!c->pending && !c->waiting);

	/* The driver can stop either before reservation or after the
	 * worker starts. Both orderings must consume the notification. */
	for (int i = 0; i < 2; i++) {
		follower.publication_window = i == 0 ? PW_PUBLICATION_OPEN : PW_PUBLICATION_STOPPED;
		c->processing = true;
		spa_assert_se(pw_filter_defer(&filter.this) == 0);
		follower.publication_window = PW_PUBLICATION_STOPPED;
		c->processing = false;
		pw_impl_node_defer_completion(&node);
		spa_assert_se(eventfd_write(fd, 1) == 0);
		completion_ready(&filter, fd, SPA_IO_IN);
		completion_ready(&filter, fd, SPA_IO_IN);
		spa_assert(!c->pending && !c->waiting);
		spa_assert(calls == (unsigned)i + 1);
	}
	c->processing = true;
	follower.publication_window = PW_PUBLICATION_REQUESTED;
	spa_assert_se(pw_filter_defer(&filter.this) == -ENOTSUP);
	pw_node_activation_open_window(&follower);
	spa_assert_se(pw_filter_defer(&filter.this) == 0);
	pw_filter_cancel_defer(&filter.this);
	close(fd);
}

struct retry_capture {
	uint32_t requests;
};

static void filter_event(void *data, const struct spa_event *event)
{
	struct retry_capture *capture = data;

	if (SPA_NODE_EVENT_ID(event) == SPA_NODE_EVENT_RequestProcess)
		capture->requests++;
}

static const struct spa_node_events events = {
	SPA_VERSION_NODE_EVENTS,
	.event = filter_event,
};

static int reuse_converted(void *data, uint32_t port_id, uint32_t buffer_id)
{
	spa_assert_se(port_id == 3 && buffer_id == 1);
	*(bool *)data = true;
	return 0;
}

static void test_filter_time(void)
{
	struct filter f = { 0 };
	struct stream s = { .direction = SPA_DIRECTION_OUTPUT, .rate_size = 42 };
	struct pw_filter_port_info info = { .size = 99 };
	struct pw_time time = { .delay = 1, .buffered = 1 };

	f.this.state = PW_FILTER_STATE_STREAMING;
	f.port_info.now = 123;
	spa_assert_se(pw_filter_get_port_info(&f.this, s.user_data, &info,
				offsetof(struct pw_filter_port_info, size)) == 0);
	spa_assert_se(info.now == 123 && info.size == 99);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	spa_assert_se(pw_filter_get_time(&f.this, &time) == 0);
#pragma GCC diagnostic pop
	spa_assert_se(time.now == 123 && time.delay == 0 && time.buffered == 0);
}

#if defined(__linux__) && PTRDIFF_MAX > INT32_MAX
#include "test-wide-buffer-map.h"

static int use_wide_buffers(void *data, struct spa_buffer **buffers, uint32_t count)
{
	struct stream *stream = data;

	return stream_use_buffers(stream->filter, stream, 0, buffers, count);
}

static void test_wide_mapping(void)
{
	struct pw_context context = { .sc_pagesize = sysconf(_SC_PAGESIZE) };
	struct filter impl = { .context = &context };
	struct stream stream = { .filter = &impl, .direction = SPA_DIRECTION_INPUT,
		.flags = PW_FILTER_PORT_FLAG_MAP_BUFFERS };

	spa_hook_list_init(&impl.this.listener_list);
	check_wide_buffer_map(&stream, use_wide_buffers);
}
#endif

int main(int argc, char *argv[])
{
	struct filter filter = { 0 };
	struct stream output = { .direction = SPA_DIRECTION_OUTPUT };
	struct port port = { .stream = &output, .direction = SPA_DIRECTION_OUTPUT };
	struct spa_hook listener = { 0 };
	struct retry_capture capture = { 0 };
	bool reused = false;
	static const struct spa_node_methods methods = {
		SPA_VERSION_NODE_METHODS,
		.port_reuse_buffer = reuse_converted,
	};
	struct spa_node converter = { .iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Node,
				SPA_VERSION_NODE, &methods, &reused) };
	uint32_t index;

	pw_init(&argc, &argv);
#if defined(__linux__) && PTRDIFF_MAX > INT32_MAX
	test_wide_mapping();
#endif
	test_filter_time();
	spa_assert_se(offsetof(struct stream, user_data) % _Alignof(max_align_t) == 0);
	test_timeout();
	test_reservation();
	spa_hook_list_init(&filter.hooks);
	spa_hook_list_append(&filter.hooks, &listener, &events, &capture);
	pw_map_init(&filter.ports[SPA_DIRECTION_OUTPUT], 1, 1);
	spa_assert_se(pw_map_insert_new(&filter.ports[SPA_DIRECTION_OUTPUT],
			&port) == 0);
	output.n_buffers = 1;
	output.buffers[0].id = 0;
	filter.flags = PW_FILTER_FLAG_OUTPUT_RETURN_RETRY;
	spa_assert_se(impl_port_reuse_buffer(&filter, 0, 0) == 0);
	spa_ringbuffer_get_write_index(&output.dequeued.ring, &index);
	spa_assert_se(index == 1);
	spa_assert_se(capture.requests == 1);
	spa_assert_se(pop_queue(&output, &output.dequeued) == &output.buffers[0]);
	filter.flags = 0;
	spa_assert_se(impl_port_reuse_buffer(&filter, 0, 0) == 0);
	spa_assert_se(capture.requests == 1);
	spa_assert_se(impl_port_reuse_buffer(&filter, 0, 1) == -EINVAL);
	port.convert_id = 3;
	output.convert = &converter;
	spa_assert_se(impl_port_reuse_buffer(&filter, 0, 1) == 0);
	spa_assert_se(reused);
	pw_map_clear(&filter.ports[SPA_DIRECTION_OUTPUT]);
	pw_deinit();
	return 0;
}
