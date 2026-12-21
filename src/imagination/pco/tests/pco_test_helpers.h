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

static inline pco_ctx *
test_context(const char *name, struct pvr_device_info *dev)
{
   static const struct pvr_device_runtime_info runtime;
   CHECK(pvr_device_info_init_public_name(dev, name));
   return pco_ctx_create(dev, &runtime, NULL);
}

static inline pco_block *
test_block(pco_func *func, pco_cf_node *parent, struct list_head *body)
{
   pco_block *block = pco_block_create(func);
   block->cf_node.parent = parent;
   list_addtail(&block->cf_node.link, body);
   return block;
}

static inline pco_builder
add_block(pco_func *func)
{
   pco_block *block = test_block(func, &func->cf_node, &func->body);
   return pco_builder_create(func, pco_cursor_after_block(block));
}

static inline pco_builder
test_builder(pco_ctx *ctx, nir_shader *nir)
{
   pco_shader *shader = pco_shader_create(ctx, nir, NULL);
   return add_block(pco_func_create(shader, PCO_FUNC_TYPE_ENTRYPOINT, 0));
}

static inline pco_ref
temp(unsigned index)
{
   return pco_ref_hwreg(index, PCO_REG_CLASS_TEMP);
}

static inline void
set_test_option(const char *name, const char *value)
{
   CHECK((value ? setenv(name, value, 1) : unsetenv(name)) == 0);
}

static inline unsigned
count_igrps(pco_func *func)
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

static inline void
capture_binary(struct test_binary *out, pco_shader *shader)
{
   out->size = pco_shader_binary_size(shader);
   CHECK(out->size <= sizeof(out->bytes));
   memcpy(out->bytes, pco_shader_binary_data(shader), out->size);
}

static inline void
check_binary(const struct test_binary *ref, pco_shader *shader)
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

#endif
