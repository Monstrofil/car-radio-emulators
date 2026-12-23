# Display and GPU in the VM

State on 2026-12-23, with `USA-ASO-8.4-QR-40.1.0`,
unmodified image.

| Stage | State |
|---|---|
| 1. DISPC scanout, console, VNC | done: test picture (`vp4r-vm test`), VNC handshake, and the splash below |
| 2. SGX init, `screen` stays up | done |
| 3. 3D rendering | partly: transfer queue and the boot splash's textured rectangles. Nothing else is drawn |
| 4. Touch | not started |

**What is on the screen.** Two to four minutes into `vp4r-vm run` the unmodified
firmware's boot splash appears complete: the chequered flag, the Uconnect logo,
"IMPORTANT", the disclaimer and "Loading..." (seen in a screendump of the display
controller's output, 2026-12-23). The HMI's own renders (`GtfStatic`) are not
drawn, so no HMI screen has been seen. The screendumps show firmware content and
stay outside the repository.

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
| 0x3c | HW sync list `{?, count, sync objects}` of destinations | C |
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

## How a picture is made

`machine/vp4r_sgx_draw.c`. It runs no SGX program; it reads what the programs
were given. All of this is from captures (C) of this build; names follow the DDK
where one exists. "Assumed" marks what is inferred and only checked by the
picture.

**Common.** A 24-bit PDS reference `x` points at `0xf0000000 + (x << 4)`. Every
render, transfers included, has a pixel event program. Its PDS data starts with
the DOUTU word `d`; the USSE code is at `0xf9000000 + ((d & 0xffffff) >> 1)`.
That code loads the output state with "load immediate" instructions (second word
bits 31:27 = 0x1f; value = `lo[20:0] | hi[8:4] << 21 | hi[17:12] << 26`):

| Code offset | Value |
|---|---|
| 0x08 | pixel format and layout (only logged) |
| 0x10 | target address |
| 0x18 | stride in pixel pairs, minus one |
| 0x28, 0x30 | top left and bottom right, `y << 12 \| x`, inclusive |
| 0x48 | fill colour (in the fill programs) |

The pixel event data address is at +0x24 of `SGXMKIF_TRANSFERCMD`, and at +0x84
of the 3D register block that `SGXMKIF_CMDTA` +0x38 points to.

**Texture words.** Control word 1: type in bits 31:29 (4: rows padded to 32
texels; 6: stride texture), format in 28:24 (0x00 U8, 0x0c ARGB8888), width-1 in
23:12, height-1 in 11:0. A stride texture's row length in bytes is
`(((c0 >> 16) & 0xff) * 4 + ((c0 >> 9) & 7) + 1) * 4` (assumed from five sizes).

**Transfers.** The first command word had 0x8400 or 0x2400 for a fill, 0x02008100
for a copy and 0x04002400 for a composite of two layers (mask 0x06000000 =
"has sources", assumed). Sources are in a PDS data block in the first 64 KiB of
`0xf0000000` with `0x0a` as its second word, `{address, 0, control 0,
control 1}` at +0x18 and +0x28. The block is found by scanning, not through the
ISP state: assumed unique. Copies are unscaled; the second layer is blended
premultiplied over the first (**order not recovered**; 8-bit sources are copied
as they are).

**Renders (work in progress, see "State of GtfStatic" below).** The TA command's
+0x4d0 is the VDM control stream (ends with 0xc0000000). It holds
`{PDS ref, 0x1a......}` state updates, `{PDS ref, 0x1.......}` for the vertex
constants, and draws `{0x81c0|count` (list) or `0x91c0|count` (strip)`, index
list, ...}` with the vertex fetch reference 4 words further on.

- State block: `{state words address, count - 1}`. Bits of the first word select
  the groups that follow: ISP A and B (0x1, 0x2), PDS data (0x40: secondary,
  size, primary), clip (0x80), viewport (0x100: x centre, x scale, y centre,
  y scale).
- Vertex fetch data: `{stream, ?, stride, ...}`, then the DOUTU word of the
  vertex program (USE code base 0xfe000000).
- Fragment programs: USE code base 0xf9000000; a textured one has
  `{control 0, control 1, address}` at +0x10 of the primary PDS data.

A program is identified by the FNV-1a hash of its first three instructions and
replaced by the same operation in C. What each does is **inferred** from its
inputs, not decoded from its instructions.

| Hash | Stage | Taken to be | Seen in |
|---|---|---|---|
| 0xc23f61be | fragment | vertex colour (clear) | splash, HMI |
| 0x852b1689 | fragment | constant colour, 4 floats at word 10 | HMI |
| 0x59b803c4 | fragment | texture copy, no blending | HMI |
| 0x480819a7 | fragment | texture, source alpha over | splash |
| 0x6836087e | fragment | 8-bit coverage of white | splash |
| 0xd8aff790 | vertex | `{x, y, z, colour}` in pixels | splash, HMI (clear) |
| 0x2c55c83b | vertex | `{x, y}` times a matrix (scale words 14, 11; offset 18, 19) | HMI |
| 0xbc659826 | vertex | `{x, y, u, v}`, then the viewport | HMI |

The splash's own vertex program is still recognised by its data: stride 0x4c,
constants word 2 = 2/255, translation in words 56 and 57, mapping
`((x + tx) * 3/2, (y + ty) * 2)`. **Assumed**: that matrix layout is not
recovered; with it all rectangles are as large as their textures.

Unknown programs, texture types and formats are logged (`-d unimp`) and not
drawn.

**Not recovered:** ISP/TSP state words (blend, depth, scissor), PDS programs,
USSE code other than load-immediate, twiddled and tiled textures.

## Capturing command streams

```sh
VP4R_SGX_CAPTURE=1 ./vp4r-vm run            # into the log folder
VP4R_SGX_CAPTURE=/tmp/cap ./vp4r-vm run     # on ext4, much faster; create the folder
```

leaves `cmdNN.bin` per kick (at most 64, or `VP4R_SGX_CAPTURE_MAX`): 8 command words, the 64 KiB register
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
5. `GtfStatic` renders into an offscreen surface (0x1034b000, 1024x576) and its
   window (0x100a0000, 1024x768); see below.

## State of GtfStatic (2026-12-23, unfinished)

**Seen in captures and logs.** `GtfStatic` does not crash; it logs "Enter into
HMI_DISCLAIMER" and "ACCEPT_button_displayed". Its GPU work arrives at the model
(9 TA kicks in one run, then it idles). Each frame is an optional clear
triangle and one 4-index strip: into the offscreen surface a full-surface quad of
constant colour 0,0,0,1; into the window a quad that samples the offscreen
surface. No image or glyph textures and no button geometry were seen, so **the
disclaimer with ACCEPT is not in any GPU command seen so far**: what it draws is
black. Some renders are empty.

**Seen on the display (before the render rewrite).** DISPC kept scanning the
splash buffer (GFX BA0 0xdf800000) and never changed to `HMI_main`, although that
window is visible, full screen, order 1500, with 3 updates posted. The root
framebuffer buffers were black.

**Unexplained.** The `HMI_main` window buffer read from
`/dev/screen/<pid>/win-4/*.bmp` showed the splash picture. Do not take this as
drawn by `GtfStatic`; the buffer may reuse the splash's memory, or reading the
bmp may convert another surface.

**Built, not verified.** The generic render path above (it compiles; in one run
of about 3 minutes the splash and HMI draws were all recognised and logged, but
no screenshot was taken and neither `test` nor `test --resume` was run, although
the vmstate of the GPU changed to version 2). The composite order fix (a source
that is also the destination is the lower layer; before, `screen`'s composites
came out black).

**Next.** Take a screenshot with this build and check the splash is unchanged;
run both tests. Then find why `screen` does not present `HMI_main` (flip, vsync
and frame-done handling in `machine/vp4r_dss.c`, the pending sync at
0xef000668, `screen`'s thread states), and why `GtfStatic` issues no draws for
the disclaimer's contents (it may be waiting for an event or a buffer swap; its
main thread and thread 2 were REPLY-blocked on `screen`).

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
and file headers, checked 2026-12-23), compatible with QEMU. Nothing has been
borrowed. It starts from GXM shader programs, so it helps with USSE decoding but
not with the hardware control stream, ISP/TSP state or PDS; whether its USSE2
decoder matches the SGX544 code here is unchecked.

## Next steps

1. Finish the above: verify the new render path, then get the first HMI screen.
2. Replace the splash's assumed vertex mapping by reading the matrices.
3. Perspective, depth and arbitrary blend states (the navigation map and
   animations will need them).
4. Touch: `graphics_5s.conf` configures mtouch `atmel-vp4` (I2C address 0x4a on
   `/dev/pasi2c4`, interrupt 1073, 1024x768). Model that controller on the I2C
   bus and feed it from the QEMU pointer.

## Remaining effort

The splash took transfers and one shader program recognised from its data. The
HMI uses more programs and states; recognising them one by one may give its
first screen in a few long agent sessions, but this has not been looked into far
enough to promise it. A general USSE/PDS interpreter remains a much larger job
(ten or more sessions). Touch is about one.
