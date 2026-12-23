"""Bluetooth stack emulation for automotive head units.

Covers BT Classic (A2DP, HFP, AVRCP, PBAP) and BLE profiles
commonly found in car infotainment systems.
"""

from dataclasses import dataclass, field
from enum import Enum
from typing import List, Optional, Dict


class BTProfile(Enum):
    A2DP = "A2DP"       # audio streaming
    HFP = "HFP"         # hands-free
    AVRCP = "AVRCP"     # media control
    PBAP = "PBAP"       # phonebook
    MAP = "MAP"          # message access
    SPP = "SPP"          # serial port
    PAN = "PAN"          # personal area network
    OPP = "OPP"          # object push


class BTVersion(Enum):
    BT_2_1 = "2.1+EDR"
    BT_3_0 = "3.0+HS"
    BT_4_0 = "4.0"
    BT_4_1 = "4.1"
    BT_4_2 = "4.2"
    BT_5_0 = "5.0"
    BT_5_1 = "5.1"
    BT_5_2 = "5.2"


class BTCodec(Enum):
    SBC = "SBC"
    AAC = "AAC"
    APTX = "aptX"
    APTX_HD = "aptX HD"
    LDAC = "LDAC"
    LC3 = "LC3"


@dataclass
class BTChipConfig:
    """Represents a specific Bluetooth chip found in a head unit."""
    manufacturer: str           # e.g., "Qualcomm", "Broadcom", "TI"
    model: str                  # e.g., "QCA6174", "BCM4356", "WL1837"
    bt_version: BTVersion = BTVersion.BT_4_2
    ble_support: bool = True
    supported_profiles: List[BTProfile] = field(default_factory=lambda: [
        BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP, BTProfile.PBAP
    ])
    supported_codecs: List[BTCodec] = field(default_factory=lambda: [
        BTCodec.SBC, BTCodec.AAC
    ])
    max_paired_devices: int = 8
    simultaneous_connections: int = 2


@dataclass
class BTState:
    powered: bool = False
    discoverable: bool = False
    device_name: str = "Car Audio"
    paired_devices: Dict[str, str] = field(default_factory=dict)  # mac -> name
    connected_device: Optional[str] = None
    active_profiles: List[BTProfile] = field(default_factory=list)
    audio_streaming: bool = False


class BTEmulator:
    """Emulates Bluetooth behavior of a car head unit."""

    def __init__(self, chip: BTChipConfig):
        self.chip = chip
        self.state = BTState()

    def power_on(self, device_name: str = "Car Audio") -> dict:
        self.state.powered = True
        self.state.device_name = device_name
        self.state.discoverable = True
        return {
            "powered": True,
            "name": device_name,
            "bt_version": self.chip.bt_version.value,
            "profiles": [p.value for p in self.chip.supported_profiles],
        }

    def pair(self, mac: str, name: str) -> dict:
        if not self.state.powered:
            return {"error": "BT not powered on"}
        if len(self.state.paired_devices) >= self.chip.max_paired_devices:
            return {"error": f"Max paired devices ({self.chip.max_paired_devices}) reached"}
        self.state.paired_devices[mac] = name
        return {"paired": True, "mac": mac, "name": name}

    def connect(self, mac: str, profiles: Optional[List[BTProfile]] = None) -> dict:
        if mac not in self.state.paired_devices:
            return {"error": f"Device {mac} not paired"}
        self.state.connected_device = mac
        self.state.active_profiles = profiles or [
            BTProfile.A2DP, BTProfile.HFP, BTProfile.AVRCP
        ]
        return {
            "connected": True,
            "mac": mac,
            "name": self.state.paired_devices[mac],
            "profiles": [p.value for p in self.state.active_profiles],
        }

    def start_audio(self, codec: Optional[BTCodec] = None) -> dict:
        if not self.state.connected_device:
            return {"error": "No device connected"}
        if BTProfile.A2DP not in self.state.active_profiles:
            return {"error": "A2DP not active"}
        selected_codec = codec or self.chip.supported_codecs[0]
        if selected_codec not in self.chip.supported_codecs:
            selected_codec = BTCodec.SBC  # fallback
        self.state.audio_streaming = True
        return {
            "streaming": True,
            "codec": selected_codec.value,
            "device": self.state.paired_devices[self.state.connected_device],
        }

    def disconnect(self):
        self.state.connected_device = None
        self.state.active_profiles = []
        self.state.audio_streaming = False
        return {"disconnected": True}
