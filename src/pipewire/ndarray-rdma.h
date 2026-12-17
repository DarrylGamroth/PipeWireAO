/* PipeWire */
/* SPDX-License-Identifier: MIT */
#pragma once

#include <pipewire/rdma.h>
#include <pipewire/filter.h>

/* Private to the stock synchronous ndarray hosts. */
struct pw_rdma_stage;
int pw_rdma_stage_new(struct pw_rdma_pool *pool, uint32_t inputs, uint32_t outputs,
		struct pw_rdma_stage **result);
void pw_rdma_stage_device(struct pw_rdma_stage *stage, bool sparse);
uint64_t pw_rdma_stage_stream(struct pw_rdma_stage *stage);
int pw_rdma_stage_scratch(void *stage, uint32_t bytes, uint64_t *address);
int pw_rdma_stage_port(struct pw_rdma_stage *stage, uint32_t index, uint32_t bytes);
uint32_t pw_rdma_stage_depth(struct pw_rdma_stage *stage);
int pw_rdma_stage_add(struct pw_rdma_stage *stage, uint32_t output, struct pw_buffer *loan);
void pw_rdma_stage_remove(struct pw_rdma_stage *stage, struct pw_buffer *loan);
int pw_rdma_stage_begin(struct pw_rdma_stage *stage, struct pw_buffer **inputs,
		struct pw_buffer **outputs);
bool pw_rdma_stage_quiescent(struct pw_rdma_stage *stage);
int pw_rdma_stage_end(struct pw_rdma_stage *stage, bool publish);
void pw_rdma_stage_destroy(struct pw_rdma_stage *stage);
