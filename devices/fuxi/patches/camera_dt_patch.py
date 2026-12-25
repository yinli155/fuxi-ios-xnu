#!/usr/bin/env python3
"""r894 Camera DeviceTree patch for xnuloader/loader.c (pure-Windows testable, idempotent):

  1) /arm-io/isp (under `if (camera_requested)`):
     - Adds `dt_prop_u32(&w, "camera-front", 1);` alongside existing `camera-rear=1`,
       matching Xiaomi 13's real IMX800 rear + OV32C front MIPI sensors (already exposed as
       two streams by camera_device.c) and unlocking libMobileGestalt's `front-facing-camera`
       (0x19c547adc -> isp/camera-front) and `still-camera` fast path (0x19c53bf68).
  2) /product/camera (under `if (torch_requested || camera_requested)`):
     - When `camera_requested` is active (`cam=5`), emits standard rear/front camera capability
       properties already present in `identity.h :: identity_camera[]` (`auto-focus`, `video-cap`,
       `rear-max-video-fps-1080p`, `rear-max-video-fps-720p`, `front-max-video-fps-1080p`,
       `front-max-video-fps-720p`, `rear-max-video-frame_rate`, `pipelined-stillimage-capability`),
       unlocking libMobileGestalt's `auto-focus-camera` (0x19c540494) and CameraUI capabilities.
  3) Zero mutation to `boot-args`, `chosen/mac-address-*`, or global `identity.h`
     (`artwork-device-subtype` stays 2436 globally so 3rd-party games/apps are unaffected).
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path

ROOT = Path(r"D:\ios2_clean\bootdiag") if os.name == "nt" else Path("/mnt/d/ios2_clean/bootdiag")
PACK_LOADER_C = ROOT / "scratch/sm8550-ssc-qualified/admission/backup/pack/xnuloader/loader.c"
MAIN_LOADER_C = ROOT / "hakios-xnu-kernel/xnuloader/loader.c"

CAM_DT_MARKER = "/* r894: complete rear+front camera DT properties for iOS 16.5 MobileGestalt & CameraUI */"

OLD_PRODUCT_CAMERA = """\tif (torch_requested || camera_requested) {
\t\tdt_begin(&w, "camera");
\t\tif (torch_requested) {
\t\t\tdt_identity_one(&w, identity_camera, sizeof(identity_camera) / sizeof(identity_camera[0]), identity_camera_data, "flash");
\t\t}
\t\tdt_end(&w);
\t}"""

NEW_PRODUCT_CAMERA = """\tif (torch_requested || camera_requested) {
\t\tdt_begin(&w, "camera");
\t\tif (torch_requested) {
\t\t\tdt_identity_one(&w, identity_camera, sizeof(identity_camera) / sizeof(identity_camera[0]), identity_camera_data, "flash");
\t\t}
\t\tif (camera_requested) {
\t\t\t""" + CAM_DT_MARKER + """
\t\t\tstatic const char *const r894_cam_props[] = {
\t\t\t\t"auto-focus",
\t\t\t\t"video-cap",
\t\t\t\t"pipelined-stillimage-capability",
\t\t\t\t"rear-max-video-frame_rate",
\t\t\t\t"rear-max-video-fps-1080p",
\t\t\t\t"rear-max-video-fps-720p",
\t\t\t\t"front-max-video-fps-1080p",
\t\t\t\t"front-max-video-fps-720p",
\t\t\t};
\t\t\tfor (unsigned ci = 0; ci < sizeof(r894_cam_props) / sizeof(r894_cam_props[0]); ci++) {
\t\t\t\tdt_identity_one(&w, identity_camera, sizeof(identity_camera) / sizeof(identity_camera[0]),
\t\t\t\t    identity_camera_data, r894_cam_props[ci]);
\t\t\t}
\t\t}
\t\tdt_end(&w);
\t}"""

OLD_ISP_NODE = """\tif (camera_requested) {
\t\tdt_begin(&w, "isp");
\t\tdt_prop_u32(&w, "camera-rear", 1);
\t\tdt_end(&w);
\t}"""

NEW_ISP_NODE = """\tif (camera_requested) {
\t\tdt_begin(&w, "isp");
\t\tdt_prop_u32(&w, "camera-rear", 1);
\t\t/* r894: fuxi has real OV32C front MIPI sensor + front stream in camera_device.c */
\t\tdt_prop_u32(&w, "camera-front", 1);
\t\tdt_end(&w);
\t}"""


def patch_loader_c_camera_dt_text(text: str) -> str:
    if CAM_DT_MARKER in text and 'dt_prop_u32(&w, "camera-front", 1);' in text:
        return text
    assert text.count(OLD_PRODUCT_CAMERA) == 1, "r894_camera_dt_patch: product/camera anchor not found uniquely"
    assert text.count(OLD_ISP_NODE) == 1, "r894_camera_dt_patch: /arm-io/isp anchor not found uniquely"
    out = text.replace(OLD_PRODUCT_CAMERA, NEW_PRODUCT_CAMERA, 1)
    out = out.replace(OLD_ISP_NODE, NEW_ISP_NODE, 1)
    assert out.count(CAM_DT_MARKER) == 1
    assert out.count('dt_prop_u32(&w, "camera-front", 1);') == 1
    assert out.count('dt_prop_u32(&w, "camera-rear", 1);') == 1
    return out


def selftest() -> None:
    sample = "before\n" + OLD_PRODUCT_CAMERA + "\nmiddle\n" + OLD_ISP_NODE + "\nafter\n"
    p1 = patch_loader_c_camera_dt_text(sample)
    p2 = patch_loader_c_camera_dt_text(p1)
    assert p1 == p2, "patch_loader_c_camera_dt_text must be idempotent"
    for sym in (
        'dt_prop_u32(&w, "camera-rear", 1);',
        'dt_prop_u32(&w, "camera-front", 1);',
        '"auto-focus"',
        '"video-cap"',
        '"pipelined-stillimage-capability"',
    ):
        assert sym in p1, f"missing {sym}"


def dry_run_anchors() -> None:
    selftest()
    for label, path in (("pack-loader.c", PACK_LOADER_C), ("main-loader.c", MAIN_LOADER_C)):
        assert path.is_file(), f"Missing {label}: {path}"
        src = path.read_text(encoding="utf-8")
        patched = patch_loader_c_camera_dt_text(src)
        assert patch_loader_c_camera_dt_text(patched) == patched, f"non-idempotent on {label}"
        # Verify all requested identity_camera property names exist in identity.h
        id_h = path.parent / "identity.h"
        assert id_h.is_file(), f"Missing identity.h beside {path}"
        id_txt = id_h.read_text(encoding="utf-8")
        for prop in (
            "flash",
            "auto-focus",
            "video-cap",
            "pipelined-stillimage-capability",
            "rear-max-video-frame_rate",
            "rear-max-video-fps-1080p",
            "rear-max-video-fps-720p",
            "front-max-video-fps-1080p",
            "front-max-video-fps-720p",
        ):
            assert f'"{prop}"' in id_txt, f"Property {prop!r} missing in {id_h}"
    print("R894_CAMERA_DT_PATCH_ANCHORS_OK: pack+main loader.c + identity.h verified (rear+front+8 props)", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser(description="r894 Camera DeviceTree patch for xnuloader/loader.c")
    ap.add_argument("--selftest-only", action="store_true")
    ap.add_argument("--dry-run-anchors", action="store_true")
    args = ap.parse_args()
    if args.selftest_only and not args.dry_run_anchors:
        selftest()
        print("R894_CAMERA_DT_PATCH_SELFTEST_OK", flush=True)
        return
    dry_run_anchors()


if __name__ == "__main__":
    main()
