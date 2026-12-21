/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_rogue_usc.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "nir.h"
#include "nir_builder.h"
#include "pco.h"
#include "pco_builder.h"
#include "pco_data.h"
#include "util/macros.h"

static void
pvr_rogue_usc_binary_init(pco_shader *shader,
                          struct pvr_rogue_usc_binary *const binary_out)
{
   const pco_data *const data = pco_shader_data(shader);

   *binary_out = (struct pvr_rogue_usc_binary){
      .shader = shader,
      .code = pco_shader_binary_data(shader),
      .code_size_B = pco_shader_binary_size(shader),
      .temps = data->common.temps,
      .entry_offset = data->common.entry_offset,
      .coeffs = data->common.coeffs,
      .shareds = data->common.shareds,
      .dual_phase = data->fs.uses.phase_change,
   };
}

static pco_shader *
pvr_rogue_build_shader_from_lowered_nir(pco_ctx *ctx,
                                        nir_shader *nir,
                                        pco_data *data)
{
   pco_postprocess_nir(ctx, nir, data);

   pco_shader *shader = pco_trans_nir(ctx, nir, data, NULL);
   ralloc_steal(shader, nir);
   pco_process_ir(ctx, shader);
   pco_encode_ir(ctx, shader);

   return shader;
}

static pco_shader *
pvr_rogue_build_shader(pco_ctx *ctx, nir_shader *nir, pco_data *data)
{
   pco_preprocess_nir(ctx, nir, data);

   if (!pco_lower_nir_with_abi(ctx,
                               nir,
                               data,
                               &(const struct pco_lower_nir_opts){
                                  .is_vulkan = false,
                               })) {
      ralloc_free(nir);
      return NULL;
   }

   return pvr_rogue_build_shader_from_lowered_nir(ctx, nir, data);
}

bool pvr_rogue_uscgen_eot(pco_ctx *ctx,
                         uint32_t state0,
                         uint32_t state1,
                         struct pvr_rogue_usc_binary *const binary_out)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "eot");
   nir_intrinsic_instr *last_emit;
   pco_data data = {
      .fs.uses.olchk_skip = true,
   };
   pco_shader *shader;

   last_emit = nir_emitpix_pco(&b, nir_imm_int(&b, state0),
                               nir_imm_int(&b, state1));
   nir_intrinsic_set_freep(last_emit, true);

   shader = pvr_rogue_build_shader_from_lowered_nir(ctx, b.shader, &data);
   if (!shader)
      return false;

   pvr_rogue_usc_binary_init(shader, binary_out);
   return true;
}

bool pvr_rogue_uscgen_background_clear(
   pco_ctx *ctx, struct pvr_rogue_usc_binary *const binary_out)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "loadop");
   pco_data data = { 0 };
   pco_shader *shader;
   nir_def *chan;

   data.fs.output_formats[FRAG_RESULT_DATA0] = PIPE_FORMAT_R32_UINT;
   data.fs.outputs[FRAG_RESULT_DATA0] = (pco_range){
      .start = 0,
      .count = 1,
   };

   nir_create_variable_with_location(b.shader,
                                     nir_var_shader_out,
                                     FRAG_RESULT_DATA0,
                                     glsl_uvec_type(1));

   chan = nir_load_preamble(&b, 1, 32, .base = 0);

   nir_store_output(&b,
                    chan,
                    nir_imm_int(&b, 0),
                    .base = 0,
                    .component = 0,
                    .src_type = nir_type_invalid | 32,
                    .write_mask = 1,
                    .io_semantics.location = FRAG_RESULT_DATA0,
                    .io_semantics.num_slots = 1);

   shader = pvr_rogue_build_shader(ctx, b.shader, &data);
   if (!shader)
      return false;

   pvr_rogue_usc_binary_init(shader, binary_out);
   return true;
}
