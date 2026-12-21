/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PVR_ROGUE_RENDER_H
#define PVR_ROGUE_RENDER_H

#include <stdbool.h>
#include <stdint.h>

#include "pvr_device_info.h"
#include "pvr_types.h"

/* Macrotile information. */
struct pvr_rt_mtile_info {
   uint32_t tile_size_x;
   uint32_t tile_size_y;

   uint32_t num_tiles_x;
   uint32_t num_tiles_y;

   uint32_t tiles_per_mtile_x;
   uint32_t tiles_per_mtile_y;

   uint32_t x_tile_max;
   uint32_t y_tile_max;

   uint32_t mtiles_x;
   uint32_t mtiles_y;

   uint32_t mtile_x1;
   uint32_t mtile_y1;
   uint32_t mtile_x2;
   uint32_t mtile_y2;
   uint32_t mtile_x3;
   uint32_t mtile_y3;
};

struct pvr_rogue_rt_vheap_rtc_info {
   uint64_t vheap_size;
   uint64_t rtc_size;
   uint32_t alignment;
};

void pvr_rogue_rt_mtile_info_setup(const struct pvr_device_info *dev_info,
                                   struct pvr_rt_mtile_info *info,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t samples);

void pvr_rogue_rt_vheap_rtc_info_init(const struct pvr_device_info *dev_info,
                                      uint32_t layers,
                                      struct pvr_rogue_rt_vheap_rtc_info *info);

uint64_t
pvr_rogue_rt_get_isp_region_size(const struct pvr_device_info *dev_info,
                                 const struct pvr_rt_mtile_info *mtile_info);

void pvr_rogue_rt_get_tail_ptr_stride_size(
   const struct pvr_device_info *dev_info,
   const struct pvr_rt_mtile_info *mtile_info,
   uint32_t layers,
   uint64_t *const stride_out,
   uint64_t *const size_out);

uint32_t pvr_rogue_rt_get_mlist_size(uint64_t global_free_list_size,
                                     uint64_t local_free_list_size);

void pvr_rogue_rt_get_region_headers_stride_size(
   const struct pvr_device_info *dev_info,
   const struct pvr_rt_mtile_info *mtile_info,
   uint32_t layers,
   uint64_t *const stride_out,
   uint64_t *const size_out);

struct pvr_rogue_geom_state_params {
   pvr_dev_addr_t ctrl_stream_addr;
   pvr_dev_addr_t border_colour_table_addr;
   /* Region header stride in bytes. */
   uint64_t rgn_headers_stride;
   bool geometry_terminate;
   bool force_new_state;
   uint16_t max_shared_registers;
   uint32_t view_index;
};

void pvr_rogue_geom_state_stream_init(
   const struct pvr_device_info *dev_info,
   const struct pvr_rogue_geom_state_params *params,
   uint8_t *fw_stream,
   uint32_t fw_stream_capacity,
   uint32_t *const fw_stream_len_out);

uint32_t pvr_rogue_frag_km_stream_pbe_reg_words_offset(
   const struct pvr_device_info *dev_info);

uint32_t pvr_rogue_frag_km_stream_pds_eot_data_addr_offset(
   const struct pvr_device_info *dev_info);

/* pbe_reg_words is laid out as
 * [PVR_MAX_COLOR_ATTACHMENTS][ROGUE_NUM_PBESTATE_REG_WORDS]. */
void pvr_rogue_pbe_pack_view_regs(const uint64_t *pbe_reg_words,
                                  unsigned pbe_reg_words_size,
                                  uint32_t view_index,
                                  uint32_t mrt_mask,
                                  uint32_t *stream);

struct pvr_rogue_fragment_pr_params {
   const uint64_t *pr_pbe_reg_words;
   unsigned pr_pbe_reg_words_size;
   uint32_t pr_pds_pixel_event_data_offset;
   bool update_pbe_words;
};

void pvr_rogue_fragment_pr_stream_update(
   const struct pvr_device_info *dev_info,
   const struct pvr_rogue_fragment_pr_params *params,
   uint8_t *fw_stream,
   uint32_t fw_stream_len);

#endif /* PVR_ROGUE_RENDER_H */
