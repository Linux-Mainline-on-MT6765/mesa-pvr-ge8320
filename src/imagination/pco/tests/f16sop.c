/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

/* Temp operands of the encoding tests: D is the destination, R0-R4 are F32
 * sources and P is a packed RGBA8 source. */
enum { R0 = 1, R1, R2, R3, P = 4, D = 7 };

static pco_builder make_builder(pco_ctx *ctx)
{
   static nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(ctx, &nir);
   b.func->temps = 16;
   return b;
}

/* Checks the instruction bytes and everything that follows them. */
static void check_group(pco_builder *b, pco_instr *instr, const char *word)
{
   pco_shader *shader = b->func->parent_shader;
   shader->is_legalized = true;

   /* Keep the group away from the end of program/cache line padding. */
   pco_nop(b);
   pco_nop(b, .end = true);

   pco_validate_shader(shader, "before grouping");
   CHECK(pco_group_instrs(shader));
   pco_encode_ir(NULL, shader);

   const pco_igrp *group = instr->parent_igrp;
   const uint8_t *binary = pco_shader_binary_data(shader);
   const unsigned len = strlen(word) / 2;

   CHECK(group->hdr.oporg == PCO_OPORG_P0);
   CHECK(group->enc.offset == 0);

   /* The sources have to directly follow the instruction, and the dests have to
    * follow the sources: there's no internal source selection byte. */
   CHECK(group->variant.iss == PCO_ISS_NONE);
   CHECK(group->enc.len.iss == 0);
   CHECK(group->enc.len.instrs[PCO_OP_PHASE_0] == len);
   CHECK(group->enc.len.upper_srcs != 0);
   CHECK(group->enc.len.dests == 1);
   check_hex(binary + group->enc.len.hdr, len, word);

   const unsigned dest_offset = group->enc.len.hdr + len +
                                group->enc.len.lower_srcs +
                                group->enc.len.upper_srcs;
   CHECK(binary[dest_offset] == (0x40 | D));
   CHECK(group->enc.len.word_padding == (dest_offset + 1) % 2);
}

/* All of these encodings have been run on a GE8320. */
static void test_goldens(pco_ctx *ctx)
{
   pco_ref s[] = { temp(P), temp(R0), temp(R1), temp(R2), temp(R3), pco_zero };
   pco_builder b;

   test_case = "f16sop";
   b = make_builder(ctx);
   check_group(&b,
               pco_f16sop(&b,
                          temp(D), s[0], s[1], s[2], s[3], s[4], s[5],
                          .sop_coefs = PCO_SOP_SELS(S0_F16_LO, S4_F16_LO,
                                                    S0_F16_HI, S3_F16_HI),
                          .sop_jop = PCO_SOP_JOP_MIN,
                          .sop_out = 0x18),
               "84c061804200");
   ralloc_free(b.func->parent_shader);

   test_case = "f16sop.u8 alpha rg";
   b = make_builder(ctx);
   check_group(&b,
               pco_f16sop_u8(&b,
                             temp(D), s[0], s[1], s[2], s[3], s[4], s[5],
                             .sop_args =
                                PCO_SOP_SELS(S0_U8_0, S1, S0_U8_1, S2),
                             .sop_coefs = PCO_SOP_SELS(S4, S4, S4, S4),
                             .sop_oneminus = PCO_SOP_E | PCO_SOP_G,
                             .sop_clamp = PCO_SOP_B | PCO_SOP_D | PCO_SOP_E |
                                          PCO_SOP_F | PCO_SOP_G,
                             .sop_out = PCO_SOP_OUT_U8(0, 1)),
               "84777745c0fa283940000d");
   ralloc_free(b.func->parent_shader);

   test_case = "f16sop.u8mad premul";
   b = make_builder(ctx);
   check_group(&b,
               pco_f16sop_u8mad(&b,
                                temp(D), s[0], s[1], s[2], s[3], s[4], s[5],
                                .sop_args = PCO_SOP_SELS(S0_U8_0, S0_U8_2,
                                                         S0_U8_1, S0_U8_3),
                                .sop_coefs = PCO_SOP_SELS(S5, S5, S5, S5),
                                .sop_addends = PCO_SOP_SELS(S2, S4, S1, S3),
                                .sop_oneminus = PCO_SOP_E | PCO_SOP_F |
                                                PCO_SOP_G | PCO_SOP_H,
                                .sop_clamp = PCO_SOP_E | PCO_SOP_F |
                                             PCO_SOP_G | PCO_SOP_X),
               "8488880f46f0a8b950000f734200");
   ralloc_free(b.func->parent_shader);
   test_case = NULL;
}

/* Each modifier alone, to check that none of the split fields are swapped. The
 * expected bits come from the exhaustive single bit runs on a GE8320. */
static void test_fields(pco_ctx *ctx)
{
   static const struct {
      uint32_t args, coefs, addends;
      uint32_t oneminus, clamp, abs, neg, flr;
      const char *hex;
   } mad[] = {
      { .args = 1, .hex = "8400000006400100000000000000" },
      { .args = 1 << 4 | 1 << 14, .hex = "8400000006400000000005000000" },
      { .args = 1 << 9 | 1 << 19, .hex = "840000000640000000000a000000" },
      { .coefs = 1 << 4 | 1 << 9, .hex = "8400000006400000000030000000" },
      { .coefs = 1 << 14 | 1 << 19, .hex = "84000000064000000000c0000000" },
      { .addends = 1 << 4, .hex = "8400000006400000100000000000" },
      { .addends = 1 << 9, .hex = "8400000006400000200000000000" },
      { .addends = 1 << 14, .hex = "840000000e400000000000000000" },
      { .addends = 1 << 19, .hex = "8400000006c00000000000000000" },
      { .oneminus = PCO_SOP_E | PCO_SOP_H,
        .hex = "8400000906400000000000000000" },
      { .clamp = PCO_SOP_E, .hex = "8400000006500000000000000000" },
      { .clamp = PCO_SOP_F, .hex = "8400000006600000000000000000" },
      { .clamp = PCO_SOP_G, .hex = "8400000006400000400000000000" },
      { .clamp = PCO_SOP_H, .hex = "8400000006400000800000000000" },
      { .clamp = PCO_SOP_W, .hex = "8400000026400000000000000000" },
      { .clamp = PCO_SOP_X, .hex = "8400000046400000000000000000" },
      { .clamp = PCO_SOP_Y, .hex = "8400000086400000000000000000" },
      { .abs = PCO_SOP_B | PCO_SOP_H | PCO_SOP_W,
        .hex = "8400000006400000008200000002" },
      { .neg = PCO_SOP_C | PCO_SOP_Y, .hex = "8400000006400000040000000080" },
      { .flr = PCO_SOP_V | PCO_SOP_X, .hex = "8400005006400000000000000000" },
   };

   pco_ref s[] = { temp(P), temp(R0), temp(R1), temp(R2), temp(R3), pco_zero };
   test_case = "f16sop.u8mad fields";
   for (unsigned i = 0; i < ARRAY_SIZE(mad); ++i) {
      pco_builder b = make_builder(ctx);
      check_group(&b,
                  pco_f16sop_u8mad(&b,
                                   temp(D), s[0], s[1], s[2], s[3], s[4], s[5],
                                   .sop_args = mad[i].args,
                                   .sop_coefs = mad[i].coefs,
                                   .sop_addends = mad[i].addends,
                                   .sop_oneminus = mad[i].oneminus,
                                   .sop_clamp = mad[i].clamp,
                                   .sop_abs = mad[i].abs,
                                   .sop_neg = mad[i].neg,
                                   .sop_flr = mad[i].flr),
                  mad[i].hex);
      ralloc_free(b.func->parent_shader);
   }

   test_case = "f16sop.u8 clamps";
   static const char *const clamps[] = {
      "84000000c0c10000000000", "84000000c0c20000000000",
      "84000000c0c40000000000", "84000000c0c80000000000",
      "84000000c0d00000000000", "84000000c0e00000000000",
      "84000000c0c00000400000", "84000000c0c00000800000",
   };
   for (unsigned i = 0; i < ARRAY_SIZE(clamps); ++i) {
      pco_builder b = make_builder(ctx);
      check_group(&b,
                  pco_f16sop_u8(&b, temp(D), s[0], s[1], s[2], s[3], s[4], s[5], .sop_clamp = BITFIELD_BIT(i)),
                  clamps[i]);
      ralloc_free(b.func->parent_shader);
   }

   test_case = "f16sop.u8 operations";
   pco_builder b = make_builder(ctx);
   check_group(&b,
               pco_f16sop_u8(&b,
                             temp(D), s[0], s[1], s[2], s[3], s[4], s[5],
                             .sop_jop = PCO_SOP_JOP_MAX,
                             .sop_kop = PCO_SOP_KOP_SUB,
                             .sop_abs = PCO_SOP_A | PCO_SOP_G,
                             .sop_neg = PCO_SOP_D),
               "84000000cbc00000084100");
   ralloc_free(b.func->parent_shader);
   test_case = NULL;
}

/* Only temps and the zero constant may be read directly. */
static void test_legalize(pco_ctx *ctx)
{
   test_case = "legalize";
   static nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(ctx, &nir);
   pco_func *func = b.func;
   pco_instr *sop =
      pco_f16sop_u8mad(&b,
                       pco_ref_new_ssa32(func),
                       pco_ref_hwreg(0, PCO_REG_CLASS_PIXOUT),
                       pco_ref_hwreg(3, PCO_REG_CLASS_SHARED),
                       pco_ref_hwreg(4, PCO_REG_CLASS_SHARED),
                       pco_one,
                       temp(1),
                       pco_zero,
                       .olchk = true);

   CHECK(pco_pre_ra_legalize(func->parent_shader));

   unsigned movs = 0, olchks = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr == sop)
         continue;
      CHECK(instr->op == PCO_OP_MBYP);
      CHECK(pco_ref_is_ssa(instr->dest[0]));
      olchks += pco_instr_get_olchk(instr);
      movs++;
   }
   CHECK(movs == 4 && olchks == 1 && !pco_instr_get_olchk(sop));
   for (unsigned i = 0; i < 4; ++i)
      CHECK(pco_ref_is_ssa(sop->src[i]));
   CHECK(pco_refs_are_equal(sop->src[4], temp(1), true));
   CHECK(pco_refs_are_equal(sop->src[5], pco_zero, true));
   CHECK(!pco_pre_ra_legalize(func->parent_shader));

   ralloc_free(func->parent_shader);
   test_case = NULL;
}

int main(void)
{
   struct pvr_device_info dev = { 0 };
   pco_ctx *ctx = test_context("ge8320", &dev);

   test_goldens(ctx);
   test_fields(ctx);
   test_legalize(ctx);

   ralloc_free(ctx);
   return 0;
}
