# Display and GPU in the VM

State on 2026-12-23, with `USA-ASO-8.4-QR-40.1.0`,
unmodified image.

| Stage | State |
|---|---|
| 1. DISPC scanout, console, VNC | done: test picture (`vp4r-vm test`), VNC handshake, and the splash below |
| 2. SGX init, `screen` stays up | done |
| 3. 3D rendering | the guest's shaders run on the host with Vulkan, see [gpu-renderer.md](gpu-renderer.md); checked with captures, **not yet in the running VM**. The pictures described below are from the stand-in that knows programs by their hash |
| 4. Touch | done: the HMI reacts to taps |

**What is on the screen.** About a minute into `vp4r-vm run` (idle host) the
unmodified firmware shows the disclaimer, first with "Loading...", then with
"Accept"; about 10 s later, or after a tap on it, the home screen. Looked at in
screendumps, on a clean disk and without `--shell`: home (both Apps pages),
Settings from the first to the last entry, Media, Climate, Controls, Phone and
the navigation's loading page. Measured against the firmware's own files:
the Uconnect logo, the CarLife icon and the loading page's globe are identical in
every opaque pixel, and the highlighted text has the theme's colour. The
screendumps show firmware content and stay outside the repository.

## Display path

`machine/vp4r_dss.c` (DISPC, 0x58001000): pipelines GFX, VID1-3; managers
LCD1-3 and TV; RGB16/RGB32/YUV422/NV12; nearest-neighbour scaling; global and
per-pixel alpha in z-order; 60 Hz vsync with GO-bit and interrupt. The console
shows the enabled manager. The firmware uses LCD3 at 1024x768.

`machine/vp4r_dmm.c` (DMM/TILER, 0x4e000000): PAT refill and the page-mode view
at 0x78000000 as a QEMU IOMMU region. **Not modelled:** the tiled 8/16/32-bit
views (0x60000000-0x77ffffff stay plain RAM), PAT rows 128-255, rotation.

`guest/scanout_test.py` (run by `vp4r-vm test`) maps a TILER page, programs two
planes and checks pixels of a screendump. It uses no firmware.

Interrupts: `screen` attaches 57 for the display and 53 for the GPU
(`pidin irqs`), that is SPI 25 and SPI 21, the crossbar defaults. The crossbar is
not modelled. With other lines `wfd` logs `omap_wait_vsync timedout` and the
clients stop drawing after the first frames.

## GPU: how it is emulated

The firmware's `pvrsrvinit` loads microcode into the SGX and the driver talks to
that microkernel through shared memory. `machine/vp4r_sgx.c` does not run the
microcode; it plays the microkernel:

1. a write of 1 to `EVENT_KICK`/`KICK1`/`KICK2` runs the model;
2. it reads the kernel address space through the two-level SGX MMU
   (directory in `BIF_DIR_LIST_BASE7`, 4 KiB pages);
3. it finds the driver's control block, sets `INIT_COMPLETE` and consumes the
   kernel command queue;
4. it completes the client commands (sync objects, status writes, read offset);
5. it raises the SW event interrupt.

A client command whose sync objects are not ready (a CPU-side operation is
pending) is not completed: the context waits and is retried on every later kick.
Before this, `GtfStatic` failed with "PVRSRVModifyCompleteSyncOps: Bad
Synchronisation State" after its first frames; with it the error is gone.

**One command per kick.** The client moves its write offset before it has written
the data that the command reads (a texture in its staging buffer), and kicks
afterwards. The model counts the kicks of a context and runs that many commands.
When it ran all that was queued, an upload sometimes copied the data of the one
before it.

**Giving structures back.** `SGXKickTA` (client library) takes a free "render
details" structure and a free block of 3D registers for each scene, three of each,
and marks them with 1 in a word that the GPU also sees. The microkernel has to
clear both words when the last kick of the scene is done. Without that the HMI
stopped after its third picture: its main thread waited in `SGXKickTA` for a free
structure, which looks like a thread blocked on `screen`, because the driver's
kernel part runs there. A context can have several scenes under way, with their
kicks interleaved; the address of the 3D register block tells them apart.

The watchdog of the driver reads 0xB10/0xB1C and resets the GPU if they stop
changing, so 0xB10 counts reads.

This is the level to build on: everything above it is the stock driver and
libraries, and no firmware file changes.

## Recovered structures

Sources: **S** = DDK source (below), **C** = seen in captured guest memory,
**B** = from the binaries of this build. "layout only" = derived from S, but the
field was zero in every capture.

Kernel heap control block (TA/3D control, at 0xf4003000 in this build):

| Offset | Field | Source |
|---|---|---|
| 0x00 | its own address (used to find it) | C |
| 0x04 | host control block | C |
| 0x08 | kernel CCB control `{write, read}`, indices mod 256 | S, C |
| 0x68 | kernel CCB, 256 entries of 32 bytes | S, C |

Kernel command: `{service address, cache control, data[6]}` (S, C). The service
address is a microkernel entry point, so it is specific to the build: 0x27f
GETMISCINFO, 0x101 transfer, 0x11b TA kick (C), 0x24e PROCESS_QUEUES (all data zero, after
completion interrupts; identified by comparison with `sgxutils.c`). 0x138 CLEANUP (type, address; the driver polls host
control +8 for complete|done, seen once the HMI destroys contexts). POWER: **not
recovered**, none seen yet; the model logs any unknown command as not implemented.

Host control block: +0 InitStatus (bit 0 init complete), +4 PowerStatus, +8
CleanupStatus (S). Only InitStatus is written.

GETMISCINFO reply: flags word (bit 0 ready), core revision 0x10105, core ID
0x01190000, DDK 0x10913 build 2291151, software core ID and revision (left 0),
build options 0x10062418, then structure sizes (B: constants in `pvrsrvinit.so`
and the comparison in `pvrsrv.so`).

Render and transfer context: +0x0c client CCB address, +0x10 its control
`{write, read}` byte offsets in a 64 KiB buffer (S, C).

`SGXMKIF_CMDTA` (first word = size, 1344 bytes here):

| Offset | Field | Source |
|---|---|---|
| 0x04 | flags: bit 0 first kick of a scene, bit 1 last kick | C |
| 0x38 | block of 3D registers; +0xf8 there: address of its "in use" word | C, B |
| 0x3c | HW sync list `{address of its "in use" word, count, sync objects}` of destinations | S, C |
| 0x50 | shared part; +4 TA status count, +8 3D status count | C |
| 0x50+0x0c, +0x1c, +0x2c | TA-TQ, 3D-TQ, TA/3D sync pairs | layout only |
| 0x50+0x44 | source sync count and objects | layout only |
| 0x50+0x348 | TA status `{address, value}` pairs | C |
| 0x50+0x448 | 3D status pairs | C |

`SGXMKIF_TRANSFERCMD` (size in the second word; shared part at 0xb4):

| Offset in shared | Field | Source |
|---|---|---|
| 0x00 | source sync count, then up to 8 objects | layout only |
| 0xc4 | destination sync count, then one object | C |
| 0xe0, 0xf0 | TA and 3D sync pairs | layout only |
| 0x100 | status count, then `{address, value}` pairs | C |

Sync object, 24 bytes: `{read pending, read complete address, write pending,
write complete address, read2 pending, read2 complete address}` (S). Completion
writes pending+1 to the complete address.

## How a picture is made without Vulkan

The renderer proper is described in [gpu-renderer.md](gpu-renderer.md), which also
has what is known by now of the state words. This section is about the stand-in,
`machine/vp4r_sgx_draw.c`, used with `VP4R_GPU=old` or without a Vulkan driver. It
runs no SGX program; it reads what the programs were given. All of this is from captures (C) of this build; names follow the DDK
where one exists. "Assumed" marks what is inferred and only checked by the
picture.

**Common.** A 24-bit PDS reference `x` points at `0xf0000000 + (x << 4)`. Every
render, transfers included, has a pixel event program. Its PDS data starts with
the DOUTU word `d`; the USSE code is at `0xf9000000 + ((d & 0xffffff) >> 1)`.
That code loads the output state with "load immediate" instructions (second word
bits 31:27 = 0x1f; value = `lo[20:0] | hi[8:4] << 21 | hi[17:12] << 26`):

| Code offset | Value |
|---|---|
| 0x08 | format: bits 27:26 layout (0 and 1: rows, 2: twiddled), bit 20: swap red and blue |
| 0x10 | target address |
| 0x18 | stride in pixel pairs, minus one |
| 0x28, 0x30 | top left and bottom right, `y << 12 \| x`, inclusive; bits above 23 are used for a twiddled target (seen: 0x11 for 32x32) |
| 0x48 | fill colour (in the fill programs) |

The pixel event data address is at +0x24 of `SGXMKIF_TRANSFERCMD`, and at +0x84
of the 3D register block that `SGXMKIF_CMDTA` +0x38 points to.

**Colour order.** Red is the lowest byte in textures (they hold the bytes of the
PNG files), in shader registers and in colours made from floats. The window
buffers have the format 0x00110000: bit 20 makes the back end swap red and blue,
and the display shows them as ARGB8888 (attributes 0x8e0008b9). A texture that is
rendered into has 0x04010000, like an upload: no swap. Not known: the order of the
packed colour in clears; only black and transparent were seen.

**Texture words.** Control word 1: type in bits 31:29 (0: twiddled, seen with one
32x32 texture; 4: rows padded to 32
texels; 6: stride texture), format in 28:24 (0x00 U8, 0x0c 8888), width-1 in
23:12, height-1 in 11:0. A stride texture's row length in bytes is
`(((c0 >> 16) & 0xff) * 4 + ((c0 >> 9) & 7) + 1) * 4` (assumed from five sizes). In renders a
fourth word follows the address; its bits 31:29 are 0 for 8888 and 7 for U8
textures (assumed: how a texel fills the register). Others are logged.

**Transfers.** The first command word had 0x8400 or 0x2400 for a fill, 0x02008100
for a copy and 0x04002400 for a composite of two layers (mask 0x06000000 =
"has sources", assumed). Sources are in a PDS data block in the first 64 KiB of
`0xf0000000` with `0x0a` as its second word, `{address, 0, control 0,
control 1}` at +0x18 and +0x28. The block is found by scanning, not through the
ISP state: assumed unique. Copies are unscaled; the second layer is blended
premultiplied over the first (**order not recovered**; 8-bit sources are copied
as they are).

**Renders.** The TA command's
+0x4d0 is the VDM control stream (ends with 0xc0000000). It is in a ring buffer: a
word with bits 31:30 = 0 between two commands is a link, the stream goes on at
the word times 4. It holds
`{PDS ref, 0x1a......}` state updates, `{PDS ref, 0x1.......}` for the vertex
constants, and draws `{0x81c0|count` (list), `0x91c0|count` (strip) or `0x8dc0|4`
(rectangle, corners in strip order)`, index list, ...}`, 6 words with the vertex
fetch reference in the fifth. A `{0x6f......, 0x1a......}` reference ends every
kick; it holds the target's size in tiles and is skipped.

- State block: `{state words address, count - 1}`. Bits of the first word select
  the groups that follow: ISP A, B and C (0x1, 0x2, 0x4), PDS data (0x40:
  secondary, size, primary), clip (0x80), viewport (0x100: x centre, x scale,
  y centre, y scale).
- Clip: `{enable << 31 | first x << 16 | last x, first y << 16 | last y}` in tiles
  of 32 pixels. It can only be coarser than the scissor.
- Scissor: mask draws (ISP A 0x07e00100) that shade nothing. With ISP C 0 they
  forbid, with 0x02000000 they allow the pixels they cover. The driver forbids the
  whole screen, then allows a rectangle; ISP A 0x07e00000, without a word C, over
  the whole screen ends the scissor. The mask holds for the later kicks of the
  scene. The model keeps one rectangle and logs what does not fit.
- ISP A bit 21: no colour is written. Seen between layers of the HMI with a
  triangle around the whole screen (a depth clear, assumed); depth is not modelled.
- Vertex fetch data: `{stream, ?, stride, ...}`, then the DOUTU word of the
  vertex program (USE code base 0xfe000000).
- Fragment programs: USE code base 0xf9000000; a textured one has
  `{control 0, control 1, address}` at +0x10 of the primary PDS data.

A program is identified by the FNV-1a hash of its first three instructions and
replaced by an operation in C. What each does is **inferred** from its inputs and
the picture, never decoded from its instructions.

| Hash | Stage | Taken to be | Seen in |
|---|---|---|---|
| 0xc23f61be | fragment | vertex colour (clear) | splash, HMI |
| 0x852b1689 | fragment | constant colour, 4 floats at word 10 | HMI |
| 0x59b803c4 | fragment | texture copy, no blending | HMI |
| 0x480819a7 | fragment | texture, source alpha over; opaque pixels checked against files | splash, HMI |
| 0x6836087e | fragment | 8-bit coverage times the vertex colour; checked against the theme's colour | splash, HMI |
| 0x27ce6741 | fragment | vertex colour, source alpha over | disclaimer's buttons |
| 0x475d46e9 | fragment | vertex colour, opaque; covered by a later draw where seen, so **not checked** | Controls, Phone |
| 0xd8aff790 | vertex | `{x, y, z, colour}` in pixels | splash, HMI (clear) |
| 0x245c854d | vertex | `{x, y}` in pixels | mask draws |
| 0x2c55c83b | vertex | `{x, y}` times a matrix (scale words 14, 11; offset 18, 19) | HMI |
| 0xbc659826 | vertex | `{x, y, u, v}`, then the viewport | HMI |

Seen but not drawn: vertex program 0x3e21e14b (stride 8, once, in the render
context with the offscreen texture).

The vertex program of the splash and the HMI (0x256af8ae) is recognised by its data: stride 0x4c,
constants word 2 = 2/255, translation in words 56 and 57, mapping
`((x + tx) * 3/2, (y + ty) * 2)`. **Assumed**: that matrix layout is not
recovered; with it all rectangles are as large as their textures.

Unknown programs, texture types and formats are logged (`-d unimp`) and not
drawn.

**Known to be wrong here:** layout 1 of the back end and layout 4 of textures are
tiles of 32x32 pixels, not rows. As both are taken for rows, the pictures are right
as long as only the GPU touches such a surface. Depth, blending and filtering are not
modelled. The HMI's Apps ring and the arrows of Nav are orange, which the image
program does with its vertex colour; the stand-in shows them grey and white.

## Capturing command streams

```sh
VP4R_SGX_CAPTURE=1 ./vp4r-vm run            # into the log folder
VP4R_SGX_CAPTURE=/tmp/cap ./vp4r-vm run     # on ext4, much faster; create the folder
```

leaves `cmdNN.bin` per kick (at most 64, or `VP4R_SGX_CAPTURE_MAX`;
`VP4R_SGX_CAPTURE_SKIP=N` leaves out the first N kicks): 8 command words, the 64 KiB register
file, then `{address, PTE, 4096 bytes}` for every mapped page of the kernel
directory (a page of zeros is written as its address with bit 0 set and no data). For a render or transfer kick, `cmdNN.client` has the same records
for the client's directory (physical address at context +0x08), 11-25 MB each.
The guest clock is stopped while they are written; without that, the stall made
`screen` clients crash. The files hold firmware code and data: never commit
them. They are taken before the command is completed.

## Who draws what (USA 40.1)

1. Transfers clear three frame buffers to black.
2. The splash process uploads its images with copies (the flag in bands of up to
   128 rows from one staging buffer).
3. It renders five rectangles into one of two window buffers.
4. `screen` composes by transfer: a fill, then a composite of two layers into the
   frame buffer.
5. `GtfStatic` renders the disclaimer and every page of the HMI into the same two
   window buffers (1024x768), which the display shows without a composition.
6. A second render context (0xf400ff80, the process was not looked up), a few
   minutes into the boot, renders black into an offscreen texture (0x1034b000, 1024x576) and copies that
   into its own window buffer (0x100a0000).

## Where the HMI stopped, and what it was not

Measured on 2026-12-23, over 322 s of guest time: after three pictures no render
came any more. A breakpoint in the guest had `GtfStatic`'s main thread in
`SGXKickTA`, waiting, with all three "render details" and all three 3D register
blocks marked as in use. Clearing the marks at the end of a scene cured it.

Ruled out on the way:

- the vsync rate: 60 Hz raised and acknowledged (about 598 in 10 s);
- the frame-done interrupt: only VSYNC3 is enabled in the mask, and flips work;
- `screen` not presenting the window `HMI_main`: what was taken for the splash of
  another process is the HMI's own first picture, in that window;
- a system state or an RH850 message that the HMI waits for.

## Provenance and licences

| Source | Used for | Licence |
|---|---|---|
| TI `omap5-sgx-ddk-linux`, tag `ti_imgddk_1.9.1.0` (git.ti.com), DDK 1.9 build 2253347 | structure layouts, queue and sync protocol, register offsets | dual MIT / GPL-2.0, compatible with QEMU |
| Linux v6.6 `drivers/gpu/drm/omapdrm` | DISPC and DMM register layout | GPL-2.0-only |
| this build's `pvrsrvinit.so`, `pvrsrv.so` | structure sizes, build options | operator-approved interoperability RE |

No code was copied from any of them; offsets and protocol facts were used. The
firmware's DDK build (2291151) is newer than the source (2253347), so every
layout needs a capture before it is relied on.

[Vita3K](https://github.com/Vita3K/Vita3K) (`vita3k/shader`) translates USSE
shaders of the SGX543 to SPIR-V. Its licence is GPL-2.0-or-later (`COPYING.txt`
and file headers, checked 2026-12-23), compatible with QEMU. What was taken
from it is listed in [usse.md](usse.md) and [gpu-renderer.md](gpu-renderer.md). It starts from GXM shader programs, so it helps with USSE decoding but
not with the hardware control stream, ISP/TSP state or PDS; whether its USSE2
decoder matches the SGX544 code here is unchecked.

## Open

- A composite of `screen` (first word 0x04002404) had no recognised source, once; not
  in four other logged runs. Its target was not on the display.
- The driver's seat symbol on the Controls page has a doubled row of pixels. The
  HMI draws `Control/HEAT_OFF_LeftBig.png`, 92x99, into 92x100 pixels; with the
  nearest texel one row must appear twice, and all 9200 pixels are as expected. The
  stretching is the firmware's, the hard edge is ours: texture word 0 (0x07fe1490)
  most likely asks for linear filtering (bits 10-13; the layout is that of the
  SGX543 as published by Vita3K, not measured here).

Not a fault: the icons without a name on the Apps page in the first minutes are
the firmware's placeholder `Applications/defaultIcon.png` (identical). The app
manager fills in the real ones later ("Backup Cam" and "Media").

## Programs the navigation needs

Vertex programs that are logged as not recognised with the Nav page open, with the
stride of their vertices, most frequent first: ca82fd4a (10), 93ce2e09 (22),
a310c420 (22), 2f5c2495 (6), a2bb1ebd (18), 14132639 (10), 61c1a1b7 (10), 5580efc0
(22), ae61e39f (22), a0a62598 (16), 69b81d77 (16), and once per boot 3e21e14b (8), in
another render context. Lines with e2ba14a5 and strides 18, 28 and 36 are draws
whose program was not found: that is the hash of 24 zero bytes. Fragment programs
are not listed, a draw stops at its vertex program. Beside them there are transfers
from a source that is not recognised and a twiddled one of 256x64.

## Next steps

1. Run it on a GPU again; since the limits it has run on lavapipe only.
