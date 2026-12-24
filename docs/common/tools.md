# Community & Diagnostic Tools

## By Platform

### Ford SYNC 3

| Tool | Purpose | Link |
|------|---------|------|
| FORScan | OBD2 scanner + As-Built editor. Can change region coding in the as-built data (effect on FM unverified) | [forscan.org](https://forscan.org/) |
| CyanLabs Syn3 Updater | Cross-region SYNC 3 firmware flashing, downgrades/upgrades | [cyanlabs.net](https://cyanlabs.net/) |

**Region coding via FORScan** ([CyanLabs guide](https://community.cyanlabs.net/t/installation-of-row-nng-maps-on-na-32gb-sync-3-apim/3817)):
- APIM (7D0), block 7D0-02-01: country code
- ACM (727), block 727-04-01: tuner region, 3 = Europe. The tuner is in the ACM, not in the APIM
- What this does to the FM step, de-emphasis and RDS is unverified

### Mazda Connect

| Tool | Purpose | Link |
|------|---------|------|
| MZD-AIO-TI | All-in-one tweaker: region, SSH, AA enablement, UI mods | [mazdatweaks.com](https://mazdatweaks.com/) |
| miatafy.com | Community firmware/tweaks archive | [miatafy.com](https://miatafy.com/) |

**Note:** the tuner is in a separate unit (TAU). Whether it differs between US and EU cars is not known ([details](../platforms/mazda-connect.md)).

### VW / Audi / Skoda (MIB2/MIB3)

| Tool | Purpose | Link |
|------|---------|------|
| ODIS (official) | VW dealer diagnostic tool, region coding | Dealer-only |
| VCP (VAG-COM Pro) | Aftermarket coding tool | Various vendors |
| Mr-MIBonk M.I.B. | Community FEC/firmware analysis and tooling | [GitHub wiki](https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki) |
| mibvault.com | Community firmware archive | [mibvault.com](https://mibvault.com/) |

**MIB3 note:** Features gated by SFD (Software Feature Delivery) — some require paid license activation.

### Stellantis (FCA) Uconnect

| Tool | Purpose | Link |
|------|---------|------|
| AlfaOBD | OBD2 diagnostic + region coding for Stellantis vehicles | [intouchgse.com](https://www.intouchgse.com/) |

**AlfaOBD FM region change:** on a US VP4 it does not give European FM. With the destination code changed alone, the tuner software does not start ([measured in an emulator](../uconnect/vp3-vp4-vpr4-harman.md#fm-region-issue), not on a car). Changing vehicle configuration can also have legal and safety effects.

From user reports, radio model unclear:
- Path: BodyComputer (BCM) → ECUConfig 3 → Country of Destination → Germany
- Reported effect: EU frequencies can be tuned, but FM is silent
- Workaround: Revert to USA to restore audio
- The former advice to flash EU firmware instead is unverified

### Hyundai / Kia

| Tool | Purpose | Link |
|------|---------|------|
| Open-HMG | USB hack to enable wireless CarPlay/AA on Gen5W | [GitHub](https://github.com/Open-HMG/hmgapi-wireless-cp-aa) |

### GM (Chevrolet / Buick / GMC / Cadillac)

No known community tools for FM region change. GM systems (IO6, IOS) have no documented region coding path.

### Subaru

No known community tools for region change or feature enablement. What decides the FM region of the Gen 3.0 High unit is described in [Subaru STARLINK](../platforms/subaru-starlink.md#fm-region).

### Toyota / Lexus

No known FM region fix for Entune 3.0. That Toyota Audio Multimedia (2022+) is software-configurable via dealer tool is unverified.

## Generic / Cross-Platform

| Tool | Purpose | Link |
|------|---------|------|
| OpenAuto | Open-source Android Auto head unit on Raspberry Pi | [GitHub](https://github.com/opencardev/openauto) |
| aa-proxy-rs | USB-to-wireless Android Auto bridge (Rust) | [GitHub](https://github.com/aa-proxy/aa-proxy-rs) |
| AAWireless | Commercial wireless AA dongle | [aawireless.io](https://aawireless.io/) |
