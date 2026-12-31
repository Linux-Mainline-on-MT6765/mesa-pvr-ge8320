/* Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

/* Staged twiddled maps expose CPU scratch only: they must not order against
 * GPU work at map time, and must still order before the first real write.
 * Includes the transfer implementation to exercise its static upload path
 * with a mocked BO and no DRM device.
 */
#include "powervr_transfer.c"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "winsys/pvr_drm_private.h"

static void check_fail(const char *file, int line, const char *expr)
{
   fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
   abort();
}

#define CHECK(cond) ((cond) ? (void)0 : check_fail(__FILE__, __LINE__, #cond))

static bool shared, deny_map, deny_order, deny_staging, failed;
static unsigned count_order, count_maps, count_unmaps, count_dma;
static unsigned count_exports, count_orphans;
static uint64_t sync_flags[8];
static int deny_sync, last_export_fd;
static bool last_write, last_dontblock;
static enum powervr_wait_reason last_reason;
static uint8_t backing[4096];
static struct pvr_drm_bo mock_bo = { .size = sizeof(backing) };

/* Extra BOs for the idle map budget. Live mappings are counted per BO. */
static struct pvr_drm_bo pool[40];
static int pool_maps[ARRAY_SIZE(pool)];
static uint8_t *pool_backing;

static bool in_pool(const struct pvr_drm_bo *bo)
{
   return bo >= pool && bo < pool + ARRAY_SIZE(pool);
}

void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size);
void *__wrap_malloc(size_t size)
{
   if (deny_staging) {
      deny_staging = false;
      return NULL;
   }
   return __real_malloc(size);
}

bool powervr_context_sync_bo(struct powervr_context *ctx,
                             struct pvr_drm_bo *bo,
                             bool cpu_write,
                             bool dontblock,
                             enum powervr_wait_reason reason)
{
   CHECK(bo == &mock_bo || in_pool(bo));
   count_order++;
   last_write = cpu_write;
   last_dontblock = dontblock;
   last_reason = reason;
   return !deny_order;
}
bool powervr_context_orphan_buffer(struct powervr_context *ctx,
                                   struct powervr_resource *res)
{
   count_orphans++;
   return false;
}
enum pipe_reset_status powervr_context_reset_status(struct powervr_context *ctx)
{
   return failed ? PIPE_UNKNOWN_CONTEXT_RESET : PIPE_NO_RESET;
}
void powervr_context_mark_sync_failed(struct powervr_context *ctx) { failed = true; }
int pvr_drm_bo_map(struct pvr_drm_bo *bo, void *addr, void **out)
{
   CHECK(bo == &mock_bo || in_pool(bo));
   count_maps++;
   if (deny_map)
      return -ENOMEM;
   if (in_pool(bo))
      pool_maps[bo - pool]++;
   *out = in_pool(bo) ? pool_backing : backing;
   return 0;
}
int pvr_drm_bo_unmap(struct pvr_drm_bo *bo, bool reserve)
{
   CHECK(bo == &mock_bo || in_pool(bo));
   count_unmaps++;
   if (in_pool(bo))
      CHECK(--pool_maps[bo - pool] >= 0);
   return 0;
}
bool pvr_drm_bo_is_shared(const struct pvr_drm_bo *bo) { return shared; }
uint64_t pvr_drm_bo_size(const struct pvr_drm_bo *bo) { return bo->size; }
int pvr_drm_bo_export(struct pvr_drm_bo *bo, int *out)
{
   count_exports++;
   *out = last_export_fd = open("/dev/null", O_RDWR);
   return *out < 0 ? -errno : 0;
}
void powervr_wait_record(struct powervr_sync_file *file,
                         enum powervr_wait_reason reason,
                         bool timeline, bool poll, uint64_t ns, int result)
{
   abort();
}
int __wrap_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...)
{
   CHECK(count_order > 0);
   CHECK(request == DMA_BUF_IOCTL_SYNC);
   va_list args;
   va_start(args, request);
   const struct dma_buf_sync *sync = va_arg(args, void *);
   va_end(args);
   CHECK(count_dma < ARRAY_SIZE(sync_flags));
   sync_flags[count_dma++] = sync->flags;
   if (deny_sync) {
      errno = deny_sync;
      return -1;
   }
   return 0;
}

static void reset(void)
{
   count_order = count_maps = count_unmaps = count_dma = count_exports = 0;
   deny_sync = 0;
   shared = deny_map = deny_order = deny_staging = failed = false;
   last_write = last_dontblock = false;
   last_reason = 0;
   memset(backing, 0x11, sizeof(backing));
}

static void
check_buffer_map_cache(void)
{
   struct powervr_screen screen = {0};
   struct powervr_context ctx = {.screen = &screen};
   struct powervr_resource res = {.bo = &mock_bo, .size = sizeof(backing)};
   res.base.target = PIPE_BUFFER;
   res.base.width0 = sizeof(backing);
   pipe_reference_init(&res.base.reference, 1);
   const struct pipe_box box = { .x = 16, .width = 16, .height = 1, .depth = 1 };
   const struct pipe_box flush = { .width = 4, .height = 1, .depth = 1 };
   struct pipe_transfer *transfer;

   reset();
   CHECK(powervr_resource_map(&ctx.base, &res.base, 0, PIPE_MAP_WRITE, &box,
                              &transfer) == backing + box.x);
   const int idle_fd = last_export_fd;
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(count_order == 1 && count_maps == 1 && count_exports == 1 &&
          count_dma == 2 && !count_unmaps);

   /* A cached pointer cannot bypass a conflicting draw, including a
    * nonblocking request. A successful remap must enter a fresh epoch.
    */
   deny_order = true;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 0,
                               PIPE_MAP_WRITE | PIPE_MAP_DONTBLOCK, &box,
                               &transfer));
   CHECK(!transfer && count_order == 2 && last_dontblock && count_dma == 2);
   deny_order = false;
   CHECK(powervr_resource_map(&ctx.base, &res.base, 0,
                              PIPE_MAP_WRITE | PIPE_MAP_FLUSH_EXPLICIT, &box,
                              &transfer) == backing + box.x);
   powervr_transfer_flush_region(&ctx.base, transfer, &flush);
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(count_order == 3 && count_maps == 1 && count_exports == 1 &&
          count_dma == 6 && !count_unmaps);
   for (unsigned i = 0; i < count_dma; i++)
      CHECK(sync_flags[i] == (DMA_BUF_SYNC_WRITE |
                               (i % 2 ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START)));

   /* Late sharing keeps using the external BO path and its sync ioctls. */
   shared = true;
   CHECK(powervr_resource_map(&ctx.base, &res.base, 0, PIPE_MAP_WRITE, &box,
                              &transfer));
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(count_order == 4 && count_maps == 2 && count_exports == 2 &&
          count_dma == 8 && count_unmaps == 1);
   powervr_transfer_cache_fini(&ctx);
   CHECK(count_unmaps == 2 && fcntl(idle_fd, F_GETFD) == -1 && errno == EBADF);

   reset();
   ctx.timeline = (struct powervr_timeline *)&mock_bo;
   const struct pipe_box whole = { .width = sizeof(backing), .height = 1, .depth = 1 };
   const unsigned discard = PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE;
   deny_order = true;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 0, PIPE_MAP_WRITE,
                               &whole, &transfer));
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 0, discard | PIPE_MAP_DONTBLOCK,
                               &whole, &transfer));
   CHECK(!count_orphans);
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 0, discard, &whole, &transfer));
   CHECK(count_orphans == 1);

   reset();
   deny_sync = EIO;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 0, PIPE_MAP_WRITE, &box,
                               &transfer));
   CHECK(!transfer && count_dma == 1 && count_unmaps == 1 &&
          fcntl(last_export_fd, F_GETFD) == -1 && errno == EBADF);
   powervr_transfer_cache_fini(&ctx);
   CHECK(count_unmaps == 1);
}

/* Upload one glyph to a linear RGBA8 atlas held by pool[index]. */
static void
upload_glyph_rect(struct powervr_context *ctx, unsigned index,
                  unsigned width, unsigned height)
{
   static const uint32_t glyph[4] = { 0x01020304, 0x05060708, 0x090a0b0c, 0x0d0e0f10 };
   const struct pipe_box box = { .x = 5, .y = 7, .width = 2, .height = 2, .depth = 1 };
   struct powervr_resource res = { .bo = &pool[index] };

   CHECK(powervr_layout_init(&res.layout, PIPE_FORMAT_B8G8R8A8_UNORM, width,
                              height, 1, 1, 0, false, 4096, 1));
   res.base.target = PIPE_TEXTURE_2D;
   res.base.format = PIPE_FORMAT_B8G8R8A8_UNORM;
   res.base.bind = PIPE_BIND_SAMPLER_VIEW;
   res.base.width0 = width;
   res.base.height0 = height;
   res.base.depth0 = res.base.array_size = 1;
   res.size = pool[index].size = res.layout.total_size;
   pipe_reference_init(&res.base.reference, 1);

   count_dma = 0;
   powervr_texture_subdata(&ctx->base, &res.base, 0, PIPE_MAP_WRITE, &box,
                           glyph, 8, 0);
   /* A cached mapping still orders and brackets every write. */
   CHECK(count_dma == 2 && last_write && last_reason == POWERVR_WAIT_UPLOAD);
   const uint32_t *texel = (const uint32_t *)(pool_backing +
      powervr_layout_element_offset(&res.layout, 0, 0, 0, 5, 8));
   CHECK(texel[0] == glyph[2] && texel[1] == glyph[3]);
}

static void
upload_glyph(struct powervr_context *ctx, unsigned index, unsigned size)
{
   upload_glyph_rect(ctx, index, size, size);
}

static void
check_budget(const struct powervr_context *ctx)
{
   uint64_t bytes = 0;

   for (unsigned i = 0; i < ARRAY_SIZE(ctx->idle_maps); i++) {
      if (ctx->idle_maps[i].bo)
         bytes += ctx->idle_maps[i].bo->size;
   }
   CHECK(bytes == ctx->idle_map_bytes && bytes <= POWERVR_IDLE_MAP_TOTAL_BYTES);

   uint64_t live = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(pool); i++)
      live += pool_maps[i] * pool[i].size;
   CHECK(live == bytes);
}

static void
check_idle_map_budget(void)
{
   enum { MIB = 1 << 20 };
   struct powervr_screen screen = {0};
   struct powervr_context ctx = {.screen = &screen};
   const unsigned atlases = POWERVR_IDLE_MAP_TOTAL_BYTES / (4 * MIB);

   pool_backing = calloc(1, 16 * MIB);
   CHECK(pool_backing);

   /* A 4 MiB glyph atlas is mapped and exported once for all its uploads. */
   reset();
   for (unsigned i = 0; i < 100; i++) {
      upload_glyph(&ctx, 0, 1024);
      check_budget(&ctx);
   }
   CHECK(pool[0].size == 4 * MIB && ctx.idle_map_bytes == 4 * MIB);
   CHECK(count_order == 100 && count_maps == 1 && count_exports == 1 && !count_unmaps);

   /* Fill the budget, then touch the first atlas: the next one must evict the
    * least recently used atlas, not the oldest slot.
    */
   for (unsigned i = 1; i < atlases; i++)
      upload_glyph(&ctx, i, 1024);
   upload_glyph(&ctx, 0, 1024);
   CHECK(count_maps == atlases && !count_unmaps);
   CHECK(ctx.idle_map_bytes == POWERVR_IDLE_MAP_TOTAL_BYTES);
   upload_glyph(&ctx, atlases, 1024);
   check_budget(&ctx);
   CHECK(count_maps == atlases + 1 && count_unmaps == 1);
   CHECK(pool_maps[0] == 1 && !pool_maps[1] && pool_maps[atlases] == 1);

   /* The budget holds for many atlases in turn. */
   for (unsigned i = 0; i < 3 * ARRAY_SIZE(pool); i++) {
      upload_glyph(&ctx, i % ARRAY_SIZE(pool), 1024);
      check_budget(&ctx);
   }

   /* A single image as large as the entire budget still stays out. */
   const uint64_t before = ctx.idle_map_bytes;
   const unsigned unmaps = count_unmaps;
   upload_glyph(&ctx, 0, 2048);
   CHECK(pool[0].size == 16 * MIB && !pool_maps[0]);
   CHECK(ctx.idle_map_bytes == before && count_unmaps == unmaps + 1);
   check_budget(&ctx);

   /* Replacing a buffer's BO drops its mapping and its share of the budget. */
   const unsigned last = ARRAY_SIZE(pool) - 1;
   CHECK(pool_maps[last] == 1);
   powervr_transfer_cache_evict_bo(&ctx, &pool[last]);
   CHECK(!pool_maps[last] && ctx.idle_map_bytes == before - 4 * MIB);
   check_budget(&ctx);

   /* Small mappings are still limited by the number of slots. */
   for (unsigned i = 0; i < ARRAY_SIZE(pool); i++) {
      powervr_transfer_cache_evict_bo(&ctx, &pool[i]);
      upload_glyph(&ctx, i, 64);
      check_budget(&ctx);
   }
   CHECK(ctx.idle_map_bytes == ARRAY_SIZE(ctx.idle_maps) * pool[0].size);

   const int fd = last_export_fd;
   CHECK(fcntl(fd, F_GETFD) != -1);
   powervr_transfer_cache_fini(&ctx);
   CHECK(!ctx.idle_map_bytes && count_maps == count_unmaps);
   CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
   check_budget(&ctx);
   CHECK(!failed);

   /* A large private texture and a 1 MiB upload don't both fit. Keep
    * the large mapping hot without skipping ordering or sync epochs.
    */
   reset();
   for (unsigned i = 0; i < 10; i++) {
      upload_glyph(&ctx, 0, 2000);
      upload_glyph(&ctx, 1, 512);
      CHECK(pool_maps[0] == 1 && !pool_maps[1]);
      check_budget(&ctx);
   }
   CHECK(count_order == 20 && count_maps == 11 && count_exports == 11 && count_unmaps == 10);

   /* A second miss without reuse can reclaim the large mapping. */
   upload_glyph(&ctx, 1, 512);
   CHECK(!pool_maps[0] && pool_maps[1] == 1);
   shared = true;
   upload_glyph(&ctx, 0, 2000);
   CHECK(!pool_maps[0] && pool_maps[1] == 1);
   check_budget(&ctx);
   powervr_transfer_cache_fini(&ctx);
   CHECK(!failed && count_maps == count_unmaps);
   check_budget(&ctx);

   /* S (1 MiB) and A (12 MiB) fit. B (8 MiB) cannot coexist with A,
    * so bypass B without evicting S first, even on repeated cycles.
    */
   reset();
   for (unsigned i = 0; i < 10; i++) {
      upload_glyph(&ctx, 0, 512);
      upload_glyph_rect(&ctx, 1, 2048, 1536);
      upload_glyph_rect(&ctx, 2, 2048, 1024);
      CHECK(pool_maps[0] == 1 && pool_maps[1] == 1 && !pool_maps[2]);
      CHECK(ctx.idle_map_bytes == 13 * MIB);
      check_budget(&ctx);
   }
   CHECK(count_order == 30 && count_maps == 12 && count_exports == 12 && count_unmaps == 10);

   /* A 4 MiB replacement fits beside a just-used A by evicting only S. */
   upload_glyph_rect(&ctx, 1, 2048, 1536);
   upload_glyph(&ctx, 3, 1024);
   CHECK(!pool_maps[0] && pool_maps[1] == 1 && pool_maps[3] == 1);
   CHECK(ctx.idle_map_bytes == POWERVR_IDLE_MAP_TOTAL_BYTES);
   check_budget(&ctx);
   powervr_transfer_cache_fini(&ctx);
   CHECK(!failed && count_maps == count_unmaps);
   check_budget(&ctx);
   free(pool_backing);
}

int main(void)
{
   uint64_t v = 1, sentinel = UINT64_MAX / 2 + 1;
   CHECK(powervr_mul64(0, UINT64_MAX, &v) && !v);
   CHECK(powervr_mul64(UINT64_MAX, 1, &v) && v == UINT64_MAX);
   CHECK(powervr_add64(UINT64_MAX, 0, &v) && v == UINT64_MAX);
   v = sentinel;
   CHECK(!powervr_mul64(2, UINT64_MAX / 2 + 1, &v) && v == sentinel);
   CHECK(!powervr_add64(UINT64_MAX, 1, &v) && v == sentinel);
   v = 7;
   CHECK(powervr_mul64(v, v, &v) && v == 49);
   CHECK(powervr_add64(v, v, &v) && v == 98);
   check_buffer_map_cache();
   check_idle_map_budget();
   struct powervr_screen screen = {0};
   struct powervr_context ctx = {.screen = &screen};
   struct powervr_resource res = {.bo = &mock_bo};
   CHECK(powervr_layout_init(&res.layout, PIPE_FORMAT_R8_UNORM, 8, 8, 1, 2, 1,
                              true, 4, 1));
   res.base.target = PIPE_TEXTURE_2D_ARRAY;
   res.base.width0 = res.base.height0 = 8;
   res.base.depth0 = 1;
   res.base.array_size = 2;
   res.base.last_level = 1;
   pipe_reference_init(&res.base.reference, 1);
   const struct pipe_box box = {.x = 1, .y = 1, .z = 1, .width = 2, .height = 2, .depth = 1};
   const struct pipe_box sub = {.x = 1, .y = 0, .width = 1, .height = 1, .depth = 1};
   const uint64_t off = powervr_layout_element_offset(&res.layout, 1, 1, 0, 2, 1);
   struct pipe_transfer *transfer;
   reset();
   uint8_t *map = powervr_resource_map(&ctx.base, &res.base, 1,
      PIPE_MAP_WRITE | PIPE_MAP_FLUSH_EXPLICIT, &box, &transfer);
   CHECK(map && !count_order && count_maps == 1 && !count_dma);
   memset(map, 0x88, 4);
   CHECK(backing[off] == 0x11);
   powervr_transfer_flush_region(&ctx.base, transfer, &sub);
   CHECK(count_order == 1 && count_dma == 2 && backing[off] == 0x88);
   CHECK(last_write && !last_dontblock && last_reason == POWERVR_WAIT_UPLOAD);
   CHECK(backing[powervr_layout_element_offset(&res.layout, 1, 1, 0, 1, 1)] == 0x11);
   CHECK(backing[powervr_layout_element_offset(&res.layout, 1, 0, 0, 2, 1)] == 0x11);
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(count_order == 1 && count_unmaps == 1 && !failed);

   reset();
   CHECK(powervr_resource_map(&ctx.base, &res.base, 1,
      PIPE_MAP_WRITE | PIPE_MAP_FLUSH_EXPLICIT, &box, &transfer));
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(!count_order && !count_dma && count_unmaps == 1);

   reset();
   map = powervr_resource_map(&ctx.base, &res.base, 1, PIPE_MAP_WRITE, &box,
                             &transfer);
   CHECK(map && !count_order);
   memset(map, 0x99, 4);
   deny_order = true;
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(failed && count_order == 1 && !count_dma && backing[off] == 0x11 &&
          count_unmaps == 1);

   reset();
   deny_map = true;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 1, PIPE_MAP_WRITE, &box,
                               &transfer));
   CHECK(!transfer && count_maps == 1 && !count_order && !count_dma);

   reset();
   deny_staging = true;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 1, PIPE_MAP_WRITE, &box,
                               &transfer));
   CHECK(!transfer && count_maps == 1 && count_unmaps == 1 && !count_order &&
          !count_dma && !failed);

   reset();
   map = powervr_resource_map(&ctx.base, &res.base, 1, PIPE_MAP_WRITE, &box,
                             &transfer);
   CHECK(map && !count_order);
   memset(map, 0x99, 4);
   powervr_transfer_unmap(&ctx.base, transfer);
   CHECK(!failed && count_order == 1 && count_dma == 2 && backing[off] == 0x99);

   reset();
   deny_order = true;
   CHECK(!powervr_resource_map(&ctx.base, &res.base, 1,
                               PIPE_MAP_WRITE | PIPE_MAP_DONTBLOCK, &box,
                               &transfer));
   CHECK(!transfer && count_order == 1 && last_dontblock && !count_maps);

   for (unsigned i = 0; i < 4; i++) {
      reset();
      unsigned usage = PIPE_MAP_WRITE | PIPE_MAP_FLUSH_EXPLICIT;
      shared = i == 0;
      res.base.flags = i == 1 ? PIPE_RESOURCE_FLAG_MAP_PERSISTENT : 0;
      res.base.bind = i == 3 ? PIPE_BIND_SHARED : 0;
      if (i == 2)
         usage |= PIPE_MAP_READ;
      CHECK(powervr_resource_map(&ctx.base, &res.base, 1, usage, &box,
                                 &transfer));
      CHECK(count_order == 1);
      powervr_transfer_unmap(&ctx.base, transfer);
      CHECK(count_unmaps == 1 && !failed);
   }
   return 0;
}
