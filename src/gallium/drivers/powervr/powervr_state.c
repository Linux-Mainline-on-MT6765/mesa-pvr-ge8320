/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_state.h"

#include <stdint.h>
#include <string.h>

#include "util/macros.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"

#include "powervr_context.h"

static void *
powervr_create_blend_state(struct pipe_context *pctx,
                           const struct pipe_blend_state *state)
{
   struct powervr_blend_state *blend = CALLOC_STRUCT(powervr_blend_state);

   if (!blend)
      return NULL;

   blend->base = *state;
   blend->color_mask = state->rt[0].colormask;
   blend->needs_dst =
      state->rt[0].blend_enable &&
      (state->rt[0].rgb_dst_factor != PIPE_BLENDFACTOR_ZERO ||
       state->rt[0].alpha_dst_factor != PIPE_BLENDFACTOR_ZERO);

   return blend;
}

static void
powervr_bind_blend_state(struct pipe_context *pctx, void *state)
{
   powervr_context(pctx)->blend = state;
}

static void
powervr_delete_blend_state(struct pipe_context *pctx, void *state)
{
   FREE(state);
}

static void *
powervr_create_dsa_state(struct pipe_context *pctx,
                         const struct pipe_depth_stencil_alpha_state *state)
{
   struct powervr_dsa_state *dsa = CALLOC_STRUCT(powervr_dsa_state);

   if (!dsa)
      return NULL;

   dsa->base = *state;

   return dsa;
}

static void
powervr_bind_dsa_state(struct pipe_context *pctx, void *state)
{
   powervr_context(pctx)->dsa = state;
}

static void
powervr_delete_dsa_state(struct pipe_context *pctx, void *state)
{
   FREE(state);
}

static void *
powervr_create_rasterizer_state(struct pipe_context *pctx,
                                const struct pipe_rasterizer_state *state)
{
   struct powervr_rasterizer_state *rast =
      CALLOC_STRUCT(powervr_rasterizer_state);

   if (!rast)
      return NULL;

   rast->base = *state;

   return rast;
}

static void
powervr_bind_rasterizer_state(struct pipe_context *pctx, void *state)
{
   struct powervr_context *ctx = powervr_context(pctx);

   ctx->rasterizer = state;
   /* Scissor enable is rasterizer state, not the presence of a box: the
    * state tracker may keep sending the same stale box after a disable.
    */
   ctx->scissor_enabled = ctx->rasterizer && ctx->rasterizer->base.scissor;
}

static void
powervr_delete_rasterizer_state(struct pipe_context *pctx, void *state)
{
   FREE(state);
}

static void *
powervr_create_vertex_elements_state(struct pipe_context *pctx,
                                     unsigned count,
                                     const struct pipe_vertex_element *elems)
{
   struct powervr_vertex_elements_state *velems;

   if (count > PIPE_MAX_ATTRIBS)
      return NULL;

   velems = CALLOC_STRUCT(powervr_vertex_elements_state);
   if (!velems)
      return NULL;

   velems->count = count;
   memcpy(velems->elements, elems, count * sizeof(*elems));

   return velems;
}

static void
powervr_bind_vertex_elements_state(struct pipe_context *pctx, void *state)
{
   powervr_context(pctx)->velems = state;
}

static void
powervr_delete_vertex_elements_state(struct pipe_context *pctx, void *state)
{
   FREE(state);
}

static void
powervr_set_vertex_buffers(struct pipe_context *pctx,
                           unsigned num_buffers,
                           const struct pipe_vertex_buffer *buffers)
{
   struct powervr_context *ctx = powervr_context(pctx);

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->vbufs); i++)
      pipe_resource_reference(&ctx->vbufs[i].buffer.resource, NULL);

   for (unsigned i = 0; i < num_buffers; i++) {
      /* Reference before assigning: assigning first would make dst == src
       * and pipe_resource_reference() would not take a reference.
       */
      pipe_resource_reference(&ctx->vbufs[i].buffer.resource,
                              buffers[i].buffer.resource);
      ctx->vbufs[i] = buffers[i];
   }

   ctx->num_vbufs = num_buffers;
}

static void
powervr_set_constant_buffer(struct pipe_context *pctx,
                             mesa_shader_stage shader,
                             uint index,
                             const struct pipe_constant_buffer *buf)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct pipe_constant_buffer *dst = &ctx->stage[shader].const_bufs[index];

   if (index >= PIPE_MAX_CONSTANT_BUFFERS)
      return;

   pipe_resource_reference(&dst->buffer, buf ? buf->buffer : NULL);
   if (buf) {
      dst->buffer_offset = buf->buffer_offset;
      dst->buffer_size = buf->buffer_size;
      dst->user_buffer = buf->user_buffer;
   } else {
      dst->buffer_offset = 0;
      dst->buffer_size = 0;
      dst->user_buffer = NULL;
   }
}

static void
powervr_set_viewport_states(struct pipe_context *pctx,
                            unsigned start_slot,
                            unsigned num_viewports,
                            const struct pipe_viewport_state *vps)
{
   struct powervr_context *ctx = powervr_context(pctx);

   if (start_slot == 0 && num_viewports)
      ctx->viewport = vps[0];
}

static void
powervr_set_scissor_states(struct pipe_context *pctx,
                           unsigned start_slot,
                           unsigned num_scissors,
                           const struct pipe_scissor_state *scissors)
{
   struct powervr_context *ctx = powervr_context(pctx);

   /* Keep only the box: enabling is owned by the rasterizer state and the
    * cached box must survive a disable so a re-enable reuses it.
    */
   if (start_slot == 0 && num_scissors)
      ctx->scissor = scissors[0];
}

static void
powervr_set_blend_color(struct pipe_context *pctx,
                        const struct pipe_blend_color *color)
{
   powervr_context(pctx)->blend_color = *color;
}

static void
powervr_set_polygon_stipple(struct pipe_context *pctx,
                           const struct pipe_poly_stipple *stipple)
{
   /* Polygon stipple is not exposed by GLES; nothing to program. */
}

static void
powervr_set_stencil_ref(struct pipe_context *pctx,
                        const struct pipe_stencil_ref ref)
{
   powervr_context(pctx)->stencil_ref = ref;
}

static void
powervr_set_sample_mask(struct pipe_context *pctx, unsigned mask)
{
   powervr_context(pctx)->sample_mask = mask;
}

static void
powervr_set_sample_coverage(struct pipe_context *pctx, float value, bool invert)
{
   struct powervr_context *ctx = powervr_context(pctx);

   ctx->sample_coverage = CLAMP(value, 0.0f, 1.0f);
   ctx->sample_coverage_invert = invert;
}

static void
powervr_set_shader_buffers(struct pipe_context *pctx,
                           mesa_shader_stage shader,
                           unsigned start_slot,
                           unsigned num_buffers,
                           const struct pipe_shader_buffer *buffers,
                           unsigned writable_bitmask)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct powervr_stage_state *stage = &ctx->stage[shader];

   if (start_slot >= PIPE_MAX_SHADER_BUFFERS)
      return;

   num_buffers = MIN2(num_buffers, PIPE_MAX_SHADER_BUFFERS - start_slot);

   for (unsigned i = 0; i < num_buffers; i++) {
      struct pipe_shader_buffer *dst = &stage->shader_buffers[start_slot + i];
      const struct pipe_shader_buffer *src = buffers ? &buffers[i] : NULL;

      pipe_resource_reference(&dst->buffer, src ? src->buffer : NULL);
      if (src) {
         dst->buffer_offset = src->buffer_offset;
         dst->buffer_size = src->buffer_size;
      } else {
         dst->buffer_offset = 0;
         dst->buffer_size = 0;
      }

      if (src && (writable_bitmask & BITFIELD_BIT(i)))
         stage->shader_buffer_writable_mask |= BITFIELD_BIT(start_slot + i);
      else
         stage->shader_buffer_writable_mask &= ~BITFIELD_BIT(start_slot + i);
   }

   stage->num_shader_buffers =
      MAX2(stage->num_shader_buffers, start_slot + num_buffers);
}

static void
powervr_set_shader_images(struct pipe_context *pctx,
                          mesa_shader_stage shader,
                          unsigned start_slot,
                          unsigned num_images,
                          unsigned unbind_num_trailing_slots,
                          const struct pipe_image_view *images)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct powervr_stage_state *stage = &ctx->stage[shader];

   if (start_slot >= PIPE_MAX_SHADER_IMAGES)
      return;

   num_images = MIN2(num_images, PIPE_MAX_SHADER_IMAGES - start_slot);

   for (unsigned i = 0; i < num_images; i++) {
      struct pipe_image_view *dst = &stage->images[start_slot + i];
      const struct pipe_image_view *src = images ? &images[i] : NULL;
      struct pipe_resource *old = dst->resource;

      if (src)
         *dst = *src;
      else
         memset(dst, 0, sizeof(*dst));

      /* Restore the owned reference before taking the new one: assigning the
       * caller's pointer first would leak the previous reference.
       */
      dst->resource = old;
      pipe_resource_reference(&dst->resource, src ? src->resource : NULL);
   }

   if (unbind_num_trailing_slots) {
      unsigned end = MIN2(start_slot + num_images + unbind_num_trailing_slots,
                          PIPE_MAX_SHADER_IMAGES);

      for (unsigned i = start_slot + num_images; i < end; i++)
         pipe_resource_reference(&stage->images[i].resource, NULL);
   }

   stage->num_images =
      MAX2(stage->num_images, start_slot + num_images);
}

static void
powervr_memory_barrier(struct pipe_context *pctx, unsigned flags)
{
   struct powervr_context *ctx = powervr_context(pctx);

   /* Shader writes must be visible to later GPU work. Submissions of this
    * context are ordered on one timeline, so ending the recording batch and
    * waiting for it orders every producer before the next consumer. A
    * full wait also covers a following CPU map of the same buffer.
    */
   if (ctx->recording) {
      struct pipe_fence_handle *fence = NULL;

      if (powervr_context_flush(ctx, &fence, 0) && fence) {
         ctx->base.screen->fence_finish(ctx->base.screen,
                                       NULL,
                                       fence,
                                       OS_TIMEOUT_INFINITE);
         ctx->base.screen->fence_reference(ctx->base.screen, &fence, NULL);
      }
   }
}

void powervr_state_init(struct pipe_context *pctx)
{
   pctx->create_blend_state = powervr_create_blend_state;
   pctx->bind_blend_state = powervr_bind_blend_state;
   pctx->delete_blend_state = powervr_delete_blend_state;

   pctx->create_depth_stencil_alpha_state = powervr_create_dsa_state;
   pctx->bind_depth_stencil_alpha_state = powervr_bind_dsa_state;
   pctx->delete_depth_stencil_alpha_state = powervr_delete_dsa_state;

   pctx->create_rasterizer_state = powervr_create_rasterizer_state;
   pctx->bind_rasterizer_state = powervr_bind_rasterizer_state;
   pctx->delete_rasterizer_state = powervr_delete_rasterizer_state;

   pctx->create_vertex_elements_state = powervr_create_vertex_elements_state;
   pctx->bind_vertex_elements_state = powervr_bind_vertex_elements_state;
   pctx->delete_vertex_elements_state = powervr_delete_vertex_elements_state;

   pctx->resource_release = u_default_resource_release;
   pctx->sampler_view_release = u_default_sampler_view_release;

   pctx->set_vertex_buffers = powervr_set_vertex_buffers;
   pctx->set_constant_buffer = powervr_set_constant_buffer;
   pctx->set_viewport_states = powervr_set_viewport_states;
   pctx->set_scissor_states = powervr_set_scissor_states;
   pctx->set_blend_color = powervr_set_blend_color;
   pctx->set_polygon_stipple = powervr_set_polygon_stipple;
   pctx->set_stencil_ref = powervr_set_stencil_ref;
   pctx->set_sample_mask = powervr_set_sample_mask;
   pctx->set_sample_coverage = powervr_set_sample_coverage;

   pctx->set_shader_buffers = powervr_set_shader_buffers;
   pctx->set_shader_images = powervr_set_shader_images;
   pctx->memory_barrier = powervr_memory_barrier;
}
