// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_vpn_ops.c — r953 VPN 目录、keybag 通知与 MKB/跳板纯 C11 实现
 * （iOS 真机与 Host 单测同源）
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "hakios_vpn_ops.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

bool
hakios_vpn_compose_dir_path(char *out, size_t out_sz,
                            const char *root_prefix, size_t idx)
{
    if (out == NULL || out_sz == 0 || idx >= hakios_vpn_policy_dir_count()) {
        return false;
    }
    int n;
    if (root_prefix != NULL && root_prefix[0] != '\0') {
        n = snprintf(out, out_sz, "%s%s", root_prefix, kHakiosVpnDirs[idx].path);
    } else {
        n = snprintf(out, out_sz, "%s", kHakiosVpnDirs[idx].path);
    }
    return n > 0 && (size_t)n < out_sz;
}

bool
hakios_vpn_mkdir_p(const char *full_path, unsigned mode)
{
    if (full_path == NULL || full_path[0] != '/') {
        return false;
    }
    char buf[PATH_MAX];
    int n = snprintf(buf, sizeof(buf), "%s", full_path);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return false;
    }
    mode_t m = (mode_t)(mode & 07777u);
    for (char *p = buf + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (buf[0] != '\0' && strcmp(buf, "/") != 0) {
                if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                    *p = '/';
                    return false;
                }
            }
            *p = '/';
        }
    }
    if (mkdir(buf, m) != 0 && errno != EEXIST) {
        return false;
    }
    struct stat st;
    if (lstat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    (void)chmod(buf, m);
    return true;
}

size_t
hakios_vpn_ensure_all_dirs(const char *root_prefix, bool do_chown)
{
    size_t ok_count = 0u;
    size_t count = hakios_vpn_policy_dir_count();
    for (size_t i = 0u; i < count; ++i) {
        char full[PATH_MAX];
        if (!hakios_vpn_compose_dir_path(full, sizeof(full), root_prefix, i)) {
            continue;
        }
        if (!hakios_vpn_mkdir_p(full, kHakiosVpnDirs[i].mode)) {
            continue;
        }
        if (do_chown) {
            (void)chown(full, (uid_t)kHakiosVpnDirs[i].uid, (gid_t)kHakiosVpnDirs[i].gid);
        }
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode) &&
            (st.st_mode & 07777u) == (kHakiosVpnDirs[i].mode & 07777u)) {
            ++ok_count;
        }
    }
    return ok_count;
}

bool
hakios_vpn_compose_persist_path(char *out, size_t out_sz,
                                const char *root_prefix, size_t idx)
{
    if (out == NULL || out_sz == 0 || idx >= hakios_vpn_policy_persist_subdir_count()) {
        return false;
    }
    const char *prefix = (root_prefix != NULL && root_prefix[0] != '\0') ? root_prefix : "";
    int n;
    if (idx == 0u) {
        n = snprintf(out, out_sz, "%s%s", prefix, HAKIOS_PERSIST_APPGROUP_PATH);
    } else {
        n = snprintf(out, out_sz, "%s%s%s", prefix, HAKIOS_PERSIST_APPGROUP_PATH,
                     kHakiosPersistSubdirs[idx]);
    }
    return n > 0 && (size_t)n < out_sz;
}

size_t
hakios_vpn_ensure_persist_dirs(const char *root_prefix, bool do_chown)
{
    char parent[PATH_MAX];
    int pn;
    if (root_prefix != NULL && root_prefix[0] != '\0') {
        pn = snprintf(parent, sizeof(parent), "%s%s", root_prefix, HAKIOS_PERSIST_APPGROUP_PARENT);
    } else {
        pn = snprintf(parent, sizeof(parent), "%s", HAKIOS_PERSIST_APPGROUP_PARENT);
    }
    if (pn <= 0 || (size_t)pn >= sizeof(parent)) {
        return 0u;
    }
    (void)hakios_vpn_mkdir_p(parent, 0755u);
    if (do_chown) {
        (void)chown(parent, (uid_t)501, (gid_t)501);
    }

    size_t ok_count = 0u;
    size_t count = hakios_vpn_policy_persist_subdir_count();
    for (size_t i = 0u; i < count; ++i) {
        char full[PATH_MAX];
        if (!hakios_vpn_compose_persist_path(full, sizeof(full), root_prefix, i)) {
            continue;
        }
        if (!hakios_vpn_mkdir_p(full, 0755u)) {
            continue;
        }
        if (do_chown) {
            (void)chown(full, (uid_t)501, (gid_t)501);
        }
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode) &&
            (st.st_mode & 07777u) == 0755u) {
            ++ok_count;
        }
    }
    return ok_count;
}

size_t
hakios_vpn_post_all_notifies(const struct hakios_vpn_notify_ops *ops)
{
    if (ops == NULL) {
        return 0u;
    }
    size_t posted = 0u;
    size_t count = hakios_vpn_policy_notify_count();
    for (size_t i = 0u; i < count; ++i) {
        const char *name = kHakiosVpnNotifies[i];
        int token = -1;
        bool have_token = false;
        if (ops->register_check != NULL &&
            ops->register_check(name, &token) == 0 && token >= 0) {
            have_token = true;
            if (ops->set_state != NULL) {
                (void)ops->set_state(token, (uint64_t)(uint32_t)kHakiosVpnNotifyStates[i]);
            }
        }
        if (ops->post != NULL && ops->post(name) == 0) {
            ++posted;
        }
        if (have_token && ops->cancel != NULL) {
            ops->cancel(token);
        }
    }
    return posted;
}

int32_t
hakios_vpn_screen_lock_result(uint32_t port, uint8_t *out1, uint8_t *out2)
{
    (void)port;
    if (out1 != NULL) {
        *out1 = 0u;
    }
    if (out2 != NULL) {
        *out2 = 0u;
    }
    return 0;
}

int32_t
hakios_vpn_mkb_lock_state_result(const void *options)
{
    (void)options;
    return HAKIOS_VPN_MKB_LOCK_STATE_DISABLED;
}

int32_t
hakios_vpn_mkb_unlocked_since_boot_result(void)
{
    return HAKIOS_VPN_MKB_UNLOCKED_SINCE_BOOT;
}

int32_t
hakios_vpn_mkb_user_unlocked_since_boot_result(int32_t user)
{
    (void)user;
    return HAKIOS_VPN_MKB_UNLOCKED_SINCE_BOOT;
}

void
hakios_vpn_build_abs_tramp(uint32_t out[4], uint64_t hook_addr)
{
    if (out == NULL) {
        return;
    }
    out[0] = 0x58000050u; /* ldr x16, #8 */
    out[1] = 0xd61f0200u; /* br x16 */
    out[2] = (uint32_t)(hook_addr & 0xffffffffu);
    out[3] = (uint32_t)((hook_addr >> 32) & 0xffffffffu);
}

void
hakios_vpn_build_screen_lock_tramp(uint32_t out[4], uint64_t hook_addr)
{
    hakios_vpn_build_abs_tramp(out, hook_addr);
}
