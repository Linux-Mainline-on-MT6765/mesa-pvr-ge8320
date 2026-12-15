/*
 * Copyright © 2026 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef GE8320_H
#define GE8320_H

#include <stdbool.h>

#include "pvr_device_info.h"

/*
 * PowerVR GE8320 (Series8XE, BVNC 22.87.104.18), as found in the MediaTek
 * Helio P22/P35 (MT6762/MT6765).
 *
 * Feature flags and values below were derived from:
 *  - the mainline-format firmware blob shipped for this GPU
 *    (rogue_22.87.104.18_v1.fw, FW v1.1 build 6976702), by parsing the
 *    device-info section that the powervr KMD consumes; that section is
 *    authoritative for every feature the KMD models:
 *      AXI_ACELITE, CDM_CONTROL_STREAM_FORMAT=1, COMPUTE, COMPUTE_OVERLAP,
 *      GPU_VIRTUALISATION, GS_RTA_SUPPORT, COMMON_STORE_SIZE_IN_DWORDS=19456,
 *      ISP_MAX_TILES_IN_FLIGHT=7, ISP_SAMPLES_PER_PIXEL=1, LAYOUT_MARS,
 *      MAX_PARTITIONS=10, MIPS, NUM_CLUSTERS=1, NUM_ISP_IPP_PIPES=7,
 *      NUM_OSIDS=8, NUM_RASTER_PIPES=1, PBE2_IN_XE, PBVNC_COREID_REG, PERFBUS,
 *      PHYS_BUS_WIDTH=36, ROGUEXE, SIMPLE_INTERNAL_PARAMETER_FORMAT,
 *      SIMPLE_PARAMETER_FORMAT_VERSION=1, SLC_BANKS=1,
 *      SLC_CACHE_LINE_SIZE_BITS=512, SLC_SIZE_IN_KILOBYTES=64, SOC_TIMER,
 *      SYS_BUS_SECURE_RESET, TILE_SIZE_X/Y=16, USC_MIN_OUTPUT_REGISTERS_PER_PIX=2,
 *      VIRTUAL_ADDRESS_SPACE_BITS=40, XE_ARCHITECTURE=1,
 *      XPU_MAX_REGBANKS_ADDR_WIDTH=19
 *    and quirks/errata 49927, 63553, 66011 / 35421, 38748, 42606, 57596.
 *  - the vendor DDK KM hardware definition for this BVNC
 *    (hwdefs/km/configs/rgxconfig_km_22.V.104.18.h), which confirms
 *    SIMPLE_INTERNAL_PARAMETER_FORMAT_V1.
 *  - the upstream GE8300 (22.67.54.30) entry for the UM-only properties that
 *    the firmware does not report (USC/UVS/VDM dimensions). The GE8320 is the
 *    same one-cluster Series8XE generation; only the common store size and the
 *    ISP pipe count differ.
 */
#define PVR_DEVICE_IDENT_22_V_104_18 \
   .device_id = 0x22104018, .series_name = "Rogue", \
   .public_name = "GE8320", .arch = PVR_DEVICE_ARCH_ROGUE

static const struct pvr_device_features pvr_device_features_22_V_104_18 = {
   .has_astc = true,
   .has_common_store_size_in_dwords = true,
   .has_compute = true,
   .has_compute_overlap = true,
   .has_gs_rta_support = true,
   .has_ipf_creq_pf = true,
   .has_isp_max_tiles_in_flight = true,
   .has_isp_samples_per_pixel = true,
   .has_max_instances_per_pds_task = true,
   .has_max_multisample = true,
   .has_max_partitions = true,
   .has_max_usc_tasks = true,
   .has_num_clusters = true,
   .has_num_raster_pipes = true,
   .has_pbe2_in_xe = true,
   .has_pbe_filterable_f16 = true,
   .has_pbe_yuv = true,
   .has_roguexe = true,
   .has_simple_internal_parameter_format = true,
   .has_simple_internal_parameter_format_v1 = true,
   .has_simple_parameter_format_version = true,
   .has_slc_cache_line_size_bits = true,
   .has_tile_size_16x16 = true,
   .has_tile_size_x = true,
   .has_tile_size_y = true,
   .has_tpu_parallel_instances = true,
   /* GE8320 interprets the static YUV CSC entries as signed 13-bit values. */
   .has_tpu_yuv_csc_13bit = true,
   /* The firmware does not report XE_TPU2, but IMAGE_WORD1 still carries the
    * TPU compression mode. Without it block-compressed formats (ETC2/EAC) are
    * sampled as raw data instead of being decompressed. */
   .has_tpu_compression_mode = true,
   .has_transform_feedback_query_bits = true,
   .has_unified_store_depth = true,
   .has_usc_f16sop_u8 = true,
   .has_usc_itrsmp = true,
   .has_usc_itrsmp_enhanced = true,
   .has_usc_itr_parallel_instances = true,
   .has_usc_min_output_registers_per_pix = true,
   .has_usc_slots = true,
   .has_uvs_banks = true,
   .has_uvs_pba_entries = true,
   .has_uvs_vtx_entries = true,
   .has_vdm_cam_size = true,

   .common_store_size_in_dwords = 1216U * 4U * 4U,
   .isp_max_tiles_in_flight = 7U,
   .isp_samples_per_pixel = 1U,
   .max_instances_per_pds_task = 32U,
   .max_multisample = 4U,
   .max_partitions = 10U,
   .max_usc_tasks = 104U,
   .num_clusters = 1U,
   .num_raster_pipes = 1U,
   .simple_parameter_format_version = 1U,
   .slc_cache_line_size_bits = 512U,
   .tile_size_x = 16U,
   .tile_size_y = 16U,
   .tpu_parallel_instances = 4U,
   .transform_feedback_query_bits = 32U,
   .unified_store_depth = 208U,
   .usc_itr_parallel_instances = 16U,
   .usc_min_output_registers_per_pix = 2U,
   .usc_slots = 64U,
   .uvs_banks = 4U,
   .uvs_pba_entries = 320U,
   .uvs_vtx_entries = 288U,
   .vdm_cam_size = 64U,

   .has_s8xe = true,
   /* The ISP's integer depth-bias mode works on this core even though the
    * firmware and the stock DDK core header do not report ERN42307. The
    * register bit is the only part of that enhancement this core needs, so
    * keep it separate from has_ern42307 (which also selects the ISP merge
    * limit registers and the PDS triangle-merge workaround). Measured with
    * the M19 probe: dbias_is_int produces a constant format-ULP offset for
    * D16_UNORM and D24_UNORM_S8_UINT at every depth exponent, while the
    * floating-point equation shortens the offset below 0.25. */
   .has_dbias_int = true,

   /* GE8320-specific workarounds validated by hardware probes and CTS:
    * dependent compute job split, 32x32 ZLS tile geometry, explicit
    * depth/stencil clear draws, extra region-header page, integer texel
    * buffer lookup, SNORM raw filtering, gather offset/reflection order,
    * non-seamless cube emulation, ETC2 border metadata, linear compressed
    * transfer-only sampling, row-pitch readback split, SIPF FAST_SCALE
    * background-only passes, and enhanced iterator schedwdf.
    */
   .has_compute_barrier_split = true,
   .has_zls_32x32_tiles = true,
   .has_explicit_ds_clear_draw = true,
   .has_isp_region_header_pad = true,
   .has_sampler_integer_texel_buffer = true,
   .has_sampler_snorm_raw_filter = true,
   .has_sampler_mirrored_gather_fix = true,
   .has_sampler_nonseamless_cube_emu = true,
   .has_sampler_etc2_border_meta = true,
   .has_tpu_linear_compressed_transfer_only = true,
   .has_pbe_row_pitch_readback_split = true,
   .has_sipf_fast_scale_background = true,
   .has_usc_iterator_sched_wdf = true,
};

static const struct pvr_device_enhancements
   pvr_device_enhancements_22_87_104_18 = {
      /* FW also reports 42606 and 57596; Mesa has no workaround for them. */
      .has_ern35421 = true,
      .has_ern38748 = true,
   };

static const struct pvr_device_quirks pvr_device_quirks_22_87_104_18 = {
   /* FW also reports 63553; the Mesa quirk table does not model it. */
   .has_brn49927 = true,
   .has_brn66011 = true,
   /* The firmware does not report 74056, but textureQueryLod on this core
    * returns the mip level in resource space (image view base level included)
    * instead of view space. Measured with the CTS
    * dEQP-VK.glsl.texture_functions.query.texturequerylod.* group: every
    * non-zero-base-level case reported level=base_level+l, while the
    * zero-base cases passed. The same cases fail on the M19 build. Enable the
    * existing usclib resource-to-view-space conversion, which subtracts the
    * texture state baselevel. */
   .has_brn74056 = true,
};

static const struct pvr_device_info pvr_device_info_22_87_104_18 = {
   .ident = {
      PVR_DEVICE_IDENT_22_V_104_18,
      .b = 22,
      .v = 87,
      .n = 104,
      .c = 18,
   },
   .features = pvr_device_features_22_V_104_18,
   .enhancements = pvr_device_enhancements_22_87_104_18,
   .quirks = pvr_device_quirks_22_87_104_18,
};

#endif /* GE8320_H */
