/* PipeWire */
/* SPDX-License-Identifier: MIT */
#ifndef PIPEWIRE_RDMA_H
#define PIPEWIRE_RDMA_H

#include <stdbool.h>
#include <stdint.h>
#include <spa/buffer/buffer.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pw_rdma_pool;

/** One negotiated FD-only linear payload. Inputs precede outputs. The address
 * is a device address valid only between successful begin and finish. */
struct pw_rdma_port {
	struct spa_buffer *buffer;
	uint32_t bytes;
	uint32_t alignment;
	uint64_t address;
	/** Borrowed nonblocking CUstream, identical for every port. Submit all
	 * accesses here or join them to this stream before finish. */
	uint64_t stream;
};

/** Create device allocations in the current primary context. All calls are
 * serialized by one owner. Returns negative errno on failure, including
 * -ENOTSUP when built without GPUDirect. No allocation on the frame path. */
int pw_rdma_pool_new(const uint32_t *capacities, uint32_t count, struct pw_rdma_pool **result);

/** Return an owned CLOEXEC duplicate for registration with the peer. */
int pw_rdma_pool_export(struct pw_rdma_pool *pool, uint32_t index);

/** On a dedicated coordinator after observing peer completion, validate all
 * borrowed DMA-BUFs, order peer writes and lend addresses. The caller holds
 * exclusive buffer loans until finish and enforces negotiated formats. */
int pw_rdma_begin_stream(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t n_inputs, uint32_t n_outputs, bool peer_complete);

/** Queue an exact device copy on a borrowed pool stream. The caller must
 * supply disjoint valid device ranges and keep both loans until finish. */
int pw_rdma_device_copy(uint64_t stream, uint64_t dst, uint64_t src, uint32_t bytes);

/** Wait for local work before committing all output chunk sizes or discarding
 * the frame. On error quarantine all loans and stop the peer before teardown. */
int pw_rdma_finish(struct pw_rdma_pool *pool, bool publish);

/** After peer deregistration and release of all FDs, establish quiescence
 * and free storage. On failure retain the pool and retry destruction only. */
int pw_rdma_pool_destroy(struct pw_rdma_pool *pool);

#ifdef __cplusplus
}
#endif
#endif
