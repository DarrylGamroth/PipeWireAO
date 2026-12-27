/* SPDX-License-Identifier: MIT */
/* SPA descriptor layout and checked allocation. No daemon or large mapping. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <spa/buffer/alloc.h>
#include <spa/node/io.h>
#include <spa/param/ndarray-utils.h>

#define FIELD(type, member, byte, field_type) \
	_Static_assert(offsetof(struct type, member) == (byte), #type "." #member " offset"); \
	_Static_assert(_Generic(((struct type *)0)->member, field_type: 1, default: 0), \
			#type "." #member " type")
#define RECORD(type, bytes) \
	_Static_assert(sizeof(struct type) == (bytes), #type " size"); \
	_Static_assert(_Alignof(struct type) == 8, #type " alignment")

#if defined(__LP64__)
RECORD(spa_chunk, 32);
FIELD(spa_chunk, offset, 0, uint64_t);
FIELD(spa_chunk, size, 8, uint64_t);
FIELD(spa_chunk, stride, 16, int64_t);
FIELD(spa_chunk, flags, 24, int32_t);
FIELD(spa_chunk, reserved, 28, uint32_t);
RECORD(spa_data, 48);
FIELD(spa_data, type, 0, uint32_t);
FIELD(spa_data, flags, 4, uint32_t);
FIELD(spa_data, fd, 8, int64_t);
FIELD(spa_data, mapoffset, 16, uint64_t);
FIELD(spa_data, maxsize, 24, uint64_t);
FIELD(spa_data, data, 32, void *);
FIELD(spa_data, chunk, 40, struct spa_chunk *);
RECORD(spa_buffer, 24);
FIELD(spa_buffer, metas, 8, struct spa_meta *);
FIELD(spa_buffer, datas, 16, struct spa_data *);
RECORD(spa_io_memory, 24);
FIELD(spa_io_memory, size, 8, uint64_t);
FIELD(spa_io_memory, data, 16, void *);
RECORD(spa_io_range, 24);
FIELD(spa_io_range, offset, 0, uint64_t);
FIELD(spa_io_range, min_size, 8, uint64_t);
FIELD(spa_io_range, max_size, 16, uint64_t);
RECORD(spa_buffer_alloc_info, 80);
FIELD(spa_buffer_alloc_info, skel_size, 40, uint64_t);
FIELD(spa_buffer_alloc_info, mem_size, 72, uint64_t);
#endif

static void within(const void *ptr, size_t len, const void *base, size_t capacity)
{
	uintptr_t offset = (uintptr_t)ptr - (uintptr_t)base;
	assert(offset <= capacity && len <= capacity - offset);
}

static void test_placement(uint32_t flags, uint32_t first)
{
	_Alignas(64) unsigned char skeleton[2048], memory[2048];
	struct spa_buffer_alloc_info info = { .flags = flags };
	struct spa_meta meta = { .size = 7 };
	struct spa_data planes[] = { { .maxsize = first }, { .maxsize = 1 } };
	uint32_t aligns[] = { 8, 64 };
	struct spa_buffer *buffers[3];
	bool external = flags & SPA_BUFFER_ALLOC_FLAG_NO_DATA;
	bool inline_data = flags & SPA_BUFFER_ALLOC_FLAG_INLINE_DATA;
	unsigned char borrowed;
	uint32_t i, j;

	if (external)
		planes[1].data = &borrowed;
	memset(skeleton, 0xa5, sizeof(skeleton));
	memset(memory, 0xa5, sizeof(memory));
	assert(spa_buffer_alloc_fill_info(&info, 1, &meta, 2, planes, aligns) == 0);
	assert(info.meta_size == 8 && info.chunk_size == 2 * sizeof(struct spa_chunk));
	assert(3 * info.skel_size < sizeof(skeleton) && 3 * info.mem_size < sizeof(memory));
	assert(spa_buffer_alloc_layout_array(&info, 3, buffers, skeleton,
				info.mem_size ? memory : NULL) == 0);
	for (i = 0; i < 3; i++) {
		struct spa_buffer *b = buffers[i];
		void *skel = skeleton + i * info.skel_size, *mem = memory + i * info.mem_size;
		bool metas = flags & SPA_BUFFER_ALLOC_FLAG_INLINE_META;
		bool chunks = flags & SPA_BUFFER_ALLOC_FLAG_INLINE_CHUNK;

		assert(b == skel && b->n_metas == 1 && b->n_datas == 2);
		within(b->metas[0].data, 8, metas ? skel : mem, metas ? info.skel_size : info.mem_size);
		for (j = 0; j < 2; j++) {
			struct spa_data *d = &b->datas[j];
			within(d->chunk, sizeof(*d->chunk), chunks ? skel : mem,
					chunks ? info.skel_size : info.mem_size);
			assert(d->chunk->reserved == 0);
			if (external) {
				assert(d->data == planes[j].data && info.data_size == 0);
				continue;
			}
			assert(SPA_IS_ALIGNED(d->data, aligns[j]));
			within(d->data, d->maxsize, inline_data ? skel : mem,
					inline_data ? info.skel_size : info.mem_size);
			memset(d->data, (int)(2 * i + j), d->maxsize);
		}
		if (!external)
			assert((uintptr_t)b->datas[0].data + first <= (uintptr_t)b->datas[1].data);
	}
	assert(skeleton[3 * info.skel_size] == 0xa5 && memory[3 * info.mem_size] == 0xa5);
}

static void test_layout_bounds(void)
{
	struct spa_buffer_alloc_info info = { 0 };
	struct spa_data planes[2] = { { .maxsize = 65 }, { .maxsize = 1 } };
	uint32_t aligns[2] = { 64, 64 };
	struct spa_buffer *slots[2] = { NULL, NULL }, **buffers;
	_Alignas(64) unsigned char skeleton[256], memory[256];
	size_t bytes;

	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 0, NULL, NULL) == 0);
	assert(spa_buffer_alloc_layout_array(&info, 0, NULL, NULL, NULL) == 0);
	assert(spa_buffer_alloc_fill_info(&info, 1, NULL, 0, NULL, NULL) == -EINVAL);
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 1, NULL, aligns) == -EINVAL);
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 1, planes, NULL) == -EINVAL);
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 2, planes, aligns) == 0);
	assert(info.mem_size == 256 && info.data_size == 129);
	assert(spa_buffer_alloc_layout_array(&info, 1, slots, skeleton, NULL) == -EINVAL);
	assert(spa_buffer_alloc_layout_array(&info, 1, slots, skeleton, memory + 1) == -EINVAL);
	assert(spa_buffer_alloc_layout_array(&info, 1, slots, skeleton + 1, memory) == -EINVAL);
	assert(spa_buffer_alloc_layout_array(&info, 1, slots, skeleton,
				(void *)(UINTPTR_MAX - 63)) == -EOVERFLOW);
	assert(slots[0] == NULL && slots[1] == NULL);
	aligns[1] = 3;
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 2, planes, aligns) == -EINVAL);
	assert(info.mem_size == 256);
	aligns[1] = 0;
	assert(spa_buffer_alloc_array(1, 0, 0, NULL, 2, planes, aligns) == NULL && errno == EINVAL);
	aligns[1] = 64;
	planes[0].maxsize = UINT64_MAX;
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 2, planes, aligns) == -EOVERFLOW);
	assert(spa_buffer_alloc_array(1, 0, 0, NULL, 2, planes, aligns) == NULL && errno == EOVERFLOW);
	planes[0].maxsize = PTRDIFF_MAX - 64;
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 1, planes, aligns) == -EOVERFLOW);
	planes[0].maxsize = PTRDIFF_MAX / 2;
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 1, planes, aligns) == 0);
	assert(spa_buffer_alloc_layout_array(&info, 2, slots, skeleton, memory) == -EOVERFLOW);
	assert(slots[0] == NULL && slots[1] == NULL);
	info.flags = SPA_BUFFER_ALLOC_FLAG_INLINE_ALL;
	assert(spa_buffer_alloc_fill_info(&info, 0, NULL, 1, planes, aligns) == 0);
	assert(spa_buffer_alloc_skeleton_size(&info, 2, &bytes) == -EOVERFLOW);
	assert(spa_buffer_alloc_array(4, 0, 0, NULL, 1, planes, aligns) == NULL && errno == EOVERFLOW);
	planes[0].maxsize = 0;
	buffers = spa_buffer_alloc_array(2, 0, 0, NULL, 1, planes, aligns);
	assert(buffers != NULL && buffers[1]->datas[0].maxsize == 0);
	free(buffers);
}

static void test_wide(void)
{
	const uint64_t gib4 = UINT64_C(1) << 32;
	struct spa_buffer_alloc_info info = { 0 };
	struct spa_meta meta = { .size = UINT32_MAX };
	struct spa_data planes[] = { { .maxsize = gib4 + 1 }, { .maxsize = 3 } };
	uint32_t aligns[] = { 64, 64 };
	struct spa_ndarray_info shape = {
		.element_type = SPA_ELEMENT_TYPE_F32_LE, .layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
		.n_dimensions = 2, .shape = { 45648, 45648 },
	};
	size_t bytes;

#if PTRDIFF_MAX > INT32_MAX
	assert(spa_buffer_alloc_fill_info(&info, 1, &meta, 2, planes, aligns) == 0);
	assert(info.meta_size == gib4 && info.data_size == gib4 + 67);
	assert(info.mem_size == 2 * gib4 + 192);
	assert(spa_ndarray_info_get_size(&shape, &bytes) == 0 && bytes == UINT64_C(8334959616));
#else
	assert(spa_buffer_alloc_fill_info(&info, 1, &meta, 2, planes, aligns) == -EOVERFLOW);
	assert(spa_ndarray_info_get_size(&shape, &bytes) == -EOVERFLOW);
#endif
	shape.shape[1] = 0;
	assert(spa_ndarray_info_get_size(&shape, &bytes) == -EINVAL);
	shape.shape[1] = UINT32_MAX;
	assert(spa_ndarray_info_get_size(&shape, &bytes) == -EINVAL);
	shape.n_dimensions = 3;
	shape.shape[0] = shape.shape[1] = shape.shape[2] = INT32_MAX;
	assert(spa_ndarray_info_get_size(&shape, &bytes) == -EOVERFLOW);
}

int main(void)
{
	for (uint32_t flags = 0; flags < 16; flags++) {
		/* Force the last plane past a 64-byte boundary with either chunk size. */
		test_placement(flags, 25);
		test_placement(flags, 57);
	}
	test_layout_bounds();
	test_wide();
	return 0;
}
