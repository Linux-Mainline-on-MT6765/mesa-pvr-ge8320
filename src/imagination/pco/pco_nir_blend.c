/* SPDX-License-Identifier: MIT */

/**
 * \file pco_nir_blend.c
 *
 * \brief PCO NIR F16SOP blending passes.
 */

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_lower_blend.h"
#include "pco.h"
#include "pco_internal.h"
#include "util/macros.h"

#include <stdbool.h>

/** What both supported attachment formats use in the output registers. */
#define F16SOP_FORMAT PIPE_FORMAT_R8G8B8A8_UNORM

struct f16sop_blend_state {
   enum pco_f16sop_blend blends[8];
};

static bool blend_channel_is(const nir_lower_blend_channel *chan,
                             enum pipe_blendfactor src_factor,
                             enum pipe_blendfactor dst_factor)
{
   return chan->func == PIPE_BLEND_ADD && chan->src_factor == src_factor &&
          chan->dst_factor == dst_factor;
}

/** Source color factors are equivalent to source alpha ones for alpha. */
static enum pipe_blendfactor alpha_factor(enum pipe_blendfactor factor)
{
   switch (factor) {
   case PIPE_BLENDFACTOR_SRC_COLOR:
      return PIPE_BLENDFACTOR_SRC_ALPHA;
   case PIPE_BLENDFACTOR_INV_SRC_COLOR:
      return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
   default:
      return factor;
   }
}

/**
 * \brief Finds how to blend a render target with F16SOP.
 *
 * Attachments are always in RGBA order in the output registers, so R/B swapped
 * formats don't need any special handling.
 *
 * \param[in] rt Render target blend options.
 * \return The kind of blending, or PCO_F16SOP_BLEND_NONE if not supported.
 */
static enum pco_f16sop_blend f16sop_blend(const nir_lower_blend_rt *rt)
{
   if ((rt->format != PIPE_FORMAT_R8G8B8A8_UNORM &&
        rt->format != PIPE_FORMAT_B8G8R8A8_UNORM) ||
       rt->advanced_blend || rt->colormask != BITFIELD_MASK(4)) {
      return PCO_F16SOP_BLEND_NONE;
   }

   nir_lower_blend_channel alpha = rt->alpha;
   alpha.src_factor = alpha_factor(alpha.src_factor);
   alpha.dst_factor = alpha_factor(alpha.dst_factor);

   if (blend_channel_is(&rt->rgb,
                        PIPE_BLENDFACTOR_SRC_ALPHA,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA) &&
       blend_channel_is(&alpha,
                        PIPE_BLENDFACTOR_SRC_ALPHA,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA)) {
      return PCO_F16SOP_BLEND_ALPHA;
   }

   if (blend_channel_is(&rt->rgb,
                        PIPE_BLENDFACTOR_ONE,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA) &&
       blend_channel_is(&alpha,
                        PIPE_BLENDFACTOR_ONE,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA)) {
      return PCO_F16SOP_BLEND_PREMUL;
   }

   if (blend_channel_is(&rt->rgb,
                        PIPE_BLENDFACTOR_ZERO,
                        PIPE_BLENDFACTOR_INV_SRC_COLOR) &&
       blend_channel_is(&alpha,
                        PIPE_BLENDFACTOR_ZERO,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA)) {
      return PCO_F16SOP_BLEND_MULINV;
   }

   if (blend_channel_is(&rt->rgb,
                        PIPE_BLENDFACTOR_SRC_ALPHA,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA) &&
       blend_channel_is(&alpha,
                        PIPE_BLENDFACTOR_ONE,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA)) {
      return PCO_F16SOP_BLEND_ALPHA_PREMUL_A;
   }

   if (blend_channel_is(&rt->rgb,
                        PIPE_BLENDFACTOR_ZERO,
                        PIPE_BLENDFACTOR_INV_SRC_COLOR) &&
       blend_channel_is(&alpha, PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE)) {
      return PCO_F16SOP_BLEND_MULINV_KEEP_A;
   }

   return PCO_F16SOP_BLEND_NONE;
}

/** Returns the kind of blending of a render target store, if any. */
static enum pco_f16sop_blend *store_blend(const nir_intrinsic_instr *store,
                                          struct f16sop_blend_state *state)
{
   if (store->intrinsic != nir_intrinsic_store_output)
      return NULL;

   const nir_io_semantics sem = nir_intrinsic_io_semantics(store);
   if (sem.location < FRAG_RESULT_DATA0 || sem.location > FRAG_RESULT_DATA7 ||
       sem.dual_source_blend_index) {
      return NULL;
   }

   return &state->blends[sem.location - FRAG_RESULT_DATA0];
}

/** Returns the source components which the destination is multiplied by. */
static nir_component_mask_t factor_comps(enum pco_f16sop_blend blend)
{
   switch (blend) {
   case PCO_F16SOP_BLEND_MULINV:
      return BITFIELD_MASK(4);
   case PCO_F16SOP_BLEND_MULINV_KEEP_A:
      return BITFIELD_MASK(3);
   default:
      return BITFIELD_BIT(3);
   }
}

/**
 * \brief Rejects render targets which have constant blend factors.
 *
 * The regular lowering ends up being simpler for these, and often doesn't even
 * need to read the destination (e.g. when alpha is one).
 */
static bool reject_const_factors(UNUSED nir_builder *b,
                                 nir_intrinsic_instr *store,
                                 void *cb_data)
{
   enum pco_f16sop_blend *blend = store_blend(store, cb_data);
   if (!blend || *blend == PCO_F16SOP_BLEND_NONE)
      return false;

   if (nir_src_num_components(store->src[0]) < 4) {
      *blend = PCO_F16SOP_BLEND_NONE;
      return false;
   }

   u_foreach_bit (c, factor_comps(*blend)) {
      if (nir_scalar_is_const(nir_scalar_resolved(store->src[0].ssa, c)))
         *blend = PCO_F16SOP_BLEND_NONE;
   }

   return false;
}

static bool
lower_blend_store(nir_builder *b, nir_intrinsic_instr *store, void *cb_data)
{
   const enum pco_f16sop_blend *blend = store_blend(store, cb_data);
   if (!blend || *blend == PCO_F16SOP_BLEND_NONE)
      return false;

   nir_io_semantics sem = nir_intrinsic_io_semantics(store);

   assert(nir_src_bit_size(store->src[0]) == 32);
   assert(nir_src_as_uint(store->src[1]) == 0);
   assert(!nir_intrinsic_component(store));

   b->cursor = nir_before_instr(&store->instr);

   /* The hardware conversion of values outside of [0, 1] hasn't been checked,
    * and the API requires the clamp anyway.
    */
   nir_def *src = nir_fsat(b, store->src[0].ssa);
   nir_def *src_a = *blend == PCO_F16SOP_BLEND_MULINV_KEEP_A
                       ? nir_imm_float(b, 0.0f)
                       : nir_channel(b, src, 3);

   b->shader->info.outputs_read |= BITFIELD64_BIT(sem.location);
   b->shader->info.fs.uses_fbfetch_output = true;
   b->shader->info.fs.uses_sample_shading = true;
   sem.fb_fetch_output = true;

   nir_def *dst = nir_load_output(b,
                                  4,
                                  32,
                                  nir_imm_int(b, 0),
                                  .dest_type = nir_intrinsic_src_type(store),
                                  .io_semantics = sem);

   nir_def *packed =
      nir_pack_pco(b,
                   nir_vec5(b,
                            nir_channel(b, src, 0),
                            nir_channel(b, src, 1),
                            nir_channel(b, src, 2),
                            src_a,
                            nir_pack_pco(b, dst, .format = F16SOP_FORMAT)),
                   .format = F16SOP_FORMAT,
                   .flags = *blend);

   nir_src_rewrite(&store->src[0],
                   nir_unpack_pco(b, 4, packed, .format = F16SOP_FORMAT));

   return true;
}

/**
 * \brief Lowers the supported kinds of blending to F16SOP instructions.
 *
 * \param[in,out] shader NIR shader.
 * \param[in,out] opts Blend options. The formats of the lowered render targets
 *                     are cleared, so that nir_lower_blend skips them.
 * \return True if the pass made progress.
 */
bool pco_nir_lower_blend_f16sop(nir_shader *shader,
                                nir_lower_blend_options *opts)
{
   struct f16sop_blend_state state = { 0 };
   bool any = false;

   assert(shader->info.stage == MESA_SHADER_FRAGMENT);

   if (opts->logicop_enable)
      return false;

   for (unsigned rt = 0; rt < ARRAY_SIZE(opts->rt); ++rt)
      state.blends[rt] = f16sop_blend(&opts->rt[rt]);

   nir_shader_intrinsics_pass(shader,
                              reject_const_factors,
                              nir_metadata_all,
                              &state);

   for (unsigned rt = 0; rt < ARRAY_SIZE(opts->rt); ++rt) {
      if (state.blends[rt] == PCO_F16SOP_BLEND_NONE)
         continue;

      opts->rt[rt].format = PIPE_FORMAT_NONE;
      any = true;
   }

   return any && nir_shader_intrinsics_pass(shader,
                                            lower_blend_store,
                                            nir_metadata_control_flow,
                                            &state);
}

static bool
fold_pack_unpack(nir_builder *b, nir_intrinsic_instr *pack, UNUSED void *cb_data)
{
   if (pack->intrinsic != nir_intrinsic_pack_pco ||
       nir_intrinsic_format(pack) != F16SOP_FORMAT ||
       nir_intrinsic_flags(pack)) {
      return false;
   }

   nir_intrinsic_instr *unpack = NULL;
   for (unsigned c = 0; c < nir_src_num_components(pack->src[0]); ++c) {
      nir_scalar chan = nir_scalar_resolved(pack->src[0].ssa, c);
      if (!nir_scalar_is_intrinsic(chan) ||
          nir_scalar_intrinsic_op(chan) != nir_intrinsic_unpack_pco ||
          chan.comp != c) {
         return false;
      }

      nir_intrinsic_instr *intr = nir_def_as_intrinsic(chan.def);
      if (nir_intrinsic_format(intr) != F16SOP_FORMAT ||
          (unpack && unpack != intr)) {
         return false;
      }

      unpack = intr;
   }

   nir_def_replace(&pack->def, unpack->src[0].ssa);
   return true;
}

/**
 * \brief Removes RGBA8 round trips, once the outputs have been lowered.
 *
 * \param[in,out] shader NIR shader.
 * \return True if the pass made progress.
 */
bool pco_nir_opt_pack_unpack(nir_shader *shader)
{
   return nir_shader_intrinsics_pass(shader,
                                     fold_pack_unpack,
                                     nir_metadata_control_flow,
                                     NULL);
}
