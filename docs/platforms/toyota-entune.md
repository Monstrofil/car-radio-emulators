# Toyota Entune / Audio Multimedia

> **Unverified page.** Entune 3.0 and Audio Multimedia come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess.

## Variants

### Entune 3.0 (2018-2022)

| Spec | Value |
|------|-------|
| SoC | Renesas R-Car E2 (*unverified*) |
| Architecture | Dual ARM Cortex-A7 |
| OS | Linux (custom) |
| Storage | 16GB eMMC |
| RAM | 1GB DDR3 |
| Display | 8-inch / 10.1-inch, 1280x720 |
| FM Tuner | Not verified (was "Silicon Labs Si4769", no source) |
| Bluetooth | Marvell 88W8897 (BT 4.0) — A2DP, HFP, AVRCP, PBAP |
| WiFi | Marvell 88W8897 — 802.11ac, NO WiFi Direct, partial 5 GHz |
| Wireless AA | **No** |

### Audio Multimedia (2022+)

| Spec | Value |
|------|-------|
| SoC | Qualcomm SA8155P (*unverified*) |
| Architecture | ARM Cortex-A76 + A55 |
| OS | Linux (custom) |
| Storage | 64GB UFS |
| RAM | 8GB LPDDR4X |
| Display | 8-inch / 12.3-inch / 14-inch, 1920x1080 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | QCA6390 (BT 5.1) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6390 — 802.11ax, WiFi Direct, dual-band |
| Wireless AA | **Yes** |

## Models Affected

### Entune 3.0
- Toyota Camry 2018-2022
- Toyota Corolla 2019-2022
- Toyota RAV4 2019-2022
- Toyota Highlander 2020-2022
- Toyota Tacoma 2020-2022
- Toyota Tundra 2018-2021
- Lexus ES/RX/NX 2018-2022

### Audio Multimedia
- Toyota Camry 2023+
- Toyota Corolla 2023+
- Toyota RAV4 2023+
- Toyota Tundra 2022+
- Toyota GR86 2024+
- Lexus RX/NX/TX 2023+

## Notes

- Entune App Suite was discontinued October 2023
- No known FM region fix for Entune 3.0
- Audio Multimedia FM is software-configurable (unverified)
- Marvell 88W8897 WiFi chip lacks WiFi Direct firmware, making wireless AA impossible on Entune 3.0

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| TOY-FM-001 | High | US FM step on Entune 3.0, no known fix | None |
| TOY-WAA-001 | Critical | No WiFi Direct on Entune 3.0 | Upgrade to Audio Multimedia or use external dongle |
