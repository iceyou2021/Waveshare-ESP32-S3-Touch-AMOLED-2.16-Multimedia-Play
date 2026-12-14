"""Check that the photo and video grids keep separate folder filters.

One serial session, one pass: narrow the photo grid to pictures/1, leave it,
open the video player and open its grid. The video grid must still be showing
the whole card (`dir=(all folders)`), not the photo folder.
"""

import time

import serial

PORT = "COM9"
BAUD = 115200


def connect():
    device = serial.Serial(port=None, baudrate=BAUD, timeout=0.2)
    device.dtr = device.rts = False
    device.port = PORT
    device.open()
    time.sleep(0.5)
    device.reset_input_buffer()
    return device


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
    return raw.decode("utf-8", "replace")


def tap(device, x, y, wait=1.0):
    device.write(("`%d,%d\n" % (x, y)).encode())
    time.sleep(0.5)
    return drain(device, wait)


def key(device, data, wait=1.6):
    device.write(data.encode())
    return drain(device, wait)


def show(log, keys, title):
    print("--- %s ---" % title)
    for line in log.splitlines():
        if any(k in line for k in keys):
            print(line.strip())


def main():
    device = connect()
    try:
        state = key(device, "q", 1.4)
        show(state, ("SCREEN state", "DISPLAY brightness"), "state")
        if "SCREEN state=off" in state:
            key(device, "~", 1.5)

        key(device, "s", 1.8)
        show(key(device, "j", 2.6), ("photo 480",), "album")
        tap(device, 240, 240)        # the controls hide themselves after ~4 s
        show(tap(device, 240, 31), ("grid open",), "photo grid")
        show(tap(device, 212, 29), ("grid folder menu",), "photo folders")
        show(tap(device, 240, 165), ("grid folder =",), "pick pictures/1")

        key(device, "s", 1.8)
        show(key(device, "v", 1.2), ("video:",), "video player")
        # The video controls hide themselves, and the first tap only brings them
        # back; the second one lands on the nine-cell pill.
        tap(device, 240, 31, wait=0.6)
        show(tap(device, 240, 31, wait=1.4), ("grid open", "thumb page"), "video grid")

        # Reverse direction: narrowing the video grid must not touch the photo
        # grid, which is still pinned to pictures/1.
        show(tap(device, 212, 29), ("grid folder menu",), "video folders")
        show(tap(device, 240, 165), ("grid folder =",), "pick a video folder")
        key(device, "s", 1.8)
        key(device, "j", 2.4)
        tap(device, 240, 240)
        show(tap(device, 240, 31), ("grid open",), "photo grid again")
    finally:
        device.close()


if __name__ == "__main__":
    main()
