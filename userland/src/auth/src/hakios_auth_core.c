// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_auth_core.c — r959 Pure C11 Cryptographic Passcode Vault,
 * Cross-Process LockState & FaceID Template Vault.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "hakios_auth_core.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ========================================================================= */
/* 1. Pure C11 FIPS 180-4 SHA-256 + RFC 2104 HMAC-SHA256 + PBKDF2-HMAC-SHA256 */
/* ========================================================================= */

struct sha256_ctx {
    uint32_t h[8];
    uint64_t total_len;
    uint8_t  buf[64];
    size_t   buf_len;
};

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t
rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void
sha256_compress(struct sha256_ctx *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u + 0u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (unsigned i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    uint32_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];

    for (unsigned i = 0; i < 64u; ++i) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

static void
sha256_init(struct sha256_ctx *ctx)
{
    ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
    ctx->total_len = 0u;
    ctx->buf_len = 0u;
}

static void
sha256_update(struct sha256_ctx *ctx, const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0u) {
        return;
    }
    ctx->total_len += (uint64_t)len;
    size_t off = 0u;
    if (ctx->buf_len > 0u) {
        size_t take = 64u - ctx->buf_len;
        if (take > len) {
            take = len;
        }
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        off += take;
        if (ctx->buf_len == 64u) {
            sha256_compress(ctx, ctx->buf);
            ctx->buf_len = 0u;
        }
    }
    while (off + 64u <= len) {
        sha256_compress(ctx, data + off);
        off += 64u;
    }
    if (off < len) {
        ctx->buf_len = len - off;
        memcpy(ctx->buf, data + off, ctx->buf_len);
    }
}

static void
sha256_final(struct sha256_ctx *ctx, uint8_t out[32])
{
    uint64_t bits = ctx->total_len * 8u;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        memset(ctx->buf + ctx->buf_len, 0, 64u - ctx->buf_len);
        sha256_compress(ctx, ctx->buf);
        ctx->buf_len = 0u;
    }
    memset(ctx->buf + ctx->buf_len, 0, 56u - ctx->buf_len);
    for (unsigned i = 0; i < 8u; ++i) {
        ctx->buf[56u + i] = (uint8_t)(bits >> (56u - 8u * i));
    }
    sha256_compress(ctx, ctx->buf);
    for (unsigned i = 0; i < 8u; ++i) {
        out[i * 4u + 0u] = (uint8_t)(ctx->h[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(ctx->h[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(ctx->h[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)(ctx->h[i]);
    }
}

void
hakios_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    struct sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
    hakios_secure_zero(&ctx, sizeof(ctx));
}

void
hakios_hmac_sha256(const uint8_t *key, size_t key_len,
                   const uint8_t *msg, size_t msg_len,
                   uint8_t out[32])
{
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key != NULL && key_len > 0u) {
        if (key_len > 64u) {
            hakios_sha256(key, key_len, k_pad);
        } else {
            memcpy(k_pad, key, key_len);
        }
    }

    uint8_t ipad[64], opad[64];
    for (unsigned i = 0; i < 64u; ++i) {
        ipad[i] = k_pad[i] ^ 0x36u;
        opad[i] = k_pad[i] ^ 0x5cu;
    }

    struct sha256_ctx inner;
    uint8_t inner_hash[32];
    sha256_init(&inner);
    sha256_update(&inner, ipad, 64u);
    sha256_update(&inner, msg, msg_len);
    sha256_final(&inner, inner_hash);

    struct sha256_ctx outer;
    sha256_init(&outer);
    sha256_update(&outer, opad, 64u);
    sha256_update(&outer, inner_hash, 32u);
    sha256_final(&outer, out);

    hakios_secure_zero(k_pad, sizeof(k_pad));
    hakios_secure_zero(ipad, sizeof(ipad));
    hakios_secure_zero(opad, sizeof(opad));
    hakios_secure_zero(inner_hash, sizeof(inner_hash));
    hakios_secure_zero(&inner, sizeof(inner));
    hakios_secure_zero(&outer, sizeof(outer));
}

bool
hakios_pbkdf2_hmac_sha256(const uint8_t *password, size_t password_len,
                          const uint8_t *salt, size_t salt_len,
                          uint32_t iterations,
                          uint8_t *out_dk, size_t dk_len)
{
    if (password == NULL || salt == NULL || out_dk == NULL ||
        dk_len == 0u || iterations == 0u || salt_len > 128u) {
        return false;
    }
    /* Pre-hash ipad/opad key state once so 100k iterations run in ~15ms on SM8550 */
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (password_len > 64u) {
        hakios_sha256(password, password_len, k_pad);
    } else if (password_len > 0u) {
        memcpy(k_pad, password, password_len);
    }
    uint8_t ipad[64], opad[64];
    for (unsigned i = 0; i < 64u; ++i) {
        ipad[i] = k_pad[i] ^ 0x36u;
        opad[i] = k_pad[i] ^ 0x5cu;
    }
    struct sha256_ctx ipad_base, opad_base;
    sha256_init(&ipad_base);
    sha256_update(&ipad_base, ipad, 64u);
    sha256_init(&opad_base);
    sha256_update(&opad_base, opad, 64u);

    uint8_t salt_block[128 + 4];
    memcpy(salt_block, salt, salt_len);

    size_t produced = 0u;
    uint32_t block_idx = 1u;
    while (produced < dk_len) {
        salt_block[salt_len + 0u] = (uint8_t)(block_idx >> 24);
        salt_block[salt_len + 1u] = (uint8_t)(block_idx >> 16);
        salt_block[salt_len + 2u] = (uint8_t)(block_idx >> 8);
        salt_block[salt_len + 3u] = (uint8_t)(block_idx);

        uint8_t u[32], t[32];
        struct sha256_ctx ictx = ipad_base;
        sha256_update(&ictx, salt_block, salt_len + 4u);
        sha256_final(&ictx, u);
        struct sha256_ctx octx = opad_base;
        sha256_update(&octx, u, 32u);
        sha256_final(&octx, u);
        memcpy(t, u, 32u);

        for (uint32_t iter = 1u; iter < iterations; ++iter) {
            ictx = ipad_base;
            sha256_update(&ictx, u, 32u);
            sha256_final(&ictx, u);
            octx = opad_base;
            sha256_update(&octx, u, 32u);
            sha256_final(&octx, u);
            for (unsigned j = 0; j < 32u; ++j) {
                t[j] ^= u[j];
            }
        }

        size_t take = dk_len - produced;
        if (take > 32u) {
            take = 32u;
        }
        memcpy(out_dk + produced, t, take);
        produced += take;
        ++block_idx;
        hakios_secure_zero(u, sizeof(u));
        hakios_secure_zero(t, sizeof(t));
    }

    hakios_secure_zero(k_pad, sizeof(k_pad));
    hakios_secure_zero(ipad, sizeof(ipad));
    hakios_secure_zero(opad, sizeof(opad));
    hakios_secure_zero(&ipad_base, sizeof(ipad_base));
    hakios_secure_zero(&opad_base, sizeof(opad_base));
    return true;
}

bool
hakios_ct_memeq(const uint8_t *a, const uint8_t *b, size_t len)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    volatile uint8_t diff = 0u;
    for (size_t i = 0u; i < len; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

void
hakios_secure_zero(void *ptr, size_t len)
{
    if (ptr == NULL || len == 0u) {
        return;
    }
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    for (size_t i = 0u; i < len; ++i) {
        p[i] = 0u;
    }
}

static bool
fill_random_bytes(uint8_t *buf, size_t len)
{
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return false;
    }
    size_t got = 0u;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        got += (size_t)n;
    }
    close(fd);
    return true;
}

/* ========================================================================= */
/* 2. Paths, Escape Hatches & Atomic Persistence                             */
/* ========================================================================= */

static bool
env_is_one(const char *name)
{
    const char *v = getenv(name);
    return v != NULL && v[0] == '1' && v[1] == '\0';
}

void
hakios_auth_paths_init(struct hakios_auth_paths *p, const char *root_prefix)
{
    if (p == NULL) {
        return;
    }
    const char *pfx = (root_prefix != NULL && root_prefix[0] != '\0') ? root_prefix : "";
    (void)snprintf(p->passcode_dir, sizeof(p->passcode_dir), "%s%s", pfx, HAKIOS_AUTH_PASSCODE_DIR);
    (void)snprintf(p->passcode_vault, sizeof(p->passcode_vault), "%s%s", pfx, HAKIOS_AUTH_PASSCODE_VAULT);
    (void)snprintf(p->passcode_disable, sizeof(p->passcode_disable), "%s%s", pfx, HAKIOS_AUTH_PASSCODE_DISABLE);
    (void)snprintf(p->faceid_dir, sizeof(p->faceid_dir), "%s%s", pfx, HAKIOS_AUTH_FACEID_DIR);
    (void)snprintf(p->faceid_vault, sizeof(p->faceid_vault), "%s%s", pfx, HAKIOS_AUTH_FACEID_VAULT);
    (void)snprintf(p->faceid_disable, sizeof(p->faceid_disable), "%s%s", pfx, HAKIOS_AUTH_FACEID_DISABLE);
    (void)snprintf(p->lockstate_path, sizeof(p->lockstate_path), "%s%s", pfx, HAKIOS_AUTH_LOCKSTATE_PATH);
}

bool
hakios_auth_passcode_escaped(const struct hakios_auth_paths *p)
{
    if (env_is_one(HAKIOS_AUTH_NO_PASSCODE_ENV)) {
        return true;
    }
    if (p != NULL && p->passcode_disable[0] != '\0' && access(p->passcode_disable, F_OK) == 0) {
        return true;
    }
    return false;
}

bool
hakios_auth_faceid_escaped(const struct hakios_auth_paths *p)
{
    if (env_is_one(HAKIOS_AUTH_NO_FACEID_ENV)) {
        return true;
    }
    if (p != NULL && p->faceid_disable[0] != '\0' && access(p->faceid_disable, F_OK) == 0) {
        return true;
    }
    return false;
}

static bool
mkdir_p(const char *path, mode_t mode)
{
    if (path == NULL || path[0] != '/') {
        return false;
    }
    char buf[PATH_MAX];
    int n = snprintf(buf, sizeof(buf), "%s", path);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return false;
    }
    for (char *q = buf + 1; *q != '\0'; ++q) {
        if (*q == '/') {
            *q = '\0';
            if (buf[0] != '\0' && strcmp(buf, "/") != 0) {
                if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                    *q = '/';
                    return false;
                }
            }
            *q = '/';
        }
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST) {
        return false;
    }
    struct stat st;
    return lstat(buf, &st) == 0 && S_ISDIR(st.st_mode);
}

bool
hakios_auth_ensure_dirs(const struct hakios_auth_paths *p, bool do_chown)
{
    if (p == NULL) {
        return false;
    }
    bool ok1 = mkdir_p(p->passcode_dir, 0755);
    bool ok2 = mkdir_p(p->faceid_dir, 0755);
    /* Ensure parent of lockstate_path exists (for host temp dirs) */
    char tmp_parent[512];
    (void)snprintf(tmp_parent, sizeof(tmp_parent), "%s", p->lockstate_path);
    char *slash = strrchr(tmp_parent, '/');
    if (slash != NULL && slash != tmp_parent) {
        *slash = '\0';
        (void)mkdir_p(tmp_parent, 0755);
    }
    if (do_chown) {
        /* Also ensure parent HakiosPersist directory is owned by mobile (501:501) */
        char persist_parent[512];
        (void)snprintf(persist_parent, sizeof(persist_parent), "%s", p->passcode_dir);
        char *pslash = strrchr(persist_parent, '/');
        if (pslash != NULL && pslash != persist_parent) {
            *pslash = '\0';
            (void)chown(persist_parent, (uid_t)501, (gid_t)501);
        }
        if (ok1) (void)chown(p->passcode_dir, (uid_t)501, (gid_t)501);
        if (ok2) (void)chown(p->faceid_dir, (uid_t)501, (gid_t)501);
    }
    return ok1 && ok2;
}

static bool
atomic_write_file_ex(const char *dst_path, const void *data, size_t len,
                     mode_t mode, bool chown_mobile_if_root)
{
    if (dst_path == NULL || data == NULL || len == 0u) {
        return false;
    }
    char tmp_path[600];
    static unsigned s_tmp_seq = 0u;
    unsigned seq = __atomic_fetch_add(&s_tmp_seq, 1u, __ATOMIC_RELAXED);
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%u",
                     dst_path, (int)getpid(), seq);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return false;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        return false;
    }
    const uint8_t *bytes = (const uint8_t *)data;
    size_t written = 0u;
    while (written < len) {
        ssize_t w = write(fd, bytes + written, len - written);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            (void)unlink(tmp_path);
            return false;
        }
        written += (size_t)w;
    }
    (void)fchmod(fd, mode);
    /* If running as root (uid 0), chown to mobile (501:501) BEFORE rename so
     * files placed in sticky /tmp (1777) or mobile's Persist dir can always be
     * renamed/unlinked later by SpringBoard and Preferences (uid 501). */
    if (chown_mobile_if_root && geteuid() == 0) {
        (void)fchown(fd, (uid_t)501, (gid_t)501);
    }
    (void)fsync(fd);
    close(fd);
    if (rename(tmp_path, dst_path) != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    return true;
}

static bool
atomic_write_file(const char *dst_path, const void *data, size_t len, mode_t mode)
{
    return atomic_write_file_ex(dst_path, data, len, mode, true);
}

static bool
overwrite_in_place_file(const char *dst_path, const void *data, size_t len)
{
    if (dst_path == NULL || data == NULL || len == 0u) {
        return false;
    }
    int fd = open(dst_path, O_WRONLY);
    if (fd < 0) {
        return false;
    }
    const uint8_t *bytes = (const uint8_t *)data;
    size_t written = 0u;
    while (written < len) {
        ssize_t w = write(fd, bytes + written, len - written);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        written += (size_t)w;
    }
    (void)fsync(fd);
    close(fd);
    return true;
}

static bool
read_exact_file(const char *path, void *out, size_t expected_len)
{
    if (path == NULL || out == NULL || expected_len == 0u) {
        return false;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != expected_len) {
        close(fd);
        return false;
    }
    uint8_t *dst = (uint8_t *)out;
    size_t got = 0u;
    while (got < expected_len) {
        ssize_t r = read(fd, dst + got, expected_len - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        got += (size_t)r;
    }
    close(fd);
    return true;
}

/* ========================================================================= */
/* 3. Passcode Classification, Vault & Verification                          */
/* ========================================================================= */

static const uint8_t kPasscodeMagic[8] = { 'H', 'K', 'P', 'C', '0', '0', '0', '1' };
static const uint8_t kLockMagic[8]     = { 'H', 'K', 'L', 'S', '0', '0', '0', '1' };
static const uint8_t kFaceMagic[8]     = { 'H', 'K', 'F', 'D', '0', '0', '0', '1' };

bool
hakios_passcode_classify(const char *passcode, size_t len,
                         int32_t *out_screen_type, int32_t *out_simple_type)
{
    if (passcode == NULL || len < HAKIOS_PASSCODE_MIN_LEN || len > HAKIOS_PASSCODE_MAX_LEN) {
        return false;
    }
    bool all_digits = true;
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)passcode[i];
        if (c < '0' || c > '9') {
            all_digits = false;
            break;
        }
    }
    int32_t st = HAKIOS_MC_SCREEN_ALPHANUM;
    int32_t sm = HAKIOS_MC_SIMPLE_NONE;
    if (all_digits) {
        if (len == 4u) {
            st = HAKIOS_MC_SCREEN_SIMPLE;
            sm = HAKIOS_MC_SIMPLE_4DIGIT;
        } else if (len == 6u) {
            st = HAKIOS_MC_SCREEN_SIMPLE;
            sm = HAKIOS_MC_SIMPLE_6DIGIT;
        } else {
            st = HAKIOS_MC_SCREEN_NUMERIC;
            sm = HAKIOS_MC_SIMPLE_NONE;
        }
    }
    if (out_screen_type != NULL) *out_screen_type = st;
    if (out_simple_type != NULL) *out_simple_type = sm;
    return true;
}

static void
compute_passcode_vault_mac(const struct hakios_passcode_vault *v, uint8_t out[32])
{
    hakios_sha256((const uint8_t *)v, offsetof(struct hakios_passcode_vault, mac), out);
}

bool
hakios_passcode_vault_load(const struct hakios_auth_paths *p,
                           struct hakios_passcode_vault *out)
{
    if (p == NULL || out == NULL || hakios_auth_passcode_escaped(p)) {
        return false;
    }
    struct hakios_passcode_vault v;
    memset(&v, 0, sizeof(v));
    if (!read_exact_file(p->passcode_vault, &v, sizeof(v))) {
        return false;
    }
    if (memcmp(v.magic, kPasscodeMagic, 8u) != 0 || v.version != 1u) {
        hakios_secure_zero(&v, sizeof(v));
        return false;
    }
    if (v.iterations < HAKIOS_PBKDF2_MIN_ITER || v.iterations > HAKIOS_PBKDF2_MAX_ITER) {
        hakios_secure_zero(&v, sizeof(v));
        return false;
    }
    uint8_t expect_mac[32];
    compute_passcode_vault_mac(&v, expect_mac);
    bool ok = hakios_ct_memeq(v.mac, expect_mac, 32u);
    hakios_secure_zero(expect_mac, sizeof(expect_mac));
    if (!ok) {
        hakios_secure_zero(&v, sizeof(v));
        return false;
    }
    *out = v;
    hakios_secure_zero(&v, sizeof(v));
    return true;
}

bool
hakios_passcode_is_set(const struct hakios_auth_paths *p)
{
    struct hakios_passcode_vault v;
    bool ok = hakios_passcode_vault_load(p, &v);
    hakios_secure_zero(&v, sizeof(v));
    return ok;
}

int
hakios_passcode_verify(const struct hakios_auth_paths *p,
                       const char *passcode, size_t len)
{
    if (p == NULL) {
        return HAKIOS_MKB_ERR_GENERAL;
    }
    if (hakios_auth_passcode_escaped(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        /* No passcode set */
        return HAKIOS_MKB_SUCCESS;
    }
    if (passcode == NULL || len == 0u || len > HAKIOS_PASSCODE_MAX_LEN) {
        hakios_secure_zero(&v, sizeof(v));
        return HAKIOS_MKB_ERR_BAD_PASSCODE;
    }
    uint8_t cand_dk[32];
    bool derived = hakios_pbkdf2_hmac_sha256((const uint8_t *)passcode, len,
                                             v.salt, sizeof(v.salt),
                                             v.iterations, cand_dk, sizeof(cand_dk));
    bool match = derived && hakios_ct_memeq(cand_dk, v.dk, sizeof(cand_dk));
    hakios_secure_zero(cand_dk, sizeof(cand_dk));
    hakios_secure_zero(&v, sizeof(v));
    return match ? HAKIOS_MKB_SUCCESS : HAKIOS_MKB_ERR_BAD_PASSCODE;
}

int
hakios_passcode_set_or_change(const struct hakios_auth_paths *p,
                              const char *old_passcode,
                              const char *new_passcode,
                              uint32_t iterations,
                              const uint8_t *fixed_salt_or_null)
{
    if (p == NULL) {
        return HAKIOS_MKB_ERR_GENERAL;
    }
    if (hakios_auth_passcode_escaped(p)) {
        return HAKIOS_MKB_ERR_GENERAL;
    }

    struct hakios_passcode_vault existing;
    bool had_existing = hakios_passcode_vault_load(p, &existing);
    uint32_t keep_grace = had_existing ? existing.grace_period_sec : 0u;
    hakios_secure_zero(&existing, sizeof(existing));

    /* If an existing passcode is set, old_passcode MUST match! */
    if (had_existing) {
        if (old_passcode == NULL || old_passcode[0] == '\0') {
            return HAKIOS_MKB_ERR_BAD_PASSCODE;
        }
        int vrc = hakios_passcode_verify(p, old_passcode, strlen(old_passcode));
        if (vrc != HAKIOS_MKB_SUCCESS) {
            return HAKIOS_MKB_ERR_BAD_PASSCODE;
        }
    }

    /* Turning passcode OFF (new_passcode == NULL or empty) */
    if (new_passcode == NULL || new_passcode[0] == '\0') {
        (void)unlink(p->passcode_vault);
        if (unlink(p->lockstate_path) != 0 && errno != ENOENT) {
            struct hakios_lockstate cleared;
            memset(&cleared, 0, sizeof(cleared));
            memcpy(cleared.magic, kLockMagic, 8u);
            cleared.version = 1u;
            cleared.locked = 0u;
            (void)hakios_lockstate_save(p, &cleared);
        }
        /* Disable FaceID phone unlock when passcode is removed (matches iOS policy) */
        (void)hakios_faceid_set_unlock_enabled(p, false);
        return HAKIOS_MKB_SUCCESS;
    }

    size_t new_len = strlen(new_passcode);
    int32_t screen_type = 0, simple_type = 0;
    if (!hakios_passcode_classify(new_passcode, new_len, &screen_type, &simple_type)) {
        return HAKIOS_MKB_ERR_GENERAL;
    }

    uint32_t iters = iterations;
    if (iters == 0u) {
        iters = HAKIOS_PBKDF2_DEFAULT_ITER;
    }
    if (iters < HAKIOS_PBKDF2_MIN_ITER || iters > HAKIOS_PBKDF2_MAX_ITER) {
        return HAKIOS_MKB_ERR_GENERAL;
    }

    (void)hakios_auth_ensure_dirs(p, (geteuid() == 0));

    struct hakios_passcode_vault nv;
    memset(&nv, 0, sizeof(nv));
    memcpy(nv.magic, kPasscodeMagic, 8u);
    nv.version = 1u;
    nv.flags = 0u;
    nv.screen_type = screen_type;
    nv.simple_type = simple_type;
    nv.grace_period_sec = keep_grace;
    nv.iterations = iters;
    if (fixed_salt_or_null != NULL) {
        memcpy(nv.salt, fixed_salt_or_null, sizeof(nv.salt));
    } else if (!fill_random_bytes(nv.salt, sizeof(nv.salt))) {
        hakios_secure_zero(&nv, sizeof(nv));
        return HAKIOS_MKB_ERR_GENERAL;
    }
    if (!hakios_pbkdf2_hmac_sha256((const uint8_t *)new_passcode, new_len,
                                   nv.salt, sizeof(nv.salt),
                                   nv.iterations, nv.dk, sizeof(nv.dk))) {
        hakios_secure_zero(&nv, sizeof(nv));
        return HAKIOS_MKB_ERR_GENERAL;
    }
    compute_passcode_vault_mac(&nv, nv.mac);

    bool wrote = atomic_write_file(p->passcode_vault, &nv, sizeof(nv), 0600);
    hakios_secure_zero(&nv, sizeof(nv));
    if (!wrote) {
        return HAKIOS_MKB_ERR_GENERAL;
    }
    if (geteuid() == 0) {
        (void)chown(p->passcode_vault, (uid_t)501, (gid_t)501);
    }

    /* User just set/changed passcode while unlocked in Settings -> remain unlocked */
    struct hakios_lockstate st;
    memset(&st, 0, sizeof(st));
    memcpy(st.magic, kLockMagic, 8u);
    st.version = 1u;
    st.locked = 0u;
    st.failed_attempts = 0u;
    st.lock_started_ms = 0u;
    st.seq = 1u;
    (void)hakios_lockstate_save(p, &st);
    return HAKIOS_MKB_SUCCESS;
}

bool
hakios_passcode_force_clear(const struct hakios_auth_paths *p)
{
    if (p == NULL) {
        return false;
    }
    int r1 = unlink(p->passcode_vault);
    int r2 = unlink(p->lockstate_path);
    if (r2 != 0 && errno != ENOENT) {
        struct hakios_lockstate cleared;
        memset(&cleared, 0, sizeof(cleared));
        memcpy(cleared.magic, kLockMagic, 8u);
        cleared.version = 1u;
        cleared.locked = 0u;
        if (hakios_lockstate_save(p, &cleared)) {
            r2 = 0;
        }
    }
    (void)hakios_faceid_set_unlock_enabled(p, false);
    return (r1 == 0 || errno == ENOENT) && (r2 == 0 || errno == ENOENT);
}

bool
hakios_passcode_get_screen_type(const struct hakios_auth_paths *p,
                                int32_t *out_screen_type,
                                int32_t *out_simple_type)
{
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        if (out_screen_type != NULL) *out_screen_type = HAKIOS_MC_SCREEN_SIMPLE;
        if (out_simple_type != NULL) *out_simple_type = HAKIOS_MC_SIMPLE_6DIGIT;
        return false;
    }
    if (out_screen_type != NULL) *out_screen_type = v.screen_type;
    if (out_simple_type != NULL) *out_simple_type = v.simple_type;
    hakios_secure_zero(&v, sizeof(v));
    return true;
}

uint32_t
hakios_passcode_get_grace_period(const struct hakios_auth_paths *p)
{
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        return 0u;
    }
    uint32_t g = v.grace_period_sec;
    hakios_secure_zero(&v, sizeof(v));
    return g;
}

bool
hakios_passcode_set_grace_period(const struct hakios_auth_paths *p,
                                 uint32_t grace_sec)
{
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        return false;
    }
    if (grace_sec > 14400u) {
        grace_sec = 14400u;
    }
    v.grace_period_sec = grace_sec;
    compute_passcode_vault_mac(&v, v.mac);
    bool ok = atomic_write_file(p->passcode_vault, &v, sizeof(v), 0600);
    hakios_secure_zero(&v, sizeof(v));
    if (ok && geteuid() == 0) {
        (void)chown(p->passcode_vault, (uid_t)501, (gid_t)501);
    }
    return ok;
}

/* ========================================================================= */
/* 4. Cross-Process Volatile Lock State                                      */
/* ========================================================================= */

uint64_t
hakios_auth_monotonic_ms(void)
{
    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
#ifdef CLOCK_MONOTONIC
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    }
#endif
    return (uint64_t)time(NULL) * 1000ULL;
}

bool
hakios_lockstate_load(const struct hakios_auth_paths *p,
                      struct hakios_lockstate *out)
{
    if (p == NULL || out == NULL) {
        return false;
    }
    struct hakios_lockstate st;
    if (!read_exact_file(p->lockstate_path, &st, sizeof(st))) {
        return false;
    }
    if (memcmp(st.magic, kLockMagic, 8u) != 0 || st.version != 1u) {
        return false;
    }
    *out = st;
    return true;
}

bool
hakios_lockstate_save(const struct hakios_auth_paths *p,
                      const struct hakios_lockstate *st)
{
    if (p == NULL || st == NULL) {
        return false;
    }
    /* 0666 + fchown(501,501) when root so SpringBoard(501), Preferences(501),
     * profiled(501), nehelper(0) all read/write/rename cleanly even in sticky /tmp. */
    if (atomic_write_file_ex(p->lockstate_path, st, sizeof(*st), 0666, true)) {
        return true;
    }
    /* Fallback for any pre-existing root-owned file in sticky /tmp: in-place write */
    return overwrite_in_place_file(p->lockstate_path, st, sizeof(*st));
}

int
hakios_auth_get_mkb_lock_state(const struct hakios_auth_paths *p,
                               uint64_t now_ms,
                               uint32_t *out_failed_attempts)
{
    if (out_failed_attempts != NULL) {
        *out_failed_attempts = 0u;
    }
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        return HAKIOS_MKB_STATE_DISABLED;
    }
    uint32_t grace_sec = v.grace_period_sec;
    hakios_secure_zero(&v, sizeof(v));

    struct hakios_lockstate st;
    if (!hakios_lockstate_load(p, &st)) {
        /* Passcode exists, no volatile state yet (fresh boot) -> LOCKED */
        return HAKIOS_MKB_STATE_LOCKED;
    }
    if (out_failed_attempts != NULL) {
        *out_failed_attempts = st.failed_attempts;
    }
    if (st.locked != 0u) {
        return HAKIOS_MKB_STATE_LOCKED;
    }
    if (st.lock_started_ms != 0u && grace_sec > 0u) {
        uint64_t grace_ms = (uint64_t)grace_sec * 1000ULL;
        if (now_ms >= st.lock_started_ms && (now_ms - st.lock_started_ms) >= grace_ms) {
            st.locked = 1u;
            st.seq += 1u;
            (void)hakios_lockstate_save(p, &st);
            return HAKIOS_MKB_STATE_LOCKED;
        }
    }
    return HAKIOS_MKB_STATE_UNLOCKED;
}

bool
hakios_auth_request_lock(const struct hakios_auth_paths *p,
                         bool skip_grace_period,
                         uint64_t now_ms)
{
    struct hakios_passcode_vault v;
    if (!hakios_passcode_vault_load(p, &v)) {
        return false;
    }
    uint32_t grace_sec = v.grace_period_sec;
    hakios_secure_zero(&v, sizeof(v));

    struct hakios_lockstate st;
    if (!hakios_lockstate_load(p, &st)) {
        memset(&st, 0, sizeof(st));
        memcpy(st.magic, kLockMagic, 8u);
        st.version = 1u;
    }
    if (skip_grace_period || grace_sec == 0u) {
        st.locked = 1u;
        st.lock_started_ms = now_ms;
    } else {
        st.locked = 0u;
        st.lock_started_ms = (now_ms != 0u) ? now_ms : 1u;
    }
    st.seq += 1u;
    return hakios_lockstate_save(p, &st);
}

int
hakios_auth_unlock_with_passcode(const struct hakios_auth_paths *p,
                                 const char *passcode, size_t len)
{
    if (p == NULL) {
        return HAKIOS_MKB_ERR_GENERAL;
    }
    if (!hakios_passcode_is_set(p)) {
        return HAKIOS_MKB_SUCCESS;
    }
    int vrc = hakios_passcode_verify(p, passcode, len);
    struct hakios_lockstate st;
    if (!hakios_lockstate_load(p, &st)) {
        memset(&st, 0, sizeof(st));
        memcpy(st.magic, kLockMagic, 8u);
        st.version = 1u;
        st.locked = 1u;
    }
    if (vrc == HAKIOS_MKB_SUCCESS) {
        st.locked = 0u;
        st.failed_attempts = 0u;
        st.lock_started_ms = 0u;
        st.seq += 1u;
        (void)hakios_lockstate_save(p, &st);
        return HAKIOS_MKB_SUCCESS;
    }
    /* Increment failed count for UI feedback; NEVER wipe or permanently block */
    if (st.failed_attempts < 1000000u) {
        st.failed_attempts += 1u;
    }
    st.locked = 1u;
    st.seq += 1u;
    (void)hakios_lockstate_save(p, &st);
    return HAKIOS_MKB_ERR_BAD_PASSCODE;
}

bool
hakios_auth_unlock_via_biometric(const struct hakios_auth_paths *p)
{
    if (p == NULL || !hakios_passcode_is_set(p)) {
        return false;
    }
    if (!hakios_faceid_is_enrolled(p) || !hakios_faceid_is_unlock_enabled(p)) {
        return false;
    }
    struct hakios_lockstate st;
    if (!hakios_lockstate_load(p, &st)) {
        memset(&st, 0, sizeof(st));
        memcpy(st.magic, kLockMagic, 8u);
        st.version = 1u;
    }
    st.locked = 0u;
    st.failed_attempts = 0u;
    st.lock_started_ms = 0u;
    st.seq += 1u;
    return hakios_lockstate_save(p, &st);
}

bool
hakios_auth_init_boot_lockstate(const struct hakios_auth_paths *p,
                                uint64_t now_ms)
{
    if (p == NULL || !hakios_passcode_is_set(p)) {
        return false;
    }
    struct hakios_lockstate st;
    memset(&st, 0, sizeof(st));
    memcpy(st.magic, kLockMagic, 8u);
    st.version = 1u;
    st.locked = 1u;
    st.failed_attempts = 0u;
    st.lock_started_ms = now_ms;
    st.seq = 1u;
    return hakios_lockstate_save(p, &st);
}

/* ========================================================================= */
/* 5. FaceID Template Vault                                                  */
/* ========================================================================= */

static void
compute_faceid_vault_mac(const struct hakios_faceid_vault *v, uint8_t out[32])
{
    hakios_sha256((const uint8_t *)v, offsetof(struct hakios_faceid_vault, mac), out);
}

bool
hakios_faceid_vault_load(const struct hakios_auth_paths *p,
                         struct hakios_faceid_vault *out)
{
    if (p == NULL || out == NULL || hakios_auth_faceid_escaped(p)) {
        return false;
    }
    struct hakios_faceid_vault v;
    memset(&v, 0, sizeof(v));
    if (!read_exact_file(p->faceid_vault, &v, sizeof(v))) {
        return false;
    }
    if (memcmp(v.magic, kFaceMagic, 8u) != 0 || v.version != 1u ||
        v.template_count == 0u || v.template_count > HAKIOS_FACE_MAX_TEMPLATES) {
        hakios_secure_zero(&v, sizeof(v));
        return false;
    }
    uint8_t expect_mac[32];
    compute_faceid_vault_mac(&v, expect_mac);
    bool ok = hakios_ct_memeq(v.mac, expect_mac, 32u);
    hakios_secure_zero(expect_mac, sizeof(expect_mac));
    if (!ok) {
        hakios_secure_zero(&v, sizeof(v));
        return false;
    }
    *out = v;
    hakios_secure_zero(&v, sizeof(v));
    return true;
}

bool
hakios_faceid_vault_save(const struct hakios_auth_paths *p,
                         struct hakios_faceid_vault *v)
{
    if (p == NULL || v == NULL || hakios_auth_faceid_escaped(p)) {
        return false;
    }
    if (v->template_count == 0u || v->template_count > HAKIOS_FACE_MAX_TEMPLATES) {
        return false;
    }
    (void)hakios_auth_ensure_dirs(p, (geteuid() == 0));
    memcpy(v->magic, kFaceMagic, 8u);
    v->version = 1u;
    v->flags |= 1u; /* bit 0: 2D RGB visual face recognition mode */
    /* Generate UUID if all zero */
    bool zero_uuid = true;
    for (unsigned i = 0; i < 16u; ++i) {
        if (v->uuid[i] != 0u) {
            zero_uuid = false;
            break;
        }
    }
    if (zero_uuid) {
        if (!fill_random_bytes(v->uuid, 16u)) {
            return false;
        }
        v->uuid[6] = (uint8_t)((v->uuid[6] & 0x0fu) | 0x40u);
        v->uuid[8] = (uint8_t)((v->uuid[8] & 0x3fu) | 0x80u);
    }
    compute_faceid_vault_mac(v, v->mac);
    bool ok = atomic_write_file(p->faceid_vault, v, sizeof(*v), 0600);
    if (ok && geteuid() == 0) {
        (void)chown(p->faceid_vault, (uid_t)501, (gid_t)501);
    }
    return ok;
}

bool
hakios_faceid_is_enrolled(const struct hakios_auth_paths *p)
{
    struct hakios_faceid_vault v;
    bool ok = hakios_faceid_vault_load(p, &v);
    hakios_secure_zero(&v, sizeof(v));
    return ok;
}

bool
hakios_faceid_is_unlock_enabled(const struct hakios_auth_paths *p)
{
    struct hakios_faceid_vault v;
    if (!hakios_faceid_vault_load(p, &v)) {
        return false;
    }
    bool en = (v.unlock_enabled != 0u);
    hakios_secure_zero(&v, sizeof(v));
    return en;
}

bool
hakios_faceid_set_unlock_enabled(const struct hakios_auth_paths *p, bool enabled)
{
    struct hakios_faceid_vault v;
    if (!hakios_faceid_vault_load(p, &v)) {
        return false;
    }
    v.unlock_enabled = enabled ? 1u : 0u;
    bool ok = hakios_faceid_vault_save(p, &v);
    hakios_secure_zero(&v, sizeof(v));
    return ok;
}

bool
hakios_faceid_clear(const struct hakios_auth_paths *p)
{
    if (p == NULL) {
        return false;
    }
    int r = unlink(p->faceid_vault);
    return (r == 0 || errno == ENOENT);
}
