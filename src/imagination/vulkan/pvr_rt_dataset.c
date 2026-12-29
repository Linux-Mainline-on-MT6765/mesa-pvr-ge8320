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

struct pvr_rt_dataset *pvr_rt_dataset_pool_get(struct pvr_device *device,
                                               uint32_t width,
                                               uint32_t height,
                                               uint32_t samples,
                                               uint32_t layers)
{
   struct pvr_rt_dataset *found = NULL;

   simple_mtx_lock(&device->rt_dataset_pool_mtx);
   list_for_each_entry (struct pvr_rt_dataset,
                        entry,
                        &device->rt_dataset_pool,
                        link) {
      if (entry->width == width && entry->height == height &&
          entry->samples == samples && entry->layers == layers) {
         list_delinit(&entry->link);
         device->rt_dataset_pool_count--;
         found = entry;
         break;
      }
   }
   simple_mtx_unlock(&device->rt_dataset_pool_mtx);

   if (found) {
      found->need_frag = false;
      found->rt_data_idx = 0;
   }

   return found;
}

void pvr_rt_dataset_pool_put(struct pvr_rt_dataset *rt_dataset)
{
   struct pvr_device *device = rt_dataset->device;
   struct pvr_rt_dataset *evict = NULL;

   /* Reset mutable per-render state before returning to the idle pool. */
   rt_dataset->need_frag = false;
   rt_dataset->rt_data_idx = 0;

   simple_mtx_lock(&device->rt_dataset_pool_mtx);
   list_add(&rt_dataset->link, &device->rt_dataset_pool);
   device->rt_dataset_pool_count++;

   if (device->rt_dataset_pool_count > PVR_RT_DATASET_POOL_MAX_ENTRIES) {
      evict = list_last_entry(&device->rt_dataset_pool,
                              struct pvr_rt_dataset,
                              link);
      list_delinit(&evict->link);
      device->rt_dataset_pool_count--;
   }
   simple_mtx_unlock(&device->rt_dataset_pool_mtx);

   if (evict)
      pvr_render_target_dataset_destroy(evict);
}

void pvr_rt_dataset_pool_fini(struct pvr_device *device)
{
   struct list_head to_destroy;

   list_inithead(&to_destroy);

   simple_mtx_lock(&device->rt_dataset_pool_mtx);
   list_splicetail(&device->rt_dataset_pool, &to_destroy);
   list_inithead(&device->rt_dataset_pool);
   device->rt_dataset_pool_count = 0;
   simple_mtx_unlock(&device->rt_dataset_pool_mtx);

   list_for_each_entry_safe (struct pvr_rt_dataset,
                             entry,
                             &to_destroy,
                             link) {
      list_delinit(&entry->link);
      pvr_render_target_dataset_destroy(entry);
   }

   simple_mtx_destroy(&device->rt_dataset_pool_mtx);
}
