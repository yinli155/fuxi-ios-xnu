// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * jb_pkgd_policy.h — hakios-jb-pkgd 提权服务纯 C 策略、白名单与路径安全校验
 * 供 src/hakios-jb-pkgd.m 与主机 O2 + ASan/UBSan 单元测试共用。
 */
#ifndef HAKIOS_JB_PKGD_POLICY_H
#define HAKIOS_JB_PKGD_POLICY_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HAKIOS_PKGD_SOCK_PATH       "/private/var/idroid/pkgd.sock"
#define HAKIOS_PKGD_MAGIC           0x4944504Bu  /* "IDPK" */
#define HAKIOS_PKGD_MAX_ARGS        256u
#define HAKIOS_PKGD_MAX_ARG_LEN     16384u
#define HAKIOS_PKGD_MAX_TOTAL_BYTES (256u * 1024u)

static inline bool
pkgd_has_dotdot(const char *p)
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
        size_t slen = (size_t)(cur - seg);
        if (slen == 2u && seg[0] == '.' && seg[1] == '.') {
            return true;
        }
    }
    return false;
}

static inline const char *
pkgd_normalize_path(const char *p)
{
    if (p == NULL) {
        return "";
    }
    if (strncmp(p, "/private/var/", 13u) == 0 ||
        strncmp(p, "/private/tmp/", 13u) == 0 ||
        strcmp(p, "/private/tmp") == 0) {
        return p + 8u;
    }
    return p;
}

static inline bool
pkgd_matches_dir(const char *norm, const char *dir)
{
    size_t dlen;
    if (norm == NULL || dir == NULL) {
        return false;
    }
    dlen = strlen(dir);
    return strncmp(norm, dir, dlen) == 0 && (norm[dlen] == '/' || norm[dlen] == '\0');
}

/* 纯词法判断路径是否落在允许的包管理可写目录内 */
static inline bool
pkgd_is_writable_path_lexical(const char *p)
{
    if (pkgd_has_dotdot(p)) {
        return false;
    }
    const char *n = pkgd_normalize_path(p);
    return pkgd_matches_dir(n, "/var/jb/etc/apt") ||
           pkgd_matches_dir(n, "/var/jb/var/lib/apt") ||
           pkgd_matches_dir(n, "/var/jb/var/cache/apt") ||
           pkgd_matches_dir(n, "/var/jb/Library/dpkg") ||
           pkgd_matches_dir(n, "/var/jb/Library/LaunchDaemons") ||
           pkgd_matches_dir(n, "/var/jb/tmp");
}

/* 含 realpath 符号链接逃逸检查的可写目录判断 */
static inline bool
pkgd_is_writable_path(const char *p)
{
    if (!pkgd_is_writable_path_lexical(p)) {
        return false;
    }
    char probe[PATH_MAX];
    if (snprintf(probe, sizeof(probe), "%s", p) >= (int)sizeof(probe)) {
        return false;
    }
    char resolved[PATH_MAX];
    while (realpath(probe, resolved) == NULL) {
        char *slash = strrchr(probe, '/');
        if (slash == NULL || slash == probe) {
            return false;
        }
        *slash = '\0';
    }
    const char *rn = pkgd_normalize_path(resolved);
    return pkgd_matches_dir(rn, "/var/jb/etc/apt") ||
           pkgd_matches_dir(rn, "/var/jb/var/lib/apt") ||
           pkgd_matches_dir(rn, "/var/jb/var/cache/apt") ||
           pkgd_matches_dir(rn, "/var/jb/Library/dpkg") ||
           pkgd_matches_dir(rn, "/var/jb/Library/LaunchDaemons") ||
           pkgd_matches_dir(rn, "/var/jb/tmp");
}

static inline bool
pkgd_is_readable_source_path_lexical(const char *p)
{
    if (pkgd_is_writable_path_lexical(p)) {
        return true;
    }
    if (pkgd_has_dotdot(p)) {
        return false;
    }
    const char *n = pkgd_normalize_path(p);
    return pkgd_matches_dir(n, "/var/mobile/Containers/Data/Application") ||
           pkgd_matches_dir(n, "/var/jb/var/mobile/Containers/Data/Application") ||
           pkgd_matches_dir(n, "/var/mobile/Containers/Shared/AppGroup") ||
           pkgd_matches_dir(n, "/var/jb/var/mobile/Containers/Shared/AppGroup") ||
           pkgd_matches_dir(n, "/var/jb/var/mobile/Library") ||
           pkgd_matches_dir(n, "/var/jb/var/mobile/tmp") ||
           pkgd_matches_dir(n, "/var/mobile/tmp") ||
           pkgd_matches_dir(n, "/tmp");
}

static inline bool
pkgd_is_readable_source_path(const char *p)
{
    if (pkgd_is_writable_path(p)) {
        return true;
    }
    return pkgd_is_readable_source_path_lexical(p);
}

static inline bool
pkgd_is_valid_chmod_mode(const char *m)
{
    if (m == NULL || m[0] == '\0') {
        return false;
    }
    size_t len = strlen(m);
    if (len >= 3u && len <= 4u) {
        bool octal = true;
        for (size_t i = 0; i < len; ++i) {
            if (m[i] < '0' || m[i] > '7') {
                octal = false;
                break;
            }
        }
        if (octal) {
            return true;
        }
    }
    const char *p = m;
    while (*p == 'u' || *p == 'g' || *p == 'o' || *p == 'a') {
        ++p;
    }
    if (*p != '+' && *p != '-' && *p != '=') {
        return false;
    }
    ++p;
    if (*p == '\0') {
        return false;
    }
    while (*p != '\0') {
        if (*p != 'r' && *p != 'w' && *p != 'x' && *p != 'X') {
            return false;
        }
        ++p;
    }
    return true;
}

static inline bool
pkgd_is_valid_chown_spec(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    const char *colon = strchr(s, ':');
    const char *parts[2] = { s, colon != NULL ? colon + 1 : NULL };
    size_t lens[2] = {
        colon != NULL ? (size_t)(colon - s) : strlen(s),
        colon != NULL ? strlen(colon + 1) : 0u
    };
    if (lens[0] == 0u && lens[1] == 0u) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        if (parts[i] == NULL || lens[i] == 0u) {
            continue;
        }
        for (size_t j = 0; j < lens[i]; ++j) {
            char c = parts[i][j];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) {
                return false;
            }
        }
    }
    return true;
}

static inline const char *
pkgd_resolve_command_name(const char *raw)
{
    if (raw == NULL || raw[0] == '\0') {
        return NULL;
    }
    if (strchr(raw, '/') == NULL) {
        return raw;
    }
    static const char *const kPrefixes[] = {
        "/var/jb/usr/bin/",
        "/private/var/jb/usr/bin/",
        "/var/jb/bin/",
        "/private/var/jb/bin/",
        "/var/jb/usr/sbin/",
        "/private/var/jb/usr/sbin/",
        "/var/jb/sbin/",
        "/private/var/jb/sbin/",
        "/usr/bin/",
        "/bin/",
        "/usr/sbin/",
        "/sbin/",
    };
    for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); ++i) {
        size_t plen = strlen(kPrefixes[i]);
        if (strncmp(raw, kPrefixes[i], plen) == 0 &&
            raw[plen] != '\0' && strchr(raw + plen, '/') == NULL) {
            return raw + plen;
        }
    }
    return NULL;
}

static inline bool
pkgd_is_direct_reboot_helper_path(const char *peer_real)
{
    if (peer_real == NULL) {
        return false;
    }
    return strcmp(peer_real, "/private/var/jb/usr/bin/sbreload") == 0 ||
           strcmp(peer_real, "/private/var/jb/usr/bin/ldrestart") == 0 ||
           strcmp(peer_real, "/private/var/jb/usr/bin/launchctl") == 0 ||
           strcmp(peer_real, "/private/var/jb/sbin/reboot") == 0;
}

static inline bool
pkgd_is_allowed_pkg_manager(const char *cmd)
{
    static const char *const kPkgManagers[] = {
        "apt-get", "apt", "apt-cache", "apt-mark",
        "dpkg", "dpkg-deb", "dpkg-query", "dpkg-divert", "dpkg-trigger",
    };
    if (cmd == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kPkgManagers) / sizeof(kPkgManagers[0]); ++i) {
        if (strcmp(cmd, kPkgManagers[i]) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool
pkgd_is_scoped_file_op(const char *cmd)
{
    static const char *const kScopedFileOps[] = {
        "mv", "cp", "rm", "mkdir", "chmod", "chown", "touch", "ln",
    };
    if (cmd == NULL) {
        return false;
    }
    for (size_t i = 0; i < sizeof(kScopedFileOps) / sizeof(kScopedFileOps[0]); ++i) {
        if (strcmp(cmd, kScopedFileOps[i]) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool
pkgd_is_env_truthy(const char *val)
{
    if (val == NULL || val[0] == '\0') {
        return false;
    }
    return strcmp(val, "1") == 0 || strcmp(val, "true") == 0 ||
           strcmp(val, "TRUE") == 0 || strcmp(val, "yes") == 0;
}

/*
 * r958: 校验直连重启辅助工具（sbreload/ldrestart/launchctl/reboot，仅限 rebootOnly）
 * 的本地合法调用父进程（Preferences/SpringBoard/Sileo/已安装App/标准Shell/双fork托孤给PID 1）。
 * 严格拒绝 /tmp 或路径穿越，绝不放宽 giveMeRoot 包管理权限。
 */
static inline bool
pkgd_is_allowed_reboot_parent(const char *parent_real, int32_t parent_pid)
{
    if (parent_pid == 1) {
        return true;
    }
    if (parent_real == NULL || parent_real[0] == '\0' || pkgd_has_dotdot(parent_real)) {
        return false;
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
 * 校验客户端 peerReal 与 parentReal 路径结构（不含 Info.plist 读取），并输出 Sileo bundle 目录：
 *   返回 0 = 拒绝
 *   返回 1 = Sileo.app/giveMeRoot 完整包管理权限 (*out_reboot_only = false，须校验 Sileo Info.plist)
 *   返回 2 = Sileo 拉起重启辅助工具 (*out_reboot_only = true，须校验 Sileo Info.plist)
 *   返回 3 = r958 本地合法调用者（Preferences/SpringBoard/App/Shell/PID1）拉起重启辅助工具
 *            (*out_reboot_only = true，仅允许 sbreload/ldrestart/reboot/launchctl reboot|sbreload)
 */
static inline int
pkgd_validate_peer_paths_ex(
    const char *peer_real,
    const char *parent_real,
    int32_t parent_pid,
    bool strict_sbreload_auth,
    char *bundle_dir_out,
    size_t bundle_dir_cap,
    bool *out_reboot_only)
{
    static const char kContainerPrefix[] = "/private/var/containers/Bundle/Application/";
    static const char kJbAppsPrefix[] = "/private/var/jb/Applications/";

    if (out_reboot_only != NULL) {
        *out_reboot_only = false;
    }
    if (bundle_dir_out != NULL && bundle_dir_cap > 0u) {
        bundle_dir_out[0] = '\0';
    }
    if (peer_real == NULL) {
        return 0;
    }

    if (pkgd_is_direct_reboot_helper_path(peer_real)) {
        if (parent_real != NULL && parent_real[0] != '\0') {
            static const char kSileoSuffix[] = "/Sileo.app/Sileo";
            size_t plen = strlen(parent_real);
            size_t slen = sizeof(kSileoSuffix) - 1u;
            if (plen > slen &&
                strcmp(parent_real + plen - slen, kSileoSuffix) == 0 &&
                (strncmp(parent_real, kContainerPrefix, sizeof(kContainerPrefix) - 1u) == 0 ||
                 strncmp(parent_real, kJbAppsPrefix, sizeof(kJbAppsPrefix) - 1u) == 0)) {
                size_t blen = plen - 6u; /* 去掉 "/Sileo" */
                if (bundle_dir_out != NULL && blen < bundle_dir_cap) {
                    memcpy(bundle_dir_out, parent_real, blen);
                    bundle_dir_out[blen] = '\0';
                    if (out_reboot_only != NULL) {
                        *out_reboot_only = true;
                    }
                    return 2;
                }
                return 0;
            }
        }
        if (!strict_sbreload_auth && pkgd_is_allowed_reboot_parent(parent_real, parent_pid)) {
            if (out_reboot_only != NULL) {
                *out_reboot_only = true;
            }
            return 3;
        }
        return 0;
    }

    if (parent_real == NULL || parent_pid <= 1) {
        return 0;
    }

    static const char kHelperSuffix[] = "/Sileo.app/giveMeRoot";
    size_t len = strlen(peer_real);
    size_t suflen = sizeof(kHelperSuffix) - 1u;
    if (len <= suflen || strcmp(peer_real + len - suflen, kHelperSuffix) != 0) {
        return 0;
    }
    if (strncmp(peer_real, kContainerPrefix, sizeof(kContainerPrefix) - 1u) != 0 &&
        strncmp(peer_real, kJbAppsPrefix, sizeof(kJbAppsPrefix) - 1u) != 0) {
        return 0;
    }
    size_t blen = len - 11u; /* 去掉 "/giveMeRoot" */
    if (bundle_dir_out == NULL || blen >= bundle_dir_cap) {
        return 0;
    }
    if (strlen(parent_real) != blen + 6u ||
        memcmp(parent_real, peer_real, blen) != 0 ||
        memcmp(parent_real + blen, "/Sileo", 7u) != 0) {
        return 0;
    }
    memcpy(bundle_dir_out, peer_real, blen);
    bundle_dir_out[blen] = '\0';
    return 1;
}

static inline int
pkgd_validate_peer_paths(
    const char *peer_real,
    const char *parent_real,
    char *bundle_dir_out,
    size_t bundle_dir_cap,
    bool *out_reboot_only)
{
    return pkgd_validate_peer_paths_ex(
        peer_real, parent_real, 2, true, bundle_dir_out, bundle_dir_cap, out_reboot_only);
}

#endif /* HAKIOS_JB_PKGD_POLICY_H */
