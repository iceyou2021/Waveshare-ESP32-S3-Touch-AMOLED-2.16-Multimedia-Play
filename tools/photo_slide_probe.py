"""Confirm the slide follows the swipe direction and report its frame rate."""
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


def swipe(device, x1, x2, y=300):
    for i in range(7):
        point(device, x1 + (x2 - x1) * i // 6, y)
        time.sleep(0.02)
    return drain(device, 2.0)


def main():
    device = open_port()
    device.write(b"s")
    drain(device, 2.0)
    device.write(b"j")
    drain(device, 3.5)
    for name, x1, x2 in (("swipe left  (next)", 400, 120), ("swipe right (previous)", 120, 400)):
        log = swipe(device, x1, x2)
        hits = [l.strip()[:110] for l in log.splitlines()
                if "photo transition" in l or "photo effect" in l]
        print("%-22s %s" % (name, " | ".join(hits) if hits else "(nothing)"))
    device.write(b"s")
    drain(device, 2.0)
    device.close()


if __name__ == "__main__":
    main()
