# CarPlay on the Uconnect VP4

The first part of a CarPlay receiver for this radio, its design, and what a real iPhone on a real radio still needs. **No iPhone and no
genuine Apple chip have ever talked to this code.** It is built only from lawful public sources; "Guess" marks what is not backed by one
or by a measurement. Apple's specifications come only through its MFi Program and were not used.

## Verdict

| Way | Verdict | How sure (a judgement) |
|---|---|---|
| A. Cable, roles changed (Apple's way for cars), through the media socket of cars with the Chrysler hub | does not work: the phone becomes the USB host, and an ordinary hub cannot pass that on. Hubs made for it exist [13]; that this one is ordinary is a conclusion from its card reader's number | 85 % |
| A. Cable, roles changed, straight from the radio's USB plug | works in principle, with a USB driver of our own that makes the radio's OTG port a device. Open: which plug that port has, and whether it can be put into the device role | 60 % |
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

So: cable first, and **B should be looked at before anybody writes a driver for A or changes a hub**. Nothing here makes the radio a
certified CarPlay product, and Apple can refuse it at any step.

## State

Tested against a **stand-in** for the iPhone (`carplay/stand_in_iphone.py`) that accepts only a chip with a self-made key. Receiver and
stand-in come from the same reading of the same sources. **That they agree does not prove that an iPhone agrees**: it shows checksums,
order, repetition, keys, signatures and clean endings, not a right understanding. Only the rows with "recorded" or "RFC" were held
against something independent.

| Part | State | Held against |
|---|---|---|
| USB | the change of roles, the radio as a USB device, iAP2's pipe and the NCM network card work on a PC over a socket. **The driver for the radio's OTG controller is missing** | requests and interfaces: measured on a real car [7]; USB, CDC and NCM documents |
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
| Lowering the main sound, night, limited interface, Siri button, the car's position | missing | |
| Drawing, sound output, touch, wheel keys in the radio | missing; the functions have the shape of those in `android-auto/aa.h`, see "To share" | |
| FairPlay | not here and not planned. No source reports that CarPlay asks for it; a phone that does gets "404" | |

Run in the emulated radio (2026-12-25): the program built with the radio's compiler went from the first byte to "genuine" with both
kinds of test chip, over the radio's own USB stack and the virtual phone of the Android Auto tests. The RFC numbers, the recorded
bytes and 300 rounds of nonsense passed there too. It needs a real folder for `--state`: the radio's `/tmp` has neither folders nor
`rename()`. Of the cable's parts, blocks, requests, roles, lwIP and Bonjour stood 2000 rounds of nonsense there, and the whole receiver with
the PC's driver starts and waits for its phone, with 220 KB of code and 1 MB of data. **No session by cable has run in the radio yet**: that
needs the driver, and a USB port in the emulator that can be a device.

## Build and test on a PC

    python3 tests/test_carplay.py                # 40 s; needs gcc, OpenSSL's headers, Python's cryptography
    python3 tests/test_carplay_usb.py            # the same sessions and more by the USB cable, 35 s

By hand, in a folder of its own:

    P="CARPLAY/{main,host,session,media,info,plist,pair,crypto,accessory,iap2,chip,chip_test}.c CARPLAY/monocypher/*.c"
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

For the radio: the same files with `chip_qnx.c` instead of `chip_test.c`, without `CP_TEST_CHIP`, a platform instead of `host.c` and a driver
instead of `usb_wire.c`. Neither exists yet. `tests/cp_usb.c` is a small platform for tests: only iAP2, over Android's accessory mode.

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
                          `-------- media.c --- video_data(), sound_data(), mic_open() ... of the platform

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

    usb_wire.c (a socket) or a driver to be written --- role.c     who is USB host
                                                    `-- gadget.c   the radio as a device; ncm.c: Ethernet frames in blocks
                                                          `-- net_usb.c   lwIP, Bonjour (mdns.c), and connections for the parts above

- **A driver** fills in the ten `port_` functions of `usb.h` and reports with `role_found()`, `role_answer()`, `role_left()`, `role_bus()`,
  `gadget_setup()` and `gadget_done()`. Everything else is the same on the radio and on a PC.
- **The change**: a device of Apple's with a number 12xx is asked C0 53 ("can you?"), 40 40 (it may charge) and 40 51 with 1 ("change"). It
  leaves the bus, the radio becomes a device, and the phone comes back as the host. Requests and answers are measured [4][7].
- **Its limits are ours**, no source gives an iPhone's: 3 s to leave the bus after its "yes", 10 s to come and choose the configuration, 3 s of
  silence of the bus count as unplugged (the radio feeds the cable, so it cannot see the plug itself), three tries. Each way out leads back
  to the host role. A phone that says no stays an ordinary device for the radio's other programs, and is asked again when it was
  unplugged. If somebody pulls the plug in the middle of the change, the next phone may have to wait those 10 s.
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

### To share with Android Auto

The decoder and its window (`video_qnx.c`), sound output and microphone (`sound_qnx.c`), touch, and `radio.lua` (source, wheel keys,
camera, gear, light). To change for it: sample rates as functions, not constants; full-range colour (Apple's slides [1]);
the picture's size. Nothing in `android-auto/` was changed yet.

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
   must then be a device with an iAP2 interface and an NCM network card [1][4]. All that is written but the driver for the device role of the
   OMAP3730's OTG controller; the firmware has only one for the host role. Whether the board lets it (its ID signal) only a real radio tells.
2. **The hub** in many cars (85 %): replaced or bypassed. In way B neither is needed, but its own steps are, and message 4301.
3. **Network**: written (see "By cable"); whether an iPhone likes it is open.
4. **The missing members of the identification** (certain that they are missing; that an iPhone insists on them: 90 %).
5. **The genuine chip**: which kind the radio has is not known. The stock driver takes only protocol 1 and 2; protocol 1 is not supported here.
   Whether an iPhone accepts the certificate of *this* radio for CarPlay, which it was never made for: open, nobody can say without trying.
6. **`/info`**: an iPhone gives no reason when it leaves. The likeliest place for a long search (70 %).
7. **640x480**: not among Apple's public sizes (800x480, 960x540, 1280x720, 1920x720 [1]). `--size 800x480` asks for a listed one; the
   radio must then shrink the picture to 640x384. Which one an iPhone takes: open.
8. **Speed**: Apple asks for H.264 High Profile with at least 30 pictures a second [1]. Measured for Android Auto in Baseline only; it should fit
   (guess), 60 will not. Opening the sealed pictures costs little: 25 MB a second in the emulator, and a stream has well under 1.
9. **Microphone**: Apple's slide asks for at least 24 kHz [1], the Android Auto receiver opens the VP4's at 16 kHz.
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
the ID signal high, a driver of our own gets the device role at once. With it low, a session makes the radio the host, and only the role change of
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
