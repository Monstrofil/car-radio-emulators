# Android Auto on the Uconnect VP4

The study and the design for an Android Auto receiver on this radio. Seen with firmware 18.45.01 NA in the emulator, not
on a real radio. "Guess" marks what was not measured.

The stock firmware image stays as it is. Android Auto goes on a copy, as added files.

## What the radio has

**No Android Auto of its own**: no trace of Android Auto, CarPlay, a phone's accessory mode or an H.264 decoder in its programs,
and nothing uses the signal processor (DSP) inside the OMAP. So the receiver has to be brought along.

| Part | Finding |
|---|---|
| System | QNX 6.5.0, one Cortex-A8. The firmware reports 1000 MHz |
| Memory | 316 MB free after the start, with the emulator's 512 MB. **How much a real radio has is not known**; the start code also accepts 256 MB, which would leave about 60 MB |
| Room for files | 234 MB free in the emulator's image of the program partition |
| USB | the stock host stack with its client library `libusbdi`. A phone in MTP mode is taken by the media player's file system driver |
| TLS | OpenSSL 1.0.1l, with TLS 1.2 |
| Screen | 640x480, a compositor (`screen`) that puts windows of several programs together |
| Sound | `io-audio` with the usual QNX interface. The source is chosen over D-Bus; the source "audioApp" is the media player's input of the mixer |
| Keys | the steering wheel service sends D-Bus signals with names |
| Start of own programs | the program partition has Lua scripts in plain text that the start script runs, one of them just before the USB detection |
| Signatures | update packages are signed. No check of the files on a running radio was found, and an image with added files starts |

## What was tried in the radio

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

Not tried yet: sound, microphone, the USB library, and how the interface reacts to a window above it.

## Design

One program of our own, `aa-receiver`, and a small Lua script that starts it.

    phone --USB--> libusbdi --> frames --> TLS --> channels --+-- video --> H.264 decoder --> window
                                                              +-- sound --> io-audio
                                                              +-- touch, keys, microphone --> phone

1. It asks each new USB device whether it knows the accessory mode, and switches it over. This happens beside the media
   player's file system driver, which then loses the phone, as it would if the cable was pulled.
2. TLS with the radio's OpenSSL. **Certificate and key are two files that are named at the start.** They are not in this
   repository, and the program has none built in.
3. Video: 800x480 at 30 pictures a second, the smallest that Android Auto offers. The radio's screen is narrower, 4:3.
   The receiver tells the phone about a margin of 160 columns, so that the middle 640x480 fit the screen 1:1. If an app
   version ignores the margin, the compositor scales the whole picture, as in the test above.
4. Sound: Android Auto also sends plain PCM, so no decoder is needed.
5. The reversing camera must stay above the video. The window's place in the order is chosen for that, and tested.

### Which code

| | For | Against |
|---|---|---|
| **A. Own receiver in C, with ffmpeg's decoder** (recommended) | small, fits the radio's old compiler and libraries, licence as this repository (GPL-2.0-or-later); ffmpeg's decoder is LGPL-2.1-or-later | the protocol part is written anew |
| B. aasdk and openauto | known to work with phones | GPL version 3; needs Boost, Protocol Buffers and Qt and a newer C++ than the radio's compiler (gcc 4.7) has |
| C. The Android Auto programs of a newer radio | complete | they belong to the maker and may not be passed on. Excluded |

A is what is being built. OpenH264 (BSD licence) could replace ffmpeg's decoder; it was not tried.

### For a release

- a genuine certificate and key, from the owner of this project. The phone's app may refuse a self-signed one; there will be no way around its check;
- H.264 is covered by patents in some countries. Whether passing on a decoder needs a licence has to be cleared;
- a test on a real radio: memory, processor time, USB current for charging.
