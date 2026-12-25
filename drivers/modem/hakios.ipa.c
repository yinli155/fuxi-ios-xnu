/*
 * The IPA's data path for this processor: GSI rings, the IPA's endpoints for the application
 * processor, and the immediate commands that give the IPA its tables.
 *
 * The IPA (Qualcomm's "IP accelerator", here IPA 4.11 with GSI 2.11) moves packets between the
 * modem and this processor. Each side has "endpoints" (pipes) in the IPA and "channels" in the
 * GSI (the DMA engine beside it): a channel is a ring of transfer elements (TREs: address, length,
 * flags; 16 bytes) that this processor fills and the hardware consumes, and an event ring the
 * hardware fills with one event per finished TRE. Writing a doorbell register tells the hardware
 * how far the ring is filled; the event ring's write pointer, read from a register, tells us how
 * far the hardware got. No interrupt is used: the interface's thread polls (hakios.cell.c).
 *
 * What this processor needs, as Linux's driver sets them up for IPA 4.11 (drivers/net/ipa,
 * ipa_data-v4.11.c, gsi.c, ipa_endpoint.c, ipa_cmd.c, ipa_table.c; the register layout from
 * reg/gsi_reg-v4.11.c and reg/ipa_reg-v4.11.c):
 *   - the command endpoint (7, channel 5): immediate commands to the IPA itself, which is how it
 *     is told where its filter and route tables and its header table are;
 *   - the "LAN" receive endpoint (9, channel 14): the IPA's default route (what matches no rule)
 *     and its exceptions end here; it is looked at and dropped;
 *   - the modem transmit endpoint (2, channel 2): IP packets to the modem, each behind a QMAP
 *     header (4 bytes: pad length, mux id, packet length, big-endian);
 *   - the modem receive endpoint (16, channel 7): IP packets from the modem, QMAP-framed, several
 *     per buffer (the IPA aggregates them until 12 KB or 500 us).
 * No checksum offload, no status packets: the network stack computes its checksums itself and
 * the modem is told QMAP without checksum (hakios.mpss.c, WDA Set Data Format).
 *
 * All of this is done before the modem starts (Linux does the same): the tables the commands
 * write hold pointers to one "zero rule", and the modem then writes its own rules into its part
 * of them. The IPA reaches this memory through the SMMU context the modem driver gave it, which
 * shows DDR as it is (physical addresses). The memory is cached for us, so every buffer is
 * written back and dropped from the cache (dc civac) before the hardware looks at it and before
 * we look at what the hardware wrote.
 *
 * modem_ipa_data_off=1: none of this. modem_ipa_data_trace=1: a line per packet.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <sys/hakios.ipa.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern vm_offset_t pe_arm_get_soc_base_phys(void);

static LCK_GRP_DECLARE(ipa_lock_group, "hakios-ipa");
static LCK_MTX_DECLARE(ipa_lock, &ipa_lock_group);

/* ---- the registers ---------------------------------------------------------------------------- */

/*
 * Where the IPA and the GSI are. Supports both SM7325 (IPA v4.11 / GSI v2.11) and
 * SM8550 fuxi (IPA v5.0 / GSI v5.0, detected via pe_arm_get_soc_base_phys() == 0x17000000ul).
 */
#define IPA_REGS_PHYS_DEFAULT   0x01e40000ull
#define GSI_PHYS_DEFAULT        0x01e04000ull
#define IPA_REGS_SIZE_V4        0x1000
#define IPA_REGS_SIZE_V5        0x3000          /* ep=23 在 0x1000 + 23*0x80 = 0x1b80 */
#define GSI_FROM                0xc000
#define GSI_SIZE_V4             0x7000
#define GSI_SIZE_V5             0x1a000         /* v5.0: 0xc000..0x25400 */

static bool ipa_v5;
static uint64_t ipa_regs_phys = IPA_REGS_PHYS_DEFAULT, gsi_phys = GSI_PHYS_DEFAULT;
static vm_offset_t ipa_regs, gsi_regs;         /* gsi_regs maps gsi_phys + GSI_FROM */

static inline uint32_t
ipa_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(ipa_regs + offset);
}

static inline void
ipa_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(ipa_regs + offset) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint32_t
gsi_rd(uint32_t offset)
{
	return *(volatile uint32_t *)(gsi_regs + (offset - GSI_FROM));
}

static inline void
gsi_wr(uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(gsi_regs + (offset - GSI_FROM)) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* The GSI's registers for EE 0 (auto-dispatched between v4.11 and SM8550 v5.0) */
#define CH_CNTXT(c, n)          ((ipa_v5 ? 0x14000u : 0xf000u) + 0x80u * (c) + 4u * (n))
#define CH_QOS(c)               ((ipa_v5 ? 0x14048u : 0xf05cu) + 0x80u * (c))
#define CH_SCRATCH(c, n)        ((ipa_v5 ? 0x1404cu : 0xf060u) + 0x80u * (c) + 4u * (n))
#define EV_CNTXT(e, n)          ((ipa_v5 ? 0x1c000u : 0x10000u) + 0x80u * (e) + 4u * (n))
#define CH_DOORBELL(c)          ((ipa_v5 ? 0x24000u : 0x11000u) + 8u * (c))
#define EV_DOORBELL(e)          ((ipa_v5 ? 0x24800u : 0x11100u) + 8u * (e))
#define GSI_STATUS              (ipa_v5 ? 0x25000u : 0x12000u)
#define CH_CMD                  (ipa_v5 ? 0x25008u : 0x12008u)
#define EV_CH_CMD               (ipa_v5 ? 0x25010u : 0x12010u)
#define CNTXT_TYPE_IRQ          (ipa_v5 ? 0x25080u : 0x12080u)
#define CNTXT_TYPE_IRQ_MSK      (ipa_v5 ? 0x25088u : 0x12088u)
#define CNTXT_SRC_CH_IRQ        (ipa_v5 ? 0x25090u : 0x12090u)
#define CNTXT_SRC_CH_IRQ_MSK    (ipa_v5 ? 0x25094u : 0x12098u)
#define CNTXT_SRC_CH_IRQ_CLR    (ipa_v5 ? 0x25098u : 0x120a0u)
#define CNTXT_SRC_EV_CH_IRQ     (ipa_v5 ? 0x2509cu : 0x12094u)
#define CNTXT_SRC_EV_CH_IRQ_MSK (ipa_v5 ? 0x250a0u : 0x1209cu)
#define CNTXT_SRC_EV_CH_IRQ_CLR (ipa_v5 ? 0x250a4u : 0x120a4u)
#define CNTXT_SRC_IEOB_IRQ      (ipa_v5 ? 0x250a8u : 0x120b0u)
#define CNTXT_SRC_IEOB_IRQ_MSK  (ipa_v5 ? 0x250acu : 0x120b8u)
#define CNTXT_SRC_IEOB_IRQ_CLR  (ipa_v5 ? 0x250b0u : 0x120c0u)
#define CNTXT_GLOB_IRQ_STTS     (ipa_v5 ? 0x25200u : 0x12100u)
#define CNTXT_GLOB_IRQ_EN       (ipa_v5 ? 0x25204u : 0x12108u)
#define CNTXT_GLOB_IRQ_CLR      (ipa_v5 ? 0x25208u : 0x12110u)
#define CNTXT_GSI_IRQ_STTS      (ipa_v5 ? 0x2520cu : 0x12118u)
#define CNTXT_GSI_IRQ_EN        (ipa_v5 ? 0x25210u : 0x12120u)
#define CNTXT_GSI_IRQ_CLR       (ipa_v5 ? 0x25214u : 0x12128u)
#define CNTXT_INTSET            (ipa_v5 ? 0x25220u : 0x12180u)
#define ERROR_LOG               (ipa_v5 ? 0x25240u : 0x12200u)
#define ERROR_LOG_CLR           (ipa_v5 ? 0x25244u : 0x12210u)
#define INTER_EE_SRC_CH_IRQ_MSK (ipa_v5 ? 0xc01cu : 0xc020u)
#define INTER_EE_SRC_EV_CH_IRQ_MSK (ipa_v5 ? 0xc028u : 0xc024u)

#define GSI_CH_ALLOCATE         0x0     /* channel commands (CH_CMD bits 31:24; the channel in 7:0) */
#define GSI_CH_START            0x1
#define GSI_CH_STOP             0x2
#define GSI_CH_RESET            0x9
#define GSI_CH_DE_ALLOC         0xa
#define GSI_EVT_ALLOCATE        0x0     /* event ring commands (EV_CH_CMD, the same layout) */
#define GSI_EVT_RESET           0x9
#define GSI_EVT_DE_ALLOC        0xa
#define CH_STATE_NOT_ALLOCATED  0       /* CH_CNTXT 0 bits 23:20 */
#define CH_STATE_ALLOCATED      1
#define CH_STATE_STARTED        2
#define CH_STATE_STOPPED        3
#define CH_STATE_STOP_IN_PROC   4
#define CH_STATE_ERROR          15
#define EV_STATE_NOT_ALLOCATED  0       /* EV_CNTXT 0 bits 23:20 */
#define EV_STATE_ALLOCATED      1
#define GSI_CHANNEL_TYPE_GPI    2
#define ELEMENT_SIZE            16

/* The IPA's endpoint registers (v4.11: base 0x800 stride 0x70; v5.5: base 0x1000 stride 0x80) */
#define IPA_EP_REG(ep, off)     ((ipa_v5 ? 0x1000u : 0x800u) + (ipa_v5 ? 0x80u : 0x70u) * (ep) + (off))
#define ENDP_INIT_CFG(ep)       IPA_EP_REG((ep), 0x08u)
#define ENDP_INIT_NAT(ep)       IPA_EP_REG((ep), 0x0cu)
#define ENDP_INIT_HDR(ep)       IPA_EP_REG((ep), 0x10u)
#define ENDP_INIT_HDR_EXT(ep)   IPA_EP_REG((ep), 0x14u)
#define ENDP_INIT_HDR_METADATA_MASK(ep) IPA_EP_REG((ep), 0x18u)
#define ENDP_INIT_MODE(ep)      IPA_EP_REG((ep), 0x20u)
#define ENDP_INIT_AGGR(ep)      IPA_EP_REG((ep), 0x24u)
#define ENDP_INIT_HOL_BLOCK_EN(ep) IPA_EP_REG((ep), 0x2cu)
#define ENDP_INIT_DEAGGR(ep)    IPA_EP_REG((ep), 0x34u)
#define ENDP_INIT_RSRC_GRP(ep)  IPA_EP_REG((ep), 0x38u)
#define ENDP_INIT_SEQ(ep)       IPA_EP_REG((ep), 0x3cu)
#define ENDP_STATUS(ep)         IPA_EP_REG((ep), 0x40u)
#define IPA_SHARED_MEM_SIZE     (ipa_v5 ? 0x05cu : 0x054u)
#define IPA_FILT_ROUT_HASH_FLUSH (ipa_v5 ? 0x404u : 0x14cu)

/* ---- memory the hardware reads and writes ------------------------------------------------------ */

struct dma {
	vm_offset_t     virt;
	uint64_t        phys;
};

/* One page (16 KB), zeroed, written out of the cache; false if there is none. */
static bool
dma_page(struct dma *d)
{
	vm_offset_t virt = 0;

	if (kmem_alloc(kernel_map, &virt, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	d->virt = virt;
	d->phys = kvtophys(virt);
	FlushPoC_DcacheRegion(virt, PAGE_SIZE);
	return true;
}

/* Written back and dropped from the cache: before the hardware reads it, and before we read what the hardware wrote. */
static inline void
dma_sync(vm_offset_t virt, size_t size)
{
	vm_offset_t from = virt & ~63ul;

	FlushPoC_DcacheRegion(from, ((virt + size + 63) & ~63ul) - from);
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* ---- the channels ------------------------------------------------------------------------------ */

struct tre {
	uint64_t        addr;
	uint16_t        len_opcode;     /* bytes to transfer, or the immediate command's opcode */
	uint16_t        reserved;
	uint32_t        flags;          /* TRE_* */
};
#define TRE_CHAIN               (1u << 0)
#define TRE_IEOT                (1u << 9)       /* an event when done */
#define TRE_BEI                 (1u << 10)      /* ... but no interrupt for it */
#define TRE_TYPE_XFER           (2u << 16)
#define TRE_TYPE_COMMAND        (3u << 16)

struct event {
	uint64_t        xfer;           /* the address of the TRE that finished */
	uint16_t        len;            /* bytes moved (what a receive buffer got) */
	uint8_t         reserved1;
	uint8_t         code;
	uint16_t        reserved2;
	uint8_t         type;
	uint8_t         chid;
};

struct channel {
	const char *    name;
	uint8_t         id, ring_id, endpoint;  /* the channel, its event ring, the IPA's endpoint */
	bool            to_ipa, command, qmap, aggregate, close_eof;
	uint32_t        slots;          /* TREs in the ring, and buffers (a power of two; they fit one page: at most 1024) */
	uint32_t        tlv;            /* the endpoint's TLV FIFO: how many TREs may be outstanding (ipa_data-v4.11.c tlv_count) */
	uint32_t        buffer_size;    /* bytes per slot (a divisor or a multiple of the page size) */
	struct dma      tre_ring, event_ring;
	struct dma *    pages;          /* the buffers, slot by slot */
	uint32_t        page_count;
	uint32_t        next;           /* the next TRE to fill (counts up; the slot is next % slots) */
	uint32_t        done;           /* the next TRE whose completion is awaited (transmit) */
	uint32_t        events;         /* the next event to read (counts up) */
	bool            started;
	bool            dma_pinned;
	enum hakios_ipa_stop_state stop_state;
	uint64_t        packets, bytes, dropped, errors;
};

/*
 * The four: numbers from Linux's ipa_data-v4.11.c (channel, endpoint, TLV counts, which has
 * QMAP and aggregation). Rings here are smaller than Linux's; the buffers are a page for a receive
 * slot (the IPA aggregates into it) and 2 KB for a transmit slot (one packet and its header).
 */
static struct channel command = { "command", 5, 0, 7, true, true, false, false, false, 16, 20, 64 };
#define RECEIVE_BUFFER          16384           /* a page: the IPA aggregates into it */
static struct channel lan_rx = { "lan-rx", 14, 1, 9, false, false, false, true, false, 16, 9, RECEIVE_BUFFER };
static struct channel modem_tx = { "modem-tx", 2, 2, 2, true, false, true, false, false, 64, 16, 2048 };
static struct channel modem_rx = { "modem-rx", 7, 3, 16, false, false, true, true, true, 64, 9, RECEIVE_BUFFER };
static struct channel *channels[] = { &command, &lan_rx, &modem_tx, &modem_rx };
#define AGGR_LIMIT_KB           12              /* the IPA closes a receive buffer once this much is in it (a page holds another 4 KB packet) */
#define AGGR_TIME_TICKS         5               /* ... or after 5 ticks of the first pulse generator: 500 us (TIMERS_PULSE_GRAN_CFG gran 0 = 100 us) */

static bool ready, trace;
static volatile bool ipa_stopping;
static uint32_t mem_offset;                     /* the local memory's offset within the IPA's shared memory */
static struct dma table, zero;                  /* the tables' page (below) and a page of zeros */

static inline vm_offset_t
slot_virt(const struct channel *ch, uint32_t slot)
{
	uint64_t at = (uint64_t)slot * ch->buffer_size;

	return ch->pages[at / PAGE_SIZE].virt + at % PAGE_SIZE;
}

static inline uint64_t
slot_phys(const struct channel *ch, uint32_t slot)
{
	uint64_t at = (uint64_t)slot * ch->buffer_size;

	return ch->pages[at / PAGE_SIZE].phys + at % PAGE_SIZE;
}

static inline struct tre *
tre_at(const struct channel *ch, uint32_t index)
{
	return (struct tre *)(ch->tre_ring.virt + (index % ch->slots) * ELEMENT_SIZE);
}

static bool
channel_memory(struct channel *ch)
{
	uint64_t bytes = (uint64_t)ch->slots * ch->buffer_size;

	ch->page_count = (uint32_t)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
	ch->pages = kalloc_type(struct dma, ch->page_count, Z_WAITOK | Z_ZERO);
	if (ch->pages == NULL || !dma_page(&ch->tre_ring) || !dma_page(&ch->event_ring)) {
		return false;
	}
	for (uint32_t p = 0; p < ch->page_count; p++) {
		if (!dma_page(&ch->pages[p])) {
			return false;
		}
	}
	return true;
}

static void
gsi_error(const char *what)
{
	uint32_t log = gsi_rd(ERROR_LOG);

	printf("ipa: %s: GSI status %#x, error log %#x (code %u, type %u, EE %u, index %u, args %#x), global %#x, general %#x\n", what,
	    gsi_rd(GSI_STATUS), log, (log >> 12) & 0xf, (log >> 24) & 0xf, log >> 28, (log >> 19) & 0x1f, log & 0xfff,
	    gsi_rd(CNTXT_GLOB_IRQ_STTS), gsi_rd(CNTXT_GSI_IRQ_STTS));
	if (log != 0) {
		gsi_wr(ERROR_LOG, 0);
		gsi_wr(ERROR_LOG_CLR, ~0u);
	}
}

static inline uint32_t
channel_state(const struct channel *ch)
{
	return (gsi_rd(CH_CNTXT(ch->id, 0)) >> 20) & 0xf;
}

static inline uint32_t
event_ring_state(const struct channel *ch)
{
	return (gsi_rd(EV_CNTXT(ch->ring_id, 0)) >> 20) & 0xf;
}

/* A command to the GSI about a channel or an event ring; true once the state is `wanted` (within 50 ms). */
static bool
gsi_command(struct channel *ch, bool event, uint32_t opcode, uint32_t wanted)
{
	uint32_t state = 0, number = event ? ch->ring_id : ch->id;

	gsi_wr(event ? EV_CH_CMD : CH_CMD, number | opcode << 24);
	for (unsigned us = 0; us < 50000; us += 100) {
		state = event ? event_ring_state(ch) : channel_state(ch);
		if (state == wanted) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	/* (the completion is also flagged as an interrupt source, masked: cleared) */
	gsi_wr(event ? CNTXT_SRC_EV_CH_IRQ_CLR : CNTXT_SRC_CH_IRQ_CLR, 1u << number);
	if (state != wanted) {
		printf("ipa: %s: command %#x on %s %u leaves it in state %u, not %u\n", ch->name, opcode, event ? "event ring" : "channel", number,
		    state, wanted);
		gsi_error(ch->name);
		return false;
	}
	return true;
}

/* As Linux's gsi_irq_setup(): interrupts, not MSIs; every source masked (nothing is handled here: the rings are polled). */
static void
gsi_interrupts_off(void)
{
	gsi_wr(CNTXT_INTSET, 1);
	gsi_wr(CNTXT_TYPE_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_SRC_EV_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_GLOB_IRQ_EN, 0);
	gsi_wr(CNTXT_SRC_IEOB_IRQ_MSK, 0);
	gsi_wr(INTER_EE_SRC_CH_IRQ_MSK, 0);
	gsi_wr(INTER_EE_SRC_EV_CH_IRQ_MSK, 0);
	gsi_wr(CNTXT_GSI_IRQ_EN, 0);
}

/* As Linux's gsi_evt_ring_program() and gsi_channel_program(), for the GPI protocol. */
static bool
channel_setup(struct channel *ch)
{
	uint32_t e = ch->ring_id, c = ch->id, value;

	if (!gsi_command(ch, true, GSI_EVT_ALLOCATE, EV_STATE_ALLOCATED)) {
		return false;
	}
	if (ipa_v5) {
		gsi_wr(EV_CNTXT(e, 0), GSI_CHANNEL_TYPE_GPI | 1u << 7 /* EV_INTYPE: interrupt, not MSI */ | ELEMENT_SIZE << 24);
	} else {
		gsi_wr(EV_CNTXT(e, 0), GSI_CHANNEL_TYPE_GPI | 1u << 16 /* INTYPE: interrupt, not MSI */ | ELEMENT_SIZE << 24);
	}
	gsi_wr(EV_CNTXT(e, 1), ch->slots * ELEMENT_SIZE);
	gsi_wr(EV_CNTXT(e, 2), (uint32_t)ch->event_ring.phys);
	gsi_wr(EV_CNTXT(e, 3), (uint32_t)(ch->event_ring.phys >> 32));
	gsi_wr(EV_CNTXT(e, 8), 32 /* moderation: 1 ms at 32 kHz */ | 1u << 16 /* MODC */);
	for (unsigned n = 9; n <= 13; n++) {
		gsi_wr(EV_CNTXT(e, n), 0);              /* no MSI, no read pointer updates */
	}
	/* "the last processed event": the ring's last entry, as nothing has been processed */
	{
		uint64_t ev_db = ch->event_ring.phys + (uint64_t)(ch->slots - 1) * ELEMENT_SIZE;
		gsi_wr(EV_DOORBELL(e) + 4, (uint32_t)(ev_db >> 32));
		gsi_wr(EV_DOORBELL(e), (uint32_t)ev_db);
	}

	if (!gsi_command(ch, false, GSI_CH_ALLOCATE, CH_STATE_ALLOCATED)) {
		return false;
	}
	if (ipa_v5) {
		/* GSI v5.0: CHTYPE_DIR 在 bit 7，ERINDEX 移到 CH_CNTXT_1[31:24] */
		gsi_wr(CH_CNTXT(c, 0), GSI_CHANNEL_TYPE_GPI | (ch->to_ipa ? 1u << 7 : 0) | ELEMENT_SIZE << 24);
		gsi_wr(CH_CNTXT(c, 1), (ch->slots * ELEMENT_SIZE) | (e << 24));
	} else {
		gsi_wr(CH_CNTXT(c, 0), GSI_CHANNEL_TYPE_GPI | (ch->to_ipa ? 1u << 3 : 0) | e << 14 | ELEMENT_SIZE << 24);
		gsi_wr(CH_CNTXT(c, 1), ch->slots * ELEMENT_SIZE);
	}
	gsi_wr(CH_CNTXT(c, 2), (uint32_t)ch->tre_ring.phys);
	gsi_wr(CH_CNTXT(c, 3), (uint32_t)(ch->tre_ring.phys >> 32));
	/* QOS: the command channel gets the lowest round-robin weight and no escape buffer; the doorbell counts bytes */
	value = (ch->command ? 0xf : 0) | (ch->command ? 0 : 1u << 10 /* PREFETCH_MODE: escape buffer only */) | 1u << 24;
	gsi_wr(CH_QOS(c), value);
	/* the GPI scratch: the most outstanding TREs (in bytes), the threshold 2 TREs */
	gsi_wr(CH_SCRATCH(c, 0), (ch->tlv * ELEMENT_SIZE) << 16);
	gsi_wr(CH_SCRATCH(c, 1), (2 * ELEMENT_SIZE) << 16);
	gsi_wr(CH_SCRATCH(c, 2), 0);
	gsi_wr(CH_SCRATCH(c, 3), gsi_rd(CH_SCRATCH(c, 3)) & 0xffff);
	return true;
}

/* As Linux's ipa_endpoint_program() for IPA 4.11, with no checksum offload and no status. */
static void
endpoint_program(const struct channel *ch)
{
	uint32_t ep = ch->endpoint, value;

	ipa_wr(ENDP_INIT_CFG(ep), 0);                   /* no fragment or checksum offload */
	ipa_wr(ENDP_INIT_NAT(ep), 0);                   /* NAT bypassed */
	value = 0;
	if (ch->qmap) {
		value = 4 /* HDR_LEN */ | 1u << 6 /* HDR_OFST_METADATA_VALID, at 0 */;
		if (!ch->to_ipa) {
			/* where the IPA writes the mux id (byte 1) and the packet's length (bytes 2-3) of the header it makes */
			value |= 1u << 7 /* HDR_OFST_METADATA */ | 1u << 19 /* HDR_OFST_PKT_SIZE_VALID */ | 2u << 20 /* HDR_OFST_PKT_SIZE */;
		}
	}
	ipa_wr(ENDP_INIT_HDR(ep), value);
	value = 0;
	if (ch->qmap) {
		value = 1 /* HDR_ENDIANNESS: big */;
		if (!ch->to_ipa) {
			value |= 1u << 1 /* HDR_TOTAL_LEN_OR_PAD_VALID (pad) */ | 1u << 3 /* HDR_PAYLOAD_LEN_INC_PADDING */;
		}
	}
	ipa_wr(ENDP_INIT_HDR_EXT(ep), value);
	if (!ch->to_ipa) {
		ipa_wr(ENDP_INIT_HDR_METADATA_MASK(ep), ch->qmap ? 0xff000000 : 0);   /* the metadata's low byte, big-endian */
	} else {
		/* the command endpoint moves its data to the LAN receive endpoint (DMA mode); the rest is basic */
		ipa_wr(ENDP_INIT_MODE(ep), ch->command ? 3 | (uint32_t)lan_rx.endpoint << 4 : 0);
	}
	if (!ch->to_ipa && ch->aggregate) {
		value = 1 /* AGGR_EN: aggregate */ | 4u << 2 /* AGGR_TYPE: generic */ | AGGR_LIMIT_KB << 5 | AGGR_TIME_TICKS << 12 |
		    (ch->close_eof ? 1u << 23 /* SW_EOF_ACTIVE */ : 0);
	} else if (ch->to_ipa && ch->qmap) {
		value = 2 /* AGGR_EN: deaggregate */ | 6u << 2 /* AGGR_TYPE: QCMAP */;
	} else {
		value = 0;
	}
	ipa_wr(ENDP_INIT_AGGR(ep), value);
	if (!ch->to_ipa) {
		ipa_wr(ENDP_INIT_HOL_BLOCK_EN(ep), 0);  /* no head-of-line blocking drops */
	} else {
		ipa_wr(ENDP_INIT_DEAGGR(ep), 0);
	}
	/* IPA v5.0: AP_MODEM_RX 属于 DST_DL (group 1)，其余 AP 端点均为 UL (group 0) */
	ipa_wr(ENDP_INIT_RSRC_GRP(ep), (ipa_v5 && ch == &modem_rx) ? 1u : 0u);
	if (ch->to_ipa) {
		ipa_wr(ENDP_INIT_SEQ(ep), ch->command ? 0 /* DMA */ : 4 /* 2_PASS_SKIP_LAST_UC */);
	}
	ipa_wr(ENDP_STATUS(ep), 0);                     /* no status packets */
}

/* The TRE at `index` of the channel's ring, filled and written out; the doorbell is rung separately. */
static void
tre_fill(struct channel *ch, uint32_t index, uint64_t addr, uint16_t len_opcode, uint32_t flags)
{
	struct tre *t = tre_at(ch, index);

	t->addr = addr;
	t->len_opcode = len_opcode;
	t->reserved = 0;
	t->flags = flags;
	dma_sync((vm_offset_t)t, sizeof(*t));
}

static inline void
channel_doorbell(struct channel *ch)
{
	uint64_t db = ch->tre_ring.phys + (uint64_t)(ch->next % ch->slots) * ELEMENT_SIZE;

	gsi_wr(CH_DOORBELL(ch->id) + 4, (uint32_t)(db >> 32));
	gsi_wr(CH_DOORBELL(ch->id), (uint32_t)db);
}

/*
 * The events the hardware has written since last time, each to `each`. The event ring's write
 * pointer is in its context register 4; the doorbell afterwards tells the hardware the last event
 * read, which makes room.
 */
static unsigned
channel_events(struct channel *ch, void (*each)(struct channel *, const struct event *, void *), void *context)
{
	uint32_t wp = gsi_rd(EV_CNTXT(ch->ring_id, 4)), base = (uint32_t)ch->event_ring.phys, index;
	unsigned n = 0;

	if (wp < base || wp >= base + ch->slots * ELEMENT_SIZE) {
		if (ch->errors++ == 0) {
			printf("ipa: %s: the event ring's write pointer %#x is outside the ring at %#x\n", ch->name, wp, base);
		}
		return 0;
	}
	index = (wp - base) / ELEMENT_SIZE;
	while (ch->events % ch->slots != index) {
		struct event *e = (struct event *)(ch->event_ring.virt + (ch->events % ch->slots) * ELEMENT_SIZE);

		dma_sync((vm_offset_t)e, sizeof(*e));
		each(ch, e, context);
		ch->events++;
		n++;
	}
	if (n != 0) {
		uint64_t ev_db = ch->event_ring.phys + (uint64_t)((ch->events - 1) % ch->slots) * ELEMENT_SIZE;
		gsi_wr(EV_DOORBELL(ch->ring_id) + 4, (uint32_t)(ev_db >> 32));
		gsi_wr(EV_DOORBELL(ch->ring_id), (uint32_t)ev_db);
	}
	return n;
}

/* ---- immediate commands ------------------------------------------------------------------------- */

#define IPA_CMD_IP_V4_FILTER_INIT 0x3
#define IPA_CMD_IP_V6_FILTER_INIT 0x4
#define IPA_CMD_IP_V4_ROUTING_INIT 0x7
#define IPA_CMD_IP_V6_ROUTING_INIT 0x8
#define IPA_CMD_HDR_INIT_LOCAL  0x9
#define IPA_CMD_DMA_SHARED_MEM  0x13

struct command_done {
	uint64_t        tre;
	bool            done;
	uint8_t         code;
};

static void
command_event(__unused struct channel *ch, const struct event *e, void *context)
{
	struct command_done *waiting = context;

	if (e->xfer == waiting->tre) {
		waiting->done = true;
		waiting->code = e->code;
	}
	command.done++;
}

/* One immediate command, waited for (up to 200 ms). The payload is copied into the slot's buffer. */
static bool
ipa_command(const char *what, uint8_t opcode, const void *payload, size_t size)
{
	uint32_t slot = command.next % command.slots;
	struct command_done waiting = { .tre = command.tre_ring.phys + slot * ELEMENT_SIZE };

	if (size > command.buffer_size || command.next - command.done >= command.slots - 1) {
		return false;
	}
	memcpy((void *)slot_virt(&command, slot), payload, size);
	dma_sync(slot_virt(&command, slot), size);
	tre_fill(&command, command.next, slot_phys(&command, slot), opcode, TRE_TYPE_COMMAND | TRE_IEOT);
	command.next++;
	channel_doorbell(&command);
	for (unsigned us = 0; us < 200000 && !waiting.done; us += 200) {
		channel_events(&command, command_event, &waiting);
		if (!waiting.done) {
			delay_for_interval(200, NSEC_PER_USEC);
		}
	}
	if (!waiting.done) {
		printf("ipa: the command %s (opcode %#x) is not answered in 200 ms; channel state %u\n", what, opcode, channel_state(&command));
		gsi_error(what);
		return false;
	}
	if (trace) {
		printf("ipa: the command %s (opcode %#x) done, code %u\n", what, opcode, waiting.code);
	}
	return true;
}

/*
 * The tables, as Linux's ipa_table_init() lays them out in one buffer: a "zero rule" (8 bytes of
 * zero, which every table entry points at until somebody installs a rule), then the filter
 * table's bitmap of the endpoints that filter (bit n+1 for endpoint n: 2, 5 and 8 -- our modem
 * transmit endpoint and two of the modem's), then as many entries as the longest table (15: the
 * route tables' size, 0x78 bytes), each the zero rule's address. The filter table is the bitmap
 * and 3 entries from offset 8; a route table the 15 entries from offset 16.
 *
 * The IPA's local memory, in the layout the modem driver zeroed (Android's ipa_4_11_mem_part,
 * the same offsets as Linux's ipa_mem_local_data for these): IPv4 filter hashed 0x288, not
 * hashed 0x308, IPv6 0x388/0x408; IPv4 route 0x488/0x508, IPv6 0x588/0x608; the modem's and our
 * headers 0x688, 0x440 bytes in all.
 */
#define FILTERED_ENDPOINTS_V4   ((1ull << 2) | (1ull << 5) | (1ull << 8))
#define FILTERED_ENDPOINTS_V5   ((1ull << 2) | (1ull << 12) | (1ull << 15))
#define FILTER_ENTRIES          4               /* the bitmap and one per filtering endpoint */
#define ROUTE_ENTRIES_V4        15
#define ROUTE_ENTRIES_V5        19

static bool
table_init(const char *what, uint8_t opcode, bool filter, uint32_t hashed_offset, uint32_t offset)
{
	struct {
		uint64_t hash_rules_addr, flags, nhash_rules_addr;
	} payload;
	uint32_t entries = filter ? FILTER_ENTRIES : (ipa_v5 ? ROUTE_ENTRIES_V5 : ROUTE_ENTRIES_V4);
	uint32_t size = entries * 8;
	uint64_t source = table.phys + (filter ? 8 : 16);

	payload.hash_rules_addr = source;
	payload.nhash_rules_addr = source;
	payload.flags = (uint64_t)size | (uint64_t)(mem_offset + hashed_offset) << 12 | (uint64_t)size << 28 |
	    (uint64_t)(mem_offset + offset) << 40;
	return ipa_command(what, opcode, &payload, sizeof(payload));
}

static bool
tables_setup(void)
{
	uint64_t *t = (uint64_t *)table.virt;
	uint32_t route_entries = ipa_v5 ? ROUTE_ENTRIES_V5 : ROUTE_ENTRIES_V4;
	struct {
		uint64_t hdr_table_addr;
		uint32_t flags, reserved;
	} headers;

	t[0] = 0;                                       /* the zero rule */
	/* IPA v5.0/v5.5 移除了 bit 0 全局过滤位，bitmap 不得左移 1 位（见 Linux ipa_table.c 与原厂 ipam.ko ipa_fltrt_create_flt_bitmap_v5_0） */
	t[1] = ipa_v5 ? FILTERED_ENDPOINTS_V5 : (FILTERED_ENDPOINTS_V4 << 1);
	for (unsigned n = 0; n < route_entries; n++) {
		t[2 + n] = table.phys;
	}
	dma_sync(table.virt, (2 + route_entries) * 8);
	if (ipa_v5) {
		if (!table_init("IPv4 route table init", IPA_CMD_IP_V4_ROUTING_INIT, false, 0x1488, 0x1528) ||
		    !table_init("IPv6 route table init", IPA_CMD_IP_V6_ROUTING_INIT, false, 0x15c8, 0x1668) ||
		    !table_init("IPv4 filter table init", IPA_CMD_IP_V4_FILTER_INIT, true, 0x1288, 0x1308) ||
		    !table_init("IPv6 filter table init", IPA_CMD_IP_V6_FILTER_INIT, true, 0x1388, 0x1408)) {
			return false;
		}
		headers.hdr_table_addr = zero.phys;
		headers.flags = 0x420u | (mem_offset + 0x1708u) << 12;
		headers.reserved = 0;
	} else {
		if (!table_init("IPv4 route table init", IPA_CMD_IP_V4_ROUTING_INIT, false, 0x488, 0x508) ||
		    !table_init("IPv6 route table init", IPA_CMD_IP_V6_ROUTING_INIT, false, 0x588, 0x608) ||
		    !table_init("IPv4 filter table init", IPA_CMD_IP_V4_FILTER_INIT, true, 0x288, 0x308) ||
		    !table_init("IPv6 filter table init", IPA_CMD_IP_V6_FILTER_INIT, true, 0x388, 0x408)) {
			return false;
		}
		headers.hdr_table_addr = zero.phys;
		headers.flags = 0x440u | (mem_offset + 0x688u) << 12;
		headers.reserved = 0;
	}
	if (!ipa_command("header table init", IPA_CMD_HDR_INIT_LOCAL, &headers, sizeof(headers))) {
		return false;
	}
	ipa_wr(IPA_FILT_ROUT_HASH_FLUSH, ipa_v5 ? 0x11u : 0x1111u);  /* flush filter & route caches */
	return true;
}

/* ---- receiving and sending ---------------------------------------------------------------------- */

/* A receive slot handed to the hardware (one TRE for the whole buffer). */
static void
receive_post(struct channel *ch, uint32_t slot)
{
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)(ch->buffer_size > 0xffff ? 0xffff : ch->buffer_size), TRE_TYPE_XFER | TRE_IEOT);
	ch->next++;
}

struct receive_context {
	void            (*receive)(uint8_t mux, const uint8_t *packet, size_t length);
	unsigned        packets;
};

/* A receive buffer is full (or closed): the QMAP packets in it, one by one; then the slot is posted again. */
static void
receive_event(struct channel *ch, const struct event *e, void *context)
{
	struct receive_context *rc = context;
	uint32_t slot = (uint32_t)((e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE), length = e->len;
	const uint8_t *buffer;

	if (slot >= ch->slots || e->xfer < ch->tre_ring.phys) {
		if (ch->errors++ < 4) {
			printf("ipa: %s: an event for TRE %#llx, outside the ring at %#llx\n", ch->name, e->xfer, ch->tre_ring.phys);
		}
		return;
	}
	/* receives complete in order; ch->done is the next expected slot, ch->next the next to post (slots-1 ahead) */
	if (slot != ch->done % ch->slots) {
		if (ch->errors++ < 4) {
			printf("ipa: %s: slot %u finished while slot %u was expected\n", ch->name, slot, ch->done % ch->slots);
		}
	}
	ch->done++;
	buffer = (const uint8_t *)slot_virt(ch, slot);
	if (length > ch->buffer_size) {
		length = ch->buffer_size;
	}
	dma_sync((vm_offset_t)buffer, length);
	ch->bytes += length;
	if (trace || ch->packets < 6) {
		printf("ipa: %s: slot %u: %u bytes (code %u): %02x %02x %02x %02x %02x %02x %02x %02x\n", ch->name, slot, length, e->code,
		    buffer[0], buffer[1], buffer[2], buffer[3], buffer[4], buffer[5], buffer[6], buffer[7]);
	}
	if (ch->qmap) {
		for (uint32_t at = 0; at + 4 <= length;) {
			uint32_t pad = buffer[at] & 0x3f, cmd = buffer[at] & 0x80, mux = buffer[at + 1];
			uint32_t packet = (uint32_t)buffer[at + 2] << 8 | buffer[at + 3];

			if (packet == 0 || at + 4 + packet > length || pad > packet) {
				break;
			}
			if (cmd == 0) {
				ch->packets++;
				rc->packets++;
				if (rc->receive != NULL) {
					rc->receive((uint8_t)mux, buffer + at + 4, packet - pad);
				}
			} else if (trace) {
				printf("ipa: %s: a QMAP command (%u bytes) on mux %u\n", ch->name, packet, mux);
			}
			at += 4 + packet;
		}
	} else {
		ch->packets++;                          /* the LAN endpoint: looked at, dropped */
	}
	/* 退场停机闸门：一旦进入 ipa_stopping 严禁再补 RX TRE 或敲门铃 */
	if (__atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	/* the slot posted again -- the one at the ring's next TRE, which is this one while the hardware finishes in order */
	receive_post(ch, ch->next % ch->slots);
	channel_doorbell(ch);
}

static void
drain_event_no_refill(struct channel *ch, const struct event *e, __unused void *context)
{
	uint32_t slot = (uint32_t)((e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE);

	if (slot < ch->slots && e->xfer >= ch->tre_ring.phys) {
		ch->done++;
	} else {
		ch->errors++;
	}
}

static unsigned
drain_channel_no_refill(struct channel *ch)
{
	return channel_events(ch, drain_event_no_refill, NULL);
}

static void
transmit_event(struct channel *ch, const struct event *e, __unused void *context)
{
	uint32_t slot = (uint32_t)((e->xfer - ch->tre_ring.phys) / ELEMENT_SIZE);

	if (slot != ch->done % ch->slots && ch->errors++ < 4) {
		printf("ipa: %s: slot %u finished while slot %u was expected (code %u)\n", ch->name, slot, ch->done % ch->slots, e->code);
	}
	ch->done++;
}

bool
hakios_ipa_transmit(uint8_t mux, const void *packet, size_t length)
{
	struct channel *ch = &modem_tx;
	uint32_t slot;
	uint8_t *buffer;

	if (!ready || __atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE) || length == 0 || length + 4 > ch->buffer_size) {
		return false;
	}
	lck_mtx_lock(&ipa_lock);
	if (!ready || __atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE)) {
		lck_mtx_unlock(&ipa_lock);
		return false;
	}
	channel_events(ch, transmit_event, NULL);
	if (ch->next - ch->done >= ch->slots - 1) {     /* one slot always left free: write==read means empty */
		ch->dropped++;
		lck_mtx_unlock(&ipa_lock);
		return false;
	}
	slot = ch->next % ch->slots;
	buffer = (uint8_t *)slot_virt(ch, slot);
	buffer[0] = 0;                                  /* no pad, not a command */
	buffer[1] = mux;
	buffer[2] = (uint8_t)(length >> 8);
	buffer[3] = (uint8_t)length;
	memcpy(buffer + 4, packet, length);
	dma_sync((vm_offset_t)buffer, length + 4);
	tre_fill(ch, ch->next, slot_phys(ch, slot), (uint16_t)(length + 4), TRE_TYPE_XFER | TRE_IEOT | TRE_BEI);
	ch->next++;
	channel_doorbell(ch);
	ch->packets++;
	ch->bytes += length;
	{
		static unsigned unicast_logs;
		const uint8_t *ip = (const uint8_t *)packet;
		bool is_unicast = (length >= 20 && (ip[16] & 0xf0) != 0xe0 && ip[16] != 255);
		if (trace || ch->packets <= 6 || (is_unicast && unicast_logs++ < 12)) {
			printf("ipa: %s: tx#%llu slot %u len=%zu mux=%u proto=%u src=%u.%u.%u.%u dst=%u.%u.%u.%u done=%u next=%u\n",
			    ch->name, ch->packets, slot, length, mux,
			    length >= 20 ? ip[9] : 0,
			    length >= 20 ? ip[12] : 0, length >= 20 ? ip[13] : 0,
			    length >= 20 ? ip[14] : 0, length >= 20 ? ip[15] : 0,
			    length >= 20 ? ip[16] : 0, length >= 20 ? ip[17] : 0,
			    length >= 20 ? ip[18] : 0, length >= 20 ? ip[19] : 0,
			    ch->done, ch->next);
		}
	}
	lck_mtx_unlock(&ipa_lock);
	return true;
}

unsigned
hakios_ipa_poll(void (*receive)(uint8_t mux, const uint8_t *packet, size_t length))
{
	struct receive_context rc = { receive, 0 };

	if (!ready || __atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	lck_mtx_lock(&ipa_lock);
	if (ready && !__atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE)) {
		channel_events(&modem_rx, receive_event, &rc);
		channel_events(&lan_rx, receive_event, &rc);
		channel_events(&modem_tx, transmit_event, NULL);
	}
	lck_mtx_unlock(&ipa_lock);
	return rc.packets;
}

void
hakios_ipa_modem_endpoints(uint32_t *to_modem, uint32_t *from_modem)
{
	*to_modem = modem_tx.endpoint;          /* 2: what Linux exports as modem/tx_endpoint_id */
	*from_modem = modem_rx.endpoint;        /* 16: modem/rx_endpoint_id */
}

bool
hakios_ipa_data_ready(void)
{
	return ready;
}

static const char *
ipa_stop_state_name(enum hakios_ipa_stop_state s)
{
	switch (s) {
	case HAKIOS_IPA_STOP_IDLE:     return "idle";
	case HAKIOS_IPA_STOP_STOPPED:  return "stopped";
	case HAKIOS_IPA_STOP_IN_PROC:  return "stop_in_proc";
	case HAKIOS_IPA_STOP_FAILED:   return "stop_failed";
	default:                       return "unknown";
	}
}

static void
ipa_log_channel_diag(const char *phase, const struct channel *ch)
{
	uint32_t inflight = ch->next - ch->done;
	uint32_t st = channel_state(ch);
	uint32_t ev_st = event_ring_state(ch);

	printf("ipa: diag[%s] %s(ch=%u,ev=%u,ep=%u): st=%u ev_st=%u sw(next=%u done=%u inflight=%u ev=%u) "
	    "ch_rp=%#x/%#x(base=%#x) ev_wp=%#x/%#x(base=%#x) hdr=%#x ext=%#x aggr=%#x hol=%#x seq=%#x rsrc=%#x pinned=%u stop=%s\n",
	    phase, ch->name, ch->id, ch->ring_id, ch->endpoint, st, ev_st,
	    ch->next, ch->done, inflight, ch->events,
	    gsi_rd(CH_CNTXT(ch->id, 4)), gsi_rd(CH_CNTXT(ch->id, 5)), (uint32_t)ch->tre_ring.phys,
	    gsi_rd(EV_CNTXT(ch->ring_id, 4)), gsi_rd(EV_CNTXT(ch->ring_id, 5)), (uint32_t)ch->event_ring.phys,
	    ipa_rd(ENDP_INIT_HDR(ch->endpoint)), ipa_rd(ENDP_INIT_HDR_EXT(ch->endpoint)),
	    ipa_rd(ENDP_INIT_AGGR(ch->endpoint)),
	    !ch->to_ipa ? ipa_rd(ENDP_INIT_HOL_BLOCK_EN(ch->endpoint)) : 0u,
	    ch->to_ipa ? ipa_rd(ENDP_INIT_SEQ(ch->endpoint)) : 0u,
	    ipa_rd(ENDP_INIT_RSRC_GRP(ch->endpoint)),
	    ch->dma_pinned ? 1u : 0u, ipa_stop_state_name(ch->stop_state));
}

static bool
ipa_stop_one_channel(struct channel *ch, const char *phase)
{
	if (!ch->started) {
		if (ch->stop_state == HAKIOS_IPA_STOP_IDLE) {
			ch->dma_pinned = false;
		}
		return true;
	}
	/* RX 端点先启用 HOL_BLOCK_EN=1 允许硬件丢弃滞留包解除背压，并无补包排空已完成事件 */
	if (!ch->to_ipa) {
		ipa_wr(ENDP_INIT_HOL_BLOCK_EN(ch->endpoint), 1u);
		(void)drain_channel_no_refill(ch);
	} else {
		(void)drain_channel_no_refill(ch);
	}

	uint32_t st = channel_state(ch);
	if (st == CH_STATE_STARTED || st == CH_STATE_STOP_IN_PROC) {
		for (unsigned attempt = 0; attempt < 3; attempt++) {
			if (gsi_command(ch, false, GSI_CH_STOP, CH_STATE_STOPPED)) {
				st = channel_state(ch);
				break;
			}
			st = channel_state(ch);
			if (st == CH_STATE_STOPPED || st == CH_STATE_ALLOCATED || st == CH_STATE_NOT_ALLOCATED) {
				break;
			}
			/* 仅在 STOP_IN_PROC(4) 做无补包事件排空并有界重试 STOP，绝不在 state=4 下发非法 GSI_CH_RESET */
			if (st == CH_STATE_STOP_IN_PROC) {
				unsigned drained = drain_channel_no_refill(ch);
				printf("ipa: %s[%s]: attempt %u left in STOP_IN_PROC(4), drained %u events (no refill)\n",
				    ch->name, phase, attempt + 1u, drained);
				delay_for_interval(2000, NSEC_PER_USEC);
				continue;
			}
			break;
		}
	}

	st = channel_state(ch);
	if (st == CH_STATE_STOPPED || st == CH_STATE_ALLOCATED || st == CH_STATE_NOT_ALLOCATED) {
		(void)drain_channel_no_refill(ch);
		ch->started = false;
		ch->dma_pinned = false;
		ch->stop_state = HAKIOS_IPA_STOP_STOPPED;
		return true;
	}
	if (st == CH_STATE_ERROR) {
		/* 仅在硬件明确处于 ERROR(15) 时允许发 GSI_CH_RESET 恢复到 ALLOCATED(1) */
		if (gsi_command(ch, false, GSI_CH_RESET, CH_STATE_ALLOCATED)) {
			ch->started = false;
			ch->dma_pinned = false;
			ch->stop_state = HAKIOS_IPA_STOP_STOPPED;
			return true;
		}
		st = channel_state(ch);
	}
	/* 严禁假清 started，严禁释放或复用未证实停止的 DMA 环内存 */
	ch->started = true;
	ch->dma_pinned = true;
	ch->stop_state = (st == CH_STATE_STOP_IN_PROC) ? HAKIOS_IPA_STOP_IN_PROC : HAKIOS_IPA_STOP_FAILED;
	printf("ipa: %s[%s]: NOT STOPPED (hw_state=%u, stop_state=%s, dma_pinned=1, skipped illegal RESET)\n",
	    ch->name, phase, st, ipa_stop_state_name(ch->stop_state));
	return false;
}

static void
ipa_fill_stop_report(struct hakios_ipa_stop_report *rep)
{
	if (rep == NULL) {
		return;
	}
	bzero(rep, sizeof(*rep));
	rep->all_stopped = true;
	for (unsigned n = 0; n < 4; n++) {
		struct channel *ch = channels[n];
		uint32_t st = (gsi_regs != 0) ? channel_state(ch) : 0u;
		rep->channel_states[n] = st;
		rep->stop_states[n] = ch->stop_state;
		if (ch->started) {
			rep->all_stopped = false;
			rep->unstopped_mask |= (1u << n);
		}
		if (ch->dma_pinned) {
			rep->dma_pinned_mask |= (1u << n);
		}
	}
}

bool
hakios_ipa_all_stopped(void)
{
	bool ok = true;

	lck_mtx_lock(&ipa_lock);
	for (unsigned n = 0; n < 4; n++) {
		if (channels[n]->started || channels[n]->dma_pinned) {
			ok = false;
			break;
		}
	}
	lck_mtx_unlock(&ipa_lock);
	return ok;
}

bool
hakios_ipa_stop_ex(struct hakios_ipa_stop_report *report)
{
	char line[256];
	bool all_ok = true;

	lck_mtx_lock(&ipa_lock);
	ready = false;
	__atomic_store_n(&ipa_stopping, true, __ATOMIC_RELEASE);
	if (gsi_regs == 0) {
		if (report != NULL) {
			bzero(report, sizeof(*report));
			report->all_stopped = true;
		}
		lck_mtx_unlock(&ipa_lock);
		return true;
	}
	hakios_ipa_status(line, sizeof(line));
	printf("ipa: stop: before GSI channel stop: %s\n", line);
	for (unsigned n = 0; n < 4; n++) {
		ipa_log_channel_diag("before", channels[n]);
	}
	/* 显式向高通 GSI 硬件发送合规 STOP，绝不在 STOP_IN_PROC(4) 发非法 RESET，绝不假清 started 或复用 DMA 环 */
	for (unsigned n = 0; n < 4; n++) {
		if (!ipa_stop_one_channel(channels[n], "stop")) {
			all_ok = false;
		}
	}
	for (unsigned n = 0; n < 4; n++) {
		ipa_log_channel_diag("after", channels[n]);
	}
	hakios_ipa_status(line, sizeof(line));
	printf("ipa: stop: after GSI channel stop (all_stopped=%u): %s\n", all_ok ? 1u : 0u, line);
	ipa_fill_stop_report(report);
	lck_mtx_unlock(&ipa_lock);
	return all_ok;
}

bool
hakios_ipa_retry_pending(struct hakios_ipa_stop_report *report)
{
	char line[256];
	bool had_pending = false;
	bool all_ok = true;

	lck_mtx_lock(&ipa_lock);
	if (!__atomic_load_n(&ipa_stopping, __ATOMIC_ACQUIRE) || gsi_regs == 0) {
		ipa_fill_stop_report(report);
		all_ok = (report != NULL) ? report->all_stopped : true;
		lck_mtx_unlock(&ipa_lock);
		return all_ok;
	}
	for (unsigned n = 0; n < 4; n++) {
		if (channels[n]->started) {
			had_pending = true;
			if (!ipa_stop_one_channel(channels[n], "post-dsp-ack")) {
				all_ok = false;
			}
			ipa_log_channel_diag("post-dsp-ack", channels[n]);
		}
	}
	if (had_pending) {
		hakios_ipa_status(line, sizeof(line));
		printf("ipa: stop: after post-DSP-ACK retry (all_stopped=%u): %s\n", all_ok ? 1u : 0u, line);
	}
	ipa_fill_stop_report(report);
	all_ok = true;
	for (unsigned n = 0; n < 4; n++) {
		if (channels[n]->started) {
			all_ok = false;
		}
	}
	lck_mtx_unlock(&ipa_lock);
	return all_ok;
}

void
hakios_ipa_stop(void)
{
	(void)hakios_ipa_stop_ex(NULL);
}

void
hakios_ipa_status(char *to, size_t size)
{
	snprintf(to, size, "to the modem %llu packets (%llu bytes, %llu dropped), from it %llu (%llu bytes), %llu to the LAN endpoint; "
	    "errors %llu/%llu/%llu; channels %u/%u/%u/%u", modem_tx.packets, modem_tx.bytes, modem_tx.dropped, modem_rx.packets, modem_rx.bytes,
	    lan_rx.packets, modem_tx.errors, modem_rx.errors, lan_rx.errors, channel_state(&command), channel_state(&lan_rx),
	    channel_state(&modem_tx), channel_state(&modem_rx));
}

/* ---- setting up ---------------------------------------------------------------------------------- */

bool
hakios_ipa_data_setup(void)
{
	uint32_t status, shared;
	char line[256];

	if (ready) {
		return true;
	}
	{
		uint32_t off = 0;

		if (PE_parse_boot_argn("modem_ipa_data_off", &off, sizeof(off)) && off != 0) {
			printf("ipa: no data path (modem_ipa_data_off)\n");
			return false;
		}
		PE_parse_boot_argn("modem_ipa_data_trace", &off, sizeof(off));
		trace = off != 0;
	}
	if (PAGE_SIZE != RECEIVE_BUFFER) {
		printf("ipa: pages of %lu bytes, not %u: no data path\n", (unsigned long)PAGE_SIZE, RECEIVE_BUFFER);
		return false;
	}
	if (ipa_regs == 0) {
		if (pe_arm_get_soc_base_phys() == 0x17000000ul) {
			/* SM8550 fuxi: IPA v5.0 / GSI v5.0 端点与基址 */
			ipa_v5 = true;
			ipa_regs_phys = 0x03f40000ull;
			gsi_phys = 0x03e04000ull;
			command.id = 12; command.ring_id = 0; command.endpoint = 14; command.tlv = 20;
			lan_rx.id = 13; lan_rx.ring_id = 1; lan_rx.endpoint = 16; lan_rx.tlv = 8;
			modem_tx.id = 11; modem_tx.ring_id = 2; modem_tx.endpoint = 2; modem_tx.tlv = 25;
			/* SM8550 kalama (IPA v5.5, ipam.ko Platform #21): APPS_WAN_CONS = ep 24, gsi_ch 1, tlv 9 (ep 23 是 Modem 自己的 Q6_WAN_CONS!) */
			modem_rx.id = 1; modem_rx.ring_id = 3; modem_rx.endpoint = 24; modem_rx.tlv = 9;
			{
				uint32_t aggr_on = 0;
				PE_parse_boot_argn("modem_ipa_aggr", &aggr_on, sizeof(aggr_on));
				if (aggr_on == 0) {
					/* SM8550 IPA v5.5: 关闭 modem_rx 硬件聚合与 SW_EOF，单包直通上报，避免聚合未关闭导致下行 0 包与 STOP_IN_PROC 卡死 */
					modem_rx.aggregate = false;
					modem_rx.close_eof = false;
					lan_rx.aggregate = false;
				}
			}
		}
		PE_parse_boot_argn("soc_ipa_base", &ipa_regs_phys, sizeof(ipa_regs_phys));
		PE_parse_boot_argn("soc_gsi_base", &gsi_phys, sizeof(gsi_phys));
		ipa_regs = ml_io_map(ipa_regs_phys, ipa_v5 ? IPA_REGS_SIZE_V5 : IPA_REGS_SIZE_V4);
		gsi_regs = ml_io_map(gsi_phys + GSI_FROM, ipa_v5 ? GSI_SIZE_V5 : GSI_SIZE_V4);
	}
	if (ipa_regs == 0 || gsi_regs == 0) {
		printf("ipa: the registers cannot be mapped: no data path\n");
		return false;
	}
	status = gsi_rd(GSI_STATUS);
	shared = ipa_rd(IPA_SHARED_MEM_SIZE);
	mem_offset = ipa_v5 ? 0u : (8u * (shared >> 16));
	if ((status & 1) == 0) {
		printf("ipa: the GSI is not enabled (status %#x): no data path\n", status);
		return false;
	}
	if (!dma_page(&table) || !dma_page(&zero)) {
		printf("ipa: no memory for the tables: no data path\n");
		return false;
	}
	for (unsigned n = 0; n < 4; n++) {
		if (!channel_memory(channels[n])) {
			printf("ipa: no memory for the %s channel: no data path\n", channels[n]->name);
			return false;
		}
	}
	printf("ipa: setting up this processor's data path: GSI status %#x, local memory at %#x; rings and buffers in DDR from %#llx "
	    "(the tables at %#llx)\n", status, mem_offset, modem_rx.pages[0].phys, table.phys);
	gsi_interrupts_off();
	for (unsigned n = 0; n < 4; n++) {
		struct channel *ch = channels[n];

		if (!channel_setup(ch)) {
			printf("ipa: the %s channel (%u, event ring %u) cannot be set up: no data path\n", ch->name, ch->id, ch->ring_id);
			return false;
		}
		endpoint_program(ch);
	}
	for (unsigned n = 0; n < 4; n++) {
		struct channel *ch = channels[n];

		if (!gsi_command(ch, false, GSI_CH_START, CH_STATE_STARTED)) {
			printf("ipa: the %s channel does not start: no data path\n", ch->name);
			return false;
		}
		ch->started = true;
		ch->dma_pinned = true;
		ch->stop_state = HAKIOS_IPA_STOP_IDLE;
		if (!ch->to_ipa) {
			/* one short of the ring: the doorbell is the write pointer, and writing it level with
			 * the read pointer (base) would mean "empty", not "full" */
			for (uint32_t slot = 0; slot + 1 < ch->slots; slot++) {
				receive_post(ch, slot);
			}
			channel_doorbell(ch);
		}
	}
	if (!tables_setup()) {
		printf("ipa: the IPA does not take its tables: no data path (the channels stay)\n");
		return false;
	}
	__atomic_store_n(&ipa_stopping, false, __ATOMIC_RELEASE);
	ready = true;
	hakios_ipa_status(line, sizeof(line));
	printf("ipa: THE DATA PATH IS UP: endpoints %u (commands), %u (LAN in), %u (to the modem), %u (from the modem); the tables set; %s\n",
	    command.endpoint, lan_rx.endpoint, modem_tx.endpoint, modem_rx.endpoint, line);
	return true;
}
