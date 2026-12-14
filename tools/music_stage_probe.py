"""Silent on-device probe: music stage views, reader screens and 2048.

Sends single-character console commands, captures the LVGL snapshot after each
interesting step and saves it as a PNG. No test tones are triggered; the device's
own volume setting is left untouched.
"""
import struct
import time
import zlib
from pathlib import Path

import serial

PORT = 'COM9'
OUT = Path('logs/music_stage_probe.txt')
PNG_DIR = Path('logs')

steps = [
    ('q', 1.5, None),                 # report volume/settings first
    (';', 3.0, None),                # home music card -> real player
    ('h', 3.0, 'music_cover.png'),
    ('*', 1.5, None),                # tap the stage -> spectrum
    ('h', 3.0, 'music_spectrum.png'),
    ('*', 1.5, None),                # tap the stage -> lyrics
    ('h', 3.0, 'music_lyrics.png'),
    ('*', 1.5, None),                # tap the stage -> back to cover
    ('s', 1.5, None),                # leave the player
    ('@', 1.5, None),                # tools page
    ('^', 2.0, None),                # reader card
    ('h', 3.0, 'reader_list.png'),
    ('f', 2.5, None),                # first book row
    ('h', 3.0, 'reader_book.png'),
    ('M', 1.5, None),                # reader back button
    ('@', 1.5, None),                # tools page again
    ('/', 2.0, None),                # 2048 card
    ('h', 3.0, 'game_board.png'),
    ('M', 1.5, None),                # 2048 back button
]


def chunk(kind, payload):
    return (struct.pack('>I', len(payload)) + kind + payload +
            struct.pack('>I', zlib.crc32(kind + payload)))


def save_png(buffer, name):
    start = buffer.find(b'SNAPSHOT_BEGIN ')
    end = buffer.find(b'\nSNAPSHOT_END\n')
    if start < 0 or end <= start:
        print('  !! no snapshot in response')
        return
    header_end = buffer.find(b'\n', start)
    width, height, stride, size = map(int, buffer[start:header_end].split()[1:])
    data = bytes(buffer[header_end + 1:end])
    if len(data) < size:
        print('  !! snapshot truncated %d / %d' % (len(data), size))
        return
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            color = struct.unpack_from('<H', data, y * stride + x * 2)[0]
            rows.extend((((color >> 11) & 31) * 255 // 31,
                         ((color >> 5) & 63) * 255 // 63,
                         (color & 31) * 255 // 31))
    png = b'\x89PNG\r\n\x1a\n'
    png += chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
    path = PNG_DIR / name
    path.write_bytes(png)
    print('  saved %s (%dx%d)' % (path, width, height), flush=True)


OUT.parent.mkdir(parents=True, exist_ok=True)
device = serial.Serial(port=None, baudrate=115200, timeout=0.05)
device.dtr = False
device.rts = False
device.port = PORT
device.open()
with device, OUT.open('wb') as log:
    def drain(seconds):
        buffer = bytearray()
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            data = device.read(max(1, device.in_waiting))
            if data:
                buffer.extend(data)
        return buffer

    boot = drain(2.0)
    log.write(boot)
    print(boot.decode('utf-8', errors='replace'), end='', flush=True)
    for command, wait, png in steps:
        print('\n=== %r (%.1fs) ===' % (command, wait), flush=True)
        device.write(command.encode('ascii'))
        device.flush()
        buffer = drain(wait)
        log.write(b'=== %s ===\n' % command.encode('ascii'))
        log.write(buffer)
        log.flush()
        # Print only the readable lines, binary snapshot data is not text.
        head = bytes(buffer[:buffer.find(b'SNAPSHOT_BEGIN ')]) if b'SNAPSHOT_BEGIN ' in buffer else bytes(buffer)
        print(head.decode('utf-8', errors='replace'), end='', flush=True)
        if png:
            save_png(buffer, png)
print('\ndone: %s' % OUT, flush=True)
