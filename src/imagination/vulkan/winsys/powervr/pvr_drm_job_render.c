/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <xf86drm.h>

#include "drm-uapi/pvr_drm.h"
#include "pvr_device_info.h"
#include "pvr_drm.h"
#include "pvr_drm_bo.h"
#include "pvr_drm_job_common.h"
#include "pvr_drm_job_render.h"
#include "pvr_macros.h"
#include "pvr_winsys.h"
#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_drm_syncobj.h"
#include "vk_log.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "winsys/pvr_drm.h"

struct pvr_drm_winsys_free_list {
   struct pvr_winsys_free_list base;

   struct pvr_drm_fl *drm;

   struct pvr_drm_winsys_free_list *parent;
};

#define to_pvr_drm_winsys_free_list(free_list) \
   container_of(free_list, struct pvr_drm_winsys_free_list, base)

struct pvr_drm_winsys_rt_dataset {
   struct pvr_winsys_rt_dataset base;
   struct pvr_drm_hwrt *drm;
};

#define to_pvr_drm_winsys_rt_dataset(rt_dataset) \
   container_of(rt_dataset, struct pvr_drm_winsys_rt_dataset, base)

struct pvr_drm_winsys_render_ctx {
   struct pvr_winsys_render_ctx base;

   struct pvr_drm_ctx *drm;
};

#define to_pvr_drm_winsys_render_ctx(ctx) \
   container_of(ctx, struct pvr_drm_winsys_render_ctx, base)

VkResult pvr_drm_winsys_free_list_create(
   struct pvr_winsys *const ws,
   struct pvr_winsys_vma *const free_list_vma,
   uint32_t initial_num_pages,
   uint32_t max_num_pages,
   uint32_t grow_num_pages,
   uint32_t grow_threshold,
   struct pvr_winsys_free_list *const parent_free_list,
   struct pvr_winsys_free_list **const free_list_out)
{
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(ws);
   struct pvr_drm_winsys_vma *drm_vma = to_pvr_drm_winsys_vma(free_list_vma);
   struct pvr_drm_fl_desc desc = {
      .backing = drm_vma->drm,
      .initial_pages = initial_num_pages,
      .max_pages = max_num_pages,
      .grow_pages = grow_num_pages,
      .grow_threshold = grow_threshold,
   };
   struct pvr_drm_winsys_free_list *drm_free_list;
   int ret;

   if (parent_free_list) {
      struct pvr_drm_winsys_free_list *drm_parent =
         to_pvr_drm_winsys_free_list(parent_free_list);

      desc.parent = drm_parent->drm;
   }

   drm_free_list = vk_zalloc(ws->alloc,
                             sizeof(*drm_free_list),
                             8,
                             VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!drm_free_list)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   drm_free_list->base.ws = ws;
   drm_free_list->parent = parent_free_list
                              ? to_pvr_drm_winsys_free_list(parent_free_list)
                              : NULL;

   /* Returns VK_ERROR_INITIALIZATION_FAILED to match pvrsrv. */
   ret = pvr_drm_fl_create(drm_ws->drm, &desc, &drm_free_list->drm);
   if (ret) {
      vk_free(ws->alloc, drm_free_list);
      return vk_error(NULL, VK_ERROR_INITIALIZATION_FAILED);
   }

   *free_list_out = &drm_free_list->base;

   return VK_SUCCESS;
}

void pvr_drm_winsys_free_list_destroy(struct pvr_winsys_free_list *free_list)
{
   struct pvr_drm_winsys_free_list *const drm_free_list =
      to_pvr_drm_winsys_free_list(free_list);
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(free_list->ws);

   pvr_drm_fl_destroy(drm_free_list->drm);

   vk_free(drm_ws->base.alloc, free_list);
}

static void pvr_drm_render_ctx_static_state_init(
   enum pvr_device_arch arch,
   struct pvr_winsys_render_ctx_create_info *create_info,
   uint8_t *stream_ptr_start,
   uint32_t *stream_len_ptr)
{
   if (arch != PVR_DEVICE_ARCH_ROGUE) {
      pvr_finishme("Missing support for creating a DRM render context for %s architecture",
                   pvr_device_arch_to_str(arch));
   }
   struct pvr_rogue_winsys_render_ctx_static_state *ws_static_state =
      &create_info->static_state.rogue;

   uint64_t *stream_ptr = (uint64_t *)stream_ptr_start;

   /* Leave space for stream header. */
   stream_ptr++;

   *stream_ptr++ = ws_static_state->vdm_ctx_state_base_addr;
   /* geom_reg_vdm_context_state_resume_addr is unused and zeroed. */
   *stream_ptr++ = 0;
   *stream_ptr++ = ws_static_state->geom_ctx_state_base_addr;

   for (uint32_t i = 0; i < ARRAY_SIZE(ws_static_state->geom_state); i++) {
      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_store_task0;
      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_store_task1;
      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_store_task2;
      /* {store, resume}_task{3, 4} are unused and zeroed. */
      *stream_ptr++ = 0;
      *stream_ptr++ = 0;

      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_resume_task0;
      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_resume_task1;
      *stream_ptr++ = ws_static_state->geom_state[i].vdm_ctx_resume_task2;
      /* {store, resume}_task{3, 4} are unused and zeroed. */
      *stream_ptr++ = 0;
      *stream_ptr++ = 0;
   }

   *stream_len_ptr = ((uint8_t *)stream_ptr - stream_ptr_start);

   *((uint64_t *)stream_ptr_start) = *stream_len_ptr;
}

VkResult pvr_drm_winsys_render_ctx_create(
   struct pvr_winsys *ws,
   struct pvr_winsys_render_ctx_create_info *create_info,
   const struct pvr_device_info *dev_info,
   struct pvr_winsys_render_ctx **const ctx_out)
{
   uint8_t static_ctx_state_fw_stream[192];
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(ws);
   struct pvr_drm_ctx_desc desc = {
      .type = DRM_PVR_CTX_TYPE_RENDER,
      .priority = pvr_drm_from_winsys_priority(create_info->priority),
      .static_state = static_ctx_state_fw_stream,
      .callstack = create_info->vdm_callstack_addr,
   };
   struct pvr_drm_winsys_render_ctx *drm_ctx;
   int ret;

   drm_ctx = vk_alloc(ws->alloc,
                     sizeof(*drm_ctx),
                     8,
                     VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!drm_ctx)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   pvr_drm_render_ctx_static_state_init(dev_info->ident.arch,
                                        create_info,
                                        static_ctx_state_fw_stream,
                                        &desc.static_state_len);

   ret = pvr_drm_ctx_create(drm_ws->drm, &desc, &drm_ctx->drm);
   if (ret) {
      vk_free(ws->alloc, drm_ctx);

      if (ret == -ENOMEM)
         return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

      return vk_error(NULL, VK_ERROR_INITIALIZATION_FAILED);
   }

   drm_ctx->base.ws = ws;

   *ctx_out = &drm_ctx->base;

   return VK_SUCCESS;
}

void pvr_drm_winsys_render_ctx_destroy(struct pvr_winsys_render_ctx *ctx)
{
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(ctx->ws);
   struct pvr_drm_winsys_render_ctx *drm_ctx =
      to_pvr_drm_winsys_render_ctx(ctx);

   pvr_drm_ctx_destroy(drm_ctx->drm);

   vk_free(drm_ws->base.alloc, drm_ctx);
}

VkResult pvr_drm_render_target_dataset_create(
   struct pvr_winsys *const ws,
   const struct pvr_winsys_rt_dataset_create_info *const create_info,
   UNUSED const struct pvr_device_info *dev_info,
   struct pvr_winsys_rt_dataset **const rt_dataset_out)
{
   struct pvr_drm_winsys_free_list *drm_free_list =
      to_pvr_drm_winsys_free_list(create_info->local_free_list);

   struct pvr_drm_hwrt_desc desc = {
      .local = drm_free_list->drm,
      .global = drm_free_list->parent ? drm_free_list->parent->drm : NULL,

      .tpc = create_info->tpc_dev_addr,
      .tpc_size = create_info->tpc_size,
      .tpc_stride = create_info->tpc_stride,
      .vheap_table = create_info->vheap_table_dev_addr,
      .rtc = create_info->rtc_dev_addr,

      .rt_data = {
         [0] = {
            .pm_mlist = create_info->rt_datas[0].pm_mlist_dev_addr,
            .macrotile_array =
               create_info->rt_datas[0].macrotile_array_dev_addr,
            .rgn_header = create_info->rt_datas[0].rgn_header_dev_addr,
         },
         [1] = {
            .pm_mlist = create_info->rt_datas[1].pm_mlist_dev_addr,
            .macrotile_array =
               create_info->rt_datas[1].macrotile_array_dev_addr,
            .rgn_header = create_info->rt_datas[1].rgn_header_dev_addr,
         },
      },

      .width = create_info->width,
      .height = create_info->height,
      .samples = create_info->samples,
      .layers = create_info->layers,

      .isp_merge_lower_x = create_info->isp_merge_lower_x,
      .isp_merge_lower_y = create_info->isp_merge_lower_y,
      .isp_merge_scale_x = create_info->isp_merge_scale_x,
      .isp_merge_scale_y = create_info->isp_merge_scale_y,
      .isp_merge_upper_x = create_info->isp_merge_upper_x,
      .isp_merge_upper_y = create_info->isp_merge_upper_y,

      .rgn_header_size = create_info->rgn_header_size,
   };

   struct pvr_drm_winsys_rt_dataset *drm_rt_dataset;
   int ret;

   STATIC_ASSERT(ARRAY_SIZE(desc.rt_data) == ARRAY_SIZE(create_info->rt_datas));

   drm_rt_dataset = vk_zalloc(ws->alloc,
                              sizeof(*drm_rt_dataset),
                              8,
                              VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!drm_rt_dataset)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* Returns VK_ERROR_INITIALIZATION_FAILED to match pvrsrv. */
   ret = pvr_drm_hwrt_create(to_pvr_drm_winsys(ws)->drm,
                             &desc,
                             &drm_rt_dataset->drm);
   if (ret) {
      vk_free(ws->alloc, drm_rt_dataset);
      return vk_error(NULL, VK_ERROR_INITIALIZATION_FAILED);
   }

   drm_rt_dataset->base.ws = ws;

   *rt_dataset_out = &drm_rt_dataset->base;

   return VK_SUCCESS;
}

void pvr_drm_render_target_dataset_destroy(
   struct pvr_winsys_rt_dataset *const rt_dataset)
{
   struct pvr_drm_winsys_rt_dataset *const drm_rt_dataset =
      to_pvr_drm_winsys_rt_dataset(rt_dataset);
   struct pvr_drm_winsys *const drm_ws = to_pvr_drm_winsys(rt_dataset->ws);

   pvr_drm_hwrt_destroy(drm_rt_dataset->drm);

   vk_free(drm_ws->base.alloc, drm_rt_dataset);
}

static uint32_t pvr_winsys_geom_flags_to_drm(
   const struct pvr_winsys_geometry_state_flags *const ws_flags)
{
   uint32_t flags = 0U;

   if (ws_flags->is_first_geometry)
      flags |= DRM_PVR_SUBMIT_JOB_GEOM_CMD_FIRST;

   if (ws_flags->is_last_geometry)
      flags |= DRM_PVR_SUBMIT_JOB_GEOM_CMD_LAST;

   if (ws_flags->use_single_core)
      flags |= DRM_PVR_SUBMIT_JOB_GEOM_CMD_SINGLE_CORE;

   return flags;
}

static uint32_t pvr_winsys_frag_flags_to_drm(
   const struct pvr_winsys_fragment_state_flags *const ws_flags)
{
   uint32_t flags = 0U;

   if (ws_flags->use_single_core)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_SINGLE_CORE;

   if (ws_flags->has_depth_buffer)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_DEPTHBUFFER;

   if (ws_flags->has_stencil_buffer)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_STENCILBUFFER;

   if (ws_flags->prevent_cdm_overlap)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_PREVENT_CDM_OVERLAP;

   if (ws_flags->get_vis_results)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_GET_VIS_RESULTS;

   if (ws_flags->has_spm_scratch_buffer)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_SCRATCHBUFFER;

   if (ws_flags->disable_pixel_merging)
      flags |= DRM_PVR_SUBMIT_JOB_FRAG_CMD_DISABLE_PIXELMERGE;

   return flags;
}

static struct pvr_drm_point pvr_drm_point_from_sync(struct vk_sync *const sync,
                                                    uint64_t value)
{
   return (struct pvr_drm_point) {
      .handle = vk_sync_as_drm_syncobj(sync)->syncobj,
      .timeline = false,
      .value = value,
   };
}

VkResult pvr_drm_winsys_render_submit(
   const struct pvr_winsys_render_ctx *ctx,
   const struct pvr_winsys_render_submit_info *submit_info,
   UNUSED const struct pvr_device_info *dev_info,
   struct vk_sync *signal_sync_geom,
   struct vk_sync *signal_sync_frag)
{
   const struct pvr_drm_winsys_render_ctx *drm_ctx =
      to_pvr_drm_winsys_render_ctx(ctx);
   const struct pvr_winsys_geometry_state *const geom_state =
      &submit_info->geometry;
   const struct pvr_winsys_fragment_state *const frag_state =
      &submit_info->fragment;
   const struct pvr_winsys_fragment_state *const pr_state =
      &submit_info->fragment_pr;
   struct pvr_drm_point geom_waits[1], geom_signals[1];
   struct pvr_drm_point pr_signals[1];
   struct pvr_drm_point frag_waits[1], frag_signals[1];
   struct pvr_drm_syncs geom_syncs = { 0 }, pr_syncs = { 0 }, frag_syncs = { 0 };
   struct pvr_drm_render_submit submit = {
      .hwrt = to_pvr_drm_winsys_rt_dataset(submit_info->rt_dataset)->drm,
      .data_index = submit_info->rt_data_idx,

      .geom = {
         .bytes = &geom_state->fw_stream[0],
         .size_B = geom_state->fw_stream_len,
         .flags = pvr_winsys_geom_flags_to_drm(&geom_state->flags),
      },
      .pr = {
         .bytes = &pr_state->fw_stream[0],
         .size_B = pr_state->fw_stream_len,
         .flags = pvr_winsys_frag_flags_to_drm(&pr_state->flags),
      },
   };
   int ret;

   /* Geom syncs */

   if (geom_state->wait) {
      struct vk_sync *sync = geom_state->wait;

      assert(!(sync->flags & VK_SYNC_IS_TIMELINE));
      geom_waits[0] = pvr_drm_point_from_sync(sync, 0);
      geom_syncs.waits = geom_waits;
      geom_syncs.wait_count = 1;
   }

   if (signal_sync_geom) {
      assert(!(signal_sync_geom->flags & VK_SYNC_IS_TIMELINE));
      geom_signals[0] = pvr_drm_point_from_sync(signal_sync_geom, 0);
      geom_syncs.signals = geom_signals;
      geom_syncs.signal_count = 1;

      submit.geom_to_pr = pvr_drm_point_from_sync(signal_sync_geom, 0);
   }

   /* Frag job */

   if (submit_info->has_fragment_job) {
      submit.frag = (struct pvr_drm_stream) {
         .bytes = &frag_state->fw_stream[0],
         .size_B = frag_state->fw_stream_len,
         .flags = pvr_winsys_frag_flags_to_drm(&frag_state->flags),
      };

      if (frag_state->wait) {
         struct vk_sync *sync = frag_state->wait;

         assert(!(sync->flags & VK_SYNC_IS_TIMELINE));
         frag_waits[0] = pvr_drm_point_from_sync(sync, 0);
         frag_syncs.waits = frag_waits;
         frag_syncs.wait_count = 1;
      }

      if (signal_sync_frag) {
         assert(!(signal_sync_frag->flags & VK_SYNC_IS_TIMELINE));
         frag_signals[0] = pvr_drm_point_from_sync(signal_sync_frag, 0);
         frag_syncs.signals = frag_signals;
         frag_syncs.signal_count = 1;
      }
   }

   /* A geometry-only submit still queues a paired PR job. Expose its
    * completion, not the geometry fence, as the fragment-context tail.
    */
   if (!submit_info->has_fragment_job && signal_sync_frag) {
      assert(!(signal_sync_frag->flags & VK_SYNC_IS_TIMELINE));
      pr_signals[0] = pvr_drm_point_from_sync(signal_sync_frag, 0);
      pr_syncs.signals = pr_signals;
      pr_syncs.signal_count = 1;
   }

   submit.geom_syncs = geom_syncs;
   submit.pr_syncs = pr_syncs;
   submit.frag_syncs = frag_syncs;

   /* Returns VK_ERROR_OUT_OF_DEVICE_MEMORY to match pvrsrv. */
   ret = pvr_drm_render_submit(drm_ctx->drm, &submit);
   if (ret)
      return vk_error(NULL, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   return VK_SUCCESS;
}
