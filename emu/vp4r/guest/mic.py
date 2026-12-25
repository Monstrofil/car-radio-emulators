#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Say something into the microphone of a running VM: a WAV file, or "off" for
silence. Runs in the VM's sandbox, where vp4r-vm has put the file. QEMU reads it as a
whole, from a copy in the folder that the two share."""
import sys
import tempfile

from boot import INPUT_QMP, MICROPHONE_FILE, Qmp

MACHINE = "/machine"
LIMIT = 64 << 20            # QEMU takes no larger file (WAV_SOUND_LIMIT)


def main():
    qmp = Qmp(INPUT_QMP)
    if sys.argv[1:] == ["off"]:
        qmp("qom-set", path=MACHINE, property="microphone", value="")
        return
    with tempfile.NamedTemporaryFile(dir="/tmp", suffix=".wav") as copy:
        with open(MICROPHONE_FILE, "rb") as sound:
            copy.write(sound.read(LIMIT + 1))       # so that QEMU still refuses it
        copy.flush()
        qmp("qom-set", path=MACHINE, property="microphone", value=copy.name)
    if qmp("qom-get", path=MACHINE, property="microphone-listens"):
        print("the radio listens: it hears the sound now")
    else:
        print("the radio does not listen now: it hears the sound when it does")


if __name__ == "__main__":
    main()
