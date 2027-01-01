/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2020 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include "config.h"

#include <string.h>
#include <stdio.h>
#include <stdalign.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/utils/result.h>
#include <spa/utils/ringbuffer.h>
#include <spa/param/profiler.h>
#include <spa/node/event.h>

#define PW_API_PROFILER		SPA_EXPORT
#include <pipewire/private.h>
#include <pipewire/impl.h>
#include <pipewire/extensions/profiler.h>

/** \page page_module_profiler Profiler
 *
 * The profiler module provides a Profiler interface for applications that
 * can be used to receive profiling information.
 *
 * Use tools like pw-top and pw-profiler to collect profiling information
 * about the pipewire graph.
 *
 * PipeWireAO streams and filters may attach a profiler timing buffer.
 * Set profiler.mode before binding. All modes receive latency histograms.
 * "latency" requests only those histograms. "cycles" enables driver hooks,
 * "frames" requests detailed node timings, and "trace" requests both.
 * Unspecified means trace.
 * The main loop collects node events while a profiler is bound. Observers
 * receive SPA_PROFILER_nodeTiming objects separately from cycle objects.
 * The module adds the sender's global ID and serial and checks node read
 * access per subscriber. The cycle interval does not sample node timings.
 *
 * ## Module Name
 *
 * `libpipewire-module-profiler`
 *
 * ## Module Options
 *
 * - `profile.interval.ms`: Can be used to avoid gathering profiling information
 *			    on every processing cycle. This allows trading off
 *			    CPU usage for profiling accuracy. Default 0
 *
 * ## Config override
 *
 * A `module.profiler.args` config section can be added
 * to override the module arguments.
 *
 *\code{.unparsed}
 * # ~/.config/pipewire/pipewire.conf.d/my-profiler-args.conf
 *
 * module.profiler.args = {
 *     #profile.interval.ms = 10
 * }
 *\endcode
 *
 * ## Example configuration
 *
 * The module is usually added to the config file of the main pipewire daemon.
 *
 *\code{.unparsed}
 * context.modules = [
 * { name = libpipewire-module-profiler
 *   args = {
 *       #profile.interval.ms = 0
 *   }
 * }
 * ]
 *\endcode
 *
 * ## See also
 *
 * - `pw-top`: a tool to display realtime profiler data
 * - `pw-profiler`: a tool to collect and render profiler data
 */

#define NAME "profiler"

PW_LOG_TOPIC(mod_topic, "mod." NAME);
#define PW_LOG_TOPIC_DEFAULT mod_topic

#define TMP_BUFFER		(16 * 1024)
#define DATA_BUFFER		(32 * 1024)
#define FLUSH_BUFFER		(8 * 1024)

int pw_protocol_native_ext_profiler_init(struct pw_context *context);

#define pw_profiler_resource(r,m,v,...)      \
	pw_resource_call(r,struct pw_profiler_events,m,v,__VA_ARGS__)

#define pw_profiler_resource_profile(r,...)        \
        pw_profiler_resource(r,profile,0,__VA_ARGS__)

#define DEFAULT_INTERVAL	0

#define MODULE_USAGE	"( profile.interval.ms=<minimum interval for sampling data (in ms) ) "

static const struct spa_dict_item module_props[] = {
	{ PW_KEY_MODULE_AUTHOR, "Wim Taymans <wim.taymans@gmail.com>" },
	{ PW_KEY_MODULE_DESCRIPTION, "Generate Profiling data" },
	{ PW_KEY_MODULE_USAGE, MODULE_USAGE },
	{ PW_KEY_MODULE_VERSION, PACKAGE_VERSION },
};

struct node {
	struct spa_list link;
	struct impl *impl;

	struct pw_impl_node *node;
	struct spa_hook node_rt_listener;

	int64_t count;
	struct spa_ringbuffer buffer;
	uint8_t tmp[TMP_BUFFER];
	uint8_t data[DATA_BUFFER];

	uint64_t last_profile_time;

	unsigned enabled:1;
};

struct impl {
	struct pw_context *context;
	struct pw_properties *properties;

	struct pw_loop *main_loop;

	struct spa_hook context_listener;
	struct spa_hook module_listener;

	struct pw_global *global;
	struct spa_hook global_listener;

	struct spa_list node_list, sources;
	uint64_t timing_buffer[SPA_PROFILER_TIMING_MAX_BYTES / 8 + 16];

	uint32_t busy, cycles, traces;
	struct spa_source *flush_event;
	unsigned int listening:1;

	uint8_t *flush;
	size_t flush_size;

	uint32_t interval;
};

enum profile_mode { LATENCY = 0, CYCLES = 1, FRAMES = 2, TRACE = CYCLES | FRAMES };

struct resource_data {
	enum profile_mode mode;
	struct impl *impl;

	struct pw_resource *resource;
	struct spa_hook resource_listener;
};

static void do_flush_event(void *data, uint64_t count)
{
	struct impl *impl = data;
	struct pw_resource *resource;
	struct node *n;
	uint32_t total = 0;
	struct spa_pod_struct *p;

	p = (struct spa_pod_struct *)impl->flush;

	spa_list_for_each(n, &impl->node_list, link) {
		int32_t avail;
		uint32_t idx;

		avail = spa_ringbuffer_get_read_index(&n->buffer, &idx);

		pw_log_trace("%p: node:%p avail %d", n, impl, avail);

		if (avail > 0) {
			size_t size = total + avail + sizeof(struct spa_pod_struct);
			if (size > impl->flush_size) {
				uint8_t *flush;
				flush = realloc(impl->flush, size);
				if (flush == NULL) {
					pw_log_warn("%p: failed to realloc flush size %zu", impl, impl->flush_size);
					continue;
				}
				impl->flush = flush;
				impl->flush_size = size;
				pw_log_debug("%p: new flush buffer size %zu", impl, impl->flush_size);
				p = (struct spa_pod_struct *)impl->flush;
			}
			spa_ringbuffer_read_data(&n->buffer, n->data, DATA_BUFFER,
					idx % DATA_BUFFER,
					SPA_PTROFF(p, sizeof(struct spa_pod_struct) + total, void),
					avail);
			total += avail;
			spa_ringbuffer_read_update(&n->buffer, idx + avail);
		}
	}

	*p = SPA_POD_INIT_Struct(total);

	spa_list_for_each(resource, &impl->global->resource_list, link)
		if (((struct resource_data *)pw_resource_get_user_data(resource))->mode & CYCLES)
			pw_profiler_resource_profile(resource, &p->pod);
}

static void update_denom(struct spa_fraction *frac, uint32_t denom)
{
	if (frac->denom != 0)
		frac->num = frac->num * denom / frac->denom;
	frac->denom = denom;
}

static void context_do_profile(void *data)
{
	struct node *n = data;
	struct pw_impl_node *node = n->node;
	struct impl *impl = n->impl;
	struct spa_pod_builder b;
	struct spa_pod_frame f[2];
	uint32_t id = node->info.id;
	struct pw_node_activation *a = node->rt.target.activation;
	struct spa_io_position *pos = &a->position;
	struct pw_node_target *t;
	uint64_t signal_time;
	int32_t filled;
	uint32_t idx, avail;

	if (SPA_FLAG_IS_SET(pos->clock.flags, SPA_IO_CLOCK_FLAG_FREEWHEEL))
		return;

	signal_time = pw_node_activation_get_signal_time(a);
	if (signal_time - n->last_profile_time < impl->interval)
		goto done;

	n->last_profile_time = signal_time;

	spa_pod_builder_init(&b, n->tmp, sizeof(n->tmp));
	spa_pod_builder_push_object(&b, &f[0],
			SPA_TYPE_OBJECT_Profiler, 0);

	spa_pod_builder_prop(&b, SPA_PROFILER_info, 0);
	spa_pod_builder_add_struct(&b,
			SPA_POD_Long(n->count),
			SPA_POD_Float(a->cpu_load[0]),
			SPA_POD_Float(a->cpu_load[1]),
			SPA_POD_Float(a->cpu_load[2]),
			SPA_POD_Int(a->xrun_count));

	spa_pod_builder_prop(&b, SPA_PROFILER_clock, 0);
	spa_pod_builder_add_struct(&b,
			SPA_POD_Int(pos->clock.flags),
			SPA_POD_Int(pos->clock.id),
			SPA_POD_String(pos->clock.name),
			SPA_POD_Long(pos->clock.nsec),
			SPA_POD_Fraction(&pos->clock.rate),
			SPA_POD_Long(pos->clock.position),
			SPA_POD_Long(pos->clock.duration),
			SPA_POD_Long(pos->clock.delay),
			SPA_POD_Double(pos->clock.rate_diff),
			SPA_POD_Long(pos->clock.next_nsec),
			SPA_POD_Int(pos->state),
			SPA_POD_Int(pos->clock.cycle),
			SPA_POD_Long(pos->clock.xrun));

	spa_pod_builder_prop(&b, SPA_PROFILER_driverBlock, 0);
	spa_pod_builder_add_struct(&b,
			SPA_POD_Int(id),
			SPA_POD_String(node->name),
			SPA_POD_Long(a->prev_signal_time),
			SPA_POD_Long(signal_time),
			SPA_POD_Long(a->awake_time),
			SPA_POD_Long(a->finish_time),
			SPA_POD_Int(a->status),
			SPA_POD_Fraction(&node->latency),
			SPA_POD_Int(a->xrun_count),
			SPA_POD_Int(a->state[0].pending),
			SPA_POD_Int(a->state[0].required));

	spa_list_for_each(t, &node->rt.target_list, link) {
		struct pw_impl_node *tn = t->node;
		struct pw_node_activation *ta = t->activation;
		struct spa_fraction latency;
		bool async;
		int64_t prev_signal_time, target_signal_time;

		if (t->id == id)
			continue;

		if (tn != NULL) {
			latency = tn->latency;
			if (tn->force_quantum != 0)
				latency.num = tn->force_quantum;
			if (tn->force_rate != 0)
				update_denom(&latency, tn->force_rate);
			else if (tn->rate.denom != 0)
				update_denom(&latency, tn->rate.denom);
			async = tn->async;
			prev_signal_time = tn->rt.target.activation->prev_signal_time;
		} else {
			spa_zero(latency);
			async = false;
			prev_signal_time = ta->prev_signal_time;
		}
		target_signal_time = async ? ta->prev_signal_time :
			pw_node_activation_get_signal_time(ta);

		spa_pod_builder_prop(&b, SPA_PROFILER_followerBlock, 0);
		spa_pod_builder_add_struct(&b,
			SPA_POD_Int(t->id),
			SPA_POD_String(t->name),
			SPA_POD_Long(prev_signal_time),
			SPA_POD_Long(target_signal_time),
			SPA_POD_Long(async ? ta->prev_awake_time : ta->awake_time),
			SPA_POD_Long(async ? ta->prev_finish_time : ta->finish_time),
			SPA_POD_Int(ta->status),
			SPA_POD_Fraction(&latency),
			SPA_POD_Int(ta->xrun_count),
			SPA_POD_Bool(async),
			SPA_POD_Int(ta->state[0].pending),
			SPA_POD_Int(ta->state[0].required));

		if (tn && tn->driver) {
			struct spa_io_position *tpos = &tn->rt.target.activation->position;
			spa_pod_builder_prop(&b, SPA_PROFILER_followerClock, 0);
			spa_pod_builder_add_struct(&b,
				SPA_POD_Int(tpos->clock.id),
				SPA_POD_String(tpos->clock.name),
				SPA_POD_Long(tpos->clock.nsec),
				SPA_POD_Fraction(&tpos->clock.rate),
				SPA_POD_Long(tpos->clock.position),
				SPA_POD_Long(tpos->clock.duration),
				SPA_POD_Long(tpos->clock.delay),
				SPA_POD_Double(tpos->clock.rate_diff),
				SPA_POD_Long(tpos->clock.next_nsec),
				SPA_POD_Long(tpos->clock.xrun));
		}
	}
	spa_pod_builder_pop(&b, &f[0]);

	if (b.state.offset > sizeof(n->tmp))
		goto done;

	filled = spa_ringbuffer_get_write_index(&n->buffer, &idx);
	if (filled < 0 || filled > DATA_BUFFER) {
		pw_log_warn("%p: queue xrun %d", impl, filled);
		goto done;
	}
	avail = DATA_BUFFER - filled;
	if (avail < b.state.offset) {
		pw_log_warn("%p: queue full %d < %d", impl, avail, b.state.offset);
		goto done;
	}
	spa_ringbuffer_write_data(&n->buffer,
			n->data, DATA_BUFFER,
			idx % DATA_BUFFER,
			b.data, b.state.offset);
	spa_ringbuffer_write_update(&n->buffer, idx + b.state.offset);

	pw_loop_signal_event(impl->main_loop, impl->flush_event);
done:
	n->count++;
}

static const struct pw_impl_node_rt_events node_rt_events = {
	PW_VERSION_IMPL_NODE_RT_EVENTS,
	.complete = context_do_profile,
	.incomplete = context_do_profile,
};

static void enable_node_profiling(struct node *n, bool enabled)
{
	if (enabled && !n->enabled) {
		pw_node_activation_update_flag(n->node->rt.target.activation,
				PW_NODE_ACTIVATION_FLAG_PROFILER, true);
		pw_impl_node_add_rt_listener(n->node, &n->node_rt_listener, &node_rt_events, n);
	} else if (!enabled && n->enabled) {
		pw_node_activation_update_flag(n->node->rt.target.activation,
				PW_NODE_ACTIVATION_FLAG_PROFILER, false);
		pw_impl_node_remove_rt_listener(n->node, &n->node_rt_listener);
	}
	n->enabled = enabled;
}

/* Frame sources and controllers can be followers. Keep these main-loop
 * listeners separate from the driver's realtime cycle hooks. */
struct timing_source {
	struct spa_list link;
	struct impl *impl;
	struct pw_global *global;
	struct pw_impl_node *node;
	struct spa_hook listener;
};

static void timing_event(void *data, const struct spa_event *event)
{
	struct timing_source *s = data;
	struct impl *impl = s->impl;
	const struct spa_pod_prop *p;
	const void *bytes;
	uint64_t kind;
	uint32_t len;
	struct pw_resource *resource;
	struct spa_pod_frame outer, object, value;
	struct spa_pod_builder b;
	struct spa_pod *pod;

	if (!impl->busy || !impl->global || SPA_NODE_EVENT_ID(event) != SPA_NODE_EVENT_User)
		return;
	p = spa_pod_find_prop(&event->pod, NULL, SPA_EVENT_NODE_profile);
	if (!p || spa_pod_get_bytes(&p->value, &bytes, &len) < 0 ||
			len < 200 || len > SPA_PROFILER_TIMING_MAX_BYTES || len % 8)
		return;
	memcpy(&kind, bytes, sizeof(kind));
	if (kind != SPA_PROFILER_TIMING_LATENCY && kind != SPA_PROFILER_TIMING_HISTOGRAM && !impl->traces)
		return;
	/* Identity and access come from the node global, never the producer. */
	spa_pod_builder_init(&b, impl->timing_buffer, sizeof(impl->timing_buffer));
	spa_pod_builder_push_struct(&b, &outer);
	spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_Profiler, 0);
	spa_pod_builder_prop(&b, SPA_PROFILER_nodeTiming, 0);
	spa_pod_builder_push_struct(&b, &value);
	spa_pod_builder_int(&b, pw_global_get_id(s->global));
	spa_pod_builder_long(&b, pw_global_get_serial(s->global));
	spa_pod_builder_bytes(&b, bytes, len);
	spa_pod_builder_pop(&b, &value);
	spa_pod_builder_pop(&b, &object);
	pod = spa_pod_builder_pop(&b, &outer);
	if (!pod)
		return;
	spa_list_for_each(resource, &impl->global->resource_list, link)
		if ((kind == SPA_PROFILER_TIMING_LATENCY || kind == SPA_PROFILER_TIMING_HISTOGRAM ||
				(((struct resource_data *)pw_resource_get_user_data(resource))->mode & FRAMES)) &&
				(pw_global_get_permissions(s->global, pw_resource_get_client(resource)) & PW_PERM_R))
			pw_profiler_resource_profile(resource, pod);
}

static const struct pw_impl_node_events timing_events = {
	PW_VERSION_IMPL_NODE_EVENTS,
	.event = timing_event,
};

static void timing_enable(struct timing_source *s, bool enabled)
{
	if (s->node->rt.target.activation) {
		pw_node_activation_update_flag(s->node->rt.target.activation,
				PW_NODE_ACTIVATION_FLAG_LATENCY, enabled);
		pw_node_activation_update_flag(s->node->rt.target.activation,
				PW_NODE_ACTIVATION_FLAG_TIMING, enabled && s->impl->traces);
	}
}

static void timing_remove(struct timing_source *s)
{
	timing_enable(s, false);
	spa_hook_remove(&s->listener);
	spa_list_remove(&s->link);
	free(s);
}

static void global_added(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct timing_source *s;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return;
	if ((s = calloc(1, sizeof(*s))) == NULL)
		return;
	s->impl = impl;
	s->global = global;
	s->node = pw_global_get_object(global);
	spa_list_append(&impl->sources, &s->link);
	pw_impl_node_add_listener(s->node, &s->listener, &timing_events, s);
	timing_enable(s, impl->busy > 0);
}

static int add_existing(void *data, struct pw_global *global)
{
	global_added(data, global);
	return 0;
}

static void global_removed(void *data, struct pw_global *global)
{
	struct impl *impl = data;
	struct timing_source *s;
	spa_list_for_each(s, &impl->sources, link)
		if (s->global == global) {
			timing_remove(s);
			break;
		}
}

static void enable_profiling(struct impl *impl, bool enabled)
{
	struct node *n;
	struct timing_source *s;
	spa_list_for_each(s, &impl->sources, link)
		timing_enable(s, enabled);
	spa_list_for_each(n, &impl->node_list, link)
		enable_node_profiling(n, enabled && impl->cycles);
}

static void context_driver_added(void *data, struct pw_impl_node *node)
{
	struct impl *impl = data;
	struct node *n;

	n = calloc(1, sizeof(*n));
	if (n == NULL)
		return;

	n->impl = impl;
	n->node = node;
	spa_list_append(&impl->node_list, &n->link);
	spa_ringbuffer_init(&n->buffer);

	if (impl->cycles > 0)
		enable_node_profiling(n, true);
}

static struct node *find_node(struct impl *impl, struct pw_impl_node *node)
{
	struct node *n;
	spa_list_for_each(n, &impl->node_list, link) {
		if (n->node == node)
			return n;
	}
	return NULL;
}

static void context_driver_removed(void *data, struct pw_impl_node *node)
{
	struct impl *impl = data;
	struct node *n;

	n = find_node(impl, node);
	if (n == NULL)
		return;

	enable_node_profiling(n, false);
	spa_list_remove(&n->link);
	free(n);
}

static const struct pw_context_events context_events = {
	PW_VERSION_CONTEXT_EVENTS,
	.global_added = global_added,
	.global_removed = global_removed,
	.driver_added = context_driver_added,
	.driver_removed = context_driver_removed,
};

static void stop_listener(struct impl *impl)
{
	if (impl->listening) {
		enable_profiling(impl, false);
		impl->listening = false;
	}
}

static void resource_destroy(void *data)
{
	struct resource_data *r = data;
	struct impl *impl = r->impl;
	impl->traces -= (r->mode & FRAMES) != 0;
	impl->cycles -= (r->mode & CYCLES) != 0;
	if (--impl->busy == 0)
		stop_listener(impl);
	else if (impl->listening)
		enable_profiling(impl, true);
}

static const struct pw_resource_events resource_events = {
	PW_VERSION_RESOURCE_EVENTS,
	.destroy = resource_destroy,
};

static int
global_bind(void *object, struct pw_impl_client *client, uint32_t permissions,
            uint32_t version, uint32_t id)
{
	struct impl *impl = object;
	struct pw_global *global = impl->global;
	struct pw_resource *resource;
	struct resource_data *data;
	const char *mode = pw_properties_get(pw_impl_client_get_properties(client), PW_KEY_PROFILER_MODE);
	enum profile_mode requested;

	if (!mode || spa_streq(mode, "trace"))
		requested = TRACE;
	else if (spa_streq(mode, "cycles"))
		requested = CYCLES;
	else if (spa_streq(mode, "frames"))
		requested = FRAMES;
	else if (spa_streq(mode, "latency"))
		requested = LATENCY;
	else
		return -EINVAL;

	resource = pw_resource_new(client, id, permissions,
			PW_TYPE_INTERFACE_Profiler, version, sizeof(*data));
        if (resource == NULL)
                return -errno;

	data = pw_resource_get_user_data(resource);
	data->mode = requested;
	data->impl = impl;
	data->resource = resource;
	pw_global_add_resource(global, resource);

	pw_resource_add_listener(resource, &data->resource_listener,
			&resource_events, data);

	impl->busy++;
	impl->cycles += (requested & CYCLES) != 0;
	impl->traces += (requested & FRAMES) != 0;
	impl->listening = true;
	enable_profiling(impl, true);
	return 0;
}

static void impl_destroy(struct impl *impl)
{
	struct timing_source *s;

	if (impl->global != NULL)
		pw_global_destroy(impl->global);

	if (impl->context != NULL)
		spa_hook_remove(&impl->context_listener);
	spa_list_consume(s, &impl->sources, link)
		timing_remove(s);

	if (impl->flush_event != NULL)
		pw_loop_destroy_source(impl->main_loop, impl->flush_event);

	pw_properties_free(impl->properties);
	free(impl->flush);
	free(impl);
}

static void module_destroy(void *data)
{
	struct impl *impl = data;
	spa_hook_remove(&impl->module_listener);
	impl_destroy(impl);
}

static const struct pw_impl_module_events module_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = module_destroy,
};

static void global_destroy(void *data)
{
	struct impl *impl = data;

	stop_listener(impl);

	spa_hook_remove(&impl->global_listener);
	impl->global = NULL;
}

static const struct pw_global_events global_events = {
	PW_VERSION_GLOBAL_EVENTS,
	.destroy = global_destroy,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	struct pw_properties *props;
	struct impl *impl;
	int res;

	PW_LOG_TOPIC_INIT(mod_topic);

	impl = calloc(1, sizeof(struct impl));
	if (impl == NULL)
		return -errno;

	spa_list_init(&impl->sources);
	impl->flush_size = FLUSH_BUFFER + sizeof(struct spa_pod_struct);
	impl->flush = malloc(impl->flush_size);
	if (impl->flush == NULL)
		goto error;

	spa_list_init(&impl->node_list);
	pw_protocol_native_ext_profiler_init(context);

	pw_log_debug("module %p: new %s", impl, args);

	if (args)
		props = pw_properties_new_string(args);
	else
		props = pw_properties_new(NULL, NULL);

	impl->context = context;
	pw_context_add_listener(impl->context,
			&impl->context_listener,
			&context_events, impl);
	pw_context_for_each_global(context, add_existing, impl);

	impl->properties = props;
	impl->main_loop = pw_context_get_main_loop(impl->context);

	pw_context_conf_update_props(context, "module."NAME".args", props);

	impl->interval = SPA_NSEC_PER_MSEC *
		pw_properties_get_uint32(props, "profile.interval.ms", DEFAULT_INTERVAL);

	pw_properties_set(props, PW_KEY_PROFILER_MODES, "latency,cycles,trace,frames");
	impl->global = pw_global_new(context,
			PW_TYPE_INTERFACE_Profiler,
			PW_VERSION_PROFILER,
			PW_PROFILER_PERM_MASK,
			pw_properties_copy(props),
			global_bind, impl);
	if (impl->global == NULL)
		goto error;

	pw_properties_setf(impl->properties, PW_KEY_OBJECT_ID, "%u", pw_global_get_id(impl->global));
	pw_properties_setf(impl->properties, PW_KEY_OBJECT_SERIAL, "%"PRIu64,
			pw_global_get_serial(impl->global));

	impl->flush_event = pw_loop_add_event(impl->main_loop, do_flush_event, impl);
	if (impl->flush_event == NULL)
		goto error;

	pw_impl_module_add_listener(module, &impl->module_listener, &module_events, impl);

	pw_impl_module_update_properties(module, &SPA_DICT_INIT_ARRAY(module_props));

	pw_global_register(impl->global);

	pw_global_add_listener(impl->global, &impl->global_listener, &global_events, impl);

	return 0;

error:
	res = -errno;
	impl_destroy(impl);
	return res;
}
