/*
 * SM8550 (Xiaomi 13 / fuxi) WCN7850 Bluetooth HSUART driver (QUP2 SE6 @ 0x00898000).
 *
 * Implements:
 *   - GCC QUP2 SE6 clocks (7.3728 MHz -> 115200 bps, 51.2 MHz -> 3.2 Mbps)
 *   - TLMM pins gpio76..79 (CTS/RTS/TX/RX, func 1) & gpio81 (bt_en; never touches Wi-Fi wl_en/supplies)
 *   - GENI v3 UART FIFO engine (8N1, little-endian 4-byte FIFO packing, hardware/manual RFR)
 *   - QCA WCN7850 EDL handshake (0xFC00/0x19 version, 0xFC48 3.2 Mbps baudrate,
 *     /fw/hmtbtfw20.tlv rampatch + /fw/hmtnv20.bin NVM download, 0xFC17 disable soc logging)
 *   - Standard HCI bring-up (HCI_Reset, Read_BD_ADDR, Read_Local_Version, BLE active scan self-test)
 *   - /dev/hakios-bt character device (raw H4 HCI packet read/write bridge for userland)
 *
 * Activated by boot-arg `fuxi_bt=1`. Starts after a short delay so WCN7850 Wi-Fi power rails are up.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/select.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, uint32_t *flags);
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
#include "hakios_r954_k57_io_display.h"
#include "hakios_r957_k63_subwatt.h"
static uint32_t fbt_k63_wakeups_en = 1u;
static uint32_t fbt_k57_dark_poll_en = 1u;
static int fbt_k57_cfg_inited = 0;
static uint64_t fbt_k57_last_io_ms = 0ull;

/* ---- SM8550 fuxi Bluetooth hardware map (verified from gcc-sm8550.c & fuxi DTB) ---- */

#define FUXI_GCC_BASE                   0x00100000ULL
#define GCC_GPLL0_MODE                  0x00000u
#define GCC_APCS_CLK_ENA_VOTE           0x00052010u
#define GCC_APCS_GPLL_ENA_VOTE          0x00052018u
#define GCC_QUP2_CORE_2X_CBCR           0x00023004u
#define GCC_QUP2_M_AHB_CBCR             0x000233ccu
#define GCC_QUP2_S_AHB_CBCR             0x000233d0u
#define GCC_QUP2_CORE_CBCR              0x000233d4u
#define GCC_QUP2_S6_CBCR                0x0001e754u
#define GCC_QUP2_S6_CMD_RCGR            0x0001e760u
#define GCC_QUP2_S6_CFG_RCGR            0x0001e764u
#define GCC_QUP2_S6_M                   0x0001e768u
#define GCC_QUP2_S6_N                   0x0001e76cu
#define GCC_QUP2_S6_D                   0x0001e770u
#define GCC_QUP2_S6_CMD_DFSR            0x0001e774u

#define FUXI_TLMM_BASE                  0x0f100000ULL
#define GPIO_BT_CTS                     76u
#define GPIO_BT_RTS                     77u
#define GPIO_BT_TX                      78u
#define GPIO_BT_RX                      79u
#define GPIO_BT_EN                      81u
#define GPIO_BT_SW_CTRL                 82u

#define FUXI_QUP2_SE6_BASE              0x00898000ULL
#define FUXI_QUP2_SE6_SIZE              0x00004000ULL

/* ---- GENI UART registers (Linux v6.12 qcom_geni_serial.c / geni-se.h) ---- */

#define GENI_FORCE_DEFAULT_REG          0x0020u
#define GENI_OUTPUT_CTRL                0x0024u
#define SE_GENI_CGC_CTRL                0x0028u
#define SE_GENI_STATUS                  0x0040u
#define GENI_SER_M_CLK_CFG              0x0048u
#define GENI_SER_S_CLK_CFG              0x004cu
#define GENI_IF_DISABLE_RO              0x0064u
#define GENI_FW_REVISION_RO             0x0068u
#define SE_GENI_CLK_SEL                 0x007cu
#define SE_UART_LOOPBACK_CFG            0x022cu
#define SE_GENI_DMA_MODE_EN             0x0258u
#define SE_UART_TX_TRANS_CFG            0x025cu
#define SE_GENI_TX_PACKING_CFG0         0x0260u
#define SE_GENI_TX_PACKING_CFG1         0x0264u
#define SE_UART_TX_WORD_LEN             0x0268u
#define SE_UART_TX_STOP_BIT_LEN         0x026cu
#define SE_UART_TX_TRANS_LEN            0x0270u
#define SE_UART_RX_TRANS_CFG            0x0280u
#define SE_GENI_RX_PACKING_CFG0         0x0284u
#define SE_GENI_RX_PACKING_CFG1         0x0288u
#define SE_UART_RX_WORD_LEN             0x028cu
#define SE_UART_RX_STALE_CNT            0x0294u
#define SE_UART_TX_PARITY_CFG           0x02a4u
#define SE_UART_RX_PARITY_CFG           0x02a8u
#define SE_UART_MANUAL_RFR              0x02acu
#define SE_GENI_M_CMD0                  0x0600u
#define SE_GENI_M_CMD_CTRL_REG          0x0604u
#define SE_GENI_M_IRQ_STATUS            0x0610u
#define SE_GENI_M_IRQ_EN                0x0614u
#define SE_GENI_M_IRQ_CLEAR             0x0618u
#define SE_GENI_S_CMD0                  0x0630u
#define SE_GENI_S_CMD_CTRL_REG          0x0634u
#define SE_GENI_S_IRQ_STATUS            0x0640u
#define SE_GENI_S_IRQ_EN                0x0644u
#define SE_GENI_S_IRQ_CLEAR             0x0648u
#define SE_GENI_TX_FIFO                 0x0700u
#define SE_GENI_RX_FIFO                 0x0780u
#define SE_GENI_TX_FIFO_STATUS          0x0800u
#define SE_GENI_RX_FIFO_STATUS          0x0804u
#define SE_GENI_TX_WATERMARK            0x080cu
#define SE_GENI_RX_WATERMARK            0x0810u
#define SE_GENI_RX_RFR_WATERMARK        0x0814u
#define SE_GENI_IOS                     0x0908u
#define SE_GSI_EVENT_EN                 0x0e18u
#define SE_IRQ_EN                       0x0e1cu
#define SE_DMA_GENERAL_CFG              0x0e30u
#define SE_HW_PARAM_0                   0x0050u
#define SE_HW_PARAM_1                   0x0054u

#define GENI_M_CMD_DONE                 (1u << 0)
#define GENI_M_CMD_CANCEL_DONE          (1u << 4)
#define GENI_M_CMD_ABORT_DONE           (1u << 5)
#define GENI_S_CMD_DONE                 (1u << 0)
#define GENI_S_CMD_CANCEL_DONE          (1u << 4)
#define GENI_S_CMD_ABORT_DONE           (1u << 5)
#define GENI_S_RX_FIFO_WATERMARK        (1u << 26)
#define GENI_S_RX_FIFO_LAST             (1u << 27)
#define GENI_M_CMD_ACTIVE               (1u << 0)
#define GENI_S_CMD_ACTIVE               (1u << 12)

/* 4 bytes/word, 8-bit little-endian packing (geni_se_config_packing(8, 4, false, true, true)) */
#define GENI_UART_PACK_CFG0             0x0004380eu
#define GENI_UART_PACK_CFG1             0x000c3e0eu

/* ---- HCI / QCA WCN7850 protocol constants (Linux v6.12 btqca.h) ---- */

#define H4_CMD_PKT                      0x01u
#define H4_ACL_PKT                      0x02u
#define H4_SCO_PKT                      0x03u
#define H4_EVT_PKT                      0x04u
#define QCA_IBS_WAKE_ACK                0xfcu
#define QCA_IBS_WAKE_IND                0xfdu
#define QCA_IBS_SLEEP_IND               0xfeu

#define HCI_EVT_CMD_COMPLETE            0x0eu
#define HCI_EVT_CMD_STATUS              0x0fu
#define HCI_EVT_LE_META                 0x3eu
#define HCI_EVT_VENDOR                  0xffu

#define HCI_OP_RESET                    0x0c03u
#define HCI_OP_SET_EVENT_MASK           0x0c01u
#define HCI_OP_WRITE_INQ_MODE           0x0c45u
#define HCI_OP_INQUIRY                  0x0401u
#define HCI_OP_INQUIRY_CANCEL           0x0402u
#define HCI_OP_READ_LOCAL_VER           0x1001u
#define HCI_OP_READ_BD_ADDR             0x1009u
#define HCI_OP_LE_SET_EVENT_MASK        0x2001u
#define HCI_OP_LE_SET_RAND_ADDR         0x2005u
#define HCI_OP_LE_SET_SCAN_PARAM        0x200bu
#define HCI_OP_LE_SET_SCAN_ENABLE       0x200cu
#define HCI_OP_LE_SET_EXT_SCAN_PARAM    0x2041u
#define HCI_OP_LE_SET_EXT_SCAN_ENABLE   0x2042u

#define QCA_EDL_PATCH_CMD               0xfc00u
#define QCA_EDL_NVM_ACCESS              0xfc0bu
#define QCA_EDL_WRITE_BD_ADDR           0xfc14u
#define QCA_EDL_SET_BAUDRATE            0xfc48u
#define QCA_PRE_SHUTDOWN_CMD            0xfc08u
#define QCA_DISABLE_LOGGING             0xfc17u
#define QCA_EDL_VER_REQ                 0x19u
#define QCA_EDL_TLV_REQ                 0x1eu
#define QCA_EDL_GET_BUILD_INFO          0x20u
#define QCA_EDL_GET_BID_REQ             0x23u
#define QCA_TLV_MAX_SEG                 243u
#define QCA_BAUD_115200                 0x00u
#define QCA_BAUD_3200000                0x11u

#define FBT_RX_RING_SZ                  16384u

struct fbt_state {
	vm_offset_t gcc_low;
	vm_offset_t gcc_1e;
	vm_offset_t gcc_23;
	vm_offset_t gcc_vote;
	vm_offset_t se;
	vm_offset_t pin_cts;
	vm_offset_t pin_rts;
	vm_offset_t pin_tx;
	vm_offset_t pin_rx;
	vm_offset_t pin_en;
	vm_offset_t pin_sw;

	bool wanted;
	bool hw_up;
	bool ready;
	bool dev_registered;
	int dev_major;
	uint32_t baud;
	bool dfs_enabled;
	uint64_t dfs_hz[8];
	uint32_t tx_fifo_depth;
	uint32_t rx_fifo_depth;
	uint32_t rx_bytes_total;
	uint32_t tx_bytes_total;
	uint32_t rx_err_irqs;
	uint32_t rx_ring_drops;
	bool ibs_active;
	bool soc_asleep;
	uint32_t ibs_sleep_ind;
	uint32_t ibs_wake_ind;
	uint32_t ibs_wake_ack_rx;
	uint32_t ibs_wake_ack_tx;

	uint8_t bdaddr[6];
	uint32_t soc_id;
	uint16_t rom_ver;
	uint16_t patch_ver;

	/* Software RX ring fed by UART FIFO drainer */
	uint8_t rx_ring[FBT_RX_RING_SZ];
	uint32_t rx_head;
	uint32_t rx_tail;

	/* Clean H4 RX ring fed to userland bluetoothd (/dev/hakios-bt-out & /dev/hakios-bt) */
	uint8_t user_rx[FBT_RX_RING_SZ];
	uint32_t user_rx_head;
	uint32_t user_rx_tail;
	struct selinfo rx_sel;
	uint32_t user_rx_wait;
	uint32_t ready_wait;
	uint32_t rx_poll_wait;
	uint32_t user_cmd_count;
	uint32_t user_vendor_ack_count;
	uint32_t user_rx_bytes;
	bool user_rand_addr_set;
	bool user_leg_scan_en;
	bool user_ext_scan_en;
	uint32_t suppress_2005_cc;
	uint32_t suppress_200c_cc;
	uint32_t suppress_2042_cc;
	uint32_t suppress_fc14_cc;
	bool need_reseed_bdaddr;
	uint32_t user_acl_tx_count;
	uint32_t user_acl_rx_count;
	uint32_t user_acl_tx_bytes;
	uint32_t user_acl_rx_bytes;
	uint32_t user_l2cap_sig_logs;

	volatile uint32_t running;
};

static struct fbt_state fbt;
static LCK_GRP_DECLARE(fbt_lck_grp, "fuxi-bt");
static LCK_MTX_DECLARE(fbt_lock, &fbt_lck_grp);

static inline uint32_t
fbt_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v;
	__asm__ volatile ("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
	return v;
}

static inline void
fbt_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile ("str %w0, [%1]" : : "r"(v), "r"(base + off) : "memory");
}

static inline void
fbt_sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static inline void
fbt_sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static uint64_t
fbt_now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* ---- 1. GCC clocks & TLMM pins for QUP2 SE6 (hsuart0) ---- */

static uint64_t
fbt_dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg)
{
	unsigned src = (cfg >> 8) & 7u;
	unsigned mode = (cfg >> 12) & 3u;
	unsigned hid = cfg & 0x1fu;
	uint64_t prate = (src == 0) ? 19200000ULL : (src == 1) ? 600000000ULL : (src == 6) ? 300000000ULL : 0ULL;
	if (prate == 0) return 0;
	if (hid != 0) prate = (prate * 2ULL) / (hid + 1u);
	if (mode != 0) {
		uint32_t m = mreg & 0xffffu;
		uint32_t n = ((~nreg) & 0xffffu) + m;
		if (n != 0) prate = (prate * m) / n;
	}
	return prate;
}

static inline vm_offset_t
fbt_gcc_page(uint32_t off)
{
	switch (off >> 12) {
	case 0x00u: return fbt.gcc_low;
	case 0x1eu: return fbt.gcc_1e;
	case 0x23u: return fbt.gcc_23;
	case 0x52u: return fbt.gcc_vote;
	default:    return 0;
	}
}

static inline uint32_t
fbt_gcc_rd(uint32_t off)
{
	return fbt_rd(fbt_gcc_page(off), off & 0xfffu);
}

static inline void
fbt_gcc_wr(uint32_t off, uint32_t v)
{
	fbt_wr(fbt_gcc_page(off), off & 0xfffu, v);
}

static bool
fbt_gcc_wait_cbcr(uint32_t cbcr)
{
	for (unsigned i = 0; i < 400; i++) {
		uint32_t v = fbt_gcc_rd(cbcr);
		/* 与 hakios.fuxi_audio.c 一致：CLK_OFF(bit31)==0 或 HW_CTL(bit1)==1 均视为已就绪 */
		if ((v & (1u << 31)) == 0u || (v & 2u) != 0u) {
			return true;
		}
		fbt_sleep_us(50);
	}
	return false;
}

static bool
fbt_gcc_set_se6_rate(uint32_t baud)
{
	if (fbt.dfs_enabled) {
		return true;
	}
	uint32_t m, n;
	if (baud == 3200000u) {
		/* 51.2 MHz = 300 MHz * 64 / 375 (div=1, os=16 -> 3.2 Mbps) */
		m = 64u;
		n = 375u;
	} else {
		/* 7.3728 MHz = 300 MHz * 384 / 15625 (div=4, os=16 -> 115200 bps) */
		m = 384u;
		n = 15625u;
	}
	/* parent_map_8: src=6 (GPLL0_EVEN=300MHz), hid=1 (div=1), mode=2 (dual-edge MND) */
	fbt_gcc_wr(GCC_QUP2_S6_M, m & 0xffffu);
	fbt_gcc_wr(GCC_QUP2_S6_N, (~(n - m)) & 0xffffu);
	fbt_gcc_wr(GCC_QUP2_S6_D, (~n) & 0xffffu);
	fbt_gcc_wr(GCC_QUP2_S6_CFG_RCGR, (2u << 12) | (6u << 8) | 1u);
	fbt_gcc_wr(GCC_QUP2_S6_CMD_RCGR, 1u);
	for (unsigned i = 0; i < 200; i++) {
		if ((fbt_gcc_rd(GCC_QUP2_S6_CMD_RCGR) & 1u) == 0u) {
			return true;
		}
		fbt_sleep_us(50);
	}
	return false;
}

static bool
fbt_clocks_and_pins_up(void)
{
	/* Enable GPLL0 and wait for lock (exact sequence from hakios.fuxi_audio.c L858-861) */
	fbt_gcc_wr(GCC_APCS_GPLL_ENA_VOTE, fbt_gcc_rd(GCC_APCS_GPLL_ENA_VOTE) | 1u);
	for (unsigned i = 0; i < 1000 && !(fbt_gcc_rd(GCC_GPLL0_MODE) & (1u << 31)); i++) {
		fbt_sleep_us(10);
	}
	uint32_t ena = fbt_gcc_rd(GCC_APCS_CLK_ENA_VOTE);
	const uint32_t mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10);
	fbt_gcc_wr(GCC_APCS_CLK_ENA_VOTE, ena | mask);

	uint32_t dfsr = fbt_gcc_rd(GCC_QUP2_S6_CMD_DFSR);
	fbt.dfs_enabled = (dfsr & 1u) != 0u;
	if (fbt.dfs_enabled) {
		for (unsigned l = 0; l < 8; l++) {
			fbt.dfs_hz[l] = fbt_dfs_level_hz(
			    fbt_gcc_rd(GCC_QUP2_S6_CMD_RCGR + 0x1cu + 4u * l),
			    fbt_gcc_rd(GCC_QUP2_S6_CMD_RCGR + 0x5cu + 4u * l),
			    fbt_gcc_rd(GCC_QUP2_S6_CMD_RCGR + 0x9cu + 4u * l));
		}
		printf("fuxi-bt: QUP2 SE6 DFS enabled (dfsr=%#x) L0..7=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
		    dfsr, fbt.dfs_hz[0], fbt.dfs_hz[1], fbt.dfs_hz[2], fbt.dfs_hz[3],
		    fbt.dfs_hz[4], fbt.dfs_hz[5], fbt.dfs_hz[6], fbt.dfs_hz[7]);
	} else if (!fbt_gcc_set_se6_rate(115200u)) {
		printf("fuxi-bt: GCC QUP2 SE6 RCG update timeout\n");
		return false;
	}
	bool ok = fbt_gcc_wait_cbcr(GCC_QUP2_M_AHB_CBCR) &&
	    fbt_gcc_wait_cbcr(GCC_QUP2_S_AHB_CBCR) &&
	    fbt_gcc_wait_cbcr(GCC_QUP2_CORE_CBCR) &&
	    fbt_gcc_wait_cbcr(GCC_QUP2_CORE_2X_CBCR) &&
	    fbt_gcc_wait_cbcr(GCC_QUP2_S6_CBCR);
	printf("fuxi-bt: GCC CBCR ok=%u m_ahb=%#x s_ahb=%#x core=%#x core2x=%#x s6=%#x\n",
	    (unsigned)ok,
	    fbt_gcc_rd(GCC_QUP2_M_AHB_CBCR), fbt_gcc_rd(GCC_QUP2_S_AHB_CBCR),
	    fbt_gcc_rd(GCC_QUP2_CORE_CBCR), fbt_gcc_rd(GCC_QUP2_CORE_2X_CBCR),
	    fbt_gcc_rd(GCC_QUP2_S6_CBCR));
	if (!ok) {
		return false;
	}

	/* Configure TLMM gpio76..79 -> QUP2 SE6 UART (func 1), mapped 1 page per pin */
	fbt_wr(fbt.pin_cts, 0u, (1u << 2) | 1u); /* CTS input, pull-down */
	fbt_wr(fbt.pin_rts, 0u, (1u << 2) | 0u); /* RTS output, no-pull */
	fbt_wr(fbt.pin_tx,  0u, (1u << 2) | 0u); /* TX output, no-pull */
	fbt_wr(fbt.pin_rx,  0u, (1u << 2) | 3u); /* RX input, pull-up */

	uint32_t sw_io = fbt_rd(fbt.pin_sw, 4u);
	uint32_t en_pre_cfg = fbt_rd(fbt.pin_en, 0u);
	uint32_t en_pre_io = fbt_rd(fbt.pin_en, 4u);
	printf("fuxi-bt: TLMM pre bt_en(cfg=%#x io=%#x) sw_ctrl(io=%#x)\n", en_pre_cfg, en_pre_io, sw_io);

	/* Pulse bt_en (gpio81): output low 15 ms -> high 160 ms (WCN7850 BT cold reset) */
	fbt_wr(fbt.pin_en, 4u, 0u);
	fbt_wr(fbt.pin_en, 0u, (1u << 9) | (0u << 6) | 0u);
	fbt_sleep_ms(15);
	fbt_wr(fbt.pin_en, 4u, 2u);
	fbt_sleep_ms(160);
	return true;
}

/* ---- 2. GENI UART FIFO engine ---- */

static void
fbt_uart_set_baud(uint32_t baud)
{
	uint32_t div = (baud == 3200000u) ? 1u : 4u;
	if (fbt.dfs_enabled) {
		/* 在 DFS 硬件频率表中自动寻找与 baud*16 误差最小的 (level, div) 组合 */
		uint64_t target = (uint64_t)baud * 16ULL;
		unsigned best_l = 0;
		uint32_t best_div = 1u;
		uint64_t best_err = ~0ULL;
		for (unsigned l = 0; l < 8; l++) {
			uint64_t hz = fbt.dfs_hz[l];
			if (hz < target / 2ULL) continue;
			uint32_t d = (uint32_t)((hz + target / 2ULL) / target);
			if (d == 0u) d = 1u;
			if (d > 0xfffu) continue;
			uint64_t got = hz / d;
			uint64_t err = (got > target) ? (got - target) : (target - got);
			if (err < best_err) {
				best_err = err;
				best_l = l;
				best_div = d;
			}
		}
		fbt_wr(fbt.se, SE_GENI_CLK_SEL, best_l);
		div = best_div;
		printf("fuxi-bt: DFS baud=%u -> level=%u(%llu Hz) div=%u (err=%llu Hz)\n",
		    baud, best_l, fbt.dfs_hz[best_l], div, best_err);
	} else {
		(void)fbt_gcc_set_se6_rate(baud);
	}
	uint32_t clk_cfg = 1u | (div << 4);
	fbt_wr(fbt.se, GENI_SER_M_CLK_CFG, clk_cfg);
	fbt_wr(fbt.se, GENI_SER_S_CLK_CFG, clk_cfg);
	fbt.baud = baud;
}

static void
fbt_uart_drain_rx(void)
{
	uint32_t s_irq = fbt_rd(fbt.se, SE_GENI_S_IRQ_STATUS);
	/* Bit 28=RX_FIFO_RD_ERR, Bit 29=RX_FIFO_WR_ERR(overrun) */
	if (s_irq & ((1u << 28) | (1u << 29))) {
		fbt.rx_err_irqs++;
	}
	uint32_t st = fbt_rd(fbt.se, SE_GENI_RX_FIFO_STATUS);
	uint32_t wc = st & 0x1ffffffu;
	bool last = (st & (1u << 31)) != 0u;
	uint32_t last_valid = (st >> 28) & 0x7u;

	if (wc == 0u) {
		if (s_irq != 0u) {
			fbt_wr(fbt.se, SE_GENI_S_IRQ_CLEAR, s_irq);
		}
		return;
	}
	uint32_t total = wc * 4u;
	if (last && last_valid != 0u && last_valid < 4u) {
		total -= (4u - last_valid);
	}
	for (uint32_t w = 0; w < wc; w++) {
		uint32_t word = fbt_rd(fbt.se, SE_GENI_RX_FIFO);
		uint32_t take = (total >= 4u) ? 4u : total;
		for (uint32_t b = 0; b < take; b++) {
			uint32_t next = (fbt.rx_head + 1u) % FBT_RX_RING_SZ;
			if (next != fbt.rx_tail) {
				fbt.rx_ring[fbt.rx_head] = (uint8_t)((word >> (8u * b)) & 0xffu);
				fbt.rx_head = next;
			} else {
				fbt.rx_ring_drops++;
			}
			fbt.rx_bytes_total++;
		}
		total -= take;
	}
	if (s_irq != 0u) {
		fbt_wr(fbt.se, SE_GENI_S_IRQ_CLEAR, s_irq);
	}
}

static uint32_t
fbt_rx_avail(void)
{
	fbt_uart_drain_rx();
	return (fbt.rx_head - fbt.rx_tail) % FBT_RX_RING_SZ;
}

static bool
fbt_rx_read_exact(uint8_t *dst, uint32_t len, uint32_t timeout_ms)
{
	uint64_t deadline = fbt_now_ms() + timeout_ms;
	uint32_t got = 0;

	while (got < len) {
		fbt_uart_drain_rx();
		while (got < len && fbt.rx_tail != fbt.rx_head) {
			dst[got++] = fbt.rx_ring[fbt.rx_tail];
			fbt.rx_tail = (fbt.rx_tail + 1u) % FBT_RX_RING_SZ;
		}
		if (got >= len) {
			return true;
		}
		if (fbt_now_ms() >= deadline) {
			return false;
		}
		/* 3.2 Mbps = 320 B/ms，64 B FIFO 仅容纳 200 us 数据，轮询间隔必须 <= 20 us 防止 overrun */
		fbt_sleep_us(20);
	}
	return true;
}

static void
fbt_rx_flush(void)
{
	for (unsigned i = 0; i < 4; i++) {
		fbt_uart_drain_rx();
		fbt.rx_tail = fbt.rx_head;
		fbt_sleep_us(200);
	}
}

static bool
fbt_uart_init(void)
{
	uint32_t fw_rev = fbt_rd(fbt.se, GENI_FW_REVISION_RO);
	uint32_t proto = (fw_rev >> 8) & 0xffu;
	uint32_t if_dis = fbt_rd(fbt.se, GENI_IF_DISABLE_RO);
	uint32_t hw0 = fbt_rd(fbt.se, SE_HW_PARAM_0);
	uint32_t hw1 = fbt_rd(fbt.se, SE_HW_PARAM_1);
	uint32_t ios = fbt_rd(fbt.se, SE_GENI_IOS);

	fbt.tx_fifo_depth = (hw0 >> 16) & 0x3fu;
	fbt.rx_fifo_depth = (hw1 >> 16) & 0x3fu;
	if (fbt.tx_fifo_depth < 4u) fbt.tx_fifo_depth = 16u;
	if (fbt.rx_fifo_depth < 4u) fbt.rx_fifo_depth = 16u;

	printf("fuxi-bt: QUP2 SE6 fw=%#x(proto=%u) if_dis=%#x fifo=%u/%u ios=%#x\n",
	    fw_rev, proto, if_dis, fbt.tx_fifo_depth, fbt.rx_fifo_depth, ios);
	if (proto != 2u || (if_dis & 1u) != 0u) {
		printf("fuxi-bt: QUP2 SE6 not UART FIFO capable (proto=%u if_dis=%#x)\n", proto, if_dis);
		return false;
	}

	/* Abort any lingering M/S commands */
	if (fbt_rd(fbt.se, SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) {
		fbt_wr(fbt.se, SE_GENI_M_CMD_CTRL_REG, 1u << 2);
		for (unsigned i = 0; i < 100 && !(fbt_rd(fbt.se, SE_GENI_M_IRQ_STATUS) & GENI_M_CMD_CANCEL_DONE); i++) {
			fbt_sleep_us(100);
		}
		if (fbt_rd(fbt.se, SE_GENI_STATUS) & GENI_M_CMD_ACTIVE) {
			fbt_wr(fbt.se, SE_GENI_M_CMD_CTRL_REG, 1u << 1);
			fbt_sleep_ms(2);
		}
	}
	if (fbt_rd(fbt.se, SE_GENI_STATUS) & GENI_S_CMD_ACTIVE) {
		fbt_wr(fbt.se, SE_GENI_S_CMD_CTRL_REG, 1u << 2);
		for (unsigned i = 0; i < 100 && !(fbt_rd(fbt.se, SE_GENI_S_IRQ_STATUS) & GENI_S_CMD_CANCEL_DONE); i++) {
			fbt_sleep_us(100);
		}
		if (fbt_rd(fbt.se, SE_GENI_STATUS) & GENI_S_CMD_ACTIVE) {
			fbt_wr(fbt.se, SE_GENI_S_CMD_CTRL_REG, 1u << 1);
			fbt_sleep_ms(2);
		}
	}

	fbt_wr(fbt.se, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	fbt_wr(fbt.se, SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
	fbt_wr(fbt.se, SE_GSI_EVENT_EN, 0u);
	fbt_wr(fbt.se, SE_GENI_DMA_MODE_EN, 0u); /* FIFO mode */
	fbt_wr(fbt.se, SE_GENI_CGC_CTRL, 0x7fu);
	fbt_wr(fbt.se, GENI_OUTPUT_CTRL, 0x7fu);
	fbt_wr(fbt.se, GENI_FORCE_DEFAULT_REG, 1u);
	fbt_wr(fbt.se, SE_GENI_CLK_SEL, 0u);
	fbt_wr(fbt.se, SE_IRQ_EN, 0u); /* Pure polling mode (no GIC contention) */
	fbt_wr(fbt.se, SE_GENI_M_IRQ_EN, 0u);
	fbt_wr(fbt.se, SE_GENI_S_IRQ_EN, 0u);

	fbt_wr(fbt.se, SE_GENI_TX_PACKING_CFG0, GENI_UART_PACK_CFG0);
	fbt_wr(fbt.se, SE_GENI_TX_PACKING_CFG1, GENI_UART_PACK_CFG1);
	fbt_wr(fbt.se, SE_GENI_RX_PACKING_CFG0, GENI_UART_PACK_CFG0);
	fbt_wr(fbt.se, SE_GENI_RX_PACKING_CFG1, GENI_UART_PACK_CFG1);
	fbt_wr(fbt.se, SE_GENI_RX_WATERMARK, 2u);
	fbt_wr(fbt.se, SE_GENI_RX_RFR_WATERMARK, fbt.rx_fifo_depth - 2u);
	fbt_wr(fbt.se, SE_UART_LOOPBACK_CFG, 0u);
	fbt_wr(fbt.se, SE_UART_TX_PARITY_CFG, 0u);
	fbt_wr(fbt.se, SE_UART_RX_PARITY_CFG, 0u);
	fbt_wr(fbt.se, SE_UART_TX_WORD_LEN, 8u);
	fbt_wr(fbt.se, SE_UART_RX_WORD_LEN, 8u);
	fbt_wr(fbt.se, SE_UART_TX_STOP_BIT_LEN, 0u); /* 1 stop bit */
	fbt_wr(fbt.se, SE_UART_RX_STALE_CNT, 160u);  /* 16 char times */
	fbt_wr(fbt.se, SE_UART_RX_TRANS_CFG, 0u);

	/* Enable HW CTS flow control when WCN7850 asserts CTS low, otherwise mask CTS cleanly */
	bool cts_low = ((fbt_rd(fbt.se, SE_GENI_IOS) & (1u << 2)) == 0u);
	fbt_wr(fbt.se, SE_UART_TX_TRANS_CFG, cts_low ? 0u : (1u << 1));
	fbt_wr(fbt.se, SE_UART_MANUAL_RFR, 0u); /* Auto RFR = ready */
	fbt_uart_set_baud(115200u);

	/* Start continuous UART RX (UART_START_READ = 1 << 27) */
	fbt_wr(fbt.se, SE_GENI_S_CMD0, 1u << 27);
	fbt_sleep_ms(5);
	printf("fuxi-bt: UART 115200 8N1 started (cts_low=%u ios=%#x status=%#x)\n",
	    (unsigned)cts_low, fbt_rd(fbt.se, SE_GENI_IOS), fbt_rd(fbt.se, SE_GENI_STATUS));
	return true;
}

static bool
fbt_uart_tx(const uint8_t *buf, uint32_t len)
{
	if (len == 0u) {
		return true;
	}
	/* Wait for previous TX to settle */
	for (unsigned i = 0; i < 5000 && (fbt_rd(fbt.se, SE_GENI_STATUS) & GENI_M_CMD_ACTIVE); i++) {
		fbt_uart_drain_rx();
		fbt_sleep_us(50);
	}
	fbt_wr(fbt.se, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
	fbt_wr(fbt.se, SE_UART_TX_TRANS_LEN, len);
	fbt_wr(fbt.se, SE_GENI_M_CMD0, 1u << 27); /* UART_START_TX */

	uint32_t sent = 0;
	uint64_t deadline = fbt_now_ms() + 1000u;
	while (sent < len) {
		fbt_uart_drain_rx();
		uint32_t wc = fbt_rd(fbt.se, SE_GENI_TX_FIFO_STATUS) & 0x1ffffffu;
		if (wc < fbt.tx_fifo_depth) {
			uint32_t word = 0;
			uint32_t take = (len - sent >= 4u) ? 4u : (len - sent);
			for (uint32_t b = 0; b < take; b++) {
				word |= (uint32_t)buf[sent + b] << (8u * b);
			}
			fbt_wr(fbt.se, SE_GENI_TX_FIFO, word);
			sent += take;
			fbt.tx_bytes_total += take;
		} else {
			if (fbt_now_ms() >= deadline) {
				printf("fuxi-bt: UART TX FIFO timeout sent=%u/%u ios=%#x st=%#x\n",
				    sent, len, fbt_rd(fbt.se, SE_GENI_IOS), fbt_rd(fbt.se, SE_GENI_STATUS));
				return false;
			}
			fbt_sleep_us(50);
		}
	}
	/* Wait for M_CMD_DONE */
	deadline = fbt_now_ms() + 1000u;
	while ((fbt_rd(fbt.se, SE_GENI_M_IRQ_STATUS) & GENI_M_CMD_DONE) == 0u) {
		fbt_uart_drain_rx();
		if (fbt_now_ms() >= deadline) {
			printf("fuxi-bt: UART TX done timeout len=%u ios=%#x st=%#x\n",
			    len, fbt_rd(fbt.se, SE_GENI_IOS), fbt_rd(fbt.se, SE_GENI_STATUS));
			return false;
		}
		fbt_sleep_us(50);
	}
	fbt_wr(fbt.se, SE_GENI_M_IRQ_CLEAR, GENI_M_CMD_DONE);
	return true;
}

/* ---- 3. Qualcomm H4 IBS (In-Band Sleep) & HCI packet send/receive ---- */

static bool
fbt_ibs_send_byte(uint8_t b)
{
	return fbt_uart_tx(&b, 1u);
}

/* 在 H4 包边界处理高通 IBS 单字节控制帧 (0xFE/0xFD/0xFC)，返回 true 表示已消费 */
static bool
fbt_ibs_handle_byte(uint8_t b)
{
	if (b == QCA_IBS_SLEEP_IND) {
		fbt.ibs_active = true;
		fbt.soc_asleep = true;
		fbt.ibs_sleep_ind++;
		return true;
	}
	if (b == QCA_IBS_WAKE_IND) {
		fbt.ibs_active = true;
		fbt.soc_asleep = false;
		fbt.ibs_wake_ind++;
		if (fbt_ibs_send_byte(QCA_IBS_WAKE_ACK)) {
			fbt.ibs_wake_ack_tx++;
		}
		return true;
	}
	if (b == QCA_IBS_WAKE_ACK) {
		fbt.ibs_active = true;
		fbt.soc_asleep = false;
		fbt.ibs_wake_ack_rx++;
		return true;
	}
	return false;
}

/* 向已进入 IBS 休眠的 WCN7850 发 0xFD 并等待 0xFC 唤醒应答 */
static void
fbt_ibs_wake_soc(void)
{
	if (!fbt.soc_asleep) {
		return;
	}
	for (unsigned attempt = 0; attempt < 3u && fbt.soc_asleep; attempt++) {
		(void)fbt_ibs_send_byte(QCA_IBS_WAKE_IND);
		uint64_t end = fbt_now_ms() + 40u;
		while (fbt.soc_asleep && fbt_now_ms() < end) {
			fbt_uart_drain_rx();
			if (fbt.rx_tail == fbt.rx_head) {
				fbt_sleep_us(50);
				continue;
			}
			uint8_t peek = fbt.rx_ring[fbt.rx_tail];
			if (peek == QCA_IBS_WAKE_ACK || peek == QCA_IBS_WAKE_IND || peek == QCA_IBS_SLEEP_IND) {
				fbt.rx_tail = (fbt.rx_tail + 1u) % FBT_RX_RING_SZ;
				(void)fbt_ibs_handle_byte(peek);
				if (!fbt.soc_asleep) {
					return;
				}
			} else {
				/* 芯片已开始发送正常 H4 字节，说明处于唤醒态 */
				fbt.soc_asleep = false;
				return;
			}
		}
	}
	fbt.soc_asleep = false;
}

static bool
fbt_hci_send_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen)
{
	uint8_t pkt[4 + 255];
	pkt[0] = H4_CMD_PKT;
	pkt[1] = (uint8_t)(opcode & 0xffu);
	pkt[2] = (uint8_t)((opcode >> 8) & 0xffu);
	pkt[3] = plen;
	if (plen > 0u && params != NULL) {
		memcpy(&pkt[4], params, plen);
	}
	fbt_ibs_wake_soc();
	return fbt_uart_tx(pkt, 4u + plen);
}

/* Reads next H4 event packet (handling QCA IBS 0xFC/0xFD/0xFE control bytes transparently). */
static bool
fbt_hci_recv_evt(uint8_t *evt_code, uint8_t *payload, uint8_t *plen, uint32_t timeout_ms)
{
	uint64_t deadline = fbt_now_ms() + timeout_ms;
	uint8_t hdr[2];

	while (fbt_now_ms() < deadline) {
		uint8_t b = 0;
		uint32_t rem = (uint32_t)(deadline - fbt_now_ms());
		if (!fbt_rx_read_exact(&b, 1u, rem ? rem : 1u)) {
			return false;
		}
		if (fbt_ibs_handle_byte(b)) {
			continue;
		}
		if (b == H4_EVT_PKT) {
			if (!fbt_rx_read_exact(hdr, 2u, 200u)) {
				return false;
			}
			uint8_t len = hdr[1];
			if (len > 0u && !fbt_rx_read_exact(payload, len, 300u)) {
				return false;
			}
			*evt_code = hdr[0];
			*plen = len;
			return true;
		}
	}
	return false;
}

/* Sends HCI command and waits for matching Command Complete (0x0E) event. */
static bool
fbt_hci_cmd_sync(uint16_t opcode, const uint8_t *params, uint8_t plen,
    uint8_t *rsp_buf, uint8_t *rsp_len, uint32_t timeout_ms)
{
	uint8_t ev = 0, elen = 0;
	uint8_t buf[260];
	uint64_t deadline = fbt_now_ms() + timeout_ms;

	if (!fbt_hci_send_cmd(opcode, params, plen)) {
		return false;
	}
	while (fbt_now_ms() < deadline) {
		uint32_t rem = (uint32_t)(deadline - fbt_now_ms());
		if (!fbt_hci_recv_evt(&ev, buf, &elen, rem ? rem : 1u)) {
			return false;
		}
		if (ev == HCI_EVT_CMD_COMPLETE && elen >= 3u) {
			uint16_t op = (uint16_t)buf[1] | ((uint16_t)buf[2] << 8);
			if (op == opcode) {
				uint8_t dlen = (uint8_t)(elen - 3u);
				if (rsp_buf != NULL && dlen > 0u) {
					memcpy(rsp_buf, &buf[3], dlen);
				}
				if (rsp_len != NULL) {
					*rsp_len = dlen;
				}
				return true;
			}
		}
	}
	return false;
}

/* ---- 4. WCN7850 EDL firmware bring-up & BLE scan verification ---- */

static bool
fbt_qca_read_version(void)
{
	uint8_t req = QCA_EDL_VER_REQ;
	uint8_t rsp[32];
	uint8_t rlen = 0;

	/* WCN7850 (>= WCN3991) replies to 0xFC00/0x19 with Command Complete payload:
	 * [0]=cresp(0x00), [1]=rtype(0x19), [2]=status/pad, [3..6]=product_id, [7..8]=patch_ver, [9..10]=rom_ver, [11..14]=soc_id */
	if (!fbt_hci_cmd_sync(QCA_EDL_PATCH_CMD, &req, 1u, rsp, &rlen, 800u)) {
		return false;
	}
	if (rlen >= 15u) {
		uint32_t pid = (uint32_t)rsp[3] | ((uint32_t)rsp[4] << 8) | ((uint32_t)rsp[5] << 16) | ((uint32_t)rsp[6] << 24);
		uint16_t pver = (uint16_t)rsp[7] | ((uint16_t)rsp[8] << 8);
		uint16_t rver = (uint16_t)rsp[9] | ((uint16_t)rsp[10] << 8);
		uint32_t sid = (uint32_t)rsp[11] | ((uint32_t)rsp[12] << 8) | ((uint32_t)rsp[13] << 16) | ((uint32_t)rsp[14] << 24);
		fbt.soc_id = sid;
		fbt.rom_ver = rver;
		fbt.patch_ver = pver;
		printf("fuxi-bt: WCN7850 SoC version pid=%#x soc=%#x rom=%#x patch=%#x (rlen=%u)\n",
		    pid, sid, rver, pver, rlen);
		return true;
	}
	printf("fuxi-bt: WCN7850 version short rsp len=%u b0=%#x b1=%#x\n", rlen, rlen ? rsp[0] : 0u, rlen > 1 ? rsp[1] : 0u);
	return false;
}

static bool
fbt_qca_set_baudrate(uint8_t qca_code, uint32_t host_baud)
{
	/* QCA_EDL_SET_BAUDRATE (0xFC48) takes 1 byte baud code; chip switches immediately after 0x0E or VSE 0x92 */
	if (!fbt_hci_send_cmd(QCA_EDL_SET_BAUDRATE, &qca_code, 1u)) {
		return false;
	}
	/* Brief wait for controller to commit baudrate, then switch host GENI clock */
	fbt_sleep_ms(10);
	fbt_uart_set_baud(host_baud);
	fbt_sleep_ms(10);
	/* Consume optional VSE 0x92 / CC event */
	fbt_rx_flush();
	/* Verify link at new baudrate with version query */
	if (!fbt_qca_read_version()) {
		printf("fuxi-bt: baud %u handshake verify failed; reverting to 115200\n", host_baud);
		fbt_uart_set_baud(115200u);
		fbt_rx_flush();
		return false;
	}
	printf("fuxi-bt: switched UART baudrate to %u bps OK\n", host_baud);
	return true;
}

static bool
fbt_qca_download_tlv(const char *label, const uint8_t *src, uint32_t size, bool is_nvm, uint8_t nvm_baud_code)
{
	uint8_t *buf = kalloc_data(size, Z_WAITOK);
	if (buf == NULL) {
		return false;
	}
	memcpy(buf, src, size);

	uint8_t dmode = 0; /* 0 = wait CC each seg; 3 = skip CC/VSE until last seg */
	if (!is_nvm && size >= 32u) {
		/* tlv_type_patch.download_mode is at byte offset 4 + 10 = 14 */
		dmode = buf[14];
	} else if (is_nvm && size >= 16u) {
		/* Patch NVM tag 17 (EDL_TAG_ID_HCI): set baudrate to current UART baud, disable IBS sleep */
		uint32_t tl = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
		uint32_t off = 4u;
		uint32_t type = tl & 0xffu;
		uint32_t tlen_total = tl >> 8;
		if (type == 4u && size >= 8u) {
			tl = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) | ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
			type = tl & 0xffu;
			tlen_total = tl >> 8;
			off = 8u;
		}
		uint32_t end = off + tlen_total;
		if (end > size) end = size;
		while (off + 12u <= end) {
			uint16_t tid = (uint16_t)buf[off] | ((uint16_t)buf[off + 1u] << 8);
			uint16_t tlen = (uint16_t)buf[off + 2u] | ((uint16_t)buf[off + 3u] << 8);
			if (off + 12u + tlen > end) break;
			if (tid == 17u && tlen >= 3u) {
				buf[off + 12u] &= (uint8_t)~0x80u; /* disable IBS so polling UART stays awake */
				buf[off + 13u] = nvm_baud_code;
				printf("fuxi-bt: patched NVM tag 17 (flags=%#x baud_code=%#x)\n",
				    buf[off + 12u], buf[off + 13u]);
			} else if (tid == 27u && tlen >= 1u) {
				buf[off + 12u] &= (uint8_t)~0x01u; /* disable deep sleep */
			}
			off += 12u + tlen;
		}
	}

	uint64_t t0 = fbt_now_ms();
	uint32_t pos = 0, segs = 0;
	bool ok = true;
	uint8_t cmd[2 + QCA_TLV_MAX_SEG];
	uint8_t rsp[16];
	uint8_t rlen = 0;

	while (pos < size) {
		uint32_t seg = size - pos;
		if (seg > QCA_TLV_MAX_SEG) {
			seg = QCA_TLV_MAX_SEG;
		}
		bool is_last = (pos + seg >= size);
		cmd[0] = QCA_EDL_TLV_REQ;
		cmd[1] = (uint8_t)seg;
		memcpy(&cmd[2], buf + pos, seg);

		if (dmode == 3u && !is_last) {
			if (!fbt_hci_send_cmd(QCA_EDL_PATCH_CMD, cmd, (uint8_t)(seg + 2u))) {
				ok = false;
				break;
			}
		} else {
			if (!fbt_hci_cmd_sync(QCA_EDL_PATCH_CMD, cmd, (uint8_t)(seg + 2u), rsp, &rlen, 1500u)) {
				printf("fuxi-bt: %s segment #%u (%u/%u) ack timeout\n", label, segs, pos, size);
				ok = false;
				break;
			}
		}
		pos += seg;
		segs++;
	}

	kfree_data(buf, size);
	printf("fuxi-bt: %s download %s (%u B, %u segs, dmode=%u, %llu ms)\n",
	    label, ok ? "OK" : "FAILED", size, segs, dmode, fbt_now_ms() - t0);
	return ok;
}

static void
fbt_parse_ad_name(const uint8_t *ad, uint32_t dlen, char *name, size_t ncap)
{
	name[0] = '\0';
	uint32_t i = 0;
	while (i + 2u <= dlen) {
		uint8_t alen = ad[i];
		if (alen == 0u || i + 1u + alen > dlen) break;
		uint8_t atype = ad[i + 1u];
		if ((atype == 0x08u || atype == 0x09u) && alen > 1u) {
			uint32_t nlen = alen - 1u;
			if (nlen >= ncap) nlen = (uint32_t)ncap - 1u;
			memcpy(name, &ad[i + 2u], nlen);
			name[nlen] = '\0';
			return;
		}
		i += 1u + alen;
	}
}

static void
fbt_ble_scan_selftest(void)
{
	uint8_t rsp[64];
	uint8_t rlen = 0;
	uint8_t ev = 0, elen = 0;
	uint8_t buf[260];

	/* HCI_Set_Event_Mask: enable standard + Inquiry + LE Meta Event (bit 61) */
	static const uint8_t ev_mask[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
	bool m1 = fbt_hci_cmd_sync(HCI_OP_SET_EVENT_MASK, ev_mask, 8u, rsp, &rlen, 500u);
	uint8_t m1_st = rlen ? rsp[0] : 0xffu;

	/* HCI_LE_Set_Event_Mask: enable Legacy Adv (bit 1), Ext Adv (bit 12), and all BLE 5.x scan events */
	static const uint8_t le_mask[8] = { 0xff, 0xff, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00 };
	bool m2 = fbt_hci_cmd_sync(HCI_OP_LE_SET_EVENT_MASK, le_mask, 8u, rsp, &rlen, 500u);
	uint8_t m2_st = rlen ? rsp[0] : 0xffu;

	/* Static random address (top 2 MSBs = 11b) in case public address is default */
	static const uint8_t raddr[6] = { 0x02, 0x00, 0x13, 0x50, 0x78, 0xc2 };
	(void)fbt_hci_cmd_sync(HCI_OP_LE_SET_RAND_ADDR, raddr, 6u, rsp, &rlen, 500u);
	printf("fuxi-bt: event masks set (std=%u/%#x le=%u/%#x)\n", (unsigned)m1, m1_st, (unsigned)m2, m2_st);

	/* 1) BLE Passive Scan first: interval=0x60 (60ms), window=0x30 (30ms), own=public, filter_dup=0 */
	static const uint8_t sparam[7] = { 0x00, 0x60, 0x00, 0x30, 0x00, 0x00, 0x00 };
	if (!fbt_hci_cmd_sync(HCI_OP_LE_SET_SCAN_PARAM, sparam, 7u, rsp, &rlen, 500u) || (rlen > 0 && rsp[0] != 0)) {
		printf("fuxi-bt: LE_Set_Scan_Parameters failed (st=%#x)\n", rlen ? rsp[0] : 0xffu);
		return;
	}
	static const uint8_t sen[2] = { 0x01, 0x00 };
	if (!fbt_hci_cmd_sync(HCI_OP_LE_SET_SCAN_ENABLE, sen, 2u, rsp, &rlen, 500u) || (rlen > 0 && rsp[0] != 0)) {
		printf("fuxi-bt: LE_Set_Scan_Enable failed (st=%#x)\n", rlen ? rsp[0] : 0xffu);
		return;
	}

	uint32_t rx_before = fbt.rx_bytes_total;
	uint32_t err_before = fbt.rx_err_irqs;
	printf("fuxi-bt: BLE passive scan started (1.5 s)...\n");
	uint64_t end = fbt_now_ms() + 1500u;
	uint32_t total_adv = 0, other_evts = 0, logged = 0, non_h4 = 0, short_evts = 0;
	uint8_t raw_cap[64];
	uint32_t raw_n = 0;

	/* 逐字节状态机解析 H4 事件（在包边界处理高通 IBS 0xFE/0xFD/0xFC），并记录前 64 字节原始流 */
	uint8_t state = 0; /* 0=sync 0x04, 1=ev, 2=plen, 3=payload */
	uint8_t cur_ev = 0, cur_len = 0, cur_pos = 0;
	while (fbt.wanted && fbt_now_ms() < end) {
		fbt_uart_drain_rx();
		if (fbt.rx_tail == fbt.rx_head) {
			fbt_sleep_us(20);
			continue;
		}
		while (fbt.rx_tail != fbt.rx_head) {
			uint8_t b = fbt.rx_ring[fbt.rx_tail];
			fbt.rx_tail = (fbt.rx_tail + 1u) % FBT_RX_RING_SZ;
			if (raw_n < sizeof(raw_cap)) {
				raw_cap[raw_n++] = b;
			}
			if (state == 0u) {
				if (fbt_ibs_handle_byte(b)) {
					continue;
				}
				if (b == H4_EVT_PKT) {
					state = 1u;
				} else {
					non_h4++;
				}
			} else if (state == 1u) {
				cur_ev = b;
				state = 2u;
			} else if (state == 2u) {
				cur_len = b;
				cur_pos = 0u;
				if (cur_len == 0u) {
					ev = cur_ev; elen = 0u; state = 0u;
					goto have_evt;
				}
				state = 3u;
			} else {
				buf[cur_pos++] = b;
				if (cur_pos >= cur_len) {
					ev = cur_ev; elen = cur_len; state = 0u;
					goto have_evt;
				}
			}
			continue;
have_evt:
			if (ev == HCI_EVT_LE_META && elen >= 12u && buf[0] == 0x02u) {
				uint8_t dlen = buf[10];
				int8_t rssi = (elen > 11u + dlen) ? (int8_t)buf[11u + dlen] : 0;
				total_adv++;
				if (logged < 12u) {
					char name[32];
					uint32_t avail_ad = (11u + dlen <= elen) ? dlen : (elen - 11u);
					fbt_parse_ad_name(&buf[11], avail_ad, name, sizeof(name));
					printf("fuxi-bt: BLE adv#%u mac=%02x:%02x:%02x:%02x:%02x:%02x rssi=%d dBm name=\"%s\"\n",
					    total_adv, buf[9], buf[8], buf[7], buf[6], buf[5], buf[4], (int)rssi, name);
					logged++;
				}
			} else if (ev == HCI_EVT_LE_META && elen >= 26u && buf[0] == 0x0du) {
				uint8_t dlen = buf[24];
				int8_t rssi = (int8_t)buf[14];
				total_adv++;
				if (logged < 12u) {
					char name[32];
					uint32_t avail_ad = (25u + dlen <= elen) ? dlen : (elen - 25u);
					fbt_parse_ad_name(&buf[25], avail_ad, name, sizeof(name));
					printf("fuxi-bt: BLE ext#%u mac=%02x:%02x:%02x:%02x:%02x:%02x rssi=%d dBm name=\"%s\"\n",
					    total_adv, buf[10], buf[9], buf[8], buf[7], buf[6], buf[5], (int)rssi, name);
					logged++;
				}
			} else {
				other_evts++;
				if (other_evts <= 8u) {
					printf("fuxi-bt: scan evt=%#x len=%u b0=%#x b1=%#x b2=%#x b3=%#x\n",
					    ev, elen, elen ? buf[0] : 0u, elen > 1 ? buf[1] : 0u,
					    elen > 2 ? buf[2] : 0u, elen > 3 ? buf[3] : 0u);
				}
			}
		}
	}
	if (state != 0u) {
		short_evts++;
	}

	if (raw_n > 0u) {
		char hex[200];
		uint32_t ho = 0;
		uint32_t show = raw_n < 48u ? raw_n : 48u;
		for (uint32_t i = 0; i < show && ho + 4u < sizeof(hex); i++) {
			ho += (uint32_t)snprintf(hex + ho, sizeof(hex) - ho, "%02x ", raw_cap[i]);
		}
		printf("fuxi-bt: scan raw[%u]=%s\n", raw_n, hex);
	}

	static const uint8_t sdis[2] = { 0x00, 0x00 };
	bool dis_ok = fbt_hci_cmd_sync(HCI_OP_LE_SET_SCAN_ENABLE, sdis, 2u, rsp, &rlen, 500u);
	bool alive = fbt_hci_cmd_sync(HCI_OP_READ_LOCAL_VER, NULL, 0u, rsp, &rlen, 500u);
	printf("fuxi-bt: BLE scan done: adv=%u other=%u non_h4=%u short=%u rx_delta=%u err=%u dis_ok=%u alive=%u ibs(slp=%u wk=%u ack_tx=%u ack_rx=%u) ios=%#x\n",
	    total_adv, other_evts, non_h4, short_evts, fbt.rx_bytes_total - rx_before,
	    fbt.rx_err_irqs - err_before, (unsigned)dis_ok, (unsigned)alive,
	    fbt.ibs_sleep_ind, fbt.ibs_wake_ind, fbt.ibs_wake_ack_tx, fbt.ibs_wake_ack_rx,
	    fbt_rd(fbt.se, SE_GENI_IOS));

	/* 2) If legacy BLE scan saw 0 reports and controller is alive, also run Classic BT Inquiry (3.8s) */
	if (total_adv == 0u && alive && fbt.wanted) {
		uint8_t inq_mode = 0x02u; /* Inquiry Result with RSSI + EIR */
		(void)fbt_hci_cmd_sync(HCI_OP_WRITE_INQ_MODE, &inq_mode, 1u, rsp, &rlen, 500u);
		/* GIAC LAP = 0x9e8b33 (LE: 33 8b 9e), inquiry_length=3 (3.84 s), num_responses=0 (unlimited) */
		static const uint8_t inq[5] = { 0x33, 0x8b, 0x9e, 0x03, 0x00 };
		if (fbt_hci_send_cmd(HCI_OP_INQUIRY, inq, 5u)) {
			uint32_t inq_found = 0, inq_evts = 0;
			uint32_t rx2 = fbt.rx_bytes_total;
			uint64_t end2 = fbt_now_ms() + 4200u;
			printf("fuxi-bt: Classic BT Inquiry started (3.8 s)...\n");
			while (fbt.wanted && fbt_now_ms() < end2) {
				if (!fbt_hci_recv_evt(&ev, buf, &elen, 100u)) {
					continue;
				}
				inq_evts++;
				if (ev == 0x01u) { /* Inquiry Complete */
					printf("fuxi-bt: Classic Inquiry complete (st=%#x found=%u evts=%u rx_delta=%u)\n",
					    elen ? buf[0] : 0xffu, inq_found, inq_evts, fbt.rx_bytes_total - rx2);
					break;
				} else if ((ev == 0x02u || ev == 0x22u || ev == 0x2fu) && elen >= 15u) {
					inq_found++;
					int8_t rssi = (ev == 0x22u || ev == 0x2fu) ? (int8_t)buf[14] : 0;
					char name[32];
					name[0] = '\0';
					if (ev == 0x2fu && elen > 15u) {
						fbt_parse_ad_name(&buf[15], elen - 15u, name, sizeof(name));
					}
					if (inq_found <= 10u) {
						printf("fuxi-bt: BT dev#%u mac=%02x:%02x:%02x:%02x:%02x:%02x rssi=%d dBm name=\"%s\"\n",
						    inq_found, buf[6], buf[5], buf[4], buf[3], buf[2], buf[1], (int)rssi, name);
					}
				} else if (inq_evts <= 6u) {
					printf("fuxi-bt: inq evt=%#x len=%u b0=%#x b1=%#x\n",
					    ev, elen, elen ? buf[0] : 0u, elen > 1 ? buf[1] : 0u);
				}
			}
		}
	}
}

/* ---- 5. Full-duplex H4 HCI character devices (/dev/hakios-bt, -in, -out, /dev/cu.bluetooth) ---- */

static inline uint32_t
fbt_user_rx_avail_locked(void)
{
	return (fbt.user_rx_head - fbt.user_rx_tail) % FBT_RX_RING_SZ;
}

static void
fbt_user_rx_push_locked(const uint8_t *data, uint32_t len)
{
	bool pushed = false;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t next = (fbt.user_rx_head + 1u) % FBT_RX_RING_SZ;
		if (next != fbt.user_rx_tail) {
			fbt.user_rx[fbt.user_rx_head] = data[i];
			fbt.user_rx_head = next;
			fbt.user_rx_bytes++;
			pushed = true;
		} else {
			fbt.rx_ring_drops++;
		}
	}
	if (pushed) {
		thread_wakeup((event_t)&fbt.user_rx_wait);
		selwakeup(&fbt.rx_sel);
	}
}

static const char *
fbt_l2cap_psm_name(uint16_t psm)
{
	switch (psm) {
	case 0x0001u: return "SDP";
	case 0x0003u: return "RFCOMM";
	case 0x0017u: return "AVRCP";
	case 0x0019u: return "AVDTP";
	case 0x001bu: return "AVRCP-BROWSE";
	default:      return "OTHER";
	}
}

static void
fbt_trace_acl_l2cap_locked(const char *dir, const uint8_t *pkt, uint32_t len)
{
	/* 解析首片 ACL 中的 Classic L2CAP Signaling (CID=0x0001) 建链/断链信令，追踪 SDP/RFCOMM/AVRCP/AVDTP */
	if (len < 13u || pkt[0] != H4_ACL_PKT || fbt.user_l2cap_sig_logs >= 64u) {
		return;
	}
	uint16_t acl_h = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
	uint8_t pb = (uint8_t)((acl_h >> 12) & 0x3u);
	if (pb == 0x1u) {
		return; /* Continuation fragment */
	}
	uint16_t l2_cid = (uint16_t)pkt[7] | ((uint16_t)pkt[8] << 8);
	if (l2_cid != 0x0001u) {
		return;
	}
	uint16_t conn = acl_h & 0x0fffu;
	uint8_t code = pkt[9];
	uint8_t id = pkt[10];
	if (code == 0x02u && len >= 17u) {
		uint16_t psm = (uint16_t)pkt[13] | ((uint16_t)pkt[14] << 8);
		uint16_t scid = (uint16_t)pkt[15] | ((uint16_t)pkt[16] << 8);
		fbt.user_l2cap_sig_logs++;
		printf("fuxi-bt: L2CAP %s ConnReq h=%#04x id=%u psm=%#06x(%s) scid=%#06x\n",
		    dir, conn, id, psm, fbt_l2cap_psm_name(psm), scid);
	} else if (code == 0x03u && len >= 21u) {
		uint16_t dcid = (uint16_t)pkt[13] | ((uint16_t)pkt[14] << 8);
		uint16_t scid = (uint16_t)pkt[15] | ((uint16_t)pkt[16] << 8);
		uint16_t res = (uint16_t)pkt[17] | ((uint16_t)pkt[18] << 8);
		uint16_t st = (uint16_t)pkt[19] | ((uint16_t)pkt[20] << 8);
		fbt.user_l2cap_sig_logs++;
		printf("fuxi-bt: L2CAP %s ConnRsp h=%#04x id=%u dcid=%#06x scid=%#06x res=%#04x st=%#04x\n",
		    dir, conn, id, dcid, scid, res, st);
	} else if (code == 0x06u && len >= 17u) {
		uint16_t dcid = (uint16_t)pkt[13] | ((uint16_t)pkt[14] << 8);
		uint16_t scid = (uint16_t)pkt[15] | ((uint16_t)pkt[16] << 8);
		fbt.user_l2cap_sig_logs++;
		printf("fuxi-bt: L2CAP %s DiscReq h=%#04x id=%u dcid=%#06x scid=%#06x\n",
		    dir, conn, id, dcid, scid);
	}
}

/* 将 WCN7850 UART 实时收到的字节整包组装后原子排入 user_rx，并在包边界透明过滤高通 IBS 控制字节 */
static uint32_t
fbt_pump_uart_to_user_locked(void)
{
	static uint8_t h4_pkt_rem_state = 0; /* 0=sync, 1=hdr, 2=payload */
	static uint8_t h4_type = 0;
	static uint8_t h4_hdr[4];
	static uint8_t h4_evt_pay[8];
	static uint8_t h4_pkt_buf[2064];
	static uint32_t h4_pkt_len = 0;
	static uint32_t h4_hdr_need = 0, h4_hdr_got = 0;
	static uint32_t h4_pay_rem = 0, h4_pay_idx = 0;
	static uint32_t hw_err_logs = 0, hw_adv_logs = 0;

	if (!fbt.ready || !fbt.hw_up) {
		return 0;
	}
	fbt_uart_drain_rx();
	uint32_t moved = 0;
	while (fbt.rx_tail != fbt.rx_head) {
		uint8_t b = fbt.rx_ring[fbt.rx_tail];
		fbt.rx_tail = (fbt.rx_tail + 1u) % FBT_RX_RING_SZ;
		if (h4_pkt_rem_state == 0u) {
			if (fbt_ibs_handle_byte(b)) {
				continue;
			}
			h4_type = b;
			h4_hdr_got = 0;
			h4_pay_idx = 0;
			h4_pkt_len = 0;
			if (b == H4_EVT_PKT) {
				h4_hdr_need = 2u;
				h4_pkt_rem_state = 1u;
			} else if (b == H4_ACL_PKT) {
				h4_hdr_need = 4u;
				h4_pkt_rem_state = 1u;
			} else if (b == H4_SCO_PKT) {
				h4_hdr_need = 3u;
				h4_pkt_rem_state = 1u;
			} else {
				/* 丢弃非 H4 边界杂散字节，严禁污染 user_rx 导致 bluetoothd 失步 */
				continue;
			}
			h4_pkt_buf[h4_pkt_len++] = b;
			continue;
		} else if (h4_pkt_rem_state == 1u) {
			h4_hdr[h4_hdr_got++] = b;
			if (h4_pkt_len < sizeof(h4_pkt_buf)) {
				h4_pkt_buf[h4_pkt_len++] = b;
			}
			if (h4_hdr_got >= h4_hdr_need) {
				if (h4_type == H4_EVT_PKT) {
					h4_pay_rem = h4_hdr[1];
				} else if (h4_type == H4_ACL_PKT) {
					h4_pay_rem = (uint32_t)h4_hdr[2] | ((uint32_t)h4_hdr[3] << 8);
					if (h4_pay_rem > 2048u) {
						/* 异常超大包长保护：立即重同步 */
						h4_pkt_rem_state = 0u;
						h4_pkt_len = 0u;
						continue;
					}
				} else {
					h4_pay_rem = h4_hdr[2];
				}
				if (h4_pay_rem > 0u) {
					h4_pkt_rem_state = 2u;
					continue;
				}
				h4_pkt_rem_state = 0u;
			} else {
				continue;
			}
		} else {
			if (h4_type == H4_EVT_PKT && h4_pay_idx < sizeof(h4_evt_pay)) {
				h4_evt_pay[h4_pay_idx] = b;
			}
			if (h4_pkt_len < sizeof(h4_pkt_buf)) {
				h4_pkt_buf[h4_pkt_len++] = b;
			}
			h4_pay_idx++;
			if (h4_pay_rem > 0u) {
				h4_pay_rem--;
			}
			if (h4_pay_rem > 0u) {
				continue;
			}
			h4_pkt_rem_state = 0u;
		}

		/* 至此一整个完整 H4 数据包已收齐在 h4_pkt_buf[0..h4_pkt_len) 中 */
		bool suppress = false;
		if (h4_type == H4_ACL_PKT) {
			uint16_t acl_h = (uint16_t)h4_hdr[0] | ((uint16_t)h4_hdr[1] << 8);
			uint16_t acl_l = (uint16_t)h4_hdr[2] | ((uint16_t)h4_hdr[3] << 8);
			fbt.user_acl_rx_count++;
			fbt.user_acl_rx_bytes += acl_l;
			if (fbt.user_acl_rx_count <= 12u) {
				printf("fuxi-bt: RX ACL #%u handle=%#06x len=%u\n", fbt.user_acl_rx_count, acl_h, acl_l);
			}
			fbt_trace_acl_l2cap_locked("RX", h4_pkt_buf, h4_pkt_len);
		} else if (h4_type == H4_EVT_PKT) {
			uint8_t ev = h4_hdr[0], elen = h4_hdr[1];
			if (ev == 0x0eu && elen >= 4u) {
				uint16_t op = (uint16_t)h4_evt_pay[1] | ((uint16_t)h4_evt_pay[2] << 8);
				if (op == QCA_EDL_WRITE_BD_ADDR && fbt.suppress_fc14_cc > 0u) {
					fbt.suppress_fc14_cc--;
					printf("fuxi-bt: post-reset QCA_EDL_WRITE_BD_ADDR status=%#04x\n", h4_evt_pay[3]);
					suppress = true;
				} else if (op == HCI_OP_RESET && fbt.need_reseed_bdaddr) {
					/* bluetoothd 发完 HCI_Reset 后，WCN7850 硬件 BD_ADDR 会退回 00:00:00:00:5a:ad；
					 * 必须立即写回硬件 BD_ADDR = 02:78:50:13:00:02，否则空中配对地址与主机 SSP/SMP 密钥计算地址不匹配！ */
					fbt.need_reseed_bdaddr = false;
					static const uint8_t reseed_bda[10] = {
						H4_CMD_PKT, 0x14u, 0xfcu, 0x06u,
						0x02u, 0x78u, 0x50u, 0x13u, 0x00u, 0x02u
					};
					fbt_ibs_wake_soc();
					if (fbt_uart_tx(reseed_bda, sizeof(reseed_bda))) {
						fbt.suppress_fc14_cc++;
						printf("fuxi-bt: re-seeded WCN7850 HW BD_ADDR=02:78:50:13:00:02 after user HCI_Reset\n");
					}
				}
				/*
				 * 1) 若 Read_BD_ADDR (0x1009) 仍返回出厂占位 00:00:00:00:5a:ad，打印告警并兜底重下发 0xFC14；
				 * 2) 屏蔽 Extended/Periodic Advertising & Extended Scanning 能力位 (0x2003 / 0x1002)：
				 *    高通 WCN7850 按 Core Spec v5.3 Vol 4 Part E 3.1.1 在收到任一 0x2035..0x204a 命令
				 *    (如 r318 #20 的 0x204a LE_Read_Periodic_Advertiser_List_Size) 后会永久锁死 Legacy LE 命令集，
				 *    导致后续 0x2007 / 0x200b (LE_Set_Scan_Parameters) 报 0x0C (Command Disallowed -> STATUS 712)。
				 *    清除 Extended/Periodic 位可令 bluetoothd 纯净走标准 Legacy LE 路径驱动真实 WCN7850 扫描。
				 */
				if (op == HCI_OP_READ_BD_ADDR && h4_pkt_len >= 13u && h4_pkt_buf[6] == 0x00u) {
					printf("fuxi-bt: hw Read_BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x\n",
					    h4_pkt_buf[12], h4_pkt_buf[11], h4_pkt_buf[10],
					    h4_pkt_buf[9], h4_pkt_buf[8], h4_pkt_buf[7]);
					if (h4_pkt_buf[9] == 0x00u && h4_pkt_buf[10] == 0x00u &&
					    h4_pkt_buf[11] == 0x00u && h4_pkt_buf[12] == 0x00u) {
						h4_pkt_buf[7]  = 0x02u;
						h4_pkt_buf[8]  = 0x00u;
						h4_pkt_buf[9]  = 0x13u;
						h4_pkt_buf[10] = 0x50u;
						h4_pkt_buf[11] = 0x78u;
						h4_pkt_buf[12] = 0x02u;
					}
				} else if (op == 0x2003u && h4_pkt_len >= 15u && h4_pkt_buf[6] == 0x00u) {
					/* LE_Features[1] bit4=ExtAdv, bit5=PerAdv; LE_Features[3] bit0..1=PAST */
					h4_pkt_buf[8]  &= (uint8_t)~(0x10u | 0x20u);
					h4_pkt_buf[10] &= (uint8_t)~(0x01u | 0x02u);
				} else if (op == 0x1002u && h4_pkt_len >= 71u && h4_pkt_buf[6] == 0x00u) {
					/* Supported_Commands Octet 36 b1..7 (2035..203b), Octet 37 b0..7 (203c..2043), Octet 38 b0..6 (2044..204a) */
					h4_pkt_buf[7 + 36] &= 0x01u;
					h4_pkt_buf[7 + 37]  = 0x00u;
					h4_pkt_buf[7 + 38] &= 0x80u;
				}
				if (op == HCI_OP_LE_SET_RAND_ADDR && fbt.suppress_2005_cc > 0u) {
					fbt.suppress_2005_cc--;
					suppress = true;
				} else if (op == HCI_OP_LE_SET_SCAN_ENABLE && fbt.suppress_200c_cc > 0u) {
					fbt.suppress_200c_cc--;
					suppress = true;
				} else if (op == HCI_OP_LE_SET_EXT_SCAN_ENABLE && fbt.suppress_2042_cc > 0u) {
					fbt.suppress_2042_cc--;
					suppress = true;
				} else if ((op == HCI_OP_LE_SET_SCAN_ENABLE || op == HCI_OP_LE_SET_EXT_SCAN_ENABLE) &&
				    h4_evt_pay[3] == 0x0cu && h4_pkt_len >= 7u) {
					/* 幂等重复启停扫描：目标状态已达成，将高通严格返回的 0x0C 归一化为 0x00 防止 bluetoothd 重启 */
					h4_evt_pay[3] = 0x00u;
					h4_pkt_buf[6] = 0x00u;
				} else if (!suppress && h4_evt_pay[3] != 0u && hw_err_logs < 64u) {
					hw_err_logs++;
					printf("fuxi-bt: hw CmdComplete opcode=%#06x status=%#04x\n", op, h4_evt_pay[3]);
				}
			} else if (ev == 0x0fu && elen >= 4u && h4_evt_pay[0] != 0u && hw_err_logs < 64u) {
				uint16_t op = (uint16_t)h4_evt_pay[2] | ((uint16_t)h4_evt_pay[3] << 8);
				hw_err_logs++;
				printf("fuxi-bt: hw CmdStatus opcode=%#06x status=%#04x\n", op, h4_evt_pay[0]);
			} else if (ev == 0x03u || ev == 0x04u || ev == 0x05u || ev == 0x06u || ev == 0x08u ||
			    ev == 0x17u || ev == 0x18u || ev == 0x31u || ev == 0x32u || ev == 0x33u ||
			    ev == 0x34u || ev == 0x36u || ev == 0x59u ||
			    (ev == 0x3eu && elen > 0u && (h4_evt_pay[0] == 0x01u || h4_evt_pay[0] == 0x05u || h4_evt_pay[0] == 0x0au))) {
				/* 记录所有 Classic/BLE 建链、配对、SSP/SMP、加密 (含 BT 5.3 Encryption_Change_V2 0x59) 与断链核心事件 */
				printf("fuxi-bt: PAIR/CONN evt=%#04x len=%u p[0..6]=%02x %02x %02x %02x %02x %02x %02x\n",
				    ev, elen,
				    elen > 0u ? h4_evt_pay[0] : 0u, elen > 1u ? h4_evt_pay[1] : 0u,
				    elen > 2u ? h4_evt_pay[2] : 0u, elen > 3u ? h4_evt_pay[3] : 0u,
				    elen > 4u ? h4_evt_pay[4] : 0u, elen > 5u ? h4_evt_pay[5] : 0u,
				    elen > 6u ? h4_evt_pay[6] : 0u);
			} else if ((ev == 0x02u || ev == 0x22u || ev == 0x2fu || ev == 0x3eu) && hw_adv_logs < 24u) {
				hw_adv_logs++;
				printf("fuxi-bt: userland RX scan/meta evt=%#04x sub=%#04x len=%u p[1..7]=%02x %02x %02x %02x %02x %02x %02x (#%u)\n",
				    ev, elen > 0u ? h4_evt_pay[0] : 0u, elen,
				    elen > 1u ? h4_evt_pay[1] : 0u, elen > 2u ? h4_evt_pay[2] : 0u,
				    elen > 3u ? h4_evt_pay[3] : 0u, elen > 4u ? h4_evt_pay[4] : 0u,
				    elen > 5u ? h4_evt_pay[5] : 0u, elen > 6u ? h4_evt_pay[6] : 0u,
				    elen > 7u ? h4_evt_pay[7] : 0u, hw_adv_logs);
			}
		}
		if (!suppress && h4_pkt_len > 0u) {
			fbt_user_rx_push_locked(h4_pkt_buf, h4_pkt_len);
			moved += h4_pkt_len;
		}
		h4_pkt_len = 0u;
	}
	return moved;
}

static bool
fbt_wait_ready_locked(uint32_t timeout_ms)
{
	uint64_t end = fbt_now_ms() + timeout_ms;
	while (!fbt.ready && fbt.wanted) {
		uint64_t now = fbt_now_ms();
		if (now >= end) {
			return false;
		}
		uint64_t deadline = 0;
		clock_interval_to_deadline(200, NSEC_PER_MSEC, &deadline);
		wait_result_t wr = lck_mtx_sleep_deadline(&fbt_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&fbt.ready_wait, THREAD_ABORTSAFE, deadline);
		if (wr == THREAD_INTERRUPTED) {
			return false;
		}
	}
	return fbt.ready && fbt.wanted;
}

static int
fbt_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	/* 允许 bluetoothd 在内核完成 8s 固件加载前先行打开设备节点，首次读写自动平滑等待 ready */
	return fbt.wanted ? 0 : ENXIO;
}

static int
fbt_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static int
fbt_dev_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	uint8_t tmp[2048];
	int err = 0;

	if (uio_resid(uio) <= 0) {
		return 0;
	}
	lck_mtx_lock(&fbt_lock);
	if (!fbt.ready) {
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&fbt_lock);
			return EWOULDBLOCK;
		}
		if (!fbt_wait_ready_locked(25000u)) {
			lck_mtx_unlock(&fbt_lock);
			return fbt.wanted ? EINTR : ENXIO;
		}
	}
	for (;;) {
		(void)fbt_pump_uart_to_user_locked();
		uint32_t avail = fbt_user_rx_avail_locked();
		if (avail > 0u) {
			fbt_k57_last_io_ms = fbt_now_ms();
			uint32_t want = (uint32_t)uio_resid(uio);
			if (want > sizeof(tmp)) want = sizeof(tmp);
			if (want > avail) want = avail;
			for (uint32_t i = 0; i < want; i++) {
				tmp[i] = fbt.user_rx[fbt.user_rx_tail];
				fbt.user_rx_tail = (fbt.user_rx_tail + 1u) % FBT_RX_RING_SZ;
			}
			lck_mtx_unlock(&fbt_lock);
			return uiomove((caddr_t)tmp, (int)want, uio);
		}
		if (!fbt.wanted || !fbt.ready) {
			lck_mtx_unlock(&fbt_lock);
			return 0;
		}
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&fbt_lock);
			return EWOULDBLOCK;
		}
		if (!fbt_k57_cfg_inited) {
			uint32_t wb1 = 1u;
			(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			(void)PE_parse_boot_argn("fuxi_bt_dark_poll", &fbt_k57_dark_poll_en, sizeof(fbt_k57_dark_poll_en));
			(void)PE_parse_boot_argn("fuxi_k63_wakeups", &fbt_k63_wakeups_en, sizeof(fbt_k63_wakeups_en));
			if (wb1 == 0u) { fbt_k57_dark_poll_en = 0u; }
			fbt_k57_last_io_ms = fbt_now_ms();
			fbt_k57_cfg_inited = 1;
			printf("fuxi-bt: r954-k57 bt-dark-poll armed (en=%u idle_ms=%u)\n",
			    fbt_k57_dark_poll_en, HAKIOS_K57_BT_DARK_IDLE_MS);
		}
		uint64_t now_bt = fbt_now_ms();
		uint64_t idle_bt = (now_bt >= fbt_k57_last_io_ms) ? (now_bt - fbt_k57_last_io_ms) : 0ull;
		bool is_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
		uint32_t poll_ms = hakios_k63_bt_read_poll_ms(fbt_k57_dark_poll_en, fbt_k63_wakeups_en != 0u, is_dark, idle_bt);
		uint64_t deadline = 0;
		clock_interval_to_deadline(poll_ms, NSEC_PER_MSEC, &deadline);
		wait_result_t wr = lck_mtx_sleep_deadline(&fbt_lock, LCK_SLEEP_DEFAULT,
		    (event_t)&fbt.user_rx_wait, THREAD_ABORTSAFE, deadline);
		if (wr == THREAD_INTERRUPTED) {
			lck_mtx_unlock(&fbt_lock);
			return EINTR;
		}
	}
	return err;
}

static int
fbt_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint8_t tmp[2048];
	uint32_t chunk_idx = 0;

	if (uio_resid(uio) <= 0) {
		return 0;
	}
	/* 循环消费完整 uio，防止 WCN7850 1021B+5B A2DP ACL 大包或连续写被短写截断导致 H4 失步 */
	while (uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)uio_resid(uio);
		if (n > sizeof(tmp)) {
			n = sizeof(tmp);
		}
		int err = uiomove((caddr_t)tmp, (int)n, uio);
		if (err != 0) {
			return err;
		}
		bool first_chunk = (chunk_idx++ == 0u);

		lck_mtx_lock(&fbt_lock);
		fbt_k57_last_io_ms = fbt_now_ms();
		if (!fbt.ready && !fbt_wait_ready_locked(25000u)) {
			lck_mtx_unlock(&fbt_lock);
			return ENXIO;
		}
		/* 仅对首片解析 H4 包类型；超长 ACL 续片直接透传 UART，避免把音频载荷误判为 HCI 命令 */
		if (first_chunk && n >= 5u && tmp[0] == H4_ACL_PKT) {
			uint16_t acl_h = (uint16_t)tmp[1] | ((uint16_t)tmp[2] << 8);
			uint16_t acl_l = (uint16_t)tmp[3] | ((uint16_t)tmp[4] << 8);
			fbt.user_acl_tx_count++;
			fbt.user_acl_tx_bytes += acl_l;
			if (fbt.user_acl_tx_count <= 12u) {
				printf("fuxi-bt: TX ACL #%u handle=%#06x len=%u\n", fbt.user_acl_tx_count, acl_h, acl_l);
			}
			fbt_trace_acl_l2cap_locked("TX", tmp, n);
		} else if (first_chunk && n >= 4u && tmp[0] == H4_CMD_PKT) {
		uint16_t opcode = (uint16_t)tmp[1] | ((uint16_t)tmp[2] << 8);
		uint8_t ogf = (uint8_t)(opcode >> 10);
		fbt.user_cmd_count++;
		bool is_pair_cmd = (ogf == 0x01u && opcode != 0x0401u && opcode != 0x0402u) ||
		    opcode == 0x0c56u || opcode == 0x200du || opcode == 0x2019u ||
		    opcode == 0x201au || opcode == 0x201bu || opcode == 0x2043u ||
		    (ogf == 0x3fu && fbt.user_vendor_ack_count < 80u);
		if (fbt.user_cmd_count <= 60u || is_pair_cmd) {
			if (opcode == 0x200bu && n >= 11u) {
				printf("fuxi-bt: userland HCI cmd #%u opcode=0x200b (scan_type=%u int=%u win=%u own=%u fp=%u)\n",
				    fbt.user_cmd_count, tmp[4], (unsigned)tmp[5] | ((unsigned)tmp[6] << 8),
				    (unsigned)tmp[7] | ((unsigned)tmp[8] << 8), tmp[9], tmp[10]);
			} else if (opcode == 0x200cu && n >= 6u) {
				printf("fuxi-bt: userland HCI cmd #%u opcode=0x200c (en=%u dup=%u)\n",
				    fbt.user_cmd_count, tmp[4], tmp[5]);
			} else {
				printf("fuxi-bt: userland HCI cmd #%u opcode=%#06x plen=%u (%s)\n",
				    fbt.user_cmd_count, opcode, (unsigned)tmp[3],
				    ogf == 0x3fu ? "vendor-ack" : "wcn7850-hw");
			}
		}
		if (ogf == 0x3fu) {
			/* Apple/Broadcom/ACI 专有厂商 VSC (0xFCxx/0xFDxx)：
			 * 1) status=0x01 (Unknown HCI Command)：避免 _BCM_U8EventParser 在 status==0 时触发断言崩溃；
			 * 2) status 后附带 4 字节零填充 (remaining=4 > 1)：满足 _ACI_ByteStreamEventParser (0x1000adcb8)
			 *    对 BD_VSC_OLYMPIC_ANTENNA_PREF_B 等命令要求 remaining > 1 才触发 hlCb 完成回调的条件，
			 *    根除 25s VSCommandStall 超时重启循环与 PowerState=2 卡死！ */
			uint8_t cc[11] = {
				H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x08u, 0x01u,
				tmp[1], tmp[2], 0x01u, 0x00u, 0x00u, 0x00u, 0x00u
			};
			fbt.user_vendor_ack_count++;
			fbt_user_rx_push_locked(cc, sizeof(cc));
			lck_mtx_unlock(&fbt_lock);
			return 0;
		}
		if (opcode >= 0x2035u && opcode <= 0x204au) {
			/*
			 * 兜底拦截所有蓝牙 5.0 Extended/Periodic Advertising & Extended Scanning 命令 (0x2035..0x204a)，
			 * 绝不下发到 WCN7850 UART，防止触发高通固件 Core Spec 3.1.1 Legacy/Extended 互斥锁！
			 */
			if (opcode == 0x204au) {
				uint8_t cc[8] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x05u, 0x01u, tmp[1], tmp[2], 0x00u, 0x00u };
				fbt_user_rx_push_locked(cc, sizeof(cc));
			} else if (opcode == 0x203au) {
				uint8_t cc[9] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x06u, 0x01u, tmp[1], tmp[2], 0x00u, 0x1fu, 0x00u };
				fbt_user_rx_push_locked(cc, sizeof(cc));
			} else if (opcode == 0x203bu) {
				uint8_t cc[8] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x05u, 0x01u, tmp[1], tmp[2], 0x00u, 0x01u };
				fbt_user_rx_push_locked(cc, sizeof(cc));
			} else {
				uint8_t cc[7] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x04u, 0x01u, tmp[1], tmp[2], 0x01u };
				fbt_user_rx_push_locked(cc, sizeof(cc));
			}
			fbt.user_vendor_ack_count++;
			lck_mtx_unlock(&fbt_lock);
			return 0;
		}
		if (opcode == 0x0c03u) {
			fbt.user_rand_addr_set = false;
			fbt.user_leg_scan_en = false;
			fbt.user_ext_scan_en = false;
			fbt.need_reseed_bdaddr = true;
		} else {
			/*
			 * Apple bluetoothd (面向 Broadcom 栈设计) 会在扫描处于开启态时直接下发 0x2041/0x200b/0x2005 动态更新参数，
			 * 并在 leScanParamsLPCoreCb 成功回调 (0x10019a924) 后再补发 0x2042(1)/0x200c(1)；
			 * 高通 WCN7850 严格执行蓝牙 5.3 SIG 规范，若未先停扫描会返回 0x0C (Command Disallowed -> STATUS 712)。
			 * 因此当扫描已开启且收到改参命令时，先向真实 WCN7850 发送内部暂停命令并抑制其内部 CmdComplete。
			 */
			if (opcode == HCI_OP_LE_SET_EXT_SCAN_PARAM ||
			    opcode == HCI_OP_LE_SET_SCAN_PARAM ||
			    opcode == HCI_OP_LE_SET_RAND_ADDR) {
				if (fbt.user_ext_scan_en) {
					static const uint8_t stop_ext[10] = {
						H4_CMD_PKT, 0x42u, 0x20u, 0x06u,
						0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u
					};
					fbt_ibs_wake_soc();
					if (fbt_uart_tx(stop_ext, sizeof(stop_ext))) {
						fbt.user_ext_scan_en = false;
						fbt.suppress_2042_cc++;
					}
				}
				if (fbt.user_leg_scan_en) {
					static const uint8_t stop_leg[6] = {
						H4_CMD_PKT, 0x0cu, 0x20u, 0x02u,
						0x00u, 0x00u
					};
					fbt_ibs_wake_soc();
					if (fbt_uart_tx(stop_leg, sizeof(stop_leg))) {
						fbt.user_leg_scan_en = false;
						fbt.suppress_200c_cc++;
					}
				}
			}
			if (opcode == HCI_OP_LE_SET_RAND_ADDR) {
				fbt.user_rand_addr_set = true;
			} else if (!fbt.user_rand_addr_set &&
			    ((opcode == HCI_OP_LE_SET_SCAN_PARAM && n >= 9u && tmp[5] != 0u) ||
			     (opcode == HCI_OP_LE_SET_EXT_SCAN_PARAM && n >= 5u && tmp[4] != 0u) ||
			     (opcode == 0x2006u && n >= 10u && tmp[9] != 0u))) {
				/* 在 bluetoothd 尚未下发 0x2005 前请求随机地址扫描/广播：先向真实 WCN7850 预置合法静态随机地址 C2:78:50:13:00:02 */
				static const uint8_t pre_rand[10] = {
					H4_CMD_PKT, 0x05u, 0x20u, 0x06u,
					0x02u, 0x00u, 0x13u, 0x50u, 0x78u, 0xc2u
				};
				fbt_ibs_wake_soc();
				if (fbt_uart_tx(pre_rand, sizeof(pre_rand))) {
					fbt.user_rand_addr_set = true;
					fbt.suppress_2005_cc++;
					printf("fuxi-bt: pre-seeded LE random address C2:78:50:13:00:02 before %#06x\n", opcode);
				}
			}
			if (opcode == HCI_OP_LE_SET_SCAN_ENABLE && n >= 5u) {
				fbt.user_leg_scan_en = (tmp[4] != 0u);
			} else if (opcode == HCI_OP_LE_SET_EXT_SCAN_ENABLE && n >= 5u) {
				fbt.user_ext_scan_en = (tmp[4] != 0u);
			}
		}
		if (opcode == 0x0c31u || opcode == 0x0c33u || opcode == 0x0c5bu || opcode == 0x0c5au) {
			/* 0x0c31 (Set Controller To Host Flow Control) / 0x0c33 (Host Buffer Size) /
			 * 0x0c5b (Write Erroneous Data Reporting) / 0x0c5a (Read):
			 * 主机侧无 ACL 包计数控流且 WCN7850 拒绝 0x0c31/0x0c5b，原子返回成功完成事件确保标准 HCI 链平滑通过 */
			if (opcode == 0x0c5au) {
				uint8_t cc[8] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x05u, 0x01u, tmp[1], tmp[2], 0x00u, 0x00u };
				fbt.user_vendor_ack_count++;
				fbt_user_rx_push_locked(cc, sizeof(cc));
			} else {
				uint8_t cc[7] = { H4_EVT_PKT, HCI_EVT_CMD_COMPLETE, 0x04u, 0x01u, tmp[1], tmp[2], 0x00u };
				fbt.user_vendor_ack_count++;
				fbt_user_rx_push_locked(cc, sizeof(cc));
			}
			lck_mtx_unlock(&fbt_lock);
			return 0;
		}
	}
		fbt_ibs_wake_soc();
		bool ok = fbt_uart_tx(tmp, n);
		(void)fbt_pump_uart_to_user_locked();
		thread_wakeup((event_t)&fbt.rx_poll_wait);
		lck_mtx_unlock(&fbt_lock);
		if (!ok) {
			return EIO;
		}
	}
	return 0;
}

static int
fbt_dev_select(__unused dev_t dev, int which, void *wql, struct proc *p)
{
	int ready = 0;
	lck_mtx_lock(&fbt_lock);
	switch (which) {
	case FREAD:
		(void)fbt_pump_uart_to_user_locked();
		if (fbt_user_rx_avail_locked() > 0u) {
			ready = 1;
		} else {
			selrecord(p, &fbt.rx_sel, wql);
		}
		break;
	case FWRITE:
		ready = 1;
		break;
	default:
		break;
	}
	lck_mtx_unlock(&fbt_lock);
	return ready;
}

static int
fbt_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)
{
	struct fbt_termios64 {
		uint64_t iflag, oflag, cflag, lflag;
		uint8_t cc[20];
		uint32_t pad;
		uint64_t ispeed, ospeed;
	};
	static struct fbt_termios64 saved_tio = {
		.cflag = 0x300ULL | 0x800ULL | 0x8000ULL | 0x10000ULL | 0x20000ULL,
		.ispeed = 3200000ULL,
		.ospeed = 3200000ULL,
	};

	/* 支持常见非阻塞、可读字节数查询、TTY 串口属性以及 BlueTool 同步等待 WCN7850 H4 就绪 */
	switch ((uint32_t)cmd) {
	case 0x20004254u: /* FBT_IOC_WAIT_READY */ {
		lck_mtx_lock(&fbt_lock);
		bool ok = fbt.ready ? true : fbt_wait_ready_locked(12000u);
		lck_mtx_unlock(&fbt_lock);
		return ok ? 0 : ETIMEDOUT;
	}
	case 0x40487413u: /* TIOCGETA */
		if (data != NULL) {
			memcpy(data, &saved_tio, sizeof(saved_tio));
		}
		return 0;
	case 0x80487414u: /* TIOCSETA */
	case 0x80487415u: /* TIOCSETAW */
	case 0x80487416u: /* TIOCSETAF */
		if (data != NULL) {
			memcpy(&saved_tio, data, sizeof(saved_tio));
		}
		return 0;
	case 0x80085402u: /* IOSSIOSPEED */
		if (data != NULL) {
			uint64_t sp = 0;
			memcpy(&sp, data, sizeof(sp));
			saved_tio.ispeed = saved_tio.ospeed = sp;
		}
		return 0;
	case 0x4004746au: /* TIOCMGET */
		if (data != NULL) {
			*(int *)data = 0x002 | 0x004 | 0x020 | 0x040 | 0x100;
		}
		return 0;
	case 0x40047473u: /* TIOCOUTQ */
		if (data != NULL) {
			*(int *)data = 0;
		}
		return 0;
	case 0x4004667fu: /* FIONREAD */
		if (data != NULL) {
			lck_mtx_lock(&fbt_lock);
			(void)fbt_pump_uart_to_user_locked();
			*(int *)data = (int)fbt_user_rx_avail_locked();
			lck_mtx_unlock(&fbt_lock);
		}
		return 0;
	default:
		return 0;
	}
}

static const struct cdevsw fbt_cdevsw = {
	.d_open = fbt_dev_open, .d_close = fbt_dev_close,
	.d_read = fbt_dev_read, .d_write = fbt_dev_write,
	.d_ioctl = fbt_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset,
	.d_select = fbt_dev_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

extern void hakios_bt_publish_ioservice(const uint8_t mac[6]);

static void
fbt_register_dev(void)
{
	static const uint8_t bt_mac[6] = { 0x02, 0x78, 0x50, 0x13, 0x00, 0x02 };

	if (fbt.dev_registered) {
		return;
	}
	hakios_bt_publish_ioservice(bt_mac);
	if (fbt.dev_major <= 0) {
		int major = cdevsw_add(-1, &fbt_cdevsw);
		if (major < 0) {
			return;
		}
		fbt.dev_major = major;
	}
	dev_t d = makedev(fbt.dev_major, 0);
	void *n0 = devfs_make_node(d, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-bt");
	if (n0 != NULL) {
		(void)devfs_make_node(d, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-bt-in");
		(void)devfs_make_node(d, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-bt-out");
		(void)devfs_make_node(d, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "cu.bluetooth");
		fbt.dev_registered = true;
		printf("fuxi-bt: /dev/hakios-bt (+ -in/-out + /dev/cu.bluetooth) registered (major=%d) for bluetoothd\n",
		    fbt.dev_major);
	}
}

/* ---- 6. Background bring-up & live H4 RX pump thread ---- */

static void
fbt_thread(__unused void *param, __unused wait_result_t res)
{
	/* 等待 3 秒让 WCN7850 Wi-Fi (en0) 与 audio 电源轨稳定，每 250ms 重试注册 devfs，确保比 bluetoothd 15s 超时早得多进入 H4 就绪 */
	for (unsigned w = 0; w < 12u && fbt.wanted; w++) {
		if (!fbt.dev_registered) {
			fbt_register_dev();
		}
		fbt_sleep_ms(250u);
	}
	if (!fbt.dev_registered) {
		fbt_register_dev();
	}
	if (!fbt.wanted) {
		goto out;
	}

	/* Map per-page exactly like verified hakios.fuxi_audio.c (never map QUP2 wrapper 0x8c0000!) */
	fbt.gcc_low  = ml_io_map(FUXI_GCC_BASE, 0x1000ULL);
	fbt.gcc_1e   = ml_io_map(FUXI_GCC_BASE + 0x1e000ULL, 0x1000ULL);
	fbt.gcc_23   = ml_io_map(FUXI_GCC_BASE + 0x23000ULL, 0x1000ULL);
	fbt.gcc_vote = ml_io_map(FUXI_GCC_BASE + 0x52000ULL, 0x1000ULL);
	fbt.se       = ml_io_map(FUXI_QUP2_SE6_BASE, FUXI_QUP2_SE6_SIZE);
	fbt.pin_cts  = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_CTS * 0x1000ULL, 0x1000ULL);
	fbt.pin_rts  = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_RTS * 0x1000ULL, 0x1000ULL);
	fbt.pin_tx   = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_TX  * 0x1000ULL, 0x1000ULL);
	fbt.pin_rx   = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_RX  * 0x1000ULL, 0x1000ULL);
	fbt.pin_en   = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_EN  * 0x1000ULL, 0x1000ULL);
	fbt.pin_sw   = ml_io_map(FUXI_TLMM_BASE + (uint64_t)GPIO_BT_SW_CTRL * 0x1000ULL, 0x1000ULL);
	if (!fbt.gcc_low || !fbt.gcc_1e || !fbt.gcc_23 || !fbt.gcc_vote || !fbt.se ||
	    !fbt.pin_cts || !fbt.pin_rts || !fbt.pin_tx || !fbt.pin_rx || !fbt.pin_en || !fbt.pin_sw) {
		printf("fuxi-bt: MMIO map failed\n");
		goto out;
	}

	if (!fbt_clocks_and_pins_up() || !fbt_uart_init()) {
		goto out;
	}
	fbt.hw_up = true;

	/* Handshake with WCN7850 ROM bootloader at 115200 bps (retry up to 3x) */
	bool ver_ok = false;
	for (unsigned attempt = 0; attempt < 3 && !ver_ok; attempt++) {
		fbt_rx_flush();
		ver_ok = fbt_qca_read_version();
		if (!ver_ok) {
			/* Fallback: mask CTS in case flow-control polarity differed */
			fbt_wr(fbt.se, SE_UART_TX_TRANS_CFG, 1u << 1);
			fbt_sleep_ms(50);
		}
	}
	if (!ver_ok) {
		printf("fuxi-bt: WCN7850 did not answer 0xFC00/0x19 at 115200 (tx=%u rx=%u ios=%#x)\n",
		    fbt.tx_bytes_total, fbt.rx_bytes_total, fbt_rd(fbt.se, SE_GENI_IOS));
		goto out;
	}

	/* Load Xiaomi 13 WCN7850 rampatch & NVM from bootstrap APFS /fw/ */
	uint64_t patch_sz = 0, nvm_sz = 0;
	const uint8_t *patch = hakios_image_file("fw", "hmtbtfw20.tlv", &patch_sz, NULL);
	const uint8_t *nvm = hakios_image_file("fw", "hmtnv20.bin", &nvm_sz, NULL);
	if (patch == NULL || patch_sz == 0 || nvm == NULL || nvm_sz == 0) {
		printf("fuxi-bt: missing /fw/hmtbtfw20.tlv (%llu) or /fw/hmtnv20.bin (%llu)\n",
		    patch_sz, nvm_sz);
		goto out;
	}

	/* Try upgrading to 3.2 Mbps for <1s firmware download; fallback cleanly to 115200 */
	uint8_t nvm_baud = QCA_BAUD_115200;
	if (fbt_qca_set_baudrate(QCA_BAUD_3200000, 3200000u)) {
		nvm_baud = QCA_BAUD_3200000;
	}

	if (!fbt_qca_download_tlv("hmtbtfw20.tlv", patch, (uint32_t)patch_sz, false, nvm_baud)) {
		goto out;
	}
	fbt_sleep_ms(15);

	/* Query Board ID (optional, mirrors btqca.c L814) */
	uint8_t bid_req = QCA_EDL_GET_BID_REQ, rsp[64], rlen = 0;
	if (fbt_hci_cmd_sync(QCA_EDL_PATCH_CMD, &bid_req, 1u, rsp, &rlen, 500u) && rlen >= 5u) {
		printf("fuxi-bt: WCN7850 board_id=%#x (raw=%02x %02x %02x %02x %02x len=%u)\n",
		    ((uint16_t)rsp[3] << 8) | rsp[4], rsp[0], rsp[1], rsp[2], rsp[3], rsp[4], rlen);
	}

	if (!fbt_qca_download_tlv("hmtnv20.bin", nvm, (uint32_t)nvm_sz, true, nvm_baud)) {
		goto out;
	}
	fbt_sleep_ms(20);

	/* Disable SoC debug logging (btqca.c L877) */
	static const uint8_t dis_log[2] = { 0x14u, 0x00u };
	(void)fbt_hci_cmd_sync(QCA_DISABLE_LOGGING, dis_log, 2u, rsp, &rlen, 500u);

	/* Standard HCI_Reset（带 3 次重试以规避 WCN7850 NVM 加载后固件冷启动竞态） */
	bool reset_ok = false;
	for (int attempt = 0; attempt < 3; attempt++) {
		if (fbt_hci_cmd_sync(HCI_OP_RESET, NULL, 0u, rsp, &rlen, 1500u) && (rlen == 0 || rsp[0] == 0)) {
			reset_ok = true;
			break;
		}
		printf("fuxi-bt: HCI_Reset try %d failed (rlen=%u st=%#x), retrying...\n",
		    attempt + 1, rlen, rlen ? rsp[0] : 0xffu);
		fbt_sleep_ms(80u);
	}
	if (!reset_ok) {
		printf("fuxi-bt: HCI_Reset failed after 3 tries\n");
		goto out;
	}

	/* Read FW Build Info (btqca.c L913) */
	uint8_t binfo_req = QCA_EDL_GET_BUILD_INFO;
	if (fbt_hci_cmd_sync(QCA_EDL_PATCH_CMD, &binfo_req, 1u, rsp, &rlen, 500u) && rlen >= 4u) {
		uint32_t blen = rsp[2];
		if (blen > rlen - 3u) blen = rlen - 3u;
		if (blen >= 60u) blen = 59u;
		char bstr[64];
		memcpy(bstr, &rsp[3], blen);
		bstr[blen] = '\0';
		printf("fuxi-bt: FW build=\"%s\"\n", bstr);
	}

	/* Write valid locally-administered BD_ADDR via QCA NVM tag 2 (0xFC0B) if chip still holds default 00:00:00:00:5a:ad */
	if (fbt_hci_cmd_sync(HCI_OP_READ_BD_ADDR, NULL, 0u, rsp, &rlen, 500u) && rlen >= 7u && rsp[0] == 0) {
		memcpy(fbt.bdaddr, &rsp[1], 6u);
		if (fbt.bdaddr[5] == 0u && fbt.bdaddr[4] == 0u && fbt.bdaddr[3] == 0u && fbt.bdaddr[2] == 0u) {
			/* EDL_NVM_ACCESS_SET_REQ_CMD(0x01), TAG=0x02, LEN=6, BD_ADDR(LE) = 02:78:50:13:00:02 */
			static const uint8_t nvm_bda[9] = { 0x01, 0x02, 0x06, 0x02, 0x00, 0x13, 0x50, 0x78, 0x02 };
			(void)fbt_hci_send_cmd(QCA_EDL_NVM_ACCESS, nvm_bda, 9u);
			fbt_sleep_ms(30);
			fbt_rx_flush();
			/* Also try EDL_WRITE_BD_ADDR_OPCODE(0xFC14) (btqca.c L939) */
			static const uint8_t wr_bda[6] = { 0x02, 0x78, 0x50, 0x13, 0x00, 0x02 };
			(void)fbt_hci_send_cmd(QCA_EDL_WRITE_BD_ADDR, wr_bda, 6u);
			fbt_sleep_ms(30);
			fbt_rx_flush();
			if (fbt_hci_cmd_sync(HCI_OP_READ_BD_ADDR, NULL, 0u, rsp, &rlen, 500u) && rlen >= 7u && rsp[0] == 0) {
				memcpy(fbt.bdaddr, &rsp[1], 6u);
			}
		}
	}

	/* Read Local Version & final BD_ADDR */
	if (fbt_hci_cmd_sync(HCI_OP_READ_LOCAL_VER, NULL, 0u, rsp, &rlen, 500u) && rlen >= 9u && rsp[0] == 0) {
		uint16_t mfg = (uint16_t)rsp[5] | ((uint16_t)rsp[6] << 8);
		uint16_t lmp_sub = (uint16_t)rsp[7] | ((uint16_t)rsp[8] << 8);
		printf("fuxi-bt: HCI_Reset OK! hci_ver=%#x lmp_ver=%#x mfg=%#x lmp_sub=%#x\n",
		    rsp[1], rsp[4], mfg, lmp_sub);
	}
	printf("fuxi-bt: BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    fbt.bdaddr[5], fbt.bdaddr[4], fbt.bdaddr[3], fbt.bdaddr[2], fbt.bdaddr[1], fbt.bdaddr[0]);

	/* 先完成 1.5s 硬件 BLE 扫描自检，随后通过 HCI_Reset 清除 Legacy 扫描模式锁死并恢复合法 BD_ADDR 移交给 bluetoothd */
	fbt_ble_scan_selftest();
	if (fbt_hci_cmd_sync(HCI_OP_RESET, NULL, 0u, rsp, &rlen, 1500u)) {
		static const uint8_t nvm_bda2[9] = { 0x01, 0x02, 0x06, 0x02, 0x00, 0x13, 0x50, 0x78, 0x02 };
		(void)fbt_hci_send_cmd(QCA_EDL_NVM_ACCESS, nvm_bda2, 9u);
		fbt_sleep_ms(20);
		fbt_rx_flush();
		static const uint8_t wr_bda2[6] = { 0x02, 0x78, 0x50, 0x13, 0x00, 0x02 };
		(void)fbt_hci_send_cmd(QCA_EDL_WRITE_BD_ADDR, wr_bda2, 6u);
		fbt_sleep_ms(20);
	}
	lck_mtx_lock(&fbt_lock);
	fbt_rx_flush();
	fbt.user_rx_head = fbt.user_rx_tail = 0;
	fbt.user_rand_addr_set = false;
	fbt.user_leg_scan_en = false;
	fbt.user_ext_scan_en = false;
	fbt.ready = true;
	thread_wakeup((event_t)&fbt.ready_wait);
	lck_mtx_unlock(&fbt_lock);
	printf("fuxi-bt: WCN7850 H4 HCI ready @ %u bps, handing over to bluetoothd RX pump\n", fbt.baud);

	/* 持续泵送 WCN7850 真实 H4 事件/数据到 /dev/hakios-bt-out 供 bluetoothd 消费；
	 * 无数据时平滑退避 (2->5->12->50ms, 满 ~1.5s 降至 20Hz 省电)，收发包/A2DP 音频流 0ms 瞬醒回 200us->2ms 高速泵送 */
	uint32_t wb1_en = 1u;
	uint32_t dark_poll_en = 1u;
	PE_parse_boot_argn("wb1", &wb1_en, sizeof(wb1_en));
	PE_parse_boot_argn("fuxi_dark_poll", &dark_poll_en, sizeof(dark_poll_en));
	if (wb1_en == 0u) {
		dark_poll_en = 0u;
	}
	uint32_t idle_streak = 0;
	while (fbt.wanted && fbt.ready) {
		lck_mtx_lock(&fbt_lock);
		uint32_t moved = fbt_pump_uart_to_user_locked();
		lck_mtx_unlock(&fbt_lock);
		if (moved > 0u) {
			idle_streak = 0;
			fbt_sleep_us(200u);
		} else {
			bool is_dark = (dark_poll_en != 0u) && (hakios_fb_panel_is_dark != NULL) &&
			    (hakios_fb_panel_is_dark() != 0);
			uint32_t wait_ms = (idle_streak < 25u) ? 2u :
			    (idle_streak < 75u) ? 5u :
			    (idle_streak < 175u) ? 12u :
			    (is_dark ? 100u : 50u);
			if (idle_streak < 200u) {
				idle_streak++;
			}
			uint64_t deadline;
			clock_interval_to_deadline(wait_ms, NSEC_PER_MSEC, &deadline);
			assert_wait_deadline((event_t)&fbt.rx_poll_wait, THREAD_UNINT, deadline);
			if (!fbt.wanted || !fbt.ready) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				break;
			}
			if (thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED) {
				idle_streak = 0;
			}
		}
	}

out:
	lck_mtx_lock(&fbt_lock);
	fbt.ready = false;
	thread_wakeup((event_t)&fbt.ready_wait);
	thread_wakeup((event_t)&fbt.user_rx_wait);
	lck_mtx_unlock(&fbt_lock);
	os_atomic_store(&fbt.running, 0u, release);
	thread_terminate(current_thread());
}

void
hakios_fuxi_bt_stop(void)
{
	fbt.wanted = false;
	fbt.ready = false;
	thread_wakeup((event_t)&fbt.ready_wait);
	thread_wakeup((event_t)&fbt.user_rx_wait);
	thread_wakeup((event_t)&fbt.rx_poll_wait);
	if (fbt.user_cmd_count > 0u) {
		printf("fuxi-bt: userland summary: cmds=%u vendor_ack=%u rx_bytes=%u drops=%u acl_tx=%u(%uB) acl_rx=%u(%uB)\n",
		    fbt.user_cmd_count, fbt.user_vendor_ack_count, fbt.user_rx_bytes, fbt.rx_ring_drops,
		    fbt.user_acl_tx_count, fbt.user_acl_tx_bytes, fbt.user_acl_rx_count, fbt.user_acl_rx_bytes);
	}
}

void
hakios_fuxi_bt_quiesce(void)
{
	/* 单核关中断路径调用：严禁调用 thread_wakeup/printf，仅停标志并拉低 bt_en */
	fbt.wanted = false;
	fbt.ready = false;
	if (fbt.pin_en != 0) {
		/* Pull bt_en low cleanly on return to UEFI (never touch Wi-Fi wl_en gpio80!) */
		fbt_wr(fbt.pin_en, 4u, 0u);
	}
}

__startup_func
static void
fuxi_bt_init(void)
{
	uint32_t en = 0, wpw = 0;
	thread_t th;

	if (PE_parse_boot_argn("fuxi_bt", &en, sizeof(en))) {
		if (en == 0u) {
			return;
		}
	} else if (!PE_parse_boot_argn("fuxi_wifi_power", &wpw, sizeof(wpw)) || wpw == 0u) {
		return;
	}
	fbt.wanted = true;
	os_atomic_store(&fbt.running, 1u, release);
	if (kernel_thread_start(fbt_thread, NULL, &th) != KERN_SUCCESS) {
		fbt.wanted = false;
		os_atomic_store(&fbt.running, 0u, release);
		printf("fuxi-bt: failed to start bring-up thread\n");
		return;
	}
	thread_deallocate(th);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, fuxi_bt_init);
