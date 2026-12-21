/* SPDX-License-Identifier: MIT */
/* Exercise the real cache with a mock compiler and USC suballocator. */
#include "../pvr_eot_cache.c"
#include "pvr_mock_helpers.h"

#define USC_STRIDE 4096

struct _pco_shader {
   pco_data data;
   uint32_t words[ROGUE_NUM_PBESTATE_STATE_WORDS];
};

static unsigned compiles, uploads, frees, shaders;
static bool fail_upload;

void mesa_log(enum mesa_log_level level, const char *tag, const char *format, ...)
{
   CHECK(!"unexpected diagnostic");
}

pco_shader *pvr_usc_eot(pco_ctx *ctx, struct pvr_eot_props *props,
                        const struct pvr_device_info *dev_info)
{
   pco_shader *shader = calloc(1, sizeof(*shader));
   CHECK(shader);
   compiles++;
   shaders++;
   memcpy(shader->words, props->state_words, sizeof(shader->words));
   shader->data.common.temps = (props->state_words[0] & 15) + 1;
   return shader;
}

pco_data *pco_shader_data(pco_shader *shader) { return &shader->data; }
unsigned pco_shader_binary_size(pco_shader *shader) { return sizeof(shader->words); }
const void *pco_shader_binary_data(pco_shader *shader) { return shader->words; }

void ralloc_free(void *ptr)
{
   CHECK(shaders);
   shaders--;
   free(ptr);
}

VkResult pvr_gpu_upload_usc(struct pvr_device *dev, const void *code,
                            size_t size, uint64_t align,
                            struct pvr_suballoc_bo **out)
{
   CHECK(code && size == ROGUE_NUM_PBESTATE_STATE_WORDS * sizeof(uint32_t));
   CHECK(align == 64);
   if (fail_upload)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   *out = calloc(1, sizeof(**out));
   CHECK(*out);
   (*out)->dev_addr.addr = ++uploads * USC_STRIDE;
   return VK_SUCCESS;
}

void pvr_bo_suballoc_free(struct pvr_suballoc_bo *bo)
{
   CHECK(bo && bo->dev_addr.addr);
   frees++;
   free(bo);
}

static uint64_t lookup(struct pvr_device *dev, uint32_t *slots,
                       uint32_t lo, uint32_t hi)
{
   struct pvr_eot_props props = {
      .emit_count = 1,
      .state_words = (uint32_t[]){ lo, hi },
   };
   struct pvr_suballoc_bo *usc;
   uint32_t temps = UINT32_MAX;
   CHECK(pvr_eot_cache_get(dev, slots, &props, &usc, &temps) == VK_SUCCESS);
   CHECK(temps == (usc ? (lo & 15) + 1 : UINT32_MAX));
   return usc ? usc->dev_addr.addr : 0;
}

int main(void)
{
   CASE("disabled and eligibility guards");
   static struct pvr_physical_device physical = {
      .dev_info.features.has_slc_cache_line_size_bits = true,
      .dev_info.features.slc_cache_line_size_bits = 512,
   };
   static struct pvr_device dev = { .pdevice = &physical };
   struct pvr_eot_cache *cache = &dev.eot_cache;
   simple_mtx_init(&cache->mtx, mtx_plain);
   uint32_t a = 0, b = 0;

   CHECK(!lookup(&dev, &a, 1, 0) && !compiles && !a);
   cache->enabled = cache->stats_enabled = true;
   static const uint32_t words[] = { 1, 0 };
   struct pvr_eot_props rejected[] = {
      { .emit_count = 2 },
      { .emit_count = 1, .shared_words = true },
      { .emit_count = 1, .rta_element_stride[0] = 4 },
      { .emit_count = 1, .tile_buffer_addrs[0] = 4 },
      { .emit_count = 1, .msaa_samples = 2 },
      { .emit_count = 1, .num_output_regs = 1 },
   };
   struct pvr_suballoc_bo *usc;
   uint32_t temps = UINT32_MAX;
   for (unsigned i = 0; i < ARRAY_SIZE(rejected); i++) {
      STEP(i);
      rejected[i].state_words = words;
      CHECK(pvr_eot_cache_get(&dev, &a, &rejected[i], &usc, &temps) == VK_SUCCESS);
      CHECK(!usc && !a && temps == UINT32_MAX);
   }
   CHECK(!compiles && !cache->hits && !cache->misses);

   CASE("repeat hit and double pin");
   for (unsigned i = 0; i < 11; i++) {
      STEP(i);
      CHECK(lookup(&dev, &a, 1, 0) == USC_STRIDE);
   }
   CHECK(lookup(&dev, &b, 1, 0) == USC_STRIDE);
   CHECK(a == b && cache->entries[0].pins == 2);
   CHECK(compiles == 1 && uploads == 1 && cache->hits == 11 && cache->misses == 1);

   CASE("distinct high-bit key and all slots pinned");
   const unsigned n = PVR_EOT_CACHE_SLOTS;
   CHECK(lookup(&dev, &a, 1, BITFIELD_BIT(31)) == 2 * USC_STRIDE);
   for (unsigned i = 2; i < n; i++)
      CHECK(lookup(&dev, &a, i, 0) == (i + 1) * USC_STRIDE);
   CHECK(a == BITFIELD_MASK(n) && cache->misses == n);
   CHECK(!lookup(&dev, &a, 100, 0) && compiles == n && !frees);

   CASE("reset one recording, rotate around the other pin");
   pvr_eot_cache_unpin(cache, &a);
   CHECK(!a && cache->entries[0].pins == 1);
   CHECK(lookup(&dev, &a, 100, 0) == (n + 1) * USC_STRIDE && frees == 1);
   CHECK(a == BITFIELD_BIT(1) && cache->next_victim == 2);
   const uint32_t rotation[][2] = { { 0, 1 }, { BITFIELD_BIT(31), n + 2 } };
   for (unsigned i = 0; i < ARRAY_SIZE(rotation); i++) {
      STEP(i);
      CHECK(lookup(&dev, &a, 1, rotation[i][0]) == rotation[i][1] * USC_STRIDE);
   }
   CHECK(a == BITFIELD_MASK(3) && cache->next_victim == 3 && frees == 2);

   CASE("failed upload leaves a hole; reuse and finish");
   struct pvr_eot_props props = { .emit_count = 1, .state_words = (uint32_t[]){99, 0} };
   fail_upload = true;
   CHECK(pvr_eot_cache_get(&dev, &a, &props, &usc, &temps) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   CHECK(!usc && !shaders && !cache->entries[3].usc && cache->next_victim == 3);
   CHECK(cache->hits == 12 && cache->misses == n + 4);
   cache->stats_enabled = fail_upload = false;
   CHECK(lookup(&dev, &a, n - 1, 0) == n * USC_STRIDE); /* Hit past the hole. */
   CHECK(lookup(&dev, &a, 99, 0) == (n + 3) * USC_STRIDE);
   CHECK(cache->next_victim == 4 && cache->hits == 12 && cache->misses == n + 4);
   pvr_eot_cache_unpin(cache, &a);
   pvr_eot_cache_unpin(cache, &b);
   pvr_eot_cache_finish(cache);
   CHECK(frees == uploads && !shaders);
   puts("ok: EOT guards, exact keys, pins, rotation, fallback and teardown");
}
