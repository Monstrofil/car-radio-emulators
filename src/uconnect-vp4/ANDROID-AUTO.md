# Android Auto on the Uconnect VP4

An Android Auto receiver for this radio, by cable: its state, how to build it, and the study behind it. Seen with firmware
18.45.01 NA in the emulator, not on a real radio. "Guess" marks what was not measured.

The stock firmware image stays as it is. Android Auto goes on a copy, as added files and changes to three films (Flash files) of the
radio's interface, which are made on the user's own copy.

## State

**The genuine app refuses a self-signed certificate.** Android Auto 18.1 on the virtual telephone of `emu/vp4r/docs/android-phone.md`
was tried once (2026-12-25), joined with `emu/vp4r/guest/aa_relay.py`. Accessory mode and the version (1.7) were agreed, then the app
ended the TLS handshake: "Trust anchor for certification path not found". So it checks the radio's certificate against roots of its
own, and `--insecure` on our side cannot change that. No picture came; everything after the handshake is untested with that app.

Tested against a **stand-in** for the phone's app (`android-auto/stand_in_app.py`). The certificate is a file the build reads
(`overlay.sh`); the tests use a self-signed one.

| Part | State |
|---|---|
| Start | by itself with the radio. With the phone plugged in from the beginning the picture came 45 to 55 s after the start |
| Cable | the phone is switched to accessory mode; pulled out and plugged in again: works |
| Security | TLS 1.2. The receiver checks the phone's certificate against `--phone-ca`, and does not start without it. `--insecure` (`SSL_VERIFY_NONE`) turns that check off, only for tests; the log says so. The phone's own check of the radio is another matter: nothing here changes it |
| In the radio's interface | an entry among the apps, a page of its own, a source of the media page. See below |
| Video | 800x480 H.264, of which the middle 640x396 are seen, above the radio's bar with the apps. In the emulator the picture skips when the PC is busy: a picture takes 18 to 80 ms there |
| Touch | works, one finger |
| Sound | works: a tone comes out whole and even. It is a source of the radio like any other ("audioApp1"): choosing FM takes the sound from the phone, and tells it |
| Microphone | works: the phone opens it, and what is said into the car's microphone (`cmc-vm mic FILE.wav`, or `CMC_MIC=live`) arrives at the phone. A 5 s voice-like test came back with a correlation of 0.99 and the right level |
| Driving state | the radio tells the phone that the car drives, from the car's own gear and speed over CAN (`cmc-vm car gear`, `speed`). When it drives, the phone forbids video, the keyboard, settings and long messages; in P at rest it allows them. Without the listener it counts as driving |
| Day and night | from the car's light switch (`cmc-vm car light night`), over the same path. The phone's own pages look the same either way |
| Steering wheel | next and previous go to the phone while it plays; voice held long calls its assistant; phone held long opens Android Auto's page, or leaves it |
| Reversing camera | goes before Android Auto. The window was gone 0.12 to 0.35 s after the radio was asked for the camera (5 times, with the older window over the whole screen), and came back when it was over. It does not wait for the phone: with a stand-in that had stopped altogether the window still went away, and a test on the PC holds the cable for 1.5 s. Asked over D-Bus, since the emulator has no camera; its picture is black there. From 80 to 200 s after a start, 19 times, `radio.lua` heard of it 0.07 to 0.17 s after the request. The front camera, another page of the radio, was not tried |
| Phone calls, navigation in the instrument cluster, wireless | missing |

## Build and run

    android-auto/build.sh BUILD                                  # needs QNX_SDK; downloads ffmpeg
    android-auto/make-test-cert.sh CERT                          # or your own certificate and key
    android-auto/overlay.sh UPDATE BUILD/aa-receiver CERT/radio.pem CERT/radio.key --insecure OVERLAY   # for tests; else a PEM file with whom to trust
    CMC_VM=NEW_FOLDER ./cmc-vm create UPDATE --overlay OVERLAY   # a second radio beside the stock one
    CMC_VM=NEW_FOLDER ./cmc-vm run
    CMC_VM=NEW_FOLDER ./cmc-vm phone plug                        # prints a socket
    android-auto/stand_in_app.py SOCKET --video FILE.h264 --sound FILE.raw

The video is a raw H.264 stream with access unit delimiters, the sound 48 kHz stereo with 16 bits. OVERLAY and the new image
contain the maker's files and your key: do not pass them on. The receiver writes to `/tmp/aa.log` in the radio.
`tests/test_android_auto.py` tests the protocol on a PC, `tests/test_flash.py` the changes to the interface; neither needs a file of
the radio.

## In the radio's interface

Seen in the emulator with the stand-in, from a cold start.

| | |
|---|---|
| The way in | "Android Auto" on the page of the apps, with a neutral sign of our own (a telephone with a steering wheel). It can be dragged into the bar below like the others, and is there again after a restart (its name is cut to "Android..."). Take it out of the bar before going back to the original firmware: there its place says "Loading..." and does nothing, the rest works. Without a phone it is grey, and pressing it opens the page, which says what to do. When a phone comes, the page opens by itself, once: after the camera or a popup, if there is one; not while the user has the screen off. It opens for every phone that knows the accessory mode, also one without Android Auto. Opened by hand the picture is there after 0.3 s; about 100 s after a start it took 1.6 s and twice more than 3 s, probably because the radio still starts services then |
| The way back | the picture ends above the radio's bar with Radio, Media, Settings, Apps, Climate, Off and Phone, so each is one touch away. The back button beside the screen, the phone's own "exit" and the wheel's phone button held long go to the screen from which the page was opened |
| Buttons beside the screen | back, screen off and on, mute: as on the radio's other pages. This firmware also knows names for hard keys like RADIO or PHONE, but only its other main menu, which this radio does not show, does something with them |
| Texts | no phone, phone found, connecting, connected (until the first picture), connection refused, ended, unplugged. After 15 s without an answer: look at the phone's screen. The radio goes back to the screen from before after 30 s if a phone was found and never came back in the accessory mode, and five seconds after it was unplugged. In English only |
| Popups, volume | a popup of the radio is seen instead of the picture, as long as it is open. While the volume is turned, the picture makes room for the radio's bar at the top, for 2.5 s |
| Reversing camera | goes before everything |
| Source | on the media page Android Auto is the first source, with its sign, the name and the buttons for play, next and previous, which go to the phone. The bar at the top names it like other sources. Pressed there, both lead to the picture. Title, artist and album are shown, also when they change, if somebody tells them (`song`, below): tried with made-up songs, the receiver does not do it yet. The radio's own apps with sound use the same source ("audioApp1"), but with a name of an app; they were not tried beside it |
| When the car drives | nothing changes here: the phone is told and limits itself. Our page has no lists and no keyboard |

### How the films are changed

`overlay.sh` runs `android-auto/flash/build.py`. It knows one version of each file by its SHA-256 and stops with a message at another.

| File | |
|---|---|
| `swf.py` | reads and writes Flash files and the code in them. All 610 films of this firmware come out as they went in, byte for byte before packing |
| `compiler.py` | a small compiler from a language that looks like Python to the code of the Flash player. It can replace a method of a class of the radio and call the old one from the new |
| `android_auto.py` | the middle of it: decides what is seen. The entry among the apps |
| `page.py` | the page with the texts, a film of its own |
| `changes.py` | what is changed in the radio's classes, in `MainSupplement.swf` (apps, sources, which page belongs to a source), `MediaHomeScreen.swf` and `StatusBar.swf` |

The interface and `radio.lua` talk over the D-Bus service of the interface. It passes a call that it does not know on to the films, but
never answers it. So the calls are asynchronous:

    to the films, the call "androidAuto"        {state = "running"}  {song = {title, artist, album}}  {leave = true}  {turn = true}  {ask = true}
    from the films, the signal "androidAuto"    {page, free, bar}  {key = N}  {hello = true}

`page`: Android Auto's page is open; `free`: and no popup is above it. The receiver shows its window only when the page is open, `free`
is true and no camera is on, and tells the phone whether it is seen (video focus). `show.c` has the list of the states.

The interface writes its errors to `/fs/etfs/hmierror.txt`. An error in a page makes it go back to the page before.

## What the radio has

**No Android Auto of its own**: no trace of Android Auto, CarPlay, a phone's accessory mode or an H.264 decoder in its programs,
and nothing uses the signal processor (DSP) inside the OMAP. So the receiver has to be brought along.

| Part | Finding |
|---|---|
| System | QNX 6.5.0, one Cortex-A8. The firmware reports 1000 MHz |
| Memory | 512 MB. The emulator leaves about 316 MB free after the start, and the receiver with a session uses about 8 MB. See HARDWARE.md for the evidence that a real board has 512 MB |
| Room for files | 234 MB free in the emulator's image of the program partition |
| USB | the stock host stack with its client library `libusbdi`. A phone in MTP mode is taken by the media player's file system driver |
| TLS | OpenSSL 1.0.1l, with TLS 1.2 |
| Screen | 640x480, a compositor (`screen`) that puts windows of several programs together |
| Sound | `io-audio` with the usual QNX interface. The source is chosen over D-Bus; the source "audioApp" is the media player's input of the mixer |
| Keys | the steering wheel service sends D-Bus signals with names |
| Start of own programs | the program partition has Lua scripts in plain text that the start script runs, one of them just before the USB detection |
| Signatures | update packages are signed. No check of the files on a running radio was found, and an image with added files starts |

## What was tried in the radio

**The car's data.** The radio's own service `vehicleStatus` publishes over D-Bus whether the car is in park (`vehicleInPark`),
whether it moves (`vehicleInMotion`) and whether the headlights are on (`headlightsOn`); `radio.lua` subscribes to these and tells
the receiver. The service reads them from the CAN bus on the V850's channel 6 (`bin/canservice` decodes the messages). The emulated
V850 now carries four of those messages, from a made-up car that stands in P by day, and `cmc-vm car` changes them. Android Auto wants
two sensors: a driving status (a set of bits for what to forbid) and a night-mode flag. The receiver sends the driving bits when the
car is not plainly parked and at rest, so an unknown state counts as driving, which is the safe side.

**The microphone.** The DSP's program copies two of its serial inputs to the slots of serial output 1, which is McBSP2's receiver;
`natp.cfg` names those slots MIC1 and MIC2. The emulator feeds serial input 0 of the DSP from a new device (`hw/cmc_mic.c`): a WAV
file said once (`cmc-vm mic`) or the PC's own microphone (`CMC_MIC=live`). The level between the plugs and the DSP is not known, so
full scale in equals full scale out. The receiver opens `pcmPreferredc` at 16 kHz as the speech software does, and the samples reach
the phone unchanged.

**Video.** ffmpeg's H.264 decoder (version 4.4.6, only this decoder, with its NEON code) runs in the radio. 299 pictures
of 800x480 come out **bit for bit** as on a PC. The window with the video lies above the interface, scaled to the screen.

- Processor time: about 5.3 million instructions a picture for decoding and 0.5 million for the colour format,
  counted over a synthetic stream of 2.4 Mbit/s. That is 175 million a second at 30 pictures. With 1.5 to 2.5 cycles each (guess) a
  real 1 GHz processor would be 25 to 45 % busy. The emulator does not model time, so only a real radio can confirm it.
- QNX 6.5 keeps the processor's alignment check on, and handles each odd access in the kernel: about 3 us in the emulator,
  and wrongly for NEON. Some of ffmpeg's NEON code relies on such accesses and had to be changed.
- The compiler must make ARM code. With Thumb code the first NEON instruction stopped the program.

**Window.** Format UYVY, no fixed pipeline, no overlay flag: then the compositor draws it with the GPU above the interface.
As an overlay it goes to a video layer of the display chip, which this radio's setup puts *below* the interface.

**Touch.** The window gets the touches, in the coordinates of its own picture.

**A gap in the emulator was found and closed**: the display chip's interrupt for a chosen line was missing. The
radio's display driver waits for it, and ran into a time-out with every picture.

**A crash of the emulator** when the radio asked the virtual phone in accessory mode for a Microsoft descriptor was removed.

**USB.** `usbd_io` of this radio waits for the end of a transfer only on the control pipe. On other pipes it returns at once,
also without a callback, while the buffer is still in use.

**Sound.** After its start the radio is silent until a source is active. If the last one was a Bluetooth phone that is not there,
it stays silent for good; Android Auto as a source of its own ends that. Setting the input of the mixer directly while the radio
changes its source leaves it stuck: even the FM button does nothing then.

## Design

One program of our own, `aa-receiver`, and a small Lua script between it and the radio's services.

    phone --USB--> libusbdi --> frames --> TLS --> channels --+-- video --> H.264 decoder --> window
                                                              +-- sound --> io-audio
                                                              +-- touch, keys, microphone --> phone

1. It asks each new USB device whether it knows the accessory mode, and switches it over. This happens beside the media
   player's file system driver, which then loses the phone, as it would if the cable was pulled.
2. TLS with the radio's OpenSSL. **Certificate and key are two files that are named at the start.** They are not in this
   repository, and the program has none built in.
3. Video: 800x480 at 30 pictures a second, the smallest that Android Auto offers. The window is 640x396.
   The receiver tells the phone about a margin of 160 columns and 84 rows, so that the middle fits the window 1:1. If an app
   version ignores the margin, 80 columns are missing on each side and 42 rows at the top and bottom; the window could then show the whole picture, scaled.
4. Sound: Android Auto also sends plain PCM, so no decoder is needed.
5. The radio's interface decides who is seen: see above.
6. The radio shows the reversing camera *below* its interface, which becomes transparent there. So the window of Android Auto would
   cover it, and has to go away. The Lua script listens for this. The window is only shown while the script runs and has said
   that the screen is free: if it dies, there is no picture. A script that hangs without dying is not noticed.

### Which code

| | For | Against |
|---|---|---|
| **A. Own receiver in C, with ffmpeg's decoder** (chosen) | small, fits the radio's old compiler and libraries, licence as this repository (GPL-2.0-or-later); ffmpeg's decoder is LGPL-2.1-or-later | the protocol part is written anew |
| B. aasdk and openauto | known to work with phones | GPL version 3; needs Boost, Protocol Buffers and Qt and a newer C++ than the radio's compiler (gcc 4.7) has |
| C. The Android Auto programs of a newer radio | complete | they belong to the maker and may not be passed on. Excluded |

A is what was built. OpenH264 (BSD licence) could replace ffmpeg's decoder; it was not tried.

### For a release

- a genuine certificate and key, from the owner of this project, read by `overlay.sh` as a file. The phone's app refuses a
  self-signed one; we do not go around its check. For a test the certificate is kept outside the repository and the image's sources;
- **H.264 patent licence.** For the tests here the patent licence does not matter. For a release it does: H.264 is covered by patents
  in some countries, and whether shipping a decoder (ffmpeg's, built by `build.sh`) needs a licence has to be cleared. OpenH264 under a
  BSD licence, whose patent fees Cisco pays, is an alternative that was not built;
- a test on a real radio: memory (512 MiB is expected, see HARDWARE.md), processor time, USB current for charging.
