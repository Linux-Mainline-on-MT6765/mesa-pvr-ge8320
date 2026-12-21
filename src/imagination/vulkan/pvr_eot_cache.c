/* SPDX-License-Identifier: MIT */

#include "pvr_eot_cache.h"

#include <assert.h>

#include "hwdef/pvr_hw_utils.h"
#include "hwdef/rogue_hw_defs.h"
#include "pvr_device.h"
#include "pvr_physical_device.h"
#include "pvr_usc.h"
#include "util/bitscan.h"
#include "util/ralloc.h"

VkResult pvr_gpu_upload_eot_usc(struct pvr_device *device,
                              struct pvr_eot_props *props,
                              struct pvr_suballoc_bo **usc,
                              uint32_t *temps)
{
   const struct pvr_device_info *dev_info = &device->pdevice->dev_info;
   pco_shader *eot = pvr_usc_eot(device->pdevice->pco_ctx, props, dev_info);
   const uint32_t alignment = MAX2(4, pvr_get_slc_cache_line_size(dev_info));
   *temps = pco_shader_data(eot)->common.temps;
   VkResult result = pvr_gpu_upload_usc(device,
                                       pco_shader_binary_data(eot),
                                       pco_shader_binary_size(eot),
                                       alignment,
                                       usc);
   ralloc_free(eot);
   return result;
}

/* Keep scanning past holes: an upload failure leaves its slot empty. */
static unsigned pvr_eot_cache_find(const struct pvr_eot_cache *cache,
                                  uint64_t key,
                                  unsigned *first_empty)
{
   *first_empty = PVR_EOT_CACHE_SLOTS;
   for (unsigned i = 0; i < PVR_EOT_CACHE_SLOTS; i++) {
      const struct pvr_eot_cache_entry *entry = &cache->entries[i];
      if (entry->usc && entry->key == key)
         return i;
      if (!entry->usc && *first_empty == PVR_EOT_CACHE_SLOTS)
         *first_empty = i;
   }
   return PVR_EOT_CACHE_SLOTS;
}

static unsigned pvr_eot_cache_pick_victim(const struct pvr_eot_cache *cache)
{
   /* Pins outlive submission: an executable CB may use its PDS again. */
   for (unsigned i = 0; i < PVR_EOT_CACHE_SLOTS; i++) {
      const unsigned slot = (cache->next_victim + i) % PVR_EOT_CACHE_SLOTS;
      if (!cache->entries[slot].pins)
         return slot;
   }
   return PVR_EOT_CACHE_SLOTS;
}

VkResult pvr_eot_cache_get(struct pvr_device *device,
                           uint32_t *cmd_buffer_slots,
                           struct pvr_eot_props *props,
                           struct pvr_suballoc_bo **usc,
                           uint32_t *temps)
{
   struct pvr_eot_cache *cache = &device->eot_cache;
   STATIC_ASSERT(PVR_EOT_CACHE_SLOTS <= 32);
   *usc = NULL;

   /* For this shape the two immediate PBE words are the only varying USC
    * inputs. PBE registers and pixel-event PDS remain per job.
    */
   if (!cache->enabled || props->emit_count != 1 || props->shared_words ||
       props->rta_element_stride[0] || props->tile_buffer_addrs[0] ||
       props->msaa_samples || props->num_output_regs)
      return VK_SUCCESS;

   STATIC_ASSERT(ROGUE_NUM_PBESTATE_STATE_WORDS == 2);
   const uint64_t key = props->state_words[0] | ((uint64_t)props->state_words[1] << 32);
   simple_mtx_lock(&cache->mtx);
   unsigned first_empty;
   unsigned slot = pvr_eot_cache_find(cache, key, &first_empty);
   if (slot < PVR_EOT_CACHE_SLOTS) {
      if (cache->stats_enabled)
         cache->hits++;
      goto pin;
   }

   if (cache->stats_enabled)
      cache->misses++;

   slot = first_empty < PVR_EOT_CACHE_SLOTS ? first_empty
                                          : pvr_eot_cache_pick_victim(cache);
   if (slot == PVR_EOT_CACHE_SLOTS) {
      simple_mtx_unlock(&cache->mtx);
      return VK_SUCCESS;
   }

   struct pvr_eot_cache_entry *entry = &cache->entries[slot];
   if (entry->usc) {
      pvr_bo_suballoc_free(entry->usc);
      entry->usc = NULL;
   }
   struct pvr_suballoc_bo *uploaded;
   VkResult result = pvr_gpu_upload_eot_usc(device, props, &uploaded, temps);
   if (result != VK_SUCCESS) {
      simple_mtx_unlock(&cache->mtx);
      return result;
   }
   entry->key = key;
   entry->usc = uploaded;
   entry->temps = *temps;
   cache->next_victim = (slot + 1) % PVR_EOT_CACHE_SLOTS;

pin:
   if (!(*cmd_buffer_slots & BITFIELD_BIT(slot))) {
      *cmd_buffer_slots |= BITFIELD_BIT(slot);
      cache->entries[slot].pins++;
   }
   *usc = cache->entries[slot].usc;
   *temps = cache->entries[slot].temps;
   simple_mtx_unlock(&cache->mtx);
   return VK_SUCCESS;
}

void pvr_eot_cache_unpin(struct pvr_eot_cache *cache, uint32_t *slots)
{
   if (!*slots)
      return;

   simple_mtx_lock(&cache->mtx);
   u_foreach_bit (slot, *slots) {
      assert(cache->entries[slot].pins);
      cache->entries[slot].pins--;
   }
   *slots = 0;
   simple_mtx_unlock(&cache->mtx);
}

void pvr_eot_cache_finish(struct pvr_eot_cache *cache)
{
   for (unsigned slot = 0; slot < PVR_EOT_CACHE_SLOTS; slot++) {
      struct pvr_eot_cache_entry *entry = &cache->entries[slot];
      assert(!entry->pins);
      if (entry->usc) {
         pvr_bo_suballoc_free(entry->usc);
         entry->usc = NULL;
      }
   }
   simple_mtx_destroy(&cache->mtx);
}
