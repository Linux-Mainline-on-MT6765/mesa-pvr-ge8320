/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_DRM_PUBLIC_H
#define POWERVR_DRM_PUBLIC_H

struct pipe_screen;
struct pipe_screen_config;
struct renderonly;

struct pipe_screen *
powervr_drm_screen_create(int fd, const struct pipe_screen_config *config);

struct pipe_screen *
powervr_drm_screen_create_renderonly(int fd, struct renderonly *ro,
                                     const struct pipe_screen_config *config);

#endif /* POWERVR_DRM_PUBLIC_H */
