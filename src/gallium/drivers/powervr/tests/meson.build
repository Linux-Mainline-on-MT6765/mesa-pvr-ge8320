# Copyright © 2026 Yassin Rezai
# SPDX-License-Identifier: MIT

powervr_pack_test = executable(
  'powervr_pack_test',
  'powervr_pack_test.c',
  include_directories : [
    '..',
    inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
    inc_imagination, inc_powervr_compiler, inc_powervr_pdsc,
    libpowervr_pds_includes,
  ],
  link_with : [libpowervr, libpowervr_drm, libpowervr_common, libgallium],
  dependencies : [dep_csbgen, idep_nir, idep_mesautil, dep_libdrm],
  c_args : [no_override_init_args],
)

test('powervr_pack',
     powervr_pack_test,
     suite : ['powervr'])
