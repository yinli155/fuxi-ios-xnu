/*
 * stage0dsu.c - Static no-dyld PID 1 UFS-root bootstrap switcher for Xiaomi 13 (fuxi) r696.
 *
 * Deployed as /sbin/launchd inside fuxi-bootstrap-r696.apfs (single RAM disk /dev/md0).
 * Because the ~43 MiB bootstrap image carries neither /usr/lib/dyld nor the dyld shared
 * cache, this binary is compiled as a freestanding static ARM64 Mach-O (LC_UNIXTHREAD,
 * 0 LC_LOAD_DYLINKER, 0 LC_LOAD_DYLIB) issuing raw XNU BSD syscalls via `svc #0x80`.
 *
 * Verified XNU 8796.121.2 (iOS 16.5 / 20F66) kernel ABI contracts:
 *   1. apfs_mount() (bsd/miscfs/apfs/apfs_vfsops.c:L1215-1251):
 *      Takes a NUL-terminated block device path string ("/dev/ufs_darwin_root") directly
 *      via copyinstr(data, path, MAXPATHLEN, &len) -- NOT Apple's closed struct apfs_mount_args.
 *   2. sysctl kern.hakios_switch_root (bsd/dev/hakios.apfs_check.c:L1744-1782):
 *      PID 1 root only, once. Writes "INCOMING OUTGOING" where OUTGOING has no leading slash
 *      ("/flash redwood", len=14). Kernel appends NUL and calls vfs_switch_root("/flash",
 *      "redwood", 0), preserving /dev on the new root and mounting the old md0 root on /redwood.
 *   3. Post-switch topology matches dual-RAM-disk mode 100%:
 *      / -> /dev/ufs_darwin_root (fuxi-resident-r231.apfs), /dev -> devfs,
 *      /redwood -> md0 (fuxi-bootstrap-r696.apfs), so execve("/redwood/sbin/init") hands off
 *      directly to the unmodified /redwood/sbin/init and /sbin/launchd.darwin.
 */

#include <stddef.h>
#include <stdint.h>

/* ---- XNU 8796.121.2 BSD syscall numbers (bsd/kern/syscalls.master) ---- */
enum {
	STAGE0_SYS_exit           = 1,
	STAGE0_SYS_write          = 4,
	STAGE0_SYS_open           = 5,
	STAGE0_SYS_close          = 6,
	STAGE0_SYS_chdir          = 12,
	STAGE0_SYS_reboot         = 55,
	STAGE0_SYS_execve         = 59,
	STAGE0_SYS_dup2           = 90,
	STAGE0_SYS_select         = 93,
	STAGE0_SYS_gettimeofday   = 116,
	STAGE0_SYS_mount          = 167,
	STAGE0_SYS_sysctlbyname   = 274,
	STAGE0_SYS_stat64         = 338,
};

#define STAGE0_O_RDWR       2
#define STAGE0_MNT_RDONLY   0x00000001
#define STAGE0_RB_HALT      0x08

#define STAGE0_S_IFMT       0170000u
#define STAGE0_S_IFDIR      0040000u
#define STAGE0_S_IFBLK      0060000u
#define STAGE0_S_IFREG      0100000u

#define STAGE0_POLL_INTERVAL_US   10000u   /* 10 ms per poll */
#define STAGE0_POLL_TIMEOUT_MS    15000u   /* 15 s hard upper bound */
#define STAGE0_POLL_MAX_ITERS     1500u    /* monotonic fallback bound */
#define STAGE0_HALT_FLUSH_US      100000u  /* 100 ms console flush before halt */

#define STAGE0_CONSOLE_PATH       "/dev/console"
#define STAGE0_UFS_ROOT_DEV       "/dev/ufs_darwin_root"
#define STAGE0_FLASH_MNT          "/flash"
#define STAGE0_SWITCH_SYSCTL      "kern.hakios_switch_root"
#define STAGE0_SWITCH_ARG         "/flash redwood"
#define STAGE0_NEXT_INIT          "/redwood/sbin/init"
#define STAGE0_DARWIN_LAUNCHD     "/sbin/launchd.darwin"

/* ---- Exact XNU ARM64 user64 ABI structs (bsd/sys/stat.h, bsd/kern/kern_time.c) ---- */
typedef struct stage0_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
} stage0_timespec_t;

typedef struct stage0_timeval {
	int64_t tv_sec;
	int32_t tv_usec;
	int32_t _pad;
} stage0_timeval_t;

typedef struct stage0_stat64 {
	int32_t           st_dev;
	uint16_t          st_mode;
	uint16_t          st_nlink;
	uint64_t          st_ino;
	uint32_t          st_uid;
	uint32_t          st_gid;
	int32_t           st_rdev;
	stage0_timespec_t st_atimespec;
	stage0_timespec_t st_mtimespec;
	stage0_timespec_t st_ctimespec;
	stage0_timespec_t st_birthtimespec;
	int64_t           st_size;
	int64_t           st_blocks;
	int32_t           st_blksize;
	uint32_t          st_flags;
	uint32_t          st_gen;
	int32_t           st_lspare;
	int64_t           st_qspare[2];
} stage0_stat64_t;

_Static_assert(sizeof(stage0_timespec_t) == 16, "user64_timespec must be 16 bytes");
_Static_assert(sizeof(stage0_timeval_t) == 16, "user64_timeval must be 16 bytes");
_Static_assert(sizeof(stage0_stat64_t) == 144, "user64_stat64 must be 144 bytes");
_Static_assert(offsetof(stage0_stat64_t, st_mode) == 4, "st_mode offset mismatch");
_Static_assert(offsetof(stage0_stat64_t, st_ino) == 8, "st_ino offset mismatch");
_Static_assert(offsetof(stage0_stat64_t, st_atimespec) == 32, "st_atimespec offset mismatch");
_Static_assert(offsetof(stage0_stat64_t, st_size) == 96, "st_size offset mismatch");
_Static_assert(sizeof(STAGE0_SWITCH_ARG) - 1 == 14, "switch_root arg length mismatch");

int g_stage0_errno = 0;

/* ---- Low-level entry & raw ARM64 XNU syscall bridge ---- */
#ifndef STAGE0DSU_HOST_TEST

long stage0_syscall(long number, long a, long b, long c, long d, long e, long f);
void stage0dsu_entry(long *sp) __attribute__((used, noreturn));

__asm__(
	".text\n"
	".align 2\n"
	".globl _start\n"
	"_start:\n"
	"	mov	x0, sp\n"
	"	and	sp, x0, #0xfffffffffffffff0\n"
	"	mov	x29, #0\n"
	"	mov	x30, #0\n"
	"	bl	_stage0dsu_entry\n"
	"	brk	#1\n"
	"\n"
	".globl _stage0_syscall\n"
	"_stage0_syscall:\n"
	"	mov	x16, x0\n"
	"	mov	x0, x1\n"
	"	mov	x1, x2\n"
	"	mov	x2, x3\n"
	"	mov	x3, x4\n"
	"	mov	x4, x5\n"
	"	mov	x5, x6\n"
	"	svc	#0x80\n"
	"	b.cs	Lstage0_err\n"
	"	ret\n"
	"Lstage0_err:\n"
	"	adrp	x9, _g_stage0_errno@PAGE\n"
	"	str	w0, [x9, _g_stage0_errno@PAGEOFF]\n"
	"	mov	x0, #-1\n"
	"	ret\n"
);

/* Freestanding memset/bzero in case compiler lowers aggregate zeroing to libcalls. */
void *
memset(void *dst, int c, size_t n)
{
	volatile unsigned char *p = (volatile unsigned char *)dst;
	while (n--) {
		*p++ = (unsigned char)c;
	}
	return dst;
}

void
bzero(void *dst, size_t n)
{
	(void)memset(dst, 0, n);
}

#else /* STAGE0DSU_HOST_TEST */

/* Host unit test harness injects deterministic mock syscalls via stage0_syscall(). */
extern long stage0_syscall(long number, long a, long b, long c, long d, long e, long f);

#endif /* STAGE0DSU_HOST_TEST */

#define SC(num, a, b, c, d, e, f) \
	stage0_syscall((long)(num), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

static size_t
s0_strlen(const char *s)
{
	size_t n = 0;
	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static long
s0_write(int fd, const void *buf, size_t len)
{
	return SC(STAGE0_SYS_write, fd, buf, len, 0, 0, 0);
}

static int
s0_open(const char *path, int flags, int mode)
{
	return (int)SC(STAGE0_SYS_open, path, flags, mode, 0, 0, 0);
}

static int
s0_close(int fd)
{
	return (int)SC(STAGE0_SYS_close, fd, 0, 0, 0, 0, 0);
}

static int
s0_dup2(int from, int to)
{
	return (int)SC(STAGE0_SYS_dup2, from, to, 0, 0, 0, 0);
}

static int
s0_chdir(const char *path)
{
	return (int)SC(STAGE0_SYS_chdir, path, 0, 0, 0, 0, 0);
}

static int
s0_stat64(const char *path, stage0_stat64_t *st)
{
	return (int)SC(STAGE0_SYS_stat64, path, st, 0, 0, 0, 0);
}

static int
s0_mount(const char *type, const char *dir, int flags, const void *data)
{
	return (int)SC(STAGE0_SYS_mount, type, dir, flags, data, 0, 0);
}

static int
s0_sysctlbyname_set(const char *name, const void *newp, size_t newlen)
{
	return (int)SC(STAGE0_SYS_sysctlbyname, name, s0_strlen(name), 0, 0, newp, newlen);
}

static int
s0_gettimeofday(stage0_timeval_t *tv)
{
	/* XNU SYS_gettimeofday(tp, tzp, mach_absolute_time) - pass explicit NULLs for arg2 & arg3. */
	return (int)SC(STAGE0_SYS_gettimeofday, tv, 0, 0, 0, 0, 0);
}

static int
s0_usleep(uint32_t usec)
{
	stage0_timeval_t tv;
	tv.tv_sec = (int64_t)(usec / 1000000u);
	tv.tv_usec = (int32_t)(usec % 1000000u);
	tv._pad = 0;
	return (int)SC(STAGE0_SYS_select, 0, 0, 0, 0, &tv, 0);
}

static int
s0_execve(const char *path, char *const argv[], char *const envp[])
{
	return (int)SC(STAGE0_SYS_execve, path, argv, envp, 0, 0, 0);
}

static int
s0_reboot(int howto)
{
	return (int)SC(STAGE0_SYS_reboot, howto, 0, 0, 0, 0, 0);
}

#ifndef STAGE0DSU_HOST_TEST
static void __attribute__((noreturn))
s0_exit(int status)
{
	for (;;) {
		(void)SC(STAGE0_SYS_exit, status, 0, 0, 0, 0, 0);
	}
}
#endif

/* ---- Minimal freestanding console formatting (zero malloc, zero variadic ABI traps) ---- */
static void
s0_write_all(const char *s, size_t len)
{
	size_t off = 0;
	while (off < len) {
		long n = s0_write(1, s + off, len - off);
		if (n <= 0) {
			break;
		}
		off += (size_t)n;
	}
}

static void
s0_puts_raw(const char *s)
{
	s0_write_all(s, s0_strlen(s));
}

static void
s0_put_u64(uint64_t v)
{
	char digits[24];
	size_t idx = sizeof(digits);
	do {
		digits[--idx] = (char)('0' + (v % 10u));
		v /= 10u;
	} while (v != 0u);
	s0_write_all(digits + idx, sizeof(digits) - idx);
}

static void
s0_put_i32(int32_t v)
{
	if (v < 0) {
		s0_puts_raw("-");
		s0_put_u64((uint64_t)(-(int64_t)v));
	} else {
		s0_put_u64((uint64_t)v);
	}
}

static void
s0_put_hex32(uint32_t v)
{
	static const char hex[] = "0123456789abcdef";
	char buf[10];
	size_t idx = sizeof(buf);
	do {
		buf[--idx] = hex[v & 0xfu];
		v >>= 4;
	} while (v != 0u);
	s0_puts_raw("0x");
	s0_write_all(buf + idx, sizeof(buf) - idx);
}

static const char *
s0_strerror(int err)
{
	switch (err) {
	case 1:  return "EPERM";
	case 2:  return "ENOENT";
	case 4:  return "EINTR";
	case 5:  return "EIO";
	case 6:  return "ENXIO";
	case 8:  return "ENOEXEC";
	case 9:  return "EBADF";
	case 12: return "ENOMEM";
	case 13: return "EACCES";
	case 14: return "EFAULT";
	case 15: return "ENOTBLK";
	case 16: return "EBUSY";
	case 17: return "EEXIST";
	case 19: return "ENODEV";
	case 20: return "ENOTDIR";
	case 21: return "EISDIR";
	case 22: return "EINVAL";
	case 30: return "EROFS";
	case 45: return "ENOTSUP";
	case 78: return "ENOSYS";
	default: return "ERR";
	}
}

static void
s0_log_err(const char *step, int err)
{
	s0_puts_raw("[stage0dsu] ERROR: ");
	s0_puts_raw(step);
	s0_puts_raw(" failed: errno=");
	s0_put_i32(err);
	s0_puts_raw(" (");
	s0_puts_raw(s0_strerror(err));
	s0_puts_raw(")\n");
}

static uint64_t
s0_elapsed_ms(const stage0_timeval_t *t0, int has_t0, uint32_t fallback_iters)
{
	if (has_t0) {
		stage0_timeval_t now;
		now.tv_sec = 0;
		now.tv_usec = 0;
		now._pad = 0;
		if (s0_gettimeofday(&now) == 0) {
			int64_t ds = now.tv_sec - t0->tv_sec;
			int64_t du = (int64_t)now.tv_usec - (int64_t)t0->tv_usec;
			int64_t total_us = ds * 1000000LL + du;
			if (total_us >= 0) {
				return (uint64_t)(total_us / 1000LL);
			}
		}
	}
	return (uint64_t)fallback_iters * (uint64_t)(STAGE0_POLL_INTERVAL_US / 1000u);
}

/* ---- Core PID 1 UFS-root switch sequence ---- */
int
stage0dsu_main(int argc, char **argv, char **envp)
{
	(void)argc;
	(void)argv;

	/* 1. Bind console to fd 0/1/2 and announce entry. */
	int cfd = s0_open(STAGE0_CONSOLE_PATH, STAGE0_O_RDWR, 0);
	if (cfd >= 0) {
		(void)s0_dup2(cfd, 0);
		(void)s0_dup2(cfd, 1);
		(void)s0_dup2(cfd, 2);
		if (cfd > 2) {
			(void)s0_close(cfd);
		}
	}
	s0_puts_raw("[stage0dsu] enter\n");

	/* 2. Poll /dev/ufs_darwin_root (~10 ms step, 15 s timeout). */
	stage0_timeval_t t0;
	t0.tv_sec = 0;
	t0.tv_usec = 0;
	t0._pad = 0;
	int has_t0 = (s0_gettimeofday(&t0) == 0);

	stage0_stat64_t st;
	uint32_t iters = 0;
	int last_err = 0;
	int dev_ready = 0;
	uint64_t waited_ms = 0;

	for (;;) {
		g_stage0_errno = 0;
		if (s0_stat64(STAGE0_UFS_ROOT_DEV, &st) == 0) {
			waited_ms = s0_elapsed_ms(&t0, has_t0, iters);
			if ((st.st_mode & STAGE0_S_IFMT) != STAGE0_S_IFBLK) {
				s0_puts_raw("[stage0dsu] ERROR: /dev/ufs_darwin_root is not a block device (mode=");
				s0_put_hex32((uint32_t)st.st_mode);
				s0_puts_raw(")\n");
				goto fail;
			}
			dev_ready = 1;
			break;
		}
		last_err = g_stage0_errno;
		waited_ms = s0_elapsed_ms(&t0, has_t0, iters);
		if (waited_ms >= STAGE0_POLL_TIMEOUT_MS || iters >= STAGE0_POLL_MAX_ITERS) {
			break;
		}
		(void)s0_usleep(STAGE0_POLL_INTERVAL_US);
		iters++;
	}

	if (!dev_ready) {
		s0_puts_raw("[stage0dsu] ERROR: timeout waiting for /dev/ufs_darwin_root after ");
		s0_put_u64(waited_ms);
		s0_puts_raw(" ms (iters=");
		s0_put_u64(iters);
		s0_puts_raw(", last errno=");
		s0_put_i32(last_err);
		s0_puts_raw(" ");
		s0_puts_raw(s0_strerror(last_err));
		s0_puts_raw(")\n");
		goto fail;
	}

	s0_puts_raw("[stage0dsu] /dev/ufs_darwin_root ready in ");
	s0_put_u64(waited_ms);
	s0_puts_raw(" ms (iters=");
	s0_put_u64(iters);
	s0_puts_raw(")\n");

	/* 3. Verify /flash mountpoint exists and mount /dev/ufs_darwin_root read-only. */
	g_stage0_errno = 0;
	if (s0_stat64(STAGE0_FLASH_MNT, &st) != 0) {
		s0_log_err("stat(\"/flash\")", g_stage0_errno);
		goto fail;
	}
	if ((st.st_mode & STAGE0_S_IFMT) != STAGE0_S_IFDIR) {
		s0_puts_raw("[stage0dsu] ERROR: /flash is not a directory (mode=");
		s0_put_hex32((uint32_t)st.st_mode);
		s0_puts_raw(")\n");
		goto fail;
	}

	g_stage0_errno = 0;
	if (s0_mount("apfs", STAGE0_FLASH_MNT, STAGE0_MNT_RDONLY, STAGE0_UFS_ROOT_DEV) != 0) {
		s0_log_err("mount(\"apfs\", \"/flash\", MNT_RDONLY, \"/dev/ufs_darwin_root\")", g_stage0_errno);
		goto fail;
	}
	s0_puts_raw("[stage0dsu] mounted /dev/ufs_darwin_root on /flash (ro)\n");

	/* 4. Pivot root: /flash -> /, previous md0 root -> /redwood, /dev preserved. */
	g_stage0_errno = 0;
	if (s0_sysctlbyname_set(STAGE0_SWITCH_SYSCTL, STAGE0_SWITCH_ARG,
	        sizeof(STAGE0_SWITCH_ARG) - 1u) != 0) {
		s0_log_err("sysctlbyname(\"kern.hakios_switch_root\", \"/flash redwood\")", g_stage0_errno);
		goto fail;
	}

	/* 5. Re-anchor cwd to the new root and verify both handoff targets exist. */
	g_stage0_errno = 0;
	if (s0_chdir("/") != 0) {
		s0_log_err("chdir(\"/\")", g_stage0_errno);
		goto fail;
	}

	g_stage0_errno = 0;
	if (s0_stat64(STAGE0_NEXT_INIT, &st) != 0) {
		s0_log_err("stat(\"/redwood/sbin/init\")", g_stage0_errno);
		goto fail;
	}
	if ((st.st_mode & STAGE0_S_IFMT) != STAGE0_S_IFREG) {
		s0_puts_raw("[stage0dsu] ERROR: /redwood/sbin/init is not a regular file (mode=");
		s0_put_hex32((uint32_t)st.st_mode);
		s0_puts_raw(")\n");
		goto fail;
	}

	g_stage0_errno = 0;
	if (s0_stat64(STAGE0_DARWIN_LAUNCHD, &st) != 0) {
		s0_log_err("stat(\"/sbin/launchd.darwin\")", g_stage0_errno);
		goto fail;
	}
	if ((st.st_mode & STAGE0_S_IFMT) != STAGE0_S_IFREG) {
		s0_puts_raw("[stage0dsu] ERROR: /sbin/launchd.darwin is not a regular file (mode=");
		s0_put_hex32((uint32_t)st.st_mode);
		s0_puts_raw(")\n");
		goto fail;
	}

	/* 6. Announce success and hand PID 1 over to /redwood/sbin/init. */
	s0_puts_raw("[stage0dsu] switch_root ok -> exec /redwood/sbin/init\n");
	{
		char *init_argv[2];
		init_argv[0] = (char *)STAGE0_NEXT_INIT;
		init_argv[1] = NULL;
		g_stage0_errno = 0;
		(void)s0_execve(STAGE0_NEXT_INIT, init_argv, envp);
		s0_log_err("execve(\"/redwood/sbin/init\")", g_stage0_errno);
	}

fail:
	(void)s0_usleep(STAGE0_HALT_FLUSH_US);
	(void)s0_reboot(STAGE0_RB_HALT);
	return 1;
}

#ifndef STAGE0DSU_HOST_TEST
void
stage0dsu_entry(long *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);
	char **envp = argv + argc + 1;
	s0_exit(stage0dsu_main(argc, argv, envp));
}
#endif
