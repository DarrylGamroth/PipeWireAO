/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_FILTER_GRAPH_NDARRAY_H
#define SPA_FILTER_GRAPH_NDARRAY_H

#include <stdint.h>

#include <spa/buffer/buffer.h>
#include <spa/filter-graph/ndarray-plugin.h>
#include <spa/pod/builder.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque synchronous ndarray filter graph. */
struct spa_fgn_graph;

/** Device extension for fixed complete frames inheriting the first data input metadata.
 * No host callback or fallback is permitted after device preparation.
 * Callback addresses and stream are borrowed until the host waits. */
typedef int (*spa_fgn_device_copy_t)(uint64_t, uint64_t, uint64_t, uint64_t);
struct spa_fgn_device_port {
	uint64_t address, bytes;
};
/* Device payloads are opaque. The original port descriptors are lent for
 * metadata only. Optional absent inputs have a zero address and size. */
struct spa_fgn_device_metadata {
	const struct spa_fgn_buffer *inputs;
	struct spa_fgn_buffer *outputs;
	uint32_t n_inputs, n_outputs;
};
#define SPA_FGN_DEVICE_DEFERRED 1
#define SPA_FGN_DEVICE_PRODUCED 2
struct spa_fgn_device {
	void *state;
	int (*submit)(void *state, uint64_t stream,
			const struct spa_fgn_device_port *inputs, uint32_t n_inputs,
			const struct spa_fgn_device_port *outputs, uint32_t n_outputs,
			struct spa_fgn_device_metadata *metadata, spa_fgn_device_copy_t copy);
	void (*destroy)(void *state);
	int (*reset)(void *state);
	void (*abandon)(void *state);
};
/* Preparation receives every declared port. Submission omits fixed parameters.
 * A rejection must leave all output spans and the previous state unchanged. */
typedef int (*spa_fgn_prepare_device_t)(const struct spa_fgn_group_node *,
		struct spa_fgn_device *);
int spa_fgn_graph_prepare_device(struct spa_fgn_graph *graph, void *data,
		int (*scratch)(void *, uint64_t, uint64_t *), spa_fgn_device_copy_t copy);
int spa_fgn_graph_process_device(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs, uint64_t stream);

/** Capabilities visible from one admitted node's public contract. */
enum spa_fgn_node_capability {
	SPA_FGN_NODE_CAPABILITY_NONE = 0,
	/** The descriptor exposes reset(); this is not a statefulness declaration. */
	SPA_FGN_NODE_CAPABILITY_RESETTABLE = (1u << 0),
	SPA_FGN_NODE_CAPABILITY_RUNTIME_PROPERTIES = (1u << 1),
	SPA_FGN_NODE_CAPABILITY_PARAMETER_INPUTS = (1u << 2),
	SPA_FGN_NODE_CAPABILITY_CONDITIONAL_OUTPUTS = (1u << 3),
	SPA_FGN_NODE_CAPABILITY_PROCESS_THREAD_PREPARATION = (1u << 4),
};

/** Immutable summary of one admitted graph. */
struct spa_fgn_graph_info {
	/** Caller sets this to sizeof(struct spa_fgn_graph_info). */
	uint32_t struct_size;
	uint32_t n_nodes;
	uint32_t n_links;
	uint32_t n_inputs;
	uint32_t n_outputs;
	uint32_t n_lanes;
	uint32_t executor_flags;
	uint32_t reserved;
	/** Payload storage allocated for every node output. */
	uint64_t allocated_output_buffer_bytes;
	/** Allocated output storage selected for internal graph processing. */
	uint64_t internal_output_buffer_bytes;
};

/** Immutable information about one node in resolved topological order. */
struct spa_fgn_node_info {
	/** Caller sets this to sizeof(struct spa_fgn_node_info). */
	uint32_t struct_size;
	uint32_t execution_index;
	uint32_t capabilities;         /**< enum spa_fgn_node_capability mask */
	uint32_t plugin_flags;         /**< enum spa_fgn_plugin_flag mask */
	const char *name;              /**< configured graph-local node name */
	const char *plugin_path;       /**< configured shared-library path */
	const char *plugin_name;       /**< plugin-family name */
	const char *descriptor_name;   /**< selected descriptor label */
	uint32_t n_inputs;
	uint32_t n_outputs;
	uint32_t n_properties;
	uint32_t reserved;
	uint64_t allocated_output_buffer_bytes;
	uint64_t internal_output_buffer_bytes;
};

/** Immutable information about one node port. */
struct spa_fgn_graph_port_info {
	/** Caller sets this to sizeof(struct spa_fgn_graph_port_info). */
	uint32_t struct_size;
	uint32_t execution_index;
	uint32_t direction;            /**< enum spa_direction */
	/** Direction-local position in the node's admitted port sequence. */
	uint32_t port_ordinal;
	const struct spa_fgn_port_info *info;
	const struct spa_fgn_format *format;
	uint64_t payload_bytes;
	/** Direction-local external graph port, or SPA_ID_INVALID. */
	uint32_t external_index;
	/** Source execution index for a linked input, or SPA_ID_INVALID. */
	uint32_t source_execution_index;
	/** Source output ordinal for a linked input, or SPA_ID_INVALID. */
	uint32_t source_port_ordinal;
	/** Number of linked inputs consuming this output; zero for an input. */
	uint32_t n_consumers;
	/** Graph-owned payload storage for this output; zero for an input. */
	uint64_t allocated_buffer_bytes;
	/** Storage used internally when this output is not externally supplied. */
	uint64_t internal_buffer_bytes;
	uint32_t reserved;
};

/** One admitted directed link, expressed in prepared execution coordinates. */
struct spa_fgn_link_info {
	/** Caller sets this to sizeof(struct spa_fgn_link_info). */
	uint32_t struct_size;
	uint32_t link_index;
	uint32_t output_execution_index;
	uint32_t output_port_ordinal;
	uint32_t input_execution_index;
	uint32_t input_port_ordinal;
	uint32_t reserved[2];
};

/**
 * Build a graph from a standard SPA JSON/config-syntax object.
 *
 * Every node uses `plugin` for a shared-library path and `label` for the
 * descriptor within that library. Nodes may contain a plugin-specific relaxed
 * SPA `config` object, which the host canonicalizes to standard JSON before
 * instance construction, and an initial runtime-only scalar `props` object.
 * An input or output may be an endpoint string or an object with `name` and
 * `endpoint` strings. Explicit names identify ports for external links.
 * The graph is acyclic. Linked ports have exactly matching formats, including
 * rates. Different external rates are admitted when a node explicitly
 * aggregates or otherwise conditionally publishes output. An optional
 * top-level `workers = { helpers = N }` object selects zero through 63
 * persistent polling helpers; omission selects the serial executor.
 * `execution-groups = true` enables optional same-library cold preparation;
 * omission leaves ordinary execution in place.
 * An independent-inputs graph can process any subset of its data inputs.
 * A link with retain=true supplies its last complete payload, initially zero,
 * when its source is silent. The receiving node runs only when at least one
 * of its retained links has a fresh payload. Retained links in one graph
 * converge on one node. Shared outputs carry their own acquisition identity
 * and sequence, with a reference timestamp from the triggering acquisition
 * when available. Independent branch outputs may opt in to camera timestamp
 * passthrough with `camera-reference-timestamp = true`.
 * A controller node may select an upstream measurement with
 * `measurement-source`. The required path must use current-cycle data.
 */
int spa_fgn_graph_new(const char *config, struct spa_fgn_graph **graph);
/** Opt in before activation. The graph owns the returned profiler buffer.
 * Register SPA_PROFILER_STAGE_WORDS with the filter to include callback
 * scheduling timestamps for invocations with a single identified input.
 * With PIPEWIREAO_PROFILE_STAGES=1 register SPA_PROFILER_STAGE_HISTOGRAM_WORDS
 * instead. The host times each successful CPU dispatch including calls
 * into filtergraph-rs. A fused dispatch has one elapsed duration.
 * PIPEWIREAO_TRACE_GPU=1 enables the optional synchronous CUDA timing
 * extension. Result tag 7 stores elapsed device ns in bits 8..63 of a
 * successful host record. Host timestamps remain CLOCK_MONOTONIC.
 * With CUDA timing, PIPEWIREAO_TRACE_GPU_EVERY=N samples all stages
 * together every N calls starting with the first (default 1).
 * PIPEWIREAO_TRACE_GPU_ASYNC=1 requires the plugin's take/read extension
 * and defers collection. A busy reader skips a sample without waiting.
 */
#define SPA_FGN_STAGE_TRACE_VERSION 1
int spa_fgn_graph_trace_stages(struct spa_fgn_graph *graph, const char *owner,
		uint64_t **words);
/* Roll back a failed attachment before activation. The buffer must have no readers. */
int spa_fgn_graph_discard_trace(struct spa_fgn_graph *graph);
bool spa_fgn_graph_has_independent_inputs(const struct spa_fgn_graph *graph);
void spa_fgn_graph_free(struct spa_fgn_graph *graph);

uint32_t spa_fgn_graph_get_n_inputs(const struct spa_fgn_graph *graph);
uint32_t spa_fgn_graph_get_n_outputs(const struct spa_fgn_graph *graph);

int spa_fgn_graph_get_port_format(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port,
		const struct spa_fgn_format **format);

/** Get borrowed configured-node and plugin-port information. */
int spa_fgn_graph_get_port_info(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port, const char **node_name,
		const struct spa_fgn_port_info **info);

/** Get the externally advertised name and underlying plugin port. Both are
 * borrowed until graph destruction. Names are unique within a direction. */
int spa_fgn_graph_get_external_port_info(const struct spa_fgn_graph *graph,
		enum spa_direction direction, uint32_t port, const char **name,
		const struct spa_fgn_port_info **info);

/**
 * Inspect immutable facts resolved during graph construction.
 *
 * These control-path calls do not allocate or invoke plugin callbacks. All
 * returned pointers are borrowed from graph or its plugin instances and remain
 * valid until spa_fgn_graph_free(). Node indices use resolved topological
 * execution order; port ordinals are local to one direction on that node.
 * Capabilities describe callbacks, properties, and ports that the host can
 * verify; they do not infer whether an algorithm has temporal state. Every
 * output structure must have struct_size initialized by the caller.
 */
int spa_fgn_graph_get_info(const struct spa_fgn_graph *graph,
		struct spa_fgn_graph_info *info);
int spa_fgn_graph_get_node_info(const struct spa_fgn_graph *graph,
		uint32_t execution_index, struct spa_fgn_node_info *info);
int spa_fgn_graph_get_node_port_info(const struct spa_fgn_graph *graph,
		uint32_t execution_index, enum spa_direction direction,
		uint32_t port_ordinal, struct spa_fgn_graph_port_info *info);
int spa_fgn_graph_get_link_info(const struct spa_fgn_graph *graph,
		uint32_t link_index, struct spa_fgn_link_info *info);

/** Build one namespaced SPA_PARAM_PropInfo object. */
int spa_fgn_graph_enum_prop_info(struct spa_fgn_graph *graph, uint32_t index,
		struct spa_pod_builder *builder, struct spa_pod **param);

/** Build the graph's namespaced SPA_PARAM_Props object. */
int spa_fgn_graph_get_props(struct spa_fgn_graph *graph,
		struct spa_pod_builder *builder, struct spa_pod **props);

/**
 * Failure-atomically prepare one namespaced SPA_PARAM_Props update.
 *
 * A non-empty successful transaction occupies one bounded pending slot. The
 * data-loop owner publishes all affected plugin instances at the beginning
 * of a later graph cycle. Returns -EBUSY until the pending or retired slot is
 * available. An empty update is a successful no-op.
 */
int spa_fgn_graph_set_props(struct spa_fgn_graph *graph,
		const struct spa_pod *props);

/**
 * Publish a pending Props transaction and return whether one was applied.
 * Call on the data loop or before activation while the graph is exclusively
 * owned by its constructing thread.
 */
bool spa_fgn_graph_apply_pending_properties(struct spa_fgn_graph *graph);

/**
 * Prepare and publish one sparse external ndarray parameter-port update.
 *
 * Call this from a serial control or worker context, never from the graph data
 * loop. The buffer is borrowed only for the duration of this call. A plugin
 * returns -EBUSY when its bounded prepared-state capacity is full.
 */
int spa_fgn_graph_update_parameter(struct spa_fgn_graph *graph,
		uint32_t input_port, struct spa_buffer *buffer);

/** One external parameter-port assignment in a graph transaction. */
struct spa_fgn_parameter_update {
	uint32_t input_port;
	uint32_t reserved;
	struct spa_buffer *buffer;
};

/**
 * Failure-atomically prepare one nonempty graph parameter transaction.
 *
 * External input ports are unique. Assignments for one node compose one
 * complete replacement plan. A successful transaction occupies one bounded
 * pending graph slot. At a later graph-cycle start, the data-loop owner first
 * publishes every affected node and then adopts all replacements before any
 * numerical process callback. Returns -EBUSY until the pending or retired
 * transaction can be reclaimed on the serial control path. The complete graph
 * transaction admits at most
 * SPA_FGN_MAX_PARAMETER_TRANSACTION_ASSIGNMENTS entries.
 */
int spa_fgn_graph_set_parameters(struct spa_fgn_graph *graph,
		const struct spa_fgn_parameter_update *updates,
		uint32_t n_updates);

/** Annotate a host-private one-cycle feedback binding before first activation.
 * The host remains responsible for supplying and committing delay buffers.
 * On synchronized graphs, a corrupt or empty chunk or a corrupt or gap
 * Header on an arriving data input rejects the sample before any node runs.
 * A discontinuity alone does not invalidate the current payload.
 */
int spa_fgn_graph_bind_feedback(struct spa_fgn_graph *graph,
		uint32_t input_port, uint32_t output_port);

/** As for spa_fgn_graph_bind_feedback(), but permit a complete progressive
 * group to maintain this delay itself. The host must still provide buffers
 * and commit them normally for ungrouped operation. It must not observe
 * these private payloads or change the delay independently of graph reset.
 */
int spa_fgn_graph_bind_private_feedback(struct spa_fgn_graph *graph,
		uint32_t input_port, uint32_t output_port);

/** With execution-groups=true, first activation adopts pending startup state
 * and prepares optional same-library execution groups before activating nodes.
 */
int spa_fgn_graph_activate(struct spa_fgn_graph *graph);

/**
 * Prepare the current thread as the graph's process coordinator.
 *
 * Call this on the exact thread that will subsequently call process(), after
 * activate() and before the first graph cycle. The call is a serialized
 * lifecycle operation and may allocate, block, compile, and touch pages.
 * Graphs whose plugins do not request preparation accept the call as a no-op.
 */
int spa_fgn_graph_prepare_process_thread(struct spa_fgn_graph *graph);

int spa_fgn_graph_deactivate(struct spa_fgn_graph *graph);
int spa_fgn_graph_reset(struct spa_fgn_graph *graph);

/** Opt in after whole-graph activation, before enabling the data loop. */
int spa_fgn_graph_enable_async(struct spa_fgn_graph *graph, int fd);
/** On readiness, complete the outstanding sample. The host retains all
 * admitted output buffers until completion or irrevocable cancellation.
 * With accept=false no output storage is accessed. */
int spa_fgn_graph_complete(struct spa_fgn_graph *graph, bool accept);

/** Nonnegative graph-process result flags. */
enum spa_fgn_process_result {
	SPA_FGN_PROCESS_RESULT_NONE = 0,
	/** At least one externally visible property value changed. */
	SPA_FGN_PROCESS_RESULT_PROPS_CHANGED = (1u << 0),
	/** The graph or a plugin rejected the sample. Synchronized graphs publish nothing. */
	SPA_FGN_PROCESS_RESULT_SAMPLE_REJECTED = (1u << 1),
	/** Input staging finished. Wait for readiness before committing outputs. */
	SPA_FGN_PROCESS_RESULT_PENDING = (1u << 2),
};

/**
 * Process one graph cycle. With asynchronous execution enabled, PENDING
 * releases the input loan. Retain all output buffers until graph_complete,
 * or discard on removal. Only a successful completion permits publication.
 *
 * Returns a negative errno-style error or a mask of enum
 * spa_fgn_process_result. An inputs or outputs array may be NULL exactly when
 * its corresponding count is zero. A successful external output has its exact
 * completed size; an output downstream of a deferred conditional output has
 * size zero and must not be published by the caller. The caller may retain
 * that unpublished output buffer for a later graph cycle. A rejected sample
 * clears all external output sizes, and the caller may reuse those output
 * buffers on the next cycle. Rejection and processing errors leave state
 * already changed by callbacks or cycle-start publication in place.
 */
int spa_fgn_graph_process(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs);

/** Also reject gaps and corrupted transport samples on synchronized graphs
 * without feedback. The host may omit loading these payloads. */
int spa_fgn_graph_process_checked(struct spa_fgn_graph *graph,
		struct spa_buffer *const inputs[], uint32_t n_inputs,
		struct spa_buffer *const outputs[], uint32_t n_outputs);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SPA_FILTER_GRAPH_NDARRAY_H */
