"""Capture a bounded serial session, optionally sending a bring-up command."""
import argparse
import time
from pathlib import Path

import serial

parser = argparse.ArgumentParser()
parser.add_argument('--port', default='COM9')
parser.add_argument('--seconds', type=float, default=20)
parser.add_argument('--command', choices=list('btjpmwsqvugGU123LRCXSVWBP+-ADEIKJMNZYHO'))
parser.add_argument('--reset', action='store_true', help='Reset into the application before capture')
parser.add_argument('--dtr', action='store_true', help='Assert host DTR after reset')
parser.add_argument('--command-delay', type=float, default=3.0)
parser.add_argument('--output', type=Path, default=Path('logs/serial.txt'))
args = parser.parse_args()
args.output.parent.mkdir(parents=True, exist_ok=True)
device = serial.Serial(port=None, baudrate=115200, timeout=0.2)
device.dtr = False
device.rts = False
device.port = args.port
device.open()
with device, args.output.open('wb') as log:
    if args.reset:
        device.dtr = False
        device.rts = True
        time.sleep(0.2)
        device.rts = False
    time.sleep(0.4)
    if args.dtr:
        device.dtr = True
        device.rts = False
    if args.command:
        time.sleep(args.command_delay)
        device.write(args.command.encode('ascii'))
        device.flush()
    deadline = time.monotonic() + args.seconds
    while time.monotonic() < deadline:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            log.write(chunk)
            log.flush()
            print(chunk.decode('utf-8', errors='replace'), end='', flush=True)
