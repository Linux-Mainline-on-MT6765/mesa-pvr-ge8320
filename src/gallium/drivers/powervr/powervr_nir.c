/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_nir.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "nir.h"
#include "nir_builder.h"
#include "pco/pco_data.h"
#include "util/macros.h"

#include "powervr_shader.h"

#define POWERVR_DESC_SET_UBO 0

/* Same packing as PCO's pco_pack_desc(): descriptor set in the low 16 bits and
 * binding in the high 16 bits.
 */
static uint32_t
powervr_pack_desc(unsigned desc_set, unsigned binding)
{
   return desc_set | (binding << 16);
}

static bool
powervr_lower_load_ubo(nir_builder *b,
                       nir_intrinsic_instr *intr,
                       void *cb_data)
{
   struct powervr_lower_data *lower = cb_data;
   nir_def *desc;
   unsigned binding = 0;

   if (nir_src_is_const(intr->src[0]))
      binding = nir_src_as_uint(intr->src[0]);

   if (lower->binding_count == 0)
      return false;

   if (binding >= lower->binding_count)
      binding = 0;

   b->cursor = nir_before_instr(&intr->instr);

   /* PCO expects {packed descriptor, element}. The buffer byte offset stays
    * in source 1 and is added by the translator.
    */
   desc = nir_vec2(b,
                   nir_imm_int(b, powervr_pack_desc(POWERVR_DESC_SET_UBO,
                                                   binding)),
                   nir_imm_int(b, 0));
   nir_src_rewrite(&intr->src[0], desc);

   lower->used_mask |= 1u << binding;

   return true;
}

bool powervr_lower_nir_resources(nir_shader *nir,
                                 pco_data *data,
                                 void *cb_data)
{
   struct powervr_lower_data *lower = cb_data;
   bool progress;

   progress = nir_shader_intrinsics_pass(nir,
                                        powervr_lower_load_ubo,
                                        nir_metadata_control_flow,
                                        lower);

   if (lower->used_mask) {
      pco_descriptor_set_data *set = &data->common.desc_sets[POWERVR_DESC_SET_UBO];

      set->used = true;
      for (unsigned i = 0; i < lower->binding_count; i++) {
         if (lower->used_mask & (1u << i))
            set->bindings[i].used = true;
      }
   }

   return true;
}

void powervr_nir_prepare(nir_shader *vs, nir_shader *fs, bool clip_halfz)
{
   if (vs && !clip_halfz)
      NIR_PASS(_, vs, nir_lower_clip_halfz);

   if (fs)
      NIR_PASS(_, fs, nir_lower_fragcolor, 1);
}
