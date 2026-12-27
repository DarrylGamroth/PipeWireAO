/* PipeWire */
/* SPDX-License-Identifier: MIT */
#include <pipewire/rdma.h>
#undef NDEBUG
#include <assert.h>
#include <cuda.h>
extern CUstream test_last_stream;
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

extern int test_flushes, test_syncs, test_failure, test_allocations;

int main(void)
{
	struct pw_rdma_pool *pool;
	uint32_t sizes[] = { 64, 32, 16 };
	for (int i = 1; i <= 6; i++) {
		if (i == 4) continue;
		test_failure = i;
		assert(pw_rdma_pool_new(sizes, 3, &pool) < 0 && !pool && test_allocations == 0);
	}
	test_failure = 9;
	assert(pw_rdma_pool_new(sizes, 3, &pool) == -EIO && !pool);
	test_failure = 8;
	assert(pw_rdma_pool_new(sizes, 3, &pool) == -EIO && !test_allocations);
	test_failure = 0;
	assert(pw_rdma_pool_new(sizes, 3, &pool) == 0);
	struct spa_chunk chunks[3] = { { .offset = 4, .size = 8 }, {0}, {0} };
	struct spa_data data[3];
	struct spa_buffer buffers[3];
	struct pw_rdma_port ports[3];
	for (int i = 0; i < 3; i++) {
		int fd = pw_rdma_pool_export(pool, i);
		assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
		data[i] = (struct spa_data){ .type = SPA_DATA_DmaBuf, .flags = SPA_DATA_FLAG_READWRITE,
			.fd = fd, .mapoffset = 4, .maxsize = sizes[i] - 4, .chunk = &chunks[i] };
		buffers[i] = (struct spa_buffer){ .n_datas = 1, .datas = &data[i] };
		ports[i] = (struct pw_rdma_port){ .buffer = &buffers[i], .bytes = 8, .alignment = 4 };
	}
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, false) == -EAGAIN);
	int saved = data[1].fd;
	data[1].fd = dup(data[0].fd);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0 && !ports[0].address);
	close(data[1].fd);
	data[1].fd = saved;
	data[2].chunk = data[1].chunk;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == -EINVAL);
	data[2].chunk = &chunks[2];
	data[2].mapoffset = 12;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0);
	data[2].mapoffset = 1;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0);
	data[2].mapoffset = 4;
	struct spa_meta timeline = { .type = SPA_META_SyncTimeline };
	buffers[0].metas = &timeline;
	buffers[0].n_metas = 1;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0);
	buffers[0].n_metas = 0;
	chunks[0].flags = SPA_CHUNK_FLAG_CORRUPTED;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0);
	chunks[0].flags = 0;
	saved = data[0].fd;
	data[0].fd = open("/dev/null", O_RDONLY);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == -EXDEV);
	close(data[0].fd);
	data[0].fd = saved;
	assert(test_flushes == 0);
	test_failure = 7;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == -EIO && !ports[2].address);
	test_failure = 0;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == 0 && test_flushes == 2);
	assert(ports[0].address % sysconf(_SC_PAGESIZE) == 8);
	assert(pw_rdma_pool_destroy(pool) == -EBUSY);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == -EBUSY);
	struct pw_rdma_pool *other;
	assert(pw_rdma_pool_new(sizes, 3, &other) == 0);
	assert(ports[0].stream && ports[0].stream == ports[2].stream);
	assert((uintptr_t)test_last_stream != ports[0].stream);
	assert(pw_rdma_pool_destroy(other) == 0);
	assert(pw_rdma_finish(pool, false) == 0 && !chunks[1].size && !chunks[2].size);
	assert((uintptr_t)test_last_stream == ports[0].stream);
	assert(pw_rdma_finish(pool, true) < 0);
	float request[2] = { 0.5f, -1.25f }, response[2];
	extern int test_peer_transfer_at(int, void *, size_t, bool, size_t);
	assert(test_peer_transfer_at(data[0].fd, request, sizeof(request), true, 8) == 0);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == 0);
	/* The CPU double maps the simulated device addresses into this process. */
	for (int i = 0; i < 2; i++)
		for (int k = 1; k <= 2; k++)
			((float *)(uintptr_t)ports[k].address)[i] =
				((float *)(uintptr_t)ports[0].address)[i] * k;
	assert(!chunks[1].size && !chunks[2].size);
	assert(pw_rdma_finish(pool, true) == 0 && chunks[1].size == 8 && chunks[2].size == 8);
	for (int k = 1; k <= 2; k++) {
		assert(test_peer_transfer_at(data[k].fd, response, sizeof(response), false, 4) == 0);
		assert(response[0] == request[0] * k && response[1] == request[1] * k);
	}
	chunks[1].size = chunks[2].size = 0;
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == 0);
	test_failure = 8;
	assert(pw_rdma_finish(pool, true) == -EIO && !chunks[1].size && !chunks[2].size);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) < 0);
	for (int i = 0; i < 3; i++) close(data[i].fd);
	assert(pw_rdma_pool_destroy(pool) < 0 && test_allocations == 3);
	test_failure = 0;
	assert(pw_rdma_pool_destroy(pool) == 0 && !test_allocations);

	test_failure = 4;
	int flushes = test_flushes;
	assert(pw_rdma_pool_new(sizes, 3, &pool) == 0);
	for (int i = 0; i < 3; i++)
		data[i].fd = pw_rdma_pool_export(pool, i);
	assert(pw_rdma_begin_stream(pool, ports, 1, 2, true) == 0 && test_flushes == flushes);
	assert(pw_rdma_finish(pool, false) == 0);
	for (int i = 0; i < 3; i++) close(data[i].fd);
	assert(pw_rdma_pool_destroy(pool) == 0 && !test_allocations);
}
