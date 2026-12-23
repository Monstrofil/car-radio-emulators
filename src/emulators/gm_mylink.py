"""GM MyLink / IntelliLink head unit emulator.

IO5/IO6 radio modules found in 2014-2019 Chevrolet, Buick, GMC, Cadillac.
Newer IOS (Infotainment 3) uses Intel Atom x7-A3960 + Green Hills/Android.

Known issues:
- FM radio can tune only to odd frequencies (200kHz step) — confirmed by GM-Volt owners
- No wireless Android Auto on IO5/IO6 — hardware upgrade needed
- No documented region change procedure found
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_io6_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="GM MyLink IO6",
        manufacturer="GM (Chevrolet/Buick/GMC)",
        soc="Renesas R-Car H3 (R8A77951)",
        soc_arch="ARM Cortex-A57 quad + Cortex-A53 quad",
        os="Linux (custom) + Green Hills INTEGRITY (safety)",
        storage="32GB eMMC",
        ram="4GB LPDDR4",
        display_size="8-inch",
        display_res="800x480",
        fm_tuner_chip="Silicon Labs Si4769",
        bt_chip=BTChipConfig(
            manufacturer="Qualcomm",
            model="QCA6174A",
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
            model="QCA6174A",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=False,
            combo_with_bt=True,
        ),
        models_affected=[
            "Chevrolet Silverado 2016-2019",
            "Chevrolet Colorado 2016-2019",
            "Chevrolet Equinox 2018-2019",
            "Chevrolet Malibu 2016-2019",
            "Chevrolet Cruze 2016-2019",
            "Chevrolet Volt 2016-2019",
            "GMC Sierra 2016-2019",
            "Buick Encore 2017-2019",
            "Cadillac XT5 2017-2019",
        ],
        year_range="2016-2019",
    )


def _make_ios_spec() -> HeadUnitSpec:
    """GM Infotainment 3 (IOS) — 2019+ models with Intel Atom."""
    return HeadUnitSpec(
        platform_name="GM Infotainment 3 (IOS)",
        manufacturer="GM (Chevrolet/Buick/GMC/Cadillac)",
        soc="Intel Atom x7-A3960",
        soc_arch="x86_64 (Tremont cores)",
        os="Android Automotive + Green Hills INTEGRITY",
        storage="64GB eMMC",
        ram="6GB LPDDR4",
        display_size="10.2-inch / 13.4-inch",
        display_res="1280x720 / 2400x900",
        fm_tuner_chip="NXP TEF668x",
        bt_chip=BTChipConfig(
            manufacturer="Intel",
            model="AX201",
            bt_version=BTVersion.BT_5_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX, BTCodec.LC3],
            max_paired_devices=10,
            simultaneous_connections=3,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Intel",
            model="AX201",
            standards=[WiFiStandard.WIFI_6],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=[
            "Chevrolet Silverado 2022+",
            "Chevrolet Tahoe 2021+",
            "Chevrolet Suburban 2021+",
            "Chevrolet Blazer EV 2024+",
            "Chevrolet Equinox EV 2024+",
            "GMC Sierra 2022+",
            "GMC Hummer EV 2022+",
            "Cadillac Escalade 2021+",
            "Cadillac Lyriq 2023+",
        ],
        year_range="2019+",
    )


class GMMyLinkEmulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, platform: str = "io6"):
        self._platform = platform
        spec_fn = _make_ios_spec if platform == "ios" else _make_io6_spec
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._platform == "ios":
            return AACapabilities(
                supports_wireless=True,
                supports_wired=True,
                max_protocol_version=AAProtocolVersion.V2_0,
                wifi_direct_capable=True,
                wifi_band_5ghz=True,
                screen_width=2400,
                screen_height=900,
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
        if self._platform == "ios":
            return [
                FirmwareInfo("IOS3_2103", "US", "2021-03-01",
                             notes="Initial IOS (Tahoe/Escalade)"),
                FirmwareInfo("IOS3_2306", "US", "2023-06-01",
                             notes="Wireless AA + performance improvements",
                             adds_wireless_aa=True),
            ]
        return [
            FirmwareInfo("IO6_1612", "US", "2016-12-01",
                         notes="Initial MyLink IO6"),
            FirmwareInfo("IO6_1803", "US", "2018-03-01",
                         notes="Android Auto + CarPlay wired"),
            FirmwareInfo("IO6_1906", "US", "2019-06-01",
                         notes="Final IO6 update"),
        ]

    def get_known_issues(self):
        issues = []
        if self.region == Region.US:
            issues.append({
                "id": "GM-FM-001",
                "severity": "high",
                "title": "FM tunes odd frequencies only (200kHz step)",
                "description": "Confirmed by GM-Volt.com owners: 'FM radio can tune only to "
                              "odd frequencies such as 101.9 FM.' No documented region change "
                              "procedure exists for GM head units.",
                "fix": "No known software fix. Hardware supports worldwide FM (Si4769/TEF668x) "
                       "but GM does not expose region coding to aftermarket tools.",
            })
        if self._platform == "io6":
            issues.append({
                "id": "GM-WAA-001",
                "severity": "medium",
                "title": "No wireless Android Auto on IO5/IO6",
                "description": "IO5/IO6 uses QCA6174A which supports WiFi Direct, but GM "
                              "firmware does not enable it. TSB 16-NA-042 covers wired AA only. "
                              "Wireless AA requires IO3 (IOS) hardware upgrade.",
                "fix": "Upgrade to Infotainment 3 (IOS) module — requires new HMI, radio module, USB hub",
            })
        return issues
