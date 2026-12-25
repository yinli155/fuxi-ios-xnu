/*
 * The SoC's temperature sensors: sysctl kern.hakios.thermal_*, a line in the log, and a stop for a phone that is
 * getting too hot to be left alone. Only with boot-arg thermal=1.
 *
 * The reference SC7280 has two TSENS monitor blocks. SM8550 on Fuxi has three.
 * The blocks measure by themselves and keep the last reading of each sensor in
 * a status word that anyone may read: bits [11:0] the temperature in tenths of a degree, signed, and bit 21 set
 * when there is a reading. THIS DRIVER ONLY READS those words (one 32-bit load each); it writes nothing, it
 * takes no interrupt and it sets no threshold. Calibration is the firmware's: the blocks are calibrated from the
 * fuses by the secure side before the operating system runs (Linux's tsens does it too, from the QFPROM, for its
 * own use of the raw codes; the status words used here are already degrees).
 *
 * What a temperature is worth. A reading is believed when it has its valid bit and lies between -40 and 160
 * degrees; anything else is a sensor that is not connected, or not yet measured, and is left out of the maximum.
 * The sensor names and indices come from the two phones' own thermal zones.
 *
 * What it does with them.
 *   - every thermal_poll milliseconds (default 2000) it reads all sensors;
 *   - sysctl kern.hakios.thermal_max_mc (the hottest, in millidegrees), thermal_hottest (its name),
 *     thermal_sensors ("cpu-0-0=41.2 ... " in degrees), thermal_reads;
 *   - a line in the log (and the loader's log) every thermal_log seconds (default 60) and at once when the
 *     hottest sensor crosses a multiple of 5 degrees upwards from 60;
 *   - the stop: when the hottest valid sensor reads at least thermal_stop degrees three times in a row (default
 *     105; thermal_stop=0 turns the stop off), it says so and hands control back to the boot loader the way
 *     "xl stop" does (the GPU, Wi-Fi and audio DSP given back first). The vendor starts to slow the CPU at 108 to
 *     112 degrees; 105 is below that on purpose, because nothing here slows anything down: the stop is the whole
 *     protection, and it is for a phone left running unattended. It is a stop of the run, not a repair: a hot phone
 *     is hot for minutes after.
 *
 * Status (what has and has not been seen): RUN ON THE PHONE (POCO X5 Pro, 2026-10-27, four runs): the status-word layout
 * (from Linux's tsens-v2.c as remembered, the same as drivers/gpu/hakios.adreno.c reads for the GPU's two sensors) is right:
 * 27 of 27 sensors have a reading, 33.3 to 39.5 degrees on a phone at rest, the CPU cores a degree or two above the rest, the
 * values move between runs; kern.hakios.thermal_* are read from user space (userland/src/hello.c with hello_wait=). NOT yet
 * seen: the stop (thermal_stop) firing, a phone under load, a reading above 40 degrees. The sensors are the device tree's; whether
 * the phone's own tree is the reference one (devices/redwood/prebuilt/device-tree.dtb) was not compared sensor by sensor.
 * Enable in QEMU only with a TSENS register fixture.
 *
 * Boot-args:
 *   thermal=1          read the sensors
 *   thermal_poll=<ms>  how often (200 to 60000; 2000)
 *   thermal_log=<s>    a summary line this often (0: only on a rise; 60)
 *   thermal_stop=<C>   stop the run at this temperature (0: never; 105)
 *   thermal_tm0=<pa>, thermal_tm1=<pa>  the two blocks' readings, when this is not the reference phone
 *                      (0xc263000 and 0xc265000)
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "hakios_r954_k57_standby_power.h"
#include "hakios_r957_k63_subwatt.h"
static uint32_t thermal_k63_wakeups_en = 1u;
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
static uint32_t thermal_k57_wakeup_en = 1u;

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void loader_return(void);
extern void hakios_fuxi_touch_quiesce(void);
extern void hakios_var_save_on_return(void);
extern void hakios_adreno_stop(void);
extern void hakios_wifi_stop(void);
extern void hakios_adsp_stop(void);

SYSCTL_DECL(_kern_hakios);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[1152];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

#define TM_SIZE                 0x200
#define TM_STATUS(sensor)       (0xa0 + 4 * (sensor))           /* one word a sensor */
#define TM_VALID                (1u << 21)
#define TEMP_MIN_TENTHS         (-400)
#define TEMP_MAX_TENTHS         1600

#define MAX_BLOCKS              3
#define SENSORS_PER_BLOCK       16

/* The position in names[] is the hardware sensor index from tools/dt-thermal.py. */
static const struct tsens_block {
	uint32_t        base;
	const char *    names[SENSORS_PER_BLOCK];
} reference_blocks[] = {
	{ 0x0c263000, { "aoss-0", "cpu-0-0", "cpu-0-1", "cpu-0-2", "cpu-0-3",
	    "cpuss-0", "cpuss-1", "cpu-1-0", "cpu-1-1", "cpu-1-2", "cpu-1-3",
	    "cpu-1-4", "cpu-1-5", "cpu-1-6", "cpu-1-7" } },
	{ 0x0c265000, { "aoss-1", "gpuss-0", "gpuss-1", "nspss-0", "nspss-1",
	    "video", "ddr", "mdmss-0", "mdmss-1", "mdmss-2", "mdmss-3", "camera-0" } },
}, fuxi_blocks[] = {
	{ 0x0c271000, { "aoss-0", "cpuss-0", "cpuss-1", "cpuss-2", "cpuss-3",
	    "cpu-1-0", "cpu-1-1", "cpu-1-2", "cpu-1-3", "cpu-1-4", "cpu-1-5",
	    "cpu-1-6", "cpu-1-7", "cpu-1-8", "cpu-1-9", "cpu-1-10" } },
	{ 0x0c272000, { "aoss-1", "cpu-0-0", "cpu-0-1", "cpu-0-2", "nspss-0",
	    "nspss-1", "nspss-2", "nspss-3", "video", "ddr", "mdmss-0", "mdmss-1",
	    "mdmss-2", "mdmss-3", "camera-0", "camera-1" } },
	{ 0x0c273000, { "aoss-2", "gpuss-0", "gpuss-1", "gpuss-2", "gpuss-3",
	    "gpuss-4", "gpuss-5", "gpuss-6", "gpuss-7" } },
};

static const struct tsens_block *blocks;
static unsigned block_count, sensor_count;
static vm_offset_t tm_va[MAX_BLOCKS];
static uint32_t poll_ms = 2000, log_seconds = 60, stop_celsius = 105;
static uint64_t last_log, reads;
static int strikes, last_step;
static bool stopping;

static int thermal_max_mc = -273000;
static int thermal_gpu_mc = -273000;
static char thermal_hottest[16] = "";
static char thermal_list[MAX_BLOCKS * SENSORS_PER_BLOCK * 18 + 1];
static int thermal_reads_value;

SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_max_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_max_mc, 0,
    "the hottest valid temperature sensor of the SoC, in millidegrees (-273000: none read)");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_gpu_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_gpu_mc, 0,
    "the hottest valid GPU (gpuss-*) temperature sensor of the SoC, in millidegrees (-273000: none read)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_hottest, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_hottest, 0, "the name of that sensor");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_sensors, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_list, 0,
    "every sensor and its temperature in degrees: \"cpu-0-0=41.2 gpuss-0=38.0 ...\"");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_reads_value, 0, "how many times the sensors were read");

/* For other drivers (a GPU or modem that wants to back off): the hottest temperature, in millidegrees; -273000: not read. */
int
hakios_thermal_max_mc(void)
{
	return os_atomic_load(&thermal_max_mc, relaxed);
}

/* 独立导出 GPU 传感器温区 (gpuss-0..7) 最高温（毫摄氏度），避免单颗 CPU 热点连坐压低 Adreno 频率 */
int
hakios_thermal_gpu_mc(void)
{
	return os_atomic_load(&thermal_gpu_mc, relaxed);
}

static thread_call_t call;

static void
text_of(char *out, size_t size, int32_t tenth)
{
	int whole = tenth / 10, frac = tenth % 10;

	snprintf(out, size, "%s%d.%d", (tenth < 0 && whole == 0) ? "-" : "", whole, frac < 0 ? -frac : frac);
}

static void
look(void)
{
	int32_t hottest = INT32_MIN;
	int32_t gpu_hottest = INT32_MIN;
	const char *hottest_name = "";
	unsigned good = 0;
	char list[sizeof(thermal_list)], one[16];

	list[0] = 0;
	for (unsigned block = 0; block < block_count; block++) {
		for (unsigned sensor = 0; sensor < SENSORS_PER_BLOCK; sensor++) {
			const char *name = blocks[block].names[sensor];
			if (name == NULL) {
				continue;
			}
			uint32_t status = *(volatile uint32_t *)(tm_va[block] + TM_STATUS(sensor));
			int32_t value = (int32_t)(status << 20) >> 20;
			if (!(status & TM_VALID) || value < TEMP_MIN_TENTHS || value > TEMP_MAX_TENTHS) {
				continue;
			}
			good++;
			if (value > hottest) {
				hottest = value;
				hottest_name = name;
			}
			if (strncmp(name, "gpuss-", 6) == 0 && value > gpu_hottest) {
				gpu_hottest = value;
			}
			text_of(one, sizeof(one), value);
			strlcat(list, name, sizeof(list));
			strlcat(list, "=", sizeof(list));
			strlcat(list, one, sizeof(list));
			strlcat(list, " ", sizeof(list));
		}
	}
	reads++;
	thermal_reads_value = (int)reads;
	if (good == 0) {
		strikes = 0;
		return;
	}
	strlcpy(thermal_list, list, sizeof(thermal_list));
	strlcpy(thermal_hottest, hottest_name, sizeof(thermal_hottest));
	os_atomic_store(&thermal_max_mc, hottest * 100, relaxed);
	if (gpu_hottest != INT32_MIN) {
		os_atomic_store(&thermal_gpu_mc, gpu_hottest * 100, relaxed);
	}

	uint64_t now = mach_absolute_time(), seconds;
	int step = hottest >= 600 ? hottest / 50 : 0;           /* a step each 5 degrees from 60 */

	absolutetime_to_nanoseconds(now - last_log, &seconds);
	seconds /= NSEC_PER_SEC;
	if (step > last_step || last_log == 0 || (log_seconds != 0 && seconds >= log_seconds)) {
		text_of(one, sizeof(one), hottest);
		say("thermal: %u of %u sensors read; hottest %s at %s C; %s\n", good, sensor_count, hottest_name, one, thermal_list);
		last_log = now;
	}
	last_step = step;

	if (stop_celsius != 0 && hottest >= (int32_t)stop_celsius * 10) {
		strikes++;
	} else {
		strikes = 0;
	}
	if (strikes >= 3 && !stopping) {
		stopping = true;
		text_of(one, sizeof(one), hottest);
		say("\n--- thermal: %s reads %s C, at or above thermal_stop=%u three times in a row: back to the loader ---\n",
		    hottest_name, one, stop_celsius);
		hakios_var_save_on_return();
		hakios_fuxi_touch_quiesce();
		hakios_adreno_stop();
		hakios_wifi_stop();
		hakios_adsp_stop();
		loader_return();
	}
}

static void
tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	look();
	/* 常温 (<68°C) 保持 poll_ms (2000ms) 零增唤醒；>=68°C 动态切换 <=500ms 高温快采，彻底消灭 2 秒热盲区 87.6°C 尖峰 */
	bool k57_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
	uint32_t next_ms = hakios_k63_thermal_poll_ms(poll_ms, thermal_max_mc, thermal_k57_wakeup_en != 0u, thermal_k63_wakeups_en != 0u, k57_dark);
	clock_interval_to_deadline(next_ms, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}

__startup_func
static void
thermal_init(void)
{
	uint32_t enabled = 0, value;
	DTEntry arm_io;
	const void *type;
	unsigned int size;

	if (!PE_parse_boot_argn("thermal", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	bool fuxi = SecureDTLookupEntry(NULL, "/arm-io", &arm_io) == kSuccess &&
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) == kSuccess &&
	    size == sizeof("fuxi") && memcmp(type, "fuxi", size) == 0;
	blocks = fuxi ? fuxi_blocks : reference_blocks;
	block_count = fuxi ? sizeof(fuxi_blocks) / sizeof(*blocks) : sizeof(reference_blocks) / sizeof(*blocks);
	if (PE_parse_boot_argn("thermal_poll", &value, sizeof(value)) && value >= 200 && value <= 60000) {
		poll_ms = value;
	}
	if (PE_parse_boot_argn("thermal_log", &value, sizeof(value)) && value <= 86400) {
		log_seconds = value;
	}
	if (PE_parse_boot_argn("thermal_stop", &value, sizeof(value)) && value <= 160) {
		stop_celsius = value;
	}
	const char *const override[] = { "thermal_tm0", "thermal_tm1" };
	for (unsigned block = 0; block < block_count; block++) {
		uint32_t base = blocks[block].base;
		if (!fuxi) {
			(void)PE_parse_boot_argn(override[block], &base, sizeof(base));
		}
		tm_va[block] = ml_io_map(base, TM_SIZE);
		if (tm_va[block] == 0) {
			say("thermal: could not map the sensors' block at %#x; off\n", base);
			return;
		}
		say("thermal: monitor %u at %#x\n", block, base);
		for (unsigned sensor = 0; sensor < SENSORS_PER_BLOCK; sensor++) {
			sensor_count += blocks[block].names[sensor] != NULL;
		}
	}
	say("thermal: %u sensors in %u blocks, every %u ms; stop at %u C%s\n", sensor_count, block_count, poll_ms,
	    stop_celsius, stop_celsius ? "" : " (off)");
	(void)PE_parse_boot_argn("fuxi_standby_wakeups", &thermal_k57_wakeup_en, sizeof(thermal_k57_wakeup_en));
	(void)PE_parse_boot_argn("fuxi_k63_wakeups", &thermal_k63_wakeups_en, sizeof(thermal_k63_wakeups_en));
	say("thermal: r954-k57-standby wakeups=%u (dark_cool_ms=%u)\n",
	    thermal_k57_wakeup_en, (unsigned)HAKIOS_K57_THERMAL_DARK_MS);
	call = thread_call_allocate(tick, NULL);
	tick(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, thermal_init);
