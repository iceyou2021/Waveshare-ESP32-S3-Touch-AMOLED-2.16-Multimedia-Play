"""Swipe to the next picture and grab a snapshot part-way through the change.

Used to prove the transition actually runs on the panel instead of assuming it
from the log. Pass the delay in milliseconds and the output path.
"""
import struct
import sys
import time
import zlib
from pathlib import Path

import serial

PORT = "COM9"


def open_port():
    for _ in range(20):
        try:
            device = serial.Serial(port=None, baudrate=115200, timeout=0.4)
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


def snapshot(device, path):
    device.write(b"h")
    deadline = time.monotonic() + 20
    width = height = stride = size = 0
    while time.monotonic() < deadline:
        line = device.readline()
        if line.startswith(b"SNAPSHOT_BEGIN "):
            width, height, stride, size = map(int, line.split()[1:])
            break
    else:
        raise SystemExit("snapshot header not received")
    data = bytearray()
    while len(data) < size and time.monotonic() < deadline:
        data.extend(device.read(min(16384, size - len(data))))
    if len(data) != size:
        raise SystemExit("incomplete snapshot %d/%d" % (len(data), size))
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            color = struct.unpack_from("<H", data, y * stride + x * 2)[0]
            rows.extend((((color >> 11) & 31) * 255 // 31,
                         ((color >> 5) & 63) * 255 // 63,
                         (color & 31) * 255 // 31))

    def chunk(kind, payload):
        return (struct.pack(">I", len(payload)) + kind + payload +
                struct.pack(">I", zlib.crc32(kind + payload)))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
    Path(path).write_bytes(png)
    print("saved %s (%dx%d)" % (path, width, height))


def main():
    delay = int(sys.argv[1]) if len(sys.argv) > 1 else 260
    output = sys.argv[2] if len(sys.argv) > 2 else "tmp/photo_mid.png"
    # "right" drags the finger towards the right edge, i.e. the previous picture.
    to_right = len(sys.argv) > 3 and sys.argv[3] == "right"
    device = open_port()
    device.write(b"q")
    if "SCREEN state=off" in drain(device, 1.2):
        device.write(b"~")
        drain(device, 1.6)
    device.write(b"s")
    drain(device, 2.0)
    device.write(b"j")
    drain(device, 3.5)
    x1, x2 = (120, 400) if to_right else (400, 120)
    for i in range(7):
        device.write(("\x60%d,300\n" % (x1 + (x2 - x1) * i // 6)).encode())
        time.sleep(0.02)
    time.sleep(delay / 1000.0)
    snapshot(device, output)
    device.close()


if __name__ == "__main__":
    main()
