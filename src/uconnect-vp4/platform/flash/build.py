#!/usr/bin/env python3
"""Puts Android Auto into the radio's interface: build.py FOLDER_OF_THE_FILMS OUT_FOLDER

SPDX-License-Identifier: GPL-2.0-or-later
Reads films of the interface (share/hmi_rov of the radio's software), changes them and writes them to OUT_FOLDER. It knows
one version of each, by its SHA-256, and stops at any other. The results hold the maker's work: do not pass them on.
"""
import hashlib
import pathlib
import sys

here = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(here))
sys.dont_write_bytecode = True
from compiler import Module         # noqa: E402
from swf import Bad, Swf            # noqa: E402

SCREENS = "skins/default/swf/"
# file: (SHA-256, the classes that changes.py changes in it)
KNOWN = {
    "MainSupplement.swf": ("e9d796ea4b4c83ed518bfe3b3c341e54e510a1ae0f78ebbffbd655b7c36a3258", ["peripheral.TaskBarManager",
                            "peripheral.AppStateManager", "peripheral.HardControls", "com.harman.moduleLink.AppManager",
                            "com.nfuzion.moduleLink.AudioManager", "apps.AppRadio", "apps.AppPhone"]),
    SCREENS + "MediaHomeScreen.swf": ("cf61efff95334b720e0e9ad99cfea7da65fe8a46ae23a8cf11ba44bcdb703371", ["screens.NA_EU.RES_640x480.MediaHomeScreen"]),
    SCREENS + "FMHomeScreen.swf": ("f962dd1027fcd906d60bf640f23aaee9e622b38f2b4c6c08af332ba524c10a9d", ["screens.NA_EU.RES_640x480.FMHomeScreen"]),
    SCREENS + "SatHomeScreen.swf": ("a13c6d2b609b6e44009fb7755fe00b28aac260194bdca5c57c60cdac9fe7080d", ["screens.NA_EU.RES_640x480.SatHomeScreen"]),
    SCREENS + "StatusBar.swf": ("d8a9715d818f3f29752f62160234a3f4c53bcb0efc0f354274f29f8b1abb1c9f", ["screens.NA_EU.RES_640x480.StatusBar"]),
}


def source(name):
    return (here / name).read_text(), name


def change(film, classes):
    """Changes these classes of a film"""
    code = film.code()
    for name in classes:
        for i, abc in code:
            if any(abc.text(x["name"]) == name for x in abc.instances):
                Module(*source("changes.py"), abc).run([name])
                film.put_code(i, abc)
                break
        else:
            raise Bad(f"there is no class {name}")


def add(film, name):
    module = Module(*source(name))
    module.run()
    film.add_code(module.abc)


def page():
    film = Swf.new(640, 480, 24)
    film.name_class("smartphone.SmartphoneScreen")
    add(film, "page.py")
    return film


def build(films, out):
    for name, (known, classes) in KNOWN.items():
        try:
            data = (films / name).read_bytes()
        except OSError as e:
            raise Bad(f"{films / name}: {e.strerror}")
        if hashlib.sha256(data).hexdigest() != known:
            raise Bad(f"{films / name}: not the version of the interface that this program knows (SHA-256 {known}). "
                      "Nothing was changed")
        film = Swf(data)
        change(film, classes)
        if name == "MainSupplement.swf":
            add(film, "smartphone.py")
        yield out / name, film
    yield out / SCREENS / "Smartphone.swf", page()


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.split("\n")[0])
    try:
        # All of them first: either every film is changed or none
        for path, film in list(build(*map(pathlib.Path, sys.argv[1:]))):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(film.write())
    except Bad as e:
        sys.exit(f"flash/build.py: {e}")


if __name__ == "__main__":
    main()
