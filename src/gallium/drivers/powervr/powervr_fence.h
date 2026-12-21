/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_FENCE_H
#define POWERVR_FENCE_H

#include <stdbool.h>

#include "pipe/p_state.h"

#include "winsys/pvr_drm.h"

struct pipe_fence_handle;
struct pipe_screen;
struct powervr_screen;

struct powervr_fence {
   struct pipe_reference reference;
   struct powervr_screen *screen;

   /* Completion point of the submitted work. The point is owned by the
    * context timeline unless owns_point is set, in which case this fence
    * destroys the sync object when the last reference goes away.
    */
   struct pvr_drm_point point;
   bool owns_point;
};

void powervr_fence_screen_init(struct pipe_screen *pscreen);

struct pipe_fence_handle *
powervr_fence_create(struct powervr_screen *screen, struct pvr_drm_point point,
                     bool owns_point);

#endif /* POWERVR_FENCE_H */
