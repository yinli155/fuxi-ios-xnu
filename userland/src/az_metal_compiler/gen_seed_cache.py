#!/usr/bin/env python3
"""
AdrenoZero-Metal A740 (0x43050a01) 离线预编译种子缓存生成器 (gen_seed_cache.py)

将真实 App（抖音 Aweme / B站 BiliSail Impeller / QQ）与 iOS 16.5 核心系统框架
（RenderBox / CoreImage / QuartzCore）的全部可用 .metallib 着色器批量离线预编译为
紧凑只读 AZSZ (.azsc) 二进制种子包，安装至 /redwood/share/az-metal-cache 实现开机
冷启 <0.1 ms 零编译命中，并通过 test_az_pipeline_bridge --verify-seed 实证
100% from_cache=1 & exact_bin=1。
"""
import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

TOOL = "/root/az_mesa26_build/host-x86_64/az_ir3_tool"
BRIDGE_TEST = "/root/az_mesa26_build/host-x86_64/test_az_pipeline_bridge"
DEFAULT_OUT = "/root/az_mesa26_build/seed_cache"
APP_ROOT = "/root/az_mesa26_build/app_metallibs"
ROOTFS = "/root/clean_build/rootfs_orig"

SEED_RE = re.compile(
    r"^SEED\s+(.+):\s+total=(\d+)\s+eligible=(\d+)\s+ok=(\d+)\s+"
    r"vs_ok=(\d+)\s+fs_ok=(\d+)\s+cs_ok=(\d+)\s+"
    r"written=(\d+)\s+dedup=(\d+)\s+fs_ibo_extra=(\d+)\s+"
    r"fail=(\d+)\s+time_ms=([0-9.]+)$"
)
FP_RE = re.compile(r"\[az_ir3_tool\]\s+fingerprint=(\S+)")


def collect_groups(include_gl_mps: bool):
    groups = [
        (
            "iOS16.5-QuartzCore",
            [
                f"{ROOTFS}/System/Library/Frameworks/QuartzCore.framework/default.metallib",
                f"{ROOTFS}/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/functions",
            ],
            None,
        ),
        (
            "iOS16.5-RenderBox",
            [
                f"{ROOTFS}/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib",
                f"{ROOTFS}/System/Library/PrivateFrameworks/RenderBox.framework/default.pipelinelib/functions",
            ],
            None,
        ),
        (
            "iOS16.5-TextInputUI",
            [f"{ROOTFS}/System/Library/PrivateFrameworks/TextInputUI.framework/default.metallib"],
            None,
        ),
        (
            "iOS16.5-SiriUICore",
            [f"{ROOTFS}/System/Library/PrivateFrameworks/SiriUICore.framework/default.metallib"],
            None,
        ),
        (
            "iOS16.5-MPSImage-Boot",
            [
                f"{ROOTFS}/System/Library/Frameworks/MetalPerformanceShaders.framework/"
                f"Frameworks/MPSImage.framework/default.metallib"
            ],
            "D8F18H,D8F18V,D2F10H,D2F10V,F9H,F9V,U16P3F3H,U16P3F3V",
        ),
        (
            "iOS16.5-CoreImage",
            [
                f"{ROOTFS}/System/Library/Frameworks/CoreImage.framework/default.metallib",
                f"{ROOTFS}/System/Library/Frameworks/CoreImage.framework/CoreImage.metallib",
                f"{ROOTFS}/System/Library/Frameworks/CoreImage.framework/ci_filters.metallib",
                f"{ROOTFS}/System/Library/Frameworks/CoreImage.framework/CIPortraitBlurV2.metallib",
                f"{ROOTFS}/System/Library/Frameworks/CoreImage.framework/CIPortraitBlurV3.metallib",
                f"{ROOTFS}/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib",
            ],
            None,
        ),
        (
            "BiliSail(Flutter-Impeller)",
            sorted(glob.glob(f"{APP_ROOT}/bilisail/*.metallib")),
            None,
        ),
        (
            "Douyin(Aweme-41.3.0)",
            sorted(glob.glob(f"{APP_ROOT}/douyin/*.metallib")),
            None,
        ),
        (
            "QQ(9.3.86)",
            sorted(glob.glob(f"{APP_ROOT}/qq/*.metallib")),
            None,
        ),
    ]
    if include_gl_mps:
        gl_mps = [
            f"{ROOTFS}/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
            f"{ROOTFS}/System/Library/Frameworks/Metal.framework/default.metallib",
            f"{ROOTFS}/System/Library/Frameworks/MetalFX.framework/default.metallib",
        ]
        groups.append(("iOS16.5-GL+Metal", [p for p in gl_mps if os.path.isfile(p)], None))
    return [(name, [p for p in paths if os.path.isfile(p)], only) for name, paths, only in groups]


def main():
    ap = argparse.ArgumentParser(description="Generate A740 IR3 read-only seed cache")
    ap.add_argument("--out", default=DEFAULT_OUT, help="Output seed cache directory")
    ap.add_argument(
        "--include-gl-mps",
        action="store_true",
        help="Also precompile AppleMetalGLRenderer/Metal/MetalFX",
    )
    ap.add_argument("--skip-verify", action="store_true", help="Skip bridge verification")
    args = ap.parse_args()

    out_dir = Path(args.out)
    tmp_dir = Path(f"{args.out}.tmp.{os.getpid()}")
    if tmp_dir.exists():
        shutil.rmtree(tmp_dir)
    tmp_dir.mkdir(parents=True, exist_ok=True)

    groups = collect_groups(args.include_gl_mps)
    all_files = []
    group_stats = []
    fingerprint = ""
    t0 = time.monotonic()

    grand = {
        "files": 0,
        "total": 0,
        "eligible": 0,
        "ok": 0,
        "vs_ok": 0,
        "fs_ok": 0,
        "cs_ok": 0,
        "written": 0,
        "dedup": 0,
        "fs_ibo_extra": 0,
        "fail": 0,
        "compile_ms": 0.0,
    }

    print(f"=== AdrenoZero-Metal A740 Seed Cache Generation -> {out_dir} ===")
    for gname, paths, only_funcs in groups:
        gs = {k: 0 for k in grand}
        gs["compile_ms"] = 0.0
        gs["name"] = gname
        for p in paths:
            is_plib = p.endswith("/functions")
            if not is_plib and not only_funcs:
                all_files.append(p)
            cmd = [TOOL, "--metallib", p, "--emit-seed", str(tmp_dir)]
            if only_funcs:
                cmd += ["--only-funcs", only_funcs]
            if is_plib and "RenderBox.framework" in p:
                cmd += ["--extra-fs-ibo", "2"]
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                check=False,
            )
            if not fingerprint:
                m_fp = FP_RE.search(proc.stderr)
                if m_fp:
                    fingerprint = m_fp.group(1)
            matched = None
            for line in proc.stdout.splitlines():
                m = SEED_RE.match(line.strip())
                if m:
                    matched = m
                    break
            if not matched:
                print(
                    f"ERROR: failed to emit seed for {p}: rc={proc.returncode} {proc.stderr.strip()}",
                    file=sys.stderr,
                )
                shutil.rmtree(tmp_dir, ignore_errors=True)
                return 1
            gs["files"] += 1
            gs["total"] += int(matched.group(2))
            gs["eligible"] += int(matched.group(3))
            gs["ok"] += int(matched.group(4))
            gs["vs_ok"] += int(matched.group(5))
            gs["fs_ok"] += int(matched.group(6))
            gs["cs_ok"] += int(matched.group(7))
            gs["written"] += int(matched.group(8))
            gs["dedup"] += int(matched.group(9))
            gs["fs_ibo_extra"] += int(matched.group(10))
            gs["fail"] += int(matched.group(11))
            gs["compile_ms"] += float(matched.group(12))

        for k in grand:
            grand[k] += gs[k]
        pct = 100.0 * gs["ok"] / gs["eligible"] if gs["eligible"] else 0.0
        print(
            f"[{gname}] files={gs['files']} ok={gs['ok']}/{gs['eligible']} ({pct:.2f}%) "
            f"VS={gs['vs_ok']} FS={gs['fs_ok']} CS={gs['cs_ok']} "
            f"written={gs['written']} dedup={gs['dedup']} fs_ibo_extra={gs['fs_ibo_extra']} "
            f"fail={gs['fail']} time={gs['compile_ms']:.1f}ms"
        )
        group_stats.append(gs)

    azsc_files = sorted(tmp_dir.glob("*.azsc"))
    total_bytes = sum(f.stat().st_size for f in azsc_files)
    azsz_count = 0
    for f in azsc_files:
        with f.open("rb") as fp:
            if fp.read(4) == b"AZSZ":
                azsz_count += 1

    wall_s = time.monotonic() - t0
    manifest = {
        "fingerprint": fingerprint,
        "chip_id": "0x43050a01",
        "format": "AZSZ-v1",
        "azsc_files": len(azsc_files),
        "azsz_compact_files": azsz_count,
        "total_bytes": total_bytes,
        "avg_bytes_per_file": round(total_bytes / len(azsc_files), 1) if azsc_files else 0.0,
        "wall_seconds": round(wall_s, 2),
        "grand": grand,
        "groups": group_stats,
    }
    (tmp_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )

    # 原子替换输出目录
    backup_dir = Path(f"{args.out}.old.{os.getpid()}")
    if out_dir.exists():
        os.rename(out_dir, backup_dir)
    os.rename(tmp_dir, out_dir)
    if backup_dir.exists():
        shutil.rmtree(backup_dir, ignore_errors=True)

    pct_all = 100.0 * grand["ok"] / grand["eligible"] if grand["eligible"] else 0.0
    print("=" * 80)
    print(
        f"SEED GRAND TOTAL: files={grand['files']} ok={grand['ok']}/{grand['eligible']} ({pct_all:.2f}%) "
        f"VS={grand['vs_ok']} FS={grand['fs_ok']} CS={grand['cs_ok']} fail={grand['fail']}"
    )
    print(
        f"SEED DISK FOOTPRINT: entries={len(azsc_files)} (AZSZ={azsz_count}) "
        f"size={total_bytes} B ({total_bytes / (1024 * 1024):.2f} MiB) "
        f"avg={manifest['avg_bytes_per_file']:.0f} B/file wall={wall_s:.2f}s"
    )

    if not args.skip_verify:
        print("=== Verifying 100% runtime bridge cache-hit + exact_bin=1 (read-only seed_dir) ===")
        vproc = subprocess.run(
            [BRIDGE_TEST, "--verify-seed", str(out_dir)] + all_files,
            capture_output=True,
            text=True,
            check=False,
        )
        if vproc.stdout:
            print(vproc.stdout.strip())
        if vproc.stderr:
            print(vproc.stderr.strip(), file=sys.stderr)
        if vproc.returncode != 0:
            return vproc.returncode

    return 0


if __name__ == "__main__":
    sys.exit(main())
