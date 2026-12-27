/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

static void
check_vreg_copies(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref reg = pco_ref_new_vreg(func);
   pco_ref other = pco_ref_new_vreg(func);
   pco_ref loaded = pco_ref_new_ssa32(func);
   pco_ref added = pco_ref_new_ssa32(func);
   pco_ref old = pco_ref_new_ssa32(func);

   pco_mbyp(&b, loaded, reg);
   pco_instr *add = pco_fadd(&b, added, loaded, pco_one);
   pco_mbyp(&b, other, added);

   pco_mbyp(&b, old, reg);
   pco_mbyp(&b, reg, pco_zero);
   pco_instr *mul = pco_fmul(&b, pco_ref_new_ssa32(func), old, pco_one);

   CHECK(pco_opt(func->parent_shader));
   CHECK(pco_refs_are_equal(add->src[0], reg, true));
   CHECK(pco_refs_are_equal(add->dest[0], other, true));
   CHECK(pco_refs_are_equal(mul->src[0], old, true));
   ralloc_free(func->parent_shader);
}

static void
check_sat_fusion(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref in = pco_ref_new_vreg(func);
   pco_ref out[4], res[6];
   for (unsigned i = 0; i < ARRAY_SIZE(out); ++i)
      out[i] = pco_ref_new_vreg(func);
   for (unsigned i = 0; i < ARRAY_SIZE(res); ++i)
      res[i] = pco_ref_new_ssa32(func);

   /* A single use is fused. */
   pco_instr *fused = pco_fmad(&b, res[0], in, in, pco_one);
   pco_fadd(&b, res[1], res[0], pco_zero, .sat = true);
   pco_mbyp(&b, out[0], res[1]);

   /* The unclamped value is still needed. */
   pco_instr *shared = pco_fmul(&b, res[2], in, in);
   pco_fadd(&b, res[3], res[2], pco_zero, .sat = true);
   pco_mbyp(&b, out[1], res[2]);
   pco_mbyp(&b, out[2], res[3]);

   /* A clamped sum is not a plain saturate. */
   pco_instr *sum = pco_fmul(&b, res[4], in, in);
   pco_fadd(&b, res[5], res[4], pco_one, .sat = true);
   pco_mbyp(&b, out[3], res[5]);

   CHECK(pco_opt(func->parent_shader));
   CHECK(pco_instr_get_sat(fused));
   CHECK(!pco_instr_get_sat(shared) && !pco_instr_get_sat(sum));

   unsigned adds = 0;
   pco_foreach_instr_in_func (instr, func)
      adds += instr->op == PCO_OP_FADD;
   CHECK(adds == 2);
   ralloc_free(func->parent_shader);
}

/* x = sat(x * x), with the previous x still being read in between. */
static void
check_sat_fusion_order(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref x = pco_ref_new_vreg(func), out = pco_ref_new_vreg(func);
   pco_ref mul = pco_ref_new_ssa32(func), sat = pco_ref_new_ssa32(func);

   pco_instr *instr = pco_fmul(&b, mul, x, x);
   pco_fadd(&b, out, x, pco_one);
   pco_fadd(&b, sat, mul, pco_zero, .sat = true);
   pco_mbyp(&b, x, sat);

   pco_opt(func->parent_shader);
   CHECK(pco_ref_is_ssa(instr->dest[0]) && !pco_instr_get_sat(instr));
   ralloc_free(func->parent_shader);
}

/* P1: DRC writes must never back-prop into a SHARED register. */
static void
check_drc_shared_back_prop(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref s_drc = pco_ref_hwreg(3, PCO_REG_CLASS_SHARED);
   pco_ref s_alu = pco_ref_hwreg(4, PCO_REG_CLASS_SHARED);
   pco_ref smp_dst = pco_ref_new_ssa32(func);
   pco_ref add_dst = pco_ref_new_ssa32(func);
   pco_ref uv = pco_ref_new_vreg(func);

   pco_instr *smp = emit_test_sample(&b, PCO_DRC_0, 0, 0, 10, 20, 1, false);
   smp->dest[0] = smp_dst;
   smp->src[2] = pco_ref_chans(uv, 2);
   pco_instr *mov_drc = pco_mov(&b, s_drc, smp_dst);

   pco_instr *add = pco_fadd(&b, add_dst, uv, pco_one);
   pco_mov(&b, s_alu, add_dst);

   CHECK(pco_opt(func->parent_shader));
   CHECK(pco_ref_is_ssa(smp->dest[0]));
   CHECK(mov_drc->op == PCO_OP_MOV && pco_refs_are_equal(mov_drc->dest[0], s_drc, true));
   CHECK(pco_refs_are_equal(add->dest[0], s_alu, true));
   ralloc_free(func->parent_shader);
}

/* P2: Non-SSA sat destination in another block must not fuse. */
static void
check_sat_fusion_cross_block(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref x = pco_ref_new_vreg(func), mul = pco_ref_new_ssa32(func);

   pco_instr *instr = pco_fmul(&b, mul, x, x);
   pco_builder b2 = add_block(func);
   pco_instr *sat = pco_fadd(&b2, x, mul, pco_zero, .sat = true);

   pco_opt(func->parent_shader);
   CHECK(pco_ref_is_ssa(instr->dest[0]) && !pco_instr_get_sat(instr));
   CHECK(sat->op == PCO_OP_FADD && pco_instr_get_sat(sat));
   ralloc_free(func->parent_shader);
}

/* A predicated saturate in another block must not move its exec_cnd onto the
 * producer, which runs before the if prologue sets the predicate.
 */
static void
check_sat_fusion_predicated_cross_block(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref x = pco_ref_new_vreg(func), mul = pco_ref_new_ssa32(func);

   pco_instr *instr = pco_fmul(&b, mul, x, x);
   pco_builder b2 = add_block(func);
   pco_ref sat_dst = pco_ref_new_ssa32(func);
   pco_instr *sat = pco_fadd(&b2, sat_dst, mul, pco_zero, .sat = true,
                             .exec_cnd = PCO_EXEC_CND_E1_Z1);
   pco_mbyp(&b2, x, sat_dst);

   pco_opt(func->parent_shader);
   CHECK(pco_ref_is_ssa(instr->dest[0]) && !pco_instr_get_sat(instr));
   CHECK(pco_instr_has_default_exec(instr));
   CHECK(sat->op == PCO_OP_FADD && pco_instr_get_sat(sat));
   ralloc_free(func->parent_shader);
}

/* A P0 write between producer and consumer changes the predicate even when
 * both use the same exec_cnd code.
 */
static void
check_sat_fusion_predicated_p0_write(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref x = pco_ref_new_vreg(func), mul = pco_ref_new_ssa32(func);
   pco_ref sat_dst = pco_ref_new_ssa32(func);

   pco_instr *instr = pco_fmul(&b, mul, x, x,
                               .exec_cnd = PCO_EXEC_CND_E1_Z1);
   pco_tstz(&b, pco_ref_null(), pco_ref_pred(PCO_PRED_P0), x,
            .tst_type_main = PCO_TST_TYPE_MAIN_U32);
   pco_instr *sat = pco_fadd(&b, sat_dst, mul, pco_zero, .sat = true,
                             .exec_cnd = PCO_EXEC_CND_E1_Z1);
   pco_mbyp(&b, x, sat_dst);

   pco_opt(func->parent_shader);
   CHECK(pco_ref_is_ssa(instr->dest[0]) && !pco_instr_get_sat(instr));
   CHECK(sat->op == PCO_OP_FADD && pco_instr_get_sat(sat));
   ralloc_free(func->parent_shader);
}

/* P3: Same SSA referenced twice in one instruction counts as multi-use. */
static void
check_multi_use_same_instr(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref a = pco_ref_new_vreg(func), b_in = pco_ref_new_vreg(func);
   pco_ref out = pco_ref_new_vreg(func);
   pco_ref m = pco_ref_new_ssa32(func), s = pco_ref_new_ssa32(func);

   pco_instr *mul = pco_fmul(&b, m, a, b_in);
   pco_instr *add = pco_fadd(&b, s, m, m);
   pco_mbyp(&b, out, s);

   pco_opt(func->parent_shader);
   CHECK(pco_ref_is_ssa(mul->dest[0]));
   CHECK(pco_refs_are_equal(add->src[0], mul->dest[0], true));
   CHECK(pco_refs_are_equal(add->src[1], mul->dest[0], true));
   ralloc_free(func->parent_shader);
}

/* P4: vreg forward-prop stops at distance > 8 and BR_SKIP_NEXT. */
static void
check_vreg_fwd_prop_limits(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref reg = pco_ref_new_vreg(func), dummy = pco_ref_new_vreg(func);
   pco_ref loaded_far = pco_ref_new_ssa32(func);
   pco_ref loaded_skip = pco_ref_new_ssa32(func);

   pco_mbyp(&b, loaded_far, reg);
   for (unsigned i = 0; i < 9; ++i)
      pco_fadd(&b, pco_ref_new_ssa32(func), dummy, pco_one);
   pco_instr *use_far = pco_fadd(&b, pco_ref_new_ssa32(func), loaded_far, pco_one);

   pco_mbyp(&b, loaded_skip, reg);
   pco_br_skip_next(&b);
   pco_instr *use_skip = pco_fadd(&b, pco_ref_new_ssa32(func), loaded_skip, pco_one);

   pco_opt(func->parent_shader);
   CHECK(pco_refs_are_equal(use_far->src[0], loaded_far, true));
   CHECK(pco_refs_are_equal(use_skip->src[0], loaded_skip, true));
   ralloc_free(func->parent_shader);
}

/* P8: Multi-use .flr modifier lowers to FADD x.flr, -0.0 when unforwardable. */
static void
check_flr_multi_use_lowering(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref x = pco_ref_new_vreg(func);
   pco_ref f = pco_ref_new_ssa32(func);
   pco_ref out0 = pco_ref_new_vreg(func), out1 = pco_ref_new_vreg(func);

   pco_fflr(&b, f, x);
   pco_fmul(&b, out0, x, f);
   pco_fadd(&b, out1, x, f);

   CHECK(pco_opt(func->parent_shader));
   unsigned flr_adds = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_FADD && instr->src[0].flr &&
          pco_refs_are_equal(instr->src[1], pco_nzero, true))
         ++flr_adds;
   }
   CHECK(flr_adds == 1);
   ralloc_free(func->parent_shader);
}

/* Post-RA self-copy DCE removes plain TEMP/VTXIN mbyp rX, rX only. */
static void
check_dce_self_copies(void)
{
   nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_ref r0 = temp(0), r1 = temp(1);

   pco_mbyp(&b, r0, r0);                  /* deleted */
   pco_mbyp(&b, r0, pco_ref_neg(r0));     /* kept: modifier */
   pco_mbyp(&b, r1, r0);                  /* kept: different reg */
   pco_mbyp(&b, r0, r0, .olchk = true);   /* kept: olchk */
   pco_br_skip_next(&b);
   pco_mbyp(&b, r0, r0);                  /* kept: skip-next target */

   CHECK(pco_dce_self_copies(func->parent_shader));
   unsigned mbyps = 0;
   pco_foreach_instr_in_func (instr, func)
      mbyps += instr->op == PCO_OP_MBYP;
   CHECK(mbyps == 4);
   CHECK(!pco_dce_self_copies(func->parent_shader));
   ralloc_free(func->parent_shader);
}

int
main(void)
{
   check_sat_fusion();
   check_sat_fusion_order();
   check_drc_shared_back_prop();
   check_sat_fusion_cross_block();
   check_sat_fusion_predicated_cross_block();
   check_sat_fusion_predicated_p0_write();
   check_multi_use_same_instr();
   check_vreg_fwd_prop_limits();
   check_flr_multi_use_lowering();
   check_dce_self_copies();

   nir_shader nir = { .info.stage = MESA_SHADER_COMPUTE };
   pco_builder b = test_builder(NULL, &nir);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   /* A component in the middle of a collated source keeps that whole source.
    * A repeat can require more channels than the source ref's nominal size.
    */
   pco_ref inputs[] = { pco_ref_chans(pco_zero, 2), pco_one, pco_zero };
   pco_ref v0 = pco_ref_new_ssa(func, 32, 4);
   pco_ref v1 = pco_ref_new_ssa(func, 32, 4);
   pco_instr *collated = pco_vec(&b, v0, ARRAY_SIZE(inputs), inputs);
   pco_instr *repeated = pco_vec(&b, v1, ARRAY_SIZE(inputs), inputs);
   pco_comp(&b, pco_ref_new_ssa32(func), v0, pco_ref_val16(0));
   pco_mov(&b, pco_ref_new_ssa(func, 32, 3), pco_ref_chans(v1, 1), .rpt = 3);

   /* A VEC writing a register is not SSA, even if its register index is v0. */
   pco_ref reg = pco_ref_hwreg_vec(v0.val, PCO_REG_CLASS_TEMP, 4);
   pco_instr *reg_vec = pco_vec(&b, reg, ARRAY_SIZE(inputs), inputs);
   pco_comp(&b, pco_ref_new_ssa32(func), v0, pco_ref_val16(0));

   CHECK(pco_shrink_vecs(shader));
   CHECK(collated->num_srcs == 1 && pco_ref_get_chans(collated->dest[0]) == 2);
   CHECK(repeated->num_srcs == 2 && pco_ref_get_chans(repeated->dest[0]) == 3);
   CHECK(reg_vec->num_srcs == 3 && pco_ref_get_chans(reg_vec->dest[0]) == 4);
   CHECK(!pco_shrink_vecs(shader));

   /* A COMP from a hardware register must not be rewritten from a VEC's
    * scalar sources just because it has the same numeric index.
    */
   pco_ref scalar_inputs[] = { pco_zero, pco_one };
   pco_ref v2 = pco_ref_new_ssa(func, 32, 2);
   reg = pco_ref_hwreg_vec(v2.val, PCO_REG_CLASS_TEMP, 2);
   pco_vec(&b, v2, ARRAY_SIZE(scalar_inputs), scalar_inputs);
   pco_instr *real = pco_comp(&b, pco_ref_new_ssa32(func), v2, pco_ref_val16(0));
   pco_instr *other = pco_comp(&b, pco_ref_new_ssa32(func), reg, pco_ref_val16(1));
   CHECK(!pco_opt_comp_only_vecs(shader));
   CHECK(real->op == PCO_OP_COMP && other->op == PCO_OP_COMP);

   /* Having two real COMPs makes v2 eligible regardless of the register
    * COMP. A vector with the right number of COMPs plus a MOV is not.
    */
   pco_ref replaced[] = { real->dest[0], pco_ref_new_ssa32(func) };
   pco_comp(&b, replaced[1], v2, pco_ref_val16(1));
   pco_ref mixed = pco_ref_new_ssa(func, 32, 2);
   pco_vec(&b, mixed, ARRAY_SIZE(scalar_inputs), scalar_inputs);
   pco_comp(&b, pco_ref_new_ssa32(func), mixed, pco_ref_val16(0));
   pco_comp(&b, pco_ref_new_ssa32(func), mixed, pco_ref_val16(1));
   pco_mov(&b, pco_ref_new_ssa(func, 32, 2), mixed);

   CHECK(pco_opt_comp_only_vecs(shader));
   unsigned seen = 0, mixed_comps = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_MOV) {
         for (unsigned i = 0; i < ARRAY_SIZE(replaced); ++i) {
            if (pco_refs_are_equal(instr->dest[0], replaced[i], false)) {
               CHECK(pco_refs_are_equal(instr->src[0], scalar_inputs[i], false));
               seen |= 1U << i;
            }
         }
      } else if (instr->op == PCO_OP_COMP &&
                 pco_refs_are_equal(instr->src[0], mixed, false)) {
         ++mixed_comps;
      }
   }
   CHECK(seen == 3 && mixed_comps == 2 && other->op == PCO_OP_COMP);
   CHECK(!pco_opt_comp_only_vecs(shader));

   ralloc_free(shader);
   check_vreg_copies();
   return EXIT_SUCCESS;
}
