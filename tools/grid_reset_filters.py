"""Put both grids back to `全部文件` after a probe run.

The filter lives in RAM only, so this is just tidiness - but leaving a probe's
folder behind makes the next manual look confusing.
"""

import time

import serial

PORT = "COM9"
BAUD = 115200


def connect():
    device = serial.Serial(port=None, baudrate=BAUD, timeout=0.2)
    device.dtr = device.rts = False
    device.port = PORT
    device.open()
    time.sleep(0.5)
    device.reset_input_buffer()
    return device


def drain(device, seconds):
    raw = bytearray()
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        chunk = device.read(max(1, device.in_waiting))
        if chunk:
            raw.extend(chunk)
    return raw.decode("utf-8", "replace")


def tap(device, x, y, wait=1.0):
    device.write(("`%d,%d\n" % (x, y)).encode())
    time.sleep(0.5)
    return drain(device, wait)


def key(device, data, wait=1.6):
    device.write(data.encode())
    return drain(device, wait)


def report(log):
    for line in log.splitlines():
        if "grid folder =" in line or "grid folder menu" in line:
            print(line.strip())


def main():
    device = connect()
    try:
        key(device, "s", 1.8)
        key(device, "j", 2.4)
        tap(device, 240, 240)
        tap(device, 240, 31)
        tap(device, 212, 29)
        report(tap(device, 240, 118))    # 全部文件
        tap(device, 36, 32)

        key(device, "s", 1.8)
        key(device, "v", 1.2)
        tap(device, 240, 31, 0.6)
        tap(device, 240, 31)
        tap(device, 212, 29)
        report(tap(device, 240, 118))    # 全部文件

        key(device, "s", 1.8)
    finally:
        device.close()


if __name__ == "__main__":
    main()
