# 小米 13 (`fuxi` / SM8550) 硬件与功能支持矩阵

本文档汇总当前仓库主树中所有已整合硬件驱动与系统模块的状态及源码定位。

## 1. 硬件外设支持状态

| 类别 | 硬件模块 | 状态 | 主要源码文件 |
| --- | --- | --- | --- |
| CPU / 中断 | Kryo 8 核 (1x X3 + 4x Perf + 3x Eff)、PSCI SMP、GICv3 | 完整支持 | `xnu/files/osfmk/arm64/psci_smp.c`、`gic_v3_irq.c`、`xnu/hakios.patch` |
| 内存 | 12GB LPDDR5X（XNU 暴露约 10.1GB 可用内存） | 完整支持 | `xnu/hakios.patch` (`arm_vm_init.c`/`pmap*.c`/`vm_pageout.c`)、`devices/fuxi/patches/uefi_loader_maxram_patch.py` |
| 调频与供电 | SM8550 EPSS CPUFreq、RPMh DRV2、DDR 动态投票 | 完整支持 | `drivers/power/hakios.cpufreq.c`、`drivers/power/hakios.fuxi_rpmh.c` |
| 显示与 DPU | 1080x2400 120Hz OLED、DPU 直扫、HDR10/P010、防雪花屏 | 完整支持 | `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`、`MiniIOSurface.cpp`、`hakios_r959_k64_snowscreen.h` |
| GPU | Adreno 740 (GMU + SMMU + BO Pool + GX-IFPC) | 完整支持 | `drivers/gpu/hakios.fuxi_adreno.c`、`drivers/gpu/hakios.gpu.cpp` |
| 视频 VPU | Iris v3 硬件视频解码 (H.264/HEVC/HDR) + 编码绑定 | 完整支持 | `drivers/video/hakios.fuxi_vdec.c`、`xnu/files/bsd/sys/hakios.vdec.h`、`xnu/files/bsd/dev/hakios.fuxi_venc_bind.inc` |
| 存储 | UFS 4.0 原生块驱动、Auto-Hibern8、内置 APFS | 完整支持 | `drivers/storage/hakios.ufs.c`、`hakios.ufshc.c`、`hakios.apfs_check.c`、`xnu/files/bsd/miscfs/apfs/` |
| Wi-Fi | Qualcomm WCN7850 PCIe / Wi-Fi 7 (40/80/160MHz) | 完整支持 | `drivers/wifi/hakios.fuxi_pcie.c`、`hakios.fuxi_wifi.c`、`hakios.apple80211.c`、`wifi/` |
| 蓝牙 | Qualcomm WCN7850 Bluetooth | 完整支持 | `drivers/bluetooth/hakios.fuxi_bt.c`、`drivers/bluetooth/hakios.bt.c` |
| 蜂窝网络 | Snapdragon X70 MPSS + IPA v5.5 + QMI/NAS 5G | 完整支持 | `drivers/modem/hakios.mpss.c`、`hakios.ipa.c`、`drivers/net/hakios.net.c` |
| 音频 | ADSP 音频通道、扬声器/功放、空闲休眠 | 完整支持 | `drivers/audio/hakios.adsp.c`、`hakios.fuxi_audio.c` |
| 传感器 | Qualcomm SSC (ADSP Sensing Hub) | 完整支持 | `xnu/files/bsd/dev/hakios.fuxi_sensors.h`、`ssc_route.h` |
| 相机与闪光灯 | 后置/前置摄像头通道、Torch 闪光灯控制 | 完整支持 | `drivers/camera/hakios.fuxi_camera.c`、`hakios.torch.c`、`devices/fuxi/patches/camera_dt_patch.py` |
| 触控、按键与震动 | FTM5 触控 + 120Hz 重采样、侧键唤醒、线性马达 | 完整支持 | `drivers/input/hakios.fuxi_touch.c`、`hakios.buttons.c`、`drivers/haptic/hakios.fuxi_haptic.c` |
| 电池与温控 | 电量计、实时电流桥接、温控节流 | 完整支持 | `drivers/power/hakios.battery.c`、`hakios.battery.cpp`、`hakios.thermal.c` |

## 2. 系统与用户态核心能力

| 模块 | 能力摘要 | 主要源码位置 |
| --- | --- | --- |
| 自研 Metal 图形栈 | Metal 前端/命令流、M5 编译器、Adreno 740 后端、内存回收 | `userland/src/az_metal_{frontend,compiler,backend}/`、`hakios-metal/` |
| 桌面与交互 | SpringBoard 120Hz、灵动岛、应用库毛玻璃、帧节拍与录屏保护 | `userland/src/inject_sb.c`、`inject_app.c`、`userland/src/overlays/` |
| 媒体与兼容层 | VideoToolbox 硬件桥接、OpenH264 兜底、App 兼容性注入 | `userland/src/inject_media_kit.m`、`hakios_openh264_vt.cpp`、`userland/src/overlays/` |
| Apple ID / 商店 | FairPlay / Anisette / SCInfo VFS / SMS 2FA / App Store 桥接 | `components/apple-id/`、`tools/sapd/`、`userland/src/sapd_stage.m` |
| Rootless 越狱生态 | Sileo Rootless 插件加载、`hakios-jb-pkgd`、无阻塞 Respring | `userland/src/rootless/`、`userland/conf/com.hakios.jb.pkgd.plist` |
| VPN 与网络代理 | `nehelper`/`profiled` 持久化隧道修复与端到端探测工具 | `userland/src/auth/src/inject_vpn_fix_r959.m`、`hakios_vpn_ops.c`、`vpn_e2e_probe.m` |
| 锁屏密码与 Face ID | Passcode 密钥袋核验核心 + 前置视觉人脸识别算法模块与测试 | `userland/src/auth/src/hakios_auth_core.c`、`hakios_face_algo.c`、`inject_auth_r959.m` |
| 安全双启动 | UEFI 嵌入式加载与关机/定时无损返回原生 Android | `xnuloader/loader.c`、`xnu/files/osfmk/arm64/loader_return.c` |
