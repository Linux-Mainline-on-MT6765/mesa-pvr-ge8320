/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_formats.h"

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "pvr_rogue_format.h"
#include "pvr_types.h"

/* The generated CSB headers expect the address type hooks from pvr_csb.h. */
#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/pbestate.h"
#include "csbgen/rogue/texstate.h"

#include "util/log.h"
#include "vk_enum_to_str.h"
#include "vk_format.h"

struct pvr_format_table pvr_arch_get_format_table(void)
{
   return pvr_rogue_format_table();
}

static inline const struct pvr_format *get_format(VkFormat vk_format)
{
   enum pipe_format format = vk_format_to_pipe_format(vk_format);
   const struct pvr_format *pvr_format = pvr_rogue_format(format);

   if (!pvr_format) {
      mesa_logd("Format %s(%d) not supported\n",
                vk_Format_to_str(vk_format),
                vk_format);
   }

   return pvr_format;
}

uint32_t pvr_arch_get_tex_format(VkFormat vk_format)
{
   enum pipe_format format = vk_format_to_pipe_format(vk_format);

   if (!get_format(vk_format))
      return ROGUE_TEXSTATE_FORMAT_INVALID;

   return pvr_rogue_format_tex_format(format);
}

uint32_t pvr_arch_get_tex_format_aspect(VkFormat vk_format,
                                        VkImageAspectFlags aspect_mask)
{
   const struct pvr_format *pvr_format = get_format(vk_format);
   if (pvr_format) {
      if (aspect_mask == VK_IMAGE_ASPECT_DEPTH_BIT)
         return pvr_format->depth_tex_format;
      else if (aspect_mask == VK_IMAGE_ASPECT_STENCIL_BIT)
         return pvr_format->stencil_tex_format;

      return pvr_format->tex_format;
   }

   return ROGUE_TEXSTATE_FORMAT_INVALID;
}

uint32_t pvr_arch_get_pbe_packmode(VkFormat vk_format)
{
   return pvr_rogue_format_pbe_packmode(vk_format_to_pipe_format(vk_format));
}

uint32_t pvr_arch_get_pbe_accum_format(VkFormat vk_format)
{
   return pvr_rogue_format_pbe_accum_format(
      vk_format_to_pipe_format(vk_format));
}

bool pvr_arch_format_is_pbe_downscalable(const struct pvr_device_info *dev_info,
                                         VkFormat vk_format)
{
   return pvr_rogue_pbe_format_is_downscalable(
      dev_info,
      vk_format_to_pipe_format(vk_format));
}
