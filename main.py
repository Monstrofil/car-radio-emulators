#!/usr/bin/env python3
"""Car Radio Emulator Suite — interactive CLI.

Emulates head units from Ford, Mazda, Hyundai/Kia, Toyota, VW/Audi,
GM, Stellantis, and Subaru. Demonstrates FM band issues (US→EU),
wireless Android Auto capability gaps, and firmware info.
"""

import json
import sys
from typing import Optional

from src.common import Region, find_untuneable_eu_freqs_on_us_radio, diagnose_region_mismatch
from src.emulators import (
    FordSync3Emulator,
    MazdaConnectEmulator,
    HyundaiDisplayAudioEmulator,
    ToyotaEntuneEmulator,
    VWMIB2Emulator,
    GMMyLinkEmulator,
    StellantisUconnectEmulator,
    SubaruStarlinkEmulator,
)
from src.firmware.database import search_firmware, get_all_platforms


EMULATORS = {
    "sync3": ("Ford SYNC 3", lambda r: FordSync3Emulator(r)),
    "sync3_old": ("Ford SYNC 3 (old APIM)", lambda r: FordSync3Emulator(r, "APIM_2.0")),
    "mazda_v1": ("Mazda Connect CMU v1", lambda r: MazdaConnectEmulator(r, 1)),
    "mazda_v2": ("Mazda Connect CMU v2", lambda r: MazdaConnectEmulator(r, 2)),
    "hyundai_gen5w": ("Hyundai/Kia Gen5W", lambda r: HyundaiDisplayAudioEmulator(r, "gen5w")),
    "hyundai_ccnc": ("Hyundai/Kia ccNC", lambda r: HyundaiDisplayAudioEmulator(r, "ccnc")),
    "entune3": ("Toyota Entune 3.0", lambda r: ToyotaEntuneEmulator(r, "entune3")),
    "toyota_am": ("Toyota Audio Multimedia", lambda r: ToyotaEntuneEmulator(r, "audio_multimedia")),
    "mib2_std": ("VW MIB2 Standard", lambda r: VWMIB2Emulator(r, "mib2_std")),
    "mib2_high": ("VW MIB2 High (MHI2)", lambda r: VWMIB2Emulator(r, "mib2_high")),
    "mib3": ("VW MIB3", lambda r: VWMIB2Emulator(r, "mib3")),
    "mylink": ("GM MyLink IO6", lambda r: GMMyLinkEmulator(r, "io6")),
    "gm_ios": ("GM Infotainment 3", lambda r: GMMyLinkEmulator(r, "ios")),
    "uconnect84": ("Stellantis Uconnect 8.4", lambda r: StellantisUconnectEmulator(r, "uconnect84")),
    "uconnect5": ("Stellantis Uconnect 5", lambda r: StellantisUconnectEmulator(r, "uconnect5")),
    "starlink3": ("Subaru Starlink Gen3", lambda r: SubaruStarlinkEmulator(r, 3)),
    "starlink4": ("Subaru Starlink Gen4", lambda r: SubaruStarlinkEmulator(r, 4)),
}


def pp(obj):
    print(json.dumps(obj, indent=2, default=str))


def show_us_eu_mismatch():
    print("\n=== US → EU FM Frequency Mismatch ===\n")
    unreachable = find_untuneable_eu_freqs_on_us_radio()
    diag = diagnose_region_mismatch(Region.US, Region.EU)

    print(f"EU has {diag['total_location_freqs']} valid FM frequencies (100kHz step)")
    print(f"US radio can tune {diag['reachable']} of them")
    print(f"UNREACHABLE on US radio: {diag['unreachable_count']} frequencies")
    print(f"De-emphasis mismatch: {diag['de_emphasis_mismatch']} (US=75µs, EU=50µs)")
    print(f"RDS mismatch: {diag['rds_mismatch']} (US=RBDS, EU=RDS)")
    print(f"\nSample unreachable EU frequencies: {unreachable[:20]}...")
    print(f"({len(unreachable)} total)")


def run_all_diagnostics(region: Region = Region.US):
    print(f"\n{'='*70}")
    print(f"  FULL DIAGNOSTIC — All emulators in {region.value} region")
    print(f"{'='*70}\n")

    for key, (name, factory) in EMULATORS.items():
        emu = factory(region)
        emu.power_on()
        diag = emu.full_diagnostic()

        wireless_aa = diag["wireless_aa"]
        issues = diag["known_issues"]

        print(f"{'─'*60}")
        print(f"  {name}")
        print(f"  SoC: {diag['spec']['soc']} ({diag['spec']['arch']})")
        print(f"  OS:  {diag['spec']['os']}")
        print(f"  FM:  {diag['fm_band']['range']} MHz, {diag['fm_band']['step_khz']}kHz step, "
              f"{diag['fm_band']['de_emphasis']}, {diag['fm_band']['rds']}")
        print(f"  BT:  {diag['bluetooth']['chip']} ({diag['bluetooth']['version']})")
        print(f"  WiFi: {diag['wifi']['chip']} ({'5GHz' if diag['wifi']['5ghz'] else '2.4GHz only'})")
        print(f"  WiFi Direct: {'Yes' if diag['wifi']['wifi_direct'] else 'No'}")
        print(f"  Wireless AA: {'Yes' if wireless_aa.get('can_enable') else 'No'}")
        if not wireless_aa.get("can_enable") and wireless_aa.get("issues"):
            for issue in wireless_aa["issues"]:
                print(f"    ⚠ {issue}")
        print(f"  Issues: {len(issues)}")
        for issue in issues:
            sev = issue.get("severity", "?")
            print(f"    [{sev.upper()}] {issue['title']}")
        print(f"  Models: {', '.join(diag['models'][:3])}...")
        print()


def show_firmware_info(platform: str = ""):
    print(f"\n=== Firmware Sources{' — ' + platform if platform else ''} ===\n")
    sources = search_firmware(platform)
    for src in sources:
        print(f"  [{src.source_type.upper()}] {src.platform} — {src.name}")
        print(f"    URL: {src.url}")
        if src.latest_version:
            print(f"    Latest: {src.latest_version}")
        if src.update_method:
            print(f"    Method: {src.update_method}")
        if src.notes:
            print(f"    Note: {src.notes}")
        print()


def demo_region_change():
    print("\n=== Region Change Demo: Ford SYNC 3 US → EU ===\n")
    emu = FordSync3Emulator(Region.US)
    emu.power_on()

    print("1. Try tuning to EU frequency 95.8 MHz on US radio:")
    pp(emu.tune_fm(95.8))

    print("\n2. FORScan region change simulation:")
    pp(emu.forscan_region_change(Region.EU))

    print("\n3. Try tuning to 95.8 MHz again (now in EU mode):")
    pp(emu.tune_fm(95.8))

    print("\n4. As-built configuration:")
    pp(emu.sync3_as_built_config())


def demo_wireless_aa_hack():
    print("\n=== Wireless AA Hack Demo: Hyundai Gen5W ===\n")
    emu = HyundaiDisplayAudioEmulator(Region.US, "gen5w")
    emu.power_on()

    print("1. Check wireless AA capability (before hack):")
    pp(emu.check_wireless_aa())

    print("\n2. Open-HMG USB hack details:")
    pp(emu.gen5w_wireless_hack())


def main():
    if len(sys.argv) < 2:
        print("Car Radio Emulator Suite")
        print("=" * 40)
        print("\nUsage: python main.py <command>\n")
        print("Commands:")
        print("  mismatch          Show US→EU FM frequency mismatch analysis")
        print("  diag [region]     Run full diagnostic on all emulators (default: US)")
        print("  firmware [name]   Show firmware sources (optional: filter by platform)")
        print("  region-demo       Demo Ford SYNC 3 region change (US→EU)")
        print("  wireless-hack     Demo Hyundai Gen5W wireless AA hack")
        print("  emulate <id>      Run specific emulator interactively")
        print("  list              List all available emulators")
        print("\nEmulator IDs:")
        for key, (name, _) in sorted(EMULATORS.items()):
            print(f"  {key:20s} {name}")
        return

    cmd = sys.argv[1]

    if cmd == "mismatch":
        show_us_eu_mismatch()
    elif cmd == "diag":
        region = Region(sys.argv[2].upper()) if len(sys.argv) > 2 else Region.US
        run_all_diagnostics(region)
    elif cmd == "firmware":
        platform = " ".join(sys.argv[2:]) if len(sys.argv) > 2 else ""
        show_firmware_info(platform)
    elif cmd == "region-demo":
        demo_region_change()
    elif cmd == "wireless-hack":
        demo_wireless_aa_hack()
    elif cmd == "list":
        for key, (name, _) in sorted(EMULATORS.items()):
            print(f"  {key:20s} {name}")
    elif cmd == "emulate":
        if len(sys.argv) < 3 or sys.argv[2] not in EMULATORS:
            print(f"Usage: python main.py emulate <id>")
            print("Available IDs:", ", ".join(sorted(EMULATORS.keys())))
            return
        emu_id = sys.argv[2]
        name, factory = EMULATORS[emu_id]
        region = Region(sys.argv[3].upper()) if len(sys.argv) > 3 else Region.US
        emu = factory(region)
        emu.power_on()
        print(f"\n{name} — Full Diagnostic:\n")
        pp(emu.full_diagnostic())
    else:
        print(f"Unknown command: {cmd}")


if __name__ == "__main__":
    main()
