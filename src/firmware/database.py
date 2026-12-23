"""Firmware database — known download sources and version info.

This collects the research findings into a single queryable database.
Sources are categorized as official (manufacturer), community, or archive.
"""

from dataclasses import dataclass, field
from typing import List, Optional


@dataclass
class FirmwareSource:
    platform: str
    name: str
    source_type: str  # "official", "community", "archive"
    url: str
    description: str
    latest_version: str = ""
    region: str = ""
    access_method: str = ""  # "VIN lookup", "direct download", "forum post", etc.
    update_method: str = ""  # "USB", "OTA", "dealer", etc.
    notes: str = ""


FIRMWARE_SOURCES: List[FirmwareSource] = [
    # --- Ford SYNC 3 ---
    FirmwareSource(
        platform="Ford SYNC 3",
        name="Ford Official (VIN-based)",
        source_type="official",
        url="https://www.ford.com/support/how-tos/sync/sync-3/how-to-update-sync/",
        description="Enter VIN to get USB update package",
        latest_version="3.4.23188",
        access_method="VIN lookup",
        update_method="USB (exFAT, 8-32GB drive)",
    ),
    FirmwareSource(
        platform="Ford SYNC 3",
        name="CyanLabs Syn3 Updater",
        source_type="community",
        url="https://cyanlabs.net/",
        description="Community tool for automated SYNC 3 updates, supports cross-region flashing",
        latest_version="3.4.23188",
        access_method="direct download via tool",
        update_method="USB",
        notes="WARNING: Upgrading from 1.x/2.x/3.0 to 3.4 is irreversible",
    ),
    FirmwareSource(
        platform="Ford SYNC 3",
        name="my-ford-focus.de",
        source_type="archive",
        url="https://my-ford-focus.de/en/sync-download-links-2/",
        description="Unofficial SYNC firmware archive",
        access_method="direct download",
        update_method="USB",
        notes="Use at your own risk — third-party hosted",
    ),

    # --- Mazda Connect ---
    FirmwareSource(
        platform="Mazda Connect CMU",
        name="Mazda Official (Dealer MGSS)",
        source_type="official",
        url="https://tsd.mazdausa.com/",
        description="Official Mazda TSD portal for firmware",
        latest_version="74.00.324A (Gen6 final)",
        access_method="dealer access",
        update_method="USB",
    ),
    FirmwareSource(
        platform="Mazda Connect CMU",
        name="miatafy.com Firmware Versions",
        source_type="community",
        url="https://miatafy.com/firmware/versions/",
        description="Community firmware version history and upgrade paths",
        access_method="reference only",
        notes="Staged upgrade required: v56→v59→v70→v74",
    ),
    FirmwareSource(
        platform="Mazda Connect CMU",
        name="MZD-AIO-TI (MazdaTweaks)",
        source_type="community",
        url="https://mazdatweaks.com/",
        description="All-in-one tweaker for CMU v1 — region change, SSH, customization",
        access_method="direct download",
        update_method="USB",
        notes="Only works on CMU v1 (i.MX6). Autorun exploit patched in v59.00.502",
    ),

    # --- VW/Audi MIB ---
    FirmwareSource(
        platform="VW MIB2/MIB3",
        name="mibvault.com",
        source_type="archive",
        url="https://mibvault.com/",
        description="Community MIB2/MIB3 firmware archive for VW, Audi, Skoda, SEAT",
        access_method="direct download",
        update_method="USB / SD card",
    ),
    FirmwareSource(
        platform="VW MIB2/MIB3",
        name="Mr-MIBonk M.I.B. Wiki",
        source_type="community",
        url="https://github.com/Mr-MIBonk/M.I.B._More-Incredible-Bash/wiki",
        description="MIB2/MIB3 FEC overview and tooling wiki",
        access_method="GitHub wiki",
        notes="Covers firmware analysis, FEC codes, and hidden features",
    ),
    FirmwareSource(
        platform="VW MIB2/MIB3",
        name="mmiupdates.com",
        source_type="community",
        url="https://mmiupdates.com/",
        description="Audi MMI/MIB update guides and US→EU conversion instructions",
        access_method="guide + links",
    ),

    # --- Stellantis Uconnect ---
    FirmwareSource(
        platform="Uconnect",
        name="Uconnect Official",
        source_type="official",
        url="https://www.driveuconnect.com/software-update.html",
        description="VIN-based firmware update download",
        latest_version="40.01.01 (8.4), varies (UC5)",
        access_method="VIN lookup",
        update_method="USB (FAT32)",
        notes="Intermittently directs users to dealers. Use 'Mac version' download per TSBs",
    ),

    # --- Hyundai/Kia ---
    FirmwareSource(
        platform="Hyundai/Kia Display Audio",
        name="Hyundai Update Portal",
        source_type="official",
        url="https://update.hyundai.com/",
        description="VIN-based navigation and firmware updates",
        access_method="VIN lookup",
        update_method="USB / OTA",
    ),
    FirmwareSource(
        platform="Hyundai/Kia Display Audio",
        name="Kia Update Portal",
        source_type="official",
        url="https://update.kia.com/",
        description="VIN-based Kia updates",
        access_method="VIN lookup",
        update_method="USB / OTA",
    ),
    FirmwareSource(
        platform="Hyundai/Kia Display Audio",
        name="Open-HMG Wireless Hack",
        source_type="community",
        url="https://github.com/Open-HMG/hmgapi-wireless-cp-aa",
        description="USB-stick hack to enable wireless CarPlay/AA on Gen5W head units",
        access_method="GitHub download",
        update_method="USB stick",
        notes="Gen5W only. May not survive OTA updates",
    ),
    FirmwareSource(
        platform="Hyundai/Kia Display Audio",
        name="Gen5W Reverse Engineering",
        source_type="community",
        url="https://github.com/cantcs/HKG_Gen5W_ReverseEngineer",
        description="Reverse engineering resources for Gen5W head units",
        access_method="GitHub",
    ),

    # --- Toyota ---
    FirmwareSource(
        platform="Toyota Entune/Audio Multimedia",
        name="Toyota Firmware Updates",
        source_type="official",
        url="https://www.toyota.com/owners/resources/firmware-updates",
        description="VIN-based firmware updates",
        access_method="VIN lookup",
        update_method="USB (FAT32, 2-8GB USB 2.0)",
        notes="Toyota says firmware updates don't add features (bug fixes only)",
    ),

    # --- Honda ---
    FirmwareSource(
        platform="Honda Display Audio",
        name="Honda USB Updates",
        source_type="official",
        url="https://usb.honda.com/",
        description="USB firmware update download",
        access_method="model/year selection",
        update_method="USB (8GB+)",
    ),
    FirmwareSource(
        platform="Honda Display Audio",
        name="Honda Wireless AA Upgrade (Dealer)",
        source_type="official",
        url="https://dreamshop.honda.com/",
        description="Official dealer software upgrade for wireless AA on 2018-2022 Accord",
        access_method="dealer purchase",
        update_method="dealer flash",
        notes="Pure software reflash, no hardware swap. US-spec vehicles only",
    ),

    # --- GM ---
    FirmwareSource(
        platform="GM MyLink/Intellilink",
        name="GM Owner Center",
        source_type="official",
        url="https://my.chevrolet.com/",
        description="VIN-based firmware lookup",
        access_method="VIN lookup",
        update_method="USB (FAT32) / dealer",
        notes="GM historically restricted public firmware downloads",
    ),

    # --- Subaru ---
    FirmwareSource(
        platform="Subaru Starlink",
        name="Subaru Updates",
        source_type="official",
        url="https://www.subaru.com/owners/starlink.html",
        description="OTA for 2023+, dealer USB for older models",
        access_method="OTA / dealer",
        update_method="OTA / dealer USB",
        notes="No public download; 6.5-inch units need dealer USB update",
    ),
    FirmwareSource(
        platform="Subaru Starlink",
        name="Subaru Starlink Security Research",
        source_type="community",
        url="https://github.com/sqs/subaru-starlink-research",
        description="Security research on Subaru Starlink connected services",
        access_method="GitHub",
    ),

    # --- Cross-platform tools ---
    FirmwareSource(
        platform="Generic (Android Auto)",
        name="OpenAuto",
        source_type="community",
        url="https://github.com/opencardev/openauto",
        description="Open-source Android Auto head unit emulator (Qt/C++)",
        access_method="GitHub (GPL-3.0)",
        notes="Runs on RPi/Linux. Wireless + wired AA",
    ),
    FirmwareSource(
        platform="Generic (Android Auto)",
        name="aa-proxy-rs",
        source_type="community",
        url="https://github.com/aa-proxy/aa-proxy-rs",
        description="Wireless AA proxy — bridges USB head unit to wireless phone",
        access_method="GitHub",
        notes="Useful for adding wireless AA to any wired-only head unit",
    ),
]


def search_firmware(platform: str = "", source_type: str = "") -> List[FirmwareSource]:
    results = FIRMWARE_SOURCES
    if platform:
        platform_lower = platform.lower()
        results = [s for s in results if platform_lower in s.platform.lower()]
    if source_type:
        results = [s for s in results if s.source_type == source_type]
    return results


def get_all_platforms() -> List[str]:
    return sorted(set(s.platform for s in FIRMWARE_SOURCES))
