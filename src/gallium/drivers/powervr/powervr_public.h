/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_PUBLIC_H
#define POWERVR_PUBLIC_H

struct pipe_screen;
struct pipe_screen_config;
struct renderonly;

struct pipe_screen *powervr_screen_create(int fd,
                                          const struct pipe_screen_config *config,
                                          struct renderonly *ro);

#endif /* POWERVR_PUBLIC_H */
