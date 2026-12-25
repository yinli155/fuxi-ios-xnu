// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_auth_core.h — r959 Persistent Passcode (PBKDF2-HMAC-SHA256) +
 * Volatile Cross-Process LockState + FaceID Template Vault (Pure C11,
 * shared bit-exact between iOS arm64 dylibs/probe and Host O2+ASan/UBSan tests).
 *
 * Absolute Safety Guarantees:
 *   1) ZERO plaintext passcode stored anywhere on disk or logs.
 *   2) ZERO real SEP disk encryption, ZERO wipe (should_wipe == 0 always),
 *      ZERO permanent lockout (permanently_blocked == 0, backoff == 0 always).
 *   3) Dual emergency escape hatches:
 *        - Passcode: env HAKIOS_R959_NO_PASSCODE=1 OR <PasscodeDir>/DISABLE
 *        - FaceID:   env HAKIOS_R959_NO_FACEID=1   OR <FaceIDDir>/DISABLE
 *   4) Atomic file writes (tmp -> fsync -> rename) under containermanagerd-immune
 *      /private/var/mobile/Library/HakiosPersist/{Passcode,FaceID}.
 */
#ifndef HAKIOS_AUTH_CORE_H
#define HAKIOS_AUTH_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAKIOS_AUTH_NO_PASSCODE_ENV "HAKIOS_R959_NO_PASSCODE"
#define HAKIOS_AUTH_NO_FACEID_ENV   "HAKIOS_R959_NO_FACEID"

#define HAKIOS_AUTH_PERSIST_ROOT    "/private/var/mobile/Library/HakiosPersist"
#define HAKIOS_AUTH_PASSCODE_DIR    "/private/var/mobile/Library/HakiosPersist/Passcode"
#define HAKIOS_AUTH_PASSCODE_VAULT  "/private/var/mobile/Library/HakiosPersist/Passcode/vault.bin"
#define HAKIOS_AUTH_PASSCODE_DISABLE "/private/var/mobile/Library/HakiosPersist/Passcode/DISABLE"

#define HAKIOS_AUTH_FACEID_DIR      "/private/var/mobile/Library/HakiosPersist/FaceID"
#define HAKIOS_AUTH_FACEID_VAULT    "/private/var/mobile/Library/HakiosPersist/FaceID/templates.bin"
#define HAKIOS_AUTH_FACEID_DISABLE  "/private/var/mobile/Library/HakiosPersist/FaceID/DISABLE"

#define HAKIOS_AUTH_LOCKSTATE_PATH  "/tmp/.hakios_r959_lockstate"

#define HAKIOS_AUTH_NOTIFY_CHANGED  "com.hakios.r959.auth_changed"
#define HAKIOS_AUTH_NOTIFY_LOCK     "com.apple.mobile.keybagd.lock_status"
#define HAKIOS_AUTH_NOTIFY_PASSCODE "com.apple.mobile.keybagd.passcode_status"
#define HAKIOS_AUTH_NOTIFY_FIRST_UL "com.apple.mobile.keybagd.first_unlock"
#define HAKIOS_AUTH_NOTIFY_MC_PC    "com.apple.managedconfiguration.passcodechanged"

/* MobileKeyBag exact constants verified against iOS 16.5 (20F66) DSC */
#define HAKIOS_MKB_STATE_UNLOCKED   0
#define HAKIOS_MKB_STATE_LOCKED     1
#define HAKIOS_MKB_STATE_LOCKING    2
#define HAKIOS_MKB_STATE_DISABLED   3

#define HAKIOS_MKB_SUCCESS          0
#define HAKIOS_MKB_ERR_GENERAL      (-1)
#define HAKIOS_MKB_ERR_LOCKED       (-2)
#define HAKIOS_MKB_ERR_BAD_PASSCODE (-3)

/* ManagedConfiguration unlock screen types verified at 0x19efc5ebc */
#define HAKIOS_MC_SCREEN_SIMPLE     0  /* 4-digit (simple=0) or 6-digit (simple=1) */
#define HAKIOS_MC_SCREEN_NUMERIC    1  /* custom numeric (simple=-1) */
#define HAKIOS_MC_SCREEN_ALPHANUM   2  /* custom alphanumeric (simple=-1) */

#define HAKIOS_MC_SIMPLE_4DIGIT     0
#define HAKIOS_MC_SIMPLE_6DIGIT     1
#define HAKIOS_MC_SIMPLE_NONE       (-1)

#define HAKIOS_PASSCODE_MIN_LEN     4u
#define HAKIOS_PASSCODE_MAX_LEN     64u
#define HAKIOS_PBKDF2_DEFAULT_ITER  100000u
#define HAKIOS_PBKDF2_MIN_ITER      1000u
#define HAKIOS_PBKDF2_MAX_ITER      500000u

#define HAKIOS_FACE_DESC_DIM        256u
#define HAKIOS_FACE_GEOM_DIM        16u
#define HAKIOS_FACE_MAX_TEMPLATES   6u

struct hakios_auth_paths {
    char passcode_dir[512];
    char passcode_vault[512];
    char passcode_disable[512];
    char faceid_dir[512];
    char faceid_vault[512];
    char faceid_disable[512];
    char lockstate_path[512];
};

struct hakios_passcode_vault {
    uint8_t  magic[8];          /* "HKPC0001" */
    uint32_t version;           /* 1 */
    uint32_t flags;             /* reserved, 0 */
    int32_t  screen_type;       /* 0=simple, 1=numeric, 2=alphanum */
    int32_t  simple_type;       /* 0=4digit, 1=6digit, -1=none */
    uint32_t grace_period_sec;  /* 0=immediately, 60, 300, 900, 3600, 14400 */
    uint32_t iterations;        /* PBKDF2-HMAC-SHA256 iterations */
    uint8_t  salt[32];          /* CSPRNG salt */
    uint8_t  dk[32];            /* PBKDF2-HMAC-SHA256 derived key */
    uint8_t  mac[32];           /* SHA-256 over all preceding bytes */
};

struct hakios_lockstate {
    uint8_t  magic[8];          /* "HKLS0001" */
    uint32_t version;           /* 1 */
    uint32_t locked;            /* 0=unlocked, 1=locked */
    uint32_t failed_attempts;   /* counter only; never causes wipe or permanent lock */
    uint32_t reserved;
    uint64_t lock_started_ms;   /* monotonic ms when lock requested (for grace period) */
    uint64_t seq;               /* monotonic sequence counter */
};

struct hakios_face_template {
    float desc[HAKIOS_FACE_DESC_DIM]; /* L2-normalized 256-dim HOG+LBP descriptor */
    float geom[HAKIOS_FACE_GEOM_DIM]; /* 16-dim landmark geometric ratios */
    uint8_t has_geom;
    uint8_t pad[3];
    float quality_score;
};

struct hakios_faceid_vault {
    uint8_t  magic[8];          /* "HKFD0001" */
    uint32_t version;           /* 1 */
    uint32_t unlock_enabled;    /* 1=enabled for phone unlock, 0=disabled */
    uint32_t template_count;    /* 0..HAKIOS_FACE_MAX_TEMPLATES */
    uint32_t flags;             /* bit 0: 2D RGB visual mode disclosed */
    uint8_t  uuid[16];          /* enrolled identity UUID */
    struct hakios_face_template templates[HAKIOS_FACE_MAX_TEMPLATES];
    uint8_t  mac[32];           /* SHA-256 integrity tag over all preceding bytes */
};

/* --- Pure C11 Crypto Primitives (SHA-256, HMAC-SHA256, PBKDF2-HMAC-SHA256) --- */
void hakios_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void hakios_hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out[32]);
bool hakios_pbkdf2_hmac_sha256(const uint8_t *password, size_t password_len,
                               const uint8_t *salt, size_t salt_len,
                               uint32_t iterations,
                               uint8_t *out_dk, size_t dk_len);
bool hakios_ct_memeq(const uint8_t *a, const uint8_t *b, size_t len);
void hakios_secure_zero(void *ptr, size_t len);

/* --- Path & Escape Hatch Helpers --- */
void hakios_auth_paths_init(struct hakios_auth_paths *p, const char *root_prefix);
bool hakios_auth_passcode_escaped(const struct hakios_auth_paths *p);
bool hakios_auth_faceid_escaped(const struct hakios_auth_paths *p);
bool hakios_auth_ensure_dirs(const struct hakios_auth_paths *p, bool do_chown);

/* --- Passcode Classification & Vault Operations --- */
bool hakios_passcode_classify(const char *passcode, size_t len,
                              int32_t *out_screen_type, int32_t *out_simple_type);
bool hakios_passcode_vault_load(const struct hakios_auth_paths *p,
                                struct hakios_passcode_vault *out);
bool hakios_passcode_is_set(const struct hakios_auth_paths *p);
int  hakios_passcode_set_or_change(const struct hakios_auth_paths *p,
                                   const char *old_passcode,
                                   const char *new_passcode,
                                   uint32_t iterations,
                                   const uint8_t *fixed_salt_or_null);
int  hakios_passcode_verify(const struct hakios_auth_paths *p,
                            const char *passcode, size_t len);
bool hakios_passcode_force_clear(const struct hakios_auth_paths *p);
bool hakios_passcode_get_screen_type(const struct hakios_auth_paths *p,
                                     int32_t *out_screen_type,
                                     int32_t *out_simple_type);
uint32_t hakios_passcode_get_grace_period(const struct hakios_auth_paths *p);
bool hakios_passcode_set_grace_period(const struct hakios_auth_paths *p,
                                      uint32_t grace_sec);

/* --- Cross-Process Volatile Lock State Operations --- */
uint64_t hakios_auth_monotonic_ms(void);
bool hakios_lockstate_load(const struct hakios_auth_paths *p,
                           struct hakios_lockstate *out);
bool hakios_lockstate_save(const struct hakios_auth_paths *p,
                           const struct hakios_lockstate *st);
int  hakios_auth_get_mkb_lock_state(const struct hakios_auth_paths *p,
                                    uint64_t now_ms,
                                    uint32_t *out_failed_attempts);
bool hakios_auth_request_lock(const struct hakios_auth_paths *p,
                              bool skip_grace_period,
                              uint64_t now_ms);
int  hakios_auth_unlock_with_passcode(const struct hakios_auth_paths *p,
                                      const char *passcode, size_t len);
bool hakios_auth_unlock_via_biometric(const struct hakios_auth_paths *p);
bool hakios_auth_init_boot_lockstate(const struct hakios_auth_paths *p,
                                     uint64_t now_ms);

/* --- FaceID Persistent Template Vault Operations --- */
bool hakios_faceid_vault_load(const struct hakios_auth_paths *p,
                              struct hakios_faceid_vault *out);
bool hakios_faceid_vault_save(const struct hakios_auth_paths *p,
                              struct hakios_faceid_vault *v);
bool hakios_faceid_is_enrolled(const struct hakios_auth_paths *p);
bool hakios_faceid_is_unlock_enabled(const struct hakios_auth_paths *p);
bool hakios_faceid_set_unlock_enabled(const struct hakios_auth_paths *p, bool enabled);
bool hakios_faceid_clear(const struct hakios_auth_paths *p);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_AUTH_CORE_H */
