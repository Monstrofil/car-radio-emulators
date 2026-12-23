"""Wireless Android Auto protocol emulation layer.

Android Auto uses WiFi Direct (P2P) for the wireless transport.
The head unit acts as a WiFi Direct Group Owner (GO).
Protocol: USB over IP (AOAv2 → TCP), mDNS for discovery.
"""

from dataclasses import dataclass, field
from enum import Enum, IntEnum
from typing import Optional, List


class AATransport(Enum):
    USB = "usb"
    WIFI_DIRECT = "wifi_direct"
    WIFI_PROJECTION = "wifi_projection"  # newer WiFi-based


class AAProtocolVersion(IntEnum):
    V1_0 = 0x0100  # initial USB-only
    V1_1 = 0x0101
    V1_2 = 0x0102
    V1_3 = 0x0103
    V1_4 = 0x0104
    V1_5 = 0x0105  # wireless AA support added
    V1_6 = 0x0106
    V1_7 = 0x0107
    V2_0 = 0x0200  # Android Auto 2.0 redesign


class AAConnectionState(Enum):
    DISCONNECTED = "disconnected"
    DISCOVERING = "discovering"
    ASSOCIATING = "associating"
    CONNECTED = "connected"
    STREAMING = "streaming"
    ERROR = "error"


@dataclass
class AACapabilities:
    supports_wireless: bool = False
    supports_wired: bool = True
    max_protocol_version: AAProtocolVersion = AAProtocolVersion.V1_6
    wifi_direct_capable: bool = False
    wifi_band_5ghz: bool = False
    screen_width: int = 800
    screen_height: int = 480
    screen_dpi: int = 160
    touch_screen: bool = True
    night_mode_support: bool = True
    media_codec_support: List[str] = field(default_factory=lambda: ["H264", "AAC"])


@dataclass
class WirelessAAConfig:
    """Configuration for wireless Android Auto on a head unit."""
    enabled: bool = False
    wifi_direct_go: bool = True  # head unit is Group Owner
    p2p_device_name: str = "CarHeadUnit"
    p2p_ssid_prefix: str = "DIRECT-"
    ip_address: str = "192.168.49.1"
    tcp_port: int = 5277
    mdns_service_type: str = "_androidauto._tcp"
    security: str = "WPA2"
    band_preference: str = "5GHz"


class WirelessAAEmulator:
    """Emulates the wireless Android Auto handshake and state machine."""

    def __init__(self, capabilities: AACapabilities, config: WirelessAAConfig):
        self.capabilities = capabilities
        self.config = config
        self.state = AAConnectionState.DISCONNECTED
        self._paired_devices: List[str] = []

    def can_enable_wireless(self) -> dict:
        """Check if wireless AA can be enabled given hardware capabilities."""
        issues = []
        if not self.capabilities.wifi_direct_capable:
            issues.append("WiFi Direct not supported by WiFi chip")
        if not self.capabilities.supports_wireless:
            issues.append("Wireless AA not enabled in firmware")
        if self.capabilities.max_protocol_version < AAProtocolVersion.V1_5:
            issues.append(f"Protocol version {self.capabilities.max_protocol_version:#06x} "
                         f"too old — need >= 1.5")
        return {
            "can_enable": len(issues) == 0,
            "issues": issues,
            "wifi_direct": self.capabilities.wifi_direct_capable,
            "5ghz": self.capabilities.wifi_band_5ghz,
        }

    def start_discovery(self) -> dict:
        check = self.can_enable_wireless()
        if not check["can_enable"]:
            self.state = AAConnectionState.ERROR
            return {"state": self.state.value, "error": check["issues"]}
        self.state = AAConnectionState.DISCOVERING
        return {
            "state": self.state.value,
            "p2p_device_name": self.config.p2p_device_name,
            "mdns_service": self.config.mdns_service_type,
            "ip": self.config.ip_address,
            "port": self.config.tcp_port,
        }

    def associate(self, phone_mac: str) -> dict:
        if self.state != AAConnectionState.DISCOVERING:
            return {"error": f"Cannot associate in state {self.state.value}"}
        self.state = AAConnectionState.ASSOCIATING
        self._paired_devices.append(phone_mac)
        return {"state": self.state.value, "phone": phone_mac}

    def connect(self) -> dict:
        if self.state != AAConnectionState.ASSOCIATING:
            return {"error": f"Cannot connect in state {self.state.value}"}
        self.state = AAConnectionState.CONNECTED
        return {
            "state": self.state.value,
            "protocol_version": f"{self.capabilities.max_protocol_version:#06x}",
            "transport": AATransport.WIFI_DIRECT.value,
            "resolution": f"{self.capabilities.screen_width}x{self.capabilities.screen_height}",
        }

    def disconnect(self):
        self.state = AAConnectionState.DISCONNECTED
        return {"state": self.state.value}
