"""Ford SYNC 3 head unit emulator.

SYNC 3 runs QNX on a TI DRA7xx (Jacinto 6) SoC. Found in 2016+ Ford and
Lincoln vehicles. Early versions were USB-only Android Auto; wireless AA
was added via firmware on some models in 2020+.

Known US→EU issues:
- US-spec SYNC 3 uses 200kHz FM step; some grey-import Fords in Europe
  can't tune odd EU frequencies (87.6, 87.8, 100.0, etc.)
- RBDS vs RDS region mismatch
- Navigation region lock
"""

from ..common import (
    RadioEmulatorBase, HeadUnitSpec, FirmwareInfo, Region,
    BTChipConfig, BTProfile, BTVersion, BTCodec,
    WiFiChipConfig, WiFiStandard, WiFiBand,
    AACapabilities, AAProtocolVersion,
)


def _make_sync3_spec() -> HeadUnitSpec:
    return HeadUnitSpec(
        platform_name="Ford SYNC 3",
        manufacturer="Ford",
        soc="TI DRA7xx (Jacinto 6)",
        soc_arch="ARM Cortex-A15 dual-core @ 1.5GHz",
        os="QNX 6.6",
        storage="32GB eMMC",
        ram="2GB DDR3L",
        display_size="8-inch",
        display_res="800x480",
        fm_tuner_chip="NXP TEF6686HN",
        bt_chip=BTChipConfig(
            manufacturer="TI",
            model="WL1837MOD",
            bt_version=BTVersion.BT_4_2,
            ble_support=True,
            supported_profiles=[
                BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP,
                BTProfile.PBAP, BTProfile.MAP, BTProfile.SPP,
            ],
            supported_codecs=[BTCodec.SBC, BTCodec.AAC],
            max_paired_devices=12,
            simultaneous_connections=2,
        ),
        wifi_chip=WiFiChipConfig(
            manufacturer="TI",
            model="WL1837MOD",
            standards=[WiFiStandard.WIFI_4, WiFiStandard.WIFI_5],
            bands=WiFiBand.DUAL_BAND,
            wifi_direct=True,
            max_tx_power_dbm=18,
            mimo="1x1",
            combo_with_bt=True,
        ),
        models_affected=[
            "Ford Focus 2016-2018",
            "Ford Fusion 2016-2020",
            "Ford Escape 2017-2019",
            "Ford Edge 2016-2020",
            "Ford Explorer 2016-2019",
            "Ford Mustang 2016-2020",
            "Ford F-150 2016-2020",
            "Ford Ranger 2019-2020",
            "Lincoln MKZ 2016-2020",
            "Lincoln Nautilus 2019-2020",
        ],
        year_range="2016-2020",
    )


class FordSync3Emulator(RadioEmulatorBase):
    """Emulates Ford SYNC 3 head unit behavior.

    SYNC 3 APIM (Accessory Protocol Interface Module) firmware versions:
    - 1.x: initial release, no Android Auto
    - 2.x: added Apple CarPlay and Android Auto (wired)
    - 3.0-3.3: various improvements
    - 3.4.x: added wireless Android Auto on some hardware revisions
    """

    def __init__(self, region: Region = Region.US, hw_revision: str = "APIM_3.4"):
        self._hw_revision = hw_revision
        super().__init__(_make_sync3_spec(), region)

    def _build_aa_capabilities(self) -> AACapabilities:
        wireless = self._hw_revision >= "APIM_3.4"
        return AACapabilities(
            supports_wireless=wireless,
            supports_wired=True,
            max_protocol_version=AAProtocolVersion.V1_6 if wireless else AAProtocolVersion.V1_4,
            wifi_direct_capable=True,
            wifi_band_5ghz=True,
            screen_width=800,
            screen_height=480,
            screen_dpi=160,
            touch_screen=True,
        )

    def get_known_firmware(self):
        return [
            FirmwareInfo("2.2.18164", "US", "2017-06-01",
                         notes="Initial CarPlay/AA support"),
            FirmwareInfo("3.0.20204", "US", "2018-10-01",
                         notes="Stability improvements"),
            FirmwareInfo("3.3.19052", "US", "2019-05-01",
                         notes="Performance and Waze support"),
            FirmwareInfo("3.4.20196", "US", "2020-07-01",
                         notes="Wireless Android Auto on compatible APIM",
                         adds_wireless_aa=True),
            FirmwareInfo("3.4.21194", "US", "2021-07-01",
                         notes="Latest US build",
                         adds_wireless_aa=True),
            FirmwareInfo("3.4.21265", "EU", "2021-09-01",
                         notes="EU build with correct FM band",
                         fixes_fm=True, adds_wireless_aa=True),
            FirmwareInfo("3.4.22251", "EU", "2022-09-01",
                         notes="Latest EU build",
                         fixes_fm=True, adds_wireless_aa=True),
        ]

    def get_known_issues(self):
        issues = []
        if self.region == Region.US:
            issues.append({
                "id": "SYNC3-FM-001",
                "severity": "medium",
                "title": "US FM grid 200kHz cannot tune EU odd frequencies",
                "description": "US-spec SYNC 3 uses 200kHz FM stepping (87.9, 88.1, 88.3...). "
                              "In EU, frequencies like 87.6, 100.0, 95.8 etc. are valid but "
                              "unreachable. ~50% of EU stations are on these 'odd' frequencies.",
                "fix": "Flash EU firmware (changes region tables in NXP TEF6686 tuner config)",
            })
            issues.append({
                "id": "SYNC3-RDS-001",
                "severity": "low",
                "title": "RBDS instead of RDS",
                "description": "US uses RBDS (North American variant). EU uses RDS. "
                              "Station names, traffic announcements may not decode correctly.",
                "fix": "EU firmware sets RDS mode in tuner config",
            })
        if not self._hw_revision >= "APIM_3.4":
            issues.append({
                "id": "SYNC3-WAA-001",
                "severity": "medium",
                "title": "Wireless Android Auto not available",
                "description": "APIM hardware revision below 3.4 or firmware too old. "
                              "WiFi Direct hardware is present (WL1837MOD) but wireless AA "
                              "is not enabled in firmware.",
                "fix": "Update to firmware 3.4.20196+ on compatible APIM hardware",
            })
        return issues

    def sync3_as_built_config(self) -> dict:
        """Emulate Ford as-built configuration relevant to radio region."""
        return {
            "module": "APIM (7D0)",
            "block": "DE00",
            "region_byte": "01" if self.region == Region.US else "07",
            "fm_band_config": {
                "US": "01 (87.9-107.9, 200kHz)",
                "EU": "07 (87.5-108.0, 100kHz)",
                "current": self.region.value,
            },
            "rds_mode": "RBDS" if self.region == Region.US else "RDS",
            "nav_region": self.region.value,
            "hw_revision": self._hw_revision,
        }

    def forscan_region_change(self, target_region: Region) -> dict:
        """Simulate FORScan-based region change (common community fix)."""
        changes = {
            "tool": "FORScan",
            "module": "APIM (7D0)",
            "changes": [],
        }
        if target_region == Region.EU and self.region == Region.US:
            changes["changes"] = [
                {"address": "DE00-01-01", "old": "01", "new": "07", "desc": "FM region US→EU"},
                {"address": "DE01-01-01", "old": "75", "new": "50", "desc": "De-emphasis 75µs→50µs"},
                {"address": "DE02-01-01", "old": "01", "new": "00", "desc": "RDS mode RBDS→RDS"},
            ]
            self.set_region(target_region)
        changes["warning"] = ("Region change via FORScan only adjusts the APIM config. "
                              "For full functionality, flash EU firmware for matching "
                              "nav maps and voice prompts.")
        return changes
