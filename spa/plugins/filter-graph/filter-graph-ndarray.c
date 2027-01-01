/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include "config.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
#include <stdio.h>
#endif
#include <string.h>
#include <unistd.h>

#include <spa/buffer/meta.h>
#include <spa/filter-graph/filter-graph-ndarray.h>
#include <spa/param/ndarray.h>
#include <spa/param/props.h>
#include <spa/pod/parser.h>
#include <spa/pod/iter.h>
#include <spa/utils/json.h>
#include <spa/utils/json-builder.h>
#include <spa/utils/overflow.h>
#include <spa/utils/string.h>

#define FGN_MAX_NODES 1024u
#define FGN_MAX_PORTS_PER_NODE 1024u
#define FGN_MAX_PROPERTIES_PER_NODE 4096u
#define FGN_MAX_CHOICES_PER_PROPERTY 1024u
#define FGN_MAX_LINKS 4096u
#define FGN_MAX_EXTERNAL_PORTS 1024u
#define FGN_ENDPOINT_SIZE (2 * SPA_FGN_LOCAL_NAME_MAX + 2)
#define FGN_MAX_TRANSACTION_ASSIGNMENTS 4096u

static int next_array_size(uint32_t count, uint32_t maximum,
		size_t element_size, size_t *size)
{
	size_t next;

	if (size == NULL || count >= maximum)
		return -E2BIG;
	next = (size_t)count + 1u;
	if (element_size != 0 && next > SIZE_MAX / element_size)
		return -EOVERFLOW;
	*size = next * element_size;
	return 0;
}

struct fgn_node;

struct fgn_storage {
	struct spa_buffer buffer;
	struct spa_data data;
	struct spa_chunk chunk;
	struct spa_meta metas[SPA_FGN_MAX_METAS];
	struct spa_meta_header header;
	uint64_t metadata[(SPA_FGN_MAX_META_BYTES - sizeof(struct spa_meta_header)) / sizeof(uint64_t)];
	void *memory;
};

/* Descriptor storage is borrowed unchanged. Plugins write the chunk and
 * payloads, including the contents of metadata records. */
struct fgn_output_layout {
	struct spa_buffer buffer;
	struct spa_data plane;
	struct spa_meta metas[SPA_FGN_MAX_METAS];
};

struct fgn_port {
	struct fgn_node *node;
	struct spa_fgn_port_info effective_info;
	struct spa_fgn_port_info external_info;
	struct spa_meta_requirement *external_metas;
	const struct spa_fgn_port_info *info;
	const struct spa_fgn_format *format;
	size_t payload_size;
	uint32_t element_size;
	struct fgn_port *source;
	struct fgn_port *feedback_source;
	bool feedback_output;
	bool private_feedback;
	bool retained;
	bool camera_reference;
	struct spa_buffer input_view;
	uint32_t n_consumers;
	uint32_t external;
	char *external_name;
	struct fgn_storage storage;
	struct spa_buffer *cycle_buffer;
	struct spa_chunk *cycle_chunk;
	uint64_t cycle_offset;
};

struct fgn_node {
	struct spa_fgn_device device;
	struct spa_fgn_device_port *device_ports;
	bool grouped;
	bool conditionally_scheduled;
	bool cycle_rejected;
	bool reports_measurement;
	bool has_retained_input;
	bool publishes_composition;
	char *name;
	void *library;
	bool retain_library;
	const struct spa_fgn_plugin *plugin;
	const struct spa_fgn_descriptor *descriptor;
	uint32_t process_flags;
	void *instance;
	struct fgn_port *ports;
	uint32_t n_inputs;
	uint32_t n_outputs;
	struct fgn_port **inputs;
	struct fgn_port **outputs;
	struct spa_fgn_buffer *process_inputs;
	struct spa_fgn_buffer *process_outputs;
	struct fgn_output_layout *output_layouts;
	struct spa_fgn_property_info *properties;
	uint32_t n_properties;
	void *initial_prepared;
	bool process_thread_prepared;
	uint32_t indegree;
	uint32_t order_index;
	char *plugin_path;
	char *measurement_source_name;
	struct fgn_node *measurement_source;
	struct spa_meta_acquisition_identity measurement;
};

struct fgn_link {
	struct fgn_port *output;
	struct fgn_port *input;
};

struct fgn_publication {
	struct spa_fgn_group_execution execution;
	struct spa_fgn_group_async async;
	bool pending;
	bool can_reject;
	struct fgn_port *input;
	struct fgn_port **ports;
	struct spa_fgn_group_output *payloads;
	struct spa_meta_requirement common[SPA_FGN_MAX_METAS];
	uint32_t n_common;
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
	uint64_t published, retries, rejected;
#endif
};

#include "stage-trace.h"

struct spa_fgn_graph {
	struct stage_trace *trace;
	spa_fgn_device_copy_t device_copy;
	bool device_prepared;
	struct fgn_node **nodes;
	uint32_t n_nodes;
	struct spa_fgn_buffer *process_buffers;
	size_t process_buffers_size;
	struct fgn_link *links;
	uint32_t n_links;
	struct fgn_node **order;
	struct fgn_port **inputs;
	uint32_t n_inputs;
	struct fgn_port **outputs;
	uint32_t n_outputs;
	struct spa_fgn_worker_group *workers;
	bool active;
	bool independent_inputs;
	bool has_feedback;
	bool execution_groups;
	bool groups_prepared;
	struct fgn_publication publication;
	bool startup_state_changed;
	struct spa_meta_acquisition_identity composition_identity;
	bool process_thread_prepared;
	struct fgn_transaction *property_transactions;
	uint32_t n_property_transactions;
	_Atomic uint32_t property_transaction_state;
	struct fgn_parameter_transaction *parameter_transactions;
	uint32_t n_parameter_transactions;
	_Atomic uint32_t parameter_transaction_state;
};

struct fgn_transaction {
	struct fgn_node *node;
	struct spa_fgn_property *properties;
	uint32_t n_properties;
	void *prepared;
};

struct fgn_parameter_transaction {
	struct fgn_node *node;
	struct spa_fgn_parameter *parameters;
	uint32_t n_parameters;
	void *prepared;
};

enum fgn_transaction_state {
	FGN_TRANSACTION_EMPTY,
	FGN_TRANSACTION_PENDING,
	FGN_TRANSACTION_PROCESSING,
	FGN_TRANSACTION_RETIRED,
};

static int validate_buffer(struct spa_buffer *buffer,
		const struct fgn_port *port, bool output);
static int validate_buffer_nonalias(struct spa_buffer *buffer,
		size_t payload_size);
static void clear_graph_property_transaction(struct spa_fgn_graph *graph);
static void clear_graph_parameter_transaction(struct spa_fgn_graph *graph);

static bool publish_graph_parameter_transaction(struct spa_fgn_graph *graph);

static bool string_equal(const char *a, const char *b)
{
	return a == b || (a != NULL && b != NULL && spa_streq(a, b));
}

static int copy_string(char *destination, size_t size, const char *source)
{
	size_t length;

	if (destination == NULL || size == 0 || source == NULL ||
	    (length = strlen(source)) >= size)
		return -ENOSPC;
	memcpy(destination, source, length + 1);
	return 0;
}

static int format_size(const struct spa_fgn_format *format, size_t *size)
{
	size_t elements = 1, bytes;
	uint32_t element_size, i;

	if (format == NULL || size == NULL || format->shape == NULL ||
	    format->n_dimensions == 0 ||
	    format->n_dimensions > SPA_NDARRAY_MAX_DIMENSIONS)
		return -EINVAL;
	if (format->layout != SPA_NDARRAY_LAYOUT_ROW_MAJOR &&
	    format->layout != SPA_NDARRAY_LAYOUT_COLUMN_MAJOR)
		return -EINVAL;
	if ((format->rate_num == 0) != (format->rate_denom == 0))
		return -EINVAL;
	if ((element_size = spa_element_type_size(format->element_type)) == 0)
		return -EINVAL;

	for (i = 0; i < format->n_dimensions; i++) {
		if (format->shape[i] == 0 || format->shape[i] > INT32_MAX)
			return -EINVAL;
		if (spa_overflow_mul(elements, format->shape[i], &elements))
			return -EOVERFLOW;
	}
	if (spa_overflow_mul(elements, element_size, &bytes) || bytes > PTRDIFF_MAX)
		return -EOVERFLOW;
	*size = bytes;
	return 0;
}

static bool format_equal(const struct spa_fgn_format *a,
		const struct spa_fgn_format *b)
{
	uint32_t i;

	if (a == NULL || b == NULL || a->element_type != b->element_type ||
	    a->layout != b->layout || a->rate_num != b->rate_num ||
	    a->rate_denom != b->rate_denom ||
	    a->n_dimensions != b->n_dimensions ||
	    !string_equal(a->schema, b->schema))
		return false;
	for (i = 0; i < a->n_dimensions; i++)
		if (a->shape[i] != b->shape[i])
			return false;
	return true;
}

static int storage_init(struct fgn_storage *storage,
		const struct spa_fgn_format *format, size_t size, const struct spa_fgn_port_info *info)
{
	size_t contiguous;
	uint32_t contiguous_axis, element_size;
	int res;

	element_size = spa_element_type_size(format->element_type);
	contiguous_axis = format->layout == SPA_NDARRAY_LAYOUT_ROW_MAJOR
		? format->n_dimensions - 1 : 0;
	contiguous = (size_t)format->shape[contiguous_axis] * element_size;
	if (contiguous > INT64_MAX)
		return -EOVERFLOW;
	if ((res = posix_memalign(&storage->memory, SPA_CACHE_LINE_SIZE, size)) != 0)
		return -res;
	memset(storage->memory, 0, size);

	storage->chunk.offset = 0;
	storage->chunk.size = size;
	storage->chunk.stride = (int64_t)contiguous;
	storage->data.type = SPA_DATA_MemPtr;
	storage->data.flags = SPA_DATA_FLAG_READWRITE;
	storage->data.fd = -1;
	storage->data.maxsize = size;
	storage->data.data = storage->memory;
	storage->data.chunk = &storage->chunk;

	storage->header.pts = SPA_TIME_INVALID;
	storage->metas[0] = (struct spa_meta) {
		.type = SPA_META_Header,
		.size = sizeof(storage->header),
		.data = &storage->header,
	};
	uint32_t offset = 0;
	for (uint32_t i = 0; i < info->n_metas; i++) {
		storage->metas[i + 1] = (struct spa_meta) {
			.type = info->metas[i].type, .size = info->metas[i].size,
			.data = SPA_PTROFF(storage->metadata, offset, void),
		};
		offset += SPA_ROUND_UP_N(info->metas[i].size, 8);
		if (!spa_meta_record_init(&storage->metas[i + 1])) return -EINVAL;
	}
	storage->buffer.n_metas = info->n_metas + 1;
	storage->buffer.metas = storage->metas;
	storage->buffer.n_datas = 1;
	storage->buffer.datas = &storage->data;
	return 0;
}

static void storage_clear(struct fgn_storage *storage)
{
	free(storage->memory);
	storage->memory = NULL;
}

static char *canonicalize_json_object(struct spa_json *json, const char *value,
		int value_len)
{
	struct spa_json item = SPA_JSON_START(json, value);
	const char *token;
	char *relaxed, *result;
	int len;

	if (!spa_json_is_object(value, value_len))
		return NULL;
	if ((len = spa_json_next(&item, &token)) <= 0)
		return NULL;
	if (spa_json_is_container(token, len) &&
	    (len = spa_json_container_len(&item, token, len)) <= 0)
		return NULL;
	if ((relaxed = malloc((size_t)len + 1)) == NULL)
		return NULL;
	if (spa_json_parse_stringn(token, len, relaxed, len + 1) <= 0) {
		free(relaxed);
		return NULL;
	}
	result = spa_json_builder_reformat(relaxed, 0);
	free(relaxed);
	return result;
}

static struct fgn_node *find_node(const struct spa_fgn_graph *graph,
		const char *name)
{
	uint32_t i;

	for (i = 0; i < graph->n_nodes; i++)
		if (spa_streq(graph->nodes[i]->name, name))
			return graph->nodes[i];
	return NULL;
}

static struct fgn_port *find_port(struct fgn_node *node, const char *name,
		enum spa_direction direction)
{
	uint32_t i, port_id = SPA_ID_INVALID;

	if (node == NULL || name == NULL)
		return NULL;
	spa_atou32(name, &port_id, 0);
	for (i = 0; i < node->descriptor->n_ports; i++) {
		struct fgn_port *port = &node->ports[i];
		if (port->info->direction == direction &&
		    (spa_streq(port->info->name, name) ||
		     port->info->index == port_id))
			return port;
	}
	return NULL;
}

static struct fgn_port *resolve_port(const struct spa_fgn_graph *graph,
		const char *reference, enum spa_direction direction)
{
	char node_name[256], port_name[256];
	const char *colon;
	size_t node_len;
	struct fgn_node *node;

	if (reference == NULL || (colon = strchr(reference, ':')) == NULL)
		return NULL;
	node_len = (size_t)(colon - reference);
	if (node_len == 0 || node_len >= sizeof(node_name) ||
	    copy_string(port_name, sizeof(port_name), colon + 1) < 0)
		return NULL;
	memcpy(node_name, reference, node_len);
	node_name[node_len] = '\0';
	if ((node = find_node(graph, node_name)) == NULL)
		return NULL;
	return find_port(node, port_name, direction);
}

static const struct spa_fgn_property_info *find_property(
		const struct fgn_node *node, const char *name)
{
	uint32_t i;

	for (i = 0; i < node->n_properties; i++)
		if (spa_streq(node->properties[i].name, name))
			return &node->properties[i];
	return NULL;
}

#define SPA_FGN_PROPERTY_UPDATE_MASK (SPA_FGN_PROPERTY_FLAG_READONLY | \
		SPA_FGN_PROPERTY_FLAG_RUNTIME | \
		SPA_FGN_PROPERTY_FLAG_CONSTRUCTION | \
		SPA_FGN_PROPERTY_FLAG_GRAPH_REBUILD)

static bool value_equal(const struct spa_fgn_value *a,
		const struct spa_fgn_value *b)
{
	if (a->type != b->type)
		return false;
	switch (a->type) {
	case SPA_TYPE_Bool:
		return (a->value.boolean != 0) == (b->value.boolean != 0);
	case SPA_TYPE_Int:
		return a->value.integer == b->value.integer;
	case SPA_TYPE_Long:
		return a->value.long_integer == b->value.long_integer;
	case SPA_TYPE_Float:
		return a->value.float_value == b->value.float_value;
	case SPA_TYPE_Double:
		return a->value.double_value == b->value.double_value;
	case SPA_TYPE_Id:
		return a->value.id == b->value.id;
	case SPA_TYPE_String:
		return string_equal(a->value.string, b->value.string);
	default:
		return false;
	}
}

static int validate_value(const struct spa_fgn_property_info *info,
		const struct spa_fgn_value *value)
{
	uint32_t i;

	if (info == NULL || value == NULL ||
	    value->type != info->default_value.type)
		return -EINVAL;
	if (value->type == SPA_TYPE_String && value->value.string == NULL)
		return -EINVAL;
	if (info->flags & SPA_FGN_PROPERTY_FLAG_CHOICES) {
		for (i = 0; i < info->n_choices; i++)
			if (value_equal(value, &info->choices[i].value))
				return 0;
		return -ERANGE;
	}
	if (!(info->flags & SPA_FGN_PROPERTY_FLAG_RANGE))
		return 0;

	switch (value->type) {
	case SPA_TYPE_Int:
		return value->value.integer < info->minimum.value.integer ||
			value->value.integer > info->maximum.value.integer ? -ERANGE : 0;
	case SPA_TYPE_Long:
		return value->value.long_integer < info->minimum.value.long_integer ||
			value->value.long_integer > info->maximum.value.long_integer ? -ERANGE : 0;
	case SPA_TYPE_Float:
		return !isfinite(value->value.float_value) ||
			value->value.float_value < info->minimum.value.float_value ||
			value->value.float_value > info->maximum.value.float_value ? -ERANGE : 0;
	case SPA_TYPE_Double:
		return !isfinite(value->value.double_value) ||
			value->value.double_value < info->minimum.value.double_value ||
			value->value.double_value > info->maximum.value.double_value ? -ERANGE : 0;
	case SPA_TYPE_Id:
		return value->value.id < info->minimum.value.id ||
			value->value.id > info->maximum.value.id ? -ERANGE : 0;
	default:
		return -EINVAL;
	}
}

static bool value_type_supported(uint32_t type)
{
	switch (type) {
	case SPA_TYPE_Bool:
	case SPA_TYPE_Int:
	case SPA_TYPE_Long:
	case SPA_TYPE_Float:
	case SPA_TYPE_Double:
	case SPA_TYPE_Id:
	case SPA_TYPE_String:
		return true;
	default:
		return false;
	}
}

static int validate_property_info(const struct spa_fgn_property_info *info)
{
	uint32_t update_flags, i, j;

	if (info->struct_size < sizeof(*info) || info->name == NULL ||
	    info->name[0] == '\0' ||
	    strlen(info->name) > SPA_FGN_LOCAL_NAME_MAX ||
	    info->description == NULL ||
	    info->description[0] == '\0' || info->unit == NULL ||
	    info->unit[0] == '\0' ||
	    (info->flags & ~(SPA_FGN_PROPERTY_FLAG_READONLY |
			SPA_FGN_PROPERTY_FLAG_RANGE |
			SPA_FGN_PROPERTY_FLAG_RUNTIME |
			SPA_FGN_PROPERTY_FLAG_CONSTRUCTION |
			SPA_FGN_PROPERTY_FLAG_GRAPH_REBUILD |
			SPA_FGN_PROPERTY_FLAG_CHOICES)) != 0 ||
	    !value_type_supported(info->default_value.type))
		return -EINVAL;
	update_flags = info->flags & SPA_FGN_PROPERTY_UPDATE_MASK;
	if (update_flags == 0 || (update_flags & (update_flags - 1)) != 0 ||
	    ((info->flags & SPA_FGN_PROPERTY_FLAG_RANGE) &&
	     (info->flags & SPA_FGN_PROPERTY_FLAG_CHOICES)) ||
	    ((info->n_choices == 0) != (info->choices == NULL)) ||
	    info->n_choices > FGN_MAX_CHOICES_PER_PROPERTY ||
	    (!(info->flags & SPA_FGN_PROPERTY_FLAG_CHOICES) &&
	     info->n_choices != 0))
		return -EINVAL;
	if (info->flags & SPA_FGN_PROPERTY_FLAG_CHOICES) {
		if (info->n_choices == 0)
			return -EINVAL;
		for (i = 0; i < info->n_choices; i++) {
			const struct spa_fgn_property_choice *choice = &info->choices[i];
			if (choice->struct_size < sizeof(*choice) || choice->name == NULL ||
			    choice->name[0] == '\0' ||
			    choice->value.type != info->default_value.type ||
			    (choice->value.type == SPA_TYPE_String &&
			     choice->value.value.string == NULL))
				return -EINVAL;
			for (j = 0; j < i; j++)
				if (spa_streq(choice->name, info->choices[j].name) ||
				    value_equal(&choice->value, &info->choices[j].value))
					return -EEXIST;
		}
		return validate_value(info, &info->default_value);
	}
	if (!(info->flags & SPA_FGN_PROPERTY_FLAG_RANGE))
		return validate_value(info, &info->default_value);
	if (info->minimum.type != info->default_value.type ||
	    info->maximum.type != info->default_value.type)
		return -EINVAL;
	switch (info->default_value.type) {
	case SPA_TYPE_Int:
		if (info->minimum.value.integer > info->maximum.value.integer)
			return -EINVAL;
		break;
	case SPA_TYPE_Long:
		if (info->minimum.value.long_integer > info->maximum.value.long_integer)
			return -EINVAL;
		break;
	case SPA_TYPE_Float:
		if (!isfinite(info->minimum.value.float_value) ||
		    !isfinite(info->maximum.value.float_value) ||
		    info->minimum.value.float_value > info->maximum.value.float_value)
			return -EINVAL;
		break;
	case SPA_TYPE_Double:
		if (!isfinite(info->minimum.value.double_value) ||
		    !isfinite(info->maximum.value.double_value) ||
		    info->minimum.value.double_value > info->maximum.value.double_value)
			return -EINVAL;
		break;
	case SPA_TYPE_Id:
		if (info->minimum.value.id > info->maximum.value.id)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	return validate_value(info, &info->default_value);
}

static int value_from_pod(const struct spa_pod *pod, struct spa_fgn_value *value)
{
	const char *string;
	bool boolean;
	int res;

	if (pod == NULL || value == NULL)
		return -EINVAL;
	memset(value, 0, sizeof(*value));
	value->type = pod->type;
	switch (pod->type) {
	case SPA_TYPE_Bool:
		if ((res = spa_pod_get_bool(pod, &boolean)) < 0)
			return res;
		value->value.boolean = boolean;
		return 0;
	case SPA_TYPE_Int:
		return spa_pod_get_int(pod, &value->value.integer);
	case SPA_TYPE_Long:
		return spa_pod_get_long(pod, &value->value.long_integer);
	case SPA_TYPE_Float:
		return spa_pod_get_float(pod, &value->value.float_value);
	case SPA_TYPE_Double:
		return spa_pod_get_double(pod, &value->value.double_value);
	case SPA_TYPE_Id:
		return spa_pod_get_id(pod, &value->value.id);
	case SPA_TYPE_String:
		if (spa_pod_get_string(pod, &string) < 0)
			return -EINVAL;
		value->value.string = string;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static void build_value(struct spa_pod_builder *builder,
		const struct spa_fgn_value *value)
{
	switch (value->type) {
	case SPA_TYPE_Bool:
		spa_pod_builder_bool(builder, value->value.boolean != 0);
		break;
	case SPA_TYPE_Int:
		spa_pod_builder_int(builder, value->value.integer);
		break;
	case SPA_TYPE_Long:
		spa_pod_builder_long(builder, value->value.long_integer);
		break;
	case SPA_TYPE_Float:
		spa_pod_builder_float(builder, value->value.float_value);
		break;
	case SPA_TYPE_Double:
		spa_pod_builder_double(builder, value->value.double_value);
		break;
	case SPA_TYPE_Id:
		spa_pod_builder_id(builder, value->value.id);
		break;
	case SPA_TYPE_String:
		spa_pod_builder_string(builder, value->value.string ?: "");
		break;
	default:
		spa_pod_builder_none(builder);
		break;
	}
}

static int value_from_json(const struct spa_fgn_property_info *info,
		const char *token, int len, struct spa_fgn_value *value,
		char *string, size_t string_size)
{
	int integer;
	char number[128], *end;
	bool boolean;

	memset(value, 0, sizeof(*value));
	value->type = info->default_value.type;
	switch (value->type) {
	case SPA_TYPE_Bool:
		if (spa_json_parse_bool(token, len, &boolean) <= 0)
			return -EINVAL;
		value->value.boolean = boolean;
		break;
	case SPA_TYPE_Int:
		if (spa_json_parse_int(token, len, &integer) <= 0)
			return -EINVAL;
		value->value.integer = integer;
		break;
	case SPA_TYPE_Id: {
		unsigned long long id;
		if (len <= 0 || (size_t)len >= sizeof(number) || token[0] == '-')
			return -EINVAL;
		memcpy(number, token, len);
		number[len] = '\0';
		errno = 0;
		id = strtoull(number, &end, 0);
		if (errno != 0 || end != number + len || id > UINT32_MAX)
			return -EINVAL;
		value->value.id = (uint32_t)id;
		break;
	}
	case SPA_TYPE_Float:
		if (spa_json_parse_float(token, len, &value->value.float_value) <= 0)
			return -EINVAL;
		break;
	case SPA_TYPE_Long:
		if (len <= 0 || (size_t)len >= sizeof(number))
			return -EINVAL;
		memcpy(number, token, len);
		number[len] = '\0';
		errno = 0;
		value->value.long_integer = strtoll(number, &end, 0);
		if (errno != 0 || end != number + len)
			return -EINVAL;
		break;
	case SPA_TYPE_Double:
		if (len <= 0 || (size_t)len >= sizeof(number))
			return -EINVAL;
		memcpy(number, token, len);
		number[len] = '\0';
		errno = 0;
		value->value.double_value = strtod(number, &end);
		if (errno != 0 || end != number + len)
			return -EINVAL;
		break;
	case SPA_TYPE_String:
		if (spa_json_parse_stringn(token, len, string, string_size) <= 0)
			return -EINVAL;
		value->value.string = string;
		break;
	default:
		return -ENOTSUP;
	}
	return validate_value(info, value);
}

static int node_prepare_initial_props(struct fgn_node *node, struct spa_json *json)
{
	struct spa_fgn_property *properties = NULL;
	char **owned_strings = NULL;
	uint32_t n_properties = 0;
	char key[256], string[512];
	const char *token;
	void *prepared = NULL;
	int len, res = 0;

	while ((len = spa_json_object_next(json, key, sizeof(key), &token)) > 0) {
		const struct spa_fgn_property_info *info = find_property(node, key);
		struct spa_fgn_property *tmp;
		char **new_strings;
		size_t properties_size, strings_size;
		uint32_t i;

		if (info == NULL) {
			res = -ENOENT;
			goto done;
		}
		if (!(info->flags & SPA_FGN_PROPERTY_FLAG_RUNTIME)) {
			res = -EPERM;
			goto done;
		}
		for (i = 0; i < n_properties; i++)
			if (properties[i].id == info->id) {
				res = -EEXIST;
				goto done;
			}
		if ((res = next_array_size(n_properties,
				FGN_MAX_PROPERTIES_PER_NODE,
				sizeof(*properties), &properties_size)) < 0 ||
		    (tmp = realloc(properties, properties_size)) == NULL) {
			if (res == 0)
				res = -ENOMEM;
			goto done;
		}
		properties = tmp;
		if ((res = next_array_size(n_properties,
				FGN_MAX_PROPERTIES_PER_NODE,
				sizeof(*owned_strings), &strings_size)) < 0 ||
		    (new_strings = realloc(owned_strings, strings_size)) == NULL) {
			if (res == 0)
				res = -ENOMEM;
			goto done;
		}
		owned_strings = new_strings;
		owned_strings[n_properties] = NULL;
		properties[n_properties].id = info->id;
		if ((res = value_from_json(info, token, len,
				&properties[n_properties].value,
				string, sizeof(string))) < 0)
			goto done;
		if (properties[n_properties].value.type == SPA_TYPE_String) {
			if ((owned_strings[n_properties] = strdup(string)) == NULL) {
				res = -ENOMEM;
				goto done;
			}
			properties[n_properties].value.value.string =
					owned_strings[n_properties];
		}
		n_properties++;
	}
	if (len < 0) {
		res = -EINVAL;
		goto done;
	}
	if (n_properties == 0)
		goto done;
	if (node->descriptor->prepare_props == NULL ||
	    node->descriptor->commit_props == NULL) {
		res = -ENOTSUP;
		goto done;
	}
	if ((res = node->descriptor->prepare_props(node->instance, properties,
			n_properties, &prepared)) < 0)
		goto done;
	node->initial_prepared = prepared;
	prepared = NULL;
done:
	if (prepared != NULL && node->descriptor->discard_props != NULL)
		node->descriptor->discard_props(node->instance, prepared);
	while (n_properties > 0)
		free(owned_strings[--n_properties]);
	free(owned_strings);
	free(properties);
	return res;
}

static void node_free(struct fgn_node *node)
{
	if (node && node->device.destroy)
		node->device.destroy(node->device.state);
	uint32_t i;

	if (node == NULL)
		return;
	free(node->device_ports);
	if (node->initial_prepared != NULL && node->instance != NULL &&
	    node->descriptor != NULL && node->descriptor->discard_props != NULL)
		node->descriptor->discard_props(node->instance,
				node->initial_prepared);
	if (node->instance != NULL && node->descriptor != NULL &&
	    node->descriptor->cleanup != NULL)
		node->descriptor->cleanup(node->instance);
	if (node->ports != NULL)
		for (i = 0; i < node->descriptor->n_ports; i++) {
			free(node->ports[i].external_name);
			free(node->ports[i].external_metas);
			if (node->ports[i].retained || (node->ports[i].info != NULL &&
			    node->ports[i].info->direction == SPA_DIRECTION_OUTPUT))
				storage_clear(&node->ports[i].storage);
		}
	if (node->library != NULL && !node->retain_library)
		dlclose(node->library);
	free(node->properties);
	free(node->output_layouts);
	free(node->outputs);
	free(node->inputs);
	free(node->ports);
	free(node->plugin_path);
	free(node->measurement_source_name);
	free(node->name);
	free(node);
}

static int prepare_port_metadata(struct fgn_node *node,
		const struct spa_fgn_port_info *info, struct fgn_port *port)
{
	const struct spa_meta_requirement *metas = NULL;
	uint32_t n_metas = 0;
	int res;

	port->effective_info = *info;
	port->info = &port->effective_info;
	if (!spa_fgn_descriptor_has_get_port_metadata(node->descriptor) ||
	    node->descriptor->get_port_metadata == NULL)
		return 0;
	if ((res = node->descriptor->get_port_metadata(node->instance,
			info->index, &metas, &n_metas)) < 0)
		return res;
	if (n_metas >= SPA_FGN_MAX_METAS || n_metas != info->n_metas ||
	    (n_metas > 0 && metas == NULL))
		return -EINVAL;
	for (uint32_t i = 0; i < n_metas; i++) {
		const struct spa_meta_requirement *requirement = &metas[i];
		const struct spa_meta_requirement *declared = NULL;
		for (uint32_t j = 0; j < i; j++)
			if (metas[j].type == requirement->type)
				return -EEXIST;
		for (uint32_t j = 0; j < info->n_metas; j++)
			if (info->metas[j].type == requirement->type)
				declared = &info->metas[j];
		if (declared == NULL || requirement->size != declared->size ||
		    requirement->reserved != 0 ||
		    (requirement->flags & ~SPA_META_REQUIREMENT_REQUIRED) != 0 ||
		    (requirement->flags & declared->flags) != declared->flags)
			return -EINVAL;
	}
	port->effective_info.metas = metas;
	return 0;
}

static int load_node(struct spa_fgn_graph *graph, struct spa_json *json)
{
	struct spa_json props;
	bool have_props = false;
	char key[256], name[256] = "", plugin_path[1024] = "", label[256] = "";
	const char *token;
	char *config = NULL, *measurement_source = NULL;
	struct fgn_node *node = NULL;
	spa_fgn_plugin_entry_func_t entry;
	void *symbol;
	uint32_t i, n_input = 0, n_output = 0;
	int len, res = 0;

	while ((len = spa_json_object_next(json, key, sizeof(key), &token)) > 0) {
		if (spa_streq(key, "name")) {
			if (spa_json_parse_stringn(token, len, name, sizeof(name)) <= 0) {
				res = -EINVAL;
				goto error;
			}
		} else if (spa_streq(key, "plugin")) {
			if (spa_json_parse_stringn(token, len, plugin_path,
					sizeof(plugin_path)) <= 0) {
				res = -EINVAL;
				goto error;
			}
		} else if (spa_streq(key, "label")) {
			if (spa_json_parse_stringn(token, len, label, sizeof(label)) <= 0) {
				res = -EINVAL;
				goto error;
			}
		} else if (spa_streq(key, "type")) {
			char type[64];
			if (spa_json_parse_stringn(token, len, type, sizeof(type)) <= 0 ||
			    !spa_streq(type, "ndarray")) {
				res = -EINVAL;
				goto error;
			}
		} else if (spa_streq(key, "config")) {
			if (config != NULL || (config = canonicalize_json_object(json,
					token, len)) == NULL) {
				res = -EINVAL;
				goto error;
			}
		} else if (spa_streq(key, "measurement-source")) {
			char source[256];
			if (measurement_source != NULL ||
			    spa_json_parse_stringn(token, len, source, sizeof(source)) <= 0 ||
			    source[0] == '\0') {
				res = -EINVAL;
				goto error;
			}
			if ((measurement_source = strdup(source)) == NULL) {
				res = -ENOMEM;
				goto error;
			}
		} else if (spa_streq(key, "props")) {
			if (!spa_json_is_object(token, len)) {
				res = -EINVAL;
				goto error;
			}
			spa_json_enter(json, &props);
			have_props = true;
		} else {
			res = -EINVAL;
			goto error;
		}
	}
	if (name[0] == '\0' || plugin_path[0] == '\0' || label[0] == '\0' ||
	    find_node(graph, name) != NULL) {
		res = -EINVAL;
		goto error;
	}
	if ((node = calloc(1, sizeof(*node))) == NULL ||
	    (node->name = strdup(name)) == NULL ||
	    (node->plugin_path = strdup(plugin_path)) == NULL) {
		res = -ENOMEM;
		goto error;
	}
	if ((node->library = dlopen(plugin_path, RTLD_NOW | RTLD_LOCAL)) == NULL) {
		res = -ENOENT;
		goto error;
	}
	node->measurement_source_name = measurement_source;
	measurement_source = NULL;
	dlerror();
	symbol = dlsym(node->library, SPA_FGN_PLUGIN_ENTRY_NAME);
	memcpy(&entry, &symbol, sizeof(entry));
	if (entry == NULL || dlerror() != NULL ||
	    (node->plugin = entry(SPA_FGN_PLUGIN_ABI_VERSION)) == NULL ||
	    node->plugin->struct_size < sizeof(*node->plugin) ||
	    node->plugin->abi_version != SPA_FGN_PLUGIN_ABI_VERSION ||
	    node->plugin->name == NULL || node->plugin->name[0] == '\0' ||
	    node->plugin->find_descriptor == NULL ||
	    (node->plugin->flags & ~SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY) != 0) {
		res = -ENOTSUP;
		goto error;
	}
	node->retain_library =
		(node->plugin->flags & SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY) != 0;
	if ((node->descriptor = node->plugin->find_descriptor(label)) == NULL ||
	    node->descriptor->struct_size < SPA_FGN_DESCRIPTOR_ABI_V7_SIZE ||
	    node->descriptor->version != SPA_FGN_PLUGIN_ABI_VERSION ||
	    node->descriptor->name == NULL ||
	    !spa_streq(node->descriptor->name, label) ||
	    strlen(node->descriptor->name) > SPA_FGN_LOCAL_NAME_MAX ||
	    node->descriptor->n_ports > FGN_MAX_PORTS_PER_NODE ||
	    node->descriptor->ports == NULL || node->descriptor->instantiate == NULL ||
	    node->descriptor->cleanup == NULL ||
	    node->descriptor->get_port_format == NULL ||
	    (node->descriptor->enum_prop_info != NULL &&
	     node->descriptor->get_prop == NULL) ||
	    ((node->descriptor->prepare_props != NULL ||
	      node->descriptor->commit_props != NULL ||
	      node->descriptor->discard_props != NULL) &&
	     (node->descriptor->prepare_props == NULL ||
	      node->descriptor->commit_props == NULL ||
	      node->descriptor->discard_props == NULL)) ||
	    ((node->descriptor->prepare_parameter != NULL ||
	      node->descriptor->commit_parameter != NULL ||
	      node->descriptor->discard_parameter != NULL) &&
	     (node->descriptor->prepare_parameter == NULL ||
	      node->descriptor->commit_parameter == NULL ||
	      node->descriptor->discard_parameter == NULL)) ||
	    ((node->descriptor->prepare_parameters != NULL ||
	      node->descriptor->adopt_parameters != NULL) &&
	     (node->descriptor->prepare_parameters == NULL ||
	      node->descriptor->adopt_parameters == NULL ||
	      node->descriptor->commit_parameter == NULL ||
	      node->descriptor->discard_parameter == NULL)) ||
	    node->descriptor->process == NULL) {
		res = -ENOTSUP;
		goto error;
	}
	if (spa_fgn_descriptor_has_process_flags(node->descriptor)) {
		node->process_flags = node->descriptor->process_flags;
		if (node->process_flags & ~SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION) {
			res = -ENOTSUP;
			goto error;
		}
	}
	if ((res = node->descriptor->instantiate(node->descriptor,
			config ?: "{}",
			spa_fgn_worker_group_get_executor(graph->workers),
			&node->instance)) < 0 || node->instance == NULL)
		goto error;

	if ((node->ports = calloc(node->descriptor->n_ports,
			sizeof(*node->ports))) == NULL) {
		res = -ENOMEM;
		goto error;
	}
	for (i = 0; i < node->descriptor->n_ports; i++) {
		const struct spa_fgn_port_info *info = &node->descriptor->ports[i];
		struct fgn_port *port = &node->ports[i];
		uint32_t j;

		if (info->struct_size < sizeof(*info) || info->name == NULL ||
		    info->name[0] == '\0' ||
		    strlen(info->name) > SPA_FGN_LOCAL_NAME_MAX ||
		    (info->flags & ~(SPA_FGN_PORT_FLAG_OPTIONAL |
				SPA_FGN_PORT_FLAG_PARAMETER |
				SPA_FGN_PORT_FLAG_CONDITIONAL)) != 0 ||
		    ((info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL) &&
		     info->direction != SPA_DIRECTION_OUTPUT) ||
		    ((info->flags & SPA_FGN_PORT_FLAG_PARAMETER) &&
		     (info->direction != SPA_DIRECTION_INPUT ||
		      !(info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) ||
		      node->descriptor->prepare_parameter == NULL)) ||
		    (info->direction != SPA_DIRECTION_INPUT &&
		     info->direction != SPA_DIRECTION_OUTPUT)) {
			res = -EINVAL;
			goto error;
		}
		for (j = 0; j < i; j++)
			if (node->descriptor->ports[j].index == info->index ||
			    spa_streq(node->descriptor->ports[j].name, info->name)) {
				res = -EEXIST;
				goto error;
			}
		if (info->n_metas >= SPA_FGN_MAX_METAS || info->propagation > SPA_META_PROPAGATION_DROP ||
		    (info->n_metas && info->metas == NULL)) { res = -EINVAL; goto error; }
		uint32_t metadata_bytes = sizeof(struct spa_meta_header);
		for (uint32_t k = 0; k < info->n_metas; k++) {
			const struct spa_meta_requirement *r = &info->metas[k];
			if (r->type == SPA_META_Header || r->reserved || r->flags & ~SPA_META_REQUIREMENT_REQUIRED ||
			    !spa_meta_record_layout_validate(r->type, r->size, SPA_FGN_MAX_META_BYTES) ||
			    SPA_ROUND_UP_N(r->size, 8) > SPA_FGN_MAX_META_BYTES - metadata_bytes) {
				res = -EINVAL; goto error;
			}
			metadata_bytes += SPA_ROUND_UP_N(r->size, 8);
			for (uint32_t l = 0; l < k; l++) if (info->metas[l].type == r->type) { res = -EEXIST; goto error; }
		}
		port->node = node;
		if ((res = prepare_port_metadata(node, info, port)) < 0)
			goto error;
		port->external = SPA_ID_INVALID;
		if ((res = node->descriptor->get_port_format(node->instance,
				info->index, &port->format)) < 0 ||
		    (res = format_size(port->format, &port->payload_size)) < 0)
			goto error;
		port->element_size = spa_element_type_size(port->format->element_type);
		if (info->direction == SPA_DIRECTION_INPUT)
			n_input++;
		else
			n_output++;
	}
	node->n_inputs = n_input;
	node->n_outputs = n_output;
	if ((n_input > 0 &&
	     (node->inputs = calloc(n_input, sizeof(*node->inputs))) == NULL) ||
	    (n_output > 0 &&
	     (node->outputs = calloc(n_output, sizeof(*node->outputs))) == NULL)) {
		res = -ENOMEM;
		goto error;
	}
	if (n_output > 0 && (node->process_flags & SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION)) {
		node->output_layouts = calloc(n_output, sizeof(*node->output_layouts));
		if (node->output_layouts == NULL) {
			res = -ENOMEM;
			goto error;
		}
	}
	for (uint32_t o = 0; o < node->descriptor->n_ports; o++) {
		const struct spa_fgn_port_info *out = node->ports[o].info;
		if (out->direction != SPA_DIRECTION_OUTPUT || out->propagation != SPA_META_PROPAGATION_PRESERVE) continue;
		for (uint32_t in = 0; in < node->descriptor->n_ports; in++) {
			const struct spa_fgn_port_info *source = node->ports[in].info;
			if (source->direction != SPA_DIRECTION_INPUT || source->flags & SPA_FGN_PORT_FLAG_PARAMETER) continue;
			for (uint32_t m = 0; m < source->n_metas; m++) {
				if (spa_meta_type_is_transport_owned(source->metas[m].type)) continue;
				bool found = false;
				for (uint32_t d = 0; d < out->n_metas; d++)
					if (source->metas[m].type == out->metas[d].type && source->metas[m].size == out->metas[d].size) found = true;
				if (!found) { res = -ENOTSUP; goto error; }
			}
		}
	}
	n_input = n_output = 0;
	for (i = 0; i < node->descriptor->n_ports; i++) {
		struct fgn_port *port = &node->ports[i];
		if (port->info->direction == SPA_DIRECTION_INPUT)
			node->inputs[n_input++] = port;
		else {
			node->outputs[n_output++] = port;
			if ((res = storage_init(&port->storage, port->format,
					port->payload_size, port->info)) < 0)
				goto error;
		}
	}
	if (node->descriptor->enum_prop_info != NULL) {
		for (i = 0; ; i++) {
			struct spa_fgn_property_info info = { .struct_size = sizeof(info) };
			struct spa_fgn_property_info *tmp;
			size_t properties_size;
			uint32_t j;

			res = node->descriptor->enum_prop_info(node->instance, i, &info);
			if (res == 0)
				break;
			if (res < 0 || (res = validate_property_info(&info)) < 0) {
				res = res < 0 ? res : -EINVAL;
				goto error;
			}
			for (j = 0; j < node->n_properties; j++)
				if (node->properties[j].id == info.id ||
				    spa_streq(node->properties[j].name, info.name)) {
					res = -EEXIST;
					goto error;
				}
			if ((res = next_array_size(node->n_properties,
					FGN_MAX_PROPERTIES_PER_NODE,
					sizeof(*tmp), &properties_size)) < 0 ||
			    (tmp = realloc(node->properties, properties_size)) == NULL) {
				if (res == 0)
					res = -ENOMEM;
				goto error;
			}
			node->properties = tmp;
			node->properties[node->n_properties++] = info;
		}
	}
	if (have_props &&
	    (res = node_prepare_initial_props(node, &props)) < 0)
		goto error;
	{
		struct fgn_node **tmp;
		size_t nodes_size;
		if ((res = next_array_size(graph->n_nodes, FGN_MAX_NODES,
				sizeof(*tmp), &nodes_size)) < 0)
			goto error;
		tmp = realloc(graph->nodes, nodes_size);
		if (tmp == NULL) {
			res = -ENOMEM;
			goto error;
		}
		graph->nodes = tmp;
		graph->nodes[graph->n_nodes++] = node;
	}
	free(config);
	return 0;
error:
	free(config);
	free(measurement_source);
	node_free(node);
	return res;
}

static int load_link(struct spa_fgn_graph *graph, struct spa_json *json)
{
	char key[256], output[512] = "", input[512] = "";
	const char *token;
	struct fgn_port *out_port, *in_port;
	struct fgn_link *links;
	size_t links_size;
	bool retained = false, have_retained = false;
	int len, res;

	while ((len = spa_json_object_next(json, key, sizeof(key), &token)) > 0) {
		char *target;
		if (spa_streq(key, "output"))
			target = output;
		else if (spa_streq(key, "input"))
			target = input;
		else if (spa_streq(key, "retain")) {
			if (have_retained || spa_json_parse_bool(token, len, &retained) <= 0)
				return -EINVAL;
			have_retained = true;
			continue;
		}
		else
			return -EINVAL;
		if (spa_json_parse_stringn(token, len, target, 512) <= 0)
			return -EINVAL;
	}
	if ((out_port = resolve_port(graph, output, SPA_DIRECTION_OUTPUT)) == NULL ||
	    (in_port = resolve_port(graph, input, SPA_DIRECTION_INPUT)) == NULL)
		return -ENOENT;
	if (in_port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
		return -ENOTSUP;
	if (in_port->source != NULL || in_port->external != SPA_ID_INVALID)
		return -EBUSY;
	if (!format_equal(out_port->format, in_port->format))
		return -EINVAL;
	for (uint32_t i = 0; i < in_port->info->n_metas; i++) {
		const struct spa_meta_requirement *r = &in_port->info->metas[i];
		bool found = false;
		for (uint32_t j = 0; j < out_port->info->n_metas; j++)
			if (out_port->info->metas[j].type == r->type && out_port->info->metas[j].size == r->size) found = true;
		if ((r->flags & SPA_META_REQUIREMENT_REQUIRED) && (!found || retained))
			return -ENOTSUP;
	}
	if (retained) {
		if (!graph->independent_inputs)
			return -EINVAL;
		in_port->retained = true;
		in_port->node->has_retained_input = true;
		/* The aggregate publication owns its metadata. A retained correction
		 * supplies numeric values without borrowing a past exposure identity. */
		const struct spa_fgn_port_info numeric_input = { 0 };
		if ((res = storage_init(&in_port->storage,
				in_port->format, in_port->payload_size, &numeric_input)) < 0)
			return res;
	}
	if ((len = next_array_size(graph->n_links, FGN_MAX_LINKS,
			 sizeof(*links), &links_size)) < 0)
		return len;
	if ((links = realloc(graph->links, links_size)) == NULL)
		return -ENOMEM;
	graph->links = links;
	graph->links[graph->n_links++] = (struct fgn_link) {
		.output = out_port,
		.input = in_port,
	};
	in_port->source = out_port;
	out_port->n_consumers++;
	in_port->node->indegree++;
	return 0;
}

static int add_external_port(struct spa_fgn_graph *graph, enum spa_direction direction,
		struct fgn_port *port, const char *name)
{
	struct fgn_port ***ports = direction == SPA_DIRECTION_INPUT ? &graph->inputs : &graph->outputs;
	uint32_t *count = direction == SPA_DIRECTION_INPUT ? &graph->n_inputs : &graph->n_outputs;
	struct fgn_port **tmp;
	char qualified[FGN_ENDPOINT_SIZE];
	size_t size;
	int res;

	if (port == NULL || port->external != SPA_ID_INVALID ||
	    (direction == SPA_DIRECTION_INPUT && port->source != NULL))
		return -EINVAL;
	if ((res = next_array_size(*count, FGN_MAX_EXTERNAL_PORTS, sizeof(*tmp), &size)) < 0)
		return res;
	if (name == NULL) {
		snprintf(qualified, sizeof(qualified), "%s:%s", port->node->name, port->info->name);
		name = qualified;
	}
	for (uint32_t i = 0; i < *count; i++)
		if (spa_streq((*ports)[i]->external_name, name))
			return -EEXIST;
	if ((tmp = realloc(*ports, size)) == NULL)
		return -ENOMEM;
	*ports = tmp;
	if ((port->external_name = strdup(name)) == NULL)
		return -ENOMEM;
	port->external = *count;
	tmp[(*count)++] = port;
	return 0;
}

static int export_string(const char *token, int len, char *value, size_t size)
{
	/* One decoded byte may take six source bytes as a Unicode escape. */
	char decoded[6 * FGN_ENDPOINT_SIZE + 2], *end;
	size_t n;

	if (spa_json_is_container(token, len) || spa_json_is_null(token, len) ||
	    spa_json_is_bool(token, len))
		return -EINVAL;
	if ((size_t)len >= sizeof(decoded))
		return -ENOSPC;
	/* The SPA decoder returns success rather than the decoded byte count.
	 * Leave the unused tail nonzero so an embedded NUL is distinguishable
	 * from its final terminator. */
	memset(decoded, 0xff, len + 1);
	if (spa_json_parse_stringn(token, len, decoded, sizeof(decoded)) <= 0)
		return -EINVAL;
	n = strlen(decoded);
	if (memchr(decoded + n + 1, 0, len - n) != NULL || n == strspn(decoded, " \t\r\n\f\v"))
		return -EINVAL;
	if (!spa_json_is_string(token, len)) {
		spa_strtof(decoded, &end);
		if (*end == '\0')
			return -EINVAL;
	}
	return copy_string(value, size, decoded);
}

static int load_external_ports(struct spa_fgn_graph *graph, struct spa_json *json,
		enum spa_direction direction)
{
	const char *token;
	int len, res;

	while ((len = spa_json_next(json, &token)) > 0) {
		char reference[FGN_ENDPOINT_SIZE] = "", name[FGN_ENDPOINT_SIZE] = "";
		struct fgn_port *port = NULL;
		bool camera_reference = false, have_camera_reference = false;

		if (spa_json_is_object(token, len)) {
			struct spa_json object;
			spa_json_enter(json, &object);
			while ((len = spa_json_next(&object, &token)) > 0) {
				char key[32], *field;
				if ((res = export_string(token, len, key, sizeof(key))) < 0)
					return res;
				if (spa_streq(key, "camera-reference-timestamp")) {
					if (have_camera_reference || !graph->independent_inputs ||
					    direction != SPA_DIRECTION_OUTPUT ||
					    (len = spa_json_next(&object, &token)) <= 0 ||
					    spa_json_parse_bool(token, len, &camera_reference) <= 0)
						return -EINVAL;
					have_camera_reference = true;
					continue;
				}
				if (spa_streq(key, "name"))
					field = name;
				else if (spa_streq(key, "endpoint"))
					field = reference;
				else
					return -EINVAL;
				if (field[0] != '\0' || (len = spa_json_next(&object, &token)) <= 0)
					return -EINVAL;
				if ((res = export_string(token, len, field, FGN_ENDPOINT_SIZE)) < 0)
					return res;
			}
			if (len < 0 || name[0] == '\0' || reference[0] == '\0')
				return -EINVAL;
		} else if ((res = export_string(token, len, reference, sizeof(reference))) < 0)
			return res;

		if (strchr(reference, ':') != NULL)
			port = resolve_port(graph, reference, direction);
		else {
			struct fgn_node *node = find_node(graph, reference);
			if (node != NULL) {
				if (direction == SPA_DIRECTION_INPUT && node->n_inputs == 1)
					port = node->inputs[0];
				else if (direction == SPA_DIRECTION_OUTPUT && node->n_outputs == 1)
					port = node->outputs[0];
			}
		}
		if ((res = add_external_port(graph, direction, port, name[0] ? name : NULL)) < 0)
			return res;
		port->camera_reference = camera_reference;
	}
	return len < 0 ? -EINVAL : 0;
}

static int load_default_ports(struct spa_fgn_graph *graph, enum spa_direction direction)
{
	struct fgn_node *node = direction == SPA_DIRECTION_INPUT
		? graph->nodes[0] : graph->nodes[graph->n_nodes - 1];
	struct fgn_port **ports = direction == SPA_DIRECTION_INPUT ? node->inputs : node->outputs;
	uint32_t count = direction == SPA_DIRECTION_INPUT ? node->n_inputs : node->n_outputs;
	int res;

	for (uint32_t i = 0; i < count; i++) {
		if (direction == SPA_DIRECTION_INPUT && ports[i]->source != NULL)
			continue;
		if ((res = add_external_port(graph, direction, ports[i], NULL)) < 0)
			return res;
	}
	return 0;
}

static int sort_graph(struct spa_fgn_graph *graph)
{
	uint32_t *indegree, done = 0, i, j;
	bool progress;

	if ((graph->order = calloc(graph->n_nodes, sizeof(*graph->order))) == NULL ||
	    (indegree = calloc(graph->n_nodes, sizeof(*indegree))) == NULL) {
		free(indegree);
		return -ENOMEM;
	}
	for (i = 0; i < graph->n_nodes; i++)
		indegree[i] = graph->nodes[i]->indegree;
	do {
		progress = false;
		for (i = 0; i < graph->n_nodes; i++) {
			struct fgn_node *node = graph->nodes[i];
			bool already = false;
			if (indegree[i] != 0)
				continue;
			for (j = 0; j < done; j++)
				already |= graph->order[j] == node;
			if (already)
				continue;
			graph->order[done++] = node;
			progress = true;
			for (j = 0; j < graph->n_links; j++) {
				struct fgn_link *link = &graph->links[j];
				uint32_t k;
				if (link->output->node != node)
					continue;
				for (k = 0; k < graph->n_nodes; k++)
					if (graph->nodes[k] == link->input->node &&
					    indegree[k] > 0)
						indegree[k]--;
			}
		}
	} while (progress && done < graph->n_nodes);
	free(indegree);
	return done == graph->n_nodes ? 0 : -ELOOP;
}

static bool format_has_rate(const struct spa_fgn_format *format)
{
	return format->rate_num != 0;
}

static bool format_rate_equal(const struct spa_fgn_format *first,
		const struct spa_fgn_format *second)
{
	return first->rate_num == second->rate_num &&
		first->rate_denom == second->rate_denom;
}

static bool input_gated_by_conditional_output(const struct fgn_port *port)
{
	const struct fgn_node *node = port->node;
	uint32_t i;

	/* The node consumes this input only when its required conditional input
	 * publishes, even if the graph activates at a faster block rate. */
	for (i = 0; i < node->n_inputs; i++) {
		const struct fgn_port *input = node->inputs[i];
		const struct fgn_port *source = input->source;

		if (source != NULL &&
		    !(input->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) &&
		    ((source->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL) ||
		     source->node->conditionally_scheduled) &&
		    format_rate_equal(source->format, port->format))
			return true;
	}
	return false;
}

/* A node with a required, unavailable input cannot publish in that cycle.
 * Walk in execution order so this applies through ordinary frame stages. */
static void mark_conditional_nodes(const struct spa_fgn_graph *graph)
{
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			const struct fgn_port *input = node->inputs[j];
			const struct fgn_port *source = input->source;
			if (source == NULL || input->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL)
				continue;
			if (source->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL ||
			    source->node->conditionally_scheduled) {
				node->conditionally_scheduled = true;
				break;
			}
		}
	}
}

static int validate_graph(const struct spa_fgn_graph *graph)
{
	const struct spa_fgn_format *activation_rate = NULL;
	uint32_t i, j;

	if (graph->n_inputs == 0 && graph->n_outputs == 0)
		return -EINVAL;
	for (i = 0; !graph->independent_inputs && i < graph->n_inputs; i++) {
		const struct fgn_port *port = graph->inputs[i];

		if (port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER ||
		    !format_has_rate(port->format) ||
		    input_gated_by_conditional_output(port))
			continue;
		if (activation_rate == NULL)
			activation_rate = port->format;
		else if (!format_rate_equal(activation_rate, port->format))
			return -EINVAL;
	}
	for (i = 0; i < graph->n_nodes; i++) {
		const struct fgn_node *node = graph->nodes[i];
		const struct spa_fgn_format *input_rate = NULL;

		for (j = 0; j < node->n_inputs; j++) {
			const struct fgn_port *port = node->inputs[j];
			if (port->source == NULL && port->external == SPA_ID_INVALID &&
			    !(port->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL))
				return -ENOTCONN;
			if (port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER ||
			    !format_has_rate(port->format))
				continue;
			if (input_rate == NULL)
				input_rate = port->format;
			else if (!format_rate_equal(input_rate, port->format))
				return -EINVAL;
		}
		for (j = 0; j < node->n_outputs; j++) {
			const struct fgn_port *port = node->outputs[j];

			if (input_rate == NULL || !format_has_rate(port->format) ||
			    format_rate_equal(input_rate, port->format))
				continue;
			if (!(port->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL))
				return -EINVAL;
		}
	}
	return 0;
}

static int queue_initial_property_transaction(struct spa_fgn_graph *graph)
{
	struct fgn_transaction *transactions;
	uint32_t count = 0, i;

	for (i = 0; i < graph->n_nodes; i++)
		if (graph->nodes[i]->initial_prepared != NULL)
			count++;
	if (count == 0)
		return 0;
	if ((transactions = calloc(count, sizeof(*transactions))) == NULL)
		return -ENOMEM;
	count = 0;
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->nodes[i];

		if (node->initial_prepared == NULL)
			continue;
		transactions[count++] = (struct fgn_transaction) {
			.node = node,
			.prepared = node->initial_prepared,
		};
		node->initial_prepared = NULL;
	}
	graph->property_transactions = transactions;
	graph->n_property_transactions = count;
	atomic_store_explicit(&graph->property_transaction_state,
			FGN_TRANSACTION_PENDING, memory_order_release);
	return 0;
}

static int resolve_measurement_sources(const struct spa_fgn_graph *graph)
{
	for (uint32_t i = 0; i < graph->n_nodes; i++)
		graph->order[i]->order_index = i;
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *consumer = graph->order[i];
		struct fgn_node *source;
		bool reachable[FGN_MAX_NODES] = { false };

		if (consumer->measurement_source_name == NULL)
			continue;
		source = find_node(graph, consumer->measurement_source_name);
		if (source == NULL || source->order_index >= i)
			return -EINVAL;
		if (!spa_fgn_descriptor_has_measurement(source->descriptor) ||
		    !spa_fgn_descriptor_has_measurement(consumer->descriptor) ||
		    source->descriptor->get_measurement == NULL ||
		    consumer->descriptor->set_measurement == NULL)
			return -ENOTSUP;
		reachable[source->order_index] = true;
		for (uint32_t j = source->order_index + 1; j <= i; j++) {
			struct fgn_node *node = graph->order[j];
			for (uint32_t k = 0; k < node->n_inputs; k++) {
				const struct fgn_port *input = node->inputs[k];
				if (input->source != NULL && !input->retained &&
				    !(input->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) &&
				    reachable[input->source->node->order_index]) {
					reachable[j] = true;
					break;
				}
			}
		}
		if (!reachable[i])
			return -EINVAL;
		source->reports_measurement = true;
		consumer->measurement_source = source;
	}
	return 0;
}

static bool declares_reference_timestamp(const struct spa_fgn_port_info *info)
{
	for (uint32_t i = 0; i < info->n_metas; i++)
		if (info->metas[i].type == SPA_META_ReferenceTimestamp)
			return true;
	return false;
}

static int expose_reference_timestamp(struct fgn_port *port)
{
	const struct spa_fgn_port_info *info = port->info;
	uint32_t bytes = sizeof(struct spa_meta_header) +
		sizeof(struct spa_meta_reference_timestamp);

	if (info->flags & SPA_FGN_PORT_FLAG_PARAMETER || declares_reference_timestamp(info))
		return 0;
	if (info->n_metas + 1 >= SPA_FGN_MAX_METAS)
		return -ENOSPC;
	for (uint32_t i = 0; i < info->n_metas; i++)
		bytes += SPA_ROUND_UP_N(info->metas[i].size, 8);
	if (bytes > SPA_FGN_MAX_META_BYTES)
		return -ENOSPC;
	port->external_metas = calloc(info->n_metas + 1, sizeof(*port->external_metas));
	if (port->external_metas == NULL)
		return -ENOMEM;
	for (uint32_t i = 0; i < info->n_metas; i++)
		port->external_metas[i] = info->metas[i];
	port->external_metas[info->n_metas] = (struct spa_meta_requirement) {
		.type = SPA_META_ReferenceTimestamp,
		.size = sizeof(struct spa_meta_reference_timestamp),
	};
	port->external_info = *info;
	port->external_info.metas = port->external_metas;
	port->external_info.n_metas++;
	return 0;
}

static int prepare_composition_publications(struct spa_fgn_graph *graph)
{
	static const struct spa_meta_requirement facts[] = {
		{ SPA_META_AcquisitionIdentity, sizeof(struct spa_meta_acquisition_identity), 0, 0 },
		{ SPA_META_ReferenceTimestamp, sizeof(struct spa_meta_reference_timestamp), 0, 0 },
	};
	bool has_composition = false;
	int res;

	if (!graph->independent_inputs)
		return 0;
	for (uint32_t i = 0; i < graph->n_inputs; i++)
		if ((res = expose_reference_timestamp(graph->inputs[i])) < 0)
			return res;
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];

		if (node->has_retained_input) {
			if (has_composition)
				return -ENOTSUP;
			has_composition = true;
		}
		node->publishes_composition = node->has_retained_input;
		for (uint32_t k = 0; k < node->n_inputs; k++) {
			const struct fgn_port *input = node->inputs[k];
			if (input->source != NULL &&
			    !(input->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) &&
			    input->source->node->publishes_composition)
				node->publishes_composition = true;
		}
		for (uint32_t k = 0; k < node->n_outputs; k++) {
			struct fgn_port *port = node->outputs[k];

			if (port->external == SPA_ID_INVALID)
				continue;
			if (!node->publishes_composition) {
				if (port->camera_reference &&
				    (res = expose_reference_timestamp(port)) < 0)
					return res;
				continue;
			}
			for (uint32_t m = 0; m < port->info->n_metas; m++)
				if (port->info->metas[m].flags & SPA_META_REQUIREMENT_REQUIRED)
					return -ENOTSUP;
			port->external_info = *port->info;
			port->external_info.metas = facts;
			port->external_info.n_metas = SPA_N_ELEMENTS(facts);
			port->external_info.propagation = SPA_META_PROPAGATION_PRODUCE;
		}
	}
	if (!has_composition)
		return 0;
	if (getentropy(graph->composition_identity.domain,
			sizeof(graph->composition_identity.domain)) < 0)
		return -errno;
	graph->composition_identity.flags = SPA_META_RECORD_VALID;
	graph->composition_identity.generation = 1;
	return 0;
}

static int parse_workers(struct spa_json *parent, const char *token, int len,
		uint32_t *n_helpers)
{
	struct spa_json object;
	bool have_helpers = false;
	char key[256];
	int value, item_len;
	const char *item;

	if (n_helpers == NULL || !spa_json_is_object(token, len))
		return -EINVAL;
	spa_json_enter(parent, &object);
	while ((item_len = spa_json_object_next(&object, key, sizeof(key),
			&item)) > 0) {
		if (!spa_streq(key, "helpers") || have_helpers ||
		    spa_json_parse_int(item, item_len, &value) <= 0 || value < 0 ||
		    value > (int)SPA_FGN_EXECUTOR_MAX_HELPERS)
			return -EINVAL;
		*n_helpers = (uint32_t)value;
		have_helpers = true;
	}
	return have_helpers ? 0 : -EINVAL;
}

static int prepare_process_buffers(struct spa_fgn_graph *graph)
{
	struct spa_fgn_buffer *next;
	size_t count = 0;

	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		const struct fgn_node *node = graph->nodes[i];

		if (spa_overflow_add(count, node->n_inputs, &count) ||
		    spa_overflow_add(count, node->n_outputs, &count))
			return -EOVERFLOW;
	}
	if (count == 0)
		return 0;
	if (spa_overflow_mul(count, sizeof(*next), &graph->process_buffers_size))
		return -EOVERFLOW;
	if ((next = graph->process_buffers = calloc(count, sizeof(*next))) == NULL)
		return -ENOMEM;

	/* Pack the slices without gaps so output ownership checks can use
	 * the same region for all process descriptors. */
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->nodes[i];

		if (node->n_inputs != 0) {
			node->process_inputs = next;
			next += node->n_inputs;
		}
		if (node->n_outputs != 0) {
			node->process_outputs = next;
			next += node->n_outputs;
		}
	}
	return 0;
}

int spa_fgn_graph_new(const char *config, struct spa_fgn_graph **result)
{
	struct spa_fgn_graph *graph;
	struct spa_json top, child, nodes = { 0 }, links = { 0 };
	struct spa_json inputs = { 0 }, outputs = { 0 };
	bool have_nodes = false, have_links = false;
	bool have_inputs = false, have_outputs = false, have_workers = false;
	bool have_independent_inputs = false, have_execution_groups = false;
	uint32_t n_helpers = 0;
	char key[256];
	const char *token;
	int len, res;

	if (config == NULL || result == NULL)
		return -EINVAL;
	*result = NULL;
	if ((graph = calloc(1, sizeof(*graph))) == NULL)
		return -ENOMEM;
	if (spa_json_begin_object(&top, config, strlen(config)) <= 0) {
		res = -EINVAL;
		goto error;
	}
	while ((len = spa_json_object_next(&top, key, sizeof(key), &token)) > 0) {
		struct spa_json *target;
		bool *present;
		char expected;

		if (spa_streq(key, "workers")) {
			if (have_workers) {
				res = -EINVAL;
				goto error;
			}
			if ((res = parse_workers(&top, token, len, &n_helpers)) < 0)
				goto error;
			have_workers = true;
			continue;
		} else if (spa_streq(key, "execution-groups")) {
			if (have_execution_groups ||
			    spa_json_parse_bool(token, len, &graph->execution_groups) <= 0) {
				res = -EINVAL;
				goto error;
			}
			have_execution_groups = true;
			continue;
		} else if (spa_streq(key, "independent-inputs")) {
			if (have_independent_inputs ||
			    spa_json_parse_bool(token, len, &graph->independent_inputs) <= 0) {
				res = -EINVAL;
				goto error;
			}
			have_independent_inputs = true;
			continue;
		} else if (spa_streq(key, "nodes")) {
			target = &nodes; present = &have_nodes; expected = '[';
		} else if (spa_streq(key, "links")) {
			target = &links; present = &have_links; expected = '[';
		} else if (spa_streq(key, "inputs")) {
			target = &inputs; present = &have_inputs; expected = '[';
		} else if (spa_streq(key, "outputs")) {
			target = &outputs; present = &have_outputs; expected = '[';
		} else {
			res = -EINVAL;
			goto error;
		}
		if (*present || token[0] != expected) {
			res = -EINVAL;
			goto error;
		}
		spa_json_enter(&top, target);
		*present = true;
	}
	if (!have_nodes) {
		res = -EINVAL;
		goto error;
	}
	if ((res = spa_fgn_worker_group_new(n_helpers, &graph->workers)) < 0)
		goto error;
	while (spa_json_enter_object(&nodes, &child) > 0)
		if ((res = load_node(graph, &child)) < 0)
			goto error;
	if (graph->n_nodes == 0) {
		res = -EINVAL;
		goto error;
	}
	if (have_links)
		while (spa_json_enter_object(&links, &child) > 0)
			if ((res = load_link(graph, &child)) < 0)
				goto error;
	if (have_inputs && (res = load_external_ports(graph, &inputs,
			SPA_DIRECTION_INPUT)) < 0)
		goto error;
	if (have_outputs && (res = load_external_ports(graph, &outputs,
			SPA_DIRECTION_OUTPUT)) < 0)
		goto error;
	if (!have_inputs && (res = load_default_ports(graph,
			SPA_DIRECTION_INPUT)) < 0)
		goto error;
	if (!have_outputs && (res = load_default_ports(graph,
			SPA_DIRECTION_OUTPUT)) < 0)
		goto error;
	if ((res = sort_graph(graph)) < 0)
		goto error;
	mark_conditional_nodes(graph);
	if ((res = validate_graph(graph)) < 0 ||
	    (res = resolve_measurement_sources(graph)) < 0 ||
	    (res = prepare_composition_publications(graph)) < 0 ||
	    (res = prepare_process_buffers(graph)) < 0 ||
	    (res = queue_initial_property_transaction(graph)) < 0)
		goto error;
	*result = graph;
	return 0;
error:
	spa_fgn_graph_free(graph);
	return res;
}

bool spa_fgn_graph_has_independent_inputs(const struct spa_fgn_graph *graph)
{
	return graph != NULL && graph->independent_inputs;
}

int spa_fgn_graph_trace_stages(struct spa_fgn_graph *graph, const char *owner,
		uint64_t **words)
{
	struct stage_trace *trace;
	struct stage_buffer *buffer;
	int res;

	if (!graph || graph->active || graph->trace || !words || !owner || !*owner)
		return -EINVAL;
	if (graph->n_nodes > TRACE_STAGES || strlen(owner) >= sizeof(buffer->owner))
		return -E2BIG;
	for (uint32_t i = 0; i < graph->n_nodes; i++)
		if (strlen(graph->order[i]->name) >= sizeof(buffer->names[i]))
			return -E2BIG;
	trace = calloc(1, sizeof(*trace));
	if (!trace)
		return -ENOMEM;
	buffer = malloc(sizeof(*buffer));
	if (!buffer) {
		free(trace);
		return -ENOMEM;
	}
	memset(buffer, 0, sizeof(*buffer));
	atomic_init(&buffer->published, 0);
	buffer->kind = SPA_PROFILER_TIMING_FGN;
	buffer->stages = graph->n_nodes;
	strcpy(buffer->owner, owner);
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		const struct fgn_node *node = graph->order[i];
		size_t offset = strlen(node->name) + 1;
		memcpy(buffer->names[i], node->name, offset);
		/* Optional descriptor follows the v1 NUL-terminated node name.
		 * Always preserve the exact instance name if both do not fit. */
		if (strlen(node->descriptor->name) < sizeof(buffer->names[i]) - offset)
			strcpy(buffer->names[i] + offset, node->descriptor->name);
	}
	trace->buffer = buffer;
	const char *monitor = getenv("PIPEWIREAO_PROFILE_STAGES");
	trace->monitor = monitor && strcmp(monitor, "1") == 0;
	if (trace->monitor) buffer->paused = 1;
	trace->every = 1;
	const char *gpu = getenv("PIPEWIREAO_TRACE_GPU");
	if (gpu && (strcmp(gpu, "1") == 0 || strcmp(gpu, "algorithms") == 0)) {
		const char *every = getenv("PIPEWIREAO_TRACE_GPU_EVERY");
		const char *async = getenv("PIPEWIREAO_TRACE_GPU_ASYNC");
		bool defer = async && strcmp(async, "1") == 0;
		bool enabled = false;
		if (every && (strspn(every, "0123456789") != strlen(every) ||
				!spa_atou32(every, &trace->every, 10) || trace->every == 0)) {
			stage_trace_free(trace);
			return -EINVAL;
		}
		for (uint32_t i = 0; i < graph->n_nodes; i++) {
			void *library = graph->order[i]->library;
			struct stage_timer *timer = &trace->gpu[i + 1];
			if (!library)
				continue;
			timer->scope = (stage_gpu_timer)dlsym(library, "spa_fgn_cuda_timing_v1");
			if (!timer->scope)
				continue;
			enabled = true;
			if (strcmp(gpu, "algorithms") == 0)
				timer->spans = dlsym(library, "spa_fgn_cuda_timing_spans_v1");
			if (defer || timer->spans) {
				timer->take = dlsym(library, "spa_fgn_cuda_timing_take_v1");
				timer->read = dlsym(library, "spa_fgn_cuda_timing_read_v1");
				if (!timer->take || !timer->read) {
					stage_trace_free(trace);
					return -ENOTSUP;
				}
			}
		}
		trace->gpu[0] = trace->gpu[1];
		if (!enabled)
			trace->every = 1;
		else if (defer && (res = stage_start_reader(trace)) < 0) {
			stage_trace_free(trace);
			return res;
		}
	}
	graph->trace = trace;
	*words = (uint64_t *)buffer;
	return 0;
}

int spa_fgn_graph_discard_trace(struct spa_fgn_graph *graph)
{
	if (!graph || graph->active)
		return -EINVAL;
	stage_trace_free(graph->trace);
	graph->trace = NULL;
	return 0;
}

void spa_fgn_graph_free(struct spa_fgn_graph *graph)
{
	uint32_t i;

	if (graph == NULL)
		return;
	spa_fgn_graph_deactivate(graph);
	stage_trace_free(graph->trace);
	clear_graph_property_transaction(graph);
	clear_graph_parameter_transaction(graph);
	struct fgn_publication *pub = &graph->publication;
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
	if (pub->execution.process && getenv("PW_FGN_GROUP_TRACE"))
		fprintf(stderr, "FGN publication nodes=%u outputs=%u completed=%llu retries=%llu rejected=%llu\n",
			graph->n_nodes, graph->n_outputs, (unsigned long long)pub->published,
			(unsigned long long)pub->retries, (unsigned long long)pub->rejected);
#endif
	if (pub->execution.destroy)
		pub->execution.destroy(pub->execution.data);
	free(pub->ports);
	free(pub->payloads);
	for (i = graph->n_nodes; i > 0; i--)
		node_free(graph->nodes[i - 1]);
	free(graph->process_buffers);
	spa_fgn_worker_group_free(graph->workers);
	free(graph->outputs);
	free(graph->inputs);
	free(graph->order);
	free(graph->links);
	free(graph->nodes);
	free(graph);
}

uint32_t spa_fgn_graph_get_n_inputs(const struct spa_fgn_graph *graph)
{
	return graph != NULL ? graph->n_inputs : 0;
}

uint32_t spa_fgn_graph_get_n_outputs(const struct spa_fgn_graph *graph)
{
	return graph != NULL ? graph->n_outputs : 0;
}

static int external_port_at(const struct spa_fgn_graph *graph, enum spa_direction direction,
		uint32_t index, const struct fgn_port **port)
{
	if (graph == NULL)
		return -EINVAL;
	if (direction == SPA_DIRECTION_INPUT) {
		if (index >= graph->n_inputs)
			return -ENOENT;
		*port = graph->inputs[index];
	} else if (direction == SPA_DIRECTION_OUTPUT) {
		if (index >= graph->n_outputs)
			return -ENOENT;
		*port = graph->outputs[index];
	} else
		return -EINVAL;
	return 0;
}

int spa_fgn_graph_get_port_format(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port,
		const struct spa_fgn_format **format)
{
	const struct fgn_port *p;
	int res;
	if (format == NULL)
		return -EINVAL;
	if ((res = external_port_at(graph, direction, port, &p)) < 0)
		return res;
	*format = p->format;
	return 0;
}

int spa_fgn_graph_get_port_info(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port, const char **node_name,
		const struct spa_fgn_port_info **info)
{
	const struct fgn_port *p;
	int res;
	if (node_name == NULL || info == NULL)
		return -EINVAL;
	if ((res = external_port_at(graph, direction, port, &p)) < 0)
		return res;
	*node_name = p->node->name;
	*info = p->info;
	return 0;
}

int spa_fgn_graph_get_external_port_info(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port, const char **name,
		const struct spa_fgn_port_info **info)
{
	const struct fgn_port *p;
	int res;
	if (name == NULL || info == NULL)
		return -EINVAL;
	if ((res = external_port_at(graph, direction, port, &p)) < 0)
		return res;
	*name = p->external_name;
	*info = p->external_info.metas != NULL ? &p->external_info : p->info;
	return 0;
}

static uint32_t node_execution_index(const struct spa_fgn_graph *graph,
		const struct fgn_node *node)
{
	uint32_t i;

	for (i = 0; i < graph->n_nodes; i++)
		if (graph->order[i] == node)
			return i;
	return SPA_ID_INVALID;
}

static uint32_t node_port_ordinal(const struct fgn_node *node,
		const struct fgn_port *port, enum spa_direction direction)
{
	struct fgn_port *const *ports;
	uint32_t n_ports, i;

	if (direction == SPA_DIRECTION_INPUT) {
		ports = node->inputs;
		n_ports = node->n_inputs;
	} else if (direction == SPA_DIRECTION_OUTPUT) {
		ports = node->outputs;
		n_ports = node->n_outputs;
	} else {
		return SPA_ID_INVALID;
	}
	for (i = 0; i < n_ports; i++)
		if (ports[i] == port)
			return i;
	return SPA_ID_INVALID;
}

static int node_output_buffer_bytes(const struct fgn_node *node,
		uint64_t *allocated, uint64_t *internal)
{
	uint32_t i;

	*allocated = 0;
	*internal = 0;
	for (i = 0; i < node->n_outputs; i++) {
		const struct fgn_port *port = node->outputs[i];

		if (spa_overflow_add(*allocated, port->payload_size, allocated))
			return -EOVERFLOW;
		if (port->external == SPA_ID_INVALID)
			*internal += port->payload_size;
	}
	return 0;
}

static uint32_t node_capabilities(const struct fgn_node *node)
{
	uint32_t capabilities = SPA_FGN_NODE_CAPABILITY_NONE;
	uint32_t i;

	if (node->descriptor->reset != NULL)
		capabilities |= SPA_FGN_NODE_CAPABILITY_RESETTABLE;
	if (spa_fgn_descriptor_has_prepare_process_thread(node->descriptor) &&
	    node->descriptor->prepare_process_thread != NULL)
		capabilities |=
			SPA_FGN_NODE_CAPABILITY_PROCESS_THREAD_PREPARATION;
	for (i = 0; i < node->n_properties; i++)
		if (node->properties[i].flags & SPA_FGN_PROPERTY_FLAG_RUNTIME) {
			capabilities |=
				SPA_FGN_NODE_CAPABILITY_RUNTIME_PROPERTIES;
			break;
		}
	for (i = 0; i < node->n_inputs; i++)
		if (node->inputs[i]->info->flags & SPA_FGN_PORT_FLAG_PARAMETER) {
			capabilities |= SPA_FGN_NODE_CAPABILITY_PARAMETER_INPUTS;
			break;
		}
	for (i = 0; i < node->n_outputs; i++)
		if (node->outputs[i]->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL) {
			capabilities |= SPA_FGN_NODE_CAPABILITY_CONDITIONAL_OUTPUTS;
			break;
		}
	return capabilities;
}

int spa_fgn_graph_get_info(const struct spa_fgn_graph *graph,
		struct spa_fgn_graph_info *info)
{
	const struct spa_fgn_executor *executor;
	uint64_t allocated = 0, internal = 0;
	uint32_t i;

	if (graph == NULL || info == NULL)
		return -EINVAL;
	if (info->struct_size < sizeof(*info))
		return -ENOSPC;
	if ((executor = spa_fgn_worker_group_get_executor(graph->workers)) == NULL)
		return -EFAULT;
	for (i = 0; i < graph->n_nodes; i++) {
		uint64_t node_allocated, node_internal;

		if (node_output_buffer_bytes(graph->nodes[i], &node_allocated,
				&node_internal) < 0 ||
		    spa_overflow_add(allocated, node_allocated, &allocated) ||
		    spa_overflow_add(internal, node_internal, &internal))
			return -EOVERFLOW;
	}
	*info = (struct spa_fgn_graph_info) {
		.struct_size = sizeof(*info),
		.n_nodes = graph->n_nodes,
		.n_links = graph->n_links,
		.n_inputs = graph->n_inputs,
		.n_outputs = graph->n_outputs,
		.n_lanes = executor->n_lanes,
		.executor_flags = executor->flags,
		.allocated_output_buffer_bytes = allocated,
		.internal_output_buffer_bytes = internal,
	};
	return 0;
}

int spa_fgn_graph_get_node_info(const struct spa_fgn_graph *graph,
		uint32_t execution_index, struct spa_fgn_node_info *info)
{
	const struct fgn_node *node;
	uint64_t allocated, internal;

	if (graph == NULL || info == NULL)
		return -EINVAL;
	if (info->struct_size < sizeof(*info))
		return -ENOSPC;
	if (execution_index >= graph->n_nodes)
		return -ENOENT;
	node = graph->order[execution_index];
	if (node_output_buffer_bytes(node, &allocated, &internal) < 0)
		return -EOVERFLOW;
	*info = (struct spa_fgn_node_info) {
		.struct_size = sizeof(*info),
		.execution_index = execution_index,
		.capabilities = node_capabilities(node),
		.plugin_flags = node->plugin->flags,
		.name = node->name,
		.plugin_path = node->plugin_path,
		.plugin_name = node->plugin->name,
		.descriptor_name = node->descriptor->name,
		.n_inputs = node->n_inputs,
		.n_outputs = node->n_outputs,
		.n_properties = node->n_properties,
		.allocated_output_buffer_bytes = allocated,
		.internal_output_buffer_bytes = internal,
	};
	return 0;
}

int spa_fgn_graph_get_node_port_info(const struct spa_fgn_graph *graph,
		uint32_t execution_index, enum spa_direction direction,
		uint32_t port_ordinal, struct spa_fgn_graph_port_info *info)
{
	const struct fgn_node *node;
	const struct fgn_port *port;
	uint32_t source_execution_index = SPA_ID_INVALID;
	uint32_t source_port_ordinal = SPA_ID_INVALID;

	if (graph == NULL || info == NULL)
		return -EINVAL;
	if (info->struct_size < sizeof(*info))
		return -ENOSPC;
	if (execution_index >= graph->n_nodes)
		return -ENOENT;
	node = graph->order[execution_index];
	if (direction == SPA_DIRECTION_INPUT) {
		if (port_ordinal >= node->n_inputs)
			return -ENOENT;
		port = node->inputs[port_ordinal];
	} else if (direction == SPA_DIRECTION_OUTPUT) {
		if (port_ordinal >= node->n_outputs)
			return -ENOENT;
		port = node->outputs[port_ordinal];
	} else {
		return -EINVAL;
	}
	if (port->source != NULL) {
		source_execution_index = node_execution_index(graph,
				port->source->node);
		source_port_ordinal = node_port_ordinal(port->source->node,
				port->source, SPA_DIRECTION_OUTPUT);
		if (source_execution_index == SPA_ID_INVALID ||
		    source_port_ordinal == SPA_ID_INVALID)
			return -EFAULT;
	}
	*info = (struct spa_fgn_graph_port_info) {
		.struct_size = sizeof(*info),
		.execution_index = execution_index,
		.direction = direction,
		.port_ordinal = port_ordinal,
		.info = port->info,
		.format = port->format,
		.payload_bytes = port->payload_size,
		.external_index = port->external,
		.source_execution_index = source_execution_index,
		.source_port_ordinal = source_port_ordinal,
		.n_consumers = direction == SPA_DIRECTION_OUTPUT
			? port->n_consumers : 0,
		.allocated_buffer_bytes = direction == SPA_DIRECTION_OUTPUT
			? port->payload_size : 0,
		.internal_buffer_bytes = direction == SPA_DIRECTION_OUTPUT &&
			port->external == SPA_ID_INVALID
			? port->payload_size : 0,
	};
	return 0;
}

int spa_fgn_graph_get_link_info(const struct spa_fgn_graph *graph,
		uint32_t link_index, struct spa_fgn_link_info *info)
{
	const struct fgn_link *link;
	uint32_t input_node, input_port, output_node, output_port;

	if (graph == NULL || info == NULL)
		return -EINVAL;
	if (info->struct_size < sizeof(*info))
		return -ENOSPC;
	if (link_index >= graph->n_links)
		return -ENOENT;
	link = &graph->links[link_index];
	output_node = node_execution_index(graph, link->output->node);
	output_port = node_port_ordinal(link->output->node, link->output,
			SPA_DIRECTION_OUTPUT);
	input_node = node_execution_index(graph, link->input->node);
	input_port = node_port_ordinal(link->input->node, link->input,
			SPA_DIRECTION_INPUT);
	if (output_node == SPA_ID_INVALID || output_port == SPA_ID_INVALID ||
	    input_node == SPA_ID_INVALID || input_port == SPA_ID_INVALID)
		return -EFAULT;
	*info = (struct spa_fgn_link_info) {
		.struct_size = sizeof(*info),
		.link_index = link_index,
		.output_execution_index = output_node,
		.output_port_ordinal = output_port,
		.input_execution_index = input_node,
		.input_port_ordinal = input_port,
	};
	return 0;
}

static int property_at(struct spa_fgn_graph *graph, uint32_t index,
		struct fgn_node **node, const struct spa_fgn_property_info **info)
{
	uint32_t i;

	for (i = 0; i < graph->n_nodes; i++) {
		if (index < graph->nodes[i]->n_properties) {
			*node = graph->nodes[i];
			*info = &graph->nodes[i]->properties[index];
			return 0;
		}
		index -= graph->nodes[i]->n_properties;
	}
	return -ENOENT;
}

int spa_fgn_graph_enum_prop_info(struct spa_fgn_graph *graph, uint32_t index,
		struct spa_pod_builder *builder, struct spa_pod **param)
{
	struct fgn_node *node;
	const struct spa_fgn_property_info *info;
	struct spa_pod_frame object, choice;
	struct spa_pod *pod;
	char name[512];
	uint32_t flags;
	int res;

	if (graph == NULL || builder == NULL)
		return -EINVAL;
	if ((res = property_at(graph, index, &node, &info)) < 0)
		return res == -ENOENT ? 0 : res;
	if (spa_scnprintf(name, sizeof(name), "%s:%s", node->name, info->name) < 0)
		return -ENOSPC;

	spa_pod_builder_push_object(builder, &object,
			SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo);
	spa_pod_builder_add(builder,
			SPA_PROP_INFO_name, SPA_POD_String(name),
			SPA_PROP_INFO_description,
			SPA_POD_String(info->description ?: ""),
			0);
	flags = !(info->flags & SPA_FGN_PROPERTY_FLAG_RUNTIME)
		? SPA_POD_PROP_FLAG_READONLY : 0;
	spa_pod_builder_prop(builder, SPA_PROP_INFO_type, flags);
	if (info->flags & SPA_FGN_PROPERTY_FLAG_RANGE) {
		spa_pod_builder_push_choice(builder, &choice, SPA_CHOICE_Range, 0);
		build_value(builder, &info->default_value);
		build_value(builder, &info->minimum);
		build_value(builder, &info->maximum);
		spa_pod_builder_pop(builder, &choice);
	} else if (info->flags & SPA_FGN_PROPERTY_FLAG_CHOICES) {
		uint32_t i;
		spa_pod_builder_push_choice(builder, &choice, SPA_CHOICE_Enum, 0);
		build_value(builder, &info->default_value);
		for (i = 0; i < info->n_choices; i++)
			build_value(builder, &info->choices[i].value);
		spa_pod_builder_pop(builder, &choice);
		spa_pod_builder_prop(builder, SPA_PROP_INFO_labels, 0);
		spa_pod_builder_push_struct(builder, &choice);
		for (i = 0; i < info->n_choices; i++) {
			build_value(builder, &info->choices[i].value);
			spa_pod_builder_string(builder,
					info->choices[i].description != NULL &&
					info->choices[i].description[0] != '\0'
					? info->choices[i].description
					: info->choices[i].name);
		}
		spa_pod_builder_pop(builder, &choice);
	} else {
		build_value(builder, &info->default_value);
	}
	spa_pod_builder_add(builder,
			SPA_PROP_INFO_params, SPA_POD_Bool(true), 0);
	pod = spa_pod_builder_pop(builder, &object);
	if (pod == NULL)
		return -ENOSPC;
	if (param != NULL)
		*param = pod;
	return 1;
}

int spa_fgn_graph_get_props(struct spa_fgn_graph *graph,
		struct spa_pod_builder *builder, struct spa_pod **props)
{
	struct spa_pod_frame object, values;
	struct spa_pod_builder_state state;
	struct spa_pod *pod;
	uint32_t i, j;
	int res;

	if (graph == NULL || builder == NULL)
		return -EINVAL;
	spa_pod_builder_get_state(builder, &state);
	spa_pod_builder_push_object(builder, &object,
			SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_prop(builder, SPA_PROP_params, 0);
	spa_pod_builder_push_struct(builder, &values);
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->nodes[i];
		uint64_t revision = node->descriptor->get_prop_revision != NULL
			? node->descriptor->get_prop_revision(node->instance) : 0;
		if ((revision & 1u) != 0) {
			res = -EAGAIN;
			goto error;
		}
		for (j = 0; j < node->n_properties; j++) {
			struct spa_fgn_value value;
			char name[512];
			if (node->descriptor->get_prop == NULL) {
				res = -ENOTSUP;
				goto error;
			}
			if ((res = node->descriptor->get_prop(node->instance,
					node->properties[j].id, &value)) < 0)
				goto error;
			if ((res = validate_value(&node->properties[j], &value)) < 0)
				goto error;
			spa_scnprintf(name, sizeof(name), "%s:%s",
					node->name, node->properties[j].name);
			spa_pod_builder_string(builder, name);
			build_value(builder, &value);
		}
		if (node->descriptor->get_prop_revision != NULL) {
			uint64_t current =
					node->descriptor->get_prop_revision(node->instance);
			if (current != revision || (current & 1u) != 0) {
				res = -EAGAIN;
				goto error;
			}
		}
	}
	spa_pod_builder_pop(builder, &values);
	pod = spa_pod_builder_pop(builder, &object);
	if (pod == NULL) {
		res = -ENOSPC;
		goto error;
	}
	if (props != NULL)
		*props = pod;
	return 1;
error:
	spa_pod_builder_reset(builder, &state);
	return res;
}

static int find_qualified_property(struct spa_fgn_graph *graph, const char *name,
		struct fgn_node **node, const struct spa_fgn_property_info **info)
{
	char node_name[256], property_name[256];
	const char *colon = strchr(name, ':');
	size_t len;

	if (colon == NULL || (len = (size_t)(colon - name)) == 0 ||
	    len >= sizeof(node_name) ||
	    copy_string(property_name, sizeof(property_name), colon + 1) < 0)
		return -EINVAL;
	memcpy(node_name, name, len);
	node_name[len] = '\0';
	if ((*node = find_node(graph, node_name)) == NULL ||
	    (*info = find_property(*node, property_name)) == NULL)
		return -ENOENT;
	return 0;
}

static struct fgn_transaction *get_transaction(struct fgn_transaction *transactions,
		uint32_t *n_transactions, struct fgn_node *node)
{
	uint32_t i;

	for (i = 0; i < *n_transactions; i++)
		if (transactions[i].node == node)
			return &transactions[i];
	transactions[*n_transactions].node = node;
	return &transactions[(*n_transactions)++];
}

static void clear_property_transactions(struct fgn_transaction *transactions,
		uint32_t n_transactions)
{
	uint32_t i;

	for (i = 0; i < n_transactions; i++) {
		struct fgn_transaction *transaction = &transactions[i];
		if (transaction->prepared != NULL &&
		    transaction->node->descriptor->discard_props != NULL)
			transaction->node->descriptor->discard_props(
					transaction->node->instance,
					transaction->prepared);
		free(transaction->properties);
	}
	free(transactions);
}

static void clear_graph_property_transaction(struct spa_fgn_graph *graph)
{
	clear_property_transactions(graph->property_transactions,
			graph->n_property_transactions);
	graph->property_transactions = NULL;
	graph->n_property_transactions = 0;
	atomic_store_explicit(&graph->property_transaction_state,
			FGN_TRANSACTION_EMPTY, memory_order_release);
}

static void reclaim_graph_property_transaction(struct spa_fgn_graph *graph)
{
	if (atomic_load_explicit(&graph->property_transaction_state,
			memory_order_acquire) == FGN_TRANSACTION_RETIRED)
		clear_graph_property_transaction(graph);
}

int spa_fgn_graph_set_props(struct spa_fgn_graph *graph,
		const struct spa_pod *props)
{
	if (graph && graph->device_copy)
		return -ENOTSUP;
	const struct spa_pod_prop *params;
	struct spa_pod_parser parser;
	struct spa_pod_frame frame;
	struct fgn_transaction *transactions;
	uint32_t n_transactions = 0, i;
	int parse_res, res = 0;

	if (graph == NULL || props == NULL ||
	    !spa_pod_is_object_type(props, SPA_TYPE_OBJECT_Props) ||
	    SPA_POD_OBJECT_ID(props) != SPA_PARAM_Props)
		return -EINVAL;
	reclaim_graph_property_transaction(graph);
	if (atomic_load_explicit(&graph->property_transaction_state,
			memory_order_acquire) != FGN_TRANSACTION_EMPTY)
		return -EBUSY;
	params = spa_pod_find_prop(props, NULL, SPA_PROP_params);
	if (params == NULL || !spa_pod_is_struct(&params->value))
		return -EINVAL;
	if ((transactions = calloc(graph->n_nodes, sizeof(*transactions))) == NULL)
		return -ENOMEM;

	spa_pod_parser_pod(&parser, &params->value);
	if (spa_pod_parser_push_struct(&parser, &frame) < 0) {
		res = -EINVAL;
		goto done;
	}
	for (;;) {
		const struct spa_fgn_property_info *info;
		struct fgn_transaction *transaction;
		struct spa_fgn_property *new_properties;
		struct spa_fgn_value value;
		struct fgn_node *node;
		struct spa_pod *value_pod;
		const char *name;
		uint32_t j;
		size_t properties_size;

		parse_res = spa_pod_parser_get_string(&parser, &name);
		if (parse_res < 0) {
			if (parser.state.offset ==
			    frame.offset + SPA_POD_SIZE(&frame.pod))
				break;
			res = -EINVAL;
			goto done;
		}
		if (spa_pod_parser_get_pod(&parser, &value_pod) < 0) {
			res = -EINVAL;
			goto done;
		}
		if ((res = find_qualified_property(graph, name, &node, &info)) < 0 ||
		    !(info->flags & SPA_FGN_PROPERTY_FLAG_RUNTIME) ||
		    (res = value_from_pod(value_pod, &value)) < 0 ||
		    (res = validate_value(info, &value)) < 0) {
			if (res == 0)
				res = -EPERM;
			goto done;
		}
		if (node->grouped) {
			res = -EBUSY;
			goto done;
		}
		transaction = get_transaction(transactions, &n_transactions, node);
		for (j = 0; j < transaction->n_properties; j++)
			if (transaction->properties[j].id == info->id) {
				res = -EEXIST;
				goto done;
			}
		if ((res = next_array_size(transaction->n_properties,
				FGN_MAX_TRANSACTION_ASSIGNMENTS,
				sizeof(*new_properties), &properties_size)) < 0)
			goto done;
		new_properties = realloc(transaction->properties, properties_size);
		if (new_properties == NULL) {
			res = -ENOMEM;
			goto done;
		}
		transaction->properties = new_properties;
		transaction->properties[transaction->n_properties++] =
				(struct spa_fgn_property) { .id = info->id, .value = value };
	}
	if (n_transactions == 0)
		goto done;
	for (i = 0; i < n_transactions; i++) {
		struct fgn_transaction *transaction = &transactions[i];
		const struct spa_fgn_descriptor *descriptor = transaction->node->descriptor;
		if (descriptor->prepare_props == NULL || descriptor->commit_props == NULL) {
			res = -ENOTSUP;
			goto done;
		}
		if ((res = descriptor->prepare_props(transaction->node->instance,
				transaction->properties, transaction->n_properties,
				&transaction->prepared)) < 0)
			goto done;
		free(transaction->properties);
		transaction->properties = NULL;
	}
	graph->property_transactions = transactions;
	graph->n_property_transactions = n_transactions;
	transactions = NULL;
	n_transactions = 0;
	atomic_store_explicit(&graph->property_transaction_state,
			FGN_TRANSACTION_PENDING, memory_order_release);
done:
	clear_property_transactions(transactions, n_transactions);
	return res;
}

static struct fgn_parameter_transaction *get_parameter_transaction(
		struct fgn_parameter_transaction *transactions,
		uint32_t *n_transactions, struct fgn_node *node)
{
	uint32_t i;

	for (i = 0; i < *n_transactions; i++)
		if (transactions[i].node == node)
			return &transactions[i];
	transactions[*n_transactions].node = node;
	return &transactions[(*n_transactions)++];
}

static void clear_parameter_transactions(
		struct fgn_parameter_transaction *transactions,
		uint32_t n_transactions)
{
	uint32_t i;

	for (i = 0; i < n_transactions; i++) {
		struct fgn_parameter_transaction *transaction = &transactions[i];
		if (transaction->prepared != NULL &&
		    transaction->node->descriptor->discard_parameter != NULL)
			transaction->node->descriptor->discard_parameter(
					transaction->node->instance,
					transaction->prepared);
		free(transaction->parameters);
	}
	free(transactions);
}

static void clear_graph_parameter_transaction(struct spa_fgn_graph *graph)
{
	clear_parameter_transactions(graph->parameter_transactions,
			graph->n_parameter_transactions);
	graph->parameter_transactions = NULL;
	graph->n_parameter_transactions = 0;
	atomic_store_explicit(&graph->parameter_transaction_state,
			FGN_TRANSACTION_EMPTY, memory_order_release);
}

static void reclaim_graph_parameter_transaction(struct spa_fgn_graph *graph)
{
	if (atomic_load_explicit(&graph->parameter_transaction_state,
			memory_order_acquire) == FGN_TRANSACTION_RETIRED)
		clear_graph_parameter_transaction(graph);
}

int spa_fgn_graph_set_parameters(struct spa_fgn_graph *graph,
		const struct spa_fgn_parameter_update *updates,
		uint32_t n_updates)
{
	if (graph && graph->device_copy)
		return -ENOTSUP;
	struct fgn_parameter_transaction *transactions = NULL;
	uint32_t n_transactions = 0, i;
	int res = 0;

	if (graph == NULL || updates == NULL || n_updates == 0)
		return -EINVAL;
	if (n_updates > SPA_FGN_MAX_PARAMETER_TRANSACTION_ASSIGNMENTS)
		return -E2BIG;
	reclaim_graph_parameter_transaction(graph);
	if (atomic_load_explicit(&graph->parameter_transaction_state,
			memory_order_acquire) != FGN_TRANSACTION_EMPTY)
		return -EBUSY;
	if ((transactions = calloc(n_updates, sizeof(*transactions))) == NULL)
		return -ENOMEM;

	for (i = 0; i < n_updates; i++) {
		const struct spa_fgn_parameter_update *source = &updates[i];
		struct fgn_parameter_transaction *transaction;
		struct spa_fgn_parameter *parameters;
		struct fgn_port *port;
		uint32_t j;
		size_t parameters_size;

		if (source->reserved != 0 || source->input_port >= graph->n_inputs ||
		    source->buffer == NULL) {
			res = -EINVAL;
			goto done;
		}
		for (j = 0; j < i; j++)
			if (updates[j].input_port == source->input_port) {
				res = -EEXIST;
				goto done;
			}
		port = graph->inputs[source->input_port];
		if (port->node->grouped) {
			res = -EBUSY;
			goto done;
		}
		if (!(port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)) {
			res = -EINVAL;
			goto done;
		}
		if ((res = validate_buffer(source->buffer, port, false)) < 0 ||
		    (res = validate_buffer_nonalias(source->buffer,
				port->payload_size)) < 0)
			goto done;

		transaction = get_parameter_transaction(transactions,
				&n_transactions, port->node);
		if ((res = next_array_size(transaction->n_parameters,
				SPA_FGN_MAX_PARAMETER_TRANSACTION_ASSIGNMENTS,
				sizeof(*parameters), &parameters_size)) < 0)
			goto done;
		parameters = realloc(transaction->parameters, parameters_size);
		if (parameters == NULL) {
			res = -ENOMEM;
			goto done;
		}
		transaction->parameters = parameters;
		transaction->parameters[transaction->n_parameters++] =
				(struct spa_fgn_parameter) {
					.port = port->info->index,
					.buffer = {
						.buffer = source->buffer,
						.format = port->format,
					},
				};
	}

	for (i = 0; i < n_transactions; i++) {
		struct fgn_parameter_transaction *transaction = &transactions[i];
		const struct spa_fgn_descriptor *descriptor = transaction->node->descriptor;

		if (descriptor->prepare_parameters == NULL ||
		    descriptor->adopt_parameters == NULL ||
		    descriptor->commit_parameter == NULL ||
		    descriptor->discard_parameter == NULL) {
			res = -ENOTSUP;
			goto done;
		}
		res = descriptor->prepare_parameters(transaction->node->instance,
				transaction->parameters, transaction->n_parameters,
				&transaction->prepared);
		if (res < 0)
			goto done;
		if (transaction->prepared == NULL) {
			res = -EFAULT;
			goto done;
		}
		free(transaction->parameters);
		transaction->parameters = NULL;
	}

	graph->parameter_transactions = transactions;
	graph->n_parameter_transactions = n_transactions;
	transactions = NULL;
	n_transactions = 0;
	atomic_store_explicit(&graph->parameter_transaction_state,
			FGN_TRANSACTION_PENDING, memory_order_release);
done:
	clear_parameter_transactions(transactions, n_transactions);
	return res;
}

int spa_fgn_graph_update_parameter(struct spa_fgn_graph *graph,
		uint32_t input_port, struct spa_buffer *buffer)
{
	if (graph && graph->device_copy)
		return -ENOTSUP;
	struct spa_fgn_buffer update;
	struct fgn_port *port;
	void *prepared = NULL;
	int res;

	if (graph == NULL || input_port >= graph->n_inputs || buffer == NULL)
		return -EINVAL;
	port = graph->inputs[input_port];
	if (port->node->grouped)
		return -EBUSY;
	if (!(port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER))
		return -EINVAL;
	if (port->node->descriptor->prepare_parameters != NULL &&
	    port->node->descriptor->adopt_parameters != NULL) {
		const struct spa_fgn_parameter_update transaction = {
			.input_port = input_port,
			.buffer = buffer,
		};
		return spa_fgn_graph_set_parameters(graph, &transaction, 1);
	}
	reclaim_graph_parameter_transaction(graph);
	if (atomic_load_explicit(&graph->parameter_transaction_state,
			memory_order_acquire) != FGN_TRANSACTION_EMPTY)
		return -EBUSY;
	if ((res = validate_buffer(buffer, port, false)) < 0)
		return res;
	if ((res = validate_buffer_nonalias(buffer, port->payload_size)) < 0)
		return res;
	update = (struct spa_fgn_buffer) {
		.buffer = buffer,
		.format = port->format,
	};
	res = port->node->descriptor->prepare_parameter(port->node->instance,
			port->info->index, &update, &prepared);
	if (res < 0) {
		if (prepared != NULL)
			port->node->descriptor->discard_parameter(
					port->node->instance, prepared);
		return res;
	}
	port->node->descriptor->commit_parameter(port->node->instance, prepared);
	return 0;
}

int spa_fgn_graph_bind_feedback(struct spa_fgn_graph *graph,
		uint32_t input, uint32_t output)
{
	struct fgn_port *in, *out;

	if (graph == NULL || input >= graph->n_inputs || output >= graph->n_outputs)
		return -EINVAL;
	if (graph->active || graph->groups_prepared)
		return -EBUSY;
	in = graph->inputs[input];
	out = graph->outputs[output];
	if (in->source != NULL || in->feedback_source != NULL || out->feedback_output ||
	    in->info->flags & SPA_FGN_PORT_FLAG_PARAMETER ||
	    out->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL)
		return -EINVAL;
	graph->has_feedback = true;
	in->feedback_source = out;
	out->feedback_output = true;
	return 0;
}

int spa_fgn_graph_bind_private_feedback(struct spa_fgn_graph *graph,
		uint32_t input, uint32_t output)
{
	int res = spa_fgn_graph_bind_feedback(graph, input, output);
	if (res == 0)
		graph->outputs[output]->private_feedback = true;
	return res;
}

static bool group_node_eligible(const struct fgn_node *node, bool progressive, bool root)
{
	if (node->conditionally_scheduled != (progressive && !root) || node->has_retained_input ||
	    node->reports_measurement || node->measurement_source != NULL)
		return false;
	for (uint32_t i = 0; i < node->n_outputs; i++)
		if (!!(node->outputs[i]->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL) !=
		    (progressive && root))
			return false;
	/* Optional ordinary inputs can change readiness independently. */
	for (uint32_t i = 0; i < node->n_inputs; i++)
		if ((node->inputs[i]->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) &&
		    !(node->inputs[i]->info->flags & SPA_FGN_PORT_FLAG_PARAMETER))
			return false;
	return true;
}

/* There must be a single readiness decision for the whole suffix. A
 * second external input or conditional boundary could skip a member after
 * its state had already been committed by an earlier callback. */
static bool progressive_group_eligible(const struct spa_fgn_graph *graph)
{
	if (graph->n_nodes < 2)
		return false;
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		const struct fgn_node *node = graph->order[i];
		bool connected = false;
		if (!node->n_outputs || node->library != graph->order[0]->library ||
		    !group_node_eligible(node, true, i == 0))
			return false;
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			const struct fgn_port *input = node->inputs[j];
			if (input->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
				continue;
			if (input->feedback_source) {
				if (!i || input->feedback_source->node == graph->order[0])
					return false;
				continue;
			}
			if (i && !input->source)
				return false;
			connected = true;
		}
		if (!connected)
			return false;
	}
	return true;
}

static bool admits_fact(const struct spa_meta_requirement *metas, uint32_t count,
		uint32_t type, uint32_t size)
{
	for (uint32_t i = 0; i < count; i++)
		if (metas[i].type == type && metas[i].size == size)
			return true;
	return false;
}

static int prepare_publication(struct spa_fgn_graph *graph,
		const struct spa_fgn_group_node *nodes, bool can_reject,
		spa_fgn_prepare_group_func prepare)
{
	struct fgn_publication pub = { .can_reject = can_reject };
	uint32_t n = 0;
	int res;

	if (graph->n_outputs == 0)
		return -ENOTSUP;
	for (uint32_t i = 0; i < graph->n_inputs; i++) {
		struct fgn_port *port = graph->inputs[i];
		if ((port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER) || port->feedback_source)
			continue;
		if (pub.input)
			return -ENOTSUP;
		pub.input = port;
	}
	if (!pub.input)
		return -ENOTSUP;
	/* Facts must survive every private edge. Unexpected layouts still go
	 * through the member callbacks, which implement optional record rules. */
	for (uint32_t j = 0; j < pub.input->info->n_metas; j++)
		pub.common[pub.n_common++] = pub.input->info->metas[j];
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		const struct fgn_node *node = graph->order[i];
		for (uint32_t j = 0; j < node->descriptor->n_ports; j++) {
			const struct fgn_port *port = &node->ports[j];
			const struct spa_fgn_port_info *info = port->info;
			if (info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
				continue;
			/* Optional opaque and transport records can differ in size
			 * on consecutive edges. Only native facts have fixed layouts. */
			for (uint32_t k = 0; k < info->n_metas; k++) {
				const struct spa_meta_requirement *m = &info->metas[k];
				if ((m->flags & SPA_META_REQUIREMENT_REQUIRED) ||
				    spa_meta_record_size(m->type) == 0)
					return -ENOTSUP;
			}
			if (info->direction != SPA_DIRECTION_OUTPUT)
				continue;
			if (info->propagation != SPA_META_PROPAGATION_PRESERVE)
				return -ENOTSUP;
			for (uint32_t k = pub.n_common; k > 0; k--) {
				const struct spa_meta_requirement *m = &pub.common[k-1];
				if (!admits_fact(info->metas, info->n_metas, m->type, m->size))
					pub.common[k-1] = pub.common[--pub.n_common];
			}
		}
	}
	pub.ports = calloc(graph->n_outputs, sizeof(*pub.ports));
	pub.payloads = calloc(graph->n_outputs, sizeof(*pub.payloads));
	if (!pub.ports || !pub.payloads) {
		res = -ENOMEM;
		goto error;
	}
	for (uint32_t i = 0; i < graph->n_nodes; i++)
		for (uint32_t j = 0; j < nodes[i].n_outputs; j++)
			if (nodes[i].outputs[j]) {
				struct fgn_port *port = graph->order[i]->outputs[j];
				if (n >= graph->n_outputs || port->external == SPA_ID_INVALID) {
					res = -EINVAL;
					goto error;
				}
				pub.ports[n++] = port;
			}
	if (n != graph->n_outputs) {
		res = -EINVAL;
		goto error;
	}
	res = prepare(nodes, graph->n_nodes, &pub.execution);
	if (res != 0)
		goto error;
	if (!pub.execution.process || !pub.execution.destroy) {
		if (pub.execution.destroy)
			pub.execution.destroy(pub.execution.data);
		res = -EPROTO;
		goto error;
	}
	graph->publication = pub;
	return 0;
error:
	free(pub.ports);
	free(pub.payloads);
	return res;
}

static int prepare_execution_group(struct spa_fgn_graph *graph,
		uint32_t first, uint32_t count, bool progressive)
{
	struct spa_fgn_group_node *nodes = NULL;
	spa_fgn_prepare_group_func prepare;
	void *symbol;
	bool feedback = false, can_reject = false;
	int res = 0;

	for (uint32_t i = first; i < first + count; i++) {
		const struct fgn_node *node = graph->order[i];
		can_reject |= (node->process_flags & SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION) != 0;
		for (uint32_t j = 0; j < node->n_inputs; j++)
			feedback |= node->inputs[j]->feedback_source != NULL;
		for (uint32_t j = 0; j < node->n_outputs; j++)
			feedback |= node->outputs[j]->feedback_output;
	}
	/* Only a complete, explicitly opted-in group can withdraw its own
	 * candidate before any private or host feedback delay advances. */
	if (can_reject && count != graph->n_nodes)
		return 0;
	if (feedback && !can_reject && !progressive)
		for (uint32_t i = 0; i < graph->n_nodes; i++) {
			const struct fgn_node *node = graph->nodes[i];
			if (node->process_flags || node->conditionally_scheduled || node->has_retained_input)
				return 0;
			for (uint32_t j = 0; j < node->n_outputs; j++)
				if (node->outputs[j]->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL)
					return 0;
		}
	symbol = dlsym(graph->order[first]->library, progressive ?
			SPA_FGN_PREPARE_PROGRESSIVE_GROUP_NAME : SPA_FGN_PREPARE_GROUP_NAME);
	memcpy(&prepare, &symbol, sizeof(prepare));
	if (!prepare)
		return 0;
	if ((nodes = calloc(count, sizeof(*nodes))) == NULL)
		return -ENOMEM;
	for (uint32_t i = 0; i < count; i++) {
		struct fgn_node *node = graph->order[first + i];
		struct spa_fgn_group_input *inputs = NULL;
		uint32_t *outputs = NULL;
		nodes[i] = (struct spa_fgn_group_node) {
			.descriptor = node->descriptor, .instance = node->instance,
			.n_inputs = node->n_inputs, .n_outputs = node->n_outputs,
		};
		if (node->n_inputs && (inputs = calloc(node->n_inputs, sizeof(*inputs))) == NULL) {
			res = -ENOMEM;
			goto done;
		}
		nodes[i].inputs = inputs;
		if (node->n_outputs && (outputs = calloc(node->n_outputs, sizeof(*outputs))) == NULL) {
			res = -ENOMEM;
			goto done;
		}
		nodes[i].outputs = outputs;
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			const struct fgn_port *port = node->inputs[j];
			const struct fgn_port *source = port->feedback_source ?: port->source;
			inputs[j].node = inputs[j].port = UINT32_MAX;
			if (port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
				inputs[j].flags |= SPA_FGN_GROUP_INPUT_PARAMETER;
			if (port->feedback_source)
				inputs[j].flags |= SPA_FGN_GROUP_INPUT_FEEDBACK;
			if (source != NULL && source->node->order_index >= first &&
			    source->node->order_index < first + count) {
				inputs[j].node = source->node->order_index - first;
				for (uint32_t k = 0; k < source->node->n_outputs; k++)
					if (source->node->outputs[k] == source)
						inputs[j].port = k;
			}
		}
		for (uint32_t j = 0; j < node->n_outputs; j++) {
			const struct fgn_port *port = node->outputs[j];
			if (port->feedback_output) {
				outputs[j] |= SPA_FGN_GROUP_OUTPUT_FEEDBACK;
				if (progressive && !port->private_feedback)
					outputs[j] |= SPA_FGN_GROUP_OUTPUT_VISIBLE;
			} else if (port->external != SPA_ID_INVALID)
				outputs[j] |= SPA_FGN_GROUP_OUTPUT_VISIBLE;
			for (uint32_t k = 0; k < graph->n_links; k++) {
				const struct fgn_link *link = &graph->links[k];
				uint32_t order = link->input->node->order_index;
				if (link->output == port && (order < first || order >= first + count))
					outputs[j] |= SPA_FGN_GROUP_OUTPUT_VISIBLE;
			}
		}
	}
	res = !progressive && count == graph->n_nodes ?
			prepare_publication(graph, nodes, can_reject, prepare) : -ENOTSUP;
	if (res == -ENOTSUP)
		res = prepare(nodes, count, NULL);
	if (res == 0) {
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
		if (progressive && getenv("PW_FGN_GROUP_TRACE"))
			fprintf(stderr, "FGN progressive group nodes=%u\n", count);
#endif
		for (uint32_t i = 0; i < count; i++)
			graph->order[first + i]->grouped = true;
	} else if (res == -ENOTSUP)
		res = 0;
	else if (res > 0)
		res = -EPROTO;
done:
	for (uint32_t i = 0; i < count; i++) {
		free((void *)nodes[i].inputs);
		free((void *)nodes[i].outputs);
	}
	free(nodes);
	return res;
}

static int prepare_execution_groups(struct spa_fgn_graph *graph)
{
	if (!graph->execution_groups || graph->groups_prepared)
		return 0;
	/* Independent arrivals permit per-cycle subsets of nodes. */
	if (!graph->independent_inputs && progressive_group_eligible(graph)) {
		int res = prepare_execution_group(graph, 0, graph->n_nodes, true);
		if (res < 0)
			return res;
	} else if (!graph->independent_inputs) {
		for (uint32_t first = 0; first < graph->n_nodes;) {
			uint32_t end = first + 1;
			int res;
			if (graph->order[first]->grouped || !group_node_eligible(graph->order[first], false, true)) {
				first++;
				continue;
			}
			while (end < graph->n_nodes && !graph->order[end]->grouped &&
			       group_node_eligible(graph->order[end], false, false) &&
			       graph->order[end]->library == graph->order[first]->library) {
				bool connected = false, extra_input = false;
				for (uint32_t j = 0; j < graph->order[end]->n_inputs; j++) {
					const struct fgn_port *input = graph->order[end]->inputs[j];
					const struct fgn_port *source = input->source;
					if (source && source->node->order_index >= first &&
					    source->node->order_index < end)
						connected = true;
					else if (!input->feedback_source &&
					         !(input->info->flags & SPA_FGN_PORT_FLAG_PARAMETER))
						extra_input = true;
				}
				if (!connected || extra_input)
					break;
				end++;
			}
			if (end - first > 1 &&
			    (res = prepare_execution_group(graph, first, end - first, false)) < 0)
				return res;
			first = end;
		}
	}
	graph->groups_prepared = true;
	return 0;
}

int spa_fgn_graph_activate(struct spa_fgn_graph *graph)
{
	if (graph && graph->device_copy && !graph->device_prepared)
		return -ENOTSUP;
	uint32_t i;
	int res;

	if (graph == NULL)
		return -EINVAL;
	if (graph->active)
		return 0;
	if (graph->execution_groups && !graph->groups_prepared) {
		if (spa_fgn_graph_apply_pending_properties(graph))
			graph->startup_state_changed = true;
		if (publish_graph_parameter_transaction(graph))
			graph->startup_state_changed = true;
		if ((res = prepare_execution_groups(graph)) < 0)
			return res;
	}
	if ((res = spa_fgn_worker_group_activate(graph->workers)) < 0)
		return res;
	graph->process_thread_prepared = false;
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];
		node->process_thread_prepared =
			!spa_fgn_descriptor_has_prepare_process_thread(node->descriptor) ||
			node->descriptor->prepare_process_thread == NULL;
		if (node->descriptor->activate != NULL &&
		    (res = node->descriptor->activate(node->instance)) < 0) {
			while (i > 0) {
				node = graph->order[--i];
				if (node->descriptor->deactivate != NULL)
					node->descriptor->deactivate(node->instance);
			}
			spa_fgn_worker_group_deactivate(graph->workers);
			return res;
		}
	}
	graph->process_thread_prepared = true;
	for (i = 0; i < graph->n_nodes; i++)
		if (!graph->nodes[i]->process_thread_prepared) {
			graph->process_thread_prepared = false;
			break;
		}
	graph->active = true;
	return 0;
}

int spa_fgn_graph_prepare_process_thread(struct spa_fgn_graph *graph)
{
	uint32_t i;

	if (graph == NULL || !graph->active)
		return -EINVAL;
	if (graph->process_thread_prepared)
		return 0;
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];
		int res;

		if (node->process_thread_prepared)
			continue;
		if (!spa_fgn_descriptor_has_prepare_process_thread(node->descriptor) ||
		    node->descriptor->prepare_process_thread == NULL)
			return -EFAULT;
		if ((res = node->descriptor->prepare_process_thread(
				node->instance)) < 0)
			return res;
		node->process_thread_prepared = true;
	}
	graph->process_thread_prepared = true;
	return 0;
}

int spa_fgn_graph_deactivate(struct spa_fgn_graph *graph)
{
	int res = 0;
	uint32_t i;

	if (graph == NULL)
		return -EINVAL;
	if (!graph->active)
		return 0;
	for (i = graph->n_nodes; i > 0; i--) {
		struct fgn_node *node = graph->order[i - 1];
		if (node->device.abandon)
			node->device.abandon(node->device.state);
		if (node->descriptor->deactivate != NULL) {
			int r = node->descriptor->deactivate(node->instance);
			if (res == 0 && r < 0)
				res = r;
		}
	}
	graph->active = false;
	graph->process_thread_prepared = false;
	for (i = 0; i < graph->n_nodes; i++)
		graph->nodes[i]->process_thread_prepared = false;
	{
		int r = spa_fgn_worker_group_deactivate(graph->workers);
		if (res == 0 && r < 0)
			res = r;
	}
	return res;
}

int spa_fgn_graph_enable_async(struct spa_fgn_graph *graph, int fd)
{
	spa_fgn_group_enable_async_func enable;
	struct spa_fgn_group_async ops = { 0 };
	struct fgn_publication *pub;
	int res;

	if (!graph || !graph->active || fd < 0)
		return -EINVAL;
	pub = &graph->publication;
	if (!pub->execution.process || graph->independent_inputs)
		return -ENOTSUP;
	if (pub->async.submit)
		return 0;
	enable = (spa_fgn_group_enable_async_func)dlsym(graph->order[0]->library,
			SPA_FGN_GROUP_ENABLE_ASYNC_NAME);
	if (!enable)
		return -ENOTSUP;
	res = enable(pub->execution.data, fd, &ops);
	if (res != 0)
		return res < 0 ? res : -EPROTO;
	if (!ops.submit || !ops.complete || !ops.reset)
		return -EPROTO;
	pub->async = ops;
	return 0;
}

int spa_fgn_graph_reset(struct spa_fgn_graph *graph)
{
	uint32_t i;

	if (graph == NULL)
		return -EINVAL;
	if (graph->publication.async.reset) {
		struct fgn_publication *pub = &graph->publication;
		int res = pub->pending ? -EBUSY : pub->async.reset(pub->execution.data);
		if (res != 0)
			return res < 0 ? res : -EPROTO;
	}
	if (graph->composition_identity.generation == UINT64_MAX)
		return -EOVERFLOW;
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];
		int res;
		if (node->device.reset && (res = node->device.reset(node->device.state)) < 0)
			return res;
		if (node->descriptor->reset != NULL &&
		    (res = node->descriptor->reset(node->instance)) < 0)
			return res;
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			struct fgn_port *input = node->inputs[j];
			if (!input->retained)
				continue;
			memset(input->storage.memory, 0, input->payload_size);
			for (uint32_t k = 0; k < input->storage.buffer.n_metas; k++)
				spa_meta_record_init(&input->storage.metas[k]);
		}
	}
	if (graph->composition_identity.flags != 0) {
		graph->composition_identity.generation++;
		graph->composition_identity.sequence = 0;
	}
	return 0;
}

static int validate_cycle_buffer(struct spa_buffer *buffer,
		const struct fgn_port *port, bool output, bool *reject_sample)
{
	struct spa_data *data;
	uintptr_t payload;

	if (buffer == NULL || port == NULL)
		return -ENOBUFS;
	if (buffer->n_datas != 1 || buffer->datas == NULL ||
	    (uintptr_t)buffer->datas % _Alignof(struct spa_data) != 0 ||
	    buffer->n_metas > SPA_FGN_MAX_METAS ||
	    (buffer->n_metas != 0 &&
	     (buffer->metas == NULL ||
	      (uintptr_t)buffer->metas % _Alignof(struct spa_meta) != 0)))
		return -EINVAL;
	data = &buffer->datas[0];
	if (data->data == NULL || data->chunk == NULL ||
	    (uintptr_t)data->chunk % _Alignof(struct spa_chunk) != 0)
		return -EINVAL;
	if (data->chunk->offset >= data->maxsize ||
	    data->maxsize - data->chunk->offset < port->payload_size)
		return -ENOSPC;
	if ((uintptr_t)data->data > UINTPTR_MAX - data->chunk->offset)
		return -EOVERFLOW;
	payload = (uintptr_t)data->data + data->chunk->offset;
	if (payload % port->element_size != 0)
		return -EINVAL;
	if (!output && data->chunk->size > data->maxsize - data->chunk->offset)
		return -EMSGSIZE;
	for (uint32_t i = 0; i < buffer->n_metas; i++)
		for (uint32_t j = 0; j < i; j++)
			if (buffer->metas[i].type == buffer->metas[j].type) return -EEXIST;
	if (!spa_meta_records_layout_validate(buffer->metas, buffer->n_metas) ||
	    spa_buffer_find_meta(buffer, SPA_META_Header) == NULL) return -EINVAL;

	if (reject_sample != NULL) {
		const struct spa_meta_header *header =
			spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(*header));
		if (header == NULL)
			return -EINVAL;
		if ((header->flags & (SPA_META_HEADER_FLAG_GAP | SPA_META_HEADER_FLAG_CORRUPTED)) ||
		    (data->chunk->flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED))) {
			/* No payload will be read. Still validate ownership for the
			 * entire set before clearing outputs and rejecting the sample. */
			*reject_sample = true;
			return 0;
		}
	}
	if (!output && data->chunk->size < port->payload_size)
		return -EMSGSIZE;
	return 0;
}

static int validate_buffer(struct spa_buffer *buffer,
		const struct fgn_port *port, bool output)
{
	return validate_cycle_buffer(buffer, port, output, NULL);
}

struct memory_region {
	uintptr_t start;
	uintptr_t end;
};

#define MAX_BUFFER_REGIONS (5u + SPA_FGN_MAX_METAS)

static int memory_region_init(struct memory_region *region,
		const void *pointer, size_t size)
{
	uintptr_t start = (uintptr_t)pointer;

	if (size == 0) {
		region->start = region->end = 0;
		return 0;
	}
	if (pointer == NULL || start > UINTPTR_MAX - size)
		return -EOVERFLOW;
	region->start = start;
	region->end = start + size;
	return 0;
}

static bool memory_regions_overlap(const struct memory_region *first,
		const struct memory_region *second)
{
	return first->start != first->end && second->start != second->end &&
		first->start < second->end && second->start < first->end;
}

static int collect_buffer_regions(struct spa_buffer *buffer, size_t payload_size,
		struct memory_region regions[MAX_BUFFER_REGIONS], uint32_t *n_regions)
{
	struct spa_data *data = &buffer->datas[0];
	uint32_t count = 0, i;
	int res;

#define ADD_REGION(pointer, size) \
	do { \
		if ((res = memory_region_init(&regions[count], (pointer), (size))) < 0) \
			return res; \
		count++; \
	} while (0)

	ADD_REGION(buffer, sizeof(*buffer));
	ADD_REGION(buffer->datas, sizeof(*buffer->datas));
	ADD_REGION(data->chunk, sizeof(*data->chunk));
	ADD_REGION(buffer->metas, buffer->n_metas * sizeof(*buffer->metas));
	ADD_REGION((void *)((uintptr_t)data->data + data->chunk->offset),
			payload_size);
	for (i = 0; i < buffer->n_metas; i++)
		ADD_REGION(buffer->metas[i].data, buffer->metas[i].size);
	*n_regions = count;
	return 0;
#undef ADD_REGION
}

static bool regions_nonalias(const struct memory_region *regions, uint32_t count)
{
	uint32_t i, j;

	for (i = 0; i < count; i++)
		for (j = 0; j < i; j++)
			if (memory_regions_overlap(&regions[i], &regions[j]))
				return false;
	return true;
}

static int validate_buffer_nonalias(struct spa_buffer *buffer,
		size_t payload_size)
{
	struct memory_region regions[MAX_BUFFER_REGIONS];
	uint32_t count;
	int res;

	if ((res = collect_buffer_regions(buffer, payload_size,
			regions, &count)) < 0)
		return res;
	return regions_nonalias(regions, count) ? 0 : -EINVAL;
}

static int validate_regions_disjoint_buffer(const struct memory_region *regions,
		uint32_t count, struct spa_buffer *buffer, size_t payload_size)
{
	struct memory_region other[MAX_BUFFER_REGIONS];
	uint32_t n_other, i, j;
	int res;

	if ((res = collect_buffer_regions(buffer, payload_size, other, &n_other)) < 0)
		return res;
	for (i = 0; i < count; i++)
		for (j = 0; j < n_other; j++)
			if (memory_regions_overlap(&regions[i], &other[j]))
				return -EINVAL;
	return 0;
}

static int validate_regions_disjoint_array(const struct memory_region *regions,
		uint32_t count, const void *pointer, size_t size)
{
	struct memory_region other;
	uint32_t i;
	int res;

	if ((res = memory_region_init(&other, pointer, size)) < 0)
		return res;
	for (i = 0; i < count; i++)
		if (memory_regions_overlap(&regions[i], &other))
			return -EINVAL;
	return 0;
}

static int validate_output_ownership(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs)
{
	uint32_t i, j;
	int res;

	for (i = 0; i < n_outputs; i++) {
		struct memory_region regions[MAX_BUFFER_REGIONS];
		uint32_t count;

		/* All comparisons here precede plugin calls. Reuse the regions
		 * of this output while its layout is still unchanged. */
		if ((res = collect_buffer_regions(outputs[i], graph->outputs[i]->payload_size,
				regions, &count)) < 0)
			return res;
		if (!regions_nonalias(regions, count))
			return -EINVAL;
		if ((res = validate_regions_disjoint_array(regions, count, inputs,
				n_inputs * sizeof(*inputs))) < 0 ||
		    (res = validate_regions_disjoint_array(regions, count, outputs,
				n_outputs * sizeof(*outputs))) < 0)
			return res;
		if (graph->publication.payloads &&
		    (res = validate_regions_disjoint_array(regions, count, graph->publication.payloads,
				n_outputs * sizeof(*graph->publication.payloads))) < 0)
			return res;
		if ((res = validate_regions_disjoint_array(regions, count,
				graph->process_buffers, graph->process_buffers_size)) < 0)
			return res;
		for (j = 0; j < n_inputs; j++) {
			if (inputs[j] == NULL)
				continue;
			/* Every non-NULL input passed self-alias validation before this
			 * graph-wide output ownership check. */
			if ((res = validate_regions_disjoint_buffer(regions, count, inputs[j],
					graph->inputs[j]->payload_size)) < 0)
				return res;
		}
		for (j = 0; j < i; j++)
			if ((res = validate_regions_disjoint_buffer(regions, count, outputs[j],
					graph->outputs[j]->payload_size)) < 0)
				return res;
	}
	return 0;
}

bool spa_fgn_graph_apply_pending_properties(struct spa_fgn_graph *graph)
{
	uint32_t expected = FGN_TRANSACTION_PENDING;
	uint32_t i;

	if (!atomic_compare_exchange_strong_explicit(
			&graph->property_transaction_state, &expected,
			FGN_TRANSACTION_PROCESSING,
			memory_order_acquire, memory_order_relaxed))
		return false;
	for (i = 0; i < graph->n_property_transactions; i++) {
		struct fgn_transaction *transaction =
				&graph->property_transactions[i];
		transaction->node->descriptor->commit_props(
				transaction->node->instance,
				transaction->prepared);
		transaction->prepared = NULL;
	}
	for (i = 0; i < graph->n_property_transactions; i++) {
		struct fgn_node *node = graph->property_transactions[i].node;
		if (spa_fgn_descriptor_has_adopt_props(node->descriptor) &&
		    node->descriptor->adopt_props != NULL)
			node->descriptor->adopt_props(node->instance);
	}
	atomic_store_explicit(&graph->property_transaction_state,
			FGN_TRANSACTION_RETIRED, memory_order_release);
	return true;
}

static bool publish_graph_parameter_transaction(struct spa_fgn_graph *graph)
{
	uint32_t expected = FGN_TRANSACTION_PENDING;
	uint32_t i;

	if (!atomic_compare_exchange_strong_explicit(
			&graph->parameter_transaction_state, &expected,
			FGN_TRANSACTION_PROCESSING,
			memory_order_acquire, memory_order_relaxed))
		return false;
	for (i = 0; i < graph->n_parameter_transactions; i++) {
		struct fgn_parameter_transaction *transaction =
				&graph->parameter_transactions[i];
		transaction->node->descriptor->commit_parameter(
				transaction->node->instance,
				transaction->prepared);
		transaction->prepared = NULL;
	}
	for (i = 0; i < graph->n_parameter_transactions; i++) {
		struct fgn_parameter_transaction *transaction =
				&graph->parameter_transactions[i];
		transaction->node->descriptor->adopt_parameters(
				transaction->node->instance);
	}
	atomic_store_explicit(&graph->parameter_transaction_state,
			FGN_TRANSACTION_RETIRED, memory_order_release);
	return true;
}

static int validate_completed_output(struct spa_buffer *buffer,
		size_t payload_size, uint64_t expected_offset,
		bool conditional)
{
	struct spa_data *data = &buffer->datas[0];

	if (conditional && data->chunk->size == 0)
		return data->chunk->offset == expected_offset ? 0 : -EMSGSIZE;
	if (data->chunk->offset != expected_offset ||
	    data->chunk->size != payload_size ||
	    data->chunk->offset >= data->maxsize ||
	    data->maxsize - data->chunk->offset < payload_size)
		return -EMSGSIZE;
	if (!spa_meta_records_validate(buffer->metas, buffer->n_metas, NULL, 0)) return -EINVAL;
	return 0;
}

static void save_output_layouts(struct fgn_node *node)
{
	for (uint32_t i = 0; i < node->n_outputs; i++) {
		struct fgn_output_layout *layout = &node->output_layouts[i];
		const struct spa_buffer *buffer = node->outputs[i]->cycle_buffer;

		memcpy(&layout->buffer, buffer, sizeof(*buffer));
		memcpy(&layout->plane, buffer->datas, sizeof(layout->plane));
		memcpy(layout->metas, buffer->metas, buffer->n_metas * sizeof(struct spa_meta));
	}
}

static int validate_rejected_outputs(const struct fgn_node *node)
{
	uint32_t i;

	for (i = 0; i < node->n_outputs; i++) {
		const struct fgn_port *port = node->outputs[i];
		const struct spa_fgn_buffer *output = &node->process_outputs[i];
		const struct spa_buffer *buffer = port->cycle_buffer;
		const struct fgn_output_layout *layout = &node->output_layouts[i];

		if (output->buffer != buffer || output->format != port->format ||
		    memcmp(buffer, &layout->buffer, sizeof(*buffer)) != 0 ||
		    memcmp(buffer->datas, &layout->plane, sizeof(layout->plane)) != 0 ||
		    memcmp(buffer->metas, layout->metas, buffer->n_metas * sizeof(struct spa_meta)) != 0)
			return -EINVAL;
		if (port->cycle_chunk->size != 0 ||
		    port->cycle_chunk->offset != port->cycle_offset)
			return -EMSGSIZE;
		if (!spa_meta_records_validate(buffer->metas, buffer->n_metas, NULL, 0))
			return -EINVAL;
	}
	return 0;
}

static bool has_rejected_input(const struct fgn_node *node)
{
	for (uint32_t i = 0; i < node->n_inputs; i++) {
		const struct fgn_port *input = node->inputs[i];
		if (input->source != NULL && !input->retained &&
		    !(input->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) &&
		    input->source->node->cycle_rejected)
			return true;
	}
	return false;
}

static int notify_sample_rejection(struct fgn_node *node)
{
	uint64_t before, after;

	node->cycle_rejected = true;
	if (node->device.abandon)
		node->device.abandon(node->device.state);
	if (!spa_fgn_descriptor_has_sample_rejected(node->descriptor) ||
	    node->descriptor->sample_rejected == NULL)
		return 0;
	before = node->descriptor->get_prop_revision != NULL
		? node->descriptor->get_prop_revision(node->instance) : 0;
	node->descriptor->sample_rejected(node->instance);
	if (node->descriptor->get_prop_revision == NULL)
		return 0;
	after = node->descriptor->get_prop_revision(node->instance);
	return before != after || (after & 1u) != 0
		? SPA_FGN_PROCESS_RESULT_PROPS_CHANGED : 0;
}

static void commit_retained_links(struct spa_fgn_graph *graph)
{
	for (uint32_t i = 0; i < graph->n_links; i++) {
		struct fgn_port *input = graph->links[i].input;
		const struct spa_buffer *source;
		const struct spa_data *data;

		if (!input->retained)
			continue;
		source = graph->links[i].output->cycle_buffer;
		data = &source->datas[0];
		if (data->chunk->size == 0)
			continue;
		memcpy(input->storage.memory, SPA_PTROFF(data->data, data->chunk->offset, void),
				input->payload_size);
	}
}

static const struct spa_meta_reference_timestamp *find_camera_reference(
		struct spa_buffer *const inputs[], uint32_t n_inputs, struct spa_buffer *output)
{
	const struct spa_meta_acquisition_identity *identity =
		spa_buffer_find_meta_data(output, SPA_META_AcquisitionIdentity, sizeof(*identity));

	if (identity == NULL || identity->flags != SPA_META_RECORD_VALID)
		return NULL;
	for (uint32_t i = 0; i < n_inputs; i++) {
		const struct spa_meta_acquisition_identity *original;

		if (inputs[i] == NULL)
			continue;
		original = spa_buffer_find_meta_data(inputs[i], SPA_META_AcquisitionIdentity,
				sizeof(*original));
		if (spa_acquisition_identity_equal(identity, original)) {
			const struct spa_meta_reference_timestamp *source =
				spa_buffer_find_meta_data(inputs[i], SPA_META_ReferenceTimestamp,
						sizeof(*source));
			if (source != NULL && source->clock != 0)
				return source;
		}
	}
	return NULL;
}

static void separate_camera_reference(struct fgn_port *port, struct spa_buffer *buffer)
{
	if (port->external_metas == NULL ||
	    spa_buffer_find_meta(buffer, SPA_META_ReferenceTimestamp) == NULL)
		return;
	port->input_view = *buffer;
	port->input_view.n_metas = 0;
	port->input_view.metas = port->storage.metas;
	for (uint32_t i = 0; i < buffer->n_metas; i++)
		if (buffer->metas[i].type != SPA_META_ReferenceTimestamp)
			port->input_view.metas[port->input_view.n_metas++] = buffer->metas[i];
	port->cycle_buffer = &port->input_view;
}

static int stamp_independent_outputs(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		const struct spa_meta_reference_timestamp *reference)
{
	struct spa_meta_acquisition_identity *identity = &graph->composition_identity;
	bool published = false;

	for (uint32_t i = 0; i < graph->n_outputs; i++) {
		struct fgn_port *port = graph->outputs[i];
		struct spa_buffer *buffer = port->cycle_buffer;

		if (port->cycle_chunk->size == 0)
			continue;
		if (!port->node->publishes_composition) {
			struct spa_meta_reference_timestamp *time = spa_buffer_find_meta_data(
					buffer, SPA_META_ReferenceTimestamp, sizeof(*time));

			if (port->camera_reference && time != NULL && time->clock == 0) {
				const struct spa_meta_reference_timestamp *source =
					find_camera_reference(inputs, n_inputs, buffer);
				if (source != NULL)
					*time = *source;
			}
			continue;
		}
		if (!published) {
			if (identity->sequence == UINT64_MAX)
				return -EOVERFLOW;
			identity->sequence++;
			published = true;
		}
		for (uint32_t m = 0; m < buffer->n_metas; m++) {
			struct spa_meta *meta = &buffer->metas[m];

			if (meta->type == SPA_META_Header) {
				*(struct spa_meta_header *)meta->data = (struct spa_meta_header) {
					.flags = SPA_META_HEADER_FLAG_MARKER,
					.pts = SPA_TIME_INVALID, .seq = identity->sequence,
				};
			} else if (meta->type == SPA_META_AcquisitionIdentity) {
				*(struct spa_meta_acquisition_identity *)meta->data = *identity;
			} else if (meta->type == SPA_META_ReferenceTimestamp) {
				*(struct spa_meta_reference_timestamp *)meta->data = *reference;
			} else if (!spa_meta_type_is_transport_owned(meta->type)) {
				spa_meta_record_init(meta);
			}
		}
	}
	return 0;
}

static int process_publication(struct spa_fgn_graph *graph)
{
	struct fgn_publication *pub = &graph->publication;
	struct spa_buffer *input = pub->input->cycle_buffer;
	const struct spa_data *data = input->datas;
	int res;

	/* The member ABI can check all supplied bytes, including unused
	 * capacity. Use it when the checked payload is only a subrange. */
	for (uint32_t i = 0; i < graph->n_inputs; i++) {
		const struct fgn_port *port = graph->inputs[i];
		if (port->cycle_buffer &&
		    port->cycle_buffer->datas[0].chunk->size != port->payload_size)
			return SPA_FGN_GROUP_RETRY;
	}
	for (uint32_t i = 0; i < input->n_metas; i++) {
		const struct spa_meta *m = &input->metas[i];
		if (m->type != SPA_META_Header && !spa_meta_type_is_transport_owned(m->type) &&
		    !admits_fact(pub->common, pub->n_common, m->type, m->size))
			return SPA_FGN_GROUP_RETRY;
	}
	/* Finish all fallible metadata work before advancing device state. */
	for (uint32_t i = 0; i < graph->n_outputs; i++) {
		const struct fgn_port *port = pub->ports[i];
		struct spa_buffer *out = port->cycle_buffer;
		if (out->datas[0].maxsize - port->cycle_offset != port->payload_size)
			return SPA_FGN_GROUP_RETRY;
		for (uint32_t j = 0; j < out->n_metas; j++)
			if (!spa_meta_type_is_transport_owned(out->metas[j].type) &&
			    spa_meta_record_size(out->metas[j].type) == 0)
				return SPA_FGN_GROUP_RETRY;
		if (!spa_meta_records_copy(out->metas, out->n_metas, input->metas, input->n_metas) ||
		    !spa_meta_records_validate(out->metas, out->n_metas,
			    port->info->metas, port->info->n_metas))
			return SPA_FGN_GROUP_RETRY;
		pub->payloads[i] = (struct spa_fgn_group_output) {
			.data = SPA_PTROFF(out->datas[0].data, port->cycle_offset, void),
			.size = port->payload_size,
		};
	}
	if (pub->async.submit) {
		res = pub->async.submit(pub->execution.data,
				SPA_PTROFF(data->data, data->chunk->offset, void),
				pub->input->payload_size);
		if (res != 0)
			return res < 0 ? res : -EPROTO;
		pub->pending = true;
		return SPA_FGN_PROCESS_RESULT_PENDING;
	}
	res = pub->execution.process(pub->execution.data,
			SPA_PTROFF(data->data, data->chunk->offset, void),
			pub->input->payload_size, pub->payloads, graph->n_outputs);
	if (res != 0)
		return res > 0 && res != SPA_FGN_GROUP_RETRY ? -EPROTO : res;
	/* Only payload ranges were lent. Descriptors and chunks stay host-owned. */
	for (uint32_t i = 0; i < graph->n_outputs; i++)
		pub->ports[i]->cycle_chunk->size = pub->ports[i]->payload_size;
	return 0;
}

int spa_fgn_graph_complete(struct spa_fgn_graph *graph, bool accept)
{
	struct fgn_publication *pub;
	int res;

	if (!graph || !graph->publication.pending)
		return -EINVAL;
	pub = &graph->publication;
	res = pub->async.complete(pub->execution.data, accept ? pub->payloads : NULL,
			accept ? graph->n_outputs : 0, accept);
	pub->pending = false;
	if (res == SPA_FGN_SAMPLE_REJECTED && (!accept || pub->can_reject)) {
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
		pub->rejected++;
#endif
		return SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED;
	}
	if (res != 0 || !accept)
		return res < 0 ? res : -EPROTO;
	for (uint32_t i = 0; i < graph->n_outputs; i++)
		pub->ports[i]->cycle_chunk->size = pub->ports[i]->payload_size;
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
	pub->published++;
#endif
	return 0;
}

int spa_fgn_graph_prepare_device(struct spa_fgn_graph *graph, void *data,
		int (*scratch)(void *, uint64_t, uint64_t *), spa_fgn_device_copy_t copy)
{
	if (!graph || !copy || !scratch || graph->active || graph->device_copy ||
	    graph->has_feedback || graph->execution_groups)
		return -ENOTSUP;
	/* Preparation failure is terminal. Never run a host processor over
	 * partially prepared device storage. */
	if (spa_fgn_graph_apply_pending_properties(graph))
		graph->startup_state_changed = true;
	if (publish_graph_parameter_transaction(graph))
		graph->startup_state_changed = true;
	graph->device_copy = copy;
	for (uint32_t i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->nodes[i];
		if (!node->n_inputs || !node->n_outputs ||
		    node->reports_measurement || node->has_retained_input ||
		    node->measurement_source)
			return -ENOTSUP;
		/* A plain DMA-BUF does not certify canonical Bool8 bytes. Only
		 * accept a typed result from another device node in this bundle. */
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			const struct fgn_port *port = node->inputs[j];
			if (port->format->element_type == SPA_ELEMENT_TYPE_BOOL8 &&
			    !(port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER) &&
			    (!port->source || port->source->node->library != node->library))
				return -ENOTSUP;
		}
		spa_fgn_prepare_device_t prepare = (spa_fgn_prepare_device_t)
			dlsym(node->library, "spa_fgn_prepare_device_v2");
		if (!prepare)
			return -ENOTSUP;
		struct spa_fgn_group_input *inputs = calloc(node->n_inputs, sizeof(*inputs));
		uint32_t *outputs = calloc(node->n_outputs, sizeof(*outputs));
		node->device_ports = calloc((size_t)node->n_inputs + node->n_outputs,
				sizeof(*node->device_ports));
		if (!inputs || !outputs || !node->device_ports) {
			free(inputs);
			free(outputs);
			return -ENOMEM;
		}
		for (uint32_t j = 0; j < node->n_inputs; j++) {
			inputs[j].node = inputs[j].port = UINT32_MAX;
			if (node->inputs[j]->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
				inputs[j].flags = SPA_FGN_GROUP_INPUT_PARAMETER;
		}
		for (uint32_t j = 0; j < node->n_outputs; j++)
			outputs[j] = SPA_FGN_GROUP_OUTPUT_VISIBLE;
		struct spa_fgn_group_node spec = {
			.descriptor = node->descriptor, .instance = node->instance,
			.inputs = inputs, .n_inputs = node->n_inputs,
			.outputs = outputs, .n_outputs = node->n_outputs,
		};
		int res = prepare(&spec, &node->device);
		free(inputs);
		free(outputs);
		if (res || !node->device.submit)
			return res < 0 ? res : -ENOTSUP;
		for (uint32_t j = 0; j < node->n_outputs; j++) {
			struct fgn_port *out = node->outputs[j];
			if (out->external != SPA_ID_INVALID)
				continue;
			uint64_t address;
			if ((res = scratch(data, out->payload_size, &address)) < 0)
				return res;
			out->storage.data.data = (void *)(uintptr_t)address;
			free(out->storage.memory);
			out->storage.memory = NULL;
		}
	}
	graph->device_prepared = true;
	return 0;
}

static struct spa_fgn_device_port device_port(struct spa_buffer *buffer, uint64_t bytes)
{
	struct spa_data *data = buffer->datas;
	return (struct spa_fgn_device_port) {
		.address = (uintptr_t)data->data + data->chunk->offset, .bytes = bytes,
	};
}

static int submit_device(struct fgn_node *node, uint64_t stream, spa_fgn_device_copy_t copy)
{
	struct spa_buffer *source = NULL;
	struct spa_fgn_device_port *inputs = node->device_ports, *outputs = inputs + node->n_inputs;
	uint32_t count = 0;
	for (uint32_t i = 0; i < node->n_inputs; i++) {
		if (node->inputs[i]->info->flags & SPA_FGN_PORT_FLAG_PARAMETER)
			continue;
		struct spa_buffer *in = node->process_inputs[i].buffer;
		if (!in) {
			if (!(node->inputs[i]->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL))
				return -EINVAL;
			inputs[count++] = (struct spa_fgn_device_port){ 0 };
			continue;
		}
		if (!source)
			source = in;
		inputs[count++] = device_port(in, node->inputs[i]->payload_size);
	}
	if (!source)
		return -EINVAL;
	for (uint32_t i = 0; i < node->n_outputs; i++) {
		struct spa_buffer *out = node->process_outputs[i].buffer;
		if (!out)
			return -EINVAL;
		outputs[i] = device_port(out, node->outputs[i]->payload_size);
	}
	struct spa_fgn_device_metadata metadata = {
		node->process_inputs, node->process_outputs, node->n_inputs, node->n_outputs,
	};
	int res = node->device.submit(node->device.state, stream, inputs, count,
			outputs, node->n_outputs, &metadata, copy);
	if (res < 0)
		return res;
	if (res > SPA_FGN_DEVICE_PRODUCED)
		return -EPROTO;
	if (res == SPA_FGN_DEVICE_DEFERRED)
		return 0; /* normal conditional-output validation follows */
	for (uint32_t i = 0; i < node->n_outputs; i++) {
		struct spa_buffer *out = node->process_outputs[i].buffer;
		const struct fgn_port *port = node->outputs[i];
		const struct spa_fgn_format *format = port->format;
		uint32_t axis = format->layout == SPA_NDARRAY_LAYOUT_ROW_MAJOR ? format->n_dimensions - 1 : 0;
		if (res != SPA_FGN_DEVICE_PRODUCED &&
		    !spa_meta_records_copy(out->metas, out->n_metas, source->metas, source->n_metas))
			return -EINVAL;
		out->datas->chunk->stride = format->shape[axis] * port->element_size;
		out->datas->chunk->size = port->payload_size;
	}
	return 0;
}

static int process_stages(struct spa_fgn_graph *graph, struct stage_trace *trace,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs, bool checked, uint64_t stream)
{
	uint32_t i, j;
	int res, status = SPA_FGN_PROCESS_RESULT_NONE;
	bool reject_sample = false;
	struct spa_meta_reference_timestamp reference = { 0 };

	if (graph == NULL || !graph->active || (stream && !graph->device_prepared) ||
	    !!graph->device_copy != !!stream || n_inputs != graph->n_inputs ||
	    n_outputs != graph->n_outputs ||
	    (n_inputs != 0 && inputs == NULL) ||
	    (n_outputs != 0 && outputs == NULL))
		return -EINVAL;
	if (!graph->process_thread_prepared)
		return -EAGAIN;
	if (graph->publication.pending)
		return -EBUSY;
	for (i = 0; i < n_inputs; i++) {
		struct fgn_port *port = graph->inputs[i];
		port->cycle_buffer = NULL;
		if (port->info->flags & SPA_FGN_PORT_FLAG_PARAMETER) {
			if (inputs[i] != NULL)
				return -EINVAL;
			continue;
		}
		if (inputs[i] == NULL &&
		    ((port->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL) || graph->independent_inputs))
			continue;
		if ((res = validate_cycle_buffer(inputs[i], port, false,
				(checked || graph->has_feedback) && !graph->independent_inputs &&
				port->feedback_source == NULL ? &reject_sample : NULL)) < 0)
			return res;
		if ((res = validate_buffer_nonalias(inputs[i],
				port->payload_size)) < 0)
			return res;
		port->cycle_buffer = inputs[i];
		if (graph->independent_inputs)
			separate_camera_reference(port, inputs[i]);
	}
	if (trace) {
		/* Never assign a multi-camera join to an arbitrary input. */
		const struct spa_meta_header *header = NULL;
		const struct spa_meta_acquisition_identity *identity = NULL;
		for (i = 0; i < n_inputs; i++) {
			if (!inputs[i] || graph->inputs[i]->feedback_source)
				continue;
			if (header) {
				header = NULL;
				break;
			}
			header = spa_buffer_find_meta_data(inputs[i], SPA_META_Header, sizeof(*header));
			identity = spa_buffer_find_meta_data(inputs[i], SPA_META_AcquisitionIdentity,
					sizeof(*identity));
			if (!header)
				break;
		}
		if (header && header->pts > 0 && spa_acquisition_identity_equal(identity, identity) &&
				identity->sequence == header->seq)
			stage_frame(trace, identity->generation, header->seq, header->pts);
	}
	for (i = 0; i < n_outputs; i++) {
		if ((res = validate_buffer(outputs[i], graph->outputs[i], true)) < 0)
			return res;
	}
	if ((res = validate_output_ownership(graph, inputs, n_inputs,
			outputs, n_outputs)) < 0)
		return res;
	for (i = 0; i < n_outputs; i++) {
		struct spa_data *data = &outputs[i]->datas[0];
		data->chunk->size = 0;
		data->chunk->flags = 0;
		for (uint32_t k = 0; k < outputs[i]->n_metas; k++)
			if (!spa_meta_record_init(&outputs[i]->metas[k])) return -EINVAL;
		graph->outputs[i]->cycle_buffer = outputs[i];
		graph->outputs[i]->cycle_chunk = data->chunk;
		graph->outputs[i]->cycle_offset = data->chunk->offset;
	}
	/* Keep both controller state and the host delay at the previous
	 * sample. All external outputs are unavailable at this point. */
	if (reject_sample) {
		/* A later duplicate terminal packet must not complete a frame
		 * whose original terminal packet was rejected by the transport.
		 * Notify the conditional producer even without execution groups. */
		for (i = 0; i < graph->n_nodes; i++) {
			struct fgn_node *node = graph->order[i];
			for (j = 0; j < node->n_outputs; j++)
				if (node->outputs[j]->info->flags & SPA_FGN_PORT_FLAG_CONDITIONAL) {
					status |= notify_sample_rejection(node);
					break;
				}
		}
		return status | SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED;
	}
	for (i = 0; i < n_inputs; i++)
		if (inputs[i] != NULL && !spa_meta_records_validate(inputs[i]->metas, inputs[i]->n_metas,
			graph->inputs[i]->info->metas, graph->inputs[i]->info->n_metas)) { res = -EINVAL; goto clear_outputs; }
	if (graph->startup_state_changed) {
		status |= SPA_FGN_PROCESS_RESULT_PROPS_CHANGED;
		graph->startup_state_changed = false;
	}
	if (spa_fgn_graph_apply_pending_properties(graph))
		status |= SPA_FGN_PROCESS_RESULT_PROPS_CHANGED;
	if (publish_graph_parameter_transaction(graph))
		status |= SPA_FGN_PROCESS_RESULT_PROPS_CHANGED;
	if (graph->publication.execution.process) {
		uint64_t start = trace ? stage_begin(trace, 0) : 0;
		res = process_publication(graph);
		if (trace)
			stage_record(trace, 0, start, res == SPA_FGN_GROUP_RETRY ? 4 :
					res == SPA_FGN_PROCESS_RESULT_PENDING ? 3 : res < 0 ? 2 : 0);
		if (res == SPA_FGN_PROCESS_RESULT_PENDING)
			return status | res;
		if (res == SPA_FGN_GROUP_RETRY && graph->publication.async.submit) {
			res = -ENOTSUP;
			goto clear_outputs;
		}
		if (res == SPA_FGN_SAMPLE_REJECTED && graph->publication.can_reject) {
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
			graph->publication.rejected++;
#endif
			for (i = 0; i < n_outputs; i++)
				for (j = 0; j < outputs[i]->n_metas; j++)
					spa_meta_record_init(&outputs[i]->metas[j]);
			res = status | SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED;
			goto clear_outputs;
		}
		if (res < 0)
			goto clear_outputs;
		if (res == 0) {
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
			graph->publication.published++;
#endif
			return status;
		}
#ifdef PW_ENABLE_DIAGNOSTIC_TRACE
		graph->publication.retries++;
#endif
		for (i = 0; i < n_outputs; i++)
			for (j = 0; j < outputs[i]->n_metas; j++)
				spa_meta_record_init(&outputs[i]->metas[j]);
	}
	/* A completed publication never reads private member buffers. Prepare
	 * them only for callback execution, including same-frame retries.
	 * External ports already point at this cycle's admitted buffers. */
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->nodes[i];
		node->cycle_rejected = false;
		if (node->reports_measurement)
			node->measurement.flags = 0;
		for (j = 0; j < node->n_outputs; j++) {
			struct fgn_port *port = node->outputs[j];
			if (port->external != SPA_ID_INVALID)
				continue;
			port->storage.chunk.offset = 0;
			port->storage.chunk.size = 0;
			for (uint32_t k = 0; k < port->storage.buffer.n_metas; k++)
				spa_meta_record_init(&port->storage.metas[k]);
			port->cycle_buffer = &port->storage.buffer;
			port->cycle_chunk = &port->storage.chunk;
			port->cycle_offset = 0;
		}
	}
	for (i = 0; i < graph->n_nodes; i++) {
		struct fgn_node *node = graph->order[i];
		uint64_t property_revision = node->descriptor->get_prop_revision != NULL
			? node->descriptor->get_prop_revision(node->instance) : 0;
		bool ready = true;
		bool fresh_retained_input = false;
		const struct spa_meta_reference_timestamp *join_reference = NULL;

		if ((status & SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED) && has_rejected_input(node)) {
			status |= notify_sample_rejection(node);
			continue;
		}
		for (j = 0; j < node->n_inputs; j++) {
			struct fgn_port *port = node->inputs[j];
			struct spa_buffer *buffer = port->source != NULL
				? port->source->cycle_buffer : port->cycle_buffer;
			if (port->source != NULL && buffer != NULL &&
			    buffer->datas[0].chunk->size == 0)
				buffer = NULL;
			if (port->retained) {
				if (buffer != NULL) {
					join_reference = find_camera_reference(inputs, n_inputs, buffer);
					fresh_retained_input = true;
					port->input_view = port->storage.buffer;
					port->input_view.datas = buffer->datas;
					buffer = &port->input_view;
				} else {
					buffer = &port->storage.buffer;
				}
			}
			if (buffer == NULL && !(port->info->flags & SPA_FGN_PORT_FLAG_OPTIONAL))
				ready = false;
			node->process_inputs[j] = (struct spa_fgn_buffer) {
				.buffer = buffer,
				.format = port->format,
			};
		}
		for (j = 0; j < node->n_outputs; j++) {
			struct fgn_port *port = node->outputs[j];
			node->process_outputs[j] = (struct spa_fgn_buffer) {
				.buffer = port->cycle_buffer,
				.format = port->format,
			};
		}
		if (!ready || (node->has_retained_input && !fresh_retained_input)) {
			if (trace)
				stage_record(trace, i + 1, 0, 5);
			continue;
		}
		for (j = 0; j < node->n_inputs; j++)
			if (node->process_inputs[j].buffer != NULL &&
			    (res = validate_buffer(node->process_inputs[j].buffer, node->inputs[j], false)) < 0)
				goto clear_outputs;
		for (j = 0; j < node->n_inputs; j++)
			if (node->process_inputs[j].buffer != NULL && !spa_meta_records_validate(
			    node->process_inputs[j].buffer->metas, node->process_inputs[j].buffer->n_metas,
			    node->inputs[j]->info->metas, node->inputs[j]->info->n_metas)) { res = -EINVAL; goto clear_outputs; }
		if (node->output_layouts != NULL)
			save_output_layouts(node);
		if (node->measurement_source != NULL) {
			const struct spa_meta_acquisition_identity *measurement =
				&node->measurement_source->measurement;
			node->descriptor->set_measurement(node->instance,
					measurement->flags == SPA_META_RECORD_VALID ? measurement : NULL);
		}
		uint64_t start = trace ? stage_begin(trace, i + 1) : 0;
		res = stream ? submit_device(node, stream, graph->device_copy) :
			node->descriptor->process(node->instance,
				node->process_inputs, node->n_inputs,
				node->process_outputs, node->n_outputs);
		if (trace)
			stage_record(trace, i + 1, start, res < 0 ? 2 : stream ? 3 : 0);
		if (res < 0) {
			if (res != SPA_FGN_SAMPLE_REJECTED ||
			    !(node->process_flags & SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION) ||
			    (res = validate_rejected_outputs(node)) < 0)
				goto clear_outputs;
			node->cycle_rejected = true;
			status |= SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED;
		} else {
			for (j = 0; j < node->n_outputs; j++) {
				struct fgn_port *port = node->outputs[j];
				if (port->cycle_buffer->datas[0].chunk->size != 0 &&
				    !spa_meta_records_validate(port->cycle_buffer->metas, port->cycle_buffer->n_metas,
					port->info->metas, port->info->n_metas)) { res = -EINVAL; goto clear_outputs; }
				if ((res = validate_completed_output(port->cycle_buffer,
						port->payload_size, port->cycle_offset,
						port->info->flags &
							SPA_FGN_PORT_FLAG_CONDITIONAL)) < 0)
					goto clear_outputs;
			}
			if (node->has_retained_input && join_reference != NULL)
				reference = *join_reference;
			if (node->reports_measurement &&
			    (!node->descriptor->get_measurement(node->instance, node->process_outputs,
					node->n_outputs, &node->measurement) ||
			     !spa_acquisition_identity_equal(&node->measurement, &node->measurement)))
				node->measurement.flags = 0;
		}
		if (node->descriptor->get_prop_revision != NULL) {
			uint64_t current =
					node->descriptor->get_prop_revision(node->instance);
			if ((property_revision & 1u) != 0 ||
			    current != property_revision || (current & 1u) != 0)
				status |= SPA_FGN_PROCESS_RESULT_PROPS_CHANGED;
		}
		if ((status & SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED) && !graph->independent_inputs) {
			for (j = i + 1; j < graph->n_nodes; j++)
				if (has_rejected_input(graph->order[j]))
					status |= notify_sample_rejection(graph->order[j]);
			res = status;
			goto clear_outputs;
		}
	}
	if (graph->independent_inputs &&
	    (res = stamp_independent_outputs(graph, inputs, n_inputs, &reference)) < 0)
		goto clear_outputs;
	if (graph->composition_identity.flags != 0)
		commit_retained_links(graph);
	return status;

clear_outputs:
	for (i = 0; i < n_outputs; i++)
		graph->outputs[i]->cycle_chunk->size = 0;
	return res;
}

static int process_cycle(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs, bool checked, uint64_t stream)
{
	struct stage_trace *trace = graph && graph->trace ? stage_sample(graph->trace) : NULL;
	int res = process_stages(graph, trace, inputs, n_inputs, outputs, n_outputs, checked, stream);
	if (trace)
		stage_commit(trace);
	return res;
}

int spa_fgn_graph_process(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs)
{
	return process_cycle(graph, inputs, n_inputs, outputs, n_outputs, false, 0);
}

int spa_fgn_graph_process_checked(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs)
{
	return process_cycle(graph, inputs, n_inputs, outputs, n_outputs, true, 0);
}

int spa_fgn_graph_process_device(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs, uint64_t stream)
{
	if (!stream)
		return -EINVAL;
	return process_cycle(graph, inputs, n_inputs, outputs, n_outputs, true, stream);
}
