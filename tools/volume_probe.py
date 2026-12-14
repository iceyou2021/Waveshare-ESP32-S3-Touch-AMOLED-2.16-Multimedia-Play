"""Drive the video overlay over USB serial to probe playback and the volume HUD.

The plan is a list of "<seconds>:<command>" pairs sent to the firmware's
diagnostic command channel.  Gestures are injected through the same LVGL
input path as real touch, so what happens here matches a finger on the glass.

Example:  --plan 1:s,2:s,3:G,10:[,11:&,14:(,17:),21:s
"""
import argparse
import time
from pathlib import Path

import serial

parser = argparse.ArgumentParser()
parser.add_argument('--port', default='COM9')
parser.add_argument('--seconds', type=float, default=26)
parser.add_argument('--plan', default='1:s,2:s,3:G,10:[,11:&,14:(,17:),21:s')
parser.add_argument('--output', type=Path, default=Path('logs/volume-probe.txt'))
args = parser.parse_args()

plan = [(float(at), command) for at, command in (item.split(':', 1) for item in args.plan.split(',') if item)]
plan.sort()

args.output.parent.mkdir(parents=True, exist_ok=True)
device = serial.Serial(port=None, baudrate=115200, timeout=0.05)
device.dtr = False
device.rts = False
device.port = args.port
device.open()

with device, args.output.open('wb') as log:
    print('plan:', plan)

    def pump(seconds):
        """Read for a while, returning whatever text arrived."""
        text = b''
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            chunk = device.read(max(1, device.in_waiting))
            if chunk:
                log.write(chunk)
                log.flush()
                text += chunk
            else:
                time.sleep(0.01)
        return text

    # Opening the port resets an ESP32-S3, so wait for the app to be ready before
    # sending anything instead of racing the boot log.
    seen = b''
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline and b'media index ready' not in seen:
        seen += pump(0.2)
    if b'media index ready' not in seen:
        print('boot marker not seen, starting anyway')
    else:
        print('firmware ready')

    start = time.monotonic()
    sent = 0
    while time.monotonic() - start < args.seconds:
        now = time.monotonic() - start
        while sent < len(plan) and now >= plan[sent][0]:
            command = plan[sent][1]
            device.write(command.encode('ascii'))
            device.flush()
            print(f'{now:6.2f}s -> {command!r}')
            sent += 1
        pump(0.02)
print('wrote', args.output)
