/* SPDX-License-Identifier: MIT */

#include "nir_builder.h"
#include "pco_test_helpers.h"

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

      unsigned else_alus = 0;
      nir_foreach_block_in_cf_node (blk, &nif->cf_node) {
         if (blk == nir_if_first_then_block(nif))
            continue;
         nir_foreach_instr (instr, blk)
            else_alus += instr->type == nir_instr_type_alu;
      }
      CHECK(else_alus == 16);
      ralloc_free(nir);
   }

   /* Negative 1: 15 ALU (< DISCARD_EXIT_MIN_ALU). */
   {
      test_case = "discard_exit_15_alu";
      nir_shader *nir = build_discard_exit_shader(15, false, false);
      CHECK(!pco_nir_opt_discard_exit(nir, &fs));
      CHECK(count_nir_ifs(nir_shader_get_entrypoint(nir)) == 0);
      ralloc_free(nir);
   }

   /* Negative 2: src[1] (depth feedback) is defined. */
   {
      test_case = "discard_exit_depth_defined";
      nir_shader *nir = build_discard_exit_shader(16, true, false);
      CHECK(!pco_nir_opt_discard_exit(nir, &fs));
      CHECK(count_nir_ifs(nir_shader_get_entrypoint(nir)) == 0);
      ralloc_free(nir);
   }

   /* Negative 3: isp_feedback_pco is not in the last block. */
   {
      test_case = "discard_exit_feedback_not_last_block";
      nir_shader *nir = build_discard_exit_shader(16, false, true);
      CHECK(!pco_nir_opt_discard_exit(nir, &fs));
      CHECK(count_nir_ifs(nir_shader_get_entrypoint(nir)) == 1);
      ralloc_free(nir);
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

int
main(void)
{
   struct pvr_device_info dev;
   glsl_type_singleton_init_or_ref();
   pco_ctx *ctx = test_context("ge8320", &dev);

   check_discard_exit();
   check_trans_conv_f2f16(ctx, nir_op_f2f16_rtne, false);
   check_trans_conv_f2f16(ctx, nir_op_f2f16_rtz, true);
   check_trans_conv_f2f16(ctx, nir_op_f2f16, true);

   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return EXIT_SUCCESS;
}
