# Android Auto on the Uconnect VP4

An Android Auto receiver for this radio, by cable: its state, how to build it, and the study behind it. Seen with firmware
18.45.01 NA in the emulator, not on a real radio. "Guess" marks what was not measured.

The stock firmware image stays as it is. Android Auto goes on a copy, as added files.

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
| Video | 800x480 H.264, the middle 640x480 fill the screen. In the emulator the picture skips when the PC is busy: a picture takes 18 to 80 ms there |
| Touch | works, one finger |
| Sound | works: a tone comes out whole and even. It is a source of the radio like any other ("audioApp1"): choosing FM takes the sound from the phone, and tells it; choosing it again gives it back. Announcements over the radio's own source, short sounds instead of it, music and an announcement at once: see below |
| Microphone | works: the phone opens it, and what is said into the car's microphone (`cmc-vm mic FILE.wav`, or `CMC_MIC=live`) arrives at the phone. A 5 s voice-like test came back with a correlation of 0.99 and the right level |
| Driving state | the radio tells the phone that the car drives, from the car's own gear and speed over CAN (`cmc-vm car gear`, `speed`). When it drives, the phone forbids video, the keyboard, settings and long messages; in P at rest it allows them. Without the listener it counts as driving. After a cold start the radio knows about 11 s later than Android Auto that the car stands; until then it counts as driving |
| Day and night | from the car's light switch (`cmc-vm car light night`), over the same path. The phone's own pages look the same either way |
| Steering wheel | next and previous go to the phone while it plays; voice held long calls its assistant; phone takes and ends a call; held long it refuses a call, or changes between Android Auto and the radio's own screen |
| Reversing camera | goes before Android Auto. The window was gone 0.12 to 0.35 s after the radio was asked for the camera (5 times). Asked over D-Bus: the emulator has no camera, and `cmc-vm car gear R` alone does not make the radio ask for one |
| Now playing | title, artist, album, app, state and time go to the radio's interface, which must know what to do with them (a changed one), and title, artist and album to the instrument cluster's text display. Seen in the emulated V850's log; what a car shows is a guess |
| Navigation | the phone's next turn, road, distance, remaining way and time leave the radio as CAN fields, the ones that the radio's own navigation uses. Seen in the emulated V850's log. Which cars show them is a guess |
| Phone calls | **shown, not heard**: the radio knows of a call and who calls, keeps quiet, and takes or ends it with the phone button. The voices do not come over the cable, see below |
| The end | by the user (`androidAuto {stop = true}` from the interface), by the phone, by the radio's power, by a phone that says nothing for 15 s. Each side says goodbye if it can; see below |
| Wireless | missing |

## Build and run

    android-auto/build.sh BUILD                                  # needs QNX_SDK; downloads ffmpeg
    android-auto/make-test-cert.sh CERT                          # or your own certificate and key
    android-auto/overlay.sh UPDATE BUILD/aa-receiver CERT/radio.pem CERT/radio.key --insecure OVERLAY   # for tests; else a PEM file with whom to trust
    CMC_VM=NEW_FOLDER ./cmc-vm create UPDATE --overlay OVERLAY   # a second radio beside the stock one
    CMC_VM=NEW_FOLDER ./cmc-vm run
    CMC_VM=NEW_FOLDER ./cmc-vm phone plug                        # prints a socket
    android-auto/stand_in_app.py SOCKET                          # a stand-in phone to use: android-auto/STAND-IN-PHONE.md

It can also play files: `--video FILE.h264 --sound FILE.raw`, a raw H.264 stream with access unit delimiters and 48 kHz stereo with
16 bits. OVERLAY and the new image
contain the maker's files and your key: do not pass them on. The receiver writes to `/tmp/aa.log` in the radio.
`tests/test_android_auto.py` tests the protocol on a PC, `tests/test_stand_in_app.py` the stand-in phone.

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

**Who is heard.** The phone asks for the sound for long (music), for a short while (its assistant) or for an announcement beside other
sound. The radio's mixer has a stack for sounds that go before the source (D-Bus, `requestInformationSource`). Measured at the
speakers, with a 700 Hz tone on FM and the phone's tones at 1000 Hz and 440 Hz:

| The phone wants | The radio is asked for | Left, right |
|---|---|---|
| nothing | | FM 505, 505 |
| an announcement | `nav`, as for its own navigation | the phone 315 on the left only; FM goes on **as loud as before** at the right, 505, and stops at the left |
| a short sound | `app_high_tts` | the phone 112, 112 at the volume of the radio's own voice; FM silent |
| music, and an announcement with it | the source `audioApp1` | both of the phone's tones on both sides, 450 and 397 |

- So FM does **not** get quieter during an announcement: this radio splits the sides. Two inputs of the stack do lower FM by 16 dB
  (`signal`, `traffic`), but there our sound is not heard.
- FM was back 0.5 to 1 s after the phone gave the sound back, with all of the announcement said before.
- The phone gets its answer when the radio has changed over: after about 0.3 s for the short ones, 1 s for the source.
- Choosing FM tells the phone "lost", choosing `audioApp1` again "yours again", both unasked, and the music goes on.
- `audioApp1` is the media player's input of the mixer. The media player mutes it when USB is chosen and has nothing to play, and does not
  open it for others: after USB as the source Android Auto was silent, also with FM in between, until the radio's next start. So `radio.lua` opens it, with
  the media player's number among those who may mute (`getDebugInfo`, `setEntertainmentSrcMute`). Not seen: a stick that plays.
- If the source from before is gone at the end (tried with a Bluetooth phone that is not there), the radio gets FM. It stayed with ours, silent.
- A call or the speech of the radio's own (`interruptSrc` of the mixer) tells the phone to pause its music, and to go on after it; seen in
  the radio, with the call to the mixer made by hand. A short sound or an announcement is "lost" then, not to be said later.

**Calls.** Android Auto tells the car about calls, but carries the voices over Bluetooth hands-free, also with the phone on the cable.
What there is of that here:

| Part | State |
|---|---|
| Bluetooth of the radio | the chip (Marvell 88W8688, with Wi-Fi) has no model in the emulator. The radio's Bluetooth service only starts with it, so there is no hands-free: at a press of the phone button the radio only says that it is still loading |
| The voices of a call | **not possible here, and not faked.** Without hands-free they stay at the phone. On a real radio with a paired phone they should come by the radio's own hands-free as without Android Auto (guess) |
| State of the call, name, number, time | from the phone over the cable; to the interface (`androidAuto`, `call`), and to lines 5 to 8 of the cluster's text display if the car's configuration has `phoneInfoInClusterPresent`. The emulated car has not; with that check taken out the lines were seen in the log |
| The other sound | the radio is asked for its mixer input `phone`, which silences its source. The phone hears "pause" and after the call "yours again". Seen at the speakers: the phone's music stops when the call comes in and is back when it is over |
| Microphone | closed during a call: Android Auto's is for the assistant |
| Phone button at the wheel | short: takes the call, or ends it (keys 5 and 6 to the phone). Held: refuses it. Cars with two buttons have signals of their own for them. Whether a genuine phone obeys the keys is not known |
| Pairing | the receiver announces the radio's Bluetooth address (`--bluetooth`) only while the radio's Bluetooth runs, and answers a phone that wants to pair: yes if its hands-free is linked, else "not now". It shows no number to compare; pair in the radio's own menu |

If the radio's hands-free is linked, it has the call itself, and all of this but the news for the interface is left to it. That part is written from
reading (`serviceConnected` for `HFPGW`) and was only tested on a PC. It does not look whether the linked phone is the one on the cable.

**What plays.** The radio has a D-Bus service for the text display of the instrument cluster (`ClusterRepetition`): four lines for
sound, four for the telephone, up to 48 characters each. It hands them to the V850 on channel 18 and waits for its answer; without one it sends
nothing at all, so the emulated V850 now has that channel (`hw/cmc_ioc.c`). `car.lua` writes "Android Auto" and then album, title and artist,
or artist, title and album from model year 2016 on, the order in which the radio's own program would do it. To see them:

    ./cluster.py vm/ioc.log
    text sound 1: "Android Auto"
    text sound 3: "Song A"

- That program of the radio (`canreporter`) only writes for a product called "VP3" or "VP4". Here the product is "334", from the
  made-up product id of `mkfram.py`, and it stays silent: a change from AM to FM sends nothing. So whether a real VP4 fills these
  lines for its own sources is open, and which cars have such a display too.
- If it does write, then at each change of the source and after a mute. Our lines are therefore told again a second later.
- Texts that follow each other within some 30 ms got lost in the service now and then, in the emulator. `car.lua` leaves 60 ms between.
- The interface gets the same as a D-Bus call `androidAuto` with `song` and `play`. The stock interface ignores it. Its own call for apps
  (`setAppStatusBarDisplay`) was tried with our source active: no answer, and nothing on the screen; the reason was not found.

**The phone's navigation in the instrument cluster.** The radio's own navigation writes named fields to `/pps/can/send`; `canservice` packs
them into messages for the V850 on channel 6. `car.lua` writes the same fields in the same order:

| Fields | Content |
|---|---|
| `NAV_GUIDANCE_MD` | 1 while a route is active |
| `NAV_ARROW`, `T_BY_T_ON`, `TURN_COMP` | the number of the turn's picture; a turn is shown; it is done |
| `DIST_TO_TURN`, `UNITS` | the distance as the phone shows it, times 10; 1 mi, 2 ft, 3 km, 4 m, 5 yd |
| `NAV_GrpNum`, `NAV_GrpTyp`, `NAV_HiGrpMark`, `NAV_TEXT` | the road: at most 27 characters, three at a time, 30 ms apart |
| `DIST_TO_DEST`, `DIST_UNITS`, `RemTmHours`, `RemTmMinutes` | the rest of the way and the time for it (only from phones that use the new form of the messages) |

For "turn right into Main St in 350 m", `cluster.py` reads from the log of the running radio:

    nav NAV_GUIDANCE_MD: on
    nav NAV_ARROW: 2
    nav T_BY_T_ON: on
    nav TURN_COMP: 0
    nav text 1: "Main St"
    nav DIST_TO_TURN: 3500
    nav UNITS: m

- Before model year 2015 there are fewer pictures (no slight turns, no circles driven clockwise). The emulated car is of 2013; the numbers
  for later years come from reading the radio's program and were not seen in use.
- Guesses: which cars have such a cluster; that an exit without an angle is drawn as "straight on"; that a circle is driven
  counterclockwise if the phone does not say.
- Lanes and the phone's pictures of turns are not used.

**Only one navigation speaks.** When the phone begins to guide, `car.lua` asks the interface to end the guidance of the radio's own navigation
(`stopGuidance`). When that one begins, the phone is told so (navigation focus 1), and our side writes no more to the cluster. The emulated radio
has no map data, so its own navigation never guides: `stopGuidance` was answered "invalid", and the other way round is tested only on a PC.

**The microphone.** The DSP's program copies two of its serial inputs to the slots of serial output 1, which is McBSP2's receiver;
`natp.cfg` names those slots MIC1 and MIC2. The emulator feeds serial input 0 of the DSP from a new device (`hw/cmc_mic.c`): a WAV
file said once (`cmc-vm mic`) or the PC's own microphone (`CMC_MIC=live`). The level between the plugs and the DSP is not known, so
full scale in equals full scale out. The receiver opens `pcmPreferredc` at 16 kHz as the speech software does, and the samples reach
the phone unchanged.

**The end of a session, and what goes wrong.** Seen in the running radio, all with the stand-in, unless it says otherwise:

| What | What happens |
|---|---|
| The user ends it | goodbye (reason 1) to the phone; it answers, the radio has its own source back. No new session until the phone is plugged in again, or the interface sends `androidAuto {start = true}`: then the phone's USB is reset, it comes as a telephone and is asked for accessory mode anew. The two words were given to the receiver by hand, as no interface sends them yet. How a genuine phone takes the reset is not known |
| The phone ends it | its goodbye is answered, picture and sound stop, the reason is in the log (only tested on a PC) |
| Ignition off (`cmc-vm key-off`) | the session goes by the radio's own state `powerModeState`: `standby` ends it with a goodbye. Back at `full_operation` it begins anew: the picture was back after 9 s, the sound after about 14 s. The words `idle` and `partial_mode` are taken for off too: read, not seen |
| Phone says nothing | the radio asks every 5 s. After 15 s without any message the session is over, and is tried again by a USB reset, three times at most |
| Phone does not answer the goodbye | it is over after a second (only tested on a PC) |
| Phone stays plugged in, but takes nothing | a message to it waits up to 10 s, and then the session is over. The camera does not wait for that: with 4000 presses of a button before it (made by hand, as the word for the camera), the picture was gone about half a second after the listener's "screen taken", 5 s before the time-out. A thread of its own does what the listener says about the screen |
| Off and on again within 2 s, or end and start at once | the next session begins when the last one has ended |
| Listener hangs (stopped with SIGSTOP) | noticed after 6 s, the next one said "screen free" 2.3 s later. Until then the picture would cover the camera: that is the gap that is left |
| `hook.sh sound` hangs or fails | ended after 20 s (not tested). If it could not give the radio its own sound back, it is started again, three times in all (only tested on a PC); a line for `hook.sh car` has 8 s |
| Broken and hostile messages | `tests/fuzz_android_auto.c` makes frames and messages that are nearly right and gives them to the code behind TLS, with gcc's address and undefined-behaviour sanitizers. The first run found a `memcpy` of nothing to a null pointer, which does no harm in practice; it is gone. After that 28 million frames in two runs, no finding. `FUZZ_SECONDS` and `FUZZ_SEED` for the test make it longer, or do it again. ffmpeg's decoder and OpenSSL are not part of this |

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
3. Video: 800x480 at 30 pictures a second, the smallest that Android Auto offers. The radio's screen is narrower, 4:3.
   The receiver tells the phone about a margin of 160 columns, so that the middle 640x480 fit the screen 1:1. If an app
   version ignores the margin, 80 columns are missing on each side; the window could then show the whole picture, scaled.
4. Sound: Android Auto also sends plain PCM, so no decoder is needed.
5. The radio shows the reversing camera *below* its interface, which becomes transparent there. So the window of Android Auto would
   cover it, and has to go away. The Lua script listens for this. The window is only shown while the script runs and has said
   that the screen is free: if it dies, there is no picture. It also has to say each second that it is alive. After 6 s
   without a word it counts as hanging: the picture goes, the car counts as driving, and a new one is started.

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
