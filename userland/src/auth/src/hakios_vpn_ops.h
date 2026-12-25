// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_vpn_ops.h — r953 VPN 目录、keybag 通知与核心补丁纯 C 接口
 */
#ifndef HAKIOS_VPN_OPS_H
#define HAKIOS_VPN_OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hakios_vpn_policy.h"

#ifdef __cplusplus
extern "C" {
#endif

struct hakios_vpn_notify_ops {
    int (*register_check)(const char *name, int *out_token);
    int (*set_state)(int token, uint64_t state);
    int (*post)(const char *name);
    void (*cancel)(int token);
};

/*
 * 幂等创建 kHakiosVpnDirs 中全部 14 个目录
 * （含 r953 新增 ConfigurationProfiles/phone、ConfigurationProfiles/any 与
 *   /private/var/mobile/Library/CoreFollowUp）。
 * root_prefix == NULL/"" 时使用真机绝对路径；主机单测可传入临时根前缀。
 * 返回成功就绪（存在、为目录、权限 0755）的目录数量。
 */
size_t hakios_vpn_ensure_all_dirs(const char *root_prefix, bool do_chown);

/* 单条目录路径解析（纯函数，供主机单测覆盖边界与拼装逻辑）。 */
bool hakios_vpn_compose_dir_path(char *out, size_t out_sz,
                                 const char *root_prefix, size_t idx);

/* 逐级 mkdir -p 并强制 0755，返回 true 表示目录就绪。 */
bool hakios_vpn_mkdir_p(const char *full_path, unsigned mode);

/*
 * Shadowrocket AppGroup 持久化目录树（6 项：容器根 + Library、Library/Preferences、
 * Library/Application Support、Documents、Library/Caches）：
 *   - hakios_vpn_compose_persist_path: 纯函数，idx 0 为容器根，1..5 为子目录；
 *     root_prefix == NULL/"" 时输出真机绝对路径，主机单测传临时根前缀。
 *   - hakios_vpn_ensure_persist_dirs: 幂等创建父目录与 6 项目录（0755）；
 *     do_chown==true 时把 6 项属主设为 mobile(501:501)，返回就绪数量（上限 6）。
 */
bool hakios_vpn_compose_persist_path(char *out, size_t out_sz,
                                     const char *root_prefix, size_t idx);
size_t hakios_vpn_ensure_persist_dirs(const char *root_prefix, bool do_chown);

/* 按三态 {1,0,0} 发布 keybag 通知并唤醒监听者，返回成功 post 次数。 */
size_t hakios_vpn_post_all_notifies(const struct hakios_vpn_notify_ops *ops);

/*
 * 屏幕锁状态钩子纯 C 核心（NULL 安全）：
 * out1/out2 任一为 NULL 时跳过对应写入，返回 0（未锁定）。
 */
int32_t hakios_vpn_screen_lock_result(uint32_t port, uint8_t *out1, uint8_t *out2);

/*
 * MobileKeyBag 纯 C 核心：
 * 无 SEP/AppleKeyStore 环境下返回与无密码已解锁真机一致的语义：
 *   - MKBGetDeviceLockState -> 3 (kMobileLockStateDisabled)
 *   - MKBDeviceUnlockedSinceBoot -> 1
 *   - MKBUserUnlockedSinceBoot -> 1
 */
int32_t hakios_vpn_mkb_lock_state_result(const void *options);
int32_t hakios_vpn_mkb_unlocked_since_boot_result(void);
int32_t hakios_vpn_mkb_user_unlocked_since_boot_result(int32_t user);

/*
 * 构造 16 字节绝对跳转跳板（ldr x16,#8; br x16; .quad hook_addr）。
 * out == NULL 时安全返回。
 */
void hakios_vpn_build_abs_tramp(uint32_t out[4], uint64_t hook_addr);
void hakios_vpn_build_screen_lock_tramp(uint32_t out[4], uint64_t hook_addr);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_VPN_OPS_H */
