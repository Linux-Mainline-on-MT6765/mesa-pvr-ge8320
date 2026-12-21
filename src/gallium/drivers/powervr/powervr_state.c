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
   powervr_context(pctx)->rasterizer = state;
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

   if (start_slot == 0 && num_scissors)
      ctx->scissor = scissors[0];

   ctx->scissor_enabled = num_scissors != 0;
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

struct powervr_sampler_state {
   struct pipe_sampler_state base;
};

struct powervr_sampler_view {
   struct pipe_sampler_view base;
};

static void *
powervr_create_sampler_state(struct pipe_context *pctx,
                             const struct pipe_sampler_state *state)
{
   struct powervr_sampler_state *sampler = CALLOC_STRUCT(powervr_sampler_state);

   if (!sampler)
      return NULL;

   sampler->base = *state;
   return sampler;
}

static void
powervr_bind_sampler_states(struct pipe_context *pctx,
                           mesa_shader_stage shader,
                           unsigned start_slot,
                           unsigned num_samplers,
                           void **samplers)
{
   struct powervr_context *ctx = powervr_context(pctx);

   for (unsigned i = 0; i < num_samplers; i++)
      ctx->sampler_states[shader][start_slot + i] = samplers[i];
}

static void
powervr_delete_sampler_state(struct pipe_context *pctx, void *state)
{
   FREE(state);
}

static struct pipe_sampler_view *
powervr_create_sampler_view(struct pipe_context *pctx,
                           struct pipe_resource *texture,
                           const struct pipe_sampler_view *templ)
{
   struct powervr_sampler_view *view = CALLOC_STRUCT(powervr_sampler_view);

   if (!view)
      return NULL;

   view->base = *templ;
   view->base.reference.count = 1;
   view->base.texture = NULL;
   pipe_resource_reference(&view->base.texture, texture);
   view->base.context = pctx;

   return &view->base;
}

static void
powervr_sampler_view_destroy(struct pipe_context *pctx,
                             struct pipe_sampler_view *view)
{
   pipe_resource_reference(&view->texture, NULL);
   FREE(view);
}

static void
powervr_set_sampler_views(struct pipe_context *pctx,
                          mesa_shader_stage shader,
                          unsigned start_slot,
                          unsigned num_views,
                          unsigned unbind_num_trailing_slots,
                          struct pipe_sampler_view **views)
{
   struct powervr_context *ctx = powervr_context(pctx);

   for (unsigned i = 0; i < num_views; i++) {
      pipe_sampler_view_reference(&ctx->sampler_views[shader][start_slot + i],
                                  views ? views[i] : NULL);
   }

   for (unsigned i = 0; i < unbind_num_trailing_slots; i++) {
      pipe_sampler_view_reference(&ctx->sampler_views[shader]
                                                   [start_slot + num_views + i],
                                  NULL);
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

   pctx->create_sampler_state = powervr_create_sampler_state;
   pctx->bind_sampler_states = powervr_bind_sampler_states;
   pctx->delete_sampler_state = powervr_delete_sampler_state;
   pctx->create_sampler_view = powervr_create_sampler_view;
   pctx->sampler_view_destroy = powervr_sampler_view_destroy;
   pctx->set_sampler_views = powervr_set_sampler_views;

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
}
