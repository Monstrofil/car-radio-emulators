# The radio: ACM, tuner, region

The unit with the screen (APIM, "SYNC 3") has no tuner. FM and AM, amplifier,
CD and volume knob are in the audio control module (ACM), another box on the
car's CAN bus. The APIM shows the radio and sends requests; the vehicle
microcontroller (VMCU) passes the frames on.

**Sources.** *firmware*: read from the unmodified programs of build 26057
(`VS_CANShadow`, `HMI_AL`, `AudioModeResrcServer`). *measured*: seen on the wire
or on the screen of the virtual unit. *chosen*: what our ACM (`sync3_acm.c`)
does where the firmware does not say. No real ACM was read.

## Region and step

There are three settings, and they are independent:

| | Decided by | Decides |
|---|---|---|
| APIM, tuner region | configuration values 42 and 43, the country code (as-built data in the VMCU) | range and step of the *Direct Tune* keypad, number of decimals |
| APIM, tuner market | configuration value 35 | whether there is a *Direct Tune* button at all; see below |
| ACM | its own software or configuration; **not in this firmware** | what the tuner receives, step of seek and scan, de-emphasis |

The APIM's table (firmware, `GetTunerRegion` and `Tuner_Set_HMI_Config` in `HMI_AL`):

| Region | FM, MHz | Step, kHz | AM, kHz | Step, kHz | Shown |
|---|---|---|---|---|---|
| `NA_CAB` North America, and any unknown country | 87.9-107.9 | 200 | 530-1710 | 10 | 98.1 |
| `EU_GCC` | 87.5-108.0 | 50 | 531-1620 | 1 | 95.35 |
| `ASIA_AUS_SP_AF` | 87.5-108.0 | 50 | 522-1710 | 1 | 95.35 |
| `SA` South America | 87.5-108.0 | 100 | 530-1710 | 10 | 98.1 |
| `JPN` | 76-90 | 100 | 522-1629 | 9 | 80.0 |

Configuration 35, "Radio Tuner Market", is 0 without and 1 with RDS. The HMI's
FM and AM pages follow it (firmware, `FMScreen.qml`; measured in all three
combinations):

| Country | 35 | Button at the top right | Title | Direct tuning |
|---|---|---|---|---|
| US | 0 | Direct Tune | 98.1 | 87.9-107.9 in 200 kHz |
| DE | 0 | Frequency (the same button) | 88.80 | after "95.3" the keypad offers 0 and 5; 95.35 is sent as 387 |
| DE | 1 | TA | the station's name, "AF" | none on this page |

The TA button is not the plain switch of the radio settings: it also controls the
search for a station with a traffic programme. With TA on and a station without
one (the HMI shows a struck-through "TA") a tap sent 2 again, or nothing; what a
real ACM answers then is not known.

With a second tuner for the list of stations there is "Browse" in that place.
Values 31 and 28 are HD Radio and DAB.

So a car moved from America to Europe needs up to three changes. With the country
code alone the keypad accepts 95.35, but an American ACM may refuse it or seek in
steps of 200 kHz; nothing in this firmware can change that.

What an ACM does with a frequency off its own raster, and its de-emphasis, can
only be learned from a real ACM or a dump of one.

## Frequencies on the bus

FM: `n = (MHz * 10 - 760) * 2`, that is steps of 50 kHz from 76 MHz (firmware;
measured: 98.1 is 442). AM: `n = kHz - 153` (firmware). 11 bits. The raster of
the bus is therefore fine enough for every region.

## APIM to ACM

As signals in the VMCU's CAN messages, by number (`0x0100xxxx`). A request is
followed by the idle value of all its signals.

| Signals | Meaning | |
|---|---|---|
| `bd`=1, `bc` frequency, `be` HD programme | tune in the current band | measured |
| `fb`=0, `fe` band | band: 1 FM1, 2 FM2, 4 FM Autoset, 5 AM1, 6 AM Autoset, 7 8 12 DAB, 9-11 SDARS | firmware; 1 and 5 measured |
| `fb`=1, `fc` = `fa` preset, `fe` band | recall a preset | measured |
| `fb`=6, `fc` pages, `fd` list | send the list of presets. Lists: 1 FM1, 2 FM2, 4 FM Autoset, 6 AM1, 5 AM Autoset | firmware; 1 and 6 measured |
| `b3` preset | store the current station | measured |
| `ee` | 1 stop, 2 seek up, 3 seek down, 6 and 7 the buttons held; 12 "Autoset" | firmware; 12 measured |
| `ce` treble, `bf` middle, `cf` bass, `cc` fade, `cd` balance | value + 7, idle 15 | measured |
| `c2` requester, `c3` operation, `c1` source, `c0` priority | who may use the loudspeakers, see below | measured |
| `b5` TA: 2 on, 3 off; `b9` news: 1 on, 2 off; `b0` regional: 2 on, 1 off; `b6` AF: 3 on, 2 off; `b7` DAB service link | settings | firmware; TA and news measured both ways, regional to on, AF and `b7` to off |
| `48` radio text, `4a` HD Radio | settings | firmware |

## ACM to APIM

Bytes in the order of the CAN frame; the VMCU's messages to the SoC carry them
last byte first (firmware: `VS_CANShadow` turns them round; measured).

| Frame | Content |
|---|---|
| `0x2d5` | b0[2:0] band (1 FM1, 2 FM2, 3 FM Autoset, 4 AM1, 5 AM Autoset), b0[7:3] PTY, b1[0] b2 b3 PI, b4[2:0] b5 frequency, b4[7:6] AF, b6[5:3] hardware error, b6[7:6] radio error |
| `0x1e9` | RDS programme service name, 8 characters |
| `0x2dc` | b0[4:0] current preset, 31 none; b0[7:5] function status; b1 preset just stored; b3[4:0] mixed preset |
| `0x2d8` | b1[7:3] volume, b1[0] volume moves, b1[2:1] CD error, b2[3:0] middle + 7, b2[7:4] seek mode |
| `0x2d9` | b1[3:0] treble + 7, b1[7:4] bass + 7, b2[3:0] fade + 7, b2[7:4] balance + 7, b3[7:4] speed compensated volume, b4[2:1] regional (2 is on) |
| `0x2f5` | b0[7:4] current band, b0[3:2] result of direct tuning, b0[1:0] of Autoset, b1[7:3] seek mode |
| `0x1e6` | answers about the loudspeakers |
| `0x2d6` | b6[7:6] news (1 is on), b6[5:4] TA (1 or 2 is on), b6[3:2] AF jump, b0-b3 chosen PTY |
| others | `0x2f7` HD Radio; `0x2de` DAB; `0x2da` `0x2db` `0x2e6` CD |

Note that bands have other numbers here than in the request.

## The loudspeakers

The APIM asks before each source plays (firmware, enumerations in
`AudioModeResrcServer`; the exchange itself measured):

1. at the start operation 5 "get all": `0x1e6` with response 4 "update";
2. operation 1 "request", source 0 AM/FM, priority 7: response 1 "accepted",
   then an update with status 4 "granted";
3. at ignition off, operation 3 "release all".

`0x1e6`: b0[1:0] response code, b0[4:2] operation, b0[7:5] response; b1[3:0]
source, b1[4] requester; b2[0] requester of the update, b2[3:1] status, b2[7:4]
priority; b3[3:0] priority and b3[7:4] source of the update.

Sources: 0 AM/FM, 1 disc, 2 SDARS/DAB, 4 voice, 6 telephone, 8 APIM, 10
navigation, 13 Bluetooth, 14 USB, 15 iPod. Priorities: 0 emergency .. 7 radio, 8
disc, 10 news, 11 AUX, 12 Bluetooth, 13 mute.

Without any ACM the Audio page stayed empty and grey (measured); which of its
frames is the least that is needed was not tried.

## Our ACM

- Region, step and the stations are in the car's file (`acm-fm`, `acm-am`,
  `station`). All stations are invented.
- Any frequency in the range is tuned to; there is a name only where a station
  is. One off the raster is tuned to as well, and logged: whether a real ACM
  refuses it, rounds it or takes it is the open question above, and our step
  answers nothing about it. Seek goes to the next station of the file, whatever
  the step, round the end of the band.
- The volume in `0x2d8` is always 10. The knob and its real range are not
  modelled.
- Presets are kept while the machine runs, not longer. A real ACM keeps them.
- One entertainment source at a time; telephone, voice and news interrupt it.
- The radio has no sound here. It is made and amplified inside the ACM; the APIM
  only selects the source over CAN (measured: while FM plays, it starts none of
  the APIM's sound links). The APIM's own sound, such as a USB stick's, leaves it
  as the codec's analogue outputs, presumably to the ACM (inferred).

Not done, and logged: lists of presets (they come through a transport protocol
on another CAN id, so the buttons say "Preset 1" and not the frequency), Autoset,
seek with a held button, HD Radio, RDS other than PI, PTY and name, DAB, CD.
Seek itself has not been exercised: this HMI has no button for it on the screen,
the car has them on the wheel and the ACM's panel.
