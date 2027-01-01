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
#include "util/u_framebuffer.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#include "common/pvr_device_info.h"
#include "common/pvr_rogue_render.h"
#include "hwdef/rogue_hw_defs.h"
#include "winsys/pvr_drm.h"

#include "powervr_context.h"
#include "powervr_format.h"
#include "powervr_screen.h"
#include "powervr_resource.h"

#define PVR_GLOBAL_FREE_LIST_INITIAL_SIZE (2ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_MAX_SIZE (256ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_GROW_SIZE (1ULL * 1024 * 1024)
#define PVR_GLOBAL_FREE_LIST_GROW_THRESHOLD 13

static uint64_t
powervr_fl_list_size(uint32_t max_pages)
{
   return (uint64_t)MAX2(max_pages, 1) * sizeof(uint32_t);
}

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
   uint64_t size = powervr_fl_list_size(max_pages);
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

static uint64_t
powervr_dataset_add_size(uint64_t total, uint64_t size, uint64_t alignment)
{
   if (size > UINT64_MAX - (alignment - 1))
      return UINT64_MAX;

   size = ALIGN_POT(size, alignment);
   return size > UINT64_MAX - total ? UINT64_MAX : total + size;
}

static void powervr_dataset_destroy(struct powervr_screen *screen,
                                    struct powervr_dataset *rt);
static struct powervr_dataset *
powervr_dataset_take(struct powervr_screen *screen, uint32_t width,
                     uint32_t height, uint32_t samples, uint32_t layers);

static struct powervr_dataset *
powervr_dataset_get(struct powervr_context *ctx,
                    uint32_t width,
                    uint32_t height,
                    uint32_t samples,
                    uint32_t layers)
{
   struct powervr_screen *screen = ctx->screen;
   struct powervr_dataset *rt =
      powervr_dataset_take(screen, width, height, samples, layers);
   if (rt)
      return rt;

   const struct pvr_device_info *dev_info = pvr_drm_info(screen->drm);
   const struct pvr_device_runtime_info *runtime = pvr_drm_runtime(screen->drm);
   const uint64_t page_size =
      pvr_drm_heap_page_size(pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL));
   struct pvr_rt_mtile_info mtile;
   struct pvr_rogue_rt_vheap_rtc_info vheap_rtc;
   struct pvr_drm_hwrt_desc hwrt_desc;
   uint64_t rgn_stride, rgn_size, tpc_stride, tpc_size;
   bool waited = false, retried = false;
   uint32_t credit_B = 0;

   /* Round the winsys minimum local free list size to 64 KiB. */
   const uint64_t local_bytes = powervr_dataset_add_size(
      0, MIN2(runtime->min_free_list_size, runtime->max_free_list_size), 64 * 1024);
   if (local_bytes == UINT64_MAX || local_bytes / page_size > UINT32_MAX)
      return NULL;
   const uint32_t local_pages = local_bytes / page_size;
   const uint64_t kernel_B = (uint64_t)local_pages * ROGUE_BIF_PM_PHYSICAL_PAGE_SIZE;

   pvr_rogue_rt_mtile_info_setup(dev_info, &mtile, width, height, samples);
   pvr_rogue_rt_vheap_rtc_info_init(dev_info, layers, &vheap_rtc);
   pvr_rogue_rt_get_tail_ptr_stride_size(dev_info, &mtile, layers,
                                         &tpc_stride, &tpc_size);
   pvr_rogue_rt_get_region_headers_stride_size(dev_info, &mtile, layers,
                                               &rgn_stride, &rgn_size);
   const uint64_t mlist_size =
      pvr_rogue_rt_get_mlist_size((uint64_t)screen->global_fl_max_pages * page_size,
                                  (uint64_t)local_pages * page_size);
   if (rgn_size > (UINT64_MAX - page_size) / 2)
      return NULL;
   const struct {
      uint64_t size, alignment;
   } bos[] = {
      { vheap_rtc.vheap_size + vheap_rtc.rtc_size, vheap_rtc.alignment },
      { tpc_size, 64 },
      { 2 * mlist_size, page_size },
      { 2 * rgn_size + page_size, page_size },
   };
   uint64_t request = powervr_dataset_add_size(0, powervr_fl_list_size(local_pages),
                                                page_size);
   for (unsigned i = 0; i < ARRAY_SIZE(bos); i++)
      request = powervr_dataset_add_size(request, bos[i].size,
                                         MAX2(page_size, bos[i].alignment));

   if (powervr_resident_above(screen, request)) {
      powervr_context_reap_completed(ctx);
      rt = powervr_dataset_take(screen, width, height, samples, layers);
      if (rt)
         return rt;
      credit_B = powervr_resident_proactive(ctx, request,
         powervr_dataset_add_size(request, kernel_B, page_size), &waited);
      if (waited) {
         rt = powervr_dataset_take(screen, width, height, samples, layers);
         if (rt)
            return rt;
      }
   }

retry:
   rt = CALLOC_STRUCT(powervr_dataset);
   if (!rt || !powervr_fl_create(screen, local_pages, local_pages, 0, 0,
                                screen->global_fl, &rt->local_fl,
                                &rt->local_fl_vma))
      goto err;

   rt->gem_size_B = pvr_drm_bo_size(pvr_drm_vma_bo(rt->local_fl_vma));
   struct powervr_local_bo *const dst[] = { &rt->vheap, &rt->tpc, &rt->mlist, &rt->rgn };
   STATIC_ASSERT(ARRAY_SIZE(dst) == ARRAY_SIZE(bos));
   for (unsigned i = 0; i < ARRAY_SIZE(bos); i++) {
      struct powervr_local_bo *bo = dst[i];
      if (!powervr_local_bo_create(screen, DRM_PVR_HEAP_GENERAL, bos[i].size,
                                  bos[i].alignment,
                                  DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                                  false, bo))
         goto err;
      rt->gem_size_B = powervr_dataset_add_size(rt->gem_size_B, pvr_drm_bo_size(bo->bo), 1);
   }
   /* The kernel's fixed PM allocation counts toward the idle byte cap but
    * isn't part of the winsys resident total used for pressure decisions.
    */
   rt->size_B = powervr_dataset_add_size(rt->gem_size_B, kernel_B, page_size);

   hwrt_desc = (struct pvr_drm_hwrt_desc){
      .local = rt->local_fl,
      .global = screen->global_fl,

      .width = width,
      .height = height,
      .samples = samples,
      .layers = layers,

      /* GE8320 has no ISP merge fields (no ERN42307). */

      .tpc_stride = tpc_stride,
      .tpc_size = tpc_size,

      .vheap_table = rt->vheap.addr,
      .rtc = PVR_DEV_ADDR_INVALID,
      .tpc = rt->tpc.addr,

      .rt_data = {
         [0] = {
            .pm_mlist = rt->mlist.addr,
            .macrotile_array = PVR_DEV_ADDR_INVALID,
            .rgn_header = rt->rgn.addr,
         },
         [1] = {
            .pm_mlist = PVR_DEV_ADDR_OFFSET(rt->mlist.addr, mlist_size),
            .macrotile_array = PVR_DEV_ADDR_INVALID,
            .rgn_header = PVR_DEV_ADDR_OFFSET(rt->rgn.addr, rgn_size),
         },
      },

      .rgn_header_size = pvr_rogue_rt_get_isp_region_size(dev_info, &mtile),
   };

   if (pvr_drm_hwrt_create(screen->drm, &hwrt_desc, &rt->hwrt))
      goto err;

   rt->pressure_credit_B = credit_B;
   rt->rgn_stride = rgn_stride;
   rt->width = width;
   rt->height = height;
   rt->samples = samples;
   rt->layers = layers;
   return rt;

err:
   if (rt)
      powervr_dataset_destroy(screen, rt);
   if (retried)
      return NULL;

   retried = true;
   powervr_resident_release_credit(screen, credit_B);
   credit_B = 0;
   powervr_resident_recover(ctx, waited);
   goto retry;
}

static void
powervr_dataset_destroy(struct powervr_screen *screen, struct powervr_dataset *rt)
{
   if (rt->hwrt)
      pvr_drm_hwrt_destroy(rt->hwrt);

   powervr_local_bo_destroy(&rt->rgn);
   powervr_local_bo_destroy(&rt->mlist);
   powervr_local_bo_destroy(&rt->tpc);
   powervr_local_bo_destroy(&rt->vheap);

   if (rt->local_fl)
      pvr_drm_fl_destroy(rt->local_fl);

   if (rt->local_fl_vma) {
      pvr_drm_vma_unmap(rt->local_fl_vma);
      pvr_drm_vma_free(rt->local_fl_vma);
   }

   powervr_resident_release_credit(screen, rt->pressure_credit_B);
   FREE(rt);
}

static void
powervr_dataset_unlink(struct powervr_screen *screen, struct powervr_dataset *rt)
{
   list_del(&rt->link);
   screen->idle_dataset_bytes -= rt->size_B;
   screen->idle_dataset_gem_bytes -= rt->gem_size_B;
   screen->idle_dataset_count--;
}

static struct powervr_dataset *
powervr_dataset_take(struct powervr_screen *screen, uint32_t width,
                     uint32_t height, uint32_t samples, uint32_t layers)
{
   struct powervr_dataset *found = NULL;

   /* HWRTs and their VM are screen-owned. A lease is exclusive until the
    * framebuffer's last reference goes away, including its batches.
    */
   simple_mtx_lock(&screen->idle_lock);
   list_for_each_entry (struct powervr_dataset, rt, &screen->idle_datasets, link) {
      if (rt->width == width && rt->height == height &&
          rt->samples == samples && rt->layers == layers) {
         powervr_dataset_unlink(screen, rt);
         found = rt;
         break;
      }
   }
   simple_mtx_unlock(&screen->idle_lock);
   return found;
}

static uint64_t
powervr_dataset_evict_oldest(struct powervr_screen *screen, struct list_head *victims)
{
   struct powervr_dataset *rt =
      list_last_entry(&screen->idle_datasets, struct powervr_dataset, link);

   powervr_dataset_unlink(screen, rt);
   list_addtail(&rt->link, victims);
   return rt->gem_size_B;
}

uint64_t
powervr_dataset_cache_evict(struct powervr_screen *screen, uint64_t bytes,
                            struct list_head *victims)
{
   while (bytes && !list_is_empty(&screen->idle_datasets)) {
      const uint64_t size = powervr_dataset_evict_oldest(screen, victims);
      bytes -= MIN2(bytes, size);
   }
   return bytes;
}

void
powervr_dataset_cache_destroy(struct powervr_screen *screen, struct list_head *victims)
{
   list_for_each_entry_safe (struct powervr_dataset, rt, victims, link) {
      list_del(&rt->link);
      powervr_dataset_destroy(screen, rt);
   }
}

static void
powervr_dataset_return(struct powervr_screen *screen, struct powervr_dataset *rt)
{
   if (rt->size_B > POWERVR_MAX_IDLE_DATASET_BYTES) {
      powervr_dataset_destroy(screen, rt);
      return;
   }

   struct list_head victims;
   list_inithead(&victims);
   simple_mtx_lock(&screen->idle_lock);
   while (screen->idle_dataset_count == POWERVR_MAX_IDLE_DATASETS ||
          rt->size_B > POWERVR_MAX_IDLE_DATASET_BYTES - screen->idle_dataset_bytes)
      powervr_dataset_evict_oldest(screen, &victims);

   list_add(&rt->link, &screen->idle_datasets);
   screen->idle_dataset_count++;
   screen->idle_dataset_bytes += rt->size_B;
   screen->idle_dataset_gem_bytes += rt->gem_size_B;
   simple_mtx_unlock(&screen->idle_lock);
   powervr_dataset_cache_destroy(screen, &victims);
}

/* True if two framebuffer states describe the same render target binding, so
 * that drawing can continue in the recorded batch.
 */
static bool
powervr_framebuffer_matches(const struct pipe_framebuffer_state *a,
                            const struct pipe_framebuffer_state *b)
{
   if (a->width != b->width || a->height != b->height ||
       a->samples != b->samples || a->layers != b->layers ||
       a->nr_cbufs != b->nr_cbufs || a->viewmask != b->viewmask ||
       a->pls_enabled != b->pls_enabled || a->resolve != b->resolve)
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

static bool
powervr_attachment_init(struct powervr_attachment *att,
                        const struct pipe_surface *surf)
{
   struct powervr_resource *res = powervr_resource(surf->texture);
   if (surf->level > surf->texture->last_level ||
       surf->level >= res->layout.levels)
      return false;

   const unsigned layers = res->layout.volume
      ? u_minify(surf->texture->depth0, surf->level) : res->layout.array_size;
   if (surf->first_layer > surf->last_layer || surf->last_layer >= layers)
      return false;

   const uint64_t pitch = powervr_layout_pitch(&res->layout, surf->level);

   /* The PBE/TPU attachment pitch field is 32 bits. */
   if (pitch > UINT32_MAX)
      return false;

   memset(att, 0, sizeof(*att));
   att->format = surf->format;
   att->level = surf->level;
   att->first_layer = surf->first_layer;
   att->last_layer = surf->last_layer;
   att->pitch = pitch;
   att->width = MAX2(surf->texture->width0 >> surf->level, 1);
   att->height = MAX2(surf->texture->height0 >> surf->level, 1);
   /* The PBE addresses the whole allocated mip level, which can be larger
    * than the logical image (twiddled storage rounds the extent up to a
    * power of two). Clipping still uses the logical extent.
    */
   if (res->layout.twiddled) {
      att->phys_width = res->layout.level[surf->level].width;
      att->phys_height = res->layout.level[surf->level].height;
      if (res->layout.volume)
         att->phys_depth = res->layout.level[surf->level].depth;
   } else {
      att->phys_width = att->width;
      att->phys_height = att->height;
   }
   /* dev_addr already includes any intra-page offset the kernel placed in
    * the VMA. For a 3D mip the PBE selects Z, not an array byte offset.
    */
   uint64_t offset = res->layout.level[surf->level].offset;
   if (!res->layout.volume)
      offset += (uint64_t)surf->first_layer * res->layout.layer_stride;
   att->addr = PVR_DEV_ADDR_OFFSET(res->dev_addr, offset);
   att->is_x8 = util_format_has_alpha(surf->format) &&
                util_format_get_component_bits(surf->format,
                                              UTIL_FORMAT_COLORSPACE_RGB,
                                              3) == 0;
   att->twiddled = res->layout.twiddled;
   /* Byte size of one layer: the layout already accounts for the sample
    * planes and any ZLS/array padding.
    */
   att->layer_size = res->layout.layer_stride;

   return true;
}

/* Build the prefixes in ascending Gallium slot order, excluding holes. */
void
powervr_fb_add_color_slot(struct powervr_framebuffer_state *fb, unsigned i,
                           const struct pvr_device_info *dev_info)
{
   const enum pipe_format format = fb->att[i].format;
   const unsigned dwords = powervr_pbe_accum_dwords(format);
   const unsigned reg_align = powervr_pbe_output_align(dev_info, dwords);
   fb->color_dwords = align(fb->color_dwords, reg_align);
   fb->clear_dwords = align(fb->clear_dwords, reg_align);
   fb->color[i] = (struct powervr_color_slot){
      .format = powervr_fs_output_format(format),
      .reg = fb->color_dwords,
      .clear_reg = fb->clear_dwords,
      .dwords = MAX2(dwords, 1),
   };
   fb->color_dwords += dwords;
   /* Keep the clear generator's minimum of one output dword per slot. */
   fb->clear_dwords += fb->color[i].dwords;
   fb->color_mask |= BITFIELD_BIT(i);
   fb->nr_present++;
}

struct powervr_framebuffer_state *
powervr_framebuffer_state_create(struct powervr_context *ctx,
                                 const struct pipe_framebuffer_state *fb)
{
   struct powervr_framebuffer_state *state;

   state = CALLOC_STRUCT(powervr_framebuffer_state);
   if (!state)
      return NULL;

   state->refcount = 1;
   state->screen = ctx->screen;
   util_copy_framebuffer_state(&state->base, fb);

   state->nr_atts = MIN2(fb->nr_cbufs, PIPE_MAX_COLOR_BUFS);
   for (unsigned i = 0; i < state->nr_atts; i++) {
      if (!fb->cbufs[i].texture)
         continue;

      if (!powervr_attachment_init(&state->att[i], &fb->cbufs[i]))
         goto err_free;

      powervr_fb_add_color_slot(state, i, pvr_drm_info(ctx->screen->drm));
   }

   if (fb->zsbuf.texture) {
      if (!powervr_attachment_init(&state->zs, &fb->zsbuf))
         goto err_free;

      state->has_zs = true;
   }

   /* An attachmentless framebuffer (nr_present == 0 && !has_zs) still needs
    * a HWRT dataset when its default width/height are non-zero: the fragment
    * job, PBE and EOT streams run against it even though no surface exists.
    * Its effective layer count comes from the framebuffer parameters, not
    * from an attachment's array storage.
    */
   if (state->nr_atts || state->has_zs ||
       (fb->width && fb->height)) {
      const unsigned layers =
         state->nr_present || state->has_zs ? 1 : MAX2(fb->layers, 1);

      state->rt = powervr_dataset_get(ctx, fb->width, fb->height,
                                      MAX2(fb->samples, 1), layers);
      if (!state->rt)
         goto err_free;
   }

   return state;

err_free:
   util_unreference_framebuffer_state(&state->base);
   FREE(state);
   return NULL;
}

void powervr_framebuffer_state_ref(struct powervr_framebuffer_state *fb)
{
   fb->refcount++;
}

void powervr_framebuffer_state_unref(struct powervr_framebuffer_state *fb)
{
   if (!fb || --fb->refcount)
      return;

   /* The last batch using the dataset has completed: any render target of the
    * same size can take it over.
    */
   if (fb->rt)
      powervr_dataset_return(fb->screen, fb->rt);
   util_unreference_framebuffer_state(&fb->base);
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

   /* A batch is bound to one render target for its whole lifetime. The flush
    * also reaps completed batches, which returns their datasets.
    */
   powervr_context_flush(ctx, NULL, 0);

   if (fb->nr_cbufs || fb->zsbuf.texture || fb->width || fb->height) {
      state = powervr_framebuffer_state_create(ctx, fb);
      if (!state)
         return;
   }

   powervr_framebuffer_state_unref(ctx->fb);
   ctx->fb = state;
   /* Attachment formats are variant inputs; the batch itself was flushed
    * above, so every shadowed group needs a fresh draw.
    */
   powervr_dirty_mark(ctx, POWERVR_DIRTY_ALL);
}
