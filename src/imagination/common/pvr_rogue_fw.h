/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/* This file is based on rgx_fwif_shared.h and rgx_fwif_client.h. It contains
 * information about the firmware that is needed by the driver.
 */

#ifndef PVR_ROGUE_FW_H
#define PVR_ROGUE_FW_H

#include <stdint.h>

#include "pvr_types.h"

/* FIXME: This will change based on the firmware configuration, which will vary
 * depending on the BVNC and firmware version. The powervr KM driver allows this
 * information to be queried, but the pvrsrvkm KM driver doesn't. This
 * information should really be queried from the winsys.
 */
/* Indicates the number of Render Target Datas in a Render Target Dataset. */
#define ROGUE_NUM_RTDATAS 2U

/* Number of shader state buffers backing a render context switch. */
#define PVR_ROGUE_NUM_RENDER_CTX_PROGRAMS 2U

/* Static state for a render context, packed once at context creation. */
struct pvr_rogue_render_ctx_static_state {
   uint64_t vdm_ctx_state_base_addr;
   uint64_t geom_ctx_state_base_addr;

   struct {
      uint64_t vdm_ctx_store_task0;
      uint32_t vdm_ctx_store_task1;
      uint64_t vdm_ctx_store_task2;

      uint64_t vdm_ctx_resume_task0;
      uint32_t vdm_ctx_resume_task1;
      uint64_t vdm_ctx_resume_task2;
   } geom_state[PVR_ROGUE_NUM_RENDER_CTX_PROGRAMS];
};

/* A PDS program as consumed by the static context state: size in dwords and
 * device address of its data section. */
struct pvr_rogue_pds_program_info {
   uint32_t data_size;
   uint32_t data_addr;
};

struct pvr_rogue_render_ctx_static_state_params {
   pvr_dev_addr_t vdm_ctx_state_base;
   pvr_dev_addr_t geom_ctx_state_base;
   pvr_dev_addr_t sr_code_addr;

   struct {
      struct pvr_rogue_pds_program_info store_pds;
      struct pvr_rogue_pds_program_info resume_pds;
      struct pvr_rogue_pds_program_info store_pt;
      struct pvr_rogue_pds_program_info resume_pt;
      uint8_t usc_unified_size;
   } programs[PVR_ROGUE_NUM_RENDER_CTX_PROGRAMS];
};

void pvr_rogue_render_ctx_static_state_init(
   const struct pvr_rogue_render_ctx_static_state_params *params,
   struct pvr_rogue_render_ctx_static_state *static_state);

#endif /* PVR_ROGUE_FW_H */
