# Sound: what a faithful path needs

Nothing here is implemented; the VM is silent. Sources: the stock binaries and
start scripts of USA 40.1.0, the writes of whole sessions to the tuner model
(`-global saf775x.trace=on`), and NXP's [product page of the
SAF775x](https://www.nxp.com/products/SAF775X). No radio was measured.
"Inferred" marks conclusions.

## In short

- **Hard block, as far as our material goes:** the program of the Dirana3's own
  DSPs is in neither dump. The last step of every sound, and FM and AM reception as
  a whole, run there. A bit-exact copy of what the loudspeakers get is not possible.
- **Not blocked:** everything the SoC itself plays (media, navigation voice,
  prompts, phone) passes six serial ports as plain PCM. Modelling those gives the
  firmware's own samples, unmodified.
- IPU2 and DSP1 are **not** needed for either. DSP1 is needed for HD Radio and DAB.

## Who does what

| part | program | in the dumps | job |
|---|---|---|---|
| Cortex-A15 | `io-audio`, `deva-ctrl-mcasp-j6.so`, `as_audio_service` | yes | mixes and plays through McASP; chooses sources, volume and equaliser by writing to the Dirana3 |
| IPU2 (Cortex-M4) | `dra7xx-m4-ipu2.xem4` | yes, plain ELF | TI's video codec server (H.264 on IVA-HD). No sound |
| DSP1 (C66x) | `jive_dsp_app_elf.out` | yes, plain ELF, 1.4 MB | decodes HD Radio and DAB, blends and resamples; output by McASP. Started for some market areas only |
| Dirana3 (NXP SAF775x) | its own | **no** | demodulates AM and FM, RDS, stereo; mixes all sources, volume, tone, delays, DAC |

`ipc` dying with `SIGBUS` (it clears IPU2 memory that is not modelled) therefore
concerns video decoding and HD Radio/DAB, not normal sound. It also makes the start
script wait 5 s for a device that never comes, see the README.

`io-audio` does start in the VM and offers a device for each port (`/dev/snd`).

## What the SoC loads at run time

| target | loaded by the SoC | evidence |
|---|---|---|
| IPU2, DSP1 | the whole program, from files in the dump | `ipc`, `RadioApp` |
| Dirana3 | **settings only** | a full session writes about 57 KB in transfers of at most 25 bytes: registers and about 4800 words to the data addresses f0 to f4 (coefficients, routing). The routine named `DSPLoad` writes settings too |

The Dirana3's programs are the chip's mask ROM (NXP sells it by "ROM code version
N208") and perhaps an addition that the RH850 loads:

- `as_audio_service` waits for the RH850 to boot the Dirana3.
- The update package has an "audio DSP firmware" of 0.4 MB, written through the
  boot micro. The package is encrypted and its key is not available here; the file
  was not opened. That it holds patches for the ROM is inferred.
- The RH850's flash is not in the dumps.

NXP publishes no register or DSP manual for the chip, and its DSP core has no
public emulator that we know of. Reading the ROM needs the real chip.

## The serial ports

All are clocked from outside (`clk_mode=slave`); the Dirana3 is the likely master
(inferred).

| port | format | use |
|---|---|---|
| McASP2 | I2S, 48 kHz, 2 channels, both ways | main sound |
| McASP7 | 48 kHz, 2 channels | navigation, phone projection |
| McASP1 | TDM, 48 kHz, 8 slots, both ways | shared with DSP1 |
| McASP6 | TDM, 48 kHz, 8 slots of 32 bits, out | `RadioApp` names it the output for the radio board |
| McASP4 | PCM, 8 or 16 kHz, 2 channels | phone, Bluetooth |
| McASP5 | PCM, 8 kHz, mono | phone |

Formats are from the start script. The uses follow from the device names inside
the programs and are partly inferred. None of the ports is modelled; reads give
zero.

## The best honest alternative

In this order; the sizes are estimates, compared with models that exist.

1. **McASP and general EDMA3.** One McASP model used six times, a sample clock, and
   the EDMA3 of `machine/rh850_spi.c` (now only what the SPI needs) extended to all
   channels and cyclic transfers. Each port's PCM goes to a QEMU audio backend or a
   WAV file. About two to three times `rh850_spi.c` (530 lines). The result is
   exact: the samples the firmware sent. It needs steady timing, which emulation on
   a busy host does not give; writing files avoids that.
2. **The Dirana3's routing and volume**, from the registers and coefficients that
   `as_audio_service` writes. The names in that program make the switches readable;
   the filter structure is a guess where no name helps. A few hundred lines and much
   comparison work. It would be **our function of the chip, not the chip**, and has
   to be labelled so.
3. **AM and FM sound**: the made-up stations would need sound files. Mono, stereo
   and de-emphasis would be textbook formulas. This cannot show whether the
   real unit uses 50 or 75 us: the meaning of register 06 would go in as our
   assumption and come out again.
4. **HD Radio and DAB**: a C66x core for QEMU (none is known to us), its EDMA and
   mailboxes, and a digital radio signal to decode. By far the largest part, with
   little gain.

Step 1 is worth doing alone. Reading the Dirana3 on a real board (its ROM, or a
recording of its output for a known signal) is the only way past the block.
