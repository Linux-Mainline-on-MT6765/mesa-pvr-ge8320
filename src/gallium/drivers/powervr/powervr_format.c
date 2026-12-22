/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_format.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/pvr_rogue_format.h"
#include "pvr_types.h"

#include "util/macros.h"

/* The generated CSB headers expect the address type hooks from pvr_csb.h. */
#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/texstate.h"

/* Native ASTC 2D LDR is exposed by the Gallium powervr driver only. Keeping
 * the entries here leaves the shared Rogue table (and with it the Vulkan pvr
 * driver's advertised format list) untouched. The TEXFORMAT codes are the
 * FORMAT_COMPRESSED values 0..13, one per 2D footprint.
 */
#define ASTC_FORMAT(tex_fmt)                                   \
   {                                                           \
      .tex_format = ROGUE_TEXSTATE_FORMAT_COMPRESSED_##tex_fmt, \
      .depth_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,        \
      .stencil_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,      \
      .bind = PVR_BIND_SAMPLER_VIEW,                            \
   }

static const struct pvr_format powervr_astc_ldr_formats[] = {
   [0] = ASTC_FORMAT(ASTC_4X4),
   [1] = ASTC_FORMAT(ASTC_5X4),
   [2] = ASTC_FORMAT(ASTC_5X5),
   [3] = ASTC_FORMAT(ASTC_6X5),
   [4] = ASTC_FORMAT(ASTC_6X6),
   [5] = ASTC_FORMAT(ASTC_8X5),
   [6] = ASTC_FORMAT(ASTC_8X6),
   [7] = ASTC_FORMAT(ASTC_8X8),
   [8] = ASTC_FORMAT(ASTC_10X5),
   [9] = ASTC_FORMAT(ASTC_10X6),
   [10] = ASTC_FORMAT(ASTC_10X8),
   [11] = ASTC_FORMAT(ASTC_10X10),
   [12] = ASTC_FORMAT(ASTC_12X10),
   [13] = ASTC_FORMAT(ASTC_12X12),
};

#undef ASTC_FORMAT

static const struct pvr_format *
powervr_astc_ldr_format(enum pipe_format format)
{
   unsigned footprint;

   switch (format) {
   case PIPE_FORMAT_ASTC_4x4:
   case PIPE_FORMAT_ASTC_4x4_SRGB:
      footprint = 0;
      break;
   case PIPE_FORMAT_ASTC_5x4:
   case PIPE_FORMAT_ASTC_5x4_SRGB:
      footprint = 1;
      break;
   case PIPE_FORMAT_ASTC_5x5:
   case PIPE_FORMAT_ASTC_5x5_SRGB:
      footprint = 2;
      break;
   case PIPE_FORMAT_ASTC_6x5:
   case PIPE_FORMAT_ASTC_6x5_SRGB:
      footprint = 3;
      break;
   case PIPE_FORMAT_ASTC_6x6:
   case PIPE_FORMAT_ASTC_6x6_SRGB:
      footprint = 4;
      break;
   case PIPE_FORMAT_ASTC_8x5:
   case PIPE_FORMAT_ASTC_8x5_SRGB:
      footprint = 5;
      break;
   case PIPE_FORMAT_ASTC_8x6:
   case PIPE_FORMAT_ASTC_8x6_SRGB:
      footprint = 6;
      break;
   case PIPE_FORMAT_ASTC_8x8:
   case PIPE_FORMAT_ASTC_8x8_SRGB:
      footprint = 7;
      break;
   case PIPE_FORMAT_ASTC_10x5:
   case PIPE_FORMAT_ASTC_10x5_SRGB:
      footprint = 8;
      break;
   case PIPE_FORMAT_ASTC_10x6:
   case PIPE_FORMAT_ASTC_10x6_SRGB:
      footprint = 9;
      break;
   case PIPE_FORMAT_ASTC_10x8:
   case PIPE_FORMAT_ASTC_10x8_SRGB:
      footprint = 10;
      break;
   case PIPE_FORMAT_ASTC_10x10:
   case PIPE_FORMAT_ASTC_10x10_SRGB:
      footprint = 11;
      break;
   case PIPE_FORMAT_ASTC_12x10:
   case PIPE_FORMAT_ASTC_12x10_SRGB:
      footprint = 12;
      break;
   case PIPE_FORMAT_ASTC_12x12:
   case PIPE_FORMAT_ASTC_12x12_SRGB:
      footprint = 13;
      break;
   default:
      return NULL;
   }

   return &powervr_astc_ldr_formats[footprint];
}

const struct pvr_format *
powervr_rogue_format(enum pipe_format format)
{
   const struct pvr_format *astc = powervr_astc_ldr_format(format);

   return astc ? astc : pvr_rogue_format(format);
}

uint32_t
powervr_rogue_format_tex_format(enum pipe_format format)
{
   const struct pvr_format *pvr_format = powervr_rogue_format(format);

   return pvr_format ? pvr_format->tex_format : ROGUE_TEXSTATE_FORMAT_INVALID;
}
