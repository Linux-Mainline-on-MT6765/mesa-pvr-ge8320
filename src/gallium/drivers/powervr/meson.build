# Copyright © 2026 Yassin Rezai
# SPDX-License-Identifier: MIT

libpowervr_files = files(
  'powervr_context.c',
  'powervr_fence.c',
  'powervr_resource.c',
  'powervr_screen.c',
)

libpowervr = static_library(
  'powervr',
  [libpowervr_files],
  include_directories : [
    inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
    inc_imagination, inc_powervr_compiler, inc_powervr_pdsc,
    libpowervr_pds_includes,
  ],
  c_args : [no_override_init_args],
  link_with : [
    libpowervr_drm,
    libpowervr_common,
    libpowervr_compiler,
    libpowervr_uscgen,
    libpowervr_pdsc,
    libpowervr_pdsc_precomp,
    libpowervr_pds,
  ],
  dependencies : [
    dep_csbgen, idep_nir, idep_mesautil, idep_pco_uscgen_programs_headers,
    dep_libdrm,
  ],
  gnu_symbol_visibility : 'hidden',
  pic : true,
)

driver_powervr = declare_dependency(
  compile_args : '-DGALLIUM_POWERVR',
  link_with : [
    libpowervr,
    libpowervrwinsys,
    libpowervr_drm,
    libpowervr_common,
    libpowervr_compiler,
    libpowervr_uscgen,
    libpowervr_pdsc,
    libpowervr_pdsc_precomp,
    libpowervr_pds,
  ],
  dependencies : [
    dep_csbgen, idep_nir, idep_mesautil, idep_pco_uscgen_programs_headers,
    dep_libdrm,
  ],
)
