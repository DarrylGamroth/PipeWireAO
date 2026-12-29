/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spa/filter-graph/ndarray-plugin.h>
#include <spa/buffer/meta.h>
#include "metadata-fixture.h"

struct state {
	unsigned callbacks;
	void *retained;
};

static int instantiate(const struct spa_fgn_descriptor *desc SPA_UNUSED,
		const char *config SPA_UNUSED, const struct spa_fgn_executor *executor SPA_UNUSED,
		void **instance)
{
	*instance = calloc(1, sizeof(struct state));
	return *instance ? 0 : -ENOMEM;
}

static int format(void *data SPA_UNUSED, uint32_t port SPA_UNUSED,
		const struct spa_fgn_format **result)
{
	static const uint32_t shape[] = { 1 };
	static const struct spa_fgn_format f = {
		.element_type = SPA_ELEMENT_TYPE_F32_LE, .layout = SPA_NDARRAY_LAYOUT_COLUMN_MAJOR,
		.rate_num = 1, .rate_denom = 1, .n_dimensions = 1, .shape = shape,
		.schema = "org.pipewire.test.ndarray-fifo/1",
	};
	*result = &f;
	return 0;
}

static int prepare(void *data SPA_UNUSED)
{
	puts("PREPARED");
	fflush(stdout);
	return 0;
}

static int process(void *data, const struct spa_fgn_buffer *inputs, uint32_t n_inputs,
		struct spa_fgn_buffer *outputs, uint32_t n_outputs)
{
	struct state *state = data;
	unsigned packet = ++state->callbacks;
	float value;

	if (n_inputs != 1 || n_outputs != 1 || packet > 8)
		return -EINVAL;
	struct spa_buffer *in = inputs[0].buffer, *out = outputs[0].buffer;
	struct spa_data *src = in->datas, *dst = out->datas;
	struct spa_meta_header *h = spa_buffer_find_meta_data(in, SPA_META_Header, sizeof(*h));
	void *target = SPA_PTROFF(dst->data, dst->chunk->offset, void);
	memcpy(&value, SPA_PTROFF(src->data, src->chunk->offset, void), sizeof(value));
	if (value != packet || h == NULL || h->seq != 100 + (packet - 1) / 4 ||
	    h->offset != (packet - 1) % 4 * 2 ||
	    h->pts != 1000 + (int64_t)h->seq || h->dts_offset != 0 ||
	    h->flags != (packet % 4 == 0 ? SPA_META_HEADER_FLAG_MARKER : 0) ||
	    !test_check_acquisition(in->metas, in->n_metas, h->seq, 100000 + packet))
		return -EINVAL;
	printf("CALLBACK packet=%u seq=%"PRIu64" row=%u\n", packet, h->seq, h->offset);
	if (packet == 1) {
		state->retained = target;
		value = 41.0f;
		memcpy(target, &value, sizeof(value));
		dst->chunk->size = 0;
		puts("DEFERRED packet=1");
	} else {
		if (packet == 2) {
			float prior;
			memcpy(&prior, target, sizeof(prior));
			if (state->retained != target || prior != 41.0f)
				return -EINVAL;
			puts("RETAINED packet=2");
		}
		memcpy(target, &value, sizeof(value));
		if (!spa_meta_records_copy(out->metas, out->n_metas, in->metas, in->n_metas))
			return -ENOSPC;
		dst->chunk->size = sizeof(value);
	}
	fflush(stdout);
	return 0;
}

static const struct spa_fgn_descriptor *find_descriptor(const char *name)
{
	static const struct spa_fgn_port_info ports[] = {
		{ .struct_size = sizeof(ports[0]), .index = 0, .name = "in",
		  .direction = SPA_DIRECTION_INPUT, .n_metas = SPA_N_ELEMENTS(test_metadata),
		  .metas = test_metadata },
		{ .struct_size = sizeof(ports[0]), .index = 1, .name = "out",
		  .direction = SPA_DIRECTION_OUTPUT, .n_metas = SPA_N_ELEMENTS(test_metadata),
		  .metas = test_metadata, .propagation = SPA_META_PROPAGATION_PRESERVE,
		  .flags = SPA_FGN_PORT_FLAG_CONDITIONAL },
	};
	static const struct spa_fgn_descriptor desc = {
		.struct_size = sizeof(desc), .version = SPA_FGN_PLUGIN_ABI_VERSION,
		.name = "fifo", .n_ports = SPA_N_ELEMENTS(ports), .ports = ports,
		.instantiate = instantiate, .cleanup = free, .get_port_format = format,
		.prepare_process_thread = prepare, .process = process,
	};
	return spa_streq(name, desc.name) ? &desc : NULL;
}

SPA_EXPORT
const struct spa_fgn_plugin *spa_filter_graph_ndarray_plugin_get_interface(uint32_t version)
{
	static const struct spa_fgn_plugin plugin = {
		.struct_size = sizeof(plugin), .abi_version = SPA_FGN_PLUGIN_ABI_VERSION,
		.name = "test-fifo", .find_descriptor = find_descriptor,
	};
	return version == plugin.abi_version ? &plugin : NULL;
}
