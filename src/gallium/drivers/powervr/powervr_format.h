/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_FORMAT_H
#define POWERVR_FORMAT_H

#include <stdbool.h>
#include <stdint.h>

#include "util/format/u_formats.h"
#include "util/macros.h"

#include "common/pvr_device_info.h"

struct pvr_format;

/* Gallium-side format lookup. It resolves the shared Rogue table plus the
 * ASTC 2D LDR formats that only this driver advertises.
 */
const struct pvr_format *powervr_rogue_format(enum pipe_format format);

uint32_t powervr_rogue_format_tex_format(enum pipe_format format);

/* True if the PBE can render to the format. */
bool powervr_format_is_renderable(enum pipe_format format);

/* PBE pack mode and accumulator format, with a channel-layout fallback for
 * plain formats the shared table does not list.
 */
uint32_t powervr_format_pbe_packmode(enum pipe_format format);
uint32_t powervr_format_pbe_accum_format(enum pipe_format format);

/* Canonical PCO fragment output format for a Gallium color buffer format. */
enum pipe_format powervr_fs_output_format(enum pipe_format format);

/* Size in bytes of the PBE accumulator for a format with nr_components
 * channels, or 0 when the format has no PBE representation.
 */
uint32_t powervr_pbe_accum_format_size(enum pipe_format format);

/* Number of 32-bit PBE output registers the format occupies.
 */
static inline uint32_t
powervr_pbe_accum_dwords(enum pipe_format format)
{
   uint32_t size = powervr_pbe_accum_format_size(format);

   return size ? DIV_ROUND_UP(size, 4) : 0;
}

/* PBE2 requires 64-bit and 128-bit source formats to start on an even
 * output register.
 */
static inline unsigned
powervr_pbe_output_align(const struct pvr_device_info *dev_info, unsigned dwords)
{
   return PVR_HAS_FEATURE(dev_info, pbe2_in_xe) && (dwords == 2 || dwords == 4)
             ? 2
             : 1;
}

#endif /* POWERVR_FORMAT_H */
