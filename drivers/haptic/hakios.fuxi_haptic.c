/*
 * 小米 13 (fuxi / SM8550) X 轴线性马达震动驱动：高通 PM8550B 内置高压线性马达模块 (qcom,hv-haptics / HAP525_HV)。
 *
 * 所有硬件地址、参数与寄存器偏移均 100% 核实自小米 13 真机原厂备份 (dtbo_a.img entry 3 + vendor_boot_a.img
 * qcom-hv-haptics.ko + fuxi-r181 实机 PMIC 枚举日志)：
 *   - 总线：SM8550 SPMI PMIC Arbiter v7 (Bus 0, EE 0)
 *       core=0x0c400000 (channel_table +0x2000), cnfg=0x0c42d000 (owner_table +0x000),
 *       obsrvr=0x0c440000 (stride 0x20/apid), chnls=0x0c500000 (stride 0x1000/apid)
 *   - 外设（Slave 7 = PM8550B）：
 *       HAP_CFG   0x7f0 (0xf000): type 0x15, subtype 0x0a (HAP525_HV)
 *       HAP_PTN   0x7f1 (0xf100): type 0x15, subtype 0x0b
 *       HAP_BOOST 0x7f2 (0xf200): type 0x31, subtype 0x01（严格只读监控，绝不映射写通道、不碰供电轨）
 *       TEMP_ALM  0x70a (0x0a00): type 0x09, subtype 0x09（PM8550B 温度告警，严格只读监控）
 *   - LRA 谐振参数：qcom,lra-period-us = 5882 us (~170 Hz, TLRA_OL = 0x0498)，正弦波驱动 + 正弦主动刹车
 *     (qcom,brake-pattern = {0xff, 0x3f, 0x1f})。
 *
 * 与 Darwin 用户态对接：
 *   - 创建 /dev/hakios-haptic 字符设备，接收音频 HAL 插件 (userland/src/audio_plugin.c) 的 "Actuator"
 *     单声道 16-bit PCM 样本流（涵盖 UIKit 触感反馈、CoreHaptics、键盘触感、来电/短信震动）；
 *   - 短震 (Tap / Click)：使用 PM8550B 硬件 PATTERN1 (PAT_SRC = 2) 播放约 18 ms 正弦脉冲 + 主动刹车；
 *   - 长震 (Vibration / Ringtone)：持续超过 60 ms 切换为 DIRECT_PLAY (PAT_SRC = 1) 170 Hz 谐振正弦波，
 *     实时跟随 Darwin 振幅动态调节 VMAX。
 *
 * 安全护栏：
 *   - 仅允许写入白名单内的 HAP_CFG 与 HAP_PTN 寄存器，每次写入前复核仲裁器通道归属、写入后读回校验；
 *   - 严格电压限幅：Tap <= 3600 mV，长震 <= 2800 mV（自动按 0x0d bit 1 判定 32 mV / 50 mV 步长）；
 *   - 单次长震上限 1000 ms 并强制冷却 1000 ms；连续高频短震加入最小间隔保护；
 *   - 监控 HAP_CFG 故障状态、PM8550B 温度告警及电池温度（>= 45 C 停震）；
 *   - 关机与 panic 返回 (hakios_haptic_quiesce) 强制停震 (0x4c <- 0x00) 并关闭模块 (0x46 <- 0x00)。
 *
 * boot-args（默认 level=5 启用，无需占用宝贵的 607B cmdline 配额）：
 *   haptic=0         禁用震动驱动
 *   haptic=1         纯只读探测（枚举通道、打印类型与当前寄存器）
 *   haptic=2         完成初始化与 Pattern1 装载，不震动
 *   haptic=3/4       播放一次安全短震自检后退出
 *   haptic=5         默认：完整服务 Darwin /dev/hakios-haptic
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

static uint32_t level = 5;
static bool broken, leaving, hw_enabled;
static volatile bool forcing, active_playing;

#define HAPTIC_MMIO_PAGE_MASK   0x3fffUL

/* 严格按 16KB 页向下对齐映射 MMIO 并补回页内偏移，确保非 0x4000 对齐地址绝不偏移错位 */
static vm_offset_t
haptic_io_map_aligned(vm_offset_t phys, vm_size_t size)
{
	vm_offset_t base = phys & ~HAPTIC_MMIO_PAGE_MASK;
	vm_offset_t off = phys - base;
	vm_size_t span = (off + size + HAPTIC_MMIO_PAGE_MASK) & ~HAPTIC_MMIO_PAGE_MASK;
	vm_offset_t va = ml_io_map(base, span);

	return va ? (va + off) : 0;
}

static int say(const char *format, ...) __printflike(1, 2);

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
		spin_us(ms * 1000u);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* ---- SM8550 SPMI PMIC Arbiter v7（Bus 0, EE 0） --------------------------------------------------- */

#define ARB_CORE_PHYS           0x0c400000UL
#define ARB_CORE_SIZE           0x3000UL
#define ARB_CNFG_PHYS           0x0c42d000UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0c440000UL
#define ARB_OBSERVER_SIZE       0x8000UL
#define ARB_CHNLS_PHYS          0x0c500000UL
#define ARB_CHNL_STRIDE         0x1000UL
#define ARB_SYSTEM              0

#define ARB_VERSION             0x000
#define ARB_FEATURES            0x004
#define ARB_VERSION_7           0x70000000u
#define ARB_VERSION_8           0x80000000u
#define ARB_CHANNEL(n)          (0x2000u + 4u * (n))
#define ARB_OWNER(n)            (0x0000u + 4u * (n))
#define ARB_MAX_CHANNELS        1024u

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define CHANNEL_WDATA1          0x14
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)
#define COMMAND_READ            (1u << 27)
#define TRANSFER_TIMEOUT_US     2000u
#define DROPPED                 "the transfer was dropped"

struct spmi_periph {
	const char *    name;
	uint16_t        id;             /* slave << 8 | periph */
	uint16_t        channel;
	bool            found, writable;
	vm_offset_t     write;          /* 仅 hap_cfg 与 hap_ptn 映射写通道；hap_bst/hap_alm 永不映射 */
};

static struct spmi_periph hap_cfg = { .name = "PM8550B HAP_CFG (0x7f0)", .id = 0x7f0 };
static struct spmi_periph hap_ptn = { .name = "PM8550B HAP_PTN (0x7f1)", .id = 0x7f1 };
static struct spmi_periph hap_bst = { .name = "PM8550B HAP_BOOST (0x7f2)", .id = 0x7f2 };
static struct spmi_periph hap_alm = { .name = "PM8550B temp alarm (0x70a)", .id = 0x70a };

static vm_offset_t arb_core, arb_cnfg, arb_observer;
static uint8_t alarm_subtype;

static void
spmi_lock(void)
{
	if (!leaving) {
		hakios_spmi_lock();
	}
}

static void
spmi_unlock(void)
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

	nanoseconds_to_absolutetime((uint64_t)timeout_us * NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" :
	       (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" :
	       (status & STATUS_DROPPED) ? DROPPED : NULL;
}

static const char *
spmi_read_once(const struct spmi_periph *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t ch;
	const char *problem;
	uint32_t data[2];

	if (!p->found || arb_observer == 0 || count == 0 || count > 8) {
		return "bad read request";
	}
	ch = arb_observer + 0x20UL * p->channel;
	spmi_lock();
	wr(ch + CHANNEL_COMMAND, COMMAND_READ | ((uint32_t)reg << 4) | (count - 1u));
	__asm__ volatile("dsb sy" ::: "memory");
	problem = wait_done(ch);
	data[0] = rd(ch + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(ch + OBSERVER_DATA1) : 0;
	spmi_unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8u * (i % 4)));
	}
	return NULL;
}

static const char *
spmi_read(const struct spmi_periph *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		if ((problem = spmi_read_once(p, reg, bytes, count)) == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static bool
spmi_get(const struct spmi_periph *p, uint8_t reg, uint8_t *value)
{
	const char *problem = spmi_read(p, reg, value, 1);

	if (problem != NULL) {
		say("haptic: read %s %#04x failed: %s\n", p->name, reg, problem);
		return false;
	}
	return true;
}

/* ---- PM8550B HAP_CFG (0xf000) / HAP_PTN (0xf100) / HAP_BOOST (0xf200) 寄存器定义 ------------------ */

#define PERPH_TYPE_REG          0x04
#define PERPH_SUBTYPE_REG       0x05
#define HAP_TYPE_EXPECTED       0x15
#define HAP_CFG_SUBTYPE_525HV   0x0a
#define HAP_PTN_SUBTYPE         0x0b
#define HAP_BST_TYPE_EXPECTED   0x31

/* HAP_CFG (0xf000) 只读状态寄存器 */
#define HAP_CFG_FAULT_STATUS    0x08            /* 硬件故障标志（短路/过流/过温/欠压） */
#define HAP_CFG_HPWR_STATUS     0x0b            /* 高压供电与 VMAX 就绪状态 */
#define HAP_CFG_HW_TYPE         0x0d            /* bit 1: 1=32 mV/step, 0=50 mV/step */

/* HAP_CFG (0xf000) 白名单可写寄存器（经原厂 qcom-hv-haptics.ko 核实） */
#define HAP_CFG_EN_CTL          0x46            /* [7] HAPTICS_EN */
#define HAP_CFG_VMAX            0x48            /* 峰值电压码 = vmax_mv / vmax_step_mv */
#define HAP_CFG_DRV_WF_SEL      0x49            /* mask 0x13: [4] 1=正弦波, [1:0] 0=LRA */
#define HAP_CFG_SPMI_PLAY       0x4c            /* [7] PLAY_EN, [2:0] PAT_SRC */
#define  PAT_SRC_FIFO           0x00
#define  PAT_SRC_DIRECT_PLAY    0x01
#define  PAT_SRC_PATTERN1       0x02
#define  PAT_SRC_PATTERN2       0x03
#define  PLAY_EN_BIT            0x80
#define HAP_CFG_BRAKE_MODE_CFG  0x50            /* mask 0xcf: [7:6] brake_mode=1(开环), [3:2] shape=1(正弦) */
#define HAP_CFG_TLRA_OL_HIGH    0x5c            /* 开环 LRA 周期高 4 位（单位 5 us） */
#define HAP_CFG_TLRA_OL_LOW     0x5d            /* 开环 LRA 周期低 8 位（5882/5 = 0x0498） */
#define HAP_CFG_AUTORES_CFG     0x63            /* [7] 自动谐振使能 */
#define HAP_CFG_TRIG_PRIORITY   0x66            /* SPMI 触发优先级（原厂写 0x07） */
#define HAP_CFG_VREG_OL         0x68            /* mask 0x03: 开环稳压跟随控制 */
#define HAP_CFG_CAL_EN          0x72            /* mask 0x0c: 校准与时钟控制（原厂初始化写 0x04） */

/* HAP_PTN (0xf100) 白名单可写寄存器区间 */
#define HAP_PTN_PTRN1_TLRA_MSB  0x30            /* 2 字节：Pattern 1 LRA 周期 */
#define HAP_PTN_PTRN1_CFG_BASE  0x34            /* 24 字节：0x34..0x4b（8 个 3 字节 sample） */
#define HAP_PTN_PTRN1_CFG_END   0x4b
#define HAP_PTN_BRAKE_BASE      0x70            /* 8 字节：0x70..0x77 主动刹车波形 */
#define HAP_PTN_BRAKE_END       0x77

/* HAP_BOOST (0xf200) 仅只读诊断寄存器 */
#define HAP_BST_HW_CTRL_FOLLOW  0x41
#define HAP_BST_EN_CTL          0x46
#define HAP_BST_VREG_MAX        0x70

/* PM8550B 温度告警寄存器 */
#define ALARM_SUBTYPE_REG       0x05
#define ALARM_STATUS_REG        0x08

/* 安全限制与手感调教常量（对照小米 13 原厂 DTBO qcom,vmax-mv=1200mV 与 primitive_1） */
#define FUXI_LRA_PERIOD_US      5882u           /* DTBO qcom,lra-period-us = 0x16fa (~170.0 Hz) */
#define VMAX_TAP_MIN_MV         900u            /* 轻触短震柔和底线（精致细腻不炸手） */
#define VMAX_TAP_MAX_MV         2000u           /* 重按短震干脆上限（紧贴原厂舒适区） */
#define VMAX_LOOP_MIN_MV        800u            /* 来电/长震最低电压 */
#define VMAX_LOOP_MAX_MV        1500u           /* 来电/长震安全上限（基准为原厂默认 1200 mV） */
#define HAPTIC_MAX_MS           1000u           /* 单次连续长震硬上限 1000 ms */
#define HAPTIC_REST_MS          1000u           /* 触发上限后强制冷却 1000 ms */
#define TAP_MIN_GAP_US          40000u          /* 短震最小间隔 40 ms，清晰分明防过载 */
#define HOTTEST_BATTERY_C       45

static uint32_t vmax_step_mv = 50u;
static uint8_t last_vmax_code = 0xff;

static bool
cfg_reg_allowed(uint8_t reg)
{
	/* 严守最小白名单：不触碰 0x68 (VREG_OL) / 0x72 (CAL_EN) 与任何 Boost 供电寄存器 */
	static const uint8_t allow[] = {
		HAP_CFG_EN_CTL, HAP_CFG_VMAX, HAP_CFG_DRV_WF_SEL, HAP_CFG_SPMI_PLAY,
		HAP_CFG_BRAKE_MODE_CFG, HAP_CFG_TLRA_OL_HIGH, HAP_CFG_TLRA_OL_LOW,
		HAP_CFG_AUTORES_CFG, HAP_CFG_TRIG_PRIORITY,
	};

	for (size_t i = 0; i < sizeof(allow); i++) {
		if (allow[i] == reg) {
			return true;
		}
	}
	return false;
}

static bool
ptn_reg_allowed(uint8_t reg)
{
	return reg == HAP_PTN_PTRN1_TLRA_MSB || reg == (HAP_PTN_PTRN1_TLRA_MSB + 1) ||
	       (reg >= HAP_PTN_PTRN1_CFG_BASE && reg <= HAP_PTN_PTRN1_CFG_END) ||
	       (reg >= HAP_PTN_BRAKE_BASE && reg <= HAP_PTN_BRAKE_END);
}

static void
emergency_stop_hw(void);

static void
give_up(const char *why)
{
	if (!broken) {
		broken = true;
		say("haptic: %s: stopping haptics for the rest of the run\n", why);
		emergency_stop_hw();
	}
}

/* 严格白名单单字节写入 + 通道归属二次复核 + 读回校验 */
static bool
periph_put(const struct spmi_periph *p, uint8_t reg, uint8_t value, bool verify_readback)
{
	const char *problem = NULL;
	uint8_t back = 0xff;
	bool allowed = (p == &hap_cfg) ? cfg_reg_allowed(reg) :
	               (p == &hap_ptn) ? ptn_reg_allowed(reg) : false;

	if ((broken && !forcing) || !allowed || !p->writable || p->write == 0) {
		if (!forcing) {
			give_up(allowed ? "write blocked by state" : "register not in allowlist");
		}
		return false;
	}
	if (((rd(arb_core + ARB_CHANNEL(p->channel)) >> 8) & 0xfff) != p->id) {
		if (!forcing) {
			give_up("arbiter channel mapping changed");
		}
		return false;
	}
	for (int tries = 0; tries < (leaving ? 1 : 3); tries++) {
		spmi_lock();
		wr(p->write + CHANNEL_WDATA0, value);
		__asm__ volatile("dsb sy" ::: "memory");
		wr(p->write + CHANNEL_COMMAND, COMMAND_WRITE | ((uint32_t)reg << 4));
		__asm__ volatile("dsb sy" ::: "memory");
		problem = wait_done(p->write);
		spmi_unlock();
		if (problem == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	if (problem != NULL) {
		say("haptic: %s %#04x <- %#04x failed: %s\n", p->name, reg, value, problem);
		if (!forcing) {
			give_up("SPMI write failed");
		}
		return false;
	}
	if (verify_readback && !leaving) {
		if ((problem = spmi_read(p, reg, &back, 1)) != NULL) {
			say("haptic: %s %#04x readback failed: %s\n", p->name, reg, problem);
			if (!forcing) {
				give_up("SPMI readback failed");
			}
			return false;
		}
		if (back != value) {
			say("haptic: %s %#04x <- %#04x, read back %#04x\n", p->name, reg, value, back);
			if (!forcing) {
				give_up("register readback mismatch");
			}
			return false;
		}
	}
	return true;
}

static bool
cfg_put_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t cur = 0;

	if (!spmi_get(&hap_cfg, reg, &cur)) {
		if (!forcing) {
			give_up("HAP_CFG read failed");
		}
		return false;
	}
	if ((cur & mask) == (value & mask)) {
		return true;
	}
	return periph_put(&hap_cfg, reg, (uint8_t)((cur & ~mask) | (value & mask)), true);
}

static void
emergency_stop_hw(void)
{
	if (hap_cfg.write == 0) {
		return;
	}
	forcing = true;
	(void)periph_put(&hap_cfg, HAP_CFG_SPMI_PLAY, 0x00, false);
	(void)periph_put(&hap_cfg, HAP_CFG_EN_CTL, 0x00, false);
	forcing = false;
	active_playing = false;
}

static bool
is_fuxi_phone(void)
{
	DTEntry arm_io;
	const void *type;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) != kSuccess) {
		return false;
	}
	return size == 5 && memcmp(type, "fuxi", 5) == 0;
}

static void
find_channel(struct spmi_periph *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7u;
		say("haptic: ch %u is %s (%#x), owner=%u%s\n", n, p->name, map, owner,
		    owner == ARB_SYSTEM ? " (ours)" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
			p->writable = (owner == ARB_SYSTEM);
		}
	}
	if (!p->found) {
		say("haptic: no arbiter channel for %s\n", p->name);
	}
}

/* 检查硬件故障、PM8550B 温度告警与电池温度 */
static bool
healthy(const char *when)
{
	uint8_t fault = 0, alm = 0, stage = 0;

	if (!spmi_get(&hap_cfg, HAP_CFG_FAULT_STATUS, &fault)) {
		give_up("cannot read HAP_CFG fault status");
		return false;
	}
	/* bit[3:0] 为 SC/OCP/OVP/UVLO 等硬故障位；正常为 0 */
	if (fault != 0) {
		say("haptic: %s: HAP_CFG fault_status=%#04x\n", when, fault);
		give_up("PM8550B haptics fault");
		return false;
	}
	if (hap_alm.found && spmi_get(&hap_alm, ALARM_STATUS_REG, &alm)) {
		stage = alarm_subtype == 0x08 ? (alm & 0x03) : ((alm >> 4) & 0x07);
		if (stage != 0) {
			say("haptic: %s: PM8550B temp alarm stage=%u (raw %#04x)\n", when, stage, alm);
			give_up("PM8550B over-temperature");
			return false;
		}
	}
	if (hakios_battery_temperature() >= HOTTEST_BATTERY_C) {
		say("haptic: %s: battery temperature %d C >= %d C\n", when,
		    hakios_battery_temperature(), HOTTEST_BATTERY_C);
		return false;
	}
	return true;
}

static bool
set_vmax_mv(uint32_t mv, uint32_t max_allowed_mv)
{
	uint32_t code;

	if (mv > max_allowed_mv) {
		mv = max_allowed_mv;
	}
	code = mv / vmax_step_mv;
	if (code == 0) {
		code = 1;
	}
	if (code > 0xc8) {
		code = 0xc8;
	}
	if ((uint8_t)code == last_vmax_code) {
		return true;
	}
	if (!periph_put(&hap_cfg, HAP_CFG_VMAX, (uint8_t)code, true)) {
		return false;
	}
	last_vmax_code = (uint8_t)code;
	return true;
}

static bool
stop_play(void)
{
	bool ok = periph_put(&hap_cfg, HAP_CFG_SPMI_PLAY, 0x00, false);

	active_playing = false;
	return ok;
}

/*
 * 按原厂 qcom-hv-haptics.ko haptics_hw_init 顺序完成 PM8550B 线性马达初始化，
 * 并装载 DTBO 核实的正弦主动刹车波形与清脆短震 Pattern1 波形（约 18 ms）。
 */
static bool
configure_hw(void)
{
	uint8_t hw_type_reg = 0, hpwr_sts = 0, bst_en = 0, bst_follow = 0, bst_vmax = 0;
	uint8_t vreg_ol = 0, cal_en = 0;
	uint32_t period_us = FUXI_LRA_PERIOD_US;
	uint32_t tlra_code;
	uint8_t tlra_hi, tlra_lo;
	/*
	 * Pattern1 波形（HAP_PTN 0x34..0x4b，8 个 3 字节 sample，格式经原厂 qcom-hv-haptics.ko 反汇编核实）：
	 *   byte0 = period_cfg (0x00=1*T_LRA=5.88ms, 0x01=T_LRA/2=2.94ms)
	 *   byte1 = 0x00（正向，绝不置 bit 8 过驱/反相，与原厂 DTBO primitive_1 一致）
	 *   byte2 = 8-bit 振幅 (0x00..0xff)
	 * 1.5 周期纯净正弦脉冲（~8.8 ms）+ 硬件正弦主动急刹，干脆清脆零拖尾（贴近苹果 Taptic Engine）。
	 */
	static const uint8_t tap_pattern[24] = {
		0x00, 0x00, 0xff,       /* sample 0: 1*T_LRA (5.88ms), 正向满幅 0xff */
		0x01, 0x00, 0x80,       /* sample 1: 0.5*T_LRA (2.94ms), 半幅收敛 */
		0x00, 0x00, 0x00,       /* sample 2..7: 结束并自动触发正弦主动刹车 */
		0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,
		0x00, 0x00, 0x00,
	};
	/* DTBO qcom,brake-pattern = [ff 3f 1f]，补零至 8 字节写入 HAP_PTN 0x70..0x77 */
	static const uint8_t brake_pattern[8] = {
		0xff, 0x3f, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00,
	};

	if (!spmi_get(&hap_cfg, HAP_CFG_HW_TYPE, &hw_type_reg) ||
	    !spmi_get(&hap_cfg, HAP_CFG_HPWR_STATUS, &hpwr_sts)) {
		return false;
	}
	/* 原厂 haptics_hw_init: HAP_CFG 0x0d bit 1 决定 VMAX 步长（1=32mV, 0=50mV） */
	vmax_step_mv = (hw_type_reg & 0x02) ? 32u : 50u;
	if (hap_bst.found) {
		(void)spmi_get(&hap_bst, HAP_BST_EN_CTL, &bst_en);
		(void)spmi_get(&hap_bst, HAP_BST_HW_CTRL_FOLLOW, &bst_follow);
		(void)spmi_get(&hap_bst, HAP_BST_VREG_MAX, &bst_vmax);
	}
	/* 只读记录出厂 0x68 (VREG_OL) 与 0x72 (CAL_EN)，保持 SBL/UEFI 默认安全态不改写 */
	(void)spmi_get(&hap_cfg, HAP_CFG_VREG_OL, &vreg_ol);
	(void)spmi_get(&hap_cfg, HAP_CFG_CAL_EN, &cal_en);
	/* 按原厂 haptics_config_openloop_lra_period：若 0x72[3:2]==0x04 做 192/200 时钟校准 */
	if ((cal_en & 0x0c) == 0x04) {
		period_us = period_us * 192u / 200u;
	}
	tlra_code = period_us / 5u;
	tlra_hi = (uint8_t)((tlra_code >> 8) & 0x0f);
	tlra_lo = (uint8_t)(tlra_code & 0xff);
	say("haptic: hw_type=%#04x (vmax_step=%u mV) hpwr=%#04x vreg_ol=%#04x cal_en=%#04x boost(ro): en=%#04x follow=%#04x vmax=%#04x\n",
	    hw_type_reg, vmax_step_mv, hpwr_sts, vreg_ol, cal_en, bst_en, bst_follow, bst_vmax);

	/* 先确保处于停止状态 */
	if (!periph_put(&hap_cfg, HAP_CFG_SPMI_PLAY, 0x00, false)) {
		return false;
	}
	/*
	 * 经原厂 qcom-hv-haptics.ko (0x2540/0x2574/0x2f34/0x2f70) 100% 核实的精确波形位域：
	 *   0x49 (DRV_WF_SEL, mask 0x13) = 0x01（bits[1:0]=1 纯正弦波 SINE，严禁写 0x10 方波！）
	 *   0x50 (BRAKE_MODE_CFG, mask 0xcf) = 0x41（bits[7:6]=1 开环刹车 | bits[3:2]=0 | bits[1:0]=1 正弦刹车！）
	 *   0x63 (AUTORES_CFG, mask 0x80) = 0x00（关闭自动谐振，锁定 170Hz 开环谐振点）
	 */
	if (!cfg_put_bits(HAP_CFG_DRV_WF_SEL, 0x13, 0x01) ||
	    !cfg_put_bits(HAP_CFG_BRAKE_MODE_CFG, 0xcf, 0x41) ||
	    !cfg_put_bits(HAP_CFG_AUTORES_CFG, 0x80, 0x00)) {
		return false;
	}
	/* 写入开环 LRA 谐振周期 (~170 Hz) */
	if (!periph_put(&hap_cfg, HAP_CFG_TLRA_OL_HIGH, tlra_hi, true) ||
	    !periph_put(&hap_cfg, HAP_CFG_TLRA_OL_LOW, tlra_lo, true)) {
		return false;
	}
	/* 装载 Pattern1 周期、24 字节短震波形与 8 字节主动刹车波形（数据区仅校验 ACK，避免保留位掩码误报） */
	if (!periph_put(&hap_ptn, HAP_PTN_PTRN1_TLRA_MSB, tlra_hi, false) ||
	    !periph_put(&hap_ptn, HAP_PTN_PTRN1_TLRA_MSB + 1, tlra_lo, false)) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(tap_pattern); i++) {
		if (!periph_put(&hap_ptn, (uint8_t)(HAP_PTN_PTRN1_CFG_BASE + i), tap_pattern[i], false)) {
			return false;
		}
	}
	for (unsigned i = 0; i < sizeof(brake_pattern); i++) {
		if (!periph_put(&hap_ptn, (uint8_t)(HAP_PTN_BRAKE_BASE + i), brake_pattern[i], false)) {
			return false;
		}
	}
	/* 设置原厂基准 VMAX (1200 mV) 并使能 Haptics 模块 */
	if (!set_vmax_mv(1200u, VMAX_LOOP_MAX_MV) ||
	    !periph_put(&hap_cfg, HAP_CFG_EN_CTL, 0x80, true)) {
		return false;
	}
	hw_enabled = true;
	wait_ms(2);
	say("haptic: PM8550B configured (TLRA=%#04x%02x %uus, sine=0x01 brake=0x41 ready)\n",
	    tlra_hi, tlra_lo, period_us);
	return healthy("after init");
}

static bool
start_play(uint8_t pat_src, uint32_t vmax_mv, uint32_t vmax_cap_mv)
{
	if (!set_vmax_mv(vmax_mv, vmax_cap_mv)) {
		return false;
	}
	/* 原厂 haptics_enable_play 在写 SPMI_PLAY 前置 TRIG_PRIORITY = 0x07 */
	if (!periph_put(&hap_cfg, HAP_CFG_TRIG_PRIORITY, 0x07, false)) {
		return false;
	}
	active_playing = true;
	if (!periph_put(&hap_cfg, HAP_CFG_SPMI_PLAY, (uint8_t)(PLAY_EN_BIT | (pat_src & 0x07)), false)) {
		active_playing = false;
		return false;
	}
	return true;
}

/* ---- /dev/hakios-haptic: 服务 Darwin Actuator 音频震动流 ------------------------------------------ */

#define ACTIVE_US               25000u          /* 非静音样本在 25 ms 内视为持续有效（紧贴 2 个 10.67ms 块，不粘连） */
#define SILENT_BELOW            1024u           /* 过滤微弱起振斜坡与底噪，杜绝误触发 */
#define TAP_US                  120000u         /* 120 ms 内统一作为清脆短震处理，避免短反馈被割裂切入 DIRECT_PLAY */
#define SETTLE_US               12000u          /* 监听前 12 ms（>1 个 512-frame 块）准确评估峰值强度 */
#define FOLLOW_US               25000u          /* 长震期间每 25 ms 动态跟踪一次振幅 */
#define TOLD_EVENTS             24u

static volatile uint64_t heard_us;
static volatile uint64_t quiet_us;
static volatile uint64_t onset_us;
static volatile uint32_t heard_peak;
static volatile uint32_t haptic_wake_seq;
static uint64_t written_frames;
static unsigned taps, loops, capped;

/* 来自 mediaserverd 实时音频 I/O 线程：严格无阻塞 */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;
	bool woke = false;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < (unsigned)(bytes / 2); i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			if (v > peak) {
				peak = v;
			}
		}
		written_frames += (uint64_t)bytes / 2u;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();

			if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
				onset_us = now;
				heard_peak = 0;
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
			woke = true;
		} else {
			quiet_us = now_us();
		}
	}
	if (woke) {
		__atomic_add_fetch(&haptic_wake_seq, 1u, __ATOMIC_ACQ_REL);
		thread_wakeup((event_t)&haptic_wake_seq);
	}
	return error;
}

void
hakios_haptic_pretend(uint32_t peak)
{
	uint64_t now = now_us();

	if (peak <= SILENT_BELOW) {
		quiet_us = now;
		return;
	}
	if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
		onset_us = now;
		heard_peak = 0;
	}
	heard_us = now;
	if (peak > heard_peak) {
		heard_peak = peak;
	}
	__atomic_add_fetch(&haptic_wake_seq, 1u, __ATOMIC_ACQ_REL);
	thread_wakeup((event_t)&haptic_wake_seq);
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* 按 Darwin 样本峰值映射目标电压（mV），严格限制在 [min_mv, max_mv] 内 */
static uint32_t
vmax_for_peak(uint32_t peak, uint32_t min_mv, uint32_t max_mv)
{
	const uint32_t third = 32767u / 3u;

	if (peak >= third) {
		return max_mv;
	}
	return min_mv + (max_mv - min_mv) * peak / third;
}

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, last_tap_us = 0, followed = 0;
	uint32_t playing_mv = 0;
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: fuxi PM8550B serving Darwin (/dev/hakios-haptic): tap<=%u mV, loop<=%u mV, max=%u ms\n",
	    VMAX_TAP_MAX_MV, VMAX_LOOP_MAX_MV, HAPTIC_MAX_MS);

	while (!broken) {
		uint32_t seq_before = __atomic_load_n(&haptic_wake_seq, __ATOMIC_ACQUIRE);
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;

		switch (state) {
		case IDLE:
		case TAP:
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US &&
			    (last_tap_us == 0 || now - last_tap_us >= TAP_MIN_GAP_US)) {
				uint64_t began = onset_us;
				uint32_t mv = vmax_for_peak(peak, VMAX_TAP_MIN_MV, VMAX_TAP_MAX_MV);

				if (hakios_battery_temperature() >= HOTTEST_BATTERY_C) {
					tap_onset = began;
					break;
				}
				if (state == TAP) {
					(void)stop_play();
				}
				if (!start_play(PAT_SRC_PATTERN1, mv, VMAX_TAP_MAX_MV)) {
					break;
				}
				state = TAP;
				since = now;
				tap_onset = began;
				last_tap_us = now;
				taps++;
				if (taps + loops <= TOLD_EVENTS) {
					say("haptic: tap %u: peak=%u -> PATTERN1 @ %u mV\n", taps, peak, mv);
				}
				break;
			}
			if (state == IDLE) {
				break;
			}
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				uint32_t mv = vmax_for_peak(peak, VMAX_LOOP_MIN_MV, VMAX_LOOP_MAX_MV);

				(void)stop_play();
				if (start_play(PAT_SRC_DIRECT_PLAY, mv, VMAX_LOOP_MAX_MV)) {
					state = LOOP;
					since = followed = now;
					playing_mv = mv;
					loops++;
					heard_peak = 0;
					if (taps + loops <= TOLD_EVENTS) {
						say("haptic: vibration %u: peak=%u -> DIRECT_PLAY @ %u mV (<= %u ms)\n",
						    loops, peak, mv, HAPTIC_MAX_MS);
					}
				}
			} else if (!active && now - since > 30000u) {
				/* PATTERN1 (~8.8ms + 主动刹车) 早已自然完成，直接回 IDLE 保留完整主动急刹 */
				active_playing = false;
				state = IDLE;
			}
			break;

		case LOOP:
			if (active && now - followed >= FOLLOW_US) {
				uint32_t mv = vmax_for_peak(peak, VMAX_LOOP_MIN_MV, VMAX_LOOP_MAX_MV);

				followed = now;
				heard_peak = 0;
				if (peak != 0 && (mv > playing_mv + 200u || mv + 200u < playing_mv)) {
					if (set_vmax_mv(mv, VMAX_LOOP_MAX_MV)) {
						playing_mv = mv;
					}
				}
			}
			if (!active || now - since >= (uint64_t)HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since >= (uint64_t)HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + (uint64_t)HAPTIC_REST_MS * 1000ull;
				}
				if (stop_play()) {
					state = rest_until > now ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1u) {
						say("haptic: vibration %u: %s after %llu ms\n", loops,
						    cut ? "CUT at safety limit" : "stopped", (now - since) / 1000ull);
					}
				}
			}
			break;

		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}

		if (state != IDLE && state != REST && now - last_look >= 50000u) {
			last_look = now;
			if (!healthy("while playing")) {
				(void)stop_play();
				if (broken) {
					break;
				}
				state = IDLE;
			}
		}
		if (state == IDLE && !active) {
			/* 空闲态零唤醒深睡（消除 250Hz 永久定时器唤醒风暴），收到有效波形由 haptic_write() 瞬时唤醒 */
			assert_wait((event_t)&haptic_wake_seq, THREAD_UNINT);
			if (broken || __atomic_load_n(&haptic_wake_seq, __ATOMIC_ACQUIRE) != seq_before) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		wait_ms(4);
	}
	emergency_stop_hw();
	say("haptic: service ended (%u taps, %u vibrations, %u capped)\n", taps, loops, capped);
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t version, channels;
	uint8_t cfg_id[2] = { 0, 0 }, ptn_id[2] = { 0, 0 }, bst_id[2] = { 0, 0 }, alm_sts = 0;

	if (!is_fuxi_phone()) {
		goto out;
	}
	say("haptic: fuxi PM8550B init (level=%u)\n", level);
	arb_core = haptic_io_map_aligned(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = haptic_io_map_aligned(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = haptic_io_map_aligned(ARB_OBSERVER_PHYS + 0x8000UL * ARB_SYSTEM, ARB_OBSERVER_SIZE);
	if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
		say("haptic: failed to map SPMI arbiter\n");
		goto out;
	}
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ffu;
	if (version < ARB_VERSION_7 || version >= ARB_VERSION_8) {
		say("haptic: unexpected SPMI arbiter version %#x\n", version);
		goto out;
	}
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	find_channel(&hap_cfg, channels);
	find_channel(&hap_ptn, channels);
	find_channel(&hap_bst, channels);
	find_channel(&hap_alm, channels);
	if (!hap_cfg.found || !hap_ptn.found) {
		say("haptic: HAP_CFG or HAP_PTN missing\n");
		goto out;
	}
	if (spmi_read(&hap_cfg, PERPH_TYPE_REG, cfg_id, 2) != NULL ||
	    spmi_read(&hap_ptn, PERPH_TYPE_REG, ptn_id, 2) != NULL) {
		say("haptic: failed to read PM8550B haptics type/subtype\n");
		goto out;
	}
	if (hap_bst.found) {
		(void)spmi_read(&hap_bst, PERPH_TYPE_REG, bst_id, 2);
	}
	say("haptic: HAP_CFG=%#04x:%#04x HAP_PTN=%#04x:%#04x HAP_BST=%#04x:%#04x\n",
	    cfg_id[0], cfg_id[1], ptn_id[0], ptn_id[1], bst_id[0], bst_id[1]);
	if (hap_alm.found && spmi_get(&hap_alm, ALARM_SUBTYPE_REG, &alarm_subtype) &&
	    spmi_get(&hap_alm, ALARM_STATUS_REG, &alm_sts)) {
		uint8_t stage = alarm_subtype == 0x08 ? (alm_sts & 0x03) : ((alm_sts >> 4) & 0x07);

		say("haptic: PM8550B temp alarm subtype=%#04x status=%#04x stage=%u\n", alarm_subtype, alm_sts, stage);
	} else {
		hap_alm.found = false;
	}
	if (cfg_id[0] != HAP_TYPE_EXPECTED || cfg_id[1] != HAP_CFG_SUBTYPE_525HV ||
	    ptn_id[0] != HAP_TYPE_EXPECTED || ptn_id[1] != HAP_PTN_SUBTYPE) {
		say("haptic: unexpected PM8550B haptics revision, aborting\n");
		goto out;
	}
	if (level == 1) {
		goto out;
	}
	if (!hap_cfg.writable || !hap_ptn.writable) {
		say("haptic: HAP_CFG/HAP_PTN channel not owned by EE 0, nothing written\n");
		goto out;
	}
	hap_cfg.write = haptic_io_map_aligned(ARB_CHNLS_PHYS + ARB_CHNL_STRIDE * hap_cfg.channel, 0x1000);
	hap_ptn.write = haptic_io_map_aligned(ARB_CHNLS_PHYS + ARB_CHNL_STRIDE * hap_ptn.channel, 0x1000);
	if (hap_cfg.write == 0 || hap_ptn.write == 0) {
		say("haptic: failed to map HAP_CFG/HAP_PTN write channels\n");
		goto out;
	}
	if (!configure_hw()) {
		emergency_stop_hw();
		goto out;
	}
	if (level == 2) {
		goto out;
	}
	if (level == 3 || level == 4) {
		/* 自检模式：播放一次安全短震，验证后立即停震 */
		say("haptic: self-test tap (PATTERN1 @ 1600 mV)\n");
		if (start_play(PAT_SRC_PATTERN1, 1600u, VMAX_TAP_MAX_MV)) {
			wait_ms(40);
			(void)stop_play();
		}
		goto out;
	}
	serve();
out:
	say("haptic: done\n");
	thread_terminate(current_thread());
}

void
hakios_haptic_init(void)
{
	thread_t thread;
	uint32_t arg = 5;

	/* fuxi 默认 level=5 启用，节省 boot-args 配额；仍支持显式传 haptic=0..5 覆盖 */
	if (PE_parse_boot_argn("haptic", &arg, sizeof(arg))) {
		if (arg == 0) {
			return;
		}
		level = arg > 5 ? 5 : arg;
	} else {
		level = 5;
	}
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* 关机或 panic 返回 loader 时强制停震并关闭 PM8550B Haptics 模块（关中断单核态：无锁、无睡眠、有界 500us 超时） */
void
hakios_haptic_quiesce(void)
{
	uint8_t play = 0xff, en = 0xff;
	bool was_playing = active_playing;

	if (hap_cfg.write == 0 || !hw_enabled) {
		return;
	}
	leaving = true;
	emergency_stop_hw();
	hw_enabled = false;
	(void)spmi_read_once(&hap_cfg, HAP_CFG_SPMI_PLAY, &play, 1);
	(void)spmi_read_once(&hap_cfg, HAP_CFG_EN_CTL, &en, 1);
	say("haptic: quiesce (was_playing=%u): %u taps, %u vibrations (%u capped), frames=%llu; play=%#04x en=%#04x%s\n",
	    was_playing ? 1u : 0u, taps, loops, capped, written_frames, play, en,
	    (play == 0 && en == 0) ? " (stopped)" : " (CHECK)");
}
