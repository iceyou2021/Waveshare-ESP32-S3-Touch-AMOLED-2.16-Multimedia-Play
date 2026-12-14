"""Walk the folder-filter feature on the device and grab screenshots.

The capture helper needs the serial port to itself, so every action opens the
port, sends its bytes, drains the log and closes again.
"""
import subprocess
import sys
import time

import serial

PORT = "COM9"
BAUD = 115200
PREVIEW = "docs/previews"


def talk(data, seconds):
    device = None
    for _ in range(20):
        try:
            device = serial.Serial(port=None, baudrate=BAUD, timeout=0.2)
            device.dtr = device.rts = False
            device.port = PORT
            device.open()
            break
        except Exception:
            device = None
            time.sleep(0.4)
    if device is None:
        raise SystemExit("cannot open %s" % PORT)
    time.sleep(0.5)
    if data:
        device.write(data)
    raw = bytearray()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        try:
            chunk = device.read(max(1, device.in_waiting))
        except serial.SerialException:
            break
        if chunk:
            raw.extend(chunk)
    device.close()
    return bytes(raw).decode("utf-8", "replace")


def shot(name):
    subprocess.run([sys.executable, "tools/capture_ui.py", "--port", PORT,
                    "--output", "%s/%s.png" % (PREVIEW, name)], check=False)


def tap(x, y, hold=None):
    x, y = int(x), int(y)
    command = ("`%d,%dL\n" % (x, y)) if hold else ("`%d,%d\n" % (x, y))
    return talk(command.encode(), 2.0)


def show(log, keys):
    for line in log.splitlines():
        if any(k in line for k in keys):
            print(line)


def main():
    state = talk(b"q", 1.6)
    show(state, ("SCREEN state", "scope=", "SETTINGS"))
    if "SCREEN state=off" in state:
        print("wake")
        talk(b"~", 1.2)

    talk(b"s", 1.2)
    log = talk(b"j", 3.5)                 # album demo: one photo, controls up
    show(log, ("photo 480", "grid"))
    shot("scope-1-photo")

    log = tap(30, 50)                     # nine-cell button on the photo header
    show(log, ("grid", "thumb"))
    shot("scope-2-grid")

    log = tap(186, 32)                    # folder button in the grid header
    show(log, ("scope", "picker"))
    shot("scope-3-picker")
    print("stage 1 done")


if __name__ == "__main__":
    main()
