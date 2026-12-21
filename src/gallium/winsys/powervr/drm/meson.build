# Copyright © 2026 Yassin Rezai
# SPDX-License-Identifier: MIT

libpowervrwinsys = static_library(
  'powervrwinsys',
  files('powervr_drm_winsys.c'),
  include_directories : [
    inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
  ],
  dependencies : [dep_libdrm, idep_mesautil],
  gnu_symbol_visibility : 'hidden',
  pic : true,
)
