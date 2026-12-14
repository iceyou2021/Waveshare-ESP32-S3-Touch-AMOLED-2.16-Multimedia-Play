"""Open the weather page three times and log which attempts hit the network."""
import time
from pathlib import Path

import serial

PORT = 'COM9'
OUT = Path('logs/weather_cache.txt')

steps = [
    ('k', 22.0),   # first open: should fetch from network and store the cache
    ('s', 3.0),    # back to home
    ('k', 5.0),    # second open: cache hit
    ('s', 2.0),
    ('k', 5.0),    # third open: cache hit
    ('s', 2.0),
]

OUT.parent.mkdir(parents=True, exist_ok=True)
device = serial.Serial(port=None, baudrate=115200, timeout=0.2)
device.dtr = False
device.rts = False
device.port = PORT
device.open()
with device, OUT.open('wb') as log:
    print('--- boot log ---', flush=True)
    deadline = time.monotonic() + 4.0
    while time.monotonic() < deadline:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            log.write(chunk)
            log.flush()
            print(chunk.decode('utf-8', errors='replace'), end='', flush=True)
    for command, wait in steps:
        print('\n=== send %r, wait %.0fs ===' % (command, wait), flush=True)
        device.write(command.encode('ascii'))
        device.flush()
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            chunk = device.read(max(1, device.in_waiting))
            if chunk:
                log.write(chunk)
                log.flush()
                print(chunk.decode('utf-8', errors='replace'), end='', flush=True)
print('\n--- done, log at %s ---' % OUT)
