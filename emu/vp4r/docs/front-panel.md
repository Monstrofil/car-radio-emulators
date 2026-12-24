# The front panel

The buttons and knobs under the radio's screen: how the stock software learns of them,
and what stands behind them in the VM.

```sh
./vp4r-vm run --sdl                 # a window: the radio's screen, the panel under it
./vp4r-vm run --sdl --no-panel      # only the screen
./vp4r-vm run --vnc --panel         # both over VNC; without --panel only the screen
./vp4r-vm key                       # lists the buttons
./vp4r-vm key driver-warmer --hold 2
./vp4r-vm knob volume 3             # also tune and fan; below 0 to the left
```

`key` and `knob` move the pointer of the panel's console and click there: the same way
as the mouse in the window.

| with the mouse | |
|---|---|
| button | pressed as long as the mouse button is down, also if the pointer slips off |
| knob, turn | the wheel over it; or drag its ring round, one step for 15 degrees; or click the ring right or left of the cap, one step |
| knob, press | click its cap. On the fan knob the upper half is OFF, the lower half AUTO |
| screen | a finger, as without the panel |

`--sdl` shows the panel, because a window is for people and some functions can only be
reached with these buttons. Everything for programs stays as it was: `screendump`,
`tap`, the tests and `--vnc` see the radio's console alone. The panel is always there,
only its picture is not always shown, so `key` and `knob` need no window.

## Who does what

```
 mouse, key, knob          machine/vp4r_panel.c     guest/rh850.py      the stock software
 QEMU's console "panel" -> which control, lamps <-> RH850 --- SPI ----> ps_key_handler, ss_power
                             |                      car.py: climate <-> vs_can -> Climate page
                             +-> touch controller   unit, ESC, stop-start
```

- `machine/vp4r_panel.c` draws the panel and tells the car's bus which control is
  pressed. It knows nothing of what the controls do. The drawing is our own.
- `guest/rh850.py` passes on what the radio's companion controller would.
- `guest/car.py` is the rest of the car. **It is a stand-in**: we have no firmware of
  the climate unit, nor of the units behind ESC OFF and stop-start OFF. The messages to
  and from the radio are those of the stock software; what a press does (that AUTO
  switches the A/C on, that front defrost ends AUTO, which speed the fan starts with) is
  our choice.

The link between the panel and the car has our own format, the real one is unknown: to
the car two bytes, control and value (1 pressed, 0 released, or the steps of a knob); to
the panel three, `5a`, the lamps, and the lamps inverted.

## The controls

"Seen" is what the running stock software did after the message (USA 40.1.0).

| control | goes to | message | seen |
|---|---|---|---|
| VOLUME, turned | `ps_key_handler` | `0x8b`, knob 9000 | the volume pop-up |
| VOLUME, pressed | `ss_power` | `0x78`, user mode 0 and 1 | the radio goes off, sound and screen; with the next press both come back, the screen after 7 to 17 s; **inferred**, see below |
| MUTE | `ps_key_handler` | `0x8a`, key 7000 | "Music Muted" beside the clock, and off again |
| SCREEN OFF | `ps_key_handler` | `0x8a`, key 7002 | black screen, "Touch Screen to turn On"; a second press or a touch switches it on. A new temperature is shown for a moment |
| TUNE, turned | `ps_key_handler` | `0x8b`, knob 9001 | the next frequency; in a list the next line |
| BROWSE ENTER | `ps_key_handler` | `0x8a`, key 7001 | the list of stations; in it, the marked line is chosen |
| temperatures, fan, OFF, AUTO, A/C, recirculation, defrosts | the climate unit; the radio hears of it by `vs_can` | `0x41` | the Climate page, and on other pages a frame round the temperature that changes |
| ESC OFF | the brakes' unit | - | nothing in the radio, only the lamp |
| stop-start OFF | the engine's unit | - | nothing in the radio, only the lamp |

Module 0x11 is `ps_key_handler`, 6 `vs_can`, 8 `ss_power`.

- `0x8a`, a key: number (16 bits), 1 pressed or 0 released.
- `0x8b`, a knob: number (16 bits), direction (0 is clockwise), steps.

`ps_key_handler` gives both to `sa_vp4_sal_service`, which has a table from these
numbers to its events, and the HMI's `libui_gtf_plugin.so` has one with the same
numbers. Neither gives them names: which key is which was tried out. 7003 is "back", for
which this panel has no button. 7010 to 7013 make the radio show the driver's (7010,
7011) or the passenger's temperature. Whether the RH850 reports these buttons as keys
too, besides the climate unit's message, is not known. We do not: the message alone is
enough for the same picture.

**The button on the volume knob.** No key number from 7000 to 7029 that we tried turned
the radio off. What does it is the user mode in the RH850's power message to `ss_power`
(byte 6 of `0x78`). So the RH850 probably watches this button itself and sends that
message. That is a conclusion, not something we have read.

**ESC and stop-start.** The software has names for signals of both
(`ESC_HARD_BUTTON_STAT`; the engine's stop-start status, display and warning). The first
is used only for the page of the driving modes, which this unit does not show; for the
others `sa_vp4_sal_service` has no handler. The warnings themselves appear in the
instrument cluster, not in the radio. So the car's side only keeps the state and lights
the lamp.

## The climate messages

`vs_can` sends `0x43` without content when it starts, and gets `0x41`, the state of
everything. It must have **exactly 36 bytes**: the handler copies what comes to a buffer
of that size on its stack, and 38 bytes ended the program.

| byte of `0x41` | |
|---|---|
| 0, 1, 2 | "operation" of fan, passenger's and driver's temperature; not needed |
| 3, 5 | driver's and passenger's temperature: half degrees Celsius above 8 (16 is 16.0, 40 is 28.0); 15 and less LO, 41 and more HI |
| 4, 6 | the same for a car with manual climate control; not used |
| 7, 8, 9 | recirculation, A/C, AUTO |
| 10 | fan, 0 to 7 |
| 11 | air to: 1 face, 2 face and feet, 3 feet, 4 windscreen (front defrost), 5 feet and windscreen |
| 12, 13 | rear defrost, SYNC |
| 14 to 31 | the rear zone; not used |
| 32, 34 | MAX A/C, maximum defrost |
| 35 | 0: "Climate Off" |

The page's own buttons come back as `0x42`: feature, value, two bytes 0. The value is
the state that the user wants, for "up" and "down" 1 pressed (and another feature with 2
for released).

| feature | |
|---|---|
| `01` `02` `03` `04` | air: feet and windscreen, face, face and feet, feet |
| `05` SYNC, `06` on, `07` AUTO, `08` A/C, `09` recirculation, `0a` front, `0b` rear defrost, `77` MAX A/C | 0 or 1 |
| `10` | fan to this speed |
| `11`/`12`, `13`/`14` | fan up, down |
| `19`/`1a`, `1b`/`1c` | driver's temperature up, down |
| `21`/`22`, `23`/`24` | passenger's temperature up, down |
| `18`, `20` | set a temperature; from the code, not seen |

Other features (the rear zone, `79` to `7b`) are logged as unknown.

## Inside QEMU

- The machine has two graphical consoles. The first, device `screen`, is the radio's, as
  before. The second, device `panel`, shows a copy of it with the panel below.
  `patches/0013` adds `-display sdl,device=ID`: a window for one console. Without it SDL
  opens one window for each, and the panel would stand beside the radio's screen. The
  patch also puts the pointer right in a window whose size was changed.
- A click in the upper part goes to the touch controller by QEMU's pointer events, a
  click in the lower part to the panel. Where the button went down decides, until it is
  released.
- The panel is the machine's device `panel`; its property `controls` says where each
  control is in the picture. The option `-machine panel=CHARDEV` connects the car.
- If nobody reads the link, at most 1 KiB waits and further presses are dropped.
- Presses while the machine is stopped are lost, as QEMU drops them; a button that is
  held then is released when the machine goes on, also after a snapshot.

Tests: `./vp4r-vm check panel_buttons panel_knobs panel_touch panel_lamps panel_reset
panel_stopped panel_snapshot panel_nobody_reads car`.
