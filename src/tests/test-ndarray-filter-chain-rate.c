/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include "config.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include "../modules/module-ndarray-filter-chain.c"

static int negotiate(const struct port *port, uint32_t num, uint32_t denom)
{
	uint8_t storage[512];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	struct spa_fgn_format format = port->wire_format;
	struct spa_pod *param;

	format.rate_num = num;
	format.rate_denom = denom;
	param = build_format(&builder, SPA_PARAM_Format, &format);
	assert(param != NULL);
	return validate_port_format(port, param);
}

static void test_mapped_rows(void)
{
	const uint32_t shape[] = { 2, 32 };
	struct spa_fgn_format format = {
		.element_type = SPA_ELEMENT_TYPE_U16_LE,
		.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
		.n_dimensions = 2, .shape = shape,
		.schema = "pipewireao/raw-pixel-row-block-u16/1",
	};
	struct impl host = { .fifo_inputs = true };
	struct spa_chunk chunk = { .offset = 128, .size = 128, .stride = 64 };
	struct spa_data data = { .type = SPA_DATA_MemFd, .chunk = &chunk, .maxsize = 384 };
	struct spa_buffer buffer = { .n_datas = 1, .datas = &data };
	struct ndarray_row_view view;
	size_t size;
	int64_t stride;

	assert(fgn_format_size(&format, &size, &stride) == 0 && size == 128 && stride == 64);
#define ROW(direction, flags) graph_row_view(&host, direction, flags, &format, size, stride)
	view = ROW(SPA_DIRECTION_INPUT, 0);
	assert(view.maximum > 384 && ndarray_row_view_valid(&view, &buffer));
	if (PTRDIFF_MAX > UINT32_MAX) {
		chunk.offset = UINT64_C(1) << 32;
		data.maxsize = chunk.offset + size;
		assert(ndarray_row_view_valid(&view, &buffer));
	}
	chunk.offset = data.maxsize;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.offset = UINT64_MAX - 127;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.offset = 64;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.offset = 0;
	chunk.stride = 128;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.stride = 64;
	chunk.size = 129;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.size = 127;
	assert(!ndarray_row_view_valid(&view, &buffer));
	chunk.size = 128;
	data.type = SPA_DATA_DmaBuf;
	assert(!ndarray_row_view_valid(&view, &buffer));
	assert(!ROW(SPA_DIRECTION_OUTPUT, 0).maximum);
	assert(!ROW(SPA_DIRECTION_INPUT, SPA_FGN_PORT_FLAG_PARAMETER).maximum);
	host.mapped_dmabuf = true;
	assert(!ROW(SPA_DIRECTION_INPUT, 0).maximum);
	host.mapped_dmabuf = false;
	host.fifo_inputs = false;
	assert(!ROW(SPA_DIRECTION_INPUT, 0).maximum);
	host.fifo_inputs = true;
	format.layout = SPA_NDARRAY_LAYOUT_COLUMN_MAJOR;
	assert(!ROW(SPA_DIRECTION_INPUT, 0).maximum);
	format.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR;
	format.schema = "another.schema/1";
	assert(!ROW(SPA_DIRECTION_INPUT, 0).maximum);
#undef ROW
}

int main(void)
{
	const uint32_t shape[] = { 3 };
	struct port port = { .direction = SPA_DIRECTION_OUTPUT, .wire_format = {
		.element_type = SPA_ELEMENT_TYPE_F32_LE,
		.layout = SPA_NDARRAY_LAYOUT_ROW_MAJOR,
		.n_dimensions = 1, .shape = shape,
	} };
	struct spa_fraction rate;
	const char *invalid[] = { "", "1", "/2", "2/", "0/2", "1/0", "-1/1",
		"2/-1", "1/2x", "1/2/3", "4294967296/1", "1/4294967296" };

	test_mapped_rows();
	assert(parse_graph_rate(NULL, &rate) == 0 && rate.num == 0 && rate.denom == 0);
	assert(parse_graph_rate("50/4", &rate) == 0 && rate.num == 25 && rate.denom == 2);
	for (size_t i = 0; i < SPA_N_ELEMENTS(invalid); i++)
		assert(parse_graph_rate(invalid[i], &rate) == -EINVAL);

	assert(negotiate(&port, 0, 0) == 0);
	assert(negotiate(&port, 25, 2) == -EINVAL);
	port.wire_format.rate_num = 25;
	port.wire_format.rate_denom = 2;
	assert(negotiate(&port, 25, 2) == 0);
	assert(negotiate(&port, 50, 4) == 0);
	assert(negotiate(&port, 25, 1) == -EINVAL);
	assert(negotiate(&port, 0, 0) == -EINVAL);
	return 0;
}
