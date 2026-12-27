/* SPDX-License-Identifier: MIT */
/* B-001. Offline header probe for the pre-migration SDK. See buffer-abi-64.md. */
#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <spa/node/node.h>
#include <spa/buffer/alloc.h>
#include <spa/filter-graph/filter-graph-ndarray.h>
#include <spa/param/buffers.h>
#include <spa/param/ndarray-utils.h>
#include <spa/pod/parser.h>
#include <pipewire/extensions/client-node.h>
#include <pipewire/mem.h>
#include <pipewire/ndarray-filter.h>

#define MEMBER(t, f) printf(#t "." #f " offset=%zu width=%zu struct=%zu\n", \
		offsetof(struct t, f), sizeof(((struct t *)0)->f), sizeof(struct t))

static void probe_shape(uint32_t rows, uint32_t cols)
{
	struct spa_ndarray_info fmt = {
		.element_type = SPA_ELEMENT_TYPE_F32_LE,
		.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
		.n_dimensions = 2, .shape = { rows, cols },
	};
	struct spa_meta meta = { .type = SPA_META_Header, .size = sizeof(struct spa_meta_header) };
	struct spa_buffer_alloc_info layout = { 0 };
	struct spa_data data = { 0 };
	uint32_t align = 64;
	size_t bytes;

	assert(spa_ndarray_info_get_size(&fmt, &bytes) == 0);
	assert(bytes == UINT64_C(4) * rows * cols);
	printf("%"PRIu32" x %"PRIu32" F32 bytes=%zu fits_Int=%d", rows, cols, bytes,
			bytes <= INT32_MAX);
	if (bytes <= UINT32_MAX) {
		data.maxsize = (uint32_t)bytes;
		assert(spa_buffer_alloc_fill_info(&layout, 1, &meta, 1, &data, &align) == 0);
		assert(layout.mem_size >= bytes && layout.mem_size <= SIZE_MAX / 2);
		printf(" pair=%zu fits_memblock=%d", 2 * layout.mem_size,
				layout.mem_size <= UINT32_MAX / 2);
	}
	putchar('\n');
}

/* An absent field and a field with the wrong type can have the same result. */
static void probe_pod(void)
{
	uint64_t storage[32];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	const int64_t value = INT64_C(4294967297);
	struct spa_pod *pod;
	int64_t wide = -1;
	int32_t narrow = -1;
	int res;

	pod = spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers,
			SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_size, SPA_POD_Long(value));
	assert(pod != NULL);
	res = spa_pod_parse_object(pod, SPA_TYPE_OBJECT_ParamBuffers, NULL,
			SPA_PARAM_BUFFERS_size, SPA_POD_Long(&wide));
	assert(res == 1 && wide == value);
	res = spa_pod_parse_object(pod, SPA_TYPE_OBJECT_ParamBuffers, NULL,
			SPA_PARAM_BUFFERS_size, SPA_POD_OPT_Int(&narrow));
	printf("Long=%"PRId64" optional_Int_result=%d destination=%"PRId32"\n",
			wide, res, narrow);
	assert(res == 0 && narrow == -1);

	wide = -1;
	pod = spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers,
			SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_size, SPA_POD_Int(4096));
	assert(pod != NULL);
	res = spa_pod_parse_object(pod, SPA_TYPE_OBJECT_ParamBuffers, NULL,
			SPA_PARAM_BUFFERS_size, SPA_POD_OPT_Long(&wide));
	printf("Int=4096 optional_Long_result=%d destination=%"PRId64"\n", res, wide);
	assert(res == 0 && wide == -1);
}

int main(void)
{
	struct pw_map_range range;
	assert(sizeof(size_t) == 8);
	MEMBER(spa_chunk, size);
	MEMBER(spa_chunk, stride);
	MEMBER(spa_io_memory, size);
	MEMBER(spa_io_range, max_size);
	MEMBER(spa_data, maxsize);
	MEMBER(spa_data, data);
	MEMBER(pw_memblock, size);
	MEMBER(pw_memmap, offset);
	MEMBER(pw_map_range, size);
	MEMBER(pw_client_node_buffer, size);
	MEMBER(pw_ndarray_filter_buffer, capacity);
	MEMBER(spa_fgn_graph_port_info, payload_bytes);
	probe_shape(37, 570);
	probe_shape(7039, 45648);
	probe_shape(1, 536870911);
	probe_shape(1, 536870912);
	probe_shape(1, 1073741824);
	probe_shape(45648, 45648);
	assert(pw_map_range_init(&range, 0, UINT32_MAX - 4095, 4096) == 0);
	assert(pw_map_range_init(&range, 0, UINT32_MAX - 4094, 4096) == -EOVERFLOW);
	assert(pw_map_range_init(&range, 1, UINT32_MAX - 4095, 4096) == -EOVERFLOW);
	puts("4096-byte page rounding boundary verified");
	probe_pod();
	return 0;
}
