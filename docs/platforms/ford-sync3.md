# Ford SYNC 3

**Sources.** "Firmware" means the boot loader, start scripts, drivers and configuration of the Ford package NU5T-14G381-AE (SYNC 3.4 build 26057). No board was opened, and **nothing on this page was tested on a car**. "Emulator" means: seen with that unmodified firmware running in [QEMU](../../src/ford/README.md), with a car whose messages were made up from what the firmware decodes. *Not verified* means that nothing reliable was found.

## Variants

The hardware variants are model-year generations of the APIM (the SYNC 3 computer). "3.4" is a software version, not a hardware version; earlier versions of this page used it, and "2.0", as names of two APIMs.

| Spec | Value | Source |
|------|-------|--------|
| Manufacturer | Panasonic | firmware: board name `Pasa-Ford-Sync3` |
| SoC | TI OMAP5432 (not a DRA7xx) | firmware: startup program, OMAP5 drivers, `graphics/omap5430ES2_0` |
| Architecture | Dual ARM Cortex-A15; 1.5 GHz in the variants marked so, 1.0 GHz reported at boot for a MY17 non-navigation variant | firmware: variant table of the boot loader, startup output in the emulator |
| GPU | PowerVR SGX544, plus a Vivante 2D core | part of the SoC; firmware: PowerVR and `vivante-omap5430` drivers |
| OS | QNX 6.5.0 | firmware: boot image |
| Storage | eMMC, 8, 16, 32 or 64 GB | firmware: variant table |
| RAM | 1 or 2 GB | firmware: variant table |
| Display | 8-inch module: 800x480. Other modules (6, 10 inch, also portrait) are supported, sizes not verified | firmware: picture size set by the stock driver in the emulator, touch configurations `SDM6`, `SDM8`, `SDM10` |
| FM Tuner | Not in the APIM. Tuner and amplifier are in a separate audio unit (ACM) on the car's CAN bus; chip not verified | firmware: tuner requests and ACM status go over CAN (`VS_CANShadow`) |
| Bluetooth | TI WiLink 8 (WL1873) | firmware: Bluetooth scripts `WL1873_*.bts`; BT version not verified |
| WiFi | TI WiLink 8 (WL18xx), 2.4 GHz and 5 GHz configurations, WiFi Direct configuration present | firmware: `devnp-ti18xx_omap5`, `tiwlan_18xx_*.ini`, `p2p_ti18xx.conf`; whether 5 GHz is fitted on every unit is not verified |
| Audio codec | Cirrus Logic CS4234 | firmware: `AudioDriver` checks this chip's ID and sets its registers |
| USB | One USB 3.0 host port of the SoC, behind a hub in the car's media module | firmware: `devu-hcd-omap5-xhci`, `allowed_hubs.xml` |
| Wireless AA | **No** in 3.4 build 26057: Android Auto starts over USB only | firmware, [see below](#android-auto-usb-only); Ford support describes a USB cable for SYNC 3 and wireless use for SYNC 4 ([FAQ](https://www.ford.com/support/how-tos/sync/getting-started-with-sync/android-auto-frequently-asked-questions/), read as a search extract, the page refused direct access) |

Variants in the boot loader's table:

| Generation | Without navigation (RAM/eMMC) | With navigation (RAM/eMMC) |
|------------|-------------------------------|----------------------------|
| MY16 | 1GB/8GB, 1GB/16GB, 2GB/8GB | 2GB/32GB, 2GB/64GB |
| MY17 | 1GB/8GB, 1GB/16GB | 2GB/32GB, 2GB/64GB |
| MY18.5 | 1GB/16GB, 2GB/16GB | 2GB/32GB, 2GB/64GB |

## Models Affected (unverified)

- Ford Focus 2016-2018
- Ford Fusion 2016-2020
- Ford Escape 2017-2019
- Ford Edge 2016-2020
- Ford Explorer 2016-2020
- Ford Mustang 2016-2020
- Ford F-150 2016-2020
- Ford Ranger 2019-2020
- Lincoln MKZ/Continental 2017-2020

## FM: three separate settings

Whether a SYNC 3 car can tune European FM is not one setting but three, in two boxes. They do not follow each other.

| Setting | Where | Decides | Basis |
|---------|-------|---------|-------|
| Tuner region, from the country code | APIM, configuration values 42 and 43 | Range, step and decimals of the *Direct Tune* keypad | Firmware table, **measured** in the emulator |
| Tuner market, RDS or not | APIM, configuration value 35 | Whether there is a *Direct Tune* button at all, or a TA button and the station's name | Firmware (`FMScreen.qml`), **measured** in the emulator |
| Region of the radio itself | ACM, a separate box with tuner and amplifier | What is received, the step of seek, de-emphasis | **Inferred**: the APIM has no tuner and only sends the frequency over CAN. No ACM and no ACM firmware was examined |

The APIM's own table (firmware, `HMI_AL`):

| Region | FM (MHz) | Step (kHz) | AM (kHz) | Step (kHz) | Shown as |
|--------|----------|------------|----------|------------|----------|
| North America, and any unknown country | 87.9–107.9 | 200 | 530–1710 | 10 | 98.1 |
| Europe and Gulf | 87.5–108.0 | 50 | 531–1620 | 1 | 95.35 |
| Asia, Australia, Africa | 87.5–108.0 | 50 | 522–1710 | 1 | 95.35 |
| South America | 87.5–108.0 | 100 | 530–1710 | 10 | 98.1 |
| Japan | 76–90 | 100 | 522–1629 | 9 | 80.0 |

### Measured (unmodified firmware in the emulator)

| Country | RDS market | Button | Shown | Direct tuning |
|---------|------------|--------|-------|---------------|
| US | 0 | Direct Tune | 98.1 | 87.9–107.9 in 200 kHz steps |
| Germany | 0 | The same button, named "Frequency" | 88.80 | 50 kHz steps; 95.35 was typed and sent |
| Germany | 1 | TA | The station's name | None on this page |

- The APIM sends the frequency on the bus in steps of 50 kHz from 76 MHz, in every region. So the bus is not what limits a car to the American grid.
- The APIM reads its new region at the second start after a change, not at the first.

### Inferred, not measured

- An American ACM may refuse or round a European frequency that the APIM sends, and seek in 200 kHz steps. Nothing in the APIM's firmware can change that. So the APIM's country alone would change the keypad and not the reception.
- De-emphasis (75 or 50 µs) belongs to the ACM too.
- That the ACM has a tuner region setting of its own comes from a public [CyanLabs post](https://community.cyanlabs.net/t/installation-of-row-nng-maps-on-na-32gb-sync-3-apim/3817), which is about maps. It does not mention FM, and what the setting does to reception was not found anywhere.
- Installing European APIM software would not change the radio, as it has no part for the ACM.
- The sound of the radio stays in the ACM. Measured: while FM plays, the APIM starts none of its sound links. So the APIM cannot correct de-emphasis either.

Changing a car's configuration can have legal and safety effects. This page describes how the software works and is not a guide to do so.

## Android Auto: USB only

Evidence from the unmodified firmware, 3.4 build 26057. No real phone was used.

### Observed (firmware running in the emulator, with virtual phones)

| Test | Result |
|------|--------|
| A paired Bluetooth phone lists all services of the radio | Hands-free, audio sink, remote control (three classes) and message notification. No other |
| The phone asks for the wireless Android Auto service by its UUID | None: the radio returns an empty list |
| Services that the radio looks for in the phone | Hands-free, music, remote control, contacts, messages, serial port, object push, network access, device ID. None for Android Auto |
| A phone with accessory mode (AOA 2) on USB | The radio starts accessory mode by itself, sets up video at 800x480 and sound, opens the USB pipes and sends its first packet. The virtual phone has no Android Auto, so the test ends there |

### Found by reading the programs

| Looked for | Found |
|------------|-------|
| The Bluetooth service that starts wireless Android Auto, by its UUID `4de17a00-52cb-11e6-bdf4-0800200c9a66` | In none of 34,860 files, in any byte order or as text. The same search does find the UUIDs of AppLink and of Apple's iAP2 |
| Another way than USB in the Android Auto program, `MM_GalService` | None. Its only transport is `UsbTransport`; it uses no network sockets, and has no text about WiFi |
| How a session starts | Only by a phone on USB that is put into accessory mode (AOA 1 or 2). Bus and device number of the USB port are part of the call |
| The `wireless_mode` field in the projection database | Written and read back, but no program ever sets it, and nothing depends on it |
| A switch in the configuration | One for Android Auto as a whole; none for wireless |
| Texts and pages in the user interface | None about wireless projection |
| WiFi Direct, access point | WiFi Direct is there for the network settings, not for projection. An access point program (`hostapd`) is included, but nothing starts it |

So the WiFi chip could be used for it, the software has no part that does. That an earlier version, or 3.4.20196, "adds wireless AA" has no source.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| SYNC3-FM-001 | High | US FM odd-only frequencies (200kHz step) | None known. Three settings in two boxes, [see above](#fm-three-separate-settings) |
| SYNC3-WAA-001 | Medium | No wireless AA, [see above](#android-auto-usb-only) | External USB adapter (not tested) |

## Firmware

| Version | Region | Date | Notes |
|---------|--------|------|-------|
| 3.4.26057 | Not stated | 2026-02 (build date) | Examined; source: `Version.inf` |
| 3.0.19205 | US | 2016-01 | Early SYNC 3 |
| 3.4.20196 | US | 2020-01 | "Adds wireless AA" was claimed here; no source, see above |
| 3.4.21194 | US | 2021-06 | Not the final build (26057 is later) |
| 3.4.21194_EU | EU | 2021-06 | "Fixes FM" was claimed here; no source, and the tuner is not in the APIM |

All rows but the first are unverified.

Sources: [ford.com/support](https://www.ford.com/support/), [CyanLabs](https://cyanlabs.net/)
