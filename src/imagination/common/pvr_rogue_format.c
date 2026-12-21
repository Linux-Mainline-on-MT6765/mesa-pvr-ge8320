/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_rogue_format.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pvr_device_info.h"
#include "pvr_types.h"

#include "util/format/format_utils.h"
#include "util/format/u_format.h"
#include "util/format/u_formats.h"
#include "util/macros.h"

/* The generated CSB headers expect the address type hooks from pvr_csb.h. */
#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/pbestate.h"
#include "csbgen/rogue/texstate.h"

/* Convenience */

#define _V PVR_BIND_VERTEX_BUFFER
#define _T PVR_BIND_SAMPLER_VIEW
#define _R PVR_BIND_RENDER_TARGET
#define _Z PVR_BIND_DEPTH_STENCIL
#define _I PVR_BIND_STORAGE_IMAGE

#define FLAGS_V___ (_V)
#define FLAGS__T__ (_T)
#define FLAGS__TR_ (_T | _R)
#define FLAGS__TRI (_T | _R | _I)
#define FLAGS_VT__ (_V | _T)
#define FLAGS_VTR_ (_V | _T | _R)
#define FLAGS_VTRI (_V | _T | _R | _I)
#define FLAGS__T_Z (_T | _Z)

#define FORMAT_TEX(pf, tex_fmt, bind_)                     \
   [PIPE_FORMAT_##pf] = {                                  \
      .tex_format = ROGUE_TEXSTATE_FORMAT_##tex_fmt,       \
      .depth_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,   \
      .stencil_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID, \
      .bind = FLAGS_##bind_,                               \
   }

#define FORMAT_YCBCR(pf, tex_fmt)                          \
   [PIPE_FORMAT_##pf] = {                                  \
      .tex_format = ROGUE_TEXSTATE_FORMAT_##tex_fmt,       \
      .depth_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,   \
      .stencil_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID, \
      .bind = FLAGS__T__,                                  \
   }

#define FORMAT_COMPRESSED(pf, tex_fmt)                          \
   [PIPE_FORMAT_##pf] = {                                       \
      .tex_format = ROGUE_TEXSTATE_FORMAT_COMPRESSED_##tex_fmt, \
      .depth_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,        \
      .stencil_tex_format = ROGUE_TEXSTATE_FORMAT_INVALID,      \
      .bind = FLAGS__T__,                                       \
   }

#define FORMAT_DEPTH_STENCIL(pf, combined_fmt, d_fmt, s_fmt) \
   [PIPE_FORMAT_##pf] = {                                    \
      .tex_format = ROGUE_TEXSTATE_FORMAT_##combined_fmt,    \
      .depth_tex_format = ROGUE_TEXSTATE_FORMAT_##d_fmt,     \
      .stencil_tex_format = ROGUE_TEXSTATE_FORMAT_##s_fmt,   \
      .bind = FLAGS__T_Z,                                    \
   }

/* clang-format off */
static const struct pvr_format rogue_format_table[] = {
   FORMAT_TEX(A4R4G4B4_UNORM,      A4R4G4B4,     VTR_),
   FORMAT_TEX(B5G6R5_UNORM,        R5G6B5,       VTR_),
   FORMAT_TEX(B5G5R5A1_UNORM,      A1R5G5B5,     VTR_),
   FORMAT_TEX(R8_UNORM,            U8,           VTRI),
   FORMAT_TEX(R8_SNORM,            S8,           VTRI),
   FORMAT_TEX(R8_UINT,             U8,           VTRI),
   FORMAT_TEX(R8_SINT,             S8,           VTRI),
   FORMAT_TEX(R8G8_UNORM,          U8U8,         VTRI),
   FORMAT_TEX(R8G8_SNORM,          S8S8,         VTRI),
   FORMAT_TEX(R8G8_SSCALED,        S8S8,         V___),
   FORMAT_TEX(R8G8_UINT,           U8U8,         VTRI),
   FORMAT_TEX(R8G8_SINT,           S8S8,         VTRI),
   FORMAT_TEX(R8G8B8_UINT,         U8U8U8,       VTR_),
   FORMAT_TEX(R8G8B8A8_UNORM,      U8U8U8U8,     VTRI),
   FORMAT_TEX(R8G8B8A8_SNORM,      S8S8S8S8,     VTRI),
   FORMAT_TEX(R8G8B8A8_UINT,       U8U8U8U8,     VTRI),
   FORMAT_TEX(R8G8B8A8_SINT,       S8S8S8S8,     VTRI),
   FORMAT_TEX(R8G8B8A8_SRGB,       U8U8U8U8,     _TR_),
   FORMAT_TEX(B8G8R8A8_UNORM,      U8U8U8U8,     VTR_),
   FORMAT_TEX(B8G8R8A8_SRGB,       U8U8U8U8,     _TR_),
   FORMAT_TEX(A8B8G8R8_UNORM,      U8U8U8U8,     VTR_),
   FORMAT_TEX(A8B8G8R8_SNORM,      S8S8S8S8,     VTR_),
   FORMAT_TEX(A8B8G8R8_UINT,       U8U8U8U8,     VTR_),
   FORMAT_TEX(A8B8G8R8_SINT,       S8S8S8S8,     VTR_),
   FORMAT_TEX(A8B8G8R8_SRGB,       U8U8U8U8,     _TR_),
   FORMAT_TEX(B10G10R10A2_UNORM,   A2R10B10G10,  VTR_),
   FORMAT_TEX(B10G10R10A2_SNORM,   INVALID,      V___),
   FORMAT_TEX(B10G10R10A2_USCALED, INVALID,      V___),
   FORMAT_TEX(B10G10R10A2_SSCALED, INVALID,      V___),
   FORMAT_TEX(R10G10B10A2_UNORM,   A2R10B10G10,  VTRI),
   FORMAT_TEX(R10G10B10A2_SNORM,   A2R10B10G10,  V___),
   FORMAT_TEX(R10G10B10A2_USCALED, INVALID,      V___),
   FORMAT_TEX(R10G10B10A2_SSCALED, INVALID,      V___),
   FORMAT_TEX(R10G10B10A2_UINT,    A2R10B10G10,  VTRI),
   FORMAT_TEX(R16_UNORM,           U16,          VTRI),
   FORMAT_TEX(R16_SNORM,           S16,          VTRI),
   FORMAT_TEX(R16_UINT,            U16,          VTRI),
   FORMAT_TEX(R16_SINT,            S16,          VTRI),
   FORMAT_TEX(R16_FLOAT,           F16,          VTRI),
   FORMAT_TEX(R16G16_UNORM,        U16U16,       VTRI),
   FORMAT_TEX(R16G16_SNORM,        S16S16,       VTRI),
   FORMAT_TEX(R16G16_UINT,         U16U16,       VTRI),
   FORMAT_TEX(R16G16_SINT,         S16S16,       VTRI),
   FORMAT_TEX(R16G16_FLOAT,        F16F16,       VTRI),
   FORMAT_TEX(R16G16B16_SNORM,     S16S16S16,    VTR_),
   FORMAT_TEX(R16G16B16_UINT,      U16U16U16,    VTR_),
   FORMAT_TEX(R16G16B16_SINT,      S16S16S16,    VTR_),
   FORMAT_TEX(R16G16B16A16_UNORM,  U16U16U16U16, VTRI),
   FORMAT_TEX(R16G16B16A16_SNORM,  S16S16S16S16, VTRI),
   FORMAT_TEX(R16G16B16A16_UINT,   U16U16U16U16, VTRI),
   FORMAT_TEX(R16G16B16A16_SINT,   S16S16S16S16, VTRI),
   FORMAT_TEX(R16G16B16A16_FLOAT,  F16F16F16F16, VTRI),
   FORMAT_TEX(R32_UINT,            U32,          VTRI),
   FORMAT_TEX(R32_SINT,            S32,          VTRI),
   FORMAT_TEX(R32_FLOAT,           F32,          VTRI),
   FORMAT_TEX(R32G32_UINT,         U32U32,       VTRI),
   FORMAT_TEX(R32G32_SINT,         S32S32,       VTRI),
   FORMAT_TEX(R32G32_FLOAT,        F32F32,       VTRI),
   FORMAT_TEX(R32G32B32_UINT,      U32U32U32,    VTR_),
   FORMAT_TEX(R32G32B32_SINT,      S32S32S32,    VTR_),
   FORMAT_TEX(R32G32B32_FLOAT,     F32F32F32,    VTR_),
   FORMAT_TEX(R32G32B32A32_UINT,   U32U32U32U32, VTRI),
   FORMAT_TEX(R32G32B32A32_SINT,   S32S32S32S32, VTRI),
   FORMAT_TEX(R32G32B32A32_FLOAT,  F32F32F32F32, VTRI),
   FORMAT_TEX(R11G11B10_FLOAT,     F10F11F11,    _TRI),
   FORMAT_TEX(R9G9B9E5_FLOAT,      SE9995,       VT__),
   FORMAT_DEPTH_STENCIL(Z16_UNORM, U16, U16, INVALID),
   FORMAT_DEPTH_STENCIL(Z24X8_UNORM, X8U24, X8U24, INVALID),
   FORMAT_DEPTH_STENCIL(Z32_FLOAT, F32, F32, INVALID),
   FORMAT_DEPTH_STENCIL(S8_UINT, U8, INVALID, U8),
   FORMAT_DEPTH_STENCIL(Z24_UNORM_S8_UINT, ST8U24, X8U24, U8X24),
   FORMAT_DEPTH_STENCIL(Z32_FLOAT_S8X24_UINT, X24U8F32, X24X8F32, X24G8X32),
   FORMAT_COMPRESSED(ETC2_RGB8, ETC2_RGB),
   FORMAT_COMPRESSED(ETC2_SRGB8, ETC2_RGB),
   FORMAT_COMPRESSED(ETC2_RGB8A1, ETC2_PUNCHTHROUGHA),
   FORMAT_COMPRESSED(ETC2_SRGB8A1, ETC2_PUNCHTHROUGHA),
   FORMAT_COMPRESSED(ETC2_RGBA8, ETC2A_RGBA),
   FORMAT_COMPRESSED(ETC2_SRGBA8, ETC2A_RGBA),
   FORMAT_COMPRESSED(ETC2_R11_UNORM, EAC_R11_UNSIGNED),
   FORMAT_COMPRESSED(ETC2_R11_SNORM, EAC_R11_SIGNED),
   FORMAT_COMPRESSED(ETC2_RG11_UNORM, EAC_RG11_UNSIGNED),
   FORMAT_COMPRESSED(ETC2_RG11_SNORM, EAC_RG11_SIGNED),
   FORMAT_YCBCR(G8_B8R8_420_UNORM, YVU420_2PLANE),
   FORMAT_YCBCR(G8_B8_R8_420_UNORM, YUV420_3PLANE),
};
/* clang-format on */

#undef FORMAT_TEX
#undef FORMAT_YCBCR
#undef FORMAT_COMPRESSED
#undef FORMAT_DEPTH_STENCIL

struct pvr_pbe_format {
   enum ROGUE_PBESTATE_PACKMODE packmode;
   enum pvr_pbe_accum_format accum_format;
};

#define FORMAT_PBE(pf, pack_mode_, accum_format_)           \
   [PIPE_FORMAT_##pf] = {                                   \
      .packmode = ROGUE_PBESTATE_PACKMODE_##pack_mode_,     \
      .accum_format = PVR_PBE_ACCUM_FORMAT_##accum_format_, \
   }

#define FORMAT_PBE_DEPTH_STENCIL(pf, combined_fmt)        \
   [PIPE_FORMAT_##pf] = {                                 \
      .packmode = ROGUE_PBESTATE_PACKMODE_##combined_fmt, \
      .accum_format = PVR_PBE_ACCUM_FORMAT_INVALID,       \
   }

static const struct pvr_pbe_format rogue_pbe_format_table[] = {
   FORMAT_PBE(A4R4G4B4_UNORM, A4R4G4B4, U8),
   FORMAT_PBE(B5G6R5_UNORM, R5G6B5, U8),
   FORMAT_PBE(B5G5R5A1_UNORM, A1R5G5B5, U8),
   FORMAT_PBE(R8_UNORM, U8, U8),
   FORMAT_PBE(R8_SNORM, S8, S8),
   FORMAT_PBE(R8_UINT, U8, UINT8),
   FORMAT_PBE(R8_SINT, S8, SINT8),
   FORMAT_PBE(R8G8_UNORM, U8U8, U8),
   FORMAT_PBE(R8G8_SNORM, S8S8, S8),
   FORMAT_PBE(R8G8_SSCALED, S8S8, INVALID),
   FORMAT_PBE(R8G8_UINT, U8U8, UINT8),
   FORMAT_PBE(R8G8_SINT, S8S8, SINT8),
   FORMAT_PBE(R8G8B8_UINT, U8U8U8, UINT8),
   FORMAT_PBE(R8G8B8A8_UNORM, U8U8U8U8, U8),
   FORMAT_PBE(R8G8B8A8_SNORM, S8S8S8S8, S8),
   FORMAT_PBE(R8G8B8A8_UINT, U8U8U8U8, UINT8),
   FORMAT_PBE(R8G8B8A8_SINT, S8S8S8S8, SINT8),
   FORMAT_PBE(R8G8B8A8_SRGB, U8U8U8U8, F16),
   FORMAT_PBE(B8G8R8A8_UNORM, U8U8U8U8, U8),
   FORMAT_PBE(B8G8R8A8_SRGB, U8U8U8U8, F16),
   FORMAT_PBE(A8B8G8R8_UNORM, U8U8U8U8, U8),
   FORMAT_PBE(A8B8G8R8_SNORM, S8S8S8S8, S8),
   FORMAT_PBE(A8B8G8R8_UINT, U8U8U8U8, UINT8),
   FORMAT_PBE(A8B8G8R8_SINT, S8S8S8S8, SINT8),
   FORMAT_PBE(A8B8G8R8_SRGB, U8U8U8U8, F16),
   FORMAT_PBE(B10G10R10A2_UNORM, A2R10B10G10, F16),
   FORMAT_PBE(B10G10R10A2_USCALED, INVALID, INVALID),
   FORMAT_PBE(B10G10R10A2_SSCALED, INVALID, INVALID),
   FORMAT_PBE(R10G10B10A2_UNORM, A2R10B10G10, F16),
   FORMAT_PBE(R10G10B10A2_SNORM, A2R10B10G10, F16),
   FORMAT_PBE(R10G10B10A2_USCALED, INVALID, INVALID),
   FORMAT_PBE(R10G10B10A2_SSCALED, INVALID, INVALID),
   FORMAT_PBE(R10G10B10A2_UINT, U32, U1010102),
   FORMAT_PBE(R16_UNORM, U16, U16),
   FORMAT_PBE(R16_SNORM, S16, S16),
   FORMAT_PBE(R16_UINT, U16, UINT16),
   FORMAT_PBE(R16_SINT, S16, SINT16),
   FORMAT_PBE(R16_FLOAT, F16, F16),
   FORMAT_PBE(R16G16_UNORM, U16U16, U16),
   FORMAT_PBE(R16G16_SNORM, S16S16, S16),
   FORMAT_PBE(R16G16_UINT, U16U16, UINT16),
   FORMAT_PBE(R16G16_SINT, S16S16, SINT16),
   FORMAT_PBE(R16G16_FLOAT, F16F16, F16),
   FORMAT_PBE(R16G16B16_SNORM, S16S16S16, S16),
   FORMAT_PBE(R16G16B16_UINT, U16U16U16, UINT16),
   FORMAT_PBE(R16G16B16_SINT, S16S16S16, SINT16),
   FORMAT_PBE(R16G16B16A16_UNORM, U16U16U16U16, U16),
   FORMAT_PBE(R16G16B16A16_SNORM, S16S16S16S16, S16),
   FORMAT_PBE(R16G16B16A16_UINT, U16U16U16U16, UINT16),
   FORMAT_PBE(R16G16B16A16_SINT, S16S16S16S16, SINT16),
   FORMAT_PBE(R16G16B16A16_FLOAT, F16F16F16F16, F16),
   FORMAT_PBE(R32_UINT, U32, UINT32),
   FORMAT_PBE(R32_SINT, S32, SINT32),
   FORMAT_PBE(R32_FLOAT, F32, F32),
   FORMAT_PBE(R32G32_UINT, U32U32, UINT32),
   FORMAT_PBE(R32G32_SINT, S32S32, SINT32),
   FORMAT_PBE(R32G32_FLOAT, F32F32, F32),
   FORMAT_PBE(R32G32B32_UINT, U32U32U32, UINT32),
   FORMAT_PBE(R32G32B32_SINT, S32S32S32, SINT32),
   FORMAT_PBE(R32G32B32_FLOAT, F32F32F32, F32),
   FORMAT_PBE(R32G32B32A32_UINT, U32U32U32U32, UINT32),
   FORMAT_PBE(R32G32B32A32_SINT, S32S32S32S32, SINT32),
   FORMAT_PBE(R32G32B32A32_FLOAT, F32F32F32F32, F32),
   FORMAT_PBE(R11G11B10_FLOAT, F10F11F11, F16),
   FORMAT_PBE(R9G9B9E5_FLOAT, SE9995, INVALID),
   FORMAT_PBE_DEPTH_STENCIL(Z16_UNORM, U16),
   FORMAT_PBE_DEPTH_STENCIL(Z24X8_UNORM, X8U24),
   FORMAT_PBE_DEPTH_STENCIL(Z32_FLOAT, F32),
   FORMAT_PBE_DEPTH_STENCIL(S8_UINT, U8),
   FORMAT_PBE_DEPTH_STENCIL(Z24_UNORM_S8_UINT, ST8U24),
   FORMAT_PBE_DEPTH_STENCIL(Z32_FLOAT_S8X24_UINT, X24U8F32),
};

#undef FORMAT_PBE
#undef FORMAT_PBE_DEPTH_STENCIL

struct pvr_format_table pvr_rogue_format_table(void)
{
   return (struct pvr_format_table){
      .formats = rogue_format_table,
      .count = ARRAY_SIZE(rogue_format_table),
   };
}

const struct pvr_format *pvr_rogue_format(enum pipe_format format)
{
   if (format < ARRAY_SIZE(rogue_format_table) &&
       rogue_format_table[format].bind != 0)
      return &rogue_format_table[format];

   return NULL;
}

uint32_t pvr_rogue_format_tex_format(enum pipe_format format)
{
   const struct pvr_format *pvr_format = pvr_rogue_format(format);

   return pvr_format ? pvr_format->tex_format : ROGUE_TEXSTATE_FORMAT_INVALID;
}

static const struct pvr_pbe_format *
pvr_rogue_pbe_format(enum pipe_format format)
{
   static const struct pvr_pbe_format invalid_pbe_format = {
      .packmode = ROGUE_PBESTATE_PACKMODE_INVALID,
      .accum_format = PVR_PBE_ACCUM_FORMAT_INVALID,
   };

   if (format < ARRAY_SIZE(rogue_pbe_format_table))
      return &rogue_pbe_format_table[format];

   return &invalid_pbe_format;
}

uint32_t pvr_rogue_format_pbe_packmode(enum pipe_format format)
{
   if (util_format_is_compressed(format))
      return ROGUE_PBESTATE_PACKMODE_INVALID;

   return pvr_rogue_pbe_format(format)->packmode;
}

uint32_t pvr_rogue_format_pbe_accum_format(enum pipe_format format)
{
   if (util_format_is_compressed(format))
      return PVR_PBE_ACCUM_FORMAT_INVALID;

   return pvr_rogue_pbe_format(format)->accum_format;
}

bool pvr_rogue_pbe_format_is_downscalable(const struct pvr_device_info *dev_info,
                                          enum pipe_format format)
{
   if (util_format_is_pure_integer(format)) {
      /* PBE downscale behavior for integer formats does not match Vulkan
       * spec. Vulkan requires a single sample to be chosen instead of
       * taking the average sample color.
       */
      return false;
   }

   switch (pvr_rogue_format_pbe_packmode(format)) {
   default:
      return true;
   case ROGUE_PBESTATE_PACKMODE_F16:
      return PVR_HAS_FEATURE(dev_info, pbe_filterable_f16);
   case ROGUE_PBESTATE_PACKMODE_U16U16U16U16:
   case ROGUE_PBESTATE_PACKMODE_S16S16S16S16:
   case ROGUE_PBESTATE_PACKMODE_U32U32U32U32:
   case ROGUE_PBESTATE_PACKMODE_S32S32S32S32:
   case ROGUE_PBESTATE_PACKMODE_F32F32F32F32:
   case ROGUE_PBESTATE_PACKMODE_U16U16U16:
   case ROGUE_PBESTATE_PACKMODE_S16S16S16:
   case ROGUE_PBESTATE_PACKMODE_U32U32U32:
   case ROGUE_PBESTATE_PACKMODE_S32S32S32:
   case ROGUE_PBESTATE_PACKMODE_F32F32F32:
   case ROGUE_PBESTATE_PACKMODE_U16U16:
   case ROGUE_PBESTATE_PACKMODE_S16S16:
   case ROGUE_PBESTATE_PACKMODE_U32U32:
   case ROGUE_PBESTATE_PACKMODE_S32S32:
   case ROGUE_PBESTATE_PACKMODE_F32F32:
   case ROGUE_PBESTATE_PACKMODE_U24ST8:
   case ROGUE_PBESTATE_PACKMODE_ST8U24:
   case ROGUE_PBESTATE_PACKMODE_U16:
   case ROGUE_PBESTATE_PACKMODE_S16:
   case ROGUE_PBESTATE_PACKMODE_U32:
   case ROGUE_PBESTATE_PACKMODE_S32:
   case ROGUE_PBESTATE_PACKMODE_F32:
   case ROGUE_PBESTATE_PACKMODE_X24U8F32:
   case ROGUE_PBESTATE_PACKMODE_X24X8F32:
   case ROGUE_PBESTATE_PACKMODE_X24G8X32:
   case ROGUE_PBESTATE_PACKMODE_X8U24:
   case ROGUE_PBESTATE_PACKMODE_U8X24:
   case ROGUE_PBESTATE_PACKMODE_PBYTE:
   case ROGUE_PBESTATE_PACKMODE_PWORD:
   case ROGUE_PBESTATE_PACKMODE_INVALID:
      return false;
   }
}
