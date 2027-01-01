# Copyright © 2018 Intel Corporation
# SPDX-License-Identifier: MIT

if not with_platform_windows
  test(
    'st_format_test',
    executable(
      'st_format_test',
      ['st_format.c'],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      link_with : [libmesa, libglapi, libgallium],
      dependencies : [idep_gtest, idep_mesautil],
    ),
    suite : ['st_mesa'],
  )
  test(
    'st_texture_test',
    executable(
      'st_texture_test',
      ['st_texture_test.c', main_api_exec_decl_h],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      link_with : [libmesa, libglapi, libgallium],
      dependencies : [idep_mesautil],
    ),
    suite : ['st_mesa'],
  )
endif
