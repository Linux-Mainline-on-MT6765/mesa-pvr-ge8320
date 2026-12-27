/* SPDX-License-Identifier: MIT */

#include "nir_builder.h"
#include "nir_lower_blend.h"
#include "pco_test_helpers.h"

/* Temp operands of the encoding tests: D is the destination, R0-R3 are F32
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

#define CHAN(src, dst)                                                   \
   { PIPE_BLEND_ADD, PIPE_BLENDFACTOR_##src, PIPE_BLENDFACTOR_##dst }

static nir_lower_blend_options blend_options(enum pipe_format format,
                                             nir_lower_blend_channel rgb,
                                             nir_lower_blend_channel alpha)
{
   return (nir_lower_blend_options){
      .rt[0] = {
         .format = format,
         .rgb = rgb,
         .alpha = alpha,
         .colormask = 0xf,
      },
   };
}

static nir_builder blend_shader(bool const_alpha)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "f16sop");
   nir_def *color = nir_load_preamble(&b, 4, 32, .base = 0);
   if (const_alpha)
      color = nir_vector_insert_imm(&b, color, nir_imm_float(&b, 1.0f), 3);

   nir_store_output(&b,
                    color,
                    nir_imm_int(&b, 0),
                    .src_type = nir_type_float32,
                    .io_semantics.location = FRAG_RESULT_DATA0,
                    .io_semantics.num_slots = 1);
   return b;
}

/* Returns the kind of blending the store has been lowered to. */
static enum pco_f16sop_blend lower_blend_opt(nir_lower_blend_options opts,
                                             bool const_alpha,
                                             bool allow_untested)
{
   nir_builder b = blend_shader(const_alpha);
   const enum pipe_format format = opts.rt[0].format;
   const bool progress =
      pco_nir_lower_blend_f16sop(b.shader, &opts, allow_untested);
   nir_validate_shader(b.shader, "after pco_nir_lower_blend_f16sop");

   enum pco_f16sop_blend blend = PCO_F16SOP_BLEND_NONE;
   unsigned blends = 0, loads = 0;
   nir_foreach_block (block, b.impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         loads += intr->intrinsic == nir_intrinsic_load_output &&
                  nir_intrinsic_io_semantics(intr).fb_fetch_output;
         if (intr->intrinsic == nir_intrinsic_pack_pco &&
             nir_intrinsic_flags(intr)) {
            blend = nir_intrinsic_flags(intr);
            blends++;
         }
      }
   }

   /* nir_lower_blend has to skip what has been lowered, and only that. */
   CHECK(progress == (blend != PCO_F16SOP_BLEND_NONE));
   CHECK(blends == progress && loads == progress);
   CHECK(opts.rt[0].format == (progress ? PIPE_FORMAT_NONE : format));
   CHECK(b.shader->info.fs.uses_fbfetch_output == progress);
   CHECK(!progress ||
         !pco_nir_lower_blend_f16sop(b.shader, &opts, allow_untested));

   ralloc_free(b.shader);
   return blend;
}

static enum pco_f16sop_blend lower_blend(nir_lower_blend_options opts,
                                         bool const_alpha)
{
   return lower_blend_opt(opts, const_alpha, false);
}

static void test_lower_porter_duff(void)
{
   static const struct {
      const char *name;
      enum pco_f16sop_blend blend;
      nir_lower_blend_channel rgb, alpha;
      bool tested, const_alpha;
   } cases[] = {
      { "dst out",
        PCO_F16SOP_BLEND_DST_OUT,
        CHAN(ZERO, INV_SRC_ALPHA),
        CHAN(ZERO, INV_SRC_COLOR),
        .tested = true },
      { "dst in",
        PCO_F16SOP_BLEND_DST_IN,
        CHAN(ZERO, SRC_ALPHA),
        CHAN(ZERO, SRC_COLOR) },
      { "src out",
        PCO_F16SOP_BLEND_SRC_OUT,
        CHAN(INV_DST_ALPHA, ZERO),
        CHAN(INV_DST_COLOR, ZERO),
        .const_alpha = true },
      { "src in",
        PCO_F16SOP_BLEND_SRC_IN,
        CHAN(DST_ALPHA, ZERO),
        CHAN(DST_COLOR, ZERO) },
      { "dst over",
        PCO_F16SOP_BLEND_DST_OVER,
        CHAN(INV_DST_ALPHA, ONE),
        CHAN(INV_DST_COLOR, ONE) },
   };
   static const enum pipe_format formats[] = {
      PIPE_FORMAT_R8G8B8A8_UNORM,
      PIPE_FORMAT_B8G8R8A8_UNORM,
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      const nir_lower_blend_channel rgb = cases[i].rgb, alpha = cases[i].alpha;
      const enum pco_f16sop_blend blend = cases[i].blend;
      test_case = cases[i].name;

      for (unsigned f = 0; f < ARRAY_SIZE(formats); ++f) {
         nir_lower_blend_options opts = blend_options(formats[f], rgb, rgb);

         CHECK(lower_blend_opt(opts, false, true) == blend);
         CHECK(lower_blend_opt(opts, false, false) ==
               (cases[i].tested ? blend : PCO_F16SOP_BLEND_NONE));
         CHECK(lower_blend_opt(opts, true, true) ==
               (cases[i].const_alpha ? blend : PCO_F16SOP_BLEND_NONE));

         /* Color factors are the same thing for alpha, but not for color. */
         opts = blend_options(formats[f], rgb, alpha);
         CHECK(lower_blend_opt(opts, false, true) == blend);
         opts = blend_options(formats[f], alpha, rgb);
         CHECK(lower_blend_opt(opts, false, true) != blend);

         opts.rt[0] = blend_options(formats[f], rgb, rgb).rt[0];
         opts.rt[0].alpha = (nir_lower_blend_channel)CHAN(ONE, ZERO);
         CHECK(!lower_blend_opt(opts, false, true));
      }

      CHECK(!lower_blend_opt(blend_options(PIPE_FORMAT_R8G8B8A8_SRGB, rgb, rgb),
                             false,
                             true));
      CHECK(!lower_blend_opt(blend_options(PIPE_FORMAT_R16G16B16A16_FLOAT,
                                           rgb,
                                           rgb),
                             false,
                             true));
   }
   test_case = NULL;
}

static void test_lower_blend(void)
{
   static const enum pipe_format formats[] = {
      PIPE_FORMAT_R8G8B8A8_UNORM,
      PIPE_FORMAT_B8G8R8A8_UNORM,
   };
   const nir_lower_blend_channel alpha = CHAN(SRC_ALPHA, INV_SRC_ALPHA);
   const nir_lower_blend_channel premul = CHAN(ONE, INV_SRC_ALPHA);
   const nir_lower_blend_channel mulinv = CHAN(ZERO, INV_SRC_COLOR);
   const nir_lower_blend_channel keep = CHAN(ZERO, ONE);
   const nir_lower_blend_channel add = CHAN(ONE, ONE);

   for (unsigned i = 0; i < ARRAY_SIZE(formats); ++i) {
      test_case = util_format_short_name(formats[i]);
#define LOWER(rgb, a) lower_blend(blend_options(formats[i], rgb, a), false)
      CHECK(LOWER(alpha, alpha) == PCO_F16SOP_BLEND_ALPHA);
      CHECK(LOWER(premul, premul) == PCO_F16SOP_BLEND_PREMUL);
      CHECK(LOWER(mulinv, mulinv) == PCO_F16SOP_BLEND_MULINV);
      CHECK(LOWER(alpha, premul) == PCO_F16SOP_BLEND_ALPHA_PREMUL_A);
      CHECK(LOWER(mulinv, keep) == PCO_F16SOP_BLEND_MULINV_KEEP_A);
      CHECK(LOWER(alpha, keep) == PCO_F16SOP_BLEND_NONE);
      CHECK(LOWER(add, add) == PCO_F16SOP_BLEND_NONE);
      CHECK(LOWER(alpha, add) == PCO_F16SOP_BLEND_NONE);
      CHECK(LOWER(premul, alpha) == PCO_F16SOP_BLEND_NONE);
#undef LOWER

      /* A constant source alpha only matters if it's a blend factor. */
      CHECK(!lower_blend(blend_options(formats[i], alpha, alpha), true));
      CHECK(!lower_blend(blend_options(formats[i], alpha, premul), true));
      CHECK(!lower_blend(blend_options(formats[i], mulinv, mulinv), true));
      CHECK(lower_blend(blend_options(formats[i], mulinv, keep), true) ==
            PCO_F16SOP_BLEND_MULINV_KEEP_A);
   }

   test_case = "unsupported blending";
   CHECK(!lower_blend(blend_options(PIPE_FORMAT_R8G8B8A8_SRGB, alpha, alpha),
                      false));
   CHECK(!lower_blend(blend_options(PIPE_FORMAT_R8G8B8X8_UNORM, alpha, alpha),
                      false));
   CHECK(!lower_blend(blend_options(PIPE_FORMAT_R16G16B16A16_FLOAT,
                                    alpha,
                                    alpha),
                      false));

   nir_lower_blend_options opts =
      blend_options(PIPE_FORMAT_R8G8B8A8_UNORM, alpha, alpha);
   opts.rt[0].colormask = 0x7;
   CHECK(!lower_blend(opts, false));

   opts = blend_options(PIPE_FORMAT_R8G8B8A8_UNORM, alpha, alpha);
   opts.rt[0].rgb.func = PIPE_BLEND_SUBTRACT;
   CHECK(!lower_blend(opts, false));

   opts = blend_options(PIPE_FORMAT_R8G8B8A8_UNORM, alpha, alpha);
   opts.rt[0].advanced_blend = true;
   CHECK(!lower_blend(opts, false));

   opts = blend_options(PIPE_FORMAT_R8G8B8A8_UNORM, alpha, alpha);
   opts.logicop_enable = true;
   CHECK(!lower_blend(opts, false));
   test_case = NULL;
}

static void test_pack_unpack(void)
{
   test_case = "pack/unpack";
   nir_builder b = blend_shader(false);
   const enum pipe_format rgba8 = PIPE_FORMAT_R8G8B8A8_UNORM;
   nir_def *packed = nir_load_preamble(&b, 1, 32, .base = 4);
   nir_def *rgba = nir_unpack_pco(&b, 4, packed, .format = rgba8);
   const unsigned bgra[] = { 2, 1, 0, 3 };

   nir_def *same = nir_pack_pco(&b, rgba, .format = rgba8);
   nir_def *swapped =
      nir_pack_pco(&b, nir_swizzle(&b, rgba, bgra, 4), .format = rgba8);
   nir_def *use = nir_iadd(&b, same, swapped);

   CHECK(pco_nir_opt_pack_unpack(b.shader));
   CHECK(nir_def_as_alu(use)->src[0].src.ssa == packed);
   CHECK(nir_def_as_alu(use)->src[1].src.ssa == swapped);
   CHECK(!pco_nir_opt_pack_unpack(b.shader));
   ralloc_free(b.shader);
   test_case = NULL;
}

/* The words of each kind of blending are the ones which ran on a GE8320, except
 * the last one of "alpha, premul a": its first half comes from "alpha", and the
 * other one is the second half of another word which ran too. The ones after
 * "dst out" haven't run yet: they come from a model of the instructions, which
 * gives results within 1 LSB of the exact ones.
 */
static void test_blend_words(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      enum pco_f16sop_blend blend;
      const char *words[2];
      int8_t srcs[6]; /* Index in r, g, b, a, dst; -1 is zero. */
   } cases[] = {
      { "alpha",
        PCO_F16SOP_BLEND_ALPHA,
        { "84777745c0fa283940000d", "847777e5c0fa4a7b400007" },
        { 4, 0, 1, 2, 3, -1 } },
      { "premul",
        PCO_F16SOP_BLEND_PREMUL,
        { "8488880f46f0a8b950000f734200" },
        { 4, 1, 0, 3, 2, 3 } },
      { "mulinv",
        PCO_F16SOP_BLEND_MULINV,
        { "8472430f46f0a8b94000cf995900" },
        { 4, 0, 1, 3, 2, -1 } },
      { "alpha, premul a",
        PCO_F16SOP_BLEND_ALPHA_PREMUL_A,
        { "84777745c0fa283940000d", "847797edc0fa4a7b400007" },
        { 4, 0, 1, 2, 3, -1 } },
      { "mulinv, keep a",
        PCO_F16SOP_BLEND_MULINV_KEEP_A,
        { "8472430f46f0a8b94000cf995900" },
        { 4, 0, 1, -1, 2, -1 } },
      { "dst out",
        PCO_F16SOP_BLEND_DST_OUT,
        { "8472430f46f0a8b94000cf995900" },
        { 4, 0, 1, 3, 2, -1 } },
      { "dst in",
        PCO_F16SOP_BLEND_DST_IN,
        { "8472430046f0a8b94000cf995900" },
        { 4, 0, 1, 3, 2, -1 } },
      { "src out",
        PCO_F16SOP_BLEND_SRC_OUT,
        { "84bbbb0f46f078324000f8995900" },
        { 4, 1, 3, -1, 2, 0 } },
      { "src in",
        PCO_F16SOP_BLEND_SRC_IN,
        { "84bbbb0046f078324000f8995900" },
        { 4, 1, 3, -1, 2, 0 } },
      { "dst over",
        PCO_F16SOP_BLEND_DST_OVER,
        { "84b9b94fc0fa28394000ad", "84b9b9efc0fa4a7b4000a7" },
        { 4, 0, 1, 2, 3, -1 } },
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                     pco_nir_options(),
                                                     "f16sop");
      nir_def *comps[5];
      for (unsigned c = 0; c < ARRAY_SIZE(comps); ++c)
         comps[c] = nir_load_preamble(&b, 1, 32, .base = c);

      nir_frag_store_pco(&b,
                         nir_pack_pco(&b,
                                      nir_vec(&b, comps, 5),
                                      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
                                      .flags = cases[i].blend),
                         .base = 0);
      nir_validate_shader(b.shader, cases[i].name);

      pco_data data = { 0 };
      data.common.preamble.count = 5;
      data.common.shareds = 5;
      data.fs.outputs[FRAG_RESULT_DATA0].count = 1;
      pco_shader *shader = pco_trans_nir(ctx, b.shader, &data, b.shader);

      /* Find where each source comes from before the registers are allocated. */
      const pco_instr *prev = NULL;
      pco_foreach_instr_in_func (instr, pco_entrypoint(shader)) {
         if (!pco_op_is_f16sop(instr->op))
            continue;

         for (unsigned s = 0; s < ARRAY_SIZE(cases[i].srcs); ++s) {
            const int8_t src = cases[i].srcs[s];
            if (src < 0) {
               CHECK(pco_refs_are_equal(instr->src[s], pco_zero, true));
            } else if (!s && prev) {
               /* Chained instructions keep updating the same color. */
               CHECK(instr->src[0].val == prev->dest[0].val);
            } else {
               const pco_instr *def = NULL;
               pco_foreach_instr_in_func (other, pco_entrypoint(shader)) {
                  if (other->num_dests == 1 && pco_ref_is_ssa(other->dest[0]) &&
                      other->dest[0].val == instr->src[s].val)
                     def = other;
               }
               CHECK(def && def->op == PCO_OP_COMP);
               CHECK(pco_ref_get_imm(def->src[1]) == src);
            }
         }
         prev = instr;
      }

      pco_process_ir(ctx, shader);
      pco_encode_ir(ctx, shader);

      const uint8_t *binary = pco_shader_binary_data(shader);
      unsigned count = 0;
      pco_foreach_igrp_in_func (group, pco_entrypoint(shader)) {
         const pco_instr *instr = group->instrs[PCO_OP_PHASE_0];
         if (!instr || !pco_op_is_f16sop(instr->op))
            continue;

         CHECK(count < ARRAY_SIZE(cases[i].words) && cases[i].words[count]);
         check_hex(binary + group->enc.offset + group->enc.len.hdr,
                   group->enc.len.instrs[PCO_OP_PHASE_0],
                   cases[i].words[count++]);

         for (unsigned s = 0; s < ARRAY_SIZE(group->srcs.s); ++s) {
            const pco_ref src = group->srcs.s[s];
            CHECK(pco_ref_get_reg_class(src) == PCO_REG_CLASS_TEMP ||
                  pco_refs_are_equal(src, pco_zero, true));
         }
         CHECK(pco_ref_get_reg_class(group->dests.w[0]) == PCO_REG_CLASS_TEMP);
      }
      CHECK(count == 1 + !!cases[i].words[1]);

      ralloc_free(shader);
      ralloc_free(b.shader);
   }
   test_case = NULL;
}

/* On by default; the option ends up in the disk cache key. */
static void test_option(void)
{
   test_case = "PCO_F16SOP";
   set_test_option("PCO_F16SOP", NULL);
   const uint32_t options = pco_get_perf_options();
   CHECK(options & PCO_PERF_F16SOP);
   set_test_option("PCO_F16SOP", "0");
   CHECK(pco_get_perf_options() == (options & ~PCO_PERF_F16SOP));
   set_test_option("PCO_F16SOP", "1");
   CHECK(pco_get_perf_options() == options);
   set_test_option("PCO_F16SOP", NULL);

   /* Off by default. */
   CHECK(!(options & PCO_PERF_F16SOP_UNTESTED));
   set_test_option("PCO_F16SOP_UNTESTED", "1");
   CHECK(pco_get_perf_options() == (options | PCO_PERF_F16SOP_UNTESTED));
   set_test_option("PCO_F16SOP_UNTESTED", NULL);
   test_case = NULL;
}

int main(void)
{
   struct pvr_device_info dev = { 0 };
   glsl_type_singleton_init_or_ref();
   pco_ctx *ctx = test_context("ge8320", &dev);

   test_goldens(ctx);
   test_fields(ctx);
   test_legalize(ctx);
   test_lower_blend();
   test_lower_porter_duff();
   test_pack_unpack();
   test_blend_words(ctx);
   test_option();

   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return 0;
}
