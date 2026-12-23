# GM MyLink / Infotainment (IO6 / IOS)

> **Unverified page.** IO6 and IOS come from early web research. No firmware of these units was examined and no source is cited, so read every chip, memory, display and radio value as a lead, not a fact. The FM tuner in particular is given as NXP TEF66xx on nearly every page of the early research, which looks like a repeated guess. "Tremont cores" is also doubtful for the Atom x7-A3960.

## Variants

### IO6 (Infotainment 2, 2019-2023)

| Spec | Value |
|------|-------|
| SoC | Renesas R-Car H3 (*unverified*) |
| Architecture | Quad ARM Cortex-A57 + Quad A53 |
| OS | Linux + Green Hills INTEGRITY (dual) |
| Storage | 32GB eMMC |
| RAM | 4GB LPDDR4 |
| Display | 8-inch / 10.2-inch, 1280x720 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | Marvell 88W8987 (BT 5.0) — A2DP, HFP, AVRCP, PBAP |
| WiFi | Marvell 88W8987 — 802.11ac, partial WiFi Direct, partial 5 GHz |
| Wireless AA | **No** |

### IOS (Infotainment 3, 2022+)

| Spec | Value |
|------|-------|
| SoC | Intel Atom x7-A3960 (*unverified*) |
| Architecture | x86-64 (Tremont cores) |
| OS | Android + Green Hills INTEGRITY (dual) |
| Storage | 64GB UFS |
| RAM | 6GB LPDDR4X |
| Display | 11.3-inch / 13.4-inch, 2560x1440 or 1920x1080 |
| FM Tuner | Not verified (was "NXP TEF668x", no source) |
| Bluetooth | Intel AX201 (BT 5.0) — A2DP, HFP, AVRCP, PBAP, MAP |
| WiFi | Intel AX201 — 802.11ax (WiFi 6), WiFi Direct, dual-band |
| Wireless AA | **Yes** |

## Models Affected

### IO6
- Chevrolet Silverado 2019-2023
- Chevrolet Blazer 2019-2023
- Chevrolet Traverse 2021-2023
- GMC Sierra 2019-2023
- Buick Enclave 2020-2023
- Cadillac CT5/CT4 2020-2023

### IOS
- Chevrolet Silverado 2024+
- Chevrolet Blazer EV 2024+
- GMC Hummer EV 2022+
- GMC Sierra EV 2024+
- Cadillac Lyriq 2023+
- Cadillac Escalade IQ 2025+

## FM Region Fix

**No known FM region fix for any GM platform** (nothing found in early research; an earlier research note (since removed) says that a dealer tool can do it, also without a source).

GM systems have no documented region coding path, no community tools, and no known workaround for US→EU FM band conversion.

## Known Issues

| ID | Severity | Issue | Fix |
|----|----------|-------|-----|
| GM-FM-001 | Critical | US FM step, NO known fix on any GM platform | None |
| GM-WAA-001 | Medium | IO6 no wireless AA (Marvell WiFi firmware-locked) | Upgrade to IOS or use external dongle |
