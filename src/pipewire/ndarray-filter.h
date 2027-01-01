/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2026 PipeWireAO contributors */
/* SPDX-License-Identifier: MIT */

#ifndef PIPEWIRE_NDARRAY_FILTER_H
#define PIPEWIRE_NDARRAY_FILTER_H

#include <stdint.h>

#include <spa/buffer/meta.h>
#include <spa/param/format.h>

#include <pipewire/filter.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \defgroup pw_ndarray_filter Standalone ndarray filter
 *
 * Publish one callback-driven, packed-ndarray filter from an external
 * PipeWire client. The helper owns the PipeWire connection and buffer
 * mechanics; callbacks own their prepared numerical state.
 */

/** \{ */

#define PW_VERSION_NDARRAY_FILTER_EVENTS 6u
#define PW_VERSION_NDARRAY_FILTER_CONFIG 0u
#define PW_NDARRAY_FILTER_MAX_PORTS 1024u
#define PW_NDARRAY_FILTER_NAME_MAX 255u

/** Standalone ndarray filter execution options. */
enum pw_ndarray_filter_flags {
	PW_NDARRAY_FILTER_FLAG_NONE = 0,
	/**
	 * Invoke processing directly on a PipeWire real-time data-loop thread.
	 *
	 * Leave this unset when a runtime requires callbacks on the thread that
	 * runs the owned main loop. Runtimes that adopt foreign-created threads,
	 * including Julia callbacks created by its cfunction macro, may opt in
	 * after ensuring no exception or language unwind can cross the callback
	 * boundary.
	 */
	PW_NDARRAY_FILTER_FLAG_RT_PROCESS = (1u << 0),
	/**
	 * Invoke process when any frame-data input has arrived.
	 *
	 * The callback still receives every frame-data input in declaration
	 * order. Inputs without an arrival in that cycle carry
	 * PW_NDARRAY_FILTER_BUFFER_FLAG_INPUT_UNAVAILABLE and a NULL data
	 * pointer. A zero-sized input buffer is consumed as an explicit
	 * no-arrival token; this permits a PipeWire driver to satisfy graph-cycle
	 * scheduling without inventing a sample. The callback must mark every
	 * output unavailable when it only retains an input for a later joined
	 * cycle.
	 */
	PW_NDARRAY_FILTER_FLAG_INDEPENDENT_INPUTS = (1u << 1),
	/**
	 * Accept Version 1 owner-mediated run-control requests.
	 *
	 * The filter connects inactive and publishes its initial stopped status.
	 * A controller may then request running or stopped through the node's
	 * SPA_PARAM_Props parameter. The helper applies the request locally and
	 * publishes a token-matched completion status.
	 */
	PW_NDARRAY_FILTER_FLAG_OWNER_RUN_CONTROL = (1u << 2),
	/**
	 * Publish and accept the scientific owner's scalar Props surface.
	 *
	 * Version 2 property callbacks are required. Property requests execute on
	 * the owned main-loop thread. The owner calls
	 * pw_ndarray_filter_notify_properties() after a requested value becomes
	 * active at a frame boundary.
	 */
	PW_NDARRAY_FILTER_FLAG_OWNER_PROPERTIES = (1u << 3),
	/**
	 * Accept Version 1 owner-mediated processing-state reset requests.
	 *
	 * Version 2 reset() is required. Reset is accepted only while processing
	 * is stopped and no run-control transition is pending.
	 */
	PW_NDARRAY_FILTER_FLAG_OWNER_RESET_CONTROL = (1u << 4),
	/**
	 * Admit frame-data inputs in FIFO order without helper-side drops.
	 *
	 * Each valid dequeued input is retained until it has been presented to the
	 * process callback exactly once or processing terminates. Missing peer
	 * inputs or output buffers therefore apply bounded back pressure through
	 * the negotiated PipeWire buffer pools. After a callback, already queued
	 * input requests another graph cycle. The graph driver must service
	 * PipeWire RequestProcess commands, or provide its next scheduled cycle,
	 * for that input to make progress without another arrival. Leave this unset
	 * for the ordinary PipeWire drain-to-latest policy.
	 *
	 * A two-dimensional row-major U16_LE raw-pixel-row-block input in
	 * host memory can borrow one packed block within a larger frame.
	 * The callback pointer already includes the byte offset. Read only
	 * size bytes, even when capacity extends to the end of the mapping.
	 */
	PW_NDARRAY_FILTER_FLAG_FIFO_INPUTS = (1u << 5),
};

/** Static ndarray-filter Port roles. */
enum pw_ndarray_filter_port_flags {
	PW_NDARRAY_FILTER_PORT_FLAG_NONE = 0,
	/**
	 * Sparse input Parameter Port prepared away from repeated processing.
	 *
	 * Parameter Ports must be inputs and must not declare a repeated rate.
	 * Their buffers are delivered to update_parameter() on a bounded worker
	 * rather than to the frame process callback. A buffer whose first data
	 * chunk has size zero means that no replacement is present in that graph
	 * cycle; it is recycled without invoking update_parameter().
	 */
	PW_NDARRAY_FILTER_PORT_FLAG_PARAMETER = (1u << 0),
};

/** Per-callback buffer state controlled by an output callback. */
enum pw_ndarray_filter_buffer_flags {
	PW_NDARRAY_FILTER_BUFFER_FLAG_NONE = 0,
	/**
	 * Keep this output buffer for a later callback without publishing it.
	 *
	 * The helper clears this flag before every callback. It is valid only on
	 * output buffers. This permits progressive algorithms to consume several
	 * input blocks before publishing one completed output.
	 */
	PW_NDARRAY_FILTER_BUFFER_FLAG_OUTPUT_UNAVAILABLE = (1u << 0),
	/**
	 * No buffer arrived for this input in the current callback.
	 *
	 * This flag is helper-owned and appears only on input buffers when
	 * PW_NDARRAY_FILTER_FLAG_INDEPENDENT_INPUTS is enabled. The data pointer
	 * is NULL and size, capacity, and metadata count are zero.
	 */
	PW_NDARRAY_FILTER_BUFFER_FLAG_INPUT_UNAVAILABLE = (1u << 1),
};

/**
 * One borrowed packed ndarray supplied to a process callback.
 *
 * `data` is borrowed only until the callback returns. An input payload is
 * read-only even though the common C layout uses `void *`; an output payload
 * is exclusively writable. `size` is the exact declared payload size and
 * `capacity` is the mapped capacity beginning at `data`.
 *
 * `metas` borrows the negotiated immutable descriptor array. Input bytes are
 * read-only. Output fact payloads are exclusively writable and cleared before
 * each callback. Busy, SyncTimeline and feature entries retain their upstream
 * transport ownership and are never cleared as facts. Neither descriptors nor
 * payload views may escape the callback.
 * Header is a canonical record in this array, with no duplicate publication copy.
 */
struct pw_ndarray_filter_buffer {
	uint32_t struct_size;
	uint32_t flags;
	void *data;
	uint64_t size;
	uint64_t capacity;
	uint32_t n_metas;
	uint32_t reserved;
	struct spa_meta *metas;
};

/**
 * One exact packed ndarray format.
 *
 * `shape` and `schema` are borrowed during construction and copied by
 * pw_ndarray_filter_new(). Integer fields keep the ABI straightforward for
 * generated and foreign-language bindings.
 */
struct pw_ndarray_filter_format {
	uint32_t element_type;       /**< one of enum spa_element_type */
	uint32_t layout;             /**< one of enum spa_ndarray_layout */
	uint32_t rate_num;           /**< zero with rate_denom zero when absent */
	uint32_t rate_denom;
	uint32_t n_dimensions;
	const uint32_t *shape;
	const char *schema;          /**< optional semantic schema */
};

/** Static description of one external node port. */
struct pw_ndarray_filter_port {
	uint32_t struct_size;
	uint32_t flags;                 /**< mask of enum pw_ndarray_filter_port_flags */
	uint32_t direction;             /**< one of enum spa_direction */
	uint32_t reserved;              /**< zero */
	const char *name;               /**< non-empty local name */
	struct pw_ndarray_filter_format format;
	uint32_t n_metas;              /**< additional cold metadata layouts */
	uint32_t propagation;          /**< enum spa_meta_propagation */
	const struct spa_meta_requirement *metas;
};

/**
 * Callbacks for one standalone ndarray filter.
 *
 * Lifecycle callbacks are serialized and never overlap `process`.
 * `prepare_process_thread` runs on the exact data-loop thread after streaming
 * starts and before the first process call. It may allocate, compile, block,
 * and touch pages. `deactivate` runs after the data loop has stopped and is
 * also called after a failed preparation attempt.
 *
 * `process` runs on the PipeWire data loop. It receives every frame-data input
 * and output in direction-local declaration order, excluding Parameter Ports.
 * `update_parameter` runs on one owned serial worker and receives the original
 * direction-local input-port index. It may allocate and block while copying or
 * preparing a replacement, but it must not retain the borrowed buffer. A
 * return of -EBUSY retains the Parameter buffer and retries it after a later
 * data-loop cycle; any other negative result terminates the filter. At most
 * one buffer is retained per Parameter Port. Newer buffers that arrive while
 * it is retained are immediately returned to their producer.
 *
 * Callbacks return zero on success or a negative errno-style value, must not
 * retain borrowed pointers, and must not let an exception unwind across the
 * callback boundary. Outputs are published by default. A process callback may
 * independently mark an output unavailable; the helper retains that buffer
 * and presents it again on the next callback.
 */
struct pw_ndarray_filter_events {
	uint32_t version;
	int (*prepare_process_thread)(void *data);
	int (*process)(void *data,
			const struct pw_ndarray_filter_buffer *inputs,
			uint32_t n_inputs,
			struct pw_ndarray_filter_buffer *outputs,
			uint32_t n_outputs);
	int (*deactivate)(void *data);
	int (*update_parameter)(void *data, uint32_t input_port,
			const struct pw_ndarray_filter_buffer *parameter);
	/**
	 * Return PropInfo at index, or -ENOENT after the final declaration.
	 * Every returned POD must remain valid until pw_ndarray_filter_connect()
	 * returns.
	 */
	int (*enum_prop_info)(void *data, uint32_t index,
			const struct spa_pod **info);
	/** Return the owner's current requested and active scalar property state. */
	int (*get_props)(void *data, const struct spa_pod **props);
	/** Validate and stage one scalar property request. */
	int (*set_props)(void *data, const struct spa_pod *props);
	/** Reset processing state while the node is stopped. */
	int (*reset)(void *data);
	/**
	 * Adopt staged scalar properties without processing a frame. Optional since
	 * version 3. Called after successful set_props while prepared, serialized
	 * with process on its loop, even when required inputs are silent. Stopped
	 * requests remain staged for prepare_process_thread. Must not process data
	 * or change lifecycle state. The owner publishes its applied snapshot here;
	 * native property readback follows after this callback returns.
	 */
	int (*apply_props)(void *data);
};

/** Immutable construction configuration. All strings and shapes are copied. */
struct pw_ndarray_filter_config {
	uint32_t struct_size;
	uint32_t version;
	const char *node_name;
	const char *remote_name;        /**< optional PipeWire remote */
	uint32_t n_ports;
	uint32_t flags;                 /**< mask of enum pw_ndarray_filter_flags */
	const struct pw_ndarray_filter_port *ports;
	const struct pw_ndarray_filter_events *events;
	void *user_data;
};

/** Opaque owner of one main loop, PipeWire filter, and copied declaration. */
struct pw_ndarray_filter;
struct pw_rdma_pool;

/** Direct synchronous endpoint. Only the device process callback receives
 * borrowed CUDA addresses, encoded in the data fields. It must never use
 * host accessors. Join all work to the supplied stream before returning. */
typedef int (*pw_ndarray_device_process_t)(void *data, uint64_t stream,
		const struct pw_ndarray_filter_buffer *inputs, uint32_t n_inputs,
		struct pw_ndarray_filter_buffer *outputs, uint32_t n_outputs);
int pw_ndarray_filter_new_device(const struct pw_ndarray_filter_config *config,
		struct pw_rdma_pool *pool, pw_ndarray_device_process_t process,
		struct pw_ndarray_filter **filter);

/** Synchronous FD-only endpoint with pinned host staging. The peer must
 * complete DMA before queueing. Keep pool alive until filter destruction. */
int pw_ndarray_filter_new_staged(const struct pw_ndarray_filter_config *config,
		struct pw_rdma_pool *pool, struct pw_ndarray_filter **filter);

/** Construct an unconnected filter. Calls pw_init() once on success. */
int pw_ndarray_filter_new(const struct pw_ndarray_filter_config *config,
		struct pw_ndarray_filter **filter);

/**
 * Return the borrowed owner main loop, or NULL for a NULL filter.
 *
 * Call this on the constructing thread before run() or after it returns.
 * Register and remove application sources on that thread. Their callbacks run
 * on the thread calling run(), independently of RT_PROCESS callbacks. Other
 * threads may signal an event source as permitted by the loop API.
 *
 * Destroy application sources before destroying the filter. The loop remains
 * owned by the filter and is valid only until pw_ndarray_filter_destroy(); do
 * not destroy it or run it concurrently with run().
 */
struct pw_loop *pw_ndarray_filter_get_loop(struct pw_ndarray_filter *filter);

/** Enable one deferred result before connect. Returns a caller-owned eventfd.
 * Stage inputs, withdraw all outputs, call defer and signal once when ready.
 * The same data loop reenters process with zero inputs and fresh output views.
 * Zero outputs indicate cancellation. Drain without publishing in that case.
 * Cancellation can overlap control-thread deactivation or run after it.
 * Synchronize shared owner state. Keep the owner and its descriptor
 * alive until destruction and join the worker before closing the descriptor.
 * Mark every output unavailable until can_publish grants the whole set.
 * Call it once immediately before accepting a successful result. */
int pw_ndarray_filter_enable_completion(struct pw_ndarray_filter *filter,
		uint64_t timeout_ns, uint64_t margin_ns);
int pw_ndarray_filter_defer(struct pw_ndarray_filter *filter);
int pw_ndarray_filter_can_publish(struct pw_ndarray_filter *filter);


/** Add the configured node and ports to the selected PipeWire remote. */
int pw_ndarray_filter_connect(struct pw_ndarray_filter *filter);

/** Run the owned main loop until quit or a filter/process error. */
int pw_ndarray_filter_run(struct pw_ndarray_filter *filter);

/** Request main-loop termination. This operation may be called by another thread. */
int pw_ndarray_filter_quit(struct pw_ndarray_filter *filter);

/**
 * Schedule publication of the owner's current Props on the main-loop thread.
 *
 * This operation is non-blocking and may be called from a process callback.
 * Notifications are coalesced. It is valid only with
 * PW_NDARRAY_FILTER_FLAG_OWNER_PROPERTIES.
 */
int pw_ndarray_filter_notify_properties(struct pw_ndarray_filter *filter);

/** Return the most recently observed state without entering the main loop. */
enum pw_filter_state pw_ndarray_filter_get_state(
		const struct pw_ndarray_filter *filter);

/** Return the first asynchronous lifecycle or process error, or zero. */
int pw_ndarray_filter_get_error(const struct pw_ndarray_filter *filter);

/** Return the PipeWire node id, or SPA_ID_INVALID before registration. */
uint32_t pw_ndarray_filter_get_node_id(const struct pw_ndarray_filter *filter);

/**
 * Disconnect and destroy the filter, then pair its successful pw_init().
 *
 * The caller must ensure `run` has returned and must destroy on the same
 * thread that constructed and ran the main loop. Passing NULL is allowed.
 */
void pw_ndarray_filter_destroy(struct pw_ndarray_filter *filter);

/** Attach SPA_PROFILER_TIMING_WORDS on the main loop. Keep the storage
 * alive and fixed until destruction or detachment (NULL, 0). */
int pw_ndarray_filter_set_profile_buffer(struct pw_ndarray_filter *filter, uint64_t *words, size_t n_words);

/** \} */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PIPEWIRE_NDARRAY_FILTER_H */
