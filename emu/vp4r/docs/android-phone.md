# An Android telephone for Android Auto

`phone/vp4r-phone` makes and runs a virtual Android telephone. It is meant for the
genuine Android Auto app, which `vp4r-vm --android-auto 127.0.0.1:5277` calls
([android-auto.md](android-auto.md)). Neither the app nor anything else of Google's is
in it or in this repository: it is plain Android 14.

```sh
cd emu/vp4r/phone
./vp4r-phone build                          # once: 900 MB of downloads, 4 GB on the disk
./vp4r-phone start                          # returns when Android has started
./vp4r-phone adb exec-out screencap -p > screen.png
./vp4r-phone adb shell input tap 540 900
./vp4r-phone adb forward tcp:5277 tcp:5277
./vp4r-phone status
./vp4r-phone stop
```

It needs Docker, `/dev/kvm`, `curl` and `ssh`. Disk, keys and tools are in
`~/.cache/vp4r-phone`, or in `VP4R_PHONE_HOME`. Whoever installs apps there or signs in
has their data in that folder: it is private.

## How it is built

[Redroid](https://github.com/remote-android/redroid-doc) is Android in a container. It
wants a privileged container and the kernel's binder module, and neither should be
asked of the computer. So there is a virtual machine between:

| layer | |
|---|---|
| container on the computer | official `ubuntu:24.04`; QEMU from Ubuntu's packages runs in it as an ordinary user, without capabilities, with a read-only system and only `/dev/kvm`; 6 GB and 4 processors at most |
| virtual machine | Ubuntu 24.04's cloud image, checked by its SHA-256; Ubuntu's Docker and binder module |
| Android | `redroid/redroid:14.0.0_64only-240527`, fixed by its digest; privileged, but only inside the machine |

- Three ports, all on 127.0.0.1: adb of the telephone (5565), ssh to the machine around it
  (2265), the adb server (5038, so an adb of yours is not disturbed). `VP4R_PHONE_ADB`,
  `VP4R_PHONE_SSH` and `VP4R_PHONE_ADB_SERVER` change them.
- `build` makes a key for adb and one for ssh. Android takes no other adb key
  (`ro.adb.secure=1`; Redroid's own setting is to ask for none).
- The telephone can reach the internet, and through Docker's network whatever the computer
  offers to its containers.
- The Docker in the machine has a network of its own, 192.168.231.0/24. With the usual
  172.17.0.0/16 on both sides nothing could connect: QEMU passes on the caller's
  address, the outer 172.17.0.1, and the machine sent the answers to itself.

## What was measured (2026-12-24)

| | |
|---|---|
| Android | 14 (API 34), `x86_64,arm64-v8a`; boot completed 22 to 36 s after `start`; what is stored survives `stop` and `start` |
| ARM programs | Redroid's image has `libndk_translation`; not tried with a program |
| screen | 1080x1920; screenshots, swipes and taps work, seen in the Settings app |
| H.264 | Android's software encoder `c2.android.avc.encoder`, through MediaCodec: `screenrecord` at 800x480 with movement gave 105 pictures in 7.6 s, Constrained Baseline, and ffmpeg decoded them. How many it can do at most was not measured |
| sound | there is no sound card. Android's audio service has a loudspeaker, a microphone and the "remote submix" with which apps take sound from other apps. An audio file was played: 159488 frames written. Nobody hears the loudspeaker; recording was not tried |
| `adb forward` | with an echo on the telephone's 127.0.0.1:5277, `guest/aa_relay.py` calling as it does for the radio: 20 MB there and back, the same bytes, 0.6 s |
| idle | 1 to 2 % of one processor, 2.4 GB for the whole container |

Bluetooth does not work: Redroid's simulated controller and Android's Bluetooth service
crash twice after each start, and then Android leaves it. There is no telephone network,
no Wi-Fi network and no USB. The picture is drawn by the processor; no GPU is used.

The echo test, for repeating it: `./vp4r-phone adb shell toybox nc -s 127.0.0.1 -p 5277 -L cat`,
then the `forward` above.

## What the Android Auto app needs

Read, not tried: the app was not installed here.

| | what is known | from |
|---|---|---|
| processor | There are x86_64 builds, up to version 18.2 of December 2026. No translation of ARM code is needed for the app itself | the lists of [APKMirror](https://www.apkmirror.com/apk/google-inc/android-auto/) |
| Android | The x86_64 builds since 15.9 at the latest want Android 12L (API 32). Google's help asks for Android 11, its developer page for 9. So 14 is enough | the same, [help](https://support.google.com/androidauto/answer/6348019), [developer page](https://developer.android.com/training/cars/testing/dhu) |
| an emulator | works for others: an emulator with a side-loaded arm64 build of 16.2, developer mode, "Start head unit server", port 5277. Google's test head unit was at the other end, not a car's radio | [helw.net, March 2026](https://helw.net/2026/03/07/running-android-auto-on-an-emulator/) |
| system app | Since Android 10 a small stub in the system is what makes the app a privileged one; an update goes on top. Guides for systems without it add the stub themselves | [aa4mg](https://github.com/sn-00-x/aa4mg), [android-auto-stub](https://github.com/SolidHal/android-auto-stub) |
| other apps | Google Play services: GrapheneOS names them as a requirement, users of microG get along with that. Guides also install the Google app, Maps and Speech Services, or stubs of them. Which of them the app insists on is not clear | [GrapheneOS](https://grapheneos.org/usage#android-auto), aa4mg |
| account | Google's page wants the owner signed in to the Play Store, to update the app. The guides that side-load it name no account | developer page, helw.net, [emulator guide](https://github.com/ckandroidproject/android-auto-ultimate-dev-unit) |

Google's packages for x86_64: LiteGapps has them for Android 14, MindTheGapps only up to
13. Redroid's page on building images adds such a package before building.

Where it is likely to fail:

- **"Communication error 8"**, "authentication failure": reported with an
  [emulator and Google's test head unit](https://stackoverflow.com/questions/70847485),
  cause not found. Guides mention a wrong clock and old Play services. The two sides check
  each other's certificates here, so the clocks of telephone and radio both matter.
- "This app isn't compatible with your device anymore": the version in the Play
  Store's emulator images; installing a newer build by hand helped (helw.net).
- "Communication error 17": permissions are missing (aa4mg).
- The server has to be started again after each start of Android, and after a session that
  got stuck. The screen must be unlocked, and the first connection asks for the terms and
  the permissions there.
- Our guess: the app may want Bluetooth, which this telephone does not have. The guides
  for the test head unit do not mention it.
- Redroid is not a device that Google has certified, and says so (`userdebug`, `test-keys`).
  The Play Store may refuse a sign-in until its owner registers the device with Google.
