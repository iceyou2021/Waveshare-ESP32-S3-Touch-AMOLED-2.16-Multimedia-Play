"""Listen on the console while the user holds the side key: catches the shutdown run."""
import sys
import time
from pathlib import Path
import serial

root = Path(__file__).resolve().parents[1]
seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 180.0
log = bytearray()
device = serial.Serial(port=None, baudrate=115200, timeout=.2)
device.dtr = device.rts = False
device.port = 'COM9'
device.open()

try:
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            log.extend(chunk)
finally:
    try:
        device.close()
    except Exception:
        pass
    text = log.decode('utf-8', 'replace')
    (root / 'logs/shutdown-longpress.log').write_text(text, encoding='utf-8', errors='replace')
    keep = ('shutting', 'bootanim', 'powering off', 'SCREEN', 'READY', 'animations')
    print('captured %d bytes' % len(log))
    for line in text.splitlines():
        if any(key in line for key in keep):
            print(line)
