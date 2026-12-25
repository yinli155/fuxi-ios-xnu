#!/usr/bin/env python3
"""Pack the open HakiOS smoke test into a Xiaomi 13 RAM-only boot image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

from trust import embedded_xnup

ROOT = Path(__file__).resolve().parents[2]
MIB = 1 << 20

MENU = """version = 1

[boot]
timeout = 3
default = "hakios"

[kits]
autoload = false

[[entry]]
id = "hakios"
title = "HakiOS fuxi (RAM)"
type = "efi"
path = "/EFI/BOOT/BOOTAA64.EFI"
"""


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(*args):
    return subprocess.check_output(args).decode("utf-8").strip()


def efi_app(path):
    image = path.read_bytes()
    if len(image) < 64 or image[:2] != b"MZ":
        return False
    pe, = struct.unpack_from("<I", image, 0x3C)
    return (pe + 94 <= len(image) and image[pe:pe + 6] == b"PE\0\0\x64\xaa"
            and struct.unpack_from("<H", image, pe + 24)[0] == 0x20B
            and struct.unpack_from("<H", image, pe + 92)[0] == 10
            and b"fuxi: firmware did not provide" in image)


def build(args, tmp):
    sys.path.insert(0, str(args.unixnu.resolve() / "scripts"))
    from unixnu import bootimg

    dtb = args.uefi / "Platforms/Xiaomi/fuxiPkg/FdtBlob/sm8550-xiaomi-fuxi.dtb"
    model = run("fdtget", dtb, "/", "model")
    board = run("fdtget", "-t", "x", dtb, "/", "qcom,board-id").split()
    soc = run("fdtget", "-t", "x", dtb, "/", "qcom,msm-id").split()
    if not model.endswith("8550 fuxi") or board != ["10008", "0"] or soc[:1] != ["207"]:
        raise ValueError(f"wrong fuxi selection DTB: {model!r}, board-id={board!r}, msm-id={soc!r}")
    if not efi_app(args.loader):
        raise ValueError("expected the AArch64 EFI application from make loader-open DEVICE=fuxi")
    if args.firmware.stat().st_size != 3 * MIB:
        raise ValueError("expected a 3 MiB fuxi firmware volume")
    with args.firmware.open("rb") as stream:
        stream.seek(0x28)
        if stream.read(4) != b"_FVH":
            raise ValueError("missing PI firmware volume signature")
    with args.kernel.open("rb") as stream:
        if stream.read(8) != b"\xcf\xfa\xed\xfe\x0c\x00\x00\x01":
            raise ValueError("expected a little-endian ARM64 Mach-O kernel")
    bootstrap = args.hello or args.ramdisk
    kernel_args = ["cpus=8" if args.all_cores else "cpus=2" if args.smp_probe else "cpus=1"]
    if args.smp_probe and args.hello:
        kernel_args += ["hello_wait=30", "loader_return_after=8"]
    payload_opts = []
    root = None
    with bootstrap.open("rb") as stream:
        if args.hello:
            if stream.read(8) != b"\xcf\xfa\xed\xfe\x0c\x00\x00\x01":
                raise ValueError("expected the open ARM64 hello executable")
        else:
            stream.seek(32)
            if stream.read(4) != b"NXSB":
                raise ValueError("expected the small APFS bootstrap container")
    if args.usb_root:
        kernel_args += ["rd=md0"]
        if args.gop_snapshot:
            kernel_args += ["fuxi_gop=1"]
        if args.root_mode == "darwin":
            kernel_args += [f"loader_return_after={args.return_after or 60}", f"epoch={args.epoch}"]
            if os.environ.get("FUXI_SYSTRACE") == "1":
                kernel_args += ["systrace=1"]
        else:
            kernel_args += ["systrace=1"]
        payload_opts = ["--usb-root", args.usb_root]
        root = dict(bytes=args.usb_root.stat().st_size, sha256=sha(args.usb_root), mode=args.root_mode)
        if args.usb_root_source_revision is not None:
            root["source_revision"] = args.usb_root_source_revision
    if args.touch_probe:
        kernel_args += ["fuxi_touch=1"]
    if args.touch_input:
        kernel_args += ["fuxi_touch=2"]
    if args.fb_sample:
        kernel_args += ["fuxi_fb_sample=1"]
    if args.gpu_probe:
        kernel_args += ["fuxi_gpu_probe=1"]
    if args.ufs_probe:
        kernel_args += [f"fuxi_ufs_probe={args.ufs_probe}"]
    if args.fuxi_ufs:
        kernel_args += [f"fuxi_ufs={args.fuxi_ufs}"]
    if args.ufs_write:
        if not args.fuxi_ufs:
            raise ValueError("--ufs-write requires --fuxi-ufs 1")
        kernel_args += ["ufs_write=1"]
    if args.var_hfs:
        kernel_args += [f"var_hfs={args.var_hfs}"]
    if args.wifi_probe:
        kernel_args += [f"fuxi_wifi_probe={args.wifi_probe}"]
    if args.wifi_power:
        kernel_args += ["fuxi_wifi_power=1"]
    if args.pcie:
        kernel_args += [f"fuxi_pcie={args.pcie}"]
    if args.buttons:
        kernel_args += ["buttons=1"]
    if args.pmic:
        kernel_args += ["pmic=1"]
        if args.pmic == 2:
            kernel_args += ["pmic_list=0"]
    if args.adsp:
        kernel_args += ["adsp=1"]
    if args.modem:
        kernel_args += ["modem=1"]
    if args.cam:
        kernel_args += [f"cam={args.cam}"]
    if args.torch is not None:
        kernel_args += [f"torch={args.torch}"]
    if args.haptic is not None:
        kernel_args += [f"haptic={args.haptic}"]
    if args.vdec is not None:
        kernel_args += [f"fuxi_vdec={args.vdec}"]
    if args.fuxi_dpu_direct:
        kernel_args += ["fuxi_dpu_direct=1"]
    if args.fuxi_dpu_dual:
        kernel_args += ["fuxi_dpu_dual=1"]
    if args.battmgr is not None:
        kernel_args += [f"battmgr={args.battmgr}"]
    if args.fuxi_audio is not None:
        kernel_args += [f"fuxi_audio={args.fuxi_audio}"]
    if args.fuxi_gpu:
        kernel_args += [f"fuxi_gpu={args.fuxi_gpu}"]
    if args.fuxi_gpu_speed:
        kernel_args += [f"fuxi_gpu_speed={args.fuxi_gpu_speed}"]
    if args.fuxi_gpu_nozap:
        kernel_args += ["fuxi_gpu_nozap=1"]
    if args.gpu_log:
        kernel_args += ["gpu_log=1"]
    if args.frame_timing:
        kernel_args += ["touch_lat=1"]
    if args.ca_vbl:
        kernel_args += ["ca_vbl=1"]
    if args.panel_probe:
        kernel_args += ["fuxi_panel_probe=1"]
    if args.panel_beam:
        kernel_args += ["fuxi_panel_beam=1"]
    if args.panel_120:
        kernel_args += ["fuxi_panel_hz=120"]
    if args.scroll_trace:
        kernel_args += ["fuxi_scroll_trace=1"]
    if args.misr_reference:
        kernel_args += ["fuxi_misr_ref=1"]
    if args.link_status:
        kernel_args += ["fuxi_link_status=1"]
    if args.scroll_record_start is not None:
        kernel_args += [f"rec_secs={args.scroll_record_seconds}", f"rec_start={args.scroll_record_start}",
                        "rec_mb=32", "rec_step=8", "rec_ring=1"]
    if args.upstream_trace:
        kernel_args += ["fuxi_upstream_trace=1"]
    if args.net_names:
        kernel_args += ["net_names=1"]
    if args.gl_sysmem:
        flags = ["sysmem"]
        if args.gl_no_ubwc:
            flags.append("noubwc")
        if args.gl_flush:
            flags.append("flush")
        kernel_args += [f"glenv=FD_MESA_DEBUG={','.join(flags)}"]
    if args.gl_no_fetch:
        kernel_args += ["glfetch=0"]
    if args.gl_copy:
        kernel_args += ["glcopy=1"]
    if args.gl_wait:
        kernel_args += ["glwait=1"]
    if args.gl_prof:
        kernel_args += [f"glprof={args.gl_prof}"]
    if args.fb_no_filter:
        kernel_args += ["fb_filter=0"]
    if args.fb_queue is not None:
        kernel_args += [f"fb_queue={args.fb_queue}"]
    if args.fb_native:
        kernel_args += ["fbwidth=0", "fbheight=0"]
    if args.metal_app:
        kernel_args += ["metal=1", "metal_m2v=1", "metal_app=1"]
    if args.msgbuf_bytes:
        kernel_args += [f"msgbuf={args.msgbuf_bytes}"]
    if any(a.startswith("ufs_write") for a in kernel_args) and not args.fuxi_ufs:
        raise ValueError("ufs_write requires native --fuxi-ufs")

    payload = tmp / "payload.bin"
    run(sys.executable, ROOT / "xnuloader/mkpayload.py", "-o", payload,
        f"kernel={args.kernel}", f"ramdisk={bootstrap}",
        "--cmdline", " ".join(kernel_args), "--kernel-version", args.kernel_version, *payload_opts)
    if payload.stat().st_size > 63 * MIB:
        raise ValueError("XNUP does not fit the loader's payload window")

    trust = None
    if args.trust:
        trust = json.loads(args.trust.read_text(encoding="utf-8"))
        if (trust["format"] != "fuxi-authenticode-db-sha256-v1" or
                trust["loader_sha256"] != sha(args.loader) or trust["fd_sha256"] != sha(args.firmware) or
                trust["xnup_sha256"] != sha(payload) or embedded_xnup(args.loader.read_bytes()) != payload.read_bytes() or
                len(bytes.fromhex(trust["authenticode_sha256"])) != 32):
            raise ValueError("this firmware, trusted EFI and generated XNUP are not the same build")

    # A bare FAT volume is published read-only by FuxiBootMemoryDxe.
    menu = tmp / "unixnu.toml"
    menu.write_text(MENU, encoding="ascii")
    fat = tmp / "fuxi-fat.img"
    sectors = max(131072, (payload.stat().st_size + 8 * MIB + 511) // 512)
    with fat.open("wb") as stream:
        stream.truncate(sectors * 512)
    run("mformat", "-i", fat, "-F", "-T", str(sectors), "-c", "1", "-v", "HAKIOS", "::")
    directories = ["EFI", "EFI/BOOT", "EFI/UniXNU"]
    contents = [(args.loader, "EFI/BOOT/BOOTAA64.EFI"), (menu, "EFI/UniXNU/unixnu.toml")]
    if trust is None:
        directories.append("EFI/hakios")
        contents.append((payload, "EFI/hakios/payload.bin"))
    for directory in directories:
        run("mmd", "-i", fat, "::/" + directory)
    for source, dest in contents:
        run("mcopy", "-i", fat, source, "::/" + dest)
        extracted = tmp / ("check-" + Path(dest).name)
        run("mcopy", "-i", fat, "::/" + dest, extracted)
        if sha(source) != sha(extracted):
            raise ValueError(f"FAT round-trip failed for {dest}")

    ctx = SimpleNamespace(board={
        "firmware": {"config": "fuxi"},
        "bootimg": {"payload": "image", "image": {
            "header_version": 0, "base": 0, "kernel_offset": 0x8000,
            "tags_offset": 0x1E00000, "pagesize": 4096, "text_offset": 0,
        }},
    })
    boot = bootimg.build(ctx, args.uefi, args.firmware, dtb, fat, tmp / args.output.name)
    report = json.loads((tmp / "boot.json").read_text())
    if report["shim_bytes"] != 512:
        raise ValueError("fuxi SEC requires a 512-byte BootShim before the firmware and FAT")
    report.update(loader_sha256=sha(args.loader), xnu_sha256=sha(args.kernel),
                  xnup_sha256=sha(payload),
                  fat_sha256=sha(fat), kernel_version=args.kernel_version,
                  board="fuxi", kernel_args=kernel_args, hardware_tested=False,
                  xnup_source="embedded-efi" if trust else "external-file",
                  boot_efi_trust=trust)
    if root:
        report.update(usb_root=root, ramdisk_sha256=sha(bootstrap))
    else:
        report["hello_sha256"] = sha(bootstrap)
    if args.smp_probe:
        report["smp_probe"] = True
    if args.all_cores:
        report["smp_cores"] = 8
    if args.ddr12:
        report["fuxi_ddr12"] = True
    if args.gop_snapshot:
        report["gop_snapshot"] = True
    if args.touch_probe or args.touch_input:
        report["touch_probe"] = True
    if args.touch_input:
        report["touch_input"] = True
    if args.fuxi_gpu:
        report["fuxi_gpu"] = args.fuxi_gpu
    shutil.copyfile(boot, args.output)
    if sha(args.output) != report["image_sha256"]:
        raise ValueError("the packed image changed while copying it to the artifact directory")
    args.output.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n", encoding="ascii")
    print(f"{args.output}: verified components; SHA-256 {report['image_sha256']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("uefi", "unixnu", "firmware", "loader", "kernel", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    bootstrap = parser.add_mutually_exclusive_group(required=True)
    bootstrap.add_argument("--hello", type=Path)
    bootstrap.add_argument("--ramdisk", type=Path, help="small APFS bootstrap for a USB root")
    parser.add_argument("--usb-root", type=Path)
    parser.add_argument("--usb-root-source-revision", help="reuse the resident APFS artifact from revision rNN")
    parser.add_argument("--root-mode", choices=("apfs-probe", "darwin"))
    parser.add_argument("--epoch", type=int)
    parser.add_argument("--return-after", type=int, help="Darwin run time in seconds before returning to EFI")
    parser.add_argument("--smp-probe", action="store_true", help="boot two Fuxi CPUs with a timed return to EFI")
    parser.add_argument("--gop-snapshot", action="store_true", help="include the GOP sample in the USB return log")
    touch = parser.add_mutually_exclusive_group()
    touch.add_argument("--touch-probe", action="store_true", help="identify the board's FTM5 over SPI4")
    touch.add_argument("--touch-input", action="store_true", help="start and monitor FTM5 event collection")
    parser.add_argument("--fb-sample", action="store_true", help="sample the first framebuffer swaps")
    parser.add_argument("--ddr12", action="store_true", help="build for the verified 12 GiB Fuxi unit")
    parser.add_argument("--all-cores", action="store_true", help="start all eight Fuxi cores")
    parser.add_argument("--gpu-probe", action="store_true", help="collect GPU clock and power state")
    parser.add_argument("--ufs-probe", nargs="?", const=1, type=int, choices=(1, 2), help="collect SM8550 UFS clock, SMMU and (stage 2) UFSHCI state")
    parser.add_argument("--fuxi-ufs", type=int, choices=(0, 1), help="enable read-only native Fuxi SM8550 UFS GPT discovery and block devices (fuxi_ufs=1)")
    parser.add_argument("--ufs-write", action="store_true", help="enable guarded writes restricted to darwin past UFS_WRITE_FIRST (requires --fuxi-ufs 1)")
    parser.add_argument("--var-hfs", help="mount /dev/NAME HFS Plus on /private/var (e.g. ufs_darwin_data)")
    parser.add_argument("--wifi-probe", type=int, choices=(1, 2, 3), help="read WCN7850 PCIe 0 clocks, power, resets, pins (2: and PARF if live; 3: and its power rails in cmd-db); writes nothing")
    parser.add_argument("--wifi-power", action="store_true", help="WCN7850 power stage 1: rails and WLAN_EN up for 50 ms, then undone")
    parser.add_argument("--pcie", type=int, choices=range(1, 9), metavar="N", help="WCN7850 PCIe 0 bring-up: stop after stage N (1..6), then tear down; 7 = stage 6 plus the r126 BHI SBL hand-off (identity SMMU route for 0x1401), then undo; 8 = keep link open for ath12k Wi-Fi runtime")
    parser.add_argument("--buttons", action="store_true", help="start the volume/power buttons driver (buttons=1)")
    parser.add_argument("--pmic", type=int, choices=(1, 2), help="start the read-only PMIC inventory/RTC driver (1: list peripherals; 2: pmic=1 pmic_list=0)")
    parser.add_argument("--adsp", type=int, choices=(1,), help="start the SM8550 ADSP GPR/AudioReach driver (adsp=1)")
    parser.add_argument("--modem", type=int, choices=(0, 1), help="start the SM8550 MPSS + IPA v5.5 cellular modem driver (modem=1)")
    parser.add_argument("--cam", type=int, choices=range(0, 6), help="start the SM8550 native camera driver (cam=N)")
    parser.add_argument("--torch", type=int, choices=range(0, 4), help="enable PM8550 flashlight driver and Darwin flash DT property (torch=N)")
    parser.add_argument("--haptic", type=int, choices=range(0, 6), help="override PM8550B haptics driver mode (haptic=N; fuxi defaults to 5 without arg)")
    parser.add_argument("--vdec", type=int, choices=(0, 1), help="enable AdrenoZero-VPU SM8550 Iris v3 hardware video decoder M1 bring-up (fuxi_vdec=N)")
    parser.add_argument("--fuxi-dpu-direct", action="store_true", help="enable direct GPU presentation to DPU scanout slots")
    parser.add_argument("--fuxi-dpu-dual", action="store_true", help="allow VIG0/DMA0 composition after the DPU handshake")
    parser.add_argument("--battmgr", type=int, choices=(0, 1, 2), help="battery manager mode (battmgr=N)")
    parser.add_argument("--fuxi-audio", type=int, choices=(0, 1, 2), help="Xiaomi 13 speaker audio mode (0=off, 1=serve, 2=tone+serve)")
    parser.add_argument("--fuxi-gpu", type=int, choices=(1, 2, 3), help="Adreno 740 bring-up stage (1=GX, 2=fenced+Zap, 3=HakiosGPU)")
    parser.add_argument("--fuxi-gpu-speed", type=int, help="Adreno 740 initial OPP index (1..8)")
    parser.add_argument("--fuxi-gpu-nozap", action="store_true", help="skip Zap shader / secure-mode exit")
    parser.add_argument("--gpu-log", action="store_true", help="emit per-submission GPU timing lines")
    parser.add_argument("--frame-timing", action="store_true", help="log r452 swap, ready and display timestamps")
    parser.add_argument("--ca-vbl", action="store_true", help="drive CoreAnimation from display refresh notifications")
    parser.add_argument("--panel-probe", action="store_true", help="sample SM8550 display frame and tear counters")
    parser.add_argument("--panel-beam", action="store_true", help="synchronize Fuxi GOP writes to DPU scanout")
    parser.add_argument("--panel-120", action="store_true", help="test the stock panel's 120 Hz switch sequence")
    parser.add_argument("--scroll-trace", action="store_true", help="capture touch and scan timestamps")
    parser.add_argument("--misr-reference", action="store_true", help="hold several native swaps to calibrate panel checksums")
    parser.add_argument("--link-status", action="store_true", help="sample Fuxi DPU and DSI status during replay")
    parser.add_argument("--scroll-record-start", type=int, help="seconds from first frame to source recording")
    parser.add_argument("--scroll-record-seconds", type=int, choices=range(1, 11), default=7)
    parser.add_argument("--upstream-trace", action="store_true", help="record HID moves and display GLES frame timing during desktop replay")
    parser.add_argument("--net-names", action="store_true", help="trace outgoing DNS queries and TCP SYN connections (net_names=1)")
    parser.add_argument("--gl-sysmem", action="store_true", help="test accelerated GL with system-memory render targets")
    parser.add_argument("--gl-no-ubwc", action="store_true", help="disable UBWC in the GL system-memory path")
    parser.add_argument("--gl-flush", action="store_true", help="flush after every draw in Mesa freedreno (diagnostic)")
    parser.add_argument("--gl-no-fetch", action="store_true", help="test CoreAnimation without framebuffer fetch")
    parser.add_argument("--gl-copy", action="store_true", help="test CoreAnimation with copied IOSurfaces")
    parser.add_argument("--gl-wait", action="store_true", help="wait for GPU completion before presenting each frame")
    parser.add_argument("--gl-prof", type=int, default=0,
                        help="sample the window server's drawing thread every N us (diagnostic, 0 = off)")
    parser.add_argument("--fb-no-filter", action="store_true", help="use consistent unfiltered scaling without repainting idle frames")
    parser.add_argument("--fb-queue", type=int, choices=(1, 2), help="maximum frames that may wait for the panel")
    parser.add_argument("--fb-native", action="store_true", help="use the GOP framebuffer's native dimensions")
    parser.add_argument("--metal-app", action="store_true", help="enable Metal2Vulkan for allowlisted apps while keeping backboardd on GLES")
    parser.add_argument("--msgbuf-bytes", type=int, help="XNU kernel message buffer size in bytes (65536..1048576)")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--trust", type=Path, help="matching firmware trust JSON from the Fuxi build")
    mode.add_argument("--legacy-unsigned-fixture", action="store_true",
                      help="reproduce the old external XNUP layout for QEMU controls only")
    parser.add_argument("--kernel-version", required=True)
    parser.add_argument("--temp-dir", type=Path,
                        help="place temporary payload and FAT files on a separate staging volume")
    args = parser.parse_args()
    if not (bool(args.usb_root) == bool(args.ramdisk) == bool(args.root_mode)) or (args.usb_root and not args.trust):
        parser.error("USB root requires a matching trusted EFI, --ramdisk and --root-mode")
    if (args.root_mode == "darwin") != (args.epoch is not None) or (args.epoch is not None and args.epoch <= 0):
        parser.error("only a Darwin boot takes a positive --epoch")
    if args.return_after is not None and (args.root_mode != "darwin" or not 1 <= args.return_after <= 3600):
        parser.error("--return-after must be 1 to 3600 seconds for a Darwin boot")
    if args.msgbuf_bytes is not None and not 65536 <= args.msgbuf_bytes <= 4194304:
        parser.error("--msgbuf-bytes must be 65536 to 4194304")
    if args.gl_prof and not 100 <= args.gl_prof <= 100000:
        parser.error("--gl-prof must be 0 (off) or 100 to 100000 us")
    if args.fuxi_gpu_speed is not None and not 1 <= args.fuxi_gpu_speed <= 8:
        parser.error("--fuxi-gpu-speed must be 1 to 8")
    if args.ddr12 and not args.all_cores:
        parser.error("--ddr12 requires --all-cores")
    if args.all_cores and not (args.smp_probe and args.root_mode == "darwin"):
        parser.error("--all-cores requires Darwin SMP")
    if args.smp_probe and (not args.trust or not (args.hello or args.root_mode == "darwin")):
        parser.error("--smp-probe requires a trusted hello or Darwin image")
    if args.gop_snapshot and args.root_mode != "darwin":
        parser.error("--gop-snapshot requires a Darwin USB root")
    if args.panel_120 and not (args.panel_beam and args.gop_snapshot):
        parser.error("--panel-120 requires --panel-beam and --gop-snapshot")
    if args.scroll_record_start is not None and not (args.gop_snapshot and args.fb_native and
                                                        0 <= args.scroll_record_start <= 105):
        parser.error("--scroll-record-start requires native GOP snapshot mode and a 0..105 second offset")
    if args.link_status and not (args.scroll_trace and args.panel_120 and args.scroll_record_start is not None):
        parser.error("--link-status requires the 120 Hz panel replay recording")
    if args.upstream_trace and not (args.scroll_trace and args.panel_120 and args.scroll_record_start is not None):
        parser.error("--upstream-trace requires the 120 Hz panel replay recording")
    if args.scroll_record_start is None and args.scroll_record_seconds != 7:
        parser.error("--scroll-record-seconds requires --scroll-record-start")
    if (args.touch_probe or args.touch_input) and not args.trust:
        parser.error("FTM5 diagnostics require a trusted Fuxi image")
    args.output = args.output.resolve()
    if args.temp_dir is not None:
        args.temp_dir = args.temp_dir.resolve()
        if not args.temp_dir.is_dir():
            parser.error("--temp-dir must be an existing directory")
    if args.usb_root_source_revision is not None:
        source = args.usb_root_source_revision
        if (not args.usb_root or not re.fullmatch(r"r[0-9]{2,3}", source) or
                args.usb_root.resolve() != args.output.parent / f"fuxi-resident-{source}.apfs"):
            parser.error("--usb-root-source-revision must match a resident APFS beside the output")
    if args.output.exists() or args.output.with_suffix(".json").exists():
        parser.error("output or report already exists; choose a new image filename")
    if not args.output.parent.is_dir() or args.output.suffix != ".img":
        parser.error("--output must be a new .img in an existing artifact directory")
    with tempfile.TemporaryDirectory(prefix="fuxi-pack-",
                                     dir=args.temp_dir or args.output.parent) as name:
        build(args, Path(name))


if __name__ == "__main__":
    main()
