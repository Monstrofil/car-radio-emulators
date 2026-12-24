# The tuner: US and European FM on this radio

How firmware 18.45.01 NA drives its AM/FM tuner, and what the same firmware does as a US and as a European unit.
Seen in the emulator (`hw/si476x.c`, made-up stations), not on a real radio.

- **Measured**: seen on the emulated I2C bus, on the screen, or in the sound that the chip model puts out.
- **Read**: from the decompiled driver or the radio's own scripts and tables.
- **Assumed**: not known; see also the top of `hw/si476x.c`.

## Using it

```
./cmc-vm run -n                                   # US unit, stations of air-us.ini
CMC_AIR=my-air.ini ./cmc-vm run -n                # other stations; the file can be edited while the radio runs
./cmc-vm touch 320 68 3                           # hold preset 4 for 3 s: stores the station (2 s was too short)

./mkfram.py --product-id 334_EU_2014_0001_N_N_N --dest 7 eu/fram.img     # a European unit; the other images as before
CMC_VM=eu CMC_TUNERS=eu ./cmc-vm run -n           # with the European set of chips and air-eu.ini
```

`-global si476x.trace=on` logs every power-up, property and tune in `qemu.log`.
`-global si476x.i2s-dump=PREFIX` writes what the chip's digital audio pins carry to `PREFIX-62.wav`.

## Hardware

| I2C1 | Part | Use |
|---|---|---|
| 0x62 | Si4761 (US), Si4766 (EU) | main tuner |
| 0x60 | Si4766 (EU only) | second antenna: phase diversity with the main tuner |
| 0x63 | Si4769 | background tuner: looks for stations while the main one plays |
| 0x17 | HD Radio processor (US) | gets the main tuner's I/Q signal. Not emulated |

Which chips are fitted comes from the driver's command line, which the firmware chooses by market. All share one reset line
(GPIO 91). No interrupt is used: the driver polls.

Sound: the tuner's I2S output goes to the audio DSP (SPI3, chip select 1), which selects the source and does volume and
tone. In a US unit the main chip's I2S pins are set up as input, for the HD Radio processor's use. The DSP is not
emulated and its program is not understood, so **the tuner is silent**. No bypass was made.

## How the driver uses the chip

1. Reset, power up in boot mode, load a patch (49 lines for FM, 297 for AM), power up again as FM or AM. A change
   between FM and AM does all of it again. In a US unit the background tuner gets no patch.
2. Pin setup, then about 100 properties.
3. Tune, poll until it is complete, read back property 0x0100. If that is not 37209 the driver starts again at 1. Without a chip it
   did so for ever: those were the 300 polls a second.
4. Seek is done by the driver, not by the chip: tune one step, read the signal quality, compare with its own thresholds.
5. RDS: read the FIFO every 80 ms.

## What selects the region

Two values in FRAM. Nothing in the menus changes them.

- **Market** in the product id, written at the factory (`NA`, `EU`, `RW`, `JP`, ...).
- **Destination code** (`DEST`), which the car sends over CAN: 2 = USA, 7 = Germany.

The tuner script combines them:

| Market | Destination | Result (measured) |
|---|---|---|
| NA | USA | US tuner |
| EU | Germany | European tuner |
| NA | Germany | **the tuner driver is not started at all**; the radio button does nothing useful |
| EU | USA | European tuner, but "Invalid Destination Code" stands in place of the station's name |

## US unit against European unit

Same firmware; only FRAM and the chips fitted differ.

| | US (`NA`, 2) | Europe (`EU`, 7) | |
|---|---|---|---|
| FM band | 87.7 to 107.9 | 87.5 to 108.0 | measured |
| FM seek step | 200 kHz | 100 kHz | measured |
| FM keypad | odd tenths only: after "98" the 4 is grey | every tenth, and 50 kHz (98.45) | measured |
| 98.4 MHz | cannot be tuned | tunes, name shown | measured |
| De-emphasis, property 0x0302 | 0 = 75 us | 1 = 50 us | measured |
| AM | 530 to 1710, step 10 kHz | 531 to 1611, step 9 kHz | measured |
| Long wave | no | limits are set (153 to 282, step 3 kHz), but the radio offers only AM and FM | measured |
| RDS setup in the chip, property 0x4002 | 161 | 161, the same | measured |
| Programme type names | US table (RBDS) | European table (RDS) | measured |
| Phase diversity | no | yes, two chips | measured |
| HD Radio, SiriusXM buttons | yes | no | measured |
| Screen | 98.5 | 98.40 MHz, German, 24 h clock | measured |

Of 96 FM properties of the main tuner 65 differ: besides de-emphasis they are soft mute, stereo blend, treble cut and channel
filter (the European ones act faster and narrower), HD Radio control, and the tuning error a station may have (0x2000: 100 against 50).

De-emphasis in the chip's I2S output (model of the chip; station with 50 us pre-emphasis):

| Tone | EU unit (50 us) | US unit (75 us) |
|---|---|---|
| 1 kHz | 0 dB | -0.5 dB |
| 5 kHz | 0 dB | -2.8 dB |
| 10 kHz | 0 dB | -3.35 dB |
| 15 kHz | 0 dB | -3.5 dB |

## A US unit in Europe

Measured with a US unit and stations on 87.5, 94.3, 98.4, 102.2 and 108.0:

- Seek finds only 94.3. Stations on even tenths are stepped over and cannot be typed in; 87.5 and 108.0 are outside the band.
- What can be tuned sounds dull (table above).
- The station's name and text are right; the programme type is named from the wrong table ("Information" shows as "Sports").
- Changing only the destination code turns the tuner off (table before).

**Fixed in the firmware:** the tables per region (band, step, de-emphasis, properties), the matrix of market and destination, and the
pairing of the 200 kHz step with 75 us. No menu or single setting offers "US radio with European steps".

**Follows the configuration:** which of the tables is used. The NA firmware holds the European one complete, and with a European
product id and destination it runs as a European radio. That also worked with the US chips and no chip at 0x60. This does not show that
it is safe or complete on a real US unit: the chips' real revisions, the HD Radio path of the US board, the real sound
path and the car's answers on CAN were not part of the test.

## Presets

Holding a preset stores it, with or without a tuner chip. Earlier tests touched the screen for 0.15 s only.

After a restart a stored preset can be gone from the screen, though the database still has it. That is the firmware's
logic, not a fault of the emulation (read, then confirmed by a test): slots that were never stored have the frequency -1. If the
tuner script finds one such slot at the start, it shows the whole list with the region's defaults. With all 12 FM and 12 AM slots filled in the
database, the stored presets came back after a restart.

The station heard last does not come back either: 88.5 was saved, the radio started on 87.7. Not explained.

## Not understood

- The revision of the real chips; the model answers as A30 with ROM id 5, the newest the driver has patches for.
- What the patches change. They are encrypted; the model counts the lines and ignores them.
- Command 0x1E, asked after each tune: the driver wants two values not above 1. The model answers 0.
- Command 0xF1: accepted, no effect.
