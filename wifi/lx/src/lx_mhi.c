/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Clean-room MHI Host and QRTR-over-MHI (IPCR channels 20/21) implementation
 * for WCN7850 on HakiOS/ath12k, following the hardware programming sequence
 * verified on the Xiaomi 13 (fuxi) in r135.
 */
#include <sys/param.h>
#include <sys/systm.h>

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mhi.h>
#include <linux/slab.h>

#include <lx_os.h>
#include "lx.h"

/* MHI register offsets inside BAR0 + MHI window. */
#define MHI_REG_REGLEN		0x00u
#define MHI_REG_VER		0x08u
#define MHI_REG_CFG		0x10u
#define MHI_REG_CHDBOFF		0x18u
#define MHI_REG_ERDBOFF		0x20u
#define MHI_REG_BHI_OFF		0x28u
#define MHI_REG_BHIE_OFF	0x2cu
#define MHI_REG_CTRL		0x38u
#define MHI_REG_STATUS		0x48u
#define MHI_REG_CCABAP_LO	0x58u
#define MHI_REG_CCABAP_HI	0x5cu
#define MHI_REG_ECABAP_LO	0x60u
#define MHI_REG_ECABAP_HI	0x64u
#define MHI_REG_CRCBAP_LO	0x68u
#define MHI_REG_CRCBAP_HI	0x6cu
#define MHI_REG_CRDB_LO		0x70u
#define MHI_REG_CTRLBASE_LO	0x80u
#define MHI_REG_CTRLBASE_HI	0x84u
#define MHI_REG_CTRLLIMIT_LO	0x88u
#define MHI_REG_CTRLLIMIT_HI	0x8cu
#define MHI_REG_DATABASE_LO	0x98u
#define MHI_REG_DATABASE_HI	0x9cu
#define MHI_REG_DATALIMIT_LO	0xa0u
#define MHI_REG_DATALIMIT_HI	0xa4u
#define MHI_REG_WAKE		0xc0u

#define MHI_STATUS_READY	(1u << 0)
#define MHI_STATUS_SYSERR	(1u << 2)
#define MHI_CTRL_RESET		(1u << 1)
#define MHI_CTRL_M0		(2u << 8)
#define MHI_CTRL_M3		(6u << 8)

/* BHI register offsets relative to BHI base (usually 0x100). */
#define BHI_IMGADDR_LO		0x08u
#define BHI_IMGADDR_HI		0x0cu
#define BHI_IMGSIZE		0x10u
#define BHI_IMGTXDB		0x18u
#define BHI_INTVEC		0x20u
#define BHI_EXECENV		0x28u
#define BHI_STATUS		0x2cu
#define BHI_ERRCODE		0x30u
#define BHI_ERRDBG1		0x34u
#define BHI_ERRDBG2		0x38u
#define BHI_ERRDBG3		0x3cu

/* BHIe register offsets relative to BHIe base (usually 0x224). */
#define BHIE_TXVECADDR_LO	0x2cu
#define BHIE_TXVECADDR_HI	0x30u
#define BHIE_TXVECSIZE		0x34u
#define BHIE_TXVECDB		0x3cu
#define BHIE_TXVECSTATUS	0x44u

#define MHI_EE_PBL		0u
#define MHI_EE_SBL		1u
#define MHI_EE_AMSS		2u
#define MHI_EE_RDDM		3u

#define MHI_CHAN_IPCR_TX	20u
#define MHI_CHAN_IPCR_RX	21u
#define MHI_IPCR_RING_LEN	64u
#define MHI_ER0_LEN		32u
#define MHI_ER1_LEN		256u
#define MHI_CMD_LEN		128u
#define MHI_MAX_SEGS		64u
#define MHI_IPCR_TX_SLOTS	32u
#define MHI_IPCR_RX_SLOTS	63u
#define MHI_IPCR_BUF_SZ		8192u

struct __attribute__((packed)) mhi_chan_ctxt {
	uint32_t chcfg;
	uint32_t chtype;
	uint32_t erindex;
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct __attribute__((packed)) mhi_er_ctxt {
	uint32_t intmod;
	uint32_t ertype;
	uint32_t msivec;
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct __attribute__((packed)) mhi_cmd_ctxt {
	uint32_t resv0;
	uint32_t resv1;
	uint32_t resv2;
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
};

struct mhi_tre {
	uint64_t ptr;
	uint32_t dword[2];
};

struct mhi_bhie_vec {
	uint64_t addr;
	uint64_t size;
};

struct lx_mhi_state {
	struct mhi_controller		pub;
	struct mhi_device		dev;
	const struct mhi_controller_config *cfg;
	const struct firmware		*fw_handle;

	bool				registered;
	bool				prepared;
	bool				powered;
	bool				crash_dumped;
	volatile bool			running;
	volatile bool			worker_exited;
	int				ev_wake;

	uint32_t			chdb;
	uint32_t			erdb;
	uint32_t			bhi;
	uint32_t			bhie;

	/* SBL and BHIe DMA allocations */
	void				*sbl_va;
	dma_addr_t			sbl_iova;
	size_t				sbl_len;

	struct mhi_bhie_vec		*bhie_tab_va;
	dma_addr_t			bhie_tab_iova;
	size_t				bhie_tab_bytes;
	uint32_t			n_segs;
	void				*seg_va[MHI_MAX_SEGS];
	dma_addr_t			seg_iova[MHI_MAX_SEGS];
	size_t				seg_sz[MHI_MAX_SEGS];

	/* Contexts and rings */
	struct mhi_chan_ctxt		*ch_ctxt;
	dma_addr_t			ch_ctxt_iova;
	struct mhi_er_ctxt		*er_ctxt;
	dma_addr_t			er_ctxt_iova;
	struct mhi_cmd_ctxt		*cmd_ctxt;
	dma_addr_t			cmd_ctxt_iova;

	struct mhi_tre			*cmd_ring;
	dma_addr_t			cmd_ring_iova;
	struct mhi_tre			*er0_ring;
	dma_addr_t			er0_ring_iova;
	struct mhi_tre			*er1_ring;
	dma_addr_t			er1_ring_iova;
	struct mhi_tre			*ipcr_tx_ring;
	dma_addr_t			ipcr_tx_iova;
	struct mhi_tre			*ipcr_rx_ring;
	dma_addr_t			ipcr_rx_iova;

	/* IPCR staging buffers */
	uint8_t				*tx_bufs;
	dma_addr_t			tx_bufs_iova;
	bool				tx_in_use[MHI_IPCR_TX_SLOTS];
	uint8_t				*rx_bufs;
	dma_addr_t			rx_bufs_iova;

	uint32_t			er0_idx;
	uint32_t			er1_idx;
	uint32_t			cmd_idx;
	uint32_t			tx_wp_idx;
	uint32_t			rx_wp_idx;
	bool				irqs_requested;
};

static struct lx_mhi_state *lx_mhi_active;
static volatile int lx_mhi_syserr;

bool
lx_mhi_crashed(void)
{
	return (__atomic_load_n(&lx_mhi_syserr, __ATOMIC_ACQUIRE) != 0);
}

void
lx_mhi_clear_crash(void)
{
	__atomic_store_n(&lx_mhi_syserr, 0, __ATOMIC_RELEASE);
}

static inline struct lx_mhi_state *
lx_mhi_priv(struct mhi_controller *c)
{
	return ((struct lx_mhi_state *)c);
}

static inline uint32_t
mhi_rd(struct lx_mhi_state *m, uint32_t off)
{
	uint32_t val = 0xffffffffu;
	(void)m->pub.read_reg(&m->pub, (uint8_t __iomem *)m->pub.regs + off, &val);
	return (val);
}

static inline void
mhi_wr(struct lx_mhi_state *m, uint32_t off, uint32_t val)
{
	m->pub.write_reg(&m->pub, (uint8_t __iomem *)m->pub.regs + off, val);
}

static inline void
mhi_db(struct lx_mhi_state *m, uint32_t off, uint64_t val)
{
	mhi_wr(m, off + 4u, (uint32_t)(val >> 32));
	mhi_wr(m, off, (uint32_t)val);
}

#ifdef LX12_BUILD
#define LX_WCN_WINDOW_REG	0x310cu
#define LX_WCN_WINDOW_EN	0x40000000u
#define LX_WCN_WINDOW_START	0x80000u
#define LX_WCN_WINDOW_MASK	0x7ffffu

static void
lx_mhi_dump_sram_range(struct lx_mhi_state *m, uint32_t base, uint32_t bytes, const char *tag, bool dump_strings)
{
	uint32_t worig, cur_win = UINT32_MAX;
	uint8_t sbuf[256];
	uint32_t nstr = 0;

	worig = mhi_rd(m, LX_WCN_WINDOW_REG);
	if (worig == 0xffffffffu) {
		lx_tell("lx-mhi: %s window reg unreadable (0xffffffff)\n", tag);
		return;
	}
	lx_tell("lx-mhi: %s start=%#x bytes=%u winreg=%#x\n", tag, base, bytes, worig);
	for (uint32_t off = 0; off < bytes; off += 16u) {
		uint32_t addr = base + off;
		uint32_t widx = (addr >> 19) & 0x3fu;
		uint32_t w[4];

		if (widx != cur_win) {
			uint32_t wval = (worig & ~0x3fu) | LX_WCN_WINDOW_EN | widx;
			mhi_wr(m, LX_WCN_WINDOW_REG, wval);
			(void)mhi_rd(m, LX_WCN_WINDOW_REG);
			cur_win = widx;
		}
		for (uint32_t i = 0; i < 4u; i++)
			w[i] = mhi_rd(m, LX_WCN_WINDOW_START + ((addr + i * 4u) & LX_WCN_WINDOW_MASK));
		if (off < 256u || bytes <= 512u || off + 256u >= bytes) {
			if ((w[0] | w[1] | w[2] | w[3]) != 0u) {
				lx_tell("lx-mhi: %s+%04x: %08x %08x %08x %08x\n",
				    tag, off, w[0], w[1], w[2], w[3]);
			}
		}
		if (dump_strings && nstr < 32u) {
			for (uint32_t i = 0; i < 4u; i++) {
				uint32_t v = w[i];
				sbuf[(off & 0xffu) + i * 4u + 0u] = (uint8_t)(v & 0xffu);
				sbuf[(off & 0xffu) + i * 4u + 1u] = (uint8_t)((v >> 8) & 0xffu);
				sbuf[(off & 0xffu) + i * 4u + 2u] = (uint8_t)((v >> 16) & 0xffu);
				sbuf[(off & 0xffu) + i * 4u + 3u] = (uint8_t)((v >> 24) & 0xffu);
			}
			if (((off + 16u) & 0xffu) == 0u) {
				for (uint32_t p = 0; p < 256u && nstr < 32u; ) {
					if (sbuf[p] < 0x20u || sbuf[p] > 0x7eu) {
						p++;
						continue;
					}
					uint32_t e = p;
					while (e < 256u && sbuf[e] >= 0x20u && sbuf[e] <= 0x7eu)
						e++;
					if (e - p >= 10u) {
						char tmp[97];
						uint32_t c = e - p;
						if (c > 96u)
							c = 96u;
						memcpy(tmp, sbuf + p, c);
						tmp[c] = '\0';
						lx_tell("lx-mhi: %s-str#%u +%#x: %s\n",
						    tag, ++nstr, (off & ~0xffu) + p, tmp);
					}
					p = e + 1u;
				}
			}
		}
	}
	mhi_wr(m, LX_WCN_WINDOW_REG, worig);
	(void)mhi_rd(m, LX_WCN_WINDOW_REG);
}
#endif

static uint32_t
lx_mhi_drain_er0(struct lx_mhi_state *m, bool *saw_m0, bool *saw_sbl, bool *saw_amss, uint32_t *cmd_done)
{
	volatile struct mhi_er_ctxt *er = m->er_ctxt;
	volatile struct mhi_tre *ring = m->er0_ring;
	uint64_t base = m->er0_ring_iova;
	uint64_t rp;
	uint32_t dev_idx, handled = 0;

	if (er == NULL || ring == NULL)
		return (0);
	__asm__ volatile("dsb sy" ::: "memory");
	rp = er[0].rp;
	if (rp < base || rp >= base + MHI_ER0_LEN * sizeof(*ring) ||
	    ((rp - base) & (sizeof(*ring) - 1u)))
		return (0);
	dev_idx = (uint32_t)((rp - base) / sizeof(*ring));
	while (m->er0_idx != dev_idx && handled < MHI_ER0_LEN) {
		uint32_t dw0 = ring[m->er0_idx].dword[0];
		uint32_t dw1 = ring[m->er0_idx].dword[1];
		uint32_t type = (dw1 >> 16) & 0xffu;
		uint32_t code = (dw0 >> 24) & 0xffu;
		static uint32_t er0_log_cnt;

		if (m->running && (er0_log_cnt < 32u || type == 0x40u || type == 0x20u)) {
			er0_log_cnt++;
			lx_tell("lx-mhi: er0#%u typ=%#x code=%#x dw0=%#x dw1=%#x\n",
			    er0_log_cnt, type, code, dw0, dw1);
		}

		if (type == 0x20u && code == 2u && saw_m0 != NULL)
			*saw_m0 = true;
		if (type == 0x40u && code == 1u && saw_sbl != NULL)
			*saw_sbl = true;
		if (type == 0x40u && (code == 2u || code == 4u) && saw_amss != NULL)
			*saw_amss = true;
		if (type == 0x21u && cmd_done != NULL)
			(*cmd_done)++;
		if (type == 0x40u && code == 3u && m->running) {
			__atomic_store_n(&lx_mhi_syserr, 1, __ATOMIC_RELEASE);
			if (m->pub.status_cb != NULL)
				m->pub.status_cb(&m->pub, MHI_CB_EE_RDDM);
		}
		if (type == 0x20u && code == 0xffu && m->running) {
			__atomic_store_n(&lx_mhi_syserr, 1, __ATOMIC_RELEASE);
			if (m->pub.status_cb != NULL)
				m->pub.status_cb(&m->pub, MHI_CB_SYS_ERROR);
		}

		m->er0_idx = (m->er0_idx + 1u) % MHI_ER0_LEN;
		handled++;
	}
	if (handled > 0) {
		uint32_t new_wp_idx = (m->er0_idx + MHI_ER0_LEN - 1u) % MHI_ER0_LEN;
		uint64_t new_wp = base + (uint64_t)new_wp_idx * sizeof(*ring);
		er[0].wp = new_wp;
		__asm__ volatile("dsb sy" ::: "memory");
		mhi_db(m, m->erdb, new_wp);
	}
	return (handled);
}

static uint32_t
lx_mhi_drain_er1(struct lx_mhi_state *m)
{
	volatile struct mhi_er_ctxt *er = m->er_ctxt;
	volatile struct mhi_tre *ring = m->er1_ring;
	uint64_t base = m->er1_ring_iova;
	uint64_t rp;
	uint32_t dev_idx, handled = 0, rx_requeued = 0;

	if (er == NULL || ring == NULL)
		return (0);
	__asm__ volatile("dsb sy" ::: "memory");
	rp = er[1].rp;
	if (rp < base || rp >= base + MHI_ER1_LEN * sizeof(*ring) ||
	    ((rp - base) & (sizeof(*ring) - 1u)))
		return (0);
	dev_idx = (uint32_t)((rp - base) / sizeof(*ring));
	while (m->er1_idx != dev_idx && handled < MHI_ER1_LEN) {
		uint64_t eptr = ring[m->er1_idx].ptr;
		uint32_t dw0 = ring[m->er1_idx].dword[0];
		uint32_t dw1 = ring[m->er1_idx].dword[1];
		uint32_t chid = (dw1 >> 24) & 0xffu;
		uint32_t typ = (dw1 >> 16) & 0xffu;
		uint32_t cc = (dw0 >> 24) & 0xffu;
		uint32_t xlen = dw0 & 0xffffu;
		static uint32_t er1_log_cnt;

		if (er1_log_cnt < 64u || (typ != 0x22u) || (cc != 1u && cc != 2u)) {
			er1_log_cnt++;
			lx_tell("lx-mhi: er1#%u typ=%#x cc=%#x chid=%u len=%u eptr=%#llx\n",
			    er1_log_cnt, typ, cc, chid, xlen, (unsigned long long)eptr);
		}

		if (typ == 0x22u && chid == MHI_CHAN_IPCR_RX && xlen > 0 &&
		    eptr >= m->ipcr_rx_iova &&
		    eptr < m->ipcr_rx_iova + MHI_IPCR_RING_LEN * sizeof(struct mhi_tre)) {
			uint32_t tre_idx = (uint32_t)((eptr - m->ipcr_rx_iova) / sizeof(struct mhi_tre));
			uint64_t buf_iova = m->ipcr_rx_ring[tre_idx].ptr;
			uint32_t buf_idx = (uint32_t)((buf_iova - m->rx_bufs_iova) / MHI_IPCR_BUF_SZ);
			if (buf_idx < MHI_IPCR_RX_SLOTS && xlen <= MHI_IPCR_BUF_SZ) {
				const uint8_t *buf = m->rx_bufs + (size_t)buf_idx * MHI_IPCR_BUF_SZ;
				lx_os_qrtr_input(buf, xlen);

				/* Re-queue this RX buffer slot on ch 21 ring. */
				uint32_t next_slot = m->rx_wp_idx;
				m->ipcr_rx_ring[next_slot].ptr = m->rx_bufs_iova + (dma_addr_t)buf_idx * MHI_IPCR_BUF_SZ;
				m->ipcr_rx_ring[next_slot].dword[0] = MHI_IPCR_BUF_SZ;
				m->ipcr_rx_ring[next_slot].dword[1] = (2u << 16) | (1u << 9);
				m->rx_wp_idx = (next_slot + 1u) % MHI_IPCR_RING_LEN;
				rx_requeued++;
			}
		} else if (typ == 0x22u && chid == MHI_CHAN_IPCR_TX &&
		    eptr >= m->ipcr_tx_iova &&
		    eptr < m->ipcr_tx_iova + MHI_IPCR_RING_LEN * sizeof(struct mhi_tre)) {
			uint32_t tre_idx = (uint32_t)((eptr - m->ipcr_tx_iova) / sizeof(struct mhi_tre));
			uint64_t buf_iova = m->ipcr_tx_ring[tre_idx].ptr;
			if (buf_iova >= m->tx_bufs_iova &&
			    buf_iova < m->tx_bufs_iova + MHI_IPCR_TX_SLOTS * MHI_IPCR_BUF_SZ) {
				uint32_t tx_idx = (uint32_t)((buf_iova - m->tx_bufs_iova) / MHI_IPCR_BUF_SZ);
				lx_os_lock();
				m->tx_in_use[tx_idx] = false;
				lx_os_unlock();
			}
		}

		m->er1_idx = (m->er1_idx + 1u) % MHI_ER1_LEN;
		handled++;
	}
	if (rx_requeued > 0) {
		uint64_t ch_wp = m->ipcr_rx_iova + (uint64_t)m->rx_wp_idx * sizeof(struct mhi_tre);
		m->ch_ctxt[MHI_CHAN_IPCR_RX].wp = ch_wp;
		__asm__ volatile("dsb sy" ::: "memory");
		mhi_db(m, m->chdb + 8u * MHI_CHAN_IPCR_RX, ch_wp);
	}
	if (handled > 0) {
		uint32_t new_wp_idx = (m->er1_idx + MHI_ER1_LEN - 1u) % MHI_ER1_LEN;
		uint64_t new_wp = base + (uint64_t)new_wp_idx * sizeof(*ring);
		er[1].wp = new_wp;
		__asm__ volatile("dsb sy" ::: "memory");
		mhi_db(m, m->erdb + 8u, new_wp);
	}
	return (handled);
}

static int
lx_mhi_ipcr_send(const void *data, unsigned long length)
{
	struct lx_mhi_state *m = lx_mhi_active;
	int slot = -1;
	uint32_t wp;
	uint64_t wp_iova;

	if (m == NULL || !m->running || data == NULL || length == 0 || length > MHI_IPCR_BUF_SZ)
		return (ENXIO);

	lx_os_lock();
	for (uint32_t i = 0; i < MHI_IPCR_TX_SLOTS; i++) {
		if (!m->tx_in_use[i]) {
			m->tx_in_use[i] = true;
			slot = (int)i;
			break;
		}
	}
	if (slot < 0) {
		lx_os_unlock();
		return (ENOBUFS);
	}
	wp = m->tx_wp_idx;
	m->tx_wp_idx = (wp + 1u) % MHI_IPCR_RING_LEN;
	memcpy(m->tx_bufs + (size_t)slot * MHI_IPCR_BUF_SZ, data, length);
	m->ipcr_tx_ring[wp].ptr = m->tx_bufs_iova + (dma_addr_t)slot * MHI_IPCR_BUF_SZ;
	m->ipcr_tx_ring[wp].dword[0] = (uint32_t)length;
	m->ipcr_tx_ring[wp].dword[1] = (2u << 16) | (1u << 9); /* TRANSFER | IEOT */
	wp_iova = m->ipcr_tx_iova + (uint64_t)m->tx_wp_idx * sizeof(struct mhi_tre);
	m->ch_ctxt[MHI_CHAN_IPCR_TX].wp = wp_iova;
	__asm__ volatile("dsb sy" ::: "memory");
	mhi_db(m, m->chdb + 8u * MHI_CHAN_IPCR_TX, wp_iova);
	{
		static uint32_t tx_log_cnt;
		uint32_t n = 0;
		const uint8_t *b = (const uint8_t *)data;
		uint8_t h0 = length > 0 ? b[0] : 0, h1 = length > 1 ? b[1] : 0;
		uint8_t h2 = length > 2 ? b[2] : 0, h3 = length > 3 ? b[3] : 0;
		uint8_t h4 = length > 4 ? b[4] : 0, h5 = length > 5 ? b[5] : 0;
		uint8_t h6 = length > 6 ? b[6] : 0, h7 = length > 7 ? b[7] : 0;
		if (tx_log_cnt < 32u)
			n = ++tx_log_cnt;
		lx_os_unlock();
		if (n != 0) {
			lx_tell("lx-mhi: ipcr tx#%u slot=%d wp=%u len=%lu wp_iova=%#llx head=%02x%02x%02x%02x%02x%02x%02x%02x\n",
			    n, slot, wp, length, (unsigned long long)wp_iova,
			    h0, h1, h2, h3, h4, h5, h6, h7);
		}
	}
	return (0);
}

static irqreturn_t
lx_mhi_irq_handler(int irq, void *arg)
{
	struct lx_mhi_state *m = arg;

	(void)irq;
	if (m != NULL && m->running)
		lx_os_wakeup(&m->ev_wake);
	return (IRQ_HANDLED);
}

static void
lx_mhi_dump_crash_state(struct lx_mhi_state *m, const char *tag)
{
	uint32_t mhist, ctrl, ee, bhist, bhi_err, dbg1, dbg2, dbg3;

	if (m == NULL || m->crash_dumped)
		return;
	m->crash_dumped = true;
	mhist = mhi_rd(m, MHI_REG_STATUS);
	ctrl = mhi_rd(m, MHI_REG_CTRL);
	ee = mhi_rd(m, m->bhi + BHI_EXECENV);
	bhist = mhi_rd(m, m->bhi + BHI_STATUS);
	bhi_err = mhi_rd(m, m->bhi + BHI_ERRCODE);
	dbg1 = mhi_rd(m, m->bhi + BHI_ERRDBG1);
	dbg2 = mhi_rd(m, m->bhi + BHI_ERRDBG2);
	dbg3 = mhi_rd(m, m->bhi + BHI_ERRDBG3);
	lx_tell("lx-mhi: crash(%s) mhist=%#x ctrl=%#x ee=%#x bhist=%#x err=%#x dbg=%#x,%#x,%#x\n",
	    tag != NULL ? tag : "?", mhist, ctrl, ee, bhist, bhi_err, dbg1, dbg2, dbg3);
	lx_diag_dump_last();
	lx_pool_dump_crash();
	if (mhist != 0xffffffffu) {
		lx_mhi_dump_sram_range(m, 0x113000u, 20480u, "devmem0", true);
		lx_mhi_dump_sram_range(m, 0x00b500d8u, 32u, "pmm0", false);
		lx_mhi_dump_sram_range(m, 0x00b62080u, 32u, "pmm1", false);
		lx_mhi_dump_sram_range(m, 0x00b900a8u, 32u, "pmm2", false);
		lx_mhi_dump_sram_range(m, 0x00909000u, 64u, "dmac1", false);
		lx_mhi_dump_sram_range(m, 0x00b51000u, 64u, "pmm_cfg", false);
	}
}

static void
lx_mhi_worker(void *arg)
{
	struct lx_mhi_state *m = arg;
	uint32_t idle_ticks = 0;
	bool logged_2s = false, logged_8s = false;

	while (m->running && !lx_abort_wait()) {
		uint32_t n = 0;
		n += lx_mhi_drain_er0(m, NULL, NULL, NULL, NULL);
		n += lx_mhi_drain_er1(m);
		if (n > 0) {
			idle_ticks = 0;
			logged_2s = false;
			logged_8s = false;
			continue;
		}
		idle_ticks++;
		if ((idle_ticks == 1000u && !logged_2s) || (idle_ticks == 4000u && !logged_8s)) {
			const volatile uint32_t *e0 = (const volatile uint32_t *)&m->er_ctxt[0].rp;
			const volatile uint32_t *e1 = (const volatile uint32_t *)&m->er_ctxt[1].rp;
			const volatile uint32_t *rp20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX].rp;
			const volatile uint32_t *wp20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX].wp;
			const volatile uint32_t *c20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX];
			if (idle_ticks == 1000u)
				logged_2s = true;
			else
				logged_8s = true;
			uint32_t mhist = mhi_rd(m, MHI_REG_STATUS);
			uint32_t bhi_err = mhi_rd(m, m->bhi + BHI_ERRCODE);
			uint32_t dbg1 = mhi_rd(m, m->bhi + BHI_ERRDBG1);
			uint32_t dbg2 = mhi_rd(m, m->bhi + BHI_ERRDBG2);
			uint32_t dbg3 = mhi_rd(m, m->bhi + BHI_ERRDBG3);
			lx_tell("lx-mhi: idle %u ticks mhist=%#x ctrl=%#x ee=%#x bhist=%#x err=%#x dbg=%#x,%#x,%#x "
			    "er0rp=%#llx er1rp=%#llx ch20=%#llx/%#llx c20=%#x,%#x,%#x\n",
			    idle_ticks, mhist, mhi_rd(m, MHI_REG_CTRL),
			    mhi_rd(m, m->bhi + BHI_EXECENV), mhi_rd(m, m->bhi + BHI_STATUS),
			    bhi_err, dbg1, dbg2, dbg3,
			    ((unsigned long long)e0[1] << 32) | e0[0],
			    ((unsigned long long)e1[1] << 32) | e1[0],
			    ((unsigned long long)rp20[1] << 32) | rp20[0],
			    ((unsigned long long)wp20[1] << 32) | wp20[0],
			    c20[0], c20[1], c20[2]);
			if (!m->crash_dumped &&
			    (dbg2 == 0x014feeb3u ||
			    (dbg2 != 0u && dbg2 != 0xcafecaceu) ||
			    (bhi_err != 0u && bhi_err != 0xcafecaceu))) {
				lx_mhi_dump_crash_state(m, "idle");
			}
		}
		lx_os_lock();
		if (m->running && !lx_abort_wait())
			(void)lx_os_sleep(&m->ev_wake, 2000000ull); /* 2 ms wake fallback */
		lx_os_unlock();
	}
	lx_os_lock();
	m->worker_exited = true;
	lx_os_wakeup(&m->worker_exited);
	lx_os_unlock();
}

static void
lx_mhi_free_prepared(struct lx_mhi_state *m)
{
	struct device *d = m->pub.cntrl_dev;

	if (m->sbl_va) {
		dma_free_coherent(d, m->sbl_len, m->sbl_va, m->sbl_iova);
		m->sbl_va = NULL;
	}
	for (uint32_t i = 0; i < m->n_segs; i++) {
		if (m->seg_va[i]) {
			dma_free_coherent(d, m->seg_sz[i], m->seg_va[i], m->seg_iova[i]);
			m->seg_va[i] = NULL;
		}
	}
	m->n_segs = 0;
	if (m->bhie_tab_va) {
		dma_free_coherent(d, m->bhie_tab_bytes, m->bhie_tab_va, m->bhie_tab_iova);
		m->bhie_tab_va = NULL;
	}
	if (m->ch_ctxt) { dma_free_coherent(d, 8192, m->ch_ctxt, m->ch_ctxt_iova); m->ch_ctxt = NULL; }
	if (m->er_ctxt) { dma_free_coherent(d, 4096, m->er_ctxt, m->er_ctxt_iova); m->er_ctxt = NULL; }
	if (m->cmd_ctxt) { dma_free_coherent(d, 4096, m->cmd_ctxt, m->cmd_ctxt_iova); m->cmd_ctxt = NULL; }
	if (m->cmd_ring) { dma_free_coherent(d, 4096, m->cmd_ring, m->cmd_ring_iova); m->cmd_ring = NULL; }
	if (m->er0_ring) { dma_free_coherent(d, 4096, m->er0_ring, m->er0_ring_iova); m->er0_ring = NULL; }
	if (m->er1_ring) { dma_free_coherent(d, 4096, m->er1_ring, m->er1_ring_iova); m->er1_ring = NULL; }
	if (m->ipcr_tx_ring) { dma_free_coherent(d, 4096, m->ipcr_tx_ring, m->ipcr_tx_iova); m->ipcr_tx_ring = NULL; }
	if (m->ipcr_rx_ring) { dma_free_coherent(d, 4096, m->ipcr_rx_ring, m->ipcr_rx_iova); m->ipcr_rx_ring = NULL; }
	if (m->tx_bufs) {
		dma_free_coherent(d, MHI_IPCR_TX_SLOTS * MHI_IPCR_BUF_SZ, m->tx_bufs, m->tx_bufs_iova);
		m->tx_bufs = NULL;
	}
	if (m->rx_bufs) {
		dma_free_coherent(d, MHI_IPCR_RX_SLOTS * MHI_IPCR_BUF_SZ, m->rx_bufs, m->rx_bufs_iova);
		m->rx_bufs = NULL;
	}
	if (m->fw_handle) {
		release_firmware(m->fw_handle);
		m->fw_handle = NULL;
	}
	m->prepared = false;
}

/* ---- Public MHI controller API -------------------------------------------------------------- */

struct mhi_controller *
linuxkpi_mhi_alloc_controller(void)
{
	struct lx_mhi_state *m = lx_os_alloc(sizeof(*m));
	return (m ? &m->pub : NULL);
}

void
linuxkpi_mhi_free_controller(struct mhi_controller *mhi_ctrl)
{
	if (mhi_ctrl == NULL)
		return;
	if (lx_mhi_active == lx_mhi_priv(mhi_ctrl))
		lx_mhi_active = NULL;
	lx_os_free(mhi_ctrl, sizeof(struct lx_mhi_state));
}

int
linuxkpi_mhi_register_controller(struct mhi_controller *mhi_ctrl,
    const struct mhi_controller_config *cfg)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);

	if (m == NULL || cfg == NULL || mhi_ctrl->regs == NULL)
		return (-EINVAL);
	m->cfg = cfg;
	m->dev.priv = m;
	mhi_ctrl->mhi_dev = &m->dev;
	m->registered = true;
	lx_mhi_active = m;
	return (0);
}

void
linuxkpi_mhi_unregister_controller(struct mhi_controller *mhi_ctrl)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);

	if (m == NULL)
		return;
	if (m->powered)
		mhi_power_down(mhi_ctrl, false);
	if (m->prepared)
		mhi_unprepare_after_power_down(mhi_ctrl);
	m->registered = false;
	if (lx_mhi_active == m)
		lx_mhi_active = NULL;
}

int
mhi_prepare_for_power_up(struct mhi_controller *mhi_ctrl)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);
	const uint8_t *fw_bytes;
	size_t fw_sz, seg_len;
	struct device *d;

	if (m == NULL || !m->registered)
		return (-EINVAL);
	if (m->prepared)
		return (0);
	d = mhi_ctrl->cntrl_dev;
	if (mhi_ctrl->fw_data != NULL && mhi_ctrl->fw_sz > 0) {
		fw_bytes = mhi_ctrl->fw_data;
		fw_sz = mhi_ctrl->fw_sz;
	} else if (mhi_ctrl->fw_image != NULL) {
		int rc = request_firmware(&m->fw_handle, mhi_ctrl->fw_image, d);
		if (rc != 0 || m->fw_handle == NULL || m->fw_handle->size == 0) {
			lx_tell("lx-mhi: missing firmware '%s' (%d)\n", mhi_ctrl->fw_image, rc);
			return (rc != 0 ? rc : -ENOENT);
		}
		fw_bytes = m->fw_handle->data;
		fw_sz = m->fw_handle->size;
	} else {
		return (-EINVAL);
	}

	seg_len = mhi_ctrl->seg_len ? mhi_ctrl->seg_len : (512u << 10);
	m->sbl_len = mhi_ctrl->sbl_size ? min(fw_sz, mhi_ctrl->sbl_size) : min(fw_sz, seg_len);
	m->sbl_va = dma_alloc_coherent(d, m->sbl_len, &m->sbl_iova, GFP_KERNEL);
	if (m->sbl_va == NULL)
		goto oom;
	memcpy(m->sbl_va, fw_bytes, m->sbl_len);

	if (mhi_ctrl->fbc_download) {
		m->n_segs = (uint32_t)((fw_sz + seg_len - 1) / seg_len);
		if (m->n_segs > MHI_MAX_SEGS) {
			lx_tell("lx-mhi: firmware too big (%u segs)\n", m->n_segs);
			lx_mhi_free_prepared(m);
			return (-EFBIG);
		}
		m->bhie_tab_bytes = roundup2(m->n_segs * sizeof(struct mhi_bhie_vec), 4096);
		m->bhie_tab_va = dma_alloc_coherent(d, m->bhie_tab_bytes, &m->bhie_tab_iova, GFP_KERNEL);
		if (m->bhie_tab_va == NULL)
			goto oom;
		for (uint32_t i = 0; i < m->n_segs; i++) {
			size_t off = (size_t)i * seg_len;
			size_t len = min(seg_len, fw_sz - off);
			m->seg_sz[i] = len;
			m->seg_va[i] = dma_alloc_coherent(d, len, &m->seg_iova[i], GFP_KERNEL);
			if (m->seg_va[i] == NULL)
				goto oom;
			memcpy(m->seg_va[i], fw_bytes + off, len);
			m->bhie_tab_va[i].addr = m->seg_iova[i];
			m->bhie_tab_va[i].size = len;
		}
	}

	m->ch_ctxt = dma_alloc_coherent(d, 8192, &m->ch_ctxt_iova, GFP_KERNEL);
	m->er_ctxt = dma_alloc_coherent(d, 4096, &m->er_ctxt_iova, GFP_KERNEL);
	m->cmd_ctxt = dma_alloc_coherent(d, 4096, &m->cmd_ctxt_iova, GFP_KERNEL);
	m->cmd_ring = dma_alloc_coherent(d, 4096, &m->cmd_ring_iova, GFP_KERNEL);
	m->er0_ring = dma_alloc_coherent(d, 4096, &m->er0_ring_iova, GFP_KERNEL);
	m->er1_ring = dma_alloc_coherent(d, 4096, &m->er1_ring_iova, GFP_KERNEL);
	m->ipcr_tx_ring = dma_alloc_coherent(d, 4096, &m->ipcr_tx_iova, GFP_KERNEL);
	m->ipcr_rx_ring = dma_alloc_coherent(d, 4096, &m->ipcr_rx_iova, GFP_KERNEL);
	m->tx_bufs = dma_alloc_coherent(d, MHI_IPCR_TX_SLOTS * MHI_IPCR_BUF_SZ, &m->tx_bufs_iova, GFP_KERNEL);
	m->rx_bufs = dma_alloc_coherent(d, MHI_IPCR_RX_SLOTS * MHI_IPCR_BUF_SZ, &m->rx_bufs_iova, GFP_KERNEL);
	if (!m->ch_ctxt || !m->er_ctxt || !m->cmd_ctxt || !m->cmd_ring || !m->er0_ring ||
	    !m->er1_ring || !m->ipcr_tx_ring || !m->ipcr_rx_ring || !m->tx_bufs || !m->rx_bufs)
		goto oom;

	__asm__ volatile("dsb sy" ::: "memory");
	m->prepared = true;
	lx_tell("lx-mhi: prepared fw=%zu B (%u BHIe segs), sbl_iova=%#llx er0=%#llx\n",
	    fw_sz, m->n_segs, (unsigned long long)m->sbl_iova, (unsigned long long)m->er0_ring_iova);
	return (0);

oom:
	lx_mhi_free_prepared(m);
	return (-ENOMEM);
}

int
mhi_sync_power_up(struct mhi_controller *mhi_ctrl)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);
	uint32_t st, ee, bhi_st = 0, bhie_st = 0, cfg_orig, cmd_done = 0;
	bool saw_m0 = false, saw_sbl = false, saw_amss = false;
	uint32_t max_ch;

	if (m == NULL || !m->prepared)
		return (-EINVAL);

	lx_mhi_clear_crash();
	m->bhi = mhi_rd(m, MHI_REG_BHI_OFF);
	if (m->bhi == 0 || m->bhi == 0xffffffffu)
		m->bhi = 0x100u;
	m->bhie = mhi_rd(m, MHI_REG_BHIE_OFF);
	if (m->bhie == 0 || m->bhie == 0xffffffffu)
		m->bhie = 0x224u;

	/* Clear stale BHIe state from prior runs and reset MHI if non-clean. */
	if (m->bhie >= 0x40u) {
		mhi_wr(m, m->bhie + 0x3cu, 0);
		mhi_wr(m, m->bhie + 0x44u, 0);
		mhi_wr(m, m->bhie + 0x70u, 0);
		mhi_wr(m, m->bhie + 0x78u, 0);
	}
	st = mhi_rd(m, MHI_REG_STATUS);
	ee = mhi_rd(m, m->bhi + BHI_EXECENV);
	lx_tell("lx-mhi: sync_power_up start status=%#x ee=%#x\n", st, ee);
	if ((st & MHI_STATUS_SYSERR) || ee != MHI_EE_PBL) {
		mhi_wr(m, MHI_REG_WAKE, 0);
		mhi_wr(m, MHI_REG_CTRL, MHI_CTRL_RESET);
		for (int i = 0; i < 500; i++) {
			if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
				return (-ECANCELED);
			if (!(mhi_rd(m, MHI_REG_CTRL) & MHI_CTRL_RESET))
				break;
			lx_pause_ms(1);
		}
	}

	/* PBL BHI download of SBL chunk. */
	mhi_wr(m, m->bhi + BHI_STATUS, 0);
	mhi_wr(m, m->bhi + BHI_INTVEC, 0);
	mhi_wr(m, m->bhi + BHI_IMGADDR_HI, (uint32_t)(m->sbl_iova >> 32));
	mhi_wr(m, m->bhi + BHI_IMGADDR_LO, (uint32_t)m->sbl_iova);
	mhi_wr(m, m->bhi + BHI_IMGSIZE, (uint32_t)m->sbl_len);
	__asm__ volatile("dsb sy" ::: "memory");
	mhi_wr(m, m->bhi + BHI_IMGTXDB, 0x5eedu);

	for (int ms = 0; ms < 3000; ms++) {
		if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
			return (-ECANCELED);
		bhi_st = mhi_rd(m, m->bhi + BHI_STATUS);
		if (bhi_st != 0xffffffffu && ((bhi_st >> 30) == 2u || (bhi_st >> 30) == 3u))
			break;
		lx_pause_ms(1);
	}
	if ((bhi_st >> 30) != 2u) {
		lx_tell("lx-mhi: BHI SBL load failed status=%#x err=%#x ee=%#x\n",
		    bhi_st, mhi_rd(m, m->bhi + BHI_ERRCODE), mhi_rd(m, m->bhi + BHI_EXECENV));
		return (-EIO);
	}
	lx_tell("lx-mhi: BHI SBL ok status=%#x\n", bhi_st);

	/* Wait for MHI READY after PBL handoff. */
	for (int ms = 0; ms < 3000; ms++) {
		if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
			return (-ECANCELED);
		st = mhi_rd(m, MHI_REG_STATUS);
		if (st != 0xffffffffu && ((st & MHI_STATUS_READY) || (st & MHI_STATUS_SYSERR)))
			break;
		lx_pause_ms(1);
	}
	if (!(st & MHI_STATUS_READY) || (st & MHI_STATUS_SYSERR)) {
		lx_tell("lx-mhi: MHI READY timeout status=%#x\n", st);
		return (-ETIMEDOUT);
	}
	lx_tell("lx-mhi: MHI READY status=%#x\n", st);

	m->chdb = mhi_rd(m, MHI_REG_CHDBOFF);
	m->erdb = mhi_rd(m, MHI_REG_ERDBOFF);
	cfg_orig = mhi_rd(m, MHI_REG_CFG);

	max_ch = m->cfg->max_channels ? (uint32_t)min(m->cfg->max_channels, 128) : 128u;
	bzero(m->ch_ctxt, 8192);
	bzero(m->er_ctxt, 4096);
	bzero(m->cmd_ctxt, 4096);
	bzero(m->er0_ring, 4096);
	bzero(m->er1_ring, 4096);
	bzero(m->cmd_ring, 4096);
	bzero(m->ipcr_tx_ring, 4096);
	bzero(m->ipcr_rx_ring, 4096);
	bzero(m->tx_in_use, sizeof(m->tx_in_use));
	m->er0_idx = 0;
	m->er1_idx = 0;
	m->cmd_idx = 0;
	m->tx_wp_idx = 0;
	m->rx_wp_idx = 0;

	for (uint32_t c = 0; c < max_ch; c++) {
		m->ch_ctxt[c].chcfg = (2u << 8);
		m->ch_ctxt[c].chtype = (c == MHI_CHAN_IPCR_TX) ? 1u : (c == MHI_CHAN_IPCR_RX) ? 2u : 0u;
		m->ch_ctxt[c].erindex = (c == MHI_CHAN_IPCR_TX || c == MHI_CHAN_IPCR_RX) ? 1u : 0u;
	}
	m->er_ctxt[0].intmod = 0u;
	m->er_ctxt[0].ertype = 1u; /* MHI_ER_TYPE_VALID */
	m->er_ctxt[0].msivec = (uint32_t)m->cfg->event_cfg[0].irq;
	m->er_ctxt[0].rbase = m->er0_ring_iova;
	m->er_ctxt[0].rlen = MHI_ER0_LEN * sizeof(struct mhi_tre);
	m->er_ctxt[0].rp = m->er_ctxt[0].rbase;
	m->er_ctxt[0].wp = m->er_ctxt[0].rbase + m->er_ctxt[0].rlen - sizeof(struct mhi_tre);

	m->er_ctxt[1].intmod = (1u << 16);
	m->er_ctxt[1].ertype = 1u;
	m->er_ctxt[1].msivec = (uint32_t)m->cfg->event_cfg[1].irq;
	m->er_ctxt[1].rbase = m->er1_ring_iova;
	m->er_ctxt[1].rlen = MHI_ER1_LEN * sizeof(struct mhi_tre);
	m->er_ctxt[1].rp = m->er_ctxt[1].rbase;
	m->er_ctxt[1].wp = m->er_ctxt[1].rbase + m->er_ctxt[1].rlen - sizeof(struct mhi_tre);

	m->cmd_ctxt[0].rbase = m->cmd_ring_iova;
	m->cmd_ctxt[0].rlen = MHI_CMD_LEN * sizeof(struct mhi_tre);
	m->cmd_ctxt[0].rp = m->cmd_ctxt[0].rbase;
	m->cmd_ctxt[0].wp = m->cmd_ctxt[0].rbase;
	__asm__ volatile("dsb sy" ::: "memory");

	mhi_wr(m, MHI_REG_CCABAP_HI, (uint32_t)(m->ch_ctxt_iova >> 32));
	mhi_wr(m, MHI_REG_CCABAP_LO, (uint32_t)m->ch_ctxt_iova);
	mhi_wr(m, MHI_REG_ECABAP_HI, (uint32_t)(m->er_ctxt_iova >> 32));
	mhi_wr(m, MHI_REG_ECABAP_LO, (uint32_t)m->er_ctxt_iova);
	mhi_wr(m, MHI_REG_CRCBAP_HI, (uint32_t)(m->cmd_ctxt_iova >> 32));
	mhi_wr(m, MHI_REG_CRCBAP_LO, (uint32_t)m->cmd_ctxt_iova);

	{
		uint64_t lo = mhi_ctrl->iova_start;
		uint64_t hi = mhi_ctrl->iova_stop ? mhi_ctrl->iova_stop : 0xffffffffull;
		mhi_wr(m, MHI_REG_CTRLBASE_HI, (uint32_t)(lo >> 32));
		mhi_wr(m, MHI_REG_CTRLBASE_LO, (uint32_t)lo);
		mhi_wr(m, MHI_REG_DATABASE_HI, (uint32_t)(lo >> 32));
		mhi_wr(m, MHI_REG_DATABASE_LO, (uint32_t)lo);
		mhi_wr(m, MHI_REG_CTRLLIMIT_HI, (uint32_t)(hi >> 32));
		mhi_wr(m, MHI_REG_CTRLLIMIT_LO, (uint32_t)hi);
		mhi_wr(m, MHI_REG_DATALIMIT_HI, (uint32_t)(hi >> 32));
		mhi_wr(m, MHI_REG_DATALIMIT_LO, (uint32_t)hi);
	}
	mhi_wr(m, MHI_REG_CFG, (cfg_orig & 0x0000ffffu) | (2u << 16));
	mhi_db(m, m->erdb, m->er_ctxt[0].wp);
	mhi_db(m, m->erdb + 8u, m->er_ctxt[1].wp);
	mhi_wr(m, MHI_REG_CTRL, MHI_CTRL_M0);

	/* Wait for SBL + M0. */
	ee = mhi_rd(m, m->bhi + BHI_EXECENV);
	for (int ms = 0; ms < 3000; ms++) {
		if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
			return (-ECANCELED);
		lx_mhi_drain_er0(m, &saw_m0, &saw_sbl, &saw_amss, NULL);
		ee = mhi_rd(m, m->bhi + BHI_EXECENV);
		st = mhi_rd(m, MHI_REG_STATUS);
		if ((st & MHI_STATUS_SYSERR) || ee == MHI_EE_RDDM)
			break;
		if (((st >> 8) & 0xffu) == 2u && saw_m0 && (saw_sbl || saw_amss) &&
		    (ee == MHI_EE_SBL || ee == MHI_EE_AMSS))
			break;
		lx_pause_ms(1);
	}
	lx_tell("lx-mhi: after M0 wait ee=%#x mhist=%#x saw_m0=%u sbl=%u\n",
	    ee, st, (unsigned)saw_m0, (unsigned)saw_sbl);
	if (ee == MHI_EE_SBL && mhi_ctrl->fbc_download) {
		uint32_t db_pre = mhi_rd(m, m->bhie + BHIE_TXVECDB);
		mhi_wr(m, m->bhie + BHIE_TXVECADDR_HI, (uint32_t)(m->bhie_tab_iova >> 32));
		mhi_wr(m, m->bhie + BHIE_TXVECADDR_LO, (uint32_t)m->bhie_tab_iova);
		mhi_wr(m, m->bhie + BHIE_TXVECSIZE, m->n_segs * (uint32_t)sizeof(struct mhi_bhie_vec));
		__asm__ volatile("dsb sy" ::: "memory");
		mhi_wr(m, m->bhie + BHIE_TXVECDB, (db_pre & ~0x3fffffffu) | 0x5eedu);

		for (int ms = 0; ms < 5000; ms++) {
			if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
				return (-ECANCELED);
			lx_mhi_drain_er0(m, &saw_m0, &saw_sbl, &saw_amss, NULL);
			bhie_st = mhi_rd(m, m->bhie + BHIE_TXVECSTATUS);
			ee = mhi_rd(m, m->bhi + BHI_EXECENV);
			st = mhi_rd(m, MHI_REG_STATUS);
			if (ee == MHI_EE_AMSS && bhie_st != 0xffffffffu && (bhie_st >> 30) == 2u)
				break;
			if (ee == MHI_EE_RDDM || (st & MHI_STATUS_SYSERR) ||
			    (bhie_st != 0xffffffffu && ((bhie_st >> 30) == 3u ||
			     (bhie_st == 0x0fffffffu && mhi_rd(m, m->bhi + BHI_ERRCODE) != 0u))))
				break;
			lx_pause_ms(1);
		}
	}
	if (ee != MHI_EE_AMSS || (st & MHI_STATUS_SYSERR)) {
		if ((st & MHI_STATUS_SYSERR) || ee == MHI_EE_RDDM)
			__atomic_store_n(&lx_mhi_syserr, 1, __ATOMIC_RELEASE);
		lx_tell("lx-mhi: failed reaching AMSS ee=%#x bhie=%#x mhist=%#x err=%#x dbg=[%#x %#x %#x]\n",
		    ee, bhie_st, st, mhi_rd(m, m->bhi + BHI_ERRCODE),
		    mhi_rd(m, m->bhi + BHI_ERRDBG1), mhi_rd(m, m->bhi + BHI_ERRDBG2),
		    mhi_rd(m, m->bhi + BHI_ERRDBG3));
		return (-EIO);
	}

	/* Start IPCR UL ch 20 & DL ch 21. */
	m->ch_ctxt[MHI_CHAN_IPCR_TX].chcfg = 1u | (2u << 8);
	m->ch_ctxt[MHI_CHAN_IPCR_TX].rbase = m->ipcr_tx_iova;
	m->ch_ctxt[MHI_CHAN_IPCR_TX].rlen = MHI_IPCR_RING_LEN * sizeof(struct mhi_tre);
	m->ch_ctxt[MHI_CHAN_IPCR_TX].rp = m->ch_ctxt[MHI_CHAN_IPCR_TX].rbase;
	m->ch_ctxt[MHI_CHAN_IPCR_TX].wp = m->ch_ctxt[MHI_CHAN_IPCR_TX].rbase;

	m->ch_ctxt[MHI_CHAN_IPCR_RX].chcfg = 1u | (2u << 8);
	m->ch_ctxt[MHI_CHAN_IPCR_RX].rbase = m->ipcr_rx_iova;
	m->ch_ctxt[MHI_CHAN_IPCR_RX].rlen = MHI_IPCR_RING_LEN * sizeof(struct mhi_tre);
	m->ch_ctxt[MHI_CHAN_IPCR_RX].rp = m->ch_ctxt[MHI_CHAN_IPCR_RX].rbase;
	for (uint32_t k = 0; k < MHI_IPCR_RX_SLOTS; k++) {
		m->ipcr_rx_ring[k].ptr = m->rx_bufs_iova + (dma_addr_t)k * MHI_IPCR_BUF_SZ;
		m->ipcr_rx_ring[k].dword[0] = MHI_IPCR_BUF_SZ;
		m->ipcr_rx_ring[k].dword[1] = (2u << 16) | (1u << 9);
	}
	m->rx_wp_idx = MHI_IPCR_RX_SLOTS;
	m->ch_ctxt[MHI_CHAN_IPCR_RX].wp = m->ipcr_rx_iova + MHI_IPCR_RX_SLOTS * sizeof(struct mhi_tre);

	m->cmd_ring[0].ptr = 0;
	m->cmd_ring[0].dword[0] = 0;
	m->cmd_ring[0].dword[1] = (MHI_CHAN_IPCR_TX << 24) | (18u << 16);
	m->cmd_ring[1].ptr = 0;
	m->cmd_ring[1].dword[0] = 0;
	m->cmd_ring[1].dword[1] = (MHI_CHAN_IPCR_RX << 24) | (18u << 16);
	m->cmd_idx = 2;
	m->cmd_ctxt[0].wp = m->cmd_ring_iova + 2u * sizeof(struct mhi_tre);
	__asm__ volatile("dsb sy" ::: "memory");
	mhi_db(m, MHI_REG_CRDB_LO, m->cmd_ctxt[0].wp);

	for (int ms = 0; ms < 1000 && cmd_done < 2u; ms++) {
		if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
			return (-ECANCELED);
		lx_mhi_drain_er0(m, NULL, NULL, NULL, &cmd_done);
		lx_pause_ms(1);
	}
	if (cmd_done < 2u) {
		lx_tell("lx-mhi: IPCR START_CHAN timeout cmd_done=%u\n", cmd_done);
		return (-ETIMEDOUT);
	}
	{
		const volatile uint32_t *rp20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX].rp;
		const volatile uint32_t *wp20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX].wp;
		const volatile uint32_t *c20 = (const volatile uint32_t *)&m->ch_ctxt[MHI_CHAN_IPCR_TX];
		lx_tell("lx-mhi: IPCR START_CHAN done ch20=%#llx/%#llx c20=%#x,%#x,%#x\n",
		    ((unsigned long long)rp20[1] << 32) | rp20[0],
		    ((unsigned long long)wp20[1] << 32) | wp20[0],
		    c20[0], c20[1], c20[2]);
	}

	m->powered = true;
	m->crash_dumped = false;
	m->running = true;
	m->worker_exited = false;

	if (mhi_ctrl->irq != NULL && mhi_ctrl->nr_irqs > 0) {
		int max_irq = min(mhi_ctrl->nr_irqs, 3);
		for (int i = 0; i < max_irq; i++)
			(void)request_irq(mhi_ctrl->irq[i], lx_mhi_irq_handler, mhi_ctrl->irq_flags, "mhi", m);
		m->irqs_requested = true;
	}
	if (lx_os_thread("mhi-events", lx_mhi_worker, m) != 0) {
		lx_tell("lx-mhi: failed to start event worker thread\n");
		m->running = false;
		m->powered = false;
		if (m->irqs_requested && mhi_ctrl->irq != NULL) {
			int max_irq = min(mhi_ctrl->nr_irqs, 3);
			for (int i = 0; i < max_irq; i++)
				free_irq(mhi_ctrl->irq[i], m);
			m->irqs_requested = false;
		}
		return (-ENOMEM);
	}

	mhi_db(m, m->chdb + 8u * MHI_CHAN_IPCR_RX, m->ch_ctxt[MHI_CHAN_IPCR_RX].wp);
	lx_os_qrtr_set_send(lx_mhi_ipcr_send);

	if (mhi_ctrl->status_cb != NULL)
		mhi_ctrl->status_cb(mhi_ctrl, MHI_CB_EE_MISSION_MODE);

	lx_tell("lx-mhi: AMSS up (ee=2), IPCR ch20/21 live, QRTR transport active\n");
	return (0);
}

int
mhi_async_power_up(struct mhi_controller *mhi_ctrl)
{
	return (mhi_sync_power_up(mhi_ctrl));
}

void
mhi_power_down(struct mhi_controller *mhi_ctrl, bool graceful)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);

	(void)graceful;
	if (m == NULL || !m->powered)
		return;
	lx_os_qrtr_set_send(NULL);
	lx_os_lock();
	m->running = false;
	lx_os_wakeup(&m->ev_wake);
	for (int w = 0; w < 200 && !m->worker_exited; w++)
		(void)lx_os_sleep(&m->worker_exited, 5000000ull);
	lx_os_unlock();

	if (m->irqs_requested && mhi_ctrl->irq != NULL) {
		int max_irq = min(mhi_ctrl->nr_irqs, 3);
		for (int i = 0; i < max_irq; i++)
			free_irq(mhi_ctrl->irq[i], m);
		m->irqs_requested = false;
	}
	/* 仅在固件崩溃早退分支中，在发出 MHI_CTRL_RESET 前补全崩溃现场转储。 */
	if (lx_mhi_crashed() && !m->crash_dumped) {
		for (int w = 0; w < 20; w++) {
			uint32_t ee = mhi_rd(m, m->bhi + BHI_EXECENV);
			uint32_t err = mhi_rd(m, m->bhi + BHI_ERRCODE);
			if (ee == 3u || (err != 0u && err != 0xcafecaceu))
				break;
			lx_pause_ms(5);
		}
		lx_mhi_dump_crash_state(m, "syserr-early");
	}
	mhi_wr(m, MHI_REG_CTRL, MHI_CTRL_RESET);
	m->powered = false;
}

void
mhi_power_down_keep_dev(struct mhi_controller *mhi_ctrl, bool graceful)
{
	mhi_power_down(mhi_ctrl, graceful);
}

void
mhi_unprepare_after_power_down(struct mhi_controller *mhi_ctrl)
{
	struct lx_mhi_state *m = lx_mhi_priv(mhi_ctrl);
	if (m != NULL && m->prepared)
		lx_mhi_free_prepared(m);
}

int
mhi_pm_suspend(struct mhi_controller *mhi_ctrl)
{
	(void)mhi_ctrl;
	return (0);
}

int
mhi_pm_resume(struct mhi_controller *mhi_ctrl)
{
	(void)mhi_ctrl;
	return (0);
}

int
mhi_pm_resume_force(struct mhi_controller *mhi_ctrl)
{
	(void)mhi_ctrl;
	return (0);
}

int
mhi_force_rddm_mode(struct mhi_controller *mhi_ctrl)
{
	(void)mhi_ctrl;
	return (0);
}

int
mhi_download_rddm_image(struct mhi_controller *mhi_ctrl, bool in_panic)
{
	(void)mhi_ctrl;
	(void)in_panic;
	return (0);
}

int
mhi_device_get_sync(struct mhi_device *mhi_dev)
{
	struct lx_mhi_state *m = mhi_dev ? mhi_dev->priv : NULL;
	return (m && m->powered ? 0 : -ENODEV);
}

void
mhi_device_put(struct mhi_device *mhi_dev)
{
	(void)mhi_dev;
}
