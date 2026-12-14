"""Capture the actual LVGL scene over USB and save it as a PNG."""
import argparse
import struct
import time
import zlib
from pathlib import Path
import serial

parser = argparse.ArgumentParser()
parser.add_argument('--port', default='COM9')
parser.add_argument('--output', type=Path, default=Path('docs/previews/home-dark.png'))
args = parser.parse_args()
device = serial.Serial(port=None, baudrate=115200, timeout=.4)
device.dtr = device.rts = False
device.port = args.port
device.open()
with device:
    device.write(b'h')
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        line = device.readline()
        if line.startswith(b'SNAPSHOT_BEGIN '):
            width, height, stride, size = map(int, line.split()[1:])
            break
    else:
        raise SystemExit('Snapshot header not received')
    if not (0 < width <= 1024 and 0 < height <= 1024 and stride >= width * 2 and size <= 4 * 1024 * 1024):
        raise SystemExit('Invalid snapshot dimensions')
    data = bytearray()
    while len(data) < size and time.monotonic() < deadline:
        data.extend(device.read(min(16384, size - len(data))))
    if len(data) != size:
        raise SystemExit(f'Incomplete snapshot: {len(data)} / {size}')

rows = bytearray()
for y in range(height):
    rows.append(0)
    for x in range(width):
        color = struct.unpack_from('<H', data, y * stride + x * 2)[0]
        rows.extend((((color >> 11) & 31) * 255 // 31,
                     ((color >> 5) & 63) * 255 // 63,
                     (color & 31) * 255 // 31))

def chunk(kind, payload):
    return struct.pack('>I', len(payload)) + kind + payload + struct.pack('>I', zlib.crc32(kind + payload))

png = b'\x89PNG\r\n\x1a\n'
png += chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
png += chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_bytes(png)
print(f'Saved actual device scene: {args.output.resolve()} ({width} x {height})')
