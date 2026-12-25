# NX789J 跨机 FairPlay 个人凭证提取脚本集（`scripts/fairplay/`）

本目录包含用于在**用户自己的 NX789J + Intel x86_64 macOS 虚拟机**之间一次性完成 `arm64e SC Info.sidb` 恢复与 16 字节 `credential.bin` 解码的脱敏脚本。**本目录不含任何苹果专有二进制、私有账号信息或硬件序列号。**

## 脚本清单

| 文件 | 运行环境 | 职责 |
| :--- | :--- | :--- |
| `prepare_arm64e_relay.py` | Linux / WSL2 编译机 | 将从用户自己 macOS VM 提取的 `arm64e` 切片封装为 `/tmp/fp_test/` 所需 iOS 动态库与 `e2e_arm64e_wait`（所有硬件/账号标识均在真机通过环境变量传入，零硬编码） |
| `vm_catch_swap.py` | Intel macOS VM (`lldb`) | 4 个纯硬件断点中继 `Music.app` 授权流程：替换外发 `kbsync` 为手机端 `arm64e tx=2 kbsync`，捕获服务端返回的 `diversity-bag` 与 `keybag` 并跳过写盘 |
| `probe_export.go` + `probe_arm64e_main.go` | 任意宿主机 (`go`) | 配合开源 [DrWhax/unfairplay](https://github.com/DrWhax/unfairplay) 从 `arm64e SC Info.sidb` 离线解出并校验 16 字节 `credential.bin`（`0600`） |

---

## 完整执行步骤（每个 Apple ID 仅需一次）

### 1. 在 Intel macOS Sequoia (15.8.3) 虚拟机准备切片
在 VM 中确认主网卡 MAC（记为 `<VM_EN0_MAC>`，12 位小写十六进制无冒号），并用系统自带 `lipo` 提取以下 `arm64e` 切片：
```bash
mkdir -p /tmp/vm_slices
lipo -thin arm64e /System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/CoreFP -output /tmp/vm_slices/CoreFP_arm64e.bin
lipo -thin arm64e /System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/fairplayd -output /tmp/vm_slices/fairplayd_arm64e.bin
lipo -thin arm64e /System/Library/PrivateFrameworks/CommerceKit.framework/Versions/A/Resources/storedownloadd -output /tmp/vm_slices/storedownloadd_arm64e
lipo -thin arm64e /System/Library/PrivateFrameworks/AMPLibrary.framework/Versions/A/Support/AMPLibraryAgent -output /tmp/vm_slices/AMPLibraryAgent_arm64e
cp /System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/Resources/CoreFP.icxs /tmp/vm_slices/CoreFP.icxs
```

### 2. 在 Linux / WSL2 编译端侧中继组件并推送到 NX789J
```bash
python3 scripts/fairplay/prepare_arm64e_relay.py --slices-dir /tmp/vm_slices --out-dir /tmp/fp_out
```
通过 `scripts/host/hot.py` 将 `/tmp/fp_out/` 中的产物推送至手机 `/tmp/fp_test/`（同时把 `CoreFP_ios.dylib` 放至 `/tmp/fp_test/CoreFP.framework/Versions/A/CoreFP`、`CoreFP.icxs` 放至 `/tmp/fp_test/CoreFP.framework/Versions/A/Resources/CoreFP.icxs`）。

### 3. 双端握手：获取 `arm64e SC Info.sidb`
1. **在 NX789J 后台启动等待进程**（传入你自己的 64 位 Apple DSID 与 `<VM_EN0_MAC>`）：
   ```bash
   python scripts/host/hot.py run /var/jb/usr/bin/sh -c "export PATH=/var/jb/usr/bin:/var/jb/bin:/usr/bin:/bin; mkdir -p '/tmp/fp_test/arm64e_enroll/SC Info'; DYLD_INSERT_LIBRARIES=/tmp/fp_test/libinproc_fpd.dylib FP_FPSD_ROOT=/tmp/fp_test/arm64e_enroll FP_MAC_HEX=<VM_EN0_MAC> FP_DSID=<YOUR_DSID> /tmp/fp_test/e2e_arm64e_wait > /tmp/fp_test/wait.log 2>&1 &"
   ```
   待日志输出 `READY_FOR_KEYBAG` 后，拉取 `/tmp/fp_test/arm64e_enroll/kb_tx2.bin` 并传到 VM `/tmp/fpd_test/nx_kb_tx2.bin`。
2. **在 Intel macOS VM 挂载 4-HWBP 中继**（需临时关闭 SIP，严禁使用软件断点）：
   ```bash
   sudo /usr/bin/python3 vm_catch_swap.py $(pgrep -x Music | head -n 1) --kbsync /tmp/fpd_test/nx_kb_tx2.bin --out-dir /tmp/fpd_test/captured_swap
   ```
   在 `Music.app` 点击 **`帐户` → `授权` → `授权这台电脑...`**。捕获到 `swap_divbag_*.bin` 与 `swap_keybag_*.bin` 后即自动脱离。
3. **回灌 NX789J**：将捕获的两个包推送到手机 `/tmp/fp_test/arm64e_enroll/server_div.bin` 与 `server_kb.bin`，并写入触发文件 `/tmp/fp_test/arm64e_enroll/go.flag` 唤醒 `e2e_arm64e_wait`，即在 `/tmp/fp_test/arm64e_enroll/SC Info/SC Info.sidb` 生成 `864 B` 原生 `arm64e SC Info.sidb`。

### 4. 离线解码并导入手机
将 `probe_export.go` 放入 `unfairplay/internal/recovery/`、将 `probe_arm64e_main.go` 放入 `unfairplay/cmd/probe_arm64e/main.go`，运行：
```bash
go run ./cmd/probe_arm64e --sinf <任意本账号App的.sinf> --sidb <SC Info.sidb> --mac <VM_EN0_MAC> --out credential.bin
```
验证输出 `PASS! selector=<8hex_user>:<8hex_key>` 后，按主指南使用 `/redwood/bin/redwood_fpdec --import` 导入手机，并清理 `/tmp/fp_test/` 与 VM 临时目录、还原 VM SIP。
