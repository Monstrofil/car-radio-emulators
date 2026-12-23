"""FM band definitions and frequency validation for different regions."""

from dataclasses import dataclass
from enum import Enum
from typing import List, Optional


class Region(Enum):
    US = "US"
    EU = "EU"
    JP = "JP"
    KR = "KR"
    AU = "AU"
    OIRT = "OIRT"  # legacy Eastern Europe 65.8-74 MHz


@dataclass(frozen=True)
class FMBandConfig:
    region: Region
    min_freq_mhz: float
    max_freq_mhz: float
    step_khz: int
    de_emphasis_us: int  # microseconds (75 for US/KR, 50 for EU/JP/AU)
    rds_standard: str    # "RBDS" for US, "RDS" for EU/others

    def valid_frequencies(self) -> List[float]:
        freqs = []
        f = self.min_freq_mhz
        step = self.step_khz / 1000.0
        while f <= self.max_freq_mhz + 0.001:
            freqs.append(round(f, 1))
            f += step
        return freqs

    def is_valid_freq(self, freq_mhz: float) -> bool:
        step = self.step_khz / 1000.0
        offset = (freq_mhz - self.min_freq_mhz) / step
        return (self.min_freq_mhz <= freq_mhz <= self.max_freq_mhz
                and abs(offset - round(offset)) < 0.001)

    def snap_to_grid(self, freq_mhz: float) -> float:
        step = self.step_khz / 1000.0
        offset = round((freq_mhz - self.min_freq_mhz) / step)
        snapped = self.min_freq_mhz + offset * step
        return round(max(self.min_freq_mhz, min(self.max_freq_mhz, snapped)), 1)


FM_BANDS = {
    Region.US: FMBandConfig(
        region=Region.US,
        min_freq_mhz=87.9,
        max_freq_mhz=107.9,
        step_khz=200,
        de_emphasis_us=75,
        rds_standard="RBDS",
    ),
    Region.EU: FMBandConfig(
        region=Region.EU,
        min_freq_mhz=87.5,
        max_freq_mhz=108.0,
        step_khz=100,  # 100kHz steps — allows 87.6, 87.7, etc.
        de_emphasis_us=50,
        rds_standard="RDS",
    ),
    Region.JP: FMBandConfig(
        region=Region.JP,
        min_freq_mhz=76.0,
        max_freq_mhz=95.0,
        step_khz=100,
        de_emphasis_us=50,
        rds_standard="RDS",
    ),
    Region.KR: FMBandConfig(
        region=Region.KR,
        min_freq_mhz=87.5,
        max_freq_mhz=108.0,
        step_khz=100,
        de_emphasis_us=75,
        rds_standard="RBDS",
    ),
    Region.AU: FMBandConfig(
        region=Region.AU,
        min_freq_mhz=87.5,
        max_freq_mhz=108.0,
        step_khz=100,
        de_emphasis_us=50,
        rds_standard="RDS",
    ),
    Region.OIRT: FMBandConfig(
        region=Region.OIRT,
        min_freq_mhz=65.8,
        max_freq_mhz=74.0,
        step_khz=30,
        de_emphasis_us=50,
        rds_standard="RDS",
    ),
}


def freq_accessible_in_region(freq_mhz: float, source: Region, target: Region) -> bool:
    """Check if a frequency valid in source region can be tuned in target region."""
    source_band = FM_BANDS[source]
    target_band = FM_BANDS[target]
    return source_band.is_valid_freq(freq_mhz) and target_band.is_valid_freq(freq_mhz)


def find_untuneable_eu_freqs_on_us_radio() -> List[float]:
    """EU frequencies that a US-spec radio (200kHz step) cannot tune to."""
    eu = FM_BANDS[Region.EU]
    us = FM_BANDS[Region.US]
    return [f for f in eu.valid_frequencies() if not us.is_valid_freq(f)]


def diagnose_region_mismatch(radio_region: Region, location_region: Region) -> dict:
    """Diagnose what frequencies are lost when using a radio in the wrong region."""
    radio_band = FM_BANDS[radio_region]
    location_band = FM_BANDS[location_region]

    location_freqs = set(location_band.valid_frequencies())
    radio_freqs = set(radio_band.valid_frequencies())

    unreachable = sorted(location_freqs - radio_freqs)
    extra = sorted(radio_freqs - location_freqs)
    shared = sorted(location_freqs & radio_freqs)

    return {
        "radio_region": radio_region.value,
        "location_region": location_region.value,
        "total_location_freqs": len(location_freqs),
        "total_radio_freqs": len(radio_freqs),
        "reachable": len(shared),
        "unreachable_count": len(unreachable),
        "unreachable_freqs": unreachable,
        "extra_freqs": extra,
        "de_emphasis_mismatch": (
            radio_band.de_emphasis_us != location_band.de_emphasis_us
        ),
        "rds_mismatch": radio_band.rds_standard != location_band.rds_standard,
    }
