/* PipeWire */
/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <spa/utils/defs.h>
#include <pipewire/rdma.h>

#ifndef PW_HAVE_GPUDIRECT
SPA_EXPORT
int pw_rdma_pool_new(const uint32_t *sizes, uint32_t count, struct pw_rdma_pool **out)
{
	if (out) *out = NULL;
	return -ENOTSUP;
}
SPA_EXPORT
int pw_rdma_pool_export(struct pw_rdma_pool *pool, uint32_t index) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_begin(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t inputs, uint32_t outputs, bool complete) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_finish(struct pw_rdma_pool *pool, bool publish) { return -ENOTSUP; }
SPA_EXPORT
int pw_rdma_pool_destroy(struct pw_rdma_pool *pool) { return -ENOTSUP; }
#else
#include <cuda.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

struct allocation {
	CUdeviceptr base, address;
	uint32_t capacity;
	dev_t dev;
	ino_t ino;
	int fd;
	struct spa_chunk *chunk;
	uint32_t size;
};

struct pw_rdma_pool {
	CUcontext context;
	CUdevice device;
	bool flush, active, failed;
	uint32_t count;
	struct allocation slots[];
};

static bool current(struct pw_rdma_pool *pool)
{
	CUcontext ctx;
	return cuCtxGetCurrent(&ctx) == CUDA_SUCCESS && ctx == pool->context;
}

static int allocate(struct allocation *s, size_t bytes, size_t page)
{
	struct stat st;
	size_t length = (bytes + page - 1) / page * page;
	unsigned int sync = 1;

	if (cuMemAlloc(&s->base, length + page - 1) != CUDA_SUCCESS)
		return -ENOMEM;
	s->address = s->base + (page - s->base % page) % page;
	s->capacity = bytes;
	if (cuPointerSetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, s->base) != CUDA_SUCCESS ||
	    cuMemsetD8(s->address, 0, length) != CUDA_SUCCESS ||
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
	for (uint32_t i = 0; i < pool->count; i++) {
		struct allocation *s = &pool->slots[i];
		if (s->fd >= 0) {
			close(s->fd);
			s->fd = -1;
		}
		if (s->base && cuMemFree(s->base) != CUDA_SUCCESS)
			return -EIO;
		s->base = 0;
	}
	return 0;
}

SPA_EXPORT
int pw_rdma_pool_new(const uint32_t *sizes, uint32_t count, struct pw_rdma_pool **out)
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
	for (uint32_t i = 0; i < count; i++) {
		pool->slots[i].fd = -1;
		pool->count++;
		if ((res = allocate(&pool->slots[i], sizes[i], page)) < 0)
			goto fail;
	}
	/* Finish initialization before any peer can observe exported pages. */
	if (cuCtxSynchronize() != CUDA_SUCCESS) {
		res = -EIO;
		goto fail;
	}
	*out = pool;
	return 0;
fail:
	release_slots(pool);
	cuDevicePrimaryCtxRelease(device);
	free(pool);
	return res;
}

SPA_EXPORT
int pw_rdma_pool_export(struct pw_rdma_pool *pool, uint32_t index)
{
	if (!pool || index >= pool->count || pool->failed)
		return -EINVAL;
	if (pool->active)
		return -EBUSY;
	int fd = fcntl(pool->slots[index].fd, F_DUPFD_CLOEXEC, 0);
	return fd < 0 ? -errno : fd;
}

static int resolve(struct pw_rdma_pool *pool, struct pw_rdma_port *port, bool write)
{
	struct spa_buffer *b = port->buffer;
	struct stat st;
	if (!b || !b->datas || b->n_datas != 1 || (b->n_metas && !b->metas) ||
	    spa_buffer_find_meta(b, SPA_META_SyncTimeline) || !port->bytes ||
	    !port->alignment || (port->alignment & (port->alignment - 1)))
		return -EINVAL;
	struct spa_data *d = b->datas;
	struct spa_chunk *c = d->chunk;
	if (d->type != SPA_DATA_DmaBuf || d->data || !c || d->fd < 0 || d->fd > INT_MAX ||
	    !(d->flags & (write ? SPA_DATA_FLAG_WRITABLE : SPA_DATA_FLAG_READABLE)) ||
	    c->offset > d->maxsize || port->bytes > d->maxsize - c->offset ||
	    c->size != (write ? 0 : port->bytes) ||
	    (!write && (c->flags & (SPA_CHUNK_FLAG_EMPTY | SPA_CHUNK_FLAG_CORRUPTED))))
		return -EINVAL;
	if (fstat(d->fd, &st) < 0)
		return -errno;
	for (uint32_t i = 0; i < pool->count; i++) {
		struct allocation *s = &pool->slots[i];
		if (s->dev != st.st_dev || s->ino != st.st_ino)
			continue;
		uint64_t offset = (uint64_t)d->mapoffset + c->offset;
		if (s->chunk || offset + port->bytes > s->capacity ||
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

SPA_EXPORT
int pw_rdma_begin(struct pw_rdma_pool *pool, struct pw_rdma_port *ports,
		uint32_t inputs, uint32_t outputs, bool complete)
{
	int res;
	if (!pool || !ports || !inputs || !outputs || inputs > pool->count ||
	    outputs > pool->count - inputs)
		return -EINVAL;
	if (pool->active || pool->failed)
		return -EBUSY;
	uint32_t count = inputs + outputs;
	for (uint32_t i = 0; i < count; i++)
		ports[i].address = 0;
	if (!complete)
		return -EAGAIN;
	if (!current(pool))
		return -EXDEV;
	for (uint32_t i = 0; i < pool->count; i++)
		pool->slots[i].chunk = NULL;
	for (uint32_t i = 0; i < count; i++) {
		if ((res = resolve(pool, &ports[i], i >= inputs)) < 0)
			goto fail;
		for (uint32_t j = 0; j < i; j++)
			if (ports[i].buffer->datas->chunk == ports[j].buffer->datas->chunk) {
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
	pool->active = true;
	return 0;
fail:
	for (uint32_t i = 0; i < count; i++)
		ports[i].address = 0;
	return res;
}

SPA_EXPORT
int pw_rdma_finish(struct pw_rdma_pool *pool, bool publish)
{
	if (!pool || !pool->active)
		return -EINVAL;
	pool->active = false;
	if (!current(pool) || cuCtxSynchronize() != CUDA_SUCCESS) {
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
int pw_rdma_pool_destroy(struct pw_rdma_pool *pool)
{
	if (!pool || pool->active)
		return -EBUSY;
	pool->failed = true;
	if (!current(pool) || cuCtxSynchronize() != CUDA_SUCCESS ||
	    release_slots(pool) < 0 || cuDevicePrimaryCtxRelease(pool->device) != CUDA_SUCCESS)
		return -EIO;
	free(pool);
	return 0;
}
#endif
