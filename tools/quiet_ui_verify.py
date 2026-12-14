"""COM6 UI-only checks: no audio commands or volume slider touches."""
import time
from pathlib import Path
import serial

device = serial.Serial(port=None, baudrate=115200, timeout=0.1)
device.dtr = device.rts = False
device.port = 'COM6'
device.open()
log = bytearray()
def wait(seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        log.extend(device.read(max(1, device.in_waiting)))
def send(command, delay=0.8):
    device.write(command)
    wait(delay)
try:
    wait(2)
    send(b'sq')
    send(b'`350,355\n', 1.5)
    for _ in range(8):
        send(b'>', 0.7)
    for _ in range(8):
        send(b'Y', 0.7)
    send(b'q')
    send(b'`45,38\n', 1)
    send(b'B', 2)
    send(b'q', 2)
finally:
    device.close()
    Path('logs').mkdir(exist_ok=True)
    Path('logs/quiet-ui-verify.txt').write_bytes(log)
print(log.decode('utf-8', 'replace'))
