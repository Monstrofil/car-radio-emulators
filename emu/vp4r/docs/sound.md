# Sound

`run --audio` writes what the unit plays as WAV files into `audio/` of the VM's
log directory:

| file | content | exact? |
|---|---|---|
| `mcasp2-1.wav`, `mcasp7-1.wav`, ... | what the firmware sends through each serial port of the SoC, all slots | the firmware's own samples |
| `speakers-approximation.wav` | front left and right, rear left and right | **no: our function of the Dirana3, not the chip**, see [below](#the-dirana3-an-approximation) |

Only what the stock player and the other programs on the SoC play has sound. FM and
AM are silent: the stations are made up, and the program that would demodulate them
is not in the dumps.

Sources: the stock binaries and start scripts of USA 40.1.0, the writes of whole
sessions to the tuner model (`-global saf775x.trace=on`), and NXP's [product page of
the SAF775x](https://www.nxp.com/products/SAF775X). No radio was measured. "Inferred"
marks conclusions.

## In short

- **Hard block, as far as our material goes:** the program of the Dirana3's own
  DSPs is in neither dump. The last step of every sound, and FM and AM reception as
  a whole, run there. A bit-exact copy of what the loudspeakers get is not possible.
- **Not blocked:** everything the SoC itself plays (media, navigation voice,
  prompts, phone) passes six serial ports as plain PCM. Those are modelled and give
  the firmware's own samples, unmodified.
- IPU2 and DSP1 are **not** needed for either. DSP1 is needed for HD Radio and DAB.

## Who does what

| part | program | in the dumps | job |
|---|---|---|---|
| Cortex-A15 | `io-audio`, `deva-ctrl-mcasp-j6.so`, `as_audio_service` | yes | mixes and plays through McASP; chooses sources, volume and equaliser by writing to the Dirana3 |
| IPU2 (Cortex-M4) | `dra7xx-m4-ipu2.xem4` | yes, plain ELF | TI's video codec server (H.264 on IVA-HD). No sound |
| DSP1 (C66x) | `jive_dsp_app_elf.out` | yes, plain ELF, 1.4 MB | decodes HD Radio and DAB, blends and resamples; output by McASP. Started for some market areas only |
| Dirana3 (NXP SAF775x) | its own | **no** | demodulates AM and FM, RDS, stereo; mixes all sources, volume, tone, delays, DAC |

IPU2's program runs in the VM; DSP1 has no model, see the
[README](../README.md#ipu2-and-dsp1). Neither concerns normal sound.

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

`machine/dra7_mcasp.c` with the EDMA3 of `machine/dra7_edma.c`. The driver counts from
zero: its `mcasp=6` is McASP7. All ports are clocked from outside
(`clk_mode=slave`); the Dirana3 is the likely master (inferred).

| port | driver | format | use |
|---|---|---|---|
| McASP2 | `mcasp=1` | TDM, 48 kHz, 8 slots, 16-bit samples, both ways | the preferred device for programs that name none; shared with DSP1 |
| McASP3 | `mcasp=2` | I2S, 48 kHz, 2 channels, both ways | main sound; in: [the microphone](#the-microphone) |
| McASP5 | `mcasp=4` | PCM, 8 or 16 kHz, 2 channels | phone, Bluetooth |
| McASP6 | `mcasp=5` | PCM, 8 kHz, mono | phone |
| McASP7 | `mcasp=6` | TDM, 48 kHz, 8 slots of 32 bits, out | media from the HMI, in slots 0 and 1 [seen]; `RadioApp` names it the output for the radio board |
| McASP8 | `mcasp=7` | 48 kHz, 2 channels | navigation, phone projection; Android Auto's guidance [seen], its media goes to McASP7 [seen] |

Formats are from the driver's command line. The uses follow from the device names
inside the programs and are partly inferred, except where it says seen.

**Compared** with a WAV file of 48 kHz and 16 bits on a USB stick, frame by frame:
through McASP2 (started from a shell) 926,464 frames are equal bit for bit. From the
HMI the player's own converter comes in between: each sample is the file's value or
one less, in the upper 16 bits of the slot. In 384 s of a looping one-minute file,
17,952 of 18,039 blocks of 1024 frames agree with that. The others are blocks that the
player on the busy VM delivered too late, so that the driver's ring sent the old
content again, gaps where it stopped, and the ends of the file.

**The clock is ours.** A port runs at the board's frame rate, given in
`machine/vp4r.c`. The driver has one block (1024 frames,
21 ms, on McASP7) to handle the interrupt of the
one before. With `--clock host` a busy host can stop a virtual CPU for longer. The driver then loses count
of its interrupts and repeats old blocks for good. So the port's clock waits, up to
250 ms, until the interrupt was handled; a real clock would not. This is so only
with `--audio` or `--mic`, and QEMU prints at its end how often it happened. The files have no
gap from this, only the unit's own time passes more slowly for the sound. Without
them the clock never waits, and the driver can lose count as described.

What the ports receive is silence, except for the microphone:

## The microphone

```sh
./vp4r-vm run --mic FILE.wav    # the radio hears it each time it starts to listen
./vp4r-vm mic FILE.wav          # second terminal: this one from now on; at once, if it listens
./vp4r-vm mic off               # silence again
```

A file has 1 to 16 channels of 8, 16, 24 or 32 bits or float, 4 to 192 kHz, and at most
64 MiB. Another rate than the port's 48 kHz is interpolated. The first channel goes into the
left slot, the second into the right one, a single one into both; others are not heard. The
level stays as it is. Before the file and after it there is silence. When the radio stops
listening for a second or more, the file begins again at the next time; a shorter break, as
after an overrun, does not stop its time.

**For Android Auto keep the peaks below -12 dB of the full scale.** The radio's service
multiplies each sample by 4 and lets it wrap around, so a louder sound is distorted. That is
in the firmware (read from `mm_gal_service`, not measured), and the emulator leaves it so.
QEMU prints the peak of the file.

### How the radio records

Seen in the registers of the running, unmodified driver while a test program recorded, unless
it says otherwise:

| | |
|---|---|
| device | `pcmC2D0c`, McASP3's receiver. Read from the programs: Android Auto, CarPlay and a line test of `as_audio_service` name it; so do the settings of the voice control and of the hands-free telephone (`vr_config.cfg`, `vr_hf.cfg`, `audioconfig.json`). None of them was seen recording since there is `--mic` |
| port | I2S: 2 slots of 32 bits, the sample in the upper 16; serializer 1, clocked from outside at 48 kHz (from the driver's command line). The receiver runs only while a program records |
| Android Auto | asks for 16 kHz, mono, 16 bits, in blocks of 10 ms (read from the program) |
| from 48 to 16 kHz | done by the stock sound library: the mean of left and right; level even up to 6 kHz, -3 dB at 7, -14 dB at 8 and -32 dB at 8.5 kHz (measured) |
| echo cancelling, noise reduction | none found in the code of Android Auto's service: only the factor 4 |

The way there: `as_audio_service` writes the address of the cell `AIN45INL` into the
Dirana3's cell `HIIS1OUTPNTR` (0xb2 to f402af), seen in a start. By these names the
microphone is at the chip's analog input 4/5, and leaves it by the serial output "host I2S 1".
That this output leads to McASP3 is inferred. We have no model of that way, neither its level
nor its filters: the file enters at the port. Whether the real right slot has the same sound as
the left one, another microphone's or none is not known.

### Measured

2026-12-25, with a small program of ours in a diagnostic start (`--shell`). It makes the
calls that Android Auto's service makes, with the same values; driver, sound library and the
rest are the unit's own.

| file | recorded |
|---|---|
| 600 Hz left, 1700 Hz right, 48 kHz; taken as 48 kHz stereo | 288,000 frames, all equal bit for bit, then zeros |
| the same, taken as Android Auto does | both, each at half its level |
| 437 and 2503 Hz, -20 dB each, 48 kHz mono, taken as Android Auto does | 6.00 of 6 s, both pitches and levels right (0.0001 Hz, 0.01 %), the rest at -100 dB: no gap. The same with both clocks |
| the same at 44.1 kHz | the same, the rest at -94 dB |
| noise of full scale, another on each side, 48 kHz; taken as 48 kHz stereo | 384,000 frames from the first one on, all equal bit for bit, then zeros. The same after `run --resume` |
| 55 s like a voice, 22.05 kHz mono, 24 bits, taken as Android Auto does | in each of 53 seconds the same delay to 0.001 sample of 16 kHz: no gap, no drift. Below 4 kHz it differs from the file by -65 dB. The same with both clocks; with `--clock host` the port's clock waited 26 times in that run |
| a sweep from 100 Hz to 20 kHz, said by `vp4r-vm mic` while the program recorded | right pitches at the right times, levels as in the table above |

**Not tested:** the last step, through Android Auto's service to a telephone. The stand-in
cannot open the microphone's channel: the radio refuses its certificate before that, see
[android-auto.md](android-auto.md). With the genuine app the channel worked before there was
`--mic`, and carried silence.

With a file McASP3's receiver waits for a late guest as described above, also without
`--audio`.

## Playing from a USB stick

```sh
./vp4r-vm run --audio -- \
    -drive if=none,id=stick,format=raw,readonly=on,file=/work/stick.img \
    -device usb-storage,drive=stick,bus=usb-bus.0,removable=on
```

Inside the sandbox `/work` is the VM's log directory, so the image has to lie there.
Then Media, Source Select, USB. The stick has to be on the first controller's bus.

The HMI offers USB only if the vehicle configuration says that the car has a USB
socket: `ExternalPortType`, bits 0 to 2 of byte 7 of the configuration message
`0x3f2`, not zero. If it is missing, send that message once with
`--rh850=--vehicle-config=0x3f2=<8 bytes>`; it is stored and counts from the next
start. All other fields of the message overwrite the car's stored equipment and
region too (see [tuner.md](tuner.md)), so keep them as they are.

## Knobs

`./vp4r-vm knob volume 3`, `./vp4r-vm knob tune -1`: steps to the right, or below 0 to
the left; all buttons and knobs are in [front-panel.md](front-panel.md). In the unit the RH850 reads the knobs; the message is number 0x8b to
`ps_key_handler`, read from that program, and the knobs' numbers 9000 and 9001 are
those of `libui_gtf_plugin.so`.
Seen on the running unit: 9000 changes the volume, 9001 the frequency, one step each.

## The Dirana3: an approximation

The program of the chip's DSP is in its ROM and was not available. But
`as_audio_service` contains the names of about 2100 of its memory cells, and thus how
the blocks are wired: each has an input cell that holds the address of another block's
output.

Read from the firmware:

- API register 0x20 chooses the input of the main channel. The service's table of all
  inputs gives FM and AM (tuner) 0x02, TDM1 0x0d. It writes 0x0d when media starts.
  That McASP7 is wired to TDM1 is concluded from that.
- `VOL_SRCSCALP` (f4406d) matches the level of the sources, `VOL_MAIN1P` and
  `VOL_MAIN2P` (f44084, f44085) are the volume, `VOL_BALPL/R` and `VOL_FADF/R` the
  balance and the fader.
- A cell is a signed fixed-point number of 12 bits with 0x800 for -1: the service's
  conversion does that.

Measured: with the volume knob the service changes both volume factors. Their product
goes up by 2.0 dB with each of the first steps and by about 1 dB further up,
and turning back gives the same values. That only fits if the two are multiplied.

**With an external amplifier the knob does not change this file.** If the vehicle
configuration has `AmpPresent` (message `0x3e3`, byte 3, bit 0), the service leaves the
volume cells alone and sends the number of the step to the amplifier, through the RH850
(IPC message 0x304, `02 00 01 <step>`, in `rh850.log`). What the amplifier makes of the
step is not in the firmware. The file is then what the Dirana3 gives to the amplifier.

Ours:

- That source level, balance and fader are factors of the same kind as the volume, and
  that nothing else scales the sound. So the steps of the volume are right, its height is
  not known.
- Loudness, tone, equaliser, limiter, delays and the mixing of navigation voice and
  phone are missing.
- The mute is missing: the service leaves the unmuting to the chip's program, its cell
  `MUTE_P` is 0 all the time. A muted unit therefore still has sound in the file.
- Any other input than TDM1 is silence.

## What is left

In the order of use; the sizes are estimates.

1. **Navigation voice and phone** in the approximation. Their inputs are pointers in
   the DSP's memory (`NCHANSELPNTR`, `TCHANSELPNTR`); which port feeds which is open.
2. **AM and FM sound**: the made-up stations would need sound files. Mono, stereo
   and de-emphasis would be textbook formulas. This cannot show whether the
   real unit uses 50 or 75 us: the meaning of register 06 would go in as our
   assumption and come out again.
3. **HD Radio and DAB**: a C66x core for QEMU (none is known to us), its EDMA and
   mailboxes, and a digital radio signal to decode. By far the largest part, with
   little gain.

Reading the Dirana3 on a real board (its ROM, or a recording of its output for a
known signal) is the only way past the approximation.
