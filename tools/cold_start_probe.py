"""Cold-start the board from the host and capture what it prints on the way up."""
import subprocess
import sys
import time
from pathlib import Path
import serial

root = Path(__file__).resolve().parents[1]
port = 'COM9'

idf_python = Path(sys.executable)
subprocess.run([str(idf_python), '-m', 'esptool', '--chip', 'esp32s3', '--port', port,
                '--before', 'default-reset', '--after', 'hard-reset', 'flash-id'],
               check=False, capture_output=True)

log = bytearray()
deadline = time.monotonic() + 30
device = None
while time.monotonic() < deadline and device is None:
    try:
        device = serial.Serial(port=None, baudrate=115200, timeout=.1)
        device.dtr = device.rts = False
        device.port = port
        device.open()
    except Exception:
        device = None
        time.sleep(.3)

if device is None:
    raise SystemExit('port never came back')

end = time.monotonic() + 14
while time.monotonic() < end:
    data = device.read(max(1, device.in_waiting))
    if data:
        log.extend(data)
device.close()

text = log.decode('utf-8', 'replace')
(root / 'logs/anim-cold-start.log').write_text(text, encoding='utf-8', errors='replace')
for line in text.splitlines():
    low = line.lower()
    if any(key in low for key in ('anim', 'still', 'clip', 'home', 'setting', 'es8311', 'codec_init')):
        print(line)
