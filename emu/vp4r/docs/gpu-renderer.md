# The SGX renderer

`gpu/vk/` draws what the guest's driver kicks: it decodes the control stream,
state words and PDS programs, runs the guest's own shaders, translated by
[`gpu/usse`](usse.md), with Vulkan on the host, and writes the finished target back
to guest memory. C11, no dependency on QEMU; `sgx_gpu.h` is the interface.
`machine/vp4r_sgx.c` stays the microkernel ([graphics.md](graphics.md)) and hands
its commands over through `machine/vp4r_sgx_gpu.c`.

| File | |
|---|---|
| `front.c` | control stream, state blocks, PDS programs, texture words, pixel event, transfers |
| `texture.c` | layouts and formats of textures and targets, ETC1, PVRTC |
| `gpu.c` | scenes, masks, caches, draws, transfers |
| `vk.c` | Vulkan, loaded with `dlopen` |
| `replay.c`, `capture.c`, `png.c` | `sgx-replay`: captures to PNG files |
| `tests/` | `make check`; a guest of their own, no firmware |

```sh
make -C gpu/vk [VULKAN=DIR] check       # DIR/usr/include/vulkan if not installed
gpu/vk/build/sgx-replay -o OUT CAPTURES # a picture per finished target
```

## Choosing the device

`VP4R_GPU=auto` (default) takes a GPU, or lavapipe with a printed notice; `gpu` and
`cpu` insist on one of them; `old` imitates known programs without Vulkan, as does
a host without a usable driver. A device needs Vulkan 1.3 with dynamic rendering,
synchronization2 and partially bound descriptors, and fragment shader pixel
interlock; what is missing is printed. The compiled pipelines are kept in `VP4R_GPU_CACHE`
(`/disks/gpu-pipelines`). `VP4R_GPU_VALIDATION=1` turns on the validation layer if
the loader finds it.

`vp4r-vm` lets into the sandbox: `/dev/nvidiactl`, `/dev/nvidiaN` and
`/dev/dri/renderD*`. The drivers and ICD files are in `/usr` and `/etc`, which are
there read-only anyway. Measured with a driver 620 in this sandbox: NVIDIA needs the
first two and nothing else (no modeset, no uvm); lavapipe needs no device. **Not
tried:** Mesa's hardware drivers, which may also want parts of `/sys`; WSL.

## How it draws

- One scene per block of 3D registers, up to 16 at a time. Its kicks are recorded
  as they come; the last one submits, waits and writes the target back. Only then
  the machine tells the guest of the completion.
- The target is an image of 32-bit words in the *shader's* order. Fragment shaders
  read and write it under pixel interlock, which gives the destination read of the
  SGX in primitive order. The back end's format and order are applied when the
  image is written back, and the background object undoes them when a scene starts
  from existing contents.
- Vertex programs pull the attributes that the vertex fetch program describes
  from a buffer. Indices are rebased, so that only the vertices used are read.
- Mask draws are not drawn: their rectangles become scissors.
- Early depth and stencil tests, as the shader stores. A program that discards
  gets late tests, only where all tests pass anyhow; other cases are reported.
- Textures are cached by a hash of their contents, looked at again in every
  command: nothing has to tell the renderer that the guest wrote.
- Anything unknown is reported once with its words, and the draw is left out.

## State words

Evidence: **B** read in this build's `libImgGLESv2.so`, **C** seen in captures with
a right picture, **V** from Vita3K's description of the SGX543's textures only,
**A** assumed.

**PDS programs** (B, C). Data in two interleaved banks, then code up to
`0xaf000000`. Moves: low nibble 2 iterate, 3 copy memory, 4 texture state, 5 run
USSE code, 6 attribute; first operand index in bits 23:18, second in 17:12. Copy:
`(c & 0xff) + 1` words to register `c >> 8` (C). Vertex fetch: `0x67800072 | n << 8`
is index × stride, the stride in word n/2 of the second bank (C).

**Iterator word** (C unless noted): bits 3:0 coordinate to sample with (f: none),
9:8 2D, projected, cube (V), 15:12 varying (0-9 coordinates, a and b colours),
23:22 components - 1, 29:28 what the shader gets: 1 C10, 2 F16, 0 F32 (V) or, for
colours, U8.

**ISP words** (B; those marked are also in captures):

| Word | Bits |
|---|---|
| A | 31:28 line width - 1, 27:25 pass (0 opaque, 1 blended, 2 with discard, 3 mask, 4 punch-through) C, 24:22 depth function in GL's order C, 21 no colour C, 20 no depth write C, 11 two-sided, 9 B follows, 8 C follows, 7:0 stencil reference |
| B | 25:21 and 20:16 polygon offset, 15:12 colour mask |
| C | 27:25 stencil function, 24:22, 21:19, 18:16 operations, 15:8 and 7:0 masks; of a mask draw: bit 25 allows C |

**Texture words.** Second word: 31:29 layout: 0 twiddled, 2 cube (V), 3 rows padded
to 8 (V), 4 tiles of 32x32 (C), 6 rows with a stride (C); 28:24 format: 0 U8 and 12
U8x4 (C), the others V; 23:12 and 11:0 size - 1 (C). First word: wrap modes 5:3 and
8:6 (0 to 2 C, others V), filters 0x200, 0x400, 0x1000 (B), 20:17 mipmaps. Fourth
word: 30:28 order of the channels: 0, 1 and, for U8, 7 C, the others V; bit 31 with
F16 texels V.

**Pixel back end.** Format word: 31:28 0 8888 and 8 8 bits (C), 3 565, 4 1555,
5 4444 (B); 27:26 layout 0 rows, 1 tiles, 2 twiddled (C); 21:20 order: 0 is R, G, B, A
in memory, 1 is B, G, R, A (both C), 2 and 3 A.

**Twiddled order** (A): y is lowest. Pictures cannot tell, as long as only the GPU
writes such surfaces.

## Not supported, and reported

Point sprites and points, YUV formats, PVRTC-II, partial colour masks, masks that
are no rectangle, index offsets, vertex textures, texture state
in primary attributes, discard together with a depth or stencil test that can
fail, transfers that are not upright. None of them is in the captures so far.

## Measured

2026-12-24, 86 captured commands (32 renders in 9 scenes, 54 transfers, 333 draws)
from the disclaimer to the home page: all complete, no message of the validation
layer, and all 63 targets byte for byte the same on lavapipe and on an NVIDIA RTX
4000 SFF Ada. CarLife icon and Uconnect logo equal their files in every opaque pixel.

| Per scene, all kicks | lavapipe | NVIDIA |
|---|---|---|
| 1024x768, median (worst) | 27 (39) ms | 18 (22) ms |
| 1024x576, median (worst) | 8 (12) ms | 5 (9) ms |
| transfer, median (worst) | 0.6 (7) ms | 0.4 (6) ms |

The first scenes take up to 62 ms (lavapipe) and 18 ms (NVIDIA, with a filled
driver cache). Of an NVIDIA scene about 0.5 ms is the GPU; most is checking the
textures again for each kick. 108 MiB of video memory in use. The machine waits for
the renderer with QEMU's lock held.

**Not measured:** the VM itself with this renderer; its device model was checked
offline with the captured command queues.

## Licences

`gpu/vk` is GPL-2.0-or-later. From [Vita3K](https://github.com/Vita3K/Vita3K)
(commit 6559e5b7, GPL-2.0-or-later) come facts about texture words, formats and
channel orders (`vita3k/gxm`); no code. PVRTC, ETC1 and twiddling are written from
their public descriptions. The Vulkan headers (Apache-2.0 or MIT) are needed to
build and are not in the repository.
