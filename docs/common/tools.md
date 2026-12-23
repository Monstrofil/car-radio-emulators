# Community & Diagnostic Tools

## By Platform

### Ford SYNC 3

| Tool | Purpose | Link |
|------|---------|------|
| FORScan | OBD2 scanner + As-Built editor. Can change APIM region coding for FM band fix | [forscan.org](https://forscan.org/) |
| CyanLabs Syn3 Updater | Cross-region SYNC 3 firmware flashing, downgrades/upgrades | [cyanlabs.net](https://cyanlabs.net/) |

**FM region fix via FORScan:**
- Module: APIM (7D0)
- As-Built block 7D0-02-01
- Change byte to EU market code
- Also adjusts de-emphasis and RDS

### Mazda Connect

| Tool | Purpose | Link |
|------|---------|------|
| MZD-AIO-TI | All-in-one tweaker: region, SSH, AA enablement, UI mods | [mazdatweaks.com](https://mazdatweaks.com/) |
| miatafy.com | Community firmware/tweaks archive | [miatafy.com](https://miatafy.com/) |

**Note:** CMU v1 FM fix is software + hardware — the TAU (tuner board) must be physically swapped for EU part.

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

**AlfaOBD FM region change (VP3/VP4):**
- Path: BodyComputer (BCM) → ECUConfig 3 → Country of Destination → Germany
- Effect: Unlocks 100kHz FM step
- **Known bug:** FM audio may go completely SILENT. RDS data displays correctly but no sound.
- Workaround: Revert to USA to restore audio
- Recommendation: Flash full EU firmware instead

### Hyundai / Kia

| Tool | Purpose | Link |
|------|---------|------|
| Open-HMG | USB hack to enable wireless CarPlay/AA on Gen5W | [GitHub](https://github.com/Open-HMG/hmgapi-wireless-cp-aa) |

### GM (Chevrolet / Buick / GMC / Cadillac)

No known community tools for FM region change. GM systems (IO6, IOS) have no documented region coding path.

### Subaru

Closed system. No known community tools for region change or feature enablement.

### Toyota / Lexus

No known FM region fix for Entune 3.0. Toyota Audio Multimedia (2022+) is software-configurable via dealer tool.

## Generic / Cross-Platform

| Tool | Purpose | Link |
|------|---------|------|
| OpenAuto | Open-source Android Auto head unit on Raspberry Pi | [GitHub](https://github.com/opencardev/openauto) |
| aa-proxy-rs | USB-to-wireless Android Auto bridge (Rust) | [GitHub](https://github.com/aa-proxy/aa-proxy-rs) |
| AAWireless | Commercial wireless AA dongle | [aawireless.io](https://aawireless.io/) |
