#!/usr/bin/env python3
"""Compose the Fuxi build's default db plus one exact EFI Authenticode digest."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
from uuid import NAMESPACE_URL, UUID, uuid5

PCD = "gMsCorePkgTokenSpaceGuid.PcdDefaultDb"
EFI_CERT_SHA256 = UUID("c1c41626-504c-4092-aca9-41f936934328")
HAKIOS_FUXI_OWNER = uuid5(NAMESPACE_URL, "https://github.com/oosexgang/hakios-xnu-kernel#fuxi")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def embedded_xnup(image):
    """Read the exact initialized bytes of the Fuxi loader's read-only section."""
    if len(image) < 64 or image[:2] != b"MZ":
        raise ValueError("missing PE DOS header")
    pe, = struct.unpack_from("<I", image, 0x3C)
    if pe < 64 or pe + 94 > len(image) or image[pe:pe + 6] != b"PE\0\0\x64\xaa":
        raise ValueError("expected an ARM64 PE image")
    count, = struct.unpack_from("<H", image, pe + 6)
    optional, = struct.unpack_from("<H", image, pe + 20)
    magic, subsystem = struct.unpack_from("<H66xH", image, pe + 24)
    first = pe + 24 + optional
    if (magic, subsystem) != (0x20B, 10) or optional < 70 or not 0 < count <= 96 or first + 40 * count > len(image):
        raise ValueError("expected an EFI PE32+ section table")
    payloads = []
    for index in range(count):
        entry = first + 40 * index
        if image[entry:entry + 8].rstrip(b"\0") != b".fxp":
            continue
        size, _, raw_size, raw = struct.unpack_from("<IIII", image, entry + 8)
        flags, = struct.unpack_from("<I", image, entry + 36)
        if (flags & 0xE0000040 != 0x40000040 or not 8 <= size <= min(raw_size, 63 << 20) or
                raw < first + 40 * count or raw + raw_size > len(image)):
            raise ValueError("Fuxi payload section is not initialized read-only PE data")
        data = image[raw:raw + size]
        if data[:4] != b"XNUP" or struct.unpack_from("<I", data, 4)[0] != size - 8:
            raise ValueError("malformed XNUP inside the EFI image")
        payloads.append(data)
    if len(payloads) != 1 or b"bytes embedded in the Fuxi EFI image" not in image:
        raise ValueError("expected one XNUP bound to the dedicated Fuxi loader")
    return payloads[0]


def read_default_db(path):
    matches = re.findall(rf"(?m)^[ \t]*{re.escape(PCD)}\|\{{([^{{}}\n]*)\}}[ \t]*$", path.read_text())
    if len(matches) != 1:
        raise ValueError("expected one literal PcdDefaultDb in the pinned board key include")
    tokens = [item.strip() for item in matches[0].strip().rstrip(",").split(",")]
    if any(not re.fullmatch(r"0x[0-9a-fA-F]{2}", item) for item in tokens):
        raise ValueError("invalid byte in the existing Secure Boot db")
    db = bytes(int(item, 16) for item in tokens)
    pos = 0
    while pos < len(db):
        if len(db) - pos < 28:
            raise ValueError("truncated EFI_SIGNATURE_LIST header")
        extent, header, signature = struct.unpack_from("<III", db, pos + 16)
        length = extent - 28 - header
        if not 28 <= extent <= len(db) - pos or signature <= 16 or length < signature or length % signature:
            raise ValueError("malformed EFI_SIGNATURE_LIST in the default db")
        pos += extent
    return db


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("keys", "loader", "report"):
        ap.add_argument("--" + name, type=Path, required=True)
    ap.add_argument("--pesign", default="pesign")
    args = ap.parse_args()
    image = args.loader.read_bytes()
    xnup = embedded_xnup(image)
    result = subprocess.check_output(
        [args.pesign, "--hash", "--digest_type=sha256", "--in", args.loader], text=True)
    match = re.fullmatch(r"([0-9a-f]{64})[ \t]+[^\r\n]+[\r\n]*", result)
    if not match:
        raise ValueError("pesign did not return a SHA-256 Authenticode digest")
    digest = bytes.fromhex(match[1])
    db = read_default_db(args.keys)
    entry = EFI_CERT_SHA256.bytes_le + struct.pack("<III", 76, 0, 48) + HAKIOS_FUXI_OWNER.bytes_le + digest
    if entry in db:
        raise ValueError("this EFI digest is already in the baseline db")
    merged = db + entry
    with args.report.open("x") as stream:
        json.dump({
            "format": "fuxi-authenticode-db-sha256-v1",
            "loader_sha256": sha(image), "xnup_sha256": sha(xnup),
            "authenticode_sha256": digest.hex(), "signature_owner": str(HAKIOS_FUXI_OWNER),
            "base_db_sha256": sha(db), "db_sha256": sha(merged), "base_db_bytes": len(db), "db_bytes": len(merged),
        }, stream, indent=2)
        stream.write("\n")
    # BaseTools' command-line parser needs H to evaluate a raw byte array.
    print(PCD + "=H{" + ",".join(f"0x{byte:02x}" for byte in merged) + "}")


if __name__ == "__main__":
    main()
