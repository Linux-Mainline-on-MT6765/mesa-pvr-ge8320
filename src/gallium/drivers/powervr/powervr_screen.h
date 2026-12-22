/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_SCREEN_H
#define POWERVR_SCREEN_H

#include <stdint.h>

#include "pipe/p_screen.h"
#include "util/simple_mtx.h"

#include "pco/pco.h"

#include "powervr_pool.h"

struct hash_table;
struct powervr_dataset;
struct pvr_drm;
struct pvr_drm_fl;
struct pvr_drm_vma;
struct renderonly;

/* Retired render target datasets kept for reuse. Datasets are pure GPU
 * metadata (mlist/region headers/vheap), independent of the attachments they
 * will be pointed at, so a dataset of identical dimensions is interchangeable.
 */

/* Canonical EOT (end-of-tile) USC uploads. The program is a pure function of
 * the two immediate PBE state words, so identical programs are shared across
 * batches until the slot is evicted.
 */
#define POWERVR_EOT_CACHE_SLOTS 16

struct powervr_eot_cache_entry {
   uint64_t key;
   struct powervr_pool_alloc code;
   uint32_t temps;
   unsigned pins;
   uint64_t last_used;
   bool valid;
};

struct powervr_eot_cache {
   simple_mtx_t lock;
   bool enabled;
   uint64_t clock;
   struct powervr_eot_cache_entry entries[POWERVR_EOT_CACHE_SLOTS];
};

/* Canonical background clear/load USC uploads. The program is a pure function
 * of the operation, the source format and the output dwords, so warmed
 * targets stop recompiling it on every submit.
 */
#define POWERVR_BG_CACHE_SLOTS 16

struct powervr_bg_cache_entry {
   uint64_t key;
   struct powervr_pool_alloc code;
   uint32_t temps;
   uint32_t shareds;
   uint32_t entry_offset;
   bool dual_phase;
   unsigned pins;
   uint64_t last_used;
   bool valid;
};

struct powervr_bg_cache {
   simple_mtx_t lock;
   bool enabled;
   uint64_t clock;
   struct powervr_bg_cache_entry entries[POWERVR_BG_CACHE_SLOTS];
};

struct powervr_screen {
   struct pipe_screen base;

   struct pvr_drm *drm;
   struct renderonly *ro;

   /* Borrowed DRM fd owned by the screen. This is also the key of the
    * pipe-loader screen cache, so it must stay valid until destroy.
    */
   int drm_fd;

   pco_ctx *pco;
   struct nir_shader_compiler_options nir_opts[MESA_SHADER_STAGES];

   /* Device-wide PM free list. Render target datasets chain a local free list
    * to it.
    */
   struct pvr_drm_fl *global_fl;
   struct pvr_drm_vma *global_fl_vma;
   uint32_t global_fl_max_pages;

   /* Upload pools. Allocations are immutable until their last batch user
    * completes.
    */
   struct powervr_pool general_pool;
   struct powervr_pool pds_pool;
   struct powervr_pool usc_pool;

   /* Compiled shader variant cache. */
   simple_mtx_t program_lock;
   struct hash_table *programs;


   /* Shared EOT USC programs, pinned while a batch can still execute them. */
   struct powervr_eot_cache eot_cache;

   /* Shared background clear/load USC programs, pinned the same way. */
   struct powervr_bg_cache bg_cache;

   /* Submission timeline. One sync object carries every render submit as a
    * monotonic point, so consecutive submissions chain on the GPU instead of
    * creating and destroying a binary sync object per batch. Points are never
    * reused, which lets a fence outlive the context that submitted it.
    */
   simple_mtx_t timeline_lock;
   uint32_t timeline_handle;
   uint64_t timeline_next;
   bool async_chain_enabled;

   uint32_t max_render_size;
};

bool powervr_global_fl_init(struct powervr_screen *screen);

static inline struct powervr_screen *
powervr_screen(struct pipe_screen *pscreen)
{
   return (struct powervr_screen *)pscreen;
}

#endif /* POWERVR_SCREEN_H */
