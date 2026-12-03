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
