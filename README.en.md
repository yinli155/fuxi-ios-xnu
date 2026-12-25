<div align="center">

<img src="docs/assets/banner.svg" alt="fuxi-ios-xnu — Bare-Metal Darwin XNU 8796.121.2 and iOS 16.5 Port for Xiaomi 13 SM8550" width="100%" />

<br />
<br />

[![Target](https://img.shields.io/badge/Target-Xiaomi%2013%20(fuxi)-0F172A?style=flat-square&labelColor=1E293B&color=0284C7)](docs/HARDWARE_STATUS.md)
[![SoC](https://img.shields.io/badge/SoC-Qualcomm%20SM8550-0F172A?style=flat-square&labelColor=1E293B&color=2563EB)](docs/ARCHITECTURE.md)
[![Kernel](https://img.shields.io/badge/Kernel-Darwin%20XNU%208796.121.2-0F172A?style=flat-square&labelColor=1E293B&color=4F46E5)](xnu/README.md)
[![Userland](https://img.shields.io/badge/Userland-iOS%2016.5%20(20F66)-0F172A?style=flat-square&labelColor=1E293B&color=334155)](userland/)
[![Boot](https://img.shields.io/badge/Boot-RAM--Only%20Non--Destructive-0F172A?style=flat-square&labelColor=1E293B&color=059669)](.github/SECURITY.md)
[![License](https://img.shields.io/badge/License-MIT%20%2F%20APSL%202.0-0F172A?style=flat-square&labelColor=1E293B&color=475569)](LICENSE)

<p>
  <a href="README.md">简体中文</a> &nbsp;·&nbsp;
  <strong>English</strong> &nbsp;·&nbsp;
  <a href="docs/ARCHITECTURE.md">Architecture</a> &nbsp;·&nbsp;
  <a href="docs/HARDWARE_STATUS.md">Hardware Matrix</a> &nbsp;·&nbsp;
  <a href="docs/SUBSYSTEMS.md">Technical Deep-Dives</a> &nbsp;·&nbsp;
  <a href="docs/BUILD_GUIDE.md">Build Guide</a> &nbsp;·&nbsp;
  <a href=".github/SECURITY.md">Security Policy</a>
</p>

</div>

---

## Overview

**`fuxi-ios-xnu`** is a clean-room, full-stack bare-metal operating system port enabling **Xiaomi 13 (`fuxi` / Qualcomm SM8550 Snapdragon 8 Gen 2)** to boot **Darwin 22.5 (`XNU 8796.121.2`)** over UEFI and run a complete native **iOS 16.5 (`20F66`)** userland directly on silicon.

Structured as a **single-source-of-truth flattened codebase**, this repository unifies the XNU kernel patchset, 25+ native SM8550 drivers, a custom Metal graphics stack, Iris v3 hardware video codecs, sub-watt power governance, and full userland services under strict clean-room and non-destructive booting guarantees.

<div align="center">

| Usable Memory | Display Pipeline | Power Governance | Kernel & Driver Coverage | Safety Model |
| :---: | :---: | :---: | :---: | :---: |
| **`~10.1 GB`** | **`120 Hz` OLED DPU** | **`Sub-Watt` Standby** | **`76` Drivers · `13` Subsystems** | **`RAM-Only` Zero-Flash** |
| 12GB LPDDR5X PMAP Map | Direct Scanout · Anti-Snowscreen | PSCI · RPMh · IFPC · Hibern8 | 100-File Unified XNU Patch | Non-Destructive Return to Android |

</div>

---

## System Architecture

<div align="center">
  <img src="docs/assets/architecture.svg" alt="fuxi-ios-xnu Four-Layer System Architecture" width="100%" />
</div>

---

## Key Engineering Pillars

- **Flattened XNU 8796.121.2 Kernel & 10.1 GB Memory Window**: Consolidated single patch ([`xnu/hakios.patch`](xnu/hakios.patch), 100 upstream files) plus custom kernel subsystems ([`xnu/files/`](xnu/files/)), expanded PMAP/VM allocation exposing ~10.1 GB RAM on 12 GB hardware, Clutch/Work-Interval scheduling, and ARM64 hardware SHA-256 / zero-copy assembly routines.
- **120 Hz Direct DPU Scanout & Anti-Snowscreen Synchronization**: Native 120 Hz VSync scanout with HDR10/P010 metadata in [`MiniIOMobileFramebuffer.cpp`](xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp), paired with serialized `mmcx`/RPMh/DDR wake-rail sequencing to eliminate DSI0 PHY/PLL desync snowscreen artifacts across rapid sleep/wake cycles.
- **Adreno 740 GPU, Custom Metal Stack & Iris v3 VPU**: Sub-Po2 BO memory pooling and lock-free background GPU throttling (`drivers/gpu/`), custom userland Metal frontend, M5 AIR compiler, and Adreno 740 PM4 backend (`userland/src/az_metal_*`), alongside zero-copy Iris v3 HFI Gen2 video decode/encode (`drivers/video/hakios.fuxi_vdec.c`).
- **Sub-Watt Full-Stack Power Management**: Coordinated CPU PSCI retention, GICv3 wake convergence, RPMh DRV2 rail/DDR floor scaling, Adreno GX-IFPC, UFS 4.0 Auto-Hibern8, OLED standby quiesce, FTM5 touch sense-off, PCIe0 ASPM L1, and live battery current telemetry.
- **Complete Ecosystem, Authentication & Safe Return**: WCN7850 Wi-Fi 7 (160 MHz) & Bluetooth, Snapdragon X70 5G + IPA v5.5, persistent VPN fixes, clean-room Apple ID / FairPlay / Anisette / App Store bridge (`components/apple-id/`, `tools/sapd/`), Sileo Rootless tweak loader with zero-spinner respring (`userland/src/rootless/`), and lockscreen Passcode / front-camera Face ID architecture (`userland/src/auth/`).

---

## Quick Verification & Build

> [!IMPORTANT]
> **Clean-Room Boundary**: This repository stores **zero** proprietary Apple IPSW/DSC binaries, Qualcomm/Xiaomi vendor firmware blobs (`.mbn` / `.bin` / `.fd`), compiled boot images (`.img` / `.apfs`), or device logs. Extract required firmware read-only from your own hardware and verify checksums locally.

> [!CAUTION]
> **Non-Destructive Booting Only**: Always boot via RAM-resident `fastboot boot`. Never run `fastboot flash` against stock Android partitions. Rebooting restores stock Android cleanly.

```bash
# 1. Run static driver & configuration gates
python3 tools/drivers-check.py
python3 tools/hakios-config.py defconfig fuxi
python3 tools/hakios-config.py check

# 2. Apply unified XNU patchset and compile kernel
./xnu/apply.sh
make fuxi_defconfig
make kernel

# 3. Build userland & package a RAM-only fastboot image
./userland/build.sh
python3 devices/fuxi/pack.py \
  --uefi /path/to/uefi-fuxi \
  --unixnu /path/to/UniXNU \
  --firmware /path/to/SILICIUM_UEFI.fd \
  --trust /path/to/firmware.trust.json \
  --loader xnuloader/loader-fuxi.efi \
  --kernel hakios-kernel \
  --torch 3 \
  --vdec 1 \
  --output /path/to/fuxi-open.img

fastboot boot /path/to/fuxi-open.img
```

See [`docs/BUILD_GUIDE.md`](docs/BUILD_GUIDE.md), [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md), and [`docs/SUBSYSTEMS.md`](docs/SUBSYSTEMS.md) for complete documentation.

---

## Licensing & Attribution

- XNU kernel patches and Darwin-derived files are licensed under **Apple Public Source License 2.0 ([`LICENSE.APSL`](LICENSE.APSL))**.
- Original drivers, userland components, and build tooling are licensed under **MIT ([`LICENSE`](LICENSE))**.
- Third-party notices and compliance policies are documented in [`NOTICE`](NOTICE), [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md), [`LEGAL.md`](LEGAL.md), and [`COMPLIANCE.md`](COMPLIANCE.md).
- This project is an independent operating system & systems architecture research effort and is not affiliated with Apple Inc., Qualcomm Technologies, or Xiaomi Corporation.
