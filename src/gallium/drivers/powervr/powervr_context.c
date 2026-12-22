/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_context.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "util/hash_table.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/ralloc.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"

#include "powervr_batch.h"
#include "powervr_blit.h"
#include "powervr_draw.h"
#include "powervr_fence.h"
#include "powervr_sampler.h"
#include "powervr_screen.h"
#include "powervr_shader.h"
#include "powervr_state.h"
#include "powervr_transfer.h"

static void
powervr_context_destroy(struct pipe_context *pctx)
{
   struct powervr_context *ctx = powervr_context(pctx);

   powervr_context_wait_idle(ctx);

   powervr_batch_destroy(ctx->recording);

   powervr_blit_destroy(pctx);

   powervr_framebuffer_state_unref(ctx->fb);

   if (ctx->last_submit) {
      pctx->screen->fence_reference(pctx->screen, &ctx->last_submit, NULL);
   }

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->stage); i++) {
      for (unsigned j = 0; j < ARRAY_SIZE(ctx->stage[i].const_bufs); j++) {
         pipe_resource_reference(&ctx->stage[i].const_bufs[j].buffer, NULL);
      }
   }

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->vbufs); i++)
      pipe_resource_reference(&ctx->vbufs[i].buffer.resource, NULL);

   for (unsigned s = 0; s < ARRAY_SIZE(ctx->sampler_views); s++) {
      for (unsigned i = 0; i < ARRAY_SIZE(ctx->sampler_views[s]); i++)
         pipe_sampler_view_reference(&ctx->sampler_views[s][i], NULL);
   }

   if (ctx->dummy_view)
      pctx->sampler_view_release(pctx, ctx->dummy_view);
   if (ctx->dummy_sampler_state)
      pctx->delete_sampler_state(pctx, ctx->dummy_sampler_state);

   if (ctx->variants)
      _mesa_hash_table_destroy(ctx->variants, NULL);

   powervr_job_ctx_fini(&ctx->job);

   if (pctx->stream_uploader)
      u_upload_destroy(pctx->stream_uploader);

   if (pctx->const_uploader)
      u_upload_destroy(pctx->const_uploader);

   FREE(ctx);
}

bool powervr_context_flush(struct powervr_context *ctx,
                           struct pipe_fence_handle **fence,
                           unsigned flags)
{
   struct powervr_batch *batch = ctx->recording;
   struct pipe_fence_handle *done = NULL;
   bool ok = true;

   ctx->recording = NULL;

   if (batch) {
      ok = powervr_batch_submit(batch, &done);
      /* A batch with no hardware work is never queued: submit succeeds with
       * no fence. It must still be destroyed here or its uploads, render
       * target and framebuffer references leak.
       */
      if (!ok || !done)
         powervr_batch_destroy(batch);
   }

   if (done) {
      struct pipe_screen *pscreen = ctx->base.screen;

      pscreen->fence_reference(pscreen, &ctx->last_submit, done);
      pscreen->fence_reference(pscreen, &done, NULL);

      /* Retire completed batches, keeping the newest one so its fence stays
       * available for external publication.
       */
      list_for_each_entry_safe (struct powervr_batch, batch, &ctx->submitted,
                                link) {
         if (batch == list_last_entry(&ctx->submitted,
                                      struct powervr_batch,
                                      link))
            break;

         if (!powervr_fence_wait(ctx->screen, batch->fence, 0))
            break;

         list_del(&batch->link);
         powervr_batch_destroy(batch);
      }
   }

   if (fence) {
      struct pipe_screen *pscreen = ctx->base.screen;

      pscreen->fence_reference(pscreen, fence, ctx->last_submit);
   }

   return ok;
}

static void
powervr_set_active_query_state(struct pipe_context *pctx, bool enable)
{
}

static void
powervr_render_condition(struct pipe_context *pctx,
                         struct pipe_query *query,
                         bool condition,
                         enum pipe_render_cond_flag mode)
{
}

static void
powervr_set_stream_output_targets(struct pipe_context *pctx,
                                  unsigned num_targets,
                                  struct pipe_stream_output_target **targets,
                                  const unsigned *offsets,
                                  enum mesa_prim mode)
{
}

static void
powervr_context_flush_cb(struct pipe_context *pctx,
                         struct pipe_fence_handle **fence,
                         unsigned flags)
{
   powervr_context_flush(powervr_context(pctx), fence, flags);
}

void powervr_context_wait_on_bo(struct powervr_context *ctx,
                                struct pvr_drm_bo *bo)
{
   struct powervr_batch *last = NULL;

   /* A BO can be referenced by several in-flight batches. Waiting on the
    * first match would leave later users running while the CPU touches the
    * same memory, so locate the last matching submission.
    */
   list_for_each_entry (struct powervr_batch, batch, &ctx->submitted, link) {
      util_dynarray_foreach (&batch->bos, struct powervr_batch_bo_ref, ref) {
         if (ref->bo == bo) {
            last = batch;
            break;
         }
      }
   }

   if (!last)
      return;

   list_for_each_entry_safe (struct powervr_batch, batch, &ctx->submitted,
                             link) {
      bool reached_last = batch == last;

      powervr_fence_wait(ctx->screen,
                         batch->fence,
                         OS_TIMEOUT_INFINITE);
      list_del(&batch->link);
      powervr_batch_destroy(batch);

      if (reached_last)
         break;
   }
}

void powervr_context_wait_idle(struct powervr_context *ctx)
{
   list_for_each_entry_safe (struct powervr_batch, batch, &ctx->submitted, link) {
      powervr_fence_wait(ctx->screen,
                         batch->fence,
                         OS_TIMEOUT_INFINITE);
      list_del(&batch->link);
      powervr_batch_destroy(batch);
   }
}

static void
powervr_context_init_dummy_texture(struct powervr_context *ctx)
{
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .width0 = 1,
      .height0 = 1,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW,
   };
   struct pipe_sampler_view view_templ = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .swizzle_r = PIPE_SWIZZLE_0,
      .swizzle_g = PIPE_SWIZZLE_0,
      .swizzle_b = PIPE_SWIZZLE_0,
      .swizzle_a = PIPE_SWIZZLE_1,
      .u.tex = { .first_level = 0, .last_level = 0 },
   };
   struct pipe_sampler_state sampler_templ = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_img_filter = PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
      .max_lod = 1000.0f,
   };
   struct pipe_resource *tex = ctx->base.screen->resource_create(ctx->base.screen,
                                                                &templ);

   if (!tex)
      return;

   ctx->dummy_view = ctx->base.create_sampler_view(&ctx->base, tex,
                                                   &view_templ);
   pipe_resource_reference(&tex, NULL);

   ctx->dummy_sampler_state =
      ctx->base.create_sampler_state(&ctx->base, &sampler_templ);
}

struct pipe_context *
powervr_context_create(struct pipe_screen *pscreen, void *priv, unsigned flags)
{
   struct powervr_screen *screen = powervr_screen(pscreen);
   struct powervr_context *ctx;

   ctx = CALLOC_STRUCT(powervr_context);
   if (!ctx)
      return NULL;

   ctx->base.screen = pscreen;
   ctx->base.priv = priv;
   ctx->base.destroy = powervr_context_destroy;
   ctx->base.flush = powervr_context_flush_cb;

   ctx->screen = screen;
   list_inithead(&ctx->submitted);

   ctx->sample_mask = ~0u;
   ctx->viewport = (struct pipe_viewport_state){
      .scale = { 1.0f, 1.0f, 1.0f },
      .translate = { 0.0f, 0.0f, 0.0f },
   };

   if (!powervr_job_ctx_init(screen, &ctx->job))
      goto err_free;

   ctx->base.stream_uploader = u_upload_create_default(&ctx->base);
   if (!ctx->base.stream_uploader)
      goto err_job;

   ctx->base.const_uploader =
      u_upload_clone(&ctx->base, ctx->base.stream_uploader);
   if (!ctx->base.const_uploader)
      goto err_destroy_stream_uploader;

   ctx->variants = _mesa_hash_table_create(NULL,
                                         _mesa_hash_pointer,
                                         _mesa_key_pointer_equal);
   if (!ctx->variants)
      goto err_destroy_const_uploader;

   ctx->base.set_framebuffer_state = powervr_framebuffer_state_set;
   ctx->base.set_active_query_state = powervr_set_active_query_state;
   ctx->base.render_condition = powervr_render_condition;
   ctx->base.set_stream_output_targets = powervr_set_stream_output_targets;

   powervr_state_init(&ctx->base);
   powervr_sampler_init(&ctx->base);
   powervr_shader_context_init(&ctx->base);
   powervr_draw_init(&ctx->base);
   powervr_transfer_init(&ctx->base);
   powervr_blit_init(&ctx->base);

   powervr_context_init_dummy_texture(ctx);

   return &ctx->base;

err_destroy_const_uploader:
   u_upload_destroy(ctx->base.const_uploader);

err_destroy_stream_uploader:
   u_upload_destroy(ctx->base.stream_uploader);

err_job:
   powervr_job_ctx_fini(&ctx->job);

err_free:
   FREE(ctx);
   return NULL;
}
