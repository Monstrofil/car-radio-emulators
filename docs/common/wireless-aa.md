# Wireless Android Auto — Requirements & Compatibility

## What's Needed for Wireless Android Auto

Wireless AA requires three things from the head unit:

1. **WiFi Direct (P2P)** — the head unit must act as a WiFi Direct Group Owner
2. **5 GHz band** — 2.4 GHz only is too slow/congested for the video stream
3. **Android Auto protocol V1.5+** — earlier versions are wired-only

### WiFi Chip Requirements

| Capability | Required | Notes |
|------------|----------|-------|
| WiFi Direct (P2P GO) | Yes | Head unit creates ad-hoc group |
| 5 GHz (802.11a/n/ac) | Yes | 2.4 GHz can't sustain video bitrate |
| WiFi standard | WiFi 5 (ac) minimum | WiFi 4 (n) lacks 5GHz P2P typically |
| Concurrent STA + P2P | Preferred | So WiFi hotspot doesn't disconnect during AA |

## Compatibility Matrix — All Platforms

Chips of Ford SYNC 3, Mazda CMU v1, VP4 and VP4R come from driver names in their firmware. **All other chips and capabilities are unverified** early research without a source.

| Platform | WiFi Chip | WiFi Direct | 5 GHz | Wireless AA | Notes |
|----------|-----------|-------------|-------|-------------|-------|
| Ford SYNC 3 | TI WL18xx (WL1873) | Configured | Configured | No | Firmware 3.4 build 26057 has [no code for it, only USB](../platforms/ford-sync3.md#android-auto-usb-only); Ford names wireless use only for SYNC 4 ([FAQ](https://www.ford.com/support/how-tos/sync/getting-started-with-sync/android-auto-frequently-asked-questions/), search extract) |
| Mazda CMU v1 | TI WL128x | Not verified | Not verified | No | [Not in the software](../platforms/mazda-connect.md), version 74.00.324A |
| Mazda CMU v2 | QCA6174A | Yes | Yes | **Yes** | 2019.5+ models |
| Hyundai Gen5W | BCM4354 | HW capable | Yes | No | Firmware-locked, hackable via USB |
| Hyundai ccNC | QCA6390 | Yes | Yes | **Yes** | 2022+ models |
| Toyota Entune 3.0 | Marvell 88W8897 | No | Partial | No | No WiFi Direct firmware |
| Toyota Audio MM | QCA6390 | Yes | Yes | **Yes** | 2022+ models |
| VW MIB2 Std | TI WL1837MOD | Partial | No | No | 2.4GHz only |
| VW MIB2 High | TI WL1837MOD | Partial | No | No | 2.4GHz only |
| VW MIB3 | QCA6174 | Yes | Yes | **Yes** | SFD feature-gated |
| GM IO6 | Marvell 88W8987 | Partial | Partial | No | Firmware-locked |
| GM IOS | Intel AX201 | Yes | Yes | **Yes** | WiFi 6, 2022+ |
| **Stellantis RE2** | BCM4330 | No | No | No | Delphi/Aptiv |
| **Stellantis RB5** | BCM4330 | No | No | No | Delphi/Aptiv |
| **Stellantis VP2** | None | — | — | No | No WiFi module at all |
| **Stellantis VP3** | Not verified | — | — | No (unverified) | Harman |
| **Stellantis VP4** | Marvell 88W8688 | Not verified | Not used by the hotspot | No (unverified) | Harman |
| **Stellantis VP4R** | Qualcomm, QCA6174 class | Not verified | Not verified | Not verified | Panasonic |
| **Stellantis UAG** | BCM43438 | No | No | Wired only | UC4 |
| **Stellantis UAS** | Alps UGXZC | No | No | Wired only | UC4 Panasonic |
| **Stellantis UAQ** | BCM43438 | No | No | Wired only | UC4C |
| **Stellantis UBD** | QCA6390 | Yes | Yes | **Yes** | UC5 |
| **Stellantis UBL** | QCA6390 | Yes | Yes | **Yes** | UC5 |
| **Stellantis UBN** | QCA6390 | Yes | Yes | **Yes** | UC5 |
| **Stellantis UBQ** | QCA6390 | Yes | Yes | **Yes** | UC5 |
| Subaru Gen 3.0 High | BCM4339 | Not verified | Not verified | No | [Not in the software](../platforms/subaru-starlink.md#wireless-android-auto) |
| Subaru Gen4 | QCA6390 | Yes | Yes | **Yes** | 2023+ models |

## Common WiFi/BT Combo Chips

The "Typical Use" column is unverified except for Ford SYNC 3, Mazda CMU v1, VP4 and VP4R. The chip properties have no cited source either.

| Chip | WiFi | BT | WiFi Direct | 5 GHz | Typical Use |
|------|------|-------|-------------|-------|-------------|
| Broadcom BCM4330 | 802.11n | BT 4.0 | No | No | RE2/RB5 (not the VP4) |
| Broadcom BCM43438 | 802.11n | BT 4.2 | No | No | UC4 era |
| Broadcom BCM4354 | 802.11ac | BT 4.1 | HW yes | Yes | Hyundai Gen5W |
| TI WL128x | Not verified | Not verified | Not verified | Not verified | Mazda CMU v1 |
| TI WL1873 | Not verified | Not verified | Configured | Configured | Ford SYNC 3 |
| Marvell 88W8688 | Not verified | Not verified | Not verified | Not verified | Uconnect VP4 |
| TI WL1837MOD | 802.11n | BT 4.2 | Partial | No | VW MIB2 |
| QCA6174/6174A | 802.11ac | BT 4.2 | Yes | Yes | VP4R (class), MIB3, Mazda v2 |
| QCA6390 | 802.11ax | BT 5.1 | Yes | Yes | UC5, ccNC, Gen4, Toyota AM |
| Intel AX201 | 802.11ax | BT 5.0 | Yes | Yes | GM IOS |
| Marvell 88W8897 | 802.11ac | BT 4.0 | No | Partial | Toyota Entune 3 |

## Workarounds for Non-Wireless Units

| Solution | Type | Cost | Notes |
|----------|------|------|-------|
| [aa-proxy-rs](https://github.com/aa-proxy/aa-proxy-rs) | USB dongle/bridge | ~$30 DIY | Bridges wired AA to wireless |
| [OpenAuto](https://github.com/opencardev/openauto) | Raspberry Pi | ~$50 DIY | Full AA head unit on Pi |
| [AAWireless](https://aawireless.io/) | Commercial dongle | ~$75 | Plug-and-play USB-to-wireless |
| Head unit swap | Hardware | $500-2600 | Replace with UC5 or aftermarket |
