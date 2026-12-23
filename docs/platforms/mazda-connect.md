# Mazda Connect

## Variants

### CMU v1 (2014-2019)

| Spec | Value |
|------|-------|
| SoC | Freescale i.MX6 |
| Architecture | ARM Cortex-A9 |
| OS | Linux (MontaVista) |
| Storage | 8GB eMMC |
| RAM | 1GB DDR3 |
| Display | 7-inch, 800x480 |
| FM Tuner | Region-specific TAU board |
| Bluetooth | TI WL1271 (BT 2.1) — A2DP, HFP, AVRCP |
| WiFi | TI WL1271 — 802.11b/g/n, 2.4 GHz only, NO WiFi Direct |
| Wireless AA | **No** |

### CMU v2 (2019.5+)

| Spec | Value |
|------|-------|
| SoC | TI DRA821 (Jacinto 7) |
| Architecture | Dual ARM Cortex-A72 |
| OS | Linux (Yocto) |
| Storage | 32GB eMMC |
| RAM | 4GB LPDDR4 |
| Display | 8.8-inch, 1280x480 |
| FM Tuner | NXP TEF668x |
| Bluetooth | QCA6174A (BT 4.2) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | QCA6174A — 802.11ac, WiFi Direct, 5 GHz |
| Wireless AA | **Yes** |

## Models Affected

- Mazda3 2014-2018 (v1), 2019+ (v2)
- Mazda6 2014-2018 (v1), 2019+ (v2)
- Mazda CX-5 2016-2018 (v1), 2019+ (v2)
- Mazda CX-9 2016-2018 (v1), 2019+ (v2)
- Mazda MX-5 Miata 2016-2018 (v1), 2019+ (v2)

## FM Region Fix

### CMU v1

**Hardware + software fix required.**

The tuner amplifier unit (TAU) is physically different between US and EU models. Software-only region change via MZD-AIO-TI will change the step size in the UI but won't fix the actual tuner hardware.

- MZD-AIO-TI can change software region settings
- Full fix requires swapping the TAU board to EU part number
- De-emphasis and RDS also require the EU TAU

### CMU v2

Software-configurable via dealer tool. NXP TEF668x tuner supports worldwide bands.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| MZD-FM-001 | High | CMU v1 US FM step requires TAU hardware swap | Physical TAU swap + MZD-AIO software |
| MZD-WAA-001 | Critical | CMU v1 has no WiFi Direct, no wireless AA path | Upgrade head unit or use external dongle |

## Firmware

Sources: [Mazda updates](https://www.mazda.com/), [MZD-AIO-TI](https://mazdatweaks.com/), [miatafy.com](https://miatafy.com/)
