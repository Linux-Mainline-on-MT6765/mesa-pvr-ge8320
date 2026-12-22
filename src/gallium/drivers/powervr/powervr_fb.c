/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_fb.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "drm-uapi/pvr_drm.h"

#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/u_debug.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "common/pvr_device_info.h"
#include "common/pvr_rogue_render.h"
#include "winsys/pvr_drm.h"

#include "powervr_context.h"
#include "powervr_screen.h"
#include "powervr_resource.h"

#define PVR_GLOBAL_FREE_LIST_INITIAL_SIZE (2ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_MAX_SIZE (256ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_GROW_SIZE (1ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_GROW_THRESHOLD 13

static bool
powervr_fl_create(struct powervr_screen *screen,
                  uint32_t initial_pages,
                  uint32_t max_pages,
                  uint32_t grow_pages,
                  uint32_t grow_threshold,
                  struct pvr_drm_fl *parent,
                  struct pvr_drm_fl **fl_out,
                  struct pvr_drm_vma **vma_out)
{
   struct pvr_drm_heap *heap =
      pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL);
   uint64_t size = (uint64_t)MAX2(max_pages, 1) * sizeof(uint32_t);
   struct pvr_drm_bo *bo;
   struct pvr_drm_vma *vma;
   int ret;

   ret = pvr_drm_bo_create(screen->drm,
                           size,
                           64,
                           DRM_PVR_BO_BYPASS_DEVICE_CACHE |
                              DRM_PVR_BO_PM_FW_PROTECT,
                           &bo);
   if (ret)
      return false;

   ret = pvr_drm_vma_alloc(heap, size, 64, &vma);
   if (ret)
      goto err_bo;

   ret = pvr_drm_vma_map(vma, bo, 0, size, NULL);
   if (ret)
      goto err_vma;

   ret = pvr_drm_fl_create(screen->drm,
                           &(struct pvr_drm_fl_desc){
                              .backing = vma,
                              .parent = parent,
                              .initial_pages = initial_pages,
                              .max_pages = max_pages,
                              .grow_pages = grow_pages,
                              .grow_threshold = grow_threshold,
                           },
                           fl_out);
   if (ret)
      goto err_unmap;

   /* The VMA mapping keeps the BO alive. */
   pvr_drm_bo_unref(bo);
   *vma_out = vma;

   return true;

err_unmap:
   pvr_drm_vma_unmap(vma);

err_vma:
   pvr_drm_vma_free(vma);

err_bo:
   pvr_drm_bo_unref(bo);

   return false;
}

bool powervr_global_fl_init(struct powervr_screen *screen)
{
   const struct pvr_device_runtime_info *runtime = pvr_drm_runtime(screen->drm);
   uint32_t page_size =
      pvr_drm_heap_page_size(pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL));
   uint64_t max_size = MIN2(PVR_GLOBAL_FREE_LIST_MAX_SIZE,
                            runtime->max_free_list_size);

   screen->global_fl_max_pages = max_size / page_size;

   return powervr_fl_create(screen,
                            PVR_GLOBAL_FREE_LIST_INITIAL_SIZE / page_size,
                            screen->global_fl_max_pages,
                            PVR_GLOBAL_FREE_LIST_GROW_SIZE / page_size,
                            PVR_GLOBAL_FREE_LIST_GROW_THRESHOLD,
                            NULL,
                            &screen->global_fl,
                            &screen->global_fl_vma);
}

static struct pvr_drm_vma *
powervr_bo_vma_alloc(struct powervr_screen *screen,
                     uint64_t size,
                     uint64_t alignment,
                     struct pvr_drm_bo **bo_out)
{
   struct pvr_drm_heap *heap =
      pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL);
   struct pvr_drm_vma *vma;
   int ret;

   ret = pvr_drm_bo_create(screen->drm, size, alignment,
                           DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, bo_out);
   if (ret)
      return NULL;

   ret = pvr_drm_vma_alloc(heap, size, alignment, &vma);
   if (ret)
      goto err_bo;

   ret = pvr_drm_vma_map(vma, *bo_out, 0, size, NULL);
   if (ret)
      goto err_vma;

   return vma;

err_vma:
   pvr_drm_vma_free(vma);

err_bo:
   pvr_drm_bo_unref(*bo_out);
   *bo_out = NULL;

   return NULL;
}

void powervr_rt_cache_init(struct powervr_screen *screen)
{
   simple_mtx_init(&screen->rt_cache_lock, mtx_plain);
   screen->rt_cache_enabled = debug_get_bool_option("POWERVR_RT_CACHE", true);
}

static void powervr_dataset_destroy(struct powervr_dataset *rt);

/* A dataset is device-wide metadata: the attachments are programmed through
 * the PBE, not baked into the mlist or the region headers. So only the shape
 * needs to match, and only idle datasets may be reused.
 */
static bool
powervr_dataset_cache_eligible(struct powervr_screen *screen,
                               uint32_t width,
                               uint32_t height,
                               uint32_t samples,
                               uint32_t layers)
{
   return screen->rt_cache_enabled && width && height && samples <= 1 &&
          layers <= 1;
}

static struct powervr_dataset *
powervr_dataset_cache_take(struct powervr_screen *screen,
                           uint32_t width,
                           uint32_t height,
                           uint32_t samples,
                           uint32_t layers)
{
   struct powervr_dataset *rt = NULL;

   if (!powervr_dataset_cache_eligible(screen, width, height, samples, layers))
      return NULL;

   simple_mtx_lock(&screen->rt_cache_lock);
   for (unsigned i = 0; i < screen->rt_cache_count; i++) {
      struct powervr_dataset *entry = screen->rt_cache[i];

      if (entry->width != width || entry->height != height ||
          entry->samples != samples || entry->layers != layers)
         continue;

      screen->rt_cache_count--;
      memmove(&screen->rt_cache[i],
              &screen->rt_cache[i + 1],
              (screen->rt_cache_count - i) * sizeof(screen->rt_cache[0]));
      screen->rt_cache[screen->rt_cache_count] = NULL;
      /* The LRU keeps idle datasets at refcount zero; the caller gets the
       * first real reference.
       */
      entry->refcount = 1;
      rt = entry;
      break;
   }
   simple_mtx_unlock(&screen->rt_cache_lock);

   return rt;
}

/* Move an exclusively-owned dataset to the idle LRU. Returns false if the
 * caller must free it instead.
 */
static bool
powervr_dataset_cache_put(struct powervr_screen *screen,
                          struct powervr_dataset *rt)
{
   struct powervr_dataset *evicted = NULL;

   /* An unfinished dataset may still have geometry-only work queued on the
    * GPU; never recycle it.
    */
   if (rt->need_frag ||
       !powervr_dataset_cache_eligible(screen, rt->width, rt->height,
                                       rt->samples, rt->layers))
      return false;

   simple_mtx_lock(&screen->rt_cache_lock);
   if (screen->rt_cache_count == ARRAY_SIZE(screen->rt_cache)) {
      evicted = screen->rt_cache[0];
      screen->rt_cache_count--;
      memmove(&screen->rt_cache[0],
              &screen->rt_cache[1],
              screen->rt_cache_count * sizeof(screen->rt_cache[0]));
      screen->rt_cache[screen->rt_cache_count] = NULL;
   }
   screen->rt_cache[screen->rt_cache_count++] = rt;
   simple_mtx_unlock(&screen->rt_cache_lock);

   if (evicted)
      powervr_dataset_destroy(evicted);

   return true;
}

void powervr_rt_cache_fini(struct powervr_screen *screen)
{
   struct powervr_dataset *entries[POWERVR_RT_CACHE_SLOTS];
   unsigned count;

   simple_mtx_lock(&screen->rt_cache_lock);
   count = screen->rt_cache_count;
   memcpy(entries, screen->rt_cache, count * sizeof(entries[0]));
   memset(screen->rt_cache, 0, sizeof(screen->rt_cache));
   screen->rt_cache_count = 0;
   simple_mtx_unlock(&screen->rt_cache_lock);

   for (unsigned i = 0; i < count; i++)
      powervr_dataset_destroy(entries[i]);

   simple_mtx_destroy(&screen->rt_cache_lock);
}

struct powervr_dataset *
powervr_dataset_create(struct powervr_screen *screen,
                       uint32_t width,
                       uint32_t height,
                       uint32_t samples,
                       uint32_t layers)
{
   const struct pvr_device_info *dev_info = pvr_drm_info(screen->drm);
   const struct pvr_device_runtime_info *runtime = pvr_drm_runtime(screen->drm);
   struct pvr_drm_heap *general =
      pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL);
   const uint32_t page_size = pvr_drm_heap_page_size(general);
   struct powervr_dataset *rt;
   struct pvr_rt_mtile_info mtile;
   struct pvr_rogue_rt_vheap_rtc_info vheap_rtc;
   struct pvr_drm_hwrt_desc hwrt_desc;
   uint64_t local_bytes, rgn_size;
   uint32_t local_pages;
   int ret;

   rt = powervr_dataset_cache_take(screen, width, height, MAX2(samples, 1),
                                   MAX2(layers, 1));
   if (rt)
      return rt;

   rt = CALLOC_STRUCT(powervr_dataset);
   if (!rt)
      return NULL;

   rt->screen = screen;
   rt->refcount = 1;
   rt->width = width;
   rt->height = height;
   rt->samples = MAX2(samples, 1);
   rt->layers = MAX2(layers, 1);

   pvr_rogue_rt_mtile_info_setup(dev_info, &mtile, width, height, rt->samples);

   /* The KMD reports the minimum local free list in bytes. Round the byte
    * count to 64 KiB before converting it to pages.
    */
   local_bytes = ALIGN_POT(MIN2(runtime->min_free_list_size,
                                runtime->max_free_list_size),
                           64 * 1024);
   local_pages = local_bytes / page_size;

   if (!powervr_fl_create(screen,
                          local_pages,
                          local_pages,
                          0,
                          0,
                          screen->global_fl,
                          &rt->local_fl,
                          &rt->local_fl_vma))
      goto err_free;

   /* Vheap and RTC share one allocation. RTC is zero for one layer. */
   pvr_rogue_rt_vheap_rtc_info_init(dev_info, rt->layers, &vheap_rtc);
   rt->vheap_vma = powervr_bo_vma_alloc(screen,
                                       vheap_rtc.vheap_size + vheap_rtc.rtc_size,
                                       vheap_rtc.alignment,
                                       &rt->vheap_bo);
   if (!rt->vheap_vma)
      goto err_local_fl;

   rt->vheap_addr = pvr_drm_vma_addr(rt->vheap_vma);

   {
      uint64_t tpc_stride;

      pvr_rogue_rt_get_tail_ptr_stride_size(dev_info,
                                            &mtile,
                                            rt->layers,
                                            &tpc_stride,
                                            &rt->tpc_size);
      rt->tpc_stride = tpc_stride;
   }
   {
      /* tpc_stride is zero for a single layer; the tail pointer cache is
       * sized by tpc_size, so allocate that many bytes.
       */
      uint64_t tpc_alloc = ALIGN_POT(rt->tpc_size, 64);

      rt->tpc_vma = powervr_bo_vma_alloc(screen, tpc_alloc, 64, &rt->tpc_bo);
      if (!rt->tpc_vma)
         goto err_vheap;

      rt->tpc_addr = pvr_drm_vma_addr(rt->tpc_vma);
   }

   rt->mlist_size =
      pvr_rogue_rt_get_mlist_size((uint64_t)screen->global_fl_max_pages *
                                     page_size,
                                  (uint64_t)local_pages * page_size);
   rt->mlist_vma = powervr_bo_vma_alloc(screen,
                                       2 * rt->mlist_size,
                                        page_size,
                                        &rt->mlist_bo);
   if (!rt->mlist_vma)
      goto err_tpc;

   rt->mlist_addr[0] = pvr_drm_vma_addr(rt->mlist_vma);
   rt->mlist_addr[1] = PVR_DEV_ADDR_OFFSET(rt->mlist_addr[0], rt->mlist_size);

   pvr_rogue_rt_get_region_headers_stride_size(dev_info,
                                               &mtile,
                                               rt->layers,
                                               &rt->rgn_stride,
                                               &rgn_size);
   rt->rgn_vma = powervr_bo_vma_alloc(screen,
                                     2 * rgn_size + page_size,
                                      page_size,
                                      &rt->rgn_bo);
   if (!rt->rgn_vma)
      goto err_mlist;

   rt->rgn_addr[0] = pvr_drm_vma_addr(rt->rgn_vma);
   rt->rgn_addr[1] = PVR_DEV_ADDR_OFFSET(rt->rgn_addr[0], rgn_size);

   hwrt_desc = (struct pvr_drm_hwrt_desc){
      .local = rt->local_fl,
      .global = screen->global_fl,

      .width = width,
      .height = height,
      .samples = rt->samples,
      .layers = rt->layers,

      /* GE8320 has no ISP merge fields (no ERN42307). */

      .tpc_stride = rt->tpc_stride,
      .tpc_size = rt->tpc_size,

      .vheap_table = rt->vheap_addr,
      .rtc = PVR_DEV_ADDR_INVALID,
      .tpc = rt->tpc_addr,

      .rt_data = {
         [0] = {
            .pm_mlist = rt->mlist_addr[0],
            .macrotile_array = PVR_DEV_ADDR_INVALID,
            .rgn_header = rt->rgn_addr[0],
         },
         [1] = {
            .pm_mlist = rt->mlist_addr[1],
            .macrotile_array = PVR_DEV_ADDR_INVALID,
            .rgn_header = rt->rgn_addr[1],
         },
      },

      .rgn_header_size = pvr_rogue_rt_get_isp_region_size(dev_info, &mtile),
   };

   ret = pvr_drm_hwrt_create(screen->drm, &hwrt_desc, &rt->hwrt);
   if (ret)
      goto err_rgn;

   return rt;

err_rgn:
   pvr_drm_vma_unmap(rt->rgn_vma);
   pvr_drm_vma_free(rt->rgn_vma);
   pvr_drm_bo_unref(rt->rgn_bo);

err_mlist:
   pvr_drm_vma_unmap(rt->mlist_vma);
   pvr_drm_vma_free(rt->mlist_vma);
   pvr_drm_bo_unref(rt->mlist_bo);

err_tpc:
   pvr_drm_vma_unmap(rt->tpc_vma);
   pvr_drm_vma_free(rt->tpc_vma);
   pvr_drm_bo_unref(rt->tpc_bo);

err_vheap:
   pvr_drm_vma_unmap(rt->vheap_vma);
   pvr_drm_vma_free(rt->vheap_vma);
   pvr_drm_bo_unref(rt->vheap_bo);

err_local_fl:
   pvr_drm_fl_destroy(rt->local_fl);
   pvr_drm_vma_unmap(rt->local_fl_vma);
   pvr_drm_vma_free(rt->local_fl_vma);

err_free:
   FREE(rt);
   return NULL;
}

void powervr_dataset_ref(struct powervr_dataset *rt)
{
   rt->refcount++;
}

void powervr_dataset_unref(struct powervr_dataset *rt)
{
   if (!rt || --rt->refcount)
      return;

   if (powervr_dataset_cache_put(rt->screen, rt))
      return;

   powervr_dataset_destroy(rt);
}

static void
powervr_dataset_destroy(struct powervr_dataset *rt)
{
   pvr_drm_hwrt_destroy(rt->hwrt);

   pvr_drm_vma_unmap(rt->rgn_vma);
   pvr_drm_vma_free(rt->rgn_vma);
   pvr_drm_bo_unref(rt->rgn_bo);

   pvr_drm_vma_unmap(rt->mlist_vma);
   pvr_drm_vma_free(rt->mlist_vma);
   pvr_drm_bo_unref(rt->mlist_bo);

   pvr_drm_vma_unmap(rt->tpc_vma);
   pvr_drm_vma_free(rt->tpc_vma);
   pvr_drm_bo_unref(rt->tpc_bo);

   pvr_drm_vma_unmap(rt->vheap_vma);
   pvr_drm_vma_free(rt->vheap_vma);
   pvr_drm_bo_unref(rt->vheap_bo);

   pvr_drm_fl_destroy(rt->local_fl);
   pvr_drm_vma_unmap(rt->local_fl_vma);
   pvr_drm_vma_free(rt->local_fl_vma);

   FREE(rt);
}

static void
powervr_framebuffer_copy(struct pipe_framebuffer_state *dst,
                         const struct pipe_framebuffer_state *src)
{
   dst->width = src->width;
   dst->height = src->height;
   dst->layers = src->layers;
   dst->samples = src->samples;
   dst->nr_cbufs = src->nr_cbufs;
   dst->viewmask = src->viewmask;
   dst->pls_enabled = src->pls_enabled;

   for (unsigned i = 0; i < src->nr_cbufs; i++) {
      pipe_resource_reference(&dst->cbufs[i].texture, src->cbufs[i].texture);
      dst->cbufs[i] = src->cbufs[i];
   }

   for (unsigned i = src->nr_cbufs; i < PIPE_MAX_COLOR_BUFS; i++) {
      pipe_resource_reference(&dst->cbufs[i].texture, NULL);
      memset(&dst->cbufs[i], 0, sizeof(dst->cbufs[i]));
   }

   pipe_resource_reference(&dst->zsbuf.texture, src->zsbuf.texture);
   dst->zsbuf = src->zsbuf;

   pipe_resource_reference(&dst->resolve, src->resolve);
}

static void
powervr_framebuffer_unref(struct pipe_framebuffer_state *fb)
{
   for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; i++)
      pipe_resource_reference(&fb->cbufs[i].texture, NULL);

   pipe_resource_reference(&fb->zsbuf.texture, NULL);
   pipe_resource_reference(&fb->resolve, NULL);

   memset(fb, 0, sizeof(*fb));
}

/* True if two framebuffer states describe the same render target binding. The
 * HWRT dataset and the attachment descriptors only depend on these fields, so
 * an equal state can keep its dataset and its recorded batch.
 */
static bool
powervr_framebuffer_matches(const struct pipe_framebuffer_state *a,
                            const struct pipe_framebuffer_state *b)
{
   if (a->width != b->width || a->height != b->height ||
       a->samples != b->samples || a->layers != b->layers ||
       a->nr_cbufs != b->nr_cbufs)
      return false;

   for (unsigned i = 0; i < a->nr_cbufs; i++) {
      const struct pipe_surface *sa = &a->cbufs[i];
      const struct pipe_surface *sb = &b->cbufs[i];

      if (sa->texture != sb->texture || sa->format != sb->format ||
          sa->level != sb->level || sa->first_layer != sb->first_layer ||
          sa->last_layer != sb->last_layer)
         return false;
   }

   const struct pipe_surface *za = &a->zsbuf;
   const struct pipe_surface *zb = &b->zsbuf;

   return za->texture == zb->texture && za->format == zb->format &&
          za->level == zb->level && za->first_layer == zb->first_layer &&
          za->last_layer == zb->last_layer;
}

static void
powervr_attachment_init(struct powervr_attachment *att,
                        const struct pipe_surface *surf)
{
   struct powervr_resource *res = powervr_resource(surf->texture);
   const struct util_format_description *desc =
      util_format_description(surf->format);
   unsigned plane = 0;

   memset(att, 0, sizeof(*att));
   att->format = surf->format;
   att->level = surf->level;
   att->first_layer = surf->first_layer;
   att->last_layer = surf->last_layer;
   att->pitch = res->level[surf->level].pitch;
   att->width = MAX2(surf->texture->width0 >> surf->level, 1);
   att->height = MAX2(surf->texture->height0 >> surf->level, 1);
   /* The PBE addresses the whole allocated mip level, which can be larger
    * than the logical image (twiddled storage rounds the extent up to a
    * power of two). Clipping still uses the logical extent.
    */
   if (res->layout.twiddled) {
      att->phys_width = res->layout.level[surf->level].width;
      att->phys_height = res->layout.level[surf->level].height;
   } else {
      att->phys_width = att->width;
      att->phys_height = att->height;
   }
   /* dev_addr already includes any intra-page offset the kernel placed in
    * the VMA; the layout offset starts at zero within the BO, so add only
    * the level and layer offsets, never the imported handle offset again.
    */
   att->addr = PVR_DEV_ADDR_OFFSET(res->dev_addr,
                                   res->layout.level[surf->level].offset +
                                      (uint64_t)surf->first_layer *
                                         res->layout.layer_stride);
   att->is_x8 = util_format_has_alpha(surf->format) &&
                util_format_get_component_bits(surf->format,
                                              UTIL_FORMAT_COLORSPACE_RGB,
                                              3) == 0;
   att->bgra = util_format_get_component_bits(surf->format,
                                             UTIL_FORMAT_COLORSPACE_RGB,
                                             0) == 8 &&
               desc->swizzle[0] == PIPE_SWIZZLE_Z;
   att->twiddled = res->layout.twiddled;
   if (att->twiddled) {
      att->layer_size = res->layout.layer_stride;
   } else if (util_format_is_depth_or_stencil(surf->format)) {
      /* The ZLS works on 32x32 tiles: the resource layout pads the extent. */
      att->layer_size = (uint64_t)att->pitch * align(att->height, 32);
   } else {
      att->layer_size = (uint64_t)att->pitch * att->height;
   }
   (void)plane;
}

struct powervr_framebuffer_state *
powervr_framebuffer_state_create(struct powervr_screen *screen,
                                 const struct pipe_framebuffer_state *fb)
{
   struct powervr_framebuffer_state *state;

   state = CALLOC_STRUCT(powervr_framebuffer_state);
   if (!state)
      return NULL;

   state->refcount = 1;
   powervr_framebuffer_copy(&state->base, fb);

   state->nr_atts = MIN2(fb->nr_cbufs, PIPE_MAX_COLOR_BUFS);
   for (unsigned i = 0; i < state->nr_atts; i++)
      powervr_attachment_init(&state->att[i], &fb->cbufs[i]);

   if (fb->zsbuf.texture) {
      powervr_attachment_init(&state->zs, &fb->zsbuf);
      state->has_zs = true;
   }

   if (state->nr_atts || state->has_zs) {
      state->rt = powervr_dataset_create(screen,
                                         fb->width,
                                         fb->height,
                                         MAX2(fb->samples, 1),
                                         1);
      if (!state->rt) {
         powervr_framebuffer_unref(&state->base);
         FREE(state);
         return NULL;
      }
   }

   return state;
}

void powervr_framebuffer_state_ref(struct powervr_framebuffer_state *fb)
{
   fb->refcount++;
}

void powervr_framebuffer_state_unref(struct powervr_framebuffer_state *fb)
{
   if (!fb || --fb->refcount)
      return;

   powervr_dataset_unref(fb->rt);
   powervr_framebuffer_unref(&fb->base);
   FREE(fb);
}

void powervr_framebuffer_state_set(struct pipe_context *pctx,
                                   const struct pipe_framebuffer_state *fb)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct powervr_framebuffer_state *state = NULL;

   /* Re-binding the same render target is the common per-frame case. Keep the
    * dataset (and the batch already recording into it) so no HWRT/free list/BO
    * is recreated and nothing is submitted just to rebind.
    */
   if (ctx->fb && powervr_framebuffer_matches(&ctx->fb->base, fb))
      return;

   /* A batch is bound to one render target for its whole lifetime. */
   powervr_context_flush(ctx, NULL, 0);

   if (fb->nr_cbufs || fb->zsbuf.texture || fb->width || fb->height) {
      state = powervr_framebuffer_state_create(ctx->screen, fb);
      if (!state)
         return;
   }

   powervr_framebuffer_state_unref(ctx->fb);
   ctx->fb = state;
}
