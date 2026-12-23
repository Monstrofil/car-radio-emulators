# Uconnect 3 — VP2 / RA2 (Continental)

The base/entry-level Uconnect with a 5-inch resistive touchscreen. Continental-manufactured. No WiFi, no nav, no Android Auto.

> **Unverified page.** The VP2 comes from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess.

## Specs

| Spec | Value |
|------|-------|
| Sales Code | VP2 / RA2 |
| Manufacturer | Continental |
| SoC | Freescale i.MX515 (*unverified*) |
| Architecture | ARM Cortex-A8 @ 800MHz |
| OS | QNX (Continental) |
| Storage | 4GB eMMC |
| RAM | 256MB DDR2 |
| Display | 5.0-inch **resistive**, **400x240** |
| FM Tuner | Not verified (was "NXP TEF6686", no source) |
| Bluetooth | Broadcom BCM20730 — BT 3.0, A2DP/HFP/AVRCP, SBC only (*unverified*) |
| WiFi | **None** |
| Android Auto | **None** |
| CarPlay | **None** |

## Models

- Jeep Renegade 2015-2018 (base)
- Jeep Cherokee KL 2014-2017 (base)
- Fiat 500X 2016-2018 (base)
- Dodge Journey 2014-2018 (base)
- Chrysler 200 2015-2017 (base)
- RAM 1500 2013-2018 (base)

## Key Limitations

1. **No WiFi at all** — no Uconnect Access, no connected services, no OTA updates
2. **5-inch resistive display at 400x240** — lowest resolution in the Uconnect family
3. **BT 3.0 only** — no BLE, limited profiles
4. **No AA/CarPlay** — predates both protocols
5. **256MB RAM** — most constrained unit in the family

## FM Region Issue

US-spec VP2 uses 200kHz FM step (*unverified*). Limited tools available due to lack of WiFi and minimal connectivity.

## Upgrade Path

| From | Recommended Upgrade | Gains |
|------|---------------------|-------|
| VP2 | UAG (UC4) or UBD (UC5) | CarPlay/AA + 7"/8.4" screen + WiFi + BT 4.2+ |
