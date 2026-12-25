// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_r958_pkgd_respring.c — r958 hakios-jb-pkgd Respring 鉴权策略与 launchctl backboardd 深度重启主机单测（O2 + ASan/UBSan）
 */
#define _GNU_SOURCE
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "jb_launchdaemons_policy.h"
#include "jb_pkgd_policy.h"

int
main(void)
{
    char bdir[PATH_MAX];
    bool reboot_only = false;

    /* 1. Sileo giveMeRoot 完整权限与严格隔离（绝不被 r958 放宽） */
    assert(pkgd_validate_peer_paths_ex(
               "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/giveMeRoot",
               "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/Sileo",
               42, false, bdir, sizeof(bdir), &reboot_only) == 1);
    assert(!reboot_only);
    assert(strcmp(bdir, "/private/var/containers/Bundle/Application/UUID-1/Sileo.app") == 0);

    /* 非 Sileo 拉起 giveMeRoot 或 ppid=1 拉起 giveMeRoot 均严格拒绝 */
    assert(pkgd_validate_peer_paths_ex(
               "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/giveMeRoot",
               "/Applications/Preferences.app/Preferences",
               42, false, bdir, sizeof(bdir), &reboot_only) == 0);
    assert(pkgd_validate_peer_paths_ex(
               "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/giveMeRoot",
               "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
               42, false, bdir, sizeof(bdir), &reboot_only) == 0);
    assert(pkgd_validate_peer_paths_ex(
               "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/giveMeRoot",
               "", 1, false, bdir, sizeof(bdir), &reboot_only) == 0);

    /* 2. r958 直连重启工具：Preferences (Myrtle), SpringBoard (CC), TrollStore, Shell, PID1 -> kind=3 + rebootOnly=true */
    const char *helpers[] = {
        "/private/var/jb/usr/bin/sbreload",
        "/private/var/jb/usr/bin/ldrestart",
        "/private/var/jb/usr/bin/launchctl",
        "/private/var/jb/sbin/reboot",
    };
    const char *trusted_parents[] = {
        "/Applications/Preferences.app/Preferences",
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
        "/private/var/containers/Bundle/Application/UUID-2/TrollStore.app/TrollStore",
        "/private/var/jb/Applications/NewTerm.app/NewTerm",
        "/bin/sh",
        "/private/var/jb/bin/sh",
        "/private/var/jb/usr/bin/bash",
    };

    for (size_t i = 0u; i < sizeof(helpers) / sizeof(helpers[0]); ++i) {
        /* Sileo 拉起重启工具仍走 kind=2 + bundle_dir 校验 */
        reboot_only = false;
        assert(pkgd_validate_peer_paths_ex(
                   helpers[i],
                   "/private/var/containers/Bundle/Application/UUID-1/Sileo.app/Sileo",
                   42, false, bdir, sizeof(bdir), &reboot_only) == 2);
        assert(reboot_only);
        assert(strcmp(bdir, "/private/var/containers/Bundle/Application/UUID-1/Sileo.app") == 0);

        /* 本地可信调用者走 kind=3 + 强制 reboot_only=true */
        for (size_t j = 0u; j < sizeof(trusted_parents) / sizeof(trusted_parents[0]); ++j) {
            reboot_only = false;
            assert(pkgd_validate_peer_paths_ex(
                       helpers[i], trusted_parents[j], 100, false, bdir, sizeof(bdir), &reboot_only) == 3);
            assert(reboot_only);

            /* 逃生阀 strict_sbreload_auth=true 拒绝非 Sileo 调用者 */
            assert(pkgd_validate_peer_paths_ex(
                       helpers[i], trusted_parents[j], 100, true, bdir, sizeof(bdir), &reboot_only) == 0);
        }

        /* 双 fork 托孤给 launchd (ppid==1) 在非 strict 模式下走 kind=3 + reboot_only=true */
        reboot_only = false;
        assert(pkgd_validate_peer_paths_ex(
                   helpers[i], "", 1, false, bdir, sizeof(bdir), &reboot_only) == 3);
        assert(reboot_only);
        assert(pkgd_validate_peer_paths_ex(
                   helpers[i], "", 1, true, bdir, sizeof(bdir), &reboot_only) == 0);

        /* 拒绝 /tmp 与路径遍历 */
        assert(pkgd_validate_peer_paths_ex(
                   helpers[i], "/tmp/evil", 100, false, bdir, sizeof(bdir), &reboot_only) == 0);
        assert(pkgd_validate_peer_paths_ex(
                   helpers[i], "/Applications/../tmp/evil", 100, false, bdir, sizeof(bdir), &reboot_only) == 0);
    }

    /* 3. launchctl SpringBoard 注销 + userspace reboot + r954 合同拒绝 arbitrary kickstart */
    const char *tgt = NULL;
    char *av_sb[] = { (char *)"launchctl", (char *)"kickstart", (char *)"-k", (char *)"system/com.apple.SpringBoard" };
    char *av_bb[] = { (char *)"launchctl", (char *)"kickstart", (char *)"-k", (char *)"system/com.apple.backboardd" };
    char *av_rb[] = { (char *)"launchctl", (char *)"reboot", (char *)"userspace" };
    char *av_bad[] = { (char *)"launchctl", (char *)"kickstart", (char *)"system/com.apple.wifid" };
    assert(jb_ld_parse_launchctl_action(4u, av_sb, &tgt) == JB_LCTL_SBRELOAD);
    assert(jb_ld_parse_launchctl_action(4u, av_bb, &tgt) == JB_LCTL_DENY);
    assert(jb_ld_parse_launchctl_action(3u, av_rb, &tgt) == JB_LCTL_REBOOT_USERSPACE);
    assert(jb_ld_parse_launchctl_action(3u, av_bad, &tgt) == JB_LCTL_DENY);

    /* 4. 逃生阀环境变量解析 */
    assert(pkgd_is_env_truthy("1"));
    assert(pkgd_is_env_truthy("true"));
    assert(pkgd_is_env_truthy("TRUE"));
    assert(pkgd_is_env_truthy("yes"));
    assert(!pkgd_is_env_truthy(NULL));
    assert(!pkgd_is_env_truthy(""));
    assert(!pkgd_is_env_truthy("0"));

    puts("PASS: test_r958_pkgd_respring");
    return 0;
}
