/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

static pco_builder make_builder(pco_ctx *ctx)
{
   static nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(ctx, &nir);
   b.func->parent_shader->is_legalized = true;
   return b;
}

static void finish_pair(pco_builder *b)
{
   /* Keep the pair away from end-of-program/cache-line padding. */
   pco_nop(b);
   pco_nop(b, .end = true);
}

static void validate_and_encode(pco_shader *shader, const char *label)
{
   pco_validate_shader(shader, label);
   pco_encode_ir(NULL, shader);
}

static void set_coissue(bool enabled)
{
   set_test_option("PCO_COISSUE", enabled ? "1" : "0");
}

static const struct test_alu scalar_pair[] = {
   ALU(FADD, 3, 1, 2, 7), ALU(FMUL, 6, 4, 5, 8),
};

static const char scalar_golden[] = "36b6004000c1a2c4a5408346";

static unsigned ref_mods(pco_ref ref)
{
   return (ref.abs ? TEST_ABS : 0) | (ref.neg ? TEST_NEG : 0) | (ref.flr ? TEST_FLR : 0);
}

static pco_shader *
build_pair(pco_ctx *ctx, const struct test_alu pair[2], pco_instr *instr[2])
{
   pco_builder b = make_builder(ctx);
   for (unsigned k = 0; k < 2; ++k)
      instr[k] = emit_test_alu(&b, &pair[k]);
   finish_pair(&b);
   return b.func->parent_shader;
}

static pco_igrp *
encode_pair(pco_ctx *ctx, const struct test_alu pair[2])
{
   pco_instr *instr[2];
   pco_shader *shader = build_pair(ctx, pair, instr);
   pco_validate_shader(shader, "before co-issue");
   CHECK(pco_group_instrs(shader) && count_igrps(instr[0]->parent_func) == 3);
   pco_igrp *group = instr[0]->parent_igrp;
   CHECK(group->hdr.oporg == PCO_OPORG_P0_P1 && group->hdr.da == 3);
   CHECK(group->variant.hdr == PCO_IGRP_HDR_MAIN);
   CHECK(group->enc.len.align_padding == 0);
   for (unsigned k = 0; k < 2; ++k) {
      enum pco_op_phase phase = k ? PCO_OP_PHASE_1 : PCO_OP_PHASE_0;
      pco_instr *op = instr[k];
      CHECK(group->instrs[phase] == op && op->parent_igrp == group);
      CHECK(op->phase == phase && pco_instr_get_sat(op) == pair[k].sat);
      CHECK(pco_ref_get_io(op->dest[0]) == PCO_IO_FT0 + k);
      CHECK(pco_ref_get_io(group->iss.is[4 + k]) == PCO_IO_FT0 + k);
      CHECK(group->dests.w[k].val == pair[k].dst);
      for (unsigned j = 0; j < op->num_srcs; ++j) {
         unsigned s = 3 * k + j;
         CHECK(pco_ref_get_io(op->src[j]) == PCO_IO_S0 + s);
         CHECK(ref_mods(op->src[j]) == pair[k].mods[j]);
         CHECK(group->srcs.s[s].val == pair[k].src[j]);
         CHECK(!pco_ref_has_mods_set(group->srcs.s[s]));
      }
      if (op->num_srcs == 2)
         CHECK(pco_ref_is_null(group->srcs.s[3 * k + 2]));
   }
   validate_and_encode(shader, "after co-issue");
   return group;
}

static void test_goldens(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      struct test_alu pair[2];
      const char *hex;
   } cases[] = {
      { "scalar modifiers",
        { ALU_MOD(FADD, 3, 1, 2, 0, TEST_NEG | TEST_ABS, TEST_ABS, 0, true),
          ALU_MOD(FMUL, 6, 4, 5, 0, TEST_FLR, TEST_ABS, 0, false) },
        "36b600431ec1a2c4a5408346" },
      { "P0 FMAD",
        { ALU_MOD(FMAD, 3, 1, 2, 7, TEST_NEG | TEST_ABS, 0, TEST_NEG, true),
          ALU(FMUL, 6, 4, 5, 0) },
        "37b60040cfc1620047c4a5408346" },
      { "P1 FMAD",
        { ALU(FADD, 3, 1, 2, 0),
          ALU_MOD(FMAD, 6, 4, 5, 8, 0, TEST_NEG | TEST_ABS, TEST_FLR, true) },
        "38b600d10e00c1a2c4650048408346ff" },
      { "wide binary sources",
        { ALU(FADD, 128, 64, 32, 0), ALU(FMUL, 65, 127, 33, 0) },
        "38b6004000c0e005ffe1054080c109ff" },
      { "wide P0 FMAD source 2",
        { ALU(FMAD, 3, 1, 2, 64), ALU(FMAD, 6, 4, 5, 63) },
        "39b600c0c0c162804020c465007f408346ff" },
      { "wide P1 FMAD source 2",
        { ALU(FMAD, 3, 1, 2, 63), ALU(FMAD, 6, 4, 5, 64) },
        "39b600c0c0c162007fc465804020408346ff" },
      { "highest GE8320 TEMP operands",
        { ALU(FMAD, 245, 247, 246, 243),
          ALU(FMAD, 244, 242, 241, 240) },
        "3ab600c0c0f776877363f27187706340f5f419ff" },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_igrp *group = encode_pair(ctx, cases[i].pair);
      pco_shader *shader = group->parent_func->parent_shader;
      const char *hex = cases[i].hex;
      const size_t len = strlen(hex);
      CHECK(group->enc.len.total * 2 == len);
      CHECK(group->enc.len.word_padding == !strcmp(hex + len - 2, "ff"));
      check_hex(pco_shader_binary_data(shader), group->enc.len.total, hex);
      ralloc_free(shader);
   }
}

static void test_combos_and_ext(pco_ctx *ctx)
{
   static const enum pco_op ops[] = { PCO_OP_FADD, PCO_OP_FMUL, PCO_OP_FMAD };
   test_case = "opcode combinations";
   for (unsigned i = 0; i < ARRAY_SIZE(ops); ++i) {
      for (unsigned j = 0; j < ARRAY_SIZE(ops); ++j) {
         struct test_alu pair[2];
         memcpy(pair, scalar_pair, sizeof(pair));
         pair[0].op = ops[i];
         pair[1].op = ops[j];
         pco_igrp *group = encode_pair(ctx, pair);
         ralloc_free(group->parent_func->parent_shader);
      }
   }

   /* Each FMAD extension field in isolation, in both phases. */
   static const struct {
      unsigned src, mod, byte;
   } cases[] = { { 0, 0, 0 }, { 1, TEST_ABS, 8 }, { 1, TEST_NEG, 4 },
                 { 2, TEST_FLR, 2 }, { 2, TEST_ABS, 1 } };
   test_case = "FMAD extension bits";
   for (unsigned k = 0; k < 2; ++k) {
      enum pco_op_phase phase = k ? PCO_OP_PHASE_1 : PCO_OP_PHASE_0;
      for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
         struct test_alu pair[2];
         memcpy(pair, scalar_pair, sizeof(pair));
         pair[0].op = pair[1].op = PCO_OP_FMAD;
         pair[k].mods[cases[i].src] = cases[i].mod;
         pco_igrp *group = encode_pair(ctx, pair);
         pco_shader *shader = group->parent_func->parent_shader;
         const uint8_t *bytes = pco_shader_binary_data(shader);
         unsigned pos = group->enc.len.hdr + (k ? 0 : group->enc.len.instrs[PCO_OP_PHASE_1]);
         CHECK(group->variant.instr[phase].main == (i ? PCO_MAIN_FMAD_EXT : PCO_MAIN_FMAD));
         CHECK(group->enc.len.instrs[phase] == (i ? 2 : 1));
         CHECK(bytes[pos] == (i ? 0xd0 : 0xc0));
         if (i)
            CHECK(bytes[pos + 1] == cases[i].byte);
         ralloc_free(shader);
      }
   }
}

static void test_record_limits(pco_ctx *ctx)
{
   /* Record transitions, indexed by class, phase, and side of the edge. */
   enum { TWO_SMALL, TWO_WIDE, THREE, DEST };
   static const unsigned variants[][2][2] = {
      [TWO_SMALL] = { { PCO_SRC_2LO_1B6I_1B5I, PCO_SRC_2LO_2B7I_2B7I_2M },
                      { PCO_SRC_2UP_1B6I_1B5I, PCO_SRC_2UP_2B7I_2B7I } },
      [TWO_WIDE] = { { PCO_SRC_2LO_2B7I_2B7I_2M, PCO_SRC_2LO_3B11I_2B8I_3M },
                     { PCO_SRC_2UP_2B7I_2B7I, PCO_SRC_2UP_3B11I_2B8I } },
      [THREE] = { { PCO_SRC_3LO_2B7I_2B7I_2B6I_2M, PCO_SRC_3LO_3B8I_2B8I_3B8I_3M },
                  { PCO_SRC_3UP_2B7I_2B7I_2B6I, PCO_SRC_3UP_3B8I_2B8I_2B8I } },
   };
   static const struct { unsigned src, edge, kind; } cases[] = {
      { 0, 63, TWO_SMALL }, { 1, 31, TWO_SMALL },
      { 0, 127, TWO_WIDE }, { 1, 127, TWO_WIDE },
      { 0, 127, THREE }, { 1, 127, THREE }, { 2, 63, THREE }, { 0, 127, DEST },
   };
   for (unsigned k = 0; k < 2; ++k) {
      for (unsigned above = 0; above < 2; ++above) {
         for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
            const bool dst = cases[i].kind == DEST;
            test_case = dst ? "destination record boundary" : "source record boundary";
            struct test_alu pair[2];
            memcpy(pair, scalar_pair, sizeof(pair));
            if (cases[i].kind == THREE)
               pair[k].op = PCO_OP_FMAD;
            if (dst)
               pair[k].dst = (k ? 63 : cases[i].edge) + above;
            else
               pair[k].src[cases[i].src] = cases[i].edge + above;
            pco_igrp *g = encode_pair(ctx, pair);
            if (dst) {
               CHECK(g->variant.dest == (above ? PCO_DST_2_3B8I_3B8I : PCO_DST_2_1B7I_1B6I));
            } else {
               unsigned variant = k ? g->variant.upper_src : g->variant.lower_src;
               CHECK(variant == variants[cases[i].kind][k][above]);
            }
            ralloc_free(g->parent_func->parent_shader);
         }
      }
   }
}

static void test_dispatch(pco_ctx *ctx, pco_ctx *other_gpu)
{
   static const struct {
      const char *name;
      mesa_shader_stage stage;
      bool wide, internal, unlegalized, preamble, other, no_ctx;
   } cases[] = {
      { "GE8320 FS", MESA_SHADER_FRAGMENT, .wide = true },
      { "GE8320 VS", MESA_SHADER_VERTEX, .wide = true },
      { "excluded compute", MESA_SHADER_COMPUTE },
      { "excluded internal", MESA_SHADER_FRAGMENT, .internal = true },
      { "excluded non-legalized", MESA_SHADER_FRAGMENT, .unlegalized = true },
      { "excluded preamble", MESA_SHADER_FRAGMENT, .preamble = true },
      { "excluded other-GPU", MESA_SHADER_FRAGMENT, .other = true },
      { "excluded context-less", MESA_SHADER_FRAGMENT, .no_ctx = true },
   };
   static const struct test_alu operands[] = {
      ALU(FADD, 3, 1, 2, 7), ALU(FADD, 32, 1, 2, 7),
      ALU_MOD(FADD, 3, 1, 2, 7, TEST_ABS, 0, 0, false),
      ALU(FMAD, 3, 1, 2, 7),
      ALU_MOD(FADD, 3, 1, 2, 7, 0, 0, 0, true),
   };
   char label[80];
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      for (unsigned kind = 0; kind < ARRAY_SIZE(operands); ++kind) {
         struct test_binary baseline;
         const char *const modes[] = { "0", NULL, "1" };
         for (unsigned mode = 0; mode < ARRAY_SIZE(modes); ++mode) {
            const bool enabled = mode != 0;
            set_test_option("PCO_COISSUE", modes[mode]);
            pco_ctx *case_ctx = cases[i].other ? other_gpu : cases[i].no_ctx ? NULL : ctx;
            pco_builder b = make_builder(case_ctx);
            pco_shader *shader = b.func->parent_shader;
            shader->stage = cases[i].stage;
            shader->is_internal = cases[i].internal;
            shader->is_legalized = !cases[i].unlegalized;
            if (cases[i].preamble)
               b.func->type = PCO_FUNC_TYPE_PREAMBLE;
            snprintf(label, sizeof(label), "%s: operand row %u, option %s",
                     cases[i].name, kind, modes[mode] ? modes[mode] : "unset");
            test_case = label;
            emit_test_alu(&b, &operands[kind]);
            emit_test_alu(&b, &scalar_pair[1]);
            finish_pair(&b);
            CHECK(pco_group_instrs(shader));
            const bool paired = enabled && cases[i].wide;
            CHECK(count_igrps(b.func) == (paired ? 3 : 4));
            pco_encode_ir(NULL, shader);
            if (!mode) {
               capture_binary(&baseline, shader);
            } else if (!paired) {
               check_binary(&baseline, shader);
            } else if (!kind) {
               const unsigned size = (sizeof(scalar_golden) - 1) / 2;
               CHECK(pco_shader_binary_size(shader) >= size);
               check_hex(pco_shader_binary_data(shader), size, scalar_golden);
            }
            ralloc_free(shader);
         }
      }
   }
   test_case = "coissue dispatch";
}

static pco_shader *
check_pairing(pco_instr *const instr[2], bool paired)
{
   pco_shader *shader = instr[0]->parent_func->parent_shader;
   CHECK(pco_group_instrs(shader));
   CHECK((instr[0]->parent_igrp == instr[1]->parent_igrp) == paired);
   return shader;
}

static void test_hazards(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      unsigned dst, src0, src2;
      bool paired;
   } cases[] = {
      { "RAR", 6, 1, 8, true }, { "RAW", 6, 3, 8 }, { "WAR", 1, 4, 8 },
      { "WAW", 3, 4, 8 }, { "RAW through modified source 2", 6, 4, 3 },
      { "WAR through modified source 2", 7, 4, 8 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      struct test_alu pair[] = {
         { PCO_OP_FMAD, 3, { 1, 2, 7 }, { 0, 0, TEST_NEG } },
         { PCO_OP_FMAD, cases[i].dst, { cases[i].src0, 5, cases[i].src2 },
           { 0, 0, TEST_ABS } },
      };
      pco_instr *instr[2];
      build_pair(ctx, pair, instr);
      ralloc_free(check_pairing(instr, cases[i].paired));
   }
}

static void test_rejections(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      enum pco_op_mod mod;
      unsigned value;
   } cases[] = {
      { "end", PCO_OP_MOD_END, 1 }, { "atom", PCO_OP_MOD_ATOM, 1 },
      { "olchk", PCO_OP_MOD_OLCHK, 1 }, { "repeat", PCO_OP_MOD_RPT, 2 },
      { "exec condition", PCO_OP_MOD_EXEC_CND, PCO_EXEC_CND_E1_Z1 },
      { "FMAD LP", PCO_OP_MOD_LP, 1 },
   };
   static const struct test_alu pair[] = {
      ALU(FMAD, 3, 1, 2, 7), ALU(FMAD, 6, 4, 5, 8),
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_instr *instr[2];
      build_pair(ctx, pair, instr);
      pco_instr *a = instr[0];
      pco_instr_set_mod(a, cases[i].mod, cases[i].value);
      pco_shader *shader = check_pairing(instr, false);
      if (cases[i].mod == PCO_OP_MOD_LP) {
         CHECK(a->parent_igrp->variant.instr[PCO_OP_PHASE_0].main == PCO_MAIN_FMAD_EXT);
         pco_encode_ir(NULL, shader);
         const uint8_t *bytes = pco_shader_binary_data(shader);
         CHECK(bytes[a->parent_igrp->enc.len.hdr + 1] == 0x10);
      }
      ralloc_free(shader);
   }

   test_case = "GE8320 physical TEMP limit";
   const unsigned temps = rogue_get_temps(ctx->dev_info);
   CHECK(temps == 248);
   for (unsigned k = 0; k < 2; ++k) {
      for (unsigned j = 0; j < 4; ++j) {
         for (unsigned above = 0; above < 2; ++above) {
            pco_instr *instr[2];
            build_pair(ctx, pair, instr);
            pco_ref *ref = j ? &instr[k]->src[j - 1] : &instr[k]->dest[0];
            *ref = temp(temps - 1 + above);
            ralloc_free(check_pairing(instr, !above));
         }
      }
   }
}

static void test_skip_next(pco_ctx *ctx)
{
   static const struct { const char *name; bool wide, split; } cases[] = {
      { "cross-block skip target through empty blocks", false, true },
      { "local wide skip", true, false }, { "cross-block wide skip", true, true },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      bool wide = cases[i].wide;
      pco_builder b = make_builder(wide ? ctx : NULL);
      pco_func *func = b.func;
      pco_instr *branch = pco_br_skip_next(&b);
      if (cases[i].split) {
         add_block(func);
         b = add_block(func);
      }
      pco_instr *skip = wide ? pco_fmad(&b, temp(3), temp(1), temp(2), temp(7)) :
                               emit_test_alu(&b, &scalar_pair[0]);
      pco_instr *target, *paired = NULL;
      if (wide) {
         target = pco_fmad(&b, temp(6), temp(4), temp(5), temp(8));
         paired = pco_fmul(&b, temp(10), temp(11), temp(12));
         finish_pair(&b);
      } else {
         add_block(func);
         b = add_block(func);
         target = pco_fmul(&b, temp(6), temp(4), temp(5), .end = true);
      }
      CHECK(pco_group_instrs(func->parent_shader));
      if (wide) {
         CHECK(count_igrps(func) == 5);
         CHECK(skip->parent_igrp != target->parent_igrp);
         CHECK(target->parent_igrp == paired->parent_igrp);
      } else {
         CHECK(pco_next_igrp(branch->parent_igrp) == skip->parent_igrp);
         CHECK(pco_next_igrp(skip->parent_igrp) == target->parent_igrp);
         CHECK(pco_prev_igrp(target->parent_igrp) == skip->parent_igrp);
      }
      pco_encode_ir(NULL, func->parent_shader);
      check_skip_offset(func->parent_shader, branch->parent_igrp, target->parent_igrp);
      ralloc_free(func->parent_shader);
   }
}

static void test_banked_bypass(pco_ctx *ctx)
{
   enum { PAIR, OFF, INTERNAL, RAW, UPPER_C, UPPER_COEFF, NEITHER_P1 };
   static const char *const names[] = {
      "banked MBYP", "banked MBYP disabled", "internal MBYP", "MBYP RAW",
      "upper C bank overflow (swapped)", "upper C coefficient port (swapped)",
      "neither fits P1",
   };
   for (unsigned i = 0; i < ARRAY_SIZE(names); ++i) {
      test_case = names[i];
      set_coissue(i != OFF);
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      shader->is_internal = i == INTERNAL;
      pco_ref src = pco_ref_hwreg(10, PCO_REG_CLASS_SHARED);
      pco_ref move_src = i == RAW ? temp(4) : pco_ref_neg(src);
      pco_instr *mad, *move;
      if (i == UPPER_C || i == UPPER_COEFF) {
         /* Both addends are legal at S2, but SH exceeds the bank bits
          * at S5 and COEFF has no S5 port even though its bank fits.
          * Swapping places mad in P0 and move in P1. */
         pco_ref addend = i == UPPER_C ? src : pco_ref_hwreg(0, PCO_REG_CLASS_COEFF);
         move = pco_mbyp(&b, temp(10), move_src);
         mad = pco_fmad(&b, temp(4), src, temp(1), addend);
      } else if (i == NEITHER_P1) {
         /* Both instructions require S2 for their addend, so neither fits P1. */
         move = pco_fmad(&b, temp(10), temp(5), temp(6), src);
         mad = pco_fmad(&b, temp(4), temp(7), temp(8), pco_ref_hwreg(0, PCO_REG_CLASS_COEFF));
      } else {
         mad = pco_fmad(&b, temp(4), src, temp(1), temp(2));
         move = pco_mbyp(&b, temp(10), move_src);
      }
      finish_pair(&b);
      CHECK(pco_group_instrs(shader));
      const bool expect_pair = (i == PAIR || i == UPPER_C || i == UPPER_COEFF);
      CHECK((mad->parent_igrp == move->parent_igrp) == expect_pair);
      if (expect_pair) {
         pco_igrp *group = mad->parent_igrp;
         CHECK(group->hdr.oporg == PCO_OPORG_P0_P1);
         CHECK(mad->phase == PCO_OP_PHASE_0);
         CHECK(move->phase == PCO_OP_PHASE_1 && move->src[0].neg);
         CHECK(pco_ref_get_io(move->src[0]) == PCO_IO_S3);
         CHECK(group->srcs.s[3].reg_class == PCO_REG_CLASS_SHARED);
         CHECK(!pco_ref_has_mods_set(group->srcs.s[3]));
      }
      validate_and_encode(shader, "after banked bypass");
      ralloc_free(shader);
   }
}

enum lookahead_fixture { PHONG, BLINN, VERTEX };

static pco_func *
lookahead_fixture(pco_ctx *ctx, enum lookahead_fixture fixture, bool enabled,
                  bool prescheduled)
{
   set_coissue(enabled);
   pco_builder b = make_builder(ctx);
   pco_shader *shader = b.func->parent_shader;
   if (fixture == VERTEX)
      shader->stage = MESA_SHADER_VERTEX;

   /* Two windows: reflection components sharing 2*dot(N,L) alongside
    * diffuse (Phong), two independent dot chains for N.L/N.H (Blinn), or
    * two row-dot chains per column pair of a matrix-vector transform. */
   for (unsigned j = 0; j < 2; j++) {
      pco_ref xy[] = { temp(4 + 2 * j), temp(5 + 2 * j) };
      pco_ref w[] = { temp(8), temp(9), temp(10), temp(11) };
      if (fixture == VERTEX) {
         for (unsigned k = 0; k < ARRAY_SIZE(xy); ++k)
            xy[k] = pco_ref_hwreg(2 * j + k, PCO_REG_CLASS_VTXIN);
         for (unsigned k = 0; k < ARRAY_SIZE(w); ++k)
            w[k] = pco_ref_hwreg(2 * j + k, PCO_REG_CLASS_SHARED);
      }
      const bool phong = fixture == PHONG;
      const struct { pco_ref src1, src2; bool sat; } rows[] = {
         { xy[0], pco_ref_null() },
         { phong ? temp(0) : xy[1], phong ? pco_ref_neg(temp(12)) : temp(0) },
         { phong ? temp(0) : xy[0], phong ? pco_ref_neg(temp(13)) : pco_ref_null() },
         { xy[1], phong ? pco_ref_null() : temp(2), .sat = phong },
      };
      const unsigned order[] = { 0, prescheduled ? (phong ? 3 : 2) : 1,
                                 prescheduled ? 1 : 2, prescheduled && phong ? 2 : 3 };
      for (unsigned k = 0; k < ARRAY_SIZE(order); k++) {
         const unsigned i = order[k];
         if (pco_ref_is_null(rows[i].src2))
            pco_fmul(&b, temp(i), w[i], rows[i].src1, .sat = rows[i].sat);
         else
            pco_fmad(&b, temp(i), w[i], rows[i].src1, rows[i].src2);
      }
      /* Consumers keep the windows separate. */
      static const struct test_alu consumers[] = { ALU(FADD, 0, 1, 3, 0), ALU(FADD, 1, 0, 2, 0) };
      for (unsigned i = 0; i < ARRAY_SIZE(consumers); i++)
         emit_test_alu(&b, &consumers[i]);
   }
   finish_pair(&b);
   pco_validate_shader(shader, "before lookahead");
   CHECK(pco_group_instrs(shader));
   validate_and_encode(shader, "after lookahead");
   return b.func;
}

static unsigned count_fixture_temps(pco_func *func)
{
   /* The post-RA footprint is the highest encoded TEMP plus one. */
   unsigned temps = 0;
   pco_foreach_igrp_in_func (igrp, func) {
      const struct { const pco_ref *refs; unsigned count; } operands[] = {
         { igrp->srcs.s, ARRAY_SIZE(igrp->srcs.s) },
         { igrp->dests.w, ARRAY_SIZE(igrp->dests.w) },
      };
      for (unsigned i = 0; i < ARRAY_SIZE(operands); i++)
         for (unsigned j = 0; j < operands[i].count; j++) {
            pco_ref ref = operands[i].refs[j];
            if (pco_ref_is_hwreg(ref) && ref.reg_class == PCO_REG_CLASS_TEMP)
               temps = MAX2(temps, ref.val + 1);
         }
   }
   return temps;
}

static void test_lookahead(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      unsigned bytes, temps;
   } cases[] = { [PHONG] = { "Phong", 112, 14 },
                 [BLINN] = { "Blinn-Phong", 112, 12 },
                 [VERTEX] = { "vertex rows", 120, 4 } };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_func *func[3];
      for (unsigned mode = 0; mode < ARRAY_SIZE(func); mode++)
         func[mode] = lookahead_fixture(ctx, i, mode != 0, mode == 2);
      pco_shader *base = func[0]->parent_shader, *wide = func[1]->parent_shader;
      pco_shader *ref = func[2]->parent_shader;
      const unsigned size = pco_shader_binary_size(wide);
      CHECK(pco_shader_binary_size(base) > size);
      CHECK(size == cases[i].bytes && size == pco_shader_binary_size(ref));
      CHECK(memcmp(pco_shader_binary_data(wide), pco_shader_binary_data(ref), size) == 0);
      for (unsigned mode = 0; mode < 2; mode++) {
         CHECK(count_fixture_temps(func[mode]) == cases[i].temps);
         CHECK(count_igrps(func[mode]) == (mode ? 10 : 14));
      }
      for (unsigned mode = 0; mode < ARRAY_SIZE(func); mode++)
         ralloc_free(func[mode]->parent_shader);
   }
}

static void test_lookahead_barriers(pco_ctx *ctx)
{
   enum { RAW, WAR, WAW, WAIT, SAMPLE, REPEAT, BRANCH, SKIP_TARGET, BLOCK };
   static const char *const names[] = {
      "lookahead RAW", "lookahead WAR", "lookahead WAW", "lookahead wait",
      "lookahead sample", "lookahead repeat", "lookahead branch",
      "lookahead skip target", "lookahead block boundary",
   };
   for (unsigned mode = 0; mode < ARRAY_SIZE(names); ++mode) {
      test_case = names[mode];
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      if (mode == SKIP_TARGET)
         pco_br_skip_next(&b);
      pco_instr *a = pco_fmul(&b, temp(0), temp(4), temp(5));
      pco_instr *mid = pco_fadd(&b, temp(1), temp(0), temp(6),
                               .rpt = mode == REPEAT ? 2 : 1);
      if (mode == SAMPLE) {
         emit_test_sample(&b, PCO_DRC_0, 10, 4, 10, 20, 1, false);
      }
      if (mode == WAIT || mode == SAMPLE)
         pco_wdf(&b, pco_ref_drc(PCO_DRC_0));
      if (mode == BRANCH)
         pco_br_skip_next(&b);
      if (mode == BLOCK)
         b = add_block(b.func);
      pco_instr *c = pco_fmul(&b, temp(mode == WAR ? 6 : mode == WAW ? 1 : 2),
                             temp(mode == RAW ? 1 : 7), temp(8));
      pco_fadd(&b, temp(3), c->dest[0], temp(9));
      finish_pair(&b);
      CHECK(pco_group_instrs(shader));
      CHECK(a->parent_igrp != c->parent_igrp);
      CHECK(pco_next_igrp(a->parent_igrp) == mid->parent_igrp);
      validate_and_encode(shader, "after lookahead barrier");
      ralloc_free(shader);
   }
}

static void test_c3_alu_p2_cmp(pco_ctx *ctx)
{
   set_coissue(true);

   /* 1. BCMP P0=fmul, true=s2 (single write when cmp dst == alu dst). */
   {
      test_case = "C3 BCMP P0=fmul true=s2 single-write";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *mul = pco_fmul(&b, temp(9), temp(7), temp(3));
      pco_bcmp(&b, temp(9), temp(9), temp(10),
               .tst_op_main = PCO_TST_OP_MAIN_LESS,
               .tst_type_main = PCO_TST_TYPE_MAIN_F32);
      finish_pair(&b);

      CHECK(pco_group_instrs(shader));
      CHECK(count_igrps(b.func) == 3);
      pco_igrp *g = mul->parent_igrp;
      CHECK(g->hdr.oporg == PCO_OPORG_P0_P1_P2);
      CHECK(g->hdr.w0p && !g->hdr.w1p && g->hdr.da == 9);
      CHECK(g->instrs[PCO_OP_PHASE_0] == mul);
      CHECK(g->instrs[PCO_OP_PHASE_1]->op == PCO_OP_MBYP);
      CHECK(g->instrs[PCO_OP_PHASE_2_TST]->op == PCO_OP_TST);
      CHECK(pco_instr_get_tst_op_main(g->instrs[PCO_OP_PHASE_2_TST]) ==
            PCO_TST_OP_MAIN_LESS);
      CHECK(g->instrs[PCO_OP_PHASE_2_PCK]->op == PCO_OP_PCK);
      CHECK(pco_ref_get_io(g->iss.is[0]) == PCO_IO_S2);
      CHECK(pco_refs_are_equal(g->srcs.s[2], pco_true, true));
      CHECK(g->dests.w[0].val == 9 && pco_ref_is_null(g->dests.w[1]));
      validate_and_encode(shader, "after C3 bcmp s2");
      ralloc_free(shader);
   }

   /* 2. BCMP P0=fmul, true=s2, w1=ft0 (dual write when cmp dst != alu dst). */
   {
      test_case = "C3 BCMP P0=fmul true=s2 dual-write w1=ft0";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *mul = pco_fmul(&b, temp(9), temp(7), temp(3));
      pco_bcmp(&b, temp(11), temp(9), temp(10),
               .tst_op_main = PCO_TST_OP_MAIN_LESS,
               .tst_type_main = PCO_TST_TYPE_MAIN_F32);
      finish_pair(&b);

      CHECK(pco_group_instrs(shader));
      CHECK(count_igrps(b.func) == 3);
      pco_igrp *g = mul->parent_igrp;
      CHECK(g->hdr.oporg == PCO_OPORG_P0_P1_P2);
      CHECK(g->hdr.w0p && g->hdr.w1p && g->hdr.da == 9);
      CHECK(pco_ref_get_io(g->iss.is[0]) == PCO_IO_S2);
      CHECK(pco_ref_get_io(g->iss.is[5]) == PCO_IO_FT0);
      CHECK(g->dests.w[0].val == 11 && g->dests.w[1].val == 9);
      validate_and_encode(shader, "after C3 bcmp s2 dual");
      ralloc_free(shader);
   }

   /* 3. BCMP P0=fmad, true=s5, w1=ft0 (s4=sc0, s5=sc143, is0=s5). */
   {
      test_case = "C3 BCMP P0=fmad true=s5 dual-write";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *mad = pco_fmad(&b, temp(9), temp(1), temp(2),
                                pco_ref_hwreg(4, PCO_REG_CLASS_SHARED));
      pco_bcmp(&b, temp(11), temp(10), temp(9),
               .tst_op_main = PCO_TST_OP_MAIN_LEQUAL,
               .tst_type_main = PCO_TST_TYPE_MAIN_F32);
      finish_pair(&b);

      CHECK(pco_group_instrs(shader));
      CHECK(count_igrps(b.func) == 3);
      pco_igrp *g = mad->parent_igrp;
      CHECK(g->hdr.oporg == PCO_OPORG_P0_P1_P2);
      CHECK(g->hdr.w0p && g->hdr.w1p);
      CHECK(pco_ref_get_io(g->iss.is[0]) == PCO_IO_S5);
      CHECK(pco_refs_are_equal(g->srcs.s[4], pco_zero, true));
      CHECK(pco_refs_are_equal(g->srcs.s[5], pco_true, true));
      /* feeds_1: x <= y commuted to y >= x. */
      CHECK(pco_instr_get_tst_op_main(g->instrs[PCO_OP_PHASE_2_TST]) ==
            PCO_TST_OP_MAIN_GEQUAL);
      CHECK(g->dests.w[0].val == 11 && g->dests.w[1].val == 9);
      validate_and_encode(shader, "after C3 bcmp fmad s5");
      ralloc_free(shader);
   }

   /* 4. MIN/MAX with feeds_0 and feeds_1 (exact NaN / -0.0 preservation)
    *    and dual write w1=ft0.
    */
   for (unsigned is_max = 0; is_max < 2; ++is_max) {
      for (unsigned feeds_1 = 0; feeds_1 < 2; ++feeds_1) {
         for (unsigned dual = 0; dual < 2; ++dual) {
            test_case = is_max ? "C3 MAX P0+P2" : "C3 MIN P0+P2";
            pco_builder b = make_builder(ctx);
            pco_shader *shader = b.func->parent_shader;
            pco_instr *alu = is_max
               ? pco_fmad(&b, temp(4), temp(1), temp(2), temp(3))
               : pco_fmul(&b, temp(4), temp(1), temp(2));
            pco_ref s0 = feeds_1 ? pco_ref_neg(temp(5)) : temp(4);
            pco_ref s1 = feeds_1 ? temp(4) : pco_ref_neg(temp(5));
            pco_ref dst = temp(dual ? 6 : 4);
            if (is_max)
               pco_max(&b, dst, s0, s1, .tst_type_main = PCO_TST_TYPE_MAIN_F32);
            else
               pco_min(&b, dst, s0, s1, .tst_type_main = PCO_TST_TYPE_MAIN_F32);
            finish_pair(&b);

            CHECK(pco_group_instrs(shader));
            CHECK(count_igrps(b.func) == 3);
            pco_igrp *g = alu->parent_igrp;
            CHECK(g->hdr.oporg == PCO_OPORG_P0_P1_P2);
            CHECK(g->hdr.w0p && g->hdr.w1p == (bool)dual && g->hdr.da == 7);
            CHECK(g->instrs[PCO_OP_PHASE_1]->src[0].neg);
            enum pco_tst_op_main expect_tst =
               (is_max ^ feeds_1) ? PCO_TST_OP_MAIN_GREATER : PCO_TST_OP_MAIN_LESS;
            CHECK(pco_instr_get_tst_op_main(g->instrs[PCO_OP_PHASE_2_TST]) == expect_tst);
            /* When feeds_1: movw0 = ft1 (= x), is4 = ft0 (= y), so unordered
             * (NaN) or equal (-0.0 vs +0.0) still returns y.
             */
            pco_instr *movc = g->instrs[PCO_OP_PHASE_2_MOV];
            CHECK(pco_ref_get_io(movc->src[1]) == (feeds_1 ? PCO_IO_FT1 : PCO_IO_FT0));
            CHECK(pco_ref_get_io(g->iss.is[4]) == (feeds_1 ? PCO_IO_FT0 : PCO_IO_FT1));
            CHECK(g->dests.w[0].val == (dual ? 6u : 4u));
            if (dual) {
               CHECK(g->dests.w[1].val == 4u);
               CHECK(pco_ref_get_io(g->iss.is[5]) == PCO_IO_FT0);
            }
            validate_and_encode(shader, "after C3 minmax");
            ralloc_free(shader);
         }
      }
   }

   /* 5. MOVI32 commuting bridge (r3_cutout pattern: fmul; movi32 0.1f; bcmp). */
   {
      test_case = "C3 MOVI32 bridge (fmul + movi32 + bcmp)";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *mul = pco_fmul(&b, temp(9), temp(7), temp(3));
      pco_movi32(&b, temp(10), pco_ref_imm32(0x3dcccccd));
      pco_bcmp(&b, temp(11), temp(9), temp(10),
               .tst_op_main = PCO_TST_OP_MAIN_LESS,
               .tst_type_main = PCO_TST_TYPE_MAIN_F32);
      finish_pair(&b);

      CHECK(pco_group_instrs(shader));
      CHECK(count_igrps(b.func) == 4); /* movi32 + fused + 2 nops */
      pco_igrp *g = mul->parent_igrp;
      CHECK(g->hdr.oporg == PCO_OPORG_P0_P1_P2);
      CHECK(g->hdr.w0p && g->hdr.w1p);
      CHECK(g->dests.w[0].val == 11 && g->dests.w[1].val == 9);
      validate_and_encode(shader, "after C3 movi32 bridge");
      ralloc_free(shader);
   }

   /* 6. Rejections: both srcs = alu_dst, mod on fed src, cmp.end, WAR movi32. */
   enum { REJ_BOTH_SRCS, REJ_FED_NEG, REJ_CMP_END, REJ_MOVI32_WAR, REJ_OFF };
   for (unsigned mode = 0; mode <= REJ_OFF; ++mode) {
      test_case = "C3 rejections";
      set_coissue(mode != REJ_OFF);
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *mul = pco_fmul(&b, temp(9), temp(7), temp(3));
      if (mode == REJ_MOVI32_WAR)
         pco_movi32(&b, temp(7), pco_ref_imm32(0x3dcccccd));
      pco_ref s0 = mode == REJ_FED_NEG ? pco_ref_neg(temp(9)) : temp(9);
      pco_ref s1 = mode == REJ_BOTH_SRCS ? temp(9) : temp(10);
      pco_bcmp(&b, temp(11), s0, s1,
               .tst_op_main = PCO_TST_OP_MAIN_LESS,
               .tst_type_main = PCO_TST_TYPE_MAIN_F32,
               .end = mode == REJ_CMP_END);
      if (mode != REJ_CMP_END)
         finish_pair(&b);

      CHECK(pco_group_instrs(shader));
      CHECK(mul->parent_igrp->hdr.oporg == PCO_OPORG_P0);
      validate_and_encode(shader, "after C3 rejection");
      ralloc_free(shader);
   }
   set_coissue(true);
}

static void test_minmax_fte(pco_ctx *ctx)
{
   const enum pco_tst_type_main types[] = {
      PCO_TST_TYPE_MAIN_F32, PCO_TST_TYPE_MAIN_S32, PCO_TST_TYPE_MAIN_U32,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(types); ++i) {
      for (unsigned fused = 0; fused < 2; ++fused) {
         test_case = fused ? "FTE min with commuted ALU and dual write" : "FTE max";
         unsigned base_size = 0;
         for (unsigned enabled = 0; enabled < 2; ++enabled) {
            set_coissue(enabled || fused);
            pco_builder b = make_builder(ctx);
            pco_shader *shader = b.func->parent_shader;
            pco_ref other = fused ? temp(5) : pco_ref_hwreg(221, PCO_REG_CLASS_SHARED);
            pco_instr *op;
            if (fused) {
               op = pco_fmul(&b, temp(4), temp(1), temp(2));
               pco_min(&b, temp(8), enabled ? other : pco_ref_neg(other), temp(4),
                       .tst_type_main = types[i]);
            } else {
               /* S0 already needs the extended lower record; its FTE
                * selector adds no bytes. The narrow case below cannot fit.
                */
               op = pco_max(&b, temp(8), temp(64), other,
                            .tst_type_main = types[i]);
            }
            pco_block *block = op->parent_block;
            finish_pair(&b);

            CHECK(pco_group_instrs(shader) && count_igrps(b.func) == 3);
            pco_igrp *g = pco_first_igrp(block);
            CHECK(g->hdr.oporg == (enabled ? PCO_OPORG_P0_P2 : PCO_OPORG_P0_P1_P2));
            CHECK((g->instrs[PCO_OP_PHASE_1] == NULL) == (bool)enabled);
            CHECK(pco_refs_are_equal(g->srcs.s[3], other, true));
            CHECK(pco_ref_get_io(g->iss.is[1]) == PCO_IO_FT0);
            CHECK(pco_ref_get_io(g->iss.is[2]) == (enabled ? PCO_IO_FTE : PCO_IO_FT1));
            pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
            CHECK(pco_instr_get_tst_type_main(tst) == types[i]);
            CHECK(pco_instr_get_tst_op_main(tst) == PCO_TST_OP_MAIN_GREATER);
            CHECK(g->dests.w[0].val == 8 && g->hdr.w1p == (bool)fused);
            validate_and_encode(shader, "MIN/MAX FTE mapping");
            const uint8_t *bytes = pco_shader_binary_data(shader);
            CHECK(((bytes[1] >> 4) & 7) == (enabled ? 4 : 5));
            unsigned iss_offset = g->enc.len.total - g->enc.len.word_padding -
                                  g->enc.len.dests - g->enc.len.iss;
            CHECK(bytes[iss_offset] == (fused ? (enabled ? 0x02 : 0x00)
                                             : (enabled ? 0x32 : 0x10)));
            if (!enabled) {
               base_size = g->enc.len.total;
            } else {
               CHECK(pco_ref_get_io(g->iss.is[0]) == PCO_IO_S3);
               CHECK(pco_ref_get_io(g->instrs[PCO_OP_PHASE_2_MOV]->src[1]) ==
                     (fused ? PCO_IO_FTE : PCO_IO_FT0));
               CHECK(g->enc.len.total <= base_size);
            }
            ralloc_free(shader);
         }
      }
   }
   test_case = "MIN/MAX FTE does not extend a compact group";
   pco_builder b = make_builder(ctx);
   pco_shader *shader = b.func->parent_shader;
   pco_instr *op = pco_max(&b, temp(8), temp(4), temp(5),
                            .tst_type_main = PCO_TST_TYPE_MAIN_F32);
   pco_block *block = op->parent_block;
   finish_pair(&b);
   CHECK(pco_group_instrs(shader));
   CHECK(pco_first_igrp(block)->hdr.oporg == PCO_OPORG_P0_P1_P2);
   validate_and_encode(shader, "MIN/MAX FTE size fallback");
   ralloc_free(shader);
}

static void test_cmp_select(pco_ctx *ctx)
{
   enum { SINGLE, MULTI, OTHER_TEST, MODIFIED };
   set_coissue(true);
   for (unsigned mode = SINGLE; mode <= MODIFIED; ++mode) {
      test_case = "BCMP x != x followed by BCSEL";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_ref x = pco_ref_new_ssa(b.func, 32, 1);
      pco_ref cond = pco_ref_new_ssa(b.func, 32, 1);
      pco_instr *cmp = pco_bcmp(&b, cond, x, x,
                                .tst_op_main = mode == OTHER_TEST ?
                                   PCO_TST_OP_MAIN_EQUAL : PCO_TST_OP_MAIN_NOTEQUAL,
                                .tst_type_main = PCO_TST_TYPE_MAIN_F32);
      pco_instr *sel = pco_bcsel(&b, temp(4), cond, temp(2), temp(3));
      pco_instr *extra = mode == MULTI ? pco_mbyp(&b, temp(9), cond) : NULL;
      pco_block *block = cmp->parent_block;
      finish_pair(&b);
      pco_mark_cmp_selects(shader);
      CHECK(cmp->cmp_select == (mode != MULTI));

      /* Feed the marker through physical grouping with an overlapping result
       * and input register, as permitted when the input dies at the compare.
       */
      cmp->dest[0] = sel->src[0] = temp(5);
      cmp->src[0] = cmp->src[1] = mode == MODIFIED ? pco_ref_neg(temp(5)) : temp(5);
      if (extra)
         extra->src[0] = cmp->dest[0];
      CHECK(pco_group_instrs(shader));
      bool fused = mode == SINGLE || mode == OTHER_TEST;
      CHECK(count_igrps(b.func) == (fused ? 3 : mode == MULTI ? 5 : 4));
      validate_and_encode(shader, "fused compare/select");
      if (fused) {
         pco_igrp *g = pco_first_igrp(block);
         CHECK(!g->instrs[PCO_OP_PHASE_2_PCK] && g->hdr.oporg == PCO_OPORG_P0_P1_P2);
         CHECK(pco_ref_get_io(g->iss.is[0]) == PCO_IO_S2 && g->srcs.s[2].val == 5);
         CHECK(g->srcs.s[0].val == 2 && g->srcs.s[3].val == 3 && g->dests.w[0].val == 4);
         pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
         CHECK(pco_instr_get_tst_type_main(tst) == PCO_TST_TYPE_MAIN_F32);
         CHECK(pco_instr_get_tst_op_main(tst) == (mode == OTHER_TEST ?
               PCO_TST_OP_MAIN_EQUAL : PCO_TST_OP_MAIN_NOTEQUAL));
         CHECK(pco_ref_get_io(g->instrs[PCO_OP_PHASE_2_MOV]->src[1]) == PCO_IO_FT0);
         unsigned iss_offset = g->enc.len.total - g->enc.len.word_padding -
                               g->enc.len.dests - g->enc.len.iss;
         const uint8_t *bytes = pco_shader_binary_data(shader);
         CHECK(bytes[iss_offset] == 0x13);
      }
      ralloc_free(shader);
   }
}

static void test_cmp_select_routes(pco_ctx *ctx)
{
   enum { SHARED_ROUTE, PACK_ZERO, PACK_ONE, NO_ROUTE };
   set_coissue(true);
   for (unsigned mode = SHARED_ROUTE; mode <= NO_ROUTE; ++mode) {
      test_case = "binary compare/select test and arm routing";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_ref cond = pco_ref_new_ssa32(b.func);
      pco_ref lhs = pco_ref_hwreg(28, PCO_REG_CLASS_SHARED);
      pco_ref rhs = temp(6);
      pco_ref t = mode == SHARED_ROUTE ? lhs : temp(7);
      pco_ref f = mode == PACK_ZERO ? pco_zero : mode == PACK_ONE ? pco_fone : temp(8);
      pco_instr *cmp = pco_bcmp(&b, cond, lhs, rhs, .tst_op_main = PCO_TST_OP_MAIN_GEQUAL,
                                .tst_type_main = PCO_TST_TYPE_MAIN_S32);
      pco_instr *sel = pco_bcsel(&b, temp(4), cond, t, f);
      pco_block *block = cmp->parent_block;
      finish_pair(&b);
      pco_mark_cmp_selects(shader);
      CHECK(cmp->cmp_select);
      cmp->dest[0] = sel->src[0] = temp(5);
      CHECK(pco_group_instrs(shader) && count_igrps(b.func) == (mode == NO_ROUTE ? 4 : 3));
      validate_and_encode(shader, "compared and selected bits");
      if (mode != NO_ROUTE) {
         pco_igrp *g = pco_first_igrp(block);
         pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
         pco_instr *pck = g->instrs[PCO_OP_PHASE_2_PCK];
         pco_instr *movc = g->instrs[PCO_OP_PHASE_2_MOV];
         CHECK(pco_instr_get_tst_op_main(tst) == PCO_TST_OP_MAIN_GEQUAL);
         CHECK(pco_instr_get_tst_type_main(tst) == PCO_TST_TYPE_MAIN_S32);
         CHECK(pco_ref_is_null(tst->dest[1]));
         CHECK(pco_ref_get_io(g->iss.is[1]) == PCO_IO_FTE &&
               pco_ref_get_io(g->iss.is[2]) == PCO_IO_FT1);
         CHECK(pco_refs_are_equal(g->srcs.s[2], lhs, true) &&
               pco_refs_are_equal(g->srcs.s[3], rhs, true));
         if (mode == SHARED_ROUTE) {
            CHECK(!pck && pco_instr_get_phase2end(tst));
            CHECK(pco_ref_get_io(movc->src[1]) == PCO_IO_FTE);
            CHECK(pco_ref_get_io(g->iss.is[4]) == PCO_IO_FT0);
            CHECK(pco_refs_are_equal(g->srcs.s[0], f, true));
         } else {
            CHECK(pck && !pco_instr_get_phase2end(tst));
            CHECK(pco_instr_get_pck_fmt(pck) == (mode == PACK_ZERO ? PCO_PCK_FMT_ZERO : PCO_PCK_FMT_ONE));
            CHECK(pco_ref_get_io(movc->src[1]) == PCO_IO_FT0);
            CHECK(pco_ref_get_io(g->iss.is[4]) == PCO_IO_FT2);
            CHECK(pco_refs_are_equal(g->srcs.s[0], t, true));
         }
         unsigned iss_offset = g->enc.len.total - g->enc.len.word_padding -
                               g->enc.len.dests - g->enc.len.iss;
         const uint8_t *bytes = pco_shader_binary_data(shader);
         CHECK(bytes[iss_offset] == (mode == SHARED_ROUTE ? 0x01 : 0x21));
      }
      ralloc_free(shader);
   }
}

static void test_alu_zero_select(pco_ctx *ctx)
{
   enum { CONDITION, ARM, CONDITION_AND_ARM, MODIFIED };
   for (unsigned mode = CONDITION; mode <= MODIFIED; ++mode) {
      test_case = "zero-test select forwarding and dual-write";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *alu = pco_fmad(&b, temp(6), temp(1), temp(2), temp(3));
      pco_ref cond = mode == ARM || mode == MODIFIED ? temp(9) : temp(6);
      pco_ref t = mode == CONDITION ? temp(7) :
                  mode == MODIFIED ? pco_ref_neg(temp(6)) : temp(6);
      pco_bcsel(&b, temp(4), cond, t, temp(8));
      pco_block *block = alu->parent_block;
      finish_pair(&b);
      CHECK(pco_group_instrs(shader) && count_igrps(b.func) == (mode == MODIFIED ? 4 : 3));
      validate_and_encode(shader, "fused zero-test select");
      if (mode != MODIFIED) {
         pco_igrp *g = pco_first_igrp(block);
         pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
         pco_instr *movc = g->instrs[PCO_OP_PHASE_2_MOV];
         CHECK(g->instrs[PCO_OP_PHASE_0] == alu && g->hdr.w1p);
         CHECK(g->dests.w[0].val == 4 && g->dests.w[1].val == 6);
         CHECK(pco_ref_get_io(movc->src[3]) == PCO_IO_FT0 &&
               pco_ref_get_io(g->iss.is[5]) == PCO_IO_FT0);
         CHECK(pco_instr_get_tst_op_main(tst) == PCO_TST_OP_MAIN_ZERO &&
               pco_instr_get_tst_type_main(tst) == PCO_TST_TYPE_MAIN_U32);
         CHECK(pco_ref_get_io(g->iss.is[1]) == (mode == ARM ? PCO_IO_FTE : PCO_IO_FT0));
         CHECK(pco_ref_get_io(movc->src[1]) == (mode == CONDITION ? PCO_IO_FTE : PCO_IO_FT1));
         CHECK(pco_ref_get_io(g->iss.is[4]) == (mode == CONDITION ? PCO_IO_FT1 : PCO_IO_FT0));
      }
      ralloc_free(shader);
   }
}

static void test_tstz_pred_only(pco_ctx *ctx)
{
   for (unsigned write = 0; write <= 1; ++write) {
      test_case = "TSTZ retains PCK/MOVC only when writing a mask";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_instr *op = pco_tstz(&b, write ? temp(5) : pco_ref_null(),
                               pco_ref_pred(PCO_PRED_P0), temp(3),
                               .tst_type_main = PCO_TST_TYPE_MAIN_U32);
      pco_block *block = op->parent_block;
      finish_pair(&b);
      CHECK(pco_group_instrs(shader) && count_igrps(b.func) == 3);
      validate_and_encode(shader, "predicate-only zero test");
      pco_igrp *g = pco_first_igrp(block);
      pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
      CHECK(pco_refs_are_equal(tst->dest[1], pco_ref_pred(PCO_PRED_P0), true));
      CHECK(g->hdr.w0p == write && pco_instr_get_phase2end(tst) == !write);
      CHECK((g->instrs[PCO_OP_PHASE_2_PCK] != NULL) == write);
      CHECK((g->instrs[PCO_OP_PHASE_2_MOV] != NULL) == write);
      ralloc_free(shader);
   }
}

static void test_pcmp_zero(pco_ctx *ctx)
{
   enum { EQ, NE, FLOAT, MODIFIED };
   for (unsigned mode = EQ; mode <= MODIFIED; ++mode) {
      test_case = "predicate compare against unmodified integer zero";
      pco_builder b = make_builder(ctx);
      pco_shader *shader = b.func->parent_shader;
      pco_ref rhs = mode == MODIFIED ? pco_ref_neg(pco_zero) : pco_zero;
      pco_ref pred = pco_ref_pred(PCO_PRED_P0);
      enum pco_tst_type_main type = mode == FLOAT ? PCO_TST_TYPE_MAIN_F32 : PCO_TST_TYPE_MAIN_S32;
      enum pco_tst_op_main cmp = mode == EQ ? PCO_TST_OP_MAIN_EQUAL : PCO_TST_OP_MAIN_NOTEQUAL;
      pco_instr *op = pco_pcmp(&b, pred, temp(3), rhs, .tst_type_main = type,
                               .tst_op_main = cmp, .exec_cnd = PCO_EXEC_CND_E1_Z1);
      pco_block *block = op->parent_block;
      finish_pair(&b);
      CHECK(pco_group_instrs(shader) && count_igrps(b.func) == 3);
      validate_and_encode(shader, "conditional predicate compare against zero");
      pco_igrp *g = pco_first_igrp(block);
      pco_instr *tst = g->instrs[PCO_OP_PHASE_2_TST];
      CHECK(g->hdr.cc == PCO_CC_E1_Z1 && !g->hdr.w0p && !g->hdr.w1p);
      CHECK(pco_refs_are_equal(tst->dest[1], pred, true));
      CHECK(pco_instr_get_phase2end(tst));
      bool unary = mode == EQ || mode == NE;
      CHECK((g->instrs[PCO_OP_PHASE_1] == NULL) == unary);
      CHECK(pco_ref_is_null(tst->src[1]) == unary && pco_ref_is_null(g->iss.is[2]) == unary);
      CHECK(pco_instr_get_tst_type_main(tst) == (unary ? PCO_TST_TYPE_MAIN_U32 : type));
      CHECK(pco_instr_get_tst_op_main(tst) ==
            (unary ? (mode == EQ ? PCO_TST_OP_MAIN_ZERO : PCO_TST_OP_MAIN_GZERO) : cmp));
      const uint8_t *bytes = pco_shader_binary_data(shader);
      CHECK(((bytes[1] >> 4) & 7) == (unary ? 4 : 5));
      CHECK(bytes[g->enc.len.hdr] & 1); /* TST predicate write enable. */
      ralloc_free(shader);
   }
}

int
main(void)
{
   struct pvr_device_info dev, other_dev;
   test_case = "device setup";
   pco_ctx *ctx = test_context("ge8320", &dev);
   pco_ctx *other_gpu = test_context("ge8300", &other_dev);
   test_dispatch(ctx, other_gpu);
   set_coissue(true);
   test_goldens(ctx);
   test_combos_and_ext(ctx);
   test_hazards(ctx);
   test_record_limits(ctx);
   test_rejections(ctx);
   test_skip_next(ctx);
   test_banked_bypass(ctx);
   test_lookahead(ctx);
   test_lookahead_barriers(ctx);
   test_c3_alu_p2_cmp(ctx);
   test_minmax_fte(ctx);
   test_cmp_select(ctx);
   test_cmp_select_routes(ctx);
   test_alu_zero_select(ctx);
   test_tstz_pred_only(ctx);
   test_pcmp_zero(ctx);
   ralloc_free(other_gpu);
   ralloc_free(ctx);
   return 0;
}
