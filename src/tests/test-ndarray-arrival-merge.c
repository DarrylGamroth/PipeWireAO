/* PipeWire */
/* SPDX-License-Identifier: MIT */

#include <inttypes.h>
#include <stdatomic.h>

#include <spa/param/buffers.h>
#include <spa/param/ndarray-utils.h>
#include <spa/utils/result.h>

#include <pipewire/filter.h>
#include <pipewire/impl.h>

#define WORDS 4u
#define OPAQUE_META 0x620u
#define TEST_SCHEMA "arrival-merge/test-vector/1"

struct endpoint {
	struct pw_core *core;
	struct pw_filter *filter;
	struct spa_hook filter_listener;
	void *port;
};

struct fixture {
	struct pw_context *context;
	struct pw_loop *loop;
	struct endpoint sources[2];
	struct endpoint sink;
	atomic_uint_fast64_t start;
	atomic_uint received;
	atomic_uint cycles;
	bool stall;
};

struct source {
	struct fixture *fixture;
	uint32_t index;
};

static const uint32_t arrivals[2][10] = {
	{ 0, 0, 2, 4, 6, 8, 0, 0, 0, 0 },
	{ 1, 0, 3, 5, 7, 0, 0, 0, 0, 9 },
};

static struct spa_meta_header header_for(uint32_t value)
{
	/* Deliberately decreasing PTS and repeated sequence across publishers. */
	return (struct spa_meta_header) {
		.flags = SPA_META_HEADER_FLAG_MARKER, .offset = value,
		.pts = 100000000 - value, .dts_offset = -400, .seq = value / 2,
	};
}

static struct spa_meta_acquisition_identity identity_for(uint32_t value)
{
	return (struct spa_meta_acquisition_identity) {
		.flags = SPA_META_RECORD_VALID, .domain = { 0x91, 0x21 },
		.generation = 3, .sequence = 1000 + value,
	};
}

static struct spa_meta_exposure_timing exposure_for(uint32_t value)
{
	return (struct spa_meta_exposure_timing) {
		.flags = SPA_META_EXPOSURE_START_VALID | SPA_META_EXPOSURE_DURATION_VALID,
		.clock = SPA_META_CLOCK_MONOTONIC, .start_nsec = 98721 + value,
		.duration_nsec = 1000u * value,
	};
}

static void produce(void *data, struct spa_io_position *position)
{
	struct source *source = data;
	struct fixture *fixture = source->fixture;
	struct endpoint *endpoint = &fixture->sources[source->index];
	uint64_t start = atomic_load_explicit(&fixture->start, memory_order_acquire);
	uint64_t cycle, relative;
	uint32_t value, *payload;
	struct pw_buffer *pw_buffer;
	struct spa_buffer *buffer;
	struct spa_meta_header *header;

	cycle = position->clock.cycle;
	if (cycle < start)
		return;
	relative = cycle - start;
	if (relative >= SPA_N_ELEMENTS(arrivals[0]))
		return;
	value = arrivals[source->index][relative];
	if (value == 0)
		return;
	pw_buffer = pw_filter_dequeue_buffer(endpoint->port);
	spa_assert_se(pw_buffer != NULL);
	buffer = pw_buffer->buffer;
	payload = buffer->datas[0].data;
	header = spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(*header));
	spa_assert_se(header != NULL);
	*header = header_for(value);
	if (source->index == 0) {
		struct spa_meta_acquisition_identity *identity =
			spa_buffer_find_meta_data(buffer, SPA_META_AcquisitionIdentity, sizeof(*identity));
		struct spa_meta_exposure_timing *exposure =
			spa_buffer_find_meta_data(buffer, SPA_META_ExposureTiming, sizeof(*exposure));
		uint64_t *opaque = spa_buffer_find_meta_data(buffer, OPAQUE_META, sizeof(*opaque));

		spa_assert_se(identity != NULL && exposure != NULL && opaque != NULL);
		*identity = identity_for(value);
		*exposure = exposure_for(value);
		*opaque = UINT64_C(0xff1234560000ab00) + value;
	}
	for (uint32_t i = 0; i < WORDS; i++)
		payload[i] = 10 * value + i;
	*buffer->datas[0].chunk = (struct spa_chunk) {
		.size = WORDS * sizeof(*payload), .stride = WORDS * sizeof(*payload),
		.flags = SPA_CHUNK_FLAG_FADE,
	};
	spa_assert_se(pw_filter_queue_buffer(endpoint->port, pw_buffer) == 0);
}

static void consume(void *data, struct spa_io_position *position)
{
	struct fixture *fixture = data;
	struct pw_buffer *pw_buffer;
	struct spa_buffer *buffer;
	const struct spa_meta_header *header;
	const struct spa_meta_acquisition_identity *identity;
	const struct spa_meta_exposure_timing *exposure;
	const struct spa_chunk *chunk;
	const uint64_t *opaque;
	const uint32_t *payload;
	uint32_t value;

	/* Arm both independent publishers after all links have become active. */
	if (atomic_load_explicit(&fixture->start, memory_order_relaxed) == UINT64_MAX)
		atomic_store_explicit(&fixture->start, position->clock.cycle + 12, memory_order_release);
	atomic_fetch_add_explicit(&fixture->cycles, 1, memory_order_relaxed);
	if (fixture->stall &&
	    position->clock.cycle < atomic_load_explicit(&fixture->start, memory_order_relaxed) + 14)
		return;
	pw_buffer = pw_filter_dequeue_buffer(fixture->sink.port);
	if (pw_buffer == NULL)
		return;
	value = atomic_load_explicit(&fixture->received, memory_order_relaxed) + 1;
	buffer = pw_buffer->buffer;
	chunk = buffer->datas[0].chunk;
	payload = SPA_PTROFF(buffer->datas[0].data, chunk->offset, const uint32_t);
	spa_assert_se(chunk->size == WORDS * sizeof(*payload));
	spa_assert_se(chunk->stride == WORDS * sizeof(*payload));
	spa_assert_se(chunk->flags == SPA_CHUNK_FLAG_FADE);
	for (uint32_t i = 0; i < WORDS; i++)
		spa_assert_se(payload[i] == 10 * value + i);
	header = spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(*header));
	identity = spa_buffer_find_meta_data(buffer, SPA_META_AcquisitionIdentity, sizeof(*identity));
	exposure = spa_buffer_find_meta_data(buffer, SPA_META_ExposureTiming, sizeof(*exposure));
	opaque = spa_buffer_find_meta_data(buffer, OPAQUE_META, sizeof(*opaque));
	spa_assert_se(header != NULL && identity != NULL && exposure != NULL && opaque != NULL);
	struct spa_meta_header expected_header = header_for(value);
	struct spa_meta_acquisition_identity expected_identity = { 0 };
	struct spa_meta_exposure_timing expected_exposure = { 0 };
	uint64_t expected_opaque = 0;
	if (value % 2 == 0) {
		expected_identity = identity_for(value);
		expected_exposure = exposure_for(value);
		expected_opaque = UINT64_C(0xff1234560000ab00) + value;
	}
	spa_assert_se(memcmp(header, &expected_header, sizeof(*header)) == 0);
	spa_assert_se(memcmp(identity, &expected_identity, sizeof(*identity)) == 0);
	spa_assert_se(memcmp(exposure, &expected_exposure, sizeof(*exposure)) == 0);
	spa_assert_se(*opaque == expected_opaque);
	spa_assert_se(pw_filter_queue_buffer(fixture->sink.port, pw_buffer) == 0);
	atomic_store_explicit(&fixture->received, value, memory_order_release);
}

static const struct pw_filter_events producer_events = {
	PW_VERSION_FILTER_EVENTS,
	.process = produce,
};

static const struct pw_filter_events sink_events = {
	PW_VERSION_FILTER_EVENTS,
	.process = consume,
};

static void make_endpoint(struct fixture *fixture, struct endpoint *endpoint,
		const char *name, enum pw_direction direction, bool facts,
		const struct pw_filter_events *events, void *data)
{
	uint8_t bytes[1024];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(bytes, sizeof(bytes));
	const struct spa_ndarray_info format = SPA_NDARRAY_INFO_INIT(
		.element_type = SPA_ELEMENT_TYPE_U32_LE, .layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
		.rate = SPA_FRACTION(100, 1), .n_dimensions = 1, .shape = { WORDS });
	const uint32_t types[] = {
		SPA_META_Header, SPA_META_AcquisitionIdentity, SPA_META_ExposureTiming, OPAQUE_META,
	};
	const struct spa_pod *params[2 + SPA_N_ELEMENTS(types)];
	uint32_t n_params = 0;

	params[n_params++] = spa_format_ndarray_ext_build_choices_schema(&builder,
			SPA_PARAM_EnumFormat, &format, sizeof(format), NULL, TEST_SCHEMA);
	params[n_params++] = spa_pod_builder_add_object(&builder,
			SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(4),
			SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size, SPA_POD_Long((int64_t)WORDS * (int64_t)sizeof(uint32_t)),
			SPA_PARAM_BUFFERS_stride, SPA_POD_Long((int64_t)WORDS * (int64_t)sizeof(uint32_t)));
	for (uint32_t i = 0; i < (facts ? SPA_N_ELEMENTS(types) : 1); i++) {
		params[n_params++] = spa_pod_builder_add_object(&builder,
				SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
				SPA_PARAM_META_type, SPA_POD_Id(types[i]),
				SPA_PARAM_META_size, SPA_POD_Int(i == 3 ? sizeof(uint64_t) :
					spa_meta_record_size(types[i])),
				SPA_PARAM_META_required, SPA_POD_Bool(i == 0));
	}
	endpoint->core = pw_context_connect_self(fixture->context, NULL, 0);
	spa_assert_se(endpoint->core != NULL);
	endpoint->filter = pw_filter_new(endpoint->core, name,
			pw_properties_new(PW_KEY_NODE_NAME, name, PW_KEY_NODE_WANT_DRIVER, "true", NULL));
	spa_assert_se(endpoint->filter != NULL);
	pw_filter_add_listener(endpoint->filter, &endpoint->filter_listener, events, data);
	endpoint->port = pw_filter_add_port(endpoint->filter, direction, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
			1, pw_properties_new(PW_KEY_PORT_NAME, "ndarray", NULL), params, n_params);
	spa_assert_se(endpoint->port != NULL);
	spa_assert_se(pw_filter_connect(endpoint->filter, PW_FILTER_FLAG_RT_PROCESS, NULL, 0) == 0);
}

struct node_search {
	const char *name;
	struct pw_impl_node *node;
};

static int find_node(void *data, struct pw_global *global)
{
	struct node_search *search = data;
	struct pw_impl_node *node;
	const char *name;

	if (!pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
		return 0;
	node = pw_global_get_object(global);
	name = pw_properties_get(pw_impl_node_get_properties(node), PW_KEY_NODE_NAME);
	if (name == NULL || !spa_streq(name, search->name))
		return 0;
	search->node = node;
	return 1;
}

static struct pw_impl_node *wait_for_node(struct fixture *fixture, const char *name)
{
	struct node_search search = { .name = name };

	for (uint32_t i = 0; i < 100 && search.node == NULL; i++) {
		pw_context_for_each_global(fixture->context, find_node, &search);
		pw_loop_iterate(fixture->loop, 10);
	}
	spa_assert_se(search.node != NULL);
	return search.node;
}

static void link_nodes(struct fixture *fixture, struct pw_impl_node *output, uint32_t output_id,
		struct pw_impl_node *input, uint32_t input_id)
{
	struct pw_impl_port *out = pw_impl_node_find_port(output, PW_DIRECTION_OUTPUT, output_id);
	struct pw_impl_port *in = pw_impl_node_find_port(input, PW_DIRECTION_INPUT, input_id);
	struct pw_impl_link *link;

	spa_assert_se(out != NULL && in != NULL);
	link = pw_context_create_link(fixture->context, out, in, NULL, NULL, 0);
	spa_assert_se(link != NULL);
	spa_assert_se(pw_impl_link_register(link, NULL) == 0);
}

int main(int argc, char *argv[])
{
	struct fixture fixture = {
		.start = UINT64_MAX,
	};
	struct source sources[] = {
		{ .fixture = &fixture, .index = 0 },
		{ .fixture = &fixture, .index = 1 },
	};
	struct pw_main_loop *main_loop;
	struct pw_impl_module *module;
	struct pw_impl_node *router, *first, *second, *sink;
	char args[512];
	bool overflow, stall;
	uint32_t cycles;

	pw_init(&argc, &argv);
	spa_assert_se(argc == 2 || argc == 3);
	overflow = argc == 3 && spa_streq(argv[2], "overflow");
	stall = argc == 3 && spa_streq(argv[2], "stall");
	spa_assert_se(argc == 2 || overflow || stall);
	fixture.stall = stall;
	cycles = stall ? 46 : 32;
	main_loop = pw_main_loop_new(NULL);
	spa_assert_se(main_loop != NULL);
	fixture.loop = pw_main_loop_get_loop(main_loop);
	fixture.context = pw_context_new(fixture.loop,
			pw_properties_new(PW_KEY_CONFIG_NAME, argv[1], NULL), 0);
	spa_assert_se(fixture.context != NULL);
	snprintf(args, sizeof(args),
			"node.name=merge inputs=[ first second ] output=merged "
			"element-type=U32_LE shape=[ 4 ] layout=row-major schema=" TEST_SCHEMA " rate=100/1 "
			"metadata=[ { type=0x300 size=40 required=false } { type=0x301 size=24 required=false } "
			"{ type=0x620 size=8 required=false } ] queue.max-buffers=%u",
			overflow ? 1u : stall ? 16u : 4u);
	module = pw_context_load_module(fixture.context, "libpipewire-module-ndarray-arrival-merge",
			args, NULL);
	spa_assert_se(module != NULL);

	pw_loop_enter(fixture.loop);
	make_endpoint(&fixture, &fixture.sources[0], "first", PW_DIRECTION_OUTPUT, true,
			&producer_events, &sources[0]);
	make_endpoint(&fixture, &fixture.sources[1], "second", PW_DIRECTION_OUTPUT, false,
			&producer_events, &sources[1]);
	make_endpoint(&fixture, &fixture.sink, "sink", PW_DIRECTION_INPUT, true,
			&sink_events, &fixture);
	router = wait_for_node(&fixture, "merge");
	first = wait_for_node(&fixture, "first");
	second = wait_for_node(&fixture, "second");
	sink = wait_for_node(&fixture, "sink");
	link_nodes(&fixture, second, 0, router, 1);
	link_nodes(&fixture, first, 0, router, 0);
	link_nodes(&fixture, router, 0, sink, 0);
	for (uint32_t i = 0; i < 300 &&
			atomic_load_explicit(&fixture.cycles, memory_order_relaxed) < cycles &&
			pw_impl_node_get_info(router)->state != PW_NODE_STATE_ERROR; i++)
		pw_loop_iterate(fixture.loop, 10);
	fprintf(stderr, "NDArray arrival merge test: cycles=%u delivered=%u state=%s\n",
			atomic_load(&fixture.cycles), atomic_load(&fixture.received),
			pw_node_state_as_string(pw_impl_node_get_info(router)->state));
	if (overflow) {
		spa_assert_se(pw_impl_node_get_info(router)->state == PW_NODE_STATE_ERROR);
		spa_assert_se(atomic_load(&fixture.received) >= 2);
		spa_assert_se(atomic_load(&fixture.received) <= 3);
	} else {
		spa_assert_se(atomic_load(&fixture.cycles) >= cycles);
		spa_assert_se(atomic_load(&fixture.received) == 9);
	}
	pw_filter_destroy(fixture.sink.filter);
	for (uint32_t i = 0; i < SPA_N_ELEMENTS(fixture.sources); i++)
		pw_filter_destroy(fixture.sources[i].filter);
	pw_context_destroy(fixture.context);
	pw_loop_leave(fixture.loop);
	pw_main_loop_destroy(main_loop);
	pw_deinit();
	return 0;
}
