/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_CLEAR_H
#define POWERVR_CLEAR_H

#include <stdbool.h>
#include <stdint.h>

#include "pipe/p_state.h"
#include "util/list.h"

#include "pco/pco.h"
#include "pco/pco_data.h"
#include "pco/pvr_rogue_usc.h"

struct hash_table;

/* An animated color needs a new program every frame, so the bound is what
 * keeps such a client from growing the cache; its other colors stay hot.
 */
#define POWERVR_CLEAR_CACHE_ENTRIES 64

/* Every input of pvr_rogue_uscgen_color_clear(). The color is part of the key
 * because the generator emits it as immediates. The sample count is not: it
 * only reaches the PDS state, which each draw still builds. All members are
 * 32 bits wide and unused targets are zero, so keys compare as plain bytes.
 */
struct powervr_clear_key {
   uint32_t color[4];
   uint32_t rt_count;
   struct {
      uint32_t format;
      uint32_t reg;
      uint32_t dwords;
      uint32_t colormask;
   } rt[PVR_MAX_COLOR_ATTACHMENTS];
};

/* CPU copy of one compiled program. The code is uploaded again to each batch
 * that uses it, so an entry never has to outlive GPU work.
 */
struct powervr_clear_shader {
   struct powervr_clear_key key;
   struct list_head lru;

   pco_data data;
   uint32_t entry_offset;
   uint32_t code_size;
   uint64_t code[];
};

/* Per context, hence unlocked. A zeroed cache is valid and empty. */
struct powervr_clear_cache {
   struct hash_table *table;
   /* Most recently used first. */
   struct list_head lru;
};

/* Return the program for this clear, compiling it on a miss. The result is
 * valid until the next get or fini. NULL means that it could not be built.
 */
const struct powervr_clear_shader *
powervr_clear_cache_get(struct powervr_clear_cache *cache, pco_ctx *pco,
                        const union pipe_color_union *color,
                        const struct pvr_clear_rt *rts, unsigned rt_count);

void powervr_clear_cache_fini(struct powervr_clear_cache *cache);

#endif /* POWERVR_CLEAR_H */
