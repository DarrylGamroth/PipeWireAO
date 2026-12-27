/* Simple Plugin API */
/* SPDX-FileCopyrightText: Copyright © 2018 Wim Taymans */
/* SPDX-License-Identifier: MIT */

#ifndef SPA_PARAM_BUFFERS_H
#define SPA_PARAM_BUFFERS_H

#include <spa/param/param.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * \addtogroup spa_param
 * \{
 */

/** properties for SPA_TYPE_OBJECT_ParamBuffers */
enum spa_param_buffers {
	SPA_PARAM_BUFFERS_START,
	SPA_PARAM_BUFFERS_buffers,	/**< number of buffers (Int) */
	SPA_PARAM_BUFFERS_blocks,	/**< number of data blocks per buffer (Int) */
	SPA_PARAM_BUFFERS_size,		/**< nonnegative data block size in bytes (Long)*/
	SPA_PARAM_BUFFERS_stride,	/**< signed byte stride of data block memory (Long) */
	SPA_PARAM_BUFFERS_align,	/**< alignment of data block memory (Int) */
	SPA_PARAM_BUFFERS_dataType,	/**< possible memory types (flags choice Int, mask of enum spa_data_type) */
	SPA_PARAM_BUFFERS_metaType,	/**< required meta data types (Int, mask of enum spa_meta_type) */

	SPA_PARAM_BUFFERS_START_PipeWireAO = 0x1000000,
	SPA_PARAM_BUFFERS_pageSizeHint = SPA_PARAM_BUFFERS_START_PipeWireAO,	/**< preferred backing page size (Id enum spa_buffer_page_size_hint) */
};

SPA_STATIC_ASSERT(SPA_PARAM_BUFFERS_pageSizeHint == 0x1000000,
		"PipeWireAO buffer page-size property ABI");

/** Best-effort backing page size for host-allocated shared memory. */
enum spa_buffer_page_size_hint {
	SPA_BUFFER_PAGE_SIZE_NORMAL,		/**< ordinary system pages */
	SPA_BUFFER_PAGE_SIZE_HUGE_DEFAULT,	/**< system default huge-page size */
	SPA_BUFFER_PAGE_SIZE_HUGE_2MB,		/**< 2 MiB huge pages */
	SPA_BUFFER_PAGE_SIZE_HUGE_1GB,		/**< 1 GiB huge pages */
};

/** properties for SPA_TYPE_OBJECT_ParamMeta */
enum spa_param_meta {
	SPA_PARAM_META_START,
	SPA_PARAM_META_type,		/**< the metadata, one of enum spa_meta_type (Id enum spa_meta_type) */
	SPA_PARAM_META_size,		/**< the expected maximum size the meta (Int) */
	SPA_PARAM_META_features,	/**< meta data features (Features Int) */
	SPA_PARAM_META_required = 0x1000000, /**< required exact type/size capability (Bool) */
};

/** properties for SPA_TYPE_OBJECT_ParamIO */
enum spa_param_io {
	SPA_PARAM_IO_START,
	SPA_PARAM_IO_id,	/**< type ID, uniquely identifies the io area (Id enum spa_io_type) */
	SPA_PARAM_IO_size,	/**< size of the io area (Int) */
};

/**
 * \}
 */

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SPA_PARAM_BUFFERS_H */
