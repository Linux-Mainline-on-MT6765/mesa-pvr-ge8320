/*
 * Copyright © 2023 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

#include "pvr_rt_dataset.h"

#include "pvr_device.h"
#include "pvr_free_list.h"

static void pvr_rt_rgn_headers_data_fini(struct pvr_rt_dataset *rt_dataset)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(rt_dataset->rt_datas); i++)
      rt_dataset->rt_datas[i].rgn_headers_dev_addr = PVR_DEV_ADDR_INVALID;

   pvr_bo_free(rt_dataset->device, rt_dataset->rgn_headers_bo);
   rt_dataset->rgn_headers_bo = NULL;
}

void pvr_rt_mlist_data_fini(struct pvr_rt_dataset *rt_dataset)
{
   for (uint32_t i = 0; i < ARRAY_SIZE(rt_dataset->rt_datas); i++)
      rt_dataset->rt_datas[i].mlist_dev_addr = PVR_DEV_ADDR_INVALID;

   pvr_bo_free(rt_dataset->device, rt_dataset->mlist_bo);
   rt_dataset->mlist_bo = NULL;
}

void pvr_rt_mta_data_fini(struct pvr_rt_dataset *rt_dataset)
{
   if (rt_dataset->mta_bo == NULL)
      return;

   for (uint32_t i = 0; i < ARRAY_SIZE(rt_dataset->rt_datas); i++)
      rt_dataset->rt_datas[i].mta_dev_addr = PVR_DEV_ADDR_INVALID;

   pvr_bo_free(rt_dataset->device, rt_dataset->mta_bo);
   rt_dataset->mta_bo = NULL;
}

void pvr_rt_datas_fini(struct pvr_rt_dataset *rt_dataset)
{
   pvr_rt_rgn_headers_data_fini(rt_dataset);
   pvr_rt_mlist_data_fini(rt_dataset);
   pvr_rt_mta_data_fini(rt_dataset);
}

void pvr_rt_tpc_data_fini(struct pvr_rt_dataset *rt_dataset)
{
   pvr_bo_free(rt_dataset->device, rt_dataset->tpc_bo);
   rt_dataset->tpc_bo = NULL;
}

void pvr_rt_vheap_rtc_data_fini(struct pvr_rt_dataset *rt_dataset)
{
   rt_dataset->rtc_dev_addr = PVR_DEV_ADDR_INVALID;

   pvr_bo_free(rt_dataset->device, rt_dataset->vheap_rtc_bo);
   rt_dataset->vheap_rtc_bo = NULL;
}

void pvr_render_target_dataset_destroy(struct pvr_rt_dataset *rt_dataset)
{
   struct pvr_device *device = rt_dataset->device;

   device->ws->ops->render_target_dataset_destroy(rt_dataset->ws_rt_dataset);

   pvr_rt_datas_fini(rt_dataset);
   pvr_rt_tpc_data_fini(rt_dataset);
   pvr_rt_vheap_rtc_data_fini(rt_dataset);

   pvr_free_list_destroy(rt_dataset->local_free_list);

   vk_free(&device->vk.alloc, rt_dataset);
}

/* Admit either orientation and offscreen extents of no greater area.
 * Bound the aggregate area and the number of fixed per-dataset allocations.
 */
#define PVR_RT_MAX_PIXELS (1920u * 1200u)
#define PVR_RT_CACHE_MAX_PIXELS (4u * PVR_RT_MAX_PIXELS)

static bool pvr_rt_dataset_cache_eligible(struct pvr_device *device,
                                          uint32_t width,
                                          uint32_t height)
{
   return width && height &&
          (uint64_t)width * height <= PVR_RT_MAX_PIXELS &&
          !vk_device_is_lost_no_report(&device->vk);
}

/* The active prefix is ordered from oldest to newest. Remove a contiguous
 * range in one move; callers own the removed datasets after unlocking.
 */
static void pvr_rt_dataset_cache_remove(struct pvr_device *device,
                                        unsigned first,
                                        unsigned count,
                                        uint32_t pixels)
{
   assert(first + count <= device->retired_rt_count);
   struct pvr_rt_dataset **entries = device->retired_rt_datasets;
   device->retired_rt_count -= count;
   device->retired_rt_pixels -= pixels;
   memmove(entries + first, entries + first + count,
           (device->retired_rt_count - first) * sizeof(*entries));
   memset(entries + device->retired_rt_count, 0, count * sizeof(*entries));
}

/* The caller restricts reuse to one view, layer and sample; the only
 * remaining dataset creation inputs are the device and exact dimensions.
 */
struct pvr_rt_dataset *pvr_rt_dataset_cache_take(struct pvr_device *device,
                                                 uint32_t width,
                                                 uint32_t height)
{
   if (!pvr_rt_dataset_cache_eligible(device, width, height))
      return NULL;

   struct pvr_rt_dataset *ret = NULL;
   struct pvr_rt_dataset **entries = device->retired_rt_datasets;

   simple_mtx_lock(&device->rs_mtx);
   for (unsigned i = device->retired_rt_count; i-- > 0;) {
      struct pvr_rt_dataset *rt = entries[i];
      if (rt->width == width && rt->height == height) {
         pvr_rt_dataset_cache_remove(device, i, 1, width * height);
         ret = rt;
         break;
      }
   }
   if (device->rt_cache_stats_enabled) {
      if (ret)
         device->rt_cache_hits++;
      else
         device->rt_cache_misses++;
   }
   simple_mtx_unlock(&device->rs_mtx);
   return ret;
}

bool pvr_rt_dataset_cache_put(struct pvr_device *device,
                              struct pvr_rt_dataset *rt)
{
   assert(rt && rt->device == device && rt->samples == 1 && rt->layers == 1);
   /* Do not recycle unfinished geometry even if the CPU is done with it. */
   if (rt->need_frag ||
       !pvr_rt_dataset_cache_eligible(device, rt->width, rt->height))
      return false;

   struct pvr_rt_dataset **entries = device->retired_rt_datasets;
   struct pvr_rt_dataset *evicted[ARRAY_SIZE(device->retired_rt_datasets)];
   const uint32_t pixels = rt->width * rt->height;
   unsigned count = 0;
   uint32_t evicted_pixels = 0;

   simple_mtx_lock(&device->rs_mtx);
   const uint32_t total = device->retired_rt_pixels + pixels;
   while (device->retired_rt_count - count == ARRAY_SIZE(evicted) ||
          total - evicted_pixels > PVR_RT_CACHE_MAX_PIXELS) {
      struct pvr_rt_dataset *old = entries[count];
      evicted_pixels += old->width * old->height;
      evicted[count++] = old;
   }
   if (count) {
      pvr_rt_dataset_cache_remove(device, 0, count, evicted_pixels);
      if (device->rt_cache_stats_enabled)
         device->rt_cache_evictions += count;
   }
   entries[device->retired_rt_count++] = rt;
   device->retired_rt_pixels += pixels;
   simple_mtx_unlock(&device->rs_mtx);

   for (unsigned i = 0; i < count; i++)
      pvr_render_target_dataset_destroy(evicted[i]);
   return true;
}

void pvr_rt_dataset_cache_finish(struct pvr_device *device)
{
   for (unsigned i = 0; i < device->retired_rt_count; i++) {
      pvr_render_target_dataset_destroy(device->retired_rt_datasets[i]);
      device->retired_rt_datasets[i] = NULL;
   }
   device->retired_rt_count = 0;
   device->retired_rt_pixels = 0;
}
