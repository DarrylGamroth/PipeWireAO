/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include <errno.h>

#include "pwtest.h"

#include <spa/node/command.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/parser.h>
#include <pipewire/pipewire.h>
#include <pipewire/filter.h>

struct fixture {
	struct pw_loop *loop;
	struct pw_core *observer;
	struct pw_node *node;
	const char *stage;
	int sync_seq, enum_seq;
	bool synced, portless, have_info;
	unsigned count, writes, commands;
	int32_t values[3];
};

static void timeout(void *data, uint64_t expirations SPA_UNUSED)
{
	struct fixture *f = data;
	pwtest_fail_with_msg("timeout during %s", f->stage);
}

static void core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct fixture *f = data;
	pwtest_fail_with_msg("%s core error on %u seq %d (%d) %s",
			f->stage, id, seq, res, message);
}

static void core_done(void *data, uint32_t id, int seq)
{
	struct fixture *f = data;
	if (id == PW_ID_CORE && seq == f->sync_seq)
		f->synced = true;
}

static const struct pw_core_events observer_events = {
	PW_VERSION_CORE_EVENTS,
	.done = core_done,
	.error = core_error,
};

static const struct pw_core_events owner_events = {
	PW_VERSION_CORE_EVENTS,
	.error = core_error,
};

static void dispatch(struct fixture *f)
{
	int res = pw_loop_iterate(f->loop, -1);
	if (res < 0 && res != -EINTR)
		pwtest_fail_with_msg("%s loop failed (%d)", f->stage, res);
}

static void roundtrip(struct fixture *f)
{
	f->synced = false;
	f->sync_seq = pw_core_sync(f->observer, PW_ID_CORE, 0);
	pwtest_int_ge(f->sync_seq, 0);
	while (!f->synced)
		dispatch(f);
}

static int32_t read_value(const struct spa_pod *param)
{
	int32_t value = 0;
	pwtest_ptr_notnull(param);
	pwtest_int_eq(spa_pod_parse_object(param, SPA_TYPE_OBJECT_Props, NULL,
			SPA_PROP_quality, SPA_POD_Int(&value)), 1);
	return value;
}

static void param_changed(void *data, void *port, uint32_t id, const struct spa_pod *param)
{
	struct fixture *f = data;
	if (id != SPA_PARAM_Props)
		return;
	pwtest_ptr_null(port);
	pwtest_int_eq(read_value(param), 99);
	f->writes++;
}

static void command(void *data, const struct spa_command *cmd)
{
	struct fixture *f = data;
	if (SPA_NODE_COMMAND_ID(cmd) == SPA_NODE_COMMAND_User)
		f->commands++;
}

static const struct pw_filter_events filter_events = {
	PW_VERSION_FILTER_EVENTS,
	.param_changed = param_changed,
	.command = command,
};

static void node_info(void *data, const struct pw_node_info *info)
{
	struct fixture *f = data;
	pwtest_int_ne(info->state, PW_NODE_STATE_ERROR);
	if (f->portless) {
		pwtest_int_eq(info->n_input_ports, 0u);
		pwtest_int_eq(info->n_output_ports, 0u);
		pwtest_int_ne(info->state, PW_NODE_STATE_RUNNING);
	}
	f->have_info = true;
}

static void node_param(void *data, int seq, uint32_t id, uint32_t index SPA_UNUSED,
		uint32_t next SPA_UNUSED, const struct spa_pod *param)
{
	struct fixture *f = data;
	pwtest_int_eq(id, (uint32_t)SPA_PARAM_Props);
	if (f->enum_seq >= 0)
		pwtest_int_eq(seq, f->enum_seq);
	pwtest_int_lt(f->count, SPA_N_ELEMENTS(f->values));
	if (!f->portless) {
		pwtest_ptr_notnull(param);
		pwtest_ptr_notnull(spa_pod_find_prop(param, NULL, SPA_PROP_volume));
		pwtest_ptr_notnull(spa_pod_find_prop(param, NULL, SPA_PROP_mute));
		f->count++;
	} else
		f->values[f->count++] = read_value(param);
}

static const struct pw_node_events node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = node_info,
	.param = node_param,
};

static const struct spa_pod *props(struct spa_pod_builder *b, int32_t value)
{
	return spa_pod_builder_add_object(b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
			SPA_PROP_quality, SPA_POD_Int(value));
}

static void enumerate(struct fixture *f)
{
	f->enum_seq = pw_node_enum_params(f->node, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
	pwtest_int_ge(f->enum_seq, 0);
	roundtrip(f);
	f->enum_seq = -1;
}

static void check_values(struct fixture *f, unsigned n, int32_t base)
{
	if (f->count != n)
		pwtest_fail_with_msg("%s expected %u records, got %u", f->stage, n, f->count);
	for (unsigned i = 0; i < n; i++)
		pwtest_int_eq(f->values[i], base + (int32_t)i);
	f->count = 0;
}

static void check_portless(struct fixture *f, struct pw_filter *filter, unsigned n)
{
	uint8_t buffer[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[3];
	uint32_t id = SPA_PARAM_Props;
	struct spa_command cmd = SPA_NODE_COMMAND_INIT(SPA_NODE_COMMAND_User);

	check_values(f, n, 10);
	f->stage = "initial subscription";
	pwtest_int_ge(pw_node_subscribe_params(f->node, &id, 1), 0);
	roundtrip(f);
	check_values(f, n, 10);

	f->stage = "replacement subscription";
	for (unsigned i = 0; i < n; i++)
		params[i] = props(&b, 20 + i);
	pwtest_int_ge(pw_filter_update_params(filter, NULL, params, n), 0);
	/* The update originates on a different connection. A sync on the
	 * observer alone cannot establish that the update has arrived. */
	while (f->count < n)
		dispatch(f);
	roundtrip(f);
	check_values(f, n, 20);
	f->stage = "replacement enumeration";
	enumerate(f);
	check_values(f, n, 20);

	f->stage = "set_param";
	pwtest_int_eq(f->writes, 0u);
	pwtest_int_ge(pw_node_set_param(f->node, id, 0, props(&b, 99)), 0);
	while (!f->writes)
		dispatch(f);
	roundtrip(f);
	pwtest_int_eq(f->writes, 1u);
	pwtest_int_eq(f->commands, 0u);
	f->stage = "User command";
	pwtest_int_ge(pw_node_send_command(f->node, &cmd), 0);
	while (!f->commands)
		dispatch(f);
	roundtrip(f);
	pwtest_int_eq(f->writes, 1u);
	pwtest_int_eq(f->commands, 1u);
}

/* Zero explicit records selects a real audio converter as the fallback. */
static void check_filter(unsigned n)
{
	struct fixture f = { .stage = "connect", .portless = n != 0, .enum_seq = -1 };
	struct spa_hook owner_listener, observer_listener, filter_listener, node_listener;
	struct pw_context *context;
	struct pw_core *owner;
	struct pw_filter *filter;
	struct pw_registry *registry;
	struct spa_source *timer;
	struct timespec deadline = { .tv_sec = 5 };
	uint8_t buffer[512];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[3];

	pw_init(NULL, NULL);
	f.loop = pw_loop_new(NULL);
	pwtest_ptr_notnull(f.loop);
	pw_loop_enter(f.loop);
	timer = pw_loop_add_timer(f.loop, timeout, &f);
	pwtest_ptr_notnull(timer);
	pwtest_int_ge(pw_loop_update_timer(f.loop, timer, &deadline, NULL, false), 0);
	context = pw_context_new(f.loop, NULL, 0);
	pwtest_ptr_notnull(context);
	owner = pw_context_connect(context, NULL, 0);
	f.observer = pw_context_connect(context, NULL, 0);
	pwtest_ptr_notnull(owner);
	pwtest_ptr_notnull(f.observer);
	pwtest_ptr_ne(owner, f.observer);
	pw_core_add_listener(owner, &owner_listener, &owner_events, &f);
	pw_core_add_listener(f.observer, &observer_listener, &observer_events, &f);
	filter = pw_filter_new(owner, "test-filter-props", NULL);
	pwtest_ptr_notnull(filter);
	pw_filter_add_listener(filter, &filter_listener, &filter_events, &f);
	if (!f.portless) {
		const struct spa_pod *format = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat,
				&SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32,
					.rate = 48000, .channels = 1, .position = { SPA_AUDIO_CHANNEL_MONO }));
		pwtest_ptr_notnull(pw_filter_add_port(filter, PW_DIRECTION_INPUT, 0, 0,
				pw_properties_new(PW_KEY_PORT_NAME, "input", NULL), &format, 1));
	}
	for (unsigned i = 0; i < n; i++)
		params[i] = props(&b, 10 + i);
	pwtest_int_ge(pw_filter_connect(filter, PW_FILTER_FLAG_INACTIVE, n ? params : NULL, n), 0);
	while (pw_filter_get_state(filter, NULL) == PW_FILTER_STATE_CONNECTING)
		dispatch(&f);
	pwtest_int_eq(pw_filter_get_state(filter, NULL), PW_FILTER_STATE_PAUSED);

	f.stage = "bind";
	registry = pw_core_get_registry(f.observer, PW_VERSION_REGISTRY, 0);
	pwtest_ptr_notnull(registry);
	/* Let the observer receive the global before binding its id. */
	roundtrip(&f);
	f.node = pw_registry_bind(registry, pw_filter_get_node_id(filter),
			PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
	pwtest_ptr_notnull(f.node);
	pw_node_add_listener(f.node, &node_listener, &node_events, &f);
	roundtrip(&f);
	pwtest_bool_true(f.have_info);
	f.stage = "initial enumeration";
	enumerate(&f);
	if (f.portless)
		check_portless(&f, filter, n);
	else
		pwtest_int_eq(f.count, 1u);
	pwtest_int_eq(pw_filter_get_state(filter, NULL), PW_FILTER_STATE_PAUSED);

	pw_proxy_destroy((struct pw_proxy *)f.node);
	pw_proxy_destroy((struct pw_proxy *)registry);
	pw_filter_destroy(filter);
	pw_core_disconnect(f.observer);
	pw_core_disconnect(owner);
	pw_context_destroy(context);
	pw_loop_destroy_source(f.loop, timer);
	pw_loop_leave(f.loop);
	pw_loop_destroy(f.loop);
	pw_deinit();
}

PWTEST(portless_single)
{
	check_filter(1);
	return PWTEST_PASS;
}

PWTEST(portless_multiple)
{
	check_filter(3);
	return PWTEST_PASS;
}

#ifdef TEST_AUDIOCONVERT
PWTEST(converter_props)
{
	check_filter(0);
	return PWTEST_PASS;
}
#endif

PWTEST_SUITE(filter_props)
{
	pwtest_add(portless_single, PWTEST_ARG_DAEMON);
	pwtest_add(portless_multiple, PWTEST_ARG_DAEMON);
#ifdef TEST_AUDIOCONVERT
	pwtest_add(converter_props, PWTEST_ARG_DAEMON);
#endif
	return PWTEST_PASS;
}
