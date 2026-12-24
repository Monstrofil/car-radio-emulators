# Android Auto by cable

`--android-auto` puts a virtual Android telephone into the car's USB socket:

```sh
./vp4r-vm run --android-auto stand-in           # a program of this project plays the app
./vp4r-vm run --android-auto 127.0.0.1:5277     # the genuine app, on a telephone of yours
```

Measured with USA QR40.1 (2026-12-24): with the stand-in the stock software goes as
far as the **check of the telephone's certificate**, and ends there. There was no
picture of Android Auto so far. With the genuine app, version 15.1, it ends at the same
place: the certificate in that version is out of date, [see below](#with-the-genuine-app).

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

Measured on 2026-12-24 with USA QR40.1 and Android Auto 15.1.653424, both unmodified, the
radio's clock and the telephone's both right:

| step | |
|---|---|
| version | the radio asks for 1.3, the app answers 1.7 and goes on |
| TLS handshake | completed, TLS 1.2, 1.8 s |
| the app looks at the radio's certificate | accepted, as far as can be seen: it finishes the handshake and notes the dates of the certificate, 2014-07-04 to 2046-09-22, without a complaint |
| the radio looks at the app's certificate | **refused, status -3** |
| service discovery, channels, video | not reached |

The app then says "Communication error 8 - Your car's software didn't pass Android Auto
security checks", and in its log `AUTH_FAILED_BY_CAR`.

The app's certificate was valid from 2014-07-04 to **2026-01-07**. So the refusal is most
likely right: the app is from August 2025 and was out of date by eleven months. The radio
gives the same -3 for the stand-in's certificate and no reason, so this is a conclusion,
not something it said. We do not turn the clocks back for it. What it needs is a current
version of the app, with a current certificate; that was not tried, because the site that
has it does not give it to a program.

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
