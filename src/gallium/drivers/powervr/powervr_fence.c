/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>

#include <xf86drm.h>

#include "pipe/p_screen.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"

#include "winsys/pvr_drm.h"

#include "powervr_fence.h"
#include "powervr_screen.h"

static void
powervr_fence_destroy(struct powervr_fence *fence)
{
   if (fence->owns_point && fence->point.handle) {
      drmSyncobjDestroy(pvr_drm_fd(fence->screen->drm),
                        fence->point.handle);
   }

   FREE(fence);
}

struct pipe_fence_handle *
powervr_fence_create(struct powervr_screen *screen, struct pvr_drm_point point,
                     bool owns_point)
{
   struct powervr_fence *fence;

   fence = CALLOC_STRUCT(powervr_fence);
   if (!fence)
      return NULL;

   pipe_reference_init(&fence->reference, 1);
   fence->screen = screen;
   fence->point = point;
   fence->owns_point = owns_point;

   return (struct pipe_fence_handle *)fence;
}

static void
powervr_fence_reference(struct pipe_screen *pscreen,
                        struct pipe_fence_handle **ptr,
                        struct pipe_fence_handle *fence)
{
   struct powervr_fence *old = (struct powervr_fence *)*ptr;
   struct powervr_fence *new = (struct powervr_fence *)fence;

   if (pipe_reference(old ? &old->reference : NULL,
                      new ? &new->reference : NULL))
      powervr_fence_destroy(old);

   *ptr = fence;
}

static bool
powervr_fence_finish(UNUSED struct pipe_screen *pscreen,
                     UNUSED struct pipe_context *pctx,
                     struct pipe_fence_handle *fence, uint64_t timeout)
{
   struct powervr_fence *f = (struct powervr_fence *)fence;
   int64_t timeout_nsec;
   int fd;

   if (!f || !f->point.handle)
      return true;

   timeout_nsec = timeout == OS_TIMEOUT_INFINITE ? -1 : (int64_t)timeout;
   fd = pvr_drm_fd(f->screen->drm);

   if (f->point.timeline) {
      uint32_t handle = f->point.handle;
      uint64_t value = f->point.value;

      return !drmSyncobjTimelineWait(fd, &handle, &value, 1, timeout_nsec, 0,
                                     NULL);
   }

   return !drmSyncobjWait(fd, &f->point.handle, 1, timeout_nsec, 0, NULL);
}

void
powervr_fence_screen_init(struct pipe_screen *pscreen)
{
   pscreen->fence_reference = powervr_fence_reference;
   pscreen->fence_finish = powervr_fence_finish;
}
