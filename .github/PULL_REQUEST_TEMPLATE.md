## Summary

- **Subsystem**: <!-- Kernel / PMAP / DPU / Adreno GPU / Metal / Iris VPU / UFS / Power / Wi-Fi / Modem / Userland / UEFI -->
- **Changes**:

## Verification

- [ ] `python3 tools/drivers-check.py` passes
- [ ] `python3 tools/hakios-config.py defconfig fuxi && python3 tools/hakios-config.py check` passes
- [ ] No proprietary binaries, firmware blobs (`.mbn`/`.bin`/`.fd`), IPSW data, build artifacts, or logs added
- [ ] Verified RAM-only `fastboot boot` safety (zero stock partition writes)
