/*
 * Copyright © 2026 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_nir_preamble.c
 *
 * \brief PCO NIR preamble lowering passes.
 */

#include "hwdef/rogue_hw_defs.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"
#include "pco.h"
#include "pco_builder.h"
#include "pco_common.h"
#include "pco_internal.h"
#include "usclib/pco_usclib.h"
#include "util/macros.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

/* TODO: tweak this value. */
#define MAX_PREAMBLE_REGS 128u

static void def_size(nir_def *def,
                     unsigned *size,
                     unsigned *align,
                     nir_preamble_class *class)
{
   /* Minimum 32-bit/DWORD granularity. */
   unsigned bit_size = def->bit_size < 32u ? 32u : def->bit_size;

   /* Bit -> DWORD granularity. */
   *size = DIV_ROUND_UP(bit_size, 32u) * def->num_components;
   *align = 1u;

   /* Use general for everything; all the image/sampler/etc. state would already
    * be present in the same regbank as preamble regs, so we don't have to
    * worry about them.
    */
   *class = nir_preamble_class_general;
}

/* Gallium runs after lowering UBO sources to {packed descriptor, element}. */
static const pco_binding_data *
gallium_ubo_binding(const nir_intrinsic_instr *intr, const pco_common_data *common)
{
   nir_scalar desc = nir_scalar_resolved(intr->src[0].ssa, 0);
   if (!nir_scalar_is_const(desc))
      return NULL;

   unsigned set, binding;
   pco_unpack_desc(nir_scalar_as_uint(desc), &set, &binding);
   if (set >= ARRAY_SIZE(common->desc_sets) ||
       binding >= common->desc_sets[set].binding_count)
      return NULL;

   return &common->desc_sets[set].bindings[binding];
}

static bool vertex_can_move(const nir_instr *instr, const void *data)
{
   /* The vertex descriptor can run even on an all-restart draw. Never
    * introduce an unchecked memory access when there are no invocations.
    */
   if (instr->type != nir_instr_type_intrinsic)
      return instr->type != nir_instr_type_tex;

   const nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   if (intr->intrinsic != nir_intrinsic_load_ubo)
      return false;

   const pco_binding_data *binding = gallium_ubo_binding(intr, data);
   if (!binding)
      return false;

   /* Gallium sizes the inline bank for all constant CB0 accesses, including
    * those in the preamble. Indirect reads have no such layout proof.
    */
   return binding->ubo_range_checked ||
          (binding->is_inline_ubo && nir_src_is_const(intr->src[0]) &&
           nir_src_is_const(intr->src[1]));
}

static float instr_cost(nir_instr *instr, const void *data)
{
   /* Replacing a shared-register source with another shared-register source
    * doesn't save an entry instruction. Such sources can still move as part
    * of useful computations. Leave the Vulkan cost model unchanged.
    */
   const pco_common_data *common = data;
   if (common && instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      switch (intr->intrinsic) {
      case nir_intrinsic_load_ubo: {
         const pco_binding_data *binding = gallium_ubo_binding(intr, common);
         if (binding && binding->is_inline_ubo && nir_src_is_const(intr->src[1]))
            return 0.0f;
         break;
      }
      case nir_intrinsic_load_blend_const_color_rgba:
      case nir_intrinsic_load_blend_const_color_r_float:
      case nir_intrinsic_load_blend_const_color_g_float:
      case nir_intrinsic_load_blend_const_color_b_float:
      case nir_intrinsic_load_blend_const_color_a_float:
         return 0.0f;
      default:
         break;
      }
   }
   if (common && instr->type == nir_instr_type_alu &&
       nir_op_is_vec_or_mov(nir_instr_as_alu(instr)->op))
      return 0.0f;

   return 1.0f;
}

static float rewrite_cost(UNUSED nir_def *def, UNUSED const void *data)
{
   /* TODO: add an actual cost calculation. */
   return 0.0f;
}

static bool avoid_intr(const nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   /* These just copy from coeff/shared regs anyway, no point copying to shareds. */
   case nir_intrinsic_load_num_workgroups:
   case nir_intrinsic_load_workgroup_id:
   case nir_intrinsic_load_fs_meta_pco:
   case nir_intrinsic_load_front_face_op_pco:
   case nir_intrinsic_load_depth_clamp_range_pco:
   case nir_intrinsic_alphatst_pco:
      return true;

   default:
      return false;
   }
}

static bool avoid_instr(const nir_instr *instr, UNUSED const void *data)
{
   switch (instr->type) {
   case nir_instr_type_alu:
      /* Keep vec/mov out of preamble candidates so constant lanes (such as
       * packed descriptor set/binding handles in vec2(desc, dyn_elem)) stay
       * compile-time constants instead of becoming load_preamble. Uniform
       * non-constant components are still hoisted individually.
       */
      return nir_op_is_vec_or_mov(nir_instr_as_alu(instr)->op);

   case nir_instr_type_intrinsic:
      return avoid_intr(nir_instr_as_intrinsic(instr));

   default:
      return false;
   }
}

static bool
is_load_num_workgroups(UNUSED nir_builder *b,
                       nir_intrinsic_instr *intr,
                       UNUSED void *cb_data)
{
   return intr->intrinsic == nir_intrinsic_load_num_workgroups;
}

static bool opt_preamble(nir_shader *shader, pco_data *data, bool gallium)
{
   /* Compute preambles run in the shared-register update kernel before
    * per-workgroup coefficients (such as num_workgroups) are populated.
    */
   if (shader->info.stage == MESA_SHADER_COMPUTE &&
       nir_shader_intrinsics_pass(shader,
                                  is_load_num_workgroups,
                                  nir_metadata_all,
                                  NULL))
      return false;

   nir_opt_preamble_options options = {
      /* DrawID, BaseVertex and BaseInstance are vertex inputs populated by
       * the vertex fetch program, after the graphics preamble runs. In
       * particular, an indirect batch can change them between draws without
       * rerunning the preamble. */
      .drawid_uniform = false,
      .subgroup_size_uniform = true,
      .load_workgroup_size_allowed = true,
      .def_size = def_size,
      .preamble_storage_size = {
         [nir_preamble_class_general] = MAX_PREAMBLE_REGS,
      },
      .instr_cost_cb = instr_cost,
      .rewrite_cost_cb = rewrite_cost,
      .avoid_instr_cb = avoid_instr,
      .can_move_instr_cb = gallium && shader->info.stage == MESA_SHADER_VERTEX
                              ? vertex_can_move : NULL,
      .cb_data = gallium ? &data->common : NULL,
   };

   unsigned size[nir_preamble_num_classes] = { 0u };
   bool progress = false;

   NIR_PASS(progress, shader, nir_opt_preamble, &options, size);
   if (!progress)
      return false;

   assert(size[nir_preamble_class_general] > 0u);
   assert(!size[nir_preamble_class_image] && !size[nir_preamble_class_sampler]);

   data->common.uses.preamble = true;
   data->common.preamble = (pco_range){
      .count = size[nir_preamble_class_general],
   };

   return true;
}

bool pco_nir_opt_preamble(nir_shader *shader, pco_data *data)
{
   return opt_preamble(shader, data, false);
}

bool pco_nir_opt_gallium_preamble(nir_shader *shader, pco_data *data)
{
   return opt_preamble(shader, data, true);
}

static bool lower_vec_load_preamble(nir_builder *b, nir_intrinsic_instr *intr)
{
   unsigned num_components = nir_intrinsic_dest_components(intr);
   if (num_components == 1u)
      return false;

   unsigned base = nir_intrinsic_base(intr);
   nir_preamble_class preamble_class = nir_intrinsic_preamble_class(intr);

   nir_def *loads[NIR_MAX_VEC_COMPONENTS];

   for (unsigned c = 0u; c < num_components; ++c) {
      loads[c] = nir_load_preamble(b,
                                   1u,
                                   intr->def.bit_size,
                                   .base = base + c,
                                   .preamble_class = preamble_class);
   }

   nir_def_replace(&intr->def, nir_vec(b, loads, num_components));

   return true;
}

static bool lower_vec_store_preamble(nir_builder *b, nir_intrinsic_instr *intr)
{
   unsigned num_components = nir_intrinsic_src_components(intr, 0);
   if (num_components == 1u)
      return false;

   unsigned base = nir_intrinsic_base(intr);
   nir_preamble_class preamble_class = nir_intrinsic_preamble_class(intr);

   for (unsigned c = 0u; c < num_components; ++c) {
      nir_def *chan = nir_channel(b, intr->src[0].ssa, c);
      nir_store_preamble(b,
                         chan,
                         .base = base + c,
                         .preamble_class = preamble_class);
   }

   nir_instr_remove(&intr->instr);

   return true;
}

static bool lower_vec_preamble(nir_builder *b,
                               nir_intrinsic_instr *intr,
                               UNUSED void *cb_data)
{
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_preamble:
      return lower_vec_load_preamble(b, intr);

   case nir_intrinsic_store_preamble:
      return lower_vec_store_preamble(b, intr);

   default:
      break;
   }

   return false;
}

bool pco_nir_lower_preamble_to_scalar(nir_shader *shader)
{
   /* Internal shaders can use the preamble for texture/sampler state words,
    * which shouldn't be scalarised.
    */
   if (shader->info.internal)
      return false;

   return nir_shader_intrinsics_pass(shader,
                                     lower_vec_preamble,
                                     nir_metadata_control_flow,
                                     NULL);
}
