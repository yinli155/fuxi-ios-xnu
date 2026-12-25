// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * idroid_pkgclient_core.h — Fuxi iOS 16.5 (20F66) Sileo 提权客户端纯 C 鉴权与协议辅助
 * 供 src/idroid-pkgclient.c 与主机 O2 + ASan/UBSan 单元测试共享。
 */
#ifndef HAKIOS_IDROID_PKGCLIENT_CORE_H
#define HAKIOS_IDROID_PKGCLIENT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HAKIOS_PKG_SOCK_PATH "/private/var/idroid/pkgd.sock"
#define HAKIOS_PKG_MAGIC     0x4944504Bu  /* "IDPK" */
#define HAKIOS_PKG_MAX_ARGS  256u
#define HAKIOS_PKG_MAX_ARGLEN 16384u

/* 判断父进程真实路径是否为合法 Sileo.app/Sileo */
static inline bool
pkgclient_is_sileo_app_parent(const char *parent_real)
{
    static const char kContainerPrefix[] = "/private/var/containers/Bundle/Application/";
    static const char kJbAppsPrefix[] = "/private/var/jb/Applications/";
    static const char kSileoSuffix[] = "/Sileo.app/Sileo";
    size_t len, slen;

    if (parent_real == NULL) {
        return false;
    }
    len = strlen(parent_real);
    slen = sizeof(kSileoSuffix) - 1u;
    if (len <= slen || strcmp(parent_real + len - slen, kSileoSuffix) != 0) {
        return false;
    }
    if (strstr(parent_real, "/../") != NULL) {
        return false;
    }
    return strncmp(parent_real, kContainerPrefix, sizeof(kContainerPrefix) - 1u) == 0 ||
           strncmp(parent_real, kJbAppsPrefix, sizeof(kJbAppsPrefix) - 1u) == 0;
}

/* 判断自身真实路径是否为直连重启/注销辅助程序 */
static inline bool
pkgclient_is_direct_reboot_helper(const char *self_real)
{
    if (self_real == NULL) {
        return false;
    }
    return strcmp(self_real, "/private/var/jb/usr/bin/sbreload") == 0 ||
           strcmp(self_real, "/private/var/jb/usr/bin/ldrestart") == 0 ||
           strcmp(self_real, "/private/var/jb/usr/bin/launchctl") == 0 ||
           strcmp(self_real, "/private/var/jb/sbin/reboot") == 0;
}

static inline bool
pkgclient_is_env_truthy(const char *val)
{
    if (val == NULL || val[0] == '\0') {
        return false;
    }
    return strcmp(val, "1") == 0 || strcmp(val, "true") == 0 ||
           strcmp(val, "TRUE") == 0 || strcmp(val, "yes") == 0;
}

static inline bool
pkgclient_contains_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *s = hay; *s != '\0'; ++s) {
        size_t k = 0u;
        while (k < nlen && s[k] != '\0') {
            char ca = s[k];
            char cb = needle[k];
            if (ca >= 'A' && ca <= 'Z') {
                ca = (char)(ca - 'A' + 'a');
            }
            if (cb >= 'A' && cb <= 'Z') {
                cb = (char)(cb - 'A' + 'a');
            }
            if (ca != cb) {
                break;
            }
            ++k;
        }
        if (k == nlen) {
            return true;
        }
    }
    return false;
}

static inline bool
pkgclient_has_dotdot(const char *p)
{
    if (p == NULL || p[0] != '/') {
        return true;
    }
    const char *cur = p;
    while (*cur != '\0') {
        while (*cur == '/') {
            ++cur;
        }
        const char *seg = cur;
        while (*cur != '\0' && *cur != '/') {
            ++cur;
        }
        if ((size_t)(cur - seg) == 2u && seg[0] == '.' && seg[1] == '.') {
            return true;
        }
    }
    return false;
}

/*
 * r958: 校验直连重启辅助工具（sbreload/ldrestart/launchctl/reboot，严格仅限 rebootOnly）
 * 的非 root 调用父进程。允许 Preferences（Myrtle 等设置插件）、SpringBoard（控制中心/桌面插件）、
 * Sileo、已安装系统/容器/越狱 App、标准 Shell 以及双 fork 托孤给 launchd 的合法本地调用；
 * 严格拒绝 /tmp 等未知路径及任何路径遍历，且绝不放宽 giveMeRoot 包管理权限。
 */
static inline bool
pkgclient_is_allowed_reboot_parent(const char *parent_real, bool have_parent)
{
    if (!have_parent || parent_real == NULL || parent_real[0] == '\0') {
        return true;
    }
    if (pkgclient_has_dotdot(parent_real)) {
        return false;
    }
    if (pkgclient_is_sileo_app_parent(parent_real)) {
        return true;
    }
    static const char *const kExactAllowed[] = {
        "/Applications/Preferences.app/Preferences",
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
        "/sbin/launchd",
        "/sbin/launchd.darwin",
        "/sbin/launchd.ios",
        "/bin/sh",
        "/var/jb/bin/sh",
        "/private/var/jb/bin/sh",
        "/var/jb/bin/dash",
        "/private/var/jb/bin/dash",
        "/var/jb/usr/bin/sh",
        "/private/var/jb/usr/bin/sh",
        "/var/jb/usr/bin/bash",
        "/private/var/jb/usr/bin/bash",
        "/var/jb/usr/bin/zsh",
        "/private/var/jb/usr/bin/zsh",
    };
    for (size_t i = 0u; i < sizeof(kExactAllowed) / sizeof(kExactAllowed[0]); ++i) {
        if (strcmp(parent_real, kExactAllowed[i]) == 0) {
            return true;
        }
    }
    static const char *const kPrefixAllowed[] = {
        "/Applications/",
        "/private/var/containers/Bundle/Application/",
        "/private/var/jb/Applications/",
    };
    for (size_t i = 0u; i < sizeof(kPrefixAllowed) / sizeof(kPrefixAllowed[0]); ++i) {
        size_t plen = strlen(kPrefixAllowed[i]);
        if (strncmp(parent_real, kPrefixAllowed[i], plen) == 0 && parent_real[plen] != '\0') {
            return true;
        }
    }
    return false;
}

/*
 * 校验调用者身份（带 r958 严格模式逃生阀）：
 *   返回 0 = 拒绝
 *   返回 1 = 通过 socket 代理到 hakios-jb-pkgd（重启工具仅获 rebootOnly 权限）
 *   返回 2 = root 进程直接调用重启辅助工具，本进程直接执行用户态重启
 */
static inline int
pkgclient_eval_caller_ex(
    const char *self_real,
    const char *parent_real,
    bool have_parent,
    uint32_t euid,
    bool strict_sbreload_auth,
    int *out_direct_helper)
{
    static const char kAppSuffix[] = "/Sileo.app";
    static const char kContainerPrefix[] = "/private/var/containers/Bundle/Application/";
    static const char kJbAppsPrefix[] = "/private/var/jb/Applications/";
    const char *slash;
    size_t dir_len, suffix_len;

    if (out_direct_helper != NULL) {
        *out_direct_helper = 0;
    }
    if (self_real == NULL || self_real[0] != '/') {
        return 0;
    }
    if (pkgclient_is_direct_reboot_helper(self_real)) {
        if (out_direct_helper != NULL) {
            *out_direct_helper = 1;
        }
        if (have_parent && pkgclient_is_sileo_app_parent(parent_real)) {
            return 1;
        }
        if (euid == 0u) {
            return 2;
        }
        if (!strict_sbreload_auth && pkgclient_is_allowed_reboot_parent(parent_real, have_parent)) {
            return 1;
        }
        return 0;
    }

    /* 仅允许合法目录内 .../Sileo.app/giveMeRoot 且父进程精确等于同目录 Sileo.app/Sileo */
    slash = strrchr(self_real, '/');
    if (slash == NULL || strcmp(slash + 1, "giveMeRoot") != 0) {
        return 0;
    }
    dir_len = (size_t)(slash - self_real);
    suffix_len = sizeof(kAppSuffix) - 1u;
    if (dir_len <= suffix_len ||
        memcmp(self_real + dir_len - suffix_len, kAppSuffix, suffix_len) != 0) {
        return 0;
    }
    if (strncmp(self_real, kContainerPrefix, sizeof(kContainerPrefix) - 1u) != 0 &&
        strncmp(self_real, kJbAppsPrefix, sizeof(kJbAppsPrefix) - 1u) != 0) {
        return 0;
    }
    if (!have_parent || parent_real == NULL) {
        return 0;
    }
    if (strlen(parent_real) != dir_len + 6u) {
        return 0;
    }
    if (memcmp(parent_real, self_real, dir_len) != 0 ||
        memcmp(parent_real + dir_len, "/Sileo", 7u) != 0) {
        return 0;
    }
    return 1;
}

static inline int
pkgclient_eval_caller(
    const char *self_real,
    const char *parent_real,
    bool have_parent,
    uint32_t euid,
    int *out_direct_helper)
{
    return pkgclient_eval_caller_ex(
        self_real, parent_real, have_parent, euid, false, out_direct_helper);
}

/*
 * 判断 root 直跑 launchctl 参数动作：
 *   0 = 不重启
 *   1 = 仅重启 SpringBoard / Preferences / Sileo (sbreload)
 *   2 = 深度用户态重启，包含 backboardd (ldrestart / reboot userspace)
 */
static inline int
pkgclient_launchctl_restart_mode(int argc, const char *const *argv)
{
    if (argc >= 2 && argv != NULL && argv[1] != NULL && strcmp(argv[1], "reboot") == 0) {
        return 2;
    }
    if (argc >= 3 && argv != NULL && argv[1] != NULL &&
        (strcmp(argv[1], "kickstart") == 0 || strcmp(argv[1], "stop") == 0)) {
        for (int i = 2; i < argc; ++i) {
            if (argv[i] == NULL) {
                continue;
            }
            if (pkgclient_contains_ci(argv[i], "springboard")) {
                return 1;
            }
        }
    }
    return 0;
}

/* 判断 root 直跑 launchctl 参数是否应触发 SpringBoard/用户态重启（兼容接口） */
static inline bool
pkgclient_launchctl_should_restart(int argc, const char *const *argv)
{
    return pkgclient_launchctl_restart_mode(argc, argv) != 0;
}

static inline bool
pkgclient_direct_helper_include_backboard(const char *base, int argc, const char *const *argv)
{
    if (base == NULL) {
        return false;
    }
    if (strcmp(base, "ldrestart") == 0 || strcmp(base, "reboot") == 0) {
        return true;
    }
    if (strcmp(base, "launchctl") == 0) {
        return pkgclient_launchctl_restart_mode(argc, argv) == 2;
    }
    return false;
}

#endif /* HAKIOS_IDROID_PKGCLIENT_CORE_H */
