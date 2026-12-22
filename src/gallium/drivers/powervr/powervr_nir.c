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
#define POWERVR_DESC_SET_TEX 2
#define POWERVR_MAX_TEXTURE_UNITS 16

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
   nir_def *elem;
   unsigned binding;

   if (intr->intrinsic != nir_intrinsic_load_ubo &&
       intr->intrinsic != nir_intrinsic_load_ubo_vec4)
      return false;

   if (lower->binding_count == 0)
      return false;

   b->cursor = nir_before_instr(&intr->instr);

   /* PCO only knows load_ubo with a byte offset. Undo load_ubo_vec4's vec4
    * offset and component encoding first.
    */
   if (intr->intrinsic == nir_intrinsic_load_ubo_vec4) {
      nir_def *offset = nir_imul_imm(
         b, nir_iadd_imm(b, intr->src[1].ssa, nir_intrinsic_base(intr)), 16);
      unsigned component = nir_intrinsic_component(intr);

      if (component) {
         offset = nir_iadd_imm(b, offset,
                               component * (intr->def.bit_size / 8));
      }
      nir_src_rewrite(&intr->src[1], offset);

      intr->intrinsic = nir_intrinsic_load_ubo;
      nir_intrinsic_set_range(intr, MAX2(lower->ubo_size, 1));
      /* The byte offset is a multiple of the channel size. */
      nir_intrinsic_set_align(intr, MAX2(intr->def.bit_size / 8, 1), 0);
   }

   /* Source 0 is the Gallium constant buffer slot: slot 0 is the ordinary
    * default-uniform block, slots 1..12 are explicit uniform blocks in
    * linked block order. Slot 0 stays on binding 0; an explicit slot i+1
    * addresses element i of the binding-1 record bank. A dynamic block
    * index only spans explicit blocks, so lane 1 carries slot - 1.
    */
   if (nir_src_is_const(intr->src[0])) {
      unsigned slot = nir_src_as_uint(intr->src[0]);

      if (slot == 0) {
         binding = 0;
         elem = nir_imm_int(b, 0);
      } else {
         binding = 1;
         elem = nir_imm_int(b, slot - 1);
      }
   } else {
      binding = 1;
      elem = nir_iadd_imm(b, intr->src[0].ssa, -1);
   }

   /* Track the highest constant access so the inline bank can cover reads
    * that cross the declared block size (e.g. the tail of a vec3).
    */
   if (nir_src_is_const(intr->src[1])) {
      const unsigned end = (nir_src_as_uint(intr->src[1]) +
                            intr->num_components * (intr->def.bit_size / 8) + 3) /
                           4;

      lower->max_ubo_dword = MAX2(lower->max_ubo_dword, end);
   }

   /* PCO expects {packed descriptor, element}. The buffer byte offset stays
    * in source 1 and is added by the translator.
    */
   desc = nir_vec2(b,
                   nir_imm_int(b, powervr_pack_desc(POWERVR_DESC_SET_UBO,
                                                   binding)),
                   elem);
   nir_src_rewrite(&intr->src[0], desc);

   lower->used_mask |= 1u << binding;

   return true;
}

static bool
powervr_tex_uses_sampler(const nir_tex_instr *tex)
{
   switch (tex->op) {
   case nir_texop_txf:
   case nir_texop_txf_ms:
   case nir_texop_txs:
   case nir_texop_query_levels:
   case nir_texop_texture_samples:
   case nir_texop_samples_identical:
      return false;
   default:
      return true;
   }
}

static bool
powervr_lower_tex(nir_builder *b, nir_tex_instr *tex, void *cb_data)
{
   struct powervr_lower_data *lower = cb_data;
   const unsigned unit = tex->texture_index;
   const unsigned smp_unit = tex->sampler_index;
   const bool uses_sampler = powervr_tex_uses_sampler(tex);
   const bool is_txf = tex->op == nir_texop_txf ||
                       tex->op == nir_texop_txf_ms;
   nir_def *image_elem = NULL;
   nir_def *sampler_elem = NULL;

   if (unit >= POWERVR_MAX_TEXTURE_UNITS)
      return false;

   b->cursor = nir_before_instr(&tex->instr);

   /* GL flattens texture and sampler arrays to a unit index plus an offset.
    * The offset becomes the descriptor array element.
    */
   int src = nir_tex_instr_src_index(tex, nir_tex_src_texture_offset);
   if (src >= 0) {
      image_elem = tex->src[src].src.ssa;
      nir_tex_instr_remove_src(tex, src);
   }

   src = nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset);
   if (src >= 0) {
      sampler_elem = tex->src[src].src.ssa;
      nir_tex_instr_remove_src(tex, src);
   }

   tex->texture_index = powervr_pack_desc(POWERVR_DESC_SET_TEX, unit);

   if (is_txf) {
      /* No combined image/sampler exists in GL: use the internal point
       * sampler for texel fetches.
       */
      tex->sampler_index = powervr_pack_desc(0xffff, 0xffff);
      sampler_elem = nir_imm_int(b, 0);
      lower->tex_image_mask |= 1u << unit;
      lower->uses_point_sampler = true;
   } else if (uses_sampler) {
      if (smp_unit >= POWERVR_MAX_TEXTURE_UNITS)
         return false;

      tex->sampler_index =
         powervr_pack_desc(POWERVR_DESC_SET_TEX,
                           POWERVR_MAX_TEXTURE_UNITS + smp_unit);

      lower->tex_image_mask |= 1u << unit;
      lower->tex_sampler_mask |= 1u << smp_unit;
   } else {
      lower->tex_image_mask |= 1u << unit;
   }

   /* A dynamic element can reach any slot of the bank; reserve all of it. */
   if (image_elem)
      lower->tex_image_mask = (1u << POWERVR_MAX_TEXTURE_UNITS) - 1;
   if (sampler_elem && !is_txf)
      lower->tex_sampler_mask = (1u << POWERVR_MAX_TEXTURE_UNITS) - 1;

   if (image_elem)
      nir_tex_instr_add_src(tex, nir_tex_src_backend1, image_elem);
   if (sampler_elem)
      nir_tex_instr_add_src(tex, nir_tex_src_backend2, sampler_elem);

   return true;
}

static bool
powervr_lower_texes(nir_shader *nir, struct powervr_lower_data *lower)
{
   bool progress = false;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block_safe (block, impl) {
         nir_foreach_instr_safe (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;

            nir_builder b = nir_builder_at(nir_before_instr(instr));

            progress |= powervr_lower_tex(&b, nir_instr_as_tex(instr),
                                          lower);
         }
      }
   }

   return progress;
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

   progress |= powervr_lower_texes(nir, lower);
   (void)progress;

   if (lower->used_mask) {
      pco_descriptor_set_data *set = &data->common.desc_sets[POWERVR_DESC_SET_UBO];

      set->used = true;
      for (unsigned i = 0; i < lower->binding_count; i++) {
         if (lower->used_mask & (1u << i))
            set->bindings[i].used = true;
      }
   }

   if (lower->uses_point_sampler)
      data->common.uses.point_sampler = true;

   if (lower->tex_image_mask || lower->tex_sampler_mask) {
      pco_descriptor_set_data *set =
         &data->common.desc_sets[POWERVR_DESC_SET_TEX];

      set->used = true;
      for (unsigned i = 0; i < POWERVR_MAX_TEXTURE_UNITS; i++) {
         if (lower->tex_image_mask & (1u << i))
            set->bindings[i].used = true;
         if (lower->tex_sampler_mask & (1u << i))
            set->bindings[POWERVR_MAX_TEXTURE_UNITS + i].used = true;
      }
   }

   return true;
}

/* GL exposes gl_FrontFacing as a builtin input variable at VARYING_SLOT_FACE,
 * which is not an interpolated coefficient: it comes from the ISP face
 * registers. Turn the reads into load_front_face so PCO can lower them to the
 * face_ccw special register and the front-face-op select.
 */
static bool
powervr_lower_face_input(nir_builder *b, nir_intrinsic_instr *intr,
                         UNUSED void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_deref)
      return false;

   nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
   if (!deref)
      return false;

   nir_variable *var = nir_deref_instr_get_variable(deref);
   if (!var || var->data.mode != nir_var_shader_in ||
       var->data.location != VARYING_SLOT_FACE)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_def *front = nir_b2i32(b, nir_load_front_face(b, 1));
   nir_def_rewrite_uses(&intr->def, front);
   nir_instr_remove(&intr->instr);
   return true;
}

void powervr_nir_prepare(nir_shader *vs, nir_shader *fs, bool clip_halfz)
{
   if (vs && !clip_halfz)
      NIR_PASS(_, vs, nir_lower_clip_halfz);

   /* PCO addresses vertex inputs as GENERIC0 + element and the Gallium
    * vertex element array is compacted to the inputs the shader reads, so
    * the shader input location must be the compacted driver location, not
    * the GL attribute number. The linker already assigned driver_location
    * (nir_assign_io_var_locations) and lowered IO in the same order; only
    * rewrite the semantics here, never renumber after linking.
    *
    * Internal Mesa shaders (clear quads, drawpixels) are hand-built and
    * address vertex inputs with the legacy attribute locations. Shift those
    * up so that VERT_ATTRIB_POS stays at GENERIC0, which is the only input
    * the clear quad shader uses.
    */
   if (vs) {
      if (vs->info.internal) {
         nir_foreach_shader_in_variable (var, vs) {
            if (var->data.location < VERT_ATTRIB_GENERIC0)
               var->data.location += VERT_ATTRIB_GENERIC0;
         }
      } else {
         nir_foreach_shader_in_variable (var, vs)
            var->data.location = VERT_ATTRIB_GENERIC0 +
                                 var->data.driver_location;

         /* The link-time IO lowering already turned the variables into
          * intrinsics. Keep the intrinsic semantics in sync so PCO's
          * unlower pass recreates the variables with the normalized
          * location.
          */
         nir_foreach_function_impl (impl, vs) {
            nir_foreach_block (block, impl) {
               nir_foreach_instr (instr, block) {
                  if (instr->type != nir_instr_type_intrinsic)
                     continue;

                  nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                  if (intr->intrinsic != nir_intrinsic_load_input &&
                      intr->intrinsic != nir_intrinsic_load_per_vertex_input)
                     continue;

                  nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                  sem.location = VERT_ATTRIB_GENERIC0 +
                                 nir_intrinsic_base(intr);
                  nir_intrinsic_set_io_semantics(intr, sem);
               }
            }
         }
      }
   }

   if (fs) {
      if (nir_shader_intrinsics_pass(fs, powervr_lower_face_input,
                                     nir_metadata_control_flow, NULL)) {
         fs->info.inputs_read &= ~VARYING_BIT_FACE;
         BITSET_SET(fs->info.system_values_read, SYSTEM_VALUE_FRONT_FACE);
         nir_remove_dead_variables(fs, nir_var_shader_in, NULL);
      }

      NIR_PASS(_, fs, nir_lower_fragcolor, 1);

      /* PCO addresses fragment color outputs by semantic location, not by a
       * driver location base. The linker assigned a compacted base to every
       * output, so an MRT store to DATA1 arrives with base 1 and PCO rejects
       * it. Drop the base for fragment outputs: the dense output range is
       * assigned from the locations in powervr_setup_fs_outputs(). The
       * variables may still be derefs at this point, so normalize both the
       * variable and the already lowered intrinsics.
       */
      nir_foreach_variable_with_modes (var, fs, nir_var_shader_out)
         var->data.driver_location = 0;

      nir_foreach_function_impl (impl, fs) {
         nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;

               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

               if ((intr->intrinsic == nir_intrinsic_store_output ||
                    intr->intrinsic == nir_intrinsic_load_output) &&
                   nir_intrinsic_has_base(intr))
                  nir_intrinsic_set_base(intr, 0);
            }
         }
      }
   }
}
