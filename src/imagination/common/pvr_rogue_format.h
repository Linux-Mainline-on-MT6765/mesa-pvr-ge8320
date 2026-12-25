/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PVR_ROGUE_FORMAT_H
#define PVR_ROGUE_FORMAT_H

#include <stdbool.h>
#include <stdint.h>

#include "pvr_device_info.h"

#include "util/format/u_formats.h"
#include "util/macros.h"

/* Format binding capabilities, shared by the Vulkan and Gallium frontends. */
#define PVR_BIND_VERTEX_BUFFER BITFIELD_BIT(0)
#define PVR_BIND_SAMPLER_VIEW BITFIELD_BIT(1)
#define PVR_BIND_RENDER_TARGET BITFIELD_BIT(2)
#define PVR_BIND_DEPTH_STENCIL BITFIELD_BIT(3)
#define PVR_BIND_STORAGE_IMAGE BITFIELD_BIT(4)

/* PBE accumulation format. This is the format the PBE works on internally. */
enum pvr_pbe_accum_format {
   PVR_PBE_ACCUM_FORMAT_INVALID = 0, /* Explicitly treat 0 as invalid. */
   PVR_PBE_ACCUM_FORMAT_U8,
   PVR_PBE_ACCUM_FORMAT_S8,
   PVR_PBE_ACCUM_FORMAT_U16,
   PVR_PBE_ACCUM_FORMAT_S16,
   PVR_PBE_ACCUM_FORMAT_F16,
   PVR_PBE_ACCUM_FORMAT_F32,
   PVR_PBE_ACCUM_FORMAT_UINT8,
   PVR_PBE_ACCUM_FORMAT_UINT16,
   PVR_PBE_ACCUM_FORMAT_UINT32,
   PVR_PBE_ACCUM_FORMAT_SINT8,
   PVR_PBE_ACCUM_FORMAT_SINT16,
   PVR_PBE_ACCUM_FORMAT_SINT32,
   /* Formats with medp shader output precision. */
   PVR_PBE_ACCUM_FORMAT_UINT32_MEDP,
   PVR_PBE_ACCUM_FORMAT_SINT32_MEDP,
   PVR_PBE_ACCUM_FORMAT_U1010102,
   PVR_PBE_ACCUM_FORMAT_U24,
};

struct pvr_format {
   uint32_t tex_format;
   uint32_t depth_tex_format;
   uint32_t stencil_tex_format;
   uint32_t bind;
};

struct pvr_format_table {
   const struct pvr_format *formats;
   unsigned count;
};

struct pvr_format_table pvr_rogue_format_table(void);

const struct pvr_format *pvr_rogue_format(enum pipe_format format);

uint32_t pvr_rogue_format_tex_format(enum pipe_format format);
uint32_t pvr_rogue_format_pbe_packmode(enum pipe_format format);
uint32_t pvr_rogue_format_pbe_accum_format(enum pipe_format format);
bool pvr_rogue_pbe_format_is_downscalable(const struct pvr_device_info *dev_info,
                                          enum pipe_format format);

#endif /* PVR_ROGUE_FORMAT_H */
