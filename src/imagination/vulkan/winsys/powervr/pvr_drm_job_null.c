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

#include <alloca.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <xf86drm.h>

#include "drm-uapi/pvr_drm.h"
#include "pvr_drm.h"
#include "pvr_drm_job_null.h"
#include "pvr_winsys.h"
#include "util/libsync.h"
#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_drm_syncobj.h"
#include "vk_log.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "winsys/pvr_drm.h"

VkResult pvr_drm_winsys_null_job_submit(struct pvr_winsys *ws,
                                        struct vk_sync_wait *waits,
                                        uint32_t wait_count,
                                        struct vk_sync_signal *signal_sync)
{
   struct pvr_drm_winsys *const drm_ws = to_pvr_drm_winsys(ws);
   struct pvr_drm_point *wait_points =
      alloca(sizeof(*wait_points) * MAX2(wait_count, 1));
   struct pvr_drm_point signal_point;
   int ret;

   for (uint32_t i = 0; i < wait_count; i++) {
      struct vk_sync *src_sync = waits[i].sync;

      wait_points[i] = (struct pvr_drm_point) {
         .handle = src_sync ? vk_sync_as_drm_syncobj(src_sync)->syncobj : 0,
         .timeline = src_sync && (src_sync->flags & VK_SYNC_IS_TIMELINE),
         .value = waits[i].wait_value,
      };
   }

   signal_point = (struct pvr_drm_point) {
      .handle = vk_sync_as_drm_syncobj(signal_sync->sync)->syncobj,
      .timeline = signal_sync->sync->flags & VK_SYNC_IS_TIMELINE,
      .value = signal_sync->signal_value,
   };

   ret = pvr_drm_sync_join(drm_ws->drm,
                           wait_points,
                           wait_count,
                           signal_point);
   if (ret) {
      return vk_errorf(NULL,
                       VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "Failed to submit transfer syncobj. Errno: %d - %s.",
                       -ret,
                       strerror(-ret));
   }

   return VK_SUCCESS;
}
