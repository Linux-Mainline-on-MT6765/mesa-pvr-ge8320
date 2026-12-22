/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_job.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xf86drm.h>

#include "drm-uapi/pvr_drm.h"

#include "util/log.h"
#include "util/macros.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"

#include "common/pvr_device_info.h"
#include "common/pvr_rogue_fw.h"
#include "hwdef/rogue_hw_defs.h"
#include "hwdef/rogue_hw_utils.h"
#include "pdsc/pdsc.h"
#include "pdsc/pdsc_internal.h"
#include "pdsc/pdsc_isa.h"
#include "pdsc/pdsc_isa_pack.h"
#include "pdsc/pdsc_precomp_programs.h"
#include "pdsc/programs/pdsc_compute.h"
#include "pdsc/programs/pdsc_descriptor.h"

#define __pvr_address_type pvr_dev_addr_t
#define __pvr_get_address(pvr_dev_addr) (pvr_dev_addr).addr
#define __pvr_make_address(addr_u64) PVR_DEV_ADDR(addr_u64)
#include "csbgen/rogue/vdm.h"
#include "csbgen/rogue/cdm.h"
#include "csbgen/rogue/cr.h"
#include "csbgen/rogue/kmd_stream.h"
#include "csbgen/rogue/lls.h"
#include "pdsc/programs/pdsc_fence.h"
#include "pdsc/programs/pdsc_pt.h"
#include "pco/pco_data.h"
#include "pco_uscgen_programs.h"
#include "pds/pvr_pds.h"
#include "winsys/pvr_drm.h"

#include "powervr_batch.h"
#include "powervr_context.h"
#include "powervr_draw.h"
#include "powervr_resource.h"
#include "powervr_sampler.h"
#include "powervr_screen.h"
#include "powervr_shader.h"

#define POWERVR_VDM_CALLSTACK_SIZE 8
#define POWERVR_VDM_STATE_SIZE 92
#define POWERVR_GEOM_STATE_SIZE 484
#define POWERVR_CONTEXT_ALIGNMENT 64

static bool
powervr_bo_vma_create(struct powervr_screen *screen,
                      uint64_t size,
                      uint64_t alignment,
                      uint64_t flags,
                      bool cpu_map,
                      struct pvr_drm_bo **bo_out,
                      struct pvr_drm_vma **vma_out,
                      void **map_out,
                      pvr_dev_addr_t *dev_addr_out)
{
   struct pvr_drm_heap *heap =
      pvr_drm_heap(screen->drm, DRM_PVR_HEAP_GENERAL);
   int ret;

   ret = pvr_drm_bo_create(screen->drm, size, alignment, flags, bo_out);
   if (ret)
      return false;

   ret = pvr_drm_vma_alloc(heap, size, alignment, vma_out);
   if (ret)
      goto err_bo;

   ret = pvr_drm_vma_map(*vma_out, *bo_out, 0, size, dev_addr_out);
   if (ret)
      goto err_vma;

   if (cpu_map) {
      void *map;

      ret = pvr_drm_bo_map(*bo_out, NULL, &map);
      if (ret)
         goto err_unmap;

      if (map_out)
         *map_out = map;
   }

   return true;

err_unmap:
   pvr_drm_vma_unmap(*vma_out);

err_vma:
   pvr_drm_vma_free(*vma_out);

err_bo:
   pvr_drm_bo_unref(*bo_out);

   return false;
}

static void
powervr_bo_vma_destroy(struct pvr_drm_bo *bo,
                      struct pvr_drm_vma *vma,
                      bool mapped)
{
   if (mapped)
      pvr_drm_bo_unmap(bo, false);

   pvr_drm_vma_unmap(vma);
   pvr_drm_vma_free(vma);
   pvr_drm_bo_unref(bo);
}

static bool
powervr_job_programs_init(struct powervr_screen *screen,
                          struct powervr_job_programs *programs,
                          pdsc_program *sr_store,
                          pdsc_program *sr_load,
                          uint32_t sr_code_offset,
                          uint32_t sr_usc_store_offset,
                          uint32_t sr_usc_load_offset,
                          uint32_t sr_store_temps,
                          uint32_t sr_load_temps)
{
   const uint32_t sr_state_size =
      POWERVR_SR_STATE_SIZE + POWERVR_SR_RESERVE_SIZE;
   pvr_dev_addr_t sr_addr, pt_addr;
   struct powervr_pds_upload pds;
   pdsc_program *pt_program;
   uint32_t *data;

   if (!powervr_bo_vma_create(screen,
                              sr_state_size,
                              64,
                              DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                              true,
                              &programs->sr_state_bo,
                              &programs->sr_state_vma,
                              (void **)&data,
                              &sr_addr))
      return false;

   memset(data, 0, sr_state_size);

   if (!powervr_bo_vma_create(screen,
                              POWERVR_PT_STATE_SIZE,
                              16,
                              DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                              true,
                              &programs->pt_state_bo,
                              &programs->pt_state_vma,
                              (void **)&data,
                              &pt_addr))
      goto err_sr;

   memset(data, 0, POWERVR_PT_STATE_SIZE);

   programs->usc_unified_size =
      DIV_ROUND_UP(64, ROGUE_VDMCTRL_PDS_STATE0_USC_UNIFIED_SIZE_UNIT_SIZE);

   /* Store program. */
   if (!powervr_pool_upload_pds(&screen->pds_pool,
                           sr_store,
                           0,
                           pdsc_program_data(sr_store),
                           pdsc_program_data_size(sr_store),
                           &pds))
      goto err_pt;

   programs->sr_store_pds = pds;
   pdsc_patch_shared_storing(
      sr_store,
      &(struct pdsc_shared_storing_arguments){
         .values = { sr_addr.addr, sr_addr.addr + POWERVR_SR_RESERVE_SIZE },
         .temps = sr_store_temps,
         .addr = sr_usc_store_offset,
      },
      pds.map);

   if (!powervr_pool_upload_pds(&screen->pds_pool,
                           sr_load,
                           0,
                           pdsc_program_data(sr_load),
                           pdsc_program_data_size(sr_load),
                           &pds))
      goto err_sr_store;

   programs->sr_load_pds = pds;
   pdsc_patch_shared_storing(
      sr_load,
      &(struct pdsc_shared_storing_arguments){
         .values = { sr_addr.addr, sr_addr.addr + POWERVR_SR_RESERVE_SIZE },
         .temps = sr_load_temps,
         .addr = sr_usc_load_offset,
      },
      pds.map);

   /* PT store. */
   pt_program = pdsc_precomp_pt_store_variant(NULL, 0);
   if (!powervr_pool_upload_pds(&screen->pds_pool,
                           pt_program,
                           0,
                           pdsc_program_data(pt_program),
                           pdsc_program_data_size(pt_program),
                           &pds)) {
      ralloc_free(pt_program);
      goto err_sr_load;
   }

   programs->pt_store_pds = pds;
   pdsc_patch_pt_store(
      pt_program,
      &(struct pdsc_pt_arguments){
         .buffer_addr = pt_addr.addr,
         .buffer_count = POWERVR_PT_STATE_SIZE,
      },
      pds.map);
   ralloc_free(pt_program);

   /* PT load. */
   pt_program = pdsc_precomp_pt_load_variant(NULL, 0);
   if (!powervr_pool_upload_pds(&screen->pds_pool,
                           pt_program,
                           0,
                           pdsc_program_data(pt_program),
                           pdsc_program_data_size(pt_program),
                           &pds)) {
      ralloc_free(pt_program);
      goto err_pt_store;
   }

   programs->pt_load_pds = pds;
   pdsc_patch_pt_load(
      pt_program,
      &(struct pdsc_pt_arguments){
         .buffer_addr = pt_addr.addr,
         .buffer_count = POWERVR_PT_STATE_SIZE,
      },
      pds.map);
   ralloc_free(pt_program);

   return true;

err_pt_store:
   powervr_pool_alloc_unref(&programs->pt_store_pds.alloc);

err_sr_load:
   powervr_pool_alloc_unref(&programs->sr_load_pds.alloc);

err_sr_store:
   powervr_pool_alloc_unref(&programs->sr_store_pds.alloc);

err_pt:
   powervr_bo_vma_destroy(programs->pt_state_bo, programs->pt_state_vma, true);

err_sr:
   powervr_bo_vma_destroy(programs->sr_state_bo, programs->sr_state_vma, true);

   return false;
}

bool powervr_job_ctx_init(struct powervr_screen *screen,
                          struct powervr_job_ctx *job)
{
   const struct pvr_device_info *dev_info = pvr_drm_info(screen->drm);
   struct pvr_drm_ctx_desc desc;
   struct powervr_job_programs *programs;
   struct pvr_rogue_render_ctx_static_state static_state;
   struct pvr_rogue_render_ctx_static_state_params params = { 0 };
   pdsc_program *shared_storing;
   struct powervr_pds_upload sr_code;
   struct powervr_pool_alloc sr_store_usc, sr_load_usc;
   uint32_t sr_code_offset, sr_store_off, sr_load_off;
   uint8_t static_state_stream[192];
   const pco_precomp_data *precomp;
   pvr_dev_addr_t addr;
   int ret;

   memset(job, 0, sizeof(*job));
   job->engine = POWERVR_JOB_RENDER;

   if (!powervr_bo_vma_create(screen,
                              POWERVR_VDM_CALLSTACK_SIZE,
                              POWERVR_CONTEXT_ALIGNMENT,
                              DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                              false,
                              &job->callstack_bo,
                              &job->callstack_vma,
                              NULL,
                              &addr))
      return false;

   if (!powervr_bo_vma_create(screen,
                              POWERVR_VDM_STATE_SIZE,
                              16,
                              DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                              true,
                              &job->vdm_state_bo,
                              &job->vdm_state_vma,
                              NULL,
                              NULL))
      goto err_callstack;

   if (!powervr_bo_vma_create(screen,
                              POWERVR_GEOM_STATE_SIZE,
                              16,
                              DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                              true,
                              &job->geom_state_bo,
                              &job->geom_state_vma,
                              NULL,
                              NULL))
      goto err_vdm;

   {
      void *border_map;

      if (!powervr_bo_vma_create(screen,
                                 POWERVR_BORDER_TABLE_SIZE,
                                 64,
                                 DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
                                 true,
                                 &job->border_bo,
                                 &job->border_vma,
                                 &border_map,
                                 &addr))
         goto err_geom;

      job->border_map = border_map;
      powervr_border_table_init(job, pvr_drm_info(screen->drm), addr);
   }

   /* Shared storing PDS code, referenced by the static context state. */
   shared_storing = pdsc_precomp_shared_storing_variant(NULL, 0);
   if (!powervr_pool_upload_pds(&screen->pds_pool,
                           shared_storing,
                           64,
                           NULL,
                           0,
                           &sr_code)) {
      ralloc_free(shared_storing);
      goto err_border;
   }

   sr_code_offset = sr_code.code_offset;

   const pvr_dev_addr_t usc_base =
      pvr_drm_heap_base_addr(pvr_drm_heap(screen->drm, DRM_PVR_HEAP_USC_CODE));

   precomp = (const pco_precomp_data *)pco_usclib_common[CS_STORE_SR_1024_COMMON];
   if (!powervr_pool_upload_usc(&screen->usc_pool,
                                precomp->binary,
                                precomp->size_dwords * sizeof(uint32_t),
                                &sr_store_usc))
      goto err_sr_code;
   sr_store_off = sr_store_usc.dev_addr.addr - usc_base.addr;

   precomp = (const pco_precomp_data *)pco_usclib_common[CS_LOAD_SR_256_COMMON];
   if (!powervr_pool_upload_usc(&screen->usc_pool,
                                precomp->binary,
                                precomp->size_dwords * sizeof(uint32_t),
                                &sr_load_usc))
      goto err_sr_store_usc;
   sr_load_off = sr_load_usc.dev_addr.addr - usc_base.addr;

   for (unsigned i = 0; i < ARRAY_SIZE(job->programs); i++) {
      programs = &job->programs[i];

      precomp = (const pco_precomp_data *)pco_usclib_common[CS_STORE_SR_1024_COMMON];
      pdsc_program *sr_program = pdsc_precomp_shared_storing_variant(NULL, 0);
      if (!powervr_job_programs_init(screen,
                                     programs,
                                     sr_program,
                                     sr_program,
                                     sr_code_offset,
                                     sr_store_off,
                                     sr_load_off,
                                     precomp->temps,
                                     ((const pco_precomp_data *)
                                         pco_usclib_common[CS_LOAD_SR_256_COMMON])
                                        ->temps)) {
         ralloc_free(sr_program);
         goto err_sr_load_usc;
      }
      ralloc_free(sr_program);

      params.programs[i].store_pds = (struct pvr_rogue_pds_program_info){
         .data_size = programs->sr_store_pds.data_size,
         .data_addr = programs->sr_store_pds.data_offset,
      };
      params.programs[i].resume_pds = (struct pvr_rogue_pds_program_info){
         .data_size = programs->sr_load_pds.data_size,
         .data_addr = programs->sr_load_pds.data_offset,
      };
      params.programs[i].store_pt = (struct pvr_rogue_pds_program_info){
         .data_size = programs->pt_store_pds.data_size,
         .data_addr = programs->pt_store_pds.data_offset,
      };
      params.programs[i].resume_pt = (struct pvr_rogue_pds_program_info){
         .data_size = programs->pt_load_pds.data_size,
         .data_addr = programs->pt_load_pds.data_offset,
      };
      params.programs[i].usc_unified_size = programs->usc_unified_size;
   }

   params.vdm_ctx_state_base = pvr_drm_vma_addr(job->vdm_state_vma);
   params.geom_ctx_state_base = pvr_drm_vma_addr(job->geom_state_vma);
   params.sr_code_addr = PVR_DEV_ADDR(sr_code_offset);

   pvr_rogue_render_ctx_static_state_init(&params, &static_state);

   /* Serialize the 192-byte static context state stream: header length,
    * the VDM/geometry state bases, an unused resume address and two geometry
    * groups of ten u64 words each.
    */
   {
      uint64_t *stream = (uint64_t *)static_state_stream;

      memset(stream, 0, sizeof(static_state_stream));
      stream[0] = sizeof(static_state_stream);
      stream[1] = static_state.vdm_ctx_state_base_addr;
      stream[2] = 0;
      stream[3] = static_state.geom_ctx_state_base_addr;

      for (uint32_t i = 0; i < ARRAY_SIZE(static_state.geom_state); i++) {
         uint64_t *group = &stream[4 + i * 10];

         group[0] = static_state.geom_state[i].vdm_ctx_store_task0;
         group[1] = static_state.geom_state[i].vdm_ctx_store_task1;
         group[2] = static_state.geom_state[i].vdm_ctx_store_task2;
         /* store_task{3,4} unused. */
         group[5] = static_state.geom_state[i].vdm_ctx_resume_task0;
         group[6] = static_state.geom_state[i].vdm_ctx_resume_task1;
         group[7] = static_state.geom_state[i].vdm_ctx_resume_task2;
      }
   }

   desc = (struct pvr_drm_ctx_desc){
      .type = DRM_PVR_CTX_TYPE_RENDER,
      .priority = DRM_PVR_CTX_PRIORITY_NORMAL,
      .static_state = static_state_stream,
      .static_state_len = sizeof(static_state_stream),
      .callstack = pvr_drm_vma_addr(job->callstack_vma),
   };

   ret = pvr_drm_ctx_create(screen->drm, &desc, &job->ctx);
   if (ret)
      goto err_programs;

   /* The context state and the shared-storing PDS programs reference these
    * allocations for their whole lifetime; hand them to the job so fini can
    * release them.
    */
   job->sr_code = sr_code.alloc;
   job->sr_store_usc = sr_store_usc;
   job->sr_load_usc = sr_load_usc;

   (void)dev_info;

   return true;

err_programs:
   for (unsigned i = 0; i < ARRAY_SIZE(job->programs); i++) {
      if (!job->programs[i].sr_state_bo)
         break;
      powervr_pool_alloc_unref(&job->programs[i].pt_load_pds.alloc);
      powervr_pool_alloc_unref(&job->programs[i].pt_store_pds.alloc);
      powervr_pool_alloc_unref(&job->programs[i].sr_load_pds.alloc);
      powervr_pool_alloc_unref(&job->programs[i].sr_store_pds.alloc);
      powervr_bo_vma_destroy(job->programs[i].pt_state_bo,
                             job->programs[i].pt_state_vma,
                             true);
      powervr_bo_vma_destroy(job->programs[i].sr_state_bo,
                             job->programs[i].sr_state_vma,
                             true);
   }

err_sr_load_usc:
   powervr_pool_alloc_unref(&sr_load_usc);

err_sr_store_usc:
   powervr_pool_alloc_unref(&sr_store_usc);

err_sr_code:
   powervr_pool_alloc_unref(&sr_code.alloc);

err_border:
   powervr_bo_vma_destroy(job->border_bo, job->border_vma, true);

err_geom:
   powervr_bo_vma_destroy(job->geom_state_bo, job->geom_state_vma, true);

err_vdm:
   powervr_bo_vma_destroy(job->vdm_state_bo, job->vdm_state_vma, true);

err_callstack:
   powervr_bo_vma_destroy(job->callstack_bo, job->callstack_vma, false);

   return false;
}

void powervr_job_ctx_fini(struct powervr_job_ctx *job)
{
   if (job->ctx)
      pvr_drm_ctx_destroy(job->ctx);

   for (unsigned i = 0; i < ARRAY_SIZE(job->programs); i++) {
      struct powervr_job_programs *programs = &job->programs[i];

      if (!programs->sr_state_bo)
         continue;

      powervr_pool_alloc_unref(&programs->pt_load_pds.alloc);
      powervr_pool_alloc_unref(&programs->pt_store_pds.alloc);
      powervr_pool_alloc_unref(&programs->sr_load_pds.alloc);
      powervr_pool_alloc_unref(&programs->sr_store_pds.alloc);

      powervr_bo_vma_destroy(programs->pt_state_bo,
                             programs->pt_state_vma, true);
      powervr_bo_vma_destroy(programs->sr_state_bo,
                             programs->sr_state_vma, true);
   }

   if (job->sr_load_usc.block)
      powervr_pool_alloc_unref(&job->sr_load_usc);
   if (job->sr_store_usc.block)
      powervr_pool_alloc_unref(&job->sr_store_usc);
   if (job->sr_code.block)
      powervr_pool_alloc_unref(&job->sr_code);

   powervr_bo_vma_destroy(job->border_bo, job->border_vma, true);
   powervr_bo_vma_destroy(job->geom_state_bo, job->geom_state_vma, true);
   powervr_bo_vma_destroy(job->vdm_state_bo, job->vdm_state_vma, true);
   powervr_bo_vma_destroy(job->callstack_bo, job->callstack_vma, false);
}
