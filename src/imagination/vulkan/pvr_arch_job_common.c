/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <stdbool.h>
#include <stdint.h>

#include "hwdef/rogue_hw_defs.h"
#include "hwdef/rogue_hw_utils.h"
#include "pvr_csb_enum_helpers.h"
#include "pvr_device_info.h"
#include "pvr_formats.h"
#include "pvr_job_common.h"
#include "pvr_rogue_render.h"
#include "util/macros.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_format.h"
#include "vk_object.h"

void pvr_arch_pbe_get_src_format_and_gamma(VkFormat vk_format,
                                           enum pvr_pbe_gamma default_gamma,
                                           bool with_packed_usc_channel,
                                           uint32_t *const src_format_out,
                                           enum pvr_pbe_gamma *const gamma_out)
{
   const struct util_format_description *desc =
      vk_format_description(vk_format);
   uint32_t chan_0_width = desc->channel[0].size;

   *gamma_out = default_gamma;

   if (pvr_vk_format_has_32bit_component(vk_format) ||
       vk_format_is_int(vk_format)) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL;
   } else if (vk_format_is_float(vk_format)) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_F16_PER_CHANNEL;
   } else if (vk_format_is_srgb(vk_format)) {
      *gamma_out = PVR_PBE_GAMMA_ENABLED;

      /* F16 source for gamma'd formats. */
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_F16_PER_CHANNEL;
   } else if (vk_format_has_depth(vk_format) &&
              vk_format_get_component_bits(vk_format,
                                           UTIL_FORMAT_COLORSPACE_ZS,
                                           0) > 16) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL;
   } else if (vk_format_has_stencil(vk_format) &&
              vk_format_get_component_bits(vk_format,
                                           UTIL_FORMAT_COLORSPACE_ZS,
                                           1) > 0) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL;
   } else if (chan_0_width > 16) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL;
   } else if (chan_0_width > 8) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_F16_PER_CHANNEL;
   } else if (!with_packed_usc_channel) {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_F16_PER_CHANNEL;
   } else {
      *src_format_out = ROGUE_PBESTATE_SOURCE_FORMAT_8_PER_CHANNEL;
   }
}

void pvr_arch_pbe_pack_empty_state(
   uint32_t words[static const ROGUE_NUM_PBESTATE_STATE_WORDS])
{
   STATIC_ASSERT(ROGUE_NUM_PBESTATE_STATE_WORDS ==
                 PVR_ROGUE_NUM_PBESTATE_STATE_WORDS);

   pvr_rogue_setup_pbe_empty_state(words);
}

static enum pvr_rogue_memlayout
pvr_rogue_memlayout_from_pvr(enum pvr_memlayout mem_layout)
{
   switch (mem_layout) {
   case PVR_MEMLAYOUT_TWIDDLED:
      return PVR_ROGUE_MEMLAYOUT_TWIDDLED;
   case PVR_MEMLAYOUT_3DTWIDDLED:
      return PVR_ROGUE_MEMLAYOUT_3DTWIDDLED;
   case PVR_MEMLAYOUT_LINEAR:
   default:
      return PVR_ROGUE_MEMLAYOUT_LINEAR;
   }
}

void pvr_arch_pbe_pack_state(
   const struct pvr_device_info *dev_info,
   const struct pvr_pbe_surf_params *surface_params,
   const struct pvr_pbe_render_params *render_params,
   uint32_t pbe_cs_words[static const ROGUE_NUM_PBESTATE_STATE_WORDS],
   uint64_t pbe_reg_words[static const ROGUE_NUM_PBESTATE_REG_WORDS])
{
   const struct pvr_rogue_pbe_surf_params surf = {
      .addr = surface_params->addr.addr,
      .stride = surface_params->stride,
      .width = surface_params->width,
      .height = surface_params->height,
      .depth = surface_params->depth,
      .swizzle = {
         surface_params->swizzle[0],
         surface_params->swizzle[1],
         surface_params->swizzle[2],
         surface_params->swizzle[3],
      },
      .pbe_packmode = surface_params->pbe_packmode,
      .source_format = surface_params->source_format,
      .mem_layout = pvr_rogue_memlayout_from_pvr(surface_params->mem_layout),
      .down_scale = surface_params->down_scale,
      .nr_components = surface_params->nr_components,
      .is_normalized = surface_params->is_normalized,
      .gamma = (enum pvr_rogue_pbe_gamma)surface_params->gamma,
   };
   const struct pvr_rogue_pbe_render_params render = {
      .min_x_clip = render_params->min_x_clip,
      .max_x_clip = render_params->max_x_clip,
      .min_y_clip = render_params->min_y_clip,
      .max_y_clip = render_params->max_y_clip,
      .source_start = (enum pvr_rogue_pbe_source_start)render_params->source_start,
      .slice = render_params->slice,
      .mrt_index = render_params->mrt_index,
      .z_only_render = surface_params->z_only_render,
   };

   STATIC_ASSERT(ROGUE_NUM_PBESTATE_STATE_WORDS ==
                 PVR_ROGUE_NUM_PBESTATE_STATE_WORDS);
   STATIC_ASSERT(ROGUE_NUM_PBESTATE_REG_WORDS ==
                 PVR_ROGUE_NUM_PBESTATE_REG_WORDS);

   pvr_rogue_setup_pbe_state(dev_info,
                            &surf,
                            &render,
                            pbe_cs_words,
                            pbe_reg_words);
}

void pvr_arch_setup_tiles_in_flight(
   const struct pvr_device_info *dev_info,
   const struct pvr_device_runtime_info *dev_runtime_info,
   uint32_t msaa_mode,
   uint32_t pixel_width,
   bool paired_tiles,
   uint32_t max_tiles_in_flight,
   uint32_t *const isp_ctl_out,
   uint32_t *const pixel_ctl_out)
{
   pvr_rogue_calc_tiles_in_flight(dev_info,
                                   dev_runtime_info,
                                   msaa_mode,
                                   pixel_width,
                                   paired_tiles,
                                   max_tiles_in_flight,
                                   isp_ctl_out,
                                   pixel_ctl_out);
}
