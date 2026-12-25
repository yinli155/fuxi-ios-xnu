/*
 * AdrenoZero-Metal 零外部依赖纯 C 双轨灰度路由探针 (az_router_probe.h)
 *
 * 专供 HakiosMetalCA.m (懒加载 dlopen 门控) 与 az_router.m 共用，单一事实源、0 ObjC 依赖。
 * 三层严格优先级：
 *   1. 环境变量 AZ_METAL：
 *      - "1" / "true" / "yes" / "on"  -> 强制启用
 *      - "0" / "false" / "no" / "off" -> 强制禁用（回退 m2v/hakios-metal）
 *      - 逗号分隔进程名列表（如 "r328_autotest,Runner,!backboardd"）-> 命中启用/黑名单排除
 *   2. 灰度白名单配置文件：
 *      - 优先 /private/var/db/az_metal.conf，次选 /redwood/etc/az_metal.conf
 *      - 支持 "#" 注释、精确进程名、前缀通配 (如 "az_*")、全局通配 ("*" / "all") 与 "!proc" 显式排除
 *   3. 内核 boot-args（sysctlbyname("kern.bootargs")）：
 *      - 极短 6B 参数 "azm=1" / "azm=all"（严守 boot-args <= 607B 红线）
 *      - 亦兼容 "azm=proc1,proc2" 或 "metal_az=1"
 */
#ifndef AZ_ROUTER_PROBE_H
#define AZ_ROUTER_PROBE_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__) || (defined(__has_include) && __has_include(<sys/sysctl.h>))
#include <sys/sysctl.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

static inline void
az_rp_set_reason(char *reason, size_t size, const char *fmt, const char *arg)
{
	if (reason == NULL || size == 0u) {
		return;
	}
	if (arg != NULL) {
		snprintf(reason, size, fmt, arg);
	} else {
		snprintf(reason, size, "%s", fmt);
	}
}

static inline bool
az_rp_str_eq_ci(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static inline void
az_rp_get_exec_path(char *out, size_t out_size)
{
	if (out == NULL || out_size == 0u) {
		return;
	}
	out[0] = '\0';
#ifdef __APPLE__
	uint32_t sz = (uint32_t)(out_size - 1u);
	if (_NSGetExecutablePath(out, &sz) != 0) {
		out[0] = '\0';
		return;
	}
	out[out_size - 1u] = '\0';
#endif
}

/* 判断进程是否位于第三方 App 容器目录（排除已知禁用 Metal 的 CamTest / LocTest） */
static inline bool
az_rp_is_third_party_app(const char *proc, const char *exec_path)
{
	if (exec_path == NULL || exec_path[0] == '\0') {
		return false;
	}
	static const char kPrivPrefix[] = "/private/var/containers/Bundle/Application/";
	static const char kVarPrefix[]  = "/var/containers/Bundle/Application/";
	const bool in_container =
	    (strncmp(exec_path, kPrivPrefix, sizeof(kPrivPrefix) - 1u) == 0) ||
	    (strncmp(exec_path, kVarPrefix, sizeof(kVarPrefix) - 1u) == 0);
	if (!in_container) {
		return false;
	}
	if (proc != NULL && (strcmp(proc, "CamTest") == 0 || strcmp(proc, "LocTest") == 0)) {
		return false;
	}
	return true;
}

/* 匹配单个模式：精确匹配、"@apps" 第三方容器通配、"*"/"all"、或以 "*" 结尾的前缀通配 */
static inline bool
az_rp_pattern_matches_ex(const char *pat, const char *proc, const char *exec_path)
{
	if (pat == NULL || proc == NULL || pat[0] == '\0') {
		return false;
	}
	if (az_rp_str_eq_ci(pat, "@apps")) {
		return az_rp_is_third_party_app(proc, exec_path);
	}
	if (strcmp(pat, "*") == 0 || az_rp_str_eq_ci(pat, "all")) {
		return true;
	}
	size_t plen = strlen(pat);
	if (pat[plen - 1u] == '*') {
		return strncmp(proc, pat, plen - 1u) == 0;
	}
	return strcmp(proc, pat) == 0;
}

static inline bool
az_rp_pattern_matches(const char *pat, const char *proc)
{
	return az_rp_pattern_matches_ex(pat, proc, NULL);
}

/* 解析逗号分隔列表（如 "@apps,r328_autotest,Runner,!backboardd"），黑名单优先于白名单 */
static inline int
az_rp_match_csv_list_ex(const char *csv, const char *proc, const char *exec_path)
{
	if (csv == NULL || csv[0] == '\0' || proc == NULL) {
		return 0;
	}
	bool matched_allow = false;
	const char *p = csv;
	while (*p != '\0') {
		while (*p == ',' || isspace((unsigned char)*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *start = p;
		while (*p != '\0' && *p != ',') {
			p++;
		}
		const char *end = p;
		while (end > start && isspace((unsigned char)end[-1])) {
			end--;
		}
		size_t len = (size_t)(end - start);
		if (len == 0u || len >= 128u) {
			continue;
		}
		char tok[128];
		memcpy(tok, start, len);
		tok[len] = '\0';

		if (tok[0] == '!') {
			if (az_rp_pattern_matches_ex(tok + 1, proc, exec_path)) {
				return -1;
			}
		} else if (az_rp_pattern_matches_ex(tok, proc, exec_path)) {
			matched_allow = true;
		}
	}
	return matched_allow ? 1 : 0;
}

static inline int
az_rp_match_csv_list(const char *csv, const char *proc)
{
	return az_rp_match_csv_list_ex(csv, proc, NULL);
}

/* 读取白名单配置文件：返回 1=命中启用，-1=显式排除，0=未命中或文件不存在 */
static inline int
az_rp_check_conf_file_ex(const char *path, const char *proc, const char *exec_path)
{
	FILE *fp = fopen(path, "r");
	if (fp == NULL) {
		return 0;
	}
	bool allow = false;
	bool deny = false;
	char line[256];

	while (fgets(line, sizeof(line), fp) != NULL) {
		char *hash = strchr(line, '#');
		if (hash != NULL) {
			*hash = '\0';
		}
		char *s = line;
		while (*s != '\0' && isspace((unsigned char)*s)) {
			s++;
		}
		size_t len = strlen(s);
		while (len > 0u && isspace((unsigned char)s[len - 1u])) {
			s[--len] = '\0';
		}
		if (len == 0u) {
			continue;
		}
		int r = az_rp_match_csv_list_ex(s, proc, exec_path);
		if (r < 0) {
			deny = true;
			break;
		}
		if (r > 0) {
			allow = true;
		}
	}
	fclose(fp);
	if (deny) {
		return -1;
	}
	return allow ? 1 : 0;
}

static inline int
az_rp_check_conf_file(const char *path, const char *proc)
{
	return az_rp_check_conf_file_ex(path, proc, NULL);
}

/* 在 boot-args 空格分词中查找指定键（如 "azm=" 或 "metal_az="） */
static inline bool
az_rp_bootargs_find_value(const char *bootargs, const char *key_eq, char *out, size_t out_size)
{
	if (bootargs == NULL || key_eq == NULL || out == NULL || out_size == 0u) {
		return false;
	}
	size_t klen = strlen(key_eq);
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p != '\0' && isspace((unsigned char)*p)) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && !isspace((unsigned char)*p)) {
			p++;
		}
		size_t tlen = (size_t)(p - tok);
		if (tlen > klen && strncmp(tok, key_eq, klen) == 0) {
			size_t vlen = tlen - klen;
			if (vlen >= out_size) {
				vlen = out_size - 1u;
			}
			memcpy(out, tok + klen, vlen);
			out[vlen] = '\0';
			return true;
		}
	}
	return false;
}

static inline int
az_rp_check_bootargs_ex(const char *proc, const char *exec_path, char *reason, size_t reason_size)
{
	char bootargs[1024];
	size_t len = sizeof(bootargs) - 1u;
	memset(bootargs, 0, sizeof(bootargs));
#ifdef __APPLE__
	if (sysctlbyname("kern.bootargs", bootargs, &len, NULL, 0) != 0) {
		return 0;
	}
#else
	(void)len;
	return 0;
#endif
	bootargs[sizeof(bootargs) - 1u] = '\0';

	char val[128];
	const char *matched_key = NULL;
	if (az_rp_bootargs_find_value(bootargs, "azm=", val, sizeof(val))) {
		matched_key = "azm";
	} else if (az_rp_bootargs_find_value(bootargs, "metal_az=", val, sizeof(val))) {
		matched_key = "metal_az";
	} else {
		return 0;
	}

	if (strcmp(val, "0") == 0 || az_rp_str_eq_ci(val, "off") || az_rp_str_eq_ci(val, "false")) {
		az_rp_set_reason(reason, reason_size, "bootarg:%s=0", matched_key);
		return -1;
	}
	if (strcmp(val, "1") == 0 || az_rp_str_eq_ci(val, "all") ||
	    az_rp_str_eq_ci(val, "on") || az_rp_str_eq_ci(val, "true")) {
		az_rp_set_reason(reason, reason_size, "bootarg:%s=1", matched_key);
		return 1;
	}
	int r = az_rp_match_csv_list_ex(val, proc, exec_path);
	if (r > 0) {
		az_rp_set_reason(reason, reason_size, "bootarg:%s(match)", matched_key);
		return 1;
	}
	if (r < 0) {
		az_rp_set_reason(reason, reason_size, "bootarg:%s(deny)", matched_key);
		return -1;
	}
	return 0;
}

static inline bool
az_router_probe_should_use(char *reason, size_t reason_size)
{
	const char *proc = NULL;
#ifdef __APPLE__
	proc = getprogname();
#endif
	if (proc == NULL || proc[0] == '\0') {
		proc = "unknown";
	}
	char exec_path[1024];
	az_rp_get_exec_path(exec_path, sizeof(exec_path));
	if (reason != NULL && reason_size > 0u) {
		reason[0] = '\0';
	}

	/* Layer 1: 环境变量 AZ_METAL 最高优先级 */
	const char *env = getenv("AZ_METAL");
	if (env != NULL && env[0] != '\0') {
		if (strcmp(env, "1") == 0 || az_rp_str_eq_ci(env, "true") ||
		    az_rp_str_eq_ci(env, "yes") || az_rp_str_eq_ci(env, "on")) {
			az_rp_set_reason(reason, reason_size, "env:AZ_METAL=1", NULL);
			return true;
		}
		if (strcmp(env, "0") == 0 || az_rp_str_eq_ci(env, "false") ||
		    az_rp_str_eq_ci(env, "no") || az_rp_str_eq_ci(env, "off")) {
			az_rp_set_reason(reason, reason_size, "env:AZ_METAL=0", NULL);
			return false;
		}
		int r = az_rp_match_csv_list_ex(env, proc, exec_path);
		if (r > 0) {
			az_rp_set_reason(reason, reason_size, "env:AZ_METAL(%s)", proc);
			return true;
		}
		if (r < 0) {
			az_rp_set_reason(reason, reason_size, "env:AZ_METAL(!%s)", proc);
			return false;
		}
	}

	/* Layer 2: 灰度白名单配置文件（先可写目录，再只读镜像内置配置） */
	static const char *const kConfPaths[2] = {
		"/private/var/db/az_metal.conf",
		"/redwood/etc/az_metal.conf",
	};
	for (int i = 0; i < 2; i++) {
		int r = az_rp_check_conf_file_ex(kConfPaths[i], proc, exec_path);
		if (r > 0) {
			az_rp_set_reason(reason, reason_size, "conf:%s", kConfPaths[i]);
			return true;
		}
		if (r < 0) {
			az_rp_set_reason(reason, reason_size, "conf-deny:%s", kConfPaths[i]);
			return false;
		}
	}

	/* Layer 3: 内核 boot-args（短键 azm=1 / metal_az=1） */
	if (az_rp_check_bootargs_ex(proc, exec_path, reason, reason_size) > 0) {
		return true;
	}

	if (reason != NULL && reason_size > 0u && reason[0] == '\0') {
		az_rp_set_reason(reason, reason_size, "default:m2v", NULL);
	}
	return false;
}

#endif /* AZ_ROUTER_PROBE_H */
