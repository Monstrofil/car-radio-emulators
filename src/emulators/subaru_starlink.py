"""Subaru Starlink head unit emulator.

Gen3 Starlink: NXP i.MX6, QNX (Harman manufactured).
Found in 2017-2023 Subaru models.

Known issues:
- No wireless Android Auto on Gen3 (2017-2023)
- 2024+ models got wireless AA via OTA
- US-spec units have standard 200kHz FM step issue
- System is notably closed — no community hacking tools comparable to FORScan/MZD-AIO
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_starlink_gen3_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Subaru Starlink Gen3",
        manufacturer="Subaru (Harman)",
        soc="NXP i.MX6 Quad",
        soc_arch="ARM Cortex-A9 quad-core @ 1.2GHz",
        os="QNX 6.6",
        storage="16GB eMMC",
        ram="2GB DDR3L",
        display_size="8-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4356",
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
            model="BCM4356",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Subaru Outback 2020-2023",
            "Subaru Forester 2019-2023",
            "Subaru Crosstrek 2018-2023",
            "Subaru Legacy 2020-2023",
            "Subaru Impreza 2017-2023",
            "Subaru WRX 2022-2023",
            "Subaru Ascent 2019-2023",
            "Subaru BRZ 2022-2023",
        ],
        year_range="2017-2023",
    )


def _make_starlink_gen4_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Subaru Starlink Gen4",
        manufacturer="Subaru",
        soc="Qualcomm SA8155P",
        soc_arch="ARM Cortex-A76 + Cortex-A55",
        os="Android Automotive",
        storage="64GB UFS",
        ram="4GB LPDDR4",
        display_size="11.6-inch",
        display_res="1920x1080",
        fm_tuner_chip="NXP TEF668x",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6390",
            bt_version=BTVersion.BT_5_1,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX, BTCodec.LDAC],
            max_paired_devices=10,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Qualcomm",
            model="QCA6390",
            standards=[WiFiStandard.WIFI_6],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=[
            "Subaru Outback 2024+",
            "Subaru Forester 2025+",
            "Subaru Crosstrek 2024+",
        ],
        year_range="2024+",
    )


class SubaruStarlinkEmulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, generation: int = 3):
        self._generation = generation
        spec_fn = _make_starlink_gen4_spec if generation >= 4 else _make_starlink_gen3_spec
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._generation >= 4:
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V2_0,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=1920,
                screen_height=1080,
                screen_dpi=190,
            )
        return AACapabilities(
            supports_wireless=False,
            supports_wired=True,
            max_protocol_version=AAProtocolVersion.V1_4,
            wifi_direct_capable=False,
            screen_width=800,
            screen_height=480,
        )

    def get_known_firmware(self):
        if self._generation >= 4:
            return [
                FirmwareInfo("SL4_2401", "US", "2024-01-01",
                             notes="Initial Gen4 Starlink"),
                FirmwareInfo("SL4_2406", "US", "2024-06-01",
                             notes="OTA with wireless AA",
                             adds_wireless_aa=True),
            ]
        return [
            FirmwareInfo("SL3_1909", "US", "2019-09-01",
                         notes="Initial Gen3 (Outback 2020)"),
            FirmwareInfo("SL3_2103", "US", "2021-03-01",
                         notes="Android Auto + CarPlay wired"),
            FirmwareInfo("SL3_2209", "US", "2022-09-01",
                         notes="Stability and BT improvements"),
            FirmwareInfo("SL3_2306", "US", "2023-06-01",
                         notes="Final Gen3 update"),
        ]

    def get_known_issues(self):
        issues = []
        if self._generation == 3:
            issues.append({
                "id": "SUBARU-WAA-001",
                "severity": "medium",
                "title": "No wireless Android Auto on Gen3 Starlink",
                "description": "BCM4356 supports WiFi 5 dual-band but Harman/Subaru "
                              "did not enable WiFi Direct P2P. WiFi is used only for "
                              "STARLINK connected services. No OTA update planned.",
                "fix": "Upgrade to Gen4 (2024+ models) or use third-party wireless AA adapter",
            })
        if self.region == Region.US:
            issues.append({
                "id": "SUBARU-FM-001",
                "severity": "medium",
                "title": "US FM band 200kHz stepping",
                "description": "Standard US 200kHz FM step. No known community tool for "
                              "Subaru region coding (unlike Ford FORScan or VW ODIS).",
                "fix": "No known fix — Subaru infotainment is a closed system",
            })
        return issues
