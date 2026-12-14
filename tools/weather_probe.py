"""Open the weather page and print what the fetch did.

Kept as a probe because the weather path is the one part of the firmware that
depends on an outside service: the log tells whether the request, the parse and
the cache hand-off all happened.
"""
import time

import serial

PORT = "COM9"


def open_port():
    for _ in range(20):
        try:
            device = serial.Serial(port=None, baudrate=115200, timeout=0.2)
            device.dtr = device.rts = False
            device.port = PORT
            device.open()
            time.sleep(0.4)
            return device
        except Exception:
            time.sleep(0.4)
    raise SystemExit("cannot open %s" % PORT)


def drain(device, seconds):
    raw = bytearray()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            raw.extend(chunk)
    return raw.decode("utf-8", "replace")


def main():
    device = open_port()
    state = drain(device, 0.1)
    device.write(b"q")
    state = drain(device, 1.6)
    if "SCREEN state=off" in state:
        device.write(b"~")
        drain(device, 1.8)
    device.write(b"s")
    drain(device, 2.5)
    device.write(chr(96).encode() + b"240,438\n")
    log = drain(device, 20.0)
    for line in log.splitlines():
        if any(k in line for k in ("weather", "Wi-Fi", "wifi:", "tls", "assistant_wifi")):
            print(line[:160])
    device.close()


if __name__ == "__main__":
    main()
