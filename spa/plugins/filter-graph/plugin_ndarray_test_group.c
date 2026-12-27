/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

/* Preserve the ordinary implementation to test the optional host contract. */
#define SPA_FGN_TEST_GROUP
#include "plugin_ndarray_example.c"

static uint32_t interruptions;

static void interrupt_readout(void *instance SPA_UNUSED)
{
	interruptions++;
}

SPA_EXPORT
uint32_t test_group_interruptions(void)
{
	return interruptions;
}

static int group_result;
static uint32_t group_calls, group_count;
static struct spa_fgn_group_node group_nodes[8];
static struct spa_fgn_group_input group_inputs[8][8];
static uint32_t group_outputs[8][8];

SPA_EXPORT
void test_group_reset(int result)
{
	interruptions = 0;
	aggregate_descriptor = conditional_descriptors[1];
	aggregate_descriptor.struct_size = sizeof(aggregate_descriptor);
	aggregate_descriptor.sample_rejected = interrupt_readout;
	rejecting_descriptor = descriptor;
	rejecting_descriptor.name = "reject-scale-f32";
	rejecting_descriptor.process_flags = SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION;
	group_result = result;
	group_calls = group_count = 0;
}

SPA_EXPORT
const struct spa_fgn_group_node *test_group_snapshot(uint32_t *count, uint32_t *calls)
{
	*count = group_count;
	*calls = group_calls;
	return group_nodes;
}

static int prepare_members(const struct spa_fgn_group_node *nodes, uint32_t n)
{
	group_calls++;
	if (n > SPA_N_ELEMENTS(group_nodes))
		return -E2BIG;
	for (uint32_t i = 0; i < n; i++) {
		if (nodes[i].descriptor != &descriptor && nodes[i].descriptor != &gated_descriptor &&
		    nodes[i].descriptor != &rejecting_descriptor &&
		    nodes[i].descriptor != &aggregate_descriptor)
			return -ENOTSUP;
		if (nodes[i].n_inputs > 8 || nodes[i].n_outputs > 8)
			return -E2BIG;
		group_nodes[i] = nodes[i];
		memcpy(group_inputs[i], nodes[i].inputs,
				nodes[i].n_inputs * sizeof(group_inputs[i][0]));
		memcpy(group_outputs[i], nodes[i].outputs,
				nodes[i].n_outputs * sizeof(group_outputs[i][0]));
		group_nodes[i].inputs = group_inputs[i];
		group_nodes[i].outputs = group_outputs[i];
		/* Startup property publication precedes group preparation. */
		if (nodes[i].descriptor == &descriptor &&
		    state_gain(atomic_load(&((struct instance *)nodes[i].instance)->requested_state)) != 2.0f)
			return -EINVAL;
	}
	group_count = n;
	return group_result;
}

static int publication_result;
static uint32_t published, destroyed;

SPA_EXPORT
void test_group_publication(int result, uint32_t *calls, uint32_t *clears)
{
	publication_result = result;
	*calls = published;
	*clears = destroyed;
}

static int publish_pair(void *data, const void *input, size_t size,
		const struct spa_fgn_group_output *outputs, uint32_t count)
{
	if (data != &published || count != 2 || size != 4 * sizeof(float) ||
	    outputs[0].size != size || outputs[1].size != size)
		return -EINVAL;
	published++;
	if (publication_result == SPA_FGN_GROUP_RETRY ||
	    publication_result == SPA_FGN_SAMPLE_REJECTED)
		return publication_result;
	for (uint32_t i = 0; i < 4; i++) {
		((float *)outputs[0].data)[i] = ((const float *)input)[i] * 2;
		if (publication_result != 0)
			return publication_result;
		((float *)outputs[1].data)[i] = ((const float *)input)[i] * 8;
	}
	return 0;
}

static void destroy_pair(void *data)
{
	if (data == &published)
		destroyed++;
}

SPA_EXPORT
int spa_fgn_prepare_group(const struct spa_fgn_group_node *nodes, uint32_t count,
		struct spa_fgn_group_execution *execution)
{
	if (execution == NULL)
		return prepare_members(nodes, count);
	if (count != 3 || nodes[0].descriptor != &descriptor ||
	    (nodes[1].descriptor != &descriptor && nodes[1].descriptor != &rejecting_descriptor) ||
	    nodes[2].descriptor != &descriptor || nodes[1].outputs[0] != 0 ||
	    nodes[0].outputs[0] != SPA_FGN_GROUP_OUTPUT_VISIBLE ||
	    nodes[2].outputs[0] != SPA_FGN_GROUP_OUTPUT_VISIBLE)
		return -ENOTSUP;
	*execution = (struct spa_fgn_group_execution) {
		.data = &published, .process = publish_pair, .destroy = destroy_pair,
	};
	return 0;
}

SPA_EXPORT
int spa_fgn_prepare_progressive_group(const struct spa_fgn_group_node *nodes,
		uint32_t count, struct spa_fgn_group_execution *execution)
{
	if (execution || !count || nodes[0].descriptor != &aggregate_descriptor)
		return -EINVAL;
	return prepare_members(nodes, count);
}

#include <spa/filter-graph/filter-graph-ndarray.h>

/* CPU driver double. The second frame rejects before any device write. */
static int device_submit(void *state, uint64_t stream,
		const struct spa_fgn_device_port *inputs, uint32_t n_inputs,
		const struct spa_fgn_device_port *outputs, uint32_t n_outputs,
		struct spa_fgn_device_metadata *metadata, spa_fgn_device_copy_t copy)
{
	if (!state || n_inputs != 1 || n_outputs != 1 || metadata->n_inputs != 2 ||
	    metadata->inputs[1].buffer || inputs[0].bytes != 16 || outputs[0].bytes != 16)
		return -EINVAL;
	struct spa_meta_header *h = spa_buffer_find_meta_data(metadata->inputs[0].buffer,
			SPA_META_Header, sizeof(*h));
	if (!h)
		return -EINVAL;
	if (h->seq == 2)
		return SPA_FGN_SAMPLE_REJECTED;
	return copy(stream, outputs[0].address, inputs[0].address, 16);
}

SPA_EXPORT
int spa_fgn_prepare_device_v2(const struct spa_fgn_group_node *node, struct spa_fgn_device *device)
{
	if (node->descriptor != &rejecting_descriptor || node->n_inputs != 2 ||
	    node->inputs[1].flags != SPA_FGN_GROUP_INPUT_PARAMETER)
		return -ENOTSUP;
	*device = (struct spa_fgn_device){ .state = node->instance, .submit = device_submit };
	return 0;
}
