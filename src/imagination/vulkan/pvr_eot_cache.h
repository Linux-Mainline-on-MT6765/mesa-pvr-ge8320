/* SPDX-License-Identifier: MIT */

#ifndef PVR_EOT_CACHE_H
#define PVR_EOT_CACHE_H

#include <stdbool.h>
#include <stdint.h>

#include "util/simple_mtx.h"
#include "vulkan/vulkan_core.h"

struct pvr_device;
struct pvr_eot_props;
struct pvr_suballoc_bo;

#define PVR_EOT_CACHE_SLOTS 16

struct pvr_eot_cache {
   simple_mtx_t mtx;
   bool enabled, stats_enabled;
   unsigned next_victim;
   uint64_t hits, misses;
   struct pvr_eot_cache_entry {
      uint64_t key;
      struct pvr_suballoc_bo *usc;
      uint32_t temps;
      unsigned pins;
   } entries[PVR_EOT_CACHE_SLOTS];
};

VkResult pvr_gpu_upload_eot_usc(struct pvr_device *device,
                              struct pvr_eot_props *props,
                              struct pvr_suballoc_bo **usc,
                              uint32_t *temps);

/* On VK_SUCCESS with *usc == NULL, use a command-buffer-owned upload. */
VkResult pvr_eot_cache_get(struct pvr_device *device,
                           uint32_t *cmd_buffer_slots,
                           struct pvr_eot_props *props,
                           struct pvr_suballoc_bo **usc,
                           uint32_t *temps);
void pvr_eot_cache_unpin(struct pvr_eot_cache *cache, uint32_t *slots);
void pvr_eot_cache_finish(struct pvr_eot_cache *cache);

#endif
