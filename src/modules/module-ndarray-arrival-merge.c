/* PipeWire */
/* SPDX-License-Identifier: MIT */

/**
 * \page page_module_ndarray_arrival_merge NDArray arrival merge
 *
 * Publish complete, same-format NDArray arrivals in PipeWire process order.
 * Arrivals visible in the same cycle are ordered by input declaration.
 * See docs/ndarray-arrival-merge.md for configuration and queue semantics.
 */

#include <stdatomic.h>
#include <unistd.h>

#include <spa/buffer/meta-json.h>
#include <spa/debug/types.h>
#include <spa/param/buffers.h>
#include <spa/param/format-types.h>
#include <spa/param/ndarray-utils.h>
#include <spa/utils/result.h>

#include <pipewire/filter.h>
#include <pipewire/impl.h>

#define MAX_INPUTS 32u
#define MAX_QUEUE_BUFFERS 1024u
#define MAX_QUEUE_BYTES (64u * 1024u * 1024u)

PW_LOG_TOPIC_STATIC(mod_topic, "mod.ndarray-arrival-merge");
#define PW_LOG_TOPIC_DEFAULT mod_topic

struct sample {
	struct spa_meta metas[SPA_META_MAX_RECORDS];
	uint32_t n_metas;
	int32_t flags;
};

struct impl {
	struct pw_core *core;
	struct pw_filter *filter;
	struct spa_hook filter_listener;
	struct spa_hook core_listener;
	struct spa_hook module_listener;
	struct pw_loop *main_loop;
	struct spa_source *error_event;
	atomic_int error;
	atomic_bool reset;
	atomic_bool output_ready;

	struct spa_ndarray_info format;
	char *schema;
	struct spa_meta_profile metadata;
	size_t payload_size;
	size_t storage_stride;
	int64_t stride;

	uint32_t n_inputs;
	void *inputs[MAX_INPUTS];
	void *output;
	struct sample *samples;
	uint8_t *storage;
	uint32_t capacity;
	uint32_t head;
	uint32_t count;
};

static int parse_format(struct impl *impl, const struct pw_properties *props)
{
	struct spa_ndarray_info *format = &impl->format;
	const char *element = pw_properties_get(props, "element-type");
	const char *shape = pw_properties_get(props, "shape");
	const char *layout = pw_properties_get(props, "layout");
	const char *rate = pw_properties_get(props, "rate");
	struct spa_json root, array;
	const char *value;
	int len, res;
	uint32_t axis;

	if (element == NULL || shape == NULL || layout == NULL)
		return -EINVAL;
	format->element_type = spa_debug_type_find_type_short(spa_type_element_type, element);
	if (spa_streq(layout, "row-major"))
		format->layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR;
	else if (spa_streq(layout, "column-major"))
		format->layout = SPA_NDARRAY_LAYOUT_COLUMN_MAJOR;
	else
		return -EINVAL;
	if (rate != NULL) {
		const char *slash = strchr(rate, '/');
		if (slash == NULL ||
		    spa_meta_json_uint(rate, slash - rate, &format->rate.num) < 0 ||
		    !spa_atou32(slash + 1, &format->rate.denom, 10) ||
		    format->rate.num == 0 || format->rate.denom == 0)
			return -EINVAL;
	}
	spa_json_init(&root, shape, strlen(shape));
	if (spa_json_enter_array(&root, &array) <= 0)
		return -EINVAL;
	while ((len = spa_json_next(&array, &value)) > 0) {
		if (format->n_dimensions == SPA_NDARRAY_MAX_DIMENSIONS ||
		    spa_meta_json_uint(value, len, &format->shape[format->n_dimensions]) < 0)
			return -EINVAL;
		format->n_dimensions++;
	}
	if (len < 0 || spa_json_next(&root, &value) != 0)
		return -EINVAL;
	if ((res = spa_ndarray_info_get_size(format, &impl->payload_size)) < 0)
		return res;
	if (impl->payload_size > MAX_QUEUE_BYTES)
		return -E2BIG;
	axis = format->layout == SPA_NDARRAY_LAYOUT_ROW_MAJOR ? format->n_dimensions - 1 : 0;
	impl->stride = (int64_t)format->shape[axis] * spa_element_type_size(format->element_type);
	return 0;
}

static int prepare_queue(struct impl *impl, const struct pw_properties *props)
{
	const char *value = pw_properties_get(props, "queue.max-buffers");
	long page_size = sysconf(_SC_PAGESIZE);
	int res;

	impl->capacity = 32;
	if (value != NULL && (!spa_atou32(value, &impl->capacity, 10) ||
	    impl->capacity == 0 || impl->capacity > MAX_QUEUE_BUFFERS))
		return -EINVAL;
	if ((res = spa_meta_profile_parse(&impl->metadata,
			pw_properties_get(props, "metadata"))) < 0)
		return res;
	impl->storage_stride = SPA_ROUND_UP_N(impl->payload_size, 8);
	for (uint32_t i = 0; i < impl->metadata.count; i++)
		impl->storage_stride += SPA_ROUND_UP_N(impl->metadata.records[i].size, 8);
	if ((impl->storage_stride + sizeof(struct sample)) > MAX_QUEUE_BYTES / impl->capacity)
		return -E2BIG;
	impl->storage = calloc(impl->capacity, impl->storage_stride);
	impl->samples = calloc(impl->capacity, sizeof(*impl->samples));
	if (impl->storage == NULL || impl->samples == NULL)
		return -ENOMEM;
	/* Fault in the storage while preparing the instance. */
	if (page_size > 0) {
		for (size_t i = 0; i < impl->capacity * impl->storage_stride; i += page_size)
			((volatile uint8_t *)impl->storage)[i] = 0;
		for (size_t i = 0; i < impl->capacity * sizeof(*impl->samples); i += page_size)
			((volatile uint8_t *)impl->samples)[i] = 0;
	}
	return 0;
}

static void fail(struct impl *impl, int error)
{
	int expected = 0;

	if (atomic_compare_exchange_strong_explicit(&impl->error, &expected, error,
				memory_order_release, memory_order_relaxed))
		pw_loop_signal_event(impl->main_loop, impl->error_event);
}

static void report_error(void *data, uint64_t count SPA_UNUSED)
{
	struct impl *impl = data;
	int error = atomic_load_explicit(&impl->error, memory_order_acquire);

	pw_log_error("NDArray arrival merge stopped: %s", spa_strerror(error));
	if (impl->filter == NULL)
		return;
	pw_filter_set_active(impl->filter, false);
	pw_filter_set_error(impl->filter, error, "NDArray arrival merge stopped: %s",
			spa_strerror(error));
}

static void add_buffer(void *data, void *port, struct pw_buffer *buffer SPA_UNUSED)
{
	struct impl *impl = data;

	if (port == impl->output)
		atomic_store_explicit(&impl->output_ready, true, memory_order_release);
}

static void remove_buffer(void *data, void *port, struct pw_buffer *buffer SPA_UNUSED)
{
	struct impl *impl = data;

	/* Only process() owns the queue. A withdrawn pool invalidates pending arrivals. */
	if (port == impl->output)
		atomic_store_explicit(&impl->output_ready, false, memory_order_release);
	atomic_store_explicit(&impl->reset, true, memory_order_release);
}

static void state_changed(void *data, enum pw_filter_state old,
		enum pw_filter_state state, const char *error SPA_UNUSED)
{
	struct impl *impl = data;

	if (old == PW_FILTER_STATE_STREAMING && state != PW_FILTER_STATE_STREAMING)
		atomic_store_explicit(&impl->reset, true, memory_order_release);
}

static void param_changed(void *data, void *port, uint32_t id, const struct spa_pod *param)
{
	struct impl *impl = data;
	struct spa_ndarray_info actual;
	const char *schema;

	if (port == NULL || id != SPA_PARAM_Format || param == NULL)
		return;
	if (spa_format_ndarray_parse(param, &actual) < 0 ||
	    spa_format_ndarray_parse_string(param, SPA_FORMAT_NDARRAY_schema, &schema) < 0 ||
	    actual.element_type != impl->format.element_type ||
	    actual.layout != impl->format.layout ||
	    (actual.rate.denom == 0) != (impl->format.rate.denom == 0) ||
	    spa_ndarray_rate_compare(&actual.rate, &impl->format.rate) != 0 ||
	    actual.n_dimensions != impl->format.n_dimensions ||
	    memcmp(actual.shape, impl->format.shape, actual.n_dimensions * sizeof(uint32_t)) != 0 ||
	    (schema == NULL) != (impl->schema == NULL) ||
	    (schema != NULL && !spa_streq(schema, impl->schema)))
		fail(impl, -EPROTOTYPE);
}

static void filter_destroyed(void *data)
{
	struct impl *impl = data;

	impl->filter = NULL;
}

static const struct spa_data *get_data(const struct spa_buffer *buffer)
{
	if (buffer == NULL || buffer->n_datas != 1 || buffer->datas == NULL ||
	    buffer->datas[0].chunk == NULL || buffer->datas[0].data == NULL)
		return NULL;
	return &buffer->datas[0];
}

static int capture(struct impl *impl, const struct spa_buffer *buffer)
{
	const struct spa_data *data = get_data(buffer);
	struct sample *sample;
	uint8_t *storage, *metadata;
	uint32_t tail;

	if (data == NULL)
		return -EINVAL;
	if (data->chunk->size == 0)
		return 0;
	if (data->chunk->size != impl->payload_size ||
	    data->chunk->offset > data->maxsize ||
	    data->chunk->size > data->maxsize - data->chunk->offset ||
	    (uintptr_t)data->data > UINTPTR_MAX - data->chunk->offset)
		return -EMSGSIZE;
	if (impl->count == impl->capacity)
		return -ENOBUFS;
	if (!spa_meta_records_validate(buffer->metas, buffer->n_metas,
				impl->metadata.records, impl->metadata.count))
		return -EBADMSG;
	tail = (impl->head + impl->count) % impl->capacity;
	sample = &impl->samples[tail];
	storage = impl->storage + tail * impl->storage_stride;
	metadata = storage + SPA_ROUND_UP_N(impl->payload_size, 8);
	sample->n_metas = 0;
	for (uint32_t i = 0; i < impl->metadata.count; i++) {
		const struct spa_meta_requirement *record = &impl->metadata.records[i];

		if (spa_meta_records_find(buffer->metas, buffer->n_metas, record->type) != NULL)
			sample->metas[sample->n_metas++] = (struct spa_meta) {
				.type = record->type, .size = record->size, .data = metadata,
			};
		metadata += SPA_ROUND_UP_N(record->size, 8);
	}
	if (!spa_meta_records_copy(sample->metas, sample->n_metas, buffer->metas, buffer->n_metas))
		return -EBADMSG;
	memcpy(storage, SPA_PTROFF(data->data, data->chunk->offset, const void), impl->payload_size);
	sample->flags = data->chunk->flags;
	impl->count++;
	return 1;
}

static int publish(struct impl *impl)
{
	const struct sample *sample = &impl->samples[impl->head];
	struct pw_buffer *output = pw_filter_dequeue_buffer(impl->output);
	const struct spa_data *data;

	if (output == NULL)
		return 0;
	data = get_data(output->buffer);
	if (data == NULL || data->maxsize < impl->payload_size ||
	    !spa_meta_records_copy(output->buffer->metas, output->buffer->n_metas,
				sample->metas, sample->n_metas))
		return -EBADMSG;
	memcpy(data->data, impl->storage + impl->head * impl->storage_stride, impl->payload_size);
	*data->chunk = (struct spa_chunk) {
		.offset = 0, .size = impl->payload_size, .stride = impl->stride, .flags = sample->flags,
	};
	output->size = 1;
	if (pw_filter_queue_buffer(impl->output, output) < 0)
		return -EIO;
	impl->head = (impl->head + 1) % impl->capacity;
	impl->count--;
	return 1;
}

static void process(void *data, struct spa_io_position *position SPA_UNUSED)
{
	struct impl *impl = data;
	bool output_ready = atomic_load_explicit(&impl->output_ready, memory_order_acquire);
	bool attempted = false;
	int res;

	if (atomic_load_explicit(&impl->error, memory_order_acquire) != 0)
		return;
	if (atomic_exchange_explicit(&impl->reset, false, memory_order_acq_rel) || !output_ready) {
		impl->head = 0;
		impl->count = 0;
	}
	if (impl->count > 0) {
		attempted = true;
		if ((res = publish(impl)) < 0)
			goto error;
	}
	/* pw_filter exposes at most one new buffer per input in a process cycle. */
	for (uint32_t i = 0; i < impl->n_inputs; i++) {
		void *port = impl->inputs[i];
		struct pw_buffer *input = pw_filter_dequeue_buffer(port);

		if (input == NULL)
			continue;
		res = output_ready ? capture(impl, input->buffer) : 0;
		if (pw_filter_queue_buffer(port, input) < 0)
			res = -EIO;
		if (res < 0)
			goto error;
		if (res == 1 && !attempted) {
			attempted = true;
			if ((res = publish(impl)) < 0)
				goto error;
		}
	}
	return;
error:
	fail(impl, res);
}

static const struct pw_filter_events filter_events = {
	PW_VERSION_FILTER_EVENTS,
	.destroy = filter_destroyed,
	.process = process,
	.param_changed = param_changed,
	.add_buffer = add_buffer,
	.remove_buffer = remove_buffer,
	.state_changed = state_changed,
};

static void *add_port(struct impl *impl, enum pw_direction direction,
		const char *name)
{
	uint8_t storage[8192];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	const struct spa_pod *params[SPA_META_MAX_RECORDS + 2];
	struct pw_properties *props;
	uint32_t n_params = 0;

	params[n_params++] = spa_format_ndarray_ext_build_choices_schema(&builder,
			SPA_PARAM_EnumFormat, &impl->format, sizeof(impl->format), NULL, impl->schema);
	params[n_params++] = spa_pod_builder_add_object(&builder,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 64),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size, SPA_POD_Long((int64_t)impl->payload_size),
			SPA_PARAM_BUFFERS_stride, SPA_POD_Long((int64_t)impl->stride),
			SPA_PARAM_BUFFERS_metaType, SPA_POD_Int(1u << SPA_META_Header),
			SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(
				(1u << SPA_DATA_MemPtr) | (1u << SPA_DATA_MemFd)));
	for (uint32_t i = 0; i < impl->metadata.count; i++) {
		const struct spa_meta_requirement *record = &impl->metadata.records[i];
		params[n_params++] = spa_pod_builder_add_object(&builder,
				SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
				SPA_PARAM_META_type, SPA_POD_Id(record->type),
				SPA_PARAM_META_size, SPA_POD_Int(record->size),
				SPA_PARAM_META_required, SPA_POD_Bool(direction == PW_DIRECTION_OUTPUT ||
					(record->flags & SPA_META_REQUIREMENT_REQUIRED)));
	}
	for (uint32_t i = 0; i < n_params; i++) {
		if (params[i] == NULL) {
			errno = ENOSPC;
			return NULL;
		}
	}
	props = pw_properties_new(PW_KEY_PORT_NAME, name, PW_KEY_MEDIA_TYPE, "Application",
			PW_KEY_PORT_EXCLUSIVE, "true",
			PW_KEY_PORT_OUTPUT_MODE, direction == PW_DIRECTION_OUTPUT ? "reliable" : NULL,
			NULL);
	if (props == NULL)
		return NULL;
	return pw_filter_add_port(impl->filter, direction, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
			1, props, params, n_params);
}

static void impl_destroy(void *data)
{
	struct impl *impl = data;

	spa_hook_remove(&impl->module_listener);
	if (impl->filter != NULL)
		pw_filter_destroy(impl->filter);
	if (impl->error_event != NULL)
		pw_loop_destroy_source(impl->main_loop, impl->error_event);
	if (impl->core != NULL) {
		spa_hook_remove(&impl->core_listener);
		pw_core_disconnect(impl->core);
	}
	free(impl->schema);
	free(impl->storage);
	free(impl->samples);
	free(impl);
}

static const struct pw_impl_module_events module_events = {
	PW_VERSION_IMPL_MODULE_EVENTS,
	.destroy = impl_destroy,
};

static void core_destroyed(void *data)
{
	struct impl *impl = data;

	spa_hook_remove(&impl->core_listener);
	impl->core = NULL;
}

static const struct pw_proxy_events core_events = {
	PW_VERSION_PROXY_EVENTS,
	.destroy = core_destroyed,
};

SPA_EXPORT
int pipewire__module_init(struct pw_impl_module *module, const char *args)
{
	struct pw_context *context = pw_impl_module_get_context(module);
	char names[MAX_INPUTS][128];
	struct pw_properties *props, *filter_props;
	struct impl *impl;
	struct spa_json root, array;
	const char *inputs, *output, *name, *value, *schema;
	int res;

	PW_LOG_TOPIC_INIT(mod_topic);

	props = args == NULL ? NULL : pw_properties_new_string(args);
	if (props == NULL)
		return -EINVAL;
	impl = calloc(1, sizeof(*impl));
	if (impl == NULL) {
		pw_properties_free(props);
		return -ENOMEM;
	}
	atomic_init(&impl->error, 0);
	atomic_init(&impl->reset, false);
	atomic_init(&impl->output_ready, false);
	inputs = pw_properties_get(props, "inputs");
	output = pw_properties_get(props, "output");
	name = pw_properties_get(props, PW_KEY_NODE_NAME);
	schema = pw_properties_get(props, "schema");
	res = -EINVAL;
	if (inputs == NULL || output == NULL || *output == '\0' || name == NULL || *name == '\0')
		goto error;
	if (schema != NULL && (impl->schema = strdup(schema)) == NULL) {
		res = -ENOMEM;
		goto error;
	}
	spa_json_init(&root, inputs, strlen(inputs));
	if (spa_json_enter_array(&root, &array) <= 0)
		goto error;
	while ((res = spa_json_next(&array, &value)) > 0) {
		uint32_t index = impl->n_inputs;
		if (index == MAX_INPUTS || spa_json_is_container(value, res) ||
		    spa_json_parse_stringn(value, res, names[index], sizeof(names[index])) < 0 ||
		    names[index][0] == '\0' || spa_streq(names[index], output)) {
			res = -EINVAL;
			goto error;
		}
		for (uint32_t j = 0; j < index; j++) {
			if (spa_streq(names[index], names[j])) {
				res = -EINVAL;
				goto error;
			}
		}
		impl->n_inputs++;
	}
	if (res < 0 || spa_json_next(&root, &value) != 0 || impl->n_inputs < 2) {
		res = -EINVAL;
		goto error;
	}
	if ((res = parse_format(impl, props)) < 0 || (res = prepare_queue(impl, props)) < 0)
		goto error;

	pw_properties_set(props, PW_KEY_MEDIA_TYPE, "Application");
	pw_properties_set(props, PW_KEY_MEDIA_CATEGORY, "Filter");
	pw_properties_set(props, PW_KEY_NODE_VIRTUAL, "true");
	if (pw_properties_get(props, PW_KEY_NODE_WANT_DRIVER) == NULL)
		pw_properties_set(props, PW_KEY_NODE_WANT_DRIVER, "true");
	impl->main_loop = pw_context_get_main_loop(context);
	impl->error_event = pw_loop_add_event(impl->main_loop, report_error, impl);
	if (impl->error_event == NULL) {
		res = -errno;
		goto error;
	}
	impl->core = pw_context_connect_self(context, NULL, 0);
	if (impl->core == NULL) {
		res = -errno;
		goto error;
	}
	pw_proxy_add_listener((struct pw_proxy *)impl->core, &impl->core_listener,
			&core_events, impl);
	filter_props = pw_properties_copy(props);
	if (filter_props == NULL) {
		res = -ENOMEM;
		goto error;
	}
	impl->filter = pw_filter_new(impl->core, name, filter_props);
	if (impl->filter == NULL) {
		res = -errno;
		goto error;
	}
	pw_filter_add_listener(impl->filter, &impl->filter_listener, &filter_events, impl);
	for (uint32_t i = 0; i < impl->n_inputs; i++) {
		if ((impl->inputs[i] = add_port(impl, PW_DIRECTION_INPUT, names[i])) == NULL) {
			res = -errno;
			goto error;
		}
	}
	impl->output = add_port(impl, PW_DIRECTION_OUTPUT, output);
	if (impl->output == NULL) {
		res = -errno;
		goto error;
	}
	if ((res = pw_filter_connect(impl->filter, PW_FILTER_FLAG_RT_PROCESS |
				PW_FILTER_FLAG_OUTPUT_RETURN_RETRY, NULL, 0)) < 0)
		goto error;
	pw_properties_free(props);
	pw_impl_module_add_listener(module, &impl->module_listener, &module_events, impl);
	return 0;
error:
	pw_log_error("Could not create NDArray arrival merge: %s", spa_strerror(res));
	pw_properties_free(props);
	impl_destroy(impl);
	return res;
}
