"""Independently inspect a packed Fuxi image and recover its FAT volume for testing."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tomllib
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "hakios-xnu-kernel/devices/fuxi"))
from trust import embedded_xnup


def require(condition, message):
    if not condition:
        raise SystemExit(message)


def check_hash(data, key, report):
    require(hashlib.sha256(data).hexdigest() == report[key], f"{key} mismatch")


ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("image", type=Path)
ap.add_argument("--fat", required=True, type=Path)
ap.add_argument("--usb-root", type=Path, help="independently verify the out-of-band APFS file")
ap.add_argument("--pesign", help="Independently confirm the PE Authenticode hash in a trusted manifest")
args = ap.parse_args()
report = json.loads(args.image.with_suffix(".json").read_text())
image = args.image.read_bytes()
check_hash(image, "image_sha256", report)
require(len(image) == report["image_bytes"] and image[:8] == b"ANDROID!", "bad Android image")
size, addr, rdsize, _, second, _, tags, page, version, _ = struct.unpack_from("<10I", image, 8)
require((addr, rdsize, second, tags, page, version) == (0x8000, 5, 0, 0x1E00000, 4096, 0),
        "wrong v0 boot header")

arm = image[page:page + size]
check_hash(arm, "kernel_sha256", report)
inflater = zlib.decompressobj(31)
raw = inflater.decompress(arm, 70 * (1 << 20))
require(inflater.eof and raw[0x38:0x3C] == b"ARM\x64", "wrong ARM64 Image")
require(struct.unpack_from("<QQ", raw, 8) == (0, len(raw)), "wrong Image offset or size")
dtb = inflater.unused_data
require(dtb[:4] == b"\xd0\x0d\xfe\xed", "missing Fuxi selection DTB")
check_hash(dtb, "dtb_sha256", report)
check_hash(raw[512:512 + 0x300000], "fd_sha256", report)
fat = raw[512 + 0x300000:]
require(len(fat) == report["payload_bytes"] and fat[510:512] == b"\x55\xaa", "bad FAT image")
check_hash(fat, "fat_sha256", report)
with args.fat.open("xb") as stream:
    stream.write(fat)


def read_fat(path):
    return subprocess.check_output(["mcopy", "-i", args.fat, "::/" + path, "-"])


loader = read_fat("EFI/BOOT/BOOTAA64.EFI")
check_hash(loader, "loader_sha256", report)
menu = tomllib.loads(read_fat("EFI/UniXNU/unixnu.toml").decode("ascii"))
require(menu["boot"]["default"] == "hakios" and menu["entry"][0]["type"] == "efi"
        and menu["entry"][0]["path"] == "/EFI/BOOT/BOOTAA64.EFI", "bad EFI menu entry")
if report.get("xnup_source") == "embedded-efi":
    xnup = embedded_xnup(loader)
    trust = report["boot_efi_trust"]
    require(trust["format"] == "fuxi-authenticode-db-sha256-v1" and
            all(trust[key] == report[key] for key in ("fd_sha256", "loader_sha256", "xnup_sha256")),
            "trust report does not bind this firmware and embedded XNUP")
    command = ["mcopy", "-i", args.fat, "::/EFI/hakios/payload.bin", "-"]
    require(subprocess.run(command, capture_output=True).returncode != 0, "unexpected second XNUP on the FAT")
    if args.pesign:
        # pesign expects a seekable PE file. Evidence stays beside the extracted FAT.
        path = args.fat.with_suffix(".verified.efi")
        with path.open("xb") as stream:
            stream.write(loader)
        result = subprocess.check_output([args.pesign, "--hash", "--digest_type=sha256", "--in", path], text=True)
        require(result.split()[0] == trust["authenticode_sha256"], "trusted Authenticode digest mismatch")
else:
    xnup = read_fat("EFI/hakios/payload.bin")
check_hash(xnup, "xnup_sha256", report)
require(xnup[:4] == b"XNUP" and struct.unpack_from("<I", xnup, 4)[0] == len(xnup) - 8, "bad XNUP")

entries = {}
at = 8
while at + 24 <= len(xnup):
    name, n, _ = struct.unpack_from("<16sII", xnup, at)
    key = name.rstrip(b"\0").decode("ascii")
    if not key:
        require(n == 0 and at + 24 == len(xnup), "bad XNUP terminator")
        break
    require(n <= len(xnup) - at - 24 and key not in entries, "bad XNUP entry")
    entries[key] = xnup[at + 24:at + 24 + n]
    at += 24 + ((n + 15) & ~15)
else:
    raise SystemExit("XNUP has no terminator")

root = report.get("usb_root")
expected_entries = {"kernel", "ramdisk", "cmdline", "kernel.ver"} | ({"usb.root"} if root else set())
require(set(entries) == expected_entries, "unexpected payload entries")
check_hash(entries["kernel"], "xnu_sha256", report)
require(bool(root) == bool(args.usb_root), "missing or unexpected detached APFS")
if root:
    require(report["xnup_source"] == "embedded-efi" and len(entries["usb.root"]) == 40, "unsigned USB root descriptor")
    if "source_revision" in root:
        source = root["source_revision"]
        require(isinstance(source, str) and re.fullmatch(r"r[0-9]{2,3}", source) and
                args.usb_root.resolve() == args.image.resolve().parent / f"fuxi-resident-{source}.apfs",
                "the detached APFS path does not match its recorded source revision")
    length, digest = struct.unpack("<Q32s", entries["usb.root"])
    with args.usb_root.open("rb") as stream:
        disk_digest = hashlib.file_digest(stream, "sha256").digest()
    require(0 < length <= 4 << 30 and length % 4096 == 0 and
            args.usb_root.stat().st_size == root["bytes"] == length and disk_digest == digest and
            digest.hex() == root["sha256"], "detached APFS does not match authenticated descriptor")
    check_hash(entries["ramdisk"], "ramdisk_sha256", report)
    require(entries["ramdisk"][32:36] == b"NXSB", "bad APFS bootstrap")
else:
    check_hash(entries["ramdisk"], "hello_sha256", report)
require(entries["cmdline"] == " ".join(report["kernel_args"]).encode("ascii") + b"\0", "unexpected boot arguments")
require(bool(report.get("gop_snapshot")) == ("fuxi_gop=1" in report["kernel_args"]),
        "GOP snapshot flag does not match the payload")
touch_args = {"fuxi_touch=1", "fuxi_touch=2"} & set(report["kernel_args"])
touch_expected = ({"fuxi_touch=2"} if report.get("touch_input") else
                  {"fuxi_touch=1"} if report.get("touch_probe") else set())
require(touch_args == touch_expected and bool(report.get("touch_probe")) == bool(touch_args),
        "touch probe flag does not match the payload")
require(entries["kernel.ver"] == report["kernel_version"].encode("ascii") + b"\0", "wrong kernel version")
print("verified: Android v0, ARM64 Image, fuxi DTB, firmware, FAT, EFI menu, XNUP, XNU and "
      + ("bound USB and bootstrap APFS containers" if root else "hello"))
print(f"image bytes: {len(image)}, SHA-256: {report['image_sha256']}")
