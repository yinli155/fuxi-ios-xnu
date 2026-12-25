/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * 小米 13 (fuxi / SM8550 kalama) 原生双摄内核驱动 (/dev/hakios-camera)
 *
 * 100% 真实硬件 MIPI 传感器感光采集链路（严禁任何虚拟彩条或伪造帧）：
 *   1. 后置主摄 IMX800 (sensors[0]/sensors[1], cam-sensor0):
 *      - CCI0 master 1 (SDA=gpio112, SCL=gpio113), MCLK2=gpio102 (func 1, 19.2MHz), RESET=gpio118
 *      - 电源: RPMh DRV2 bobb2@3104mV, ldom4@3104mV(VAF), ldom7@3104mV, gpio69(VANA), gpio66(CUSTOM1),
 *              ldom2@1104mV(VDIG), ldoc2@1800mV(VIO)
 *      - 对焦马达: AK7314 @ 7-bit 0x0c (10-bit 位置控制)
 *      - MIPI: CSIPHY2 (0x0ace8000, v2.1.2, 3 C-PHY trios, lanes=0x210)
 *   2. 前置自拍 OV32C (sensors[2], cam-sensor1):
 *      - CCI1 master 1 (SDA=gpio208, SCL=gpio209), MCLK4=gpio104 (func 1, 19.2MHz), RESET=gpio120
 *      - 引脚归属: gpio120/208/209 操作前清除 EGPIO bit 12 归属 APSS，下电恢复；CPAS 0x0ac131e0 清除 0x101 切出 AON
 *      - 电源: RPMh DRV2 ldom3@2800mV(VANA), ldom5@1800mV(VIO), ldom1@1104mV(VDIG)
 *      - MIPI: CSIPHY4 (0x0acec000, v2.1.2, 4 D-PHY lanes, lanes=0x3210)，上电后先执行 preinit (slave 0x30>>1)
 *   3. 图像接收与 DMA:
 *      - CAMCC (0x0ade0000): titan_top_gdsc (0x14058), ife_0_gdsc (0x11004), Lucid Evo PLL0 (1200MHz, OPMODE=0x04)
 *      - CSID_LITE0 780 + IFE_LITE0 780 (0x0acca000): RDI0 MIPI RAW10 直通 -> WM0 Frame Mode (0x1400=0x10001)
 *      - apps_smmu (0x15000000): SID 0x800/mask 0x20 Stage-1 页表映射，expanded_memory 下 WM0 地址写 (iova >> 8)
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include "hakios_r954_k57_io_display.h"
#include "hakios_r959_k64_snowscreen.h"
static uint32_t cam_k64_mmcx_safe = 1u;
extern void hakios_rpmh_standby_ensure_awake(void) __attribute__((weak));
static uint32_t cam_k57_rail_relax_en = 1u;
static uint32_t cam_k57_active_flag = 0u;
static bool cam_gcc_hf_switched = false;
static bool cam_gcc_sf_switched = false;
int hakios_fuxi_camera_is_active(void);
int
hakios_fuxi_camera_is_active(void)
{
	return (__atomic_load_n(&cam_k57_active_flag, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}
#include <sys/errno.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/hakios.camera.h>
#include <sys/hakios.input.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);
extern uint64_t loader_recording[3];
extern uint64_t kvtophys(vm_offset_t va);
extern lck_mtx_t hakios_smmu_lock;
extern lck_mtx_t hakios_rsc_lock;

static uint32_t cam_level;
static volatile bool cam_leaving;
static bool session_fault;

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != '\0'; c++) {
		loader_log_putc(*c);
	}
	if (!cam_leaving && ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}

/* 显式单指令 MMIO 读写：避免编译器生成 str wzr 触发高通 SM8550 EL2 hypervisor 数据中止 */
static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t val;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (val) : "r" (address) : "memory");
	return val;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
	__asm__ volatile ("dsb sy" ::: "memory");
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
	if (cam_leaving) {
		spin_us(ms * 1000);
	} else {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

static void
mark_fault(const char *why)
{
	if (!session_fault) {
		session_fault = true;
		say("camera: fault: %s\n", why);
	}
}

/* ---- 物理地址空间定义 (SM8550 kalama 实测验证) ----------------------------------------------------- */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x00100000UL
#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x00030000UL
#define CAMCC_PHYS              0x0ade0000UL
#define CAMCC_SIZE              0x00020000UL
#define CPAS_PHYS               0x0ac13000UL
#define CPAS_SIZE               0x00001000UL
#define CSID_IFE_PHYS           0x0acca000UL    /* CSID_LITE0 (+0x000) 与 IFE_LITE0 (+0x1000) 共享 */
#define CSID_IFE_SIZE           0x00003000UL
#define CSIPHY_PHYS(n)          (0x0ace4000UL + 0x2000UL * (n)) /* csiphy0=0xace4000, csiphy2=0xace8000, csiphy4=0xacec000 */
#define CSIPHY_SIZE             0x00002000UL
#define SMMU_PHYS               0x15000000UL
#define CMD_DB_PHYS             0x81c60000UL
#define CMD_DB_SIZE             0x00020000UL
#define RSC_DRV2_PHYS           0x17a20000UL
#define RSC_DRV2_SIZE           0x00010000UL

static vm_offset_t tlmm, gcc, camcc, cpas, csid_ife, smmu, rsc;
static vm_offset_t csiphy_map[8];
static const uint8_t *cmd_db_map;

/* ---- TLMM GPIO 与软件模拟 CCI I2C ------------------------------------------------------------------ */

#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)
#define CFG_PULL_UP             3u
#define CFG_OUTPUT              (1u << 9)
#define CFG_EGPIO_PRESENT       (1u << 11)      /* 只读能力位: 该引脚支持 EGPIO/Island (如 gpio120/208/209) */
#define CFG_EGPIO_ENABLE        (1u << 12)      /* pinctrl-msm.c: 1=归属 APSS/TLMM (qcom,apps), 0=归属 Remote/AON (qcom,remote) */
#define CFG_FUNCTION(f)         ((uint32_t)(f) << 2)
#define CFG_DRIVE_MA(ma)        ((uint32_t)((ma) / 2 - 1) << 6)

static inline uint32_t
gpio_apps_bit(unsigned pin)
{
	return (rd(GPIO_CFG(pin)) & CFG_EGPIO_PRESENT) ? CFG_EGPIO_ENABLE : 0u;
}

struct bus {
	const char *    name;
	unsigned        sda, scl;
	uint32_t        cfg[2], io[2];
};

static struct bus cci_bus;
static uint32_t i2c_half_us = 2; /* 默认 ~250 kHz 快速传输，重试自动放宽 */

static void
half_bit(void)
{
	spin_us(i2c_half_us);
}

static void
line_drive(unsigned pin, bool high)
{
	/* 若引脚支持 EGPIO (bit 11=1)，必须置位 bit 12 保持归属 APSS/TLMM 控制 */
	wr(GPIO_IO(pin), 0);
	wr(GPIO_CFG(pin), CFG_PULL_UP | (high ? 0u : CFG_OUTPUT) | gpio_apps_bit(pin));
}

static bool
level_of(unsigned pin)
{
	return (rd(GPIO_IO(pin)) & 1u) != 0;
}

static void
i2c_start(struct bus *b)
{
	line_drive(b->sda, true);
	line_drive(b->scl, true);
	half_bit();
	line_drive(b->sda, false);
	half_bit();
	line_drive(b->scl, false);
	half_bit();
}

static void
i2c_stop(struct bus *b)
{
	line_drive(b->sda, false);
	half_bit();
	line_drive(b->scl, true);
	half_bit();
	line_drive(b->sda, true);
	half_bit();
}

static bool
i2c_bit(struct bus *b, bool out)
{
	bool in;

	line_drive(b->sda, out);
	half_bit();
	line_drive(b->scl, true);
	for (unsigned stretched = 0; !level_of(b->scl) && stretched < 200; stretched++) {
		half_bit();
	}
	half_bit();
	in = level_of(b->sda);
	line_drive(b->scl, false);
	return in;
}

static bool
i2c_write_byte(struct bus *b, uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		i2c_bit(b, ((byte >> bit) & 1) != 0);
	}
	return !i2c_bit(b, true);
}

static uint8_t
i2c_read_byte(struct bus *b, bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)((byte << 1) | (i2c_bit(b, true) ? 1u : 0u));
	}
	i2c_bit(b, !more);
	return byte;
}

static void
bus_give_back(struct bus *b)
{
	wr(GPIO_IO(b->sda), b->io[0] & 2u);
	wr(GPIO_IO(b->scl), b->io[1] & 2u);
	wr(GPIO_CFG(b->sda), b->cfg[0] | gpio_apps_bit(b->sda));
	wr(GPIO_CFG(b->scl), b->cfg[1] | gpio_apps_bit(b->scl));
}

static bool
bus_unwedge(struct bus *b)
{
	for (unsigned clocks = 1; clocks <= 9; clocks++) {
		line_drive(b->scl, false);
		half_bit();
		line_drive(b->scl, true);
		half_bit();
		if (level_of(b->sda)) {
			i2c_stop(b);
			say("camera: %s unwedged after %u clock(s)\n", b->name, clocks);
			return true;
		}
	}
	return false;
}

static bool
bus_take(struct bus *b)
{
	b->cfg[0] = rd(GPIO_CFG(b->sda));
	b->cfg[1] = rd(GPIO_CFG(b->scl));
	b->io[0] = rd(GPIO_IO(b->sda));
	b->io[1] = rd(GPIO_IO(b->scl));
	line_drive(b->sda, true);
	line_drive(b->scl, true);
	half_bit();
	if (level_of(b->sda) && level_of(b->scl)) {
		return true;
	}
	if (level_of(b->scl) && !level_of(b->sda) && bus_unwedge(b) && level_of(b->scl)) {
		return true;
	}
	static unsigned bus_fail_logged;
	if (bus_fail_logged < 4) {
		bus_fail_logged++;
		say("camera: %s bus_take failed: sda(gpio%u) cfg=%#x io=%#x scl(gpio%u) cfg=%#x io=%#x\n",
		    b->name, b->sda, rd(GPIO_CFG(b->sda)), rd(GPIO_IO(b->sda)),
		    b->scl, rd(GPIO_CFG(b->scl)), rd(GPIO_IO(b->scl)));
	}
	bus_give_back(b);
	return false;
}

static bool
i2c_transfer_once(struct bus *b, uint8_t address, const uint8_t *out, unsigned out_n, uint8_t *in, unsigned in_n)
{
	bool ok = true;

	if (!bus_take(b)) {
		return false;
	}
	if (out_n > 0) {
		i2c_start(b);
		ok = i2c_write_byte(b, (uint8_t)(address << 1));
		for (unsigned i = 0; ok && i < out_n; i++) {
			ok = i2c_write_byte(b, out[i]);
		}
		if (!ok || in_n == 0) {
			i2c_stop(b);
		}
	}
	if (ok && in_n > 0) {
		i2c_start(b);
		ok = i2c_write_byte(b, (uint8_t)((address << 1) | 1u));
		for (unsigned i = 0; ok && i < in_n; i++) {
			in[i] = i2c_read_byte(b, i + 1 < in_n);
		}
		i2c_stop(b);
	}
	bus_give_back(b);
	return ok;
}

static bool
i2c_transfer(struct bus *b, uint8_t address, const uint8_t *out, unsigned out_n, uint8_t *in, unsigned in_n)
{
	if (i2c_transfer_once(b, address, out, out_n, in, in_n)) {
		return true;
	}
	/* 首次未应答时自动降速至 100kHz 重试最多 2 次 */
	uint32_t saved = i2c_half_us;
	i2c_half_us = 5;
	for (int retry = 0; retry < 2; retry++) {
		spin_us(50);
		if (i2c_transfer_once(b, address, out, out_n, in, in_n)) {
			i2c_half_us = saved;
			return true;
		}
	}
	i2c_half_us = saved;
	return false;
}

/* ---- RPMh cmd-db 与 DRV2 (TCS 1) 电压/电轨控制 ----------------------------------------------------- */

#define CAMERA_TCS              1u              /* DRV2 active TCS 1（adsp/mpss 用 TCS 0，touch 用 TCS 2） */
#define RSC_TCS_OFFSET          0xd00u
#define VRM_VOLTAGE             0x0u
#define VRM_ENABLE              0x4u
#define VRM_MODE                0x8u
#define VRM_MODE_LDO_HPM        7u
#define VRM_MODE_BOB_HPM        3u              /* PMIC5 BOB PASS/HPM 模式 */
#define MSGID_WRITE_RESPONSE    (8u | (1u << 8) | (1u << 16))
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)

struct rsc_layout {
	uint32_t tcs_stride, cmd_stride, irq_status, irq_clear, wait_cmpl, control, status, cmd_enable, cmd_base;
};

static struct rsc_layout
get_rsc_layout(uint32_t drv_id)
{
	if (((drv_id >> 16) & 0xffu) >= 3u) {
		return (struct rsc_layout){ 672, 24, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34 };
	}
	return (struct rsc_layout){ 672, 20, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1c, 0x30 };
}

static uint16_t
le16_at(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32_at(const uint8_t *p)
{
	return (uint32_t)le16_at(p) | ((uint32_t)le16_at(p + 2) << 16);
}

static uint32_t
cmd_db_lookup(const char *name, uint16_t *levels, unsigned max_levels, unsigned *out_count)
{
	char id[8] = { 0 };

	if (out_count != NULL) {
		*out_count = 0;
	}
	if (cmd_db_map == NULL) {
		cmd_db_map = (const uint8_t *)ml_io_map_unmappable(CMD_DB_PHYS, CMD_DB_SIZE, VM_WIMG_WCOMB);
	}
	if (cmd_db_map == NULL || le32_at(cmd_db_map + 4) != 0x0c0330dbu) {
		return 0;
	}
	for (unsigned i = 0; i < 8 && name[i] != '\0'; i++) {
		id[i] = name[i];
	}
	for (unsigned s = 0; s < 8; s++) {
		const uint8_t *slave = cmd_db_map + 8 + 16 * s;
		uint16_t sid = le16_at(slave);
		size_t heads = 144u + le16_at(slave + 2);
		size_t data = 144u + le16_at(slave + 4);
		size_t count = le16_at(slave + 6);

		if (sid == 0 || heads + count * 24 > CMD_DB_SIZE) {
			continue;
		}
		for (size_t e = 0; e < count; e++) {
			const uint8_t *entry = cmd_db_map + heads + 24 * e;
			bool match = true;

			for (unsigned k = 0; k < 8; k++) {
				if (entry[k] != (uint8_t)id[k]) {
					match = false;
					break;
				}
			}
			if (!match) {
				continue;
			}
			uint32_t addr = le32_at(entry + 16);
			size_t len = le16_at(entry + 20);
			size_t at = data + le16_at(entry + 22);

			if (levels != NULL && out_count != NULL && at + len <= CMD_DB_SIZE) {
				for (size_t l = 0; l + 1 < len && *out_count < max_levels; l += 2) {
					uint16_t lv = le16_at(cmd_db_map + at + l);
					if (*out_count > 0 && lv == 0) {
						break;
					}
					levels[(*out_count)++] = lv;
				}
			}
			return addr;
		}
	}
	return 0;
}

static bool
rpmh_send(unsigned count, const uint32_t *addresses, const uint32_t *values)
{
	struct rsc_layout lay;
	vm_offset_t tcs_blk;
	uint32_t tcs_off, mask, done = 0;

	if (count == 0 || count > 4 || rsc == 0) {
		return false;
	}
	if (!cam_leaving) {
		lck_mtx_lock(&hakios_rsc_lock);
	}
	lay = get_rsc_layout(rd(rsc));
	tcs_blk = rsc + RSC_TCS_OFFSET;
	tcs_off = CAMERA_TCS * lay.tcs_stride;
	mask = (1u << count) - 1u;

	for (unsigned w = 0; w < 1000 && (rd(tcs_blk + tcs_off + lay.status) & 1u) == 0; w++) {
		spin_us(10);
	}
	if ((rd(tcs_blk + tcs_off + lay.status) & 1u) == 0) {
		if (!cam_leaving) {
			lck_mtx_unlock(&hakios_rsc_lock);
		}
		say("camera: RPMh TCS %u stayed busy\n", CAMERA_TCS);
		return false;
	}

	wr(tcs_blk + tcs_off + lay.control, 0);
	wr(tcs_blk + lay.irq_clear, 1u << CAMERA_TCS);
	for (unsigned i = 0; i < count; i++) {
		uint32_t cmd = tcs_off + lay.cmd_base + i * lay.cmd_stride;

		wr(tcs_blk + cmd + 0, MSGID_WRITE_RESPONSE);
		wr(tcs_blk + cmd + 4, addresses[i]);
		wr(tcs_blk + cmd + 8, values[i]);
	}
	wr(tcs_blk + tcs_off + lay.wait_cmpl, mask);
	wr(tcs_blk + tcs_off + lay.cmd_enable, mask);
	wr(tcs_blk + tcs_off + lay.control, TCS_ACTIVE_MODE);
	wr(tcs_blk + tcs_off + lay.control, TCS_ACTIVE_MODE | TCS_TRIGGER);

	for (unsigned waited = 0; waited < 100000; waited += 20) {
		if ((rd(tcs_blk + lay.irq_status) & (1u << CAMERA_TCS)) ||
		    (rd(tcs_blk + tcs_off + lay.status) & 1u)) {
			done = 1;
			break;
		}
		spin_us(20);
	}
	wr(tcs_blk + lay.irq_clear, 1u << CAMERA_TCS);
	wr(tcs_blk + tcs_off + lay.control, 0);
	wr(tcs_blk + tcs_off + lay.cmd_enable, 0);
	if (!cam_leaving) {
		lck_mtx_unlock(&hakios_rsc_lock);
	}
	if (!done) {
		say("camera: RPMh request timed out on addr %#x\n", addresses[0]);
	}
	return done != 0;
}

static bool
rpmh_vrm_vote(const char *name, uint32_t mv, uint32_t mode, bool on)
{
	uint32_t base = cmd_db_lookup(name, NULL, 0, NULL);

	if (base == 0) {
		say("camera: cmd-db missing VRM %s\n", name);
		return false;
	}
	if (on) {
		uint32_t addrs[3] = { base + VRM_VOLTAGE, base + VRM_MODE, base + VRM_ENABLE };
		uint32_t vals[3] = { mv, mode, 1u };
		return rpmh_send(3, addrs, vals);
	} else {
		uint32_t addr = base + VRM_ENABLE;
		uint32_t val = 0u;
		return rpmh_send(1, &addr, &val);
	}
}

static bool
rpmh_arc_vote(const char *name, uint32_t min_level, bool on)
{
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t addr = cmd_db_lookup(name, levels, 16, &count);
	uint32_t idx = 0;

	if (addr == 0 || count == 0) {
		/* 部分平台 mmcx/mxc 若不存在则不阻塞 */
		return true;
	}
	if (on) {
		idx = count - 1;
		for (unsigned i = 0; i < count; i++) {
			if (levels[i] >= min_level) {
				idx = i;
				break;
			}
		}
	}
	return rpmh_send(1, &addr, &idx);
}

/* ---- 传感器硬件描述与电源序列 ---------------------------------------------------------------------- */

enum {
	SUP_NONE = 0,
	SUP_VRM_LDO,
	SUP_VRM_BOB,
	SUP_GPIO,
};

struct cam_supply {
	uint8_t         type;
	const char *    vrm;
	uint16_t        mv;
	uint16_t        gpio;
	uint16_t        ramp_us;
};

enum {
	REGS_IMX800 = 0,        /* 索尼双曲模拟增益 + SMIA 0x0340/0x0202/0x0204 */
	REGS_OV32C  = 1,        /* 豪威双通道 0x380e/0x3500..0x3509 & 0x3540..0x3549 */
};

struct sensor_hw {
	const char *    name;
	const char *    tab_primary;
	const char *    tab_fallback;
	const char *    bus_name;
	unsigned        sda, scl, reset, mclk_pin;
	uint32_t        mclk_cmd, mclk_cbcr;
	unsigned        csiphy;
	uint32_t        phy_cbcr, timer_cmd, timer_cbcr;
	bool            aon_phy_route;          /* 前摄 CSIPHY4 需切出 AON */
	unsigned        egpio_pins[4];          /* 需临时清除 bit 12 EGPIO 的引脚列表 (0 结尾) */
	struct cam_supply vana, vdig, vio, vaf, custom1, custom2, bob;
	uint8_t         regs;
	uint8_t         bayer;
	const char *    chip;
	uint32_t        gain_unity, gain_max;
	bool            has_af;
};

/*
 * 索引严格对齐 libhakios.media.dylib (camera_device.c):
 *   sensor 1 -> 后置广角主摄 IMX800
 *   sensor 2 -> 前置自拍镜头 OV32C
 *   sensor 0 -> 后置主摄别名槽
 */
static const struct sensor_hw sensors[] = {
	[0] = {
		.name = "wide-alias (IMX800)",
		.tab_primary = "camera-imx800-semco.tab",
		.tab_fallback = "camera-imx800-sunny.tab",
		.bus_name = "CCI0 master 1",
		.sda = 112, .scl = 113, .reset = 118, .mclk_pin = 102,
		.mclk_cmd = 0x15260, .mclk_cbcr = 0x1538c,
		.csiphy = 2, .phy_cbcr = 0x15d1c, .timer_cmd = 0x15bec, .timer_cbcr = 0x15d18,
		.aon_phy_route = false,
		.egpio_pins = { 0, 0, 0, 0 },
		.bob     = { SUP_VRM_BOB, "bobb2", 3104, 0, 0 },
		.vaf     = { SUP_VRM_LDO, "ldom4", 3104, 0, 0 },
		.custom2 = { SUP_VRM_LDO, "ldom7", 3104, 0, 0 },
		.vana    = { SUP_GPIO,    NULL,    2800, 69, 150 },
		.custom1 = { SUP_GPIO,    NULL,    1800, 66, 150 },
		.vdig    = { SUP_VRM_LDO, "ldom2", 1104, 0, 0 },
		.vio     = { SUP_VRM_LDO, "ldoc2", 1800, 0, 0 },
		.regs = REGS_IMX800, .bayer = 3, .chip = "IMX800",
		.gain_unity = 1024, .gain_max = 65536, .has_af = true,
	},
	[1] = {
		.name = "wide (IMX800)",
		.tab_primary = "camera-imx800-semco.tab",
		.tab_fallback = "camera-imx800-sunny.tab",
		.bus_name = "CCI0 master 1",
		.sda = 112, .scl = 113, .reset = 118, .mclk_pin = 102,
		.mclk_cmd = 0x15260, .mclk_cbcr = 0x1538c,
		.csiphy = 2, .phy_cbcr = 0x15d1c, .timer_cmd = 0x15bec, .timer_cbcr = 0x15d18,
		.aon_phy_route = false,
		.egpio_pins = { 0, 0, 0, 0 },
		.bob     = { SUP_VRM_BOB, "bobb2", 3104, 0, 0 },
		.vaf     = { SUP_VRM_LDO, "ldom4", 3104, 0, 0 },
		.custom2 = { SUP_VRM_LDO, "ldom7", 3104, 0, 0 },
		.vana    = { SUP_GPIO,    NULL,    2800, 69, 150 },
		.custom1 = { SUP_GPIO,    NULL,    1800, 66, 150 },
		.vdig    = { SUP_VRM_LDO, "ldom2", 1104, 0, 0 },
		.vio     = { SUP_VRM_LDO, "ldoc2", 1800, 0, 0 },
		.regs = REGS_IMX800, .bayer = 3, .chip = "IMX800",
		.gain_unity = 1024, .gain_max = 65536, .has_af = true,
	},
	[2] = {
		.name = "front (OV32C)",
		.tab_primary = "camera-ov32c.tab",
		.tab_fallback = NULL,
		.bus_name = "CCI1 master 1",
		.sda = 208, .scl = 209, .reset = 120, .mclk_pin = 104,
		.mclk_cmd = 0x154c0, .mclk_cbcr = 0x155ec,
		.csiphy = 4, .phy_cbcr = 0x15f84, .timer_cmd = 0x15e54, .timer_cbcr = 0x15f80,
		.aon_phy_route = true,
		.egpio_pins = { 104, 120, 208, 209 },
		.vana    = { SUP_VRM_LDO, "ldom3", 2800, 0, 0 },
		.vio     = { SUP_VRM_LDO, "ldom5", 1800, 0, 0 },
		.vdig    = { SUP_VRM_LDO, "ldom1", 1104, 0, 0 },
		.vaf     = { SUP_NONE, NULL, 0, 0, 0 },
		.custom1 = { SUP_NONE, NULL, 0, 0, 0 },
		.custom2 = { SUP_NONE, NULL, 0, 0, 0 },
		.bob     = { SUP_NONE, NULL, 0, 0, 0 },
		.regs = REGS_OV32C, .bayer = 3, .chip = "OV32C",
		.gain_unity = 256, .gain_max = 4080, .has_af = false,
	},
};

static const struct sensor_hw *hw = &sensors[1];
static unsigned hw_index = 1;
static bool use_fallback_tab;

/* 引脚与供电状态跟踪，确保每次下电与停机 100% 恢复原状 */
static uint32_t saved_reset_cfg, saved_reset_io, saved_mclk_cfg;
static uint32_t saved_egpio_cfg[4];
static bool egpio_claimed, pins_saved, reset_driven, mclk_on_flag;

struct supply_state {
	bool active;
	uint32_t saved_cfg, saved_io;
};
static struct supply_state sup_state[16]; /* 按 pwrup kind 索引 (1,2,3,4,6,7,14) */

/* ---- RWCTAB02 传感器固件表解析 --------------------------------------------------------------------- */

struct ctab_head {
	char            magic[8];
	uint32_t        slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct ctab_mode {
	uint32_t        width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct ctab_entry {
	uint16_t        address, data;
	uint8_t         address_bytes, data_bytes, operation, zero;
	uint32_t        delay_us;
};

static const struct ctab_head *ctab;
static const struct ctab_mode *ctab_modes;
static const uint8_t *ctab_power, *ctab_tables;
static uint64_t ctab_size;

static void
select_sensor(unsigned idx)
{
	if (idx >= sizeof(sensors) / sizeof(sensors[0])) {
		idx = 1;
	}
	hw_index = idx;
	hw = &sensors[idx];
	cci_bus.name = hw->bus_name;
	cci_bus.sda = hw->sda;
	cci_bus.scl = hw->scl;
	ctab = NULL;
}

static bool
ctab_load_named(const char *tab_name)
{
	const uint8_t *at, *end;

	if (tab_name == NULL) {
		return false;
	}
	ctab = (const struct ctab_head *)hakios_image_file("fw", tab_name, &ctab_size, NULL);
	if (ctab == NULL || ctab_size < sizeof(*ctab) || memcmp(ctab->magic, "RWCTAB02", 8) != 0 ||
	    ctab->modes == 0 || ctab->modes > 24) {
		say("camera: missing or invalid fw/%s\n", tab_name);
		ctab = NULL;
		return false;
	}
	end = (const uint8_t *)ctab + ctab_size;
	ctab_modes = (const struct ctab_mode *)(ctab + 1);
	ctab_power = (const uint8_t *)(ctab_modes + ctab->modes);
	at = ctab_power;
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			ctab = NULL;
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct ctab_entry);
	}
	ctab_tables = at;
	if (ctab_tables + 4 > end) {
		ctab = NULL;
		return false;
	}
	say("camera: loaded %s for %s: slave=%#x id=%#x@%#x lanes=%#x modes=%u\n",
	    tab_name, hw->name, ctab->slave, ctab->id, ctab->id_address, ctab->lane_assign, ctab->modes);
	return true;
}

static bool
ctab_load(void)
{
	const char *want = (use_fallback_tab && hw->tab_fallback != NULL) ? hw->tab_fallback : hw->tab_primary;
	if (ctab_load_named(want)) {
		return true;
	}
	if (!use_fallback_tab && hw->tab_fallback != NULL) {
		use_fallback_tab = true;
		return ctab_load_named(hw->tab_fallback);
	}
	return false;
}

static const struct ctab_entry *
ctab_block(const uint8_t *at, uint32_t blocks, const char *name, uint32_t *count)
{
	const uint8_t *end = (const uint8_t *)ctab + ctab_size;

	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		uint32_t n = *(const uint32_t *)(at + 8);
		if (strncmp((const char *)at, name, 8) == 0 && at + 12 + n * sizeof(struct ctab_entry) <= end) {
			*count = n;
			return (const struct ctab_entry *)(at + 12);
		}
		at += 12 + n * sizeof(struct ctab_entry);
	}
	*count = 0;
	return NULL;
}

static const struct ctab_entry *
ctab_find(const char *name, uint32_t *count)
{
	return ctab == NULL ? NULL : ctab_block(ctab_tables + 4, *(const uint32_t *)ctab_tables, name, count);
}

static uint8_t
sensor_address(void)
{
	return (uint8_t)(ctab->slave >> 1);
}

/* ---- CAMCC (0x0ade0000) GDSC、Lucid Evo PLL0 与时钟树 --------------------------------------------- */

#define TITAN_TOP_GDSCR         0x14058u
#define IFE_0_GDSCR             0x11004u
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_PWR_ON             (1u << 31)
#define CMD_UPDATE              (1u << 0)
#define CBCR_OFF                (1u << 31)

/* Lucid Evo PLL0 (偏移 0x0000，注意 OPMODE 在 0x04，STATUS 在 0x08) */
#define EVO_PLL_MODE            0x0000u
#define EVO_PLL_OPMODE          0x0004u
#define EVO_PLL_L_VAL           0x0010u
#define EVO_PLL_ALPHA_VAL       0x0014u
#define EVO_PLL_USER_CTL        0x0018u
#define EVO_PLL_USER_CTL_U      0x001cu
#define EVO_PLL_CONFIG_CTL      0x0020u
#define EVO_PLL_CONFIG_CTL_U    0x0024u
#define EVO_PLL_CONFIG_CTL_U1   0x0028u
#define EVO_PLL_TEST_CTL_U      0x0030u
#define EVO_PLL_TEST_CTL_U1     0x0034u
#define EVO_PLL_TEST_CTL_U2     0x0038u

static bool titan_gdsc_switched, subsys_rails_on, pll0_started;

static bool
wait_camcc_bits(uint32_t offset, uint32_t mask, uint32_t want, unsigned attempts)
{
	for (unsigned i = 0; i < attempts; i++) {
		if ((rd(camcc + offset) & mask) == want) {
			return true;
		}
		spin_us(10);
	}
	return false;
}

static bool
subsys_rails_vote(bool on)
{
	if (on) {
		__atomic_store_n(&cam_k57_active_flag, 1u, __ATOMIC_RELEASE);
		if (hakios_rpmh_standby_ensure_awake != NULL) {
			hakios_rpmh_standby_ensure_awake();
		}
		if (subsys_rails_on) {
			return true;
		}
		if (!rpmh_arc_vote("cx.lvl", 65535, true) ||
		    !rpmh_arc_vote("mx.lvl", 65535, true) ||
		    !rpmh_arc_vote("mmcx.lvl", 65535, true) ||
		    !rpmh_arc_vote("mxc.lvl", 65535, true) ||
		    !rpmh_vrm_vote("bobb2", 3296, VRM_MODE_BOB_HPM, true) ||
		    !rpmh_vrm_vote("ldoc3", 912, VRM_MODE_LDO_HPM, true) ||
		    !rpmh_vrm_vote("ldoe1", 880, VRM_MODE_LDO_HPM, true) ||
		    !rpmh_vrm_vote("ldoe3", 1200, VRM_MODE_LDO_HPM, true)) {
			__atomic_store_n(&cam_k57_active_flag, 0u, __ATOMIC_RELEASE);
			return false;
		}
		subsys_rails_on = true;
		spin_us(300);
		return true;
	}
	__atomic_store_n(&cam_k57_active_flag, 0u, __ATOMIC_RELEASE);
	if (!subsys_rails_on) {
		return true;
	}
	/*
	 * r954-k57: never vote 0 (OFF) on shared DRV2 rails, but relax cx/mx/mmcx/mxc from
	 * permanent MAX TURBO_L2 (65535) back to safe NOM (256) so 120Hz DPU & PCIe stay
	 * 100% safe while eliminating ~0.5..1.0W continuous SoC leakage.
	 */
	if (cam_k57_rail_relax_en != 0u) {
		const uint32_t relax_lvl = hakios_k57_cam_idle_rail_level(cam_k57_rail_relax_en);
		uint32_t mmcx_safe = cam_k64_mmcx_safe;
		(void)PE_parse_boot_argn("fuxi_k64_mmcx_safe", &mmcx_safe, sizeof(mmcx_safe));
		const uint32_t mmcx_relax = hakios_k64_cam_mmcx_relax_level(mmcx_safe != 0u, cam_k57_rail_relax_en);
		(void)rpmh_arc_vote("cx.lvl", relax_lvl, true);
		(void)rpmh_arc_vote("mx.lvl", relax_lvl, true);
		(void)rpmh_arc_vote("mmcx.lvl", mmcx_relax, true);
		(void)rpmh_arc_vote("mxc.lvl", relax_lvl, true);
		subsys_rails_on = false;
		say("camera: r954-k57 rails relaxed to NOM(%u) & gcc_axi off\n", relax_lvl);
	}
	return true;
}

static bool
gdsc_enable_one(uint32_t offset, bool *switched_flag, const char *name)
{
	uint32_t val = rd(camcc + offset);

	if ((val & GDSC_PWR_ON) && !(val & GDSC_SW_COLLAPSE)) {
		return true;
	}
	wr(camcc + offset, val & ~GDSC_SW_COLLAPSE);
	if (!wait_camcc_bits(offset, GDSC_PWR_ON, GDSC_PWR_ON, 2000)) {
		say("camera: GDSC %s (%#x) failed to power on (val=%#x)\n", name, offset, rd(camcc + offset));
		return false;
	}
	*switched_flag = true;
	spin_us(100);
	return true;
}

static void
gdsc_disable_one(uint32_t offset, bool *switched_flag)
{
	if (*switched_flag) {
		wr(camcc + offset, rd(camcc + offset) | GDSC_SW_COLLAPSE);
		*switched_flag = false;
	}
}

static bool
cam_top_gdsc_on(void)
{
	if (!subsys_rails_vote(true)) {
		mark_fault("subsystem RPMh rails failed");
		return false;
	}
	/* gcc_camera_ahb_clk (0x26004) 为硬件投票分支，开启并追踪标准分支 gcc_camera_hf_axi / sf_axi */
	if (!(rd(gcc + 0x26010) & 1u)) {
		wr(gcc + 0x26010, rd(gcc + 0x26010) | 1u);
		cam_gcc_hf_switched = true;
	}
	if (!(rd(gcc + 0x2601c) & 1u)) {
		wr(gcc + 0x2601c, rd(gcc + 0x2601c) | 1u);
		cam_gcc_sf_switched = true;
	}
	spin_us(50);
	if (!gdsc_enable_one(TITAN_TOP_GDSCR, &titan_gdsc_switched, "titan_top")) {
		mark_fault("titan_top_gdsc timeout");
		return false;
	}
	return true;
}

static bool
mclk_on(uint32_t khz)
{
	if (khz != 19200) {
		say("camera: unsupported MCLK %u kHz\n", khz);
		return false;
	}
	/* 配置 MCLK RCG: 源 0 (19.2MHz XO), pre_div=1 -> cfg = 0x001 */
	wr(camcc + hw->mclk_cmd + 4, 0x001u);
	wr(camcc + hw->mclk_cmd, rd(camcc + hw->mclk_cmd) | CMD_UPDATE);
	if (!wait_camcc_bits(hw->mclk_cmd, CMD_UPDATE, 0, 1000)) {
		mark_fault("MCLK RCG update timeout");
		return false;
	}
	wr(camcc + hw->mclk_cbcr, rd(camcc + hw->mclk_cbcr) | 1u);
	if (!wait_camcc_bits(hw->mclk_cbcr, CBCR_OFF, 0, 1000)) {
		mark_fault("MCLK branch off timeout");
		return false;
	}
	/* 切换 GPIO 102 / 104 为 function 1 (cam_mclk / cam_aon_mclk4), 4mA, 无上下拉 */
	wr(GPIO_CFG(hw->mclk_pin), CFG_FUNCTION(1) | CFG_DRIVE_MA(4) | gpio_apps_bit(hw->mclk_pin));
	mclk_on_flag = true;
	return true;
}

static void
mclk_off(void)
{
	if (!mclk_on_flag) {
		return;
	}
	if (pins_saved) {
		wr(GPIO_CFG(hw->mclk_pin), saved_mclk_cfg);
	}
	wr(camcc + hw->mclk_cbcr, rd(camcc + hw->mclk_cbcr) & ~1u);
	(void)wait_camcc_bits(hw->mclk_cbcr, CBCR_OFF, CBCR_OFF, 500);
	mclk_on_flag = false;
}

static bool
pll0_up(void)
{
	if ((rd(camcc + EVO_PLL_MODE) & 1u) != 0 && (rd(camcc + EVO_PLL_MODE) & (1u << 31)) != 0) {
		/* 已锁定运行 */
		wr(camcc + EVO_PLL_USER_CTL, rd(camcc + EVO_PLL_USER_CTL) | 7u);
		return true;
	}
	/* Lucid Evo 1200MHz 配置 (camcc-kalama.ko: cam_cc_pll0_config) */
	wr(camcc + EVO_PLL_MODE, 0);
	wr(camcc + EVO_PLL_OPMODE, 0);
	wr(camcc + EVO_PLL_L_VAL, 0x4444003eu);
	wr(camcc + EVO_PLL_ALPHA_VAL, 0x00008000u);
	wr(camcc + EVO_PLL_CONFIG_CTL, 0x20485699u);
	wr(camcc + EVO_PLL_CONFIG_CTL_U, 0x00182261u);
	wr(camcc + EVO_PLL_CONFIG_CTL_U1, 0x82aa299cu);
	wr(camcc + EVO_PLL_USER_CTL, 0x00008400u | (1u << 8) | (2u << 12));
	wr(camcc + EVO_PLL_USER_CTL_U, 0x00000005u);
	wr(camcc + EVO_PLL_TEST_CTL_U, 0x00000003u);
	wr(camcc + EVO_PLL_TEST_CTL_U1, 0x00009000u);
	wr(camcc + EVO_PLL_TEST_CTL_U2, 0x00000034u);

	/* 释放复位 -> OPMODE=1 运行 -> 等待 bit 31 锁定 -> 开启 main/even/odd 输出 */
	wr(camcc + EVO_PLL_MODE, 1u << 2);
	spin_us(20);
	wr(camcc + EVO_PLL_OPMODE, 1u);
	if (!wait_camcc_bits(EVO_PLL_MODE, 1u << 31, 1u << 31, 5000)) {
		say("camera: CAMCC PLL0 failed to lock (mode=%#x)\n", rd(camcc + EVO_PLL_MODE));
		mark_fault("CAMCC PLL0 lock timeout");
		return false;
	}
	wr(camcc + EVO_PLL_USER_CTL, rd(camcc + EVO_PLL_USER_CTL) | 7u);
	wr(camcc + EVO_PLL_MODE, rd(camcc + EVO_PLL_MODE) | 1u);
	pll0_started = true;
	say("camera: CAMCC Lucid Evo PLL0 locked at 1200 MHz (mode=%#x)\n", rd(camcc + EVO_PLL_MODE));
	return true;
}

static void
pll0_down(void)
{
	if (!pll0_started) {
		return;
	}
	wr(camcc + EVO_PLL_MODE, rd(camcc + EVO_PLL_MODE) & ~1u);
	wr(camcc + EVO_PLL_USER_CTL, rd(camcc + EVO_PLL_USER_CTL) & ~7u);
	wr(camcc + EVO_PLL_OPMODE, 0);
	wr(camcc + EVO_PLL_MODE, 0);
	pll0_started = false;
}

struct fuxi_rcg {
	const char *    name;
	uint32_t        cmd, cfg;
	uint32_t        saved_cfg;
	bool            set;
};

static struct fuxi_rcg cam_rcgs[] = {
	{ "slow_ahb 80MHz",       0x10148, 0x10eu, 0, false },
	{ "fast_ahb 300MHz",      0x10018, 0x103u, 0, false },
	{ "camnoc_axi 400MHz",    0x13de0, 0x301u, 0, false },
	{ "cphy_rx 600MHz",       0x11290, 0x203u, 0, false }, /* camcc-kalama: PLL0_OUT_MAIN (src=2) / 2 (div=3) = 600MHz */
	{ "ife_lite 400MHz",      0x13000, 0x301u, 0, false },
	{ "ife_lite_csid 400MHz", 0x1313c, 0x301u, 0, false },
	{ "csiphytimer 400MHz",   0,       0x301u, 0, false }, /* 动态填入 hw->timer_cmd */
};

struct fuxi_branch {
	const char *    name;
	bool            is_gcc;
	uint32_t        cbcr;
	bool            set;
};

static struct fuxi_branch cam_branches[] = {
	{ "gcc_camera_hf_axi",   true,  0x26010, false },
	{ "gcc_camera_sf_axi",   true,  0x2601c, false },
	{ "cpas_ahb",            false, 0x13c90, false },
	{ "cpas_fast_ahb",       false, 0x13c9c, false },
	{ "camnoc_axi",          false, 0x13f0c, false },
	{ "camnoc_dcd_xo",       false, 0x13f18, false },
	{ "camnoc_xo",           false, 0x13f1c, false },
	{ "cpas_ife_lite",       false, 0x13138, false },
	{ "ife_lite_ahb",        false, 0x13278, false },
	{ "ife_lite",            false, 0x1312c, false },
	{ "ife_lite_csid",       false, 0x13268, false },
	{ "ife_lite_cphy_rx",    false, 0x13274, false },
	{ "csiphytimer",         false, 0,       false }, /* hw->timer_cbcr */
	{ "csiphy",              false, 0,       false }, /* hw->phy_cbcr */
};

static bool
clocks_up(void)
{
	cam_rcgs[6].cmd = hw->timer_cmd;
	cam_branches[12].cbcr = hw->timer_cbcr;
	cam_branches[13].cbcr = hw->phy_cbcr;

	for (unsigned i = 0; i < sizeof(cam_rcgs) / sizeof(cam_rcgs[0]); i++) {
		struct fuxi_rcg *r = &cam_rcgs[i];
		uint32_t cfg_off = r->cmd + 4;

		r->saved_cfg = rd(camcc + cfg_off);
		wr(camcc + cfg_off, (r->saved_cfg & ~0x371fu) | r->cfg);
		r->set = true;
		wr(camcc + r->cmd, rd(camcc + r->cmd) | CMD_UPDATE);
		if (!wait_camcc_bits(r->cmd, CMD_UPDATE, 0, 1000)) {
			say("camera: RCG %s (%#x) failed to update (cmd=%#x)\n", r->name, r->cmd, rd(camcc + r->cmd));
			mark_fault("CAMCC RCG update timeout");
			return false;
		}
	}

	for (unsigned i = 0; i < sizeof(cam_branches) / sizeof(cam_branches[0]); i++) {
		struct fuxi_branch *b = &cam_branches[i];
		vm_offset_t base = b->is_gcc ? gcc : camcc;

		if (rd(base + b->cbcr) & 1u) {
			continue;
		}
		wr(base + b->cbcr, rd(base + b->cbcr) | 1u);
		b->set = true;
		for (unsigned waited = 0; (rd(base + b->cbcr) & CBCR_OFF) != 0; waited += 10) {
			if (waited > 2000) {
				say("camera: branch %s (%#x) stayed off (%#x)\n", b->name, b->cbcr, rd(base + b->cbcr));
				mark_fault("CAMCC branch clock timeout");
				return false;
			}
			spin_us(10);
		}
	}

	/* 若为前摄 OV32C (CSIPHY4)，通过 CPAS 0x1e0 清除 0x101 从 AON 路由至主相机 */
	if (hw->aon_phy_route && cpas != 0) {
		uint32_t aon_sel = rd(cpas + 0x1e0);
		if (aon_sel & 0x101u) {
			wr(cpas + 0x1e0, aon_sel & ~0x101u);
			say("camera: CPAS AON cam select %#x -> %#x for CSIPHY4\n", aon_sel, rd(cpas + 0x1e0));
		}
	}
	return true;
}

static void
clocks_down(void)
{
	for (int i = (int)(sizeof(cam_branches) / sizeof(cam_branches[0])) - 1; i >= 0; i--) {
		struct fuxi_branch *b = &cam_branches[i];
		vm_offset_t base = b->is_gcc ? gcc : camcc;

		if (b->set) {
			wr(base + b->cbcr, rd(base + b->cbcr) & ~1u);
			b->set = false;
		}
	}
	for (int i = (int)(sizeof(cam_rcgs) / sizeof(cam_rcgs[0])) - 1; i >= 0; i--) {
		struct fuxi_rcg *r = &cam_rcgs[i];
		if (r->set) {
			wr(camcc + r->cmd + 4, r->saved_cfg);
			wr(camcc + r->cmd, rd(camcc + r->cmd) | CMD_UPDATE);
			(void)wait_camcc_bits(r->cmd, CMD_UPDATE, 0, 500);
			r->set = false;
		}
	}
}

/* ---- 传感器上下电与寄存器表写入 ------------------------------------------------------------------- */

static void
claim_sensor_pins(void)
{
	if (!egpio_claimed) {
		for (unsigned i = 0; i < 4 && hw->egpio_pins[i] != 0; i++) {
			unsigned p = hw->egpio_pins[i];
			saved_egpio_cfg[i] = rd(GPIO_CFG(p));
			if ((saved_egpio_cfg[i] & CFG_EGPIO_PRESENT) != 0 &&
			    (saved_egpio_cfg[i] & CFG_EGPIO_ENABLE) == 0) {
				/* pinctrl-msm.c: bit 11 (egpio_present)=1 时，置位 bit 12 (egpio_enable)=1 切归 APSS/TLMM */
				wr(GPIO_CFG(p), saved_egpio_cfg[i] | CFG_EGPIO_ENABLE);
			}
		}
		egpio_claimed = true;
	}
	saved_reset_cfg = rd(GPIO_CFG(hw->reset));
	saved_reset_io = rd(GPIO_IO(hw->reset));
	saved_mclk_cfg = rd(GPIO_CFG(hw->mclk_pin));
	pins_saved = true;
}

static void
release_sensor_pins(void)
{
	if (pins_saved) {
		wr(GPIO_IO(hw->reset), saved_reset_io & 2u);
		wr(GPIO_CFG(hw->reset), saved_reset_cfg);
		wr(GPIO_CFG(hw->mclk_pin), saved_mclk_cfg);
		pins_saved = false;
	}
	if (egpio_claimed) {
		for (unsigned i = 0; i < 4 && hw->egpio_pins[i] != 0; i++) {
			unsigned p = hw->egpio_pins[i];
			wr(GPIO_CFG(p), saved_egpio_cfg[i]);
		}
		egpio_claimed = false;
	}
}

static void
drive_reset(bool high)
{
	wr(GPIO_IO(hw->reset), high ? 2u : 0u);
	wr(GPIO_CFG(hw->reset), CFG_OUTPUT | CFG_DRIVE_MA(2) | gpio_apps_bit(hw->reset));
	reset_driven = true;
}

static const struct cam_supply *
supply_for_kind(uint16_t kind)
{
	switch (kind) {
	case 1:  return &hw->vana;
	case 2:  return &hw->vdig;
	case 3:  return &hw->vio;
	case 4:  return &hw->vaf;
	case 6:  return &hw->custom1;
	case 7:  return &hw->custom2;
	case 14: return &hw->bob;
	default: return NULL;
	}
}

static bool
supply_switch(uint16_t kind, uint16_t data_val, bool on)
{
	const struct cam_supply *s = supply_for_kind(kind);

	if (!on && kind < 16 && !sup_state[kind].active) {
		return true;
	}
	if (s == NULL || kind >= 16 || s->type == SUP_NONE) {
		say("camera: unmapped supply kind %u\n", kind);
		return false;
	}
	if (on) {
		uint32_t mv = (kind == 14 && data_val >= 1000) ? data_val : s->mv;
		if (s->type == SUP_VRM_LDO) {
			if (!rpmh_vrm_vote(s->vrm, mv, VRM_MODE_LDO_HPM, true)) {
				return false;
			}
		} else if (s->type == SUP_VRM_BOB) {
			/* bobb2 为共用高压母线电轨，保持 >=3296mV 充足裕量，绝不压低面板/子 LDO 供电 */
			uint32_t bob_mv = mv < 3296u ? 3296u : mv;
			if (!rpmh_vrm_vote(s->vrm, bob_mv, VRM_MODE_BOB_HPM, true)) {
				return false;
			}
		} else if (s->type == SUP_GPIO) {
			sup_state[kind].saved_cfg = rd(GPIO_CFG(s->gpio));
			sup_state[kind].saved_io = rd(GPIO_IO(s->gpio));
			wr(GPIO_IO(s->gpio), 2u);
			wr(GPIO_CFG(s->gpio), CFG_OUTPUT | CFG_DRIVE_MA(2));
			spin_us(s->ramp_us);
		}
		sup_state[kind].active = true;
		return true;
	} else {
		if (!sup_state[kind].active) {
			return true;
		}
		if (s->type == SUP_VRM_LDO) {
			(void)rpmh_vrm_vote(s->vrm, 0, 0, false);
		} else if (s->type == SUP_VRM_BOB) {
			/* 严禁在 power_down 时关闭共用的 bobb2 母线电轨，否则会导致三星 AMOLED 面板断电冻屏！ */
		} else if (s->type == SUP_GPIO) {
			wr(GPIO_IO(s->gpio), 0);
			spin_us(10);
			wr(GPIO_IO(s->gpio), sup_state[kind].saved_io & 2u);
			wr(GPIO_CFG(s->gpio), sup_state[kind].saved_cfg);
		}
		sup_state[kind].active = false;
		return true;
	}
}

static void
sensor_delay(uint32_t us)
{
	if (us > 100000) {
		us = 100000;
	}
	if (us >= 1000) {
		wait_ms(us / 1000);
		us %= 1000;
	}
	if (us > 0) {
		spin_us(us);
	}
}

static bool
power_step(const struct ctab_entry *e, bool up)
{
	switch (e->address) {
	case 8: /* RESET */
		drive_reset(e->data != 0);
		break;
	case 0: /* MCLK */
		if (e->data != 0) {
			if (!up || !cam_top_gdsc_on() || !mclk_on(e->data)) {
				return false;
			}
		} else {
			mclk_off();
		}
		break;
	case 1:
	case 2:
	case 3:
	case 4:
	case 6:
	case 7:
	case 14:
		if (e->data != 0) {
			if (!up || !supply_switch(e->address, e->data, true)) {
				return false;
			}
		} else {
			(void)supply_switch(e->address, 0, false);
		}
		break;
	default:
		say("camera: unknown power step kind %u\n", e->address);
		return false;
	}
	sensor_delay(e->delay_us);
	return true;
}

static bool sensor_powered;

static void
power_down(void)
{
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrdn", &count) : NULL;
	static const uint16_t cleanup_order[] = { 3, 2, 6, 1, 7, 4, 14 };

	if (!sensor_powered && !mclk_on_flag && !reset_driven && !titan_gdsc_switched && !subsys_rails_on) {
		return;
	}
	for (uint32_t i = 0; e != NULL && i < count; i++) {
		(void)power_step(&e[i], false);
	}
	if (reset_driven) {
		drive_reset(false);
		reset_driven = false;
	}
	mclk_off();
	for (unsigned i = 0; i < sizeof(cleanup_order) / sizeof(cleanup_order[0]); i++) {
		(void)supply_switch(cleanup_order[i], 0, false);
	}
	release_sensor_pins();
	gdsc_disable_one(TITAN_TOP_GDSCR, &titan_gdsc_switched);
	if (cam_k57_rail_relax_en != 0u && gcc != 0) {
		if (cam_gcc_sf_switched) {
			wr(gcc + 0x2601c, rd(gcc + 0x2601c) & ~1u);
			cam_gcc_sf_switched = false;
		}
		if (cam_gcc_hf_switched) {
			wr(gcc + 0x26010, rd(gcc + 0x26010) & ~1u);
			cam_gcc_hf_switched = false;
		}
	}
	(void)subsys_rails_vote(false);
	sensor_powered = false;
	say("camera: %s powered down\n", hw->name);
}

static bool
power_up(void)
{
	uint32_t count = 0;
	const struct ctab_entry *e = ctab != NULL ? ctab_block(ctab_power, 2, "pwrup", &count) : NULL;

	if (e == NULL) {
		mark_fault("missing pwrup table");
		return false;
	}
	claim_sensor_pins();
	sensor_powered = true;
	if (!cam_top_gdsc_on()) {
		return false;
	}
	/* 前摄 OV32C 上电与 I2C 前先确保 CPAS AHB 时钟打开并清除 CPAS 0x1e0 的 AON 接管位 */
	if (hw->aon_phy_route && cpas != 0) {
		if (!(rd(camcc + 0x13c90) & 1u)) {
			wr(camcc + 0x13c90, rd(camcc + 0x13c90) | 1u);
			(void)wait_camcc_bits(0x13c90, CBCR_OFF, 0, 500);
		}
		uint32_t aon_sel = rd(cpas + 0x1e0);
		if (aon_sel & 0x101u) {
			wr(cpas + 0x1e0, aon_sel & ~0x101u);
			say("camera: early CPAS AON cam select %#x -> %#x for %s\n", aon_sel, rd(cpas + 0x1e0), hw->name);
		}
	}
	/* 先拉低 RESET 确保传感器在电源/MCLK 就绪后收到干净的 LOW->HIGH 复位上升沿（OV32C pwrup 表仅含拉高步骤） */
	drive_reset(false);
	wait_ms(2);
	for (uint32_t i = 0; i < count; i++) {
		if (!power_step(&e[i], true)) {
			mark_fault("power_up step failed");
			return false;
		}
	}
	say("camera: %s powered up (%u steps)\n", hw->name, count);
	return true;
}

static bool
sensor_table(const char *name, bool optional)
{
	uint32_t count = 0;
	const struct ctab_entry *e = ctab_find(name, &count);

	if (e == NULL) {
		if (!optional) {
			say("camera: table \"%s\" missing\n", name);
		}
		return optional;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t out[4];
		unsigned n = 0;
		uint8_t slave7 = e[i].zero ? (uint8_t)(e[i].zero >> 1) : sensor_address();

		if (e[i].operation != 0 || e[i].address_bytes < 1 || e[i].address_bytes > 2 ||
		    e[i].data_bytes < 1 || e[i].data_bytes > 2) {
			say("camera: unsupported op in \"%s\"[%u]\n", name, i);
			mark_fault("unsupported table entry");
			return false;
		}
		if (e[i].address_bytes == 2) {
			out[n++] = (uint8_t)(e[i].address >> 8);
		}
		out[n++] = (uint8_t)e[i].address;
		if (e[i].data_bytes == 2) {
			out[n++] = (uint8_t)(e[i].data >> 8);
		}
		out[n++] = (uint8_t)e[i].data;
		if (!i2c_transfer(&cci_bus, slave7, out, n, NULL, 0)) {
			say("camera: \"%s\"[%u] slave %#x reg %#x <- %#x NACK\n", name, i, slave7, e[i].address, e[i].data);
			mark_fault("sensor I2C write NACK");
			return false;
		}
		if (e[i].delay_us != 0) {
			sensor_delay(e[i].delay_us);
		}
	}
	if (count > 2) {
		say("camera: wrote \"%s\" (%u entries)\n", name, count);
	}
	return true;
}

static bool
read_chip_id(void)
{
	uint8_t where[2] = { (uint8_t)(ctab->id_address >> 8), (uint8_t)ctab->id_address };
	uint8_t id[4] = { 0, 0, 0, 0 };
	unsigned out_n = ctab->address_bytes == 2 ? 2 : 1;
	unsigned in_n = (ctab->data_bytes >= 1 && ctab->data_bytes <= 4) ? ctab->data_bytes : 2;
	uint32_t chip = 0;

	/* OV32C 上电后先尝试向 0x30>>1 写 preinit 释放主地址 0x20>>1；若芯片已处于主地址或 preinit NACK，不中止并继续探测主地址 */
	if (ctab_find("preinit", &(uint32_t){ 0 }) != NULL) {
		if (!sensor_table("preinit", true)) {
			say("camera: %s preinit did not ACK, continuing direct chip ID probe at %#x\n",
			    hw->name, sensor_address());
			session_fault = false;
		}
		wait_ms(2);
	}

	unsigned tries;
	for (tries = 0; tries < 25; tries++) {
		if (i2c_transfer(&cci_bus, sensor_address(), out_n == 2 ? where : where + 1, out_n, id, in_n)) {
			break;
		}
		wait_ms(2);
	}
	if (tries == 25) {
		say("camera: %s did not answer at %#x (sda=gpio%u cfg=%#x io=%#x, scl=gpio%u cfg=%#x io=%#x, mclk=gpio%u cfg=%#x, rst=gpio%u cfg=%#x io=%#x)\n",
		    hw->name, sensor_address(),
		    cci_bus.sda, rd(GPIO_CFG(cci_bus.sda)), rd(GPIO_IO(cci_bus.sda)),
		    cci_bus.scl, rd(GPIO_CFG(cci_bus.scl)), rd(GPIO_IO(cci_bus.scl)),
		    hw->mclk_pin, rd(GPIO_CFG(hw->mclk_pin)),
		    hw->reset, rd(GPIO_CFG(hw->reset)), rd(GPIO_IO(hw->reset)));
		/* 若为前摄 (aon_cci gpio208/209)，自动尝试一次交换 SDA/SCL 线序以验证实际 PCB 线序 */
		if (hw->aon_phy_route && cci_bus.sda == hw->sda) {
			unsigned tmp = cci_bus.sda;
			cci_bus.sda = cci_bus.scl;
			cci_bus.scl = tmp;
			say("camera: %s retrying with swapped I2C pins (sda=gpio%u, scl=gpio%u)\n",
			    hw->name, cci_bus.sda, cci_bus.scl);
			if (ctab_find("preinit", &(uint32_t){ 0 }) != NULL) {
				(void)sensor_table("preinit", true);
				session_fault = false;
				wait_ms(2);
			}
			for (tries = 0; tries < 10; tries++) {
				if (i2c_transfer(&cci_bus, sensor_address(), out_n == 2 ? where : where + 1, out_n, id, in_n)) {
					break;
				}
				wait_ms(2);
			}
			if (tries == 10) {
				static const uint8_t probe_addrs[] = { 0x10, 0x18, 0x20, 0x36, 0x3c, 0x50, 0x51 };
				uint8_t dummy = 0;
				for (unsigned p = 0; p < sizeof(probe_addrs); p++) {
					if (i2c_transfer(&cci_bus, probe_addrs[p], NULL, 0, &dummy, 1)) {
						say("camera: %s swapped bus ACK at 7-bit %#x\n", hw->name, probe_addrs[p]);
					}
				}
				cci_bus.sda = hw->sda;
				cci_bus.scl = hw->scl;
				for (unsigned p = 0; p < sizeof(probe_addrs); p++) {
					if (i2c_transfer(&cci_bus, probe_addrs[p], NULL, 0, &dummy, 1)) {
						say("camera: %s normal bus ACK at 7-bit %#x\n", hw->name, probe_addrs[p]);
					}
				}
				return false;
			}
		} else {
			return false;
		}
	}
	for (unsigned i = 0; i < in_n; i++) {
		chip = (chip << 8) | id[i];
	}
	bool match = (chip & ctab->id_mask) == (ctab->id & ctab->id_mask);
	say("camera: %s chip ID %#06x (expected %#06x mask %#06x): %s\n",
	    hw->name, chip, ctab->id, ctab->id_mask, match ? "MATCH" : "MISMATCH");
	return match;
}

/* ---- AK7314 对焦马达驱动 (后摄 IMX800, 7-bit 0x0c) ------------------------------------------------ */

#define AK7314_ADDR             0x0cu
static uint32_t af_position = HAKIOS_CAMERA_NO_FOCUS;

static bool
ak7314_set_pos(uint32_t pos)
{
	uint8_t cmd[3];

	pos = pos > 1023u ? 1023u : pos;
	cmd[0] = 0x00u;
	cmd[1] = (uint8_t)((pos >> 2) & 0xffu);
	cmd[2] = (uint8_t)((pos << 6) & 0xc0u);
	return i2c_transfer(&cci_bus, AK7314_ADDR, cmd, 3, NULL, 0);
}

static void
af_up(void)
{
	uint8_t active_cmd[2] = { 0x02u, 0x00u };

	af_position = HAKIOS_CAMERA_NO_FOCUS;
	if (!hw->has_af) {
		return;
	}
	/* pwrup 已开启 ldom4 (3104mV)；发送 0x02=0x00 进入 Active 模式 */
	if (!i2c_transfer(&cci_bus, AK7314_ADDR, active_cmd, 2, NULL, 0)) {
		say("camera: AK7314 AF motor at 0x0c did not answer\n");
		return;
	}
	wait_ms(3);
	/* 实测小米 13 IMX800+AK7314 中远景合焦峰在 216..264，开机直达 pos 250 消除初始虚焦 */
	if (ak7314_set_pos(250)) {
		uint8_t r0 = 0x00u, rb[4] = { 0 };
		af_position = 250;
		bool r_ok = i2c_transfer(&cci_bus, AK7314_ADDR, &r0, 1, rb, 4);
		say("camera: AK7314 AF motor active at pos %u (readback ok=%d regs=%02x %02x %02x %02x)\n",
		    af_position, r_ok ? 1 : 0, rb[0], rb[1], rb[2], rb[3]);
	}
}

static void
af_move(uint32_t pos)
{
	if (af_position == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	pos = pos > 1023u ? 1023u : pos;
	if (pos != af_position && ak7314_set_pos(pos)) {
		af_position = pos;
	}
}

static void
af_down(void)
{
	uint8_t standby_cmd[2] = { 0x02u, 0x40u };

	if (af_position == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	while (af_position > 0) {
		uint32_t next_p = af_position > 64u ? af_position - 64u : 0u;
		if (!ak7314_set_pos(next_p)) {
			break;
		}
		af_position = next_p;
		wait_ms(5);
	}
	(void)i2c_transfer(&cci_bus, AK7314_ADDR, standby_cmd, 2, NULL, 0);
	af_position = HAKIOS_CAMERA_NO_FOCUS;
}

/* ---- 传感器曝光与增益控制 ------------------------------------------------------------------------- */

static bool
sensor_reg8(uint16_t reg, uint8_t val)
{
	uint8_t out[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, val };
	return i2c_transfer(&cci_bus, sensor_address(), out, 3, NULL, 0);
}

static bool
exposure_write(uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	bool ok = false;

	if (hw->regs == REGS_IMX800) {
		uint32_t g = gain < 1024u ? 1024u : (gain > 65536u ? 65536u : gain);
		uint32_t reg_gain = 16384u - (uint32_t)((16384ull * 1024ull) / g);
		if (reg_gain > 16128u) {
			reg_gain = 16128u;
		}
		ok = sensor_table("holdon", false) &&
		     sensor_reg8(0x0340, (uint8_t)(frame_lines >> 8)) &&
		     sensor_reg8(0x0341, (uint8_t)(frame_lines & 0xffu)) &&
		     sensor_reg8(0x0202, (uint8_t)(lines >> 8)) &&
		     sensor_reg8(0x0203, (uint8_t)(lines & 0xffu)) &&
		     sensor_reg8(0x0204, (uint8_t)(reg_gain >> 8)) &&
		     sensor_reg8(0x0205, (uint8_t)(reg_gain & 0xffu)) &&
		     sensor_table("holdoff", false);
	} else if (hw->regs == REGS_OV32C) {
		uint32_t g = gain < 256u ? 256u : (gain > 4080u ? 4080u : gain);
		ok = sensor_table("holdon", false) &&
		     sensor_reg8(0x380e, (uint8_t)(frame_lines >> 8)) &&
		     sensor_reg8(0x380f, (uint8_t)(frame_lines & 0xffu)) &&
		     sensor_reg8(0x3500, (uint8_t)((lines >> 16) & 0x0fu)) &&
		     sensor_reg8(0x3501, (uint8_t)((lines >> 8) & 0xffu)) &&
		     sensor_reg8(0x3502, (uint8_t)(lines & 0xffu)) &&
		     sensor_reg8(0x3540, (uint8_t)((lines >> 16) & 0x0fu)) &&
		     sensor_reg8(0x3541, (uint8_t)((lines >> 8) & 0xffu)) &&
		     sensor_reg8(0x3542, (uint8_t)(lines & 0xffu)) &&
		     sensor_reg8(0x3508, (uint8_t)((g >> 8) & 0x1fu)) &&
		     sensor_reg8(0x3509, (uint8_t)(g & 0xffu)) &&
		     sensor_reg8(0x3548, (uint8_t)((g >> 8) & 0x1fu)) &&
		     sensor_reg8(0x3549, (uint8_t)(g & 0xffu)) &&
		     sensor_table("holdoff", false);
	}
	if (!ok) {
		mark_fault("exposure register write failed");
	}
	return ok;
}

/* ---- apps_smmu (0x15000000) Stage-1 页表映射 (SID 0x800, mask 0x20, expanded_memory) --------------- */

#define FRAME_IOVA_BASE         0x40000000ull
#define SMMU_SCR0               0x000u
#define SMMU_IDR0               0x020u
#define SMMU_IDR1               0x024u
#define SMMU_SGFSR              0x048u
#define SMMU_SGFSYNR1           0x054u
#define SMMU_SMR(n)             (0x800u + 4u * (n))
#define SMMU_S2CR(n)            (0xc00u + 4u * (n))
#define SMMU_CBAR(n)            (4u * (n))
#define SMMU_CBA2R(n)           (0x800u + 4u * (n))
#define SMMU_CBAR_STAGE1        ((1u << 16) | (3u << 8) | (0xfu << 12))
#define SMMU_CB_SCTLR           0x000u
#define SMMU_CB_TCR2            0x010u
#define SMMU_CB_TTBR0           0x020u
#define SMMU_CB_TTBR1           0x028u
#define SMMU_CB_TCR             0x030u
#define SMMU_CB_MAIR0           0x038u
#define SMMU_CB_MAIR1           0x03cu
#define SMMU_CB_FSR             0x058u
#define SMMU_CB_FAR             0x060u
#define SMMU_CB_FSYNR0          0x068u
#define SMMU_CB_TLBIASID        0x610u
#define SMMU_CB_TLBSYNC         0x7f0u
#define SMMU_CB_TLBSTATUS       0x7f4u
#define SMMU_SCTLR_ON           ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12))
#define SMMU_TCR_39BITS         (25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23))
#define SMMU_TCR2_VAL           (1u | (1u << 4) | (7u << 15))
#define SMMU_MAIR0_VAL          0xf404ff44u
#define SMMU_FSR_ALL            0xc00001feu
#define CAM_PTE_ATTR            (3ull | (1ull << 6) | (2ull << 8) | (1ull << 10) | (1ull << 11))
#define IFE_STREAM_ID           0x800u
#define IFE_STREAM_MASK         0x020u

static vm_offset_t smmu_gr1, smmu_cb, page_tables;
static uint64_t page_tables_bytes;
static uint32_t smmu_slot = ~0u, smmu_bank = ~0u, smmu_old_smr, smmu_old_s2cr, smmu_page_sz, smmu_num_pages;
static bool smmu_active;

static bool
smmu_up(vm_offset_t buf_va, uint64_t buf_bytes)
{
	bool used_cb[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts;
	uint32_t thirds = (uint32_t)((buf_bytes + 0x1fffffull) >> 21);
	uint32_t pages = (uint32_t)(buf_bytes >> 12);
	uint64_t *l1, *l2, ttbr0;

	lck_mtx_lock(&hakios_smmu_lock);
	scr0 = rd(smmu + SMMU_SCR0);
	idr0 = rd(smmu + SMMU_IDR0);
	idr1 = rd(smmu + SMMU_IDR1);
	matches = idr0 & 0xffu;
	contexts = idr1 & 0xffu;
	smmu_page_sz = (idr1 >> 31) ? 0x10000u : 0x1000u;
	smmu_num_pages = 2u << ((idr1 >> 28) & 7u);
	bool wide = (scr0 & (1u << 3)) != 0;

	/* 避开尾部 contexts-4..contexts-1（供 UFS / IPA bypass 等使用） */
	uint32_t max_usable_cb = contexts > 4u ? contexts - 4u : contexts;
	smmu_slot = ~0u;
	smmu_bank = ~0u;

	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00u; n++) {
		uint32_t smr = rd(smmu + SMMU_SMR(n));
		uint32_t s2cr = rd(smmu + SMMU_S2CR(n));
		bool valid = wide ? ((s2cr & (1u << 10)) != 0) : ((smr & 0x80000000u) != 0);

		if (valid) {
			used_cb[s2cr & 0xffu] = true;
			if ((((smr & 0x7fffu) ^ IFE_STREAM_ID) & ~(((smr >> 16) & 0x7fffu) | IFE_STREAM_MASK)) == 0) {
				lck_mtx_unlock(&hakios_smmu_lock);
				say("camera: SMMU SMR %u (%#x) already claims IFE stream\n", n, smr);
				return false;
			}
		} else if (smmu_slot == ~0u && n >= 8u) {
			/* 选 >=8 的空闲 SMR 槽位，避免与早期驱动争抢 */
			smmu_slot = n;
			smmu_old_smr = smr;
			smmu_old_s2cr = s2cr;
		}
	}
	if (smmu_slot == ~0u) {
		for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00u; n++) {
			uint32_t smr = rd(smmu + SMMU_SMR(n));
			uint32_t s2cr = rd(smmu + SMMU_S2CR(n));
			bool valid = wide ? ((s2cr & (1u << 10)) != 0) : ((smr & 0x80000000u) != 0);
			if (!valid) {
				smmu_slot = n;
				smmu_old_smr = smr;
				smmu_old_s2cr = s2cr;
				break;
			}
		}
	}

	if (smmu_gr1 == 0) {
		smmu_gr1 = ml_io_map(SMMU_PHYS + smmu_page_sz, 0x1000);
	}
	for (uint32_t c = 4; c < max_usable_cb; c++) {
		if (!used_cb[c]) {
			vm_offset_t cand = ml_io_map(SMMU_PHYS + (uint64_t)(smmu_num_pages + c) * smmu_page_sz, 0x1000);
			if (cand != 0 && (rd(cand + SMMU_CB_SCTLR) & 1u) == 0) {
				smmu_bank = c;
				smmu_cb = cand;
				break;
			}
		}
	}
	if (smmu_slot == ~0u || smmu_bank == ~0u || smmu_cb == 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		mark_fault("no free SMMU SMR/CB");
		return false;
	}

	page_tables_bytes = (uint64_t)(2u + thirds) * 4096ull;
	if (kmem_alloc(kernel_map, &page_tables, page_tables_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		lck_mtx_unlock(&hakios_smmu_lock);
		page_tables = 0;
		mark_fault("SMMU page table alloc failed");
		return false;
	}

	l1 = (uint64_t *)page_tables;
	l2 = (uint64_t *)(page_tables + 4096);
	l1[(FRAME_IOVA_BASE >> 30) & 0x1ffu] = kvtophys((vm_offset_t)l2) | 3ull;
	for (uint32_t t = 0; t < thirds; t++) {
		uint64_t *l3 = (uint64_t *)(page_tables + (2u + t) * 4096ull);
		l2[((FRAME_IOVA_BASE >> 21) & 0x1ffu) + t] = kvtophys((vm_offset_t)l3) | 3ull;
		for (uint32_t p = 0; p < 512u && t * 512u + p < pages; p++) {
			l3[p] = kvtophys(buf_va + 4096ull * (t * 512u + p)) | CAM_PTE_ATTR;
		}
	}
	for (vm_offset_t line = page_tables; line < page_tables + page_tables_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");

	ttbr0 = kvtophys(page_tables) | ((uint64_t)smmu_bank << 48);
	wr(smmu_cb + SMMU_CB_SCTLR, 0);
	wr(smmu_gr1 + SMMU_CBA2R(smmu_bank), 1u);
	wr(smmu_gr1 + SMMU_CBAR(smmu_bank), SMMU_CBAR_STAGE1);
	wr(smmu_cb + SMMU_CB_TCR2, SMMU_TCR2_VAL);
	wr(smmu_cb + SMMU_CB_TCR, SMMU_TCR_39BITS);
	wr(smmu_cb + SMMU_CB_TTBR0, (uint32_t)ttbr0);
	wr(smmu_cb + SMMU_CB_TTBR0 + 4, (uint32_t)(ttbr0 >> 32));
	wr(smmu_cb + SMMU_CB_TTBR1, 0);
	wr(smmu_cb + SMMU_CB_TTBR1 + 4, 0);
	wr(smmu_cb + SMMU_CB_MAIR0, SMMU_MAIR0_VAL);
	wr(smmu_cb + SMMU_CB_MAIR1, 0);
	wr(smmu_cb + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(smmu_cb + SMMU_CB_TLBIASID, smmu_bank);
	wr(smmu_cb + SMMU_CB_TLBSYNC, 1u);
	for (unsigned w = 0; (rd(smmu_cb + SMMU_CB_TLBSTATUS) & 1u) != 0 && w < 1000; w++) {
		spin_us(10);
	}
	wr(smmu_cb + SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	wr(smmu + SMMU_S2CR(smmu_slot), smmu_bank | (wide ? (1u << 10) : 0u));
	wr(smmu + SMMU_SMR(smmu_slot), 0x80000000u | (IFE_STREAM_MASK << 16) | IFE_STREAM_ID);
	smmu_active = true;
	lck_mtx_unlock(&hakios_smmu_lock);
	say("camera: apps_smmu bank=%u slot=%u mapped %llu KB @ IOVA %#llx\n",
	    smmu_bank, smmu_slot, buf_bytes >> 10, FRAME_IOVA_BASE);
	return true;
}

static void
smmu_check_faults(void)
{
	if (!smmu_active || smmu_cb == 0) {
		return;
	}
	uint32_t fsr = rd(smmu_cb + SMMU_CB_FSR);
	uint32_t gfsr = rd(smmu + SMMU_SGFSR);
	if ((fsr & SMMU_FSR_ALL) != 0 || gfsr != 0) {
		uint64_t far = ((uint64_t)rd(smmu_cb + SMMU_CB_FAR + 4) << 32) | rd(smmu_cb + SMMU_CB_FAR);
		say("camera: SMMU FAULT cb=%u fsr=%#x far=%#llx fsynr=%#x gfsr=%#x gsynr=%#x\n",
		    smmu_bank, fsr, far, rd(smmu_cb + SMMU_CB_FSYNR0), gfsr, rd(smmu + SMMU_SGFSYNR1));
	}
}

static void
smmu_down(void)
{
	if (!smmu_active) {
		return;
	}
	smmu_check_faults();
	if (!cam_leaving) {
		lck_mtx_lock(&hakios_smmu_lock);
	}
	if (smmu_slot != ~0u) {
		wr(smmu + SMMU_SMR(smmu_slot), smmu_old_smr);
		wr(smmu + SMMU_S2CR(smmu_slot), smmu_old_s2cr);
	}
	if (smmu_cb != 0) {
		wr(smmu_cb + SMMU_CB_SCTLR, 0);
		wr(smmu_cb + SMMU_CB_TLBIASID, smmu_bank);
		wr(smmu_cb + SMMU_CB_TLBSYNC, 1u);
	}
	if (!cam_leaving) {
		lck_mtx_unlock(&hakios_smmu_lock);
	}
	if (!cam_leaving && page_tables != 0) {
		kmem_free(kernel_map, page_tables, page_tables_bytes);
		page_tables = 0;
		page_tables_bytes = 0;
	}
	smmu_active = false;
	smmu_slot = ~0u;
	smmu_bank = ~0u;
}

/* ---- CSIPHY v2.1.2 (CSIPHY2=0x0ace8000 C-PHY / CSIPHY4=0x0acec000 D-PHY) --------------------------- */

struct phy_reg_op {
	uint16_t reg;
	uint16_t val;
	uint16_t delay_us;
	uint8_t  param;
};

/* csiphy_2ph_v2_1_2_reg (103 项，从 camera.ko 精确提取) */
static const struct phy_reg_op csiphy_dphy_v212[] = {
	{0x0e94,0x00,0,0}, {0x0ea0,0x00,0,0}, {0x0e90,0x0f,0,0}, {0x0e98,0x08,0,0}, {0x0e94,0x07,1,0},
	{0x0094,0x00,0,0}, {0x00a0,0x00,0,0}, {0x0090,0x0f,0,0}, {0x0098,0x08,0,0}, {0x0094,0x07,1,0},
	{0x0494,0x00,0,0}, {0x04a0,0x00,0,0}, {0x0490,0x0f,0,0}, {0x0498,0x08,0,0}, {0x0494,0x07,1,0},
	{0x0894,0x00,0,0}, {0x08a0,0x00,0,0}, {0x0890,0x0f,0,0}, {0x0898,0x08,0,0}, {0x0894,0x07,1,0},
	{0x0c94,0x00,0,0}, {0x0ca0,0x00,0,0}, {0x0c90,0x0f,0,0}, {0x0c98,0x08,0,0}, {0x0c94,0x07,1,0},
	{0x0e30,0x00,0,0}, {0x0e28,0x04,0,0}, {0x0e00,0x80,0,0}, {0x0e0c,0xff,0,0}, {0x0e38,0x1f,0,0},
	{0x0e2c,0x01,0,0}, {0x0e34,0x0f,0,0}, {0x0e1c,0x0a,0,0}, {0x0e14,0x60,0,0}, {0x0e3c,0xb8,0,0},
	{0x0e04,0x0c,0,0}, {0x0e20,0x00,0,0}, {0x0e08,0x10,0,2}, {0x0e10,0x52,0,0},
	{0x0030,0x00,0,0}, {0x0000,0x8e,0,0}, {0x0038,0xfe,0,0}, {0x002c,0x01,0,0}, {0x0034,0x0f,0,0},
	{0x001c,0x0a,0,0}, {0x0014,0x60,0,0}, {0x003c,0xb8,0,0}, {0x0004,0x0c,0,0}, {0x0020,0x00,0,0},
	{0x0008,0x10,0,2}, {0x0010,0x52,0,0},
	{0x0430,0x00,0,0}, {0x0400,0x8e,0,0}, {0x0438,0xfe,0,0}, {0x042c,0x01,0,0}, {0x0434,0x0f,0,0},
	{0x041c,0x0a,0,0}, {0x0414,0x60,0,0}, {0x043c,0xb8,0,0}, {0x0404,0x0c,0,0}, {0x0420,0x00,0,0},
	{0x0408,0x10,0,2}, {0x0410,0x52,0,0},
	{0x0830,0x00,0,0}, {0x0800,0x8e,0,0}, {0x0838,0xfe,0,0}, {0x082c,0x01,0,0}, {0x0834,0x0f,0,0},
	{0x081c,0x0a,0,0}, {0x0814,0x60,0,0}, {0x083c,0xb8,0,0}, {0x0804,0x0c,0,0}, {0x0820,0x00,0,0},
	{0x0808,0x10,0,2}, {0x0810,0x52,0,0},
	{0x0c30,0x00,0,0}, {0x0c00,0x8e,0,0}, {0x0c38,0xfe,0,0}, {0x0c2c,0x01,0,0}, {0x0c34,0x0f,0,0},
	{0x0c1c,0x0a,0,0}, {0x0c14,0x60,0,0}, {0x0c3c,0xb8,0,0}, {0x0c04,0x0c,0,0}, {0x0c20,0x00,0,0},
	{0x0c08,0x10,0,2}, {0x0c10,0x52,0,0},
	{0x0094,0xd7,0,6}, {0x005c,0x04,0,6}, {0x0060,0xbd,0,6}, {0x0064,0x7f,0,6},
	{0x0494,0xd7,0,6}, {0x045c,0x04,0,6}, {0x0460,0xbd,0,6}, {0x0464,0x7f,0,6},
	{0x0894,0xd7,0,6}, {0x085c,0x04,0,6}, {0x0860,0xbd,0,6}, {0x0864,0x7f,0,6},
	{0x0c94,0xd7,0,6}, {0x0c5c,0x04,0,6}, {0x0c60,0xbd,0,6}, {0x0c64,0x7f,0,6},
};

/* csiphy_3ph_v2_1_2_reg (69 项，从 camera.ko 精确提取) */
static const struct phy_reg_op csiphy_cphy_v212[] = {
	{0x02f4,0x00,0,0}, {0x02f8,0x00,0,0}, {0x02fc,0x00,0,0}, {0x02f0,0xef,3,0},
	{0x06f4,0x00,0,0}, {0x06f8,0x00,0,0}, {0x06fc,0x00,0,0}, {0x06f0,0xef,3,0},
	{0x0af4,0x00,0,0}, {0x0af8,0x00,0,0}, {0x0afc,0x00,0,0}, {0x0af0,0xef,3,0},
	{0x0204,0x00,0,0}, {0x02e4,0x00,0,0}, {0x02e8,0x7f,0,0}, {0x02ec,0x7f,0,0},
	{0x0218,0x3e,0,0}, {0x021c,0x41,0,0}, {0x0220,0x41,0,0}, {0x0224,0x7f,0,0},
	{0x0228,0x00,0,0}, {0x022c,0x00,0,0}, {0x0264,0x01,0,0}, {0x0244,0xb2,0,0},
	{0x0310,0x35,0,0}, {0x02bc,0xd0,0,0}, {0x0254,0x00,0,0}, {0x0240,0x00,0,0},
	{0x0260,0xa8,0,0}, {0x0284,0x00,0,0}, {0x0290,0x02,0,0},
	{0x0604,0x00,0,0}, {0x06e4,0x00,0,0}, {0x06e8,0x7f,0,0}, {0x06ec,0x7f,0,0},
	{0x0618,0x3e,0,0}, {0x061c,0x41,0,0}, {0x0620,0x41,0,0}, {0x0624,0x7f,0,0},
	{0x0628,0x00,0,0}, {0x062c,0x00,0,0}, {0x0664,0x01,0,0}, {0x0644,0xb2,0,0},
	{0x0710,0x35,0,0}, {0x06bc,0xd0,0,0}, {0x0654,0x00,0,0}, {0x0640,0x00,0,0},
	{0x0660,0xa8,0,0}, {0x0684,0x00,0,0}, {0x0690,0x02,0,0},
	{0x0a04,0x00,0,0}, {0x0ae4,0x00,0,0}, {0x0ae8,0x7f,0,0}, {0x0aec,0x7f,0,0},
	{0x0a18,0x3e,0,0}, {0x0a1c,0x41,0,0}, {0x0a20,0x41,0,0}, {0x0a24,0x7f,0,0},
	{0x0a28,0x00,0,0}, {0x0a2c,0x00,0,0}, {0x0a64,0x01,0,0}, {0x0a44,0xb2,0,0},
	{0x0b10,0x35,0,0}, {0x0abc,0xd0,0,0}, {0x0a54,0x00,0,0}, {0x0a40,0x00,0,0},
	{0x0a60,0xa8,0,0}, {0x0a84,0x00,0,0}, {0x0a90,0x02,0,0},
};

/* data_rate_settings_2_1_2 完整 28 档 C-PHY 速率表 */
static const struct {
	uint64_t bw;
	uint8_t  r278, r270, r274;
} cphy_rates_v212[28] = {
	{   228000000ull, 0x58, 0x00, 0x03 }, {   456000000ull, 0x58, 0x00, 0x03 },
	{   684000000ull, 0x58, 0x00, 0x03 }, {   798000000ull, 0x58, 0x00, 0x03 },
	{   912000000ull, 0x58, 0x00, 0x03 }, {  1140000000ull, 0x58, 0x00, 0x03 },
	{  1368000000ull, 0x58, 0x00, 0x03 }, {  1596000000ull, 0x58, 0x00, 0x03 },
	{  1824000000ull, 0x58, 0x00, 0x03 }, {  2052000000ull, 0x58, 0x00, 0x03 },
	{  2280000000ull, 0x58, 0x00, 0x03 }, {  2736000000ull, 0x45, 0x00, 0x03 },
	{  3420000000ull, 0x45, 0x00, 0x03 }, {  3876000000ull, 0x2e, 0x00, 0x03 },
	{  4560000000ull, 0x2e, 0x00, 0x03 }, {  4788000000ull, 0x20, 0x00, 0x03 },
	{  5358000000ull, 0x20, 0x00, 0x03 }, {  5700000000ull, 0x20, 0x00, 0x03 },
	{  5928000000ull, 0x17, 0x01, 0x00 }, {  6384000000ull, 0x17, 0x01, 0x00 },
	{  6840000000ull, 0x17, 0x01, 0x00 }, {  7524000000ull, 0x10, 0x01, 0x00 },
	{  7980000000ull, 0x10, 0x01, 0x00 }, {  9120000000ull, 0x0c, 0x01, 0x00 },
	{ 10260000000ull, 0x06, 0x01, 0x00 }, { 11400000000ull, 0x02, 0x01, 0x00 },
	{ 12540000000ull, 0x00, 0x01, 0x00 }, { 13680000000ull, 0x00, 0x01, 0x00 },
};

static vm_offset_t csiphy;
static bool csiphy_running;

static bool
csiphy_up(unsigned lanes, bool cphy, uint32_t lane_assign, unsigned settle, uint64_t bits_per_lane)
{
	static const uint8_t irq_masks[11] = { 0xff, 0xff, 0xfb, 0xff, 0x7f, 0xff, 0xff, 0xef, 0xff, 0xff, 0xff };
	uint32_t lane_enable = 0;

	for (unsigned l = 0; l < lanes; l++, lane_assign >>= 4) {
		unsigned n = lane_assign & 0xfu;
		if (n > (cphy ? 2u : 3u)) {
			mark_fault("invalid CSIPHY lane assign");
			return false;
		}
		lane_enable |= cphy ? (1u << (2u * n + 1u)) : ((1u << (2u * n)) | 0x80u);
	}

	/* 1. 进入复位 */
	wr(csiphy + 0x1014, 0);
	spin_us(5);
	wr(csiphy + 0x1000, 1u);
	spin_us(5);
	wr(csiphy + 0x1000, 0);
	csiphy_running = true;

	/* 2. Common 与 lane_enable */
	wr(csiphy + 0x1014, lane_enable);
	wr(csiphy + 0x1084, 0);
	wr(csiphy + 0x108c, 0);
	spin_us(2);
	wr(csiphy + 0x101c, 0x7au);
	wr(csiphy + 0x1018, 0x01u);

	/* 3. D-PHY 或 C-PHY 寄存器表 */
	if (!cphy) {
		for (unsigned i = 0; i < sizeof(csiphy_dphy_v212) / sizeof(csiphy_dphy_v212[0]); i++) {
			const struct phy_reg_op *op = &csiphy_dphy_v212[i];
			uint32_t v = op->val;
			if (op->param == 2) {
				v = settle & 0xffu;
			} else if (op->param == 6 && bits_per_lane < 1500000000ull) {
				continue;
			}
			wr(csiphy + op->reg, v);
			if (op->delay_us != 0) {
				spin_us(op->delay_us);
			}
		}
		/* 退出复位 (D-PHY) */
		wr(csiphy + 0x1000, 0x02u);
		spin_us(50);
	} else {
		for (unsigned i = 0; i < sizeof(csiphy_cphy_v212) / sizeof(csiphy_cphy_v212[0]); i++) {
			const struct phy_reg_op *op = &csiphy_cphy_v212[i];
			wr(csiphy + op->reg, op->val);
			if (op->delay_us != 0) {
				spin_us(op->delay_us);
			}
		}
		unsigned r = 0;
		while (r + 1 < 28 && bits_per_lane > cphy_rates_v212[r].bw) {
			r++;
		}
		for (unsigned t = 0; t < 3; t++) {
			uint32_t b = 0x400u * t;
			wr(csiphy + b + 0x268, 0xf1u);
			wr(csiphy + b + 0x294, 0x01u);
			wr(csiphy + b + 0x288, 0x20u);
			wr(csiphy + b + 0x278, cphy_rates_v212[r].r278);
			wr(csiphy + b + 0x26c, 0x3du);
			wr(csiphy + b + 0x28c, 0x30u);
			wr(csiphy + b + 0x270, cphy_rates_v212[r].r270);
			wr(csiphy + b + 0x274, cphy_rates_v212[r].r274);
		}
		spin_us(10);
		for (unsigned t = 0; t < 3; t++) {
			uint32_t b = 0x400u * t;
			wr(csiphy + b + 0x20c, settle & 0xffu);
			wr(csiphy + b + 0x208, (settle >> 8) & 0xffu);
			wr(csiphy + b + 0x210, 0x00u);
			wr(csiphy + b + 0x214, 0x00u);
		}
		/* 退出复位 (C-PHY, 3048us 稳定延时) */
		wr(csiphy + 0x1000, 0x0eu);
		wait_ms(4);
		say("camera: CSIPHY%u C-PHY rate row %u (<=%llu bps) for %llu bps\n",
		    hw->csiphy, r, cphy_rates_v212[r].bw, bits_per_lane);
	}

	/* 4. 清中断状态并锁存 */
	for (unsigned i = 0; i < 11; i++) {
		wr(csiphy + 0x102c + 4 * i, irq_masks[i]);
		wr(csiphy + 0x1058 + 4 * i, 0xffu);
	}
	wr(csiphy + 0x1028, 1u);
	wr(csiphy + 0x1028, 0);
	say("camera: CSIPHY%u up (%u %s, lane_en=%#x, settle=%u)\n",
	    hw->csiphy, lanes, cphy ? "C-PHY trios" : "D-PHY lanes", lane_enable, settle);
	return true;
}

static void
csiphy_down(void)
{
	if (!csiphy_running || csiphy == 0) {
		return;
	}
	wr(csiphy + 0x1014, 0);
	spin_us(5);
	wr(csiphy + 0x1018, 0);
	wr(csiphy + 0x101c, 0);
	wr(csiphy + 0x1000, 1u);
	spin_us(2);
	wr(csiphy + 0x1000, 0);
	csiphy_running = false;
}

/* ---- CSID_LITE0 780 (+0x000) 与 IFE_LITE0 780 (+0x1000) -------------------------------------------- */

#define RAW10_DT                0x2bu
#define RAW10_STRIDE(w)         ((((w) * 10u / 8u) + 15u) & ~15u)

/* CSID_LITE0 780 寄存器偏移 (基于 0x0acca000, 严格对齐 camera.ko cam_ife_csid_lite_780_*_reg_info) */
#define CSID_HW_VERSION         0x000u
#define CSID_RST_CFG            0x00cu
#define CSID_RST_CMD            0x010u
#define CSID_IRQ_CMD            0x014u
#define CSID_RUP_AUP_MUP_CMD    0x018u          /* cmn_reg_info +0x14: CSID 780 RUP/AUP/MUP 锁存寄存器 */
#define CSID_TOP_IO_PATH_CFG0   0x020u          /* cmn_reg_info +0x1c: 0=内部 IFE_LITE0, 1=外部离线 SFE */
#define CSID_RDI0_RUP_AUP       0x00100010u     /* rdi_0_reg_info +0x1f4: bit 4 RDI0_RUP | bit 20 RDI0_AUP */
#define CSID_TOP_IRQ_STATUS     0x07cu
#define CSID_TOP_IRQ_MASK       0x080u
#define CSID_TOP_IRQ_CLEAR      0x084u
#define CSID_BUF_DONE_IRQ_STATUS 0x08cu         /* camera.ko cam_ife_csid_lite_780_buf_done_irq_reg_set: SM8550 IFE_LITE0 真正 BUF_DONE 状态 */
#define CSID_BUF_DONE_IRQ_MASK  0x090u          /* camera.ko cam_ife_csid_lite_780_buf_done_irq_reg_set: BUF_DONE 掩码 */
#define CSID_BUF_DONE_IRQ_CLEAR 0x094u          /* camera.ko cam_ife_csid_lite_780_buf_done_irq_reg_set: BUF_DONE 清除 (配合 CSID_IRQ_CMD=1) */
#define CSID_RX_IRQ_STATUS      0x09cu
#define CSID_RX_IRQ_MASK        0x0a0u
#define CSID_RX_IRQ_CLEAR       0x0a4u
#define CSID_RDI0_IRQ_STATUS    0x0ecu
#define CSID_RDI0_IRQ_MASK      0x0f0u
#define CSID_RDI0_IRQ_CLEAR     0x0f4u
#define CSID_CSI2_RX_CFG0       0x200u
#define CSID_CSI2_RX_CFG1       0x204u
#define CSID_CSI2_RX_TOTAL_PKTS 0x240u
#define CSID_RDI0_CFG0          0x500u
#define CSID_RDI0_CTRL          0x504u
#define CSID_RDI0_CFG1          0x510u
#define CSID_RDI0_IRQ_SUB_CFG   0x514u
#define CSID_RDI0_STATUS        0x594u

/* IFE_LITE0 780 寄存器偏移 (基于 0x0acca000, 严格对齐 camera.ko vfe_lite78x_top_common_reg & top_irq_reg_set) */
#define IFE_HW_VERSION          0x1000u
#define IFE_GLOBAL_RESET        0x1014u         /* vfe_lite78x_top_common_reg +0x20: cam_vfe_top_reset (0x3f9f) */
#define IFE_TOP_IRQ_STATUS0     0x101cu         /* vfe_lite78x_top_irq_reg_set +0x08: status_reg_offset */
#define IFE_TOP_IRQ_STATUS1     0x1020u         /* vfe_lite78x_top_irq_reg_set +0x20: status1_reg_offset (RDI0 SOF=0x4 / RUP=0x8) */
#define IFE_TOP_IRQ_MASK0       0x1024u         /* vfe_lite78x_top_irq_reg_set +0x00: mask_reg_offset */
#define IFE_TOP_IRQ_MASK1       0x1028u         /* vfe_lite78x_top_irq_reg_set +0x18: mask1_reg_offset */
#define IFE_TOP_IRQ_CLEAR0      0x102cu         /* vfe_lite78x_top_irq_reg_set +0x04: clear_reg_offset */
#define IFE_TOP_IRQ_CLEAR1      0x1030u         /* vfe_lite78x_top_irq_reg_set +0x1c: clear1_reg_offset */
#define IFE_IRQ_CMD             0x1034u
#define IFE_IRQ_GLOBAL_CLEAR    0x1038u
#define IFE_CORE_CFG            0x103cu
#define IFE_RDI0_TOP_EN         0x1040u         /* vfe_lite78x_top_common_reg +0x6c: cam_vfe_resource_start 0xbc7c4..0xbc7e4 必置位 |= 1 */
#define IFE_REG_UPDATE_CMD      0x1060u         /* vfe_lite78x_top_common_reg: 0x105c=IPP, 0x1060=RDI0 */
#define IFE_MODULE_CFG          0x1074u         /* vfe_lite78x_top_common_reg +0xd8: RDI 通路使能寄存器 */
#define IFE_RDI0_EN             0x3u            /* vfe_lite78x_rdi0_reg_data +0x1c: enable_mask=0x3 */
#define IFE_RDI0_SOF            (1u << 2)       /* vfe_lite78x_rdi0_reg_data: sof_irq_mask=0x4 */
#define IFE_RDI0_RUP            (1u << 0)

#define BUS_HW_VERSION          0x1200u
#define BUS_CGC_OVD             0x1208u         /* vfe_lite78x_bus_hw_info +0x04: cgc_override */
#define BUS_IRQ_MASK0           0x1218u
#define BUS_IRQ_CLEAR0          0x1220u
#define BUS_IRQ_STATUS0         0x1228u
#define BUS_IRQ_GLOBAL_CLEAR    0x1230u         /* vfe_lite78x_bus_hw_info +0x60: global_clear_offset (bitmask=0x1) */
#define BUS_COMP_CFG0           0x1234u         /* vfe_lite78x_bus_hw_info +0x10: comp_cfg_0 (cam_vfe_bus_ver3_start_wm 0xb4aa4 |= 1) */
#define BUS_CCIF_VIOLATION      0x1264u         /* vfe_lite78x_bus_hw_info +0x34 (cam_vfe_bus_ver3_err_irq_top_half 0xb5ed8) */
#define BUS_OVERFLOW_STATUS     0x1268u         /* vfe_lite78x_bus_hw_info +0x38: overflow_status */
#define BUS_IMG_SIZE_VIOLATION  0x1270u         /* vfe_lite78x_bus_hw_info +0x3c (cam_vfe_bus_ver3_err_irq_top_half 0xb5ef0) */
#define BUS_ADDR_SYNC_CFG       0x12d4u         /* vfe_lite78x_bus_hw_info +0x40: addr_sync_cfg */
#define BUS_ADDR_SYNC_FH        0x12d8u         /* vfe_lite78x_bus_hw_info +0x44: addr_sync_frame_header */
#define BUS_ADDR_NO_SYNC        0x12dcu         /* vfe_lite78x_bus_hw_info +0x48: cam_vfe_bus_ver3_start_wm 0xb4a24 写入 0xf/0xffffffff */
#define BUS_WM0_DONE            (1u << 8)       /* vfe_lite78x_bus_hw_info: RDI0 shift=8 */
#define BUS_COMP0_DONE          (1u << 0)       /* Composite Group 0 done */

#define WM0_CFG                 0x1400u
#define WM0_IMAGE_ADDR          0x1404u
#define WM0_FRAME_INCR          0x1408u
#define WM0_IMAGE_CFG0          0x140cu
#define WM0_IMAGE_CFG1          0x1410u
#define WM0_IMAGE_CFG2          0x1414u
#define WM0_PACKER_CFG          0x1418u
#define WM0_FRAMEDROP_PERIOD    0x1428u
#define WM0_FRAMEDROP_PATTERN   0x142cu
#define WM0_IRQ_SUB_PERIOD      0x1430u         /* vfe_lite78x_bus_hw_info wm_reg+44: 0x1430 */
#define WM0_IRQ_SUB_PATTERN     0x1434u         /* vfe_lite78x_bus_hw_info wm_reg+48: 0x1434 */
#define WM0_MMU_PREFETCH_CFG    0x1460u
#define WM0_MMU_PREFETCH_MAX    0x1464u
#define WM0_SYSTEM_CACHE_CFG    0x1468u
#define WM0_ADDR_CFG            0x1470u
#define WM0_STATUS0             0x1474u
#define WM0_STATUS1             0x1478u
#define WM0_FIFO_CNT            0x147cu
#define WM0_CURR_ADDR           0x1480u
#define WM0_BURST_LIMIT         0x1484u
#define WM0_CONSTRAINT_VIOL     0x148cu         /* vfe_lite78x_bus_hw_info wm_reg+0x70: constraint violation status */

static bool csid_running, ife_running;

static bool
csid_reset_780(void)
{
	wr(csid_ife + CSID_RX_IRQ_MASK, 0);
	wr(csid_ife + CSID_RDI0_IRQ_MASK, 0);
	wr(csid_ife + CSID_RX_IRQ_CLEAR, 0xfffffffu);
	wr(csid_ife + CSID_RDI0_IRQ_CLEAR, 0x7fffu);

	/* 先执行 SW 寄存器复位 (cfg=0x11, cmd=0x2)，再执行 HW 复位 (cfg=0x01, cmd=0x1) */
	for (unsigned step = 0; step < 2; step++) {
		wr(csid_ife + CSID_TOP_IRQ_MASK, 0x3u);
		wr(csid_ife + CSID_TOP_IRQ_CLEAR, 0xffffffffu);
		wr(csid_ife + CSID_IRQ_CMD, 1u);

		wr(csid_ife + CSID_RST_CFG, step == 0 ? 0x11u : 0x01u);
		wr(csid_ife + CSID_RST_CMD, step == 0 ? 0x02u : 0x01u);

		bool done = false;
		for (uint32_t us = 0; us <= 100000; us += 20) {
			if (rd(csid_ife + CSID_TOP_IRQ_STATUS) & 0x3u) {
				done = true;
				break;
			}
			spin_us(20);
		}
		wr(csid_ife + CSID_TOP_IRQ_CLEAR, 0xffffffffu);
		wr(csid_ife + CSID_IRQ_CMD, 1u);
		if (!done) {
			say("camera: CSID_LITE0 780 %s reset timeout (top_irq=%#x)\n",
			    step == 0 ? "sw" : "hw", rd(csid_ife + CSID_TOP_IRQ_STATUS));
			mark_fault("CSID_LITE0 reset timeout");
			return false;
		}
	}
	say("camera: CSID_LITE0 780 reset OK (csid_ver=%#x ife_ver=%#x bus_ver=%#x)\n",
	    rd(csid_ife + CSID_HW_VERSION), rd(csid_ife + IFE_HW_VERSION), rd(csid_ife + BUS_HW_VERSION));
	return true;
}

static bool
csid_config_780(unsigned phy, unsigned lanes, uint32_t lane_cfg, bool cphy)
{
	/*
	 * 原厂 camera.ko (cam_ife_csid_lite_780_csi2_reg_info + cam_ife_csid_ver2_start) 字节级映射：
	 *   CSI2_RX_CFG0 (0x200):
	 *     bits[2:0]   = lanes - 1
	 *     bits[19:4]  = lane_cfg << 4
	 *     bits[23:20] = (phy + 1) << 20  (CAM_ISP_IFE_IN_RES_PHY_n = n + 1; 0 为内部 TPG)
	 *     bit[24]     = cphy << 24       (in_port->lane_type: 1=C-PHY, 0=D-PHY)
	 *   CSI2_RX_CFG1 (0x204):
	 *     bit[0]=1 (misr/basic), bit[6]=1 (packet ECC correction); bit[8] 为扩展 VC 模式，标准 VC=0 置 0
	 *   RDI0_CFG0 (0x500, cmn_reg[+0x1b8]==1):
	 *     bits[21:16] = RAW10_DT (0x2b) << 16
	 *     bits[15:12] = 0xf << 12 (payload_only)
	 *     bits[9:8]   = 2 << 8    (timestamp_stb_sel)
	 *     bit[6]      = 1 << 6    (timestamp_en)
	 *   RDI0_CFG1 (0x510):
	 *     在 CSID 780 上 bit 6/7 为 DROP_V_EN/DROP_H_EN，payload_only 模式下必须置 0！
	 *   RUP_AUP_MUP_CMD (0x018):
	 *     必须写 0x00100010 (bit 4 RDI0_RUP | bit 20 RDI0_AUP) 锁存 RDI0 影子寄存器！
	 */
	uint32_t rx_cfg0 = (lanes - 1u) | (lane_cfg << 4) | (((phy + 1u) & 0xfu) << 20) | (cphy ? (1u << 24) : 0u);
	uint32_t rx_cfg1 = (1u << 6) | 1u;
	uint32_t rdi_cfg0 = (RAW10_DT << 16) | (0xfu << 12) | (2u << 8) | (1u << 6);

	/* 确保输出通路路由至内部 IFE_LITE0 (TOP_IO_PATH_CFG0 = 0；置 1 会切往未开启的离线 SFE！) */
	wr(csid_ife + CSID_TOP_IO_PATH_CFG0, 0u);
	wr(csid_ife + CSID_CSI2_RX_CFG0, rx_cfg0);
	wr(csid_ife + CSID_CSI2_RX_CFG1, rx_cfg1);

	/* RDI0_CFG0 -> RDI0_CFG1=0 -> 使能 RDI0_CFG0 bit 31 -> 0x514=0x9 (camera.ko 0x8419c) -> 使能 CSID BUF_DONE (0x0090) -> RUP/AUP -> RDI0_CTRL=1 */
	wr(csid_ife + CSID_RDI0_CTRL, 0);
	wr(csid_ife + CSID_RDI0_CFG0, rdi_cfg0);
	wr(csid_ife + CSID_RDI0_CFG1, 0);
	wr(csid_ife + CSID_RDI0_CFG0, rdi_cfg0 | (1u << 31));
	wr(csid_ife + CSID_RDI0_IRQ_SUB_CFG, 0x9u);
	wr(csid_ife + CSID_BUF_DONE_IRQ_CLEAR, 0xffffffffu);
	wr(csid_ife + CSID_IRQ_CMD, 1u);
	wr(csid_ife + CSID_BUF_DONE_IRQ_MASK, 0xffffffffu);
	wr(csid_ife + CSID_RUP_AUP_MUP_CMD, CSID_RDI0_RUP_AUP);
	wr(csid_ife + CSID_RDI0_IRQ_MASK, 0x7eu);
	wr(csid_ife + CSID_RDI0_CTRL, 1u);      /* 在帧边界恢复接收 */
	csid_running = true;
	say("camera: CSID_LITE0 780 configured (phy=%u->sel=%u, rx_cfg0=%#x, rdi_cfg0=%#x, r514=0x9)\n",
	    phy, phy + 1u, rx_cfg0, rdi_cfg0 | (1u << 31));
	return true;
}

static bool
ife_config_780(uint64_t first_iova, uint32_t stride, uint64_t frame_incr_bytes)
{
	/* 0. 先对 IFE_LITE0 780 执行干净硬件复位 (对齐 camera.ko cam_vfe_top_reset 0xc1054: 0x1014 <- 0x3f9f) */
	wr(csid_ife + IFE_TOP_IRQ_MASK0, 0x80000000u);
	wr(csid_ife + IFE_TOP_IRQ_MASK1, 0u);
	wr(csid_ife + IFE_TOP_IRQ_CLEAR0, 0xffffffffu);
	wr(csid_ife + IFE_TOP_IRQ_CLEAR1, 0xffffffffu);
	wr(csid_ife + IFE_IRQ_CMD, 1u);
	wr(csid_ife + IFE_IRQ_GLOBAL_CLEAR, 1u);
	wr(csid_ife + IFE_GLOBAL_RESET, 0x3f9fu);
	for (unsigned us = 0; us <= 20000; us += 20) {
		if (rd(csid_ife + IFE_TOP_IRQ_STATUS0) & 0x80000000u) {
			break;
		}
		spin_us(20);
	}

	/* 1. 开启 IFE_LITE0 780 RDI0 通路模块 (camera.ko cam_vfe_resource_start 0xbc77c/0xbc7e4: 0x1074=0x3, 0x1040|=0x1) */
	wr(csid_ife + IFE_MODULE_CFG, IFE_RDI0_EN);
	wr(csid_ife + IFE_RDI0_TOP_EN, rd(csid_ife + IFE_RDI0_TOP_EN) | 1u);

	/* 2. 清空并使能 IFE_LITE0 TOP IRQ0 + IRQ1 全部中断 (RDI0 SOF=0x4 / RUP=0x8 位于 IRQ1 0x1020) */
	wr(csid_ife + IFE_TOP_IRQ_MASK0, 0xffffffffu);
	wr(csid_ife + IFE_TOP_IRQ_MASK1, 0xffffffffu);
	wr(csid_ife + IFE_TOP_IRQ_CLEAR0, 0xffffffffu);
	wr(csid_ife + IFE_TOP_IRQ_CLEAR1, 0xffffffffu);
	wr(csid_ife + IFE_IRQ_CMD, 1u);
	wr(csid_ife + IFE_IRQ_GLOBAL_CLEAR, 1u);

	/*
	 * 3. Bus v3 同步配置 (严格对齐 camera.ko vfe_lite78x_bus_hw_info + cam_vfe_bus_ver3_start_wm 0xb4a24..0xb4b7c):
	 *    - BUS_CGC_OVD = 0x1208, BUS_IRQ_GLOBAL_CLEAR = 0x1230 (写 1 提交 BUS_IRQ_CLEAR0)
	 *    - BUS_ADDR_NO_SYNC (0x12dc) = 0xf，BUS_COMP_CFG0 (0x1234) |= 1
	 */
	wr(csid_ife + BUS_CGC_OVD, 0u);
	wr(csid_ife + BUS_ADDR_SYNC_CFG, 0u);
	wr(csid_ife + BUS_ADDR_SYNC_FH, 0u);
	wr(csid_ife + BUS_ADDR_NO_SYNC, 0xfu);
	wr(csid_ife + BUS_COMP_CFG0, rd(csid_ife + BUS_COMP_CFG0) | 1u);
	wr(csid_ife + BUS_IRQ_CLEAR0, 0xffffffffu);
	wr(csid_ife + 0x1224u, 0xffffffffu);
	wr(csid_ife + BUS_IRQ_GLOBAL_CLEAR, 1u);
	wr(csid_ife + BUS_IRQ_MASK0, 0xffffffffu);
	wr(csid_ife + 0x121cu, 0xffffffffu);

	/*
	 * 配置 WM0 (严格对齐 camera.ko cam_vfe_bus_ver3_acquire_vfe_out 0xaf228 + start_wm 0xb4a48..0xb4b7c + process_cmd 0xb2d2c):
	 *   - RDI0 MIPI_RAW10 frame-based (WM0_CFG = 0x10001) 模式下：
	 *       WM0_IMAGE_CFG0 (0x140c) = 0x0000ffff, WM0_IMAGE_CFG2 (0x1414) = 0x0000ffff
	 *       WM0_FRAME_INCR (0x1408) = 0 (单帧逐帧更新地址，非 HFR batch)
	 *       先写 WM0_CFG = 0x10001，再写 WM0_BURST_LIMIT (0x1484) = 0xb00 (0xb4b04 -> 0xb4b1c)
	 */
	(void)stride;
	(void)frame_incr_bytes;
	wr(csid_ife + WM0_CFG, 0);
	wr(csid_ife + WM0_IMAGE_CFG0, 0x0000ffffu);
	wr(csid_ife + WM0_IMAGE_CFG1, 0);
	wr(csid_ife + WM0_IMAGE_CFG2, 0x0000ffffu);
	wr(csid_ife + WM0_PACKER_CFG, 0);
	wr(csid_ife + WM0_FRAMEDROP_PERIOD, 0);
	wr(csid_ife + WM0_FRAMEDROP_PATTERN, 1u);
	wr(csid_ife + WM0_IRQ_SUB_PERIOD, 0);
	wr(csid_ife + WM0_IRQ_SUB_PATTERN, 1u);
	wr(csid_ife + WM0_MMU_PREFETCH_CFG, 1u);
	wr(csid_ife + WM0_MMU_PREFETCH_MAX, 0xffffffffu);
	wr(csid_ife + WM0_SYSTEM_CACHE_CFG, 0);
	wr(csid_ife + WM0_FRAME_INCR, 0u);
	wr(csid_ife + WM0_IMAGE_ADDR, (uint32_t)(first_iova >> 8));
	wr(csid_ife + WM0_ADDR_CFG, (uint32_t)(first_iova & 0xffu));
	wr(csid_ife + WM0_CFG, 0x10001u);       /* bit 16 Frame Based Mode | bit 0 Enable */
	wr(csid_ife + WM0_BURST_LIMIT, 0xb00u); /* cam_vfe_bus_ver3_start_wm 0xb4b1c */
	wr(csid_ife + IFE_REG_UPDATE_CMD, IFE_RDI0_RUP);
	ife_running = true;
	return true;
}

static void
show_hw_status(const char *when)
{
	say("camera: %s: csid top=%#x bd=%#x rx=%#x pkts=%u rdi0_irq=%#x rdi0_st=%#x | ife mod=%#x rdi_en=%#x top=%#x/%#x bus=%#x viol=%#x/%#x/%#x cons=%#x wm0=%#x/%#x fifo=%#x cur=%#x\n",
	    when,
	    rd(csid_ife + CSID_TOP_IRQ_STATUS),
	    rd(csid_ife + CSID_BUF_DONE_IRQ_STATUS),
	    rd(csid_ife + CSID_RX_IRQ_STATUS),
	    rd(csid_ife + CSID_CSI2_RX_TOTAL_PKTS),
	    rd(csid_ife + CSID_RDI0_IRQ_STATUS),
	    rd(csid_ife + CSID_RDI0_STATUS),
	    rd(csid_ife + IFE_MODULE_CFG),
	    rd(csid_ife + IFE_RDI0_TOP_EN),
	    rd(csid_ife + IFE_TOP_IRQ_STATUS0),
	    rd(csid_ife + IFE_TOP_IRQ_STATUS1),
	    rd(csid_ife + BUS_IRQ_STATUS0),
	    rd(csid_ife + BUS_CCIF_VIOLATION),
	    rd(csid_ife + BUS_OVERFLOW_STATUS),
	    rd(csid_ife + BUS_IMG_SIZE_VIOLATION),
	    rd(csid_ife + WM0_CONSTRAINT_VIOL),
	    rd(csid_ife + WM0_STATUS0),
	    rd(csid_ife + WM0_STATUS1),
	    rd(csid_ife + WM0_FIFO_CNT),
	    rd(csid_ife + WM0_CURR_ADDR));
}

static void
paths_down(void)
{
	if (csid_running) {
		wr(csid_ife + CSID_BUF_DONE_IRQ_MASK, 0);
		wr(csid_ife + CSID_RDI0_IRQ_MASK, 0);
		wr(csid_ife + CSID_RDI0_CTRL, 0);
		wr(csid_ife + CSID_RDI0_CFG0, rd(csid_ife + CSID_RDI0_CFG0) & ~(1u << 31));
		wr(csid_ife + CSID_RUP_AUP_MUP_CMD, CSID_RDI0_RUP_AUP);
		wr(csid_ife + CSID_CSI2_RX_CFG0, 0);
		csid_running = false;
	}
	if (ife_running) {
		wr(csid_ife + WM0_CFG, 0);
		wr(csid_ife + IFE_RDI0_TOP_EN, rd(csid_ife + IFE_RDI0_TOP_EN) & ~1u);
		wr(csid_ife + IFE_MODULE_CFG, 0);
		wr(csid_ife + IFE_REG_UPDATE_CMD, IFE_RDI0_RUP);
		spin_us(1000);
		ife_running = false;
	}
}

static bool
titan_up(void)
{
	if (csiphy_map[hw->csiphy] == 0) {
		csiphy_map[hw->csiphy] = ml_io_map(CSIPHY_PHYS(hw->csiphy), CSIPHY_SIZE);
	}
	csiphy = csiphy_map[hw->csiphy];
	if (!cam_top_gdsc_on()) {
		return false;
	}
	return pll0_up() && clocks_up();
}

static void
titan_down(void)
{
	paths_down();
	smmu_down();
	clocks_down();
	pll0_down();
}

/* ---- /dev/hakios-camera 会话流与字符设备 ------------------------------------------------------------ */

#define RING                    3
#define PLACE_SPARE             (256u << 10)
#define IDLE_MS                 1200u
#define FRAME_TIMEOUT_MS        2000u
#define EXPOSURE_MARGIN         40u
#define FRAME_LINES_MAX         0xfff0u

enum { PLACE_FREE, PLACE_WRITING, PLACE_READY, PLACE_READING };

static LCK_GRP_DECLARE(darwin_lck_grp, "hakios-fuxi-camera");
static LCK_MTX_DECLARE(darwin_lock, &darwin_lck_grp);
static LCK_MTX_DECLARE(keep_lock, &darwin_lck_grp);

static struct {
	uint8_t         state;
	uint64_t        sequence, time;
	uint32_t        exposure_lines, gain, frame_lines;
} place[RING];

static vm_offset_t ring;
static uint64_t ring_bytes, ring_place_bytes;
static uint32_t ring_frame_bytes;
static vm_offset_t keep_buf;
static uint64_t keep_bytes;

static const struct ctab_mode *darwin_mode;
static uint32_t darwin_mode_n, darwin_line_ns;
static volatile bool darwin_open, darwin_streaming, darwin_wanted;
static uint64_t darwin_last_read, darwin_given, darwin_frames_done, darwin_writes_late;
static unsigned darwin_readers;
static struct { uint32_t lines, gain, frame_lines; bool pending; uint32_t focus; bool focus_pending; } darwin_ask;
static struct { uint32_t lines, gain, frame_lines; uint64_t from; } darwin_now, darwin_next;
static volatile unsigned darwin_switch_to;
static uint32_t darwin_switch_mode;

static uint64_t
darwin_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
exposure_limits(uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t shortest = darwin_mode->frame_length;

	*gain = *gain < hw->gain_unity ? hw->gain_unity : (*gain > hw->gain_max ? hw->gain_max : *gain);
	*lines = *lines < 4u ? 4u : (*lines > FRAME_LINES_MAX - EXPOSURE_MARGIN ? FRAME_LINES_MAX - EXPOSURE_MARGIN : *lines);
	if (*frame_lines == 0) {
		*frame_lines = (*lines + EXPOSURE_MARGIN > shortest) ? (*lines + EXPOSURE_MARGIN) : shortest;
	}
	*frame_lines = *frame_lines < shortest ? shortest : (*frame_lines > FRAME_LINES_MAX ? FRAME_LINES_MAX : *frame_lines);
	if (*lines > *frame_lines - EXPOSURE_MARGIN) {
		*lines = *frame_lines - EXPOSURE_MARGIN;
	}
}

static bool
ring_alloc(uint32_t frame_bytes)
{
	ring_frame_bytes = frame_bytes;
	ring_place_bytes = round_page(frame_bytes) + PLACE_SPARE;
	ring_bytes = (uint64_t)RING * ring_place_bytes;
	if (kmem_alloc(kernel_map, &ring, ring_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: failed to alloc ring (%llu KB)\n", ring_bytes >> 10);
		ring = 0;
		return false;
	}
	for (vm_offset_t line = ring; line < ring + ring_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	return true;
}

static void
ring_free(void)
{
	if (ring != 0) {
		kmem_free(kernel_map, ring, ring_bytes);
		ring = 0;
		ring_bytes = 0;
	}
}

static void
darwin_drain_readers(void)
{
	lck_mtx_lock(&darwin_lock);
	while (darwin_readers > 0) {
		(void)msleep(&darwin_readers, &darwin_lock, PZERO, "hakios-cam-drain", NULL);
	}
	lck_mtx_unlock(&darwin_lock);
}

static void
darwin_stop(const char *why)
{
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	darwin_drain_readers();

	if (sensor_powered) {
		(void)sensor_table("off", true);
		wait_ms(10);
		af_down();
	}
	csiphy_down();
	titan_down();
	power_down();
	ring_free();
	say("camera: %s stopped (%s): %llu frames captured, %llu read, %llu late\n",
	    hw->name, why, darwin_frames_done, darwin_given, darwin_writes_late);
}

static bool
darwin_start_hw(void)
{
	char res[12];
	uint32_t width = darwin_mode->width, height = darwin_mode->height;
	uint32_t stride = RAW10_STRIDE(width);
	uint32_t lanes = darwin_mode->lanes;
	uint32_t lane_cfg = ctab->lane_assign & ((1u << (4u * lanes)) - 1u);
	uint64_t rate = (uint64_t)darwin_mode->pixel_clock * 10ull / (lanes ? lanes : 1u);
	uint32_t lines, gain, frame_lines;

	snprintf(res, sizeof(res), "res%u", darwin_mode_n);
	if (!ring_alloc(stride * height)) {
		return false;
	}

	/* 若主模组表芯片 ID 不匹配且存在备用模组表（如 SEMCO vs SUNNY IMX800），自动切换一次 */
	if (!power_up() || !read_chip_id()) {
		if (!use_fallback_tab && hw->tab_fallback != NULL) {
			say("camera: retrying %s with fallback table %s\n", hw->name, hw->tab_fallback);
			power_down();
			session_fault = false;
			use_fallback_tab = true;
			if (!ctab_load() || !power_up() || !read_chip_id()) {
				return false;
			}
			darwin_mode = &ctab_modes[darwin_mode_n < ctab->modes ? darwin_mode_n : 0];
		} else {
			return false;
		}
	}

	/* preinit 已在 read_chip_id() 中执行，此处直接写 init 与分辨率表（避免 OV32C 切至主地址后再次写 0x18 NACK） */
	if (!sensor_table("init", false) || !sensor_table(res, false)) {
		return false;
	}

	if (!titan_up() ||
	    !smmu_up(ring, ring_bytes) ||
	    !csid_reset_780() ||
	    !ife_config_780(FRAME_IOVA_BASE, stride, ring_place_bytes) ||
	    !csid_config_780(hw->csiphy, lanes, lane_cfg, darwin_mode->cphy != 0) ||
	    !csiphy_up(lanes, darwin_mode->cphy != 0, ctab->lane_assign, darwin_mode->settle, rate)) {
		return false;
	}

	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = (i == 0) ? PLACE_WRITING : PLACE_FREE;
		place[i].sequence = 0;
	}
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	lck_mtx_unlock(&darwin_lock);

	exposure_limits(&lines, &gain, &frame_lines);
	darwin_now.lines = lines;
	darwin_now.gain = gain;
	darwin_now.frame_lines = frame_lines;
	darwin_next.from = 0;

	af_up();
	if (!sensor_table("on", false) || !exposure_write(lines, gain, frame_lines)) {
		return false;
	}
	say("camera: %s streaming %ux%u (stride=%u, lanes=%u, cphy=%u, rate=%llu)\n",
	    hw->name, width, height, stride, lanes, darwin_mode->cphy, rate);
	return true;
}

static void
darwin_session(void)
{
	int writing = 0, next = -1;
	uint64_t last_frame;

	session_fault = false;
	darwin_frames_done = 0;
	darwin_given = 0;
	darwin_writes_late = 0;

	if (!darwin_start_hw()) {
		darwin_stop("start failed");
		return;
	}

	last_frame = darwin_ms();
	bool first_sof = true;
	uint32_t sof_count = 0;
	next = -1;

	lck_mtx_lock(&darwin_lock);
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);

	while (!session_fault && darwin_open && darwin_switch_to == 0) {
		uint32_t top, csid_bd, bus, bus1;
		uint64_t now;
		const uint32_t done_mask = 0x0fffffffu;

		wait_ms(1);
		now = darwin_ms();
		top = rd(csid_ife + IFE_TOP_IRQ_STATUS1);
		csid_bd = rd(csid_ife + CSID_BUF_DONE_IRQ_STATUS);
		bus = rd(csid_ife + BUS_IRQ_STATUS0);
		bus1 = rd(csid_ife + 0x122cu);

		bool frame_done = (csid_bd != 0u) || ((bus & done_mask) != 0u) || (bus1 != 0u);
		if (!(top & IFE_RDI0_SOF) && !frame_done) {
			if (now - last_frame > FRAME_TIMEOUT_MS) {
				const uint8_t *p0 = (const uint8_t *)ring;
				const uint8_t *p1 = (const uint8_t *)(ring + ring_place_bytes);
				const uint8_t *pm = (const uint8_t *)(ring + (ring_frame_bytes / 2u));
				if (ring != 0) {
					__asm__ volatile ("dc ivac, %0\n\tdc ivac, %1\n\tdc ivac, %2\n\tdsb sy"
					    : : "r"(p0), "r"(p1), "r"(pm) : "memory");
				}
				say("camera: frame timeout diag: sof_count=%u csid_bd=%#x bus0=%#x bus1=%#x wm0_cfg=%#x cfg0=%#x cfg2=%#x comp0=%#x mem0=%02x%02x%02x%02x mem1=%02x%02x%02x%02x memM=%02x%02x%02x%02x\n",
				    sof_count, csid_bd, bus, bus1, rd(csid_ife + WM0_CFG), rd(csid_ife + WM0_IMAGE_CFG0),
				    rd(csid_ife + WM0_IMAGE_CFG2), rd(csid_ife + BUS_COMP_CFG0),
				    ring ? p0[0] : 0, ring ? p0[1] : 0, ring ? p0[2] : 0, ring ? p0[3] : 0,
				    ring ? p1[0] : 0, ring ? p1[1] : 0, ring ? p1[2] : 0, ring ? p1[3] : 0,
				    ring ? pm[0] : 0, ring ? pm[1] : 0, ring ? pm[2] : 0, ring ? pm[3] : 0);
				show_hw_status("frame timeout");
				smmu_check_faults();
				mark_fault("no frame within 2.0 s");
				break;
			}
			if (now - darwin_last_read > IDLE_MS) {
				break;
			}
			continue;
		}

		if (top & IFE_RDI0_SOF) {
			sof_count++;
			wr(csid_ife + IFE_TOP_IRQ_CLEAR1, top & (IFE_RDI0_SOF | 0x8u));
			wr(csid_ife + IFE_IRQ_CMD, 1u);
			wr(csid_ife + IFE_IRQ_GLOBAL_CLEAR, 1u);
		}
		if (frame_done) {
			if (csid_bd != 0u) {
				wr(csid_ife + CSID_BUF_DONE_IRQ_CLEAR, csid_bd);
				wr(csid_ife + CSID_IRQ_CMD, 1u);
			}
			if ((bus & done_mask) || bus1 != 0u) {
				if (bus & done_mask) {
					wr(csid_ife + BUS_IRQ_CLEAR0, bus & done_mask);
				}
				if (bus1 != 0u) {
					wr(csid_ife + 0x1224u, bus1);
				}
				wr(csid_ife + BUS_IRQ_GLOBAL_CLEAR, 1u);
			}
		}

		bool log_first_frame = false;
		lck_mtx_lock(&darwin_lock);
		if (frame_done) {
			last_frame = now;
			darwin_frames_done++;
			if (darwin_frames_done == 1) {
				log_first_frame = true;
			}
			if (darwin_next.from != 0 && darwin_frames_done >= darwin_next.from) {
				darwin_now = darwin_next;
				darwin_next.from = 0;
			}
			place[writing].state = PLACE_READY;
			place[writing].sequence = darwin_frames_done;
			place[writing].time = mach_absolute_time();
			place[writing].exposure_lines = darwin_now.lines;
			place[writing].gain = darwin_now.gain;
			place[writing].frame_lines = darwin_now.frame_lines;
		}
		if (top & IFE_RDI0_SOF) {
			if (first_sof) {
				first_sof = false;
				writing = 0;
			} else if (next >= 0) {
				writing = next;
				next = -1;
			} else {
				darwin_writes_late++;
			}
			place[writing].state = PLACE_WRITING;
			for (int i = 0; i < RING; i++) {
				int c = (writing + 1 + i) % RING;
				if (c != writing && place[c].state != PLACE_READING &&
				    (next < 0 || place[c].sequence < place[next].sequence)) {
					next = c;
				}
			}
			if (next >= 0) {
				uint64_t next_iova = FRAME_IOVA_BASE + (uint64_t)next * ring_place_bytes;
				wr(csid_ife + WM0_IMAGE_ADDR, (uint32_t)(next_iova >> 8));
				wr(csid_ife + WM0_ADDR_CFG, (uint32_t)(next_iova & 0xffu));
				wr(csid_ife + IFE_REG_UPDATE_CMD, IFE_RDI0_RUP);
				wr(csid_ife + CSID_RUP_AUP_MUP_CMD, CSID_RDI0_RUP_AUP);
			}
		}

		bool ask = frame_done && darwin_ask.pending;
		bool focus = frame_done && darwin_ask.focus_pending;
		uint32_t lines = darwin_ask.lines, gain = darwin_ask.gain;
		uint32_t frame_lines = darwin_ask.frame_lines, position = darwin_ask.focus;

		if (ask) {
			darwin_ask.pending = false;
		}
		if (focus) {
			darwin_ask.focus_pending = false;
		}
		lck_mtx_unlock(&darwin_lock);

		if (log_first_frame) {
			say("camera: %s first real MIPI frame captured! (%u bytes, csid_bd=%#x bus0=%#x bus1=%#x cur=%#x)\n",
			    hw->name, ring_frame_bytes, csid_bd, bus, bus1, rd(csid_ife + WM0_CURR_ADDR));
		}

		if (focus) {
			af_move(position);
		}
		if (frame_done) {
			wakeup(&darwin_frames_done);
		}
		if (ask) {
			exposure_limits(&lines, &gain, &frame_lines);
			if (lines != darwin_now.lines || gain != darwin_now.gain || frame_lines != darwin_now.frame_lines) {
				if (!exposure_write(lines, gain, frame_lines)) {
					break;
				}
				darwin_next.lines = lines;
				darwin_next.gain = gain;
				darwin_next.frame_lines = frame_lines;
				darwin_next.from = darwin_frames_done + 2;
			}
		}
		if (frame_done && (darwin_frames_done == 1 || darwin_frames_done == 30 || darwin_frames_done % 300 == 0)) {
			uint32_t fsr = rd(smmu_cb + SMMU_CB_FSR);
			if (fsr & SMMU_FSR_ALL) {
				smmu_check_faults();
				mark_fault("SMMU fault during stream");
				break;
			}
			if (darwin_frames_done == 1 || darwin_frames_done == 30) {
				show_hw_status("streaming");
			}
		}
	}

	darwin_stop(session_fault ? "fault" : !darwin_open ? "closed" : darwin_switch_to != 0 ? "sensor switch" : "idle");
}

static bool
darwin_select(unsigned index, uint32_t mode_n)
{
	select_sensor(index);
	if (!ctab_load()) {
		return false;
	}
	if (mode_n >= ctab->modes) {
		uint64_t best = 0;
		mode_n = 0;
		for (uint32_t m = 0; m < ctab->modes; m++) {
			const struct ctab_mode *o = &ctab_modes[m];
			uint64_t pixels = (uint64_t)o->width * o->height;
			if (o->width * 3 == o->height * 4 && o->fps_milli <= 31000 && pixels <= 13000000 &&
			    o->data_type == RAW10_DT && pixels > best) {
				best = pixels;
				mode_n = m;
			}
		}
	}
	darwin_mode_n = mode_n;
	darwin_mode = &ctab_modes[mode_n];
	if (darwin_mode->lanes < 1 || darwin_mode->lanes > (darwin_mode->cphy ? 3u : 4u) ||
	    darwin_mode->data_type != RAW10_DT || darwin_mode->width % 4 != 0 ||
	    darwin_mode->fps_milli == 0 || darwin_mode->frame_length <= EXPOSURE_MARGIN ||
	    darwin_mode->frame_length > FRAME_LINES_MAX || darwin_mode->width > 16384 || darwin_mode->height > 16384) {
		say("camera: invalid mode %u on %s\n", mode_n, hw->name);
		return false;
	}
	darwin_line_ns = (uint32_t)(1000000000000ull / ((uint64_t)darwin_mode->fps_milli * darwin_mode->frame_length));
	darwin_ask.lines = darwin_mode->frame_length - EXPOSURE_MARGIN;
	darwin_ask.gain = 4u * hw->gain_unity;
	darwin_ask.frame_lines = 0;
	say("camera: selected sensor %u (%s) mode %u: %ux%u @ %u.%03u fps\n",
	    hw_index, hw->name, mode_n, darwin_mode->width, darwin_mode->height,
	    darwin_mode->fps_milli / 1000, darwin_mode->fps_milli % 1000);
	return true;
}

/* ---- 字符设备文件操作 (/dev/hakios-camera) --------------------------------------------------------- */

static int
camdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&darwin_lock);
	darwin_open = true;
	session_fault = false;
	lck_mtx_unlock(&darwin_lock);
	return 0;
}

static int
camdev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&darwin_lock);
	darwin_open = false;
	darwin_wanted = false;
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_open);
	return 0;
}

static int
camdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f;
	uint64_t since = darwin_ms();
	int b = -1, error = 0;
	vm_offset_t at = 0;
	uint32_t frame_bytes = 0;

	lck_mtx_lock(&darwin_lock);
	darwin_last_read = darwin_ms();
	if (!darwin_streaming && !darwin_wanted) {
		darwin_wanted = true;
		wakeup(&darwin_open);
	}
	for (;;) {
		if (session_fault) {
			lck_mtx_unlock(&darwin_lock);
			return EIO;
		}
		b = -1;
		for (int i = 0; i < RING; i++) {
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given &&
			    (b < 0 || place[i].sequence > place[b].sequence)) {
				b = i;
			}
		}
		if (b >= 0) {
			break;
		}
		if (darwin_ms() - since > (darwin_streaming ? 3500u : 15000u)) {
			lck_mtx_unlock(&darwin_lock);
			return EAGAIN;
		}
		if (!darwin_streaming && !darwin_wanted) {
			darwin_wanted = true;
			wakeup(&darwin_open);
		}
		struct timespec ts = { 0, 50 * NSEC_PER_MSEC };
		error = msleep(&darwin_frames_done, &darwin_lock, PZERO | PCATCH, "hakios-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&darwin_lock);
			return error;
		}
		darwin_last_read = darwin_ms();
	}

	place[b].state = PLACE_READING;
	darwin_readers++;
	at = ring + (uint64_t)b * ring_place_bytes;
	frame_bytes = ring_frame_bytes;
	darwin_given = place[b].sequence;

	bzero(&f, sizeof(f));
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = darwin_mode->width;
	f.height = darwin_mode->height;
	f.stride = RAW10_STRIDE(darwin_mode->width);
	f.format = 1;
	f.bayer = hw->bayer;
	f.black = 64;
	f.sequence = place[b].sequence;
	f.time = place[b].time;
	f.exposure_lines = place[b].exposure_lines;
	f.line_ns = darwin_line_ns;
	f.gain = place[b].gain;
	f.gain_unity = hw->gain_unity;
	f.gain_max = hw->gain_max;
	f.frame_lines = place[b].frame_lines;
	f.frame_lines_min = darwin_mode->frame_length;
	f.frame_lines_max = FRAME_LINES_MAX;
	f.margin = EXPOSURE_MARGIN;
	f.sensor = hw_index;
	f.focus = af_position;
	lck_mtx_unlock(&darwin_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes, (uint64_t)uio_resid(uio));

		for (vm_offset_t line = at & ~63ul; line < at + n; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		error = uiomove((caddr_t)at, (int)n, uio);
		if (f.sequence <= 2 || f.sequence % 150 == 0) {
			const uint8_t *px = (const uint8_t *)at;
			say("camera: sensor %u (%s) frame %llu delivered (%u bytes, raw=%02x %02x %02x %02x %02x)\n",
			    f.sensor, hw->chip, f.sequence, n, px[0], px[1], px[2], px[3], px[4]);
		}
	}

	lck_mtx_lock(&darwin_lock);
	if (place[b].state == PLACE_READING) {
		place[b].state = PLACE_READY;
	}
	darwin_last_read = darwin_ms();
	darwin_readers--;
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_readers);
	return error;
}

struct cam_keep_header {
	char            magic[8];
	uint32_t        width, height, stride, format, bayer, frames, frame_bytes, source;
	char            sensor[16];
	uint32_t        last;
};

static int
keep_picture(const struct hakios_camera_command *c, struct uio *uio)
{
	struct cam_keep_header *h;
	uint64_t want = round_page(4096ull + (uint64_t)c->bytes);

	if (c->bytes == 0 || c->d < 1 || c->d > 3 || (uint64_t)c->c * c->b > (uint64_t)c->bytes * 2ull) {
		return EINVAL;
	}
	if (keep_buf == 0 || keep_bytes < want) {
		return ENOSPC;
	}
	lck_mtx_lock(&keep_lock);
	h = (struct cam_keep_header *)keep_buf;
	bzero(h, 4096);
	memcpy(h->magic, "RWCAM001", 8);
	h->width = c->a;
	h->height = c->b;
	h->stride = c->c;
	h->format = c->d;
	h->bayer = c->d == 1 ? hw->bayer : 0;
	h->frame_bytes = c->bytes;
	h->source = 2;
	strlcpy(h->sensor, "Darwin", sizeof(h->sensor));
	int error = uiomove((caddr_t)(keep_buf + 4096), (int)MIN((uint64_t)c->bytes, (uint64_t)uio_resid(uio)), uio);
	h->frames = (error == 0) ? 1 : 0;
	for (vm_offset_t line = keep_buf; line < keep_buf + want; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	loader_recording[0] = kvtophys(keep_buf);
	loader_recording[1] = want;
	loader_recording[2] = (uint64_t)keep_buf;
	lck_mtx_unlock(&keep_lock);
	return error;
}

static int
camdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c) || (error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return EINVAL;
	}
	if (c.command == HAKIOS_CAMERA_EXPOSURE) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.lines = c.a;
		darwin_ask.gain = c.b;
		darwin_ask.frame_lines = c.c;
		darwin_ask.pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_KEEP) {
		return keep_picture(&c, uio);
	}
	if (c.command == HAKIOS_CAMERA_FOCUS) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.focus = c.a;
		darwin_ask.focus_pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_SENSOR) {
		if (c.a >= sizeof(sensors) / sizeof(sensors[0])) {
			return EINVAL;
		}
		lck_mtx_lock(&darwin_lock);
		if (c.a != hw_index || (c.b != ~0u && c.b != darwin_mode_n)) {
			darwin_switch_mode = c.b;
			darwin_switch_to = c.a + 1u;
		}
		session_fault = false;
		lck_mtx_unlock(&darwin_lock);
		wakeup(&darwin_open);
		return 0;
	}
	return EINVAL;
}

static const struct cdevsw camdev_cdevsw = {
	.d_open = camdev_open, .d_close = camdev_close, .d_read = camdev_read, .d_write = camdev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool camdev_made;

static void
camdev_make(void)
{
	int major = cdevsw_add(-1, &camdev_cdevsw);
	camdev_made = major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL;
}

static void
serve_darwin(void)
{
	uint32_t mode_n = ~0u;
	unsigned consecutive_faults = 0;

	if (!camdev_made) {
		say("camera: failed to create /dev/hakios-camera\n");
		return;
	}
	(void)PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n));
	if (!darwin_select(1, mode_n)) {
		return;
	}

	while (!cam_leaving && consecutive_faults < 6) {
		lck_mtx_lock(&darwin_lock);
		while (!cam_leaving && !(darwin_open && darwin_wanted) && darwin_switch_to == 0) {
			(void)msleep(&darwin_open, &darwin_lock, PZERO, "hakios-camera-idle", NULL);
		}
		unsigned to = darwin_switch_to;
		darwin_switch_to = 0;
		lck_mtx_unlock(&darwin_lock);

		if (cam_leaving) {
			break;
		}
		if (to != 0) {
			session_fault = false;
			if (!darwin_select(to - 1u, darwin_switch_mode)) {
				mark_fault("sensor switch failed");
				consecutive_faults++;
			}
			continue;
		}

		lck_mtx_lock(&darwin_lock);
		darwin_wanted = false;
		lck_mtx_unlock(&darwin_lock);

		darwin_session();
		if (session_fault) {
			consecutive_faults++;
			wait_ms(50);
		} else {
			consecutive_faults = 0;
		}
	}
}

static void
camera_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t secs = 4;

	(void)PE_parse_boot_argn("cam_after", &secs, sizeof(secs));
	if (cam_level == 5) {
		camdev_make();
	}
	wait_ms(secs * 1000);

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	camcc = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	cpas = ml_io_map(CPAS_PHYS, CPAS_SIZE);
	csid_ife = ml_io_map(CSID_IFE_PHYS, CSID_IFE_SIZE);
	smmu = ml_io_map(SMMU_PHYS, 0x1000);
	rsc = ml_io_map(RSC_DRV2_PHYS, RSC_DRV2_SIZE);

	{
		uint32_t wb1 = 1u;
		(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
		(void)PE_parse_boot_argn("fuxi_cam_rail_relax", &cam_k57_rail_relax_en, sizeof(cam_k57_rail_relax_en));
		if (wb1 == 0u) { cam_k57_rail_relax_en = 0u; }
	}
	say("camera: fuxi SM8550 camera driver ready (cam=%u, IMX800 + OV32C, 100%% real MIPI sensor path)\n", cam_level);
	if (cam_level == 5) {
		serve_darwin();
	} else if (cam_level >= 2) {
		select_sensor(1);
		if (ctab_load() && power_up()) {
			(void)read_chip_id();
		}
		power_down();
	}
	power_down();
	thread_terminate(current_thread());
}

void
hakios_camera_init(void)
{
	DTEntry arm_io;
	const void *type;
	unsigned size;
	thread_t thread;

	if (!PE_parse_boot_argn("cam", &cam_level, sizeof(cam_level)) || cam_level == 0) {
		return;
	}
	if (SecureDTLookupEntry(NULL, "/arm-io", &arm_io) == kSuccess &&
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) == kSuccess &&
	    (size != sizeof("fuxi") || memcmp(type, "fuxi", size) != 0)) {
		return;
	}
	if (cam_level > 5) {
		cam_level = 5;
	}
	if (cam_level >= 3) {
		uint32_t keep_mb = 24;
		(void)PE_parse_boot_argn("cam_keep_mb", &keep_mb, sizeof(keep_mb));
		keep_bytes = (uint64_t)(keep_mb > 64 ? 64 : keep_mb) << 20;
		if (keep_bytes != 0 && kmem_alloc_contig(kernel_map, &keep_buf, keep_bytes, PAGE_MASK, 0, 0,
		    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			keep_buf = 0;
			keep_bytes = 0;
		}
	}
	if (kernel_thread_start(camera_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

void
hakios_camera_quiesce(void)
{
	if (cam_level < 2 || tlmm == 0 || camcc == 0) {
		return;
	}
	cam_leaving = true;
	darwin_open = false;
	/* 仅在对应子模块实际处于运行状态时按序下电，避免在已断电的 GDSC 域上读写 MMIO 触发 NOC SError */
	if (csiphy_running) {
		csiphy_down();
	}
	if (csid_running || ife_running || smmu_cb != 0 || pll0_started) {
		titan_down();
	}
	power_down();
}
