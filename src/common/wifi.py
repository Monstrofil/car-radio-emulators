"""WiFi subsystem emulation for automotive head units.

Covers infrastructure mode (connecting to hotspots), WiFi Direct (P2P for
wireless Android Auto / CarPlay), and hotspot mode.
"""

from dataclasses import dataclass, field
from enum import Enum
from typing import List, Optional, Dict


class WiFiStandard(Enum):
    WIFI_4 = "802.11n"
    WIFI_5 = "802.11ac"
    WIFI_6 = "802.11ax"


class WiFiBand(Enum):
    BAND_2_4GHZ = "2.4GHz"
    BAND_5GHZ = "5GHz"
    DUAL_BAND = "dual-band"


class WiFiMode(Enum):
    OFF = "off"
    STATION = "station"       # connected to AP
    AP = "ap"                  # hotspot mode
    P2P_GO = "p2p_go"         # WiFi Direct Group Owner (for wireless AA)
    P2P_CLIENT = "p2p_client"


@dataclass
class WiFiChipConfig:
    manufacturer: str         # "Qualcomm", "Broadcom", "TI", "Marvell"
    model: str                # "QCA6174", "BCM4356", "WL1837MOD"
    standards: List[WiFiStandard] = field(default_factory=lambda: [WiFiStandard.WIFI_4])
    bands: WiFiBand = WiFiBand.BAND_2_4GHZ
    wifi_direct: bool = False
    max_tx_power_dbm: int = 20
    mimo: str = "1x1"
    combo_with_bt: bool = True  # most automotive chips are combo WiFi+BT


@dataclass
class WiFiState:
    mode: WiFiMode = WiFiMode.OFF
    connected_ssid: Optional[str] = None
    ip_address: Optional[str] = None
    signal_dbm: int = -50
    channel: int = 0
    band: Optional[str] = None
    p2p_group_started: bool = False
    p2p_clients: List[str] = field(default_factory=list)


class WiFiEmulator:
    """Emulates WiFi behavior of a car head unit."""

    def __init__(self, chip: WiFiChipConfig):
        self.chip = chip
        self.state = WiFiState()

    def power_on(self, mode: WiFiMode = WiFiMode.STATION) -> dict:
        self.state.mode = mode
        return {
            "mode": mode.value,
            "chip": f"{self.chip.manufacturer} {self.chip.model}",
            "standards": [s.value for s in self.chip.standards],
            "bands": self.chip.bands.value,
            "wifi_direct": self.chip.wifi_direct,
        }

    def connect_to_ap(self, ssid: str, password: str = "") -> dict:
        if self.state.mode == WiFiMode.OFF:
            return {"error": "WiFi is off"}
        self.state.mode = WiFiMode.STATION
        self.state.connected_ssid = ssid
        self.state.ip_address = "192.168.1.100"
        return {
            "connected": True,
            "ssid": ssid,
            "ip": self.state.ip_address,
            "band": "5GHz" if WiFiBand.BAND_5GHZ in [self.chip.bands, WiFiBand.DUAL_BAND] else "2.4GHz",
        }

    def start_p2p_group(self) -> dict:
        """Start WiFi Direct group for wireless Android Auto."""
        if not self.chip.wifi_direct:
            return {"error": "WiFi Direct not supported by chip"}
        self.state.mode = WiFiMode.P2P_GO
        self.state.p2p_group_started = True
        self.state.ip_address = "192.168.49.1"
        return {
            "mode": "p2p_go",
            "ip": self.state.ip_address,
            "ssid": f"DIRECT-aa-CarUnit",
            "band": "5GHz" if self.chip.bands in [WiFiBand.BAND_5GHZ, WiFiBand.DUAL_BAND] else "2.4GHz",
        }

    def start_hotspot(self, ssid: str = "CarWiFi", password: str = "carwifi123") -> dict:
        self.state.mode = WiFiMode.AP
        self.state.ip_address = "192.168.43.1"
        return {
            "mode": "ap",
            "ssid": ssid,
            "ip": self.state.ip_address,
        }

    def get_capabilities(self) -> dict:
        return {
            "chip": f"{self.chip.manufacturer} {self.chip.model}",
            "wifi_direct": self.chip.wifi_direct,
            "5ghz": self.chip.bands in [WiFiBand.BAND_5GHZ, WiFiBand.DUAL_BAND],
            "standards": [s.value for s in self.chip.standards],
            "can_wireless_aa": self.chip.wifi_direct and self.chip.bands != WiFiBand.BAND_2_4GHZ,
            "combo_bt": self.chip.combo_with_bt,
        }
