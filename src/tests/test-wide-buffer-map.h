/* SPDX-License-Identifier: MIT */
/* Shared stream and filter mapping fixture for Linux LP64. */
#include <unistd.h>

static void check_wide_buffer_map(void *object,
		int (*use)(void *, struct spa_buffer **, uint32_t))
{
	const uint64_t high = UINT64_C(1) << 32;
	const uint32_t page = sysconf(_SC_PAGESIZE);
	struct pw_mempool *pool = pw_mempool_new(NULL);
	struct pw_memblock *block;
	struct pw_memmap *borrowed;
	struct spa_data planes[3];
	struct spa_buffer first = { .n_datas = 2, .datas = planes };
	struct spa_buffer second = { .n_datas = 1, .datas = &planes[2] };
	struct spa_buffer *buffers[] = { &first, &second };
	unsigned char value, *ptr;

	spa_assert_se(pool != NULL);
	block = pw_mempool_alloc(pool, PW_MEMBLOCK_FLAG_READWRITE, SPA_DATA_MemFd, high + page);
	spa_assert_se(block != NULL);
	borrowed = pw_memblock_map(block, PW_MEMMAP_FLAG_READWRITE, 0, page, NULL);
	spa_assert_se(borrowed != NULL);
	planes[0] = (struct spa_data) {
		.type = SPA_DATA_MemFd, .fd = block->fd, .mapoffset = high + 1,
		.maxsize = page - 1, .flags = SPA_DATA_FLAG_MAPPABLE | SPA_DATA_FLAG_READWRITE,
	};
	planes[1] = planes[0];
	planes[1].data = borrowed->ptr;
	planes[1].mapoffset = 0;
	planes[2] = planes[0];
	planes[2].maxsize++;

	/* Fail after the first mapping, both within a slot and across slots. */
	first.n_datas = 3;
	spa_assert_se(use(object, buffers, 1) == -EINVAL);
	spa_assert_se(planes[0].data == NULL && planes[1].data == borrowed->ptr);
	first.n_datas = 2;
	spa_assert_se(use(object, buffers, 2) == -EINVAL);
	spa_assert_se(planes[0].data == NULL && planes[1].data == borrowed->ptr);

	spa_assert_se(use(object, buffers, 1) == 0);
	ptr = planes[0].data;
	spa_assert_se(ptr != NULL);
	ptr[0] = 91;
	spa_assert_se(pread(block->fd, &value, 1, high + 1) == 1 && value == 91);
	spa_assert_se(use(object, NULL, 0) == 0);
	spa_assert_se(planes[0].data == NULL && planes[1].data == borrowed->ptr);
	spa_assert_se(mincore(ptr - 1, 1, &value) == -1 && errno == ENOMEM);
	spa_assert_se(mincore(borrowed->ptr, 1, &value) == 0);

	/* Map the complete wide plane, then fail an aggregate length check. */
	planes[0].mapoffset = 0;
	planes[0].maxsize = high + page;
	planes[1].maxsize = UINT64_MAX;
	spa_assert_se(use(object, buffers, 1) == -EOVERFLOW);
	spa_assert_se(planes[0].data == NULL && planes[1].data == borrowed->ptr);
	first.n_datas = 1;
	spa_assert_se(use(object, buffers, 1) == 0);
	ptr = planes[0].data;
	spa_assert_se(ptr[high + 1] == 91);
	ptr[high + page - 1] = 73;
	spa_assert_se(pread(block->fd, &value, 1, high + page - 1) == 1 && value == 73);
	spa_assert_se(use(object, NULL, 0) == 0);
	spa_assert_se(mincore(ptr + high, 1, &value) == -1 && errno == ENOMEM);
	pw_memmap_free(borrowed);
	pw_memblock_unref(block);
	pw_mempool_destroy(pool);
}
