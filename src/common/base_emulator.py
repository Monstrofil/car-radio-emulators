"""Base class for all car head unit emulators."""

from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import Optional, List, Dict, Any

from .fm_band import Region, FM_BANDS, FMBandConfig, diagnose_region_mismatch
from .bluetooth import BTEmulator, BTChipConfig
from .wifi import WiFiEmulator, WiFiChipConfig
from .wireless_aa import WirelessAAEmulator, AACapabilities, WirelessAAConfig


@dataclass
class HeadUnitSpec:
    """Hardware specification of a car head unit."""
    platform_name: str           # e.g., "SYNC 3", "Mazda Connect CMU"
    manufacturer: str            # e.g., "Ford", "Mazda"
    soc: str                     # e.g., "TI OMAP DRA7xx", "Freescale i.MX6"
    soc_arch: str                # e.g., "ARM Cortex-A15", "ARM Cortex-A9"
    os: str                      # e.g., "QNX 6.6", "Linux 3.x", "Android"
    storage: str                 # e.g., "8GB eMMC"
    ram: str                     # e.g., "2GB DDR3"
    display_size: str            # e.g., "8-inch"
    display_res: str             # e.g., "800x480"
    fm_tuner_chip: str           # e.g., "NXP TEF6686", "Silicon Labs Si4749"
    bt_chip: BTChipConfig = field(default_factory=lambda: BTChipConfig("Generic", "BT4.2"))
    wifi_chip: WiFiChipConfig = field(default_factory=lambda: WiFiChipConfig("Generic", "WiFi-n"))
    can_bus: bool = True
    usb_ports: int = 1
    aux_input: bool = True
    models_affected: List[str] = field(default_factory=list)
    year_range: str = ""


@dataclass
class FirmwareInfo:
    version: str
    region: str
    release_date: str
    download_url: str = ""
    notes: str = ""
    fixes_fm: bool = False
    adds_wireless_aa: bool = False
    file_format: str = "USB"


class RadioEmulatorBase(ABC):
    """Base emulator class for car head units."""

    def __init__(self, spec: HeadUnitSpec, region: Region = Region.US):
        self.spec = spec
        self.region = region
        self.fm_band = FM_BANDS[region]
        self.current_freq: float = self.fm_band.min_freq_mhz
        self.bt = BTEmulator(spec.bt_chip)
        self.wifi = WiFiEmulator(spec.wifi_chip)
        self.aa_capabilities = self._build_aa_capabilities()
        self.aa_config = WirelessAAConfig()
        self.wireless_aa = WirelessAAEmulator(self.aa_capabilities, self.aa_config)
        self.firmware: Optional[FirmwareInfo] = None
        self._presets: Dict[int, float] = {}
        self._volume: int = 15
        self._powered = False

    @abstractmethod
    def _build_aa_capabilities(self) -> AACapabilities:
        """Define Android Auto capabilities for this head unit."""
        ...

    @abstractmethod
    def get_known_firmware(self) -> List[FirmwareInfo]:
        """Return list of known firmware versions."""
        ...

    @abstractmethod
    def get_known_issues(self) -> List[dict]:
        """Return list of known issues for this head unit."""
        ...

    def power_on(self) -> dict:
        self._powered = True
        self.bt.power_on(f"{self.spec.manufacturer} Audio")
        return {
            "platform": self.spec.platform_name,
            "soc": self.spec.soc,
            "os": self.spec.os,
            "region": self.region.value,
            "fm_band": f"{self.fm_band.min_freq_mhz}-{self.fm_band.max_freq_mhz} MHz "
                       f"({self.fm_band.step_khz}kHz step)",
            "firmware": self.firmware.version if self.firmware else "unknown",
        }

    def tune_fm(self, freq_mhz: float) -> dict:
        if not self._powered:
            return {"error": "Head unit not powered on"}
        if not self.fm_band.is_valid_freq(freq_mhz):
            snapped = self.fm_band.snap_to_grid(freq_mhz)
            return {
                "tuned": False,
                "requested": freq_mhz,
                "snapped_to": snapped,
                "reason": f"{freq_mhz} MHz not on {self.region.value} grid "
                         f"({self.fm_band.step_khz}kHz steps from {self.fm_band.min_freq_mhz})",
            }
        self.current_freq = freq_mhz
        return {"tuned": True, "freq_mhz": freq_mhz, "region": self.region.value}

    def seek_up(self) -> dict:
        step = self.fm_band.step_khz / 1000.0
        new_freq = round(self.current_freq + step, 1)
        if new_freq > self.fm_band.max_freq_mhz:
            new_freq = self.fm_band.min_freq_mhz
        self.current_freq = new_freq
        return {"freq_mhz": new_freq}

    def seek_down(self) -> dict:
        step = self.fm_band.step_khz / 1000.0
        new_freq = round(self.current_freq - step, 1)
        if new_freq < self.fm_band.min_freq_mhz:
            new_freq = self.fm_band.max_freq_mhz
        self.current_freq = new_freq
        return {"freq_mhz": new_freq}

    def set_preset(self, slot: int, freq_mhz: float) -> dict:
        self._presets[slot] = freq_mhz
        return {"preset": slot, "freq_mhz": freq_mhz}

    def set_region(self, new_region: Region) -> dict:
        """Simulate changing the FM region — the core of the US→EU problem."""
        old_region = self.region
        self.region = new_region
        self.fm_band = FM_BANDS[new_region]

        if not self.fm_band.is_valid_freq(self.current_freq):
            self.current_freq = self.fm_band.snap_to_grid(self.current_freq)

        mismatch = diagnose_region_mismatch(old_region, new_region)
        return {
            "old_region": old_region.value,
            "new_region": new_region.value,
            "current_freq_adjusted": self.current_freq,
            "region_diagnosis": mismatch,
        }

    def check_wireless_aa(self) -> dict:
        return self.wireless_aa.can_enable_wireless()

    def apply_firmware(self, firmware: FirmwareInfo) -> dict:
        self.firmware = firmware
        result = {"applied": firmware.version, "region": firmware.region}
        if firmware.adds_wireless_aa:
            self.aa_capabilities = self._build_aa_capabilities()
            self.aa_capabilities.supports_wireless = True
            self.wireless_aa = WirelessAAEmulator(self.aa_capabilities, self.aa_config)
            result["wireless_aa_enabled"] = True
        if firmware.fixes_fm:
            result["fm_region_fix"] = True
        return result

    def full_diagnostic(self) -> dict:
        return {
            "platform": self.spec.platform_name,
            "spec": {
                "soc": self.spec.soc,
                "arch": self.spec.soc_arch,
                "os": self.spec.os,
                "storage": self.spec.storage,
                "ram": self.spec.ram,
                "display": f"{self.spec.display_size} {self.spec.display_res}",
                "fm_tuner": self.spec.fm_tuner_chip,
            },
            "region": self.region.value,
            "fm_band": {
                "range": f"{self.fm_band.min_freq_mhz}-{self.fm_band.max_freq_mhz}",
                "step_khz": self.fm_band.step_khz,
                "de_emphasis": f"{self.fm_band.de_emphasis_us}µs",
                "rds": self.fm_band.rds_standard,
            },
            "bluetooth": {
                "chip": f"{self.spec.bt_chip.manufacturer} {self.spec.bt_chip.model}",
                "version": self.spec.bt_chip.bt_version.value,
                "profiles": [p.value for p in self.spec.bt_chip.supported_profiles],
                "codecs": [c.value for c in self.spec.bt_chip.supported_codecs],
            },
            "wifi": self.wifi.get_capabilities(),
            "wireless_aa": self.check_wireless_aa(),
            "firmware": {
                "current": self.firmware.version if self.firmware else "unknown",
                "known_versions": [fw.version for fw in self.get_known_firmware()],
            },
            "known_issues": self.get_known_issues(),
            "models": self.spec.models_affected,
        }
