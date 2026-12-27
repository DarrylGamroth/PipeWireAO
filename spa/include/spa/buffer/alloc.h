/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2018 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_BUFFER_ALLOC_H
#define SPA_BUFFER_ALLOC_H

#include <errno.h>
#include <spa/buffer/buffer.h>
#include <spa/utils/overflow.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SPA_API_BUFFER_ALLOC
 #ifdef SPA_API_IMPL
  #define SPA_API_BUFFER_ALLOC SPA_API_IMPL
 #else
  #define SPA_API_BUFFER_ALLOC static inline
 #endif
#endif

/**
 * \addtogroup spa_buffer
 * \{
 */

/** information about the buffer layout */
struct spa_buffer_alloc_info {
#define SPA_BUFFER_ALLOC_FLAG_INLINE_META	(1<<0)	/**< add metadata data in the skeleton */
#define SPA_BUFFER_ALLOC_FLAG_INLINE_CHUNK	(1<<1)	/**< add chunk data in the skeleton */
#define SPA_BUFFER_ALLOC_FLAG_INLINE_DATA	(1<<2)	/**< add buffer data to the skeleton */
#define SPA_BUFFER_ALLOC_FLAG_INLINE_ALL	0b111
#define SPA_BUFFER_ALLOC_FLAG_NO_DATA		(1<<3)	/**< don't set data pointers */
	uint32_t flags;
	uint32_t max_align;	/**< max of all alignments */
	uint32_t n_metas;
	uint32_t n_datas;
	struct spa_meta *metas;
	struct spa_data *datas;
	uint32_t *data_aligns;
	uint64_t skel_size;	/**< size of the struct spa_buffer and inlined meta/chunk/data */
	uint64_t meta_size;	/**< padded metadata bytes */
	uint64_t chunk_size;	/**< chunk array bytes */
	uint64_t data_size;	/**< plane bytes including inter-plane padding */
	uint64_t mem_size;	/**< size of the total memory if not inlined */
};

/**
 * Fill buffer allocation information
 *
 * Fill \a info with allocation information needed to allocate buffers
 * with the given number of metadata and data members.
 *
 * The required size of the skeleton (the struct spa_buffer) information
 * and the memory (for the metadata, chunk and buffer memory) will be
 * calculated.
 *
 * The flags member in \a info should be configured before calling this
 * function. Keep the inputs and flags stable through layout.
 *
 * \param info the information to fill
 * \param n_metas the number of metadatas for the buffer
 * \param metas an array of metadata items
 * \param n_datas the number of datas for the buffer
 * \param datas an array of \a n_datas items
 * \param data_aligns \a n_datas nonzero power-of-two alignments
 * \return 0 on success, -EINVAL for invalid arguments, or -EOVERFLOW for
 * a layout that cannot be addressed locally. On error, info is unchanged.
 */
SPA_API_BUFFER_ALLOC int spa_buffer_alloc_fill_info(struct spa_buffer_alloc_info *info,
					     uint32_t n_metas, struct spa_meta metas[],
					     uint32_t n_datas, struct spa_data datas[],
					     uint32_t data_aligns[])
{
	struct spa_buffer_alloc_info layout;
	uint64_t size, start, *target;
	uint32_t i;

	if (info == NULL || (n_metas && metas == NULL) ||
	    (n_datas && (datas == NULL || data_aligns == NULL)))
		return -EINVAL;

	layout.flags = info->flags;
	layout.n_metas = n_metas;
	layout.metas = metas;
	layout.n_datas = n_datas;
	layout.datas = datas;
	layout.data_aligns = data_aligns;
	layout.max_align = 16;
	layout.mem_size = 0;
	/*
	 * The buffer skeleton is placed in memory like below and can
	 * be accessed as a regular structure.
	 *
	 *      +==============================+
	 *      | struct spa_buffer            |
	 *      |   uint32_t n_metas           | number of metas
	 *      |   uint32_t n_datas           | number of datas
	 *    +-|   struct spa_meta *metas     | pointer to array of metas
	 *   +|-|   struct spa_data *datas     | pointer to array of datas
	 *   || +------------------------------+
	 *   |+>| struct spa_meta              |
	 *   |  |   uint32_t type              | metadata
	 *   |  |   uint32_t size              | size of metadata
	 *  +|--|   void *data                 | pointer to metadata
	 *  ||  | ... <n_metas>                | more spa_meta follow
	 *  ||  +------------------------------+
	 *  |+->| struct spa_data              |
	 *  |   |   uint32_t type              | memory type
	 *  |   |   uint32_t flags             |
	 *  |   |   int64_t fd                 | fd of shared memory block
	 *  |   |   uint64_t mapoffset         | offset in shared memory of data
	 *  |   |   uint64_t maxsize           | size of data block
	 *  | +-|   void *data                 | pointer to data
	 *  |+|-|   struct spa_chunk *chunk    | pointer to chunk
	 *  ||| | ... <n_datas>                | more spa_data follow
	 *  ||| +==============================+
	 *  VVV
	 *
	 * metadata, chunk and memory can either be placed right
	 * after the skeleton (inlined) or in a separate piece of memory.
	 *
	 *  vvv
	 *  ||| +==============================+
	 *  +-->| meta data memory             | metadata memory, 8 byte aligned
	 *   || | ... <n_metas>                |
	 *   || +------------------------------+
	 *   +->| struct spa_chunk             | memory for n_datas chunks
	 *    | |   uint64_t offset            |
	 *    | |   uint64_t size              |
	 *    | |   int64_t stride             |
	 *    | |   int32_t flags              |
	 *    | |   uint32_t reserved          |
	 *    | | ... <n_datas> chunks         |
	 *    | +------------------------------+
	 *    +>| data                         | memory for n_datas data, aligned
	 *      | ... <n_datas> blocks         | according to alignments
	 *      +==============================+
	 */
	/* Counts are uint32_t. Widen before multiplying by the fixed record sizes. */
	layout.skel_size = sizeof(struct spa_buffer) +
		(uint64_t)n_metas * sizeof(struct spa_meta) +
		(uint64_t)n_datas * sizeof(struct spa_data);
	layout.meta_size = 0;
	for (i = 0; i < n_metas; i++) {
		size = SPA_ROUND_UP_N((uint64_t)metas[i].size, 8);
		if (spa_overflow_add(layout.meta_size, size, &layout.meta_size))
			return -EOVERFLOW;
	}
	target = SPA_FLAG_IS_SET(layout.flags, SPA_BUFFER_ALLOC_FLAG_INLINE_META)
		? &layout.skel_size : &layout.mem_size;
	if (spa_overflow_add(*target, layout.meta_size, target))
		return -EOVERFLOW;

	layout.chunk_size = (uint64_t)n_datas * sizeof(struct spa_chunk);
	target = SPA_FLAG_IS_SET(layout.flags, SPA_BUFFER_ALLOC_FLAG_INLINE_CHUNK)
		? &layout.skel_size : &layout.mem_size;
	if (spa_overflow_add(*target, layout.chunk_size, target) ||
	    layout.skel_size > PTRDIFF_MAX || layout.mem_size > PTRDIFF_MAX)
		return -EOVERFLOW;

	/* Align each plane from the actual prefix. A later plane can require
	 * stricter alignment than the first one. Both bases start aligned. */
	target = SPA_FLAG_IS_SET(layout.flags, SPA_BUFFER_ALLOC_FLAG_INLINE_DATA)
		? &layout.skel_size : &layout.mem_size;
	start = *target;
	for (i = 0; i < n_datas; i++) {
		uint32_t align = data_aligns[i];
		if (align == 0 || (align & (align - 1)) != 0)
			return -EINVAL;
		if (SPA_FLAG_IS_SET(layout.flags, SPA_BUFFER_ALLOC_FLAG_NO_DATA))
			continue;
		layout.max_align = SPA_MAX(layout.max_align, align);
		/* Each incoming offset fits ptrdiff_t and align is at most 2^31. */
		size = SPA_ROUND_UP_N(*target, align);
		if (i == 0)
			start = size;
		if (size > PTRDIFF_MAX || datas[i].maxsize > PTRDIFF_MAX - size)
			return -EOVERFLOW;
		*target = size + datas[i].maxsize;
	}
	layout.data_size = *target - start;
	*target = SPA_ROUND_UP_N(*target, layout.max_align);
	if (*target > PTRDIFF_MAX)
		return -EOVERFLOW;

	*info = layout;
	return 0;
}

/* Storage for the pointer table and aligned skeletons in one allocation. */
static inline int spa_buffer_alloc_skeleton_size(const struct spa_buffer_alloc_info *info,
		uint32_t n_buffers, size_t *bytes)
{
	size_t unit, total;

	if (spa_overflow_add(info->skel_size, sizeof(struct spa_buffer *), &unit) ||
	    spa_overflow_mul(unit, n_buffers, &total) ||
	    spa_overflow_add(total, info->max_align - 1u, &total) || total > PTRDIFF_MAX)
		return -EOVERFLOW;
	*bytes = total;
	return 0;
}

static inline int spa_buffer_alloc_check_span(const void *base, uint64_t stride,
		uint32_t count, uint32_t align)
{
	size_t total;

	if (spa_overflow_mul(stride, count, &total) || total > PTRDIFF_MAX ||
	    total > UINTPTR_MAX - (uintptr_t)base)
		return -EOVERFLOW;
	if (total != 0 && (base == NULL || !SPA_IS_ALIGNED(base, align)))
		return -EINVAL;
	return 0;
}

static inline int spa_buffer_alloc_check_layout(const struct spa_buffer_alloc_info *info,
		uint32_t count, void *skel_mem, void *data_mem)
{
	bool inlined = SPA_FLAG_IS_SET(info->flags, SPA_BUFFER_ALLOC_FLAG_INLINE_DATA);
	int res;

	res = spa_buffer_alloc_check_span(skel_mem, info->skel_size, count,
			inlined ? info->max_align : 8);
	if (res < 0)
		return res;
	return spa_buffer_alloc_check_span(data_mem, info->mem_size, count,
			inlined ? 8 : info->max_align);
}

/**
 * Fill skeleton and data according to the allocation info
 *
 * Use the allocation info to create a struct \ref spa_buffer into
 * \a skel_mem and \a data_mem.
 *
 * Depending on the flags given when calling \ref
 * spa_buffer_alloc_fill_info(), the buffer meta, chunk and memory
 * will be referenced in either skel_mem or data_mem.
 *
 * \param info an allocation info
 * \param skel_mem memory to hold the struct \ref spa_buffer and the
 *  pointers to meta, chunk and memory.
 * \param data_mem memory to hold the meta, chunk and memory
 * Both regions must be at least 8-byte aligned. The region holding payload
 * data must start at the negotiated max_align boundary.
 * \return a struct \ref spa_buffer in \a skel_mem, or NULL with errno set
 */
SPA_API_BUFFER_ALLOC struct spa_buffer *
spa_buffer_alloc_layout(struct spa_buffer_alloc_info *info,
			void *skel_mem, void *data_mem)
{
	struct spa_buffer *b = (struct spa_buffer*)skel_mem;
	size_t size;
	uint32_t i;
	void **dp, *skel, *data;
	struct spa_chunk *cp;
	int res = spa_buffer_alloc_check_layout(info, 1, skel_mem, data_mem);

	if (res < 0) {
		errno = -res;
		return NULL;
	}

	b->n_metas = info->n_metas;
	b->metas = SPA_PTROFF(b, sizeof(struct spa_buffer), struct spa_meta);
	b->n_datas = info->n_datas;
	b->datas = SPA_PTROFF(b->metas, info->n_metas * sizeof(struct spa_meta), struct spa_data);

	skel = SPA_PTROFF(b->datas, info->n_datas * sizeof(struct spa_data), void);
	data = data_mem;

	if (SPA_FLAG_IS_SET(info->flags, SPA_BUFFER_ALLOC_FLAG_INLINE_META))
		dp = &skel;
	else
		dp = &data;

	for (i = 0; i < info->n_metas; i++) {
		struct spa_meta *m = &b->metas[i];
		*m = info->metas[i];
		m->data = *dp;
		*dp = SPA_PTROFF(*dp, SPA_ROUND_UP_N((uint64_t)m->size, 8), void);
	}

	size = info->n_datas * sizeof(struct spa_chunk);
	if (SPA_FLAG_IS_SET(info->flags, SPA_BUFFER_ALLOC_FLAG_INLINE_CHUNK)) {
		cp = (struct spa_chunk*)skel;
		skel = SPA_PTROFF(skel, size, void);
	}
	else {
		cp = (struct spa_chunk*)data;
		data = SPA_PTROFF(data, size, void);
	}

	if (SPA_FLAG_IS_SET(info->flags, SPA_BUFFER_ALLOC_FLAG_INLINE_DATA))
		dp = &skel;
	else
		dp = &data;

	for (i = 0; i < info->n_datas; i++) {
		struct spa_data *d = &b->datas[i];

		*d = info->datas[i];
		d->chunk = &cp[i];
		d->chunk->reserved = 0;
		if (!SPA_FLAG_IS_SET(info->flags, SPA_BUFFER_ALLOC_FLAG_NO_DATA)) {
			*dp = (void *)SPA_ROUND_UP_N((uintptr_t)*dp, info->data_aligns[i]);
			d->data = *dp;
			*dp = SPA_PTROFF(*dp, d->maxsize, void);
		}
	}
	return b;
}

/**
 * Layout an array of buffers
 *
 * Use the allocation info to layout the memory of an array of buffers.
 *
 * \a skel_mem should point to at least info->skel_size * \a n_buffers bytes
 * of memory.
 * \a data_mem should point to at least info->mem_size * \a n_buffers bytes
 * of memory.
 *
 * \param info the allocation info for one buffer
 * \param n_buffers the number of buffers to create
 * \param buffers a array with space to hold \a n_buffers pointers to buffers
 * \param skel_mem memory for the struct \ref spa_buffer
 * \param data_mem memory for the meta, chunk, memory of the buffer if not
 *		inlined in the skeleton.
 * \return 0 on success, -EINVAL for invalid storage, -EOVERFLOW on overflow.
 *
 */
SPA_API_BUFFER_ALLOC int
spa_buffer_alloc_layout_array(struct spa_buffer_alloc_info *info,
			      uint32_t n_buffers, struct spa_buffer *buffers[],
			      void *skel_mem, void *data_mem)
{
	uint32_t i;
	int res;

	if ((res = spa_buffer_alloc_check_span(buffers, sizeof(*buffers), n_buffers,
				SPA_ALIGNOF(struct spa_buffer *))) < 0 ||
	    (res = spa_buffer_alloc_check_layout(info, n_buffers, skel_mem, data_mem)) < 0)
		return res;
	for (i = 0; i < n_buffers; i++) {
		buffers[i] = spa_buffer_alloc_layout(info, skel_mem, data_mem);
		if (buffers[i] == NULL)
			return -errno;
		skel_mem = SPA_PTROFF(skel_mem, info->skel_size, void);
		data_mem = SPA_PTROFF(data_mem, info->mem_size, void);
	}
	return 0;
}

/**
 * Allocate an array of buffers
 *
 * Allocate \a n_buffers with the given metadata, memory and alignment
 * information.
 *
 * The buffer array, structures, data and metadata will all be allocated
 * in one block of memory with the proper requested alignment.
 *
 * \param n_buffers the number of buffers to create
 * \param flags extra flags
 * \param n_metas number of metadatas
 * \param metas \a n_metas metadata specification
 * \param n_datas number of datas
 * \param datas \a n_datas memory specification
 * \param data_aligns \a n_datas alignment specifications
 * \returns an array of \a n_buffers pointers to struct \ref spa_buffer
 *     with the given metadata, data and alignment or NULL when
 *     allocation failed.
 *
 */
SPA_API_BUFFER_ALLOC struct spa_buffer **
spa_buffer_alloc_array(uint32_t n_buffers, uint32_t flags,
		       uint32_t n_metas, struct spa_meta metas[],
		       uint32_t n_datas, struct spa_data datas[],
		       uint32_t data_aligns[])
{
	struct spa_buffer **buffers;
	struct spa_buffer_alloc_info info;
	size_t bytes;
	void *skel;
	int res;

	info.flags = flags | SPA_BUFFER_ALLOC_FLAG_INLINE_ALL;
	if ((res = spa_buffer_alloc_fill_info(&info, n_metas, metas, n_datas, datas, data_aligns)) < 0 ||
	    (res = spa_buffer_alloc_skeleton_size(&info, n_buffers, &bytes)) < 0) {
		errno = -res;
		return NULL;
	}
	buffers = (struct spa_buffer **)calloc(1, bytes);
	if (buffers == NULL)
		return NULL;

	skel = SPA_PTR_ALIGN(buffers + n_buffers, info.max_align, void);
	res = spa_buffer_alloc_layout_array(&info, n_buffers, buffers, skel, NULL);
	if (res < 0) {
		free(buffers);
		errno = -res;
		return NULL;
	}
	return buffers;
}

/**
 * \}
 */

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SPA_BUFFER_ALLOC_H */
