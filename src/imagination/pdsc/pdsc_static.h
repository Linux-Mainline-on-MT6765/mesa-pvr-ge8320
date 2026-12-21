/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * SPDX-License-Identifier: MIT
 */

/* Firmware programs installed in the static data carveouts. Kept in the PDSC
 * layer so the Vulkan and Gallium frontends share one implementation without
 * either depending on the other.
 */

#ifndef PVR_PDSC_STATIC_H
#define PVR_PDSC_STATIC_H

#include <stdint.h>

/* Install the VDM sync USC/PDS program pair. Offsets are relative to the
 * start of each carveout mapping.
 */
void pvr_pdsc_static_vdm_sync(uint8_t *pds_map,
                             uint64_t pds_offset,
                             uint8_t *usc_map,
                             uint64_t usc_offset);

/* Install the end-of-tile PDS program at the given carveout offset. */
void pvr_pdsc_static_pixel_event(uint8_t *pds_map, uint64_t pds_offset);

#endif /* PVR_PDSC_STATIC_H */
