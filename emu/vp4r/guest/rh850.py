#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The virtual RH850: the companion controller's side of its two links to the J6,
and of the car's bus with the front panel (machine/vp4r_panel.c) and car.py.

It imitates the protocol, not the V850 CPU. The links are unix sockets that QEMU
connects to:

  UART4 (921600 baud)  early boot: UpdateRTC asks for the time, quickci_app for
                       the doors. Frame: a5 38 <~sum(payload)> <length> payload
  SPI (McSPI1)         the IPC used by ps_ipc and everything behind it. The
                       RH850 is the master and clocks 64-byte frames, see
                       machine/rh850_spi.c for the socket format.
  panel                what is pressed and which lamps are lit, see
                       machine/vp4r_panel.c for the format
  control              datagrams of "vp4r-vm car" (guest/drive.py): gear, speed,
                       day or night

What the RH850 says is in the tables UART_REPLIES and IPC_REPLIES. A request that
is in no table is logged as UNKNOWN and left unanswered. CAN_SIGNALS says what a
CAN frame changes; the frames come from a candump-style file (no CAN adapter or
interface is involved).

Where each layout comes from, and what is "not recovered", is noted at the entry.
"""
import argparse
import collections
import datetime
import json
import os
import selectors
import socket
import struct
import sys
import time

import car

UART_SYNC, UART_KIND = 0xA5, 0x38

FRAME_SIZE = 64
PAYLOAD_MAX = 50
FRAME_DATA, FRAME_INIT = 0x00, 0x01
IDLE_SEQUENCE = 1
FIRST_DATA_SEQUENCE, LAST_SEQUENCE = 2, 0x7FFF
# The real master's timing is not recovered. These keep the link responsive
# without loading the emulated CPU.
BUSY_DELAY, IDLE_DELAY = 0.005, 0.050
SIGNAL_PERIOD = 10              # seconds, for --signal
# A guest that asks without end must not fill our memory or the disk
QUEUE_MAX = 1024
LOG_MAX = 256 << 20

MODULE_AUDIO = 3                # as_audio_service
MODULE_CAN = 6                  # vs_can
MODULE_POWER = 8                # ss_power
MODULE_AUDIO = 3                # as_audio_service
MODULE_KEYS = 0x11              # ps_key_handler
MODULE_DIAG = 10                # vs_vp4_diag
MODULE_NAMES = {3: "as_audio_service", 6: "vs_can", 8: "ss_power",
                10: "vs_vp4_diag", 0x11: "ps_key_handler",
                0x12: "software download", 0x17: "vs diag",
                0x19: "ss_logger", 0x29: "nw_connection_manager"}


# The RH850 starts the tuner and audio chip and tells as_audio_service how that
# went (OnD3BootStatusMsg: one byte, 1 is success)
D3_BOOT_STATUS, D3_BOOT_SUCCESS = 0x50, b"\1"

# what a VM snapshot needs besides the guest's side of the link
LINK_STATE = ("sequence", "last_j6_sequence", "send_init", "started",
              "clock_wanted", "climate_wanted", "user_mode")


class Log:
    def __init__(self, path):
        self.file = open(path, "w", buffering=1) if path else None
        self.start = time.monotonic()
        self.room = LOG_MAX

    def __call__(self, text, show=False):
        line = "%9.3f %s" % (time.monotonic() - self.start, text)
        if self.file and self.room > 0:
            self.room -= len(line) + 1
            print(line if self.room > 0 else "the log is full", file=self.file)
        if show or not self.file:
            sys.stderr.write("\r\n[rh850] %s\r\n" % line)


def hexdump(data):
    return data.hex(" ") or "-"


# --------------------------------------------------------------------------
# UART4

def rtc_reply(rh850):
    """UpdateRTC takes day, month, year, second, minute and hour from fields 3-8
    and sets the clock with mktime(). Field 2 is skipped; not recovered."""
    now = datetime.datetime.now(datetime.timezone.utc)
    return "&RTCBM|0|%d|%d|%d|%d|%d|%d|" % (now.day, now.month, now.year % 100,
                                            now.second, now.minute, now.hour)


def door_reply(rh850):
    """quickci_app reads three one-digit values named DOOR, DDP and DDS; all 0
    is taken as every door closed. The meaning of DDP and DDS is not recovered."""
    return "&DOOR|%d|DDP|0|DDS|0|" % bool(rh850.vehicle.doors_open)


# request string -> reply (None: an acknowledgement, nothing to send)
UART_REPLIES = {
    "UpdateRTC_RTC_APP_READY": rtc_reply,
    "UpdateRTC_RTC_DATA_ACK": None,
    "QuickCI_DOOR_APP_READY": door_reply,
    "QuickCI_DOOR_DATA_ACK": None,
}


class Uart:
    def __init__(self, rh850):
        self.rh850 = rh850
        self.buffer = bytearray()
        self.stray = 0                  # bytes outside any frame

    def skip(self, count):
        if count and not self.stray:
            self.rh850.log("UNKNOWN uart4 bytes outside a frame (only the "
                           "first are shown): %s"
                           % hexdump(self.buffer[:min(count, 16)]))
        self.stray += count
        del self.buffer[:count]

    def receive(self, data):
        self.buffer += data
        while True:
            start = self.buffer.find(UART_SYNC)
            if start < 0:
                self.skip(len(self.buffer))
                return
            self.skip(start)
            if len(self.buffer) < 4 or len(self.buffer) < 4 + self.buffer[3]:
                return
            kind, checksum, length = self.buffer[1:4]
            payload = bytes(self.buffer[4:4 + length])
            if checksum != ~sum(payload) & 0xFF:
                self.skip(1)
                continue
            del self.buffer[:4 + length]
            if kind == UART_KIND:
                self.message(payload)
            else:
                self.rh850.log("UNKNOWN uart4 frame kind 0x%02x: %s"
                               % (kind, hexdump(payload.rstrip(b"\0"))))

    def message(self, payload):
        # byte 0 is a type number (1, 2, 4, 8), then a C string
        text = payload[1:].split(b"\0")[0].decode("latin-1")
        log = self.rh850.log
        if payload[:1] == b"&":
            log("uart4 <- echo of a reply (the port is not yet in raw mode)")
            return
        if text not in UART_REPLIES:
            log("UNKNOWN uart4 request type %d %r" % (payload[0], text))
            return
        log("uart4 <- %s" % text)
        if UART_REPLIES[text]:
            reply = UART_REPLIES[text](self.rh850)
            body = reply.encode()
            log("uart4 -> %s" % reply)
            self.rh850.send_uart(bytes((UART_SYNC, UART_KIND,
                                        ~sum(body) & 0xFF, len(body))) + body)


# --------------------------------------------------------------------------
# IPC messages over SPI. Names and ids of the RH850 -> J6 messages are the
# callback table of ss_power (USA 40.1, built at 0x806aa90).

STARTUP_CONFIRMATION = 0x37
POWER_REQUEST = 0x78
HEARTBEAT_REQUEST = 0x20
VOLTAGE_TEMPERATURE_FAN = 0xC1
IGNITION_STATUS = 0x55
BOOT_MODE_RESPONSE = 0xFE
# to vs_can (OnRecvIPCMessageCB): u16 signal number, u8 length, the value
VEHICLE_SIGNAL = 0x97
# to vs_vp4_diag (ReceiveVehicleServiceNotification): u16 CAN id, the 8 bytes of
# a frame with the car's configuration, which vs_cal stores
VEHICLE_CONFIGURATION = 0x2B
# Signals of vs_can that Android Auto's service in the radio subscribes to. The
# numbers are from vs_can's table (USA 40.1, 396 entries of 52 bytes) joined with
# the event numbers of libvs_can_if.so. 385 and 391 are passed on as they are.
# 55 is a CAN frame behind 5 bytes that its handler (0x80bdb30) does not read:
# bytes 2 and 3 are the speed in 1/128 km/h
GEAR_SIGNAL, DAY_SIGNAL, SPEED_SIGNAL = 385, 391, 55
GEARS = {"P": 0, "R": 1, "N": 2, "D": 4}    # as mm_gal_service translates them
SPEED_MAX = 500                 # km/h; two bytes hold a little more
KEY = 0x8A                      # to ps_key_handler (InterpretKeyPress)
KNOB_TURNED = 0x8B              # to ps_key_handler (InterpretRotaryKey)
# The numbers are those of the table in the HMI's libui_gtf_plugin.so. What they
# do was seen on the screen. 7003 is "back", which this panel does not have
KEY_NUMBERS = {car.MUTE: 7000, car.ENTER: 7001, car.SCREEN_OFF: 7002}
KNOB_NUMBERS = {car.VOLUME: 9000, car.TUNE: 9001}
# vs_can's side of the climate unit: the state of all (car.Climate.info), a
# change that the user wants (u8 feature, u8 value, 2 bytes 0), and "tell me",
# which it sends when it starts
CLIMATE_INFO, CLIMATE_REQUEST, CLIMATE_INFO_REQUEST = 0x41, 0x42, 0x43
LAMPS_MAGIC = 0x5A              # of the panel's link
# to vs_vp4_diag (ReceiveCfgCompleteNotification), at most one byte, not used:
# vs_cal saves what the frames before it said
CONFIGURATION_COMPLETE = 0xC2
# from vs_vp4_diag (SendServiceReadyNotification): it has its session with
# vs_cal; what comes earlier is lost ("Session is not yet ready")
DIAG_SERVICE_READY = 0xB3
# to vs_can (OnRecvDateTimeIPCMessageCB, registered at 0x809522a)
CLOCK = 0x350


def startup_confirmation(rh850):
    """13 bytes (OnIPCStartupConfirmationRxd, 0x8069ddc)."""
    boot_mode, wakeup_type = 0, 1           # as logged by a running unit
    hardware_version, matched_hardware = 1, 1
    software_type, image_type = 0, 0
    version = (22, 16, 1)                   # BootMicroVersion.txt of QR40.1
    return bytes((boot_mode << 4 | wakeup_type, 0, hardware_version,
                  matched_hardware, software_type, 0xFF, 0xF0 | image_type,
                  *version, *version))


def power_request(rh850):
    """9 bytes (OnIPCPowerRequestRxd, 0x80699d0). Offset 2 startup reason and
    6 user mode as seen on a unit, 7 power mode, 8 shutdown trigger. Offsets
    0-1 and 3-5 are not read by this handler: not recovered. User mode 0 turns
    the radio off, sound and screen, as the button on the volume knob does. That
    the RH850 says it with this message is inferred: no key number was found."""
    startup_reason, power_mode, shutdown_trigger = 2, 0, 0
    return bytes((0, 0, startup_reason, 0, 0, 0, rh850.user_mode, power_mode,
                  shutdown_trigger))


def voltage_temperature_fan(rh850):
    """3 bytes (OnIPCVoltageTempFanDataMsgRxd, 0x806a19c): volts * 10, degrees
    Celsius (offset of the scale not recovered), fan states in two nibbles."""
    return bytes((round(rh850.vehicle.battery_volts * 10),
                  rh850.vehicle.board_temperature, 0))


def ignition_status(rh850):
    """2 bytes (OnIgnStatusRxd, 0x8064de8). The first is the ignition state; that
    it carries the CAN signal CmdIgnStat unchanged (4 = run) is not
    confirmed."""
    return bytes((rh850.vehicle.ignition_status, 0))


def on_startup_notification(rh850, payload):
    if rh850.no_startup:
        rh850.log("--no-startup: the notification is left unanswered", True)
        return
    for message_id, build in ((STARTUP_CONFIRMATION, startup_confirmation),
                              (POWER_REQUEST, power_request),
                              (IGNITION_STATUS, ignition_status),
                              (VOLTAGE_TEMPERATURE_FAN,
                               voltage_temperature_fan)):
        rh850.send(MODULE_POWER, message_id, build(rh850))
    rh850.send(MODULE_AUDIO, D3_BOOT_STATUS, D3_BOOT_SUCCESS)
    rh850.started = True


def on_set_boot_mode(rh850, payload):
    rh850.send(MODULE_POWER, BOOT_MODE_RESPONSE, payload[:1])


def on_reset_request(rh850, payload):
    """A real RH850 resets the J6 after payload[1] seconds (the field meanings
    follow ss_power's SendResetRequestToBootMicro; units not confirmed). Only
    logged unless --honour-reset, which ends this process and with it the VM."""
    reason, delay = payload[0], payload[1]
    if rh850.honour_reset:
        rh850.log("ss_power asks for a reset (reason 0x%02x): in %d s"
                  % (reason, delay), True)
        rh850.reset_at = time.monotonic() + delay
    else:
        rh850.log("ss_power asks for a reset (reason 0x%02x, %d s): NOT done, "
                  "see --honour-reset" % (reason, delay), True)


def on_heartbeat_response(rh850, payload):
    rh850.heartbeats_answered += 1
    rh850.log("heartbeat answered (%d of %d): %s"
              % (rh850.heartbeats_answered, rh850.heartbeats_sent,
                 hexdump(payload)))


class Clock:
    """The clock the HMI shows. The RH850 keeps it; the J6 gets it in message
    0x350 and changes it with 0x310. (The time that UpdateRTC asks for in early
    boot is overwritten by startup_4s_my18.sh with a fake date.) The settings
    are not kept from one run of the VM to the next."""
    # minutes west of UTC that vs_can has a zone name for (table at 0x812a070)
    ZONES = {600, 540, 480, 420, 360, 300, 270, 240, 210, 180, 120, 0, -60,
             -120, -180, -210, -240, -300, -330, -345, -360, -420, -480, -540,
             -570, -600, -660, -720}
    DST_BIAS = -60

    def __init__(self):
        self.utc_offset = 0             # seconds: GPS time against the host's
        self.user_offset = 0            # what the user added on the Clock page
        self.format = 1                 # 0: 12 hours, 1: 24 hours
        # 0: "Sync Time with GPS", 1: set by hand. There is no GPS here; with 0
        # the navigation sends the time zone of its default position
        self.mode = 1
        now = time.localtime()
        self.dst = int(now.tm_isdst > 0)
        self.bias = -now.tm_gmtoff // 60 - self.dst * self.DST_BIAS
        if self.bias not in self.ZONES:
            self.bias = self.dst = 0

    def utc(self):
        return (datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
                + datetime.timedelta(seconds=self.utc_offset))

    def shown(self):
        west = self.bias + self.dst * self.DST_BIAS
        return self.utc() + datetime.timedelta(seconds=self.user_offset - west * 60)

    def message(self, kind):
        """31 bytes. Kind 0: time and date, 1: format, 2: mode, 3: all."""
        # byte 28 is passed on by vs_can, its meaning is not recovered
        return (bytes((kind,)) + clock_fields(self.shown())
                + clock_fields(self.utc())
                + struct.pack("<BiiiBBB", self.dst, self.bias, self.DST_BIAS, 0,
                              0, self.format, self.mode))


def clock_fields(when):
    return struct.pack("<BBBHBB", when.second, when.minute, when.hour,
                       when.year, when.month, when.day)


def on_vehicle_service(rh850, payload):
    """vs_can says it is up (SendServiceReadyIPC, byte 3 = 1) or going down.
    That the RH850 answers with the clock is inferred: the HMI has no other
    source, and vs_can never asks for it."""
    rh850.clock_wanted = payload[3:4] == b"\1"
    if rh850.clock_wanted:
        rh850.send_clock(3)


def on_clock_setting(rh850, payload):
    """29 bytes: kind, second, minute, hour, u16 year, month, day, ..., three
    i32 at 15 (bias, DST bias, standard bias), format at 27, mode at 28. Kinds 0
    to 3 come from the HMI, 4 and 5 from the navigation. The answers are
    inferred from what vs_can accepts."""
    clock = rh850.wall_clock
    kind = payload[0]
    second, minute, hour, year, month, day = struct.unpack_from("<BBBHBB",
                                                                payload, 1)
    try:
        if kind in (1, 4) and month and not 2000 <= year < 2100:
            raise ValueError("year %d" % year)
        if kind in (0, 1):
            old = clock.shown()
            new = (old.replace(hour=hour, minute=minute, second=second)
                   if kind == 0 else old.replace(year=year, month=month, day=day))
            clock.user_offset += round((new - old).total_seconds())
            answer = 0
        elif kind == 2:
            clock.format = payload[27]
            answer = 1
        elif kind == 3:
            clock.mode = payload[28]
            if clock.mode == 0:
                clock.user_offset = 0
            answer = 2
        elif kind == 4:
            if not month:
                return                  # no GPS fix, all fields are zero
            gps = datetime.datetime(year, month, day, hour, minute, second)
            clock.utc_offset += round((gps - clock.utc()).total_seconds())
            answer = 3
        elif kind == 5:
            bias = struct.unpack_from("<i", payload, 15)[0]
            if abs(bias) > 24 * 60:
                raise ValueError("%d minutes from UTC" % bias)
            clock.bias = bias
            answer = 3
        else:
            rh850.log("UNKNOWN kind %d of clock setting" % kind)
            return
    except ValueError as error:
        rh850.log("clock setting refused: %s" % error)
        return
    rh850.log("clock: shows %s, UTC %s, format %d, mode %d"
              % (clock.shown().isoformat(" ", "seconds"),
                 clock.utc().isoformat(" ", "seconds"), clock.format,
                 clock.mode))
    rh850.send_clock(answer)


def on_diag_ready(rh850, payload):
    """The car's configuration, once; the unit uses it from its next start."""
    for can_id, data in rh850.configuration:
        rh850.log("vehicle configuration, CAN 0x%x: %s"
                  % (can_id, hexdump(data)))
        rh850.send(MODULE_DIAG, VEHICLE_CONFIGURATION,
                   struct.pack("<H", can_id) + data)
    if rh850.configuration:
        rh850.send(MODULE_DIAG, CONFIGURATION_COMPLETE, b"\0")


def on_climate_info_request(rh850, payload):
    rh850.climate_wanted = True
    rh850.send_climate()


def on_climate_request(rh850, payload):
    feature, value = payload[0], payload[1]
    if rh850.car.climate.request(feature, value, time.monotonic()):
        rh850.send_climate()
    else:
        rh850.log("UNKNOWN climate feature 0x%02x: %d" % (feature, value))


# (sender module, message id) -> (name, handler or None: noted, no answer known
# or needed)
IPC_REPLIES = {
    # to the amplifier on the vehicle bus, if AmpPresent; 02 00 01 N: volume N
    (MODULE_AUDIO, 0x304): ("external amplifier", None),
    (MODULE_POWER, 0x27): ("startup notification", on_startup_notification),
    (MODULE_POWER, 0x30): ("heartbeat response", on_heartbeat_response),
    (MODULE_POWER, 0x42): ("acknowledgement", None),
    (MODULE_POWER, 0xFD): ("set boot mode", on_set_boot_mode),
    (MODULE_POWER, 0xFF): ("reset request", on_reset_request),
    (MODULE_CAN, 0x96): ("vehicle service", on_vehicle_service),
    (MODULE_CAN, 0x310): ("clock setting", on_clock_setting),
    (MODULE_CAN, CLIMATE_REQUEST): ("climate request", on_climate_request),
    (MODULE_CAN, CLIMATE_INFO_REQUEST): ("climate info request",
                                         on_climate_info_request),
    (MODULE_DIAG, DIAG_SERVICE_READY): ("service ready", on_diag_ready),
}


class Vehicle:
    """The signals the RH850 reports. Constant unless CAN frames change them."""
    ignition_status = 4
    doors_open = 0              # bits: driver, passenger, left rear
    battery_volts = 13.8
    board_temperature = 35


# CAN id -> (Vehicle attribute, value from the 8 data bytes). Ids and bit
# positions are those of a bench CAN emulator (PNET CBC_I4 and CBC_I2).
CAN_SIGNALS = {
    0x122: ("ignition_status", lambda data: data[0] & 7),
    0x2FA: ("doors_open", lambda data: data[0] & 7),
}


def drive_signal(name, value):
    """What "vp4r-vm car" asks for, as (vs_can signal id, data bytes)."""
    if name == "gear":
        return GEAR_SIGNAL, struct.pack("<I", GEARS[value])
    if name == "light":
        return DAY_SIGNAL, struct.pack("<I", {"night": 0, "day": 1}[value])
    if name == "speed":
        speed = float(value)
        if not 0 <= speed <= SPEED_MAX:
            raise ValueError(value)
        return SPEED_SIGNAL, bytes(5) + struct.pack(">HHI", 0,
                                                    round(speed * 128), 0)
    raise KeyError(name)


class CanLog:
    """Follows a candump-style file: "(time) iface ID [dlc] xx xx ..."."""

    def __init__(self, path):
        self.path = path
        self.position = 0
        self.partial = b""

    def frames(self):
        try:
            with open(self.path, "rb") as file:
                if os.fstat(file.fileno()).st_size < self.position:
                    self.position, self.partial = 0, b""    # writer restarted
                file.seek(self.position)
                new = file.read()
        except OSError:
            return      # not there yet, or (on a Windows drive) being rewritten
        self.position += len(new)
        lines = (self.partial + new).split(b"\n")
        self.partial = lines.pop()
        for line in lines:
            words = line.split(b")", 1)[-1].split()
            try:
                yield int(words[1], 16), bytes(int(w, 16) for w in words[3:])
            except (IndexError, ValueError):
                pass


def checksum(frame):
    return ~sum(struct.unpack("<32H", frame)) & 0xFFFF


def make_frame(sequence, info, message=None):
    frame = bytearray(FRAME_SIZE)
    struct.pack_into("<HB", frame, 0, sequence, info)
    if message:
        module, message_id, payload = message
        struct.pack_into("<BBHBB", frame, 8, module, 2, message_id,
                         len(payload), 0)
        frame[14:14 + len(payload)] = payload
    struct.pack_into("<H", frame, 6, checksum(bytes(frame)))
    return bytes(frame)


class Rh850:
    def __init__(self, log, heartbeat_period, honour_reset=False,
                 no_startup=False):
        self.log = log
        self.no_startup = no_startup
        self.honour_reset = honour_reset
        self.reset_at = None
        self.signals = {}               # vs_can signal id: data bytes
        self.configuration = ()         # (CAN id, 8 data bytes)
        self.vehicle = Vehicle()
        self.wall_clock = Clock()
        self.car = car.Car()
        self.user_mode = 1
        self.panel_socket = None
        self.panel_buffer = bytearray()
        self.lamps = None               # the last ones sent
        self.heartbeat_period = heartbeat_period
        self.uart_socket = None
        self.spi_socket = None
        self.spi_buffer = bytearray()
        self.queue = collections.deque()
        self.clock_at = None            # when to clock the armed slave
        self.restart_link()

    def restart_link(self):
        self.queue.clear()
        self.overflowed = False
        self.clock_wanted = False       # vs_can is up
        self.climate_wanted = False     # and has asked for the climate
        self.clock_minute = None        # the last one sent
        self.signal_at = None           # when to (re)send the vs_can signals
        self.send_init = True
        self.sequence = FIRST_DATA_SEQUENCE
        self.last_j6_sequence = None
        self.started = False
        self.heartbeats_sent = self.heartbeats_answered = 0
        self.heartbeat_at = self.status_at = None

    def can_frame(self, can_id, data):
        if can_id not in CAN_SIGNALS or len(data) < 1:
            return
        attribute, value_of = CAN_SIGNALS[can_id]
        value = value_of(data)
        if value == getattr(self.vehicle, attribute):
            return
        setattr(self.vehicle, attribute, value)
        self.log("can %03x: %s = %d" % (can_id, attribute, value), True)
        if attribute == "ignition_status" and self.started:
            self.send(MODULE_POWER, IGNITION_STATUS, ignition_status(self))

    def drive(self, text):
        """A datagram of "vp4r-vm car": it lasts, and is repeated as the others"""
        try:
            name, value = text.decode("ascii").split()
            signal, data = drive_signal(name, value)
        except (KeyError, ValueError, UnicodeDecodeError):
            self.log("UNKNOWN request to the car: %r" % text[:40])
            return
        self.log("the car: %s %s" % (name, value))
        self.signals[signal] = data
        if self.clock_wanted:           # vs_can is up
            self.send_signal(signal, data)
            if self.signal_at is None:
                self.signal_at = time.monotonic() + SIGNAL_PERIOD

    def send_signal(self, signal, data):
        self.log("vs_can signal 0x%x: %s" % (signal, hexdump(data)))
        self.send(MODULE_CAN, VEHICLE_SIGNAL,
                  struct.pack("<HB", signal, len(data)) + data)

    def send_clock(self, kind):
        self.clock_minute = self.wall_clock.shown().minute
        self.send(MODULE_CAN, CLOCK, self.wall_clock.message(kind))

    def send_climate(self):
        """To the radio and to the lamps"""
        if self.climate_wanted:
            self.send(MODULE_CAN, CLIMATE_INFO, self.car.climate.info())
        self.send_lamps()

    def send_lamps(self):
        lamps = self.car.lamps()
        if self.panel_socket and lamps != self.lamps:
            self.lamps = lamps
            self.panel_socket.sendall(bytes((LAMPS_MAGIC, lamps, ~lamps & 0xFF)))

    def panel_receive(self, data):
        self.panel_buffer += data
        while len(self.panel_buffer) >= 2:
            control, value = struct.unpack_from("<Bb", self.panel_buffer)
            del self.panel_buffer[:2]
            self.control(control, value)

    def control(self, control, value):
        """One is pressed (1), released (0) or turned (steps)."""
        self.log("panel: control %d: %+d" % (control, value))
        if control in KNOB_NUMBERS and value:
            # one message for all steps: number, direction (0 is clockwise), steps
            self.send(MODULE_KEYS, KNOB_TURNED,
                      struct.pack("<HBB", KNOB_NUMBERS[control], value < 0,
                                  abs(value)))
        elif control in KEY_NUMBERS:
            self.send(MODULE_KEYS, KEY,
                      struct.pack("<HB", KEY_NUMBERS[control], value == 1))
        elif control == car.START:
            self.car.release()
            self.lamps = None
            self.send_lamps()
        elif control == car.POWER:
            if value == 1 and self.started:
                self.user_mode ^= 1
                self.send(MODULE_POWER, POWER_REQUEST, power_request(self))
        elif control == car.FAN:
            self.car.climate.turn_fan(value)
            self.send_climate()
        elif value == 0:
            self.car.release()
        elif self.car.press(control, time.monotonic()):
            self.send_climate()
        else:
            self.send_lamps()

    def send_uart(self, data):
        self.uart_socket.sendall(data)

    def send(self, module, message_id, payload):
        assert len(payload) <= PAYLOAD_MAX
        if len(self.queue) >= QUEUE_MAX:
            if not self.overflowed:
                self.overflowed = True
                self.log("%d messages wait for the J6: further ones are dropped"
                         % QUEUE_MAX, True)
            return
        self.queue.append((module, message_id, payload))
        if self.clock_at is not None:
            self.clock_at = min(self.clock_at, time.monotonic() + BUSY_DELAY)

    def clock(self):
        """Exchange one frame with the armed slave."""
        self.clock_at = None
        if self.send_init:
            frame = make_frame(IDLE_SEQUENCE, FRAME_INIT)
            self.send_init = False
            self.log("spi -> init")
        elif self.queue:
            message = self.queue.popleft()
            frame = make_frame(self.sequence, FRAME_DATA, message)
            self.log("spi -> module 0x%02x id 0x%02x: %s seq %d"
                     % (message[0], message[1], hexdump(message[2]),
                        self.sequence),
                     False)
            self.sequence = (self.sequence + 1 if self.sequence < LAST_SEQUENCE
                             else FIRST_DATA_SEQUENCE)
        else:
            frame = make_frame(IDLE_SEQUENCE, FRAME_DATA)
        self.spi_socket.sendall(struct.pack("<H", len(frame)) + frame)

    def spi_receive(self, data):
        self.spi_buffer += data
        while len(self.spi_buffer) >= 2:
            length = struct.unpack_from("<H", self.spi_buffer)[0]
            if len(self.spi_buffer) < 2 + length:
                return
            frame = bytes(self.spi_buffer[2:2 + length])
            del self.spi_buffer[:2 + length]
            if not length:              # the slave is armed
                busy = self.send_init or self.queue
                self.clock_at = time.monotonic() + (BUSY_DELAY if busy
                                                    else IDLE_DELAY)
            elif length == FRAME_SIZE:
                self.frame(frame)
            else:
                self.log("UNKNOWN spi frame size %d" % length, True)

    def frame(self, frame):
        sequence, info = struct.unpack_from("<HB", frame)
        if not any(frame):
            return                      # nothing was queued for sending
        if sum(struct.unpack("<32H", frame)) & 0xFFFF != 0xFFFF:
            self.log("spi <- bad checksum: %s" % hexdump(frame), True)
            return
        if info == FRAME_INIT:
            self.log("spi <- init")
            if self.last_j6_sequence is not None:   # ps_ipc restarted
                self.restart_link()
            return
        if info != FRAME_DATA:
            self.log("spi <- frame info 0x%02x seq %d" % (info, sequence))
            return
        module, _, message_id, length = struct.unpack_from("<BBHB", frame, 8)
        if not message_id and not length:
            return                      # idle
        if sequence != IDLE_SEQUENCE and sequence == self.last_j6_sequence:
            return                      # repeated
        self.last_j6_sequence = sequence
        self.message(module, message_id, frame[14:14 + min(length, PAYLOAD_MAX)])

    def message(self, module, message_id, payload):
        if module == MODULE_CAN and self.signal_at is None and self.signals:
            # vs_can is talking, but registers its handlers later
            self.signal_at = time.monotonic() + SIGNAL_PERIOD
        entry = IPC_REPLIES.get((module, message_id))
        sender = MODULE_NAMES.get(module, "module")
        if not entry:
            self.log("UNKNOWN request from %s 0x%02x id 0x%02x: %s"
                     % (sender, module, message_id, hexdump(payload)))
            return
        name, handler = entry
        self.log("spi <- %s 0x%02x id 0x%02x %s: %s"
                 % (sender, module, message_id, name, hexdump(payload)))
        if handler:
            try:
                handler(self, payload)
            except (IndexError, struct.error):
                self.log("%s: too short, no answer" % name, True)

    def periodic(self, now):
        """What the RH850 sends by itself once ss_power has started (and the
        vs_can signals, repeated like the cyclic CAN frames behind them)."""
        if self.signal_at is not None and now >= self.signal_at:
            self.signal_at = now + SIGNAL_PERIOD
            for signal, data in self.signals.items():
                self.send_signal(signal, data)
        if self.car.climate.periodic(now):
            self.send_climate()
        # The HMI shows what the last message said until the next one comes
        if (self.clock_wanted and
                self.wall_clock.shown().minute != self.clock_minute):
            self.send_clock(0)
        if not self.started:
            return
        if self.status_at is None:
            self.status_at = now + 1
            self.heartbeat_at = now + self.heartbeat_period
        if now >= self.status_at:
            self.status_at = now + 1
            self.send(MODULE_POWER, VOLTAGE_TEMPERATURE_FAN,
                      voltage_temperature_fan(self))
        if now >= self.heartbeat_at:
            self.heartbeat_at = now + self.heartbeat_period
            self.heartbeats_sent += 1
            self.send(MODULE_POWER, HEARTBEAT_REQUEST,
                      bytes((self.heartbeats_sent & 0xFF,)))


def listen(path):
    if os.path.exists(path):
        os.unlink(path)
    server = socket.socket(socket.AF_UNIX)
    server.bind(path)
    server.listen(1)
    return server


def listen_control(path):
    if os.path.exists(path):
        os.unlink(path)
    control = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    control.bind(path)
    return control


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--uart", required=True, help="socket path for UART4")
    parser.add_argument("--spi", required=True, help="socket path for McSPI1")
    parser.add_argument("--log")
    parser.add_argument("--heartbeat", type=float, default=5.0,
                        help="seconds between heartbeat requests")
    parser.add_argument("--honour-reset", action="store_true",
                        help="end the emulator when ss_power asks for a reset")
    parser.add_argument("--no-startup", action="store_true",
                        help="leave ss_power's startup notification unanswered: "
                             "a radio that never starts, for diagnosis")
    parser.add_argument("--can", metavar="FILE",
                        help="candump-style file of the vehicle's CAN frames")
    parser.add_argument("--signal", action="append", default=[],
                        metavar="ID=HEXBYTES",
                        help="send vs_can this signal, repeatedly, once it is "
                             "up (3=01000000: metric units)")
    parser.add_argument("--vehicle-config", action="append", default=[],
                        metavar="CANID=HEXBYTES",
                        help="send vs_vp4_diag this configuration frame of the "
                             "car, which the radio stores and uses from its "
                             "next start: 8 bytes; the second one of 0x3f2 is "
                             "the country (docs/tuner.md)")
    parser.add_argument("--panel", metavar="SOCKET",
                        help="socket path for the front panel")
    parser.add_argument("--control", metavar="SOCKET",
                        help='socket path for "vp4r-vm car"')
    parser.add_argument("--save-state", metavar="FILE",
                        help="when the emulator ends, write the state of the "
                             "IPC link for --load-state")
    parser.add_argument("--load-state", metavar="FILE",
                        help="continue the link of a VM snapshot: the guest "
                             "drops frames that do not follow the last one")
    args = parser.parse_args()

    rh850 = Rh850(Log(args.log), args.heartbeat, args.honour_reset,
                  args.no_startup)
    if args.load_state:
        with open(args.load_state) as f:
            state = json.load(f)
        rh850.car.load(state.pop("car"))
        for name, value in state.items():
            setattr(rh850, name, value)
    for signal in args.signal:
        signal_id, data = signal.split("=")
        rh850.signals[int(signal_id, 0)] = bytes.fromhex(data)
    for frame in args.vehicle_config:
        can_id, data = frame.split("=")
        if len(bytes.fromhex(data)) != 8:
            parser.error("--vehicle-config needs 8 bytes")
        rh850.configuration += ((int(can_id, 0), bytes.fromhex(data)),)
    can = CanLog(args.can) if args.can else None
    servers = {"uart": listen(args.uart), "spi": listen(args.spi)}
    if args.panel:
        servers["panel"] = listen(args.panel)
    print("ready", flush=True)
    selector = selectors.DefaultSelector()
    for name, server in servers.items():
        connection = server.accept()[0]
        setattr(rh850, name + "_socket", connection)
        selector.register(connection, selectors.EVENT_READ, name)
    if args.control:
        selector.register(listen_control(args.control), selectors.EVENT_READ,
                          "control")
    uart = Uart(rh850)
    handlers = {"uart": uart.receive, "spi": rh850.spi_receive,
                "panel": rh850.panel_receive}
    while True:
        now = time.monotonic()
        if can:
            for can_id, data in can.frames():
                rh850.can_frame(can_id, data)
        rh850.periodic(now)
        if rh850.reset_at is not None and now >= rh850.reset_at:
            rh850.log("reset: closing the links", True)
            return
        if rh850.clock_at is not None and now >= rh850.clock_at:
            rh850.clock()
        wait = 0.2
        if rh850.clock_at is not None:
            wait = max(0, min(wait, rh850.clock_at - now))
        for key, _ in selector.select(wait):
            data = key.fileobj.recv(4096)
            if key.data == "control":
                rh850.drive(data)
                continue
            if not data:                # QEMU is gone
                if args.save_state:
                    state = {name: getattr(rh850, name) for name in LINK_STATE}
                    state["car"] = rh850.car.save()
                    with open(args.save_state, "w") as f:
                        json.dump(state, f)
                return
            handlers[key.data](data)


if __name__ == "__main__":
    main()
