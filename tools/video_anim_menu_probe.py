"""Long-press a playing clip: pause, freeze the frame, show the menu.

The demo clip carries a PCM track, so the console volume is taken to zero for
the test and put back to the exact stored value afterwards.
"""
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


def stored_volume():
    command('q', 1.2)
    for line in text_so_far().splitlines()[::-1]:
        if 'SETTINGS volume=' in line:
            return int(line.split('volume=')[1].split()[0])
    return None


def command(value, seconds=.6):
    device.write(value.encode())
    collect(seconds)


def tap(x, y, seconds=.9):
    command('\x60%d,%d\n' % (x, y), seconds)


def hold(x, y, seconds=2.2):
    command('\x60%d,%dL\n' % (x, y), seconds)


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


volume = None
try:
    collect(1.5)
    command('q', 1.2)
    if 'SCREEN state=off' in text_so_far():
        command('~', 2.0)
    volume = stored_volume()
    print('stored volume', volume, flush=True)
    for _ in range((volume or 0) // 5):
        command('-', .25)                 # step down to zero, no speaker output
    command('q', 1.2)
    command('s', 1.4)
    command('v', 5.0)                     # video demo player
    hold(240, 240, 2.4)                   # freeze + menu
    snapshot('video-anim-menu')
    tap(240, 316, 1.2)                    # 取消
    command('s', 1.6)
finally:
    if volume:
        for _ in range(volume // 5):
            command('+', .25)             # put the stored volume back
        command('q', 1.2)
    device.close()
    text = text_so_far()
    (root / 'logs/video-anim-menu.log').write_text(text, encoding='utf-8', errors='replace')
    for line in text.splitlines():
        low = line.lower()
        if any(key in low for key in ('anim', 'video', 'volume', 'diag')):
            print(line)
