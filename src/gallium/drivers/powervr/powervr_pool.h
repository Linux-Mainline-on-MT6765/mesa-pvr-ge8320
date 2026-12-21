/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_POOL_H
#define POWERVR_POOL_H

#include <stdbool.h>
#include <stdint.h>

#include "util/list.h"
#include "util/simple_mtx.h"

#include "pvr_types.h"
#include "winsys/pvr_drm.h"

struct powervr_screen;

typedef struct _pdsc_program pdsc_program;

/* A suballocation from a heap-backed pool block. The contents are immutable
 * once handed out and stay valid until the last reference is dropped.
 */
struct powervr_pool_alloc {
   struct powervr_pool_block *block;
   uint64_t offset;
   uint64_t size;
   void *map;
   pvr_dev_addr_t dev_addr;
};

struct powervr_pool_block {
   struct list_head link;
   struct powervr_pool *pool;

   struct pvr_drm_bo *bo;
   struct pvr_drm_vma *vma;
   void *map;

   uint64_t size;
   uint64_t used;
   unsigned refs;
};

struct powervr_pool {
   struct powervr_screen *screen;
   enum drm_pvr_heap_id heap_id;
   uint64_t block_size;
   uint64_t alignment;

   struct list_head blocks;

   simple_mtx_t lock;
};

void powervr_pool_init(struct powervr_pool *pool,
                       struct powervr_screen *screen,
                       enum drm_pvr_heap_id heap_id,
                       uint64_t block_size,
                       uint64_t alignment);
void powervr_pool_fini(struct powervr_pool *pool);

bool powervr_pool_alloc(struct powervr_pool *pool,
                        uint64_t size,
                        uint64_t alignment,
                        struct powervr_pool_alloc *alloc_out);
void powervr_pool_alloc_ref(struct powervr_pool_alloc *alloc);
void powervr_pool_alloc_unref(struct powervr_pool_alloc *alloc);

/* Copy code into a pool, leaving a mapped 32-byte USC prefetch tail. */
bool powervr_pool_upload_usc(struct powervr_pool *pool,
                             const void *code,
                             uint64_t size,
                             struct powervr_pool_alloc *alloc_out);

/* Upload a PDS program's data segment and (when code_offset is nonzero) its
 * linked code segment, returning heap-relative offsets.
 */
struct powervr_pds_upload {
   struct powervr_pool_alloc alloc;
   void *map;

   uint32_t data_offset;
   uint32_t data_size;
   uint32_t code_offset;
   uint32_t code_size;
};

bool powervr_pool_upload_pds(struct powervr_pool *pool,
                             pdsc_program *program,
                             uint32_t code_offset,
                             const void *data,
                             uint32_t data_size,
                             struct powervr_pds_upload *upload_out);

#endif /* POWERVR_POOL_H */
