/*
 * Copyright © 2023 Imagination Technologies Ltd.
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

#include "pvr_border.h"

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "pvr_border_compressed.h"
#include "pvr_device_info.h"
#include "pvr_limits.h"

#include "util/format/u_format.h"
#include "util/format/u_formats.h"
#include "util/format_srgb.h"
#include "util/macros.h"

#define __pvr_address_type uint64_t
#define __pvr_get_address(addr) (addr)
#define __pvr_make_address(addr) (addr)

#include "csbgen/rogue/texstate.h"

struct pvr_border_color_table_value {
   uint8_t value[16];
} PACKED;
static_assert(sizeof(struct pvr_border_color_table_value) ==
                  4 * sizeof(uint32_t),
              "struct pvr_border_color_table_value must be 4 x u32");

#define FORMAT(tex_fmt, pipe_fmt_int, pipe_fmt_float) \
   [ROGUE_TEXSTATE_FORMAT_##tex_fmt] = {              \
      .desc = {                                      \
         .pipe_format_int = PIPE_FORMAT_##pipe_fmt_int,     \
         .pipe_format_float = PIPE_FORMAT_##pipe_fmt_float, \
      },                                             \
      .present = true,                               \
   }

static const struct pvr_tex_format_table_entry {
   struct pvr_border_tex_format_desc desc;
   bool present;
} pvr_tex_format_table[PVR_TEX_FORMAT_COUNT] = {
   /*   0 */ FORMAT(U8, R8_UINT, R8_UNORM),
   /*   1 */ FORMAT(S8, R8_SINT, R8_SNORM),
   /*   2 */ FORMAT(A4R4G4B4, A4R4G4B4_UINT, A4R4G4B4_UNORM),
   /*   4 */ FORMAT(A1R5G5B5, A1R5G5B5_UINT, B5G5R5A1_UNORM),
   /*   5 */ FORMAT(R5G6B5, R5G6B5_UINT, B5G6R5_UNORM),
   /*   7 */ FORMAT(U8U8, R8G8_UINT, R8G8_UNORM),
   /*   8 */ FORMAT(S8S8, R8G8_SINT, R8G8_SNORM),
   /*   9 */ FORMAT(U16, R16_UINT, R16_UNORM),
   /*  10 */ FORMAT(S16, R16_SINT, R16_SNORM),
   /*  11 */ FORMAT(F16, NONE, R16_FLOAT),
   /*  12 */ FORMAT(U8U8U8U8, R8G8B8A8_UINT, R8G8B8A8_UNORM),
   /*  13 */ FORMAT(S8S8S8S8, R8G8B8A8_SINT, R8G8B8A8_SNORM),
   /*  14 */ FORMAT(A2R10B10G10, R10G10B10A2_UINT, R10G10B10A2_UNORM),
   /*  15 */ FORMAT(U16U16, R16G16_UINT, R16G16_UNORM),
   /*  16 */ FORMAT(S16S16, R16G16_SINT, R16G16_SNORM),
   /*  17 */ FORMAT(F16F16, NONE, R16G16_FLOAT),
   /*  18 */ FORMAT(F32, NONE, R32_FLOAT),
   /*  21 */ FORMAT(X8U24, NONE, Z24X8_UNORM),
   /*  22 */ FORMAT(ST8U24, Z24_UNORM_S8_UINT, Z24_UNORM_S8_UINT),
   /*  23 */ FORMAT(U8X24, X24S8_UINT, NONE),
   /*  24 */ FORMAT(U32, R32_UINT, R32_UNORM),
   /*  25 */ FORMAT(S32, R32_SINT, R32_SNORM),
   /*  26 */ FORMAT(SE9995, NONE, R9G9B9E5_FLOAT),
   /*  28 */ FORMAT(F16F16F16F16, NONE, R16G16B16A16_FLOAT),
   /*  29 */ FORMAT(U16U16U16U16, R16G16B16A16_UINT, R16G16B16A16_UNORM),
   /*  30 */ FORMAT(S16S16S16S16, R16G16B16A16_SINT, R16G16B16A16_SNORM),
   /*  32 */ FORMAT(U16U16U16, R16G16B16_UINT, R16G16B16_UNORM),
   /*  33 */ FORMAT(S16S16S16, R16G16B16_SINT, R16G16B16_SNORM),
   /*  34 */ FORMAT(F32F32, NONE, R32G32_FLOAT),
   /*  35 */ FORMAT(U32U32, R32G32_UINT, R32G32_UNORM),
   /*  36 */ FORMAT(S32S32, R32G32_SINT, R32G32_SNORM),
   /*  37 */ FORMAT(X24U8F32, Z32_FLOAT_S8X24_UINT, Z32_FLOAT_S8X24_UINT),
   /*  38 */ FORMAT(X24X8F32, NONE, Z32_FLOAT_S8X24_UINT),
   /*  39 */ FORMAT(X24G8X32, X32_S8X24_UINT, NONE),
   /*  58 */ FORMAT(U8U8U8, R8G8B8_UINT, R8G8B8_UNORM),
   /*  61 */ FORMAT(F32F32F32F32, NONE, R32G32B32A32_FLOAT),
   /*  62 */ FORMAT(U32U32U32U32, R32G32B32A32_UINT, R32G32B32A32_UNORM),
   /*  63 */ FORMAT(S32S32S32S32, R32G32B32A32_SINT, R32G32B32A32_SNORM),
   /*  64 */ FORMAT(F32F32F32, NONE, R32G32B32_FLOAT),
   /*  65 */ FORMAT(U32U32U32, R32G32B32_UINT, R32G32B32_UNORM),
   /*  66 */ FORMAT(S32S32S32, R32G32B32_SINT, R32G32B32_SNORM),
   /*  88 */ FORMAT(F10F11F11, NONE, R11G11B10_FLOAT),
};

#undef FORMAT

/* Enhanced TPU reads the ordinary representation for these formats. Zero
 * marks an entry that is not populated in the compressed half of the table.
 */
#define FORMAT(compressed, simple) \
   [ROGUE_TEXSTATE_FORMAT_COMPRESSED_##compressed] = ROGUE_TEXSTATE_FORMAT_##simple
static const uint32_t compressed_to_simple[PVR_TEX_FORMAT_COUNT] = {
   FORMAT(ETC2_RGB, U8U8U8U8),
   FORMAT(ETC2A_RGBA, U8U8U8U8),
   FORMAT(ETC2_PUNCHTHROUGHA, U8U8U8U8),
   FORMAT(EAC_R11_UNSIGNED, U16U16U16U16),
   FORMAT(EAC_R11_SIGNED, S16S16S16S16),
   FORMAT(EAC_RG11_UNSIGNED, U16U16U16U16),
   FORMAT(EAC_RG11_SIGNED, S16S16S16S16),
};
#undef FORMAT

bool pvr_border_tex_format_supported(uint32_t tex_format)
{
   return tex_format < ARRAY_SIZE(pvr_tex_format_table) &&
          pvr_tex_format_table[tex_format].present;
}

const struct pvr_border_tex_format_desc *
pvr_border_tex_format_desc(uint32_t tex_format)
{
   assert(pvr_border_tex_format_supported(tex_format));
   return &pvr_tex_format_table[tex_format].desc;
}

static void pvr_border_pack_single(
   struct pvr_border_color_table_value *const dst,
   const union pipe_color_union *const color,
   const struct pvr_border_tex_format_desc *const pvr_tex_fmt_desc,
   const bool is_int,
   const struct pvr_device_info *const dev_info)
{
   enum pipe_format pipe_format = is_int ? pvr_tex_fmt_desc->pipe_format_int
                                         : pvr_tex_fmt_desc->pipe_format_float;

   if (pipe_format == PIPE_FORMAT_NONE)
      return;

   memset(dst->value, 0, sizeof(dst->value));

   if (util_format_is_depth_or_stencil(pipe_format)) {
      if (is_int) {
         const uint8_t s_color[4] = {
            color->ui[0],
            color->ui[1],
            color->ui[2],
            color->ui[3],
         };

         util_format_pack_s_8uint(pipe_format, dst->value, s_color, 1);
      } else {
         util_format_pack_z_float(pipe_format, dst->value, color->f, 1);
      }
   } else {
      enum pipe_format pack_format = pipe_format;

      if (PVR_HAS_FEATURE(dev_info, tpu_border_colour_enhanced)) {
         if (pack_format == PIPE_FORMAT_R9G9B9E5_FLOAT)
            pack_format = PIPE_FORMAT_R16G16B16A16_FLOAT;
      }

      util_format_pack_rgba(pack_format, dst->value, color, 1);
   }
}

static int pvr_border_color_quantize_eac(
   const union pipe_color_union *const color,
   const unsigned channel,
   const bool is_signed)
{
   const float value = color->f[channel];

   if (is_signed)
      return (int)lroundf(CLAMP(value, -1.0f, 1.0f) * 1023.0f);

   return (int)lroundf(CLAMP(value, 0.0f, 1.0f) * 2047.0f);
}

static void pvr_border_pack_single_compressed(
   struct pvr_border_color_table_value *const dst,
   const union pipe_color_union *const color,
   const uint32_t format,
   const bool is_int,
   const struct pvr_device_info *const dev_info)
{
   if (PVR_HAS_FEATURE(dev_info, tpu_border_colour_enhanced)) {
      pvr_border_pack_single(dst, color,
                             pvr_border_tex_format_desc(
                                compressed_to_simple[format]),
                             is_int, dev_info);
      return;
   }

   /* Integer border colors never apply to a block-compressed texture, so the
    * compressed half of an INT_* entry is unused. Leave it zeroed.
    */
   if (is_int) {
      memset(dst->value, 0, sizeof(dst->value));
      return;
   }

   /* Compressed entries are stored as the raw ETC2/EAC block in the format's
    * in-memory layout. R8G8B8A8_UNORM reuses the ordinary color conversion so
    * the quantized channels match the uncompressed border packing; the sRGB
    * encoding of the border color was already applied by the caller.
    */
   uint8_t block[16] = { 0 };

   switch (format) {
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_ETC2_RGB:
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_ETC2A_RGBA:
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_ETC2_PUNCHTHROUGHA: {
      uint8_t rgba[4];
      util_format_pack_rgba(PIPE_FORMAT_R8G8B8A8_UNORM, rgba, color, 1);
      /* RGBA8 prefixes RGB with a constant alpha block (multiplier 0). */
      const bool has_alpha_block =
         format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_ETC2A_RGBA;
      if (has_alpha_block)
         block[0] = rgba[3];
      pvr_border_compressed_pack_etc2_rgb(
         block + (has_alpha_block ? 8 : 0), rgba,
         format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_ETC2_PUNCHTHROUGHA,
         rgba[3]);
      break;
   }
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_R11_UNSIGNED:
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_R11_SIGNED:
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_RG11_UNSIGNED:
   case ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_RG11_SIGNED: {
      const bool is_signed = format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_R11_SIGNED ||
                             format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_RG11_SIGNED;
      const bool has_green = format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_RG11_UNSIGNED ||
                             format == ROGUE_TEXSTATE_FORMAT_COMPRESSED_EAC_RG11_SIGNED;
      for (unsigned c = 0; c < 1u + has_green; c++)
         pvr_border_compressed_pack_eac11(
            block + 8 * c, pvr_border_color_quantize_eac(color, c, is_signed),
            is_signed);
      break;
   }
   default:
      break;
   }

   memcpy(dst->value, block, sizeof(block));
}

void pvr_border_pack_value(uint8_t dst[16],
                           uint32_t tex_format,
                           const union pipe_color_union *color,
                           bool is_int,
                           const struct pvr_device_info *dev_info)
{
   struct pvr_border_color_table_value *value = (void *)dst;

   if (!pvr_border_tex_format_supported(tex_format))
      return;

   pvr_border_pack_single(value, color,
                          pvr_border_tex_format_desc(tex_format), is_int,
                          dev_info);
}

/* Attempt to invert a swizzle.
 *
 * If @param swz contains multiple channels with the same swizzle, this
 * operation fails and returns false. @param dst must be preloaded with
 * suitable defaults (@var PIPE_SWIZZLE_0 or @var PIPE_SWIZZLE_1) for channels
 * with no source.
 */
static bool pvr_invert_swizzle(const unsigned char swz[4], unsigned char dst[4])
{
   bool found[4] = { false };
   unsigned i, c;

   for (i = 0; i < 4; i++) {
      c = swz[i];

      if (c > PIPE_SWIZZLE_W)
         continue;

      if (found[c])
         return false;

      dst[c] = i;
      found[c] = true;
   }

   return true;
}

/* For DS formats, hardware can only access either depth or stencil at once.
 * It expects to find whichever one it requires in the given context in the
 * first channel, whereas pipe formats swizzle depth into the first channel and
 * stencil into the second.
 */
static const unsigned char *
pvr_format_swizzle_for_tpu(const struct util_format_description *desc)
{
   const bool has_stencil = util_format_has_stencil(desc);
   const bool has_depth = util_format_has_depth(desc);

   if (has_depth || has_stencil) {
      static const unsigned char pvr_swizzle[4] = {
         PIPE_SWIZZLE_X,
         PIPE_SWIZZLE_NONE,
         PIPE_SWIZZLE_NONE,
         PIPE_SWIZZLE_NONE,
      };

      return pvr_swizzle;
   }

   return desc->swizzle;
}

void pvr_border_swizzle_to_tex_format(union pipe_color_union *color,
                                      enum pipe_format color_format,
                                      const struct pvr_border_tex_format_desc *tex_fmt_desc,
                                      bool is_int)
{
   const enum pipe_format tex_pipe_format =
      is_int ? tex_fmt_desc->pipe_format_int : tex_fmt_desc->pipe_format_float;

   const struct util_format_description *color_format_desc =
      util_format_description(color_format);
   const struct util_format_description *tex_format_desc =
      util_format_description(tex_pipe_format);

   union pipe_color_union swizzled_color;
   unsigned char composed_swizzle[4];
   unsigned char color_unswizzle[4] = {
      PIPE_SWIZZLE_0,
      PIPE_SWIZZLE_0,
      PIPE_SWIZZLE_0,
      PIPE_SWIZZLE_1,
   };
   const unsigned char *tpu_swizzle;

   ASSERTED bool invert_succeeded;

   if (color_format_desc->format == tex_pipe_format)
      return;

   /* Some format pairs (e.g. UNORM vs SRGB) fail the above test but still
    * don't require a re-swizzle.
    */
   if (memcmp(color_format_desc->swizzle,
              tex_format_desc->swizzle,
              sizeof(color_format_desc->swizzle)) == 0) {
      return;
   }

   tpu_swizzle = pvr_format_swizzle_for_tpu(color_format_desc);

   /* Any supported format for which this operation is necessary must have an
    * invertible swizzle.
    */
   invert_succeeded = pvr_invert_swizzle(tpu_swizzle, color_unswizzle);
   assert(invert_succeeded);
   (void)invert_succeeded;

   util_format_compose_swizzles(color_unswizzle,
                               tex_format_desc->swizzle,
                               composed_swizzle);

   util_format_apply_color_swizzle(&swizzled_color,
                                   color,
                                   composed_swizzle,
                                   is_int);

   *color = swizzled_color;
}

void pvr_border_pack_entry(uint8_t *entry,
                           enum pipe_format color_format,
                           const union pipe_color_union *color,
                           bool is_int,
                           bool srgb,
                           bool is_color,
                           const struct pvr_device_info *dev_info)
{
   union pipe_color_union texel_color = *color;

   /* A border color is converted to the sampled representation, and the
    * hardware applies the texture format's gamma decode to the border texel
    * when the image format is an sRGB format. Store the sRGB encoding of the
    * linear color components so that sampling returns the color the
    * application supplied. Alpha is never gamma-encoded.
    */
   if (srgb && !is_int) {
      texel_color.f[0] = util_format_linear_to_srgb_float(color->f[0]);
      texel_color.f[1] = util_format_linear_to_srgb_float(color->f[1]);
      texel_color.f[2] = util_format_linear_to_srgb_float(color->f[2]);
   }

   for (uint32_t tex_format = 0; tex_format < PVR_TEX_FORMAT_COUNT;
        tex_format++) {
      if (!pvr_border_tex_format_supported(tex_format))
         continue;

      union pipe_color_union swizzled_color = texel_color;

      if (is_color)
         pvr_border_swizzle_to_tex_format(
            &swizzled_color, color_format,
            pvr_border_tex_format_desc(tex_format), is_int);

      pvr_border_pack_value(entry + 16 * tex_format, tex_format,
                            &swizzled_color, is_int, dev_info);
   }

   for (uint32_t tex_format = 0; tex_format < PVR_TEX_FORMAT_COUNT;
        tex_format++) {
      if (!compressed_to_simple[tex_format])
         continue;

      pvr_border_pack_single_compressed(
         (struct pvr_border_color_table_value *)(entry + 16 * (128 + tex_format)),
         &texel_color, tex_format, is_int, dev_info);
   }
}
