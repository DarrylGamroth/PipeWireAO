/* PipeWire */
/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <spa/utils/defs.h>
#include "ndarray-rdma.h"

#ifndef PW_HAVE_GPUDIRECT
SPA_EXPORT
int pw_rdma_pool_new(const uint64_t *sizes, uint32_t count, struct pw_rdma_pool **out)
{
	if (out) *out = NULL;
	return -ENOTSUP;
}
SPA_EXPORT
int pw_rdma_pool_export(struct pw_rdma_pool *pool, uint32_t index) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_begin_stream(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t inputs, uint32_t outputs, bool complete) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_finish(struct pw_rdma_pool *pool, bool publish) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_pool_destroy(struct pw_rdma_pool *pool) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_stage_new(struct pw_rdma_pool *pool, uint32_t inputs, uint32_t outputs,
		struct pw_rdma_stage **result) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_stage_port(struct pw_rdma_stage *stage, uint32_t index, uint64_t bytes) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_stage_begin(struct pw_rdma_stage *stage, struct pw_buffer **inputs,
		struct pw_buffer **outputs) { return -ENOTSUP; }
SPA_EXPORT
bool pw_rdma_stage_quiescent(struct pw_rdma_stage *stage) { return true; }
SPA_EXPORT
int pw_rdma_stage_end(struct pw_rdma_stage *stage, bool publish) { return -ENOTSUP; }
SPA_EXPORT
void pw_rdma_stage_destroy(struct pw_rdma_stage *stage) {}
SPA_EXPORT
uint32_t pw_rdma_stage_depth(struct pw_rdma_stage *stage) { return 0; }
SPA_EXPORT
int pw_rdma_stage_add(struct pw_rdma_stage *stage, uint32_t output, struct pw_buffer *loan)
{ return -ENOTSUP; }
SPA_EXPORT
void pw_rdma_stage_remove(struct pw_rdma_stage *stage, struct pw_buffer *loan) {}
SPA_EXPORT
void pw_rdma_stage_device(struct pw_rdma_stage *stage, bool sparse) {}
SPA_EXPORT
uint64_t pw_rdma_stage_stream(struct pw_rdma_stage *stage) { return 0; }
SPA_EXPORT
int pw_rdma_stage_scratch(void *stage, uint64_t bytes, uint64_t *address) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_device_copy(uint64_t stream, uint64_t dst, uint64_t src, uint64_t bytes)
{ return -ENOTSUP; }
#else
#include <cuda.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

struct allocation {
	void *host;
	struct pw_buffer *output;
	int exported;
	CUdeviceptr base, address;
	uint64_t capacity;
	dev_t dev;
	ino_t ino;
	int fd;
	struct spa_chunk *chunk;
	uint64_t size;
};

struct scratch {
	struct scratch *next;
	CUdeviceptr ptr;
};

struct pw_rdma_pool {
	struct scratch *scratch;
	CUcontext context;
	CUdevice device;
	CUstream stream;
	bool flush, active, failed;
	uint32_t attached;
	uint32_t count;
	struct allocation slots[];
};

static bool current(struct pw_rdma_pool *pool)
{
	CUcontext ctx;
	return cuCtxGetCurrent(&ctx) == CUDA_SUCCESS && ctx == pool->context;
}

static int allocate(CUstream stream, struct allocation *s, size_t bytes, size_t page)
{
	struct stat st;
	/* Both the rounded export and the alignment slack must fit. */
	if (bytes > SIZE_MAX - (page - 1))
		return -EOVERFLOW;
	size_t length = (bytes + (page - 1)) / page * page;
	if (length > INT64_MAX || length > SIZE_MAX - (page - 1))
		return -EOVERFLOW;
	unsigned int sync = 1;

	if (cuMemAlloc(&s->base, length + (page - 1)) != CUDA_SUCCESS)
		return -ENOMEM;
	s->address = s->base + (page - s->base % page) % page;
	s->capacity = bytes;
	if (cuPointerSetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, s->base) != CUDA_SUCCESS ||
	    cuMemsetD8Async(s->address, 0, length, stream) != CUDA_SUCCESS ||
	    cuMemGetHandleForAddressRange(&s->fd, s->address, length,
			CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD,
			CU_MEM_RANGE_FLAG_DMA_BUF_MAPPING_TYPE_PCIE) != CUDA_SUCCESS)
		return -EIO;
	if (fcntl(s->fd, F_SETFD, FD_CLOEXEC) < 0 || fstat(s->fd, &st) < 0)
		return -errno;
	if (lseek(s->fd, 0, SEEK_END) != (off_t)length)
		return -EIO;
	s->dev = st.st_dev;
	s->ino = st.st_ino;
	return 0;
}

static int release_slots(struct pw_rdma_pool *pool)
{
	while (pool->scratch) {
		struct scratch *s = pool->scratch;
		if (cuMemFree(s->ptr) != CUDA_SUCCESS)
			return -EIO;
		pool->scratch = s->next;
		free(s);
	}
	for (uint32_t i = 0; i < pool->count; i++) {
		struct allocation *s = &pool->slots[i];
		if (s->fd >= 0) {
			close(s->fd);
			s->fd = -1;
		}
		if (s->host && cuMemFreeHost(s->host) != CUDA_SUCCESS)
			return -EIO;
		s->host = NULL;
		if (s->base && cuMemFree(s->base) != CUDA_SUCCESS)
			return -EIO;
		s->base = 0;
	}
	return 0;
}

SPA_EXPORT
int pw_rdma_pool_new(const uint64_t *sizes, uint32_t count, struct pw_rdma_pool **out)
{
	long page = sysconf(_SC_PAGESIZE);
	struct pw_rdma_pool *pool;
	CUcontext context;
	CUdevice device;
	int rdma, dma_buf, ordering, options, res;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!sizes || count < 2 || count > 4096 || page <= 0)
		return -EINVAL;
	for (uint32_t i = 0; i < count; i++)
		if (!sizes[i])
			return -EINVAL;
		else if (sizes[i] > SIZE_MAX || sizes[i] > INT64_MAX)
			return -EOVERFLOW;
	if (cuCtxGetCurrent(&context) != CUDA_SUCCESS || !context ||
	    cuCtxGetDevice(&device) != CUDA_SUCCESS)
		return -ENODEV;
	if (cuDeviceGetAttribute(&rdma, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED, device) ||
	    cuDeviceGetAttribute(&dma_buf, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED, device) ||
	    !rdma || !dma_buf ||
	    cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING, device))
		return -ENOTSUP;
	bool flush = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
	if (flush && (cuDeviceGetAttribute(&options,
			CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS, device) ||
			!(options & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST)))
		return -ENOTSUP;
	pool = calloc(1, sizeof(*pool) + count * sizeof(struct allocation));
	if (!pool)
		return -ENOMEM;
	if (cuDevicePrimaryCtxRetain(&pool->context, device) != CUDA_SUCCESS) {
		free(pool);
		return -EIO;
	}
	pool->device = device;
	pool->flush = flush;
	res = -EINVAL;
	if (pool->context != context)
		goto fail;
	res = -EIO;
	if (cuStreamCreate(&pool->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS)
		goto fail;
	for (uint32_t i = 0; i < count; i++) {
		pool->slots[i].fd = -1;
		pool->count++;
		if ((res = allocate(pool->stream, &pool->slots[i], sizes[i], page)) < 0)
			goto fail;
	}
	/* Finish initialization before any peer can observe exported pages. */
	if (cuStreamSynchronize(pool->stream) != CUDA_SUCCESS) {
		res = -EIO;
		goto fail;
	}
	*out = pool;
	return 0;
fail:
	if (pool->stream) {
		cuStreamSynchronize(pool->stream);
		cuStreamDestroy(pool->stream);
	}
	release_slots(pool);
	cuDevicePrimaryCtxRelease(device);
	free(pool);
	return res;
}

SPA_EXPORT
int pw_rdma_pool_export(struct pw_rdma_pool *pool, uint32_t index)
{
	if (!pool || index >= pool->count || pool->attached || pool->failed)
		return -EINVAL;
	if (pool->active)
		return -EBUSY;
	int fd = fcntl(pool->slots[index].fd, F_DUPFD_CLOEXEC, 0);
	return fd < 0 ? -errno : fd;
}

static int resolve(struct pw_rdma_pool *pool, struct pw_rdma_port *port, bool write, uint32_t index)
{
	struct spa_buffer *b = port->buffer;
	struct stat st;
	if (!b || !b->datas || (uintptr_t)b->datas % _Alignof(struct spa_data) ||
	    b->n_datas != 1 || (b->n_metas && (!b->metas ||
		    (uintptr_t)b->metas % _Alignof(struct spa_meta))) ||
	    spa_buffer_find_meta(b, SPA_META_SyncTimeline) || !port->bytes ||
	    !port->alignment || (port->alignment & (port->alignment - 1)))
		return -EINVAL;
	struct spa_data *d = b->datas;
	struct spa_chunk *c = d->chunk;
	if (d->type != SPA_DATA_DmaBuf || d->data || !c ||
	    (uintptr_t)c % _Alignof(struct spa_chunk) || d->fd < 0 || d->fd > INT_MAX ||
	    !(d->flags & (write ? SPA_DATA_FLAG_WRITABLE : SPA_DATA_FLAG_READABLE)) ||
	    c->offset > d->maxsize || port->bytes > d->maxsize - c->offset ||
	    (!write && c->size != port->bytes && !(pool->attached && !c->size &&
		    (c->flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED)))) ||
	    (write && !pool->attached && c->size) ||
	    (!pool->attached && !write && (c->flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED))))
		return -EINVAL;
	if (fstat(d->fd, &st) < 0)
		return -errno;
	for (uint32_t i = 0; i < pool->count; i++) {
		struct allocation *s = &pool->slots[i];
		if (s->dev != st.st_dev || s->ino != st.st_ino)
			continue;
		if (d->mapoffset > s->capacity || c->offset > s->capacity - d->mapoffset)
			return -EINVAL;
		uint64_t offset = d->mapoffset + c->offset;
		if ((pool->attached && i % pool->attached != index) ||
		    s->chunk || port->bytes > s->capacity - offset ||
		    (s->address + offset) % port->alignment)
			return -EINVAL;
		struct pollfd p = { .fd = d->fd, .events = write ? POLLOUT : POLLIN };
		if (poll(&p, 1, 0) < 0)
			return -errno;
		if (p.revents & (POLLERR | POLLNVAL | POLLHUP))
			return -EIO;
		if (!(p.revents & p.events))
			return -EAGAIN;
		s->chunk = c;
		s->size = write ? port->bytes : 0;
		port->address = s->address + offset;
		return 0;
	}
	return -EXDEV;
}

static int begin_stream(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t inputs, uint32_t outputs, bool complete, bool sparse)
{
	int res;
	if (!pool || !ports || !inputs || !outputs || inputs > pool->count ||
	    outputs > pool->count - inputs)
		return -EINVAL;
	if (pool->active || pool->failed)
		return -EBUSY;
	uint32_t count = inputs + outputs;
	for (uint32_t i = 0; i < count; i++)
		ports[i].address = ports[i].stream = 0;
	if (!complete)
		return -EAGAIN;
	if (!current(pool))
		return -EXDEV;
	for (uint32_t i = 0; i < pool->count; i++)
		pool->slots[i].chunk = NULL;
	for (uint32_t i = 0; i < count; i++) {
		if (sparse && i < inputs && !ports[i].buffer)
			continue;
		if ((res = resolve(pool, &ports[i], i >= inputs, i)) < 0)
			goto fail;
		for (uint32_t j = 0; j < i; j++)
			if (ports[j].buffer && ports[i].buffer->datas->chunk == ports[j].buffer->datas->chunk) {
				res = -EINVAL;
				goto fail;
			}
	}
	if (pool->flush && cuFlushGPUDirectRDMAWrites(
			CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
			CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER) != CUDA_SUCCESS) {
		res = -EIO;
		goto fail;
	}
	for (uint32_t i = 0; i < count; i++)
		ports[i].stream = (uintptr_t)pool->stream;
	pool->active = true;
	return 0;
fail:
	for (uint32_t i = 0; i < count; i++)
		ports[i].address = ports[i].stream = 0;
	return res;
}

SPA_EXPORT
int pw_rdma_begin_stream(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t inputs, uint32_t outputs, bool complete)
{
	if (pool && pool->attached)
		return -EBUSY;
	return begin_stream(pool, ports, inputs, outputs, complete, false);
}

static int finish_stream(struct pw_rdma_pool *pool, bool publish)
{
	if (!pool || !pool->active)
		return -EINVAL;
	pool->active = false;
	if (!current(pool) || cuStreamSynchronize(pool->stream) != CUDA_SUCCESS) {
		pool->failed = true;
		return -EIO;
	}
	for (uint32_t i = 0; publish && i < pool->count; i++) {
		struct allocation *s = &pool->slots[i];
		if (s->chunk && s->size) {
			s->chunk->flags = SPA_CHUNK_FLAG_NONE;
			s->chunk->size = s->size;
		}
	}
	return 0;
}

SPA_EXPORT
int pw_rdma_finish(struct pw_rdma_pool *pool, bool publish)
{
	if (pool && pool->attached)
		return -EBUSY;
	return finish_stream(pool, publish);
}

SPA_EXPORT
int pw_rdma_pool_destroy(struct pw_rdma_pool *pool)
{
	if (!pool || pool->attached || pool->active)
		return -EBUSY;
	pool->failed = true;
	if (!current(pool))
		return -EIO;
	if (pool->stream) {
		if (cuStreamSynchronize(pool->stream) != CUDA_SUCCESS ||
		    cuStreamDestroy(pool->stream) != CUDA_SUCCESS)
			return -EIO;
		pool->stream = NULL;
	}
	if (release_slots(pool) < 0 || cuDevicePrimaryCtxRelease(pool->device) != CUDA_SUCCESS)
		return -EIO;
	free(pool);
	return 0;
}
/* An attached host retains exclusive use of the pool. The original SPA planes
 * stay FD-only. The synchronous graph sees private host planes and shared
 * metadata only for the duration of this transaction. */
struct staged_buffer {
	struct pw_buffer *loan;
	struct spa_buffer buffer;
	struct spa_data data;
	struct spa_chunk chunk;
};

struct pw_rdma_stage {
	bool device, sparse;
	struct pw_rdma_pool *pool;
	uint32_t inputs, count;
	struct pw_rdma_port *ports;
	struct staged_buffer buffers[];
};

SPA_EXPORT
void pw_rdma_stage_destroy(struct pw_rdma_stage *stage)
{
	if (!stage)
		return;
	for (uint32_t i = 0; i < stage->pool->count; i++) {
		struct allocation *slot = &stage->pool->slots[i];
		if (slot->output) {
			close(slot->exported);
			slot->output = NULL;
		}
	}
	stage->pool->attached = 0;
	free(stage->ports);
	free(stage);
}

SPA_EXPORT
int pw_rdma_stage_new(struct pw_rdma_pool *pool, uint32_t inputs, uint32_t outputs,
		struct pw_rdma_stage **result)
{
	if (!result || !pool || !inputs || !outputs || inputs > pool->count ||
	    outputs > pool->count - inputs)
		return -EINVAL;
	if (pool->attached || pool->active || pool->failed)
		return -EBUSY;
	uint32_t count = inputs + outputs;
	if (pool->count % count || pool->count / count < 2 || pool->count / count > 64)
		return -EINVAL;
	struct pw_rdma_stage *stage = calloc(1, sizeof(*stage) + count * sizeof(*stage->buffers));
	if (!stage)
		return -ENOMEM;
	stage->ports = calloc(count, sizeof(*stage->ports));
	if (!stage->ports) {
		free(stage);
		return -ENOMEM;
	}
	stage->pool = pool;
	stage->inputs = inputs;
	stage->count = count;
	pool->attached = count;
	*result = stage;
	return 0;
}

SPA_EXPORT
int pw_rdma_stage_port(struct pw_rdma_stage *stage, uint32_t index, uint64_t bytes)
{
	if (!stage || index >= stage->count || !bytes)
		return -EINVAL;
	struct pw_rdma_pool *pool = stage->pool;
	struct allocation *slot = &pool->slots[index];
	for (uint32_t i = index; i < pool->count; i += stage->count)
		if (bytes > pool->slots[i].capacity)
			return -EMSGSIZE;
	if (!current(pool))
		return -EXDEV;
	/* Pinned scratch belongs to the pool, even after a failed stream wait. */
	if (!stage->device && !slot->host && cuMemAllocHost(&slot->host, slot->capacity) != CUDA_SUCCESS)
		return -ENOMEM;
	stage->ports[index].bytes = bytes;
	stage->ports[index].alignment = 1;
	return 0;
}

SPA_EXPORT
uint32_t pw_rdma_stage_depth(struct pw_rdma_stage *stage)
{
	return stage->pool->count / stage->count;
}

SPA_EXPORT
int pw_rdma_stage_add(struct pw_rdma_stage *stage, uint32_t output, struct pw_buffer *loan)
{
	if (!loan || !loan->buffer || loan->buffer->n_datas != 1 || !loan->buffer->datas ||
	    output >= stage->count - stage->inputs)
		return -EINVAL;
	struct spa_data *data = loan->buffer->datas;
	if (!(data->type & (1u << SPA_DATA_DmaBuf)) || !data->chunk)
		return -ENOTSUP;
	uint32_t index = stage->inputs + output;
	for (uint32_t i = index; i < stage->pool->count; i += stage->count) {
		struct allocation *slot = &stage->pool->slots[i];
		if (slot->output)
			continue;
		int fd = fcntl(slot->fd, F_DUPFD_CLOEXEC, 0);
		if (fd < 0)
			return -errno;
		slot->output = loan;
		slot->exported = fd;
		*data = (struct spa_data) { .type = SPA_DATA_DmaBuf, .flags = SPA_DATA_FLAG_READWRITE,
			.fd = fd, .maxsize = stage->ports[index].bytes, .chunk = data->chunk };
		*data->chunk = (struct spa_chunk) { 0 };
		return 0;
	}
	return -ENOSPC;
}

SPA_EXPORT
void pw_rdma_stage_remove(struct pw_rdma_stage *stage, struct pw_buffer *loan)
{
	for (uint32_t i = 0; i < stage->pool->count; i++) {
		struct allocation *slot = &stage->pool->slots[i];
		if (slot->output == loan) {
			close(slot->exported);
			slot->output = NULL;
			return;
		}
	}
}

SPA_EXPORT
void pw_rdma_stage_device(struct pw_rdma_stage *stage, bool sparse)
{
	stage->device = true;
	stage->sparse = sparse;
}

SPA_EXPORT
uint64_t pw_rdma_stage_stream(struct pw_rdma_stage *stage)
{
	return stage && stage->device && stage->pool->active ?
		(uintptr_t)stage->pool->stream : 0;
}

SPA_EXPORT
int pw_rdma_stage_scratch(void *data, uint64_t bytes, uint64_t *address)
{
	struct pw_rdma_stage *stage = data;
	struct pw_rdma_pool *pool = stage->pool;
	if (bytes > SIZE_MAX)
		return -EOVERFLOW;
	if (!stage->device || !current(pool) || !bytes)
		return -EINVAL;
	struct scratch *s = calloc(1, sizeof(*s));
	if (!s || cuMemAlloc(&s->ptr, bytes) != CUDA_SUCCESS) {
		free(s);
		return -ENOMEM;
	}
	s->next = pool->scratch;
	pool->scratch = s;
	*address = s->ptr;
	return 0;
}

SPA_EXPORT
int pw_rdma_device_copy(uint64_t stream, uint64_t dst, uint64_t src, uint64_t bytes)
{
	if (bytes > SIZE_MAX || bytes > UINT64_MAX - dst || bytes > UINT64_MAX - src)
		return -EOVERFLOW;
	if (!stream || !dst || !src || !bytes)
		return -EINVAL;
	return cuMemcpyDtoDAsync(dst, src, bytes, (CUstream)(uintptr_t)stream) == CUDA_SUCCESS ?
		0 : -EIO;
}

static int leave_stage(struct pw_rdma_stage *stage, int res)
{
	CUcontext context;
	if (cuCtxPopCurrent(&context) != CUDA_SUCCESS || context != stage->pool->context) {
		stage->pool->failed = true;
		return -EIO;
	}
	return res;
}

SPA_EXPORT
int pw_rdma_stage_begin(struct pw_rdma_stage *stage, struct pw_buffer **inputs,
		struct pw_buffer **outputs)
{
	struct pw_rdma_pool *pool = stage->pool;
	if (pool->active || pool->failed)
		return -EBUSY;
	for (uint32_t i = 0; i < stage->count; i++) {
		struct pw_buffer *loan = i < stage->inputs ? inputs[i] : outputs[i - stage->inputs];
		if (stage->sparse && i < stage->inputs && !loan) {
			stage->ports[i].buffer = NULL;
			stage->buffers[i].loan = NULL;
			continue;
		}
		if (!loan || !loan->buffer || !stage->ports[i].bytes)
			return -EINVAL;
		stage->buffers[i].loan = loan;
		stage->ports[i].buffer = loan->buffer;
	}
	if (cuCtxPushCurrent(pool->context) != CUDA_SUCCESS)
		return -EXDEV;
	/* The opt-in peer queues only after CQ completion, including reuse. */
	int res = begin_stream(pool, stage->ports, stage->inputs, stage->count - stage->inputs, true, stage->sparse);
	if (res < 0)
		return leave_stage(stage, res);
	for (uint32_t i = 0; i < stage->count; i++) {
		struct pw_rdma_port *port = &stage->ports[i];
		struct staged_buffer *b = &stage->buffers[i];
		if (!b->loan)
			continue;
		b->buffer = *port->buffer;
		b->chunk = *b->buffer.datas->chunk;
		b->chunk.offset = 0;
		if (i >= stage->inputs) {
			b->chunk.size = 0;
			port->buffer->datas->chunk->size = 0;
		}
		b->data = (struct spa_data) { .type = SPA_DATA_MemPtr,
			.flags = SPA_DATA_FLAG_READWRITE, .fd = -1, .maxsize = port->bytes,
			.data = pool->slots[i].host, .chunk = &b->chunk };
		b->buffer.datas = &b->data;
		if (stage->device) {
			/* Address-only views for layout checks and device callbacks.
			 * Never pass these to a host processor. */
			b->data.type = SPA_DATA_DmaBuf;
			b->data.data = (void *)(uintptr_t)port->address;
			continue;
		}
		if (i < stage->inputs &&
		    !(b->chunk.flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED)) &&
		    cuMemcpyDtoHAsync(b->data.data, port->address,
					port->bytes, pool->stream) != CUDA_SUCCESS) {
			res = -EIO;
			break;
		}
	}
	if (res < 0 || (!stage->device && cuStreamSynchronize(pool->stream) != CUDA_SUCCESS)) {
		finish_stream(pool, false);
		pool->failed = true;
		return leave_stage(stage, -EIO);
	}
	for (uint32_t i = 0; i < stage->count; i++)
		if (stage->buffers[i].loan)
			stage->buffers[i].loan->buffer = &stage->buffers[i].buffer;
	return 0;
}

SPA_EXPORT
bool pw_rdma_stage_quiescent(struct pw_rdma_stage *stage)
{
	CUcontext context;
	if (!stage || !stage->device || !stage->pool->failed)
		return true;
	if (cuCtxPushCurrent(stage->pool->context) != CUDA_SUCCESS)
		return false;
	CUresult res = cuStreamSynchronize(stage->pool->stream);
	return cuCtxPopCurrent(&context) == CUDA_SUCCESS && context == stage->pool->context &&
		res == CUDA_SUCCESS;
}

SPA_EXPORT
int pw_rdma_stage_end(struct pw_rdma_stage *stage, bool publish)
{
	struct pw_rdma_pool *pool = stage->pool;
	int res = 0;
	if (!pool->active)
		return -EINVAL;
	for (uint32_t i = 0; i < stage->count; i++) {
		struct staged_buffer *b = &stage->buffers[i];
		if (b->loan)
			b->loan->buffer = stage->ports[i].buffer;
		if (publish && i >= stage->inputs && b->chunk.size && b->chunk.size != stage->ports[i].bytes)
			res = -EMSGSIZE;
	}
	for (uint32_t i = stage->inputs; !stage->device && publish && !res && i < stage->count; i++) {
		struct pw_rdma_port *port = &stage->ports[i];
		if (!stage->buffers[i].chunk.size)
			continue;
		if (!current(pool) || cuMemcpyHtoDAsync(port->address, pool->slots[i].host,
					port->bytes, pool->stream) != CUDA_SUCCESS)
			res = -EIO;
	}
	if (finish_stream(pool, false) < 0)
		res = -EIO;
	if (res == -EIO)
		pool->failed = true;
	res = leave_stage(stage, res);
	for (uint32_t i = stage->inputs; i < stage->count; i++) {
		struct spa_chunk *chunk = stage->ports[i].buffer->datas->chunk;
		if (res == 0 && publish && stage->buffers[i].chunk.size) {
			chunk->stride = stage->buffers[i].chunk.stride;
			chunk->flags = stage->buffers[i].chunk.flags;
			chunk->size = stage->ports[i].bytes;
		}
	}
	return res;
}

#endif
