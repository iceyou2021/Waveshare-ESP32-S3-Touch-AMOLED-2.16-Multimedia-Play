"""Scroll the settings list and cycle the picture-transition row.

Scratch helper, kept next to the other probes: the list is long enough that the
new row starts half visible, so it has to be dragged up before it can be tapped.
"""
import sys
import time

import serial

PORT = "COM9"


def open_port():
    for _ in range(20):
        try:
            device = serial.Serial(port=None, baudrate=115200, timeout=0.2)
            device.dtr = device.rts = False
            device.port = PORT
            device.open()
            time.sleep(0.4)
            return device
        except Exception:
            time.sleep(0.4)
    raise SystemExit("cannot open %s" % PORT)


def drain(device, seconds):
    raw = bytearray()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            raw.extend(chunk)
    return raw.decode("utf-8", "replace")


def point(device, x, y):
    device.write(("\x60%d,%d\n" % (x, y)).encode())


def main():
    device = open_port()
    scroll = int(sys.argv[1]) if len(sys.argv) > 1 else 150
    for step in range(6):
        point(device, 240, 450 - scroll * step // 5)
        time.sleep(0.04)
    log = drain(device, 1.2)
    print("scroll done")
    if len(sys.argv) > 2:
        tap_y = int(sys.argv[2])
        point(device, 240, tap_y)
        print(drain(device, 1.4)[-400:])
    device.close()


if __name__ == "__main__":
    main()
