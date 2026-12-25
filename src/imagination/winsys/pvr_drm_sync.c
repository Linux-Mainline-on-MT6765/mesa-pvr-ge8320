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
#include <stdint.h>
#include <xf86drm.h>

#include "pvr_drm.h"
#include "pvr_drm_private.h"

int pvr_drm_sync_join(struct pvr_drm *const drm,
                      const struct pvr_drm_point *const waits,
                      unsigned wait_count,
                      struct pvr_drm_point signal)
{
   uint32_t tmp_syncobj;
   int ret;

   if (wait_count == 1) {
      ret = drmSyncobjTransfer(drm->render_fd,
                               signal.handle,
                               signal.value,
                               waits[0].handle,
                               waits[0].value,
                               0);
      return ret ? -errno : 0;
   }

   ret = drmSyncobjCreate(drm->render_fd,
                          wait_count == 0 ? DRM_SYNCOBJ_CREATE_SIGNALED : 0,
                          &tmp_syncobj);
   if (ret)
      return -errno;

   for (uint32_t i = 0; i < wait_count; i++) {
      if (!waits[i].handle)
         continue;

      ret = drmSyncobjTransfer(drm->render_fd,
                               tmp_syncobj,
                               i + 1,
                               waits[i].handle,
                               waits[i].value,
                               0);
      if (ret) {
         ret = -errno;
         goto out_destroy_tmp_syncobj;
      }
   }

   ret = drmSyncobjTransfer(drm->render_fd,
                            signal.handle,
                            signal.value,
                            tmp_syncobj,
                            wait_count,
                            0);
   if (ret)
      ret = -errno;
   else
      ret = 0;

out_destroy_tmp_syncobj:
   drmSyncobjDestroy(drm->render_fd, tmp_syncobj);
   return ret;
}
