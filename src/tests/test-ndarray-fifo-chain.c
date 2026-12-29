/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <pipewire/impl.h>
#include <pipewire/filter.h>

/* Test build of the module. Observe real filter loans and expose the output
 * port to the same data-loop capacity control as the standalone fixture. */
static void observe_listener(struct pw_filter *, struct spa_hook *,
		const struct pw_filter_events *, void *);
static struct pw_buffer *observe_dequeue(void *);
static int observe_queue(void *, struct pw_buffer *);
#define pw_filter_add_listener observe_listener
#define pw_filter_dequeue_buffer observe_dequeue
#define pw_filter_queue_buffer observe_queue
#include "../modules/module-ndarray-filter-chain.c"
#undef pw_filter_add_listener
#undef pw_filter_dequeue_buffer
#undef pw_filter_queue_buffer

static unsigned activation;

static void observe_process(void *data, struct spa_io_position *position)
{
	activation++;
	puts("NATIVE_ACTIVATION");
	process(data, position);
	fflush(stdout);
}

static void observe_listener(struct pw_filter *filter, struct spa_hook *listener,
		const struct pw_filter_events *events, void *data)
{
	static struct pw_filter_events observed;
	struct impl *impl = data;

	observed = *events;
	observed.process = observe_process;
	pw_context_set_object(impl->context, "fifo.filter", filter);
	pw_context_set_object(impl->context, "fifo.outputs", impl->outputs);
	pw_context_set_object(impl->context, "fifo.inputs", impl->inputs);
	pw_filter_add_listener(filter, listener, &observed, data);
}

static void trace_buffer(char event, struct pw_buffer *buffer)
{
	struct spa_meta_header *h = spa_buffer_find_meta_data(buffer->buffer,
			SPA_META_Header, sizeof(*h));
	spa_assert_se(h != NULL);
	printf("LOAN %c %u %p %"PRIu64" %u\n", event, activation, (void *)buffer, h->seq, h->offset);
}

static struct pw_buffer *observe_dequeue(void *data)
{
	struct port *port = data;
	struct pw_buffer *buffer = pw_filter_dequeue_buffer(port);

	if (buffer && port->direction == SPA_DIRECTION_INPUT)
		trace_buffer('D', buffer);
	return buffer;
}

static int observe_queue(void *data, struct pw_buffer *buffer)
{
	struct port *port = data;
	trace_buffer(port->direction == SPA_DIRECTION_INPUT ? 'R' : 'O', buffer);
	int res = pw_filter_queue_buffer(port, buffer);
	spa_assert_se(res == 0);
	return res;
}
