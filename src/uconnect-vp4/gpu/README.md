# The interpreter of the GPU's shader programs

`usse/` decodes and runs programs for the PowerVR shader core (USSE). It is the code of the vp4r project for the
SGX544, without its translator to Vulkan; keep the two the same. Its sources are named in `usse/decode.c`: the
instruction formats come from the public shader work of the Vita3K project.

The OMAP3730 has the older SGX530 (USSE1). What the 2D programs of this radio's driver need of it was added, and is
used only by callers that ask for that core (`usse_decode_core`, `usse_load_core` with `USSE_SGX530`). There is no
public description of USSE1. This is how each part was found:

| Part | How it is known |
|---|---|
| Bitwise instructions, 8 bit colour sums (SOP2, SOP2M, SOP3), load immediate, NOP, WDF | the formats of the SGX544 fit. The driver offers 14 raster operations by their number, two directions of a colour key and four kinds of blending, so what a program is to compute is known before it is read; read with these formats, each says that |
| The repeat count is a mask of iterations, always 1 here: once | two raster operations invert the first picture and then use the second one. Done twice, the inversion would hit both |
| MOVC, a move or a choice by "is zero" | the raster operations "source" and "target" are this instruction alone, with register 0 and with 1. The colour key programs end with it, after `(pixel ^ key) & mask` |
| SOP3, alpha operation 2 | seen once, in blending with a constant alpha for colours that contain their alpha: the only result that makes sense is `source.alpha * constant.alpha`. Accepted with exactly those fields |
| VPCK from a byte to a float, SMP with a state in the constants | seen once each, in the program for palettes of 256 colours: the index becomes the coordinate `byte / 255`. Tested with made-up programs only, not yet compared in the radio |

A program with anything else is not run: `qemu.log` names the instruction and nothing is drawn. Not known are the
float instructions, which the driver has for palettes of 2 and 16 colours, for some conversions of pixel formats and
for video (YUV with a matrix).

`usse/tests/sgx530.c` runs made-up programs against the results that this table claims:
`cc -I. -o t usse/tests/sgx530.c usse/{decode,disasm,program,reflect,interp}.c -lm && ./t`
