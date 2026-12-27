/* SPDX-License-Identifier: MIT */

/* Runs the pipeline cache objects through the common runtime and a real disk
 * cache, including with damaged entries.
 */

#include <dirent.h>
#include <ftw.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pvr_device.h"
#include "pvr_entrypoints.h"
#include "pvr_physical_device.h"
#include "pvr_pipeline_cache.h"
#include "util/disk_cache.h"
#include "vk_common_entrypoints.h"
#include "vk_instance.h"
#include "pvr_mock_helpers.h"

static unsigned live_allocs;

static void *VKAPI_CALL
test_alloc(void *user, size_t size, size_t alignment,
           VkSystemAllocationScope scope)
{
   void *ptr = malloc(size);
   CHECK(ptr && (uintptr_t)ptr % alignment == 0);
   live_allocs++;
   return ptr;
}

static void VKAPI_CALL
test_free(void *user, void *ptr)
{
   if (ptr)
      live_allocs--;
   free(ptr);
}

static char cache_dir[] = "/tmp/pvr-pipeline-cache-test-XXXXXX";

static int
remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
   return remove(path);
}

/* Entries are in subdirectories named after the start of their keys. */
static bool
is_entry(const char *path, const struct stat *st, int type)
{
   return type == FTW_F && st->st_size && !strstr(path, "/index") &&
          !strstr(path, "/marker");
}

static unsigned num_entries;
static int entry_damage; /* 0: keep, 1: truncate, 2: overwrite, 3: remove */

static int
visit_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
   if (!is_entry(path, st, type))
      return 0;

   num_entries++;

   if (entry_damage == 1) {
      CHECK(truncate(path, st->st_size / 2) == 0);
   } else if (entry_damage == 2) {
      FILE *f = fopen(path, "r+b");
      CHECK(f);
      CHECK(fseek(f, st->st_size / 2, SEEK_SET) == 0);
      CHECK(fwrite("\xde\xad\xbe\xef", 1, 4, f) == 4);
      CHECK(fclose(f) == 0);
   } else if (entry_damage == 3) {
      CHECK(unlink(path) == 0);
   }

   return 0;
}

static unsigned
visit_entries(int damage)
{
   num_entries = 0;
   entry_damage = damage;
   CHECK(nftw(cache_dir, visit_entry, 8, FTW_PHYS) == 0);
   return num_entries;
}

/* What a compiled pipeline refers to. */
struct source {
   pco_data data[PVR_STAGE_SLOT_COUNT];
   pco_binding_data bindings[2][3];
   uint8_t binaries[PVR_STAGE_SLOT_COUNT][40];
   nir_xfb_info *xfb;
   struct pvr_pipeline_artifact artifact;
};

static void
fill(void *data, size_t size, uint8_t seed)
{
   for (size_t i = 0; i < size; i++)
      ((uint8_t *)data)[i] = seed + i * 7;
}

static void
source_init(struct source *src, bool compute)
{
   memset(src, 0, sizeof(*src));
   src->artifact.is_compute = compute;
   src->artifact.passthrough = !compute;
   fill(src->bindings, sizeof(src->bindings), 3);

   for (unsigned i = 0; i < (compute ? 1 : PVR_STAGE_SLOT_COUNT); i++) {
      /* Unaligned sizes. */
      const size_t size = 8 + i * 9;

      fill(src->binaries[i], size, i * 31 + 1);
      src->data[i].common.temps = 5 + i;
      src->artifact.stages[i] = (struct pvr_stage_view){
         .data = &src->data[i],
         .binary = src->binaries[i],
         .binary_size = size,
      };
   }

   for (unsigned i = 0; i < 2; i++) {
      src->data[0].common.desc_sets[i * 2].binding_count = 3 - i;
      src->data[0].common.desc_sets[i * 2].bindings = src->bindings[i];
   }

   if (compute) {
      src->data[0].cs.workgroup_size[1] = 17;
      return;
   }

   src->data[1].fs.uses.discard = true;
   src->xfb = calloc(1, nir_xfb_info_size(2));
   CHECK(src->xfb);
   src->xfb->output_count = 2;
   src->xfb->outputs[1].offset = 12;
   src->data[0].vs.xfb_info = src->xfb;
   src->artifact.varyings.num_iterations = 2;
   src->artifact.varyings.douti[1].f32_offset = 9;
   for (unsigned i = 0; i < PVR_NATIVE_FS_COUNT; i++) {
      src->artifact.native[i].varyings.num_iterations = i;
      src->artifact.native[i].checks.count = 1;
      src->artifact.native[i].checks.refs[0].binding = 4 + i;
   }
}

static void
check_same(const struct source *src, const struct pvr_pipeline_artifact *got)
{
   const struct pvr_pipeline_artifact *want = &src->artifact;

   CHECK(got->is_compute == want->is_compute);
   CHECK(got->passthrough == want->passthrough);

   for (unsigned i = 0; i < PVR_STAGE_SLOT_COUNT; i++) {
      STEP(i);
      const struct pvr_stage_view *a = &want->stages[i], *b = &got->stages[i];

      CHECK(!a->data == !b->data);
      if (!a->data)
         continue;

      CHECK(a->binary_size == b->binary_size);
      CHECK(a->binary != b->binary);
      CHECK(!memcmp(a->binary, b->binary, a->binary_size));

      /* The same structures, apart from where they point to. */
      pco_data data = *b->data;
      for (unsigned u = 0; u < ARRAY_SIZE(data.common.desc_sets); u++) {
         const pco_descriptor_set_data *set = &a->data->common.desc_sets[u];

         CHECK(!set->bindings == !data.common.desc_sets[u].bindings);
         CHECK(set->binding_count == data.common.desc_sets[u].binding_count);
         if (set->bindings) {
            CHECK(set->bindings != data.common.desc_sets[u].bindings);
            CHECK(!memcmp(set->bindings,
                          data.common.desc_sets[u].bindings,
                          set->binding_count * sizeof(*set->bindings)));
         }
         data.common.desc_sets[u].bindings = set->bindings;
      }

      if (i == PVR_VS_SLOT && !want->is_compute) {
         CHECK(data.vs.xfb_info && data.vs.xfb_info != src->xfb);
         CHECK(!memcmp(data.vs.xfb_info, src->xfb, nir_xfb_info_size(2)));
         data.vs.xfb_info = src->xfb;
      }

      CHECK(!memcmp(&data, a->data, sizeof(data)));
   }

   if (!want->is_compute) {
      CHECK(!memcmp(&got->varyings, &want->varyings, sizeof(got->varyings)));
      CHECK(!memcmp(got->native, want->native, sizeof(got->native)));
   }
}

static struct pvr_device device;

static struct vk_pipeline_cache *
new_cache(const void *data, size_t size)
{
   const VkPipelineCacheCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
      .initialDataSize = size,
      .pInitialData = data,
   };
   struct vk_pipeline_cache *cache = vk_pipeline_cache_create(
      &device.vk,
      &(struct vk_pipeline_cache_create_info){ .pCreateInfo = &info },
      NULL);
   CHECK(cache);
   return cache;
}

/* Looks up in an empty memory cache, that is in the disk cache. */
static bool
lookup(const blake3_hash key, const struct source *src)
{
   struct vk_pipeline_cache *cache = new_cache(NULL, 0);
   struct pvr_cached_pipeline cached;
   const bool found = pvr_pipeline_cache_lookup(cache, key, &cached);

   if (found) {
      check_same(src, &cached.artifact);
      pvr_cached_pipeline_finish(&device.vk, &cached);
   }

   vk_pipeline_cache_destroy(cache, NULL);
   return found;
}

static void
add(const blake3_hash key, const struct source *src)
{
   struct vk_pipeline_cache *cache = new_cache(NULL, 0);

   pvr_pipeline_cache_add(&device.vk, cache, key, &src->artifact);
   vk_pipeline_cache_destroy(cache, NULL);
   if (device.vk.physical->disk_cache)
      disk_cache_wait_for_idle(device.vk.physical->disk_cache);
}

/* Applications can load anything. Calls the parser directly so that the size
 * doesn't have to match either.
 */
static bool
deserialize(struct vk_pipeline_cache *cache, const blake3_hash key,
            const void *data, size_t size)
{
   struct blob_reader blob;
   blob_reader_init(&blob, data, size);

   struct vk_pipeline_cache_object *object =
      pvr_pipeline_cache_import_ops[0]->deserialize(cache,
                                                    key,
                                                    sizeof(blake3_hash),
                                                    &blob);
   if (object)
      vk_pipeline_cache_object_unref(&device.vk, object);
   return object != NULL;
}

static void VKAPI_CALL
get_properties(VkPhysicalDevice pdevice, VkPhysicalDeviceProperties *props)
{
   *props = (VkPhysicalDeviceProperties){ .vendorID = 0x1010, .deviceID = 1 };
}

int main(void)
{
   CHECK(mkdtemp(cache_dir));
   setenv("MESA_SHADER_CACHE_DIR", cache_dir, 1);
   unsetenv("MESA_SHADER_CACHE_DISABLE");
   unsetenv("VK_ENABLE_PIPELINE_CACHE");

   struct vk_instance instance = { .base.client_visible = true };
   list_inithead(&instance.debug_utils.instance_callbacks);
   list_inithead(&instance.debug_utils.callbacks);
   list_inithead(&instance.debug_report.callbacks);

   struct pvr_physical_device physical = {
      .vk.instance = &instance,
      .vk.pipeline_cache_import_ops = pvr_pipeline_cache_import_ops,
      .vk.dispatch_table.GetPhysicalDeviceProperties = get_properties,
   };
   vk_object_base_init(NULL, &physical.vk.base, VK_OBJECT_TYPE_PHYSICAL_DEVICE);

   device = (struct pvr_device){
      .pdevice = &physical,
      .vk.physical = &physical.vk,
      .vk.alloc = { .pfnAllocation = test_alloc, .pfnFree = test_free },
   };
   vk_object_base_init(&device.vk, &device.vk.base, VK_OBJECT_TYPE_DEVICE);

   struct source graphics, compute;
   source_init(&graphics, false);
   source_init(&compute, true);
   const blake3_hash key_g = { 1 }, key_c = { 2 };

   CASE("without a disk cache");
   CHECK(!lookup(key_g, &graphics));
   add(key_g, &graphics);
   CHECK(!lookup(key_g, &graphics));

   CASE("cold run");
   physical.vk.disk_cache = disk_cache_create("gpu", "driver", 0);
   CHECK(physical.vk.disk_cache);
   CHECK(!lookup(key_g, &graphics) && !lookup(key_c, &compute));
   CHECK(visit_entries(0) == 0);
   add(key_g, &graphics);
   add(key_c, &compute);
   CHECK(visit_entries(0) == 2);

   CASE("hot run");
   disk_cache_destroy(physical.vk.disk_cache);
   physical.vk.disk_cache = disk_cache_create("gpu", "driver", 0);
   CHECK(lookup(key_g, &graphics) && lookup(key_c, &compute));

   CASE("another build or other options");
   struct disk_cache *disk_cache = physical.vk.disk_cache;
   physical.vk.disk_cache = disk_cache_create("gpu", "driver2", 0);
   CHECK(!lookup(key_g, &graphics));
   disk_cache_destroy(physical.vk.disk_cache);
   physical.vk.disk_cache = disk_cache_create("gpu", "driver", 1);
   CHECK(!lookup(key_g, &graphics));
   disk_cache_destroy(physical.vk.disk_cache);
   physical.vk.disk_cache = disk_cache;

   /* The disk cache doesn't write over existing files, damaged or not. */
   CASE("damaged files are misses");
   for (int damage = 1; damage <= 2; damage++) {
      STEP(damage);
      CHECK(visit_entries(damage) == 2);
      CHECK(!lookup(key_g, &graphics) && !lookup(key_c, &compute));
      add(key_g, &graphics);
      CHECK(!lookup(key_g, &graphics));
      CHECK(visit_entries(3) == 2 && visit_entries(0) == 0);
      add(key_g, &graphics);
      add(key_c, &compute);
      CHECK(lookup(key_g, &graphics) && lookup(key_c, &compute));
   }

   CASE("valid files with a damaged payload");
   cache_key disk_key;
   disk_cache_compute_key(disk_cache, key_g, sizeof(key_g), disk_key);
   size_t size;
   uint8_t *payload = disk_cache_get(disk_cache, disk_key, &size);
   CHECK(payload);
   disk_cache_remove(disk_cache, disk_key);
   disk_cache_put(disk_cache, disk_key, payload, size - 8, NULL);
   disk_cache_wait_for_idle(disk_cache);
   CHECK(!lookup(key_g, &graphics));
   /* It has been removed. */
   CHECK(!disk_cache_get(disk_cache, disk_key, NULL));

   CASE("disabled disk cache");
   setenv("MESA_SHADER_CACHE_DISABLE", "1", 1);
   physical.vk.disk_cache = disk_cache_create("gpu", "driver", 0);
   add(key_g, &graphics);
   CHECK(!lookup(key_g, &graphics) && !lookup(key_c, &compute));
   disk_cache_destroy(physical.vk.disk_cache);
   unsetenv("MESA_SHADER_CACHE_DISABLE");
   physical.vk.disk_cache = NULL;

   CASE("any truncation or changed byte is rejected");
   struct vk_pipeline_cache *cache = new_cache(NULL, 0);
   uint64_t *copy = malloc(size + 8);
   CHECK(copy);
   memcpy(copy, payload, size);
   CHECK(deserialize(cache, key_g, copy, size));
   for (size_t i = 0; i < size; i++) {
      STEP(i);
      /* Copied so that memory checkers see reads past the end. */
      uint8_t *cut = malloc(i ? i : 1);
      CHECK(cut);
      memcpy(cut, payload, i);
      CHECK(!deserialize(cache, key_g, cut, i));
      free(cut);

      ((uint8_t *)copy)[i] ^= 0x5a;
      CHECK(!deserialize(cache, key_g, copy, size));
      ((uint8_t *)copy)[i] ^= 0x5a;
   }
   memset((uint8_t *)copy + size, 0, 8);
   CHECK(!deserialize(cache, key_g, copy, size + 8));

   CASE("application cache");
   pvr_pipeline_cache_add(&device.vk, cache, key_g, &graphics.artifact);
   VkPipelineCache handle = vk_pipeline_cache_to_handle(cache);
   VkDevice dev = pvr_device_to_handle(&device);
   size_t app_size = 0;
   CHECK(vk_common_GetPipelineCacheData(dev, handle, &app_size, NULL) ==
         VK_SUCCESS);
   CHECK(app_size > size);
   uint8_t *app = malloc(app_size);
   CHECK(app);
   CHECK(vk_common_GetPipelineCacheData(dev, handle, &app_size, app) ==
         VK_SUCCESS);
   vk_pipeline_cache_destroy(cache, NULL);

   struct pvr_cached_pipeline cached;
   cache = new_cache(app, app_size);
   CHECK(pvr_pipeline_cache_lookup(cache, key_g, &cached));
   check_same(&graphics, &cached.artifact);

   /* The shaders outlive the cache while they are being used. */
   vk_pipeline_cache_destroy(cache, NULL);
   check_same(&graphics, &cached.artifact);
   pvr_cached_pipeline_finish(&device.vk, &cached);

   app[app_size - 1] ^= 1;
   app[app_size / 2] ^= 1;
   cache = new_cache(app, app_size);
   CHECK(!pvr_pipeline_cache_lookup(cache, key_g, &cached));
   vk_pipeline_cache_destroy(cache, NULL);

   CASE("nothing leaks");
   CHECK(live_allocs == 0);

   disk_cache_destroy(disk_cache);
   free(app);
   free(copy);
   free(payload);
   free(graphics.xfb);
   vk_object_base_finish(&device.vk.base);
   vk_object_base_finish(&physical.vk.base);
   vk_object_base_finish(&instance.base);
   CHECK(nftw(cache_dir, remove_entry, 8, FTW_PHYS | FTW_DEPTH) == 0);
   return 0;
}
