// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_r959_auth_core.c — Host C11 (O2 + ASan/UBSan) verification suite for
 * hakios_auth_core.c (SHA-256, PBKDF2-HMAC-SHA256, 0-plaintext vault,
 * passcode classify, lockstate FSM, grace period, anti-wipe, escape hatches).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "hakios_auth_core.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
hex_to_bytes(const char *hex, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        unsigned int v = 0;
        assert(sscanf(hex + 2 * i, "%02x", &v) == 1);
        out[i] = (uint8_t)v;
    }
}

static void
test_crypto_vectors(void)
{
    /* FIPS 180-4 SHA-256("abc") */
    uint8_t digest[32], expect[32];
    hakios_sha256((const uint8_t *)"abc", 3u, digest);
    hex_to_bytes("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", expect, 32u);
    assert(hakios_ct_memeq(digest, expect, 32u));

    /* RFC 6070 / PBKDF2-HMAC-SHA256 vector: P="password", S="salt", c=2, dkLen=32 */
    uint8_t dk[32];
    assert(hakios_pbkdf2_hmac_sha256((const uint8_t *)"password", 8u,
                                     (const uint8_t *)"salt", 4u, 2u, dk, 32u));
    hex_to_bytes("ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43", expect, 32u);
    assert(hakios_ct_memeq(dk, expect, 32u));

    /* Real 100,000-round vector stability test */
    uint8_t dk1[32], dk2[32];
    assert(hakios_pbkdf2_hmac_sha256((const uint8_t *)"258096", 6u,
                                     (const uint8_t *)"0123456789abcdef0123456789abcdef", 32u,
                                     HAKIOS_PBKDF2_DEFAULT_ITER, dk1, 32u));
    assert(hakios_pbkdf2_hmac_sha256((const uint8_t *)"258096", 6u,
                                     (const uint8_t *)"0123456789abcdef0123456789abcdef", 32u,
                                     HAKIOS_PBKDF2_DEFAULT_ITER, dk2, 32u));
    assert(hakios_ct_memeq(dk1, dk2, 32u));
    dk2[15] ^= 0x01u;
    assert(!hakios_ct_memeq(dk1, dk2, 32u));
}

static void
test_passcode_classify(void)
{
    int32_t st = -99, sm = -99;
    assert(!hakios_passcode_classify("123", 3u, &st, &sm));
    assert(!hakios_passcode_classify("", 0u, &st, &sm));

    assert(hakios_passcode_classify("1234", 4u, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_SIMPLE && sm == HAKIOS_MC_SIMPLE_4DIGIT);

    assert(hakios_passcode_classify("123456", 6u, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_SIMPLE && sm == HAKIOS_MC_SIMPLE_6DIGIT);

    assert(hakios_passcode_classify("12345678", 8u, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_NUMERIC && sm == HAKIOS_MC_SIMPLE_NONE);

    assert(hakios_passcode_classify("Pass2026!", 9u, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_ALPHANUM && sm == HAKIOS_MC_SIMPLE_NONE);
}

static void
assert_file_has_no_plaintext(const char *path, const char *secret)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    uint8_t buf[4096];
    size_t n = fread(buf, 1u, sizeof(buf), f);
    fclose(f);
    assert(n == sizeof(struct hakios_passcode_vault));
    size_t slen = strlen(secret);
    for (size_t i = 0; i + slen <= n; ++i) {
        assert(memcmp(buf + i, secret, slen) != 0);
    }
}

static void
test_passcode_lifecycle_and_safety(const char *tmpdir)
{
    struct hakios_auth_paths p;
    hakios_auth_paths_init(&p, tmpdir);
    assert(hakios_auth_ensure_dirs(&p, false));

    /* Initially disabled (no passcode) */
    assert(!hakios_passcode_is_set(&p));
    assert(hakios_auth_get_mkb_lock_state(&p, 1000ULL, NULL) == HAKIOS_MKB_STATE_DISABLED);

    /* Set 6-digit passcode (use 2000 iters for fast unit test; 100k already tested above) */
    const char *pin1 = "847291";
    assert(hakios_passcode_set_or_change(&p, NULL, pin1, 2000u, NULL) == HAKIOS_MKB_SUCCESS);
    assert(hakios_passcode_is_set(&p));
    assert_file_has_no_plaintext(p.passcode_vault, pin1);

    int32_t st = -1, sm = -1;
    assert(hakios_passcode_get_screen_type(&p, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_SIMPLE && sm == HAKIOS_MC_SIMPLE_6DIGIT);

    /* Unlocked immediately after setting in Settings */
    assert(hakios_auth_get_mkb_lock_state(&p, 2000ULL, NULL) == HAKIOS_MKB_STATE_UNLOCKED);

    /* Lock now -> must be LOCKED */
    assert(hakios_auth_request_lock(&p, true, 3000ULL));
    assert(hakios_auth_get_mkb_lock_state(&p, 3000ULL, NULL) == HAKIOS_MKB_STATE_LOCKED);

    /* 20 wrong passcodes -> all rejected with -3, NEVER permanently locked or wiped */
    for (uint32_t i = 1u; i <= 20u; ++i) {
        assert(hakios_auth_unlock_with_passcode(&p, "000000", 6u) == HAKIOS_MKB_ERR_BAD_PASSCODE);
        uint32_t fails = 0u;
        assert(hakios_auth_get_mkb_lock_state(&p, 3500ULL + i, &fails) == HAKIOS_MKB_STATE_LOCKED);
        assert(fails == i);
    }

    /* Correct passcode unlocks immediately & resets failed_attempts to 0 */
    assert(hakios_auth_unlock_with_passcode(&p, pin1, 6u) == HAKIOS_MKB_SUCCESS);
    uint32_t fails_after = 99u;
    assert(hakios_auth_get_mkb_lock_state(&p, 4000ULL, &fails_after) == HAKIOS_MKB_STATE_UNLOCKED);
    assert(fails_after == 0u);

    /* Grace period test (60s): soft lock stays unlocked at +30s, locks at +60s */
    assert(hakios_passcode_set_grace_period(&p, 60u));
    assert(hakios_passcode_get_grace_period(&p) == 60u);
    assert(hakios_auth_request_lock(&p, false, 10000ULL));
    assert(hakios_auth_get_mkb_lock_state(&p, 40000ULL, NULL) == HAKIOS_MKB_STATE_UNLOCKED);
    assert(hakios_auth_get_mkb_lock_state(&p, 70000ULL, NULL) == HAKIOS_MKB_STATE_LOCKED);

    /* Simulated reboot / Respring (remove tmpfs lockstate) -> vault persists & boots LOCKED */
    assert(unlink(p.lockstate_path) == 0);
    assert(hakios_passcode_is_set(&p));
    assert(hakios_auth_get_mkb_lock_state(&p, 100ULL, NULL) == HAKIOS_MKB_STATE_LOCKED);
    assert(hakios_auth_unlock_with_passcode(&p, pin1, 6u) == HAKIOS_MKB_SUCCESS);

    /* Change passcode: wrong old MUST fail, right old -> 4-digit succeeds */
    assert(hakios_passcode_set_or_change(&p, "999999", "4321", 2000u, NULL) == HAKIOS_MKB_ERR_BAD_PASSCODE);
    assert(hakios_passcode_set_or_change(&p, pin1, "4321", 2000u, NULL) == HAKIOS_MKB_SUCCESS);
    assert_file_has_no_plaintext(p.passcode_vault, "4321");
    assert(hakios_passcode_get_screen_type(&p, &st, &sm));
    assert(st == HAKIOS_MC_SCREEN_SIMPLE && sm == HAKIOS_MC_SIMPLE_4DIGIT);
    assert(hakios_passcode_verify(&p, pin1, 6u) == HAKIOS_MKB_ERR_BAD_PASSCODE);
    assert(hakios_passcode_verify(&p, "4321", 4u) == HAKIOS_MKB_SUCCESS);

    /* Emergency Escape Hatch 1: DISABLE file */
    int dfd = open(p.passcode_disable, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(dfd >= 0);
    close(dfd);
    assert(hakios_auth_passcode_escaped(&p));
    assert(!hakios_passcode_is_set(&p));
    assert(hakios_auth_get_mkb_lock_state(&p, 200ULL, NULL) == HAKIOS_MKB_STATE_DISABLED);
    assert(unlink(p.passcode_disable) == 0);
    assert(hakios_passcode_is_set(&p));

    /* Emergency Escape Hatch 2: Env var HAKIOS_R959_NO_PASSCODE=1 */
    assert(setenv(HAKIOS_AUTH_NO_PASSCODE_ENV, "1", 1) == 0);
    assert(!hakios_passcode_is_set(&p));
    assert(hakios_auth_get_mkb_lock_state(&p, 200ULL, NULL) == HAKIOS_MKB_STATE_DISABLED);
    assert(unsetenv(HAKIOS_AUTH_NO_PASSCODE_ENV) == 0);
    assert(hakios_passcode_is_set(&p));

    /* Vault integrity tamper detection (1-byte flip -> safely rejected) */
    {
        struct hakios_passcode_vault saved;
        assert(hakios_passcode_vault_load(&p, &saved));
        int vfd = open(p.passcode_vault, O_RDWR);
        assert(vfd >= 0);
        uint8_t b = 0;
        assert(pread(vfd, &b, 1u, 16) == 1);
        b ^= 0x80u;
        assert(pwrite(vfd, &b, 1u, 16) == 1);
        close(vfd);
        assert(!hakios_passcode_is_set(&p));
        /* Restore valid vault */
        b ^= 0x80u;
        vfd = open(p.passcode_vault, O_RDWR);
        assert(pwrite(vfd, &b, 1u, 16) == 1);
        close(vfd);
        assert(hakios_passcode_is_set(&p));
    }

    /* Turn passcode OFF cleanly */
    assert(hakios_passcode_set_or_change(&p, "0000", NULL, 2000u, NULL) == HAKIOS_MKB_ERR_BAD_PASSCODE);
    assert(hakios_passcode_set_or_change(&p, "4321", NULL, 2000u, NULL) == HAKIOS_MKB_SUCCESS);
    assert(!hakios_passcode_is_set(&p));
    assert(hakios_auth_get_mkb_lock_state(&p, 300ULL, NULL) == HAKIOS_MKB_STATE_DISABLED);

    /* Face ID enrolled BEFORE passcode is set -> remains enabled once passcode is turned ON */
    {
        struct hakios_faceid_vault fv;
        memset(&fv, 0, sizeof(fv));
        fv.unlock_enabled = 1u;
        fv.template_count = 1u;
        fv.templates[0].desc[0] = 1.0f;
        assert(hakios_faceid_vault_save(&p, &fv));
        assert(hakios_faceid_is_enrolled(&p));
        assert(hakios_faceid_is_unlock_enabled(&p));
        assert(!hakios_passcode_is_set(&p));
        /* Now turn passcode ON (old=NULL) -> Face ID stays enrolled & unlock_enabled */
        assert(hakios_passcode_set_or_change(&p, NULL, "258963", 2000u, NULL) == HAKIOS_MKB_SUCCESS);
        assert(hakios_passcode_is_set(&p));
        assert(hakios_faceid_is_enrolled(&p));
        assert(hakios_faceid_is_unlock_enabled(&p));
        /* Clean up */
        assert(hakios_passcode_set_or_change(&p, "258963", NULL, 2000u, NULL) == HAKIOS_MKB_SUCCESS);
        assert(hakios_faceid_clear(&p));
        assert(!hakios_passcode_is_set(&p));
        assert(!hakios_faceid_is_enrolled(&p));
    }
}

int
main(int argc, char **argv)
{
    const char *tmp = (argc > 1 && argv[1][0] != '\0') ? argv[1] : "/tmp/test_r959_auth_core";
    test_crypto_vectors();
    test_passcode_classify();
    test_passcode_lifecycle_and_safety(tmp);
    printf("PASS: test_r959_auth_core (crypto+vault+0plaintext+grace+escape+tamper)\n");
    return 0;
}
