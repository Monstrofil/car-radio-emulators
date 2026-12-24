# SPDX-License-Identifier: GPL-2.0-or-later
"""The virtual phone: a Bumble host stack on its own virtual controller.

It is discoverable and connectable, accepts pairing, and is driven with text
commands (see COMMANDS) over the control socket of bt_vm.py.
"""
import asyncio
import logging

from bumble import core, hci, sdp
from bumble.device import Device, DeviceConfiguration
from bumble.host import Host
from bumble.keys import MemoryKeyStore
from bumble.pairing import PairingConfig, PairingDelegate
from bumble.transport.common import AsyncPipeSink

NAME = "VP4R Virtual Phone"
ADDRESS = "F0:F1:F2:F3:F4:F5"
SMARTPHONE = 0x5A020C       # phone/smartphone; audio, telephony, object transfer
TIMEOUT = 30
# A phone lets the new link settle (features, L2CAP info) before it authenticates
SETTLE = 3

COMMANDS = """\
status                  addresses, names and links
inquiry                 look for devices
name [ADDRESS]          ask the radio for its name
connect [ADDRESS]       open an ACL link to the radio
pair [ADDRESS]          connect, authenticate (pairing) and encrypt
disconnect              close the link
services                list the radio's SDP services
io yesno|none           the phone's pairing abilities: a screen with yes/no
                        (default, numeric comparison) or none ("just works")
force on|off            page the radio although its page scan is off (no real
                        phone can; default off)"""


IO_CAPABILITIES = {
    "yesno": PairingDelegate.IoCapability.DISPLAY_OUTPUT_AND_YES_NO_INPUT,
    "none": PairingDelegate.IoCapability.NO_OUTPUT_NO_INPUT,
}


class Delegate(PairingDelegate):
    def __init__(self, io_capability, note):
        super().__init__(io_capability)
        self.note = note

    async def confirm(self, auto=False):
        self.note("phone: confirms pairing")
        return True

    async def compare_numbers(self, number, digits):
        self.note("phone: numeric comparison %0*d, accepted" % (digits, number))
        return True


class Phone:
    def __init__(self, controller, radio_address, note):
        self.note = note
        self.controller = controller
        self.radio_address = radio_address      # callable: the radio's address
        host = Host(controller, AsyncPipeSink(controller))
        controller.host = host
        config = DeviceConfiguration(
            name=NAME, address=hci.Address(ADDRESS), classic_enabled=True,
            le_enabled=False, class_of_device=SMARTPHONE)
        self.device = Device(config=config, host=host)
        self.device.keystore = MemoryKeyStore()
        self.io = "yesno"
        self.device.pairing_config_factory = lambda connection: PairingConfig(
            sc=True, mitm=self.io != "none", bonding=True,
            delegate=Delegate(IO_CAPABILITIES[self.io], note))
        self.device.on("connection", self.on_connection)

    async def start(self):
        await self.device.power_on()
        await self.device.set_discoverable(True)
        await self.device.set_connectable(True)

    def on_connection(self, connection):
        self.note("phone: connected to %s" % connection.peer_address)
        connection.on("disconnection", lambda reason: self.note(
            "phone: disconnected, reason %#x" % reason))
        connection.on("link_key", lambda: self.note("phone: link key stored"))

    def link_to(self, address):
        for connection in self.device.connections.values():
            if connection.peer_address == address:
                return connection

    async def connect(self, address):
        return self.link_to(address) or await self.device.connect(
            address, transport=core.PhysicalTransport.BR_EDR, timeout=TIMEOUT)

    async def command(self, words):
        """Run one command and return the answer as text."""
        verb, arguments = words[0], words[1:]
        if verb == "force" and arguments in (["on"], ["off"]):
            self.controller.page_regardless = arguments == ["on"]
            return "paging regardless of page scan: %s" % arguments[0]
        if verb == "io" and arguments[:1] and arguments[0] in IO_CAPABILITIES:
            self.io = arguments[0]
            return "pairing abilities: %s" % self.io
        address = (hci.Address(arguments[0], hci.Address.PUBLIC_DEVICE_ADDRESS)
                   if arguments else self.radio_address())
        try:
            action = getattr(self, "do_" + verb)(address)
            return await asyncio.wait_for(action, TIMEOUT)
        except AttributeError:
            logging.exception("phone command")
            return "commands:\n" + COMMANDS
        except Exception as error:       # asyncio's TimeoutError included
            return "%s failed: %s: %s" % (verb, type(error).__name__, error)

    async def do_status(self, _):
        links = ["  link to %s, encrypted=%s, authenticated=%s"
                 % (c.peer_address, c.encryption != 0, c.authenticated)
                 for c in self.device.connections.values()]
        return "\n".join(["phone %s '%s'" % (ADDRESS, NAME)] + links)

    async def do_inquiry(self, _):
        found = {}

        def on_result(address, class_of_device, data, rssi):
            found[str(address)] = "%s class %#08x rssi %s name %s" % (
                address, class_of_device, rssi,
                data.get(core.AdvertisingData.Type.COMPLETE_LOCAL_NAME))

        self.device.on("inquiry_result", on_result)
        await self.device.start_discovery(auto_restart=False)
        await asyncio.sleep(3)
        await self.device.stop_discovery()
        self.device.remove_listener("inquiry_result", on_result)
        return "\n".join(found.values()) or "nothing is discoverable"

    async def do_name(self, address):
        return "name: %s" % await self.device.request_remote_name(address)

    async def do_connect(self, address):
        connection = await self.connect(address)
        return "connected to %s" % connection.peer_address

    async def do_pair(self, address):
        connection = await self.connect(address)
        await asyncio.sleep(SETTLE)
        await connection.authenticate()
        await connection.encrypt()
        return "paired with %s, link encrypted" % connection.peer_address

    async def do_services(self, address):
        connection = await self.connect(address)
        async with sdp.Client(connection) as client:
            records = await client.search_attributes(
                [core.BT_L2CAP_PROTOCOL_ID],
                [sdp.SDP_SERVICE_CLASS_ID_LIST_ATTRIBUTE_ID])
        lines = [" ".join(str(uuid.value) for attribute in record
                          for uuid in attribute.value.value)
                 for record in records]
        return "\n".join(lines) or "no services"

    async def do_disconnect(self, address):
        connection = self.link_to(address)
        if not connection:
            return "not connected"
        await connection.disconnect()
        return "disconnected"
