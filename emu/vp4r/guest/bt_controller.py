# SPDX-License-Identifier: GPL-2.0-or-later
"""BR/EDR controller: Bumble's virtual controller plus what it lacks.

Bumble (Apache-2.0) implements paging, Secure Simple Pairing, link keys, ACL,
SCO and sniff between controllers on one in-process "air" (LocalLink). Added
here: inquiry, extended inquiry response, link encryption, a QCA6174-like
identity and the configuration commands the radio's stack writes and reads.
"""
import asyncio

from bumble import controller, hci, lmp

QUALCOMM_COMPANY_ID = 0x001D
# BR/EDR + LE dual mode, SSP, eSCO, EDR, inquiry RSSI and extended inquiry
# response. Representative of a QCA6174; the real chip's bits are not recovered.
LMP_FEATURES_PAGE_0 = bytes.fromhex("fffe8ffed83f5b87")
SUCCESS = hci.HCI_ErrorCode.SUCCESS
UNKNOWN_CONNECTION = 0x02
PAGE_TIMEOUT = 0x04
INQUIRY_TIME_UNIT = 1.28
INQUIRY_RESPONSE_DELAY = 0.3
RSSI = -40


def command_complete(opcode, parameters):
    return bytes([0x04, 0x0E, 3 + len(parameters), 1]) + \
        opcode.to_bytes(2, "little") + parameters


def command_status(opcode, status):
    return bytes([0x04, 0x0F, 4, status, 1]) + opcode.to_bytes(2, "little")


def event(code, parameters):
    return bytes([0x04, code, len(parameters)]) + parameters


class Controller(controller.Controller):
    """A controller that answers raw command bytes for the added commands."""

    # Configuration the host writes and may read back: write opcode -> (read
    # opcode or None, value after reset)
    SETTINGS = {
        0x0C16: (0x0C15, "a01f"),   # connection accept timeout
        0x0C18: (0x0C17, "0020"),   # page timeout
        0x0C1C: (0x0C1B, "00081200"),  # page scan activity
        0x0C1E: (0x0C1D, "00101200"),  # inquiry scan activity
        0x0C20: (0x0C1F, "00"),     # authentication enable
        0x0C43: (0x0C42, "00"),     # inquiry scan type
        0x0C45: (0x0C44, "00"),     # inquiry mode
        0x0C47: (0x0C46, "00"),     # page scan type
        0x0C49: (0x0C48, "00"),     # AFH channel assessment mode
        0x0C5B: (0x0C5A, "00"),     # erroneous data reporting
        0x0C7A: (0x0C79, "00"),     # secure connections host support
        0x080F: (0x080E, "0000"),   # default link policy settings
        0x0C3F: (None, ""),         # AFH host channel classification
        0x0C01: (None, ""),         # event mask
        0x0C33: (None, ""),         # host buffer size
        0x0C3A: (None, ""),         # current inquiry access code
        0x0C59: (None, ""),         # inquiry transmit power level
    }

    def __init__(self, name, link, public_address, host_sink=None):
        super().__init__(name, link=link, public_address=public_address,
                         host_sink=host_sink)
        self.hci_version = self.lmp_version = 8      # Bluetooth 4.2
        self.manufacturer_company_identifier = QUALCOMM_COMPANY_ID
        self.acl_data_packet_length = 1021
        self.total_num_acl_data_packets = 8
        self.inquiry = None
        self.on_unsupported = lambda command: None
        self.local_name = ""        # until the host writes one
        # Page controllers that have page scan off. No real radio can; only
        # for exercising a stack that nothing has made connectable.
        self.page_regardless = False
        self.on_hci_reset_state()

    def on_hci_reset_state(self):
        self.lmp_features = hci.LmpFeatureMask(
            int.from_bytes(LMP_FEATURES_PAGE_0, "little"))
        self.settings = {op: bytes.fromhex(value)
                         for op, (_, value) in self.SETTINGS.items()}
        self.eir = bytes(240)
        self.class_of_device = 0
        self.classic_scan_enable = 0
        self.stop_inquiry()

    def on_packet(self, packet):
        if packet[0] == 1 and self.raw_command(
                int.from_bytes(packet[1:3], "little"), packet[4:]):
            return
        super().on_packet(packet)

    def on_hci_command(self, command):
        self.on_unsupported(command)
        return super().on_hci_command(command)

    def raw_command(self, opcode, parameters):
        """Handle a command Bumble lacks or gets wrong; False to pass it on."""
        handler = getattr(self, "command_%04x" % opcode, None)
        if handler:
            return handler(opcode, parameters) is not False
        if opcode in self.SETTINGS:
            self.settings[opcode] = bytes(parameters)
            self.reply(opcode, bytes([SUCCESS]))
            return True
        for write, (read, _) in self.SETTINGS.items():
            if read == opcode:
                self.reply(opcode, bytes([SUCCESS]) + self.settings[write])
                return True
        return False

    def emit(self, packet):
        asyncio.get_running_loop().call_soon(self.host.on_packet, packet)

    def reply(self, opcode, parameters):
        self.emit(command_complete(opcode, parameters))

    def peers(self):
        return (c for c in self.link.controllers if c is not self)

    # -- reset ------------------------------------------------------------
    def command_0c03(self, opcode, _):
        for connection in list(self.classic_connections.values()):
            self.send_lmp_detach(connection)
        self.classic_connections.clear()
        self.sco_links.clear()
        self.on_hci_reset_state()
        self.reply(opcode, bytes([SUCCESS]))

    def send_lmp_detach(self, connection):
        for peer in self.peers():
            if peer.public_address == connection.peer_address:
                peer.on_classic_disconnected(self.public_address, 0x13)

    # -- identity and discovery -------------------------------------------
    def command_0c24(self, opcode, parameters):          # class of device
        self.class_of_device = int.from_bytes(parameters[:3], "little")
        self.reply(opcode, bytes([SUCCESS]))

    def command_0c23(self, opcode, _):
        self.reply(opcode, bytes([SUCCESS])
                   + self.class_of_device.to_bytes(3, "little"))

    def command_0c52(self, opcode, parameters):     # extended inquiry response
        self.eir = bytes(parameters[1:241]).ljust(240, b"\0")
        self.reply(opcode, bytes([SUCCESS]))

    def command_0c51(self, opcode, _):
        self.reply(opcode, bytes([SUCCESS, 0]) + self.eir)

    def command_0401(self, opcode, parameters):                  # inquiry
        length, limit = parameters[3], parameters[4]
        self.stop_inquiry()
        self.emit(command_status(opcode, SUCCESS))
        self.inquiry = asyncio.get_running_loop().create_task(
            self.run_inquiry(length * INQUIRY_TIME_UNIT, limit or 255))

    async def run_inquiry(self, duration, limit):
        await asyncio.sleep(INQUIRY_RESPONSE_DELAY)
        mode = self.settings[0x0C45][0]
        found = [c for c in self.peers()
                 if getattr(c, "classic_scan_enable", 0) & 1][:limit]
        for peer in found:
            address = bytes(peer.public_address)
            head = address + bytes([1, 0])          # page scan repetition R1
            device_class = peer.class_of_device.to_bytes(3, "little")
            if mode == 0:
                self.emit(event(0x02, bytes([1]) + head + bytes([0])
                                + device_class + bytes(2)))
                continue
            record = bytes([1]) + head + device_class + bytes(2) \
                + bytes([RSSI & 0xFF])
            if mode == 2:
                self.emit(event(0x2F, record + peer.eir))
            else:
                self.emit(event(0x22, record))
        await asyncio.sleep(max(0, duration - INQUIRY_RESPONSE_DELAY))
        self.inquiry = None
        self.emit(event(0x01, bytes([SUCCESS])))

    def stop_inquiry(self):
        if self.inquiry:
            self.inquiry.cancel()
            self.inquiry = None

    def command_0402(self, opcode, _):                    # inquiry cancel
        self.stop_inquiry()
        self.reply(opcode, bytes([SUCCESS]))

    def command_0c58(self, opcode, _):     # inquiry response transmit power
        self.reply(opcode, bytes([SUCCESS, 0]))

    # -- paging -----------------------------------------------------------
    def unreachable(self, address):
        """True if a peer with this address does not answer a page."""
        return not self.page_regardless and any(
            bytes(p.public_address) == address and not p.classic_scan_enable & 2
            for p in self.peers())

    def command_0405(self, opcode, parameters):          # create connection
        address = bytes(parameters[:6])
        if not self.unreachable(address):
            return False
        self.emit(command_status(opcode, SUCCESS))
        self.emit(event(0x03, bytes([PAGE_TIMEOUT, 0, 0]) + address
                        + bytes([1, 0])))

    def command_040a(self, opcode, parameters):       # reject connection
        address = next((peer for peer in self.classic_connections
                        if bytes(peer) == bytes(parameters[:6])), None)
        if address is None:
            self.emit(command_status(opcode, UNKNOWN_CONNECTION))
            return
        reason = parameters[6]
        self.emit(command_status(opcode, SUCCESS))
        self.send_lmp_packet(address, lmp.LmpNotAccepted(
            lmp.Opcode.LMP_HOST_CONNECTION_REQ, reason))
        del self.classic_connections[address]
        self.on_classic_connection_complete(address, reason)

    def command_0419(self, opcode, parameters):        # remote name request
        address = bytes(parameters[:6])
        if not self.unreachable(address):
            return False
        self.emit(command_status(opcode, SUCCESS))
        self.emit(event(0x07, bytes([PAGE_TIMEOUT]) + address + bytes(248)))

    # -- per-link commands: accepted, nothing to model on a virtual air ----
    def link_reply(self, opcode, parameters, extra=b""):
        self.reply(opcode, bytes([SUCCESS]) + bytes(parameters[:2]) + extra)

    def link_event(self, opcode, parameters, code, extra):
        self.emit(command_status(opcode, SUCCESS))
        self.emit(event(code, bytes([SUCCESS]) + bytes(parameters[:2]) + extra))

    def command_040f(self, opcode, parameters):   # change packet type
        self.link_event(opcode, parameters, 0x1D, bytes(parameters[2:4]))

    def command_041d(self, opcode, parameters):   # read remote version
        self.link_event(opcode, parameters, 0x0C, bytes([8, 0x0F, 0, 0, 0]))

    def command_041f(self, opcode, parameters):   # read clock offset
        self.link_event(opcode, parameters, 0x1C, bytes(2))

    def command_080d(self, opcode, parameters):   # link policy settings
        self.link_reply(opcode, parameters)

    command_0811 = command_080d                   # sniff subrating
    command_0c28 = command_080d                   # automatic flush timeout
    command_0c37 = command_080d                   # link supervision timeout

    def command_0809(self, opcode, parameters):   # role discovery
        handle = int.from_bytes(parameters[:2], "little")
        connection = self.find_classic_connection_by_handle(handle)
        role = connection.role if connection else 0
        self.link_reply(opcode, parameters, bytes([role]))

    def command_1405(self, opcode, parameters):   # read RSSI
        self.link_reply(opcode, parameters, bytes([0]))

    def command_1403(self, opcode, parameters):   # read link quality
        self.link_reply(opcode, parameters, b"\xff")

    # -- encryption -------------------------------------------------------
    def command_0413(self, opcode, parameters):
        handle = int.from_bytes(parameters[:2], "little")
        connection = self.find_classic_connection_by_handle(handle)
        if not connection:
            self.emit(command_status(opcode, 0x02))
            return
        self.emit(command_status(opcode, SUCCESS))
        enabled = parameters[2]
        for side, address in [(self, connection.peer_address)] + [
                (p, self.public_address) for p in self.peers()
                if p.public_address == connection.peer_address]:
            other = side.classic_connections.get(address)
            if other:
                side.emit(event(0x08, bytes([SUCCESS])
                                + other.handle.to_bytes(2, "little")
                                + bytes([enabled])))

    def command_1408(self, opcode, parameters):     # read encryption key size
        self.reply(opcode, bytes([SUCCESS]) + bytes(parameters[:2]) + b"\x10")
