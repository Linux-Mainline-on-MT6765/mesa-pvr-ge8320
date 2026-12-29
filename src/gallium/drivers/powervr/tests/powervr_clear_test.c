/* Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

/* Clear program cache: run the real generator behind a call counter, so that
 * a hit is proven by the absence of a compile and a false hit by the code.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/pvr_device_info.h"
#include "util/hash_table.h"
#include "util/ralloc.h"

#include "powervr_clear.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)

static unsigned compiles;
static bool fail_compile;

extern __typeof__(pvr_rogue_uscgen_color_clear) __real_pvr_rogue_uscgen_color_clear;
extern __typeof__(pvr_rogue_uscgen_color_clear) __wrap_pvr_rogue_uscgen_color_clear;
bool
__wrap_pvr_rogue_uscgen_color_clear(pco_ctx *ctx,
                                    const union pipe_color_union *color,
                                    const struct pvr_clear_rt *rts,
                                    unsigned rt_count,
                                    struct pvr_rogue_usc_binary *binary_out)
{
   compiles++;
   return !fail_compile &&
          __real_pvr_rogue_uscgen_color_clear(ctx, color, rts, rt_count,
                                              binary_out);
}

static bool
matches_fresh(pco_ctx *pco, const struct powervr_clear_shader *shader,
              const union pipe_color_union *color,
              const struct pvr_clear_rt *rts, unsigned rt_count)
{
   struct pvr_rogue_usc_binary usc;
   CHECK(__real_pvr_rogue_uscgen_color_clear(pco, color, rts, rt_count, &usc));
   const pco_data *data = pco_shader_data(usc.shader);
   const bool same =
      shader->code_size == usc.code_size_B &&
      !memcmp(shader->code, usc.code, usc.code_size_B) &&
      shader->entry_offset == usc.entry_offset &&
      shader->data.common.temps == data->common.temps &&
      shader->data.common.shareds == data->common.shareds &&
      shader->data.common.coeffs == data->common.coeffs &&
      !memcmp(shader->data.fs.outputs, data->fs.outputs, sizeof(data->fs.outputs)) &&
      !memcmp(&shader->data.fs.uses, &data->fs.uses, sizeof(data->fs.uses));
   /* The cached copy is shallow, so it must not reference the shader. */
   for (unsigned i = 0; i < ARRAY_SIZE(data->common.desc_sets); i++)
      CHECK(!data->common.desc_sets[i].bindings);
   ralloc_free(usc.shader);
   return same;
}

static void
test_keys(pco_ctx *pco)
{
   const union pipe_color_union color = { .f = { 0.25f, 0.5f, 0.75f, 1.0f } };
   const union pipe_color_union alpha = { .f = { 0.25f, 0.5f, 0.75f, 0.5f } };
   const struct pvr_clear_rt rgba8 = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM, .dwords = 1, .colormask = 0xf,
   };
   struct {
      const union pipe_color_union *color;
      struct pvr_clear_rt rt[2];
      unsigned count;
   } cases[12];
   unsigned n = 0;

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      cases[i].color = &color;
      cases[i].rt[0] = cases[i].rt[1] = rgba8;
      cases[i].rt[1].reg = 1;
      cases[i].count = 1;
   }

   n++; /* The reference itself. */
   cases[n++].color = &alpha;
   cases[n++].rt[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
   cases[n++].rt[0].format = PIPE_FORMAT_R8G8B8A8_UINT;
   cases[n++].rt[0].format = PIPE_FORMAT_R8G8B8A8_SINT;
   cases[n].rt[0].format = PIPE_FORMAT_R8G8B8A8_SRGB;
   cases[n++].rt[0].dwords = 2;
   cases[n].rt[0].format = PIPE_FORMAT_R16G16B16A16_FLOAT;
   cases[n++].rt[0].dwords = 2;
   cases[n++].rt[0].colormask = 0x7;
   cases[n++].rt[0].reg = 1;
   cases[n++].count = 2;
   cases[n].count = 2;
   cases[n++].rt[1].colormask = 0x8;
   cases[n].count = 2;
   cases[n++].rt[1].format = PIPE_FORMAT_B8G8R8A8_UNORM;
   CHECK(n == ARRAY_SIZE(cases));

   struct powervr_clear_cache cache = { 0 };
   const struct powervr_clear_shader *shader[ARRAY_SIZE(cases)];
   compiles = 0;

   for (unsigned pass = 0; pass < 2; pass++) {
      for (unsigned i = 0; i < n; i++) {
         const struct powervr_clear_shader *got =
            powervr_clear_cache_get(&cache, pco, cases[i].color, cases[i].rt,
                                    cases[i].count);
         CHECK(got && matches_fresh(pco, got, cases[i].color, cases[i].rt,
                                    cases[i].count));
         if (!pass)
            shader[i] = got;
         CHECK(got == shader[i]);
         for (unsigned j = 0; j < i; j++)
            CHECK(got != shader[j]);
         /* One compile per distinct key, none on the second pass. */
         CHECK(compiles == (pass ? n : i + 1));
      }
   }

   /* Stale contents after the last used target are not part of the key. */
   struct pvr_clear_rt dirty[2] = { rgba8, { .format = 77, .reg = 5 } };
   CHECK(powervr_clear_cache_get(&cache, pco, &color, dirty, 1) == shader[0]);
   CHECK(compiles == n);

   powervr_clear_cache_fini(&cache);
}

static void
test_eviction(pco_ctx *pco)
{
   const struct pvr_clear_rt rt = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM, .dwords = 1, .colormask = 0xf,
   };
   const union pipe_color_union hot = { .f = { 1.0f, 1.0f, 1.0f, 1.0f } };
   const unsigned colors = 3 * POWERVR_CLEAR_CACHE_ENTRIES;
   struct powervr_clear_cache cache = { 0 };
   size_t largest = 0;

   compiles = 0;
   const struct powervr_clear_shader *kept =
      powervr_clear_cache_get(&cache, pco, &hot, &rt, 1);
   CHECK(kept && compiles == 1);

   /* An animated color never repeats, but must not push out the hot one. */
   for (unsigned i = 0; i < colors; i++) {
      const union pipe_color_union color = { .f = { i / 1024.0f, 0.0f, 0.0f, 1.0f } };
      const struct powervr_clear_shader *shader =
         powervr_clear_cache_get(&cache, pco, &color, &rt, 1);
      CHECK(shader && shader != kept && compiles == i + 2);
      largest = MAX2(largest, sizeof(*shader) + shader->code_size);
      CHECK(powervr_clear_cache_get(&cache, pco, &hot, &rt, 1) == kept);
      CHECK(compiles == i + 2);
      CHECK(_mesa_hash_table_num_entries(cache.table) ==
            MIN2(i + 2, POWERVR_CLEAR_CACHE_ENTRIES));
      CHECK(list_length(&cache.lru) == _mesa_hash_table_num_entries(cache.table));
   }
   printf("largest entry: %zu bytes, bound: %zu bytes\n", largest,
          largest * POWERVR_CLEAR_CACHE_ENTRIES);

   /* The newest other color is still there, the first one is gone. */
   const union pipe_color_union last = { .f = { (colors - 1) / 1024.0f, 0.0f, 0.0f, 1.0f } };
   const union pipe_color_union first = { .f = { 0.0f, 0.0f, 0.0f, 1.0f } };
   CHECK(powervr_clear_cache_get(&cache, pco, &last, &rt, 1));
   CHECK(compiles == colors + 1);
   CHECK(powervr_clear_cache_get(&cache, pco, &first, &rt, 1));
   CHECK(compiles == colors + 2);

   powervr_clear_cache_fini(&cache);
}

static void
test_failure_and_teardown(pco_ctx *pco)
{
   const struct pvr_clear_rt rt = {
      .format = PIPE_FORMAT_R8G8B8A8_UNORM, .dwords = 1, .colormask = 0xf,
   };
   const union pipe_color_union color = { 0 };
   struct powervr_clear_cache cache = { 0 };

   /* A context that never drew a clear has nothing to free. */
   powervr_clear_cache_fini(&cache);
   CHECK(!cache.table);

   /* A failed compile leaves no entry behind and can be retried. */
   fail_compile = true;
   CHECK(!powervr_clear_cache_get(&cache, pco, &color, &rt, 1));
   CHECK(!_mesa_hash_table_num_entries(cache.table) && list_is_empty(&cache.lru));
   fail_compile = false;
   CHECK(powervr_clear_cache_get(&cache, pco, &color, &rt, 1));

   /* The programs belong to the table, so freeing it frees them all. */
   const struct powervr_clear_shader *shader =
      powervr_clear_cache_get(&cache, pco, &color, &rt, 1);
   CHECK(ralloc_parent(shader) == cache.table);
   powervr_clear_cache_fini(&cache);
   CHECK(!cache.table);

   /* The cache works again after a teardown. */
   compiles = 0;
   CHECK(powervr_clear_cache_get(&cache, pco, &color, &rt, 1) && compiles == 1);
   powervr_clear_cache_fini(&cache);
}

int main(void)
{
   const struct pvr_device_runtime_info runtime = { 0 };
   struct pvr_device_info info;

   CHECK(!pvr_device_info_init(&info, PVR_BVNC_PACK(22, 87, 104, 18)));
   pco_ctx *pco = pco_ctx_create(&info, &runtime, NULL);
   CHECK(pco);

   test_keys(pco);
   test_eviction(pco);
   test_failure_and_teardown(pco);

   ralloc_free(pco);
   return 0;
}
