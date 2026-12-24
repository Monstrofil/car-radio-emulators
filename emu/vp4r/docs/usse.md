# Shader code of the SGX544 (USSE)

`gpu/usse/` decodes the programs that the firmware's driver uploads, interprets
them, and translates vertex and fragment programs to SPIR-V. It is plain C11 and
needs neither QEMU nor Vulkan; `usse.h` is the interface for the renderer.

| File | |
|---|---|
| `table.h`, `decode.c` | instruction formats, decoder. What is not known is an error with address, code and reason, never skipped |
| `program.c` | everything that can be reached from the entry point: branches, phases, register increments |
| `disasm.c` | listing, in a notation of our own |
| `interp.c`, `numeric.h` | interpreter: the reference for the tests. The renderer runs secondary programs and single vertices with it. It can run pixel event programs too, but only the tests do: the renderer reads what they load by itself |
| `reflect.c`, `spirv.c` | registers used; the translator |
| `tools/programs.c` | lists the programs in captures (`-d`: their code, which is firmware content: do not publish) |
| `tests/` | see below |

## Sources and licences

- Instruction formats, operand banks, swizzles and the constant table follow
  [Vita3K](https://github.com/Vita3K/Vita3K) (commit 6559e5b7, `vita3k/shader`),
  a translator for the SGX543. Its files are "GPL version 2 or (at your option)
  any later version", that is GPL-2.0-or-later, as these files are. The table and
  the constants are copied, the code is written anew.
- EMIT, SMBO's units, C10 in the SOP instructions, the PDS data and the entry
  points are from captures of this machine.
- SPIR-V numbers: the Khronos SPIR-V specification.

## Measured on the SGX544's captures

- Code address: code base + `(DOUTU & 0xfffff0) / 2`. Next phase: code base + 8 *
  the number in PHAS.
- 64-bit instructions and the formats PHAS, NOP, VBW, SOP2, SOP2M, VPCK,
  V32NMAD, V16NMAD, VMAD2, VMAD, VMOV, I16MAD, SMLSI, SMBO, LIMM and EMIT are as
  on the SGX543. Every program of the captures decodes with them.
- **SMBO's base counts in units of the operand**, two registers for a vector.
  Only so do the splash screen's secondary and vertex program agree on where three
  products are (words 476 to 481, right behind the 476 that are loaded).
- The top bit of a register number in SOP2 selects C10x4 instead of U8x4.
- C10x4: 40 bits in two registers, x lowest; 1.0 is 255.
- F16: the first component is the low half of a register.
- `s[idx * 2 + n]`: an index register counts in units of the operand as well.
- **Minimum and maximum in SOP ignore the factors.** The driver writes the pixel
  under a colour mask with "maximum" and factors of zero, one program for each of
  the sixteen masks. Vita3K multiplies, which makes the navigation black; without
  the factors its screens are right. All those programs have twice the same source,
  so that operation 3 is the maximum, and 2 the minimum, is Vita3K's word. Other
  factors with them are an error.
- `f9200000` with bit 11 for "nosched" is WDF, "wait for the data fence". It is in
  three places of all captured code: once between SMP and the first use of the
  texel, twice after LD.
- With all this the corners of all splash and HMI rectangles looked at (48
  vertices) fall on whole pixels of 1024x768.

## Component order

x is bits 7:0 of a U8x4 register, y 15:8, z 23:16, w 31:24. **No fragment
program in the captures reorders components**: all their selectors are the
identity. The orange of the highlighted text is (235, 115, 28) in x, y, z, so x is
red in the shaders. Red and blue change places in the texture word's swizzle and in
the pixel back end's format word only. The destination that a program reads is in
the order of its own output.

## The programs seen

Hashes are those of [graphics.md](graphics.md). `s` is the source, `d` the
destination, both not premultiplied unless said otherwise.

| Hash | Stage | What the code does | What was wrong in the imitation |
|---|---|---|---|
| c23f61be | fragment | `d = colour` | nothing |
| 27ce6741 | fragment | colour as F16x4, to U8x4; `d.rgb = s.rgb*s.a + d.rgb*(1-s.a)`, `d.a = s.a + d.a*(1-s.a)` | blending right; the colour is interpolated, not that of one vertex |
| 480819a7 | fragment | `s = texel * colour`, all four components, colour as C10x4; then blended as 27ce6741 | **the colour was left out**: 9 of 136 such draws in the captures have an orange one |
| 6836087e | fragment | `s = (colour.rgb, colour.a * texel.a)`, in F16x4; to U8x4; then blended as 27ce6741 | the product was rounded to 8 bits before the blending (one step at most); colour not interpolated |
| 852b1689 | fragment | the constant colour that the secondary program has packed; `d = s*s.a + d*(1-s.a)`, **alpha too** | **was opaque** |
| 59b803c4 | fragment | the texel, blended as 852b1689 | **was a copy without blending** |
| d8aff790 | vertex | position `(x, y, z, 1)`; colour bytes / 255 | z was dropped |
| 245c854d | vertex | position `(x, y, 1, 1)` | nothing |
| 2c55c83b | vertex | `x * c14..17 + y * c10..13 + c18..21`; point size from c22 | only the diagonal was used, which is enough for the matrices seen |
| bc659826 | vertex | position `(x, y, 0, 1)`, texture coordinates | nothing |
| 256af8ae | vertex | splash and HMI, 75 instructions: position by a matrix that the vertex selects, then a second one, to clip coordinates; colour times a constant colour in C10 | the matrices, the depth and the constant colour were guessed |
| 475d46e9 | fragment | `d = colour`, from F16x4 | nothing |
| 3e21e14b | vertex | `x * c14..17 + y * c10..13 + c18..21`, texture coordinates | was not known |

The navigation has these, each with a vertex program of its own (up to 63
instructions: matrices, light, fog):

| Hash | What the code does |
|---|---|
| 2d3461a2 | texel, blended as 852b1689, alpha of the pixel kept |
| 7ee63679 | the same, alpha written |
| ee8ec864 | constant colour, blended likewise, alpha kept |
| 8103d142 | texel of a cube, opaque, alpha kept (the sky, presumably) |
| 6c84693d | colour times (texel plus a constant), opaque |
| 6c5591ea | bends the coordinate by a normal from two textures (F16x4), samples at it, adds a colour (water, presumably) |
| dbb85249 | constant colour, alpha from the distance to the middle of the coordinates; blended |
| c1784e10 | colour plus a constant times a second one, opaque |
| 0d793e5b, db25de56 | interpolated colour, opaque |
| 00faebf7 | interpolated colour times a constant, blended |
| e48ebcec, 8e44a842 | colour, two texels (F16x4), constants; the second blended |
| 147c5554 | texel or colour (F32) times a constant, blended |

- All blended programs take a source that is **not premultiplied**.
- `e2ba14a5` is not a program: it is the hash of 24 zero bytes. The word that
  starts the splash's program was looked for in the wrong place, since its fetch
  has four descriptors; it stands in the four words before the first PDS
  instruction, 0x67800072. That program is 256af8ae.
- Secondary programs: ccc0f9fc (splash: products of matrices), 73d95b10 (limits
  the point size), 6a99371a (packs the colour of 852b1689), 822831b2 (empty).
- The pixel event programs load six words and emit them. What EMIT's bits 27:21
  mean is not known: 0x19 or 0x1b in renders, 9 in transfers. Neither is what bits
  36:35 do, set in some transfers. `UssePixelEvent.flags` has them.

## Assumed

Not measured on the chip, and written so that every host GPU gives the same:

- a multiply-add rounds twice; internal registers are F32 also for F16 operations;
- F32 to F16 to the nearest, ties to even, overflow to infinity; F32 to integers
  saturates; scaled integers to the nearest;
- SOP: the sum of the products is exact and is rounded once, to the nearest;
- a 16-bit result leaves the other half of its register alone, except that VPCK to
  the low half clears the high one (from Vita3K).

The signs of zeros, what is not a number, and denormal numbers are left to the
host GPU.

## Limits, and what is reported

The code comes from the guest, so what it can cost is bounded. The largest program
of all captures has 75 instructions, and its module 14,502 words; none has a branch.

| | Limit | Beyond it |
|---|---|---|
| instructions of a program | 1024 (`USSE_MAX_CODE`) | error |
| words of a module | 131072 (`USSE_MAX_WORDS`), what is in functions counted at every call | error |
| blocks that one vertex or pixel runs in a program with loops | 1024 (`UsseConfig.turns`) | the module sets the status word, set 0 binding 3; the pixel stays |
| instructions decoded and run by the interpreter | `steps`, for as many calls as the caller likes | error |

What these allow takes llvmpipe up to 4 or 5 seconds to compile (measured with the
instructions that make the most code; before there was a limit, 512 of them took
minutes). VPCK is the most expensive one, 20 operations for each of its up to 32
values: no conversion that Vulkan has gives the same bits on every GPU.

Bits that are set but have no effect here are listed in `UsseReflection.notes`, but
for "skipinv" and "nosched", which nearly every program has. In the captures these
are bit 53 of VPCK and of VBW (Vita3K: unknown, and "repeat_sel"). Bit 54 of VTST
and VTSTMSK, which Vita3K has as reserved, is taken as "nosched": it is that in most
other formats, and a program of the navigation sets it in VTSTMSK, beside others that
have it set. Bit 50 and the low 28 bits of KILL are set by the driver of the
SGX544MP2 (seen with "discard"). The bits of EMIT that are not known are not set in
the vertex programs. "mode" of PHAS (bit 52) and bit 55 of NOP are set in one program
of the SGX544MP2, the only one in all captures with branches; NOP is there where the
two ways meet, and has the bit where BR has "syncend". Nothing in the program tells
what they do.

That program also shows what the driver makes of a texture lookup behind a branch: it
takes the derivatives of the coordinates itself (`dsx` to the first two registers of
source 2, `dsy` to the next two) and samples with them, SMP with LOD mode 3. This is
also Vita3K's order. In Vulkan a derivative is undefined where the four pixels of a
square do not all get to it, and really wrong if one of them has written the register
on its other way. So behind a branch that depends on the pixel the derivative of
primary attributes that are not written before is taken at the beginning
(`Insn.ahead`). Every other need for the neighbouring pixels there is refused: a
derivative of something else, and SMP that finds its level by itself.

An index register that points beyond the secondary attributes reads the last one, in
the interpreter as in the module. What the chip does is not known. Refused, since
nothing sensible can be said about the result: a primary attribute that is read but
neither loaded nor written, a vertex program that can end without EMIT, a test mask
or more than one component written to an index register.

SMP with a result "as in the texture" (conversion 0) gives U8x4 in one register, x, y,
z, w after the texture's channel order, as the PDS program's iterated texels do.
Seen in one program (Ford SYNC 3), with a U8888 texture; the next instruction takes the
register as four bytes. What the chip gives for channels that are signed or wider than
8 bits is not known: the renderer refuses such textures there, iterated or not
(`UsseTexture.raw`, `texture_in_bytes`).

## Not done

Errors, in the interpreter as in the translator: I8MAD; VPCK with O8; VMOV of 8
and 16 bits and by U8 test; loads and stores of memory; DEPTHF; SMP other than 2D
(an input may be a cube, see `UsseInput.cube`); VDP to
clip planes; saturating I16MAD and I32MAD; tests of bytes, but for "is the sum, or
difference, 0"; procedure calls; global registers; indexed access outside of the
secondary attributes; a predicate for each channel on an instruction without channels. The interpreter does no derivatives.

`USSE_PIXEL_INPUT_ATTACHMENT` is only validated, not drawn with.

## Tests

```sh
cd emu/vp4r/gpu/usse
make tests                      # VULKAN=dir if headers and library are unpacked there
make check VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json CASES=10 SEED=1
```

A device must be chosen, so that no test runs on a real GPU by accident.

- `usse-formats`: needs no GPU. Which formats may overlap, and why; that every bit
  without effect is in a list of `table.h`; programs that must be refused; the
  limits, the budget of the interpreter, the notes.
- `usse-fuzz`: random programs of up to 24 instructions through decoder,
  interpreter and translator, with address and undefined behaviour checks.
- `usse-random`: random instructions of every format on 256 random register
  states each, the whole state compared, exactly except for reciprocal, square
  root, logarithm and exponential; then programs with loops (also without an end),
  predicates, discard, phases, register increments, bases and indices.
- `usse-draw`: rectangles over each other, drawn through the renderer's interface,
  with four different components; every pixel compared. Where interpreter and
  translator could share an error of the decoder, the colour is worked out by hand.
- `usse-replay CAPTURE.bin...`: every program of captures with its own constants
  and vertices (fragment inputs are random, textures those of the test). Programs
  with a reciprocal or square root may differ in the last digits; the table says
  how often they do.
