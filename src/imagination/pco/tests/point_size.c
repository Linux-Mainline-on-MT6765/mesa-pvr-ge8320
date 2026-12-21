/* Copyright © 2027 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "nir_builder.h"
#include "pco_test_helpers.h"

static bool
lower_gallium_resources(UNUSED nir_shader *nir, UNUSED pco_data *data,
                        UNUSED void *cb_data)
{
   return true;
}

static void
check_internal_vs(pco_ctx *ctx, bool is_vulkan, bool explicit_size)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                  pco_nir_options(),
                                                  "fixed-function point size");
   b.shader->info.internal = true;
   b.shader->info.io_lowered = true;
   nir_def *zero = nir_imm_int(&b, 0);
   nir_store_output(&b, nir_imm_vec4(&b, 0.0, 0.0, 0.0, 1.0), zero,
                    .src_type = nir_type_float32,
                    .io_semantics = { .location = VARYING_SLOT_POS, .num_slots = 1 });
   if (explicit_size)
      nir_store_output(&b, nir_imm_float(&b, 7.0), zero,
                       .src_type = nir_type_float32,
                       .io_semantics = { .location = VARYING_SLOT_PSIZ, .num_slots = 1 });

   pco_data data = { 0 };
   const struct pco_lower_nir_opts opts = {
      .is_vulkan = is_vulkan,
      .lower_resources = is_vulkan ? NULL : lower_gallium_resources,
   };
   pco_preprocess_nir(ctx, b.shader, &data);
   CHECK(pco_lower_nir_with_abi(ctx, b.shader, &data, &opts));
   CHECK(pco_postprocess_nir(ctx, b.shader, &data));

   unsigned writes = 0;
   nir_foreach_block (block, b.impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_store_output ||
             nir_intrinsic_io_semantics(intr).location != VARYING_SLOT_PSIZ)
            continue;
         CHECK(nir_src_is_const(intr->src[0]));
         CHECK(nir_src_as_float(intr->src[0]) == (explicit_size ? 7.0f : 1.0f));
         writes++;
      }
   }
   CHECK(writes == (!is_vulkan || explicit_size));
   ralloc_free(b.shader);
}

int
main(void)
{
   struct pvr_device_info dev;
   glsl_type_singleton_init_or_ref();
   pco_ctx *ctx = test_context("ge8320", &dev);
   check_internal_vs(ctx, false, false);
   check_internal_vs(ctx, false, true);
   check_internal_vs(ctx, true, false);
   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return EXIT_SUCCESS;
}
