"""Round two: pick boot/shut film from the long-press menu and check the rows."""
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


def command(value, seconds=.7):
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
    while len(data) < size and time.monotonic() < deadline:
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
    collect(3.5)
    command('s', 1.2)
    command('j', 2.0)            # photo demo
    hold(240, 240)               # menu; slideshow is frozen while it is up
    snapshot('anim-menu5')
    tap(240, 196, 1.4)           # 设为开机动画
    snapshot('anim-toast-boot')
    collect(2.4)                 # toast expires, slideshow resumes
    hold(240, 240)
    tap(240, 255, 1.4)           # 设为关机动画
    snapshot('anim-toast-shut')
    collect(2.0)
    command('s', 1.4)
    tap(349, 358, 1.8)           # 系统设置 card
    tap(240, 290, 1.0)           # put 相册轮播间隔 back: 30 -> 60
    tap(240, 290, 1.0)           # 60 -> 5
    snapshot('settings-top-restored')
    command('>', 1.6)            # scroll the settings list down
    snapshot('settings-anim-rows4')
finally:
    device.close()
    text = b''.join(log).decode('utf-8', 'replace')
    (root / 'logs/anim-menu-verify2.log').write_text(text, encoding='utf-8', errors='replace')
    for line in text.splitlines():
        if any(key in line for key in ('anim', 'settings:', 'photo', 'diag', 'home:')):
            print(line)
