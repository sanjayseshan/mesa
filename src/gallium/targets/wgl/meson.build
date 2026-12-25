# Copyright © Microsoft Corporation
# SPDX-License-Identifier: MIT

# NVX: extra link arguments for the WGL ICD only (Win98: pthread9x crtfix.o +
# -lpthread; NT 4.0: the user-mode compat object). Kept out of the cross file
# so they do not leak into Meson's compiler probes.
gallium_wgl_link_args = get_option('nvx-wgl-link-args')

wgl_def = custom_target(
  'gallium_wgl.def',
  input: 'gallium_wgl.def.in',
  output : 'gallium_wgl.def',
  command : gen_vs_module_defs_normal_command,
)

gallium_wgl_name = get_option('gallium-wgl-dll-name')
libgallium_wgl = shared_library(
  gallium_wgl_name,
  ['wgl.c', '../../../nvx/nvx_win32_xp_tick.c',
   '../../../nvx/nvx_icd_trace.c',
   '../../../nvx/nvx_winsys.c',
   '../../../nvx/nvx_winsys_win32.c',
   '../../../nvx/nvx_winsys_win9x.c',
   '../../../nvx/nvx_nouveau_device.c',
   '../../../nvx/nvx_nouveau_bo.c',
   '../../../nvx/nvx_nouveau_pushbuf.c',
   '../../../nvx/nvx_nouveau_screen.c',
   '../../../nvx/nvx_wgl_bridge.c'],
  vs_module_defs : wgl_def,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux, inc_wgl, inc_gallium_winsys, inc_gallium_winsys_sw, inc_gallium_drivers,
  ],
  link_whole : [libwgl],
  link_with : [
    libgallium, libglsl, libmesa, libwsgdi, libglapi_bridge, libglapi, libgalliumvl_stub,
  ],
  dependencies : [
    dep_ws2_32, idep_nir, idep_mesautil, driver_swrast,
    driver_d3d12, driver_zink, driver_nouveau, winsys_d3d12_wgl
  ],
  link_args : gallium_wgl_link_args,
  name_prefix : '',
  install : true,
)
libgallium_wgl_build_dir = meson.current_build_dir()

shared_glapi_lib = libgallium_wgl
