"""Toggle the shutdown row on its own and rehearse both films again."""
import struct
import time
import zlib
from pathlib import Path
import serial

root = Path(__file__).resolve().parents[1]
output = root / 'docs/previews'
log = []
device = serial.Serial(port=None, baudrate=115200, timeout=.1)
device.dtr = device.rts = False
device.port = 'COM9'
device.open()


def collect(seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        data = device.read(max(1, device.in_waiting))
        if data:
            log.append(data)


def text_so_far():
    return b''.join(log).decode('utf-8', 'replace')


def command(value, seconds=.7):
    device.write(value.encode())
    collect(seconds)


def tap(x, y, seconds=.9):
    command('\x60%d,%d\n' % (x, y), seconds)


def snapshot(name):
    device.write(b'h')
    deadline = time.monotonic() + 12
    width = height = stride = size = 0
    while time.monotonic() < deadline:
        line = device.readline()
        if line.startswith(b'SNAPSHOT_BEGIN '):
            width, height, stride, size = map(int, line.split()[1:])
            break
        log.append(line)
    else:
        raise TimeoutError('snapshot header missing: ' + name)
    data = bytearray()
    while time.monotonic() < deadline and len(data) < size:
        data.extend(device.read(size - len(data)))
    if len(data) != size:
        raise RuntimeError('incomplete snapshot')
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            pixel = struct.unpack_from('<H', data, y * stride + x * 2)[0]
            rows.extend((((pixel >> 11) & 31) * 255 // 31,
                         ((pixel >> 5) & 63) * 255 // 63,
                         (pixel & 31) * 255 // 31))

    def chunk(kind, payload):
        return (struct.pack('>I', len(payload)) + kind + payload +
                struct.pack('>I', zlib.crc32(kind + payload)))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
    (output / (name + '.png')).write_bytes(png)
    collect(.2)
    print('captured', name, flush=True)


try:
    collect(1.5)
    command('q', 1.5)
    if 'SCREEN state=off' in text_so_far():
        print('screen off -> wake', flush=True)
        command('~', 2.0)
    command('s', 1.4)
    tap(349, 358, 1.8)           # 系统设置
    command('>', 1.6)
    command('>', 1.6)            # scroll down to the two animation rows
    snapshot('rows-before-toggle')
    tap(240, 365, 1.2)           # 关机动画 row only
    snapshot('rows-after-toggle')
    command('s', 1.6)            # home
    command('"', 13.0)           # rehearse boot film, then the shutdown film
finally:
    device.close()
    text = text_so_far()
    (root / 'logs/anim-shut-toggle.log').write_text(text, encoding='utf-8', errors='replace')
    for line in text.splitlines():
        low = line.lower()
        if any(key in low for key in ('anim', 'still', 'clip', 'settings:')):
            print(line)
