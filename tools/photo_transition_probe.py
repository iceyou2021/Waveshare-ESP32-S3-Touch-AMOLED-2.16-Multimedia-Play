"""Swipe through pictures and report which transition ran.

The transition logs its effect and target file, so a run proves both the
out/in animation pair and that the viewer recovered afterwards.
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


def drag(device, x1, x2, y, steps=8, pause=0.03, settle=2.2):
    for i in range(steps + 1):
        device.write((chr(96) + "%d,%d\n" % (x1 + (x2 - x1) * i // steps, y)).encode())
        time.sleep(pause)
    return drain(device, settle)


def main():
    swipes = int(sys.argv[1]) if len(sys.argv) > 1 else 3
    device = open_port()
    device.write(b"q")
    if "SCREEN state=off" in drain(device, 1.5):
        device.write(b"~")
        drain(device, 1.8)
    device.write(b"s")
    drain(device, 2.2)
    device.write(b"j")
    drain(device, 3.5)
    for i in range(swipes):
        log = drag(device, 380, 100, 240)
        for line in log.splitlines():
            if any(k in line for k in ("photo transition", "photo 480", "swipe kind")):
                print("  " + line[:130])
    device.close()


if __name__ == "__main__":
    main()
