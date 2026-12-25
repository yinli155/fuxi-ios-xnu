# Security Policy

## Scope & Non-Destructive Design Guarantee

`fuxi-ios-xnu` is designed strictly for RAM-resident bare-metal booting (`fastboot boot`) on unlocked Xiaomi 13 (`fuxi` / SM8550) developer hardware:

- **Zero Partition Flashing**: Stock Android partitions (`boot`, `init_boot`, `vendor_boot`, `super`, `modem`, `persist`, etc.) are never modified by build or boot tooling.
- **Controlled Hardware Quiesce & Return**: Kernel shutdown and loader-return paths (`xnu/files/osfmk/arm64/loader_return.c`) quiesce active DMA/PCIe/UFS/GPU engines before returning control, preserving stock Android integrity across reboots.
- **Clean-Room Source Boundary**: This repository contains zero proprietary Apple IPSW/DSC images, zero vendor firmware binaries (`.mbn`, `.bin`, `.fd`), and zero personal credentials or device logs.

## Reporting a Security or Hardware-Safety Issue

If you discover a memory-safety flaw, DMA/SMMU isolation regression, power-rail over-voltage risk, or potential storage-corruption bug:

1. Do **not** open a public issue with unpatched destructive PoCs.
2. Report privately via GitHub Security Advisories for `yinli155/fuxi-ios-xnu` with:
   - Affected subsystem and exact file path;
   - Reproduction conditions and boot arguments;
   - Observed UART/kernel log excerpt (redacting any personal identifiers).
