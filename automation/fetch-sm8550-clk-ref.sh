#!/bin/bash
# Unpack, for reference only, SM8550's clock/reset numbering and PCIe PHY register layouts
# from the same sha256-checked Linux 7.0.14 archive.
set -euo pipefail
B=/mnt/e/ios2/hakios-xnu-kernel/xnu-deps/build/ath11k
R=/mnt/e/ios2/hakios-xnu-kernel/xnu-deps/build/ath12k-ref
V=7.0.14
cd "$B"
echo "de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98  linux-$V.tar.xz" | sha256sum -c -
tar xJf linux-$V.tar.xz -C "$R" --strip-components=1 \
    linux-$V/include/dt-bindings/clock/qcom,sm8550-gcc.h \
    linux-$V/drivers/clk/qcom/gcc-sm8550.c \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-pcs-pcie-v6.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-qserdes-txrx-v6.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-qserdes-com-v6.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-pcs-v6.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp.h \
    linux-$V/drivers/phy/qualcomm/phy-qcom-qmp-common.h || echo "(some optional headers missing)"
H=$R/include/dt-bindings/clock/qcom,sm8550-gcc.h
echo "--- clocks used by pcie0 (gcc ids 0 14 34 36 37 38 40 41 42 43)"
for id in 0 14 34 36 37 38 40 41 42 43; do
    grep -E "^#define GCC_[A-Z0-9_]+[[:space:]]+$id\$" "$H" | head -2 || true
done
echo "--- pcie0 resets"
grep -n -E 'GCC_PCIE_0_(BCR|PHY_BCR|LINK_DOWN_BCR|NOCSR_COM_PHY_BCR)' "$H" || true
echo "--- reset registers"
grep -n -E '\[GCC_PCIE_0_(BCR|PHY_BCR|LINK_DOWN_BCR|NOCSR_COM_PHY_BCR)\]' "$R/drivers/clk/qcom/gcc-sm8550.c" || true
echo "--- gdsc"
grep -n -E 'pcie_0_(gdsc|phy_gdsc) = ' -A3 "$R/drivers/clk/qcom/gcc-sm8550.c" | grep -E 'gdscr|name' | head -6 || true
echo "--- pcie0 branch clocks: name and enable register"
grep -n -E 'static struct clk_branch gcc_(pcie_0_[a-z_]+|ddrss_pcie_sf_qtb_clk|aggre_noc_pcie_axi_clk|cnoc_pcie_sf_axi_clk) = ' -A4 "$R/drivers/clk/qcom/gcc-sm8550.c" | grep -E 'clk_branch gcc|halt_reg|enable_reg' | head -60 || true
