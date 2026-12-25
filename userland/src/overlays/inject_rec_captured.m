// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * inject_rec_captured_r957.m — R957-REC-CAPTURED replayd publisher + App UIScreen.isCaptured bridge
 *
 * Linked into libhakios.app.dylib:
 *   1) Inside replayd: hakios_r957_rec_publish_captured(bool) writes 0/1 to
 *      Darwin notification "com.hakios.replayd.captured" via notify_set_state +
 *      notify_post strictly on state transitions; hakios_r957_rec_reset_stale_captured()
 *      clears any stale 1 left behind by a prior replayd crash.
 *   2) Inside UI apps (skipping replayd and non-UI daemons): hooks -[UIScreen isCaptured]
 *      via ObjC runtime method_setImplementation (zero dyld interposition, zero private frameworks),
 *      reads initial notify_get_state (handles mid-recording app launches), and subscribes
 *      via notify_register_dispatch on dispatch_get_main_queue() (0 polling, 0 dark wakeups)
 *      to emit KVO "captured" + UIScreenCapturedDidChangeNotification on [UIScreen mainScreen].
 *
 * Escape hatch: HAKIOS_R957_NO_REC_CAPTURED=1 disables both publishing and hooking.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios_r957_rec_captured.h"

static void
r957_rec_log(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if ((size_t)n >= sizeof(buf)) {
		n = (int)(sizeof(buf) - 1u);
	}
	(void)write(STDERR_FILENO, buf, (size_t)n);
}

/* ==================== Publisher side (called from replayd) ==================== */

static pthread_mutex_t g_r957_rec_pub_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_r957_rec_pub_tok = NOTIFY_TOKEN_INVALID;
static uint32_t g_r957_rec_pub_state = 0u;

static bool
r957_rec_pub_ensure_token_locked(void)
{
	if (g_r957_rec_pub_tok != NOTIFY_TOKEN_INVALID) {
		return true;
	}
	int tok = NOTIFY_TOKEN_INVALID;
	uint32_t rc = notify_register_check(HAKIOS_R957_REC_CAPTURED_NOTIFY_NAME, &tok);
	if (rc != NOTIFY_STATUS_OK || tok == NOTIFY_TOKEN_INVALID) {
		return false;
	}
	g_r957_rec_pub_tok = tok;
	return true;
}

__attribute__((visibility("hidden")))
void
hakios_r957_rec_reset_stale_captured(void)
{
	if (!hakios_r957_rec_captured_enabled(getenv(HAKIOS_R957_NO_REC_CAPTURED_ENV))) {
		return;
	}
	pthread_mutex_lock(&g_r957_rec_pub_lock);
	if (r957_rec_pub_ensure_token_locked()) {
		uint64_t raw = 0ULL;
		if (notify_get_state(g_r957_rec_pub_tok, &raw) == NOTIFY_STATUS_OK && raw != 0ULL) {
			(void)notify_set_state(g_r957_rec_pub_tok, 0ULL);
			(void)notify_post(HAKIOS_R957_REC_CAPTURED_NOTIFY_NAME);
			r957_rec_log("hakios: r957-rec-captured: replayd cleared stale captured=1 -> 0\n");
		}
		g_r957_rec_pub_state = 0u;
	}
	pthread_mutex_unlock(&g_r957_rec_pub_lock);
}

__attribute__((visibility("hidden")))
void
hakios_r957_rec_publish_captured(bool captured)
{
	if (!hakios_r957_rec_captured_enabled(getenv(HAKIOS_R957_NO_REC_CAPTURED_ENV))) {
		return;
	}
	pthread_mutex_lock(&g_r957_rec_pub_lock);
	uint32_t next = 0u;
	if (hakios_r957_rec_state_transition(g_r957_rec_pub_state, captured, &next)) {
		if (r957_rec_pub_ensure_token_locked()) {
			(void)notify_set_state(g_r957_rec_pub_tok, (uint64_t)next);
			(void)notify_post(HAKIOS_R957_REC_CAPTURED_NOTIFY_NAME);
			g_r957_rec_pub_state = next;
			r957_rec_log("hakios: r957-rec-captured: replayd publish captured=%u\n", next);
		}
	}
	pthread_mutex_unlock(&g_r957_rec_pub_lock);
}

/* ==================== Consumer side (UI apps via libhakios.app.dylib) ==================== */

static bool g_r957_rec_app_enabled = false;
static volatile int g_r957_rec_app_armed = 0;
static volatile uint32_t g_r957_rec_bridge_state = 0u;
static int g_r957_rec_sub_tok = NOTIFY_TOKEN_INVALID;
static BOOL (*g_r957_orig_uiscreen_is_captured)(id, SEL) = NULL;

static BOOL
hakios_r957_app_uiscreen_is_captured(id self, SEL _cmd)
{
	BOOL orig = g_r957_orig_uiscreen_is_captured
	    ? g_r957_orig_uiscreen_is_captured(self, _cmd)
	    : NO;
	uint32_t st = __atomic_load_n(&g_r957_rec_bridge_state, __ATOMIC_ACQUIRE);
	return hakios_r957_rec_effective_is_captured(orig != NO, st, g_r957_rec_app_enabled)
	    ? YES
	    : NO;
}

static UIScreen *
hakios_r957_app_safe_main_screen(void)
{
	/* Never trigger lazy UIScreen creation before UIApplication exists. */
	Class appCls = objc_getClass("UIApplication");
	if (appCls == Nil) {
		return nil;
	}
	SEL sharedSel = sel_registerName("sharedApplication");
	if (!class_getClassMethod(appCls, sharedSel)) {
		return nil;
	}
	id app = ((id (*)(Class, SEL))objc_msgSend)(appCls, sharedSel);
	if (app == nil) {
		return nil;
	}
	Class scrCls = objc_getClass("UIScreen");
	if (scrCls == Nil) {
		return nil;
	}
	SEL mainSel = sel_registerName("mainScreen");
	if (!class_getClassMethod(scrCls, mainSel)) {
		return nil;
	}
	return ((UIScreen *(*)(Class, SEL))objc_msgSend)(scrCls, mainSel);
}

static void
hakios_r957_rec_arm_uiscreen(void)
{
	if (!g_r957_rec_app_enabled) {
		return;
	}
	if (__atomic_load_n(&g_r957_rec_app_armed, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	Class scrCls = objc_getClass("UIScreen");
	if (scrCls == Nil) {
		return;
	}
	Method m = class_getInstanceMethod(scrCls, sel_registerName("isCaptured"));
	if (m == NULL) {
		return;
	}
	if (__atomic_exchange_n(&g_r957_rec_app_armed, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}

	g_r957_orig_uiscreen_is_captured =
	    (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)hakios_r957_app_uiscreen_is_captured);

	int tok = NOTIFY_TOKEN_INVALID;
	uint32_t rc = notify_register_dispatch(
	    HAKIOS_R957_REC_CAPTURED_NOTIFY_NAME,
	    &tok,
	    dispatch_get_main_queue(),
	    ^(int t) {
		    uint64_t raw = 0ULL;
		    if (notify_get_state(t, &raw) != NOTIFY_STATUS_OK) {
			    return;
		    }
		    uint32_t prev = __atomic_load_n(&g_r957_rec_bridge_state, __ATOMIC_ACQUIRE);
		    uint32_t next = 0u;
		    if (!hakios_r957_rec_state_transition(prev, raw != 0ULL, &next)) {
			    return;
		    }
		    UIScreen *scr = hakios_r957_app_safe_main_screen();
		    if (scr != nil) {
			    [scr willChangeValueForKey:@"captured"];
			    __atomic_store_n(&g_r957_rec_bridge_state, next, __ATOMIC_RELEASE);
			    [scr didChangeValueForKey:@"captured"];
			    [[NSNotificationCenter defaultCenter]
			        postNotificationName:UIScreenCapturedDidChangeNotification
			                      object:scr];
		    } else {
			    __atomic_store_n(&g_r957_rec_bridge_state, next, __ATOMIC_RELEASE);
		    }
	    });

	uint32_t init_st = 0u;
	if (rc == NOTIFY_STATUS_OK && tok != NOTIFY_TOKEN_INVALID) {
		g_r957_rec_sub_tok = tok;
		uint64_t raw = 0ULL;
		if (notify_get_state(tok, &raw) == NOTIFY_STATUS_OK) {
			init_st = hakios_r957_rec_decode_notify_state(raw);
			__atomic_store_n(&g_r957_rec_bridge_state, init_st, __ATOMIC_RELEASE);
		}
	}
	const char *prog = getprogname();
	r957_rec_log("hakios: r957-rec-captured: app(%s) UIScreen.isCaptured hook armed (init=%u rc=%u)\n",
	    prog ? prog : "?", init_st, rc);
}

static void
hakios_r957_rec_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (__atomic_load_n(&g_r957_rec_app_armed, __ATOMIC_ACQUIRE) == 0) {
		hakios_r957_rec_arm_uiscreen();
	}
}

__attribute__((constructor))
static void
hakios_r957_rec_captured_ctor(void)
{
	if (!hakios_r957_rec_captured_enabled(getenv(HAKIOS_R957_NO_REC_CAPTURED_ENV))) {
		return;
	}
	const char *prog = getprogname();
	if (!hakios_r957_rec_should_hook_process(prog)) {
		return;
	}
	g_r957_rec_app_enabled = true;
	hakios_r957_rec_arm_uiscreen();
	if (__atomic_load_n(&g_r957_rec_app_armed, __ATOMIC_ACQUIRE) == 0) {
		_dyld_register_func_for_add_image(hakios_r957_rec_image_added);
	}
}
