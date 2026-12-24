# Copyright (c) 2026 vp4r project
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The SGX renderer for the machine in hw/arm; vp4r-vm puts it there. Shader
# arithmetic must not be contracted: the guest's rounds twice.
vp4r_gpu = declare_dependency(link_with: static_library('vp4r-gpu', files(
  'usse/decode.c', 'usse/program.c', 'usse/interp.c', 'usse/reflect.c',
  'usse/spirv.c', 'vk/client.c', 'vk/front.c', 'vk/gpu.c', 'vk/texture.c',
  'vk/worker.c',
), c_args: ['-ffp-contract=off'], build_by_default: false))

# Vulkan is in a process of its own, which loads it at run time: only its
# headers are needed.
executable('sgx-vulkan', files('vk/confine.c', 'vk/server.c', 'vk/vk.c'),
           dependencies: [cc.find_library('dl', required: false), cc.find_library('m')],
           build_by_default: false)
