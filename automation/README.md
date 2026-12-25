# 自动化构建与验证脚本 (`automation/`)

本目录保留面向小米 13 (`fuxi` / SM8550) 的通用、可复用构建、固件准备、打包与真机验证脚手架。所有一次性调试及历史版本临时脚本均已移除。

## 脚本分类

| 类别 | 脚本 | 用途 |
| --- | --- | --- |
| 依赖获取与环境检查 | `chk-toolchain.sh`、`fetch-xnu-deps.ps1`、`fetch-fuxi-firmware-deps.ps1`、`fetch-darwin-20f66.ps1`、`fetch-ath12k-ref.sh`、`fetch-sm8550-clk-ref.sh` | 检查交叉编译工具链并拉取构建依赖与参考源 |
| 内核、固件与图形构建 | `build-fuxi-kernel.sh`、`build-fuxi-firmware.sh`、`build-fuxi-embedded-loader.sh`、`build-fuxi-mesa-gl.sh`、`build-fuxi-qemu.sh`、`build-var-store.sh`、`link-fuxi-adreno-xnu.py` | 编译 XNU 内核、UEFI 固件、嵌入式 Loader、Mesa GL 与 QEMU |
| 根文件系统与签名准备 | `prepare-darwin-20f66.sh`、`prepare-fuxi-apfs-bootstrap.sh`、`prepare-fuxi-gmu.py`、`prepare-fuxi-pesign.sh`、`enable-fuxi-ddr12.py`、`enable-fuxi-eight.py`、`fix_codesign.py`、`resolve_dsc.py` | 解包与准备 iOS 16.5 用户态、APFS 引导卷、12GB 内存/8 核配置及 UEFI 签名 |
| 打包、仿真与日志验证 | `pack-fuxi-embedded-image.sh`、`verify-fuxi-image.py`、`run-open-qemu.sh`、`usb-serial-log.ps1`、`read-fuxi-usb-log.py` | 打包临时 `fastboot boot` 镜像、校验镜像结构、QEMU 启动及 USB 串口日志采集 |
