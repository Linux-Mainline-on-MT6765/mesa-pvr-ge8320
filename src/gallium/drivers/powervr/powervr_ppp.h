/*
 * Copyright © 2026 Yassin Rezai
 * SPDX-License-Identifier: MIT
 */

#ifndef POWERVR_PPP_H
#define POWERVR_PPP_H

#include <stdbool.h>
#include <stdint.h>

#include "compiler/shader_enums.h"

/* TA state buffer words are appended here in the exact hardware wire order.
 * The returned count excludes the VDMCTRL_PPP_STATE0/1 wrapper.
 */
struct powervr_ppp_params {
   uint32_t tx;
   uint32_t ty;

   /* ROGUE_TA_OBJTYPE_* for this draw. */
   uint32_t objtype;

   uint32_t viewport[6];

   /* Fragment shader PDS addresses, heap relative. */
   uint32_t pds_shader_base;
   uint32_t pds_texunicode_base;
   uint32_t pds_varying_base;
   uint32_t pds_uniform_base;
   uint32_t pds_sizeinfo1;
   uint32_t pds_sizeinfo2;

   uint32_t vtxsize;
   uint32_t varying_f32_linear;
   uint32_t varying_f32_flat;
   uint32_t varying_f32_npc;
   uint32_t cullmode;
   uint32_t fs_passtype;

   /* Depth/stencil test state. */
   bool dbenable;
   bool dfbztestenable;
   uint32_t dcmpmode;
   uint32_t dwritedisable;
   uint32_t sref;

   uint32_t scmpmode;
   uint32_t sop1;
   uint32_t sop2;
   uint32_t sop3;
   uint32_t swmask;
   uint32_t scmpmask;

   bool fs_uses_z;
   bool fs_uses_w;
   bool has_psiz;
   uint32_t flatshade_vtx;
};

uint32_t powervr_ppp_pack_draw(uint32_t *dst,
                               const struct powervr_ppp_params *params);

/* Map a Gallium primitive to the ISP object type. */
uint32_t powervr_ppp_primitive_objtype(enum mesa_prim prim);

/* Three-word PPP terminate record: header + terminate0 + terminate1. */
uint32_t powervr_ppp_pack_terminate(uint32_t *dst, uint32_t tx, uint32_t ty);

#endif /* POWERVR_PPP_H */
