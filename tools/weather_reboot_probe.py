"""Reset the board, then open the weather page once to prove the cache survives a reboot."""
import time
from pathlib import Path

import serial

OUT = Path('logs/weather_reboot.txt')
device = serial.Serial(port=None, baudrate=115200, timeout=0.2)
device.dtr = False
device.rts = False
device.port = 'COM9'
device.open()
OUT.parent.mkdir(parents=True, exist_ok=True)
with device, OUT.open('wb') as log:
    # EN low -> hardware reset
    device.rts = True
    time.sleep(0.2)
    device.rts = False
    started = time.monotonic()

    def pump(seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            chunk = device.read(max(1, device.in_waiting))
            if chunk:
                log.write(chunk)
                log.flush()

    pump(9.0)   # boot to the home screen
    device.write(b'k')
    device.flush()
    pump(8.0)   # the page must come up from the cache, no Wi-Fi
print('done', OUT)
