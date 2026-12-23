"""Retrofit/upgrade products from infotainment.com and similar vendors.

These are plug-and-play OEM-style head unit upgrades that replace older
units with newer platforms, adding wireless AA/CarPlay and fixing FM issues.
"""

from dataclasses import dataclass, field
from typing import List, Optional


@dataclass
class RetrofitProduct:
    vendor: str
    product_name: str
    url: str
    vehicles: List[str]
    replaces: str           # e.g., "Uconnect 8.4 (RA4)"
    upgrades_to: str        # e.g., "Uconnect 5 (UBL)"
    wireless_aa: bool
    wireless_carplay: bool
    display_size: str
    gps_nav: bool
    price_usd: Optional[float] = None
    notes: str = ""


RETROFIT_PRODUCTS: List[RetrofitProduct] = [
    # === Infotainment.com — Stellantis/FCA ===
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Jeep Grand Cherokee 8.4\" UBL Uconnect 5 GPS Navigation Retrofit",
        url="https://infotainment.com/products/2014-2022-jeep-grand-cherokee-8-4-ubl-touchscreen-uconnect-5-gps-navigation-retrofit-upgrade-w-wireless-apple-carplay-android-auto",
        vehicles=["Jeep Grand Cherokee WK2 2014-2022"],
        replaces="Uconnect 8.4 (RA3/RA4)",
        upgrades_to="Uconnect 5 (UBL) 8.4-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="8.4-inch",
        gps_nav=True,
        notes="Plug-and-play OEM retrofit. Adds wireless AA/CarPlay + GPS nav to Uconnect 8.4 vehicles",
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Jeep Grand Cherokee WK 8.4\" 4C NAV UAQ Radio with CarPlay/AA",
        url="https://infotainment.com/products/2014-2022-jeep-grand-cherokee-wk-gps-navigation-8-4-4c-nav-uaq-radio-with-apple-carplay-android-auto",
        vehicles=["Jeep Grand Cherokee WK2 2014-2022"],
        replaces="Uconnect 5.0 / 8.4 non-nav",
        upgrades_to="Uconnect 4C NAV (UAQ) 8.4-inch",
        wireless_aa=False,
        wireless_carplay=False,
        display_size="8.4-inch",
        gps_nav=True,
        notes="Wired AA/CarPlay only — Uconnect 4 platform, NOT wireless",
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Chrysler 300 10.1\" Uconnect 5 UBN GPS Navigation Upgrade",
        url="https://infotainment.com/products/2015-2023-chrysler-300-10-1-inch-touchscreen-uconnect-5-ubn-gps-navigation-upgrade-with-wireless-apple-carplay-android-auto",
        vehicles=["Chrysler 300 2015-2023"],
        replaces="Uconnect 8.4 (RA3/RA4)",
        upgrades_to="Uconnect 5 (UBN) 10.1-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="10.1-inch",
        gps_nav=True,
        notes="Includes TomTom built-in navigation",
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Jeep Wrangler JK 10\" Uconnect 5 Upgrade",
        url="https://infotainment.com/shop/interior-accessories/infotainment-radio-upgrades/jeep-wrangler-jk-uconnect5-10-inch-upgrade/",
        vehicles=["Jeep Wrangler JK 2007-2018"],
        replaces="Stock radio / Uconnect 130/430/730N",
        upgrades_to="Uconnect 5 10.1-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="10.1-inch",
        gps_nav=True,
        price_usd=2599.95,
        notes="Major upgrade for older JK — brings modern connectivity",
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Jeep Grand Cherokee 8\" UBL Uconnect 5 GPS Navigation Retrofit",
        url="https://infotainment.com/shop/interior-accessories/infotainment-radio-upgrades/jeep-grand-cherokee-8-inch-ubl-touchscreen-uconnect-5-gps-navigation-retrofit/",
        vehicles=["Jeep Grand Cherokee WK2 2014-2022"],
        replaces="Uconnect 8.4",
        upgrades_to="Uconnect 5 (UBL) 8-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="8-inch",
        gps_nav=True,
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="RAM 1500/2500/3500 Uconnect 8.4/7\" Bezel Upgrade with CarPlay/AA",
        url="https://infotainment.com/products/2013-2018-ram-1500-2500-3500-uconnect-8-4-7-infotainment-exclusive-bezel-upgrade-with-apple-carplay-android-auto",
        vehicles=["RAM 1500 2013-2018", "RAM 2500 2013-2018", "RAM 3500 2013-2018"],
        replaces="Stock 5-inch / 8.4-inch non-CarPlay",
        upgrades_to="Uconnect 8.4 with CarPlay/AA",
        wireless_aa=False,
        wireless_carplay=False,
        display_size="8.4-inch",
        gps_nav=False,
        notes="Wired AA/CarPlay — Uconnect 4 platform",
    ),
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="RAM 1500 Uconnect 4 UAG 7\" with CarPlay/AA",
        url="https://infotainment.com/products/2014-2018-ram-1500-uconnect-4-uag-7-inch-display-with-apple-carplay%C2%AE-android-auto%C2%AE",
        vehicles=["RAM 1500 2014-2018"],
        replaces="Stock 5-inch radio",
        upgrades_to="Uconnect 4 (UAG) 7-inch",
        wireless_aa=False,
        wireless_carplay=False,
        display_size="7-inch",
        gps_nav=False,
    ),

    # === Infotainment.com — Ford ===
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="Ford SYNC 4 12-inch Touchscreen Upgrade",
        url="https://infotainment.com/collections/ford-infotainment",
        vehicles=["Ford F-150 2015-2020", "Ford Mustang 2015-2020", "Ford Explorer 2016-2019"],
        replaces="SYNC 3 8-inch",
        upgrades_to="SYNC 4 12-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="12-inch",
        gps_nav=True,
        notes="Largest Ford factory screen retrofit. SYNC 4 supports wireless AA natively",
    ),

    # === Infotainment.com — GM ===
    RetrofitProduct(
        vendor="infotainment.com",
        product_name="GM Premium Factory GPS Navigation Radio Upgrade",
        url="https://infotainment.com/products/gm-premium-factory-gps-navigation-radio-upgrade",
        vehicles=[
            "Chevrolet Silverado 2014-2018",
            "Chevrolet Colorado 2015-2020",
            "Chevrolet Tahoe 2015-2020",
            "GMC Sierra 2014-2018",
        ],
        replaces="MyLink IO5/IO6 non-nav",
        upgrades_to="MyLink IO6 with GPS Navigation",
        wireless_aa=False,
        wireless_carplay=False,
        display_size="8-inch",
        gps_nav=True,
        notes="Refurbished OEM unit. Wired AA/CarPlay only. Part of Legacy Product Collection",
    ),

    # === AmericanTrucks.com (mentioned in search results) ===
    RetrofitProduct(
        vendor="americantrucks.com",
        product_name="RAM 1500 Uconnect 5 UBD Wireless Upgrade",
        url="https://www.americantrucks.com/infotainment-ram1500-uconnect-5-ubd-wireless-apple-carplay-android-auto-upgrade-c-bdlubdds-v1.html",
        vehicles=["RAM 1500 2019-2024"],
        replaces="Uconnect 4C 8.4-inch",
        upgrades_to="Uconnect 5 (UBD) 8.4-inch",
        wireless_aa=True,
        wireless_carplay=True,
        display_size="8.4-inch",
        gps_nav=True,
    ),
]


def search_retrofits(vehicle: str = "", wireless_only: bool = False) -> List[RetrofitProduct]:
    results = RETROFIT_PRODUCTS
    if vehicle:
        vehicle_lower = vehicle.lower()
        results = [r for r in results
                   if any(vehicle_lower in v.lower() for v in r.vehicles)]
    if wireless_only:
        results = [r for r in results if r.wireless_aa or r.wireless_carplay]
    return results


def get_retrofit_summary() -> dict:
    total = len(RETROFIT_PRODUCTS)
    wireless = sum(1 for r in RETROFIT_PRODUCTS if r.wireless_aa)
    wired_only = total - wireless
    vendors = sorted(set(r.vendor for r in RETROFIT_PRODUCTS))
    vehicles = sorted(set(v for r in RETROFIT_PRODUCTS for v in r.vehicles))
    return {
        "total_products": total,
        "wireless_aa_capable": wireless,
        "wired_only": wired_only,
        "vendors": vendors,
        "vehicles_covered": len(vehicles),
    }
