/*
 * r877 Q16-Fpdec-ZeroStorm (#1426/#1436):
 * Tier-2 clean-scan fingerprint cache for /private/var/hakios/fairplay/.last_clean_scan.
 * Computes a shallow (<2 ms) fingerprint over (apps_root mtime, cred_dir mtime, cred_count,
 * bundle_count, max_bundle_mtime). Any app install/update/removal or credential change
 * immediately invalidates the cache. Supports HAKIOS_FPDEC_FORCE_SCAN=1 escape hatch.
 */
#ifndef REDWOOD_FPDEC_CACHE_H
#define REDWOOD_FPDEC_CACHE_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RW_FPDEC_BOOT_DELAY_MS       30000LL
#define RW_FPDEC_CLEAN_CACHE_NAME    ".last_clean_scan"
#define RW_FPDEC_CLEAN_CACHE_MAGIC   "RW_FPDEC_CLEAN_V1"

typedef struct {
	int64_t apps_mtime_sec;
	int64_t apps_mtime_nsec;
	int64_t cred_mtime_sec;
	int64_t cred_mtime_nsec;
	uint64_t cred_count;
	uint64_t bundle_count;
	int64_t max_bundle_mtime_sec;
	int64_t max_bundle_mtime_nsec;
} rw_fpdec_clean_fp_t;

static inline bool
rw_fpdec_force_scan_env(const char *env_val)
{
	return env_val != NULL && env_val[0] == '1' && env_val[1] == '\0';
}

static inline void
rw_fpdec_stat_mtime(const struct stat *st, int64_t *sec_out, int64_t *nsec_out)
{
#ifdef __APPLE__
	*sec_out = (int64_t)st->st_mtimespec.tv_sec;
	*nsec_out = (int64_t)st->st_mtimespec.tv_nsec;
#else
	*sec_out = (int64_t)st->st_mtim.tv_sec;
	*nsec_out = (int64_t)st->st_mtim.tv_nsec;
#endif
}

static inline void
rw_fpdec_mtime_max(int64_t *cur_sec, int64_t *cur_nsec, int64_t s, int64_t ns)
{
	if (s > *cur_sec || (s == *cur_sec && ns > *cur_nsec)) {
		*cur_sec = s;
		*cur_nsec = ns;
	}
}

static inline bool
rw_fpdec_ends_with(const char *s, const char *suf)
{
	if (!s || !suf) return false;
	size_t sl = strlen(s), sufl = strlen(suf);
	return sl > sufl && strcmp(s + sl - sufl, suf) == 0;
}

static inline bool
rw_fpdec_ends_with_app(const char *name)
{
	return rw_fpdec_ends_with(name, ".app");
}

static inline bool
rw_fpdec_is_bundle_dir(const char *name)
{
	return rw_fpdec_ends_with(name, ".app") ||
	       rw_fpdec_ends_with(name, ".appex") ||
	       rw_fpdec_ends_with(name, ".framework") ||
	       rw_fpdec_ends_with(name, ".xpc");
}

static inline bool
rw_fpdec_is_container_list_dir(const char *name)
{
	if (!name) return false;
	return strcmp(name, "Frameworks") == 0 ||
	       strcmp(name, "SharedFrameworks") == 0 ||
	       strcmp(name, "PlugIns") == 0 ||
	       strcmp(name, "Extensions") == 0 ||
	       strcmp(name, "Watch") == 0 ||
	       strcmp(name, "AppClips") == 0 ||
	       strcmp(name, "XPCServices") == 0;
}

/* r878 Q17-Fpdec-900xFast (#1449/#1456): prune Data, Raw, _CodeSignature, .lproj, .bundle, .xcassets resource trees */
static inline bool
rw_fpdec_should_descend_dir(bool parent_is_container_list, const char *child_name)
{
	if (!child_name || child_name[0] == '.' || strcmp(child_name, "__MACOSX") == 0) return false;
	if (parent_is_container_list) return rw_fpdec_is_bundle_dir(child_name);
	return rw_fpdec_is_container_list_dir(child_name) || rw_fpdec_is_bundle_dir(child_name);
}

static inline bool
rw_fpdec_compute_fingerprint(
    const char *apps_root,
    const char *cred_dir,
    rw_fpdec_clean_fp_t *out)
{
	if (!apps_root || !cred_dir || !out) return false;
	memset(out, 0, sizeof(*out));

	struct stat ast, cst;
	if (lstat(apps_root, &ast) != 0 || S_ISLNK(ast.st_mode) || !S_ISDIR(ast.st_mode)) return false;
	if (lstat(cred_dir, &cst) != 0 || S_ISLNK(cst.st_mode) || !S_ISDIR(cst.st_mode)) return false;

	rw_fpdec_stat_mtime(&ast, &out->apps_mtime_sec, &out->apps_mtime_nsec);
	rw_fpdec_stat_mtime(&cst, &out->cred_mtime_sec, &out->cred_mtime_nsec);

	/* 1. Count credentials & fold max credential file mtime */
	DIR *cd = opendir(cred_dir);
	if (!cd) return false;
	struct dirent *de;
	while ((de = readdir(cd)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char p[PATH_MAX];
		int n = snprintf(p, sizeof(p), "%s/%s", cred_dir, de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(p)) continue;
		struct stat fst;
		if (lstat(p, &fst) != 0 || !S_ISREG(fst.st_mode)) continue;
		out->cred_count++;
		int64_t fs = 0, fns = 0;
		rw_fpdec_stat_mtime(&fst, &fs, &fns);
		rw_fpdec_mtime_max(&out->cred_mtime_sec, &out->cred_mtime_nsec, fs, fns);
	}
	closedir(cd);

	/* 2. Shallow 2-level lstat of apps_root/<UUID>/<App>.app (~15 dirs, <2 ms) */
	DIR *ad = opendir(apps_root);
	if (!ad) return false;
	while ((de = readdir(ad)) != NULL) {
		if (de->d_name[0] == '.') continue;
		char entry[PATH_MAX];
		int en = snprintf(entry, sizeof(entry), "%s/%s", apps_root, de->d_name);
		if (en <= 0 || (size_t)en >= sizeof(entry)) continue;
		struct stat est;
		if (lstat(entry, &est) != 0 || S_ISLNK(est.st_mode) || !S_ISDIR(est.st_mode)) continue;
		int64_t es = 0, ens = 0;
		rw_fpdec_stat_mtime(&est, &es, &ens);
		rw_fpdec_mtime_max(&out->max_bundle_mtime_sec, &out->max_bundle_mtime_nsec, es, ens);

		if (rw_fpdec_ends_with_app(de->d_name)) {
			out->bundle_count++;
			continue;
		}
		DIR *ud = opendir(entry);
		if (!ud) continue;
		struct dirent *ude;
		while ((ude = readdir(ud)) != NULL) {
			if (ude->d_name[0] == '.' || !rw_fpdec_ends_with_app(ude->d_name)) continue;
			char app_p[PATH_MAX];
			int an = snprintf(app_p, sizeof(app_p), "%s/%s", entry, ude->d_name);
			if (an <= 0 || (size_t)an >= sizeof(app_p)) continue;
			struct stat ust;
			if (lstat(app_p, &ust) != 0 || S_ISLNK(ust.st_mode) || !S_ISDIR(ust.st_mode)) continue;
			out->bundle_count++;
			int64_t us = 0, uns = 0;
			rw_fpdec_stat_mtime(&ust, &us, &uns);
			rw_fpdec_mtime_max(&out->max_bundle_mtime_sec, &out->max_bundle_mtime_nsec, us, uns);
		}
		closedir(ud);
	}
	closedir(ad);
	return true;
}

static inline bool
rw_fpdec_fp_equal(const rw_fpdec_clean_fp_t *a, const rw_fpdec_clean_fp_t *b)
{
	if (!a || !b) return false;
	return a->apps_mtime_sec == b->apps_mtime_sec &&
	       a->apps_mtime_nsec == b->apps_mtime_nsec &&
	       a->cred_mtime_sec == b->cred_mtime_sec &&
	       a->cred_mtime_nsec == b->cred_mtime_nsec &&
	       a->cred_count == b->cred_count &&
	       a->bundle_count == b->bundle_count &&
	       a->max_bundle_mtime_sec == b->max_bundle_mtime_sec &&
	       a->max_bundle_mtime_nsec == b->max_bundle_mtime_nsec;
}

static inline bool
rw_fpdec_load_clean_fp(const char *cache_path, rw_fpdec_clean_fp_t *out)
{
	if (!cache_path || !out) return false;
	memset(out, 0, sizeof(*out));
	int fd = open(cache_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) return false;
	char buf[256];
	ssize_t n = read(fd, buf, sizeof(buf) - 1u);
	close(fd);
	if (n <= 0) return false;
	buf[n] = '\0';

	char magic[32] = "";
	long long ams = 0, amns = 0, cms = 0, cmns = 0, bms = 0, bmns = 0;
	unsigned long long cc = 0, bc = 0;
	if (sscanf(buf, "%31s %lld %lld %lld %lld %llu %llu %lld %lld",
	        magic, &ams, &amns, &cms, &cmns, &cc, &bc, &bms, &bmns) != 9) {
		return false;
	}
	if (strcmp(magic, RW_FPDEC_CLEAN_CACHE_MAGIC) != 0) return false;
	out->apps_mtime_sec = (int64_t)ams;
	out->apps_mtime_nsec = (int64_t)amns;
	out->cred_mtime_sec = (int64_t)cms;
	out->cred_mtime_nsec = (int64_t)cmns;
	out->cred_count = (uint64_t)cc;
	out->bundle_count = (uint64_t)bc;
	out->max_bundle_mtime_sec = (int64_t)bms;
	out->max_bundle_mtime_nsec = (int64_t)bmns;
	return true;
}

static inline bool
rw_fpdec_save_clean_fp(const char *cache_path, const rw_fpdec_clean_fp_t *fp)
{
	if (!cache_path || !fp) return false;
	char tmp[PATH_MAX];
	int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", cache_path, (long)getpid());
	if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return false;

	char line[256];
	int ln = snprintf(line, sizeof(line), "%s %lld %lld %lld %lld %llu %llu %lld %lld\n",
	    RW_FPDEC_CLEAN_CACHE_MAGIC,
	    (long long)fp->apps_mtime_sec, (long long)fp->apps_mtime_nsec,
	    (long long)fp->cred_mtime_sec, (long long)fp->cred_mtime_nsec,
	    (unsigned long long)fp->cred_count, (unsigned long long)fp->bundle_count,
	    (long long)fp->max_bundle_mtime_sec, (long long)fp->max_bundle_mtime_nsec);
	if (ln <= 0 || (size_t)ln >= sizeof(line)) return false;

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) return false;
	ssize_t wr = write(fd, line, (size_t)ln);
	(void)fsync(fd);
	close(fd);
	if (wr != (ssize_t)ln) {
		(void)unlink(tmp);
		return false;
	}
	if (rename(tmp, cache_path) != 0) {
		(void)unlink(tmp);
		return false;
	}
	return true;
}

#endif /* REDWOOD_FPDEC_CACHE_H */
