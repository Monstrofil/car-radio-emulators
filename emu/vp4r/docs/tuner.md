# The AM/FM tuner and the radio's region

Sources: the stock binaries of USA 40.1.0 and Europe 39.2.0 (`rs_radio`,
`as_audio_service`, `rs_master_tuner`, `vs_cal`, `vs_vp4_diag`,
`libpasi2cabs.so`, `libvs_callib.so`), and what they wrote to the model. There is
no public manual of the chip, and no radio was measured. "Inferred" and
"assumed" mark what neither code nor trace states.

## Chips

| chip | where | state |
|---|---|---|
| NXP Dirana3 (SAF775x): two AM/FM tuners, RDS, audio DSP | I2C4, address 0x1c, the guest's `/dev/pasi2c3` | `machine/dirana3.c`; stations have no sound, see [sound.md](sound.md) |
| NXP TEF7006, traffic messages, Europe | named by the driver | not modelled |
| "Saturn" DAB receiver, Europe | SPI | not modelled, DAB opens nothing |
| HD Radio, USA | program on the SoC's DSP1, see [sound.md](sound.md) | not modelled, no station has it |

The VP4 has a Silicon Labs Si476x instead. Only the stations file and the RDS
encoder (`machine/radio_air.c`) are shared with its emulator.

## Virtual air

`--air FILE`; `guest/air-us.ini` (default, with a description of the format) and
`guest/air-eu.ini`. All stations are made up. The running radio notices changes of
the file. `-- -global saf775x.trace=on` writes every transfer to `devices.log`.

## Registers

One byte below 0xF0 is a register, else three bytes are a DSP address: 24-bit
words, or 12-bit words in two bytes where address bit 14 is set. The second
tuner's registers are 0x60 higher.

| register | meaning |
|---|---|
| 00 write | mode << 4 \| band (0 FM, 2 AM), frequency (10 kHz or 1 kHz units, 15 bits), bandwidth and antenna, flags |
| 00 modes | 1 preset, 2 search, 3 measure another frequency, 4 jump, 7 end |
| 00..06 read | time stamp in bits 7:5 (0: not ready), level (dBuV + 8) * 2, adjacent channel, multipath, offset, bandwidth, modulation; AM: offset at 03, bandwidth at 04, modulation at 05 |
| 07, 08..10 | RDS status (0x80 new, 0x40 lost, 0x02 in step); four blocks and their errors |
| 09 | RDS on or restart |
| 06 write | 1, or 2 in market regions 3, 5, 7 and 9: de-emphasis 50 or 75 us, inferred, see below |
| 12, 74 | AGC, levels of both tuners |
| 13, e2, e6 | hardware, firmware and patch version |

Lines to the SoC: RDS data of each tuner (GPIO1_2, GPIO1_3), quality ready
(GPIO6_8), chip ready (GPIO3_14; while it is low the driver reads an error status
instead of data). Anything else is logged once and reads as zero.

Assumed: 5 ms to tune, RDS in step after two groups, stereo from 30 dBuV, how
neighbours at 100 kHz spill over, and version bytes of a SAF7755.

## What decides the region

```
car: CAN 0x3F2, byte 1  ->  RH850  ->  vs_vp4_diag  ->  vs_cal: Common.Destination
Destination  -> market table (libvs_callib.so) -> tuner configuration, DAB, ...
tuner configuration -> market region (rs_radio) -> band tables, RDS or RBDS
```

- The country is the **car's configuration**, which the radio stores in
  `/datastore/vs_calibration_{1,2}.cfg` and uses from its next start. In cars with
  the PROXI alignment it is byte 106 of that data (from the code, not tried).
- A dealer tool can write it by diagnosis; `Destination_Override` then protects it
  from the car's message (from the code, not tried).
- The market and band tables of the two builds are the same. Known countries:
  2 = USA, 7 = the factory value of the European build, 16 = China.
- The board strap's area code does not decide the tuner's region: the American
  build below ran with the American strap in both rows.

The RH850 model sends the message once per start, when `vs_vp4_diag` says that it is
ready (IPC message 0xB3; earlier ones are lost), then "configuration complete",
after which `vs_cal` saves by itself:

```sh
./vp4r-vm run --rh850=--vehicle-config=0x3f2=c00732401d200102   # Europe, DAB
./vp4r-vm run --air guest/air-eu.ini                            # now a European radio
```

The other bytes are equipment (seats, microphone, antenna, USB ports); byte 3
bit 6 is DAB.

## Two builds, two countries (measured 2026-12-24)

Same stations for all; frequencies from the tuner's register writes, the rest from
the screen.

| | USA 40.1, country 2 | USA 40.1, country 7 | Europe 39.2, country 7 | Europe 39.2, country 2 |
|---|---|---|---|---|
| FM | 87.75, 87.9 to 107.9 | 87.5 to 108.0 | 87.5 to 108.0 | 87.75 to 107.9 |
| FM step of the arrows | 0.2 | 0.1 | 0.05 | 0.05 on the screen, the tuner rounds to 0.1 |
| 98.4 MHz | **cannot be typed**, seek passes it | **received** | received | received; it can be typed |
| AM | 530 to 1710, step 10 | 531 to 1611, step 9 | 531 to 1611, step 9 | 530 to 1710, step 10 |
| register 06 | 2 | 1 | 1 | 2 |
| programme types | RBDS: 6 is Classic Rock | RDS: 6 is Drama, 10 is Pop | RDS: 6 is Drama | RBDS: 10 is Country |
| RDS name and text | yes | yes | yes | yes |
| stereo, AF and TP signs | none | AF (off) | ST, AF (on), TP | ST |
| sources | AM, FM, SiriusXM, HD | FM, AM; DAB only with the DAB bit, see below | FM, DAB (bit set); AM in the list | AM, FM, SiriusXM, HD |
| station list | not looked at | the stored one; "Refresh" did not end in 90 s | builds itself, "Refresh" ends | not looked at |

So an American radio in a European car needs **no other firmware** to receive
98.4 MHz: the country in the car's configuration does it. What stays American is
in a read-only file of the firmware, `rs_tuner_service_config.cfg`:

| setting | USA | Europe |
|---|---|---|
| `FEATURE_50kHz` | 0 | 1 |
| `FEATURE_STATIONLIST_FM`, `FEATURE_MNL_STATIONLIST_FM` | 0 | 1 |
| `FEATURE_TRAFFIC_ANNOUNCEMENT`, `FEATURE_TMC`, `FEATURE_PTY_ALARM`, `FEATURE_RADIOTEXT_RT_PLUS` | 0 | 1 |
| `FEATURE_SERVICEFOLLOWING`, `FEATURE_DABSERVICE_FOLLOWING`, `FEATURE_PHASEDIVERSITY`, `FEATURE_ST_ICON` | 0 | 1 |
| `FEATURE_PI_IGNORE`, `FEATURE_SCAN`, `SUPPORT_HD` | 1 | 0 |

`rs_mastertuner_config.cfg` has `SUPPORT_DAB` 0 and 1. Which of these explains the
station list that does not refresh was not tried.

**What our own frame did.** The other bytes were varied on the American build with
country 7:

- **The DAB button comes from the frame's DAB bit, not from the country.** With
  `c00732401d200102` the Media page offers FM, DAB; with the bit clear
  (`c00732201d200102`) FM, AM. On the American build the button has no use:
  `rs_radio` is told that there is no DAB, and an American unit probably lacks the
  receiver.
- **A change of the screen's language did not come from the frame.** With country 7
  the HMI came up in another language than English, with either frame. After its
  stored state was deleted in the VM, the same country and frame gave English. So
  neither country 7 nor our bytes choose that language. Country 7 selects another
  list of languages (`eLanguageSet` 2 instead of 1), and a unit normally hears the
  language from the car, which nothing sends here ("language Info read from CAN
  Failed"). That the stored choice means another entry of the other list is
  inferred.

In the European region, seek steps through the stored station list. A list from
another place makes it stop on empty channels.

**De-emphasis.** The code does not name register 06. That it is the de-emphasis is
inferred: the market tables of `rs_radio` set it to 2 for four regions only. Three
of them are in use, for the tuner configurations that the code calls
`NORTH_AMERICA`, `SOUTH_AMERICA` and `KOREA_TAIWAN`; Europe, Australia, Japan, China
and the rest of the world stay at 1. The first group broadcasts with 75 us, the
second with 50 us. The setting follows the country, not the build. The model has no
sound to hear it.
