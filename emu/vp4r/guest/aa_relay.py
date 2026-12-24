#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Between the accessory telephone of the VM and one TCP port: the "head unit
server" of the Android Auto app, brought here by adb.

vp4r-vm --android-auto HOST:PORT starts it beside the VM, in a sandbox of its
own: the VM keeps no network at all, and this process sees nothing of the VM but
the telephone's socket.

The telephone is in the car's USB socket from the start. The app is called when
the radio sends its first bytes, so it need not run before. Without it, or when
either side ends the session, the telephone is unplugged and comes back as an
ordinary one.
"""
import select
import socket
import sys
import threading
import time

AGAIN_AFTER = 5             # seconds without the app until the next attempt
QEMU_STARTS_WITHIN = 1800   # seconds; the first start prepares the disks


def pump(source, sink):
    try:
        while data := source.recv(65536):
            sink.sendall(data)      # waits for a slow reader, and so does QEMU
    except OSError:
        pass
    for side in source, sink:       # one end has gone: neither goes on alone
        try:
            side.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def say(text):
    print("android-auto: " + text, file=sys.stderr, flush=True)


def session(cable, address):
    select.select([cable], [], [])
    if not cable.recv(1, socket.MSG_PEEK):
        return True                 # nothing was said: QEMU ended, or a reset
    try:
        app = socket.create_connection(address, timeout=10)
    except OSError as error:
        say("the radio is calling, but %s:%d does not answer (%s)"
            % (*address, error.strerror or error))
        return False
    with app:
        app.settimeout(None)
        app.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        say("connected to %s:%d" % address)
        to_radio = threading.Thread(target=pump, args=(app, cable))
        to_radio.start()
        pump(cable, app)
        to_radio.join()
    say("the session has ended")
    return False


def main():
    path, target = sys.argv[1:]
    host, _, port = target.rpartition(":")
    address = host.strip("[]") or "127.0.0.1", int(port)
    give_up = time.monotonic() + QEMU_STARTS_WITHIN
    seen = False
    while True:
        with socket.socket(socket.AF_UNIX) as cable:
            try:
                cable.connect(path)
            except OSError:         # QEMU is not there yet, or no longer
                if seen or time.monotonic() > give_up:
                    return
                time.sleep(0.5)
                continue
            seen = True
            ended_by_vm = session(cable, address)
        time.sleep(0.5 if ended_by_vm else AGAIN_AFTER)


if __name__ == "__main__":
    main()
