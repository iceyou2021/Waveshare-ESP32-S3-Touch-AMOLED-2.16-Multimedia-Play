"""Check the scrub swipe: direction and how far one swipe moves the playhead.

The clip is paused right after it opens so the run stays quiet; seeking works the
same on a paused frame.
"""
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


def swipe(device, x1, x2, y):
    for i in range(9):
        point(device, x1 + (x2 - x1) * i // 8, y)
        time.sleep(0.03)
    return drain(device, 1.4)


def main():
    device = open_port()
    device.write(b"q")
    if "SCREEN state=off" in drain(device, 1.2):
        device.write(b"~")
        drain(device, 1.6)
    device.write(b"s")
    drain(device, 2.0)
    device.write(b"2")
    log = drain(device, 3.0)
    for line in log.splitlines():
        if "video: opened" in line:
            print("  " + line.strip()[:140])
    device.write(b"u")                      # pause, keep it quiet
    drain(device, 0.5)
    for label, x1, x2 in (("swipe right", 90, 390), ("swipe left", 390, 90)):
        point(device, 240, 240)             # tap the frame, HUD up
        drain(device, 0.6)
        log = swipe(device, x1, x2, 240)
        hits = [l.strip()[:120] for l in log.splitlines() if "video seek" in l]
        print("  %s -> %s" % (label, hits[0] if hits else "(no seek)"))
    point(device, 240, 240)
    drain(device, 0.6)
    device.write(b"s")
    drain(device, 2.0)
    device.write(b"q")
    print([l.strip() for l in drain(device, 1.4).splitlines() if "SETTINGS" in l])
    device.close()


if __name__ == "__main__":
    main()
