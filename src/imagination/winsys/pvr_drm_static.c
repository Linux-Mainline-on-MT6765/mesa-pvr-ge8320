/*
 * Copyright © 2022 Imagination Technologies Ltd.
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

/* Fills the static data carveouts shared by the Vulkan and Gallium frontends.
 * This lives in the DRM backend so both APIs install identical firmware data
 * without depending on a Vulkan winsys.
 */

#include <stdint.h>

#include "drm-uapi/pvr_drm.h"
#include "pdsc/pdsc_static.h"
#include "pvr_device_info.h"
#include "pvr_drm.h"
#include "pvr_drm_private.h"
#include "pvr_ycbcr.h"
#include "util/macros.h"

int pvr_drm_static_memory_fill(struct pvr_drm *const drm,
                               const struct pvr_device_info *const dev_info)
{
   struct pvr_drm_vma *const general_vma =
      pvr_drm_static_vma(drm, DRM_PVR_HEAP_GENERAL);
   struct pvr_drm_vma *const pds_vma =
      pvr_drm_static_vma(drm, DRM_PVR_HEAP_PDS_CODE_DATA);
   struct pvr_drm_vma *const usc_vma =
      pvr_drm_static_vma(drm, DRM_PVR_HEAP_USC_CODE);
   struct pvr_drm_bo *const general_bo = pvr_drm_vma_bo(general_vma);
   struct pvr_drm_bo *const pds_bo = pvr_drm_vma_bo(pds_vma);
   struct pvr_drm_bo *const usc_bo = pvr_drm_vma_bo(usc_vma);
   const struct pvr_drm_static_data_offsets *const pds_offsets =
      pvr_drm_heap_static_data(pvr_drm_vma_heap(pds_vma));
   const struct pvr_drm_static_data_offsets *const usc_offsets =
      pvr_drm_heap_static_data(pvr_drm_vma_heap(usc_vma));
   void *general_map, *pds_map, *usc_map;
   int ret;

   ret = pvr_drm_bo_map(general_bo, NULL, &general_map);
   if (ret)
      return ret;

   ret = pvr_drm_bo_map(pds_bo, NULL, &pds_map);
   if (ret)
      goto err_unmap_general;

   ret = pvr_drm_bo_map(usc_bo, NULL, &usc_map);
   if (ret)
      goto err_unmap_pds;

   pvr_pdsc_static_vdm_sync(pds_map, pds_offsets->vdm_sync,
                            usc_map, usc_offsets->vdm_sync);

   pvr_pdsc_static_pixel_event(pds_map, pds_offsets->eot);

   pvr_setup_static_yuv_csc_table(
      general_map,
      pvr_drm_heap_static_data(pvr_drm_vma_heap(general_vma))->yuv_csc,
      PVR_HAS_FEATURE(dev_info, tpu_yuv_csc_13bit));

   pvr_drm_bo_unmap(usc_bo, false);
   pvr_drm_bo_unmap(pds_bo, false);
   pvr_drm_bo_unmap(general_bo, false);

   return 0;

err_unmap_pds:
   pvr_drm_bo_unmap(pds_bo, false);

err_unmap_general:
   pvr_drm_bo_unmap(general_bo, false);

   return ret;
}
