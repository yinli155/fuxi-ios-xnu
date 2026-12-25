/*
 * inject_asver.m -> /redwood/lib/libhakios.asver.dylib (/redwood/u)
 *
 * R915-ASVER + R918-ASVER-BAGFIX:
 *   3-Layer iOS 16.5 (20F66) App Store MinimumOSVersion Bypass with Bag-OSVersion Preservation
 *   - Strictly scoped to 5 store/install processes (`AppStore`, `appstored`,
 *     `itunesstored`, `storekitd`, `installd`). All other processes exit immediately.
 *   - Layer 1 (`AppStore` / `storekitd` — JetEngine.framework):
 *       Swizzles `-[_TtC9JetEngine12JSHostObject isOSAtLeast:::]` + `osBuild` ONLY.
 *       NEVER touches global `NSProcessInfo` (protects UIKitCore/SwiftUI from iOS 17+ paths).
 *   - Layer 2 (`AppStore` / `appstored` / `itunesstored` / `storekitd`):
 *       Swizzles `+[AMSDevice productVersion]` / `+[AMSDevice buildVersion]`,
 *       `-[SSDevice _productVersion]` / `-[SSDevice productVersion]`, and
 *       `appstored`'s `-[Device productVersion]` (verified by `copyThinningHeadersForPlatform:`).
 *   - Layer 2B (R918-ASVER-BAGFIX — `AppStore` / `appstored` / `itunesstored` / `storekitd`):
 *       Swizzles `-[AMSBagURLQueryItemsBuilder initWithClientInfo:profile:profileVersion:operatingSystem:operatingSystemVersion:deviceClass:buildVariant:]`
 *       (20F66 exact ObjC encoding `@72@0:8@16@24@32@40@48@56@64`, ARC-safe raw `void *`
 *       pass-through preserving `+1 in / +1 out` init ABI) to restore `operatingSystemVersion`
 *       from spoofed `18.6` back to real `16.5` (read lazily via saved `g_orig_ams_productVersion`).
 *       This keeps Apple's `bag.itunes.apple.com/bag.xml` serving the iOS 16.5 JetPack JS bundle
 *       (`js-app-url`) and legacy `sign-sap-setup/legacy` while preserving `18.6 (22G86)` on
 *       all 3 MinimumOSVersion bypass layers.
 *   - Layer 3 (`installd` + defensive `appstored` MIBundle):
 *       Swizzles `-[MIBundle currentOSVersionForValidationWithError:]` and
 *       `-[MIBundle _isMinimumOSVersion:applicableToOSVersion:requiredOS:error:]`.
 *       NEVER hooks `MGCopyAnswer` in `installd` (avoids `lastBuildInfo` OTA rebuild trigger).
 *   - Zero PrivateFrameworks links (Foundation + libobjc only), zero interpose sections,
 *     zero manual CF retain-count probes, safe for headless daemons.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios_asver_r918.h"

static hakios_asver_role_t g_role = ASVER_ROLE_NONE;
static hakios_asver_cfg_t  g_cfg;
static pthread_mutex_t     g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t            g_armed_mask = 0u;
static bool                g_bag_fix_on = false;
static char                g_prog_name[64];
static volatile int32_t    g_bag_logged_once = 0;

static void asver_console_log(const char *msg);

static NSString *
asver_ns_ver(void)
{
	static NSString *s_ver = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		s_ver = [[NSString stringWithUTF8String:g_cfg.ver_str] copy];
	});
	return s_ver;
}

static NSString *
asver_ns_build(void)
{
	static NSString *s_bld = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		s_bld = [[NSString stringWithUTF8String:g_cfg.build_str] copy];
	});
	return s_bld;
}

/* ---- Layer 1: JetEngine _TtC9JetEngine12JSHostObject ---- */
static BOOL (*g_orig_js_isOSAtLeast)(id, SEL, id, id, id) = NULL;

static int32_t
asver_jsval_to_i32(id jsVal)
{
	if (!jsVal) {
		return 0;
	}
	SEL toInt32 = sel_registerName("toInt32");
	if ([jsVal respondsToSelector:toInt32]) {
		return ((int32_t (*)(id, SEL))objc_msgSend)(jsVal, toInt32);
	}
	if ([jsVal respondsToSelector:@selector(intValue)]) {
		return (int32_t)[jsVal intValue];
	}
	return 0;
}

static BOOL
hook_js_isOSAtLeast(id self, SEL _cmd, id jsMaj, id jsMin, id jsPat)
{
	(void)self;
	(void)_cmd;
	int32_t maj = asver_jsval_to_i32(jsMaj);
	int32_t min = asver_jsval_to_i32(jsMin);
	int32_t pat = asver_jsval_to_i32(jsPat);
	return hakios_asver_is_at_least(&g_cfg, maj, min, pat) ? YES : NO;
}

static id
hook_js_osBuild(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return asver_ns_build();
}

/* ---- Layer 2: AMSDevice / SSDevice / appstored Device ---- */
static id (*g_orig_ams_productVersion)(id, SEL) = NULL;

static NSString *
asver_real_ns_ver(void)
{
	static NSString *s_real = nil;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		id (*orig)(id, SEL) = __atomic_load_n(&g_orig_ams_productVersion, __ATOMIC_ACQUIRE);
		Class amsDev = objc_getClass("AMSDevice");
		NSString *got = nil;
		if (orig != NULL && amsDev != Nil) {
			id v = orig(amsDev, sel_registerName("productVersion"));
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0u) {
				got = [(NSString *)v copy];
			}
		}
		if (got == nil) {
			got = [[NSString stringWithUTF8String:HAKIOS_ASVER_REAL_OS_FALLBACK] copy];
		}
		s_real = got;
	});
	return s_real;
}

static id
hook_ams_productVersion(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return asver_ns_ver();
}

static id
hook_ams_buildVersion(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return asver_ns_build();
}

static id
hook_ss_productVersion(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return asver_ns_ver();
}

static id
hook_asd_device_productVersion(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return asver_ns_ver();
}

/* ---- Layer 2B (R918-ASVER-BAGFIX): AMSBagURLQueryItemsBuilder ---- */
/*
 * 20F66 AppleMediaServices exact ObjC encoding:
 *   `@72@0:8@16@24@32@40@48@56@64` (all 7 args are ObjC objects).
 * Pure `void *` ABI pass-through: keeps `-fobjc-arc` from inserting any retain/release
 * around an `init`-family method (`+1 in` self -> `+1 out` return) with 0 attribute warnings.
 */
typedef void *(*asver_bag_qb_init_fn_t)(
    void *, SEL, void *, void *, void *, void *, void *, void *, void *);
static asver_bag_qb_init_fn_t g_orig_bag_qb_init = NULL;

static void *
hook_bag_qb_init(void *self_p, SEL _cmd,
    void *clientInfo_p, void *profile_p, void *profileVersion_p,
    void *operatingSystem_p, void *operatingSystemVersion_p,
    void *deviceClass_p, void *buildVariant_p)
{
	asver_bag_qb_init_fn_t orig = __atomic_load_n(&g_orig_bag_qb_init, __ATOMIC_ACQUIRE);
	void *useOsVer_p = operatingSystemVersion_p;
	if (g_bag_fix_on && operatingSystemVersion_p != NULL) {
		id osVerObj = (__bridge id)operatingSystemVersion_p;
		if ([osVerObj isKindOfClass:[NSString class]]) {
			NSString *realVer = asver_real_ns_ver();
			const char *in_c = [(NSString *)osVerObj UTF8String];
			const char *real_c = realVer != nil ? [realVer UTF8String] : NULL;
			if (hakios_asver_should_restore_bag_osver(in_c, g_cfg.ver_str, real_c)) {
				/* `realVer` is a dispatch_once-retained permanent static NSString copy. */
				useOsVer_p = (__bridge void *)realVer;
				if (__atomic_exchange_n(&g_bag_logged_once, 1, __ATOMIC_ACQ_REL) == 0) {
					id profObj = profile_p != NULL ? (__bridge id)profile_p : nil;
					const char *prof_c = [profObj isKindOfClass:[NSString class]]
					    ? [(NSString *)profObj UTF8String] : "?";
					if (prof_c == NULL || prof_c[0] == '\0') {
						prof_c = "?";
					}
					char msg[256];
					int n = snprintf(msg, sizeof(msg),
					    "hakios: %s: r918-asver bag-osver preserved %s -> %s (profile=%.48s)\n",
					    g_prog_name[0] ? g_prog_name : "?", in_c, real_c, prof_c);
					if (n > 0) {
						asver_console_log(msg);
					}
				}
			}
		}
	}
	if (orig == NULL) {
		return self_p;
	}
	return orig(self_p, _cmd, clientInfo_p, profile_p, profileVersion_p,
	    operatingSystem_p, useOsVer_p, deviceClass_p, buildVariant_p);
}

/* ---- Layer 3: InstalledContentLibrary MIBundle (installd + defensive appstored) ---- */
static id (*g_orig_mi_curOS)(id, SEL, NSError *__autoreleasing *) = NULL;

static id
hook_mi_currentOSVersion(id self, SEL _cmd, NSError *__autoreleasing *outErr)
{
	(void)self;
	(void)_cmd;
	if (outErr != NULL) {
		*outErr = nil;
	}
	return asver_ns_ver();
}

/* 20F66 InstalledContentLibrary encoding: 'B48@0:8@16@24Q32^@40' (requiredOS is NSUInteger / uint64_t). */
static BOOL (*g_orig_mi_isMinOS)(id, SEL, id, id, NSUInteger, NSError *__autoreleasing *) = NULL;

static BOOL
hook_mi_isMinOS(id self, SEL _cmd, id minOS, id osVer, NSUInteger reqOS, NSError *__autoreleasing *outErr)
{
	BOOL (*orig)(id, SEL, id, id, NSUInteger, NSError *__autoreleasing *) =
	    __atomic_load_n(&g_orig_mi_isMinOS, __ATOMIC_ACQUIRE);
	BOOL ok = orig ? orig(self, _cmd, minOS, osVer, reqOS, outErr) : YES;
	if (!ok && g_cfg.wildcard && minOS != nil) {
		if (outErr != NULL && *outErr != nil &&
		    [[*outErr domain] isEqualToString:@"MIInstallerErrorDomain"] &&
		    [*outErr code] == 9) {
			*outErr = nil;
			return YES;
		}
	}
	return ok;
}

static bool
asver_swizzle_method(Class cls, SEL sel, IMP repl, IMP *origOut, bool isClassMethod)
{
	if (!cls || !sel || !repl) {
		return false;
	}
	Method m = isClassMethod ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
	if (!m) {
		return false;
	}
	IMP cur = method_getImplementation(m);
	if (!cur || cur == repl) {
		return cur == repl;
	}
	/* Publish original IMP before swapping implementation to prevent concurrent NULL reads. */
	if (origOut != NULL && __atomic_load_n(origOut, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(origOut, cur, __ATOMIC_RELEASE);
	}
	(void)method_setImplementation(m, repl);
	return true;
}

static void
asver_console_log(const char *msg)
{
	if (!msg || msg[0] == '\0') {
		return;
	}
	size_t len = strlen(msg);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t nw = write(fd, msg, len);
		(void)nw;
		close(fd);
		return;
	}
	fputs(msg, stderr);
	fflush(stderr);
}

static void
asver_arm_hooks_locked(void)
{
	/* Layer 1: AppStore & storekitd (JetEngine JSHostObject) */
	if ((g_role == ASVER_ROLE_APPSTORE || g_role == ASVER_ROLE_STORE_DAEMON) &&
	    !(g_armed_mask & 1u)) {
		Class jsHost = objc_getClass("_TtC9JetEngine12JSHostObject");
		if (jsHost) {
			bool a = asver_swizzle_method(jsHost, sel_registerName("isOSAtLeast:::"),
			    (IMP)hook_js_isOSAtLeast, (IMP *)&g_orig_js_isOSAtLeast, false);
			bool b = asver_swizzle_method(jsHost, sel_registerName("osBuild"),
			    (IMP)hook_js_osBuild, NULL, false);
			if (a && b) {
				g_armed_mask |= 1u;
			}
		}
	}

	/* Layer 2 + Layer 2B: AppStore + appstored + itunesstored + storekitd */
	if (g_role == ASVER_ROLE_APPSTORE || g_role == ASVER_ROLE_STORE_DAEMON) {
		if (!(g_armed_mask & 2u)) {
			Class amsDev = objc_getClass("AMSDevice");
			if (amsDev) {
				bool a = asver_swizzle_method(amsDev, sel_registerName("productVersion"),
				    (IMP)hook_ams_productVersion, (IMP *)&g_orig_ams_productVersion, true);
				bool b = asver_swizzle_method(amsDev, sel_registerName("buildVersion"),
				    (IMP)hook_ams_buildVersion, NULL, true);
				if (a && b) {
					g_armed_mask |= 2u;
				}
			}
		}
		if (g_bag_fix_on && !(g_armed_mask & 32u)) {
			Class bagQb = objc_getClass("AMSBagURLQueryItemsBuilder");
			if (bagQb) {
				SEL qbSel = sel_registerName(
				    "initWithClientInfo:profile:profileVersion:"
				    "operatingSystem:operatingSystemVersion:deviceClass:buildVariant:");
				if (asver_swizzle_method(bagQb, qbSel,
				    (IMP)hook_bag_qb_init, (IMP *)&g_orig_bag_qb_init, false)) {
					g_armed_mask |= 32u;
				}
			}
		}
		if (!(g_armed_mask & 4u)) {
			Class ssDev = objc_getClass("SSDevice");
			if (ssDev) {
				bool a = asver_swizzle_method(ssDev, sel_registerName("_productVersion"),
				    (IMP)hook_ss_productVersion, NULL, false);
				bool b = asver_swizzle_method(ssDev, sel_registerName("productVersion"),
				    (IMP)hook_ss_productVersion, NULL, false);
				if (a || b) {
					g_armed_mask |= 4u;
				}
			}
		}
		if (g_role == ASVER_ROLE_STORE_DAEMON && !(g_armed_mask & 8u)) {
			Class asdDev = objc_getClass("Device");
			if (asdDev &&
			    class_getInstanceMethod(asdDev, sel_registerName("copyThinningHeadersForPlatform:")) != NULL) {
				if (asver_swizzle_method(asdDev, sel_registerName("productVersion"),
				    (IMP)hook_asd_device_productVersion, NULL, false)) {
					g_armed_mask |= 8u;
				}
			}
		}
	}

	/* Layer 3: installd (plus defensive appstored MIBundle check if invoked) */
	if ((g_role == ASVER_ROLE_INSTALLD || g_role == ASVER_ROLE_STORE_DAEMON) &&
	    !(g_armed_mask & 16u)) {
		Class miBundle = objc_getClass("MIBundle");
		if (miBundle) {
			bool a = asver_swizzle_method(miBundle, sel_registerName("currentOSVersionForValidationWithError:"),
			    (IMP)hook_mi_currentOSVersion, (IMP *)&g_orig_mi_curOS, false);
			(void)asver_swizzle_method(miBundle,
			    sel_registerName("_isMinimumOSVersion:applicableToOSVersion:requiredOS:error:"),
			    (IMP)hook_mi_isMinOS, (IMP *)&g_orig_mi_isMinOS, false);
			if (a) {
				g_armed_mask |= 16u;
			}
		}
	}
}

static void
asver_on_dyld_add_image(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (g_role == ASVER_ROLE_NONE) {
		return;
	}
	pthread_mutex_lock(&g_hook_lock);
	asver_arm_hooks_locked();
	pthread_mutex_unlock(&g_hook_lock);
}

__attribute__((constructor))
static void
hakios_asver_init(void)
{
	if (hakios_asver_is_disabled_env(getenv(HAKIOS_ASVER_ENV_DISABLE)) ||
	    access(HAKIOS_ASVER_DISABLE_PATH, F_OK) == 0) {
		return;
	}
	const char *prog = getprogname();
	hakios_asver_role_t role = hakios_asver_proc_role(prog);
	if (role == ASVER_ROLE_NONE) {
		return;
	}

	hakios_asver_copy_str(g_prog_name, sizeof(g_prog_name), prog);

	char filebuf[64];
	memset(filebuf, 0, sizeof(filebuf));
	const char *raw = getenv(HAKIOS_ASVER_ENV_VER);
	if (raw == NULL || raw[0] == '\0') {
		FILE *fp = fopen(HAKIOS_ASVER_CONF_PATH, "r");
		if (fp != NULL) {
			if (fgets(filebuf, (int)sizeof(filebuf), fp) != NULL) {
				raw = filebuf;
			}
			fclose(fp);
		}
	}
	hakios_asver_parse_cfg(raw, getenv(HAKIOS_ASVER_ENV_BUILD), &g_cfg);
	g_bag_fix_on = hakios_asver_bag_fix_enabled(role, getenv(HAKIOS_ASVER_ENV_BAG_KEEP_SPOOF));
	g_role = role;

	pthread_mutex_lock(&g_hook_lock);
	asver_arm_hooks_locked();
	uint32_t mask_now = g_armed_mask;
	pthread_mutex_unlock(&g_hook_lock);
	_dyld_register_func_for_add_image(asver_on_dyld_add_image);

	char logbuf[256];
	int n = snprintf(logbuf, sizeof(logbuf),
	    "hakios: %s: r915-asver armed role=%d target=%s(%s) wildcard=%d mask=0x%x bag_fix=%d\n",
	    prog, (int)g_role, g_cfg.ver_str, g_cfg.build_str, (int)g_cfg.wildcard,
	    mask_now, (mask_now & 32u) ? 1 : 0);
	if (n > 0) {
		asver_console_log(logbuf);
	}
}
