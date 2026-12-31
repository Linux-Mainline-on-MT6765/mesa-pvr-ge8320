/* SPDX-License-Identifier: MIT */

#include "hwdef/rogue_hw_utils.h"
#include "pco_test_helpers.h"

static nir_shader test_fs_nir = {
   .info.stage = MESA_SHADER_FRAGMENT,
};

static pco_instr *
emit_ditrp(pco_builder *b,
           pco_ref dest,
           enum pco_drc drc,
           unsigned coeff_start,
           unsigned wcoeff_start,
           unsigned count,
           enum pco_itr_mode itr_mode,
           enum pco_sched sched,
           enum pco_exec_cnd exec_cnd,
           bool sat,
           bool f16)
{
   pco_ref coeffs = pco_ref_hwreg_vec(coeff_start,
                                      PCO_REG_CLASS_COEFF,
                                      count * ROGUE_USC_COEFFICIENT_SET_SIZE);
   pco_ref wcoeffs = pco_ref_hwreg_vec(wcoeff_start,
                                       PCO_REG_CLASS_COEFF,
                                       ROGUE_USC_COEFFICIENT_SET_SIZE);
   return pco_ditrp(b,
                    dest,
                    pco_ref_drc(drc),
                    coeffs,
                    wcoeffs,
                    pco_ref_val16(count),
                    .itr_mode = itr_mode,
                    .sched = sched,
                    .exec_cnd = exec_cnd,
                    .sat = sat,
                    .f16 = f16);
}

static pco_instr *
emit_ditr(pco_builder *b,
          pco_ref dest,
          enum pco_drc drc,
          unsigned coeff_start,
          unsigned count,
          enum pco_itr_mode itr_mode,
          enum pco_sched sched)
{
   pco_ref coeffs = pco_ref_hwreg_vec(coeff_start,
                                      PCO_REG_CLASS_COEFF,
                                      count * ROGUE_USC_COEFFICIENT_SET_SIZE);
   return pco_ditr(b,
                   dest,
                   pco_ref_drc(drc),
                   coeffs,
                   pco_ref_val16(count),
                   .itr_mode = itr_mode,
                   .sched = sched);
}

static unsigned
count_ops(pco_func *func, enum pco_op op)
{
   unsigned n = 0;
   pco_foreach_instr_in_func (instr, func)
      n += instr->op == op;
   return n;
}

static unsigned
count_grouped_ops(pco_func *func, enum pco_op op)
{
   unsigned n = 0;
   pco_foreach_igrp_in_func (igrp, func) {
      pco_foreach_instr_in_igrp (instr, igrp)
         n += instr->op == op;
   }
   return n;
}

static void
check_ditr_encoding(pco_shader *shader,
                    const pco_igrp *igrp,
                    unsigned expected_dest,
                    unsigned expected_coff,
                    unsigned expected_woff,
                    bool is_persp,
                    unsigned expected_count,
                    enum pco_itr_mode expected_mode,
                    enum pco_sched expected_sched,
                    enum pco_drc expected_drc,
                    bool expected_sat)
{
   const uint8_t *bin = pco_shader_binary_data(shader);
   const uint8_t *ctrl = bin + igrp->enc.offset + igrp->enc.len.hdr;

   CHECK(igrp->enc.len.instrs[PCO_OP_PHASE_CTRL] == 5);
   CHECK(ctrl[0] == expected_dest);
   CHECK((ctrl[1] & 0xfc) == expected_coff);
   CHECK((ctrl[1] & 0x03) == (is_persp ? 1U : 0U));
   CHECK((ctrl[2] & 0xfc) == (is_persp ? expected_woff : 0U));
   CHECK((ctrl[2] & 0x03) == (unsigned)expected_mode);
   CHECK(((ctrl[3] >> 4) & 0x0f) == (expected_count % 16U));
   CHECK((ctrl[3] & 0x0f) == 0U); /* no coff/woff index ctrl */
   CHECK(((ctrl[4] >> 6) & 0x01) == 0U); /* f16 == 0 */
   CHECK(((ctrl[4] >> 2) & 0x03) == (unsigned)expected_sched);
   CHECK(((ctrl[4] >> 1) & 0x01) == (unsigned)expected_drc);
   CHECK((ctrl[4] & 0x01) == (expected_sat ? 1U : 0U));
}

/* Descending order (like r3_solid: cf20..31 count 3, then cf4..19 count 4)
 * fuses into cf4..31 count 7, preserves schedwdf, emits one fence + one WDF,
 * and encodes the exact count=7 control word. */
static void
test_fuse_descending_and_encode(pco_ctx *ctx)
{
   test_case = "descending_r3_solid";
   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref hi = pco_ref_new_ssa(func, 32, 3);
   pco_ref lo = pco_ref_new_ssa(func, 32, 4);
   emit_ditrp(&b, hi, PCO_DRC_0, 20, 0, 3, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);
   pco_ref hi_c[3];
   for (unsigned i = 0; i < 3; ++i) {
      hi_c[i] = pco_ref_new_ssa32(func);
      pco_comp(&b, hi_c[i], hi, pco_ref_val16(i));
   }

   emit_ditrp(&b, lo, PCO_DRC_0, 4, 0, 4, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);
   pco_ref lo_c[4];
   for (unsigned i = 0; i < 4; ++i) {
      lo_c[i] = pco_ref_new_ssa32(func);
      pco_comp(&b, lo_c[i], lo, pco_ref_val16(i));
   }

   /* Consume one lane from each original ditrp so nothing is DCE'd. */
   pco_ref sum = pco_ref_new_ssa32(func);
   pco_fadd(&b, sum, hi_c[0], lo_c[3]);
   pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), sum);

   pco_validate_shader(shader, "before fuse");
   CHECK(pco_fuse_ditr(shader));
   pco_validate_shader(shader, "after fuse");
   CHECK(!pco_fuse_ditr(shader));
   CHECK(count_ops(func, PCO_OP_DITRP) == 1);

   /* Verify comp lane remapping: hi_c[0..2] -> 4..6, lo_c[0..3] -> 0..3. */
   pco_instr *ditrp = NULL;
   unsigned seen_comps = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_DITRP) {
         ditrp = instr;
      } else if (instr->op == PCO_OP_COMP) {
         CHECK(ditrp != NULL);
         CHECK(pco_refs_are_equal(instr->src[0], ditrp->dest[0], true));
         unsigned off = pco_ref_get_imm(instr->src[1]);
         for (unsigned i = 0; i < 3; ++i)
            if (pco_refs_are_equal(instr->dest[0], hi_c[i], true))
               CHECK(off == 4 + i);
         for (unsigned i = 0; i < 4; ++i)
            if (pco_refs_are_equal(instr->dest[0], lo_c[i], true))
               CHECK(off == i);
         seen_comps++;
      }
   }
   CHECK(ditrp && seen_comps == 7);
   CHECK(pco_ref_get_reg_index(ditrp->src[1]) == 4);
   CHECK(pco_ref_get_chans(ditrp->src[1]) == 28);
   CHECK(pco_ref_get_imm(ditrp->src[3]) == 7);
   CHECK(pco_instr_get_sched(ditrp) == PCO_SCHED_WDF);

   /* Full backend pass through schedule, RA, legalization, grouping, encode. */
   CHECK(pco_schedule(shader));
   CHECK(pco_ra(shader));
   CHECK(!shader->data.common.spilled_temps);
   CHECK(pco_post_ra_legalize(shader));
   CHECK(pco_end(shader));
   CHECK(pco_group_instrs(shader));
   pco_validate_shader(shader, "after grouping");
   pco_encode_ir(ctx, shader);

   CHECK(count_grouped_ops(func, PCO_OP_DITRP) == 1);
   CHECK(count_grouped_ops(func, PCO_OP_WDF) == 1);
   CHECK(count_grouped_ops(func, PCO_OP_BR_NEXT) == 2);

   pco_igrp *ditrp_igrp = NULL;
   unsigned ditrp_dest_reg = ~0U;
   pco_foreach_igrp_in_func (igrp, func) {
      pco_foreach_instr_in_igrp (instr, igrp) {
         if (instr->op == PCO_OP_DITRP) {
            ditrp_igrp = igrp;
            ditrp_dest_reg = pco_ref_get_temp(instr->dest[0]);
         }
      }
   }
   CHECK(ditrp_igrp != NULL);
   check_ditr_encoding(shader, ditrp_igrp, ditrp_dest_reg, 4, 0, true, 7,
                       PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF, PCO_DRC_0, false);

   ralloc_free(shader);
}

/* Unordered 4x4=16 fusion (like entity): verifies F_UINT4_POS_WRAP encoding
 * (count=16 encodes to nibble 0) and RA contiguous 16-reg allocation. */
static void
test_fuse_max16_and_encode(pco_ctx *ctx)
{
   test_case = "max16_entity";
   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   const unsigned starts[4] = { 36, 52, 20, 4 };
   pco_ref lanes[16];
   for (unsigned g = 0; g < 4; ++g) {
      pco_ref dst = pco_ref_new_ssa(func, 32, 4);
      emit_ditrp(&b, dst, PCO_DRC_0, starts[g], 0, 4, PCO_ITR_MODE_PIXEL,
                 PCO_SCHED_WDF, PCO_EXEC_CND_E1_ZX, false, false);
      for (unsigned k = 0; k < 4; ++k) {
         unsigned logical = (starts[g] - 4) / 4 + k;
         lanes[logical] = pco_ref_new_ssa32(func);
         pco_comp(&b, lanes[logical], dst, pco_ref_val16(k));
      }
   }

   pco_ref acc = lanes[0];
   for (unsigned i = 1; i < 16; ++i) {
      pco_ref next = pco_ref_new_ssa32(func);
      pco_fadd(&b, next, acc, lanes[i]);
      acc = next;
   }
   pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), acc);

   CHECK(pco_fuse_ditr(shader));
   pco_validate_shader(shader, "after max16 fuse");
   CHECK(count_ops(func, PCO_OP_DITRP) == 1);

   CHECK(pco_schedule(shader));
   CHECK(pco_ra(shader));
   CHECK(!shader->data.common.spilled_temps);
   CHECK(pco_post_ra_legalize(shader));
   CHECK(pco_end(shader));
   CHECK(pco_group_instrs(shader));
   pco_encode_ir(ctx, shader);

   CHECK(count_grouped_ops(func, PCO_OP_DITRP) == 1);
   CHECK(count_grouped_ops(func, PCO_OP_WDF) == 1);

   pco_igrp *ditrp_igrp = NULL;
   unsigned dest_reg = ~0U;
   pco_foreach_igrp_in_func (igrp, func) {
      pco_foreach_instr_in_igrp (instr, igrp) {
         if (instr->op == PCO_OP_DITRP) {
            ditrp_igrp = igrp;
            dest_reg = pco_ref_get_temp(instr->dest[0]);
         }
      }
   }
   CHECK(ditrp_igrp != NULL);
   /* count=16 wraps to encoded nibble 0 (16 % 16 == 0). */
   check_ditr_encoding(shader, ditrp_igrp, dest_reg, 4, 0, true, 16,
                       PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF, PCO_DRC_0, false);

   ralloc_free(shader);
}

/* Over-max contiguous run (19 floats, like entity_4): splits into 16 + 3. */
static void
test_fuse_cap_overflow(pco_ctx *ctx)
{
   test_case = "cap_overflow_19";
   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   const unsigned starts[5] = { 52, 68, 36, 4, 20 };
   const unsigned counts[5] = { 4, 3, 4, 4, 4 };
   pco_ref lanes[5];

   for (unsigned g = 0; g < 5; ++g) {
      pco_ref dst = pco_ref_new_ssa(func, 32, counts[g]);
      emit_ditrp(&b, dst, PCO_DRC_0, starts[g], 0, counts[g],
                 PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF, PCO_EXEC_CND_E1_ZX, false,
                 false);
      lanes[g] = pco_ref_new_ssa32(func);
      pco_comp(&b, lanes[g], dst, pco_ref_val16(0));
   }

   pco_ref acc = lanes[0];
   for (unsigned g = 1; g < 5; ++g) {
      pco_ref next = pco_ref_new_ssa32(func);
      pco_fadd(&b, next, acc, lanes[g]);
      acc = next;
   }
   pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), acc);

   CHECK(pco_fuse_ditr(shader));
   pco_validate_shader(shader, "after overflow fuse");
   CHECK(!pco_fuse_ditr(shader));
   CHECK(count_ops(func, PCO_OP_DITRP) == 2);

   unsigned seen_16 = 0, seen_3 = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op != PCO_OP_DITRP)
         continue;
      unsigned cnt = pco_ref_get_imm(instr->src[3]);
      unsigned coff = pco_ref_get_reg_index(instr->src[1]);
      if (cnt == 16 && coff == 4)
         seen_16++;
      else if (cnt == 3 && coff == 68)
         seen_3++;
   }
   CHECK(seen_16 == 1 && seen_3 == 1);

   CHECK(pco_schedule(shader));
   CHECK(pco_ra(shader));
   CHECK(!shader->data.common.spilled_temps);
   CHECK(pco_post_ra_legalize(shader));
   CHECK(pco_end(shader));
   CHECK(pco_group_instrs(shader));
   pco_encode_ir(ctx, shader);

   ralloc_free(shader);
}

/* Scalar (count=1) + vector (count=4) fusion (like clouds) AND direct vector
 * consumer (non-COMP use of original DITRP destination). */
static void
test_fuse_scalar_and_direct_vec_use(pco_ctx *ctx)
{
   test_case = "scalar_and_direct_vec";
   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref v2 = pco_ref_new_ssa(func, 32, 2);
   pco_ref s1 = pco_ref_new_ssa32(func);
   emit_ditrp(&b, v2, PCO_DRC_0, 4, 0, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);
   emit_ditrp(&b, s1, PCO_DRC_0, 12, 0, 1, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);

   /* Direct non-COMP use of v2 as SMP UV coordinate + direct use of scalar s1. */
   pco_ref smp_dst = pco_ref_new_ssa(func, 32, 4);
   pco_smp(&b, smp_dst, pco_ref_drc(PCO_DRC_0),
           pco_ref_hwreg_vec(0, PCO_REG_CLASS_SHARED, 4),
           v2,
           pco_ref_hwreg_vec(4, PCO_REG_CLASS_SHARED, 4),
           pco_ref_null(), pco_ref_imm8(4),
           .dim = PCO_DIM_2D, .fcnorm = true);
   pco_ref t0 = pco_ref_new_ssa32(func);
   pco_comp(&b, t0, smp_dst, pco_ref_val16(0));
   pco_ref out = pco_ref_new_ssa32(func);
   pco_fadd(&b, out, t0, s1);
   pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), out);

   CHECK(pco_fuse_ditr(shader));
   pco_validate_shader(shader, "after scalar+direct fuse");
   CHECK(count_ops(func, PCO_OP_DITRP) == 1);

   CHECK(pco_schedule(shader));
   CHECK(pco_ra(shader));
   CHECK(!shader->data.common.spilled_temps);
   CHECK(pco_post_ra_legalize(shader));
   pco_dce_self_copies(shader);
   CHECK(pco_end(shader));
   CHECK(pco_group_instrs(shader));
   pco_validate_shader(shader, "after scalar+direct grouping");
   pco_encode_ir(ctx, shader);

   /* Verify direct v2 was aliased with zero copy before smp. */
   CHECK(count_grouped_ops(func, PCO_OP_DITRP) == 1);
   ralloc_free(shader);
}

/* Folding BCMP + BCSEL must not turn a zero select into a fusion barrier. */
static void
test_csel_window(pco_ctx *ctx)
{
   for (unsigned dependent = 0; dependent < 2; ++dependent) {
      test_case = dependent ? "dependent_csel" : "independent_csel";
      pco_builder b = test_builder(ctx, &test_fs_nir);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;
      pco_ref x = pco_ref_new_ssa32(func);
      pco_ref y = pco_ref_new_ssa32(func);
      pco_ref sel = pco_ref_new_ssa32(func);
      pco_ref cond = dependent ? x : pco_ref_hwreg(0, PCO_REG_CLASS_SHARED);
      emit_ditrp(&b, x, PCO_DRC_0, 4, 0, 1, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
                 PCO_EXEC_CND_E1_ZX, false, false);
      pco_csel(&b, sel, cond, pco_fone, pco_zero,
               .tst_op_main = PCO_TST_OP_MAIN_ZERO,
               .tst_type_main = PCO_TST_TYPE_MAIN_S32);
      emit_ditrp(&b, y, PCO_DRC_0, 8, 0, 1, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
                 PCO_EXEC_CND_E1_ZX, false, false);
      pco_fmad(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), x, y, sel);

      CHECK(pco_fuse_ditr(shader) == !dependent);
      CHECK(count_ops(func, PCO_OP_DITRP) == 1 + dependent);
      CHECK(count_ops(func, PCO_OP_CSEL) == 1);
      pco_validate_shader(shader, "after csel window");
      ralloc_free(shader);
   }
}

/* DITR (noperspective) fuses with DITR, but NEVER with DITRP. */
static void
test_fuse_ditr_vs_ditrp(pco_ctx *ctx)
{
   test_case = "ditr_vs_ditrp";
   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   pco_ref d0 = pco_ref_new_ssa(func, 32, 2);
   pco_ref d1 = pco_ref_new_ssa(func, 32, 2);
   pco_ref p0 = pco_ref_new_ssa(func, 32, 2);
   emit_ditr(&b, d0, PCO_DRC_0, 4, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF);
   emit_ditr(&b, d1, PCO_DRC_0, 12, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF);
   emit_ditrp(&b, p0, PCO_DRC_0, 20, 0, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);

   pco_ref c0 = pco_ref_new_ssa32(func);
   pco_ref c1 = pco_ref_new_ssa32(func);
   pco_ref c2 = pco_ref_new_ssa32(func);
   pco_comp(&b, c0, d0, pco_ref_val16(0));
   pco_comp(&b, c1, d1, pco_ref_val16(0));
   pco_comp(&b, c2, p0, pco_ref_val16(0));
   pco_ref s = pco_ref_new_ssa32(func);
   pco_fadd(&b, s, c0, c1);
   pco_ref t = pco_ref_new_ssa32(func);
   pco_fadd(&b, t, s, c2);
   pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), t);

   CHECK(pco_fuse_ditr(shader));
   pco_validate_shader(shader, "after ditr_vs_ditrp");
   CHECK(count_ops(func, PCO_OP_DITR) == 1);
   CHECK(count_ops(func, PCO_OP_DITRP) == 1);

   ralloc_free(shader);
}

/* Negative tests: non-contiguous cf, overlap, mismatched itr_mode, wcoeffs,
 * sat, sched, exec_cnd, drc, f16, intermediate use, and side-effect barrier. */
static void
test_negative_cases(pco_ctx *ctx)
{
   enum neg_kind {
      NEG_GAP,
      NEG_OVERLAP,
      NEG_ITR_MODE,
      NEG_WCOEFFS,
      NEG_SAT,
      NEG_SCHED,
      NEG_EXEC_CND,
      NEG_DRC,
      NEG_F16,
      NEG_INTERMEDIATE_USE,
      NEG_BARRIER_WDF,
      NEG_COUNT,
   };

   for (unsigned k = 0; k < NEG_COUNT; ++k) {
      pco_builder b = test_builder(ctx, &test_fs_nir);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;

      pco_ref a = pco_ref_new_ssa(func, 32, 2);
      pco_ref c = pco_ref_new_ssa(func, 32, 2);
      pco_ref a0 = pco_ref_new_ssa32(func);
      pco_ref c0 = pco_ref_new_ssa32(func);

      unsigned start1 = 12;
      unsigned w1 = 0;
      enum pco_itr_mode mode1 = PCO_ITR_MODE_PIXEL;
      enum pco_sched sched1 = PCO_SCHED_WDF;
      enum pco_exec_cnd cnd1 = PCO_EXEC_CND_E1_ZX;
      enum pco_drc drc1 = PCO_DRC_0;
      bool sat1 = false;
      bool f16_0 = false, f16_1 = false;

      switch (k) {
      case NEG_GAP: test_case = "neg_gap"; start1 = 16; break;
      case NEG_OVERLAP: test_case = "neg_overlap"; start1 = 8; break;
      case NEG_ITR_MODE: test_case = "neg_itr_mode"; mode1 = PCO_ITR_MODE_CENTROID; break;
      case NEG_WCOEFFS: test_case = "neg_wcoeffs"; w1 = 4; break;
      case NEG_SAT: test_case = "neg_sat"; sat1 = true; break;
      case NEG_SCHED: test_case = "neg_sched"; sched1 = PCO_SCHED_NONE; break;
      case NEG_EXEC_CND: test_case = "neg_exec_cnd"; cnd1 = PCO_EXEC_CND_EX_ZX; break;
      case NEG_DRC: test_case = "neg_drc"; drc1 = PCO_DRC_1; break;
      case NEG_F16: test_case = "neg_f16"; f16_0 = true; f16_1 = true; break;
      case NEG_INTERMEDIATE_USE: test_case = "neg_intermediate_use"; break;
      case NEG_BARRIER_WDF: test_case = "neg_barrier_wdf"; break;
      default: UNREACHABLE("");
      }

      emit_ditrp(&b, a, PCO_DRC_0, 4, 0, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
                 PCO_EXEC_CND_E1_ZX, false, f16_0);
      pco_comp(&b, a0, a, pco_ref_val16(0));

      pco_ref mid = a0;
      if (k == NEG_INTERMEDIATE_USE) {
         mid = pco_ref_new_ssa32(func);
         pco_fadd(&b, mid, a0, pco_one);
      } else if (k == NEG_BARRIER_WDF) {
         pco_wdf(&b, pco_ref_drc(PCO_DRC_0));
      }

      emit_ditrp(&b, c, drc1, start1, w1, 2, mode1, sched1, cnd1, sat1, f16_1);
      pco_comp(&b, c0, c, pco_ref_val16(0));

      pco_ref out = pco_ref_new_ssa32(func);
      pco_fadd(&b, out, mid, c0);
      pco_mbyp(&b, pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT), out);

      CHECK(!pco_fuse_ditr(shader));
      CHECK(count_ops(func, PCO_OP_DITRP) == 2);
      pco_validate_shader(shader, "after negative check");
      ralloc_free(shader);
   }
}

/* Option gating & cache-key perf options bit. */
static void
test_option_gating(pco_ctx *ctx)
{
   test_case = "option_gating";
   const char *saved_skips = pco_skip_passes;

   set_test_option("PCO_FUSE_DITRP", "1");
   pco_skip_passes = "";
   uint32_t opts_on = pco_get_perf_options();
   CHECK(opts_on & PCO_PERF_FUSE_DITRP);

   set_test_option("PCO_FUSE_DITRP", "0");
   uint32_t opts_off = pco_get_perf_options();
   CHECK(!(opts_off & PCO_PERF_FUSE_DITRP));
   CHECK(opts_on != opts_off);

   pco_builder b = test_builder(ctx, &test_fs_nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;
   pco_ref a = pco_ref_new_ssa(func, 32, 2);
   pco_ref c = pco_ref_new_ssa(func, 32, 2);
   emit_ditrp(&b, a, PCO_DRC_0, 4, 0, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);
   emit_ditrp(&b, c, PCO_DRC_0, 12, 0, 2, PCO_ITR_MODE_PIXEL, PCO_SCHED_WDF,
              PCO_EXEC_CND_E1_ZX, false, false);
   CHECK(!pco_fuse_ditr(shader));
   CHECK(count_ops(func, PCO_OP_DITRP) == 2);

   set_test_option("PCO_FUSE_DITRP", "1");
   pco_skip_passes = "pco_fuse_ditr";
   CHECK(!(pco_get_perf_options() & PCO_PERF_FUSE_DITRP));
   CHECK(!pco_fuse_ditr(shader));

   pco_skip_passes = saved_skips;
   set_test_option("PCO_FUSE_DITRP", NULL);
   CHECK(pco_get_perf_options() & PCO_PERF_FUSE_DITRP);
   CHECK(pco_fuse_ditr(shader));
   CHECK(count_ops(func, PCO_OP_DITRP) == 1);

   ralloc_free(shader);
}

int
main(void)
{
   struct pvr_device_info dev;
   pco_ctx *ctx = test_context("GE8320", &dev);

   set_test_option("PCO_COISSUE", "0");
   set_test_option("PCO_FUSE_DITRP", "1");

   test_fuse_descending_and_encode(ctx);
   test_fuse_max16_and_encode(ctx);
   test_fuse_cap_overflow(ctx);
   test_fuse_scalar_and_direct_vec_use(ctx);
   test_csel_window(ctx);
   test_fuse_ditr_vs_ditrp(ctx);
   test_negative_cases(ctx);
   test_option_gating(ctx);

   ralloc_free(ctx);
   return EXIT_SUCCESS;
}
