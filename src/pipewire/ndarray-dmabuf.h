/* PipeWire */
/* SPDX-License-Identifier: MIT */
#pragma once

#include <errno.h>
#include <limits.h>
#include <pipewire/filter.h>
#include <pipewire/properties.h>
#include <spa/buffer/buffer.h>
#ifdef __linux__
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#endif

static inline bool ndarray_dmabuf_enabled(struct pw_filter *filter)
{
#ifdef __linux__
	return pw_properties_get_bool(pw_filter_get_properties(filter, NULL),
			"pipewireao.ndarray.mapped-dmabuf", false);
#else
	return false;
#endif
}

static inline uint32_t ndarray_memory_types(bool mapped)
{
	return (1u << SPA_DATA_MemPtr) | (1u << SPA_DATA_MemFd) |
		(mapped ? 1u << SPA_DATA_DmaBuf : 0);
}

struct ndarray_access {
	struct pw_buffer **inputs, **outputs;
	uint32_t n_inputs, n_outputs;
};

#ifdef __linux__
/* Disjoint virtual mappings can still name the same DMA-BUF. Require one
 * allocation per writable plane, including across duplicated descriptors. */
static inline int ndarray_check_distinct(struct pw_buffer **buffers, uint32_t count,
		const struct stat *output)
{
	for (uint32_t i = 0; i < count; i++) {
		struct stat other;
		if (!buffers[i] || buffers[i]->buffer->datas[0].type != SPA_DATA_DmaBuf)
			continue;
		if (fstat(buffers[i]->buffer->datas[0].fd, &other) < 0)
			return -errno;
		if (other.st_dev == output->st_dev && other.st_ino == output->st_ino)
			return -EINVAL;
	}
	return 0;
}
#endif

static inline int ndarray_sync_plane(struct pw_buffer *loan, bool output,
		const struct ndarray_access *start)
{
	struct spa_buffer *buffer;
	struct spa_data *d;

	if (loan == NULL)
		return 0;
	buffer = loan->buffer;
	if (!buffer || buffer->n_datas != 1 || !buffer->datas)
		return -EINVAL;
	d = buffer->datas;
	if (d->type != SPA_DATA_DmaBuf)
		return 0;
#ifdef __linux__
	struct dma_buf_sync sync = {
		.flags = (output ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ) |
			(start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END),
	};
	if (start) {
		struct stat st;
		uint32_t required = SPA_DATA_FLAG_MAPPABLE |
			(output ? SPA_DATA_FLAG_READWRITE : SPA_DATA_FLAG_READABLE);
		if (!d->data || d->fd < 0 || d->fd > INT_MAX || !d->maxsize ||
		    (d->flags & required) != required || (d->flags & SPA_DATA_FLAG_DYNAMIC) ||
		    (buffer->n_metas && !buffer->metas) ||
		    spa_buffer_find_meta(buffer, SPA_META_SyncTimeline))
			return -ENOTSUP;
		if (fstat(d->fd, &st) < 0)
			return -errno;
		if (st.st_size <= 0 || d->mapoffset > (uint64_t)st.st_size ||
		    d->maxsize > (uint64_t)st.st_size - d->mapoffset)
			return -ERANGE;
		if (output) {
			int res;
			if ((res = ndarray_check_distinct(start->inputs, start->n_inputs, &st)) < 0 ||
			    (res = ndarray_check_distinct(start->outputs, start->n_outputs, &st)) < 0)
				return res;
		}
		/* Cache maintenance does not wait for peer writes. Never block
		 * the process loop waiting for an outstanding implicit fence. */
		struct pollfd p = { .fd = d->fd, .events = output ? POLLOUT : POLLIN };
		if (poll(&p, 1, 0) < 0)
			return -errno;
		if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
			return -EIO;
		if (!(p.revents & p.events))
			return -EBUSY;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (ioctl(d->fd, DMA_BUF_IOCTL_SYNC, &sync) == 0)
			return 0;
		if (errno != EINTR && errno != EAGAIN)
			return -errno;
	}
	return -errno;
#else
	return -ENOTSUP;
#endif
}

/* Close every started access before any output can be queued, even on rejection. */
static inline int ndarray_end_access(struct ndarray_access *a)
{
	int res = 0, err;
	while (a->n_outputs)
		if ((err = ndarray_sync_plane(a->outputs[--a->n_outputs], true, NULL)) < 0)
			res = err;
	while (a->n_inputs)
		if ((err = ndarray_sync_plane(a->inputs[--a->n_inputs], false, NULL)) < 0)
			res = err;
	return res;
}

static inline int ndarray_begin_access(struct ndarray_access *a,
		struct pw_buffer **inputs, uint32_t n_inputs,
		struct pw_buffer **outputs, uint32_t n_outputs)
{
	int res;
	*a = (struct ndarray_access) { .inputs = inputs, .outputs = outputs };
	for (; a->n_inputs < n_inputs; a->n_inputs++)
		if ((res = ndarray_sync_plane(inputs[a->n_inputs], false, a)) < 0)
			goto error;
	for (; a->n_outputs < n_outputs; a->n_outputs++)
		if ((res = ndarray_sync_plane(outputs[a->n_outputs], true, a)) < 0)
			goto error;
	return 0;
error:
	ndarray_end_access(a);
	return res;
}
