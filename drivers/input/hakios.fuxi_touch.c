/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi 13 FTM5 identification using the stock Fuxi power and SPI layout.
 * Board setup follows OddlyLabs/unixnu-fuxi's FuxiTouchProbe.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>

#include "hakios.fuxi_fts_protocol.h"
#include "hakios.fuxi_fts_core.h"
#include "hakios.fuxi_geni_spi.h"
#include "hakios.fuxi_rpmh.h"
#include "hakios.fuxi_spi_clock.h"
#include "hakios.fuxi_touch_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void gic_v3_spi_detach(uint32_t intid);
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern void hakios_fuxi_panel_note_touch_activity(void) __attribute__((weak));
#include "hakios_r954_k57_io_display.h"
static uint32_t touch_game_mode_arg(void);
static int touch_write_touchmode(struct fts_chip *c, uint32_t mode);
static int touch_write_idle_time(struct fts_chip *c, uint8_t units50);
extern void hakios_cpufreq_touch_boost_ex(bool is_down) __attribute__((weak));
extern void hakios_launch_wf_note_touch_up(void) __attribute__((weak));

#define CMD_DB_BASE 0x81c60000
#define CMD_DB_SIZE 0x20000
#define APPS_RSC_DRV2 0x17a20000
#define APPS_RSC_TCS_OFFSET 0xd00
#define TOUCH_TCS 2u
#define FTB_TLMM_INTR_CFG_OFF 0x8u
#define FTB_IRQ_GIC_INTID (32u + FTB_TLMM_SUMMARY_GIC_SPI)
#define FTB_TOUCH_THREAD_PRI 47

static uint32_t
mmio_read(void *ctx, uint32_t offset)
{
	return *(volatile uint32_t *)((uintptr_t)ctx + offset);
}

static void
mmio_write(void *ctx, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)((uintptr_t)ctx + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
delay_us(void *ctx, unsigned us)
{
	(void)ctx;
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
delay_ms(void *ctx, unsigned ms)
{
	(void)ctx;
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static bool
wait_for(void *base, uint32_t offset, uint32_t mask, uint32_t value, unsigned attempts)
{
	for (unsigned i = 0; i < attempts; i++) {
		if ((mmio_read(base, offset) & mask) == value) {
			return true;
		}
		delay_us(NULL, 10);
	}
	return false;
}

#include "hakios.fuxi_touch_dma.h"

extern lck_mtx_t hakios_rsc_lock;

static bool
vote_rail(void *drv, uint32_t address, bool vdd, bool enable)
{
	QcomRscLayout layout = qcom_rsc_layout(mmio_read(drv, 0));
	void *tcs = (void *)((uintptr_t)drv + APPS_RSC_TCS_OFFSET);
	uint32_t status = TOUCH_TCS * layout.tcs_stride + layout.status;
	uint32_t addresses[] = { address + FTB_VRM_REG_VOLTAGE, address + FTB_VRM_REG_MODE, address + FTB_VRM_REG_ENABLE };
	uint32_t values[] = { vdd ? FTB_VDD_MV : FTB_AVDD_MV, FTB_VRM_MODE_HPM, 1 };
	QcomRpmhWrite writes[24];
	unsigned count = 3;
	bool ok = false;

	if (!enable) {
		addresses[0] = addresses[2];
		values[0] = 0;
		count = 1;
	} else if (!vdd) {
		addresses[1] = addresses[2];
		values[1] = values[2];
		count = 2;
	}
	lck_mtx_lock(&hakios_rsc_lock);
	if (!wait_for(tcs, status, 1, 1, 1000)) {
		lck_mtx_unlock(&hakios_rsc_lock);
		return false;
	}
	unsigned n = qcom_rpmh_active_request(&layout, TOUCH_TCS, addresses, values, count, writes, 24);
	for (unsigned i = 0; i < n; i++) {
		mmio_write(tcs, writes[i].offset, writes[i].value);
	}
	if (n && (wait_for(tcs, layout.irq_status, 1u << TOUCH_TCS, 1u << TOUCH_TCS, 1000) ||
	    (mmio_read(tcs, status) & 1u))) {
		n = qcom_rpmh_finish(&layout, TOUCH_TCS, writes, 24);
		for (unsigned i = 0; i < n; i++) {
			mmio_write(tcs, writes[i].offset, writes[i].value);
		}
		ok = true;
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	return ok;
}

struct fuxi_spi {
	struct geni_spi engine;
	void *reset_pin;
	bool dma_error;
};

static int
transfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t count)
{
	struct fuxi_spi *spi = ctx;
	if (spi->dma_error) {
		return GENI_ERR_IO;
	}
	int status = geni_spi_transfer(&spi->engine, tx, rx, count, 0);
	spi->dma_error = spi->engine.use_dma && status != 0;
	return status;
}

static void
reset_pin(void *ctx, int level)
{
	struct fuxi_spi *spi = ctx;
	mmio_write(spi->reset_pin, 4, level ? 2 : 0);
}

static bool
spi_clocks_ready(void *gcc)
{
	for (unsigned i = 0; i < 2000; i++) {
		uint32_t ahb_m = mmio_read(gcc, TB_HALT_M_AHB);
		uint32_t ahb_s = mmio_read(gcc, TB_HALT_S_AHB);
		uint32_t branch = mmio_read(gcc, TB_HALT_CORE) |
		    mmio_read(gcc, TB_HALT_CORE_2X) | mmio_read(gcc, TB_HALT_S4);
		if ((!(ahb_m & TB_CBCR_CLK_OFF) || (ahb_m & 2u)) &&
		    (!(ahb_s & TB_CBCR_CLK_OFF) || (ahb_s & 2u)) && !(branch & TB_CBCR_CLK_OFF)) {
			return true;
		}
		delay_us(NULL, 10);
	}
	return false;
}

struct fuxi_touch_board_state {
	void *gcc, *drv, *pins, *irq_pin;
	uint32_t pll, clocks, reset_cfg, reset_level;
	uint32_t irq_cfg, irq_intr_cfg;
	uint32_t spi_pins[4];
	bool pins_changed, irq_pin_changed;
};

static struct {
	struct fuxi_spi spi;
	struct fuxi_dma dma;
	struct fuxi_touch_board_state board;
	struct fts_bus bus;
	struct fts_chip chip;
	struct fts_touch_core contacts;
	uint8_t tx[FTS_XFER_MAX], rx[FTS_XFER_MAX];
	void *irq_pin;
	bool active, polling, started, irq_armed, thread_exited;
	volatile bool irq_fallback;
	volatile uint32_t irq_seq, irq_count, irq_spurious, irq_spurious_streak;
	unsigned polls, events;
	uint64_t last_move_at, move_dt_ns_sum, move_active_ns_sum;
	uint32_t move_dt_samples, move_dt_min_us, move_dt_fast, move_active_samples;
} touch;

static inline bool
touch_line_low(void)
{
	return touch.irq_pin != NULL && (mmio_read(touch.irq_pin, 4u) & 1u) == 0u;
}

static void
touch_irq_isr(void *ctx, uint32_t intid)
{
	(void)ctx;
	void *pin = touch.irq_pin;
	if (pin == NULL || (mmio_read(pin, FTB_TLMM_INTR_STATUS_OFF) & 1u) == 0u) {
		__atomic_fetch_add(&touch.irq_spurious, 1u, __ATOMIC_RELAXED);
		if (__atomic_add_fetch(&touch.irq_spurious_streak, 1u, __ATOMIC_RELAXED) >= 32u) {
			/* 防共享 TLMM Summary 中断风暴保险丝：立即屏蔽并无感切换至 2ms (500Hz) 高采轮询 */
			gic_v3_spi_mask(intid);
			__atomic_store_n(&touch.irq_fallback, true, __ATOMIC_RELEASE);
			__atomic_fetch_add(&touch.irq_seq, 1u, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&touch);
		}
		return;
	}
	mmio_write(pin, FTB_TLMM_INTR_STATUS_OFF, 0u); /* 写 0 清状态 + dsb sy */
	__atomic_store_n(&touch.irq_spurious_streak, 0u, __ATOMIC_RELAXED);
	__atomic_fetch_add(&touch.irq_count, 1u, __ATOMIC_RELAXED);
	__atomic_fetch_add(&touch.irq_seq, 1u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&touch);
}

static bool
touch_arm_irq(void)
{
	uint32_t want_irq = 1u;
	PE_parse_boot_argn("fuxi_touch_irq", &want_irq, sizeof(want_irq));
	if (want_irq == 0u || touch.irq_pin == NULL) {
		return false;
	}
	/* 严格复用 FuxiTouchProbe 真机验证序列：GPIO25 下降沿检测 + AP 目标 + 原生状态使能 */
	uint32_t icfg = touch.board.irq_intr_cfg;
	icfg &= ~((7u << 5) | (3u << 2) | (1u << 1) | 1u);
	icfg |= (3u << 5) | (2u << 2) | (1u << 1) | (1u << 4);
	mmio_write(touch.irq_pin, FTB_TLMM_INTR_CFG_OFF, icfg);
	mmio_write(touch.irq_pin, FTB_TLMM_INTR_STATUS_OFF, 0u);
	__atomic_store_n(&touch.irq_fallback, false, __ATOMIC_RELEASE);
	__atomic_store_n(&touch.irq_spurious_streak, 0u, __ATOMIC_RELAXED);
	kern_return_t kr = gic_v3_spi_attach(FTB_IRQ_GIC_INTID, false, touch_irq_isr, NULL);
	if (kr != KERN_SUCCESS) {
		mmio_write(touch.irq_pin, FTB_TLMM_INTR_CFG_OFF, touch.board.irq_intr_cfg);
		printf("fuxi-touch: GPIO25 IRQ attach failed (intid=%u kr=%d), fallback to high-rate poll\n",
		    FTB_IRQ_GIC_INTID, kr);
		return false;
	}
	mmio_write(touch.irq_pin, FTB_TLMM_INTR_CFG_OFF, icfg | 1u); /* 最后一步使能 GPIO25 中断 */
	touch.irq_armed = true;
	return true;
}

static void
touch_disarm_irq(void)
{
	if (!touch.irq_armed) {
		return;
	}
	touch.irq_armed = false;
	if (touch.irq_pin != NULL) {
		mmio_write(touch.irq_pin, FTB_TLMM_INTR_CFG_OFF, touch.board.irq_intr_cfg & ~1u);
		mmio_write(touch.irq_pin, FTB_TLMM_INTR_STATUS_OFF, 0u);
	}
	gic_v3_spi_detach(FTB_IRQ_GIC_INTID);
	if (touch.irq_pin != NULL) {
		mmio_write(touch.irq_pin, FTB_TLMM_INTR_CFG_OFF, touch.board.irq_intr_cfg);
	}
}

static void
release_touch(struct fuxi_spi *spi, struct fuxi_dma *dma, const struct fuxi_touch_board_state *board, bool free_pages)
{
	if (dma->memory) {
		if (spi->dma_error) {
			printf("fuxi-touch: DMA error irq=%#x tx=%#x rx=%#x context_fault=%#x\n",
			    spi->engine.snap_irq, spi->engine.snap_dma_tx, spi->engine.snap_dma_rx,
			    mmio_read(dma->context, SMMU_CB_FSR));
		}
		bool idle = !spi->dma_error && (!spi->engine.use_dma ||
		    wait_for(spi->engine.se.ctx, SE_GENI_STATUS, GENI_STATUS_M_ACTIVE, 0, 1000));
		bool closed = fuxi_dma_close(dma, idle, free_pages);
		printf("fuxi-touch: SPI4 DMA %s released=%d\n", free_pages ? "pages" : "mapping", closed);
	}
	if (board->irq_pin_changed && board->irq_pin != NULL) {
		mmio_write(board->irq_pin, FTB_TLMM_INTR_CFG_OFF, board->irq_intr_cfg);
		mmio_write(board->irq_pin, 0, board->irq_cfg);
	}
	if (board->pins_changed) {
		mmio_write(spi->reset_pin, 4, board->reset_level);
		mmio_write(spi->reset_pin, 0, board->reset_cfg);
		for (unsigned i = 0; i < 4; i++) {
			mmio_write(board->pins, i * FTB_GPIO_STRIDE, board->spi_pins[i]);
		}
	}
	/*
	 * GCC + 0x52008 (TB_GCC_VOTE_ENABLE) 与 PCIe 0 (bits 0..6 = 0x7f) 共享，
	 * 必须严格掩码读改写仅恢复触摸 SPI4 自有的 TB_VOTE_ALL (bits 18..21,26)，
	 * 严禁整寄存器回写清零活跃 PCIe 0 时钟；同时严禁回写共享 GPLL0 (0x52018)。
	 */
	uint32_t cur_clk = mmio_read(board->gcc, TB_GCC_VOTE_ENABLE);
	mmio_write(board->gcc, TB_GCC_VOTE_ENABLE, (cur_clk & ~TB_VOTE_ALL) | (board->clocks & TB_VOTE_ALL));
	bool avdd_off = vote_rail(board->drv, FTB_AVDD_RPMH_ADDR, false, false);
	bool vdd_off = vote_rail(board->drv, FTB_VDD_RPMH_ADDR, true, false);
	printf("fuxi-touch: power votes released avdd=%d vdd=%d\n", avdd_off, vdd_off);
}

extern void hakios_fb_quiet_contact(unsigned held) __attribute__((weak));
extern void hakios_cpufreq_touch_boost(void) __attribute__((weak));
extern void hakios_cpufreq_touch_hold_keep(void) __attribute__((weak));
extern void hakios_cpufreq_touch_set_held(bool held) __attribute__((weak));

static void
post_contacts(uint16_t before, unsigned changed_id)
{
	uint16_t after = touch.contacts.down;
	if ((before != 0u || after != 0u) && hakios_fuxi_panel_note_touch_activity != NULL) {
		hakios_fuxi_panel_note_touch_activity();
	}
	for (unsigned id = 0; id < FTS_SLOTS; id++) {
		uint16_t bit = (uint16_t)(1u << id);
		if (!((before | after) & bit) || (((before & after) & bit) && id != changed_id)) {
			continue;
		}
		uint32_t kind = !(after & bit) ? HAKIOS_TOUCH_UP :
		    (before & bit) ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN;
		const struct fts_point *p = &touch.contacts.slot[id];
		hakios_touch_post(kind, id, (uint32_t)p->x * 65535u / (FTB_X_MAX - 1),
		    (uint32_t)p->y * 65535u / (FTB_Y_MAX - 1));
		touch.events++;
		if (kind == HAKIOS_TOUCH_MOVE) {
			uint64_t now = mach_absolute_time();
			if (touch.last_move_at != 0 && now > touch.last_move_at) {
				uint64_t dt_ns = 0;
				absolutetime_to_nanoseconds(now - touch.last_move_at, &dt_ns);
				if (dt_ns >= 500000ULL && dt_ns <= 50000000ULL) {
					uint32_t dt_us = (uint32_t)(dt_ns / 1000ULL);
					touch.move_dt_ns_sum += dt_ns;
					touch.move_dt_samples++;
					if (dt_us <= 16000u) {
						touch.move_active_ns_sum += dt_ns;
						touch.move_active_samples++;
					}
					if (dt_us < 5500u) {
						touch.move_dt_fast++;
					}
					if (touch.move_dt_min_us == 0u || dt_us < touch.move_dt_min_us) {
						touch.move_dt_min_us = dt_us;
					}
				}
			}
			touch.last_move_at = now;
		} else if (kind == HAKIOS_TOUCH_DOWN || kind == HAKIOS_TOUCH_UP) {
			touch.last_move_at = 0;
		}
	}
	/* 先将触控事件投递并唤醒 backboardd(pri=46)，再触发 cpufreq boost，避免 pri=81 升频线程抢占投递 */
	if ((before || after) && hakios_fb_quiet_contact != NULL) hakios_fb_quiet_contact(after != 0);
	if (hakios_cpufreq_touch_set_held != NULL) {
		hakios_cpufreq_touch_set_held(after != 0u);
	}
	/* r864 K1/K5: 按下沿 (is_down) 0ms 满血直顶绕开 <200ms 防抖；抬手沿 (is_up) 记入 [launch-wf] t0 */
	{
		const bool is_down = (before == 0u && after != 0u);
		const bool is_up = (before != 0u && after == 0u);
		if (is_up && hakios_launch_wf_note_touch_up != NULL) {
			hakios_launch_wf_note_touch_up();
		}
		if (before != 0 || after != 0) {
			if (hakios_cpufreq_touch_boost_ex != NULL) {
				hakios_cpufreq_touch_boost_ex(is_down);
			} else if (hakios_cpufreq_touch_boost != NULL) {
				hakios_cpufreq_touch_boost();
			}
		}
	}
}

static uint32_t
touch_poll_us(void)
{
	/* 默认 2000us (500Hz) 作为触摸期防漏边沿兜底与回退轮询节拍，彻底告别 4ms 拍频抖动 */
	uint32_t us = 2000u;

	PE_parse_boot_argn("touch_poll_us", &us, sizeof(us));
	if (us < 1000u || us > 20000u) {
		us = 2000u;
	}
	return us;
}

static void
touch_thread(void *arg, wait_result_t wake)
{
	(void)arg;
	(void)wake;
	const uint32_t active_us = touch_poll_us();
	const uint32_t poll_idle_us = (active_us < 8000u) ? 8000u : active_us;
	const uint32_t irq_hot_us = 16000u;   /* IRQ 模式下热态 16ms 兜底防漏边沿，消除滑屏期 375Hz 无效 pri=47 抢核，硬中断仍 0us 瞬醒 */
	const uint32_t irq_idle_us = 200000u; /* IRQ 模式下静默 200ms 兜底仅读 5ns GPIO 电平，真硬中断仍 0us 瞬醒，0 次 SPI4 轮询 */
	uint64_t hold_ticks = 0;
	nanoseconds_to_absolutetime(600ULL * NSEC_PER_MSEC, &hold_ticks);
	uint64_t hold_keep_interval = 0;
	nanoseconds_to_absolutetime(200ULL * NSEC_PER_MSEC, &hold_keep_interval);
	uint64_t last_touch_at = mach_absolute_time();
	uint64_t last_hold_keep_at = 0;
	uint8_t events[FTS_FIFO_DEPTH * FTS_EVENT_SIZE];
	uint32_t wb1_en = 1u, touch_sleep_en = 1u;
	(void)PE_parse_boot_argn("wb1", &wb1_en, sizeof(wb1_en));
	(void)PE_parse_boot_argn("fuxi_touch_sleep", &touch_sleep_en, sizeof(touch_sleep_en));
	if (wb1_en == 0u) {
		touch_sleep_en = 0u;
	}
	const uint32_t k57_game_mode = touch_game_mode_arg();
	hakios_k57_touch_sm_t k57_tsm;
	hakios_k57_touch_sm_init(&k57_tsm);
	printf("fuxi-touch: r954-k57 touch-sleep armed (en=%u debounce_ms=%u)\n",
	    touch_sleep_en, HAKIOS_K57_TOUCH_DARK_DEBOUNCE_MS);
	while (__atomic_load_n(&touch.active, __ATOMIC_ACQUIRE)) {
		const bool is_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		uint64_t now_ns = 0ull;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		const uint32_t t_act = hakios_k57_touch_step(&k57_tsm, touch_sleep_en,
		    is_dark, touch.contacts.down, now_ns / NSEC_PER_MSEC);
		if (t_act == HAKIOS_K57_TOUCH_ACT_ENTER_SLEEP) {
			if (hakios_cpufreq_touch_set_held != NULL) {
				hakios_cpufreq_touch_set_held(false);
			}
			last_hold_keep_at = 0;
			if (touch.irq_armed) {
				gic_v3_spi_mask(FTB_IRQ_GIC_INTID);
			}
			int s_rc = fts_set_scan(&touch.chip, FTS_SCAN_ACTIVE, FTS_SCAN_SENSE_OFF);
			if (k57_tsm.sleep_entries <= 8ull) {
				printf("fuxi-touch: r954-k57 sense-off sleep rc=%d (entries=%llu)\n",
				    s_rc, (unsigned long long)k57_tsm.sleep_entries);
			}
		} else if (t_act == HAKIOS_K57_TOUCH_ACT_EXIT_SLEEP) {
			int w_rc = fts_set_scan(&touch.chip, FTS_SCAN_ACTIVE, FTS_SCAN_SENSE_ON);
			if (w_rc == FTS_OK && k57_game_mode > 0u) {
				(void)touch_write_touchmode(&touch.chip, k57_game_mode);
				(void)touch_write_idle_time(&touch.chip, 0x1Eu);
			}
			unsigned drain_cnt = 0u;
			(void)fts_read_events(&touch.chip, events, &drain_cnt);
			if (touch.irq_armed) {
				gic_v3_spi_unmask(FTB_IRQ_GIC_INTID);
			}
			last_touch_at = mach_absolute_time();
			if (k57_tsm.wake_count <= 8ull) {
				printf("fuxi-touch: r954-k57 sense-on wake rc=%d drain=%u (wakes=%llu)\n",
				    w_rc, drain_cnt, (unsigned long long)k57_tsm.wake_count);
			}
		}
		if (k57_tsm.sleeping != 0u) {
			uint64_t slp_dl;
			clock_interval_to_deadline(HAKIOS_K57_TOUCH_SLEEP_POLL_US, NSEC_PER_USEC, &slp_dl);
			assert_wait_deadline((event_t)&touch, THREAD_UNINT, slp_dl);
			if (!__atomic_load_n(&touch.active, __ATOMIC_ACQUIRE) ||
			    hakios_fb_panel_is_dark == NULL || hakios_fb_panel_is_dark() == 0) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			continue;
		}
		bool use_irq = touch.irq_armed && !__atomic_load_n(&touch.irq_fallback, __ATOMIC_ACQUIRE);
		uint32_t seen = __atomic_load_n(&touch.irq_seq, __ATOMIC_ACQUIRE);

		__atomic_store_n(&touch.polling, true, __ATOMIC_RELEASE);
		if (!__atomic_load_n(&touch.active, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&touch.polling, false, __ATOMIC_RELEASE);
			break;
		}

		/*
		 * IRQ 模式下若 GPIO25 仍高电平且无触摸，跳过 SPI4 传输直接进入事件休眠；
		 * 一旦 GPIO25 拉低则持续排空 FIFO 直至拉高，实现与芯片硬件报点节拍 1:1 零延迟锁相。
		 */
		int rc = 0;
		unsigned max_rounds = use_irq ? 16u : 1u;
		bool had_contact_event = false;
		for (unsigned round = 0; round < max_rounds; round++) {
			if (!__atomic_load_n(&touch.active, __ATOMIC_ACQUIRE)) {
				break;
			}
			if (use_irq && touch.polls > 0u && !touch_line_low()) {
				break;
			}
			unsigned count = 0;
			rc = fts_read_events(&touch.chip, events, &count);
			if (rc) {
				printf("fuxi-touch: FIFO read stopped with status=%d\n", rc);
				break;
			}
			touch.polls++;
			if (count > 0u) {
				last_touch_at = mach_absolute_time();
			}
			for (unsigned i = 0; i < count; i++) {
				const uint8_t *event = events + i * FTS_EVENT_SIZE;
				uint16_t before = touch.contacts.down;
				if (fts_touch_apply(&touch.contacts, event)) {
					post_contacts(before, event[1] >> 4);
					had_contact_event = true;
				}
			}
			if (touch.contacts.down != 0u) {
				last_touch_at = mach_absolute_time();
			}
			if (touch.contacts.reset_needed || count == 0u) {
				break;
			}
		}
		if (rc || touch.contacts.reset_needed) {
			uint16_t before = touch.contacts.down;
			fts_touch_release_all(&touch.contacts);
			post_contacts(before, FTS_SLOTS);
			if (hakios_cpufreq_touch_set_held != NULL) {
				hakios_cpufreq_touch_set_held(false);
			}
			__atomic_store_n(&touch.polling, false, __ATOMIC_RELEASE);
			break;
		}
		__atomic_store_n(&touch.polling, false, __ATOMIC_RELEASE);

		use_irq = touch.irq_armed && !__atomic_load_n(&touch.irq_fallback, __ATOMIC_ACQUIRE);
		uint64_t now = mach_absolute_time();
		/*
		 * r697 长按摇杆/拖拽保频续期：当仍有手指持续按屏 (down != 0) 但坐标静止不触发新中断时，
		 * 每 >=200ms 轻量续期 CPU/DDR/GPU 触控 boost，根治 450ms 后断崖掉频；一旦所有手指抬起立即停止，静置零增耗。
		 */
		if (touch.contacts.down != 0u) {
			if (had_contact_event) {
				last_hold_keep_at = now;
			} else if (last_hold_keep_at == 0 ||
			    (now >= last_hold_keep_at && (now - last_hold_keep_at) >= hold_keep_interval)) {
				last_hold_keep_at = now;
				if (hakios_cpufreq_touch_hold_keep != NULL) {
					hakios_cpufreq_touch_hold_keep();
				}
			}
		} else if (last_hold_keep_at != 0) {
			last_hold_keep_at = 0;
			if (hakios_cpufreq_touch_set_held != NULL) {
				hakios_cpufreq_touch_set_held(false);
			}
		}
		bool hot = (touch.contacts.down != 0u || (now - last_touch_at) < hold_ticks);
		uint32_t sleep_us = use_irq ? (hot ? irq_hot_us : irq_idle_us) : (hot ? active_us : poll_idle_us);
		uint64_t deadline;
		clock_interval_to_deadline(sleep_us, NSEC_PER_USEC, &deadline);
		assert_wait_deadline((event_t)&touch, THREAD_UNINT, deadline);
		if (!__atomic_load_n(&touch.active, __ATOMIC_ACQUIRE) ||
		    (use_irq && (__atomic_load_n(&touch.irq_seq, __ATOMIC_ACQUIRE) != seen || touch_line_low()))) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	if (hakios_cpufreq_touch_set_held != NULL) {
		hakios_cpufreq_touch_set_held(false);
	}
	__atomic_store_n(&touch.polling, false, __ATOMIC_RELEASE);
	__atomic_store_n(&touch.thread_exited, true, __ATOMIC_RELEASE);
}

static uint32_t
touch_game_mode_arg(void)
{
	/*
	 * 小米 13 (fuxi) 非 THP 固件 st_fts_m3.ftb 官方原厂控制通道 (fts.c:L6184-6376 + fuxi-live.dts:L20849-20867):
	 *   0 = 关闭 (保留芯片上电默认)
	 *   1 = 默认：开启 Touch_Game_Mode=1 + 小米 13 原厂出厂标定参数 (active_mode=0 保留 3s 自动休眠零功耗代价)
	 *   2 = 开启 Touch_Game_Mode=1 + 小米 13 原厂 touch-expert-array 极速跟手档
	 */
	/* r906 T1-FTM5: default to Xiaomi stock touch-expert-array mode=2 (active_mode=0, 0 idle power; escape: fuxi_touch_game=1/0) */
	uint32_t mode = 2u;

	PE_parse_boot_argn("fuxi_touch_game", &mode, sizeof(mode));
	if (mode > 2u) {
		mode = 2u;
	}
	return mode;
}

static int
touch_read_custom(struct fts_chip *c, uint8_t sub, uint8_t out[9])
{
	/*
	 * ST FTM5 SPI4 严格遵循“偶数写、奇数读 (read = write | 1)”铁律 (ftsHardware.h:L145-184):
	 *   FIFO 0x87 / HW_REG 0xFB / FB 0xA7 / CFG 0xA9 / 小米自定义读 0xC1 (写为 0xC0)。
	 * 读 9 字节 (rx[2..10]) 兼容 1 字节 dummy byte + 8 字节 payload。
	 */
	if (c == NULL || c->bus == NULL || c->bus->xfer == NULL || c->tx == NULL || c->rx == NULL) {
		return FTS_ERR_PARAM;
	}
	c->tx[0] = 0xC1u;
	c->tx[1] = sub;
	for (unsigned i = 2u; i < 11u; i++) {
		c->tx[i] = 0u;
	}
	int rc = c->bus->xfer(c->bus->ctx, c->tx, c->rx, 11u) ? FTS_ERR_BUS : FTS_OK;
	if (rc == FTS_OK) {
		for (unsigned i = 0u; i < 9u; i++) {
			out[i] = c->rx[2u + i];
		}
	}
	return rc;
}

static int
touch_write_touchmode(struct fts_chip *c, uint32_t mode)
{
	/*
	 * 小米 13 (fuxi-live.dts:L20863-20867) 原厂标定 10 字节下发帧：
	 * - mode=1 (默认)：level 5 最小死区/极限跟手标定 (tap=0x64, follow=0x02/0x0F/0x01, aim=0x02)，消除微微左右滑动吞微移；
	 * - mode=2 (expert)：原厂 touch-expert-array 第 2 组 (tap=0x78, follow=0x02/0x0F/0x01, aim=0x04)；
	 * 均保留 active_mode=0 (3s 空闲自动进 Doze，0 额外待机功耗)。
	 */
	static const uint8_t cmd_default[10] = {
		0xC0u, 0x17u, 0x01u, 0x00u, 0x64u, 0x0Fu, 0x02u, 0x0Fu, 0x01u, 0x02u
	};
	static const uint8_t cmd_expert[10] = {
		0xC0u, 0x17u, 0x01u, 0x00u, 0x78u, 0x0Fu, 0x02u, 0x0Fu, 0x01u, 0x04u
	};
	const uint8_t *cmd = (mode == 2u) ? cmd_expert : cmd_default;

	if (c == NULL || c->bus == NULL || c->bus->xfer == NULL || c->tx == NULL || c->rx == NULL) {
		return FTS_ERR_PARAM;
	}
	for (unsigned i = 0u; i < 10u; i++) {
		c->tx[i] = cmd[i];
	}
	return c->bus->xfer(c->bus->ctx, c->tx, c->rx, 10u) ? FTS_ERR_BUS : FTS_OK;
}

static uint32_t
touch_report_rate_arg(void)
{
	/*
	 * 小米 13 (fuxi / SM8550) ST FTM5 高报点率调试开关 (fts_spi/fts.c THP_HAL_REPORT_RATE):
	 *   0 = 默认关闭（小米 13 出厂非 THP 固件 st_fts_m3.ftb 53.42 会静默忽略 0xC0 0x20，省去开机无效 SPI 写）
	 *   1 = 手动开启（boot-arg fuxi_touch_rate=1）：下发 { 0xC0, 0x20, 0x01 }，仅供支持 THP 固件机型调试
	 */
	uint32_t rate = 0u;

	PE_parse_boot_argn("fuxi_touch_rate", &rate, sizeof(rate));
	if (rate > 1u) {
		rate = 1u;
	}
	return rate;
}

static int
touch_write_report_rate(struct fts_chip *c, uint32_t rate)
{
	if (c == NULL || c->bus == NULL || c->bus->xfer == NULL || c->tx == NULL || c->rx == NULL) {
		return FTS_ERR_PARAM;
	}
	c->tx[0] = 0xC0u;
	c->tx[1] = 0x20u;
	c->tx[2] = (uint8_t)rate;
	return c->bus->xfer(c->bus->ctx, c->tx, c->rx, 3u) ? FTS_ERR_BUS : FTS_OK;
}

static int
touch_write_idle_time(struct fts_chip *c, uint8_t units50)
{
	/*
	 * 小米原厂进入 Doze/Idle 超时控制 (fts.c fts_update_enter_idle_time: 超时 = units50 * 50 帧):
	 * 默认 ~3s (0x07)，游戏模式 30s (0x5D)；此处采用折中值 0x1E (~10s)，严保 active_mode=0 绝不禁用 Doze，
	 * 既消除连续浏览短停 3s 后首划掉进 Doze 的唤醒迟滞，又保持放下手机 >10s 后零额外静默功耗。
	 */
	if (c == NULL || c->bus == NULL || c->bus->xfer == NULL || c->tx == NULL || c->rx == NULL) {
		return FTS_ERR_PARAM;
	}
	c->tx[0] = 0xC0u;
	c->tx[1] = 0x00u;
	c->tx[2] = 0x00u;
	c->tx[3] = units50;
	return c->bus->xfer(c->bus->ctx, c->tx, c->rx, 4u) ? FTS_ERR_BUS : FTS_OK;
}

static bool
start_touch_input(struct fuxi_spi *spi, struct fuxi_dma *dma, const struct fuxi_touch_board_state *board)
{
	const uint32_t poll_us = touch_poll_us();
	const uint32_t game_mode = touch_game_mode_arg();
	const uint32_t report_rate = touch_report_rate_arg();
	int game_rc = 0, rate_rc = 0, idle_rc = 0;
	touch.spi = *spi;
	touch.dma = *dma;
	touch.board = *board;
	touch.irq_pin = board->irq_pin;
	touch.bus = (struct fts_bus){ &touch.spi, transfer, delay_ms, reset_pin };
	touch.chip = (struct fts_chip){ .bus = &touch.bus, .tx = touch.tx, .rx = touch.rx };
	fts_touch_init(&touch.contacts, 1, FTB_X_MAX - 1, FTB_Y_MAX - 1);
	int status = fts_start_sensing(&touch.chip);
	if (status) {
		spi->dma_error = touch.spi.dma_error;
		printf("fuxi-touch: sensing command status=%d\n", status);
		return false;
	}
	if (game_mode > 0u || report_rate > 0u) {
		uint8_t ev[FTS_FIFO_DEPTH * FTS_EVENT_SIZE];
		unsigned pre_cnt = 0u, post_cnt = 0u;
		/* 严格对齐原厂 fts_resume_work: Sense ON 后等待 12ms 并排空开机 FIFO */
		delay_ms(NULL, 12u);
		(void)fts_read_events(&touch.chip, ev, &pre_cnt);
		if (game_mode > 0u) {
			uint8_t c13_pre[9] = {0}, c13_post[9] = {0};
			uint8_t c05_pre[9] = {0}, c05_post[9] = {0};
			int rd13_pre = touch_read_custom(&touch.chip, 0x13u, c13_pre);
			int rd05_pre = touch_read_custom(&touch.chip, 0x05u, c05_pre);
			game_rc = touch_write_touchmode(&touch.chip, game_mode);
			delay_ms(NULL, 5u);
			int echo_rc = fts_read_events(&touch.chip, ev, &post_cnt);
			int rd13_post = touch_read_custom(&touch.chip, 0x13u, c13_post);
			int rd05_post = touch_read_custom(&touch.chip, 0x05u, c05_post);
			printf("fuxi-touch: touchmode mode=%u wr=%d c1_13(%d/%d) pre=%02x %02x %02x %02x %02x %02x %02x %02x %02x post=%02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    game_mode, game_rc, rd13_pre, rd13_post,
			    c13_pre[0], c13_pre[1], c13_pre[2], c13_pre[3], c13_pre[4], c13_pre[5], c13_pre[6], c13_pre[7], c13_pre[8],
			    c13_post[0], c13_post[1], c13_post[2], c13_post[3], c13_post[4], c13_post[5], c13_post[6], c13_post[7], c13_post[8]);
			printf("fuxi-touch: touchmode c1_05(%d/%d) pre=%02x %02x %02x %02x %02x %02x %02x %02x post=%02x %02x %02x %02x %02x %02x %02x %02x fifo(pre=%u post=%u rc=%d)\n",
			    rd05_pre, rd05_post,
			    c05_pre[0], c05_pre[1], c05_pre[2], c05_pre[3], c05_pre[4], c05_pre[5], c05_pre[6], c05_pre[7],
			    c05_post[0], c05_post[1], c05_post[2], c05_post[3], c05_post[4], c05_post[5], c05_post[6], c05_post[7],
			    pre_cnt, post_cnt, echo_rc);
			if (echo_rc == FTS_OK && post_cnt > 0u) {
				unsigned show = (post_cnt > 2u) ? 2u : post_cnt;
				for (unsigned i = 0u; i < show; i++) {
					const uint8_t *e = ev + i * FTS_EVENT_SIZE;
					printf("fuxi-touch: touchmode echo[%u]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
					    i, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]);
				}
			}
			/* 配套将进入 Doze 超时延长至 0x1E (~10s)，严保 active_mode=0 零静默功耗代价 */
			idle_rc = touch_write_idle_time(&touch.chip, 0x1Eu);
			delay_ms(NULL, 3u);
			post_cnt = 0u;
			int idle_echo_rc = fts_read_events(&touch.chip, ev, &post_cnt);
			printf("fuxi-touch: idle_time units=0x1e wr=%d fifo=%u rc=%d\n", idle_rc, post_cnt, idle_echo_rc);
			if (idle_echo_rc == FTS_OK && post_cnt > 0u) {
				const uint8_t *e = ev;
				printf("fuxi-touch: idle_time echo[0]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
				    e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]);
			}
		}
		if (report_rate > 0u) {
			rate_rc = touch_write_report_rate(&touch.chip, report_rate);
			delay_ms(NULL, 5u);
			post_cnt = 0u;
			int rate_echo_rc = fts_read_events(&touch.chip, ev, &post_cnt);
			printf("fuxi-touch: report_rate mode=%u wr=%d fifo=%u rc=%d\n", report_rate, rate_rc, post_cnt, rate_echo_rc);
			if (rate_echo_rc == FTS_OK && post_cnt > 0u) {
				unsigned show = (post_cnt > 2u) ? 2u : post_cnt;
				for (unsigned i = 0u; i < show; i++) {
					const uint8_t *e = ev + i * FTS_EVENT_SIZE;
					printf("fuxi-touch: report_rate echo[%u]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
					    i, e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7]);
				}
			}
		}
	}
	bool irq_ok = touch_arm_irq();
	thread_t thread = THREAD_NULL;
	__atomic_store_n(&touch.active, true, __ATOMIC_RELEASE);
	__atomic_store_n(&touch.thread_exited, false, __ATOMIC_RELEASE);
	kern_return_t kr = kernel_thread_start_priority(touch_thread, NULL, FTB_TOUCH_THREAD_PRI, &thread);
	int used_pri = FTB_TOUCH_THREAD_PRI;
	if (kr != KERN_SUCCESS) {
		used_pri = 31;
		kr = kernel_thread_start(touch_thread, NULL, &thread);
	}
	if (kr != KERN_SUCCESS) {
		__atomic_store_n(&touch.active, false, __ATOMIC_RELEASE);
		__atomic_store_n(&touch.thread_exited, true, __ATOMIC_RELEASE);
		touch_disarm_irq();
		fts_set_scan(&touch.chip, FTS_SCAN_ACTIVE, FTS_SCAN_SENSE_OFF);
		spi->dma_error = touch.spi.dma_error;
		return false;
	}
	__atomic_store_n(&touch.started, true, __ATOMIC_RELEASE);
	thread_deallocate(thread);
	/* 严格保留 run-fuxi-revision.ps1 门禁正则匹配的原生日志行，扩展遥测另起一行输出 */
	printf("fuxi-touch: FTM5 sensing enabled, FIFO poll %u us\n", poll_us);
	printf("fuxi-touch: mode irq=%d (intid=%u) pri=%d game_mode=%u (rc=%d) rate=%u (rc=%d) idle_rc=%d\n",
	    irq_ok ? 1 : 0, FTB_IRQ_GIC_INTID, used_pri, game_mode, game_rc, report_rate, rate_rc, idle_rc);
	return true;
}

void hakios_fuxi_touch_on_panel_wake(void);
void
hakios_fuxi_touch_on_panel_wake(void)
{
	if (__atomic_load_n(&touch.started, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&touch.active, __ATOMIC_ACQUIRE)) {
		thread_wakeup((event_t)&touch);
	}
}

void
hakios_fuxi_touch_quiesce(void)
{
	if (!__atomic_exchange_n(&touch.started, false, __ATOMIC_ACQ_REL)) {
		return;
	}
	bool had_irq = touch.irq_armed;
	/* 严格按序关机：先禁 GPIO25 中断并 detach GIC SPI 240，再唤醒停止触控线程并还原引脚 */
	touch_disarm_irq();
	__atomic_store_n(&touch.active, false, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&touch);
	for (unsigned i = 0; i < 2000 &&
	    (__atomic_load_n(&touch.polling, __ATOMIC_ACQUIRE) ||
	     !__atomic_load_n(&touch.thread_exited, __ATOMIC_ACQUIRE)); i++) {
		delay_us(NULL, 10);
	}
	if (__atomic_load_n(&touch.polling, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&touch.thread_exited, __ATOMIC_ACQUIRE)) {
		printf("fuxi-touch: transfer still active at return (polling=%u exited=%u), keeping its DMA pages through reset\n",
		    (unsigned)__atomic_load_n(&touch.polling, __ATOMIC_ACQUIRE),
		    (unsigned)__atomic_load_n(&touch.thread_exited, __ATOMIC_ACQUIRE));
		return;
	}
	uint32_t avg_us = touch.move_dt_samples ?
	    (uint32_t)(touch.move_dt_ns_sum / touch.move_dt_samples / 1000ULL) : 0u;
	uint32_t est_hz = avg_us ? (1000000u / avg_us) : 0u;
	/* 严格保留 run-fuxi-revision.ps1 门禁正则匹配的原生日志行，扩展统计另起一行输出 */
	printf("fuxi-touch: FIFO polls=%u, input events=%u\n", touch.polls, touch.events);
	printf("fuxi-touch: stats irq=%d irqs=%u spurious=%u fallback=%d avg_move=%u us (~%u Hz) min_move=%u us samples=%u fast=%u\n",
	    had_irq ? 1 : 0, touch.irq_count, touch.irq_spurious,
	    touch.irq_fallback ? 1 : 0, avg_us, est_hz, touch.move_dt_min_us, touch.move_dt_samples, touch.move_dt_fast);
	uint32_t active_avg_us = touch.move_active_samples ?
	    (uint32_t)(touch.move_active_ns_sum / touch.move_active_samples / 1000ULL) : 0u;
	uint32_t active_hz = active_avg_us ? (1000000u / active_avg_us) : 0u;
	printf("fuxi-touch: r906-active-cadence active_avg=%u us (~%u Hz) active_samples=%u game_mode=%u\n",
	    active_avg_us, active_hz, touch.move_active_samples, touch_game_mode_arg());
	fts_set_scan(&touch.chip, FTS_SCAN_ACTIVE, FTS_SCAN_SENSE_OFF);
	release_touch(&touch.spi, &touch.dma, &touch.board, false);
}

void
hakios_fuxi_touch_init(void)
{
	DTEntry arm_io;
	const void *type;
	unsigned size;
	unsigned requested = 0;
	if (!PE_parse_boot_argn("fuxi_touch", &requested, sizeof(requested)) || requested < 1 || requested > 2 ||
	    SecureDTLookupEntry(NULL, "/arm-io", &arm_io) != kSuccess ||
	    SecureDTGetProperty(arm_io, "device_type", &type, &size) != kSuccess ||
	    size != sizeof("fuxi") || memcmp(type, "fuxi", size) != 0) {
		return;
	}

	const uint8_t *db = (const void *)ml_io_map_wcomb(CMD_DB_BASE, CMD_DB_SIZE);
	QcomRpmhResource vdd = {0}, avdd = {0};
	if (!db || qcom_cmd_db_find(db, CMD_DB_SIZE, FTB_VDD_RPMH_RESOURCE, &vdd) ||
	    qcom_cmd_db_find(db, CMD_DB_SIZE, FTB_AVDD_RPMH_RESOURCE, &avdd) ||
	    vdd.address != FTB_VDD_RPMH_ADDR || avdd.address != FTB_AVDD_RPMH_ADDR) {
		printf("fuxi-touch: FTM5 power resources unavailable\n");
		return;
	}
	void *gcc = (void *)ml_io_map(TB_GCC_BASE, 0x53000);
	void *drv = (void *)ml_io_map(APPS_RSC_DRV2, 0x10000);
	void *pins = (void *)ml_io_map(ftb_tlmm_ctl(FTB_GPIO_SPI_MISO), 4 * FTB_GPIO_STRIDE);
	/* 严格 16KB (0x3fff) 页对齐同时映射 GPIO24 (reset @0x0f118000) 与 GPIO25 (irq @0x0f119000) */
	uint64_t rst_pa = ftb_tlmm_ctl(FTB_GPIO_RESET);
	uint64_t rst_page = rst_pa & ~0x3fffULL;
	void *gpio24_page = (void *)ml_io_map((vm_offset_t)rst_page, 0x4000u);
	void *rst_va = gpio24_page ? (void *)((uintptr_t)gpio24_page + (size_t)(rst_pa - rst_page)) : NULL;
	void *irq_va = gpio24_page ? (void *)((uintptr_t)gpio24_page + (size_t)(ftb_tlmm_ctl(FTB_GPIO_IRQ) - rst_page)) : NULL;
	struct fuxi_spi spi = {
		.engine = {
			.se = { (void *)ml_io_map(FTB_SE_BASE, FTB_SE_SIZE), mmio_read, mmio_write, delay_us },
			.wrapper = { (void *)ml_io_map(FTB_QUP_WRAPPER_BASE, 0x2000), mmio_read, mmio_write, delay_us },
			.poll_limit = 10000,
			.poll_only = 1,
		},
		.reset_pin = rst_va,
	};
	if (!gcc || !drv || !pins || !spi.engine.se.ctx || !spi.engine.wrapper.ctx || !spi.reset_pin || !irq_va) {
		printf("fuxi-touch: could not map the FTM5 control blocks\n");
		return;
	}

	bool vdd_on = vote_rail(drv, vdd.address, true, true);
	bool avdd_on = vdd_on && vote_rail(drv, avdd.address, false, true);
	if (!avdd_on) {
		printf("fuxi-touch: FTM5 power vote timed out (vdd=%d)\n", vdd_on);
		if (vdd_on) {
			vote_rail(drv, vdd.address, true, false);
		}
		return;
	}
	delay_ms(NULL, FTB_POWER_SETTLE_MS);

	struct fuxi_dma dma = {0};
	struct fuxi_touch_board_state board = {
		.gcc = gcc, .drv = drv, .pins = pins, .irq_pin = irq_va,
		.pll = mmio_read(gcc, TB_GCC_GPLL0_ENABLE),
		.clocks = mmio_read(gcc, TB_GCC_VOTE_ENABLE),
	};
	mmio_write(gcc, TB_GCC_GPLL0_ENABLE, board.pll | 1u);
	mmio_write(gcc, TB_GCC_VOTE_ENABLE, board.clocks | TB_VOTE_ALL);
	if (wait_for(gcc, TB_GCC_GPLL0_MODE, 1u << 31, 1u << 31, 10000) && spi_clocks_ready(gcc)) {
		board.pins_changed = true;
		board.reset_cfg = mmio_read(spi.reset_pin, 0);
		board.reset_level = mmio_read(spi.reset_pin, 4) & 2u;
		board.irq_pin_changed = true;
		board.irq_cfg = mmio_read(irq_va, 0);
		board.irq_intr_cfg = mmio_read(irq_va, FTB_TLMM_INTR_CFG_OFF);
		for (unsigned i = 0; i < 4; i++) {
			uint32_t offset = i * FTB_GPIO_STRIDE;
			board.spi_pins[i] = mmio_read(pins, offset);
			mmio_write(pins, offset, tb_pin_cfg(TB_FUNC_QUP1_SE4, TB_DRIVE_6MA) | (i == 3 ? 3u : 1u));
		}
		mmio_write(spi.reset_pin, 4, 2);
		mmio_write(spi.reset_pin, 0, (1u << 9) | (3u << 6) | 3u);
		/* DT mi_ts_active: GPIO25 设为上拉输入 8mA (func=0, drive=3, pull=3, oe=0) */
		mmio_write(irq_va, 0, (3u << 6) | 3u);

		int rc = geni_spi_read_info(&spi.engine);
		if (!rc && spi.engine.info.fifo_disabled) {
			if (fuxi_dma_open(&dma, &spi.engine)) {
				printf("fuxi-touch: GENI SE DMA ready (stream %#x, context %u)\n", FTB_QUP_SMMU_SID, dma.bank);
			} else {
				rc = GENI_ERR_NOTSUP;
				printf("fuxi-touch: SPI4 DMA mapping unavailable (%s)\n", dma.stage);
			}
		}
		if (!rc) {
			rc = geni_spi_init(&spi.engine);
		}
		if (!rc) {
			uint64_t levels[TB_DFS_LEVELS];
			struct tb_clock_choice choice = {0};
			for (unsigned i = 0; i < TB_DFS_LEVELS; i++) {
				levels[i] = tb_dfs_level_hz(mmio_read(gcc, TB_S4_RCG + TB_RCG_PERF_CFG(i)),
				    mmio_read(gcc, TB_S4_RCG + TB_RCG_PERF_M(i)), mmio_read(gcc, TB_S4_RCG + TB_RCG_PERF_N(i)));
			}
			rc = tb_choose_clock(levels, TB_DFS_LEVELS, spi.engine.oversampling, FTB_SPI_HZ, &choice);
			if (!rc) {
				rc = geni_spi_set_clock(&spi.engine, FTB_SPI_HZ, (unsigned)choice.sclk_hz, choice.level);
			}
			if (!rc) {
				rc = geni_spi_setup(&spi.engine, FTB_SPI_MODE, 0);
			}
			if (!rc) {
				uint8_t tx[FTS_XFER_MAX], rx[FTS_XFER_MAX];
				struct fts_bus bus = { &spi, transfer, delay_ms, reset_pin };
				struct fts_chip chip = { .bus = &bus, .tx = tx, .rx = rx };
				int reset = fts_reset(&chip), id = fts_read_chip_id(&chip);
				printf("fuxi-touch: FTM5 reset=%d ID=%02x %02x status=%d SPI=%llu Hz\n",
				    reset, chip.id[0], chip.id[1], id, (unsigned long long)choice.actual_hz);
				if (requested == 2 && reset == 0 && id == 0 && start_touch_input(&spi, &dma, &board)) {
					return;
				}
			}
		}
		if (rc) {
			printf("fuxi-touch: GENI setup status=%d version=%#x fifo_disabled=%u\n",
			    rc, spi.engine.info.qup_hw_version, spi.engine.info.fifo_disabled);
		}
	} else {
		printf("fuxi-touch: SPI clocks did not acknowledge the vote\n");
	}
	release_touch(&spi, &dma, &board, true);
}
