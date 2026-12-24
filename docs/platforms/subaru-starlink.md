# Subaru STARLINK

> Only the **Gen 3.0 "High"** unit was examined, from its firmware. The Gen 3.0 Base and Mid units, Gen 3.1 and Gen 4 were not: for those, read every value marked *unverified* as a lead, not a fact.

## Variants

### Gen 3.0 (Harman, 2017-2018)

**Sources.** "Firmware" below means the update package Rel_A2.20.07.20 for the High unit, North America: boot files, driver names and command lines, configuration files. "Emulator" means that this unmodified software was installed by its own updater and started in an emulator. Only for preparing the blank storage before that was a start script of the boot image replaced; that image was not installed. No board was opened. "Bulletin" is [Subaru service bulletin 15-211-17R](https://static.nhtsa.gov/odi/tsbs/2020/MC-10185086-0001.pdf) (revised 2020-12-18), which names Harman, the models and this software version.

| Spec | High (navigation) | Source |
|------|-------------------|--------|
| Manufacturer | Harman | bulletin |
| SoC | TI DRA74x ("Jacinto 6"), 2x Cortex-A15 | firmware |
| GPU | PowerVR SGX544 | part of that SoC |
| OS | QNX 6.6 | firmware |
| Storage | eMMC, 16 GB or 32 GB | firmware (the format script knows both) |
| RAM | 2 GB in the emulator, not checked on a board | — |
| Display | 8.0-inch, 800x480 | bulletin; firmware |
| Car controller | Renesas RH850 | firmware |
| FM/AM tuner | Silicon Labs Si479xx, up to three chips | firmware: `dev-silabs_B0`, tuner settings; exact type not verified |
| WiFi | Broadcom BCM4339 | firmware file of the chip |
| Bluetooth | Broadcom BCM4339, on a serial port | firmware: loads this chip's patches |
| Android Auto, CarPlay | Yes, by USB cable | firmware; Android Auto only begun in the emulator, see below |
| **Wireless Android Auto** | **No** | firmware, see below |

The bulletin also lists two units that were not examined: Base (6.5-inch) and Mid (8.0-inch, no navigation). They get other update files.

The former values of this page for Gen 3 (NXP i.MX6, 1 GB RAM, NXP TEF6686, BCM4356) had no source and are wrong for the High unit, except that the RAM is not verified.

**Gen 3.1** is a different unit, fitted from model year 2019. The bulletin says that Gen 3.0 files must not be installed on it. It was not examined.

### Gen 4 (2023+, *unverified*)

From early web research; no firmware was examined and no source is cited.

| Spec | Value |
|------|-------|
| SoC | Qualcomm SA8155P (*unverified*) |
| OS | Android Automotive (*unverified*) |
| Storage, RAM | 64GB UFS, 6GB LPDDR4X (*unverified*) |
| Display | 11.6-inch, 1920x1080 (*unverified*) |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth, WiFi | QCA6390 (*unverified*) |
| Wireless AA | Yes (*unverified*) |

## Models

Gen 3.0, from the bulletin: Impreza 2017-2018, Crosstrek 2018, Legacy and Outback 2018, BRZ 2018 (High unit only).

Gen 4, *unverified*: Outback 2023+, Crosstrek and Impreza 2024+, Forester 2025+.

## FM Region

This section is about the Gen 3.0 High unit with software Rel_A2.20.07.20 (North America package).

**How this was measured:** the unmodified software ran in an emulator, with emulated tuner chips and invented stations. It was started once in a car that says it was built for the United States and once in one built for Europe; nothing else was different. **Nobody has tested any of this on a car or on a real radio.**

**One firmware serves all markets.** The market comes from the car: its instrument cluster names it. The North America package holds the complete European settings, and with a European cluster it ran as a European radio.

| | Car for the United States | Car for Europe |
|---|---|---|
| FM band | 87.7–107.9 MHz | 87.5–108.0 MHz |
| FM step (seek, tuning knob) | 200 kHz (both tried) | 100 kHz (seek tried) |
| 98.4 MHz | not reached by seek or knob | found by seek and by keypad, station name shown |
| Frequency keypad on the radio page | no | yes, every tenth from 87.5 to 108.0 |
| AM | 530–1710 kHz, step 10 | 522–1629 kHz, step 9 |
| Programme type names | US table (RBDS) | European table (RDS) |
| Buttons on the radio page | Scan, HD Radio | AF, TA, station list, autostore |
| De-emphasis | 75 µs (inferred) | 50 µs (inferred) |

The de-emphasis is inferred: the software gives the tuner chip a different value for each market, but no file says which value means which time. The sound itself was not measured.

### A US car with European stations

With invented stations on 87.5, 94.3, 98.4, 102.2 and 108.0 MHz:

- Set to the United States, seek stopped only at 94.3 MHz, upwards and downwards. It stepped over the stations on even tenths; 87.5 and 108.0 are outside its band. Its radio page has no keypad.
- Station name and radio text of 94.3 were right. The programme type was named from the wrong table: "Information" appeared as "Sport".
- AM stations on the European 9 kHz grid, 999 and 1008 kHz, were not found.
- Set to Europe, seek stopped at all five FM stations and at both AM stations.

This is a finding about the software in an emulator, **not a method for a car**. Not covered by the test: the tuner circuit and antenna of a real unit, HD Radio, the real chips, and how the rest of the car reacts.

> **Warning.** The market is part of the car's own configuration, and what else depends on it was not examined. Changing vehicle or immobiliser configuration can stop the car from starting, change safety functions, end the warranty or approval, and be illegal in some countries. This page describes no way to do it and does not recommend it.

## Wireless Android Auto

Not present in the Gen 3.0 High software. Its Android Auto component has one transport, USB; no part of the phone projection software or its configuration names a wireless one for Android Auto. There is code for wireless CarPlay, but whether it can be used was not tested.

Two findings agree. Reading the software gave the statement above. In the emulator an invented phone was paired with the unit and asked for its Bluetooth services: hands-free, music and several app services were there, "Android Auto Wireless" (the service that phones look for) was not.

By cable, the unit began Android Auto with an invented phone in the emulator: it switched the phone to accessory mode and sent the first message, the version request. The invented phone does not answer, so no Android Auto picture was seen.

The answer does not depend on the WiFi chip or on a lock of WiFi Direct, as this page said before; that statement had no source.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| SUB-FM-001 | High | Gen 3.0 in a US car: 200 kHz FM steps, even tenths cannot be tuned | None known for a car |
| SUB-WAA-001 | Medium | Gen 3.0 High: Android Auto by cable only | External wireless adapter (not tested here) |
