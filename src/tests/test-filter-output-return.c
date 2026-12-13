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

int main(int argc, char *argv[])
{
	struct filter filter = { 0 };
	struct stream output = { .direction = SPA_DIRECTION_OUTPUT };
	struct port port = { .stream = &output, .direction = SPA_DIRECTION_OUTPUT };
	struct spa_hook listener = { 0 };
	struct retry_capture capture = { 0 };
	uint32_t index;

	pw_init(&argc, &argv);
	test_timeout();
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
	pw_map_clear(&filter.ports[SPA_DIRECTION_OUTPUT]);
	pw_deinit();
	return 0;
}
