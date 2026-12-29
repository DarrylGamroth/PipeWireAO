/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Replace just the two pool operations so the same module code can be
 * exercised with partially populated sets of ports. */
#define pw_filter_dequeue_buffer test_dequeue
#define pw_filter_queue_buffer test_queue
#include "../modules/module-ndarray-filter-chain.c"

static struct pw_buffer *available[2], *returned[2];

struct pw_buffer *test_dequeue(void *data)
{
	struct port *port = data;
	struct pw_buffer *buffer;

	spa_assert_se(port->index < SPA_N_ELEMENTS(available));
	buffer = available[port->index];
	available[port->index] = NULL;
	return buffer;
}

int test_queue(void *data, struct pw_buffer *buffer)
{
	struct port *port = data;

	spa_assert_se(port->index < SPA_N_ELEMENTS(returned));
	spa_assert_se(returned[port->index] == NULL);
	returned[port->index] = buffer;
	return 0;
}

int main(void)
{
	struct port left = { .index = 0 }, right = { .index = 1 };
	struct port param = { .index = 2, .flags = SPA_FGN_PORT_FLAG_PARAMETER };
	/* The last input is a private feedback bridge. */
	struct port *ports[] = { &left, &right, &param, NULL };
	struct pw_buffer *held[SPA_N_ELEMENTS(ports)] = { 0 };
	struct impl host = { .fifo_inputs = true, .n_inputs = SPA_N_ELEMENTS(ports),
		.inputs = ports, .input_buffers = held };
	float value = 1;
	struct spa_chunk chunk = { .size = sizeof(value) };
	struct spa_data plane = { .data = &value, .maxsize = sizeof(value), .chunk = &chunk };
	struct spa_buffer spa = { .n_datas = 1, .datas = &plane };
	struct pw_buffer a = { .buffer = &spa }, b = { .buffer = &spa }, c = { .buffer = &spa };

	available[0] = &a;
	spa_assert_se(!fifo_backlog_ready(&host));
	available[0] = &b;
	available[1] = &c;
	spa_assert_se(fifo_backlog_ready(&host));
	spa_assert_se(held[0] == &a && held[1] == &c && available[0] == &b);
	recycle_cycle_inputs(&host);
	spa_assert_se(returned[0] == &a && returned[1] == &c);
	returned[0] = returned[1] = NULL;

	right.flags = SPA_FGN_PORT_FLAG_OPTIONAL;
	spa_assert_se(fifo_backlog_ready(&host) && held[0] == &b);
	recycle_cycle_inputs(&host);
	spa_assert_se(returned[0] == &b);
	left.flags = SPA_FGN_PORT_FLAG_OPTIONAL;
	spa_assert_se(!fifo_backlog_ready(&host));

	host.independent_inputs = true;
	left.flags = right.flags = 0;
	chunk.size = 0;
	available[1] = &c;
	spa_assert_se(!fifo_backlog_ready(&host) && returned[1] == &c);
	chunk.size = sizeof(value);
	available[1] = &a;
	spa_assert_se(fifo_backlog_ready(&host) && held[0] == NULL && held[1] == &a);
	return 0;
}
