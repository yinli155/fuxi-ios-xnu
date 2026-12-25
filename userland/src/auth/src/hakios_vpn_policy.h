// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_vpn_policy.h — r953 VPN 与 .mobileconfig 描述文件端到端修复策略纯 C 头
 * （供 libhakios.vpnfix.dylib 与主机单测同源共用）
 */
#ifndef HAKIOS_VPN_POLICY_H
#define HAKIOS_VPN_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define HAKIOS_VPN_KILL_ENV           "HAKIOS_R953_NO_VPN_FIX"
#define HAKIOS_VPN_KILL_ENV_R952      "HAKIOS_R952_NO_VPN_FIX"
#define HAKIOS_VPN_KILL_ENV_LEGACY    "HAKIOS_R951_NO_VPN_FIX"
#define HAKIOS_VPN_LOG_QUOTA          48u
#define HAKIOS_VPN_MAX_PROCS          5u

/* MobileKeyBag 常量：3 = kMobileLockStateDisabled（未设锁屏密码且已解锁） */
#define HAKIOS_VPN_MKB_LOCK_STATE_DISABLED 3
#define HAKIOS_VPN_MKB_UNLOCKED_SINCE_BOOT 1
/* LocalAuthentication 常量：-5 = LAErrorPasscodeNotSet */
#define HAKIOS_VPN_LA_ERR_PASSCODE_NOT_SET (-5)

/* --keepalive 默认与上限（秒） */
#define HAKIOS_VPN_KEEPALIVE_DEFAULT  25
#define HAKIOS_VPN_KEEPALIVE_MAX      120

/*
 * r956 持久化验证常量（containermanagerd 免疫权威目录 + vpn_e2e_probe 跨重启双飞验收）：
 *   - 权威持久根目录迁移至 /private/var/mobile/Library/HakiosPersist/Shadowrocket
 *     （完全避开 containermanagerd rebootContainerManagerCleanupWithCompletion: 孤儿删除）
 */
#define HAKIOS_PERSIST_APPGROUP_ID      "group.com.liguangming.Shadowrocket"
#define HAKIOS_PERSIST_APPGROUP_PARENT  "/private/var/mobile/Library/HakiosPersist"
#define HAKIOS_PERSIST_APPGROUP_PATH    "/private/var/mobile/Library/HakiosPersist/Shadowrocket"
#define HAKIOS_PERSIST_LEGACY_PARENT    "/private/var/mobile/Containers/Shared/AppGroup"
#define HAKIOS_PERSIST_LEGACY_PATH      "/private/var/mobile/Containers/Shared/AppGroup/group.com.liguangming.Shadowrocket"
#define HAKIOS_PERSIST_KC_SERVICE       "com.hakios.r953.persist.probe"
#define HAKIOS_PERSIST_KC_ACCOUNT       "probe"

/* Shadowrocket 权威持久子目录（运行时由 vpnfix root 阶段预建，0755 501:501；idx 0 为容器根，含 Keychains） */
static const char *const kHakiosPersistSubdirs[] = {
    "",
    "/Library",
    "/Library/Preferences",
    "/Library/Application Support",
    "/Documents",
    "/Library/Caches",
    "/Library/Keychains",
};

struct hakios_vpn_dir_spec {
    const char *path;
    unsigned    mode;
    unsigned    uid;
    unsigned    gid;
};

static const struct hakios_vpn_dir_spec kHakiosVpnDirs[] = {
    { "/private/var/preferences/SystemConfiguration", 0755u, 0u, 0u },
    { "/private/var/mobile/Library/ConfigurationProfiles", 0755u, 501u, 501u },
    { "/private/var/mobile/Library/ConfigurationProfiles/PublicInfo", 0755u, 501u, 501u },
    { "/private/var/mobile/Library/UserConfigurationProfiles", 0755u, 501u, 501u },
    { "/private/var/mobile/Library/UserConfigurationProfiles/PublicInfo", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup", 0755u, 0u, 0u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/PublicInfo", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/phone", 0755u, 501u, 501u },
    { "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/any", 0755u, 501u, 501u },
    /* 原厂 followupd 以 mobile(501) 运行，真实路径为 NSHomeDirectory()/Library/CoreFollowUp；根分区 /Library 只读 */
    { "/private/var/mobile/Library/CoreFollowUp", 0755u, 501u, 501u },
    { "/private/var/keybags", 0755u, 0u, 0u },
};

static const char *const kHakiosVpnNotifies[] = {
    "com.apple.mobile.keybagd.first_unlock",
    "com.apple.mobile.keybagd.lock_status",
    "com.apple.mobile.keybagd.passcode_status",
};

static const int kHakiosVpnNotifyStates[] = { 1, 0, 0 };

static inline size_t
hakios_vpn_policy_dir_count(void)
{
    return sizeof(kHakiosVpnDirs) / sizeof(kHakiosVpnDirs[0]);
}

static inline size_t
hakios_vpn_policy_notify_count(void)
{
    return sizeof(kHakiosVpnNotifies) / sizeof(kHakiosVpnNotifies[0]);
}

static inline size_t
hakios_vpn_policy_persist_subdir_count(void)
{
    return sizeof(kHakiosPersistSubdirs) / sizeof(kHakiosPersistSubdirs[0]);
}

static inline bool
hakios_vpn_policy_disabled(const char *env_val)
{
    return env_val != NULL && env_val[0] == '1' && env_val[1] == '\0';
}

static inline const char *
hakios_vpn_policy_basename(const char *progname)
{
    if (progname == NULL || progname[0] == '\0') {
        return "";
    }
    const char *base = progname;
    for (const char *p = progname; *p != '\0'; ++p) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    return base;
}

static inline bool
hakios_vpn_policy_process_allowed(const char *progname)
{
    const char *base = hakios_vpn_policy_basename(progname);
    return (base[0] != '\0') &&
           (strcmp(base, "profiled") == 0 ||
            strcmp(base, "nehelper") == 0 ||
            strcmp(base, "coreauthd") == 0 ||
            strcmp(base, "Preferences") == 0 ||
            strcmp(base, "followupd") == 0);
}

/*
 * 仅守护进程（profiled/nehelper/coreauthd/followupd）在 ctor 执行目录校验与 notify 发布；
 * 前台 App（Preferences）跳过目录与 notify 开销，零启动延迟回归。
 */
static inline bool
hakios_vpn_policy_needs_boot_setup(const char *progname)
{
    const char *base = hakios_vpn_policy_basename(progname);
    return (base[0] != '\0') &&
           (strcmp(base, "profiled") == 0 ||
            strcmp(base, "nehelper") == 0 ||
            strcmp(base, "coreauthd") == 0 ||
            strcmp(base, "followupd") == 0);
}

/*
 * ModuleACM 在无 SEP 环境下对 _ACMContextCreate / _ACMContextCreateWithExternalForm 失败
 * 统一走 +[LAErrorHelper internalErrorWithMessage:] 构造 LAErrorInternal(-1000)。
 * 该纯 C 分类器用于将 ACM 失败精确重映射为 LAErrorPasscodeNotSet(-5)，
 * 而不影响其它真正的内部错误。
 */
static inline bool
hakios_vpn_policy_la_message_is_acm_failure(const char *message)
{
    return message != NULL && strstr(message, "ACMContextCreate") != NULL;
}

static inline int
hakios_vpn_policy_clamp_keepalive(int secs)
{
    if (secs <= 0) {
        return HAKIOS_VPN_KEEPALIVE_DEFAULT;
    }
    if (secs > HAKIOS_VPN_KEEPALIVE_MAX) {
        return HAKIOS_VPN_KEEPALIVE_MAX;
    }
    return secs;
}

static inline bool
hakios_vpn_policy_log_quota_ok(unsigned *used, unsigned quota)
{
    if (used == NULL || *used >= quota) {
        return false;
    }
    ++(*used);
    return true;
}

/*
 * utun* 候选隧道排序：
 *   3 = AF_INET 已分配 IPv4 地址（真实 VPN 隧道优先）
 *   2 = 非 link-local IPv6 地址
 *   1 = link-local IPv6（fe80::，系统默认 utun0）
 *   0 = 无地址
 */
static inline int
hakios_vpn_policy_utun_rank(bool has_addr, bool is_ipv4, bool is_linklocal)
{
    if (!has_addr) {
        return 0;
    }
    if (is_ipv4) {
        return 3;
    }
    if (!is_linklocal) {
        return 2;
    }
    return 1;
}

#endif /* HAKIOS_VPN_POLICY_H */
