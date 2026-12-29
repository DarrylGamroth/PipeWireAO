/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include "pwtest.h"

#include <pipewire/pipewire.h>

struct param_event {
	bool change_params;
	struct spa_param_info *param;
	uint32_t expected_flags;
	uint32_t merged_user;
	uint32_t updated_user;
};

static struct spa_param_info readable = SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_READ);
static struct spa_param_info writable = SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_READWRITE);

static const struct param_event events[] = {
	{ true, &readable, SPA_PARAM_INFO_READ, 1, 1 },
	{ true, &readable, SPA_PARAM_INFO_READ, 1, 0 },
	{ true, &writable, SPA_PARAM_INFO_READWRITE, 2, 1 },
	{ false, NULL, SPA_PARAM_INFO_READWRITE, 2, 1 },
	{ true, NULL, 0, 0, 0 },
	{ true, NULL, 0, 0, 0 },
	{ true, &readable, SPA_PARAM_INFO_READ, 1, 1 },
};

static void check_params(const struct spa_param_info *params, uint32_t count,
		const struct param_event *ev, bool reset)
{
	if (ev->expected_flags == 0) {
		pwtest_int_eq(count, 0u);
		pwtest_ptr_null(params);
		return;
	}
	pwtest_int_eq(count, 1u);
	pwtest_ptr_notnull(params);
	pwtest_int_eq(params[0].id, (uint32_t)SPA_PARAM_Props);
	pwtest_int_eq(params[0].flags, ev->expected_flags);
	pwtest_int_eq(params[0].user, reset ? ev->updated_user : ev->merged_user);
}

#define DEFINE_PARAM_TEST(kind, KIND)						\
PWTEST(kind ## _params)								\
{										\
	bool reset = pwtest_get_iteration(current_test) != 0;			\
	struct pw_ ## kind ## _info *info = NULL;				\
	uint64_t mask = 0;							\
	for (size_t i = 0; i < SPA_N_ELEMENTS(events); i++) {			\
		const struct param_event *ev = &events[i];			\
		struct pw_ ## kind ## _info update = {				\
			.change_mask = ev->change_params ?			\
				PW_ ## KIND ## _CHANGE_MASK_PARAMS :		\
				PW_ ## KIND ## _CHANGE_MASK_PROPS,		\
			.params = ev->param,					\
			.n_params = ev->param ? 1 : 0,				\
		};								\
		mask = reset ? update.change_mask : mask | update.change_mask;	\
		info = reset ? pw_ ## kind ## _info_update(info, &update) :	\
			pw_ ## kind ## _info_merge(info, &update, false);	\
		pwtest_ptr_notnull(info);					\
		pwtest_int_eq(info->change_mask, mask);				\
		check_params(info->params, info->n_params, ev, reset);		\
	}									\
	pw_ ## kind ## _info_free(info);					\
	return PWTEST_PASS;							\
}

DEFINE_PARAM_TEST(node, NODE)
DEFINE_PARAM_TEST(port, PORT)
DEFINE_PARAM_TEST(device, DEVICE)

PWTEST_SUITE(introspect)
{
	pwtest_add(node_params, PWTEST_ARG_RANGE, 0, 2);
	pwtest_add(port_params, PWTEST_ARG_RANGE, 0, 2);
	pwtest_add(device_params, PWTEST_ARG_RANGE, 0, 2);

	return PWTEST_PASS;
}
