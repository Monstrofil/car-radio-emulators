# The video decoder (IVA-HD)

State on 2026-12-25, with `USA-ASO-8.4-QR-40.1.0`, unmodified image. The stock codec
decodes H.264 through the model: the start animation, and clips from a memory
stick with a player that uses the firmware's own multimedia libraries.

## The way of a picture

```
player ── OpenMAX, libdce ── /dev/rpmsg-dce ── IPU2 (2 Cortex-M4): TI's codec server
                                                 │ loads two programs, starts a picture
                                               IVA-HD: ICONT1, ICONT2 (ARM968E-S)
                                                 │ start the accelerators for each slice
                                               ECD3, CALC3, MC3, iLF3 ── NV12 in SDRAM
                                                 │
                            screen: display controller (VID1), or a texture of the GPU
```

## What is hardware here and what is a shortcut

**The firmware's programs run**, on IPU2 and on both ICONT cores. Nothing
answers in their place: they read the stream's headers, manage the reference
pictures, start the slices, look at errors and report the picture.

**Modelled as the hardware does it** (`machine/dra7_iva.c`): the cores with their
memories, the shared memory SL2, system control, power and reset, the mailbox, the
vDMA engine, each core's interrupt controller, data mover and SyncBox handler, and the
SyncBoxes, by which the blocks start each other's tasks.

**A shortcut**: the four accelerators that a macroblock goes through (entropy decoding,
transform, prediction, deblocking) are one functional block,
`machine/dra7_iva_h264.c`, with an H.264 macroblock decoder of this project,
`machine/h264_mb.c`. It starts where the program starts ECD3, takes its input from
where the program put it for the accelerators, and answers with ECD3's position,
errors, interrupts and messages. The formats between the real blocks are in no public
document. As a consequence:

- pixels go straight into the output buffer, not through SL2;
- task 1 of ICONT1 and tasks 1 and 2 of ICONT2 have nothing to do and do not run;
- vDMA of pixels (rectangles) and of macroblock information to SDRAM is not made;
- the time that a picture takes is not the chip's.

No external library is used: a library wants the whole stream, and the headers are
the business of the firmware's program.

## Where the knowledge comes from

- **Public documents**: memory map, system control, mailbox and the names of the vDMA
  registers (OMAP4430 and AM572x manuals, TI's chip support library); the border around
  a picture (user's guide of TI's H.264 decoder); H.264 itself.
- **Concluded** from what the firmware's programs do: everything about SyncBox, the
  ICONTs' own registers, vDMA descriptors, ECD3's registers and the structures in SL2.
- **Guessed**, because the program works with it but does not prove it: that
  vDMA groups of one mode start when the task that made them ends; that ECD3 goes on
  after an error only when it is reset; how fast ECD3 goes when macroblocks are missing.

## Checked

| What | Result |
|---|---|
| `h264_mb.c` alone, 36 streams (baseline, main, high; CABAC and CAVLC, B pictures, weights, many slices) | each picture the same as ffmpeg's |
| the same with damaged streams, address and undefined behaviour sanitizers | 1946 runs, no fault |
| in the VM, stock player: 470x262 to 1920x1080, 1 to 41 slices that start anywhere, weights, cropping, both direct modes, intra refresh | 810 pictures of 14 clips and the 144 of the start animation, each the same as ffmpeg's |
| the border around the picture, in 240 of these pictures and the animation | copies of the edge |
| the screen, an 800x480 clip in its own size | five pictures, each the same as ffmpeg's but for a rounding of 1 |
| six seeks in a clip | 509 of 509 pictures right |
| damaged clips | errors are reported, the player goes on, the next clip is right |
| snapshot saved and loaded in the middle of a slice, and with two decoders at work; reset at work | right pictures afterwards |

The clips are made with ffmpeg's test pictures and x264. The start animation through the GPU
and scaled video were only looked at.
`./vp4r-vm check iva_pictures` and the other `iva_*` tests need no firmware: programs
of their own on the ICONTs, made-up streams, damaged ones, random register
accesses, a bitstream buffer at the end of SL2, reset and snapshot.

## Limits

- **Only progressive H.264.** Interlaced pictures and other codecs end as a damaged slice
  does. The encoder is not modelled. The radio was not seen to use any of them.
- **A stream that changes its size.** Clips of different sizes one after the other work.
  When one stream goes from 800x480 to 1280x720, the stock software hands over no more
  slices; from large to small, pictures are wrong until the next I picture, because
  the first one of the new size never reaches IVA-HD. Both are taken for the stock
  software's behaviour, which nobody has compared with a radio.
- Video through CarPlay or the HMI's Media page was not tried. Android Auto's (1280x720)
  works, see [android-auto.md](android-auto.md); it was looked at, not compared.

## On the screen

- `screen` shows a video window with the display controller: NV12, scaled, converted with the
  factors that the driver writes. See [graphics.md](graphics.md).
- The start animation goes through the GPU instead: two streams, a picture and its mask,
  as YUV textures. See [gpu-renderer.md](gpu-renderer.md).
