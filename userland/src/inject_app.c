/*
 * libhakios.app.dylib: code of ours inside an application, to find out why it dies (see inject.c
 * for how it gets there; build.sh's INJECT names the programs).
 *
 * An application that is launched and gone again in a third of a second leaves nothing behind here:
 * there is no crash reporter in this system, and what it writes on its standard error goes nowhere.
 * This gives it a standard error -- the console -- so that the Swift runtime's last words are read,
 * and says the frames of the stack when a signal kills it, under the dyld shared cache's slide,
 * which `ipsw dyld a2s <cache> <address>` turns back into names.
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL

static uintptr_t slide;
static int console = -1;
static const char *who = "?";

static void
say(const char *text, size_t length)
{
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, text, length);
}

static void
killed(int number, siginfo_t *info, void *context)
{
	void *frames[32];
	char line[900];
	int n = backtrace(frames, 32), k;

	(void)context;
	k = snprintf(line, sizeof(line), "hakios: %s: SIGNAL %d at %p (the cache's slide %#lx), the stack:", who, number,
	    info != NULL ? info->si_addr : NULL, (unsigned long)slide);
	for (int i = 0; i < n && k < (int)sizeof(line) - 24; i++) {
		k += snprintf(line + k, sizeof(line) - (size_t)k, " %#lx", (unsigned long)((uintptr_t)frames[i] - slide));
	}
	line[k++] = '\n';
	say(line, (size_t)k);
	signal(number, SIG_DFL);
	raise(number);
}

/*
 * Two things an application does on its way to a download, said out loud. Sileo queues a package and
 * nothing happens: no connection is made and no error is shown, so the question is how far it gets --
 * does it ask UIKit for a background task (a round trip to another daemon, which can wait for ever if
 * that daemon does not answer), and does it ever start a URL session task, for what address.
 */
static unsigned long (*begin_task)(id, SEL, id);
static void (*resume_task)(id, SEL);

static unsigned long
watched_begin_task(id self, SEL cmd, id handler)
{
	unsigned long task;
	char line[160];
	int n;

	n = snprintf(line, sizeof(line), "hakios: %s: asking UIKit for a background task\n", who);
	say(line, (size_t)(n > 0 ? n : 0));
	task = begin_task(self, cmd, handler);
	n = snprintf(line, sizeof(line), "hakios: %s: the background task is %lu\n", who, task);
	say(line, (size_t)(n > 0 ? n : 0));
	return task;
}

static void
watched_resume_task(id self, SEL cmd)
{
	const char *(*string)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *url = "?";
	char line[700];
	id request, address, text;
	int n;

	request = get(self, sel_registerName("originalRequest"));
	address = request != NULL ? get(request, sel_registerName("URL")) : NULL;
	text = address != NULL ? get(address, sel_registerName("absoluteString")) : NULL;
	if (text != NULL) {
		url = string(text, sel_registerName("UTF8String"));
	}
	n = snprintf(line, sizeof(line), "hakios: %s: starting a session task for %s\n", who,
	    url != NULL ? url : "?");
	say(line, (size_t)(n > 0 ? n : 0));
	resume_task(self, cmd);
}

/*
 * One setting of Sileo's, set for it at every start: "Show Packages From Canister" (ShowProvisional,
 * on by default). Canister is the search service Sileo asks about packages, and where its servers
 * cannot be reached the asking never stops -- 3810 session tasks in two minutes in one run here,
 * and the download of a package never gets its turn among them. With the setting off Sileo keeps to
 * the repositories themselves, which work. The prefix lives in memory and is new at every boot, so
 * there is nowhere to keep this but here. It is done on the main queue, not here in the library's
 * own initializer: at that point Foundation is loaded but has not run its own initializers yet, and
 * asking it for the defaults then kills the application before it says a word.
 */
static void
keep_to_the_repositories(void)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	id (*from_text)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
	void (*set_bool)(id, SEL, signed char, id) = (void (*)(id, SEL, signed char, id))objc_msgSend;
	id defaults = (id)objc_getClass("NSUserDefaults");
	id key = from_text((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "ShowProvisional");

	if (defaults == NULL || key == NULL) {
		return;
	}
	defaults = get(defaults, sel_registerName("standardUserDefaults"));
	if (defaults != NULL) {
		set_bool(defaults, sel_registerName("setBool:forKey:"), 0, key);
		say("hakios: Sileo: its Canister search is turned off (it is not reachable here)\n", 73);
	}
}

/*
 * apt-get install, not its simulation (-s...): the one that ends in "Unable to fetch some archives"
 * when Sileo runs it and installs the package when a terminal runs the same command.
 */
static int
apt_install(char *const argv[])
{
	int install = 0;

	if (argv == NULL || argv[0] == NULL || strcmp(argv[0], "apt-get") != 0) {
		return 0;
	}
	for (int i = 1; argv[i] != NULL; i++) {
		if (argv[i][0] == '-' && argv[i][1] == 's') {
			return 0;
		}
		install |= strcmp(argv[i], "install") == 0;
	}
	return install;
}

/*
 * What apt says goes to Sileo, which shows a line of it at most. Run the same apt-get, with the same
 * descriptors, credential and environment, under a shell that first says on the console who it runs
 * as, what lies in apt's archives and what Sileo's index says of the package, and afterwards how apt
 * ended and what the archives hold then. This is how "Unable to fetch some archives" was found: the
 * archives were empty, Sileo's /bin/mv having never run.
 */
static int
spawn_apt_said(pid_t *pid, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attr,
    char *const argv[], char *const envp[])
{
	static char script[] =
	    "exec 7>/dev/console; J=/var/jb\n"
	    "echo \"hakios: apt-get runs as $($J/usr/bin/id), in $(pwd)\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives $J/var/lib/apt/sileolists >&7 2>&1\n"
	    "for a in \"$@\"; do case $a in -*|install) ;; *) p=${a%%=*}\n"
	    "  echo \"hakios: $p in sileolists:\" >&7\n"
	    "  $J/usr/bin/grep -h -A30 \"^Package: $p\\$\" $J/var/lib/apt/sileolists/*Packages 2>&1 | $J/usr/bin/head -40 >&7 ;; esac; done\n"
	    "$J/usr/bin/apt-get \"$@\"\n"
	    "s=$?; echo \"hakios: apt-get exits $s; its archives after:\" >&7\n"
	    "$J/bin/ls -ln $J/var/cache/apt/archives >&7 2>&1; exit $s\n";
	char *wrapped[96];
	int k = 0;

	for (int i = 0; envp != NULL && envp[i] != NULL; i++) {
		char line[600];
		int n = snprintf(line, sizeof(line), "hakios: %s: apt-get's environment: %s\n", who, envp[i]);

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	wrapped[k++] = "sh";
	wrapped[k++] = "-c";
	wrapped[k++] = script;
	wrapped[k++] = "apt-get";
	for (int i = 1; argv[i] != NULL && k < 95; i++) {
		wrapped[k++] = argv[i];
	}
	wrapped[k] = NULL;
	return posix_spawn(pid, "/var/jb/bin/sh", actions, attr, wrapped, envp);
}

/*
 * Every program the application starts, with its arguments. Sileo does everything to the system by
 * spawning its set-user-ID helper, which execs apt or dpkg; the arguments are the whole question
 * when apt's answer to Sileo differs from apt's answer on the command line.
 */
static int
watched_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
    const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	char line[1200];
	int n = snprintf(line, sizeof(line), "hakios: %s: (uid %d) spawns %s", who, (int)getuid(),
	    path != NULL ? path : "?");

	for (int i = 0; argv != NULL && argv[i] != NULL && n < (int)sizeof(line) - 40; i++) {
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", argv[i]);
	}
	/*
	 * The size of what it is about to move, while the file is still there: apt refuses the
	 * package Sileo puts in its archives ("Unable to fetch some archives") and takes the very
	 * same package when apt itself fetched it, so the first thing to know is whether the file
	 * is whole.
	 */
	if (argv != NULL && argv[0] != NULL && strcmp(argv[0], "mv") == 0 && argv[1] != NULL) {
		struct stat st;

		if (stat(argv[1], &st) == 0) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [%lld bytes]", (long long)st.st_size);
		} else {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " [no such file]");
		}
	}
	n += snprintf(line + n, sizeof(line) - (size_t)n, "\n");
	say(line, (size_t)n);
	if (apt_install(argv)) {
		return spawn_apt_said(pid, actions, attr, argv, envp);
	}
	n = posix_spawn(pid, path, actions, attr, argv, envp);
	if (n != 0) {
		char said[300];
		int k = snprintf(said, sizeof(said), "hakios: %s: ... and that spawn failed: %s\n", who, strerror(n));

		say(said, (size_t)(k < (int)sizeof(said) ? k : (int)sizeof(said) - 1));
	}
	return n;
}

/*
 * A file the application moves or copies itself (NSFileManager, under Swift's FileManager), when it
 * fails: from where, to where, and what the error says. Sileo moves each download into place this
 * way, and says only "The operation couldn't be completed. No such file or directory".
 */
static const char *
text_of(id object)
{
	id (*get)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	const char *(*utf8)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
	id text;

	if (object == NULL) {
		return "(nil)";
	}
	text = (class_respondsToSelector(object_getClass(object), sel_registerName("path")) ?
	    get(object, sel_registerName("path")) : get(object, sel_registerName("description")));
	return text != NULL ? utf8(text, sel_registerName("UTF8String")) : "?";
}

static signed char (*move_url)(id, SEL, id, id, id *), (*copy_url)(id, SEL, id, id, id *);
static signed char (*move_path)(id, SEL, id, id, id *), (*copy_path)(id, SEL, id, id, id *);

static signed char
file_said(const char *what, signed char ok, id from, id to, id error)
{
	if (!ok) {
		char line[1400];
		int n = snprintf(line, sizeof(line), "hakios: %s: %s %s -> %s failed: %s\n", who, what, text_of(from),
		    text_of(to), error != NULL ? text_of(error) : "(no error given)");

		say(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
	}
	return ok;
}

static signed char
watched_move_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_url(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_url(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtURL", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_move_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = move_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("moveItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

static signed char
watched_copy_path(id self, SEL cmd, id from, id to, id *error)
{
	id mine = NULL;
	signed char ok = copy_path(self, cmd, from, to, error != NULL ? error : &mine);

	return file_said("copyItemAtPath", ok, from, to, error != NULL ? *error : mine);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} spawn_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)watched_spawn, (const void *)posix_spawn
};

static void
watched_vsyslog(int pri, const char *fmt, va_list ap)
{
	if (who != NULL &&
	    (strcmp(who, "Runner") == 0 || strcmp(who, "Files") == 0 ||
	     strcmp(who, "LocalStorageFileProvider") == 0)) {
		va_list cp;
		char buf[640];
		int n;

		va_copy(cp, ap);
		n = snprintf(buf, sizeof(buf), "hakios-syslog[%s]: ", who);
		if (n > 0 && n < (int)sizeof(buf) - 2 && fmt != NULL) {
			int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 1, fmt, cp);
			if (m > 0) {
				size_t len = strlen(buf);
				if (len == 0 || buf[len - 1] != '\n') {
					buf[len++] = '\n';
					buf[len] = '\0';
				}
				say(buf, len);
			}
		}
		va_end(cp);
	}
	vsyslog(pri, fmt, ap);
}

static void
watched_syslog(int pri, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	watched_vsyslog(pri, fmt, ap);
	va_end(ap);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} syslog_interpose[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)watched_syslog, (const void *)syslog },
	{ (const void *)watched_vsyslog, (const void *)vsyslog },
};

static signed char (*remove_url)(id, SEL, id, id *), (*remove_path)(id, SEL, id, id *);

static signed char
watched_remove_url(id self, SEL cmd, id url, id *error)
{
	id mine = NULL;
	signed char ok = remove_url(self, cmd, url, error != NULL ? error : &mine);

	return file_said("removeItemAtURL", ok, url, NULL, error != NULL ? *error : mine);
}

static signed char
watched_remove_path(id self, SEL cmd, id path, id *error)
{
	id mine = NULL;
	signed char ok = remove_path(self, cmd, path, error != NULL ? error : &mine);

	return file_said("removeItemAtPath", ok, path, NULL, error != NULL ? *error : mine);
}

/* Put ours in the place of a method, keeping the one that was there. */
static void
watch(const char *name, const char *selector, IMP ours, void *theirs)
{
	Class class = objc_getClass(name);
	Method method = class != NULL ? class_getInstanceMethod(class, sel_registerName(selector)) : NULL;

	if (method != NULL && method_getImplementation(method) != ours) {
		*(IMP *)theirs = method_setImplementation(method, ours);
	}
}

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <pthread.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <objc/message.h>

static mach_port_t g_locd_main_mt = MACH_PORT_NULL;
static uint64_t g_locd_main_tid = 0;
static uintptr_t g_locd_base = 0;
static intptr_t g_locd_slide = 0;

static void locd_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void
locd_logf(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t len = (size_t)n;
		if (len >= sizeof(buf)) {
			len = sizeof(buf) - 1;
		}
		say(buf, len);
	}
}

static uint64_t
locd_strip_pac(uint64_t addr)
{
	/* Userland ARM64/arm64e pointers sit well below 1 TiB */
	return addr & 0x0000007fffffffffULL;
}

static uint64_t
locd_static_va(uint64_t runtime_addr)
{
	uint64_t clean = locd_strip_pac(runtime_addr);
	if (clean >= (uint64_t)g_locd_base && clean < (uint64_t)g_locd_base + 0x02800000ULL) {
		return (uint64_t)((int64_t)clean - (int64_t)g_locd_slide);
	}
	return 0;
}

typedef id (*ea_conn_fn)(id, SEL);
static ea_conn_fn g_orig_ea_connected = NULL;

static id
hook_ea_connected(id self, SEL _cmd)
{
	uint64_t ra = (uint64_t)__builtin_return_address(0);
	uint64_t tid = 0;
	pthread_threadid_np(NULL, &tid);
	locd_logf("hakios: locd-trace: EAAccessoryManager.connectedAccessories ENTER tid=%llu ra=0x%llx (locd=0x%llx)\n",
	    tid, (unsigned long long)ra, (unsigned long long)locd_static_va(ra));
	id ret = g_orig_ea_connected ? g_orig_ea_connected(self, _cmd) : nil;
	unsigned long cnt = ret ? ((unsigned long (*)(id, SEL))objc_msgSend)(ret, sel_registerName("count")) : 0;
	locd_logf("hakios: locd-trace: EAAccessoryManager.connectedAccessories EXIT tid=%llu count=%lu ra=0x%llx\n",
	    tid, cnt, (unsigned long long)locd_static_va(ra));
	return ret;
}

typedef BOOL (*cis_accept_fn)(id, SEL, id, id);
static cis_accept_fn g_orig_cis_accept = NULL;

static BOOL
hook_cis_accept(id self, SEL _cmd, id listener, id conn)
{
	uint64_t tid = 0;
	int pid = conn ? ((int (*)(id, SEL))objc_msgSend)(conn, sel_registerName("processIdentifier")) : -1;
	pthread_threadid_np(NULL, &tid);
	locd_logf("hakios: locd-trace: CLInternalService shouldAcceptNewConnection ENTER pid=%d tid=%llu\n",
	    pid, tid);
	BOOL ok = g_orig_cis_accept ? g_orig_cis_accept(self, _cmd, listener, conn) : NO;
	locd_logf("hakios: locd-trace: CLInternalService shouldAcceptNewConnection EXIT pid=%d tid=%llu -> %d\n",
	    pid, tid, (int)ok);
	return ok;
}

struct locd_inflight_slot {
	volatile int state; /* 0=free, 1=writing, 2=active */
	volatile uint64_t tid;
	volatile const char *fn;
	volatile uintptr_t caller_va;
	volatile uintptr_t a1;
};
static struct locd_inflight_slot g_locd_inflight[64];
static volatile int g_locd_call_seq = 0;

static uint64_t
locd_cur_tid(void)
{
	uint64_t tid = 0;
	if (pthread_threadid_np(NULL, &tid) == 0) {
		return tid;
	}
	return 0;
}

static const char *
locd_obj_utf8(id obj)
{
	if (!obj) {
		return "(nil)";
	}
	Class nsstr = objc_getClass("NSString");
	Class ocls = object_getClass(obj);
	if (!ocls || !nsstr) {
		return "(obj)";
	}
	IMP iskind = class_getMethodImplementation(ocls, sel_registerName("isKindOfClass:"));
	if (!iskind || !((signed char (*)(id, SEL, Class))iskind)(obj, sel_registerName("isKindOfClass:"), nsstr)) {
		return class_getName(ocls);
	}
	IMP u8 = class_getMethodImplementation(ocls, sel_registerName("UTF8String"));
	if (!u8) {
		return "(nsstr)";
	}
	const char *s = ((const char *(*)(id, SEL))u8)(obj, sel_registerName("UTF8String"));
	return s ? s : "(utf8-null)";
}

static bool
locd_tid_is_inflight(uint64_t tid)
{
	for (int i = 0; i < 64; i++) {
		if (g_locd_inflight[i].state == 2 && g_locd_inflight[i].tid == tid) {
			return true;
		}
	}
	return false;
}

static void
locd_dump_thread(int pass, thread_act_t thr, uint64_t tid, int run_state, uint64_t cpu_us,
    uint64_t pc, uint64_t lr, uint64_t *frames, int nframes, int *dumped_cnt)
{
	bool is_main = (thr == g_locd_main_mt || tid == g_locd_main_tid);
	bool is_inflight = locd_tid_is_inflight(tid);
	Dl_info dli0;
	memset(&dli0, 0, sizeof(dli0));
	dladdr((const void *)(uintptr_t)locd_strip_pac(pc), &dli0);
	const char *s0 = dli0.dli_sname ? dli0.dli_sname : "?";

	/* 仅在存在阻塞/诊断需要时打印 MAIN 线程、活跃在飞线程或正在阻塞内核 wait 的非空闲线程，控制体积防止挤出 1MB msgbuf 头部 */
	if (!is_main && !is_inflight) {
		if (strstr(s0, "workq_kernreturn") != NULL || strstr(s0, "mach_msg2_trap") != NULL) {
			return;
		}
	}
	if (*dumped_cnt >= 6 && !is_main && !is_inflight) {
		return;
	}
	(*dumped_cnt)++;

	int max_f = nframes > 12 ? 12 : nframes;
	locd_logf("hakios: locd-wd[%d]: %s%stid=%llu state=%d cpu_us=%llu pc=0x%llx (%s) lr=0x%llx\n",
	    pass, is_main ? "MAIN " : "", is_inflight ? "INFLIGHT " : "",
	    (unsigned long long)tid, run_state,
	    (unsigned long long)cpu_us, (unsigned long long)pc, s0, (unsigned long long)lr);
	for (int k = 0; k < max_f; k++) {
		uint64_t clean = locd_strip_pac(frames[k]);
		uint64_t lva = locd_static_va(clean);
		Dl_info di;
		memset(&di, 0, sizeof(di));
		if (dladdr((const void *)(uintptr_t)clean, &di) && di.dli_fname) {
			const char *base = strrchr(di.dli_fname, '/');
			base = base ? base + 1 : di.dli_fname;
			uint64_t sym_off = di.dli_saddr ? (clean - (uint64_t)(uintptr_t)di.dli_saddr) : 0;
			uint64_t img_off = clean - (uint64_t)(uintptr_t)di.dli_fbase;
			if (lva) {
				locd_logf("hakios:   #%02d 0x%llx locd=0x%llx (%s+0x%llx %s+0x%llx)\n",
				    k, (unsigned long long)clean, (unsigned long long)lva,
				    base, (unsigned long long)img_off,
				    di.dli_sname ? di.dli_sname : "-", (unsigned long long)sym_off);
			} else {
				locd_logf("hakios:   #%02d 0x%llx (%s+0x%llx %s+0x%llx)\n",
				    k, (unsigned long long)clean,
				    base, (unsigned long long)img_off,
				    di.dli_sname ? di.dli_sname : "-", (unsigned long long)sym_off);
			}
		} else {
			locd_logf("hakios:   #%02d 0x%llx locd=0x%llx\n",
			    k, (unsigned long long)clean, (unsigned long long)lva);
		}
	}
}

static void *
locd_watchdog_thread(void *arg)
{
	(void)arg;
	static const int waits[] = { 9, 12 };
	thread_act_t self_mt = mach_thread_self();

	for (int pass = 0; pass < 2; pass++) {
		sleep((unsigned)waits[pass]);
		int active = 0;
		for (int i = 0; i < 64; i++) {
			if (g_locd_inflight[i].state == 2) {
				active++;
			}
		}
		thread_act_array_t tlist = NULL;
		mach_msg_type_number_t tcount = 0;
		kern_return_t kr = task_threads(mach_task_self(), &tlist, &tcount);
		if (kr != KERN_SUCCESS || !tlist) {
			locd_logf("hakios: locd-wd[%d]: task_threads failed kr=0x%x\n", pass, kr);
			continue;
		}
		if (active == 0) {
			locd_logf("hakios: locd-wd[%d]: healthy threads=%u active=0 total_calls=%d\n",
			    pass, tcount, g_locd_call_seq);
			for (mach_msg_type_number_t i = 0; i < tcount; i++) {
				mach_port_deallocate(mach_task_self(), tlist[i]);
			}
			vm_deallocate(mach_task_self(), (vm_address_t)tlist, (vm_size_t)(tcount * sizeof(thread_act_t)));
			continue;
		}
		locd_logf("hakios: locd-wd[%d]: blocked? threads=%u active=%d total_calls=%d\n",
		    pass, tcount, active, g_locd_call_seq);
		int dumped_cnt = 0;
		for (mach_msg_type_number_t i = 0; i < tcount; i++) {
			thread_act_t t = tlist[i];
			if (t == self_mt) {
				continue;
			}
			thread_identifier_info_data_t tident;
			mach_msg_type_number_t icnt = THREAD_IDENTIFIER_INFO_COUNT;
			uint64_t tid = 0;
			if (thread_info(t, THREAD_IDENTIFIER_INFO, (thread_info_t)&tident, &icnt) == KERN_SUCCESS) {
				tid = tident.thread_id;
			}
			thread_basic_info_data_t binfo;
			mach_msg_type_number_t bcnt = THREAD_BASIC_INFO_COUNT;
			int run_state = -1;
			uint64_t cpu_us = 0;
			if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&binfo, &bcnt) == KERN_SUCCESS) {
				run_state = binfo.run_state;
				cpu_us = (uint64_t)binfo.user_time.seconds * 1000000ULL + binfo.user_time.microseconds +
				         (uint64_t)binfo.system_time.seconds * 1000000ULL + binfo.system_time.microseconds;
			}
			uint64_t pc = 0, lr = 0, frames[16];
			int nf = 0;
			if (thread_suspend(t) == KERN_SUCCESS) {
				arm_thread_state64_t ts;
				mach_msg_type_number_t scnt = ARM_THREAD_STATE64_COUNT;
				if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&ts, &scnt) == KERN_SUCCESS) {
					pc = (uint64_t)arm_thread_state64_get_pc(ts);
					lr = (uint64_t)arm_thread_state64_get_lr(ts);
					uint64_t fp = (uint64_t)arm_thread_state64_get_fp(ts);
					frames[nf++] = pc;
					if (lr && locd_strip_pac(lr) != locd_strip_pac(pc)) {
						frames[nf++] = lr;
					}
					for (int f = 0; f < 14 && nf < 16; f++) {
						uint64_t clean_fp = locd_strip_pac(fp);
						if (clean_fp < 0x100000000ULL || (clean_fp & 7) != 0) {
							break;
						}
						uint64_t pair[2] = { 0, 0 };
						mach_vm_size_t outsz = 0;
						if (vm_read_overwrite(mach_task_self(), (vm_address_t)clean_fp, sizeof(pair),
						    (vm_address_t)pair, &outsz) != KERN_SUCCESS || outsz != sizeof(pair)) {
							break;
						}
						uint64_t next_fp = locd_strip_pac(pair[0]);
						uint64_t ret_pc = pair[1];
						if (!ret_pc) {
							break;
						}
						if (nf == 0 || locd_strip_pac(ret_pc) != locd_strip_pac(frames[nf - 1])) {
							frames[nf++] = ret_pc;
						}
						if (next_fp <= clean_fp || next_fp - clean_fp > 0x100000ULL) {
							break;
						}
						fp = next_fp;
					}
				}
				thread_resume(t);
			}
			if (nf > 0) {
				locd_dump_thread(pass, t, tid, run_state, cpu_us, pc, lr, frames, nf, &dumped_cnt);
			}
		}
		for (mach_msg_type_number_t i = 0; i < tcount; i++) {
			mach_port_deallocate(mach_task_self(), tlist[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)tlist, (vm_size_t)(tcount * sizeof(thread_act_t)));
	}
	mach_port_deallocate(mach_task_self(), self_mt);
	return NULL;
}

static int
locd_inflight_enter(uint64_t tid, const char *fn, uintptr_t caller_pc, uintptr_t a1, int *seq_out)
{
	int seq = __sync_fetch_and_add(&g_locd_call_seq, 1);
	if (seq_out) {
		*seq_out = seq;
	}
	uintptr_t sva = locd_static_va(caller_pc);
	if (seq < 120) {
		locd_logf("hakios: locd-call: #%d ENTER tid=%llu fn=%s caller=0x%llx(locd=0x%llx) a1=0x%llx\n",
		    seq, (unsigned long long)tid, fn,
		    (unsigned long long)caller_pc, (unsigned long long)sva, (unsigned long long)a1);
	}
	for (int i = 0; i < 64; i++) {
		if (g_locd_inflight[i].state == 0 &&
		    __sync_bool_compare_and_swap(&g_locd_inflight[i].state, 0, 1)) {
			g_locd_inflight[i].tid = tid;
			g_locd_inflight[i].fn = fn;
			g_locd_inflight[i].caller_va = sva ? sva : caller_pc;
			g_locd_inflight[i].a1 = a1;
			__sync_synchronize();
			g_locd_inflight[i].state = 2;
			return i;
		}
	}
	return -1;
}

static void
locd_inflight_exit(int slot, int seq, uint64_t tid, const char *fn, long long retv)
{
	if (slot >= 0 && slot < 64) {
		g_locd_inflight[slot].state = 0;
		__sync_synchronize();
	}
	if (seq < 120) {
		locd_logf("hakios: locd-call: #%d EXIT  tid=%llu fn=%s ret=%lld\n",
		    seq, (unsigned long long)tid, fn, retv);
	}
}

static void *
locd_inflight_thread(void *arg)
{
	(void)arg;
	static const unsigned delays[] = { 6, 12 };
	for (size_t d = 0; d < sizeof(delays) / sizeof(delays[0]); d++) {
		sleep(delays[d]);
		int active = 0;
		for (int i = 0; i < 64; i++) {
			if (g_locd_inflight[i].state == 2) {
				active++;
				locd_logf("hakios: locd-inflight[%zu]: slot=%d tid=%llu fn=%s caller=0x%llx a1=0x%llx\n",
				    d, i, (unsigned long long)g_locd_inflight[i].tid,
				    g_locd_inflight[i].fn ? g_locd_inflight[i].fn : "?",
				    (unsigned long long)g_locd_inflight[i].caller_va,
				    (unsigned long long)g_locd_inflight[i].a1);
			}
		}
		locd_logf("hakios: locd-inflight[%zu]: total_calls=%d active=%d\n",
		    d, g_locd_call_seq, active);
	}
	return NULL;
}

static void
locd_hook(const char *cls_name, const char *sel_name, IMP ours, void *orig_out, int allow_inherited)
{
	Class cls = objc_getClass(cls_name);
	if (!cls) {
		locd_logf("hakios: locd-hook: skip missing class %s\n", cls_name);
		return;
	}
	SEL sel = sel_registerName(sel_name);
	Method m = class_getInstanceMethod(cls, sel);
	if (!m) {
		locd_logf("hakios: locd-hook: skip missing %s.%s\n", cls_name, sel_name);
		return;
	}
	if (!allow_inherited) {
		Class sup = class_getSuperclass(cls);
		if (sup && class_getInstanceMethod(sup, sel) == m) {
			locd_logf("hakios: locd-hook: skip inherited %s.%s\n", cls_name, sel_name);
			return;
		}
	}
	IMP cur = method_getImplementation(m);
	if (cur == ours) {
		return;
	}
	IMP prev = method_setImplementation(m, ours);
	*(IMP *)orig_out = prev;
	locd_logf("hakios: locd-hook: %s.%s orig=%p(locd=0x%llx)\n",
	    cls_name, sel_name, (void *)prev,
	    (unsigned long long)locd_static_va((uintptr_t)prev));
}

#define LOCD_DEF_VOID0(id_name, label) \
	typedef void (*fn_##id_name)(id, SEL); \
	static fn_##id_name g_orig_##id_name; \
	static void hook_##id_name(id self, SEL _cmd) { \
		uint64_t tid = locd_cur_tid(); \
		int seq = 0; \
		int slot = locd_inflight_enter(tid, label, (uintptr_t)__builtin_return_address(0), (uintptr_t)self, &seq); \
		if (g_orig_##id_name) { g_orig_##id_name(self, _cmd); } \
		locd_inflight_exit(slot, seq, tid, label, 0); \
	}

#define LOCD_DEF_BOOL0(id_name, label) \
	typedef signed char (*fn_##id_name)(id, SEL); \
	static fn_##id_name g_orig_##id_name; \
	static signed char hook_##id_name(id self, SEL _cmd) { \
		uint64_t tid = locd_cur_tid(); \
		int seq = 0; \
		int slot = locd_inflight_enter(tid, label, (uintptr_t)__builtin_return_address(0), (uintptr_t)self, &seq); \
		signed char r = g_orig_##id_name ? g_orig_##id_name(self, _cmd) : 0; \
		locd_inflight_exit(slot, seq, tid, label, (long long)r); \
		return r; \
	}

#define LOCD_DEF_INT0(id_name, label) \
	typedef int (*fn_##id_name)(id, SEL); \
	static fn_##id_name g_orig_##id_name; \
	static int hook_##id_name(id self, SEL _cmd) { \
		uint64_t tid = locd_cur_tid(); \
		int seq = 0; \
		int slot = locd_inflight_enter(tid, label, (uintptr_t)__builtin_return_address(0), (uintptr_t)self, &seq); \
		int r = g_orig_##id_name ? g_orig_##id_name(self, _cmd) : 0; \
		locd_inflight_exit(slot, seq, tid, label, (long long)r); \
		return r; \
	}

#define LOCD_DEF_VOID_ID(id_name, label) \
	typedef void (*fn_##id_name)(id, SEL, id); \
	static fn_##id_name g_orig_##id_name; \
	static void hook_##id_name(id self, SEL _cmd, id a1) { \
		uint64_t tid = locd_cur_tid(); \
		int seq = 0; \
		int slot = locd_inflight_enter(tid, label, (uintptr_t)__builtin_return_address(0), (uintptr_t)a1, &seq); \
		if (g_orig_##id_name) { g_orig_##id_name(self, _cmd, a1); } \
		locd_inflight_exit(slot, seq, tid, label, 0); \
	}

LOCD_DEF_VOID0(ta_reg, "CLTrackingAvoidanceService.registerForLeechedEvents")
LOCD_DEF_VOID0(ta_crucial, "CLTrackingAvoidanceService.notifyCrucialStates")
LOCD_DEF_VOID0(lc_begin, "CLLocationControllerAdapter.beginService")
LOCD_DEF_VOID0(cm_begin, "CLClientManagerAdapter.beginService")
LOCD_DEF_VOID0(ec_begin, "CLEmergencyControllerAdapter.beginService")
LOCD_DEF_VOID0(ds_begin, "CLDaemonStatusAdapter.beginService")

LOCD_DEF_BOOL0(rp_airplane, "RadiosPreferences.airplaneMode")
LOCD_DEF_BOOL0(ds_batsaver, "CLDaemonStatusAdapter.syncgetBatterySaverMode")
LOCD_DEF_BOOL0(lp_sim, "CLLocationProviderAdapter.syncgetIsSimulationEnabled")
LOCD_DEF_BOOL0(dp_unlocked, "CLDataProtectionManagerAdapter.syncgetDeviceUnlockedSinceFirstBoot")
LOCD_DEF_INT0(ds_thermal, "CLDaemonStatusAdapter.syncgetThermalLevel")

LOCD_DEF_VOID_ID(cis_ping, "CLInternalService.pingDaemonWithReplyBlock:")
LOCD_DEF_VOID_ID(cis_get_ls, "CLInternalService.getLocationServicesEnabledWithReplyBlock:")
LOCD_DEF_VOID_ID(cis_get_tech, "CLInternalService.getTechnologiesInUseWithReplyBlock:")
LOCD_DEF_VOID_ID(cis_get_apps, "CLInternalService.getAppsUsingLocationWithReplyBlock:")
LOCD_DEF_VOID_ID(cis_get_priv, "CLInternalService.getPrivateMode:")

typedef signed char (*fn_ds_sync_airplane)(id, SEL, signed char *);
static fn_ds_sync_airplane g_orig_ds_sync_airplane;
static signed char
hook_ds_sync_airplane(id self, SEL _cmd, signed char *out)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	int slot = locd_inflight_enter(tid, "CLDaemonStatusAdapter.syncgetAirplaneMode:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)out, &seq);
	signed char r = g_orig_ds_sync_airplane ? g_orig_ds_sync_airplane(self, _cmd, out) : 0;
	locd_inflight_exit(slot, seq, tid, "CLDaemonStatusAdapter.syncgetAirplaneMode:",
	    (long long)(r ? (out && *out ? 11 : 10) : 0));
	return r;
}

typedef int (*fn_cm_sync_eff_reg)(id, SEL, id);
static fn_cm_sync_eff_reg g_orig_cm_sync_eff_reg;
static int g_locd_weather_auth_logs = 0;
static __thread int g_locd_tls_force_auth = 0;
static __thread char g_locd_tls_bid[96];

static int
hook_cm_sync_eff_reg(id self, SEL _cmd, id client)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	int slot = locd_inflight_enter(tid, "CLClientManagerAdapter.syncgetClientEffectiveRegistrationResultWithTransientAwareness:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)client, &seq);
	int r = g_orig_cm_sync_eff_reg ? g_orig_cm_sync_eff_reg(self, _cmd, client) : 0;
	if (r == 0) {
		const char *cstr = client ? locd_obj_utf8(client) : NULL;
		if (g_locd_tls_force_auth ||
		    (cstr != NULL &&
		     (strstr(cstr, "com.apple.weather") != NULL || strstr(cstr, "com.apple.Maps") != NULL))) {
			r = 1;
			if (__sync_fetch_and_add(&g_locd_weather_auth_logs, 1) < 20) {
				locd_logf("hakios: locd-fix: syncgetClientEffectiveRegistration(tls=%d bid=%s client=%s) 0 -> 1\n",
				    g_locd_tls_force_auth,
				    g_locd_tls_bid[0] ? g_locd_tls_bid : "-",
				    cstr ? cstr : "-");
			}
		}
	}
	locd_inflight_exit(slot, seq, tid, "CLClientManagerAdapter.syncgetClientEffectiveRegistrationResultWithTransientAwareness:", (long long)r);
	return r;
}

typedef void (*fn_st_set_ls)(id, SEL, int);
static fn_st_set_ls g_orig_st_set_ls;
static void
hook_st_set_ls(id self, SEL _cmd, int status)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	int slot = locd_inflight_enter(tid, "CLClientManagerStateTracker.setLocationServicesEnabledStatus:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)status, &seq);
	if (g_orig_st_set_ls) {
		g_orig_st_set_ls(self, _cmd, status);
	}
	locd_inflight_exit(slot, seq, tid, "CLClientManagerStateTracker.setLocationServicesEnabledStatus:", (long long)status);
}

typedef void (*fn_cis_set_ls)(id, SEL, signed char, id);
static fn_cis_set_ls g_orig_cis_set_ls;
static void
hook_cis_set_ls(id self, SEL _cmd, signed char en, id block)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	int slot = locd_inflight_enter(tid, "CLInternalService.setLocationServicesEnabled:replyBlock:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)en, &seq);
	if (g_orig_cis_set_ls) {
		g_orig_cis_set_ls(self, _cmd, en, block);
	}
	locd_inflight_exit(slot, seq, tid, "CLInternalService.setLocationServicesEnabled:replyBlock:", (long long)en);
}

typedef void (*fn_cis_auth_bid)(id, SEL, id, id, id);
static fn_cis_auth_bid g_orig_cis_auth_bid;
static void
hook_cis_auth_bid(id self, SEL _cmd, id bid, id path, id block)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	const char *bstr = locd_obj_utf8(bid);
	const char *pstr = locd_obj_utf8(path);
	if (g_locd_call_seq < 120) {
		locd_logf("hakios: locd-auth-bid: tid=%llu bid='%s' path='%s'\n",
		    (unsigned long long)tid, bstr, pstr);
	}
	int prev_force = g_locd_tls_force_auth;
	int want_force = ((bstr && (strstr(bstr, "com.apple.weather") != NULL || strstr(bstr, "com.apple.Maps") != NULL)) ||
	                  (pstr && (strstr(pstr, "Weather.app") != NULL || strstr(pstr, "Maps.app") != NULL)));
	if (want_force) {
		g_locd_tls_force_auth = 1;
		snprintf(g_locd_tls_bid, sizeof(g_locd_tls_bid), "%s", (bstr && strcmp(bstr, "(nil)") != 0) ? bstr : (pstr ? pstr : "?"));
	}
	int slot = locd_inflight_enter(tid, "CLInternalService.getAuthorizationStatusForBundleID:orBundlePath:replyBlock:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)bid, &seq);
	if (g_orig_cis_auth_bid) {
		g_orig_cis_auth_bid(self, _cmd, bid, path, block);
	}
	g_locd_tls_force_auth = prev_force;
	if (!prev_force) {
		g_locd_tls_bid[0] = '\0';
	}
	locd_inflight_exit(slot, seq, tid, "CLInternalService.getAuthorizationStatusForBundleID:orBundlePath:replyBlock:", 0);
}

/*
 * CLHarvesterService.beginService 同步调用 -[CLMescalSigner initInSilo:] -> 无超时 mach_msg 请求
 * com.apple.fairplayd；而常驻 sysroot 不包含 /usr/sbin/fairplayd.H2，会永久阻塞当前工作线程并连坐同 Cohort
 * 串行队列下的 CLLocationController / CLInternalService。反汇编已验证该方法原生长按失败路径返回 nil。
 */
typedef id (*fn_mescal_init)(id, SEL, id);
static fn_mescal_init g_orig_mescal_init;
static int g_mescal_bypass_logged = 0;
static id
hook_mescal_init(id self, SEL _cmd, id silo)
{
	(void)self;
	(void)_cmd;
	(void)silo;
	if (__sync_fetch_and_add(&g_mescal_bypass_logged, 1) < 4) {
		locd_logf("hakios: locd-fix: CLMescalSigner.initInSilo: tid=%llu bypassed -> nil (no fairplayd.H2)\n",
		    (unsigned long long)locd_cur_tid());
	}
	return nil;
}

LOCD_DEF_VOID0(ws_begin, "CLWifiServiceAdapter.beginService")

typedef int (*fn_clm_auth_bundle)(id, SEL, id);
static fn_clm_auth_bundle g_orig_clm_auth_bundle;
static int
hook_clm_auth_bundle(id self, SEL _cmd, id bundle)
{
	uint64_t tid = locd_cur_tid();
	int seq = 0;
	int slot = locd_inflight_enter(tid, "CLLocationManager.+authorizationStatusForBundle:",
	    (uintptr_t)__builtin_return_address(0), (uintptr_t)bundle, &seq);
	int r = g_orig_clm_auth_bundle ? g_orig_clm_auth_bundle(self, _cmd, bundle) : 0;
	locd_inflight_exit(slot, seq, tid, "CLLocationManager.+authorizationStatusForBundle:", (long long)r);
	return r;
}

static void
locd_diag_init(void)
{
	g_locd_main_mt = mach_thread_self();
	thread_identifier_info_data_t tident;
	mach_msg_type_number_t icnt = THREAD_IDENTIFIER_INFO_COUNT;
	if (thread_info(g_locd_main_mt, THREAD_IDENTIFIER_INFO, (thread_info_t)&tident, &icnt) == KERN_SUCCESS) {
		g_locd_main_tid = tident.thread_id;
	}
	uint32_t icount = _dyld_image_count();
	const char *main_img = "?";
	for (uint32_t i = 0; i < icount; i++) {
		const struct mach_header *mh = _dyld_get_image_header(i);
		const char *iname = _dyld_get_image_name(i);
		if (mh && mh->magic == MH_MAGIC_64 && mh->filetype == MH_EXECUTE) {
			g_locd_base = (uintptr_t)mh;
			g_locd_slide = _dyld_get_image_vmaddr_slide(i);
			main_img = iname ? iname : "?";
			break;
		}
		if (g_locd_base == 0 && iname && strstr(iname, "/locationd") != NULL) {
			g_locd_base = (uintptr_t)mh;
			g_locd_slide = _dyld_get_image_vmaddr_slide(i);
			main_img = iname;
		}
	}
	if (g_locd_base == 0) {
		g_locd_base = (uintptr_t)_dyld_get_image_header(0);
		g_locd_slide = _dyld_get_image_vmaddr_slide(0);
		main_img = _dyld_get_image_name(0) ? _dyld_get_image_name(0) : "?";
	}
	locd_logf("hakios: locd-diag: init main_tid=%llu main_mach=0x%x base=0x%llx slide=0x%llx img=%s imgs=%u\n",
	    (unsigned long long)g_locd_main_tid, g_locd_main_mt,
	    (unsigned long long)g_locd_base, (long long)g_locd_slide, main_img, icount);

	Class eaCls = objc_getClass("EAAccessoryManager");
	if (eaCls) {
		Method m = class_getInstanceMethod(eaCls, sel_registerName("connectedAccessories"));
		if (m) {
			g_orig_ea_connected = (ea_conn_fn)method_setImplementation(m, (IMP)hook_ea_connected);
			locd_logf("hakios: locd-diag: hooked EAAccessoryManager.connectedAccessories orig=%p\n",
			    (void *)g_orig_ea_connected);
		}
	}
	Class cisCls = objc_getClass("CLInternalService");
	if (cisCls) {
		Method m = class_getInstanceMethod(cisCls, sel_registerName("listener:shouldAcceptNewConnection:"));
		if (m) {
			g_orig_cis_accept = (cis_accept_fn)method_setImplementation(m, (IMP)hook_cis_accept);
			locd_logf("hakios: locd-diag: hooked CLInternalService.listener:shouldAcceptNewConnection: orig=%p\n",
			    (void *)g_orig_cis_accept);
		}
	}

	locd_hook("CLMescalSigner", "initInSilo:", (IMP)hook_mescal_init, &g_orig_mescal_init, 0);
	locd_hook("CLWifiServiceAdapter", "beginService", (IMP)hook_ws_begin, &g_orig_ws_begin, 0);
	Class clmCls = objc_getClass("CLLocationManager");
	Class clmMeta = clmCls ? object_getClass((id)clmCls) : Nil;
	if (clmMeta) {
		Method m = class_getInstanceMethod(clmMeta, sel_registerName("authorizationStatusForBundle:"));
		if (m) {
			g_orig_clm_auth_bundle = (fn_clm_auth_bundle)method_setImplementation(m, (IMP)hook_clm_auth_bundle);
			locd_logf("hakios: locd-hook: CLLocationManager.+authorizationStatusForBundle: orig=%p\n",
			    (void *)g_orig_clm_auth_bundle);
		}
	}
	locd_hook("CLTrackingAvoidanceService", "registerForLeechedEvents", (IMP)hook_ta_reg, &g_orig_ta_reg, 0);
	locd_hook("CLTrackingAvoidanceService", "notifyCrucialStates", (IMP)hook_ta_crucial, &g_orig_ta_crucial, 0);
	locd_hook("CLLocationControllerAdapter", "beginService", (IMP)hook_lc_begin, &g_orig_lc_begin, 0);
	locd_hook("CLClientManagerAdapter", "beginService", (IMP)hook_cm_begin, &g_orig_cm_begin, 0);
	locd_hook("CLEmergencyControllerAdapter", "beginService", (IMP)hook_ec_begin, &g_orig_ec_begin, 0);
	locd_hook("CLDaemonStatusAdapter", "beginService", (IMP)hook_ds_begin, &g_orig_ds_begin, 0);
	locd_hook("RadiosPreferences", "airplaneMode", (IMP)hook_rp_airplane, &g_orig_rp_airplane, 1);
	locd_hook("CLDaemonStatusAdapter", "syncgetAirplaneMode:", (IMP)hook_ds_sync_airplane, &g_orig_ds_sync_airplane, 0);
	locd_hook("CLDaemonStatusAdapter", "syncgetThermalLevel", (IMP)hook_ds_thermal, &g_orig_ds_thermal, 0);
	locd_hook("CLDaemonStatusAdapter", "syncgetBatterySaverMode", (IMP)hook_ds_batsaver, &g_orig_ds_batsaver, 0);
	locd_hook("CLLocationProviderAdapter", "syncgetIsSimulationEnabled", (IMP)hook_lp_sim, &g_orig_lp_sim, 0);
	locd_hook("CLDataProtectionManagerAdapter", "syncgetDeviceUnlockedSinceFirstBoot", (IMP)hook_dp_unlocked, &g_orig_dp_unlocked, 1);
	locd_hook("CLClientManagerAdapter", "syncgetClientEffectiveRegistrationResultWithTransientAwareness:", (IMP)hook_cm_sync_eff_reg, &g_orig_cm_sync_eff_reg, 0);
	locd_hook("CLClientManagerStateTracker", "setLocationServicesEnabledStatus:", (IMP)hook_st_set_ls, &g_orig_st_set_ls, 0);
	locd_hook("CLInternalService", "pingDaemonWithReplyBlock:", (IMP)hook_cis_ping, &g_orig_cis_ping, 0);
	locd_hook("CLInternalService", "getLocationServicesEnabledWithReplyBlock:", (IMP)hook_cis_get_ls, &g_orig_cis_get_ls, 0);
	locd_hook("CLInternalService", "getTechnologiesInUseWithReplyBlock:", (IMP)hook_cis_get_tech, &g_orig_cis_get_tech, 0);
	locd_hook("CLInternalService", "getAppsUsingLocationWithReplyBlock:", (IMP)hook_cis_get_apps, &g_orig_cis_get_apps, 0);
	locd_hook("CLInternalService", "getPrivateMode:", (IMP)hook_cis_get_priv, &g_orig_cis_get_priv, 0);
	locd_hook("CLInternalService", "setLocationServicesEnabled:replyBlock:", (IMP)hook_cis_set_ls, &g_orig_cis_set_ls, 0);
	locd_hook("CLInternalService", "getAuthorizationStatusForBundleID:orBundlePath:replyBlock:", (IMP)hook_cis_auth_bid, &g_orig_cis_auth_bid, 0);

	pthread_t th;
	if (pthread_create(&th, NULL, locd_watchdog_thread, NULL) == 0) {
		pthread_detach(th);
	}
	pthread_t th_in;
	if (pthread_create(&th_in, NULL, locd_inflight_thread, NULL) == 0) {
		pthread_detach(th_in);
	}
}

#include "inject_weather.h"

/*
 * fileproviderd 诊断与 LocalStorage 默认启用兜底：
 * 确保 com.apple.FileProvider.LocalStorage 不会被旧 Domains.plist 覆盖为禁用状态，
 * 并在控制台记录关键域启用与库导入状态。
 */
typedef signed char (*fn_fpd_user_enabled)(id, SEL);
typedef void (*fn_fpd_set_user_enabled)(id, SEL, signed char);
typedef id (*fn_fpd_prov_dom_for_dom)(id, SEL, id);
typedef id (*fn_fpd_import_domains)(id, SEL, id, signed char);

static fn_fpd_user_enabled g_orig_fpd_user_enabled = NULL;
static fn_fpd_set_user_enabled g_orig_fpd_set_user_enabled = NULL;
static fn_fpd_prov_dom_for_dom g_orig_fpd_prov_dom_for_dom = NULL;
static fn_fpd_import_domains g_orig_fpd_import_domains = NULL;

static int g_fpd_diag_logs = 0;
static int g_fpd_fix_logs = 0;

static const char *
fpd_ident_of(id obj)
{
	if (!obj) {
		return "(nil)";
	}
	Class cls = object_getClass(obj);
	if (!cls) {
		return "(nocls)";
	}
	SEL idSel = sel_registerName("identifier");
	if (class_respondsToSelector(cls, idSel)) {
		id s = ((id (*)(id, SEL))objc_msgSend)(obj, idSel);
		return locd_obj_utf8(s);
	}
	return "(no-id)";
}

static bool
fpd_is_local_storage_provider(id prov)
{
	const char *ident = fpd_ident_of(prov);
	return ident != NULL && strcmp(ident, "com.apple.FileProvider.LocalStorage") == 0;
}

static signed char
hook_fpd_user_enabled(id self, SEL _cmd)
{
	signed char ret = g_orig_fpd_user_enabled ? g_orig_fpd_user_enabled(self, _cmd) : 0;
	id prov = NULL;
	Class cls = object_getClass(self);
	SEL provSel = sel_registerName("provider");
	if (cls && class_respondsToSelector(cls, provSel)) {
		prov = ((id (*)(id, SEL))objc_msgSend)(self, provSel);
	}
	const char *provId = fpd_ident_of(prov);
	const char *domId = fpd_ident_of(self);
	if (__sync_fetch_and_add(&g_fpd_diag_logs, 1) < 30) {
		locd_logf("hakios: fpd-diag: FPDDomain.userEnabled prov=%s dom=%s -> %d\n",
		    provId, domId, (int)ret);
	}
	if (fpd_is_local_storage_provider(prov) && ret == 0) {
		if (__sync_fetch_and_add(&g_fpd_fix_logs, 1) < 20) {
			locd_logf("hakios: fpd-fix: FPDDomain.userEnabled(%s/%s) 0 -> forcing 1\n",
			    provId, domId);
		}
		return 1;
	}
	return ret;
}

static void
hook_fpd_set_user_enabled(id self, SEL _cmd, signed char val)
{
	id prov = NULL;
	Class cls = object_getClass(self);
	SEL provSel = sel_registerName("provider");
	if (cls && class_respondsToSelector(cls, provSel)) {
		prov = ((id (*)(id, SEL))objc_msgSend)(self, provSel);
	}
	const char *provId = fpd_ident_of(prov);
	const char *domId = fpd_ident_of(self);
	if (__sync_fetch_and_add(&g_fpd_diag_logs, 1) < 30) {
		locd_logf("hakios: fpd-diag: FPDDomain.setUserEnabled prov=%s dom=%s val=%d\n",
		    provId, domId, (int)val);
	}
	signed char fwd = val;
	if (fpd_is_local_storage_provider(prov) && val == 0) {
		if (__sync_fetch_and_add(&g_fpd_fix_logs, 1) < 20) {
			locd_logf("hakios: fpd-fix: blocked setUserEnabled=0 for %s/%s -> forcing 1\n",
			    provId, domId);
		}
		fwd = 1;
	}
	if (g_orig_fpd_set_user_enabled) {
		g_orig_fpd_set_user_enabled(self, _cmd, fwd);
	}
}

static id
hook_fpd_prov_dom_for_dom(id self, SEL _cmd, id dom)
{
	id pd = g_orig_fpd_prov_dom_for_dom ? g_orig_fpd_prov_dom_for_dom(self, _cmd, dom) : NULL;
	const char *provId = fpd_ident_of(self);
	const char *domId = fpd_ident_of(dom);
	int en = -1, hid = -1;
	if (pd != NULL) {
		Class pcls = object_getClass(pd);
		SEL enSel = sel_registerName("isEnabled");
		SEL hidSel = sel_registerName("isHidden");
		if (pcls && class_respondsToSelector(pcls, enSel)) {
			en = (int)((signed char (*)(id, SEL))objc_msgSend)(pd, enSel);
		}
		if (pcls && class_respondsToSelector(pcls, hidSel)) {
			hid = (int)((signed char (*)(id, SEL))objc_msgSend)(pd, hidSel);
		}
	}
	if (__sync_fetch_and_add(&g_fpd_diag_logs, 1) < 30) {
		locd_logf("hakios: fpd-diag: providerDomainForDomain prov=%s dom=%s pd=%p en=%d hid=%d\n",
		    provId, domId, (void *)pd, en, hid);
	}
	if (fpd_is_local_storage_provider(self) && pd != NULL && en == 0) {
		Class pcls = object_getClass(pd);
		SEL setEnSel = sel_registerName("setEnabled:");
		if (pcls && class_respondsToSelector(pcls, setEnSel)) {
			((void (*)(id, SEL, signed char))objc_msgSend)(pd, setEnSel, 1);
			if (__sync_fetch_and_add(&g_fpd_fix_logs, 1) < 20) {
				locd_logf("hakios: fpd-fix: forced FPProviderDomain.setEnabled:1 for %s/%s\n",
				    provId, domId);
			}
		}
	}
	return pd;
}

typedef signed char (*fn_fpd_is_eligible)(id, SEL, const struct statfs *);
typedef id (*fn_url_volume_uuid)(id, SEL);
typedef signed char (*fn_fpd_load_home_vol)(id, SEL);
typedef id (*fn_fpd_load_single_vol)(id, SEL, const struct statfs *, unsigned int);

static fn_fpd_is_eligible g_orig_fpd_is_eligible;
static fn_url_volume_uuid g_orig_url_volume_uuid;
static fn_fpd_load_home_vol g_orig_fpd_load_home_vol;
static fn_fpd_load_single_vol g_orig_fpd_load_single_vol;

static signed char
hook_fpd_is_eligible(id self, SEL _cmd, const struct statfs *sfs)
{
	signed char ret = g_orig_fpd_is_eligible ? g_orig_fpd_is_eligible(self, _cmd, sfs) : 0;
	const char *mnt = (sfs && sfs->f_mntonname[0]) ? sfs->f_mntonname : "?";
	const char *fst = (sfs && sfs->f_fstypename[0]) ? sfs->f_fstypename : "?";
	uint32_t flags = sfs ? sfs->f_flags : 0;
	if (__sync_fetch_and_add(&g_fpd_diag_logs, 1) < 30) {
		locd_logf("hakios: fpd-diag: FPDVolume.isEligibleForFPFS mnt=%s fstype=%s flags=0x%x -> %d\n",
		    mnt, fst, (unsigned)flags, (int)ret);
	}
	if (ret == 0 && sfs != NULL &&
	    (flags & MNT_LOCAL) != 0 && (flags & MNT_RDONLY) == 0 &&
	    (strcmp(fst, "hfs") == 0 || strcmp(fst, "apfs") == 0)) {
		if (__sync_fetch_and_add(&g_fpd_fix_logs, 1) < 20) {
			locd_logf("hakios: fpd-fix: FPDVolume.isEligibleForFPFS(%s fstype=%s) 0 -> forcing 1\n",
			    mnt, fst);
		}
		return 1;
	}
	return ret;
}

static id
hook_url_volume_uuid(id self, SEL _cmd)
{
	id uuid = g_orig_url_volume_uuid ? g_orig_url_volume_uuid(self, _cmd) : NULL;
	if (uuid != NULL) {
		return uuid;
	}
	const char *path = NULL;
	SEL pathSel = sel_registerName("path");
	Class cls = object_getClass(self);
	if (cls && class_respondsToSelector(cls, pathSel)) {
		id pObj = ((id (*)(id, SEL))objc_msgSend)(self, pathSel);
		path = locd_obj_utf8(pObj);
	}
	if (path != NULL && (strncmp(path, "/private/var", 12) == 0 || strncmp(path, "/var", 4) == 0)) {
		Class uuidCls = objc_getClass("NSUUID");
		Class strCls = objc_getClass("NSString");
		if (uuidCls && strCls) {
			id uuidStr = ((id (*)(id, SEL, const char *))objc_msgSend)(
			    (id)strCls, sel_registerName("stringWithUTF8String:"),
			    "5E8F1A2B-3C4D-4E5F-8A9B-0C1D2E3F4A5B");
			id allocObj = ((id (*)(id, SEL))objc_msgSend)((id)uuidCls, sel_registerName("alloc"));
			uuid = ((id (*)(id, SEL, id))objc_msgSend)(allocObj, sel_registerName("initWithUUIDString:"), uuidStr);
			if (uuid != NULL) {
				if (__sync_fetch_and_add(&g_fpd_fix_logs, 1) < 20) {
					locd_logf("hakios: fpd-fix: NSURL.fp_volumeUUID(%s) nil -> deterministic HFS+ UUID\n", path);
				}
				return uuid;
			}
		}
	}
	return NULL;
}

static signed char
hook_fpd_load_home_vol(id self, SEL _cmd)
{
	signed char ret = g_orig_fpd_load_home_vol ? g_orig_fpd_load_home_vol(self, _cmd) : 0;
	locd_logf("hakios: fpd-diag: FPDVolumeManager.loadHomeVolume -> %d\n", (int)ret);
	return ret;
}

static id
hook_fpd_load_single_vol(id self, SEL _cmd, const struct statfs *sfs, unsigned int role)
{
	id vol = g_orig_fpd_load_single_vol ? g_orig_fpd_load_single_vol(self, _cmd, sfs, role) : NULL;
	const char *mnt = (sfs && sfs->f_mntonname[0]) ? sfs->f_mntonname : "?";
	const char *fst = (sfs && sfs->f_fstypename[0]) ? sfs->f_fstypename : "?";
	locd_logf("hakios: fpd-diag: FPDVolumeManager.loadSingleVolume(%s %s role=%u) -> %p\n",
	    mnt, fst, role, (void *)vol);
	return vol;
}

static id
hook_fpd_import_domains(id self, SEL _cmd, id lib, signed char updatePlist)
{
	const char *provId = fpd_ident_of(self);
	if (__sync_fetch_and_add(&g_fpd_diag_logs, 1) < 30) {
		locd_logf("hakios: fpd-diag: FPDProvider.importDomainsFromLibrary prov=%s lib=%s updatePlist=%d\n",
		    provId, locd_obj_utf8(lib), (int)updatePlist);
	}
	return g_orig_fpd_import_domains ? g_orig_fpd_import_domains(self, _cmd, lib, updatePlist) : NULL;
}

static int
fpd_hook_method(const char *cls_name, const char *sel_name, IMP ours, IMP *orig_out)
{
	Class cls = objc_getClass(cls_name);
	if (!cls) {
		return 0;
	}
	SEL sel = sel_registerName(sel_name);
	Method m = class_getInstanceMethod(cls, sel);
	if (!m) {
		locd_logf("hakios: fpd-hook: missing %s.%s\n", cls_name, sel_name);
		return 1;
	}
	IMP cur = method_getImplementation(m);
	if (cur == ours) {
		return 1;
	}
	const char *enc = method_getTypeEncoding(m);
	*orig_out = method_setImplementation(m, ours);
	locd_logf("hakios: fpd-hook: %s.%s enc=%s orig=%p\n",
	    cls_name, sel_name, enc ? enc : "?", (void *)(*orig_out));
	return 1;
}

static void
fpd_install_hooks_try(void)
{
	static int fpd_installed = 0;
	if (fpd_installed == 0xff) {
		return;
	}
	if (!(fpd_installed & 1) && fpd_hook_method("FPDDomain", "userEnabled", (IMP)hook_fpd_user_enabled, (IMP *)&g_orig_fpd_user_enabled)) {
		fpd_installed |= 1;
	}
	if (!(fpd_installed & 2) && fpd_hook_method("FPDDomain", "setUserEnabled:", (IMP)hook_fpd_set_user_enabled, (IMP *)&g_orig_fpd_set_user_enabled)) {
		fpd_installed |= 2;
	}
	if (!(fpd_installed & 4) && fpd_hook_method("FPDProvider", "providerDomainForDomain:", (IMP)hook_fpd_prov_dom_for_dom, (IMP *)&g_orig_fpd_prov_dom_for_dom)) {
		fpd_installed |= 4;
	}
	if (!(fpd_installed & 8) && fpd_hook_method("FPDProvider", "importDomainsFromLibrary:updatePlist:", (IMP)hook_fpd_import_domains, (IMP *)&g_orig_fpd_import_domains)) {
		fpd_installed |= 8;
	}
	if (!(fpd_installed & 16) && fpd_hook_method("FPDVolume", "isEligibleForFPFS:", (IMP)hook_fpd_is_eligible, (IMP *)&g_orig_fpd_is_eligible)) {
		fpd_installed |= 16;
	}
	if (!(fpd_installed & 32) && fpd_hook_method("NSURL", "fp_volumeUUID", (IMP)hook_url_volume_uuid, (IMP *)&g_orig_url_volume_uuid)) {
		fpd_installed |= 32;
	}
	if (!(fpd_installed & 64) && fpd_hook_method("FPDVolumeManager", "loadHomeVolume", (IMP)hook_fpd_load_home_vol, (IMP *)&g_orig_fpd_load_home_vol)) {
		fpd_installed |= 64;
	}
	if (!(fpd_installed & 128) && fpd_hook_method("FPDVolumeManager", "loadSingleVolume:role:", (IMP)hook_fpd_load_single_vol, (IMP *)&g_orig_fpd_load_single_vol)) {
		fpd_installed |= 128;
	}
}

static void
fpd_image_added(const struct mach_header *mh, intptr_t img_slide)
{
	(void)mh;
	(void)img_slide;
	fpd_install_hooks_try();
}

typedef id (*fn_fm_group_url)(id, SEL, id);
typedef id (*fn_fpe_doc_url)(id, SEL);
typedef id (*fn_fpe_item_for_id)(id, SEL, id, id *);
static fn_fm_group_url g_orig_fm_group_url = NULL;
static fn_fpe_doc_url g_orig_fpe_doc_url = NULL;
static fn_fpe_item_for_id g_orig_fpe_item_for_id = NULL;
static int g_lsfp_group_logs = 0;
static int g_lsfp_item_logs = 0;

static const char *
lsfp_find_group_path(void)
{
	static char cached[256] = "";
	if (cached[0] != '\0') {
		return cached;
	}
	const char *known = "/private/var/mobile/Containers/Shared/AppGroup/2E417FB6-DBCA-4B4E-A8CD-BAC3455499EA";
	struct stat st;
	if (stat(known, &st) == 0 && S_ISDIR(st.st_mode)) {
		snprintf(cached, sizeof(cached), "%s", known);
		return cached;
	}
	return NULL;
}

static id
hook_fm_group_url(id self, SEL _cmd, id groupId)
{
	id url = g_orig_fm_group_url ? g_orig_fm_group_url(self, _cmd, groupId) : NULL;
	const char *gid = locd_obj_utf8(groupId);
	if (__sync_fetch_and_add(&g_lsfp_group_logs, 1) < 12) {
		locd_logf("hakios: lsfp-diag: containerURLForAppGroup(%s) -> %s\n",
		    gid ? gid : "(nil)", url ? text_of(url) : "(nil)");
	}
	if (url == NULL && gid != NULL && strcmp(gid, "group.com.apple.FileProvider.LocalStorage") == 0) {
		const char *fallback = lsfp_find_group_path();
		if (fallback != NULL) {
			Class strCls = objc_getClass("NSString");
			Class urlCls = objc_getClass("NSURL");
			if (strCls && urlCls) {
				id ns = ((id (*)(id, SEL, const char *))objc_msgSend)(
				    (id)strCls, sel_registerName("stringWithUTF8String:"), fallback);
				url = ((id (*)(id, SEL, id))objc_msgSend)(
				    (id)urlCls, sel_registerName("fileURLWithPath:"), ns);
				locd_logf("hakios: lsfp-fix: containerURLForAppGroup(%s) nil -> fallback %s\n", gid, fallback);
			}
		}
	}
	return url;
}

static id
hook_fpe_doc_url(id self, SEL _cmd)
{
	id url = g_orig_fpe_doc_url ? g_orig_fpe_doc_url(self, _cmd) : NULL;
	if (__sync_fetch_and_add(&g_lsfp_group_logs, 1) < 16) {
		locd_logf("hakios: lsfp-diag: documentStorageURL -> %s\n", url ? text_of(url) : "(nil)");
	}
	if (url == NULL) {
		const char *grp = lsfp_find_group_path();
		if (grp != NULL) {
			char storage[320];
			snprintf(storage, sizeof(storage), "%s/File Provider Storage", grp);
			struct stat st;
			if (stat(storage, &st) == 0 && S_ISDIR(st.st_mode)) {
				Class strCls = objc_getClass("NSString");
				Class urlCls = objc_getClass("NSURL");
				if (strCls && urlCls) {
					id ns = ((id (*)(id, SEL, const char *))objc_msgSend)(
					    (id)strCls, sel_registerName("stringWithUTF8String:"), storage);
					url = ((id (*)(id, SEL, id, signed char))objc_msgSend)(
					    (id)urlCls, sel_registerName("fileURLWithPath:isDirectory:"), ns, 1);
					locd_logf("hakios: lsfp-fix: documentStorageURL nil -> fallback %s\n", storage);
				}
			}
		}
	}
	return url;
}

static id
hook_fpe_item_for_id(id self, SEL _cmd, id ident, id *outErr)
{
	id item = g_orig_fpe_item_for_id ? g_orig_fpe_item_for_id(self, _cmd, ident, outErr) : NULL;
	if (__sync_fetch_and_add(&g_lsfp_item_logs, 1) < 12) {
		id errObj = outErr ? *outErr : NULL;
		locd_logf("hakios: lsfp-diag: itemForIdentifier(%s) -> item=%p err=%s\n",
		    locd_obj_utf8(ident), (void *)item, errObj ? text_of(errObj) : "none");
	}
	return item;
}

static void
fp_uuid_try_install(void)
{
	if (g_orig_url_volume_uuid == NULL) {
		fpd_hook_method("NSURL", "fp_volumeUUID", (IMP)hook_url_volume_uuid, (IMP *)&g_orig_url_volume_uuid);
	}
	if (who != NULL && (strcmp(who, "LocalStorageFileProvider") == 0 || strcmp(who, "Files") == 0)) {
		if (g_orig_fm_group_url == NULL) {
			fpd_hook_method("NSFileManager", "containerURLForSecurityApplicationGroupIdentifier:",
			    (IMP)hook_fm_group_url, (IMP *)&g_orig_fm_group_url);
		}
		if (g_orig_fpe_doc_url == NULL) {
			fpd_hook_method("NSFileProviderExtension", "documentStorageURL",
			    (IMP)hook_fpe_doc_url, (IMP *)&g_orig_fpe_doc_url);
		}
		if (g_orig_fpe_item_for_id == NULL) {
			fpd_hook_method("NSFileProviderExtension", "itemForIdentifier:error:",
			    (IMP)hook_fpe_item_for_id, (IMP *)&g_orig_fpe_item_for_id);
		}
	}
}

static void
fp_uuid_image_added(const struct mach_header *mh, intptr_t img_slide)
{
	(void)mh;
	(void)img_slide;
	fp_uuid_try_install();
}

static void
fpd_diag_and_fix_init(void)
{
	locd_logf("hakios: fpd-fix: arming fileproviderd diagnostics and LocalStorage default-enable guard\n");
	fpd_install_hooks_try();
	if (g_orig_fpd_user_enabled == NULL || g_orig_fpd_prov_dom_for_dom == NULL) {
		_dyld_register_func_for_add_image(fpd_image_added);
	}
}

static BOOL (*g_orig_mc_bt_allowed)(id, SEL);
static int (*g_orig_mc_eff_bool)(id, SEL, id);

static BOOL
hook_mc_bt_allowed(__unused id self, __unused SEL sel)
{
	return YES;
}

static int
hook_mc_eff_bool(id self, SEL sel, id setting)
{
	if (setting != nil) {
		const char *s = ((const char *(*)(id, SEL))objc_msgSend)(setting, sel_registerName("UTF8String"));
		if (s != NULL && strcmp(s, "allowBluetoothModification") == 0) {
			return 1;
		}
	}
	return g_orig_mc_eff_bool ? g_orig_mc_eff_bool(self, sel, setting) : 0;
}

static void
bt_mc_try_install(void)
{
	if (g_orig_mc_bt_allowed == NULL) {
		watch("MCProfileConnection", "isBluetoothModificationAllowed", (IMP)hook_mc_bt_allowed, &g_orig_mc_bt_allowed);
	}
	if (g_orig_mc_eff_bool == NULL) {
		watch("MCProfileConnection", "effectiveBoolValueForSetting:", (IMP)hook_mc_eff_bool, &g_orig_mc_eff_bool);
	}
}

static void
bt_mc_image_added(const struct mach_header *mh, intptr_t img_slide)
{
	(void)mh;
	(void)img_slide;
	bt_mc_try_install();
}

__attribute__((constructor))
static void
hakios_app_init(void)
{
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS };
	struct sigaction action = { 0 };
	const char *name = getprogname();
	char line[200];
	size_t length = 0;
	int n;

	if (name == NULL) {
		return;
	}
	who = name;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	/*
	 * r422: 严禁把全系统第三方 App 的 stderr(fd=2) 重定向到同步内核串口 /dev/console（QQ/抖音反射 ObjC 属性单次会灌
	 * 2,455 行 ~250KB 同步阻塞主线程！）。仅保留 console fd 给 killed() 崩溃栈回溯，以及 Sileo 专项诊断。
	 */
	int is_sileo = (strcmp(name, "Sileo") == 0);
	console = open("/dev/console", O_WRONLY | O_CLOEXEC);
	if (is_sileo && console >= 0) {
		dup2(console, 2);
	}
	action.sa_sigaction = killed;
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&action.sa_mask);
	for (unsigned i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &action, NULL);
	}
	if (is_sileo) {
		dispatch_async(dispatch_get_main_queue(), ^{ keep_to_the_repositories(); });
	} else if (strcmp(name, "locationd") == 0) {
		locd_diag_init();
	} else if (strcmp(name, "fileproviderd") == 0) {
		fpd_diag_and_fix_init();
	} else if (strcmp(name, "LocalStorageFileProvider") == 0 || strcmp(name, "Files") == 0) {
		/* 为 HFS+ /private/var 上的 LocalStorageFileProvider 与 Files 进程补齐确定性 NSURL.fp_volumeUUID，防止“我的 iPhone”读取失败或漏枚举 */
		fp_uuid_try_install();
		if (g_orig_url_volume_uuid == NULL) {
			_dyld_register_func_for_add_image(fp_uuid_image_added);
		}
	} else if (strcmp(name, "Preferences") == 0) {
		bt_mc_try_install();
		if (g_orig_mc_bt_allowed == NULL || g_orig_mc_eff_bool == NULL) {
			_dyld_register_func_for_add_image(bt_mc_image_added);
		}
	}
	bt_mc_try_install();
	hakios_weather_bridge_init(name);
	hakios_weather_net_init(name);
	hakios_media_kit_init(name);
	/* r422: 将 8 条历史 Sileo 串口调试 Hook 严格限定仅 Sileo 进程启用，彻底释放全系统 App HTTP/文件/后台任务主线程同步串口阻塞 */
	if (is_sileo) {
		watch("UIApplication", "beginBackgroundTaskWithExpirationHandler:", (IMP)watched_begin_task, &begin_task);
		/*
		 * NSURLSessionTask alone: its subclasses inherit the very same method, and watching it twice
		 * would leave ours as the "original" of itself -- a call that never returns.
		 */
		watch("NSURLSessionTask", "resume", (IMP)watched_resume_task, &resume_task);
		watch("NSFileManager", "moveItemAtURL:toURL:error:", (IMP)watched_move_url, &move_url);
		watch("NSFileManager", "copyItemAtURL:toURL:error:", (IMP)watched_copy_url, &copy_url);
		watch("NSFileManager", "moveItemAtPath:toPath:error:", (IMP)watched_move_path, &move_path);
		watch("NSFileManager", "copyItemAtPath:toPath:error:", (IMP)watched_copy_path, &copy_path);
		watch("NSFileManager", "removeItemAtURL:error:", (IMP)watched_remove_url, &remove_url);
		watch("NSFileManager", "removeItemAtPath:error:", (IMP)watched_remove_path, &remove_path);
	}
	n = snprintf(line, sizeof(line), "hakios: %s: started as uid %d (effective %d), watching for what kills it\n",
	    name, (int)getuid(), (int)geteuid());
	say(line, (size_t)(n > 0 ? n : 0));
}
