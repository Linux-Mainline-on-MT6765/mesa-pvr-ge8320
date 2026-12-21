/* SPDX-License-Identifier: MIT */
#ifndef PCO_TEST_HELPERS_H
#define PCO_TEST_HELPERS_H

#include "common/pvr_device_info.h"
#include "pco_builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *test_case;

#define CHECK(expr)                                                         \
   do {                                                                     \
      if (!(expr)) {                                                        \
         fprintf(stderr, "%s:%d: %s%s%s: %s\n", __FILE__, __LINE__, __func__, \
                 test_case ? ": " : "", test_case ? test_case : "", #expr);   \
         exit(EXIT_FAILURE);                                                \
      }                                                                     \
   } while (0)

static inline pco_ctx *test_context(const char *name, struct pvr_device_info *dev)
{
   static const struct pvr_device_runtime_info runtime;
   CHECK(pvr_device_info_init_public_name(dev, name));
   return pco_ctx_create(dev, &runtime, NULL);
}

static inline pco_block *test_block(pco_func *func, pco_cf_node *parent, struct list_head *body)
{
   pco_block *block = pco_block_create(func);
   block->cf_node.parent = parent;
   list_addtail(&block->cf_node.link, body);
   return block;
}

static inline pco_builder add_block(pco_func *func)
{
   pco_block *block = test_block(func, &func->cf_node, &func->body);
   return pco_builder_create(func, pco_cursor_after_block(block));
}

static inline pco_builder test_builder(pco_ctx *ctx, nir_shader *nir)
{
   pco_shader *shader = pco_shader_create(ctx, nir, NULL);
   return add_block(pco_func_create(shader, PCO_FUNC_TYPE_ENTRYPOINT, 0));
}

static inline pco_ref temp(unsigned index)
{
   return pco_ref_hwreg(index, PCO_REG_CLASS_TEMP);
}

/* Straight-line physical ALU rows. The caller retains the emitted handles for
 * order, register placement and encoding checks. */
enum { TEST_ABS = 1, TEST_NEG = 2, TEST_FLR = 4 };
struct test_alu {
   enum pco_op op;
   unsigned dst, src[3], mods[3];
   bool sat;
};

#define ALU(op, dst, a, b, c) { PCO_OP_##op, dst, { a, b, c } }
#define ALU_MOD(op, dst, a, b, c, ma, mb, mc, sat) \
   { PCO_OP_##op, dst, { a, b, c }, { ma, mb, mc }, sat }

static inline pco_instr *emit_test_alu(pco_builder *b, const struct test_alu *row)
{
   pco_ref dst = temp(row->dst), src[3];
   for (unsigned j = 0; j < 3; j++) {
      src[j] = temp(row->src[j]);
      src[j].abs = !!(row->mods[j] & TEST_ABS);
      src[j].neg = !!(row->mods[j] & TEST_NEG);
      src[j].flr = !!(row->mods[j] & TEST_FLR);
   }
   switch (row->op) {
   case PCO_OP_MBYP: return pco_mbyp(b, dst, src[0]);
   case PCO_OP_MOVI32: return pco_movi32(b, dst, pco_ref_imm32(row->src[0]));
   case PCO_OP_FADD: return pco_fadd(b, dst, src[0], src[1], .sat = row->sat);
   case PCO_OP_FMUL: return pco_fmul(b, dst, src[0], src[1], .sat = row->sat);
   case PCO_OP_FMAD: return pco_fmad(b, dst, src[0], src[1], src[2], .sat = row->sat);
   default: UNREACHABLE("Not an ALU test op");
   }
}

static inline pco_instr *
emit_test_sample(pco_builder *b, enum pco_drc drc, unsigned dst, unsigned uv,
                 unsigned tex, unsigned sampler, unsigned chans, bool fcnorm)
{
   return pco_smp(b, pco_ref_chans(temp(dst), chans), pco_ref_drc(drc),
                  pco_ref_hwreg_vec(tex, PCO_REG_CLASS_SHARED, 4),
                  pco_ref_chans(temp(uv), 2),
                  pco_ref_hwreg_vec(sampler, PCO_REG_CLASS_SHARED, 4),
                  pco_ref_null(), fcnorm ? pco_ref_imm8(chans) : pco_ref_imm32(chans),
                  .dim = PCO_DIM_2D, .fcnorm = fcnorm);
}

static inline void check_hex(const uint8_t *binary, size_t size, const char *golden)
{
   const char digits[] = "0123456789abcdef";
   CHECK(strlen(golden) == 2 * size);
   for (size_t i = 0; i < size; i++) {
      const char *hi = strchr(digits, golden[2 * i]);
      const char *lo = strchr(digits, golden[2 * i + 1]);
      CHECK(hi && lo);
      const uint8_t expected = ((hi - digits) << 4) | (lo - digits);
      if (expected != binary[i])
         fprintf(stderr, "byte %zu: expected %02x, got %02x\n", i, expected, binary[i]);
      CHECK(expected == binary[i]);
   }
}

static inline void set_test_option(const char *name, const char *value)
{
   CHECK((value ? setenv(name, value, 1) : unsetenv(name)) == 0);
}

static inline unsigned count_igrps(pco_func *func)
{
   unsigned count = 0;
   pco_foreach_igrp_in_func (group, func)
      count++;
   return count;
}

struct test_binary {
   uint8_t bytes[256];
   size_t size;
};

static inline void capture_binary(struct test_binary *out, pco_shader *shader)
{
   out->size = pco_shader_binary_size(shader);
   CHECK(out->size <= sizeof(out->bytes));
   memcpy(out->bytes, pco_shader_binary_data(shader), out->size);
}

static inline void check_binary(const struct test_binary *ref, pco_shader *shader)
{
   CHECK(pco_shader_binary_size(shader) == ref->size);
   CHECK(memcmp(pco_shader_binary_data(shader), ref->bytes, ref->size) == 0);
}

static inline void
check_skip_offset(pco_shader *shader, const pco_igrp *branch,
                  const pco_igrp *target)
{
   const uint8_t *binary = pco_shader_binary_data(shader);
   const uint8_t *ctrl = binary + branch->enc.offset + branch->enc.len.hdr;
   const uint32_t offset = (ctrl[1] & 0xfe) | (ctrl[2] << 8) | (ctrl[3] << 16) |
                           ((uint32_t)ctrl[4] << 24);
   CHECK(branch->enc.offset + offset == target->enc.offset);
}

/* Build a post-RA fragment fixture with a fixed physical TEMP footprint. */
static inline pco_builder sample_builder(pco_ctx *ctx, unsigned temps)
{
   static nir_shader nir = { .info.stage = MESA_SHADER_FRAGMENT };
   pco_builder b = test_builder(ctx, &nir);
   b.func->temps = temps;
   return b;
}

static inline void end_sample_fixture(pco_shader *shader)
{
   shader->is_legalized = true;
   CHECK(pco_end(shader));
}

static inline void check_wait_encoding(pco_shader *shader, const pco_igrp *group, unsigned drc)
{
   const uint8_t *binary = pco_shader_binary_data(shader);
   CHECK(group->enc.len.total == 4);
   check_hex(binary + group->enc.offset, 4, drc == PCO_DRC_0 ? "02806aff" : "0280eaff");
}

static inline pco_shader *compile_fixture(pco_ctx *ctx, nir_shader *nir, pco_data *data)
{
   pco_postprocess_nir(ctx, nir, data);
   pco_shader *shader = pco_trans_nir(ctx, nir, data, nir);
   CHECK(shader);
   pco_process_ir(ctx, shader);
   pco_encode_ir(ctx, shader);
   CHECK(!pco_shader_data(shader)->common.spilled_temps);
   return shader;
}

#endif
