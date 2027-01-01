# CarPlay on the Uconnect VP4

A CarPlay receiver for this radio by cable, its design, and what a real iPhone on a real radio still needs. **No iPhone and no
genuine Apple chip have ever talked to this code.** It is built only from lawful public sources; "Guess" marks what is not backed by one
or by a measurement. Apple's specifications come only through its MFi Program and were not used.

## Verdict

| Way | Verdict | How sure (a judgement) |
|---|---|---|
| A. Cable, roles changed (Apple's way for cars), through the media socket of cars with the Chrysler hub | does not work: the phone becomes the USB host, and an ordinary hub cannot pass that on. Hubs made for it exist [13]; that this one is ordinary is a conclusion from its card reader's number | 85 % |
| A. Cable, roles changed, straight from the radio's USB plug | works in the emulated radio with a stand-in for the iPhone, with a USB driver of our own that makes the radio's OTG port a device. Open: which plug that port has, and whether the real board can be put into the device role | 60 % |
| B. Cable, **the radio stays the host** | seems possible, also through the hub, with no new hardware and no change to the stock USB drivers. Not Apple's way for cars, and the lawful sources end earlier: see below | 50 % |
| C. Cable, with a small Linux board (two USB ports) between phone and radio | works in principle; the radio stays the host, the board does the changed roles | 80 % |
| Wireless with the radio's own Wi-Fi | not to be planned on. Apple asks for 25 Mbit/s and recommends 5 GHz; at 2.4 GHz Bluetooth must be off during a session [1][2]. The stock hotspot takes only channels 1 to 14, with 802.11g. The chip's maker names 802.11a (5 GHz) too; whether antenna and driver can do it is not known | 80 % |
| Wireless with an added 5 GHz access point | works in principle; also needs Bluetooth work inside a closed stack | 50 % |

The numbers are about the way for the bytes only. All ways also need what stands under "What a real iPhone still needs", points 3 to 9.

**About B.** That an iPhone gives CarPlay to a USB *host* has one public example of Apple's own: CarPlay Simulator is a program on a
Mac with an iPhone connected [12]. That the Mac is the host there is our conclusion; whether the phone asks for the chip then is not known.
Independent work on the phone's USB side shows a request that adds a network card (NCM) while the phone stays the device, and settings of
the phone that are named after CarPlay [14]; the open program usbmuxd uses that request for other purposes [15]. One receiver reports a real
iPhone by cable on Linux in this way, with 3000 pictures [10]. Against it: the user must answer "Trust this computer"; Apple can change it
with any iOS, and it may need a newer one; the stock iPod function must let go of the phone; and the steps in detail were found only in
projects that go back to those under "Not used". So nothing of it is written here. It would need no work on the OTG port, and the
emulator's USB could test it with a stand-in.

So: cable first, and **B should be looked at before anybody changes a hub**. Nothing here makes the radio a
certified CarPlay product, and Apple can refuse it at any step.

## State

Tested against a **stand-in** for the iPhone (`carplay/stand_in_iphone.py`) that accepts only a chip with a self-made key. Receiver and
stand-in come from the same reading of the same sources. **That they agree does not prove that an iPhone agrees**: it shows checksums,
order, repetition, keys, signatures and clean endings, not a right understanding. Only the rows with "recorded" or "RFC" were held
against something independent.

| Part | State | Held against |
|---|---|---|
| USB | the change of roles, the radio as a USB device, iAP2's pipe and the NCM network card work on a PC over a socket and in the emulated radio with its own OTG controller | requests and interfaces: measured on a real car [7]; USB, CDC and NCM documents |
| Network | IPv6, TCP and UDP (lwIP) and Bonjour inside the program; works with the stand-in's own IPv6 and Bonjour, which share no code with it | RFCs; an iPhone's announcement as recorded [7] |
| iAP2 link | works: numbers, checksums, repetition, lost and spoiled packets | recorded bytes of a real iPhone with a real car [4] |
| Identification | the plain part (names, version, language, message lists). **The members that say "CarPlay over USB" are missing**, see "Where the sources end" | order: recorded [4] |
| Apple's chip | driver for protocol 2 (RSA, SHA-1) and 3 (ECDSA, SHA-256). **Never run against a real chip.** In the emulated radio it works with the stand-in for one, both kinds; without it there is no answer and it stops after 2 s | registers: Apple's open code [3] |
| Pairing | first pairing with the usual number 3939, later ones with stored keys; at most 16 phones | RFC 7748, 8032, 8439; and the stand-in uses other libraries (Python's `cryptography`) |
| Second proof with the chip over the network | works | two independent write-ups [5][6] |
| Control connection | sealed blocks, `GET /info`, SETUP, RECORD, TEARDOWN, commands both ways. A new paired phone ends the old session | |
| `/info` | all values in one table, `info.c`. **Which of them an iPhone insists on is not known** | |
| Picture | H.264 out of the sealed stream, with start codes, as the decoder of Android Auto takes it | the header and the decoder's settings of an iPad [5] |
| Sound | plain samples, main and second sound; silence for a few lost packets, late ones dropped | |
| Keys of picture and microphone | work with the stand-in. A **guess** by analogy with another stream of AirPlay 2 [9]. Other receivers make the picture's key the same way, but have it from projects under "Not used" | |
| Touch, keys | one finger; play, next, previous, call, hang up. HID descriptors of our own, a public standard | |
| Who has screen and sound | the radio takes, borrows and gives back; the phone's list decides. For the reversing camera the radio has the screen at once, and the phone cannot get it back before the radio gives it, whatever its list says | numbers seen on a real car [7] |
| Clock | the radio asks the phone's clock. The result is not used yet: sound and picture play as they come | |
| Lowering the main sound, night, limited interface, Siri button, song titles, directions for the cluster, the car's position | missing | |
| Picture, sound, microphone, touch, buttons, camera and pages in the radio | work in the emulated radio with the stand-in, see "In the radio's interface" | |
| FairPlay | not here and not planned. No source reports that CarPlay asks for it; a phone that does gets "404" | |

### What was tested where

Done by the stand-in iPhone, which plays the phone's end of the cable, at a program on a PC and at the receiver in the emulated radio
(`tests/cp_bench.py`: the stock kernel and USB program, our driver at the emulated controller, the chip driver at the emulated chip).

| Stage | On the PC | In the emulated radio | Only with real hardware |
|---|---|---|---|
| Plugged in, found, asked for CarPlay | yes | yes, through the radio's own USB program | that an iPhone answers so |
| Change of roles | yes, played over the socket | yes: ID low by the role change of USB OTG, ID open by the PHY's pull-up | the ID signal and PHY of the board; how long an iPhone waits |
| Radio as a device: descriptors, requests | yes | yes, high and full speed | that an iPhone likes our numbers and descriptors |
| iAP2 link, identification | yes | yes | the missing members ("Where the sources end") |
| Signature of the chip | yes, a chip in the program | yes, by I2C, both protocols | the genuine chip, its times, and whether its certificate counts for CarPlay |
| Network, Bonjour | yes | yes | that an iPhone finds and takes it |
| Pairing, second proof, control connection | yes | yes | the same |
| Picture | every byte | every byte, and every pixel of 600 decoded pictures as ffmpeg on the PC has them | speed; what an iPhone sends |
| Sound of the phone | yes | every byte; and at the radio's output: music, a direction over FM, the voices of a call and of the assistant | sound in the car |
| Microphone | yes | 50 ms of made-up samples, all right at the phone; and 5.5 s from the car's emulated microphone | the car's microphone |
| Touch | yes | from the emulated glass to the phone, at most 2 dots off | the glass |
| Reversing camera | on the protocol's side | the window goes and comes back; asked for by D-Bus, the emulator has no camera | the camera's own signal |
| Pulled out at each stage | 16 stages | 13 stages, each with a whole session after it | bounce of a real plug |
| Plugged in again and again | yes | 20 times in the usual run, 75 times once (`CP_TIMES=75`); one pairing | the same |
| Phone refuses, does not answer, stays, vanishes | yes | yes; other programs of the radio keep the phone | |
| No chip; a chip that never signs | chips that are broken in other ways | yes: without one the program ends before it touches the port | a chip that is broken otherwise |
| Hub in between | no | yes: the phone is not asked and stays an ordinary device; a stick at the hub works | the hub of a car |
| Nonsense at the cable | fuzzed, with sanitizers | 1500 requests, transfers and resets, then a session. Once, with scripts that are not here: 7000 blocks and iAP2 packets that were nearly right, a flood of blocks for 25 s, 40 phones of all kinds pulled at any moment | |
| The port given back: sticks | | yes | a real stick |

### Measured in the emulated radio

**The emulator does not model how long an instruction takes.** Seconds and bytes a second are those of a PC with other work, and only show that
nothing waits needlessly. The numbers of instructions are the radio's own.

| | |
|---|---|
| From the plug to the first picture | 5.9 s for a new phone, 4.4 to 5.9 s in 20 sessions with one that is known. Of the first: 1.0 s until the stock program has found the phone, 1.2 s until it is asked to change (1 s of it for the radio's own programs, see "What the many swaps found"), 0.1 s for the change of roles, 0.8 s for the certificate and the signature (0.4 s of it, the chip's own time, is made up), 1.3 s for the network with the check for a second owner of the address, 0.6 s pairing, 0.8 s the second signature, 0.1 s until the picture |
| From pulling the plug to the stock driver back at the port | 0.1 s; 10 s if the phone is pulled in the middle of the change |
| Sealed pictures through USB, NCM, TCP and the seal, not decoded | 4.1 MB a second; a stream at 3 Mbit/s has 0.4 |
| 600 pictures of 800x480, High Profile, 3 Mbit/s, sent at 30 a second with 48 kHz stereo sound | all decoded at that pace, all bytes and pixels right |
| The same film as below with sound, decoded and **drawn**, 70 s | 29.6 pictures a second decoded; about 24 of them drawn, since late ones are left out. 63 % of the emulated processor for the pictures, 19 % for the rest of the receiver |
| The same with Android Auto (its Baseline Profile, 3 Mbit/s) | 30.0 a second, 28 of them drawn; 31 to 41 % and 14 to 19 % |
| A call in the busiest seconds, 90 to 105 s after a cold start, when the radio's last services start and the processor is full | its voice is heard after 0.7 to 2.8 s (four starts). Before the receiver ran one priority step higher and asked the mixer again: up to 4 s, and once not within 10 s, with FM instead. Why it was so long that once is a guess: an answer that did not come in time. A short press of the wheel's phone button may count as a long one then; the radio decides that. In one of five starts it took 18 s until the button had ended the call |
| The moving map of the stand-in | 20 pictures a second sent and shown, as with Android Auto; 21 % and 4 % |
| Memory of the receiver | 2.6 MB of code, 5.6 MB of data in a session, 1 MB before it; 75 sessions later the same. `io-usb`, a stock program, grows by about half a KB with each change of the driver |
| Waiting for a phone | 0.1 million instructions a second |
| From the plug to a session, new phone | 560 million instructions, 96 % in libraries of the radio: that is nearly all the long numbers of the first pairing in OpenSSL (judged by what the program calls, not counted) |

Instructions for one picture of the film above with its thirtieth of a second of sound: **12.0 million**, 360 million a second at 30 pictures.

| | | |
|---|---|---|
| H.264 decoder | 81 % | of all: `get_cabac` 29, `decode_cabac_residual_nondc_internal` 12, `ff_h264_decode_mb_cabac` 6, `loop_filter` 4 |
| the seal (Monocypher: ChaCha20 and Poly1305) | 8 % | 52 instructions a byte with much data at once, more with small pictures |
| libraries of the radio (copying, sums of the test) | 7 % | |
| our USB driver, copying to and from the controller | 0.8 % | |
| lwIP | 0.6 % | |
| session, NCM blocks, Bonjour and the rest | 0.5 % | |
| the kernel while the program ran | 1.2 % | |

Not in it: drawing (0.5 million a picture, counted for Android Auto) and the radio's own programs with the kernel (0.5 million). The count needs a slower
emulator, so the film was sent at a quarter of its pace; only the last number was corrected for that. With 1.5 to 2.5 cycles an instruction, a
**guess**, a processor of 1 GHz would be busy for 55 to 90 % at 30 pictures a second. That is twice Android Auto's number, which is for Baseline:
CABAC, the packing of High Profile, costs about half, and it grows with the bit rate. **So 30 pictures a second are possible, but not
certain**, and a low bit rate matters. The decoder has its ARM and NEON assembler already.

## In the radio's interface

Seen in the emulated radio with `carplay/stand_in_app.py`, from a cold start (`tests/journey.py --carplay`). The page, the entry among the apps
and the source on the media page are the ones of [ANDROID-AUTO.md](ANDROID-AUTO.md), "In the radio's interface", with the same neutral sign, and so is what
the radio's other pages, buttons and ignition do with the phone's sound. Page and source are named "CarPlay" then; the entry is always called
"Android Auto". The numbers are of a busy PC.

| | |
|---|---|
| Plugged in | the page opens and says "connecting"; the picture was there after 6 to 8 s for a new phone, 5 s for one that is known. With the phone plugged in before the start too |
| Picture | 800x480 is asked for and seen whole at 80 %, as with Android Auto. High Profile, full range of values. How fast: see "Measured in the emulated radio" |
| Touch | at most 2 dots of the picture off, also while the volume is shown. One finger |
| The main sound for good (music) | the radio's source "CarPlay". The phone takes it when it plays; choosing FM, not the first touch on Radio, takes it back and tells the phone, choosing "CarPlay" on the media page gives it to the phone and presses "play", once, when the radio has changed over: before that a stick would be heard with the phone. What the phone still sends after it has lost the sound is not played. When the phone itself begins, it is not made to wait until the radio has changed over: up to a second of the beginning may be lost |
| The main sound for a while (a call, the assistant) | goes before the radio's source at the volume of the radio's own voice, FM comes back after it. The microphone is open meanwhile |
| The second sound (directions) | beside FM on the left side, as the radio's own navigation. Only while it is not silent: the phone may keep it open |
| Media page | play, next and previous go to the phone, and it shows whether something is heard. **No title**: it comes by iAP2, in messages without a lawful source |
| The way out and back | the radio's bar, the phone's own button to the car, the entry among the apps, the wheel's phone button held long. If the phone wants to be seen while another page is open, as for a call, ours opens and closes with it |
| Phone button at the wheel | takes a call that rings and ends one that runs. "Runs" is judged by the kind of the sound. If the radio's own hands-free is linked, it has the button |
| Voice button at the wheel | nothing: how a phone is told is not known. The assistant starts from the phone's screen |
| Reversing camera | the radio borrows the screen; the window goes without waiting for that |
| Ignition off | the session ends, the port goes back to the radio; on again: the phone is asked anew, and "play" is pressed if its music was the radio's source and the user had not paused it |
| Texts | those of Android Auto, and: "no chip" (the radio's chip does not answer: an iPhone only plays music here), and that the phone hangs at the wrong USB port or behind a hub |
| Night, driving | the phone is not told, no lawful source. **So it does not limit itself while the car drives because of us** |

### Which phone

| | |
|---|---|
| Told apart by | the maker's number: 05AC only by this receiver, all others only by Android Auto's. Neither opens the other's |
| One at a time | the receivers have a file `/tmp/phone-turn-...` each with their process number. Whoever has a phone to ask takes the turn first; the other waits, asks nothing, and looks each second. A turn of a program that has died does not count. Two at the same moment: this receiver steps back |
| The stock iPod programs | `io-fs-media` and `io-audio` would keep an iPhone for themselves. `start.sh` changes the radio's rule for them in memory, so that `platform/later.c` runs first and becomes them 3 s after the receiver is there to ask. An iPhone that waits for its turn, that knows no CarPlay, or after the ignition is off is an iPod so. When its turn comes the receiver ends those two for this phone, waits until they are gone, and takes the port |
| No chip | the receiver ends after three tries with exit status 3, the page says so, and an iPhone gets the stock programs at once |

`tests/which_phone.py`, with an iPhone's and an Android telephone's stand-in at the two ports:

| | Seen |
|---|---|
| Both plugged in before the start | whoever asks first gets the screen, seen with either one; the other stays an ordinary device |
| The one with the screen is pulled out | the other one has a session 3.5 to 5 s later. Its files, if it is an Android phone and the radio had begun to read them, go |
| It says goodbye, but stays plugged in | the other one has a session 3.5 to 5.5 s later. The first one waits for "Start again" or its plug |
| Pulled out and the other one in at once, nine times | a session after 2.5 to 6 s each time |
| The second one is plugged in or pulled out meanwhile | the session of the first goes on |
| A stick at the other port during CarPlay | mounted and read |
| An iPhone behind a hub | it is only asked whether it could; the page says "Not at this socket". An Android telephone and a stick at the same hub work |
| Strange pictures from an iPhone, five other sizes and 20 damaged streams, in four runs with two seeds | other sizes are not shown, which the log says once. The same receiver goes on, and its picture comes back each time |
| In turn, 26 times, each pulled out in the middle of something (music, a route, a call, another page, goodbye), and a stick read in between at one port or the other | a session each time: 5.5 to 6 s after the plug with the iPhone, 2.5 to 3 s with the other. The stick was read after 3.5 to 4.4 s. The receivers were the same programs at the end |
| In turn for 30 minutes, 30 sessions, each with a tone, touches on the moving map, a direction, a call, FM and back | 22 pictures a second with either one. 967 touches, one of them or of the button's presses had to be repeated. A session 6.5 s after the plug at most. From the sixth to the last minute 162 to 166 MB of memory are free, and neither receiver grows |
| The tone in those 30 minutes, 750 s of it | 50 gaps, the longest 158 ms, and 109 pieces lost. In 61 seconds the log says that the sound came too late, in 49 of those the whole emulator had stood still for 0.1 s or more: the PC had other work. For the other 12 no cause was found |
| A receiver is killed while its phone plays music, gives a direction, has a call or its assistant, with either phone | FM is heard again 2 to 3 s later, and the phone gets a new session when it is plugged in again. Before `start.sh` called `hook.sh after`, the radio stayed silent after music, and once after a call, until the user chose something else |
| The same in a call after music, while the other phone is plugged in and waits | that one has a session 3 to 5 s later, and keeps screen and sound when the killed receiver runs again. The media page shows its name and song |
| The car goes into R while the iPhone's session begins, it rings, its assistant comes, an Android phone takes its place, or `cp-receiver` hangs or is killed | from 1 s after the radio was asked for the camera on nothing of ours covers it: 886 pictures of the screen, all free. The phone's picture comes back after R; after its receiver was killed also without a new plug. A receiver that starts again while the camera is there makes a new window, and the radio hides that one when the camera goes, in about half of the cases; the receiver notices and shows it again |
| An iPhone while the ignition is off | gets the stock programs; ignition on: it leaves them for CarPlay |
| No chip | the same two stock programs with the same options as in the stock image, 2 s after the plug (there: 1 s); an Android telephone works beside it |

`io-fs-media` ends by itself when it meets the stand-in for the chip, in the stock image too: it does not know that kind. That an iPod really *plays*
cannot be tried: nobody has a stand-in for an iPod's messages.

After a refusal the receiver waits up to 10 s for the phone to come back to the port as an ordinary device. Another iPhone that is
plugged in right then, within half a second of the first one's going, is taken for it and not asked until its next plug.

**What the many swaps found**, both mended:

- An Android telephone that had waited for its turn and was gone left its numbers behind in its receiver. The next device at that socket got
  the same numbers. A stick there passed for the telephone and took the turn, which nobody gave back: no iPhone had a session until the radio's next start.
- The port was taken from `io-usb` while the radio's own programs were still at the phone. `io-usb`, a stock program, never frees what it
  keeps for them then (ten pieces of memory each time), and after 17 to 19 plugs it listed no device at this port any more, though its
  driver had read it. That the one comes from the other is a conclusion: both went together. Now `enum-usb` has a second to look at a new phone, and the drivers for an iPod are ended first. So a session comes up to a second later. 36 plugs
  one after the other, and 36 with a stick in between: a session each time, and nothing is kept.

Not tried: an iPhone at the other controller, which the emulator does not have; two iPhones.

### Build it into the radio

    carplay/build.sh BUILD                       # needs QNX_SDK and the decoder of android-auto/build.sh BUILD
    android-auto/overlay.sh UPDATE BUILD/aa-receiver CERT/radio.pem CERT/radio.key --insecure --carplay BUILD/cp-receiver OVERLAY
    CMC_VM=NEW_FOLDER ./cmc-vm create UPDATE --overlay OVERLAY
    CMC_VM=NEW_FOLDER CMC_CHIP=CHIP CMC_OTG_ID=low ./cmc-vm run      # CHIP: made by carplay/make-test-chip.sh
    carplay/stand_in_app.py $(CMC_VM=NEW_FOLDER ./cmc-vm otg) --trust CHIP/test.pem      # commands: "help"

`--components FILE` after `--carplay` puts the file for the missing members into the image, see "Where the sources end". The log is `/tmp/cp.log`.

`--mfi-dir DIR` after `--carplay` signs in software instead of with the chip on I2C2: `DIR` holds `certificate.p7b` (the
chip's certificate, DER PKCS#7) and `identity.pk8` (its private key, DER PKCS#8) of your own. The image gets them readable
only by root, and the receiver then starts without waiting for `/dev/i2c2` (`cp-receiver --mfi-dir`). None are in this repository.

## Build and test on a PC

    python3 tests/test_carplay.py                # 40 s; needs gcc, OpenSSL's headers, Python's cryptography
    python3 tests/test_carplay_usb.py            # the same sessions and more by the USB cable, 35 s
    python3 tests/test_carplay_side.py           # screen, sound, buttons and page as the radio's script tells of them, 40 s

By hand, in a folder of its own:

    P="CARPLAY/{main,host,loop,session,media,info,plist,pair,crypto,accessory,iap2,chip,chip_test}.c CARPLAY/monocypher/*.c"
    CARPLAY/make-test-chip.sh chip               # never commit what it makes

    # by cable: all of it
    eval gcc -std=gnu99 -O2 -DCP_TEST_CHIP -ICARPLAY -ICARPLAY/lwip/src/include -o cp-receiver $P \
        CARPLAY/{usb_wire,role,gadget,ncm,net_usb,mdns}.c $(find CARPLAY/lwip -name '*.c') -lcrypto -lpthread
    ./cp-receiver --test-chip chip phone         # writes video.h264 and sound1.raw here
    CARPLAY/iphone_usb.py phone --trust chip/test.pem --video FILE.h264 --sound FILE.raw

    # without USB, the network on 127.0.0.1
    eval gcc -std=gnu99 -O2 -DCP_TEST_CHIP -o cp-receiver $P CARPLAY/net_sockets.c -lcrypto -lpthread
    ./cp-receiver --test-chip chip phone
    CARPLAY/stand_in_iphone.py phone --trust chip/test.pem --port-file port --video FILE.h264 --sound FILE.raw

`iphone_usb.py --no-change` is a phone that is the host at once, for a radio with `--only-device` and for one whose port has a device role only.
The messages on the socket are in `usb_wire.c`.

### In the emulated radio

    CMC_VM=FOLDER QEMU_SRC=FOLDER QNX_SDK=FOLDER tests/cp_bench.sh DIR          # 15 minutes; one test: ... DIR Cable.test_a_session

`FOLDER` of `CMC_VM` has images of a radio with a root shell on its console ("Root shell" in the README) and without our receivers; they are not changed. The script builds
the receiver (`carplay/build.sh`, with the decoder of `android-auto/build.sh`), starts radios with the right options, plugs the stand-in in,
compares, and prints the numbers above. The receiver there (`cp-bench`) is `tests/cp_radio.c` with the parts of `carplay/`, `chip_qnx.c` for the chip, and
`port_qnx.c` and `musb.c` for the cable. By hand, with `CMC_CHIP=CHIP ./cmc-vm run`, the program in the radio, and `CARPLAY/iphone_usb.py $(./cmc-vm otg)
--trust CHIP/test.pem` on the PC.

`--state` needs a real folder there: the radio's `/tmp` has neither folders nor `rename()`.

`tests/cp_usb.c` is a small platform for tests: only iAP2, over Android's accessory mode.

The tests: whole sessions with both chips, byte for byte; a wrong chip, a wrong signature and a phone that says no; lost, repeated and
spoiled packets; strangers, wrong numbers and stolen names at the pairing; broken requests; a phone that does not read; and random nonsense, also from
the chip and from a phone with the right keys, all with
AddressSanitizer and UndefinedBehaviorSanitizer (Monocypher with the first only).

By cable also: a phone that cannot change roles, does not answer, says no, says yes and stays, or goes and does not come back; a stick
instead of a phone; the plug pulled at 16 stages; bus resets; full speed; halted endpoints; packets lost, doubled and late (3, 3 and 5 of
100); a bus that falls silent; a slow phone and a radio that stands still for 250 ms again and again; blocks, packets, requests and Bonjour records with mistakes in them
(`tests/cp_cable.c`).

Ten minutes at the pace of a phone (18000 pictures, 81819 packets of sound, touches; PC, with the sanitizers): all bytes of the pictures came
(their content is compared in the shorter tests), no packet of sound was lost. Five minutes without the sanitizers: 7.4 MB of memory at the beginning and at the end. Again with
`CARPLAY_LONG=600 python3 tests/test_carplay_usb.py Cable.test_long`. These are numbers of a fast PC and say nothing of the radio's speed.

## Design

    USB or socket --- iap2.c --- accessory.c --- chip.c --- chip_qnx.c (the radio's chip) or chip_test.c
    network --------- session.c --- pair.c, crypto.c, plist.c, info.c
                          `-------- media.c --- video_data(), sound_data(), mic_open() ... of ../platform
                          `-------- radio_qnx.c: who has screen and sound, buttons, camera, pages. host.c on a PC

- **Bytes in, calls out.** No part owns a thread, and none waits but the chip's: a signature may take a second or more, a dead chip many, and picture
  and touch go on meanwhile. So the network can be sockets on a PC and a small stack inside the program on the radio, and the tests can
  feed any part with anything.
- **The phone is the client**: it connects to the radio, for control, picture and commands. Before it is paired it may only pair and
  ask `/info`. A new session needs a new connection: the keys for our commands are used once, or nonces would repeat.
- **The chip** is reached by four functions (write, read, lock, wait). The bus lock is held for a whole signing, as the stock iPod
  driver does it, so both can use the chip; without the lock nothing is sent to it. The key never leaves it, and nothing here tries to change that.
- **The test chip** cannot be mistaken for a real one: it is only in programs built with `CP_TEST_CHIP`, only with `--test-chip`,
  says so in the log, reports a device version (0xEE) that no source gives for a real chip, and loads only a self-signed certificate named
  "TEST CHIP - NOT APPLE". No iPhone accepts it.
- **Ciphers**: the radio's OpenSSL 1.0.1 lacks Curve25519, Ed25519 and ChaCha20-Poly1305; [Monocypher](https://monocypher.org) 4.0.2
  (BSD-2-Clause or CC0) is in `carplay/monocypher/`, unmodified.

### By cable

    usb_wire.c (a socket) or port_qnx.c, musb.c --- role.c         who is USB host
                                                    `-- gadget.c   the radio as a device; ncm.c: Ethernet frames in blocks
                                                          `-- net_usb.c   lwIP, Bonjour (mdns.c), and connections for the parts above

- **A driver** fills in the ten `port_` functions of `usb.h` and reports with `role_found()`, `role_answer()`, `role_left()`, `role_bus()`,
  `gadget_setup()` and `gadget_done()`. Everything else is the same on the radio and on a PC.
- **The radio's driver**, `musb.c`, serves the OTG controller in both roles, from TI's public manuals of this core. All data goes through the
  processor, without DMA. `port_qnx.c` takes the port from the stock USB program and gives it back:
  - Without a phone nothing is touched. The phone is found and asked through the stock program (`libusbdi`), like by any other of the
    radio's programs. A phone behind a hub or at the other controller is left alone.
  - When it says yes, `umount` ends the stock driver of this one controller. The other controller, with whatever hangs there, goes on.
  - Our driver finds the phone again as the host, asks for the change, and suspends the bus right behind the phone's yes. When the phone
    leaves, the core turns into the device by itself, though its ID signal is low. With an ID signal that is not connected it switches the PHY's
    pull-up for it on instead.
  - After the session, or when the program is ended, `mount` to `io-usb`'s own name loads the stock driver again. If the program was
    killed, its next start does that. **One thing is not as before**: the stock driver gets the option `nodma`. It leaves its handler for the
    DMA interrupt behind when it goes; loaded again with its old options, without any program of ours, it read one stick well, and at the second
    round the radio's kernel stopped and the radio started anew. Without DMA a stick was as fast as before in the emulator; it costs more processor
    time, until the radio starts again.
- **The change**: a device of Apple's with a number 12xx is asked C0 53 ("can you?"), 40 40 (it may charge) and 40 51 with 1 ("change"). It
  leaves the bus, the radio becomes a device, and the phone comes back as the host. Requests and answers are measured [4][7].
- **Its limits are ours**, no source gives an iPhone's: 3 s to leave the bus after its "yes", 10 s to come and choose the configuration, 3 s of
  silence of the bus count as unplugged (the radio feeds the cable, so it cannot see the plug itself), three tries. Each way out leads back
  to the host role. A phone that says no stays an ordinary device for the radio's other programs, and is asked again when it was
  unplugged. If somebody pulls the plug in the middle of the change, or right after such a "no", the next phone may have to wait those 10 s.
- **As a device** the radio has an interface FF/F0/00 with two bulk endpoints for iAP2, and an NCM card (02/0D/00 and 0A/00/01), both as seen
  on a real car [7]. NCM has blocks with 16-bit numbers and no checksum; what an iPhone sends is of that kind [7]. The number 1209:0001 is one for
  private tests ([pid.codes](https://pid.codes/1209/0001/)). Which maker and product numbers an iPhone wants, and whether interfaces must have names: open.
- **The network is inside this program**: [lwIP](https://savannah.nongnu.org/projects/lwip/) 2.2.1 (BSD-3-Clause), IPv6 with one link-local
  address, unmodified in `carplay/lwip/`, only the files that are needed. The radio's own network, which has no IPv6, is not touched, and the
  phone reaches nothing but the ports opened here. No router, no other address, no pieces of packets.
- **Bonjour is our own, small one**: reading lwIP's for a service of the *phone*, a record's length from the network seemed to be copied into a
  structure without a check. Read, not proven by a run. `mdns.c` offers `_airplay._tcp` with six texts and looks for `_carplay-ctrl._tcp`,
  the phone's service. It begins when the address is known to be ours alone, after some 2 s.
- **The invitation**: Apple says that the radio may ask the phone to come [2]. `GET /ctrl-int/1/connect` and its header's name are recorded; that
  the header's value is the radio's `deviceid` is a guess. A real car asked again after 18 to 20 s; so does this, five times. A phone may also come without it.
  The text `pi` of other receivers is left out: its meaning for a car is not known.

## Where the sources end

Here the work stopped on purpose. The rest is in Apple's confidential papers, or only in projects that seem to go back to them.

1. **Identification, parameters 10, 11, 14, 16 (hex)**: how the phone and the car are joined, and what the car knows. The member that
   names the USB interface for CarPlay is known to exist, its number is not. `--components FILE` takes such parameters as bytes
   from somebody who may have them. Without them an iPhone will hardly start CarPlay.
2. **Message 4301**, the answer to 4300 ("CarPlay is available"): its form by cable. The log says when a phone asks. The older way needs
   no answer, as measured on a real car with a stand-in phone [7]; whether a present iPhone still takes it is not known.
3. **"Never"** as a limit when the radio borrows the screen: the number was not found. "Only if the user asks" (500) is sent.
4. **Commands for night, limited interface and Siri**: seen only in programs of unknown origin.
5. **`/info`: the driver's side, country and product numbers of the input devices, the screen they belong to.** The names stand only in receivers that do
   not say where they have them from. Not sent.
6. **Way B** (see "Verdict"): the steps between the network card and the first iAP2 byte.
7. **Extended acknowledgement (EAK)** of the link: no recording holds one. None is sent; the phone repeats what is missing.

## What a real iPhone on a real radio still needs

In the order in which a phone meets them; 1 and 2 only for way A:

1. **USB with changed roles** (certain for way A). The phone is asked by a vendor request, leaves the bus and comes back as the host; the radio
   must then be a device with an iAP2 interface and an NCM network card [1][4]. All that is written and works in the emulator. Whether the
   board lets it (its ID signal, its PHY) only a real radio tells.
2. **The hub** in many cars (85 %): replaced or bypassed. In way B neither is needed, but its own steps are, and message 4301.
3. **Network**: written (see "By cable"); whether an iPhone likes it is open.
4. **The missing members of the identification** (certain that they are missing; that an iPhone insists on them: 90 %).
5. **The genuine chip**: which kind the radio has is not known. The stock driver takes only protocol 1 and 2; protocol 1 is not supported here.
   Whether an iPhone accepts the certificate of *this* radio for CarPlay, which it was never made for: open, nobody can say without trying.
6. **`/info`**: an iPhone gives no reason when it leaves. The likeliest place for a long search (70 %).
7. **640x480**: not among Apple's public sizes (800x480, 960x540, 1280x720, 1920x720 [1]). `--size 800x480` asks for a listed one; the
   radio then shrinks the picture to 640x384, and that is what the receiver for the radio asks for. Which one an iPhone takes: open.
8. **Speed**: Apple asks for H.264 High Profile with at least 30 pictures a second [1]. Counted in the emulator, 12 million instructions a
   picture at 3 Mbit/s: it may just fit (guess), 60 will not. See "Measured in the emulated radio".
9. **Microphone**: Apple's slide asks for at least 24 kHz [1]. The receiver opens the VP4's at the rate that the phone chooses, 16 or 24 kHz; the car's is only known at 16.
10. **Rights**: Apple licenses CarPlay, and has patents on it. A decision for whoever wants to use this in a car.

### First look at a real radio

Reading only, from its shell, with a stick in the socket: `usb -vv` (which controller it hangs on, and whether a hub sits before it, with its
maker and number) and `io -a 0x480ab060 -l 1` (the OTG controller's DEVCTL). Its bit 7 is the role, 0 for host, but **counts only
while bit 0, "session", is 1** [16]; at 0 the reading says nothing. These two answer much of points 1 and 2. That the ID signal can be changed
they do not show: bit 7 at 0 is what a fixed wire gives too.

## What the emulator has for it

All faithful hardware, off or empty by default; `HARDWARE.md` has the options and what was tried:

- **The OTG controller** for both roles, with a socket for a program that plays the phone, also one that begins as a device and becomes the host.
- **A hub** at that port, which shows why the change of roles fails behind one.
- **A stand-in for Apple's chip** at 0x10 on I2C2 with a self-made key. The stock iPod function sees it too and refuses its version: right so.

What was learned with it about point 1 above: the stock driver can be ended for this controller alone (`umount`), and then the port is free. With
the ID signal high, our driver gets the device role at once. With it low, a session makes the radio the host, and only the role change of
USB OTG (the radio suspends the bus, the phone lets go) makes it a device. The model follows public descriptions of the core; a board can differ.

## Sources

Facts only; no code was copied.

1. Apple, WWDC 2016, sessions [722](https://developer.apple.com/videos/play/wwdc2016/722/) and [723](https://developer.apple.com/videos/play/wwdc2016/723/), "Developing CarPlay Systems"
2. Apple, WWDC 2017, session [717](https://developer.apple.com/videos/play/wwdc2017/717/), "Developing Wireless CarPlay Systems"
3. Apple, [HomeKitADK](https://github.com/apple/HomeKitADK) (Apache-2.0): the chip's registers, details of the pairing
4. Won et al., USENIX VehicleSec 2025, section 4.2: recordings between two iPhones and a car. Its section 4.1 rests on a copy of Apple's
   specification and was not used
5. [Unofficial AirPlay specification](https://openairplay.github.io/airplay-spec/) (no licence stated): picture header, clock, second proof
6. BertoldVdb, [WACResearch](https://github.com/BertoldVdb/WACResearch) (MIT): the second proof, own measurements
7. sbuysse, [orangecar](https://github.com/sbuysse/orangecar) (GPL-3.0): **only what it measured on the wire** of a real car. The same text also cites Apple's
   confidential plug-in; those parts were not used
8. cfraz89, [slipstream](https://github.com/cfraz89/slipstream) (Apache-2.0 or MIT): one recorded packet, and commands seen from a real car. Three other "recorded"
   packets have wrong checksums, so they were changed after the recording, and were left out
9. [pyatv](https://github.com/postlund/pyatv) (MIT), [airplay2-receiver](https://github.com/openairplay/airplay2-receiver), [UxPlay](https://github.com/FDH2/UxPlay) (GPL-3.0): keys of the streams, sound formats, `/info` of ordinary AirPlay
10. mraul22/AllPlay and shaonialife/cardeck: only their logs of a real iPhone. **AllPlay calls itself a new version of DiPlay
    and xcertplay, which are under "Not used"**: so it counts for what its author saw, not for how it works
11. H. Noettgen, TROOPERS24: two car units measured
12. Apple, [Testing your app in CarPlay Simulator](https://developer.apple.com/documentation/carplay/testing-your-app-in-carplay-simulator)
13. Microchip, [FlexConnect](https://ir.microchip.com/news-events/press-releases/detail/665/): a hub whose port for the phone changes places with the host's
14. Synacktiv, [iOS: a journey in the USB networking stack](https://synacktiv.com/en/publications/ios-a-journey-in-the-usb-networking-stack)
15. [usbmuxd](https://github.com/libimobiledevice/usbmuxd) (GPL-2.0 or GPL-3.0), `src/usb.c`
16. Microchip, [the register of the same kind of core](https://onlinedocs.microchip.com/oxy/GUID-199548F4-607C-436B-80C7-E4F280C1CAD2-en-US-1/GUID-14BF723A-CDC5-4055-860D-406FC739EA2F.html)
    in another chip; that the OMAP's controller is Mentor's MUSBMHDRC at 0x480ab000: TI, [DM37x manual](https://www.ti.com/lit/ug/sprugn4r/sprugn4r.pdf), chapter 22.
    TI does not print the registers of the core

Not used, since they show signs of Apple's confidential papers, plug-in or foreign keys: catplay, DiPlay, xcertplay, showcase, carplayd,
headunit-toolkit, wiomoc/iap2, "WirelessCarPlay" and what is built on them. The message tables of LIVI and iap2-rs do not say where they are
from and match wiomoc's: not used either.
