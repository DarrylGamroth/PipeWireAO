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
CUresult cuMemsetD8(CUdeviceptr p, unsigned char value, size_t bytes)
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
CUresult cuCtxSynchronize(void)
{
	test_syncs++;
	return test_failure == 8 ? CUDA_ERROR_UNKNOWN : CUDA_SUCCESS;
}
