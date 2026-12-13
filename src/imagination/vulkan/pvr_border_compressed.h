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

#ifndef PVR_BORDER_COMPRESSED_H
#define PVR_BORDER_COMPRESSED_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/** @file pvr_border_compressed.h
 *
 * Constant-color ETC2/EAC block encoders used for border colors on devices
 * without @c tpu_border_colour_enhanced.  Those devices read the compressed
 * half of the border color table as a raw block in the texture format's
 * in-memory layout, so the same block that a texture upload would contain is
 * stored there.
 *
 * The helpers are kept free of driver dependencies so the block encodings can
 * be checked against a CPU decoder in isolation.
 */

/* ETC2 individual/differential modifier tables. */
static const int pvr_etc2_modifier_table[8][4] = {
   { 2, 8, -2, -8 },
   { 5, 17, -5, -17 },
   { 9, 29, -9, -29 },
   { 13, 42, -13, -42 },
   { 18, 60, -18, -60 },
   { 24, 80, -24, -80 },
   { 33, 106, -33, -106 },
   { 47, 183, -47, -183 },
};

/* EAC-only modifier tables used by the single-channel encoders.  The full set
 * is needed near the signed extremes, where the base codeword can only reach
 * +-1016 and the remaining +-7 must come from a table entry that exists only
 * in one of the sixteen tables.
 */
static const int pvr_eac_modifier_table[16][8] = {
   { -3, -6, -9, -15, 2, 5, 8, 14 },
   { -3, -7, -10, -13, 2, 6, 9, 12 },
   { -2, -5, -8, -13, 1, 4, 7, 12 },
   { -2, -4, -6, -13, 1, 3, 5, 12 },
   { -3, -6, -8, -12, 2, 5, 7, 11 },
   { -3, -7, -9, -11, 2, 6, 8, 10 },
   { -4, -7, -8, -11, 3, 6, 7, 10 },
   { -3, -5, -8, -11, 2, 4, 7, 10 },
   { -2, -6, -8, -10, 1, 5, 7, 9 },
   { -2, -5, -8, -10, 1, 4, 7, 9 },
   { -2, -4, -8, -10, 1, 3, 7, 9 },
   { -2, -5, -7, -10, 1, 4, 6, 9 },
   { -3, -4, -7, -10, 2, 3, 6, 9 },
   { -1, -2, -3, -10, 0, 1, 2, 9 },
   { -4, -6, -8, -9, 3, 5, 7, 8 },
   { -3, -5, -7, -9, 2, 4, 6, 8 },
};

static inline int pvr_border_max_int(int a, int b)
{
   return a > b ? a : b;
}

static inline int pvr_border_clamp_int(int value, int min_value, int max_value)
{
   if (value < min_value)
      return min_value;
   if (value > max_value)
      return max_value;
   return value;
}

static inline uint8_t pvr_etc_extend4_to8(uint8_t value)
{
   return (uint8_t) ((value << 4) | value);
}

static inline uint8_t pvr_etc_extend5_to8(uint8_t value)
{
   return (uint8_t) ((value << 3) | (value >> 2));
}

static inline uint8_t pvr_etc_extend6_to8(uint8_t value)
{
   return (uint8_t) ((value << 2) | (value >> 4));
}

static inline uint8_t pvr_etc_extend7_to8(uint8_t value)
{
   return (uint8_t) ((value << 1) | (value >> 6));
}

/* ETC1/ETC2 pixel indices are stored as two bit planes: the most-significant
 * index bit of every texel forms the first 16-bit word, the least-significant
 * bit the second.  Both sub-blocks carry the same index so the block decodes
 * to a constant color.
 */
static inline void pvr_etc_rgb8_set_indices(uint8_t *const block,
                                            const uint8_t modifier_index)
{
   const uint16_t msb = (modifier_index & 0x2) ? 0xffff : 0x0000;
   const uint16_t lsb = (modifier_index & 0x1) ? 0xffff : 0x0000;

   block[4] = (uint8_t) (msb >> 8);
   block[5] = (uint8_t) msb;
   block[6] = (uint8_t) (lsb >> 8);
   block[7] = (uint8_t) lsb;
}

/* EAC pixel indices are sixteen consecutive 3-bit fields packed MSB first
 * into the 48 bits that follow the base codeword byte and the
 * multiplier/table byte.
 */
static inline void pvr_eac_set_indices(uint8_t *const block,
                                       const uint8_t modifier_index)
{
   uint64_t indices = 0;

   for (int i = 0; i < 16; i++)
      indices |= (uint64_t) modifier_index << (45 - 3 * i);

   for (int i = 0; i < 6; i++)
      block[2 + i] = (uint8_t) (indices >> (40 - 8 * i));
}

/* Individual mode with both 2x2 sub-blocks carrying the same base color and
 * modifier index gives a constant color over the whole block.  The 4-bit base
 * plus the +/-2 and +/-8 modifiers quantize an 8-bit channel with a maximum
 * error of 8 LSB; planar mode below is better for most colors and is used
 * whenever it is more accurate.
 */
static inline int
pvr_border_compressed_etc2_rgb8_choose(const uint8_t rgb[3],
                                       uint8_t base[3])
{
   int best_error = INT32_MAX;
   int best_index = 0;

   for (int index = 0; index < 4; index++) {
      const int modifier = pvr_etc2_modifier_table[0][index];
      uint8_t candidate[3];
      int error = 0;

      for (int c = 0; c < 3; c++) {
         const int numerator = (int) rgb[c] - modifier;

         candidate[c] =
            (uint8_t) pvr_border_clamp_int((numerator + 8) / 17, 0, 15);
         error += abs(pvr_border_clamp_int(
                         (int) pvr_etc_extend4_to8(candidate[c]) + modifier,
                         0, 255) -
                      rgb[c]);
      }

      if (error < best_error) {
         best_error = error;
         best_index = index;
         base[0] = candidate[0];
         base[1] = candidate[1];
         base[2] = candidate[2];
      }
   }

   return best_index;
}

static inline int
pvr_border_compressed_etc2_rgb8_individual_error(const uint8_t rgb[3],
                                                 const uint8_t base[3],
                                                 const int index)
{
   const int modifier = pvr_etc2_modifier_table[0][index];
   int error = 0;

   for (int c = 0; c < 3; c++)
      error = pvr_border_max_int(error, abs(pvr_border_clamp_int(
                                 (int) pvr_etc_extend4_to8(base[c]) + modifier,
                                 0, 255) -
                              rgb[c]));

   return error;
}

static inline void
pvr_border_compressed_pack_etc2_rgb8_individual(uint8_t *const block,
                                                const uint8_t rgb[3])
{
   uint8_t base[3] = { 0, 0, 0 };
   const int index = pvr_border_compressed_etc2_rgb8_choose(rgb, base);

   block[0] = (uint8_t) ((base[0] << 4) | base[0]);
   block[1] = (uint8_t) ((base[1] << 4) | base[1]);
   block[2] = (uint8_t) ((base[2] << 4) | base[2]);
   /* Individual mode (diffbit = 0), no flip, modifier table 0 for both
    * sub-blocks. */
   block[3] = 0;
   pvr_etc_rgb8_set_indices(block, (uint8_t) index);
}

/* Planar mode has 6-bit O/H/V codes for red and blue and 7-bit codes for
 * green.  A block with O = H = V decodes to the same value for every texel,
 * with an error of at most two LSB except for a few low red codes when green
 * is in the upper half.  Planar mode is selected by the same overflow checks
 * the decoder applies to the differential fields, so the unused bits are
 * driven to keep red and green in range and make blue overflow.
 *
 * The red check depends on the green sign bit and the green check depends on
 * the blue sign bit; the code nearest the requested value that keeps the
 * respective check in range is chosen.
 */
static inline int pvr_etc_sign_extend3(const int value)
{
   return (value & 0x4) ? value - 8 : value;
}

static inline bool pvr_etc2_planar_red_ok(const int o_r, const int g)
{
   const int sum = (o_r >> 2) +
                   pvr_etc_sign_extend3(((o_r & 0x3) << 1) | (g >> 6));

   return sum >= 0 && sum <= 31;
}

static inline bool pvr_etc2_planar_green_ok(const int g, const int o_b)
{
   const int sum = ((g >> 2) & 0xf) +
                   pvr_etc_sign_extend3(((g & 0x3) << 1) | (o_b >> 5));

   return sum >= 0 && sum <= 31;
}

/* Quantize to a 6-bit planar code.  other < 0 requests an unconstrained
 * search (blue); otherwise the red mode check against the given green code is
 * enforced.
 */
static inline uint8_t pvr_border_compressed_etc2_quantize6(const uint8_t value,
                                                           const int other)
{
   const int target = (value * 63 + 127) / 255;
   int best = pvr_border_clamp_int(target, 0, 63);
   int best_error = INT32_MAX;

   for (int code = 0; code <= 63; code++) {
      const int error = abs((int) pvr_etc_extend6_to8((uint8_t) code) -
                            (int) value);

      if (error < best_error && (other < 0 ||
                                 pvr_etc2_planar_red_ok(code, other))) {
         best = code;
         best_error = error;
      }
   }

   return (uint8_t) best;
}

static inline uint8_t pvr_border_compressed_etc2_quantize7(const uint8_t value,
                                                           const int o_b)
{
   int best = 0;
   int best_error = INT32_MAX;

   for (int code = 0; code <= 127; code++) {
      const int error = abs((int) pvr_etc_extend7_to8((uint8_t) code) -
                            (int) value);

      if (error < best_error && pvr_etc2_planar_green_ok(code, o_b)) {
         best = code;
         best_error = error;
      }
   }

   return (uint8_t) best;
}

static inline void
pvr_border_compressed_etc2_rgb8_planar_choose(const uint8_t rgb[3],
                                              uint8_t codes[3])
{
   codes[2] = (uint8_t) ((rgb[2] * 63 + 127) / 255);
   codes[1] = pvr_border_compressed_etc2_quantize7(rgb[1], codes[2]);
   codes[0] = pvr_border_compressed_etc2_quantize6(rgb[0], codes[1]);
}

static inline int
pvr_border_compressed_etc2_rgb8_planar_error(const uint8_t rgb[3],
                                             const uint8_t codes[3])
{
   int error = 0;

   error = pvr_border_max_int(error, abs((int) pvr_etc_extend6_to8(codes[0]) - rgb[0]));
   error = pvr_border_max_int(error, abs((int) pvr_etc_extend7_to8(codes[1]) - rgb[1]));
   error = pvr_border_max_int(error, abs((int) pvr_etc_extend6_to8(codes[2]) - rgb[2]));

   return error;
}

static inline void
pvr_border_compressed_pack_etc2_rgb8_planar(uint8_t *const block,
                                            const uint8_t codes[3])
{
   const uint8_t r_code = codes[0];
   const uint8_t g_code = codes[1];
   const uint8_t b_code = codes[2];
   /* The blue mode check uses selBB = unused[47:45] << 2 | BO2 and the
    * signed selDB = { unused[42], BO3[2], BO3[1] }.  Pick the unused bits so
    * the sum is always outside 0..31. */
   const int bo2 = (b_code >> 3) & 0x3;
   const int sel_db_low = ((b_code >> 2) & 0x1) * 2 +
                          ((b_code >> 1) & 0x1);
   const bool positive_overflow = bo2 + sel_db_low >= 4;
   const uint64_t unused_45 = positive_overflow ? 0x7 : 0x0;
   const uint64_t unused_42 = positive_overflow ? 0x0 : 0x1;
   uint64_t bits;

   bits = ((uint64_t) r_code << 57) |
          ((uint64_t) (g_code >> 6) << 56) |
          ((uint64_t) (g_code & 0x3f) << 49) |
          ((uint64_t) (b_code >> 5) << 48) |
          (unused_45 << 45) |
          ((uint64_t) bo2 << 43) |
          (unused_42 << 42) |
          ((uint64_t) (b_code & 0x7) << 39) |
          ((uint64_t) (r_code >> 1) << 34) |
          /* diffbit / punchthrough opaque bit. */
          ((uint64_t) 0x1 << 33) |
          ((uint64_t) (r_code & 0x1) << 32) |
          ((uint64_t) g_code << 25) |
          ((uint64_t) b_code << 19) |
          ((uint64_t) r_code << 13) |
          ((uint64_t) g_code << 6) |
          (uint64_t) b_code;

   for (int i = 0; i < 8; i++)
      block[i] = (uint8_t) (bits >> (56 - 8 * i));
}

static inline void
pvr_border_compressed_pack_etc2_rgb8(uint8_t *const block, const uint8_t rgb[3])
{
   uint8_t base[3] = { 0, 0, 0 };
   uint8_t codes[3];
   const int index = pvr_border_compressed_etc2_rgb8_choose(rgb, base);
   const int individual_error =
      pvr_border_compressed_etc2_rgb8_individual_error(rgb, base, index);

   pvr_border_compressed_etc2_rgb8_planar_choose(rgb, codes);

   if (pvr_border_compressed_etc2_rgb8_planar_error(rgb, codes) <=
       individual_error)
      pvr_border_compressed_pack_etc2_rgb8_planar(block, codes);
   else
      pvr_border_compressed_pack_etc2_rgb8_individual(block, rgb);
}

/* Punchthrough alpha.  A fully transparent border color is encoded as an
 * opaque bit of zero with pixel index two, which the ETC2 decoder turns into
 * RGBA = 0.  Opaque colors use planar mode when it is at least as accurate as
 * differential mode; both set alpha to one.
 */
static inline void
pvr_border_compressed_pack_etc2_rgb8a1(uint8_t *const block,
                                       const uint8_t rgb[3],
                                       const uint8_t alpha)
{
   if (alpha < 128) {
      block[0] = 0;
      block[1] = 0;
      block[2] = 0;
      /* opaque = 0, differential base zero. */
      block[3] = 0;
      pvr_etc_rgb8_set_indices(block, 2);
      return;
   }

   int best_error = INT32_MAX;
   int best_index = 0;
   uint8_t best_base[3] = { 0, 0, 0 };

   for (int index = 0; index < 4; index++) {
      const int modifier = pvr_etc2_modifier_table[0][index];
      uint8_t base[3];
      int error = 0;

      for (int c = 0; c < 3; c++) {
         /* Pick the 5-bit base whose expanded value is closest to the
          * channel after removing the per-pixel modifier. */
         const int expanded = (int) rgb[c] - modifier;
         int candidate = (expanded * 31 + 127) / 255;

         candidate = pvr_border_clamp_int(candidate, 0, 31);
         base[c] = (uint8_t) candidate;
         error = pvr_border_max_int(error, abs(pvr_border_clamp_int(
                                    (int) pvr_etc_extend5_to8(base[c]) +
                                       modifier,
                                    0, 255) -
                                 rgb[c]));
      }

      if (error < best_error) {
         best_error = error;
         best_index = index;
         best_base[0] = base[0];
         best_base[1] = base[1];
         best_base[2] = base[2];
      }
   }

   {
      uint8_t codes[3];
      uint8_t planar_block[8];

      pvr_border_compressed_etc2_rgb8_planar_choose(rgb, codes);
      if (pvr_border_compressed_etc2_rgb8_planar_error(rgb, codes) <=
          best_error) {
         pvr_border_compressed_pack_etc2_rgb8_planar(planar_block, codes);
         for (int i = 0; i < 8; i++)
            block[i] = planar_block[i];
         return;
      }
   }

   block[0] = (uint8_t) (best_base[0] << 3);
   block[1] = (uint8_t) (best_base[1] << 3);
   block[2] = (uint8_t) (best_base[2] << 3);
   /* Differential mode with delta zero, opaque bit set, no flip. */
   block[3] = 0x2;
   pvr_etc_rgb8_set_indices(block, (uint8_t) best_index);
}

/* RGBA8: the 8-byte EAC alpha block comes first, followed by the 8-byte ETC2
 * RGB block.  A zero multiplier makes the alpha base codeword exact.
 */
static inline void
pvr_border_compressed_pack_etc2_rgba8(uint8_t *const block,
                                      const uint8_t rgb[3],
                                      const uint8_t alpha)
{
   block[0] = alpha;
   block[1] = 0; /* multiplier 0, modifier table 0 */
   block[2] = 0;
   block[3] = 0;
   block[4] = 0;
   block[5] = 0;
   block[6] = 0;
   block[7] = 0;
   pvr_border_compressed_pack_etc2_rgb8(block + 8, rgb);
}

/* Encode one 11-bit EAC value.  With a zero multiplier the decoder computes
 * base * 8 + 4 + modifier (UNORM) or base * 8 + modifier (SNORM), so an exact
 * search over the three modifier tables covers every 11-bit value.
 */
static inline int pvr_border_compressed_pack_eac11(uint8_t *const block,
                                                   const int target,
                                                   const bool is_signed)
{
   const int value_min = is_signed ? -1023 : 0;
   const int value_max = is_signed ? 1023 : 2047;
   const int base_min = is_signed ? -127 : 0;
   const int base_max = is_signed ? 127 : 255;
   const int offset = is_signed ? 0 : 4;
   int best_error = INT32_MAX;
   int best_value = 0;
   int best_table = 0;
   int best_modifier_index = 0;
   int best_base = 0;

   for (int table = 0; table < 16; table++) {
      for (int modifier_index = 0; modifier_index < 8; modifier_index++) {
         const int modifier = pvr_eac_modifier_table[table][modifier_index];

         for (int base = base_min; base <= base_max; base++) {
            const int value = pvr_border_clamp_int(
               base * 8 + offset + modifier, value_min, value_max);
            const int error = abs(value - target);

            if (error < best_error) {
               best_error = error;
               best_value = value;
               best_table = table;
               best_modifier_index = modifier_index;
               best_base = base;
            }

            if (best_error == 0)
               goto done;
         }
      }
   }

done:
   block[0] = (uint8_t) (best_base & 0xff);
   block[1] = (uint8_t) (best_table & 0xf); /* multiplier 0 */
   pvr_eac_set_indices(block, (uint8_t) best_modifier_index);

   return best_value;
}

static inline void pvr_border_compressed_pack_eac_r11(uint8_t *const block,
                                                      const int value,
                                                      const bool is_signed)
{
   pvr_border_compressed_pack_eac11(block, value, is_signed);
}

static inline void pvr_border_compressed_pack_eac_rg11(uint8_t *const block,
                                                       const int red,
                                                       const int green,
                                                       const bool is_signed)
{
   pvr_border_compressed_pack_eac11(block, red, is_signed);
   pvr_border_compressed_pack_eac11(block + 8, green, is_signed);
}

#endif /* PVR_BORDER_COMPRESSED_H */
