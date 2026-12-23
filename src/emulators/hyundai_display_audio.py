"""Hyundai/Kia Display Audio head unit emulator.

Gen5W (AVN5W): Telechips TCC893x, found in 2015-2019 vehicles.
ccNC/ccIC: newer platform in 2020+ vehicles with 12.3-inch displays.

Known issues:
- Gen5W has WiFi hardware but wireless AA was not enabled in firmware
- Community USB-stick hack (Open-HMG) enables wireless CarPlay/AA on Gen5W
- US-spec units imported to EU may have FM band issues
- ccNC units got wireless AA via OTA in 2023-2024
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_gen5w_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Hyundai/Kia Gen5W (AVN5W)",
        manufacturer="Hyundai/Kia",
        soc="Telechips TCC8935",
        soc_arch="ARM Cortex-A9 @ 1.2GHz",
        os="Linux (custom)",
        storage="8GB eMMC",
        ram="1GB DDR3",
        display_size="8-inch / 10.25-inch",
        display_res="1280x720",
        fm_tuner_chip="NXP TEF6686",
        bt_chip=BTChipConfig(
            manufacturer="Broadcom",
            model="BCM4354",
            bt_version=BTVersion.BT_4_1,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=5,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="Broadcom",
            model="BCM4354",
            standards=[WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            combo_with_bt=True,
        ),
        models_affected=[
            "Hyundai Sonata 2015-2019",
            "Hyundai Tucson 2016-2019",
            "Hyundai Elantra 2017-2019",
            "Hyundai Santa Fe 2016-2019",
            "Kia Optima 2016-2019",
            "Kia Sportage 2017-2019",
            "Kia Sorento 2016-2019",
            "Kia Stinger 2018-2019",
        ],
        year_range="2015-2019",
    )


def _make_ccnc_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Hyundai/Kia ccNC",
        manufacturer="Hyundai/Kia",
        soc="Qualcomm SA8155P",
        soc_arch="ARM Cortex-A76 + Cortex-A55",
        os="Android Automotive (custom)",
        storage="64GB UFS",
        ram="6GB LPDDR4X",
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
            supported_codecs=[BTCodec.SBC, BTCodec.AAC, BTCodec.APTX, BTCodec.APTX_HD, BTCodec.LDAC],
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
        models_affected=[
            "Hyundai Ioniq 5 2022+",
            "Hyundai Ioniq 6 2023+",
            "Hyundai Tucson 2022+",
            "Hyundai Santa Fe 2024+",
            "Hyundai Sonata 2024+",
            "Kia EV6 2022+",
            "Kia EV9 2024+",
            "Kia Sportage 2023+",
            "Kia Sorento 2024+",
            "Genesis GV60 2023+",
        ],
        year_range="2022+",
    )


class HyundaiDisplayAudioEmulator(RadioEmulatorBase):

    def __init__(self, region: Region = Region.US, generation: str = "gen5w"):
        self._generation = generation
        spec_fn = _make_ccnc_spec if generation == "ccnc" else _make_gen5w_spec
        super().__init__(spec_fn(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        if self._generation == "ccnc":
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
            supports_wireless=False,  # hardware capable but firmware-locked
            supports_wired=True,
            max_protocol_version=AAProtocolVersion.V1_4,
            wifi_direct_capable=True,  # BCM4354 supports P2P
            wifi_band_5ghz=True,
            screen_width=1280,
            screen_height=720,
        )

    def get_known_firmware(self):
        if self._generation == "ccnc":
            return [
                FirmwareInfo("221129_CCNC", "US", "2022-11-29",
                             notes="Initial release"),
                FirmwareInfo("230615_CCNC", "US", "2023-06-15",
                             notes="Wireless AA/CarPlay enabled via OTA",
                             adds_wireless_aa=True),
                FirmwareInfo("240301_CCNC", "US", "2024-03-01",
                             notes="Stability fixes"),
                FirmwareInfo("240301_CCNC_EU", "EU", "2024-03-01",
                             notes="EU build", fixes_fm=True),
            ]
        return [
            FirmwareInfo("AVN5W_190301", "US", "2019-03-01",
                         notes="Initial wired AA/CarPlay"),
            FirmwareInfo("AVN5W_200615", "US", "2020-06-15",
                         notes="Stability improvements"),
            FirmwareInfo("AVN5W_210801", "US", "2021-08-01",
                         notes="Final Gen5W update"),
            FirmwareInfo("AVN5W_210801_EU", "EU", "2021-08-01",
                         notes="EU build", fixes_fm=True),
        ]

    def get_known_issues(self):
        issues = []
        if self._generation == "gen5w":
            issues.append({
                "id": "HMG-WAA-001",
                "severity": "high",
                "title": "Wireless Android Auto disabled despite capable hardware",
                "description": "Gen5W has BCM4354 (WiFi 5 + WiFi Direct + 5GHz) — "
                              "fully capable of wireless AA. But Hyundai/Kia never enabled "
                              "it in firmware. Community USB-stick hack (Open-HMG) can enable it.",
                "fix": "Open-HMG hmgapi-wireless-cp-aa USB hack, or upgrade to ccNC",
                "hack_repo": "https://github.com/Open-HMG/hmgapi-wireless-cp-aa",
            })
        if self.region == Region.US:
            issues.append({
                "id": "HMG-FM-001",
                "severity": "medium",
                "title": "US FM band 200kHz stepping",
                "description": "US-spec units use 200kHz FM step. If imported to EU, "
                              "can't tune even-decimal frequencies.",
                "fix": "Region change via engineering mode or firmware swap",
            })
        return issues

    def gen5w_wireless_hack(self) -> dict:
        """Simulate the Open-HMG wireless CarPlay/AA USB-stick hack for Gen5W."""
        if self._generation != "gen5w":
            return {"error": "Hack is only for Gen5W units"}
        return {
            "hack": "Open-HMG hmgapi-wireless-cp-aa",
            "method": "USB stick with modified system files",
            "steps": [
                "1. Download hack files from GitHub repo",
                "2. Copy to FAT32 USB stick",
                "3. Insert USB into head unit USB port",
                "4. Head unit reboots and applies patch",
                "5. Wireless CarPlay/AA now available in settings",
            ],
            "what_it_does": [
                "Modifies /system/etc/wireless_projection.conf",
                "Enables WiFi Direct P2P Group Owner mode",
                "Patches Android Auto service to accept WiFi transport",
            ],
            "risks": [
                "Void warranty",
                "May not survive OTA firmware updates",
                "Some users report WiFi instability",
            ],
            "compatibility": "Gen5W units with BCM4354 WiFi chip (2015-2019 models)",
        }
