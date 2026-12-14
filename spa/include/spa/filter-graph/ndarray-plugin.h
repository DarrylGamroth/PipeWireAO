/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_FILTER_GRAPH_NDARRAY_PLUGIN_H
#define SPA_FILTER_GRAPH_NDARRAY_PLUGIN_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <spa/buffer/buffer.h>
#include <spa/filter-graph/ndarray-executor.h>
#include <spa/param/format.h>
#include <spa/param/ndarray.h>
#include <spa/utils/defs.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \addtogroup spa_filter_graph
 * \{
 */

/** Version of the C ABI exported by ndarray plugin libraries. */
#define SPA_FGN_PLUGIN_ABI_VERSION 8u
#define SPA_FGN_MEASUREMENT_SOURCE_SUPPORTED 1
#define SPA_FGN_MAX_METAS 64u
#define SPA_FGN_MAX_META_BYTES 4096u
#define SPA_FGN_MAX_PARAMETER_TRANSACTION_ASSIGNMENTS 4096u

/** Symbol exported by an ndarray plugin library. */
#define SPA_FGN_PLUGIN_ENTRY_NAME "spa_filter_graph_ndarray_plugin_get_interface"

/** Optional cold, synchronous execution-group extension; ABI 8 is unchanged. */
#define SPA_FGN_PREPARE_GROUP_NAME "spa_fgn_prepare_group"
/* Optional member-only entry point with the spa_fgn_prepare_group_func
 * signature. The host offers a complete graph with one conditional root.
 * Every suffix member depends on its terminal publication. The plugin must
 * decline unless the root produces all linked outputs together. Member
 * readiness, metadata, chunk sizes, rejection and reset remain mandatory.
 * FEEDBACK without VISIBLE may keep the one-sample delay privately. In
 * that case neither member may read host delay values, including on retry.
 * Defer and rejection must leave that delay unchanged. */
#define SPA_FGN_PREPARE_PROGRESSIVE_GROUP_NAME "spa_fgn_prepare_progressive_group"
#define SPA_FGN_GROUP_ENABLE_ASYNC_NAME "spa_fgn_group_enable_async"
#define SPA_FGN_GROUP_INPUT_FEEDBACK (1u << 0)
#define SPA_FGN_GROUP_INPUT_PARAMETER (1u << 1)
#define SPA_FGN_GROUP_OUTPUT_VISIBLE (1u << 0)
#define SPA_FGN_GROUP_OUTPUT_FEEDBACK (1u << 1)

struct spa_fgn_group_input {
	uint32_t node; /**< group-local producer ordinal, or UINT32_MAX outside */
	uint32_t port; /**< producer OUTPUT ordinal, UINT32_MAX when unknown */
	uint32_t flags;
};

struct spa_fgn_group_node {
	const struct spa_fgn_descriptor *descriptor; /**< owner of this instance */
	void *instance;
	const struct spa_fgn_group_input *inputs; /**< INPUT ordinal order */
	uint32_t n_inputs;
	const uint32_t *outputs; /**< flags in OUTPUT ordinal order */
	uint32_t n_outputs;
};

#define SPA_FGN_GROUP_RETRY 1

struct spa_fgn_group_output {
	void *data;
	size_t size;
};

/**
 * The host lends aligned, disjoint payloads at their chunk offsets. The input
 * is the single non-parameter, non-feedback graph input. Outputs are all
 * VISIBLE or FEEDBACK ports in node and output ordinal order. A port with
 * both flags appears once. Sizes are exact format extents in bytes.
 *
 * Zero commits all payloads. The host owns metadata and chunk publication.
 * SPA_FGN_GROUP_RETRY requests ordinary callbacks on this same frame, with
 * no committed state or output. Negative errors fail the entire frame.
 * destroy runs quiescently before any instance cleanup.
 */
struct spa_fgn_group_execution {
	void *data;
	int (*process)(void *data, const void *input, size_t size,
			const struct spa_fgn_group_output *outputs, uint32_t n_outputs);
	void (*destroy)(void *data);
};

/** Optional completion interface for a whole-graph execution. Called
 * quiescently after admission. The host owns the nonblocking eventfd until
 * destroy returns. Submit copies input before return and signals once after
 * completion, including failure. Complete is serialized with submit and
 * called exactly once per signal. On discard pass NULL, 0, false. Only
 * a successful accepted result advances state. No asynchronous retry may
 * run member callbacks on borrowed inputs. Reset requires an idle worker. */
struct spa_fgn_group_async {
	int (*submit)(void *data, const void *input, size_t bytes);
	int (*complete)(void *data, const struct spa_fgn_group_output *outputs,
			uint32_t count, bool accept);
	int (*reset)(void *data);
};
typedef int (*spa_fgn_group_enable_async_func)(void *data, int fd,
		struct spa_fgn_group_async *ops);

/**
 * An optional library symbol with this signature prepares nodes in processing
 * order. All arguments are borrowed for the call. Zero accepts the entire
 * group; -ENOTSUP declines without installing state. Any other error aborts
 * activation. Every failure MUST leave all instances ungrouped.
 *
 * A symbol lookup may also find a dependency. The plugin MUST check that
 * every descriptor belongs to its registry before accessing its instances.
 * Preparation runs quiescently, after startup properties and parameters
 * are published and their available adoption hooks run, before activation.
 * Legacy plugins without an adoption hook MUST adopt their own committed
 * replacements before capturing group state. Ordinary callbacks and cleanup
 * remain in force. The plugin owns group lifetime through instance cleanup.
 * It MUST preserve per-node chunk, metadata, readiness and error behavior,
 * including metadata on outputs whose payload remains private to the group.
 * Output VISIBLE requires host-readable payload; FEEDBACK requires payload
 * for the host's explicit one-cycle delay, even without VISIBLE. Feedback
 * input edges may refer forward in processing order. Accepted groups cannot
 * receive property or parameter updates until graph reconstruction.
 *
 * A non-NULL execution offers whole-graph publication. On success fill the
 * execution table and guarantee the current input facts on all outputs,
 * no process-time property revisions and equivalent private feedback state.
 * The host checks layouts before process and may use member callbacks on
 * any frame. Both paths must share state, reset and error handling. Decline
 * if a member requires a slot for an absent optional native fact.
 * With NULL execution the host offers grouped member callbacks only. It
 * can make this offer after a publication offer returns -ENOTSUP.
 *
 * A sample-rejecting descriptor is only offered in a complete graph.
 * On SPA_FGN_SAMPLE_REJECTED preserve rejection notifications and do not
 * advance private feedback. The host withdraws outputs and skips feedback.
 * Member callbacks preserve earlier nodes' ordinary local state commits.
 * Other process errors in a private feedback
 * group require resetting every node and host feedback bridge. Activation
 * and reset must keep group caches consistent with ordinary nodes.
 */
typedef int (*spa_fgn_prepare_group_func)(const struct spa_fgn_group_node *nodes,
		uint32_t n_nodes, struct spa_fgn_group_execution *execution);

/** Maximum UTF-8 byte length of a descriptor, port, or property local name. */
#define SPA_FGN_LOCAL_NAME_MAX 255u

/** Shared-library lifetime requested by a plugin registry. */
enum spa_fgn_plugin_flag {
	SPA_FGN_PLUGIN_FLAG_NONE = 0,
	/**
	 * Keep the library mapped until process termination.
	 *
	 * This supports language runtimes whose immutable descriptor registry has
	 * process lifetime and cannot be destroyed safely by dlclose(). The plugin
	 * MUST bound retained state per mapped library rather than per instance.
	 */
	SPA_FGN_PLUGIN_FLAG_RETAIN_LIBRARY = (1u << 0),
};

/** Optional process semantics advertised by a plugin descriptor. */
enum spa_fgn_process_flag {
	SPA_FGN_PROCESS_FLAG_NONE = 0,
	SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION = (1u << 0),
};

/** Node process() result for explicit whole-sample rejection with the flag set. */
#define SPA_FGN_SAMPLE_REJECTED (-ENODATA)

/** Descriptor flags for a plugin port. */
enum spa_fgn_port_flag {
	SPA_FGN_PORT_FLAG_NONE = 0,
	SPA_FGN_PORT_FLAG_OPTIONAL = (1u << 0),
	/** Sparse, retained plugin state supplied outside the data-loop process. */
	SPA_FGN_PORT_FLAG_PARAMETER = (1u << 1),
	/**
	 * An output may intentionally produce no artifact in one process call.
	 *
	 * The plugin leaves the output chunk size zero for that call. The graph
	 * skips consumers whose required input is absent and propagates absence to
	 * their outputs without invoking them. A later call may complete the
	 * output using the same unpublished caller-owned buffer.
	 */
	SPA_FGN_PORT_FLAG_CONDITIONAL = (1u << 2),
};

/**
 * One exact packed ndarray format.
 *
 * All pointed-to data is owned by the plugin and remains valid for the
 * lifetime of the plugin instance. Integer fields are used instead of C
 * enum fields to make the ABI straightforward to implement in Rust.
 */
struct spa_fgn_format {
	uint32_t element_type;       /**< one of enum spa_element_type */
	uint32_t layout;             /**< one of enum spa_ndarray_layout */
	uint32_t rate_num;           /**< zero with rate_denom zero when absent */
	uint32_t rate_denom;
	uint32_t n_dimensions;
	const uint32_t *shape;
	const char *schema;          /**< optional semantic schema */
};

/** Static description of one plugin port. */
struct spa_fgn_port_info {
	uint32_t struct_size;
	uint32_t index;
	uint32_t direction;          /**< one of enum spa_direction */
	uint32_t flags;              /**< a mask of enum spa_fgn_port_flag */
	/** Non-empty; at most SPA_FGN_LOCAL_NAME_MAX bytes. */
	const char *name;
	uint32_t n_metas;            /**< additional immutable layouts, excluding Header */
	uint32_t propagation;        /**< enum spa_meta_propagation */
	const struct spa_meta_requirement *metas;
};

/**
 * Property flags.
 *
 * Every descriptor sets exactly one of READONLY, RUNTIME, CONSTRUCTION, or
 * GRAPH_REBUILD. RANGE and CHOICES are mutually exclusive value constraints.
 */
enum spa_fgn_property_flag {
	SPA_FGN_PROPERTY_FLAG_NONE = 0,
	/** The property is reported but cannot be assigned. */
	SPA_FGN_PROPERTY_FLAG_READONLY = (1u << 0),
	SPA_FGN_PROPERTY_FLAG_RANGE = (1u << 1),
	/** The property can be adopted at a process boundary. */
	SPA_FGN_PROPERTY_FLAG_RUNTIME = (1u << 2),
	/** The property is accepted only during instance construction. */
	SPA_FGN_PROPERTY_FLAG_CONSTRUCTION = (1u << 3),
	/** Changing the property requires graph reconstruction. */
	SPA_FGN_PROPERTY_FLAG_GRAPH_REBUILD = (1u << 4),
	SPA_FGN_PROPERTY_FLAG_CHOICES = (1u << 5),
};

/**
 * A scalar property value.
 *
 * type is one of SPA_TYPE_Bool, SPA_TYPE_Int, SPA_TYPE_Long, SPA_TYPE_Float,
 * SPA_TYPE_Double, SPA_TYPE_Id, or SPA_TYPE_String. An input string passed to
 * prepare_props() is borrowed only for that call. A string returned by
 * get_prop() remains valid through callback return and the host's immediate
 * copy into a POD.
 */
struct spa_fgn_value {
	uint32_t type;
	uint32_t reserved;
	union {
		int32_t boolean;
		int32_t integer;
		int64_t long_integer;
		float float_value;
		double double_value;
		uint32_t id;
		const char *string;
	} value;
};

/** One admitted value and label for an enumerated scalar property. */
struct spa_fgn_property_choice {
	uint32_t struct_size;
	uint32_t reserved;
	struct spa_fgn_value value;
	const char *name;
	const char *description;
};

/** Description of one instance property. */
struct spa_fgn_property_info {
	uint32_t struct_size;
	uint32_t id;
	uint32_t flags;              /**< a mask of enum spa_fgn_property_flag */
	uint32_t reserved;
	/** Non-empty; at most SPA_FGN_LOCAL_NAME_MAX bytes. */
	const char *name;
	const char *description;
	const char *unit;             /**< non-empty canonical unit; "1" is dimensionless */
	struct spa_fgn_value default_value;
	struct spa_fgn_value minimum;
	struct spa_fgn_value maximum;
	uint32_t n_choices;
	uint32_t choices_reserved;
	const struct spa_fgn_property_choice *choices;
};

/** Static-initializer helpers for declarative C property tables. */
#define SPA_FGN_VALUE_NONE_INIT						\
	{ 0 }
#define SPA_FGN_VALUE_BOOL_INIT(value_)					\
	{ .type = SPA_TYPE_Bool, .value.boolean = (value_) }
#define SPA_FGN_VALUE_INT_INIT(value_)					\
	{ .type = SPA_TYPE_Int, .value.integer = (value_) }
#define SPA_FGN_VALUE_LONG_INIT(value_)					\
	{ .type = SPA_TYPE_Long, .value.long_integer = (value_) }
#define SPA_FGN_VALUE_FLOAT_INIT(value_)					\
	{ .type = SPA_TYPE_Float, .value.float_value = (value_) }
#define SPA_FGN_VALUE_DOUBLE_INIT(value_)					\
	{ .type = SPA_TYPE_Double, .value.double_value = (value_) }
#define SPA_FGN_VALUE_ID_INIT(value_)					\
	{ .type = SPA_TYPE_Id, .value.id = (value_) }
#define SPA_FGN_VALUE_STRING_INIT(value_)					\
	{ .type = SPA_TYPE_String, .value.string = (value_) }

#define SPA_FGN_PROPERTY_INFO_INIT(id_, flags_, name_, description_, unit_, \
		default_, minimum_, maximum_, n_choices_, choices_)		\
	{									\
		.struct_size = sizeof(struct spa_fgn_property_info),		\
		.id = (id_),							\
		.flags = (flags_),						\
		.name = (name_),						\
		.description = (description_),					\
		.unit = (unit_),						\
		.default_value = default_,					\
		.minimum = minimum_,						\
		.maximum = maximum_,						\
		.n_choices = (n_choices_),					\
		.choices = (choices_),						\
	}

/** Enumerate one descriptor from a static C property table. */
static inline int spa_fgn_enum_prop_info_table(
		const struct spa_fgn_property_info *properties,
		uint32_t n_properties, uint32_t index,
		struct spa_fgn_property_info *info)
{
	if (info == NULL || (n_properties > 0 && properties == NULL))
		return -EINVAL;
	if (index >= n_properties)
		return 0;
	*info = properties[index];
	return 1;
}

/** One property assignment in a transaction. */
struct spa_fgn_property {
	uint32_t id;
	uint32_t reserved;
	struct spa_fgn_value value;
};

/** Buffer and negotiated format supplied to a plugin-instance callback. */
struct spa_fgn_buffer {
	struct spa_buffer *buffer;
	const struct spa_fgn_format *format;
};

/** One sparse parameter assignment in a local prepared-plan transaction. */
struct spa_fgn_parameter {
	uint32_t port;
	uint32_t reserved;
	struct spa_fgn_buffer buffer;
};

struct spa_fgn_descriptor;

/**
 * Descriptor for one ndarray filter-graph plugin.
 *
 * Descriptors and port arrays have static shared-library lifetime. Formats,
 * shapes, property descriptors, choices, and descriptor strings returned for
 * an instance remain valid until cleanup. Instances and every object reachable
 * through them are owned by the plugin.
 *
 * instantiate(), admission enumeration, activate(), deactivate(), reset(), and
 * cleanup() are serial and do not overlap process(). Control callbacks are
 * serial with one another but get_prop(), prepare_props(), discard_props(), and
 * parameter preparation or discard may overlap process(). A legacy
 * commit_parameter() may run on that serial owner and overlap process(); a
 * graph-transaction commit and adopt_parameters() run on the data-loop owner
 * before any node process callback in that cycle. The host never locks
 * process(); plugins use an explicit lock-free publication protocol for shared
 * state.
 */
struct spa_fgn_descriptor {
	uint32_t struct_size;
	uint32_t version;
	/** Non-empty; at most SPA_FGN_LOCAL_NAME_MAX bytes. */
	const char *name;
	uint32_t n_ports;
	const struct spa_fgn_port_info *ports;

	/**
	 * Construct an instance from one standard JSON object.
	 *
	 * The graph host canonicalizes PipeWire's relaxed SPA syntax before this
	 * callback. The string is borrowed for this call only. The immutable
	 * executor interface and its data remain valid through cleanup; an instance
	 * may retain that pointer but invokes it only from process() or
	 * prepare_process_thread().
	 */
	int (*instantiate)(const struct spa_fgn_descriptor *descriptor,
			const char *config,
			const struct spa_fgn_executor *executor, void **instance);
	void (*cleanup)(void *instance);

	int (*get_port_format)(void *instance, uint32_t port,
			const struct spa_fgn_format **format);

	int (*enum_prop_info)(void *instance, uint32_t index,
			struct spa_fgn_property_info *info);
	int (*get_prop)(void *instance, uint32_t id,
			struct spa_fgn_value *value);
	/**
	 * Return a monotonic sequence revision for externally visible values.
	 *
	 * Stable snapshots use even revisions. The value remains odd while one or
	 * more writers change property-visible state and advances to a greater even
	 * value only after the final writer completes. The graph retries a control
	 * snapshot that sees an odd or changed revision and reports process-time
	 * changes to its caller.
	 * The callback satisfies the same real-time restrictions as process().
	 */
	uint64_t (*get_prop_revision)(void *instance);

	/**
	 * Prepare and validate a complete local transaction off the data loop.
	 *
	 * Property values and strings are borrowed only for this call. The returned
	 * object is self-contained and owned by the plugin.
	 */
	int (*prepare_props)(void *instance, const struct spa_fgn_property *props,
			uint32_t n_props, void **prepared);
	/**
	 * Publish a previously prepared transaction at graph-cycle start.
	 *
	 * This callback consumes prepared and cannot fail, allocate, block, destroy
	 * retired state, or unwind.
	 */
	void (*commit_props)(void *instance, void *prepared);
	/** Consume an unpublished prepared transaction on the control path. */
	void (*discard_props)(void *instance, void *prepared);

	/**
	 * Prepare one sparse ndarray parameter update off the data loop.
	 *
	 * The input buffer is borrowed only for this call. Implementations copy or
	 * compile everything needed by process() into bounded plugin-owned state.
	 * Returning -EBUSY applies back pressure when no inactive state slot is
	 * available.
	 */
	int (*prepare_parameter)(void *instance, uint32_t port,
			const struct spa_fgn_buffer *buffer, void **prepared);
	/** Publish a prepared parameter update. This callback cannot fail. */
	void (*commit_parameter)(void *instance, void *prepared);
	/** Release a parameter update that will not be committed. */
	void (*discard_parameter)(void *instance, void *prepared);
	/**
	 * Failure-atomically prepare one nonempty local parameter transaction.
	 *
	 * Ports are unique parameter inputs on this instance. Buffers and formats
	 * are borrowed only for this call. The returned token represents one
	 * complete replacement and is consumed by commit_parameter() or
	 * discard_parameter().
	 */
	int (*prepare_parameters)(void *instance,
			const struct spa_fgn_parameter *parameters,
			uint32_t n_parameters, void **prepared);
	/**
	 * Adopt every completely published parameter replacement at graph-cycle
	 * start. This callback cannot fail, allocate, block, destroy retired state,
	 * or unwind.
	 */
	void (*adopt_parameters)(void *instance);

	int (*activate)(void *instance);
	int (*deactivate)(void *instance);
	int (*reset)(void *instance);

	/**
	 * Process one complete buffer on every connected input port.
	 *
	 * This callback runs on the graph data loop. It must not allocate, call a
	 * blocking primitive, unwind across the ABI, or retain a buffer after
	 * returning. It may synchronously poll only through the supplied bounded
	 * host executor. Input buffers
	 * and their fact metadata are read-only, including when one output fans out to
	 * multiple consumers. Busy and SyncTimeline retain upstream transport ownership;
	 * plugins must not copy or clear them as facts. Input and output buffer descriptors, chunks,
	 * metadata, and data regions do not overlap. Each buffer has exactly one
	 * data plane and at most SPA_FGN_MAX_METAS entries containing at most
	 * SPA_FGN_MAX_META_BYTES in total. A plugin instance writes at the supplied
	 * output chunk offset, preserves that offset, and sets the completed size
	 * only after successful processing. It leaves the completed size zero on
	 * failure. An output declared with SPA_FGN_PORT_FLAG_CONDITIONAL may also
	 * leave its completed size zero on success to defer publication. A
	 * non-conditional output must be complete on success.
	 * With SPA_FGN_PROCESS_FLAG_SAMPLE_REJECTION set, the callback may return
	 * SPA_FGN_SAMPLE_REJECTED to discard the entire graph sample. It must
	 * preserve all output offsets and leave all completed sizes zero. The
	 * graph skips all remaining nodes and clears every external output size
	 * for a synchronized graph. An independent graph skips affected consumers
	 * and can still publish completed outputs from other arrivals.
	 * Parameter-port entries are present in the input
	 * array with a NULL buffer; process() uses the plugin-owned active state
	 * previously published by commit_parameter().
	 * The inputs or outputs array may be NULL exactly when its count is zero.
	 *
	 * The graph host validates these structural, extent, alignment, and aliasing
	 * conditions before entering a plugin. A direct C caller that bypasses the
	 * graph host must provide accessible, correctly aligned outer arrays and
	 * nested pointers satisfying the same contract; an arbitrary inaccessible
	 * pointer cannot be validated portably by the callee.
	 */
	int (*process)(void *instance,
			const struct spa_fgn_buffer *inputs, uint32_t n_inputs,
			struct spa_fgn_buffer *outputs, uint32_t n_outputs);

	/**
	 * Prepare the exact coordinator thread that will call process().
	 *
	 * This optional callback runs once after activate() in each active interval,
	 * before any process() callback. It may allocate, compile, take locks, touch
	 * pages, and synchronously enter every lane through the supplied executor.
	 * It is therefore a lifecycle callback, not a real-time callback. A plugin
	 * that uses a language runtime may adopt and warm the coordinator and helper
	 * threads here, then reject process() from a different thread.
	 *
	 * The callback is an append-only ABI-v7 extension. Descriptors whose
	 * struct_size ends before this field are equivalent to a NULL callback.
	 */
	int (*prepare_process_thread)(void *instance);

	/**
	 * Return prepared metadata requirements for one descriptor port index.
	 *
	 * This optional ABI-v8 tail callback runs only during cold graph construction,
	 * after instantiate(). Return zero on success or a negative errno on failure.
	 * The returned table is immutable, borrowed, and valid until cleanup(). It
	 * must contain exactly the static port's metadata IDs and sizes, without
	 * duplicates or reserved fields. Only SPA_META_REQUIREMENT_REQUIRED may be
	 * added to an optional record; static required records cannot be weakened.
	 * Record geometry, port layouts, and the global descriptor remain unchanged.
	 * The host validates the table before link admission or storage allocation.
	 * Descriptors ending before this field, or a NULL callback, use the static
	 * requirements. The callback does not run during processing or property and
	 * parameter replacement; changed requirements require graph reconstruction.
	 */
	int (*get_port_metadata)(void *instance, uint32_t port,
			const struct spa_meta_requirement **metas, uint32_t *n_metas);

	/** Optional ABI-v8 tail mask of enum spa_fgn_process_flag. Defaults to zero. */
	uint32_t process_flags;

	/**
	 * Notify a consumer whose input was rejected before process(), including
	 * a conditional source with an interrupted acquisition.
	 *
	 * Runs on the data loop under the process() restrictions. It may
	 * invalidate sample-dependent observations without resetting the instance.
	 * Descriptors ending before this field receive no notification.
	 */
	void (*sample_rejected)(void *instance);

	/**
	 * Report the identity of a usable measurement in the completed outputs.
	 * Return false when this cycle did not produce usable data. The output
	 * buffers are borrowed read-only under the process() restrictions.
	 */
	bool (*get_measurement)(void *instance, const struct spa_fgn_buffer *outputs,
			uint32_t n_outputs, struct spa_meta_acquisition_identity *identity);

	/**
	 * Pass the selected upstream measurement to this cycle's consumer. NULL
	 * means no usable upstream measurement. The identity is borrowed for
	 * this call only. The callback runs under the process() restrictions.
	 */
	void (*set_measurement)(void *instance,
			const struct spa_meta_acquisition_identity *identity);

	/** Adopt the committed Props before any node observes this graph cycle. */
	void (*adopt_props)(void *instance);
};

/** Size of the original ABI-v7 descriptor prefix. */
#define SPA_FGN_DESCRIPTOR_ABI_V7_SIZE \
	offsetof(struct spa_fgn_descriptor, prepare_process_thread)

/** Whether an ABI-v7 descriptor contains the optional thread-preparation field. */
static inline bool spa_fgn_descriptor_has_prepare_process_thread(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, prepare_process_thread) +
		sizeof(descriptor->prepare_process_thread);
}

/** Whether an ABI-v8 descriptor contains the optional prepared-metadata field. */
static inline bool spa_fgn_descriptor_has_get_port_metadata(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, get_port_metadata) +
		sizeof(descriptor->get_port_metadata);
}

/** Whether an ABI-v8 descriptor contains the optional process flags. */
static inline bool spa_fgn_descriptor_has_process_flags(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, process_flags) +
		sizeof(descriptor->process_flags);
}

static inline bool spa_fgn_descriptor_has_sample_rejected(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, sample_rejected) +
		sizeof(descriptor->sample_rejected);
}

static inline bool spa_fgn_descriptor_has_measurement(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, set_measurement) +
		sizeof(descriptor->set_measurement);
}

static inline bool spa_fgn_descriptor_has_adopt_props(
		const struct spa_fgn_descriptor *descriptor)
{
	return descriptor != NULL && descriptor->struct_size >=
		offsetof(struct spa_fgn_descriptor, adopt_props) +
		sizeof(descriptor->adopt_props);
}

/** Interface returned by one shared library. */
struct spa_fgn_plugin {
	uint32_t struct_size;
	uint32_t abi_version;
	const char *name;              /**< non-empty plugin family name */
	const struct spa_fgn_descriptor *(*find_descriptor)(const char *name);
	uint32_t flags;                /**< enum spa_fgn_plugin_flag */
};

typedef const struct spa_fgn_plugin *
(*spa_fgn_plugin_entry_func_t)(uint32_t abi_version);

/** \} */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SPA_FILTER_GRAPH_NDARRAY_PLUGIN_H */
