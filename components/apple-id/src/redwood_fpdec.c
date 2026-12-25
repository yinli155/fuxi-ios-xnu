/*
 * redwood_fpdec.c -- NX789J on-device pure-C FairPlay cryptid=1 offline decryptor.
 *
 * Implements the exact FairPlay offline decryption algorithms verified against
 * EthanArbuckle/fairplay-decrypt (core.py) and DrWhax/unfairplay (supf.go,
 * pagekey.go, current_sinf.go, macos_sinf.go, decrypt.go):
 *   - Multi-format credential ingestion (16B raw, 32-hex, FPSENR2, FPSENR1/FPS26A4)
 *   - SINF atom parsing + dual-path work16 derivation & 5-atom plaintext validation
 *   - SUPF v3/v5 parsing + coexisting variant consistency + optional LC_CODE_SIGNATURE SHA-1 binding
 *   - Thin arm64/arm64e + FAT32/FAT64 Mach-O streaming 4 KB page decryption
 *   - Bundle traversal (SC_Info/Manifest.plist + recursive Frameworks/PlugIns)
 *   - Atomic tmp -> ldid entitlements-preserving resign -> rename (new inode)
 */
#if !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#endif

#include "redwood_fpdec.h"
#include "redwood_fpdec_cache.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) && !defined(RW_FPDEC_FORCE_PORTABLE_CRYPTO)
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#define RW_FPDEC_USE_COMMONCRYPTO 1
#else
#define RW_FPDEC_USE_COMMONCRYPTO 0
#endif

extern char **environ;

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ============================================================================
 * Utilities & Safe Endianness Readers/Writers
 * ============================================================================ */

void
rw_fpdec_secure_zero(void *ptr, size_t len)
{
	if (ptr == NULL || len == 0u) {
		return;
	}
	volatile uint8_t *p = (volatile uint8_t *)ptr;
	for (size_t i = 0u; i < len; i++) {
		p[i] = 0u;
	}
}

const char *
rw_fpdec_err_str(rw_fpdec_err_t err)
{
	switch (err) {
	case RW_FPDEC_OK: return "ok";
	case RW_FPDEC_ERR_INVALID_ARG: return "invalid_arg";
	case RW_FPDEC_ERR_IO: return "io_error";
	case RW_FPDEC_ERR_FORMAT: return "invalid_format";
	case RW_FPDEC_ERR_BOUNDS: return "bounds_error";
	case RW_FPDEC_ERR_CRYPTO: return "crypto_error";
	case RW_FPDEC_ERR_KEY_MISMATCH: return "key_mismatch";
	case RW_FPDEC_ERR_NOT_ARM64: return "not_arm64_macho";
	case RW_FPDEC_ERR_NO_ENCRYPTED: return "no_encrypted_slices";
	case RW_FPDEC_ERR_SUPF_MISMATCH: return "supf_mismatch";
	case RW_FPDEC_ERR_SIG_BINDING: return "sig_binding_mismatch";
	case RW_FPDEC_ERR_UNSAFE_PATH: return "unsafe_path";
	case RW_FPDEC_ERR_RESIGN: return "resign_failed";
	case RW_FPDEC_ERR_OOM: return "out_of_memory";
	default: return "unknown_error";
	}
}

const char *
rw_fpdec_cred_kind_str(rw_fpdec_cred_kind_t kind)
{
	switch (kind) {
	case RW_FPDEC_CRED_RAW16: return "raw16";
	case RW_FPDEC_CRED_HEX32: return "hex32";
	case RW_FPDEC_CRED_FPSENR1: return "fpsenr1";
	case RW_FPDEC_CRED_FPSENR2: return "fpsenr2";
	default: return "none";
	}
}

static inline uint16_t
rd_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t
rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t
rd_be64(const uint8_t *p)
{
	return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
wr_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void
wr_be64(uint8_t *p, uint64_t v)
{
	p[0] = (uint8_t)(v >> 56);
	p[1] = (uint8_t)(v >> 48);
	p[2] = (uint8_t)(v >> 40);
	p[3] = (uint8_t)(v >> 32);
	p[4] = (uint8_t)(v >> 24);
	p[5] = (uint8_t)(v >> 16);
	p[6] = (uint8_t)(v >> 8);
	p[7] = (uint8_t)(v & 0xffu);
}

static inline void
wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static int
hex_nibble(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
	return -1;
}

static bool
parse_hex_u32_exact8(const char *s, uint32_t *out)
{
	if (s == NULL || out == NULL) return false;
	uint32_t v = 0u;
	for (size_t i = 0u; i < 8u; i++) {
		int n = hex_nibble((unsigned char)s[i]);
		if (n < 0) return false;
		v = (v << 4) | (uint32_t)n;
	}
	*out = v;
	return true;
}

bool
rw_fpdec_parse_selector_str(const char *s, uint32_t *user_out, uint32_t *key_out)
{
	if (s == NULL || user_out == NULL || key_out == NULL) return false;
	if (strlen(s) != 17u || (s[8] != ':' && s[8] != '_' && s[8] != '-')) return false;
	uint32_t u = 0u, k = 0u;
	if (!parse_hex_u32_exact8(s, &u) || !parse_hex_u32_exact8(s + 9, &k)) {
		return false;
	}
	*user_out = u;
	*key_out = k;
	return true;
}

bool
rw_fpdec_relpath_safe(const char *rel)
{
	if (rel == NULL || rel[0] == '\0' || rel[0] == '/') return false;
	size_t i = 0u;
	size_t seg_start = 0u;
	for (;; i++) {
		unsigned char c = (unsigned char)rel[i];
		if (c == '\\') return false;
		if (c != '\0' && (c < 0x20u || c == 0x7fu)) return false;
		if (c == '/' || c == '\0') {
			size_t seg_len = i - seg_start;
			if (seg_len == 0u) return false;
			if (seg_len == 1u && rel[seg_start] == '.') return false;
			if (seg_len == 2u && rel[seg_start] == '.' && rel[seg_start + 1u] == '.') return false;
			if (c == '\0') break;
			seg_start = i + 1u;
		}
	}
	return i < PATH_MAX;
}

/* ============================================================================
 * Crypto Primitives: CommonCrypto on Apple, Clean-Room Portable C Elsewhere
 * ============================================================================ */

#if RW_FPDEC_USE_COMMONCRYPTO

typedef struct {
	CCCryptorRef ref;
} rw_fpdec_ecb_ctx_t;

static int
rw_fpdec_ecb_init(rw_fpdec_ecb_ctx_t *ctx, const uint8_t key[16])
{
	ctx->ref = NULL;
	CCCryptorStatus st = CCCryptorCreate(kCCEncrypt, kCCAlgorithmAES128,
	    kCCOptionECBMode, key, 16u, NULL, &ctx->ref);
	return (st == kCCSuccess && ctx->ref != NULL) ? 0 : -1;
}

static int
rw_fpdec_ecb_encrypt_ctx(const rw_fpdec_ecb_ctx_t *ctx, const uint8_t in[16], uint8_t out[16])
{
	size_t moved = 0u;
	CCCryptorStatus st = CCCryptorUpdate(ctx->ref, in, 16u, out, 16u, &moved);
	return (st == kCCSuccess && moved == 16u) ? 0 : -1;
}

static void
rw_fpdec_ecb_free(rw_fpdec_ecb_ctx_t *ctx)
{
	if (ctx != NULL && ctx->ref != NULL) {
		CCCryptorRelease(ctx->ref);
		ctx->ref = NULL;
	}
}

int
rw_fpdec_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	if (key == NULL || in == NULL || out == NULL) return -1;
	size_t moved = 0u;
	CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode,
	    key, 16u, NULL, in, 16u, out, 16u, &moved);
	return (st == kCCSuccess && moved == 16u) ? 0 : -1;
}

int
rw_fpdec_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len)
{
	if (key == NULL || iv == NULL || in == NULL || out == NULL ||
	    len == 0u || (len % 16u) != 0u) return -1;
	size_t moved = 0u;
	CCCryptorStatus st = CCCrypt(kCCDecrypt, kCCAlgorithmAES128, 0u,
	    key, 16u, iv, in, len, out, len, &moved);
	return (st == kCCSuccess && moved == len) ? 0 : -1;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
void
rw_fpdec_md5(const uint8_t *in, size_t len, uint8_t out[16])
{
	if (out == NULL || (in == NULL && len > 0u)) return;
	CC_MD5_CTX ctx;
	CC_MD5_Init(&ctx);
	size_t off = 0u;
	while (off < len) {
		size_t chunk = len - off;
		if (chunk > (size_t)0x40000000u) chunk = (size_t)0x40000000u;
		CC_MD5_Update(&ctx, in + off, (CC_LONG)chunk);
		off += chunk;
	}
	CC_MD5_Final(out, &ctx);
	rw_fpdec_secure_zero(&ctx, sizeof(ctx));
}

void
rw_fpdec_sha1(const uint8_t *in, size_t len, uint8_t out[20])
{
	if (out == NULL || (in == NULL && len > 0u)) return;
	CC_SHA1_CTX ctx;
	CC_SHA1_Init(&ctx);
	size_t off = 0u;
	while (off < len) {
		size_t chunk = len - off;
		if (chunk > (size_t)0x40000000u) chunk = (size_t)0x40000000u;
		CC_SHA1_Update(&ctx, in + off, (CC_LONG)chunk);
		off += chunk;
	}
	CC_SHA1_Final(out, &ctx);
	rw_fpdec_secure_zero(&ctx, sizeof(ctx));
}
#pragma clang diagnostic pop

#else /* Portable clean-room FIPS-197 AES-128 + RFC 1321 MD5 + RFC 3174 SHA-1 */

static const uint8_t k_aes_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t k_aes_rsbox[256] = {
	0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
	0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
	0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
	0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
	0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
	0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
	0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
	0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
	0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
	0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
	0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
	0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
	0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
	0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
	0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
	0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static const uint8_t k_aes_rcon[11] = {
	0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

typedef struct {
	uint8_t rk[176];
} rw_fpdec_ecb_ctx_t;

static inline uint8_t
aes_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ (((x >> 7) & 1u) * 0x1bu));
}

static inline uint8_t
aes_mul(uint8_t x, uint8_t y)
{
	uint8_t r = 0u;
	uint8_t a = x;
	uint8_t b = y;
	for (unsigned i = 0u; i < 8u; i++) {
		if (b & 1u) r ^= a;
		a = aes_xtime(a);
		b >>= 1;
	}
	return r;
}

static void
aes128_expand_key(const uint8_t key[16], uint8_t rk[176])
{
	memcpy(rk, key, 16u);
	for (unsigned i = 4u; i < 44u; i++) {
		uint8_t t[4];
		memcpy(t, rk + (i - 1u) * 4u, 4u);
		if ((i & 3u) == 0u) {
			uint8_t tmp = t[0];
			t[0] = k_aes_sbox[t[1]] ^ k_aes_rcon[i >> 2];
			t[1] = k_aes_sbox[t[2]];
			t[2] = k_aes_sbox[t[3]];
			t[3] = k_aes_sbox[tmp];
		}
		for (unsigned j = 0u; j < 4u; j++) {
			rk[i * 4u + j] = rk[(i - 4u) * 4u + j] ^ t[j];
		}
	}
}

static void
aes128_encrypt_block_rk(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	for (unsigned i = 0u; i < 16u; i++) s[i] = in[i] ^ rk[i];
	for (unsigned r = 1u; r <= 10u; r++) {
		uint8_t t[16];
		/* SubBytes + ShiftRows */
		t[0]  = k_aes_sbox[s[0]];  t[4]  = k_aes_sbox[s[4]];  t[8]  = k_aes_sbox[s[8]];  t[12] = k_aes_sbox[s[12]];
		t[1]  = k_aes_sbox[s[5]];  t[5]  = k_aes_sbox[s[9]];  t[9]  = k_aes_sbox[s[13]]; t[13] = k_aes_sbox[s[1]];
		t[2]  = k_aes_sbox[s[10]]; t[6]  = k_aes_sbox[s[14]]; t[10] = k_aes_sbox[s[2]];  t[14] = k_aes_sbox[s[6]];
		t[3]  = k_aes_sbox[s[15]]; t[7]  = k_aes_sbox[s[3]];  t[11] = k_aes_sbox[s[7]];  t[15] = k_aes_sbox[s[11]];
		if (r < 10u) {
			for (unsigned c = 0u; c < 4u; c++) {
				uint8_t *col = t + c * 4u;
				uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
				col[0] = a0 ^ xr ^ aes_xtime(a0 ^ a1);
				col[1] = a1 ^ xr ^ aes_xtime(a1 ^ a2);
				col[2] = a2 ^ xr ^ aes_xtime(a2 ^ a3);
				col[3] = a3 ^ xr ^ aes_xtime(a3 ^ a0);
			}
		}
		const uint8_t *rrk = rk + r * 16u;
		for (unsigned i = 0u; i < 16u; i++) s[i] = t[i] ^ rrk[i];
	}
	memcpy(out, s, 16u);
	rw_fpdec_secure_zero(s, sizeof(s));
}

static void
aes128_decrypt_block_rk(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16];
	for (unsigned i = 0u; i < 16u; i++) s[i] = in[i] ^ rk[160u + i];
	for (unsigned r = 9u; ; r--) {
		uint8_t t[16];
		/* InvShiftRows + InvSubBytes */
		t[0]  = k_aes_rsbox[s[0]];  t[4]  = k_aes_rsbox[s[4]];  t[8]  = k_aes_rsbox[s[8]];  t[12] = k_aes_rsbox[s[12]];
		t[1]  = k_aes_rsbox[s[13]]; t[5]  = k_aes_rsbox[s[1]];  t[9]  = k_aes_rsbox[s[5]];  t[13] = k_aes_rsbox[s[9]];
		t[2]  = k_aes_rsbox[s[10]]; t[6]  = k_aes_rsbox[s[14]]; t[10] = k_aes_rsbox[s[2]];  t[14] = k_aes_rsbox[s[6]];
		t[3]  = k_aes_rsbox[s[7]];  t[7]  = k_aes_rsbox[s[11]]; t[11] = k_aes_rsbox[s[15]]; t[15] = k_aes_rsbox[s[3]];
		const uint8_t *rrk = rk + r * 16u;
		for (unsigned i = 0u; i < 16u; i++) t[i] ^= rrk[i];
		if (r == 0u) {
			memcpy(out, t, 16u);
			rw_fpdec_secure_zero(s, sizeof(s));
			rw_fpdec_secure_zero(t, sizeof(t));
			return;
		}
		for (unsigned c = 0u; c < 4u; c++) {
			uint8_t *col = t + c * 4u;
			uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
			s[c * 4u + 0u] = aes_mul(a0, 0x0eu) ^ aes_mul(a1, 0x0bu) ^ aes_mul(a2, 0x0du) ^ aes_mul(a3, 0x09u);
			s[c * 4u + 1u] = aes_mul(a0, 0x09u) ^ aes_mul(a1, 0x0eu) ^ aes_mul(a2, 0x0bu) ^ aes_mul(a3, 0x0du);
			s[c * 4u + 2u] = aes_mul(a0, 0x0du) ^ aes_mul(a1, 0x09u) ^ aes_mul(a2, 0x0eu) ^ aes_mul(a3, 0x0bu);
			s[c * 4u + 3u] = aes_mul(a0, 0x0bu) ^ aes_mul(a1, 0x0du) ^ aes_mul(a2, 0x09u) ^ aes_mul(a3, 0x0eu);
		}
	}
}

static int
rw_fpdec_ecb_init(rw_fpdec_ecb_ctx_t *ctx, const uint8_t key[16])
{
	aes128_expand_key(key, ctx->rk);
	return 0;
}

static int
rw_fpdec_ecb_encrypt_ctx(const rw_fpdec_ecb_ctx_t *ctx, const uint8_t in[16], uint8_t out[16])
{
	aes128_encrypt_block_rk(ctx->rk, in, out);
	return 0;
}

static void
rw_fpdec_ecb_free(rw_fpdec_ecb_ctx_t *ctx)
{
	if (ctx != NULL) {
		rw_fpdec_secure_zero(ctx->rk, sizeof(ctx->rk));
	}
}

int
rw_fpdec_aes128_ecb_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	if (key == NULL || in == NULL || out == NULL) return -1;
	uint8_t rk[176];
	aes128_expand_key(key, rk);
	aes128_encrypt_block_rk(rk, in, out);
	rw_fpdec_secure_zero(rk, sizeof(rk));
	return 0;
}

int
rw_fpdec_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len)
{
	if (key == NULL || iv == NULL || in == NULL || out == NULL ||
	    len == 0u || (len % 16u) != 0u) return -1;
	uint8_t rk[176];
	uint8_t chain[16];
	uint8_t next_chain[16];
	uint8_t dec[16];
	aes128_expand_key(key, rk);
	memcpy(chain, iv, 16u);
	for (size_t off = 0u; off < len; off += 16u) {
		memcpy(next_chain, in + off, 16u);
		aes128_decrypt_block_rk(rk, next_chain, dec);
		for (unsigned i = 0u; i < 16u; i++) {
			out[off + i] = dec[i] ^ chain[i];
		}
		memcpy(chain, next_chain, 16u);
	}
	rw_fpdec_secure_zero(rk, sizeof(rk));
	rw_fpdec_secure_zero(chain, sizeof(chain));
	rw_fpdec_secure_zero(next_chain, sizeof(next_chain));
	rw_fpdec_secure_zero(dec, sizeof(dec));
	return 0;
}

static inline uint32_t
rotl32(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static void
md5_transform(uint32_t st[4], const uint8_t blk[64])
{
	static const uint32_t k_t[64] = {
		0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
		0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
		0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
		0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
		0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
		0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
		0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
		0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
	};
	static const uint8_t k_s[64] = {
		7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
		5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
		4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
		6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
	};
	uint32_t m[16];
	for (unsigned i = 0u; i < 16u; i++) m[i] = rd_le32(blk + i * 4u);
	uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
	for (unsigned i = 0u; i < 64u; i++) {
		uint32_t f, g;
		if (i < 16u) {
			f = (b & c) | ((~b) & d);
			g = i;
		} else if (i < 32u) {
			f = (d & b) | ((~d) & c);
			g = (5u * i + 1u) & 15u;
		} else if (i < 48u) {
			f = b ^ c ^ d;
			g = (3u * i + 5u) & 15u;
		} else {
			f = c ^ (b | (~d));
			g = (7u * i) & 15u;
		}
		uint32_t tmp = d;
		d = c;
		c = b;
		b = b + rotl32(a + f + k_t[i] + m[g], k_s[i]);
		a = tmp;
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}

void
rw_fpdec_md5(const uint8_t *in, size_t len, uint8_t out[16])
{
	if (out == NULL || (in == NULL && len > 0u)) return;
	uint32_t st[4] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u };
	size_t off = 0u;
	while (off + 64u <= len) {
		md5_transform(st, in + off);
		off += 64u;
	}
	uint8_t blk[64];
	memset(blk, 0, sizeof(blk));
	size_t rem = len - off;
	if (rem > 0u && in != NULL) memcpy(blk, in + off, rem);
	blk[rem] = 0x80u;
	if (rem >= 56u) {
		md5_transform(st, blk);
		memset(blk, 0, sizeof(blk));
	}
	uint64_t bits = (uint64_t)len * 8ULL;
	wr_le32(blk + 56u, (uint32_t)(bits & 0xffffffffULL));
	wr_le32(blk + 60u, (uint32_t)(bits >> 32));
	md5_transform(st, blk);
	for (unsigned i = 0u; i < 4u; i++) wr_le32(out + i * 4u, st[i]);
	rw_fpdec_secure_zero(blk, sizeof(blk));
	rw_fpdec_secure_zero(st, sizeof(st));
}

static void
sha1_transform(uint32_t st[5], const uint8_t blk[64])
{
	uint32_t w[80];
	for (unsigned i = 0u; i < 16u; i++) w[i] = rd_be32(blk + i * 4u);
	for (unsigned i = 16u; i < 80u; i++) w[i] = rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
	uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
	for (unsigned i = 0u; i < 80u; i++) {
		uint32_t f, k;
		if (i < 20u)      { f = (b & c) | ((~b) & d); k = 0x5a827999u; }
		else if (i < 40u) { f = b ^ c ^ d;            k = 0x6ed9eba1u; }
		else if (i < 60u) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdcu; }
		else              { f = b ^ c ^ d;            k = 0xca62c1d6u; }
		uint32_t tmp = rotl32(a, 5u) + f + e + k + w[i];
		e = d; d = c; c = rotl32(b, 30u); b = a; a = tmp;
	}
	st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

void
rw_fpdec_sha1(const uint8_t *in, size_t len, uint8_t out[20])
{
	if (out == NULL || (in == NULL && len > 0u)) return;
	uint32_t st[5] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u };
	size_t off = 0u;
	while (off + 64u <= len) {
		sha1_transform(st, in + off);
		off += 64u;
	}
	uint8_t blk[64];
	memset(blk, 0, sizeof(blk));
	size_t rem = len - off;
	if (rem > 0u && in != NULL) memcpy(blk, in + off, rem);
	blk[rem] = 0x80u;
	if (rem >= 56u) {
		sha1_transform(st, blk);
		memset(blk, 0, sizeof(blk));
	}
	wr_be64(blk + 56u, (uint64_t)len * 8ULL);
	sha1_transform(st, blk);
	for (unsigned i = 0u; i < 5u; i++) {
		out[i * 4u + 0u] = (uint8_t)(st[i] >> 24);
		out[i * 4u + 1u] = (uint8_t)(st[i] >> 16);
		out[i * 4u + 2u] = (uint8_t)(st[i] >> 8);
		out[i * 4u + 3u] = (uint8_t)(st[i] & 0xffu);
	}
	rw_fpdec_secure_zero(blk, sizeof(blk));
	rw_fpdec_secure_zero(st, sizeof(st));
}

#endif /* RW_FPDEC_USE_COMMONCRYPTO */

/* ============================================================================
 * Credential / FPSENR2 / FPSENR1 / FPS26A4 Parser
 * ============================================================================ */

static void
init_identity_decode(uint8_t tbl[16u * 256u])
{
	for (unsigned p = 0u; p < 16u; p++) {
		for (unsigned v = 0u; v < 256u; v++) {
			tbl[p * 256u + v] = (uint8_t)v;
		}
	}
}

static bool
validate_byte_permutations(const uint8_t tbl[16u * 256u], bool *is_identity_out)
{
	bool is_id = true;
	for (unsigned p = 0u; p < 16u; p++) {
		uint8_t seen[256];
		memset(seen, 0, sizeof(seen));
		const uint8_t *row = tbl + p * 256u;
		for (unsigned v = 0u; v < 256u; v++) {
			uint8_t mapped = row[v];
			if (seen[mapped] != 0u) return false;
			seen[mapped] = 1u;
			if (mapped != (uint8_t)v) is_id = false;
		}
	}
	if (is_identity_out != NULL) *is_identity_out = is_id;
	return true;
}

rw_fpdec_err_t
rw_fpdec_parse_cred(const uint8_t *buf, size_t len, rw_fpdec_cred_t *out)
{
	if (buf == NULL || out == NULL || len == 0u || len > RW_FPDEC_MAX_CRED_BYTES) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	rw_fpdec_secure_zero(out, sizeof(*out));

	/* 1. FPSENR2 (4184 B) */
	if (len == RW_FPDEC_MODEL_V2_BYTES && memcmp(buf, "FPSENR2\0", 8u) == 0) {
		if (rd_le32(buf + 8u) != 2u || rd_le32(buf + 12u) != RW_FPDEC_MODEL_V2_BYTES) {
			return RW_FPDEC_ERR_FORMAT;
		}
		bool is_id = true;
		if (!validate_byte_permutations(buf + 88u, &is_id)) {
			return RW_FPDEC_ERR_FORMAT;
		}
		out->kind = RW_FPDEC_CRED_FPSENR2;
		out->has_selector = true;
		out->user_id = rd_le32(buf + 48u);
		out->key_id = rd_le32(buf + 52u);
		memcpy(out->aes_key, buf + 56u, 16u);
		memcpy(out->whitening, buf + 72u, 16u);
		memcpy(out->input_decode, buf + 88u, 16u * 256u);
		bool white_zero = true;
		for (unsigned i = 0u; i < 16u; i++) {
			if (out->whitening[i] != 0u) { white_zero = false; break; }
		}
		out->has_custom_decode = (!white_zero) || (!is_id);
		return RW_FPDEC_OK;
	}

	/* 2. FPSENR1 / FPS26A4 (4176 B) */
	if (len == RW_FPDEC_MODEL_V1_BYTES &&
	    (memcmp(buf, "FPSENR1\0", 8u) == 0 || memcmp(buf, "FPS26A4\0", 8u) == 0)) {
		if (rd_le32(buf + 8u) != 1u || rd_le32(buf + 12u) != RW_FPDEC_MODEL_V1_BYTES) {
			return RW_FPDEC_ERR_FORMAT;
		}
		bool is_id = true;
		if (!validate_byte_permutations(buf + 80u, &is_id)) {
			return RW_FPDEC_ERR_FORMAT;
		}
		out->kind = RW_FPDEC_CRED_FPSENR1;
		out->has_selector = false;
		memcpy(out->aes_key, buf + 48u, 16u);
		memcpy(out->whitening, buf + 64u, 16u);
		memcpy(out->input_decode, buf + 80u, 16u * 256u);
		bool white_zero = true;
		for (unsigned i = 0u; i < 16u; i++) {
			if (out->whitening[i] != 0u) { white_zero = false; break; }
		}
		out->has_custom_decode = (!white_zero) || (!is_id);
		return RW_FPDEC_OK;
	}

	/* 3. Raw 16-byte credential.bin (model_key = cred ^ 0x30) */
	if (len == 16u) {
		out->kind = RW_FPDEC_CRED_RAW16;
		for (unsigned i = 0u; i < 16u; i++) {
			out->aes_key[i] = (uint8_t)(buf[i] ^ 0x30u);
		}
		init_identity_decode(out->input_decode);
		out->has_custom_decode = false;
		return RW_FPDEC_OK;
	}

	/* 4. 32-hex ASCII text file (trimmed of leading/trailing ASCII whitespace) */
	if (len <= 128u) {
		size_t s = 0u;
		size_t e = len;
		while (s < e && (buf[s] == ' ' || buf[s] == '\t' || buf[s] == '\r' || buf[s] == '\n')) s++;
		while (e > s && (buf[e - 1u] == ' ' || buf[e - 1u] == '\t' || buf[e - 1u] == '\r' || buf[e - 1u] == '\n')) e--;
		if (e - s == 32u) {
			uint8_t raw[16];
			bool ok = true;
			for (unsigned i = 0u; i < 16u; i++) {
				int hi = hex_nibble(buf[s + i * 2u]);
				int lo = hex_nibble(buf[s + i * 2u + 1u]);
				if (hi < 0 || lo < 0) { ok = false; break; }
				raw[i] = (uint8_t)((hi << 4) | lo);
			}
			if (ok) {
				out->kind = RW_FPDEC_CRED_HEX32;
				for (unsigned i = 0u; i < 16u; i++) {
					out->aes_key[i] = (uint8_t)(raw[i] ^ 0x30u);
				}
				rw_fpdec_secure_zero(raw, sizeof(raw));
				init_identity_decode(out->input_decode);
				out->has_custom_decode = false;
				return RW_FPDEC_OK;
			}
			rw_fpdec_secure_zero(raw, sizeof(raw));
		}
	}

	return RW_FPDEC_ERR_FORMAT;
}

/* ============================================================================
 * SINF Atom Parser & Dual-Path work16 Derivation
 * ============================================================================ */

typedef struct {
	char typ[4];
	size_t start;
	size_t end;
} sinf_atom_t;

static rw_fpdec_err_t
parse_atom_list(const uint8_t *buf, size_t start, size_t end,
    sinf_atom_t *out, size_t cap, size_t *count_out)
{
	size_t cur = start;
	size_t cnt = 0u;
	while (cur < end) {
		if (end - cur < 8u) return RW_FPDEC_ERR_FORMAT;
		uint32_t sz = rd_be32(buf + cur);
		if (sz < 8u || (size_t)sz > end - cur) return RW_FPDEC_ERR_BOUNDS;
		if (cnt >= cap) return RW_FPDEC_ERR_FORMAT;
		memcpy(out[cnt].typ, buf + cur + 4u, 4u);
		out[cnt].start = cur + 8u;
		out[cnt].end = cur + (size_t)sz;
		cnt++;
		cur += (size_t)sz;
	}
	*count_out = cnt;
	return RW_FPDEC_OK;
}

static int
find_unique_atom(const sinf_atom_t *atoms, size_t count, const char typ[4])
{
	int found = -1;
	for (size_t i = 0u; i < count; i++) {
		if (memcmp(atoms[i].typ, typ, 4u) == 0) {
			if (found >= 0) return -2; /* duplicate */
			found = (int)i;
		}
	}
	return found;
}

rw_fpdec_err_t
rw_fpdec_parse_sinf(const uint8_t *buf, size_t len, rw_fpdec_sinf_t *out)
{
	if (buf == NULL || out == NULL || len < 16u || len > RW_FPDEC_MAX_SINF_BYTES) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));

	sinf_atom_t roots[4];
	size_t root_cnt = 0u;
	rw_fpdec_err_t err = parse_atom_list(buf, 0u, len, roots, 4u, &root_cnt);
	if (err != RW_FPDEC_OK) return err;
	if (root_cnt != 1u || memcmp(roots[0].typ, "sinf", 4u) != 0 ||
	    roots[0].start != 8u || roots[0].end != len) {
		return RW_FPDEC_ERR_FORMAT;
	}

	sinf_atom_t outer[16];
	size_t outer_cnt = 0u;
	err = parse_atom_list(buf, roots[0].start, roots[0].end, outer, 16u, &outer_cnt);
	if (err != RW_FPDEC_OK) return err;

	int idx_frma = find_unique_atom(outer, outer_cnt, "frma");
	if (idx_frma >= 0 && (outer[idx_frma].end - outer[idx_frma].start) == 4u) {
		memcpy(out->frma, buf + outer[idx_frma].start, 4u);
		out->frma[4] = '\0';
	}
	int idx_schm = find_unique_atom(outer, outer_cnt, "schm");
	if (idx_schm >= 0 && (outer[idx_schm].end - outer[idx_schm].start) >= 8u) {
		memcpy(out->schm, buf + outer[idx_schm].start + 4u, 4u);
		out->schm[4] = '\0';
	}

	int idx_schi = find_unique_atom(outer, outer_cnt, "schi");
	if (idx_schi < 0) return RW_FPDEC_ERR_FORMAT;

	sinf_atom_t fields[24];
	size_t fcnt = 0u;
	err = parse_atom_list(buf, outer[idx_schi].start, outer[idx_schi].end, fields, 24u, &fcnt);
	if (err != RW_FPDEC_OK) return err;

	int i_user = find_unique_atom(fields, fcnt, "user");
	int i_key  = find_unique_atom(fields, fcnt, "key ");
	int i_iviv = find_unique_atom(fields, fcnt, "iviv");
	int i_righ = find_unique_atom(fields, fcnt, "righ");
	int i_name = find_unique_atom(fields, fcnt, "name");
	int i_priv = find_unique_atom(fields, fcnt, "priv");
	if (i_user < 0 || i_key < 0 || i_iviv < 0 || i_righ < 0 || i_name < 0 || i_priv < 0) {
		return RW_FPDEC_ERR_FORMAT;
	}

	if ((fields[i_user].end - fields[i_user].start) != 4u ||
	    (fields[i_key].end - fields[i_key].start) != 4u ||
	    (fields[i_iviv].end - fields[i_iviv].start) != 16u) {
		return RW_FPDEC_ERR_FORMAT;
	}
	size_t righ_len = fields[i_righ].end - fields[i_righ].start;
	size_t name_len = fields[i_name].end - fields[i_name].start;
	size_t priv_len = fields[i_priv].end - fields[i_priv].start;
	if (righ_len < 80u || righ_len > 256u || (righ_len % 8u) != 0u) {
		return RW_FPDEC_ERR_FORMAT;
	}
	if (name_len == 0u || name_len > sizeof(out->name)) {
		return RW_FPDEC_ERR_FORMAT;
	}
	if (priv_len != 360u + righ_len || priv_len > sizeof(out->priv)) {
		return RW_FPDEC_ERR_FORMAT;
	}
	size_t trailer = priv_len % 16u;
	if (trailer != 0u && trailer != 8u) {
		return RW_FPDEC_ERR_FORMAT;
	}
	for (size_t t = priv_len - trailer; t < priv_len; t++) {
		if (buf[fields[i_priv].start + t] != 0u) {
			return RW_FPDEC_ERR_FORMAT;
		}
	}

	out->user_id = rd_be32(buf + fields[i_user].start);
	out->key_id = rd_be32(buf + fields[i_key].start);
	memcpy(out->iviv, buf + fields[i_iviv].start, 16u);
	memcpy(out->righ, buf + fields[i_righ].start, righ_len);
	out->righ_len = righ_len;
	memcpy(out->name, buf + fields[i_name].start, name_len);
	out->name_len = name_len;
	size_t ntrim = 0u;
	while (ntrim < name_len && out->name[ntrim] != 0u) ntrim++;
	out->name_trim_len = ntrim;
	memcpy(out->priv, buf + fields[i_priv].start, priv_len);
	out->priv_len = priv_len;
	return RW_FPDEC_OK;
}

static bool
validate_priv_clear_atoms(const uint8_t *atoms, size_t atoms_len,
    const uint8_t *vis_righ, size_t vis_righ_len, uint8_t work16_out[16])
{
	/* Expected exact sequence: key (24), iviv (24), tmpr (24), righ (8+vis_righ_len), name (264) */
	if (atoms_len != 24u + 24u + 24u + 8u + vis_righ_len + 264u) {
		return false;
	}
	size_t pos = 0u;
	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4u, "key ", 4u) != 0) return false;
	const uint8_t *cand_work = atoms + pos + 8u;
	pos += 24u;

	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4u, "iviv", 4u) != 0) return false;
	pos += 24u;

	if (rd_be32(atoms + pos) != 24u || memcmp(atoms + pos + 4u, "tmpr", 4u) != 0) return false;
	pos += 24u;

	uint32_t righ_atom_sz = rd_be32(atoms + pos);
	if (righ_atom_sz != (uint32_t)(8u + vis_righ_len) || memcmp(atoms + pos + 4u, "righ", 4u) != 0) {
		return false;
	}
	if (memcmp(atoms + pos + 8u, vis_righ, vis_righ_len) != 0) {
		return false;
	}
	pos += (size_t)righ_atom_sz;

	if (rd_be32(atoms + pos) != 264u || memcmp(atoms + pos + 4u, "name", 4u) != 0) return false;
	pos += 264u;
	if (pos != atoms_len) return false;

	memcpy(work16_out, cand_work, 16u);
	return true;
}

rw_fpdec_err_t
rw_fpdec_derive_work16(const rw_fpdec_cred_t *cred,
    const rw_fpdec_sinf_t *sinf, uint8_t work16_out[16])
{
	if (cred == NULL || sinf == NULL || work16_out == NULL ||
	    cred->kind == RW_FPDEC_CRED_NONE || sinf->priv_len < 48u ||
	    sinf->priv_len > sizeof(sinf->priv) ||
	    sinf->name_trim_len > sizeof(sinf->name) ||
	    sinf->righ_len > sizeof(sinf->righ)) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	size_t trailer = sinf->priv_len % 16u;
	if (trailer != 0u && trailer != 8u) return RW_FPDEC_ERR_FORMAT;
	size_t enc_len = sinf->priv_len - trailer;
	if (enc_len < 48u) return RW_FPDEC_ERR_FORMAT;

	/* Path 1: unfairplay current_sinf.go (whitening + inputDecode + CBC(logical[16:], model.key, logical[0:16])) */
	uint8_t logical[624];
	uint8_t dec1[624];
	uint8_t work_a[16];
	memset(logical, 0, sizeof(logical));
	memset(dec1, 0, sizeof(dec1));
	memset(work_a, 0, sizeof(work_a));

	for (size_t i = 0u; i < enc_len; i++) {
		unsigned pos = (unsigned)(i & 15u);
		uint8_t ext = (uint8_t)(sinf->priv[i] ^ cred->whitening[pos]);
		logical[i] = cred->input_decode[pos * 256u + (unsigned)ext];
	}
	bool path1_ok = false;
	if (rw_fpdec_aes128_cbc_decrypt(cred->aes_key, logical, logical + 16u, dec1, enc_len - 16u) == 0) {
		/* Trailer bytes (0 or 8) remain zero in dec1 */
		path1_ok = validate_priv_clear_atoms(dec1, sinf->priv_len - 16u,
		    sinf->righ, sinf->righ_len, work_a);
	}

	/* Path 2: fairplay-decrypt core.py / macos_sinf.go (iv = MD5(name_trim || iviv), CBC over full priv) */
	uint8_t iv_src[256u + 16u];
	uint8_t iv[16];
	uint8_t clear2[624];
	uint8_t work_b[16];
	memset(iv_src, 0, sizeof(iv_src));
	memset(iv, 0, sizeof(iv));
	memset(clear2, 0, sizeof(clear2));
	memset(work_b, 0, sizeof(work_b));

	if (sinf->name_trim_len > 0u) {
		memcpy(iv_src, sinf->name, sinf->name_trim_len);
	}
	memcpy(iv_src + sinf->name_trim_len, sinf->iviv, 16u);
	rw_fpdec_md5(iv_src, sinf->name_trim_len + 16u, iv);

	bool path2_ok = false;
	if (rw_fpdec_aes128_cbc_decrypt(cred->aes_key, iv, sinf->priv, clear2, enc_len) == 0) {
		if (memcmp(clear2, "itun", 4u) == 0 &&
		    validate_priv_clear_atoms(clear2 + 16u, sinf->priv_len - 16u,
		        sinf->righ, sinf->righ_len, work_b)) {
			path2_ok = true;
		}
	}

	rw_fpdec_err_t res = RW_FPDEC_ERR_KEY_MISMATCH;
	if (!cred->has_custom_decode) {
		if (path1_ok && path2_ok && memcmp(work_a, work_b, 16u) == 0) {
			memcpy(work16_out, work_a, 16u);
			res = RW_FPDEC_OK;
		}
	} else {
		if (path1_ok) {
			memcpy(work16_out, work_a, 16u);
			res = RW_FPDEC_OK;
		} else if (path2_ok) {
			memcpy(work16_out, work_b, 16u);
			res = RW_FPDEC_OK;
		}
	}

	rw_fpdec_secure_zero(logical, sizeof(logical));
	rw_fpdec_secure_zero(dec1, sizeof(dec1));
	rw_fpdec_secure_zero(clear2, sizeof(clear2));
	rw_fpdec_secure_zero(iv_src, sizeof(iv_src));
	rw_fpdec_secure_zero(iv, sizeof(iv));
	rw_fpdec_secure_zero(work_a, sizeof(work_a));
	rw_fpdec_secure_zero(work_b, sizeof(work_b));
	return res;
}

/* ============================================================================
 * SUPF v3 / v5 Parser & Dual-Variant Consistency Validator
 * ============================================================================ */

rw_fpdec_err_t
rw_fpdec_parse_supf(const uint8_t *buf, size_t len, rw_fpdec_supf_t *out)
{
	if (buf == NULL || out == NULL || len < 12u || len > RW_FPDEC_MAX_SUPF_BYTES) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	memset(out, 0, sizeof(*out));
	uint8_t variant = buf[0];
	if (variant != 3u && variant != 5u) {
		return RW_FPDEC_ERR_FORMAT;
	}
	uint32_t outer_payload = rd_be32(buf + 4u);
	if (outer_payload < 4u || (uint64_t)outer_payload > (uint64_t)len - 8ULL) {
		return RW_FPDEC_ERR_BOUNDS;
	}
	size_t outer_end = 8u + (size_t)outer_payload;
	uint32_t arch_count = rd_be32(buf + 8u);
	if (arch_count == 0u || arch_count > RW_FPDEC_MAX_SUPF_ARCHS) {
		return RW_FPDEC_ERR_FORMAT;
	}

	out->variant = variant;
	size_t cur = 12u;
	for (uint32_t i = 0u; i < arch_count; i++) {
		if (outer_end - cur < 4u) return RW_FPDEC_ERR_BOUNDS;
		uint32_t arch_len = rd_be32(buf + cur);
		size_t start = cur + 4u;
		if ((size_t)arch_len > outer_end - start || arch_len < 12u) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		size_t end = start + (size_t)arch_len;
		uint32_t cpu = rd_be32(buf + start);
		uint32_t sub = rd_be32(buf + start + 4u);
		/* Reject duplicate (cpu, subtype) */
		for (size_t j = 0u; j < out->arch_count; j++) {
			if (out->archs[j].cpu_type == cpu && out->archs[j].cpu_subtype == sub) {
				return RW_FPDEC_ERR_FORMAT;
			}
		}
		size_t payload = start + 8u;
		rw_fpdec_supf_arch_t *a = &out->archs[out->arch_count];
		a->cpu_type = cpu;
		a->cpu_subtype = sub;
		if (variant == 3u) {
			if (end - payload < 24u) return RW_FPDEC_ERR_BOUNDS;
			memcpy(a->sig_sha1, buf + payload, 20u);
			a->has_sig_sha1 = true;
			payload += 20u;
		}
		if (end - payload < 4u) return RW_FPDEC_ERR_BOUNDS;
		uint32_t pages = rd_be32(buf + payload);
		size_t keys_off = payload + 4u;
		if (pages > (RW_FPDEC_MAX_SUPF_BYTES / 32u) ||
		    (uint64_t)pages * 32ULL != (uint64_t)(end - keys_off)) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		a->page_count = pages;
		a->records_offset = keys_off;
		out->arch_count++;
		cur = end;
	}
	if (cur != outer_end) return RW_FPDEC_ERR_FORMAT;
	return RW_FPDEC_OK;
}

const rw_fpdec_supf_arch_t *
rw_fpdec_supf_find_arch(const rw_fpdec_supf_t *supf, uint32_t cpu_type, uint32_t cpu_subtype)
{
	if (supf == NULL) return NULL;
	for (size_t i = 0u; i < supf->arch_count; i++) {
		if (supf->archs[i].cpu_type == cpu_type && supf->archs[i].cpu_subtype == cpu_subtype) {
			return &supf->archs[i];
		}
	}
	return NULL;
}

rw_fpdec_err_t
rw_fpdec_validate_supf_pair(const uint8_t *v3_buf, const rw_fpdec_supf_t *v3,
    const uint8_t *v5_buf, const rw_fpdec_supf_t *v5, rw_fpdec_supf_t *merged_v5_out)
{
	if (v3_buf == NULL || v3 == NULL || v5_buf == NULL || v5 == NULL || merged_v5_out == NULL) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	if (v3->variant != 3u || v5->variant != 5u ||
	    v3->arch_count == 0u || v3->arch_count > RW_FPDEC_MAX_SUPF_ARCHS ||
	    v3->arch_count != v5->arch_count) {
		return RW_FPDEC_ERR_SUPF_MISMATCH;
	}
	*merged_v5_out = *v5;
	for (size_t i = 0u; i < merged_v5_out->arch_count; i++) {
		rw_fpdec_supf_arch_t *a5 = &merged_v5_out->archs[i];
		const rw_fpdec_supf_arch_t *a3 = rw_fpdec_supf_find_arch(v3, a5->cpu_type, a5->cpu_subtype);
		if (a3 == NULL || a3->page_count != a5->page_count ||
		    a5->page_count > (RW_FPDEC_MAX_SUPF_BYTES / 32u)) {
			return RW_FPDEC_ERR_SUPF_MISMATCH;
		}
		size_t rec_bytes = (size_t)a5->page_count * 32u;
		if (rec_bytes > 0u &&
		    memcmp(v3_buf + a3->records_offset, v5_buf + a5->records_offset, rec_bytes) != 0) {
			return RW_FPDEC_ERR_SUPF_MISMATCH;
		}
		if (a3->has_sig_sha1) {
			memcpy(a5->sig_sha1, a3->sig_sha1, 20u);
			a5->has_sig_sha1 = true;
		}
	}
	return RW_FPDEC_OK;
}

/* ============================================================================
 * Per-Page Key Derivation (3-round AES-128-ECB + Squaring Fold)
 * ============================================================================ */

void
rw_fpdec_page_fold(const uint8_t in[16], uint8_t out[16])
{
	if (in == NULL || out == NULL) return;
	static const uint8_t k_perm[4][8] = {
		{ 0, 1, 2, 3, 4, 5, 6, 7 },
		{ 2, 1, 0, 3, 4, 7, 6, 5 },
		{ 2, 0, 4, 1, 6, 3, 7, 5 },
		{ 1, 2, 4, 0, 7, 3, 5, 6 },
	};
	static const uint32_t k_rconst[4] = {
		0x68547c2eu, 0x7e05e1deu, 0xd495038bu, 0x0ab24addu
	};
	static const uint8_t k_fquad[4][4] = {
		{ 0, 1, 2, 3 },
		{ 0, 2, 4, 6 },
		{ 0, 3, 5, 7 },
		{ 4, 5, 6, 7 },
	};
	static const uint32_t k_fconst[4] = {
		0x5b7198c7u, 0xeb5de22cu, 0x0f8aa8fau, 0xf6e1bb3fu
	};

	uint16_t init[8];
	uint16_t st[8];
	for (unsigned i = 0u; i < 8u; i++) {
		init[i] = rd_be16(in + i * 2u);
		st[i] = init[i];
	}

	for (unsigned r = 0u; r < 4u; r++) {
		uint16_t nxt[8];
		for (unsigned p = 0u; p < 4u; p++) {
			uint32_t sum = (uint32_t)st[k_perm[r][p * 2u]] + (uint32_t)st[k_perm[r][p * 2u + 1u]];
			uint32_t sq32 = (uint32_t)((uint64_t)sum * (uint64_t)sum);
			uint32_t x = sq32 ^ (sum >> 16) ^ k_rconst[p];
			nxt[p * 2u] = (uint16_t)(x & 0xffffu);
			nxt[p * 2u + 1u] = (uint16_t)(x >> 16);
		}
		memcpy(st, nxt, sizeof(st));
	}

	for (unsigned p = 0u; p < 4u; p++) {
		uint32_t a = ((uint32_t)st[k_fquad[p][1]] << 16) | (uint32_t)st[k_fquad[p][0]];
		uint32_t b = ((uint32_t)st[k_fquad[p][3]] << 16) | (uint32_t)st[k_fquad[p][2]];
		uint32_t mixed = (uint32_t)(a + b);
		uint64_t sq64 = (uint64_t)mixed * (uint64_t)mixed;
		uint32_t x = (uint32_t)(sq64 & 0xffffffffULL) ^ (uint32_t)(sq64 >> 32) ^ k_fconst[p];
		wr_be16(out + p * 4u, (uint16_t)(init[p * 2u] ^ (uint16_t)(x & 0xffffu)));
		wr_be16(out + p * 4u + 2u, (uint16_t)(init[p * 2u + 1u] ^ (uint16_t)(x >> 16)));
	}
	rw_fpdec_secure_zero(init, sizeof(init));
	rw_fpdec_secure_zero(st, sizeof(st));
}

static int
derive_page_key_with_ctx(const uint8_t wrapped16[16], uint64_t page_byte_offset,
    const rw_fpdec_ecb_ctx_t *ecb_ctx, uint8_t page_key_out[16])
{
	uint8_t src[3][16];
	uint8_t enc[3][16];
	uint8_t off_be[8];
	wr_be64(off_be, page_byte_offset);

	memcpy(src[0], wrapped16 + 8u, 8u);
	memcpy(src[0] + 8u, off_be, 8u);
	memcpy(src[1], wrapped16, 16u);
	memcpy(src[2], off_be, 8u);
	memcpy(src[2] + 8u, wrapped16, 8u);

	for (unsigned i = 0u; i < 3u; i++) {
		if (rw_fpdec_ecb_encrypt_ctx(ecb_ctx, src[i], enc[i]) != 0) {
			rw_fpdec_secure_zero(src, sizeof(src));
			rw_fpdec_secure_zero(enc, sizeof(enc));
			return -1;
		}
	}

	uint8_t s[16];
	rw_fpdec_page_fold(enc[0], s);
	for (unsigned i = 0u; i < 16u; i++) s[i] ^= enc[1][i];
	rw_fpdec_page_fold(s, s);
	for (unsigned i = 0u; i < 16u; i++) s[i] ^= enc[2][i];
	rw_fpdec_page_fold(s, page_key_out);

	rw_fpdec_secure_zero(src, sizeof(src));
	rw_fpdec_secure_zero(enc, sizeof(enc));
	rw_fpdec_secure_zero(s, sizeof(s));
	return 0;
}

int
rw_fpdec_derive_page_key(const uint8_t wrapped16[16], uint64_t page_byte_offset,
    const uint8_t work16[16], uint8_t page_key_out[16])
{
	if (wrapped16 == NULL || work16 == NULL || page_key_out == NULL) return -1;
	rw_fpdec_ecb_ctx_t ctx;
	if (rw_fpdec_ecb_init(&ctx, work16) != 0) return -1;
	int rc = derive_page_key_with_ctx(wrapped16, page_byte_offset, &ctx, page_key_out);
	rw_fpdec_ecb_free(&ctx);
	return rc;
}

/* ============================================================================
 * Mach-O Thin / FAT32 / FAT64 Streaming Parser
 * ============================================================================ */

static int
pread_exact(int fd, void *buf, size_t len, uint64_t off)
{
	if (len == 0u) return 0;
	if (buf == NULL || off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) {
		return -1;
	}
	uint8_t *p = (uint8_t *)buf;
	size_t got = 0u;
	while (got < len) {
		ssize_t n = pread(fd, p + got, len - got, (off_t)(off + got));
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return -1;
		got += (size_t)n;
	}
	return 0;
}

static int
pwrite_exact(int fd, const void *buf, size_t len, uint64_t off)
{
	if (len == 0u) return 0;
	if (buf == NULL || off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) {
		return -1;
	}
	const uint8_t *p = (const uint8_t *)buf;
	size_t put = 0u;
	while (put < len) {
		ssize_t n = pwrite(fd, p + put, len - put, (off_t)(off + put));
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return -1;
		put += (size_t)n;
	}
	return 0;
}

typedef int (*rw_read_fn_t)(void *opaque, void *dst, size_t len, uint64_t off);

static int
read_from_buf_cb(void *opaque, void *dst, size_t len, uint64_t off)
{
	const struct { const uint8_t *buf; size_t len; } *b = opaque;
	if (off > (uint64_t)b->len || len > (size_t)((uint64_t)b->len - off)) return -1;
	memcpy(dst, b->buf + off, len);
	return 0;
}

static int
read_from_fd_cb(void *opaque, void *dst, size_t len, uint64_t off)
{
	int fd = *(const int *)opaque;
	return pread_exact(fd, dst, len, off);
}

static rw_fpdec_err_t
parse_arm64_slice_common(rw_read_fn_t rfn, void *opaque, uint64_t file_size,
    uint64_t slice_off, uint64_t slice_size, uint32_t expected_subtype, bool check_subtype,
    rw_fpdec_slice_t *out)
{
	if (slice_off > file_size || slice_size > file_size - slice_off || slice_size < 32ULL) {
		return RW_FPDEC_ERR_BOUNDS;
	}
	uint8_t hdr[32];
	if (rfn(opaque, hdr, sizeof(hdr), slice_off) != 0) return RW_FPDEC_ERR_IO;

	uint32_t magic = rd_le32(hdr + 0u);
	uint32_t cpu = rd_le32(hdr + 4u);
	uint32_t sub = rd_le32(hdr + 8u);
	uint32_t ncmds = rd_le32(hdr + 16u);
	uint32_t sizeofcmds = rd_le32(hdr + 20u);
	if (magic != 0xfeedfacfu || cpu != RW_FPDEC_CPU_TYPE_ARM64 ||
	    ncmds > RW_FPDEC_MAX_NCMDS || sizeofcmds > RW_FPDEC_MAX_SIZEOFCMDS) {
		return RW_FPDEC_ERR_FORMAT;
	}
	if (32ULL + (uint64_t)sizeofcmds > slice_size) {
		return RW_FPDEC_ERR_BOUNDS;
	}
	if (check_subtype && sub != expected_subtype) {
		/* Keep Mach-O header subtype authoritative, matching unfairplay */
		expected_subtype = sub;
	}
	(void)expected_subtype;

	uint8_t *cmds = (uint8_t *)malloc(sizeofcmds > 0u ? sizeofcmds : 1u);
	if (cmds == NULL) return RW_FPDEC_ERR_OOM;
	if (sizeofcmds > 0u && rfn(opaque, cmds, sizeofcmds, slice_off + 32ULL) != 0) {
		free(cmds);
		return RW_FPDEC_ERR_IO;
	}

	memset(out, 0, sizeof(*out));
	out->slice_offset = slice_off;
	out->slice_size = slice_size;
	out->cpu_type = cpu;
	out->cpu_subtype = sub;

	size_t pos = 0u;
	size_t enc_cmds = 0u;
	size_t sig_cmds = 0u;
	for (uint32_t i = 0u; i < ncmds; i++) {
		if (sizeofcmds - pos < 8u) {
			free(cmds);
			return RW_FPDEC_ERR_FORMAT;
		}
		uint32_t cmd = rd_le32(cmds + pos);
		uint32_t csz = rd_le32(cmds + pos + 4u);
		if (csz < 8u || csz > (uint32_t)(sizeofcmds - pos)) {
			free(cmds);
			return RW_FPDEC_ERR_BOUNDS;
		}
		if ((csz & 3u) != 0u) {
			free(cmds);
			return RW_FPDEC_ERR_FORMAT;
		}
		if (cmd == 0x2cu) { /* LC_ENCRYPTION_INFO_64 */
			if (csz < 24u) {
				free(cmds);
				return RW_FPDEC_ERR_FORMAT;
			}
			enc_cmds++;
			if (enc_cmds > 1u) {
				free(cmds);
				return RW_FPDEC_ERR_FORMAT;
			}
			out->cryptoff = rd_le32(cmds + pos + 8u);
			out->cryptsize = rd_le32(cmds + pos + 12u);
			out->cryptid = rd_le32(cmds + pos + 16u);
			out->cryptid_file_offset = slice_off + 32ULL + (uint64_t)pos + 16ULL;
		} else if (cmd == 0x1du) { /* LC_CODE_SIGNATURE */
			if (csz < 16u) {
				free(cmds);
				return RW_FPDEC_ERR_FORMAT;
			}
			sig_cmds++;
			if (sig_cmds > 1u) {
				free(cmds);
				return RW_FPDEC_ERR_FORMAT;
			}
			out->sig_offset = rd_le32(cmds + pos + 8u);
			out->sig_size = rd_le32(cmds + pos + 12u);
		}
		pos += csz;
	}
	free(cmds);

	if (pos != sizeofcmds) {
		return RW_FPDEC_ERR_FORMAT;
	}
	if (out->sig_size > 0u) {
		if ((uint64_t)out->sig_offset > slice_size ||
		    (uint64_t)out->sig_size > slice_size - (uint64_t)out->sig_offset) {
			return RW_FPDEC_ERR_BOUNDS;
		}
	}
	if (out->cryptid != 0u) {
		if (out->cryptid != 1u || out->cryptsize == 0u || (out->cryptsize % RW_FPDEC_PAGE_SIZE) != 0u) {
			return RW_FPDEC_ERR_FORMAT;
		}
		if ((uint64_t)out->cryptoff < 32ULL + (uint64_t)sizeofcmds) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		if ((uint64_t)out->cryptoff > slice_size ||
		    (uint64_t)out->cryptsize > slice_size - (uint64_t)out->cryptoff) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		if (((slice_off + (uint64_t)out->cryptoff) % RW_FPDEC_PAGE_SIZE) != 0ULL) {
			return RW_FPDEC_ERR_FORMAT;
		}
		if (out->cryptid_file_offset + 4ULL > slice_off + (uint64_t)out->cryptoff) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		if (out->sig_size > 0u) {
			uint64_t c0 = (uint64_t)out->cryptoff;
			uint64_t c1 = c0 + (uint64_t)out->cryptsize;
			uint64_t s0 = (uint64_t)out->sig_offset;
			uint64_t s1 = s0 + (uint64_t)out->sig_size;
			if (c0 < s1 && s0 < c1) {
				return RW_FPDEC_ERR_BOUNDS;
			}
		}
	}
	return RW_FPDEC_OK;
}

static rw_fpdec_err_t
parse_macho_common(rw_read_fn_t rfn, void *opaque, uint64_t file_size, rw_fpdec_macho_t *out)
{
	if (out == NULL || file_size < 32ULL) return RW_FPDEC_ERR_FORMAT;
	memset(out, 0, sizeof(*out));

	uint8_t top[8];
	if (rfn(opaque, top, sizeof(top), 0ULL) != 0) return RW_FPDEC_ERR_IO;

	if (memcmp(top, "\xcf\xfa\xed\xfe", 4u) == 0) {
		out->is_fat = false;
		rw_fpdec_slice_t sl;
		rw_fpdec_err_t err = parse_arm64_slice_common(rfn, opaque, file_size,
		    0ULL, file_size, 0u, false, &sl);
		if (err != RW_FPDEC_OK) return err;
		out->slices[0] = sl;
		out->slice_count = 1u;
		out->encrypted_count = (sl.cryptid == 1u) ? 1u : 0u;
		return RW_FPDEC_OK;
	}

	bool is_fat32 = (memcmp(top, "\xca\xfe\xba\xbe", 4u) == 0);
	bool is_fat64 = (memcmp(top, "\xca\xfe\xba\xbf", 4u) == 0);
	if (!is_fat32 && !is_fat64) {
		return RW_FPDEC_ERR_NOT_ARM64;
	}
	out->is_fat = true;
	uint32_t count = rd_be32(top + 4u);
	size_t ent_sz = is_fat32 ? 20u : 32u;
	uint64_t fat_hdr_end = 8ULL + (uint64_t)count * (uint64_t)ent_sz;
	if (count == 0u || count > RW_FPDEC_MAX_SLICES || fat_hdr_end > file_size) {
		return RW_FPDEC_ERR_FORMAT;
	}
	uint8_t tbl[RW_FPDEC_MAX_SLICES * 32u];
	if (rfn(opaque, tbl, (size_t)count * ent_sz, 8ULL) != 0) return RW_FPDEC_ERR_IO;

	/* Pass 1: validate every FAT entry's bounds & mutual non-overlap before parsing slices */
	uint32_t all_cpu[RW_FPDEC_MAX_SLICES];
	uint32_t all_sub[RW_FPDEC_MAX_SLICES];
	uint64_t all_off[RW_FPDEC_MAX_SLICES];
	uint64_t all_sz[RW_FPDEC_MAX_SLICES];
	for (uint32_t i = 0u; i < count; i++) {
		const uint8_t *e = tbl + (size_t)i * ent_sz;
		uint32_t cpu = rd_be32(e + 0u);
		uint32_t sub = rd_be32(e + 4u);
		uint64_t off = is_fat32 ? (uint64_t)rd_be32(e + 8u) : rd_be64(e + 8u);
		uint64_t sz  = is_fat32 ? (uint64_t)rd_be32(e + 12u) : rd_be64(e + 16u);
		if (off < fat_hdr_end || off > file_size || sz == 0ULL || sz > file_size - off) {
			return RW_FPDEC_ERR_BOUNDS;
		}
		for (uint32_t prev = 0u; prev < i; prev++) {
			if (off < all_off[prev] + all_sz[prev] && all_off[prev] < off + sz) {
				return RW_FPDEC_ERR_BOUNDS;
			}
		}
		all_cpu[i] = cpu;
		all_sub[i] = sub;
		all_off[i] = off;
		all_sz[i] = sz;
	}
	/* Pass 2: parse each ARM64 slice and reject duplicate (cpu_type, cpu_subtype) */
	for (uint32_t i = 0u; i < count; i++) {
		if (all_cpu[i] != RW_FPDEC_CPU_TYPE_ARM64) continue;
		if (out->slice_count >= RW_FPDEC_MAX_SLICES) return RW_FPDEC_ERR_FORMAT;
		rw_fpdec_slice_t sl;
		rw_fpdec_err_t err = parse_arm64_slice_common(rfn, opaque, file_size,
		    all_off[i], all_sz[i], all_sub[i], true, &sl);
		if (err != RW_FPDEC_OK) return err;
		for (size_t prev = 0u; prev < out->slice_count; prev++) {
			if (out->slices[prev].cpu_type == sl.cpu_type &&
			    out->slices[prev].cpu_subtype == sl.cpu_subtype) {
				return RW_FPDEC_ERR_FORMAT;
			}
		}
		out->slices[out->slice_count++] = sl;
		if (sl.cryptid == 1u) out->encrypted_count++;
	}
	if (out->slice_count == 0u) return RW_FPDEC_ERR_NOT_ARM64;
	return RW_FPDEC_OK;
}

rw_fpdec_err_t
rw_fpdec_parse_macho_buf(const uint8_t *buf, size_t len, rw_fpdec_macho_t *out)
{
	if (buf == NULL || out == NULL) return RW_FPDEC_ERR_INVALID_ARG;
	struct { const uint8_t *buf; size_t len; } ctx = { buf, len };
	return parse_macho_common(read_from_buf_cb, &ctx, (uint64_t)len, out);
}

rw_fpdec_err_t
rw_fpdec_parse_macho_fd(int fd, uint64_t file_size, rw_fpdec_macho_t *out)
{
	if (fd < 0 || out == NULL) return RW_FPDEC_ERR_INVALID_ARG;
	return parse_macho_common(read_from_fd_cb, &fd, file_size, out);
}

static bool
bytes_all_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0u; i < n; i++) {
		if (p[i] != 0u) return false;
	}
	return true;
}

static rw_fpdec_err_t
validate_sig_binding_common(rw_read_fn_t rfn, void *opaque, uint64_t file_size,
    const rw_fpdec_slice_t *sl, const rw_fpdec_supf_arch_t *arch)
{
	if (!arch->has_sig_sha1 || bytes_all_zero(arch->sig_sha1, 20u)) {
		return RW_FPDEC_OK;
	}
	if (sl->sig_size == 0u ||
	    sl->slice_offset > file_size ||
	    (uint64_t)sl->sig_offset > sl->slice_size ||
	    (uint64_t)sl->sig_size > sl->slice_size - (uint64_t)sl->sig_offset ||
	    sl->sig_size > RW_FPDEC_MAX_SIG_BYTES ||
	    (uint64_t)sl->sig_offset > file_size - sl->slice_offset ||
	    (uint64_t)sl->sig_size > file_size - sl->slice_offset - (uint64_t)sl->sig_offset) {
		return RW_FPDEC_ERR_SIG_BINDING;
	}
	uint8_t *sig = (uint8_t *)malloc(sl->sig_size);
	if (sig == NULL) return RW_FPDEC_ERR_OOM;
	if (rfn(opaque, sig, sl->sig_size, sl->slice_offset + (uint64_t)sl->sig_offset) != 0) {
		free(sig);
		return RW_FPDEC_ERR_IO;
	}
	uint8_t digest[20];
	rw_fpdec_sha1(sig, sl->sig_size, digest);
	free(sig);
	if (memcmp(digest, arch->sig_sha1, 20u) != 0) {
		return RW_FPDEC_ERR_SIG_BINDING;
	}
	return RW_FPDEC_OK;
}

/* ============================================================================
 * In-Memory Decryption (Unit Tests / Fuzz)
 * ============================================================================ */

rw_fpdec_err_t
rw_fpdec_decrypt_buffer(uint8_t *macho_buf, size_t macho_len,
    const uint8_t *sinf_buf, size_t sinf_len,
    const uint8_t *supf_buf, size_t supf_len,
    const rw_fpdec_cred_t *cred, uint64_t *pages_out)
{
	if (pages_out != NULL) *pages_out = 0ULL;
	if (macho_buf == NULL || sinf_buf == NULL || supf_buf == NULL || cred == NULL) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	rw_fpdec_macho_t macho;
	rw_fpdec_err_t err = rw_fpdec_parse_macho_buf(macho_buf, macho_len, &macho);
	if (err != RW_FPDEC_OK) return err;
	if (macho.encrypted_count == 0u) return RW_FPDEC_ERR_NO_ENCRYPTED;

	rw_fpdec_sinf_t sinf;
	err = rw_fpdec_parse_sinf(sinf_buf, sinf_len, &sinf);
	if (err != RW_FPDEC_OK) return err;

	rw_fpdec_supf_t supf;
	err = rw_fpdec_parse_supf(supf_buf, supf_len, &supf);
	if (err != RW_FPDEC_OK) return err;

	uint8_t work16[16];
	err = rw_fpdec_derive_work16(cred, &sinf, work16);
	if (err != RW_FPDEC_OK) return err;

	struct { const uint8_t *buf; size_t len; } rctx = { macho_buf, macho_len };
	/* Validate every encrypted slice's SUPF arch & signature binding BEFORE mutating buffer */
	for (size_t i = 0u; i < macho.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &macho.slices[i];
		if (sl->cryptid != 1u) continue;
		uint32_t want_pages = sl->cryptsize / RW_FPDEC_PAGE_SIZE;
		const rw_fpdec_supf_arch_t *arch = rw_fpdec_supf_find_arch(&supf, sl->cpu_type, sl->cpu_subtype);
		if (arch == NULL || arch->page_count != want_pages) {
			rw_fpdec_secure_zero(work16, sizeof(work16));
			return RW_FPDEC_ERR_SUPF_MISMATCH;
		}
		err = validate_sig_binding_common(read_from_buf_cb, &rctx, (uint64_t)macho_len, sl, arch);
		if (err != RW_FPDEC_OK) {
			rw_fpdec_secure_zero(work16, sizeof(work16));
			return err;
		}
	}

	rw_fpdec_ecb_ctx_t ecb;
	if (rw_fpdec_ecb_init(&ecb, work16) != 0) {
		rw_fpdec_secure_zero(work16, sizeof(work16));
		return RW_FPDEC_ERR_CRYPTO;
	}
	rw_fpdec_secure_zero(work16, sizeof(work16));

	uint64_t total_pages = 0ULL;
	uint8_t page_key[16];
	uint8_t plain_page[RW_FPDEC_PAGE_SIZE];
	for (size_t i = 0u; i < macho.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &macho.slices[i];
		if (sl->cryptid != 1u) continue;
		const rw_fpdec_supf_arch_t *arch = rw_fpdec_supf_find_arch(&supf, sl->cpu_type, sl->cpu_subtype);
		if (arch == NULL) {
			rw_fpdec_secure_zero(page_key, sizeof(page_key));
			rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
			rw_fpdec_ecb_free(&ecb);
			return RW_FPDEC_ERR_SUPF_MISMATCH;
		}
		for (uint32_t p = 0u; p < arch->page_count; p++) {
			const uint8_t *rec = supf_buf + arch->records_offset + (size_t)p * 32u;
			uint64_t page_off = sl->slice_offset + (uint64_t)sl->cryptoff +
			    (uint64_t)p * (uint64_t)RW_FPDEC_PAGE_SIZE;
			if (derive_page_key_with_ctx(rec, page_off, &ecb, page_key) != 0 ||
			    rw_fpdec_aes128_cbc_decrypt(page_key, rec + 16u,
			        macho_buf + page_off, plain_page, RW_FPDEC_PAGE_SIZE) != 0) {
				rw_fpdec_secure_zero(page_key, sizeof(page_key));
				rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
				rw_fpdec_ecb_free(&ecb);
				return RW_FPDEC_ERR_CRYPTO;
			}
			memcpy(macho_buf + page_off, plain_page, RW_FPDEC_PAGE_SIZE);
			total_pages++;
		}
		wr_le32(macho_buf + sl->cryptid_file_offset, 0u);
	}
	rw_fpdec_secure_zero(page_key, sizeof(page_key));
	rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
	rw_fpdec_ecb_free(&ecb);
	if (pages_out != NULL) *pages_out = total_pages;
	return RW_FPDEC_OK;
}

/* ============================================================================
 * File I/O, Zero-Shell ldid Resign, and Streaming Atomic Decryption
 * ============================================================================ */

static volatile uint64_t g_fpdec_tmp_seq = 0ULL;

static int
open_retry(const char *path, int flags, mode_t mode)
{
	int fd;
	do {
		fd = open(path, flags, mode);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static int
fsync_retry(int fd)
{
	int rc;
	do {
		rc = fsync(fd);
	} while (rc != 0 && errno == EINTR);
	return rc;
}

static int
open_unique_temp_file(const char *prefix_path, const char *tag, char out_path[PATH_MAX], mode_t mode)
{
	if (prefix_path == NULL || tag == NULL || out_path == NULL) return -1;
	long pid = (long)getpid();
	for (unsigned attempt = 0u; attempt < 8u; attempt++) {
		uint64_t seq = __atomic_fetch_add(&g_fpdec_tmp_seq, 1ULL, __ATOMIC_RELAXED) + 1ULL;
		int tn = snprintf(out_path, PATH_MAX, "%s.%s.%ld.%llu.tmp",
		    prefix_path, tag, pid, (unsigned long long)seq);
		if (tn <= 0 || (size_t)tn >= PATH_MAX) {
			errno = ENAMETOOLONG;
			return -1;
		}
		int fd = open_retry(out_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
		if (fd >= 0) {
			return fd;
		}
		if (errno != EEXIST) {
			return -1;
		}
	}
	return -1;
}

static rw_fpdec_err_t
read_file_strict(const char *path, size_t max_bytes, uint8_t **out_buf, size_t *out_len)
{
	if (out_buf == NULL || out_len == NULL || path == NULL || path[0] == '\0') {
		return RW_FPDEC_ERR_INVALID_ARG;
	}
	*out_buf = NULL;
	*out_len = 0u;
	int fd = open_retry(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) return RW_FPDEC_ERR_IO;
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
	    (uint64_t)st.st_size > (uint64_t)max_bytes) {
		close(fd);
		return RW_FPDEC_ERR_BOUNDS;
	}
	size_t sz = (size_t)st.st_size;
	if (sz == 0u) {
		close(fd);
		return RW_FPDEC_OK;
	}
	uint8_t *buf = (uint8_t *)malloc(sz);
	if (buf == NULL) {
		close(fd);
		return RW_FPDEC_ERR_OOM;
	}
	if (pread_exact(fd, buf, sz, 0ULL) != 0) {
		free(buf);
		close(fd);
		return RW_FPDEC_ERR_IO;
	}
	uint8_t extra = 0u;
	ssize_t tr;
	do {
		tr = pread(fd, &extra, 1u, (off_t)sz);
	} while (tr < 0 && errno == EINTR);
	if (tr > 0 && sz >= max_bytes) {
		free(buf);
		close(fd);
		return RW_FPDEC_ERR_BOUNDS;
	}
	close(fd);
	*out_buf = buf;
	*out_len = sz;
	return RW_FPDEC_OK;
}

static rw_fpdec_err_t
select_cred_for_sinf(const rw_fpdec_cred_t *creds, size_t cred_count,
    const rw_fpdec_sinf_t *sinf, uint8_t work16_out[16])
{
	/* Pass 1: selector-matched credentials first */
	for (size_t i = 0u; i < cred_count; i++) {
		if (creds[i].has_selector &&
		    creds[i].user_id == sinf->user_id && creds[i].key_id == sinf->key_id) {
			if (rw_fpdec_derive_work16(&creds[i], sinf, work16_out) == RW_FPDEC_OK) {
				return RW_FPDEC_OK;
			}
		}
	}
	/* Pass 2: selector-less credentials (raw16 / hex32 / FPSENR1 without filename selector) */
	for (size_t i = 0u; i < cred_count; i++) {
		if (!creds[i].has_selector) {
			if (rw_fpdec_derive_work16(&creds[i], sinf, work16_out) == RW_FPDEC_OK) {
				return RW_FPDEC_OK;
			}
		}
	}
	return RW_FPDEC_ERR_KEY_MISMATCH;
}

#ifndef RW_FPDEC_SPAWN_TIMEOUT_MS
#define RW_FPDEC_SPAWN_TIMEOUT_MS 30000LL
#endif

static int64_t
rw_fpdec_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	return 0LL;
}

int64_t
rw_fpdec_spawn_deadline_ms(int64_t now_ms, int64_t timeout_ms)
{
	if (timeout_ms <= 0LL) {
		return now_ms;
	}
	if (now_ms > INT64_MAX - timeout_ms) {
		return INT64_MAX;
	}
	return now_ms + timeout_ms;
}

long
rw_fpdec_spawn_next_nap_ms(long cur_ms)
{
	if (cur_ms < 1L) {
		return 1L;
	}
	if (cur_ms < 5L) {
		return 5L;
	}
	return 20L;
}

bool
rw_fpdec_resign_should_abort_on_extract(int extract_rc)
{
	return extract_rc < 0;
}

static int
spawn_and_wait(const char *exe, char *const argv[], int stdout_fd)
{
	posix_spawn_file_actions_t fa;
	if (posix_spawn_file_actions_init(&fa) != 0) return -1;
	int devnull = open_retry("/dev/null", O_RDWR | O_CLOEXEC, 0);
	if (devnull < 0) {
		posix_spawn_file_actions_destroy(&fa);
		return -1;
	}
	if (posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO) != 0 ||
	    posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO) != 0 ||
	    posix_spawn_file_actions_adddup2(&fa, (stdout_fd >= 0) ? stdout_fd : devnull, STDOUT_FILENO) != 0) {
		posix_spawn_file_actions_destroy(&fa);
		close(devnull);
		return -1;
	}
	pid_t pid = -1;
#ifdef __APPLE__
	posix_spawnattr_t attr;
	if (posix_spawnattr_init(&attr) != 0) {
		posix_spawn_file_actions_destroy(&fa);
		close(devnull);
		return -1;
	}
	if (posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) != 0) {
		posix_spawnattr_destroy(&attr);
		posix_spawn_file_actions_destroy(&fa);
		close(devnull);
		return -1;
	}
	int sp = posix_spawn(&pid, exe, &fa, &attr, argv, environ);
	posix_spawnattr_destroy(&attr);
#else
	int sp = posix_spawn(&pid, exe, &fa, NULL, argv, environ);
#endif
	posix_spawn_file_actions_destroy(&fa);
	close(devnull);
	if (sp != 0 || pid <= 0) return -1;

	int status = 0;
	int64_t timeout_ms = (int64_t)RW_FPDEC_SPAWN_TIMEOUT_MS;
	int64_t start_ms = rw_fpdec_monotonic_ms();
	int64_t deadline_ms = rw_fpdec_spawn_deadline_ms(start_ms, timeout_ms);
	int64_t slept_ms = 0LL;
	long sleep_ms = 1L;
	for (;;) {
		pid_t wr = waitpid(pid, &status, WNOHANG);
		if (wr == pid) {
			break;
		}
		if (wr < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		int64_t now_ms = rw_fpdec_monotonic_ms();
		bool timed_out = (now_ms > 0LL && start_ms > 0LL && now_ms >= deadline_ms) ||
		    (timeout_ms <= 0LL) || (slept_ms >= timeout_ms);
		if (timed_out) {
			(void)kill(pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
			}
			return -1;
		}
		struct timespec nap;
		nap.tv_sec = 0;
		nap.tv_nsec = sleep_ms * 1000000L;
		(void)nanosleep(&nap, NULL);
		if (slept_ms <= INT64_MAX - (int64_t)sleep_ms) {
			slept_ms += (int64_t)sleep_ms;
		}
		sleep_ms = rw_fpdec_spawn_next_nap_ms(sleep_ms);
	}
	if (!WIFEXITED(status)) return -1;
	return WEXITSTATUS(status);
}

static const char *
resolve_ldid_path(const char *requested, char out_buf[PATH_MAX])
{
	if (requested == NULL || requested[0] == '\0') return NULL;
	if (access(requested, X_OK) == 0) return requested;
	if (access(RW_FPDEC_DEFAULT_LDID_PATH, X_OK) == 0) return RW_FPDEC_DEFAULT_LDID_PATH;
	if (access(RW_FPDEC_FALLBACK_LDID_PATH, X_OK) == 0) return RW_FPDEC_FALLBACK_LDID_PATH;
	DIR *d = opendir(RW_FPDEC_DEFAULT_APPS_ROOT);
	if (d != NULL) {
		static const char *const k_apps[] = { "TrollStore.app/ldid", "TrollFools.app/ldid" };
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.') continue;
			for (size_t i = 0u; i < 2u; i++) {
				int n = snprintf(out_buf, PATH_MAX, "%s/%s/%s",
				    RW_FPDEC_DEFAULT_APPS_ROOT, de->d_name, k_apps[i]);
				if (n > 0 && (size_t)n < PATH_MAX && access(out_buf, X_OK) == 0) {
					closedir(d);
					return out_buf;
				}
			}
		}
		closedir(d);
	}
	return requested;
}

static rw_fpdec_err_t
resign_preserving_entitlements(const char *ldid_path, const char *orig_path, const char *tmp_path)
{
	if (ldid_path == NULL || ldid_path[0] == '\0') return RW_FPDEC_OK;
	char resolved_buf[PATH_MAX];
	ldid_path = resolve_ldid_path(ldid_path, resolved_buf);
	if (ldid_path == NULL || access(ldid_path, X_OK) != 0) return RW_FPDEC_ERR_RESIGN;

	char ent_path[PATH_MAX];
	int en = snprintf(ent_path, sizeof(ent_path), "%s.ent.plist", tmp_path);
	if (en <= 0 || (size_t)en >= sizeof(ent_path)) return RW_FPDEC_ERR_BOUNDS;
	(void)unlink(ent_path);

	int ent_fd = open_retry(ent_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (ent_fd < 0) return RW_FPDEC_ERR_IO;

	char *e_argv[4] = { (char *)ldid_path, (char *)"-e", (char *)orig_path, NULL };
	int e_rc = spawn_and_wait(ldid_path, e_argv, ent_fd);
	close(ent_fd);

	/*
	 * Fail closed if ldid -e failed to spawn, crashed by signal, or timed out (e_rc < 0):
	 * prevents both 2x timeout stalls (60s) and silent entitlement stripping.
	 */
	if (rw_fpdec_resign_should_abort_on_extract(e_rc)) {
		(void)unlink(ent_path);
		return RW_FPDEC_ERR_RESIGN;
	}

	bool has_ent = false;
	if (e_rc == 0) {
		uint8_t *ebuf = NULL;
		size_t elen = 0u;
		if (read_file_strict(ent_path, 262144u, &ebuf, &elen) == RW_FPDEC_OK) {
			if (elen > 0u && ebuf != NULL) {
				/* Look for XML plist marker without requiring NUL inside file */
				char *sbuf = (char *)malloc(elen + 1u);
				if (sbuf != NULL) {
					memcpy(sbuf, ebuf, elen);
					sbuf[elen] = '\0';
					if (strstr(sbuf, "<plist") != NULL || strstr(sbuf, "<dict") != NULL) {
						has_ent = true;
					}
					free(sbuf);
				}
			}
			free(ebuf);
		}
	}

	int s_rc = -1;
	if (has_ent) {
		char s_flag[PATH_MAX + 4];
		int sn = snprintf(s_flag, sizeof(s_flag), "-S%s", ent_path);
		if (sn > 0 && (size_t)sn < sizeof(s_flag)) {
			char *s_argv[4] = { (char *)ldid_path, s_flag, (char *)tmp_path, NULL };
			s_rc = spawn_and_wait(ldid_path, s_argv, -1);
		}
	} else {
		char *s_argv[4] = { (char *)ldid_path, (char *)"-S", (char *)tmp_path, NULL };
		s_rc = spawn_and_wait(ldid_path, s_argv, -1);
	}
	(void)unlink(ent_path);
	return (s_rc == 0) ? RW_FPDEC_OK : RW_FPDEC_ERR_RESIGN;
}

static bool
slice_offset_is_encrypted(const rw_fpdec_macho_t *macho, uint64_t off, uint64_t len)
{
	if (len == 0ULL || off > UINT64_MAX - len) return false;
	uint64_t end = off + len;
	for (size_t i = 0u; i < macho->slice_count; i++) {
		const rw_fpdec_slice_t *sl = &macho->slices[i];
		if (sl->cryptid != 1u) continue;
		uint64_t c0 = sl->slice_offset + (uint64_t)sl->cryptoff;
		uint64_t c1 = c0 + (uint64_t)sl->cryptsize;
		if (off < c1 && end > c0) return true;
	}
	return false;
}

rw_fpdec_err_t
rw_fpdec_decrypt_file_atomic(const char *macho_path,
    const uint8_t *sinf_buf, size_t sinf_len,
    const uint8_t *supf_buf, size_t supf_len,
    const uint8_t *supf_v3_buf, size_t supf_v3_len,
    const rw_fpdec_cred_t *creds, size_t cred_count,
    const char *ldid_path, bool dry_run,
    uint64_t *pages_out, bool *unmatched_out)
{
	if (pages_out != NULL) *pages_out = 0ULL;
	if (unmatched_out != NULL) *unmatched_out = false;
	if (macho_path == NULL || sinf_buf == NULL || supf_buf == NULL) {
		return RW_FPDEC_ERR_INVALID_ARG;
	}

	int in_fd = open_retry(macho_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (in_fd < 0) return RW_FPDEC_ERR_IO;
	struct stat st;
	if (fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 32) {
		close(in_fd);
		return RW_FPDEC_ERR_IO;
	}
	uint64_t file_size = (uint64_t)st.st_size;
	mode_t target_mode = st.st_mode & (mode_t)0777u;

	rw_fpdec_macho_t macho;
	rw_fpdec_err_t err = rw_fpdec_parse_macho_fd(in_fd, file_size, &macho);
	if (err != RW_FPDEC_OK) {
		close(in_fd);
		return err;
	}
	if (macho.encrypted_count == 0u) {
		close(in_fd);
		return RW_FPDEC_ERR_NO_ENCRYPTED;
	}

	rw_fpdec_sinf_t sinf;
	err = rw_fpdec_parse_sinf(sinf_buf, sinf_len, &sinf);
	if (err != RW_FPDEC_OK) {
		close(in_fd);
		return err;
	}

	rw_fpdec_supf_t supf;
	err = rw_fpdec_parse_supf(supf_buf, supf_len, &supf);
	if (err != RW_FPDEC_OK) {
		close(in_fd);
		return err;
	}
	if (supf_v3_buf != NULL && supf_v3_len > 0u) {
		rw_fpdec_supf_t v3;
		err = rw_fpdec_parse_supf(supf_v3_buf, supf_v3_len, &v3);
		if (err != RW_FPDEC_OK) {
			close(in_fd);
			return err;
		}
		rw_fpdec_supf_t merged;
		err = rw_fpdec_validate_supf_pair(supf_v3_buf, &v3, supf_buf, &supf, &merged);
		if (err != RW_FPDEC_OK) {
			close(in_fd);
			return err;
		}
		supf = merged;
	}

	uint8_t work16[16];
	err = select_cred_for_sinf(creds, cred_count, &sinf, work16);
	if (err != RW_FPDEC_OK) {
		close(in_fd);
		if (err == RW_FPDEC_ERR_KEY_MISMATCH && unmatched_out != NULL) {
			*unmatched_out = true;
		}
		return err;
	}

	/* Verify every encrypted slice matches SUPF arch & optional v3 signature SHA-1 BEFORE creating tmp */
	uint64_t total_pages = 0ULL;
	for (size_t i = 0u; i < macho.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &macho.slices[i];
		if (sl->cryptid != 1u) continue;
		uint32_t want_pages = sl->cryptsize / RW_FPDEC_PAGE_SIZE;
		const rw_fpdec_supf_arch_t *arch = rw_fpdec_supf_find_arch(&supf, sl->cpu_type, sl->cpu_subtype);
		if (arch == NULL || arch->page_count != want_pages) {
			rw_fpdec_secure_zero(work16, sizeof(work16));
			close(in_fd);
			return RW_FPDEC_ERR_SUPF_MISMATCH;
		}
		err = validate_sig_binding_common(read_from_fd_cb, &in_fd, file_size, sl, arch);
		if (err != RW_FPDEC_OK) {
			rw_fpdec_secure_zero(work16, sizeof(work16));
			close(in_fd);
			return err;
		}
		total_pages += (uint64_t)want_pages;
	}

	if (dry_run) {
		rw_fpdec_secure_zero(work16, sizeof(work16));
		close(in_fd);
		if (pages_out != NULL) *pages_out = total_pages;
		return RW_FPDEC_OK;
	}

	char tmp_path[PATH_MAX];
	int out_fd = open_unique_temp_file(macho_path, "fpdec", tmp_path, 0600);
	if (out_fd < 0) {
		rw_fpdec_err_t oerr = (errno == ENAMETOOLONG) ? RW_FPDEC_ERR_BOUNDS : RW_FPDEC_ERR_IO;
		rw_fpdec_secure_zero(work16, sizeof(work16));
		close(in_fd);
		return oerr;
	}

	/* Step 1: Stream copy full file in heap-allocated 64 KB chunks (keeps thread stack lean on iOS) */
	const size_t copy_cap = 65536u;
	uint8_t *copy_buf = (uint8_t *)malloc(copy_cap);
	if (copy_buf == NULL) {
		err = RW_FPDEC_ERR_OOM;
		goto fail_cleanup;
	}
	uint64_t off = 0ULL;
	while (off < file_size) {
		uint64_t rem = file_size - off;
		size_t chunk = (rem > copy_cap) ? copy_cap : (size_t)rem;
		if (!slice_offset_is_encrypted(&macho, off, chunk)) {
			if (pread_exact(in_fd, copy_buf, chunk, off) != 0 ||
			    pwrite_exact(out_fd, copy_buf, chunk, off) != 0) {
				free(copy_buf);
				err = RW_FPDEC_ERR_IO;
				goto fail_cleanup;
			}
		} else {
			/* Copy in 4 KB granularity so non-encrypted prefix/suffix around encrypted boundary are intact */
			uint64_t sub = off;
			uint64_t sub_end = off + chunk;
			while (sub < sub_end) {
				size_t step = (size_t)((sub_end - sub > RW_FPDEC_PAGE_SIZE)
				    ? RW_FPDEC_PAGE_SIZE : (sub_end - sub));
				if (!slice_offset_is_encrypted(&macho, sub, step)) {
					if (pread_exact(in_fd, copy_buf, step, sub) != 0 ||
					    pwrite_exact(out_fd, copy_buf, step, sub) != 0) {
						free(copy_buf);
						err = RW_FPDEC_ERR_IO;
						goto fail_cleanup;
					}
				}
				sub += step;
			}
		}
		off += chunk;
	}
	free(copy_buf);

	/* Step 2: Stream-decrypt each 4 KB encrypted page + zero LC_ENCRYPTION_INFO_64.cryptid */
	rw_fpdec_ecb_ctx_t ecb;
	if (rw_fpdec_ecb_init(&ecb, work16) != 0) {
		err = RW_FPDEC_ERR_CRYPTO;
		goto fail_cleanup;
	}
	rw_fpdec_secure_zero(work16, sizeof(work16));

	uint8_t page_key[16];
	uint8_t cipher_page[RW_FPDEC_PAGE_SIZE];
	uint8_t plain_page[RW_FPDEC_PAGE_SIZE];
	uint8_t zero4[4] = { 0u, 0u, 0u, 0u };

	for (size_t i = 0u; i < macho.slice_count; i++) {
		const rw_fpdec_slice_t *sl = &macho.slices[i];
		if (sl->cryptid != 1u) continue;
		const rw_fpdec_supf_arch_t *arch = rw_fpdec_supf_find_arch(&supf, sl->cpu_type, sl->cpu_subtype);
		if (arch == NULL) {
			rw_fpdec_secure_zero(page_key, sizeof(page_key));
			rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
			rw_fpdec_ecb_free(&ecb);
			err = RW_FPDEC_ERR_SUPF_MISMATCH;
			goto fail_cleanup;
		}
		for (uint32_t p = 0u; p < arch->page_count; p++) {
			const uint8_t *rec = supf_buf + arch->records_offset + (size_t)p * 32u;
			uint64_t page_off = sl->slice_offset + (uint64_t)sl->cryptoff +
			    (uint64_t)p * (uint64_t)RW_FPDEC_PAGE_SIZE;
			if (pread_exact(in_fd, cipher_page, RW_FPDEC_PAGE_SIZE, page_off) != 0) {
				rw_fpdec_secure_zero(page_key, sizeof(page_key));
				rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
				rw_fpdec_ecb_free(&ecb);
				err = RW_FPDEC_ERR_IO;
				goto fail_cleanup;
			}
			if (derive_page_key_with_ctx(rec, page_off, &ecb, page_key) != 0 ||
			    rw_fpdec_aes128_cbc_decrypt(page_key, rec + 16u,
			        cipher_page, plain_page, RW_FPDEC_PAGE_SIZE) != 0) {
				rw_fpdec_secure_zero(page_key, sizeof(page_key));
				rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
				rw_fpdec_ecb_free(&ecb);
				err = RW_FPDEC_ERR_CRYPTO;
				goto fail_cleanup;
			}
			if (pwrite_exact(out_fd, plain_page, RW_FPDEC_PAGE_SIZE, page_off) != 0) {
				rw_fpdec_secure_zero(page_key, sizeof(page_key));
				rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
				rw_fpdec_ecb_free(&ecb);
				err = RW_FPDEC_ERR_IO;
				goto fail_cleanup;
			}
		}
		if (pwrite_exact(out_fd, zero4, sizeof(zero4), sl->cryptid_file_offset) != 0) {
			rw_fpdec_secure_zero(page_key, sizeof(page_key));
			rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
			rw_fpdec_ecb_free(&ecb);
			err = RW_FPDEC_ERR_IO;
			goto fail_cleanup;
		}
	}
	rw_fpdec_secure_zero(page_key, sizeof(page_key));
	rw_fpdec_secure_zero(plain_page, sizeof(plain_page));
	rw_fpdec_ecb_free(&ecb);

	if (fsync_retry(out_fd) != 0) {
		err = RW_FPDEC_ERR_IO;
		goto fail_cleanup;
	}

	/* Step 3: Preserve entitlements & ad-hoc resign via ldid BEFORE applying final mode & atomic rename.
	 * Keeping tmp_path mode 0600 until resign completes lets ldid update read-only (0444/0555) binaries safely. */
	if (ldid_path != NULL && ldid_path[0] != '\0') {
		close(out_fd);
		out_fd = -1;
		close(in_fd);
		in_fd = -1;

		err = resign_preserving_entitlements(ldid_path, macho_path, tmp_path);
		if (err != RW_FPDEC_OK) {
			(void)unlink(tmp_path);
			return err;
		}
		int rfd = open_retry(tmp_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (rfd < 0) {
			(void)unlink(tmp_path);
			return RW_FPDEC_ERR_IO;
		}
		struct stat rst;
		if (fstat(rfd, &rst) != 0 || !S_ISREG(rst.st_mode)) {
			close(rfd);
			(void)unlink(tmp_path);
			return RW_FPDEC_ERR_UNSAFE_PATH;
		}
		if (fchown(rfd, st.st_uid, st.st_gid) != 0) {
			/* Best-effort ownership preservation when running non-root */
		}
		(void)fchmod(rfd, target_mode);
		if (fsync_retry(rfd) != 0) {
			close(rfd);
			(void)unlink(tmp_path);
			return RW_FPDEC_ERR_IO;
		}
		close(rfd);
	} else {
		if (fchown(out_fd, st.st_uid, st.st_gid) != 0) {
			/* Best-effort ownership preservation when running non-root */
		}
		(void)fchmod(out_fd, target_mode);
		if (fsync_retry(out_fd) != 0) {
			err = RW_FPDEC_ERR_IO;
			goto fail_cleanup;
		}
		close(out_fd);
		out_fd = -1;
		close(in_fd);
		in_fd = -1;
	}

	/* Step 4: Atomic rename -> brand new inode invalidates XNU cs_blobs cache */
	if (rename(tmp_path, macho_path) != 0) {
		(void)unlink(tmp_path);
		return RW_FPDEC_ERR_IO;
	}
	if (pages_out != NULL) *pages_out = total_pages;
	return RW_FPDEC_OK;

fail_cleanup:
	rw_fpdec_secure_zero(work16, sizeof(work16));
	if (out_fd >= 0) close(out_fd);
	if (in_fd >= 0) close(in_fd);
	(void)unlink(tmp_path);
	return err;
}

/* ============================================================================
 * CLI, Credential Store, Manifest.plist + Recursive Bundle Scanner
 * ============================================================================ */

#ifndef RW_FPDEC_LIBRARY_ONLY

static DIR *
opendir_nofollow_cloexec(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return NULL;
	}
	int dfd = open_retry(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
	if (dfd < 0) {
		return NULL;
	}
	DIR *d = fdopendir(dfd);
	if (d == NULL) {
		close(dfd);
		return NULL;
	}
	return d;
}

static bool
ends_with(const char *s, const char *suf)
{
	size_t sl = strlen(s);
	size_t fl = strlen(suf);
	return sl >= fl && strcmp(s + (sl - fl), suf) == 0;
}

static bool
ends_with_ci(const char *s, const char *suf)
{
	size_t sl = strlen(s);
	size_t fl = strlen(suf);
	if (sl < fl) return false;
	for (size_t i = 0u; i < fl; i++) {
		int a = tolower((unsigned char)s[sl - fl + i]);
		int b = tolower((unsigned char)suf[i]);
		if (a != b) return false;
	}
	return true;
}

static bool
path_within_root(const char *root_real, const char *cand_real)
{
	size_t rlen = strlen(root_real);
	if (strncmp(cand_real, root_real, rlen) != 0) return false;
	return cand_real[rlen] == '\0' || cand_real[rlen] == '/';
}

static bool
verify_regular_inside_root(const char *root_real, const char *path)
{
	struct stat lst;
	if (lstat(path, &lst) != 0 || S_ISLNK(lst.st_mode) || !S_ISREG(lst.st_mode)) {
		return false;
	}
	char rbuf[PATH_MAX];
	if (realpath(path, rbuf) == NULL) return false;
	return path_within_root(root_real, rbuf);
}

static void
json_print_escaped(FILE *fp, const char *s)
{
	fputc('"', fp);
	if (s != NULL) {
		for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
			if (*p == '"') fputs("\\\"", fp);
			else if (*p == '\\') fputs("\\\\", fp);
			else if (*p == '\n') fputs("\\n", fp);
			else if (*p == '\r') fputs("\\r", fp);
			else if (*p == '\t') fputs("\\t", fp);
			else if (*p < 0x20u) fprintf(fp, "\\u%04x", (unsigned)*p);
			else fputc((int)*p, fp);
		}
	}
	fputc('"', fp);
}

static void
sanitize_basename(const char *path, char *out, size_t cap)
{
	const char *base = strrchr(path, '/');
	base = (base != NULL) ? (base + 1) : path;
	size_t o = 0u;
	for (size_t i = 0u; base[i] != '\0' && o + 1u < cap; i++) {
		unsigned char c = (unsigned char)base[i];
		if (c >= 0x20u && c < 0x7fu && c != '"' && c != '\\') {
			out[o++] = (char)c;
		}
	}
	out[o] = '\0';
}

static rw_fpdec_err_t
load_single_cred_file(const char *path, rw_fpdec_cred_t *out)
{
	uint8_t *buf = NULL;
	size_t len = 0u;
	rw_fpdec_err_t err = read_file_strict(path, RW_FPDEC_MAX_CRED_BYTES, &buf, &len);
	if (err != RW_FPDEC_OK) return err;
	err = rw_fpdec_parse_cred(buf, len, out);
	rw_fpdec_secure_zero(buf, len);
	free(buf);
	if (err != RW_FPDEC_OK) return err;

	sanitize_basename(path, out->source_name, sizeof(out->source_name));
	/* If model didn't embed a selector, check if filename starts with <8hex>[:_-]<8hex>[._-]? */
	if (!out->has_selector && strlen(out->source_name) >= 17u) {
		char sel_try[18];
		memcpy(sel_try, out->source_name, 17u);
		sel_try[17] = '\0';
		uint32_t u = 0u, k = 0u;
		if (rw_fpdec_parse_selector_str(sel_try, &u, &k) &&
		    (out->source_name[17] == '.' || out->source_name[17] == '\0' ||
		     out->source_name[17] == '-' || out->source_name[17] == '_')) {
			out->has_selector = true;
			out->user_id = u;
			out->key_id = k;
		}
	}
	return RW_FPDEC_OK;
}

static size_t
load_cred_dir(const char *dir_path, rw_fpdec_cred_t *creds, size_t max_creds)
{
	if (dir_path == NULL || creds == NULL || max_creds == 0u) return 0u;
	struct stat dst;
	if (lstat(dir_path, &dst) != 0 || S_ISLNK(dst.st_mode) || !S_ISDIR(dst.st_mode)) {
		return 0u;
	}
	DIR *d = opendir_nofollow_cloexec(dir_path);
	if (d == NULL) return 0u;
	size_t loaded = 0u;
	struct dirent *de;
	while ((de = readdir(d)) != NULL && loaded < max_creds) {
		if (de->d_name[0] == '.') continue;
		if (ends_with_ci(de->d_name, ".tmp")) continue;
		if (!(ends_with_ci(de->d_name, ".cred") || ends_with_ci(de->d_name, ".bin") ||
		      ends_with_ci(de->d_name, ".hex") || ends_with_ci(de->d_name, ".fpsenr2") ||
		      ends_with_ci(de->d_name, ".fpsenr1") || ends_with_ci(de->d_name, ".model"))) {
			continue;
		}
		char full[PATH_MAX];
		int n = snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(full)) continue;
		if (load_single_cred_file(full, &creds[loaded]) == RW_FPDEC_OK) {
			loaded++;
		}
	}
	closedir(d);
	return loaded;
}

typedef struct {
	char bin_path[PATH_MAX];
	char supf_v5_path[PATH_MAX];
	char supf_v3_path[PATH_MAX];
	char sinf_path[PATH_MAX];
} bundle_target_t;

typedef struct {
	bundle_target_t *items;
	size_t count;
	size_t cap;
} target_list_t;

static void
target_list_free(target_list_t *tl)
{
	free(tl->items);
	tl->items = NULL;
	tl->count = 0u;
	tl->cap = 0u;
}

static bool
target_list_contains(const target_list_t *tl, const char *bin_path)
{
	for (size_t i = 0u; i < tl->count; i++) {
		if (strcmp(tl->items[i].bin_path, bin_path) == 0) return true;
	}
	return false;
}

static rw_fpdec_err_t
target_list_push(target_list_t *tl, const bundle_target_t *item)
{
	if (target_list_contains(tl, item->bin_path)) return RW_FPDEC_OK;
	if (tl->count == tl->cap) {
		size_t ncap = (tl->cap == 0u) ? 16u : (tl->cap * 2u);
		if (ncap > 2048u) return RW_FPDEC_ERR_BOUNDS;
		bundle_target_t *ni = (bundle_target_t *)realloc(tl->items, ncap * sizeof(*ni));
		if (ni == NULL) return RW_FPDEC_ERR_OOM;
		tl->items = ni;
		tl->cap = ncap;
	}
	tl->items[tl->count++] = *item;
	return RW_FPDEC_OK;
}

static bool
find_enclosing_app_sinf(const char *root_real, const char *bundle_dir, char out[PATH_MAX])
{
	char cur[PATH_MAX];
	if (strlen(bundle_dir) >= sizeof(cur)) return false;
	strcpy(cur, bundle_dir);

	for (unsigned depth = 0u; depth < 12u; depth++) {
		if (!path_within_root(root_real, cur)) break;
		if (ends_with(cur, ".app")) {
			char sc_dir[PATH_MAX];
			int n = snprintf(sc_dir, sizeof(sc_dir), "%s/SC_Info", cur);
			if (n > 0 && (size_t)n < sizeof(sc_dir)) {
				const char *base = strrchr(cur, '/');
				base = base ? base + 1 : cur;
				size_t stem_len = strlen(base) - 4u; /* strip .app */
				char pref[PATH_MAX];
				if (stem_len > 0u && stem_len < 240u) {
					int pn = snprintf(pref, sizeof(pref), "%s/%.*s.sinf",
					    sc_dir, (int)stem_len, base);
					if (pn > 0 && (size_t)pn < sizeof(pref) &&
					    verify_regular_inside_root(root_real, pref)) {
						strcpy(out, pref);
						return true;
					}
					pn = snprintf(pref, sizeof(pref), "%s/%.*s.v4.sinf",
					    sc_dir, (int)stem_len, base);
					if (pn > 0 && (size_t)pn < sizeof(pref) &&
					    verify_regular_inside_root(root_real, pref)) {
						strcpy(out, pref);
						return true;
					}
				}
				DIR *d = opendir_nofollow_cloexec(sc_dir);
				if (d != NULL) {
					char any_v4[PATH_MAX] = "";
					struct dirent *de;
					while ((de = readdir(d)) != NULL) {
						if (!ends_with(de->d_name, ".sinf")) continue;
						char cand[PATH_MAX];
						int cn = snprintf(cand, sizeof(cand), "%s/%s", sc_dir, de->d_name);
						if (cn <= 0 || (size_t)cn >= sizeof(cand)) continue;
						if (!verify_regular_inside_root(root_real, cand)) continue;
						if (!ends_with(de->d_name, ".v4.sinf")) {
							strcpy(out, cand);
							closedir(d);
							return true;
						} else if (any_v4[0] == '\0') {
							strcpy(any_v4, cand);
						}
					}
					closedir(d);
					if (any_v4[0] != '\0') {
						strcpy(out, any_v4);
						return true;
					}
				}
			}
		}
		if (strcmp(cur, root_real) == 0) break;
		char *slash = strrchr(cur, '/');
		if (slash == NULL || slash == cur) break;
		*slash = '\0';
	}
	return false;
}

static rw_fpdec_err_t
register_bundle_target(const char *root_real, const char *parent_dir, const char *stem,
    target_list_t *tl)
{
	if (stem[0] == '\0' || strchr(stem, '/') != NULL || strcmp(stem, ".") == 0 || strcmp(stem, "..") == 0) {
		return RW_FPDEC_ERR_UNSAFE_PATH;
	}
	bundle_target_t *t = (bundle_target_t *)calloc(1u, sizeof(*t));
	if (t == NULL) {
		return RW_FPDEC_ERR_OOM;
	}
	rw_fpdec_err_t rc = RW_FPDEC_OK;

	int n = snprintf(t->bin_path, sizeof(t->bin_path), "%s/%s", parent_dir, stem);
	if (n <= 0 || (size_t)n >= sizeof(t->bin_path)) {
		rc = RW_FPDEC_ERR_BOUNDS;
		goto out;
	}
	if (!verify_regular_inside_root(root_real, t->bin_path)) {
		goto out; /* skip missing/symlink non-regular entry */
	}

	char cand[PATH_MAX];
	int n5 = snprintf(cand, sizeof(cand), "%s/SC_Info/%s.v5.supf", parent_dir, stem);
	if (n5 > 0 && (size_t)n5 < sizeof(cand) && verify_regular_inside_root(root_real, cand)) {
		strcpy(t->supf_v5_path, cand);
	}
	int n3 = snprintf(cand, sizeof(cand), "%s/SC_Info/%s.supf", parent_dir, stem);
	if (n3 > 0 && (size_t)n3 < sizeof(cand) && verify_regular_inside_root(root_real, cand)) {
		strcpy(t->supf_v3_path, cand);
	}
	if (t->supf_v5_path[0] == '\0' && t->supf_v3_path[0] == '\0') {
		goto out;
	}

	/* Locate adjacent SINF first, then enclosing <App>.app/SC_Info/<App>.sinf */
	bool found_sinf = false;
	if (t->supf_v5_path[0] != '\0') {
		int ns1 = snprintf(cand, sizeof(cand), "%s/SC_Info/%s.v4.sinf", parent_dir, stem);
		if (ns1 > 0 && (size_t)ns1 < sizeof(cand) && verify_regular_inside_root(root_real, cand)) {
			strcpy(t->sinf_path, cand);
			found_sinf = true;
		}
	}
	if (!found_sinf) {
		int ns2 = snprintf(cand, sizeof(cand), "%s/SC_Info/%s.sinf", parent_dir, stem);
		if (ns2 > 0 && (size_t)ns2 < sizeof(cand) && verify_regular_inside_root(root_real, cand)) {
			strcpy(t->sinf_path, cand);
			found_sinf = true;
		}
	}
	if (!found_sinf) {
		int ns1 = snprintf(cand, sizeof(cand), "%s/SC_Info/%s.v4.sinf", parent_dir, stem);
		if (ns1 > 0 && (size_t)ns1 < sizeof(cand) && verify_regular_inside_root(root_real, cand)) {
			strcpy(t->sinf_path, cand);
			found_sinf = true;
		}
	}
	if (!found_sinf && !find_enclosing_app_sinf(root_real, parent_dir, t->sinf_path)) {
		goto out;
	}

	rc = target_list_push(tl, t);
out:
	free(t);
	return rc;
}

static void
xml_unescape_copy(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
	size_t o = 0u;
	for (size_t i = 0u; i < src_len && o + 1u < dst_cap; ) {
		if (src[i] == '&') {
			if (i + 5u <= src_len && memcmp(src + i, "&amp;", 5u) == 0) { dst[o++] = '&'; i += 5u; continue; }
			if (i + 4u <= src_len && memcmp(src + i, "&lt;", 4u) == 0) { dst[o++] = '<'; i += 4u; continue; }
			if (i + 4u <= src_len && memcmp(src + i, "&gt;", 4u) == 0) { dst[o++] = '>'; i += 4u; continue; }
			if (i + 6u <= src_len && memcmp(src + i, "&quot;", 6u) == 0) { dst[o++] = '"'; i += 6u; continue; }
			if (i + 6u <= src_len && memcmp(src + i, "&apos;", 6u) == 0) { dst[o++] = '\''; i += 6u; continue; }
		}
		dst[o++] = src[i++];
	}
	dst[o] = '\0';
}

static rw_fpdec_err_t
parse_manifest_plist_targets(const char *root_real, target_list_t *tl)
{
	char mpath[PATH_MAX];
	int mn = snprintf(mpath, sizeof(mpath), "%s/SC_Info/Manifest.plist", root_real);
	if (mn <= 0 || (size_t)mn >= sizeof(mpath)) return RW_FPDEC_ERR_BOUNDS;
	if (!verify_regular_inside_root(root_real, mpath)) return RW_FPDEC_OK;

	uint8_t *raw = NULL;
	size_t rlen = 0u;
	if (read_file_strict(mpath, 524288u, &raw, &rlen) != RW_FPDEC_OK || rlen == 0u || raw == NULL) {
		free(raw);
		return RW_FPDEC_OK;
	}
	char *xml = (char *)malloc(rlen + 1u);
	if (xml == NULL) {
		free(raw);
		return RW_FPDEC_ERR_OOM;
	}
	memcpy(xml, raw, rlen);
	xml[rlen] = '\0';
	free(raw);

	static const char *const k_keys[2] = {
		"<key>SinfPaths</key>",
		"<key>SinfReplicationPaths</key>",
	};
	for (size_t ki = 0u; ki < 2u; ki++) {
		const char *kp = strstr(xml, k_keys[ki]);
		if (kp == NULL) continue;
		const char *after_k = kp + strlen(k_keys[ki]);
		const char *next_k = strstr(after_k, "<key>");
		const char *ap = strstr(after_k, "<array>");
		if (ap == NULL || (next_k != NULL && next_k < ap)) continue;
		const char *ae = strstr(ap, "</array>");
		if (ae == NULL) continue;
		const char *p = ap + 7;
		while (p < ae) {
			const char *sp = strstr(p, "<string>");
			if (sp == NULL || sp >= ae) break;
			sp += 8;
			const char *se = strstr(sp, "</string>");
			if (se == NULL || se > ae) break;
			char rel[PATH_MAX];
			xml_unescape_copy(sp, (size_t)(se - sp), rel, sizeof(rel));
			if (!rw_fpdec_relpath_safe(rel)) {
				free(xml);
				return RW_FPDEC_ERR_UNSAFE_PATH;
			}
			/* Expect ...SC_Info/<stem>.sinf or SC_Info/<stem>.sinf */
			const char *sc = strstr(rel, "/SC_Info/");
			const char *fname = NULL;
			char parent_dir[PATH_MAX];
			if (sc != NULL) {
				fname = sc + 9;
				int dn = snprintf(parent_dir, sizeof(parent_dir), "%s/%.*s",
				    root_real, (int)(sc - rel), rel);
				if (dn <= 0 || (size_t)dn >= sizeof(parent_dir)) {
					free(xml);
					return RW_FPDEC_ERR_BOUNDS;
				}
			} else if (strncmp(rel, "SC_Info/", 8u) == 0) {
				fname = rel + 8;
				int dn = snprintf(parent_dir, sizeof(parent_dir), "%s", root_real);
				if (dn <= 0 || (size_t)dn >= sizeof(parent_dir)) {
					free(xml);
					return RW_FPDEC_ERR_BOUNDS;
				}
			}
			if (fname != NULL && ends_with(fname, ".sinf") && strchr(fname, '/') == NULL) {
				char stem[256];
				size_t slen = strlen(fname) - 5u;
				if (slen > 0u && slen < sizeof(stem)) {
					memcpy(stem, fname, slen);
					stem[slen] = '\0';
					rw_fpdec_err_t rerr = register_bundle_target(root_real, parent_dir, stem, tl);
					if (rerr != RW_FPDEC_OK) {
						free(xml);
						return rerr;
					}
				}
			}
			p = se + 9;
		}
	}
	free(xml);
	return RW_FPDEC_OK;
}

static rw_fpdec_err_t
walk_bundle_dir_recursive(const char *root_real, const char *cur_dir, unsigned depth,
    bool parent_is_container_list, target_list_t *tl)
{
	if (depth > 6u) return RW_FPDEC_OK;
	struct stat dst;
	if (lstat(cur_dir, &dst) != 0 || S_ISLNK(dst.st_mode) || !S_ISDIR(dst.st_mode)) {
		return RW_FPDEC_OK;
	}
	char cur_real[PATH_MAX];
	if (realpath(cur_dir, cur_real) == NULL || !path_within_root(root_real, cur_real)) {
		return RW_FPDEC_ERR_UNSAFE_PATH;
	}
	DIR *d = opendir_nofollow_cloexec(cur_real);
	if (d == NULL) return RW_FPDEC_OK;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		if (strcmp(de->d_name, "__MACOSX") == 0) continue;
#ifdef DT_DIR
		if (de->d_type != DT_UNKNOWN && de->d_type != DT_DIR) continue;
#endif
		bool is_sc_info = (strcmp(de->d_name, "SC_Info") == 0);
		if (!is_sc_info && !rw_fpdec_should_descend_dir(parent_is_container_list, de->d_name)) continue;

		char child[PATH_MAX];
		int n = snprintf(child, sizeof(child), "%s/%s", cur_real, de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(child)) continue;
		struct stat cst;
		if (lstat(child, &cst) != 0 || S_ISLNK(cst.st_mode)) continue;
		if (!S_ISDIR(cst.st_mode)) continue;

		if (is_sc_info) {
			DIR *sd = opendir_nofollow_cloexec(child);
			if (sd != NULL) {
				struct dirent *sde;
				while ((sde = readdir(sd)) != NULL) {
					size_t stem_len = 0u;
					if (ends_with(sde->d_name, ".v5.supf")) {
						stem_len = strlen(sde->d_name) - 8u;
					} else if (ends_with(sde->d_name, ".supf")) {
						stem_len = strlen(sde->d_name) - 5u;
					}
					if (stem_len == 0u || stem_len >= 256u) continue;
					char stem[256];
					memcpy(stem, sde->d_name, stem_len);
					stem[stem_len] = '\0';
					rw_fpdec_err_t rerr = register_bundle_target(root_real, cur_real, stem, tl);
					if (rerr != RW_FPDEC_OK) {
						closedir(sd);
						closedir(d);
						return rerr;
					}
				}
				closedir(sd);
			}
		} else {
			rw_fpdec_err_t werr = walk_bundle_dir_recursive(
			    root_real, child, depth + 1u, rw_fpdec_is_container_list_dir(de->d_name), tl);
			if (werr != RW_FPDEC_OK) {
				closedir(d);
				return werr;
			}
		}
	}
	closedir(d);
	return RW_FPDEC_OK;
}

static rw_fpdec_err_t
discover_bundle_targets(const char *bundle_path, char root_real[PATH_MAX], target_list_t *tl)
{
	struct stat bst;
	if (lstat(bundle_path, &bst) != 0 || S_ISLNK(bst.st_mode) || !S_ISDIR(bst.st_mode)) {
		return RW_FPDEC_ERR_UNSAFE_PATH;
	}
	if (realpath(bundle_path, root_real) == NULL) return RW_FPDEC_ERR_IO;
	rw_fpdec_err_t err = parse_manifest_plist_targets(root_real, tl);
	if (err != RW_FPDEC_OK) return err;
	return walk_bundle_dir_recursive(root_real, root_real, 0u, false, tl);
}

typedef struct {
	uint32_t remaining_cryptid1;
	uint32_t skipped_no_supf;
	char first_remaining_rel[512];
	char first_skipped_no_supf_rel[512];
} bundle_audit_t;

typedef struct {
	dev_t dev;
	ino_t ino;
} audit_dir_id_t;

static bool
is_non_macho_asset_name(const char *name)
{
	if (name == NULL) return true;
	static const char *const k_skip_exts[] = {
		".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg",
		".plist", ".strings", ".nib", ".storyboardc", ".car",
		".json", ".txt", ".xml", ".html", ".css", ".js",
		".ttf", ".otf", ".woff", ".woff2",
		".mp3", ".mp4", ".m4a", ".wav", ".aac", ".caf",
		".pdf", ".zip", ".gz", ".bz2", ".xz",
		".cer", ".der", ".pem", ".mobileprovision",
		".sinf", ".supf", ".supp", ".supx",
		".mom", ".omo", ".sqlite", ".db", ".lrc", ".svga", ".pag", ".lua",
	};
	for (size_t i = 0u; i < sizeof(k_skip_exts) / sizeof(k_skip_exts[0]); i++) {
		if (ends_with_ci(name, k_skip_exts[i])) return true;
	}
	return false;
}

static bool
is_arm64_or_fat_magic4(const uint8_t m[4])
{
	return memcmp(m, "\xcf\xfa\xed\xfe", 4u) == 0 ||
	       memcmp(m, "\xca\xfe\xba\xbe", 4u) == 0 ||
	       memcmp(m, "\xca\xfe\xba\xbf", 4u) == 0;
}

static bool
has_adjacent_supf(const char *root_real, const char *parent_dir, const char *fname)
{
	char *cand = (char *)malloc(PATH_MAX);
	if (cand == NULL) return false;
	bool found = false;
	int n5 = snprintf(cand, PATH_MAX, "%s/SC_Info/%s.v5.supf", parent_dir, fname);
	if (n5 > 0 && (size_t)n5 < PATH_MAX && verify_regular_inside_root(root_real, cand)) {
		found = true;
	}
	if (!found) {
		int n3 = snprintf(cand, PATH_MAX, "%s/SC_Info/%s.supf", parent_dir, fname);
		if (n3 > 0 && (size_t)n3 < PATH_MAX && verify_regular_inside_root(root_real, cand)) {
			found = true;
		}
	}
	free(cand);
	return found;
}

static void
audit_record_first_rel(char dst[512], const char *bundle_prefix, const char *rel)
{
	if (dst[0] != '\0' || rel == NULL) return;
	if (bundle_prefix != NULL && bundle_prefix[0] != '\0') {
		snprintf(dst, 512u, "%s/%s", bundle_prefix, rel);
	} else {
		snprintf(dst, 512u, "%s", rel);
	}
}

static void
audit_bundle_remaining_rec(const char *root_real, const char *cur_dir, unsigned depth,
    audit_dir_id_t *ancestors, size_t anc_count, const target_list_t *tl,
    const char *bundle_prefix, bundle_audit_t *audit)
{
	if (audit == NULL || depth > 10u || anc_count >= 12u) return;
	struct stat dst;
	if (lstat(cur_dir, &dst) != 0 || S_ISLNK(dst.st_mode) || !S_ISDIR(dst.st_mode)) {
		return;
	}
	for (size_t i = 0u; i < anc_count; i++) {
		if (ancestors[i].dev == dst.st_dev && ancestors[i].ino == dst.st_ino) {
			return; /* guard against directory cycles */
		}
	}
	ancestors[anc_count].dev = dst.st_dev;
	ancestors[anc_count].ino = dst.st_ino;

	char *cur_real = (char *)malloc(PATH_MAX);
	char *child = (char *)malloc(PATH_MAX);
	if (cur_real == NULL || child == NULL) {
		free(child);
		free(cur_real);
		return;
	}
	if (realpath(cur_dir, cur_real) == NULL || !path_within_root(root_real, cur_real)) {
		free(child);
		free(cur_real);
		return;
	}
	DIR *d = opendir_nofollow_cloexec(cur_real);
	if (d == NULL) {
		free(child);
		free(cur_real);
		return;
	}
	size_t root_len = strlen(root_real);
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		if (strcmp(de->d_name, "__MACOSX") == 0 ||
		    strcmp(de->d_name, "SC_Info") == 0 ||
		    strcmp(de->d_name, "_CodeSignature") == 0) {
			continue;
		}
		int n = snprintf(child, PATH_MAX, "%s/%s", cur_real, de->d_name);
		if (n <= 0 || (size_t)n >= PATH_MAX) continue;
		struct stat cst;
		if (lstat(child, &cst) != 0 || S_ISLNK(cst.st_mode)) continue;
		if (S_ISDIR(cst.st_mode)) {
			audit_bundle_remaining_rec(root_real, child, depth + 1u,
			    ancestors, anc_count + 1u, tl, bundle_prefix, audit);
			continue;
		}
		if (!S_ISREG(cst.st_mode) || cst.st_size < 64) continue;
		if (is_non_macho_asset_name(de->d_name)) continue;

		int fd = open_retry(child, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd < 0) continue;
		struct stat fst;
		uint8_t magic4[4];
		bool maybe_macho = (fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode) && fst.st_size >= 64 &&
		    pread_exact(fd, magic4, sizeof(magic4), 0ULL) == 0 &&
		    is_arm64_or_fat_magic4(magic4));
		if (!maybe_macho) {
			close(fd);
			continue;
		}
		rw_fpdec_macho_t macho;
		rw_fpdec_err_t merr = rw_fpdec_parse_macho_fd(fd, (uint64_t)fst.st_size, &macho);
		close(fd);
		if (merr != RW_FPDEC_OK || macho.encrypted_count == 0u) continue;

		audit->remaining_cryptid1++;
		const char *rel = child;
		if (strncmp(child, root_real, root_len) == 0) {
			rel = child + root_len;
			if (*rel == '/') rel++;
		}
		audit_record_first_rel(audit->first_remaining_rel, bundle_prefix, rel);

		if (!target_list_contains(tl, child) && !has_adjacent_supf(root_real, cur_real, de->d_name)) {
			audit->skipped_no_supf++;
			audit_record_first_rel(audit->first_skipped_no_supf_rel, bundle_prefix, rel);
		}
	}
	closedir(d);
	free(child);
	free(cur_real);
}

static rw_fpdec_err_t
process_bundle(const char *bundle_path, const rw_fpdec_cred_t *creds, size_t cred_count,
    const char *ldid_path, bool dry_run, rw_fpdec_stats_t *stats,
    bool emit_items_json, bool *first_item_flag,
    bundle_audit_t *audit_out, const char *audit_prefix, bool force_audit)
{
	char root_real[PATH_MAX];
	target_list_t tl;
	memset(&tl, 0, sizeof(tl));
	rw_fpdec_err_t err = discover_bundle_targets(bundle_path, root_real, &tl);
	if (err != RW_FPDEC_OK) {
		target_list_free(&tl);
		stats->errors++;
		return err;
	}
	stats->bundles_scanned++;
	bool any_decrypted_in_bundle = false;
	uint32_t prev_unmatched = stats->binaries_unmatched;
	rw_fpdec_err_t worst_err = RW_FPDEC_OK;

	for (size_t i = 0u; i < tl.count; i++) {
		const bundle_target_t *t = &tl.items[i];
		stats->binaries_inspected++;

		int fd = open_retry(t->bin_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd < 0) {
			stats->errors++;
			worst_err = RW_FPDEC_ERR_IO;
			continue;
		}
		struct stat st;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 32) {
			close(fd);
			continue;
		}
		rw_fpdec_macho_t macho;
		rw_fpdec_err_t merr = rw_fpdec_parse_macho_fd(fd, (uint64_t)st.st_size, &macho);
		close(fd);
		if (merr != RW_FPDEC_OK) {
			continue;
		}
		if (macho.encrypted_count == 0u) {
			stats->binaries_already_clear++;
			continue;
		}
		stats->binaries_encrypted++;

		uint8_t *sinf_buf = NULL, *supf_buf = NULL, *v3_buf = NULL;
		size_t sinf_len = 0u, supf_len = 0u, v3_len = 0u;
		rw_fpdec_err_t rerr = read_file_strict(t->sinf_path, RW_FPDEC_MAX_SINF_BYTES, &sinf_buf, &sinf_len);
		if (rerr != RW_FPDEC_OK) {
			stats->errors++;
			worst_err = rerr;
			continue;
		}

		const char *primary_supf = (t->supf_v5_path[0] != '\0') ? t->supf_v5_path : t->supf_v3_path;
		rerr = read_file_strict(primary_supf, RW_FPDEC_MAX_SUPF_BYTES, &supf_buf, &supf_len);
		if (rerr != RW_FPDEC_OK) {
			free(sinf_buf);
			stats->errors++;
			worst_err = rerr;
			continue;
		}
		if (t->supf_v5_path[0] != '\0' && t->supf_v3_path[0] != '\0') {
			/* Load optional v3 companion for cross-check + signature SHA-1 binding */
			if (read_file_strict(t->supf_v3_path, RW_FPDEC_MAX_SUPF_BYTES, &v3_buf, &v3_len) == RW_FPDEC_OK) {
				if (v3_len == 0u) {
					free(v3_buf);
					v3_buf = NULL;
				}
			}
		}

		rw_fpdec_sinf_t sinf_meta;
		char sel_str[24] = "unknown";
		if (rw_fpdec_parse_sinf(sinf_buf, sinf_len, &sinf_meta) == RW_FPDEC_OK) {
			snprintf(sel_str, sizeof(sel_str), "%08x:%08x", sinf_meta.user_id, sinf_meta.key_id);
		}

		uint64_t pages = 0ULL;
		bool unmatched = false;
		rw_fpdec_err_t derr = rw_fpdec_decrypt_file_atomic(
		    t->bin_path, sinf_buf, sinf_len,
		    supf_buf, supf_len, v3_buf, v3_len,
		    creds, cred_count, ldid_path, dry_run,
		    &pages, &unmatched);
		free(sinf_buf);
		free(supf_buf);
		free(v3_buf);

		const char *rel_bin = t->bin_path + strlen(root_real);
		if (*rel_bin == '/') rel_bin++;

		if (derr == RW_FPDEC_OK) {
			stats->binaries_decrypted++;
			stats->pages_decrypted += pages;
			any_decrypted_in_bundle = true;
		} else if (unmatched) {
			stats->binaries_unmatched++;
			if (worst_err == RW_FPDEC_OK) worst_err = RW_FPDEC_ERR_KEY_MISMATCH;
		} else {
			stats->errors++;
			worst_err = derr;
		}

		if (emit_items_json) {
			if (!(*first_item_flag)) fputc(',', stdout);
			*first_item_flag = false;
			fputs("{\"binary\":", stdout);
			json_print_escaped(stdout, rel_bin);
			fprintf(stdout, ",\"selector\":\"%s\",\"pages\":%llu,\"status\":",
			    sel_str, (unsigned long long)pages);
			json_print_escaped(stdout, unmatched ? "unmatched_selector" : rw_fpdec_err_str(derr));
			fputc('}', stdout);
		}
	}
	if (any_decrypted_in_bundle) stats->bundles_decrypted++;
	/* r877 Tier-3 (#1426/#1436): skip redundant depth-10 recursive audit on already-clear bundles during --scan-installed
	 * unless --audit is requested or the bundle had decrypted/unmatched/error binaries. */
	bool need_audit = force_audit || any_decrypted_in_bundle ||
	    (stats->binaries_unmatched > prev_unmatched) || (worst_err != RW_FPDEC_OK);
	if (audit_out != NULL && need_audit) {
		audit_dir_id_t ancestors[12];
		audit_bundle_remaining_rec(root_real, root_real, 0u, ancestors, 0u, &tl, audit_prefix, audit_out);
	}
	target_list_free(&tl);
	return worst_err;
}

static int
cmd_import(const char *src_path, const char *dest_dir, const char *selector_opt, bool as_json)
{
	uint8_t *raw = NULL;
	size_t raw_len = 0u;
	rw_fpdec_err_t err = read_file_strict(src_path, RW_FPDEC_MAX_CRED_BYTES, &raw, &raw_len);
	if (err != RW_FPDEC_OK) {
		if (as_json) printf("{\"status\":\"error\",\"error\":\"%s\"}\n", rw_fpdec_err_str(err));
		else fprintf(stderr, "redwood_fpdec: import read failed: %s\n", rw_fpdec_err_str(err));
		return 1;
	}
	rw_fpdec_cred_t cred;
	err = rw_fpdec_parse_cred(raw, raw_len, &cred);
	if (err != RW_FPDEC_OK) {
		rw_fpdec_secure_zero(raw, raw_len);
		free(raw);
		if (as_json) printf("{\"status\":\"error\",\"error\":\"%s\"}\n", rw_fpdec_err_str(err));
		else fprintf(stderr, "redwood_fpdec: invalid credential/model format\n");
		return 1;
	}

	uint32_t sel_u = 0u, sel_k = 0u;
	bool has_sel = cred.has_selector;
	if (has_sel) {
		sel_u = cred.user_id;
		sel_k = cred.key_id;
	}
	if (selector_opt != NULL) {
		uint32_t opt_u = 0u, opt_k = 0u;
		if (!rw_fpdec_parse_selector_str(selector_opt, &opt_u, &opt_k)) {
			rw_fpdec_secure_zero(raw, raw_len);
			rw_fpdec_secure_zero(&cred, sizeof(cred));
			free(raw);
			if (as_json) printf("{\"status\":\"error\",\"error\":\"invalid_selector\"}\n");
			else fprintf(stderr, "redwood_fpdec: selector must be 8hex:8hex\n");
			return 1;
		}
		if (cred.has_selector && (opt_u != cred.user_id || opt_k != cred.key_id)) {
			rw_fpdec_secure_zero(raw, raw_len);
			rw_fpdec_secure_zero(&cred, sizeof(cred));
			free(raw);
			if (as_json) printf("{\"status\":\"error\",\"error\":\"selector_mismatch_with_model\"}\n");
			else fprintf(stderr, "redwood_fpdec: --selector does not match FPSENR2 embedded selector\n");
			return 1;
		}
		sel_u = opt_u;
		sel_k = opt_k;
		has_sel = true;
	}

	/* Ensure parent and dest_dir exist safely (0700) without following symlinks */
	char parent[PATH_MAX];
	if (strlen(dest_dir) < sizeof(parent)) {
		strcpy(parent, dest_dir);
		char *sl = strrchr(parent, '/');
		if (sl != NULL && sl != parent) {
			*sl = '\0';
			(void)mkdir(parent, 0755);
		}
	}
	(void)mkdir(dest_dir, 0700);
	int dfd = open_retry(dest_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
	struct stat dst;
	if (dfd < 0 || fstat(dfd, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
		if (dfd >= 0) close(dfd);
		rw_fpdec_secure_zero(raw, raw_len);
		rw_fpdec_secure_zero(&cred, sizeof(cred));
		free(raw);
		if (as_json) printf("{\"status\":\"error\",\"error\":\"unsafe_cred_dir\"}\n");
		return 1;
	}
	(void)fchmod(dfd, 0700);
	close(dfd);

	const char *ext = (cred.kind == RW_FPDEC_CRED_FPSENR2) ? "fpsenr2" :
	                  (cred.kind == RW_FPDEC_CRED_FPSENR1) ? "fpsenr1" : "cred";
	char dst_name[64];
	if (has_sel) {
		snprintf(dst_name, sizeof(dst_name), "%08x_%08x.%s", sel_u, sel_k, ext);
	} else {
		snprintf(dst_name, sizeof(dst_name), "default.%s", ext);
	}

	char dst_path[PATH_MAX], tmp_prefix[PATH_MAX], tmp_path[PATH_MAX];
	int dn = snprintf(dst_path, sizeof(dst_path), "%s/%s", dest_dir, dst_name);
	int pn = snprintf(tmp_prefix, sizeof(tmp_prefix), "%s/.%s", dest_dir, dst_name);
	if (dn <= 0 || (size_t)dn >= sizeof(dst_path) || pn <= 0 || (size_t)pn >= sizeof(tmp_prefix)) {
		rw_fpdec_secure_zero(raw, raw_len);
		rw_fpdec_secure_zero(&cred, sizeof(cred));
		free(raw);
		return 1;
	}

	/* For raw16/hex32 normalize to exact 16 raw credential bytes on disk (0600); keep full model for FPSENR1/2 */
	uint8_t norm16[16];
	const uint8_t *write_ptr = raw;
	size_t write_len = raw_len;
	if (cred.kind == RW_FPDEC_CRED_RAW16 || cred.kind == RW_FPDEC_CRED_HEX32) {
		for (unsigned i = 0u; i < 16u; i++) norm16[i] = (uint8_t)(cred.aes_key[i] ^ 0x30u);
		write_ptr = norm16;
		write_len = 16u;
	}

	int fd = open_unique_temp_file(tmp_prefix, "imp", tmp_path, 0600);
	bool wr_ok = false;
	if (fd >= 0) {
		wr_ok = (pwrite_exact(fd, write_ptr, write_len, 0ULL) == 0 &&
		         fchmod(fd, 0600) == 0 && fsync_retry(fd) == 0);
		close(fd);
	}
	rw_fpdec_secure_zero(norm16, sizeof(norm16));
	rw_fpdec_secure_zero(raw, raw_len);
	free(raw);

	if (!wr_ok || rename(tmp_path, dst_path) != 0) {
		(void)unlink(tmp_path);
		rw_fpdec_secure_zero(&cred, sizeof(cred));
		if (as_json) printf("{\"status\":\"error\",\"error\":\"write_failed\"}\n");
		return 1;
	}

	char sel_buf[24] = "any";
	if (has_sel) snprintf(sel_buf, sizeof(sel_buf), "%08x:%08x", sel_u, sel_k);
	if (as_json) {
		printf("{\"status\":\"ok\",\"format\":\"%s\",\"selector\":\"%s\",\"bytes\":%zu,\"stored_name\":",
		    rw_fpdec_cred_kind_str(cred.kind), sel_buf, write_len);
		json_print_escaped(stdout, dst_name);
		printf(",\"mode\":\"0600\"}\n");
	} else {
		printf("imported format=%s selector=%s bytes=%zu file=%s mode=0600\n",
		    rw_fpdec_cred_kind_str(cred.kind), sel_buf, write_len, dst_name);
	}
	rw_fpdec_secure_zero(&cred, sizeof(cred));
	return 0;
}

static int
cmd_inspect(const char *target_path, const rw_fpdec_cred_t *creds, size_t cred_count, bool as_json)
{
	struct stat st;
	if (lstat(target_path, &st) != 0 || S_ISLNK(st.st_mode)) {
		if (as_json) printf("{\"status\":\"error\",\"error\":\"unsafe_or_missing_path\"}\n");
		else fprintf(stderr, "redwood_fpdec: invalid inspect target\n");
		return 1;
	}
	if (S_ISREG(st.st_mode)) {
		int fd = open_retry(target_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd < 0) return 1;
		struct stat fst;
		if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size < 0) {
			close(fd);
			if (as_json) printf("{\"status\":\"error\",\"error\":\"unsafe_or_missing_path\"}\n");
			return 1;
		}
		rw_fpdec_macho_t macho;
		rw_fpdec_err_t merr = rw_fpdec_parse_macho_fd(fd, (uint64_t)fst.st_size, &macho);
		close(fd);
		if (merr != RW_FPDEC_OK) {
			if (as_json) printf("{\"status\":\"error\",\"error\":\"%s\"}\n", rw_fpdec_err_str(merr));
			return 1;
		}
		if (as_json) {
			printf("{\"status\":\"ok\",\"kind\":\"macho\",\"is_fat\":%s,\"slices\":%zu,\"encrypted_slices\":%zu,\"items\":[",
			    macho.is_fat ? "true" : "false", macho.slice_count, macho.encrypted_count);
			for (size_t i = 0u; i < macho.slice_count; i++) {
				const rw_fpdec_slice_t *sl = &macho.slices[i];
				if (i > 0u) fputc(',', stdout);
				printf("{\"subtype\":%u,\"slice_offset\":%llu,\"cryptoff\":%u,\"cryptsize\":%u,\"cryptid\":%u,\"pages\":%u}",
				    sl->cpu_subtype, (unsigned long long)sl->slice_offset,
				    sl->cryptoff, sl->cryptsize, sl->cryptid, sl->cryptsize / RW_FPDEC_PAGE_SIZE);
			}
			printf("]}\n");
		} else {
			printf("macho slices=%zu encrypted=%zu\n", macho.slice_count, macho.encrypted_count);
		}
		return 0;
	}
	if (!S_ISDIR(st.st_mode)) return 1;

	char root_real[PATH_MAX];
	target_list_t tl;
	memset(&tl, 0, sizeof(tl));
	rw_fpdec_err_t derr = discover_bundle_targets(target_path, root_real, &tl);
	if (derr != RW_FPDEC_OK) {
		target_list_free(&tl);
		if (as_json) printf("{\"status\":\"error\",\"error\":\"%s\"}\n", rw_fpdec_err_str(derr));
		return 1;
	}

	uint32_t encrypted_bins = 0u, matched_bins = 0u;
	if (as_json) printf("{\"status\":\"ok\",\"kind\":\"bundle\",\"creds_loaded\":%zu,\"binaries\":[", cred_count);
	bool first = true;
	for (size_t i = 0u; i < tl.count; i++) {
		const bundle_target_t *t = &tl.items[i];
		int fd = open_retry(t->bin_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
		if (fd < 0) continue;
		struct stat fst;
		if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size < 0) { close(fd); continue; }
		rw_fpdec_macho_t macho;
		rw_fpdec_err_t merr = rw_fpdec_parse_macho_fd(fd, (uint64_t)fst.st_size, &macho);
		close(fd);
		if (merr != RW_FPDEC_OK) continue;

		uint64_t pages = 0ULL;
		for (size_t s = 0u; s < macho.slice_count; s++) {
			if (macho.slices[s].cryptid == 1u) pages += macho.slices[s].cryptsize / RW_FPDEC_PAGE_SIZE;
		}
		bool is_enc = (macho.encrypted_count > 0u);
		if (is_enc) encrypted_bins++;

		char sel_str[24] = "none";
		bool cred_match = false;
		uint8_t *sinf_buf = NULL;
		size_t sinf_len = 0u;
		if (read_file_strict(t->sinf_path, RW_FPDEC_MAX_SINF_BYTES, &sinf_buf, &sinf_len) == RW_FPDEC_OK) {
			rw_fpdec_sinf_t sinf;
			if (rw_fpdec_parse_sinf(sinf_buf, sinf_len, &sinf) == RW_FPDEC_OK) {
				snprintf(sel_str, sizeof(sel_str), "%08x:%08x", sinf.user_id, sinf.key_id);
				uint8_t w16[16];
				if (select_cred_for_sinf(creds, cred_count, &sinf, w16) == RW_FPDEC_OK) {
					cred_match = true;
					if (is_enc) matched_bins++;
				}
				rw_fpdec_secure_zero(w16, sizeof(w16));
			}
			free(sinf_buf);
		}
		int supf_ver = (t->supf_v5_path[0] != '\0') ? 5 : ((t->supf_v3_path[0] != '\0') ? 3 : 0);
		const char *rel = t->bin_path + strlen(root_real);
		if (*rel == '/') rel++;
		if (as_json) {
			if (!first) fputc(',', stdout);
			first = false;
			fputs("{\"binary\":", stdout);
			json_print_escaped(stdout, rel);
			printf(",\"encrypted\":%s,\"pages\":%llu,\"supf_version\":%d,\"selector\":\"%s\",\"credential_match\":%s}",
			    is_enc ? "true" : "false", (unsigned long long)pages, supf_ver, sel_str,
			    cred_match ? "true" : "false");
		} else {
			printf("%s encrypted=%d pages=%llu supf=v%d selector=%s match=%d\n",
			    rel, is_enc ? 1 : 0, (unsigned long long)pages, supf_ver, sel_str, cred_match ? 1 : 0);
		}
	}
	if (as_json) {
		printf("],\"encrypted_binaries\":%u,\"matched_binaries\":%u}\n", encrypted_bins, matched_bins);
	}
	target_list_free(&tl);
	return 0;
}

static int
cmd_scan_installed(const char *apps_root, const rw_fpdec_cred_t *creds, size_t cred_count,
    const char *ldid_path, bool dry_run, bool as_json, bool force_audit)
{
	rw_fpdec_stats_t stats;
	memset(&stats, 0, sizeof(stats));
	bundle_audit_t audit;
	memset(&audit, 0, sizeof(audit));

	struct stat rst;
	if (lstat(apps_root, &rst) != 0 || S_ISLNK(rst.st_mode) || !S_ISDIR(rst.st_mode)) {
		if (as_json) {
			printf("{\"status\":\"error\",\"error\":\"missing_apps_root\"}\n");
		} else {
			fprintf(stderr, "redwood_fpdec: apps root unavailable\n");
		}
		return 1;
	}

	if (as_json) {
		printf("{\"status\":\"ok\",\"mode\":\"scan-installed\",\"dry_run\":%s,\"creds_loaded\":%zu,\"items\":[",
		    dry_run ? "true" : "false", cred_count);
	}
	bool first_item = true;
	DIR *rd = opendir_nofollow_cloexec(apps_root);
	if (rd != NULL) {
		struct dirent *rde;
		while ((rde = readdir(rd)) != NULL) {
			if (rde->d_name[0] == '.') continue;
			char entry[PATH_MAX];
			int en = snprintf(entry, sizeof(entry), "%s/%s", apps_root, rde->d_name);
			if (en <= 0 || (size_t)en >= sizeof(entry)) continue;
			struct stat est;
			if (lstat(entry, &est) != 0 || S_ISLNK(est.st_mode) || !S_ISDIR(est.st_mode)) continue;

			if (ends_with(rde->d_name, ".app")) {
				(void)process_bundle(entry, creds, cred_count, ldid_path, dry_run, &stats, as_json, &first_item, &audit, rde->d_name, force_audit);
				continue;
			}
			/* Standard iOS layout: <apps_root>/<UUID>/<AppName>.app */
			DIR *ud = opendir_nofollow_cloexec(entry);
			if (ud == NULL) continue;
			struct dirent *ude;
			while ((ude = readdir(ud)) != NULL) {
				if (ude->d_name[0] == '.' || !ends_with(ude->d_name, ".app")) continue;
				char app_path[PATH_MAX];
				int an = snprintf(app_path, sizeof(app_path), "%s/%s", entry, ude->d_name);
				if (an <= 0 || (size_t)an >= sizeof(app_path)) continue;
				(void)process_bundle(app_path, creds, cred_count, ldid_path, dry_run, &stats, as_json, &first_item, &audit, ude->d_name, force_audit);
			}
			closedir(ud);
		}
		closedir(rd);
	}

	if (as_json) {
		printf("],\"bundles_scanned\":%u,\"bundles_decrypted\":%u,\"binaries_inspected\":%u,"
		       "\"binaries_encrypted\":%u,\"binaries_decrypted\":%u,\"binaries_already_clear\":%u,"
		       "\"binaries_unmatched\":%u,\"pages_decrypted\":%llu,\"errors\":%u,"
		       "\"remaining_cryptid1\":%u,\"first_remaining_cryptid1\":",
		    stats.bundles_scanned, stats.bundles_decrypted, stats.binaries_inspected,
		    stats.binaries_encrypted, stats.binaries_decrypted, stats.binaries_already_clear,
		    stats.binaries_unmatched, (unsigned long long)stats.pages_decrypted, stats.errors,
		    audit.remaining_cryptid1);
		json_print_escaped(stdout, audit.first_remaining_rel);
		printf(",\"skipped_no_supf\":%u,\"first_skipped_no_supf\":", audit.skipped_no_supf);
		json_print_escaped(stdout, audit.first_skipped_no_supf_rel);
		printf("}\n");
	} else {
		printf("scan-installed bundles=%u decrypted_bundles=%u binaries_decrypted=%u clear=%u unmatched=%u pages=%llu errors=%u remaining_cryptid1=%u skipped_no_supf=%u\n",
		    stats.bundles_scanned, stats.bundles_decrypted, stats.binaries_decrypted,
		    stats.binaries_already_clear, stats.binaries_unmatched,
		    (unsigned long long)stats.pages_decrypted, stats.errors,
		    audit.remaining_cryptid1, audit.skipped_no_supf);
	}
	return (stats.errors == 0u) ? 0 : 1;
}

static void
usage(void)
{
	fprintf(stderr,
	    "Usage:\n"
	    "  redwood_fpdec --inspect <bundle_or_macho> [--cred <file> | --cred-dir <dir>] [--json]\n"
	    "  redwood_fpdec --import <cred_or_fpsenr2> [--dir <dir>] [--selector <user:key>] [--json]\n"
	    "  redwood_fpdec --bundle <App.app> [--cred <file> | --cred-dir <dir>] [--resign <ldid> | --no-resign] [--dry-run] [--json]\n"
	    "  redwood_fpdec --scan-installed [--apps-root <dir>] [--cred-dir <dir>] [--resign <ldid> | --no-resign] [--dry-run] [--json]\n");
}

int
main(int argc, char **argv)
{
	const char *mode_inspect = NULL;
	const char *mode_import = NULL;
	const char *mode_bundle = NULL;
	bool mode_scan = false;

	const char *cred_file = NULL;
	const char *cred_dir = RW_FPDEC_DEFAULT_CRED_DIR;
	const char *apps_root = RW_FPDEC_DEFAULT_APPS_ROOT;
	const char *ldid_path = RW_FPDEC_DEFAULT_LDID_PATH;
	const char *selector_opt = NULL;
	bool dry_run = false;
	bool as_json = false;
	bool force_audit = false;
	bool low_prio = false;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--inspect") == 0 && i + 1 < argc) mode_inspect = argv[++i];
		else if (strcmp(argv[i], "--import") == 0 && i + 1 < argc) mode_import = argv[++i];
		else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) mode_bundle = argv[++i];
		else if (strcmp(argv[i], "--scan-installed") == 0) mode_scan = true;
		else if (strcmp(argv[i], "--cred") == 0 && i + 1 < argc) cred_file = argv[++i];
		else if ((strcmp(argv[i], "--cred-dir") == 0 || strcmp(argv[i], "--dir") == 0) && i + 1 < argc) cred_dir = argv[++i];
		else if (strcmp(argv[i], "--apps-root") == 0 && i + 1 < argc) apps_root = argv[++i];
		else if (strcmp(argv[i], "--resign") == 0 && i + 1 < argc) ldid_path = argv[++i];
		else if (strcmp(argv[i], "--no-resign") == 0) ldid_path = NULL;
		else if (strcmp(argv[i], "--selector") == 0 && i + 1 < argc) selector_opt = argv[++i];
		else if (strcmp(argv[i], "--dry-run") == 0) dry_run = true;
		else if (strcmp(argv[i], "--json") == 0) as_json = true;
		else if (strcmp(argv[i], "--audit") == 0) force_audit = true;
		else if (strcmp(argv[i], "--low-prio") == 0) low_prio = true;
		else {
			usage();
			return 2;
		}
	}

	if (low_prio) {
		/* r878 Q17-Fpdec-900xFast (#1449/#1456): CPU nice +15 only; NO IOPOL_THROTTLE (eliminates 174s XNU VFS stall) */
		(void)setpriority(PRIO_PROCESS, 0, 15);
	}

	int modes = (mode_inspect != NULL) + (mode_import != NULL) + (mode_bundle != NULL) + (mode_scan ? 1 : 0);
	if (modes != 1) {
		usage();
		return 2;
	}

	if (mode_import != NULL) {
		return cmd_import(mode_import, cred_dir, selector_opt, as_json);
	}

	rw_fpdec_cred_t *creds = (rw_fpdec_cred_t *)calloc(RW_FPDEC_MAX_CREDS_LOADED, sizeof(*creds));
	if (creds == NULL) return 1;
	size_t cred_count = 0u;
	if (cred_file != NULL) {
		if (load_single_cred_file(cred_file, &creds[0]) == RW_FPDEC_OK) {
			cred_count = 1u;
		} else if (mode_bundle != NULL) {
			rw_fpdec_secure_zero(creds, RW_FPDEC_MAX_CREDS_LOADED * sizeof(*creds));
			free(creds);
			if (as_json) printf("{\"status\":\"error\",\"error\":\"invalid_credential_file\"}\n");
			else fprintf(stderr, "redwood_fpdec: failed to load --cred file\n");
			return 1;
		}
	} else {
		cred_count = load_cred_dir(cred_dir, creds, RW_FPDEC_MAX_CREDS_LOADED);
	}

	int rc = 0;
	if (mode_inspect != NULL) {
		rc = cmd_inspect(mode_inspect, creds, cred_count, as_json);
	} else if (mode_bundle != NULL) {
		rw_fpdec_stats_t stats;
		memset(&stats, 0, sizeof(stats));
		bundle_audit_t audit;
		memset(&audit, 0, sizeof(audit));
		if (as_json) {
			printf("{\"schema\":\"nx789j.fpdec.bundle.v1\",\"mode\":\"bundle\",\"dry_run\":%s,\"items\":[",
			    dry_run ? "true" : "false");
		}
		bool first_item = true;
		rw_fpdec_err_t berr = process_bundle(mode_bundle, creds, cred_count, ldid_path,
		    dry_run, &stats, as_json, &first_item, &audit, NULL, true);
		bool ok = (berr == RW_FPDEC_OK && stats.errors == 0u && stats.binaries_unmatched == 0u);
		if (as_json) {
			printf("],\"status\":\"%s\",\"ok\":%s,\"error\":\"%s\",\"binaries_inspected\":%u,\"binaries_encrypted\":%u,"
			       "\"binaries_decrypted\":%u,\"binaries_already_clear\":%u,\"binaries_unmatched\":%u,"
			       "\"pages_decrypted\":%llu,\"errors\":%u,\"remaining_cryptid1\":%u,\"first_remaining_cryptid1\":",
			    ok ? "ok" : "error", ok ? "true" : "false", rw_fpdec_err_str(berr),
			    stats.binaries_inspected, stats.binaries_encrypted,
			    stats.binaries_decrypted, stats.binaries_already_clear,
			    stats.binaries_unmatched, (unsigned long long)stats.pages_decrypted, stats.errors,
			    audit.remaining_cryptid1);
			json_print_escaped(stdout, audit.first_remaining_rel);
			printf(",\"skipped_no_supf\":%u,\"first_skipped_no_supf\":", audit.skipped_no_supf);
			json_print_escaped(stdout, audit.first_skipped_no_supf_rel);
			printf("}\n");
		} else {
			printf("bundle ok=%d decrypted=%u clear=%u unmatched=%u pages=%llu errors=%u remaining_cryptid1=%u skipped_no_supf=%u (%s)\n",
			    ok ? 1 : 0, stats.binaries_decrypted, stats.binaries_already_clear,
			    stats.binaries_unmatched, (unsigned long long)stats.pages_decrypted,
			    stats.errors, audit.remaining_cryptid1, audit.skipped_no_supf, rw_fpdec_err_str(berr));
		}
		rc = ok ? 0 : 1;
	} else {
		rc = cmd_scan_installed(apps_root, creds, cred_count, ldid_path, dry_run, as_json, force_audit);
	}

	rw_fpdec_secure_zero(creds, RW_FPDEC_MAX_CREDS_LOADED * sizeof(*creds));
	free(creds);
	return rc;
}

#endif /* RW_FPDEC_LIBRARY_ONLY */
