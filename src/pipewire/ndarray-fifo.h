/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <pipewire/filter.h>
#include <pipewire/loop.h>

/* Only the data loop owns the loans. The main loop gets a coalesced
 * request for a driver cycle, never a buffer pointer. Clear the bit before
 * triggering so the next completed cycle can request another activation. */
static inline int ndarray_schedule_fifo_process(struct pw_loop *loop,
		struct spa_source *event, atomic_bool *scheduled)
{
	bool expected = false;
	int res;

	if (!atomic_compare_exchange_strong_explicit(scheduled, &expected, true,
			memory_order_acq_rel, memory_order_relaxed))
		return 0;
	res = pw_loop_signal_event(loop, event);
	if (res < 0)
		atomic_store_explicit(scheduled, false, memory_order_release);
	return res;
}

/* Return exactly the input held for this cycle. Output queueing has
 * different semantics: it publishes a sample. */
static inline void ndarray_recycle_input(void *port, struct pw_buffer **loan)
{
	pw_filter_queue_buffer(port, *loan);
	*loan = NULL;
}
