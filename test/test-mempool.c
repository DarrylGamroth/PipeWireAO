/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2025 PipeWire authors */
/* SPDX-License-Identifier: MIT */

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pipewire/mem.h>
#include <spa/buffer/buffer.h>

#include "pwtest.h"

#if defined(__LP64__)
_Static_assert(sizeof(struct pw_memblock) == 56 && offsetof(struct pw_memblock, size) == 32,
		"pw_memblock ABI");
_Static_assert(sizeof(struct pw_memmap) == 64 && offsetof(struct pw_memmap, offset) == 24 &&
		offsetof(struct pw_memmap, size) == 32, "pw_memmap ABI");
_Static_assert(sizeof(struct pw_map_range) == 24 && offsetof(struct pw_map_range, offset) == 8 &&
		offsetof(struct pw_map_range, size) == 16, "pw_map_range ABI");
#endif

PWTEST(mempool_issue4884)
{
	/*
	 * See https://gitlab.freedesktop.org/pipewire/pipewire/-/issues/4884. This
	 * test checks if the offset is correctly applied when a mapping is reused.
	 */

	long page_size = sysconf(_SC_PAGESIZE);
	pwtest_errno_ok(page_size);
	pwtest_int_ge(page_size, 8);

	struct pw_mempool *p = pw_mempool_new(NULL);
	pwtest_ptr_notnull(p);

	struct pw_memblock *b = pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE, SPA_DATA_MemFd, 2 * page_size);
	pwtest_ptr_notnull(b);

	struct pw_memmap *m1 = pw_mempool_map_id(p, b->id, PW_MEMMAP_FLAG_READWRITE, page_size / 2, page_size, NULL);
	pwtest_ptr_notnull(m1);
	pwtest_ptr_eq(m1->block, b);

	struct pw_memmap *m2 = pw_mempool_map_id(p, b->id, PW_MEMMAP_FLAG_READWRITE, 3 * page_size / 2, page_size / 2, NULL);
	pwtest_ptr_notnull(m2);
	pwtest_ptr_eq(m2->block, b);

	pwtest_int_eq(SPA_PTRDIFF(m2->ptr, m1->ptr), page_size);

	pw_mempool_destroy(p);

	return PWTEST_PASS;
}

PWTEST(map_range_overflow)
{
	const uint64_t boundary = UINT64_C(1) << 32;
	struct pw_map_range range;
	const uint32_t page = 4096;

	pwtest_int_eq(pw_map_range_init(&range, 0, 0, page), 0);
	pwtest_int_eq(range.size, 0u);
	pwtest_int_eq(pw_map_range_init(&range, page, page, page), 0);
	pwtest_int_eq(range.start, 0u);
	pwtest_int_eq(range.offset, page);
	pwtest_int_eq(range.size, page);
	pwtest_int_eq(pw_map_range_init(&range, 100, page, page), 0);
	pwtest_int_eq(range.start, 100u);
	pwtest_int_eq(range.offset, 0u);
	pwtest_int_eq(range.size, 2u * page);
#if PTRDIFF_MAX > INT32_MAX
	pwtest_int_eq(pw_map_range_init(&range, 1, UINT32_MAX, page), 0);
	pwtest_bool_true(range.size == boundary);
	pwtest_int_eq(pw_map_range_init(&range, page - 1, boundary - page + 2, page), 0);
	pwtest_bool_true(range.size == boundary + page);
	pwtest_int_eq(pw_map_range_init(&range, boundary + 3, page, page), 0);
	pwtest_bool_true(range.offset == boundary);
	pwtest_int_eq(range.start, 3u);
	pwtest_int_eq(range.size, 2u * page);
	pwtest_int_eq(pw_map_range_init(&range, INT64_MAX - 1, 1, page), 0);
	pwtest_int_eq(range.start, page - 2);
#else
	pwtest_int_eq(pw_map_range_init(&range, 0, boundary, page), -EOVERFLOW);
#endif
	pwtest_int_eq(pw_map_range_init(&range, 7, 1, page), 0);
	pwtest_int_eq(pw_map_range_init(&range, 0, 1, 0), -EINVAL);
	pwtest_int_eq(pw_map_range_init(&range, 0, 1, 3), -EINVAL);
	pwtest_int_eq(pw_map_range_init(&range, INT64_MAX, 1, page), -EOVERFLOW);
	pwtest_int_eq(pw_map_range_init(&range, UINT64_MAX, 2, page), -EOVERFLOW);
	pwtest_int_eq(pw_map_range_init(&range, 1, UINT64_MAX, page), -EOVERFLOW);
	pwtest_int_eq(pw_map_range_init(&range, 0, PTRDIFF_MAX, page), -EOVERFLOW);
	pwtest_int_eq(range.start, 7u);
	pwtest_int_eq(range.size, page);
	return PWTEST_PASS;
}

#if defined(__linux__) && PTRDIFF_MAX > INT32_MAX
#define FOUR_GIB (UINT64_C(1) << 32)
#define WIDE_BYTES (UINT64_C(45648) * 45648 * sizeof(float))

PWTEST(mempool_sparse)
{
	struct pw_mempool *p = pw_mempool_new(NULL), *other = pw_mempool_new(NULL);
	struct pw_memblock *b, *imported;
	struct pw_memmap *view, *reused, *alias;
	uint32_t tag[5] = { 2, 3, 5, 7, 11 };
	const uint64_t half = FOUR_GIB / 2;
	const uint64_t offsets[] = { 0, half - 1, half, half + 1, FOUR_GIB - 1,
		FOUR_GIB, FOUR_GIB + 1, WIDE_BYTES - 1 };
	struct stat sb;
	unsigned char *bytes, value;
	int fd, copy;

	pwtest_ptr_notnull(p);
	pwtest_ptr_notnull(other);
	b = pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_MAP |
			PW_MEMBLOCK_FLAG_SEAL, SPA_DATA_MemFd, WIDE_BYTES);
	pwtest_ptr_notnull(b);
	pwtest_ptr_notnull(b->map);
	pwtest_bool_true(b->size == WIDE_BYTES);
	pwtest_bool_true(b->map->size == WIDE_BYTES);
	bytes = b->map->ptr;
	fd = b->fd;
	for (size_t i = 0; i < SPA_N_ELEMENTS(offsets); i++)
		bytes[offsets[i]] = (unsigned char)(i + 1);
	for (size_t i = 0; i < SPA_N_ELEMENTS(offsets); i++) {
		pwtest_int_eq(pread(fd, &value, 1, offsets[i]), 1);
		pwtest_int_eq(value, i + 1);
	}
	pwtest_int_eq(fstat(fd, &sb), 0);
	pwtest_bool_true((uint64_t)sb.st_size == WIDE_BYTES);
	pwtest_bool_true((uint64_t)sb.st_blocks * 512 < WIDE_BYTES / 2);
	pwtest_ptr_eq(pw_mempool_find_ptr(p, bytes + WIDE_BYTES - 1), b);
	pwtest_ptr_null(pw_mempool_find_ptr(p, bytes + WIDE_BYTES));

	/* Reuse a full mapping, then independently mmap a small, unaligned
	 * high-offset window from a duplicate FD and reuse its second page. */
	reused = pw_mempool_map_id(p, b->id, PW_MEMMAP_FLAG_READWRITE,
			FOUR_GIB + 1, 2, NULL);
	pwtest_ptr_notnull(reused);
	pwtest_ptr_eq(reused->ptr, bytes + FOUR_GIB + 1);
	copy = dup(fd);
	pwtest_int_ge(copy, 0);
	imported = pw_mempool_import(other, PW_MEMBLOCK_FLAG_READWRITE, SPA_DATA_MemFd, copy);
	pwtest_ptr_notnull(imported);
	pwtest_bool_true(imported->size == WIDE_BYTES);
	view = pw_memblock_map(imported, PW_MEMMAP_FLAG_READWRITE,
			FOUR_GIB + 1, b->page_size + 4, NULL);
	pwtest_ptr_notnull(view);
	pwtest_bool_true(view->offset == FOUR_GIB + 1);
	pwtest_int_eq(*(unsigned char *)view->ptr, 7);
	alias = pw_memblock_map(imported, PW_MEMMAP_FLAG_READWRITE,
			FOUR_GIB + b->page_size, 4, tag);
	pwtest_ptr_notnull(alias);
	pwtest_ptr_eq(alias->ptr, (unsigned char *)view->ptr + b->page_size - 1);
	pwtest_ptr_eq(pw_mempool_find_tag(other, tag, sizeof(tag)), alias);
	pwtest_int_eq(pw_mempool_remove_id(other, imported->id), 0);
	pw_memmap_free(view);
	*(unsigned char *)alias->ptr = 42;
	pwtest_int_eq(bytes[FOUR_GIB + b->page_size], 42);
	pw_memmap_free(alias);
	pwtest_ptr_null(pw_mempool_find_tag(other, tag, sizeof(tag)));
	pwtest_int_eq(fcntl(copy, F_GETFD), -1);
	pwtest_int_eq(errno, EBADF);

	/* A live imported view retains the original file and mapping. */
	alias = pw_mempool_import_map(other, p, bytes + FOUR_GIB + 1, 2, tag);
	pwtest_ptr_notnull(alias);
	pwtest_ptr_eq(alias->ptr, reused->ptr);
	pwtest_bool_true(alias->offset == FOUR_GIB + 1);
	pwtest_bool_true(alias->block->size == WIDE_BYTES);
	pw_memblock_unref(b);
	pwtest_int_eq(*(unsigned char *)reused->ptr, 7);
	pw_memmap_free(reused);
	pwtest_int_eq(*(unsigned char *)alias->ptr, 7);
	pwtest_int_ge(fcntl(fd, F_GETFD), 0);
	pw_memmap_free(alias);
	pwtest_int_eq(fcntl(fd, F_GETFD), -1);
	pwtest_int_eq(errno, EBADF);
	pwtest_int_eq(mincore(bytes, 1, &value), -1);
	pwtest_int_eq(errno, ENOMEM);
	pw_mempool_destroy(other);
	pw_mempool_destroy(p);
	return PWTEST_PASS;
}

PWTEST(mempool_sparse_window)
{
	struct pw_mempool *p = pw_mempool_new(NULL), *other = pw_mempool_new(NULL);
	struct pw_memblock *b;
	struct pw_memmap *window, *alias;
	unsigned char *bytes, value;
	const uint64_t end = FOUR_GIB + 17;
	uint32_t id;
	int fd;

	pwtest_ptr_notnull(p);
	pwtest_ptr_notnull(other);
	pwtest_ptr_null(pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE,
				SPA_DATA_MemFd, UINT64_MAX));
	pwtest_int_eq(errno, EOVERFLOW);
	pwtest_ptr_null(pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_MAP,
				SPA_DATA_MemFd, INT64_MAX));
	pwtest_int_eq(errno, EOVERFLOW);
	b = pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE, SPA_DATA_MemFd, end);
	pwtest_ptr_notnull(b);
	fd = b->fd;
	window = pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE, FOUR_GIB, 17, NULL);
	pwtest_ptr_notnull(window);
	bytes = window->ptr;
	bytes[16] = 73;
	pwtest_ptr_null(pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE, end, 1, NULL));
	pwtest_int_eq(errno, EINVAL);
	pwtest_ptr_null(pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE, FOUR_GIB, 0, NULL));
	pwtest_int_eq(errno, EINVAL);
	pwtest_ptr_null(pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE, UINT64_MAX, 2, NULL));
	pwtest_int_eq(errno, EOVERFLOW);
	pwtest_ptr_null(pw_memblock_map(b, PW_MEMMAP_FLAG_TWICE, FOUR_GIB, 1, NULL));
	pwtest_int_eq(errno, ENOTSUP);
	pwtest_ptr_null(pw_mempool_import_map(other, p, bytes + 16, 2, NULL));
	pwtest_ptr_null(pw_mempool_find_fd(other, fd));
	alias = pw_mempool_import_map(other, p, bytes + 16, 1, NULL);
	pwtest_ptr_notnull(alias);
	pwtest_ptr_eq(alias->ptr, bytes + 16);
	pwtest_bool_true(alias->offset == end - 1);
	id = alias->block->id;
	pw_memmap_free(window);
	pw_mempool_destroy(p);
	pwtest_int_eq(alias->block->fd, -1);
	pwtest_ptr_null(pw_mempool_map_id(other, id, PW_MEMMAP_FLAG_READ, FOUR_GIB, 1, NULL));
	pwtest_int_eq(*(unsigned char *)alias->ptr, 73);
	pw_memmap_free(alias);
	pwtest_ptr_null(pw_mempool_find_id(other, id));
	pwtest_int_eq(mincore(bytes, 1, &value), -1);
	pwtest_int_eq(errno, ENOMEM);
	pw_mempool_destroy(other);
	return PWTEST_PASS;
}

PWTEST(mempool_mapping_lifetime)
{
	struct pw_mempool *p = pw_mempool_new(NULL);
	struct pw_memblock *b;
	struct pw_memmap *private, *alias;
	const uint32_t page = sysconf(_SC_PAGESIZE);
	unsigned char *data;

	pwtest_ptr_notnull(p);
	b = pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_MAP,
			SPA_DATA_MemFd, page);
	pwtest_ptr_notnull(b);
	data = b->map->ptr;
	data[0] = 1;
	private = pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE | PW_MEMMAP_FLAG_PRIVATE, 0, 1, NULL);
	pwtest_ptr_notnull(private);
	*(unsigned char *)private->ptr = 2;
	pwtest_int_eq(data[0], 1);
	pwtest_ptr_null(pw_mempool_import_map(p, p, private->ptr, 1, NULL));
	pw_memmap_free(private);

	/* Re-import into the same pool must not set the block as its own owner. */
	alias = pw_mempool_import_map(p, p, data, 1, NULL);
	pwtest_ptr_notnull(alias);
	pwtest_ptr_eq(alias->block, b);
	pw_memmap_free(alias);
	pwtest_int_eq(ftruncate(b->fd, 1), 0);
	pwtest_ptr_null(pw_memblock_map(b, PW_MEMMAP_FLAG_READWRITE, 0, 2, NULL));
	pwtest_int_eq(errno, EINVAL);
	pwtest_ptr_null(pw_mempool_import_map(p, p, data, 2, NULL));
	pwtest_int_eq(errno, EINVAL);
	pw_memblock_unref(b);
	pw_mempool_destroy(p);
	return PWTEST_PASS;
}

PWTEST(mempool_sparse_huge_hint)
{
	const uint64_t size = FOUR_GIB + 17;
	const uint32_t huge = 2u * 1024 * 1024;
	struct pw_mempool *p = pw_mempool_new(NULL), *other = pw_mempool_new(NULL);
	struct pw_memblock *b, *imported;
	struct stat sb;

	/* Truncate the sparse object but never reserve a multi-GiB huge mapping. */
	pwtest_ptr_notnull(p);
	pwtest_ptr_notnull(other);
	b = pw_mempool_alloc(p, PW_MEMBLOCK_FLAG_READWRITE | PW_MEMBLOCK_FLAG_HUGE_2MB_HINT,
			SPA_DATA_MemFd, size);
	pwtest_ptr_notnull(b);
	if (b->flags & PW_MEMBLOCK_FLAG_HUGE_PAGES) {
		pwtest_int_eq(b->page_size, huge);
		pwtest_bool_true(b->size == FOUR_GIB + huge);
	} else {
		pwtest_bool_true(b->size == size);
	}
	pwtest_int_eq(fstat(b->fd, &sb), 0);
	pwtest_bool_true((uint64_t)sb.st_size == b->size);
	imported = pw_mempool_import_block(other, b);
	pwtest_ptr_notnull(imported);
	pwtest_bool_true(imported->size == b->size);
	pwtest_int_eq(imported->page_size, b->page_size);
	pw_mempool_destroy(other);
	pw_mempool_destroy(p);
	return PWTEST_PASS;
}
#endif

PWTEST(mempool_huge_page_hint_falls_back)
{
	const uint32_t huge_page_size = 2U * 1024U * 1024U;
	const uint32_t requested_size = 4096U;
	long normal_page_size = sysconf(_SC_PAGESIZE);
	struct pw_mempool *p;
	struct pw_memblock *b;

	pwtest_errno_ok(normal_page_size);
	p = pw_mempool_new(NULL);
	pwtest_ptr_notnull(p);

	b = pw_mempool_alloc(p,
			PW_MEMBLOCK_FLAG_READWRITE |
			PW_MEMBLOCK_FLAG_SEAL |
			PW_MEMBLOCK_FLAG_MAP |
			PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
			PW_MEMBLOCK_FLAG_HUGE_2MB_HINT,
			SPA_DATA_MemFd, requested_size);
	pwtest_ptr_notnull(b);
	pwtest_ptr_notnull(b->map);
	if (SPA_FLAG_IS_SET(b->flags, PW_MEMBLOCK_FLAG_HUGE_PAGES)) {
		pwtest_int_eq(b->page_size, huge_page_size);
		pwtest_int_eq(b->size, huge_page_size);
	} else {
		pwtest_int_eq(b->page_size, (uint32_t) normal_page_size);
		pwtest_int_eq(b->size, requested_size);
	}

	pw_mempool_destroy(p);

	return PWTEST_PASS;
}

PWTEST(mempool_conflicting_huge_page_hints_fall_back)
{
	const uint32_t requested_size = 4096U;
	long normal_page_size = sysconf(_SC_PAGESIZE);
	struct pw_mempool *p;
	struct pw_memblock *b;

	pwtest_errno_ok(normal_page_size);
	p = pw_mempool_new(NULL);
	pwtest_ptr_notnull(p);

	b = pw_mempool_alloc(p,
			PW_MEMBLOCK_FLAG_READWRITE |
			PW_MEMBLOCK_FLAG_MAP |
			PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
			PW_MEMBLOCK_FLAG_HUGE_2MB_HINT |
			PW_MEMBLOCK_FLAG_HUGE_1GB_HINT,
			SPA_DATA_MemFd, requested_size);
	pwtest_ptr_notnull(b);
	pwtest_bool_false(SPA_FLAG_IS_SET(b->flags, PW_MEMBLOCK_FLAG_HUGE_PAGES));
	pwtest_int_eq(b->page_size, (uint32_t) normal_page_size);
	pwtest_int_eq(b->size, requested_size);

	pw_mempool_destroy(p);

	return PWTEST_PASS;
}

PWTEST(mempool_import_preserves_huge_page_size)
{
	const uint32_t huge_page_size = 2U * 1024U * 1024U;
	struct pw_mempool *source_pool, *import_pool;
	struct pw_memblock *source, *imported;
	struct pw_memmap *map;
	struct pw_map_range range;

	source_pool = pw_mempool_new(NULL);
	import_pool = pw_mempool_new(NULL);
	pwtest_ptr_notnull(source_pool);
	pwtest_ptr_notnull(import_pool);

	source = pw_mempool_alloc(source_pool,
			PW_MEMBLOCK_FLAG_READWRITE |
			PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
			PW_MEMBLOCK_FLAG_HUGE_2MB_HINT,
			SPA_DATA_MemFd, 4096U);
	pwtest_ptr_notnull(source);
	if (!SPA_FLAG_IS_SET(source->flags, PW_MEMBLOCK_FLAG_HUGE_PAGES)) {
		pw_mempool_destroy(import_pool);
		pw_mempool_destroy(source_pool);
		return PWTEST_SKIP;
	}

	imported = pw_mempool_import_block(import_pool, source);
	pwtest_ptr_notnull(imported);
	pwtest_bool_true(SPA_FLAG_IS_SET(imported->flags,
			PW_MEMBLOCK_FLAG_HUGE_PAGES));
	pwtest_int_eq(imported->page_size, huge_page_size);
	pwtest_int_eq(pw_map_range_init(&range, 4096U, 4096U,
			imported->page_size), 0);
	pwtest_int_eq(range.offset, 0U);
	pwtest_int_eq(range.start, 4096U);
	pwtest_int_eq(range.size, huge_page_size);
	map = pw_memblock_map(imported, PW_MEMMAP_FLAG_READWRITE,
			4096U, 4096U, NULL);
	pwtest_ptr_notnull(map);
	pwtest_ptr_eq(map->block, imported);
	pwtest_int_eq(pw_memmap_free(map), 0);

	pw_mempool_destroy(import_pool);
	pw_mempool_destroy(source_pool);
	return PWTEST_PASS;
}

PWTEST_SUITE(pw_mempool)
{
	pwtest_add(mempool_issue4884, PWTEST_NOARG);
	pwtest_add(map_range_overflow, PWTEST_NOARG);
#if defined(__linux__) && PTRDIFF_MAX > INT32_MAX
	pwtest_add(mempool_sparse, PWTEST_NOARG);
	pwtest_add(mempool_sparse_window, PWTEST_NOARG);
	pwtest_add(mempool_mapping_lifetime, PWTEST_NOARG);
	pwtest_add(mempool_sparse_huge_hint, PWTEST_NOARG);
#endif
	pwtest_add(mempool_huge_page_hint_falls_back, PWTEST_NOARG);
	pwtest_add(mempool_conflicting_huge_page_hints_fall_back, PWTEST_NOARG);
	pwtest_add(mempool_import_preserves_huge_page_size, PWTEST_NOARG);

	return PWTEST_PASS;
}
