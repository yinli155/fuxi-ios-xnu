/*
 * The buttons of the phone -- power, volume up, volume down -- as a source of button records for
 * /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg buttons=1, and only on a phone whose
 * addresses are in the board table below. Which phone it is comes from the device tree's /arm-io
 * device_type (the loader's platform name, as hakios.thermal.c and hakios.fuxi_touch.c read it):
 *
 *   redwood  POCO X5 Pro (SM7325)  PMK8350 + PM7325, PMIC arbiter version 5
 *   fuxi     Xiaomi 13 (SM8550)    PMK8550 + PM8550, PMIC arbiter version 7, its bus 0
 *
 * On both the keys are the same peripherals at the same SPMI addresses; only the arbiter moved.
 *
 * None of the three is a pin of the SoC. They are inputs of two of the power management chips:
 *   power        KPDPWR_N of the power-on block ("PON", pon_hlos@1300) of the PMK8350 / PMK8550
 *   volume down  RESIN_N of the same block
 *   volume up    GPIO6 of the PM7325 / PM8550, pulled up; the key pulls it low
 * Both chips sit on the SPMI bus (slaves 0 and 1), and the way to that bus is the SoC's "PMIC
 * arbiter": it owns the bus and gives each of the systems on the chip (this one, the modem, the
 * always-on processor, TrustZone...) a set of registers per PMIC peripheral -- a "channel" -- to
 * ask for a transfer with. Reads go through the "observer" channels, which every system has for
 * every peripheral, whoever owns it.
 *
 * THIS DRIVER ONLY READS. Nothing is written to either chip, neither a register of a PMIC nor
 * the configuration of the pin: the PMICs make the phone's supplies, and a wrong write there
 * can switch one off. The firmware reads the same keys itself (volume down and volume up choose
 * between fastboot and recovery) and has left both inputs as they are needed; the driver checks
 * that before it believes them, and where it finds something else it says so and leaves that
 * key alone. The only thing written is the command word that asks the arbiter for a read. The
 * arbiter's version is read before any other register of it, and a version the board's layout
 * is not for stops the driver there.
 *
 * What a press is: the PON's "real time status" has a bit per key, set while the key is held
 * (after the block's own debouncing); the GPIO's has the level of the pin. A thread reads the
 * two registers 60 times a second, and a key has changed when two looks in a row say so. A key
 * that reads as held before it has ever been seen released is not believed (a pin that is not
 * what it was taken for must not become a volume key held down for the whole session).
 * No interrupt is used; what one would take is said at the end of this file.
 *
 * The mapping: the phone has what the iPhone X has, whose user space runs here -- a side button
 * and two volume keys, no home button. Power is the side button (HAKIOS_BUTTON_LOCK).
 *
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg
 * buttons_steps=N stops after the first N:
 *   1  map the arbiter's core and read its version      (the first access to that block)
 *   2  find the channels of the two peripherals         (reads of the arbiter's tables)
 *   3  ask each peripheral what it is                   (the first transfers on the bus)
 *   4  read how the keys' inputs are set up, and what they say now
 *   5  watch them                                       (the default)
 *
 * Register layouts: Linux drivers/spmi/spmi-pmic-arb.c (arbiter versions 5 and 7: see the board
 * table), drivers/input/misc/pm8941-pwrkey.c (the "pmk8350" kind), drivers/pinctrl/qcom/pinctrl-
 * spmi-gpio.c, and the phones' own device trees (redwood qcom,spmi@c440000; fuxi qcom,spmi@c42d000,
 * bus 0; both pon_hlos@1300 and gpio_keys).
 */
#ifdef HAKIOS_BUTTONS_HOST_TEST
#include "buttons_host.h"               /* scratch/buttons-check/stub: the kernel's services as the host test has them */
#else
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#endif
#include "hakios_r922_pwr_fast_wake.h"
#include "hakios_r954_k57_standby_power.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
#ifndef HAKIOS_BUTTONS_HOST_TEST
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern void hakios_fb_panel_wake(const char *reason) __attribute__((weak));
#endif

/*
 * Every line goes to the loader's log directly as well: without -v the kernel's own messages
 * reach that log only at the end of a run (with the kernel's message buffer), and "xl log"
 * during a run is to show a press when it happens.
 */
extern void loader_log_putc(char c);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}
#undef printf
#define printf say

#ifdef HAKIOS_BUTTONS_HOST_TEST
/* scratch/buttons-check: the host fixture models the arbiter and sees every access */
uint32_t buttons_host_rd(vm_offset_t address);
void buttons_host_wr(vm_offset_t address, uint32_t value);
#define rd buttons_host_rd
#define wr buttons_host_wr
#else
static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}
#endif

/* ---- the PMIC arbiter ---------------------------------------------------------------------------- */

#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" (0 on both) */

/* the same on versions 5 and 7 */
#define ARB_VERSION             0x000           /* core */
#define ARB_FEATURES            0x004           /* core: [10:0] the number of channels (version 7: those of bus 0) */
#define ARB_FEATURES_CHANNELS   0x7ff
#define ARB_CHANNEL_PERIPHERAL(map) (((map) >> 8) & 0xfff)     /* channel table: [19:8] slave and peripheral */
#define ARB_CHANNEL_INTERRUPTS  (1u << 24)      /* channel table: interrupts go to the owner */
#define ARB_OWNER_SYSTEM        0x7             /* owner table: [2:0] the system that may write through the channel */

#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long"; [11:4] register, [2:0] bytes - 1 */
#define READ_TIMEOUT_US         2000            /* a read takes some tens of microseconds */

/*
 * Where each phone's arbiter is, and how the version it has lays out the tables and the observer
 * channels. Offsets from Linux drivers/spmi/spmi-pmic-arb.c:
 *   version 5  pmic_arb_offset_v5 (observer: 0x10000 * ee + 0x80 * apid), pmic_arb_apid_map_offset_v5
 *              (core 0x900 + 4 n), pmic_arb_apid_owner_v2 (cnfg 0x700 + 4 n), PMIC_ARB_MAX_PERIPHS 512
 *   version 7  pmic_arb_offset_v7 (observer: 0x8000 * ee + 0x20 * apid), pmic_arb_apid_map_offset_v7
 *              (core 0x2000 + 4 n), pmic_arb_apid_owner_v7 (cnfg + 4 n, bus 0), PMIC_ARB_MAX_PERIPHS_V7 1024
 * The command, status and data registers of a channel are the same on both.
 */
struct board {
	const char *    name;                   /* /arm-io device_type */
	vm_offset_t     core_phys;              /* "core": the version, the number of channels, the channel table */
	vm_size_t       core_size;
	vm_offset_t     cnfg_phys;              /* "cnfg": the owner table */
	vm_size_t       cnfg_size;
	vm_offset_t     observer_phys;          /* "obsrvr": the observer channels, a block per system */
	vm_size_t       observer_size;          /* of the block of ARB_SYSTEM, which is all that is mapped */
	uint32_t        version_from;           /* the versions this layout is for: from <= version < to */
	uint32_t        version_to;
	uint32_t        channel_table;          /* core: a word per channel, which peripheral it is */
	uint32_t        owner_table;            /* cnfg: a word per channel, who may write through it */
	uint32_t        observer_system;        /* the observer block of each system */
	uint32_t        observer_channel;       /* each channel in it */
	uint32_t        max_channels;
	const char *    pon_name;
	const char *    pin_name;
};

static const struct board boards[] = {
	{
		/* the phone's device tree, qcom,spmi@c440000 */
		.name = "redwood",
		.core_phys = 0x0c440000UL, .core_size = 0x1100UL,
		.cnfg_phys = 0x0c40a000UL, .cnfg_size = 0x1000UL,
		.observer_phys = 0x0e600000UL, .observer_size = 0x10000UL,
		.version_from = 0x50000000u, .version_to = 0x70000000u,
		.channel_table = 0x900, .owner_table = 0x700,
		.observer_system = 0x10000, .observer_channel = 0x80,
		.max_channels = 512,
		.pon_name = "the PMK8350's power-on block", .pin_name = "GPIO6 of the PM7325",
	},
	{
		/*
		 * the phone's Android device tree, qcom,spmi@c42d000 (bus 0; the keys are on it): core 0xc400000/0x3000,
		 * cnfg 0xc42d000/0x4000, obsrvr 0xc440000/0x80000, qcom,ee 0. Version 8 changed the layout again.
		 */
		.name = "fuxi",
		.core_phys = 0x0c400000UL, .core_size = 0x3000UL,
		.cnfg_phys = 0x0c42d000UL, .cnfg_size = 0x1000UL,
		.observer_phys = 0x0c440000UL, .observer_size = 0x8000UL,
		.version_from = 0x70000000u, .version_to = 0x80000000u,
		.channel_table = 0x2000, .owner_table = 0x000,
		.observer_system = 0x8000, .observer_channel = 0x20,
		.max_channels = 1024,
		.pon_name = "the PMK8550's power-on block", .pin_name = "GPIO6 of the PM8550",
	},
};

static const struct board *board;
static vm_offset_t arb_core, arb_cnfg, arb_observer;

/* one transfer at a time through the arbiter: hakios_spmi_lock() (drivers/core/hakios.platform.c) */

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral: the high byte of its register addresses */
	uint16_t        channel;
	bool            found;
};
static struct peripheral pon = { .id = 0x013 };         /* registers 0x1300 of slave 0 */
static struct peripheral pin = { .id = 0x18d };         /* registers 0x8d00 of slave 1 */

/* How the reads have gone: said once a minute. */
static struct {
	uint64_t reads, failed, total_ns, longest_ns, last_ns;
} bus;

static volatile bool buttons_quiescing;

/*
 * Read `count` (1 to 8) registers of a peripheral, from register `reg` on. Returns NULL, or what
 * went wrong.
 */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + (vm_offset_t)board->observer_channel * p->channel;
	uint64_t start = mach_absolute_time(), now, interval, taken;
	uint32_t status, data[2];
	const char *problem = NULL;

	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	wr(channel + OBSERVER_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	do {
		status = rd(channel + OBSERVER_STATUS);
		now = mach_absolute_time();
	} while (!(status & STATUS_DONE) && now - start < interval);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	hakios_spmi_unlock();

	if (!(status & STATUS_DONE)) {
		problem = "no answer from the arbiter";
	} else if (status & STATUS_DENIED) {
		problem = "the arbiter refuses";
	} else if (status & STATUS_FAILURE) {
		problem = "the transfer failed (nobody at that address?)";
	} else if (status & STATUS_DROPPED) {
		problem = "the transfer was dropped";
	} else {
		for (uint32_t i = 0; i < count; i++) {
			bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
		}
	}
	absolutetime_to_nanoseconds(now - start, &taken);
	bus.reads++;
	bus.total_ns += taken;
	bus.last_ns = taken;
	if (taken > bus.longest_ns) {
		bus.longest_ns = taken;
	}
	if (problem != NULL) {
		bus.failed++;
	}
	return problem;
}

/*
 * Which channel is that peripheral's. Several can be: one per system that may write to it. As
 * Linux chooses: the first, unless a later one is ours to write through.
 */
static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + board->channel_table + 4 * n), owner;

		if (map == 0 || ARB_CHANNEL_PERIPHERAL(map) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + board->owner_table + 4 * n) & ARB_OWNER_SYSTEM;
		printf("buttons: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    (map & ARB_CHANNEL_INTERRUPTS) ? ", which also gets its interrupts" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
		}
	}
	if (!p->found) {
		printf("buttons: no channel of the arbiter is %s (slave %u, peripheral %#x)\n", p->name, p->id >> 8, p->id & 0xff);
	}
}

/* ---- the two peripherals ------------------------------------------------------------------------- */

/* every peripheral of these PMICs */
#define REG_TYPE                0x04
#define REG_SUBTYPE             0x05
#define REG_RT_STATUS           0x10            /* the inputs as they are now */
#define REG_INT_SET_TYPE        0x11            /* interrupts: a bit per input in each of these */
#define REG_INT_POLARITY_HIGH   0x12
#define REG_INT_POLARITY_LOW    0x13
#define REG_INT_ENABLED         0x15
#define REG_INT_LATCHED         0x18
#define REG_INT_PENDING         0x19

/* the power-on block, of the kind that is split in two ("generation 3"): this is its half for the operating system */
#define PON_TYPE                0x01
#define PON_SUBTYPE_HLOS        0x09
#define PON_KPDPWR              0x80            /* in the status and in the interrupt registers */
#define PON_RESIN               0x40

/* the GPIO, of the "LV/MV" kinds */
#define GPIO_TYPE               0x10
#define GPIO_SUBTYPE_LV         0x10
#define GPIO_SUBTYPE_MV_VIN3    0x13            /* 0x10 to 0x13: one layout */
#define GPIO_LEVEL              0x01            /* in the status */
#define GPIO_REG_MODE           0x40            /* [1:0]: 0 input, 1 output, 2 both, 3 analog */
#define GPIO_REG_SUPPLY         0x41
#define GPIO_REG_PULL           0x42            /* [2:0]: 0 to 3 up (30, 1.5, 31.5 uA, 1.5 with a boost), 4 down, 5 none */
#define GPIO_REG_ENABLE         0x46            /* [7] */

#define POLL_MS                 64 /* r883: 31.25Hz->15.6Hz steady (-50% SPMI wakeups, edge=10ms preserved) */
#define POLL_DARK_MS            200
#define POLL_EDGE_MS            10
#define MINUTE_TICKS            (60 * 1000 / POLL_MS)

static struct button {
	const char *    name;
	uint32_t        record;         /* HAKIOS_BUTTON_* */
	bool            usable;         /* its input is what it was taken for */
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as reported */
	uint64_t        since;          /* when it went down */
	uint32_t        presses;
} power = { .name = "power", .record = HAKIOS_BUTTON_LOCK },
    volume_up = { .name = "volume up", .record = HAKIOS_BUTTON_VOLUME_UP },
    volume_down = { .name = "volume down", .record = HAKIOS_BUTTON_VOLUME_DOWN };

/* The time since boot, and the time of day, for the log: "12.345 s (14:03:07.123 UTC)". */
static void
now_text(char *text, size_t size, uint64_t now)
{
	clock_sec_t seconds;
	clock_usec_t micro;
	uint64_t up;

	absolutetime_to_nanoseconds(now, &up);
	clock_get_calendar_microtime(&seconds, &micro);
	snprintf(text, size, "%llu.%03llu s (%02u:%02u:%02u.%03u UTC)", (unsigned long long)(up / NSEC_PER_SEC),
	    (unsigned long long)(up / NSEC_PER_MSEC % 1000), (unsigned)(seconds / 3600 % 24), (unsigned)(seconds / 60 % 60),
	    (unsigned)(seconds % 60), (unsigned)(micro / 1000));
}

/* One look at a key. Counts on 2-sample steady match, or 1-sample instant wake for dark-screen power press. */
static void HAKIOS_R922_PWR_NOFP __attribute__((noinline))
button_look(struct button *b, bool pressed, uint32_t pwr_fast_wake_en, bool is_dark)
{
	uint64_t now = mach_absolute_time(), held;
	bool steady = pressed == b->last;
	bool instant_wake = hakios_r922_pwr_should_instant_wake(
	    pwr_fast_wake_en, is_dark, (b == &power), pressed, b->live, b->down);
	char when[64];

	b->last = pressed;
	if (!b->usable) {
		return;
	}
	if (!b->live) {
		if (steady && !pressed) {
			b->live = true;
			printf("buttons: %s is released now: believed from here on\n", b->name);
		}
		return;
	}
	if (!steady && !instant_wake) {
		return;
	}
	if (pressed == b->down || __atomic_load_n(&buttons_quiescing, __ATOMIC_ACQUIRE)) {
		return;
	}
	b->down = pressed;
	now_text(when, sizeof(when), now);
	if (pressed) {
		b->since = now;
		b->presses++;
		printf("buttons: %s PRESSED at %s%s\n", b->name, when,
		    instant_wake ? " (r922 fast-wake)" : "");
#ifndef HAKIOS_BUTTONS_HOST_TEST
		if (b == &power && hakios_fb_panel_wake != NULL) {
			hakios_fb_panel_wake("power_button");
		}
#endif
	} else {
		absolutetime_to_nanoseconds(now - b->since, &held);
		printf("buttons: %s released at %s, after %llu ms\n", b->name, when, (unsigned long long)(held / NSEC_PER_MSEC));
	}
	hakios_touch_post(pressed ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, b->record, 0, 0);
}

static void HAKIOS_R922_PWR_NOFP
buttons_poll(uint32_t pwr_fast_wake_en, bool is_dark)
{
	static unsigned said;
	const char *problem;
	uint8_t status;

	if (__atomic_load_n(&buttons_quiescing, __ATOMIC_ACQUIRE)) {
		return;
	}

	if (power.usable || volume_down.usable) {
		problem = spmi_read(&pon, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			button_look(&power, (status & PON_KPDPWR) != 0, pwr_fast_wake_en, is_dark);
			button_look(&volume_down, (status & PON_RESIN) != 0, pwr_fast_wake_en, is_dark);
		} else if (said < 8) {
			said++;
			printf("buttons: reading %s: %s\n", pon.name, problem);
		}
	}
	if (volume_up.usable) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			button_look(&volume_up, !(status & GPIO_LEVEL), pwr_fast_wake_en, is_dark);
		} else if (said < 8) {
			said++;
			printf("buttons: reading %s: %s\n", pin.name, problem);
		}
	}
}

/* Step 3: is it what it is taken for? Its type and subtype, registers 0x04 and 0x05. */
static bool
identify(const struct peripheral *p, uint8_t type, uint8_t subtype_from, uint8_t subtype_to)
{
	const char *problem;
	uint8_t is[2];

	if (!p->found) {
		return false;
	}
	printf("buttons: next: read the type of %s through channel %u (2 registers, 0x%02x04)\n", p->name, p->channel, p->id & 0xff);
	problem = spmi_read(p, REG_TYPE, is, 2);
	if (problem != NULL) {
		printf("buttons: %s: %s\n", p->name, problem);
		return false;
	}
	printf("buttons: %s says type %#x, subtype %#x (the read took %llu us)\n", p->name, is[0], is[1],
	    (unsigned long long)(bus.last_ns / 1000));
	if (is[0] != type || is[1] < subtype_from || is[1] > subtype_to) {
		printf("buttons: ... which is not what this driver knows (type %#x, subtype %#x to %#x): left alone\n", type,
		    subtype_from, subtype_to);
		return false;
	}
	return true;
}

/* Step 4 for power and volume down: the status, and how the firmware has left the interrupts (for the note at the end). */
static void
pon_inputs(void)
{
	const char *problem;
	uint8_t r[8], more[2];

	printf("buttons: next: read the status and the interrupt setup of %s (registers 0x1310 to 0x1319)\n", pon.name);
	problem = spmi_read(&pon, REG_RT_STATUS, r, 8);
	if (problem == NULL) {
		problem = spmi_read(&pon, REG_INT_LATCHED, more, 2);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pon.name, problem);
		return;
	}
	printf("buttons: power-on block: status %#x (power %s, volume down %s); interrupts: edge %#x, high %#x, low %#x, "
	    "enabled %#x, latched %#x, pending %#x\n", r[0], (r[0] & PON_KPDPWR) ? "HELD" : "released",
	    (r[0] & PON_RESIN) ? "HELD" : "released", r[REG_INT_SET_TYPE - REG_RT_STATUS], r[REG_INT_POLARITY_HIGH - REG_RT_STATUS],
	    r[REG_INT_POLARITY_LOW - REG_RT_STATUS], r[REG_INT_ENABLED - REG_RT_STATUS], more[0], more[1]);
	power.usable = volume_down.usable = true;
	power.last = r[0] & PON_KPDPWR;
	volume_down.last = r[0] & PON_RESIN;
}

/* Step 4 for volume up: the pin must be an enabled input with a pull-up, as the firmware leaves it. */
static void
pin_input(void)
{
	const char *problem;
	uint8_t c[8], status = 0;
	unsigned mode, pull;

	printf("buttons: next: read the setup and the level of %s (registers 0x8d40 to 0x8d47, 0x8d10)\n", pin.name);
	problem = spmi_read(&pin, GPIO_REG_MODE, c, 8);
	if (problem == NULL) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pin.name, problem);
		return;
	}
	mode = c[0] & 3;
	pull = c[GPIO_REG_PULL - GPIO_REG_MODE] & 7;
	printf("buttons: volume up's pin: mode %u (%s), supply %u, pull %u (%s), %s; registers 0x40.. = %02x %02x %02x %02x %02x %02x "
	    "%02x %02x; level %s\n", mode, mode == 0 ? "input" : mode == 1 ? "output" : mode == 2 ? "input and output" : "analog",
	    c[GPIO_REG_SUPPLY - GPIO_REG_MODE] & 7, pull, pull < 4 ? "up" : pull == 4 ? "down" : "none",
	    (c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80) ? "enabled" : "DISABLED", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
	    (status & GPIO_LEVEL) ? "high (released)" : "LOW (held)");
	if (mode != 0 || pull >= 4 || !(c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80)) {
		printf("buttons: volume up's pin is not an enabled input with a pull-up. Making it one is a write to the PMIC, "
		    "which this driver does not do: volume up is left alone\n");
		return;
	}
	volume_up.usable = true;
	volume_up.last = !(status & GPIO_LEVEL);
}

static void
say_summary(void)
{
	printf("buttons: so far %u presses of power, %u of volume up, %u of volume down; now%s%s%s%s; %llu reads of the bus, "
	    "%llu us each (the longest %llu), %llu failed\n", power.presses, volume_up.presses, volume_down.presses,
	    power.down ? " power" : "", volume_up.down ? " volume-up" : "", volume_down.down ? " volume-down" : "",
	    (power.down || volume_up.down || volume_down.down) ? " held" : " none held", (unsigned long long)bus.reads,
	    (unsigned long long)(bus.reads ? bus.total_ns / bus.reads / 1000 : 0), (unsigned long long)(bus.longest_ns / 1000),
	    (unsigned long long)bus.failed);
}

/* Steps 1 to 4. True if there is something to watch and step 5 is asked for. */
static bool
buttons_bring_up(uint32_t steps)
{
	uint32_t version, channels;
	bool pon_known, pin_known;
	vm_offset_t observer_phys = board->observer_phys + (vm_offset_t)board->observer_system * ARB_SYSTEM;

	pon.name = board->pon_name;
	pin.name = board->pin_name;
	printf("buttons: %s: step 1: map the PMIC arbiter's core (%#lx) and read its version\n", board->name,
	    (unsigned long)board->core_phys);
	arb_core = ml_io_map(board->core_phys, board->core_size);
	if (arb_core == 0) {
		printf("buttons: cannot map the arbiter: no buttons\n");
		return false;
	}
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & ARB_FEATURES_CHANNELS;
	printf("buttons: PMIC arbiter version %#x, %u channels\n", version, channels);
	if (version < board->version_from || version >= board->version_to) {
		printf("buttons: the layout this driver has for %s is that of arbiter versions %#x to %#x: no buttons\n",
		    board->name, board->version_from, board->version_to - 1);
		return false;
	}
	if (channels == 0 || channels > board->max_channels) {
		channels = board->max_channels;
	}
	if (steps < 2) {
		return false;
	}
	printf("buttons: step 2: map the owner table (%#lx) and the observer channels (%#lx), and look through the "
	    "arbiter's table for the channels of the two peripherals\n", (unsigned long)board->cnfg_phys,
	    (unsigned long)observer_phys);
	arb_cnfg = ml_io_map(board->cnfg_phys, board->cnfg_size);
	arb_observer = ml_io_map(observer_phys, board->observer_size);
	if (arb_cnfg == 0 || arb_observer == 0) {
		printf("buttons: cannot map the arbiter: no buttons\n");
		return false;
	}
	find_channel(&pon, channels);
	find_channel(&pin, channels);
	if (steps < 3) {
		return false;
	}
	printf("buttons: step 3: the first transfers on the SPMI bus\n");
	pon_known = identify(&pon, PON_TYPE, PON_SUBTYPE_HLOS, PON_SUBTYPE_HLOS);
	pin_known = identify(&pin, GPIO_TYPE, GPIO_SUBTYPE_LV, GPIO_SUBTYPE_MV_VIN3);
	if (steps < 4) {
		return false;
	}
	printf("buttons: step 4: how the keys' inputs are set up\n");
	if (pon_known) {
		pon_inputs();
	}
	if (pin_known) {
		pin_input();
	}
	if (!power.usable && !volume_up.usable) {
		printf("buttons: nothing that can be read: no buttons\n");
		return false;
	}
	if (power.last || volume_down.last || volume_up.last) {
		printf("buttons: a key reads as held before anything was watched:%s%s%s. It is not reported until it has been "
		    "seen released\n", power.last ? " power" : "", volume_up.last ? " volume-up" : "",
		    volume_down.last ? " volume-down" : "");
	}
	power.live = power.usable && !power.last;
	volume_down.live = volume_down.usable && !volume_down.last;
	volume_up.live = volume_up.usable && !volume_up.last;
	return steps >= 5;
}

/* Step 5, until the bus fails more often than not. */
static void HAKIOS_R922_PWR_NOFP __attribute__((noinline))
buttons_watch(void)
{
	uint32_t wb1_en = 1u;
	uint32_t dark_poll_en = 1u;
	uint32_t pwr_fast_wake_en = 1u;
	uint32_t btn_k57_wakeup_en = 1u;
	uint32_t btn_k57_dark_poll_ms = 0u;
#ifndef HAKIOS_BUTTONS_HOST_TEST
	PE_parse_boot_argn("wb1", &wb1_en, sizeof(wb1_en));
	PE_parse_boot_argn("fuxi_dark_poll", &dark_poll_en, sizeof(dark_poll_en));
	PE_parse_boot_argn("pwr_fast_wake", &pwr_fast_wake_en, sizeof(pwr_fast_wake_en));
	PE_parse_boot_argn("fuxi_standby_wakeups", &btn_k57_wakeup_en, sizeof(btn_k57_wakeup_en));
	PE_parse_boot_argn("pwr_dark_poll_ms", &btn_k57_dark_poll_ms, sizeof(btn_k57_dark_poll_ms));
	if (wb1_en == 0u) {
		dark_poll_en = 0u;
	}
#endif
	uint32_t dark_poll_ms = hakios_r922_pwr_dark_poll_ms(dark_poll_en, pwr_fast_wake_en, POLL_MS, POLL_DARK_MS);
	dark_poll_ms = hakios_k57_buttons_dark_poll_ms(dark_poll_ms, btn_k57_wakeup_en, dark_poll_en, pwr_fast_wake_en, btn_k57_dark_poll_ms);
	uint32_t fast_en_flag = (pwr_fast_wake_en != 0u) ? 1u : 0u;
	printf("buttons: step 5: watching%s%s%s, every %u ms (dark=%u ms, edge=%u ms): power is the side button\n",
	    power.usable ? " power" : "", volume_up.usable ? " volume-up" : "", volume_down.usable ? " volume-down" : "",
	    POLL_MS, dark_poll_ms, POLL_EDGE_MS);
	printf("buttons: r922 pwr-fast-wake armed (en=%u dark_poll_ms=%u instant_pwr=%u)\n",
	    fast_en_flag, dark_poll_ms, fast_en_flag);
	uint32_t elapsed_ms = 0u;
	bool ten_sec_said = false;
	for (;;) {
		if (__atomic_load_n(&buttons_quiescing, __ATOMIC_ACQUIRE)) {
			printf("buttons: quiesced for return\n");
			return;
		}
		bool panel_dark = false;
#ifndef HAKIOS_BUTTONS_HOST_TEST
		panel_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
#endif
		buttons_poll(pwr_fast_wake_en, panel_dark);
		if ((!ten_sec_said && elapsed_ms >= 10000u) || elapsed_ms >= 60000u) {
			say_summary();
			if (elapsed_ms >= 60000u) {
				elapsed_ms = 0u;
			}
			ten_sec_said = true;
		}
		if (bus.failed >= 1000 && bus.failed * 2 > bus.reads) {
			printf("buttons: more than half of %llu reads have failed: giving up\n", (unsigned long long)bus.reads);
			return;
		}
		/* Wave B1 + R922: 边沿未稳态时 10ms 速查；暗屏稳态 50ms (20Hz) 兼顾低功耗与零漏按 */
		bool edge_pending = (power.live && power.last != power.down) ||
		    (volume_up.live && volume_up.last != volume_up.down) ||
		    (volume_down.live && volume_down.last != volume_down.down);
		bool is_dark = false;
#ifndef HAKIOS_BUTTONS_HOST_TEST
		is_dark = (dark_poll_en != 0u) && (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
#endif
		uint32_t step_ms = hakios_k57_buttons_step_ms(
		    dark_poll_en, edge_pending, is_dark, POLL_MS, dark_poll_ms, POLL_EDGE_MS);
		delay_for_interval(step_ms, NSEC_PER_MSEC);
		elapsed_ms += step_ms;
	}
}

static void
buttons_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t steps = (uint32_t)(uintptr_t)parameter;

	if (buttons_bring_up(steps)) {
		buttons_watch();
	} else if (steps < 5) {
		printf("buttons: stopping here (buttons_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

/* The phone this is, from /arm-io device_type; NULL if its arbiter is not in the table. */
static const struct board *
board_of_this_phone(void)
{
	DTEntry arm_io;
	const void *type;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) != kSuccess) {
		return NULL;
	}
	for (unsigned i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
		size_t length = strlen(boards[i].name) + 1;

		if (size == length && memcmp(type, boards[i].name, length) == 0) {
			return &boards[i];
		}
	}
	return NULL;
}

/*
 * Boot-arg press_power=S: a short press of the power key S seconds after boot, and another ten
 * seconds later, given to Darwin as the button driver would give it (press_power_ms=, 150 by
 * default, how long each is held). For trying what Darwin does with the key without anybody
 * there to press it. Works without buttons=1.
 */
static uint32_t press_ms = 150, press_left;
static thread_call_t press_call;

void
hakios_buttons_quiesce(void)
{
	__atomic_store_n(&buttons_quiescing, true, __ATOMIC_RELEASE);
	if (press_call != NULL) {
		(void)thread_call_cancel(press_call);
	}
}

static void
press_step(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static bool down;
	uint64_t deadline;
	char when[64];

	if (__atomic_load_n(&buttons_quiescing, __ATOMIC_ACQUIRE)) {
		return;
	}

	down = !down;
	now_text(when, sizeof(when), mach_absolute_time());
	printf("buttons: press_power: power %s at %s\n", down ? "PRESSED (by the test)" : "released (by the test)", when);
	hakios_touch_post(down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0);
	if (down) {
		clock_interval_to_deadline(press_ms, NSEC_PER_MSEC, &deadline);
	} else if (--press_left > 0) {
		clock_interval_to_deadline(10, NSEC_PER_SEC, &deadline);
	} else {
		return;
	}
	thread_call_enter_delayed(press_call, deadline);
}

static void
press_power_init(void)
{
	uint32_t seconds = 0;
	uint64_t deadline;

	if (!PE_parse_boot_argn("press_power", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	PE_parse_boot_argn("press_power_ms", &press_ms, sizeof(press_ms));
	press_left = 2;
	press_call = thread_call_allocate(press_step, NULL);
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(press_call, deadline);
	printf("buttons: press_power: the power key will be pressed for %u ms at %u s and at %u s\n", press_ms, seconds,
	    seconds + 10);
}

void
hakios_buttons_init(void)
{
	uint32_t enabled = 0, steps = 5;
	thread_t thread;

	press_power_init();
	if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled))) {
		uint32_t touch_screen = 0;

		enabled = PE_parse_boot_argn("touchscreen", &touch_screen, sizeof(touch_screen)) && touch_screen != 0;
	}
	if (!enabled) {
		return;
	}
	PE_parse_boot_argn("buttons_steps", &steps, sizeof(steps));
	if (steps == 0) {
		return;
	}
	board = board_of_this_phone();
	if (board == NULL) {
		printf("buttons: /arm-io device_type is not a phone whose PMIC arbiter this driver knows (redwood, fuxi): "
		    "no buttons\n");
		return;
	}
	/* r883: run buttons poller at BASEPRI_UTILITY (20) so scheduler keeps it on 3xA510 */
	extern kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);
	if (kernel_thread_start_priority(buttons_thread, (void *)(uintptr_t)steps, 20, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * What interrupts would take, instead of looking 60 times a second:
 *
 *   - The arbiter has one interrupt line for all the PMICs' peripherals ("periph_irq": on redwood
 *     through the power domain controller's pin 1 to the interrupt controller's SPI 481). This
 *     kernel has no driver that takes a hardware interrupt other than the timer's so far; that is
 *     the first thing to add (a handler registered for one more interrupt of the GICv3 the kernel
 *     already drives, and that line unmasked and set to level, high).
 *   - Per channel, the arbiter has an enable bit ("ACC_ENABLE"), a status and a clear register
 *     (in the "chnls" region: 0x100, 0x104, 0x108 of 0x10000 per channel on version 5; version 7
 *     has 0x1000 per channel), and per system a summary of which channels have something. Those
 *     are writes to the arbiter, not to a PMIC.
 *   - But the peripheral must be told to raise them as well: for each key a bit in "interrupt
 *     type" (edge), "polarity high" and "polarity low" (both edges), and "enable set". Those are
 *     WRITES TO THE PMIC -- to the power-on block for power and volume down, to the GPIO for
 *     volume up -- unless the firmware has left them set; step 4 prints what it finds there.
 *     After an interrupt the peripheral's latched status is cleared by another write to it.
 *   - Only the system that owns a peripheral's channel gets its interrupts (step 2 prints the
 *     owners).
 * Looking costs two reads of some tens of microseconds each, 60 times a second (the minute's
 * summary line says what they really take), so the reason to want interrupts would not be
 * processor time; it would be a system that sleeps and is to be woken by a key, and this one
 * does not sleep.
 */
