/*
 * libhakios.sb.dylib: code of ours inside SpringBoard (see inject.c for how it gets there).
 *
 *   - The phone is "activated". SpringBoard asks mobileactivationd, which is not running (and
 *     could not talk to Apple anyway); without an answer it treats the device as bricked and
 *     shows the first-boot setup ("hello") instead of the lock screen.
 *   - The setup assistant is never needed, whatever the reason: nobody is going to go through
 *     it here.
 *   - SpringBoard starts a few seconds late where the kernel's boot-args say so (sb_delay=N;
 *     "xl run" does for the phone). /private/var is empty at every boot, so the applications
 *     are registered anew each time, one after another; one that is registered after
 *     SpringBoard has laid out the home screen ends up on a later page, and which one that is
 *     differs from boot to boot. On the phone that happens; under QEMU, where everything takes
 *     five times as long, it does not -- and there the delay is harmful: for a reason not yet
 *     found the window server then never takes our touch screen service for its own.
 *     (A wrapper program in the launchd job would be the obvious way to wait; launchd panics
 *     the system when a system job runs anything that is not Apple's.)
 *   - The picture SpringBoard keeps of an application that leaves the screen (for the application
 *     switcher and the next launch) is saved as JPEG or PNG, not as an ASTC texture: see
 *     snapshot_output_format().
 *   - Where CoreAnimation draws with its software renderer (QEMU; the phone without gpu=1) the
 *     "vibrant" views draw their content as it is: see plain_vibrancy().
 *   - A press of the side button that is long over is not taken for a long press (Siri) because
 *     SpringBoard was busy waking the display: see lock_long_press().
 *   - A long press on the lock screen's wallpaper does not open the poster switcher, which the
 *     window server here shows as a black screen: see poster_switcher_allowed().
 *   - Darwin notifications as a remote control, for scripts (rwtouch notify NAME):
 *       com.hakios.unlock      what the lock screen does after "swipe up to open"
 *       com.hakios.layers      write down the layers SpringBoard has on the screen: see layers()
 *       com.hakios.switcher    open the switcher of running applications: see switcher()
 *       com.hakios.fuxi.open-settings    open Settings during a fuxi scroll trace
 *     In any other program given this library (INJECT in build.sh) only the last of them is
 *     answered, with that program's layers.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOSurface/IOSurfaceRef.h>
#include <time.h>
#include <IOKit/IOKitLib.h>
#include <Block.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "hakios_frame_pacing.h"

/* where what is said goes: the standard error, which is the console's for SpringBoard (an application's is nowhere) */
static int say_fd = 2;

static void
say(const char *format, ...)
{
	char line[1280];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_fd, line, (size_t)n);
}

/*
 * Boot-arg touch_lat=1: a line for every turn of SpringBoard's main run loop -- when it woke up (a
 * touch, a timer, the display link ...), when CoreAnimation's commit of what that turn changed
 * began and when it was done (our observers just before and after its own, of order 2000000), in
 * microseconds of mach_absolute_time, as the other "tl:" lines (tools/latency.py, tools/frames.py):
 *   tl: a WOKE COMMIT DONE
 * (a commit with nothing in it takes some microseconds; one that sends changes, a good deal more)
 */
#include "az_boot_profile.h"

#define CA_COMMIT_ORDER 2000000
static uint64_t main_woke, commit_began;
static volatile uint64_t turn_began;    /* mach_absolute_time at the start of the turn; 0 between turns (stall_watch()) */
static uintptr_t main_stack_top, main_stack_bottom;
static mach_timebase_info_data_t timebase;

static uint64_t
now_us(void)
{
	return mach_absolute_time() * timebase.numer / timebase.denom / 1000;
}

static void
main_loop_turn(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		main_woke = now_us();
		turn_began = mach_absolute_time();
	} else if (activity == kCFRunLoopBeforeWaiting && info == NULL) {
		commit_began = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && main_woke != 0) {
		say("tl: a %llu %llu %llu\n", main_woke, commit_began, now_us());
		main_woke = 0;
		turn_began = 0;
	}
}

/*
 * What SpringBoard's main thread is doing when a turn of its run loop takes long (with touch_lat=1): turns of 100 to 300 ms come
 * 40 to 100 ms after a finger comes down, before their commit, and that is what jerks at the start of a swipe. A thread looks every
 * 10 ms; at 25 ms into a turn, and every 50 ms after, it stops the main thread for the moment of walking its frame pointers.
 * "tl: t MS frame frame ...": an image's name and offset, its symbol if it exports one. mach_msg at the top is a wait for a service.
 */
static void
stall_say(thread_t thread, uint64_t ms)
{
	arm_thread_state64_t state;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	uintptr_t pcs[12];
	unsigned depth = 0;
	char line[1024];
	int at;

	if (thread_suspend(thread) != KERN_SUCCESS) {
		return;
	}
	if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
		uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(state), fp = (uintptr_t)arm_thread_state64_get_fp(state);
		pcs[depth++] = pc;
		while (depth < sizeof(pcs) / sizeof(pcs[0]) && fp >= main_stack_bottom && fp + 16 <= main_stack_top && (fp & 15) == 0) {
			uintptr_t next = ((uintptr_t *)fp)[0], lr = ((uintptr_t *)fp)[1];

			if (lr == 0) {
				break;
			}
			pcs[depth++] = lr;
			if (next <= fp) {
				break;
			}
			fp = next;
		}
	}
	thread_resume(thread);
	at = snprintf(line, sizeof(line), "tl: t %llu", ms);
	for (unsigned i = 0; i < depth && at < (int)sizeof(line) - 96; i++) {
		Dl_info info;

		if (dladdr((void *)pcs[i], &info) != 0 && info.dli_fname != NULL) {
			const char *image = strrchr(info.dli_fname, '/');

			at += info.dli_sname != NULL && pcs[i] - (uintptr_t)info.dli_saddr < 0x4000 ?
			    snprintf(line + at, sizeof(line) - at, " %s", info.dli_sname) :
			    snprintf(line + at, sizeof(line) - at, " %s+%#lx", image != NULL ? image + 1 : info.dli_fname, pcs[i] - (uintptr_t)info.dli_fbase);
		} else {
			at += snprintf(line + at, sizeof(line) - at, " %#lx", pcs[i]);
		}
	}
	say("%s\n", line);
}

static void *
stall_watch(void *argument)
{
	thread_t main_thread = (thread_t)(uintptr_t)argument;
	uint64_t said_turn = 0, next_ms = 25;

	for (;;) {
		uint64_t began = turn_began;

		usleep(10000);
		if (began == 0 || began != turn_began) {
			continue;
		}
		uint64_t ms = (mach_absolute_time() - began) * timebase.numer / timebase.denom / 1000000;

		if (began != said_turn) {
			said_turn = began;
			next_ms = 25;
		}
		if (ms >= next_ms && ms < 2000) {
			stall_say(main_thread, ms);
			next_ms = ms + 50;
		}
	}
	return NULL;
}

static void
watch_main_loop(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *arg;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (arg = strstr(args, "touch_lat=1")) == NULL ||
	    (arg != args && arg[-1] != ' ')) {
		return;
	}
	mach_timebase_info(&timebase);
	{
		pthread_t watcher;

		main_stack_top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
		main_stack_bottom = main_stack_top - pthread_get_stacksize_np(pthread_self());
		if (pthread_create(&watcher, NULL, stall_watch, (void *)(uintptr_t)mach_thread_self()) == 0) {
			pthread_detach(watcher);
		}
	}
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, CA_COMMIT_ORDER - 1,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	{
		CFRunLoopObserverContext after = { .info = (void *)1 };

		CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
		    CA_COMMIT_ORDER + 1, main_loop_turn, &after), kCFRunLoopCommonModes);
	}
}

/* ---- methods of SpringBoard's classes, replaced --------------------------------------------------- */

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

#include "az_sb_startup_spans.h"
#include "az_sb_audio_warmup.h"
#include "az_sb_registration_cookie.h"
#include "az_sb_display_startup.h"
#include "az_sb_settings_preview.h"

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the unslid address `expected` (Darwin userland 16.5, 20F66: what a replacement does depends on what the
 * original did). Returns the original.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static IMP
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != expected + slide) {
		say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    original ? (uintptr_t)original - slide : 0, expected);
		return NULL;
	}
	method_setImplementation(method, replacement);
	return original;
}

static IMP
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement);
}

/* In 20F66 the last optional step of XBApplicationController's initializer
 * creates the snapshot purge handler and checks in synchronously with deleted.
 * No UI state is initialized by that method. The callbacks use the handler
 * only after registration. Keep that whole operation, including Apple's error
 * handling, on one worker after the initializer has returned to the main loop. */
static void (*native_snapshot_registration)(id, SEL);
static dispatch_queue_t snapshot_registration_queue;
static int first_snapshot_registration;

static void
register_snapshot_service(void *context)
{
	id controller = (id)context;
	az_boot_mark("snapshot_register_begin");
	native_snapshot_registration(controller, sel_registerName("_configureCacheDelete"));
	az_boot_mark("snapshot_register_returned");
	((void (*)(id, SEL))objc_msgSend)(controller, sel_registerName("release"));
}

static void
enqueue_snapshot_registration(void *context)
{
	dispatch_async_f(snapshot_registration_queue, context, register_snapshot_service);
}

static void
configure_boot_snapshot_service(id self, SEL selector)
{
	/* Limit the behavior change to the first check-in from the known initializer.
	 * All other callers retain the original synchronous contract. */
	if (!pthread_main_np() ||
	    (uintptr_t)__builtin_return_address(0) != 0x1f1c97ba4UL + slide ||
	    __atomic_exchange_n(&first_snapshot_registration, 1, __ATOMIC_RELAXED)) {
		native_snapshot_registration(self, selector);
		return;
	}
	id controller = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
	az_boot_mark("snapshot_register_deferred");
	dispatch_async_f(dispatch_get_main_queue(), controller, enqueue_snapshot_registration);
}

static void
schedule_boot_snapshot_registration(void)
{
	Class cls = objc_getClass("XBApplicationController");
	SEL selector = sel_registerName("_configureCacheDelete");
	Method method = cls ? class_getInstanceMethod(cls, selector) : NULL;
	IMP impl = method ? method_getImplementation(method) : NULL;
	char ret[8] = {0};
	if (impl == NULL || (uintptr_t)impl != 0x1f1c97c70UL + slide ||
	    method_getNumberOfArguments(method) != 2)
		return;
	method_getReturnType(method, ret, sizeof(ret));
	if (strcmp(ret, "v") != 0)
		return;
	snapshot_registration_queue = dispatch_queue_create("com.hakios.snapshot-checkin", DISPATCH_QUEUE_SERIAL);
	if (snapshot_registration_queue == NULL)
		return;
	native_snapshot_registration = (void (*)(id, SEL))impl;
	method_setImplementation(method, (IMP)configure_boot_snapshot_service);
	az_boot_mark("snapshot_register_armed");
}


/*
 * -[SBLockdownManager _setupActivationState] asks MobileActivation and keeps the answer in the
 * int at +8: 2 = activated, 1 = not, 3 = unknown; it stays 0 when there is no answer.
 */
#define LOCKDOWN_STATE(manager)         (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED              2

static void
setup_activation_state(id self, __unused SEL selector)
{
	LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
}

/* -[SBSetupManager _setSetupRequiredReason:]: 0 = no need for the setup assistant */
static void (*original_set_setup_required_reason)(id self, SEL selector, long reason);

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("hakios: SpringBoard wants the setup assistant (reason %ld); not here\n", reason);
	}
	original_set_setup_required_reason(self, selector, 0);
}

/*
 * +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] chooses the file format of the picture
 * SpringBoard takes of an application that leaves the screen: 0 = PNG, 1 and 2 = ATX (an ASTC texture),
 * 3 = JPEG. A device with a wide colour display that can decode ASTC gets ATX, and Darwin compresses it on
 * the processor: fast with the vector code of Apple's cores, but here it takes one core more than ten
 * seconds per picture (under QEMU; seconds on the phone) -- and all that time the application waits for
 * the answer, until the watchdog for scene updates (10 s, there is no setting to scale it) kills it:
 * no application survived going to the background. JPEG takes a fraction of a second; it has no
 * transparency, so a picture that needs it becomes a PNG (which is what Darwin itself does on a device
 * without ASTC).
 */
#define SNAPSHOT_FORMAT_PNG             0
#define SNAPSHOT_FORMAT_JPEG            3

static long
snapshot_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaque) != NULL &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return SNAPSHOT_FORMAT_JPEG;
	}
	return SNAPSHOT_FORMAT_PNG;
}

/* ---- battery state from redwood's Qualcomm charger stack ----------------------------------------- */

/*
 * Darwin reads battery level through UIDevice.batteryLevel and UIDevice.batteryState; SpringBoard's
 * status bar reads it the same way via SBBatteryController. Where the battery has no power source
 * of its own in the kernel (battery=1, the loader's way through Qualcomm's UEFI charger protocols),
 * we hook the UIDevice accessors to return what XNU publishes as kern.hakios.battery_soc (0..100)
 * and kern.hakios.battery_charging.
 * When the sysctl is missing (battery=1 not in boot-args, or the driver never started) we hand
 * back the value the real implementation computed; the status bar then shows whatever Darwin last
 * knew, which is better than crashing.
 * With adsp=1 the battery is a power source (the service HakiosBattery, an IOPMPowerSource:
 * drivers/power/hakios.battery.cpp), which powerd reads like an iPhone's own, and from it Darwin knows
 * everything by itself; once that service is there, the hooks hand everything to Darwin's own code.
 */
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_shows_percentage)(id self, SEL sel);
static void   (*original_battery_view_set_shows_percentage)(id self, SEL sel, BOOL shows);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static double (*original_battery_view_charge_percent)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	sysctlbyname(name, &value, &size, NULL, 0);
	return value;
}

/* Is the battery a power source that Darwin reads by itself (see above)? Once it is, it stays one. */
static bool
battery_power_source(void)
{
	static bool found;
	io_service_t service;

	if (!found && (service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosBattery"))) != 0) {
		IOObjectRelease(service);
		found = true;
	}
	return found;
}

/* ---- the cellular items of the status bar, from the kernel's modem ------------------------------ */

/*
 * SpringBoard's SBStatusBarStateAggregator fills the raw status bar data from CoreTelephony, which
 * has no baseband here. Its item updaters take the data and a getter and setter for the field
 * (Darwin userland 16.5: -[SBStatusBarStateAggregator _updateSignalStrengthItem:withData:SIMInfo:barsGetter:
 * barsSetter:], and the like for the service string): the signal one is replaced so that, when the
 * kernel's modem is registered (sysctl kern.hakios.cellular_registered, _bars: hakios.mpss.c),
 * the bars are set and the item switched on (-[... _setItem:enabled:]). The aggregator's whole
 * method list is said once in the log, for the posting to be found; and the signal item is asked
 * to update itself every few seconds while the kernel's state changes.
 */
static void (*original_update_signal_item)(id self, SEL sel, long item, void *data, id sim, void *getter, void *setter);
static void (*original_update_data_network_item)(id self, SEL sel, long item, void *data, BOOL primary, void *getter, void *setter);
static void (*original_set_active_bars)(id self, SEL sel, long bars);
static id cellular_aggregator;
static int cellular_last_bars = -2, cellular_said;

/* The getters and setters are blocks (their type is "@?"): called through the block's own invoke pointer, with the block first. */
struct block_layout {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
};
#define BLOCK_CALL(block, type, ...) ((type)((struct block_layout *)(block))->invoke)((block), __VA_ARGS__)

static int
cellular_effective_bars(int up, int registered, int bars, int dbm)
{
	static int last_dbm;
	static time_t last_dbm_at;
	time_t now = time(NULL);
	int shown;

	if (dbm < 0) {
		last_dbm = dbm;
		last_dbm_at = now;
	} else if (last_dbm < 0 && now - last_dbm_at < 60) {
		dbm = last_dbm;
	}
	shown = bars;
	if (shown <= 0 && dbm < 0) {
		shown = dbm >= -95 ? 4 : dbm >= -105 ? 3 : dbm >= -115 ? 2 : 1;
	}
	if (shown <= 0 && (up > 0 || registered > 0)) {
		shown = 1;
	}
	if (shown > 4) {
		shown = 4;
	}
	return shown;
}

static void
update_signal_item(id self, SEL sel, long item, void *data, id sim, void *getter, void *setter)
{
	int up = sysctl_int("kern.hakios.cellular_up"), registered = sysctl_int("kern.hakios.cellular_registered");
	int bars = sysctl_int("kern.hakios.cellular_bars"), dbm = sysctl_int("kern.hakios.cellular_dbm");
	int shown;

	cellular_aggregator = self;
	if (original_update_signal_item) {
		original_update_signal_item(self, sel, item, data, sim, getter, setter);
	}
	if (cellular_said++ < 8) {
		say("hakios: cellular: signal item %ld: data %p, SIM info %p, getter %p, setter %p; the kernel says up %d registered %d bars %d dbm %d\n",
		    item, data, (void *)sim, getter, setter, up, registered, bars, dbm);
	}
	/* r439: 单卡物理槽严格关闭副卡信号 (item == 5)，绝不让状态栏画出双排双卡信号 */
	if (item != 4) {
		if (setter != NULL) {
			BLOCK_CALL(setter, void (*)(void *, int), 0);
		}
		((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, NO);
		SEL notifySel = sel_registerName("_notifyItemChanged:");
		if (class_getInstanceMethod(object_getClass(self), notifySel)) {
			((void (*)(id, SEL, int))objc_msgSend)(self, notifySel, (int)item);
		}
		return;
	}
	shown = cellular_effective_bars(up, registered, bars, dbm);
	if ((up > 0 || registered > 0) && shown > 0 && setter != NULL) {
		/* iOS 16.5 反汇编实锤 (0x1c50434dc): barsSetter 原型为 void (^)(int bars)，直接传 shown 到 w1！ */
		BLOCK_CALL(setter, void (*)(void *, int), shown);
		((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, YES);
		SEL notifySel = sel_registerName("_notifyItemChanged:");
		if (class_getInstanceMethod(object_getClass(self), notifySel)) {
			((void (*)(id, SEL, int))objc_msgSend)(self, notifySel, (int)item);
		}
		if (shown != cellular_last_bars) {
			say("hakios: cellular: %d bars shown (item %ld; kernel bars %d, %d dBm, registered %d)\n", shown, item, bars, dbm, registered);
		}
	}
	cellular_last_bars = shown;
}

static void (*original_update_service_item)(id self, SEL sel, long item, void *data, id sim, id other, void *g1, void *s1, void *g2, void *s2,
    void *g3, void *s3, void *g4, void *s4);

/*
 * The service item ("No SIM", the network's name): once the kernel's modem is registered, the
 * network's name (sysctl kern.hakios.cellular_operator) goes in through the item's string setter
 * and the item is switched on.
 */
static void
update_service_item(id self, SEL sel, long item, void *data, id sim, id other, void *g1, void *s1, void *g2, void *s2, void *g3, void *s3,
    void *g4, void *s4)
{
	static int said;
	static char shown[64];
	char name[64] = "";
	size_t size = sizeof(name) - 1;
	int registered = sysctl_int("kern.hakios.cellular_registered");
	int radio = sysctl_int("kern.hakios.cellular_radio");

	if (original_update_service_item) {
		original_update_service_item(self, sel, item, data, sim, other, g1, s1, g2, s2, g3, s3, g4, s4);
	}
	sysctlbyname("kern.hakios.cellular_operator", name, &size, NULL, 0);
	if (registered > 0 && name[0] == 0) {
		snprintf(name, sizeof(name), "%s", radio == 12 ? "5G" : radio == 8 ? "4G" : "蜂窝网络");
	}
	if (said++ < 4) {
		say("hakios: cellular: service item %ld: data %p, SIM info %p, other %p; string getter %p setter %p, content type getter %p "
		    "setter %p; the kernel's network \"%s\"\n", item, data, (void *)sim, (void *)other, g1, s1, g3, s3, name);
	}
	/* r439: 单卡物理槽严格关闭副卡运营商项 (item == 7)，只保留单卡主运营商 */
	if (item != 6) {
		((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, NO);
		SEL notifySel = sel_registerName("_notifyItemChanged:");
		if (class_getInstanceMethod(object_getClass(self), notifySel)) {
			((void (*)(id, SEL, int))objc_msgSend)(self, notifySel, (int)item);
		}
		return;
	}
	if (registered > 0 && name[0] != 0 && s1 != NULL) {
		CFStringRef string = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);

		if (string != NULL) {
			/* iOS 16.5 反汇编实锤 (0x1c5043e28): serviceStringSetter 原型为 void (^)(NSString *str)，直接传 string 到 x1！ */
			BLOCK_CALL(s1, void (*)(void *, CFStringRef), string);
			if (s3 != NULL) {
				BLOCK_CALL(s3, void (*)(void *, int), 0); /* 0 = normal carrier string */
			}
			((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, YES);
			SEL notifySel = sel_registerName("_notifyItemChanged:");
			if (class_getInstanceMethod(object_getClass(self), notifySel)) {
				((void (*)(id, SEL, int))objc_msgSend)(self, notifySel, (int)item);
			}
			if (strcmp(shown, name) != 0) {
				snprintf(shown, sizeof(shown), "%s", name);
				say("hakios: cellular: service \"%s\" shown (item %ld)\n", name, item);
			}
			CFRelease(string);
		}
	}
}

static Class g_cell_entry_cls;
static long (*original_cell_entry_type)(id self, SEL sel);
static long (*original_cell_entry_status)(id self, SEL sel);

static bool
is_cellular_entry(id obj)
{
	if (!obj || !g_cell_entry_cls) {
		return false;
	}
	for (Class c = object_getClass(obj); c != Nil; c = class_getSuperclass(c)) {
		if (c == g_cell_entry_cls) {
			return true;
		}
	}
	return false;
}

static bool
cell_entry_is_enabled(id self)
{
	if (!self) return false;
	SEL sEn = sel_registerName("isEnabled");
	if (class_respondsToSelector(object_getClass(self), sEn)) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(self, sEn) ? true : false;
	}
	return true;
}

static long
cell_entry_type_hook(id self, SEL sel)
{
	long orig = original_cell_entry_type ? original_cell_entry_type(self, sel) : 0;
	if (!is_cellular_entry(self) || !cell_entry_is_enabled(self)) {
		return orig;
	}
	int registered = sysctl_int("kern.hakios.cellular_registered");
	if (registered > 0) {
		int radio = sysctl_int("kern.hakios.cellular_radio");
		int rat_mode = sysctl_int("kern.hakios.cellular_rat_mode");
		/* iOS 16 STStatusBarDataCellularType: 10=5G, 5=4G, 4=3G */
		if (rat_mode == 1) {
			return 5; /* 4G */
		}
		if (radio == 12) return 10; /* 5G */
		if (radio == 8) return 5;   /* 4G */
		if (radio == 5) return 4;   /* 3G */
		return 10;                  /* 广电 5G 默认 5G */
	}
	return orig;
}

static long
cell_entry_status_hook(id self, SEL sel)
{
	long orig = original_cell_entry_status ? original_cell_entry_status(self, sel) : 0;
	if (!is_cellular_entry(self) || !cell_entry_is_enabled(self)) {
		return orig;
	}
	if (sysctl_int("kern.hakios.cellular_registered") > 0) {
		return 5; /* STStatusBarDataCellularStatusConnected */
	}
	return orig;
}

static void
update_data_network_item(id self, SEL sel, long item, void *data, BOOL primary, void *getter, void *setter)
{
	static int dn_said;
	/* 当 Wi-Fi 已在线时保留苹果原生 Wi-Fi 扇形图标；未激活 Wi-Fi 时由蜂窝提供真实 5G / 4G 图标 */
	if (original_update_data_network_item) {
		original_update_data_network_item(self, sel, item, data, primary, getter, setter);
	}
	if (!primary || item != 9) {
		if (!primary) {
			((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, NO);
		}
		return;
	}
	if (setter == NULL) {
		return;
	}
	int current = getter ? ((int (*)(void *))((struct block_layout *)getter)->invoke)(getter) : 0;
	int registered = sysctl_int("kern.hakios.cellular_registered");
	int radio = sysctl_int("kern.hakios.cellular_radio");
	int rat_mode = sysctl_int("kern.hakios.cellular_rat_mode");
	if (dn_said++ < 6) {
		say("hakios: cellular: dataNetwork item=%ld primary=%d current=%d registered=%d radio=%d rat_mode=%d\n",
		    item, (int)primary, current, registered, radio, rat_mode);
	}
	if (registered <= 0) {
		return;
	}
	/* 若当前为真实 Wi-Fi(5) 且非蜂窝覆盖，不抢占 Wi-Fi；但无 Wi-Fi(current==0) 时强制激活 5G(11) / 4G(3) */
	if (current == 5) {
		return;
	}
	/* iOS 16 SBStatusBarStateAggregator dataNetworkType: 11=5G, 3=4G, 4=LTE, 2=3G */
	int dtype = (rat_mode == 1) ? 3 : (radio == 12) ? 11 : (radio == 8) ? 3 : (radio == 5) ? 2 : 11;
	BLOCK_CALL(setter, void (*)(void *, int), dtype);
	((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, YES);
	SEL notifySel = sel_registerName("_notifyItemChanged:");
	if (class_getInstanceMethod(object_getClass(self), notifySel)) {
		((void (*)(id, SEL, int))objc_msgSend)(self, notifySel, (int)item);
	}
}

/*
 * The bars are drawn by UIKit's signal view, whose "signal mode" says how: inactive (all bars grey),
 * searching, or active (the bars that count dark). Darwin's cellular stack (CommCenter, not here)
 * puts it in active mode once there is service; without it the bars stay grey whatever their
 * number. So for the cellular signal view (not the Wi-Fi one), while the kernel says the modem is
 * registered, the mode is made active. The modes seen are said in the log once each.
 */
static void (*original_set_signal_mode)(id self, SEL sel, long mode);
static long cellular_active_mode = 2;  /* _UIStatusBarSignalView: 0 inactive, 1 searching, 2 active */

static int
sb_wifi_en0_effective_bars(void)
{
	static time_t s_last_check = 0;
	static int s_cached_bars = 0;
	time_t now = time(NULL);
	if (now == s_last_check) {
		return s_cached_bars;
	}
	s_last_check = now;

	bool has_ip = false;
	struct ifaddrs *ifas = NULL;
	if (getifaddrs(&ifas) == 0 && ifas != NULL) {
		for (struct ifaddrs *ifa = ifas; ifa != NULL; ifa = ifa->ifa_next) {
			if (!ifa->ifa_name || strcmp(ifa->ifa_name, "en0") != 0 || !ifa->ifa_addr) {
				continue;
			}
			if ((ifa->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING)) {
				continue;
			}
			if (ifa->ifa_addr->sa_family == AF_INET) {
				uint32_t ip = ntohl(((struct sockaddr_in *)ifa->ifa_addr)->sin_addr.s_addr);
				/* 排除 0.0.0.0 与 169.254.x.x 链路本地无效地址 */
				if (ip != 0 && (ip >> 16) != 0xa9feu) {
					has_ip = true;
					break;
				}
			} else if (ifa->ifa_addr->sa_family == AF_INET6) {
				const uint8_t *b = ((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr.s6_addr;
				if (!(b[0] == 0xfe && (b[1] & 0xc0) == 0x80)) {
					has_ip = true;
					break;
				}
			}
		}
		freeifaddrs(ifas);
	}
	if (!has_ip) {
		s_cached_bars = 0;
		return 0;
	}

	/* en0 已连网且持有有效 IP：优先通过 SIOCGA80211 读真实 RSSI 换算 1~3 格，重连瞬间若驱动返回 0/ENXIO 则兜底 3 格 */
	int bars = 3;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s >= 0) {
		struct {
			uint32_t version, radios, unit;
			int32_t each[4], all, each_ext[4], all_ext;
		} rssi_ans;
		memset(&rssi_ans, 0, sizeof(rssi_ans));
		struct {
			char req_if_name[16];
			int32_t req_type;
			int32_t req_val;
			uint32_t req_len;
			uint64_t req_data;
		} req;
		memset(&req, 0, sizeof(req));
		strlcpy(req.req_if_name, "en0", sizeof(req.req_if_name));
		req.req_type = 16; /* APPLE80211_IOC_RSSI */
		req.req_len = (uint32_t)sizeof(rssi_ans);
		req.req_data = (uint64_t)(uintptr_t)&rssi_ans;
		if (ioctl(s, 0xc02869c9UL, &req) == 0 && rssi_ans.all < 0) {
			if (rssi_ans.all >= -72) bars = 3;
			else if (rssi_ans.all >= -82) bars = 2;
			else bars = 1;
		}
		close(s);
	}
	s_cached_bars = bars;
	return bars;
}

static void
set_signal_mode(id self, SEL sel, long mode)
{
	static unsigned said_modes;
	const char *name = object_getClassName(self);
	bool cellular = name != NULL && strstr(name, "Cellular") != NULL;
	bool wifi = name != NULL && (strstr(name, "Wifi") != NULL || strstr(name, "WiFi") != NULL);
	long wanted = mode;

	if (cellular && mode < 8 && !(said_modes & (1u << mode))) {
		said_modes |= 1u << mode;
		say("hakios: cellular: %s asked for signal mode %ld\n", name, mode);
	}
	if (cellular && sysctl_int("kern.hakios.cellular_registered") > 0 && mode != cellular_active_mode) {
		wanted = cellular_active_mode;
	} else if (wifi && mode != cellular_active_mode && sb_wifi_en0_effective_bars() > 0) {
		wanted = cellular_active_mode;
	}
	original_set_signal_mode(self, sel, wanted);
}

static void
set_active_bars(id self, SEL sel, long bars)
{
	static int wifi_bars_logged = 0;
	const char *name = object_getClassName(self);
	bool cellular = name != NULL && strstr(name, "Cellular") != NULL;
	bool wifi = name != NULL && (strstr(name, "Wifi") != NULL || strstr(name, "WiFi") != NULL);
	long wanted = bars;

	if (cellular) {
		int up = sysctl_int("kern.hakios.cellular_up");
		int registered = sysctl_int("kern.hakios.cellular_registered");
		int kbars = sysctl_int("kern.hakios.cellular_bars");
		int dbm = sysctl_int("kern.hakios.cellular_dbm");
		if (registered > 0) {
			int eff = cellular_effective_bars(up, registered, kbars, dbm);
			if (eff > 0) {
				wanted = eff;
			}
		}
	} else if (wifi) {
		/* 不再局限于 bars <= 0：只要 en0 联网即按真实 SIOCGA80211 RSSI 覆盖开机 1 格定格问题 */
		int wbars = sb_wifi_en0_effective_bars();
		if (wbars > 0) {
			wanted = wbars;
			if (wanted != bars && wifi_bars_logged++ < 6) {
				say("hakios: wifi-rssi: %s bars %ld -> %ld\n", name ? name : "wifi", bars, wanted);
			}
		}
	}
	if (original_set_active_bars) {
		original_set_active_bars(self, sel, wanted);
	}
}

static void
signal_view_hook(void)
{
	/* 优先挂钩公共基类 _UIStatusBarSignalView，同时覆盖蜂窝与 Wi-Fi 全部子类 */
	static const char *const classes[] = { "_UIStatusBarSignalView", "_UIStatusBarCellularSignalView" };

	for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
		Class cls = objc_getClass(classes[c]);
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName("setSignalMode:")) : NULL;
		Method bars_m = cls ? class_getInstanceMethod(cls, sel_registerName("setNumberOfActiveBars:")) : NULL;

		if (bars_m != NULL && original_set_active_bars == NULL) {
			original_set_active_bars = (void (*)(id, SEL, long))method_getImplementation(bars_m);
			method_setImplementation(bars_m, (IMP)set_active_bars);
			say("hakios: cellular: -[%s setNumberOfActiveBars:] replaced\n", classes[c]);
		}
		if (method == NULL) {
			say("hakios: cellular: no -[%s setSignalMode:]\n", classes[c]);
			continue;
		}
		original_set_signal_mode = (void (*)(id, SEL, long))method_getImplementation(method);
		method_setImplementation(method, (IMP)set_signal_mode);
		say("hakios: cellular: -[%s setSignalMode:] replaced (types \"%s\"): active while the kernel says registered\n",
		    classes[c], method_getTypeEncoding(method));
		return;         /* the base class's method serves the subclasses */
	}
}

static BOOL sb_ck_keeper_has_active(void);
static void sb_ck_keeper_sync_connected(void);
static void sb_ck_keeper_end_call(void);
static void sb_ck_keeper_ensure_call(const char *reason);
static void sb_incall_pill_keepalive(void);

static void
cellular_hook(void)
{
	signal_view_hook();
	/* 同步挂钩 iOS 16 现代状态栏 _UIStatusBarDataCellularEntry 的自有 type/status（严禁钩父类 isEnabled，避免污染飞行模式/热点/警告等其它条目！） */
	{
		Class ceCls = objc_getClass("_UIStatusBarDataCellularEntry");
		if (ceCls) {
			g_cell_entry_cls = ceCls;
			Method mt = class_getInstanceMethod(ceCls, sel_registerName("type"));
			Method ms = class_getInstanceMethod(ceCls, sel_registerName("status"));
			if (mt) {
				original_cell_entry_type = (long (*)(id, SEL))method_setImplementation(mt, (IMP)cell_entry_type_hook);
			}
			if (ms) {
				original_cell_entry_status = (long (*)(id, SEL))method_setImplementation(ms, (IMP)cell_entry_status_hook);
			}
			say("hakios: cellular: hooked _UIStatusBarDataCellularEntry (type=%d status=%d; isEnabled untouched) for clean 4G/5G badge\n",
			    mt != NULL, ms != NULL);
		}
	}
	{
		const char *service_selector = "_updateServiceItem:withData:SIMInfo:otherSIMInfo:serviceStringGetter:serviceStringSetter:"
		    "serviceCrossfadeStringGetter:serviceCrossfadeStringSetter:serviceContentTypeGetter:serviceContentTypeSetter:"
		    "serviceBadgeStringGetter:serviceBadgeStringSetter:";
		Class cls = objc_getClass("SBStatusBarStateAggregator");
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName(service_selector)) : NULL;

		if (method) {
			say("hakios: cellular: -[SBStatusBarStateAggregator %s] at %#lx, types \"%s\": looked at\n", service_selector,
			    (uintptr_t)method_getImplementation(method) - slide, method_getTypeEncoding(method));
			original_update_service_item = (void (*)(id, SEL, long, void *, id, id, void *, void *, void *, void *, void *, void *, void *,
			    void *))method_getImplementation(method);
			method_setImplementation(method, (IMP)update_service_item);
		}
		const char *dn_selector = "_updateDataNetworkItem:withData:primary:dataNetworkTypeGetter:dataNetworkTypeSetter:";
		Method dnm = cls ? class_getInstanceMethod(cls, sel_registerName(dn_selector)) : NULL;
		if (dnm) {
			original_update_data_network_item = (void (*)(id, SEL, long, void *, BOOL, void *, void *))method_getImplementation(dnm);
			method_setImplementation(dnm, (IMP)update_data_network_item);
			say("hakios: cellular: -[SBStatusBarStateAggregator %s] replaced\n", dn_selector);
		}
	}
	const char *selector = "_updateSignalStrengthItem:withData:SIMInfo:barsGetter:barsSetter:";
	Class cls = objc_getClass("SBStatusBarStateAggregator");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (method == NULL) {
		say("hakios: cellular: no -[SBStatusBarStateAggregator %s]\n", selector);
		return;
	}
	say("hakios: cellular: -[SBStatusBarStateAggregator %s] at %#lx, types \"%s\": replaced\n", selector,
	    (uintptr_t)method_getImplementation(method) - slide, method_getTypeEncoding(method));
	original_update_signal_item = (void (*)(id, SEL, long, void *, id, void *, void *))method_getImplementation(method);
	method_setImplementation(method, (IMP)update_signal_item);
	/* every 2 s: when the kernel's registration, bars, radio or operator changes, update all cellular status bar items */
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());

	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
	dispatch_source_set_event_handler(timer, ^{
		static int last_registered = -2, last_bars = -2, last_radio = -2, last_rat = -2, last_batt_ready = 0, last_wifi_bars = -1;
		static char last_op[64] = "";
		int registered = sysctl_int("kern.hakios.cellular_registered");
		int bars = sysctl_int("kern.hakios.cellular_bars");
		int radio = sysctl_int("kern.hakios.cellular_radio");
		int rat = sysctl_int("kern.hakios.cellular_rat_mode");
		char op[64] = "";
		size_t op_sz = sizeof(op) - 1;
		sysctlbyname("kern.hakios.cellular_operator", op, &op_sz, NULL, 0);

		/* 兜底主动捕获 SBStatusBarStateAggregator 单例，防止亮屏早于基带注册时状态栏漏刷 */
		if (cellular_aggregator == nil) {
			Class aggCls = objc_getClass("SBStatusBarStateAggregator");
			SEL sharedSel = sel_registerName("sharedInstance");
			if (aggCls && class_getClassMethod(aggCls, sharedSel)) {
				cellular_aggregator = ((id (*)(Class, SEL))objc_msgSend)(aggCls, sharedSel);
			}
		}

		/* 电池电源服务或 SOC 首次就绪时主动刷新状态栏电池项，确保右上角电量 1 秒内必显 */
		int batt_ready = (battery_power_source() || sysctl_int("kern.hakios.battery_soc") >= 0) ? 1 : 0;
		if (batt_ready && !last_batt_ready && cellular_aggregator != nil) {
			last_batt_ready = 1;
			Class ac = object_getClass(cellular_aggregator);
			SEL u_bat = sel_registerName("_updateBatteryItems");
			if (class_getInstanceMethod(ac, u_bat)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, u_bat);
			}
			Class uidev = objc_getClass("UIDevice");
			Class ncCls = objc_getClass("NSNotificationCenter");
			id dev = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
			id nc = ncCls ? ((id (*)(Class, SEL))objc_msgSend)(ncCls, sel_registerName("defaultCenter")) : nil;
			if (nc != nil) {
				SEL post = sel_registerName("postNotificationName:object:");
				((void (*)(id, SEL, id, id))objc_msgSend)(nc, post,
				    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), dev);
				((void (*)(id, SEL, id, id))objc_msgSend)(nc, post,
				    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), dev);
			}
			say("hakios: battery: status bar refreshed on first power ready (soc=%d%% ps=%d)\n",
			    sysctl_int("kern.hakios.battery_soc"), (int)battery_power_source());
		}

		if ((registered != last_registered || bars != last_bars || radio != last_radio || rat != last_rat || strcmp(op, last_op) != 0) &&
		    cellular_aggregator != nil) {
			Class ac = object_getClass(cellular_aggregator);
			SEL u_sig = sel_registerName("_updateSignalStrengthItem");
			SEL u_svc = sel_registerName("_updateServiceItem");
			SEL u_dat = sel_registerName("_updateDataNetworkItem");

			last_registered = registered;
			last_bars = bars;
			last_radio = radio;
			last_rat = rat;
			snprintf(last_op, sizeof(last_op), "%s", op);
			if (class_getInstanceMethod(ac, u_sig)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, u_sig);
			}
			if (class_getInstanceMethod(ac, u_svc)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, u_svc);
			}
			if (class_getInstanceMethod(ac, u_dat)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, u_dat);
			}
			say("hakios: cellular: status bar updated (registered=%d bars=%d radio=%d rat=%d op=\"%s\")\n",
			    registered, bars, radio, rat, op);
		}

		/* 监测 Wi-Fi 联网及真实 RSSI 格数变化，主动刷新数据网络状态栏消除开机 1 格滞留 */
		int wbars = sb_wifi_en0_effective_bars();
		if (wbars != last_wifi_bars && cellular_aggregator != nil) {
			last_wifi_bars = wbars;
			Class ac = object_getClass(cellular_aggregator);
			SEL u_dat = sel_registerName("_updateDataNetworkItem");
			if (class_getInstanceMethod(ac, u_dat)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, u_dat);
			}
			say("hakios: wifi-rssi: status bar updated (bars=%d)\n", wbars);
		}

		/* 同步永生 CallKit 托底状态（接通点亮计时器 / 挂断优雅结束）并保活左上角绿色通话胶囊 */
		int vst = sysctl_int("kern.hakios.voice_call_state");
		if (sb_ck_keeper_has_active()) {
			if (vst == 3) {
				sb_ck_keeper_sync_connected();
			} else if (vst == 0) {
				sb_ck_keeper_end_call();
			}
		}
		sb_incall_pill_keepalive();
	});
	dispatch_resume(timer);
}

static BOOL
bt_modification_allowed(__unused id self, __unused SEL sel)
{
	return YES;
}

static unsigned long long
fbs_app_trust_state_ready(__unused id self, __unused SEL sel, __unused id app)
{
	return 8ULL; /* FBSApplicationTrustStateTrusted */
}

static unsigned long long
fbs_app_unauthoritative_state_ready(__unused id self, __unused SEL sel)
{
	return 8ULL; /* FBSApplicationTrustStateTrusted */
}

static BOOL
fbs_app_sig_ver_supported(__unused id self, __unused SEL sel)
{
	return YES;
}

static void
ensure_bt_modification_allowed(void)
{
	Class mc = objc_getClass("MCProfileConnection");
	Method m = mc ? class_getInstanceMethod(mc, sel_registerName("isBluetoothModificationAllowed")) : NULL;
	if (m != NULL && method_getImplementation(m) != (IMP)bt_modification_allowed) {
		method_setImplementation(m, (IMP)bt_modification_allowed);
		say("hakios: SpringBoard: -[MCProfileConnection isBluetoothModificationAllowed] -> YES\n");
	}
	static const char *const trust_classes[] = {
		"FBSApplicationTrustFacade",
		"FBSSignatureValidationService",
		"FBSLegacySignatureValidationService",
	};
	for (unsigned i = 0; i < sizeof(trust_classes) / sizeof(trust_classes[0]); i++) {
		Class tc = objc_getClass(trust_classes[i]);
		Method tm = tc ? class_getInstanceMethod(tc, sel_registerName("trustStateForApplication:")) : NULL;
		if (tm != NULL && method_getImplementation(tm) != (IMP)fbs_app_trust_state_ready) {
			method_setImplementation(tm, (IMP)fbs_app_trust_state_ready);
			say("hakios: SpringBoard: -[%s trustStateForApplication:] -> 8\n", trust_classes[i]);
		}
	}
	Class info_cls = objc_getClass("FBSApplicationInfo");
	Method um = info_cls ? class_getInstanceMethod(info_cls, sel_registerName("unauthoritativeTrustState")) : NULL;
	if (um != NULL && method_getImplementation(um) != (IMP)fbs_app_unauthoritative_state_ready) {
		method_setImplementation(um, (IMP)fbs_app_unauthoritative_state_ready);
	}
	Method sm = info_cls ? class_getInstanceMethod(info_cls, sel_registerName("isSignatureVersionSupported")) : NULL;
	if (sm != NULL && method_getImplementation(sm) != (IMP)fbs_app_sig_ver_supported) {
		method_setImplementation(sm, (IMP)fbs_app_sig_ver_supported);
	}
}

/* UIDevice.batteryLevel: 0.0..1.0; -1.0 if monitoring not enabled */
static float
battery_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_level ? original_battery_level(self, sel) : -1.0f;
	}
	return (float)soc / 100.0f;
}

/* UIDevice.batteryState: 0=unknown 1=unplugged 2=charging 3=full */
static long
battery_state(id self, SEL sel)
{
	int charging = sysctl_int("kern.hakios.battery_charging");
	int present = sysctl_int("kern.hakios.battery_present");
	int plugged = sysctl_int("kern.hakios.battery_charger_present");
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (charging == -1 || present == -1 || plugged == -1 || soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_state ? original_battery_state(self, sel) : 0;
	}
	if (!present) return 0;
	if (plugged && soc >= 100) return 3;
	return charging ? 2 : 1;
}

/*
 * UIKitCore's status-bar view has its own presentation policy, separate from UIDevice. With the power
 * source it is Darwin's own again: the switch Battery Percentage in Settings > Battery, which the image
 * turns on (SBShowBatteryPercentage in userland/var/mobile/Library/Preferences/com.apple.springboard.plist).
 */
static BOOL
battery_view_shows_percentage(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return YES;
	return original_battery_view_shows_percentage ? original_battery_view_shows_percentage(self, sel) : NO;
}

static void
battery_view_set_shows_percentage(id self, SEL sel, BOOL shows)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	original_battery_view_set_shows_percentage(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? YES : shows);
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	int charging = sysctl_int("kern.hakios.battery_charging");
	int present = sysctl_int("kern.hakios.battery_present");
	int plugged = sysctl_int("kern.hakios.battery_charger_present");

	if (charging != -1 && present != -1 && plugged != -1 && !battery_power_source()) return charging && present && plugged;
	return original_battery_view_should_show_bolt ? original_battery_view_should_show_bolt(self, sel) : NO;
}

/*
 * The actual number the status bar draws. _UIBatteryView keeps the fill fraction (0.0..1.0) in
 * chargePercent; it is set through setChargePercent: and read back for layout. Darwin feeds it from
 * BatteryCenter / IOPowerSources, which is empty on this phone, so without us it sits near zero
 * (the "1%" the user saw). We override both sides: setChargePercent: so the stored value is ours
 * no matter who writes it, and the getter so any layout path that reads it agrees.
 */
static double
battery_view_charge_percent(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_battery_view_charge_percent ? original_battery_view_charge_percent(self, sel) : 0.0;
}

static void
battery_view_set_charge_percent(id self, SEL sel, double p)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	original_battery_view_set_charge_percent(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? (double)soc / 100.0 : p);
}

/* The big charging ring on the lock screen (CoverSheet) reads its fill level the same way. */
static double
ring_charging_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_ring_charging_level ? original_ring_charging_level(self, sel) : 0.0;
}

/* Keep SpringBoard's normal battery observers awake while the XNU cache changes. */
static void
battery_post_notifications(void)
{
	Class uidev = objc_getClass("UIDevice");
	Class notification_center = objc_getClass("NSNotificationCenter");
	id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
	id center = notification_center ? ((id (*)(Class, SEL))objc_msgSend)(notification_center,
	    sel_registerName("defaultCenter")) : nil;

	if (center != nil && !battery_power_source()) {
		SEL post = sel_registerName("postNotificationName:object:");
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), device);
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), device);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		battery_post_notifications();
	});
}

/* ---- the lock screen's clock without a GPU ------------------------------------------------------- */

#define HAKIOS_GL "/redwood/lib/libhakios.gl.dylib"

/* Does the window server draw with OpenGL ES? The same question, asked the same way, as opengl_es() in inject.c. */
static bool
gpu_draws(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;

	/* ... or through Metal (boot-arg metal=1 with the GPU kept: HakiosMetal.bundle, an image built with METAL_PLUGIN) */
	if (access("/redwood/lib/HakiosMetal.bundle/HakiosMetal", R_OK) == 0 &&
	    sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		for (argument = arguments; (argument = strstr(argument, "metal=")) != NULL; argument += 6) {
			if ((argument == arguments || argument[-1] == ' ') && argument[6] != '0') {
				gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
				if (gpu != 0) {
					IOObjectRelease(gpu);
					return true;
				}
			}
		}
	}
	size = sizeof(arguments) - 1;
	if (access(HAKIOS_GL, R_OK) != 0) {
		return false;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				return argument[3] != '0';
			}
		}
	}
	gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
	if (gpu != 0) {
		IOObjectRelease(gpu);
	}
	return gpu != 0;
}

/*
 * The clock of the lock screen is a "vibrant" view (BSUIVibrancyEffectView in BaseBoardUI): its
 * digits are not drawn, they are a mask -- a copy of them through a colour matrix that keeps red
 * as alpha -- through which the filter vibrantColorMatrix lets the wallpaper behind come out
 * lighter; and a gradient over the whole screen, red at the top, tones the wallpaper down the
 * same way. On the GPU that is what is seen (eagl.c draws the two filters). CoreAnimation's
 * software renderer shows neither: the digits come out red, and the top of the wallpaper as it
 * was. Why was not found out; that renderer is in QuartzCore, not here.
 * Such views have a switch, the user default BSUIVibrancyEffectViewDisabled: with it they show
 * their content as it is drawn, the clock in plain white. It is set for this run of SpringBoard
 * alone (nothing is written), and only where the software renderer draws.
 */
static void
plain_vibrancy(void)
{
	if (gpu_draws()) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
	say("hakios: SpringBoard: no GPU draws, vibrant views are plain (the lock screen's clock is white)\n");
}

/*
 * Boot-arg ui_lite=1: the system's own "Reduce Transparency" and "Reduce Motion" (Settings, Accessibility), for this
 * boot and, through var_store, the next. CoreAnimation then draws the dock, folders and widgets' platters in plain
 * colours instead of blurring what is behind them every frame, and opens and closes applications with a fade instead
 * of a zoom of the whole home screen -- the two things the Adreno spends a frame's GPU time on through Metal (2
 * November: 6 to 10 ms a frame in motion, ~30 ms for an application's close). ui_lite=0 turns both off again (what
 * var_store kept from a ui_lite=1 boot); without the boot-arg the settings are left alone.
 */
static void
ui_lite(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	CFBooleanRef on;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "ui_lite=")) == NULL || (argument != arguments && argument[-1] != ' ')) {
		return;
	}
	on = argument[8] == '0' ? kCFBooleanFalse : kCFBooleanTrue;
	CFPreferencesSetValue(CFSTR("EnhancedBackgroundContrastEnabled"), on, CFSTR("com.apple.Accessibility"),
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	CFPreferencesSetValue(CFSTR("ReduceMotionEnabled"), on, CFSTR("com.apple.Accessibility"),
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	CFPreferencesSynchronize(CFSTR("com.apple.Accessibility"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	notify_post("com.apple.accessibility.cache.enhance.background.contrast");
	notify_post("com.apple.accessibility.cache.reduce.motion");
	say("hakios: SpringBoard: ui_lite=%c: Reduce Transparency and Reduce Motion %s\n", argument[8], on == kCFBooleanTrue ? "on" : "off");
}

/* ---- the side button's long press ---------------------------------------------------------------- */

/*
 * -[SBLockHardwareButton longPress:] is what the side button's long press recognizer calls: Siri
 * (here, its "turn on Siri" sheet, nobody having turned it on). The recognizer is a timer of
 * SpringBoard's own: started when the main thread sees the press, stopped when it sees the release
 * -- and a release it has not got round to is no release. A press of the side button with the
 * display off wakes the display from inside the handling of that very press, which on an iPhone
 * takes no time. Here it takes as long as the software renderer needs for the first picture of the
 * lock screen: a tenth of a second on the phone, a second under QEMU. That is longer than a long
 * press, so there every wake by the button (and by a tap, which is a press of that button made in
 * inject.c) ended with Siri's sheet over the lock screen, however short the press had been.
 * Where the button's events come from -- inject.c, in backboardd -- it is known whether the button
 * is still held; a long press of a button that is not is dropped here.
 */
#define GESTURE_BEGAN                   1       /* UIGestureRecognizerState */
#define GESTURE_ENDED                   3       /* and cancelled, failed after it */

static void (*original_lock_long_press)(id self, SEL selector, id recognizer);

static bool
lock_button_held(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return true;
	}
	/* 1 = released; held, or not known: as SpringBoard has it */
	return notify_get_state(token, &state) != NOTIFY_STATUS_OK || state != 1;
}

static void
lock_long_press(id self, SEL selector, id recognizer)
{
	static bool dropping;
	SEL state_selector = sel_registerName("state");
	long state = recognizer != NULL && class_getInstanceMethod(object_getClass(recognizer), state_selector) != NULL ?
	    ((long (*)(id, SEL))objc_msgSend)(recognizer, state_selector) : 0;

	if (state == GESTURE_BEGAN) {
		dropping = !lock_button_held();
		if (dropping) {
			say("hakios: SpringBoard: a long press of the side button, which was released long ago: dropped\n");
		}
	}
	if (dropping) {
		if (state >= GESTURE_ENDED) {
			dropping = false;
		}
		return;
	}
	original_lock_long_press(self, selector, recognizer);
}

/* ---- remote control ------------------------------------------------------------------------------ */

#define UNLOCK_SOURCE_COVER_SHEET       24      /* what the lock screen itself passes */

static void
unlock(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	SEL unlock_ui = sel_registerName("unlockUIFromSource:withOptions:");
	id manager;

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL ||
	    class_getInstanceMethod(cls, unlock_ui) == NULL) {
		say("hakios: unlock: SBLockScreenManager is not what it was\n");
		return;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	if (manager == NULL) {
		say("hakios: unlock: no lock screen manager yet\n");
	} else if (!((BOOL (*)(id, SEL))objc_msgSend)(manager, locked)) {
		say("hakios: unlock: not locked\n");
	} else {
		BOOL done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, UNLOCK_SOURCE_COVER_SHEET, NULL);

		say("hakios: unlock: asked, answer %d\n", done);
	}
}

/*
 * The poster switcher: on Darwin userland 16 a long press on the lock screen's wallpaper shrinks it into a
 * row of posters to choose from or customize. The row is PosterBoard's, an application scene of
 * that process which the lock screen hosts (CSPosterSwitcherViewController, a CALayerHost of the
 * context of PosterBoard's window over an opaque black layer). PosterBoard does lay it out -- its
 * window has the posters, "Customize" and "+", the hosted context is that window's, the scene is
 * in the foreground -- but the window server draws nothing of that context, with either
 * renderer, so what is left is the black layer under it, until a swipe up takes the switcher
 * away. Why is not known: the display is not in secure mode, SpringBoard counts the user as
 * authenticated, the same nesting of hosted contexts works for the wallpaper itself.
 * Until it is, the switcher is not offered, the way SpringBoard itself withholds it where it has
 * none (an iPad, Guided Access): its policy says the capability is not there, and the long press
 * does nothing.
 */
static BOOL
poster_switcher_allowed(__unused id self, __unused SEL selector, id *explanation)
{
	if (explanation != NULL) {
		*explanation = (id)CFSTR("the poster switcher is not shown here (see inject_sb.c)");
	}
	return NO;
}

/*
 * What SpringBoard has put on the screen, as CoreAnimation has it: every layer of every window, a
 * line each -- class and name, place, opacity, what it shows (an image, a colour, another
 * process's layers), and what is done to it: its filters by type with their inputs, in order,
 * the compositing filter, the mask. That is where a picture that comes out wrong on one renderer
 * and right on another is described: the same description goes to both.
 */
#define SEND(type, object, name)        ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_registerName(name))
#define SEND1(type, object, name, argument_type, argument) \
	((type (*)(id, SEL, argument_type))objc_msgSend)((id)(object), sel_registerName(name), argument)

static const char *layers_of = "";               /* in another program than SpringBoard: " of" and its name */

static const char *
text_of(id object)
{
	id text = object ? SEND(id, object, "description") : NULL;

	return text ? SEND(const char *, text, "UTF8String") : "-";
}

/*
 * Boot-arg wallpaper_cache=1: the window that shows the wallpaper rasterized by the window server (CALayer's
 * shouldRasterize), drawn from one texture instead of composed again every frame. iOS 16's Collections poster is
 * eight to twelve full-screen layers blended together (textures of 1271 x 1823, 1326 x 1326, 1326 x 1160, ...), 1.5 to
 * 2.4 ms each on the Adreno through Metal: 15 to 20 ms of every frame in which something moves over it (2 November,
 * metal_fps=mainpass), for a picture that does not change -- nothing here moves it (no parallax without a gyroscope).
 * Looked for every 15 s from 20 s on, for windows whose class names a wallpaper or a poster.
 */
static void
wallpaper_cache_pass(void)
{
	static unsigned listed;
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = app != NULL ? SEND(id, app, "windows") : NULL;
	unsigned long count = windows != NULL ? SEND(unsigned long, windows, "count") : 0;
	id screen = SEND(id, objc_getClass("UIScreen"), "mainScreen");
	double scale = screen != NULL ? ((double (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale")) : 3.0;

	for (unsigned long i = 0; i < count; i++) {
		id window = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);
		const char *name = object_getClassName(window);
		id layer = SEND(id, window, "layer");

		if (listed < 12) {
			id sub = SEND(id, layer, "sublayers");
			say("hakios: SpringBoard: window %lu of %lu: %s, layer %s with %lu sublayers%s\n", i, count, name,
			    layer != NULL ? object_getClassName(layer) : "-", sub != NULL ? SEND(unsigned long, sub, "count") : 0UL,
			    layer != NULL && SEND(BOOL, layer, "shouldRasterize") ? ", rasterized" : "");
		}
		if ((strcasestr(name, "wallpaper") != NULL || strcasestr(name, "poster") != NULL) && layer != NULL &&
		    !SEND(BOOL, layer, "shouldRasterize")) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setShouldRasterize:"), YES);
			((void (*)(id, SEL, double))objc_msgSend)(layer, sel_registerName("setRasterizationScale:"), scale);
			say("hakios: SpringBoard: %s rasterized at %g (wallpaper_cache=1)\n", name, scale);
		}
	}
	listed++;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_cache_pass();
	});
}

/*
 * Boot-arg wallpaper_freeze=1: the wallpaper as one still picture. Rasterizing its window (wallpaper_cache=1) did not
 * keep it from being composed again: the poster is another process's layers (PosterBoard's, through a layer host), and
 * its gradients (a 256 x 1 half-float ramp and a 32 x 32 dither each) were still drawn 3509 times in a run at 0.6 ms
 * each, the rasterized copy 1460 times at 1.2 to 3.2 ms (3 November, metal_fps=draws). The home button's animation came
 * at 28 frames a second with it and 78 with the wallpaper hidden (wallpaper_freeze=2).
 *
 * -drawViewHierarchyInRect: answers one colour for it here, secure window or not. So the picture is what is really on
 * the panel: at the home screen, with the window of the icons hidden for a moment (they blink once per boot), the pixels of the IOSurface the window server last showed (kern.hakios.fb_surface) become one opaque view in
 * the wallpaper's window, and what was there is hidden. What that gives up: the wallpaper does not change until the
 * next boot, and the lock screen shows the same picture.
 */
typedef struct { double x, y, width, height; } hk_rect;

static bool wallpaper_hide_only;        /* wallpaper_freeze=2: no picture, the wallpaper hidden (what it costs, measured) */
static const void *wallpaper_frozen_key = &wallpaper_frozen_key;

static id
wallpaper_window(void)
{
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = app != NULL ? SEND(id, app, "windows") : NULL;
	unsigned long count = windows != NULL ? SEND(unsigned long, windows, "count") : 0;

	for (unsigned long i = 0; i < count; i++) {
		id window = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);
		const char *name = object_getClassName(window);

		if (strcasestr(name, "wallpaper") != NULL || strcasestr(name, "poster") != NULL) {
			return window;
		}
	}
	return NULL;
}

/*
 * The picture is kept in /private/var (var_store keeps that across boots), for a screen of another class (fbscale=2
 * fbsubtype=1792: 1.85 times fewer pixels for the GPU), on which the poster draws nothing at all: black.
 */
#define WALLPAPER_KEPT "/var/mobile/Library/hakios-wallpaper.raw"
struct wallpaper_kept { uint32_t magic, width, height, row; };
#define WALLPAPER_MAGIC 0x57504b31

static void
wallpaper_keep(const uint8_t *pixels, size_t width, size_t height, size_t row)
{
	struct wallpaper_kept head = { WALLPAPER_MAGIC, (uint32_t)width, (uint32_t)height, (uint32_t)row };
	int fd = open(WALLPAPER_KEPT ".new", O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0) {
		say("hakios: SpringBoard: wallpaper_freeze: %s cannot be written\n", WALLPAPER_KEPT);
		return;
	}
	bool whole = write(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) &&
	    write(fd, pixels, row * height) == (ssize_t)(row * height);
	close(fd);
	if (whole) {
		rename(WALLPAPER_KEPT ".new", WALLPAPER_KEPT);
		say("hakios: SpringBoard: wallpaper_freeze: the picture kept, %zux%zu\n", width, height);
	}
}

/* The picture kept, redrawn at this screen's pixels (a texture of the screen's own size to sample); NULL: none. */
static id
wallpaper_kept_picture(double width_points, double height_points, double scale)
{
	struct wallpaper_kept head;
	int fd = open(WALLPAPER_KEPT, O_RDONLY);
	id image = NULL;

	if (fd < 0) {
		return NULL;
	}
	if (read(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) && head.magic == WALLPAPER_MAGIC && head.width != 0 && head.height != 0 &&
	    head.row >= head.width * 4 && head.height < 16384) {
		size_t bytes = (size_t)head.row * head.height;
		uint8_t *pixels = malloc(bytes);

		if (pixels != NULL && read(fd, pixels, bytes) == (ssize_t)bytes) {
			size_t w = (size_t)(width_points * scale + 0.5), h = (size_t)(height_points * scale + 0.5);
			CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
			CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst;
			CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, pixels, bytes, kCFAllocatorNull);
			CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
			CGImageRef kept = CGImageCreate(head.width, head.height, 8, 32, head.row, space, info, provider, NULL, false, kCGRenderingIntentDefault);
			CGContextRef context = CGBitmapContextCreate(NULL, w, h, 8, 0, space, info);

			if (kept != NULL && context != NULL) {
				CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
				CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), kept);
				CGImageRef made = CGBitmapContextCreateImage(context);

				if (made != NULL) {
					image = ((id (*)(id, SEL, CGImageRef, double, long))objc_msgSend)((id)objc_getClass("UIImage"),
					    sel_registerName("imageWithCGImage:scale:orientation:"), made, scale, 0L);
					CGImageRelease(made);
				}
			}
			say("hakios: SpringBoard: wallpaper_freeze: the picture kept (%ux%u) drawn at %zux%zu: %s\n", head.width, head.height, w, h,
			    image != NULL ? "yes" : "NO");
			if (context != NULL) CGContextRelease(context);
			if (kept != NULL) CGImageRelease(kept);
			CGDataProviderRelease(provider);
			CFRelease(data);
			CGColorSpaceRelease(space);
		}
		free(pixels);
	}
	close(fd);
	return image;
}

/* A picture of the surface on the panel, opaque, in points of the screen's scale; NULL: none, or all one colour. */
static id
wallpaper_picture(double scale)
{
	uint32_t sid = 0;
	size_t size = sizeof(sid);
	IOSurfaceRef surface;
	id image = NULL;

	if (sysctlbyname("kern.hakios.fb_surface", &sid, &size, NULL, 0) != 0 || sid == 0 ||
	    (surface = IOSurfaceLookup(sid)) == NULL) {
		say("hakios: SpringBoard: wallpaper_freeze=1: no surface on the panel to read (%u)\n", sid);
		return NULL;
	}
	size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface), row = IOSurfaceGetBytesPerRow(surface);

	IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
	CFDataRef pixels = CFDataCreate(NULL, IOSurfaceGetBaseAddress(surface), (CFIndex)(row * height));
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	unsigned distinct = 0;
	if (pixels != NULL) {
		const uint8_t *at = CFDataGetBytePtr(pixels);
		uint32_t first = *(const uint32_t *)at;

		for (unsigned k = 0; k < 97; k++) {
			distinct += *(const uint32_t *)(at + (height * k / 97) * row + (width * k / 97) * 4) != first;
		}
	}
	say("hakios: SpringBoard: wallpaper_freeze=1: surface %u, %zux%zu, %zu bytes a row, format %#x: %u of 97 samples unlike the first (%#x)\n",
	    sid, width, height, row, IOSurfaceGetPixelFormat(surface), distinct, pixels != NULL ? *(const uint32_t *)CFDataGetBytePtr(pixels) : 0);
	if (pixels != NULL && distinct >= 10) {
		wallpaper_keep(CFDataGetBytePtr(pixels), width, height, row);
		CGDataProviderRef provider = CGDataProviderCreateWithCFData(pixels);
		CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
		CGImageRef cg = CGImageCreate(width, height, 8, 32, row, space, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
		    provider, NULL, false, kCGRenderingIntentDefault);

		if (cg != NULL) {
			image = ((id (*)(id, SEL, CGImageRef, double, long))objc_msgSend)((id)objc_getClass("UIImage"),
			    sel_registerName("imageWithCGImage:scale:orientation:"), cg, scale, 0L);
			CGImageRelease(cg);
		}
		CGColorSpaceRelease(space);
		CGDataProviderRelease(provider);
	}
	if (pixels != NULL) {
		CFRelease(pixels);
	}
	CFRelease(surface);
	return image;
}

/* The picture into the wallpaper's window, in place of what was shown there (none: only hidden). */
static void
wallpaper_put(id window, id image)
{
	id layer = SEND(id, window, "layer");
	id sublayers = SEND(id, SEND(id, layer, "sublayers"), "copy");
	unsigned long count = sublayers != NULL ? SEND(unsigned long, sublayers, "count") : 0;
	hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

	if (image != NULL) {
		id view = ((id (*)(id, SEL, id))objc_msgSend)(SEND(id, objc_getClass("UIImageView"), "alloc"),
		    sel_registerName("initWithImage:"), image);

		((void (*)(id, SEL, hk_rect))objc_msgSend)(view, sel_registerName("setFrame:"), bounds);
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setOpaque:"), YES);
		((void (*)(id, SEL, id))objc_msgSend)(window, sel_registerName("addSubview:"), view);
		objc_setAssociatedObject(window, wallpaper_frozen_key, view, OBJC_ASSOCIATION_RETAIN);
	} else {
		objc_setAssociatedObject(window, wallpaper_frozen_key, window, OBJC_ASSOCIATION_ASSIGN);
	}
	for (unsigned long k = 0; k < count; k++) {
		id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), k);

		((void (*)(id, SEL, BOOL))objc_msgSend)(sub, sel_registerName("setHidden:"), YES);
	}
	say("hakios: SpringBoard: wallpaper_freeze: %s %s (%lu layers hidden)\n", object_getClassName(window),
	    image != NULL ? "is one picture now" : "hidden", count);
}

/* Whether the home screen is what is showing: unlocked, no application in front. */
static bool
wallpaper_home_showing(void)
{
	Class manager = objc_getClass("SBLockScreenManager");
	id shared = manager != NULL ? SEND(id, manager, "sharedInstance") : NULL;
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");

	if (shared == NULL || SEND(BOOL, shared, "isUILocked")) {
		return false;
	}
	/* (a selector nobody answers would abort SpringBoard: unlocked is then all that is known) */
	if (app == NULL || !class_respondsToSelector(object_getClass(app), sel_registerName("_accessibilityFrontMostApplication"))) {
		return app != NULL;
	}
	return SEND(id, app, "_accessibilityFrontMostApplication") == NULL;
}

static void
wallpaper_freeze_pass(unsigned attempt)
{
	id window = wallpaper_window();
	id screen = SEND(id, objc_getClass("UIScreen"), "mainScreen");
	double scale = screen != NULL ? ((double (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale")) : 3.0;

	if (window != NULL && objc_getAssociatedObject(window, wallpaper_frozen_key) != NULL) {
		return;
	}
	if (window != NULL && !wallpaper_hide_only) {
		hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

		if (bounds.width != 375 || bounds.height != 812 || scale != 3.0) {
			id image = wallpaper_kept_picture(bounds.width, bounds.height, scale);

			if (image != NULL) {
				wallpaper_put(window, image);
				return;
			}
			say("hakios: SpringBoard: wallpaper_freeze: no picture kept for this screen (%gx%g at %g): a boot at the iPhone X's screen first\n",
			    bounds.width, bounds.height, scale);
			return;
		}
	}
	if (window == NULL || !wallpaper_home_showing()) {
		if (attempt < 720) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				wallpaper_freeze_pass(attempt + 1);
			});
		}
		return;
	}
	if (wallpaper_hide_only) {
		wallpaper_put(window, NULL);
		return;
	}
	/* a screen of another class than the iPhone X's: no poster to read off the panel, the picture kept instead */
	{
		hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

		if (bounds.width != 375 || bounds.height != 812 || scale != 3.0) {
			id image = wallpaper_kept_picture(bounds.width, bounds.height, scale);

			if (image != NULL) {
				wallpaper_put(window, image);
			} else {
				say("hakios: SpringBoard: wallpaper_freeze: no picture kept for this screen: a boot at the iPhone X's first\n");
			}
			return;
		}
	}
	/* the icons out of the way until the window server has drawn the wallpaper without them */
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = SEND(id, app, "windows");
	unsigned long count = SEND(unsigned long, windows, "count");
	CFMutableArrayRef hidden = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	for (unsigned long i = 0; i < count; i++) {
		id other = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);

		/*
		 * Only the window of the icons and the dock: with SpringBoard's other windows hidden as well the screen was all
		 * black (0xff000000 in all 97 samples, 4 November), the wallpaper gone with them.
		 */
		if (strcmp(object_getClassName(other), "SBHomeScreenWindow") == 0 && !SEND(BOOL, other, "isHidden")) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(other, sel_registerName("setHidden:"), YES);
			CFArrayAppendValue(hidden, other);
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		id image = wallpaper_picture(scale);

		for (CFIndex i = 0; i < CFArrayGetCount(hidden); i++) {
			((void (*)(id, SEL, BOOL))objc_msgSend)((id)CFArrayGetValueAtIndex(hidden, i), sel_registerName("setHidden:"), NO);
		}
		CFRelease(hidden);
		if (image != NULL) {
			wallpaper_put(window, image);
		} else if (attempt < 720) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				wallpaper_freeze_pass(attempt + 1);
			});
		}
	});
}

static void
wallpaper_freeze_say(unsigned times)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		id window = wallpaper_window();

		say("hakios: SpringBoard: wallpaper_freeze: the wallpaper's window %s is %s\n", window != NULL ? object_getClassName(window) : "(none)",
		    window != NULL && objc_getAssociatedObject(window, wallpaper_frozen_key) != NULL ? "one picture" : "not frozen");
		if (times > 1) {
			wallpaper_freeze_say(times - 1);
		}
	});
}

static void
wallpaper_freeze(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "wallpaper_freeze=")) == NULL || (argument != arguments && argument[-1] != ' ') ||
	    (argument[17] != '1' && argument[17] != '2')) {
		return;
	}
	wallpaper_hide_only = argument[17] == '2';
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_freeze_pass(0);
	});
	/* (said again and again: the log of a long run keeps its beginning and its end) */
	wallpaper_freeze_say(15);
}

/*
 * The iPhone X's 375 x 812 points at 2 pixels a point (fbscale=2: the layout as it is at 3, with fewer pixels to draw):
 * UIKit has no status bar for that and shows its fallback, a red bar reading rdar://45025538; nor for this panel's own
 * 360 x 800 points at 3 (fbwidth=1080 fbheight=2400, a pixel of the picture for a pixel of the panel). The status bar of the
 * iPhone of about that width does for it, it goes by points: the fallback class answers its class methods as that
 * iPhone's does, and what is allocated of it is that iPhone's (the red bar is gone with this, 4 November; a hook on
 * +visualProviderSubclassForScreen:visualProviderInfo: alone left it).
 */
static Class status_bar_split;

static id
status_bar_fallback_alloc(id self __unused, SEL selector)
{
	static unsigned said;

	if (said++ < 2) {
		say("hakios: SpringBoard: the status bar's fallback asked for: %s it is\n", class_getName(status_bar_split));
	}
	return ((id (*)(Class, SEL))objc_msgSend)(status_bar_split, selector);
}

static id
status_bar_fallback_alloc_zone(id self __unused, SEL selector, void *zone)
{
	return ((id (*)(Class, SEL, void *))objc_msgSend)(status_bar_split, selector, zone);
}

static void
status_bar_fallback_is_split(void)
{
	Class fallback = objc_getClass("_UIStatusBarVisualProvider_Fallback");
	/* (no UIScreen here: this runs in the library's constructor, before UIKit is up -- +[UIScreen mainScreen] asserted) */
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;
	unsigned width = 1125;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "fbwidth=")) != NULL) {
		unsigned parsed = (unsigned)atoi(at + 8);
		width = (parsed != 0) ? parsed : 1080;
	}
	status_bar_split = objc_getClass(width == 1080 ? "_UIStatusBarVisualProvider_Split1080" : "_UIStatusBarVisualProvider_Split1125");
	if (fallback == NULL || status_bar_split == NULL) {
		say("hakios: SpringBoard: no status bar fallback or split provider class (%p %p)\n", (void *)fallback, (void *)status_bar_split);
		return;
	}
	/* the class methods from the split provider up to what the two have in common, the nearest last to win */
	Class chain[8];
	unsigned depth = 0, moved = 0;

	for (Class c = status_bar_split; c != NULL && depth < 8; c = class_getSuperclass(c)) {
		bool common = false;

		for (Class f = fallback; f != NULL; f = class_getSuperclass(f)) {
			common = common || f == c;
		}
		if (common) {
			say("hakios: SpringBoard: the status bar's providers have %s in common, the fallback's parent is %s\n", class_getName(c),
			    class_getName(class_getSuperclass(fallback)));
			break;
		}
		chain[depth++] = c;
	}
	while (depth-- > 0) {
		unsigned count = 0;
		Method *methods = class_copyMethodList(object_getClass(chain[depth]), &count);

		for (unsigned i = 0; i < count; i++) {
			const char *name = sel_getName(method_getName(methods[i]));

			if (strcmp(name, "load") != 0 && strcmp(name, "initialize") != 0 && strcmp(name, "alloc") != 0 && strcmp(name, "allocWithZone:") != 0) {
				class_replaceMethod(object_getClass(fallback), method_getName(methods[i]), method_getImplementation(methods[i]),
				    method_getTypeEncoding(methods[i]));
				moved++;
			}
		}
		free(methods);
	}
	class_replaceMethod(object_getClass(fallback), sel_registerName("alloc"), (IMP)status_bar_fallback_alloc, "@16@0:8");
	class_replaceMethod(object_getClass(fallback), sel_registerName("allocWithZone:"), (IMP)status_bar_fallback_alloc_zone, "@24@0:8^v16");
	say("hakios: SpringBoard: the status bar's fallback provider is %s from now on (%u class methods)\n", class_getName(status_bar_split), moved);
}


static void
wallpaper_cache(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "wallpaper_cache=1")) == NULL || (argument != arguments && argument[-1] != ' ')) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_cache_pass();
	});
}

/*
 * The switcher of running applications lays a wash of wallpaper over every card behind the front
 * one, above the dimming: -[SBAppSwitcherPageView _createOrDestroyWallpaperOverlayView] makes it,
 * PaperBoardUI fills it from the image provider of the wallpaper, and the result is drawn at about
 * fifteen per cent (the layer tree: SBWallpaperEffectView at opacity 0.1497 -> PBUIFakeBlurView ->
 * PBUIWallpaperView -> PBUISnapshotReplicaView -> a UIImageView).
 *
 * Here there is no picture of the wallpaper to put in it. The wallpaper itself is drawn live by
 * PosterBoard, in another process, and hosted into SpringBoard's layer tree; SpringBoard has no
 * bitmap of it, and nothing ever bakes one -- after three and a half minutes of an idle phone
 * /var/mobile/Library holds sixty directories and not one of them is PaperBoard, PosterBoard or
 * Wallpaper. So the provider hands over a placeholder: 846 x 1827 pixels of one colour,
 * (179, 77, 179), which CoreAnimation compresses to ASTC and draws over the two cards on the left
 * at 14.9 per cent. That is what made them purple instead of merely dimmed.
 *
 * The dimming itself is right and stays: two draws of a flat black at 11.4 per cent, which is the
 * shadow one expects to see. Only the wash is left out, because a wash of a colour that is not the
 * wallpaper's is worse than no wash at all. When something here can give PaperBoardUI a real
 * picture of the wallpaper, this hook is what should go -- and until then switcher_wallpaper=1
 * among the boot-args puts it back as Darwin asks for it, so that whoever works on the wallpaper can
 * see at once whether their picture arrives, without rebuilding an image to find out.
 */
static void (*original_switcher_wallpaper_overlay)(id self, SEL selector);

static void
switcher_wallpaper_overlay(id self, SEL selector)
{
	static int wanted = -1;         /* boot-arg switcher_wallpaper=1: have it back, placeholder and all */
	static unsigned told;

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "switcher_wallpaper=1")) != NULL && (at == args || at[-1] == ' ');
	}
	if (told++ == 0) {
		say("hakios: the switcher's wash of wallpaper is %s\n", wanted ?
		    "drawn as Darwin asks (switcher_wallpaper=1)" : "left out: there is no picture of the wallpaper for it");
	}
	if (wanted) {
		original_switcher_wallpaper_overlay(self, selector);
	}
}

/*
 * r434/r436/r437/r442: 消除 InCallService 通话界面底层粉色占位背景（PaperBoardUI 无静态壁纸快照时吐出的 846x1827 RGB(179,77,179) 纯粉紫块），
 * 并升级为 100% 苹果原版暗调透光磨砂（UIVisualEffectView + UIBlurEffectStyleSystemMaterialDark = 17），做到：
 *   1. 第 0 帧即零粉色：Hook PBUIWallpaperEffectViewBase 的 initWithWallpaperPresenter:variant:transformOptions:、
 *      willMoveToWindow:、didMoveToWindow、setStyle:、setWallpaperStyle:、_configureViews、_configureFromScratch、layoutSubviews，
 *      出生瞬间（window == nil）即隐藏粉紫子层，绝不让首帧把 RGB(179,77,179) 提交给 CoreAnimation；
 *   2. 退后台再点绿条/图标重进永不返粉：实证 r440 L6590->L6595 绿条重进走 SBInCallTransientOverlayViewController /
 *      SBDeviceApplicationSceneView（不在 RemoteAlert 窗口内），故在 voice_call_state != 0 期间仅排除 SBWallpaperWindow / Poster
 *      桌面壁纸主窗口，放开其余 PBUIWallpaperEffectViewBase 及 SBInCallTransientOverlayViewController / SBRemoteTransientOverlayViewController；
 *   3. 真正原版暗调透光磨砂：将容器置 clearColor + opaque=NO 透出背后真实桌面/PosterBoard 动态壁纸，底层单例插入原生全屏
 *      UIVisualEffectView(UIBlurEffectStyleSystemMaterialDark = 17, tag=0x484B424C) + 轻柔暗调遮罩 (alpha=0.28)；
 *      非通话态自动隐藏我方磨砂层，100% 零魔改 InCallService UI，零影响桌面壁纸与多任务！
 */
#define HAKIOS_INCALL_BLUR_TAG 0x484B424CL

typedef struct {
	double x, y, w, h;
} sb_rect_t;

static void (*g_orig_pbui_fakeblur_did_move)(id, SEL) = NULL;
static id (*g_orig_pbui_wall_eff_init)(id, SEL, id, long, unsigned long long) = NULL;
static void (*g_orig_pbui_wall_eff_will_move)(id, SEL, id) = NULL;
static void (*g_orig_pbui_wall_eff_did_move)(id, SEL) = NULL;
static void (*g_orig_pbui_wall_eff_set_style)(id, SEL, long) = NULL;
static void (*g_orig_pbui_wall_eff_set_wstyle)(id, SEL, long) = NULL;
static void (*g_orig_pbui_wall_eff_layout)(id, SEL) = NULL;
static void (*g_orig_pbui_wall_eff_cfg_views)(id, SEL) = NULL;
static void (*g_orig_pbui_wall_eff_cfg_scratch)(id, SEL) = NULL;
static void (*g_orig_transient_wall_eff_layout)(id, SEL) = NULL;
static void (*g_orig_rto_cfg_wall_eff)(id, SEL, id) = NULL;
static void (*g_orig_rto_view_will_appear)(id, SEL, BOOL) = NULL;
static void (*g_orig_incall_to_view_will_appear)(id, SEL, BOOL) = NULL;
static void (*g_orig_incall_to_view_did_layout)(id, SEL) = NULL;
static int g_sb_pbui_fakeblur_hooked = 0;
static int g_sb_pbui_wall_eff_init_hooked = 0;
static int g_sb_pbui_wall_eff_will_move_hooked = 0;
static int g_sb_pbui_wall_eff_did_move_hooked = 0;
static int g_sb_pbui_wall_eff_set_style_hooked = 0;
static int g_sb_pbui_wall_eff_set_wstyle_hooked = 0;
static int g_sb_pbui_wall_eff_layout_hooked = 0;
static int g_sb_pbui_wall_eff_cfg_views_hooked = 0;
static int g_sb_pbui_wall_eff_cfg_scratch_hooked = 0;
static int g_sb_transient_wall_eff_hooked = 0;
static int g_sb_rto_cfg_wall_eff_hooked = 0;
static int g_sb_rto_will_appear_hooked = 0;
static int g_sb_incall_to_will_appear_hooked = 0;
static int g_sb_incall_to_did_layout_hooked = 0;
/* r447: 原子缓存通话态 + 脏标，99% 非通话态下 14 个壁纸钩子 <2ns 零 sysctl / 零 subviews 遍历直接短路 */
static volatile int g_sb_cached_voice_state = 0;
static volatile int g_sb_frost_dirty = 0;

static inline int
sb_refresh_voice_call_state(void)
{
	int st = sysctl_int("kern.hakios.voice_call_state");
	__atomic_store_n(&g_sb_cached_voice_state, st, __ATOMIC_RELEASE);
	return st;
}

static BOOL
sb_view_is_protected_wallpaper_window(id view)
{
	if (view == nil) return NO;
	SEL sWin = sel_registerName("window");
	if (class_respondsToSelector(object_getClass(view), sWin)) {
		id win = ((id (*)(id, SEL))objc_msgSend)(view, sWin);
		if (win != nil) {
			const char *wcn = class_getName(object_getClass(win));
			if (wcn && (strstr(wcn, "WallpaperWindow") != NULL ||
			    strstr(wcn, "Poster") != NULL ||
			    strstr(wcn, "CoverSheet") != NULL)) {
				return YES;
			}
		}
	}
	return NO;
}

static BOOL
sb_view_should_frost_for_call(id view)
{
	if (view == nil) return NO;
	if (sb_view_is_protected_wallpaper_window(view)) return NO;
	/* 通话活跃期间（含第 0 帧 window==nil 及绿条重进的 SBInCallTransientOverlay/SBSceneView）均启用原版暗调磨砂 */
	return YES;
}

static int
sb_hide_subviews_except_blur(id view, int depth)
{
	if (view == nil || depth <= 0) return 0;
	Class cls = object_getClass(view);
	if (!class_respondsToSelector(cls, sel_registerName("subviews"))) return 0;
	id subviews = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("subviews"));
	if (subviews == nil) return 0;
	unsigned long cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(subviews, sel_registerName("count"));
	SEL sSetHidden = sel_registerName("setHidden:");
	SEL sSetAlpha = sel_registerName("setAlpha:");
	SEL sTag = sel_registerName("tag");
	int hidden_cnt = 0;
	for (unsigned long i = 0; i < cnt; i++) {
		id sv = ((id (*)(id, SEL, unsigned long))objc_msgSend)(subviews, sel_registerName("objectAtIndex:"), i);
		if (sv == nil) continue;
		Class svCls = object_getClass(sv);
		if (class_respondsToSelector(svCls, sTag)) {
			long t = ((long (*)(id, SEL))objc_msgSend)(sv, sTag);
			if (t == HAKIOS_INCALL_BLUR_TAG) {
				continue;
			}
		}
		if (class_respondsToSelector(svCls, sSetHidden)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(sv, sSetHidden, YES);
			hidden_cnt++;
		}
		if (class_respondsToSelector(svCls, sSetAlpha)) {
			((void (*)(id, SEL, double))objc_msgSend)(sv, sSetAlpha, 0.0);
		}
		hidden_cnt += sb_hide_subviews_except_blur(sv, depth - 1);
	}
	return hidden_cnt;
}

static void
sb_set_clear_container(id view)
{
	if (view == nil) return;
	Class cls = object_getClass(view);
	Class uiColorCls = objc_getClass("UIColor");
	if (uiColorCls && class_respondsToSelector(cls, sel_registerName("setBackgroundColor:"))) {
		id clearBg = ((id (*)(Class, SEL))objc_msgSend)(uiColorCls, sel_registerName("clearColor"));
		if (clearBg != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("setBackgroundColor:"), clearBg);
		}
	}
	if (class_respondsToSelector(cls, sel_registerName("setOpaque:"))) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setOpaque:"), NO);
	}
	if (class_respondsToSelector(cls, sel_registerName("setAlpha:"))) {
		((void (*)(id, SEL, double))objc_msgSend)(view, sel_registerName("setAlpha:"), 1.0);
	}
	if (class_respondsToSelector(cls, sel_registerName("setHidden:"))) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setHidden:"), NO);
	}
}

static void
sb_ensure_native_frosted_blur_subview(id container, BOOL visible)
{
	if (container == nil) return;
	Class cls = object_getClass(container);
	if (!class_respondsToSelector(cls, sel_registerName("viewWithTag:"))) return;
	id blurView = ((id (*)(id, SEL, long))objc_msgSend)(container, sel_registerName("viewWithTag:"), HAKIOS_INCALL_BLUR_TAG);
	if (!visible) {
		if (blurView != nil && class_respondsToSelector(object_getClass(blurView), sel_registerName("setHidden:"))) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(blurView, sel_registerName("setHidden:"), YES);
		}
		return;
	}
	sb_rect_t b = { 0.0, 0.0, 0.0, 0.0 };
	if (class_respondsToSelector(cls, sel_registerName("bounds"))) {
		b = ((sb_rect_t (*)(id, SEL))objc_msgSend)(container, sel_registerName("bounds"));
	}
	if (blurView == nil) {
		Class blurEffCls = objc_getClass("UIBlurEffect");
		Class vevCls = objc_getClass("UIVisualEffectView");
		if (blurEffCls && vevCls) {
			/* UIBlurEffectStyleSystemMaterialDark = 17: 苹果原版暗调透光实时高斯磨砂 */
			id eff = ((id (*)(Class, SEL, long))objc_msgSend)(blurEffCls, sel_registerName("effectWithStyle:"), 17L);
			if (eff != nil) {
				id allocObj = ((id (*)(Class, SEL))objc_msgSend)(vevCls, sel_registerName("alloc"));
				id created = ((id (*)(id, SEL, id))objc_msgSend)(allocObj, sel_registerName("initWithEffect:"), eff);
				if (created != nil) {
					Class bvCls = object_getClass(created);
					if (class_respondsToSelector(bvCls, sel_registerName("setTag:"))) {
						((void (*)(id, SEL, long))objc_msgSend)(created, sel_registerName("setTag:"), HAKIOS_INCALL_BLUR_TAG);
					}
					if (class_respondsToSelector(bvCls, sel_registerName("setUserInteractionEnabled:"))) {
						((void (*)(id, SEL, BOOL))objc_msgSend)(created, sel_registerName("setUserInteractionEnabled:"), NO);
					}
					if (class_respondsToSelector(bvCls, sel_registerName("setAutoresizingMask:"))) {
						/* UIViewAutoresizingFlexibleWidth (2) | FlexibleHeight (16) = 18 */
						((void (*)(id, SEL, unsigned long))objc_msgSend)(created, sel_registerName("setAutoresizingMask:"), 18UL);
					}
					if (class_respondsToSelector(bvCls, sel_registerName("setFrame:"))) {
						((void (*)(id, SEL, sb_rect_t))objc_msgSend)(created, sel_registerName("setFrame:"), b);
					}
					/* 在 contentView 叠一层极轻深色柔光遮罩，保证背后纯白/彩色画面均有原版通透高对比度 */
					Class uiColorCls = objc_getClass("UIColor");
					if (uiColorCls && class_respondsToSelector(bvCls, sel_registerName("contentView"))) {
						id cv = ((id (*)(id, SEL))objc_msgSend)(created, sel_registerName("contentView"));
						if (cv != nil && class_respondsToSelector(object_getClass(cv), sel_registerName("setBackgroundColor:"))) {
							id tint = ((id (*)(Class, SEL, double, double, double, double))objc_msgSend)(
							    uiColorCls, sel_registerName("colorWithRed:green:blue:alpha:"), 0.05, 0.06, 0.09, 0.28);
							if (tint != nil) {
								((void (*)(id, SEL, id))objc_msgSend)(cv, sel_registerName("setBackgroundColor:"), tint);
							}
						}
					}
					if (class_respondsToSelector(cls, sel_registerName("insertSubview:atIndex:"))) {
						((void (*)(id, SEL, id, long))objc_msgSend)(container, sel_registerName("insertSubview:atIndex:"), created, 0L);
					} else if (class_respondsToSelector(cls, sel_registerName("addSubview:"))) {
						((void (*)(id, SEL, id))objc_msgSend)(container, sel_registerName("addSubview:"), created);
					}
					blurView = created;
					/* MRC: container 已 retain，释放本地所有权 */
					((void (*)(id, SEL))objc_msgSend)(created, sel_registerName("release"));
				}
			}
		}
	}
	if (blurView != nil) {
		Class bvCls = object_getClass(blurView);
		if (b.w > 0.0 && b.h > 0.0 && class_respondsToSelector(bvCls, sel_registerName("setFrame:"))) {
			((void (*)(id, SEL, sb_rect_t))objc_msgSend)(blurView, sel_registerName("setFrame:"), b);
		}
		if (class_respondsToSelector(bvCls, sel_registerName("setHidden:"))) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(blurView, sel_registerName("setHidden:"), NO);
		}
		if (class_respondsToSelector(bvCls, sel_registerName("setAlpha:"))) {
			((void (*)(id, SEL, double))objc_msgSend)(blurView, sel_registerName("setAlpha:"), 1.0);
		}
		if (class_respondsToSelector(cls, sel_registerName("sendSubviewToBack:"))) {
			((void (*)(id, SEL, id))objc_msgSend)(container, sel_registerName("sendSubviewToBack:"), blurView);
		}
	}
}

static void
sb_apply_incall_frosted_backdrop(id effView, const char *why)
{
	if (effView == nil) return;
	__atomic_store_n(&g_sb_frost_dirty, 1, __ATOMIC_RELEASE);
	sb_set_clear_container(effView);
	int hidden_cnt = sb_hide_subviews_except_blur(effView, 6);
	sb_ensure_native_frosted_blur_subview(effView, YES);
	/* 若父级是 SBTransientOverlayWallpaperEffectView / _UIDirectionalRotationView，保持透明透光不挡磨砂 */
	SEL sSuper = sel_registerName("superview");
	id cur = effView;
	for (int d = 0; d < 3 && cur != nil; d++) {
		if (!class_respondsToSelector(object_getClass(cur), sSuper)) break;
		id sup = ((id (*)(id, SEL))objc_msgSend)(cur, sSuper);
		if (sup == nil) break;
		const char *scn = class_getName(object_getClass(sup));
		if (scn && (strstr(scn, "SBTransientOverlayWallpaperEffectView") != NULL ||
		    strstr(scn, "_UIDirectionalRotationView") != NULL)) {
			sb_set_clear_container(sup);
		}
		cur = sup;
	}
	static int s_log_cnt = 0;
	if (s_log_cnt < 8) {
		s_log_cnt++;
		say("hakios: SpringBoard: applied native frosted dark blur (SystemMaterialDark) replacing pink placeholder (cls=%s via=%s hidden_sub=%d)\n",
		    class_getName(object_getClass(effView)), why ? why : "?", hidden_cnt);
	}
}

static void
sb_sync_wall_eff_for_call_state(id effView, const char *why, BOOL forceRefresh)
{
	if (effView == nil) return;
	int st;
	if (forceRefresh) {
		st = sb_refresh_voice_call_state();
		if (st == 0 && __atomic_load_n(&g_sb_frost_dirty, __ATOMIC_ACQUIRE) == 0) {
			return;
		}
	} else {
		st = __atomic_load_n(&g_sb_cached_voice_state, __ATOMIC_ACQUIRE);
		if (st == 0 && __atomic_load_n(&g_sb_frost_dirty, __ATOMIC_ACQUIRE) == 0) {
			/* 99% 非通话态滑屏/多任务/开 App 零 sysctl、零 objc_msgSend、零 subviews 遍历极速短路 */
			return;
		}
		/* 处于通话或挂断清理窗口时同步最新内核态，防陈旧缓存 */
		st = sb_refresh_voice_call_state();
	}
	if (st != 0 && sb_view_should_frost_for_call(effView)) {
		sb_apply_incall_frosted_backdrop(effView, why);
	} else if (__atomic_load_n(&g_sb_frost_dirty, __ATOMIC_ACQUIRE) != 0) {
		/* 非通话态若该视图被复用，立即隐藏我方磨砂层，绝不影响桌面/锁屏/多任务 */
		sb_ensure_native_frosted_blur_subview(effView, NO);
	}
}

static void
sb_call_super_void(id self, SEL _cmd, const char *clsName)
{
	Class cls = objc_getClass(clsName);
	Class supCls = cls ? class_getSuperclass(cls) : Nil;
	if (supCls != Nil && class_respondsToSelector(supCls, _cmd)) {
		struct objc_super sup = { self, supCls };
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
	}
}

static void
sb_pbui_fakeblur_did_move_hook(id self, SEL _cmd)
{
	if (g_orig_pbui_fakeblur_did_move) {
		g_orig_pbui_fakeblur_did_move(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "PBUIFakeBlurView");
	}
	if (__atomic_load_n(&g_sb_cached_voice_state, __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	if (sb_refresh_voice_call_state() != 0 && sb_view_should_frost_for_call(self)) {
		if (class_respondsToSelector(object_getClass(self), sel_registerName("setHidden:"))) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setHidden:"), YES);
		}
		if (class_respondsToSelector(object_getClass(self), sel_registerName("setAlpha:"))) {
			((void (*)(id, SEL, double))objc_msgSend)(self, sel_registerName("setAlpha:"), 0.0);
		}
	}
}

static id
sb_pbui_wall_eff_init_hook(id self, SEL _cmd, id presenter, long variant, unsigned long long transformOpts)
{
	id res = g_orig_pbui_wall_eff_init ? g_orig_pbui_wall_eff_init(self, _cmd, presenter, variant, transformOpts) : self;
	if (res != nil) {
		/* 低频首帧创建：主动刷新一次内核通话态，保证来电/去电第 0 帧 100% 永不漏粉 */
		sb_sync_wall_eff_for_call_state(res, "PBUIWallpaperEffectViewBase.init", YES);
	}
	return res;
}

static void
sb_pbui_wall_eff_will_move_hook(id self, SEL _cmd, id newWin)
{
	if (g_orig_pbui_wall_eff_will_move) {
		g_orig_pbui_wall_eff_will_move(self, _cmd, newWin);
	} else {
		Class cls = objc_getClass("PBUIWallpaperEffectViewBase");
		Class supCls = cls ? class_getSuperclass(cls) : Nil;
		if (supCls != Nil && class_respondsToSelector(supCls, _cmd)) {
			struct objc_super sup = { self, supCls };
			((void (*)(struct objc_super *, SEL, id))objc_msgSendSuper)(&sup, _cmd, newWin);
		}
	}
	if (newWin != nil) {
		int st = __atomic_load_n(&g_sb_cached_voice_state, __ATOMIC_ACQUIRE);
		int dirty = __atomic_load_n(&g_sb_frost_dirty, __ATOMIC_ACQUIRE);
		if (st == 0 && dirty == 0) return;
		st = sb_refresh_voice_call_state();
		const char *wcn = class_getName(object_getClass(newWin));
		BOOL isProt = (wcn && (strstr(wcn, "WallpaperWindow") != NULL ||
		    strstr(wcn, "Poster") != NULL || strstr(wcn, "CoverSheet") != NULL));
		if (!isProt && st != 0) {
			sb_apply_incall_frosted_backdrop(self, "PBUIWallpaperEffectViewBase.willMoveToWindow");
		} else if (st == 0 && dirty != 0) {
			sb_ensure_native_frosted_blur_subview(self, NO);
		}
	}
}

static void
sb_pbui_wall_eff_did_move_hook(id self, SEL _cmd)
{
	if (g_orig_pbui_wall_eff_did_move) {
		g_orig_pbui_wall_eff_did_move(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "PBUIWallpaperEffectViewBase");
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase.didMoveToWindow", NO);
}

static void
sb_pbui_wall_eff_set_style_hook(id self, SEL _cmd, long style)
{
	if (g_orig_pbui_wall_eff_set_style) {
		g_orig_pbui_wall_eff_set_style(self, _cmd, style);
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase.setStyle", NO);
}

static void
sb_pbui_wall_eff_set_wstyle_hook(id self, SEL _cmd, long style)
{
	if (g_orig_pbui_wall_eff_set_wstyle) {
		g_orig_pbui_wall_eff_set_wstyle(self, _cmd, style);
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase.setWallpaperStyle", NO);
}

static void
sb_pbui_wall_eff_layout_hook(id self, SEL _cmd)
{
	if (g_orig_pbui_wall_eff_layout) {
		g_orig_pbui_wall_eff_layout(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "PBUIWallpaperEffectViewBase");
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase.layoutSubviews", NO);
}

static void
sb_pbui_wall_eff_cfg_views_hook(id self, SEL _cmd)
{
	if (g_orig_pbui_wall_eff_cfg_views) {
		g_orig_pbui_wall_eff_cfg_views(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "PBUIWallpaperEffectViewBase");
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase._configureViews", NO);
}

static void
sb_pbui_wall_eff_cfg_scratch_hook(id self, SEL _cmd)
{
	if (g_orig_pbui_wall_eff_cfg_scratch) {
		g_orig_pbui_wall_eff_cfg_scratch(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "PBUIWallpaperEffectViewBase");
	}
	sb_sync_wall_eff_for_call_state(self, "PBUIWallpaperEffectViewBase._configureFromScratch", NO);
}

static void
sb_transient_wall_eff_layout_hook(id self, SEL _cmd)
{
	if (g_orig_transient_wall_eff_layout) {
		g_orig_transient_wall_eff_layout(self, _cmd);
	} else {
		sb_call_super_void(self, _cmd, "SBTransientOverlayWallpaperEffectView");
	}
	sb_sync_wall_eff_for_call_state(self, "SBTransientOverlayWallpaperEffectView.layoutSubviews", NO);
}

static void
sb_frost_vc_wallpaper_ivars(id vc, const char *why, BOOL forceRefresh)
{
	if (vc == nil) return;
	int st = forceRefresh ? sb_refresh_voice_call_state() : __atomic_load_n(&g_sb_cached_voice_state, __ATOMIC_ACQUIRE);
	if (st == 0) return;
	if (!forceRefresh) {
		st = sb_refresh_voice_call_state();
		if (st == 0) return;
	}
	Class cls = object_getClass(vc);
	static const char *const ivarNames[] = {
		"_wallpaperEffectView", "_existingSceneBackgroundView", "_proxySceneBackgroundView", NULL
	};
	for (int i = 0; ivarNames[i] != NULL; i++) {
		Ivar iv = class_getInstanceVariable(cls, ivarNames[i]);
		if (iv) {
			id v = object_getIvar(vc, iv);
			if (v != nil) {
				sb_apply_incall_frosted_backdrop(v, why);
			}
		}
	}
}

static void
sb_rto_cfg_wall_eff_hook(id self, SEL _cmd, id animSettings)
{
	if (g_orig_rto_cfg_wall_eff) {
		g_orig_rto_cfg_wall_eff(self, _cmd, animSettings);
	}
	sb_frost_vc_wallpaper_ivars(self, "SBRemoteTransientOverlayViewController._configureWallpaperEffectView", YES);
}

static void
sb_rto_view_will_appear_hook(id self, SEL _cmd, BOOL animated)
{
	if (g_orig_rto_view_will_appear) {
		g_orig_rto_view_will_appear(self, _cmd, animated);
	}
	sb_frost_vc_wallpaper_ivars(self, "SBRemoteTransientOverlayViewController.viewWillAppear", YES);
}

static void
sb_incall_to_view_will_appear_hook(id self, SEL _cmd, BOOL animated)
{
	if (g_orig_incall_to_view_will_appear) {
		g_orig_incall_to_view_will_appear(self, _cmd, animated);
	}
	sb_frost_vc_wallpaper_ivars(self, "SBInCallTransientOverlayViewController.viewWillAppear", YES);
}

static void
sb_incall_to_view_did_layout_hook(id self, SEL _cmd)
{
	if (g_orig_incall_to_view_did_layout) {
		g_orig_incall_to_view_did_layout(self, _cmd);
	}
	sb_frost_vc_wallpaper_ivars(self, "SBInCallTransientOverlayViewController.viewDidLayoutSubviews", NO);
}

static Method
sb_find_own_method(Class cls, SEL sel)
{
	if (!cls || !sel) return NULL;
	unsigned int mc = 0;
	Method *ms = class_copyMethodList(cls, &mc);
	Method found = NULL;
	if (ms) {
		for (unsigned int i = 0; i < mc; i++) {
			if (method_getName(ms[i]) == sel) {
				found = ms[i];
				break;
			}
		}
		free(ms);
	}
	return found;
}

static int
sb_hook_own_void(Class cls, const char *selName, IMP replacement, void (**origOut)(id, SEL), int *armedFlag, BOOL allowAdd)
{
	if (!cls || !armedFlag || *armedFlag) return 0;
	SEL sel = sel_registerName(selName);
	Method own = sb_find_own_method(cls, sel);
	if (own) {
		if (origOut) *origOut = (void (*)(id, SEL))method_setImplementation(own, replacement);
		else (void)method_setImplementation(own, replacement);
		*armedFlag = 1;
		return 1;
	}
	if (allowAdd && class_addMethod(cls, sel, replacement, "v@:")) {
		*armedFlag = 1;
		return 1;
	}
	return 0;
}

static void
sb_arm_incall_wallpaper_fix(void)
{
	int hooked = 0;
	Class fbCls = objc_getClass("PBUIFakeBlurView");
	if (fbCls) {
		hooked += sb_hook_own_void(fbCls, "didMoveToWindow", (IMP)sb_pbui_fakeblur_did_move_hook,
		    &g_orig_pbui_fakeblur_did_move, &g_sb_pbui_fakeblur_hooked, YES);
	}
	Class baseCls = objc_getClass("PBUIWallpaperEffectViewBase");
	if (baseCls) {
		if (!g_sb_pbui_wall_eff_init_hooked) {
			Method mi = sb_find_own_method(baseCls, sel_registerName("initWithWallpaperPresenter:variant:transformOptions:"));
			if (mi) {
				g_orig_pbui_wall_eff_init = (id (*)(id, SEL, id, long, unsigned long long))method_setImplementation(mi, (IMP)sb_pbui_wall_eff_init_hook);
				g_sb_pbui_wall_eff_init_hooked = 1;
				hooked++;
			}
		}
		if (!g_sb_pbui_wall_eff_will_move_hooked) {
			SEL sWm = sel_registerName("willMoveToWindow:");
			Method mwm = sb_find_own_method(baseCls, sWm);
			if (mwm) {
				g_orig_pbui_wall_eff_will_move = (void (*)(id, SEL, id))method_setImplementation(mwm, (IMP)sb_pbui_wall_eff_will_move_hook);
				g_sb_pbui_wall_eff_will_move_hooked = 1;
				hooked++;
			} else if (class_addMethod(baseCls, sWm, (IMP)sb_pbui_wall_eff_will_move_hook, "v@:@")) {
				g_sb_pbui_wall_eff_will_move_hooked = 1;
				hooked++;
			}
		}
		hooked += sb_hook_own_void(baseCls, "didMoveToWindow", (IMP)sb_pbui_wall_eff_did_move_hook,
		    &g_orig_pbui_wall_eff_did_move, &g_sb_pbui_wall_eff_did_move_hooked, YES);
		if (!g_sb_pbui_wall_eff_set_style_hooked) {
			Method ms = sb_find_own_method(baseCls, sel_registerName("setStyle:"));
			if (ms) {
				g_orig_pbui_wall_eff_set_style = (void (*)(id, SEL, long))method_setImplementation(ms, (IMP)sb_pbui_wall_eff_set_style_hook);
				g_sb_pbui_wall_eff_set_style_hooked = 1;
				hooked++;
			}
		}
		if (!g_sb_pbui_wall_eff_set_wstyle_hooked) {
			Method mws = sb_find_own_method(baseCls, sel_registerName("setWallpaperStyle:"));
			if (mws) {
				g_orig_pbui_wall_eff_set_wstyle = (void (*)(id, SEL, long))method_setImplementation(mws, (IMP)sb_pbui_wall_eff_set_wstyle_hook);
				g_sb_pbui_wall_eff_set_wstyle_hooked = 1;
				hooked++;
			}
		}
		hooked += sb_hook_own_void(baseCls, "layoutSubviews", (IMP)sb_pbui_wall_eff_layout_hook,
		    &g_orig_pbui_wall_eff_layout, &g_sb_pbui_wall_eff_layout_hooked, YES);
		hooked += sb_hook_own_void(baseCls, "_configureViews", (IMP)sb_pbui_wall_eff_cfg_views_hook,
		    &g_orig_pbui_wall_eff_cfg_views, &g_sb_pbui_wall_eff_cfg_views_hooked, NO);
		hooked += sb_hook_own_void(baseCls, "_configureFromScratch", (IMP)sb_pbui_wall_eff_cfg_scratch_hook,
		    &g_orig_pbui_wall_eff_cfg_scratch, &g_sb_pbui_wall_eff_cfg_scratch_hooked, NO);
	}
	Class toCls = objc_getClass("SBTransientOverlayWallpaperEffectView");
	if (toCls) {
		hooked += sb_hook_own_void(toCls, "layoutSubviews", (IMP)sb_transient_wall_eff_layout_hook,
		    &g_orig_transient_wall_eff_layout, &g_sb_transient_wall_eff_hooked, YES);
	}
	Class rtoCls = objc_getClass("SBRemoteTransientOverlayViewController");
	if (rtoCls) {
		if (!g_sb_rto_cfg_wall_eff_hooked) {
			Method m = sb_find_own_method(rtoCls, sel_registerName("_configureWallpaperEffectViewWithAnimationSettings:"));
			if (m) {
				g_orig_rto_cfg_wall_eff = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)sb_rto_cfg_wall_eff_hook);
				g_sb_rto_cfg_wall_eff_hooked = 1;
				hooked++;
			}
		}
		if (!g_sb_rto_will_appear_hooked) {
			Method ma = sb_find_own_method(rtoCls, sel_registerName("viewWillAppear:"));
			if (ma) {
				g_orig_rto_view_will_appear = (void (*)(id, SEL, BOOL))method_setImplementation(ma, (IMP)sb_rto_view_will_appear_hook);
				g_sb_rto_will_appear_hooked = 1;
				hooked++;
			}
		}
	}
	Class icCls = objc_getClass("SBInCallTransientOverlayViewController");
	if (icCls) {
		if (!g_sb_incall_to_will_appear_hooked) {
			Method ma = sb_find_own_method(icCls, sel_registerName("viewWillAppear:"));
			if (ma) {
				g_orig_incall_to_view_will_appear = (void (*)(id, SEL, BOOL))method_setImplementation(ma, (IMP)sb_incall_to_view_will_appear_hook);
				g_sb_incall_to_will_appear_hooked = 1;
				hooked++;
			}
		}
		hooked += sb_hook_own_void(icCls, "viewDidLayoutSubviews", (IMP)sb_incall_to_view_did_layout_hook,
		    &g_orig_incall_to_view_did_layout, &g_sb_incall_to_did_layout_hooked, NO);
	}
	if (hooked > 0) {
		say("hakios: SpringBoard: armed in-call native frosted dark blur shield v4 (hooks=%d, 0-frame + reentry)\n", hooked);
	}
}

static void
layer_filter(id filter, const char *what, int depth)
{
	static const char *const inputs[] = { "inputColorMatrix", "inputRadius", "inputAmount", "inputColor", "inputAngle",
		                              "inputPremultipliedValues", "inputNormalizeEdges", "inputReversed" };
	char line[1024];
	size_t n;

	if (!class_respondsToSelector(object_getClass(filter), sel_registerName("type"))) {
		say("hakios: layers%s: %*s  %s %s\n", layers_of, 2 * depth, "", what, text_of(filter));     /* a name alone */
		return;
	}
	n = (size_t)snprintf(line, sizeof(line), "%s %s \"%s\"%s", what, text_of(SEND(id, filter, "type")),
	    text_of(SEND(id, filter, "name")), SEND(BOOL, filter, "isEnabled") ? "" : " (disabled)");
	for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]) && n < sizeof(line); i++) {
		id key = SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, inputs[i]);
		id value = SEND1(id, filter, "valueForKey:", id, key);
		float m[20];

		if (value == NULL) {
			continue;
		}
		if (i == 0 && class_respondsToSelector(object_getClass(value), sel_registerName("CAColorMatrixValue"))) {
			SEND1(void, value, "getValue:", void *, m);
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s [%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g | "
			    "%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g]", inputs[i], m[0], m[1], m[2], m[3], m[4], m[5], m[6],
			    m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], m[16], m[17], m[18], m[19]);
		} else {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s %s", inputs[i], text_of(value));
		}
	}
	say("hakios: layers%s: %*s  %s\n", layers_of, 2 * depth, "", line);
}

static void
layer_line(id layer, const char *role, int depth)
{
	struct { double x, y, w, h; } frame = SEND(typeof(frame), layer, "frame");
	const char *class_name = object_getClassName(layer);
	id contents = SEND(id, layer, "contents"), filters = SEND(id, layer, "filters"), mask = SEND(id, layer, "mask");
	id compositing = SEND(id, layer, "compositingFilter"), sublayers = SEND(id, layer, "sublayers");
	id background = SEND(id, layer, "backgroundFilters");
	void *colour = SEND(void *, layer, "backgroundColor");
	char more[1024] = "";
	size_t n = 0;

	if (SEND(BOOL, layer, "isHidden")) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HIDDEN");
	}
	if (contents != NULL) {
		id text = (id)CFCopyDescription((CFTypeRef)contents);
		const char *from = text_of(text);
		char flat[300];
		size_t k = 0;

		/*
		 * What a CGImage says about itself runs over several lines -- its colour space, how big
		 * it is, how its pixels are laid out -- and all of that is worth having on the one line,
		 * because the size and the colour space are the first things to look at when a picture
		 * comes out wrong. Every run of spaces and newlines becomes one space.
		 */
		while (from != NULL && *from != 0 && k + 1 < sizeof(flat)) {
			if (*from == ' ' || *from == '\n' || *from == '\t' || *from == '\r') {
				if (k > 0 && flat[k - 1] != ' ') {
					flat[k++] = ' ';
				}
				from++;
				continue;
			}
			flat[k++] = *from++;
		}
		flat[k] = 0;
		n += (size_t)snprintf(more + n, sizeof(more) - n, " contents %s", flat);
		CFRelease((CFTypeRef)text);
	}
	if (contents != NULL && class_respondsToSelector(object_getClass(layer), sel_registerName("contentsMultiplyColor")) &&
	    SEND(void *, layer, "contentsMultiplyColor") != NULL) {
		id text = (id)CFCopyDescription(SEND(void *, layer, "contentsMultiplyColor"));
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " times %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (colour != NULL) {
		id text = (id)CFCopyDescription(colour);
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " colour %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (strcmp(class_name, "CAPortalLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " PORTAL of %p%s%s", (void *)SEND(id, layer, "sourceLayer"),
		    SEND(BOOL, layer, "hidesSourceLayer") ? " (hides it)" : "", SEND(BOOL, layer, "matchesOpacity") ? " (its opacity)" : "");
	} else if (strcmp(class_name, "CABackdropLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " BACKDROP group \"%s\" scale %g%s", text_of(SEND(id, layer, "groupName")),
		    SEND(double, layer, "scale"), SEND(BOOL, layer, "captureOnly") ? " (capture only)" : "");
	} else if (strcmp(class_name, "CAGradientLayer") == 0) {
		struct { double x, y; } from = SEND(typeof(from), layer, "startPoint"), to = SEND(typeof(to), layer, "endPoint");
		id colours = SEND(id, layer, "colors");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " GRADIENT %s from %g,%g to %g,%g at %.40s:", text_of(SEND(id, layer, "type")),
		    from.x, from.y, to.x, to.y, text_of(SEND(id, layer, "locations")));
		for (long i = 0; colours != NULL && i < SEND(long, colours, "count") && n < sizeof(more); i++) {
			id text = (id)CFCopyDescription((CFTypeRef)SEND1(id, colours, "objectAtIndex:", long, i));
			const char *numbers = strstr(text_of(text), "( ");

			n += (size_t)snprintf(more + n, sizeof(more) - n, " %.30s", numbers ? numbers : "?");
			CFRelease((CFTypeRef)text);
		}
	} else if (strcmp(class_name, "CAShapeLayer") == 0) {
		void *stroke = SEND(void *, layer, "strokeColor"), *fill = SEND(void *, layer, "fillColor");
		id text_stroke = stroke ? (id)CFCopyDescription(stroke) : NULL, text_fill = fill ? (id)CFCopyDescription(fill) : NULL;
		const char *ns = text_stroke ? strstr(text_of(text_stroke), "( ") : NULL, *nf = text_fill ? strstr(text_of(text_fill), "( ") : NULL;

		n += (size_t)snprintf(more + n, sizeof(more) - n, " SHAPE line %g stroke %.30s fill %.30s ends %g-%g", SEND(double, layer,
		    "lineWidth"), ns ? ns : "-", nf ? nf : "-", SEND(double, layer, "strokeStart"), SEND(double, layer, "strokeEnd"));
		if (text_stroke != NULL) {
			CFRelease((CFTypeRef)text_stroke);
		}
		if (text_fill != NULL) {
			CFRelease((CFTypeRef)text_fill);
		}
	} else if (strcmp(class_name, "CALayerHost") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HOST of context %#x%s%s", SEND(unsigned, layer, "contextId"),
		    SEND(BOOL, layer, "inheritsSecurity") ? " (inherits security)" : "",
		    SEND(BOOL, layer, "rendersAsynchronously") ? " (asynchronously)" : "");
	}
	{
		/* the view a layer belongs to, which is the only thing that names a layer UIKit left
		   unnamed -- and the switcher's wash of wallpaper is such a layer */
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " of %s", object_getClassName(delegate));
		}
	}
	{
		id keys = SEND(id, layer, "animationKeys");

		if (SEND(BOOL, layer, "shouldRasterize")) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " RASTERIZED");
		}
		for (long i = 0; keys != NULL && i < SEND(long, keys, "count") && n < sizeof(more); i++) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, "%s%s", i == 0 ? " ANIMATIONS " : ",",
			    text_of(SEND1(id, keys, "objectAtIndex:", long, i)));
		}
	}
	say("hakios: layers%s: %*s%s%s %p \"%s\" %g,%g %gx%g opacity %g%s\n", layers_of, 2 * depth, "", role, class_name, (void *)layer,
	    text_of(SEND(id, layer, "name")), frame.x, frame.y, frame.w, frame.h, (double)SEND(float, layer, "opacity"), more);
	for (long i = 0; filters != NULL && i < SEND(long, filters, "count"); i++) {
		layer_filter(SEND1(id, filters, "objectAtIndex:", long, i), "filter", depth);
	}
	for (long i = 0; background != NULL && i < SEND(long, background, "count"); i++) {
		layer_filter(SEND1(id, background, "objectAtIndex:", long, i), "background filter", depth);
	}
	if (compositing != NULL) {
		layer_filter(compositing, "compositing filter", depth);
	}
	if (mask != NULL) {
		layer_line(mask, "MASK ", depth + 1);
	}
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layer_line(SEND1(id, sublayers, "objectAtIndex:", long, i), "", depth + 1);
	}
}

/* Every WKWebView under a view: whether WebKit takes it for one in the background, its web process and whether that answers. */
static void
web_views(id view, int depth)
{
	Class web = objc_getClass("WKWebView");
	id subviews;
	bool is_web = false;

	if (view == NULL || depth > 40) {
		return;
	}

	for (Class c = object_getClass(view); web != NULL && c != NULL && !is_web; c = class_getSuperclass(c)) {
		is_web = c == web;
	}
	if (is_web) {
		SEL background = sel_registerName("_isBackground"), pid = sel_registerName("_webProcessIdentifier");
		SEL responsive = sel_registerName("_webProcessIsResponsive");

		say("hakios: layers%s: a WKWebView %p: in the background %s, web process %d, responsive %s, in a window %s, hidden %s\n",
		    layers_of, (void *)view, class_respondsToSelector(object_getClass(view), background) ?
		    (SEND(BOOL, view, "_isBackground") ? "YES" : "no") : "?", class_respondsToSelector(object_getClass(view), pid) ?
		    SEND(int, view, "_webProcessIdentifier") : -1, class_respondsToSelector(object_getClass(view), responsive) ?
		    (SEND(BOOL, view, "_webProcessIsResponsive") ? "yes" : "NO") : "?", SEND(id, view, "window") ? "yes" : "NO",
		    SEND(BOOL, view, "isHidden") ? "YES" : "no");
	}
	subviews = SEND(id, view, "subviews");
	for (long i = 0; subviews != NULL && i < SEND(long, subviews, "count"); i++) {
		web_views(SEND1(id, subviews, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
layers(void)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id application = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id authentication = application && class_respondsToSelector(object_getClass(application),
	    sel_registerName("authenticationController")) ? SEND(id, application, "authenticationController") : NULL;

	say("hakios: layers%s: %ld windows\n", layers_of, windows ? SEND(long, windows, "count") : 0L);
	if (authentication != NULL) {
		say("hakios: layers: the user is %sauthenticated, %s passcode, the display %sin secure mode\n",
		    SEND(BOOL, authentication, "isAuthenticated") ? "" : "NOT ", SEND(BOOL, authentication, "hasPasscodeSet") ? "a" : "no",
		    SEND(BOOL, authentication, "inSecureDisplayMode") ? "" : "not ");
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		id scene = class_respondsToSelector(object_getClass(w), sel_registerName("windowScene")) ? SEND(id, w, "windowScene") : NULL;
		id context = class_respondsToSelector(object_getClass(w), sel_registerName("_boundContext")) ? SEND(id, w, "_boundContext") : NULL;

		say("hakios: layers%s: window %s level %g, context %#x (%ssecure, %u commits), scene %s (activation state %ld)\n",
		    layers_of, object_getClassName(w), SEND(double, w, "windowLevel"), context ? SEND(unsigned, context, "contextId") : 0,
		    context && SEND(BOOL, context, "isSecure") ? "" : "not ", context ? (unsigned)SEND(unsigned long long, context, "commitId") : 0,
		    scene ? text_of(SEND(id, scene, "_persistenceIdentifier")) : "none", scene ? SEND(long, scene, "activationState") : -1L);
		layer_line(SEND(id, w, "layer"), "", 1);
	}
	if (application != NULL) {
		say("hakios: layers%s: the application's state %ld (0 active, 1 inactive, 2 in the background)\n", layers_of,
		    SEND(long, application, "applicationState"));
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		web_views(SEND1(id, windows, "objectAtIndex:", long, i), 0);
	}
	say("hakios: layers%s: end\n", layers_of);
}

/*
 * The switcher of running applications, on the notification com.hakios.switcher (rwtouch notify).
 * A drag up from the bottom edge is the way to it on a phone, but the touches a script puts in do
 * not reach Darwin's system gestures -- nothing comes of such a drag, not even going home -- and two
 * presses of the home button only go home (there is no home button on a phone of this shape, and
 * what is sent as one goes home and no more). SpringBoard opens it itself for anything that is
 * not a gesture (a hardware keyboard, accessibility): SBMainSwitcherControllerCoordinator, which
 * is one for the whole program, takes "activate the main switcher not interactively, from this
 * source". The source is an analytics label; zero is "none", which is what the ones that have no
 * gesture behind them pass.
 * As it stands this is not enough: with three applications running it answers that it took the
 * request (source 0, animated and not animated alike) and the screen does not change -- the
 * application in front stays, and SpringBoard says nothing more. So the switcher still cannot be
 * reached from a script; what is left to try is the transition with a window scene
 * (_activateSwitcherValidatorWithEventLabel:animated:windowScene:), which is what its own
 * gestures use.
 */
static void
switcher(void)
{
	Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
	SEL activate = sel_registerName("activateMainSwitcherNoninteractivelyWithSource:animated:");
	id shared = coordinator != NULL ? SEND(id, coordinator, "sharedInstance") : NULL;
	Method method = shared != NULL ? class_getInstanceMethod(object_getClass(shared), activate) : NULL;

	if (method == NULL) {
		say("hakios: the switcher: %s has no %s\n",
		    coordinator != NULL ? "SBMainSwitcherControllerCoordinator" : "nothing", sel_getName(activate));
		return;
	}
	say("hakios: the switcher: opening it (%s, %s)\n", object_getClassName(shared),
	    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
	/*
	 * It answers whether it took the request. The source is an analytics label and not every one
	 * of them is allowed from every state, so they are tried in turn until one is taken.
	 */
	/*
	 * Not animated: the animated one is taken and then nothing comes of it -- the transition it
	 * starts is the gesture's to carry, and there is no gesture here.
	 */
	for (long source = 0; source < 10; source++) {
		BOOL taken = ((BOOL (*)(id, SEL, long, BOOL))objc_msgSend)(shared, activate, source, NO);

		say("hakios: the switcher: from source %ld: %s\n", source, taken ? "taken" : "refused");
		if (taken) {
			return;
		}
	}
}

/*
 * Control Center's glyphs whole from its first frames. Its modules and their parts fade in as it
 * comes down: opacity animations, mostly springs that take up to a second to settle at 1. While a
 * layer's opacity is below 1, the window server's OpenGL ES renderer draws the vibrant glyphs in it
 * from a flattened copy that lacks the strokes composited against what is behind them, and draws them
 * whole only at full opacity: the strokes of the media controls, orientation lock, screen mirroring
 * and Focus came in only when the springs had settled, at the end of the presentation. (On an iPhone
 * they are whole all along.) So in Control Center's window an opacity animation is replaced with an
 * eased-out fade of cc_fade=MS between the same values: the modules still fade in and out, and are at
 * full opacity, glyphs whole, after a few frames. Off by default (Darwin's own animations stay as they
 * are; the real fix belongs in the drawing, not in the animations): a workaround, for checks only.
 */
#define CC_FADE_MS      0
static void (*original_add_animation_cc)(id self, SEL selector, id animation, id key);
static double cc_fade_s = CC_FADE_MS / 1000.0;
static unsigned cc_fades;

static bool
in_control_center(id layer)
{
	for (int depth = 0; layer != NULL && depth < 64; depth++) {
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL && strcmp(object_getClassName(delegate), "SBControlCenterWindow") == 0) {
			return true;
		}
		layer = SEND(id, layer, "superlayer");
	}
	return false;
}

static void
add_animation_cc(id self, SEL selector, id animation, id key)
{
	Class basic = objc_getClass("CABasicAnimation");
	id path = animation != NULL && class_respondsToSelector(object_getClass(animation), sel_registerName("keyPath")) ?
	    SEND(id, animation, "keyPath") : NULL;

	if (path != NULL && strcmp(text_of(path), "opacity") == 0 &&
	    class_respondsToSelector(object_getClass(animation), sel_registerName("fromValue")) && in_control_center(self)) {
		id fade = SEND1(id, basic, "animationWithKeyPath:", id, path);
		id ease = SEND1(id, objc_getClass("CAMediaTimingFunction"), "functionWithName:", id,
		    SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, "easeOut"));

		SEND1(void, fade, "setFromValue:", id, SEND(id, animation, "fromValue"));
		SEND1(void, fade, "setToValue:", id, SEND(id, animation, "toValue"));
		SEND1(void, fade, "setByValue:", id, SEND(id, animation, "byValue"));
		SEND1(void, fade, "setAdditive:", BOOL, SEND(BOOL, animation, "isAdditive"));
		SEND1(void, fade, "setBeginTime:", double, SEND(double, animation, "beginTime"));
		SEND1(void, fade, "setFillMode:", id, SEND(id, animation, "fillMode"));
		SEND1(void, fade, "setRemovedOnCompletion:", BOOL, SEND(BOOL, animation, "isRemovedOnCompletion"));
		SEND1(void, fade, "setDelegate:", id, SEND(id, animation, "delegate"));
		SEND1(void, fade, "setDuration:", double, cc_fade_s);
		SEND1(void, fade, "setTimingFunction:", id, ease);
		if (cc_fades++ < 3) {
			say("hakios: Control Center: an opacity animation of %.3f s (%s) made a fade of %.3f s\n",
			    SEND(double, animation, "duration"), object_getClassName(animation), cc_fade_s);
		}
		animation = fade;
	}
	original_add_animation_cc(self, selector, animation, key);
}

static void
control_center_fades(const char *arguments)
{
	const char *setting = strstr(arguments, "cc_fade=");
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (setting != NULL) {
		cc_fade_s = atof(setting + 8) / 1000.0;
	}
	if (cc_fade_s <= 0 || add == NULL) {
		return;
	}
	original_add_animation_cc = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_cc);
}

/*
 * The frame rates SpringBoard's display links ask for. After a page of the home screen settles, something of
 * SpringBoard's goes on drawing at exactly 30 a second for most of a second (its run loop and the window server's
 * frames 33.3 ms apart, tl: a and tl: g). It is UIKit's: the display link of UIViewInProcessAnimationManager, which
 * runs the animations done in the application's own process, asks for 20..30. With dl_max=1 (the default) the rates
 * asked of that one are dropped and it runs at the panel's rate; on an iPhone with ProMotion the lower rate saves
 * power, here the panel refreshes at 120 whatever is drawn. The other display links keep what they ask (the clock's
 * 10 and 60, the motion effects' 32): run at 120 they woke SpringBoard six times as often for nothing.
 * With touch_lat=1 every display link made and every rate asked of one is said ("hakios: display link ...").
 */
#include "hakios_frame_pacing.h"
typedef hk_frame_range frame_rate_range;

static id (*original_display_link_with)(id self, SEL selector, id target, SEL action);
static void (*original_set_fps)(id self, SEL selector, long fps);
static void (*original_set_range)(id self, SEL selector, frame_rate_range range);
static id (*original_sb_bundle_obj_for_key)(id self, SEL selector, id key);
static long (*original_sb_screen_max_fps)(id self, SEL selector);
static bool dl_say, dl_max = true;
static unsigned dl_said;
#define DL_SAY_MAX 300
static char dl_full;                    /* 标记需要 120Hz 满帧驱动的 SpringBoard 桌面/滚动/动画 DisplayLink */

static bool
full_rate(id link)
{
	return dl_max && objc_getAssociatedObject(link, &dl_full) != NULL;
}

static id
sb_bundle_obj_for_key(id self, SEL selector, id key)
{
	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() &&
	    CFEqual((CFTypeRef)key, CFSTR("CADisableMinimumFrameDurationOnPhone"))) {
		return (id)kCFBooleanTrue;
	}
	return original_sb_bundle_obj_for_key ? original_sb_bundle_obj_for_key(self, selector, key) : nil;
}

static long
sb_screen_max_fps(id self, SEL selector)
{
	(void)self;
	(void)selector;
	return 120;
}

static const char *
caller(const void *address, char *buffer, size_t size)
{
	Dl_info info;
	const char *image;

	if (dladdr(address, &info) == 0 || info.dli_fname == NULL) {
		snprintf(buffer, size, "%p", address);
		return buffer;
	}
	image = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
	snprintf(buffer, size, "%s+%#lx", image, (unsigned long)((uintptr_t)address - (uintptr_t)info.dli_fbase));
	return buffer;
}

static id
display_link_with(id self, SEL selector, id target, SEL action)
{
	id link = original_display_link_with(self, selector, target, action);
	char who[256];
	const char *cname = target != NULL ? object_getClassName(target) : NULL;

	if (link != NULL && dl_max && hk_frame_role(cname) == HK_INTERACTIVE) {
		/* 只抬高交互回调，时钟和装饰回调保留系统节奏 */
		objc_setAssociatedObject(link, &dl_full, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
		if (dl_max && original_set_range != NULL) {
			original_set_range(link, sel_registerName("setPreferredFrameRateRange:"), (frame_rate_range){ 80.0f, 120.0f, 120.0f });
		}
	}
	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p made for -[%s %s] by %s\n", (void *)link, cname ? cname : "nil",
		    action ? sel_getName(action) : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	return link;
}

static void
set_fps(id self, SEL selector, long fps)
{
	char who[256];
	bool promote = full_rate(self);

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p asked for %ld a second%s by %s\n", (void *)self, fps, promote ? " (->120)" : "",
		    caller(__builtin_return_address(0), who, sizeof(who)));
	}
	original_set_fps(self, selector, promote ? 120 : fps);
}

static void
set_range(id self, SEL selector, frame_rate_range range)
{
	char who[256];
	bool promote = full_rate(self);

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p asked for %.0f..%.0f, %.0f a second%s by %s\n", (void *)self, range.minimum,
		    range.maximum, range.preferred, promote ? " (->80..120)" : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	if (promote) {
		range = (frame_rate_range){ 80.0f, 120.0f, 120.0f };
	}
	original_set_range(self, selector, range);
}

static bool
boot_arg(const char *arguments, const char *name)
{
	const char *at = strstr(arguments, name);

	return at != NULL && (at == arguments || at[-1] == ' ');
}

/* Request normal activation of Settings from the already running SpringBoard. */
static void
open_settings_for_scroll_trace(void)
{
	Class workspaceClass = objc_getClass("LSApplicationWorkspace");
	id workspace = class_getClassMethod(workspaceClass, sel_registerName("defaultWorkspace")) ?
	    SEND(id, workspaceClass, "defaultWorkspace") : nil;
	SEL open = sel_registerName("openApplicationWithBundleID:");
	BOOL opened = NO;

	if (workspace != nil && class_getInstanceMethod(object_getClass(workspace), open) != NULL) {
		opened = ((BOOL (*)(id, SEL, id))objc_msgSend)(workspace, open, (id)CFSTR("com.apple.Preferences"));
	}
	say("[DEBUG-fuxi-scroll] Settings activation request %s\n", opened ? "accepted" : "failed");
}

/*
 * Short finite transitions SpringBoard hands the window server (an application opening from its icon and closing to it,
 * the home screen coming back, folders): the window server moves them at the rate each asks for (CAAnimation's
 * preferredFrameRateRange). Through Metal (METAL_PLUGIN=ca) it keeps to that, and what asks for nothing went at 24 a
 * second -- frames exactly 41.7 ms apart with the GPU 0.3 ms busy each; through OpenGL ES it did not. With anim_max=1
 * every animation added to a layer of SpringBoard's asks for 80..120 (a copy of it: one already added is read-only,
 * and setting it raised). touch_lat=1 says the first ones and what they asked.
 */
static void (*original_add_animation)(id self, SEL selector, id animation, id key);
static unsigned anim_said;

static id
sb_promote_anim_120hz_copy(id animation, int depth)
{
	if (animation == NULL || depth > 4) {
		return NULL;
	}
	Class cls = object_getClass(animation);
	SEL duration_of = sel_registerName("duration");
	SEL repeat_count_of = sel_registerName("repeatCount");
	SEL repeat_duration_of = sel_registerName("repeatDuration");
	SEL speed_of = sel_registerName("speed");
	if (!class_respondsToSelector(cls, duration_of) || !class_respondsToSelector(cls, repeat_count_of) ||
	    !class_respondsToSelector(cls, repeat_duration_of) || !class_respondsToSelector(cls, speed_of)) {
		return NULL;
	}
	double duration = ((double (*)(id, SEL))objc_msgSend)(animation, duration_of);
	float repeat_count = ((float (*)(id, SEL))objc_msgSend)(animation, repeat_count_of);
	double repeat_duration = ((double (*)(id, SEL))objc_msgSend)(animation, repeat_duration_of);
	float speed = ((float (*)(id, SEL))objc_msgSend)(animation, speed_of);
	if (!hk_short_animation(duration, repeat_count, repeat_duration, speed)) {
		return NULL;
	}
	SEL range_of = sel_registerName("preferredFrameRateRange"), set_range_of = sel_registerName("setPreferredFrameRateRange:");
	if (!class_respondsToSelector(cls, range_of) || !class_respondsToSelector(cls, set_range_of)) {
		return NULL;
	}
	frame_rate_range asked = ((frame_rate_range (*)(id, SEL))objc_msgSend)(animation, range_of);
	bool need_self = (asked.maximum == 0 || asked.maximum < 120 || asked.minimum < 80);

	static Class group_cls = NULL;
	if (group_cls == NULL) {
		group_cls = objc_getClass("CAAnimationGroup");
	}
	if (group_cls != NULL && ((BOOL (*)(id, SEL, Class))objc_msgSend)(animation, sel_registerName("isKindOfClass:"), group_cls)) {
		SEL anims_sel = sel_registerName("animations");
		SEL set_anims_sel = sel_registerName("setAnimations:");
		id subs = class_respondsToSelector(cls, anims_sel) ? ((id (*)(id, SEL))objc_msgSend)(animation, anims_sel) : NULL;
		id new_subs = NULL;
		if (subs != NULL) {
			unsigned long cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(subs, sel_registerName("count"));
			SEL obj_at = sel_registerName("objectAtIndex:");
			SEL rep_at = sel_registerName("replaceObjectAtIndex:withObject:");
			for (unsigned long i = 0; i < cnt; i++) {
				id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(subs, obj_at, i);
				id sub_copy = sb_promote_anim_120hz_copy(sub, depth + 1);
				if (sub_copy != NULL) {
					if (new_subs == NULL) {
						new_subs = SEND(id, subs, "mutableCopy");
					}
					if (new_subs != NULL) {
						((void (*)(id, SEL, unsigned long, id))objc_msgSend)(new_subs, rep_at, i, sub_copy);
					}
					SEND(void, sub_copy, "release");
				}
			}
		}
		if (!need_self && new_subs == NULL) {
			return NULL;
		}
		id copy = SEND(id, animation, "copy");
		if (copy != NULL) {
			if (new_subs != NULL && class_respondsToSelector(object_getClass(copy), set_anims_sel)) {
				((void (*)(id, SEL, id))objc_msgSend)(copy, set_anims_sel, new_subs);
			}
			if (need_self) {
				((void (*)(id, SEL, frame_rate_range))objc_msgSend)(copy, set_range_of, (frame_rate_range){ 80, 120, 120 });
			}
		}
		if (new_subs != NULL) {
			SEND(void, new_subs, "release");
		}
		return copy;
	}

	if (!need_self) {
		return NULL;
	}
	id copy = SEND(id, animation, "copy");
	if (copy != NULL) {
		((void (*)(id, SEL, frame_rate_range))objc_msgSend)(copy, set_range_of, (frame_rate_range){ 80, 120, 120 });
	}
	return copy;
}

static void
add_animation_full_rate(id self, SEL selector, id animation, id key)
{
	SEL range_of = sel_registerName("preferredFrameRateRange");

	if (animation != NULL && dl_say && anim_said++ < 40 && class_respondsToSelector(object_getClass(animation), range_of)) {
		frame_rate_range asked = ((frame_rate_range (*)(id, SEL))objc_msgSend)(animation, range_of);
		say("hakios: animation %s (%s) asked for %.0f..%.0f, %.0f a second\n", object_getClassName(animation),
		    key != NULL ? text_of(key) : "", asked.minimum, asked.maximum, asked.preferred);
	}
	id copy = sb_promote_anim_120hz_copy(animation, 0);
	if (copy != NULL) {
		original_add_animation(self, selector, copy, key);
		SEND(void, copy, "release");
		return;
	}
	original_add_animation(self, selector, animation, key);
}

static void
animation_rates(const char *arguments)
{
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (boot_arg(arguments, "anim_max=0") || add == NULL) {
		return;
	}
	original_add_animation = (void (*)(id, SEL, id, id))method_setImplementation(add, (IMP)add_animation_full_rate);
	say("hakios: SpringBoard short finite transitions ask for 80..120 a second (default anim_max=1)\n");
}

static void
display_link_rates(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class link = objc_getClass("CADisplayLink");
	Class bundle = objc_getClass("NSBundle");
	Class screen = objc_getClass("UIScreen");
	Method made, fps, range, bobj, smax;

	if (link == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	dl_say = boot_arg(arguments, "touch_lat=1");
	dl_max = !boot_arg(arguments, "dl_max=0");
	animation_rates(arguments);
	if (!dl_say && !dl_max) {
		return;
	}
	if (dl_max && bundle != NULL &&
	    (bobj = class_getInstanceMethod(bundle, sel_registerName("objectForInfoDictionaryKey:"))) != NULL) {
		original_sb_bundle_obj_for_key = (id (*)(id, SEL, id))method_setImplementation(bobj, (IMP)sb_bundle_obj_for_key);
	}
	if (dl_max && screen != NULL &&
	    (smax = class_getInstanceMethod(screen, sel_registerName("maximumFramesPerSecond"))) != NULL) {
		original_sb_screen_max_fps = (long (*)(id, SEL))method_setImplementation(smax, (IMP)sb_screen_max_fps);
	}
	if ((made = class_getClassMethod(link, sel_registerName("displayLinkWithTarget:selector:"))) != NULL) {
		original_display_link_with = (id (*)(id, SEL, id, SEL))method_setImplementation(made, (IMP)display_link_with);
	}
	if ((fps = class_getInstanceMethod(link, sel_registerName("setPreferredFramesPerSecond:"))) != NULL) {
		original_set_fps = (void (*)(id, SEL, long))method_setImplementation(fps, (IMP)set_fps);
	}
	if ((range = class_getInstanceMethod(link, sel_registerName("setPreferredFrameRateRange:"))) != NULL) {
		original_set_range = (void (*)(id, SEL, frame_rate_range))method_setImplementation(range, (IMP)set_range);
	}
	if (dl_max) {
		/* 前置到 constructor 主线程入口立即提权，令 SpringBoard 整个冷启动直飞 Prime-X3 加速亮屏 */
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		struct sched_param sp;
		memset(&sp, 0, sizeof(sp));
		sp.sched_priority = 45; /* 严守 Touch(47) > backboardd(46) > SpringBoard(45) > 前台App(44) */
		int prc_early = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
		say("hakios: SpringBoard-120hz: early-boot main thread promoted (USER_INTERACTIVE + SCHED_RR pri=45 rc=%d)\n", prc_early);
		dispatch_async(dispatch_get_main_queue(), ^{
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
			struct sched_param sp2;
			memset(&sp2, 0, sizeof(sp2));
			sp2.sched_priority = 45;
			int prc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp2);
			say("hakios: SpringBoard-120hz: main thread promoted (USER_INTERACTIVE + SCHED_RR pri=45 rc=%d)\n", prc);
		});
	}
	say("hakios: SpringBoard-120hz: made=%s fps=%s range=%s plist=%s uiscreen=%s (dl_max=%d, selective-links)\n",
	    made ? "ok" : "NO", fps ? "ok" : "NO", range ? "ok" : "NO",
	    original_sb_bundle_obj_for_key ? "ok" : "NO",
	    original_sb_screen_max_fps ? "ok" : "NO", (int)dl_max);
}

/*
 * Boot-args ax_rt=0|1 and ax_rm=0|1: Settings' Reduce Transparency and Reduce Motion, set as SpringBoard starts
 * (libAccessibility's own setters, which keep them in its preferences as Settings does). Without them nothing is
 * set. Reduce Transparency puts plain colours where CoreAnimation would blur what is behind (the dock, folders, an
 * application opening over the home screen): the blurs are what the GPU spends most of an application's opening on.
 */
static void
accessibility_settings(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	static const struct {
		const char *arg, *setter, *what;
	} settings[] = {
		{ "ax_rt=", "_AXSSetEnhanceBackgroundContrastEnabled", "Reduce Transparency" },
		{ "ax_rm=", "_AXSSetReduceMotionEnabled", "Reduce Motion" },
	};
	void *library;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		const char *at = strstr(arguments, settings[i].arg);
		void (*set)(Boolean);

		if (at == NULL || (at != arguments && at[-1] != ' ')) {
			continue;
		}
		if ((library = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW)) == NULL ||
		    (set = (void (*)(Boolean))dlsym(library, settings[i].setter)) == NULL) {
			say("hakios: %s: no %s in libAccessibility\n", settings[i].what, settings[i].setter);
			continue;
		}
		set(atoi(at + strlen(settings[i].arg)) != 0);
		say("hakios: %s %s (%s%d)\n", settings[i].what, atoi(at + strlen(settings[i].arg)) ? "on" : "off", settings[i].arg,
		    atoi(at + strlen(settings[i].arg)));
	}
}

/*
 * Open the tweak loader of the package manager's prefix, when there is one. Nothing here depends on
 * it: without a prefix (or without ElleKit in it) the file is not there and this does nothing.
 */
#define HAKIOS_TWEAK_LOADER    "/redwood/lib/libhakios.tweaks.dylib"

static void
load_tweaks(void)
{
	struct stat st;

	if (stat("/var/jb/usr/lib/TweakInject", &st) != 0) {
		return;                 /* no package manager's prefix here, so no tweaks */
	}
	if (dlopen(HAKIOS_TWEAK_LOADER, RTLD_NOW | RTLD_GLOBAL) == NULL) {
		say("hakios: the tweak loader %s: %s\n", HAKIOS_TWEAK_LOADER, dlerror());
	} else {
		say("hakios: tweaks: %s opened\n", HAKIOS_TWEAK_LOADER);
	}
}

/*
 * Boot-arg caenv=NAME=VALUE: CoreAnimation's switches here as in the window server (inject.c), set before QuartzCore
 * reads them. The ones that hold the frame rate back (CA_MINIMUM_FRAME_DURATION and its kind) are read by the
 * process that animates as well as by the one that composes, and SpringBoard animates the home screen.
 */
static void
caenv(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
		char setting[128];
		size_t length = strcspn(argument + 6, " ");
		char *equals;

		if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
			continue;
		}
		memcpy(setting, argument + 6, length);
		setting[length] = 0;
		if ((equals = strchr(setting, '=')) != NULL) {
			*equals = 0;
			/* a fraction is written 0p25: the boot-arguments lose what follows a "." of a number (0.008 came as 0) */
			for (char *point = equals + 1; *point != 0; point++) {
				if (*point == 'p' && point > equals + 1 && point[-1] >= '0' && point[-1] <= '9' && point[1] >= '0' && point[1] <= '9') {
					*point = '.';
					break;
				}
			}
			setenv(setting, equals + 1, 1);
			say("hakios: caenv: %s=%s for SpringBoard\n", setting, equals + 1);
		}
	}
}

/* ---- SpringBoard CIContext no-GL 护盾（防无 Metal 时回落 CoreImage+0x19c58c 空 gliDispatch SIGSEGV）与精确崩溃追踪器 ---- */

static id (*sb_orig_ci_ctx_opts)(id, SEL, id);
static id (*sb_orig_ci_ctx)(id, SEL);
static id (*sb_orig_ci_ctx_eagl)(id, SEL, id);
static id (*sb_orig_ci_ctx_eagl_opts)(id, SEL, id, id);
static id (*sb_orig_ci_init_opts)(id, SEL, id);
static id (*sb_orig_ci_init)(id, SEL);
static void *(*sb_orig_ci_internal_gl)(id, SEL, id);
static void *(*sb_orig_ci_internal_eagl)(id, SEL, id, id);
static volatile int sb_ci_guard_logs = 0;

static CFMutableDictionaryRef
sb_ci_no_gl_options(id options)
{
	CFMutableDictionaryRef d = NULL;
	if (options != nil && CFGetTypeID((CFTypeRef)options) == CFDictionaryGetTypeID()) {
		d = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)options);
	}
	if (d == NULL) {
		d = CFDictionaryCreateMutable(kCFAllocatorDefault, 4,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	if (d != NULL) {
		CFDictionarySetValue(d, CFSTR("kCIContextUseMetalRenderer"), kCFBooleanTrue);
	}
	return d;
}

static void *
sb_ci_internal_gl(id self, SEL _cmd, id options)
{
	(void)self; (void)_cmd; (void)options;
	if (__atomic_fetch_add(&sb_ci_guard_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: SpringBoard: blocked +[CIContext internalGLContextWithOptions:] (prevent CoreImage+0x19c58c SIGSEGV)\n");
	}
	return NULL;
}

static void *
sb_ci_internal_eagl(id self, SEL _cmd, id eagl_ctx, id options)
{
	(void)self; (void)_cmd; (void)eagl_ctx; (void)options;
	if (__atomic_fetch_add(&sb_ci_guard_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: SpringBoard: blocked +[CIContext internalContextWithEAGLContext:options:]\n");
	}
	return NULL;
}

static id
sb_ci_ctx_opts(id self, SEL _cmd, id options)
{
	CFMutableDictionaryRef d = sb_ci_no_gl_options(options);
	id res = sb_orig_ci_ctx_opts ? sb_orig_ci_ctx_opts(self, _cmd, (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static id
sb_ci_ctx(id self, SEL _cmd)
{
	(void)_cmd;
	CFMutableDictionaryRef d = sb_ci_no_gl_options(nil);
	id res = sb_orig_ci_ctx_opts ? sb_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static id
sb_ci_ctx_eagl(id self, SEL _cmd, id eagl_ctx)
{
	(void)_cmd; (void)eagl_ctx;
	CFMutableDictionaryRef d = sb_ci_no_gl_options(nil);
	id res = sb_orig_ci_ctx_opts ? sb_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static id
sb_ci_ctx_eagl_opts(id self, SEL _cmd, id eagl_ctx, id options)
{
	(void)_cmd; (void)eagl_ctx;
	CFMutableDictionaryRef d = sb_ci_no_gl_options(options);
	id res = sb_orig_ci_ctx_opts ? sb_orig_ci_ctx_opts(self, sel_registerName("contextWithOptions:"), (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static id
sb_ci_init_opts(id self, SEL _cmd, id options)
{
	CFMutableDictionaryRef d = sb_ci_no_gl_options(options);
	id res = sb_orig_ci_init_opts ? sb_orig_ci_init_opts(self, _cmd, (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static id
sb_ci_init(id self, SEL _cmd)
{
	(void)_cmd;
	CFMutableDictionaryRef d = sb_ci_no_gl_options(nil);
	id res = sb_orig_ci_init_opts ? sb_orig_ci_init_opts(self, sel_registerName("initWithOptions:"), (id)d) : nil;
	if (d != NULL) CFRelease(d);
	return res;
}

static void
sb_arm_ci_no_gl_shield(void)
{
	static int armed = 0;
	Class cls = objc_getClass("CIContext");
	if (cls == Nil) return;
	int expected = 0;
	if (!__atomic_compare_exchange_n(&armed, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
	Method m;
	if ((m = class_getClassMethod(cls, sel_registerName("internalGLContextWithOptions:"))) != NULL) {
		sb_orig_ci_internal_gl = (void *(*)(id, SEL, id))method_setImplementation(m, (IMP)sb_ci_internal_gl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("internalContextWithEAGLContext:options:"))) != NULL) {
		sb_orig_ci_internal_eagl = (void *(*)(id, SEL, id, id))method_setImplementation(m, (IMP)sb_ci_internal_eagl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithOptions:"))) != NULL) {
		sb_orig_ci_ctx_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)sb_ci_ctx_opts);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("context"))) != NULL) {
		sb_orig_ci_ctx = (id (*)(id, SEL))method_setImplementation(m, (IMP)sb_ci_ctx);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithEAGLContext:"))) != NULL) {
		sb_orig_ci_ctx_eagl = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)sb_ci_ctx_eagl);
	}
	if ((m = class_getClassMethod(cls, sel_registerName("contextWithEAGLContext:options:"))) != NULL) {
		sb_orig_ci_ctx_eagl_opts = (id (*)(id, SEL, id, id))method_setImplementation(m, (IMP)sb_ci_ctx_eagl_opts);
	}
	if ((m = class_getInstanceMethod(cls, sel_registerName("initWithOptions:"))) != NULL) {
		sb_orig_ci_init_opts = (id (*)(id, SEL, id))method_setImplementation(m, (IMP)sb_ci_init_opts);
	}
	if ((m = class_getInstanceMethod(cls, sel_registerName("init"))) != NULL) {
		sb_orig_ci_init = (id (*)(id, SEL))method_setImplementation(m, (IMP)sb_ci_init);
	}
	say("hakios: SpringBoard: armed CIContext no-GL shield (internalGL blocked + kCIContextUseMetalRenderer)\n");
}

/* ---- 控制中心原生绿色蜂窝数据按钮 & 锁屏/控制中心原生手电筒全链路恢复（零假 UI，全走苹果原厂控件） ---- */

#define HAKIOS_CELL_OFF_FLAG "/private/var/tmp/hakios_cell_data_user_off"
#define HAKIOS_TORCH_DEV     "/dev/hakios-torch"

static volatile int g_sb_cc_cell_armed = 0;
static volatile int g_sb_fl_av_armed = 0;
static volatile int g_sb_fl_meta_armed = 0;
static volatile int g_sb_fl_prov_armed = 0;
static volatile int g_sb_fl_qa_armed = 0;
static volatile int g_sb_fl_ctrl_armed = 0;
static volatile int g_sb_cc_cell_logs = 0;
static volatile int g_sb_fl_direct_logs = 0;

static BOOL (*g_orig_av_has_flashlight)(id, SEL) = NULL;
static id (*g_orig_ccs_req_caps)(id, SEL) = NULL;
static id (*g_orig_ccs_ordered_enabled)(id, SEL) = NULL;
static BOOL (*g_orig_qa_has_flashlight)(id, SEL) = NULL;
static BOOL (*g_orig_qa_allows_flashlight)(id, SEL) = NULL;
static BOOL (*g_orig_qa_allows_fl_inter)(id, SEL) = NULL;
static BOOL (*g_orig_sbfl_is_avail)(id, SEL) = NULL;
static void (*g_orig_sbfl_set_level_f)(id, SEL, float) = NULL;
static void (*g_orig_sbfl_turn_off)(id, SEL) = NULL;

static bool
sb_has_torch_hw(void)
{
	static volatile int cached = 0;
	if (__atomic_load_n(&cached, __ATOMIC_ACQUIRE) > 0) {
		return true;
	}
	if (access(HAKIOS_TORCH_DEV, F_OK) == 0) {
		__atomic_store_n(&cached, 1, __ATOMIC_RELEASE);
		return true;
	}
	return false;
}

static void
sb_write_torch_direct(float level)
{
	if (!sb_has_torch_hw()) {
		return;
	}
	if (level < 0.0f) level = 0.0f;
	if (level > 1.0f) level = 1.0f;
	uint32_t thousandths = (uint32_t)(level * 1000.0f + 0.5f);
	int fd = open(HAKIOS_TORCH_DEV, O_WRONLY);
	if (fd >= 0) {
		ssize_t wr = write(fd, &thousandths, sizeof(thousandths));
		close(fd);
		if (__atomic_fetch_add(&g_sb_fl_direct_logs, 1, __ATOMIC_RELAXED) < 16 || wr != (ssize_t)sizeof(thousandths)) {
			say("hakios: torch-ui: direct fallback write %u/1000 -> %s\n",
			    thousandths, wr == (ssize_t)sizeof(thousandths) ? "ok" : "err");
		}
	}
}

static bool
sb_flashlight_av_is_live(id sbfl)
{
	if (sbfl == nil) {
		return false;
	}
	Ivar iv = class_getInstanceVariable(object_getClass(sbfl), "_flashlight");
	if (iv == NULL) {
		return false;
	}
	id avf = object_getIvar(sbfl, iv);
	if (avf == nil) {
		return false;
	}
	SEL availSel = sel_registerName("isAvailable");
	if (class_getInstanceMethod(object_getClass(avf), availSel) == NULL) {
		return false;
	}
	return ((BOOL (*)(id, SEL))objc_msgSend)(avf, availSel) ? true : false;
}

static BOOL
sb_cell_data_is_enabled(void)
{
	if (access(HAKIOS_CELL_OFF_FLAG, F_OK) == 0) {
		return NO;
	}
	return (sysctl_int("kern.hakios.cellular_data") > 0 ||
	        sysctl_int("kern.hakios.cellular_registered") > 0) ? YES : NO;
}

static void
sb_cell_data_apply_async(BOOL enable)
{
	if (enable) {
		(void)unlink(HAKIOS_CELL_OFF_FLAG);
	} else {
		int fd = open(HAKIOS_CELL_OFF_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			(void)write(fd, "0\n", 2);
			close(fd);
		}
	}
	notify_post("com.hakios.cellular.data-toggled");
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		pid_t pid = 0;
		if (enable) {
			if (access("/sbin/ifconfig", X_OK) == 0) {
				char *up_argv[] = { (char *)"/sbin/ifconfig", (char *)"en1", (char *)"up", NULL };
				(void)posix_spawn(&pid, "/sbin/ifconfig", NULL, NULL, up_argv, NULL);
			}
			if (access("/redwood/bin/net_test", X_OK) == 0) {
				char *dhcp_argv[] = { (char *)"/redwood/bin/net_test", (char *)"dhcp", (char *)"en1", NULL };
				(void)posix_spawn(&pid, "/redwood/bin/net_test", NULL, NULL, dhcp_argv, NULL);
			}
		} else {
			if (access("/sbin/ifconfig", X_OK) == 0) {
				char *dn_argv[] = { (char *)"/sbin/ifconfig", (char *)"en1", (char *)"down", NULL };
				(void)posix_spawn(&pid, "/sbin/ifconfig", NULL, NULL, dn_argv, NULL);
			}
		}
	});
}

/* 1) 控制中心原生绿色蜂窝数据图标：CCUIConnectivityCellularDataViewController */
static BOOL
sb_cc_cell_is_supported(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return YES;
}

static BOOL
sb_cc_cell_is_restricted(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static void
sb_cc_cell_update_state(id self, SEL _cmd)
{
	(void)_cmd;
	if (self == nil) {
		return;
	}
	BOOL enabled = sb_cell_data_is_enabled();
	Class cls = object_getClass(self);
	SEL setEn = sel_registerName("setEnabled:");
	SEL setInop = sel_registerName("setInoperative:");
	SEL subTxt = sel_registerName("subtitleText");
	SEL setSub = sel_registerName("setSubtitle:");
	if (class_getInstanceMethod(cls, setEn) != NULL) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, setEn, enabled);
	}
	if (class_getInstanceMethod(cls, setInop) != NULL) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self, setInop, NO);
	}
	if (class_getInstanceMethod(cls, subTxt) != NULL && class_getInstanceMethod(cls, setSub) != NULL) {
		id sub = ((id (*)(id, SEL))objc_msgSend)(self, subTxt);
		if (sub != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(self, setSub, sub);
		}
	}
	if (__atomic_fetch_add(&g_sb_cc_cell_logs, 1, __ATOMIC_RELAXED) < 8) {
		say("hakios: cc-cellular: native green cellular button _updateState enabled=%d (reg=%d data=%d)\n",
		    (int)enabled, sysctl_int("kern.hakios.cellular_registered"), sysctl_int("kern.hakios.cellular_data"));
	}
}

static BOOL
sb_cc_cell_toggle_state(id self, SEL _cmd)
{
	(void)_cmd;
	BOOL next = !sb_cell_data_is_enabled();
	sb_cell_data_apply_async(next);
	say("hakios: cc-cellular: user toggled native cellular data -> %d\n", (int)next);
	if (self != nil && class_getInstanceMethod(object_getClass(self), sel_registerName("_updateState")) != NULL) {
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("_updateState"));
	}
	return YES;
}

/* 2) 锁屏左下角 & 控制中心原生手电筒图标 + 4 档亮度保活 */
static BOOL
sb_av_has_flashlight(id self, SEL _cmd)
{
	if (sb_has_torch_hw()) {
		return YES;
	}
	return g_orig_av_has_flashlight ? g_orig_av_has_flashlight(self, _cmd) : NO;
}

static id
sb_ccs_required_caps(id self, SEL _cmd)
{
	id orig = g_orig_ccs_req_caps ? g_orig_ccs_req_caps(self, _cmd) : nil;
	if (!sb_has_torch_hw() || self == nil || orig == nil) {
		return orig;
	}
	SEL idSel = sel_registerName("moduleIdentifier");
	if (class_getInstanceMethod(object_getClass(self), idSel) == NULL) {
		return orig;
	}
	id mid = ((id (*)(id, SEL))objc_msgSend)(self, idSel);
	if (mid == nil || CFGetTypeID((CFTypeRef)mid) != CFStringGetTypeID()) {
		return orig;
	}
	if (!CFEqual((CFTypeRef)mid, CFSTR("com.apple.control-center.FlashlightModule"))) {
		return orig;
	}
	if (class_getInstanceMethod(object_getClass(orig), sel_registerName("mutableCopy")) == NULL) {
		return orig;
	}
	id mset = ((id (*)(id, SEL))objc_msgSend)(orig, sel_registerName("mutableCopy"));
	if (mset != nil) {
		SEL remSel = sel_registerName("removeObject:");
		if (class_getInstanceMethod(object_getClass(mset), remSel) != NULL) {
			((void (*)(id, SEL, id))objc_msgSend)(mset, remSel, (id)CFSTR("camera-flash"));
		}
		return ((id (*)(id, SEL))objc_msgSend)(mset, sel_registerName("autorelease"));
	}
	return orig;
}

static id
sb_ccs_ordered_user_enabled(id self, SEL _cmd)
{
	id orig = g_orig_ccs_ordered_enabled ? g_orig_ccs_ordered_enabled(self, _cmd) : nil;
	if (!sb_has_torch_hw() || orig == nil) {
		return orig;
	}
	CFStringRef flId = CFSTR("com.apple.control-center.FlashlightModule");
	SEL containsSel = sel_registerName("containsObject:");
	if (class_getInstanceMethod(object_getClass(orig), containsSel) == NULL) {
		return orig;
	}
	if (((BOOL (*)(id, SEL, id))objc_msgSend)(orig, containsSel, (id)flId)) {
		return orig;
	}
	/* 尊重用户在「设置 -> 控制中心」中主动移除手电筒的选择 */
	if (self != nil && class_getInstanceMethod(object_getClass(self), sel_registerName("userDisabledModuleIdentifiers")) != NULL) {
		id dis = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("userDisabledModuleIdentifiers"));
		if (dis != nil && class_getInstanceMethod(object_getClass(dis), containsSel) != NULL &&
		    ((BOOL (*)(id, SEL, id))objc_msgSend)(dis, containsSel, (id)flId)) {
			return orig;
		}
	}
	if (class_getInstanceMethod(object_getClass(orig), sel_registerName("mutableCopy")) == NULL) {
		return orig;
	}
	id marr = ((id (*)(id, SEL))objc_msgSend)(orig, sel_registerName("mutableCopy"));
	if (marr != nil) {
		SEL insSel = sel_registerName("insertObject:atIndex:");
		if (class_getInstanceMethod(object_getClass(marr), insSel) != NULL) {
			((void (*)(id, SEL, id, unsigned long))objc_msgSend)(marr, insSel, (id)flId, 0UL);
			static volatile int logged = 0;
			if (__atomic_exchange_n(&logged, 1, __ATOMIC_SEQ_CST) == 0) {
				say("hakios: torch-ui: ensured com.apple.control-center.FlashlightModule at index 0 of ControlCenter defaults\n");
			}
		}
		return ((id (*)(id, SEL))objc_msgSend)(marr, sel_registerName("autorelease"));
	}
	return orig;
}

static BOOL
sb_qa_has_flashlight(id self, SEL _cmd)
{
	if (sb_has_torch_hw()) {
		return YES;
	}
	return g_orig_qa_has_flashlight ? g_orig_qa_has_flashlight(self, _cmd) : NO;
}

static BOOL
sb_qa_allows_flashlight(id self, SEL _cmd)
{
	if (sb_has_torch_hw()) {
		return YES;
	}
	return g_orig_qa_allows_flashlight ? g_orig_qa_allows_flashlight(self, _cmd) : NO;
}

static BOOL
sb_qa_allows_fl_inter(id self, SEL _cmd)
{
	if (sb_has_torch_hw()) {
		return YES;
	}
	return g_orig_qa_allows_fl_inter ? g_orig_qa_allows_fl_inter(self, _cmd) : NO;
}

static BOOL
sb_fl_is_available(id self, SEL _cmd)
{
	BOOL avail = g_orig_sbfl_is_avail ? g_orig_sbfl_is_avail(self, _cmd) : NO;
	if (!avail && sb_has_torch_hw()) {
		BOOL overheated = NO;
		SEL ovSel = sel_registerName("isOverheated");
		if (self != nil && class_getInstanceMethod(object_getClass(self), ovSel) != NULL) {
			overheated = ((BOOL (*)(id, SEL))objc_msgSend)(self, ovSel);
		}
		if (!overheated) {
			return YES;
		}
	}
	return avail;
}

static void
sb_fl_set_level_float(id self, SEL _cmd, float level)
{
	if (g_orig_sbfl_set_level_f) {
		g_orig_sbfl_set_level_f(self, _cmd, level);
	}
	if (sb_has_torch_hw() && !sb_flashlight_av_is_live(self)) {
		sb_write_torch_direct(level);
	}
}

static void
sb_fl_turn_power_off(id self, SEL _cmd)
{
	if (g_orig_sbfl_turn_off) {
		g_orig_sbfl_turn_off(self, _cmd);
	}
	if (sb_has_torch_hw() && !sb_flashlight_av_is_live(self)) {
		sb_write_torch_direct(0.0f);
	}
}

static void
sb_arm_native_ui_hooks(void)
{
	/* A. 控制中心原生绿色蜂窝数据图标 */
	if (!__atomic_load_n(&g_sb_cc_cell_armed, __ATOMIC_ACQUIRE)) {
		Class ccCell = objc_getClass("CCUIConnectivityCellularDataViewController");
		if (ccCell != Nil && __atomic_exchange_n(&g_sb_cc_cell_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m;
			if ((m = class_getClassMethod(ccCell, sel_registerName("isSupported"))) != NULL) {
				method_setImplementation(m, (IMP)sb_cc_cell_is_supported);
			}
			if ((m = class_getInstanceMethod(ccCell, sel_registerName("_isCellularDataRestricted"))) != NULL) {
				method_setImplementation(m, (IMP)sb_cc_cell_is_restricted);
			}
			if ((m = class_getInstanceMethod(ccCell, sel_registerName("_updateState"))) != NULL) {
				method_setImplementation(m, (IMP)sb_cc_cell_update_state);
			}
			if ((m = class_getInstanceMethod(ccCell, sel_registerName("_toggleState"))) != NULL) {
				method_setImplementation(m, (IMP)sb_cc_cell_toggle_state);
			}
			say("hakios: cc-cellular: armed native CCUIConnectivityCellularDataViewController (+isSupported/_updateState/_toggleState)\n");
		}
	}

	/* B. AVFlashlight +hasFlashlight */
	if (!__atomic_load_n(&g_sb_fl_av_armed, __ATOMIC_ACQUIRE)) {
		Class avf = objc_getClass("AVFlashlight");
		if (avf != Nil && __atomic_exchange_n(&g_sb_fl_av_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getClassMethod(avf, sel_registerName("hasFlashlight"));
			if (m != NULL) {
				g_orig_av_has_flashlight = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)sb_av_has_flashlight);
				say("hakios: torch-ui: armed +[AVFlashlight hasFlashlight] (torch_dev=%d)\n", (int)sb_has_torch_hw());
			}
		}
	}

	/* C. CCSModuleMetadata -requiredDeviceCapabilities */
	if (!__atomic_load_n(&g_sb_fl_meta_armed, __ATOMIC_ACQUIRE)) {
		Class meta = objc_getClass("CCSModuleMetadata");
		if (meta != Nil && __atomic_exchange_n(&g_sb_fl_meta_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getInstanceMethod(meta, sel_registerName("requiredDeviceCapabilities"));
			if (m != NULL) {
				g_orig_ccs_req_caps = (id (*)(id, SEL))method_setImplementation(m, (IMP)sb_ccs_required_caps);
				say("hakios: torch-ui: armed CCSModuleMetadata.requiredDeviceCapabilities for FlashlightModule\n");
			}
		}
	}

	/* D. CCSModuleSettingsProvider -orderedUserEnabledModuleIdentifiers */
	if (!__atomic_load_n(&g_sb_fl_prov_armed, __ATOMIC_ACQUIRE)) {
		Class prov = objc_getClass("CCSModuleSettingsProvider");
		if (prov != Nil && __atomic_exchange_n(&g_sb_fl_prov_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m = class_getInstanceMethod(prov, sel_registerName("orderedUserEnabledModuleIdentifiers"));
			if (m != NULL) {
				g_orig_ccs_ordered_enabled = (id (*)(id, SEL))method_setImplementation(m, (IMP)sb_ccs_ordered_user_enabled);
				say("hakios: torch-ui: armed CCSModuleSettingsProvider.orderedUserEnabledModuleIdentifiers\n");
			}
		}
	}

	/* E. 锁屏左下角快捷手电筒 CSQuickActionsViewController */
	if (!__atomic_load_n(&g_sb_fl_qa_armed, __ATOMIC_ACQUIRE)) {
		Class qa = objc_getClass("CSQuickActionsViewController");
		if (qa != Nil && __atomic_exchange_n(&g_sb_fl_qa_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m;
			if ((m = class_getInstanceMethod(qa, sel_registerName("hasFlashlight"))) != NULL) {
				g_orig_qa_has_flashlight = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)sb_qa_has_flashlight);
			}
			if ((m = class_getInstanceMethod(qa, sel_registerName("allowsFlashlight"))) != NULL) {
				g_orig_qa_allows_flashlight = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)sb_qa_allows_flashlight);
			}
			if ((m = class_getInstanceMethod(qa, sel_registerName("allowsFlashlightInteraction"))) != NULL) {
				g_orig_qa_allows_fl_inter = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)sb_qa_allows_fl_inter);
			}
			say("hakios: torch-ui: armed CSQuickActionsViewController lockscreen flashlight hooks\n");
		}
	}

	/* F. SBUIFlashlightController 4 档亮度与可用性保活 */
	if (!__atomic_load_n(&g_sb_fl_ctrl_armed, __ATOMIC_ACQUIRE)) {
		Class flc = objc_getClass("SBUIFlashlightController");
		if (flc != Nil && __atomic_exchange_n(&g_sb_fl_ctrl_armed, 1, __ATOMIC_SEQ_CST) == 0) {
			Method m;
			if ((m = class_getInstanceMethod(flc, sel_registerName("isAvailable"))) != NULL) {
				g_orig_sbfl_is_avail = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)sb_fl_is_available);
			}
			if ((m = class_getInstanceMethod(flc, sel_registerName("_setFlashlightLevel:"))) != NULL) {
				g_orig_sbfl_set_level_f = (void (*)(id, SEL, float))method_setImplementation(m, (IMP)sb_fl_set_level_float);
			}
			if ((m = class_getInstanceMethod(flc, sel_registerName("_turnPowerOff"))) != NULL) {
				g_orig_sbfl_turn_off = (void (*)(id, SEL))method_setImplementation(m, (IMP)sb_fl_turn_power_off);
			}
			say("hakios: torch-ui: armed SBUIFlashlightController availability & 4-level fallback\n");
		}
	}
}

/* ---- 通话音量 +/- 实时同步至内核 /dev/hakios-voice-vol（回退 sysctl kern.hakios.voice_vol） ---- */
#define HAKIOS_VOICE_VOL_DEV "/dev/hakios-voice-vol"

static volatile int g_sb_voice_vol_armed = 0;
static volatile int g_sb_last_voice_vol_pct = -1;
static float g_sb_tracked_voice_vol = -1.0f;
static id g_sb_vol_ctrl_inst = nil;
static void (*g_orig_sbvc_update_eff)(id, SEL, float) = NULL;
static void (*g_orig_sbvc_set_active_vol)(id, SEL, float) = NULL;
static void (*g_orig_sbvc_set_vol_cat)(id, SEL, float, id) = NULL;
static void (*g_orig_sbvc_change_delta)(id, SEL, float) = NULL;

static bool
sb_is_voice_call_live(void)
{
	int st = sysctl_int("kern.hakios.voice_call_state");
	if (st == 1 || st == 3) {
		return true;
	}
	return sysctl_int("kern.hakios.voice_audio_active") == 1;
}

static float
sb_read_effective_vol(id vc)
{
	if (vc == nil) {
		return -1.0f;
	}
	SEL s = sel_registerName("_effectiveVolume");
	if (class_getInstanceMethod(object_getClass(vc), s) == NULL) {
		return -1.0f;
	}
	return ((float (*)(id, SEL))objc_msgSend)(vc, s);
}

static void
sb_push_voice_volume(float vol, const char *src, BOOL force)
{
	if (!sb_is_voice_call_live()) {
		return;
	}
	if (vol < 0.0f) vol = 0.0f;
	if (vol > 1.0f) vol = 1.0f;
	int pct = (int)(vol * 100.0f + 0.5f);
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	if (!force && __atomic_load_n(&g_sb_last_voice_vol_pct, __ATOMIC_ACQUIRE) == pct) {
		return;
	}
	__atomic_store_n(&g_sb_last_voice_vol_pct, pct, __ATOMIC_RELEASE);
	g_sb_tracked_voice_vol = (float)pct / 100.0f;

	char buf[16];
	int n = snprintf(buf, sizeof(buf), "%d\n", pct);
	int rc = -1;
	const char *via = "dev";
	int fd = open(HAKIOS_VOICE_VOL_DEV, O_WRONLY);
	if (fd >= 0) {
		ssize_t wr = write(fd, buf, (size_t)n);
		close(fd);
		rc = (wr == n) ? 0 : -1;
	}
	if (rc != 0) {
		via = "sysctl";
		rc = sysctlbyname("kern.hakios.voice_vol", NULL, NULL, &pct, sizeof(pct));
	}
	say("hakios: voice-vol: SpringBoard(%s) vol=%.3f -> %d%% (via=%s rc=%d)\n",
	    src ? src : "?", (double)vol, pct, via, rc);
}

static void
sb_vc_update_eff_hook(id self, SEL _cmd, float vol)
{
	g_sb_vol_ctrl_inst = self;
	if (g_orig_sbvc_update_eff) {
		g_orig_sbvc_update_eff(self, _cmd, vol);
	}
	sb_push_voice_volume(vol, "updateEffective", NO);
}

static void
sb_vc_set_active_vol_hook(id self, SEL _cmd, float vol)
{
	g_sb_vol_ctrl_inst = self;
	if (g_orig_sbvc_set_active_vol) {
		g_orig_sbvc_set_active_vol(self, _cmd, vol);
	}
	sb_push_voice_volume(vol, "setActiveCategory", NO);
}

static void
sb_vc_set_vol_cat_hook(id self, SEL _cmd, float vol, id cat)
{
	g_sb_vol_ctrl_inst = self;
	if (g_orig_sbvc_set_vol_cat) {
		g_orig_sbvc_set_vol_cat(self, _cmd, vol, cat);
	}
	sb_push_voice_volume(vol, "setVolumeForCat", NO);
}

static void
sb_vc_change_delta_hook(id self, SEL _cmd, float delta)
{
	g_sb_vol_ctrl_inst = self;
	float before = sb_read_effective_vol(self);
	if (g_orig_sbvc_change_delta) {
		g_orig_sbvc_change_delta(self, _cmd, delta);
	}
	if (!sb_is_voice_call_live()) {
		return;
	}
	float after = sb_read_effective_vol(self);
	if (after >= 0.0f && (before < 0.0f || after - before > 0.001f || before - after > 0.001f)) {
		sb_push_voice_volume(after, "deltaEff", NO);
	} else {
		float base = (g_sb_tracked_voice_vol >= 0.0f) ? g_sb_tracked_voice_vol
		    : ((before >= 0.0f) ? before : 0.75f);
		float target = base + delta;
		if (target < 0.0f) target = 0.0f;
		if (target > 1.0f) target = 1.0f;
		sb_push_voice_volume(target, "deltaFallback", NO);
	}
}

static void
sb_arm_voice_volume_hooks(void)
{
	if (__atomic_load_n(&g_sb_voice_vol_armed, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class vcCls = objc_getClass("SBVolumeControl");
	if (vcCls == Nil || __atomic_exchange_n(&g_sb_voice_vol_armed, 1, __ATOMIC_SEQ_CST) != 0) {
		return;
	}
	Method m;
	int n = 0;
	if ((m = class_getInstanceMethod(vcCls, sel_registerName("_updateEffectiveVolume:"))) != NULL) {
		g_orig_sbvc_update_eff = (void (*)(id, SEL, float))method_setImplementation(m, (IMP)sb_vc_update_eff_hook);
		n++;
	}
	if ((m = class_getInstanceMethod(vcCls, sel_registerName("setActiveCategoryVolume:"))) != NULL) {
		g_orig_sbvc_set_active_vol = (void (*)(id, SEL, float))method_setImplementation(m, (IMP)sb_vc_set_active_vol_hook);
		n++;
	}
	if ((m = class_getInstanceMethod(vcCls, sel_registerName("setVolume:forCategory:"))) != NULL) {
		g_orig_sbvc_set_vol_cat = (void (*)(id, SEL, float, id))method_setImplementation(m, (IMP)sb_vc_set_vol_cat_hook);
		n++;
	}
	if ((m = class_getInstanceMethod(vcCls, sel_registerName("changeVolumeByDelta:"))) != NULL) {
		g_orig_sbvc_change_delta = (void (*)(id, SEL, float))method_setImplementation(m, (IMP)sb_vc_change_delta_hook);
		n++;
	}
	say("hakios: voice-vol: armed SBVolumeControl call volume hooks (%d/4 -> %s)\n", n, HAKIOS_VOICE_VOL_DEV);
}

static void sb_arm_native_notif_and_pill_hooks(void);
static void sb_incall_pill_set_active(BOOL active);

static void
sb_image_added(const struct mach_header *mh, intptr_t img_slide)
{
	(void)mh; (void)img_slide;
	if (objc_getClass("CIContext") != Nil) {
		sb_arm_ci_no_gl_shield();
	}
	sb_arm_native_ui_hooks();
	sb_arm_voice_volume_hooks();
	sb_arm_native_notif_and_pill_hooks();
	sb_arm_incall_wallpaper_fix();
}

typedef void (*sb_exc_handler_t)(id);
static sb_exc_handler_t sb_prev_exc_handler = NULL;

static void
sb_objc_exception_handler(id ex)
{
	const char *ename = "?";
	const char *ereason = "?";
	if (ex != nil) {
		id n = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("name"));
		id r = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("reason"));
		if (n != nil) {
			const char *s = ((const char *(*)(id, SEL))objc_msgSend)(n, sel_registerName("UTF8String"));
			if (s) ename = s;
		}
		if (r != nil) {
			const char *s = ((const char *(*)(id, SEL))objc_msgSend)(r, sel_registerName("UTF8String"));
			if (s) ereason = s;
		}
	}
	say("hakios: SpringBoard: UNCAUGHT ObjC EXCEPTION name=%s reason=%.240s\n", ename, ereason);
	if (ex != nil) {
		id syms = ((id (*)(id, SEL))objc_msgSend)(ex, sel_registerName("callStackSymbols"));
		if (syms != nil) {
			unsigned long cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(syms, sel_registerName("count"));
			if (cnt > 12) cnt = 12;
			for (unsigned long i = 0; i < cnt; i++) {
				id sObj = ((id (*)(id, SEL, unsigned long))objc_msgSend)(syms, sel_registerName("objectAtIndex:"), i);
				const char *ss = sObj ? ((const char *(*)(id, SEL))objc_msgSend)(sObj, sel_registerName("UTF8String")) : "?";
				say("hakios: SpringBoard:   #%lu %.220s\n", i, ss ? ss : "?");
			}
		}
	}
	if (sb_prev_exc_handler && sb_prev_exc_handler != sb_objc_exception_handler) {
		sb_prev_exc_handler(ex);
	}
}

static void
sb_fatal_signal_handler(int sig, siginfo_t *si, void *uctx)
{
	static volatile int in_crash = 0;
	if (__atomic_exchange_n(&in_crash, 1, __ATOMIC_SEQ_CST) == 0) {
		uintptr_t pc = 0, lr = 0;
#if defined(__aarch64__) || defined(__arm64__)
		if (uctx) {
			ucontext_t *uc = (ucontext_t *)uctx;
			if (uc->uc_mcontext) {
				pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
				lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
			}
		}
#endif
		Dl_info dpc, dlr;
		memset(&dpc, 0, sizeof(dpc));
		memset(&dlr, 0, sizeof(dlr));
		if (pc) (void)dladdr((void *)pc, &dpc);
		if (lr) (void)dladdr((void *)lr, &dlr);
		const char *pc_img = dpc.dli_fname ? strrchr(dpc.dli_fname, '/') : NULL;
		pc_img = pc_img ? pc_img + 1 : (dpc.dli_fname ? dpc.dli_fname : "?");
		const char *lr_img = dlr.dli_fname ? strrchr(dlr.dli_fname, '/') : NULL;
		lr_img = lr_img ? lr_img + 1 : (dlr.dli_fname ? dlr.dli_fname : "?");
		say("hakios: SpringBoard: FATAL sig=%d code=%d addr=%p slide=%#lx pc=%p(%s+%#lx %s) lr=%p(%s+%#lx %s)\n",
		    sig, si ? si->si_code : 0, si ? si->si_addr : NULL, (unsigned long)slide,
		    (void *)pc, pc_img, dpc.dli_fbase ? (unsigned long)(pc - (uintptr_t)dpc.dli_fbase) : 0UL,
		    dpc.dli_sname ? dpc.dli_sname : "?",
		    (void *)lr, lr_img, dlr.dli_fbase ? (unsigned long)(lr - (uintptr_t)dlr.dli_fbase) : 0UL,
		    dlr.dli_sname ? dlr.dli_sname : "?");
		void *bt[16];
		int n = backtrace(bt, 16);
		for (int i = 0; i < n && i < 12; i++) {
			Dl_info di;
			memset(&di, 0, sizeof(di));
			(void)dladdr(bt[i], &di);
			const char *bn = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
			bn = bn ? bn + 1 : (di.dli_fname ? di.dli_fname : "?");
			say("hakios: SpringBoard:   bt#%d %p (unslid=%#lx) %s+%#lx %s\n",
			    i, bt[i], (unsigned long)((uintptr_t)bt[i] - slide), bn,
			    di.dli_fbase ? (unsigned long)((uintptr_t)bt[i] - (uintptr_t)di.dli_fbase) : 0UL,
			    di.dli_sname ? di.dli_sname : "?");
		}
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
sb_install_crash_reporter(void)
{
	sb_exc_handler_t (*get_exc)(void) = (sb_exc_handler_t (*)(void))dlsym(RTLD_DEFAULT, "NSGetUncaughtExceptionHandler");
	void (*set_exc)(sb_exc_handler_t) = (void (*)(sb_exc_handler_t))dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
	if (get_exc && set_exc) {
		sb_prev_exc_handler = get_exc();
		set_exc(sb_objc_exception_handler);
	}
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE };
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sb_fatal_signal_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		(void)sigaction(sigs[i], &sa, NULL);
	}
}

/* ---- 去电原生 InCallService SBSRemoteAlert 全程稳留状态机（仅主队列操作，严禁来电 state==2 触发）---- */
static id g_sb_outgoing_alert_handle = nil;
static time_t g_sb_outgoing_alert_at = 0;       /* 本通去电首次起呼时间戳 */
static time_t g_sb_outgoing_handle_at = 0;      /* 当前 handle 创建时间戳 */
static int g_sb_outgoing_recover_count = 0;     /* 本通去电自动恢复次数（上限 4 次） */
static int g_sb_outgoing_ending = 0;            /* 主动挂断销毁标记，阻止挂断瞬间误恢复 */
static uint32_t g_sb_outgoing_gen = 0;          /* 通话代次号，防止旧定时器跨通话干扰 */

static void hakios_present_outgoing_incall(BOOL force_recreate, const char *reason);

static id
hakios_make_ra_activation_context(Class actCls)
{
	id act = ((id (*)(Class, SEL))objc_msgSend)(actCls, sel_registerName("new"));
	if (act != nil) {
		Class c = object_getClass(act);
		SEL sNoInv = sel_registerName("setShouldInvalidateWhenDeactivated:");
		if (class_getInstanceMethod(c, sNoInv) != NULL) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(act, sNoInv, NO);
		}
		SEL sDismissBanners = sel_registerName("setShouldDismissPresentedBanners:");
		if (class_getInstanceMethod(c, sDismissBanners) != NULL) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(act, sDismissBanners, YES);
		}
	}
	return act;
}

static volatile int g_sb_incall_activated_once = 0;

static void
hakios_ra_did_activate(id self, SEL _cmd, id handle)
{
	(void)self; (void)_cmd;
	say("hakios: SpringBoard SBSRemoteAlert observer -> didActivate hdl=%p\n", (void *)handle);
	__atomic_store_n(&g_sb_incall_activated_once, 1, __ATOMIC_RELEASE);
	/* 待 InCallService 平稳激活后再点亮原生绿色通话胶囊，绝不在起呼 0ms 抢占状态栏通道 */
	dispatch_async(dispatch_get_main_queue(), ^{
		int st = sysctl_int("kern.hakios.voice_call_state");
		if ((st == 1 || st == 3) && !g_sb_outgoing_ending) {
			sb_incall_pill_set_active(YES);
		}
	});
}

static void hakios_present_outgoing_incall(BOOL force_recreate, const char *reason);

/* ---- 永生 SpringBoard CallKit 托底守护者（根治 via_mp=0 或 MobilePhone 退后台 pid=-1 引发的 InCallService 2.5s code=4 自毁）---- */

static id g_sb_ck_provider = nil;
static id g_sb_ck_controller = nil;
static id g_sb_ck_delegate = nil;
static dispatch_queue_t g_sb_ck_queue = NULL;
static id g_sb_ck_active_uuid = nil;
static volatile int g_sb_ck_active_flag = 0;
static volatile int g_sb_ck_reported_conn = 0;
static volatile int g_sb_ck_busy = 0;
static volatile time_t g_sb_mp_ck_anchored_at = 0;

static BOOL
sb_ck_keeper_has_active(void)
{
	return __atomic_load_n(&g_sb_ck_active_flag, __ATOMIC_ACQUIRE) != 0;
}

static BOOL
sb_ck_has_any_anchor_recent(void)
{
	if (sb_ck_keeper_has_active()) {
		return YES;
	}
	time_t mpAt = __atomic_load_n(&g_sb_mp_ck_anchored_at, __ATOMIC_ACQUIRE);
	return (mpAt > 0 && (time(NULL) - mpAt) <= 6) ? YES : NO;
}

static void
sb_ck_write_voice_cmd(const char *cmd)
{
	if (!cmd || !cmd[0]) return;
	int fd = open("/dev/hakios-voice", O_WRONLY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, cmd, strlen(cmd));
		close(fd);
	}
}

static void
sb_ck_delegate_did_reset(id self, SEL _cmd, id provider)
{
	(void)self; (void)_cmd; (void)provider;
	if (g_sb_ck_active_uuid != nil) {
		SEND(void, g_sb_ck_active_uuid, "release");
		g_sb_ck_active_uuid = nil;
	}
	__atomic_store_n(&g_sb_ck_active_flag, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_sb_ck_reported_conn, 0, __ATOMIC_RELEASE);
}

static void
sb_ck_delegate_perform_start(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd;
	id uuid = (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("callUUID")))
	    ? ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("callUUID")) : nil;
	if (uuid != nil) {
		if (g_sb_ck_active_uuid != nil) {
			SEND(void, g_sb_ck_active_uuid, "release");
		}
		g_sb_ck_active_uuid = SEND(id, uuid, "retain");
		__atomic_store_n(&g_sb_ck_active_flag, 1, __ATOMIC_RELEASE);
	}
	/* 严格守卫：绝不重拨基带，仅向 callservicesd 确认 CallKit 通话并按真实 voice_call_state 点亮计时器与键盘/保持能力 */
	if (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("fulfill"))) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
	if (provider != nil && uuid != nil) {
		Class updCls = objc_getClass("CXCallUpdate");
		SEL updSel = sel_registerName("reportCallWithUUID:updated:");
		if (updCls && class_respondsToSelector(object_getClass(provider), updSel)) {
			id upd = ((id (*)(Class, SEL))objc_msgSend)(updCls, sel_registerName("new"));
			if (upd != nil) {
				id actHdl = (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("handle")))
				    ? ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("handle")) : nil;
				if (actHdl != nil && class_respondsToSelector(object_getClass(upd), sel_registerName("setRemoteHandle:"))) {
					((void (*)(id, SEL, id))objc_msgSend)(upd, sel_registerName("setRemoteHandle:"), actHdl);
				}
				if (class_respondsToSelector(object_getClass(upd), sel_registerName("setSupportsDTMF:"))) {
					((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsDTMF:"), YES);
				}
				if (class_respondsToSelector(object_getClass(upd), sel_registerName("setSupportsHolding:"))) {
					((void (*)(id, SEL, BOOL))objc_msgSend)(upd, sel_registerName("setSupportsHolding:"), YES);
				}
				((void (*)(id, SEL, id, id))objc_msgSend)(provider, updSel, uuid, upd);
				SEND(void, upd, "release");
			}
		}
	}
	int st = sysctl_int("kern.hakios.voice_call_state");
	Class dateCls = objc_getClass("NSDate");
	id nowDate = dateCls ? ((id (*)(Class, SEL))objc_msgSend)(dateCls, sel_registerName("date")) : nil;
	if (provider != nil && uuid != nil) {
		if (st == 3) {
			SEL connSel = sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:");
			if (class_respondsToSelector(object_getClass(provider), connSel)) {
				((void (*)(id, SEL, id, id))objc_msgSend)(provider, connSel, uuid, nowDate);
				__atomic_store_n(&g_sb_ck_reported_conn, 1, __ATOMIC_RELEASE);
			}
		} else {
			SEL startSel = sel_registerName("reportOutgoingCallWithUUID:startedConnectingAtDate:");
			if (class_respondsToSelector(object_getClass(provider), startSel)) {
				((void (*)(id, SEL, id, id))objc_msgSend)(provider, startSel, uuid, nowDate);
			}
		}
	}
	say("hakios: sb-ck-keeper: performStartCallAction fulfilled (voice_state=%d -> InCallService anchored)\n", st);
	dispatch_async(dispatch_get_main_queue(), ^{
		int cur = sysctl_int("kern.hakios.voice_call_state");
		if ((cur == 1 || cur == 3) && !g_sb_outgoing_ending) {
			/* 严禁 force_recreate=YES 杀掉已有有效句柄；无句柄时唯一创建一次，杜绝双 overlay 撞车与反复拉起 */
			hakios_present_outgoing_incall(NO, "sb-ck-keeper");
		}
	});
}

static void
sb_ck_delegate_perform_end(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	int st = sysctl_int("kern.hakios.voice_call_state");
	if (st != 0) {
		sb_ck_write_voice_cmd("hangup");
		say("hakios: sb-ck-keeper: performEndCallAction -> /dev/hakios-voice hangup + instant ended (state=%d)\n", st);
	}
	if (g_sb_ck_active_uuid != nil) {
		SEND(void, g_sb_ck_active_uuid, "release");
		g_sb_ck_active_uuid = nil;
	}
	__atomic_store_n(&g_sb_ck_active_flag, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_sb_ck_reported_conn, 0, __ATOMIC_RELEASE);
	if (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("fulfill"))) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
	/* 0ms 瞬挂：立即广播 voice.ended 秒关 InCallService RemoteAlert 与绿条，绝不等基带/250ms 轮询拖 1~2s */
	notify_post("com.hakios.voice.ended");
}

static void
sb_ck_delegate_perform_dtmf(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	if (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("digits"))) {
		id digits = ((id (*)(id, SEL))objc_msgSend)(action, sel_registerName("digits"));
		if (digits != nil && class_respondsToSelector(object_getClass(digits), sel_registerName("UTF8String"))) {
			const char *s = ((const char *(*)(id, SEL))objc_msgSend)(digits, sel_registerName("UTF8String"));
			if (s && s[0]) {
				char buf[16];
				snprintf(buf, sizeof(buf), "dtmf %c", s[0]);
				sb_ck_write_voice_cmd(buf);
			}
		}
	}
	if (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("fulfill"))) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static void
sb_ck_delegate_perform_mute(id self, SEL _cmd, id provider, id action)
{
	(void)self; (void)_cmd; (void)provider;
	if (action != nil && class_respondsToSelector(object_getClass(action), sel_registerName("fulfill"))) {
		((void (*)(id, SEL))objc_msgSend)(action, sel_registerName("fulfill"));
	}
}

static BOOL __attribute__((unused))
sb_ck_keeper_init_once(void)
{
	static dispatch_once_t s_sb_ck_once;
	dispatch_once(&s_sb_ck_once, ^{
		(void)dlopen("/System/Library/Frameworks/CallKit.framework/CallKit", RTLD_LAZY | RTLD_GLOBAL);
		Class cfgCls = objc_getClass("CXProviderConfiguration");
		Class provCls = objc_getClass("CXProvider");
		Class ctrlCls = objc_getClass("CXCallController");
		if (!cfgCls || !provCls || !ctrlCls) {
			return;
		}
		g_sb_ck_queue = dispatch_queue_create("com.hakios.sb.ck-keeper", DISPATCH_QUEUE_SERIAL);
		Class dCls = objc_getClass("HakiosSbCKDelegate");
		if (!dCls) {
			dCls = objc_allocateClassPair(objc_getClass("NSObject"), "HakiosSbCKDelegate", 0);
			if (dCls) {
				Protocol *p = objc_getProtocol("CXProviderDelegate");
				if (p) class_addProtocol(dCls, p);
				class_addMethod(dCls, sel_registerName("providerDidReset:"), (IMP)sb_ck_delegate_did_reset, "v@:@");
				class_addMethod(dCls, sel_registerName("provider:performStartCallAction:"), (IMP)sb_ck_delegate_perform_start, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performEndCallAction:"), (IMP)sb_ck_delegate_perform_end, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performPlayDTMFCallAction:"), (IMP)sb_ck_delegate_perform_dtmf, "v@:@@");
				class_addMethod(dCls, sel_registerName("provider:performSetMutedCallAction:"), (IMP)sb_ck_delegate_perform_mute, "v@:@@");
				objc_registerClassPair(dCls);
			}
		}
		if (dCls) {
			g_sb_ck_delegate = ((id (*)(Class, SEL))objc_msgSend)(dCls, sel_registerName("new"));
		}
		id cfg = ((id (*)(id, SEL, id))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(cfgCls, sel_registerName("alloc")),
		    sel_registerName("initWithLocalizedName:"), (id)CFSTR("Phone"));
		if (!cfg) return;
		((void (*)(id, SEL, unsigned long))objc_msgSend)(cfg, sel_registerName("setMaximumCallsPerCallGroup:"), 1);
		((void (*)(id, SEL, unsigned long))objc_msgSend)(cfg, sel_registerName("setMaximumCallGroups:"), 1);
		((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, sel_registerName("setSupportsVideo:"), NO);
		Class numCls = objc_getClass("NSNumber");
		Class setCls = objc_getClass("NSSet");
		if (numCls && setCls) {
			id n2 = ((id (*)(Class, SEL, long))objc_msgSend)(numCls, sel_registerName("numberWithInteger:"), 2);
			id hset = ((id (*)(Class, SEL, id))objc_msgSend)(setCls, sel_registerName("setWithObject:"), n2);
			if (hset) {
				((void (*)(id, SEL, id))objc_msgSend)(cfg, sel_registerName("setSupportedHandleTypes:"), hset);
			}
		}
		id prov = ((id (*)(id, SEL, id))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(provCls, sel_registerName("alloc")),
		    sel_registerName("initWithConfiguration:"), cfg);
		SEND(void, cfg, "release");
		if (!prov) return;
		((void (*)(id, SEL, id, dispatch_queue_t))objc_msgSend)(prov, sel_registerName("setDelegate:queue:"), g_sb_ck_delegate, g_sb_ck_queue);
		id ctrl = ((id (*)(id, SEL, dispatch_queue_t))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(ctrlCls, sel_registerName("alloc")),
		    sel_registerName("initWithQueue:"), g_sb_ck_queue);
		if (!ctrl) {
			SEND(void, prov, "release");
			return;
		}
		g_sb_ck_provider = prov;
		g_sb_ck_controller = ctrl;
		say("hakios: sb-ck-keeper: pre-armed immortal SpringBoard CXProvider=%p CXCallController=%p\n", (void *)prov, (void *)ctrl);
	});
	return (g_sb_ck_provider != nil && g_sb_ck_controller != nil) ? YES : NO;
}

static void
sb_ck_keeper_end_call(void)
{
	if (!g_sb_ck_queue || g_sb_ck_provider == nil) return;
	dispatch_async(g_sb_ck_queue, ^{
		if (g_sb_ck_active_uuid != nil) {
			Class dateCls = objc_getClass("NSDate");
			id nowDate = dateCls ? ((id (*)(Class, SEL))objc_msgSend)(dateCls, sel_registerName("date")) : nil;
			SEL endSel = sel_registerName("reportCallWithUUID:endedAtDate:reason:");
			if (class_respondsToSelector(object_getClass(g_sb_ck_provider), endSel)) {
				/* CXCallEndedReasonRemoteEnded = 2 */
				((void (*)(id, SEL, id, id, long))objc_msgSend)(g_sb_ck_provider, endSel, g_sb_ck_active_uuid, nowDate, 2);
			}
			SEND(void, g_sb_ck_active_uuid, "release");
			g_sb_ck_active_uuid = nil;
			__atomic_store_n(&g_sb_ck_active_flag, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_sb_ck_reported_conn, 0, __ATOMIC_RELEASE);
			say("hakios: sb-ck-keeper: reported CallKit call ended cleanly\n");
		}
	});
}

static void
sb_ck_keeper_sync_connected(void)
{
	if (!g_sb_ck_queue || g_sb_ck_provider == nil) return;
	if (__atomic_load_n(&g_sb_ck_reported_conn, __ATOMIC_ACQUIRE)) return;
	dispatch_async(g_sb_ck_queue, ^{
		if (g_sb_ck_active_uuid != nil && !__atomic_load_n(&g_sb_ck_reported_conn, __ATOMIC_ACQUIRE)) {
			int st = sysctl_int("kern.hakios.voice_call_state");
			if (st == 3) {
				Class dateCls = objc_getClass("NSDate");
				id nowDate = dateCls ? ((id (*)(Class, SEL))objc_msgSend)(dateCls, sel_registerName("date")) : nil;
				SEL connSel = sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:");
				if (class_respondsToSelector(object_getClass(g_sb_ck_provider), connSel)) {
					((void (*)(id, SEL, id, id))objc_msgSend)(g_sb_ck_provider, connSel, g_sb_ck_active_uuid, nowDate);
					__atomic_store_n(&g_sb_ck_reported_conn, 1, __ATOMIC_RELEASE);
					say("hakios: sb-ck-keeper: synced connected timer (voice_state=3)\n");
				}
			}
		}
	});
}

static void sb_ck_keeper_ensure_call_impl(const char *reason, int retry_left);

static void __attribute__((unused))
sb_ck_keeper_ensure_call_impl(const char *reason, int retry_left)
{
	int st = sysctl_int("kern.hakios.voice_call_state");
	if (st != 1 && st != 3) {
		return;
	}
	if (!sb_ck_keeper_init_once()) {
		dispatch_async(dispatch_get_main_queue(), ^{
			hakios_present_outgoing_incall(NO, "sb-ck-init-fallback");
		});
		return;
	}
	if (__atomic_exchange_n(&g_sb_ck_busy, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	const char *why = reason ? reason : "fallback";
	dispatch_async(g_sb_ck_queue, ^{
		int cur = sysctl_int("kern.hakios.voice_call_state");
		if (cur != 1 && cur != 3) {
			__atomic_store_n(&g_sb_ck_busy, 0, __ATOMIC_RELEASE);
			return;
		}
		if (g_sb_ck_active_uuid != nil) {
			if (cur == 3 && !__atomic_load_n(&g_sb_ck_reported_conn, __ATOMIC_ACQUIRE)) {
				Class dateCls = objc_getClass("NSDate");
				id nowDate = dateCls ? ((id (*)(Class, SEL))objc_msgSend)(dateCls, sel_registerName("date")) : nil;
				((void (*)(id, SEL, id, id))objc_msgSend)(g_sb_ck_provider,
				    sel_registerName("reportOutgoingCallWithUUID:connectedAtDate:"), g_sb_ck_active_uuid, nowDate);
				__atomic_store_n(&g_sb_ck_reported_conn, 1, __ATOMIC_RELEASE);
			}
			__atomic_store_n(&g_sb_ck_busy, 0, __ATOMIC_RELEASE);
			dispatch_async(dispatch_get_main_queue(), ^{
				if (!g_sb_outgoing_ending) {
					hakios_present_outgoing_incall(NO, "sb-ck-anchored-reuse");
				}
			});
			return;
		}
		char num[64] = "";
		size_t nsz = sizeof(num) - 1;
		if (sysctlbyname("kern.hakios.voice_number", num, &nsz, NULL, 0) != 0 || num[0] == '\0') {
			snprintf(num, sizeof(num), "10099");
		}
		Class uuidCls = objc_getClass("NSUUID");
		Class strCls = objc_getClass("NSString");
		Class hdlCls = objc_getClass("CXHandle");
		Class actCls = objc_getClass("CXStartCallAction");
		Class txCls = objc_getClass("CXTransaction");
		if (!uuidCls || !strCls || !hdlCls || !actCls || !txCls) {
			__atomic_store_n(&g_sb_ck_busy, 0, __ATOMIC_RELEASE);
			return;
		}
		id uuid = ((id (*)(Class, SEL))objc_msgSend)(uuidCls, sel_registerName("UUID"));
		id numStr = ((id (*)(Class, SEL, const char *))objc_msgSend)(strCls, sel_registerName("stringWithUTF8String:"), num);
		id hdl = ((id (*)(id, SEL, long, id))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(hdlCls, sel_registerName("alloc")),
		    sel_registerName("initWithType:value:"), 2, numStr);
		id act = ((id (*)(id, SEL, id, id))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(actCls, sel_registerName("alloc")),
		    sel_registerName("initWithCallUUID:handle:"), uuid, hdl);
		id tx = ((id (*)(id, SEL, id))objc_msgSend)(
		    ((id (*)(Class, SEL))objc_msgSend)(txCls, sel_registerName("alloc")),
		    sel_registerName("initWithAction:"), act);
		if (hdl) SEND(void, hdl, "release");
		if (act) SEND(void, act, "release");
		if (tx) {
			say("hakios: sb-ck-keeper: anchoring CallKit call num=\"%s\" state=%d reason=%s\n", num, cur, why);
			((void (*)(id, SEL, id, void (^)(id)))objc_msgSend)(g_sb_ck_controller,
			    sel_registerName("requestTransaction:completion:"), tx, ^(id err) {
				__atomic_store_n(&g_sb_ck_busy, 0, __ATOMIC_RELEASE);
				if (err != nil) {
					say("hakios: sb-ck-keeper: requestTransaction err=%p (retry_left=%d)\n", (void *)err, retry_left);
					if (retry_left > 0) {
						dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250LL * NSEC_PER_MSEC), g_sb_ck_queue, ^{
							sb_ck_keeper_ensure_call_impl("retry", retry_left - 1);
						});
					} else {
						dispatch_async(dispatch_get_main_queue(), ^{
							if (!g_sb_outgoing_ending) {
								hakios_present_outgoing_incall(NO, "sb-ck-err-fallback");
							}
						});
					}
				}
			});
			SEND(void, tx, "release");
		} else {
			__atomic_store_n(&g_sb_ck_busy, 0, __ATOMIC_RELEASE);
		}
	});
}

static void
sb_ck_keeper_ensure_call(const char *reason)
{
	/* r433/r435 纯原版蜂窝通话：统一委托 callservicesd 进程内原生 com.apple.coretelephony 锚定；
	 * r435 增加 1000ms 单调时钟物理节流，彻底封死任何跨进程通知洪峰或乒乓死循环！ */
	int st = sysctl_int("kern.hakios.voice_call_state");
	if (st != 1 && st != 3) {
		return;
	}
	static uint64_t s_last_delegate_ms = 0;
	struct timespec ts;
	uint64_t nowMs = 0;
	if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
		nowMs = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000LL);
	}
	if (nowMs > 0 && s_last_delegate_ms > 0 && nowMs >= s_last_delegate_ms && (nowMs - s_last_delegate_ms) < 1000ULL) {
		return;
	}
	s_last_delegate_ms = nowMs;
	uint32_t gen = g_sb_outgoing_gen;
	say("hakios: sb-ck-keeper: delegating outgoing anchor to callservicesd com.apple.coretelephony (state=%d reason=%s)\n",
	    st, reason ? reason : "fallback");
	notify_post("com.hakios.voice.csd-anchor-outgoing");
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (gen != g_sb_outgoing_gen || g_sb_outgoing_ending) {
			return;
		}
		int cur = sysctl_int("kern.hakios.voice_call_state");
		if (cur != 1 && cur != 3) {
			return;
		}
		BOOL activeValid = NO;
		if (g_sb_outgoing_alert_handle != nil) {
			activeValid = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
		}
		if (!activeValid) {
			hakios_present_outgoing_incall(NO, "csd-tel-fallback");
		}
	});
}

static void
hakios_ra_did_deactivate(id self, SEL _cmd, id handle)
{
	(void)self; (void)_cmd;
	int st = sysctl_int("kern.hakios.voice_call_state");
	say("hakios: SpringBoard SBSRemoteAlert observer -> didDeactivate hdl=%p (voice_state=%d)\n", (void *)handle, st);
	if (st != 1 && st != 3) {
		return;
	}
	id hRet = handle ? ((id (*)(id, SEL))objc_msgSend)(handle, sel_registerName("retain")) : nil;
	dispatch_async(dispatch_get_main_queue(), ^{
		if (!g_sb_outgoing_ending) {
			sb_incall_pill_set_active(YES);
		}
		if (hRet != nil && hRet == g_sb_outgoing_alert_handle && !g_sb_outgoing_ending) {
			int cur = sysctl_int("kern.hakios.voice_call_state");
			time_t age = time(NULL) - g_sb_outgoing_alert_at;
			/* 仅在起呼/接通前 2s 冷启窗口内最多自动救回 1 次，彻底杜绝反复拉起死循环 */
			if ((cur == 1 || cur == 3) && age <= 2 && g_sb_outgoing_recover_count < 1) {
				uint32_t gen = g_sb_outgoing_gen;
				g_sb_outgoing_recover_count++;
				int tryNo = g_sb_outgoing_recover_count;
				say("hakios: SpringBoard SBSRemoteAlert scheduling deactivate recovery #%d (hdl=%p state=%d age=%lds)\n",
				    tryNo, (void *)hRet, cur, (long)age);
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
					if (gen != g_sb_outgoing_gen || g_sb_outgoing_ending) {
						return;
					}
					int s2 = sysctl_int("kern.hakios.voice_call_state");
					if (s2 != 1 && s2 != 3) {
						return;
					}
					BOOL needRecreate = YES;
					if (g_sb_outgoing_alert_handle != nil) {
						BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
						BOOL a = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isActive"));
						if (v && a) {
							return;
						}
						needRecreate = !v;
					}
					hakios_present_outgoing_incall(needRecreate, "didDeactivate-recover");
				});
			}
		}
		if (hRet != nil) {
			((void (*)(id, SEL))objc_msgSend)(hRet, sel_registerName("release"));
		}
	});
}

static void
hakios_ra_did_invalidate(id self, SEL _cmd, id handle, id err)
{
	(void)self; (void)_cmd;
	int st = sysctl_int("kern.hakios.voice_call_state");
	const char *desc = "(nil)";
	long code = 0;
	if (err != nil) {
		Class ec = object_getClass(err);
		SEL sCode = sel_registerName("code");
		SEL sDesc = sel_registerName("localizedDescription");
		if (class_getInstanceMethod(ec, sCode) != NULL) {
			code = ((long (*)(id, SEL))objc_msgSend)(err, sCode);
		}
		if (class_getInstanceMethod(ec, sDesc) != NULL) {
			id nsDesc = ((id (*)(id, SEL))objc_msgSend)(err, sDesc);
			if (nsDesc != nil && class_getInstanceMethod(object_getClass(nsDesc), sel_registerName("UTF8String")) != NULL) {
				const char *u = ((const char *(*)(id, SEL))objc_msgSend)(nsDesc, sel_registerName("UTF8String"));
				if (u) desc = u;
			}
		}
	}
	say("hakios: SpringBoard SBSRemoteAlert observer -> didInvalidate hdl=%p code=%ld desc=\"%s\" (voice_state=%d)\n",
	    (void *)handle, code, desc, st);
	id hRet = handle ? ((id (*)(id, SEL))objc_msgSend)(handle, sel_registerName("retain")) : nil;
	dispatch_async(dispatch_get_main_queue(), ^{
		BOOL isCurrent = (hRet != nil && hRet == g_sb_outgoing_alert_handle);
		if (isCurrent) {
			id old = g_sb_outgoing_alert_handle;
			g_sb_outgoing_alert_handle = nil;
			((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
		}
		if (isCurrent && !g_sb_outgoing_ending && code != 0) {
			int cur = sysctl_int("kern.hakios.voice_call_state");
			time_t age = time(NULL) - g_sb_outgoing_alert_at;
			/* 通话仍在活跃(1/3)却被 InCallService 异常销毁(code=4)：唯一交由 sb-ck-keeper 锚定后拉起，彻底废除平行 350ms force_recreate 自相残杀！ */
			if ((cur == 1 || cur == 3) && g_sb_outgoing_recover_count < 1) {
				g_sb_outgoing_recover_count++;
				say("hakios: SpringBoard SBSRemoteAlert single-path code=%ld recovery via sb-ck-keeper (state=%d age=%lds)\n",
				    code, cur, (long)age);
				sb_ck_keeper_ensure_call("code4-recover");
			}
		}
		if (hRet != nil) {
			((void (*)(id, SEL))objc_msgSend)(hRet, sel_registerName("release"));
		}
	});
}

static id
hakios_ra_observer_singleton(void)
{
	static id s_obs = nil;
	if (s_obs != nil) {
		return s_obs;
	}
	Class cls = objc_getClass("HakiosRemoteAlertObs");
	if (!cls) {
		Class nsObj = objc_getClass("NSObject");
		cls = objc_allocateClassPair(nsObj, "HakiosRemoteAlertObs", 0);
		if (cls) {
			Protocol *p = objc_getProtocol("SBSRemoteAlertHandleObserver");
			if (p) class_addProtocol(cls, p);
			class_addMethod(cls, sel_registerName("remoteAlertHandleDidActivate:"), (IMP)hakios_ra_did_activate, "v@:@");
			class_addMethod(cls, sel_registerName("remoteAlertHandleDidDeactivate:"), (IMP)hakios_ra_did_deactivate, "v@:@");
			class_addMethod(cls, sel_registerName("remoteAlertHandle:didInvalidateWithError:"), (IMP)hakios_ra_did_invalidate, "v@:@@");
			objc_registerClassPair(cls);
		}
	}
	if (cls) {
		s_obs = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("new"));
	}
	return s_obs;
}

static void
hakios_present_outgoing_incall(BOOL force_recreate, const char *reason)
{
	int vstate = sysctl_int("kern.hakios.voice_call_state");
	if ((vstate != 1 && vstate != 3) || g_sb_outgoing_ending) {
		return;
	}
	static void *s_sbs = NULL;
	if (!s_sbs) {
		s_sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
	}
	Class defCls = objc_getClass("SBSRemoteAlertDefinition");
	Class cfgCls = objc_getClass("SBSRemoteAlertConfigurationContext");
	Class actCls = objc_getClass("SBSRemoteAlertActivationContext");
	Class hdlCls = objc_getClass("SBSRemoteAlertHandle");
	if (!defCls || !cfgCls || !actCls || !hdlCls) {
		say("hakios: SpringBoard SBSRemoteAlert classes unavailable (def=%p cfg=%p act=%p hdl=%p)\n",
		    (void *)defCls, (void *)cfgCls, (void *)actCls, (void *)hdlCls);
		return;
	}
	time_t now = time(NULL);
	if (!force_recreate && g_sb_outgoing_alert_handle != nil) {
		BOOL stillValid = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
		BOOL stillActive = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isActive"));
		if (stillValid && stillActive) {
			say("hakios: SpringBoard reuse active/pending SBSRemoteAlert handle=%p (valid=1 active=1 age=%lds reason=%s)\n",
			    (void *)g_sb_outgoing_alert_handle, (long)(now - g_sb_outgoing_handle_at), reason ? reason : "?");
			return;
		}
		if (stillValid && !stillActive) {
			/* 刚创建不足 2 秒且尚未完成激活时统一等待当前激活落地，严禁任何来源反复重激活打断起呼 */
			if ((now - g_sb_outgoing_handle_at) < 2) {
				say("hakios: SpringBoard reuse active/pending SBSRemoteAlert handle=%p (valid=1 active=0 age=%lds reason=%s)\n",
				    (void *)g_sb_outgoing_alert_handle, (long)(now - g_sb_outgoing_handle_at), reason ? reason : "?");
				return;
			}
			id actRe = hakios_make_ra_activation_context(actCls);
			((void (*)(id, SEL, id))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("activateWithContext:"), actRe);
			if (actRe != nil) {
				((void (*)(id, SEL))objc_msgSend)(actRe, sel_registerName("release"));
			}
			g_sb_outgoing_handle_at = now;
			say("hakios: SpringBoard SBSRemoteAlert re-activated handle=%p during active call (state=%d reason=%s)\n",
			    (void *)g_sb_outgoing_alert_handle, vstate, reason ? reason : "?");
			return;
		}
	}

	unlock();
	if (g_sb_outgoing_alert_handle != nil) {
		id old = g_sb_outgoing_alert_handle;
		g_sb_outgoing_alert_handle = nil;
		SEL invSel = sel_registerName("invalidate");
		if (class_getInstanceMethod(object_getClass(old), invSel) != NULL) {
			((void (*)(id, SEL))objc_msgSend)(old, invSel);
		}
		((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
	}

	CFStringRef svc = CFSTR("com.apple.InCallService");
	CFStringRef vc = CFSTR("PHInCallRemoteAlertShellViewController");
	id defAlloc = ((id (*)(Class, SEL))objc_msgSend)(defCls, sel_registerName("alloc"));
	id def = ((id (*)(id, SEL, id, id))objc_msgSend)(
	    defAlloc, sel_registerName("initWithServiceName:viewControllerClassName:"), (id)svc, (id)vc);
	id cfg = ((id (*)(Class, SEL))objc_msgSend)(cfgCls, sel_registerName("new"));
	id hdl = ((id (*)(Class, SEL, id, id))objc_msgSend)(
	    hdlCls, sel_registerName("newHandleWithDefinition:configurationContext:"), def, cfg);
	id act = hakios_make_ra_activation_context(actCls);
	if (hdl != nil) {
		/* newHandleWithDefinition:configurationContext: 已携带 +1 所有权，直接托管给全局变量 */
		g_sb_outgoing_alert_handle = hdl;
		g_sb_outgoing_handle_at = now;
		if (g_sb_outgoing_alert_at == 0) {
			g_sb_outgoing_alert_at = now;
		}
		uint32_t myGen = g_sb_outgoing_gen;
		id obs = hakios_ra_observer_singleton();
		if (obs != nil && class_getInstanceMethod(object_getClass(hdl), sel_registerName("registerObserver:")) != NULL) {
			((void (*)(id, SEL, id))objc_msgSend)(hdl, sel_registerName("registerObserver:"), obs);
		}
		((void (*)(id, SEL, id))objc_msgSend)(hdl, sel_registerName("activateWithContext:"), act);
		BOOL valid = ((BOOL (*)(id, SEL))objc_msgSend)(hdl, sel_registerName("isValid"));
		BOOL active = ((BOOL (*)(id, SEL))objc_msgSend)(hdl, sel_registerName("isActive"));
		say("hakios: SpringBoard activated native SBSRemoteAlert InCallService (PHInCallRemoteAlertShellViewController, state=%d hdl=%p valid=%d active=%d reason=%s)\n",
		    vstate, (void *)hdl, (int)valid, (int)active, reason ? reason : "?");

		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 600LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if (myGen == g_sb_outgoing_gen && !g_sb_outgoing_ending && g_sb_outgoing_alert_handle != nil) {
				BOOL v2 = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
				BOOL a2 = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isActive"));
				say("hakios: SpringBoard SBSRemoteAlert +600ms verify hdl=%p valid=%d active=%d\n",
				    (void *)g_sb_outgoing_alert_handle, (int)v2, (int)a2);
			}
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2200LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if (myGen == g_sb_outgoing_gen && !g_sb_outgoing_ending) {
				int cur_st = sysctl_int("kern.hakios.voice_call_state");
				BOOL v3 = g_sb_outgoing_alert_handle ? ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid")) : NO;
				BOOL a3 = g_sb_outgoing_alert_handle ? ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isActive")) : NO;
				say("hakios: SpringBoard SBSRemoteAlert +2200ms verify hdl=%p valid=%d active=%d voice_state=%d\n",
				    (void *)g_sb_outgoing_alert_handle, (int)v3, (int)a3, cur_st);
				if (!v3 && (cur_st == 1 || cur_st == 3) && (time(NULL) - g_sb_outgoing_alert_at) <= 3 && g_sb_outgoing_recover_count < 1) {
					g_sb_outgoing_recover_count++;
					sb_ck_keeper_ensure_call("verify-2200ms");
				} else if (v3 && !a3 && (cur_st == 1 || cur_st == 3) && g_sb_outgoing_recover_count < 1) {
					/* r439: 通话活跃但 RemoteAlert 被其他 App 切前台挤住卡在 pending (valid=1 active=0)，立即强制重推置顶一次，消除 4.5s 延迟 */
					g_sb_outgoing_recover_count++;
					Class actClsRe = objc_getClass("SBSRemoteAlertActivationContext");
					id actRe = hakios_make_ra_activation_context(actClsRe);
					((void (*)(id, SEL, id))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("activateWithContext:"), actRe);
					if (actRe != nil) {
						((void (*)(id, SEL))objc_msgSend)(actRe, sel_registerName("release"));
					}
					say("hakios: SpringBoard SBSRemoteAlert re-pushed pending handle=%p at +2200ms (state=%d)\n",
					    (void *)g_sb_outgoing_alert_handle, cur_st);
				}
			}
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4500LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if (myGen == g_sb_outgoing_gen && !g_sb_outgoing_ending) {
				int cur_st = sysctl_int("kern.hakios.voice_call_state");
				BOOL v4 = g_sb_outgoing_alert_handle ? ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid")) : NO;
				BOOL a4 = g_sb_outgoing_alert_handle ? ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isActive")) : NO;
				say("hakios: SpringBoard SBSRemoteAlert +4500ms verify hdl=%p valid=%d active=%d voice_state=%d\n",
				    (void *)g_sb_outgoing_alert_handle, (int)v4, (int)a4, cur_st);
			}
		});
	} else {
		say("hakios: SpringBoard SBSRemoteAlert newHandle returned nil (state=%d def=%p cfg=%p)\n",
		    vstate, (void *)def, (void *)cfg);
	}
	if (act != nil) ((void (*)(id, SEL))objc_msgSend)(act, sel_registerName("release"));
	if (cfg != nil) ((void (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("release"));
	if (def != nil) ((void (*)(id, SEL))objc_msgSend)(def, sel_registerName("release"));
}

/* ---- SpringBoard 总闸门：彻底阻止来电振铃/接听期间外部进程把 MobilePhone 拨号盘推到前台 ---- */
static void (*g_orig_sb_handle_open_app)(id, SEL, id, id, id) = NULL;

static void
hakios_sb_handle_open_app_hook(id self, SEL _cmd, id service, id req, id completion)
{
	if (req != nil) {
		Class rc = object_getClass(req);
		SEL sBid = sel_registerName("bundleIdentifier");
		id bidObj = (rc && class_getInstanceMethod(rc, sBid) != NULL)
		    ? ((id (*)(id, SEL))objc_msgSend)(req, sBid) : nil;
		const char *bid = (bidObj != nil && class_getInstanceMethod(object_getClass(bidObj), sel_registerName("UTF8String")) != NULL)
		    ? ((const char *(*)(id, SEL))objc_msgSend)(bidObj, sel_registerName("UTF8String")) : NULL;
		BOOL isMobilePhone = (bid != NULL && strcmp(bid, "com.apple.mobilephone") == 0);
		BOOL isSpringBoard = (bid != NULL && strcmp(bid, "com.apple.springboard") == 0);
		if (isMobilePhone || isSpringBoard) {
			int vstate = sysctl_int("kern.hakios.voice_call_state");
			if ((isMobilePhone && (vstate == 2 || vstate == 3)) ||
			    (isSpringBoard && (vstate == 1 || vstate == 2 || vstate == 3))) {
				/* 检查是否为后台挂起静默唤醒 (ActivateSuspended=YES)：后台唤醒必须放行以供 CallKit 上报来电 */
				BOOL isSuspended = NO;
				SEL sOpts = sel_registerName("options");
				id opts = (class_getInstanceMethod(rc, sOpts) != NULL)
				    ? ((id (*)(id, SEL))objc_msgSend)(req, sOpts) : nil;
				if (opts != nil) {
					SEL sDict = sel_registerName("dictionary");
					id dict = (class_getInstanceMethod(object_getClass(opts), sDict) != NULL)
					    ? ((id (*)(id, SEL))objc_msgSend)(opts, sDict) : nil;
					if (dict != nil && class_getInstanceMethod(object_getClass(dict), sel_registerName("objectForKey:")) != NULL) {
						CFStringRef kSusp = CFSTR("__ActivateSuspended");
						void *sym = dlsym(RTLD_DEFAULT, "FBSOpenApplicationOptionKeyActivateSuspended");
						if (sym && *(CFStringRef *)sym != NULL) {
							kSusp = *(CFStringRef *)sym;
						}
						id val = ((id (*)(id, SEL, id))objc_msgSend)(dict, sel_registerName("objectForKey:"), (id)kSusp);
						if (val != nil && class_getInstanceMethod(object_getClass(val), sel_registerName("boolValue")) != NULL) {
							isSuspended = ((BOOL (*)(id, SEL))objc_msgSend)(val, sel_registerName("boolValue"));
						}
					}
				}
				/* 识别请求来源进程：允许 SpringBoard 自身（用户手点图标），拦截 callservicesd/InCallService 强切拨号盘或把宿主 SpringBoard 推前台挤退 InCallService */
				const char *clientName = "unknown";
				SEL sClient = sel_registerName("clientProcess");
				id client = (class_getInstanceMethod(rc, sClient) != NULL)
				    ? ((id (*)(id, SEL))objc_msgSend)(req, sClient) : nil;
				if (client != nil) {
					Class cc = object_getClass(client);
					id cnameObj = nil;
					if (class_getInstanceMethod(cc, sel_registerName("name")) != NULL) {
						cnameObj = ((id (*)(id, SEL))objc_msgSend)(client, sel_registerName("name"));
					}
					if (cnameObj == nil && class_getInstanceMethod(cc, sel_registerName("bundleIdentifier")) != NULL) {
						cnameObj = ((id (*)(id, SEL))objc_msgSend)(client, sel_registerName("bundleIdentifier"));
					}
					if (cnameObj != nil && class_getInstanceMethod(object_getClass(cnameObj), sel_registerName("UTF8String")) != NULL) {
						const char *u = ((const char *(*)(id, SEL))objc_msgSend)(cnameObj, sel_registerName("UTF8String"));
						if (u && u[0]) clientName = u;
					}
				}
				BOOL fromCallStack = (strstr(clientName, "InCallService") != NULL || strstr(clientName, "callservicesd") != NULL);
				BOOL shouldBlock = !isSuspended && (isMobilePhone ? (strcmp(clientName, "SpringBoard") != 0) : fromCallStack);
				if (shouldBlock) {
					say("hakios: SpringBoard: BLOCKED foreground openApplication(%s) from \"%s\" (voice_state=%d suspended=0) -> keep InCallService\n",
					    bid, clientName, vstate);
					if (completion != nil) {
						void (^cb)(id) = (void (^)(id))completion;
						cb(nil);
					}
					if (vstate == 3) {
						dispatch_async(dispatch_get_main_queue(), ^{
							if (sysctl_int("kern.hakios.voice_call_state") == 3) {
								if (g_sb_outgoing_ending || g_sb_outgoing_alert_handle == nil) {
									g_sb_outgoing_ending = 0;
									g_sb_outgoing_gen++;
									g_sb_outgoing_alert_at = time(NULL);
									g_sb_outgoing_recover_count = 0;
								}
								hakios_present_outgoing_incall(NO, "block-mp-fg");
							}
						});
					}
					return;
				}
				say("hakios: SpringBoard: allowed openApplication(com.apple.mobilephone) from \"%s\" (voice_state=%d suspended=%d)\n",
				    clientName, vstate, (int)isSuspended);
			}
		}
	}
	if (g_orig_sb_handle_open_app) {
		g_orig_sb_handle_open_app(self, _cmd, service, req, completion);
	}
}

static void
sb_arm_incoming_dialer_shield(void)
{
	if (g_orig_sb_handle_open_app != NULL) {
		return;
	}
	SEL targetSel = sel_registerName("systemService:handleOpenApplicationRequest:withCompletion:");
	static const char *const candidates[] = { "SBMainWorkspace", "SpringBoard", "FBSystemService", NULL };
	for (int i = 0; candidates[i] != NULL; i++) {
		Class cls = objc_getClass(candidates[i]);
		if (!cls) continue;
		unsigned int mc = 0;
		Method *ms = class_copyMethodList(cls, &mc);
		if (ms) {
			for (unsigned int k = 0; k < mc; k++) {
				if (method_getName(ms[k]) == targetSel && method_getImplementation(ms[k]) != (IMP)hakios_sb_handle_open_app_hook) {
					g_orig_sb_handle_open_app = (void (*)(id, SEL, id, id, id))method_setImplementation(ms[k], (IMP)hakios_sb_handle_open_app_hook);
					say("hakios: SpringBoard: armed incoming-dialer shield on -[%s systemService:handleOpenApplicationRequest:withCompletion:]\n",
					    candidates[i]);
					free(ms);
					return;
				}
			}
			free(ms);
		}
	}
}

/* ---- r397/r398/r400 原生绿色通话状态栏胶囊 (SBSStatusBarStyleOverridesAssertion + SBStatusBarTapManager) + 桌面电话图标秒回 InCallService ---- */
static id g_sb_incall_pill_assertion = nil;
static void (*g_orig_sbui_activate_app)(id, SEL, id, id, id, id, id) = NULL;
static BOOL (*g_orig_sb_tap_can_handle)(id, SEL, unsigned long long) = NULL;
static BOOL (*g_orig_sb_tap_handle)(id, SEL, unsigned long long) = NULL;

static void
sb_restore_incall_from_pill_or_icon(const char *reason)
{
	int st = sysctl_int("kern.hakios.voice_call_state");
	if (st != 1 && st != 3) {
		return;
	}
	/* r422: 点绿条/电话图标切回通话 UI：无 CallKit 锚定时先交 sb-ck-keeper 单通道锚定再唯一拉起，绝不无锚硬拉或并发双拉 */
	notify_post("com.hakios.voice.ensure-ck");
	g_sb_outgoing_ending = 0;
	BOOL needRecreate = YES;
	if (g_sb_outgoing_alert_handle != nil) {
		BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
		needRecreate = !v;
	}
	if (needRecreate && !sb_ck_has_any_anchor_recent()) {
		sb_ck_keeper_ensure_call(reason ? reason : "pill-restore");
		return;
	}
	hakios_present_outgoing_incall(NO, reason);
}

static BOOL
sb_tap_mgr_can_handle_hook(id self, SEL _cmd, unsigned long long overrides)
{
	if ((overrides & 1ULL) != 0) {
		int st = sysctl_int("kern.hakios.voice_call_state");
		if (st == 1 || st == 3) {
			return YES;
		}
	}
	return g_orig_sb_tap_can_handle ? g_orig_sb_tap_can_handle(self, _cmd, overrides) : NO;
}

static BOOL
sb_tap_mgr_handle_hook(id self, SEL _cmd, unsigned long long overrides)
{
	if ((overrides & 1ULL) != 0) {
		int st = sysctl_int("kern.hakios.voice_call_state");
		if (st == 1 || st == 3) {
			say("hakios: SpringBoard: SBStatusBarTapManager green in-call pill tapped (overrides=0x%llx state=%d) -> restoring InCallService\n",
			    overrides, st);
			sb_restore_incall_from_pill_or_icon("green-pill-tap-mgr");
			return YES;
		}
	}
	return g_orig_sb_tap_handle ? g_orig_sb_tap_handle(self, _cmd, overrides) : NO;
}

static void
sb_incall_pill_set_active(BOOL active)
{
	if (active) {
		if (g_sb_incall_pill_assertion != nil) {
			return;
		}
		(void)dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_LAZY);
		Class aCls = objc_getClass("SBSStatusBarStyleOverridesAssertion");
		SEL sMake = sel_registerName("assertionWithStatusBarStyleOverrides:forPID:exclusive:showsWhenForeground:");
		if (!aCls || class_getClassMethod(aCls, sMake) == NULL) {
			say("hakios: SpringBoard: SBSStatusBarStyleOverridesAssertion unavailable\n");
			return;
		}
		id a = ((id (*)(Class, SEL, unsigned long long, int, BOOL, BOOL))objc_msgSend)(
		    aCls, sMake, 1ULL, (int)getpid(), NO, YES);
		if (a == nil) {
			return;
		}
		((id (*)(id, SEL))objc_msgSend)(a, sel_registerName("retain"));
		g_sb_incall_pill_assertion = a;
		SEL sAcq = sel_registerName("acquireWithHandler:invalidationHandler:");
		if (class_getInstanceMethod(object_getClass(a), sAcq) != NULL) {
			id aPtr = a;
			void (^acqBlk)(BOOL) = ^(BOOL ok) {
				say("hakios: SpringBoard: native green in-call status bar pill acquired (ok=%d)\n", (int)ok);
				if (!ok) {
					dispatch_async(dispatch_get_main_queue(), ^{
						if (g_sb_incall_pill_assertion == aPtr) {
							id old = g_sb_incall_pill_assertion;
							g_sb_incall_pill_assertion = nil;
							((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
						}
					});
				}
			};
			void (^invBlk)(void) = ^{
				say("hakios: SpringBoard: native green in-call status bar pill invalidated by system -> clearing stale ref\n");
				/* r423: 必须清空被系统回收的僵尸指针，否则此后 sb_incall_pill_set_active(YES) 永远短路跳过导致绿条永久消失！ */
				dispatch_async(dispatch_get_main_queue(), ^{
					if (g_sb_incall_pill_assertion == aPtr) {
						id old = g_sb_incall_pill_assertion;
						g_sb_incall_pill_assertion = nil;
						((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
					}
					int curSt = sysctl_int("kern.hakios.voice_call_state");
					if ((curSt == 1 || curSt == 3) && !g_sb_outgoing_ending) {
						dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
							int s2 = sysctl_int("kern.hakios.voice_call_state");
							if ((s2 == 1 || s2 == 3) && !g_sb_outgoing_ending && g_sb_incall_pill_assertion == nil) {
								sb_incall_pill_set_active(YES);
							}
						});
					}
				});
			};
			((void (*)(id, SEL, id, id))objc_msgSend)(a, sAcq, (id)acqBlk, (id)invBlk);
		}
	} else {
		if (g_sb_incall_pill_assertion != nil) {
			id old = g_sb_incall_pill_assertion;
			g_sb_incall_pill_assertion = nil;
			SEL sInv = sel_registerName("invalidate");
			if (class_getInstanceMethod(object_getClass(old), sInv) != NULL) {
				((void (*)(id, SEL))objc_msgSend)(old, sInv);
			}
			((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
			say("hakios: SpringBoard: native green in-call status bar pill cleared on call end\n");
		}
	}
}

static void
sb_incall_pill_keepalive(void)
{
	int vst = sysctl_int("kern.hakios.voice_call_state");
	if ((vst == 1 || vst == 3) && !g_sb_outgoing_ending) {
		/* r428 绿条后置铁律：严禁在 InCallService 完成首次 didActivate 前抢跑申请状态栏覆盖，杜绝首拍撞通道被挤成 didDeactivate */
		if (__atomic_load_n(&g_sb_incall_activated_once, __ATOMIC_ACQUIRE) != 0 &&
		    g_sb_incall_pill_assertion == nil) {
			sb_incall_pill_set_active(YES);
		}
	} else if (vst == 0 && g_sb_incall_pill_assertion != nil) {
		sb_incall_pill_set_active(NO);
	}
}

static void
sb_ui_activate_app_hook(id self, SEL _cmd, id app, id icon, id location, id settings, id actions)
{
	if (app != nil) {
		Class ac = object_getClass(app);
		SEL sBid = sel_registerName("bundleIdentifier");
		id bidObj = (ac && class_getInstanceMethod(ac, sBid) != NULL)
		    ? ((id (*)(id, SEL))objc_msgSend)(app, sBid) : nil;
		const char *bid = (bidObj != nil && class_getInstanceMethod(object_getClass(bidObj), sel_registerName("UTF8String")) != NULL)
		    ? ((const char *(*)(id, SEL))objc_msgSend)(bidObj, sel_registerName("UTF8String")) : NULL;
		if (bid != NULL && strcmp(bid, "com.apple.mobilephone") == 0) {
			int vstate = sysctl_int("kern.hakios.voice_call_state");
			if (vstate == 1 || vstate == 3) {
				say("hakios: SpringBoard: tapped MobilePhone icon during active call (state=%d) -> restoring InCallService\n", vstate);
				sb_restore_incall_from_pill_or_icon("phone-icon-tap");
				return;
			}
		}
	}
	if (g_orig_sbui_activate_app) {
		g_orig_sbui_activate_app(self, _cmd, app, icon, location, settings, actions);
	}
}

/* ---- r397/r400/r402 苹果原生通知横幅引擎 (NCBulletinNotificationSource + BBBulletin + NCBulletinActionRunner点击直达 + UNS XPC穿透沙盒 + SpringBoard直采SMS + 原生三全音) ---- */
static id (*g_orig_nc_src_init)(id, SEL, id, id, id) = NULL;
static void (*g_orig_nc_runner_exec)(id, SEL, id, id, id, id, void (^)(BOOL)) = NULL;
static void (*g_orig_uns_add_req)(id, SEL, id, id, void (^)(id)) = NULL;
static void (*g_orig_uns_req_auth)(id, SEL, unsigned long long, id, void (^)(BOOL, id)) = NULL;
static id g_sb_nc_source = nil;
static id g_sb_nc_observer = nil;
static dispatch_queue_t g_sb_nc_queue = NULL;
static char g_sb_notif_seen_ids[16][64];
static int g_sb_notif_seen_idx = 0;
static volatile uint32_t g_sb_last_sms_rx_seq = 0;
static long g_sb_boot_epoch = 0;

static long
sb_boot_epoch(void)
{
	if (g_sb_boot_epoch != 0) return g_sb_boot_epoch;
	struct timeval bt;
	memset(&bt, 0, sizeof(bt));
	size_t sz = sizeof(bt);
	if (sysctlbyname("kern.boottime", &bt, &sz, NULL, 0) == 0 && bt.tv_sec > 0) {
		g_sb_boot_epoch = (long)bt.tv_sec;
	} else {
		g_sb_boot_epoch = (long)time(NULL);
	}
	return g_sb_boot_epoch;
}

static void
sb_nc_runner_exec_hook(id self, SEL _cmd, id action, id origin, id endpoint, id params, void (^completion)(BOOL))
{
	id bul = nil;
	if (self != nil && class_getInstanceMethod(object_getClass(self), sel_registerName("bulletin")) != NULL) {
		bul = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("bulletin"));
	}
	if (bul != nil) {
		Class bc = object_getClass(bul);
		id bIdObj = (class_getInstanceMethod(bc, sel_registerName("bulletinID")) != NULL)
		    ? ((id (*)(id, SEL))objc_msgSend)(bul, sel_registerName("bulletinID")) : nil;
		const char *bId = (bIdObj != nil && class_getInstanceMethod(object_getClass(bIdObj), sel_registerName("UTF8String")) != NULL)
		    ? ((const char *(*)(id, SEL))objc_msgSend)(bIdObj, sel_registerName("UTF8String")) : NULL;
		if (bId != NULL && (strncmp(bId, "hakios-", 7) == 0 || strncmp(bId, "tp-", 3) == 0 || strncmp(bId, "tpl-", 4) == 0)) {
			id secObj = (class_getInstanceMethod(bc, sel_registerName("sectionID")) != NULL)
			    ? ((id (*)(id, SEL))objc_msgSend)(bul, sel_registerName("sectionID")) : nil;
			const char *sec = (secObj != nil && class_getInstanceMethod(object_getClass(secObj), sel_registerName("UTF8String")) != NULL)
			    ? ((const char *(*)(id, SEL))objc_msgSend)(secObj, sel_registerName("UTF8String")) : NULL;
			if (sec != NULL && sec[0] != '\0') {
				char *bidCopy = strdup(sec);
				id bulRet = ((id (*)(id, SEL))objc_msgSend)(bul, sel_registerName("retain"));
				void (^cbCopy)(BOOL) = completion ? Block_copy(completion) : NULL;
				dispatch_async(dispatch_get_main_queue(), ^{
					unlock();
					BOOL ok = NO;
					CFStringRef cfBid = bidCopy ? CFStringCreateWithCString(kCFAllocatorDefault, bidCopy, kCFStringEncodingUTF8) : NULL;
					if (cfBid != NULL) {
						id sbApp = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
						SEL launchSel = sel_registerName("launchApplicationWithIdentifier:suspended:");
						if (sbApp != nil && class_getInstanceMethod(object_getClass(sbApp), launchSel) != NULL) {
							ok = ((BOOL (*)(id, SEL, id, BOOL))objc_msgSend)(sbApp, launchSel, (id)cfBid, NO);
						}
						CFRelease(cfBid);
					}
					say("hakios: SpringBoard: native banner tapped -> launched %s (ok=%d)\n",
					    bidCopy ? bidCopy : "?", (int)ok);
					if (g_sb_nc_source != nil && g_sb_nc_queue != NULL && bulRet != nil) {
						id src = g_sb_nc_source;
						id obs = g_sb_nc_observer;
						dispatch_async(g_sb_nc_queue, ^{
							SEL sRem = sel_registerName("observer:removeBulletin:");
							if (class_getInstanceMethod(object_getClass(src), sRem) != NULL) {
								((void (*)(id, SEL, id, id))objc_msgSend)(src, sRem, obs, bulRet);
							}
							((void (*)(id, SEL))objc_msgSend)(bulRet, sel_registerName("release"));
						});
					} else if (bulRet != nil) {
						((void (*)(id, SEL))objc_msgSend)(bulRet, sel_registerName("release"));
					}
					if (cbCopy != NULL) {
						cbCopy(YES);
						Block_release(cbCopy);
					}
					free(bidCopy);
				});
				return;
			}
		}
	}
	if (g_orig_nc_runner_exec) {
		g_orig_nc_runner_exec(self, _cmd, action, origin, endpoint, params, completion);
	} else if (completion) {
		completion(NO);
	}
}

static void
sb_capture_nc_source_objects(id src, id obs, id queueObj)
{
	if (src == nil) return;
	g_sb_nc_source = src;
	if (obs == nil) {
		Ivar ivObs = class_getInstanceVariable(object_getClass(src), "_observer");
		if (ivObs) obs = object_getIvar(src, ivObs);
	}
	if (queueObj == nil) {
		Ivar ivQ = class_getInstanceVariable(object_getClass(src), "_queue");
		if (ivQ) queueObj = object_getIvar(src, ivQ);
	}
	if (obs != nil) g_sb_nc_observer = obs;
	if (queueObj != nil) g_sb_nc_queue = (dispatch_queue_t)queueObj;
}

static id
sb_nc_source_init_hook(id self, SEL _cmd, id dispatcher, id observer, id queue)
{
	id ret = g_orig_nc_src_init ? g_orig_nc_src_init(self, _cmd, dispatcher, observer, queue) : nil;
	if (ret != nil) {
		sb_capture_nc_source_objects(ret, observer, queue);
		say("hakios: SpringBoard: captured native NCBulletinNotificationSource=%p obs=%p q=%p\n",
		    (void *)g_sb_nc_source, (void *)g_sb_nc_observer, (void *)g_sb_nc_queue);
	}
	return ret;
}

static void
sb_try_find_existing_nc_source(void)
{
	if (g_sb_nc_source != nil && g_sb_nc_queue != NULL) {
		return;
	}
	Class uiAppCls = objc_getClass("UIApplication");
	id sbApp = (uiAppCls && class_getClassMethod(uiAppCls, sel_registerName("sharedApplication")))
	    ? ((id (*)(Class, SEL))objc_msgSend)(uiAppCls, sel_registerName("sharedApplication")) : nil;
	if (sbApp == nil) return;
	id nd = nil;
	SEL sNd = sel_registerName("notificationDispatcher");
	if (class_getInstanceMethod(object_getClass(sbApp), sNd) != NULL) {
		nd = ((id (*)(id, SEL))objc_msgSend)(sbApp, sNd);
	}
	if (nd == nil) {
		Ivar iv = class_getInstanceVariable(object_getClass(sbApp), "_notificationDispatcher");
		if (iv) nd = object_getIvar(sbApp, iv);
	}
	if (nd == nil) return;
	id src = nil;
	SEL sSrc = sel_registerName("notificationSource");
	if (class_getInstanceMethod(object_getClass(nd), sSrc) != NULL) {
		src = ((id (*)(id, SEL))objc_msgSend)(nd, sSrc);
	}
	if (src == nil) {
		Ivar iv2 = class_getInstanceVariable(object_getClass(nd), "_notificationSource");
		if (iv2) src = object_getIvar(nd, iv2);
	}
	if (src != nil) {
		sb_capture_nc_source_objects(src, nil, nil);
		say("hakios: SpringBoard: fallback-captured native NCBulletinNotificationSource=%p obs=%p q=%p\n",
		    (void *)g_sb_nc_source, (void *)g_sb_nc_observer, (void *)g_sb_nc_queue);
	}
}

static BOOL
sb_notif_uid_seen_or_record(const char *uid)
{
	if (!uid || !uid[0]) return NO;
	for (int i = 0; i < 16; i++) {
		if (strcmp(g_sb_notif_seen_ids[i], uid) == 0) {
			return YES;
		}
	}
	strlcpy(g_sb_notif_seen_ids[g_sb_notif_seen_idx % 16], uid, sizeof(g_sb_notif_seen_ids[0]));
	g_sb_notif_seen_idx = (g_sb_notif_seen_idx + 1) % 16;
	return NO;
}

static void
sb_post_native_bulletin(const char *bid, const char *title, const char *subtitle, const char *body, const char *uid, const char *toneId)
{
	if (!bid || !bid[0] || !body || !body[0]) {
		return;
	}
	if (uid && uid[0] && sb_notif_uid_seen_or_record(uid)) {
		return;
	}
	sb_try_find_existing_nc_source();
	if (g_sb_nc_source == nil) {
		say("hakios: SpringBoard: native banner skipped (NCBulletinNotificationSource not ready yet) bid=%s\n", bid);
		return;
	}
	char *cBid = strdup(bid);
	char *cTitle = strdup((title && title[0]) ? title : "");
	char *cSub = strdup((subtitle && subtitle[0]) ? subtitle : "");
	char *cBody = strdup(body);
	char *cTone = strdup((toneId && toneId[0]) ? toneId : "");
	char uidBuf[96];
	if (uid && uid[0]) {
		strlcpy(uidBuf, uid, sizeof(uidBuf));
	} else {
		snprintf(uidBuf, sizeof(uidBuf), "hakios-notif-%ld-%u", (long)time(NULL), arc4random());
	}
	char *cUid = strdup(uidBuf);
	if (!cBid || !cTitle || !cSub || !cBody || !cUid || !cTone) {
		free(cBid); free(cTitle); free(cSub); free(cBody); free(cUid); free(cTone);
		return;
	}
	dispatch_queue_t targetQ = g_sb_nc_queue ? g_sb_nc_queue : dispatch_get_main_queue();
	dispatch_async(targetQ, ^{
		(void)dlopen("/System/Library/PrivateFrameworks/BulletinBoard.framework/BulletinBoard", RTLD_LAZY);
		Class bCls = objc_getClass("BBBulletin");
		Class siCls = objc_getClass("BBSectionInfo");
		Class actCls = objc_getClass("BBAction");
		Class dateCls = objc_getClass("NSDate");
		id src = g_sb_nc_source;
		id obs = g_sb_nc_observer;
		if (!src || !bCls) {
			say("hakios: SpringBoard: native banner aborted (src=%p bCls=%p)\n", (void *)src, (void *)bCls);
			free(cBid); free(cTitle); free(cSub); free(cBody); free(cUid); free(cTone);
			return;
		}
		CFStringRef cfBid = CFStringCreateWithCString(kCFAllocatorDefault, cBid, kCFStringEncodingUTF8);
		CFStringRef cfTitle = cTitle[0] ? CFStringCreateWithCString(kCFAllocatorDefault, cTitle, kCFStringEncodingUTF8) : NULL;
		CFStringRef cfSub = cSub[0] ? CFStringCreateWithCString(kCFAllocatorDefault, cSub, kCFStringEncodingUTF8) : NULL;
		CFStringRef cfBody = CFStringCreateWithCString(kCFAllocatorDefault, cBody, kCFStringEncodingUTF8);
		CFStringRef cfUid = CFStringCreateWithCString(kCFAllocatorDefault, cUid, kCFStringEncodingUTF8);
		CFStringRef cfTone = cTone[0] ? CFStringCreateWithCString(kCFAllocatorDefault, cTone, kCFStringEncodingUTF8) : NULL;
		if (!cfBid || !cfBody || !cfUid) {
			if (cfBid) CFRelease(cfBid);
			if (cfTitle) CFRelease(cfTitle);
			if (cfSub) CFRelease(cfSub);
			if (cfBody) CFRelease(cfBody);
			if (cfUid) CFRelease(cfUid);
			if (cfTone) CFRelease(cfTone);
			free(cBid); free(cTitle); free(cSub); free(cBody); free(cUid); free(cTone);
			return;
		}
		/* 确保目标 sectionID 在 NCBulletinNotificationSource 中已启用横幅、锁屏与通知中心 */
		if (siCls != Nil) {
			BOOL needSection = YES;
			SEL sMap = sel_registerName("sectionInfoById");
			if (class_getInstanceMethod(object_getClass(src), sMap) != NULL) {
				id map = ((id (*)(id, SEL))objc_msgSend)(src, sMap);
				if (map != nil && class_getInstanceMethod(object_getClass(map), sel_registerName("objectForKey:")) != NULL) {
					id existing = ((id (*)(id, SEL, id))objc_msgSend)(map, sel_registerName("objectForKey:"), (id)cfBid);
					if (existing != nil) {
						SEL sAl = sel_registerName("allowsNotifications");
						BOOL al = (class_getInstanceMethod(object_getClass(existing), sAl) != NULL)
						    ? ((BOOL (*)(id, SEL))objc_msgSend)(existing, sAl) : YES;
						if (al) needSection = NO;
					}
				}
			}
			if (needSection) {
				SEL sDef = sel_registerName("defaultSectionInfoForType:");
				id si = (class_getClassMethod(siCls, sDef) != NULL)
				    ? ((id (*)(Class, SEL, long))objc_msgSend)(siCls, sDef, 0L) : nil;
				if (si != nil) {
					Class sic = object_getClass(si);
					if (class_getInstanceMethod(sic, sel_registerName("setSectionID:")) != NULL)
						((void (*)(id, SEL, id))objc_msgSend)(si, sel_registerName("setSectionID:"), (id)cfBid);
					if (class_getInstanceMethod(sic, sel_registerName("setAllowsNotifications:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(si, sel_registerName("setAllowsNotifications:"), YES);
					if (class_getInstanceMethod(sic, sel_registerName("setAlertType:")) != NULL)
						((void (*)(id, SEL, unsigned long long))objc_msgSend)(si, sel_registerName("setAlertType:"), 1ULL);
					if (class_getInstanceMethod(sic, sel_registerName("setShowsInLockScreen:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(si, sel_registerName("setShowsInLockScreen:"), YES);
					if (class_getInstanceMethod(sic, sel_registerName("setShowsInNotificationCenter:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(si, sel_registerName("setShowsInNotificationCenter:"), YES);
					if (class_getInstanceMethod(sic, sel_registerName("setLockScreenSetting:")) != NULL)
						((void (*)(id, SEL, long))objc_msgSend)(si, sel_registerName("setLockScreenSetting:"), 2L);
					if (class_getInstanceMethod(sic, sel_registerName("setNotificationCenterSetting:")) != NULL)
						((void (*)(id, SEL, long))objc_msgSend)(si, sel_registerName("setNotificationCenterSetting:"), 2L);
					if (class_getInstanceMethod(sic, sel_registerName("setShowsMessagePreview:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(si, sel_registerName("setShowsMessagePreview:"), YES);
					if (class_getInstanceMethod(sic, sel_registerName("setPushSettings:")) != NULL)
						((void (*)(id, SEL, unsigned long long))objc_msgSend)(si, sel_registerName("setPushSettings:"), 7ULL);
					SEL sUpd = sel_registerName("observer:updateSectionInfo:");
					if (class_getInstanceMethod(object_getClass(src), sUpd) != NULL) {
						((void (*)(id, SEL, id, id))objc_msgSend)(src, sUpd, obs, si);
					}
				}
			}
		}
		id b = ((id (*)(Class, SEL))objc_msgSend)(bCls, sel_registerName("new"));
		if (b != nil) {
			Class bc = object_getClass(b);
			id nowDate = (dateCls && class_getClassMethod(dateCls, sel_registerName("date")))
			    ? ((id (*)(Class, SEL))objc_msgSend)(dateCls, sel_registerName("date")) : nil;
			if (class_getInstanceMethod(bc, sel_registerName("setSectionID:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setSectionID:"), (id)cfBid);
			if (class_getInstanceMethod(bc, sel_registerName("setBulletinID:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setBulletinID:"), (id)cfUid);
			if (class_getInstanceMethod(bc, sel_registerName("setRecordID:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setRecordID:"), (id)cfUid);
			if (class_getInstanceMethod(bc, sel_registerName("setPublisherBulletinID:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setPublisherBulletinID:"), (id)cfUid);
			if (cfTitle && class_getInstanceMethod(bc, sel_registerName("setTitle:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setTitle:"), (id)cfTitle);
			if (cfSub && class_getInstanceMethod(bc, sel_registerName("setSubtitle:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setSubtitle:"), (id)cfSub);
			if (class_getInstanceMethod(bc, sel_registerName("setMessage:")) != NULL)
				((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setMessage:"), (id)cfBody);
			if (nowDate != nil) {
				if (class_getInstanceMethod(bc, sel_registerName("setDate:")) != NULL)
					((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setDate:"), nowDate);
				if (class_getInstanceMethod(bc, sel_registerName("setPublicationDate:")) != NULL)
					((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setPublicationDate:"), nowDate);
				if (class_getInstanceMethod(bc, sel_registerName("setRecencyDate:")) != NULL)
					((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setRecencyDate:"), nowDate);
				if (class_getInstanceMethod(bc, sel_registerName("setLastInterruptDate:")) != NULL)
					((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setLastInterruptDate:"), nowDate);
			}
			if (class_getInstanceMethod(bc, sel_registerName("setClearable:")) != NULL)
				((void (*)(id, SEL, BOOL))objc_msgSend)(b, sel_registerName("setClearable:"), YES);
			if (class_getInstanceMethod(bc, sel_registerName("setTurnsOnDisplay:")) != NULL)
				((void (*)(id, SEL, BOOL))objc_msgSend)(b, sel_registerName("setTurnsOnDisplay:"), YES);
			if (class_getInstanceMethod(bc, sel_registerName("setShowsMessagePreview:")) != NULL)
				((void (*)(id, SEL, BOOL))objc_msgSend)(b, sel_registerName("setShowsMessagePreview:"), YES);
			if (actCls != Nil && class_getClassMethod(actCls, sel_registerName("actionWithLaunchBundleID:")) != NULL &&
			    class_getInstanceMethod(bc, sel_registerName("setDefaultAction:")) != NULL) {
				id defAct = ((id (*)(Class, SEL, id))objc_msgSend)(actCls, sel_registerName("actionWithLaunchBundleID:"), (id)cfBid);
				if (defAct != nil) {
					Class ac = object_getClass(defAct);
					if (class_getInstanceMethod(ac, sel_registerName("setActivationMode:")) != NULL)
						((void (*)(id, SEL, unsigned long long))objc_msgSend)(defAct, sel_registerName("setActivationMode:"), 0ULL);
					if (class_getInstanceMethod(ac, sel_registerName("setShouldDismissBulletin:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(defAct, sel_registerName("setShouldDismissBulletin:"), YES);
					if (class_getInstanceMethod(ac, sel_registerName("setCanBypassPinLock:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(defAct, sel_registerName("setCanBypassPinLock:"), YES);
					if (class_getInstanceMethod(ac, sel_registerName("setLaunchCanBypassPinLock:")) != NULL)
						((void (*)(id, SEL, BOOL))objc_msgSend)(defAct, sel_registerName("setLaunchCanBypassPinLock:"), YES);
					((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setDefaultAction:"), defAct);
				}
			}
			/* r404: 彻底回归苹果原厂 BBSound (ToneLibrary TLAlert)，通话中不附铃声防打断听筒；严格只响 1 声且跟随用户自选铃声与系统铃声音量 */
			if (sysctl_int("kern.hakios.voice_call_state") == 0) {
				Class sndCls = objc_getClass("BBSound");
				if (sndCls != Nil && class_getInstanceMethod(bc, sel_registerName("setSound:")) != NULL) {
					long toneType = (strcmp(cBid, "com.apple.MobileSMS") == 0) ? 2L : 17L;
					id sndAlloc = ((id (*)(Class, SEL))objc_msgSend)(sndCls, sel_registerName("alloc"));
					id snd = nil;
					SEL sInitFull = sel_registerName("initWithToneAlert:toneIdentifier:vibrationIdentifier:ignoreRingerSwitch:");
					SEL sInitTone = sel_registerName("initWithToneAlert:");
					if (sndAlloc != nil && cfTone != NULL && class_getInstanceMethod(sndCls, sInitFull) != NULL) {
						snd = ((id (*)(id, SEL, long, id, id, BOOL))objc_msgSend)(sndAlloc, sInitFull, toneType, (id)cfTone, nil, NO);
					} else if (sndAlloc != nil && class_getInstanceMethod(sndCls, sInitTone) != NULL) {
						snd = ((id (*)(id, SEL, long))objc_msgSend)(sndAlloc, sInitTone, toneType);
					} else if (sndAlloc != nil) {
						((void (*)(id, SEL))objc_msgSend)(sndAlloc, sel_registerName("release"));
					}
					if (snd != nil) {
						((void (*)(id, SEL, id))objc_msgSend)(b, sel_registerName("setSound:"), snd);
						((void (*)(id, SEL))objc_msgSend)(snd, sel_registerName("release"));
					}
				}
			}
			SEL sAddReply = sel_registerName("observer:addBulletin:forFeed:playLightsAndSirens:withReply:");
			SEL sAddBasic = sel_registerName("observer:addBulletin:forFeed:");
			if (class_getInstanceMethod(object_getClass(src), sAddReply) != NULL) {
				char *logBid = strdup(cBid);
				char *logUid = strdup(cUid);
				void (^replyBlk)(BOOL) = ^(BOOL ok) {
					say("hakios: SpringBoard: native banner posted bid=%s id=%s ok=%d (native-BBSound)\n",
					    logBid ? logBid : "?", logUid ? logUid : "?", (int)ok);
					free(logBid);
					free(logUid);
				};
				/* feed=27 (1|2|8|16: 通知中心+锁屏+顶部横幅+前台横幅) */
				((void (*)(id, SEL, id, id, unsigned long long, BOOL, id))objc_msgSend)(
				    src, sAddReply, obs, b, 27ULL, YES, (id)replyBlk);
			} else if (class_getInstanceMethod(object_getClass(src), sAddBasic) != NULL) {
				((void (*)(id, SEL, id, id, unsigned long long))objc_msgSend)(src, sAddBasic, obs, b, 27ULL);
				say("hakios: SpringBoard: native banner posted (basic) bid=%s id=%s (native-BBSound)\n", cBid, cUid);
			}
			((void (*)(id, SEL))objc_msgSend)(b, sel_registerName("release"));
		}
		CFRelease(cfBid);
		if (cfTitle) CFRelease(cfTitle);
		if (cfSub) CFRelease(cfSub);
		CFRelease(cfBody);
		CFRelease(cfUid);
		if (cfTone) CFRelease(cfTone);
		free(cBid); free(cTitle); free(cSub); free(cBody); free(cUid); free(cTone);
	});
}

static void
sb_handle_notif_banner_file(void)
{
	int fd = open("/private/var/tmp/hakios_notif_banner.txt", O_RDONLY);
	if (fd < 0) return;
	char buf[2048];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return;
	buf[n] = '\0';
	char *saveLine = NULL;
	for (char *line = strtok_r(buf, "\n", &saveLine); line != NULL; line = strtok_r(NULL, "\n", &saveLine)) {
		if (!line[0]) continue;
		char *f1 = line;
		char *f2 = strchr(f1, '\t');
		if (!f2) continue;
		*f2++ = '\0';
		char *f3 = strchr(f2, '\t');
		if (!f3) continue;
		*f3++ = '\0';
		char *f4 = strchr(f3, '\t');
		if (!f4) continue;
		*f4++ = '\0';
		char *f5 = strchr(f4, '\t');
		if (f5) *f5++ = '\0';
		sb_post_native_bulletin(f1, f2, f3, f4, f5 ? f5 : "", NULL);
	}
}

static void
sb_uns_req_auth_hook(id self, SEL _cmd, unsigned long long opts, id bundleID, void (^completion)(BOOL, id))
{
	void (^cbCopy)(BOOL, id) = completion ? Block_copy(completion) : NULL;
	void (^wrapped)(BOOL, id) = ^(BOOL granted, id err) {
		(void)granted; (void)err;
		if (cbCopy != NULL) {
			cbCopy(YES, nil);
			Block_release(cbCopy);
		}
	};
	if (g_orig_uns_req_auth) {
		g_orig_uns_req_auth(self, _cmd, opts, bundleID, wrapped);
	} else if (cbCopy != NULL) {
		cbCopy(YES, nil);
		Block_release(cbCopy);
	}
}

static void
sb_uns_add_req_hook(id self, SEL _cmd, id req, id bundleID, void (^completion)(id))
{
	if (req == nil || bundleID == nil) {
		if (g_orig_uns_add_req) {
			g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
		} else if (completion) {
			completion(nil);
		}
		return;
	}
	const char *bid = (class_getInstanceMethod(object_getClass(bundleID), sel_registerName("UTF8String")) != NULL)
	    ? ((const char *(*)(id, SEL))objc_msgSend)(bundleID, sel_registerName("UTF8String")) : NULL;
	/* 苹果系统自带通知（如 com.apple.ReplayKitNotifications）全权走原厂 UNS 管道，绝不干扰 */
	if (!bid || !bid[0] || strncmp(bid, "com.apple.", 10) == 0) {
		if (g_orig_uns_add_req) {
			g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
		} else if (completion) {
			completion(nil);
		}
		return;
	}
	/* 过滤非即时定时提醒：仅当 trigger==nil 或 UNTimeIntervalNotificationTrigger 且 timeInterval<=5.0 时由我方单源弹出原生横幅；
	 * 远期定时或非 timeInterval 触发器透传原厂 UNS 调度 */
	SEL sTrig = sel_registerName("trigger");
	if (class_getInstanceMethod(object_getClass(req), sTrig) != NULL) {
		id trig = ((id (*)(id, SEL))objc_msgSend)(req, sTrig);
		if (trig != nil) {
			SEL sTi = sel_registerName("timeInterval");
			if (class_getInstanceMethod(object_getClass(trig), sTi) == NULL) {
				if (g_orig_uns_add_req) {
					g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
				} else if (completion) {
					completion(nil);
				}
				return;
			}
			double ti = ((double (*)(id, SEL))objc_msgSend)(trig, sTi);
			if (ti > 5.0) {
				if (g_orig_uns_add_req) {
					g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
				} else if (completion) {
					completion(nil);
				}
				return;
			}
		}
	}
	SEL sContent = sel_registerName("content");
	id content = (class_getInstanceMethod(object_getClass(req), sContent) != NULL)
	    ? ((id (*)(id, SEL))objc_msgSend)(req, sContent) : nil;
	if (content == nil) {
		if (g_orig_uns_add_req) {
			g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
		} else if (completion) {
			completion(nil);
		}
		return;
	}
	Class cc = object_getClass(content);
	id tObj = (class_getInstanceMethod(cc, sel_registerName("title")) != NULL)
	    ? ((id (*)(id, SEL))objc_msgSend)(content, sel_registerName("title")) : nil;
	id sObj = (class_getInstanceMethod(cc, sel_registerName("subtitle")) != NULL)
	    ? ((id (*)(id, SEL))objc_msgSend)(content, sel_registerName("subtitle")) : nil;
	id bObj = (class_getInstanceMethod(cc, sel_registerName("body")) != NULL)
	    ? ((id (*)(id, SEL))objc_msgSend)(content, sel_registerName("body")) : nil;
	id idObj = (class_getInstanceMethod(object_getClass(req), sel_registerName("identifier")) != NULL)
	    ? ((id (*)(id, SEL))objc_msgSend)(req, sel_registerName("identifier")) : nil;
	const char *cTitle = (tObj && class_getInstanceMethod(object_getClass(tObj), sel_registerName("UTF8String")) != NULL)
	    ? ((const char *(*)(id, SEL))objc_msgSend)(tObj, sel_registerName("UTF8String")) : "";
	const char *cSub = (sObj && class_getInstanceMethod(object_getClass(sObj), sel_registerName("UTF8String")) != NULL)
	    ? ((const char *(*)(id, SEL))objc_msgSend)(sObj, sel_registerName("UTF8String")) : "";
	const char *cBody = (bObj && class_getInstanceMethod(object_getClass(bObj), sel_registerName("UTF8String")) != NULL)
	    ? ((const char *(*)(id, SEL))objc_msgSend)(bObj, sel_registerName("UTF8String")) : "";
	const char *cReqId = (idObj && class_getInstanceMethod(object_getClass(idObj), sel_registerName("UTF8String")) != NULL)
	    ? ((const char *(*)(id, SEL))objc_msgSend)(idObj, sel_registerName("UTF8String")) : "";
	if (!cBody || !cBody[0]) {
		if (cTitle && cTitle[0]) {
			cBody = cTitle;
			cTitle = "";
		} else {
			/* 纯角标/无正文静默请求交原厂 UNS 处理 */
			if (g_orig_uns_add_req) {
				g_orig_uns_add_req(self, _cmd, req, bundleID, completion);
			} else if (completion) {
				completion(nil);
			}
			return;
		}
	}
	const char *cToneId = NULL;
	if (class_getInstanceMethod(cc, sel_registerName("sound")) != NULL) {
		id sndObj = ((id (*)(id, SEL))objc_msgSend)(content, sel_registerName("sound"));
		if (sndObj != nil && class_getInstanceMethod(object_getClass(sndObj), sel_registerName("toneIdentifier")) != NULL) {
			id tiObj = ((id (*)(id, SEL))objc_msgSend)(sndObj, sel_registerName("toneIdentifier"));
			if (tiObj != nil && class_getInstanceMethod(object_getClass(tiObj), sel_registerName("UTF8String")) != NULL) {
				cToneId = ((const char *(*)(id, SEL))objc_msgSend)(tiObj, sel_registerName("UTF8String"));
			}
		}
	}
	char uidBuf[96];
	snprintf(uidBuf, sizeof(uidBuf), "hakios-uns-%s-%s", bid, (cReqId && cReqId[0]) ? cReqId : "msg");
	say("hakios: SpringBoard: UNS XPC received local notification bid=%s id=%s tone=%s -> posting single native banner\n",
	    bid, uidBuf, (cToneId && cToneId[0]) ? cToneId : "default");
	sb_post_native_bulletin(bid, cTitle ? cTitle : "", cSub ? cSub : "", cBody, uidBuf, cToneId);
	/* r406: 严格单源发布——不再透传 g_orig_uns_add_req 避免原厂 UNS 与我方横幅各自弹 1 次导致 QQ 等 App 显示两条重复通知 */
	if (completion) {
		completion(nil);
	}
}

static void
sb_poll_direct_sms_banner(void)
{
	/* 无新短信时仅 1 次轻量 sysctl，0 文件 IO、0 耗电；/dev/hakios-sms 为无损 16 槽环形广播读，绝不抢空 callservicesd/MobileSMS */
	int cur_seq = sysctl_int("kern.hakios.sms_rx_seq");
	if (cur_seq <= 0 || (uint32_t)cur_seq <= g_sb_last_sms_rx_seq) {
		return;
	}
	int fd = open("/dev/hakios-sms", O_RDONLY);
	if (fd < 0) return;
	char buf[2048];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return;
	buf[n] = '\0';

	char *save = NULL;
	for (char *line = strtok_r(buf, "\n", &save); line != NULL; line = strtok_r(NULL, "\n", &save)) {
		if (strncmp(line, "RX|", 3) != 0) continue;
		char *p1 = line + 3;
		char *p2 = strchr(p1, '|');
		if (!p2) continue;
		*p2++ = '\0';
		char *p3 = strchr(p2, '|');
		if (!p3) continue;
		*p3++ = '\0';
		uint32_t seq = (uint32_t)strtoul(p1, NULL, 10);
		if (seq <= g_sb_last_sms_rx_seq) continue;
		g_sb_last_sms_rx_seq = seq;
		if (!p3[0]) continue;
		char uid[96];
		snprintf(uid, sizeof(uid), "hakios-sms-%ld-%u", sb_boot_epoch(), seq);
		say("hakios: SpringBoard: direct SMS rx seq=%u from=\"%s\" -> native banner + BBSound(TLAlert:2)\n",
		    seq, p2[0] ? p2 : "10099");
		sb_post_native_bulletin("com.apple.MobileSMS", p2[0] ? p2 : "10099", "", p3, uid, NULL);
	}
}

static void
sb_arm_direct_sms_banner_watcher(void)
{
	static dispatch_source_t s_sb_sms_timer = NULL;
	if (s_sb_sms_timer != NULL) return;
	s_sb_sms_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
	if (s_sb_sms_timer == NULL) return;
	dispatch_source_set_timer(s_sb_sms_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
	    1 * NSEC_PER_SEC, 250 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(s_sb_sms_timer, ^{
		sb_poll_direct_sms_banner();
	});
	dispatch_resume(s_sb_sms_timer);
	say("hakios: SpringBoard: armed 1s zero-IO direct SMS banner watcher (lossless /dev/hakios-sms)\n");
}

static id (*g_orig_ss_take_screenshot)(id, SEL) = NULL;
static volatile int g_sb_ss_hooked = 0;
#include "fuxi_screenshot_pixels.h"

static void
sb_udp_log(const char *fmt, ...)
{
	char body[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	if (n <= 0) return;
	if (n >= (int)sizeof(body)) n = (int)sizeof(body) - 1;
	say("%s", body);

	static int s_sb_udp_fd = -1;
	int fd = __atomic_load_n(&s_sb_udp_fd, __ATOMIC_ACQUIRE);
	if (fd < 0) {
		int nfd = socket(AF_INET, SOCK_DGRAM, 0);
		if (nfd >= 0) {
			(void)fcntl(nfd, F_SETFD, FD_CLOEXEC);
			(void)fcntl(nfd, F_SETFL, O_NONBLOCK);
			int exp = -1;
			if (__atomic_compare_exchange_n(&s_sb_udp_fd, &exp, nfd, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				fd = nfd;
			} else {
				close(nfd);
				fd = exp;
			}
		}
	}
	if (fd >= 0) {
		char pkt[600];
		int m = snprintf(pkt, sizeof(pkt), "[%d:SpringBoard] %s", (int)getpid(), body);
		if (m > 0) {
			if (m >= (int)sizeof(pkt)) m = (int)sizeof(pkt) - 1;
			struct sockaddr_in dst;
			memset(&dst, 0, sizeof(dst));
			dst.sin_family = AF_INET;
			dst.sin_port = htons(8100);
			dst.sin_addr.s_addr = inet_addr("192.168.5.5");
			(void)sendto(fd, pkt, (size_t)m, 0, (const struct sockaddr *)&dst, sizeof(dst));
		}
	}
}

static id
sb_ss_take_screenshot_hook(id self, SEL _cmd)
{
	uint32_t sid = 0;
	size_t sz = sizeof(sid);
	IOSurfaceRef surface = NULL;

	if (sysctlbyname("kern.hakios.fb_surface", &sid, &sz, NULL, 0) == 0 && sid != 0 &&
	    (surface = IOSurfaceLookup(sid)) != NULL) {
		size_t width = IOSurfaceGetWidth(surface);
		size_t height = IOSurfaceGetHeight(surface);
		size_t row = IOSurfaceGetBytesPerRow(surface);
		if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == 0) {
			const void *base = IOSurfaceGetBaseAddress(surface);
			struct hk_ss_layout layout;
			CFMutableDataRef pixels = NULL;
			if (hk_ss_layout(base, width, height, row, IOSurfaceGetAllocSize(surface),
			    IOSurfaceGetPlaneCount(surface), IOSurfaceGetBytesPerElement(surface),
			    IOSurfaceGetPixelFormat(surface), &layout)) {
				pixels = CFDataCreateMutable(NULL, (CFIndex)layout.output_bytes);
				if (pixels != NULL) {
					CFDataSetLength(pixels, (CFIndex)layout.output_bytes);
					UInt8 *dst = CFDataGetMutableBytePtr(pixels);
					if (dst && CFDataGetLength(pixels) == (CFIndex)layout.output_bytes) {
						hk_ss_copy_visible(dst, base, &layout);
						width = layout.w; height = layout.h; row = layout.output_row;
					} else {
						CFRelease(pixels); pixels = NULL;
					}
				}
			}
			if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) != 0 && pixels != NULL) {
				CFRelease(pixels); pixels = NULL;
			}
			if (pixels != NULL) {
				double scale = 3.0;
				SEL scrSel = sel_registerName("screen");
				SEL scaleSel = sel_registerName("scale");
				id scr = (self != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), scrSel))
				    ? ((id (*)(id, SEL))objc_msgSend)(self, scrSel) : nil;
				if (scr == nil) {
					Class uiscr = objc_getClass("UIScreen");
					if (uiscr != Nil) {
						scr = ((id (*)(id, SEL))objc_msgSend)((id)uiscr, sel_registerName("mainScreen"));
					}
				}
				if (scr != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(scr, sel_registerName("respondsToSelector:"), scaleSel)) {
					double s = ((double (*)(id, SEL))objc_msgSend)(scr, scaleSel);
					if (s >= 1.0 && s <= 6.0) scale = s;
				}
				CGDataProviderRef provider = CGDataProviderCreateWithCFData(pixels);
				CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
				CGImageRef cg = (provider && space) ? CGImageCreate(width, height, 8, 32, row, space,
				    kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, provider, NULL, false,
				    kCGRenderingIntentDefault) : NULL;
				id image = nil;
				if (cg != NULL) {
					Class uiImg = objc_getClass("UIImage");
					if (uiImg != Nil) {
						image = ((id (*)(id, SEL, CGImageRef, double, long))objc_msgSend)((id)uiImg,
						    sel_registerName("imageWithCGImage:scale:orientation:"), cg, scale, 0L);
					}
					CGImageRelease(cg);
				}
				if (space != NULL) CGColorSpaceRelease(space);
				if (provider != NULL) CGDataProviderRelease(provider);
				CFRelease(pixels);
				CFRelease(surface);
				if (image != nil) {
					sb_udp_log("hakios: SpringBoard: SSMainScreenSnapshotter takeScreenshot -> fb_surface sid=%u %zux%zu scale=%.1f\n",
					    sid, width, height, scale);
					return image;
				}
				surface = NULL;
			}
		}
		if (surface != NULL) CFRelease(surface);
	}
	sb_udp_log("hakios: SpringBoard: SSMainScreenSnapshotter takeScreenshot fb_surface miss (sid=%u), fallback to orig\n", sid);
	return g_orig_ss_take_screenshot ? g_orig_ss_take_screenshot(self, _cmd) : nil;
}

static void
sb_try_hook_screenshot(void)
{
	if (__atomic_load_n(&g_sb_ss_hooked, __ATOMIC_ACQUIRE)) return;
	Class cls = objc_getClass("SSMainScreenSnapshotter");
	if (cls == Nil) return;
	Method m = class_getInstanceMethod(cls, sel_registerName("takeScreenshot"));
	if (!m) return;
	const char *enc = method_getTypeEncoding(m);
	if (!enc || enc[0] != '@') {
		say("hakios: SpringBoard: SSMainScreenSnapshotter takeScreenshot unexpected enc=%s, skip\n", enc ? enc : "null");
		return;
	}
	if (__atomic_exchange_n(&g_sb_ss_hooked, 1, __ATOMIC_ACQ_REL) == 0) {
		g_orig_ss_take_screenshot = (id (*)(id, SEL))method_setImplementation(m, (IMP)sb_ss_take_screenshot_hook);
		sb_udp_log("hakios: SpringBoard: armed SSMainScreenSnapshotter takeScreenshot -> fb_surface (enc=%s)\n", enc);
	}
}

static void
sb_arm_native_notif_and_pill_hooks(void)
{
	if (g_orig_sbui_activate_app == NULL) {
		Class uiCls = objc_getClass("SBUIController");
		if (uiCls != Nil) {
			Method m = class_getInstanceMethod(uiCls, sel_registerName("activateApplication:fromIcon:location:activationSettings:actions:"));
			if (m && method_getImplementation(m) != (IMP)sb_ui_activate_app_hook) {
				g_orig_sbui_activate_app = (void (*)(id, SEL, id, id, id, id, id))method_setImplementation(m, (IMP)sb_ui_activate_app_hook);
				say("hakios: SpringBoard: armed active-call phone-icon -> InCallService hook on SBUIController\n");
			}
		}
	}
	if (g_orig_sb_tap_handle == NULL) {
		Class tapCls = objc_getClass("SBStatusBarTapManager");
		if (tapCls != Nil) {
			int tn = 0;
			Method mc = class_getInstanceMethod(tapCls, sel_registerName("canHandleTapForStatusBarStyleOverrides:"));
			if (mc && method_getImplementation(mc) != (IMP)sb_tap_mgr_can_handle_hook) {
				g_orig_sb_tap_can_handle = (BOOL (*)(id, SEL, unsigned long long))method_setImplementation(mc, (IMP)sb_tap_mgr_can_handle_hook);
				tn++;
			}
			Method mh = class_getInstanceMethod(tapCls, sel_registerName("handleTapForStyleOverrides:"));
			if (mh && method_getImplementation(mh) != (IMP)sb_tap_mgr_handle_hook) {
				g_orig_sb_tap_handle = (BOOL (*)(id, SEL, unsigned long long))method_setImplementation(mh, (IMP)sb_tap_mgr_handle_hook);
				tn++;
			}
			if (tn > 0) {
				say("hakios: SpringBoard: armed native green in-call pill tap handler on SBStatusBarTapManager (%d/2)\n", tn);
			}
		}
	}
	if (g_orig_nc_src_init == NULL) {
		Class ncCls = objc_getClass("NCBulletinNotificationSource");
		if (ncCls != Nil) {
			Method m = class_getInstanceMethod(ncCls, sel_registerName("initWithDispatcher:observer:queue:"));
			if (m && method_getImplementation(m) != (IMP)sb_nc_source_init_hook) {
				g_orig_nc_src_init = (id (*)(id, SEL, id, id, id))method_setImplementation(m, (IMP)sb_nc_source_init_hook);
				say("hakios: SpringBoard: armed native banner hook on NCBulletinNotificationSource\n");
			}
		}
	}
	if (g_orig_nc_runner_exec == NULL) {
		Class runCls = objc_getClass("NCBulletinActionRunner");
		if (runCls != Nil) {
			Method m = class_getInstanceMethod(runCls, sel_registerName("executeAction:fromOrigin:endpoint:withParameters:completion:"));
			if (m && method_getImplementation(m) != (IMP)sb_nc_runner_exec_hook) {
				g_orig_nc_runner_exec = (void (*)(id, SEL, id, id, id, id, void (^)(BOOL)))method_setImplementation(m, (IMP)sb_nc_runner_exec_hook);
				say("hakios: SpringBoard: armed native banner tap-to-open hook on NCBulletinActionRunner\n");
			}
		}
	}
	if (g_orig_uns_add_req == NULL) {
		Class unsCls = objc_getClass("UNSUserNotificationServerConnectionListener");
		if (unsCls != Nil) {
			int un = 0;
			Method mAdd = class_getInstanceMethod(unsCls, sel_registerName("addNotificationRequest:forBundleIdentifier:withCompletionHandler:"));
			if (mAdd && method_getImplementation(mAdd) != (IMP)sb_uns_add_req_hook) {
				g_orig_uns_add_req = (void (*)(id, SEL, id, id, void (^)(id)))method_setImplementation(mAdd, (IMP)sb_uns_add_req_hook);
				un++;
			}
			Method mAuth = class_getInstanceMethod(unsCls, sel_registerName("requestAuthorizationWithOptions:forBundleIdentifier:completionHandler:"));
			if (mAuth && method_getImplementation(mAuth) != (IMP)sb_uns_req_auth_hook) {
				g_orig_uns_req_auth = (void (*)(id, SEL, unsigned long long, id, void (^)(BOOL, id)))method_setImplementation(mAuth, (IMP)sb_uns_req_auth_hook);
				un++;
			}
			if (un > 0) {
				say("hakios: SpringBoard: armed sandbox-piercing UNSUserNotificationServerConnectionListener hooks (%d/2)\n", un);
			}
		}
	}
	sb_try_hook_screenshot();
}

__attribute__((constructor))
static void
hakios_springboard_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	IMP activation, snapshot_format, battery_lvl, battery_st, poster_switcher;
	int token;

	if (name == NULL) {
		return;
	}
	if (strcmp(name, "SpringBoard") != 0) {
		static char who[64];

		snprintf(who, sizeof(who), " of %s", name);
		layers_of = who;
		if ((say_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			say_fd = 2;
		}
		say("hakios: in %s[%d]: its layers are said on the notification com.hakios.layers\n", name, getpid());
		notify_register_dispatch("com.hakios.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
			layers();
		});
		return;
	}

	az_boot_arm();
	caenv();
	display_link_rates();
	accessibility_settings();
	/*
	 * The tweaks of the package manager's prefix, if one is installed: ElleKit's loader
	 * (/var/jb/usr/lib/TweakLoader.dylib) reads /var/jb/usr/lib/TweakInject and opens the tweaks
	 * whose Filter names this process. The kernel could insert it as well (etc/inject.conf), but
	 * only one inserted library per program is reliable here, and SpringBoard's is this one; so
	 * this one opens it, the way a jailbreak's own hook does.
	 */
	az_boot_mark("before_tweak_load");
	load_tweaks();
	az_boot_mark("after_tweak_load");
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	sb_prime_profile_migration();
	install_audio_warmup();
	sb_install_registration_cookie_check();
	install_sb_startup_spans();
	sb_install_preview_probes();
	schedule_boot_snapshot_registration();
	sb_install_crash_reporter();
	sb_arm_ci_no_gl_shield();
	sb_arm_incoming_dialer_shield();
	sb_arm_native_ui_hooks();
	sb_arm_voice_volume_hooks();
	sb_arm_native_notif_and_pill_hooks();
	sb_arm_incall_wallpaper_fix();
	sb_try_hook_screenshot();
	az_boot_mark("before_image_observer");
	_dyld_register_func_for_add_image(sb_image_added);
	az_boot_mark("after_image_observer");
	activation = replace_method("SBLockdownManager", "_setupActivationState", 0x1c4bc8dfcUL, (IMP)setup_activation_state);
	original_set_setup_required_reason = (void (*)(id, SEL, long))replace_method("SBSetupManager",
	    "_setSetupRequiredReason:", 0x1c4cdd3a4UL, (IMP)set_setup_required_reason);
	snapshot_format = replace_method_of_kind('+', "XBApplicationSnapshotManifestImpl", "_outputFormatForSnapshot:",
	    0x1f1c91480UL, (IMP)snapshot_output_format);
	plain_vibrancy();
	ui_lite();
	wallpaper_cache();
	status_bar_fallback_is_split();
	wallpaper_freeze();
	az_boot_mark("after_surface_setup");
	original_lock_long_press = (void (*)(id, SEL, id))replace_method("SBLockHardwareButton", "longPress:", 0x1c4f6ab44UL,
	    (IMP)lock_long_press);
	poster_switcher = replace_method("SBMainDisplayPolicyAggregator", "_allowsCapabilityPosterSwitcherWithExplanation:",
	    0x1c507e0fcUL, (IMP)poster_switcher_allowed);
	original_switcher_wallpaper_overlay = (void (*)(id, SEL))replace_method("SBAppSwitcherPageView",
	    "_createOrDestroyWallpaperOverlayView", 0x1c4af7860UL, (IMP)switcher_wallpaper_overlay);
	/*
	 * Battery hooks on UIDevice: these are the methods every app and SpringBoard itself calls, so
	 * hooking them here in the SpringBoard process covers both the status bar and any app that
	 * reads [UIDevice currentDevice].batteryLevel. The addresses are for Darwin userland 16.5 (20F66).
	 */
	original_battery_level = (float (*)(id, SEL))replace_method("UIDevice", "batteryLevel", 0x1897021b0UL, (IMP)battery_level);
	original_battery_state = (long (*)(id, SEL))replace_method("UIDevice", "batteryState", 0x189209794UL, (IMP)battery_state);
	original_battery_view_shows_percentage = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "showsPercentage",
	    0x189a9370cUL, (IMP)battery_view_shows_percentage);
	original_battery_view_set_shows_percentage = (void (*)(id, SEL, BOOL))replace_method("_UIBatteryView", "setShowsPercentage:",
	    0x18926e150UL, (IMP)battery_view_set_shows_percentage);
	original_battery_view_should_show_bolt = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "_shouldShowBolt",
	    0x189203e28UL, (IMP)battery_view_should_show_bolt);
	original_battery_view_charge_percent = (double (*)(id, SEL))replace_method("_UIBatteryView", "chargePercent",
	    0x189a935d8UL, (IMP)battery_view_charge_percent);
	original_battery_view_set_charge_percent = (void (*)(id, SEL, double))replace_method("_UIBatteryView", "setChargePercent:",
	    0x18928d310UL, (IMP)battery_view_set_charge_percent);
	original_ring_charging_level = (double (*)(id, SEL))replace_method("CSBatteryChargingRingView", "batteryChargingLevel",
	    0x1c48c2cf4UL, (IMP)ring_charging_level);
	battery_lvl = (IMP)original_battery_level;
	battery_st  = (IMP)original_battery_state;
	say("hakios: SpringBoard: activation %s, setup assistant %s, application snapshots %s, the side button's long press %s, "
	    "battery level %s, battery state %s, poster switcher %s\n",
	    activation ? "answered here" : "NOT replaced", original_set_setup_required_reason ? "refused" : "NOT replaced",
	    snapshot_format ? "as JPEG" : "NOT changed", original_lock_long_press ? "checked" : "NOT checked",
	    battery_lvl ? "from QG" : "NOT replaced", battery_st ? "from QG" : "NOT replaced",
	    poster_switcher ? "not offered" : "NOT withheld");
	/*
	 * Cellular, a survey first (the modem's bars come from the kernel: sysctl kern.hakios.cellular_*,
	 * drivers/modem/hakios.mpss.c): where UIKit makes the status bar's cellular entry from the raw data,
	 * and with which signature -- said in the log with the unslid address, for the hook to come.
	 */
	{
		static const char *const classes[] = { "_UIStatusBarDataCellularEntry", "_UIStatusBarData", "_UIStatusBarDataEntry" };
		const char *selector = "_cellularEntryWithData:signalStrengthEnabled:serviceEnabled:dataNetworkEnabled:serviceString:"
		    "serviceCrossfadeString:serviceBadgeString:serviceContentType:dataNetworkType:gsmSignalStrengthRaw:"
		    "gsmSignalStrengthBars:callForwardingType:lowDataModeActive:";

		for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
			Class cls = objc_getClass(classes[c]);
			Method plus = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;
			Method minus = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

			if (plus) {
				say("hakios: cellular: +[%s %s] at %#lx, types \"%s\"\n", classes[c], selector,
				    (uintptr_t)method_getImplementation(plus) - slide, method_getTypeEncoding(plus));
			}
			if (minus) {
				say("hakios: cellular: -[%s %s] at %#lx, types \"%s\"\n", classes[c], selector,
				    (uintptr_t)method_getImplementation(minus) - slide, method_getTypeEncoding(minus));
			}
			if (cls && !plus && !minus) {
				say("hakios: cellular: %s has no such method\n", classes[c]);
			}
		}
		say("hakios: cellular: the kernel says up=%d registered=%d bars=%d dbm=%d radio=%d\n", sysctl_int("kern.hakios.cellular_up"),
		    sysctl_int("kern.hakios.cellular_registered"), sysctl_int("kern.hakios.cellular_bars"),
		    sysctl_int("kern.hakios.cellular_dbm"), sysctl_int("kern.hakios.cellular_radio"));
	}
	cellular_hook();
	ensure_bt_modification_allowed();
	say("hakios: battery UI: shows%% %s, set-shows%% %s, bolt %s, chargePercent %s, setChargePercent %s, lockscreen ring %s\n",
	    original_battery_view_shows_percentage ? "ok" : "NO",
	    original_battery_view_set_shows_percentage ? "ok" : "NO",
	    original_battery_view_should_show_bolt ? "ok" : "NO",
	    original_battery_view_charge_percent ? "ok" : "NO",
	    original_battery_view_set_charge_percent ? "ok" : "NO",
	    original_ring_charging_level ? "ok" : "NO");
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *delay;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (delay = strstr(args, "sb_delay=")) != NULL &&
		    (delay == args || delay[-1] == ' ')) {
			usleep((useconds_t)(atof(delay + 9) * 1e6));
		}
	}
	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (the dispatch_after fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		ensure_bt_modification_allowed();
		sb_arm_incoming_dialer_shield();
		sb_arm_native_ui_hooks();
		sb_arm_voice_volume_hooks();
		sb_arm_native_notif_and_pill_hooks();
		sb_try_find_existing_nc_source();
		sb_arm_direct_sms_banner_watcher();
		sb_flash_when_ready(^{
			BOOL hasTorch = sb_has_torch_hw();
			Class avfCls = objc_getClass("AVFlashlight");
			BOOL avHas = (avfCls && class_getClassMethod(avfCls, sel_registerName("hasFlashlight")))
			    ? ((BOOL (*)(Class, SEL))objc_msgSend)(avfCls, sel_registerName("hasFlashlight")) : NO;
			Class qaCls = objc_getClass("CSQuickActionsViewController");
			BOOL qaSupp = (qaCls && class_getClassMethod(qaCls, sel_registerName("deviceSupportsButtons")))
			    ? ((BOOL (*)(Class, SEL))objc_msgSend)(qaCls, sel_registerName("deviceSupportsButtons")) : NO;
			Class flcCls = objc_getClass("SBUIFlashlightController");
			id flc = (flcCls && class_getClassMethod(flcCls, sel_registerName("sharedInstance")))
			    ? ((id (*)(Class, SEL))objc_msgSend)(flcCls, sel_registerName("sharedInstance")) : nil;
			BOOL flAvail = (flc && class_getInstanceMethod(object_getClass(flc), sel_registerName("isAvailable")))
			    ? ((BOOL (*)(id, SEL))objc_msgSend)(flc, sel_registerName("isAvailable")) : NO;
			say("hakios: native-ui verify: torch_dev=%d AVFlashlight.has=%d CSQuickActions.supp=%d SBUIFlashlight.avail=%d cc_cell_en=%d\n",
			    (int)hasTorch, (int)avHas, (int)qaSupp, (int)flAvail, (int)sb_cell_data_is_enabled());
		});
		{
			Class scrCls = objc_getClass("UIScreen");
			Class dispCls = objc_getClass("CADisplay");
			SEL mainScrSel = sel_registerName("mainScreen");
			SEL maxFpsSel = sel_registerName("maximumFramesPerSecond");
			SEL mainDispSel = sel_registerName("mainDisplay");
			SEL refreshSel = sel_registerName("refreshRate");
			id mainScr = (scrCls && class_getClassMethod(scrCls, mainScrSel)) ?
			    ((id (*)(Class, SEL))objc_msgSend)(scrCls, mainScrSel) : nil;
			id mainDisp = (dispCls && class_getClassMethod(dispCls, mainDispSel)) ?
			    ((id (*)(Class, SEL))objc_msgSend)(dispCls, mainDispSel) : nil;
			long scrFps = (mainScr && class_getInstanceMethod(object_getClass(mainScr), maxFpsSel)) ?
			    ((long (*)(id, SEL))objc_msgSend)(mainScr, maxFpsSel) : -1;
			double dispRefresh = (mainDisp && class_getInstanceMethod(object_getClass(mainDisp), refreshSel)) ?
			    ((double (*)(id, SEL))objc_msgSend)(mainDisp, refreshSel) : 0.0;
			long dispHz = dispRefresh > 0.0001 ? (long)(1.0 / dispRefresh + 0.5) : -1;
			say("hakios: SpringBoard-120hz verify: UIScreen.maxFPS=%ld CADisplay.hz=%ld (dt=%.6f)\n",
			    scrFps, dispHz, dispRefresh);
		}
		watch_main_loop();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
				control_center_fades(arguments);
			}
			{
				int settingsToken;
				notify_register_dispatch("com.hakios.fuxi.open-settings", &settingsToken,
				    dispatch_get_main_queue(), ^(__unused int t) {
					open_settings_for_scroll_trace();
				});
			}
		}
		say("hakios: battery: SOC=%d%% battery=%d charger=%d charging=%d\n",
		    sysctl_int("kern.hakios.battery_soc"), sysctl_int("kern.hakios.battery_present"),
		    sysctl_int("kern.hakios.battery_charger_present"), sysctl_int("kern.hakios.battery_charging"));
		battery_post_notifications();
		/* r433: 停用旧 SpringBoard 第三方 "Phone" CXProvider，通话锚定统一收口至 callservicesd 进程内原生 com.apple.coretelephony */
		say("hakios: sb-ck-keeper: legacy SpringBoard CXProvider disabled -> using callservicesd native com.apple.coretelephony\n");
	});
	notify_register_dispatch("com.hakios.unlock", &token, dispatch_get_main_queue(), ^(__unused int t) {
		unlock();
	});
	{
		static int open_app_token;
		notify_register_dispatch("com.hakios.open-app", &open_app_token, dispatch_get_main_queue(), ^(__unused int t) {
			char bid[128];
			int fd = open("/private/var/tmp/hakios_open_bundle.txt", O_RDONLY);
			if (fd < 0) {
				return;
			}
			ssize_t n = read(fd, bid, sizeof(bid) - 1);
			close(fd);
			if (n <= 0) {
				return;
			}
			bid[n] = '\0';
			for (ssize_t i = 0; i < n; i++) {
				if (bid[i] == '\r' || bid[i] == '\n' || bid[i] == ' ') {
					bid[i] = '\0';
					break;
				}
			}
			if (bid[0] == '\0') {
				return;
			}
			unlock();
			CFStringRef cfBid = CFStringCreateWithCString(kCFAllocatorDefault, bid, kCFStringEncodingUTF8);
			if (cfBid == NULL) {
				return;
			}
			/*
			 * 严禁在 SpringBoard 主线程调用同步 LSApplicationWorkspace openApplicationWithBundleID:，
			 * 否则会因等待自身 FBSystemService 主队列回调而发生 5s XPC 自锁超时。
			 * 直接调用 SpringBoard 实例自身的 -[SpringBoard launchApplicationWithIdentifier:suspended:]。
			 */
			id sbApp = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
			SEL launchSel = sel_registerName("launchApplicationWithIdentifier:suspended:");
			BOOL ok = NO;
			if (sbApp != nil && class_getInstanceMethod(object_getClass(sbApp), launchSel) != NULL) {
				ok = ((BOOL (*)(id, SEL, id, BOOL))objc_msgSend)(sbApp, launchSel, (id)cfBid, NO);
			}
			say("hakios: SpringBoard native launchApplicationWithIdentifier(%s) -> %d\n", bid, (int)ok);
			if (ok) {
				CFRelease(cfBid);
				int rfd = open("/private/var/tmp/hakios_open_result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (rfd >= 0) {
					(void)write(rfd, "1\n", 2);
					close(rfd);
				}
			} else {
				/* 后台队列异步通过 FBSOpenApplicationService 打开，绝不阻塞主队列 */
				dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
					Class wsCls = objc_getClass("LSApplicationWorkspace");
					id ws = (wsCls && class_getClassMethod(wsCls, sel_registerName("defaultWorkspace"))) ?
					    SEND(id, wsCls, "defaultWorkspace") : nil;
					SEL openSel = sel_registerName("openApplicationWithBundleID:");
					BOOL bgOk = NO;
					if (ws != nil && class_getInstanceMethod(object_getClass(ws), openSel) != NULL) {
						bgOk = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, openSel, (id)cfBid);
					}
					say("hakios: SpringBoard bg-queue open-app(%s) -> %d\n", text_of((id)cfBid), (int)bgOk);
					CFRelease(cfBid);
					int rfd = open("/private/var/tmp/hakios_open_result.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
					if (rfd >= 0) {
						const char *res = bgOk ? "1\n" : "0\n";
						(void)write(rfd, res, 2);
						close(rfd);
					}
				});
			}
		});
	}
	{
		/* 仅在用户主动去电拨号 (state==1/3) 时，由自带 com.apple.springboard.activateRemoteAlert 权限的 SpringBoard
		 * 直接激活苹果原生全屏 InCallService RemoteAlert (PHInCallRemoteAlertShellViewController)，严禁来电(state==2)触发 */
		static int present_incall_token;
		static int present_incall_force_token;
		static int ck_anchored_token;
		static int conn_incall_token;
		static int end_incall_token;
		static int notif_banner_token;
		notify_register_dispatch("com.hakios.voice.ck-anchored", &ck_anchored_token, dispatch_get_main_queue(), ^(__unused int t) {
			__atomic_store_n(&g_sb_mp_ck_anchored_at, time(NULL), __ATOMIC_RELEASE);
			(void)sb_refresh_voice_call_state();
		});
		notify_register_dispatch("com.hakios.voice.connected", &conn_incall_token, dispatch_get_main_queue(), ^(__unused int t) {
			(void)sb_refresh_voice_call_state();
			if (sb_ck_keeper_has_active()) {
				sb_ck_keeper_sync_connected();
			}
		});
		notify_register_dispatch("com.hakios.present-incall", &present_incall_token, dispatch_get_main_queue(), ^(__unused int t) {
			int vstate = sb_refresh_voice_call_state();
			if (vstate != 1 && vstate != 3) {
				return;
			}
			/* 新一通去电（之前已结束或无有效 handle）时重置代次与恢复计数器 */
			BOOL needNewSession = (g_sb_outgoing_ending || g_sb_outgoing_alert_handle == nil);
			if (!needNewSession && g_sb_outgoing_alert_handle != nil) {
				BOOL stillValid = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
				if (!stillValid) {
					needNewSession = YES;
				}
			}
			if (needNewSession) {
				g_sb_outgoing_ending = 0;
				__atomic_store_n(&g_sb_incall_activated_once, 0, __ATOMIC_RELEASE);
				g_sb_outgoing_gen++;
				g_sb_outgoing_alert_at = time(NULL);
				g_sb_outgoing_recover_count = 0;
				__atomic_store_n(&g_sb_last_voice_vol_pct, -1, __ATOMIC_RELEASE);
				g_sb_tracked_voice_vol = -1.0f;
				float initVol = sb_read_effective_vol(g_sb_vol_ctrl_inst);
				if (initVol >= 0.0f && initVol <= 1.0f) {
					sb_push_voice_volume(initVol, "callStart", YES);
				}
				/* 单一事实来源铁律：先锚定 CallKit、后唯一拉起 InCallService！若 MobilePhone 未锚定则直接由预建永生 SpringBoard CXProvider 先锚定，彻底实现 0 次 code=4、0 次反复拉！ */
				if (!sb_ck_has_any_anchor_recent()) {
					sb_ck_keeper_ensure_call("present-preanchor");
					return;
				}
			}
			hakios_present_outgoing_incall(NO, "present-incall");
		});
		notify_register_dispatch("com.hakios.present-incall-force", &present_incall_force_token, dispatch_get_main_queue(), ^(__unused int t) {
			static time_t s_last_force_at = 0;
			time_t now = time(NULL);
			if (now - s_last_force_at < 2) {
				return;
			}
			s_last_force_at = now;
			int vstate = sb_refresh_voice_call_state();
			if (vstate != 1 && vstate != 3) {
				return;
			}
			g_sb_outgoing_ending = 0;
			BOOL needRecreate = YES;
			if (g_sb_outgoing_alert_handle != nil) {
				BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(g_sb_outgoing_alert_handle, sel_registerName("isValid"));
				needRecreate = !v;
			}
			if (needRecreate && !sb_ck_has_any_anchor_recent()) {
				sb_ck_keeper_ensure_call("force-preanchor");
				return;
			}
			hakios_present_outgoing_incall(NO, "present-incall-force");
		});
		notify_register_dispatch("com.hakios.notif.banner", &notif_banner_token, dispatch_get_main_queue(), ^(__unused int t) {
			sb_handle_notif_banner_file();
		});
		notify_register_dispatch("com.hakios.voice.ended", &end_incall_token, dispatch_get_main_queue(), ^(__unused int t) {
			__atomic_store_n(&g_sb_cached_voice_state, 0, __ATOMIC_RELEASE);
			/* 挂断 3s 后若仍无新通话，清零磨砂脏标，全面回归 <2ns 零开销快速通道 */
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)),
			    dispatch_get_main_queue(), ^{
				if (sb_refresh_voice_call_state() == 0) {
					__atomic_store_n(&g_sb_frost_dirty, 0, __ATOMIC_RELEASE);
				}
			});
			g_sb_outgoing_ending = 1;
			__atomic_store_n(&g_sb_incall_activated_once, 0, __ATOMIC_RELEASE);
			g_sb_outgoing_gen++;
			g_sb_outgoing_alert_at = 0;
			g_sb_outgoing_handle_at = 0;
			g_sb_outgoing_recover_count = 0;
			__atomic_store_n(&g_sb_mp_ck_anchored_at, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_sb_last_voice_vol_pct, -1, __ATOMIC_RELEASE);
			g_sb_tracked_voice_vol = -1.0f;
			sb_incall_pill_set_active(NO);
			sb_ck_keeper_end_call();
			if (g_sb_outgoing_alert_handle != nil) {
				id old = g_sb_outgoing_alert_handle;
				g_sb_outgoing_alert_handle = nil;
				SEL invSel = sel_registerName("invalidate");
				if (class_getInstanceMethod(object_getClass(old), invSel) != NULL) {
					((void (*)(id, SEL))objc_msgSend)(old, invSel);
				}
				((void (*)(id, SEL))objc_msgSend)(old, sel_registerName("release"));
				say("hakios: SpringBoard invalidated outgoing SBSRemoteAlert handle on call end\n");
			}
		});
	}
	notify_register_dispatch("com.hakios.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
		layers();
	});
	notify_register_dispatch("com.hakios.switcher", &token, dispatch_get_main_queue(), ^(__unused int t) {
		switcher();
	});
	sb_register_switcher_state();
	az_boot_mark("ctor_tail");
	/*
	 * Belt-and-suspenders unlock. The user can always swipe up to open the home screen -- that
	 * works fine when the touch driver is doing its job. But if touch is still probing, has
	 * failed, or the panel is a FocalTech and the firmware upload is still chewing through
	 * ~114 KB of SPI (that takes a hot second during bring-up), the user ends up staring at a
	 * dark lock screen with nothing to swipe. So we just forcibly dismiss it after 10 seconds
	 * so Darwin always lands on the home screen even in the worst case. Harmless if touch is
	 * already working: the user just doesn't need to swipe themselves.
	 * With autounlock=0 among the kernel's arguments the lock screen stays until it is swiped away
	 * (to show the phone starting the way an iPhone does).
	 */
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "autounlock=0")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			say("hakios: the lock screen stays until it is swiped away (autounlock=0)\n");
			return;
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
	});
}
