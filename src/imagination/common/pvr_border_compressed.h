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
#include <string.h>

#include "util/u_math.h"

/** @file pvr_border_compressed.h
 *
 * Constant-color ETC2/EAC block encoders used for border colors on devices
 * without @c tpu_border_colour_enhanced.  Those devices read the compressed
 * half of the border color table as a raw block in the texture format's
 * in-memory layout.  The helpers are kept free of driver dependencies so the
 * encodings can be checked against a CPU decoder in isolation.
 */

/* ETC2 individual-mode modifiers (table 0). */
static const int pvr_etc2_modifier_table[4] = { 2, 8, -2, -8 };

/* The full set is needed near the signed extremes, where the base codeword
 * can only reach +-1016 and the remaining +-7 must come from a table entry
 * that exists only in one of the sixteen tables.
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

static inline int
pvr_etc_extend_to8(int value, unsigned bits)
{
   return (value << (8 - bits)) | (value >> (2 * bits - 8));
}

/* O = H = V decodes to a constant. Keep the red and green differential
 * checks in range, then force blue overflow to select planar mode.
 */
static inline int
pvr_etc2_planar_quantize(int value, unsigned bits, int next)
{
   int best = 0, best_error = INT32_MAX;

   for (int code = 0; code < (1 << bits); code++) {
      const int error = abs(pvr_etc_extend_to8(code, bits) - value);
      if (error >= best_error)
         continue;

      const int delta = ((code & 3) << 1) | (next >> (bits == 6 ? 6 : 5));
      const int sum = ((code >> 2) & 15) + ((delta & 4) ? delta - 8 : delta);
      if (sum >= 0 && sum <= 31) {
         best = code;
         best_error = error;
      }
   }

   return best;
}

static inline void
pvr_etc2_pack_planar(uint8_t block[8], uint64_t r, uint64_t g, uint64_t b)
{
   const uint64_t bo2 = (b >> 3) & 3;
   const uint64_t overflow = bo2 + ((b >> 1) & 3) >= 4 ? 7ULL << 45 : 1ULL << 42;
   const uint64_t bits = util_cpu_to_be64(
      (r << 57) | ((g >> 6) << 56) | ((g & 63) << 49) | ((b >> 5) << 48) |
      overflow | (bo2 << 43) | ((b & 7) << 39) | ((r >> 1) << 34) |
      (2ULL << 32) | ((r & 1) << 32) | (g << 25) | (b << 19) |
      (r << 13) | (g << 6) | b);
   memcpy(block, &bits, sizeof(bits));
}

/* Individual mode picks the lowest sum of errors; opaque punchthrough uses
 * differential mode with zero deltas and picks the lowest maximum error.
 * Both compare the winner's maximum error against planar mode.
 */
static inline void
pvr_border_compressed_pack_etc2_rgb(uint8_t block[8], const uint8_t rgb[3],
                                    bool punchthrough, uint8_t alpha)
{
   if (punchthrough && alpha < 128) {
      /* Opaque bit clear, index 2 on every pixel. */
      const uint64_t bits = util_cpu_to_be64(UINT64_C(0xffff0000));
      memcpy(block, &bits, sizeof(bits));
      return;
   }

   int best_error = INT32_MAX, best_max = INT32_MAX, best_index = 0;
   uint8_t base[3] = { 0 };
   for (int index = 0; index < 4; index++) {
      const int modifier = pvr_etc2_modifier_table[index];
      int sum = 0, max = 0;
      uint8_t candidate[3];
      for (unsigned c = 0; c < 3; c++) {
         const int value = rgb[c] - modifier;
         const int code = punchthrough ? CLAMP((value * 31 + 127) / 255, 0, 31)
                                       : CLAMP((value + 8) / 17, 0, 15);
         const int decoded = pvr_etc_extend_to8(code, punchthrough ? 5 : 4);
         const int error = abs(CLAMP(decoded + modifier, 0, 255) - rgb[c]);
         candidate[c] = punchthrough ? code << 3 : (code << 4) | code;
         sum += error;
         max = MAX2(max, error);
      }
      const int error = punchthrough ? max : sum;
      if (error < best_error) {
         best_error = error;
         best_max = max;
         best_index = index;
         memcpy(base, candidate, sizeof(base));
      }
   }

   const int b = (rgb[2] * 63 + 127) / 255;
   const int g = pvr_etc2_planar_quantize(rgb[1], 7, b);
   const int r = pvr_etc2_planar_quantize(rgb[0], 6, g);
   if (abs(pvr_etc_extend_to8(r, 6) - rgb[0]) <= best_max &&
       abs(pvr_etc_extend_to8(g, 7) - rgb[1]) <= best_max &&
       abs(pvr_etc_extend_to8(b, 6) - rgb[2]) <= best_max) {
      pvr_etc2_pack_planar(block, r, g, b);
   } else {
      memcpy(block, base, sizeof(base));
      block[3] = punchthrough ? 2 : 0;
      block[4] = block[5] = best_index & 2 ? 0xff : 0;
      block[6] = block[7] = best_index & 1 ? 0xff : 0;
   }
}

/* Zero multiplier: base * 8 + offset + modifier. Check the two adjacent
 * bases, preferring the lower on ties, then the first table/index on ties.
 */
static inline int
pvr_border_compressed_pack_eac11(uint8_t block[8], int target, bool is_signed)
{
   const int value_min = is_signed ? -1023 : 0;
   const int value_max = is_signed ? 1023 : 2047;
   const int base_min = is_signed ? -127 : 0; /* -128 is reserved. */
   const int base_max = is_signed ? 127 : 255;
   const int offset = is_signed ? 0 : 4;
   int best_error = INT32_MAX, best_value = 0;
   uint64_t bits = 0;

   for (unsigned table = 0; table < 16; table++) {
      for (unsigned index = 0; index < 8; index++) {
         const int bias = offset + pvr_eac_modifier_table[table][index];
         const int n = target - bias;
         const int floor_base = (n - (n < 0 ? 7 : 0)) / 8;
         int base = CLAMP(floor_base, base_min, base_max);
         int value = CLAMP(base * 8 + bias, value_min, value_max);
         const int high = CLAMP(floor_base + 1, base_min, base_max);
         const int high_value = CLAMP(high * 8 + bias, value_min, value_max);
         if (abs(high_value - target) < abs(value - target)) {
            base = high;
            value = high_value;
         }
         /* Use the first base on the low saturation plateau. The high
          * plateau starts at ceil((value_max - bias) / 8), already tested.
          */
         if (value == value_min)
            base = base_min;

         const int error = abs(value - target);
         if (error < best_error) {
            best_error = error;
            best_value = value;
            bits = ((uint64_t)(uint8_t)base << 56) | ((uint64_t)table << 48) |
                   (index * UINT64_C(0x249249249249));
            if (!error)
               goto done;
         }
      }
   }

done:
   bits = util_cpu_to_be64(bits);
   memcpy(block, &bits, sizeof(bits));
   return best_value;
}

#endif /* PVR_BORDER_COMPRESSED_H */
