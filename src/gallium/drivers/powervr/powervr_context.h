/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_CONTEXT_H
#define POWERVR_CONTEXT_H

#include "pipe/p_context.h"

struct powervr_screen;

struct powervr_context {
   struct pipe_context base;

   struct powervr_screen *screen;
};

static inline struct powervr_context *
powervr_context(struct pipe_context *pctx)
{
   return (struct powervr_context *)pctx;
}

struct pipe_context *
powervr_context_create(struct pipe_screen *pscreen, void *priv, unsigned flags);

#endif /* POWERVR_CONTEXT_H */
