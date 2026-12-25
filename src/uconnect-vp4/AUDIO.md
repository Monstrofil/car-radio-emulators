# The audio DSP

How the sound of this radio is mixed, and how the emulator does it. Seen with firmware 18.45.01 NA in the emulator, not
on a real radio.

## Which chip, and what is known of it

An Analog Devices **ADAU1442, ADAU1445 or ADAU1446** on SPI3, chip select 1. The driver calls it "SIGMA200_DSP", and
its register accesses match the public data sheet of that family (Rev. D). The three differ only in sample rate
converters and package. The firmware leaves all converters unused, so it does not show which of the three is fitted.

The data sheet describes the control port, registers, memories, serial ports, routing and safe load. **The
instruction set of the core is not public.** The radio loads a program of about 1500 instructions a sample, and the emulator executes that program.
For this the instructions were derived, without any leaked document, from

1. the radio's driver, which contains a small code generator for equaliser filters, and
2. well known algorithms in the program (sine generator, filters, slew limiter), where only one reading gives a working result.

`hw/adau144x_core.h` marks each statement as *gen* (1), *use* (2) or *assumed*. What speaks for the reading:

- the whole program runs, millions of samples, without an unknown instruction, an overflow or a sample that takes too long;
- the levels below agree with the radio's own volume table: within 0.05 dB at step 10, 0.01 dB from step 15 up;
- the driver's safe loads are confirmed by the program itself, by a pulse on pin MP0. That this pin is wired to GPIO 41 is
  inferred: the program drives no other, and the driver waits there.

Two or three instructions have no effect on what was seen, and are ignored. No part of the program is in this repository.

## Signal path

| Input of the DSP | Source | |
|---|---|---|
| 0, 8 slots | rear seat unit, SDARS and AUX inputs | nothing connected here |
| 1, 8 slots | McBSP2 of the OMAP: media player (slots 0 and 1), prompts | tested with a USB stick |
| 2, I2S | main tuner; the DSP gives the clock | tested |
| 3, 4, I2S | other tuners, SiriusXM | nothing connected here |

| Output | |
|---|---|
| 0, 1, 2, 3 | front left, front right, rear left, rear right |
| 10 | a copy of front right |
| 8, 9 | another mix, silent in all tests |

The names of the four speakers come from balance and fader. The sound card of the PC gets outputs 0 and 1.
`-global adau144x.tdm-dump=FILE.wav` writes the 16 slots of the first two serial outputs, `-global adau144x.trace=on` logs every access. The sandbox needs a folder to write to: `CMC_FILES=/path ./cmc-vm run -global …=/path/x.wav`.

## Measured

European unit, station with 50 us, six tones of equal level. From the tuner to all four outputs the response is flat within 0.01 dB.

**Volume** (service `AudioSettings`; the knob does the same, `cmc-vm volume`):

| Step | 1 | 5 | 10 | 15 | 20 | 25 | 30 | 35 | 38 |
|---|---|---|---|---|---|---|---|---|---|
| Output, relative to step 38, dB | -77.9 | -58.4 | -41.05 | -31.01 | -21.00 | -13.00 | -8.00 | -3.00 | 0 |
| The radio's table, dB | -75 | -58 | -41 | -31 | -21 | -13 | -8 | -3 | 0 |

At the lowest steps the program's slew limiter stops a little short of its target. Step 0 is silent. **The volume is 0 at the first start**; `cmc-vm shutdown` keeps it for the next.

**Balance and fader**: 5 steps lower the other side by 12 dB.

**Player**: a 48 kHz track from a USB stick comes out sample by sample, times the gain of its input (1.002 at full volume).

**Tone** depends on the car. The radio loads the sound tuning of the car's cabin from `/fs/mmc0/eq/11/`; the number (`CABIN_EQ`) is in
the vehicle configuration in FRAM. Without one the curve is flat and has no tables for tone: the
settings are accepted, but nothing is sent to the DSP. With `mkfram.py --cabin 0x53`, change in dB against the middle position:

| Setting | 60 Hz | 100 Hz | 250 Hz | 1 kHz | 3 kHz | 5 kHz | 10 kHz | 15 kHz |
|---|---|---|---|---|---|---|---|---|
| Bass +9 | +6.9 | +3.7 | +0.7 | 0 | 0 | 0 | 0 | 0 |
| Bass -9 | -8.3 | -4.8 | -1.1 | -0.1 | 0 | 0 | 0 | 0 |
| Middle +9 | | | | +6.7 | +1.2 | +0.4 | +0.1 | 0 |
| Middle -9 | | | | -8.1 | -1.7 | -0.7 | -0.1 | 0 |
| Treble +9 | | | | +0.2 | +1.8 | +4.5 | +6.3 | +2.2 |
| Treble -9 | | | | -0.5 | -3.3 | -6.7 | -8.3 | -3.9 |

Loudness at volume 12: +1.8 dB at 60 Hz, -1.7 dB at 1 kHz, -0.4 dB at 12 kHz; at volume 30 it changes nothing. This tuning is for a car with two
channels: the rear outputs are silent.

The 50 and 75 us de-emphasis at the output is in [TUNER.md](TUNER.md).

## Cost

The DSP runs in a thread of its own and takes about 40 % of one core of the PC. On a busy PC the sound can be late; the properties `late`,
`dropped`, `starved` and `overrun` of `/machine/dsp` count that, in frames.
