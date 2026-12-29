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
#include "pvr_drm_job_common.h"
#include "pvr_drm_job_compute.h"
#include "pvr_macros.h"
#include "pvr_winsys.h"
#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_drm_syncobj.h"
#include "vk_log.h"
#include "winsys/pvr_drm.h"

struct pvr_drm_winsys_compute_ctx {
   struct pvr_winsys_compute_ctx base;

   struct pvr_drm_ctx *drm;
};

#define to_pvr_drm_winsys_compute_ctx(ctx) \
   container_of(ctx, struct pvr_drm_winsys_compute_ctx, base)

static void pvr_drm_compute_ctx_static_state_init(
   enum pvr_device_arch arch,
   const struct pvr_winsys_compute_ctx_create_info *create_info,
   uint8_t *stream_ptr_start,
   uint32_t *stream_len_ptr)
{
   if (arch != PVR_DEVICE_ARCH_ROGUE) {
      pvr_finishme("Missing support for creating a DRM compute context for %s architecture",
                   pvr_device_arch_to_str(arch));
   }
   const struct pvr_rogue_winsys_compute_ctx_static_state *ws_static_state =
      &create_info->static_state.rogue;

   uint64_t *stream_ptr = (uint64_t *)stream_ptr_start;

   /* Leave space for stream header. */
   stream_ptr++;

   *stream_ptr++ = ws_static_state->cdm_ctx_store_pds0;
   *stream_ptr++ = ws_static_state->cdm_ctx_store_pds1;
   *stream_ptr++ = ws_static_state->cdm_ctx_terminate_pds;
   *stream_ptr++ = ws_static_state->cdm_ctx_terminate_pds1;
   *stream_ptr++ = ws_static_state->cdm_ctx_resume_pds0;
   *stream_ptr++ = ws_static_state->cdm_ctx_store_pds0_b;
   *stream_ptr++ = ws_static_state->cdm_ctx_resume_pds0_b;

   *stream_len_ptr = ((uint8_t *)stream_ptr - stream_ptr_start);

   *((uint64_t *)stream_ptr_start) = *stream_len_ptr;
}

VkResult pvr_drm_winsys_compute_ctx_create(
   struct pvr_winsys *ws,
   const struct pvr_winsys_compute_ctx_create_info *create_info,
   const struct pvr_device_info *dev_info,
   struct pvr_winsys_compute_ctx **const ctx_out)
{
   uint8_t static_ctx_state_fw_stream[64];
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(ws);
   struct pvr_drm_ctx_desc desc = {
      .type = DRM_PVR_CTX_TYPE_COMPUTE,
      .priority = pvr_drm_from_winsys_priority(create_info->priority),
      .static_state = static_ctx_state_fw_stream,
      .static_state_len = sizeof(static_ctx_state_fw_stream),
   };
   struct pvr_drm_winsys_compute_ctx *drm_ctx;
   int ret;

   drm_ctx = vk_alloc(ws->alloc,
                     sizeof(*drm_ctx),
                     8,
                     VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!drm_ctx)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   pvr_drm_compute_ctx_static_state_init(dev_info->ident.arch,
                                        create_info,
                                        static_ctx_state_fw_stream,
                                        &desc.static_state_len);

   ret = pvr_drm_ctx_create(drm_ws->drm, &desc, &drm_ctx->drm);
   if (ret) {
      vk_free(ws->alloc, drm_ctx);
      return vk_error(NULL, VK_ERROR_INITIALIZATION_FAILED);
   }

   drm_ctx->base.ws = ws;

   *ctx_out = &drm_ctx->base;

   return VK_SUCCESS;
}

void pvr_drm_winsys_compute_ctx_destroy(struct pvr_winsys_compute_ctx *ctx)
{
   struct pvr_drm_winsys *drm_ws = to_pvr_drm_winsys(ctx->ws);
   struct pvr_drm_winsys_compute_ctx *drm_ctx =
      to_pvr_drm_winsys_compute_ctx(ctx);

   pvr_drm_ctx_destroy(drm_ctx->drm);

   vk_free(drm_ws->base.alloc, drm_ctx);
}

static uint32_t pvr_winsys_compute_flags_to_drm(
   const struct pvr_winsys_compute_submit_flags *const ws_flags)
{
   uint32_t flags = 0U;

   if (ws_flags->prevent_all_overlap)
      flags |= DRM_PVR_SUBMIT_JOB_COMPUTE_CMD_PREVENT_ALL_OVERLAP;

   if (ws_flags->use_single_core)
      flags |= DRM_PVR_SUBMIT_JOB_COMPUTE_CMD_SINGLE_CORE;

   return flags;
}

VkResult pvr_drm_winsys_compute_submit(
   const struct pvr_winsys_compute_ctx *ctx,
   const struct pvr_winsys_compute_submit_info *submit_info,
   UNUSED const struct pvr_device_info *dev_info,
   struct vk_sync *signal_sync)
{
   const struct pvr_drm_winsys_compute_ctx *drm_ctx =
      to_pvr_drm_winsys_compute_ctx(ctx);

   struct pvr_drm_point wait_point[1], signal_point[1];
   struct pvr_drm_syncs syncs = { 0 };
   struct pvr_drm_stream stream = {
      .bytes = &submit_info->fw_stream[0],
      .size_B = submit_info->fw_stream_len,
      .flags = pvr_winsys_compute_flags_to_drm(&submit_info->flags),
   };
   int ret;

   if (submit_info->wait) {
      struct vk_sync *sync = submit_info->wait;

      assert(!(sync->flags & VK_SYNC_IS_TIMELINE));
      wait_point[0] = (struct pvr_drm_point) {
         .handle = vk_sync_as_drm_syncobj(sync)->syncobj,
         .timeline = false,
         .value = 0,
      };
      syncs.waits = wait_point;
      syncs.wait_count = 1;
   }

   if (signal_sync) {
      assert(!(signal_sync->flags & VK_SYNC_IS_TIMELINE));
      signal_point[0] = (struct pvr_drm_point) {
         .handle = vk_sync_as_drm_syncobj(signal_sync)->syncobj,
         .timeline = false,
         .value = 0,
      };
      syncs.signals = signal_point;
      syncs.signal_count = 1;
   }

   /* Returns VK_ERROR_OUT_OF_DEVICE_MEMORY to match pvrsrv. */
   ret = pvr_drm_submit(drm_ctx->drm, &stream, &syncs, 1);
   if (ret)
      return vk_error(NULL, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   return VK_SUCCESS;
}
