/* SPDX-License-Identifier: MIT */

/* Run real Gallium retirement, caching and winsys accounting without a GPU. */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>

#include "winsys/pvr_drm_private.h"
#include "powervr_batch.h"
#include "powervr_context.h"
#include "powervr_fence.h"
#include "powervr_screen.h"
#include "powervr_transfer.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
#define MIB (UINT64_C(1024) * 1024)

static struct pvr_drm drm;
static struct powervr_screen screen = { .drm = &drm };
static struct powervr_context a = { .screen = &screen }, b = { .screen = &screen };
static unsigned bo_creates, hwrt_creates, live_bo, live_fl, live_hwrt, vm_maps;
static unsigned bo_failures, hwrt_failures, waits, fence_id, signalled, live_fences;
static uint32_t hwrt_blocker;
static bool fence_error;

extern __typeof__(drmIoctl) __wrap_drmIoctl;
extern __typeof__(drmSyncobjCreate) __wrap_drmSyncobjCreate;
extern __typeof__(drmSyncobjDestroy) __wrap_drmSyncobjDestroy;
extern __typeof__(ioctl) __wrap_ioctl;

static int
fail(int err)
{
   errno = err;
   return -1;
}

int
__wrap_drmIoctl(int fd, unsigned long request, void *arg)
{
   CHECK(fd == drm.render_fd);
   switch (request) {
   case DRM_IOCTL_PVR_CREATE_BO:
      bo_creates++;
      if (bo_failures) {
         bo_failures--;
         return fail(ENOMEM);
      }
      ((struct drm_pvr_ioctl_create_bo_args *)arg)->handle = bo_creates;
      live_bo++;
      break;
   case DRM_IOCTL_PVR_CREATE_HWRT_DATASET:
      hwrt_creates++;
      if (hwrt_blocker)
         return fail(ENOMEM);
      if (hwrt_failures) {
         hwrt_failures--;
         return fail(ENOMEM);
      }
      ((struct drm_pvr_ioctl_create_hwrt_dataset_args *)arg)->handle = hwrt_creates;
      live_hwrt++;
      break;
   case DRM_IOCTL_PVR_CREATE_FREE_LIST:
      ((struct drm_pvr_ioctl_create_free_list_args *)arg)->handle = 1;
      live_fl++;
      break;
   case DRM_IOCTL_PVR_DESTROY_HWRT_DATASET:
      if (((struct drm_pvr_ioctl_destroy_hwrt_dataset_args *)arg)->handle == hwrt_blocker)
         hwrt_blocker = 0;
      live_hwrt--;
      break;
   case DRM_IOCTL_PVR_DESTROY_FREE_LIST: live_fl--; break;
   case DRM_IOCTL_GEM_CLOSE: live_bo--; break;
   case DRM_IOCTL_PVR_VM_MAP: vm_maps++; break;
   case DRM_IOCTL_PVR_VM_UNMAP: vm_maps--; break;
   case DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET:
      ((struct drm_pvr_ioctl_get_bo_mmap_offset_args *)arg)->offset = 0;
      break;
   default: CHECK(false);
   }
   return 0;
}

int
__wrap_drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   CHECK(fd >= 0 && !flags);
   *handle = ++fence_id;
   live_fences++;
   return 0;
}

int
__wrap_drmSyncobjDestroy(int fd, uint32_t handle)
{
   CHECK(fd >= 0 && handle && live_fences);
   live_fences--;
   return 0;
}

int
__wrap_ioctl(int fd, unsigned long request, ...)
{
   CHECK(fd >= 0 && request == DRM_IOCTL_SYNCOBJ_WAIT);
   va_list ap;
   va_start(ap, request);
   const struct drm_syncobj_wait *args = va_arg(ap, void *);
   va_end(ap);
   const uint32_t handle = *(const uint32_t *)(uintptr_t)args->handles;
   waits += args->timeout_nsec != 0;
   if (fence_error)
      return fail(EINVAL);
   return handle <= signalled || args->timeout_nsec ? 0 : fail(ETIME);
}

static struct powervr_framebuffer_state *
get_fb(struct powervr_context *ctx, unsigned width)
{
   return powervr_framebuffer_state_create(ctx, &(struct pipe_framebuffer_state){
      .width = width, .height = 480,
   });
}

static bool
arena(struct powervr_batch *batch, enum powervr_arena_heap heap, uint64_t bytes)
{
   struct powervr_pool_alloc alloc;
   return powervr_batch_arena_alloc(batch, heap, bytes, 64, &alloc);
}

static void
submit(struct powervr_context *ctx, struct powervr_framebuffer_state *fb)
{
   struct powervr_batch *batch = calloc(1, sizeof(*batch));
   CHECK(batch);
   batch->ctx = ctx;
   batch->fb = fb;
   batch->vis_slot = UINT32_MAX;
   powervr_batch_refs_init(batch);
   for (unsigned i = 0; i < POWERVR_ARENA_COUNT; i++)
      CHECK(arena(batch, i, 64));
   batch->fence = powervr_fence_create(ctx, false);
   CHECK(batch->fence);
   powervr_context_accept(ctx, batch);
}

static void
return_fb(struct powervr_context *ctx, unsigned width)
{
   struct powervr_framebuffer_state *fb = get_fb(ctx, width);
   CHECK(fb);
   powervr_framebuffer_state_unref(fb);
}

static void
clear_idle(void)
{
   powervr_idle_cache_fini(&screen);
   powervr_idle_cache_init(&screen);
}

static void
pressure(void)
{
   struct powervr_pool_alloc idle;
   CHECK(powervr_pool_alloc(&screen.general_pool, 64, 64, &idle));
   powervr_pool_alloc_unref(&idle);
   unsigned warm_bo = 0, warm_hwrt = 0;
   for (unsigned round = 0; round < 2; round++) {
      for (unsigned i = 0; i < 8; i++) {
         struct powervr_framebuffer_state *fb = get_fb(&a, 640 + i);
         CHECK(fb);
         submit(&a, fb);
      }
      signalled = fence_id;
      screen.resident_waterline_B = 512 * MIB;
      if (!round) {
         warm_bo = bo_creates;
         warm_hwrt = hwrt_creates;
      }
   }
   CHECK(warm_hwrt == 8 && hwrt_creates == warm_hwrt && bo_creates == warm_bo && !waits);
   CHECK(!list_is_empty(&screen.general_pool.blocks));
   powervr_context_reap_completed(&a);
   clear_idle();

   /* A signalled arena owner must be reaped before any trim. */
   struct powervr_batch temp = { .ctx = &a };
   screen.resident_waterline_B = 0;
   submit(&a, NULL);
   signalled = fence_id;
   screen.resident_waterline_B = 512 * MIB;
   unsigned before = bo_creates;
   CHECK(arena(&temp, POWERVR_ARENA_GENERAL, 64));
   CHECK(bo_creates == before && !waits && !list_is_empty(&screen.general_pool.blocks));
   powervr_batch_arena_release(&temp);
   powervr_pool_trim(&screen.general_pool);
}

static void
budget(void)
{
   drm.runtime.min_free_list_size = 11 * MIB;
   const uint64_t before = pvr_drm_resident_bytes(&drm);
   const uint64_t arena_bytes = screen.arena_cache.idle_bytes;
   return_fb(&a, 641);
   CHECK(screen.arena_cache.idle_bytes == arena_bytes);
   CHECK(screen.idle_dataset_gem_bytes == pvr_drm_resident_bytes(&drm) - before);
   CHECK(screen.idle_dataset_bytes == screen.idle_dataset_gem_bytes + 11 * MIB);
   return_fb(&a, 642);
   unsigned creates = hwrt_creates;
   return_fb(&b, 641); /* Cross-context reuse refreshes the LRU. */
   CHECK(hwrt_creates == creates);
   return_fb(&b, 643); /* B can admit a new dataset by evicting A's oldest. */
   CHECK(hwrt_creates == creates + 1 && screen.idle_dataset_count == 2);
   CHECK(screen.idle_dataset_bytes <= POWERVR_MAX_IDLE_DATASET_BYTES);
   return_fb(&a, 641);
   CHECK(hwrt_creates == creates + 1);
   return_fb(&a, 642);
   CHECK(hwrt_creates == creates + 2);
   drm.runtime.min_free_list_size = 25 * MIB;
   return_fb(&a, 646);
   CHECK(screen.idle_dataset_count == 2);
   clear_idle();
   drm.runtime.min_free_list_size = drm.runtime.max_free_list_size = UINT64_MAX;
   CHECK(!get_fb(&a, 640));
   screen.resident_waterline_B = UINT64_MAX - 1;
   CHECK(powervr_resident_above(&screen, UINT64_MAX));
   drm.runtime.min_free_list_size = 256 * 1024;
   drm.runtime.max_free_list_size = 32 * MIB;
   for (unsigned i = 0; i < 65; i++)
      return_fb(i == 64 ? &b : &a, 640 + i);
   CHECK(screen.idle_dataset_count == 64);
   clear_idle();

   drm.page_size = 64 * 1024;
   for (unsigned i = 0; i < DRM_PVR_HEAP_COUNT; i++)
      drm.heaps[i].page_size = drm.page_size;
   struct powervr_batch temp = { .ctx = &a };
   for (unsigned i = 0; i < 64; i++) {
      CHECK(arena(&temp, POWERVR_ARENA_GENERAL, POWERVR_ARENA_GENERAL_SIZE));
      CHECK(arena(&temp, POWERVR_ARENA_PDS, POWERVR_ARENA_PDS_SIZE));
      CHECK(arena(&temp, POWERVR_ARENA_USC, POWERVR_ARENA_USC_SIZE));
   }
   CHECK(arena(&temp, POWERVR_ARENA_GENERAL, POWERVR_ARENA_GENERAL_SIZE + 1));
   CHECK(!arena(&temp, POWERVR_ARENA_GENERAL, UINT64_MAX));
   powervr_batch_arena_release(&temp);
   CHECK(screen.arena_cache.idle_bytes == 6 * MIB);
   unsigned count = 0;
   for (unsigned i = 0; i < POWERVR_ARENA_COUNT; i++)
      count += screen.arena_cache.idle_count[i];
   CHECK(count == 96);
   clear_idle();
   drm.page_size = 4096;
   for (unsigned i = 0; i < DRM_PVR_HEAP_COUNT; i++)
      drm.heaps[i].page_size = drm.page_size;
}

static void
trim_before_wait(void)
{
   screen.resident_waterline_B = 0;
   return_fb(&a, 640);
   return_fb(&b, 641);
   for (unsigned i = 0; i <= POWERVR_PRESSURE_CREDIT_MAX_SUBMITTED; i++)
      submit(&a, NULL);

   struct powervr_batch temp = { .ctx = &a };
   CHECK(arena(&temp, POWERVR_ARENA_GENERAL, 64));
   powervr_batch_arena_release(&temp);
   const struct powervr_dataset *oldest =
      list_last_entry(&screen.idle_datasets, struct powervr_dataset, link);
   const uint64_t reclaim[] = {
      screen.arena_cache.idle_bytes,
      oldest->gem_size_B,
      screen.idle_dataset_gem_bytes - oldest->gem_size_B + 1,
   };
   const uint64_t request = 16 * MIB;
   const unsigned before = waits;
   for (unsigned i = 0; i < ARRAY_SIZE(reclaim); i++) {
      screen.resident_waterline_B = pvr_drm_resident_bytes(&drm) + request - reclaim[i];
      CHECK(arena(&temp, POWERVR_ARENA_GENERAL, request));
      CHECK(waits == before + (i == 2) && screen.idle_dataset_count == (i ? 1 : 2));
      if (!i)
         CHECK(!screen.arena_cache.idle_bytes);
      else
         CHECK(list_first_entry(&screen.idle_datasets, struct powervr_dataset, link)->width == 641);
      powervr_batch_arena_release(&temp);
   }
   signalled = fence_id;
   powervr_context_reap_completed(&a);
   clear_idle();
}

static void
cross_context_failure(void)
{
   screen.resident_waterline_B = 0;
   drm.runtime.min_free_list_size = 11 * MIB;
   struct powervr_framebuffer_state *active = get_fb(&a, 639);
   return_fb(&a, 640);
   struct powervr_framebuffer_state *fb = get_fb(&a, 641);
   CHECK(active && fb);
   hwrt_blocker = fb->rt->hwrt->handle;
   powervr_framebuffer_state_unref(fb);
   CHECK(screen.idle_dataset_count == 2);

   /* A has filled the budget. B's first allocation cannot succeed until
    * its failure purge destroys A's cached HWRTs, even at override zero.
    */
   const unsigned before = hwrt_creates;
   fb = get_fb(&b, 639);
   CHECK(fb && !hwrt_blocker && hwrt_creates == before + 2);
   CHECK(live_hwrt == 2 && !screen.idle_dataset_count);
   CHECK(fb->rt->hwrt->handle != active->rt->hwrt->handle);
   powervr_framebuffer_state_unref(fb);
   powervr_framebuffer_state_unref(active);
   clear_idle();
   drm.runtime.min_free_list_size = 256 * 1024;
}

static void
pressure_credit(void)
{
   screen.resident_waterline_B = 0;
   for (unsigned i = 0; i < 3; i++) {
      submit(&a, NULL);
      submit(&b, NULL);
   }
   screen.resident_waterline_B = MIB;
   const unsigned before = waits;
   struct powervr_framebuffer_state *fb = get_fb(&a, 650);
   CHECK(fb && screen.pressure_credit_B == fb->rt->size_B && waits == before);
   const uint32_t ds_credit = screen.pressure_credit_B;
   const uint32_t handle = fb->rt->hwrt->handle;
   powervr_framebuffer_state_unref(fb);
   CHECK(screen.pressure_credit_B == ds_credit);
   fb = get_fb(&b, 650);
   CHECK(fb && fb->rt->hwrt->handle == handle && fb->rt->pressure_credit_B == ds_credit);

   struct powervr_batch temp = { .ctx = &a }, other = { .ctx = &b };
   CHECK(arena(&temp, POWERVR_ARENA_GENERAL, 64));
   const uint32_t total_credit = ds_credit + POWERVR_ARENA_GENERAL_SIZE;
   const unsigned bos = bo_creates;
   CHECK(screen.pressure_credit_B == total_credit);
   powervr_batch_arena_release(&temp);
   CHECK(arena(&other, POWERVR_ARENA_GENERAL, 64));
   CHECK(bo_creates == bos && other.arena.owned->pressure_credit_B == POWERVR_ARENA_GENERAL_SIZE);

   /* Both re-leased objects still spend screen credit, so A cannot borrow
    * the whole budget again while B owns them.
    */
   CHECK(screen.pressure_credit_B == total_credit && waits == before);
   CHECK(arena(&temp, POWERVR_ARENA_GENERAL, POWERVR_PRESSURE_CREDIT_BYTES));
   CHECK(screen.pressure_credit_B == total_credit && waits == before + 1);
   powervr_batch_arena_release(&temp);
   powervr_batch_arena_release(&other);
   powervr_framebuffer_state_unref(fb);
   CHECK(screen.pressure_credit_B == total_credit);

   /* Release the failed reservation and purge the remaining idle credit
    * before retrying after one wait.
    */
   hwrt_failures = 1;
   const unsigned creates = hwrt_creates;
   fb = get_fb(&b, 651);
   CHECK(fb && hwrt_creates == creates + 2 && waits == before + 2);
   CHECK(!screen.pressure_credit_B && !screen.idle_dataset_count);
   powervr_framebuffer_state_unref(fb);
   signalled = fence_id;
   powervr_context_reap_completed(&a);
   powervr_context_reap_completed(&b);
   clear_idle();
}

static void
recovery(void)
{
   for (unsigned mode = 0; mode < 3; mode++) {
      screen.resident_waterline_B = 0;
      return_fb(&a, 641);
      struct powervr_framebuffer_state *pending = get_fb(&a, 640);
      CHECK(pending);
      const uint32_t handle = pending->rt->hwrt->handle;
      submit(&a, pending);
      const unsigned extras = mode == 2 ? POWERVR_PRESSURE_CREDIT_MAX_SUBMITTED : mode;
      for (unsigned i = 0; i < extras; i++)
         submit(&a, NULL);
      struct powervr_batch temp = { .ctx = &a };
      CHECK(arena(&temp, POWERVR_ARENA_GENERAL, 64));
      powervr_batch_arena_release(&temp);
      const unsigned before_waits = waits;
      screen.resident_waterline_B = mode ? MIB : 0;
      if (mode == 1) {
         /* A poll observation error cannot return still-owned storage. */
         fence_error = true;
         struct powervr_framebuffer_state *fb = get_fb(&a, 640);
         CHECK(fb && fb->rt->hwrt->handle != handle);
         const unsigned creates = bo_creates;
         CHECK(arena(&temp, POWERVR_ARENA_PDS, 64));
         CHECK(bo_creates == creates + 1 && waits == before_waits);
         CHECK(powervr_context_submitted_count(&a) == 2);
         powervr_batch_arena_release(&temp);
         powervr_framebuffer_state_unref(fb);
      }
      if (mode == 0) {
         /* No proactive pressure, but a real BO failure still purges. */
         bo_failures = 1;
         const unsigned creates = bo_creates;
         CHECK(arena(&temp, POWERVR_ARENA_GENERAL, POWERVR_ARENA_GENERAL_SIZE + 1));
         CHECK(bo_creates == creates + 2);
         powervr_batch_arena_release(&temp);
      } else {
         /* A preceding trim/wait doesn't spend the full purge and retry. */
         hwrt_failures = mode;
         const unsigned creates = hwrt_creates;
         struct powervr_framebuffer_state *fb = get_fb(&a, 650);
         CHECK(hwrt_creates == creates + 2 && !!fb == (mode == 1));
         powervr_framebuffer_state_unref(fb);
      }
      CHECK(waits == before_waits + 1 && !screen.arena_cache.idle_bytes);
      CHECK(screen.idle_dataset_count == (mode == 1));
      CHECK(powervr_context_submitted_count(&a) == (mode == 2 ? extras : mode * 2));
      fence_error = false;
      signalled = fence_id;
      powervr_context_reap_completed(&a);
      a.sync_failed = false;
      clear_idle();
   }
}

static void *
alloc(void *cookie, size_t size, size_t align, unsigned scope)
{
   return malloc(size);
}

static void
release(void *cookie, void *ptr)
{
   free(ptr);
}

int
main(void)
{
   drm.render_fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
   CHECK(drm.render_fd >= 0);
   drm.alloc = (struct pvr_drm_alloc){ .alloc = alloc, .free = release };
   drm.page_size = 4096;
   CHECK(!pvr_device_info_init(&drm.info, PVR_BVNC_PACK(22, 87, 104, 18)));
   drm.runtime.min_free_list_size = 50 * drm.page_size;
   drm.runtime.max_free_list_size = 32 * MIB;
   CHECK(!u_rwlock_init(&drm.bo_lock));
   util_sparse_array_init(&drm.bo_map, sizeof(struct pvr_drm_bo), 512);
   for (unsigned i = 0; i < DRM_PVR_HEAP_COUNT; i++) {
      struct pvr_drm_heap *heap = &drm.heaps[i];
      heap->drm = &drm;
      heap->page_size = drm.page_size;
      CHECK(!pthread_mutex_init(&heap->lock, NULL));
      util_vma_heap_init(&heap->vma_heap, (i + 1) * (1ULL << 32), 1ULL << 32);
   }
   CHECK(powervr_sync_init(&screen));
   powervr_fence_screen_init(&screen.base);
   a.base.screen = b.base.screen = &screen.base;
   list_inithead(&a.submitted);
   list_inithead(&b.submitted);
   powervr_pool_init(&screen.general_pool, &screen, DRM_PVR_HEAP_GENERAL, 4096, 64);
   powervr_pool_init(&screen.pds_pool, &screen, DRM_PVR_HEAP_PDS_CODE_DATA, 4096, 64);
   powervr_pool_init(&screen.usc_pool, &screen, DRM_PVR_HEAP_USC_CODE, 4096, 64);
   powervr_idle_cache_init(&screen);
   CHECK(powervr_global_fl_init(&screen));
   struct pvr_drm_bo *app;
   CHECK(!pvr_drm_bo_create(&drm, 1229 * MIB, drm.page_size, 0, &app));

   pressure();
   budget();
   trim_before_wait();
   cross_context_failure();
   pressure_credit();
   recovery();

   screen.base.fence_reference(&screen.base, &a.last_submit, NULL);
   screen.base.fence_reference(&screen.base, &b.last_submit, NULL);
   powervr_sync_fini(&screen);
   powervr_idle_cache_fini(&screen);
   CHECK(!screen.arena_cache.idle_bytes && !screen.idle_dataset_count &&
         !screen.idle_dataset_bytes && !screen.idle_dataset_gem_bytes);
   powervr_pool_fini(&screen.general_pool);
   powervr_pool_fini(&screen.pds_pool);
   powervr_pool_fini(&screen.usc_pool);
   pvr_drm_fl_destroy(screen.global_fl);
   CHECK(!pvr_drm_vma_unmap(screen.global_fl_vma));
   pvr_drm_vma_free(screen.global_fl_vma);
   pvr_drm_bo_unref(app);
   CHECK(!pvr_drm_resident_bytes(&drm) && !live_bo && !live_fl && !live_hwrt && !vm_maps && !live_fences);
   for (unsigned i = 0; i < DRM_PVR_HEAP_COUNT; i++) {
      CHECK(!drm.heaps[i].ref_count);
      util_vma_heap_finish(&drm.heaps[i].vma_heap);
      pthread_mutex_destroy(&drm.heaps[i].lock);
   }
   util_sparse_array_finish(&drm.bo_map);
   u_rwlock_destroy(&drm.bo_lock);
   close(drm.render_fd);
   return 0;
}
