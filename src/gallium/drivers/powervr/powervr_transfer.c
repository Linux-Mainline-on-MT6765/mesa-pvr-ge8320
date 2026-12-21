/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#include "powervr_transfer.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "drm-uapi/dma-buf.h"

#include "pipe/p_context.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"

#include "winsys/pvr_drm.h"

#include "powervr_context.h"
#include "powervr_fence.h"
#include "powervr_resource.h"
#include "powervr_screen.h"

struct powervr_transfer {
   struct pipe_transfer base;

   struct powervr_resource *res;
   void *map;

   bool dma_sync;
   int dma_fd;
};

static inline struct powervr_transfer *
powervr_transfer(struct pipe_transfer *ptrans)
{
   return (struct powervr_transfer *)ptrans;
}

static void
powervr_transfer_dma_sync(struct powervr_transfer *trans, bool start)
{
   struct dma_buf_sync sync = {
      .flags = start ? (DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ)
                     : (DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ),
   };

   if (!trans->dma_sync || trans->dma_fd < 0)
      return;

   if (ioctl(trans->dma_fd, DMA_BUF_IOCTL_SYNC, &sync)) {
      /* Not every exporter supports implicit sync; the GPU wait already
       * ordered the data. Keep the descriptor usable.
       */
   }
}

static struct pipe_transfer *
powervr_transfer_create(struct pipe_context *pctx,
                        struct pipe_resource *pres,
                        unsigned level,
                        unsigned usage,
                        const struct pipe_box *box,
                        bool is_buffer)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct powervr_resource *res = powervr_resource(pres);
   struct powervr_transfer *trans;
   uint64_t offset;
   uint64_t size;
   int ret;

   trans = CALLOC_STRUCT(powervr_transfer);
   if (!trans)
      return NULL;

   pipe_resource_reference(&trans->base.resource, pres);
   trans->base.level = level;
   trans->base.usage = usage;
   trans->base.box = *box;
   trans->res = res;

   if (is_buffer) {
      trans->base.stride = 0;
      trans->base.layer_stride = 0;
      offset = box->x;
      size = box->width;
   } else {
      unsigned cpp = util_format_get_blocksize(pres->format);

      trans->base.stride = res->level[level].pitch;
      trans->base.layer_stride = res->level[level].layer_stride;
      offset = res->level[level].offset +
               (uint64_t)box->y * res->level[level].pitch +
               (uint64_t)box->z * res->level[level].layer_stride +
               (uint64_t)box->x * cpp;
      size = (uint64_t)box->height * res->level[level].pitch;
   }

   /* Any pending GPU writes must be visible before the CPU maps. */
   powervr_context_flush(ctx, NULL, 0);
   powervr_context_wait_on_bo(ctx, res->bo);

   ret = pvr_drm_bo_map(res->bo, NULL, &trans->map);
   if (ret) {
      pipe_resource_reference(&trans->base.resource, NULL);
      FREE(trans);
      return NULL;
   }

   trans->base.offset = offset;

   trans->dma_fd = -1;
   if (res->is_imported && pvr_drm_bo_export(res->bo, &trans->dma_fd) == 0)
      trans->dma_sync = true;

   powervr_transfer_dma_sync(trans, true);

   return &trans->base;
}

static void *
powervr_buffer_map(struct pipe_context *pctx,
                   struct pipe_resource *pres,
                   unsigned level,
                   unsigned usage,
                   const struct pipe_box *box,
                   struct pipe_transfer **transfer_out)
{
   struct pipe_transfer *trans =
      powervr_transfer_create(pctx, pres, level, usage, box, true);

   *transfer_out = trans;

   return trans ? (uint8_t *)powervr_transfer(trans)->map + trans->offset
                : NULL;
}

static void *
powervr_texture_map(struct pipe_context *pctx,
                    struct pipe_resource *pres,
                    unsigned level,
                    unsigned usage,
                    const struct pipe_box *box,
                    struct pipe_transfer **transfer_out)
{
   struct pipe_transfer *trans =
      powervr_transfer_create(pctx, pres, level, usage, box, false);

   *transfer_out = trans;

   return trans ? (uint8_t *)powervr_transfer(trans)->map + trans->offset
                : NULL;
}

static void
powervr_transfer_unmap(struct pipe_context *pctx,
                       struct pipe_transfer *ptrans)
{
   struct powervr_transfer *trans = powervr_transfer(ptrans);

   powervr_transfer_dma_sync(trans, false);

   if (trans->dma_fd >= 0)
      close(trans->dma_fd);

   pvr_drm_bo_unmap(trans->res->bo, false);

   pipe_resource_reference(&ptrans->resource, NULL);
   FREE(trans);
}

static void
powervr_buffer_subdata(struct pipe_context *pctx,
                       struct pipe_resource *pres,
                       unsigned usage,
                       unsigned offset,
                       unsigned size,
                       const void *data)
{
   struct pipe_box box = {
      .x = offset,
      .width = size,
      .height = 1,
      .depth = 1,
   };
   struct pipe_transfer *trans;
   void *map;

   map = powervr_buffer_map(pctx, pres, 0, usage | PIPE_MAP_WRITE, &box,
                            &trans);
   if (!map)
      return;

   memcpy(map, data, size);
   pctx->buffer_unmap(pctx, trans);
}

static void
powervr_texture_subdata(struct pipe_context *pctx,
                        struct pipe_resource *pres,
                        unsigned level,
                        unsigned usage,
                        const struct pipe_box *box,
                        const void *data,
                        unsigned stride,
                        uintptr_t layer_stride)
{
   struct pipe_transfer *trans;
   uint8_t *map;
   unsigned cpp = util_format_get_blocksize(pres->format);
   unsigned row_bytes = box->width * cpp;

   map = powervr_texture_map(pctx, pres, level, usage | PIPE_MAP_WRITE, box,
                             &trans);
   if (!map)
      return;

   for (unsigned y = 0; y < box->height; y++) {
      memcpy(map + (uint64_t)y * trans->stride,
             (const uint8_t *)data + (uint64_t)y * stride,
             row_bytes);
   }

   pctx->buffer_unmap(pctx, trans);
}

static void
powervr_resource_copy_region(struct pipe_context *pctx,
                             struct pipe_resource *dst,
                             unsigned dst_level,
                             unsigned dst_x,
                             unsigned dst_y,
                             unsigned dst_z,
                             struct pipe_resource *src,
                             unsigned src_level,
                             const struct pipe_box *src_box)
{
   struct pipe_transfer *src_trans, *dst_trans;
   uint8_t *src_map, *dst_map;
   unsigned cpp = util_format_get_blocksize(src->format);
   unsigned row_bytes = src_box->width * cpp;

   if (util_format_get_blocksize(dst->format) != cpp)
      return;

   src_map = powervr_texture_map(pctx, src, src_level, PIPE_MAP_READ,
                                 src_box, &src_trans);
   if (!src_map)
      return;

   struct pipe_box dst_box = {
      .x = dst_x,
      .y = dst_y,
      .z = dst_z,
      .width = src_box->width,
      .height = src_box->height,
      .depth = src_box->depth,
   };
   dst_map = powervr_texture_map(pctx, dst, dst_level, PIPE_MAP_WRITE,
                                 &dst_box, &dst_trans);
   if (!dst_map) {
      pctx->buffer_unmap(pctx, src_trans);
      return;
   }

   for (unsigned z = 0; z < src_box->depth; z++) {
      for (unsigned y = 0; y < src_box->height; y++) {
         memcpy(dst_map + (uint64_t)z * dst_trans->layer_stride +
                   (uint64_t)y * dst_trans->stride,
                src_map + (uint64_t)z * src_trans->layer_stride +
                   (uint64_t)y * src_trans->stride,
                row_bytes);
      }
   }

   pctx->buffer_unmap(pctx, dst_trans);
   pctx->buffer_unmap(pctx, src_trans);
}

static void
powervr_blit(struct pipe_context *pctx, const struct pipe_blit_info *info)
{
   struct pipe_box src_box = info->src.box;

   if (info->src.format != info->dst.format ||
       info->src.box.width != info->dst.box.width ||
       info->src.box.height != info->dst.box.height ||
       info->mask != PIPE_MASK_RGBA)
      return;

   powervr_resource_copy_region(pctx,
                                 info->dst.resource,
                                 info->dst.level,
                                 info->dst.box.x,
                                 info->dst.box.y,
                                 info->dst.box.z,
                                 info->src.resource,
                                 info->src.level,
                                 &src_box);
}

static void
powervr_flush_resource(struct pipe_context *pctx, struct pipe_resource *resource)
{
   struct powervr_context *ctx = powervr_context(pctx);
   struct powervr_resource *res = powervr_resource(resource);

   powervr_context_flush(ctx, NULL, 0);

   /* Publish the latest writer completion on the exported dma-buf before an
    * external consumer (Wayland) sees it. The KMD does not attach the writer
    * to the BO's reservation object, so use the implicit fence ioctl when the
    * exporter supports it.
    */
   if (!res->is_imported) {
      int fd;

      if (pvr_drm_bo_export(res->bo, &fd) == 0) {
         int fence_fd = -1;

         if (ctx->last_submit) {
            fence_fd = ctx->base.screen->fence_get_fd(ctx->base.screen,
                                                     ctx->last_submit);
         }

         if (fence_fd >= 0) {
            struct dma_buf_import_sync_file import = {
               .flags = DMA_BUF_SYNC_WRITE,
               .fd = fence_fd,
            };

            if (ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import)) {
               /* Unsupported: wait only at the external flush point. */
               powervr_fence_wait(ctx->screen,
                                  ctx->last_submit,
                                  OS_TIMEOUT_INFINITE);
            }
            close(fence_fd);
         }

         close(fd);
      }
   }
}

void powervr_transfer_init(struct pipe_context *pctx)
{
   pctx->buffer_map = powervr_buffer_map;
   pctx->texture_map = powervr_texture_map;
   pctx->buffer_unmap = powervr_transfer_unmap;
   pctx->texture_unmap = powervr_transfer_unmap;
   pctx->buffer_subdata = powervr_buffer_subdata;
   pctx->texture_subdata = powervr_texture_subdata;
   pctx->resource_copy_region = powervr_resource_copy_region;
   pctx->blit = powervr_blit;
   pctx->flush_resource = powervr_flush_resource;
}
