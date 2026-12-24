# SPDX-License-Identifier: GPL-2.0-or-later
"""The Qualcomm (ROME) vendor part of the virtual Bluetooth controller.

This is what devc-seromap_hci-qcabt speaks on the HCI UART before it hands the
port to the Bluetooth stack. The sequence and the bytes the driver accepts were
read from the driver (QR40.1, functions at 0x804cb44..0x804d2dc) and match the
"EDL" protocol of Linux drivers/bluetooth/btqca.c:

  HCI Reset
  FC48 <baud code>           change the UART baud rate (115200 first, then -B)
  FC00 19                    read the SoC version
  FC00 1E <len> <data>       download the rampatch, then the NVM settings (TLV)
  HCI Reset

The patch and NVM files are the guest's own (/etc/bluetooth); they are checked
for consistency and counted, never stored.
"""

OP_EDL = 0xFC00
OP_SET_BAUD = 0xFC48
EDL_GET_VERSION = 0x19
EDL_TLV_DOWNLOAD = 0x1E
EVT_VENDOR = 0xFF
EDL_CMD_RESULT = 0x00
EDL_VERSION_RESPONSE = 0x02
EDL_TLV_DOWNLOAD_RESPONSE = 0x04
BAUD_EVENT_SUBCODE = 0x92
BAUD_EVENT_OK = 0x01

# codes of the driver's table at 0x8057540
BAUD_RATES = {0: 115200, 1: 57600, 2: 38400, 3: 19200, 4: 9600, 5: 230400,
              6: 250000, 7: 460800, 8: 500000, 9: 720000, 10: 921600,
              11: 1000000, 12: 125000, 13: 2000000, 14: 3000000, 15: 4000000,
              16: 1600000, 17: 3200000, 18: 3500000}
# The host flushes its UART when it reprograms it, so this event must follow later
BAUD_EVENT_DELAY = 0.2

# SoCs the driver has files for (table at 0x80574f0): name -> (soc_id, rom_ver).
# Which one the radio carries is not recovered; 3.2 is the newest it supports.
SOC_VERSIONS = {"2.1": (0x11, 0x0200), "3.0": (0x22, 0x0300),
                "3.2": (0x44, 0x0302)}
PRODUCT_ID = 0x00000008          # not recovered, the driver only logs it
PATCH_VERSION = 0x0111           # not recovered, the driver only logs it

TLV_PATCH = 1
TLV_NVM = 2
TLV_PATCH_DOWNLOAD_MODE = 14     # offset in the file; bit 0: no event per segment
NVM_TAG_BD_ADDR = 2
# the address in the driver's read-only data (0x805431c): a placeholder
PLACEHOLDER_BD_ADDR = bytes.fromhex("112233445566")


def event(code, *parameters):
    body = bytes(parameters)
    return bytes([0x04, code, len(body)]) + body


class QcaVendor:
    def __init__(self, send, later, note, soc, on_bd_addr):
        self.send = send                # bytes of one H4 packet to the host
        self.later = later              # later(seconds, callable)
        self.note = note                # one line for the HCI log
        self.soc_id, self.rom_version = SOC_VERSIONS[soc]
        self.on_bd_addr = on_bd_addr
        self.reset()

    def reset(self):
        """Power-on state. An HCI Reset keeps the downloaded patch."""
        self.baud_rate = 115200
        self.download = bytearray()

    def command(self, opcode, parameters):
        """Handle a vendor command; False if this chip does not know it."""
        if opcode == OP_SET_BAUD and len(parameters) == 1:
            return self.set_baud_rate(parameters[0])
        if opcode == OP_EDL and parameters[:1] == bytes([EDL_GET_VERSION]):
            self.send_version()
            return True
        if (opcode == OP_EDL and parameters[:1] == bytes([EDL_TLV_DOWNLOAD])
                and len(parameters) > 2
                and len(parameters) == 2 + parameters[1]):
            self.tlv_segment(parameters[2:])
            return True
        return False

    def set_baud_rate(self, code):
        if code not in BAUD_RATES:
            self.note("vendor: unknown baud rate code %d" % code)
            return False
        self.baud_rate = BAUD_RATES[code]
        self.note("vendor: baud rate %d" % self.baud_rate)
        # Command Complete with opcode 0, then the vendor event at the new rate
        self.send(event(0x0E, 1, 0, 0, 0))
        self.later(BAUD_EVENT_DELAY, lambda: self.send(
            event(EVT_VENDOR, BAUD_EVENT_SUBCODE, BAUD_EVENT_OK)))
        return True

    def send_version(self):
        self.note("vendor: version query, soc_id %#x rom %#06x"
                  % (self.soc_id, self.rom_version))
        self.send(event(EVT_VENDOR, EDL_CMD_RESULT, EDL_VERSION_RESPONSE,
                        *PRODUCT_ID.to_bytes(4, "little"),
                        *PATCH_VERSION.to_bytes(2, "little"),
                        *self.rom_version.to_bytes(2, "little"),
                        *self.soc_id.to_bytes(4, "little")))

    def tlv_segment(self, data):
        self.download += data
        file = self.download
        kind = file[0]
        size = 4 + int.from_bytes(file[1:4], "little")
        complete = len(file) >= size
        acknowledge = True
        if kind == TLV_PATCH and len(file) > TLV_PATCH_DOWNLOAD_MODE:
            acknowledge = complete or not file[TLV_PATCH_DOWNLOAD_MODE] & 1
        status = 0
        if complete:
            what = {TLV_PATCH: "rampatch", TLV_NVM: "NVM"}.get(kind, "unknown")
            if len(file) != size or what == "unknown":
                status = 1
            self.note("vendor: %s download complete, TLV type %d, %d bytes, "
                      "%s" % (what, kind, len(file),
                              "ok" if not status else "REJECTED"))
            if kind == TLV_NVM and not status:
                self.apply_nvm(bytes(file[4:]))
            self.download = bytearray()
        if acknowledge:
            self.send(event(EVT_VENDOR, EDL_CMD_RESULT,
                            EDL_TLV_DOWNLOAD_RESPONSE, status))

    def apply_nvm(self, tags):
        position = 0
        while position + 12 <= len(tags):
            tag = int.from_bytes(tags[position:position + 2], "little")
            length = int.from_bytes(tags[position + 2:position + 4], "little")
            value = tags[position + 12:position + 12 + length]
            if (tag == NVM_TAG_BD_ADDR and length == 6
                    and value != PLACEHOLDER_BD_ADDR):
                self.on_bd_addr(value)
            position += 12 + length
