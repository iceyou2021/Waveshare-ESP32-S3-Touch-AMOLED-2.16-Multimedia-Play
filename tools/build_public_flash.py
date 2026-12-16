"""Build a public 16 MiB image from build outputs only.

No device dump is read. Unused flash, including NVS, remains erased.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct

parser = argparse.ArgumentParser()
parser.add_argument("--build", type=Path, required=True)
parser.add_argument("--release", type=Path, required=True)
parser.add_argument("--date", required=True)
args = parser.parse_args()
args.release.mkdir(parents=True, exist_ok=True)

files = {
    "bootloader.bin": (0x0, args.build / "bootloader/bootloader.bin"),
    "partition-table.bin": (0x8000, args.build / "partition_table/partition-table.bin"),
    "ota_data_initial.bin": (0xf000, args.build / "ota_data_initial.bin"),
    "amoled_media.bin": (0x20000, args.build / "amoled_media.bin"),
}
parts = files["partition-table.bin"][1].read_bytes()
entries = {}
for pos in range(0, len(parts) - 31, 32):
    magic, typ, sub, offset, size, name, flags = struct.unpack_from("<HBBII16sI", parts, pos)
    if magic == 0x50aa:
        entries[name.split(b"\0")[0].decode()] = (offset, size)
if entries.get("nvs") != (0x9000, 0x6000) or entries.get("ota_0") != (0x20000, 0xfe0000):
    raise SystemExit("Unexpected partition layout")

image = bytearray(b"\xff" * 0x1000000)
manifest_files = {}
end = 0
for name, (offset, path) in files.items():
    data = path.read_bytes()
    if offset < end or offset + len(data) > len(image):
        raise SystemExit("Overlapping or oversized image")
    if name == "amoled_media.bin" and len(data) > 0xfe0000:
        raise SystemExit("Application exceeds partition")
    if offset < 0xf000 and offset + len(data) > 0x9000:
        raise SystemExit("Image overlaps NVS")
    image[offset:offset + len(data)] = data
    end = offset + len(data)
    target = args.release / name
    if path.resolve() != target.resolve():
        shutil.copyfile(path, target)
    manifest_files[name] = {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}

assert image[0x9000:0xf000] == b"\xff" * 0x6000
filename = f"full-flash-16MB-0.9.22-{args.date}-nvs-erased.bin"
(args.release / filename).write_bytes(image)
manifest = {
    "version": "0.9.22",
    "board": "Waveshare ESP32-S3-Touch-AMOLED-2.16",
    "flash_size": "16MB",
    "app_offset": "0x20000",
    "built_from": "ESP-IDF 6.0.2 build outputs",
    "firmware": manifest_files,
    "full_flash_nvs_erased": {
        "filename": filename, "size": len(image),
        "sha256": hashlib.sha256(image).hexdigest(),
        "nvs_offset": "0x9000", "nvs_size": "0x6000", "nvs_erased_value": "0xFF",
        "app_offset": "0x20000", "app_size": manifest_files["amoled_media.bin"]["size"],
        "app_sha256": manifest_files["amoled_media.bin"]["sha256"],
    },
}
(args.release / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
print(filename, manifest["full_flash_nvs_erased"]["sha256"])
