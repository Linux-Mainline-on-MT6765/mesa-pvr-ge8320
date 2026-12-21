/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_FENCE_H
#define POWERVR_FENCE_H

#include <stdbool.h>
#include <stdint.h>

#include "pipe/p_state.h"

#include "winsys/pvr_drm.h"

struct pipe_fence_handle;
struct pipe_screen;
struct powervr_screen;

struct powervr_fence {
   struct pipe_reference reference;
   struct powervr_screen *screen;

   /* Completion point of the submitted work. The sync object is owned by the
    * fence and destroyed with it.
    */
   struct pvr_drm_point point;
};

void powervr_fence_screen_init(struct pipe_screen *pscreen);

struct pipe_fence_handle *
powervr_fence_create(struct powervr_screen *screen, struct pvr_drm_point point);

bool powervr_fence_wait(struct powervr_screen *screen,
                        struct pipe_fence_handle *fence,
                        uint64_t timeout_ns);

#endif /* POWERVR_FENCE_H */
