/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_clear.h"

#include <assert.h>
#include <string.h>

#include "util/hash_table.h"
#include "util/macros.h"
#include "util/ralloc.h"

static uint32_t
powervr_clear_key_hash(const void *key)
{
   return _mesa_hash_data(key, sizeof(struct powervr_clear_key));
}

static bool
powervr_clear_key_equal(const void *a, const void *b)
{
   return !memcmp(a, b, sizeof(struct powervr_clear_key));
}

static struct powervr_clear_key
powervr_clear_key_init(const union pipe_color_union *color,
                       const struct pvr_clear_rt *rts, unsigned rt_count)
{
   struct powervr_clear_key key = { .rt_count = rt_count };

   STATIC_ASSERT(sizeof(key) ==
                 (5 + 4 * PVR_MAX_COLOR_ATTACHMENTS) * sizeof(uint32_t));
   assert(rt_count >= 1 && rt_count <= ARRAY_SIZE(key.rt));

   memcpy(key.color, color->ui, sizeof(key.color));
   for (unsigned i = 0; i < rt_count; i++) {
      key.rt[i].format = rts[i].format;
      key.rt[i].reg = rts[i].reg;
      key.rt[i].dwords = rts[i].dwords;
      key.rt[i].colormask = rts[i].colormask;
   }

   return key;
}

static struct powervr_clear_shader *
powervr_clear_shader_create(void *mem_ctx, pco_ctx *pco,
                            const struct powervr_clear_key *key,
                            const union pipe_color_union *color,
                            const struct pvr_clear_rt *rts, unsigned rt_count)
{
   struct pvr_rogue_usc_binary usc;

   if (!pvr_rogue_uscgen_color_clear(pco, color, rts, rt_count, &usc))
      return NULL;

   struct powervr_clear_shader *shader =
      ralloc_size(mem_ctx, sizeof(*shader) + usc.code_size_B);
   if (shader) {
      shader->key = *key;
      /* A shallow copy is enough: a clear has no descriptor bindings. */
      shader->data = *pco_shader_data(usc.shader);
      shader->entry_offset = usc.entry_offset;
      shader->code_size = usc.code_size_B;
      memcpy(shader->code, usc.code, usc.code_size_B);
   }

   /* The NIR and PCO IR are far larger than the binary: do not keep them. */
   ralloc_free(usc.shader);
   return shader;
}

const struct powervr_clear_shader *
powervr_clear_cache_get(struct powervr_clear_cache *cache, pco_ctx *pco,
                        const union pipe_color_union *color,
                        const struct pvr_clear_rt *rts, unsigned rt_count)
{
   const struct powervr_clear_key key =
      powervr_clear_key_init(color, rts, rt_count);
   struct powervr_clear_shader *shader;

   if (!cache->table) {
      cache->table = _mesa_hash_table_create(NULL, powervr_clear_key_hash,
                                             powervr_clear_key_equal);
      if (!cache->table)
         return NULL;
      list_inithead(&cache->lru);
   }

   struct hash_entry *entry = _mesa_hash_table_search(cache->table, &key);
   if (entry) {
      shader = entry->data;
      list_move_to(&shader->lru, &cache->lru);
      return shader;
   }

   shader = powervr_clear_shader_create(cache->table, pco, &key, color, rts,
                                        rt_count);
   if (!shader)
      return NULL;

   if (_mesa_hash_table_num_entries(cache->table) >=
       POWERVR_CLEAR_CACHE_ENTRIES) {
      struct powervr_clear_shader *oldest =
         list_last_entry(&cache->lru, struct powervr_clear_shader, lru);

      _mesa_hash_table_remove_key(cache->table, &oldest->key);
      list_del(&oldest->lru);
      ralloc_free(oldest);
   }

   if (!_mesa_hash_table_insert(cache->table, &shader->key, shader)) {
      ralloc_free(shader);
      return NULL;
   }
   list_add(&shader->lru, &cache->lru);

   return shader;
}

void
powervr_clear_cache_fini(struct powervr_clear_cache *cache)
{
   /* The programs are ralloc children of the table. */
   _mesa_hash_table_destroy(cache->table, NULL);
   *cache = (struct powervr_clear_cache){ 0 };
}
