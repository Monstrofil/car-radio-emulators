# The SGX renderer

`gpu/vk/` draws what the guest's driver kicks: it decodes the control stream,
state words and PDS programs, runs the guest's own shaders, translated by
[`gpu/usse`](usse.md), with Vulkan on the host, and writes the finished target back
to guest memory. C11, no dependency on QEMU. `machine/vp4r_sgx.c` stays the microkernel
([graphics.md](graphics.md)) and hands its commands over through
`machine/vp4r_sgx_gpu.c`. For another machine see [below](#using-it-in-another-machine).

| File | |
|---|---|
| `front.c` | control stream, state blocks, PDS programs, texture words, pixel event, transfers |
| `texture.c` | layouts and formats of textures and targets, ETC1, PVRTC |
| `gpu.c` | scenes, masks, caches, draws, transfers |
| `worker.c` | all of it in a thread, one command at a time |
| `client.c`, `wire.h` | the way to the process with Vulkan; its limits |
| `server.c`, `vk.c`, `confine.c` | that process, `sgx-vulkan`: Vulkan, loaded with `dlopen`, and its confinement |
| `replay.c`, `capture.c`, `png.c` | `sgx-replay`: captures to PNG files |
| `tests/` | `make check`; a guest of their own, no firmware |

```sh
make -C gpu/vk [VULKAN=DIR] check       # DIR/usr/include/vulkan if not installed
gpu/vk/build/sgx-replay -o OUT CAPTURES # a picture per finished target
```

## Choosing the device

`VP4R_GPU=cpu` is lavapipe, `gpu` a GPU, and without one an error. `auto`, the
default, is the CPU: a GPU may be shared with other work, so it is used only if asked
for. A device needs Vulkan 1.3 with dynamic rendering, synchronization2 and
partially bound descriptors, robust buffer access, stores in vertex shaders, and
fragment shader pixel interlock; what is missing is printed. Without any usable
device the VM runs, the screen stays black, and a message says why. Compiled
pipelines are kept in `VP4R_GPU_CACHE` (`/disks/gpu-pipelines`), with a checksum.
`VP4R_GPU_VALIDATION=1` turns on the validation layer if the loader finds it.

`vp4r-vm` lets a GPU into the sandbox only for `run` and `test` with `VP4R_GPU=gpu`,
and only one: `VP4R_GPU_NODE`, or the first of `/dev/nvidia0` and `/dev/dri/renderD*`;
with NVIDIA also `/dev/nvidiactl`. Drivers and ICD files are in `/usr` and `/etc`,
which are there read-only anyway. **Not tried:** Mesa's hardware drivers, which may
also want parts of `/sys`; WSL.

## Two processes and a thread

The guest's shaders are programs of a stranger, and a GPU driver neither stops an
endless one in time nor survives every fault. So Vulkan is in a process that can be
killed, and everything that needs guest memory stays out of it:

```
QEMU main loop ── worker.c ── gpu.c ── client.c ══ socket + shared memory ══ sgx-vulkan
 microkernel       thread     parser, caches                                  vk.c
```

- **Main loop to thread.** One command at a time, in the order in which their sync
  objects allow. Status words, sync objects, the queue's offset and the interrupt
  follow when the pixels are in guest memory. So a texture that a queued command
  still reads is the guest's own affair, as with the chip: its driver waits for the
  read to be over before it writes there again.
- **Thread to process.** Draws go through a memory of 164 MiB as one packet per scene;
  the answer has pixels and a few numbers. The answer is not trusted: sizes are
  checked, and pixels are only pixels.
- **Reset, snapshot, exit.** Reset and exit give a command a second to end, a stop of
  the VM five; then the process is killed. A snapshot has the scenes under way.

Limits. What is over them is left out and logged, never waited for:

| | |
|---|---|
| a loop in a shader | 1024 turns, then the pixel is dropped |
| a program | 1024 instructions, 131072 words of SPIR-V |
| a submission | 4 thousand million instructions, estimated, on a GPU 250 million; larger draws are split by triangles, then by rows |
| a scene | 4 s on the device, 64 MiB of vertices and constants |
| the process | killed after 10 s without progress, or 30 s for a packet |
| interpreter | 16 million steps for a command |
| memory of the device | 400 MiB, of it 192 MiB textures and 128 MiB scenes under way |
| kept | 512 pipelines, 256 programs, the least used go first |

After a kill or a crash a scene of one kick is drawn again, unless it was what took
the time; the guest gets its completion in any case, and the target keeps its old
contents. The first new process comes at once, later ones after pauses that double
from half a second to 30 s, and start again from none after 10 good seconds. It
never stops trying. Running out of memory is not a loss: textures are dropped and
the command is done once more.

What the process can still reach: the GPU, if it is to draw on one, as far as the
kernel's driver lets it, CPU time, and reading libraries, driver settings, `/proc` and `/sys`. It has no
network, starts nothing, writes no files, and has none of the guest's memory, disks
or keys (Landlock and seccomp; without Landlock in the kernel a message says so). It
dies with QEMU.

## How it draws

- One scene per block of 3D registers, up to 16 at a time. Its kicks are recorded
  as they come; the last one submits, waits and writes the target back.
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
9:8 2D, projected, cube (V), 15:12 varying (0-9 coordinates, a and b colours, d the
pixel's position: C, its meaning V),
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

**YUV textures** (C, from the start animation): bit 31 of the first word with format 16
is a plane of Y and one of half the size with pairs of U and V. Order 1 is U first (C), 0
V first (A). That the second plane follows the first directly is C. The
factors are in the block of 3D registers, 0xb8 to 0xc4, 0xd8 and 0xe0. Which is which is
concluded from their values, those of BT.601. The texture is converted when it is
loaded, and then filtered; the chip probably does it the other way round (A). Orders 2
and 3, a second set of factors, are reported and not drawn.

**Pixel back end.** Format word: 31:28 0 8888 and 8 8 bits (C), 3 565, 4 1555,
5 4444 (B); 27:26 layout 0 rows, 1 tiles, 2 twiddled (C); 21:20 order: 0 is R, G, B, A
in memory, 1 is B, G, R, A (both C), 2 and 3 A.

Of a twiddled target the top byte of the first corner has the size of the whole
surface, height above width, each 16 << n (C; 0 for smaller ones: A). The navigation
fills textures and their mipmaps in bands this way.

**Twiddled order** (A): y is lowest. Pictures cannot tell, as long as only the GPU
writes such surfaces.

**Seen and not understood**, each logged once: bits 31 and 13 of a texture's fourth
word (bit 31 with all U8 textures), bit 53 of VPCK and VBW, the fourth word of the
pixel event program (another one in each context), iterator bits 25:24 and 11.

## Not supported, and reported

Point sprites and points, YUV formats but the one above, PVRTC-II, partial colour masks, masks that
are no rectangle, index offsets, vertex textures, texture state
in primary attributes, discard together with a depth or stencil test that can
fail, transfers that are not upright. None of them has been seen so far. Border
colours are drawn as clamping.

## Measured

2026-12-24, on a server that other work shared, so times are indicative.

**Captures**, 1191 commands of the start of the navigation, its map, and seven pages
of the HMI: all complete on lavapipe but one, a scene that began before its capture;
no draw left out. CarLife icon and Uconnect logo equal their files in every opaque
pixel.

**The VM on lavapipe**, 25 minutes and 23 rounds through the pages of the menu bar,
with a new route each time: 55,433 commands, 8912 scenes, nothing left out, no loss
of the process.

| | |
|---|---|
| a scene, median by quarter of the time | 26, 22, 25, 21 ms |
| 95 of 100 scenes, by quarter | 48, 28, 40, 38 ms |
| longest scene | 579 ms, in the first quarter |
| pictures in an animation | 13 in a second |
| tap to the first scene of the new page, median of 17 | 69 ms; 130 ms when the renderer had QEMU's lock |
| first scene after the start | 8.3 s; before 10.7 s |
| memory after the first round and at the end | QEMU 2225 and 2283 MiB, `sgx-vulkan` 523 and 535 MiB |

**What the second process costs.** Replaying the climate page 40 times took 2.5 s with
it and 3.1 s without, the map 5 times 8.4 and 11.4 s: the renderer prepares the next
kick while nothing waits for it, but drawing alone takes longer (map: 5.8 against
3.5 s). Handing a command to the thread holds QEMU's lock for up to 0.003 ms.

**Bad shaders and faults** (`test-abuse`, lavapipe): endless programs on four squares
of 64, 1024 and 2048 pixels end after 0.1, 2.0 and 4.1 s. While the process hangs,
stopping or resetting the VM takes 1 s.

**An NVIDIA RTX 4000 SFF Ada**, 306 captured commands of the seven pages and the map:
complete as on lavapipe, no draw left out; of 118 pictures 112 are the same byte for
byte, the others differ by 1 or 2 of 255 in at most 151 pixels. The longest submission
took 3.6 ms, the most video memory was 59 MiB. **Not tried there yet:** the whole start
of the navigation, endless programs, a killed process, the VM itself.

## Using it in another machine

`gpu/` knows the SGX and the driver's command formats, not the board. A machine has
to bring:

1. **The microkernel's part**: host control, the kernel queue, sync objects, status
   words, interrupts. `machine/vp4r_sgx.c` does it for the DRA74x; the register
   block's address, interrupt and clocks are the machine's. The 3D status words are
   in every kick of a scene but written only for the last: the driver frees
   textures by them.
2. **Guest memory** as `SgxHost`: `read` and `write` at the client's device virtual
   addresses, through the page directory of the command's context, and `log`. They
   are called in the renderer's thread. They must not need a lock that whoever
   waits for the thread can hold; `vp4r_sgx_gpu.c` therefore lets only RAM pass.
3. **The fields of a command** as `SgxRender` or `SgxTransfer`; `sgx_gpu.h` says
   where each comes from. The sixteen USE code base registers are copied when the
   command starts.
4. **The order**: `sgx_worker_start()` when the command's sync objects are ready,
   `done` in the thread when it is over, `sgx_worker_wait()` then returns at once.
   Tell the guest of the completion only after that.
5. **The ends**: `sgx_worker_reset()`, `_drop()` when the driver cleans up a context
   or a block of 3D registers, `_save()` and `_load()` for snapshots, `_free()` at
   exit.
6. **The build**: `gpu/meson.build` in QEMU, or the Makefile without: C11, the
   Vulkan 1.3 headers, a kernel with memfd and seccomp, at run time `libvulkan.so.1`
   and Mesa's lavapipe. `sgx-vulkan` has to be beside the program, or
   `SgxOptions.server` says where. `.compiler` stays NULL.
7. **The device**: options that are all zero mean the CPU. Then no GPU's driver is
   loaded, unless `VK_ICD_FILENAMES` or `VK_DRIVER_FILES` names one, and none can be
   opened: only listing the devices would keep a GPU open while the VM runs. `SGX_DEVICE_GPU` is for a
   user who asks for it, on a card with nothing else to do, and a sandbox then has to
   let its nodes in, as `vp4r-vm` does.

`machine/vp4r_sgx_gpu.c`, 300 lines, is an example of 2 to 5.

One thread owns the renderer, so take `worker.h` and not `sgx_gpu.h`: the process
ends with the thread that has started it.

**The Ford SYNC 3** (OMAP5432, SGX544MP2, another build of the driver) draws its
pages with this directory unchanged: 746 captured commands of 17 folders, none left
out. Nothing in its commands speaks of the second core.

**Check first on another unit.** The offsets in `SGXMKIF_CMDTA` and `_TRANSFERCMD` are
of DDK 1.9 build 2291151; another driver may have others. The same goes for what the
driver generates (pixel event programs, state blocks, vertex fetch programs): what
differs is logged with its words. Captures in the format of
[graphics.md](graphics.md#capturing-command-streams) can be drawn offline with
`sgx-replay` before the machine is ready for it. **Not tried:** any
third driver.

## Licences

`gpu/vk` is GPL-2.0-or-later. From [Vita3K](https://github.com/Vita3K/Vita3K)
(commit 6559e5b7, GPL-2.0-or-later) come facts about texture words, formats and
channel orders (`vita3k/gxm`); no code. PVRTC, ETC1 and twiddling are written from
their public descriptions. The Vulkan headers (Apache-2.0 or MIT) are needed to
build and are not in the repository.
