"""Toyota Entune / Audio Multimedia head unit emulator.

Entune 3.0: Renesas R-Car E2, Yocto Linux. Found in 2018-2022 models.
Audio Multimedia: newer platform in 2023+ models.

Known issues:
- Entune 3.0 has WiFi for connected services but no wireless AA
- Toyota was very late to add wireless Android Auto (2024+ models only)
- US-spec units have 200kHz FM step
- Entune App Suite discontinued October 2023
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_entune3_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Toyota Entune 3.0",
        manufacturer="Toyota",
        soc="Renesas R-Car E2 (R8A77430)",
        soc_arch="ARM Cortex-A7 dual-core @ 1GHz",
        os="Linux (Yocto/Poky)",
        storage="16GB eMMC",
        ram="1GB DDR3",
        display_size="8-inch",
        display_res="800x480",
        fm_tuner_chip="Silicon Labs Si4796",
        bt_chip=BTChipConfig(
            manufacturer="Marvell",
            model="88W8897",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=5,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Marvell",
            model="88W8897",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=False,  # used only for connected services, not P2P
            combo_with_bt=True,
        ),
        models_affected=[
            "Toyota Camry 2018-2022",
            "Toyota Corolla 2019-2022",
            "Toyota RAV4 2019-2022",
            "Toyota Highlander 2020-2022",
            "Toyota Tacoma 2020-2022",
            "Toyota 4Runner 2020-2022",
            "Toyota Tundra 2020-2021",
            "Toyota Prius 2019-2022",
            "Lexus ES 2019-2022",
            "Lexus NX 2018-2021",
        ],
        year_range="2018-2022",
    )


def _make_audio_multimedia_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Toyota Audio Multimedia",
        manufacturer="Toyota",
        soc="Qualcomm SA8155P",
        soc_arch="ARM Cortex-A76 + Cortex-A55",
        os="Android Automotive",
        storage="64GB UFS",
        ram="4GB LPDDR4",
        display_size="12.3-inch",
        display_res="1920x720",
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
            "Toyota Tundra 2022+",
            "Toyota Sequoia 2023+",
            "Toyota Crown 2023+",
            "Toyota Grand Highlander 2024+",
            "Toyota Camry 2025+",
            "Toyota RAV4 2024+",
            "Lexus TX 2024+",
            "Lexus GX 2024+",
        ],
        year_range="2022+",
    )


class ToyotaEntuneEmulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, platform: str = "entune3"):
        self._platform = platform
        spec_fn = _make_audio_multimedia_spec if platform == "audio_multimedia" else _make_entune3_spec
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._platform == "audio_multimedia":
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V2_0,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=1920,
                screen_height=720,
                screen_dpi=200,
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
        if self._platform == "audio_multimedia":
            return [
                FirmwareInfo("AM_0101", "US", "2022-11-01",
                             notes="Initial release (Tundra 2022)"),
                FirmwareInfo("AM_0205", "US", "2023-05-01",
                             notes="Wireless AA added for more models",
                             adds_wireless_aa=True),
                FirmwareInfo("AM_0310", "US", "2024-03-01",
                             notes="Stability and BT improvements"),
            ]
        return [
            FirmwareInfo("ENT3_1810", "US", "2018-10-01",
                         notes="Initial Entune 3.0"),
            FirmwareInfo("ENT3_1912", "US", "2019-12-01",
                         notes="Android Auto support added"),
            FirmwareInfo("ENT3_2106", "US", "2021-06-01",
                         notes="Apple CarPlay + Amazon Alexa"),
            FirmwareInfo("ENT3_2208", "US", "2022-08-01",
                         notes="Final Entune 3.0 update"),
            FirmwareInfo("ENT3_2208_EU", "EU", "2022-08-01",
                         notes="EU build", fixes_fm=True),
        ]

    def get_known_issues(self):
        issues = []
        if self._platform == "entune3":
            issues.append({
                "id": "TOYOTA-WAA-001",
                "severity": "high",
                "title": "No wireless Android Auto on Entune 3.0",
                "description": "Marvell 88W8897 supports WiFi 5 dual-band but Toyota did "
                              "not enable WiFi Direct — WiFi is used only for connected "
                              "services (weather, fuel, etc.). No firmware update can enable "
                              "wireless AA without P2P mode.",
                "fix": "No fix — upgrade to Audio Multimedia platform (2022+ models)",
            })
            issues.append({
                "id": "TOYOTA-APP-001",
                "severity": "low",
                "title": "Entune App Suite discontinued",
                "description": "Toyota shut down Entune App Suite servers on October 30, 2023. "
                              "Connected services (Slacker Radio, Yelp, etc.) no longer work.",
                "fix": "None — services permanently discontinued",
            })
        if self.region == Region.US:
            issues.append({
                "id": "TOYOTA-FM-001",
                "severity": "medium",
                "title": "US FM band 200kHz stepping",
                "description": "US-spec Toyota radios use 200kHz FM step. "
                              "Cannot tune EU even-decimal frequencies.",
                "fix": "EU firmware flash or dealer region code change",
            })
        return issues
