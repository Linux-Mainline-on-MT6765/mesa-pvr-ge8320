/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_rogue_render.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hwdef/rogue_hw_defs.h"
#include "hwdef/rogue_hw_utils.h"
#include "pvr_device_info.h"
#include "pvr_limits.h"
#include "pvr_types.h"

#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_math.h"

#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/cr.h"
#include "csbgen/rogue/kmd_stream.h"
#include "csbgen/rogue/pbestate.h"
#include "csbgen/rogue/ppp.h"
#include "csbgen/rogue/vdm.h"

#define pvr_rogue_cmd_length(x) ROGUE_##x##_length
#define pvr_rogue_cmd_header(x) ROGUE_##x##_header
#define pvr_rogue_cmd_pack(x) ROGUE_##x##_pack
#define pvr_rogue_cmd_unpack(x) ROGUE_##x##_unpack

/* Vulkan-free version of pvr_csb_pack() for shared FW stream packing. */
#define pvr_rogue_csb_pack(_dst, cmd, name)                           \
   for (struct ROGUE_##cmd name = { pvr_rogue_cmd_header(cmd) },      \
                           *_loop_terminate = &name;                  \
        __builtin_expect(_loop_terminate != NULL, 1);                 \
        ({                                                            \
           STATIC_ASSERT(sizeof(*(_dst)) ==                           \
                         PVR_DW_TO_BYTES(pvr_rogue_cmd_length(cmd))); \
           pvr_rogue_cmd_pack(cmd)((_dst), &name);                    \
           _loop_terminate = NULL;                                    \
        }))

#define pvr_rogue_csb_unpack(_src, cmd)                          \
   ({                                                            \
      struct ROGUE_##cmd _name;                                  \
      STATIC_ASSERT(sizeof(*(_src)) ==                           \
                    PVR_DW_TO_BYTES(pvr_rogue_cmd_length(cmd))); \
      pvr_rogue_cmd_unpack(cmd)((_src), &_name);                 \
      _name;                                                     \
   })

static void pvr_rogue_get_samples_in_xy(uint32_t samples,
                                        uint32_t *const x_out,
                                        uint32_t *const y_out)
{
   switch (samples) {
   case 1:
      *x_out = 1;
      *y_out = 1;
      break;
   case 2:
      *x_out = 1;
      *y_out = 2;
      break;
   case 4:
      *x_out = 2;
      *y_out = 2;
      break;
   case 8:
      *x_out = 2;
      *y_out = 4;
      break;
   default:
      UNREACHABLE("Unsupported number of samples");
   }
}

void pvr_rogue_rt_mtile_info_setup(const struct pvr_device_info *dev_info,
                                   struct pvr_rt_mtile_info *info,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t samples)
{
   uint32_t samples_in_x;
   uint32_t samples_in_y;

   pvr_rogue_get_samples_in_xy(samples, &samples_in_x, &samples_in_y);

   info->tile_size_x = PVR_GET_FEATURE_VALUE(dev_info, tile_size_x, 1);
   info->tile_size_y = PVR_GET_FEATURE_VALUE(dev_info, tile_size_y, 1);

   info->num_tiles_x = DIV_ROUND_UP(width, info->tile_size_x);
   info->num_tiles_y = DIV_ROUND_UP(height, info->tile_size_y);

   rogue_get_num_macrotiles_xy(dev_info, &info->mtiles_x, &info->mtiles_y);

   if (PVR_HAS_FEATURE(dev_info, simple_internal_parameter_format) &&
       PVR_GET_FEATURE_VALUE(dev_info,
                             simple_parameter_format_version,
                             0) == 2) {
      /* Set up 16 macrotiles with a multiple of 2x2 tiles per macrotile,
       * which is aligned to a tile group.
       */
      info->mtile_x1 = DIV_ROUND_UP(info->num_tiles_x, 8) * 2;
      info->mtile_y1 = DIV_ROUND_UP(info->num_tiles_y, 8) * 2;
      info->mtile_x2 = 0;
      info->mtile_y2 = 0;
      info->mtile_x3 = 0;
      info->mtile_y3 = 0;
      info->x_tile_max = ALIGN_POT(info->num_tiles_x, 2) - 1;
      info->y_tile_max = ALIGN_POT(info->num_tiles_y, 2) - 1;
   } else if (PVR_HAS_FEATURE(dev_info, simple_internal_parameter_format)) {
      /* Version 1 of the simple parameter format uses a single macrotile
       * spanning the whole render target.
       */
      info->mtile_x1 = info->num_tiles_x;
      info->mtile_y1 = info->num_tiles_y;
      info->mtile_x2 = 0;
      info->mtile_y2 = 0;
      info->mtile_x3 = 0;
      info->mtile_y3 = 0;
      info->x_tile_max = info->num_tiles_x - 1;
      info->y_tile_max = info->num_tiles_y - 1;
   } else {
      /* Set up 16 macrotiles with a multiple of 4x4 tiles per macrotile. */
      info->mtile_x1 = ALIGN_POT(DIV_ROUND_UP(info->num_tiles_x, 4), 4);
      info->mtile_y1 = ALIGN_POT(DIV_ROUND_UP(info->num_tiles_y, 4), 4);
      info->mtile_x2 = info->mtile_x1 * 2;
      info->mtile_y2 = info->mtile_y1 * 2;
      info->mtile_x3 = info->mtile_x1 * 3;
      info->mtile_y3 = info->mtile_y1 * 3;
      info->x_tile_max = info->num_tiles_x - 1;
      info->y_tile_max = info->num_tiles_y - 1;
   }

   info->tiles_per_mtile_x = info->mtile_x1 * samples_in_x;
   info->tiles_per_mtile_y = info->mtile_y1 * samples_in_y;
}

void pvr_rogue_rt_vheap_rtc_info_init(const struct pvr_device_info *dev_info,
                                      uint32_t layers,
                                      struct pvr_rogue_rt_vheap_rtc_info *info)
{
   uint64_t vheap_size =
      ROGUE_CR_PM_VHEAP_TABLE_SIZE * ROGUE_PM_VHEAP_ENTRY_SIZE;
   uint64_t rtc_size;

   if (layers > 1) {
      uint64_t rtc_entries;

      vheap_size = ALIGN_POT(vheap_size, ROGUE_CR_TA_RTC_ADDR_BASE_ALIGNMENT);

      rtc_entries = ROGUE_NUM_TEAC + ROGUE_NUM_TE + ROGUE_NUM_VCE;
      if (PVR_HAS_QUIRK(dev_info, 48545))
         rtc_entries += ROGUE_NUM_TE;

      rtc_size = rtc_entries * ROGUE_RTC_SIZE_IN_BYTES;
   } else {
      rtc_size = 0;
   }

   info->vheap_size = vheap_size;
   info->rtc_size = rtc_size;
   info->alignment = MAX2(ROGUE_CR_PM_VHEAP_TABLE_BASE_ADDR_ALIGNMENT,
                          ROGUE_CR_TA_RTC_ADDR_BASE_ALIGNMENT);
}

/* Note that the unit of the return value depends on the GPU. For cores using
 * the version 2 simple parameter format the returned size is interpreted by
 * the firmware as the number of region headers. For every other format the
 * firmware expects the size of the region header array in dwords.
 */
uint64_t
pvr_rogue_rt_get_isp_region_size(const struct pvr_device_info *dev_info,
                                 const struct pvr_rt_mtile_info *mtile_info)
{
   uint64_t rgn_size =
      (uint64_t)mtile_info->tiles_per_mtile_x * mtile_info->tiles_per_mtile_y;

   if (PVR_HAS_FEATURE(dev_info, simple_internal_parameter_format)) {
      uint32_t version;

      rgn_size *= (uint64_t)mtile_info->mtiles_x * mtile_info->mtiles_y;

      if (PVR_FEATURE_VALUE(dev_info,
                            simple_parameter_format_version,
                            &version))
         version = 0;

      if (version == 2) {
         /* One region header per 2x2 tile group. */
         rgn_size /= (2U * 2U);
      } else {
         /* The firmware expects the size in dwords. */
         const uint64_t single_rgn_header_size =
            rogue_get_region_header_size(dev_info);

         rgn_size = DIV_ROUND_UP(rgn_size * single_rgn_header_size, 4);
      }
   } else {
      const uint64_t single_rgn_header_size =
         rogue_get_region_header_size(dev_info);

      /* Round up to next dword to prevent IPF overrun and convert to bytes. */
      rgn_size = DIV_ROUND_UP(rgn_size * single_rgn_header_size, 4);
   }

   return rgn_size;
}

void pvr_rogue_rt_get_tail_ptr_stride_size(
   const struct pvr_device_info *dev_info,
   const struct pvr_rt_mtile_info *mtile_info,
   uint32_t layers,
   uint64_t *const stride_out,
   uint64_t *const size_out)
{
   uint32_t max_num_mtiles;
   uint32_t num_mtiles_x;
   uint32_t num_mtiles_y;
   uint32_t version;
   uint64_t size;

   num_mtiles_x = mtile_info->mtiles_x * mtile_info->tiles_per_mtile_x;
   num_mtiles_y = mtile_info->mtiles_y * mtile_info->tiles_per_mtile_y;

   max_num_mtiles = MAX2(util_next_power_of_two64(num_mtiles_x),
                         util_next_power_of_two64(num_mtiles_y));

   size = (uint64_t)max_num_mtiles * max_num_mtiles;

   if (PVR_FEATURE_VALUE(dev_info, simple_parameter_format_version, &version))
      version = 0;

   if (version == 2) {
      /* One tail pointer cache entry per 2x2 tile group. */
      size /= (2U * 2U);
   }

   size *= ROGUE_TAIL_POINTER_SIZE;

   if (layers > 1) {
      size = ALIGN_POT(size, ROGUE_BIF_PM_PHYSICAL_PAGE_SIZE);

      *stride_out = size / ROGUE_BIF_PM_PHYSICAL_PAGE_SIZE;
      *size_out = size * layers;
   } else {
      *stride_out = 0;
      *size_out = size;
   }
}

/* FIXME: These come from rgxmmudefs_km.h (the auto-generated hwdefs). Should
 * they be defined in rogue_mmu.xml? Only these three values are needed.
 */
#define ROGUE_NUM_PC_ENTRIES_PER_PAGE 0x400U
#define ROGUE_NUM_PD_ENTRIES_PER_PAGE 0x200U
#define ROGUE_NUM_PT_ENTRIES_PER_PAGE 0x200U

uint32_t pvr_rogue_rt_get_mlist_size(uint64_t global_free_list_size,
                                     uint64_t local_free_list_size)
{
   uint32_t num_pte_pages;
   uint32_t num_pde_pages;
   uint32_t num_pce_pages;
   uint64_t total_pages;
   uint32_t mlist_size;

   assert(global_free_list_size + local_free_list_size <=
          ROGUE_PM_MAX_PB_VIRT_ADDR_SPACE);

   total_pages = (global_free_list_size + local_free_list_size) >>
                 ROGUE_BIF_PM_PHYSICAL_PAGE_SHIFT;

   /* Calculate the total number of physical pages required to hold the page
    * table, directory and catalog entries for the freelist pages.
    */
   num_pte_pages = DIV_ROUND_UP(total_pages, ROGUE_NUM_PT_ENTRIES_PER_PAGE);
   num_pde_pages = DIV_ROUND_UP(num_pte_pages, ROGUE_NUM_PD_ENTRIES_PER_PAGE);
   num_pce_pages = DIV_ROUND_UP(num_pde_pages, ROGUE_NUM_PC_ENTRIES_PER_PAGE);

   /* Calculate the MList size considering the total number of pages in the PB
    * are shared among all the PM address spaces.
    */
   mlist_size = (num_pce_pages + num_pde_pages + num_pte_pages) *
                ROGUE_NUM_PM_ADDRESS_SPACES * ROGUE_MLIST_ENTRY_STRIDE;

   return ALIGN_POT(mlist_size, ROGUE_BIF_PM_PHYSICAL_PAGE_SIZE);
}

void pvr_rogue_rt_get_region_headers_stride_size(
   const struct pvr_device_info *dev_info,
   const struct pvr_rt_mtile_info *mtile_info,
   uint32_t layers,
   uint64_t *const stride_out,
   uint64_t *const size_out)
{
   const uint32_t single_rgn_header_size =
      rogue_get_region_header_size(dev_info);
   uint64_t rgn_headers_size;
   uint32_t num_tiles_x;
   uint32_t num_tiles_y;
   uint32_t group_size;
   uint32_t version;

   if (PVR_FEATURE_VALUE(dev_info, simple_parameter_format_version, &version))
      version = 0;

   group_size = version == 2 ? 2 : 1;

   num_tiles_x = mtile_info->mtiles_x * mtile_info->tiles_per_mtile_x;
   num_tiles_y = mtile_info->mtiles_y * mtile_info->tiles_per_mtile_y;

   rgn_headers_size = (uint64_t)num_tiles_x / group_size;
   /* Careful here. We want the division to happen first. */
   rgn_headers_size *= num_tiles_y / group_size;
   rgn_headers_size *= single_rgn_header_size;

   if (PVR_HAS_FEATURE(dev_info, simple_internal_parameter_format)) {
      rgn_headers_size =
         ALIGN_POT(rgn_headers_size, ROGUE_CR_TE_PSGREGION_ADDR_BASE_ALIGNMENT);
   }

   if (layers > 1) {
      rgn_headers_size =
         ALIGN_POT(rgn_headers_size, ROGUE_CR_TE_PSG_REGION_STRIDE_UNIT_SIZE);
   }

   *stride_out = rgn_headers_size;
   *size_out = rgn_headers_size * layers;
}

void pvr_rogue_geom_state_stream_init(
   const struct pvr_device_info *dev_info,
   const struct pvr_rogue_geom_state_params *params,
   uint8_t *fw_stream,
   uint32_t fw_stream_capacity,
   uint32_t *const fw_stream_len_out)
{
   uint32_t *stream_ptr = (uint32_t *)fw_stream;
   uint32_t *stream_len_ptr = stream_ptr;
   uint32_t fw_stream_len;

   /* Leave space for stream header. */
   stream_ptr += pvr_rogue_cmd_length(KMD_STREAM_HDR);

   pvr_rogue_csb_pack ((uint64_t *)stream_ptr,
                       CR_VDM_CTRL_STREAM_BASE,
                       value) {
      value.addr = params->ctrl_stream_addr;
   }
   stream_ptr += pvr_rogue_cmd_length(CR_VDM_CTRL_STREAM_BASE);

   pvr_rogue_csb_pack ((uint64_t *)stream_ptr,
                       CR_TPU_BORDER_COLOUR_TABLE_VDM,
                       value) {
      value.border_colour_table_address = params->border_colour_table_addr;
   }
   stream_ptr += pvr_rogue_cmd_length(CR_TPU_BORDER_COLOUR_TABLE_VDM);

   pvr_rogue_csb_pack (stream_ptr, CR_PPP_CTRL, value) {
      value.wclampen = true;
      value.fixed_point_format = 1;
   }
   stream_ptr += pvr_rogue_cmd_length(CR_PPP_CTRL);

   pvr_rogue_csb_pack (stream_ptr, CR_TE_PSG, value) {
      value.completeonterminate = params->geometry_terminate;

      value.region_stride =
         params->rgn_headers_stride / ROGUE_CR_TE_PSG_REGION_STRIDE_UNIT_SIZE;

      value.forcenewstate = params->force_new_state;
   }
   stream_ptr += pvr_rogue_cmd_length(CR_TE_PSG);

   /* Set up the USC common size for the context switch resume/load program,
    * which was created as part of the render context.
    */
   pvr_rogue_csb_pack (stream_ptr, VDMCTRL_PDS_STATE0, value) {
      /* Calculate the size in bytes. */
      const uint16_t shared_registers_size = params->max_shared_registers * 4;

      value.usc_common_size =
         DIV_ROUND_UP(shared_registers_size,
                      ROGUE_VDMCTRL_PDS_STATE0_USC_COMMON_SIZE_UNIT_SIZE);
   }
   stream_ptr += pvr_rogue_cmd_length(VDMCTRL_PDS_STATE0);

   pvr_rogue_csb_pack (stream_ptr, KMD_STREAM_VIEW_IDX, value) {
      value.idx = params->view_index;
   }
   stream_ptr += pvr_rogue_cmd_length(KMD_STREAM_VIEW_IDX);

   fw_stream_len = (uint8_t *)stream_ptr - fw_stream;
   assert(fw_stream_len <= fw_stream_capacity);
   *fw_stream_len_out = fw_stream_len;

   pvr_rogue_csb_pack ((uint64_t *)stream_len_ptr, KMD_STREAM_HDR, value) {
      value.length = fw_stream_len;
   }
}

uint32_t pvr_rogue_frag_km_stream_pbe_reg_words_offset(
   const struct pvr_device_info *dev_info)
{
   uint32_t offset = 0;

   offset += pvr_rogue_cmd_length(KMD_STREAM_HDR);
   offset += pvr_rogue_cmd_length(CR_ISP_SCISSOR_BASE);
   offset += pvr_rogue_cmd_length(CR_ISP_DBIAS_BASE);
   offset += pvr_rogue_cmd_length(CR_ISP_OCLQRY_BASE);
   offset += pvr_rogue_cmd_length(CR_ISP_ZLSCTL);
   offset += pvr_rogue_cmd_length(CR_ISP_ZLOAD_BASE);
   offset += pvr_rogue_cmd_length(CR_ISP_STENCIL_LOAD_BASE);

   if (PVR_HAS_FEATURE(dev_info, requires_fb_cdc_zls_setup))
      offset += pvr_rogue_cmd_length(CR_FB_CDC_ZLS);

   return PVR_DW_TO_BYTES(offset);
}

#define DWORDS_PER_U64 2

uint32_t pvr_rogue_frag_km_stream_pds_eot_data_addr_offset(
   const struct pvr_device_info *dev_info)
{
   uint32_t offset = 0;

   offset += pvr_rogue_frag_km_stream_pbe_reg_words_offset(dev_info) / 4U;
   offset +=
      PVR_MAX_COLOR_ATTACHMENTS * ROGUE_NUM_PBESTATE_REG_WORDS * DWORDS_PER_U64;
   offset += pvr_rogue_cmd_length(CR_TPU_BORDER_COLOUR_TABLE_PDM);
   offset += ROGUE_NUM_CR_PDS_BGRND_WORDS * DWORDS_PER_U64;
   offset += ROGUE_NUM_CR_PDS_BGRND_WORDS * DWORDS_PER_U64;
   offset += ROGUE_KMD_STREAM_USC_CLEAR_REGISTER_COUNT *
             pvr_rogue_cmd_length(CR_USC_CLEAR_REGISTER);
   offset += pvr_rogue_cmd_length(CR_USC_PIXEL_OUTPUT_CTRL);
   offset += pvr_rogue_cmd_length(CR_ISP_BGOBJDEPTH);
   offset += pvr_rogue_cmd_length(CR_ISP_BGOBJVALS);
   offset += pvr_rogue_cmd_length(CR_ISP_AA);
   offset += pvr_rogue_cmd_length(CR_ISP_CTL);
   offset += pvr_rogue_cmd_length(CR_EVENT_PIXEL_PDS_INFO);

   if (PVR_HAS_FEATURE(dev_info, cluster_grouping))
      offset += pvr_rogue_cmd_length(KMD_STREAM_PIXEL_PHANTOM);

   offset += pvr_rogue_cmd_length(KMD_STREAM_VIEW_IDX);

   return PVR_DW_TO_BYTES(offset);
}

void pvr_rogue_pbe_pack_view_regs(const uint64_t *pbe_reg_words,
                                  unsigned pbe_reg_words_size,
                                  uint32_t view_index,
                                  uint32_t mrt_mask,
                                  uint32_t *stream)
{
   memcpy(stream, pbe_reg_words, pbe_reg_words_size);

   if (!view_index)
      return;

   u_foreach_bit (mrt, mrt_mask) {
      uint64_t word = pbe_reg_words[mrt * ROGUE_NUM_PBESTATE_REG_WORDS + 1];
      struct ROGUE_PBESTATE_REG_WORD1 reg =
         pvr_rogue_csb_unpack (&word, PBESTATE_REG_WORD1);
      const uint32_t word_offset =
         (mrt * ROGUE_NUM_PBESTATE_REG_WORDS + 1) * DWORDS_PER_U64;

      reg.zslice += view_index;
      pvr_rogue_cmd_pack(PBESTATE_REG_WORD1)(&word, &reg);
      memcpy(&stream[word_offset], &word, sizeof(word));
   }
}

void pvr_rogue_fragment_pr_stream_update(
   const struct pvr_device_info *dev_info,
   const struct pvr_rogue_fragment_pr_params *params,
   uint8_t *fw_stream,
   uint32_t fw_stream_len)
{
   const uint32_t pbe_reg_byte_offset =
      pvr_rogue_frag_km_stream_pbe_reg_words_offset(dev_info);
   const uint32_t eot_data_addr_byte_offset =
      pvr_rogue_frag_km_stream_pds_eot_data_addr_offset(dev_info);

   /* For a PR targeting the same surfaces, keep the already packed
    * view-specific registers that came from the fragment state.
    */
   if (params->update_pbe_words) {
      assert(fw_stream_len >=
             pbe_reg_byte_offset + params->pr_pbe_reg_words_size);
      memcpy(&fw_stream[pbe_reg_byte_offset],
             params->pr_pbe_reg_words,
             params->pr_pbe_reg_words_size);
   }

   /* TODO: Update this when csbgen is byte instead of dword granular. */
   assert(fw_stream_len >=
          eot_data_addr_byte_offset +
             PVR_DW_TO_BYTES(pvr_rogue_cmd_length(CR_EVENT_PIXEL_PDS_DATA)));

   pvr_rogue_csb_pack ((uint32_t *)&fw_stream[eot_data_addr_byte_offset],
                       CR_EVENT_PIXEL_PDS_DATA,
                       eot_pds_data) {
      eot_pds_data.addr = PVR_DEV_ADDR(params->pr_pds_pixel_event_data_offset);
   }
}

#undef DWORDS_PER_U64
