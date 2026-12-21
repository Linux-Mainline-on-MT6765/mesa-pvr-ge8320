/* SPDX-License-Identifier: MIT */
/* Tests the recording metadata allocation without a Vulkan or DRM device. */
#include "../pvr_arch_cmd_buffer.c"
#include "pvr_mock_helpers.h"

struct test_allocator {
   void *ptr;
   size_t size;
   unsigned calls;
   bool fail;
};

static void *VKAPI_CALL test_alloc(void *user, size_t size, size_t alignment,
                                   VkSystemAllocationScope scope)
{
   struct test_allocator *state = user;
   CHECK(!state->ptr);
   CHECK(scope == VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   state->calls++;
   if (state->fail)
      return NULL;

   state->ptr = malloc(size);
   CHECK(state->ptr && (uintptr_t)state->ptr % alignment == 0);
   state->size = size;
   memset(state->ptr, 0xff, size);
   return state->ptr;
}

static void VKAPI_CALL test_free(void *user, void *ptr)
{
   struct test_allocator *state = user;
   CHECK(ptr && ptr == state->ptr);
   free(ptr);
   state->ptr = NULL;
}

int main(void)
{
   CASE("metadata allocation");
   struct test_allocator state = { 0 };
   const VkAllocationCallbacks alloc = {
      .pUserData = &state,
      .pfnAllocation = test_alloc,
      .pfnFree = test_free,
   };
   const uint32_t cases[][2] = {
      { 0, 0 },                    /* no attachments */
      { 0, 4 },                    /* holes only */
      { 1, 0 },                    /* depth/stencil only */
      { 1, 1 },                    /* color only */
      { 2, 4 },                    /* sparse color slots plus depth */
      { 2 * (PVR_MAX_COLOR_ATTACHMENTS + 1), PVR_MAX_COLOR_ATTACHMENTS },
   };

   for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
      STEP(i);
      const uint32_t attachments = cases[i][0], colors = cases[i][1];
      struct pvr_dynamic_render_info *info =
         pvr_dynamic_render_info_alloc(&alloc, attachments, colors);
      CHECK(info && info == state.ptr && state.calls == i + 1);
      CHECK(info->ref_count == 1);
      CHECK(info->attachment_count == attachments);
      CHECK(info->color_attachment_count == colors);
      const struct {
         const void *ptr;
         size_t size, alignment;
      } tails[] = {
         { info->mrt_setup, sizeof(*info->mrt_setup), alignof(struct usc_mrt_setup) },
         { info->attachments, attachments * sizeof(*info->attachments),
           alignof(struct pvr_render_pass_attachment) },
         { info->color_attachments, colors * sizeof(*info->color_attachments),
           alignof(struct pvr_color_attachment_output_map) },
      };
      const uintptr_t base = (uintptr_t)state.ptr;
      size_t end = sizeof(*info);
      for (unsigned j = 0; j < ARRAY_SIZE(tails); j++) {
         const uint8_t *ptr = tails[j].ptr;
         const size_t size = tails[j].size;
         if (!size) {
            CHECK(!ptr);
            continue;
         }
         CHECK((uintptr_t)ptr % tails[j].alignment == 0);
         CHECK((uintptr_t)ptr >= base);
         const size_t offset = (uintptr_t)ptr - base;
         CHECK(offset >= end && offset <= state.size && size <= state.size - offset);
         end = offset + size;
         for (size_t byte = 0; byte < size; byte++)
            CHECK(ptr[byte] == 0);
      }
      vk_free(&alloc, info);
   }

   CASE("metadata allocation failure");
   state.fail = true;
   CHECK(!pvr_dynamic_render_info_alloc(&alloc, 2, 4));
   CHECK(!state.ptr && state.calls == ARRAY_SIZE(cases) + 1);
   puts("PVR dynamic render info mock (layout, one allocation, and OOM): PASS");
   return 0;
}
