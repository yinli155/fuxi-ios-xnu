// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vpn_policy.c — r953 hakios_vpn_policy.h 主机单测（O2 与 ASan/UBSan）
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hakios_vpn_policy.h"

int
main(void)
{
    /* 1. 白名单进程（仅 5 个：profiled / nehelper / coreauthd / Preferences / followupd） */
    assert(hakios_vpn_policy_process_allowed("profiled"));
    assert(hakios_vpn_policy_process_allowed("/usr/libexec/profiled"));
    assert(hakios_vpn_policy_process_allowed("nehelper"));
    assert(hakios_vpn_policy_process_allowed("/usr/libexec/nehelper"));
    assert(hakios_vpn_policy_process_allowed("coreauthd"));
    assert(hakios_vpn_policy_process_allowed(
        "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd"));
    assert(hakios_vpn_policy_process_allowed("Preferences"));
    assert(hakios_vpn_policy_process_allowed("/Applications/Preferences.app/Preferences"));
    assert(hakios_vpn_policy_process_allowed("followupd"));
    assert(hakios_vpn_policy_process_allowed(
        "/System/Library/PrivateFrameworks/CoreFollowUp.framework/followupd"));

    /* 非目标进程与近似名必须严格拒绝 */
    assert(!hakios_vpn_policy_process_allowed(NULL));
    assert(!hakios_vpn_policy_process_allowed(""));
    assert(!hakios_vpn_policy_process_allowed("/"));
    assert(!hakios_vpn_policy_process_allowed("SpringBoard"));
    assert(!hakios_vpn_policy_process_allowed("Chrome"));
    assert(!hakios_vpn_policy_process_allowed("Sileo"));
    assert(!hakios_vpn_policy_process_allowed("profiled_extra"));
    assert(!hakios_vpn_policy_process_allowed("myprofiled"));
    assert(!hakios_vpn_policy_process_allowed("Preferences_extra"));
    assert(!hakios_vpn_policy_process_allowed("followupd_extra"));
    assert(!hakios_vpn_policy_process_allowed("myfollowupd"));
    assert(!hakios_vpn_policy_process_allowed("MobileSafari"));

    /* 2. boot setup 分流：仅 4 个守护进程执行目录/notify，Preferences 跳过 */
    assert(hakios_vpn_policy_needs_boot_setup("profiled"));
    assert(hakios_vpn_policy_needs_boot_setup("/usr/libexec/nehelper"));
    assert(hakios_vpn_policy_needs_boot_setup("coreauthd"));
    assert(hakios_vpn_policy_needs_boot_setup("followupd"));
    assert(hakios_vpn_policy_needs_boot_setup(
        "/System/Library/PrivateFrameworks/CoreFollowUp.framework/followupd"));
    assert(!hakios_vpn_policy_needs_boot_setup("Preferences"));
    assert(!hakios_vpn_policy_needs_boot_setup("/Applications/Preferences.app/Preferences"));
    assert(!hakios_vpn_policy_needs_boot_setup(NULL));
    assert(!hakios_vpn_policy_needs_boot_setup(""));

    /* 3. 逃生阀解析与常量 */
    assert(strcmp(HAKIOS_VPN_KILL_ENV, "HAKIOS_R953_NO_VPN_FIX") == 0);
    assert(strcmp(HAKIOS_VPN_KILL_ENV_R952, "HAKIOS_R952_NO_VPN_FIX") == 0);
    assert(strcmp(HAKIOS_VPN_KILL_ENV_LEGACY, "HAKIOS_R951_NO_VPN_FIX") == 0);
    assert(hakios_vpn_policy_disabled("1"));
    assert(!hakios_vpn_policy_disabled(NULL));
    assert(!hakios_vpn_policy_disabled(""));
    assert(!hakios_vpn_policy_disabled("0"));
    assert(!hakios_vpn_policy_disabled("10"));
    assert(!hakios_vpn_policy_disabled("true"));

    /* 4. 目录、通知及 MKB/LA 常量校验 */
    assert(HAKIOS_VPN_MAX_PROCS == 5u);
    assert(hakios_vpn_policy_dir_count() == 14u);
    assert(hakios_vpn_policy_notify_count() == 3u);
    assert(HAKIOS_VPN_MKB_LOCK_STATE_DISABLED == 3);
    assert(HAKIOS_VPN_MKB_UNLOCKED_SINCE_BOOT == 1);
    assert(HAKIOS_VPN_LA_ERR_PASSCODE_NOT_SET == -5);

    for (size_t i = 0; i < hakios_vpn_policy_dir_count(); ++i) {
        assert(kHakiosVpnDirs[i].path != NULL);
        assert(kHakiosVpnDirs[i].path[0] == '/');
        assert(kHakiosVpnDirs[i].mode == 0755u);
    }
    bool has_phone = false, has_any = false, has_followup = false, has_old_followup = false;
    for (size_t i = 0; i < hakios_vpn_policy_dir_count(); ++i) {
        if (strcmp(kHakiosVpnDirs[i].path,
                   "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/phone") == 0) {
            has_phone = true;
        }
        if (strcmp(kHakiosVpnDirs[i].path,
                   "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/any") == 0) {
            has_any = true;
        }
        if (strcmp(kHakiosVpnDirs[i].path, "/private/var/mobile/Library/CoreFollowUp") == 0) {
            has_followup = true;
            assert(kHakiosVpnDirs[i].uid == 501u && kHakiosVpnDirs[i].gid == 501u);
        }
        if (strcmp(kHakiosVpnDirs[i].path, "/Library/CoreFollowUp") == 0) {
            has_old_followup = true;
        }
    }
    assert(has_phone && has_any && has_followup && !has_old_followup);

    assert(kHakiosVpnNotifyStates[0] == 1);
    assert(kHakiosVpnNotifyStates[1] == 0);
    assert(kHakiosVpnNotifyStates[2] == 0);
    assert(strcmp(kHakiosVpnNotifies[0], "com.apple.mobile.keybagd.first_unlock") == 0);
    assert(strcmp(kHakiosVpnNotifies[1], "com.apple.mobile.keybagd.lock_status") == 0);
    assert(strcmp(kHakiosVpnNotifies[2], "com.apple.mobile.keybagd.passcode_status") == 0);

    /* 5. ModuleACM -> LAError -5 消息分类器与 keepalive 边界 */
    assert(hakios_vpn_policy_la_message_is_acm_failure("ACMContextCreate failed: -1"));
    assert(hakios_vpn_policy_la_message_is_acm_failure(
        "ACMContextCreateWithExternalForm failed."));
    assert(!hakios_vpn_policy_la_message_is_acm_failure(NULL));
    assert(!hakios_vpn_policy_la_message_is_acm_failure(""));
    assert(!hakios_vpn_policy_la_message_is_acm_failure("some other internal failure"));
    assert(hakios_vpn_policy_clamp_keepalive(0) == HAKIOS_VPN_KEEPALIVE_DEFAULT);
    assert(hakios_vpn_policy_clamp_keepalive(-5) == HAKIOS_VPN_KEEPALIVE_DEFAULT);
    assert(hakios_vpn_policy_clamp_keepalive(25) == 25);
    assert(hakios_vpn_policy_clamp_keepalive(9999) == HAKIOS_VPN_KEEPALIVE_MAX);

    /* 6. 日志配额上限 */
    unsigned used = 0u;
    for (unsigned i = 0; i < HAKIOS_VPN_LOG_QUOTA; ++i) {
        assert(hakios_vpn_policy_log_quota_ok(&used, HAKIOS_VPN_LOG_QUOTA));
    }
    assert(used == HAKIOS_VPN_LOG_QUOTA);
    assert(!hakios_vpn_policy_log_quota_ok(&used, HAKIOS_VPN_LOG_QUOTA));
    assert(!hakios_vpn_policy_log_quota_ok(NULL, HAKIOS_VPN_LOG_QUOTA));

    /* 7. utun 排序（IPv4 > 非 link-local IPv6 > link-local IPv6 > 无地址） */
    assert(hakios_vpn_policy_utun_rank(false, false, false) == 0);
    assert(hakios_vpn_policy_utun_rank(true, true, false) == 3);
    assert(hakios_vpn_policy_utun_rank(true, true, true) == 3);
    assert(hakios_vpn_policy_utun_rank(true, false, false) == 2);
    assert(hakios_vpn_policy_utun_rank(true, false, true) == 1);
    assert(hakios_vpn_policy_utun_rank(false, true, false) == 0);

    /* 8. r956 持久化验证常量与 HakiosPersist 7 子目录策略 */
    assert(strcmp(HAKIOS_PERSIST_APPGROUP_ID, "group.com.liguangming.Shadowrocket") == 0);
    assert(strcmp(HAKIOS_PERSIST_APPGROUP_PARENT,
                  "/private/var/mobile/Library/HakiosPersist") == 0);
    assert(strcmp(HAKIOS_PERSIST_APPGROUP_PATH,
                  "/private/var/mobile/Library/HakiosPersist/Shadowrocket") == 0);
    assert(strstr(HAKIOS_PERSIST_APPGROUP_PATH, "/Containers/") == NULL);
    assert(strcmp(HAKIOS_PERSIST_KC_SERVICE, "com.hakios.r953.persist.probe") == 0);
    assert(strcmp(HAKIOS_PERSIST_KC_ACCOUNT, "probe") == 0);
    assert(hakios_vpn_policy_persist_subdir_count() == 7u);
    assert(strcmp(kHakiosPersistSubdirs[0], "") == 0);
    assert(strcmp(kHakiosPersistSubdirs[1], "/Library") == 0);
    assert(strcmp(kHakiosPersistSubdirs[2], "/Library/Preferences") == 0);
    assert(strcmp(kHakiosPersistSubdirs[3], "/Library/Application Support") == 0);
    assert(strcmp(kHakiosPersistSubdirs[4], "/Documents") == 0);
    assert(strcmp(kHakiosPersistSubdirs[5], "/Library/Caches") == 0);
    assert(strcmp(kHakiosPersistSubdirs[6], "/Library/Keychains") == 0);

    printf("PASS: test_vpn_policy (5 procs, boot_split=4/1, 14 dirs, persist_subdirs=7, 3 notifies, utun_rank, quota=%u)\n",
           HAKIOS_VPN_LOG_QUOTA);
    return 0;
}
