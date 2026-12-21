/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "util/os_file.h"
#include "util/u_screen.h"
#include "renderonly/renderonly.h"

#include "powervr/powervr_public.h"

#include "powervr_drm_public.h"

static struct pipe_screen *
powervr_drm_lookup_or_create(int fd, const struct pipe_screen_config *config,
                            struct renderonly *ro)
{
   int dup_fd;

   dup_fd = os_dupfd_cloexec(fd);
   if (dup_fd < 0)
      return NULL;

   return u_pipe_screen_lookup_or_create(dup_fd, config, ro,
                                         powervr_screen_create);
}

struct pipe_screen *
powervr_drm_screen_create(int fd, const struct pipe_screen_config *config)
{
   return powervr_drm_lookup_or_create(fd, config, NULL);
}

struct pipe_screen *
powervr_drm_screen_create_renderonly(int fd, struct renderonly *ro,
                                     const struct pipe_screen_config *config)
{
   return powervr_drm_lookup_or_create(fd, config, ro);
}
