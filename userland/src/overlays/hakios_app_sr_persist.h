// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_app_r956_sr_persist.h — r956 Shadowrocket / PacketTunnel 跨重启持久化根治纯 C 策略头
 * （供 inject_sr_persist_r956.m 与 Host O2+ASan/UBSan 单测同源共用）
 *
 * 根治 r953 五大缺口：
 *   1. 权威持久目录迁出 /private/var/mobile/Containers/Shared/AppGroup/（containermanagerd
 *      rebootContainerManagerCleanupWithCompletion: 每次重启递归删除非 UUID 孤儿目录），
 *      改落盘至 containermanagerd 不可见的 /private/var/mobile/Library/HakiosPersist/Shadowrocket；
 *   2. 强制确定性 AppGroup 重定向 + 首次无损迁移（兼容 TrollStore UUID / 旧 AppGroup 历史数据）；
 *   3. NSUserDefaults 与影子 Keychain 真双写（HakiosPersist 主盘 + <Home>/Library 备盘）
 *      + F_FULLFSYNC + rename 后父目录 fsync；
 *   4. 影子 Keychain 修复 kSecAttrSynchronizableAny ("syna") 通配符匹配；
 *   5. 影子 Keychain 实现确定性 NSData 持久引用（r_Persistent / v_PersistentRef）。
 */
#ifndef HAKIOS_APP_R956_SR_PERSIST_H
#define HAKIOS_APP_R956_SR_PERSIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define HAKIOS_R956_SR_KILL_ENV              "HAKIOS_R956_NO_SR_PERSIST"
#define HAKIOS_R956_SR_KILL_ENV_LEGACY       "HAKIOS_R953_NO_SR_PERSIST"

#define HAKIOS_R956_SR_APPGROUP_ID           "group.com.liguangming.Shadowrocket"
#define HAKIOS_R956_SR_APPGROUP_PREFIX       "group.com.liguangming."

/* containermanagerd 免疫权威持久根目录（501:501 0755） */
#define HAKIOS_R956_SR_PERSIST_PARENT        "/private/var/mobile/Library/HakiosPersist"
#define HAKIOS_R956_SR_PERSIST_ROOT          "/private/var/mobile/Library/HakiosPersist/Shadowrocket"

/* 旧版 r953 AppGroup 路径：仅作一次性只读迁移源，绝不再作为主写盘路径 */
#define HAKIOS_R956_SR_LEGACY_APPGROUP_PARENT "/private/var/mobile/Containers/Shared/AppGroup"
#define HAKIOS_R956_SR_LEGACY_APPGROUP_PATH   "/private/var/mobile/Containers/Shared/AppGroup/group.com.liguangming.Shadowrocket"

#define HAKIOS_R956_SR_KC_DIR                "/Library/Keychains"
#define HAKIOS_R956_SR_KC_STORE              "/Library/Keychains/sr_kc_v1.plist"
#define HAKIOS_R956_SR_KC_ACCESSIBLE         "cku"
#define HAKIOS_R956_SR_KC_ATTR_PDMN          "pdmn"
#define HAKIOS_R956_SR_KC_ATTR_ACCC          "accc"
#define HAKIOS_R956_SR_KC_ATTR_AGRP          "agrp"
#define HAKIOS_R956_SR_KC_ATTR_SYNC          "sync"
#define HAKIOS_R956_SR_KC_SYNC_ANY           "syna"
#define HAKIOS_R956_SR_KC_PREF_PREFIX        "HKSR_PREF_V1:"
#define HAKIOS_R956_SR_KC_PREF_PREFIX_LEN    13u
#define HAKIOS_R956_SR_KC_MAX_ID_LEN         128u

#define HAKIOS_R956_SR_MAX_PATH              512u
#define HAKIOS_R956_SR_MAX_GROUP_ID          128u
#define HAKIOS_R956_SR_LOG_QUOTA             12u
#define HAKIOS_R956_SR_MIGRATE_MAX_DEPTH     6u

/* Shadowrocket 持久根子目录（7 项，含 Keychains，与 vpnfix 预建严格一致） */
static const char *const kHakiosR956SrSubdirs[] = {
    "",
    "/Library",
    "/Library/Preferences",
    "/Library/Application Support",
    "/Documents",
    "/Library/Caches",
    "/Library/Keychains",
};

static inline size_t
hakios_r956_sr_subdir_count(void)
{
    return sizeof(kHakiosR956SrSubdirs) / sizeof(kHakiosR956SrSubdirs[0]);
}

static inline const char *
hakios_r956_sr_basename(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return "";
    }
    const char *base = path;
    for (const char *p = path; *p != '\0'; ++p) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    return base;
}

static inline bool
hakios_r956_sr_kill_switch(const char *env_val)
{
    return env_val != NULL && env_val[0] == '1' && env_val[1] == '\0';
}

static inline bool
hakios_r956_sr_kill_switch_any(const char *env956, const char *env953)
{
    return hakios_r956_sr_kill_switch(env956) || hakios_r956_sr_kill_switch(env953);
}

static inline bool
hakios_r956_sr_process_allowed(const char *progname)
{
    const char *base = hakios_r956_sr_basename(progname);
    return (base[0] != '\0') &&
           (strcmp(base, "Shadowrocket") == 0 ||
            strcmp(base, "PacketTunnel") == 0);
}

static inline bool
hakios_r956_sr_group_char_ok(char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-';
}

static inline bool
hakios_r956_sr_appgroup_allowed(const char *group_id)
{
    if (group_id == NULL || group_id[0] == '\0') {
        return false;
    }
    size_t len = strlen(group_id);
    if (len > HAKIOS_R956_SR_MAX_GROUP_ID) {
        return false;
    }
    if (strcmp(group_id, HAKIOS_R956_SR_APPGROUP_ID) == 0) {
        return true;
    }
    const size_t prefix_len = sizeof(HAKIOS_R956_SR_APPGROUP_PREFIX) - 1u;
    if (len <= prefix_len || strncmp(group_id, HAKIOS_R956_SR_APPGROUP_PREFIX, prefix_len) != 0) {
        return false;
    }
    const char *suffix = group_id + prefix_len;
    if (suffix[0] == '.' || suffix[strlen(suffix) - 1u] == '.') {
        return false;
    }
    if (strstr(suffix, "..") != NULL) {
        return false;
    }
    for (const char *p = suffix; *p != '\0'; ++p) {
        if (!hakios_r956_sr_group_char_ok(*p)) {
            return false;
        }
    }
    return true;
}

static inline bool
hakios_r956_sr_appgroup_persist_path(const char *group_id, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (!hakios_r956_sr_appgroup_allowed(group_id)) {
        return false;
    }
    int n;
    if (strcmp(group_id, HAKIOS_R956_SR_APPGROUP_ID) == 0) {
        n = snprintf(out, out_cap, "%s", HAKIOS_R956_SR_PERSIST_ROOT);
    } else {
        n = snprintf(out, out_cap, "%s/%s", HAKIOS_R956_SR_PERSIST_PARENT, group_id);
    }
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool
hakios_r956_sr_appgroup_legacy_path(const char *group_id, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (!hakios_r956_sr_appgroup_allowed(group_id)) {
        return false;
    }
    int n = snprintf(out, out_cap, "%s/%s", HAKIOS_R956_SR_LEGACY_APPGROUP_PARENT, group_id);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool
hakios_r956_sr_pdmn_needs_rewrite(const char *pdmn)
{
    return pdmn != NULL && pdmn[0] != '\0' && strcmp(pdmn, HAKIOS_R956_SR_KC_ACCESSIBLE) != 0;
}

static inline const char *
hakios_r956_sr_pdmn_target(void)
{
    return HAKIOS_R956_SR_KC_ACCESSIBLE;
}

static inline bool
hakios_r956_sr_should_strip_accc(void)
{
    return true;
}

static inline bool
hakios_r956_sr_should_strip_agrp(const char *agrp)
{
    (void)agrp;
    return true;
}

static inline bool
hakios_r956_sr_kc_sync_is_any(const char *val)
{
    return val != NULL && strcmp(val, HAKIOS_R956_SR_KC_SYNC_ANY) == 0;
}

/*
 * Keychain kSecAttrSynchronizable ("sync") 语义匹配：
 *   - query 指定 kSecAttrSynchronizableAny ("syna") -> 通配符，恒返回 true；
 *   - query 指定布尔（@YES/@NO）-> 与 item 布尔值比对（item 缺省 sync 视为 false）；
 *   - query 为字符串（非 "syna"）-> 与 item 字符串精确比对。
 */
static inline bool
hakios_r956_sr_kc_sync_matches(
    bool q_is_bool,
    bool q_bool,
    const char *q_str,
    bool a_present,
    bool a_is_bool,
    bool a_bool,
    const char *a_str)
{
    if (!q_is_bool) {
        if (q_str == NULL || q_str[0] == '\0' || hakios_r956_sr_kc_sync_is_any(q_str)) {
            return true;
        }
        return a_present && !a_is_bool && a_str != NULL && strcmp(q_str, a_str) == 0;
    }
    bool eff_a = (a_present && a_is_bool) ? a_bool : false;
    return q_bool == eff_a;
}

static inline bool
hakios_r956_sr_kc_id_char_ok(unsigned char c)
{
    return (c >= (unsigned char)'A' && c <= (unsigned char)'Z') ||
           (c >= (unsigned char)'a' && c <= (unsigned char)'z') ||
           (c >= (unsigned char)'0' && c <= (unsigned char)'9') ||
           c == (unsigned char)'-' || c == (unsigned char)'_' || c == (unsigned char)'.';
}

static inline bool
hakios_r956_sr_kc_pref_encode(
    const char *rec_id,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0u;
    }
    if (rec_id == NULL || rec_id[0] == '\0' || out == NULL) {
        return false;
    }
    size_t id_len = strlen(rec_id);
    if (id_len == 0u || id_len > HAKIOS_R956_SR_KC_MAX_ID_LEN) {
        return false;
    }
    for (size_t i = 0u; i < id_len; ++i) {
        if (!hakios_r956_sr_kc_id_char_ok((unsigned char)rec_id[i])) {
            return false;
        }
    }
    size_t need = HAKIOS_R956_SR_KC_PREF_PREFIX_LEN + id_len;
    if (need > out_cap) {
        return false;
    }
    memcpy(out, HAKIOS_R956_SR_KC_PREF_PREFIX, HAKIOS_R956_SR_KC_PREF_PREFIX_LEN);
    memcpy(out + HAKIOS_R956_SR_KC_PREF_PREFIX_LEN, rec_id, id_len);
    if (out_len != NULL) {
        *out_len = need;
    }
    return true;
}

static inline bool
hakios_r956_sr_kc_pref_decode(
    const uint8_t *in,
    size_t in_len,
    char *out_id,
    size_t out_cap)
{
    if (out_id == NULL || out_cap == 0u) {
        return false;
    }
    out_id[0] = '\0';
    if (in == NULL || in_len <= HAKIOS_R956_SR_KC_PREF_PREFIX_LEN) {
        return false;
    }
    if (memcmp(in, HAKIOS_R956_SR_KC_PREF_PREFIX, HAKIOS_R956_SR_KC_PREF_PREFIX_LEN) != 0) {
        return false;
    }
    size_t id_len = in_len - HAKIOS_R956_SR_KC_PREF_PREFIX_LEN;
    if (id_len == 0u || id_len > HAKIOS_R956_SR_KC_MAX_ID_LEN || id_len + 1u > out_cap) {
        return false;
    }
    for (size_t i = 0u; i < id_len; ++i) {
        unsigned char c = in[HAKIOS_R956_SR_KC_PREF_PREFIX_LEN + i];
        if (!hakios_r956_sr_kc_id_char_ok(c)) {
            return false;
        }
        out_id[i] = (char)c;
    }
    out_id[id_len] = '\0';
    return true;
}

static inline bool
hakios_r956_sr_log_quota_ok(unsigned *used, unsigned quota)
{
    if (used == NULL || *used >= quota) {
        return false;
    }
    ++(*used);
    return true;
}

#endif /* HAKIOS_APP_R956_SR_PERSIST_H */
