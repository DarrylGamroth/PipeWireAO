/* PipeWire */
/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <spa/buffer/buffer.h>
#include <spa/param/buffers.h>
#include <spa/param/ndarray-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/string.h>

struct ndarray_row_view {
	uint64_t size;
	int64_t stride;
	int64_t maximum;
};

/* The ndarray describes one block. A FIFO reader can also borrow the block
 * from a packed frame. Keep both the row count and pointer arithmetic in range. */
static inline struct ndarray_row_view ndarray_row_view_init(bool host_fifo_input,
		const char *schema, uint32_t type, uint32_t layout, uint32_t dimensions,
		size_t size, int64_t stride)
{
	struct ndarray_row_view view = { .size = size };

	if (host_fifo_input && size && stride > 0 && dimensions == 2 &&
	    type == SPA_ELEMENT_TYPE_U16_LE &&
	    layout == SPA_NDARRAY_LAYOUT_ROW_MAJOR && schema != NULL &&
	    spa_streq(schema, "pipewireao/raw-pixel-row-block-u16/1")) {
		uint64_t limit = SPA_MIN((uint64_t)PTRDIFF_MAX, (uint64_t)stride * INT32_MAX);

		view.stride = stride;
		view.maximum = (int64_t)(limit / size * size);
	}
	return view;
}

static inline void ndarray_add_buffer_size(struct spa_pod_builder *builder,
		const struct ndarray_row_view *view)
{
	int64_t size = (int64_t)view->size;

	if (view->maximum > size)
		spa_pod_builder_add(builder, SPA_PARAM_BUFFERS_size,
				SPA_POD_CHOICE_RANGE_Long(size, size, view->maximum), 0);
	else
		spa_pod_builder_add(builder, SPA_PARAM_BUFFERS_size, SPA_POD_Long(size), 0);
}

static inline bool ndarray_row_view_valid(const struct ndarray_row_view *view,
		const struct spa_buffer *buffer)
{
	const struct spa_data *data;
	const struct spa_chunk *chunk;

	if (!view->stride)
		return true;
	if (!buffer || buffer->n_datas != 1 || !(data = buffer->datas) ||
	    !SPA_IS_ALIGNED(data, _Alignof(struct spa_data)) ||
	    !(chunk = data->chunk) || !SPA_IS_ALIGNED(chunk, _Alignof(struct spa_chunk)))
		return false;
	return (data->type == SPA_DATA_MemPtr || data->type == SPA_DATA_MemFd) &&
		chunk->size == view->size && chunk->stride == view->stride &&
		data->maxsize <= (uint64_t)view->maximum && data->maxsize % view->size == 0 &&
		chunk->offset % view->size == 0 && chunk->offset <= data->maxsize &&
		chunk->size <= data->maxsize - chunk->offset;
}
