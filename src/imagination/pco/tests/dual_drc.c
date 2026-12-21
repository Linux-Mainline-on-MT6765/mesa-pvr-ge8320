/* SPDX-License-Identifier: MIT */

#include "glsl_types.h"
#include "hwdef/rogue_hw_utils.h"
#include "nir_builder.h"
#include "pco_test_helpers.h"

#define MAX_TAPS 25

static pco_ref shared(unsigned index)
{
   return pco_ref_hwreg(index, PCO_REG_CLASS_SHARED);
}

static pco_instr *sample(pco_builder *b, unsigned dst, unsigned coords)
{
   return emit_test_sample(b, PCO_DRC_0, dst, coords, 0, 4, 4, true);
}

static void finish(pco_func *func)
{
   pco_shader *shader = func->parent_shader;
   CHECK(pco_schedule(shader));
   end_sample_fixture(shader);
}

static unsigned drc(const pco_instr *instr)
{
   CHECK(pco_ref_is_drc(instr->src[0]));
   unsigned id = pco_ref_get_drc(instr->src[0]);
   CHECK(id < 2);
   return id;
}

static void check_hazards(const pco_instr *smp, const pco_instr *next)
{
   for (unsigned j = 0; j < next->num_srcs; ++j) {
      pco_ref src = next->src[j];
      if (pco_ref_is_hwreg(src))
         CHECK(!pco_refs_are_overlapping_regs(smp->dest[0], src));
   }
   for (unsigned j = 0; j < next->num_dests; ++j) {
      pco_ref dst = next->dest[j];
      CHECK(!pco_refs_are_overlapping_regs(smp->dest[0], dst));
      for (unsigned k = 1; k <= 3; ++k)
         CHECK(!pco_refs_are_overlapping_regs(smp->src[k], dst));
   }
}

struct stats {
   unsigned bytes, groups, temps, max_in_flight;
};

static struct stats
test_blur(pco_ctx *ctx, unsigned taps, bool interleaved, bool enabled,
          uint8_t sample_encoding[MAX_TAPS][2])
{
   set_test_option("PCO_DUAL_DRC", enabled ? "1" : taps == 4 ? NULL : "0");
   pco_builder b = sample_builder(ctx, 25);
   pco_func *func = b.func;
   pco_shader *shader = func->parent_shader;

   /* Model unrolled native RGBA texture taps (one axis or a 5x5 kernel).
    * Each tap computes its own UV, reusing two physical UV/result slots.
    * In the interleaved variant each sample is immediately accumulated,
    * before even setting up the next tap's coordinates. */
   pco_instr *accum[MAX_TAPS][4] = { { NULL } };
   if (!interleaved)
      for (unsigned c = 0; c < 4; ++c)
         pco_movi32(&b, temp(c), pco_ref_imm32(0));
   for (unsigned tap = 0; tap < taps; ++tap) {
      unsigned coords = 8 + 2 * (tap % 2);
      unsigned x = taps == 4 ? tap : tap % 5;
      unsigned y = taps == 4 ? 0 : tap / 5;
      pco_fadd(&b, temp(coords), shared(8 + x), temp(4));
      pco_fadd(&b, temp(coords + 1), shared(13 + y), temp(5));
      sample(&b, 16 + 4 * (tap % 2), coords);

      if (interleaved) {
         for (unsigned c = 0; c < 4; ++c) {
            pco_ref texel = temp(16 + 4 * (tap % 2) + c);
            pco_ref weight = shared(18 + tap);
            accum[tap][c] = tap ? pco_fmad(&b, temp(c), weight, texel, temp(c))
                                 : pco_fmul(&b, temp(c), weight, texel);
         }
      } else if (tap % 2 || tap + 1 == taps) {
         for (unsigned t = tap - tap % 2; t <= tap; ++t) {
            for (unsigned c = 0; c < 4; ++c) {
               pco_fmul(&b, temp(24), shared(18 + t), temp(16 + 4 * (t % 2) + c));
               pco_fadd(&b, temp(c), temp(c), temp(24));
            }
         }
      }
   }
   pco_nop(&b);
   finish(func);
   pco_validate_shader(shader, "before dual DRC");

   pco_instr *order[MAX_TAPS * 11 + 5], *samples[MAX_TAPS], *waits[MAX_TAPS];
   unsigned count = 0, nsamples = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_WDF)
         continue;
      CHECK(count < ARRAY_SIZE(order));
      order[count++] = instr;
      if (instr->op == PCO_OP_SMP) {
         CHECK(nsamples < taps);
         samples[nsamples] = instr;
         waits[nsamples++] = pco_next_instr(instr);
      }
   }
   CHECK(nsamples == taps);
   CHECK(pco_dual_drc(shader) == enabled);
   CHECK(!pco_dual_drc(shader));
   pco_delay_wdf(shader);

   struct stats stats = { .temps = func->temps };
   const pco_instr *pending[2] = { NULL, NULL };
   unsigned pos = 0, nwaits = 0, issued = 0, pairs = 0;
   pco_foreach_instr_in_func (instr, func) {
      if (instr->op == PCO_OP_WDF) {
         const unsigned id = drc(instr);
         CHECK(pending[id]);
         CHECK(pco_ref_get_drc(pending[id]->src[0]) == id);
         pending[id] = NULL;
         nwaits++;
         continue;
      }

      if (!enabled || !interleaved)
         CHECK(pos < count && order[pos] == instr);
      pos++;
      for (unsigned d = 0; d < ARRAY_SIZE(pending); ++d)
         if (pending[d])
            check_hazards(pending[d], instr);
      if (instr->op == PCO_OP_SMP) {
         CHECK(issued < taps && samples[issued++] == instr);
         const unsigned id = drc(instr);
         CHECK(!pending[id]);
         pending[id] = instr;
         unsigned in_flight = !!pending[0] + !!pending[1];
         pairs += in_flight == 2;
         stats.max_in_flight = MAX2(stats.max_in_flight, in_flight);
      } else if (instr->op == PCO_OP_NOP) {
         CHECK(!pending[0] && !pending[1]);
      }
   }
   CHECK(!pending[0] && !pending[1] && pos == count && nwaits == taps && issued == taps);
   CHECK(stats.max_in_flight == (enabled ? 2 : 1));
   CHECK(pairs == (enabled ? taps / 2 : 0));

   pco_validate_shader(shader, "after dual DRC");
   CHECK(pco_group_instrs(shader));
   pco_validate_shader(shader, "after grouping");
   pco_encode_ir(NULL, shader);

   stats.bytes = pco_shader_binary_size(shader);
   stats.groups = count_igrps(func);
   const uint8_t *binary = pco_shader_binary_data(shader);
   for (unsigned t = 0; t < taps; ++t) {
      unsigned expected = enabled && t % 2;
      CHECK(drc(samples[t]) == expected && drc(waits[t]) == expected);
      const pco_igrp *smp = samples[t]->parent_igrp;
      CHECK(smp->enc.len.instrs[PCO_OP_PHASE_BACKEND] == 2);
      const uint8_t *smp_bytes = binary + smp->enc.offset + smp->enc.len.hdr;
      /* Every SMP field except byte 0 bit 3 must be identical. */
      CHECK((smp_bytes[0] & 0x08) == expected * 0x08);
      if (!enabled) {
         memcpy(sample_encoding[t], smp_bytes, sizeof(sample_encoding[t]));
      } else {
         CHECK((smp_bytes[0] ^ sample_encoding[t][0]) == expected * 0x08);
         CHECK(smp_bytes[1] == sample_encoding[t][1]);
      }

      const pco_igrp *wait = waits[t]->parent_igrp;
      check_wait_encoding(shader, wait, expected);
      CHECK(smp->enc.offset < wait->enc.offset);
      if (t % 2 == 0 && t + 1 < taps) {
         const pco_igrp *next_sample = samples[t + 1]->parent_igrp;
         CHECK((next_sample->enc.offset < wait->enc.offset) == enabled);
      }
      if (interleaved) {
         for (unsigned c = 0; c < 4; ++c) {
            const pco_igrp *sum = accum[t][c]->parent_igrp;
            CHECK(wait->enc.offset < sum->enc.offset);
            if (t)
               CHECK(accum[t - 1][c]->parent_igrp->enc.offset < sum->enc.offset);
         }
      }
   }

   ralloc_free(shader);
   return stats;
}

static struct stats test_allocated_blur(pco_ctx *ctx, bool enabled, unsigned sums_before[MAX_TAPS])
{
   set_test_option("PCO_DUAL_DRC", enabled ? "1" : "0");
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                  pco_nir_options(),
                                                  "native 5x5 weighted blur");
   b.shader->info.internal = false;
   nir_def *img = nir_load_preamble(&b, 4, 32, .base = 0);
   nir_def *samp = nir_load_preamble(&b, 4, 32, .base = 4);
   nir_def *base = nir_load_preamble(&b, 2, 32, .base = 8);
   const pco_smp_flags flags = { .dim = PCO_DIM_2D, .fcnorm = true };
   nir_def *acc = NULL;

   /* Model post-texture-lowering NIR for a native RGBA 5x5 shader. In
    * contrast to the physical fixture, run the normal register allocator. */
   for (unsigned tap = 0; tap < MAX_TAPS; ++tap) {
      nir_def *offset = nir_imm_vec2(&b, (float)(tap % 5) / 512.0f,
                                        (float)(tap / 5) / 512.0f);
      nir_def *uv = nir_fadd(&b, base, offset);
      nir_def *payload[16] = { nir_channel(&b, uv, 0), nir_channel(&b, uv, 1) };
      for (unsigned c = 2; c < ARRAY_SIZE(payload); ++c)
         payload[c] = nir_undef(&b, 1, 32);
      nir_def *texel = nir_smp_pco(&b, 4, nir_vec(&b, payload, ARRAY_SIZE(payload)),
                                  img, samp, .smp_flags_pco = flags._, .range = 2);
      nir_def *weight = nir_load_preamble(&b, 1, 32, .base = 10 + tap);
      acc = tap ? nir_ffma(&b, weight, texel, acc) : nir_fmul(&b, weight, texel);
   }
   for (unsigned c = 0; c < 4; ++c)
      nir_store_output(&b, nir_channel(&b, acc, c), nir_imm_int(&b, 0),
                       .component = c, .io_semantics = { .location = FRAG_RESULT_DATA0 });

   pco_data data = { 0 };
   data.fs.outputs[FRAG_RESULT_DATA0].count = 4;
   data.common.preamble.count = data.common.shareds = 10 + MAX_TAPS;
   nir_lower_alu_to_scalar(b.shader, NULL, NULL);
   pco_shader *shader = compile_fixture(ctx, b.shader, &data);

   const uint8_t *binary = pco_shader_binary_data(shader);
   struct stats stats = { .bytes = pco_shader_binary_size(shader),
                          .temps = pco_shader_data(shader)->common.temps };
   unsigned pending = 0, taps = 0, sums = 0, pairs = 0, interleaved_pairs = 0;
   pco_foreach_igrp_in_func (group, pco_entrypoint(shader)) {
      stats.groups++;
      pco_foreach_instr_in_igrp (instr, group) {
         if (instr->op == PCO_OP_FMUL || instr->op == PCO_OP_FMAD)
            sums++;
         if (instr->op == PCO_OP_SMP) {
            CHECK(taps < MAX_TAPS);
            unsigned id = drc(instr);
            CHECK(!(pending & BITFIELD_BIT(id)));
            CHECK(id == 0 || pending == BITFIELD_BIT(0));
            pairs += id;
            pending |= BITFIELD_BIT(id);
            stats.max_in_flight = MAX2(stats.max_in_flight, util_bitcount(pending));
            if (!enabled)
               sums_before[taps] = sums;
            else if (id == 1 && sums < sums_before[taps])
               interleaved_pairs++;
            CHECK((binary[group->enc.offset + group->enc.len.hdr] & 0x08) == id * 0x08);
            taps++;
         } else if (instr->op == PCO_OP_WDF) {
            unsigned id = drc(instr);
            CHECK(pending & BITFIELD_BIT(id));
            pending &= ~BITFIELD_BIT(id);
            CHECK(binary[group->enc.offset + 2] == (id ? 0xea : 0x6a));
         }
      }
   }
   CHECK(!pending && taps == MAX_TAPS && sums == 4 * MAX_TAPS);
   CHECK(stats.max_in_flight == (enabled ? 2 : 1));
   CHECK(!enabled || interleaved_pairs > 1);
   printf("allocated 25-tap blur %s: %u bytes / %u groups / %u temps / 0 spills / "
          "%u pairs (%u hoisted over accumulation)\n",
          enabled ? "on" : "off", stats.bytes, stats.groups, stats.temps,
          pairs, interleaved_pairs);
   ralloc_free(b.shader);
   return stats;
}

static void test_wait_order(pco_ctx *ctx)
{
   pco_builder b = sample_builder(ctx, 25);
   pco_func *func = b.func;
   /* RA can assign a sample's dying UV to the low lanes of its own result. */
   pco_instr *first = sample(&b, 16, 16);
   pco_instr *second = sample(&b, 20, 20);
   /* Use the last lane of the second result first. */
   static const struct test_alu rows[] = {
      ALU(MBYP, 0, 1, 0, 0), ALU(MBYP, 1, 23, 0, 0), ALU(MBYP, 0, 19, 0, 0),
   };
   pco_instr *alu[ARRAY_SIZE(rows)];
   for (unsigned i = 0; i < ARRAY_SIZE(rows); i++)
      alu[i] = emit_test_alu(&b, &rows[i]);
   pco_nop(&b);
   finish(func);
   pco_instr *wait0 = pco_next_instr(first), *wait1 = pco_next_instr(second);
   CHECK(pco_dual_drc(func->parent_shader));
   pco_instr *expected[] = { first, second, alu[0], wait1, alu[1], wait0, alu[2] };
   for (unsigned i = 1; i < ARRAY_SIZE(expected); i++)
      CHECK(pco_next_instr(expected[i - 1]) == expected[i]);
   ralloc_free(func->parent_shader);
}

static void test_barriers(pco_ctx *ctx)
{
   static const enum pco_op barriers[] = {
      PCO_OP_LD, PCO_OP_ST32, PCO_OP_FENCE, PCO_OP_IDF, PCO_OP_WDF,
      PCO_OP_SMP_WRT, PCO_OP_ATOMIC, PCO_OP_ALPHAF, PCO_OP_SAVMSK,
      PCO_OP_BR, PCO_OP_BR_SKIP_NEXT, PCO_OP_EMITPIX, PCO_OP_FDSX,
   };
   char label[80];
   for (unsigned i = 0; i < ARRAY_SIZE(barriers); ++i) {
      for (unsigned after = 0; after <= 1; ++after) {
         snprintf(label, sizeof(label), "%s %s second SMP",
                  pco_op_info[barriers[i]].str, after ? "after" : "before");
         test_case = label;
         pco_builder b = sample_builder(ctx, 25);
         pco_func *func = b.func;
         pco_instr *first = sample(&b, 16, 8);
         pco_instr *boundary = after ? NULL : pco_nop(&b);
         pco_instr *second = sample(&b, 20, 10);
         if (after)
            boundary = pco_nop(&b);
         pco_nop(&b);
         finish(func);
         pco_instr *wait0 = pco_next_instr(first), *wait1 = pco_next_instr(second);
         /* Op-only sentinel; the scheduler must not read its operands. */
         boundary->op = barriers[i];
         CHECK(pco_dual_drc(func->parent_shader) == (bool)after);
         if (after) {
            CHECK(pco_next_instr(first) == second && pco_next_instr(second) == wait0);
            CHECK(pco_next_instr(wait0) == wait1 && pco_next_instr(wait1) == boundary);
         } else {
            CHECK(pco_next_instr(first) == wait0 && pco_next_instr(wait0) == boundary);
            CHECK(pco_next_instr(second) == wait1 && drc(second) == 0);
         }
         ralloc_free(func->parent_shader);
      }
   }
   test_case = "dual-DRC guards";
}

static void test_reject(pco_ctx *ctx)
{
   static const struct { unsigned dst, src2; int uv_src; } accum[] = {
      { 23, 0, -1 }, { 0, 23, -1 }, { 0, 0, 0 }, { 10, 0, 5 },
   };
   static const char *const names[] = {
      "skip target", "cross-block skip target", "different sample blocks",
      "dependent UV", "first UV clobber", "result WAW", "result RAW", "UV WAR",
      "f16", "schedswap", "indexed operand", "gradients", "raw data", "predicate",
      "non-delayable wait", "mismatched DRC", "internal shader",
      "accumulator WAW", "accumulator RAW", "UV after dependent accumulator", "UV WAW",
   };
   for (unsigned i = 0; i < ARRAY_SIZE(names); ++i) {
      test_case = names[i];
      pco_builder b = sample_builder(ctx, 25);
      pco_func *func = b.func;
      pco_shader *shader = func->parent_shader;
      if (i == 0 || i == 1)
         pco_br_skip_next(&b);
      if (i == 1) {
         add_block(func);
         b = add_block(func);
      }
      pco_instr *first = sample(&b, 16, 8);
      if (i == 2)
         b = add_block(func);
      if (i == 3)
         pco_mbyp(&b, temp(10), temp(19)); /* Dependent UV. */
      if (i == 4) {
         pco_mbyp(&b, temp(9), temp(0)); /* First UV cannot be overwritten yet. */
         pco_mbyp(&b, temp(10), temp(9));
      }
      const unsigned first_accum = ARRAY_SIZE(names) - ARRAY_SIZE(accum);
      if (i >= first_accum) {
         unsigned row = i - first_accum;
         pco_fmad(&b, temp(accum[row].dst), shared(18), temp(19), temp(accum[row].src2));
         if (accum[row].uv_src >= 0)
            pco_mbyp(&b, temp(10), temp(accum[row].uv_src));
      }
      pco_instr *second = sample(&b, 20, 10);
      pco_nop(&b);
      finish(func);
      pco_instr *wait0 = pco_next_instr(first), *wait1 = pco_next_instr(second);
      switch (i) {
      case 5: second->dest[0] = pco_ref_chans(temp(19), 4); break; /* WAW */
      case 6: second->src[2] = pco_ref_chans(temp(19), 2); break; /* RAW */
      case 7: first->src[2] = pco_ref_chans(temp(23), 2); break; /* WAR */
      case 8: pco_instr_set_f16(first, true); break;
      case 9: pco_instr_set_schedswap(first, PCO_SCHEDSWAP_SWAP); break;
      case 10: second->src[2] = pco_ref_hwreg_idx(0, 10, PCO_REG_CLASS_TEMP); break;
      case 11: pco_instr_set_lod_mode(second, PCO_LOD_MODE_GRADIENTS); break;
      case 12: pco_instr_set_sb_mode(second, PCO_SB_MODE_RAWDATA); break;
      case 13: pco_instr_set_exec_cnd(second, PCO_EXEC_CND_E1_Z1); break;
      case 14: wait1->delayable_smp_wdf = false; break;
      case 15: wait1->src[0] = pco_ref_drc(PCO_DRC_1); break;
      case 16: shader->is_internal = true; break;
      }
      CHECK(!pco_dual_drc(shader));
      CHECK(pco_next_instr(first) == wait0 && pco_next_instr(second) == wait1);
      CHECK(drc(first) == 0 && drc(second) == 0);
      ralloc_free(shader);
   }
}

static void test_effective_options(pco_ctx *ctx)
{
   const char *saved_skips = pco_skip_passes;
   const uint64_t saved_debug = pco_debug;
   set_test_option("PCO_DUAL_DRC", "0");
   const uint32_t off = pco_get_perf_options();
   set_test_option("PCO_DUAL_DRC", "1");
   for (unsigned i = 0; i < 3; ++i) {
      pco_skip_passes = i == 1 ? "pco_dual_drc" : saved_skips;
      pco_debug = i == 2 ? saved_debug | PCO_DEBUG_NO_DMA_CACHE : saved_debug;
      pco_builder b = sample_builder(ctx, 25);
      sample(&b, 16, 8);
      sample(&b, 20, 10);
      pco_nop(&b);
      finish(b.func);
      CHECK((pco_get_perf_options() != off) == (i == 0));
      CHECK(pco_dual_drc(b.func->parent_shader) == (i == 0));
      ralloc_free(b.func->parent_shader);
   }
   pco_skip_passes = saved_skips;
   pco_debug = saved_debug;
}

int
main(void)
{
   struct pvr_device_info dev;
   glsl_type_singleton_init_or_ref();
   pco_ctx *ctx = test_context("ge8320", &dev);

   set_test_option("PCO_COISSUE", "0");
   pco_skip_passes = "";
   pco_debug &= ~PCO_DEBUG_NO_DMA_CACHE;
   test_effective_options(ctx);
   static const struct {
      unsigned taps;
      bool interleaved;
   } cases[] = { { 4, false }, { 25, false }, { 5, true }, { 25, true } };
   for (unsigned i = 0; i < ARRAY_SIZE(cases); ++i) {
      const unsigned taps = cases[i].taps;
      const bool interleaved = cases[i].interleaved;
      uint8_t sample_encoding[MAX_TAPS][2];
      struct stats off = test_blur(ctx, taps, interleaved, false, sample_encoding);
      struct stats on = test_blur(ctx, taps, interleaved, true, sample_encoding);
      CHECK(off.temps == on.temps);
      printf("%u %s taps: bytes/groups/temps/max-in-flight-SMPs "
             "%u/%u/%u/%u -> %u/%u/%u/%u (%u pairs)\n",
             taps, interleaved ? "interleaved" : "grouped",
             off.bytes, off.groups, off.temps, off.max_in_flight,
             on.bytes, on.groups, on.temps, on.max_in_flight, taps / 2);
   }
   test_wait_order(ctx);
   test_barriers(ctx);
   test_reject(ctx);

   unsigned sums_before[MAX_TAPS];
   struct stats off = test_allocated_blur(ctx, false, sums_before);
   struct stats on = test_allocated_blur(ctx, true, sums_before);
   CHECK(off.temps <= rogue_get_optimal_temps(&dev));
   CHECK(on.temps <= rogue_get_optimal_temps(&dev));
   ralloc_free(ctx);
   glsl_type_singleton_decref();
   return EXIT_SUCCESS;
}
