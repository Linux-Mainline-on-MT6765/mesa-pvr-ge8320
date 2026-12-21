/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "util/macros.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"

#include "powervr_context.h"
#include "powervr_screen.h"

static void
powervr_context_destroy(struct pipe_context *pctx)
{
   if (pctx->stream_uploader)
      u_upload_destroy(pctx->stream_uploader);

   if (pctx->const_uploader)
      u_upload_destroy(pctx->const_uploader);

   FREE(pctx);
}

static void
powervr_context_flush(UNUSED struct pipe_context *pctx,
                      struct pipe_fence_handle **fence,
                      UNUSED unsigned flags)
{
   /* No draw, compute or transfer path exists yet, so there is nothing to
    * submit.
    */
   if (fence)
      *fence = NULL;
}

struct pipe_context *
powervr_context_create(struct pipe_screen *pscreen, void *priv,
                       UNUSED unsigned flags)
{
   struct powervr_context *ctx;

   ctx = CALLOC_STRUCT(powervr_context);
   if (!ctx)
      return NULL;

   ctx->base.screen = pscreen;
   ctx->base.priv = priv;
   ctx->base.destroy = powervr_context_destroy;
   ctx->base.flush = powervr_context_flush;

   ctx->screen = powervr_screen(pscreen);

   ctx->base.stream_uploader = u_upload_create_default(&ctx->base);
   if (!ctx->base.stream_uploader)
      goto err_free;

   ctx->base.const_uploader =
      u_upload_clone(&ctx->base, ctx->base.stream_uploader);
   if (!ctx->base.const_uploader)
      goto err_destroy_stream_uploader;

   return &ctx->base;

err_destroy_stream_uploader:
   u_upload_destroy(ctx->base.stream_uploader);

err_free:
   FREE(ctx);
   return NULL;
}
