/* PipeWire */
/* SPDX-License-Identifier: MIT */
/* Link this CPU double directly with rdma.c. Never install it as libcuda. */
#include <cuda.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int test_flushes, test_syncs, test_failure, test_allocations;
CUresult cuCtxGetCurrent(CUcontext *p)
{
	*p = (CUcontext)(uintptr_t)(test_failure == 1 ? 2 : 1);
	return CUDA_SUCCESS;
}
CUresult cuCtxGetDevice(CUdevice *p) { *p = 0; return CUDA_SUCCESS; }
CUresult cuDevicePrimaryCtxRetain(CUcontext *ctx, CUdevice dev)
{
	*ctx = (CUcontext)(uintptr_t)1;
	return CUDA_SUCCESS;
}
CUresult cuDevicePrimaryCtxRelease(CUdevice dev) { return CUDA_SUCCESS; }
CUresult cuDeviceGetAttribute(int *v, CUdevice_attribute a, CUdevice dev)
{
	switch (a) {
	case CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED: *v = test_failure != 2; break;
	case CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED: *v = test_failure != 3; break;
	case CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING:
		*v = test_failure == 4 ? CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER : 0;
		break;
	case CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS:
		*v = test_failure == 5 ? 0 : CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST;
		break;
	default: return CUDA_ERROR_INVALID_VALUE;
	}
	return CUDA_SUCCESS;
}
CUresult cuMemAlloc(CUdeviceptr *p, size_t bytes)
{
	/* Reserve our own page-aligned range. Keep the length outside exported pages. */
	size_t page = sysconf(_SC_PAGESIZE);
	char *base = mmap(NULL, page + bytes, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) return CUDA_ERROR_OUT_OF_MEMORY;
	*(size_t *)base = page + bytes;
	*p = (uintptr_t)(base + page);
	test_allocations++;
	return CUDA_SUCCESS;
}
CUresult cuMemFree(CUdeviceptr p)
{
	char *base = (char *)(uintptr_t)p - sysconf(_SC_PAGESIZE);
	if (munmap(base, *(size_t *)base)) return CUDA_ERROR_UNKNOWN;
	test_allocations--;
	return CUDA_SUCCESS;
}
CUresult cuPointerSetAttribute(const void *value, CUpointer_attribute a, CUdeviceptr ptr)
{
	return a == CU_POINTER_ATTRIBUTE_SYNC_MEMOPS && *(const unsigned *)value == 1
		? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}
CUresult cuMemsetD8Async(CUdeviceptr p, unsigned char value, size_t bytes, CUstream stream)
{
	memset((void *)(uintptr_t)p, value, bytes);
	return CUDA_SUCCESS;
}
CUresult cuMemGetHandleForAddressRange(void *out, CUdeviceptr p, size_t bytes,
		CUmemRangeHandleType type, unsigned long long flags)
{
	if (type != CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD ||
	    flags != CU_MEM_RANGE_FLAG_DMA_BUF_MAPPING_TYPE_PCIE ||
	    (test_failure == 6 && test_allocations == 2))
		return CUDA_ERROR_INVALID_VALUE;
	int fd = memfd_create("rdma-test", MFD_CLOEXEC);
	if (fd < 0) return CUDA_ERROR_OUT_OF_MEMORY;
	*(int *)out = fd;
	/* Only replace the pages reserved above for this allocation. */
	size_t page = sysconf(_SC_PAGESIZE);
	if (p % page || bytes > *(size_t *)(uintptr_t)(p - page) - page ||
	    ftruncate(fd, bytes) < 0 ||
	    mmap((void *)(uintptr_t)p, bytes, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED)
		return CUDA_ERROR_UNKNOWN;
	return CUDA_SUCCESS;
}
CUresult cuFlushGPUDirectRDMAWrites(CUflushGPUDirectRDMAWritesTarget target,
		CUflushGPUDirectRDMAWritesScope scope)
{
	test_flushes++;
	return test_failure == 7 || target != CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX ||
		scope != CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
}
/* Complete queued transfers only when their own stream is synchronized. */
struct CUstream_st {
	struct transfer {
		void *dst;
		const void *src;
		size_t bytes;
	} pending[16];
	unsigned count;
};

static CUresult enqueue(CUstream stream, void *dst, const void *src, size_t bytes)
{
	if (!stream || stream->count >= 16)
		return CUDA_ERROR_INVALID_VALUE;
	stream->pending[stream->count++] = (struct transfer){ dst, src, bytes };
	return CUDA_SUCCESS;
}

CUstream test_last_stream;
CUresult cuStreamCreate(CUstream *stream, unsigned flags)
{
	if (flags != CU_STREAM_NON_BLOCKING || test_failure == 9)
		return CUDA_ERROR_INVALID_VALUE;
	*stream = calloc(1, sizeof(**stream));
	return *stream ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY;
}
CUresult cuStreamDestroy(CUstream stream)
{
	free(stream);
	return CUDA_SUCCESS;
}
CUresult cuStreamSynchronize(CUstream stream)
{
	if (!stream) return CUDA_ERROR_INVALID_VALUE;
	test_last_stream = stream;
	test_syncs++;
	if (test_failure == 8)
		return CUDA_ERROR_UNKNOWN;
	for (unsigned i = 0; i < stream->count; i++) {
		struct transfer *t = &stream->pending[i];
		memcpy(t->dst, t->src, t->bytes);
	}
	stream->count = 0;
	return CUDA_SUCCESS;
}
CUresult cuMemAllocHost(void **p, size_t bytes)
{
	*p = malloc(bytes);
	return *p ? CUDA_SUCCESS : CUDA_ERROR_OUT_OF_MEMORY;
}
CUresult cuMemFreeHost(void *p) { free(p); return CUDA_SUCCESS; }
CUresult cuCtxPushCurrent(CUcontext ctx) { return CUDA_SUCCESS; }
CUresult cuCtxPopCurrent(CUcontext *ctx) { return cuCtxGetCurrent(ctx); }
CUresult cuMemcpyDtoHAsync(void *dst, CUdeviceptr src, size_t bytes, CUstream stream)
{
	return enqueue(stream, dst, (void *)(uintptr_t)src, bytes);
}
CUresult cuMemcpyHtoDAsync(CUdeviceptr dst, const void *src, size_t bytes, CUstream stream)
{
	if (test_failure == 10) return CUDA_ERROR_UNKNOWN;
	return enqueue(stream, (void *)(uintptr_t)dst, src, bytes);
}
