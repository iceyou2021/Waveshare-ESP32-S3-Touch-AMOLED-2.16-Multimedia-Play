"""Upload PET1 animation packs to /sdcard/pet over the USB serial link.

The firmware's media transfer command writes each file with O_EXCL, so packs
already on the card are reported and skipped instead of being overwritten.
Use files_ui on the device (or a card reader) to remove a pack before updating.

    python tools/send_pet_assets.py --port COM9
"""
import argparse
import struct
import time
import zlib
from pathlib import Path

import serial

ap = argparse.ArgumentParser()
ap.add_argument('--port', default='COM9')
ap.add_argument('--dir', default='test-media/pet')
args = ap.parse_args()

packs = sorted(Path(args.dir).glob('*.pet'))
if not packs:
    raise SystemExit('no .pet packs found in ' + args.dir)
print('%d packs, %.2f MiB' % (len(packs), sum(p.stat().st_size for p in packs) / 1048576),
      flush=True)

device = serial.Serial(port=None, baudrate=115200, timeout=.2, write_timeout=10)
device.dtr = False
device.rts = False
device.port = args.port
device.open()


def response(*prefixes, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = device.readline().decode('utf-8', errors='replace').strip()
        if line.startswith('FILE_ERROR'):
            raise RuntimeError(line)
        if line.startswith(prefixes):
            return line
    raise TimeoutError('device response timeout')


def send(path):
    data = path.read_bytes()
    name = path.name.encode('utf-8')
    checksum = zlib.crc32(data)
    header = b'F' + struct.pack('<BII', len(name), len(data), checksum) + name
    # The device rescans the media library after each file; a command sent while
    # it is busy would be dropped, so retry the handshake before giving up.
    for attempt in range(4):
        device.reset_input_buffer()
        device.write(header)
        try:
            response('FILE_READY', timeout=8)
            break
        except RuntimeError as error:
            if 'exists_or_card_unavailable' in str(error):
                print('  skip (already on card):', path.name, flush=True)
                return True
            raise
        except TimeoutError:
            if attempt == 3:
                raise
            time.sleep(2)
    done = None
    for offset in range(0, len(data), 4096):
        chunk = data[offset:offset + 4096]
        for attempt in range(3):
            if device.write(chunk) != len(chunk):
                raise IOError('short USB write')
            reply = response('FILE_CHUNK ', 'FILE_RETRY ', 'FILE_DONE ')
            kind, position, *_ = reply.split()
            if int(position) == offset + len(chunk):
                if kind == 'FILE_DONE':
                    done = reply
                break
            if kind != 'FILE_RETRY' or int(position) != offset:
                raise RuntimeError('receive length mismatch: ' + reply)
            print('  retry at', offset, flush=True)
        else:
            raise RuntimeError('chunk retry exhausted')
    if done is None:
        done = response('FILE_DONE ')
    if done != 'FILE_DONE %d %08x' % (len(data), checksum):
        raise RuntimeError('final checksum mismatch: ' + done)
    print('  ok', path.name, len(data), flush=True)
    time.sleep(1.5)  # let the firmware finish its media rescan
    return True


with device:
    time.sleep(4)  # the board is still booting after the flash reset
    device.reset_input_buffer()
    for pack in packs:
        send(pack)
print('all pet packs uploaded', flush=True)
