/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_shader.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "util/hash_table.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_memory.h"

#include "powervr_context.h"
#include "powervr_screen.h"
#include "powervr_state.h"

static uint64_t powervr_shader_serial;

static void *
powervr_create_shader_state(struct pipe_context *pctx,
                            const struct pipe_shader_state *state,
                            mesa_shader_stage stage)
{
   struct powervr_shader_state *shader;

   shader = CALLOC_STRUCT(powervr_shader_state);
   if (!shader)
      return NULL;

   shader->base = *state;
   shader->stage = stage;
   shader->serial = ++powervr_shader_serial;

   /* Own the input NIR: the backend links and rewrites variants of it. */
   shader->nir = nir_shader_clone(NULL, state->ir.nir);
   if (!shader->nir) {
      FREE(shader);
      return NULL;
   }

   return shader;
}

static void *
powervr_create_vs_state(struct pipe_context *pctx,
                        const struct pipe_shader_state *state)
{
   return powervr_create_shader_state(pctx, state, MESA_SHADER_VERTEX);
}

static void *
powervr_create_fs_state(struct pipe_context *pctx,
                        const struct pipe_shader_state *state)
{
   return powervr_create_shader_state(pctx, state, MESA_SHADER_FRAGMENT);
}

static void
powervr_bind_vs_state(struct pipe_context *pctx, void *state)
{
   powervr_context(pctx)->vs = state;
}

static void
powervr_bind_fs_state(struct pipe_context *pctx, void *state)
{
   powervr_context(pctx)->fs = state;
}

static void
powervr_delete_shader_state(struct pipe_context *pctx, void *state)
{
   struct powervr_shader_state *shader = state;

   if (!shader)
      return;

   ralloc_free(shader->nir);
   FREE(shader);
}

static void
powervr_variant_key_init(struct powervr_context *ctx,
                         struct powervr_shader_state *vs,
                         struct powervr_shader_state *fs,
                         uint16_t fs_output_format,
                         bool clip_halfz,
                         struct powervr_variant_key *key)
{
   memset(key, 0, sizeof(*key));
   key->vs_serial = vs ? vs->serial : 0;
   key->fs_serial = fs ? fs->serial : 0;
   key->fs_output_format = fs_output_format;
   key->clip_halfz = clip_halfz;
   key->perf_options = pco_get_perf_options();

   if (ctx->velems) {
      for (unsigned i = 0; i < ctx->velems->count; i++) {
         const struct pipe_vertex_element *elem = &ctx->velems->elements[i];

         if (i >= VERT_ATTRIB_MAX)
            continue;

         key->attrib_format[VERT_ATTRIB_GENERIC0 + i] = elem->src_format;
         key->attrib_location_mask |= 1u << ((VERT_ATTRIB_GENERIC0 + i) & 31);
      }
   }

   if (vs) {
      struct pipe_constant_buffer *cb =
         &ctx->stage[MESA_SHADER_VERTEX].const_bufs[0];

      key->vs_has_ubo = cb->buffer != NULL || cb->user_buffer != NULL;
      key->vs_ubo_size = cb->buffer_size;
      key->vs_ubo_inline = cb->buffer_size <= POWERVR_UBO_INLINE_MAX_BYTES;
   }

   if (fs) {
      struct pipe_constant_buffer *cb =
         &ctx->stage[MESA_SHADER_FRAGMENT].const_bufs[0];

      key->fs_has_ubo = cb->buffer != NULL || cb->user_buffer != NULL;
      key->fs_ubo_size = cb->buffer_size;
      key->fs_ubo_inline = cb->buffer_size <= POWERVR_UBO_INLINE_MAX_BYTES;
   }
}

struct powervr_variant *
powervr_variant_get(struct powervr_context *ctx,
                    struct powervr_shader_state *vs,
                    struct powervr_shader_state *fs,
                    uint16_t fs_output_format,
                    bool clip_halfz)
{
   struct powervr_screen *screen = ctx->screen;
   struct powervr_variant_key key;
   struct hash_entry *entry;
   struct powervr_variant *variant;

   powervr_variant_key_init(ctx, vs, fs, fs_output_format, clip_halfz, &key);

   simple_mtx_lock(&screen->program_lock);
   entry = _mesa_hash_table_search(screen->programs, &key);
   if (entry) {
      variant = entry->data;
      variant->refcount++;
      simple_mtx_unlock(&screen->program_lock);
      return variant;
   }
   simple_mtx_unlock(&screen->program_lock);

   variant = powervr_program_compile(ctx, vs, fs, &key);
   if (!variant)
      return NULL;

   simple_mtx_lock(&screen->program_lock);
   entry = _mesa_hash_table_search(screen->programs, &key);
   if (entry) {
      /* Lost the race: use the existing entry. */
      struct powervr_variant *existing = entry->data;

      existing->refcount++;
      simple_mtx_unlock(&screen->program_lock);
      powervr_program_destroy(variant);
      return existing;
   }

   _mesa_hash_table_insert(screen->programs,
                           mem_dup(&key, sizeof(key)),
                           variant);
   simple_mtx_unlock(&screen->program_lock);

   return variant;
}

void powervr_variant_unref(struct powervr_context *ctx,
                           struct powervr_variant *variant)
{
   if (!variant)
      return;

   /* Variants are retained in the screen cache for their lifetime. */
   (void)ctx;
   assert(variant->refcount > 0);
   variant->refcount--;
}

void powervr_shader_context_init(struct pipe_context *pctx)
{
   pctx->create_vs_state = powervr_create_vs_state;
   pctx->create_fs_state = powervr_create_fs_state;
   pctx->bind_vs_state = powervr_bind_vs_state;
   pctx->bind_fs_state = powervr_bind_fs_state;
   pctx->delete_vs_state = powervr_delete_shader_state;
   pctx->delete_fs_state = powervr_delete_shader_state;
}
