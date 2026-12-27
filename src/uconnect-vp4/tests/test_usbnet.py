#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The ASIX AX88772 USB Ethernet adapter (hw/cmc_usb_net.c), "cmc-usb-net".

No firmware. These checks go as far as the qtest protocol reaches: that the model is well formed and enumerates on
the radio's USB at high speed, that a QEMU NIC is created and bound to a backend, and that it plugs and unplugs on
both USB controllers and behind the CMC hub. They do NOT show that the stock devn-asix driver binds to it or that a
packet crosses: that needs the firmware and is checked on the real build (see TODO.md and the handoff note)."""
import os, sys, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cmc import Test

PRODUCT = "Product ASIX AX88772 USB Ethernet"
MAC = "52:54:00:ab:cd:ef"


class UsbNet(Test):
    def on(self, where, mac=MAC, options="", extra=()):
        """A machine with one adapter on the given USB port and a user-net backend behind it."""
        return self.machine("-netdev", "user,id=n0",
                             "-device", "cmc-usb-net,netdev=n0,id=eth,mac=%s,bus=%s" % (mac, where),
                             *extra, options=options)

    def test_enumerates_on_ehci(self):
        """The EHCI host controller is always a host: the adapter comes up at 480 Mb/s."""
        m = self.on("ehci.0,port=1")
        usb = m.hmp("info usb")
        self.assertIn(PRODUCT, usb)
        self.assertIn("Speed 480 Mb/s", usb)
        self.assertEqual(usb.count("Product"), 1)

    def test_nic_is_created_and_bound(self):
        """A NIC of this model exists, carries the MAC it was given, and is wired to the backend."""
        net = self.on("ehci.0,port=1").hmp("info network")
        self.assertIn("model=cmc-usb-net", net)
        self.assertIn("macaddr=" + MAC, net)
        self.assertIn("n0", net)                        # the -netdev it is paired with

    def test_default_mac(self):
        """With no mac= the adapter gets QEMU's default locally-administered address."""
        net = self.machine("-netdev", "user,id=n0",
                            "-device", "cmc-usb-net,netdev=n0,id=eth,bus=ehci.0,port=1").hmp("info network")
        self.assertIn("model=cmc-usb-net", net)
        self.assertIn("macaddr=52:54:00:", net)

    def test_enumerates_on_otg(self):
        """The OTG controller, set to host, takes the adapter too (the car's socket is probably this one)."""
        usb = self.on("otg.0,port=otg", options=",otg-id=high").hmp("info usb")
        self.assertIn(PRODUCT, usb)
        self.assertIn("Speed 480 Mb/s", usb)

    def test_behind_the_hub(self):
        """Plugged into the CMC's high-speed hub on the OTG port (the hub is declared first, so its ports exist)."""
        m = self.machine("-netdev", "user,id=n0",
                         "-device", "cmc-usb-hub,bus=otg.0,port=otg,id=h",
                         "-device", "cmc-usb-net,netdev=n0,id=eth,mac=%s,bus=otg.0,port=otg.2" % MAC,
                         options=",otg-id=high")
        usb = m.hmp("info usb")
        self.assertIn(PRODUCT, usb)
        self.assertIn("QEMU USB 2.0 Hub", usb)

    def test_hotplug(self):
        """Added and removed at run time, as a USB dongle is."""
        m = self.machine("-netdev", "user,id=n0")
        self.assertNotIn("Product", m.hmp("info usb"))
        self.assertEqual(m.qmp("device_add", driver="cmc-usb-net", netdev="n0",
                               bus="ehci.0", port="1", id="eth"), {})
        self.assertIn(PRODUCT, m.hmp("info usb"))
        self.assertEqual(m.qmp("device_del", id="eth"), {})
        m.qmp("system_reset")                           # let the unplug settle
        self.assertNotIn(PRODUCT, m.hmp("info usb"))

    def test_snapshot_still_refused(self):
        """Like every device here, it describes no state, so a snapshot stays refused."""
        self.assertIn("harman-cmc", self.on("ehci.0,port=1").hmp("savevm x"))


if __name__ == "__main__":
    unittest.main()
