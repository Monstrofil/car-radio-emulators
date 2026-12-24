# The SGX544 renderer

Shared with the VP4R machine, which has the same GPU. These are copies, taken
from its repository on 2026-12-24; fixes belong there first.

| Files | From | Source commit |
|---|---|---|
| `usse.h isa.h table.h numeric.h decode.c program.c interp.c reflect.c` | `emu/vp4r/gpu/usse/` | 5182871 (unchanged up to 1b7e273) |
| `front.h front.c texture.h texture.c sgx_gpu.h worker.h worker.c` | `emu/vp4r/gpu/vk/` | 1b7e273 |
| `../omap5_sgx.c`, `../omap5_sgx_gpu.c`, `../omap5_sgx.h` | `emu/vp4r/machine/vp4r_sgx*.[ch]` | 1b7e273 |
| `../../patches/0006*`, `0007*` | `emu/vp4r/patches/0005*`, `0006*` | 1b7e273 |
| `soft.c` | written for this machine | - |

Differences to the sources:

- `table.h`, `decode.c`, `interp.c`: KILL also with the bits this firmware's
  compiler sets (reported as "not known"), FPADD8/FPSUB8 saturate per byte,
  VTST compares the lowest byte of U8 operands.
- `front.c`: a comment. `sgx_gpu.h`: the path of an include.
- `omap5_sgx.c`: names, and no stop of the guest's clock while the renderer
  opens. `omap5_sgx_gpu.c`: always `soft.c`, no choice of a Vulkan device.

`soft.c` draws on the CPU, in the thread of `worker.c`, and implements the same
`sgx_gpu.h` as VP4R's Vulkan renderer; that can replace it without a change
to the machine.

Carried over from the review of the VP4R code: programs whose code was not
mapped are not kept (`soft.c` keeps none from one command to the next), a budget
of instructions per command, the first texels of PVRTC with 2 bits, and reports
of bits that are ignored.
