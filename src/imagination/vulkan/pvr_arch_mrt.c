/*
 * Copyright © 2025 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_iface.h"
#include "pvr_mrt.h"

#include "vk_log.h"
#include "util/u_atomic.h"

#include "pvr_debug.h"

#include "pvr_cmd_buffer.h"
#include "pvr_csb.h"
#include "pvr_device.h"
#include "pvr_formats.h"
#include "pvr_image.h"
#include "pvr_mrt.h"
#include "pvr_pass.h"
#include "pvr_physical_device.h"

#include "pdsc/pdsc_isa_pack.h"
#include "pdsc/programs/pdsc_kick_usc.h"

#include "hwdef/rogue_hw_utils.h"
#include "util/macros.h"
#include "vulkan/vulkan_core.h"
#include "vulkan/runtime/vk_graphics_state.h"
#include "vulkan/runtime/vk_image.h"

/* Which parts of the output registers/a tile buffer are currently allocated. */
struct pvr_mrt_alloc_mask {
   /* Bit array. A bit is set if the corresponding dword is allocated. */
   BITSET_DECLARE(allocs, 8U);
};

struct pvr_mrt_alloc_ctx {
   /* Which pixel output registers are allocated. */
   struct pvr_mrt_alloc_mask output_reg;

   /* Range of allocated output registers. */
   uint32_t output_regs_count;

   /* Number of tile buffers allocated. */
   uint32_t tile_buffers_count;

   /* Which parts of each tile buffer are allocated. Length is
    * tile_buffers_count.
    */
   struct pvr_mrt_alloc_mask tile_buffers[PVR_MAX_TILE_BUFFER_COUNT];
};

static uint32_t pvr_get_accum_format_bitsize(VkFormat vk_format)
{
   return pvr_get_pbe_accum_format_size_in_bytes(vk_format) * 8;
}

/**
 * Check if there is space in a buffer for storing a render target of a
 * specified size.
 */
static int32_t pvr_mrt_alloc_from_buffer(const struct pvr_device_info *dev_info,
                                         struct pvr_mrt_alloc_mask *buffer,
                                         uint32_t pixel_size)
{
   const uint32_t max_out_regs = rogue_get_max_output_regs_per_pixel(dev_info);
   uint32_t alignment = 1U;

   if (PVR_HAS_FEATURE(dev_info, pbe2_in_xe)) {
      /* For a 64-bit/128-bit source format: the start offset must be even. */
      if (pixel_size == 2U || pixel_size == 4U)
         alignment = 2U;
   }

   assert(pixel_size <= max_out_regs);

   for (uint32_t i = 0U; i <= (max_out_regs - pixel_size); i += alignment) {
      if (!BITSET_TEST_COUNT(buffer->allocs, i, pixel_size)) {
         BITSET_SET_COUNT(buffer->allocs, i, pixel_size);
         return i;
      }
   }

   return -1;
}

void pvr_arch_init_mrt_desc(VkFormat format, struct usc_mrt_desc *desc)
{
   uint32_t pixel_size_in_chunks;
   uint32_t pixel_size_in_bits;

   /* TODO: Add support for packing multiple attachments into the same
    * register
    */
   const uint32_t part_bits = 0;
   if (vk_format_is_color(format) &&
       pvr_arch_get_pbe_accum_format(format) == PVR_PBE_ACCUM_FORMAT_INVALID) {
      /* The VkFormat is not supported as a color attachment so `0`.
       * vulkan doesn't seem to restrict vkCreateRenderPass() to supported
       * formats only.
       */
      pixel_size_in_bits = 0;
   } else {
      /* TODO: handle IMG_PIXFMT_A8_UNORM
       *  For alpha only formats alpha is still placed in channel 3, so channels
       *  0-2 need to be allocated but are left unused
       */
      pixel_size_in_bits = pvr_get_accum_format_bitsize(format);
   }

   desc->intermediate_size = DIV_ROUND_UP(pixel_size_in_bits, CHAR_BIT);

   pixel_size_in_chunks = DIV_ROUND_UP(pixel_size_in_bits, 32U);
   for (uint32_t j = 0U; j < pixel_size_in_chunks; j++)
      desc->valid_mask[j] = ~0;

   if (part_bits > 0U)
      desc->valid_mask[pixel_size_in_chunks] = BITFIELD_MASK(part_bits);
}

static VkResult pvr_alloc_mrt(const struct pvr_device_info *dev_info,
                              struct pvr_mrt_alloc_ctx *alloc,
                              struct usc_mrt_setup *setup,
                              unsigned rt,
                              VkFormat format)
{
   struct usc_mrt_resource *resource = &setup->mrt_resources[rt];

   const uint32_t pixel_size =
      DIV_ROUND_UP(pvr_get_accum_format_bitsize(format), 32U);

   const int32_t output_reg =
      pvr_mrt_alloc_from_buffer(dev_info, &alloc->output_reg, pixel_size);

   if (output_reg != -1) {
      resource->type = USC_MRT_RESOURCE_TYPE_OUTPUT_REG;
      resource->reg.output_reg = output_reg;
      resource->reg.offset = 0;

      alloc->output_regs_count =
         MAX2(alloc->output_regs_count, resource->reg.output_reg + pixel_size);
   } else {
      resource->type = USC_MRT_RESOURCE_TYPE_MEMORY;

      unsigned tib = 0;
      for (; tib < alloc->tile_buffers_count; tib++) {
         struct pvr_mrt_alloc_mask *tib_alloc = &alloc->tile_buffers[tib];

         const int32_t tile_buffer_offset =
            pvr_mrt_alloc_from_buffer(dev_info, tib_alloc, pixel_size);

         if (tile_buffer_offset != -1) {
            resource->mem.tile_buffer = tib;
            resource->mem.offset_dw = tile_buffer_offset;
            break;
         }
      }

      if (tib == alloc->tile_buffers_count) {
         if (alloc->tile_buffers_count == PVR_MAX_TILE_BUFFER_COUNT)
            return vk_error(NULL, VK_ERROR_TOO_MANY_OBJECTS);

         resource->mem.tile_buffer = alloc->tile_buffers_count;
         resource->mem.offset_dw = 0;
      }

      /* If needed a new tile buffer than those that were allocated, then wipe
       * it bump the global count.
       */
      if (resource->mem.tile_buffer >= alloc->tile_buffers_count) {
         memset(
            &alloc->tile_buffers[alloc->tile_buffers_count],
            0U,
            sizeof(alloc->tile_buffers[0U]) *
               (resource->mem.tile_buffer + 1U - alloc->tile_buffers_count));
         alloc->tile_buffers_count = resource->mem.tile_buffer + 1U;

         /* Need to add the resource to the new tile buffer */
         struct pvr_mrt_alloc_mask *tib_alloc =
            &alloc->tile_buffers[resource->mem.tile_buffer];

         ASSERTED const int32_t tile_buffer_offset =
            pvr_mrt_alloc_from_buffer(dev_info,
                                      tib_alloc,
                                      pixel_size);
         assert(tile_buffer_offset == 0);
      }

      /* The hardware makes the bit depth of the on-chip storage and memory
       * storage the same so make sure the memory storage is large enough to
       * accommodate the largest render target.
       */
      alloc->output_regs_count =
         MAX2(alloc->output_regs_count, resource->mem.offset_dw + pixel_size);
   }

   pvr_arch_init_mrt_desc(format, &resource->mrt_desc);
   resource->intermediate_size = resource->mrt_desc.intermediate_size;

   setup->num_render_targets++;

   return VK_SUCCESS;
}

VkResult
pvr_arch_mrt_setup_partial_init(struct pvr_device *const device,
                                struct usc_mrt_setup *mrt_setup,
                                uint32_t num_renger_targets,
                                uint32_t num_output_regs,
                                uint32_t num_tile_buffers)
{
   struct usc_mrt_resource *mrt_resources = NULL;

   if (num_renger_targets) {
      const uint32_t size =
         num_renger_targets * sizeof(*mrt_setup->mrt_resources);

      mrt_resources = vk_zalloc(&device->vk.alloc,
                                size,
                                8,
                                VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (!mrt_resources)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *mrt_setup = (struct usc_mrt_setup){
      .num_render_targets = num_renger_targets,
      .num_output_regs = num_output_regs,
      .num_tile_buffers = num_tile_buffers,
      .mrt_resources = mrt_resources,
   };

   return VK_SUCCESS;
}

VkResult
pvr_arch_mrt_setup_expand(struct pvr_device *device,
                          struct usc_mrt_setup *expanded,
                          const struct usc_mrt_setup *packed,
                          uint32_t count,
                          const uint32_t *attachment_map)
{
   VkResult result = pvr_arch_mrt_setup_partial_init(device,
                                                     expanded,
                                                     count,
                                                     packed->num_output_regs,
                                                     packed->num_tile_buffers);
   if (result != VK_SUCCESS)
      return result;

   for (uint32_t i = 0; i < count; i++) {
      if (attachment_map[i] != VK_ATTACHMENT_UNUSED)
         expanded->mrt_resources[i] = packed->mrt_resources[attachment_map[i]];
   }

   return VK_SUCCESS;
}

VkResult
pvr_arch_init_usc_mrt_setup(struct pvr_device *device,
                            uint32_t attachment_count,
                            const VkFormat attachment_formats[attachment_count],
                            struct usc_mrt_setup *setup)
{
   const struct pvr_device_info *dev_info = &device->pdevice->dev_info;
   struct pvr_mrt_alloc_ctx alloc = { 0 };
   VkResult result;

   memset(setup, 0, sizeof(*setup));

   if (!attachment_count)
      goto early_exit;

   setup->mrt_resources =
      vk_alloc(&device->vk.alloc,
               sizeof(*setup->mrt_resources) * attachment_count,
               8U,
               VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!setup->mrt_resources)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   for (unsigned i = 0; i < attachment_count; i++) {
      VkFormat att_format = attachment_formats[i];
      assert(att_format != VK_FORMAT_UNDEFINED);

      result = pvr_alloc_mrt(dev_info, &alloc, setup, i, att_format);
      if (result != VK_SUCCESS) {
         result = vk_error(NULL, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         goto fail;
      }
   }

early_exit:
   setup->num_output_regs = util_next_power_of_two(alloc.output_regs_count);
   setup->num_tile_buffers = alloc.tile_buffers_count;
   return VK_SUCCESS;
fail:
   vk_free(&device->vk.alloc, setup->mrt_resources);
   memset(setup, 0, sizeof(*setup));
   return result;
}

void pvr_arch_destroy_mrt_setup(const struct pvr_device *device,
                                struct usc_mrt_setup *setup)
{
   if (!setup)
      return;

   vk_free(&device->vk.alloc, setup->mrt_resources);
   memset(setup, 0, sizeof(*setup));
}

static bool
pvr_rendering_info_needs_load(const struct pvr_dynamic_render_info *dr_info)
{
   for (unsigned i = 0; i < dr_info->hw_render.color_init_count; i++) {
      const uint32_t index = dr_info->hw_render.color_init[i].index;
      if (index == VK_ATTACHMENT_UNUSED)
         continue;

      const VkAttachmentLoadOp op = dr_info->hw_render.color_init[i].op;
      if (op == VK_ATTACHMENT_LOAD_OP_LOAD || op == VK_ATTACHMENT_LOAD_OP_CLEAR)
         return true;
   }

   return false;
}

#define PVR_LOAD_OP_CACHE_MAX_ENTRIES 64

/* Every word, including formats in inactive slots, participates in the key.
 * Zero the unused resource rows; do not compare the input resource unions.
 */
struct pvr_load_op_cache_key {
   uint32_t clear_mask, load_mask, slice_mask, msaa_mask, layered, depth, count;
   uint32_t formats[PVR_LOAD_OP_CLEARS_LOADS_MAX_RTS];
   uint32_t resources[PVR_LOAD_OP_CLEARS_LOADS_MAX_RTS][4];
};
static_assert(sizeof(struct pvr_load_op_cache_key) ==
              sizeof(uint32_t) * (7 + 5 * PVR_LOAD_OP_CLEARS_LOADS_MAX_RTS),
              "load-op key must not have padding");

struct pvr_load_op_cache_entry {
   struct list_head link;
   struct pvr_load_op_cache_key key;
   struct pvr_load_op_program program;
};

static bool
pvr_load_op_cache_key_init(struct pvr_load_op_cache_key *key,
                           const struct pvr_load_op *load_op)
{
   const __typeof__(load_op->clears_loads_state) *state = &load_op->clears_loads_state;
   const struct usc_mrt_setup *mrt = state->mrt_setup;
   if (!mrt || mrt->num_render_targets > PVR_LOAD_OP_CLEARS_LOADS_MAX_RTS ||
       (mrt->num_render_targets && !mrt->mrt_resources))
      return false;

   const uint32_t rt_mask = state->rt_clear_mask | state->rt_load_mask;
   const uint32_t valid_mask = (1u << mrt->num_render_targets) - 1;
   if ((rt_mask | state->rt_2d_view_3d_mask | state->unresolved_msaa_mask) &
       ~valid_mask)
      return false;

   if (state->depth_clear_to_reg != PVR_NO_DEPTH_CLEAR_TO_REG &&
       (uint32_t)state->depth_clear_to_reg >= mrt->num_render_targets)
      return false;

   *key = (struct pvr_load_op_cache_key){
      .clear_mask = state->rt_clear_mask,
      .load_mask = state->rt_load_mask,
      .slice_mask = state->rt_2d_view_3d_mask,
      .msaa_mask = state->unresolved_msaa_mask,
      .layered = state->rta_load_clear,
      .depth = state->depth_clear_to_reg,
      .count = mrt->num_render_targets,
   };
   for (unsigned i = 0; i < ARRAY_SIZE(key->formats); i++)
      key->formats[i] = state->dest_vk_format[i];

   for (unsigned i = 0; i < key->count; i++) {
      const struct usc_mrt_resource *res = &mrt->mrt_resources[i];
      uint32_t *words = key->resources[i];
      words[0] = res->type;
      words[1] = res->intermediate_size;
      switch (res->type) {
      case USC_MRT_RESOURCE_TYPE_OUTPUT_REG:
         if (res->reg.output_reg >= 8)
            return false;
         words[2] = res->reg.output_reg;
         words[3] = res->reg.offset;
         break;
      case USC_MRT_RESOURCE_TYPE_MEMORY:
         if (res->mem.tile_buffer >= PVR_MAX_TILE_BUFFER_COUNT)
            return false;
         words[2] = res->mem.tile_buffer;
         words[3] = res->mem.offset_dw;
         break;
      default:
         return false;
      }

      const VkFormat format = state->dest_vk_format[i];
      if ((rt_mask & BITFIELD_BIT(i)) &&
          (format == VK_FORMAT_UNDEFINED ||
           pvr_get_pbe_accum_format_size_in_bytes(format) == 0))
         return false;
   }

   return true;
}

static void pvr_load_op_program_fini(struct pvr_load_op_program *program)
{
   pvr_bo_suballoc_free(program->pds_frag_prog.pvr_bo);
   pvr_bo_suballoc_free(program->usc_frag_prog_bo);
   program->pds_frag_prog.pvr_bo = NULL;
   program->usc_frag_prog_bo = NULL;
}

static void pvr_load_op_cache_entry_free(struct pvr_device *device,
                                         struct pvr_load_op_cache_entry *entry)
{
   pvr_load_op_program_fini(&entry->program);
   vk_free(&device->vk.alloc, entry);
}

/* Entries never move or expire before device teardown. */
static const struct pvr_load_op_cache_entry *
pvr_load_op_lookup_locked(struct pvr_device *device,
                          const struct pvr_load_op_cache_key *key)
{
   list_for_each_entry (struct pvr_load_op_cache_entry, entry,
                        &device->load_op_cache, link) {
      if (!memcmp(&entry->key, key, sizeof(*key)))
         return entry;
   }
   return NULL;
}

void pvr_arch_mrt_load_op_cache_fini(struct pvr_device *device)
{
   list_for_each_entry_safe (struct pvr_load_op_cache_entry,
                             entry,
                             &device->load_op_cache,
                             link) {
      list_del(&entry->link);
      pvr_load_op_cache_entry_free(device, entry);
   }
   device->load_op_cache_count = 0;
}

static VkResult pvr_mrt_load_op_init(struct pvr_device *device,
                                     const struct pvr_render_pass_info *rp_info,
                                     struct pvr_load_op *load_op)
{
   const struct pvr_dynamic_render_info *dr_info = rp_info->dr_info;

   load_op->clears_loads_state.depth_clear_to_reg = PVR_NO_DEPTH_CLEAR_TO_REG;
   load_op->clears_loads_state.rta_load_clear = rp_info->rstate->layers > 1;

   assert(dr_info->hw_render.color_init_count <=
          PVR_LOAD_OP_CLEARS_LOADS_MAX_RTS);
   for (unsigned i = 0; i < dr_info->hw_render.color_init_count; i++) {
      const struct pvr_renderpass_colorinit *color_init =
         &dr_info->hw_render.color_init[i];

      assert(color_init->index < rp_info->attachment_count);
      const struct pvr_image_view *view = rp_info->attachments[color_init->index];
      load_op->clears_loads_state.dest_vk_format[i] = view->vk.view_format;

      if (view->vk.image->samples > VK_SAMPLE_COUNT_1_BIT)
         load_op->clears_loads_state.unresolved_msaa_mask |= BITFIELD_BIT(i);

      switch (color_init->op) {
      case VK_ATTACHMENT_LOAD_OP_CLEAR:
         load_op->clears_loads_state.rt_clear_mask |= BITFIELD_BIT(i);
         break;
      case VK_ATTACHMENT_LOAD_OP_LOAD:
         load_op->clears_loads_state.rt_load_mask |= BITFIELD_BIT(i);
         if (pvr_image_view_is_3d_slice(view))
            load_op->clears_loads_state.rt_2d_view_3d_mask |= BITFIELD_BIT(i);
         break;
      case VK_ATTACHMENT_LOAD_OP_DONT_CARE:
      case VK_ATTACHMENT_LOAD_OP_NONE:
         break;
      default:
         UNREACHABLE("unsupported loadOp");
      }
   }

   load_op->clears_loads_state.mrt_setup = &dr_info->hw_render.init_setup;

   load_op->view_mask = dr_info->hw_render.view_mask;
   load_op->is_hw_object = true;
   load_op->hw_render = &dr_info->hw_render;

   return pvr_arch_mrt_load_op_program_init(device, load_op);
}

VkResult pvr_arch_mrt_load_op_program_init(struct pvr_device *device,
                                            struct pvr_load_op *load_op)
{
   struct pvr_load_op_cache_key key;
   const bool cacheable = pvr_load_op_cache_key_init(&key, load_op);
   const struct pvr_load_op_cache_entry *winner = NULL;
   bool full = false;
   if (cacheable) {
      simple_mtx_lock(&device->load_op_cache_mtx);
      winner = pvr_load_op_lookup_locked(device, &key);
      full = device->load_op_cache_count >= PVR_LOAD_OP_CACHE_MAX_ENTRIES;
      simple_mtx_unlock(&device->load_op_cache_mtx);
   }

   if (!winner) {
      /* Generate before allocating optional cache metadata. Keep the existing
       * program intact until generation succeeds (including bound variants).
       */
      struct pvr_load_op tmp = *load_op;
      tmp.program = (struct pvr_load_op_program){ 0 };
      VkResult result = pvr_arch_load_op_shader_generate(device,
                                                         &device->vk.alloc,
                                                         &tmp);
      if (result != VK_SUCCESS)
         return result;

      struct pvr_load_op_cache_entry *entry = NULL;
      if (cacheable && !full)
         entry = vk_alloc(&device->vk.alloc, sizeof(*entry), 8,
                          VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (entry) {
         entry->key = key;
         entry->program = tmp.program;
         simple_mtx_lock(&device->load_op_cache_mtx);
         winner = pvr_load_op_lookup_locked(device, &key);
         if (!winner && device->load_op_cache_count < PVR_LOAD_OP_CACHE_MAX_ENTRIES) {
            list_addtail(&entry->link, &device->load_op_cache);
            device->load_op_cache_count++;
            winner = entry;
         }
         simple_mtx_unlock(&device->load_op_cache_mtx);

         if (winner != entry) {
            if (winner)
               pvr_load_op_program_fini(&tmp.program);
            vk_free(&device->vk.alloc, entry);
         }
      }

      if (!winner)
         load_op->program = tmp.program;
   }

   if (winner)
      load_op->program = winner->program;
   load_op->owns_shader_resources = !winner;
   return VK_SUCCESS;
}

void pvr_arch_load_op_fini(struct pvr_load_op *load_op)
{
   if (load_op->owns_shader_resources)
      pvr_load_op_program_fini(&load_op->program);
}

void pvr_arch_mrt_load_op_state_cleanup(const struct pvr_device *device,
                                        struct pvr_load_op_state *state)
{
   if (!state)
      return;

   while (state->load_op_count > 0) {
      const uint32_t load_op_idx = --state->load_op_count;
      struct pvr_load_op *load_op = &state->load_ops[load_op_idx];

      pvr_arch_load_op_fini(load_op);
   }

   vk_free(&device->vk.alloc, state);
}

static VkResult
pvr_mrt_load_op_state_create(struct pvr_device *device,
                             const struct pvr_render_pass_info *rp_info,
                             struct pvr_load_op_state **state)
{
   struct pvr_load_op_state *load_op_state;
   struct pvr_load_op *load_op;
   VkResult result;

   VK_MULTIALLOC(ma);
   vk_multialloc_add(&ma, &load_op_state, __typeof__(*load_op_state), 1);
   vk_multialloc_add(&ma, &load_op, __typeof__(*load_op), 1);

   if (!vk_multialloc_zalloc(&ma,
                             &device->vk.alloc,
                             VK_SYSTEM_ALLOCATION_SCOPE_DEVICE))
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   result = pvr_mrt_load_op_init(device, rp_info, load_op);
   if (result != VK_SUCCESS) {
      vk_free(&device->vk.alloc, load_op_state);
      return result;
   }

   /* Dynamic rendering has identical operations for every active view. */
   load_op_state->load_ops = load_op;
   load_op_state->load_op_count = 1;
   *state = load_op_state;

   return VK_SUCCESS;
}

/* TODO: Can we gaurantee that if we have at least one render target there will
 * be a render target allocated as a REG?
 */
static inline bool
pvr_needs_output_register_writes(const struct usc_mrt_setup *setup)
{
   for (uint32_t i = 0; i < setup->num_render_targets; i++) {
      struct usc_mrt_resource *mrt_resource = &setup->mrt_resources[i];

      if (mrt_resource->type == USC_MRT_RESOURCE_TYPE_OUTPUT_REG)
         return true;
   }

   return false;
}

static inline VkResult
pvr_mrt_add_missing_output_register_write(struct pvr_device *device,
                                          struct usc_mrt_setup *setup)
{
   const uint32_t last = setup->num_render_targets;
   struct usc_mrt_resource *mrt_resources;

   if (pvr_needs_output_register_writes(setup))
      return VK_SUCCESS;

   setup->num_render_targets++;

   mrt_resources =
      vk_realloc(&device->vk.alloc,
                 setup->mrt_resources,
                 setup->num_render_targets * sizeof(*mrt_resources),
                 8U,
                 VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (!mrt_resources) {
      setup->num_render_targets--;
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   setup->mrt_resources = mrt_resources;

   mrt_resources[last].type = USC_MRT_RESOURCE_TYPE_OUTPUT_REG;
   mrt_resources[last].reg.output_reg = 0U;
   mrt_resources[last].reg.offset = 0U;
   mrt_resources[last].intermediate_size = 4U;
   mrt_resources[last].mrt_desc.intermediate_size = 4U;
   mrt_resources[last].mrt_desc.priority = 0U;
   mrt_resources[last].mrt_desc.valid_mask[0U] = ~0;
   mrt_resources[last].mrt_desc.valid_mask[1U] = ~0;
   mrt_resources[last].mrt_desc.valid_mask[2U] = ~0;
   mrt_resources[last].mrt_desc.valid_mask[3U] = ~0;

   return VK_SUCCESS;
}

VkResult pvr_arch_mrt_load_ops_setup(struct pvr_cmd_buffer *cmd_buffer,
                                     struct pvr_load_op_state **load_op_state)
{
   const struct pvr_cmd_buffer_state *state = &cmd_buffer->state;
   const struct pvr_dynamic_render_info *dr_info =
      state->render_pass_info.dr_info;
   struct pvr_device *device = cmd_buffer->device;
   VkResult result = VK_SUCCESS;

   if (dr_info->mrt_setup->num_tile_buffers) {
      result = pvr_device_tile_buffer_ensure_cap(
         device,
         dr_info->mrt_setup->num_tile_buffers);

      if (result != VK_SUCCESS)
         return result;
   }

   if (!pvr_rendering_info_needs_load(dr_info))
      return VK_SUCCESS;

   result =
      pvr_mrt_add_missing_output_register_write(device, dr_info->mrt_setup);
   if (result != VK_SUCCESS)
      return result;

   result = pvr_mrt_load_op_state_create(device,
                                         &state->render_pass_info,
                                         load_op_state);

   return result;
}

static VkResult pvr_pds_fragment_program_create_and_upload(
   struct pvr_device *device,
   const VkAllocationCallbacks *allocator,
   pco_shader *fs,
   struct pvr_suballoc_bo *shader_bo,
   struct pvr_pds_upload *pds_frag_prog,
   bool msaa)
{
   pco_data *fs_data = pco_shader_data(fs);
   VkResult result;

   const pvr_dev_addr_t exec_addr =
      PVR_DEV_ADDR_OFFSET(shader_bo->dev_addr, fs_data->common.entry_offset);

   pdsc_program *p = device->pdsc_precomp_programs.kick_usc;

   struct pdsc_doutu_src0 doutu = {
      .exe_off = exec_addr.addr,
      .temps = fs_data->common.temps,
      .sample_rate = msaa ? PDSC_DOUTU_SAMPLE_RATE_FULL
                          : PDSC_DOUTU_SAMPLE_RATE_INSTANCE,
      .dual_phase = fs_data->fs.uses.phase_change
   };

   unsigned code_offset = 32;
   result = pvr_bo_suballoc(&device->suballoc_pds,
                            pdsc_program_linked_size(p, code_offset),
                            code_offset,
                            true,
                            &pds_frag_prog->pvr_bo);
   if (result != VK_SUCCESS)
      return result;

   pds_frag_prog->code_offset =
      (pds_frag_prog->pvr_bo->dev_addr.addr + code_offset) -
      device->heaps.pds_heap->base_addr.addr;
   pds_frag_prog->code_size = pdsc_program_code_size(p);
   pds_frag_prog->data_offset = (pds_frag_prog->pvr_bo->dev_addr.addr) -
                                device->heaps.pds_heap->base_addr.addr;
   pds_frag_prog->data_size = pdsc_program_data_size(p);

   uint32_t *map = pvr_bo_suballoc_get_map_addr(pds_frag_prog->pvr_bo);
   void *patch_addr = pdsc_program_write_linked(p, map, code_offset);
   pdsc_patch_kick_usc(p, &doutu, patch_addr);

   return VK_SUCCESS;
}

VkResult
pvr_arch_load_op_shader_generate(struct pvr_device *device,
                                 const VkAllocationCallbacks *allocator,
                                 struct pvr_load_op *load_op)
{
   const struct pvr_device_info *dev_info = &device->pdevice->dev_info;
   const uint32_t cache_line_size = pvr_get_slc_cache_line_size(dev_info);

   pco_shader *loadop = pvr_uscgen_loadop(device->pdevice->pco_ctx, load_op);

   VkResult result = pvr_gpu_upload_usc(device,
                                        pco_shader_binary_data(loadop),
                                        pco_shader_binary_size(loadop),
                                        cache_line_size,
                                        &load_op->program.usc_frag_prog_bo);

   if (result != VK_SUCCESS) {
      ralloc_free(loadop);
      return result;
   }

   const bool msaa = load_op->clears_loads_state.unresolved_msaa_mask &
                     load_op->clears_loads_state.rt_load_mask;

   result =
      pvr_pds_fragment_program_create_and_upload(device,
                                                 allocator,
                                                 loadop,
                                                 load_op->program.usc_frag_prog_bo,
                                                 &load_op->program.pds_frag_prog,
                                                 msaa);

   load_op->program.temps_count = pco_shader_data(loadop)->common.temps;
   ralloc_free(loadop);

   if (result != VK_SUCCESS)
      goto err_free_usc_frag_prog_bo;

   load_op->owns_shader_resources = true;
   return VK_SUCCESS;

err_free_usc_frag_prog_bo:
   pvr_bo_suballoc_free(load_op->program.usc_frag_prog_bo);

   return result;
}
