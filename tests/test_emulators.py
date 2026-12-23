#!/usr/bin/env python3
"""Tests for all car radio emulators."""

import sys
sys.path.insert(0, '/root/radios')

from src.common import Region, FM_BANDS, find_untuneable_eu_freqs_on_us_radio, diagnose_region_mismatch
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
from src.firmware.retrofits import search_retrofits, get_retrofit_summary


def test_fm_band_basics():
    us = FM_BANDS[Region.US]
    eu = FM_BANDS[Region.EU]

    assert us.min_freq_mhz == 87.9
    assert us.max_freq_mhz == 107.9
    assert us.step_khz == 200
    assert eu.min_freq_mhz == 87.5
    assert eu.max_freq_mhz == 108.0
    assert eu.step_khz == 100

    assert us.is_valid_freq(88.1)
    assert us.is_valid_freq(107.9)
    assert not us.is_valid_freq(88.0)
    assert not us.is_valid_freq(87.5)

    assert eu.is_valid_freq(87.5)
    assert eu.is_valid_freq(88.0)
    assert eu.is_valid_freq(95.8)
    assert eu.is_valid_freq(100.0)


def test_us_eu_mismatch():
    unreachable = find_untuneable_eu_freqs_on_us_radio()
    assert len(unreachable) == 105
    assert 87.5 in unreachable
    assert 87.6 in unreachable
    assert 88.0 in unreachable
    assert 95.8 in unreachable
    assert 100.0 in unreachable
    assert 88.1 not in unreachable  # 88.1 is on both grids

    diag = diagnose_region_mismatch(Region.US, Region.EU)
    assert diag["de_emphasis_mismatch"] is True
    assert diag["rds_mismatch"] is True
    assert diag["unreachable_count"] == 105


def test_ford_sync3():
    emu = FordSync3Emulator(Region.US)
    emu.power_on()

    result = emu.tune_fm(95.8)
    assert result["tuned"] is False

    result = emu.tune_fm(95.9)
    assert result["tuned"] is True

    # Region change
    emu.set_region(Region.EU)
    result = emu.tune_fm(95.8)
    assert result["tuned"] is True

    # Wireless AA on new APIM
    assert emu.check_wireless_aa()["can_enable"] is True

    # Old APIM — no wireless AA
    old = FordSync3Emulator(Region.US, "APIM_2.0")
    old.power_on()
    assert old.check_wireless_aa()["can_enable"] is False

    # FORScan
    fresh = FordSync3Emulator(Region.US)
    fresh.power_on()
    result = fresh.forscan_region_change(Region.EU)
    assert len(result["changes"]) == 3
    assert fresh.region == Region.EU

    # Firmware list
    assert len(emu.get_known_firmware()) >= 5
    # Issues are region-dependent; check on a fresh US instance
    us_emu = FordSync3Emulator(Region.US)
    assert len(us_emu.get_known_issues()) >= 1


def test_mazda_connect():
    v1 = MazdaConnectEmulator(Region.US, 1)
    v1.power_on()
    assert v1.check_wireless_aa()["can_enable"] is False
    issues = v1.get_known_issues()
    assert any("wireless" in i["title"].lower() for i in issues)

    v2 = MazdaConnectEmulator(Region.US, 2)
    v2.power_on()
    assert v2.check_wireless_aa()["can_enable"] is True

    tweaks = v1.mzd_aio_tweaks()
    assert tweaks["compatible"] is True
    assert len(tweaks["available_tweaks"]) > 0

    v2_tweaks = v2.mzd_aio_tweaks()
    assert v2_tweaks["compatible"] is False


def test_hyundai():
    gen5w = HyundaiDisplayAudioEmulator(Region.US, "gen5w")
    gen5w.power_on()
    assert gen5w.check_wireless_aa()["can_enable"] is False

    hack = gen5w.gen5w_wireless_hack()
    assert "Open-HMG" in hack["hack"]

    ccnc = HyundaiDisplayAudioEmulator(Region.US, "ccnc")
    ccnc.power_on()
    assert ccnc.check_wireless_aa()["can_enable"] is True


def test_toyota():
    ent = ToyotaEntuneEmulator(Region.US, "entune3")
    ent.power_on()
    assert ent.check_wireless_aa()["can_enable"] is False

    am = ToyotaEntuneEmulator(Region.US, "audio_multimedia")
    am.power_on()
    assert am.check_wireless_aa()["can_enable"] is True


def test_vw_mib():
    mib2 = VWMIB2Emulator(Region.US, "mib2_std")
    mib2.power_on()
    assert mib2.check_wireless_aa()["can_enable"] is False

    mib3 = VWMIB2Emulator(Region.US, "mib3")
    mib3.power_on()
    assert mib3.check_wireless_aa()["can_enable"] is True

    coding = mib2.odis_region_coding(Region.EU)
    assert len(coding["long_coding_changes"]) == 3
    assert mib2.region == Region.EU


def test_gm():
    ml = GMMyLinkEmulator(Region.US, "io6")
    ml.power_on()
    assert ml.check_wireless_aa()["can_enable"] is False

    ios = GMMyLinkEmulator(Region.US, "ios")
    ios.power_on()
    assert ios.check_wireless_aa()["can_enable"] is True


def test_stellantis():
    uc84 = StellantisUconnectEmulator(Region.US, "uconnect84")
    uc84.power_on()
    assert uc84.check_wireless_aa()["can_enable"] is False

    alfa = uc84.alfaobd_region_change("Germany")
    assert "SILENT" in alfa["known_bug"]["description"]

    uc5 = StellantisUconnectEmulator(Region.US, "uconnect5")
    uc5.power_on()
    assert uc5.check_wireless_aa()["can_enable"] is True


def test_subaru():
    gen3 = SubaruStarlinkEmulator(Region.US, 3)
    gen3.power_on()
    assert gen3.check_wireless_aa()["can_enable"] is False

    gen4 = SubaruStarlinkEmulator(Region.US, 4)
    gen4.power_on()
    assert gen4.check_wireless_aa()["can_enable"] is True


def test_firmware_database():
    all_plats = get_all_platforms()
    assert len(all_plats) >= 8

    ford = search_firmware("Ford")
    assert len(ford) >= 2
    assert any(s.source_type == "official" for s in ford)

    community = search_firmware(source_type="community")
    assert len(community) >= 5


def test_retrofit_database():
    summary = get_retrofit_summary()
    assert summary["total_products"] >= 7
    assert summary["wireless_aa_capable"] >= 3

    jeep = search_retrofits("jeep")
    assert len(jeep) >= 2

    wireless = search_retrofits(wireless_only=True)
    assert all(r.wireless_aa or r.wireless_carplay for r in wireless)


def test_full_diagnostic():
    emu = FordSync3Emulator(Region.US)
    emu.power_on()
    diag = emu.full_diagnostic()

    assert "platform" in diag
    assert "spec" in diag
    assert "fm_band" in diag
    assert "bluetooth" in diag
    assert "wifi" in diag
    assert "wireless_aa" in diag
    assert "firmware" in diag
    assert "known_issues" in diag
    assert "models" in diag


if __name__ == "__main__":
    tests = [
        test_fm_band_basics,
        test_us_eu_mismatch,
        test_ford_sync3,
        test_mazda_connect,
        test_hyundai,
        test_toyota,
        test_vw_mib,
        test_gm,
        test_stellantis,
        test_subaru,
        test_firmware_database,
        test_retrofit_database,
        test_full_diagnostic,
    ]

    passed = 0
    failed = 0
    for test in tests:
        try:
            test()
            print(f"  PASS  {test.__name__}")
            passed += 1
        except Exception as e:
            print(f"  FAIL  {test.__name__}: {e}")
            failed += 1

    print(f"\n{passed}/{passed+failed} tests passed")
    sys.exit(1 if failed else 0)
