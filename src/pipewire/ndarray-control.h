/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <errno.h>
#include <pipewire/run-control.h>

/* Owner-loop decisions for parsed v1 requests. Admission history is
 * independent of which status the host last published. */
static inline int ndarray_take_token(int64_t token, int64_t *last)
{
	if (token <= *last)
		return token == *last ? -EALREADY : -ESTALE;
	*last = token;
	return 0;
}

/* Return 1 to change activation, 0 to acknowledge the current state,
 * or a negative error. A pending Run takes precedence even over a replay. */
static inline int ndarray_admit_run(const struct pw_ao_run_control_request *request,
		enum pw_ao_run_control_state actual,
		enum pw_ao_run_control_state *requested, int64_t *last)
{
	int res;

	if (*requested != PW_AO_RUN_CONTROL_STATE_UNKNOWN)
		return -EBUSY;
	res = ndarray_take_token(request->token, last);
	if (res < 0 || request->requested_state == actual)
		return res;
	*requested = request->requested_state;
	return 1;
}

/* A fresh Reset consumes its token even when busy or awaiting drain. */
static inline int ndarray_admit_reset(const struct pw_ao_reset_control_request *request,
		enum pw_ao_run_control_state actual,
		enum pw_ao_run_control_state requested, int64_t *last)
{
	int res = ndarray_take_token(request->token, last);

	if (res < 0)
		return res;
	if (actual != PW_AO_RUN_CONTROL_STATE_STOPPED ||
	    requested != PW_AO_RUN_CONTROL_STATE_UNKNOWN)
		return -EBUSY;
	return 0;
}
