"""Mazda Connect (CMU) head unit emulator.

The Mazda Connect system uses a Connectivity Master Unit (CMU) running
Linux on a Freescale (NXP) i.MX6 or later a TI Jacinto SoC.

Known issues:
- Original CMU had no Android Auto at all; added via retrofit kit and firmware
- Wireless Android Auto added only on 2021+ models with new CMU hardware
- US-spec CMUs imported to EU have FM band issues
- The community MZD-AIO tweaker unlocks hidden features
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_cmu_v1_spec() -> HeadUnitSpec:
    """CMU v1: 2014-2020 Mazda 3, 6, CX-5, CX-9, MX-5."""
    return HeadUnitSpec(
        platform_name="Mazda Connect CMU (v1)",
        manufacturer="Mazda",
        soc="Freescale i.MX6 DualLite",
        soc_arch="ARM Cortex-A9 dual-core @ 1GHz",
        os="Linux 3.0.35 (MontaVista)",
        storage="8GB eMMC",
        ram="1GB DDR3",
        display_size="7-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6638HW",
        bt_chip=BTChipConfig(
            manufacturer="TI",
            model="WL1271",
            bt_version=BTVersion.BT_4_0,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC],
            max_paired_devices=7,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="TI",
            model="WL1271",
            standards=[WiFiStandard.WIFI_4],
            bands=WiFiBand.BAND_2_4GHZ,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Mazda 3 2014-2018",
            "Mazda 6 2014-2020",
            "Mazda CX-5 2016-2020",
            "Mazda CX-9 2016-2020",
            "Mazda MX-5 2016-2020",
            "Mazda CX-3 2016-2020",
        ],
        year_range="2014-2020",
    )


def _make_cmu_v2_spec() -> HeadUnitSpec:
    """CMU v2: 2021+ with TI Jacinto and new WiFi module."""
    return HeadUnitSpec(
        platform_name="Mazda Connect CMU (v2)",
        manufacturer="Mazda",
        soc="TI Jacinto DRA821",
        soc_arch="ARM Cortex-A72 + Cortex-R5F",
        os="Linux 4.14 (custom)",
        storage="32GB eMMC",
        ram="4GB LPDDR4",
        display_size="10.25-inch",
        display_res="1920x720",
        fm_tuner_chip="NXP TEF668x",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174A",
            bt_version=BTVersion.BT_5_0,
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
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=[
            "Mazda 3 2021+",
            "Mazda CX-30 2021+",
            "Mazda CX-5 2021+",
            "Mazda CX-50 2023+",
            "Mazda CX-90 2024+",
        ],
        year_range="2021+",
    )


class MazdaConnectEmulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, cmu_version: int = 1):
        self._cmu_version = cmu_version
        spec_fn = _make_cmu_v2_spec if cmu_version >= 2 else _make_cmu_v1_spec
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._cmu_version >= 2:
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V1_6,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=1920,
                screen_height=720,
            )
        return AACapabilities(
            supports_wireless=False,
            supports_wired=True,
            max_protocol_version=AAProtocolVersion.V1_3,
            wifi_direct_capable=False,
            screen_width=800,
            screen_height=480,
        )

    def get_known_firmware(self):
        if self._cmu_version >= 2:
            return [
                FirmwareInfo("74.00.230A", "US", "2023-01-15",
                             notes="Wireless AA + CarPlay, improved BT"),
                FirmwareInfo("74.00.250A", "US", "2023-06-01",
                             notes="Latest US"),
                FirmwareInfo("74.00.250E", "EU", "2023-06-01",
                             notes="EU band + maps", fixes_fm=True),
            ]
        return [
            FirmwareInfo("56.00.100", "US", "2016-03-01",
                         notes="Initial release"),
            FirmwareInfo("59.00.502", "US", "2018-04-01",
                         notes="Apple CarPlay + Android Auto (wired via retrofit)"),
            FirmwareInfo("70.00.100", "US", "2020-01-01",
                         notes="Final major CMU v1 update"),
            FirmwareInfo("70.00.110", "EU", "2020-02-01",
                         notes="EU build, correct FM band",
                         fixes_fm=True),
            FirmwareInfo("70.00.130", "US", "2021-06-01",
                         notes="Community-found late build"),
        ]

    def get_known_issues(self):
        issues = []
        if self._cmu_version == 1:
            issues.append({
                "id": "MAZDA-WAA-001",
                "severity": "high",
                "title": "No wireless Android Auto on CMU v1",
                "description": "CMU v1 (i.MX6) uses TI WL1271 which is 2.4GHz only, "
                              "no WiFi Direct. Wireless AA requires WiFi Direct + 5GHz. "
                              "No firmware update can fix this — hardware limitation.",
                "fix": "Upgrade to CMU v2 hardware (retrofit kit available for some models)",
            })
        if self.region == Region.US:
            issues.append({
                "id": "MAZDA-FM-001",
                "severity": "medium",
                "title": "US FM grid misses EU frequencies",
                "description": "US-spec Mazda Connect uses 200kHz FM steps. "
                              "EU 100kHz frequencies (87.6, 95.8, 100.0, etc.) unreachable.",
                "fix": "Flash EU firmware variant or use MZD-AIO tweaker region patch",
            })
        if self._cmu_version == 1:
            issues.append({
                "id": "MAZDA-AA-001",
                "severity": "medium",
                "title": "Android Auto requires USB retrofit kit on pre-2018 models",
                "description": "Pre-2018 CMU v1 firmware has no Android Auto. Mazda sold a "
                              "retrofit USB hub kit (TK78-66-9U0C) and firmware 59.00.502+.",
                "fix": "Install Mazda AA retrofit kit + firmware update",
            })
        return issues

    def mzd_aio_tweaks(self) -> dict:
        """Simulate MZD-AIO-TI tweaker operations (community tool for CMU v1)."""
        return {
            "tool": "MZD-AIO-TI (MazdaTweaks)",
            "compatible": self._cmu_version == 1,
            "available_tweaks": [
                {"name": "Region Change", "desc": "Change FM band region US↔EU↔JP",
                 "modifies": "/jci/settings/configurations/region.json"},
                {"name": "Speedometer Tweak", "desc": "Show speed on main screen"},
                {"name": "Background Rotation", "desc": "Custom wallpapers"},
                {"name": "Disclaimer Removal", "desc": "Skip safety disclaimer on boot"},
                {"name": "Order of Audio Source", "desc": "Reorder source list"},
                {"name": "SSH Access", "desc": "Enable SSH on port 22 via USB ethernet",
                 "modifies": "/jci/scripts/stage_wifi.sh"},
            ] if self._cmu_version == 1 else [],
            "warning": "CMU v2 has secure boot — MZD-AIO does not work on v2",
        }
