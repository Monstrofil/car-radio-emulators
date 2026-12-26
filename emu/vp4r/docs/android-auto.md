# Android Auto by cable

`--android-auto` puts a virtual Android telephone into the car's USB socket:

```sh
./vp4r-vm run --android-auto stand-in           # a program of this project plays the app
./vp4r-vm run --android-auto 127.0.0.1:5277     # the genuine app, on a telephone of yours
```

With the genuine app there is a complete session: picture, touch, buttons, sound, microphone,
day and night, driving, unplugging, [see below](#with-the-genuine-app). With the stand-in the
stock software goes as far as the **check of the telephone's certificate**, and ends there.
Measured with USA QR40.1.

## First: the country

Which two of the projections a unit offers depends on the country in the car's
configuration (`ProjectionMode`, calibration item 0x1ee):

| country | `ProjectionMode` | offered |
|---|---|---|
| 16, China | 5 | CarPlay and Baidu CarLife |
| the others | 0 | CarPlay and Android Auto |

With CarLife the radio finds the telephone, asks for the accessory protocol, and then
leaves it alone. The car tells the country, as described in [tuner.md](tuner.md);
the radio stores it and uses it from its next start. If a unit is set to 16, send another
country once, then start again:

```sh
./vp4r-vm run --rh850=--vehicle-config=0x3f2=c00232201d200102   # USA; the radio's region too
```

## What the radio does

`android-auto.log` beside the other logs has the stand-in's side of it, `devices.log`
(lines with `phone:`) that of the USB device.

1. The telephone is found behind the car's USB hub. The radio only takes a telephone
   that it has a use for: without MTP the page said "Device Not Supported", whatever
   the telephone answered about the accessory protocol. So the model offers MTP, as a
   locked Android telephone does: a name, a session, no storage.
2. `mm_gal_service` asks for the accessory protocol, names itself, and the telephone
   comes back as an accessory with two pipes.
3. On the pipes the radio asks for version 1.3, and begins a handshake with TLS 1.2, as
   the client.
4. The handshake with the stand-in is completed (ECDHE-RSA-AES256-GCM-SHA384). Then
   the radio says what it thinks of the certificate: status -3, refused. On its
   screen: "There was a connection error with your Android Auto device."

That is the right answer. A current telephone has a certificate that leads to a root of
Google, which the radio's receiver library knows. The stand-in makes one of its own for
each run. We have no genuine one, and do not look for a way around the check.

The radio has a certificate for the telephone too. The stand-in can ask for it
(`guest/aa_phone.py --ask-certificate`) and notes nothing but its dates: valid from
2014-07-04 to 2046-09-22.

After a failure the radio ignores the telephone when it is plugged in the next time, and
takes it again the time after that.

## With the genuine app

Google has a server in the app for testing head units, and adb brings it to the
computer. [android-phone.md](android-phone.md) has a virtual telephone for it and says how
to get the app into it; a real telephone with developer settings should do as well (not
tried). With the virtual one:

```sh
./phone/vp4r-phone start
./phone/vp4r-phone server
./vp4r-vm run --android-auto 127.0.0.1:5277
```

The bytes go from the VM's USB pipes to the app and back. The VM has no network of its
own for this: `guest/aa_relay.py` runs beside it in a sandbox of its own, sees nothing of
the VM but the telephone's socket, and calls only this address, when the radio says its
first word. The server must run before that: the radio comes back only the time after
next. The app's server handles one session. After it, `vp4r-phone server` again, and for
a sure start also the radio again.

Measured on 2026-12-24 with USA QR40.1 and Android Auto 18.1.664404, both unmodified, the
radio's clock and the telephone's both right:

| step | |
|---|---|
| version | the radio asks for 1.3, the app answers 1.7 and goes on |
| TLS handshake | completed, TLS 1.2, 1 s |
| the app looks at the radio's certificate | accepted: it goes on with the session |
| the radio looks at the app's certificate | accepted, status 0 |
| service discovery | completed |
| the app's first setup, on the telephone | completed, see [android-phone.md](android-phone.md#the-first-setup) |
| channels | all opened, see [below](#the-channels) |

### A session, item by item

2026-12-25, the same versions; the app on the virtual telephone, the video decoder of
[video-decoder.md](video-decoder.md). "Seen" is on the radio's screen.

| | |
|---|---|
| picture | seen: the launcher, Settings, media, telephone, in the radio's own frame |
| touch | seen: taps open what is under them, dragging scrolls |
| TUNE, BROWSE ENTER | seen: a frame goes from item to item, and enters it |
| VOLUME, MUTE | seen: the radio's own pop-ups |
| to the radio's menu and back | seen: Apps, and the "Android" button brings the session back. The title that plays on the telephone stays in the radio's status bar |
| sound of media | a test tone from VLC, 48 kHz: 140 s on McASP7 without a gap, both pitches right |
| guidance | spoken instructions of Organic Maps, navigating on the telephone's own screen: they come out of McASP8, while the media goes on in McASP7. The media is not made quieter in there; whether the sound chip would do it is not known |
| microphone | the Assistant listens ("Hi, how can I help?"): 848 packets of 10 ms, each confirmed by the app, until the Assistant closed it. They held silence. Since then `run --mic FILE.wav` and `vp4r-vm mic FILE.wav` give the port a sound; not yet tried with the app. Peaks have to stay below -12 dB, see [sound.md](sound.md#the-microphone) |
| `car light night`, `day` | the app notes night mode true and false within 0.1 s. Its own pages look the same in both; a map would not |
| `car gear D`, `car speed 50` | seen: GameSnacks and "Customize" turn grey and do not open; with P and 0 they do. Which of the two signals counts was not tried |
| `car cable out`, `in` | seen: the radio leaves the session for its page "Phone", without an error; after `vp4r-phone server` and `in` the next one comes up by itself. Six times in a row with `--clock host`, each with a picture |
| a session that is up before the menus are | the radio stays on its own page and asks for no picture until "Android" is pressed; seen once with `--clock host` |

**Not tested, and why:**

- **Google Maps does not run on the car's screen.** The app ends with an error in both
  attempts: "Not google-signed" in the telephone's log, and Android refuses the
  permission `CAPTURE_VIDEO_OUTPUT`. That this comes from Redroid's public test keys is
  inferred. It is the telephone's limit, not the radio's, and we do not go around it.
- **Another map on the car's screen**: Android Auto takes navigation apps only when they were
  installed by Google Play, which needs an account. Organic Maps from F-Droid was refused,
  also with "Unknown sources" on; that switch helps media apps only.
- The Assistant's answers and News need an account.
- Calls: this telephone has neither Bluetooth nor a telephone network. The page "Phone" opens
  and is empty.

### The clock

The radio in the VM is slower than a real one, and the app on the telephone does not wait.

- **Counted clock (the default): slow and steady.** The radio's time runs at about 0.2 of
  real time while the launcher stands still and 0.1 with media. Sound is complete in the
  WAV files, but the radio reacts late. The app gives up some requests after 5 s: once media
  did not start for that reason, and did at the next try.
- **`--clock host`: real time, but media can end the session.** In one session 5 minutes of
  media ran at the full rate, all 7900 packets confirmed. In others the radio ended the
  session after half a minute to three minutes of media, seven times in all. It sends a ping
  every second and stops when three have no answer. In those sessions it confirmed only
  about 12 packets a second of 23, its sound driver reported an underrun with each, and the
  answers to its pings waited behind the sound that piled up. So it is too slow then; what
  tips it over is not known. It is not our sound clock, which waited 12 times at most. The
  menus can need up to 20 s under this load. The session comes back after `vp4r-phone server`.
- **`--clock host` can still lose the decoder.** A watchdog in IPU2 fired although nothing was
  seen to hang, and the radio restarted IPU2; Android Auto kept its old decoder and showed a new
  picture every 2 s at best, until the next start. This came in 3 of 4 sessions with repeated
  unplugging. Most of it is fixed (`patches/0014`, see the [README](../README.md#faults-found-in-qemu)):
  none in the 6 rounds after that, but once more when an overloaded session had ended. It was
  not seen with the counted clock.

No single device model is the cause of the slowness: the time goes into translated code
and the TLB, see the [README](../README.md#what-keeps-cpu-0-busy).

### The channels

Read from the packets' lengths and times in a relay; the content is encrypted.

| channel | |
|---|---|
| 0 | control; a ping a second each way |
| 1 | video |
| 2 | input: touch, buttons, knob |
| 3 | the microphone, 16 kHz mono. The stand-in never gets so far: the radio refuses its certificate |
| 4 | media, 48 kHz stereo |
| 5 | guidance and the Assistant's sounds, 16 kHz mono |
| 6 | sensors: day or night, driving, and others |
| 7 | Bluetooth |
| 8 | what is playing |
| 9 | not determined; navigation's next turn is a guess |

**The version of the app matters.** With 15.1.653424, from August 2025, the radio refused
the certificate, status -3, and the app said "Communication error 8 - Your car's software
didn't pass Android Auto security checks". That certificate was valid until 2026-01-07.
The one in 18.1 is valid until 2027-02-17, so a newer app will be needed after that.

## The devices

| file | |
|---|---|
| `machine/usb_accessory_phone.c` | the telephone, `-device accessory-phone`: Android Open Accessory 2.0; its two pipes are joined to a character device |
| `machine/phone_mtp.c` | the MTP of a locked telephone |
| `machine/vp4r_usb.c` | also the car's hub, `-device vp4r-media-hub`. The firmware's port tables have the USB sockets behind a hub at the first port: the telephone is in its port 3, a memory stick can be in 4 |
| `guest/aa_phone.py` | the stand-in for the app |
| `guest/aa_relay.py` | from the telephone's pipes to a TCP port |

- The cable follows the program at the other end: while one is connected the telephone is
  plugged in, and when it goes, the telephone leaves the bus. Then the next one finds
  an ordinary telephone again.
- If the car resets the port or takes its power away, the program is disconnected.
- `vp4r-vm car cable out` pulls the cable out although a program is connected, and `in` puts
  it back; the program is disconnected and has to call again.
- A program that reads slowly makes the car wait. Nothing is dropped in a session.
- A session does not survive a snapshot: the telephone is unplugged after loading.
- Not modelled: sound over USB (a part of accessory protocol 2.0 that Android gave up
  with version 8), and Android Auto without a cable.
