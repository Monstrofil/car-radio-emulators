# An Android telephone for Android Auto

`phone/vp4r-phone` makes and runs a virtual Android telephone. It is meant for the
genuine Android Auto app, which `vp4r-vm --android-auto 127.0.0.1:5277` calls
([android-auto.md](android-auto.md)). Neither the app nor anything else of Google's is
in this repository: `build` makes a plain Android 14, and its user adds
[Google's part](#google-play-services-and-android-auto).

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

It needs Docker, `/dev/kvm`, `curl`, `ssh` and Python 3. Disk, keys and tools are in
`~/.cache/vp4r-phone`, or in `VP4R_PHONE_HOME`. Whoever installs apps there or signs in
has their data in that folder: it is private.

The first start inside `build` fetches much from the internet. If that fails, `build` once
more: it begins again with a new disk, and keeps what was downloaded on the computer.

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
| ARM programs | Redroid's image has `libndk_translation`; Android Auto runs with it |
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

## Google Play services and Android Auto

Who does this accepts Google's terms: those of the Android SDK for the image, those of the
apps for the apps. Nothing of it may be passed on. No account is needed, and none was used.

```sh
./vp4r-phone google                 # once; 1.4 GB from dl.google.com
./vp4r-phone app FILE               # the Android Auto app, which you have downloaded
./vp4r-phone adb shell am start -n \
    com.google.android.projection.gearhead/.companion.settings.DefaultSettingsActivity
./vp4r-phone screen                 # what can be tapped, and where
./vp4r-phone adb shell input tap X Y
./vp4r-phone server                 # after each start of Android and after each session
```

1. `google` takes four apps out of the Android 14 image that Google publishes for its
   own emulator (`google_apis_playstore`, x86_64, r14): Play services, the Services
   Framework, the Play Store and the stub of Android Auto. It compares the image with the
   checksum in Google's list and the apps with the digests of Google's signing
   certificates, and puts them into the system of the telephone. Only there do they get
   the rights they have on a real one.
2. The app itself is not in that image. [APKMirror](https://www.apkmirror.com/apk/google-inc/android-auto/)
   has the versions; it answers programs with a test for humans, so download it in a
   browser, a **current** version, for x86_64 or arm64-v8a. `app` takes an `.apk` or a
   bundle (`.apkm`, `.apks`), installs it only if it is signed with Google's key for
   Android Auto, and picks the parts for this telephone. The same digest is in the
   permission files of Google's own image.
3. In the app's settings, at the very end, tap "Version" ten times or more and allow the
   development settings. This stays. `server` then chooses "Start head unit server" in the
   menu and forwards port 5277.

What the app was seen to demand (15.1.653424 and 18.1.664404 for arm64-v8a, 2026-12-24):

| | without it |
|---|---|
| Google Play services | not tried without |
| the Play Store | the app answers the car's version and then nothing: "requires the Google Play Store, but it is missing", "GMS not available!" in its log |
| the role "automotive projection" | the app crashes when a car connects. Android gives the role only to the app that the system's configuration names. Google's images do that; Redroid does not, and `overlay/` does it here |
| a current version | the car refuses the certificate in an old app, see [android-auto.md](android-auto.md) |
| Google Text-to-speech | the first setup stops at "Download apps from Google Play" |
| notification access | the setup stays at its first page and asks for nothing; "Timed out while getting permissions" in its log |
| `RECORD_AUDIO` for the Google app | the Assistant opens, but the microphone does not. `pm grant com.google.android.googlequicksearchbox android.permission.RECORD_AUDIO`, or allow it in Android's settings |
| Bluetooth, an account | not demanded; the app keeps trying to switch Bluetooth on, which this telephone does not have |

- Its ARM code runs, translated by Redroid. A build for x86_64 was not tried.
- `server` ends the app first: after a session that failed, the server still listens, but
  does not answer.
- 15.1 has a newer signing key of Google. `app` looks for the older one, which must be there
  too, with a valid signature for the older Androids.

### The first setup

Android Auto begins it on the telephone when a car has accepted the app. It needs three
more apps of Google, installed with `vp4r-phone adb install FILE`. Sources that give them
to a program (2026-12-25), each file checked with `apksigner` for Google's key:

| app | version | from |
|---|---|---|
| Speech Recognition & Synthesis, `com.google.android.tts` | 20251028, arm64 | NikGapps, addon GoogleTTS for Android 17 |
| Google, `com.google.android.googlequicksearchbox` | 17.32, arm64 | NikGapps, addon GoogleSearch for Android 17 |
| Google Maps, `com.google.android.apps.maps` | 26.34, x86_64 | Google's emulator image for Android 17 (37.2), `product/app/Maps` |

The copy of text-to-speech in the Android 14 image is too old: Play Protect blocks it.
Whether the setup demands Maps and the Google app was not tried.

1. Start the telephone, its server and the radio.
2. "Welcome to Android Auto": its owner reads the terms, chooses under "Manage" what may
   be sent to Google, and continues.
3. Give the app notification access, which this telephone does not do by itself:
   `cmd notification allow_listener` with
   `com.google.android.projection.gearhead/com.google.android.gearhead.notifications.SharedNotificationListenerManager$ListenerService`
   in a shell of the telephone, with the `$` quoted. Then the setup closes.

### Apps for a test

From [F-Droid](https://f-droid.org), without an account; each file compared with the checksum and
the signer in F-Droid's signed index:

| app | for |
|---|---|
| VLC 3.7.2 | media. Android Auto shows it after "Unknown sources" is switched on in its development settings |
| Organic Maps 2026.12.02 | guidance, on the telephone's own screen only: Android Auto takes navigation apps from Google Play alone |
| RHVoice, with a voice that it downloads | speech. Google's own speech program crashes in this telephone when it speaks with the downloaded English voice; the cause was not looked for |

eSpeak from F-Droid is made for an old Android; Play Protect refuses it.

- The voice instructions of Organic Maps are off after its first start; the loudspeaker in
  the panel at the bottom of the navigation switches them.
- A trip needs a position: `appops set com.android.shell android:mock_location allow`,
  `cmd location providers add-test-provider gps`, then
  `set-test-provider-enabled gps true` and, once a second,
  `set-test-provider-location gps --location LAT,LON`.
- Google Maps starts on the telephone but not on the car's screen, see
  [android-auto.md](android-auto.md#a-session-item-by-item).

What others report:

- **"Communication error 8"** with an
  [emulator and Google's test head unit](https://stackoverflow.com/questions/70847485),
  cause not found there. Here it was the car's refusal.
- An emulator with a side-loaded arm64 build of 16.2 works with Google's test head unit
  ([helw.net, March 2026](https://helw.net/2026/03/07/running-android-auto-on-an-emulator/)).
- "Communication error 17": permissions are missing
  ([aa4mg](https://github.com/sn-00-x/aa4mg)).
- Redroid is not a device that Google has certified, and says so (`userdebug`, `test-keys`).
  The Play Store may refuse a sign-in until its owner registers the device with Google.
