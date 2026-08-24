# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: MIT

files_sgx = files(
  'sgx_pipe.c',
  'sgx_screen.c',
  'sgx_context.c',
  'sgx_state.c',
  'sgx_shader.c',
  'sgx_sampler.c',
  'sgx_resource.c',
  'sgx_winsys.c',
  # the compiler: TGSI in, SGX535 machine code out
  'tgsi_parse.c',
  'tgsi_to_uir.c',
  'usse_ir.c',
  'usse_cg.c',
  'usse_isa.c',
  'usse-core.c',
  # the frame generators, reverse engineered and exercised on hardware
  'xpsb_frame.c',
  'xpsb_heap.c',
  'xpsb_pds.c',
  'xpsb_vidshader.c',
  'xpsb_pixel.c',
  'xpsb_yuv.c',
  'xpsb_shader.c',
)

libsgx = static_library(
  'sgx',
  files_sgx,
  gnu_symbol_visibility : 'hidden',
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux,
                         include_directories('.')],
  dependencies : [idep_mesautil],
  c_args : ['-DGALLIUM_SGX'],
)

driver_sgx = declare_dependency(
  compile_args : '-DGALLIUM_SGX',
  link_with : [libsgx],
)
