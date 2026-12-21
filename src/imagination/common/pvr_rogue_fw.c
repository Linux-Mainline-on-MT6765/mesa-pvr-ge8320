/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_rogue_fw.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "pvr_types.h"

#include "util/macros.h"

#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)

#include "csbgen/rogue/cr.h"
#include "csbgen/rogue/pds.h"
#include "csbgen/rogue/ppp.h"
#include "csbgen/rogue/vdm.h"

#define pvr_rogue_cmd_length(x) ROGUE_##x##_length
#define pvr_rogue_cmd_header(x) ROGUE_##x##_header
#define pvr_rogue_cmd_pack(x) ROGUE_##x##_pack

/* Vulkan-free version of pvr_csb_pack() for shared FW stream packing. */
#define pvr_rogue_csb_pack(_dst, cmd, name)                           \
   for (struct ROGUE_##cmd name = { pvr_rogue_cmd_header(cmd) },      \
                           *_loop_terminate = &name;                  \
        __builtin_expect(_loop_terminate != NULL, 1);                 \
        ({                                                            \
           STATIC_ASSERT(sizeof(*(_dst)) ==                           \
                         PVR_DW_TO_BYTES(pvr_rogue_cmd_length(cmd))); \
           pvr_rogue_cmd_pack(cmd)((_dst), &name);                    \
           _loop_terminate = NULL;                                    \
        }))

static void pvr_rogue_get_vdmctrl_pds_state_words(
   const struct pvr_rogue_pds_program_info *pds_program,
   enum ROGUE_VDMCTRL_USC_TARGET usc_target,
   uint8_t usc_unified_size,
   uint32_t *const state0_out,
   uint32_t *const state1_out)
{
   pvr_rogue_csb_pack (state0_out, VDMCTRL_PDS_STATE0, state) {
      /* Convert the data size from dwords to bytes. */
      const uint32_t pds_data_size = PVR_DW_TO_BYTES(pds_program->data_size);

      state.dm_target = ROGUE_VDMCTRL_DM_TARGET_VDM;
      state.usc_target = usc_target;
      state.usc_common_size = 0;
      state.usc_unified_size = usc_unified_size;
      state.pds_temp_size = 0;

      assert(pds_data_size % ROGUE_VDMCTRL_PDS_STATE0_PDS_DATA_SIZE_UNIT_SIZE ==
             0);
      state.pds_data_size =
         pds_data_size / ROGUE_VDMCTRL_PDS_STATE0_PDS_DATA_SIZE_UNIT_SIZE;
   };

   pvr_rogue_csb_pack (state1_out, VDMCTRL_PDS_STATE1, state) {
      state.pds_data_addr = PVR_DEV_ADDR(pds_program->data_addr);
      state.sd_type = ROGUE_VDMCTRL_SD_TYPE_PDS;
      state.sd_next_type = ROGUE_VDMCTRL_SD_TYPE_PDS;
   }
}

static void pvr_rogue_get_geom_state_stream_out_words(
   const struct pvr_rogue_pds_program_info *pds_program,
   uint32_t *const stream_out1_out,
   uint32_t *const stream_out2_out)
{
   pvr_rogue_csb_pack (stream_out1_out, TA_STATE_STREAM_OUT1, state) {
      /* Convert the data size from dwords to bytes. */
      const uint32_t pds_data_size = PVR_DW_TO_BYTES(pds_program->data_size);

      state.sync = true;

      assert(pds_data_size %
                ROGUE_TA_STATE_STREAM_OUT1_PDS_DATA_SIZE_UNIT_SIZE ==
             0);
      state.pds_data_size =
         pds_data_size / ROGUE_TA_STATE_STREAM_OUT1_PDS_DATA_SIZE_UNIT_SIZE;

      state.pds_temp_size = 0;
   }

   pvr_rogue_csb_pack (stream_out2_out, TA_STATE_STREAM_OUT2, state) {
      state.pds_data_addr = PVR_DEV_ADDR(pds_program->data_addr);
   }
}

void pvr_rogue_render_ctx_static_state_init(
   const struct pvr_rogue_render_ctx_static_state_params *params,
   struct pvr_rogue_render_ctx_static_state *static_state)
{
   uint64_t *q_dst;
   uint32_t *d_dst;

   q_dst = &static_state->vdm_ctx_state_base_addr;
   pvr_rogue_csb_pack (q_dst, CR_VDM_CONTEXT_STATE_BASE, base) {
      base.addr = params->vdm_ctx_state_base;
   }

   q_dst = &static_state->geom_ctx_state_base_addr;
   pvr_rogue_csb_pack (q_dst, CR_TA_CONTEXT_STATE_BASE, base) {
      base.addr = params->geom_ctx_state_base;
   }

   for (uint32_t i = 0; i < PVR_ROGUE_NUM_RENDER_CTX_PROGRAMS; i++) {
      const struct pvr_rogue_pds_program_info *store_pds =
         &params->programs[i].store_pds;
      const struct pvr_rogue_pds_program_info *resume_pds =
         &params->programs[i].resume_pds;
      const struct pvr_rogue_pds_program_info *store_pt =
         &params->programs[i].store_pt;
      const struct pvr_rogue_pds_program_info *resume_pt =
         &params->programs[i].resume_pt;
      const uint8_t usc_unified_size = params->programs[i].usc_unified_size;

      /* Context store state. */
      q_dst = &static_state->geom_state[i].vdm_ctx_store_task0;
      pvr_rogue_csb_pack (q_dst, CR_VDM_CONTEXT_STORE_TASK0, task0) {
         pvr_rogue_get_vdmctrl_pds_state_words(store_pds,
                                               ROGUE_VDMCTRL_USC_TARGET_ANY,
                                               usc_unified_size,
                                               &task0.pds_state0,
                                               &task0.pds_state1);
      }

      d_dst = &static_state->geom_state[i].vdm_ctx_store_task1;
      pvr_rogue_csb_pack (d_dst, CR_VDM_CONTEXT_STORE_TASK1, task1) {
         pvr_rogue_csb_pack (&task1.pds_state2, VDMCTRL_PDS_STATE2, state) {
            state.pds_code_addr = params->sr_code_addr;
         }
      }

      q_dst = &static_state->geom_state[i].vdm_ctx_store_task2;
      pvr_rogue_csb_pack (q_dst, CR_VDM_CONTEXT_STORE_TASK2, task2) {
         pvr_rogue_get_geom_state_stream_out_words(store_pt,
                                                   &task2.stream_out1,
                                                   &task2.stream_out2);
      }

      /* Context resume state. */
      q_dst = &static_state->geom_state[i].vdm_ctx_resume_task0;
      pvr_rogue_csb_pack (q_dst, CR_VDM_CONTEXT_RESUME_TASK0, task0) {
         pvr_rogue_get_vdmctrl_pds_state_words(resume_pds,
                                               ROGUE_VDMCTRL_USC_TARGET_ALL,
                                               usc_unified_size,
                                               &task0.pds_state0,
                                               &task0.pds_state1);
      }

      d_dst = &static_state->geom_state[i].vdm_ctx_resume_task1;
      pvr_rogue_csb_pack (d_dst, CR_VDM_CONTEXT_RESUME_TASK1, task1) {
         pvr_rogue_csb_pack (&task1.pds_state2, VDMCTRL_PDS_STATE2, state) {
            state.pds_code_addr = params->sr_code_addr;
         }
      }

      q_dst = &static_state->geom_state[i].vdm_ctx_resume_task2;
      pvr_rogue_csb_pack (q_dst, CR_VDM_CONTEXT_RESUME_TASK2, task2) {
         pvr_rogue_get_geom_state_stream_out_words(resume_pt,
                                                   &task2.stream_out1,
                                                   &task2.stream_out2);
      }
   }
}
