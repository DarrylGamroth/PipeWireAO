/* PipeWire */
/* SPDX-License-Identifier: MIT */

#ifndef PIPEWIRE_BUFFER_MAP_H
#define PIPEWIRE_BUFFER_MAP_H

#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <spa/buffer/buffer.h>
#include <pipewire/log.h>
#include <pipewire/mem.h>

/* Only the planes mapped by this stream or filter belong to it. Keep the
 * actual mmap range independent of later changes to the SPA descriptor. */
struct pw_plane_map {
	void *base;
	size_t length;
	void *data;
};

static inline void pw_buffer_unmap_planes(struct spa_buffer *buffer, struct pw_plane_map **maps)
{
	struct pw_plane_map *planes = *maps;
	uint32_t i;

	if (planes == NULL)
		return;
	for (i = 0; i < buffer->n_datas; i++) {
		if (planes[i].length == 0)
			continue;
		if (munmap(planes[i].base, planes[i].length) < 0)
			pw_log_warn("failed to unmap %p: %m", planes[i].base);
		if (buffer->datas[i].data == planes[i].data)
			buffer->datas[i].data = NULL;
	}
	free(planes);
	*maps = NULL;
}

static inline int pw_buffer_map_plane(struct spa_data *data, struct pw_plane_map *plane,
		uint32_t page_size, bool allow_mlock, bool warn_mlock)
{
	static bool mlock_warned;
	struct pw_map_range range;
	int res, prot = 0;
	void *ptr;

	if (data->fd < 0 || data->fd > INT_MAX || data->maxsize == 0)
		return -EINVAL;

	if (data->type == SPA_DATA_MemFd) {
		struct stat sb;

		if (fstat((int)data->fd, &sb) < 0)
			return -errno;
		if (sb.st_size < 0 || data->mapoffset > (uint64_t)sb.st_size ||
		    data->maxsize > (uint64_t)sb.st_size - data->mapoffset)
			return -EINVAL;
		if (SPA_FLAG_IS_SET(data->flags, SPA_DATA_FLAG_HUGE_PAGES)) {
			if (sb.st_blksize <= 0 || (uint64_t)sb.st_blksize > UINT32_MAX)
				return -EINVAL;
			page_size = (uint32_t)sb.st_blksize;
		}
	}
	res = pw_map_range_init(&range, data->mapoffset, data->maxsize, page_size);
	if (res < 0)
		return res;

	if (SPA_FLAG_IS_SET(data->flags, SPA_DATA_FLAG_READABLE))
		prot |= PROT_READ;
	if (SPA_FLAG_IS_SET(data->flags, SPA_DATA_FLAG_WRITABLE))
		prot |= PROT_WRITE;
	ptr = mmap(NULL, (size_t)range.size, prot, MAP_SHARED, (int)data->fd, (off_t)range.offset);
	if (ptr == MAP_FAILED)
		return -errno;
	plane->base = ptr;
	plane->length = (size_t)range.size;
	plane->data = data->data = SPA_PTROFF(ptr, range.start, void);

	pw_log_debug("fd %"PRIi64" mapped %"PRIu64" %"PRIu64" %p",
			data->fd, range.offset, range.size, data->data);

	if (allow_mlock && mlock(data->data, (size_t)data->maxsize) < 0 &&
	    (errno != ENOMEM || !mlock_warned)) {
		int err = errno;
		pw_log(warn_mlock ? SPA_LOG_LEVEL_WARN : SPA_LOG_LEVEL_DEBUG,
				"Failed to mlock memory %p %"PRIu64": %s", data->data,
				data->maxsize, err == ENOMEM ?
				"This is not a problem but for best performance, "
				"consider increasing RLIMIT_MEMLOCK" : strerror(err));
		mlock_warned |= err == ENOMEM;
	}
	return 0;
}

static inline int pw_buffer_map_planes(struct spa_buffer *buffer, struct pw_plane_map **maps,
		uint32_t page_size, bool allow_mlock, bool warn_mlock, uint64_t *size)
{
	uint64_t total = 0;
	uint32_t i;
	int res;

	for (i = 0; i < buffer->n_datas; i++) {
		struct spa_data *d = &buffer->datas[i];

		if (spa_overflow_add(total, d->maxsize, &total))
			return -EOVERFLOW;
		if (d->data != NULL)
			continue;
		if (SPA_FLAG_IS_SET(d->flags, SPA_DATA_FLAG_MAPPABLE)) {
			if (*maps == NULL) {
				*maps = calloc(buffer->n_datas, sizeof(**maps));
				if (*maps == NULL)
					return -errno;
			}
			res = pw_buffer_map_plane(d, &(*maps)[i], page_size, allow_mlock, warn_mlock);
			if (res < 0)
				return res;
		} else if (d->type == SPA_DATA_MemPtr)
			return -EINVAL;
	}
	if (*size > 0 && total != *size)
		return -EINVAL;
	*size = total;
	return 0;
}

#endif
