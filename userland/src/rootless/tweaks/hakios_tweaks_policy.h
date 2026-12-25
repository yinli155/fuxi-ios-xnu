// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_tweaks_policy.h — Fuxi iOS 16.5 (20F66) Rootless TweakInject 纯 C 决策与过滤逻辑 (r954-filter-v4)
 * 供 tweaks/src/libhakios_tweaks.c 与主机 O2 + ASan/UBSan 单元测试共用。
 *
 * r954-filter-v4 关键升级（根治跨进程误载，完整保留 r953/r954-filter-v3 框架补载）：
 *   1. 新增 App 级 Bundle ID 严格隔离（hakios_tweaks_is_app_only_bundle_id）：
 *      对 SpringBoard/Preferences/Safari/AppStore/chronod 等系统 App 以及全部非 com.apple.*
 *      第三方 App Bundle ID，仅允许匹配进程主 main_identifier（ASCII 大小写无关），
 *      彻底杜绝同名 PrivateFramework（Preferences.framework / SpringBoard.framework）跨进程误命中；
 *   2. 从早构造期框架回退类表彻底移除 com.apple.springboard / com.apple.Preferences，
 *      保留其余真实系统框架回退与零 I/O dyld 已加载镜像框架/Bundle 名称匹配；
 *   3. 延迟加载判定（hakios_tweaks_filter_may_match_later）按 has_framework_bundles 精准过滤：
 *      若插件 Bundles 全部为 App 级 ID 且无 Classes，绝不加入 deferred-watch 监听表；
 *   4. 保留 SpringBoard-only Mach-O 依赖检测作为第二道纵深防线，保持关键系统与 VPN 守护进程严格隔离。
 */
#ifndef HAKIOS_TWEAKS_POLICY_H
#define HAKIOS_TWEAKS_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define HAKIOS_TWEAKS_SAFE_MODE_PATH_1 "/var/jb/.tweaks_disabled"
#define HAKIOS_TWEAKS_SAFE_MODE_PATH_2 "/private/var/jb/.tweaks_disabled"

static inline bool
hakios_tweaks_is_safe_mode_env(const char *val)
{
    if (val == NULL || val[0] == '\0') {
        return false;
    }
    return strcmp(val, "1") == 0 || strcmp(val, "true") == 0 ||
           strcmp(val, "TRUE") == 0 || strcmp(val, "yes") == 0;
}

static inline bool
hakios_tweaks_should_skip_process(const char *progname)
{
    static const char *const kDeny[] = {
        "init",
        "stage0",
        "launchd",
        "launchd.darwin",
        "launchd.ios",
        "var_store",
        "backboardd",
        "mediaserverd",
        "containermanagerd",
        "installd",
        "installcoordinationd",
        "lsd",
        "securityd",
        "cfprefsd",
        "logd",
        "notifyd",
        "runningboardd",
        "tccd",
        "trustd",
        "profiled",
        "nehelper",
        "nesessionmanager",
        "coreauthd",
        "followupd",
        "vpn_e2e_probe",
        "hakios-jb-pkgd",
        "idroid-pkgclient",
        "giveMeRoot",
        "redwood_anisetted",
        "redwood_fpdec",
        "sapd",
        "sapd_stage",
        "hakios_autotestd",
        "troll_ctl",
        "trollstorehelper",
        "ufp_install",
        "sshd",
        "dpkg",
        "dpkg-deb",
        "dpkg-query",
        "apt-get",
        "apt",
        "pwd_mkdb",
        "uicache",
        "sbreload",
        "ldrestart",
        "launchctl",
        "com.apple.WebKit.Networking",
        "com.apple.WebKit.GPU",
        "com.apple.WebKit.WebAuthn",
        "com.apple.WebKit.WebContent",
    };

    if (progname == NULL || progname[0] == '\0') {
        return true;
    }
    for (size_t i = 0; i < sizeof(kDeny) / sizeof(kDeny[0]); ++i) {
        if (strcmp(progname, kDeny[i]) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool
hakios_tweaks_mode_is_all(const char *mode_str)
{
    return mode_str != NULL && strcmp(mode_str, "All") == 0;
}

static inline bool
hakios_tweaks_streq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

static inline bool
hakios_tweaks_streqn_ci(const char *a, const char *b, size_t n)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca == '\0' || cb == '\0') {
            return ca == cb;
        }
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

/*
 * 判定 Bundle ID 是否属于 App 级进程标识（而非共享框架/插件 Bundle）：
 *   - 已知系统 App / 系统主进程 Bundle ID（ASCII 大小写无关，避免与同名 PrivateFramework 碰撞）；
 *   - 全部非 "com.apple." 前缀的第三方 App Bundle ID（如 com.ss.iphone.ugc.Aweme / com.tencent.* / com.google.*）。
 * App 级 ID 仅允许匹配进程主 main_identifier，绝不走 CFBundleGetBundleWithIdentifier、fallback_cls 或 dyld 匹配。
 */
static inline bool
hakios_tweaks_is_app_only_bundle_id(const char *bundle_id)
{
    static const char *const kAppleAppOnly[] = {
        "com.apple.springboard",
        "com.apple.Preferences",
        "com.apple.mobilesafari",
        "com.apple.AppStore",
        "com.apple.mobilephone",
        "com.apple.MobileSMS",
        "com.apple.mobileslideshow",
        "com.apple.camera",
        "com.apple.weather",
        "com.apple.Maps",
        "com.apple.MobileAddressBook",
        "com.apple.mobilemail",
        "com.apple.mobilenotes",
        "com.apple.chronod",
        "com.apple.chrono.WidgetRenderer-Default",
        "com.apple.chrono.WidgetRenderer-CarPlay",
    };

    if (bundle_id == NULL || bundle_id[0] == '\0') {
        return false;
    }
    if (!hakios_tweaks_streqn_ci(bundle_id, "com.apple.", 10u)) {
        return true;
    }
    for (size_t i = 0; i < sizeof(kAppleAppOnly) / sizeof(kAppleAppOnly[0]); ++i) {
        if (hakios_tweaks_streq_ci(bundle_id, kAppleAppOnly[i])) {
            return true;
        }
    }
    return false;
}

/*
 * 早构造期框架 Bundle 回退类映射（仅覆盖真正系统框架/Bundle，严禁包含 App 级 ID）：
 * 当 DYLD_INSERT_LIBRARIES 构造函数在 CFBundle 懒索引之前执行时，可通过 objc_getClass 零开销命中。
 */
static inline const char *
hakios_tweaks_bundle_fallback_class(const char *bundle_id)
{
    static const struct {
        const char *bid;
        const char *cls;
    } kMap[] = {
        { "com.apple.UIKit", "UIApplication" },
        { "com.apple.UIKitCore", "UIApplication" },
        { "com.apple.Foundation", "NSProcessInfo" },
        { "com.apple.QuartzCore", "CALayer" },
        { "com.apple.SpringBoardHome", "SBHIconModel" },
        { "com.apple.SpringBoardFoundation", "SBFDeviceLockOutController" },
        { "com.apple.SpringBoardServices", "SBSApplicationShortcutItem" },
        { "com.apple.SpringBoardUI", "SBUIBackgroundView" },
        { "com.apple.ControlCenterUI", "CCUIModularControlCenterOverlayViewController" },
        { "com.apple.ControlCenterServices", "CCSControlCenterService" },
        { "com.apple.ControlCenterUIKit", "CCUIButtonModuleViewController" },
        { "com.apple.StoreKit", "SKPaymentQueue" },
        { "com.apple.WebKit", "WKWebView" },
        { "com.apple.CoreTelephony", "CTTelephonyNetworkInfo" },
        { "com.apple.AVFoundation", "AVAudioSession" },
        { "com.apple.UserNotifications", "UNUserNotificationCenter" },
        { "com.apple.CoverSheet", "CSCoverSheetViewController" },
        { "com.apple.MaterialKit", "MTMaterialView" },
        { "com.apple.PaperBoardUI", "PBUIPosterWallpaperViewController" },
        { "com.apple.ChronoServices", "CHSWidget" },
        { "com.apple.ChronoCore", "CHDMonotonicTimer" },
        { "com.apple.WidgetKit", "WGWidgetInfo" },
        { "com.apple.PassKit", "PKPass" },
        { "com.apple.PassKitCore", "PKPass" },
        { "com.apple.PhotosUI", "PHPhotoLibrary" },
        { "com.apple.BatteryUsageUI", "BatteryUIController" },
        { "com.apple.AppStoreDaemon", "ASDApp" },
        { "com.apple.iTunesStore", "ISOperation" },
        { "com.apple.ChatKit", "CKConversation" },
    };

    if (bundle_id == NULL || hakios_tweaks_is_app_only_bundle_id(bundle_id)) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        if (hakios_tweaks_streq_ci(bundle_id, kMap[i].bid)) {
            return kMap[i].cls;
        }
    }
    return NULL;
}

/*
 * 零 I/O dyld 已加载镜像框架/Bundle 名称匹配：
 *   仅当 image_path 末尾严格形如 ".../<Stem>.framework/<Stem>" 或 ".../<Stem>.bundle/<Stem>"
 *   且 <Stem> 与 bundle_id 末段（长度 >= 3，ASCII 大小写无关）一致时返回 true；
 *   对 "com.apple.UIKit" 同时兼容 UIKitCore.framework/UIKitCore。
 */
static inline bool
hakios_tweaks_stem_matches_image_path(const char *stem, size_t stem_len, const char *image_path)
{
    if (stem == NULL || stem_len < 3u || image_path == NULL) {
        return false;
    }
    const char *last_slash = strrchr(image_path, '/');
    if (last_slash == NULL || last_slash == image_path) {
        return false;
    }
    const char *leaf = last_slash + 1;
    if (strlen(leaf) != stem_len || !hakios_tweaks_streqn_ci(leaf, stem, stem_len)) {
        return false;
    }

    /* 查找倒数第二个 '/' 以定位父目录名（必须为 <Stem>.framework 或 <Stem>.bundle） */
    const char *parent_start = last_slash - 1;
    while (parent_start > image_path && *parent_start != '/') {
        --parent_start;
    }
    if (*parent_start == '/') {
        ++parent_start;
    }
    size_t parent_len = (size_t)(last_slash - parent_start);
    static const char kFw[] = ".framework";
    static const char kBnd[] = ".bundle";
    const size_t fw_len = sizeof(kFw) - 1u;
    const size_t bnd_len = sizeof(kBnd) - 1u;

    if (parent_len == stem_len + fw_len &&
        hakios_tweaks_streqn_ci(parent_start, stem, stem_len) &&
        hakios_tweaks_streqn_ci(parent_start + stem_len, kFw, fw_len)) {
        return true;
    }
    if (parent_len == stem_len + bnd_len &&
        hakios_tweaks_streqn_ci(parent_start, stem, stem_len) &&
        hakios_tweaks_streqn_ci(parent_start + stem_len, kBnd, bnd_len)) {
        return true;
    }
    return false;
}

static inline bool
hakios_tweaks_bundle_matches_image_path(const char *bundle_id, const char *image_path)
{
    if (bundle_id == NULL || image_path == NULL || hakios_tweaks_is_app_only_bundle_id(bundle_id)) {
        return false;
    }
    const char *dot = strrchr(bundle_id, '.');
    const char *stem = (dot != NULL) ? (dot + 1) : bundle_id;
    size_t stem_len = strlen(stem);
    if (hakios_tweaks_stem_matches_image_path(stem, stem_len, image_path)) {
        return true;
    }
    if (hakios_tweaks_streq_ci(bundle_id, "com.apple.UIKit")) {
        return hakios_tweaks_stem_matches_image_path("UIKitCore", 9u, image_path);
    }
    return false;
}

static inline bool
hakios_tweaks_bundle_matches_process_images(
    const char *bundle_id,
    const char *main_identifier,
    const char *const *image_paths,
    size_t image_count)
{
    if (bundle_id == NULL || bundle_id[0] == '\0') {
        return false;
    }
    if (main_identifier != NULL && hakios_tweaks_streq_ci(bundle_id, main_identifier)) {
        return true;
    }
    if (hakios_tweaks_is_app_only_bundle_id(bundle_id)) {
        return false;
    }
    if (image_paths != NULL) {
        for (size_t i = 0u; i < image_count; ++i) {
            if (hakios_tweaks_bundle_matches_image_path(bundle_id, image_paths[i])) {
                return true;
            }
        }
    }
    return false;
}

/*
 * 标准 Cydia Substrate / ElleKit 1.2 Filter 规则求值（r953/r954 对齐 libinjector.dylib）：
 *   - CoreFoundationVersion 若声明，始终作为前置 AND 条件（不满足即拒绝）；
 *   - 若 Bundles / Executables / Classes 均未声明 -> 返回 true；
 *   - mode_all == true (显式 Mode == "All") -> 已声明的 Bundles / Executables / Classes 之间取 AND；
 *   - mode_all == false (默认：缺省或 Mode == "Any") -> 已声明的 Bundles / Executables / Classes 之间取 OR。
 */
static inline bool
hakios_tweaks_eval_filter(
    bool has_bundles,
    bool hit_bundle,
    bool has_execs,
    bool hit_exec,
    bool has_classes,
    bool hit_class,
    bool has_cfver,
    bool hit_cfver,
    bool mode_all)
{
    if (has_cfver && !hit_cfver) {
        return false;
    }
    if (!has_bundles && !has_execs && !has_classes) {
        return true;
    }
    if (mode_all) {
        return (!has_bundles || hit_bundle) &&
               (!has_execs || hit_exec) &&
               (!has_classes || hit_class);
    }
    return (has_bundles && hit_bundle) ||
           (has_execs && hit_exec) ||
           (has_classes && hit_class);
}

/*
 * 判定构造期暂未命中的插件，后续当进程懒加载新 Bundle/Class（dyld add_image）时是否有可能命中：
 *   - CoreFoundationVersion 已失败 -> 绝不可能再命中；
 *   - 显式 Mode == "All" 且声明了 Executables 但未命中 -> 进程名不会变化，绝不可能再命中；
 *   - 显式 Mode == "All" 且声明了 Bundles 但未命中，且无任何框架级 Bundle（全部为 App 级 ID）->
 *     主进程 Bundle ID 不会变化，绝不可能再命中；
 *   - 无任何框架级 Bundle 且无 Classes（如仅 Executables，或全部 Bundles 为 App 级 ID 且无 Classes）->
 *     绝不可能再命中，禁止加入 deferred-watch 监听表；
 *   - 其余情况（含未命中的框架级 Bundles 或 Classes）-> 加入延迟监听表。
 */
static inline bool
hakios_tweaks_filter_may_match_later(
    bool has_bundles,
    bool hit_bundle,
    bool has_framework_bundles,
    bool has_execs,
    bool hit_exec,
    bool has_classes,
    bool has_cfver,
    bool hit_cfver,
    bool mode_all)
{
    if (has_cfver && !hit_cfver) {
        return false;
    }
    if (mode_all && has_execs && !hit_exec) {
        return false;
    }
    if (mode_all && has_bundles && !hit_bundle && !has_framework_bundles) {
        return false;
    }
    if (!has_framework_bundles && !has_classes) {
        return false;
    }
    return true;
}

static inline bool
hakios_tweaks_eval_cfversion(double current, size_t count, double v0, double v1)
{
    if (count == 0u) {
        return true;
    }
    if (current < v0) {
        return false;
    }
    if (count >= 2u && current >= v1) {
        return false;
    }
    return true;
}

static inline bool
hakios_tweaks_is_valid_plist_name(const char *name)
{
    size_t len;
    if (name == NULL) {
        return false;
    }
    len = strlen(name);
    if (len < 7u || strcmp(name + len - 6u, ".plist") != 0) {
        return false;
    }
    if (name[0] == '.' || strchr(name, '/') != NULL || strstr(name, "..") != NULL) {
        return false;
    }
    return true;
}

static inline bool
hakios_tweaks_build_pair_paths(
    const char *dir,
    const char *plist_name,
    char *plist_out,
    size_t plist_cap,
    char *dylib_out,
    size_t dylib_cap)
{
    size_t dlen, nlen, base_len;
    int pn, dn;

    if (dir == NULL || !hakios_tweaks_is_valid_plist_name(plist_name) ||
        plist_out == NULL || dylib_out == NULL || plist_cap < 16u || dylib_cap < 16u) {
        return false;
    }
    dlen = strlen(dir);
    nlen = strlen(plist_name);
    if (dlen == 0u || dir[0] != '/') {
        return false;
    }
    base_len = nlen - 6u;
    pn = snprintf(plist_out, plist_cap, "%s/%s", dir, plist_name);
    dn = snprintf(dylib_out, dylib_cap, "%s/%.*s.dylib", dir, (int)base_len, plist_name);
    if (pn <= 0 || (size_t)pn >= plist_cap || dn <= 0 || (size_t)dn >= dylib_cap) {
        plist_out[0] = '\0';
        dylib_out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool
hakios_tweaks_is_springboard_process(const char *proc_name, const char *bundle_id)
{
    if (proc_name != NULL && strcmp(proc_name, "SpringBoard") == 0) {
        return true;
    }
    if (bundle_id != NULL && hakios_tweaks_streq_ci(bundle_id, "com.apple.springboard")) {
        return true;
    }
    return false;
}

static inline uint32_t
hakios_tweaks_read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint32_t
hakios_tweaks_read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static inline uint64_t
hakios_tweaks_read_le64(const uint8_t *p)
{
    return (uint64_t)hakios_tweaks_read_le32(p) |
           ((uint64_t)hakios_tweaks_read_le32(p + 4u) << 32);
}

static inline uint64_t
hakios_tweaks_read_be64(const uint8_t *p)
{
    return ((uint64_t)hakios_tweaks_read_be32(p) << 32) |
           (uint64_t)hakios_tweaks_read_be32(p + 4u);
}

static inline bool
hakios_tweaks_mem_contains(const char *hay, size_t hay_len, const char *needle, size_t needle_len)
{
    if (hay == NULL || needle == NULL || needle_len == 0u || hay_len < needle_len) {
        return false;
    }
    size_t limit = hay_len - needle_len;
    for (size_t i = 0u; i <= limit; ++i) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            return true;
        }
    }
    return false;
}

static inline bool
hakios_tweaks_dylib_path_is_sb_only(const char *path, size_t path_len)
{
    static const char kSbUi[] = "SpringBoardUI.framework";
    static const char kSb[] = "SpringBoard.framework";
    static const char kSbHome[] = "SpringBoardHome.framework";

    return hakios_tweaks_mem_contains(path, path_len, kSbUi, sizeof(kSbUi) - 1u) ||
           hakios_tweaks_mem_contains(path, path_len, kSb, sizeof(kSb) - 1u) ||
           hakios_tweaks_mem_contains(path, path_len, kSbHome, sizeof(kSbHome) - 1u);
}

static inline bool
hakios_tweaks_macho64_links_sb_only_framework(const uint8_t *buf, size_t len)
{
    if (buf == NULL || len < 32u) {
        return false;
    }
    if (hakios_tweaks_read_le32(buf) != 0xFEEDFACFu) {
        return false;
    }
    uint32_t ncmds = hakios_tweaks_read_le32(buf + 16u);
    uint32_t sizeofcmds = hakios_tweaks_read_le32(buf + 20u);

    size_t avail_cmds = len - 32u;
    size_t cmds_limit = ((size_t)sizeofcmds < avail_cmds) ? (size_t)sizeofcmds : avail_cmds;
    size_t cmds_end = 32u + cmds_limit;
    size_t off = 32u;

    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off >= cmds_end || cmds_end - off < 8u) {
            break;
        }
        uint32_t cmd = hakios_tweaks_read_le32(buf + off);
        uint32_t cmdsize = hakios_tweaks_read_le32(buf + off + 4u);
        if (cmdsize < 8u || (size_t)cmdsize > cmds_end - off) {
            break;
        }
        if (cmd == 0x0000000Cu ||  /* LC_LOAD_DYLIB */
            cmd == 0x80000018u ||  /* LC_LOAD_WEAK_DYLIB */
            cmd == 0x8000001Fu ||  /* LC_REEXPORT_DYLIB */
            cmd == 0x80000023u) {  /* LC_LOAD_UPWARD_DYLIB */
            if (cmdsize >= 24u) {
                uint32_t name_off = hakios_tweaks_read_le32(buf + off + 8u);
                if (name_off >= 24u && name_off < cmdsize) {
                    const char *s = (const char *)(buf + off + name_off);
                    size_t max_slen = (size_t)cmdsize - (size_t)name_off;
                    const void *nul = memchr(s, '\0', max_slen);
                    size_t slen = (nul != NULL) ? (size_t)((const char *)nul - s) : max_slen;
                    if (hakios_tweaks_dylib_path_is_sb_only(s, slen)) {
                        return true;
                    }
                }
            }
        }
        off += (size_t)cmdsize;
    }
    return false;
}

static inline size_t
hakios_tweaks_macho_collect_arm64_fat_slices(
    const uint8_t *buf,
    size_t len,
    uint64_t *offsets,
    uint64_t *sizes,
    size_t max_slices)
{
    if (buf == NULL || len < 8u || offsets == NULL || sizes == NULL || max_slices == 0u) {
        return 0u;
    }
    uint32_t raw_le = hakios_tweaks_read_le32(buf);
    bool is_be = false;
    bool is_fat64 = false;
    if (raw_le == 0xBEBAFECAu) {
        is_be = true;
        is_fat64 = false;
    } else if (raw_le == 0xCAFEBABEu) {
        is_be = false;
        is_fat64 = false;
    } else if (raw_le == 0xBFBAFECAu) {
        is_be = true;
        is_fat64 = true;
    } else if (raw_le == 0xCAFEBABFu) {
        is_be = false;
        is_fat64 = true;
    } else {
        return 0u;
    }

    uint32_t nfat = is_be ? hakios_tweaks_read_be32(buf + 4u) : hakios_tweaks_read_le32(buf + 4u);
    size_t entry_size = is_fat64 ? 32u : 20u;
    size_t max_in_buf = (len - 8u) / entry_size;
    size_t count = ((size_t)nfat < max_in_buf) ? (size_t)nfat : max_in_buf;
    if (count > 64u) {
        count = 64u;
    }

    size_t found = 0u;
    for (size_t i = 0u; i < count && found < max_slices; ++i) {
        const uint8_t *ent = buf + 8u + i * entry_size;
        uint32_t cputype = is_be ? hakios_tweaks_read_be32(ent) : hakios_tweaks_read_le32(ent);
        if (cputype != 0x0100000Cu) {
            continue;
        }
        uint64_t slice_off;
        uint64_t slice_sz;
        if (is_fat64) {
            slice_off = is_be ? hakios_tweaks_read_be64(ent + 8u) : hakios_tweaks_read_le64(ent + 8u);
            slice_sz = is_be ? hakios_tweaks_read_be64(ent + 16u) : hakios_tweaks_read_le64(ent + 16u);
        } else {
            slice_off = (uint64_t)(is_be ? hakios_tweaks_read_be32(ent + 8u) : hakios_tweaks_read_le32(ent + 8u));
            slice_sz = (uint64_t)(is_be ? hakios_tweaks_read_be32(ent + 12u) : hakios_tweaks_read_le32(ent + 12u));
        }
        offsets[found] = slice_off;
        sizes[found] = slice_sz;
        ++found;
    }
    return found;
}

/*
 * 解析 thin 64-bit Mach-O (0xfeedfacf) 及 FAT Mach-O (0xcafebabe / 0xbebafeca，定位 CPU_TYPE_ARM64)
 * 的 LC_LOAD_DYLIB / LC_LOAD_WEAK_DYLIB / LC_REEXPORT_DYLIB / LC_LOAD_UPWARD_DYLIB 依赖路径，
 * 若链接了仅限 SpringBoard 进程使用的框架（SpringBoardUI / SpringBoard / SpringBoardHome）返回 true。
 * 严格边界检查防越界，畸形或截断缓冲安全返回 false。
 */
static inline bool
hakios_tweaks_macho_links_sb_only_framework(const uint8_t *buf, size_t len)
{
    if (buf == NULL || len < 4u) {
        return false;
    }
    uint32_t raw_le = hakios_tweaks_read_le32(buf);
    if (raw_le == 0xFEEDFACFu) {
        return hakios_tweaks_macho64_links_sb_only_framework(buf, len);
    }

    uint64_t slice_offs[4];
    uint64_t slice_sizes[4];
    size_t nslices = hakios_tweaks_macho_collect_arm64_fat_slices(
        buf, len, slice_offs, slice_sizes, 4u);
    for (size_t i = 0u; i < nslices; ++i) {
        if (slice_offs[i] < 8u || slice_sizes[i] == 0u || slice_offs[i] >= (uint64_t)len) {
            continue;
        }
        size_t avail = len - (size_t)slice_offs[i];
        if (slice_sizes[i] < (uint64_t)avail) {
            avail = (size_t)slice_sizes[i];
        }
        if (hakios_tweaks_macho64_links_sb_only_framework(buf + (size_t)slice_offs[i], avail)) {
            return true;
        }
    }
    return false;
}

/*
 * r956-filter-v5: 插件加载顺序分级与不区分大小写比较器（根治 ASCII strcmp 导致大写插件
 * 如 Myrtle.dylib 抢跑于小写共享库/辅助库 libsupervip.dylib / crack.dylib 之前的问题）：
 *   - Tier 0：以 "lib" 开头且后续非空/非 '.' 的共享/运行时依赖库（ASCII 不区分大小写）优先加载；
 *   - Tier 1：其余普通插件按 ASCII 不区分大小写字典序加载（小写辅助插件如 crack/iapstore
 *             自然排在 Myrtle 之前），大小写无关相等时再以精确 strcmp 打破平局，确保严格弱序。
 */
static inline unsigned char
hakios_tweaks_ascii_lower(unsigned char c)
{
    return (c >= (unsigned char)'A' && c <= (unsigned char)'Z')
               ? (unsigned char)(c + ((unsigned char)'a' - (unsigned char)'A'))
               : c;
}

static inline int
hakios_tweaks_load_tier(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return 2;
    }
    const char *slash = strrchr(name, '/');
    const char *base = (slash != NULL) ? (slash + 1) : name;
    if (base[0] == '\0') {
        return 2;
    }
    if (hakios_tweaks_ascii_lower((unsigned char)base[0]) == (unsigned char)'l' &&
        hakios_tweaks_ascii_lower((unsigned char)base[1]) == (unsigned char)'i' &&
        hakios_tweaks_ascii_lower((unsigned char)base[2]) == (unsigned char)'b' &&
        base[3] != '\0' && base[3] != '.') {
        return 0;
    }
    return 1;
}

static inline int
hakios_tweaks_cmp_plist_name(const char *a, const char *b)
{
    if (a == b) {
        return 0;
    }
    if (a == NULL) {
        return -1;
    }
    if (b == NULL) {
        return 1;
    }
    int ta = hakios_tweaks_load_tier(a);
    int tb = hakios_tweaks_load_tier(b);
    if (ta != tb) {
        return (ta < tb) ? -1 : 1;
    }
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (*pa != '\0' && *pb != '\0') {
        unsigned char ca = hakios_tweaks_ascii_lower(*pa);
        unsigned char cb = hakios_tweaks_ascii_lower(*pb);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
        ++pa;
        ++pb;
    }
    if (*pa != *pb) {
        return (*pa < *pb) ? -1 : 1;
    }
    return strcmp(a, b);
}

/*
 * r958-respring-v6: 根治桌面注销（Respring / SBSRelaunchAction）无限转菊花死锁纯 C 策略辅助：
 *   1. ElleKit 1.2 线程挂起死锁防护（EKEnableThreadSafety(0)）：
 *      libellekit.dylib 1.2 默认 enforceThreadSafety=1，在 MSHookFunction 内调用 thread_suspend
 *      后继续调用 _swift_bridgeObjectRelease / getAllThreads（申请 libmalloc 锁），当 SpringBoard
 *      二次启动且前置插件已派生 GCD 后台线程时触发确定性死锁（0% CPU 永久卡菊花）。
 *      逃生阀：HAKIOS_R958_KEEP_EK_THREAD_SAFETY=1。
 *   2. SpringBoard 专属瞬态启动看门狗 + 一次性跳过面包屑（零常驻线程 / 零暗屏唤醒）：
 *      仅在 SpringBoard 的 Pass-2 dlopen 期间启动、完成后立即 pthread_join 退出；
 *      若任意第三方插件构造期卡死超过阈值（默认 10s，HAKIOS_R958_TWEAK_TIMEOUT_SEC 可配 [3,60]），
 *      无堆分配直写一次性跳过标记 /tmp/.hakios_r958_skip_tweak（TTL=120s，下次拉起即 unlink）
 *      并 _exit(78) 由 launchd 洁净拉起。逃生阀：HAKIOS_R958_NO_TWEAK_WATCHDOG=1。
 */
#define HAKIOS_TWEAKS_SKIP_BREADCRUMB_PATH "/tmp/.hakios_r958_skip_tweak"
#define HAKIOS_TWEAKS_WD_DEFAULT_SEC       10u
#define HAKIOS_TWEAKS_WD_MIN_SEC           3u
#define HAKIOS_TWEAKS_WD_MAX_SEC           60u
#define HAKIOS_TWEAKS_SKIP_TTL_SEC         120u

static inline bool
hakios_tweaks_should_disable_ek_thread_safety(const char *env_keep)
{
    return !hakios_tweaks_is_safe_mode_env(env_keep);
}

static inline bool
hakios_tweaks_should_arm_sb_watchdog(bool is_sb, const char *env_no_wd)
{
    return is_sb && !hakios_tweaks_is_safe_mode_env(env_no_wd);
}

static inline uint32_t
hakios_tweaks_watchdog_timeout_sec(const char *env_val)
{
    if (env_val == NULL || env_val[0] == '\0') {
        return HAKIOS_TWEAKS_WD_DEFAULT_SEC;
    }
    uint64_t acc = 0u;
    for (const char *p = env_val; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return HAKIOS_TWEAKS_WD_DEFAULT_SEC;
        }
        acc = acc * 10u + (uint64_t)(*p - '0');
        if (acc > HAKIOS_TWEAKS_WD_MAX_SEC) {
            return HAKIOS_TWEAKS_WD_MAX_SEC;
        }
    }
    if (acc < HAKIOS_TWEAKS_WD_MIN_SEC) {
        return HAKIOS_TWEAKS_WD_MIN_SEC;
    }
    return (uint32_t)acc;
}

static inline const char *
hakios_tweaks_path_basename(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return NULL;
    }
    const char *slash = strrchr(path, '/');
    const char *base = (slash != NULL) ? (slash + 1) : path;
    return base[0] != '\0' ? base : NULL;
}

static inline bool
hakios_tweaks_is_valid_dylib_basename(const char *name)
{
    if (name == NULL) {
        return false;
    }
    size_t len = strlen(name);
    if (len < 7u || len > 250u || strcmp(name + len - 6u, ".dylib") != 0) {
        return false;
    }
    if (name[0] == '.' || strchr(name, '/') != NULL || strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c == 0x7Fu) {
            return false;
        }
    }
    return true;
}

static inline size_t
hakios_tweaks_u64_to_dec(uint64_t val, char *out, size_t cap)
{
    if (out == NULL || cap < 2u) {
        return 0u;
    }
    char rev[24];
    size_t n = 0u;
    do {
        rev[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    } while (val != 0u && n < sizeof(rev));
    if (n + 1u > cap) {
        out[0] = '\0';
        return 0u;
    }
    for (size_t i = 0u; i < n; ++i) {
        out[i] = rev[n - 1u - i];
    }
    out[n] = '\0';
    return n;
}

static inline size_t
hakios_tweaks_format_skip_breadcrumb(
    uint64_t epoch_sec,
    const char *dylib_path,
    char *out,
    size_t cap)
{
    if (out == NULL || cap < 16u || epoch_sec == 0u) {
        return 0u;
    }
    const char *base = hakios_tweaks_path_basename(dylib_path);
    if (!hakios_tweaks_is_valid_dylib_basename(base)) {
        out[0] = '\0';
        return 0u;
    }
    char ts_buf[24];
    size_t ts_len = hakios_tweaks_u64_to_dec(epoch_sec, ts_buf, sizeof(ts_buf));
    size_t base_len = strlen(base);
    size_t total = ts_len + 1u + base_len + 1u;
    if (ts_len == 0u || total + 1u > cap) {
        out[0] = '\0';
        return 0u;
    }
    memcpy(out, ts_buf, ts_len);
    out[ts_len] = '\n';
    memcpy(out + ts_len + 1u, base, base_len);
    out[ts_len + 1u + base_len] = '\n';
    out[total] = '\0';
    return total;
}

static inline bool
hakios_tweaks_parse_skip_breadcrumb(
    const char *raw,
    size_t raw_len,
    uint64_t now_epoch,
    char *out_base,
    size_t out_cap)
{
    if (out_base != NULL && out_cap > 0u) {
        out_base[0] = '\0';
    }
    if (raw == NULL || raw_len == 0u || out_base == NULL || out_cap < 8u || now_epoch == 0u) {
        return false;
    }
    size_t nl = 0u;
    while (nl < raw_len && raw[nl] != '\n') {
        ++nl;
    }
    if (nl == 0u || nl >= raw_len || nl > 20u) {
        return false;
    }
    uint64_t ts = 0u;
    for (size_t i = 0u; i < nl; ++i) {
        if (raw[i] < '0' || raw[i] > '9') {
            return false;
        }
        uint64_t d = (uint64_t)(raw[i] - '0');
        if (ts > (UINT64_MAX - d) / 10u) {
            return false;
        }
        ts = ts * 10u + d;
    }
    if (ts == 0u || now_epoch < ts || (now_epoch - ts) > HAKIOS_TWEAKS_SKIP_TTL_SEC) {
        return false;
    }

    size_t start = nl + 1u;
    size_t end = start;
    while (end < raw_len && raw[end] != '\n' && raw[end] != '\r' && raw[end] != '\0') {
        ++end;
    }
    size_t blen = end - start;
    if (blen < 7u || blen + 1u > out_cap) {
        return false;
    }
    memcpy(out_base, raw + start, blen);
    out_base[blen] = '\0';
    if (!hakios_tweaks_is_valid_dylib_basename(out_base)) {
        out_base[0] = '\0';
        return false;
    }
    return true;
}

static inline bool
hakios_tweaks_should_skip_one_shot(const char *dylib_path, const char *skip_base)
{
    if (skip_base == NULL || skip_base[0] == '\0') {
        return false;
    }
    const char *base = hakios_tweaks_path_basename(dylib_path);
    return base != NULL && strcmp(base, skip_base) == 0;
}

/*
 * r958-respring-v7: 根治 CTHermesProMotion.dylib 等插件构造期 AB-BA 死锁
 *   实证链（diag/CTHermesProMotion.dylib 0x54a8 -> 0x8a94 -> 0x8b64 vs 0x55b0 -> 0x90cc -> 0x4118）：
 *     主线程持 dyld4::_apiLock 进入 dlopen(tweak) -> 构造器 dispatch_async(global_queue, blk) ->
 *     后台线程先抢占 dispatch_once(&g_libroot_once) 并调 dlopen("@rpath/libroot.dylib") 死等 _apiLock ->
 *     主线程随后进同一 dispatch_once 死等后台线程，形成确定性 AB-BA 死锁（Respring 多核空闲时必现）。
 *   解法：仅在 SpringBoard Pass-2 dlopen 窗口内，经 _dyld_register_func_for_add_image 将新映射插件
 *   自身 __la_symbol_ptr/__got 槽中的 dispatch_async/dispatch_async_f 重绑定至瞬态延迟队列；
 *   构造期主线程派发的非主队列异步任务暂存并紧随 dlopen 返回（_apiLock 释放）后立即 FIFO 冲刷执行，
 *   0 改系统框架、0 代码页补丁、无 interpose 段、0 丢任务、Pass-2 结束即零开销直通。
 *   逃生阀：HAKIOS_R958_NO_CTOR_ASYNC_DEFER=1。
 */
#define HAKIOS_TWEAKS_CTOR_DEFER_CAP    64u
#define HAKIOS_TWEAKS_MH_DYLIB_IN_CACHE 0x80000000u

static inline bool
hakios_tweaks_should_defer_ctor_async(bool is_sb, const char *env_no_defer)
{
    return is_sb && !hakios_tweaks_is_safe_mode_env(env_no_defer);
}

static inline bool
hakios_tweaks_is_rebindable_ptr_section(const char *segname, const char *sectname)
{
    if (segname == NULL || sectname == NULL) {
        return false;
    }
    bool seg_ok = (strncmp(segname, "__DATA", 16u) == 0 ||
                   strncmp(segname, "__DATA_CONST", 16u) == 0);
    if (!seg_ok) {
        return false;
    }
    return strncmp(sectname, "__la_symbol_ptr", 16u) == 0 ||
           strncmp(sectname, "__got", 16u) == 0;
}

static inline size_t
hakios_tweaks_rebind_ptr_slots(
    uintptr_t *slots,
    size_t count,
    uintptr_t target,
    uintptr_t replacement)
{
    if (slots == NULL || count == 0u || target == 0u || replacement == 0u || target == replacement) {
        return 0u;
    }
    size_t replaced = 0u;
    for (size_t i = 0u; i < count; ++i) {
        if (slots[i] == target) {
            slots[i] = replacement;
            ++replaced;
        }
    }
    return replaced;
}

struct HakiosTweaksPtrSectionDesc {
    uint64_t vmaddr;
    uint64_t size;
    bool is_const;
};

/*
 * 解析内存或文件映射的 64-bit Mach-O 头，收集 __DATA/__DATA_CONST 中可重绑定的
 * __la_symbol_ptr / __got 节；遇到 shared cache 镜像（MH_DYLIB_IN_CACHE）立即返回 0。
 */
static inline size_t
hakios_tweaks_macho64_collect_ptr_sections(
    const uint8_t *mh_bytes,
    size_t avail_len,
    struct HakiosTweaksPtrSectionDesc *out_secs,
    size_t max_secs)
{
    if (mh_bytes == NULL || avail_len < 32u || out_secs == NULL || max_secs == 0u) {
        return 0u;
    }
    if (hakios_tweaks_read_le32(mh_bytes) != 0xFEEDFACFu) {
        return 0u;
    }
    uint32_t flags = hakios_tweaks_read_le32(mh_bytes + 24u);
    if ((flags & HAKIOS_TWEAKS_MH_DYLIB_IN_CACHE) != 0u) {
        return 0u;
    }
    uint32_t ncmds = hakios_tweaks_read_le32(mh_bytes + 16u);
    uint32_t sizeofcmds = hakios_tweaks_read_le32(mh_bytes + 20u);
    size_t max_cmds_bytes = avail_len - 32u;
    size_t cmds_end = 32u + ((size_t)sizeofcmds < max_cmds_bytes ? (size_t)sizeofcmds : max_cmds_bytes);
    size_t off = 32u;
    size_t found = 0u;

    for (uint32_t i = 0u; i < ncmds && found < max_secs; ++i) {
        if (off >= cmds_end || cmds_end - off < 8u) {
            break;
        }
        uint32_t cmd = hakios_tweaks_read_le32(mh_bytes + off);
        uint32_t cmdsize = hakios_tweaks_read_le32(mh_bytes + off + 4u);
        if (cmdsize < 8u || (size_t)cmdsize > cmds_end - off) {
            break;
        }
        if (cmd == 0x00000019u /* LC_SEGMENT_64 */ && cmdsize >= 72u) {
            uint32_t nsects = hakios_tweaks_read_le32(mh_bytes + off + 64u);
            size_t soff = off + 72u;
            size_t seg_end = off + (size_t)cmdsize;
            for (uint32_t s = 0u; s < nsects && found < max_secs; ++s) {
                if (soff > seg_end || seg_end - soff < 80u) {
                    break;
                }
                const char *sectname = (const char *)(mh_bytes + soff);
                const char *segname = (const char *)(mh_bytes + soff + 16u);
                if (hakios_tweaks_is_rebindable_ptr_section(segname, sectname)) {
                    uint64_t vmaddr = hakios_tweaks_read_le64(mh_bytes + soff + 32u);
                    uint64_t sz = hakios_tweaks_read_le64(mh_bytes + soff + 40u);
                    if (sz >= sizeof(uintptr_t) && (sz % sizeof(uintptr_t)) == 0u) {
                        out_secs[found].vmaddr = vmaddr;
                        out_secs[found].size = sz;
                        out_secs[found].is_const = (strncmp(segname, "__DATA_CONST", 16u) == 0);
                        ++found;
                    }
                }
                soff += 80u;
            }
        }
        off += (size_t)cmdsize;
    }
    return found;
}

#endif /* HAKIOS_TWEAKS_POLICY_H */
