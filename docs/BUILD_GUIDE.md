# 构建、门禁与非破坏性启动手册 (`docs/BUILD_GUIDE.md`)

本手册提供从零验证仓库完整性、编译 XNU 内核与用户态组件、打包临时启动镜像并在小米 13 (`fuxi`) 上安全引导的标准流程。

---

## 1. 环境前置要求

- **宿主机**：Linux (Arch / Debian / Ubuntu) 或 Windows 11 + WSL；需具备 `git`、`python3`（>= 3.10）、`clang` / `lld`、`perl`、`xz`、`go`（用于 `tools/sapd`）与 `fastboot`。
- **本地自有固件与镜像（仓库不包含）**：
  - 从自有小米 13 设备只读提取的 UEFI (`SILICIUM_UEFI.fd`) 与外设固件（ADSP / MPSS / VPU / GPU GMU / WCN7850）；
  - 对应版本的 Apple 开源 `xnu-8796.121.2` 源码树与自有合法 iOS 16.5 (`20F66`) 用户态根文件系统。

---

## 2. 仓库静态门禁校验

在任何代码修改或编译开始前，先执行本地门禁以确保驱动映射、配置符号与脚本语法完全正确：

```bash
# 校验 drivers/map 与 13 个驱动子系统构建块一致性
python3 tools/drivers-check.py

# 生成并校验小米 13 (fuxi / SM8550) 内核配置与 boot-args 预算
python3 tools/hakios-config.py defconfig fuxi
python3 tools/hakios-config.py check
```

---

## 3. 应用 XNU 补丁并编译内核

仓库中的 `xnu/hakios.patch`、`xnu/files/` 与 `drivers/` 已经展平至最新全栈代码：

```bash
# 1. 拉取上游 xnu-8796.121.2 并应用全部补丁与驱动
./xnu/apply.sh

# 2. 准备交叉编译宿主工具链
./xnu-deps/setup.sh

# 3. 配置并编译小米 13 (fuxi) 内核
make fuxi_defconfig
make kernel
```

如需在修改 `xnu-src/xnu-8796.121.2` 后将改动导出回本仓库：

```bash
./xnu/export.sh
python3 tools/drivers-check.py
```

---

## 4. 构建用户态、Loader 与辅助服务

```bash
# 构建 UEFI Darwin 引导加载器
./xnuloader/build.sh

# 构建用户态注入库、launchd 任务与根卷
./userland/build.sh

# 构建 Go 版 Anisette / SCInfo / 2FA 服务 (可选)
(cd tools/sapd && ./build-ios.sh)
```

---

## 5. 打包并临时引导（严格仅限 `fastboot boot`）

```bash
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

# 仅从内存临时引导，严禁使用 fastboot flash 刷写手机分区
fastboot boot /path/to/fuxi-open.img
```

### 安全返回原生 Android
- 常规关机或触发 `loader_return_after` 安全返回钩子后，内核会自动静默关闭 DMA/UFS/PCIe/GPU 外设并重启回归手机原生 Android；
- 任意时刻长按电源键强制重启同样直接回到原生 Android，不留分区改动。
