/* SPDX-License-Identifier: MIT */

#include "main/context.h"
#include "main/texgetimage.h"
#include "main/texobj.h"
#include "mesa/glapi/glapi/gen/api_exec_decl.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "state_tracker/st_cb_copyimage.h"
#include "state_tracker/st_cb_texture.h"
#include "state_tracker/st_context.h"
#include "state_tracker/st_texture.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"

#define CHECK(expr) do { \
   if (!(expr)) { \
      fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
      exit(EXIT_FAILURE); \
   } \
} while (0)

/* A linear Gallium resource with real per-level storage and refcounting. */
struct resource {
   struct pipe_resource base;
   size_t offset[MAX_TEXTURE_LEVELS];
   size_t size;
   uint8_t data[];
};

static size_t live_bytes, allocated_bytes;
static unsigned copies, staging_attempts;

static bool
format_supported(struct pipe_screen *screen, enum pipe_format format,
                 enum pipe_texture_target target, unsigned samples,
                 unsigned storage_samples, unsigned bind)
{
   return !util_format_is_compressed(format);
}

static unsigned
stride(const struct pipe_resource *r, unsigned level)
{
   return util_format_get_stride(r->format, u_minify(r->width0, level));
}

static struct pipe_resource *
resource_create(struct pipe_screen *screen, const struct pipe_resource *templ)
{
   if (templ->usage == PIPE_USAGE_STAGING) {
      staging_attempts++;
      return NULL; /* Use Mesa's software readback instead of mocking a blit. */
   }

   CHECK(templ->target == PIPE_TEXTURE_2D && templ->array_size == 1);
   CHECK(templ->last_level < MAX_TEXTURE_LEVELS);
   size_t offset[MAX_TEXTURE_LEVELS] = {0};
   size_t size = 0;
   for (unsigned l = 0; l <= templ->last_level; l++) {
      offset[l] = size;
      size += stride(templ, l) * u_minify(templ->height0, l);
   }

   struct resource *r = calloc(1, sizeof(*r) + size);
   CHECK(r);
   r->base = *templ;
   r->base.screen = screen;
   pipe_reference_init(&r->base.reference, 1);
   memcpy(r->offset, offset, sizeof(offset));
   r->size = size;
   live_bytes += size;
   allocated_bytes += size;
   return &r->base;
}

static void
resource_destroy(struct pipe_screen *screen, struct pipe_resource *r)
{
   struct resource *res = (struct resource *)r;
   live_bytes -= res->size;
   free(res);
}

static uint8_t *
pixels(struct pipe_resource *r, unsigned level, unsigned x, unsigned y)
{
   struct resource *res = (struct resource *)r;
   CHECK(level <= r->last_level);
   return res->data + res->offset[level] + y * stride(r, level) +
          x * util_format_get_blocksize(r->format);
}

static void *
texture_map(struct pipe_context *pipe, struct pipe_resource *r, unsigned level,
            unsigned usage, const struct pipe_box *box,
            struct pipe_transfer **out)
{
   CHECK(box->z == 0 && box->depth == 1);
   struct pipe_transfer *t = calloc(1, sizeof(*t));
   CHECK(t);
   t->resource = r;
   t->level = level;
   t->usage = usage;
   t->box = *box;
   t->stride = stride(r, level);
   t->layer_stride = t->stride * u_minify(r->height0, level);
   *out = t;
   return pixels(r, level, box->x, box->y);
}

static void
texture_unmap(struct pipe_context *pipe, struct pipe_transfer *transfer)
{
   free(transfer);
}

static void
copy_region(struct pipe_context *pipe, struct pipe_resource *dst,
            unsigned dst_level, unsigned x, unsigned y, unsigned z,
            struct pipe_resource *src, unsigned src_level,
            const struct pipe_box *box)
{
   CHECK(z == 0 && box->z == 0 && box->depth == 1);
   CHECK(src->format == dst->format);
   for (unsigned row = 0; row < box->height; row++)
      memcpy(pixels(dst, dst_level, x, y + row),
             pixels(src, src_level, box->x, box->y + row),
             util_format_get_stride(src->format, box->width));
   copies++;
}

static struct gl_texture_object
new_texture(GLenum min_filter)
{
   return (struct gl_texture_object) {
      .Target = GL_TEXTURE_2D, .TargetIndex = TEXTURE_2D_INDEX,
      .Sampler.Attrib.MinFilter = min_filter,
      .Attrib.MaxLevel = 1000,
   };
}

static void
init_image(struct gl_context *ctx, struct gl_texture_object *obj,
           struct gl_texture_image *image, unsigned level,
           unsigned w, unsigned h, GLenum internal_format, mesa_format format)
{
   image->TexObject = obj;
   image->Level = level;
   obj->Image[0][level] = image;
   _mesa_init_teximage_fields(ctx, image, w, h, 1, 0, internal_format, format);
}

static void
upload(struct gl_context *ctx, struct gl_texture_image *image,
       uint8_t *blocks, size_t size)
{
   st_CompressedTexImage(ctx, 2, image, size, blocks);
   CHECK(ctx->ErrorValue == GL_NO_ERROR && image->pt);
}

static void
check_mip_chain(struct gl_context *ctx, const char *name, unsigned w, unsigned h,
                GLenum internal_format, mesa_format format, bool baseline)
{
   struct gl_texture_object obj = new_texture(GL_NEAREST_MIPMAP_LINEAR);
   struct gl_texture_image images[MAX_TEXTURE_LEVELS] = {0};
   const unsigned levels = _mesa_get_tex_max_num_levels(GL_TEXTURE_2D, w, h, 1);
   const size_t base_bytes = w * h * 4;
   const size_t source_bytes = _mesa_format_image_size(format, w, h, 1);
   uint8_t *blocks = malloc(source_bytes), *readback = malloc(base_bytes);
   uint8_t *decoded = malloc(base_bytes), *gl_expected = malloc(base_bytes);
   CHECK(blocks && readback && decoded && gl_expected);
   for (size_t i = 0; i < source_bytes; i++)
      blocks[i] = (i * 13 + (i >> 7)) & 255;

   size_t chain_bytes = 0;
   for (unsigned l = 0; l < levels; l++)
      chain_bytes += u_minify(w, l) * u_minify(h, l) * 4;

   const size_t start_allocated = allocated_bytes;
   const unsigned start_copies = copies;
   init_image(ctx, &obj, &images[0], 0, w, h, internal_format, format);
   upload(ctx, &images[0], blocks, source_bytes);
   CHECK(obj.pt->last_level == 0 && live_bytes == base_bytes);
   CHECK(copies == start_copies);
   memcpy(decoded, pixels(obj.pt, 0, 0, 0), base_bytes);
   ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX] = &obj;
   _mesa_GetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, gl_expected);
   CHECK(ctx->ErrorValue == GL_NO_ERROR);

   for (unsigned l = 1; l < levels; l++) {
      unsigned lw = u_minify(w, l), lh = u_minify(h, l);
      init_image(ctx, &obj, &images[l], l, lw, lh, internal_format, format);
      upload(ctx, &images[l], blocks, _mesa_format_image_size(format, lw, lh, 1));
      CHECK(live_bytes == chain_bytes + (baseline ? base_bytes : 0));
      CHECK(allocated_bytes - start_allocated == chain_bytes + base_bytes);
      CHECK(copies - start_copies == !baseline);
   }
   CHECK((images[0].pt == obj.pt) == !baseline);
   CHECK(memcmp(pixels(images[0].pt, 0, 0, 0), decoded, base_bytes) == 0);
   printf("%s: base=%zu live-after-level-1-and-chain=%zu allocated=%zu copies=%u\n",
          name, base_bytes, live_bytes, allocated_bytes - start_allocated,
          copies - start_copies);

   /* Exercise the real readback entry points before any draw/finalize. */
   unsigned start_staging = staging_attempts;
   _mesa_GetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, readback);
   CHECK(ctx->ErrorValue == GL_NO_ERROR);
   CHECK(staging_attempts == start_staging);
   CHECK(memcmp(readback, gl_expected, base_bytes) == 0);
   _mesa_GetCompressedTexImage(GL_TEXTURE_2D, 0, readback);
   CHECK(ctx->ErrorValue == GL_NO_ERROR);
   CHECK(memcmp(readback, blocks, source_bytes) == 0);

   struct gl_texture_object dst = new_texture(GL_LINEAR);
   struct gl_texture_image dst_image = {0};
   init_image(ctx, &dst, &dst_image, 0, w, h, internal_format, format);
   CHECK(st_AllocTextureImageBuffer(ctx, &dst_image));
   st_CopyImageSubData(ctx, &images[0], NULL, 0, 0, 0,
                       &dst_image, NULL, 0, 0, 0, w, h, 1);
   CHECK(memcmp(pixels(dst.pt, 0, 0, 0), decoded, base_bytes) == 0);
   ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX] = &dst;
   _mesa_GetCompressedTexImage(GL_TEXTURE_2D, 0, readback);
   CHECK(ctx->ErrorValue == GL_NO_ERROR);
   CHECK(memcmp(readback, blocks, source_bytes) == 0);
   st_FreeTextureImageBuffer(ctx, &dst_image);
   pipe_resource_reference(&dst.pt, NULL);

   _mesa_test_texobj_completeness(ctx, &obj);
   CHECK(obj._MipmapComplete);
   CHECK(st_finalize_texture(ctx, ctx->st->pipe, &obj, 0));
   CHECK(live_bytes == chain_bytes && copies == start_copies + 1);
   ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX] = &obj;
   _mesa_GetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, readback);
   CHECK(ctx->ErrorValue == GL_NO_ERROR);
   CHECK(staging_attempts > start_staging);
   CHECK(memcmp(readback, gl_expected, base_bytes) == 0);
   ctx->Texture.Unit[0].CurrentTex[TEXTURE_2D_INDEX] = NULL;

   for (unsigned l = 0; l < levels; l++)
      st_FreeTextureImageBuffer(ctx, &images[l]);
   pipe_resource_reference(&obj.pt, NULL);
   CHECK(live_bytes == 0);
   free(gl_expected);
   free(decoded);
   free(readback);
   free(blocks);
}

static void
check_single_level(struct gl_context *ctx, const char *name, GLenum min_filter,
                   GLenum internal_format, mesa_format format,
                   unsigned w, unsigned h, unsigned bpp, bool render_target)
{
   struct gl_texture_object obj = new_texture(min_filter);
   struct gl_texture_image image = {0};
   obj._RenderToTexture = render_target;
   const size_t start_allocated = allocated_bytes;
   const unsigned start_copies = copies;
   init_image(ctx, &obj, &image, 0, w, h, internal_format, format);
   CHECK(st_AllocTextureImageBuffer(ctx, &image));
   CHECK(obj.pt == image.pt && obj.pt->last_level == 0);
   CHECK(live_bytes == w * h * bpp && allocated_bytes - start_allocated == live_bytes);
   CHECK(copies == start_copies);
   printf("%s: live=%zu allocated=%zu copies=0\n", name, live_bytes,
          allocated_bytes - start_allocated);
   st_FreeTextureImageBuffer(ctx, &image);
   pipe_resource_reference(&obj.pt, NULL);
   CHECK(live_bytes == 0);
}

int
main(int argc, char **argv)
{
   /* The optional argument runs the same test against the unmodified Mesa. */
   const bool baseline = argc == 2 && !strcmp(argv[1], "--baseline");
   CHECK(argc == 1 || baseline);
   struct pipe_screen screen = {
      .is_format_supported = format_supported,
      .resource_create = resource_create,
      .resource_destroy = resource_destroy,
   };
   struct pipe_context pipe = {
      .screen = &screen,
      .texture_map = texture_map,
      .texture_unmap = texture_unmap,
      .resource_copy_region = copy_region,
   };
   static struct gl_shared_state shared;
   static struct gl_context ctx;
   struct st_context st = {
      .ctx = &ctx, .screen = &screen, .pipe = &pipe,
      .bitmap.cache.empty = true,
   };
   ctx.st = &st;
   ctx.Shared = &shared;
   ctx.TexturesLocked = true;
   ctx.API = API_OPENGL_COMPAT;
   ctx.Version = 30;
   ctx.Const.MaxTextureSize = 4096;
   ctx.Extensions.EXT_texture_compression_s3tc = true;
   ctx.Extensions.EXT_texture_sRGB = true;
   ctx.Unpack.Alignment = ctx.Pack.Alignment = 1;
   _mesa_glapi_set_context(&ctx);

   check_mip_chain(&ctx, "DXT1 128x512", 128, 512,
                   GL_COMPRESSED_RGB_S3TC_DXT1_EXT, MESA_FORMAT_RGB_DXT1, baseline);
   check_mip_chain(&ctx, "sRGB DXT5 512x512", 512, 512,
                   GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, MESA_FORMAT_SRGBA_DXT5, baseline);
   check_single_level(&ctx, "render target", GL_NEAREST_MIPMAP_LINEAR, GL_RGBA8,
                      MESA_FORMAT_R8G8B8A8_UNORM, 256, 256, 4, true);
   check_single_level(&ctx, "NPOT UI", GL_LINEAR, GL_RGBA8,
                      MESA_FORMAT_R8G8B8A8_UNORM, 313, 151, 4, false);
   check_single_level(&ctx, "video luma plane", GL_LINEAR, GL_R8,
                      MESA_FORMAT_R_UNORM8, 320, 180, 1, false);
   check_single_level(&ctx, "base-only fallback", GL_NEAREST_MIPMAP_LINEAR,
                      GL_COMPRESSED_RGB_S3TC_DXT1_EXT, MESA_FORMAT_RGB_DXT1,
                      256, 256, 4, false);
   _mesa_glapi_set_context(NULL);
   return 0;
}
