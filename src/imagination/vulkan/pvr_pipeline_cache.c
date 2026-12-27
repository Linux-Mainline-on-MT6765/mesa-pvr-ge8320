/* SPDX-License-Identifier: MIT */

/**
 * \file pvr_pipeline_cache.c
 *
 * \brief Caches the compiled shaders of whole pipelines.
 *
 * The payload is only ever read back by the build that wrote it: the driver
 * build id is part of the disk cache key, of pipelineCacheUUID and of the keys
 * of the objects. Structures are therefore stored as they are in memory, except
 * for their pointers.
 */

#include "pvr_pipeline_cache.h"

#include <assert.h>
#include <string.h>

#include "nir/nir_xfb_info.h"
#include "util/bitscan.h"
#include "util/blob.h"
#include "util/crc32.h"
#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_device.h"

#define PVR_PIPELINE_CACHE_MAGIC 0x50525650u /* "PVRP" */

/* What both the blob and the cache objects are aligned to. */
#define PAYLOAD_ALIGN VK_PIPELINE_CACHE_BLOB_ALIGN

static_assert(alignof(pco_data) <= PAYLOAD_ALIGN, "pco_data is over-aligned");

struct payload_header {
   uint32_t magic;
   uint32_t crc32; /* Of everything after this. */
   uint32_t size; /* Of the whole payload. */
   uint8_t stage_mask;
   uint8_t is_compute;
   uint8_t passthrough;
   uint8_t pad;
};
static_assert(sizeof(struct payload_header) % PAYLOAD_ALIGN == 0,
              "The payload has to stay aligned");

#define CRC32_START offsetof(struct payload_header, size)

struct pvr_pipeline_cache_object {
   struct vk_pipeline_cache_object base;
   blake3_hash key;
   size_t size;
   alignas(PAYLOAD_ALIGN) uint8_t payload[];
};

static bool slot_is_vertex(const struct pvr_pipeline_artifact *artifact,
                           unsigned slot)
{
   return slot == PVR_VS_SLOT && !artifact->is_compute;
}

static void write_aligned(struct blob *blob, const void *data, size_t size)
{
   blob_align(blob, PAYLOAD_ALIGN);
   blob_write_bytes(blob, data, size);
}

static const void *read_aligned(struct blob_reader *blob, size_t size)
{
   blob_reader_align(blob, PAYLOAD_ALIGN);
   return blob_read_bytes(blob, size);
}

static void write_stage(struct blob *blob,
                        const struct pvr_stage_view *stage,
                        bool is_vertex)
{
   pco_data data;
   memcpy(&data, stage->data, sizeof(data));

   /* Compile times are statistics, not part of the compiled shader. */
   memset(data.common.compile_times, 0, sizeof(data.common.compile_times));

   for (unsigned u = 0; u < ARRAY_SIZE(data.common.desc_sets); ++u)
      data.common.desc_sets[u].bindings = NULL;
   if (is_vertex)
      data.vs.xfb_info = NULL;

   write_aligned(blob, &data, sizeof(data));

   for (unsigned u = 0; u < ARRAY_SIZE(data.common.desc_sets); ++u) {
      const pco_descriptor_set_data *set = &stage->data->common.desc_sets[u];
      write_aligned(blob,
                    set->bindings,
                    set->binding_count * sizeof(*set->bindings));
   }

   if (is_vertex) {
      const nir_xfb_info *xfb = stage->data->vs.xfb_info;
      const uint32_t size = xfb ? nir_xfb_info_size(xfb->output_count) : 0;

      blob_write_uint32(blob, size);
      write_aligned(blob, xfb, size);
   }

   blob_write_uint32(blob, stage->binary_size);
   write_aligned(blob, stage->binary, stage->binary_size);
}

static bool read_stage(struct blob_reader *blob,
                       struct pvr_stage_view *stage,
                       pco_data *data,
                       bool is_vertex)
{
   const void *src = read_aligned(blob, sizeof(*data));
   if (blob->overrun)
      return false;

   memcpy(data, src, sizeof(*data));

   for (unsigned u = 0; u < ARRAY_SIZE(data->common.desc_sets); ++u) {
      pco_descriptor_set_data *set = &data->common.desc_sets[u];
      const size_t size = (size_t)set->binding_count * sizeof(*set->bindings);
      const void *bindings = read_aligned(blob, size);
      if (blob->overrun)
         return false;

      set->bindings = set->binding_count ? (void *)bindings : NULL;
   }

   if (is_vertex) {
      const uint32_t size = blob_read_uint32(blob);
      const nir_xfb_info *xfb = read_aligned(blob, size);
      if (blob->overrun)
         return false;

      if (size && (size < sizeof(*xfb) ||
                   size != nir_xfb_info_size(xfb->output_count))) {
         return false;
      }

      data->vs.xfb_info = size ? (void *)xfb : NULL;
   }

   const uint32_t binary_size = blob_read_uint32(blob);
   const void *binary = read_aligned(blob, binary_size);
   if (blob->overrun || !binary_size)
      return false;

   *stage = (struct pvr_stage_view){
      .data = data,
      .binary = binary,
      .binary_size = binary_size,
   };

   return true;
}

static void write_varyings(struct blob *blob,
                           const struct pvr_varying_state *varyings)
{
   struct pvr_varying_state state;
   memcpy(&state, varyings, sizeof(state));
   state.p = NULL;
   write_aligned(blob, &state, sizeof(state));
}

static bool read_varyings(struct blob_reader *blob,
                          struct pvr_varying_state *varyings)
{
   const void *src = read_aligned(blob, sizeof(*varyings));
   if (blob->overrun)
      return false;

   memcpy(varyings, src, sizeof(*varyings));
   return varyings->num_iterations <= ARRAY_SIZE(varyings->douti);
}

static bool write_payload(struct blob *blob,
                          const struct pvr_pipeline_artifact *artifact)
{
   struct payload_header header = {
      .magic = PVR_PIPELINE_CACHE_MAGIC,
      .is_compute = artifact->is_compute,
      .passthrough = artifact->passthrough,
   };

   for (unsigned slot = 0; slot < PVR_STAGE_SLOT_COUNT; ++slot) {
      if (artifact->stages[slot].data)
         header.stage_mask |= BITFIELD_BIT(slot);
   }

   blob_write_bytes(blob, &header, sizeof(header));

   u_foreach_bit (slot, header.stage_mask) {
      write_stage(blob,
                  &artifact->stages[slot],
                  slot_is_vertex(artifact, slot));
   }

   if (header.stage_mask & BITFIELD_BIT(PVR_FS_SLOT))
      write_varyings(blob, &artifact->varyings);

   u_foreach_bit (i, header.stage_mask >> PVR_NATIVE_FS_SLOT) {
      write_varyings(blob, &artifact->native[i].varyings);
      write_aligned(blob,
                    &artifact->native[i].checks,
                    sizeof(artifact->native[i].checks));
   }

   if (blob->out_of_memory || blob->size > UINT32_MAX)
      return false;

   header.size = blob->size;
   blob_overwrite_bytes(blob, 0, &header, sizeof(header));
   header.crc32 =
      util_hash_crc32(blob->data + CRC32_START, blob->size - CRC32_START);
   return blob_overwrite_bytes(blob, 0, &header, sizeof(header));
}

/* Accepts any input. Mesa's disk cache has its own checksum, but the data given
 * to vkCreatePipelineCache() doesn't.
 */
static bool read_payload(const void *payload,
                         size_t size,
                         struct pvr_pipeline_artifact *artifact,
                         pco_data data[static PVR_STAGE_SLOT_COUNT])
{
   struct payload_header header;
   struct blob_reader blob;

   memset(artifact, 0, sizeof(*artifact));

   if (size < sizeof(header))
      return false;

   blob_reader_init(&blob, payload, size);
   blob_copy_bytes(&blob, &header, sizeof(header));

   if (header.magic != PVR_PIPELINE_CACHE_MAGIC || header.size != size ||
       header.crc32 != util_hash_crc32((const uint8_t *)payload + CRC32_START,
                                       size - CRC32_START)) {
      return false;
   }

   if (!(header.stage_mask & BITFIELD_BIT(PVR_VS_SLOT)) ||
       header.stage_mask & ~BITFIELD_MASK(PVR_STAGE_SLOT_COUNT)) {
      return false;
   }

   artifact->is_compute = header.is_compute;
   artifact->passthrough = header.passthrough;

   u_foreach_bit (slot, header.stage_mask) {
      if (!read_stage(&blob,
                      &artifact->stages[slot],
                      &data[slot],
                      slot_is_vertex(artifact, slot))) {
         return false;
      }
   }

   if (header.stage_mask & BITFIELD_BIT(PVR_FS_SLOT) &&
       !read_varyings(&blob, &artifact->varyings)) {
      return false;
   }

   u_foreach_bit (i, header.stage_mask >> PVR_NATIVE_FS_SLOT) {
      struct pvr_native_fs_info *native = &artifact->native[i];
      if (!read_varyings(&blob, &native->varyings))
         return false;

      const void *checks = read_aligned(&blob, sizeof(native->checks));
      if (blob.overrun)
         return false;

      memcpy(&native->checks, checks, sizeof(native->checks));
      if (native->checks.count > ARRAY_SIZE(native->checks.refs))
         return false;
   }

   return blob.current == blob.end;
}

static struct pvr_pipeline_cache_object *
cache_object_create(struct vk_device *device,
                    const void *key,
                    const void *payload,
                    size_t size)
{
   struct pvr_pipeline_cache_object *object =
      vk_alloc(&device->alloc,
               sizeof(*object) + size,
               alignof(struct pvr_pipeline_cache_object),
               VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!object)
      return NULL;

   memcpy(object->key, key, sizeof(object->key));
   memcpy(object->payload, payload, size);
   object->size = size;
   vk_pipeline_cache_object_init(device,
                                 &object->base,
                                 pvr_pipeline_cache_import_ops[0],
                                 object->key,
                                 sizeof(object->key));
   return object;
}

static bool cache_object_serialize(struct vk_pipeline_cache_object *base,
                                   struct blob *blob)
{
   const struct pvr_pipeline_cache_object *object =
      container_of(base, struct pvr_pipeline_cache_object, base);

   blob_write_bytes(blob, object->payload, object->size);
   return true;
}

static void cache_object_destroy(struct vk_device *device,
                                 struct vk_pipeline_cache_object *base)
{
   vk_free(&device->alloc,
           container_of(base, struct pvr_pipeline_cache_object, base));
}

static struct vk_pipeline_cache_object *
cache_object_deserialize(struct vk_pipeline_cache *cache,
                         const void *key_data,
                         size_t key_size,
                         struct blob_reader *blob)
{
   struct vk_device *device = cache->base.device;
   struct pvr_pipeline_artifact artifact;
   const size_t size = blob->end - blob->current;

   if (key_size != sizeof(blake3_hash))
      return NULL;

   struct pvr_pipeline_cache_object *object =
      cache_object_create(device, key_data, blob_read_bytes(blob, size), size);
   if (!object)
      return NULL;

   pco_data *data = vk_alloc(&device->alloc,
                             sizeof(*data) * PVR_STAGE_SLOT_COUNT,
                             alignof(pco_data),
                             VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
   const bool valid = data &&
                      read_payload(object->payload, size, &artifact, data);
   vk_free(&device->alloc, data);

   if (!valid) {
      cache_object_destroy(device, &object->base);
      return NULL;
   }

   return &object->base;
}

static const struct vk_pipeline_cache_object_ops pvr_pipeline_cache_ops = {
   .serialize = cache_object_serialize,
   .deserialize = cache_object_deserialize,
   .destroy = cache_object_destroy,
};

const struct vk_pipeline_cache_object_ops *const
   pvr_pipeline_cache_import_ops[] = {
      &pvr_pipeline_cache_ops,
      NULL,
   };

/**
 * \brief Looks for the compiled shaders of a pipeline.
 *
 * \param[in,out] cache Pipeline cache, which falls back to the disk cache.
 * \param[in] key Hash of everything that affects the compiled shaders.
 * \param[out] cached The shaders. If found, it has to be finished by the
 * caller.
 * \return True if the shaders have been found.
 */
bool pvr_pipeline_cache_lookup(struct vk_pipeline_cache *cache,
                               const blake3_hash key,
                               struct pvr_cached_pipeline *cached)
{
   cached->object = vk_pipeline_cache_lookup_object(cache,
                                                    key,
                                                    sizeof(blake3_hash),
                                                    &pvr_pipeline_cache_ops,
                                                    NULL);
   if (!cached->object)
      return false;

   const struct pvr_pipeline_cache_object *object =
      container_of(cached->object, struct pvr_pipeline_cache_object, base);

   if (read_payload(object->payload,
                    object->size,
                    &cached->artifact,
                    cached->data)) {
      return true;
   }

   /* Objects are checked when they are created. */
   assert(!"Invalid cache object");
   pvr_cached_pipeline_finish(cache->base.device, cached);
   return false;
}

void pvr_cached_pipeline_finish(struct vk_device *device,
                                struct pvr_cached_pipeline *cached)
{
   if (cached->object)
      vk_pipeline_cache_object_unref(device, cached->object);
   cached->object = NULL;
}

/**
 * \brief Adds the compiled shaders of a pipeline to the memory and disk caches.
 *
 * Failing to do so isn't an error, the shaders are just not cached.
 */
void pvr_pipeline_cache_add(struct vk_device *device,
                            struct vk_pipeline_cache *cache,
                            const blake3_hash key,
                            const struct pvr_pipeline_artifact *artifact)
{
   struct pvr_pipeline_cache_object *object = NULL;
   struct blob blob;

   blob_init(&blob);
   if (write_payload(&blob, artifact))
      object = cache_object_create(device, key, blob.data, blob.size);
   blob_finish(&blob);

   if (!object)
      return;

   vk_pipeline_cache_object_unref(device,
                                  vk_pipeline_cache_add_object(cache,
                                                               &object->base));
}
