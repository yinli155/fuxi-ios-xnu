/*
 * The flashlight of the POCO X5 Pro (redwood): the flash LED module of the PM8350C (SPMI slave 2,
 * registers 0xee00; "qcom,pm8350c-flash-led", four channels), the rear flash LED on its channel 0.
 * Every address and number below belongs to this phone, from Android's own device tree, Xiaomi's
 * driver for it (drivers/leds/leds-qti-flash.c of the phone's kernel, MiCode hakios-s-oss) and
 * what Android does when its own flashlight is switched on (its LED class devices read, nothing
 * written by us):
 *
 *   Android's torch    led:torch_0 at 125 mA through led:switch_0 (channel 0 alone), current
 *                      resolution 12.5 mA ("qcom,ires-ua" 12500): IRESOLUTION bit 0 clear, ITARGET
 *                      code round(125 / 12.5) - 1 = 9; the module enabled (0x46 = 0x80), then the
 *                      channel (0x4e bit 0). Off in the reverse order, ITARGET back to 0. The
 *                      torch has no safety timer (its bit is kept clear, as the driver keeps it)
 *   at Android's probe channel 0's strobe is the software's (0x4a: bits 6:4 and 2 clear) and its
 *                      safety timer off (0x3e bit 7 clear)
 *
 * Writing to a PMIC is not like writing anywhere else: the PMICs make the phone's supplies. So
 * every write goes through one function that takes only this module's registers above (the
 * peripheral the arbiter's channel is checked to be, the registers by a list), every write is
 * read back, and any surprise ends all writing for the run. Transfers through the arbiter are made
 * one at a time with the buttons' driver (hakios_spmi_lock()): two at once, and it drops one.
 *
 * What Darwin's flashlight is on this machine: the loader says the camera has a flash (with torch=N,
 * /product/camera "flash": MobileGestalt's camera-flash, Control Center's flashlight button), and
 * libhakios.media.dylib in mediaserverd hands FigFlashlight, which finds no camera here, a device
 * of ours whose torch level is written to /dev/hakios-torch (userland/src/inject_media.c).
 *
 * Nothing here is done unless a boot-arg asks for it:
 *
 *   torch=1    a look, reading only: the arbiter's channel for the module and who may write
 *              through it, the module's type, its registers, the PMIC's temperature alarm
 *   torch=2    ... and the light on once at Android's torch current for torch_secs (default 2),
 *              then off, every write read back
 *   torch=3    ... no light at the start; the light for Darwin until the run ends: /dev/hakios-torch
 *              takes a level of 0 to 1000 (a 32-bit number; thousandths of Android's current, 0
 *              off) and the module is set to it -- never above Android's 125 mA; a read gives
 *              what is lit now
 *
 * Limits, whatever asks: Android's current at most; the light on for torch_max_s at a time at most
 * (default 30, never more than 120), after which it stays off until it is asked for anew (0, then
 * more); while it is on, ten times a second, the module's fault and over-temperature flags, the
 * PMIC's temperature alarm and the battery's temperature (at most 45 C; from the audio DSP's battery
 * manager with adsp=1, or the firmware's with battery=1; with neither the other two guard): any of
 * them, a read that fails or a write that does not read back, and the light goes off and stays off
 * for the rest of the run. At the run's end (and on a panic's way out) it goes off.
 *
 * Register layouts: Linux drivers/spmi/spmi-pmic-arb.c (arbiter version 5: a system's write
 * channel for a peripheral is 0x10000 bytes of "chnls" per channel), Xiaomi's leds-qti-flash.c,
 * drivers/thermal/qcom/qcom-spmi-temp-alarm.c.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/uio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

static uint32_t level;
static bool broken, leaving, ever_lit;
/* set only while dark() runs: the "turn off" writes may pass the `broken' latch (a lit LED must always get its off writes) */
static volatile bool forcing;

#define TORCH_MMIO_PAGE_MASK    0x3fffUL

/* 严格按 16KB 页向下对齐映射 MMIO 并补回页内偏移，确保非 0x4000 对齐物理地址绝不偏移错位 */
static vm_offset_t
torch_io_map_aligned(vm_offset_t phys, vm_size_t size)
{
	vm_offset_t base = phys & ~TORCH_MMIO_PAGE_MASK;
	vm_offset_t off = phys - base;
	vm_size_t span = (off + size + TORCH_MMIO_PAGE_MASK) & ~TORCH_MMIO_PAGE_MASK;
	vm_offset_t va = ml_io_map(base, span);

	return va ? (va + off) : 0;
}

static int say(const char *format, ...) __printflike(1, 2);

/* every line to the loader's log as well (and to the console when that may be written) */
static int
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (!leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

/*
 * The events that matter (lit, off, cut, trouble) are also kept, and said again at the run's end:
 * the log of a long run keeps its beginning and its end, and these happen in between.
 */
#define NOTES                   24
static char notes[NOTES][200];
static unsigned noted;

static void note(const char *format, ...) __printflike(1, 2);

static void
note(const char *format, ...)
{
	char *slot = notes[noted++ % NOTES];
	uint64_t ns;
	va_list list;
	int n;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	n = snprintf(slot, sizeof(notes[0]), "%llu.%03llu s: ", ns / NSEC_PER_SEC, ns / NSEC_PER_MSEC % 1000);
	va_start(list, format);
	vsnprintf(slot + n, sizeof(notes[0]) - (size_t)n, format, list);
	va_end(list);
	say("torch: %s\n", slot);
}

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

static void
spin_us(uint32_t us)
{
	uint64_t until;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &until);
	until += mach_absolute_time();
	while (mach_absolute_time() < until) {
	}
}

static void
wait_ms(uint32_t ms)
{
	if (leaving) {
		spin_us(ms * 1000);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

/* ---- 多平台 SPMI PMIC 仲裁器适配（v5: redwood / PM8350C，v7: fuxi / PM8550） ---------------------- */

#define ARB_SYSTEM              0               /* 本核执行环境编号（设备树 "qcom,ee" = 0） */

#define ARB_VERSION             0x000
#define ARB_FEATURES            0x004
#define ARB_CHANNEL_AT(b, n)    ((b)->channel_table + 4u * (n)) /* [19:8] slave << 8 | peripheral */
#define ARB_OWNER_AT(b, n)      ((b)->owner_table + 4u * (n))   /* [2:0] 允许写入的系统 EE */

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)      /* extended register write long; [11:4] reg, [2:0] bytes - 1 */
#define COMMAND_READ            (1u << 27)      /* extended register read long */
#define TRANSFER_TIMEOUT_US     2000
#define DROPPED                 "the transfer was dropped"

struct torch_board {
	const char *    name;
	vm_offset_t     core_phys;
	vm_size_t       core_size;
	vm_offset_t     cnfg_phys;
	vm_size_t       cnfg_size;
	vm_offset_t     observer_phys;
	vm_size_t       observer_size;
	vm_offset_t     chnls_phys;
	vm_size_t       chnl_stride;
	uint32_t        version_from;
	uint32_t        version_to;
	uint32_t        channel_table;
	uint32_t        owner_table;
	uint32_t        observer_system;
	uint32_t        observer_channel;
	uint32_t        max_channels;
	uint16_t        flash_id;
	uint16_t        alarm_id;
	uint8_t         ch_mask;                /* 参与手电筒点亮的通道掩码（redwood: 0x01, fuxi: 0x03 双灯珠） */
	uint32_t        max_ma_per_ch;          /* 单通道最大允许电流（mA，严格限流防过热） */
	const char *    flash_name;
	const char *    alarm_name;
};

static const struct torch_board torch_boards[] = {
	{
		/* POCO X5 Pro (redwood / SM7325): PM8350C slave 2, SPMI Arbiter v5 */
		.name = "redwood",
		.core_phys = 0x0c440000UL, .core_size = 0x1100UL,
		.cnfg_phys = 0x0c40a000UL, .cnfg_size = 0x1000UL,
		.observer_phys = 0x0e600000UL, .observer_size = 0x10000UL,
		.chnls_phys = 0x0c600000UL, .chnl_stride = 0x10000UL,
		.version_from = 0x50000000u, .version_to = 0x70000000u,
		.channel_table = 0x900, .owner_table = 0x700,
		.observer_system = 0x10000, .observer_channel = 0x80,
		.max_channels = 512,
		.flash_id = 0x2ee, .alarm_id = 0x20a,
		.ch_mask = 0x01, .max_ma_per_ch = 125,
		.flash_name = "PM8350C flash LED",
		.alarm_name = "PM8350C temp alarm",
	},
	{
		/* Xiaomi 13 (fuxi / SM8550): PM8550 slave 1 0xee00 (qcom,pm8350c-flash-led), SPMI Arbiter v7 */
		.name = "fuxi",
		.core_phys = 0x0c400000UL, .core_size = 0x3000UL,
		.cnfg_phys = 0x0c42d000UL, .cnfg_size = 0x1000UL,
		.observer_phys = 0x0c440000UL, .observer_size = 0x8000UL,
		.chnls_phys = 0x0c500000UL, .chnl_stride = 0x1000UL,
		.version_from = 0x70000000u, .version_to = 0x80000000u,
		.channel_table = 0x2000, .owner_table = 0x000,
		.observer_system = 0x8000, .observer_channel = 0x20,
		.max_channels = 1024,
		.flash_id = 0x1ee, .alarm_id = 0x10a,
		.ch_mask = 0x03, .max_ma_per_ch = 75,   /* 双通道各 <= 75 mA（合计 <= 150 mA，安全低发热白光） */
		.flash_name = "PM8550 flash LED",
		.alarm_name = "PM8550 temp alarm",
	},
};

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;          /* 该外设的写通道映射（仅限闪光灯模块） */
};
static const struct torch_board *board;
static struct peripheral flash;
static struct peripheral alarm;

static vm_offset_t arb_core, arb_cnfg, arb_observer;
static uint8_t alarm_subtype;

static const struct torch_board *
torch_board_of_this_phone(void)
{
	DTEntry arm_io;
	const void *type;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) != kSuccess) {
		return NULL;
	}
	for (unsigned i = 0; i < sizeof(torch_boards) / sizeof(torch_boards[0]); i++) {
		size_t length = strlen(torch_boards[i].name) + 1;

		if (size == length && memcmp(type, torch_boards[i].name, length) == 0) {
			return &torch_boards[i];
		}
	}
	return NULL;
}

/* (the arbiter one transfer at a time with the buttons' driver; at the run's end the others are stopped, perhaps holding it) */
static void
lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
unlock(void)
{
	if (!leaving) {
		hakios_spmi_unlock();
	}
}

static const char *
wait_done(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;
	uint32_t timeout_us = leaving ? 500u : TRANSFER_TIMEOUT_US;

	nanoseconds_to_absolutetime((uint64_t)timeout_us * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? DROPPED : NULL;
}

/*
 * `count' (1 to 8) registers from `reg' on; NULL, or what went wrong. A transfer the arbiter drops
 * now and then (the buttons' driver sees one in a thousand or so, from whatever else is on the bus)
 * is asked for again, twice at most.
 */
static const char *spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count);

static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		if ((problem = spmi_read_once(p, reg, bytes, count)) == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static const char *
spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel;
	const char *problem;
	uint32_t data[2];

	if (!p->found || board == NULL || arb_observer == 0) {
		return "no channel";
	}
	channel = arb_observer + (vm_offset_t)board->observer_channel * p->channel;
	lock();
	wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	__asm__ volatile("dsb sy" ::: "memory");
	problem = wait_done(channel);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

/* ---- 闪光灯模块寄存器定义（PM8350C / PM8550 通用 4 通道 Flash LED IP，type 0x18 subtype 0x07） ---- */

#define FLASH_REVISION1         0x00
#define FLASH_TYPE              0x04            /* 0x18: Flash LED 模块 */
#define FLASH_SUBTYPE           0x05            /* 0x07: 4 通道 */
#define FLASH_STATUS1           0x06            /* 通道开路或短路状态 */
#define FLASH_STATUS2           0x07
#define  STATUS2_OTST1          0x20            /* 过温一级/二级阈值标志 */
#define  STATUS2_OTST2          0x10
#define  STATUS2_VPH_LOW        0x01            /* 供电跌落标志 */
#define FLASH_INT_RT_STS        0x10
#define  RT_STS_FAULT           0x01            /* 开路、短路或供电未就绪 */
#define FLASH_SAFETY_TIMER0     0x3e            /* [7] 通道 0 安全定时器使能 */
#define FLASH_SAFETY_TIMER1     0x3f            /* [7] 通道 1 安全定时器使能 */
#define FLASH_ITARGET0          0x42            /* [6:0]: 通道 0 目标电流 (code + 1) * 分辨率 */
#define FLASH_ITARGET1          0x43            /* [6:0]: 通道 1 目标电流 (code + 1) * 分辨率 */
#define FLASH_MODULE_EN         0x46            /* [7] 模块总使能 */
#define FLASH_IRESOLUTION       0x49            /* 每通道 1 bit: 0 = 12.5 mA, 1 = 5 mA */
#define FLASH_STROBE_CTRL0      0x4a            /* [6:4] 硬件触发方式, [2] 硬件触发使能 */
#define FLASH_STROBE_CTRL1      0x4b
#define FLASH_EN_LED_CTRL       0x4e            /* 每通道 1 bit 使能开关 */
#define FLASH_OTST2_CFG1        0x78
#define FLASH_OTST1_CFG1        0x7a

#define ALARM_SUBTYPE           0x05            /* 0x08: 一代, 0x09: 二代 */
#define ALARM_STATUS            0x08            /* 过温阶段: [1:0] (一代) 或 [6:4] (二代) */

#define IRES_UA                 12500u          /* 电流分辨率 12.5 mA ("qcom,ires-ua") */
#define HOTTEST_BATTERY_C       45

static const uint8_t writable_regs[] = {
	FLASH_SAFETY_TIMER0, FLASH_SAFETY_TIMER1,
	FLASH_ITARGET0, FLASH_ITARGET1,
	FLASH_MODULE_EN, FLASH_IRESOLUTION,
	FLASH_STROBE_CTRL0, FLASH_STROBE_CTRL1,
	FLASH_EN_LED_CTRL,
};

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		note("%s: no more writing to the flash module for the rest of the run", why);
	}
}

/*
 * 仅允许写入白名单内的闪光灯模块寄存器，且每次写入前校验仲裁器通道归属、写入后读回核对。
 */
static bool
put(uint8_t reg, uint8_t value)
{
	const char *problem;
	uint8_t back = 0xff;
	bool allowed = false;

	for (size_t i = 0; i < sizeof(writable_regs); i++) {
		allowed |= writable_regs[i] == reg;
	}
	/* forcing 仅在 dark() 关灯时置位，确保异常后仍能强制灭灯 */
	if ((broken && !forcing) || !allowed || board == NULL || !flash.writable || flash.write == 0 ||
	    flash.id != board->flash_id) {
		give_up(allowed ? "a write that may not be made" : "a register that is not to be written");
		return false;
	}
	/* 再次校验仲裁器通道映射确属闪光灯模块 */
	if (((rd(arb_core + ARB_CHANNEL_AT(board, flash.channel)) >> 8) & 0xfff) != flash.id) {
		give_up("the arbiter's channel is no longer the flash module's");
		return false;
	}
	for (int tries = 0; tries < (leaving ? 1 : 3); tries++) {
		lock();
		wr(flash.write + CHANNEL_WDATA0, value);
		__asm__ volatile("dsb sy" ::: "memory");
		wr(flash.write + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4);
		__asm__ volatile("dsb sy" ::: "memory");
		problem = wait_done(flash.write);
		unlock();
		if (problem == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	if (leaving) {
		return problem == NULL;
	}
	if (problem != NULL || (problem = spmi_read(&flash, reg, &back, 1)) != NULL) {
		say("torch: %#04x <- %#04x: %s\n", reg, value, problem);
		give_up("a write that failed");
		return false;
	}
	if (back != value) {
		say("torch: %#04x <- %#04x, but it reads %#04x\n", reg, value, back);
		give_up("a register that did not read back as written");
		return false;
	}
	return true;
}

static bool
get(const struct peripheral *p, uint8_t reg, uint8_t *value)
{
	const char *problem = spmi_read(p, reg, value, 1);

	if (problem != NULL) {
		say("torch: reading %#04x of %s: %s\n", reg, p->name, problem);
		return false;
	}
	return true;
}

/* 仅修改 mask 指定位 */
static bool
put_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now;

	if (!get(&flash, reg, &now)) {
		give_up("a read that failed");
		return false;
	}
	return (now & mask) == (value & mask) || put(reg, (uint8_t)((now & ~mask) | (value & mask)));
}

static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL_AT(board, n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER_AT(board, n)) & 7;
		say("torch: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    owner == ARB_SYSTEM ? ", which is us" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = owner == ARB_SYSTEM;
		}
	}
	if (!p->found) {
		say("torch: no channel of the arbiter is %s\n", p->name);
	}
}

static void
show_registers(void)
{
	uint8_t r[8];
	char line[200];

	for (unsigned base = 0; base < 0x100; base += 0x20) {
		int n = snprintf(line, sizeof(line), "torch: %#04x:", base);

		for (unsigned i = 0; i < 0x20; i += 8) {
			if (spmi_read(&flash, (uint8_t)(base + i), r, 8) != NULL) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " (unreadable)");
				continue;
			}
			for (unsigned j = 0; j < 8; j++) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %02x", r[j]);
			}
		}
		say("%s\n", line);
	}
}

/* What would make the light go off now, or NULL. */
static const char *
trouble(void)
{
	static char why[180];
	uint8_t rt = 0, status1 = 0, status2 = 0, alarm_status = 0, stage;

	if (!get(&flash, FLASH_INT_RT_STS, &rt) || !get(&flash, FLASH_STATUS1, &status1) ||
	    !get(&flash, FLASH_STATUS2, &status2) || (alarm.found && !get(&alarm, ALARM_STATUS, &alarm_status))) {
		return "a read of the flags that failed";
	}
	stage = alarm_subtype == 0x08 ? alarm_status & 0x03 : (alarm_status >> 4) & 0x07;
	if ((rt & RT_STS_FAULT) || status1 != 0 || (status2 & (STATUS2_OTST1 | STATUS2_OTST2 | STATUS2_VPH_LOW)) || stage != 0) {
		uint8_t more[8] = { 0 }, latched[2] = { 0 };

		(void)spmi_read(&flash, 0x06, more, 8);
		(void)spmi_read(&flash, 0x18, latched, 2);
		snprintf(why, sizeof(why), "the module says fault %#x, channels %#x, temperature and supply %#x (0x06-0x0d: %02x %02x %02x "
		    "%02x %02x %02x %02x %02x, latched %#x); the PMIC's temperature stage %u", rt, status1, status2, more[0], more[1],
		    more[2], more[3], more[4], more[5], more[6], more[7], latched[0], stage);
		return why;
	}
	if (hakios_battery_temperature() >= HOTTEST_BATTERY_C) {
		snprintf(why, sizeof(why), "the battery is at %d C", hakios_battery_temperature());
		return why;
	}
	return NULL;
}

static bool configured, lit;

/* 按设备通道掩码完成一次性初始化：软件触发 strobe、关闭硬件 flash 安全定时器（由驱动定时护栏托管）。 */
static bool
configure(void)
{
	bool ok = true;

	if (configured) {
		return true;
	}
	if (board->ch_mask & 0x01) {
		ok = ok && put_bits(FLASH_STROBE_CTRL0, 0x74, 0x00) && put_bits(FLASH_SAFETY_TIMER0, 0x80, 0x00);
	}
	if (board->ch_mask & 0x02) {
		ok = ok && put_bits(FLASH_STROBE_CTRL1, 0x74, 0x00) && put_bits(FLASH_SAFETY_TIMER1, 0x80, 0x00);
	}
	if (ok) {
		configured = true;
	}
	return configured;
}

/* 按千分比 permille (1..1000) 点亮手电筒：每通道电流严格不超过 board->max_ma_per_ch。 */
static bool
light(uint32_t permille)
{
	uint32_t max_code = board->max_ma_per_ch * 1000u / IRES_UA - 1u;
	uint32_t ua = board->max_ma_per_ch * 1000u * permille / 1000u;
	uint32_t code;
	const char *why;

	if (ua < IRES_UA) {
		ua = IRES_UA;           /* 最低一档：12.5 mA */
	}
	code = (ua + IRES_UA / 2u) / IRES_UA - 1u;
	if (code > max_code) {
		code = max_code;
	}
	if (!lit && (why = trouble()) != NULL) {
		note("not lit: %s", why);
		give_up("trouble before the light");
		return false;
	}
	if (!configure() || !put_bits(FLASH_IRESOLUTION, board->ch_mask, 0x00)) {
		return false;
	}
	if ((board->ch_mask & 0x01) && !put_bits(FLASH_ITARGET0, 0x7f, (uint8_t)code)) {
		return false;
	}
	if ((board->ch_mask & 0x02) && !put_bits(FLASH_ITARGET1, 0x7f, (uint8_t)code)) {
		return false;
	}
	if (!lit) {
		/* 先置 lit 与 ever_lit，确保后续使能写若部分落地但读回失败，退出与 quiesce 仍强制执行 dark() */
		lit = true;
		ever_lit = true;
		if (!put(FLASH_MODULE_EN, 0x80) || !put_bits(FLASH_EN_LED_CTRL, board->ch_mask, board->ch_mask)) {
			return false;
		}
	}
	return true;
}

/* 按反序彻底熄灭手电筒：先关通道开关、再关模块总使能、再清零目标电流与安全定时器。 */
static bool
dark(void)
{
	uint8_t mask = board != NULL ? board->ch_mask : 0x03;
	bool ok;

	/* forcing 期间跳过 broken 锁存，且所有关灯步骤全部执行，绝不半途退出导致常亮 */
	forcing = true;
	ok = put_bits(FLASH_EN_LED_CTRL, mask, 0x00);
	ok = put(FLASH_MODULE_EN, 0x00) && ok;
	if (mask & 0x01) {
		ok = put_bits(FLASH_ITARGET0, 0x7f, 0x00) && ok;
		ok = put_bits(FLASH_SAFETY_TIMER0, 0x80, 0x00) && ok;
	}
	if (mask & 0x02) {
		ok = put_bits(FLASH_ITARGET1, 0x7f, 0x00) && ok;
		ok = put_bits(FLASH_SAFETY_TIMER1, 0x80, 0x00) && ok;
	}
	forcing = false;
	lit = !ok && lit;
	return ok;
}

/* ---- torch=3: /dev/hakios-torch 服务 Darwin 手电筒 -------------------------------------------------- */

static volatile uint32_t wanted;                /* 最近一次请求的亮度千分比 0..1000 */
static volatile uint32_t asked;                 /* 写入次数计数 */
static uint32_t torch_wake_event;               /* Wave B1: 熄灭态事件睡眠唤醒通道 */
static uint32_t max_secs = 60;                  /* 单次点亮安全时长上限（默认 60s，最高 120s） */

static int
torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value;
	int error;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(value)) {
		if ((error = uiomove((caddr_t)&value, sizeof(value), uio)) != 0) {
			return error;
		}
		wanted = value > 1000 ? 1000 : value;
		asked++;
		thread_wakeup((event_t)&torch_wake_event);
	}
	return 0;
}

/* what is lit now: the level, 0 if nothing */
static uint32_t shown;

static int
torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value = shown;

	return uiomove((caddr_t)&value, (int)MIN(sizeof(value), (size_t)uio_resid(uio)), uio);
}

static int
torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw torch_cdevsw = {
	.d_open = torch_open, .d_close = torch_open, .d_read = torch_read, .d_write = torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
serve(void)
{
	uint32_t applied = 0, times = 0, cut = 0;
	uint64_t since = 0, last_look = 0;
	bool waiting_for_off = false;           /* cut at the limit: dark until Darwin asks for 0 */
	int major = cdevsw_add(-1, &torch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
		say("torch: /dev/hakios-torch cannot be made\n");
		return;
	}
	say("torch: %s: THE LIGHT IS DARWIN'S (/dev/hakios-torch): ch_mask=%#x, <= %u mA/ch, <= %u s/req\n",
	    board->name, board->ch_mask, board->max_ma_per_ch, max_secs);
	while (!broken) {
		uint32_t want = wanted;
		uint64_t now = now_ms();

		if (want == 0) {
			waiting_for_off = false;
		}
		if (waiting_for_off) {
			want = 0;
		}
		if (want != applied) {
			if (want == 0 ? dark() : light(want)) {
				if (applied == 0) {
					since = now;
					times++;
				}
				if (want == 0) {
					note("off (Darwin asked for 0)");
				} else {
					note("ON (Darwin asked for %u of 1000; the battery %d C)", wanted, hakios_battery_temperature());
				}
				applied = want;
				shown = want;
			} else {
				break;
			}
		}
		if (applied != 0 && now - since >= max_secs * 1000ull) {
			cut++;
			note("on for %u s, the limit: off until Darwin asks again", max_secs);
			waiting_for_off = true;
			if (!dark()) {
				break;
			}
			applied = 0;
			shown = 0;
			continue;
		}
		if (applied != 0 && now - last_look >= 100) {
			const char *why;

			last_look = now;
			if ((why = trouble()) != NULL) {
				note("OFF: %s", why);
				(void)dark();
				give_up("trouble while lit");
				break;
			}
		}
		/* Wave B1: 手电筒熄灭态告别 50Hz wait_ms(20)，切为 1000ms 事件睡眠；写入 /dev/hakios-torch 0ms 瞬醒 */
		static int dark_poll_cached = -1;
		if (dark_poll_cached < 0) {
			uint32_t wb1 = 1u, v = 1u;
			PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			PE_parse_boot_argn("fuxi_dark_poll", &v, sizeof(v));
			dark_poll_cached = (wb1 != 0u && v != 0u) ? 1 : 0;
		}
		if (applied == 0u && wanted == 0u && !leaving && dark_poll_cached != 0) {
			uint64_t deadline;
			clock_interval_to_deadline(1000u, NSEC_PER_MSEC, &deadline);
			assert_wait_deadline((event_t)&torch_wake_event, THREAD_UNINT, deadline);
			if (wanted != 0u || broken || leaving) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				(void)thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			wait_ms(20);
		}
	}
	if (lit) {
		(void)dark();
	}
	shown = 0;
	say("torch: the light is given up on (%u times lit, %u cut at %u s)\n", times, cut, max_secs);
}

/* ---- the start ------------------------------------------------------------------------------------- */

static void
torch_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t version, channels;
	uint8_t id[2] = { 0, 0 }, revision = 0, alarm_status = 0;
	vm_offset_t obs_phys;

	board = torch_board_of_this_phone();
	if (board == NULL) {
		say("torch: /arm-io device_type is not in board table (redwood, fuxi)\n");
		goto out;
	}
	flash.name = board->flash_name;
	flash.id = board->flash_id;
	alarm.name = board->alarm_name;
	alarm.id = board->alarm_id;
	say("torch: %s: level %u: %s\n", board->name, level, level == 1 ? "a look, reading only" :
	    level == 2 ? "the light on once" : "the light for Darwin");
	obs_phys = board->observer_phys + (vm_offset_t)board->observer_system * ARB_SYSTEM;
	arb_core = torch_io_map_aligned(board->core_phys, board->core_size);
	arb_cnfg = torch_io_map_aligned(board->cnfg_phys, board->cnfg_size);
	arb_observer = torch_io_map_aligned(obs_phys, board->observer_size);
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
		say("torch: %s: could not map the PMIC arbiter\n", board->name);
		goto out;
	}
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (version < board->version_from || version >= board->version_to) {
		say("torch: %s: unexpected PMIC arbiter version %#x: nothing done\n", board->name, version);
		goto out;
	}
	if (channels == 0 || channels > board->max_channels) {
		channels = board->max_channels;
	}
	find_channel(&flash, channels);
	find_channel(&alarm, channels);
	if (!flash.found || spmi_read(&flash, FLASH_TYPE, id, 2) != NULL || spmi_read(&flash, FLASH_REVISION1, &revision, 1) != NULL) {
		say("torch: the flash module cannot be read\n");
		goto out;
	}
	say("torch: the module says type %#x, subtype %#x, revision %#x%s\n", id[0], id[1], revision,
	    id[0] == 0x18 && id[1] == 0x07 ? ": a flash LED module of four channels, as Android's driver expects" : ": NOT WHAT WAS EXPECTED");
	if (level <= 2) {
		show_registers();
	}
	if (alarm.found && get(&alarm, ALARM_SUBTYPE, &alarm_subtype) && get(&alarm, ALARM_STATUS, &alarm_status)) {
		uint8_t stage = alarm_subtype == 0x08 ? alarm_status & 0x03 : (alarm_status >> 4) & 0x07;

		say("torch: the PMIC's temperature alarm (subtype %#x) says %#x: stage %u%s\n", alarm_subtype, alarm_status, stage,
		    stage == 0 ? " (all is well)" : "");
	} else {
		alarm.found = false;
	}
	if (id[0] != 0x18 || id[1] != 0x07 || level < 2) {
		goto out;
	}
	if (!flash.writable) {
		say("torch: the channel is not ours to write through: nothing written\n");
		goto out;
	}
	flash.write = torch_io_map_aligned(board->chnls_phys + board->chnl_stride * flash.channel, 0x1000);
	if (flash.write == 0) {
		say("torch: could not map flash write channel %u\n", flash.channel);
		goto out;
	}
	PE_parse_boot_argn("torch_max_s", &max_secs, sizeof(max_secs));
	max_secs = max_secs < 1 ? 1 : max_secs > 120 ? 120 : max_secs;
	if (level == 2) {
		uint32_t secs = 2;
		uint64_t until;
		const char *why = NULL;

		PE_parse_boot_argn("torch_secs", &secs, sizeof(secs));
		secs = secs < 1 ? 1 : secs > max_secs ? max_secs : secs;
		say("torch: the light ON at %u mA/ch (ch_mask=%#x, 12.5 mA steps) for %u s\n",
		    board->max_ma_per_ch, board->ch_mask, secs);
		if (light(1000)) {
			uint8_t rt = 0, s1 = 0, s2 = 0;

			wait_ms(50);
			(void)get(&flash, FLASH_INT_RT_STS, &rt);
			(void)get(&flash, FLASH_STATUS1, &s1);
			(void)get(&flash, FLASH_STATUS2, &s2);
			note("lit at %u mA/ch; 50 ms on: interrupt status %#x (%s), channels %#x, temperature and supply %#x",
			    board->max_ma_per_ch, rt, (rt & 0x10) ? "ramped up" : "NOT ramped up", s1, s2);
			show_registers();
			for (until = now_ms() + secs * 1000ull; now_ms() < until && (why = trouble()) == NULL;) {
				wait_ms(100);
			}
			if (why != NULL) {
				note("OFF early: %s", why);
			}
			if (dark()) {
				note("off again after %u s", secs);
			}
			show_registers();
		} else if (lit) {
			(void)dark();
		}
	} else {
		serve();
	}
out:
	say("torch: done\n");
	thread_terminate(current_thread());
}

void
hakios_torch_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("torch", &level, sizeof(level)) || level == 0) {
		return;
	}
	level = level > 3 ? 3 : level;
	if (kernel_thread_start(torch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* 关机或 panic 返回 loader 时强制熄灭手电筒（关中断单核态：无锁、无睡眠、有界 500us 超时）。 */
void
hakios_torch_quiesce(void)
{
	uint8_t module = 0xff, channels = 0xff, target0 = 0xff, target1 = 0xff;
	uint8_t mask = board != NULL ? board->ch_mask : 0x03;

	if (level < 2 || flash.write == 0) {
		return;
	}
	leaving = true;
	if (!lit && !ever_lit) {
		say("torch: quiesce: never lit (dark)\n");
		return;
	}
	broken = false;         /* 退出前强制解锁以便彻底关灯 */
	forcing = true;
	(void)put(FLASH_EN_LED_CTRL, 0x00);
	(void)put(FLASH_MODULE_EN, 0x00);
	if (mask & 0x01) {
		(void)put(FLASH_ITARGET0, 0x00);
	}
	if (mask & 0x02) {
		(void)put(FLASH_ITARGET1, 0x00);
	}
	forcing = false;
	lit = false;
	say("torch: what happened in this run (%u events):\n", noted);
	for (unsigned i = noted > NOTES ? noted - NOTES : 0; i < noted; i++) {
		say("torch:   %s\n", notes[i % NOTES]);
	}
	(void)spmi_read_once(&flash, FLASH_MODULE_EN, &module, 1);
	(void)spmi_read_once(&flash, FLASH_EN_LED_CTRL, &channels, 1);
	(void)spmi_read_once(&flash, FLASH_ITARGET0, &target0, 1);
	(void)spmi_read_once(&flash, FLASH_ITARGET1, &target1, 1);
	say("torch: at the run's end the module reads: enable %#04x, channels %#04x, target0 %#04x, target1 %#04x%s\n",
	    module, channels, target0, target1,
	    module == 0 && (channels & mask) == 0 && target0 == 0 && (!(mask & 0x02) || target1 == 0) ?
	    " (dark)" : " (NOT DARK)");
}
