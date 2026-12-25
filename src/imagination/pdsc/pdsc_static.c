/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pdsc_static.h"

#include <string.h>

#include "util/ralloc.h"

#include "pco/pco_data.h"
#include "pco_uscgen_programs.h"
#include "pdsc/pdsc.h"
#include "pdsc/pdsc_isa_pack.h"
#include "pdsc/pdsc_precomp_programs.h"
#include "pdsc/programs/pdsc_kick_usc.h"

/* Static programs run for every fragment, so use the per-instance sample
 * rate like the Vulkan static setup did.
 */
#define PVR_STATIC_DOUTU_SAMPLE_RATE PDSC_DOUTU_SAMPLE_RATE_INSTANCE

void pvr_pdsc_static_vdm_sync(uint8_t *const pds_map,
                             uint64_t pds_offset,
                             uint8_t *const usc_map,
                             uint64_t usc_offset)
{
   /* Passing NULL features avoids a circular dependency on the device. */
   pdsc_program *program = pdsc_precomp_kick_usc_variant(NULL, 0);
   const pco_precomp_data *precomp =
      (const pco_precomp_data *)pco_usclib_common[VS_NOP_COMMON];
   struct pdsc_doutu_src0 doutu = {
      .exe_off = usc_offset,
      .temps = precomp->temps,
      .sample_rate = PVR_STATIC_DOUTU_SAMPLE_RATE,
   };
   void *patch_addr;

   memcpy(usc_map + usc_offset,
          precomp->binary,
          precomp->size_dwords * sizeof(uint32_t));

   patch_addr = pdsc_program_write_linked(program, pds_map + pds_offset, 32);
   pdsc_patch_kick_usc(program, &doutu, patch_addr);
   ralloc_free(program);
}

void pvr_pdsc_static_pixel_event(uint8_t *const pds_map, uint64_t pds_offset)
{
   pdsc_program *program = pdsc_precomp_pixel_event_eor_variant(NULL, 0);

   memcpy(pds_map + pds_offset,
          pdsc_program_code(program),
          pdsc_program_code_size(program));
   ralloc_free(program);
}
