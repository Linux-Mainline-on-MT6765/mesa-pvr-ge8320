# Copyright © 2022 Imagination Technologies Ltd.
# SPDX-License-Identifier: MIT

libpowervr_drm_files = files(
  'pvr_drm_bo.c',
  'pvr_drm_device.c',
  'pvr_drm_static.c',
  'pvr_drm_submit.c',
  'pvr_drm_sync.c',
)

libpowervr_drm = static_library(
  'powervr_drm',
  [libpowervr_drm_files],
  include_directories : [
    inc_include,
    inc_src,
    inc_imagination,
  ],
  link_with : [
    libpowervr_common,
    libpowervr_pdsc_precomp,
  ],
  dependencies : [
    dep_libdrm,
    dep_valgrind,
    idep_mesautil,
  ],
  c_args : [
    imagination_c_args,
    no_override_init_args,
  ],
  gnu_symbol_visibility : 'hidden',
  pic : true,
)
