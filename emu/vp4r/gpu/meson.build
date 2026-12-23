# The SGX renderer for the machine in hw/arm; vp4r-vm puts it there. Vulkan is
# loaded at run time, only its headers are needed. Shader arithmetic must not be
# contracted: the guest's rounds twice.
vp4r_gpu = declare_dependency(link_with: static_library('vp4r-gpu', files(
  'usse/decode.c', 'usse/program.c', 'usse/interp.c', 'usse/reflect.c',
  'usse/spirv.c', 'vk/front.c', 'vk/gpu.c', 'vk/texture.c', 'vk/vk.c',
), c_args: ['-ffp-contract=off'], build_by_default: false),
  dependencies: cc.find_library('dl', required: false))
