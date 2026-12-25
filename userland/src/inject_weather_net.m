#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "inject_weather.h"

static void
hwn_log(const char *fmt, ...)
{
	char line[640];
	va_list ap;
	int n, fd;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n >= (int)sizeof(line)) {
		n = (int)sizeof(line) - 1;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static bool
hwn_is_weather_proc(const char *progname)
{
	if (!progname) {
		return false;
	}
	return strcmp(progname, "Weather") == 0 ||
	       strcmp(progname, "WeatherWidget") == 0 ||
	       strcmp(progname, "weatherd") == 0 ||
	       strcmp(progname, "WeatherPoster") == 0;
}

/* ---- 1. NWPath.status Swift ABI wrapper & C network hooks ---- */

static uintptr_t g_orig_nwpath_status = 0;
static volatile int g_nwpath_log_cnt = 0;

__attribute__((used))
static uintptr_t
hwn_get_orig_nwpath_status(void)
{
	return g_orig_nwpath_status;
}

__attribute__((used))
static uint8_t
hwn_filter_nwpath_status(uint8_t raw)
{
	int cnt = __atomic_fetch_add(&g_nwpath_log_cnt, 1, __ATOMIC_RELAXED);
	if (cnt < 10) {
		hwn_log("hakios: weather: NWPath.status raw=%u -> satisfied(0) (#%d)\n",
		    (unsigned)raw, cnt + 1);
	}
	/* NWPath.Status.satisfied 在 libswiftNetwork 中对应枚举值 0 */
	return 0;
}

__attribute__((naked))
static void
hwn_hook_nwpath_status(void)
{
	__asm__ volatile(
		"sub sp, sp, #0xa0\n"
		"stp x29, x30, [sp, #0x90]\n"
		"add x29, sp, #0x90\n"
		"stp x0, x1,   [sp, #0x00]\n"
		"stp x2, x3,   [sp, #0x10]\n"
		"stp x4, x5,   [sp, #0x20]\n"
		"stp x6, x7,   [sp, #0x30]\n"
		"stp x8, x19,  [sp, #0x40]\n"
		"stp x20, x21, [sp, #0x50]\n"
		"bl _hwn_get_orig_nwpath_status\n"
		"mov x16, x0\n"
		"ldp x0, x1,   [sp, #0x00]\n"
		"ldp x2, x3,   [sp, #0x10]\n"
		"ldp x4, x5,   [sp, #0x20]\n"
		"ldp x6, x7,   [sp, #0x30]\n"
		"ldp x8, x19,  [sp, #0x40]\n"
		"ldp x20, x21, [sp, #0x50]\n"
		"cbz x16, 1f\n"
		"blr x16\n"
		"b 2f\n"
	"1:\n"
		"ldrb w9, [x20]\n"
		"strb w9, [x8]\n"
	"2:\n"
		"ldr x19, [sp, #0x40]\n"
		"ldrb w0, [x19]\n"
		"bl _hwn_filter_nwpath_status\n"
		"strb w0, [x19]\n"
		"ldp x0, x1,   [sp, #0x00]\n"
		"ldp x2, x3,   [sp, #0x10]\n"
		"ldp x4, x5,   [sp, #0x20]\n"
		"ldp x6, x7,   [sp, #0x30]\n"
		"ldp x8, x19,  [sp, #0x40]\n"
		"ldp x20, x21, [sp, #0x50]\n"
		"ldp x29, x30, [sp, #0x90]\n"
		"add sp, sp, #0xa0\n"
		"ret\n"
	);
}

static int (*g_orig_nw_path_get_status)(void *path) = NULL;
static volatile int g_cpath_log_cnt = 0;

static int
hwn_hook_nw_path_get_status(void *path)
{
	int st = g_orig_nw_path_get_status ? g_orig_nw_path_get_status(path) : 1;
	int cnt = __atomic_fetch_add(&g_cpath_log_cnt, 1, __ATOMIC_RELAXED);
	if (cnt < 8) {
		hwn_log("hakios: weather: nw_path_get_status(%p)=%d -> satisfied(1)\n", path, st);
	}
	return 1; /* nw_path_status_satisfied */
}

static Boolean (*g_orig_sc_reach_flags)(SCNetworkReachabilityRef target, SCNetworkReachabilityFlags *flags) = NULL;
static volatile int g_sc_log_cnt = 0;

static Boolean
hwn_hook_sc_reach_flags(SCNetworkReachabilityRef target, SCNetworkReachabilityFlags *flags)
{
	SCNetworkReachabilityFlags raw = 0;
	Boolean ok = g_orig_sc_reach_flags ? g_orig_sc_reach_flags(target, &raw) : TRUE;
	int cnt = __atomic_fetch_add(&g_sc_log_cnt, 1, __ATOMIC_RELAXED);
	if (cnt < 6) {
		hwn_log("hakios: weather: SCReachability ok=%d raw=%#x\n", (int)ok, (unsigned)raw);
	}
	if (flags) {
		*flags = kSCNetworkReachabilityFlagsReachable;
	}
	return TRUE;
}

static void (*g_orig_os_log_impl)(void *dso, os_log_t log, os_log_type_t type, const char *fmt, uint8_t *buf, uint32_t sz) = NULL;
static volatile int g_oslog_cnt = 0;

/* ---- WeatherWidget 穿透 Chained Fixups 跳过写死的 isJWTEnabled=true ---- */
__attribute__((used))
static uintptr_t g_orig_make_authenticator = 0;

__attribute__((naked))
static void
hwn_hook_make_authenticator(void)
{
	__asm__ volatile(
		"mov w2, #0\n"
		"adrp x16, _g_orig_make_authenticator@PAGE\n"
		"ldr  x16, [x16, _g_orig_make_authenticator@PAGEOFF]\n"
		"br   x16\n"
	);
}

typedef struct {
	const char *label;
	uintptr_t orig_ptr;
	void *replacement;
} hwn_ptr_rebind_t;

static void
hwn_rebind_got_by_ptr(const struct mach_header *mh, intptr_t slide, const char *img_name,
                      const hwn_ptr_rebind_t *items, size_t nitems)
{
	if (!mh || mh->magic != MH_MAGIC_64 || !items || nitems == 0) {
		return;
	}
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) {
		return;
	}
#endif
	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	const uint8_t *cur = (const uint8_t *)(mh64 + 1);
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
			const struct section_64 *sects = (const struct section_64 *)(seg + 1);
			for (uint32_t s = 0; s < seg->nsects; s++) {
				uint8_t stype = sects[s].flags & SECTION_TYPE;
				if (stype != S_NON_LAZY_SYMBOL_POINTERS && stype != S_LAZY_SYMBOL_POINTERS) {
					continue;
				}
				if (sects[s].size < sizeof(uintptr_t)) {
					continue;
				}
				uintptr_t *ptrs = (uintptr_t *)(sects[s].addr + slide);
				size_t count = (size_t)(sects[s].size / sizeof(uintptr_t));
				bool any_hit = false;
				for (size_t k = 0; k < count && !any_hit; k++) {
					uintptr_t v = ptrs[k];
					if (v == 0) continue;
					for (size_t r = 0; r < nitems; r++) {
						if (items[r].orig_ptr != 0 && v == items[r].orig_ptr) {
							any_hit = true;
							break;
						}
					}
				}
				if (!any_hit) continue;

				vm_address_t page_start = ((vm_address_t)ptrs) & ~(vm_address_t)(vm_page_size - 1);
				vm_size_t page_len = (vm_size_t)((uintptr_t)(ptrs + count) - page_start);
				kern_return_t kr = vm_protect(mach_task_self(), page_start, page_len, FALSE,
				    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
				if (kr != KERN_SUCCESS) {
					hwn_log("hakios: weather: vm_protect(GOT ptr) failed for %s (%d)\n",
					    img_name ? img_name : "?", (int)kr);
					continue;
				}
				for (size_t k = 0; k < count; k++) {
					uintptr_t v = ptrs[k];
					if (v == 0) continue;
					for (size_t r = 0; r < nitems; r++) {
						if (items[r].orig_ptr != 0 && v == items[r].orig_ptr) {
							ptrs[k] = (uintptr_t)items[r].replacement;
							hwn_log("hakios: weather: patched GOT %s in %s (slot=%p orig=%#lx -> %p)\n",
							    items[r].label, img_name ? img_name : "?",
							    (void *)&ptrs[k], (unsigned long)v, items[r].replacement);
						}
					}
				}
				if (strncmp(sects[s].segname, "__DATA_CONST", 16) == 0) {
					(void)vm_protect(mach_task_self(), page_start, page_len, FALSE, VM_PROT_READ);
				}
			}
		}
		cur += lc->cmdsize;
	}
}

static Boolean (*g_orig_cfpref_get_bool)(CFStringRef key, CFStringRef appID, Boolean *hasValid) = NULL;
static CFPropertyListRef (*g_orig_cfpref_copy_app)(CFStringRef key, CFStringRef appID) = NULL;

static Boolean
hwn_hook_cfpref_get_bool(CFStringRef key, CFStringRef appID, Boolean *hasValid)
{
	if (key && CFEqual(key, CFSTR("weatherdaemon.enableJWTTokenAuth"))) {
		if (hasValid) {
			*hasValid = true;
		}
		return false;
	}
	return g_orig_cfpref_get_bool ? g_orig_cfpref_get_bool(key, appID, hasValid) : false;
}

static CFPropertyListRef
hwn_hook_cfpref_copy_app(CFStringRef key, CFStringRef appID)
{
	if (key && CFEqual(key, CFSTR("weatherdaemon.enableJWTTokenAuth"))) {
		CFRetain(kCFBooleanFalse);
		return kCFBooleanFalse;
	}
	return g_orig_cfpref_copy_app ? g_orig_cfpref_copy_app(key, appID) : NULL;
}

static bool
hwn_want_log_fmt(os_log_type_t type, const char *fmt)
{
	if (!fmt) {
		return false;
	}
	if (type == OS_LOG_TYPE_ERROR || type == OS_LOG_TYPE_FAULT) {
		return true;
	}
	const char *pname = getprogname();
	if (pname && strcmp(pname, "WeatherWidget") == 0) {
		return strstr(fmt, "Timeline") != NULL ||
		       strstr(fmt, "location") != NULL ||
		       strstr(fmt, "Location") != NULL ||
		       strstr(fmt, "authorization") != NULL ||
		       strstr(fmt, "cachedLocation") != NULL ||
		       strstr(fmt, "singleLocationUpdate") != NULL ||
		       strstr(fmt, "placeholder") != NULL ||
		       strstr(fmt, "weather") != NULL ||
		       strstr(fmt, "Weather") != NULL ||
		       strstr(fmt, "failed") != NULL ||
		       strstr(fmt, "Failed") != NULL;
	}
	return strstr(fmt, "offline") != NULL ||
	       strstr(fmt, "Offline") != NULL ||
	       strstr(fmt, "Unavailable") != NULL ||
	       strstr(fmt, "unavailable") != NULL ||
	       strstr(fmt, "failed to fetch") != NULL ||
	       strstr(fmt, "Failed") != NULL;
}

static void
hwn_hook_os_log_impl(void *dso, os_log_t log, os_log_type_t type, const char *fmt, uint8_t *buf, uint32_t sz)
{
	if (g_orig_os_log_impl) {
		g_orig_os_log_impl(dso, log, type, fmt, buf, sz);
	}
	if (hwn_want_log_fmt(type, fmt)) {
		const char *pname = getprogname();
		int max_logs = (pname && strcmp(pname, "WeatherWidget") == 0) ? 60 : 20;
		int cnt = __atomic_fetch_add(&g_oslog_cnt, 1, __ATOMIC_RELAXED);
		if (cnt < max_logs) {
			/* 提取 os_log 编码缓冲区中的可读字符串片段以便看清 %{public}s / domain 等 */
			char extra[160] = {0};
			uint32_t ei = 0;
			if (buf && sz > 0) {
				uint32_t lim = sz < 512 ? sz : 512;
				int in_ascii = 0;
				for (uint32_t i = 0; i < lim && ei + 2 < sizeof(extra); i++) {
					uint8_t c = buf[i];
					if (c >= 0x20 && c < 0x7f) {
						extra[ei++] = (char)c;
						in_ascii = 1;
					} else if (in_ascii) {
						extra[ei++] = ' ';
						in_ascii = 0;
					}
				}
				extra[ei] = '\0';
			}
			hwn_log("hakios: weather: %s os_log[type=%u #%d]: %.140s | args=[%.140s]\n",
			    pname ? pname : "?", (unsigned)type, cnt + 1, fmt, extra);
		}
	}
}

/* ---- 2. Mach-O __got / __la_symbol_ptr 重绑定 ---- */

typedef struct {
	const char *sym_name;
	void *replacement;
	uintptr_t *orig_slot;
} hwn_rebind_t;

static void
hwn_rebind_section(const struct section_64 *sect, intptr_t slide,
                   const struct nlist_64 *symtab, uint32_t nsyms,
                   const char *strtab, size_t strsize,
                   const uint32_t *indirect_symtab, uint32_t nindirect,
                   const hwn_rebind_t *rebinds, size_t nrebinds, const char *img_name)
{
	if (sect->size < sizeof(void *) || sect->reserved1 >= nindirect) {
		return;
	}
	uint32_t count = (uint32_t)(sect->size / sizeof(void *));
	if (sect->reserved1 + count > nindirect) {
		count = nindirect - sect->reserved1;
	}
	uintptr_t *ptrs = (uintptr_t *)(sect->addr + slide);
	const uint32_t *indices = indirect_symtab + sect->reserved1;

	/* 先扫描是否有需要替换的项，再申请写权限 */
	bool any_hit = false;
	for (uint32_t i = 0; i < count && !any_hit; i++) {
		uint32_t symidx = indices[i];
		if ((symidx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) || symidx >= nsyms) {
			continue;
		}
		uint32_t strx = symtab[symidx].n_un.n_strx;
		if (strx >= strsize) {
			continue;
		}
		const char *sname = strtab + strx;
		for (size_t r = 0; r < nrebinds; r++) {
			if (strcmp(sname, rebinds[r].sym_name) == 0) {
				any_hit = true;
				break;
			}
		}
	}
	if (!any_hit) {
		return;
	}

	vm_address_t page_start = ((vm_address_t)ptrs) & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t page_len = (vm_size_t)((uintptr_t)(ptrs + count) - page_start);
	kern_return_t kr = vm_protect(mach_task_self(), page_start, page_len, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		hwn_log("hakios: weather: vm_protect failed for %s (%d)\n", img_name ? img_name : "?", (int)kr);
		return;
	}

	for (uint32_t i = 0; i < count; i++) {
		uint32_t symidx = indices[i];
		if ((symidx & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) || symidx >= nsyms) {
			continue;
		}
		uint32_t strx = symtab[symidx].n_un.n_strx;
		if (strx >= strsize) {
			continue;
		}
		const char *sname = strtab + strx;
		for (size_t r = 0; r < nrebinds; r++) {
			if (strcmp(sname, rebinds[r].sym_name) == 0) {
				if (rebinds[r].orig_slot && *rebinds[r].orig_slot == 0 && ptrs[i] != (uintptr_t)rebinds[r].replacement) {
					*rebinds[r].orig_slot = ptrs[i];
				}
				ptrs[i] = (uintptr_t)rebinds[r].replacement;
				hwn_log("hakios: weather: rebound %s in %s (orig=%#lx -> %p)\n",
				    sname, img_name ? img_name : "?",
				    (unsigned long)(rebinds[r].orig_slot ? *rebinds[r].orig_slot : 0),
				    rebinds[r].replacement);
			}
		}
	}
	if (strncmp(sect->segname, "__DATA_CONST", 16) == 0) {
		(void)vm_protect(mach_task_self(), page_start, page_len, FALSE, VM_PROT_READ);
	}
}

static void
hwn_rebind_image(const struct mach_header *mh, intptr_t slide, const char *img_name,
                 const hwn_rebind_t *rebinds, size_t nrebinds)
{
	if (!mh || mh->magic != MH_MAGIC_64) {
		return;
	}
#ifdef MH_DYLIB_IN_CACHE
	if (mh->flags & MH_DYLIB_IN_CACHE) {
		return;
	}
#endif
	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	const uint8_t *cur = (const uint8_t *)(mh64 + 1);
	const struct segment_command_64 *linkedit_seg = NULL;
	const struct symtab_command *symtab_cmd = NULL;
	const struct dysymtab_command *dysym_cmd = NULL;

	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
			if (strcmp(seg->segname, SEG_LINKEDIT) == 0) {
				linkedit_seg = seg;
			}
		} else if (lc->cmd == LC_SYMTAB) {
			symtab_cmd = (const struct symtab_command *)cur;
		} else if (lc->cmd == LC_DYSYMTAB) {
			dysym_cmd = (const struct dysymtab_command *)cur;
		}
		cur += lc->cmdsize;
	}

	if (!linkedit_seg || !symtab_cmd || !dysym_cmd || dysym_cmd->nindirectsyms == 0) {
		return;
	}
	uintptr_t linkedit_base = (uintptr_t)slide + linkedit_seg->vmaddr - linkedit_seg->fileoff;
	const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
	const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
	const uint32_t *ind = (const uint32_t *)(linkedit_base + dysym_cmd->indirectsymoff);

	cur = (const uint8_t *)(mh64 + 1);
	for (uint32_t i = 0; i < mh64->ncmds; i++) {
		const struct load_command *lc = (const struct load_command *)cur;
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cur;
			const struct section_64 *sects = (const struct section_64 *)(seg + 1);
			for (uint32_t s = 0; s < seg->nsects; s++) {
				uint8_t stype = sects[s].flags & SECTION_TYPE;
				if (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS) {
					hwn_rebind_section(&sects[s], slide, symtab, symtab_cmd->nsyms,
					    strtab, symtab_cmd->strsize, ind, dysym_cmd->nindirectsyms,
					    rebinds, nrebinds, img_name);
				}
			}
		}
		cur += lc->cmdsize;
	}
}

/* ---- 3. ObjC NSError / JSON 诊断观察 (限次过滤噪音) ---- */

static id (*g_orig_err_init)(id, SEL, NSErrorDomain, NSInteger, NSDictionary *) = nil;
static __thread int g_in_err_hook = 0;
static volatile int g_err_log_cnt = 0;

static id
hwn_hook_err_init(id self, SEL cmd, NSErrorDomain domain, NSInteger code, NSDictionary *userInfo)
{
	id err = g_orig_err_init ? g_orig_err_init(self, cmd, domain, code, userInfo) : nil;
	if (!g_in_err_hook && err && domain) {
		g_in_err_hook = 1;
		/* 对 WeatherWidget 保留全部异常，仅过滤常规 ENOENT 文件噪音；对其余天气进程屏蔽预期缺失系统服务噪音 */
		const char *pname = getprogname();
		BOOL isWidget = (pname && strcmp(pname, "WeatherWidget") == 0);
		NSString *rawDesc = userInfo[NSLocalizedDescriptionKey] ?: userInfo[NSDebugDescriptionErrorKey] ?: @"";
		BOOL isKvsd = ([domain isEqualToString:NSCocoaErrorDomain] && code == 4099 &&
		    [[rawDesc description] containsString:@"com.apple.kvsd"]);
		BOOL skip = ([domain isEqualToString:NSCocoaErrorDomain] && (code == 4 || code == 260 || isKvsd)) ||
		            ([domain isEqualToString:NSPOSIXErrorDomain] && code == 2) ||
		            (!isWidget && [domain isEqualToString:@"AMSErrorDomain"] && (code == 7 || code == 12)) ||
		            ([domain isEqualToString:NSOSStatusErrorDomain] && (code == -10813 || code == -10814 || code == -10817));
		if (!skip) {
			int cnt = __atomic_fetch_add(&g_err_log_cnt, 1, __ATOMIC_RELAXED);
			if (cnt < 30) {
				NSString *ud = [rawDesc description];
				if (ud.length > 180) {
					ud = [ud substringToIndex:180];
				}
				hwn_log("hakios: weather: %s NSError[#%d] domain=%s code=%ld desc=%s\n",
				    pname ? pname : "?", cnt + 1, domain.UTF8String, (long)code, ud.UTF8String);
			}
		}
		g_in_err_hook = 0;
	}
	return err;
}

static void
hwn_install_objc_error_watch(void)
{
	Class errCls = objc_getClass("NSError");
	if (errCls) {
		Method m = class_getInstanceMethod(errCls, @selector(initWithDomain:code:userInfo:));
		if (m) {
			g_orig_err_init = (id (*)(id, SEL, NSErrorDomain, NSInteger, NSDictionary *))method_setImplementation(m, (IMP)hwn_hook_err_init);
		}
	}
}

void
hakios_weather_net_init(const char *progname)
{
	if (!hwn_is_weather_proc(progname)) {
		return;
	}
	/* 预先通过 dlsym 兜底取得 C/Swift 函数原地址（支持 Chained Fixups 指针匹配重绑定） */
	g_orig_nw_path_get_status = (int (*)(void *))dlsym(RTLD_DEFAULT, "nw_path_get_status");
	g_orig_sc_reach_flags = (Boolean (*)(SCNetworkReachabilityRef, SCNetworkReachabilityFlags *))dlsym(RTLD_DEFAULT, "SCNetworkReachabilityGetFlags");
	g_orig_os_log_impl = (void (*)(void *, os_log_t, os_log_type_t, const char *, uint8_t *, uint32_t))dlsym(RTLD_DEFAULT, "_os_log_impl");
	g_orig_cfpref_get_bool = (Boolean (*)(CFStringRef, CFStringRef, Boolean *))dlsym(RTLD_DEFAULT, "CFPreferencesGetAppBooleanValue");
	g_orig_cfpref_copy_app = (CFPropertyListRef (*)(CFStringRef, CFStringRef))dlsym(RTLD_DEFAULT, "CFPreferencesCopyAppValue");
	void *nwpath_sym = dlsym(RTLD_DEFAULT, "$s7Network6NWPathV6statusAC6StatusOvg");
	if (nwpath_sym && g_orig_nwpath_status == 0) {
		g_orig_nwpath_status = (uintptr_t)nwpath_sym;
	}
	const char *make_auth_sym_name =
	    "$s13WeatherDaemon23WDSAuthenticatorFactoryC17makeAuthenticator3for7version12isJWTEnabledAA0C4Type_pAA11WDSEndpointV_AA10WDSVersionOSbtF";
	void *ma_sym = dlsym(RTLD_DEFAULT, make_auth_sym_name);
	if (!ma_sym) {
		void *wdh = dlopen("/System/Library/PrivateFrameworks/WeatherDaemon.framework/WeatherDaemon", RTLD_LAZY | RTLD_NOLOAD);
		if (wdh) {
			ma_sym = dlsym(wdh, make_auth_sym_name);
		}
	}
	if (ma_sym) {
		g_orig_make_authenticator = (uintptr_t)ma_sym;
	}

	const hwn_rebind_t rebinds[] = {
		{ "_$s7Network6NWPathV6statusAC6StatusOvg", (void *)hwn_hook_nwpath_status, &g_orig_nwpath_status },
		{ "_nw_path_get_status", (void *)hwn_hook_nw_path_get_status, (uintptr_t *)&g_orig_nw_path_get_status },
		{ "_SCNetworkReachabilityGetFlags", (void *)hwn_hook_sc_reach_flags, (uintptr_t *)&g_orig_sc_reach_flags },
		{ "__os_log_impl", (void *)hwn_hook_os_log_impl, (uintptr_t *)&g_orig_os_log_impl },
		{ "_CFPreferencesGetAppBooleanValue", (void *)hwn_hook_cfpref_get_bool, (uintptr_t *)&g_orig_cfpref_get_bool },
		{ "_CFPreferencesCopyAppValue", (void *)hwn_hook_cfpref_copy_app, (uintptr_t *)&g_orig_cfpref_copy_app },
	};
	const hwn_ptr_rebind_t ptr_rebinds[] = {
		{ "makeAuthenticator", g_orig_make_authenticator, (void *)hwn_hook_make_authenticator },
		{ "NWPath.status", g_orig_nwpath_status, (void *)hwn_hook_nwpath_status },
		{ "nw_path_get_status", (uintptr_t)g_orig_nw_path_get_status, (void *)hwn_hook_nw_path_get_status },
		{ "SCNetworkReachabilityGetFlags", (uintptr_t)g_orig_sc_reach_flags, (void *)hwn_hook_sc_reach_flags },
	};

	uint32_t cnt = _dyld_image_count();
	for (uint32_t i = 0; i < cnt; i++) {
		const struct mach_header *mh = _dyld_get_image_header(i);
		const char *iname = _dyld_get_image_name(i);
		const char *base = iname ? strrchr(iname, '/') : NULL;
		const char *bname = base ? base + 1 : iname;
		intptr_t slide = _dyld_get_image_vmaddr_slide(i);
		hwn_rebind_image(mh, slide, bname, rebinds, sizeof(rebinds) / sizeof(rebinds[0]));
		hwn_rebind_got_by_ptr(mh, slide, bname, ptr_rebinds, sizeof(ptr_rebinds) / sizeof(ptr_rebinds[0]));
	}
	hwn_install_objc_error_watch();
	hwn_log("hakios: weather: net_hooks ready for %s (makeAuth=%#lx)\n",
	    progname, (unsigned long)g_orig_make_authenticator);
}
