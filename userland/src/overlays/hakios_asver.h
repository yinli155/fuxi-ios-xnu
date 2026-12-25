/*
 * hakios_asver_r918.h
 *
 * Pure C11 core policy, version parser/comparator, and R918-ASVER-BAGFIX
 * bag-osVersion preservation helper for `/redwood/u -> /redwood/lib/libhakios.asver.dylib`
 * (Host O2 + ASan/UBSan testable):
 *   - Strictly scoped to 5 store/install processes:
 *       * `AppStore`                               -> ASVER_ROLE_APPSTORE (Layer 1 + Layer 2 + Layer 2B)
 *       * `appstored`, `itunesstored`, `storekitd` -> ASVER_ROLE_STORE_DAEMON (Layer 2 + Layer 2B + defensive L1/L3)
 *       * `installd`                               -> ASVER_ROLE_INSTALLD (Layer 3 ONLY)
 *     All other processes (`akd`, `accountsd`, `Preferences`, `SpringBoard`, `lsd`, etc.)
 *     return `ASVER_ROLE_NONE` -> immediate no-op constructor exit.
 *   - Default target OS version `18.6` (`22G86`), runtime-configurable via
 *     `HAKIOS_APPSTORE_OS_VERSION` / `/private/var/hakios_sapd/appstore_os_version.txt`
 *     (including `"*"` wildcard mode) and `HAKIOS_APPSTORE_OS_BUILD`.
 *   - R918-ASVER-BAGFIX (Layer 2B):
 *       Preserves real OS version (`16.5`) specifically for `AMSBagURLQueryItemsBuilder`'s
 *       `bag.itunes.apple.com/bag.xml?osVersion=...` query item so iOS 16.5 `AppStore` and
 *       `appstored` receive the iOS 16.5 JetPack JS bundle (`js-app-url`) and legacy
 *       `sign-sap-setup/legacy` endpoint, while keeping all 3 bypass layers (`JSHostObject`,
 *       `AMSDevice`/`AMSUserAgent`/`SSDevice`/`appstored Device`, `MIBundle`) at `18.6 (22G86)`.
 *   - Escape hatches:
 *       * `HAKIOS_DISABLE_APPSTORE_OS_BYPASS=1` or `/private/var/hakios_sapd/disable_appstore_os_bypass`
 *       * `HAKIOS_ASVER_BAG_KEEP_SPOOF=1` (A/B switch disabling only Layer 2B bag osVersion restore)
 *
 * Strict hard gates: 0 PrivateFrameworks, 0 interpose sections, 0 CF retain-count probes,
 * 0 global NSProcessInfo mutation, 0 MGCopyAnswer hook in installd.
 */
#ifndef HAKIOS_ASVER_R918_H
#define HAKIOS_ASVER_R918_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define HAKIOS_ASVER_DEFAULT_VER        "18.6"
#define HAKIOS_ASVER_DEFAULT_BUILD      "22G86"
#define HAKIOS_ASVER_REAL_OS_FALLBACK   "16.5"
#define HAKIOS_ASVER_DEFAULT_MAJOR      18
#define HAKIOS_ASVER_DEFAULT_MINOR      6
#define HAKIOS_ASVER_DEFAULT_PATCH      0
#define HAKIOS_ASVER_MIN_MAJOR          16
#define HAKIOS_ASVER_MAX_MAJOR          30
#define HAKIOS_ASVER_CONF_PATH          "/private/var/hakios_sapd/appstore_os_version.txt"
#define HAKIOS_ASVER_DISABLE_PATH       "/private/var/hakios_sapd/disable_appstore_os_bypass"
#define HAKIOS_ASVER_ENV_VER            "HAKIOS_APPSTORE_OS_VERSION"
#define HAKIOS_ASVER_ENV_BUILD          "HAKIOS_APPSTORE_OS_BUILD"
#define HAKIOS_ASVER_ENV_DISABLE        "HAKIOS_DISABLE_APPSTORE_OS_BYPASS"
#define HAKIOS_ASVER_ENV_BAG_KEEP_SPOOF "HAKIOS_ASVER_BAG_KEEP_SPOOF"

typedef enum {
	ASVER_ROLE_NONE         = 0,
	ASVER_ROLE_APPSTORE     = 1, /* Layer 1 + Layer 2 + Layer 2B */
	ASVER_ROLE_STORE_DAEMON = 2, /* Layer 2 + Layer 2B (+ defensive L1 for storekitd / L3 for appstored) */
	ASVER_ROLE_INSTALLD     = 3, /* Layer 3 (installd MIBundle ONLY) */
} hakios_asver_role_t;

typedef struct {
	int32_t major;
	int32_t minor;
	int32_t patch;
	bool    wildcard;
	char    ver_str[32];
	char    build_str[24];
} hakios_asver_cfg_t;

static inline void
hakios_asver_copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (dst == NULL || dst_sz == 0u) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_sz) {
		n = dst_sz - 1u;
	}
	if (n > 0u) {
		memcpy(dst, src, n);
	}
	dst[n] = '\0';
}

static inline bool
hakios_asver_is_disabled_env(const char *env_val)
{
	if (env_val == NULL || env_val[0] == '\0') {
		return false;
	}
	if (strcmp(env_val, "1") == 0 ||
	    strcmp(env_val, "true") == 0 ||
	    strcmp(env_val, "TRUE") == 0 ||
	    strcmp(env_val, "yes") == 0 ||
	    strcmp(env_val, "YES") == 0) {
		return true;
	}
	return false;
}

static inline hakios_asver_role_t
hakios_asver_proc_role(const char *prog)
{
	if (prog == NULL || prog[0] == '\0') {
		return ASVER_ROLE_NONE;
	}
	if (strcmp(prog, "AppStore") == 0) {
		return ASVER_ROLE_APPSTORE;
	}
	if (strcmp(prog, "appstored") == 0 ||
	    strcmp(prog, "itunesstored") == 0 ||
	    strcmp(prog, "storekitd") == 0) {
		return ASVER_ROLE_STORE_DAEMON;
	}
	if (strcmp(prog, "installd") == 0) {
		return ASVER_ROLE_INSTALLD;
	}
	return ASVER_ROLE_NONE;
}

static inline bool
hakios_asver_bag_fix_enabled(hakios_asver_role_t role, const char *keep_spoof_env)
{
	if (role != ASVER_ROLE_APPSTORE && role != ASVER_ROLE_STORE_DAEMON) {
		return false;
	}
	return !hakios_asver_is_disabled_env(keep_spoof_env);
}

static inline bool
hakios_asver_should_restore_bag_osver(const char *incoming_os_ver,
    const char *spoofed_ver, const char *real_ver)
{
	if (incoming_os_ver == NULL || incoming_os_ver[0] == '\0' ||
	    spoofed_ver == NULL || spoofed_ver[0] == '\0' ||
	    real_ver == NULL || real_ver[0] == '\0') {
		return false;
	}
	if (strcmp(incoming_os_ver, spoofed_ver) != 0) {
		return false;
	}
	return strcmp(real_ver, spoofed_ver) != 0;
}

static inline bool
hakios_asver_is_valid_build_token(const char *s)
{
	if (s == NULL || s[0] == '\0') {
		return false;
	}
	size_t n = strlen(s);
	if (n < 3u || n >= 24u) {
		return false;
	}
	for (size_t i = 0u; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		bool ok = (c >= '0' && c <= '9') ||
		          (c >= 'A' && c <= 'Z') ||
		          (c >= 'a' && c <= 'z');
		if (!ok) {
			return false;
		}
	}
	return true;
}

static inline bool
hakios_asver_parse_cfg(const char *raw, const char *env_build, hakios_asver_cfg_t *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	hakios_asver_copy_str(out->ver_str, sizeof(out->ver_str), HAKIOS_ASVER_DEFAULT_VER);
	hakios_asver_copy_str(out->build_str, sizeof(out->build_str), HAKIOS_ASVER_DEFAULT_BUILD);
	out->major = HAKIOS_ASVER_DEFAULT_MAJOR;
	out->minor = HAKIOS_ASVER_DEFAULT_MINOR;
	out->patch = HAKIOS_ASVER_DEFAULT_PATCH;
	out->wildcard = false;

	if (raw != NULL && raw[0] != '\0') {
		const char *p = raw;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (p[0] == '*') {
			out->wildcard = true;
			/* Wildcard keeps sane 18.6 for Apple HTTP headers while accepting any minOS <= 30 locally */
			p++;
			while (*p == ' ' || *p == '\t') {
				p++;
			}
			char bld[24];
			memset(bld, 0, sizeof(bld));
			if (sscanf(p, "%23s", bld) == 1 && hakios_asver_is_valid_build_token(bld)) {
				hakios_asver_copy_str(out->build_str, sizeof(out->build_str), bld);
			}
		} else if (p[0] >= '0' && p[0] <= '9') {
			int maj = 0, min = 0, pat = 0;
			char bld[24];
			memset(bld, 0, sizeof(bld));
			int n = sscanf(p, "%d.%d.%d %23s", &maj, &min, &pat, bld);
			if (n < 3) {
				pat = 0;
				memset(bld, 0, sizeof(bld));
				n = sscanf(p, "%d.%d %23s", &maj, &min, bld);
			}
			if (n >= 2 &&
			    maj >= HAKIOS_ASVER_MIN_MAJOR && maj <= HAKIOS_ASVER_MAX_MAJOR &&
			    min >= 0 && min <= 99 &&
			    pat >= 0 && pat <= 99) {
				out->major = (int32_t)maj;
				out->minor = (int32_t)min;
				out->patch = (int32_t)pat;
				if (pat > 0) {
					(void)snprintf(out->ver_str, sizeof(out->ver_str), "%d.%d.%d", maj, min, pat);
				} else {
					(void)snprintf(out->ver_str, sizeof(out->ver_str), "%d.%d", maj, min);
				}
				if (bld[0] != '\0' && hakios_asver_is_valid_build_token(bld)) {
					hakios_asver_copy_str(out->build_str, sizeof(out->build_str), bld);
				}
			}
		}
	}

	if (env_build != NULL && hakios_asver_is_valid_build_token(env_build)) {
		hakios_asver_copy_str(out->build_str, sizeof(out->build_str), env_build);
	}
	return true;
}

static inline bool
hakios_asver_is_at_least(const hakios_asver_cfg_t *cfg,
    int32_t req_maj, int32_t req_min, int32_t req_pat)
{
	if (cfg == NULL) {
		return false;
	}
	if (req_maj < 0 || req_min < 0 || req_pat < 0) {
		return false;
	}
	if (cfg->wildcard) {
		/* Reject absurd feature probes like 99.0 */
		return req_maj <= HAKIOS_ASVER_MAX_MAJOR;
	}
	if (cfg->major != req_maj) {
		return cfg->major > req_maj;
	}
	if (cfg->minor != req_min) {
		return cfg->minor > req_min;
	}
	return cfg->patch >= req_pat;
}

#endif /* HAKIOS_ASVER_R918_H */
