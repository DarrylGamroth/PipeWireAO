/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2018 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include "config.h"

#include <string.h>
#include <stddef.h>
#include <stdio.h>
#include <errno.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/vfs.h>
#ifndef HUGETLBFS_MAGIC
#define HUGETLBFS_MAGIC 0x958458f6
#endif
#endif

#include <spa/utils/atomic.h>
#include <spa/utils/cleanup.h>
#include <spa/utils/list.h>
#include <spa/buffer/buffer.h>

#define PW_API_MEM SPA_EXPORT
#include <pipewire/log.h>
#include <pipewire/map.h>
#include <pipewire/mem.h>

PW_LOG_TOPIC_EXTERN(log_mem);
#define PW_LOG_TOPIC_DEFAULT log_mem

#if !defined(HAVE_MEMFD_CREATE) && defined(SYS_memfd_create)
/*
 * No glibc wrappers exist for memfd_create(2), so provide our own.
 *
 * Also define memfd fcntl sealing macros. While they are already
 * defined in the kernel header file <linux/fcntl.h>, that file as
 * a whole conflicts with the original glibc header <fnctl.h>.
 */

static inline int memfd_create(const char *name, unsigned int flags)
{
	return syscall(SYS_memfd_create, name, flags);
}

#define HAVE_MEMFD_CREATE 1
#endif

#ifndef MAP_LOCKED
#define MAP_LOCKED 0
#endif

/* memfd_create(2) flags */

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC       0x0001U
#endif

#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif

#ifndef MFD_HUGETLB
#define MFD_HUGETLB 0x0004U
#endif

#ifndef MFD_HUGE_SHIFT
#define MFD_HUGE_SHIFT 26
#endif

#ifndef MFD_HUGE_2MB
#define MFD_HUGE_2MB (21U << MFD_HUGE_SHIFT)
#endif

#ifndef MFD_HUGE_1GB
#define MFD_HUGE_1GB (30U << MFD_HUGE_SHIFT)
#endif

#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 0x0008U
#endif

#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U
#endif

#ifdef HAVE_MEMFD_CREATE
static int pw_memfd_create(const char *name, unsigned int flags)
{
	int res;

	res = memfd_create(name, flags);

	if (res == -1 && errno == EINVAL && flags & MFD_NOEXEC_SEAL)
		res = memfd_create(name, flags & ~MFD_NOEXEC_SEAL);

	return res;
}

static unsigned int memblock_huge_memfd_flags(enum pw_memblock_flags flags)
{
	unsigned int result = MFD_HUGETLB;

	if (flags & PW_MEMBLOCK_FLAG_HUGE_2MB_HINT)
		result |= MFD_HUGE_2MB;
	else if (flags & PW_MEMBLOCK_FLAG_HUGE_1GB_HINT)
		result |= MFD_HUGE_1GB;
	return result;
}

static uint32_t memfd_huge_page_size(int fd)
{
#ifdef __linux__
	{
		struct statfs stat;

		if (fstatfs(fd, &stat) == 0 && stat.f_type == HUGETLBFS_MAGIC &&
		    stat.f_bsize > 0 &&
		    (uint64_t)stat.f_bsize <= UINT32_MAX)
			return (uint32_t)stat.f_bsize;
	}
#endif
	return 0;
}
#endif

/* fcntl() seals-related flags */

#ifndef F_LINUX_SPECIFIC_BASE
#define F_LINUX_SPECIFIC_BASE 1024
#endif

#ifndef F_ADD_SEALS
#define F_ADD_SEALS (F_LINUX_SPECIFIC_BASE + 9)
#define F_GET_SEALS (F_LINUX_SPECIFIC_BASE + 10)

#define F_SEAL_SEAL     0x0001	/* prevent further seals from being set */
#define F_SEAL_SHRINK   0x0002	/* prevent file from shrinking */
#define F_SEAL_GROW     0x0004	/* prevent file from growing */
#define F_SEAL_WRITE    0x0008	/* prevent writes */
#endif

#define pw_mempool_emit(p,m,v,...) spa_hook_list_call(&p->listener_list, struct pw_mempool_events, m, v, ##__VA_ARGS__)
#define pw_mempool_emit_destroy(p)	pw_mempool_emit(p, destroy, 0)
#define pw_mempool_emit_added(p,b)	pw_mempool_emit(p, added, 0, b)
#define pw_mempool_emit_removed(p,b)	pw_mempool_emit(p, removed, 0, b)

#define memblock_emit(b,m,v,...) spa_hook_list_call(&b->listener_list, struct memblock_events, m, v, ##__VA_ARGS__)
#define memblock_emit_invalidated(b)	memblock_emit(b, invalidated, 0)

struct mempool {
	struct pw_mempool this;

	struct spa_hook_list listener_list;

	struct pw_map map;		/* map memblock to id */
	struct spa_list blocks;		/* list of memblock */
	uint32_t pagesize;
};

struct memblock {
	struct pw_memblock this;
	struct spa_list link;		/* link in mempool */
	struct spa_list mappings;	/* list of struct mapping */
	struct spa_list memmaps;	/* list of struct memmap */
	struct memblock *owner;		/* owner of fd, if another memblock */
	struct spa_hook owner_listener;	/* listen for fd owner memblock events */
	struct spa_hook_list listener_list;
};

struct memblock_events {
#define VERSION_MEMBLOCK_EVENTS	0
	uint32_t version;
	void (*invalidated) (void *data);
};

/* a mapped region of a block */
struct mapping {
	struct memblock *block;
	int ref;
	uint64_t offset;
	uint64_t size;
	enum pw_memmap_flags flags;
	struct spa_list link;
	void *ptr;
};

/* a reference to a (part of a) mapped region */
struct memmap {
	struct pw_memmap this;
	struct mapping *mapping;
	struct spa_list link;
};

SPA_EXPORT
struct pw_mempool *pw_mempool_new(struct pw_properties *props)
{
	struct mempool *impl;
	struct pw_mempool *this;

	impl = calloc(1, sizeof(struct mempool));
	if (impl == NULL)
		return NULL;

	this = &impl->this;
	this->props = props;

	impl->pagesize = sysconf(_SC_PAGESIZE);

	pw_log_debug("%p: new pagesize:%" PRIu32 "", this, impl->pagesize);

	spa_hook_list_init(&impl->listener_list);
	pw_map_init(&impl->map, 64, 64);
	spa_list_init(&impl->blocks);

	return this;
}

SPA_EXPORT
void pw_mempool_clear(struct pw_mempool *pool)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	pw_log_debug("%p: clear", pool);

	spa_list_consume(b, &impl->blocks, link)
		pw_memblock_free(&b->this);
	pw_map_reset(&impl->map);
}

SPA_EXPORT
void pw_mempool_destroy(struct pw_mempool *pool)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);

	pw_log_debug("%p: destroy", pool);

	pw_mempool_emit_destroy(impl);

	pw_mempool_clear(pool);

	spa_hook_list_clean(&impl->listener_list);

	pw_map_clear(&impl->map);
	pw_properties_free(pool->props);
	free(impl);
}

SPA_EXPORT
void pw_mempool_add_listener(struct pw_mempool *pool,
			     struct spa_hook *listener,
			     const struct pw_mempool_events *events,
			     void *data)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	spa_hook_list_append(&impl->listener_list, listener, events, data);
}

static struct mapping *memblock_find_mapping(struct memblock *b,
		enum pw_memmap_flags flags, uint64_t offset, uint64_t size)
{
	struct mapping *m;

	spa_list_for_each(m, &b->mappings, link) {
		if (m->flags == flags && offset >= m->offset &&
		    size <= m->size && offset - m->offset <= m->size - size)
			return m;
	}
	return NULL;
}

static struct mapping *memblock_map(struct memblock *b, enum pw_memmap_flags flags,
		const struct pw_map_range *range)
{
	struct mapping *m;
	int prot = 0, fl = (flags & PW_MEMMAP_FLAG_PRIVATE) ? MAP_PRIVATE : MAP_SHARED;

	if (flags & PW_MEMMAP_FLAG_READ)
		prot |= PROT_READ;
	if (flags & PW_MEMMAP_FLAG_WRITE)
		prot |= PROT_WRITE;
	if (flags & PW_MEMMAP_FLAG_LOCKED)
		fl |= MAP_LOCKED;

	m = calloc(1, sizeof(*m));
	if (m == NULL)
		return NULL;
	m->ptr = mmap(NULL, (size_t)range->size, prot, fl, b->this.fd, (off_t)range->offset);
	if (m->ptr == MAP_FAILED) {
		int err = errno;
		pw_log_error("%p: failed to mmap fd:%d offset:%"PRIu64" size:%"PRIu64": %m",
				b->this.pool, b->this.fd, range->offset, range->size);
		free(m);
		errno = err;
		return NULL;
	}
	m->block = b;
	m->offset = range->offset;
	m->size = range->size;
	m->flags = flags;
	spa_list_append(&b->mappings, &m->link);
	return m;
}

static void mapping_free(struct mapping *m)
{
	if (munmap(m->ptr, (size_t)m->size) < 0)
		pw_log_warn("failed to unmap %p size:%"PRIu64": %m", m->ptr, m->size);
	if (m->block)
		spa_list_remove(&m->link);
	free(m);
}

/* Check the current file length even when an earlier mmap covers the range.
 * Page padding and a file shrunk since import are not usable storage. */
static int check_file_range(struct pw_memblock *block, uint64_t offset, uint64_t size)
{
	struct stat sb;

	if (block->fd == -1 || size == 0)
		return -EINVAL;
	if (block->flags & PW_MEMBLOCK_FLAG_UNMAPPABLE)
		return -EPERM;
	if (fstat(block->fd, &sb) < 0)
		return -errno;
	if (sb.st_size < 0 || offset > (uint64_t)sb.st_size ||
	    size > (uint64_t)sb.st_size - offset)
		return -EINVAL;
	return 0;
}

static struct pw_memmap *memmap_new(struct memblock *b, struct mapping *m,
		uint64_t offset, uint64_t size, uint32_t tag[5])
{
	struct memmap *mm = calloc(1, sizeof(*mm));

	if (mm == NULL) {
		if (m->ref == 0)
			mapping_free(m);
		return NULL;
	}

	/* Each view keeps its block alive, including when it reuses the default
	 * mapping. An imported view also retains the mapping's original owner. */
	b->this.ref++;
	if (m->block != b)
		m->block->this.ref++;
	m->ref++;
	mm->mapping = m;
	mm->this.block = &b->this;
	mm->this.flags = m->flags;
	mm->this.offset = offset;
	mm->this.size = size;
	mm->this.ptr = SPA_PTROFF(m->ptr, offset - m->offset, void);
	if (tag)
		memcpy(mm->this.tag, tag, sizeof(mm->this.tag));
	spa_list_append(&b->memmaps, &mm->link);

	pw_log_debug("%p: block:%p fd:%d map:%p ptr:%p offset:%"PRIu64" size:%"PRIu64" ref:%d",
			b->this.pool, &b->this, b->this.fd, m, mm->this.ptr, offset, size, m->ref);
	return &mm->this;
}

SPA_EXPORT
struct pw_memmap * pw_memblock_map(struct pw_memblock *block,
		enum pw_memmap_flags flags, uint64_t offset, uint64_t size, uint32_t tag[5])
{
	struct memblock *b = SPA_CONTAINER_OF(block, struct memblock, this);
	struct mempool *p = SPA_CONTAINER_OF(block->pool, struct mempool, this);
	struct mapping *m;
	struct pw_map_range range;
	int res;

	if (flags & PW_MEMMAP_FLAG_TWICE) {
		errno = ENOTSUP;
		return NULL;
	}
	res = pw_map_range_init(&range, offset, size,
			block->page_size != 0 ? block->page_size : p->pagesize);
	if (res >= 0)
		res = check_file_range(block, offset, size);
	if (res < 0) {
		errno = -res;
		return NULL;
	}

	m = memblock_find_mapping(b, flags, offset, size);
	if (m == NULL && (m = memblock_map(b, flags, &range)) == NULL)
		return NULL;
	return memmap_new(b, m, offset, size, tag);
}

SPA_EXPORT
struct pw_memmap * pw_mempool_map_id(struct pw_mempool *pool,
		uint32_t id, enum pw_memmap_flags flags, uint64_t offset, uint64_t size, uint32_t tag[5])
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	b = pw_map_lookup(&impl->map, id);
	if (b == NULL) {
		errno = ENOENT;
		return NULL;
	}
	return pw_memblock_map(&b->this, flags, offset, size, tag);
}

SPA_EXPORT
int pw_memmap_free(struct pw_memmap *map)
{
	struct memmap *mm;
	struct mapping *m;
	struct pw_memblock *block;
	struct memblock *owner;

	if (map == NULL)
		return 0;

	mm = SPA_CONTAINER_OF(map, struct memmap, this);
	block = map->block;
	m = mm->mapping;
	owner = m->block;
	spa_list_remove(&mm->link);
	if (--m->ref == 0)
		mapping_free(m);
	if (owner && &owner->this != block)
		pw_memblock_unref(&owner->this);
	/* The allocation's own map has no extra reference to its block. */
	if (block->map == map)
		block->map = NULL;
	else
		pw_memblock_unref(block);
	free(mm);
	return 0;
}

static inline enum pw_memmap_flags block_flags_to_mem(enum pw_memblock_flags flags)
{
	enum pw_memmap_flags fl = 0;

	if (flags & PW_MEMBLOCK_FLAG_READABLE)
		fl |= PW_MEMMAP_FLAG_READ;
	if (flags & PW_MEMBLOCK_FLAG_WRITABLE)
		fl |= PW_MEMMAP_FLAG_WRITE;

	return fl;
}

/** Create a new memblock
 * \param pool the pool to use
 * \param flags memblock flags
 * \param type the requested memory type one of enum spa_data_type
 * \param size size to allocate
 * \return a memblock structure or NULL with errno on error
 */
SPA_EXPORT
struct pw_memblock * pw_mempool_alloc(struct pw_mempool *pool, enum pw_memblock_flags flags,
		uint32_t type, uint64_t size)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;
	uint64_t allocation_size = size;
	struct pw_map_range range;
	bool try_huge = false;
	int res;

	b = calloc(1, sizeof(struct memblock));
	if (b == NULL)
		return NULL;

	if (type != SPA_DATA_MemFd) {
		res = -ENOTSUP;
		pw_log_error("%p: alloc failure: only MemFd is supported", pool);
		goto error_free;
	}
	if (size > INT64_MAX || (off_t)size < 0 || (uint64_t)(off_t)size != size) {
		res = -EOVERFLOW;
		pw_log_error("%p: alloc failure: size %"PRIu64" exceeds file limit", pool, size);
		goto error_free;
	}

	if (flags & PW_MEMBLOCK_FLAG_MAP) {
		res = pw_map_range_init(&range, 0, size, impl->pagesize);
		if (res < 0)
			goto error_free;
	}

	b->this.ref = 1;
	b->this.pool = pool;
	b->this.flags = flags & ~PW_MEMBLOCK_FLAG_HUGE_PAGES;
	b->this.type = type;
	b->this.page_size = impl->pagesize;
	spa_list_init(&b->mappings);
	spa_list_init(&b->memmaps);
	spa_hook_list_init(&b->listener_list);

#ifdef HAVE_MEMFD_CREATE
	char name[128];
	unsigned int create_flags;

	try_huge = (flags & (PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
			PW_MEMBLOCK_FLAG_HUGE_2MB_HINT |
			PW_MEMBLOCK_FLAG_HUGE_1GB_HINT)) != 0;
	if (SPA_FLAG_IS_SET(flags, PW_MEMBLOCK_FLAG_HUGE_2MB_HINT) &&
	    SPA_FLAG_IS_SET(flags, PW_MEMBLOCK_FLAG_HUGE_1GB_HINT)) {
		pw_log_warn("%p: conflicting huge-page hints, using ordinary memfd", pool);
		try_huge = false;
	}

retry_memfd:
	create_flags = MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL;
	if (try_huge)
		create_flags |= memblock_huge_memfd_flags(flags);
	snprintf(name, sizeof(name),
		 "pipewire-memfd:flags=0x%08x,type=%" PRIu32 ",size=%"PRIu64,
		 (unsigned int) flags, type, size);

	b->this.fd = pw_memfd_create(name, create_flags);
	if (b->this.fd == -1) {
		if (try_huge)
			goto fallback_huge;
		res = -errno;
		pw_log_error("%p: Failed to create memfd: %m", pool);
		goto error_free;
	}
	if (try_huge) {
		uint32_t page_size = memfd_huge_page_size(b->this.fd);

		if (pw_map_range_init(&range, 0, size, page_size) < 0 ||
		    range.size > INT64_MAX || (off_t)range.size < 0 ||
		    (uint64_t)(off_t)range.size != range.size)
			goto fallback_huge_close;
		allocation_size = range.size;
		b->this.flags |= PW_MEMBLOCK_FLAG_HUGE_PAGES;
		b->this.page_size = page_size;
	} else {
		allocation_size = size;
		b->this.flags &= ~PW_MEMBLOCK_FLAG_HUGE_PAGES;
		b->this.page_size = impl->pagesize;
	}
#elif defined(SHM_ANON)
	b->this.fd = shm_open(SHM_ANON, O_CREAT | O_RDWR | O_CLOEXEC, 0);
	if (b->this.fd == -1) {
		res = -errno;
		pw_log_error("%p: Failed to create SHM_ANON fd: %m", pool);
		goto error_free;
	}
#elif defined(HAVE_SHM_MKSTEMP)
	char filename[] = "/tmp/pipewire-shm.XXXXXXXXXX";

	b->this.fd = shm_mkstemp(filename);
	if (b->this.fd == -1) {
		res = -errno;
		pw_log_error("%p: Failed to create shm fd: %m", pool);
		goto error_free;
	}
	shm_unlink(filename);
	fcntl(b->this.fd, F_SETFD, FD_CLOEXEC);
#else
	static uint32_t serial;
	char filename[128];

	do {
		snprintf(filename, sizeof(filename),
			 "/pipewire-shm:pid=%d,serial=%u,flags=0x%08x,type=%" PRIu32 ",size=%"PRIu64,
			 (int) getpid(), SPA_ATOMIC_INC(serial), (unsigned int) flags, type, size);
		b->this.fd = shm_open(filename, O_CREAT | O_EXCL | O_RDWR, 0600);
	} while (b->this.fd == -1 && errno == EEXIST);
	if (b->this.fd == -1) {
		res = -errno;
		pw_log_error("%p: Failed to create shm fd: %m", pool);
		goto error_free;
	}
	shm_unlink(filename);
#endif
	b->this.size = allocation_size;
	pw_log_debug("%p: new fd:%d", pool, b->this.fd);

	if (ftruncate(b->this.fd, (off_t)allocation_size) < 0) {
#ifdef HAVE_MEMFD_CREATE
		if (try_huge)
			goto fallback_huge_close;
#endif
		res = -errno;
		pw_log_warn("%p: Failed to truncate temporary file: %m", pool);
		goto error_close;
	}
#ifdef HAVE_MEMFD_CREATE
	if (flags & PW_MEMBLOCK_FLAG_SEAL) {
		unsigned int seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
		if (fcntl(b->this.fd, F_ADD_SEALS, seals) == -1) {
#ifdef HAVE_MEMFD_CREATE
			if (try_huge)
				goto fallback_huge_close;
#endif
			pw_log_warn("%p: Failed to add seals: %m", pool);
		}
	}
#endif
	if (flags & PW_MEMBLOCK_FLAG_MAP && allocation_size > 0) {
		b->this.map = pw_memblock_map(&b->this,
				block_flags_to_mem(flags), 0, allocation_size, NULL);
		if (b->this.map == NULL) {
#ifdef HAVE_MEMFD_CREATE
			if (try_huge)
				goto fallback_huge_close;
#endif
			res = -errno;
			pw_log_warn("%p: Failed to map: %m", pool);
			goto error_close;
		}
		/* The default view belongs to the block, so it must not pin it. */
		b->this.ref--;
	}

	b->this.id = pw_map_insert_new(&impl->map, b);
	if (b->this.id == SPA_ID_INVALID) {
		res = -ENOMEM;
		pw_memmap_free(b->this.map);
		goto error_close;
	}
	spa_list_append(&impl->blocks, &b->link);
	pw_log_debug("%p: block:%p id:%d type:%u flags:%08x size:%"PRIu64" page-size:%u", pool,
			&b->this, b->this.id, type, b->this.flags,
			b->this.size, b->this.page_size);

	if (!SPA_FLAG_IS_SET(flags, PW_MEMBLOCK_FLAG_DONT_NOTIFY))
		pw_mempool_emit_added(impl, &b->this);

	return &b->this;

#ifdef HAVE_MEMFD_CREATE
fallback_huge_close:
	close(b->this.fd);
fallback_huge:
	pw_log_info("%p: huge-page allocation unavailable, retrying ordinary memfd", pool);
	try_huge = false;
	allocation_size = size;
	b->this.flags &= ~PW_MEMBLOCK_FLAG_HUGE_PAGES;
	b->this.page_size = impl->pagesize;
	goto retry_memfd;
#endif

error_close:
	pw_log_debug("%p: close fd:%d", pool, b->this.fd);
	close(b->this.fd);
error_free:
	free(b);
	errno = -res;
	return NULL;
}

static struct memblock * mempool_find_fd(struct pw_mempool *pool, int fd)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	spa_list_for_each(b, &impl->blocks, link) {
		if (b->this.fd == -1)
			continue;

		if (fd == b->this.fd) {
			pw_log_debug("%p: found %p id:%u fd:%d ref:%d",
					pool, &b->this, b->this.id, fd, b->this.ref);
			return b;
		}
	}
	return NULL;
}

SPA_EXPORT
struct pw_memblock * pw_mempool_import(struct pw_mempool *pool,
		enum pw_memblock_flags flags, uint32_t type, int fd)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	if (fd < 0) {
		pw_log_error("%p: cannot import invalid fd:%d", pool, fd);
		errno = EINVAL;
		return NULL;
	}

	b = mempool_find_fd(pool, fd);
	if (b != NULL) {
		b->this.ref++;
		return &b->this;
	}

	b = calloc(1, sizeof(struct memblock));
	if (b == NULL)
		return NULL;

	spa_list_init(&b->memmaps);
	spa_list_init(&b->mappings);
	spa_hook_list_init(&b->listener_list);

	b->this.ref = 1;
	b->this.pool = pool;
	b->this.type = type;
	b->this.fd = fd;
	if (type == SPA_DATA_MemFd) {
		struct stat sb;

		if (fstat(fd, &sb) < 0) {
			free(b);
			return NULL;
		}
		if (sb.st_size < 0) {
			free(b);
			errno = EOVERFLOW;
			return NULL;
		}
		b->this.size = (uint64_t)sb.st_size;
	}
	b->this.flags = flags & ~PW_MEMBLOCK_FLAG_HUGE_PAGES;
	b->this.page_size = impl->pagesize;
#ifdef HAVE_MEMFD_CREATE
	{
		uint32_t page_size = memfd_huge_page_size(fd);

		if (page_size != 0) {
			b->this.flags |= PW_MEMBLOCK_FLAG_HUGE_PAGES;
			b->this.page_size = page_size;
		}
	}
#endif
	b->this.id = pw_map_insert_new(&impl->map, b);
	if (b->this.id == SPA_ID_INVALID) {
		free(b);
		errno = ENOMEM;
		return NULL;
	}
	spa_list_append(&impl->blocks, &b->link);

	pw_log_debug("%p: block:%p id:%u flags:%08x type:%u fd:%d",
			pool, &b->this, b->this.id, flags, type, fd);

	if (!SPA_FLAG_IS_SET(flags, PW_MEMBLOCK_FLAG_DONT_NOTIFY))
		pw_mempool_emit_added(impl, &b->this);

	return &b->this;
}

static void memblock_invalidated(void *data)
{
	struct memblock *b = data;

	if (!b->owner)
		return;

	pw_log_debug("%p: invalidated block:%p id:%u fd:%d ref:%d owner:%p",
			b->this.pool, b, b->this.id, b->this.fd, b->this.ref, b->owner);

	spa_hook_remove(&b->owner_listener);
	b->owner = NULL;

	b->this.fd = -1;
}

static const struct memblock_events memblock_events = {
	VERSION_MEMBLOCK_EVENTS,
	.invalidated = memblock_invalidated,
};

SPA_EXPORT
struct pw_memblock * pw_mempool_import_block(struct pw_mempool *pool,
		struct pw_memblock *mem)
{
	struct pw_memblock *block;
	struct memblock *b;

	block = pw_mempool_import(pool,
			mem->flags | PW_MEMBLOCK_FLAG_DONT_CLOSE,
			mem->type, mem->fd);
	if (!block)
		return NULL;

	pw_log_debug("%p: import block:%p flags:%08x type:%d fd:%d as %p", pool,
			mem, mem->flags, mem->type, mem->fd, block);

	b = SPA_CONTAINER_OF(block, struct memblock, this);
	if (!b->owner) {
		struct memblock *bmem = SPA_CONTAINER_OF(mem, struct memblock, this);

		while (bmem->owner)
			bmem = bmem->owner;

		if (bmem != b && !(bmem->this.flags & PW_MEMBLOCK_FLAG_DONT_CLOSE)) {
			b->owner = bmem;
			spa_hook_list_append(&bmem->listener_list, &b->owner_listener, &memblock_events, b);
		}
	}

	return block;
}

/* Look up a logical view, excluding mmap page padding. */
static struct memmap *mempool_find_view(struct pw_mempool *pool,
		const void *data, uint64_t size)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;
	struct memmap *mm;

	spa_list_for_each(b, &impl->blocks, link) {
		spa_list_for_each(mm, &b->memmaps, link) {
			uintptr_t start = (uintptr_t)mm->this.ptr;
			if ((uintptr_t)data >= start && size <= mm->this.size &&
			    (uintptr_t)data - start <= mm->this.size - size)
				return mm;
		}
	}
	return NULL;
}

SPA_EXPORT
struct pw_memmap * pw_mempool_import_map(struct pw_mempool *pool,
		struct pw_mempool *other, void *data, uint64_t size, uint32_t tag[5])
{
	struct pw_memblock *block;
	struct pw_memmap *map;
	struct memmap *source;
	uint64_t offset;
	int res;

	if (size == 0) {
		errno = EINVAL;
		return NULL;
	}
	source = mempool_find_view(other, data, size);
	if (source == NULL) {
		errno = EFAULT;
		return NULL;
	}
	if (source->mapping->block == NULL || (source->this.flags & PW_MEMMAP_FLAG_PRIVATE)) {
		errno = EINVAL;
		return NULL;
	}

	/* The source view bounds both the pointer difference and the file sum. */
	offset = source->this.offset + ((uintptr_t)data - (uintptr_t)source->this.ptr);
	res = check_file_range(source->this.block, offset, size);
	if (res < 0) {
		errno = -res;
		return NULL;
	}
	block = pw_mempool_import_block(pool, source->this.block);
	if (block == NULL)
		return NULL;
	map = memmap_new(SPA_CONTAINER_OF(block, struct memblock, this),
			source->mapping, offset, size, tag);
	pw_memblock_unref(block);
	return map;
}

SPA_EXPORT
int pw_mempool_remove_id(struct pw_mempool *pool, uint32_t id)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	b = pw_map_lookup(&impl->map, id);
	if (b == NULL)
		return -ENOENT;

	pw_log_debug("%p: block:%p id:%u fd:%d ref:%d",
			pool, b, id, b->this.fd, b->this.ref);

	b->this.id = SPA_ID_INVALID;
	pw_map_remove(&impl->map, id);
	pw_memblock_unref(&b->this);

	return 0;
}

/** Free a memblock
 * \param block a memblock
 */
SPA_EXPORT
void pw_memblock_free(struct pw_memblock *block)
{
	struct memblock *b = SPA_CONTAINER_OF(block, struct memblock, this);
	struct pw_mempool *pool = block->pool;
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memmap *mm;
	struct mapping *m;

	spa_return_if_fail(block != NULL);

	pw_log_debug("%p: block:%p id:%d fd:%d ref:%d",
			pool, block, block->id, block->fd, block->ref);

	block->ref++;

	if (block->id != SPA_ID_INVALID)
		pw_map_remove(&impl->map, block->id);
	spa_list_remove(&b->link);

	if (!SPA_FLAG_IS_SET(block->flags, PW_MEMBLOCK_FLAG_DONT_NOTIFY))
		pw_mempool_emit_removed(impl, block);

	if (b->owner) {
		spa_hook_remove(&b->owner_listener);
		b->owner = NULL;
	}

	memblock_emit_invalidated(b);

	spa_list_consume(mm, &b->memmaps, link)
		pw_memmap_free(&mm->this);

	/* Forced destruction can leave views in another pool. The last
	 * such view will unmap the region without touching this block. */
	spa_list_consume(m, &b->mappings, link) {
		spa_list_remove(&m->link);
		m->block = NULL;
	}

	if (block->fd != -1 && !(block->flags & PW_MEMBLOCK_FLAG_DONT_CLOSE)) {
		int fd = spa_steal_fd(block->fd);
		pw_log_debug("%p: block:%p close fd:%d", pool, block, fd);
		if (close(fd) < 0)
			pw_log_error("%p: block:%p close fd:%d failed: %m", pool, block, fd);
	}

	spa_hook_list_clean(&b->listener_list);

	free(b);
}

SPA_EXPORT
struct pw_memblock * pw_mempool_find_ptr(struct pw_mempool *pool, const void *ptr)
{
	struct memmap *mm = mempool_find_view(pool, ptr, 1);
	return mm ? mm->this.block : NULL;
}

SPA_EXPORT
struct pw_memblock * pw_mempool_find_id(struct pw_mempool *pool, uint32_t id)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;

	b = pw_map_lookup(&impl->map, id);
	pw_log_debug("%p: block:%p for %u", pool, b, id);
	if (b == NULL)
		return NULL;

	return &b->this;
}

SPA_EXPORT
struct pw_memblock * pw_mempool_find_fd(struct pw_mempool *pool, int fd)
{
	struct memblock *b;

	b = mempool_find_fd(pool, fd);
	if (b == NULL)
		return NULL;

	return &b->this;
}

SPA_EXPORT
struct pw_memmap * pw_mempool_find_tag(struct pw_mempool *pool, uint32_t tag[5], size_t size)
{
	struct mempool *impl = SPA_CONTAINER_OF(pool, struct mempool, this);
	struct memblock *b;
	struct memmap *mm;

	pw_log_debug("%p: find tag %u:%u:%u:%u:%u size:%zu", pool,
			tag[0], tag[1], tag[2], tag[3], tag[4], size);

	spa_list_for_each(b, &impl->blocks, link) {
		spa_list_for_each(mm, &b->memmaps, link) {
			if (memcmp(tag, mm->this.tag, size) == 0) {
				pw_log_debug("%p: found %p", pool, mm);
				return &mm->this;
			}
		}
	}
	return NULL;
}
