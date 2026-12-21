/* SPDX-License-Identifier: MIT */
#ifndef PCO_TEST_HELPERS_H
#define PCO_TEST_HELPERS_H

#include "common/pvr_device_info.h"
#include "pco_builder.h"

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

#endif
