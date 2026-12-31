/*
 * Copyright © 2024 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file pco_group_instrs.c
 *
 * \brief PCO instruction grouping pass.
 */

#include "common/pvr_device_info.h"
#include "hwdef/rogue_hw_defs.h"
#include "pco.h"
#include "pco_builder.h"
#include "pco_map.h"
#include "util/macros.h"

#include <stdbool.h>

/**
 * \brief Calculates the decode-assist value for an instruction group.
 *
 * \param[in] igrp PCO instruction group.
 * \return The decode-assist value.
 */
static inline unsigned calc_da(pco_igrp *igrp)
{
   unsigned da = igrp->enc.len.hdr;
   bool no_srcs_dests = !igrp->enc.len.lower_srcs &&
                        !igrp->enc.len.upper_srcs && !igrp->enc.len.dests;

   switch (igrp->hdr.alutype) {
   case PCO_ALUTYPE_MAIN:
   case PCO_ALUTYPE_BITWISE: {
      pco_foreach_phase_rev (p) {
         if (igrp->hdr.alutype == PCO_ALUTYPE_BITWISE || p > PCO_OP_PHASE_1)
            da += igrp->enc.len.instrs[p];
      }
      break;
   }

   case PCO_ALUTYPE_CONTROL:
      if (no_srcs_dests)
         return 0;

      da += igrp->enc.len.instrs[PCO_OP_PHASE_CTRL];
      break;

   default:
      UNREACHABLE("");
   }

   return da;
}

/**
 * \brief Calculates the lengths for an instruction group.
 *
 * \param[in,out] igrp PCO instruction group.
 * \param[in,out] offset_bytes The cumulative shader offset (in bytes).
 */
static inline void calc_lengths(pco_igrp *igrp, unsigned *offset_bytes)
{
   unsigned total_length = 0;

   igrp->enc.len.hdr = pco_igrp_hdr_bytes(igrp->variant.hdr);
   total_length += igrp->enc.len.hdr;

   igrp->enc.len.lower_srcs = pco_src_bytes(igrp->variant.lower_src);
   total_length += igrp->enc.len.lower_srcs;

   igrp->enc.len.upper_srcs = pco_src_bytes(igrp->variant.upper_src);
   total_length += igrp->enc.len.upper_srcs;

   igrp->enc.len.iss = pco_iss_bytes(igrp->variant.iss);
   total_length += igrp->enc.len.iss;

   igrp->enc.len.dests = pco_dst_bytes(igrp->variant.dest);
   total_length += igrp->enc.len.dests;

   pco_foreach_phase_in_igrp (igrp, phase) {
      switch (igrp->hdr.alutype) {
      case PCO_ALUTYPE_MAIN:
         if (phase == PCO_OP_PHASE_BACKEND) {
            igrp->enc.len.instrs[phase] =
               pco_backend_bytes(igrp->variant.instr[phase].backend);
         } else {
            igrp->enc.len.instrs[phase] =
               pco_main_bytes(igrp->variant.instr[phase].main);
         }
         break;

      case PCO_ALUTYPE_BITWISE:
         igrp->enc.len.instrs[phase] =
            pco_bitwise_bytes(igrp->variant.instr[phase].bitwise);
         break;

      case PCO_ALUTYPE_CONTROL:
         igrp->enc.len.instrs[phase] =
            pco_ctrl_bytes(igrp->variant.instr[phase].control);
         break;

      default:
         UNREACHABLE("");
      }

      total_length += igrp->enc.len.instrs[phase];
   }

   igrp->enc.len.word_padding = total_length % 2;
   total_length += igrp->enc.len.word_padding;

   igrp->enc.len.total = total_length;

   /* Set igrp header length and decode-assist. */
   igrp->hdr.length = igrp->enc.len.total / 2;
   igrp->hdr.da = calc_da(igrp);

   /* Set offset and update running offset byte count. */
   igrp->enc.offset = *offset_bytes;
   *offset_bytes += igrp->enc.len.total;
}

/**
 * \brief Calculates the alignment padding to be applied to
 *        the last instruction group in the shader.
 *
 * \param[in,out] last_igrp The last instruction group.
 * \param[in,out] offset_bytes The cumulative shader offset (in bytes).
 */
static inline void calc_align_padding(pco_igrp *last_igrp,
                                      unsigned *offset_bytes)
{
   /* We should never end up with a completely empty shader. */
   assert(last_igrp);

   unsigned total_align = last_igrp->enc.len.total % ROGUE_ICACHE_ALIGN;
   unsigned offset_align = last_igrp->enc.offset % ROGUE_ICACHE_ALIGN;

   if (total_align) {
      unsigned padding = ROGUE_ICACHE_ALIGN - total_align;
      *offset_bytes += padding;

      /* Pad the size of the last igrp. */
      last_igrp->enc.len.align_padding += padding;
      last_igrp->enc.len.total += padding;

      /* Update the last igrp header length. */
      last_igrp->hdr.length = last_igrp->enc.len.total / 2;
   }

   if (offset_align) {
      unsigned padding = ROGUE_ICACHE_ALIGN - offset_align;
      *offset_bytes += padding;

      /* Pad the size of the penultimate igrp. */
      pco_igrp *penultimate_igrp = pco_prev_igrp(last_igrp);

      /* If we only have one igrp then its offset will be zero. */
      assert(penultimate_igrp);

      penultimate_igrp->enc.len.align_padding += padding;
      penultimate_igrp->enc.len.total += padding;

      /* Update the penultimate igrp header length. */
      penultimate_igrp->hdr.length = penultimate_igrp->enc.len.total / 2;

      /* Update the offset of the last igrp. */
      last_igrp->enc.offset += padding;
   }
}

static void emit_igrp(pco_builder *b, pco_igrp *igrp, unsigned *offset_bytes)
{
   igrp->variant.hdr = pco_igrp_hdr_variant(igrp);
   igrp->variant.lower_src = pco_igrp_src_variant(igrp, false);
   igrp->variant.upper_src = pco_igrp_src_variant(igrp, true);
   igrp->variant.iss = pco_igrp_iss_variant(igrp);
   igrp->variant.dest = pco_igrp_dest_variant(igrp);

   calc_lengths(igrp, offset_bytes);
   pco_builder_insert_igrp(b, igrp);
}

static unsigned coissue_temps(const pco_shader *shader)
{
   if (!(pco_ctx_perf_options(shader->ctx) & PCO_PERF_COISSUE) ||
       shader->is_internal ||
       (shader->stage != MESA_SHADER_FRAGMENT && shader->stage != MESA_SHADER_VERTEX) ||
       !shader->ctx || !shader->ctx->dev_info ||
       pvr_get_packed_bvnc(shader->ctx->dev_info) != PVR_BVNC_PACK(22, 87, 104, 18))
      return 0;

   return rogue_get_temps(shader->ctx->dev_info);
}

/* Only sources may use read-only input banks. */
static bool is_coissue_reg(pco_ref ref, unsigned num_temps, unsigned slot,
                           bool allow_banks)
{
   if (!pco_ref_is_hwreg(ref) || pco_ref_get_bits(ref) != 32 ||
       !pco_ref_is_scalar(ref) || ref.val > ROGUE_MAX_REG_OFFSET)
      return false;

   switch (ref.reg_class) {
   case PCO_REG_CLASS_TEMP:
      return ref.val < num_temps;
   case PCO_REG_CLASS_CONST:
   case PCO_REG_CLASS_SHARED:
   case PCO_REG_CLASS_VTXIN:
   case PCO_REG_CLASS_COEFF:
      /* P0 supports 3-bit banks and 11-bit indices on S0 and S2; S1 (and
       * upper-half S4/S5 checked in coissue_p1_ports()) are limited to 2-bit
       * banks and 8-bit indices. */
      return allow_banks &&
             (slot != 1 || (pco_map_reg_bank_bits(ref) <= 2 && ref.val < 256));
   default:
      return false;
   }
}

/* Both phases accept ABS on all inputs. NEG and FLR depend on the op. */
static const struct coissue_op {
   uint8_t neg, flr;
   bool allowed;
} coissue_ops[_PCO_OP_COUNT] = {
   [PCO_OP_FADD] = { 0b001, 0b001, true },
   [PCO_OP_FMUL] = { 0b001, 0b001, true },
   [PCO_OP_FMAD] = { 0b111, 0b100, true },
   [PCO_OP_MBYP] = { 0b001, 0b000, true },
};

static bool is_coissue_alu_candidate(const pco_instr *instr,
                                     unsigned num_temps)
{
   if (!instr)
      return false;

   const struct coissue_op *op = &coissue_ops[instr->op];
   if (!op->allowed || (instr->op == PCO_OP_FMAD && pco_instr_get_lp(instr)) ||
       !pco_instr_has_plain_scalar_alu_shape(instr))
      return false;

   if (!is_coissue_reg(instr->dest[0], num_temps, 0, false) ||
       pco_ref_has_mods_set(instr->dest[0]))
      return false;

   for (unsigned j = 0; j < instr->num_srcs; ++j) {
      pco_ref src = instr->src[j];
      if (!is_coissue_reg(src, num_temps, j, true) ||
          !ref_src_map_valid(src, PCO_IO_S0 + j, NULL))
         return false;
      if (src.elem || src.oneminus || src.clamp ||
          (src.neg && !(op->neg & BITFIELD_BIT(j))) ||
          (src.flr && !(op->flr & BITFIELD_BIT(j))))
         return false;
   }
   return true;
}

static bool coissue_p1_ports(const pco_instr *instr)
{
   /* Encodable bank/index bits are not an actual port grant. In particular
    * COEFF can use S2 for a singleton FMAD addend, but it cannot use S5.
    * Upper-half S4 and S5 also have at most 2 bank bits and 8 index bits. */
   for (unsigned j = 0; j < instr->num_srcs; ++j) {
      pco_ref src = instr->src[j];
      if (!ref_src_map_valid(src, PCO_IO_S3 + j, NULL))
         return false;
      if (j != 0 && src.reg_class != PCO_REG_CLASS_TEMP &&
          (pco_map_reg_bank_bits(src) > 2 || src.val >= 256))
         return false;
   }
   return true;
}

static bool coissue_reads_temp(const pco_instr *instr, unsigned temp)
{
   pco_foreach_instr_src (src, instr) {
      if (src->reg_class == PCO_REG_CLASS_TEMP && src->val == temp)
         return true;
   }
   return false;
}

/* The matcher guarantees scalar TEMP destinations and direct sources. */
static bool coissue_independent(const pco_instr *a, const pco_instr *b)
{
   return a->dest[0].val != b->dest[0].val &&
          !coissue_reads_temp(b, a->dest[0].val) &&
          !coissue_reads_temp(a, b->dest[0].val);
}

/* Try pairing two ALU candidates in either order when only one fits P1. */
static bool pair_coissue_order(pco_instr *a, pco_instr *b,
                               pco_instr **p0, pco_instr **p1)
{
   if (!coissue_independent(a, b))
      return false;

   if (coissue_p1_ports(b)) {
      *p0 = a;
      *p1 = b;
      return true;
   }

   if (coissue_p1_ports(a)) {
      *p0 = b;
      *p1 = a;
      return true;
   }

   return false;
}

/* With no adjacent pair at the head, try A/C + B/D or A/D + B/C in a
 * four-instruction window. Require two pairs rather than moving an issue
 * merely to steal an adjacent pairing opportunity. Only the instruction
 * pulled into the first pair moves across intervening instructions, so it
 * must commute with every instruction it crosses. Within each formed pair,
 * either instruction may take P0 if the other satisfies P1 port constraints.
 * Using the pair whitelist for the whole window excludes implicit state,
 * waits and side effects, as well as unencodable sources in either phase.
 */
static bool find_coissue_window(const struct list_head *pending,
                                pco_instr *window[4], unsigned wide_temps)
{
   /* The caller already checked the first two instructions. */
   const struct list_head *link = window[1]->link.next;
   for (unsigned i = 2; i < 4; ++i, link = link->next) {
      if (link == pending)
         return false;
      window[i] = list_entry(link, pco_instr, link);
      if (!is_coissue_alu_candidate(window[i], wide_temps))
         return false;
   }

   pco_instr *a = window[0], *b = window[1], *c = window[2], *d = window[3];
   pco_instr *p0, *p1, *q0, *q1;

   if (coissue_independent(b, c) &&
       pair_coissue_order(a, c, &p0, &p1) &&
       pair_coissue_order(b, d, &q0, &q1)) {
      window[0] = p0;
      window[1] = p1;
      window[2] = q0;
      window[3] = q1;
      return true;
   }

   if (coissue_independent(b, d) && coissue_independent(c, d) &&
       pair_coissue_order(a, d, &p0, &p1) &&
       pair_coissue_order(b, c, &q0, &q1)) {
      window[0] = p0;
      window[1] = p1;
      window[2] = q0;
      window[3] = q1;
      return true;
   }

   return false;
}

static void pco_set_main_phase_variant(pco_igrp *igrp, pco_instr *instr,
                                       enum pco_op_phase phase)
{
   switch (instr->op) {
   case PCO_OP_FADD: igrp->variant.instr[phase].main = pco_fadd_variant(instr); break;
   case PCO_OP_FMUL: igrp->variant.instr[phase].main = pco_fmul_variant(instr); break;
   case PCO_OP_FMAD: igrp->variant.instr[phase].main = pco_fmad_variant(instr); break;
   case PCO_OP_MBYP: igrp->variant.instr[phase].main = pco_mbyp_variant(instr); break;
   default: UNREACHABLE("Not a co-issue ALU op");
   }
}

static void pco_map_pair_phase(pco_igrp *igrp, pco_instr *instr, unsigned slot)
{
   enum pco_op_phase phase = slot ? PCO_OP_PHASE_1 : PCO_OP_PHASE_0;
   enum pco_io ft = slot ? PCO_IO_FT1 : PCO_IO_FT0;

   /* The matcher already requires default execution modifiers. */
   list_del(&instr->link);
   igrp->instrs[phase] = instr;
   instr->phase = phase;
   instr->parent_igrp = igrp;
   ralloc_steal(igrp, instr);

   for (unsigned j = 0; j < instr->num_srcs; ++j) {
      unsigned s = 3 * slot + j;
      igrp->srcs.s[s] = instr->src[j];
      instr->src[j] = pco_ref_io(PCO_IO_S0 + s);
      pco_ref_xfer_mods(&instr->src[j], &igrp->srcs.s[s], true);
   }

   igrp->iss.is[4 + slot] = pco_ref_io(ft);
   igrp->dests.w[slot] = instr->dest[0];
   instr->dest[0] = pco_ref_io(ft);

   pco_set_main_phase_variant(igrp, instr, phase);
}

static pco_igrp *emit_coissue_pair(pco_builder *b, pco_instr *first,
                                   pco_instr *second, unsigned *offset_bytes)
{
   pco_igrp *igrp = pco_igrp_create(b->func);
   igrp->hdr.oporg = PCO_OPORG_P0_P1;
   igrp->hdr.w1p = true;
   igrp->hdr.w0p = true;
   igrp->hdr.cc = pco_map_exec_cnd_to_cc(PCO_EXEC_CND_E1_ZX);
   igrp->hdr.rpt = 1;
   igrp->hdr.alutype = PCO_ALUTYPE_MAIN;
   pco_map_pair_phase(igrp, first, 0);
   pco_map_pair_phase(igrp, second, 1);
   emit_igrp(b, igrp, offset_bytes);
   return igrp;
}

static bool commute_tst_op(enum pco_tst_op_main op, enum pco_tst_op_main *out)
{
   switch (op) {
   case PCO_TST_OP_MAIN_EQUAL:
      *out = PCO_TST_OP_MAIN_EQUAL;
      return true;
   case PCO_TST_OP_MAIN_NOTEQUAL:
      *out = PCO_TST_OP_MAIN_NOTEQUAL;
      return true;
   case PCO_TST_OP_MAIN_LESS:
      *out = PCO_TST_OP_MAIN_GREATER;
      return true;
   case PCO_TST_OP_MAIN_LEQUAL:
      *out = PCO_TST_OP_MAIN_GEQUAL;
      return true;
   case PCO_TST_OP_MAIN_GREATER:
      *out = PCO_TST_OP_MAIN_LESS;
      return true;
   case PCO_TST_OP_MAIN_GEQUAL:
      *out = PCO_TST_OP_MAIN_LEQUAL;
      return true;
   default:
      return false;
   }
}

/* Match a plain scalar ALU (P0) directly feeding a BCMP/MIN/MAX (P2).
 *
 * The ALU always executes in P0 (writing ft0) and the other compare operand
 * passes through P1 (mbyp -> ft1). When the ALU feeds src[1] of MIN/MAX,
 * commuting the test (y > x ? x : y for min, y < x ? x : y for max) preserves
 * exact IEEE-754 behavior for NaN, -0.0, +0.0, and +/-Inf (both return y on
 * unordered or equal). When cmp->dest[0] != alu->dest[0], w1 also writes ft0
 * back to alu->dest[0] so any later consumer of the ALU result sees the exact
 * same register state.
 */
static bool can_coissue_alu_p2_cmp(const pco_instr *alu, const pco_instr *cmp,
                                   unsigned num_temps, bool *feeds_1_out)
{
   if (!alu || !cmp ||
       (cmp->op != PCO_OP_BCMP && cmp->op != PCO_OP_MIN &&
        cmp->op != PCO_OP_MAX) ||
       !pco_instr_has_plain_scalar_alu_shape(cmp) ||
       cmp->num_dests != 1 || cmp->num_srcs != 2)
      return false;

   if (!is_coissue_reg(cmp->dest[0], num_temps, 0, false) ||
       pco_ref_has_mods_set(cmp->dest[0]))
      return false;

   unsigned alu_dst = alu->dest[0].val;
   bool feeds_0 = pco_ref_is_hwreg(cmp->src[0]) &&
                  cmp->src[0].reg_class == PCO_REG_CLASS_TEMP &&
                  cmp->src[0].val == alu_dst;
   bool feeds_1 = pco_ref_is_hwreg(cmp->src[1]) &&
                  cmp->src[1].reg_class == PCO_REG_CLASS_TEMP &&
                  cmp->src[1].val == alu_dst;

   /* Reject if neither or both operands read alu->dest[0] (P1 would read the
    * pre-ALU register value when both inputs reference alu_dst).
    */
   if (feeds_0 == feeds_1)
      return false;

   pco_ref fed = cmp->src[feeds_1 ? 1 : 0];
   if (!pco_ref_is_scalar(fed) || pco_ref_get_bits(fed) != 32 ||
       pco_ref_has_mods_set(fed))
      return false;

   /* The non-ALU operand uses P1 MBYP on S3 (3-bit bank, 11-bit index). */
   pco_ref other = cmp->src[feeds_1 ? 0 : 1];
   if (!is_coissue_reg(other, num_temps, 0, true) ||
       !ref_src_map_valid(other, PCO_IO_S3, NULL) ||
       other.flr || other.elem || other.oneminus || other.clamp)
      return false;

   if (cmp->op == PCO_OP_BCMP) {
      enum pco_tst_op_main tst_op = pco_instr_get_tst_op_main(cmp);
      enum pco_tst_op_main unused_op;
      if (!commute_tst_op(tst_op, &unused_op))
         return false;
   }

   *feeds_1_out = feeds_1;
   return true;
}

static bool can_commute_movi32_before_alu(const pco_instr *alu,
                                          const pco_instr *mid,
                                          unsigned num_temps)
{
   if (!mid || mid->op != PCO_OP_MOVI32 ||
       !pco_instr_has_plain_scalar_alu_shape(mid) ||
       mid->num_dests != 1 || mid->num_srcs != 1 ||
       !pco_ref_is_imm(mid->src[0]))
      return false;

   if (!is_coissue_reg(mid->dest[0], num_temps, 0, false) ||
       pco_ref_has_mods_set(mid->dest[0]))
      return false;

   unsigned mid_dst = mid->dest[0].val;
   return mid_dst != alu->dest[0].val && !coissue_reads_temp(alu, mid_dst);
}

/* Record single-use BCMPs while SSA still distinguishes a dead compare
 * result from an unrelated later value in the same physical register.
 * Leave live ranges and scheduling unchanged; grouping can decline the pair.
 */
void pco_mark_cmp_selects(pco_shader *shader)
{
   if (!coissue_temps(shader))
      return;

   pco_foreach_func_in_shader (func, shader) {
      if (func->type != PCO_FUNC_TYPE_ENTRYPOINT)
         continue;

      uint8_t *uses = rzalloc_array(func, uint8_t, func->next_ssa);
      pco_foreach_instr_in_func (instr, func) {
         pco_foreach_instr_src_ssa (src, instr)
            uses[src->val] += uses[src->val] < 2;
      }
      pco_foreach_ssa_if_in_func (pif, func)
         uses[pif->cond.val] += uses[pif->cond.val] < 2;

      pco_foreach_instr_in_func (cmp, func) {
         if (cmp->op != PCO_OP_BCMP || pco_is_last_instr(cmp) ||
             !pco_ref_is_ssa(cmp->dest[0]) || uses[cmp->dest[0].val] != 1)
            continue;

         pco_instr *sel = pco_next_instr(cmp);
         cmp->cmp_select = sel->op == PCO_OP_BCSEL &&
            pco_refs_are_equal(sel->src[0], cmp->dest[0], true);
      }
      ralloc_free(uses);
   }
}

enum select_route { SEL_FT0, SEL_FT1, SEL_FTE, SEL_FT2, SEL_ROUTE_COUNT };

static const enum pco_io select_io[SEL_ROUTE_COUNT] = {
   [SEL_FT0] = PCO_IO_FT0, [SEL_FT1] = PCO_IO_FT1,
   [SEL_FTE] = PCO_IO_FTE, [SEL_FT2] = PCO_IO_FT2,
};

struct select_routes {
   pco_ref value[SEL_ROUTE_COUNT];
   pco_ref forwarded; /* A real P0 producer, not an external source. */
   enum pco_io fte_port;
   enum select_route route[4]; /* compare LHS/RHS, true/false arm */
};

static bool route_select_value(struct select_routes *routes,
                               enum select_route route, unsigned use, pco_ref ref)
{
   if (!pco_ref_is_null(routes->forwarded) &&
       ((route == SEL_FT0) != pco_refs_are_equal(routes->forwarded, ref, true)))
      return false;

   if (route == SEL_FT2) {
      if (!pco_refs_are_equal(ref, pco_zero, true) &&
          !pco_refs_are_equal(ref, pco_fone, true))
         return false;
   } else {
      enum pco_io port = route == SEL_FTE ? routes->fte_port :
                        route == SEL_FT0 ? PCO_IO_S0 : PCO_IO_S3;
      if (!ref_src_map_valid(ref, port, NULL) ||
          (route == SEL_FTE && pco_ref_has_mods_set(ref)) ||
          (port == PCO_IO_S4 && (pco_map_reg_bank_bits(ref) > 2 || ref.val >= 256)))
         return false;
   }

   if (!pco_ref_is_null(routes->value[route]) &&
       !pco_refs_are_equal(routes->value[route], ref, true))
      return false;

   routes->route[use] = route;
   routes->value[route] = ref;
   return true;
}

static bool plan_select_arms(const struct select_routes *test, pco_ref on_true,
                             pco_ref on_false, bool pack, struct select_routes *out)
{
   for (unsigned t = SEL_FT0; t <= SEL_FTE + pack; ++t) {
      for (unsigned f = SEL_FT0; f <= SEL_FTE + pack; ++f) {
         struct select_routes plan = *test;
         if (route_select_value(&plan, t, 2, on_true) &&
             route_select_value(&plan, f, 3, on_false) &&
             !pco_ref_is_null(plan.value[SEL_FT0])) {
            *out = plan;
            return true;
         }
      }
   }
   return false;
}

static bool is_select_src(pco_ref ref, unsigned num_temps)
{
   return is_coissue_reg(ref, num_temps, 0, true) && !ref.flr &&
          !ref.elem && !ref.oneminus && !ref.clamp;
}

static bool plan_cmp_select(const pco_instr *cmp, const pco_instr *sel,
                            unsigned num_temps, struct select_routes *out)
{
   if (cmp->op != PCO_OP_BCMP || !cmp->cmp_select || !sel ||
       sel->op != PCO_OP_BCSEL ||
       pco_instr_get_tst_op_main(cmp) < PCO_TST_OP_MAIN_EQUAL ||
       pco_instr_get_tst_op_main(cmp) > PCO_TST_OP_MAIN_LEQUAL ||
       pco_instr_get_exec_cnd(cmp) != pco_instr_get_exec_cnd(sel) ||
       pco_instr_get_rpt(cmp) != 1 || pco_instr_get_rpt(sel) != 1 ||
       pco_instr_get_end(cmp) || pco_instr_get_olchk(cmp) ||
       pco_instr_get_olchk(sel) || pco_instr_get_atom(cmp) ||
       pco_instr_get_atom(sel) ||
       !is_coissue_reg(cmp->dest[0], num_temps, 0, false) ||
       !pco_refs_are_equal(cmp->dest[0], sel->src[0], true) ||
       pco_refs_are_overlapping_regs(cmp->dest[0], sel->src[1]) ||
       pco_refs_are_overlapping_regs(cmp->dest[0], sel->src[2]))
      return false;

   pco_ref refs[] = { cmp->src[0], cmp->src[1], sel->src[1], sel->src[2] };
   for (unsigned i = 0; i < ARRAY_SIZE(refs); ++i) {
      if (!is_select_src(refs[i], num_temps))
         return false;
   }

   /* TST input muxes are asymmetric. Keep the original operation and
    * operand order, including for unordered floats. MOVC can reuse either
    * TST route or use PCK for one exact 0.0/1.0 arm. Try without PCK first.
    */
   for (unsigned pack = 0; pack <= 1; ++pack) {
      for (unsigned lhs = 0; lhs < 2; ++lhs) {
         for (unsigned rhs = 0; rhs < 2; ++rhs) {
            struct select_routes test = { .fte_port = PCO_IO_S2 };
            if (route_select_value(&test, lhs ? SEL_FT0 : SEL_FTE, 0, refs[0]) &&
                route_select_value(&test, rhs ? SEL_FT1 : SEL_FTE, 1, refs[1]) &&
                plan_select_arms(&test, refs[2], refs[3], pack, out))
               return true;
         }
      }
   }

   return false;
}

/* Co-issue a zero-test select with its adjacent P0 producer. The producer
 * may feed the test, either arm, or both. Preserve its register write unless
 * the select overwrites that register. A changed or overlapping input may
 * not read the old register via P1/FTE.
 */
static bool plan_alu_select(const pco_instr *alu, const pco_instr *sel,
                            unsigned num_temps, struct select_routes *out)
{
   if (!sel || (sel->op != PCO_OP_BCSEL && sel->op != PCO_OP_CSEL) ||
       (sel->op == PCO_OP_CSEL &&
        pco_instr_get_tst_op_main(sel) > PCO_TST_OP_MAIN_GEZERO) ||
       !pco_instr_has_plain_scalar_alu_shape(sel) ||
       !is_coissue_reg(sel->dest[0], num_temps, 0, false) ||
       pco_ref_has_mods_set(sel->dest[0]))
      return false;

   pco_ref forwarded = alu->dest[0];
   bool dependent = false;
   for (unsigned i = 0; i < 3; ++i) {
      if (!is_select_src(sel->src[i], num_temps))
         return false;
      if (pco_refs_are_overlapping_regs(sel->src[i], forwarded)) {
         if (!pco_refs_are_equal(sel->src[i], forwarded, true))
            return false;
         dependent = true;
      }
   }
   if (!dependent)
      return false;

   struct select_routes test = {
      .value[SEL_FT0] = forwarded,
      .forwarded = forwarded,
      .fte_port = PCO_IO_S0 + (alu->num_srcs == 3 ? 4 : alu->num_srcs),
   };
   return (route_select_value(&test, SEL_FT0, 0, sel->src[0]) ||
           route_select_value(&test, SEL_FTE, 0, sel->src[0])) &&
          (plan_select_arms(&test, sel->src[1], sel->src[2], false, out) ||
           plan_select_arms(&test, sel->src[1], sel->src[2], true, out));
}

static pco_igrp *emit_routed_select(pco_builder *b, pco_instr *cmp, pco_instr *alu,
                                   pco_instr *sel, const struct select_routes *routes,
                                   unsigned *offset_bytes)
{
   const bool ftt_on_true = cmp || sel->op == PCO_OP_CSEL;
   pco_igrp *igrp = pco_igrp_create(b->func);
   pco_map_igrp(igrp, sel);
   igrp->srcs.s[1] = pco_ref_null();
   igrp->srcs.s[3] = pco_ref_null();
   if (!pco_ref_is_null(routes->value[SEL_FTE])) {
      igrp->srcs.s[routes->fte_port - PCO_IO_S0] = routes->value[SEL_FTE];
      igrp->iss.is[0] = pco_ref_io(routes->fte_port);
   } else {
      igrp->iss.is[0] = pco_ref_null();
   }

   for (unsigned i = SEL_FT0; i <= SEL_FT1; ++i) {
      enum pco_op_phase phase = i == SEL_FT0 ? PCO_OP_PHASE_0 : PCO_OP_PHASE_1;
      pco_instr *mov = igrp->instrs[phase];
      if (alu && i == SEL_FT0) {
         ralloc_free(mov);
         pco_ref dest = igrp->dests.w[0];
         pco_map_pair_phase(igrp, alu, 0);
         if (!pco_refs_are_equal(dest, igrp->dests.w[0], true)) {
            igrp->dests.w[1] = igrp->dests.w[0];
            igrp->hdr.w1p = true;
         }
         igrp->dests.w[0] = dest;
         continue;
      }

      unsigned slot = i == SEL_FT0 ? 0 : 3;
      pco_ref value = routes->value[i];
      igrp->srcs.s[slot] = value;
      if (pco_ref_is_null(value)) {
         assert(i == SEL_FT1);
         igrp->hdr.oporg = PCO_OPORG_P0_P2;
         igrp->instrs[phase] = NULL;
         ralloc_free(mov);
      } else {
         mov->src[0] = pco_ref_io(PCO_IO_S0 + slot);
         pco_ref_xfer_mods(&mov->src[0], &igrp->srcs.s[slot], true);
         pco_set_main_phase_variant(igrp, mov, phase);
      }
   }

   pco_instr *tst = igrp->instrs[PCO_OP_PHASE_2_TST];
   igrp->iss.is[1] = pco_ref_io(select_io[routes->route[0]]);
   if (cmp) {
      tst->src[1] = pco_ref_io(PCO_IO_IS2);
      igrp->iss.is[2] = pco_ref_io(select_io[routes->route[1]]);
      pco_instr_set_tst_op_main(tst, pco_instr_get_tst_op_main(cmp));
      pco_instr_set_tst_type_main(tst, pco_instr_get_tst_type_main(cmp));
   }

   pco_ref packed = routes->value[SEL_FT2];
   if (!pco_ref_is_null(packed)) {
      pco_instr *pck = pco_pck_(b->func, pco_ref_io(PCO_IO_FT2), pco_ref_null(),
                               .pck_fmt = pco_refs_are_equal(packed, pco_zero, true)
                                             ? PCO_PCK_FMT_ZERO : PCO_PCK_FMT_ONE);
      ralloc_steal(igrp, pck);
      pck->phase = PCO_OP_PHASE_2_PCK;
      pck->parent_igrp = igrp;
      igrp->instrs[PCO_OP_PHASE_2_PCK] = pck;
      igrp->variant.instr[PCO_OP_PHASE_2_PCK].main = pco_pck_variant(pck);
      pco_instr_set_phase2end(tst, false);
   }
   igrp->variant.instr[PCO_OP_PHASE_2_TST].main = pco_tst_variant(tst);

   /* BCSEL's zero test selects the false arm on FTT. An explicit CSEL
    * or a fused comparison selects the true arm on FTT instead.
    */
   pco_instr *movc = igrp->instrs[PCO_OP_PHASE_2_MOV];
   movc->src[1] = pco_ref_io(select_io[routes->route[ftt_on_true ? 2 : 3]]);
   igrp->iss.is[4] = pco_ref_io(select_io[routes->route[ftt_on_true ? 3 : 2]]);
   if (igrp->hdr.w1p) {
      movc->dest[1] = pco_ref_io(PCO_IO_W1);
      movc->src[3] = pco_ref_io(PCO_IO_FT0);
      movc->src[4] = pco_ref_io(PCO_IO_IS5);
      igrp->iss.is[5] = pco_ref_io(PCO_IO_FT0);
      igrp->variant.instr[PCO_OP_PHASE_2_MOV].main = pco_movc_variant(movc);
   }

   if (cmp)
      pco_instr_delete(cmp);
   emit_igrp(b, igrp, offset_bytes);
   return igrp;
}

/* A TSTZ with only a predicate destination has no data result for PCK/MOVC
 * to materialize. Keep the original P0 write, execution mask and route.
 */
static void drop_unused_tstz_result(pco_igrp *igrp)
{
   assert(!igrp->hdr.w0p);
   ralloc_free(igrp->instrs[PCO_OP_PHASE_2_PCK]);
   ralloc_free(igrp->instrs[PCO_OP_PHASE_2_MOV]);
   igrp->instrs[PCO_OP_PHASE_2_PCK] = NULL;
   igrp->instrs[PCO_OP_PHASE_2_MOV] = NULL;
   igrp->srcs.s[1] = pco_ref_null();
   igrp->iss.is[0] = pco_ref_null();
   igrp->iss.is[4] = pco_ref_null();

   pco_instr *tst = igrp->instrs[PCO_OP_PHASE_2_TST];
   pco_instr_set_phase2end(tst, true);
   igrp->variant.instr[PCO_OP_PHASE_2_TST].main = pco_tst_variant(tst);
}

/* Integer equality/non-equality with literal zero needs only one TST
 * input. In the nonzero case use unsigned > 0 so sign-bit-only inputs
 * still set the predicate. Floating and modified RHS tests are untouched.
 */
static void try_pcmp_zero(pco_igrp *igrp)
{
   pco_instr *p1 = igrp->instrs[PCO_OP_PHASE_1];
   pco_instr *tst = igrp->instrs[PCO_OP_PHASE_2_TST];
   enum pco_tst_type_main type = pco_instr_get_tst_type_main(tst);
   enum pco_tst_op_main op = pco_instr_get_tst_op_main(tst);
   if (igrp->hdr.rpt != 1 || igrp->hdr.olchk || igrp->hdr.atom ||
       (type != PCO_TST_TYPE_MAIN_U32 && type != PCO_TST_TYPE_MAIN_S32) ||
       (op != PCO_TST_OP_MAIN_EQUAL && op != PCO_TST_OP_MAIN_NOTEQUAL) ||
       !pco_refs_are_equal(igrp->srcs.s[3], pco_zero, true) ||
       pco_ref_has_mods_set(p1->src[0]))
      return;

   pco_instr_set_tst_type_main(tst, PCO_TST_TYPE_MAIN_U32);
   pco_instr_set_tst_op_main(tst, op == PCO_TST_OP_MAIN_EQUAL ?
                            PCO_TST_OP_MAIN_ZERO : PCO_TST_OP_MAIN_GZERO);
   tst->src[1] = pco_ref_null();
   igrp->variant.instr[PCO_OP_PHASE_2_TST].main = pco_tst_variant(tst);
   igrp->hdr.oporg = PCO_OPORG_P0_P2;
   igrp->srcs.s[3] = pco_ref_null();
   igrp->iss.is[2] = pco_ref_null();
   igrp->instrs[PCO_OP_PHASE_1] = NULL;
   ralloc_free(p1);
}

/* MIN/MAX route the unmodified second TST input directly from S3 through
 * FTE. The same FTE is available to MOVC on either selected arm. Do not swap
 * inputs or change the test: the selected bits on ties and NaNs matter.
 */
static void try_minmax_fte(pco_igrp *igrp)
{
   pco_instr *p1 = igrp->instrs[PCO_OP_PHASE_1];
   pco_ref src = igrp->srcs.s[3];
   if (igrp->hdr.rpt != 1 || igrp->hdr.olchk || igrp->hdr.atom ||
       !pco_ref_is_hwreg(src) || !pco_ref_is_scalar(src) ||
       pco_ref_get_bits(src) != 32 || pco_ref_has_mods_set(p1->src[0]))
      return;

   assert(p1->op == PCO_OP_MBYP && pco_ref_is_null(igrp->iss.is[0]));
   const unsigned lower_before = pco_src_bytes(pco_igrp_src_variant(igrp, false));
   igrp->iss.is[0] = pco_ref_io(PCO_IO_S3);
   const unsigned lower_after = pco_src_bytes(pco_igrp_src_variant(igrp, false));

   /* The mux can extend the lower source record. Keep the existing mapping
    * if the added bytes cost more than the removed P1 instruction.
    */
   if (lower_after > lower_before +
                        pco_main_bytes(igrp->variant.instr[PCO_OP_PHASE_1].main)) {
      igrp->iss.is[0] = pco_ref_null();
      return;
   }

   igrp->hdr.oporg = PCO_OPORG_P0_P2;
   igrp->instrs[PCO_OP_PHASE_1] = NULL;
   ralloc_free(p1);
   igrp->iss.is[2] = pco_ref_io(PCO_IO_FTE);

   pco_instr *movc = igrp->instrs[PCO_OP_PHASE_2_MOV];
   if (pco_ref_get_io(movc->src[1]) == PCO_IO_FT1)
      movc->src[1] = pco_ref_io(PCO_IO_FTE);
   else
      igrp->iss.is[4] = pco_ref_io(PCO_IO_FTE);
}

static pco_igrp *emit_coissue_alu_p2_cmp(pco_builder *b, pco_instr *alu,
                                         pco_instr *cmp, bool feeds_1,
                                         unsigned *offset_bytes)
{
   const bool is_bcmp = cmp->op == PCO_OP_BCMP;
   const bool dual_write = alu->dest[0].val != cmp->dest[0].val;
   pco_igrp *igrp = pco_igrp_create(b->func);

   igrp->hdr.oporg = PCO_OPORG_P0_P1_P2;
   igrp->hdr.w1p = dual_write;
   igrp->hdr.w0p = true;
   igrp->hdr.cc = pco_map_exec_cnd_to_cc(PCO_EXEC_CND_E1_ZX);
   igrp->hdr.rpt = 1;
   igrp->hdr.alutype = PCO_ALUTYPE_MAIN;

   /* Phase 0: producer ALU -> ft0. */
   list_del(&alu->link);
   igrp->instrs[PCO_OP_PHASE_0] = alu;
   alu->phase = PCO_OP_PHASE_0;
   alu->parent_igrp = igrp;
   ralloc_steal(igrp, alu);

   for (unsigned j = 0; j < alu->num_srcs; ++j) {
      igrp->srcs.s[j] = alu->src[j];
      alu->src[j] = pco_ref_io(PCO_IO_S0 + j);
      pco_ref_xfer_mods(&alu->src[j], &igrp->srcs.s[j], true);
   }

   pco_ref alu_dest = alu->dest[0];
   alu->dest[0] = pco_ref_io(PCO_IO_FT0);
   pco_set_main_phase_variant(igrp, alu, PCO_OP_PHASE_0);

   /* Phase 1: MBYP for the other compare operand on S3 -> ft1. */
   pco_ref other = cmp->src[feeds_1 ? 0 : 1];
   pco_instr *p1 = pco_mbyp_(b->func, pco_ref_io(PCO_IO_FT1), other);
   ralloc_steal(igrp, p1);
   p1->phase = PCO_OP_PHASE_1;
   p1->parent_igrp = igrp;
   igrp->instrs[PCO_OP_PHASE_1] = p1;

   igrp->srcs.s[3] = p1->src[0];
   p1->src[0] = pco_ref_io(PCO_IO_S3);
   pco_ref_xfer_mods(&p1->src[0], &igrp->srcs.s[3], true);
   igrp->variant.instr[PCO_OP_PHASE_1].main = pco_mbyp_variant(p1);

   /* Phase 2: TST (+ PCK.ZERO for BCMP) + MOVC. */
   enum pco_tst_type_main tst_type = pco_instr_get_tst_type_main(cmp);
   enum pco_tst_op_main tst_op;
   if (is_bcmp) {
      tst_op = pco_instr_get_tst_op_main(cmp);
      if (feeds_1) {
         ASSERTED bool ok = commute_tst_op(tst_op, &tst_op);
         assert(ok);
      }
   } else if (cmp->op == PCO_OP_MIN) {
      tst_op = feeds_1 ? PCO_TST_OP_MAIN_GREATER : PCO_TST_OP_MAIN_LESS;
   } else {
      assert(cmp->op == PCO_OP_MAX);
      tst_op = feeds_1 ? PCO_TST_OP_MAIN_LESS : PCO_TST_OP_MAIN_GREATER;
   }

   pco_instr *tst = pco_tst_(b->func,
                             pco_ref_io(PCO_IO_FTT),
                             pco_ref_null(),
                             pco_ref_io(PCO_IO_IS1),
                             pco_ref_io(PCO_IO_IS2),
                             .tst_op_main = tst_op,
                             .tst_type_main = tst_type,
                             .phase2end = !is_bcmp);
   ralloc_steal(igrp, tst);
   tst->phase = PCO_OP_PHASE_2_TST;
   tst->parent_igrp = igrp;
   igrp->instrs[PCO_OP_PHASE_2_TST] = tst;
   igrp->variant.instr[PCO_OP_PHASE_2_TST].main = pco_tst_variant(tst);

   if (is_bcmp) {
      pco_instr *pck = pco_pck_(b->func,
                                pco_ref_io(PCO_IO_FT2),
                                pco_ref_null(),
                                .pck_fmt = PCO_PCK_FMT_ZERO);
      ralloc_steal(igrp, pck);
      pck->phase = PCO_OP_PHASE_2_PCK;
      pck->parent_igrp = igrp;
      igrp->instrs[PCO_OP_PHASE_2_PCK] = pck;
      igrp->variant.instr[PCO_OP_PHASE_2_PCK].main = pco_pck_variant(pck);

      /* Place pco_true in the first free FTE-reachable slot: s1 (MBYP),
       * s2 (FADD/FMUL), or s5 (FMAD, with dummy s4 = sc0).
       */
      if (alu->num_srcs == 1) {
         igrp->srcs.s[1] = pco_true;
         igrp->iss.is[0] = pco_ref_io(PCO_IO_S1);
      } else if (alu->num_srcs == 2) {
         igrp->srcs.s[2] = pco_true;
         igrp->iss.is[0] = pco_ref_io(PCO_IO_S2);
      } else {
         assert(alu->num_srcs == 3);
         igrp->srcs.s[4] = pco_zero;
         igrp->srcs.s[5] = pco_true;
         igrp->iss.is[0] = pco_ref_io(PCO_IO_S5);
      }
   }

   pco_ref movw0 = is_bcmp ? pco_ref_io(PCO_IO_FTE)
                           : pco_ref_io(feeds_1 ? PCO_IO_FT1 : PCO_IO_FT0);
   pco_ref is4 = is_bcmp ? pco_ref_io(PCO_IO_FT2)
                         : pco_ref_io(feeds_1 ? PCO_IO_FT0 : PCO_IO_FT1);

   pco_instr *movc = pco_movc_(b->func,
                               pco_ref_io(PCO_IO_W0),
                               dual_write ? pco_ref_io(PCO_IO_W1) : pco_ref_null(),
                               pco_ref_io(PCO_IO_FTT),
                               movw0,
                               pco_ref_io(PCO_IO_IS4),
                               dual_write ? pco_ref_io(PCO_IO_FT0) : pco_ref_null(),
                               dual_write ? pco_ref_io(PCO_IO_IS5) : pco_ref_null());
   ralloc_steal(igrp, movc);
   movc->phase = PCO_OP_PHASE_2_MOV;
   movc->parent_igrp = igrp;
   igrp->instrs[PCO_OP_PHASE_2_MOV] = movc;
   igrp->variant.instr[PCO_OP_PHASE_2_MOV].main = pco_movc_variant(movc);

   igrp->iss.is[1] = pco_ref_io(PCO_IO_FT0);
   igrp->iss.is[2] = pco_ref_io(PCO_IO_FT1);
   igrp->iss.is[4] = is4;
   igrp->dests.w[0] = cmp->dest[0];
   if (dual_write) {
      igrp->iss.is[5] = pco_ref_io(PCO_IO_FT0);
      igrp->dests.w[1] = alu_dest;
   }

   if (!is_bcmp)
      try_minmax_fte(igrp);
   pco_instr_delete(cmp);
   emit_igrp(b, igrp, offset_bytes);
   return igrp;
}

/**
 * \brief Groups PCO instructions into instruction groups.
 *
 * \param[in,out] shader PCO shader.
 * \return True if the pass made progress.
 */
bool pco_group_instrs(pco_shader *shader)
{
   pco_builder b;
   pco_igrp *igrp = NULL;
   unsigned offset_bytes = 0;
   unsigned wide_temps = shader->is_legalized ? coissue_temps(shader) : 0;

   assert(!shader->is_grouped);

   pco_foreach_func_in_shader (func, shader) {
      const unsigned func_temps =
         func->type == PCO_FUNC_TYPE_ENTRYPOINT ? wide_temps : 0;
      bool skip_next_pending = false;

      /* TODO: double check that *start* alignment is satisfied by
       * calc_align_padding when having multiple functions?
       */
      pco_foreach_block_in_func (block, func) {
         struct list_head pending_instrs;
         list_replace(&block->instrs, &pending_instrs);
         list_inithead(&block->instrs);
         b = pco_builder_create(func, pco_cursor_after_block(block));

         while (!list_is_empty(&pending_instrs)) {
            pco_instr *instr =
               list_first_entry(&pending_instrs, pco_instr, link);
            pco_instr *next =
               list_is_singular(&pending_instrs)
                  ? NULL
                  : list_entry(instr->link.next, pco_instr, link);

            const bool alu_head = func_temps && !skip_next_pending &&
               is_coissue_alu_candidate(instr, func_temps);
            const bool pair_candidates = alu_head && next &&
               is_coissue_alu_candidate(next, func_temps);
            pco_instr *third =
               next && next->link.next != &pending_instrs
                  ? list_entry(next->link.next, pco_instr, link)
                  : NULL;
            pco_instr *p0, *p1;
            pco_instr *window[4] = { instr, next };
            bool feeds_1 = false;
            struct select_routes select;
            if (func_temps && !skip_next_pending &&
                plan_cmp_select(instr, next, func_temps, &select)) {
               igrp = emit_routed_select(&b, instr, NULL, next, &select, &offset_bytes);
            } else if (pair_candidates && pair_coissue_order(instr, next, &p0, &p1)) {
               igrp = emit_coissue_pair(&b, p0, p1, &offset_bytes);
            } else if (pair_candidates &&
                       find_coissue_window(&pending_instrs, window, func_temps)) {
               emit_coissue_pair(&b, window[0], window[1], &offset_bytes);
               igrp = emit_coissue_pair(&b, window[2], window[3], &offset_bytes);
            } else if (alu_head && plan_alu_select(instr, next, func_temps, &select)) {
               igrp = emit_routed_select(&b, NULL, instr, next, &select, &offset_bytes);
            } else if (alu_head &&
                       can_coissue_alu_p2_cmp(instr, next, func_temps, &feeds_1)) {
               igrp = emit_coissue_alu_p2_cmp(&b, instr, next, feeds_1,
                                              &offset_bytes);
            } else if (alu_head &&
                       can_commute_movi32_before_alu(instr, next, func_temps) &&
                       can_coissue_alu_p2_cmp(instr, third, func_temps, &feeds_1)) {
               pco_igrp *imm_igrp = pco_igrp_create(func);
               pco_map_igrp(imm_igrp, next);
               emit_igrp(&b, imm_igrp, &offset_bytes);
               igrp = emit_coissue_alu_p2_cmp(&b, instr, third, feeds_1,
                                              &offset_bytes);
            } else {
               const bool fold_group = func_temps && !skip_next_pending;
               enum pco_op op = instr->op;
               skip_next_pending = (op == PCO_OP_BR_SKIP_NEXT);
               igrp = pco_igrp_create(func);
               pco_map_igrp(igrp, instr);
               if (fold_group && (op == PCO_OP_MIN || op == PCO_OP_MAX))
                  try_minmax_fte(igrp);
               if (fold_group && op == PCO_OP_TSTZ && !igrp->hdr.w0p)
                  drop_unused_tstz_result(igrp);
               if (fold_group && op == PCO_OP_PCMP)
                  try_pcmp_zero(igrp);
               emit_igrp(&b, igrp, &offset_bytes);
            }
         }
      }

      /* Ensure the final instruction group has a total size and offset
       * that are a multiple of the icache alignment.
       */
      calc_align_padding(igrp, &offset_bytes);
   }

   shader->is_grouped = true;
   return true;
}
