// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vpn_ops.c — r953 hakios_vpn_ops.c 主机单测（O2 与 ASan/UBSan）
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hakios_vpn_ops.h"

struct mock_notify_rec {
    char name[96];
    int token;
    uint64_t state;
    int state_set;
    int posted;
    int canceled;
};

static struct mock_notify_rec g_recs[8];
static size_t g_rec_count = 0u;
static int g_reg_calls = 0;
static int g_next_token = 0; /* 刻意从 0 起步，验证 token == 0 正常处理 */
static int g_fail_register_idx = -1;

static void
mock_reset(int start_token, int fail_idx)
{
    memset(g_recs, 0, sizeof(g_recs));
    g_rec_count = 0u;
    g_reg_calls = 0;
    g_next_token = start_token;
    g_fail_register_idx = fail_idx;
}

static int
mock_register_check(const char *name, int *out_token)
{
    int idx = g_reg_calls++;
    if (g_fail_register_idx == idx) {
        *out_token = -1;
        return 1;
    }
    struct mock_notify_rec *r = &g_recs[g_rec_count++];
    snprintf(r->name, sizeof(r->name), "%s", name);
    r->token = g_next_token++;
    *out_token = r->token;
    return 0;
}

static int
mock_set_state(int token, uint64_t state)
{
    for (size_t i = 0; i < g_rec_count; ++i) {
        if (g_recs[i].token == token) {
            g_recs[i].state = state;
            g_recs[i].state_set = 1;
            return 0;
        }
    }
    return 1;
}

static int
mock_post(const char *name)
{
    for (size_t i = 0; i < g_rec_count; ++i) {
        if (strcmp(g_recs[i].name, name) == 0) {
            g_recs[i].posted++;
            return 0;
        }
    }
    return 0;
}

static void
mock_cancel(int token)
{
    for (size_t i = 0; i < g_rec_count; ++i) {
        if (g_recs[i].token == token) {
            g_recs[i].canceled++;
            return;
        }
    }
}

static void
test_dirs(void)
{
    char tmpl[] = "/tmp/r953-vpn-ops-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);
    char small[4];

    /* 首次创建 14/14 */
    size_t n1 = hakios_vpn_ensure_all_dirs(root, false);
    assert(n1 == 14u);

    /* 验证权限均为 0755 */
    for (size_t i = 0; i < hakios_vpn_policy_dir_count(); ++i) {
        char full[PATH_MAX];
        assert(hakios_vpn_compose_dir_path(full, sizeof(full), root, i));
        struct stat st;
        assert(lstat(full, &st) == 0);
        assert(S_ISDIR(st.st_mode));
        assert((st.st_mode & 07777u) == 0755u);
    }

    /* 验证 r953 新增 3 个关键目录 */
    char phone[PATH_MAX];
    assert(hakios_vpn_compose_dir_path(phone, sizeof(phone), root, 10));
    char any_dir[PATH_MAX];
    assert(hakios_vpn_compose_dir_path(any_dir, sizeof(any_dir), root, 11));
    char followup[PATH_MAX];
    assert(hakios_vpn_compose_dir_path(followup, sizeof(followup), root, 12));
    assert(strcmp(kHakiosVpnDirs[12].path, "/private/var/mobile/Library/CoreFollowUp") == 0);
    char followup_expect[PATH_MAX];
    int fe_n = snprintf(followup_expect, sizeof(followup_expect), "%s%s",
                        root, "/private/var/mobile/Library/CoreFollowUp");
    assert(fe_n > 0 && (size_t)fe_n < sizeof(followup_expect));
    assert(strcmp(followup, followup_expect) == 0);
    struct stat st_new;
    assert(lstat(phone, &st_new) == 0 && S_ISDIR(st_new.st_mode));
    assert(lstat(any_dir, &st_new) == 0 && S_ISDIR(st_new.st_mode));
    assert(lstat(followup, &st_new) == 0 && S_ISDIR(st_new.st_mode));

    /* 二次调用幂等 14/14 */
    size_t n2 = hakios_vpn_ensure_all_dirs(root, false);
    assert(n2 == 14u);

    /* r956 HakiosPersist 持久化目录树：路径拼装 + 7/7 幂等创建 + 权限 0755 */
    char p0[PATH_MAX], p1[PATH_MAX], p2[PATH_MAX], p3[PATH_MAX], p4[PATH_MAX], p5[PATH_MAX], p6[PATH_MAX];
    assert(hakios_vpn_compose_persist_path(p0, sizeof(p0), NULL, 0));
    assert(strcmp(p0, "/private/var/mobile/Library/HakiosPersist/Shadowrocket") == 0);
    assert(hakios_vpn_compose_persist_path(p1, sizeof(p1), NULL, 1));
    assert(strcmp(p1, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Library") == 0);
    assert(hakios_vpn_compose_persist_path(p2, sizeof(p2), NULL, 2));
    assert(strcmp(p2, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Library/Preferences") == 0);
    assert(hakios_vpn_compose_persist_path(p3, sizeof(p3), NULL, 3));
    assert(strcmp(p3, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Library/Application Support") == 0);
    assert(hakios_vpn_compose_persist_path(p4, sizeof(p4), NULL, 4));
    assert(strcmp(p4, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Documents") == 0);
    assert(hakios_vpn_compose_persist_path(p5, sizeof(p5), NULL, 5));
    assert(strcmp(p5, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Library/Caches") == 0);
    assert(hakios_vpn_compose_persist_path(p6, sizeof(p6), NULL, 6));
    assert(strcmp(p6, "/private/var/mobile/Library/HakiosPersist/Shadowrocket/Library/Keychains") == 0);
    assert(!hakios_vpn_compose_persist_path(small, sizeof(small), root, 0));
    assert(!hakios_vpn_compose_persist_path(small, 0, root, 0));
    assert(!hakios_vpn_compose_persist_path(NULL, 16, root, 0));
    assert(!hakios_vpn_compose_persist_path(p0, sizeof(p0), root, 7));

    size_t pn1 = hakios_vpn_ensure_persist_dirs(root, false);
    assert(pn1 == 7u);
    size_t pn2 = hakios_vpn_ensure_persist_dirs(root, false);
    assert(pn2 == 7u);
    for (size_t i = 0; i < hakios_vpn_policy_persist_subdir_count(); ++i) {
        char full[PATH_MAX];
        assert(hakios_vpn_compose_persist_path(full, sizeof(full), root, i));
        struct stat pst;
        assert(lstat(full, &pst) == 0);
        assert(S_ISDIR(pst.st_mode));
        assert((pst.st_mode & 07777u) == 0755u);
    }

    /* 确认根分区 /Library/CoreFollowUp 不再被创建（/ 只读，原厂 followupd 真实路径为 mobile） */
    char old_root_followup[PATH_MAX];
    int of_n = snprintf(old_root_followup, sizeof(old_root_followup), "%s/Library/CoreFollowUp", root);
    assert(of_n > 0 && (size_t)of_n < sizeof(old_root_followup));
    struct stat st_old;
    assert(lstat(old_root_followup, &st_old) != 0);

    /* 边界检查 */
    assert(!hakios_vpn_compose_dir_path(NULL, 16, root, 0));
    assert(!hakios_vpn_compose_dir_path(small, 0, root, 0));
    assert(!hakios_vpn_compose_dir_path(small, sizeof(small), root, 0));
    assert(!hakios_vpn_compose_dir_path(small, sizeof(small), root, 999));
    assert(!hakios_vpn_mkdir_p(NULL, 0755u));
    assert(!hakios_vpn_mkdir_p("relative/path", 0755u));

    /* 清理临时目录 */
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    assert(system(cmd) == 0);
}

static void
test_notifies(void)
{
    struct hakios_vpn_notify_ops ops = {
        .register_check = mock_register_check,
        .set_state = mock_set_state,
        .post = mock_post,
        .cancel = mock_cancel,
    };

    /* 正常三态（含 token == 0） */
    mock_reset(0, -1);
    size_t posted = hakios_vpn_post_all_notifies(&ops);
    assert(posted == 3u);
    assert(g_rec_count == 3u);
    assert(g_recs[0].token == 0 && g_recs[0].state == 1u && g_recs[0].state_set == 1 &&
           g_recs[0].posted == 1 && g_recs[0].canceled == 1);
    assert(g_recs[1].token == 1 && g_recs[1].state == 0u && g_recs[1].state_set == 1 &&
           g_recs[1].posted == 1 && g_recs[1].canceled == 1);
    assert(g_recs[2].token == 2 && g_recs[2].state == 0u && g_recs[2].state_set == 1 &&
           g_recs[2].posted == 1 && g_recs[2].canceled == 1);

    /* token < 0 或 register 失败：不调用 set_state/cancel，仍完成 post */
    mock_reset(10, 1);
    posted = hakios_vpn_post_all_notifies(&ops);
    assert(posted == 3u);
    assert(g_rec_count == 2u);

    /* ops == NULL 安全返回 0 */
    assert(hakios_vpn_post_all_notifies(NULL) == 0u);
}

static void
test_screen_lock_and_mkb_and_tramp(void)
{
    /* MCSBGetScreenLockStatus NULL 安全 */
    uint8_t a = 0xFFu, b = 0xFFu;
    assert(hakios_vpn_screen_lock_result(123u, &a, &b) == 0);
    assert(a == 0u && b == 0u);

    a = 0xAAu;
    assert(hakios_vpn_screen_lock_result(0u, &a, NULL) == 0);
    assert(a == 0u);

    b = 0xBBu;
    assert(hakios_vpn_screen_lock_result(0u, NULL, &b) == 0);
    assert(b == 0u);

    assert(hakios_vpn_screen_lock_result(0u, NULL, NULL) == 0);

    /* MobileKeyBag 无 SEP 返回值对齐无密码已解锁真机 */
    assert(hakios_vpn_mkb_lock_state_result(NULL) == 3);
    int dummy_opt = 42;
    assert(hakios_vpn_mkb_lock_state_result(&dummy_opt) == 3);
    assert(hakios_vpn_mkb_unlocked_since_boot_result() == 1);
    assert(hakios_vpn_mkb_user_unlocked_since_boot_result(501) == 1);
    assert(hakios_vpn_mkb_user_unlocked_since_boot_result(0) == 1);

    /* 16B 绝对跳板编码校验（通用与屏锁封装等价） */
    uint32_t tramp1[4] = { 0, 0, 0, 0 };
    uint32_t tramp2[4] = { 0, 0, 0, 0 };
    uint64_t addr = 0x0000000189abcdefULL;
    hakios_vpn_build_abs_tramp(tramp1, addr);
    hakios_vpn_build_screen_lock_tramp(tramp2, addr);
    assert(tramp1[0] == 0x58000050u); /* ldr x16, #8 */
    assert(tramp1[1] == 0xd61f0200u); /* br x16 */
    assert(tramp1[2] == 0x89abcdefu);
    assert(tramp1[3] == 0x00000001u);
    assert(memcmp(tramp1, tramp2, sizeof(tramp1)) == 0);

    /* NULL 防护 */
    hakios_vpn_build_abs_tramp(NULL, addr);
    hakios_vpn_build_screen_lock_tramp(NULL, addr);
}

int
main(void)
{
    test_dirs();
    test_notifies();
    test_screen_lock_and_mkb_and_tramp();
    printf("PASS: test_vpn_ops (dirs=14/14 idempotent, persist_dirs=7/7 idempotent, notifies=3/3 tok0, screen_lock+mkb+tramp OK)\n");
    return 0;
}
