/*
 * Copyright © 2026
 * SPDX-License-Identifier: MIT
 */

#include "nir_test.h"

#ifndef _WIN32
#include <pthread.h>
#include <vector>

class nir_dominance_test : public nir_test {
protected:
   nir_dominance_test() : nir_test("nir_dominance_test") {}
};

static void *
calculate_dominance(void *data)
{
   nir_function_impl *impl = static_cast<nir_function_impl *>(data);
   nir_metadata_require(impl, nir_metadata_dominance);
   return nullptr;
}

TEST_F(nir_dominance_test, deep_tree_small_stack_and_recalculation)
{
   constexpr unsigned depth = 4096;
   nir_def *condition = nir_imm_true(b);
   for (unsigned i = 0; i < depth; i++)
      nir_push_if(b, condition);
   for (unsigned i = 0; i < depth; i++)
      nir_pop_if(b, nullptr);

   /* Indexing is separate from dominance so the limited stack exercises
    * the dominator traversal itself rather than CFG indexing.
    */
   nir_metadata_require(b->impl, nir_metadata_block_index);
   for (unsigned pass = 0; pass < 2; pass++) {
      pthread_attr_t attr;
      pthread_t thread;
      ASSERT_EQ(0, pthread_attr_init(&attr));
      ASSERT_EQ(0, pthread_attr_setstacksize(&attr, 128 * 1024));
      ASSERT_EQ(0, pthread_create(&thread, &attr, calculate_dominance, b->impl));
      ASSERT_EQ(0, pthread_attr_destroy(&attr));
      ASSERT_EQ(0, pthread_join(thread, nullptr));

      struct event { nir_block *block; bool exit; unsigned depth; };
      std::vector<event> events = {{nir_start_block(b->impl), false, 1}};
      uint32_t index = 1;
      unsigned max_depth = 0;
      while (!events.empty()) {
         event e = events.back();
         events.pop_back();
         if (e.exit) {
            EXPECT_EQ(index++, e.block->dom_post_index);
         } else {
            max_depth = MAX2(max_depth, e.depth);
            EXPECT_EQ(index++, e.block->dom_pre_index);
            events.push_back({e.block, true, e.depth});
            for (unsigned i = e.block->num_dom_children; i > 0; i--) {
               nir_block *child = e.block->dom_children[i - 1];
               EXPECT_EQ(e.block, child->imm_dom);
               EXPECT_TRUE(nir_block_dominates(e.block, child));
               events.push_back({child, false, e.depth + 1});
            }
         }
      }
      EXPECT_GE(max_depth, depth);
      b->impl->valid_metadata = nir_metadata_block_index;
   }
}
#endif
