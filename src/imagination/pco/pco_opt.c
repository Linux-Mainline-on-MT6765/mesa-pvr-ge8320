/*
 * Copyright © 2024 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_opt.c
 *
 * \brief PCO optimization passes.
 */

#include "pco.h"
#include "pco_builder.h"
#include "util/bitscan.h"
#include "util/bitset.h"
#include "util/macros.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>

/** Source use. */
struct pco_use {
   pco_instr *instr;
   pco_ref *psrc;
};

/** Shared optimization context. */
struct pco_opt_ctx {
   void *mem_ctx;
   struct util_dynarray mods;
};

struct prep_mod {
   unsigned order;
   enum pco_op op;
};

static bool
prep_mod_use(pco_instr *instr, enum pco_op op, unsigned src)
{
   const unsigned other = 1 - src;
   bool can_apply, can_swap;

   switch (op) {
   case PCO_OP_FNEG:
      can_apply = pco_instr_src_has_neg(instr, src);
      can_swap = pco_instr_src_has_neg(instr, other);
      break;

   case PCO_OP_FABS:
      can_apply = pco_instr_src_has_abs(instr, src);
      can_swap = pco_instr_src_has_abs(instr, other);
      break;

   case PCO_OP_FFLR:
      can_apply = pco_instr_src_has_flr(instr, src);
      can_swap = pco_instr_src_has_flr(instr, other);
      break;

   default:
      UNREACHABLE("");
   }

   if (can_apply || !can_swap)
      return false;

   pco_ref tmp = instr->src[src];
   instr->src[src] = instr->src[other];
   instr->src[other] = tmp;
   return true;
}

/* Place modifiers on compatible operands of commutative instructions.
 * Apply competing modifiers in definition order, as with a forward
 * walk over the modifier definitions and their consumers.
 */
static bool
prep_mod_consumers(pco_func *func, const struct prep_mod *mods)
{
   bool progress = false;

   pco_foreach_instr_in_func (instr, func) {
      if (instr->op != PCO_OP_FADD && instr->op != PCO_OP_FMUL)
         continue;

      assert(instr->num_srcs == 2);
      const struct prep_mod *match[2];
      for (unsigned s = 0; s < 2; ++s) {
         pco_ref src = instr->src[s];
         match[s] = pco_ref_is_ssa(src) && mods[src.val].order
                       ? &mods[src.val] : NULL;
      }

      if (match[0] == match[1])
         continue;

      unsigned first = 0;
      if (!match[0] || (match[1] && match[1]->order < match[0]->order))
         first = 1;
      bool swapped = prep_mod_use(instr, match[first]->op, first);
      progress |= swapped;

      unsigned second = 1 - first;
      if (match[second])
         progress |= prep_mod_use(instr, match[second]->op,
                                  swapped ? first : second);
   }

   return progress;
}

static bool pco_opt_prep_mods(pco_shader *shader, struct pco_opt_ctx *ctx)
{
   bool progress = false;

   util_dynarray_init(&ctx->mods, ctx->mem_ctx);

   pco_foreach_func_in_shader (func, shader) {
      struct prep_mod *mods = NULL;
      unsigned order = 0;

      pco_foreach_instr_in_func_safe (mod, func) {
         if (mod->op != PCO_OP_FNEG && mod->op != PCO_OP_FABS &&
             mod->op != PCO_OP_FFLR)
            continue;

         if (pco_ref_is_ssa(mod->dest[0])) {
            if (!mods)
               mods = rzalloc_array(ctx->mem_ctx, struct prep_mod,
                                    func->next_ssa);
            mods[mod->dest[0].val] =
               (struct prep_mod){ .order = ++order, .op = mod->op };
         }

         /* Rewrite the mod op to a mov. */
         pco_ref src = mod->src[0];
         switch (mod->op) {
         case PCO_OP_FNEG:
            src = pco_ref_neg(src);
            break;

         case PCO_OP_FABS:
            src = pco_ref_abs(src);
            break;

         case PCO_OP_FFLR:
            src = pco_ref_flr(src);
            break;

         default:
            UNREACHABLE("");
         }

         pco_builder b = pco_builder_create(func, pco_cursor_before_instr(mod));
         pco_instr *mov = pco_mov(&b, mod->dest[0], src);
         util_dynarray_append(&ctx->mods, mov);
         pco_instr_delete(mod);

         progress = true;
      }

      if (mods) {
         progress |= prep_mod_consumers(func, mods);
         ralloc_free(mods);
      }
   }

   return progress;
}

/**
 * \brief Lowers modifiers to hardware instructions.
 *
 * \param[in,out] shader PCO shader.
 * \param[in,out] ctx Shared optimization context.
 * \return True if any instructions were modified.
 */
static inline bool pco_opt_lower_mods(pco_shader *shader,
                                      struct pco_opt_ctx *ctx)
{
   bool progress = false;

   util_dynarray_foreach (&ctx->mods, pco_instr *, pmod) {
      pco_instr *mod = *pmod;

      pco_builder b =
         pco_builder_create(mod->parent_func, pco_cursor_before_instr(mod));

      if (mod->src[0].flr)
         pco_fadd(&b, mod->dest[0], mod->src[0], pco_nzero);
      else
         pco_mbyp(&b, mod->dest[0], mod->src[0]);

      pco_instr_delete(mod);

      progress = true;
   }

   return progress;
}

/**
 * \brief Checks if an instruction can be back-propagated.
 *
 * \param[in] to Instruction being back-propagated to.
 * \param[in] from Instruction being back-propagated from.
 * \return True if from can be back-propagated.
 */
static inline bool can_back_prop_instr(const pco_instr *to,
                                       const pco_instr *from)
{
   const struct pco_op_info *info = &pco_op_info[from->op];

   /* Ensure any op mods set in from can also be set in to. */
   u_foreach_bit64 (mod, info->mods) {
      if (pco_instr_has_mod(from, mod) && pco_instr_mod_is_set(from, mod) &&
          !pco_instr_has_mod(to, mod))
         return false;
   }

   return true;
}

/**
 * \brief Transfers any op mods that have been set.
 *
 * \param[in] to Instruction receiving the op mods.
 * \param[in] from Instruction providing the op mods.
 */
static inline void xfer_set_op_mods(pco_instr *to, const pco_instr *from)
{
   const struct pco_op_info *info = &pco_op_info[from->op];

   /* Transfer set op mods. */
   u_foreach_bit64 (mod, info->mods) {
      if (pco_instr_has_mod(from, mod) && pco_instr_mod_is_set(from, mod)) {
         assert(pco_instr_has_mod(to, mod));
         pco_instr_set_mod(to, mod, pco_instr_get_mod(from, mod));
      }
   }
}

/* Register intrinsics translate to MBYP rather than MOV so that the
 * unrestricted SSA copy passes do not propagate mutable operands. */
static bool is_skip_target(pco_instr *instr)
{
   pco_instr *prev = pco_prev_instr(instr);
   return prev && prev->op == PCO_OP_BR_SKIP_NEXT;
}

static bool is_plain_vreg_alu(pco_instr *instr)
{
   if (instr->parent_func->parent_shader->stage != MESA_SHADER_FRAGMENT ||
       instr->parent_func->parent_shader->is_internal || is_skip_target(instr))
      return false;

   switch (instr->op) {
   case PCO_OP_FADD:
   case PCO_OP_FMUL:
   case PCO_OP_FMAD:
      return pco_instr_has_plain_scalar_alu_shape(instr);
   default:
      return false;
   }
}

static bool is_plain_vreg_pck(pco_instr *instr)
{
   if (instr->parent_func->parent_shader->stage != MESA_SHADER_FRAGMENT ||
       instr->parent_func->parent_shader->is_internal || is_skip_target(instr) ||
       instr->op != PCO_OP_PCK)
      return false;

   return pco_ref_is_scalar(instr->dest[0]) &&
          pco_ref_get_bits(instr->dest[0]) == 32 &&
          pco_instr_has_default_exec(instr) &&
          (!pco_instr_has_end(instr) || !pco_instr_get_end(instr)) &&
          (!pco_instr_has_atom(instr) || !pco_instr_get_atom(instr)) &&
          (!pco_instr_has_olchk(instr) || !pco_instr_get_olchk(instr));
}

static bool is_plain_vreg_copy(pco_instr *instr)
{
   return instr->op == PCO_OP_MBYP &&
          !is_skip_target(instr) &&
          pco_instr_has_plain_scalar_alu_shape(instr) &&
          pco_ref_is_scalar(instr->dest[0]) &&
          pco_ref_get_bits(instr->dest[0]) == 32 &&
          !pco_ref_has_mods_set(instr->dest[0]) &&
          !pco_ref_has_mods_set(instr->src[0]);
}

/* Results tracked by a dependent read counter are written asynchronously by
 * the backend. */
static bool is_drc_write(pco_instr *instr)
{
   pco_foreach_instr_src (psrc, instr) {
      if (pco_ref_is_drc(*psrc))
         return true;
   }

   return false;
}

/**
 * \brief Checks if a saturate can become a modifier of its only source.
 *
 * nir_op_fsat is translated to fadd.sat x, 0. All of the float main ops go
 * through the same output saturation, so set it on the instruction writing x.
 *
 * The saturate may already write a mutable register, whose write can't be moved
 * over other instructions.
 *
 * \param[in] instr Instruction writing x.
 * \param[in] use The only use of x.
 * \return True if the saturate can be back-propagated.
 */
static bool can_fuse_sat(pco_instr *instr, const struct pco_use *use)
{
   pco_instr *sat = use->instr;

   if (instr->op != PCO_OP_FADD && instr->op != PCO_OP_FMUL &&
       instr->op != PCO_OP_FMAD)
      return false;

   if (sat->op != PCO_OP_FADD || !pco_instr_get_sat(sat) ||
       use->psrc != &sat->src[0] ||
       !pco_refs_are_equal(sat->src[1], pco_zero, true))
      return false;

   if (is_skip_target(instr) || is_skip_target(sat))
      return false;

   return pco_ref_is_ssa(sat->dest[0]) ||
          (instr->parent_block == sat->parent_block &&
           pco_next_instr(instr) == sat);
}

/**
 * \brief Tries to back-propagate an instruction.
 *
 * \param[in] uses Global list of uses.
 * \param[in] instr Instruction to try and back-propagate.
 * \return True if back-propagation was successful.
 */
static inline bool try_back_prop_instr(struct pco_use *uses, pco_instr *instr)
{
   pco_ref *pdest_to = &instr->dest[0];
   if (instr->num_dests != 1 || !pco_ref_is_ssa(*pdest_to))
      return false;

   struct pco_use *use = &uses[pdest_to->val];
   if (!use->instr)
      return false;

   /* TODO: allow propagating instructions which can have their dest/op
    * modifiers set to perform the same operations as use source modifiers.
    *
    * Make sure to check in can_back_prop_instr when implementing this.
    * We're fine for now since mov has no settable dest mods.
    */
   if (pco_ref_has_mods_set(*use->psrc))
      return false;

   if (use->instr->op != PCO_OP_MOV && !can_fuse_sat(instr, use) &&
       !((is_plain_vreg_alu(instr) || is_plain_vreg_pck(instr)) &&
         is_plain_vreg_copy(use->instr) &&
         pco_ref_is_vreg(use->instr->dest[0]) &&
         !pco_ref_has_mods_set(*pdest_to) &&
         instr->parent_block == use->instr->parent_block &&
         !pco_is_last_instr(instr) && pco_next_instr(instr) == use->instr))
      return false;

   if (!can_back_prop_instr(instr, use->instr))
      return false;

   /* Back-propagation moves the consumer's destination into the producer, so
    * the producer must execute under the same condition as the consumer.
    * Otherwise a predicated instruction in an if body would copy its exec_cnd
    * onto a producer in an earlier block, where the predicate is not set yet.
    * Equal predicate codes are not enough: the predicate must be the same
    * reaching definition, so only fuse within one block with no P0 write in
    * between.
    */
   const bool to_has_exec = pco_instr_has_exec_cnd(instr);
   const bool from_has_exec = pco_instr_has_exec_cnd(use->instr);
   if (to_has_exec != from_has_exec ||
       (to_has_exec &&
        pco_instr_get_exec_cnd(instr) != pco_instr_get_exec_cnd(use->instr)))
      return false;

   if (to_has_exec) {
      if (instr->parent_block != use->instr->parent_block)
         return false;

      for (pco_instr *between = pco_next_instr(instr);
           between && between != use->instr;
           between = pco_next_instr(between)) {
         pco_foreach_instr_dest (pdest, between) {
            if (pco_ref_is_pred(*pdest) &&
                pco_ref_get_pred(*pdest) == PCO_PRED_P0)
               return false;
         }
      }
   }

   pco_ref *pdest_from = &use->instr->dest[0];

   if (pco_ref_is_idx_reg(*pdest_from))
      return false;

   if (pco_ref_get_bits(*pdest_from) != pco_ref_get_bits(*pdest_to))
      return false;

   /* Backend writes straight into shared registers corrupt preamble values on
    * GE8320, so keep the result in a temp and let the mov write the shared.
    */
   if (pco_ref_is_reg(*pdest_from) &&
       pco_ref_get_reg_class(*pdest_from) == PCO_REG_CLASS_SHARED &&
       is_drc_write(instr))
      return false;

   if (pco_ref_is_reg(*pdest_from) &&
       pco_ref_get_reg_class(*pdest_from) == PCO_REG_CLASS_PIXOUT) {
      bool allow_pixout =
         instr->op == PCO_OP_PCK ||
         (instr->op == PCO_OP_MBYP && !is_skip_target(instr) &&
          pco_instr_has_plain_scalar_alu_shape(instr) &&
          pco_instr_get_exec_cnd(instr) == pco_instr_get_exec_cnd(use->instr));
      if (!allow_pixout || !pco_ref_is_scalar(*pdest_from) ||
          !pco_ref_is_scalar(*pdest_to) ||
          instr->parent_block != use->instr->parent_block)
         return false;

      bool has_isp_fb = false;

      pco_foreach_instr_in_func_from_rev (rev_instr, use->instr) {
         if (rev_instr == instr)
            break;

         if (rev_instr->op == PCO_OP_ALPHAF || rev_instr->op == PCO_OP_DEPTHF) {
            has_isp_fb = true;
            break;
         }

         pco_foreach_instr_dest (pdest, rev_instr) {
            if (pco_ref_is_reg(*pdest) &&
                pco_ref_get_reg_class(*pdest) == PCO_REG_CLASS_PIXOUT) {
               has_isp_fb = true;
               break;
            }
         }
         pco_foreach_instr_src (psrc, rev_instr) {
            if (pco_ref_is_reg(*psrc) &&
                pco_ref_get_reg_class(*psrc) == PCO_REG_CLASS_PIXOUT) {
               has_isp_fb = true;
               break;
            }
         }
         if (has_isp_fb)
            break;
      }

      if (has_isp_fb)
         return false;

      /* Don't move pixout regs into instructions that already use them. */
      pco_foreach_instr_src (psrc, instr) {
         if (pco_ref_is_reg(*psrc) &&
             pco_ref_get_reg_class(*psrc) == PCO_REG_CLASS_PIXOUT) {
            return false;
         }
      }
   }

   assert(pco_ref_get_bits(*pdest_from) == pco_ref_get_bits(*pdest_to));
   assert(pco_ref_get_chans(*pdest_from) == pco_ref_get_chans(*pdest_to));
   assert(!pco_ref_has_mods_set(*pdest_from) &&
          !pco_ref_has_mods_set(*pdest_to));

   /* Propagate the destination and the set op mods. */
   /* TODO: types? */
   *pdest_to = *pdest_from;
   xfer_set_op_mods(instr, use->instr);
   pco_instr_delete(use->instr);

   return true;
}

/**
 * \brief Instruction back-propagation pass.
 *
 * \param[in,out] shader PCO shader.
 * \return True if any back-propagations were performed.
 */
static inline bool pco_opt_back_prop(pco_shader *shader)
{
   bool progress = false;
   struct pco_use *uses;
   BITSET_WORD *multi_uses;

   pco_foreach_func_in_shader_rev (func, shader) {
      uses = rzalloc_array_size(NULL, sizeof(*uses), func->next_ssa);
      multi_uses = rzalloc_array_size(uses,
                                      sizeof(*multi_uses),
                                      BITSET_WORDS(func->next_ssa));

      /* A structured condition is a use we cannot replace with a MOV
       * destination. Keep the condition's definition live across this pass.
       */
      pco_foreach_ssa_if_in_func (pif, func)
         BITSET_SET(multi_uses, pif->cond.val);

      pco_foreach_instr_in_func_safe_rev (instr, func) {
         pco_foreach_instr_src_ssa (psrc, instr) {
            if (BITSET_TEST(multi_uses, psrc->val) || uses[psrc->val].instr) {
               BITSET_SET(multi_uses, psrc->val);
               uses[psrc->val].instr = NULL;
               continue;
            }

            uses[psrc->val] = (struct pco_use){
               .instr = instr,
               .psrc = psrc,
            };
         }

         progress |= try_back_prop_instr(uses, instr);
      }

      ralloc_free(uses);
   }

   return progress;
}

/**
 * \brief Checks if a source can be forward-propagated.
 *
 * \param[in] to_instr Instruction being forward-propagated to.
 * \param[in] to Source being forward-propagated to.
 * \param[in] from Source being forward-propagated from.
 * \return True if from can be forward-propagated.
 */
static inline bool can_fwd_prop_src(const pco_instr *to_instr,
                                    const pco_ref *to,
                                    const pco_ref *from)
{
   /* Check sizes. */
   if (pco_ref_get_bits(*from) != pco_ref_get_bits(*to))
      return false;

   if (pco_ref_get_chans(*from) != pco_ref_get_chans(*to))
      return false;

   /* See if the modifiers can be propagated. */
   unsigned to_src_index = to - to_instr->src;
   if (pco_ref_has_mods_set(*from)) {
      if (from->oneminus && !pco_instr_src_has_oneminus(to_instr, to_src_index))
         return false;
      if (from->clamp && !pco_instr_src_has_clamp(to_instr, to_src_index))
         return false;
      if (from->flr && !pco_instr_src_has_flr(to_instr, to_src_index))
         return false;
      if (from->abs && !pco_instr_src_has_abs(to_instr, to_src_index))
         return false;
      if (from->neg && !pco_instr_src_has_neg(to_instr, to_src_index))
         return false;
      if (from->elem && !pco_instr_src_has_elem(to_instr, to_src_index))
         return false;
   }

   /* TODO: Also need to consider whether the source can be represented in the
    * propagated instruction.
    *  Or, a legalize pass to insert movs; probably better since
    * feature/arch-agnostic.
    */

   if (pco_ref_is_reg(*from) &&
       pco_ref_get_reg_class(*from) == PCO_REG_CLASS_PIXOUT) {
      return false;
   }

   return true;
}

static bool can_forward_vreg_load(pco_instr *load, pco_instr *use)
{
   if (!is_plain_vreg_copy(load) || !pco_ref_is_vreg(load->src[0]) ||
       !is_plain_vreg_alu(use) || load->parent_block != use->parent_block)
      return false;

   /* A local register read is reusable only until its next write. Limit the
    * walk to nearby consumers and don't forward across a skip-next. */
   unsigned distance = 0;
   for (pco_instr *i = pco_next_instr(load); i != use; i = pco_next_instr(i)) {
      if (++distance > 8 || i->op == PCO_OP_BR_SKIP_NEXT)
         return false;
      pco_foreach_instr_dest (dest, i) {
         if (pco_ref_is_vreg(*dest) && dest->val == load->src[0].val)
            return false;
      }
   }
   return true;
}

/**
 * \brief Tries to forward-propagate an instruction.
 *
 * \param[in] writes Global list of writes.
 * \param[in] instr Instruction to try and forward-propagate.
 * \return True if forward-propagation was successful.
 */
static inline bool try_fwd_prop_instr(pco_instr **writes, pco_instr *instr)
{
   bool progress = false;

   pco_foreach_instr_src_ssa (psrc, instr) {
      pco_instr *parent_instr = writes[psrc->val];

      if (!parent_instr ||
          (parent_instr->op != PCO_OP_MOV &&
           !can_forward_vreg_load(parent_instr, instr)))
         continue;

      if (!can_fwd_prop_src(instr, psrc, &parent_instr->src[0]))
         continue;

      /* Propagate the source. */
      pco_ref repl = parent_instr->src[0];
      if (psrc->flr)
         repl = pco_ref_flr(repl);
      else if (psrc->abs)
         repl = pco_ref_abs(repl);

      repl.neg ^= psrc->neg;

      /* TODO: types? */
      *psrc = repl;

      if (pco_instr_has_olchk(parent_instr) &&
          pco_instr_get_olchk(parent_instr)) {
         assert(pco_instr_has_olchk(instr));
         pco_instr_set_olchk(instr, true);
      }

      progress = true;
   }

   return progress;
}

/**
 * \brief Instruction forward-propagation pass.
 *
 * \param[in,out] shader PCO shader.
 * \return True if any forward-propagations were performed.
 */
static inline bool pco_opt_fwd_prop(pco_shader *shader)
{
   bool progress = false;
   pco_instr **writes;

   pco_foreach_func_in_shader (func, shader) {
      writes = rzalloc_array_size(NULL, sizeof(*writes), func->next_ssa);

      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_dest_ssa (pdest, instr) {
            writes[pdest->val] = instr;
         }

         progress |= try_fwd_prop_instr(writes, instr);
      }

      ralloc_free(writes);
   }

   return progress;
}

/* Propagate hardware components in SSA definition order. Once a COMP
 * finds a physical source, its later users can read that component
 * directly, including another COMP which reads this result.
 */
static bool pco_opt_prop_hw_comps(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      pco_ref *replacements = NULL;
      BITSET_WORD *conditions = NULL;

      pco_foreach_instr_in_func_safe (instr, func) {
         if (replacements) {
            pco_foreach_instr_src_ssa (src, instr) {
               pco_ref repl = replacements[src->val];
               if (pco_ref_is_null(repl))
                  continue;

               if (src->flr)
                  repl = pco_ref_flr(repl);
               else if (src->abs)
                  repl = pco_ref_abs(repl);
               repl.neg ^= src->neg;
               *src = repl;
            }
         }

         if (instr->op != PCO_OP_COMP || pco_ref_is_ssa(instr->src[0]))
            continue;

         pco_ref dest = instr->dest[0];
         assert(pco_ref_is_ssa(dest));

         if (!replacements) {
            replacements = rzalloc_array(func, pco_ref, func->next_ssa);
            conditions = rzalloc_array(replacements, BITSET_WORD,
                                       BITSET_WORDS(func->next_ssa));
            pco_foreach_ssa_if_in_func (pif, func)
               BITSET_SET(conditions, pif->cond.val);
         }

         unsigned offset = pco_ref_get_imm(instr->src[1]);
         pco_ref repl = pco_ref_offset(pco_ref_chans(instr->src[0], 1), offset);
         replacements[dest.val] = repl;

         /* Keep a definition for a structured if condition. */
         if (BITSET_TEST(conditions, dest.val)) {
            pco_builder b =
               pco_builder_create(func, pco_cursor_before_instr(instr));
            pco_mov(&b, dest, repl);
         }

         pco_instr_delete(instr);
         progress = true;
      }
      ralloc_free(replacements);
   }

   return progress;
}

/**
 * \brief Performs shader optimizations.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_opt(pco_shader *shader)
{
   bool progress = false;
   struct pco_opt_ctx ctx = { .mem_ctx = ralloc_context(NULL) };

   PCO_PASS(progress, shader, pco_opt_prep_mods, &ctx);
   PCO_PASS(progress, shader, pco_opt_back_prop);
   PCO_PASS(progress, shader, pco_opt_fwd_prop);
   /* TODO: Track whether there are any comp instructions referencing hw
    * registers resulting from the previous passes, and only run
    * pco_opt_prop_hw_comps if this is the case.
    */

   PCO_PASS(progress, shader, pco_opt_prop_hw_comps);

   PCO_PASS(progress, shader, pco_opt_lower_mods, &ctx);
   ralloc_free(ctx.mem_ctx);
   return progress;
}

/**
 * \brief Checks whether an instruction has side-effects.
 *
 * \param[in] instr Instruction to check.
 * \return True if the instruction has side-effects.
 */
static inline bool instr_has_side_effects(pco_instr *instr)
{
   /* Atomic instructions. */
   if (pco_instr_has_atom(instr) && pco_instr_get_atom(instr))
      return true;

   switch (instr->op) {
   case PCO_OP_ATOMIC:
   case PCO_OP_FDSX:
   case PCO_OP_FDSY:

   /* TODO: we don't really want to mark this as having side-effects, but
    * idfwdf does smp without using the results.
    */
   case PCO_OP_SMP:

   case PCO_OP_IADD32_ATOMIC:
   case PCO_OP_XCHG_ATOMIC:
   case PCO_OP_CMPXCHG_ATOMIC:
   case PCO_OP_MIN_ATOMIC:
   case PCO_OP_MAX_ATOMIC:
   case PCO_OP_LOGICAL_ATOMIC:

   case PCO_OP_OP_ATOMIC_OFFSET:

   case PCO_OP_FLUSH_DMA:

      return true;

   default:
      break;
   }

   /* TODO:
    * - gradient
    * - conditional
    * - sample writes (+ set the destination pointer to point to the write data)
    * - others
    */
   return false;
}

/**
 * \brief Performs DCE.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_dce(pco_shader *shader)
{
   bool progress = false;
   BITSET_WORD *ssa_used;
   BITSET_WORD *vreg_used;

   pco_foreach_func_in_shader (func, shader) {
      ssa_used = rzalloc_array_size(NULL,
                                    sizeof(*ssa_used),
                                    BITSET_WORDS(func->next_ssa));

      vreg_used = rzalloc_array_size(NULL,
                                     sizeof(*vreg_used),
                                     BITSET_WORDS(func->next_vreg));

      /* Collect used SSA/vreg sources. */
      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_src_vreg_ssa (psrc, instr) {
            if (pco_ref_is_ssa(*psrc))
               BITSET_SET(ssa_used, psrc->val);
            else
               BITSET_SET(vreg_used, psrc->val);
         }
      }

      pco_foreach_vreg_ssa_if_in_func (pif, func) {
         if (pco_ref_is_ssa(pif->cond))
            BITSET_SET(ssa_used, pif->cond.val);
         else
            BITSET_SET(vreg_used, pif->cond.val);
      }

      /* Remove instructions with unused SSA/vreg destinations (if they also
       * have no side-effects).
       */
      pco_foreach_instr_in_func_safe (instr, func) {
         bool has_dce_dests = false;
         bool dests_used = false;

         pco_foreach_instr_dest_vreg_ssa (pdest, instr) {
            has_dce_dests = true;
            if (pco_ref_is_ssa(*pdest))
               dests_used |= BITSET_TEST(ssa_used, pdest->val);
            else
               dests_used |= BITSET_TEST(vreg_used, pdest->val);
         }

         if (has_dce_dests && !dests_used && !instr_has_side_effects(instr)) {
            pco_instr_delete(instr);
            progress = true;
         }
      }

      ralloc_free(vreg_used);
      ralloc_free(ssa_used);
   }

   return progress;
}

/**
 * \brief Shrinks vectors with unused components.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_shrink_vecs(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      /* Visit each use once rather than walking the rest of the function
       * for every VEC. Record reads before shortening any source list so
       * earlier producers see the same prefixes as in the original IR.
       */
      unsigned *used = rzalloc_array(func, unsigned, func->next_ssa);
      pco_foreach_instr_in_func_rev (instr, func) {
         pco_foreach_instr_src_ssa (src, instr) {
            unsigned width = pco_ref_get_chans(*src);
            if (instr->op == PCO_OP_COMP) {
               width = pco_ref_get_imm(instr->src[1]) + 1;
            } else if (pco_instr_has_rpt(instr)) {
               width = MAX2(width, pco_instr_get_rpt(instr));
            }
            used[src->val] = MAX2(used[src->val], width);
         }

         if (instr->op != PCO_OP_VEC || !pco_ref_is_ssa(instr->dest[0]))
            continue;

         pco_instr *vec = instr;
         pco_ref *pdest = &vec->dest[0];
         unsigned chans = pco_ref_get_chans(*pdest);
         unsigned src_chans_total = 0;
         pco_foreach_instr_src (psrc, vec)
            src_chans_total += pco_ref_get_chans(*psrc);
         ASSERTED bool src_sum_matches_dest = src_chans_total == chans;
         assert(src_sum_matches_dest);

         unsigned chans_used = used[pdest->val];
         assert(chans_used <= chans);

         /* Whole vec is unused or fully used, skip. DCE removes unused vecs. */
         if (chans_used == 0 || chans_used >= chans)
            continue;

         /* PCO SSA vector references denote a prefix of the defined vector.
          * Drop only complete trailing sources, never part of a source: a
          * partial source reference would not preserve the collated layout
          * expected by RA and the comp-only pass. Defer in-source truncation
          * until comp lookup, expansion and coalescing understand prefixes.
          */
         unsigned new_num_srcs = 0;
         unsigned kept_chans = 0;
         for (unsigned s = 0; s < vec->num_srcs && kept_chans < chans_used;
              s++) {
            kept_chans += pco_ref_get_chans(vec->src[s]);
            new_num_srcs++;
         }

         assert(new_num_srcs <= vec->num_srcs);
         assert(kept_chans >= chans_used);
         assert(kept_chans <= chans);

         if (kept_chans == chans)
            continue;

         vec->num_srcs = new_num_srcs;
         *pdest = pco_ref_chans(*pdest, kept_chans);
         assert(new_num_srcs > 0);
         assert(pco_ref_get_chans(*pdest) == kept_chans);

         progress = true;
      }

      ralloc_free(used);
   }

   return progress;
}

bool pco_opt_comp_only_vecs(pco_shader *shader)
{
   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      struct vec_use {
         pco_instr *vec;
         unsigned num_comps;
      } *uses = rzalloc_array(func, struct vec_use, func->next_ssa);

      /* SSA definitions precede their uses. Remember scalar-only VECs, then
       * disqualify a candidate on its first non-COMP use. Channel offsets
       * only index source slots directly when all the sources are scalar.
       */
      pco_foreach_instr_in_func (instr, func) {
         if (instr->op == PCO_OP_COMP) {
            pco_ref src = instr->src[0];
            if (pco_ref_is_ssa(src))
               uses[src.val].num_comps++;
            continue;
         }

         pco_foreach_instr_src_ssa (src, instr)
            uses[src->val].vec = NULL;

         if (instr->op != PCO_OP_VEC || !pco_ref_is_ssa(instr->dest[0]))
            continue;

         bool all_scalar = true;
         pco_foreach_instr_src (src, instr) {
            if (!pco_ref_is_scalar(*src)) {
               all_scalar = false;
               break;
            }
         }
         if (all_scalar)
            uses[instr->dest[0].val].vec = instr;
      }

      pco_foreach_instr_in_func_safe (comp, func) {
         if (comp->op != PCO_OP_COMP || !pco_ref_is_ssa(comp->src[0]))
            continue;

         const struct vec_use *use = &uses[comp->src[0].val];
         pco_instr *vec = use->vec;
         if (!vec || use->num_comps != vec->num_srcs)
            continue;

         assert(pco_ref_get_chans(vec->dest[0]) == vec->num_srcs);
         unsigned offset = pco_ref_get_imm(comp->src[1]);
         assert(offset < vec->num_srcs);
         assert(pco_ref_is_ssa(comp->dest[0]));
         pco_builder b = pco_builder_create(func, pco_cursor_before_instr(comp));
         pco_mov(&b, comp->dest[0], vec->src[offset]);
         pco_instr_delete(comp);
         progress = true;
      }

      ralloc_free(uses);
   }

   return progress;
}

/**
 * \brief Removes redundant post-RA self-copies (mbyp rX, rX).
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_dce_self_copies(pco_shader *shader)
{
   assert(!shader->is_grouped);

   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      pco_foreach_instr_in_func_safe (instr, func) {
         if (instr->op != PCO_OP_MBYP ||
             !pco_instr_has_plain_scalar_alu_shape(instr))
            continue;

         if (instr->link.prev != &instr->parent_block->instrs &&
             list_entry(instr->link.prev, pco_instr, link)->op ==
                PCO_OP_BR_SKIP_NEXT)
            continue;

         pco_ref dest = instr->dest[0];
         pco_ref src = instr->src[0];
         if (!pco_ref_is_hwreg(dest) || !pco_ref_is_hwreg(src) ||
             (dest.reg_class != PCO_REG_CLASS_TEMP &&
              dest.reg_class != PCO_REG_CLASS_VTXIN) ||
             pco_ref_has_mods_set(dest) || pco_ref_has_mods_set(src) ||
             !pco_refs_are_equal(dest, src, true))
            continue;

         pco_instr_delete(instr);
         progress = true;
      }
   }

   return progress;
}

/* Maximum hardware-encodable DITR/DITRP float count (F_UINT4_POS_WRAP: 1..16). */
#define PCO_DITR_MAX_FUSE_COUNT 16U

struct ditr_cand {
   pco_instr *instr;
   unsigned order;
   unsigned coeff_start;
   unsigned count;
};

static bool
ditr_is_fusible(const pco_instr *instr,
                unsigned num_ssas,
                unsigned max_count,
                unsigned *out_coeff_start,
                unsigned *out_count)
{
   if (instr->op != PCO_OP_DITR && instr->op != PCO_OP_DITRP)
      return false;

   const bool is_persp = instr->op == PCO_OP_DITRP;
   if (instr->num_dests != 1 || instr->num_srcs != (is_persp ? 4U : 3U))
      return false;

   if (pco_instr_get_f16(instr))
      return false;

   if (pco_instr_has_olchk(instr) && pco_instr_get_olchk(instr))
      return false;

   enum pco_exec_cnd exec_cnd = pco_instr_get_exec_cnd(instr);
   if (exec_cnd != PCO_EXEC_CND_E1_ZX && exec_cnd != PCO_EXEC_CND_EX_ZX)
      return false;

   pco_ref dest = instr->dest[0];
   if (!pco_ref_is_ssa(dest) || dest.val >= num_ssas ||
       pco_ref_has_mods_set(dest) || pco_ref_get_bits(dest) != 32)
      return false;

   pco_ref drc = instr->src[0];
   if (!pco_ref_is_drc(drc) || pco_ref_has_mods_set(drc))
      return false;

   pco_ref coeffs = instr->src[1];
   if (!pco_ref_is_hwreg(coeffs) ||
       pco_ref_get_reg_class(coeffs) != PCO_REG_CLASS_COEFF ||
       pco_ref_has_mods_set(coeffs))
      return false;

   if (is_persp) {
      pco_ref wcoeffs = instr->src[2];
      if (!pco_ref_is_hwreg(wcoeffs) ||
          pco_ref_get_reg_class(wcoeffs) != PCO_REG_CLASS_COEFF ||
          pco_ref_has_mods_set(wcoeffs))
         return false;
   }

   pco_ref count_ref = instr->src[is_persp ? 3 : 2];
   if (!pco_ref_is_imm(count_ref) || pco_ref_has_mods_set(count_ref))
      return false;

   unsigned count = pco_ref_get_imm(count_ref);
   if (count == 0 || count > max_count || pco_ref_get_chans(dest) != count)
      return false;

   unsigned coeff_start = pco_ref_get_reg_index(coeffs);
   unsigned coeff_chans = count * ROGUE_USC_COEFFICIENT_SET_SIZE;
   if ((coeff_start % ROGUE_USC_COEFFICIENT_SET_SIZE) != 0 ||
       pco_ref_get_chans(coeffs) != coeff_chans ||
       coeff_start > ROGUE_MAX_REG_OFFSET ||
       coeff_start + coeff_chans > ROGUE_MAX_REG_OFFSET + 1)
      return false;

   *out_coeff_start = coeff_start;
   *out_count = count;
   return true;
}

static bool
ditr_attrs_match(const pco_instr *a, const pco_instr *b)
{
   if (a->op != b->op ||
       pco_ref_get_drc(a->src[0]) != pco_ref_get_drc(b->src[0]) ||
       pco_instr_get_itr_mode(a) != pco_instr_get_itr_mode(b) ||
       pco_instr_get_sat(a) != pco_instr_get_sat(b) ||
       pco_instr_get_sched(a) != pco_instr_get_sched(b) ||
       pco_instr_get_exec_cnd(a) != pco_instr_get_exec_cnd(b) ||
       pco_instr_get_f16(a) != pco_instr_get_f16(b))
      return false;

   if (a->op == PCO_OP_DITRP && !pco_refs_are_equal(a->src[2], b->src[2], true))
      return false;

   return true;
}

static bool
instr_allows_ditr_window(const pco_instr *instr)
{
   if ((pco_instr_has_olchk(instr) && pco_instr_get_olchk(instr)) ||
       (pco_instr_has_end(instr) && pco_instr_get_end(instr)) ||
       (pco_instr_has_atom(instr) && pco_instr_get_atom(instr)))
      return false;

   if (pco_instr_has_exec_cnd(instr)) {
      enum pco_exec_cnd cnd = pco_instr_get_exec_cnd(instr);
      if (cnd != PCO_EXEC_CND_E1_ZX && cnd != PCO_EXEC_CND_EX_ZX)
         return false;
   }

   switch (instr->op) {
   case PCO_OP_COMP:
   case PCO_OP_VEC:
   case PCO_OP_MOV:
   case PCO_OP_MBYP:
   case PCO_OP_MOVS1:
   case PCO_OP_MOVI32:
   case PCO_OP_FADD:
   case PCO_OP_FMUL:
   case PCO_OP_FMAD:
   case PCO_OP_FNEG:
   case PCO_OP_FABS:
   case PCO_OP_FFLR:
   case PCO_OP_FRCP:
   case PCO_OP_FRSQ:
   case PCO_OP_FLOG:
   case PCO_OP_FLOGCN:
   case PCO_OP_FEXP:
   case PCO_OP_IMADD32:
   case PCO_OP_ADD64_32:
   case PCO_OP_IMADD64:
   case PCO_OP_SHIFT:
   case PCO_OP_LOGICAL:
   case PCO_OP_IBFE:
   case PCO_OP_UBFE:
   case PCO_OP_BFI:
   case PCO_OP_CBS:
   case PCO_OP_FTB:
   case PCO_OP_REV:
   case PCO_OP_SHUFFLE:
   case PCO_OP_BITSEL:
   case PCO_OP_MSK_BBYP0S1:
   case PCO_OP_BBYP0BM:
   case PCO_OP_BBYP0BM_IMM32:
   case PCO_OP_BBYP0S1:
   case PCO_OP_MSK_LSL:
   case PCO_OP_PCK:
   case PCO_OP_PCK_PROG:
   case PCO_OP_UNPCK:
   case PCO_OP_BCSEL:
   case PCO_OP_CSEL:
   case PCO_OP_BCMP:
   case PCO_OP_SCMP:
   case PCO_OP_TSTZ:
   case PCO_OP_MIN:
   case PCO_OP_MAX:
      break;

   default:
      return false;
   }

   pco_foreach_instr_dest (pdest, instr) {
      if (!pco_ref_is_ssa(*pdest) && !pco_ref_is_vreg(*pdest) &&
          !pco_ref_is_null(*pdest))
         return false;
   }

   pco_foreach_instr_src (psrc, instr) {
      if (pco_ref_is_drc(*psrc) || pco_ref_is_pred(*psrc))
         return false;
   }

   return true;
}

static int
cmp_ditr_cand_coeff(const void *pa, const void *pb)
{
   const struct ditr_cand *a = pa;
   const struct ditr_cand *b = pb;
   if (a->coeff_start != b->coeff_start)
      return a->coeff_start < b->coeff_start ? -1 : 1;
   return a->order < b->order ? -1 : (a->order > b->order ? 1 : 0);
}

static bool
fuse_ditr_chunk(pco_func *func,
                struct ditr_cand *chunk,
                unsigned chunk_len)
{
   assert(chunk_len >= 2);

   pco_instr *anchor = chunk[0].instr;
   unsigned min_order = chunk[0].order;
   unsigned total_count = 0;
   for (unsigned i = 0; i < chunk_len; ++i) {
      total_count += chunk[i].count;
      if (chunk[i].order < min_order) {
         min_order = chunk[i].order;
         anchor = chunk[i].instr;
      }
   }

   const bool is_persp = anchor->op == PCO_OP_DITRP;
   unsigned base_coeff = chunk[0].coeff_start;
   pco_ref merged_dest = pco_ref_new_ssa(func, 32, total_count);
   pco_ref merged_coeffs =
      pco_ref_hwreg_vec(base_coeff,
                        PCO_REG_CLASS_COEFF,
                        total_count * ROGUE_USC_COEFFICIENT_SET_SIZE);

   pco_builder b = pco_builder_create(func, pco_cursor_before_instr(anchor));
   pco_instr *fused = pco_instr_create(func, 1, is_persp ? 4 : 3);
   fused->op = anchor->op;
   fused->dest[0] = merged_dest;
   fused->src[0] = anchor->src[0];
   fused->src[1] = merged_coeffs;
   if (is_persp) {
      fused->src[2] = anchor->src[2];
      fused->src[3] = pco_ref_val16(total_count);
   } else {
      fused->src[2] = pco_ref_val16(total_count);
   }
   pco_instr_set_exec_cnd(fused, pco_instr_get_exec_cnd(anchor));
   pco_instr_set_itr_mode(fused, pco_instr_get_itr_mode(anchor));
   pco_instr_set_sat(fused, pco_instr_get_sat(anchor));
   pco_instr_set_sched(fused, pco_instr_get_sched(anchor));
   pco_instr_set_f16(fused, pco_instr_get_f16(anchor));
   pco_builder_insert_instr(&b, fused);

   /* Map each original SSA dest to its lane offset in merged_dest. */
   pco_builder after_b = pco_builder_create(func, pco_cursor_after_instr(fused));
   enum pco_exec_cnd exec_cnd = pco_instr_get_exec_cnd(fused);

   for (unsigned i = 0; i < chunk_len; ++i) {
      pco_ref old_dest = chunk[i].instr->dest[0];
      unsigned old_count = chunk[i].count;
      unsigned lane_off =
         (chunk[i].coeff_start - base_coeff) / ROGUE_USC_COEFFICIENT_SET_SIZE;

      if (old_count == 1) {
         pco_comp(&after_b, old_dest, merged_dest, pco_ref_val16(lane_off));
         continue;
      }

      bool has_direct_use = false;
      pco_foreach_instr_in_func (use, func) {
         if (use == chunk[i].instr)
            continue;

         if (use->op == PCO_OP_COMP &&
             pco_ref_is_ssa(use->src[0]) &&
             use->src[0].val == old_dest.val &&
             !pco_ref_has_mods_set(use->src[0])) {
            unsigned chan = pco_ref_get_imm(use->src[1]);
            assert(chan < old_count);
            use->src[0] = merged_dest;
            use->src[1] = pco_ref_val16(lane_off + chan);
            continue;
         }

         pco_foreach_instr_src_ssa (psrc, use) {
            if (psrc->val == old_dest.val) {
               has_direct_use = true;
               break;
            }
         }
      }

      if (has_direct_use) {
         pco_ref lanes[PCO_DITR_MAX_FUSE_COUNT];
         assert(old_count <= ARRAY_SIZE(lanes));
         for (unsigned k = 0; k < old_count; ++k) {
            lanes[k] = pco_ref_new_ssa32(func);
            pco_comp(&after_b,
                     lanes[k],
                     merged_dest,
                     pco_ref_val16(lane_off + k));
         }
         pco_vec(&after_b, old_dest, old_count, lanes, .exec_cnd = exec_cnd);
      }
   }

   for (unsigned i = 0; i < chunk_len; ++i)
      pco_instr_delete(chunk[i].instr);

   return true;
}

static bool
flush_ditr_window(pco_func *func,
                  struct util_dynarray *win,
                  BITSET_WORD *win_ssas,
                  unsigned num_ssas,
                  unsigned max_count)
{
   unsigned n = util_dynarray_num_elements(win, struct ditr_cand);
   if (n < 2) {
      util_dynarray_clear(win);
      memset(win_ssas, 0, BITSET_WORDS(num_ssas) * sizeof(*win_ssas));
      return false;
   }

   bool progress = false;
   struct ditr_cand *cands = win->data;
   bool *visited = rzalloc_array(NULL, bool, n);
   struct ditr_cand *bucket = ralloc_array(visited, struct ditr_cand, n);

   for (unsigned i = 0; i < n; ++i) {
      if (visited[i])
         continue;

      unsigned b_len = 0;
      for (unsigned j = i; j < n; ++j) {
         if (visited[j])
            continue;
         if (j == i || ditr_attrs_match(cands[i].instr, cands[j].instr)) {
            visited[j] = true;
            bucket[b_len++] = cands[j];
         }
      }

      if (b_len < 2)
         continue;

      qsort(bucket, b_len, sizeof(*bucket), cmp_ditr_cand_coeff);

      unsigned start = 0;
      while (start < b_len) {
         unsigned cur_end =
            bucket[start].coeff_start +
            bucket[start].count * ROGUE_USC_COEFFICIENT_SET_SIZE;
         unsigned cur_count = bucket[start].count;
         unsigned end = start + 1;

         while (end < b_len) {
            unsigned next_start = bucket[end].coeff_start;
            unsigned next_count = bucket[end].count;
            unsigned next_chans = next_count * ROGUE_USC_COEFFICIENT_SET_SIZE;
            if (next_start != cur_end ||
                cur_count + next_count > max_count ||
                cur_end + next_chans > ROGUE_MAX_REG_OFFSET + 1)
               break;

            cur_end += next_chans;
            cur_count += next_count;
            ++end;
         }

         if (end - start >= 2)
            progress |= fuse_ditr_chunk(func, &bucket[start], end - start);

         start = end;
      }
   }

   ralloc_free(visited);
   util_dynarray_clear(win);
   memset(win_ssas, 0, BITSET_WORDS(num_ssas) * sizeof(*win_ssas));
   return progress;
}

/**
 * \brief Fuses compatible DITR/DITRP instructions with contiguous coefficient
 *        ranges within the same basic block.
 *
 * Merging contiguous DITR/DITRP spans reduces both iterator instructions and
 * the per-instruction post-fence + WDF overhead (5 groups per merged op).
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_fuse_ditr(pco_shader *shader)
{
   if (shader->is_grouped || shader->is_legalized)
      return false;

   if (!(pco_ctx_perf_options(shader->ctx) & PCO_PERF_FUSE_DITRP))
      return false;

   unsigned max_count = PCO_DITR_MAX_FUSE_COUNT;
   if (shader->ctx && shader->ctx->dev_info)
      max_count = MIN2(max_count, rogue_get_temps(shader->ctx->dev_info));

   if (max_count < 2)
      return false;

   bool progress = false;

   pco_foreach_func_in_shader (func, shader) {
      unsigned num_ssas = func->next_ssa;
      if (!num_ssas)
         continue;

      BITSET_WORD *win_ssas =
         rzalloc_array(NULL, BITSET_WORD, BITSET_WORDS(num_ssas));
      struct util_dynarray win = UTIL_DYNARRAY_INIT;

      pco_foreach_block_in_func (block, func) {
         unsigned order = 0;

         pco_foreach_instr_in_block_safe (instr, block) {
            unsigned coeff_start, count;
            if (ditr_is_fusible(instr, num_ssas, max_count, &coeff_start,
                                &count)) {
               struct ditr_cand cand = {
                  .instr = instr,
                  .order = order++,
                  .coeff_start = coeff_start,
                  .count = count,
               };
               util_dynarray_append(&win, cand);
               BITSET_SET(win_ssas, instr->dest[0].val);
               continue;
            }

            if (util_dynarray_num_elements(&win, struct ditr_cand) == 0)
               continue;

            /* Standard COMP extractions from window DITR results stay inside
             * the window, while tracking their outputs so any real consumer
             * closes the window.
             */
            if (instr->op == PCO_OP_COMP &&
                pco_ref_is_ssa(instr->src[0]) &&
                instr->src[0].val < num_ssas &&
                BITSET_TEST(win_ssas, instr->src[0].val) &&
                !pco_ref_has_mods_set(instr->src[0]) &&
                pco_ref_is_ssa(instr->dest[0]) &&
                instr->dest[0].val < num_ssas) {
               BITSET_SET(win_ssas, instr->dest[0].val);
               continue;
            }

            bool uses_win_ssa = false;
            pco_foreach_instr_src_ssa (psrc, instr) {
               if (psrc->val < num_ssas && BITSET_TEST(win_ssas, psrc->val)) {
                  uses_win_ssa = true;
                  break;
               }
            }

            if (uses_win_ssa || !instr_allows_ditr_window(instr)) {
               progress |=
                  flush_ditr_window(func, &win, win_ssas, num_ssas, max_count);
            }
         }

         progress |=
            flush_ditr_window(func, &win, win_ssas, num_ssas, max_count);
      }

      util_dynarray_fini(&win);
      ralloc_free(win_ssas);
   }

   return progress;
}
