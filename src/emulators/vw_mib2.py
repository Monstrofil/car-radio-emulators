"""VW/Audi MIB2 and MIB3 head unit emulator.

MIB2 (Modular Infotainment Baukasten 2):
  - Standard (STD): TI Jacinto 5e, QNX
  - High (MHI2): NXP i.MX6 + TI Jacinto 5e, QNX
  - Found in 2015-2020 VW, Audi, Skoda, SEAT

MIB3:
  - Renesas R-Car M3 (Cortex-A57 + Cortex-A53)
  - Found in 2020+ models
  - Some MIB3 units support wireless AA/CarPlay

Known issues:
- US (NAR) MIB2 units use 200kHz FM stepping
- Region change via ODIS coding possible but loses DAB (US lacks DAB hardware)
- MIB3 wireless AA availability varies by firmware version
- SFD (Software Feature Delivery) may gate features behind paid unlock
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_mib2_std_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="VW MIB2 Standard",
        manufacturer="VW Group",
        soc="TI Jacinto 5e (DRA72x)",
        soc_arch="ARM Cortex-A15 @ 1GHz",
        os="QNX 6.5",
        storage="8GB eMMC",
        ram="1GB DDR3",
        display_size="6.5-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=8,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "VW Golf 7 2015-2019",
            "VW Passat B8 2015-2019",
            "VW Tiguan 2016-2020",
            "VW Atlas 2018-2020",
            "VW Jetta 2019-2020",
            "Audi A3 8V 2016-2019",
            "Audi Q2 2016-2019",
            "Skoda Superb 2015-2019",
            "SEAT Leon 2016-2019",
        ],
        year_range="2015-2020",
    )


def _make_mib2_high_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="VW MIB2 High (MHI2)",
        manufacturer="VW Group",
        soc="NXP i.MX6 Quad + TI Jacinto 5e",
        soc_arch="ARM Cortex-A9 quad @ 1.2GHz + Cortex-A15",
        os="QNX 6.5 (dual SoC)",
        storage="64GB SSD (nav models)",
        ram="2GB DDR3",
        display_size="8-inch / 9.2-inch",
        display_res="1024x600 / 1280x640",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174A",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX],
            max_paired_devices=10,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174A",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Audi A4 B9 2016-2019",
            "Audi A5 F5 2017-2019",
            "Audi Q5 FY 2017-2019",
            "Audi Q7 4M 2016-2019",
            "VW Golf 7.5 Discover Pro 2017-2019",
            "VW Passat B8 Discover Pro 2017-2019",
            "VW Arteon 2018-2020",
            "Porsche Cayenne PCM4 2015-2017",
        ],
        year_range="2015-2020",
    )


def _make_mib3_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="VW MIB3",
        manufacturer="VW Group",
        soc="Renesas R-Car M3 (R8A77961)",
        soc_arch="ARM Cortex-A57 dual + Cortex-A53 quad",
        os="Linux (Yocto) + QNX (audio)",
        storage="64GB eMMC",
        ram="4GB LPDDR4",
        display_size="10-inch / 10.1-inch",
        display_res="1560x700",
        fm_tuner_chip="NXP TEF668x",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6391",
            bt_version=BTVersion.BT_5_1,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX, BTCodec.APTX_HD],
            max_paired_devices=10,
            simultaneous_connections=2,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Qualcomm",
            model="QCA6391",
            standards=[WiFiStandard.WIFI_6],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=[
            "VW Golf 8 2020+",
            "VW ID.3 2020+",
            "VW ID.4 2021+",
            "VW Tiguan 2021+",
            "VW Passat B9 2024+",
            "Audi A3 8Y 2020+",
            "Audi Q4 e-tron 2021+",
            "Skoda Octavia 2020+",
            "SEAT/CUPRA Leon 2020+",
        ],
        year_range="2020+",
    )


class VWMIB2Emulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, variant: str = "mib2_std"):
        self._variant = variant
        spec_map = {
            "mib2_std": _make_mib2_std_spec,
            "mib2_high": _make_mib2_high_spec,
            "mib3": _make_mib3_spec,
        }
        super().__init__(spec_map.get(variant, _make_mib2_std_spec)(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._variant == "mib3":
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V1_7,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=1560,
                screen_height=700,
                screen_dpi=180,
            )
        return AACapabilities(
            supports_wireless=False,
            supports_wired=True,
            max_protocol_version=AAProtocolVersion.V1_4,
            wifi_direct_capable=False,
            screen_width=800 if self._variant == "mib2_std" else 1280,
            screen_height=480 if self._variant == "mib2_std" else 640,
        )

    def get_known_firmware(self):
        if self._variant == "mib3":
            return [
                FirmwareInfo("0792", "EU", "2021-01-01",
                             notes="Initial MIB3 EU release"),
                FirmwareInfo("0932", "EU", "2022-06-01",
                             notes="Wireless CarPlay/AA",
                             adds_wireless_aa=True),
                FirmwareInfo("1210", "EU", "2023-12-01",
                             notes="Latest EU build",
                             adds_wireless_aa=True),
                FirmwareInfo("0845_NAR", "US", "2021-06-01",
                             notes="NAR release"),
                FirmwareInfo("1105_NAR", "US", "2023-06-01",
                             notes="Latest NAR build",
                             adds_wireless_aa=True),
            ]
        return [
            FirmwareInfo("0245", "EU", "2016-06-01",
                         notes="Initial MIB2 EU"),
            FirmwareInfo("0613", "EU", "2018-01-01",
                         notes="CarPlay/AA support"),
            FirmwareInfo("0756", "EU", "2019-06-01",
                         notes="Performance improvements"),
            FirmwareInfo("0245_NAR", "US", "2016-06-01",
                         notes="NAR release"),
            FirmwareInfo("0613_NAR", "US", "2018-01-01",
                         notes="NAR CarPlay/AA"),
        ]

    def get_known_issues(self):
        issues = []
        if self.region == Region.US:
            issues.append({
                "id": "VW-FM-001",
                "severity": "medium",
                "title": "NAR FM band 200kHz stepping",
                "description": "NAR (North American Region) MIB2/MIB3 uses 200kHz FM step. "
                              "Cannot tune EU 100kHz frequencies. NXP TEF668x tuner supports "
                              "worldwide bands — this is a software/coding limitation.",
                "fix": "ODIS or VCP coding: module 5F, byte 3 (nav region) + byte 9 (device region)",
            })
        if self._variant in ("mib2_std", "mib2_high"):
            issues.append({
                "id": "VW-WAA-001",
                "severity": "medium",
                "title": "No wireless Android Auto on MIB2",
                "description": "MIB2 uses QCA6174/QCA6174A which supports WiFi Direct, but "
                              "MIB2 firmware does not enable P2P mode. Only wired AA over USB.",
                "fix": "No firmware fix — upgrade to MIB3 unit (retrofit available)",
            })
        if self._variant == "mib3":
            issues.append({
                "id": "VW-SFD-001",
                "severity": "low",
                "title": "SFD (Software Feature Delivery) may gate features",
                "description": "VW MIB3 uses SFD to control feature activation. Some features "
                              "(navigation, wireless AA) may require paid SFD license.",
                "fix": "Purchase SFD license via VW dealer or myVolkswagen app",
            })
        return issues

    def odis_region_coding(self, target_region: Region) -> dict:
        """Simulate ODIS/VCP region coding change."""
        if self._variant not in ("mib2_std", "mib2_high"):
            return {"error": "ODIS coding documented for MIB2 only"}
        changes = {
            "tool": "ODIS / VCP (VAG CAN Pro)",
            "module": "5F (Infotainment)",
            "long_coding_changes": [],
        }
        if target_region == Region.EU and self.region == Region.US:
            changes["long_coding_changes"] = [
                {"byte": 3, "old": "02 (NAR)", "new": "01 (Europe)",
                 "desc": "Navigation region"},
                {"byte": 9, "old": "22 (NAR)", "new": "11 (Europe)",
                 "desc": "Device region"},
                {"byte": 14, "old": "01 (200kHz)", "new": "00 (100kHz)",
                 "desc": "FM step size"},
            ]
            self.set_region(target_region)
        changes["side_effects"] = [
            "DAB radio won't work (US units lack DAB hardware module)",
            "SiriusXM/HD Radio no longer available",
            "Online traffic may not work (tied to US carrier SIM)",
            "Voice commands language may change",
        ]
        changes["community_tool"] = "Mr-MIBonk/M.I.B._More-Incredible-Bash on GitHub"
        return changes
