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

#ifndef PVR_COMMON_BORDER_H
#define PVR_COMMON_BORDER_H

#include <stdbool.h>
#include <stdint.h>

#include "pvr_device_info.h"
#include "util/format/u_formats.h"

/* TPU border colour palette: 64 entries of 4096 bytes. Entry 0..5 are the
 * built-in transparent black / opaque black / opaque white (float and integer)
 * entries, the rest are available to the driver.
 */
#define PVR_BORDER_COLOR_TABLE_NR_ENTRIES 64
#define PVR_BORDER_COLOR_TABLE_NR_BUILTIN_ENTRIES 6
#define PVR_BORDER_COLOR_TABLE_ENTRY_SIZE 4096

struct pvr_border_tex_format_desc {
   enum pipe_format pipe_format_int;
   enum pipe_format pipe_format_float;
};

/* Pack a complete border colour palette entry for every supported TEXFORMAT.
 *
 * @param entry           4096-byte destination entry.
 * @param color_format    Format the application colour is expressed in.
 * @param color           Border colour, RGBA ordered.
 * @param is_int          Integer rather than float colour.
 * @param srgb            The sampled image is an sRGB format; encode RGB.
 * @param is_color        The image is a color format (not depth/stencil).
 * @param dev_info        Device description.
 */
void pvr_border_pack_entry(uint8_t *entry,
                           enum pipe_format color_format,
                           const union pipe_color_union *color,
                           bool is_int,
                           bool srgb,
                           bool is_color,
                           const struct pvr_device_info *dev_info);

/* Pack a single value for one TEXFORMAT slot. */
void pvr_border_pack_value(uint8_t dst[16],
                           uint32_t tex_format,
                           const union pipe_color_union *color,
                           bool is_int,
                           const struct pvr_device_info *dev_info);

bool pvr_border_tex_format_supported(uint32_t tex_format);

/* The format hardware uses to store a border colour of the given TEXFORMAT. */
const struct pvr_border_tex_format_desc *
pvr_border_tex_format_desc(uint32_t tex_format);

/* Swizzle a border colour so that sampling with tex_format returns the color
 * the application supplied.
 */
void pvr_border_swizzle_to_tex_format(union pipe_color_union *color,
                                      enum pipe_format color_format,
                                      const struct pvr_border_tex_format_desc *tex_fmt_desc,
                                      bool is_int);

#endif /* PVR_COMMON_BORDER_H */
