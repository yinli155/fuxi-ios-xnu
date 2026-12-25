#!/usr/bin/env python3
"""
AdrenoZero-Metal 真 App 与 iOS 16.5 核心系统框架 .metallib 全量 A740 Sweep 排雷工具
"""
import collections
import glob
import os
import re
import subprocess
import sys

TOOL = os.environ.get("AZ_IR3_TOOL", "/root/az_mesa26_build/host-x86_64/az_ir3_tool")
APP_ROOT = "/root/az_mesa26_build/app_metallibs"
SYS_ROOT = "/root/clean_build/rootfs_orig"

GROUPS = [
    ("Douyin(Aweme-41.3.0)", sorted(glob.glob(f"{APP_ROOT}/douyin/*.metallib"))),
    ("BiliSail(Flutter-Impeller)", sorted(glob.glob(f"{APP_ROOT}/bilisail/*.metallib"))),
    ("QQ(9.3.86)", sorted(glob.glob(f"{APP_ROOT}/qq/*.metallib"))),
    ("iOS16.5-QuartzCore", [
        f"{SYS_ROOT}/System/Library/Frameworks/QuartzCore.framework/default.metallib",
    ]),
    ("iOS16.5-RenderBox", [
        f"{SYS_ROOT}/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib",
    ]),
    ("iOS16.5-CoreImage", [
        f"{SYS_ROOT}/System/Library/Frameworks/CoreImage.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/CoreImage.framework/CoreImage.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/CoreImage.framework/ci_filters.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/CoreImage.framework/CIPortraitBlurV2.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/CoreImage.framework/CIPortraitBlurV3.metallib",
        f"{SYS_ROOT}/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib",
    ]),
    ("iOS16.5-GL+Metal+MPS", [
        f"{SYS_ROOT}/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/Metal.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/MetalFX.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSCore.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSImage.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSMatrix.framework/default.metallib",
        f"{SYS_ROOT}/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNDArray.framework/default.metallib",
    ]),
]

SWEEP_RE = re.compile(
    r"SWEEP .*: total=(\d+) vs_ok=(\d+) fs_ok=(\d+) cs_ok=(\d+) "
    r"visible_skip=(\d+) other_skip=(\d+) fail=(\d+) crash=(\d+) time_ms=([0-9.]+)"
)
FAIL_RE = re.compile(r"^\s*(FAIL|CRASH)\s+\[(\d+)\]\s+t=(-?\d+)\s+(\S+):\s*(.*)$")


def normalize_err(err: str) -> str:
    err = err.strip()
    if "ir3_compile_shader_nir failed" in err:
        return "ir3_compile_shader_nir failed"
    if "ir3_shader_assemble failed" in err:
        return "ir3_shader_assemble failed"
    # 去掉具体函数名/寄存器编号保留根因类型
    err = re.sub(r"for \S+$", "", err).strip()
    return err


def run_one(path: str, zero_consts: bool = True):
    base_cmd = [TOOL, "--metallib", path, "--sweep-all-fails"]
    if zero_consts:
        base_cmd.append("--zero-consts")
    proc = subprocess.run(base_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
    used_iso = False
    if proc.returncode != 0 or not SWEEP_RE.search(proc.stdout):
        # 崩溃或异常中断 -> 自动切换 --isolate 逐函数安全隔离定位
        iso_cmd = base_cmd + ["--isolate"]
        proc = subprocess.run(iso_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
        used_iso = True
    return proc, used_iso


def main():
    zero_consts = "--no-zero-consts" not in sys.argv
    only_group = None
    for a in sys.argv[1:]:
        if a.startswith("--group="):
            only_group = a.split("=", 1)[1].lower()

    grand = collections.Counter()
    grand_reasons = collections.Counter()
    reason_examples = {}

    print(f"=== AdrenoZero-Metal A740 (0x43050a01) Sweep (zero_consts={zero_consts}) ===\n")

    for gname, paths in GROUPS:
        if only_group and only_group not in gname.lower():
            continue
        existing = [p for p in paths if os.path.isfile(p)]
        gcnt = collections.Counter()
        greasons = collections.Counter()
        g_examples = {}
        file_notes = []

        for p in existing:
            proc, iso = run_one(p, zero_consts=zero_consts)
            m = SWEEP_RE.search(proc.stdout)
            short = os.path.basename(p)
            if not m:
                err_line = (proc.stderr.strip().splitlines() or ["unknown error"])[-1]
                gcnt["parse_err"] += 1
                greasons[f"PARSE_ERR: {err_line}"] += 1
                file_notes.append(f"  [PARSE_ERR] {short}: {err_line}")
                continue
            vals = [int(m.group(i)) for i in range(1, 9)]
            tms = float(m.group(9))
            total, vs_ok, fs_ok, cs_ok, vskip, oskip, fail, crash = vals
            ok = vs_ok + fs_ok + cs_ok
            elig = ok + fail + crash
            gcnt["files"] += 1
            gcnt["total"] += total
            gcnt["vs_ok"] += vs_ok
            gcnt["fs_ok"] += fs_ok
            gcnt["cs_ok"] += cs_ok
            gcnt["ok"] += ok
            gcnt["vskip"] += vskip
            gcnt["oskip"] += oskip
            gcnt["fail"] += fail
            gcnt["crash"] += crash
            gcnt["time_ms"] += tms

            # 收集每个失败/崩溃条目，并尽量捕获 MESA error 行
            mesa_errs = [
                ln.strip() for ln in proc.stderr.splitlines()
                if "Unhandled intrinsic" in ln or "failed assert" in ln or "Unsupported" in ln
            ]
            for ln in proc.stderr.splitlines():
                fm = FAIL_RE.match(ln)
                if fm:
                    kind, idx, rawt, fname, errmsg = fm.groups()
                    key = f"{kind}: {normalize_err(errmsg)}"
                    if "ir3_compile_shader_nir failed" in key and mesa_errs:
                        key += f" ({mesa_errs[0][:80]})"
                    greasons[key] += 1
                    grand_reasons[key] += 1
                    if key not in g_examples:
                        g_examples[key] = f"{short}::{fname}"
                    if key not in reason_examples:
                        reason_examples[key] = f"{gname}/{short}::{fname}"

            if fail > 0 or crash > 0:
                rate = (100.0 * ok / elig) if elig > 0 else 100.0
                iso_tag = " [ISO]" if iso else ""
                file_notes.append(
                    f"  {short}: ok={ok}/{elig} ({rate:.1f}%) fail={fail} crash={crash}{iso_tag}"
                )

        elig = gcnt["ok"] + gcnt["fail"] + gcnt["crash"]
        rate = (100.0 * gcnt["ok"] / elig) if elig > 0 else 100.0
        print(
            f"[{gname}] files={gcnt['files']} total={gcnt['total']} "
            f"eligible={elig} OK={gcnt['ok']} (VS={gcnt['vs_ok']} FS={gcnt['fs_ok']} CS={gcnt['cs_ok']}) "
            f"FAIL={gcnt['fail']} CRASH={gcnt['crash']} "
            f"skip(vis={gcnt['vskip']},other={gcnt['oskip']}) PASS={rate:.2f}% time={gcnt['time_ms']:.1f}ms"
        )
        for note in file_notes[:20]:
            print(note)
        if len(file_notes) > 20:
            print(f"  ... ({len(file_notes) - 20} more files with failures)")
        if greasons:
            print("  Top failure causes:")
            for k, v in greasons.most_common(12):
                print(f"    {v:5d}x  {k}   [e.g. {g_examples.get(k, '')}]")
        print()

        for k in ("files", "total", "vs_ok", "fs_ok", "cs_ok", "ok", "vskip", "oskip", "fail", "crash"):
            grand[k] += gcnt[k]

    g_elig = grand["ok"] + grand["fail"] + grand["crash"]
    g_rate = (100.0 * grand["ok"] / g_elig) if g_elig > 0 else 100.0
    print("=" * 80)
    print(
        f"GRAND TOTAL: files={grand['files']} total={grand['total']} eligible={g_elig} "
        f"OK={grand['ok']} (VS={grand['vs_ok']} FS={grand['fs_ok']} CS={grand['cs_ok']}) "
        f"FAIL={grand['fail']} CRASH={grand['crash']} PASS={g_rate:.2f}%"
    )
    if grand_reasons:
        print("\nGLOBAL TOP FAILURE/CRASH CAUSES:")
        for k, v in grand_reasons.most_common(35):
            print(f"  {v:5d}x  {k}   [e.g. {reason_examples.get(k, '')}]")


if __name__ == "__main__":
    main()
