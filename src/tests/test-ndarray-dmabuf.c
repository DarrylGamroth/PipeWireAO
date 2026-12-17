/* PipeWire */
/* SPDX-License-Identifier: MIT */

#include <fcntl.h>
#include <linux/dma-heap.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pipewire/ndarray-dmabuf.h>

int main(void)
{
	int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (heap < 0)
		return errno == ENOENT || errno == EACCES || errno == EPERM ? 77 : 1;

	struct spa_data planes[2];
	struct spa_buffer buffers[2];
	struct pw_buffer loans[2], *ports[2];
	struct ndarray_access access;
	long page = sysconf(_SC_PAGESIZE);
	spa_assert_se(page > 0 && page <= UINT32_MAX);
	for (unsigned i = 0; i < 2; i++) {
		struct dma_heap_allocation_data alloc = {
			.len = page, .fd_flags = O_RDWR | O_CLOEXEC,
		};
		spa_assert_se(ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc) == 0);
		planes[i] = (struct spa_data) {
			.type = SPA_DATA_DmaBuf,
			.flags = SPA_DATA_FLAG_MAPPABLE | SPA_DATA_FLAG_READWRITE,
			.fd = alloc.fd, .maxsize = page,
			.data = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, alloc.fd, 0),
		};
		spa_assert_se(planes[i].data != MAP_FAILED);
		buffers[i] = (struct spa_buffer) { .n_datas = 1, .datas = &planes[i] };
		loans[i] = (struct pw_buffer) { .buffer = &buffers[i] };
		ports[i] = &loans[i];
	}
	close(heap);

	spa_assert_se(ndarray_begin_access(&access, NULL, 0, ports, 1) == 0);
	((float *)planes[0].data)[3] = 1.25f;
	spa_assert_se(ndarray_end_access(&access) == 0);
	spa_assert_se(ndarray_begin_access(&access, ports, 1, ports + 1, 1) == 0);
	((float *)planes[1].data)[5] = ((float *)planes[0].data)[3] * 2;
	spa_assert_se(ndarray_end_access(&access) == 0);
	spa_assert_se(ndarray_begin_access(&access, ports + 1, 1, NULL, 0) == 0);
	spa_assert_se(((float *)planes[1].data)[5] == 2.5f);
	spa_assert_se(ndarray_end_access(&access) == 0);
	for (unsigned i = 0; i < 2; i++) {
		munmap(planes[i].data, page);
		close(planes[i].fd);
	}
	return 0;
}
