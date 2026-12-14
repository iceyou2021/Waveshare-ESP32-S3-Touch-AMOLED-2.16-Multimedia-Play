"""Rehearse both configured films over serial and check they play to the end.

The clip limit was raised from a hard 4 s to BOOT_ANIM_CLIP_LIMIT_MS (10 s), so
the acceptance criterion is that the sample clip reports shown == total frames
instead of being cut off mid-file. Nothing is powered off here.
"""
import sys
import time

import serial

PORT = "COM9"
BAUD = 115200


def open_port():
    for _ in range(20):
        try:
            device = serial.Serial(port=None, baudrate=BAUD, timeout=0.2)
            device.dtr = device.rts = False
            device.port = PORT
            device.open()
            return device
        except Exception:
            time.sleep(0.4)
    raise SystemExit("cannot open %s" % PORT)


def drain(device, seconds):
    raw = bytearray()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            chunk = device.read(max(1, device.in_waiting))
        except serial.SerialException:
            break
        if chunk:
            raw.extend(chunk)
    return bytes(raw).decode("utf-8", "replace")


def main():
    device = open_port()
    time.sleep(1.0)
    device.write(b"q")
    state = drain(device, 1.6)
    for line in state.splitlines():
        if any(k in line for k in ("SCREEN state", "SETTINGS", "animations")):
            print(line)
    if "SCREEN state=off" in state:
        print("screen was off, waking it")
        device.write(b"~")
        drain(device, 1.2)

    print("rehearsing boot + shutdown films")
    device.write(b'"')
    text = drain(device, 30)
    device.close()

    keep = ("bootanim", "error", "reboot")
    for line in text.splitlines():
        if any(k in line for k in keep):
            print(line)

    ok = "shown=" in text and " of " in text
    truncated = False
    for line in text.splitlines():
        if "shown=" not in line:
            continue
        shown, total = line.split("shown=")[1].split(" of ")[:2]
        shown, total = shown.strip(), total.split()[0]
        print("frames %s / %s" % (shown, total))
        if shown != total:
            truncated = True
    print("RESULT", "full-length" if ok and not truncated else "needs review")
    return 0


if __name__ == "__main__":
    sys.exit(main())
