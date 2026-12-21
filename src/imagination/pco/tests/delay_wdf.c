/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

#define FIXTURE_TEMPS 48

static pco_instr *sample(pco_builder *b, enum pco_drc drc, unsigned chans)
{
   return emit_test_sample(b, drc, 10, 4, 10, 20, chans, false);
}

static pco_instr *finish(pco_func *func, pco_instr *smp, enum pco_drc drc)
{
   pco_shader *shader = func->parent_shader;
   CHECK(pco_schedule(shader));
   pco_instr *wait = pco_next_instr(smp);
   CHECK(wait->op == PCO_OP_WDF && wait->delayable_smp_wdf);
   CHECK(pco_ref_get_drc(wait->src[0]) == drc);
   end_sample_fixture(shader);
   return wait;
}

static void test_order_and_encoding(pco_ctx *ctx, enum pco_drc drc)
{
   struct test_binary baseline;
   uint32_t baseline_options = 0;
   const char *saved_skips = pco_skip_passes;
   static const struct { const char *name, *option; bool skip, move; } cases[] = {
      { "baseline", "0" }, { "unset", NULL }, { "off", "0" },
      { "skipped pass", "1", .skip = true }, { "on", "1", .move = true },
   };
   for (unsigned mode = 0; mode < ARRAY_SIZE(cases); ++mode) {
      test_case = cases[mode].name;
      set_test_option("PCO_DELAY_WDF", cases[mode].option);
      pco_skip_passes = cases[mode].skip ? "pco_delay_wdf" : "";

      pco_builder b = sample_builder(ctx, FIXTURE_TEMPS);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;
      pco_instr *smp = sample(&b, drc, 4);
      pco_instr *add = pco_fadd(&b, temp(30), pco_ref_hwreg(12, PCO_REG_CLASS_SHARED),
                               temp(4));
      pco_instr *mov = pco_mbyp(&b, temp(31), temp(5));
      pco_instr *raw = pco_mbyp(&b, temp(32), temp(13));
      pco_nop(&b);
      pco_instr *wait = finish(func, smp, drc);
      pco_block *block = wait->parent_block;
      pco_ref wait_src = wait->src[0];
      uint32_t wait_mods[_PCO_OP_MAX_MODS];
      memcpy(wait_mods, wait->mod, sizeof(wait_mods));

      bool moved = cases[mode].move;
      uint32_t options = pco_get_perf_options();
      if (!mode)
         baseline_options = options;
      CHECK((options != baseline_options) == moved);
      pco_validate_shader(shader, "before delaying WDF");
      if (mode != 0) {
         CHECK(pco_delay_wdf(shader) == moved);
         CHECK(!pco_delay_wdf(shader));
      }
      CHECK(pco_next_instr(smp) == (moved ? add : wait));
      CHECK(pco_next_instr(add) == mov);
      CHECK(pco_next_instr(mov) == (moved ? wait : raw));
      CHECK(pco_next_instr(wait) == (moved ? raw : add));
      CHECK(wait->parent_block == block && wait->parent_func == func);
      CHECK(wait->op == PCO_OP_WDF && wait->num_srcs == 1);
      CHECK(memcmp(&wait->src[0], &wait_src, sizeof(wait_src)) == 0);
      CHECK(memcmp(wait->mod, wait_mods, sizeof(wait_mods)) == 0);
      unsigned waits = 0;
      pco_foreach_instr_in_block (instr, block)
         waits += instr->op == PCO_OP_WDF;
      CHECK(waits == 1 && func->temps == FIXTURE_TEMPS);
      pco_validate_shader(shader, "after delaying WDF");
      CHECK(pco_group_instrs(shader));
      pco_validate_shader(shader, "after grouping");
      pco_encode_ir(NULL, shader);

      check_wait_encoding(shader, wait->parent_igrp, drc);
      if (mode == 0)
         capture_binary(&baseline, shader);
      else if (!moved)
         check_binary(&baseline, shader);
      ralloc_free(shader);
   }
   pco_skip_passes = saved_skips;
}

static void test_footprint_and_limit(pco_ctx *ctx)
{
   for (unsigned width = 1; width <= 4; ++width) {
      pco_builder b = sample_builder(ctx, FIXTURE_TEMPS);
      pco_func *func = b.func;
      pco_instr *smp = sample(&b, PCO_DRC_0, width);
      const struct test_alu rows[] = {
         ALU(MOVI32, 9, 7, 0, 0), ALU(MBYP, 10 + width, 9, 0, 0),
         ALU(FMUL, 30, 6, 8, 0), ALU(FMAD, 31, 6, 7, 8),
         ALU(MBYP, 32, 9, 0, 0), ALU(MOVI32, 9 + width, 7, 0, 0),
      };
      pco_instr *instr[ARRAY_SIZE(rows)];
      for (unsigned i = 0; i < ARRAY_SIZE(rows); i++)
         instr[i] = emit_test_alu(&b, &rows[i]);
      pco_instr *wait = finish(func, smp, PCO_DRC_0);
      CHECK(pco_delay_wdf(func->parent_shader));
      CHECK(pco_next_instr(instr[3]) == wait && pco_next_instr(wait) == instr[4]);
      CHECK(!pco_delay_wdf(func->parent_shader));
      ralloc_free(func->parent_shader);
   }
}

static void test_barriers(pco_ctx *ctx)
{
   static const struct { enum pco_op op; unsigned dst, src; } cases[] = {
      { PCO_OP_MBYP, 30, 10 }, { PCO_OP_MBYP, 30, 13 }, /* result RAW */
      { PCO_OP_MBYP, 10,  9 }, { PCO_OP_MBYP, 13,  9 }, /* result WAW */
      { PCO_OP_MBYP,  4,  9 }, { PCO_OP_MBYP,  5,  9 }, /* coordinate WAR */
      { PCO_OP_SMP }, { PCO_OP_SMP_DYNIDX }, { PCO_OP_WDF }, { PCO_OP_IDF },
      { PCO_OP_LD }, { PCO_OP_ST32 }, { PCO_OP_ATOMIC }, { PCO_OP_FENCE }, { PCO_OP_MUTEX },
      { PCO_OP_DITR }, { PCO_OP_DITRP }, { PCO_OP_FITR }, { PCO_OP_FDSX },
      { PCO_OP_ALPHAF }, { PCO_OP_SAVMSK }, { PCO_OP_BR }, { PCO_OP_BR_SKIP_NEXT },
      { PCO_OP_WOP }, { PCO_OP_EMITPIX }, { PCO_OP_UVSW_ENDTASK }, { PCO_OP_FLUSH_P0 },
   };
   char label[80];
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      const bool hazard = cases[i].op == PCO_OP_MBYP;
      const enum pco_drc drc = hazard ? PCO_DRC_1 : PCO_DRC_0;
      pco_builder b = sample_builder(ctx, FIXTURE_TEMPS);
      pco_func *func = b.func;
      pco_instr *smp = sample(&b, drc, 4);
      unsigned dst = hazard ? cases[i].dst : 31, src = hazard ? cases[i].src : 9;
      snprintf(label, sizeof(label), "delay past %s r%u, r%u",
               pco_op_info[cases[i].op].str, dst, src);
      test_case = label;
      pco_instr *barrier = pco_mbyp(&b, temp(dst), temp(src));
      if (hazard)
         pco_nop(&b);
      else
         pco_mbyp(&b, temp(32), temp(9));
      pco_instr *wait = finish(func, smp, drc);
      /* Op-only sentinel: reject unknown shapes without reading operands. */
      barrier->op = cases[i].op;
      CHECK(!pco_delay_wdf(func->parent_shader) && pco_next_instr(smp) == wait);
      ralloc_free(func->parent_shader);
   }
   test_case = "delay WDF guards";
}

static void test_guards(pco_ctx *ctx)
{
   for (unsigned i = 0; i < 13; ++i) {
      pco_builder b = sample_builder(ctx, FIXTURE_TEMPS);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;
      pco_instr *smp = sample(&b, PCO_DRC_0, 4);
      pco_instr *alu = pco_mbyp(&b, temp(31), temp(9));
      pco_nop(&b);
      pco_instr *wait = finish(func, smp, PCO_DRC_0);
      switch (i) {
      case 0: wait->delayable_smp_wdf = false; break;
      case 1: wait->src[0] = pco_ref_drc(PCO_DRC_1); break;
      case 2: pco_instr_set_sb_mode(smp, PCO_SB_MODE_RAWDATA); break;
      case 3: pco_instr_set_f16(smp, true); break;
      case 4: pco_instr_set_array(smp, true); break;
      case 5: pco_instr_set_exec_cnd(alu, PCO_EXEC_CND_E1_Z1); break;
      case 6: pco_instr_set_rpt(alu, 2); break;
      case 7: alu->src[0] = pco_ref_hwreg_idx(0, 9, PCO_REG_CLASS_TEMP); break;
      case 8: alu->src[0] = pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT); break;
      case 9: alu->src[0] = pco_ref_bits(temp(9), 16); break;
      case 10: alu->src[0] = pco_ref_chans(temp(9), 2); break;
      case 11: shader->is_internal = true; break;
      case 12: shader->stage = MESA_SHADER_COMPUTE; break;
      }
      CHECK(!pco_delay_wdf(shader) && pco_next_instr(smp) == wait);
      ralloc_free(shader);
   }
}

static void test_control_flow(pco_ctx *ctx)
{
   for (unsigned i = 0; i < 3; ++i) {
      pco_builder b = sample_builder(ctx, FIXTURE_TEMPS);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;
      pco_instr *branch = i < 2 ? pco_br_skip_next(&b) : NULL;
      if (i == 1) {
         add_block(func);
         b = add_block(func);
      }
      pco_instr *smp = sample(&b, PCO_DRC_1, 4);
      if (i == 2) {
         add_block(func);
         b = add_block(func);
      }
      pco_mbyp(&b, temp(31), temp(9));
      pco_nop(&b);
      pco_instr *wait = finish(func, smp, PCO_DRC_1);
      CHECK(!pco_delay_wdf(shader) && pco_next_instr(smp) == wait);
      pco_validate_shader(shader, "after control-flow rejection");
      CHECK(pco_group_instrs(shader));
      pco_encode_ir(NULL, shader);
      if (branch)
         check_skip_offset(shader, branch->parent_igrp, wait->parent_igrp);
      ralloc_free(shader);
   }
}

int
main(void)
{
   struct pvr_device_info dev;
   pco_ctx *ctx = test_context("ge8320", &dev);
   set_test_option("PCO_COISSUE", "0");
   pco_skip_passes = "";
   test_order_and_encoding(ctx, PCO_DRC_0);
   test_order_and_encoding(ctx, PCO_DRC_1);
   test_footprint_and_limit(ctx);
   test_barriers(ctx);
   test_guards(ctx);
   test_control_flow(ctx);
   ralloc_free(ctx);
   return EXIT_SUCCESS;
}
