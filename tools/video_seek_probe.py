"""Check the video gestures: with the control layer up a horizontal swipe must
scrub the timeline, and with the layer hidden it must still switch clips.

The touch injection has no explicit drag command: every `x,y point restarts the
340 ms press window at a new spot, so a run of points inside one window is a
drag. That is exactly how a finger is seen by LVGL.
"""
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


def key(device, text, seconds):
    device.write(text.encode())
    return drain(device, seconds)


def tap(device, x, y, wait=0.8):
    device.write(("`%d,%d\n" % (x, y)).encode())
    return drain(device, wait)


def drag(device, x1, x2, y, steps=8, pause=0.03, settle=1.6):
    for i in range(steps + 1):
        x = x1 + (x2 - x1) * i // steps
        device.write(("`%d,%d\n" % (x, y)).encode())
        time.sleep(pause)
    return drain(device, settle)


def lines(log, keys):
    for line in log.splitlines():
        if any(k in line for k in keys):
            print("   " + line)


def main():
    device = open_port()
    state = key(device, "q", 1.5)
    if "SCREEN state=off" in state:
        key(device, "~", 1.6)
    key(device, "s", 2.0)

    print("video open")
    lines(key(device, "v", 3.2), ("video:", "opened"))
    print("hud up")
    tap(device, 240, 240, 1.0)
    print("swipe left with hud -> forward")
    lines(drag(device, 380, 100, 240), ("video seek", "swipe kind"))
    print("swipe right with hud -> back")
    lines(drag(device, 100, 380, 240), ("video seek", "swipe kind"))
    print("hide hud, then swipe left -> next clip")
    tap(device, 240, 240, 1.0)
    lines(drag(device, 380, 100, 240), ("video seek", "swipe kind", "video:"))
    key(device, "s", 1.6)
    device.close()


if __name__ == "__main__":
    main()
