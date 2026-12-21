/* SPDX-License-Identifier: MIT */

#include "pco_test_helpers.h"

static pco_builder
make_builder(pco_ctx *ctx)
{
   static nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(ctx, &nir);
   b.func->parent_shader->is_legalized = true;
   return b;
}

static void
finish_pair(pco_builder *b)
{
   /* Keep the pair away from end-of-program/cache-line padding. */
   pco_nop(b);
   pco_nop(b, .end = true);
}

static void
set_coissue(bool enabled)
{
   set_test_option("PCO_COISSUE", enabled ? "1" : "0");
}

enum { ABS = 1, NEG = 2, FLR = 4 };

struct alu {
   enum pco_op op;
   unsigned dst;
   unsigned src[3];
   unsigned mods[3];
   bool sat;
};

static const struct alu scalar_pair[] = {
   { PCO_OP_FADD, 3, { 1, 2, 7 } }, { PCO_OP_FMUL, 6, { 4, 5, 8 } },
};

static const uint8_t scalar_golden[] = {
   0x36, 0xb6, 0, 0x40, 0, 0xc1, 0xa2, 0xc4, 0xa5, 0x40, 0x83, 0x46,
};

static unsigned
ref_mods(pco_ref ref)
{
   return (ref.abs ? ABS : 0) | (ref.neg ? NEG : 0) | (ref.flr ? FLR : 0);
}

static pco_instr *
emit_alu(pco_builder *b, const struct alu *alu)
{
   pco_ref src[3];
   for (unsigned j = 0; j < 3; ++j) {
      src[j] = temp(alu->src[j]);
      src[j].abs = !!(alu->mods[j] & ABS);
      src[j].neg = !!(alu->mods[j] & NEG);
      src[j].flr = !!(alu->mods[j] & FLR);
   }
   pco_ref dst = temp(alu->dst);
   switch (alu->op) {
   case PCO_OP_FADD: return pco_fadd(b, dst, src[0], src[1], .sat = alu->sat);
   case PCO_OP_FMUL: return pco_fmul(b, dst, src[0], src[1], .sat = alu->sat);
   case PCO_OP_FMAD: return pco_fmad(b, dst, src[0], src[1], src[2], .sat = alu->sat);
   default: UNREACHABLE("Not an ALU test op");
   }
}

static pco_shader *
build_pair(pco_ctx *ctx, const struct alu pair[2], pco_instr *instr[2])
{
   pco_builder b = make_builder(ctx);
   for (unsigned k = 0; k < 2; ++k)
      instr[k] = emit_alu(&b, &pair[k]);
   finish_pair(&b);
   return b.func->parent_shader;
}

static pco_igrp *
encode_pair(pco_ctx *ctx, const struct alu pair[2])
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
   pco_validate_shader(shader, "after co-issue");
   pco_encode_ir(NULL, shader);
   return group;
}

static void
test_goldens(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      struct alu pair[2];
      uint8_t bytes[20];
      unsigned size;
   } cases[] = {
      { "scalar modifiers",
        { { PCO_OP_FADD, 3, { 1, 2 }, { NEG | ABS, ABS }, true },
          { PCO_OP_FMUL, 6, { 4, 5 }, { FLR, ABS } } },
        { 0x36, 0xb6, 0, 0x43, 0x1e, 0xc1, 0xa2, 0xc4, 0xa5, 0x40, 0x83, 0x46 }, 12 },
      { "P0 FMAD",
        { { PCO_OP_FMAD, 3, { 1, 2, 7 }, { NEG | ABS, 0, NEG }, true },
          { PCO_OP_FMUL, 6, { 4, 5 } } },
        { 0x37, 0xb6, 0, 0x40, 0xcf, 0xc1, 0x62, 0, 0x47, 0xc4, 0xa5, 0x40, 0x83, 0x46 }, 14 },
      { "P1 FMAD",
        { { PCO_OP_FADD, 3, { 1, 2 } },
          { PCO_OP_FMAD, 6, { 4, 5, 8 }, { 0, NEG | ABS, FLR }, true } },
        { 0x38, 0xb6, 0, 0xd1, 0x0e, 0, 0xc1, 0xa2, 0xc4, 0x65, 0, 0x48,
          0x40, 0x83, 0x46, 0xff }, 16 },
      { "wide binary sources",
        { { PCO_OP_FADD, 128, { 64, 32 } }, { PCO_OP_FMUL, 65, { 127, 33 } } },
        { 0x38, 0xb6, 0, 0x40, 0, 0xc0, 0xe0, 5, 0xff, 0xe1, 5, 0x40, 0x80,
          0xc1, 9, 0xff }, 16 },
      { "wide P0 FMAD source 2",
        { { PCO_OP_FMAD, 3, { 1, 2, 64 } }, { PCO_OP_FMAD, 6, { 4, 5, 63 } } },
        { 0x39, 0xb6, 0, 0xc0, 0xc0, 0xc1, 0x62, 0x80, 0x40, 0x20, 0xc4, 0x65,
          0, 0x7f, 0x40, 0x83, 0x46, 0xff }, 18 },
      { "wide P1 FMAD source 2",
        { { PCO_OP_FMAD, 3, { 1, 2, 63 } }, { PCO_OP_FMAD, 6, { 4, 5, 64 } } },
        { 0x39, 0xb6, 0, 0xc0, 0xc0, 0xc1, 0x62, 0, 0x7f, 0xc4, 0x65, 0x80,
          0x40, 0x20, 0x40, 0x83, 0x46, 0xff }, 18 },
      { "highest GE8320 TEMP operands",
        { { PCO_OP_FMAD, 245, { 247, 246, 243 } },
          { PCO_OP_FMAD, 244, { 242, 241, 240 } } },
        { 0x3a, 0xb6, 0, 0xc0, 0xc0, 0xf7, 0x76, 0x87, 0x73, 0x63, 0xf2, 0x71,
          0x87, 0x70, 0x63, 0x40, 0xf5, 0xf4, 0x19, 0xff }, 20 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_igrp *group = encode_pair(ctx, cases[i].pair);
      pco_shader *shader = group->parent_func->parent_shader;
      CHECK(group->enc.len.total == cases[i].size);
      CHECK(group->enc.len.word_padding == (cases[i].bytes[cases[i].size - 1] == 0xff));
      CHECK(memcmp(pco_shader_binary_data(shader), cases[i].bytes, cases[i].size) == 0);
      ralloc_free(shader);
   }
}

static void
test_combos_and_ext(pco_ctx *ctx)
{
   static const enum pco_op ops[] = { PCO_OP_FADD, PCO_OP_FMUL, PCO_OP_FMAD };
   test_case = "opcode combinations";
   for (unsigned i = 0; i < ARRAY_SIZE(ops); ++i) {
      for (unsigned j = 0; j < ARRAY_SIZE(ops); ++j) {
         struct alu pair[2];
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
   } cases[] = { { 0, 0, 0 }, { 1, ABS, 8 }, { 1, NEG, 4 },
                 { 2, FLR, 2 }, { 2, ABS, 1 } };
   test_case = "FMAD extension bits";
   for (unsigned k = 0; k < 2; ++k) {
      enum pco_op_phase phase = k ? PCO_OP_PHASE_1 : PCO_OP_PHASE_0;
      for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
         struct alu pair[2];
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

static void
test_record_limits(pco_ctx *ctx)
{
   /* Record transitions, indexed by class, phase, and side of the edge. */
   enum { TWO_SMALL, TWO_WIDE, THREE };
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
      { 0, 127, THREE }, { 1, 127, THREE }, { 2, 63, THREE },
   };
   for (unsigned k = 0; k < 2; ++k) {
      for (unsigned above = 0; above < 2; ++above) {
         for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
            test_case = "source record boundary";
            struct alu pair[2];
            memcpy(pair, scalar_pair, sizeof(pair));
            if (cases[i].kind == THREE)
               pair[k].op = PCO_OP_FMAD;
            pair[k].src[cases[i].src] = cases[i].edge + above;
            pco_igrp *group = encode_pair(ctx, pair);
            unsigned variant = k ? group->variant.upper_src : group->variant.lower_src;
            CHECK(variant == variants[cases[i].kind][k][above]);
            ralloc_free(group->parent_func->parent_shader);
         }
         test_case = "destination record boundary";
         struct alu pair[2];
         memcpy(pair, scalar_pair, sizeof(pair));
         pair[k].dst = (k ? 63 : 127) + above;
         pco_igrp *group = encode_pair(ctx, pair);
         CHECK(group->variant.dest == (above ? PCO_DST_2_3B8I_3B8I : PCO_DST_2_1B7I_1B6I));
         ralloc_free(group->parent_func->parent_shader);
      }
   }
}

static void
test_dispatch(pco_ctx *ctx, pco_ctx *other_gpu)
{
   static const struct {
      const char *name;
      mesa_shader_stage stage;
      bool wide, internal, unlegalized, preamble, other, no_ctx;
   } cases[] = {
      { "GE8320 FS", MESA_SHADER_FRAGMENT, .wide = true },
      { "GE8320 VS", MESA_SHADER_VERTEX, .wide = true },
      { "narrow compute fallback", MESA_SHADER_COMPUTE },
      { "narrow internal fallback", MESA_SHADER_FRAGMENT, .internal = true },
      { "narrow non-legalized fallback", MESA_SHADER_FRAGMENT, .unlegalized = true },
      { "narrow preamble fallback", MESA_SHADER_FRAGMENT, .preamble = true },
      { "narrow other-GPU fallback", MESA_SHADER_FRAGMENT, .other = true },
      { "narrow context-less fallback", MESA_SHADER_FRAGMENT, .no_ctx = true },
   };
   static const struct alu operands[] = {
      { PCO_OP_FADD, 3, { 1, 2, 7 } },
      { PCO_OP_FADD, 32, { 1, 2, 7 } },
      { PCO_OP_FADD, 3, { 1, 2, 7 }, { ABS } },
      { PCO_OP_FMAD, 3, { 1, 2, 7 } },
      { PCO_OP_FADD, 3, { 1, 2, 7 }, .sat = true },
   };
   char label[80];
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      for (unsigned kind = 0; kind < ARRAY_SIZE(operands); ++kind) {
         struct test_binary baseline;
         const char *const modes[] = { NULL, "0", "1" };
         for (unsigned mode = 0; mode < ARRAY_SIZE(modes); ++mode) {
            const bool enabled = mode == 2;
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
            emit_alu(&b, &operands[kind]);
            emit_alu(&b, &scalar_pair[1]);
            finish_pair(&b);
            CHECK(pco_group_instrs(shader));
            const bool paired = enabled && (!kind || cases[i].wide);
            CHECK(count_igrps(b.func) == (paired ? 3 : 4));
            pco_encode_ir(NULL, shader);
            if (!mode) {
               capture_binary(&baseline, shader);
            } else if (!paired) {
               check_binary(&baseline, shader);
            } else if (!kind) {
               CHECK(pco_shader_binary_size(shader) >= sizeof(scalar_golden));
               CHECK(memcmp(pco_shader_binary_data(shader), scalar_golden,
                            sizeof(scalar_golden)) == 0);
            }
            ralloc_free(shader);
         }
      }
   }
   test_case = "coissue dispatch";
}

static void
test_hazards(pco_ctx *ctx)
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
      struct alu pair[] = {
         { PCO_OP_FMAD, 3, { 1, 2, 7 }, { 0, 0, NEG } },
         { PCO_OP_FMAD, cases[i].dst, { cases[i].src0, 5, cases[i].src2 },
           { 0, 0, ABS } },
      };
      pco_instr *instr[2];
      pco_shader *shader = build_pair(ctx, pair, instr);
      CHECK(pco_group_instrs(shader));
      CHECK((instr[0]->parent_igrp == instr[1]->parent_igrp) == cases[i].paired);
      ralloc_free(shader);
   }
}

static void
test_rejections(pco_ctx *ctx)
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
   static const struct alu pair[] = {
      { PCO_OP_FMAD, 3, { 1, 2, 7 } }, { PCO_OP_FMAD, 6, { 4, 5, 8 } },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_instr *instr[2];
      pco_shader *shader = build_pair(ctx, pair, instr);
      pco_instr *a = instr[0], *c = instr[1];
      pco_instr_set_mod(a, cases[i].mod, cases[i].value);
      CHECK(pco_group_instrs(shader));
      CHECK(a->parent_igrp != c->parent_igrp);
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
            pco_shader *shader = build_pair(ctx, pair, instr);
            pco_ref *ref = j ? &instr[k]->src[j - 1] : &instr[k]->dest[0];
            *ref = temp(temps - 1 + above);
            CHECK(pco_group_instrs(shader));
            CHECK((instr[0]->parent_igrp == instr[1]->parent_igrp) == !above);
            ralloc_free(shader);
         }
      }
   }
}

static void
test_skip_next(pco_ctx *ctx)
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
                               emit_alu(&b, &scalar_pair[0]);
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

static void
test_banked_bypass(pco_ctx *ctx)
{
   enum { PAIR, OFF, INTERNAL, RAW, UPPER_C };
   static const char *const names[] = {
      "banked MBYP", "banked MBYP disabled", "internal MBYP", "MBYP RAW",
      "upper C bank overflow",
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
      if (i == UPPER_C) {
         /* Encodable as a singleton, but upper C only has two bank bits. */
         move = pco_mbyp(&b, temp(10), move_src);
         mad = pco_fmad(&b, temp(4), src, temp(1), src);
      } else {
         mad = pco_fmad(&b, temp(4), src, temp(1), temp(2));
         move = pco_mbyp(&b, temp(10), move_src);
      }
      finish_pair(&b);
      CHECK(pco_group_instrs(shader));
      CHECK((mad->parent_igrp == move->parent_igrp) == (i == PAIR));
      if (i == PAIR) {
         pco_igrp *group = mad->parent_igrp;
         CHECK(group->hdr.oporg == PCO_OPORG_P0_P1);
         CHECK(move->phase == PCO_OP_PHASE_1 && move->src[0].neg);
         CHECK(pco_ref_get_io(move->src[0]) == PCO_IO_S3);
         CHECK(group->srcs.s[3].reg_class == PCO_REG_CLASS_SHARED);
         CHECK(!pco_ref_has_mods_set(group->srcs.s[3]));
      }
      pco_validate_shader(shader, "after banked bypass");
      pco_encode_ir(NULL, shader);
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
      pco_fadd(&b, temp(0), temp(1), temp(3));
      pco_fadd(&b, temp(1), temp(0), temp(2));
   }
   finish_pair(&b);
   pco_validate_shader(shader, "before lookahead");
   CHECK(pco_group_instrs(shader));
   pco_validate_shader(shader, "after lookahead");
   pco_encode_ir(NULL, shader);
   return b.func;
}

static unsigned
count_fixture_temps(pco_func *func)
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

static void
test_lookahead(pco_ctx *ctx)
{
   static const struct {
      const char *name;
      unsigned bytes, temps;
   } cases[] = { [PHONG] = { "Phong", 112, 14 },
                 [BLINN] = { "Blinn-Phong", 112, 12 },
                 [VERTEX] = { "vertex rows", 120, 4 } };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      test_case = cases[i].name;
      pco_func *off = lookahead_fixture(ctx, i, false, false);
      pco_func *on = lookahead_fixture(ctx, i, true, false);
      pco_func *reference = lookahead_fixture(ctx, i, true, true);
      pco_shader *base = off->parent_shader, *wide = on->parent_shader;
      pco_shader *ref = reference->parent_shader;
      const unsigned size = pco_shader_binary_size(wide);
      CHECK(pco_shader_binary_size(base) > size);
      CHECK(size == cases[i].bytes && size == pco_shader_binary_size(ref));
      CHECK(memcmp(pco_shader_binary_data(wide), pco_shader_binary_data(ref), size) == 0);
      CHECK(count_fixture_temps(off) == cases[i].temps);
      CHECK(count_fixture_temps(on) == cases[i].temps);
      CHECK(count_igrps(off) == 14 && count_igrps(on) == 10);
      ralloc_free(base);
      ralloc_free(wide);
      ralloc_free(ref);
   }
}

static void
test_lookahead_barriers(pco_ctx *ctx)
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
         pco_smp(&b, temp(10), pco_ref_drc(PCO_DRC_0),
                 pco_ref_hwreg_vec(10, PCO_REG_CLASS_SHARED, 4),
                 pco_ref_chans(temp(4), 2),
                 pco_ref_hwreg_vec(20, PCO_REG_CLASS_SHARED, 4),
                 pco_ref_null(), pco_ref_imm32(1), .dim = PCO_DIM_2D);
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
      pco_validate_shader(shader, "after lookahead barrier");
      pco_encode_ir(NULL, shader);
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
   ralloc_free(other_gpu);
   ralloc_free(ctx);
   return 0;
}
