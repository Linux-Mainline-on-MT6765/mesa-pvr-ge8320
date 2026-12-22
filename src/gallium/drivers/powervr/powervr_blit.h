/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_BLIT_H
#define POWERVR_BLIT_H

#include <stdbool.h>

#include "pipe/p_state.h"

struct pipe_context;

/* Internal GPU blit/mipmap machinery. It renders a textured quad through the
 * ordinary draw path with private passthrough shaders, so it exercises the
 * same sampler, descriptor and PBE code as application draws instead of
 * mapping textures to the CPU.
 */

/* Color-only blit. Returns false when the request is outside what the GPU
 * path implements; the caller then falls back to a transfer copy.
 */
bool powervr_blit_gpu(struct pipe_context *pctx,
                      const struct pipe_blit_info *info);

/* Downsample the mip chain with the GPU: level n+1 is a linear-filtered draw
 * of level n. Returns false when the texture/format is unsupported here.
 */
bool powervr_generate_mipmap_gpu(struct pipe_context *pctx,
                                struct pipe_resource *pres,
                                enum pipe_format format,
                                unsigned base_level,
                                unsigned last_level,
                                unsigned first_layer,
                                unsigned last_layer);

void powervr_blit_init(struct pipe_context *pctx);
void powervr_blit_destroy(struct pipe_context *pctx);

#endif /* POWERVR_BLIT_H */
