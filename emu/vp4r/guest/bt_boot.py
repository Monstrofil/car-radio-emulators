# SPDX-License-Identifier: GPL-2.0-or-later
"""boot.py's hook for the virtual Bluetooth (bt_vm.py)."""
import os
import subprocess

UART = "/tmp/bt-uart.sock"
PYTHON = "/opt/bt/bin/python3"      # the venv with Bumble that vp4r-vm builds
HCI_LOG = "/work/bt-hci.log"


def start():
    """Start the controller; return the QEMU arguments that wire it up."""
    if os.path.exists(HCI_LOG):
        os.remove(HCI_LOG)          # chip_initialised must not see an old run
    subprocess.Popen(
        [PYTHON, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              "bt_vm.py"), "serve", "--uart", UART],
        stdin=subprocess.DEVNULL, stdout=open("/work/bt-proc.log", "w"),
        stderr=subprocess.STDOUT)
    return ["-chardev", "socket,id=vp4r-bt,server=on,wait=off,path=" + UART]


def chip_initialised():
    """True once the guest's driver has sent HCI Reset after the NVM download."""
    try:
        with open(HCI_LOG) as log:
            text = log.read()
    except OSError:
        return False
    nvm = text.find("NVM download complete")
    return nvm >= 0 and "H>C 01 03 0c 00" in text[nvm:]
