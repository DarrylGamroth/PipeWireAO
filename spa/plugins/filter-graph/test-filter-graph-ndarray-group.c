/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#include "config.h"
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <spa/filter-graph/filter-graph-ndarray.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>

struct buffer {
	struct spa_buffer buffer;
	struct spa_data data;
	struct spa_chunk chunk;
	struct spa_meta meta;
	struct spa_meta_header header;
	float values[4];
};

static void init_buffer(struct buffer *b)
{
	*b = (struct buffer) { 0 };
	b->chunk.size = sizeof(b->values);
	b->chunk.stride = 2 * sizeof(float);
	b->data = (struct spa_data) {
		.type = SPA_DATA_MemPtr, .flags = SPA_DATA_FLAG_READWRITE,
		.fd = -1, .maxsize = sizeof(b->values), .data = b->values,
		.chunk = &b->chunk,
	};
	b->meta = (struct spa_meta) {
		.type = SPA_META_Header, .size = sizeof(b->header), .data = &b->header,
	};
	b->buffer.n_metas = 1;
	b->buffer.metas = &b->meta;
	b->buffer.n_datas = 1;
	b->buffer.datas = &b->data;
}

static void test_publication(void *library, const char *plugin, bool rejecting)
{
	void (*control)(int, uint32_t *, uint32_t *);
	void *symbol = dlsym(library, "test_group_publication");
	struct spa_fgn_graph *graph = NULL;
	struct buffer input, first, last;
	struct spa_buffer *inputs[] = { &input.buffer, NULL, NULL, NULL };
	struct spa_buffer *outputs[] = { &last.buffer, &first.buffer };
	uint32_t calls, destroyed;
	char config[4096];
	float shifted[5] = { -1, 1, 2, 3, 4 };

	memcpy(&control, &symbol, sizeof(control));
	assert(control);
	assert(snprintf(config, sizeof(config),
		"{ execution-groups = true nodes = ["
		" { name = a plugin = \"%s\" label = scale-f32 config = { shape = [2 2] } props = { gain = 2 } }"
		" { name = internal plugin = \"%s\" label = %s config = { shape = [2 2] } props = { gain = 2 } }"
		" { name = b plugin = \"%s\" label = scale-f32 config = { shape = [2 2] } props = { gain = 2 } }"
		"] links = [ { output = \"a:out\" input = \"internal:in\" } { output = \"internal:out\" input = \"b:in\" } ]"
		" inputs = [ \"a:in\" \"a:coefficients\" \"internal:coefficients\" \"b:coefficients\" ] outputs = [ \"b:out\" \"a:out\" ] }",
		plugin, plugin, rejecting ? "reject-scale-f32" : "scale-f32", plugin) > 0);
	assert(spa_fgn_graph_new(config, &graph) == 0);
	assert(spa_fgn_graph_activate(graph) == 0);
	init_buffer(&input); init_buffer(&first); init_buffer(&last);
	input.data.data = shifted;
	input.data.maxsize = sizeof(shifted);
	input.chunk.offset = sizeof(float);
	input.header.seq = 86;
	if (rejecting) {
		control(0, &calls, &destroyed);
		assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
		assert(first.header.seq == 86 && last.header.seq == 86);
		control(SPA_FGN_SAMPLE_REJECTED, &calls, &destroyed);
		input.header.seq++;
		assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) ==
				SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED);
		assert(first.chunk.size == 0 && last.chunk.size == 0);
		assert(first.header.seq == 0 && last.header.seq == 0);
		control(0, &calls, &destroyed);
		input.header.seq++;
		assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == 0);
		assert(first.header.seq == 88 && last.header.seq == 88);
		assert(first.values[3] == 8 && last.values[3] == 32);
		spa_fgn_graph_free(graph);
		return;
	}
	control(0, &calls, &destroyed);
	assert(calls == 0 && destroyed == 0);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(first.header.seq == 86 && last.header.seq == 86);
	assert(first.values[3] == 8 && last.values[3] == 32);
	assert(first.chunk.size == sizeof(first.values) && last.chunk.size == sizeof(last.values));
	assert(shifted[0] == -1);

	/* Disjointness and extent checks precede the group callback. */
	last.data.data = first.values;
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == -EINVAL);
	last.data.data = last.values;
	last.data.maxsize--;
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == -ENOSPC);
	last.data.maxsize++;
	control(-EIO, &calls, &destroyed);
	assert(calls == 1 && destroyed == 0);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == -EIO);
	assert(first.chunk.size == 0 && last.chunk.size == 0);
	assert(spa_fgn_graph_reset(graph) == 0);
	control(99, &calls, &destroyed);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == -EPROTO);
	assert(first.chunk.size == 0 && last.chunk.size == 0);
	assert(spa_fgn_graph_reset(graph) == 0);
	/* Success leaves the intermediate private. A retry without a reset
	 * must initialize it and propagate this frame's data and Header. */
	control(0, &calls, &destroyed);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	control(SPA_FGN_GROUP_RETRY, &calls, &destroyed);
	assert(calls == 4);
	input.header.seq++;
	shifted[4] = 7;
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(first.values[3] == 14 && last.values[3] == 56);
	assert(first.header.seq == 87 && last.header.seq == 87);
	control(0, &calls, &destroyed);
	assert(calls == 5);
	/* Extra valid input bytes require full member validation. */
	input.chunk.offset = 0;
	input.chunk.size = sizeof(shifted);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(first.values[0] == -2 && last.values[0] == -8);
	control(0, &calls, &destroyed);
	assert(calls == 5);
	input.chunk.size = sizeof(input.values);
	/* Extra capacity must take the member path, even with valid data. */
	float roomy[5] = { 0, 0, 0, 0, -1 };
	last.data.data = roomy;
	last.data.maxsize = sizeof(roomy);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(roomy[0] == -8 && roomy[4] == -1);
	last.data.data = last.values;
	last.data.maxsize = sizeof(last.values);
	/* Opaque output records need member handling. Transport storage must
	 * survive a successful publication without being initialized or copied. */
	uint64_t extra = 42;
	struct spa_meta metas[] = { last.meta,
		{ .type = SPA_META_START_custom, .size = sizeof(extra), .data = &extra } };
	last.buffer.metas = metas;
	last.buffer.n_metas = SPA_N_ELEMENTS(metas);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(last.header.seq == 87 && last.values[0] == -8 && extra == 0);
	control(0, &calls, &destroyed);
	assert(calls == 5);
	metas[1].type = SPA_META_Busy;
	extra = 42;
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	assert(extra == 42 && last.header.seq == 87);
	control(0, &calls, &destroyed);
	assert(calls == 6);
	assert(spa_fgn_graph_deactivate(graph) == 0 && spa_fgn_graph_activate(graph) == 0);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) >= 0);
	/* An ordinary group cannot turn ENODATA into a sample rejection. */
	control(SPA_FGN_SAMPLE_REJECTED, &calls, &destroyed);
	assert(spa_fgn_graph_process(graph, inputs, 4, outputs, 2) == -ENODATA);
	assert(first.chunk.size == 0 && last.chunk.size == 0);
	spa_fgn_graph_free(graph);
	control(0, &calls, &destroyed);
	assert(calls == 8 && destroyed == 1);
}

static void test_feedback_input(struct spa_fgn_graph *graph)
{
	struct buffer input, feedback, out[3];
	struct spa_buffer *inputs[] = { &input.buffer, &feedback.buffer };
	struct spa_buffer *outputs[] = { &out[0].buffer, &out[1].buffer, &out[2].buffer };
	const uint32_t flags[] = { SPA_META_HEADER_FLAG_CORRUPTED, SPA_META_HEADER_FLAG_GAP,
		SPA_CHUNK_FLAG_CORRUPTED, SPA_CHUNK_FLAG_EMPTY };

	init_buffer(&input);
	init_buffer(&feedback);
	for (uint32_t i = 0; i < 3; i++)
		init_buffer(&out[i]);
	input.values[0] = 2.0f;
	feedback.values[0] = 1.0f;
	for (uint32_t sample = 0; sample < 2 * SPA_N_ELEMENTS(flags); sample++) {
		uint32_t i = sample % SPA_N_ELEMENTS(flags);
		input.chunk.size = sample < SPA_N_ELEMENTS(flags) ? sizeof(input.values) : 0;
		input.header.flags = i < 2 ? flags[i] : 0;
		input.chunk.flags = i >= 2 ? flags[i] : 0;
		int res = spa_fgn_graph_process(graph, inputs, 2, outputs, 3);
		assert(res >= 0 && (res & SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED));
		for (uint32_t j = 0; j < 3; j++)
			assert(out[j].chunk.size == 0);
	}
	input.chunk.flags = 0;
	input.header.flags = 0;
	assert(spa_fgn_graph_process(graph, inputs, 2, outputs, 3) == -EMSGSIZE);
	input.chunk.size = sizeof(input.values);
	input.header.flags = SPA_META_HEADER_FLAG_DISCONT;
	assert(spa_fgn_graph_process(graph, inputs, 2, outputs, 3) == 0);
	assert(out[0].chunk.size == sizeof(out[0].values));
	assert(out[0].values[0] == 12.0f);
}

int main(int argc, char **argv)
{
	void *library, *symbol;
	void (*reset)(int);
	const struct spa_fgn_group_node *(*snapshot)(uint32_t *, uint32_t *);
	char config[8192];
	uint8_t pod_data[1024];
	struct buffer input, output, parameter;
	struct spa_buffer *inputs[3], *outputs[1];
	struct spa_fgn_graph *graph = NULL;
	struct spa_pod *props;
	uint32_t count, calls;
	const struct spa_fgn_group_node *nodes;

	assert(argc == 4);
	assert((library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) != NULL);
	symbol = dlsym(library, "test_group_reset");
	memcpy(&reset, &symbol, sizeof(reset));
	symbol = dlsym(library, "test_group_snapshot");
	memcpy(&snapshot, &symbol, sizeof(snapshot));
	uint32_t (*interruptions)(void);
	symbol = dlsym(library, "test_group_interruptions");
	memcpy(&interruptions, &symbol, sizeof(interruptions));
	assert(reset && snapshot && interruptions);

	/* Opt-in, old library, atomic decline, acceptance and fatal prepare error. */
	for (int mode = 0; mode < 6; mode++) {
		const char *plugin = mode == 1 ? argv[2] : argv[1];
		struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_data, sizeof(pod_data));
		struct spa_pod_frame object, values;
		reset(mode == 2 ? -ENOTSUP : mode == 4 ? -EIO : 0);
		assert(snprintf(config, sizeof(config),
			"{ execution-groups = %s independent-inputs = %s nodes = ["
			" { type = ndarray name = a plugin = \"%s\" label = scale-f32 config = { shape = [2 2] } props = { gain = 2 } }"
			" { type = ndarray name = b plugin = \"%s\" label = scale-f32 config = { shape = [2 2] } props = { gain = 2 } }"
			"] links = [ { output = \"a:out\" input = \"b:in\" } ]"
			" inputs = [ \"a:in\" \"a:coefficients\" \"b:coefficients\" ] outputs = [ \"b:out\" ] }",
			mode == 0 ? "false" : "true", mode == 5 ? "true" : "false", plugin, plugin) > 0);
		int result = spa_fgn_graph_new(config, &graph);
		assert(result == 0);
		assert(spa_fgn_graph_activate(graph) == (mode == 4 ? -EIO : 0));
		nodes = snapshot(&count, &calls);
		assert(calls == (mode < 2 || mode == 5 ? 0 : 1));
		if (calls) {
			assert(count == 2);
			assert(strcmp(nodes[0].descriptor->name, "scale-f32") == 0);
			assert(nodes[0].n_inputs == 2 && nodes[0].n_outputs == 1);
			assert(nodes[0].inputs[0].node == UINT32_MAX);
			assert(nodes[0].inputs[1].flags == SPA_FGN_GROUP_INPUT_PARAMETER);
			assert(nodes[1].inputs[0].node == 0 && nodes[1].inputs[0].port == 0);
			assert(nodes[0].outputs[0] == 0);
			assert(nodes[1].outputs[0] == SPA_FGN_GROUP_OUTPUT_VISIBLE);
		}
		if (mode == 4) {
			spa_fgn_graph_free(graph);
			continue;
		}
		init_buffer(&input); init_buffer(&output); init_buffer(&parameter);
		for (uint32_t i = 0; i < 4; i++) {
			input.values[i] = i + 1;
			parameter.values[i] = 1;
		}
		input.header.seq = 37;
		inputs[0] = &input.buffer; inputs[1] = inputs[2] = NULL;
		outputs[0] = &output.buffer;
		assert(spa_fgn_graph_process(graph, inputs, 3, outputs, 1) >= 0);
		assert(output.header.seq == 37);
		assert(output.chunk.size == sizeof(output.values));
		for (uint32_t i = 0; i < 4; i++)
			assert(output.values[i] == input.values[i] * 4);
		spa_pod_builder_push_object(&builder, &object, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
		spa_pod_builder_prop(&builder, SPA_PROP_params, 0);
		spa_pod_builder_push_struct(&builder, &values);
		spa_pod_builder_add(&builder, SPA_POD_String("a:gain"), SPA_POD_Float(3.0f), 0);
		spa_pod_builder_pop(&builder, &values);
		props = spa_pod_builder_pop(&builder, &object);
		assert(spa_fgn_graph_set_props(graph, props) == (mode == 3 ? -EBUSY : 0));
		assert(spa_fgn_graph_update_parameter(graph, 1, &parameter.buffer) ==
				(mode == 3 ? -EBUSY : 0));
		if (mode == 3) {
			const struct spa_fgn_parameter_update update = {
				.input_port = 1, .buffer = &parameter.buffer,
			};
			assert(spa_fgn_graph_set_parameters(graph, &update, 1) == -EBUSY);
			assert(spa_fgn_graph_process(graph, inputs, 3, outputs, 1) == 0);
			for (uint32_t i = 0; i < 4; i++)
				assert(output.values[i] == input.values[i] * 4);
		}
		assert(spa_fgn_graph_deactivate(graph) == 0);
		assert(spa_fgn_graph_activate(graph) == 0);
		snapshot(&count, &calls);
		assert(calls == (mode < 2 || mode == 5 ? 0 : 1));
		spa_fgn_graph_free(graph);
	}
	/* Publication declines this pair. The member offer must retain the
	 * rejecting descriptor. A grouped parameter is frozen until teardown. */
	reset(0);
	assert(snprintf(config, sizeof(config),
		"{ execution-groups = true nodes = ["
		" { name = a plugin = \"%s\" label = scale-f32 props = { gain = 2 } }"
		" { name = b plugin = \"%s\" label = reject-scale-f32 props = { gain = 2 } }"
		"] links = [ { output = \"a:out\" input = \"b:in\" } ]"
		" inputs = [ \"a:in\" \"a:coefficients\" \"b:coefficients\" ] outputs = [ \"b:out\" ] }",
		argv[1], argv[1]) > 0);
	assert(spa_fgn_graph_new(config, &graph) == 0);
	assert(spa_fgn_graph_activate(graph) == 0);
	nodes = snapshot(&count, &calls);
	assert(calls == 1 && count == 2);
	assert(strcmp(nodes[1].descriptor->name, "reject-scale-f32") == 0);
	init_buffer(&parameter);
	assert(spa_fgn_graph_update_parameter(graph, 1, &parameter.buffer) == -EBUSY);
	spa_fgn_graph_free(graph);

	/* Explicit delayed edges use forward local ordinals; mixed consumers
	 * require both host feedback and visible payload publication. */
	for (int outside = 0; outside < 4; outside++) {
		reset(0);
		assert(snprintf(config, sizeof(config),
			"{ execution-groups = true nodes = ["
			" { name = a plugin = \"%s\" label = scale-f32 props = { gain = 2 } }"
			" { name = b plugin = \"%s\" label = scale-f32 props = { gain = 2 } }"
			" { name = c plugin = \"%s\" label = %s }"
			"] links = [ { output = \"a:out\" input = \"b:in\" } %s ]"
			" inputs = [ \"a:in\" %s ] outputs = [ \"b:out\" \"c:out\" ] }",
			argv[1], argv[1], outside == 3 ? argv[3] : argv[2],
			outside == 2 ? "defer-f32" : outside == 3 ? "reject-marker-f32" : "scale-f32",
			outside == 1 ? "{ output = \"b:out\" input = \"c:in\" }" : "",
			outside == 1 ? "" : "\"c:in\"") > 0);
		assert(spa_fgn_graph_new(config, &graph) == 0);
		assert(spa_fgn_graph_bind_feedback(graph, 0, 0) == 0);
		assert(spa_fgn_graph_bind_feedback(graph, 0, 0) == -EINVAL);
		assert(spa_fgn_graph_activate(graph) == 0);
		nodes = snapshot(&count, &calls);
		if (outside >= 2) {
			assert(calls == 0);
			spa_fgn_graph_free(graph);
			continue;
		}
		assert(count == 2 && calls == 1);
		assert(nodes[0].inputs[0].node == 1);
		assert(nodes[0].inputs[0].port == 0);
		assert(nodes[0].inputs[0].flags == SPA_FGN_GROUP_INPUT_FEEDBACK);
		assert(nodes[1].outputs[0] == (SPA_FGN_GROUP_OUTPUT_FEEDBACK |
				(outside ? SPA_FGN_GROUP_OUTPUT_VISIBLE : 0)));
		assert(spa_fgn_graph_bind_feedback(graph, 0, 0) == -EBUSY);
		spa_fgn_graph_free(graph);
	}
	/* A branched DAG can merge two earlier producers and close a delayed
	 * edge from its final output without splitting the execution group. */
	reset(0);
	assert(snprintf(config, sizeof(config),
		"{ execution-groups = true nodes = ["
		" { name = a plugin = \"%s\" label = gated-add-f32 }"
		" { name = b plugin = \"%s\" label = gated-add-f32 }"
		" { name = c plugin = \"%s\" label = gated-add-f32 }"
		" { name = d plugin = \"%s\" label = gated-add-f32 }"
		"] links = ["
		" { output = \"a:out\" input = \"b:in\" }"
		" { output = \"a:out\" input = \"b:feedback\" }"
		" { output = \"a:out\" input = \"c:in\" }"
		" { output = \"a:out\" input = \"c:feedback\" }"
		" { output = \"b:out\" input = \"d:in\" }"
		" { output = \"c:out\" input = \"d:feedback\" }"
		"] inputs = [ \"a:in\" \"a:feedback\" ]"
		" outputs = [ \"d:out\" \"b:out\" \"c:out\" ] }",
		argv[1], argv[1], argv[1], argv[1]) > 0);
	assert(spa_fgn_graph_new(config, &graph) == 0);
	assert(spa_fgn_graph_bind_feedback(graph, 1, 0) == 0);
	assert(spa_fgn_graph_activate(graph) == 0);
	nodes = snapshot(&count, &calls);
	assert(count == 4 && calls == 1);
	assert(nodes[0].inputs[0].node == UINT32_MAX);
	assert(nodes[0].inputs[1].node == 3 && nodes[0].inputs[1].port == 0);
	assert(nodes[0].inputs[1].flags == SPA_FGN_GROUP_INPUT_FEEDBACK);
	for (uint32_t i = 1; i < 3; i++) {
		assert(nodes[i].inputs[0].node == 0 && nodes[i].inputs[0].port == 0);
		assert(nodes[i].inputs[1].node == 0 && nodes[i].inputs[1].port == 0);
		assert(nodes[i].outputs[0] == SPA_FGN_GROUP_OUTPUT_VISIBLE);
	}
	assert(nodes[3].inputs[0].node == 1 && nodes[3].inputs[0].port == 0);
	assert(nodes[3].inputs[1].node == 2 && nodes[3].inputs[1].port == 0);
	assert(nodes[3].outputs[0] == SPA_FGN_GROUP_OUTPUT_FEEDBACK);
	test_feedback_input(graph);
	spa_fgn_graph_free(graph);
	/* A single conditional producer gates the complete suffix. A plugin
	 * decline must leave the ordinary schedule intact. */
	for (int mode = 0; mode < 4; mode++) {
		struct buffer delay;
		struct spa_buffer *ins[] = { &input.buffer, &delay.buffer };
		struct spa_buffer *outs[] = { &output.buffer };
		reset(mode == 1 ? -ENOTSUP : 0);
		assert(snprintf(config, sizeof(config),
			"{ execution-groups = true nodes = ["
			" { name = a plugin = \"%s\" label = aggregate-f32 }"
			" { name = b plugin = \"%s\" label = gated-add-f32 }"
			"] links = [ { output = \"a:out\" input = \"b:in\" } ]"
			" inputs = [ \"a:in\" \"b:feedback\" ] outputs = [ \"b:out\" ] }",
			argv[1], argv[1]) > 0);
		assert(spa_fgn_graph_new(config, &graph) == 0);
		if (mode == 3)
			assert(spa_fgn_graph_bind_private_feedback(graph, 1, 0) == 0);
		else if (mode != 2)
			assert(spa_fgn_graph_bind_feedback(graph, 1, 0) == 0);
		assert(spa_fgn_graph_activate(graph) == 0);
		nodes = snapshot(&count, &calls);
		assert(calls == (mode == 2 ? 0 : 1));
		if (calls) {
			assert(count == 2 && nodes[1].inputs[0].node == 0);
			assert(nodes[1].inputs[1].flags == SPA_FGN_GROUP_INPUT_FEEDBACK);
			assert(nodes[1].outputs[0] == (SPA_FGN_GROUP_OUTPUT_FEEDBACK |
					(mode == 3 ? 0 : SPA_FGN_GROUP_OUTPUT_VISIBLE)));
		}
		init_buffer(&input); init_buffer(&delay); init_buffer(&output);
		input.values[0] = 7;
		delay.values[0] = 2;
		for (int i = 0; i < 4; i++) {
			input.header.seq = i;
			input.header.flags = i % 2 ? SPA_META_HEADER_FLAG_MARKER : 0;
			assert(spa_fgn_graph_process(graph, ins, 2, outs, 1) >= 0);
			if (i % 2)
				assert(output.chunk.size == sizeof(output.values) &&
						output.values[0] == 9 && output.header.seq == (uint64_t)i);
			else
				assert(output.chunk.size == 0);
		}
		if (mode != 2) {
			assert(interruptions() == 0);
			input.header.flags = SPA_META_HEADER_FLAG_CORRUPTED;
			assert(spa_fgn_graph_process(graph, ins, 2, outs, 1) ==
					SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED);
			assert(interruptions() == 1 && output.chunk.size == 0);
			input.header.flags = SPA_META_HEADER_FLAG_MARKER;
			assert(spa_fgn_graph_process(graph, ins, 2, outs, 1) >= 0);
			assert(interruptions() == 1 && output.values[0] == 9 &&
					output.chunk.size == sizeof(output.values));
		}
		spa_fgn_graph_free(graph);
	}
	test_publication(library, argv[1], false);
	test_publication(library, argv[1], true);
	dlclose(library);
	return 0;
}
