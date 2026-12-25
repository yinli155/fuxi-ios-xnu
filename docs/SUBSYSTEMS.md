# 核心子系统深度技术白皮书 (`docs/SUBSYSTEMS.md`)

本文档针对本工程中最具代表性的高难度系统专题进行底层原理与工程实现拆解。

---

## 专题一：SM8550 120Hz OLED 偶发雪花屏根因与零竞态根治架构

### 1. 问题物理定性
在高频亮灭屏、边界时序唤醒或长时间暗屏待机恢复场景下，Qualcomm SM8550 DSI0 PHY/PLL 可能出现时钟或供电失锁，表现为屏幕短暂或持续出现紫蓝随机彩噪及中线竖纹（雪花屏）。

### 2. 关键根因分析
通过跨层源码与时序审计，定位到导致失锁的核心并发链：
1. **暗屏 `mmcx` 轨压过低且缺少建立延时**：暗屏休眠阶段将 `mmcx` 电压等级拉低至 SVS 边界，唤醒恢复后未等待稳压建立即发起 DSI0 PHY 链路重训；此外相机退场路径存在异步拉低 `mmcx` 的副作用。
2. **RPMh 唤醒与动态 DDR 投票无锁竞态**：`hakios_rpmh_standby_ensure_awake()` 唤醒路径未同步拉起 `MC0`/`SH0`/`ACV` 全量依赖投票，同时异步 `ddr_apply_dynamic_ex()` 中残留的陈旧暗屏票会反杀已触发的亮屏唤醒，导致显示带宽与轨压瞬间跌落。

### 3. 根治方案与源码落点
核心实现位于 `xnu/files/iokit/Kernel/hakios_r959_k64_snowscreen.h`、`MiniIOMobileFramebuffer.cpp`、`drivers/power/hakios.cpufreq.c` 与 `drivers/camera/hakios.fuxi_camera.c`：
- **状态机加锁序列化**：对亮灭屏状态迁移与 RPMh/DDR 投票引入单调代际序号（Generation Stamp）与互斥同步，陈旧暗屏票自动丢弃，杜绝唤醒竞态。
- **唤醒全轨同步与稳压窗口**：唤醒时原子同步恢复 `mmcx`、`MC0`、`SH0`、`ACV` 并执行确定的稳压建立延时，确保 DSI0 PHY/PLL 重训始终运行在合规供电包络内。
- **相机退场隔离**：相机退出不再越权拉低正在亮屏显示的 `mmcx` 轨压。

---

## 专题二：12GB LPDDR5X -> 10.1 GB XNU 物理内存扩展架构

### 1. 制约瓶颈
标准 ARM64 Darwin 引导窗口与默认 XNU `pmap_data` / `arm_vm_init` 布局对非 Apple 硅平台存在保守内存截断，导致 12GB 物理内存仅有部分可供 XNU 页表与用户态分配，高负载多应用切换易触发 Jetsam 杀后台。

### 2. 全栈扩展实现
- **UEFI 与 Loader 内存映射**：[`devices/fuxi/patches/uefi_loader_maxram_patch.py`](../devices/fuxi/patches/uefi_loader_maxram_patch.py) 与 [`xnuloader/loader.c`](../xnuloader/loader.c) 协同暴露完整可用物理内存段并避让外设保留区（ADSP/MPSS/GPU/RPMh 共享区）。
- **XNU PMAP 与 VM 调优**：在 `xnu/hakios.patch`（`arm_vm_init.c`、`pmap.c`、`pmap_data.c/h`、`vm_pageout.c`）及 `xnu/files/osfmk/arm64/hakios_r956_k62_maxram.h` 中扩展页表池容量与内存回收水位，最终稳定向 iOS 16.5 用户态提供约 **10.1 GB** 可用内存。

---

## 专题三：锁屏密码（Passcode）与前置视觉 Face ID 架构

### 1. 分层设计
核心实现位于 [`userland/src/auth/`](../userland/src/auth/) 与内核 [`xnu/files/iokit/Kernel/MiniAppleKeyStore.cpp`](../xnu/files/iokit/Kernel/MiniAppleKeyStore.cpp)：
- **Passcode 密钥袋核验核心（`hakios_auth_core.c/h`、`hakios_auth_mkb_mc.m/h`）**：补齐非 SEP 硬件上 `MobileKeyBag` / `ManagedConfiguration` 与 `MiniAppleKeyStore` 的关键交互契约，支持本地密码设定、错误拒绝、正确解锁及 Respring 持久化。
- **前置视觉人脸特征算法模块（`hakios_face_algo.c/h`）**：面向无 TrueDepth 红外点阵投影器的通用前置摄像头，提供独立可测的视觉特征提取与相似度核验模块，并确保暗屏状态下零前置相机功耗泄漏。
- **宿主单元测试**：内置 `test_r959_auth_core.c` 与 `test_r959_face_algo.c`，支持在宿主机直接进行边界用例回归。

---

## 专题四：Sileo Rootless 插件框架与无阻塞 Respring

核心实现位于 [`userland/src/rootless/`](../userland/src/rootless/)：
- **策略化插件注入（`libhakios_tweaks.c`、`hakios_tweaks_policy.h`）**：对 Rootless 越狱生态插件的加载顺序、黑白名单与进程隔离实施确定性策略治理，避免系统守护进程崩溃。
- **包管理守护与零菊花 Respring（`hakios-jb-pkgd.m`、`jb_pkgd_policy.h`、`idroid-pkgclient.c`）**：打通 Sileo / TrollStore 包安装与 `sbreload` 恢复路径，消除 Respring 长时间卡菊花问题，并通过 `cthermes_bridge_policy.h` 桥接内核实时功耗遥测。
