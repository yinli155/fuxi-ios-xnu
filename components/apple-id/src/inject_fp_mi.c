/*
 * inject_fp_mi.c (/redwood/p) -- MobileInstallation HFS+ / FairPlay Wave 30 sync decrypt shim
 * ported from nx789j-hakios-ios26 (inject_fp26.c Role 5, commit 0950558) for Xiaomi 13 fuxi (iOS 16.5).
 *
 * Strictly scoped to MobileInstallation daemons only:
 *   - "com.apple.MobileInstallationHelperService"
 *   - "installd"
 *   - "installcoordinationd"
 *
 * Responsibilities:
 *   1. HFS /private/var compatibility:
 *      - __DATA,__interpose on clonefile() / clonefileat() falling back to copyfile() on ENOTSUP/ERANGE
 *        (only active inside target MI daemons).
 *      - -[MIFileManager _copyItemAtURL:toURL:failIfSrcMissing:alwaysClone:ignoreErrors:error:]:
 *        forces alwaysClone=NO.
 *      - -[MIFileManager stageURL:toItemName:inStagingDir:stagingMode:settingUID:gid:hasSymlink:error:]
 *        and iOS 16.5 9-arg -[MIFileManager _stageURLByCopying:toItemName:inStagingDir:stagingMode:settingUID:gid:hasSymlink:error:]
 *        (plus optional 10-arg iOS 26 variant if present): maps stagingMode 2 (raw clonefile) -> 1 (copyfile).
 *      - -[MIFileManager setDataProtectionClassOfItemAtURL:toClass:ifPredicate:error:]:
 *        ignores NSPOSIXErrorDomain Code=45 (ENOTSUP) strictly under /private/var or /var.
 *      - -[MIInstallOptions performAPFSClone] -> NO.
 *   2. FairPlay SINF validation bypass (installd only):
 *      - -[MIExecutableBundle validateSinfWithError:] and -[MIInstallableBundle _validateSinfsWithError:]:
 *        ignores MIInstallerErrorDomain Code=120 (SINF_NOT_VALID) / Code=174 (SINF_MISSING) on non-SEP hardware.
 *   3. Wave 30 install-animation 80% synchronous FairPlay decryption (installd only):
 *      - -[MIInstallableBundle finalizeInstallationWithError:]:
 *        after original finalization places the live bundle container (and before LaunchServices
 *        registration completes the SpringBoard progress ring), if .rw_fpdec_armed and <App>.app/SC_Info
 *        exist, synchronously calls POST http://127.0.0.1:6969/v1/fairplay/decrypt (45s timeout),
 *        falling back to atomic .rw_fpdec_req_<pid>_<seq> file (0ms kqueue wakeup in redwood_anisetted).
 *
 * Zero PrivateFrameworks hard links (links only libobjc + libSystem).
 * Escape hatch: HAKIOS_DISABLE_INSTALLD_COMPAT=1 disables all hooks cleanly.
 */
#include <arpa/inet.h>
#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define RW_FP_POSIX_ENOTSUP         45L
#define RW_FP_MI_ERR_SINF_NOT_VALID 120L
#define RW_FP_MI_ERR_SINF_MISSING   174L

#define RW_FP_APPS_ROOT_PRIV        "/private/var/containers/Bundle/Application"
#define RW_FP_APPS_ROOT_VAR         "/var/containers/Bundle/Application"
#define RW_FP_ARMED_MARKER_PATH     "/private/var/containers/Bundle/Application/.rw_fpdec_armed"

#define RW_FP_DYLD_INTERPOSE(_repl, _orig) \
	__attribute__((used)) static struct { \
		const void *replacement; \
		const void *replacee; \
	} _rw_fp_interpose_##_orig __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_repl, \
		(const void *)(unsigned long)&_orig \
	};

static int g_fp_mi_enabled;
static int g_fp_mi_installd_cached = -1;
static int g_fp_in_add_image_register;

static inline bool
rw_fp_is_mi_prog(const char *progname)
{
	if (progname == NULL) {
		return false;
	}
	return strcmp(progname, "com.apple.MobileInstallationHelperService") == 0 ||
	    strcmp(progname, "installd") == 0 ||
	    strcmp(progname, "installcoordinationd") == 0;
}

static inline void
rw_fp_append_bytes(char *buf, size_t cap, size_t *pos, const char *src, size_t n)
{
	if (buf == NULL || cap == 0u || pos == NULL || src == NULL || *pos + 1u >= cap) {
		return;
	}
	size_t avail = cap - 1u - *pos;
	if (n > avail) {
		n = avail;
	}
	if (n > 0u) {
		memcpy(buf + *pos, src, n);
		*pos += n;
	}
	buf[*pos] = '\0';
}

static inline void
rw_fp_append_cstr(char *buf, size_t cap, size_t *pos, const char *s)
{
	if (s == NULL) {
		s = "(null)";
	}
	rw_fp_append_bytes(buf, cap, pos, s, strlen(s));
}

static inline void
rw_fp_append_dec(char *buf, size_t cap, size_t *pos, int val)
{
	char tmp[24];
	size_t idx = 0u;
	uint64_t u;

	if (val < 0) {
		rw_fp_append_bytes(buf, cap, pos, "-", 1u);
		u = (uint64_t)(-(int64_t)val);
	} else {
		u = (uint64_t)val;
	}
	if (u == 0u) {
		tmp[idx++] = '0';
	} else {
		while (u > 0u && idx < sizeof(tmp)) {
			tmp[idx++] = (char)('0' + (u % 10u));
			u /= 10u;
		}
	}
	while (idx > 0u) {
		idx--;
		rw_fp_append_bytes(buf, cap, pos, &tmp[idx], 1u);
	}
}

static inline int
rw_fp_mi_map_staging_mode(int staging_mode)
{
	return staging_mode == 2 ? 1 : staging_mode;
}

static inline bool
rw_fp_mi_is_private_var_path(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	if (strcmp(path, "/private/var") == 0 || strncmp(path, "/private/var/", 13u) == 0) {
		return true;
	}
	if (strcmp(path, "/var") == 0 || strncmp(path, "/var/", 5u) == 0) {
		return true;
	}
	return false;
}

static inline bool
rw_fp_mi_should_ignore_dp_error(const char *path, const char *domain, long code)
{
	if (!rw_fp_mi_is_private_var_path(path)) {
		return false;
	}
	if (domain == NULL || strcmp(domain, "NSPOSIXErrorDomain") != 0) {
		return false;
	}
	return code == RW_FP_POSIX_ENOTSUP;
}

static inline bool
rw_fp_mi_should_ignore_sinf_error(const char *progname, const char *domain, long code)
{
	if (progname == NULL || strcmp(progname, "installd") != 0) {
		return false;
	}
	if (domain == NULL || strcmp(domain, "MIInstallerErrorDomain") != 0) {
		return false;
	}
	return code == RW_FP_MI_ERR_SINF_NOT_VALID || code == RW_FP_MI_ERR_SINF_MISSING;
}

static inline bool
rw_fp_mi_has_app_suffix(const char *s, size_t len)
{
	if (s == NULL || len < 5u) {
		return false;
	}
	const char *suf = s + len - 4u;
	return suf[0] == '.' &&
	    (suf[1] == 'a' || suf[1] == 'A') &&
	    (suf[2] == 'p' || suf[2] == 'P') &&
	    (suf[3] == 'p' || suf[3] == 'P');
}

static inline bool
rw_fp_mi_normalize_app_bundle_path(const char *raw, char *out, size_t cap)
{
	static const char k_priv[] = RW_FP_APPS_ROOT_PRIV "/";
	static const char k_var[]  = RW_FP_APPS_ROOT_VAR "/";
	const char *rel = NULL;
	size_t rlen, rel_len, pos = 0u;

	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (raw == NULL || out == NULL || cap < 64u) {
		return false;
	}
	rlen = strlen(raw);
	while (rlen > 1u && raw[rlen - 1u] == '/') {
		rlen--;
	}
	if (rlen >= 1024u) {
		return false;
	}
	for (size_t i = 0u; i < rlen; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (c < 0x20u || c == 0x7fu || c == '\\') {
			return false;
		}
	}
	if (rlen > sizeof(k_priv) - 1u && memcmp(raw, k_priv, sizeof(k_priv) - 1u) == 0) {
		rel = raw + (sizeof(k_priv) - 1u);
		rel_len = rlen - (sizeof(k_priv) - 1u);
	} else if (rlen > sizeof(k_var) - 1u && memcmp(raw, k_var, sizeof(k_var) - 1u) == 0) {
		rel = raw + (sizeof(k_var) - 1u);
		rel_len = rlen - (sizeof(k_var) - 1u);
	} else {
		return false;
	}
	if (rel_len < 5u || !rw_fp_mi_has_app_suffix(rel, rel_len)) {
		return false;
	}
	size_t seg_start = 0u;
	for (size_t i = 0u; i <= rel_len; i++) {
		if (i == rel_len || rel[i] == '/') {
			size_t slen = i - seg_start;
			if (slen == 0u) return false;
			if (slen == 1u && rel[seg_start] == '.') return false;
			if (slen == 2u && rel[seg_start] == '.' && rel[seg_start + 1u] == '.') return false;
			seg_start = i + 1u;
		}
	}
	if ((sizeof(k_priv) - 1u) + rel_len + 1u > cap) {
		return false;
	}
	rw_fp_append_bytes(out, cap, &pos, k_priv, sizeof(k_priv) - 1u);
	rw_fp_append_bytes(out, cap, &pos, rel, rel_len);
	return pos == (sizeof(k_priv) - 1u) + rel_len;
}

static inline bool
rw_fp_mi_format_req_paths(const char *apps_root, int pid, uint32_t seq,
    char *tmp_out, size_t tmp_cap, char *req_out, size_t req_cap)
{
	size_t p1 = 0u, p2 = 0u;
	if (tmp_out != NULL && tmp_cap > 0u) tmp_out[0] = '\0';
	if (req_out != NULL && req_cap > 0u) req_out[0] = '\0';
	if (apps_root == NULL || apps_root[0] != '/' || pid <= 0 ||
	    tmp_out == NULL || req_out == NULL || tmp_cap < 48u || req_cap < 48u) {
		return false;
	}
	size_t rlen = strlen(apps_root);
	while (rlen > 1u && apps_root[rlen - 1u] == '/') rlen--;
	if (rlen + 36u >= tmp_cap || rlen + 36u >= req_cap) {
		return false;
	}
	rw_fp_append_bytes(tmp_out, tmp_cap, &p1, apps_root, rlen);
	rw_fp_append_cstr(tmp_out, tmp_cap, &p1, "/.rw_fpdec_tmp_");
	rw_fp_append_dec(tmp_out, tmp_cap, &p1, pid);
	rw_fp_append_cstr(tmp_out, tmp_cap, &p1, "_");
	rw_fp_append_dec(tmp_out, tmp_cap, &p1, (int)(seq & 0x7fffffffu));

	rw_fp_append_bytes(req_out, req_cap, &p2, apps_root, rlen);
	rw_fp_append_cstr(req_out, req_cap, &p2, "/.rw_fpdec_req_");
	rw_fp_append_dec(req_out, req_cap, &p2, pid);
	rw_fp_append_cstr(req_out, req_cap, &p2, "_");
	rw_fp_append_dec(req_out, req_cap, &p2, (int)(seq & 0x7fffffffu));
	return p1 > rlen + 16u && p2 > rlen + 16u;
}

/* ---- HFS+ clonefile/clonefileat ENOTSUP/ERANGE -> copyfile fallback ---- */

static int
rw_fp_copyfile_fallback(const char *src, const char *dst, uint32_t flags)
{
	if (src == NULL || dst == NULL) {
		errno = EINVAL;
		return -1;
	}
	copyfile_flags_t cflags = COPYFILE_ALL | COPYFILE_RECURSIVE;
	if ((flags & CLONE_NOFOLLOW) != 0u) {
		cflags |= COPYFILE_NOFOLLOW;
	}
	return copyfile(src, dst, NULL, cflags);
}

static int
rw_fp_clonefile_interpose(const char *src, const char *dst, uint32_t flags)
{
	int rc = clonefile(src, dst, flags);
	if (rc == 0 || __atomic_load_n(&g_fp_mi_enabled, __ATOMIC_ACQUIRE) == 0) {
		return rc;
	}
	int orig_err = errno;
	if (orig_err == ENOTSUP || orig_err == ERANGE || orig_err == EXDEV) {
		if (rw_fp_copyfile_fallback(src, dst, flags) == 0) {
			return 0;
		}
		errno = orig_err;
	}
	return rc;
}

static bool
rw_fp_resolve_dirfd_path(int dirfd, const char *rel, char out[PATH_MAX])
{
	if (rel == NULL || rel[0] == '\0') {
		return false;
	}
	if (rel[0] == '/') {
		size_t n = strlen(rel);
		if (n >= PATH_MAX) return false;
		memcpy(out, rel, n + 1u);
		return true;
	}
	if (dirfd == AT_FDCWD) {
		char cwd[PATH_MAX];
		if (getcwd(cwd, sizeof(cwd)) == NULL) return false;
		int n = snprintf(out, PATH_MAX, "%s/%s", cwd, rel);
		return n > 0 && n < PATH_MAX;
	}
	char base[PATH_MAX];
	if (fcntl(dirfd, F_GETPATH, base) != 0) {
		return false;
	}
	int n = snprintf(out, PATH_MAX, "%s/%s", base, rel);
	return n > 0 && n < PATH_MAX;
}

static int
rw_fp_clonefileat_interpose(int src_dirfd, const char *src, int dst_dirfd, const char *dst, uint32_t flags)
{
	int rc = clonefileat(src_dirfd, src, dst_dirfd, dst, flags);
	if (rc == 0 || __atomic_load_n(&g_fp_mi_enabled, __ATOMIC_ACQUIRE) == 0) {
		return rc;
	}
	int orig_err = errno;
	if (orig_err == ENOTSUP || orig_err == ERANGE || orig_err == EXDEV) {
		char src_full[PATH_MAX], dst_full[PATH_MAX];
		if (rw_fp_resolve_dirfd_path(src_dirfd, src, src_full) &&
		    rw_fp_resolve_dirfd_path(dst_dirfd, dst, dst_full) &&
		    rw_fp_copyfile_fallback(src_full, dst_full, flags) == 0) {
			return 0;
		}
		errno = orig_err;
	}
	return rc;
}

RW_FP_DYLD_INTERPOSE(rw_fp_clonefile_interpose, clonefile)
RW_FP_DYLD_INTERPOSE(rw_fp_clonefileat_interpose, clonefileat)

/* ---- ObjC MobileInstallation hooks ---- */

static bool
rw_fp_responds(id obj, SEL sel)
{
	if (obj == nil || sel == NULL) {
		return false;
	}
	return ((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"), sel) != NO;
}

typedef BOOL (*rw_fp_mi_copy_fn)(id self, SEL _cmd, id src, id dst, BOOL fail_if_missing,
    BOOL always_clone, BOOL ignore_errors, id *err);
typedef id (*rw_fp_mi_stage_copy10_fn)(id self, SEL _cmd, id url, id item_name, id staging_dir,
    int staging_mode, uint32_t uid, uint32_t gid, int data_protection_class,
    BOOL *has_symlink, id *err);
typedef BOOL (*rw_fp_mi_stage_url9_fn)(id self, SEL _cmd, id url, id item_name, id staging_dir,
    int staging_mode, uint32_t uid, uint32_t gid, BOOL *has_symlink, id *err);
typedef BOOL (*rw_fp_mi_set_dp_fn)(id self, SEL _cmd, id url, int to_class, id predicate, id *err);
typedef BOOL (*rw_fp_mi_validate_sinf_fn)(id self, SEL _cmd, id *err);
typedef BOOL (*rw_fp_mi_finalize_fn)(id self, SEL _cmd, id *err);

static rw_fp_mi_copy_fn g_orig_mi_copy;
static rw_fp_mi_stage_copy10_fn g_orig_mi_stage_copy10;
static rw_fp_mi_stage_url9_fn g_orig_mi_stage_copy9;
static rw_fp_mi_stage_url9_fn g_orig_mi_stage_url;
static rw_fp_mi_set_dp_fn g_orig_mi_set_dp;
static rw_fp_mi_validate_sinf_fn g_orig_mi_validate_sinf;
static rw_fp_mi_validate_sinf_fn g_orig_mi_validate_sinfs_bundle;
static rw_fp_mi_finalize_fn g_orig_mi_finalize;

static int g_mi_copy_hooked;
static int g_mi_stage_copy_hooked;
static int g_mi_stage_url_hooked;
static int g_mi_set_dp_hooked;
static int g_mi_apfs_opt_hooked;
static int g_mi_validate_sinf_hooked;
static int g_mi_validate_sinfs_bundle_hooked;
static int g_mi_finalize_hooked;
static int g_mi_armed_logged;
static uint32_t g_mi_fpdec_req_seq;

static void
rw_fp_mi_console_log(const char *msg)
{
	if (msg == NULL || msg[0] == '\0') {
		return;
	}
	size_t len = strlen(msg);
	int cfd = open("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (cfd >= 0) {
		ssize_t ignored = write(cfd, msg, len);
		(void)ignored;
		close(cfd);
	}
}

static const char *
rw_fp_mi_path_basename(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return "?";
	}
	const char *sl = strrchr(path, '/');
	return (sl != NULL && sl[1] != '\0') ? (sl + 1) : path;
}

static BOOL
rw_fp_hook_mi_copy(id self, SEL _cmd, id src, id dst, BOOL fail_if_missing,
    BOOL always_clone, BOOL ignore_errors, id *err)
{
	rw_fp_mi_copy_fn orig = __atomic_load_n(&g_orig_mi_copy, __ATOMIC_ACQUIRE);

	(void)always_clone;
	if (orig == NULL) {
		return NO;
	}
	return orig(self, _cmd, src, dst, fail_if_missing, NO, ignore_errors, err);
}

static id
rw_fp_hook_mi_stage_copy10(id self, SEL _cmd, id url, id item_name, id staging_dir,
    int staging_mode, uint32_t uid, uint32_t gid, int data_protection_class,
    BOOL *has_symlink, id *err)
{
	rw_fp_mi_stage_copy10_fn orig = __atomic_load_n(&g_orig_mi_stage_copy10, __ATOMIC_ACQUIRE);

	if (orig == NULL) {
		return nil;
	}
	return orig(self, _cmd, url, item_name, staging_dir,
	    rw_fp_mi_map_staging_mode(staging_mode), uid, gid, data_protection_class,
	    has_symlink, err);
}

static BOOL
rw_fp_hook_mi_stage_copy9(id self, SEL _cmd, id url, id item_name, id staging_dir,
    int staging_mode, uint32_t uid, uint32_t gid, BOOL *has_symlink, id *err)
{
	rw_fp_mi_stage_url9_fn orig = __atomic_load_n(&g_orig_mi_stage_copy9, __ATOMIC_ACQUIRE);

	if (orig == NULL) {
		return NO;
	}
	return orig(self, _cmd, url, item_name, staging_dir,
	    rw_fp_mi_map_staging_mode(staging_mode), uid, gid, has_symlink, err);
}

static BOOL
rw_fp_hook_mi_stage_url(id self, SEL _cmd, id url, id item_name, id staging_dir,
    int staging_mode, uint32_t uid, uint32_t gid, BOOL *has_symlink, id *err)
{
	rw_fp_mi_stage_url9_fn orig = __atomic_load_n(&g_orig_mi_stage_url, __ATOMIC_ACQUIRE);

	if (orig == NULL) {
		return NO;
	}
	return orig(self, _cmd, url, item_name, staging_dir,
	    rw_fp_mi_map_staging_mode(staging_mode), uid, gid, has_symlink, err);
}

static BOOL
rw_fp_hook_mi_perform_apfs_clone(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static void
rw_fp_error_domain_and_code(id err_obj, const char **domain_out, long *code_out)
{
	if (domain_out != NULL) *domain_out = NULL;
	if (code_out != NULL) *code_out = 0L;
	if (err_obj == nil) return;

	SEL sel_domain = sel_registerName("domain");
	SEL sel_code = sel_registerName("code");
	SEL sel_utf8 = sel_registerName("UTF8String");
	if (domain_out != NULL && rw_fp_responds(err_obj, sel_domain)) {
		id dom = ((id (*)(id, SEL))objc_msgSend)(err_obj, sel_domain);
		if (dom != nil && rw_fp_responds(dom, sel_utf8)) {
			*domain_out = ((const char *(*)(id, SEL))objc_msgSend)(dom, sel_utf8);
		}
	}
	if (code_out != NULL && rw_fp_responds(err_obj, sel_code)) {
		*code_out = ((long (*)(id, SEL))objc_msgSend)(err_obj, sel_code);
	}
}

static BOOL
rw_fp_hook_mi_set_dp(id self, SEL _cmd, id url, int to_class, id predicate, id *err)
{
	rw_fp_mi_set_dp_fn orig = __atomic_load_n(&g_orig_mi_set_dp, __ATOMIC_ACQUIRE);
	id local_err = nil;

	if (orig == NULL) {
		return NO;
	}
	BOOL ok = orig(self, _cmd, url, to_class, predicate, &local_err);
	if (ok != NO) {
		if (err != NULL) *err = local_err;
		return ok;
	}
	if (url != nil && local_err != nil) {
		SEL sel_path = sel_registerName("path");
		SEL sel_utf8 = sel_registerName("UTF8String");
		const char *path = NULL;
		const char *dom = NULL;
		long code = 0L;

		if (rw_fp_responds(url, sel_path)) {
			id path_obj = ((id (*)(id, SEL))objc_msgSend)(url, sel_path);
			if (path_obj != nil && rw_fp_responds(path_obj, sel_utf8)) {
				path = ((const char *(*)(id, SEL))objc_msgSend)(path_obj, sel_utf8);
			}
		}
		rw_fp_error_domain_and_code(local_err, &dom, &code);
		if (rw_fp_mi_should_ignore_dp_error(path, dom, code)) {
			if (err != NULL) *err = nil;
			return YES;
		}
	}
	if (err != NULL) *err = local_err;
	return NO;
}

static BOOL
rw_fp_hook_mi_validate_sinf_common(rw_fp_mi_validate_sinf_fn orig, id self, SEL _cmd, id *err)
{
	id local_err = nil;

	if (orig == NULL) {
		return NO;
	}
	BOOL ok = orig(self, _cmd, &local_err);
	if (ok != NO) {
		if (err != NULL) *err = local_err;
		return ok;
	}
	if (local_err != nil) {
		const char *dom = NULL;
		long code = 0L;
		rw_fp_error_domain_and_code(local_err, &dom, &code);
		if (rw_fp_mi_should_ignore_sinf_error(getprogname(), dom, code)) {
			if (err != NULL) *err = nil;
			return YES;
		}
	}
	if (err != NULL) *err = local_err;
	return NO;
}

static BOOL
rw_fp_hook_mi_validate_sinf(id self, SEL _cmd, id *err)
{
	return rw_fp_hook_mi_validate_sinf_common(
	    __atomic_load_n(&g_orig_mi_validate_sinf, __ATOMIC_ACQUIRE), self, _cmd, err);
}

static BOOL
rw_fp_hook_mi_validate_sinfs_bundle(id self, SEL _cmd, id *err)
{
	return rw_fp_hook_mi_validate_sinf_common(
	    __atomic_load_n(&g_orig_mi_validate_sinfs_bundle, __ATOMIC_ACQUIRE), self, _cmd, err);
}

static bool
rw_fp_mi_is_installd(void)
{
	int cached = __atomic_load_n(&g_fp_mi_installd_cached, __ATOMIC_ACQUIRE);
	if (cached < 0) {
		const char *prog = getprogname();
		cached = (prog != NULL && strcmp(prog, "installd") == 0) ? 1 : 0;
		__atomic_store_n(&g_fp_mi_installd_cached, cached, __ATOMIC_RELEASE);
	}
	return cached != 0;
}

static const char *
rw_fp_mi_url_fsrep(id url)
{
	if (url == nil) return NULL;
	SEL sel_fs = sel_registerName("fileSystemRepresentation");
	if (rw_fp_responds(url, sel_fs)) {
		return ((const char *(*)(id, SEL))objc_msgSend)(url, sel_fs);
	}
	SEL sel_path = sel_registerName("path");
	SEL sel_utf8 = sel_registerName("UTF8String");
	if (rw_fp_responds(url, sel_path)) {
		id p = ((id (*)(id, SEL))objc_msgSend)(url, sel_path);
		if (p != nil && rw_fp_responds(p, sel_utf8)) {
			return ((const char *(*)(id, SEL))objc_msgSend)(p, sel_utf8);
		}
	}
	return NULL;
}

static bool
rw_fp_mi_find_app_in_container_dir(const char *container_path, char *out, size_t cap)
{
	if (container_path == NULL || container_path[0] != '/') return false;
	int dfd = open(container_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dfd < 0) return false;
	DIR *d = fdopendir(dfd);
	if (d == NULL) {
		close(dfd);
		return false;
	}
	struct dirent *de;
	bool found = false;
	while ((de = readdir(d)) != NULL) {
		size_t nl = strlen(de->d_name);
		if (de->d_name[0] == '.' || !rw_fp_mi_has_app_suffix(de->d_name, nl)) {
			continue;
		}
		char cand[1024];
		int n = snprintf(cand, sizeof(cand), "%s/%s", container_path, de->d_name);
		if (n > 0 && (size_t)n < sizeof(cand) &&
		    rw_fp_mi_normalize_app_bundle_path(cand, out, cap)) {
			found = true;
			break;
		}
	}
	closedir(d);
	return found;
}

static bool
rw_fp_mi_resolve_live_bundle_path(id installable, char *out, size_t cap)
{
	SEL sel_bc = sel_registerName("bundleContainer");
	SEL sel_bun = sel_registerName("bundle");
	SEL sel_burl = sel_registerName("bundleURL");
	SEL sel_curl = sel_registerName("containerURL");
	SEL sel_je = sel_registerName("journalEntry");

	id bc = rw_fp_responds(installable, sel_bc)
	    ? ((id (*)(id, SEL))objc_msgSend)(installable, sel_bc) : nil;
	if (bc != nil && rw_fp_responds(bc, sel_bun)) {
		id b = ((id (*)(id, SEL))objc_msgSend)(bc, sel_bun);
		if (b != nil && rw_fp_responds(b, sel_burl)) {
			const char *p = rw_fp_mi_url_fsrep(((id (*)(id, SEL))objc_msgSend)(b, sel_burl));
			if (p != NULL && rw_fp_mi_normalize_app_bundle_path(p, out, cap)) {
				return true;
			}
		}
	}
	if (rw_fp_responds(installable, sel_bun)) {
		id b = ((id (*)(id, SEL))objc_msgSend)(installable, sel_bun);
		if (b != nil && rw_fp_responds(b, sel_burl)) {
			const char *p = rw_fp_mi_url_fsrep(((id (*)(id, SEL))objc_msgSend)(b, sel_burl));
			if (p != NULL && rw_fp_mi_normalize_app_bundle_path(p, out, cap)) {
				return true;
			}
		}
	}
	if (bc != nil && rw_fp_responds(bc, sel_curl)) {
		const char *cp = rw_fp_mi_url_fsrep(((id (*)(id, SEL))objc_msgSend)(bc, sel_curl));
		if (rw_fp_mi_find_app_in_container_dir(cp, out, cap)) {
			return true;
		}
	}
	if (rw_fp_responds(installable, sel_je)) {
		id je = ((id (*)(id, SEL))objc_msgSend)(installable, sel_je);
		if (je != nil && rw_fp_responds(je, sel_bc)) {
			id jbc = ((id (*)(id, SEL))objc_msgSend)(je, sel_bc);
			if (jbc != nil && rw_fp_responds(jbc, sel_curl)) {
				const char *cp = rw_fp_mi_url_fsrep(((id (*)(id, SEL))objc_msgSend)(jbc, sel_curl));
				if (rw_fp_mi_find_app_in_container_dir(cp, out, cap)) {
					return true;
				}
			}
		}
	}
	return false;
}

static bool
rw_fp_mi_try_http_decrypt(const char *bundle_path)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return false;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(6969);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
	if (rc < 0 && errno != EINPROGRESS) {
		close(fd);
		return false;
	}
	if (rc < 0) {
		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr = poll(&pfd, 1, 1500);
		int soerr = 0;
		socklen_t slen = sizeof(soerr);
		if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
			close(fd);
			return false;
		}
	}
	if (fl >= 0) (void)fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
	struct timeval stv = { 5, 0 };
	struct timeval rtv = { 60, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

	size_t blen = strlen(bundle_path);
	char req[1408];
	int rlen = snprintf(req, sizeof(req),
	    "POST /v1/fairplay/decrypt HTTP/1.1\r\n"
	    "Host: 127.0.0.1:6969\r\n"
	    "Content-Type: text/plain\r\n"
	    "Content-Length: %zu\r\n"
	    "Connection: close\r\n\r\n%s",
	    blen, bundle_path);
	if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
		close(fd);
		return false;
	}
	size_t off = 0u;
	while (off < (size_t)rlen) {
		ssize_t nw = send(fd, req + off, (size_t)rlen - off, 0);
		if (nw < 0 && errno == EINTR) continue;
		if (nw <= 0) {
			close(fd);
			return false;
		}
		off += (size_t)nw;
	}
	char resp[512];
	size_t got = 0u;
	for (;;) {
		ssize_t nr = recv(fd, resp + got, sizeof(resp) - 1u - got, 0);
		if (nr < 0 && errno == EINTR) continue;
		if (nr <= 0) break;
		got += (size_t)nr;
		if (got >= sizeof(resp) - 1u) {
			char drain[256];
			while (recv(fd, drain, sizeof(drain), 0) > 0) {}
			break;
		}
	}
	close(fd);
	resp[got] = '\0';
	return got >= 12u && strncmp(resp, "HTTP/1.", 7u) == 0 && strstr(resp, " 200 ") != NULL;
}

static bool
rw_fp_mi_sync_decrypt_bundle(const char *bundle_path, const char **via_out)
{
	if (via_out != NULL) *via_out = "none";
	if (bundle_path == NULL || bundle_path[0] == '\0') return false;
	if (rw_fp_mi_try_http_decrypt(bundle_path)) {
		if (via_out != NULL) *via_out = "http";
		return true;
	}
	/* Sandbox-proof fallback: atomic req file in apps_root wakes redwood_anisetted kqueue immediately (0 ms debounce). */
	char tmp_path[192], req_path[192];
	uint32_t seq = __atomic_fetch_add(&g_mi_fpdec_req_seq, 1u, __ATOMIC_RELAXED) + 1u;
	if (!rw_fp_mi_format_req_paths(RW_FP_APPS_ROOT_PRIV, (int)getpid(), seq,
	    tmp_path, sizeof(tmp_path), req_path, sizeof(req_path))) {
		if (via_out != NULL) *via_out = "req_fmt_err";
		return false;
	}
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0) {
		if (via_out != NULL) *via_out = "req_open_err";
		return false;
	}
	size_t blen = strlen(bundle_path);
	bool wr_ok = true;
	size_t off = 0u;
	while (off < blen) {
		ssize_t nw = write(fd, bundle_path + off, blen - off);
		if (nw < 0 && errno == EINTR) continue;
		if (nw <= 0) { wr_ok = false; break; }
		off += (size_t)nw;
	}
	if (wr_ok) {
		const char nl = '\n';
		ssize_t nw = write(fd, &nl, 1u);
		if (nw != 1) wr_ok = false;
	}
	(void)fchmod(fd, 0644);
	if (close(fd) != 0) wr_ok = false;
	if (!wr_ok || rename(tmp_path, req_path) != 0) {
		(void)unlink(tmp_path);
		if (via_out != NULL) *via_out = "req_rename_err";
		return false;
	}
	/* Wait bounded up to 60s in 50ms steps until redwood_anisetted finishes decryption and unlinks req_path. */
	for (unsigned step = 0u; step < 1200u; step++) {
		if (access(req_path, F_OK) != 0) {
			if (via_out != NULL) *via_out = "req_file";
			return true;
		}
		(void)usleep(50000u);
	}
	(void)unlink(req_path);
	if (via_out != NULL) *via_out = "req_timeout";
	return false;
}

static BOOL
rw_fp_hook_mi_finalize_install(id self, SEL _cmd, id *err)
{
	rw_fp_mi_finalize_fn orig = __atomic_load_n(&g_orig_mi_finalize, __ATOMIC_ACQUIRE);

	if (orig == NULL) {
		return NO;
	}
	BOOL ok = orig(self, _cmd, err);
	if (ok == NO || self == nil) {
		return ok;
	}
	SEL sel_ph = sel_registerName("isPlaceholderInstall");
	if (rw_fp_responds(self, sel_ph) && ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_ph) != NO) {
		return YES;
	}
	char bundle_path[1024];
	if (!rw_fp_mi_resolve_live_bundle_path(self, bundle_path, sizeof(bundle_path))) {
		return YES;
	}
	char sc_dir[1056];
	int sn = snprintf(sc_dir, sizeof(sc_dir), "%s/SC_Info", bundle_path);
	struct stat scst;
	if (sn <= 0 || (size_t)sn >= sizeof(sc_dir) || stat(sc_dir, &scst) != 0 || !S_ISDIR(scst.st_mode)) {
		return YES;
	}
	const char *bname = rw_fp_mi_path_basename(bundle_path);
	/* Fast exit when no FairPlay credentials are armed on device (1 concise summary line for SC_Info bundles). */
	if (access(RW_FP_ARMED_MARKER_PATH, F_OK) != 0) {
		char line[256];
		(void)snprintf(line, sizeof(line),
		    "redwood_fp_mi[installd]: finalize bundle=%.96s armed=0 skip=no_marker\n", bname);
		rw_fp_mi_console_log(line);
		return YES;
	}
	const char *via = "none";
	bool dec_ok = rw_fp_mi_sync_decrypt_bundle(bundle_path, &via);
	char line[256];
	(void)snprintf(line, sizeof(line),
	    "redwood_fp_mi[installd]: finalize bundle=%.96s armed=1 via=%s ok=%d\n",
	    bname, via != NULL ? via : "none", dec_ok ? 1 : 0);
	rw_fp_mi_console_log(line);
	return YES;
}

static bool
rw_fp_mi_all_hooked(void)
{
	bool base = __atomic_load_n(&g_mi_copy_hooked, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&g_mi_stage_copy_hooked, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&g_mi_stage_url_hooked, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&g_mi_set_dp_hooked, __ATOMIC_ACQUIRE) != 0 &&
	    __atomic_load_n(&g_mi_apfs_opt_hooked, __ATOMIC_ACQUIRE) != 0;

	if (!base) {
		return false;
	}
	if (rw_fp_mi_is_installd()) {
		return __atomic_load_n(&g_mi_validate_sinf_hooked, __ATOMIC_ACQUIRE) != 0 &&
		    __atomic_load_n(&g_mi_validate_sinfs_bundle_hooked, __ATOMIC_ACQUIRE) != 0 &&
		    __atomic_load_n(&g_mi_finalize_hooked, __ATOMIC_ACQUIRE) != 0;
	}
	return true;
}

static bool
rw_fp_mi_try_install(void)
{
	Class fm = objc_getClass("MIFileManager");
	Class opt = objc_getClass("MIInstallOptions");

	if (fm != Nil) {
		if (__atomic_load_n(&g_mi_copy_hooked, __ATOMIC_ACQUIRE) == 0) {
			Method m = class_getInstanceMethod(fm,
			    sel_registerName("_copyItemAtURL:toURL:failIfSrcMissing:alwaysClone:ignoreErrors:error:"));
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_copy_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_copy, (rw_fp_mi_copy_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_copy);
				}
			}
		}
		if (__atomic_load_n(&g_mi_stage_copy_hooked, __ATOMIC_ACQUIRE) == 0) {
			/* Try iOS 16.5 9-arg signature first, then iOS 26 10-arg signature. */
			Method m9 = class_getInstanceMethod(fm,
			    sel_registerName("_stageURLByCopying:toItemName:inStagingDir:stagingMode:settingUID:gid:hasSymlink:error:"));
			Method m10 = (m9 == NULL) ? class_getInstanceMethod(fm,
			    sel_registerName("_stageURLByCopying:toItemName:inStagingDir:stagingMode:settingUID:gid:dataProtectionClass:hasSymlink:error:")) : NULL;
			if (m9 != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_stage_copy_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m9);
					__atomic_store_n(&g_orig_mi_stage_copy9, (rw_fp_mi_stage_url9_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m9, (IMP)rw_fp_hook_mi_stage_copy9);
				}
			} else if (m10 != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_stage_copy_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m10);
					__atomic_store_n(&g_orig_mi_stage_copy10, (rw_fp_mi_stage_copy10_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m10, (IMP)rw_fp_hook_mi_stage_copy10);
				}
			}
		}
		if (__atomic_load_n(&g_mi_stage_url_hooked, __ATOMIC_ACQUIRE) == 0) {
			Method m = class_getInstanceMethod(fm,
			    sel_registerName("stageURL:toItemName:inStagingDir:stagingMode:settingUID:gid:hasSymlink:error:"));
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_stage_url_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_stage_url, (rw_fp_mi_stage_url9_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_stage_url);
				}
			}
		}
		if (__atomic_load_n(&g_mi_set_dp_hooked, __ATOMIC_ACQUIRE) == 0) {
			Method m = class_getInstanceMethod(fm,
			    sel_registerName("setDataProtectionClassOfItemAtURL:toClass:ifPredicate:error:"));
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_set_dp_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_set_dp, (rw_fp_mi_set_dp_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_set_dp);
				}
			}
		}
	}
	if (opt != Nil && __atomic_load_n(&g_mi_apfs_opt_hooked, __ATOMIC_ACQUIRE) == 0) {
		Method m = class_getInstanceMethod(opt, sel_registerName("performAPFSClone"));
		if (m != NULL) {
			int expect = 0;
			if (__atomic_compare_exchange_n(&g_mi_apfs_opt_hooked, &expect, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_perform_apfs_clone);
			}
		}
	}
	if (rw_fp_mi_is_installd()) {
		if (__atomic_load_n(&g_mi_validate_sinf_hooked, __ATOMIC_ACQUIRE) == 0) {
			Class eb = objc_getClass("MIExecutableBundle");
			Method m = (eb != Nil) ? class_getInstanceMethod(eb, sel_registerName("validateSinfWithError:")) : NULL;
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_validate_sinf_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_validate_sinf, (rw_fp_mi_validate_sinf_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_validate_sinf);
				}
			}
		}
		if (__atomic_load_n(&g_mi_validate_sinfs_bundle_hooked, __ATOMIC_ACQUIRE) == 0) {
			Class ib = objc_getClass("MIInstallableBundle");
			Method m = (ib != Nil) ? class_getInstanceMethod(ib, sel_registerName("_validateSinfsWithError:")) : NULL;
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_validate_sinfs_bundle_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_validate_sinfs_bundle, (rw_fp_mi_validate_sinf_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_validate_sinfs_bundle);
				}
			}
		}
		if (__atomic_load_n(&g_mi_finalize_hooked, __ATOMIC_ACQUIRE) == 0) {
			Class ib = objc_getClass("MIInstallableBundle");
			Method m = (ib != Nil) ? class_getInstanceMethod(ib, sel_registerName("finalizeInstallationWithError:")) : NULL;
			if (m != NULL) {
				int expect = 0;
				if (__atomic_compare_exchange_n(&g_mi_finalize_hooked, &expect, 1, false,
				    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
					IMP prev = method_getImplementation(m);
					__atomic_store_n(&g_orig_mi_finalize, (rw_fp_mi_finalize_fn)prev, __ATOMIC_RELEASE);
					(void)method_setImplementation(m, (IMP)rw_fp_hook_mi_finalize_install);
				}
			}
		}
		if (__atomic_load_n(&g_mi_finalize_hooked, __ATOMIC_ACQUIRE) != 0) {
			int expect_log = 0;
			if (__atomic_compare_exchange_n(&g_mi_armed_logged, &expect_log, 1, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				char line[192];
				(void)snprintf(line, sizeof(line),
				    "redwood_fp_mi[installd]: armed finalize=1 sinf=%d/%d mi=%d/%d/%d/%d/%d\n",
				    __atomic_load_n(&g_mi_validate_sinf_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_validate_sinfs_bundle_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_copy_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_stage_copy_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_stage_url_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_set_dp_hooked, __ATOMIC_ACQUIRE),
				    __atomic_load_n(&g_mi_apfs_opt_hooked, __ATOMIC_ACQUIRE));
				rw_fp_mi_console_log(line);
			}
		}
	}
	return rw_fp_mi_all_hooked();
}

static void
rw_fp_mi_add_image(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (__atomic_load_n(&g_fp_in_add_image_register, __ATOMIC_ACQUIRE) != 0 || rw_fp_mi_all_hooked()) {
		return;
	}
	(void)rw_fp_mi_try_install();
}

__attribute__((constructor))
static void
rw_fp_mi_init(void)
{
	const char *disable = getenv("HAKIOS_DISABLE_INSTALLD_COMPAT");
	if (disable != NULL && strcmp(disable, "1") == 0) {
		return;
	}
	const char *prog = getprogname();
	if (!rw_fp_is_mi_prog(prog)) {
		return;
	}
	__atomic_store_n(&g_fp_mi_enabled, 1, __ATOMIC_RELEASE);
	if (rw_fp_mi_try_install()) {
		return;
	}
	__atomic_store_n(&g_fp_in_add_image_register, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_fp_mi_add_image);
	__atomic_store_n(&g_fp_in_add_image_register, 0, __ATOMIC_RELEASE);
	(void)rw_fp_mi_try_install();
}
