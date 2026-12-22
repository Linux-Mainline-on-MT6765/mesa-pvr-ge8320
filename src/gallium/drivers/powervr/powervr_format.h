/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_FORMAT_H
#define POWERVR_FORMAT_H

#include <stdint.h>

#include "util/format/u_formats.h"

struct pvr_format;

/* Gallium-side format lookup. It resolves the shared Rogue table plus the
 * ASTC 2D LDR formats that only this driver advertises.
 */
const struct pvr_format *powervr_rogue_format(enum pipe_format format);

uint32_t powervr_rogue_format_tex_format(enum pipe_format format);

#endif /* POWERVR_FORMAT_H */
