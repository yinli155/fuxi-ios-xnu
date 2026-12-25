// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_r943_pkgclient.c — idroid-pkgclient 纯 C 鉴权与重启判定主机单测（O2 + ASan/UBSan）
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "idroid_pkgclient_core.h"

int
main(void)
{
    int direct = -1;

    /* 1. 合法容器路径 Sileo.app/giveMeRoot 由同目录 Sileo.app/Sileo 拉起 -> 返回 1 */
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/11111111-2222-3333-4444-555555555555/Sileo.app/giveMeRoot",
               "/private/var/containers/Bundle/Application/11111111-2222-3333-4444-555555555555/Sileo.app/Sileo",
               true, 501u, &direct) == 1);
    assert(direct == 0);

    /* 2. 合法 /private/var/jb/Applications/Sileo.app/giveMeRoot -> 返回 1 */
    assert(pkgclient_eval_caller(
               "/private/var/jb/Applications/Sileo.app/giveMeRoot",
               "/private/var/jb/Applications/Sileo.app/Sileo",
               true, 501u, &direct) == 1);
    assert(direct == 0);

    /* 3. 父进程不匹配（跨容器、普通 App、或缺少父进程）-> 严格拒绝 (0) */
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/AAAA/Sileo.app/giveMeRoot",
               "/private/var/containers/Bundle/Application/BBBB/Sileo.app/Sileo",
               true, 501u, &direct) == 0);
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/AAAA/Sileo.app/giveMeRoot",
               "/usr/bin/bash",
               true, 0u, &direct) == 0);
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/AAAA/Sileo.app/giveMeRoot",
               NULL, false, 0u, &direct) == 0);
    assert(pkgclient_eval_caller(
               "/tmp/Sileo.app/giveMeRoot",
               "/tmp/Sileo.app/Sileo",
               true, 501u, &direct) == 0);

    /* 4. 重启辅助工具：Sileo/Preferences/SpringBoard/App/Shell/托孤拉起 -> 1（走 socket rebootOnly）；
     *    root 直跑 -> 2；恶意/未知路径 -> 0；逃生阀 strict=true 退回仅 Sileo/root */
    const char *helpers[] = {
        "/private/var/jb/usr/bin/sbreload",
        "/private/var/jb/usr/bin/ldrestart",
        "/private/var/jb/usr/bin/launchctl",
        "/private/var/jb/sbin/reboot",
    };
    for (size_t i = 0; i < sizeof(helpers) / sizeof(helpers[0]); ++i) {
        assert(pkgclient_eval_caller(
                   helpers[i],
                   "/private/var/containers/Bundle/Application/UUID/Sileo.app/Sileo",
                   true, 501u, &direct) == 1);
        assert(direct == 1);

        assert(pkgclient_eval_caller(helpers[i], "/var/jb/bin/sh", true, 0u, &direct) == 2);
        assert(direct == 1);

        /* r958: Preferences (Myrtle), SpringBoard (CC), TrollStore/app, shell, reparented -> 1 */
        assert(pkgclient_eval_caller(
                   helpers[i], "/Applications/Preferences.app/Preferences", true, 501u, &direct) == 1);
        assert(direct == 1);
        assert(pkgclient_eval_caller(
                   helpers[i], "/System/Library/CoreServices/SpringBoard.app/SpringBoard", true, 501u, &direct) == 1);
        assert(direct == 1);
        assert(pkgclient_eval_caller(
                   helpers[i], "/private/var/containers/Bundle/Application/UUID/TrollStore.app/TrollStore",
                   true, 501u, &direct) == 1);
        assert(direct == 1);
        assert(pkgclient_eval_caller(
                   helpers[i], "/private/var/jb/Applications/NewTerm.app/NewTerm", true, 501u, &direct) == 1);
        assert(direct == 1);
        assert(pkgclient_eval_caller(helpers[i], "/var/jb/bin/sh", true, 501u, &direct) == 1);
        assert(direct == 1);
        assert(pkgclient_eval_caller(helpers[i], NULL, false, 501u, &direct) == 1);
        assert(direct == 1);

        /* 拒绝 /tmp 或路径穿越调用者 */
        assert(pkgclient_eval_caller(helpers[i], "/tmp/evil", true, 501u, &direct) == 0);
        assert(pkgclient_eval_caller(helpers[i], "/Applications/../tmp/evil", true, 501u, &direct) == 0);

        /* 逃生阀 strict_sbreload_auth=true 精确恢复 r943 仅 Sileo/root 策略 */
        assert(pkgclient_eval_caller_ex(
                   helpers[i], "/Applications/Preferences.app/Preferences", true, 501u, true, &direct) == 0);
        assert(pkgclient_eval_caller_ex(
                   helpers[i], "/var/jb/bin/sh", true, 501u, true, &direct) == 0);
        assert(pkgclient_eval_caller_ex(
                   helpers[i], "/private/var/containers/Bundle/Application/UUID/Sileo.app/Sileo",
                   true, 501u, true, &direct) == 1);
    }

    /* 4b. giveMeRoot 严禁被 r958 放宽：Preferences/SpringBoard 拉起 giveMeRoot 仍严格拒绝 */
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/AAAA/Sileo.app/giveMeRoot",
               "/Applications/Preferences.app/Preferences",
               true, 501u, &direct) == 0);
    assert(pkgclient_eval_caller(
               "/private/var/containers/Bundle/Application/AAAA/Sileo.app/giveMeRoot",
               "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
               true, 501u, &direct) == 0);

    /* 5. launchctl 参数与 backboardd 深度重启判定 */
    const char *av1[] = { "launchctl", "reboot" };
    const char *av2[] = { "launchctl", "kickstart", "-k", "system/com.apple.SpringBoard" };
    const char *av3[] = { "launchctl", "stop", "com.apple.springboard" };
    const char *av4[] = { "launchctl", "list" };
    const char *av5[] = { "launchctl", "kickstart", "system/com.apple.wifid" };
    const char *av6[] = { "launchctl", "kickstart", "-k", "system/com.apple.backboardd" };
    assert(pkgclient_launchctl_should_restart(2, av1));
    assert(pkgclient_launchctl_restart_mode(2, av1) == 2);
    assert(pkgclient_launchctl_should_restart(4, av2));
    assert(pkgclient_launchctl_restart_mode(4, av2) == 1);
    assert(pkgclient_launchctl_should_restart(3, av3));
    assert(pkgclient_launchctl_restart_mode(3, av3) == 1);
    assert(!pkgclient_launchctl_should_restart(2, av4));
    assert(!pkgclient_launchctl_should_restart(3, av5));
    assert(!pkgclient_launchctl_should_restart(4, av6));
    assert(!pkgclient_direct_helper_include_backboard("sbreload", 1, av1));
    assert(pkgclient_direct_helper_include_backboard("ldrestart", 1, av1));
    assert(pkgclient_direct_helper_include_backboard("reboot", 1, av1));
    assert(pkgclient_direct_helper_include_backboard("launchctl", 2, av1));
    assert(!pkgclient_direct_helper_include_backboard("launchctl", 4, av2));

    printf("PASS: test_r958_pkgclient\n");
    return 0;
}
