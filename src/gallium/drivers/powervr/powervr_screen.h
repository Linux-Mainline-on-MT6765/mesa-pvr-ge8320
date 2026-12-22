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
#define POWERVR_RT_CACHE_SLOTS 16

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

   /* Idle render target datasets, oldest first. Guarded by rt_cache_lock;
    * every entry owns one reference.
    */
   simple_mtx_t rt_cache_lock;
   bool rt_cache_enabled;
   unsigned rt_cache_count;
   struct powervr_dataset *rt_cache[POWERVR_RT_CACHE_SLOTS];

   uint32_t max_render_size;
};

bool powervr_global_fl_init(struct powervr_screen *screen);

static inline struct powervr_screen *
powervr_screen(struct pipe_screen *pscreen)
{
   return (struct powervr_screen *)pscreen;
}

#endif /* POWERVR_SCREEN_H */
