# Android Auto on the Uconnect VP4

An Android Auto receiver for this radio, by cable: its state, how to build it, and the study behind it. Seen with firmware
18.45.01 NA in the emulator, not on a real radio. "Guess" marks what was not measured.

The stock firmware image stays as it is. Android Auto goes on a copy, as added files and changes to three films (Flash files) of the
radio's interface, which are made on the user's own copy. The same image can have [CarPlay](CARPLAY.md) too; the window, sound, buttons,
camera, log and the interface's part are the same for both, in `platform/`, so what stands here about them holds there.

## State

**The genuine app refuses a self-signed certificate.** Android Auto 18.1 on the virtual telephone of `emu/vp4r/docs/android-phone.md`
was tried once (2026-12-25), joined with `emu/vp4r/guest/aa_relay.py`. Accessory mode and the version (1.7) were agreed, then the app
ended the TLS handshake: "Trust anchor for certification path not found". So it checks the radio's certificate against roots of its
own, and `--insecure` on our side cannot change that. No picture came; everything after the handshake is untested with that app.

Tested against a **stand-in** for the phone's app (`android-auto/stand_in_app.py`, a telephone that one can use, see
[STAND-IN-PHONE.md](android-auto/STAND-IN-PHONE.md)). The certificate is a file the build reads
(`overlay.sh`); the tests use a self-signed one.

| Part | State |
|---|---|
| Start | by itself with the radio. With the phone plugged in from the beginning the picture came 45 to 55 s after the start |
| Cable | the phone is switched to accessory mode; pulled out and plugged in again: works, the picture is back after 5 to 7 s |
| Security | TLS 1.2. The receiver checks the phone's certificate against `--phone-ca`, and does not start without it. `--insecure` (`SSL_VERIFY_NONE`) turns that check off, only for tests; the log says so. The phone's own check of the radio is another matter: nothing here changes it |
| In the radio's interface | an entry among the apps, a page of its own, a source of the media page with what plays. See below |
| Video | 800x480 H.264, all of it shown at 80 % above the radio's bar with the apps; or its middle dot by dot (`overlay.sh --cropped`). See "The picture". In the emulator the picture skips when the PC is busy: a picture takes 18 to 80 ms there |
| Touch | works, one finger. In the corners and the middle at most 2 dots of the picture off, also while the radio shows its volume at the top |
| Sound | works: a tone comes out whole and even. It is a source of the radio like any other ("audioApp1"): choosing FM takes the sound from the phone, and tells it; choosing it again gives it back. Announcements over the radio's own source, short sounds instead of it, music and an announcement at once: see below |
| Microphone | works: the phone opens it, and what is said into the car's microphone (`cmc-vm mic FILE.wav`, or `CMC_MIC=live`) arrives at the phone. A 5 s voice-like test came back with a correlation of 0.99 and the right level |
| Driving state | the radio tells the phone that the car drives, from the car's own gear and speed over CAN (`cmc-vm car gear`, `speed`). When it drives, the phone forbids video, the keyboard, settings and long messages; in P at rest it allows them. Without the listener it counts as driving. After a cold start the radio knows about 11 s later than Android Auto that the car stands; until then it counts as driving. With the phone plugged in from the start, it had been told "parked" when its picture was looked at first, 45 s after the start |
| Day and night | from the car's light switch (`cmc-vm car light night`), over the same path. The stand-in changes its colours |
| Steering wheel | next and previous go to the phone while it plays; voice held long calls its assistant; phone takes and ends a call; held long it refuses a call, or opens Android Auto's page, or leaves it |
| Reversing camera | goes before Android Auto: the radio puts its picture above ours by itself, so nothing of ours can cover it, see "The camera". Asked over D-Bus: the emulator has no camera (its picture is black), and `cmc-vm car gear R` alone does not make the radio ask for one. The front camera, another page of the radio, was not tried |
| Now playing | title, artist, album, how far the song is and whether it plays are on the radio's media page, the title in the bar at the top. Title, artist and album also go to the instrument cluster's text display: seen in the emulated V850's log; what a car shows is a guess |
| Navigation | the phone's next turn, road, distance, remaining way and time leave the radio as CAN fields, the ones that the radio's own navigation uses. Seen in the emulated V850's log. Which cars show them is a guess |
| Phone calls | **shown, not heard**: the radio knows of a call and who calls, keeps quiet, and takes or ends it with the phone button. The voices do not come over the cable, see below |
| The end | by the phone, by the radio's power, by a phone that says nothing for 15 s; then our page has a button to start again. Also by the user, if the interface sends `smartphone {stop = true}`: no button does so yet. Each side says goodbye if it can; see below |
| Wireless | missing |

## Build and run

    android-auto/build.sh BUILD                                  # needs QNX_SDK; downloads ffmpeg
    android-auto/make-test-cert.sh CERT                          # or your own certificate and key
    android-auto/overlay.sh UPDATE BUILD/aa-receiver CERT/radio.pem CERT/radio.key --insecure OVERLAY   # for tests; else a PEM file with whom to trust
    CMC_VM=NEW_FOLDER ./cmc-vm create UPDATE --overlay OVERLAY   # a second radio beside the stock one
    CMC_VM=NEW_FOLDER ./cmc-vm run
    CMC_VM=NEW_FOLDER ./cmc-vm phone plug                        # prints a socket
    android-auto/stand_in_app.py SOCKET                          # a stand-in phone to use: android-auto/STAND-IN-PHONE.md

`overlay.sh ... --insecure --carplay CP_RECEIVER OVERLAY` adds CarPlay, see CARPLAY.md; without it nothing of it is in the image.
`overlay.sh ... --insecure --cropped OVERLAY` makes the radio show the middle of the picture instead of all of it, see "The picture".

It can also play files: `--video FILE.h264 --sound FILE.raw`, a raw H.264 stream with access unit delimiters and 48 kHz stereo with
16 bits. OVERLAY and the new image contain the maker's files and your key: do not pass them on. The receiver writes to
`/tmp/aa.log` in the radio.

| Test | |
|---|---|
| `tests/test_android_auto.py` | the protocol, on a PC |
| `tests/test_radio.py` | `platform/radio.lua` against a pretend radio; needs Lua 5.1, `CMC_LUA` names it |
| `tests/test_flash.py` | the changes to the interface; it needs no file of the radio |
| `tests/test_stand_in_app.py` | the stand-in phone |
| `tests/which_phone.py FOLDER --parts chip,none,hub,hostile,swaps,drive,killed,camera` | an Android telephone and an iPhone at one radio, see CARPLAY.md, "Which phone". `--help` says what each part is |
| `tests/journey.py FOLDER` | a drive of about 6 minutes in the emulated radio, from a cold start on: plug in, music, FM, volume, a route, calls, the assistant, night and driving, the camera, unplug, goodbye, ignition. It checks each step and leaves pictures to look at. `--early`: the phone is there from the start on. `--cropped`, `--camera`: for images made so, `--help` says how |
| `tests/other_pages.py FOLDER` | does the music go on at the radio's other pages, and come back after FM, mute, ignition and a call? By the recorded sound, about 10 minutes. `--carplay`: with the stand-in iPhone |
| `tests/bench_android_auto.py FOLDER --parts camera,refused,...` | the long and hard ones: `freeze`, `camera`, `refused`, `odd`, `hostile`, `replug`, `long`; each from a cold start. `--minutes` and `--plugs` say how long. The image needs `--overlay` and `--watch`, `--help` says how |

## In the radio's interface

Seen in the emulator with the stand-in, from a cold start.

| | |
|---|---|
| The way in | "Android Auto" on the page of the apps, with a neutral sign of our own (a telephone with a steering wheel). It can be dragged into the bar below like the others, and is there again after a restart (there its name may be cut). Take it out of the bar before going back to the original firmware: there its place waits for ever and does nothing, the rest works. Without a phone it is grey, and pressing it opens the page, which says what to do. When a phone comes, the page opens by itself, once: after the camera or a popup, if there is one; not while the user has the screen off. It opens for every phone that knows the accessory mode, also one without Android Auto. Opened by hand the picture is there after 0.3 s |
| The way back | the picture ends above the radio's bar with Radio, Media, Settings, Apps, Climate, Off and Phone, so each is one touch away. The back button beside the screen, the phone's own "exit" and the wheel's phone button held long go to the screen from which the page was opened |
| A call, the assistant | the phone shows them itself. If another page is seen, ours opens for a call that comes in and when the assistant listens, and goes back when they are over. Not over the camera, an emergency call or a dark screen, and not if the radio's hands-free has the call. If the user opens our page himself meanwhile, it stays |
| Buttons beside the screen | back, screen off and on, mute: as on the radio's other pages. This firmware also knows names for hard keys like RADIO or PHONE, but only its other main menu, which this radio does not show, does something with them |
| Texts | no phone, phone found, connecting, connected (until the first picture), connection refused, ended, unplugged. After 15 s without an answer: look at the phone's screen. The radio goes back to the screen from before after 30 s if a phone was found and never came back in the accessory mode, and five seconds after it was unplugged. In English only |
| Start again | a button on the page after "refused" and "ended", while the phone is still plugged in. The picture was back 3 to 5 s later. A new session shows nothing of the one before it |
| Popups, volume | a popup of the radio is seen instead of the picture, as long as it is open. While the volume is turned, the picture makes room for the radio's bar at the top, for 2.5 s; what is left of it does not move. The radio itself shows the volume only after five steps of the knob or more (`cmc-vm volume 5`), also on its own pages. At mute the radio's own window with the sign for it is seen for a moment, then the picture again. A line of text that the radio shows right above its bar with the apps, like the one that hands-free is still loading, is covered but for its lowest dots |
| Source | on the media page "Android Auto" ("CarPlay" with an iPhone) is the first source, with its sign, the name, what plays and how far it is, and the buttons for play, next and previous, which go to the phone. The bar at the top names it like other sources. Pressed there, both lead to the picture. The radio's own apps with sound use the same source ("audioApp1"), but with a name of an app. Tried with a pretended one: it plays on without a phone, and beside the phone's music that goes on. How such an app itself behaves then is not known |
| Other pages | the music goes on. Radio opens the radio's page and the phone plays on; Radio once more, a preset, a search, the browse and tune buttons, AM, FM or SXM there take the sound. See "The phone and the radio's other sources" |
| When the car drives | nothing changes here: the phone is told and limits itself. Our page has no lists and no keyboard |

### The phone and the radio's other sources

The radio's own treatment of music from a USB stick was the measure. Heard in the recorded sound of the emulated radio, before and after:

| The user | before | now |
|---|---|---|
| opens Media, Settings, Climate, Apps, Travel Link, the camera, turns the screen off | the phone goes on | the same |
| touches Radio | FM at once, as over a USB stick | the phone goes on and the page of FM is seen; a second touch, or using a station there, is for FM. If the phone is paused: FM at once |
| goes back to Media after FM | silence, until play is pressed on the phone's page | the phone, after 0.8 s |
| uses the radio's page while the phone plays | no frequency, the tuner moved unheard | the frequency is there, and using it takes the sound |
| turns the knob for stations (`cmc-vm tune`) at the media or the radio's page | nothing; at the radio's page the tuner (read in the film) | the phone's next or previous song. In Settings the knob moves the list, as before |
| presses the wheel's button for the source | never comes to the phone | the phone is in the round |
| mutes, and back | the phone | the same; `radio.lua` has to open the input again |
| turns the ignition off and on | silent until play is pressed; FM played with the ignition off in 2 of 20 tries | the phone plays after 6 to 7 s; off is silent. If the user had paused it, it stays silent |
| the same during a call of the phone | silent | the phone, when the call is over |
| the same, and pulls the phone meanwhile | silent | what the radio played before, or its last station |
| pulls the cable | what the radio played before; silent if that is gone, as Aux without a cable | the same, but the last station if that is gone. A radio that is mute stays so, and is at its last station then. The phone's page closes and shows the page of what plays |
| starts the car after a complete stop of the radio | FM | the phone, 32 and 58 s after the start (a stick in the stock radio: 34 and 38 s); the station if the phone was paused |
| touches Phone, without a telephone at the radio's Bluetooth | the radio's page for pairing | the phone's page. Pairing is in the settings |

- `radio.lua` reports the phone to the radio as an app with sound that runs (signal `operStatus`, as the radio's own apps do). That puts it in the
  list of sources. About 5 s after the phone is gone it leaves the list. The radio's own apps with sound have the same source `audioApp1`; the
  name of the app in the radio's news says whose it is, and `radio.lua` leaves them alone.
- `radio.lua` keeps in `/fs/etfs/usr/var/phone-source` that the phone's music was on when the radio went off. A phone that comes within some 90 s
  after a complete start is chosen again, unless the user has chosen something else before, on the screen or with the wheel's button. The
  file also names the last station: a radio that plays another source when `radio.lua` begins to listen, some 30 s after the start, was told so.
- A pause is the user's if the phone has the radio's sound then, and no call, assistant or urgent sound of the radio is the reason
  (`Smartphone.rest()`). Only such a pause lasts over the ignition.
- A radio's page draws itself by the source it is for. While it does so, `AudioManager` tells it the radio's, not the phone's.
- Only seen for the pages of this radio (North America, 640x480); in other markets Radio is as it was.
- Not changed: repeat and shuffle stay grey, as the phone does not say how they stand. With the setting for automatic playing on, a stick that comes takes
  the sound, as in the stock radio.
  How a genuine phone takes the key "play" after the ignition is not known.

### How the films are changed

`overlay.sh` runs `platform/flash/build.py`. It knows one version of each file by its SHA-256 and stops with a message at another.

| File | |
|---|---|
| `swf.py` | reads and writes Flash files and the code in them. All 610 films of this firmware come out as they went in, byte for byte before packing |
| `compiler.py` | a small compiler from a language that looks like Python to the code of the Flash player. It can replace a method of a class of the radio and call the old one from the new |
| `smartphone.py` | the middle of it: decides what is seen. The entry among the apps |
| `page.py` | the page with the texts, a film of its own |
| `changes.py` | what is changed in the radio's classes, in `MainSupplement.swf` (apps, sources, which page belongs to a source, the tune knob), `MediaHomeScreen.swf`, `FMHomeScreen.swf`, `SatHomeScreen.swf` and `StatusBar.swf` |

The interface, `radio.lua` and `car.lua` talk over the D-Bus service of the interface. It passes a call that it does not know on to the
films, but never answers it. So the calls are asynchronous:

| To the films: the call `smartphone` | |
|---|---|
| `{state}` | how far the phone is, one of the words in `show.c` |
| `{song}`, `{play}`, `{call}`, `{voice}` | what plays, how far it is, a call, the assistant: used as above. An iPhone's call and assistant are the state "lent" of `{play}` |
| `{guide}`, `{step}`, `{distance}`, `{goal}`, `{battery}` | the way and the phone's battery: told, but the films do not show them |
| `{busy}` | something of the radio goes before all other sound |
| `{source}` | "ask the radio which source plays": its news was one of those that the interface leaves out |
| `{leave}`, `{turn}`, `{ask}` | the phone's "exit"; the wheel's button held long; "say again what is seen" |
| `{phone}` | in each call: "android" or "apple", whose receiver speaks. The films show the phone whose session is furthest; only what belongs to that one counts |

| From the films: the signal `smartphone` | |
|---|---|
| `{page, free, bar}` | our page is open; no popup is above it; the radio shows something in its bar at the top |
| `{wanted}` | false: the user has paused the phone's music |
| `{key}` | a key for the phone |
| `{hello}`, `{start}` | the interface has started; "start again" was pressed. `{stop}` would end the session: nothing sends it |
| `{phone}` | in each signal: for whose receiver it is |

The receiver shows its window only when the page is open, `free` is true and no camera is on, and tells the phone whether it is seen
(video focus).

The interface writes its errors to `/fs/etfs/hmierror.txt`. An error in a page makes it go back to the page before.

## The picture

Android Auto's smallest picture is 800x480, the radio's screen has 640x480, and the bar with the apps leaves 640x396 of it.

| | Default: all of it, scaled | `--cropped`: the middle, dot by dot |
|---|---|---|
| Seen | 800x480 as 640x384, and 12 black rows above | 640x396 of the 800x480 |
| The phone is told | margins 0 and 0, 175 dots an inch | margins 160 and 84, 140 dots an inch |
| If a phone ignores the margins | nothing is lost | 80 columns at each side, and 42 rows at the top and bottom, are missing |
| Sharpness | small text a little softer, all of it easy to read. The compositor smooths between dots (bilinear, by comparison with three ways to scale) | as the phone sends it |
| Pictures a second on a moving map (emulator, two runs each) | 19.2 and 18.2 | 19.0 and 18.5 |
| From a touch in the phone to its picture, half of them | 35 and 30 ms | 30 and 30 ms |

- Scaled is the default because **no phone has been seen yet**: whether the genuine app keeps to the margins is not known, and with a
  scaled picture it does not matter. With a phone that does, `--cropped` is sharper.
- 175 is 140 * 800 / 640: a phone that goes by it draws everything larger by what the scaling makes smaller.
- The compositor scales, on the GPU. In the emulator that costs nothing that could be measured, but the emulated GPU is our own replacement:
  how fast the real one is, is not known.
- The black rows belong to the window, 15 rows of its buffer. A touch that begins there does not go to the phone.
- An iPhone's picture is always scaled: `--cropped` lives on the margins, and how to tell an iPhone of such is not known. Tried without them: its buttons at
  the edges were out of sight.
- For the volume the window loses 44 rows at the top (42 if cropped). 44 are 55 whole rows of the buffer, so the rest is drawn as before.

## What the radio has

**No Android Auto of its own**: in its programs no trace of a phone's accessory mode or of an H.264 decoder was found, and nothing uses the
signal processor (DSP) inside the OMAP. So the receiver has to be brought along.

**The interface knows of it, though.** `MainSupplement.swf` has the user's side of a service for "phone projection", for Android Auto and
CarPlay: a list of phones, start, state, what plays, calls, error messages, sources of sound of its own. There are texts for it in
most languages, also for the instrument cluster. What it talks to is not in this firmware: no program that offers the service, and the film of its page
(`DeviceProjection.swf`) is missing. So nothing of it ever shows. Probably the code is shared with a later radio (guess). It was read, not
used: whether our receiver could stand in for that service was not tried.

| Part | Finding |
|---|---|
| System | QNX 6.5.0, one Cortex-A8. The firmware reports 1000 MHz |
| Memory | 512 MB. The emulator leaves about 316 MB free after the start, and the receiver with a session uses about 8 MB. See HARDWARE.md for the evidence that a real board has 512 MB |
| Room for files | 234 MB free in the emulator's image of the program partition |
| USB | the stock host stack with its client library `libusbdi`. For a phone in MTP mode it starts the media player's file system driver, see "Who gets the phone" |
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
- At the end the radio gets back the source from before, if its list says that it is there. Otherwise our app "stops" in the radio's list, and
  the radio goes to its last station by itself, as after a stick. That way it also stays mute if it was.
- A call or the speech of the radio's own (`interruptSrc` of the mixer) tells the phone to pause its music, and to go on after it; seen in
  the radio, with the call to the mixer made by hand. A short sound or an announcement is "lost" then, not to be said later.

**Calls.** Android Auto tells the car about calls, but carries the voices over Bluetooth hands-free, also with the phone on the cable.
What there is of that here:

| Part | State |
|---|---|
| Bluetooth of the radio | the chip (Marvell 88W8688, with Wi-Fi) has no model in the emulator. The radio's Bluetooth service only starts with it, so there is no hands-free: at a press of the phone button the radio only says that it is still loading |
| The voices of a call | **not possible here, and not faked.** Without hands-free they stay at the phone. On a real radio with a paired phone they should come by the radio's own hands-free as without Android Auto (guess) |
| State of the call, name, number, time | from the phone over the cable; to the interface (`smartphone`, `call`), and to lines 5 to 8 of the cluster's text display if the car's configuration has `phoneInfoInClusterPresent`. The emulated car has not; with that check taken out the lines were seen in the log |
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
- The interface gets the same as a D-Bus call `smartphone` with `song` and `play`. The stock interface ignores it. Its own call for apps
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
| The user ends it | goodbye (reason 1) to the phone; it answers, the radio has its own source back. The word was given to the receiver by hand, as no button of the interface sends it. No new session until the phone is plugged in again, or "Start again" is pressed: then the phone's USB is reset, it comes as a telephone and is asked for accessory mode anew. How a genuine phone takes the reset is not known |
| The phone ends it | its goodbye is answered, picture and sound stop, the reason is in the log, the page says so and has the button to start again |
| Ignition off (`cmc-vm key-off`) | the session goes by the radio's own state `powerModeState`: `standby` ends it with a goodbye. Back at `full_operation` it begins anew: the picture was back after 9 s; the music goes on by itself if it did before. The words `idle` and `partial_mode` are taken for off too: read, not seen |
| Phone says nothing | the radio asks every 5 s. After 15 s without any message the session is over, and is tried again by a USB reset, three times at most |
| Phone and radio do not agree on the version or the certificates | four tries, 25 to 30 s with the stand-in, then the page says "refused" and has the button for four more. The radio may have begun to read the phone's files by then: that driver is ended first. Also with a phone that goes from the cable each time and comes back as a telephone: it is then left alone, and the page does not open again by itself. Seen with the stand-in that refuses the radio, and with an image that trusts nobody's phone (`--phone-ca`, so that check works in the radio too). What a genuine phone does is not known |
| Phone does not answer the goodbye | it is over after a second (only tested on a PC) |
| Phone stays plugged in, but takes nothing | a message to it waits up to 10 s, and then the session is over. The camera does not wait for that: with 4000 presses of a button before it (made by hand, as the word for the camera), the picture was gone about half a second after the listener's "screen taken", 5 s before the time-out. A thread of its own does what the listener says about the screen |
| Off and on again within 2 s, or end and start at once | the next session begins when the last one has ended |
| Listener hangs (stopped with SIGSTOP) | noticed after 6 s, the next one said "screen free" 2.3 s later. Until then the picture stays over a page or popup that the radio opens; not over the camera |
| `hook.sh sound` hangs or fails | ended after 20 s (not tested). If it could not give the radio its own sound back, it is started again, three times in all (only tested on a PC); a line for `hook.sh car` has 8 s |
| `aa-receiver` is killed while the phone has the radio's sound | `start.sh` gives the radio its own source back, FM is heard after 3 s. Before, the radio stayed silent (`tests/which_phone.py --parts killed`) |
| Broken and hostile messages | `tests/fuzz_android_auto.c` makes frames and messages that are nearly right and gives them to the code behind TLS, with gcc's address and undefined-behaviour sanitizers. The first run found a `memcpy` of nothing to a null pointer, which does no harm in practice; it is gone. After that 28 million frames in two runs, no finding. `FUZZ_SECONDS` and `FUZZ_SEED` for the test make it longer, or do it again. ffmpeg's decoder and OpenSSL are not part of this |

**The camera.** In the radio's own order of windows the interface has 5, Android Auto 6, the reversing camera 7 and its lines 8. That
is what the interface's layer manager says, and what was seen: with our window put at 20 by hand it covers the camera, at 6 it does not.
An earlier text here said that the camera is below the interface; that is true for other video (order 3) only.
`tests/bench_android_auto.py --parts camera` asks for the camera in every state: page at rest and busy, a call, the assistant, the telephone
hanging, `radio.lua` stopped, `aa-receiver` stopped or killed, no telephone, session ended, a new one. In
four runs, one of them with `--cropped`, the screen was free of our picture 0.04 to 0.16 s after the radio was asked, also with the
listener or the receiver stopped; but once of 48 times in the first 170 s it took 1.41 s. Then the radio's flash driver and speech service had
the whole processor and `aa-receiver` 2 % of it, so it was the radio's layer manager that came late; it would be as late over a page of the radio
(a conclusion, not measured). The request comes from a stand-in for the camera's trigger, over D-Bus; that one was itself late by up to 9 s in
those minutes, which is not counted here.

**The radio is slow for a while after a start.** `tests/aa_watch.c`, which runs in the radio above all others, says who has the
processor. It is full from 30 to 150 s after a start, by turns: the radio's Lua services, its speech service (`natp`, at 90 to 104 s, which
reads much from the eMMC; the driver of that takes 40 to 85 % then), the Java machine, the copying of files. Our decoder takes 10 to 25 %.
All of them had our priority, 10, or one more, so the picture stood still for 3 to 4 s in a row. `start.sh` now starts `aa-receiver`
with 11. In 110 s with a moving map from the start on:

| | priority 10, two runs | priority 11, two runs |
|---|---|---|
| seconds with fewer than 8 pictures | 8 and 8, up to 4 in a row | 3 and 5, none in a row; most of them when the test changes the page |
| short touches, 144 in each case | none lost, the slowest after 0.28 and 1.01 s | none lost, the slowest after 0.24 and 0.25 s |
| a wheel button held for 1.5 s, 37 times | 1 taken as short | 1 taken as short |

A run with `--cropped` and 11: 3 seconds, none in a row; of 64 touches none lost, the slowest after 0.61 s; the wheel button right 16 times.

The wheel button is not ours to mend: the radio's own service starts a clock of 1 s when it gets to the message "pressed", and if that is
late the button is released before the second is over. How all this is on a real radio is not known.

**Long and hard tests.** `tests/bench_android_auto.py FOLDER --parts ...`, in the emulated radio with the stand-in:

| Part | What was seen |
|---|---|
| `long` | 47 minutes with a moving map, music, 157 spoken directions, 1672 touches, the camera and other pages in between. `aa-receiver`: 5.3 MB of memory of its own, 12 threads, 11 open files, the same from the 10th minute to the end; the radio's `lua`, `io-audio`, `io-usb`, `screen` and `dbus-daemon` did not grow either; `adl`, the interface, grew from 33.3 to 34.6 MB. 21 pictures a second in half of the seconds, 19 or more in 95 % of them. No touch lost, 99 % at the phone within 52 ms, the slowest 349 ms. A steady tone was listened to for 2244 s: 10 gaps of up to 98 ms. Each came when the whole emulator stood still for 0.1 to 0.2 s, also for a program that goes before all others in the radio; the load of the PC is the likely cause. One more piece of the tone was missing, at such a moment too. When the phone pauses, the picture changes after 0.12 s; the sound ends after 0.34 to 0.38 s, of which 0.25 s is what the stand-in sends ahead. The log had 37 kB |
| `replug` | 50 times unplugged and plugged in again, from 0 to 12 s after the picture came, during music, a route, a call, the camera, another page, ignition off for 1 to 15 s, goodbye, a hanging app, a USB that stalls for 3 or 14 s or is slow; 7 times the app was killed; in between a device with files only or a USB stick; at the USB socket or the OTG port. A session came each time, half of them within 5.5 s, the slowest after 7.3 s. The same 25 times with a hub at the OTG port, the phone at each of its four sockets or at the USB socket: a session each time, the slowest after 8.1 s. The memory of `aa-receiver` went up and down between 4.9 and 7.1 MB and did not grow with the number of sessions |
| `hostile` | pictures of 320x240 to 3840x2160 in place of 800x480: not shown, said once in the log. 25 damaged streams, 25 times 400 random messages, sound four times as fast as it is played, wrong frames: the same `aa-receiver` ran on, and its picture was back |
| `odd` | a phone that ignores the margins, or sends up to 60 or 5 pictures a second, or opens no sensors, calls or microphone: map and touch work. With a phone that opens no channel for touch only the picture was looked at |
| `refused` | a phone that refuses certificate or version: "refused" after 30 s and 4 tries, then it is left alone, and the button starts it again. A phone that says nothing: "The phone does not answer". A radio that does not trust the phone: "refused" after 4 tries |

What they led to (found by reading the code and mended; the version before was not run through these tests): the log
in the radio's memory begins anew at 512 kB; the queues hold 4 MB of video and 2 s of sound at most; the decoder refuses pictures larger
than ours; time-outs go by a clock that the radio does not set. A finger that is down when the camera comes
or the page closes is released at the phone too: no fault there.

**Who gets the phone.** For a phone that offers its files (MTP) the radio starts a driver for them, `io-fs-media`, and that keeps the phone for
itself. Plugged in the first time the receiver was faster. Later the driver was, as its program was in memory: "Resource busy", and Android Auto
could not begin again. So `start.sh` puts a small program (`platform/later.c`) before that driver, in a copy of the radio's rule (`/etc/system/enum`) in memory: it waits
until the receiver runs, and 3 s more, and then starts the driver. A phone with Android Auto is gone from that address then. Tried: a
device with files only (QEMU's `usb-mtp`) got its driver 5 to 10 s after it was plugged in, the radio offered it as USB, and our page stayed
closed. After that the phone with Android Auto was plugged in seven times, 1 to 12 s apart, and got its picture each time after 4 to 8 s.
It was a shell script first, and that did harm: if the phone was pulled out within its 3 s, the stock program `enum-devices`, which starts all
drivers, ended for good, and no stick or phone got a driver until the radio's next start. `later` tells it at once that it runs, as the drivers do.
Tried with `usb-mtp`, pulled after 2, 4, 6 and 12 s.
A phone with Apple's maker number is never opened or asked by this receiver. With CarPlay in the image there is one session at a time, see
CARPLAY.md, "Which phone".

**Video.** ffmpeg's H.264 decoder (version 4.4.6, only this decoder, with its NEON code) runs in the radio. 299 pictures
of 800x480 come out **bit for bit** as on a PC. The window with the video lies above the interface.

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

1. It asks each new USB device whether it knows the accessory mode, and switches it over, before the media player's file
   system driver sees it.
2. TLS with the radio's OpenSSL. **Certificate and key are two files that are named at the start.** They are not in this
   repository, and the program has none built in.
3. Video: 800x480 at 30 pictures a second, the smallest that Android Auto offers, scaled into a window of 640x396: see "The picture".
4. Sound: Android Auto also sends plain PCM, so no decoder is needed.
5. The radio's interface decides who is seen: see "In the radio's interface".
6. The radio shows the reversing camera above our window, but its popups, other pages and other video below it. So our window has
   to go away for those. The Lua script listens for this. The window is only shown while the script runs and has said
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

## Open

- Never tried: a genuine phone after the handshake, a real radio, wireless.
- Two numbers of the announcement to the phone on which public descriptions contradict each other: pictures a second (we send 2, meant as
  30) and the driver's side (we send 0, meant as left), both as in the definitions of Google's that are public. Other receivers send 1 and 1,
  which there means 60 and right. The stand-in only writes them down, so it cannot tell.
- The voices of a call, and the radio's own hands-free: the emulator has no Bluetooth.
- The camera's real trigger, the front camera and the emergency call over Android Auto.
- If the listener hangs, the picture can cover a page or a popup of the radio for up to 6 s.
- The page opens for every phone that knows the accessory mode, also one without Android Auto.
