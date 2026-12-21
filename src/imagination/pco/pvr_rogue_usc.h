/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/* Alloc-free USC shader generation shared by the Vulkan and Gallium
 * frontends. The emitted binary is owned by the returned shader object.
 */

#ifndef PVR_ROGUE_USC_H
#define PVR_ROGUE_USC_H

#include <stdbool.h>
#include <stdint.h>

typedef struct _pco_ctx pco_ctx;
typedef struct _pco_shader pco_shader;

struct pvr_rogue_usc_binary {
   /* Owner of the binary and metadata. Free with ralloc_free(shader). */
   pco_shader *shader;

   const uint32_t *code;
   unsigned code_size_B;

   unsigned temps;
   unsigned entry_offset;
   unsigned coeffs;
   unsigned shareds;
   bool dual_phase;
};

/* Single-color end-of-tile program emitting the given PBE state words. */
bool pvr_rogue_uscgen_eot(pco_ctx *ctx,
                         uint32_t state0,
                         uint32_t state1,
                         struct pvr_rogue_usc_binary *binary_out);

/* Full-target background clear program. The packed color is loaded from
 * shared register zero and stored to output register zero.
 */
bool pvr_rogue_uscgen_background_clear(pco_ctx *ctx,
                                      struct pvr_rogue_usc_binary *binary_out);

#endif /* PVR_ROGUE_USC_H */
