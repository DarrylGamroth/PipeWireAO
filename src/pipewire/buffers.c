/* PipeWire */
/* SPDX-FileCopyrightText: Copyright © 2019 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#include <spa/node/utils.h>
#include <spa/pod/iter.h>
#include <spa/param/param.h>
#include <spa/param/format-utils.h>
#include <spa/buffer/alloc.h>
#include <spa/utils/overflow.h>
#include <spa/debug/types.h>

#include "pipewire/keys.h"
#include "pipewire/private.h"

#include "buffers.h"

PW_LOG_TOPIC_EXTERN(log_buffers);
#define PW_LOG_TOPIC_DEFAULT log_buffers

#define MAX_ALIGN	32u
#define MAX_METAS	64u
#define MAX_BLOCKS	256u

struct port {
	struct spa_node *node;
	enum spa_direction direction;
	uint32_t port_id;
};

/* Allocate an array of buffers that can be shared */
static int alloc_buffers(struct pw_mempool *pool,
			 uint32_t n_buffers,
			 uint32_t n_metas,
			 struct spa_meta *metas,
			 uint32_t n_datas,
			 uint64_t *data_sizes,
			 uint32_t *data_aligns,
			 uint32_t *data_types,
			 enum spa_buffer_page_size_hint page_size_hint,
			 uint32_t flags,
			 struct pw_buffers *allocation)
{
	struct spa_buffer **buffers;
	void *skel, *data;
	uint32_t i, j;
	struct spa_data *datas;
	struct pw_memblock *m;
	struct spa_buffer_alloc_info info = { 0, };
	size_t skel_alloc;
	int res;

	datas = alloca(sizeof(struct spa_data) * n_datas);

	for (i = 0; i < n_datas; i++) {
		struct spa_data *d = &datas[i];
		spa_zero(*d);
		d->type = data_types[i];
		d->maxsize = data_sizes[i];
		if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_DYNAMIC))
			SPA_FLAG_SET(d->flags, SPA_DATA_FLAG_DYNAMIC);
		/* if we alloc, we know it will be READWRITE */
		if (!SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_NO_MEM))
			SPA_FLAG_SET(d->flags, SPA_DATA_FLAG_READWRITE);
	}
	/* propagate NO_MEM flag to NO_DATA for the buffer alloc. This ensures,
	 * it does not try to set the data pointer in spa_data.  */
	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_NO_MEM))
		SPA_FLAG_SET(info.flags, SPA_BUFFER_ALLOC_FLAG_NO_DATA);

	/* if we don't share buffers, we can inline all meta/chunk/data with the
	 * skeleton */
	if (!SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_SHARED))
		SPA_FLAG_SET(info.flags, SPA_BUFFER_ALLOC_FLAG_INLINE_ALL);

	res = spa_buffer_alloc_fill_info(&info, n_metas, metas, n_datas, datas, data_aligns);
	if (res < 0)
		return res;
	if ((res = spa_buffer_alloc_skeleton_size(&info, n_buffers, &skel_alloc)) < 0)
		return res;

	buffers = calloc(1, skel_alloc);
	if (buffers == NULL)
		return -errno;

	skel = SPA_PTROFF(buffers, n_buffers * sizeof(struct spa_buffer *), void);
	skel = SPA_PTR_ALIGN(skel, info.max_align, void);

	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_SHARED)) {
		/* For shared data we use MemFd for meta/chunk/data */
		size_t mem_alloc;
		enum pw_memblock_flags memblock_flags = PW_MEMBLOCK_FLAG_READWRITE |
				PW_MEMBLOCK_FLAG_SEAL | PW_MEMBLOCK_FLAG_MAP;
		if (spa_overflow_mul(n_buffers, info.mem_size, &mem_alloc) || mem_alloc > PTRDIFF_MAX) {
			free(buffers);
			return -EOVERFLOW;
		}

		switch (page_size_hint) {
		case SPA_BUFFER_PAGE_SIZE_HUGE_DEFAULT:
			memblock_flags |= PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT;
			break;
		case SPA_BUFFER_PAGE_SIZE_HUGE_2MB:
			memblock_flags |= PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
					PW_MEMBLOCK_FLAG_HUGE_2MB_HINT;
			break;
		case SPA_BUFFER_PAGE_SIZE_HUGE_1GB:
			memblock_flags |= PW_MEMBLOCK_FLAG_HUGE_PAGES_HINT |
					PW_MEMBLOCK_FLAG_HUGE_1GB_HINT;
			break;
		case SPA_BUFFER_PAGE_SIZE_NORMAL:
		default:
			break;
		}
		m = pw_mempool_alloc(pool, memblock_flags,
				SPA_DATA_MemFd,
				mem_alloc);
		if (m == NULL) {
			free(buffers);
			return -errno;
		}
		data = m->map->ptr;
		if (SPA_FLAG_IS_SET(m->flags, PW_MEMBLOCK_FLAG_HUGE_PAGES)) {
			for (i = 0; i < n_datas; i++) {
				SPA_FLAG_SET(datas[i].flags, SPA_DATA_FLAG_HUGE_PAGES);
				if (m->page_size == 2U * 1024U * 1024U)
					SPA_FLAG_SET(datas[i].flags, SPA_DATA_FLAG_HUGE_2MB);
				else if (m->page_size == 1024U * 1024U * 1024U)
					SPA_FLAG_SET(datas[i].flags, SPA_DATA_FLAG_HUGE_1GB);
			}
		}
	} else {
		m = NULL;
		data = NULL;
	}

	pw_log_debug("%p: layout buffers skel:%p data:%p n_buffers:%d buffers:%p",
			allocation, skel, data, n_buffers, buffers);

	res = spa_buffer_alloc_layout_array(&info, n_buffers, buffers, skel, data);
	if (res < 0) {
		if (m)
			pw_memblock_unref(m);
		free(buffers);
		return res;
	}

	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_SHARED) &&
	    !SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_NO_MEM)) {
		/* set the fd and mappoffset into our shared memory */
		for (i = 0; i < n_buffers; i++) {
			struct spa_buffer *buf = buffers[i];
			for (j = 0; j < buf->n_datas; j++) {
				struct spa_data *d = &buf->datas[j];
				d->fd = m->fd;
				d->mapoffset = SPA_PTRDIFF(d->data, data);
				SPA_FLAG_SET(d->flags, SPA_DATA_FLAG_MAPPABLE);
			}
		}
	}

	allocation->mem = m;
	allocation->n_buffers = n_buffers;
	allocation->buffers = buffers;
	allocation->flags = flags;

	return 0;
}

static bool is_custom_meta(const struct spa_pod *param)
{
	uint32_t type;
	return param != NULL && spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamMeta,
			NULL, SPA_PARAM_META_type, SPA_POD_Id(&type)) >= 0 &&
		type >= SPA_META_START_custom;
}

/* Optional Pod parsing treats the wrong type as missing. Validate every
 * byte property before fixation so invalid proposals cannot use defaults. */
static bool valid_buffer_bytes(const struct spa_pod *param)
{
	const struct spa_pod_prop *prop;
	bool size_seen = false, stride_seen = false;

	if (!spa_pod_is_object_type(param, SPA_TYPE_OBJECT_ParamBuffers))
		return false;
	SPA_POD_OBJECT_FOREACH((const struct spa_pod_object *)param, prop) {
		const struct spa_pod *v;
		uint32_t count, choice, i;
		bool *seen;

		if (prop->key == SPA_PARAM_BUFFERS_size)
			seen = &size_seen;
		else if (prop->key == SPA_PARAM_BUFFERS_stride)
			seen = &stride_seen;
		else
			continue;
		if (*seen)
			return false;
		*seen = true;
		v = spa_pod_get_values(&prop->value, &count, &choice);
		if (v == NULL || v->type != SPA_TYPE_Long || v->size != sizeof(int64_t) ||
		    count == 0 || (choice == SPA_CHOICE_Range && count != 3) ||
		    (choice == SPA_CHOICE_Step && count != 4) ||
		    (choice != SPA_CHOICE_None && choice != SPA_CHOICE_Enum &&
		     choice != SPA_CHOICE_Range && choice != SPA_CHOICE_Step))
			return false;
		const int64_t *values = SPA_POD_BODY_CONST(v);
		if (prop->key == SPA_PARAM_BUFFERS_size)
			for (i = 0; i < count; i++)
				if (values[i] < 0)
					return false;
		if ((choice == SPA_CHOICE_Range || choice == SPA_CHOICE_Step) &&
		    (values[1] > values[2] || (choice == SPA_CHOICE_Step && values[3] <= 0)))
			return false;
	}
	return true;
}

static int
param_filter(struct pw_buffers *this,
	     struct port *in_port,
	     struct port *out_port,
	     uint32_t id,
	     struct spa_pod_builder *result)
{
	uint8_t ibuf[16384];
        struct spa_pod_builder ib = { 0 };
	struct spa_pod *oparam, *iparam;
	uint32_t iidx, oidx;
	int in_res = -EIO, out_res = -EIO, num = 0;

	for (iidx = 0;;) {
	        spa_pod_builder_init(&ib, ibuf, sizeof(ibuf));
		pw_log_debug("%p: input param %d id:%d", this, iidx, id);
		in_res = spa_node_port_enum_params_sync(in_port->node,
						in_port->direction, in_port->port_id,
						id, &iidx, NULL, &iparam, &ib);

		if (in_res < 1) {
			/* in_res == -ENOENT  : unknown parameter, assume NULL and we will
			 *                      exit the loop below.
			 * in_res < 1         : some error or no data, exit now
			 */
			if (in_res == -ENOENT)
				iparam = NULL;
			else
				break;
		}

		if (id == SPA_PARAM_Buffers && iparam && !valid_buffer_bytes(iparam))
			return -EINVAL;
		/* Required is a local admission obligation, not a value intersection. */
		if (id == SPA_PARAM_Meta && iparam != NULL) {
			struct spa_pod_prop *required = (struct spa_pod_prop *)spa_pod_find_prop(iparam, NULL, SPA_PARAM_META_required);
			if (required != NULL) {
				uint32_t bytes = SPA_ROUND_UP_N(SPA_POD_PROP_SIZE(required), 8);
				uint32_t offset = SPA_PTRDIFF(required, iparam);
				memmove(required, SPA_PTROFF(required, bytes, void), SPA_POD_SIZE(iparam) - offset - bytes);
				iparam->size -= bytes;
			}
		}
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, iparam);

		for (oidx = 0;;) {
			struct spa_pod_builder_state state;
			spa_pod_builder_get_state(result, &state);
			pw_log_debug("%p: output param %d id:%d", this, oidx, id);
			out_res = spa_node_port_enum_params_sync(out_port->node,
						out_port->direction, out_port->port_id,
						id, &oidx, iparam, &oparam, result);

			/* out_res < 1 : no value or error, exit now */
			if (out_res < 1)
				break;

			if (id == SPA_PARAM_Buffers && !valid_buffer_bytes(oparam))
				return -EINVAL;
			/* Custom records need explicit support on both peers. A missing Meta
			 * parameter remains permissive for established metadata types. */
			if (id == SPA_PARAM_Meta && in_res == -ENOENT && is_custom_meta(oparam)) {
				spa_pod_builder_reset(result, &state);
				continue;
			}
			pw_log_pod(SPA_LOG_LEVEL_DEBUG, oparam);
			num++;
		}
		if (out_res == -ENOENT && iparam &&
		    !(id == SPA_PARAM_Meta && is_custom_meta(iparam))) {
			/* no output param known but we have an input param,
			 * use that one */
			spa_pod_builder_raw_padded(result, iparam, SPA_POD_SIZE(iparam));
			num++;
		}
		/* no more input values, exit */
		if (in_res < 1)
			break;
	}
	if (num == 0) {
		if (out_res == -ENOENT && in_res == -ENOENT)
			return 0;
		if (in_res < 0)
			return in_res;
		if (out_res < 0)
			return out_res;
		return -EINVAL;
	}
	return num;
}

/* Read requirements before intersection: a missing type must not disappear. */
static int check_required_metas(const struct port *port,
		const struct spa_meta *metas, uint32_t n_metas)
{
	uint8_t storage[4096];
	struct spa_pod_builder builder;
	uint32_t index = 0, count = 0, seen[MAX_METAS];
	struct spa_pod *param;
	int res;
	for (;;) {
		uint32_t type, size, features = 0;
		bool required = false, found = false;
		spa_pod_builder_init(&builder, storage, sizeof(storage));
		res = spa_node_port_enum_params_sync(port->node, port->direction, port->port_id,
			SPA_PARAM_Meta, &index, NULL, &param, &builder);
		if (res == -ENOENT || res == 0) return 0;
		if (res < 0) return res;
		spa_pod_fixate(param);
		if (++count > MAX_METAS || spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamMeta, NULL,
		    SPA_PARAM_META_type, SPA_POD_Id(&type), SPA_PARAM_META_size, SPA_POD_Int(&size),
		    SPA_PARAM_META_features, SPA_POD_OPT_Int(&features),
		    SPA_PARAM_META_required, SPA_POD_OPT_Bool(&required)) < 0) return -EINVAL;
		if (!spa_meta_record_layout_validate(type, size, INT32_MAX) ||
		    (type >= SPA_META_START_features && features != 0)) return -ENOTSUP;
		for (uint32_t i = 0; i + 1 < count; i++) if (seen[i] == type) return -EEXIST;
		seen[count - 1] = type;
		for (uint32_t i = 0; i < n_metas; i++)
			if (metas[i].type == type && metas[i].size == size) found = true;
		if (required && !found) return -ENOTSUP;
		if (required && features != 0) {
			found = false;
			for (uint32_t i = 0; i < n_metas; i++)
				if (metas[i].type == SPA_META_TYPE_FEATURES(type, features)) found = true;
			if (!found) return -ENOTSUP;
		}
	}
}

static bool port_is_ndarray(const struct port *port)
{
	uint8_t storage[4096];
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
	struct spa_pod *param;
	uint32_t index = 0, media_type, media_subtype;
	return spa_node_port_enum_params_sync(port->node, port->direction, port->port_id,
		SPA_PARAM_Format, &index, NULL, &param, &builder) > 0 &&
		spa_format_parse(param, &media_type, &media_subtype) >= 0 &&
		media_type == SPA_MEDIA_TYPE_application && media_subtype == SPA_MEDIA_SUBTYPE_ndarray;
}

SPA_EXPORT
int pw_buffers_negotiate(struct pw_context *context, uint32_t flags,
		struct spa_node *outnode, uint32_t out_port_id,
		struct spa_node *innode, uint32_t in_port_id,
		struct pw_buffers *result)
{
	struct spa_pod **params;
	uint8_t buffer[16384];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	uint32_t i, j, offset, n_params, n_metas;
	struct spa_meta *metas;
	uint32_t min_buffers, max_buffers, blocks, page_size_hint;
	int64_t minsize, stride;
	uint32_t align;
	uint64_t *data_sizes;
	uint32_t *data_aligns;
	uint32_t types, *data_types;
	bool missing_required_meta = false;
	struct port output = { outnode, SPA_DIRECTION_OUTPUT, out_port_id };
	struct port input = { innode, SPA_DIRECTION_INPUT, in_port_id };
	int res;

	if (flags & PW_BUFFERS_FLAG_IN_PRIORITY) {
		struct port tmp = output;
		output = input;
		input = tmp;
	}

	/* collect buffers */
	res = param_filter(result, &input, &output, SPA_PARAM_Buffers, &b);
	if (res < 0) {
		pw_context_debug_port_params(context, input.node, input.direction,
				input.port_id, SPA_PARAM_Buffers, res,
				"input param");
		pw_context_debug_port_params(context, output.node, output.direction,
				output.port_id, SPA_PARAM_Buffers, res,
				"output param");
		return res;
	}

	/* collect metadata */
	n_params = res;
	if ((res = param_filter(result, &input, &output, SPA_PARAM_Meta, &b)) > 0)
		n_params += res;

	if (n_params > MAX_METAS * 2)
		return -EINVAL;

	metas = alloca(sizeof(struct spa_meta) * n_params * 2);

	n_metas = 0;
	params = alloca(n_params * sizeof(struct spa_pod *));
	for (i = 0, offset = 0; i < n_params; i++) {
		uint32_t type, size, features = 0;

		params[i] = SPA_PTROFF(buffer, offset, struct spa_pod);
		spa_pod_fixate(params[i]);
		pw_log_debug("%p: fixated param %d:", result, i);
		pw_log_pod(SPA_LOG_LEVEL_DEBUG, params[i]);
		offset += SPA_ROUND_UP_N(SPA_POD_SIZE(params[i]), 8);

		if (!spa_pod_is_object_type (params[i], SPA_TYPE_OBJECT_ParamMeta))
			continue;
		if (spa_pod_parse_object(params[i],
					SPA_TYPE_OBJECT_ParamMeta, NULL,
					SPA_PARAM_META_type, SPA_POD_Id(&type),
					SPA_PARAM_META_size, SPA_POD_Int(&size),
					SPA_PARAM_META_features, SPA_POD_OPT_Int(&features)) < 0) {
			pw_log_warn("%p: invalid Meta param", result);
			continue;
		}

		if (!spa_meta_record_layout_validate(type, size, INT32_MAX) ||
		    (type >= SPA_META_START_features && features != 0)) return -ENOTSUP;
		for (j = 0; j < n_metas; j++) if (metas[j].type == type) return -EEXIST;
		if (n_metas + 1 + (features != 0) > MAX_METAS) return -ENOSPC;

		pw_log_debug("%p: enable meta %s size:%d", result,
				spa_debug_type_find_name(spa_type_meta_type, type), size);

		metas[n_metas].type = type;
		metas[n_metas].size = size;
		n_metas++;
		if (features != 0) {
			metas[n_metas].type = SPA_META_TYPE_FEATURES(type, features);
			metas[n_metas].size = 0;
			n_metas++;
		}
	}

	if ((res = check_required_metas(&input, metas, n_metas)) < 0 ||
	    (res = check_required_metas(&output, metas, n_metas)) < 0) return res;

	/* The ndarray profile bounds allocation, not merely first-use admission. */
	if (port_is_ndarray(&input) || port_is_ndarray(&output)) {
		uint32_t metadata_bytes = 0;
		for (i = 0; i < n_metas; i++) {
			if (metas[i].size > SPA_META_MAX_BYTES ||
			    SPA_ROUND_UP_N(metas[i].size, 8) > SPA_META_MAX_BYTES - metadata_bytes)
				return -ENOSPC;
			metadata_bytes += SPA_ROUND_UP_N(metas[i].size, 8);
		}
	}

	max_buffers = context->settings.link_max_buffers;
	min_buffers = 1;

	align = pw_properties_get_uint32(context->properties, PW_KEY_CPU_MAX_ALIGN, MAX_ALIGN);

	minsize = stride = 0;
	types = SPA_ID_INVALID; /* bitmask of allowed types */
	blocks = 1;
	page_size_hint = SPA_BUFFER_PAGE_SIZE_NORMAL;

	for (i = 0; i < n_params; i++) {
		uint32_t qmax_buffers = max_buffers, qalign = align;
		int64_t qminsize = minsize, qstride = stride;
		uint32_t qtypes = types, qblocks = blocks, qmetas = 0;
		uint32_t qpage_size_hint = page_size_hint;

		if (!spa_pod_is_object_type (params[i], SPA_TYPE_OBJECT_ParamBuffers))
			continue;

		if (spa_pod_parse_object(params[i],
				SPA_TYPE_OBJECT_ParamBuffers, NULL,
				SPA_PARAM_BUFFERS_buffers,  SPA_POD_OPT_Int(&qmax_buffers),
				SPA_PARAM_BUFFERS_blocks,   SPA_POD_OPT_Int(&qblocks),
				SPA_PARAM_BUFFERS_size,     SPA_POD_OPT_Long(&qminsize),
				SPA_PARAM_BUFFERS_stride,   SPA_POD_OPT_Long(&qstride),
				SPA_PARAM_BUFFERS_align,    SPA_POD_OPT_Int(&qalign),
				SPA_PARAM_BUFFERS_dataType, SPA_POD_OPT_Int(&qtypes),
				SPA_PARAM_BUFFERS_metaType, SPA_POD_OPT_Int(&qmetas),
				SPA_PARAM_BUFFERS_pageSizeHint, SPA_POD_OPT_Id(&qpage_size_hint)) < 0 ||
		    qminsize < 0)
			return -EINVAL;
		for (j = 0; qmetas != 0 && j < n_metas; j++)
			if (metas[j].type < 32)
				SPA_FLAG_CLEAR(qmetas, 1u << metas[j].type);
		if (qmetas != 0) {
			missing_required_meta = true;
			continue;
		}
		if (qpage_size_hint > SPA_BUFFER_PAGE_SIZE_HUGE_1GB) {
			pw_log_warn("%p: unsupported page-size hint %u", result,
					qpage_size_hint);
			continue;
		}

		max_buffers =
		    qmax_buffers == 0 ? max_buffers : SPA_MIN(qmax_buffers,
						      max_buffers);
		blocks = SPA_CLAMP(qblocks, blocks, MAX_BLOCKS);
		minsize = qminsize;
		stride = qstride;
		align = SPA_MAX(align, qalign);
		types = qtypes;
		page_size_hint = qpage_size_hint;

		pw_log_debug("%p: %u %"PRId64" %"PRId64" %u %u %u -> %u %"PRId64" %"PRId64" %u %u %u", result,
				qblocks, qminsize, qstride, qmax_buffers, qalign, qtypes,
				blocks, minsize, stride, max_buffers, align, types);
		break;
	}
	if (i == n_params) {
		if (missing_required_meta)
			return -ENOTSUP;
		pw_log_warn("%p: no buffers param", result);
		minsize = context->settings.clock_quantum_limit;
		max_buffers = 2u;
	}

	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_ASYNC))
		min_buffers += 1;
	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_DELAYED))
		min_buffers += 1;

	max_buffers = SPA_MAX(min_buffers, max_buffers);

	if (SPA_FLAG_IS_SET(flags, PW_BUFFERS_FLAG_NO_MEM)) {
		/* don't alloc memory, the meta/chunk data will be in
		 * shared mem if PW_BUFFERS_FLAG_SHARED is set. The data
		 * is blank, to be filled by the node later. */
		minsize = 0;
	} else {
		/* we allocate memory, find a good type */
		if (types & (1<<SPA_DATA_MemPtr)) {
			/* if we need MemPtr, we either have the memory inline
			 * with the skeleton of in shared mem with
			 * PW_BUFFERS_FLAG_SHARED. We will simply mmap the data and
			 * point the MemPtr to the memory. */
			types = SPA_DATA_MemPtr;
		}
		else if (types & (1<<SPA_DATA_MemFd)) {
			/* if we need MemFd, we move all the meta/chunk/data
			 * into SHARED mem and use the global memfd for buffer
			 * data as well. Align the buffer datas to page size to make
			 * it easier to mmap. */
			types = SPA_DATA_MemFd;
			SPA_FLAG_SET(flags, PW_BUFFERS_FLAG_SHARED);
			align = SPA_MAX((long)align, context->sc_pagesize);
		}
		else
			return -ENOTSUP;
	}

	data_sizes = alloca(sizeof(*data_sizes) * blocks);
	data_aligns = alloca(sizeof(uint32_t) * blocks);
	data_types = alloca(sizeof(uint32_t) * blocks);

	for (i = 0; i < blocks; i++) {
		data_sizes[i] = (uint64_t)minsize;
		data_aligns[i] = align;
		data_types[i] = types;
	}

	if ((res = alloc_buffers(context->pool,
				 max_buffers,
				 n_metas,
				 metas,
				 blocks,
				 data_sizes,
				 data_aligns, data_types,
				 page_size_hint,
				 flags,
				 result)) < 0) {
		pw_log_error("%p: can't alloc buffers: %s", result, spa_strerror(res));
	}

	return res;
}

SPA_EXPORT
void pw_buffers_clear(struct pw_buffers *buffers)
{
	pw_log_debug("%p: clear %d buffers:%p", buffers, buffers->n_buffers, buffers->buffers);
	if (buffers->mem)
		pw_memblock_unref(buffers->mem);
	free(buffers->buffers);
	spa_zero(*buffers);
}
