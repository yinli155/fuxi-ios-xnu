/*
 * /dev/hakios-touch: a queue of touch samples (see sys/hakios.input.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

SYSCTL_DECL(_kern_hakios);

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);
extern void hakios_cpufreq_touch_boost_ex(bool is_down) __attribute__((weak));
extern void hakios_cpufreq_touch_set_held(bool held) __attribute__((weak));
extern void hakios_fb_quiet_contact_soft(unsigned held) __attribute__((weak));
extern void hakios_launch_wf_note_touch_up(void) __attribute__((weak));

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 */
void hakios_tl(const char *format, ...) __printflike(1, 2);

void
hakios_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

/* The Fuxi replay needs gesture boundaries without recording every system VSync. */
static bool
scroll_boundary(uint32_t type)
{
	static uint32_t trace = 2;  /* 2: boot argument not yet read */
	if (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP) {
		return false;
	}
	if (trace == 2) {
		uint32_t on = 0;
		trace = PE_parse_boot_argn("fuxi_scroll_trace", &on, sizeof(on)) && on != 0;
	}
	return trace != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "hakios-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct hakios_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void hakios_orderly_return(const char *reason, const char *banner);
extern bool hakios_is_quiescing(void);

static thread_call_t exit_call;
static thread_call_t sysctl_exit_call;
static uint32_t sysctl_exit_armed;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	char banner[96];

	snprintf(banner, sizeof(banner),
	    "\n--- %d fingers held on the screen for %d ms: back to the loader ---\n",
	    EXIT_FINGERS, EXIT_HOLD_MS);
	hakios_orderly_return("five_finger", banner);
}

static void
sysctl_exit_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	hakios_orderly_return("sysctl",
	    "\n--- sysctl kern.hakios.orderly_return=1: back to the loader ---\n");
}

/*
 * Root-only deterministic orderly-return trigger (for automated verification harness).
 * Schedules the exact same asynchronous teardown path as five-finger return after 50 ms
 * so the sysctl caller (e.g. hakios_autotestd) returns cleanly before quiescing.
 */
static int
sysctl_hakios_orderly_return(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int val = (int)os_atomic_load(&sysctl_exit_armed, acquire);
	int error = sysctl_handle_int(oidp, &val, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		return EPERM;
	}
	if (val != 1) {
		return EINVAL;
	}
	if (sysctl_exit_call == NULL) {
		return ENXIO;
	}
	if (hakios_is_quiescing() || os_atomic_xchg(&sysctl_exit_armed, 1u, acq_rel) != 0u) {
		return EALREADY;
	}
	uint64_t deadline;
	clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(sysctl_exit_call, deadline);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, orderly_return, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_hakios_orderly_return, "I",
    "root-only asynchronous orderly return to xnuloader (write 1 to trigger)");

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP)) {
		return;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		if (!hakios_is_quiescing()) {
			clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
			thread_call_enter_delayed(exit_call, deadline);
		}
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

/*
 * What the fingers' samples were like, said every 8 strokes: the lines of touch_lat=1 are many, and a long run's log keeps only its
 * beginning and its end. From the first move after a finger came down, between moves, and from the last move to its lift.
 */
static struct {
	uint64_t last;
	uint32_t strokes, moves, firsts, slow_moves, longest_move, first_sum, first_longest, lift_sum, lift_longest;
	uint32_t finger;
	bool down, moved;
} touch_feel;

static void
touch_feel_add(uint32_t type, uint32_t finger, uint64_t now)
{
	uint64_t nanos;
	uint32_t ms;

	if (type == HAKIOS_TOUCH_DOWN && !touch_feel.down) {
		touch_feel.down = true;
		touch_feel.moved = false;
		touch_feel.finger = finger;
		touch_feel.last = now;
		return;
	}
	if (!touch_feel.down || finger != touch_feel.finger) {
		return;
	}
	absolutetime_to_nanoseconds(now - touch_feel.last, &nanos);
	ms = (uint32_t)(nanos / 1000000);
	touch_feel.last = now;
	if (type == HAKIOS_TOUCH_UP) {
		touch_feel.down = false;
		touch_feel.strokes++;
		touch_feel.lift_sum += ms;
		touch_feel.lift_longest = ms > touch_feel.lift_longest ? ms : touch_feel.lift_longest;
		if (touch_feel.strokes % 8 == 0) {
			printf("touch: %u strokes: first move after %u ms on average, %u at most; %u moves, %u of them over 13 ms apart, %u at most; "
			    "the lift %u ms after the last move on average, %u at most\n", touch_feel.strokes,
			    touch_feel.firsts != 0 ? touch_feel.first_sum / touch_feel.firsts : 0, touch_feel.first_longest, touch_feel.moves,
			    touch_feel.slow_moves, touch_feel.longest_move, touch_feel.lift_sum / touch_feel.strokes, touch_feel.lift_longest);
		}
	} else if (!touch_feel.moved) {
		touch_feel.moved = true;
		touch_feel.firsts++;
		touch_feel.first_sum += ms;
		touch_feel.first_longest = ms > touch_feel.first_longest ? ms : touch_feel.first_longest;
	} else {
		touch_feel.moves++;
		touch_feel.slow_moves += ms > 13;
		touch_feel.longest_move = ms > touch_feel.longest_move ? ms : touch_feel.longest_move;
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct hakios_touch *t;

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (from_driver) {
		touch_feel_add(type, finger, t->time);
	}
	const bool boundary = scroll_boundary(type);
	if (latency_lines() || boundary) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		if (boundary) {
			hakios_tl("tl: p %u %u %u %u at %llu src=%s\n", type, finger, x, y, ns / 1000,
			    from_driver ? "hardware" : "replay");
		} else {
			hakios_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
		}
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	static uint32_t replay_fingers_down;
	unsigned replay_held = 0u;
	if (from_driver) {
		count_fingers(type, finger);
	} else {
		/* r870 K1 (#1360): 跟踪软件注入按指位图，确保 touch_held / quiet_contact 与硬件触控路径 100% 一致 */
		if (finger < 32u) {
			if (type == HAKIOS_TOUCH_DOWN) {
				replay_fingers_down |= (1u << finger);
			} else if (type == HAKIOS_TOUCH_UP) {
				replay_fingers_down &= ~(1u << finger);
			}
		}
		replay_held = (replay_fingers_down != 0u) ? 1u : 0u;
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
	/* r869 (#1347): 物理按键或 screenshot_chord (HAKIOS_BUTTON_DOWN) 按下边沿 0ms 瞬升 CPU/DDR/GPU，加速截屏与 ScreenshotServicesService 冷启（静置 +0mW） */
	if (type == HAKIOS_BUTTON_DOWN) {
		if (hakios_cpufreq_touch_boost_ex != NULL) {
			hakios_cpufreq_touch_boost_ex(true);
		}
	}
	/* r865 K2 / r870 K1 (#1360): 自动 HID 注入 (!from_driver) 补齐 DOWN/MOVE/UP 全周期 quiet_contact + touch_set_held + touch_boost_ex 续期，抬手清零静置 +0mW */
	if (!from_driver) {
		if (type == HAKIOS_TOUCH_DOWN) {
			if (hakios_fb_quiet_contact_soft != NULL) {
				hakios_fb_quiet_contact_soft(1u);
			}
			if (hakios_cpufreq_touch_set_held != NULL) {
				hakios_cpufreq_touch_set_held(true);
			}
			if (hakios_cpufreq_touch_boost_ex != NULL) {
				hakios_cpufreq_touch_boost_ex(true);
			}
		} else if (type == HAKIOS_TOUCH_MOVE) {
			if (hakios_cpufreq_touch_boost_ex != NULL) {
				hakios_cpufreq_touch_boost_ex(false);
			}
		} else if (type == HAKIOS_TOUCH_UP) {
			if (hakios_fb_quiet_contact_soft != NULL) {
				hakios_fb_quiet_contact_soft(replay_held);
			}
			if (hakios_cpufreq_touch_set_held != NULL) {
				hakios_cpufreq_touch_set_held(replay_held != 0u);
			}
			if (hakios_launch_wf_note_touch_up != NULL) {
				hakios_launch_wf_note_touch_up();
			}
			if (hakios_cpufreq_touch_boost_ex != NULL) {
				hakios_cpufreq_touch_boost_ex(false);
			}
		}
	}
}

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	touch_post(type, finger, x, y, true);
}

static int
touch_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	/* a buffer smaller than one record can never be served: say so, instead of blocking for data and then returning 0 (end of file) */
	if (uio_resid(uio) == 0) {
		return 0;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "hakios-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			/* the copy-out failed: put the record back at the head so a lost DOWN or UP does not leave a finger stuck (only if the ring still has room for it) */
			if (touch_tail - touch_head < TOUCH_QUEUE) {
				touch_queue[--touch_head % TOUCH_QUEUE] = t;
			}
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < HAKIOS_TOUCH_DOWN || t.type > HAKIOS_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
hakios_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-touch") == NULL) {
		printf("hakios-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	sysctl_exit_call = thread_call_allocate(sysctl_exit_elapsed, NULL);
	hakios_cpufreq_init();
	hakios_virtio_input_init();
	hakios_goodix_init();
	hakios_fuxi_touch_init();
	hakios_buttons_init();
	hakios_battery_init();
	hakios_ufs_init();
	hakios_fuxi_ufs_probe();
	hakios_net_init();
	hakios_fuxi_gpu_probe();
	hakios_adreno_init();
	hakios_fuxi_wifi_probe();
	hakios_fuxi_wifi_power();
	(void)hakios_fuxi_pcie();     /* fuxi_pcie=N (0/absent = off): PCIe 0 stages 1..N, after Wi-Fi power-up */
	hakios_wifi_init();
	hakios_adsp_init();
	hakios_mpss_init();
}
