# Copyright © 2026 Darwin on redwood contributors
# SPDX-License-Identifier: MIT
# AdrenoZero-Metal AIR -> NIR static library (Mesa 26.2 compatible)

files_libair = files(
  'air_bitcode.c',
  'air_bitcode.h',
  'air_layout.c',
  'air_metallib.c',
  'air_module.c',
  'air_module.h',
  'air_print.c',
  'air_stitch.c',
  'air_private.h',
  'air_to_nir.c',
  'air_intrinsics.c',
  'nir_air.h',
)

libair = static_library(
  'air',
  files_libair,
  include_directories : [inc_include, inc_src],
  c_args : [no_override_init_args],
  gnu_symbol_visibility : 'hidden',
  dependencies : [idep_nir, idep_mesautil],
  build_by_default : false,
)

idep_air = declare_dependency(
  dependencies : [idep_nir, idep_mesautil],
  link_with : libair,
  include_directories : include_directories('.'),
)
