# Android Auto by cable

`--android-auto` puts a virtual Android telephone into the car's USB socket:

```sh
./vp4r-vm run --android-auto stand-in           # a program of this project plays the app
./vp4r-vm run --android-auto 127.0.0.1:5277     # the genuine app, on a telephone of yours
```

Measured with USA QR40.1 (2026-12-24): with the stand-in the stock software goes as
far as the **check of the telephone's certificate**, and ends there. There was no
picture of Android Auto so far. The genuine app, version 18.1, passes the check and sends
its video, [see below](#with-the-genuine-app).

## First: the country

Which two of the projections a unit offers depends on the country in the car's
configuration (`ProjectionMode`, calibration item 0x1ee):

| country | `ProjectionMode` | offered |
|---|---|---|
| 16, China | 5 | CarPlay and Baidu CarLife |
| the others | 0 | CarPlay and Android Auto |

With CarLife the radio finds the telephone, asks for the accessory protocol, and then
leaves it alone. The car tells the country, as described in [tuner.md](tuner.md);
the radio stores it and uses it from its next start. So this is needed once, and then
a new start:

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
| channels | all opened: 1 is the video, 6 brings the radio's sensors |
| video | the app sends H.264 in 1280x720, 60 pictures a second, of which the radio is to show 1024x552; it draws its launcher and starts Maps. The radio confirms the first pictures and then stops, for want of the decoder: "Waiting for ack timeout, video frame dropped" in the app's log |

The session stays alive while the setup waits. Touch, sound and the microphone were not tried.

**The version of the app matters.** With 15.1.653424, from August 2025, the radio refused
the certificate, status -3, and the app said "Communication error 8 - Your car's software
didn't pass Android Auto security checks". That certificate was valid until 2026-01-07.
The one in 18.1 is valid until 2027-02-17, so a newer app will be needed after that.

For a picture another part is missing for certain: the app sends H.264 video, and the
radio decodes it in the chip's video decoder (IVA-HD), which has no model here. Its
helper, the program on IPU2 that offers `/dev/rpmsg-dce`, does run.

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
- A program that reads slowly makes the car wait. Nothing is dropped in a session.
- A session does not survive a snapshot: the telephone is unplugged after loading.
- Not modelled: sound over USB (a part of accessory protocol 2.0 that Android gave up
  with version 8), and Android Auto without a cable.
