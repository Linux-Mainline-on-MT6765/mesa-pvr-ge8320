/* SPDX-License-Identifier: MIT */

#ifndef PVR_PIPELINE_CACHE_H
#define PVR_PIPELINE_CACHE_H

/**
 * \file pvr_pipeline_cache.h
 *
 * \brief Compiled shaders of a pipeline, and how they are cached.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pco/pco_data.h"
#include "util/mesa-blake3.h"
#include "vk_pipeline_cache.h"

#include "pvr_varying.h"

struct pvr_stats;

/* Stages are indexed VS (or CS), FS, then the native fragment variants. */
enum pvr_stage_slot {
   PVR_VS_SLOT = 0,
   PVR_CS_SLOT = PVR_VS_SLOT,
   PVR_FS_SLOT = 1,
   PVR_NATIVE_FS_SLOT = 2,
   PVR_STAGE_SLOT_COUNT = PVR_NATIVE_FS_SLOT + PVR_NATIVE_FS_COUNT,
};

/* A stage as handed from the compiler or the cache to the installer. */
struct pvr_stage_view {
   const pco_data *data; /* NULL if the stage doesn't exist. */
   const void *binary;
   size_t binary_size;
   const struct pvr_stats *stats;
};

struct pvr_native_fs_info {
   struct pvr_varying_state varyings;
   struct pvr_tex_fastpath_checks checks;
};

/* Everything that the installer needs from the compiler. */
struct pvr_pipeline_artifact {
   struct pvr_stage_view stages[PVR_STAGE_SLOT_COUNT];

   /* The PDS programs aren't kept: pvr_varying_state::p is always NULL. */
   struct pvr_varying_state varyings;
   struct pvr_native_fs_info native[PVR_NATIVE_FS_COUNT];

   bool is_compute;
   bool passthrough;
};

/* An artifact read back from the cache. The binaries, descriptor bindings and
 * XFB info are borrowed from the cache object.
 */
struct pvr_cached_pipeline {
   struct vk_pipeline_cache_object *object;
   struct pvr_pipeline_artifact artifact;
   pco_data data[PVR_STAGE_SLOT_COUNT];
};

extern const struct vk_pipeline_cache_object_ops *const
   pvr_pipeline_cache_import_ops[];

bool pvr_pipeline_cache_lookup(struct vk_pipeline_cache *cache,
                               const blake3_hash key,
                               struct pvr_cached_pipeline *cached);

void pvr_cached_pipeline_finish(struct vk_device *device,
                                struct pvr_cached_pipeline *cached);

void pvr_pipeline_cache_add(struct vk_device *device,
                            struct vk_pipeline_cache *cache,
                            const blake3_hash key,
                            const struct pvr_pipeline_artifact *artifact);

#endif /* PVR_PIPELINE_CACHE_H */
