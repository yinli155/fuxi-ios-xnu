#!/bin/bash
# Fetch Linux 7.0.14 (sha256-checked, same archive as tools/mk-ath11k.sh) and unpack, for reference only,
# the WCN7850 driver (ath12k), MHI, and the Qualcomm PCIe controller/PHY drivers.
set -euo pipefail
B=/mnt/e/ios2/hakios-xnu-kernel/xnu-deps/build/ath11k
R=/mnt/e/ios2/hakios-xnu-kernel/xnu-deps/build/ath12k-ref
V=7.0.14
SHA=de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98
mkdir -p "$B"
cd "$B"
[ -f linux-$V.tar.xz ] || curl -sL --fail -o linux-$V.tar.xz https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-$V.tar.xz
echo "$SHA  linux-$V.tar.xz" | sha256sum -c -
rm -rf "$R"
mkdir -p "$R"
tar xJf linux-$V.tar.xz -C "$R" --strip-components=1 \
    linux-$V/drivers/net/wireless/ath/ath12k \
    linux-$V/drivers/bus/mhi \
    linux-$V/include/linux/mhi.h \
    linux-$V/drivers/pci/controller/dwc/pcie-qcom.c \
    linux-$V/drivers/pci/controller/dwc/pcie-designware.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-pcie.c
find "$R" -type f | wc -l
ls "$R/drivers/net/wireless/ath/ath12k"
wc -l "$R"/drivers/net/wireless/ath/ath12k/*.c | tail -1
grep -n -i -E 'wcn7850|0x1107' "$R/drivers/net/wireless/ath/ath12k/pci.c" | head -20
