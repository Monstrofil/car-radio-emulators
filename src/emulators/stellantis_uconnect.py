"""Stellantis (FCA) Uconnect head unit emulator — full family.

Uconnect radio generations and sales codes:

  GENERATION    | SALES CODES       | SCREEN  | MFR         | NAV | AA/CP       | ERA
  --------------|-------------------|---------|-------------|-----|-------------|----------
  Uconnect 3    | RE2               | 8.4"    | Delphi/Aptiv| No  | No          | 2011-2017
  Uconnect 3C   | RB5               | 8.4"    | Delphi/Aptiv| Yes | No          | 2011-2017
  Uconnect 3    | RA2 (VP2)         | 5.0"    | Continental | No  | No          | 2013-2017
  Uconnect 3C   | VP3 (RA3)         | 8.4"    | Harman      | No  | No          | 2013-2018
  Uconnect 3C   | VP4 (RA4)         | 8.4"    | Harman      | Yes | No          | 2013-2018
  Uconnect 3C   | VPR4              | 8.4"    | Harman      | Yes | No          | 2014-2018  (ROW variant)
  Uconnect 4    | UAG               | 7.0"    | Harman      | No  | Wired       | 2018-2023
  Uconnect 4    | UAS               | 8.4"    | Panasonic   | No  | Wired       | 2017-2023
  Uconnect 4C   | UAQ               | 8.4"    | Harman      | Yes | Wired       | 2018-2023
  Uconnect 5    | UBD               | 8.4"    | Harman      | No  | Wireless    | 2021+
  Uconnect 5    | UBL               | 8.4"    | Harman      | Yes | Wireless    | 2021+
  Uconnect 5    | UBN               | 10.1"   | Harman      | Yes | Wireless    | 2021+
  Uconnect 5    | UBQ               | 12.0"   | Harman      | Yes | Wireless    | 2022+

Hardware platforms:
  RE2/RB5 (Delphi/Aptiv): TI OMAP DM8148, 512MB RAM, QNX, 8.4" cap 800x480
  VP2 (Continental): Freescale i.MX51, 256MB RAM, QNX, 5" resistive 400x240
  VP3/VP4/VPR4 (Harman): Freescale i.MX53, 512MB RAM, QNX, 8.4" cap 800x480
  UAS (Panasonic): Renesas SH-4A, 512MB RAM, QNX, 8.4" cap 800x480
  UAG/UAQ (Harman): NXP i.MX6 Solo, 1GB RAM, QNX, 7"/8.4" cap 800x480
  UBD/UBL/UBN/UBQ (Harman): Qualcomm SA8155P, 6GB RAM, Android, 8.4-12" 1920px

Known issues:
- RE2/RB5 (Delphi): NO Android Auto or CarPlay at all
- VP2/VP3/VP4/VPR4: NO Android Auto or CarPlay at all
- UAS/UAG/UAQ (Uconnect 4): Wired AA/CarPlay only
- UBD/UBL/UBN/UBQ (Uconnect 5): Wireless AA/CarPlay
- US-spec units all use 200kHz FM step
- AlfaOBD region change is unreliable on VP3/VP4 — audio may go silent
- VPR4 is the ROW (Rest of World) variant of VP4 with EU/int'l FM band
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


# ============================================================
#  RE2 — Delphi/Aptiv, Uconnect 3, 8.4-inch non-nav
# ============================================================
def _make_re2_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3 (RE2) Delphi 8.4-inch",
        manufacturer="Stellantis (FCA) — Delphi/Aptiv",
        soc="TI OMAP DM8148",
        soc_arch="ARM Cortex-A8 @ 1GHz + DSP C674x",
        os="QNX (Delphi)",
        storage="8GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            bt_version=BTVersion.BT_4_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2011-2013 (non-nav)",
            "Dodge Charger 2011-2014 (non-nav)",
            "Dodge Challenger 2011-2014 (non-nav)",
            "Chrysler 300 2011-2014 (non-nav)",
            "Dodge Durango 2011-2013 (non-nav)",
            "RAM 1500 2013 (non-nav, early)",
        ],
        year_range="2011-2017",
    )


# ============================================================
#  RB5 — Delphi/Aptiv, Uconnect 3C, 8.4-inch with Garmin nav
# ============================================================
def _make_rb5_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3C NAV (RB5) Delphi/Garmin 8.4-inch",
        manufacturer="Stellantis (FCA) — Delphi/Aptiv",
        soc="TI OMAP DM8148",
        soc_arch="ARM Cortex-A8 @ 1GHz + DSP C674x",
        os="QNX (Delphi) + Garmin nav",
        storage="16GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686 + HD Radio",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            bt_version=BTVersion.BT_4_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2011-2013 (Garmin nav)",
            "Dodge Charger 2011-2014 (Garmin nav)",
            "Dodge Challenger 2011-2014 (Garmin nav)",
            "Chrysler 300 2011-2014 (Garmin nav)",
            "Dodge Durango 2011-2013 (Garmin nav)",
            "RAM 1500 2013 (Garmin nav, early)",
        ],
        year_range="2011-2017",
    )


# ============================================================
#  VP2 — Continental, Uconnect 3, 5-inch (RA2)
# ============================================================
def _make_vp2_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3 (VP2 / RA2)",
        manufacturer="Stellantis (FCA) — Continental",
        soc="Freescale i.MX515",
        soc_arch="ARM Cortex-A8 @ 800MHz",
        os="QNX (Continental)",
        storage="4GB eMMC",
        ram="256MB DDR2",
        display_size="5.0-inch",
        display_res="400x240",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM20730",
            bt_version=BTVersion.BT_3_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=5,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="None",
            model="N/A",
            standards=[],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=False,
        ),
        models_affected=[
            "Jeep Renegade 2015-2018 (base)",
            "Jeep Cherokee KL 2014-2017 (base)",
            "Fiat 500X 2016-2018 (base)",
            "Dodge Journey 2014-2018 (base)",
            "Chrysler 200 2015-2017 (base)",
            "RAM 1500 2013-2018 (base)",
        ],
        year_range="2013-2018",
    )


# ============================================================
#  VP3 — Harman, Uconnect 3C, 8.4-inch non-nav (RA3)
# ============================================================
def _make_vp3_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3C (VP3 / RA3)",
        manufacturer="Stellantis (FCA) — Harman",
        soc="Freescale i.MX53",
        soc_arch="ARM Cortex-A8 @ 1GHz",
        os="QNX 6.5 (Harman)",
        storage="8GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            bt_version=BTVersion.BT_4_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2014-2021 (non-nav)",
            "Jeep Cherokee KL 2014-2018 (mid)",
            "Jeep Wrangler JK 2014-2018",
            "Dodge Charger 2015-2018",
            "Dodge Challenger 2015-2018",
            "Dodge Durango 2014-2018",
            "Chrysler 300 2015-2018",
            "RAM 1500 2014-2018",
        ],
        year_range="2013-2018",
    )


# ============================================================
#  VP4 — Harman, Uconnect 3C NAV, 8.4-inch with nav (RA4)
# ============================================================
def _make_vp4_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3C NAV (VP4 / RA4)",
        manufacturer="Stellantis (FCA) — Harman",
        soc="Freescale i.MX53",
        soc_arch="ARM Cortex-A8 @ 1GHz",
        os="QNX 6.5 (Harman)",
        storage="16GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686 + HD Radio",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            bt_version=BTVersion.BT_4_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2014-2021 (nav)",
            "Jeep Cherokee KL 2014-2018 (nav)",
            "Dodge Charger 2015-2018 (nav)",
            "Dodge Challenger 2015-2018 (nav)",
            "Chrysler 300 2015-2018 (nav)",
            "RAM 1500 2014-2018 (nav)",
            "Dodge Durango 2014-2018 (nav)",
        ],
        year_range="2013-2018",
    )


# ============================================================
#  VPR4 — Harman, Uconnect 3C NAV ROW variant (EU/international)
# ============================================================
def _make_vpr4_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Uconnect 3C NAV ROW (VPR4)",
        manufacturer="Stellantis (FCA) — Harman",
        soc="Freescale i.MX53",
        soc_arch="ARM Cortex-A8 @ 1GHz",
        os="QNX 6.5 (Harman)",
        storage="16GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686 (EU config: 100kHz step, RDS, 50µs)",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            bt_version=BTVersion.BT_4_0,
            ble_support=False,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4330",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2014-2021 (EU/ROW nav)",
            "Jeep Renegade 2015-2018 (EU nav)",
            "Fiat Freemont 2014-2016 (EU)",
            "Fiat 500X 2016-2018 (EU)",
            "Alfa Romeo Giulia 2017-2018 (early EU)",
            "Dodge Journey 2014-2018 (EU/MX markets)",
        ],
        year_range="2014-2018",
    )


# ============================================================
#  Uconnect 4 — UAG (7"), UAS (8.4" Panasonic), UAQ (8.4" Harman nav)
# ============================================================
def _make_uag_spec() -> HeadUnitSpec:
    """UAG: Uconnect 4, 7-inch, Harman, no nav, wired AA/CarPlay."""
    return HeadUnitSpec(
        platform_name="Uconnect 4 (UAG) 7-inch",
        manufacturer="Stellantis (FCA) — Harman",
        soc="NXP i.MX6 Solo",
        soc_arch="ARM Cortex-A9 @ 1GHz",
        os="QNX 6.6 (Harman)",
        storage="8GB eMMC",
        ram="1GB DDR3",
        display_size="7.0-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM43438",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=8,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM43438",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Wrangler JL 2018-2023 (base)",
            "Jeep Gladiator JT 2020-2023 (base)",
            "RAM 1500 2019-2023 (base)",
            "RAM 2500/3500 2019-2023 (base)",
            "Dodge Durango 2019-2023 (base)",
        ],
        year_range="2018-2023",
    )


def _make_uas_spec() -> HeadUnitSpec:
    """UAS: Uconnect 4, 8.4-inch Panasonic, no nav, wired AA/CarPlay."""
    return HeadUnitSpec(
        platform_name="Uconnect 4 (UAS) 8.4-inch Panasonic",
        manufacturer="Stellantis (FCA) — Panasonic",
        soc="Renesas SH-4A (SH7269)",
        soc_arch="SH-4A @ 400MHz",
        os="QNX (Panasonic)",
        storage="8GB eMMC",
        ram="512MB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Alps",
            model="UGXZC",
            bt_version=BTVersion.BT_4_1,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Alps",
            model="UGXZC",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Grand Cherokee WK2 2018-2021 (mid, non-nav)",
            "Jeep Cherokee KL 2019-2023 (mid)",
            "Dodge Charger 2019-2023 (mid)",
            "Dodge Challenger 2019-2023 (mid)",
            "Chrysler 300 2019-2023 (mid)",
            "RAM 1500 2019-2023 (mid, non-nav)",
        ],
        year_range="2017-2023",
    )


def _make_uaq_spec() -> HeadUnitSpec:
    """UAQ: Uconnect 4C NAV, 8.4-inch Harman, with nav, wired AA/CarPlay."""
    return HeadUnitSpec(
        platform_name="Uconnect 4C NAV (UAQ) 8.4-inch",
        manufacturer="Stellantis (FCA) — Harman",
        soc="NXP i.MX6 DualLite",
        soc_arch="ARM Cortex-A9 dual @ 1GHz",
        os="QNX 6.6 (Harman)",
        storage="16GB eMMC",
        ram="1GB DDR3",
        display_size="8.4-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686 + HD Radio",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM43438",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=8,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM43438",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Jeep Wrangler JL 2018-2023 (nav)",
            "Jeep Gladiator JT 2020-2023 (nav)",
            "Jeep Grand Cherokee WK2 2018-2021 (nav)",
            "Dodge Charger 2019-2023 (nav)",
            "Dodge Challenger 2019-2023 (nav)",
            "Chrysler 300 2019-2023 (nav)",
            "RAM 1500 2019-2023 (nav)",
        ],
        year_range="2018-2023",
    )


# ============================================================
#  Uconnect 5 — UBD (8.4"), UBL (8.4" nav), UBN (10.1"), UBQ (12")
# ============================================================
def _make_uc5_spec(sales_code: str) -> HeadUnitSpec:
    sizes = {
        "UBD": ("8.4-inch", "800x480", False),
        "UBL": ("8.4-inch", "800x480", True),
        "UBN": ("10.1-inch", "1920x1200", True),
        "UBQ": ("12.0-inch", "1920x1200", True),
    }
    display_size, display_res, has_nav = sizes.get(sales_code, ("10.1-inch", "1920x1200", True))

    models = {
        "UBD": [
            "Jeep Wrangler JL 2021+ (base)",
            "Jeep Gladiator JT 2021+ (base)",
            "RAM 1500 2024+ (base)",
            "Dodge Hornet 2023+",
        ],
        "UBL": [
            "Jeep Wrangler JL 2021+ (nav)",
            "Jeep Gladiator JT 2021+ (nav)",
            "Jeep Grand Cherokee WK2 2021 (nav, final year)",
            "RAM 1500 2024+ (mid)",
        ],
        "UBN": [
            "Jeep Grand Cherokee L 2021+",
            "Jeep Grand Cherokee 2022+",
            "Chrysler 300 2023+ (upgraded)",
            "Chrysler Pacifica 2022+",
            "Dodge Hornet 2023+ (R/T)",
            "Alfa Romeo Tonale 2023+",
        ],
        "UBQ": [
            "Jeep Wagoneer 2022+",
            "Jeep Grand Wagoneer 2022+",
            "RAM 1500 2025+ (top trim)",
        ],
    }

    return HeadUnitSpec(
        platform_name=f"Uconnect 5 ({sales_code})",
        manufacturer="Stellantis — Harman",
        soc="Qualcomm SA8155P",
        soc_arch="ARM Cortex-A76 + Cortex-A55 (Kryo 485)",
        os="Android Automotive (Stellantis custom)",
        storage="64GB UFS 2.1",
        ram="6GB LPDDR4X",
        display_size=display_size,
        display_res=display_res,
        fm_tuner_chip="NXP TEF668x + HD Radio",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6390",
            bt_version=BTVersion.BT_5_1,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX, BTCodec.APTX_HD],
            max_paired_devices=10,
            simultaneous_connections=3,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Qualcomm",
            model="QCA6390",
            standards=[WiFiStandard.WIFI_6],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=models.get(sales_code, []),
        year_range="2021+",
    )


class StellantisUconnectEmulator(RadioEmulatorBase):
    """Emulates the full Uconnect family: VP2, VP3, VP4, VPR4, UAG, UAS, UAQ,
    UBD, UBL, UBN, UBQ."""

    VARIANTS = {
        # Uconnect 3 era — Delphi/Aptiv
        "re2":   ("RE2 (Delphi)",  _make_re2_spec,   "uc3",  False, False),
        "rb5":   ("RB5 (Delphi/Garmin)", _make_rb5_spec, "uc3c", False, False),
        # Uconnect 3 era — Continental / Harman
        "vp2":   ("VP2 / RA2",    _make_vp2_spec,   "uc3",  False, False),
        "vp3":   ("VP3 / RA3",    _make_vp3_spec,   "uc3c", False, False),
        "vp4":   ("VP4 / RA4",    _make_vp4_spec,   "uc3c", False, False),
        "vpr4":  ("VPR4 (ROW)",   _make_vpr4_spec,  "uc3c", False, False),
        # Uconnect 4 era
        "uag":   ("UAG 7-inch",   _make_uag_spec,   "uc4",  True,  False),
        "uas":   ("UAS 8.4-inch", _make_uas_spec,   "uc4",  True,  False),
        "uaq":   ("UAQ 8.4-inch", _make_uaq_spec,   "uc4c", True,  False),
        # Uconnect 5 era
        "ubd":   ("UBD 8.4-inch", lambda: _make_uc5_spec("UBD"), "uc5", True, True),
        "ubl":   ("UBL 8.4-inch", lambda: _make_uc5_spec("UBL"), "uc5", True, True),
        "ubn":   ("UBN 10.1-inch",lambda: _make_uc5_spec("UBN"), "uc5", True, True),
        "ubq":   ("UBQ 12-inch",  lambda: _make_uc5_spec("UBQ"), "uc5", True, True),
        # Legacy aliases
        "uconnect84": ("VP4 / RA4 (alias)", _make_vp4_spec, "uc3c", False, False),
        "uconnect5":  ("UBN 10.1 (alias)",  lambda: _make_uc5_spec("UBN"), "uc5", True, True),
    }

    def __init__(self, region: Region = Region.US, variant: str = "vp4"):
        info = self.VARIANTS.get(variant, self.VARIANTS["vp4"])
        self._variant_name, spec_fn, self._generation, self._has_aa, self._wireless = info
        self._variant = variant
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._wireless:
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V2_0,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=1920,
                screen_height=1200,
                screen_dpi=224,
            )
        if self._has_aa:
            return AACapabilities(
                supports_wireless=False,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V1_4,
                wifi_direct_capable=False,
                screen_width=800,
                screen_height=480,
            )
        return AACapabilities(
            supports_wireless=False,
            supports_wired=False,
            max_protocol_version=AAProtocolVersion.V1_0,
            wifi_direct_capable=False,
            screen_width=800 if self._variant != "vp2" else 400,
            screen_height=480 if self._variant != "vp2" else 240,
        )

    def get_known_firmware(self):
        if self._generation == "uc5":
            return [
                FirmwareInfo("UC5_2109", "US", "2021-09-01",
                             notes="Initial Uconnect 5"),
                FirmwareInfo("UC5_2303", "US", "2023-03-01",
                             notes="Wireless AA improvements",
                             adds_wireless_aa=True),
                FirmwareInfo("UC5_2406", "US", "2024-06-01",
                             notes="Stability and BT fixes"),
                FirmwareInfo("UC5_2406_EU", "EU", "2024-06-01",
                             notes="EU build", fixes_fm=True),
            ]
        if self._generation in ("uc4", "uc4c"):
            return [
                FirmwareInfo("UC4_1801", "US", "2018-01-01",
                             notes="Initial Uconnect 4 with wired AA/CarPlay"),
                FirmwareInfo("UC4_1906", "US", "2019-06-01",
                             notes="Performance and BT updates"),
                FirmwareInfo("UC4_2103", "US", "2021-03-01",
                             notes="Final Uconnect 4 update"),
                FirmwareInfo("UC4_2103_EU", "EU", "2021-03-01",
                             notes="EU build", fixes_fm=True),
            ]
        # UC3/UC3C
        return [
            FirmwareInfo("14.05.03", "US", "2015-01-01",
                         notes="Early VP3/VP4 build"),
            FirmwareInfo("17.43.01", "US", "2017-04-01",
                         notes="VP3/VP4 mid-life update"),
            FirmwareInfo("22.06.01", "US", "2018-06-01",
                         notes="Performance update"),
            FirmwareInfo("28.03.02", "US", "2019-03-01",
                         notes="Security update"),
            FirmwareInfo("40.01.01", "US", "2020-01-01",
                         notes="Final VP3/VP4 build"),
            FirmwareInfo("40.01.01_EU", "EU", "2020-01-01",
                         notes="EU/ROW build", fixes_fm=True),
        ]

    def get_known_issues(self):
        issues = []

        if not self._has_aa:
            issues.append({
                "id": "UC-AA-001",
                "severity": "critical",
                "title": f"No Android Auto or CarPlay on {self._variant_name}",
                "description": f"Uconnect 3/3C ({self._variant_name}) predates Android Auto "
                              f"and CarPlay. No compatible USB protocol in firmware. "
                              f"{'5-inch resistive display.' if self._variant == 'vp2' else '8.4-inch capacitive display.'}",
                "fix": "Replace head unit with Uconnect 4 (wired AA/CP) or Uconnect 5 (wireless)",
            })
        elif not self._wireless:
            issues.append({
                "id": "UC-WAA-001",
                "severity": "medium",
                "title": f"Wired-only AA/CarPlay on {self._variant_name}",
                "description": f"Uconnect 4 ({self._variant_name}) supports Android Auto and "
                              f"CarPlay via USB cable only. WiFi chip (BCM43438/Alps) is "
                              f"2.4GHz only without WiFi Direct — cannot support wireless projection.",
                "fix": "Upgrade to Uconnect 5 (UBD/UBL/UBN/UBQ) for wireless AA/CarPlay",
            })

        if self.region == Region.US:
            if self._variant == "vpr4":
                pass  # VPR4 is already EU-configured
            else:
                severity = "high" if self._generation in ("uc3", "uc3c") else "medium"
                issues.append({
                    "id": "UC-FM-001",
                    "severity": severity,
                    "title": "US FM 200kHz step — misses EU frequencies",
                    "description": "US-spec Uconnect uses 200kHz FM stepping. "
                                  f"{'AlfaOBD region change exists but is UNRELIABLE — FM audio may go completely silent despite correct RDS display.' if self._generation in ('uc3', 'uc3c') else 'Region change via firmware or OTA.'}",
                    "fix": "AlfaOBD (unreliable on VP3/VP4) or full EU firmware flash" if self._generation in ("uc3", "uc3c")
                           else "EU firmware flash or OTA update",
                })

        if self._variant == "uas":
            issues.append({
                "id": "UC-UAS-001",
                "severity": "low",
                "title": "UAS (Panasonic) cannot be dealer-activated for navigation",
                "description": "2017+ vehicles with the Panasonic UAS 8.4-inch radio are NOT "
                              "eligible for dealer navigation activation. Only Harman units (UAQ) "
                              "support navigation.",
                "fix": "Swap to UAQ (Harman) unit for built-in navigation",
            })

        if self._variant == "vp2":
            issues.append({
                "id": "UC-VP2-001",
                "severity": "low",
                "title": "VP2 has no WiFi — no connected services",
                "description": "VP2 (Continental 5-inch) has Bluetooth only, no WiFi module. "
                              "No Uconnect Access, no connected services, no OTA updates.",
                "fix": "Upgrade to Uconnect 4 or 5",
            })

        return issues

    def alfaobd_region_change(self, target_country: str = "Germany") -> dict:
        """Simulate AlfaOBD-based region change."""
        if self._generation not in ("uc3", "uc3c"):
            gen_name = "Uconnect 4" if self._generation.startswith("uc4") else "Uconnect 5"
            return {
                "tool": "AlfaOBD",
                "note": f"{gen_name} region change uses different method — "
                        f"{'firmware flash' if self._generation.startswith('uc4') else 'OTA or coding tool'}",
            }
        return {
            "tool": "AlfaOBD",
            "module": "BodyComputer (BCM)",
            "path": "ECUConfig 3 → Country of Destination",
            "old_value": "USA",
            "new_value": target_country,
            "effect": "Unlocks even FM frequencies (100kHz step)",
            "known_bug": {
                "severity": "critical",
                "description": "FM audio may go completely SILENT after region change. "
                              "Station names and RDS data display correctly but no audio output. "
                              "Issue reported on JeepForum, DodgeJourneyForum, 5thGenRams.",
                "workaround": "Revert Country of Destination back to USA to restore audio",
            },
            "recommendation": "Flash full EU firmware instead of AlfaOBD coding for reliable operation",
            "alternative": "VPR4 head unit already has EU configuration — swap hardware instead",
        }

    def upgrade_path(self) -> dict:
        """Show the recommended upgrade path for this unit."""
        paths = {
            "re2":  {"to": "VP3/UAG (UC4) or UBD (UC5)", "gains": "CarPlay/AA + newer SoC + WiFi"},
            "rb5":  {"to": "VP4/UAQ (UC4) or UBL (UC5)", "gains": "CarPlay/AA + newer nav + WiFi"},
            "vp2":  {"to": "UAG (UC4) or UBD (UC5)", "gains": "CarPlay/AA + 7\"/8.4\" screen + WiFi"},
            "vp3":  {"to": "UAS/UAQ (UC4) or UBL (UC5)", "gains": "CarPlay/AA (+ wireless on UC5)"},
            "vp4":  {"to": "UAQ (UC4) or UBL (UC5)", "gains": "CarPlay/AA (+ wireless on UC5), better nav"},
            "vpr4": {"to": "UAQ (UC4 EU) or UBL (UC5 EU)", "gains": "CarPlay/AA + EU band already correct"},
            "uag":  {"to": "UBD/UBL (UC5)", "gains": "Wireless AA/CarPlay + larger screen option"},
            "uas":  {"to": "UAQ (UC4 nav) or UBN (UC5)", "gains": "Navigation + wireless on UC5"},
            "uaq":  {"to": "UBL/UBN (UC5)", "gains": "Wireless AA/CarPlay + potential screen upgrade"},
            "ubd":  {"to": "UBN/UBQ (UC5)", "gains": "Larger screen + navigation"},
            "ubl":  {"to": "UBN/UBQ (UC5)", "gains": "Larger screen"},
            "ubn":  {"to": "UBQ (UC5)", "gains": "12-inch screen"},
            "ubq":  {"to": "Current top model", "gains": "Already at top of Uconnect 5 line"},
        }
        path = paths.get(self._variant, paths.get("vp4"))
        return {
            "current": f"{self._variant_name} ({self._generation.upper()})",
            "upgrade_to": path["to"],
            "gains": path["gains"],
            "wireless_aa_after_upgrade": "Yes" if "UC5" in path["to"] else "No (wired only on UC4)",
            "fm_fix_needed": self.region == Region.US and self._variant != "vpr4",
            "infotainment_com_kits": self._generation in ("uc3", "uc3c") and self._variant not in ("vp2",),
        }

    @staticmethod
    def list_all_variants() -> dict:
        """Return a summary of all Uconnect variants."""
        return {
            "uconnect_3": {
                "RE2 (Delphi)":  {"screen": "8.4\"",  "mfr": "Delphi/Aptiv", "nav": False, "aa": "None", "wifi": "2.4GHz"},
                "RB5 (Delphi/Garmin)": {"screen": "8.4\"", "mfr": "Delphi/Aptiv", "nav": True, "aa": "None", "wifi": "2.4GHz"},
                "VP2 (RA2)":  {"screen": "5.0\"",  "mfr": "Continental", "nav": False, "aa": "None",     "wifi": "None"},
                "VP3 (RA3)":  {"screen": "8.4\"",  "mfr": "Harman",     "nav": False, "aa": "None",     "wifi": "2.4GHz"},
                "VP4 (RA4)":  {"screen": "8.4\"",  "mfr": "Harman",     "nav": True,  "aa": "None",     "wifi": "2.4GHz"},
                "VPR4 (ROW)": {"screen": "8.4\"",  "mfr": "Harman",     "nav": True,  "aa": "None",     "wifi": "2.4GHz"},
            },
            "uconnect_4": {
                "UAG":  {"screen": "7.0\"",  "mfr": "Harman",   "nav": False, "aa": "Wired",    "wifi": "2.4GHz"},
                "UAS":  {"screen": "8.4\"",  "mfr": "Panasonic","nav": False, "aa": "Wired",    "wifi": "2.4GHz"},
                "UAQ":  {"screen": "8.4\"",  "mfr": "Harman",   "nav": True,  "aa": "Wired",    "wifi": "2.4GHz"},
            },
            "uconnect_5": {
                "UBD":  {"screen": "8.4\"",  "mfr": "Harman", "nav": False, "aa": "Wireless", "wifi": "WiFi 6 dual-band"},
                "UBL":  {"screen": "8.4\"",  "mfr": "Harman", "nav": True,  "aa": "Wireless", "wifi": "WiFi 6 dual-band"},
                "UBN":  {"screen": "10.1\"", "mfr": "Harman", "nav": True,  "aa": "Wireless", "wifi": "WiFi 6 dual-band"},
                "UBQ":  {"screen": "12.0\"", "mfr": "Harman", "nav": True,  "aa": "Wireless", "wifi": "WiFi 6 dual-band"},
            },
        }
