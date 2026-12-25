// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hakios_tweaks_policy.h"

static void
put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void
put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static size_t
build_thin_macho64(
    uint8_t *out,
    size_t cap,
    uint32_t cputype,
    const uint32_t *cmds,
    const char *const *paths,
    size_t count)
{
    assert(cap >= 32u);
    memset(out, 0, cap);
    put_le32(out + 0u, 0xFEEDFACFu);
    put_le32(out + 4u, cputype);
    put_le32(out + 12u, 6u); /* MH_DYLIB */
    put_le32(out + 16u, (uint32_t)count);

    size_t off = 32u;
    for (size_t i = 0u; i < count; ++i) {
        size_t slen = strlen(paths[i]) + 1u;
        size_t cmdsize = (24u + slen + 7u) & ~(size_t)7u;
        assert(off + cmdsize <= cap);
        put_le32(out + off + 0u, cmds[i]);
        put_le32(out + off + 4u, (uint32_t)cmdsize);
        put_le32(out + off + 8u, 24u);
        memcpy(out + off + 24u, paths[i], slen);
        off += cmdsize;
    }
    put_le32(out + 20u, (uint32_t)(off - 32u));
    return off;
}

static void
test_sb_only_macho_policy(void)
{
    /* 8. SpringBoard process identification */
    assert(hakios_tweaks_is_springboard_process("SpringBoard", "com.apple.springboard"));
    assert(hakios_tweaks_is_springboard_process("SpringBoard", NULL));
    assert(hakios_tweaks_is_springboard_process(NULL, "com.apple.springboard"));
    assert(hakios_tweaks_is_springboard_process("Other", "com.apple.SpringBoard"));
    assert(!hakios_tweaks_is_springboard_process("Chrome", "com.google.chrome.ios"));
    assert(!hakios_tweaks_is_springboard_process("Aweme", "com.ss.iphone.ugc.Aweme"));
    assert(!hakios_tweaks_is_springboard_process("SpringBoardUIService", "com.apple.SpringBoardUIService"));
    assert(!hakios_tweaks_is_springboard_process(NULL, NULL));
    assert(!hakios_tweaks_is_springboard_process("", ""));

    /* 9. Thin arm64 Mach-O: positive cases for all 4 dylib load commands */
    uint8_t thin[512];
    {
        const uint32_t cmds[] = { 0x0000000Cu, 0x0000000Cu };
        const char *paths[] = {
            "/System/Library/Frameworks/UIKit.framework/UIKit",
            "/System/Library/PrivateFrameworks/SpringBoardUI.framework/SpringBoardUI",
        };
        size_t sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 2u);
        assert(hakios_tweaks_macho_links_sb_only_framework(thin, sz));
        /* SpringBoard allows it; Chrome / Aweme block it */
        assert(hakios_tweaks_is_springboard_process("SpringBoard", "com.apple.springboard"));
        assert(!hakios_tweaks_is_springboard_process("Chrome", "com.google.chrome.ios") &&
               hakios_tweaks_macho_links_sb_only_framework(thin, sz));
        assert(!hakios_tweaks_is_springboard_process("Aweme", "com.ss.iphone.ugc.Aweme") &&
               hakios_tweaks_macho_links_sb_only_framework(thin, sz));
    }
    {
        const uint32_t cmds[] = { 0x80000018u }; /* LC_LOAD_WEAK_DYLIB */
        const char *paths[] = {
            "/System/Library/PrivateFrameworks/SpringBoardHome.framework/SpringBoardHome",
        };
        size_t sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 1u);
        assert(hakios_tweaks_macho_links_sb_only_framework(thin, sz));
    }
    {
        const uint32_t cmds[] = { 0x8000001Fu }; /* LC_REEXPORT_DYLIB */
        const char *paths[] = {
            "/System/Library/PrivateFrameworks/SpringBoard.framework/SpringBoard",
        };
        size_t sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 1u);
        assert(hakios_tweaks_macho_links_sb_only_framework(thin, sz));
    }
    {
        const uint32_t cmds[] = { 0x80000023u }; /* LC_LOAD_UPWARD_DYLIB */
        const char *paths[] = {
            "/System/Library/PrivateFrameworks/SpringBoardUI.framework/SpringBoardUI",
        };
        size_t sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 1u);
        assert(hakios_tweaks_macho_links_sb_only_framework(thin, sz));
    }

    /* 10. Thin arm64 Mach-O: negative cases (UIKit / SpringBoardServices / SpringBoardFoundation allowed) */
    {
        const uint32_t cmds[] = { 0x0000000Cu, 0x0000000Cu, 0x0000000Cu };
        const char *paths[] = {
            "/System/Library/Frameworks/UIKit.framework/UIKit",
            "/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",
            "/System/Library/PrivateFrameworks/SpringBoardFoundation.framework/SpringBoardFoundation",
        };
        size_t sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 3u);
        assert(!hakios_tweaks_macho_links_sb_only_framework(thin, sz));
    }

    /* 11. FAT Mach-O (big-endian on disk: CA FE BA BE) targeting arm64 slice */
    {
        uint8_t fat[1024];
        memset(fat, 0, sizeof(fat));
        put_be32(fat + 0u, 0xCAFEBABEu);
        put_be32(fat + 4u, 2u);

        uint8_t s0[256], s1[256];
        const uint32_t c0[] = { 0x0000000Cu };
        const char *p0[] = { "/System/Library/Frameworks/UIKit.framework/UIKit" };
        size_t s0_sz = build_thin_macho64(s0, sizeof(s0), 0x01000007u, c0, p0, 1u);

        const uint32_t c1[] = { 0x0000000Cu };
        const char *p1[] = { "/System/Library/PrivateFrameworks/SpringBoardUI.framework/SpringBoardUI" };
        size_t s1_sz = build_thin_macho64(s1, sizeof(s1), 0x0100000Cu, c1, p1, 1u);

        /* arch[0] = x86_64 at 128 */
        put_be32(fat + 8u, 0x01000007u);
        put_be32(fat + 16u, 128u);
        put_be32(fat + 20u, (uint32_t)s0_sz);
        /* arch[1] = arm64 at 512 */
        put_be32(fat + 28u, 0x0100000Cu);
        put_be32(fat + 36u, 512u);
        put_be32(fat + 40u, (uint32_t)s1_sz);

        memcpy(fat + 128u, s0, s0_sz);
        memcpy(fat + 512u, s1, s1_sz);
        assert(hakios_tweaks_macho_links_sb_only_framework(fat, sizeof(fat)));

        /* Flip: x86_64 has SpringBoardUI, arm64 has only UIKit -> must NOT trigger */
        memcpy(fat + 128u, s1, s1_sz);
        memcpy(fat + 512u, s0, s0_sz);
        put_be32(fat + 20u, (uint32_t)s1_sz);
        put_be32(fat + 40u, (uint32_t)s0_sz);
        assert(!hakios_tweaks_macho_links_sb_only_framework(fat, sizeof(fat)));
    }

    /* 12. FAT Mach-O (little-endian magic 0xCAFEBABE in LE) + out-of-window arm64 slice offset */
    {
        uint8_t fat[512];
        memset(fat, 0, sizeof(fat));
        put_le32(fat + 0u, 0xCAFEBABEu);
        put_le32(fat + 4u, 1u);

        uint8_t s_arm64[256];
        const uint32_t c1[] = { 0x0000000Cu };
        const char *p1[] = { "/System/Library/PrivateFrameworks/SpringBoardHome.framework/SpringBoardHome" };
        size_t s_sz = build_thin_macho64(s_arm64, sizeof(s_arm64), 0x0100000Cu, c1, p1, 1u);

        put_le32(fat + 8u, 0x0100000Cu);
        put_le32(fat + 16u, 64u);
        put_le32(fat + 20u, (uint32_t)s_sz);
        memcpy(fat + 64u, s_arm64, s_sz);
        assert(hakios_tweaks_macho_links_sb_only_framework(fat, sizeof(fat)));

        /* Far slice offset (0x40000 > buf len): safe false + exact slice offset collection */
        put_le32(fat + 16u, 0x40000u);
        put_le32(fat + 20u, 0x10000u);
        assert(!hakios_tweaks_macho_links_sb_only_framework(fat, 64u));
        uint64_t offs[4] = { 0 };
        uint64_t szs[4] = { 0 };
        size_t ns = hakios_tweaks_macho_collect_arm64_fat_slices(fat, 64u, offs, szs, 4u);
        assert(ns == 1u && offs[0] == 0x40000u && szs[0] == 0x10000u);
    }

    /* 13. Malformed / truncated buffers (ASan + UBSan bounds torture) */
    assert(!hakios_tweaks_macho_links_sb_only_framework(NULL, 0u));
    assert(!hakios_tweaks_macho_links_sb_only_framework(NULL, 128u));
    {
        uint8_t tiny[4] = { 0xCF, 0xFA, 0xED, 0xFE };
        assert(!hakios_tweaks_macho_links_sb_only_framework(tiny, 0u));
        assert(!hakios_tweaks_macho_links_sb_only_framework(tiny, 3u));
        assert(!hakios_tweaks_macho_links_sb_only_framework(tiny, 4u));
    }
    {
        /* Truncate valid SB-only Mach-O at every single byte prefix */
        const uint32_t cmds[] = { 0x0000000Cu };
        const char *paths[] = {
            "/System/Library/PrivateFrameworks/SpringBoardUI.framework/SpringBoardUI",
        };
        size_t full_sz = build_thin_macho64(thin, sizeof(thin), 0x0100000Cu, cmds, paths, 1u);
        for (size_t cut = 0u; cut < full_sz; ++cut) {
            uint8_t *exact = (uint8_t *)malloc(cut > 0u ? cut : 1u);
            assert(exact != NULL);
            if (cut > 0u) {
                memcpy(exact, thin, cut);
            }
            /* Truncated before cmdsize completes must never OOB and must return false */
            assert(!hakios_tweaks_macho_links_sb_only_framework(exact, cut));
            free(exact);
        }
    }
    {
        /* cmdsize = 0, cmdsize = 4, cmdsize = 0xFFFFFFFF, huge ncmds/sizeofcmds, bad name_off */
        uint8_t bad[64];
        memset(bad, 0, sizeof(bad));
        put_le32(bad + 0u, 0xFEEDFACFu);
        put_le32(bad + 16u, 0xFFFFFFFFu);
        put_le32(bad + 20u, 0xFFFFFFFFu);
        put_le32(bad + 32u, 0x0000000Cu);
        put_le32(bad + 36u, 0u);
        assert(!hakios_tweaks_macho_links_sb_only_framework(bad, sizeof(bad)));

        put_le32(bad + 36u, 4u);
        assert(!hakios_tweaks_macho_links_sb_only_framework(bad, sizeof(bad)));

        put_le32(bad + 36u, 0xFFFFFFFFu);
        assert(!hakios_tweaks_macho_links_sb_only_framework(bad, sizeof(bad)));

        put_le32(bad + 36u, 32u);
        put_le32(bad + 40u, 0xFFFFFFFFu);
        assert(!hakios_tweaks_macho_links_sb_only_framework(bad, sizeof(bad)));

        put_le32(bad + 40u, 16u); /* name_off < 24 */
        assert(!hakios_tweaks_macho_links_sb_only_framework(bad, sizeof(bad)));
    }
    {
        /* Unterminated string inside LC_LOAD_DYLIB (no NUL byte) */
        uint8_t nonul[80];
        memset(nonul, 'A', sizeof(nonul));
        put_le32(nonul + 0u, 0xFEEDFACFu);
        put_le32(nonul + 16u, 1u);
        put_le32(nonul + 20u, 48u);
        put_le32(nonul + 32u, 0x0000000Cu);
        put_le32(nonul + 36u, 48u);
        put_le32(nonul + 40u, 24u);
        assert(!hakios_tweaks_macho_links_sb_only_framework(nonul, sizeof(nonul)));
        memcpy(nonul + 56u, "SpringBoardUI.framework", 23u);
        assert(hakios_tweaks_macho_links_sb_only_framework(nonul, sizeof(nonul)));
    }
    {
        /* Malformed FAT header with huge nfat_arch */
        uint8_t badfat[32];
        memset(badfat, 0, sizeof(badfat));
        put_be32(badfat + 0u, 0xCAFEBABEu);
        put_be32(badfat + 4u, 0xFFFFFFFFu);
        assert(!hakios_tweaks_macho_links_sb_only_framework(badfat, sizeof(badfat)));
    }
}

int
main(void)
{
    /* 1. Safe mode env */
    assert(!hakios_tweaks_is_safe_mode_env(NULL));
    assert(!hakios_tweaks_is_safe_mode_env(""));
    assert(!hakios_tweaks_is_safe_mode_env("0"));
    assert(hakios_tweaks_is_safe_mode_env("1"));
    assert(hakios_tweaks_is_safe_mode_env("true"));
    assert(hakios_tweaks_is_safe_mode_env("TRUE"));
    assert(hakios_tweaks_is_safe_mode_env("yes"));

    /* 2. Critical daemon deny list + allowed tweak targets */
    assert(hakios_tweaks_should_skip_process(NULL));
    assert(hakios_tweaks_should_skip_process(""));
    assert(hakios_tweaks_should_skip_process("backboardd"));
    assert(hakios_tweaks_should_skip_process("mediaserverd"));
    assert(hakios_tweaks_should_skip_process("profiled"));
    assert(hakios_tweaks_should_skip_process("nehelper"));
    assert(hakios_tweaks_should_skip_process("nesessionmanager"));
    assert(hakios_tweaks_should_skip_process("hakios-jb-pkgd"));
    assert(hakios_tweaks_should_skip_process("com.apple.WebKit.WebContent"));
    assert(!hakios_tweaks_should_skip_process("SpringBoard"));
    assert(!hakios_tweaks_should_skip_process("Preferences"));
    assert(!hakios_tweaks_should_skip_process("chronod"));
    assert(!hakios_tweaks_should_skip_process("WidgetRenderer_Default"));
    assert(!hakios_tweaks_should_skip_process("itunesstored"));
    assert(!hakios_tweaks_should_skip_process("storekitd"));
    assert(!hakios_tweaks_should_skip_process("appstored"));
    assert(!hakios_tweaks_should_skip_process("kbd"));

    /* 3. App-only bundle isolation + early-ctor fallback class map */
    assert(!hakios_tweaks_is_app_only_bundle_id(NULL));
    assert(!hakios_tweaks_is_app_only_bundle_id(""));
    /* All required Apple system App bundle IDs (case-insensitive) */
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.springboard"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.SpringBoard"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.Preferences"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.preferences"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.mobilesafari"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.MobileSafari"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.AppStore"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.mobilephone"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.MobileSMS"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.mobileslideshow"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.camera"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.weather"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.Maps"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.MobileAddressBook"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.mobilemail"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.mobilenotes"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.chronod"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.chrono.WidgetRenderer-Default"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.apple.chrono.WidgetRenderer-CarPlay"));
    /* Non-com.apple.* third-party App bundle IDs must also be app-only */
    assert(hakios_tweaks_is_app_only_bundle_id("com.ss.iphone.ugc.Aweme"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.tencent.xin"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.google.chrome.ios"));
    assert(hakios_tweaks_is_app_only_bundle_id("com.liguangming.Shadowrocket"));
    /* Genuine Apple framework/bundle IDs must NOT be app-only */
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.UIKit"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.UIKitCore"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.WebKit"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.StoreKit"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.BatteryUsageUI"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.ControlCenterUI"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.SpringBoardHome"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.SpringBoardUI"));
    assert(!hakios_tweaks_is_app_only_bundle_id("com.apple.Security"));

    /* Fallback class map: SpringBoard & Preferences MUST be removed; real frameworks retained */
    assert(hakios_tweaks_bundle_fallback_class("com.apple.springboard") == NULL);
    assert(hakios_tweaks_bundle_fallback_class("com.apple.SpringBoard") == NULL);
    assert(hakios_tweaks_bundle_fallback_class("com.apple.Preferences") == NULL);
    assert(hakios_tweaks_bundle_fallback_class("com.apple.preferences") == NULL);
    assert(hakios_tweaks_bundle_fallback_class("com.ss.iphone.ugc.Aweme") == NULL);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.UIKit"), "UIApplication") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.uikitcore"), "UIApplication") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.SpringBoardHome"), "SBHIconModel") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.ControlCenterUI"), "CCUIModularControlCenterOverlayViewController") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.StoreKit"), "SKPaymentQueue") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.BatteryUsageUI"), "BatteryUIController") == 0);
    assert(strcmp(hakios_tweaks_bundle_fallback_class("com.apple.ChronoCore"), "CHDMonotonicTimer") == 0);
    assert(hakios_tweaks_bundle_fallback_class("com.apple.NonExistentFramework") == NULL);

    /* 4. Zero-I/O dyld loaded image path matching + Aweme/Chrome cross-process pollution regression */
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.ControlCenterUI",
        "/System/Library/PrivateFrameworks/ControlCenterUI.framework/ControlCenterUI"));
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.controlcenterui",
        "/System/Library/PrivateFrameworks/ControlCenterUI.framework/ControlCenterUI"));
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.BatteryUsageUI",
        "/System/Library/PreferenceBundles/BatteryUsageUI.bundle/BatteryUsageUI"));
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.Security",
        "/System/Library/Frameworks/Security.framework/Security"));
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.UIKit",
        "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore"));
    assert(hakios_tweaks_bundle_matches_image_path(
        "com.apple.StoreKit",
        "/System/Library/Frameworks/StoreKit.framework/StoreKit"));
    /* App-only IDs must NEVER match PrivateFrameworks/Frameworks images via dyld */
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.apple.Preferences",
        "/System/Library/PrivateFrameworks/Preferences.framework/Preferences"));
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.apple.springboard",
        "/System/Library/PrivateFrameworks/SpringBoard.framework/SpringBoard"));
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.ss.iphone.ugc.Aweme",
        "/private/var/containers/Bundle/Application/Aweme.framework/Aweme"));

    /* End-to-end process isolation matrix: Aweme & Chrome loading Preferences.framework + SpringBoard.framework */
    {
        const char *const polluted_images[] = {
            "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore",
            "/System/Library/PrivateFrameworks/Preferences.framework/Preferences",
            "/System/Library/PrivateFrameworks/SpringBoard.framework/SpringBoard",
            "/System/Library/Frameworks/StoreKit.framework/StoreKit",
            "/System/Library/PreferenceBundles/BatteryUsageUI.bundle/BatteryUsageUI",
        };
        const size_t n_imgs = sizeof(polluted_images) / sizeof(polluted_images[0]);

        /* Aweme: com.apple.Preferences & com.apple.springboard MUST return false; Aweme + real frameworks match */
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.Preferences", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.springboard", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.ss.iphone.ugc.Aweme", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.UIKit", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.StoreKit", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.BatteryUsageUI", "com.ss.iphone.ugc.Aweme", polluted_images, n_imgs));

        /* Chrome: com.apple.Preferences & com.apple.springboard MUST return false */
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.Preferences", "com.google.chrome.ios", polluted_images, n_imgs));
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.springboard", "com.google.chrome.ios", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.google.chrome.ios", "com.google.chrome.ios", polluted_images, n_imgs));

        /* SpringBoard & Preferences: 100% hit on their own main_identifier (CI) */
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.springboard", "com.apple.springboard", NULL, 0u));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.SpringBoard", "com.apple.springboard", NULL, 0u));
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.Preferences", "com.apple.springboard", polluted_images, n_imgs));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.Preferences", "com.apple.Preferences", NULL, 0u));
        assert(hakios_tweaks_bundle_matches_process_images(
            "com.apple.preferences", "com.apple.Preferences", NULL, 0u));
        assert(!hakios_tweaks_bundle_matches_process_images(
            "com.apple.springboard", "com.apple.Preferences", polluted_images, n_imgs));
    }

    /* Negative cases: non-bundle/framework paths or mismatched stems must never false-match */
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.apple.Security",
        "/usr/lib/libSecurity.dylib"));
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.apple.StoreKit",
        "/System/Library/Frameworks/StoreKitCore.framework/StoreKitCore"));
    assert(!hakios_tweaks_bundle_matches_image_path(
        "com.apple.a",
        "/System/Library/Frameworks/a.framework/a"));
    assert(!hakios_tweaks_bundle_matches_image_path(NULL, "/System/Library/Frameworks/UIKit.framework/UIKit"));
    assert(!hakios_tweaks_bundle_matches_image_path("com.apple.UIKit", NULL));

    /* 5. Filter Any / All / CoreFoundationVersion semantics */
    assert(!hakios_tweaks_mode_is_all(NULL));
    assert(!hakios_tweaks_mode_is_all(""));
    assert(!hakios_tweaks_mode_is_all("Any"));
    assert(hakios_tweaks_mode_is_all("All"));

    /* Default Any (OR across Bundles/Executables/Classes; CFVersion always AND) */
    assert(hakios_tweaks_eval_filter(true, true, true, false, false, false, false, false, false));
    assert(hakios_tweaks_eval_filter(true, false, true, true, false, false, false, false, false));
    assert(!hakios_tweaks_eval_filter(true, false, true, false, false, false, false, false, false));
    assert(!hakios_tweaks_eval_filter(true, true, false, false, false, false, true, false, false));
    assert(hakios_tweaks_eval_filter(true, true, false, false, false, false, true, true, false));

    /* Explicit All (AND across all declared conditions) */
    assert(!hakios_tweaks_eval_filter(true, true, true, false, false, false, false, false, true));
    assert(hakios_tweaks_eval_filter(true, true, true, true, false, false, false, false, true));

    /* 6. Deferred watch eligibility (hakios_tweaks_filter_may_match_later) */
    /* CFVersion failed -> never watch */
    assert(!hakios_tweaks_filter_may_match_later(true, false, true, false, false, false, true, false, false));
    /* Executables-only -> never watch */
    assert(!hakios_tweaks_filter_may_match_later(false, false, false, true, false, false, false, false, false));
    /* App-only Bundles (e.g. com.apple.springboard / com.apple.Preferences / Aweme) & no Classes -> NEVER watch! */
    assert(!hakios_tweaks_filter_may_match_later(true, false, false, false, false, false, false, false, false));
    /* Mode=All with App-only Bundles missed (in Aweme) even if Classes declared -> NEVER watch! */
    assert(!hakios_tweaks_filter_may_match_later(true, false, false, false, false, true, false, false, true));
    /* Mode=All with App-only Bundles HIT (in SpringBoard) + pending Classes -> watch! */
    assert(hakios_tweaks_filter_may_match_later(true, true, false, false, false, true, false, false, true));
    /* Mode=All with failed Executables -> never watch */
    assert(!hakios_tweaks_filter_may_match_later(true, false, true, true, false, false, false, false, true));
    /* Mode=All with matched Executables + pending framework Bundles (e.g. StoreKit) -> watch! */
    assert(hakios_tweaks_filter_may_match_later(true, false, true, true, true, false, false, false, true));
    /* Mode=Any with pending framework Bundles (e.g. BatteryUsageUI / StoreKit / UIKit) -> watch! */
    assert(hakios_tweaks_filter_may_match_later(true, false, true, false, false, false, false, false, false));
    /* Mode=Any with pending Classes (e.g. BatteryUIController) -> watch! */
    assert(hakios_tweaks_filter_may_match_later(false, false, false, false, false, true, false, false, false));

    /* 7. CFVersion bounds & plist pair path validation */
    assert(hakios_tweaks_eval_cfversion(1977.0, 1u, 1900.0, 0.0));
    assert(!hakios_tweaks_eval_cfversion(1800.0, 1u, 1900.0, 0.0));
    assert(hakios_tweaks_eval_cfversion(1977.0, 2u, 1900.0, 2000.0));
    assert(!hakios_tweaks_eval_cfversion(2000.0, 2u, 1900.0, 2000.0));

    assert(hakios_tweaks_is_valid_plist_name("CTHermesBatteryUI.plist"));
    assert(!hakios_tweaks_is_valid_plist_name(".hidden.plist"));
    assert(!hakios_tweaks_is_valid_plist_name("../escape.plist"));
    assert(!hakios_tweaks_is_valid_plist_name("foo/bar.plist"));

    char pbuf[256], dbuf[256];
    assert(hakios_tweaks_build_pair_paths(
        "/var/jb/usr/lib/TweakInject", "LiquidAssRWB.plist",
        pbuf, sizeof(pbuf), dbuf, sizeof(dbuf)));
    assert(strcmp(pbuf, "/var/jb/usr/lib/TweakInject/LiquidAssRWB.plist") == 0);
    assert(strcmp(dbuf, "/var/jb/usr/lib/TweakInject/LiquidAssRWB.dylib") == 0);

    test_sb_only_macho_policy();

    /* 14. r956-filter-v5: lib*-first + ASCII case-insensitive tweak load order */
    {
        assert(hakios_tweaks_load_tier(NULL) == 2);
        assert(hakios_tweaks_load_tier("") == 2);
        assert(hakios_tweaks_load_tier("lib.plist") == 1);
        assert(hakios_tweaks_load_tier("libsupervip.plist") == 0);
        assert(hakios_tweaks_load_tier("LibColorPicker.plist") == 0);
        assert(hakios_tweaks_load_tier("/var/jb/usr/lib/TweakInject/libhooker.plist") == 0);
        assert(hakios_tweaks_load_tier("crack.plist") == 1);
        assert(hakios_tweaks_load_tier("Myrtle.plist") == 1);

        assert(hakios_tweaks_cmp_plist_name(NULL, NULL) == 0);
        assert(hakios_tweaks_cmp_plist_name(NULL, "a.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("a.plist", NULL) > 0);
        assert(hakios_tweaks_cmp_plist_name("libsupervip.plist", "Myrtle.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("libsupervip.plist", "crack.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("libsupervip.plist", "AA_First.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("crack.plist", "Myrtle.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("iapstore.plist", "Myrtle.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("Myrtle.plist", "MyrtleSupport.plist") < 0);
        /* Deterministic tie-breaker when case-insensitively equal */
        assert(hakios_tweaks_cmp_plist_name("Alpha.plist", "alpha.plist") < 0);
        assert(hakios_tweaks_cmp_plist_name("alpha.plist", "Alpha.plist") > 0);

        /* Exact 11-tweak SpringBoard roster from r955pass5: verify full sorted order */
        const char *roster[] = {
            "MyrtleSupport.plist",
            "CTHermesProMotion.plist",
            "Myrtle.plist",
            "CTHermesBatteryUI.plist",
            "iapstore.plist",
            "CTHermesForeground.plist",
            "libsupervip.plist",
            "CTHermesPowerSave.plist",
            "crack.plist",
            "CTHermesFaceDownLock.plist",
            "CTHermesCCRegistration.plist",
        };
        const size_t n = sizeof(roster) / sizeof(roster[0]);
        /* Insertion sort using hakios_tweaks_cmp_plist_name and verify strict weak ordering */
        for (size_t i = 0; i < n; ++i) {
            assert(hakios_tweaks_cmp_plist_name(roster[i], roster[i]) == 0);
            for (size_t j = i + 1; j < n; ++j) {
                int c1 = hakios_tweaks_cmp_plist_name(roster[i], roster[j]);
                int c2 = hakios_tweaks_cmp_plist_name(roster[j], roster[i]);
                assert((c1 < 0 && c2 > 0) || (c1 > 0 && c2 < 0));
            }
        }
        for (size_t i = 1; i < n; ++i) {
            const char *key = roster[i];
            size_t j = i;
            while (j > 0 && hakios_tweaks_cmp_plist_name(roster[j - 1], key) > 0) {
                roster[j] = roster[j - 1];
                --j;
            }
            roster[j] = key;
        }
        assert(strcmp(roster[0], "libsupervip.plist") == 0);
        assert(strcmp(roster[1], "crack.plist") == 0);
        assert(strcmp(roster[2], "CTHermesBatteryUI.plist") == 0);
        assert(strcmp(roster[8], "iapstore.plist") == 0);
        assert(strcmp(roster[9], "Myrtle.plist") == 0);
        assert(strcmp(roster[10], "MyrtleSupport.plist") == 0);
    }

    /* 15. r958-respring-v6: ElleKit thread-safety guard, SB watchdog & one-shot skip breadcrumb */
    {
        /* 15a. ElleKit thread-safety guard default ON + escape hatch */
        assert(hakios_tweaks_should_disable_ek_thread_safety(NULL));
        assert(hakios_tweaks_should_disable_ek_thread_safety(""));
        assert(hakios_tweaks_should_disable_ek_thread_safety("0"));
        assert(!hakios_tweaks_should_disable_ek_thread_safety("1"));
        assert(!hakios_tweaks_should_disable_ek_thread_safety("true"));
        assert(!hakios_tweaks_should_disable_ek_thread_safety("yes"));

        /* 15b. SpringBoard-only transient watchdog default + escape hatch + timeout clamp */
        assert(hakios_tweaks_should_arm_sb_watchdog(true, NULL));
        assert(hakios_tweaks_should_arm_sb_watchdog(true, "0"));
        assert(!hakios_tweaks_should_arm_sb_watchdog(true, "1"));
        assert(!hakios_tweaks_should_arm_sb_watchdog(false, NULL));
        assert(!hakios_tweaks_should_arm_sb_watchdog(false, "0"));

        assert(hakios_tweaks_watchdog_timeout_sec(NULL) == 10u);
        assert(hakios_tweaks_watchdog_timeout_sec("") == 10u);
        assert(hakios_tweaks_watchdog_timeout_sec("abc") == 10u);
        assert(hakios_tweaks_watchdog_timeout_sec("-5") == 10u);
        assert(hakios_tweaks_watchdog_timeout_sec("1") == 3u);
        assert(hakios_tweaks_watchdog_timeout_sec("3") == 3u);
        assert(hakios_tweaks_watchdog_timeout_sec("15") == 15u);
        assert(hakios_tweaks_watchdog_timeout_sec("9999") == 60u);

        /* 15c. Basename & dylib validation */
        assert(strcmp(hakios_tweaks_path_basename("/var/jb/usr/lib/TweakInject/CTHermesProMotion.dylib"),
                      "CTHermesProMotion.dylib") == 0);
        assert(hakios_tweaks_path_basename("") == NULL);
        assert(hakios_tweaks_path_basename("/a/b/") == NULL);
        assert(hakios_tweaks_is_valid_dylib_basename("CTHermesProMotion.dylib"));
        assert(!hakios_tweaks_is_valid_dylib_basename(".hidden.dylib"));
        assert(!hakios_tweaks_is_valid_dylib_basename("bad..name.dylib"));
        assert(!hakios_tweaks_is_valid_dylib_basename("foo/bar.dylib"));
        assert(!hakios_tweaks_is_valid_dylib_basename("a.plist"));
        assert(!hakios_tweaks_is_valid_dylib_basename(".dylib"));

        /* 15d. Pure-C breadcrumb format/parse roundtrip + TTL + security rejection */
        char bc[320];
        char parsed[256];
        size_t n = hakios_tweaks_format_skip_breadcrumb(
            1766300000ULL, "/var/jb/usr/lib/TweakInject/CTHermesProMotion.dylib", bc, sizeof(bc));
        assert(n > 0u);
        assert(strcmp(bc, "1766300000\nCTHermesProMotion.dylib\n") == 0);

        /* Valid within TTL [0..120s] */
        assert(hakios_tweaks_parse_skip_breadcrumb(bc, n, 1766300000ULL, parsed, sizeof(parsed)));
        assert(strcmp(parsed, "CTHermesProMotion.dylib") == 0);
        assert(hakios_tweaks_parse_skip_breadcrumb(bc, n, 1766300120ULL, parsed, sizeof(parsed)));
        assert(strcmp(parsed, "CTHermesProMotion.dylib") == 0);

        /* Expired (> 120s) or clock-skewed (now < ts) rejected */
        assert(!hakios_tweaks_parse_skip_breadcrumb(bc, n, 1766300121ULL, parsed, sizeof(parsed)));
        assert(parsed[0] == '\0');
        assert(!hakios_tweaks_parse_skip_breadcrumb(bc, n, 1766299999ULL, parsed, sizeof(parsed)));
        assert(parsed[0] == '\0');

        /* Malformed/traversal breadcrumbs rejected */
        assert(!hakios_tweaks_parse_skip_breadcrumb("notnum\nFoo.dylib\n", 17u, 1766300005ULL, parsed, sizeof(parsed)));
        assert(!hakios_tweaks_parse_skip_breadcrumb("1766300000\n../evil.dylib\n", 25u, 1766300005ULL, parsed, sizeof(parsed)));
        assert(!hakios_tweaks_parse_skip_breadcrumb("1766300000\nFoo.plist\n", 21u, 1766300005ULL, parsed, sizeof(parsed)));
        assert(hakios_tweaks_format_skip_breadcrumb(0ULL, "/a/Foo.dylib", bc, sizeof(bc)) == 0u);
        assert(hakios_tweaks_format_skip_breadcrumb(1766300000ULL, "/a/Foo.dylib", bc, 8u) == 0u);

        /* One-shot skip matching */
        assert(hakios_tweaks_should_skip_one_shot(
            "/var/jb/usr/lib/TweakInject/CTHermesProMotion.dylib", "CTHermesProMotion.dylib"));
        assert(!hakios_tweaks_should_skip_one_shot(
            "/var/jb/usr/lib/TweakInject/CTHermesPowerSave.dylib", "CTHermesProMotion.dylib"));
        assert(!hakios_tweaks_should_skip_one_shot(
            "/var/jb/usr/lib/TweakInject/CTHermesProMotion.dylib", ""));
        assert(!hakios_tweaks_should_skip_one_shot(
            "/var/jb/usr/lib/TweakInject/CTHermesProMotion.dylib", NULL));

        /* 15e. r958-respring-v7: SpringBoard ctor-async-defer escape hatch + Mach-O ptr section & GOT rebind */
        assert(hakios_tweaks_should_defer_ctor_async(true, NULL));
        assert(hakios_tweaks_should_defer_ctor_async(true, "0"));
        assert(!hakios_tweaks_should_defer_ctor_async(true, "1"));
        assert(!hakios_tweaks_should_defer_ctor_async(true, "true"));
        assert(!hakios_tweaks_should_defer_ctor_async(false, NULL));

        assert(hakios_tweaks_is_rebindable_ptr_section("__DATA", "__la_symbol_ptr"));
        assert(hakios_tweaks_is_rebindable_ptr_section("__DATA", "__got"));
        assert(hakios_tweaks_is_rebindable_ptr_section("__DATA_CONST", "__got"));
        assert(!hakios_tweaks_is_rebindable_ptr_section("__TEXT", "__text"));
        assert(!hakios_tweaks_is_rebindable_ptr_section("__DATA", "__bss"));

        uintptr_t fake_got[4] = { 0x1001u, 0x2002u, 0x3003u, 0x2002u };
        assert(hakios_tweaks_rebind_ptr_slots(fake_got, 4u, 0x2002u, 0x9009u) == 2u);
        assert(fake_got[0] == 0x1001u && fake_got[1] == 0x9009u &&
               fake_got[2] == 0x3003u && fake_got[3] == 0x9009u);
        assert(hakios_tweaks_rebind_ptr_slots(fake_got, 4u, 0x2002u, 0x9009u) == 0u);
        assert(hakios_tweaks_rebind_ptr_slots(fake_got, 4u, 0x9009u, 0x9009u) == 0u);

        /* Synthetic 64-bit Mach-O with __DATA/__la_symbol_ptr + __DATA_CONST/__got + shared-cache reject */
        uint8_t mh[32u + 2u * (72u + 80u)];
        memset(mh, 0, sizeof(mh));
        /* magic=MH_MAGIC_64, ncmds=2, sizeofcmds=304, flags=0 */
        mh[0] = 0xCF; mh[1] = 0xFA; mh[2] = 0xED; mh[3] = 0xFE;
        mh[16] = 2u;
        uint32_t sc = 2u * (72u + 80u);
        mh[20] = (uint8_t)(sc & 0xFFu); mh[21] = (uint8_t)((sc >> 8) & 0xFFu);
        /* cmd 0: LC_SEGMENT_64 __DATA with 1 section __la_symbol_ptr */
        uint8_t *c0 = mh + 32u;
        c0[0] = 0x19u; c0[4] = 152u; c0[64] = 1u;
        memcpy(c0 + 72u, "__la_symbol_ptr", 15u);
        memcpy(c0 + 72u + 16u, "__DATA", 6u);
        c0[72u + 32u] = 0x00u; c0[72u + 33u] = 0x80u; /* vmaddr=0x8000 */
        c0[72u + 40u] = 0x20u;                        /* size=0x20 */
        /* cmd 1: LC_SEGMENT_64 __DATA_CONST with 1 section __got */
        uint8_t *c1 = c0 + 152u;
        c1[0] = 0x19u; c1[4] = 152u; c1[64] = 1u;
        memcpy(c1 + 72u, "__got", 5u);
        memcpy(c1 + 72u + 16u, "__DATA_CONST", 12u);
        c1[72u + 32u] = 0x00u; c1[72u + 33u] = 0x40u; /* vmaddr=0x4000 */
        c1[72u + 40u] = 0x10u;                        /* size=0x10 */

        struct HakiosTweaksPtrSectionDesc secs[4];
        assert(hakios_tweaks_macho64_collect_ptr_sections(mh, sizeof(mh), secs, 4u) == 2u);
        assert(secs[0].vmaddr == 0x8000u && secs[0].size == 0x20u && !secs[0].is_const);
        assert(secs[1].vmaddr == 0x4000u && secs[1].size == 0x10u && secs[1].is_const);

        /* MH_DYLIB_IN_CACHE (0x80000000) must be skipped immediately */
        mh[27] = 0x80u;
        assert(hakios_tweaks_macho64_collect_ptr_sections(mh, sizeof(mh), secs, 4u) == 0u);
    }

    puts("PASS: test_r958_tweaks_policy");
    return 0;
}
