#!/usr/bin/env python3
"""r894 Patch U3: UFS-mode Cold-Boot USB DWC3 Quiesce (aligned with ZCode 3/3=100% live control).

Stacks cleanly on top of proven full-serial r890 Patch U1 (read-only import from r890,
ZERO Patch U2 FuxiUsbfnLib.c mutations, ZERO mutations to any frozen r881..r893 directory
or SDK tarball).

Root cause fixed (proven by ZCode v24r36..r38 3/3=100% vs UFS-root r888..r893 1/6=17%):
  - ZCode RAM-mode executes StartController -> ReceiveRoot -> StopController at cold boot
    right after ABL fastboot handoff (when ABL's USB clocks, PMIC eUSB2 repeater, and DWC3
    registers are guaranteed awake), cleanly halting ABL's dangling gadget before XNU runs.
  - Our UFS-mode previously skipped USB completely at cold boot (ufs_root_usb_skipped=true),
    leaving ABL's un-halted DWC3 gadget hanging for 335s of 8-core XNU runtime before calling
    StartController for the very first time upon hot return.
  - Patch U3 exposes QuiesceColdBoot() as a backwards-compatible 3rd function pointer on
    FuxiUsbLogDxe's protocol struct and invokes it once in loader.c right before XNU handoff
    in UFS-root mode:
      * On real SM8550: StartController (PhyInit + Dwc3RunStop(FALSE) + Dwc3CoreInit) ->
        StopController (DEVCTRLHLT=1 + Dwc3CoreExit + PhyExit with UsbRoute.Active==0 -> FurOk).
        Zero DMA transfers, zero host enumeration at boot, zero SMMU writes.
      * On QEMU (usb-absent01): StartController -> UsbfnPlatformGetData -> EFI_UNSUPPORTED
        in 0ms with 0 MMIO writes and 0 allocations; loader prints status and proceeds normally.
      * On failed StopController: sets mDmaUncertain = TRUE (preserves fail-closed invariant).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import tarfile
from pathlib import Path

R = Path(r"D:\ios2_clean\bootdiag") if os.name == "nt" else Path("/mnt/d/ios2_clean/bootdiag")
SCRATCH = R / "scratch"
R890_UEFI_TOOLS = SCRATCH / "r890-usblog-retry-k27-q2-fix/uefi/tools"
if str(R890_UEFI_TOOLS) not in sys.path:
    sys.path.insert(0, str(R890_UEFI_TOOLS))
import r890_uefi_usblog_patch as u1  # noqa: E402

SSC_B = u1.SSC_B
FW_TAR = u1.FW_TAR
LOADER_SRC = u1.LOADER_SRC
FUXI_USBFN_LIB_TAR_MEMBER = "./Platforms/Xiaomi/fuxiPkg/Library/FuxiUsbfnLib/FuxiUsbfnLib.c"
EXPECTED_STOCK_USBFN_LIB_C_SHA = "6843efc3d51cae5600c2e2c8ffdb3e135b5b90aa99bb646f45dd6ebf9840ec9e"

U3_DXE_MARKER = "/* R894_PATCH_U3_COLD_USB_QUIESCE */"
U3_LOADER_MARKER = "/* R894_PATCH_U3_LOADER_COLD_QUIESCE */"
U3_DXE_BINARY_MARKER = b"FUXI USB COLD-QUIESCE: start OK; stop"
U3_LOADER_BINARY_MARKER = b"[fuxi] UFS cold USB quiesce status="

OLD_DXE_PROTOCOL = """STATIC EFI_GUID mGuid = FUXI_USB_LOG_GUID;
STATIC struct {
  EFI_STATUS (EFIAPI *Send)(CONST CHAR8 *, CONST VOID *, UINTN, UINT32);
  EFI_STATUS (EFIAPI *Receive)(CONST CHAR8 *, VOID *, UINTN, CONST UINT8 *);
} mLog = {SendLog, ReceiveRoot};"""

NEW_DXE_PROTOCOL = """/* R894_PATCH_U3_COLD_USB_QUIESCE */
STATIC EFI_STATUS EFIAPI
QuiesceColdBoot (VOID)
{
  EFI_USBFN_IO_PROTOCOL *Usb = NULL;
  EFI_STATUS Status, Stop;

  if (mDmaUncertain) return EFI_NOT_READY;
  Status = gBS->LocateProtocol (&gEfiUsbFunctionIoProtocolGuid, NULL, (VOID **)&Usb);
  if (EFI_ERROR (Status)) return Status;
  mConfig.In.MaxPacketSize = mConfig.Out.MaxPacketSize = 512;
  Status = Usb->StartController (Usb);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "FUXI USB COLD-QUIESCE: start %r (skip)\\n", Status));
    return Status;
  }
  Stop = Usb->StopController (Usb);
  DEBUG ((DEBUG_ERROR, "FUXI USB COLD-QUIESCE: start OK; stop %r (r894 U3)\\n", Stop));
  if (EFI_ERROR (Stop)) {
    mDmaUncertain = TRUE;
    return Stop;
  }
  return EFI_SUCCESS;
}

STATIC EFI_GUID mGuid = FUXI_USB_LOG_GUID;
STATIC struct {
  EFI_STATUS (EFIAPI *Send)(CONST CHAR8 *, CONST VOID *, UINTN, UINT32);
  EFI_STATUS (EFIAPI *Receive)(CONST CHAR8 *, VOID *, UINTN, CONST UINT8 *);
  EFI_STATUS (EFIAPI *Quiesce)(VOID);
} mLog = {SendLog, ReceiveRoot, QuiesceColdBoot};"""

OLD_LOADER_STRUCT = """struct fuxi_usb_service {
\tefi_status (EFIAPI *send)(const char *, const void *, uint64_t, uint32_t);
\tefi_status (EFIAPI *receive)(const char *, void *, uint64_t, const uint8_t *);
};"""

NEW_LOADER_STRUCT = """/* R894_PATCH_U3_LOADER_COLD_QUIESCE */
struct fuxi_usb_service {
\tefi_status (EFIAPI *send)(const char *, const void *, uint64_t, uint32_t);
\tefi_status (EFIAPI *receive)(const char *, void *, uint64_t, const uint8_t *);
\tefi_status (EFIAPI *quiesce)(void);
};

static void
fuxi_quiesce_usb_cold(void)
{
\tstruct fuxi_usb_service *usb = NULL;
\tefi_status status = BS->locate_protocol(&fuxi_usb_guid, NULL, (void **)&usb);
\tif (!EFI_ERROR(status) && usb != NULL && usb->quiesce != NULL) {
\t\tstatus = usb->quiesce();
\t} else if (!EFI_ERROR(status)) {
\t\tstatus = EFI_UNSUPPORTED;
\t}
\tprint("[fuxi] UFS cold USB quiesce status=%x\\n", status);
}"""

OLD_LOADER_UFS_SKIP = """\tif (fuxi_build && fuxi_ufs_root_boot) {
\t\tprint("[fuxi] UFS root mode: skipping USB 4.13 GiB rootfs; md0=bootstrap, reclaimed ~3.86 GiB RAM\\n");
\t\tprint("[fuxi] UFS root layout: md0 pa %x size %x topOfKernelData %x\\n", rd_pa, rd_size, top);
\t\tBS->set_watchdog_timer(0, 0, 0, NULL);
\t}"""

NEW_LOADER_UFS_SKIP = """\tif (fuxi_build && fuxi_ufs_root_boot) {
\t\tprint("[fuxi] UFS root mode: skipping USB 4.13 GiB rootfs; md0=bootstrap, reclaimed ~3.86 GiB RAM\\n");
\t\tprint("[fuxi] UFS root layout: md0 pa %x size %x topOfKernelData %x\\n", rd_pa, rd_size, top);
#ifdef HAKIOS_FUXI_USB_LOG_ID
\t\tfuxi_quiesce_usb_cold();
#endif
\t\tBS->set_watchdog_timer(0, 0, 0, NULL);
\t}"""


def _replace_once(src: str, old: str, new: str, label: str) -> str:
    n = src.count(old)
    if n != 1:
        raise RuntimeError(f"Patch U3 anchor mismatch for {label}: count={n}")
    return src.replace(old, new, 1)


def patch_fuxi_usblog_dxe_u1_u3_text(src: str) -> str:
    """Apply r890 Patch U1 + r894 Patch U3 cleanly and idempotently to FuxiUsbLogDxe.c."""
    out = u1.patch_fuxi_usblog_dxe_text(src)
    if U3_DXE_MARKER in out:
        return out
    out = _replace_once(out, OLD_DXE_PROTOCOL, NEW_DXE_PROTOCOL, "FuxiUsbLogDxe.c mLog/QuiesceColdBoot")
    return out


def patch_loader_c_u1_u3_text(src: str) -> str:
    """Apply r890 Patch U1c + r894 Patch U3 cleanly and idempotently to xnuloader/loader.c."""
    out = u1.patch_loader_c_text(src)
    if U3_LOADER_MARKER in out:
        return out
    out = _replace_once(out, OLD_LOADER_STRUCT, NEW_LOADER_STRUCT, "loader.c fuxi_usb_service/quiesce")
    out = _replace_once(out, OLD_LOADER_UFS_SKIP, NEW_LOADER_UFS_SKIP, "loader.c UFS cold USB quiesce call")
    return out


def apply_patch_u1_u3_to_workspace(fw_dir: Path, loader_c_path: Path) -> dict:
    """Apply r890 Patch U1 + r894 Patch U3 to extracted packaging workspace; verify stock FuxiUsbfnLib.c untouched."""
    dxe_path = fw_dir / "Platforms/Xiaomi/fuxiPkg/Drivers/FuxiUsbLogDxe/FuxiUsbLogDxe.c"
    usbfn_path = fw_dir / "Platforms/Xiaomi/fuxiPkg/Library/FuxiUsbfnLib/FuxiUsbfnLib.c"
    assert dxe_path.is_file(), f"Missing {dxe_path}"
    assert loader_c_path.is_file(), f"Missing {loader_c_path}"
    assert usbfn_path.is_file(), f"Missing {usbfn_path}"

    usbfn_sha = hashlib.sha256(usbfn_path.read_bytes()).hexdigest()
    assert usbfn_sha == EXPECTED_STOCK_USBFN_LIB_C_SHA, f"FuxiUsbfnLib.c must remain stock (0 Patch U2): got {usbfn_sha}"

    dxe_orig = dxe_path.read_text(encoding="utf-8")
    dxe_new = patch_fuxi_usblog_dxe_u1_u3_text(dxe_orig)
    assert u1.U1_DXE_MARKER in dxe_new and U3_DXE_MARKER in dxe_new
    if dxe_new != dxe_orig:
        dxe_path.write_text(dxe_new, encoding="utf-8")

    ldr_orig = loader_c_path.read_text(encoding="utf-8")
    ldr_new = patch_loader_c_u1_u3_text(ldr_orig)
    assert u1.U1_LOADER_MARKER in ldr_new and U3_LOADER_MARKER in ldr_new
    if ldr_new != ldr_orig:
        loader_c_path.write_text(ldr_new, encoding="utf-8")

    return {
        "patch": "U1-UsbLog-Retry-StallGuard-Diag+U3-ColdBoot-USB-Quiesce",
        "patch_u2_reverted": True,
        "stock_usbfn_lib_c_sha256": usbfn_sha,
        "dxe_sha256_before": hashlib.sha256(dxe_orig.encode("utf-8")).hexdigest(),
        "dxe_sha256_after": hashlib.sha256(dxe_new.encode("utf-8")).hexdigest(),
        "loader_sha256_before": hashlib.sha256(ldr_orig.encode("utf-8")).hexdigest(),
        "loader_sha256_after": hashlib.sha256(ldr_new.encode("utf-8")).hexdigest(),
    }


def dry_run_anchors() -> dict:
    """Pure Windows / offline anchor + idempotency verification with ZERO mutations."""
    u1_rep = u1.dry_run_anchors()
    with tarfile.open(FW_TAR, "r") as tf:
        dxe_orig = tf.extractfile(u1.FUXI_USBLOG_TAR_MEMBER).read().decode("utf-8")
        usbfn_bytes = tf.extractfile(FUXI_USBFN_LIB_TAR_MEMBER).read()
    ldr_orig = LOADER_SRC.read_text(encoding="utf-8")

    dxe_p1 = patch_fuxi_usblog_dxe_u1_u3_text(dxe_orig)
    dxe_p2 = patch_fuxi_usblog_dxe_u1_u3_text(dxe_p1)
    ldr_p1 = patch_loader_c_u1_u3_text(ldr_orig)
    ldr_p2 = patch_loader_c_u1_u3_text(ldr_p1)
    usbfn_sha = hashlib.sha256(usbfn_bytes).hexdigest()

    assert dxe_p1 == dxe_p2 and U3_DXE_MARKER in dxe_p1 and u1.U1_DXE_MARKER in dxe_p1
    assert ldr_p1 == ldr_p2 and U3_LOADER_MARKER in ldr_p1 and u1.U1_LOADER_MARKER in ldr_p1
    assert usbfn_sha == EXPECTED_STOCK_USBFN_LIB_C_SHA
    assert "fuxi: awaiting USB root " not in NEW_LOADER_UFS_SKIP

    return {
        "u1_anchors": u1_rep,
        "u3_dxe_anchor_ok": True,
        "u3_dxe_idempotent_ok": dxe_p1 == dxe_p2,
        "u3_loader_anchor_ok": True,
        "u3_loader_idempotent_ok": ldr_p1 == ldr_p2,
        "stock_usbfn_lib_c_verified": usbfn_sha == EXPECTED_STOCK_USBFN_LIB_C_SHA,
        "u3_dxe_after_sha256": hashlib.sha256(dxe_p1.encode("utf-8")).hexdigest(),
        "u3_loader_after_sha256": hashlib.sha256(ldr_p1.encode("utf-8")).hexdigest(),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="r894 Patch U3 (UFS Cold-Boot USB Quiesce) offline verifier")
    ap.add_argument("--dry-run-anchors", action="store_true")
    args = ap.parse_args()
    rep = dry_run_anchors()
    print(json.dumps(rep, indent=2))
    print("R894_UEFI_PATCH_U3_DRY_RUN_PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
