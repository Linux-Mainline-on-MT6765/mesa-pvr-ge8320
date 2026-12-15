/*
 * Copyright © 2026 Imagination Technologies Ltd.
 * SPDX-License-Identifier: MIT
 */
#include "pvr_ycbcr.h"

#include "util/macros.h"

/* number of slots occupied */
#define PVR_YCBCR_SLOTS 9

struct pvr_ycbcr_csc_table_entry {
   uint16_t value[32];
} PACKED;

struct pvr_ycbcr_csc_table {
   struct pvr_ycbcr_csc_table_entry slots[PVR_YCBCR_SLOTS];
} PACKED;

/* clang-format off */
static const uint16_t RGB_IDENTITY[] = {
   0x0000, 0x1ffc, 0x0000,
   0x0000, 0x0000, 0x1ffc,
   0x1ffc, 0x0000, 0x0000,
   0x0000, 0x0000, 0x0000,
};

static const uint16_t YCBCR_IDENTITY_FULL[] = {
   0x0000, 0x1ffc, 0x0000,
   0x0000, 0x0000, 0x1ffc,
   0x1ffc, 0x0000, 0x0000,
   0xfff0, 0x0000, 0xfff0,
};

static const uint16_t YCBCR_IDENTITY[] = {
   0x0000, 0x253e, 0x0000,
   0x0000, 0x0000, 0x2469,
   0x2469, 0x0000, 0x0000,
   0xfdb9, 0xfdac, 0xfdb9,
};

static const uint16_t YCBCR_709_FULL[] = {
   0x1ffc, 0x1ffc, 0x1ffc,
   0x0000, 0xfa02, 0x3b5a,
   0x325e, 0xf107, 0x0000,
   0xe6d1, 0x0a7b, 0xe253,
};

static const uint16_t YCBCR_709[] = {
   0x253e, 0x253e, 0x253e,
   0x0000, 0xf92e, 0x4390,
   0x3957, 0xeef5, 0x0000,
   0xe101, 0x099b, 0xdbe4,
};

static const uint16_t YCBCR_601_FULL[] = {
   0x1ffc, 0x1ffc, 0x1ffc,
   0x0000, 0xf4fe, 0x38ad,
   0x2cd8, 0xe929, 0x0000,
   0xe994, 0x10ed, 0xe3a9,
};

static const uint16_t YCBCR_601[] = {
   0x253e, 0x253e, 0x253e,
   0x0000, 0xf378, 0x4085,
   0x330c, 0xe5ff, 0x0000,
   0xe426, 0x10f0, 0xdd6a,
};

static const uint16_t YCBCR_2020_FULL[] = {
   0x1ffc, 0x1ffc, 0x1ffc,
   0x0000, 0xfabd, 0x3c2d,
   0x2f2a, 0xedba, 0x0000,
   0xe86b, 0x0bc5, 0xe1ea,
};

static const uint16_t YCBCR_2020[] = {
   0x253e, 0x253e, 0x253e,
   0x0000, 0xfa02, 0x4481,
   0x35b1, 0xeb32, 0x0000,
   0xe2d4, 0x0b12, 0xdb6c,
};

/* GE8320: matrix values are S3.9 and offsets are signed half-code values.
 * For 8-bit inputs, full-range chroma is (C - 128) / 255; narrow-range
 * luma and chroma are (Y - 16) / 219 and (C - 128) / 224.  Applying the
 * BT.709, BT.601 and BT.2020 matrices and rounding respectively by 512 and
 * 510 gives these values. Identity chroma includes the shader's +0.5 bias.
 * The low 13 bits of each signed value are consumed by the hardware.
 */
static const int16_t ge8320_csc[PVR_YCBCR_SLOTS][12] = {
   { 0, 512, 0, 0, 0, 512, 512, 0, 0, 0, 0, 0 },
   { 0, 512, 0, 0, 0, 512, 512, 0, 0, -1, 0, -1 },
   { 0, 596, 0, 0, 0, 583, 583, 0, 0, -36, -37, -36 },
   { 512, 512, 512, 0, -96, 950, 806, -240, 0, -403, 168, -475 },
   { 596, 596, 596, 0, -109, 1082, 918, -273, 0, -496, 154, -578 },
   { 512, 512, 512, 0, -176, 907, 718, -366, 0, -359, 271, -454 },
   { 596, 596, 596, 0, -201, 1033, 817, -416, 0, -446, 271, -554 },
   { 512, 512, 512, 0, -84, 963, 755, -293, 0, -377, 188, -482 },
   { 596, 596, 596, 0, -96, 1097, 859, -333, 0, -467, 177, -586 },
};
/* clang-format on */

#define fill_slot(table, entry) \
   memcpy(&table->slots[PVR_YCBCR_SLOT_##entry].value, entry, sizeof(entry))

void pvr_setup_static_yuv_csc_table(uint8_t *map, uint64_t offset, bool csc_13bit)
{
   struct pvr_ycbcr_csc_table *table =
      (struct pvr_ycbcr_csc_table *)(&map[offset]);
   fill_slot(table, RGB_IDENTITY);
   fill_slot(table, YCBCR_IDENTITY_FULL);
   fill_slot(table, YCBCR_IDENTITY);
   fill_slot(table, YCBCR_709_FULL);
   fill_slot(table, YCBCR_709);
   fill_slot(table, YCBCR_601_FULL);
   fill_slot(table, YCBCR_601);
   fill_slot(table, YCBCR_2020_FULL);
   fill_slot(table, YCBCR_2020);
   if (csc_13bit) {
      for (unsigned s = 0; s < PVR_YCBCR_SLOTS; s++) {
         for (unsigned i = 0; i < 12; i++)
            table->slots[s].value[i] = ge8320_csc[s][i] & 0x1fff;
      }
   }
}
