/* SPDX-License-Identifier: MIT */

#include "nir_builder.h"
#include "pco_test_helpers.h"
#include "util/shader_stats.h"

static unsigned
count_nir_ifs(nir_function_impl *impl)
{
   unsigned count = 0;
   foreach_list_typed (nir_cf_node, node, node, &impl->body)
      count += node->type == nir_cf_node_if;
   return count;
}

static nir_shader *
build_discard_exit_shader(unsigned alu_count, bool has_depth, bool feedback_in_if)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "discard_exit");
   nir_def *in = nir_load_preamble(&b, 2, 32, .base = 0);
   nir_def *x = nir_channel(&b, in, 0);
   nir_def *cond = nir_feq_imm(&b, nir_channel(&b, in, 1), 0.0f);

   nir_def *acc = x;
   for (unsigned i = 0; i < alu_count; ++i)
      acc = nir_fadd(&b, acc, x);

   nir_def *depth = has_depth ? x : nir_undef(&b, 1, 32);
   if (feedback_in_if) {
      nir_push_if(&b, cond);
      nir_isp_feedback_pco(&b, cond, depth);
      nir_pop_if(&b, NULL);
   } else {
      nir_isp_feedback_pco(&b, cond, depth);
   }
   nir_frag_store_pco(&b, acc, .base = 0);
   return b.shader;
}

static nir_shader *
build_discard_exit_deriv_shader(bool deriv_in_region,
                                bool deriv_after_feedback,
                                bool deriv_uses_region,
                                bool deriv_transitive)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "discard_exit_deriv");
   nir_def *in = nir_load_preamble(&b, 2, 32, .base = 0);
   nir_def *x = nir_channel(&b, in, 0);
   nir_def *cond = nir_feq_imm(&b, nir_channel(&b, in, 1), 0.0f);

   nir_def *acc = x;
   for (unsigned i = 0; i < 16; ++i)
      acc = nir_fadd(&b, acc, x);

   nir_def *deriv = NULL;
   if (deriv_in_region)
      deriv = nir_ddx(&b, acc);

   nir_isp_feedback_pco(&b, cond, nir_undef(&b, 1, 32));

   if (deriv_after_feedback) {
      nir_def *src = deriv_uses_region ? acc : x;
      if (deriv_transitive)
         src = nir_fmul(&b, src, nir_imm_float(&b, 2.0f));
      deriv = nir_ddx(&b, src);
   }

   nir_frag_store_pco(&b, deriv ? nir_fadd(&b, acc, deriv) : acc, .base = 0);
   return b.shader;
}

static void
check_discard_exit_deriv(void)
{
   pco_fs_data fs = { 0 };

   static const struct {
      const char *name;
      bool inside, after, dependent, transitive, progress;
   } cases[] = {
      { "discard_exit_deriv_in_region", true, false, true, false, false },
      { "discard_exit_deriv_after_feedback_region", false, true, true, false, false },
      { "discard_exit_deriv_after_feedback_outside", false, true, false, false, true },
      { "discard_exit_deriv_after_feedback_transitive", false, true, true, true, false },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      test_case = cases[i].name;
      nir_shader *nir = build_discard_exit_deriv_shader(
         cases[i].inside, cases[i].after, cases[i].dependent, cases[i].transitive);
      CHECK(pco_nir_opt_discard_exit(nir, &fs) == cases[i].progress);
      if (cases[i].progress)
         nir_validate_shader(nir, test_case);
      ralloc_free(nir);
   }
   test_case = NULL;
}

static pco_shader *
compile_discard_exit(pco_ctx *ctx, nir_shader *nir)
{
   pco_data data = { 0 };
   data.fs.uses.demote = true;
   data.fs.uses.discard = true;
   data.common.preamble.count = 2;

   CHECK(pco_postprocess_nir(ctx, nir, &data));
   nir_validate_shader(nir, test_case);
   pco_shader *shader = pco_trans_nir(ctx, nir, &data, nir);
   CHECK(shader);
   pco_process_ir(ctx, shader);
   pco_encode_ir(ctx, shader);
   return shader;
}

/* P6: pco_nir_opt_discard_exit positive (>=16 ALU) and negative guards. */
static void
check_discard_exit(void)
{
   pco_fs_data fs = { 0 };

   /* Positive: 16 ALU, undef depth, feedback in last block. */
   {
      test_case = "discard_exit_16_alu";
      nir_shader *nir = build_discard_exit_shader(16, false, false);
      CHECK(pco_nir_opt_discard_exit(nir, &fs));
      nir_validate_shader(nir, "after discard_exit_16_alu");

      nir_function_impl *impl = nir_shader_get_entrypoint(nir);
      CHECK(count_nir_ifs(impl) == 1);

      nir_if *nif = NULL;
      foreach_list_typed (nir_cf_node, node, node, &impl->body) {
         if (node->type == nir_cf_node_if)
            nif = nir_cf_node_as_if(node);
      }
      CHECK(nif && nif->control == nir_selection_control_dont_flatten);

      unsigned then_instrs = 0, else_alus = 0;
      nir_foreach_block_in_cf_node (blk, &nif->cf_node) {
         if (blk == nir_if_first_then_block(nif)) {
            nir_foreach_instr (instr, blk)
               ++then_instrs;
            continue;
         }
         nir_foreach_instr (instr, blk)
            else_alus += instr->type == nir_instr_type_alu;
      }
      CHECK(then_instrs == 0);
      CHECK(else_alus == 16);

      unsigned undef_phi_srcs = 0;
      nir_foreach_phi (phi, nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node))) {
         nir_foreach_phi_src (psrc, phi) {
            if (psrc->pred == nir_if_last_then_block(nif)) {
               CHECK(nir_src_is_undef(psrc->src));
               ++undef_phi_srcs;
            }
         }
      }
      CHECK(undef_phi_srcs == 1);
      ralloc_free(nir);
   }

   static const struct {
      const char *name;
      unsigned alu;
      bool depth, trailing_if;
   } rejected[] = {
      { "discard_exit_15_alu", 15, false, false },
      { "discard_exit_depth_defined", 16, true, false },
      { "discard_exit_feedback_not_last_block", 16, false, true },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(rejected); i++) {
      test_case = rejected[i].name;
      nir_shader *nir = build_discard_exit_shader(
         rejected[i].alu, rejected[i].depth, rejected[i].trailing_if);
      CHECK(!pco_nir_opt_discard_exit(nir, &fs));
      CHECK(count_nir_ifs(nir_shader_get_entrypoint(nir)) == rejected[i].trailing_if);
      ralloc_free(nir);
   }

   /* End-to-end: discard_exit undef phi compiles with no else (cndef) and
    * no redundant pixout copy after alphaf.
    */
   {
      test_case = "discard_exit_e2e_no_else";
      struct pvr_device_info dev;
      pco_ctx *ctx = test_context("ge8320", &dev);
      nir_shader *nir = build_discard_exit_shader(16, false, false);
      pco_shader *shader = compile_discard_exit(ctx, nir);

      unsigned cndefs = 0, alphafs = 0, pixout_writes = 0;
      pco_foreach_igrp_in_func (igrp, pco_entrypoint(shader)) {
         pco_foreach_instr_in_igrp (instr, igrp) {
            cndefs += instr->op == PCO_OP_CNDEF;
            alphafs += instr->op == PCO_OP_ALPHAF;
         }
         for (unsigned w = 0; w < ARRAY_SIZE(igrp->dests.w); ++w) {
            if (pco_ref_is_reg(igrp->dests.w[w]) &&
                pco_ref_get_reg_class(igrp->dests.w[w]) == PCO_REG_CLASS_PIXOUT)
               ++pixout_writes;
         }
      }
      CHECK(cndefs == 0);
      CHECK(alphafs == 1);
      CHECK(pixout_writes == 1);
      ralloc_free(nir);
      ralloc_free(ctx);
   }

   /* Guard: loop-header undef phi must still lower its preheader undef to 0
    * so PCO's linear live ranges remain valid.
    */
   {
      test_case = "loop_header_undef_phi_lowered";
      struct pvr_device_info dev;
      pco_ctx *ctx = test_context("ge8320", &dev);
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                     pco_nir_options(),
                                                     "loop_undef_phi");
      nir_def *lim = nir_load_preamble(&b, 1, 32, .base = 0);
      nir_def *zero_i = nir_imm_int(&b, 0);
      nir_def *undef = nir_undef(&b, 1, 32);
      nir_block *preheader = nir_cursor_current_block(b.cursor);

      nir_loop *loop = nir_push_loop(&b);
      nir_block *header = nir_loop_first_block(loop);
      nir_phi_instr *i_phi = nir_phi_instr_create(b.shader);
      nir_def_init(&i_phi->instr, &i_phi->def, 1, 32);
      nir_phi_instr *v_phi = nir_phi_instr_create(b.shader);
      nir_def_init(&v_phi->instr, &v_phi->def, 1, 32);

      nir_def *done = nir_ige(&b, &i_phi->def, lim);
      nir_push_if(&b, done);
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);

      nir_def *next_i = nir_iadd_imm(&b, &i_phi->def, 1);
      nir_def *next_v = nir_fadd_imm(&b, &v_phi->def, 1.0f);
      nir_block *latch = nir_cursor_current_block(b.cursor);
      nir_pop_loop(&b, loop);

      nir_phi_instr_add_src(i_phi, preheader, zero_i);
      nir_phi_instr_add_src(i_phi, latch, next_i);
      nir_phi_instr_add_src(v_phi, preheader, undef);
      nir_phi_instr_add_src(v_phi, latch, next_v);
      b.cursor = nir_before_block(header);
      nir_builder_instr_insert(&b, &i_phi->instr);
      nir_builder_instr_insert(&b, &v_phi->instr);

      b.cursor = nir_after_cf_node(&loop->cf_node);
      nir_frag_store_pco(&b, &v_phi->def, .base = 0);
      nir_validate_shader(b.shader, "before loop_header_undef_phi");

      pco_data data = { 0 };
      data.common.preamble.count = 1;
      CHECK(pco_postprocess_nir(ctx, b.shader, &data));
      pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
      CHECK(shader);
      pco_process_ir(ctx, shader);
      pco_encode_ir(ctx, shader);
      ralloc_free(b.shader);
      ralloc_free(ctx);
   }
   test_case = NULL;
}

/* P7: trans_conv f2f16_rtne vs f2f16_rtz -> PCO_OP_PCK .roundzero false/true. */
static void
check_trans_conv_f2f16(pco_ctx *ctx, nir_op op, bool expect_rtz)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "conv_f2f16");
   nir_def *x = nir_load_preamble(&b, 1, 32, .base = 0);
   nir_def *h;
   switch (op) {
   case nir_op_f2f16_rtne: h = nir_f2f16_rtne(&b, x); break;
   case nir_op_f2f16_rtz:  h = nir_f2f16_rtz(&b, x);  break;
   case nir_op_f2f16:      h = nir_f2f16(&b, x);      break;
   default: UNREACHABLE("unexpected op");
   }
   nir_frag_store_pco(&b, nir_u2u32(&b, h), .base = 0);

   nir_index_ssa_defs(nir_shader_get_entrypoint(b.shader));
   pco_data data = { 0 };
   data.common.preamble.count = 1;

   pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
   CHECK(shader);

   unsigned pcks = 0;
   pco_foreach_instr_in_func (instr, pco_entrypoint(shader)) {
      if (instr->op != PCO_OP_PCK)
         continue;
      CHECK(pco_instr_get_pck_fmt(instr) == PCO_PCK_FMT_F16F16);
      CHECK(pco_instr_get_roundzero(instr) == expect_rtz);
      ++pcks;
   }
   CHECK(pcks == 1);
   ralloc_free(b.shader);
}

static void
check_zero_select(pco_ctx *ctx, bool equal)
{
   test_case = equal ? "select if zero" : "select if nonzero";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(), "%s", test_case);
   nir_def *x = nir_load_preamble(&b, 1, 32, .base = 0);
   nir_def *a = nir_load_preamble(&b, 1, 32, .base = 1);
   nir_def *c = nir_load_preamble(&b, 1, 32, .base = 2);
   nir_def *cond = equal ? nir_ieq_imm(&b, x, 0) : nir_ine_imm(&b, x, 0);
   nir_frag_store_pco(&b, nir_bcsel(&b, cond, a, c), .base = 0);

   pco_data data = { 0 };
   data.common.preamble.count = 3;
   CHECK(pco_postprocess_nir(ctx, b.shader, &data));
   pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
   CHECK(shader);
   unsigned selects = 0;
   pco_foreach_instr_in_func (instr, pco_entrypoint(shader)) {
      CHECK(instr->op != PCO_OP_BCMP);
      if (instr->op != PCO_OP_CSEL)
         continue;
      CHECK(pco_instr_get_tst_op_main(instr) == PCO_TST_OP_MAIN_ZERO);
      CHECK(pco_instr_get_tst_type_main(instr) == PCO_TST_TYPE_MAIN_S32);
      CHECK(instr->src[0].val == x->index);
      CHECK(instr->src[1].val == (equal ? a : c)->index);
      CHECK(instr->src[2].val == (equal ? c : a)->index);
      selects++;
   }
   CHECK(selects == 1);
   ralloc_free(b.shader);
}

static void
check_bit_select(pco_ctx *ctx)
{
   test_case = "contiguous AND masks and copysign";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(), "%s", test_case);
   nir_def *x = nir_load_preamble(&b, 1, 32, .base = 0);
   nir_def *y = nir_load_preamble(&b, 1, 32, .base = 1);
   nir_def *low = nir_iand_imm(&b, x, 0x3fff);
   nir_def *high = nir_iand(&b, nir_imm_int(&b, 0xf0000000), y);
   nir_frag_store_pco(&b, nir_fcopysign_pco(&b, low, high), .base = 0);
   nir_index_ssa_defs(nir_shader_get_entrypoint(b.shader));
   pco_data data = { 0 };
   data.common.preamble.count = 2;
   pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
   CHECK(shader);
   pco_process_ir(ctx, shader);
   pco_encode_ir(ctx, shader);

   const unsigned offsets[] = { 0, 28, 0 }, widths[] = { 14, 4, 31 };
   unsigned masks = 0;
   pco_foreach_igrp_in_func (group, pco_entrypoint(shader)) {
      const pco_instr *instr = group->instrs[PCO_OP_PHASE_0];
      if (!instr)
         continue;
      CHECK(instr->op != PCO_OP_BBYP0BM_IMM32);
      if (instr->op != PCO_OP_MSK_BBYP0S1)
         continue;
      CHECK(masks < ARRAY_SIZE(widths));
      const pco_ref *s = group->srcs.s;
      CHECK(s[0].reg_class == PCO_REG_CLASS_CONST && s[0].val == widths[masks]);
      CHECK(s[1].reg_class == PCO_REG_CLASS_CONST && s[1].val == offsets[masks]);
      CHECK(pco_refs_are_equal(s[3], pco_zero, true) == (masks != 2));
      masks++;
   }
   CHECK(masks == ARRAY_SIZE(widths));
   pco_ref offset, width;
   CHECK(!pco_const_mask(0x500, &offset, &width));
   CHECK(!pco_const_mask(0x7f, &offset, &width));
   CHECK(!pco_const_mask(~0u, &offset, &width));
   ralloc_free(b.shader);
}

static void
check_bitfield_width(pco_ctx *ctx, int bits)
{
   test_case = "bitfield width guard";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(), "%s", test_case);
   nir_def *x = nir_load_preamble(&b, 1, 32, .base = 0);
   nir_def *width = bits < 0 ? nir_load_preamble(&b, 1, 32, .base = 1)
                             : nir_imm_int(&b, bits);
   nir_def *offset = nir_imm_int(&b, 0);
   nir_def *i = nir_ibitfield_extract(&b, x, offset, width);
   nir_def *u = nir_ubitfield_extract(&b, x, offset, width);
   nir_frag_store_pco(&b, nir_bitfield_insert(&b, i, u, offset, width), .base = 0);

   nir_index_ssa_defs(nir_shader_get_entrypoint(b.shader));
   pco_data data = { 0 };
   data.common.preamble.count = 2;
   pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
   CHECK(shader);
   unsigned guards = 0;
   pco_foreach_instr_in_func (instr, pco_entrypoint(shader))
      guards += instr->op == PCO_OP_BCSEL;
   CHECK(guards == (bits > 0 ? 0 : 3));
   pco_process_ir(ctx, shader);
   pco_encode_ir(ctx, shader);
   ralloc_free(b.shader);
}

static void
check_lower_vec_load_preamble(unsigned bit_size)
{
   test_case = bit_size == 1 ? "lower_vec_load_preamble_1b"
                             : "lower_vec_load_preamble_16b";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "vec_load_preamble");
   b.shader->info.internal = false;
   nir_def *v = nir_load_preamble(&b, 2, bit_size, .base = 0);
   nir_def *c0 = nir_channel(&b, v, 0);
   nir_def *c1 = nir_channel(&b, v, 1);
   nir_def *out = bit_size == 1
      ? nir_bcsel(&b, nir_ior(&b, c0, c1), nir_imm_int(&b, 1), nir_imm_int(&b, 0))
      : nir_u2u32(&b, nir_iadd(&b, c0, c1));
   nir_frag_store_pco(&b, out, .base = 0);

   CHECK(pco_nir_lower_preamble_to_scalar(b.shader));
   nir_validate_shader(b.shader, "after lower_vec_load_preamble");

   unsigned loads = 0;
   nir_foreach_block (blk, nir_shader_get_entrypoint(b.shader)) {
      nir_foreach_instr (instr, blk) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_load_preamble)
            continue;
         CHECK(intr->def.num_components == 1);
         CHECK(intr->def.bit_size == bit_size);
         CHECK(nir_intrinsic_base(intr) == loads);
         ++loads;
      }
   }
   CHECK(loads == 2);
   ralloc_free(b.shader);
   test_case = NULL;
}

static void
check_back_prop_bool_preamble(pco_ctx *ctx)
{
   test_case = "back_prop_bool_preamble";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "bool_preamble");
   nir_def *x = nir_load_preamble(&b, 1, 32, .base = 0);
   nir_def *cond = nir_feq_imm(&b, x, 0.0f);
   nir_store_preamble(&b, cond, .base = 1);

   nir_index_ssa_defs(nir_shader_get_entrypoint(b.shader));
   pco_data data = { 0 };
   data.common.preamble.count = 2;

   pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);
   CHECK(shader);

   /* First pco_opt runs before pco_bool: must not assert on 32b sh1 <- 1b ssa. */
   pco_opt(shader);
   pco_bool(shader);
   pco_opt(shader);
   pco_validate_shader(shader, "after back_prop_bool_preamble");

   unsigned mov_to_sh1 = 0, write_sh1 = 0;
   pco_foreach_instr_in_func (instr, pco_entrypoint(shader)) {
      if (instr->num_dests == 1 &&
          pco_ref_is_reg(instr->dest[0]) &&
          pco_ref_get_reg_class(instr->dest[0]) == PCO_REG_CLASS_SHARED &&
          pco_ref_get_reg_index(instr->dest[0]) == 1) {
         ++write_sh1;
         mov_to_sh1 += instr->op == PCO_OP_MOV;
      }
   }
   CHECK(write_sh1 == 1);
   CHECK(mov_to_sh1 == 0);
   ralloc_free(b.shader);
   test_case = NULL;
}

static void
check_pco_divergence(void)
{
   test_case = "pco_divergence";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "pco_divergence");
   nir_def *ff_op = nir_load_front_face_op_pco(&b);
   nir_def *clamp = nir_load_depth_clamp_range_pco(&b);
   nir_def *face_ccw = nir_load_face_ccw_pco(&b);
   nir_def *tile = nir_load_tile_coord_pco(&b, 2);
   nir_def *samp_u = nir_load_packed_sample_location_pco(&b, nir_imm_int(&b, 0));
   nir_def *samp_d =
      nir_load_packed_sample_location_pco(&b, nir_channel(&b, tile, 0));

   nir_def *acc = nir_iadd(&b, ff_op, nir_channel(&b, clamp, 0));
   acc = nir_iadd(&b, acc, face_ccw);
   acc = nir_iadd(&b, acc, samp_u);
   acc = nir_iadd(&b, acc, samp_d);
   nir_frag_store_pco(&b, acc, .base = 0);

   nir_divergence_analysis(b.shader);
   CHECK(!ff_op->divergent);
   CHECK(!clamp->divergent);
   CHECK(face_ccw->divergent);
   CHECK(tile->divergent);
   CHECK(!samp_u->divergent);
   CHECK(samp_d->divergent);

   ralloc_free(b.shader);
   test_case = NULL;
}

static void
check_draw_parameters_stay_in_main(void)
{
   test_case = "draw_parameters_stay_in_main";
   for (unsigned param = 0; param < 5; ++param) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                      pco_nir_options(),
                                                      "preamble_draw_param");
      nir_def *value;
      switch (param) {
      case 0: value = nir_load_draw_id(&b); break;
      case 1: value = nir_load_base_instance(&b); break;
      case 2: value = nir_load_base_vertex(&b); break;
      case 3: value = nir_load_first_vertex(&b); break;
      default:
         value = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 0), .range = 4);
         break;
      }
      nir_store_output(&b, nir_imul_imm(&b, value, 7), nir_imm_int(&b, 0),
                       .io_semantics = { .location = VARYING_SLOT_VAR0,
                                         .num_slots = 1 });

      pco_data data = { 0 };
      /* Positive control: an otherwise identical uniform can be hoisted. */
      bool hoisted = pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_VULKAN);
      CHECK(hoisted == (param == 4));
      CHECK(data.common.uses.preamble == (param == 4));
      ralloc_free(b.shader);
   }

   /* A vertex shader mixing draw parameters with a uniform still hoists the
    * uniform while keeping the draw parameter in main.
    */
   {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                      pco_nir_options(),
                                                      "preamble_mixed_draw_param");
      nir_def *draw = nir_load_draw_id(&b);
      nir_def *pc = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 0), .range = 4);
      nir_def *out = nir_iadd(&b, draw, nir_imul_imm(&b, pc, 7));
      nir_store_output(&b, out, nir_imm_int(&b, 0),
                       .io_semantics = { .location = VARYING_SLOT_VAR0,
                                         .num_slots = 1 });

      pco_data data = { 0 };
      CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_VULKAN));
      nir_function_impl *pre = nir_shader_get_entrypoint(b.shader)->preamble->impl;
      bool draw_in_preamble = false;
      nir_foreach_block(block, pre) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_draw_id)
               draw_in_preamble = true;
         }
      }
      CHECK(!draw_in_preamble);
      ralloc_free(b.shader);
   }

   /* Compute and fragment preambles remain unaffected. */
   const mesa_shader_stage stages[] = { MESA_SHADER_FRAGMENT, MESA_SHADER_COMPUTE };
   for (unsigned i = 0; i < ARRAY_SIZE(stages); ++i) {
      nir_builder b = nir_builder_init_simple_shader(stages[i],
                                                      pco_nir_options(),
                                                      "preamble_other_stage");
      nir_def *pc = nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 0), .range = 4);
      nir_def *val = nir_imul_imm(&b, pc, 7);
      if (stages[i] == MESA_SHADER_FRAGMENT)
         nir_frag_store_pco(&b, val, .base = 0);
      else
         nir_store_shared(&b, val, nir_imm_int(&b, 0), .write_mask = 1);

      pco_data data = { 0 };
      CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_VULKAN));
      CHECK(data.common.uses.preamble);
      ralloc_free(b.shader);
   }
   test_case = NULL;
}

static void
check_gallium_preamble_cost(void)
{
   test_case = "gallium_preamble_cost";
   for (unsigned i = 0; i < 3; i++) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                      pco_nir_options(),
                                                      "preamble_cost");
      pco_binding_data binding = { .is_inline_ubo = i != 2 };
      pco_data data = { 0 };
      data.common.desc_sets[0].bindings = &binding;
      data.common.desc_sets[0].binding_count = 1;

      nir_def *zero = nir_imm_int(&b, 0);
      nir_def *ubo = nir_load_ubo(&b, 1, 32, nir_imm_ivec2(&b, 0, 0), zero,
                                  .align_mul = 4, .range = 4);
      nir_def *value = i == 1 ? nir_imul_imm(&b, ubo, 7) : ubo;
      nir_frag_store_pco(&b, value, .base = 0);

      /* Don't schedule a kick just to copy a shared register. Arithmetic
       * using that register and real memory loads are still eligible.
       */
      CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_GALLIUM) == (i != 0));
      CHECK(data.common.uses.preamble == (i != 0));
      ralloc_free(b.shader);
   }
   test_case = NULL;
}

static void
check_gallium_vertex_preamble_bounds(bool inline_cb0)
{
   test_case = inline_cb0 ? "gallium_vertex_inline_preamble_bounds" :
                            "gallium_vertex_explicit_preamble_bounds";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                   pco_nir_options(),
                                                   "preamble_ubo_bounds");
   pco_binding_data bindings[2] = {
      { .is_inline_ubo = inline_cb0, .ubo_range_checked = !inline_cb0 },
      { 0 },
   };
   pco_data data = { 0 };
   data.common.desc_sets[0].bindings = bindings;
   data.common.desc_sets[0].binding_count = ARRAY_SIZE(bindings);

   nir_def *zero = nir_imm_int(&b, 0);
   nir_def *cb0_desc = nir_imm_ivec2(&b, 0, 0);
   nir_def *cb0 = nir_load_ubo(&b, 1, 32, cb0_desc, zero, .align_mul = 4, .range = 4);
   nir_def *desc = inline_cb0 ? cb0_desc :
      nir_vec2(&b, nir_imm_int(&b, pco_pack_desc(0, 1)), nir_iand_imm(&b, cb0, 1));
   nir_def *ubo = nir_load_ubo(&b, 1, 32, desc, nir_ishl_imm(&b, cb0, 2),
                               .align_mul = 4);
   nir_def *safe = nir_imul_imm(&b, cb0, 3);
   nir_store_output(&b, nir_iadd(&b, nir_imul_imm(&b, ubo, 7), safe), zero,
                    .src_type = nir_type_uint32,
                    .io_semantics = { .location = VARYING_SLOT_VAR0,
                                      .num_slots = 1 });

   /* Even as a dependency of uniform arithmetic, an unguarded explicit
    * read or an indirect inline read belongs in main.
    */
   CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_GALLIUM));
   nir_opt_dce(b.shader);
   nir_function_impl *main = nir_shader_get_entrypoint(b.shader);
   unsigned pre_loads = 0, unchecked_loads = 0;
   nir_foreach_function_impl(impl, b.shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_ubo)
               continue;
            nir_scalar s = nir_scalar_resolved(intr->src[0].ssa, 0);
            CHECK(nir_scalar_is_const(s));
            if (nir_scalar_as_uint(s) == pco_pack_desc(0, 1) ||
                !nir_src_is_const(intr->src[1])) {
               CHECK(impl == main);
               unchecked_loads++;
            }
            if (impl == main->preamble->impl)
               pre_loads++;
         }
      }
   }
   CHECK(pre_loads == 1 && unchecked_loads == 1);
   ralloc_free(b.shader);
   test_case = NULL;
}

static void
check_descriptor_vec_stays_const(void)
{
   test_case = "descriptor_vec_stays_const";
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "preamble_desc_vec");
   uint32_t packed = pco_pack_desc(2, 4);
   nir_def *idx =
      nir_load_push_constant(&b, 1, 32, nir_imm_int(&b, 0), .range = 4);
   nir_def *desc = nir_vec2(&b, nir_imm_int(&b, packed), idx);
   nir_def *val = nir_load_ssbo(&b, 1, 32, desc, nir_imm_int(&b, 0));
   nir_frag_store_pco(&b, val, .base = 0);

   pco_data data = { 0 };
   CHECK(pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_VULKAN));
   pco_nir_lower_preamble_to_scalar(b.shader);

   nir_intrinsic_instr *ssbo = nir_def_as_intrinsic(val);
   nir_scalar s0 = nir_scalar_resolved(ssbo->src[0].ssa, 0);
   nir_scalar s1 = nir_scalar_resolved(ssbo->src[0].ssa, 1);
   CHECK(nir_scalar_is_const(s0));
   CHECK(nir_scalar_as_uint(s0) == packed);
   CHECK(nir_def_instr(s1.def)->type == nir_instr_type_intrinsic);
   CHECK(nir_def_as_intrinsic(s1.def)->intrinsic ==
         nir_intrinsic_load_preamble);

   ralloc_free(b.shader);
   test_case = NULL;
}

static bool
ubo_guarded(nir_intrinsic_instr *intr)
{
   nir_block *block = intr->instr.block; nir_cf_node *parent = block->cf_node.parent;
   if (!parent || parent->type != nir_cf_node_if) return false;
   nir_if *nif = nir_cf_node_as_if(parent);
   if (block != nir_if_first_then_block(nif) || block != nir_if_last_then_block(nif)) return false;
   if (exec_list_is_empty(&nif->else_list) || nir_if_first_else_block(nif) != nir_if_last_else_block(nif)) return false;
   nir_instr *ci = nir_def_instr(nif->condition.ssa);
   if (ci->type != nir_instr_type_alu || nir_instr_as_alu(ci)->op != nir_op_inot)
      return false;
   nir_instr *ni = nir_def_instr(nir_instr_as_alu(ci)->src[0].src.ssa);
   if (ni->type != nir_instr_type_intrinsic) return false;
   nir_intrinsic_instr *is_null = nir_instr_as_intrinsic(ni);
   if (is_null->intrinsic != nir_intrinsic_is_null_descriptor ||
       is_null->src[0].ssa != intr->src[0].ssa) return false;
   nir_block *eb = nir_if_first_else_block(nif); nir_cf_node *next = nir_cf_node_next(&nif->cf_node);
   if (!next || next->type != nir_cf_node_block) return false;
   nir_foreach_phi(phi, nir_cf_node_as_block(next)) {
      nir_phi_src *ts = nir_phi_get_src_from_block(phi, block);
      nir_phi_src *es = nir_phi_get_src_from_block(phi, eb);
      if (ts && es && ts->src.ssa == &intr->def &&
          nir_src_is_zero(es->src) &&
          (nir_def_instr(es->src.ssa)->block == eb ||
           exec_list_is_empty(&eb->instr_list)))
         return true;
   }
   return false;
}
static void
check_guarded_ubo_nir(nir_shader *nir, bool expect_pre)
{
   nir_function_impl *entry = nir_shader_get_entrypoint(nir);
   nir_function_impl *pre = entry->preamble ? entry->preamble->impl : NULL;
   unsigned el = 0, pl = 0, sizes = 0, ps = 0, nulls = 0;
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) { nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic == nir_intrinsic_is_null_descriptor) ++nulls;
            else if (intr->intrinsic == nir_intrinsic_get_ubo_size) {
               CHECK(ubo_guarded(intr)); ++sizes; ps += impl == pre;
            } else if (intr->intrinsic == nir_intrinsic_load_ubo) {
               CHECK(ubo_guarded(intr));
               if (impl == pre) ++pl; else if (impl == entry) ++el;
            }
         }
      }
   }
   CHECK(sizes >= 1 && nulls >= 1); if (expect_pre) CHECK(pre && pl == 4 && ps >= 1 && el == 0);
   else CHECK(pl == 0 && el == 4);
}
static void
check_guarded_ubo_lower(pco_ctx *ctx)
{
   for (unsigned demote = 0; demote < 2; ++demote) {
      test_case = demote ? "guarded_ubo_lower_demote" : "guarded_ubo_lower";
      pco_binding_data binding = { .used = true,
         .range = { .start = 0, .count = 4, .stride = 4 } };
      pco_data data = { 0 };
      data.common.robust_buffer_access = data.common.null_descriptor = true;
      data.common.desc_sets[0] = (pco_descriptor_set_data){
         .used = true, .binding_count = 1, .bindings = &binding };
      data.fs.outputs[FRAG_RESULT_DATA0].count = 4;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                     pco_nir_options(),
                                                     "guarded_ubo_lower");
      b.shader->info.internal = false;
      nir_def *idx = nir_vulkan_resource_index(&b, 3, 32,
         nir_imm_int(&b, 0), .desc_set = 0, .binding = 0,
         .desc_type = nir_descriptor_type_uniform_buffer);
      nir_def *desc3 = nir_load_vulkan_descriptor(&b, 3, 32, idx,
         .desc_type = nir_descriptor_type_uniform_buffer);
      nir_def *desc = nir_trim_vector(&b, desc3, 2);
      if (demote)
         nir_demote(&b);
      for (unsigned i = 0; i < 4; ++i) {
         nir_def *size = nir_get_ubo_size(&b, 32, desc);
         nir_def *off = nir_bcsel(&b,
            nir_ult(&b, nir_imm_int(&b, 4 * i + 3), size),
            nir_imm_int(&b, 4 * i), nir_imm_int(&b, 0));
         nir_def *u = nir_load_ubo(&b, 1, 32, desc, off,
                                   .align_mul = 4, .range = 4);
         nir_frag_store_pco(&b, u, .base = i);
      }
      pco_preprocess_nir(ctx, b.shader, &data);
      const struct pco_lower_nir_opts opts = {
         .is_vulkan = true,
         .checked_ubo_layout = true,
      };
      CHECK(pco_lower_nir_with_abi(ctx, b.shader, &data, &opts));
      nir_validate_shader(b.shader, test_case);
      check_guarded_ubo_nir(b.shader, !demote);
      ralloc_free(b.shader);
   }
   test_case = NULL;
}

static void
check_guarded_ubo_preamble(pco_ctx *ctx)
{
   for (unsigned k = 0; k < 3; ++k) {
      test_case = k == 0 ? "guarded_ubo" : k == 1 ? "guarded_ubo_if" : "guarded_ubo_after_if";
      pco_binding_data binding = { .used = true,
         .range = { .start = 0, .count = 4, .stride = 4 } };
      pco_data data = { 0 }; data.common.robust_buffer_access = data.common.null_descriptor = true;
      data.common.desc_sets[0] = (pco_descriptor_set_data){
         .used = true, .binding_count = 1, .bindings = &binding };
      data.fs.outputs[FRAG_RESULT_DATA0].count = 4;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, pco_nir_options(), "guarded_ubo");
      b.shader->info.internal = false;
      if (k) nir_push_if(&b, nir_load_front_face(&b, 1));
      if (k == 2) { nir_frag_store_pco(&b, nir_imm_int(&b, 0), .base = 0); nir_pop_if(&b, NULL); }
      nir_def *desc = nir_imm_ivec2(&b, 0, 0); for (unsigned i = 0; i < 4; ++i) {
         nir_def *size = nir_get_ubo_size(&b, 32, desc);
         nir_def *off = nir_bcsel(&b, nir_ult(&b, nir_imm_int(&b, 4 * i + 3), size),
                                  nir_imm_int(&b, 4 * i), nir_imm_int(&b, 0));
         nir_def *u = nir_load_ubo(&b, 1, 32, desc, off, .align_mul = 4, .range = 4);
         nir_frag_store_pco(&b, u, .base = i);
      }
      if (k == 1) nir_pop_if(&b, NULL);
      nir_opt_constant_folding(b.shader); nir_opt_cse(b.shader); nir_opt_dce(b.shader);
      bool hoisted = pco_nir_opt_preamble(b.shader, &data, PCO_PREAMBLE_CHECKED_UBO);
      CHECK(k == 1 || hoisted);
      pco_nir_lower_preamble_to_scalar(b.shader);
      CHECK(pco_nir_lower_null_descriptors(b.shader, pco_nir_lower_null_descriptor_ubo));
      nir_validate_shader(b.shader, test_case); check_guarded_ubo_nir(b.shader, k != 1);
      if (k == 0) {
         data.common.preamble.start = 4; data.common.shareds = 4 + data.common.preamble.count;
         CHECK(pco_postprocess_nir(ctx, b.shader, &data));
         pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader); CHECK(shader);
         unsigned el = 0, pl = 0; pco_foreach_func_in_shader (func, shader)
            pco_foreach_instr_in_func (instr, func)
               if (instr->op == PCO_OP_LD) { if (func == pco_entrypoint(shader)) ++el; else ++pl; }
         pco_process_ir(ctx, shader); pco_encode_ir(ctx, shader);
         const pco_common_data *common = &pco_shader_data(shader)->common;
         CHECK(el == 0 && pl == 4); CHECK(common->spilled_temps == 0 && !common->spill_info.count);
         CHECK(count_igrps(pco_entrypoint(shader)) <= 8); CHECK(common->shareds <= 8);
      }
      ralloc_free(b.shader);
   }
   test_case = NULL;
}

int
main(void)
{
   struct pvr_device_info dev;
   glsl_type_singleton_init_or_ref();
   pco_ctx *ctx = test_context("ge8320", &dev);

   check_discard_exit();
   check_discard_exit_deriv();
   check_trans_conv_f2f16(ctx, nir_op_f2f16_rtne, false);
   check_trans_conv_f2f16(ctx, nir_op_f2f16_rtz, true);
   check_trans_conv_f2f16(ctx, nir_op_f2f16, true);
   check_zero_select(ctx, true);
   check_zero_select(ctx, false);
   check_bit_select(ctx);
   check_bitfield_width(ctx, -1); /* dynamic */
   check_bitfield_width(ctx, 0);
   check_bitfield_width(ctx, 1);
   check_bitfield_width(ctx, 32);
   check_lower_vec_load_preamble(1);
   check_lower_vec_load_preamble(16);
   check_back_prop_bool_preamble(ctx);
   check_pco_divergence();
   check_draw_parameters_stay_in_main();
   check_gallium_preamble_cost();
   check_gallium_vertex_preamble_bounds(false);
   check_gallium_vertex_preamble_bounds(true);
   check_descriptor_vec_stays_const();
   check_guarded_ubo_preamble(ctx);
   check_guarded_ubo_lower(ctx);

   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return EXIT_SUCCESS;
}
