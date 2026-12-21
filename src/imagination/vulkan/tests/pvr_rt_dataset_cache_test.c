/* SPDX-License-Identifier: MIT */
/* Exercise the actual dataset cache without creating DRM or GPU objects. */
#include "../pvr_rt_dataset.c"
#include "pvr_mock_helpers.h"

static unsigned destroyed;

static void destroy_dataset(struct pvr_winsys_rt_dataset *ws_rt)
{
   CHECK(ws_rt);
   destroyed++;
}

static void VKAPI_CALL free_allocation(void *user, void *ptr) { free(ptr); }
void pvr_bo_free(struct pvr_device *dev, struct pvr_bo *bo) { CHECK(!bo); }
void pvr_free_list_destroy(struct pvr_free_list *list) { CHECK(!list); }

static struct pvr_rt_dataset *dataset(struct pvr_device *dev,
                                      uint32_t width,
                                      uint32_t height)
{
   static struct pvr_winsys_rt_dataset ws_rt;
   struct pvr_rt_dataset *rt = calloc(1, sizeof(*rt));
   CHECK(rt);
   *rt = (struct pvr_rt_dataset){ .device = dev, .width = width, .height = height,
      .layers = 1, .samples = 1, .ws_rt_dataset = &ws_rt };
   return rt;
}

static void
retire_new(struct pvr_device *dev, uint32_t width, uint32_t height)
{
   CHECK(pvr_rt_dataset_cache_put(dev, dataset(dev, width, height)));
}

static void check_empty(struct pvr_device *dev)
{
   CHECK(dev->retired_rt_count == 0 && dev->retired_rt_pixels == 0);
   for (unsigned i = 0; i < ARRAY_SIZE(dev->retired_rt_datasets); i++)
      CHECK(!dev->retired_rt_datasets[i]);
}

static void test_extent_and_safety(struct pvr_device *dev)
{
   CASE("extent and safety");
   const uint32_t extents[][2] = {
      { 1200, 1920 }, { 1920, 1200 }, { 800, 600 }, { 512, 512 },
      { 2048, 1024 }, { 321, 177 }, { 256, 256 }, { 137, 431 },
   };
   struct pvr_rt_dataset *rts[ARRAY_SIZE(extents)];
   const unsigned before = destroyed;

   for (unsigned i = 0; i < ARRAY_SIZE(extents); i++) {
      rts[i] = dataset(dev, extents[i][0], extents[i][1]);
      rts[i]->rt_data_idx = 1;
      CHECK(pvr_rt_dataset_cache_put(dev, rts[i]));
   }
   CHECK(destroyed == before);

   for (unsigned step = 0; step < 3 * ARRAY_SIZE(extents); step++) {
      STEP(step);
      const unsigned i = step % ARRAY_SIZE(extents);
      const uint32_t width = extents[i][0], height = extents[i][1];
      struct pvr_rt_dataset *rt = pvr_rt_dataset_cache_take(dev, width, height);
      CHECK(rt == rts[i] && rt->rt_data_idx == 1);
      CHECK(!pvr_rt_dataset_cache_take(dev, width, height));
      CHECK(pvr_rt_dataset_cache_put(dev, rt));
   }

   struct pvr_rt_dataset *rt = pvr_rt_dataset_cache_take(dev, 1200, 1920);
   CHECK(rt == rts[0]);
   rt->need_frag = true;
   CHECK(!pvr_rt_dataset_cache_put(dev, rt));
   rt->need_frag = false;
   p_atomic_set(&dev->vk._lost.lost, 1);
   CHECK(!pvr_rt_dataset_cache_take(dev, 1920, 1200));
   CHECK(!pvr_rt_dataset_cache_put(dev, rt));
   p_atomic_set(&dev->vk._lost.lost, 0);
   CHECK(pvr_rt_dataset_cache_put(dev, rt));

   struct pvr_rt_dataset *oversize = dataset(dev, 1200, 1921);
   CHECK(!pvr_rt_dataset_cache_put(dev, oversize));
   pvr_render_target_dataset_destroy(oversize);
   CHECK(!pvr_rt_dataset_cache_take(dev, 65536, 65536));
   CHECK(!dev->rt_cache_hits && !dev->rt_cache_misses && !dev->rt_cache_evictions);

   pvr_rt_dataset_cache_finish(dev);
   CHECK(destroyed == before + 1 + ARRAY_SIZE(extents));
   check_empty(dev);
   puts("portrait/landscape, 8 extents, safety, and stats off: PASS");
}

static void test_slot_lru(struct pvr_device *dev)
{
   CASE("slot LRU");
   const unsigned slots = ARRAY_SIZE(dev->retired_rt_datasets);
   const unsigned before = destroyed;
   dev->rt_cache_stats_enabled = true;
   for (unsigned i = 0; i < slots; i++)
      retire_new(dev, 64 + i, 64);

   /* Reusing the oldest size promotes it when it retires again. */
   struct pvr_rt_dataset *rt = pvr_rt_dataset_cache_take(dev, 64, 64);
   CHECK(rt && pvr_rt_dataset_cache_put(dev, rt));
   retire_new(dev, 64 + slots, 64);
   CHECK(destroyed == before + 1);
   CHECK(!pvr_rt_dataset_cache_take(dev, 65, 64));
   CHECK(pvr_rt_dataset_cache_take(dev, 64, 64) == rt);
   CHECK(pvr_rt_dataset_cache_put(dev, rt));
   CHECK(dev->rt_cache_hits == 2 && dev->rt_cache_misses == 1 && dev->rt_cache_evictions == 1);

   pvr_rt_dataset_cache_finish(dev);
   CHECK(destroyed == before + 1 + slots);
   CHECK(dev->rt_cache_evictions == 1); /* teardown is not eviction */
   check_empty(dev);
   puts("slot limit, LRU promotion and eviction, stats on: PASS");
}

static void test_pixel_budget(struct pvr_device *dev)
{
   CASE("pixel budget");
   const unsigned before = destroyed;
   const uint64_t previous_evictions = dev->rt_cache_evictions;

   retire_new(dev, 512, 512);
   retire_new(dev, 1024, 1024);
   for (unsigned i = 0; i < 4; i++)
      retire_new(dev, 1200, 1920);
   CHECK(destroyed == before + 2);
   CHECK(dev->retired_rt_pixels == PVR_RT_CACHE_MAX_PIXELS && dev->retired_rt_count == 4);
   CHECK(dev->rt_cache_evictions == previous_evictions + 2);
   CHECK(!pvr_rt_dataset_cache_take(dev, 512, 512));
   CHECK(!pvr_rt_dataset_cache_take(dev, 1024, 1024));

   /* Out-of-envelope requests aren't eligible lookups. */
   const uint64_t previous_misses = dev->rt_cache_misses;
   CHECK(!pvr_rt_dataset_cache_take(dev, 1201, 1920));
   CHECK(dev->rt_cache_misses == previous_misses);

   /* Several in-flight passes may have retired separate instances of this size. */
   for (unsigned i = 0; i < 4; i++) {
      struct pvr_rt_dataset *rt = pvr_rt_dataset_cache_take(dev, 1200, 1920);
      CHECK(rt);
      pvr_render_target_dataset_destroy(rt);
   }
   CHECK(!pvr_rt_dataset_cache_take(dev, 1200, 1920));
   CHECK(destroyed == before + 6);
   check_empty(dev);
   puts("pixel budget, multiple evictions and duplicate extents: PASS");
}

int main(void)
{
   static const struct pvr_winsys_ops ops = {
      .render_target_dataset_destroy = destroy_dataset,
   };
   struct pvr_winsys ws = { .ops = &ops };
   struct pvr_device device = { .ws = &ws, .vk.alloc.pfnFree = free_allocation };
   simple_mtx_init(&device.rs_mtx, mtx_plain);

   test_extent_and_safety(&device);
   test_slot_lru(&device);
   test_pixel_budget(&device);

   simple_mtx_destroy(&device.rs_mtx);
   puts("PVR dynamic RT dataset cache mock: PASS");
   return 0;
}
