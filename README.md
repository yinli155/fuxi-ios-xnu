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
  <strong>简体中文</strong> &nbsp;·&nbsp;
  <a href="README.en.md">English</a> &nbsp;·&nbsp;
  <a href="docs/ARCHITECTURE.md">系统架构</a> &nbsp;·&nbsp;
  <a href="docs/HARDWARE_STATUS.md">硬件支持矩阵</a> &nbsp;·&nbsp;
  <a href="docs/SUBSYSTEMS.md">核心专题白皮书</a> &nbsp;·&nbsp;
  <a href="docs/BUILD_GUIDE.md">构建与启动手册</a> &nbsp;·&nbsp;
  <a href=".github/SECURITY.md">安全策略</a>
</p>

</div>

---

## 项目定位

**`fuxi-ios-xnu`** 是面向 **小米 13 (`fuxi` / Qualcomm SM8550 Snapdragon 8 Gen 2)** 的洁净室全栈裸机移植工程，直接在 ARM64 硬件上通过 UEFI 引导 **Darwin 22.5 (`XNU 8796.121.2`)** 内核并运行完整的原生 **iOS 16.5 (`20F66`)** 系统环境。

本仓库以**单一真相源码树（Single-Source-of-Truth）**组织全部内核补丁、25+ SM8550 原生硬件驱动、自研 Metal 图形栈、硬件视频编解码、亚瓦级电源管理及完整用户态服务，无历史补丁堆叠，并严格恪守**零闭源固件、零分区改写**的工程安全与合规边界。

<div align="center">

| 可用物理内存 | 显示合成管线 | 电源管理架构 | 驱动与内核覆盖 | 双系统安全模型 |
| :---: | :---: | :---: | :---: | :---: |
| **`~10.1 GB`** | **`120 Hz` OLED DPU** | **`Sub-Watt` 亚瓦级待机** | **`76` 驱动 · `13` 子系统** | **`RAM-Only` 零刷写** |
| 12GB LPDDR5X PMAP 扩展 | 硬件直扫 · 防雪花屏同步 | PSCI · RPMh · IFPC · Hibern8 | 100 文件展平 XNU 统一补丁 | `fastboot boot` 无损回 Android |

</div>

---

## 系统全景架构

<div align="center">
  <img src="docs/assets/architecture.svg" alt="fuxi-ios-xnu Four-Layer System Architecture" width="100%" />
</div>

---

## 核心工程特性

### 1. XNU 8796.121.2 内核与 10.1 GB 大内存子系统
- **展平统一补丁**：全部上游 Apple XNU 改造汇总为单一 [`xnu/hakios.patch`](xnu/hakios.patch)（100 个文件），配合 [`xnu/files/`](xnu/files/) 维护自研内核模块与导出头。
- **10.1 GB 物理内存暴露**：贯通 UEFI 内存映射（[`uefi_loader_maxram_patch.py`](devices/fuxi/patches/uefi_loader_maxram_patch.py)）、`arm_vm_init.c`、`pmap_data.c/h`、`vm_pageout.c` 与后台回收策略，释放 12GB LPDDR5X 硬件红利，大幅减少重度多任务后台重载。
- **实时调度与硬件指令路径**：整合 Clutch/Work-Interval 调度、SM8550 EPSS 帧截止频率协同，以及 ARM64 汇编级内存零拷贝与 SHA-256 硬件加速。

### 2. 120Hz OLED 硬件直扫与防雪花屏根治
- **零拷贝 DPU 合成**：[`MiniIOMobileFramebuffer.cpp`](xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp) 与 [`MiniIOSurface.cpp`](xnu/files/iokit/Kernel/MiniIOSurface.cpp) 实现原生 120Hz VSync 直扫、HDR10/P010 色彩元数据与录屏双路输出防闪烁。
- **DSI0 / MMCX 竞态消除**：对亮灭屏与相机退场时的 `mmcx` 轨压、DDR 动态投票与 `hakios_rpmh_standby_ensure_awake()` 实施加锁序列化与稳压建立保护，根除高频切换与长时暗屏唤醒后的紫蓝彩噪雪花屏。详见 [核心专题白皮书](docs/SUBSYSTEMS.md)。

### 3. Adreno 740 GPU、自研 Metal 全栈与 Iris v3 VPU
- **内核 GPU 与 BO 池治理**：[`hakios.fuxi_adreno.c`](drivers/gpu/hakios.fuxi_adreno.c) 与 [`hakios.gpu.cpp`](drivers/gpu/hakios.gpu.cpp) 提供 Sub-Po2 BO 缓冲池、无锁后台 GPU 限流与渐进式等待退避，避免连续内核虚拟地址碎片导致的 OOM。
- **自研用户态 Metal 渲染栈**：涵盖前端路由与命令流编码（`userland/src/az_metal_frontend/`）、M5 AIR 着色器编译器（`userland/src/az_metal_compiler/`）、Adreno 740 PM4 后端（`userland/src/az_metal_backend/`）及 `hakios-metal/` 测试固件库。
- **Iris v3 硬件视频编解码**：[`hakios.fuxi_vdec.c`](drivers/video/hakios.fuxi_vdec.c) 提供 SM8550 HFI Gen2 硬件解码零拷贝池（ZC16）与编码绑定，通过 VideoToolbox 桥接支撑主流流媒体 4K/HDR 硬解。

### 4. 亚瓦级全链路电源管理
- 协同 **CPU PSCI Retention**、**GICv3 唤醒源收敛**、**RPMh DRV2 轨压/DDR 压底**、**Adreno GX-IFPC**、**UFS 4.0 Auto-Hibern8**、**OLED DCS 0x28 休眠**、**FTM5 Touch Sense-Off**、**PCIe0 ASPM L1** 及音频功放空闲休眠，实现极低暗屏待机功耗与稳定温控，并支持内核电量计到用户态的实时毫安级观测桥接。

### 5. 完整日常生态、安全认证与无损返回
- **通信与网络**：WCN7850 Wi-Fi 7（40/80/160MHz 宽频带与速率/MCS 解析）、蓝牙、Snapdragon X70 5G 基带 + IPA v5.5，以及 `nehelper`/`profiled` VPN 隧道持久化修复。
- **Apple ID 与 App Store 桥接**：[`components/apple-id/`](components/apple-id/) 与 Go 服务 [`tools/sapd/`](tools/sapd/) 提供洁净室 Anisette、FairPlay 桥接、SCInfo VFS 与 SMS 2FA 支持。
- **Rootless 生态与认证体系**：[`userland/src/rootless/`](userland/src/rootless/) 支撑 Sileo Rootless 插件加载与无阻塞零菊花 Respring；[`userland/src/auth/`](userland/src/auth/) 提供与 `MiniAppleKeyStore` 对齐的锁屏密码核验核心与前置视觉人脸识别（Face ID）算法框架。

---

## 硬件与子系统支持矩阵

| 子系统 | 目标硬件 / 能力 | 状态 | 权威源码位置 |
| --- | --- | :---: | --- |
| CPU / SMP / 中断 | SM8550 Kryo 8 核 (1+4+3) · GICv3 · PSCI SMP | `Supported` | `xnu/files/osfmk/arm64/` · `xnu/hakios.patch` |
| 物理内存 | 12GB LPDDR5X -> ~10.1GB XNU 可用内存 | `Supported` | `xnu/hakios.patch` · `devices/fuxi/patches/` |
| 显示 / 合成 | 1080x2400 120Hz OLED · DPU 直扫 · HDR10 · 防雪花屏 | `Supported` | `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp` |
| GPU / Metal | Adreno 740 · GMU/SMMU · 自研 Metal 栈 · EAGL | `Supported` | `drivers/gpu/` · `userland/src/az_metal_*` |
| 视频 VPU | Iris v3 硬解 (H.264/HEVC/HDR ZC16) · 硬编绑定 | `Supported` | `drivers/video/` · `xnu/files/bsd/sys/hakios.vdec.h` |
| 存储 / 文件系统 | UFS 4.0 原生存储 · Auto-Hibern8 · 内置 APFS | `Supported` | `drivers/storage/` · `xnu/files/bsd/miscfs/apfs/` |
| Wi-Fi / 蓝牙 | WCN7850 PCIe · Wi-Fi 7 (160MHz) · Bluetooth | `Supported` | `drivers/wifi/` · `wifi/` · `drivers/bluetooth/` |
| 蜂窝 / VPN | X70 MPSS · IPA v5.5 · QMI/NAS 5G · 持久化 VPN | `Supported` | `drivers/modem/` · `drivers/net/` · `userland/src/auth/` |
| 音频 / 传感器 | ADSP 音频通道 · 功放休眠 · SSC 传感器路由 | `Supported` | `drivers/audio/` · `xnu/files/bsd/dev/hakios.fuxi_sensors.h` |
| 相机 / 触控 / 震动 | 前后摄通道 · 闪光灯 · FTM5 120Hz 重采样 · 线性马达 | `Supported` | `drivers/camera/` · `drivers/input/` · `drivers/haptic/` |
| 电源 / 温控 | RPMh DRV2 · EPSS CPUFreq · 亚瓦级待机 · 电量计 | `Supported` | `drivers/power/` · `drivers/core/` |
| 生态与认证 | Apple ID / App Store · Sileo Rootless · Passcode / Face ID | `Supported` | `components/apple-id/` · `tools/sapd/` · `userland/src/` |
| 引导与双系统 | Mu-Silicium UEFI · Embedded Loader · 无损返回 Android | `Supported` | `xnuloader/` · `xnu/files/osfmk/arm64/loader_return.c` |

完整逐项参数与启动项说明见 [`docs/HARDWARE_STATUS.md`](docs/HARDWARE_STATUS.md)。

---

## 仓库目录结构

<details open>
<summary><strong>点击展开 / 折叠完整目录树</strong></summary>

```text
fuxi-ios-xnu/
├── .github/                    # GitHub Actions CI 洁净室门禁、安全策略与 Issue/PR 模板
├── xnu/                        # 展平后的 XNU 8796.121.2 统一补丁 (hakios.patch)、自研文件 (files/) 与 apply/export 脚本
├── drivers/                    # 按 13 个子系统分类的 76 个内核驱动文件与映射表 (drivers/map)
├── userland/                   # 用户态构建、launchd 编排 (mkjobs.py)、配置 (conf/) 与模块化源码
│   ├── conf/                   # inject.conf、az_metal.conf、com.hakios.jb.pkgd.plist
│   ├── src/az_metal_*/         # 自研 Metal 前端、M5 编译器、Adreno 740 后端及主机单测
│   ├── src/auth/               # 锁屏密码 (Passcode)、前置视觉 Face ID 与 VPN 持久化模块
│   ├── src/rootless/           # Sileo Rootless 插件加载器、hakios-jb-pkgd、idroid-pkgclient
│   └── src/overlays/           # 录屏捕获、FBO 防护、App Store 适配、VDEC 缩放、触控重采样
├── components/apple-id/        # Apple ID / FairPlay / Anisette / App Store 洁净室桥接源码与文档
├── hakios-metal/               # Metal / AIR 着色器 IR 工具与测试固件
├── xnuloader/                  # ARM64 UEFI Darwin 引导加载器与身份生成工具
├── devices/fuxi/               # 小米 13 (fuxi) 启动参数、打包器 (pack.py) 与 UEFI/DT 补丁 (patches/)
├── wifi/                       # WCN7850 / ath12k 协议栈适配层与补丁
├── tools/                      # 驱动门禁 (drivers-check.py)、配置校验 (hakios-config.py)、APFS 工具与 sapd
├── automation/                 # 27 个精选可复用构建、固件准备、QEMU 回归与 USB 串口日志脚本
├── a740-loop/                  # Adreno 740 PM4 秒级硬件验证闭环工具
├── configs/                    # 内核与设备配置模板
├── qemu/                       # QEMU 虚拟化冒烟测试脚本
├── sysimage/                   # 用户态根文件系统解包与准备脚手架
├── xnu-deps/                   # XNU 交叉编译宿主依赖脚手架
└── docs/                       # 架构白皮书、硬件矩阵、专题深度文档与构建手册
```

</details>

---

## 快速验证与构建

> [!IMPORTANT]
> **洁净室合规边界**：本仓库**不包含任何 Apple 闭源镜像（IPSW / DSC）、高通或小米闭源固件二进制（`.mbn` / `.bin` / `.fd`）、打包镜像（`.img` / `.apfs`）或个人设备日志**。构建前须从自有设备只读提取对应固件并在本地核验哈希。

> [!CAUTION]
> **非破坏性启动原则**：真机引导严格采用内存临时启动（`fastboot boot`），**切勿使用 `fastboot flash` 刷写任何手机原生分区**。重启设备即可无损返回原生 Android。

### 1. 运行静态门禁与设备配置校验

```bash
python3 tools/drivers-check.py
python3 tools/hakios-config.py defconfig fuxi
python3 tools/hakios-config.py check
```

### 2. 应用 XNU 补丁树并编译内核

```bash
./xnu/apply.sh
make fuxi_defconfig
make kernel
```

### 3. 编译用户态与打包临时启动镜像

```bash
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

更完整的宿主工具链安装、本地固件提取与故障排查流程请参阅 [`docs/BUILD_GUIDE.md`](docs/BUILD_GUIDE.md)。

---

## 开源许可与致谢

- **`xnu/` 补丁及 Darwin 派生源码**：遵循 **Apple Public Source License 2.0 ([`LICENSE.APSL`](LICENSE.APSL))**。
- **原创驱动、用户态模块与工具链**：遵循 **MIT License ([`LICENSE`](LICENSE))**。
- 第三方许可、合规审计与法律声明详见 [`NOTICE`](NOTICE)、[`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md)、[`LEGAL.md`](LEGAL.md) 与 [`COMPLIANCE.md`](COMPLIANCE.md)。
- 致谢 HakiOS、Mu-Silicium 及开源 ARM64 Darwin / Freedreno 社区在底层引导与图形研究领域的奠基工作。
- 本项目仅用于操作系统内核、ARM64 异构驱动与系统架构研究，与 Apple Inc.、Qualcomm Technologies 或 Xiaomi Corporation 无任何隶属关系。
