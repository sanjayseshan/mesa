# Copyright © 2021 Ilia Mirkin
# SPDX-License-Identifier: MIT

subdir('drm')
subdir('headers')
if with_nouveau_vk
  subdir('rust')
  subdir('nil')
  subdir('winsys')
  subdir('compiler')
endif
if with_tools.contains('drm-shim')
  subdir('drm-shim')
endif

if with_nouveau_vk
  subdir('mme')
  subdir('vulkan')
endif
