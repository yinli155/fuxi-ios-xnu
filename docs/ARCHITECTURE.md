# fuxi-ios-xnu 系统架构文档

本文档说明小米 13 (`fuxi` / Qualcomm SM8550) 裸机运行原生 iOS 16.5 / Darwin XNU `8796.121.2` 的整体软件架构、关键技术机制及对应源码位置。

---

## 1. 引导链与无损双系统返回

- **UEFI 引导与内存拓扑**：通过 Mu-Silicium UEFI 启动自定义 ARM64 加载器 [`xnuloader/loader.c`](../xnuloader/loader.c)，结合 [`devices/fuxi/patches/uefi_loader_maxram_patch.py`](../devices/fuxi/patches/uefi_loader_maxram_patch.py) 与 [`devices/fuxi/patches/uefi_cold_quiesce_patch.py`](../devices/fuxi/patches/uefi_cold_quiesce_patch.py) 完成硬件静默初始化、大内存窗口映射及信任校验。
- **无损返回原生 Android**：通过 [`xnu/files/osfmk/arm64/loader_return.c`](../xnu/files/osfmk/arm64/loader_return.c) 与定时/关机回收钩子（`loader_return_after`），在退出或关机前安全关闭 DMA/UFS/PCIe/GPU 外设并落盘状态，重启即无缝回到手机原生 Android 系统。

---

## 2. XNU 8796.121.2 内核与 10.1GB 物理内存

- **统一内核补丁**：所有对上游 Apple XNU 8796.121.2 的修改均展平汇聚至 [`xnu/hakios.patch`](../xnu/hakios.patch)（共 100 个上游文件），自有内核扩展与头文件位于 [`xnu/files/`](../xnu/files/)。
- **10.1GB 可用内存**：在 `arm_vm_init.c`、`pmap_data.c/h`、`pmap.c`、`vm_pageout.c` 与 `hakios_r956_k62_maxram.h` 中扩展 12GB LPDDR5X 的物理内存池与 PMAP 布局，显著缓解多任务与应用后台重载压力，并配合 `kern_memorystatus.c`、`vfs_cluster.c` 与 `hakios_r955_k60_mem_reclaim.h` 优化内存回收与后台冻结策略。
- **调度与实时性**：结合 `sched_prim.c`、`sched_clutch.c`、`work_interval.c` 及 `drivers/power/hakios.cpufreq.c` 协调 SM8550 大中小核频率与帧截止时间（Frame Deadline），同时在 `machine_routines_asm.s` 与 `sha256_compress_arm64.s` 中提供 ARM64 硬件加速路径。

---

## 3. 120Hz DPU 直扫与防雪花屏根治机制

- **硬件直扫与零拷贝合成**：[`xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`](../xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp) 与 [`MiniIOSurface.cpp`](../xnu/files/iokit/Kernel/MiniIOSurface.cpp) 实现 SM8550 DPU 多图层硬件直扫、120Hz VSync 节拍控制、HDR/P010 色彩元数据支持、灵动岛与录屏双路输出防闪烁，以及高刷滑动场景的前景缓存保护。
- **偶发雪花屏根治（DSI0 / MMCX / RPMh 并发竞态消除）**：
  - 针对暗屏唤醒时因 `mmcx` 轨压跌落、稳压建立不足以及 `hakios_rpmh_standby_ensure_awake()` 与动态 DDR 投票并发导致的 DSI0 PHY/PLL 失锁彩噪（雪花屏），在 `hakios_r959_k64_snowscreen.h`、`MiniIOMobileFramebuffer.cpp`、`hakios.cpufreq.c`、`hakios.fuxi_camera.c` 中实施：
    1. 亮灭屏轨压切换加锁序列化，杜绝陈旧暗屏票覆盖唤醒请求；
    2. 唤醒路径同步恢复 `MC0/SH0/ACV` 与 `mmcx` 安全压阶并确保稳压建立时序；
    3. 相机退场与高频亮灭屏边界时序保护，确保连续压力切换与长时暗屏唤醒零彩噪。

---

## 4. Adreno 740 GPU、自研 Metal 栈与 Iris v3 VPU

- **内核 GPU 驱动与 BO 内存池**：[`drivers/gpu/hakios.fuxi_adreno.c`](../drivers/gpu/hakios.fuxi_adreno.c) 与 [`drivers/gpu/hakios.gpu.cpp`](../drivers/gpu/hakios.gpu.cpp) 集成渐进式等待退避、无锁 `task_is_gpu_denied` 后台限流、多级 Sub-Po2 BO 缓冲池（避免连续内核 VA 碎片 OOM）以及可控 D-Cache 同步策略。
- **自研 Metal 用户态全栈**：
  - [`userland/src/az_metal_frontend/`](../userland/src/az_metal_frontend/)：Metal API 路由、设备/命令队列/资源封装与命令流编码；
  - [`userland/src/az_metal_compiler/`](../userland/src/az_metal_compiler/)：M5 着色器编译与管线桥接；
  - [`userland/src/az_metal_backend/`](../userland/src/az_metal_backend/)：Adreno 740 执行队列、PM4 渲染与自测套件；
  - [`hakios-metal/`](../hakios-metal/)：AIR 着色器 IR 解析与测试固件库。
- **Iris v3 硬件视频编解码**：[`drivers/video/hakios.fuxi_vdec.c`](../drivers/video/hakios.fuxi_vdec.c) + [`xnu/files/bsd/sys/hakios.vdec.h`](../xnu/files/bsd/sys/hakios.vdec.h) + `hakios.fuxi_venc_bind.inc` 实现 SM8550 Iris v3 硬解零拷贝缓冲池（ZC16）及编码绑定，用户态通过 `inject_media_kit.m`、`hakios_openh264_vt.cpp` 与 `userland/src/overlays/hakios_vdec_ms_scaler.h` 对接 VideoToolbox。

---

## 5. 亚瓦级待机与全栈电源管理

覆盖 CPU、SoC 总线、GPU、存储、显示、通信与音频全链路的协同节能架构（主要位于 `drivers/power/`、`xnu/files/osfmk/arm64/`、`drivers/storage/`、`drivers/wifi/`、`drivers/modem/`）：
- **CPU / SoC**：PSCI Retention 浅/深休眠、GICv3 唤醒源收敛、RPMh DRV2 轨压与 DDR/ACV/CE0/VDEC 最低频压底；
- **外设休眠**：Adreno GX-IFPC 带宽归零、UFS 4.0 Auto-Hibern8、OLED DCS 0x28 + DPU AutoRefresh 暂停、FTM5 触控 Sense-Off、PCIe0 ASPM L1、音频功放/麦克风空闲休眠以及 BT/ADSP/MPSS/Thermal 唤醒抑制；
- **实时功耗监控**：内核电量计与电流桥接（`hakios.battery.c/cpp`、`hakios_r956_k61_pwr_hud.h`）配合用户态 `cthermes_bridge_policy.h` 提供实时毫安级功耗观测。

---

## 6. 网络通信、Apple ID 桥接、Rootless 生态与锁屏认证

- **网络与通信**：WCN7850 PCIe/Wi-Fi 7（支持 40/80/160MHz 宽频带与 2402Mbps 速率/MCS 解析，见 `drivers/wifi/hakios.apple80211.c`）与 Snapdragon X70 5G 基带 + IPA v5.5（`drivers/modem/`），配合 `userland/src/auth/src/inject_vpn_fix_r959.m`、`hakios_vpn_ops.c` 与 `vpn_e2e_probe.m` 保障第三方 VPN 代理持久化与流量稳定。
- **Apple ID / App Store 桥接**：[`components/apple-id/`](../components/apple-id/)（`inject_store26.m`、`redwood_anisetted.mm`、`redwood_fpdec.c`）与 [`tools/sapd/`](../tools/sapd/)（Go 实现的 Anisette 仿真、SCInfo VFS 与 SMS 2FA 支持）共同打通登录与商店流程。
- **Sileo Rootless 与无阻塞 Respring**：[`userland/src/rootless/`](../userland/src/rootless/) 提供 Rootless 插件加载策略（`libhakios_tweaks.c`）、后台守护 `hakios-jb-pkgd.m` 与包客户端 `idroid-pkgclient.c`，保障 Sileo / TrollStore / 越狱插件稳定加载及 `sbreload` 零菊花秒级恢复。
- **锁屏密码与前置视觉 Face ID 架构**：[`userland/src/auth/`](../userland/src/auth/) 封装了基于 `MiniAppleKeyStore.cpp` 对齐的锁屏密码核验核心（`hakios_auth_core.c`、`hakios_auth_mkb_mc.m`）、前置摄像头视觉人脸特征比对算法（`hakios_face_algo.c`）以及独立宿主测试套件。
