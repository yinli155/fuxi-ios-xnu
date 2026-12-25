"""Validate one raw Fuxi CDC capture and save the unmodified EFI/XNU log."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import zlib

HEADER = struct.Struct("<8s40sIIII")
MAGIC = b"FUXILOG1"
MAX_LOG = 4 << 20
RAM_REPLY = struct.Struct("<8sQ32s")
END_OF_LOG = b"\n== END OF LOG ==\n"
GOP_MARKER = b"\n== FUXI GOP PPM ==\n"
GOP_WIDTH, GOP_HEIGHT = 270, 600
PPM_HEADER = f"P6\n{GOP_WIDTH} {GOP_HEIGHT}\n255\n".encode()
MOTION_MARKER = b"\n== FUXI MOTION RWREC003 ==\n"
MOTION_HEADER = struct.Struct("<8sIIIIQ")
MOTION_WIDTH, MOTION_HEIGHT = 135, 300
MOTION_RECORD = MOTION_WIDTH * MOTION_HEIGHT * 3 + 8
LEGACY_MOTION_SECONDS = 7
MAX_MOTION_SECONDS = 10  # Maximum accepted by devices/fuxi/pack.py.


def frame_length(raw):
    """Bytes the first FUXILOG1 frame takes in raw, its short-packet pad included."""
    if len(raw) < HEADER.size:
        raise ValueError("Missing or incomplete Fuxi log header")
    end = HEADER.size + HEADER.unpack_from(raw)[2]
    return end + (1 if end % 64 == 0 else 0)


def read_frame(raw, tag, *, pattern=r"HKFUXI-[0-9a-f]{32}", limit=MAX_LOG):
    if not re.fullmatch(pattern, tag):
        raise ValueError("Invalid Fuxi image tag")
    wire_tag = tag.encode("ascii") + b"\0"
    if len(raw) < HEADER.size:
        raise ValueError("Missing or incomplete Fuxi log header")
    kind, captured_tag, count, crc, completed, reserved = HEADER.unpack_from(raw)
    if kind != MAGIC or captured_tag != wire_tag:
        raise ValueError("USB log does not match this image tag")
    if not 0 < count <= limit or reserved != 0 or completed not in (0, 1):
        raise ValueError("Invalid USB log header")
    end = HEADER.size + count
    trailer = b"\0" if end % 64 == 0 else b""
    if len(raw) != end + len(trailer) or raw[end:] != trailer:
        raise ValueError("Incomplete or extra USB log bytes")
    data = raw[HEADER.size:end]
    if zlib.crc32(data) != crc:
        raise ValueError("USB log CRC mismatch")
    return data, bool(completed)


def split_gop_sample(data):
    log, marker, ppm = data.partition(END_OF_LOG + GOP_MARKER)
    if not marker:
        return data, None
    if not ppm.startswith(PPM_HEADER) or len(ppm) != len(PPM_HEADER) + GOP_WIDTH * GOP_HEIGHT * 3:
        raise ValueError("Invalid Fuxi GOP image length or geometry")
    return log + END_OF_LOG, ppm


def recording_seconds(manifest, issued):
    if manifest["image_sha256"] != issued["image_sha256"]:
        raise ValueError("Fuxi manifest is not for this boot image")
    args = manifest["kernel_args"]
    if not isinstance(args, list) or any(not isinstance(arg, str) for arg in args):
        raise ValueError("Invalid Fuxi manifest kernel arguments")
    values = [arg.removeprefix("rec_secs=") for arg in args if arg.startswith("rec_secs=")]
    if not values:
        return 0
    if (len(values) != 1 or not re.fullmatch(r"[1-9][0-9]?", values[0]) or
            int(values[0]) > MAX_MOTION_SECONDS):
        raise ValueError("Invalid Fuxi manifest recording duration")
    return int(values[0])


def split_motion_sample(data, *, seconds=LEGACY_MOTION_SECONDS):
    _, marker, tail = data.partition(END_OF_LOG + GOP_MARKER)
    ppm_bytes = len(PPM_HEADER) + GOP_WIDTH * GOP_HEIGHT * 3
    if not marker or not tail[ppm_bytes:].startswith(MOTION_MARKER):
        return data, None, []
    motion = tail[ppm_bytes + len(MOTION_MARKER):]
    if len(motion) < MOTION_HEADER.size:
        raise ValueError("Incomplete Fuxi motion header")
    magic, width, height, count, oldest, began = MOTION_HEADER.unpack_from(motion)
    if (magic != b"RWREC003" or (width, height) != (MOTION_WIDTH, MOTION_HEIGHT) or count < 2 or
            oldest != 0 or began == 0 or len(motion) != MOTION_HEADER.size + count * MOTION_RECORD):
        raise ValueError("Invalid Fuxi motion recording geometry or length")
    times = [struct.unpack_from("<Q", motion, MOTION_HEADER.size + i * MOTION_RECORD)[0] for i in range(count)]
    if (not 0 < seconds <= MAX_MOTION_SECONDS or times[-1] > seconds * 1_000_000_000 or
            any(b <= a for a, b in zip(times, times[1:]))):
        raise ValueError("Invalid Fuxi motion recording timestamps")
    return data[:-(len(MOTION_MARKER) + len(motion))], motion, [began + time for time in times]


def rgb_png(pixels, width, height):
    def chunk(kind, payload):
        body = kind + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body))

    stride = width * 3
    rows = b"".join(b"\x00" + pixels[i:i + stride] for i in range(0, len(pixels), stride))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


def gop_png(ppm):
    return rgb_png(ppm[len(PPM_HEADER):], GOP_WIDTH, GOP_HEIGHT)


def verify_usb_root(directory, root):
    size = root["bytes"]
    sha = bytes.fromhex(root["sha256"])
    if not 0 < size <= 4 << 30 or size % 4096 or len(sha) != 32:
        raise ValueError("Invalid USB root declared by the run")
    for label, magic in (("ready", b"FXRAMRD1"), ("result", b"FXRAMOK1")):
        with (directory / f"ram-{label}.bin").open("rb") as stream:
            actual = stream.read(RAM_REPLY.size + 1)
        if actual != RAM_REPLY.pack(magic, size, sha):
            raise ValueError(f"USB root {label} did not match the run")


def describe(data, completed, version, root=None, *, smp_probe=False, smp_cores=2):
    loader, sep, kernel = data.partition(b"\n== KERNEL LOG ==\n")
    hello = b"\nHello from user space on Darwin!\n"
    pid = b"\nI am process 1, uid 0, console fd 0.\n"
    kernel_version = b"\nkernel.ver=" + version.encode("ascii") + b"\n"
    loaded = b"\nplatform fuxi\n" in loader and b"\n   " + kernel_version[1:] in loader
    returned = re.search(rb"(?m)^kernel returned: log at [0-9a-f]+, ([0-9]+) bytes$", loader)
    if sep and kernel.endswith(END_OF_LOG):
        kernel = kernel.removesuffix(END_OF_LOG)
    else:
        kernel = b""
    valid_return = bool(completed and loaded and returned and kernel and int(returned[1]) == len(kernel))
    valid_hello = valid_return and hello in kernel and pid in kernel and kernel_version in kernel
    valid_darwin = False
    if root:
        planned = re.search(rb"(?m)^fuxi: verified USB root \((\d+) bytes at ([0-9a-f]+)\)$", loader)
        booted = re.search(rb"(?m)^resident image at pa ([0-9a-f]+) size ([0-9a-f]+): "
                           rb"it is the root \(md0\), the payload ramdisk is md1$", loader)
        valid_root = (valid_return and bool(planned and booted and int(planned[1]) == root["bytes"] and
                      planned[2] == booted[1] and int(booted[2], 16) == (root["bytes"] + 16383) & ~16383 and
                      0x8c0000000 <= int(planned[2], 16) < int(planned[2], 16) + int(booted[2], 16) <= 0xa00000000))
        if root["mode"] == "apfs-probe":
            valid_hello = bool(valid_root and hello in kernel and kernel_version in kernel and
                               re.search(rb"\nI am process 1, uid 0, console fd \d+\.\n", kernel) and
                               b'apfs: volume 0 "FuxiSystemFixture"' in kernel and
                               b'apfs: volume 0 "FuxiRamFixture"' in kernel)
        elif root["mode"] == "darwin":
            valid_hello = False
            valid_darwin = bool(valid_root and b'apfs: volume 0 "System"' in kernel and
                                b'apfs: volume 0 "redwood"' in kernel and b"exec /sbin/launchd.darwin" in kernel and
                                re.search(rb"Hello from a dynamically linked program! pid \d+, 4 argument", kernel) and
                                b"argv[3] = launchd" in kernel and b"--- loader_return_after expired ---" in kernel)
        else:
            raise ValueError("Unknown USB root mode")
    result = {"xnu_hello_verified": valid_hello, "xnu_launchd_verified": valid_darwin,
              "runtime_verified": valid_hello or valid_darwin, "loader_completed": completed,
              "kernel_bytes": len(kernel), "log_bytes": len(data), "log_sha256": hashlib.sha256(data).hexdigest()}
    if smp_probe:
        if smp_cores not in (2, 8):
            raise ValueError("Unsupported SMP core count")
        count = str(smp_cores).encode()
        joined = (b"GenericARMPE: " + count + b" of " + count + b" processors are running\n" in kernel or
                  b"GenericARMPE: the slower cores started too: " + count + b" processors running\n" in kernel)
        affinity = all(f"\nfuxi: secondary MPIDR {i << 8:x} {when} XNU: PSCI affinity 1\n".encode() in loader
                       for i in range(1, smp_cores) for when in ("before", "after"))
        registered = all(f"GenericARMCPU: cpu {i} (phys id 0x{i << 8:x}) registered\n".encode() in kernel and
                         f"cpu {i}'s redistributor".encode() in kernel for i in range(1, smp_cores))
        valid_smp = bool(result["runtime_verified"] and joined and affinity and registered and
                         not re.search(rb"(?m)^panic\(cpu \d+ caller ", kernel) and
                         b"--- loader_return_after expired ---" in kernel)
        result.update(xnu_smp_verified=valid_smp, runtime_verified=valid_smp)
        if smp_cores == 8:
            result["xnu_cores_verified"] = smp_cores if valid_smp else 0
            window = re.search(rb"(?m)^phys window ([0-9a-f]+) size ([0-9a-f]+), claim status 0$", loader)
            requested = re.search(rb"(?m)^largest free block ([0-9a-f]+) size ([0-9a-f]+)$", loader)
            if window and requested and window[1] == requested[1]:
                limit = 0x224000000
                claimed = int(window[2], 16)
                if claimed <= min(int(requested[2], 16), limit) and claimed >= (6 << 30):
                    result["efi_max_contiguous_bytes"] = claimed
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", type=Path, required=True)
    parser.add_argument("--trace", type=Path, required=True)
    parser.add_argument("--recovery", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, help="Use the recording duration of this boot's image")
    parser.add_argument("--version", required=True)
    args = parser.parse_args()
    try:
        issued = json.loads(args.trace.read_text(encoding="utf-8"))
        recovered = json.loads(args.recovery.read_text(encoding="utf-8"))
        tag = issued["usb_log_tag"]
        if not all(issued[key] == recovered[key] for key in ("run_nonce", "image_sha256", "device_binding_sha256")):
            raise ValueError("USB attempt and recovery records do not match")
        if not (recovered["android_returned"] and recovered["boot_id_changed"] and
                recovered["all_partitions_unchanged"] and recovered["partitions_checked"] == 12 and
                not recovered["restore_required"]):
            raise ValueError("Original Android has not been verified")
        with args.capture.open("rb") as stream:
            raw = stream.read(MAX_LOG + HEADER.size + 2)
        first = frame_length(raw)
        data, completed = read_frame(raw[:first], tag)
        seconds = (recording_seconds(json.loads(args.manifest.read_text(encoding="utf-8")), issued)
                   if args.manifest else LEGACY_MOTION_SECONDS)
        data, motion, times = split_motion_sample(data, seconds=seconds)
        data, ppm = split_gop_sample(data)
        if ppm is not None:
            loader = data.split(b"\n== KERNEL LOG ==\n", 1)[0]
            changed = re.search(rb"(?m)^fuxi: GOP sample changed (\d+) of 162000 pixels$", loader)
            if not changed or int(changed[1]) > GOP_WIDTH * GOP_HEIGHT:
                raise ValueError("Missing or invalid Fuxi GOP sample provenance")
        root = issued.get("usb_root")
        if root:
            verify_usb_root(args.capture.parent, root)
        result = describe(data, completed, args.version, root, smp_probe=issued.get("smp_probe", False),
                          smp_cores=issued.get("smp_cores", 2))
        if root:
            result.update(usb_root_verified=True, usb_root=root)
    except (KeyError, ValueError, OSError) as exc:
        parser.exit(1, f"{exc}\n")
    with (args.trace.parent / "xnu-return.log").open("xb") as output:
        output.write(data)
    if ppm is not None:
        png = gop_png(ppm)
        with (args.trace.parent / "framebuffer.png").open("xb") as output:
            output.write(png)
        result["framebuffer_snapshot"] = {
            "width": GOP_WIDTH, "height": GOP_HEIGHT, "changed_pixels": int(changed[1]),
            "png_sha256": hashlib.sha256(png).hexdigest(),
        }
    if motion is not None:
        with (args.trace.parent / "scroll-motion.raw").open("xb") as output:
            output.write(motion)
        frames = args.trace.parent / "scroll-motion"
        frames.mkdir()
        for i, when in enumerate(times):
            start = MOTION_HEADER.size + i * MOTION_RECORD + 8
            pixels = motion[start:start + MOTION_RECORD - 8]
            with (frames / f"{i:02d}-{when // 1000}us.png").open("xb") as output:
                output.write(rgb_png(pixels, MOTION_WIDTH, MOTION_HEIGHT))
        result["scroll_motion"] = {"width": MOTION_WIDTH, "height": MOTION_HEIGHT, "source": "IOSurface",
                                   "timestamps_ns": times, "sha256": hashlib.sha256(motion).hexdigest(),
                                   "configured_seconds": seconds}
    result.update(usb_log_tag=tag, run_nonce=issued["run_nonce"], image_sha256=issued["image_sha256"],
                  device_binding_sha256=issued["device_binding_sha256"], android_recovery_verified=True)
    with (args.trace.parent / "runtime.json").open("x", encoding="ascii") as output:
        json.dump(result, output, indent=2)
        output.write("\n")
    print(json.dumps(result))
    return 0 if result["runtime_verified"] else 2


if __name__ == "__main__":
    raise SystemExit(main())
