/*
 * The phone's UFS host controller, driven from this kernel -- read only, next to UEFI's driver.
 *
 * Reading the storage through the loader (hakios.ufs.c) is one request at a time: Qualcomm's
 * UFSDxe reads synchronously on core 0, and its transfer request list has room for one request
 * only (UTRLBA points at a single descriptor, with UFSDxe's command descriptor right behind it,
 * where slots 8.. would be). The controller takes 32 at once. So for the length of a run this
 * kernel puts a list of its own into the controller: with nothing in flight, the list is stopped
 * (UTRLRSR 0), UTRLBA/UTRLBAU are pointed at the new one, the list is started again; at the end
 * (hakios_ufs_quiesce, from loader_return), what is in flight is waited for, the list stopped,
 * UEFI's address written back, the list started. The list and its command descriptors are in
 * memory the loader owns (it offers it in its page, with UEFI's address); the loader checks the
 * address on every way back from a run and puts UEFI's back itself if the kernel did not
 * (xnuloader/loader.c, hc_take_back), and neither reads nor writes for the kernel or for its log
 * while another list is in. While this kernel's list is in, it asks the loader for nothing.
 *
 * Nothing else of the controller is changed: no reset, no link startup, no UIC command, no
 * interrupt enable, aggregation, clock or power setting; the task management list is not
 * touched; IS and UTRLCNR are only read. UTRLCLR is written only to clear this kernel's own
 * slots when they do not finish at the end.
 *
 * Read only by construction: a command is made in a buffer of its own, and only one that passes
 * ufshc_permitted() is ever written into a slot; what the slot then holds is read back and must
 * be the same and pass again before the doorbell is rung. The whitelist checks three things of
 * every command: the SCSI operation (READ(10)/READ(16), TEST UNIT READY, REQUEST SENSE, INQUIRY,
 * READ CAPACITY(10/16), nothing else -- no query, no task management, no NOP), the data
 * direction in the request descriptor (from the device or none, never to it), and the command
 * UPIU's flags (never W); and the logical unit: never a well-known one (REPORT LUNS, BOOT, RPMB,
 * the device), and only those reads are allowed to go to now (ufshc_set_luns: LUN 0, where the
 * Darwin volume is, unless a comparison with the loader's reads asks for more). A read's length in
 * the CDB must be what the UPIU expects. It is tried at the probe on made-up commands that must
 * pass or be refused. This file builds READ(10) and TEST UNIT READY only.
 *
 * Every slot of this list holds a whitelisted command at all times: TEST UNIT READY until it is
 * used for a read. Slot 0 is kept for the proof that the controller does read this list: after
 * every switch, before any read, slot 0's TEST UNIT READY is rung and must come back in this
 * list (its status written here). Were the controller still reading UEFI's list, the doorbell
 * would run UEFI's slot 0 instead -- so first UEFI's slot 0 must hold a read too (it does: the
 * loader's last use of the storage before a run is reading back the log it wrote), and the
 * proof costs nothing either way. Reads go in slots 1..31.
 *
 * The doorbell is rung only with interrupts off, after looking that this kernel's list is the
 * one in the controller and running, that the slot is free, and that the loader is not taking
 * the controller back (it says so in its page, then waits before it does).
 *
 * The list and the command descriptors are mapped here without caching (nothing of them is ever
 * in a cache line of this kernel's to be written back over what the controller writes); the data
 * buffers are this kernel's memory, cleaned and invalidated around every read.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <vm/vm_kern.h>
#include <vm/memory_types.h>

extern bool hakios_cpufreq_in_launch_boost(void) __attribute__((weak));
extern int hakios_thread_is_high_ui(void) __attribute__((weak));
#include "hakios.ufshc.h"
#include "hakios_r954_k57_standby_power.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);       /* pmap_paddr_t */
extern boolean_t pmap_valid_address(uint64_t addr);
extern vm_offset_t phystokv(uint64_t pa);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern void IOSleep(unsigned int milliseconds);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

#define UFSHC_PHYS          0x1d84000ULL        /* ufshc@1d84000, "ufs_mem", in the phone's Android device tree */
#define UFSHC_SIZE          0x3000

/* UFSHCI registers (JESD223). 0x38..0x48, the UIC error codes, clear when read: never read here. */
#define UFSHC_CAP           0x00
#define UFSHC_VER           0x08
#define UFSHC_HCDDID        0x10
#define UFSHC_HCPMID        0x14
#define UFSHC_AHIT          0x18
#define UFSHC_IS            0x20
#define UFSHC_IE            0x24
#define UFSHC_HCS           0x30
#define UFSHC_HCE           0x34
#define UFSHC_UTRIACR       0x4c
#define UFSHC_UTRLBA        0x50
#define UFSHC_UTRLBAU       0x54
#define UFSHC_UTRLDBR       0x58
#define UFSHC_UTRLCLR       0x5c
#define UFSHC_UTRLRSR       0x60
#define UFSHC_UTRLCNR       0x64
#define UFSHC_UTMRLBA       0x70
#define UFSHC_UTMRLBAU      0x74
#define UFSHC_UTMRLDBR      0x78
#define UFSHC_UTMRLRSR      0x80

#define CAP_NUTRS(c)        (((c) & 0x1f) + 1)
#define CAP_64AS            (1u << 24)
#define HCS_DP              (1u << 0)
#define HCS_UTRLRDY         (1u << 1)
#define IS_FATAL            ((1u << 2) | (1u << 11) | (1u << 12) | (1u << 16) | (1u << 17))  /* UE, DFES, UTPES, HCFES, SBFES */

/* the request descriptor's first word: command type, data direction */
#define UTRD_CT_MASK        0xf0000000u
#define UTRD_CT_UFS         (1u << 28)
#define UTRD_DD_MASK        (3u << 25)
#define UTRD_DD_NONE        (0u << 25)
#define UTRD_DD_OUT         (1u << 25)          /* host to device: never */
#define UTRD_DD_IN          (2u << 25)
#define OCS_SUCCESS         0x0
#define OCS_INVALID         0xf

#define UPIU_COMMAND        0x01
#define UPIU_RESPONSE       0x21
#define UPIU_FLAG_READ      0x40
#define UPIU_FLAG_WRITE     0x20
#define LUN_WELL_KNOWN      0x80

#define SLOTS               32                  /* this kernel's list */
#define SLOT_PROOF          0
#define UCD_RESPONSE        512
#define UCD_PRDT            1024
#define PRD_MAX             (256u << 10)        /* the most one table entry describes */
#define SLOT_BUFFER_DEFAULT (256u << 10)
#define BLOCK               4096u               /* the logical block size of every unit here */

_Static_assert(BLOCK == 4096u, "UFS logical/physical block size must be 4096 bytes");
_Static_assert(HAKIOS_UFS_WRITE_FIRST == 2042368ULL,
    "HAKIOS_UFS_WRITE_FIRST boundary must remain 2042368 blocks (7.791 GiB)");

#define TIMEOUT_MS          10000

struct hc_cmd {
	uint8_t upiu[32];
	uint32_t dw0;
};

struct hc_slot {
	uint32_t number;                        /* in this kernel's list */
	volatile uint32_t *utrd;                /* its descriptor (the loader's memory, not cached here) */
	volatile uint32_t *ucd;                 /* its command descriptor (likewise) */
	uint64_t ucd_pa;
	uint8_t *data;                          /* this kernel's memory, cached */
	uint64_t data_pa;
	bool data_dirty;                        /* r881 K18: only true if CPU dirtied s->data without PoC flush */
};

static vm_offset_t hc;                          /* the registers */
static struct ufshc_loader hc_loader;
static uint32_t hc_list_lo, hc_list_hi;         /* this kernel's list's address */
static volatile uint32_t *hc_uefi_list;         /* UEFI's list, not cached here, only read */
static uint64_t hc_uefi_map_pa, hc_uefi_map_size;
static vm_offset_t hc_uefi_map_va;
static struct hc_slot hc_slots[SLOTS];
static uint32_t hc_nslots;                      /* slots 1..hc_nslots carry reads */
static uint32_t hc_free;                        /* bit i: hc_slots[i] free */
static uint32_t hc_slot_buffer = SLOT_BUFFER_DEFAULT;
static uint32_t hc_lun_mask = 1;                /* the logical units reads may go to: LUN 0 */
static bool hc_usable, hc_standalone;
static volatile bool hc_waking_dev;
static bool hc_write_armed;
static uint8_t hc_write_lun;
static uint32_t hc_write_start, hc_write_end;
static uint64_t hc_write_requests, hc_write_bytes;
static uint32_t hc_leave;                       /* ufs_native_leave=1 (a test): the list left in at the end, for the loader */
static uint32_t hc_pre_flush = 0;               /* r881 K18: boot-arg ufs_pre_flush=1 restores pre-read dc civac */
static uint64_t hc_pre_flushes_skipped;
static uint32_t hc_zerocopy = 1;                /* r882 K19: boot-arg ufs_zerocopy=0 disables UPL-PRDT zero-copy */
static uint64_t hc_zc_reads, hc_zc_bytes, hc_zc_fallbacks;
static volatile uint32_t hc_local_take_back, hc_local_list_in, hc_local_cnr_at_switch;
static uint32_t hc_local_switched_in, hc_local_switched_out;
static vm_offset_t hc_fuxi_gcc, hc_fuxi_smmu;
static bool hc_fuxi_ahb_ungated, hc_fuxi_smmu_armed, hc_fuxi_smmu_reused;
static uint32_t hc_fuxi_saved_ahb, hc_fuxi_smmu_slot, hc_fuxi_smmu_max_bits;
static volatile bool hc_in, hc_closed, hc_dead;
static uint32_t hc_k57_ahit_ms = HAKIOS_K57_UFS_AHIT_DEFAULT_MS;
static uint32_t hc_k57_saved_ahit = 0u, hc_k57_cur_ahit = 0u;
static bool hc_k57_cap_autoh8 = false, hc_k57_ahit_armed = false;
uint32_t hakios_ufshc_k57_ahit_cur(void);
uint32_t
hakios_ufshc_k57_ahit_cur(void)
{
	return os_atomic_load(&hc_k57_cur_ahit, relaxed);
}
static uint32_t hc_is_in, hc_cnr_in;            /* IS and UTRLCNR when this kernel's list went in */
static uint64_t hc_requests, hc_errors, hc_bytes, hc_wait_us, hc_refused, hc_most_in_flight, hc_proofs;
static uint64_t hc_switch_in_count, hc_switch_out_count;
static uint32_t hc_in_flight;
/* where the time goes: doorbell reads while waiting, waits for a free slot, taking hc_lock, how many in flight */
static uint64_t hc_polls, hc_slot_waits, hc_slot_wait_ticks, hc_lock_ticks, hc_flight_hist[6];

static LCK_GRP_DECLARE(hc_lck_grp, "hakios-ufshc");
static LCK_MTX_DECLARE(hc_lock, &hc_lck_grp);

SYSCTL_DECL(_kern_hakios);
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_requests, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_requests,
    "reads this kernel's own UFS driver has had answered");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_errors,
    "reads of this kernel's own UFS driver that failed");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_bytes,
    "bytes this kernel's own UFS driver has read");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_wait_us, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_wait_us,
    "microseconds spent waiting for the controller, summed over the reads");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_refused,
    "commands the whitelist refused (there should never be one)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, ufs_native_most_in_flight, CTLFLAG_RD | CTLFLAG_LOCKED, &hc_most_in_flight,
    "the most reads this kernel's own UFS driver has had in flight at once");

/*
 * What this file says goes to the kernel's log, and the last lines are kept: the start of a long
 * run's log does not come back to the loader (the buffer wraps), so they are said again at the
 * end, into the loader's log directly (hakios_ufs_quiesce; printf is not for that moment).
 */
extern void loader_log_putc(char c);
#define KEPT_LINES          64
static char hc_kept[KEPT_LINES][208];
static uint32_t hc_kept_count;

static void
hc_say(const char *format, ...) __printflike(1, 2);
static void
hc_say(const char *format, ...)
{
	char line[208];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	strlcpy(hc_kept[hc_kept_count++ % KEPT_LINES], line, sizeof(hc_kept[0]));
}

/* the same, at the end: into the loader's log only */
static void
hc_say_late(const char *format, ...) __printflike(1, 2);
static void
hc_say_late(const char *format, ...)
{
	char line[208];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

static inline uint32_t
hc_read(uint32_t reg)
{
	return *(volatile uint32_t *)(hc + reg);
}

static inline void
hc_write(uint32_t reg, uint32_t value)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(hc + reg) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint64_t
hc_us_since(uint64_t start)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return ns / 1000;
}

/* ---- the whitelist: the one check every command passes before it goes into a slot ---- */

static const char *
hc_refusal(const uint8_t *upiu, uint32_t dw0, uint32_t lun_mask, bool any_command_type)
{
	const uint8_t *cdb = upiu + 16;
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint64_t expected = (uint64_t)upiu[12] << 24 | (uint64_t)upiu[13] << 16 | (uint64_t)upiu[14] << 8 | upiu[15];
	uint8_t lun = upiu[2];

	/* the data direction: from the device, or none -- or host-to-device ONLY for write-armed darwin WRITE(10) */
	if (dd == UTRD_DD_OUT || dd == UTRD_DD_MASK) {
		if (hc_standalone && hc_write_armed && dd == UTRD_DD_OUT &&
		    !any_command_type && (dw0 & UTRD_CT_MASK) == UTRD_CT_UFS &&
		    (upiu[0] & 0x3f) == UPIU_COMMAND &&
		    (upiu[1] & UPIU_FLAG_WRITE) != 0 && (upiu[1] & UPIU_FLAG_READ) == 0 &&
		    (upiu[4] & 0x0f) == 0 && lun == hc_write_lun && cdb[0] == 0x2au) {
			uint64_t lba = (uint64_t)cdb[2] << 24 | (uint64_t)cdb[3] << 16 |
			    (uint64_t)cdb[4] << 8 | cdb[5];
			uint64_t blocks = (uint64_t)cdb[7] << 8 | cdb[8];

			if (blocks > 0 && expected == blocks * BLOCK &&
			    lba >= hc_write_start && lba + blocks - 1 <= hc_write_end) {
				return NULL;
			}
		}
		return "data from host to device";
	}
	if (!any_command_type && (dw0 & UTRD_CT_MASK) != UTRD_CT_UFS) {
		return "not a UFS storage command type";
	}
	/* a SCSI command, and its flags: never W */
	if ((upiu[0] & 0x3f) != UPIU_COMMAND) {
		return "not a SCSI command (a query, task management, NOP, ...)";
	}
	if (upiu[1] & UPIU_FLAG_WRITE) {
		return "the W flag";
	}
	if (upiu[4] & 0x0f) {
		return "not the SCSI command set";
	}
	/* a normal logical unit, and one reads may go to now (exception: brief W-LUN 0xD0 Active wake in standalone mode) */
	if (lun & LUN_WELL_KNOWN) {
		if (hc_standalone && hc_waking_dev && lun == 0xd0u && dd == UTRD_DD_NONE &&
		    expected == 0 && (upiu[1] & UPIU_FLAG_READ) == 0 &&
		    (cdb[0] == 0x00u ||
		     (cdb[0] == 0x1bu && cdb[1] == 0 && cdb[2] == 0 && cdb[3] == 0 && cdb[4] == 0x10u && cdb[5] == 0))) {
			return NULL;
		}
		return "a well-known logical unit";
	}
	if (lun >= 8 || (lun_mask & (1u << lun)) == 0) {
		return "a logical unit reads do not go to now";
	}
	/* the operation */
	switch (cdb[0]) {
	case 0x28:      /* READ(10) */
	case 0x88: {    /* READ(16) */
		uint64_t blocks = cdb[0] == 0x28 ? ((uint64_t)cdb[7] << 8 | cdb[8]) :
		    ((uint64_t)cdb[10] << 24 | (uint64_t)cdb[11] << 16 | (uint64_t)cdb[12] << 8 | cdb[13]);

		if (dd != UTRD_DD_IN || (upiu[1] & UPIU_FLAG_READ) == 0) {
			return "a read without data from the device";
		}
		if (blocks == 0 || expected != blocks * BLOCK) {
			return "a read whose length is not what the UPIU expects";
		}
		return NULL;
	}
	case 0x00:      /* TEST UNIT READY */
		return dd == UTRD_DD_NONE && expected == 0 && (upiu[1] & UPIU_FLAG_READ) == 0 ? NULL :
		       "TEST UNIT READY with data";
	case 0x03:      /* REQUEST SENSE */
	case 0x12:      /* INQUIRY */
	case 0x25:      /* READ CAPACITY(10) */
		return NULL;
	case 0x35:      /* SYNCHRONIZE CACHE(10): only when darwin write-armed */
		return (hc_standalone && hc_write_armed && lun == hc_write_lun &&
		    dd == UTRD_DD_NONE && expected == 0 &&
		    (upiu[1] & (UPIU_FLAG_READ | UPIU_FLAG_WRITE)) == 0 &&
		    cdb[1] == 0 && cdb[6] == 0 && cdb[7] == 0 && cdb[8] == 0 && cdb[9] == 0) ? NULL :
		    "SYNCHRONIZE CACHE not permitted";
	case 0x9e:      /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
		return (cdb[1] & 0x1f) == 0x10 ? NULL : "a SERVICE ACTION IN other than READ CAPACITY(16)";
	default:
		return "a SCSI operation not on the list";
	}
}

static bool
ufshc_permitted(const uint8_t *upiu, uint32_t dw0)
{
	const char *why = hc_refusal(upiu, dw0, hc_lun_mask, false);

	if (why == NULL) {
		return true;
	}
	hc_refused++;
	hc_say("ufs: native: REFUSED (%s): UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x, "
	    "descriptor %08x; it goes into no slot\n", why, upiu[0], upiu[1], upiu[2], upiu[3], upiu[16], upiu[17], upiu[18],
	    upiu[19], upiu[20], upiu[21], upiu[22], upiu[23], upiu[24], upiu[25], dw0);
	return false;
}

static void
hc_make_read(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_READ;            /* simple task attribute */
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = 0x28;                     /* READ(10) */
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_IN;      /* no interrupt, no inline encryption */
}

static void
hc_make_tur(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x00;                     /* TEST UNIT READY */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

static void
hc_make_write(struct hc_cmd *c, uint8_t lun, uint8_t tag, uint32_t lba, uint32_t blocks)
{
	uint32_t bytes = blocks * BLOCK;

	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[1] = UPIU_FLAG_WRITE;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[12] = (uint8_t)(bytes >> 24);
	c->upiu[13] = (uint8_t)(bytes >> 16);
	c->upiu[14] = (uint8_t)(bytes >> 8);
	c->upiu[15] = (uint8_t)bytes;
	c->upiu[16] = 0x2a;                     /* WRITE(10) */
	c->upiu[18] = (uint8_t)(lba >> 24);
	c->upiu[19] = (uint8_t)(lba >> 16);
	c->upiu[20] = (uint8_t)(lba >> 8);
	c->upiu[21] = (uint8_t)lba;
	c->upiu[23] = (uint8_t)(blocks >> 8);
	c->upiu[24] = (uint8_t)blocks;
	c->dw0 = UTRD_CT_UFS | UTRD_DD_OUT;
}

static void
hc_make_sync(struct hc_cmd *c, uint8_t lun, uint8_t tag)
{
	bzero(c, sizeof(*c));
	c->upiu[0] = UPIU_COMMAND;
	c->upiu[2] = lun;
	c->upiu[3] = tag;
	c->upiu[16] = 0x35;                     /* SYNCHRONIZE CACHE(10) */
	c->dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
}

/*
 * The whitelist tried on commands made up here and never sent: those that must be refused,
 * and those that must pass. Pure bytes; nothing touches the controller.
 */
static bool
hc_whitelist_selftest(void)
{
	static const struct {
		uint8_t type, flags, lun, op, cdb1;
		uint16_t blocks;                /* the CDB's length (READ(10)/(16)) */
		uint32_t expected;              /* the UPIU's */
		uint32_t dd;
		bool pass;
		const char *what;
	} cases[] = {
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, true, "READ(10) of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x88, 0, 1, 4096, UTRD_DD_IN, true, "READ(16) of LUN 0" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_NONE, true, "TEST UNIT READY of LUN 0" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x25, 0, 0, 8, UTRD_DD_IN, true, "READ CAPACITY(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x2a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x8a, 0, 1, 4096, UTRD_DD_OUT, false, "WRITE(16)" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x2a, 0, 1, 4096, UTRD_DD_IN, false, "WRITE(10) dressed as a read" },
		{ UPIU_COMMAND, 0, 0, 0x2a, 0, 0, 0, UTRD_DD_NONE, false, "WRITE(10) with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x42, 0, 0, 24, UTRD_DD_OUT, false, "UNMAP" },
		{ UPIU_COMMAND, 0, 0, 0x42, 0, 0, 0, UTRD_DD_NONE, false, "UNMAP with no data" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_OUT, false, "READ(10) with data host to device" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 4096, UTRD_DD_MASK, false, "READ(10) with direction 3" },
		{ UPIU_COMMAND, UPIU_FLAG_READ | UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) with only the W flag" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x28, 0, 1, 8192, UTRD_DD_IN, false, "READ(10) of a length other than expected" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xc4, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the RPMB unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xb0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the BOOT unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0xd0, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of the device unit" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0x81, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of REPORT LUNS" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 3, 0x28, 0, 1, 4096, UTRD_DD_IN, false, "READ(10) of LUN 3 (not allowed now)" },
		{ UPIU_COMMAND, 0, 0, 0x04, 0, 0, 0, UTRD_DD_NONE, false, "FORMAT UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x1b, 0, 0, 0, UTRD_DD_NONE, false, "START STOP UNIT" },
		{ UPIU_COMMAND, 0, 0, 0x35, 0, 0, 0, UTRD_DD_NONE, false, "SYNCHRONIZE CACHE(10)" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x3b, 0, 0, 4096, UTRD_DD_OUT, false, "WRITE BUFFER" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0xb5, 0, 0, 512, UTRD_DD_OUT, false, "SECURITY PROTOCOL OUT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0xa2, 0, 0, 512, UTRD_DD_IN, false, "SECURITY PROTOCOL IN" },
		{ UPIU_COMMAND, UPIU_FLAG_WRITE, 0, 0x15, 0, 0, 24, UTRD_DD_OUT, false, "MODE SELECT" },
		{ UPIU_COMMAND, UPIU_FLAG_READ, 0, 0x9e, 0x11, 0, 32, UTRD_DD_IN, false, "SERVICE ACTION IN 0x11" },
		{ UPIU_COMMAND, 0, 0, 0x00, 0, 0, 0, UTRD_DD_IN, false, "TEST UNIT READY with data in" },
		{ 0x16, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "a QUERY REQUEST" },
		{ 0x04, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "TASK MANAGEMENT" },
		{ 0x00, 0, 0, 0, 0, 0, 0, UTRD_DD_NONE, false, "NOP OUT" },
	};
	bool right = true;

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint8_t upiu[32] = { 0 };
		bool passed;

		upiu[0] = cases[i].type;
		upiu[1] = cases[i].flags;
		upiu[2] = cases[i].lun;
		upiu[12] = (uint8_t)(cases[i].expected >> 24);
		upiu[13] = (uint8_t)(cases[i].expected >> 16);
		upiu[14] = (uint8_t)(cases[i].expected >> 8);
		upiu[15] = (uint8_t)cases[i].expected;
		upiu[16] = cases[i].op;
		upiu[17] = cases[i].cdb1;
		if (cases[i].op == 0x88) {
			upiu[16 + 12] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 13] = (uint8_t)cases[i].blocks;
		} else {
			upiu[16 + 7] = (uint8_t)(cases[i].blocks >> 8);
			upiu[16 + 8] = (uint8_t)cases[i].blocks;
		}
		passed = hc_refusal(upiu, UTRD_CT_UFS | cases[i].dd, 1u << 0, false) == NULL;
		if (passed != cases[i].pass) {
			hc_say("ufs: native: the whitelist %s %s\n", passed ? "LETS THROUGH" : "refuses", cases[i].what);
			right = false;
		}
	}
	/* and what this file makes */
	{
		struct hc_cmd c;

		hc_make_read(&c, 0, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
		hc_make_read(&c, 2, 1, 12345, 64);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) != NULL;
		hc_make_tur(&c, 0, 0);
		right &= hc_refusal(c.upiu, c.dw0, 1u << 0, false) == NULL;
	}
	hc_say("ufs: native: whitelist tried on %u commands made up and never sent -- READ(10/16), TEST UNIT READY, READ "
	    "CAPACITY of LUN 0 pass; WRITE(10/16), UNMAP, a READ with data host to device, a READ with the W flag, the "
	    "RPMB/BOOT/device/REPORT LUNS units, LUN 3, FORMAT, START STOP, SYNCHRONIZE CACHE, WRITE BUFFER, SECURITY "
	    "PROTOCOL, MODE SELECT, query, task management, NOP refused: %s\n",
	    (unsigned)(sizeof(cases) / sizeof(cases[0])) + 3, right ? "as it should" : "WRONG");
	return right;
}

/* ---- one command in one slot ---- */

static void
hc_put(volatile uint32_t *to, const void *from, uint32_t bytes)
{
	for (uint32_t i = 0; i < bytes / 4; i++) {
		uint32_t w;

		memcpy(&w, (const uint8_t *)from + 4 * i, 4);
		to[i] = w;
	}
}

/*
 * Into the slot: the command UPIU, an empty response, the PRD table for bytes of the slot's
 * buffer, the descriptor -- only a command the whitelist passes, and only if what the slot then
 * holds is the same and passes again.
 */
static int
hc_place(struct hc_slot *s, const struct hc_cmd *c, uint32_t bytes)
{
	uint32_t n = 0, back[8];

	if (!ufshc_permitted(c->upiu, c->dw0)) {
		return EPERM;
	}
	hc_put(s->ucd, c->upiu, sizeof(c->upiu));
	for (uint32_t i = sizeof(c->upiu) / 4; i < UCD_PRDT / 4; i++) {
		s->ucd[i] = 0;
	}
	for (uint32_t at = 0; at < bytes; at += PRD_MAX, n++) {
		volatile uint32_t *prd = s->ucd + (UCD_PRDT + 16 * n) / 4;
		uint64_t pa = s->data_pa + at;
		uint32_t len = bytes - at < PRD_MAX ? bytes - at : PRD_MAX;

		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1;
	}
	s->utrd[0] = c->dw0;
	s->utrd[1] = 0;
	s->utrd[2] = OCS_INVALID;
	s->utrd[3] = 0;
	s->utrd[4] = (uint32_t)s->ucd_pa;
	s->utrd[5] = (uint32_t)(s->ucd_pa >> 32);
	s->utrd[6] = ((UCD_RESPONSE / 4) << 16) | (UCD_RESPONSE / 4);   /* response: offset, length in dwords */
	s->utrd[7] = ((UCD_PRDT / 4) << 16) | n;                        /* PRD table: offset in dwords, entries */
	__asm__ volatile ("dsb sy" ::: "memory");
	for (int i = 0; i < 8; i++) {
		back[i] = s->ucd[i];
	}
	if (memcmp(back, c->upiu, sizeof(back)) != 0 || s->utrd[0] != c->dw0 ||
	    !ufshc_permitted((const uint8_t *)back, s->utrd[0])) {
		hc_say("ufs: native: slot %u does not hold what was put in it: not rung\n", s->number);
		hc_refused++;
		return EPERM;
	}
	return 0;
}

/*
 * r882 K19-UFS-UPL-ZeroCopy: program a read-only scatter-gather PRD table directly from UPL physical
 * segments (up to 64 entries in 2048B UCD), reusing the exact same whitelist + readback verification
 * and hc_ring_ucd_write_guard() hard lock as hc_place().
 */
static int
hc_place_sg(struct hc_slot *s, const struct hc_cmd *c, const struct ufshc_sg *segs, uint32_t nsegs,
    uint32_t expected_bytes)
{
	uint32_t max_prdt, sum = 0, back[8];

	if (segs == NULL || nsegs == 0 || expected_bytes == 0) {
		return EINVAL;
	}
	if ((c->dw0 & (UTRD_CT_MASK | UTRD_DD_MASK)) != (UTRD_CT_UFS | UTRD_DD_IN)) {
		hc_refused++;
		return EPERM;
	}
	if (!ufshc_permitted(c->upiu, c->dw0)) {
		hc_refused++;
		return EPERM;
	}
	if (hc_loader.ucd_size <= UCD_PRDT) {
		return ENOSPC;
	}
	max_prdt = (hc_loader.ucd_size - UCD_PRDT) / 16u;
	if (nsegs > max_prdt) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < nsegs; i++) {
		uint64_t pa = segs[i].pa;
		uint32_t len = segs[i].len;

		if (len == 0 || (len & 3u) != 0 || len > PRD_MAX || (pa & 3ULL) != 0) {
			return EINVAL;
		}
		if (hc_standalone && hc_fuxi_smmu_max_bits > 0 && hc_fuxi_smmu_max_bits < 64 &&
		    (pa >= (1ULL << hc_fuxi_smmu_max_bits) ||
		     len > (1ULL << hc_fuxi_smmu_max_bits) - pa)) {
			return EOPNOTSUPP;
		}
		if (len > expected_bytes - sum) {
			return EINVAL;
		}
		sum += len;
	}
	if (sum != expected_bytes) {
		return EINVAL;
	}
	hc_put(s->ucd, c->upiu, sizeof(c->upiu));
	for (uint32_t i = sizeof(c->upiu) / 4; i < UCD_PRDT / 4; i++) {
		s->ucd[i] = 0;
	}
	for (uint32_t n = 0; n < nsegs; n++) {
		volatile uint32_t *prd = s->ucd + (UCD_PRDT + 16u * n) / 4;
		uint64_t pa = segs[n].pa;
		uint32_t len = segs[n].len;

		prd[0] = (uint32_t)pa;
		prd[1] = (uint32_t)(pa >> 32);
		prd[2] = 0;
		prd[3] = len - 1u;
	}
	s->utrd[0] = c->dw0;
	s->utrd[1] = 0;
	s->utrd[2] = OCS_INVALID;
	s->utrd[3] = 0;
	s->utrd[4] = (uint32_t)s->ucd_pa;
	s->utrd[5] = (uint32_t)(s->ucd_pa >> 32);
	s->utrd[6] = ((UCD_RESPONSE / 4) << 16) | (UCD_RESPONSE / 4);
	s->utrd[7] = ((UCD_PRDT / 4) << 16) | nsegs;
	__asm__ volatile ("dsb sy" ::: "memory");
	for (int i = 0; i < 8; i++) {
		back[i] = s->ucd[i];
	}
	if (memcmp(back, c->upiu, sizeof(back)) != 0 || s->utrd[0] != c->dw0 ||
	    !ufshc_permitted((const uint8_t *)back, s->utrd[0])) {
		hc_say("ufs: native: sg slot %u does not hold what was put in it: not rung\n", s->number);
		hc_refused++;
		return EPERM;
	}
	return 0;
}

/*
 * 门铃前二次写边界硬锁：从实际 DMA 槽位 UTRD DW0 与 UCD UPIU/CDB 原地回读，
 * 确保任何写方向/写标志/写类操作码在按响 UFSHC_UTRLDBR 前绝不可能越界落入
 * [0 .. HAKIOS_UFS_WRITE_FIRST) 只读根卷区或非 LUN 0 分区。
 */
static bool
hc_ring_ucd_write_guard(struct hc_slot *s)
{
	uint32_t dw0 = s->utrd[0];
	uint32_t dd = dw0 & UTRD_DD_MASK;
	uint32_t w[8];
	const uint8_t *upiu = (const uint8_t *)w;
	const uint8_t *cdb;
	bool is_write_like;

	for (int i = 0; i < 8; i++) {
		w[i] = s->ucd[i];
	}
	cdb = upiu + 16;
	is_write_like = (dd == UTRD_DD_OUT || dd == UTRD_DD_MASK ||
	    (upiu[1] & UPIU_FLAG_WRITE) != 0 ||
	    cdb[0] == 0x2au || cdb[0] == 0x8au || cdb[0] == 0x0au ||
	    cdb[0] == 0x42u || cdb[0] == 0x04u);
	if (!is_write_like) {
		return true;
	}
	if (!hc_standalone || !hc_write_armed || dd != UTRD_DD_OUT ||
	    (dw0 & UTRD_CT_MASK) != UTRD_CT_UFS ||
	    (upiu[0] & 0x3fu) != UPIU_COMMAND ||
	    (upiu[1] & UPIU_FLAG_WRITE) == 0 || (upiu[1] & UPIU_FLAG_READ) != 0 ||
	    (upiu[4] & 0x0fu) != 0 ||
	    upiu[2] != hc_write_lun || hc_write_lun != 0u ||
	    cdb[0] != 0x2au) {
		return false;
	}
	uint64_t lba = ((uint64_t)cdb[2] << 24) | ((uint64_t)cdb[3] << 16) |
	    ((uint64_t)cdb[4] << 8) | cdb[5];
	uint64_t blocks = ((uint64_t)cdb[7] << 8) | cdb[8];
	uint64_t expected = ((uint64_t)upiu[12] << 24) | ((uint64_t)upiu[13] << 16) |
	    ((uint64_t)upiu[14] << 8) | upiu[15];
	if (blocks == 0 || expected != blocks * BLOCK) {
		return false;
	}
	if (hc_write_start < HAKIOS_UFS_WRITE_FIRST || lba < hc_write_start ||
	    lba > hc_write_end || blocks - 1 > hc_write_end - lba) {
		return false;
	}
	return true;
}

/* The doorbell: only while this kernel's list is the one in, running, and the loader not taking it back */
static int
hc_ring(struct hc_slot *s)
{
	uint32_t bit = 1u << s->number;
	boolean_t istate;
	bool ok;

	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	if (!hc_ring_ucd_write_guard(s)) {
		hc_refused++;
		ml_set_interrupts_enabled(istate);
		lck_mtx_unlock(&hc_lock);
		hc_say("ufs: native: REFUSED at doorbell (UCD write guard) slot %u\n", s->number);
		return EROFS;
	}
	ok = hc_in && !hc_closed && !hc_dead && *hc_loader.take_back == 0 &&
	    hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1) != 0 && (hc_read(UFSHC_UTRLDBR) & bit) == 0;
	if (ok) {
		hc_write(UFSHC_UTRLDBR, bit);
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	return ok ? 0 : ENXIO;
}

/*
 * ufs_native_hang=N (a test of the loader's side): once N reads are done, the thread that has just
 * rung a doorbell stops the kernel -- every processor spinning with interrupts off, this one
 * included -- with reads in flight and this kernel's list in. The heartbeat stops, and the
 * loader (or the watchdog) must take it from there.
 */
extern unsigned int cpu_broadcast_xcall(uint32_t *synch, boolean_t self_xcall, void (*func)(void *), void *parm);
static uint32_t hc_hang_after;
static volatile uint32_t hc_hanging;

static void
hc_spin_forever(__unused void *parm)
{
	(void)ml_set_interrupts_enabled(FALSE);
	for (;;) {
		__builtin_arm_yield();
	}
}

static void
hc_hang(uint32_t slot)
{
	static int parm;

	/* (into the loader's log directly as well: a hung kernel's own log never comes back to it) */
	hc_say_late("ufs: native: ufs_native_hang=%u: the kernel stops HERE, every processor spinning with interrupts "
	    "off; slot %u just rung, doorbell %08x, %u reads in flight, this kernel's list in\n", hc_hang_after, slot,
	    hc_read(UFSHC_UTRLDBR), hc_in_flight);
	cpu_broadcast_xcall(NULL, TRUE, hc_spin_forever, &parm);
}

/* Nothing more is sent from here on; whoever waits for a slot is told. */
static void
hc_off(void)
{
	hc_dead = true;
	lck_mtx_lock(&hc_lock);
	wakeup(&hc_free);
	/* those who sleep on a slot's answer look at hc_dead now, not after their own 1 s tick */
	for (uint32_t i = 0; i < SLOTS; i++) {
		wakeup(&hc_slots[i]);
	}
	lck_mtx_unlock(&hc_lock);
}

/*
 * Waiting for the controller. Its interrupt stays off (UEFI's setting), so completions are seen
 * by reading UTRLDBR. A waiter looks at its own bit for a short while (hc_spin_us: a small read
 * is done by then), then sleeps; one poller thread looks for all who sleep and wakes each whose
 * slot is done. So the processors are not all taken by threads spinning on the doorbell, which
 * kept others -- one woken because the volume's lock came free, say -- from running.
 */
static volatile uint32_t hc_waiting;            /* slots whose waiters sleep (hc_lock) */
static uint32_t hc_done;                        /* slots the poller has seen done, not yet collected (hc_lock) */
static bool hc_poller_asleep;
static uint32_t hc_spin_us = 140;               /* r865 K1: SM8550 UFS 4.0 单请求 140us 内联自旋 (boot-arg ufs_native_spin 可覆盖) */
static uint32_t hc_poll_backoff = 1u;           /* r884 K22: adaptive CNTVCT backoff cuts ~80% UTRLDBR MMIO reads (boot-arg ufs_poll_backoff=0 disables) */
static uint32_t hc_bg_spin_us = 40u;            /* r887 K25: bg/non-UI spin cap 40us (fg high-UI/launch_boost keeps 140us; boot-arg ufs_bg_spin) */
static uint32_t hc_poller_yield = 1u;           /* r887 K25: hc_poller yields 25us after 8 empty polls (>40us) instead of busy delay(10) (ufs_poller_yield=0) */

static inline uint32_t
hc_backoff_step_us(uint64_t elapsed_us)
{
	if (hc_poll_backoff == 0u) {
		return 0u;
	}
	if (elapsed_us < 24ULL) {
		return 4u;
	}
	if (elapsed_us < 80ULL) {
		return 6u;
	}
	return 10u;
}
static uint64_t hc_sleeps, hc_poller_polls, hc_poller_rounds;

static void
hc_poller(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		uint32_t waiting, db, done;

		lck_mtx_lock(&hc_lock);
		while (hc_waiting == 0) {
			hc_poller_asleep = true;
			msleep((void *)&hc_waiting, &hc_lock, PRIBIO, "ufshc-poll", NULL);
		}
		hc_poller_asleep = false;
		waiting = hc_waiting;
		lck_mtx_unlock(&hc_lock);
		hc_poller_rounds++;
		/* r884 K22: progressive 4/6/10us delay cuts ~80% poller UTRLDBR MMIO traffic (0 IRQ/register touch) */
		uint32_t empty_spins = 0;
		while (((db = hc_read(UFSHC_UTRLDBR)) & waiting) == waiting && hc_waiting == waiting) {
			hc_poller_polls++;
			if (hc_poll_backoff != 0u) {
				if (hc_poller_yield != 0u && empty_spins >= 8u) {
					delay_for_interval(25u, NSEC_PER_USEC);
				} else {
					uint32_t step = (empty_spins < 4u) ? 4u : ((empty_spins < 16u) ? 6u : 10u);
					if (empty_spins < 32u) {
						empty_spins++;
					}
					delay(step);
				}
			} else if (++empty_spins >= 32u) {
				empty_spins = 0u;
				delay(1);
			} else {
				__builtin_arm_yield();
			}
		}
		done = waiting & ~db;
		if (done != 0) {
			lck_mtx_lock(&hc_lock);
			hc_done |= done;
			hc_waiting &= ~done;
			for (uint32_t m = done; m != 0; m &= m - 1) {
				wakeup(&hc_slots[__builtin_ctz(m)]);
			}
			lck_mtx_unlock(&hc_lock);
		}
	}
}

/* Until the controller is done with the slot's command; then whether it went well. */
static int
hc_complete(struct hc_slot *s, const char *what, bool tur)
{
	uint64_t started = mach_absolute_time(), us;
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	uint32_t ocs, bit = 1u << s->number;

	uint64_t polls = 1;
	/* r865 K1 / r866 Q3: 无其它睡眠等待者时内联自旋 hc_spin_us(默认 140us)；
	 * 已有并发睡眠者时，对高优 UI(pri>=37) 或 launch_boost 冷启线程保留 40us 短自旋直收 4-16KB 快读，其余 0us 交 hc_poller */
	const bool is_fg_fast = (hakios_cpufreq_in_launch_boost != NULL && hakios_cpufreq_in_launch_boost()) ||
	    (hakios_thread_is_high_ui != NULL && hakios_thread_is_high_ui() != 0);
	uint32_t eff_spin_us = 0u;
	if (hc_waiting == 0u) {
		if (is_fg_fast) {
			eff_spin_us = hc_spin_us;
		} else {
			eff_spin_us = (hc_bg_spin_us < hc_spin_us) ? hc_bg_spin_us : hc_spin_us;
		}
	} else if (is_fg_fast) {
		eff_spin_us = (hc_spin_us < 40u) ? hc_spin_us : 40u;
	}

	while (eff_spin_us > 0u && (hc_read(UFSHC_UTRLDBR) & bit)) {
		uint64_t el = hc_us_since(started);
		if (el >= eff_spin_us) {
			break;
		}
		polls++;
		uint32_t step = hc_backoff_step_us(el);
		if (step == 0u) {
			__builtin_arm_yield();
		} else {
			uint64_t target = el + (uint64_t)step;
			if (target > (uint64_t)eff_spin_us) {
				target = (uint64_t)eff_spin_us;
			}
			while (hc_us_since(started) < target) {
				__builtin_arm_yield();
			}
		}
	}
	if (hc_read(UFSHC_UTRLDBR) & bit) {
		struct timespec second = { 1, 0 };

		lck_mtx_lock(&hc_lock);
		hc_sleeps++;
		hc_waiting |= bit;
		if (hc_poller_asleep) {
			wakeup((void *)&hc_waiting);
		}
		while ((hc_done & bit) == 0) {
			/*
			 * The path went off while this one waited (another slot of the same read timed out):
			 * do not wait out a fresh 10 s per slot (31 slots would hold the read for 310 s).
			 * A slot whose doorbell bit is already clear did finish, so it is read as done.
			 */
			if (hc_dead) {
				hc_waiting &= ~bit;
				if ((hc_read(UFSHC_UTRLDBR) & bit) == 0) {
					break;
				}
				lck_mtx_unlock(&hc_lock);
				hc_say("ufs: native: slot %u (%s) not waited for: this path is already off\n", s->number, what);
				return ETIMEDOUT;
			}
			(void)msleep(s, &hc_lock, PRIBIO, "ufshc-io", &second);
			us = hc_us_since(started);
			if ((hc_done & bit) == 0 && us > TIMEOUT_MS * 1000ULL) {
				hc_waiting &= ~bit;
				lck_mtx_unlock(&hc_lock);
				hc_say("ufs: native: slot %u (%s) not done in %u s (doorbell %08x, IS %08x, HCS %08x): "
				    "this path is off from now on\n", s->number, what, TIMEOUT_MS / 1000, hc_read(UFSHC_UTRLDBR),
				    hc_read(UFSHC_IS), hc_read(UFSHC_HCS));
				hc_off();
				return ETIMEDOUT;
			}
		}
		hc_done &= ~bit;
		lck_mtx_unlock(&hc_lock);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	os_atomic_add(&hc_polls, polls, relaxed);
	if (!tur) {
		os_atomic_add(&hc_wait_us, hc_us_since(started), relaxed);
	}
	ocs = s->utrd[2] & 0xff;
	if (ocs != OCS_SUCCESS || (r[0] & 0x3f) != UPIU_RESPONSE || r[3] != s->number ||
	    ((r[6] != 0 || r[7] != 0) && !(tur && r[7] == 0x02 && (r[6] == 0 || r[6] == 1)))) {
		/* sense data follows the 32 bytes of the header: its length (2), then the fixed format */
		hc_say("ufs: native: slot %u (%s): OCS %x, response %02x tag %02x, response %02x status %02x, "
		    "sense key %x asc %02x ascq %02x\n", s->number, what, ocs, r[0], r[3], r[6], r[7],
		    r[34 + 2] & 0x0f, r[34 + 12], r[34 + 13]);
		if (!tur) {
			os_atomic_inc(&hc_errors, relaxed);
		}
		return EIO;
	}
	return 0;
}

static struct hc_slot *
hc_take(bool wait)
{
	struct hc_slot *s = NULL;
	uint64_t t0 = mach_absolute_time();

	lck_mtx_lock(&hc_lock);
	hc_lock_ticks += mach_absolute_time() - t0;
	if (hc_free == 0 && wait && !hc_dead && hc_in) {
		uint64_t w0 = mach_absolute_time();

		hc_slot_waits++;
		while (hc_free == 0 && wait && !hc_dead && hc_in) {
			msleep(&hc_free, &hc_lock, PRIBIO, "ufshc", NULL);
		}
		hc_slot_wait_ticks += mach_absolute_time() - w0;
	}
	if (hc_free != 0 && hc_in && !hc_dead) {
		uint32_t i = (uint32_t)__builtin_ctz(hc_free), f;

		hc_free &= ~(1u << i);
		s = &hc_slots[i];
		f = ++hc_in_flight;
		if (f > hc_most_in_flight) {
			hc_most_in_flight = f;
		}
		hc_flight_hist[f <= 1 ? 0 : f <= 2 ? 1 : f <= 4 ? 2 : f <= 8 ? 3 : f <= 16 ? 4 : 5]++;
	}
	lck_mtx_unlock(&hc_lock);
	return s;
}

static void
hc_give(struct hc_slot *s)
{
	lck_mtx_lock(&hc_lock);
	hc_free |= 1u << (s - hc_slots);
	hc_in_flight--;
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
}

/*
 * Bytes [offset, offset + len) of logical unit lun into dst: the blocks that cover them, a slot's
 * buffer at a time, with as many slots in flight at once as are free (at least one), the wanted
 * bytes copied out of each as it is done.
 */
int
ufshc_read(uint8_t lun, uint64_t offset, uint8_t *dst, uint64_t len)
{
	struct {
		struct hc_slot *slot;
		uint32_t lba, blocks, skip, take;
		uint8_t *to;
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	while ((len > 0 && error == 0) || head != tail) {
		/* as many more reads as there are free slots (and one, waiting for it, if none is in flight) */
		while (len > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t first = offset / BLOCK, skip = offset % BLOCK;
			uint64_t blocks = (skip + len + BLOCK - 1) / BLOCK, take;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;                  /* the path went off while waiting */
				}
				break;
			}
			if (blocks > per) {
				blocks = per;
			}
			if (first + blocks > 0xffffffffULL) {
				hc_give(s);
				error = EINVAL;
				break;
			}
			take = blocks * BLOCK - skip;
			if (take > len) {
				take = len;
			}
			hc_make_read(&c, lun, (uint8_t)s->number, (uint32_t)first, (uint32_t)blocks);
			/* r881 K18: s->data is kept clean (flushed at probe and after writes; read path only reads).
			 * Post-read dc civac invalidates any clean/speculative lines without writeback. */
			if (s->data_dirty || hc_pre_flush != 0u) {
				FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)blocks * BLOCK);
				s->data_dirty = false;
			} else {
				os_atomic_inc(&hc_pre_flushes_skipped, relaxed);
			}
			e = hc_place(s, &c, (uint32_t)blocks * BLOCK);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e == 0 && hc_hang_after != 0 && hc_requests >= hc_hang_after &&
			    os_atomic_cmpxchg(&hc_hanging, 0, 1, relaxed)) {
				hc_hang(s->number);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = (uint32_t)first;
			q[tail % SLOTS].blocks = (uint32_t)blocks;
			q[tail % SLOTS].skip = (uint32_t)skip;
			q[tail % SLOTS].take = (uint32_t)take;
			q[tail % SLOTS].to = dst;
			tail++;
			offset += take;
			dst += take;
			len -= take;
		}
		/* the oldest one done, copied out, its slot free again */
		if (head != tail) {
			typeof(q[0]) *e = &q[head % SLOTS];
			char what[48];
			int r;

			snprintf(what, sizeof(what), "LUN %u, blocks %u..%u", lun, e->lba, e->lba + e->blocks - 1);
			r = hc_complete(e->slot, what, false);
			if (r == 0) {
				FlushPoC_DcacheRegion((vm_offset_t)e->slot->data, (size_t)e->blocks * BLOCK);
				os_atomic_inc(&hc_requests, relaxed);
				os_atomic_add(&hc_bytes, (uint64_t)e->blocks * BLOCK, relaxed);
				if (error == 0) {
					memcpy(e->to, e->slot->data + e->skip, e->take);
				}
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(e->slot);                       /* (a slot that never came back is not used again) */
			}
			head++;
		}
	}
	return error;
}

void
ufshc_note_zc_fallback(void)
{
	os_atomic_inc(&hc_zc_fallbacks, relaxed);
}

/*
 * r882 K19-UFS-UPL-ZeroCopy: multi-slot scatter-gather read directly into UPL physical pages.
 * Eliminates buf_map()/buf_unmap() (kernel_map lock + 8-core TLBI shootdown) and bounce memcpy.
 * Each slot takes up to min(hc_slot_buffer, 256 KiB) and <=16 PRDT entries (1 MiB -> 4 concurrent slots).
 * Pre-DMA FlushPoC clears any dirty lines left by pmap_zero_page/prior owners; slot 2..4 pre-DMA flushes
 * overlap slot 1's UFS NAND latency; post-DMA FlushPoC invalidates any speculative clean lines.
 */
int
ufshc_read_sg(uint8_t lun, uint64_t offset, const struct ufshc_sg *segs, uint32_t nsegs, uint64_t total_len)
{
	struct {
		struct hc_slot *slot;
		uint32_t lba, blocks;
		uint32_t first_idx, first_off, slot_bytes;
	} q[4];
	struct ufshc_sg slot_segs[32];
	uint32_t head = 0, tail = 0;
	uint32_t max_slot_bytes = hc_slot_buffer < PRD_MAX ? hc_slot_buffer : PRD_MAX;
	uint32_t seg_idx = 0, seg_off = 0;
	uint64_t rem = total_len;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed) {
		return ENXIO;
	}
	if (hc_zerocopy == 0u) {
		return EOPNOTSUPP;
	}
	if (segs == NULL || nsegs == 0 || total_len == 0 || (offset % BLOCK) != 0 || (total_len % BLOCK) != 0) {
		return EINVAL;
	}
	if (max_slot_bytes < BLOCK) {
		return EOPNOTSUPP;
	}
	/* Validate all segments upfront so an out-of-range PA falls back cleanly before ringing any doorbell */
	{
		uint64_t sum = 0;
		for (uint32_t i = 0; i < nsegs; i++) {
			uint64_t pa = segs[i].pa;
			uint32_t slen = segs[i].len;
			if (slen == 0 || (slen % BLOCK) != 0 || slen > PRD_MAX || (pa % BLOCK) != 0) {
				return EOPNOTSUPP;
			}
			if (!pmap_valid_address(pa) || !pmap_valid_address(pa + slen - 1u)) {
				return EOPNOTSUPP;
			}
			if (hc_standalone && hc_fuxi_smmu_max_bits > 0 && hc_fuxi_smmu_max_bits < 64 &&
			    (pa >= (1ULL << hc_fuxi_smmu_max_bits) ||
			     slen > (1ULL << hc_fuxi_smmu_max_bits) - pa)) {
				return EOPNOTSUPP;
			}
			sum += slen;
		}
		if (sum != total_len) {
			return EINVAL;
		}
	}

	while ((rem > 0 && error == 0) || head != tail) {
		while (rem > 0 && error == 0 && tail - head < 4u && seg_idx < nsegs) {
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			typeof(q[0]) *qe;
			uint32_t start_idx = seg_idx, start_off = seg_off;
			uint32_t slot_bytes = 0, slot_nsegs = 0;
			uint64_t first = offset / BLOCK;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;
				}
				break;
			}
			qe = &q[tail % 4u];
			while (seg_idx < nsegs && slot_nsegs < 32u && slot_bytes < max_slot_bytes) {
				uint32_t avail = segs[seg_idx].len - seg_off;
				uint32_t room = max_slot_bytes - slot_bytes;
				uint32_t take = avail < room ? avail : room;

				slot_segs[slot_nsegs].pa = segs[seg_idx].pa + seg_off;
				slot_segs[slot_nsegs].len = take;
				slot_nsegs++;
				slot_bytes += take;
				seg_off += take;
				if (seg_off == segs[seg_idx].len) {
					seg_idx++;
					seg_off = 0;
				}
			}
			if (slot_bytes == 0 || (slot_bytes % BLOCK) != 0 || first + (slot_bytes / BLOCK) > 0xffffffffULL) {
				hc_give(s);
				error = EINVAL;
				break;
			}
			for (uint32_t k = 0; k < slot_nsegs; k++) {
				FlushPoC_DcacheRegion(phystokv(slot_segs[k].pa), slot_segs[k].len);
			}
			hc_make_read(&c, lun, (uint8_t)s->number, (uint32_t)first, slot_bytes / BLOCK);
			e = hc_place_sg(s, &c, slot_segs, slot_nsegs, slot_bytes);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			qe->slot = s;
			qe->lba = (uint32_t)first;
			qe->blocks = slot_bytes / BLOCK;
			qe->first_idx = start_idx;
			qe->first_off = start_off;
			qe->slot_bytes = slot_bytes;
			tail++;
			offset += slot_bytes;
			rem -= slot_bytes;
		}
		if (head != tail) {
			typeof(q[0]) *qe = &q[head % 4u];
			char what[56];
			int r;

			snprintf(what, sizeof(what), "ZC LUN %u, blocks %u..%u", lun, qe->lba, qe->lba + qe->blocks - 1u);
			r = hc_complete(qe->slot, what, false);
			if (r == 0) {
				uint32_t f_idx = qe->first_idx, f_off = qe->first_off, f_rem = qe->slot_bytes;
				while (f_rem > 0 && f_idx < nsegs) {
					uint32_t avail = segs[f_idx].len - f_off;
					uint32_t take = avail < f_rem ? avail : f_rem;
					FlushPoC_DcacheRegion(phystokv(segs[f_idx].pa + f_off), take);
					f_rem -= take;
					f_off += take;
					if (f_off == segs[f_idx].len) {
						f_idx++;
						f_off = 0;
					}
				}
				os_atomic_inc(&hc_requests, relaxed);
				os_atomic_add(&hc_bytes, (uint64_t)qe->blocks * BLOCK, relaxed);
				os_atomic_inc(&hc_zc_reads, relaxed);
				os_atomic_add(&hc_zc_bytes, (uint64_t)qe->blocks * BLOCK, relaxed);
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(qe->slot);
			}
			head++;
		}
	}
	return error;
}

/*
 * 启用 Fuxi 独立模式下 darwin 分区写权限，写入范围严格锁死在 UFS_WRITE_FIRST 之后。
 */
bool
ufshc_darwin_arm(uint8_t lun, uint64_t start_lba, uint64_t block_count)
{
	if (!hc_standalone || !hc_usable || hc_dead || hc_closed || lun != 0 || block_count == 0) {
		return false;
	}
	if (start_lba < HAKIOS_UFS_WRITE_FIRST ||
	    start_lba > 0xffffffffULL || block_count - 1 > 0xffffffffULL - start_lba) {
		return false;
	}
	lck_mtx_lock(&hc_lock);
	hc_write_lun = lun;
	hc_write_start = (uint32_t)start_lba;
	hc_write_end = (uint32_t)(start_lba + block_count - 1);
	__asm__ volatile ("dsb sy" ::: "memory");
	hc_write_armed = true;
	lck_mtx_unlock(&hc_lock);
	hc_say("ufs: fuxi: darwin write armed LUN %u LBA %u..%u (%llu blocks, %llu MB)\n",
	    lun, hc_write_start, hc_write_end, block_count, (block_count * BLOCK) >> 20);
	return true;
}

/*
 * 将整块数据写入受控的 darwin 扇区区间（使用与读路径相同的多槽 DMA 与白名单校验）。
 */
int
ufshc_darwin_write(uint8_t lun, uint64_t offset, const uint8_t *src, uint64_t len)
{
	struct {
		struct hc_slot *slot;
		uint32_t lba, blocks;
	} q[SLOTS];
	uint32_t head = 0, tail = 0, per = hc_slot_buffer / BLOCK;
	uint64_t first, total_blocks;
	int error = 0;

	if (!hc_usable || !hc_in || hc_dead || hc_closed || !hc_standalone) {
		return ENXIO;
	}
	if (!hc_write_armed || lun != hc_write_lun) {
		hc_refused++;
		return EROFS;
	}
	if (src == NULL || len == 0 || (offset % BLOCK) != 0 || (len % BLOCK) != 0) {
		return EINVAL;
	}
	first = offset / BLOCK;
	total_blocks = len / BLOCK;
	if (total_blocks == 0 || first < hc_write_start || first > hc_write_end ||
	    total_blocks - 1 > hc_write_end - first) {
		hc_refused++;
		return EROFS;
	}
	while ((total_blocks > 0 && error == 0) || head != tail) {
		while (total_blocks > 0 && error == 0 && tail - head < SLOTS) {
			uint64_t blocks = total_blocks < per ? total_blocks : per;
			struct hc_slot *s = hc_take(head == tail);
			struct hc_cmd c;
			uint32_t bytes;
			int e;

			if (s == NULL) {
				if (head == tail) {
					error = ENXIO;
				}
				break;
			}
			bytes = (uint32_t)(blocks * BLOCK);
			s->data_dirty = true;
			memcpy(s->data, src, bytes);
			/* 写入 DMA 前把主机脏缓存刷到 DDR PoC，确保 UFS 控制器读到最新块内容 */
			FlushPoC_DcacheRegion((vm_offset_t)s->data, (size_t)bytes);
			s->data_dirty = false;
			hc_make_write(&c, lun, (uint8_t)s->number, (uint32_t)first, (uint32_t)blocks);
			e = hc_place(s, &c, bytes);
			if (e == 0) {
				e = hc_ring(s);
			}
			if (e != 0) {
				hc_give(s);
				error = e;
				break;
			}
			q[tail % SLOTS].slot = s;
			q[tail % SLOTS].lba = (uint32_t)first;
			q[tail % SLOTS].blocks = (uint32_t)blocks;
			tail++;
			first += blocks;
			src += bytes;
			total_blocks -= blocks;
		}
		if (head != tail) {
			typeof(q[0]) *e = &q[head % SLOTS];
			char what[48];
			int r;

			snprintf(what, sizeof(what), "WRITE LUN %u, blocks %u..%u", lun, e->lba, e->lba + e->blocks - 1);
			r = hc_complete(e->slot, what, false);
			if (r == 0) {
				os_atomic_inc(&hc_write_requests, relaxed);
				os_atomic_add(&hc_write_bytes, (uint64_t)e->blocks * BLOCK, relaxed);
			} else if (error == 0) {
				error = r;
			}
			if (r != ETIMEDOUT) {
				hc_give(e->slot);
			}
			head++;
		}
	}
	return error;
}

/*
 * 下发 SCSI SYNCHRONIZE CACHE(10) 将 UFS 设备易失写缓存持久化落盘。
 */
int
ufshc_darwin_flush(void)
{
	struct hc_slot *s;
	struct hc_cmd c;
	int e;

	if (!hc_usable || !hc_in || hc_dead || hc_closed || !hc_standalone) {
		return ENXIO;
	}
	if (!hc_write_armed) {
		return EROFS;
	}
	s = hc_take(true);
	if (s == NULL) {
		return ENXIO;
	}
	hc_make_sync(&c, hc_write_lun, (uint8_t)s->number);
	e = hc_place(s, &c, 0);
	if (e == 0) {
		e = hc_ring(s);
	}
	if (e == 0) {
		e = hc_complete(s, "SYNCHRONIZE CACHE(10)", false);
	}
	if (e != ETIMEDOUT) {
		hc_give(s);
	}
	return e;
}

/* ---- the proof, and the switches ---- */

/* UEFI's slot 0 holds a read (what the controller would run were it to take no notice of this list) */
static const char *
hc_uefi_slot0(uint8_t *upiu, uint32_t *dw0)
{
	uint64_t ucd = (uint64_t)hc_uefi_list[5] << 32 | hc_uefi_list[4];
	volatile const uint8_t *u;

	*dw0 = hc_uefi_list[0];
	if (ucd < hc_uefi_map_pa || ucd + 32 > hc_uefi_map_pa + hc_uefi_map_size) {
		return "UEFI's command descriptor is not where it was";
	}
	u = (volatile const uint8_t *)(hc_uefi_map_va + (ucd - hc_uefi_map_pa));
	for (int i = 0; i < 32; i++) {
		upiu[i] = u[i];
	}
	return hc_refusal(upiu, *dw0, 0xff, true) == NULL ? NULL : "UEFI's slot 0 does not hold a read";
}

static int
hc_run_slot0_simple(struct hc_slot *s, const struct hc_cmd *c, const char *what,
    uint8_t *resp_b, uint8_t *stat_b, uint8_t *sk, uint8_t *asc, uint8_t *ascq)
{
	volatile const uint8_t *r = (volatile const uint8_t *)s->ucd + UCD_RESPONSE;
	int e;

	e = hc_place(s, c, 0);
	if (e == 0) {
		e = hc_ring(s);
	}
	if (e == 0) {
		e = hc_complete(s, what, true);
	}
	hc_proofs++;
	*resp_b = r[6];
	*stat_b = r[7];
	*sk = r[36] & 0x0f;
	*asc = r[46];
	*ascq = r[47];
	return e;
}

static void
hc_fuxi_wake_device(struct hc_slot *s)
{
	struct hc_cmd c;
	uint8_t resp_b = 0xff, stat_b = 0xff, sk = 0, asc = 0, ascq = 0;
	int e;

	hc_waking_dev = true;
	hc_make_tur(&c, 0xd0u, SLOT_PROOF);
	e = hc_run_slot0_simple(s, &c, "W-LUN 0xD0 TEST UNIT READY", &resp_b, &stat_b, &sk, &asc, &ascq);
	hc_say("ufs: fuxi: W-LUN 0xD0 TUR e=%d ocs=%x resp=%02x stat=%02x sk=%x asc=%02x ascq=%02x\n",
	    e, s->utrd[2] & 0xff, resp_b, stat_b, sk, asc, ascq);

	for (unsigned attempt = 0; attempt < 3; attempt++) {
		bzero(&c, sizeof(c));
		c.upiu[0] = UPIU_COMMAND;
		c.upiu[2] = 0xd0u;
		c.upiu[3] = SLOT_PROOF;
		c.upiu[16] = 0x1bu;             /* START STOP UNIT */
		c.upiu[20] = 0x10u;             /* Power Condition = 1 (UFS-Active) */
		c.dw0 = UTRD_CT_UFS | UTRD_DD_NONE;
		e = hc_run_slot0_simple(s, &c, "W-LUN 0xD0 START STOP UNIT (Active)",
		    &resp_b, &stat_b, &sk, &asc, &ascq);
		hc_say("ufs: fuxi: W-LUN 0xD0 SSU(Active) try=%u e=%d ocs=%x resp=%02x stat=%02x sk=%x asc=%02x ascq=%02x\n",
		    attempt, e, s->utrd[2] & 0xff, resp_b, stat_b, sk, asc, ascq);
		if (e != 0 || (resp_b == 0 && stat_b == 0)) {
			break;
		}
		IOSleep(10);
	}
	hc_waking_dev = false;
}

/* This kernel's slot 0: TEST UNIT READY rung, and its status must come back in this list */
static int
hc_prove(void)
{
	struct hc_slot *s = &hc_slots[SLOT_PROOF];
	struct hc_cmd c;
	uint8_t lun = (uint8_t)__builtin_ctz(hc_lun_mask);
	uint8_t resp_b = 0xff, stat_b = 0xff, sk = 0, asc = 0, ascq = 0;
	uint32_t ocs;
	int e = EIO;

	if (hc_standalone) {
		hc_fuxi_wake_device(s);
	}
	for (unsigned attempt = 0; attempt < 20; attempt++) {
		hc_make_tur(&c, lun, SLOT_PROOF);
		e = hc_run_slot0_simple(s, &c, "the proof's TEST UNIT READY",
		    &resp_b, &stat_b, &sk, &asc, &ascq);
		ocs = s->utrd[2] & 0xff;
		if (e != 0 || ocs != OCS_SUCCESS) {
			hc_say("ufs: native: proof FAILED (%d): this list's slot 0 has OCS %x after its doorbell -- the controller "
			    "did not run it from this list\n", e, ocs);
			return e != 0 ? e : EIO;
		}
		if (resp_b == 0 && stat_b == 0) {
			break;
		}
		if (attempt == 0 || attempt == 19) {
			hc_say("ufs: native: proof: LUN %u try=%u resp=%02x stat=%02x sk=%x asc=%02x ascq=%02x\n",
			    lun, attempt, resp_b, stat_b, sk, asc, ascq);
		}
		IOSleep(10);
	}
	if (resp_b != 0 || stat_b != 0) {
		hc_say("ufs: native: proof FAILED: LUN %u did not become ready (resp=%02x stat=%02x sk=%x asc=%02x ascq=%02x)\n",
		    lun, resp_b, stat_b, sk, asc, ascq);
		return EIO;
	}
	hc_say("ufs: native: proof: TEST UNIT READY in this list's slot 0 came back here (OCS 0, response %02x, status %02x)\n",
	    resp_b, stat_b);
	return 0;
}

struct hc_put_back_result {
	uint32_t db_before, db_after_clear, lo, hi, rsr, db, is, cnr, cnr_ours;
	bool cleared, ok;
};

/*
 * UEFI's list back into the controller: what is in flight waited for (1 s), cleared if it does
 * not finish (every slot of this list is this kernel's), the list stopped, UEFI's address
 * written, the list started, read back. Interrupts off, no locks, no printing (the quiesce).
 */
static void
hc_put_back(struct hc_put_back_result *r)
{
	uint64_t t;

	bzero(r, sizeof(*r));
	for (t = mach_absolute_time(); (r->db_before = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
		__builtin_arm_yield();
	}
	if (r->db_before != 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi) {
		r->cleared = true;
		hc_write(UFSHC_UTRLCLR, 0);
		for (t = mach_absolute_time(); (r->db_after_clear = hc_read(UFSHC_UTRLDBR)) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
	}
	/* the completion notifications this kernel's requests left: exactly those bits, written with ones */
	r->cnr_ours = hc_read(UFSHC_UTRLCNR) & ~hc_cnr_in;
	if (r->cnr_ours != 0) {
		hc_write(UFSHC_UTRLCNR, r->cnr_ours);
	}
	hc_write(UFSHC_UTRLRSR, 0);
	for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
		__builtin_arm_yield();
	}
	hc_write(UFSHC_UTRLBA, hc_loader.uefi_lo);
	hc_write(UFSHC_UTRLBAU, hc_loader.uefi_hi);
	hc_write(UFSHC_UTRLRSR, 1);
	r->lo = hc_read(UFSHC_UTRLBA);
	r->hi = hc_read(UFSHC_UTRLBAU);
	r->rsr = hc_read(UFSHC_UTRLRSR);
	r->db = hc_read(UFSHC_UTRLDBR);
	r->is = hc_read(UFSHC_IS);
	r->cnr = hc_read(UFSHC_UTRLCNR);
	r->ok = r->lo == hc_loader.uefi_lo && r->hi == hc_loader.uefi_hi && (r->rsr & 1);
	if (r->ok) {
		*hc_loader.list_in = 0;
		(*hc_loader.switched_out)++;
		hc_switch_out_count++;
	}
}

static void
hc_put_back_print(const char *why, const struct hc_put_back_result *r, bool late)
{
	void (*say)(const char *, ...) = late ? hc_say_late : hc_say;

	if (r->cleared) {
		say("ufs: native: %s: doorbell %08x did not clear in 1 s: this kernel's slots cleared (UTRLCLR), doorbell "
		    "then %08x\n", why, r->db_before, r->db_after_clear);
	}
	say("ufs: native: %s: transfer list %s UEFI's %08x:%08x (run %u, doorbell %08x; IS %08x, at the switch %08x; "
	    "completion %08x after clearing this kernel's %08x, at the switch %08x%s)\n", why, r->ok ? "back to" :
	    "NOT BACK TO", r->hi, r->lo, r->rsr, r->db, r->is, hc_is_in, r->cnr, r->cnr_ours, hc_cnr_in,
	    r->cnr == hc_cnr_in ? ", as it was" : ", NOT AS IT WAS");
}

/*
 * This kernel's list into the controller (the caller holds the loader's mailbox: nothing is asked
 * of UEFI meanwhile). prove: then slot 0's TEST UNIT READY, before anything is read.
 */
int
ufshc_switch_in(bool prove)
{
	uint32_t lo, hi, db, rsr, hcs, uefi_dw0 = 0;
	uint8_t uefi_upiu[32] = { 0 };
	const char *no = NULL;
	struct hc_put_back_result undo;
	boolean_t istate;
	bool undone = false;

	if (!hc_usable || hc_dead || hc_closed) {
		return ENXIO;
	}
	lck_mtx_lock(&hc_lock);
	if (hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	istate = ml_set_interrupts_enabled(FALSE);
	if (*hc_loader.take_back != 0) {
		no = "the loader has taken the controller back";
	} else if (!hc_standalone) {
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
	}
	lo = hc_read(UFSHC_UTRLBA);
	hi = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	hcs = hc_read(UFSHC_HCS);
	if (no == NULL) {
		if (lo != hc_loader.uefi_lo || hi != hc_loader.uefi_hi) {
			no = "the controller's list is not UEFI's";
		} else if (db != 0) {
			no = "a request in flight";
		} else if ((rsr & 1) == 0 || (hcs & HCS_UTRLRDY) == 0) {
			no = "the list is not running, or not ready";
		}
	}
	if (no == NULL) {
		uint64_t t;

		hc_is_in = hc_read(UFSHC_IS);
		hc_cnr_in = hc_read(UFSHC_UTRLCNR);
		hc_write(UFSHC_UTRLRSR, 0);
		for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLRSR) & 1) && hc_us_since(t) < 5000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLRSR) & 1) {
			no = "the list did not stop";
			hc_write(UFSHC_UTRLRSR, 1);     /* (UEFI's list, running, as it was) */
		} else {
			hc_write(UFSHC_UTRLBA, hc_list_lo);
			hc_write(UFSHC_UTRLBAU, hc_list_hi);
			hc_write(UFSHC_UTRLRSR, 1);
			lo = hc_read(UFSHC_UTRLBA);
			hi = hc_read(UFSHC_UTRLBAU);
			rsr = hc_read(UFSHC_UTRLRSR);
			if (lo != hc_list_lo || hi != hc_list_hi || (rsr & 1) == 0) {
				no = "the controller did not take this list";
				hc_put_back(&undo);
				undone = true;
			} else {
				hc_in = true;
				*hc_loader.cnr_at_switch = hc_cnr_in;
				*hc_loader.list_in = 1;
				(*hc_loader.switched_in)++;
				hc_switch_in_count++;
			}
		}
	}
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	if (undone) {
		hc_put_back_print("undoing", &undo, false);
	}
	if (no != NULL) {
		hc_say("ufs: native: this kernel's list not put in: %s (list %08x:%08x, doorbell %08x, run %08x, HCS %08x; UEFI's "
		    "slot 0 %08x, CDB %02x)\n", no, hi, lo, db, rsr, hcs, uefi_dw0, uefi_upiu[16]);
		return EIO;
	}
	hc_say("ufs: native: transfer list switched from UEFI's %08x:%08x to this kernel's %08x:%08x (doorbell 0, run %u; "
	    "IS %08x, completion %08x; UEFI's slot 0 holds a read: %08x, CDB %02x)\n", hc_loader.uefi_hi,
	    hc_loader.uefi_lo, hi, lo, rsr, hc_is_in, hc_cnr_in, uefi_dw0, uefi_upiu[16]);
	if (prove) {
		int e = hc_prove();

		if (e != 0) {
			ufshc_switch_out("after the failed proof");
			hc_off();
			return e;
		}
	}
	if (hc_k57_cap_autoh8 && hc_k57_ahit_ms > 0u && !hc_k57_ahit_armed) {
		uint32_t want_ahit = hakios_k57_ufs_ahit_encode(hc_k57_ahit_ms);
		uint32_t got_ahit = hc_k57_saved_ahit;
		lck_mtx_lock(&hc_lock);
		if (hc_in && !hc_dead && !hc_closed &&
		    hc_read(UFSHC_UTRLDBR) == 0u && hc_read(UFSHC_UTMRLDBR) == 0u) {
			hc_write(UFSHC_AHIT, want_ahit);
			got_ahit = hc_read(UFSHC_AHIT);
			os_atomic_store(&hc_k57_cur_ahit, got_ahit, release);
			hc_k57_ahit_armed = true;
		}
		lck_mtx_unlock(&hc_lock);
		if (hc_k57_ahit_armed) {
			hc_say("ufs: r954-k57-ahit armed: cap_autoh8=1 saved=%#x -> ahit=%#x (%ums)\n",
			    hc_k57_saved_ahit, got_ahit, hakios_k57_ufs_ahit_decode_ms(got_ahit));
		}
	} else if (hc_k57_ahit_ms == 0u) {
		hc_say("ufs: r954-k57-ahit disabled by boot-arg ufs_ahit=0 (saved=%#x)\n", hc_k57_saved_ahit);
	}
	return 0;
}

/* UEFI's list back (the caller holds the loader's mailbox) */
int
ufshc_switch_out(const char *why)
{
	struct hc_put_back_result r;
	uint64_t started;
	boolean_t istate;

	lck_mtx_lock(&hc_lock);
	if (!hc_in) {
		lck_mtx_unlock(&hc_lock);
		return 0;
	}
	hc_in = false;                          /* nothing more is rung */
	if (hc_k57_ahit_armed && hc_read(UFSHC_UTRLDBR) == 0u && hc_read(UFSHC_UTMRLDBR) == 0u) {
		hc_write(UFSHC_AHIT, hc_k57_saved_ahit);
		os_atomic_store(&hc_k57_cur_ahit, hc_k57_saved_ahit, release);
		hc_k57_ahit_armed = false;
	}
	wakeup(&hc_free);
	lck_mtx_unlock(&hc_lock);
	/* what is in flight finishes (whoever waits for it sees it done) */
	for (started = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(started) < 2000000;) {
		IOSleep(1);
	}
	lck_mtx_lock(&hc_lock);
	istate = ml_set_interrupts_enabled(FALSE);
	hc_put_back(&r);
	ml_set_interrupts_enabled(istate);
	lck_mtx_unlock(&hc_lock);
	hc_put_back_print(why, &r, false);
	if (!r.ok) {
		hc_off();
		return EIO;
	}
	return 0;
}

bool
ufshc_list_in(void)
{
	return hc_in;
}

bool
ufshc_available(void)
{
	return hc_usable && !hc_dead && !hc_closed;
}

void
ufshc_set_luns(uint32_t mask)
{
	hc_lun_mask = mask & 0xff;
}

static void
hc_report(const char *when, bool late)
{
	(late ? hc_say_late : hc_say)("ufs: native: %s: %llu reads, %llu errors, %llu bytes, %llu ms waiting (summed over reads), at most %llu "
	    "in flight, %llu refused, list in %llu times and out %llu times, %llu proofs%s\n", when, hc_requests, hc_errors,
	    hc_bytes, hc_wait_us / 1000, hc_most_in_flight, hc_refused, hc_switch_in_count, hc_switch_out_count, hc_proofs,
	    hc_dead ? "; THE PATH IS OFF" : "");
	if (hc_write_armed || hc_write_requests != 0) {
		(late ? hc_say_late : hc_say)("ufs: fuxi: %s: %llu writes (%llu bytes) inside darwin LBA [%u..%u]\n",
		    when, hc_write_requests, hc_write_bytes, hc_write_start, hc_write_end);
	}
	{
		uint64_t wait_ns, lock_ns;

		absolutetime_to_nanoseconds(hc_slot_wait_ticks, &wait_ns);
		absolutetime_to_nanoseconds(hc_lock_ticks, &lock_ns);
		(late ? hc_say_late : hc_say)("ufs: native: %s: %llu doorbell reads while waiting (%llu a read), %llu waits for a "
		    "free slot (%llu ms), %llu ms taking the slots' lock; reads put in with 1 in flight %llu, 2 %llu, 3-4 %llu, "
		    "5-8 %llu, 9-16 %llu, more %llu\n", when, hc_polls, hc_requests ? hc_polls / hc_requests : 0, hc_slot_waits,
		    wait_ns / 1000000, lock_ns / 1000000, hc_flight_hist[0], hc_flight_hist[1], hc_flight_hist[2],
		    hc_flight_hist[3], hc_flight_hist[4], hc_flight_hist[5]);
		(late ? hc_say_late : hc_say)("ufs: native: %s: waiters spin %u us, then sleep: %llu slept; the poller %llu "
		    "rounds, %llu doorbell reads, pre_flush_skip=%llu, zc_reads=%llu zc_mb=%llu zc_fb=%llu backoff=%u\n", when,
		    hc_spin_us, hc_sleeps, hc_poller_rounds, hc_poller_polls, hc_pre_flushes_skipped,
		    hc_zc_reads, hc_zc_bytes >> 20, hc_zc_fallbacks, hc_poll_backoff);
	}
}

void
ufshc_report(const char *when)
{
	if (hc_usable) {
		hc_report(when, false);
	}
}

/* ---- the probe ---- */

#define FUXI_UFS_PAGE_16K       0x4000u
#define FUXI_GCC_UFS_PAGE_PHYS  0x00174000u
#define FUXI_GCC_UFS_MEM_PHYS   0x0019c000u
#define FUXI_GCC_OFF(reg)       ((reg) - 0x74000u)
#define FUXI_GCC_UFS_PHY_BCR    0x77000u
#define FUXI_GCC_UFS_PHY_GDSCR  0x77004u
#define FUXI_GCC_UFS_PHY_AXI    0x77018u
#define FUXI_GCC_UFS_PHY_AHB    0x77024u
#define FUXI_GCC_AGGRE_UFS_AXI  0x770e4u
#define FUXI_GCC_UFS_MEM_GDSCR  0x2000u
#define FUXI_APPS_SMMU_PHYS     0x15000000ULL
#define FUXI_APPS_SMMU_SIZE     0x000d0000u
#define FUXI_UFS_SMMU_SID       0x60u

static uint32_t __attribute__((noinline))
hc_mmio_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static void __attribute__((noinline))
hc_mmio_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint32_t
hc_smmu_bits(uint32_t code)
{
	switch (code) {
	case 0: return 32;
	case 1: return 36;
	case 2: return 40;
	case 3: return 42;
	case 4: return 44;
	case 5: return 48;
	default: return 0;
	}
}

static bool
hc_fuxi_smmu_setup(bool on)
{
	if (!on) {
		if (hc_fuxi_smmu != 0 && hc_fuxi_smmu_armed && !hc_fuxi_smmu_reused) {
			hc_mmio_wr(hc_fuxi_smmu, 0x800u + 4u * hc_fuxi_smmu_slot, 0u);
			hc_mmio_wr(hc_fuxi_smmu, 0xc00u + 4u * hc_fuxi_smmu_slot, 0u);
		}
		hc_fuxi_smmu_armed = false;
		hc_fuxi_smmu_reused = false;
		return true;
	}

	vm_offset_t s = ml_io_map_unmappable(FUXI_APPS_SMMU_PHYS, FUXI_APPS_SMMU_SIZE, VM_WIMG_IO);
	if (s == 0) {
		hc_say("ufs: fuxi: failed to map apps_smmu\n");
		return false;
	}
	uint32_t scr0 = hc_mmio_rd(s, 0x000u);
	uint32_t idr0 = hc_mmio_rd(s, 0x020u);
	uint32_t idr1 = hc_mmio_rd(s, 0x024u);
	uint32_t idr2 = hc_mmio_rd(s, 0x028u);
	uint32_t groups = idr0 & 0xffu;
	uint32_t banks = idr1 & 0xffu;
	uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
	bool wide = (scr0 & (1u << 3)) != 0;

	if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) ||
	    groups == 0 || banks < 2 || banks > 128 || pages > 128 ||
	    (pages + banks) * 4096u > FUXI_APPS_SMMU_SIZE) {
		hc_say("ufs: fuxi: unsupported apps_smmu IDR0=%#x IDR1=%#x IDR2=%#x\n", idr0, idr1, idr2);
		ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
		return false;
	}
	uint32_t min_bits = 64;
	for (uint32_t shift = 0; shift <= 8; shift += 4) {
		uint32_t bits = hc_smmu_bits((idr2 >> shift) & 15u);
		if (bits == 0) {
			hc_say("ufs: fuxi: unknown apps_smmu width code %u\n", (idr2 >> shift) & 15u);
			ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
			return false;
		}
		if (bits < min_bits) {
			min_bits = bits;
		}
	}
	if (groups > 128) {
		groups = 128;
	}
	uint32_t bank = banks - 1u;
	uint32_t cb_off = (pages + bank) * 4096u;
	uint32_t cbar_off = 0x1000u + 4u * bank;
	uint32_t cba2r_off = 0x1800u + 4u * bank;
	uint32_t slot = 0xffffffffu, matches = 0, sharing = 0;
	bool reuse = false, conflict = false;

	for (uint32_t i = 0; i < groups; i++) {
		uint32_t smr = hc_mmio_rd(s, 0x800u + 4u * i);
		uint32_t s2cr = hc_mmio_rd(s, 0xc00u + 4u * i);
		bool valid = wide ? ((s2cr & (1u << 10)) != 0) : ((smr & 0x80000000u) != 0);

		if (!valid) {
			slot = i;               /* take highest free slot so low slots stay clear for audio */
			continue;
		}
		uint32_t id = smr & (wide ? 0xffffu : 0x7fffu);
		uint32_t mask = (smr >> 16) & (wide ? 0xffffu : 0x7fffu);
		bool our_bank = (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 255u) == bank);

		if (((id ^ FUXI_UFS_SMMU_SID) & ~mask) == 0) {
			if (++matches > 1 || mask != 0 || !our_bank) {
				conflict = true;
				break;
			}
			reuse = true;
			slot = i;
		} else if (our_bank) {
			sharing++;
		}
	}
	if (conflict || slot == 0xffffffffu) {
		hc_say("ufs: fuxi: apps_smmu SID 0x60 unusable (%s)\n", conflict ? "conflict" : "no slot");
		ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
		return false;
	}
	uint32_t sctlr = hc_mmio_rd(s, cb_off);
	uint32_t cbar = hc_mmio_rd(s, cbar_off);
	uint32_t cba2r = hc_mmio_rd(s, cba2r_off);
	bool bank_ready = (sctlr == 0 && cbar == 0x10000u && cba2r == 1u);

	if ((sctlr & 1u) || ((sharing || reuse) && !bank_ready)) {
		hc_say("ufs: fuxi: apps_smmu bypass bank %u busy (sctlr=%#x cbar=%#x cba2r=%#x)\n",
		    bank, sctlr, cbar, cba2r);
		ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
		return false;
	}
	if (!bank_ready) {
		hc_mmio_wr(s, cb_off, 0u);
		hc_mmio_wr(s, cba2r_off, 1u);
		hc_mmio_wr(s, cbar_off, 0x10000u);
	}
	if (hc_mmio_rd(s, cb_off) != 0u || hc_mmio_rd(s, cba2r_off) != 1u ||
	    hc_mmio_rd(s, cbar_off) != 0x10000u) {
		hc_say("ufs: fuxi: apps_smmu bypass bank %u readback mismatch\n", bank);
		ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
		return false;
	}
	if (!reuse) {
		hc_mmio_wr(s, 0xc00u + 4u * slot, bank);
		if (hc_mmio_rd(s, 0xc00u + 4u * slot) != bank) {
			hc_say("ufs: fuxi: apps_smmu S2CR[%u] readback mismatch\n", slot);
			ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
			return false;
		}
		hc_mmio_wr(s, 0x800u + 4u * slot, 0x80000000u | FUXI_UFS_SMMU_SID);
		if (hc_mmio_rd(s, 0x800u + 4u * slot) != (0x80000000u | FUXI_UFS_SMMU_SID)) {
			hc_mmio_wr(s, 0x800u + 4u * slot, 0u);
			hc_mmio_wr(s, 0xc00u + 4u * slot, 0u);
			hc_say("ufs: fuxi: apps_smmu SMR[%u] readback mismatch\n", slot);
			ml_io_unmap(s, FUXI_APPS_SMMU_SIZE);
			return false;
		}
	}
	hc_fuxi_smmu = s;
	hc_fuxi_smmu_slot = slot;
	hc_fuxi_smmu_max_bits = min_bits;
	hc_fuxi_smmu_reused = reuse;
	hc_fuxi_smmu_armed = true;
	hc_say("ufs: fuxi: apps_smmu %u-bit bypass bank=%u slot=%u sid=0x%x (reuse=%d)\n",
	    min_bits, bank, slot, FUXI_UFS_SMMU_SID, reuse ? 1 : 0);
	return true;
}

static bool
hc_fuxi_prepare(bool on)
{
	if (!on) {
		hc_fuxi_smmu_setup(false);
		if (hc_fuxi_gcc != 0 && hc_fuxi_ahb_ungated) {
			hc_mmio_wr(hc_fuxi_gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB), hc_fuxi_saved_ahb);
			hc_say_late("ufs: fuxi: ahb restored -> %#x\n", hc_mmio_rd(hc_fuxi_gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB)));
		}
		hc_fuxi_ahb_ungated = false;
		return true;
	}

	vm_offset_t gcc = ml_io_map_unmappable(FUXI_GCC_UFS_PAGE_PHYS, FUXI_UFS_PAGE_16K, VM_WIMG_IO);
	vm_offset_t mem = ml_io_map_unmappable(FUXI_GCC_UFS_MEM_PHYS, FUXI_UFS_PAGE_16K, VM_WIMG_IO);
	if (gcc == 0 || mem == 0) {
		if (gcc != 0) ml_io_unmap(gcc, FUXI_UFS_PAGE_16K);
		if (mem != 0) ml_io_unmap(mem, FUXI_UFS_PAGE_16K);
		hc_say("ufs: fuxi: GCC map failed\n");
		return false;
	}
	uint32_t bcr = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_BCR));
	uint32_t gdsc = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_GDSCR));
	uint32_t mem_gdsc = hc_mmio_rd(mem, FUXI_GCC_UFS_MEM_GDSCR);
	uint32_t axi = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AXI));
	uint32_t ahb = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB));
	uint32_t aggre = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_AGGRE_UFS_AXI));
	ml_io_unmap(mem, FUXI_UFS_PAGE_16K);

	uint32_t ahb_now = ahb;
	if (ahb != UINT32_MAX && (ahb & (1u << 31)) != 0 && (ahb & 0x3u) == 0x3u) {
		hc_fuxi_saved_ahb = ahb;
		hc_mmio_wr(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB), ahb & ~(1u << 1));
		hc_fuxi_ahb_ungated = true;
		for (uint64_t t = mach_absolute_time(); hc_us_since(t) < 2000;) {
			ahb_now = hc_mmio_rd(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB));
			if ((ahb_now & (1u << 31)) == 0) {
				break;
			}
			__builtin_arm_yield();
		}
		hc_say("ufs: fuxi: ahb ungate %#x -> %#x\n", ahb, ahb_now);
	}
	bool ready = (gdsc != UINT32_MAX && (gdsc & (1u << 31)) != 0) &&
	    (mem_gdsc != UINT32_MAX && (mem_gdsc & (1u << 31)) != 0) &&
	    (bcr != UINT32_MAX && (bcr & 1u) == 0) &&
	    (ahb_now != UINT32_MAX && (ahb_now & (1u << 31)) == 0) &&
	    (axi != UINT32_MAX && (axi & (1u << 31)) == 0) &&
	    (aggre != UINT32_MAX && (aggre & (1u << 31)) == 0);
	if (!ready) {
		hc_say("ufs: fuxi: clocks/GDSCs not ready (bcr=%#x gdsc=%#x mem_gdsc=%#x ahb=%#x axi=%#x aggre=%#x)\n",
		    bcr, gdsc, mem_gdsc, ahb_now, axi, aggre);
		if (hc_fuxi_ahb_ungated) {
			hc_mmio_wr(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB), hc_fuxi_saved_ahb);
			hc_fuxi_ahb_ungated = false;
		}
		ml_io_unmap(gcc, FUXI_UFS_PAGE_16K);
		return false;
	}
	hc_fuxi_gcc = gcc;
	if (!hc_fuxi_smmu_setup(true)) {
		if (hc_fuxi_ahb_ungated) {
			hc_mmio_wr(gcc, FUXI_GCC_OFF(FUXI_GCC_UFS_PHY_AHB), hc_fuxi_saved_ahb);
			hc_fuxi_ahb_ungated = false;
		}
		return false;
	}
	return true;
}

/*
 * What the controller looks like as UEFI left it, and whether this kernel may put a list of its
 * own in (only == true: say so and do not use it).
 */
static bool
hc_probe_internal(const struct ufshc_loader *loader, bool only, bool standalone)
{
	uint32_t cap, ver, hcs, hce, is, ie, iacr, ahit, base, baseu, db, rsr, cnr, tm_base, tm_baseu, tm_db, tm_rsr;
	uint32_t uefi_dw0 = 0, slots = 31;
	uint8_t uefi_upiu[32] = { 0 };
	uint64_t uefi_pa;
	const char *no = NULL;
	vm_offset_t area;

	if (!hc_whitelist_selftest()) {
		return false;
	}
	hc_standalone = standalone;
	hc_loader = *loader;
	PE_parse_boot_argn("ufs_native_buffer", &hc_slot_buffer, sizeof(hc_slot_buffer));
	if (hc_slot_buffer < BLOCK || hc_slot_buffer > (4u << 20) || hc_slot_buffer % BLOCK) {
		hc_slot_buffer = SLOT_BUFFER_DEFAULT;
	}
	PE_parse_boot_argn("ufs_native_slots", &slots, sizeof(slots));
	if (slots < 1 || slots > SLOTS - 1) {
		slots = SLOTS - 1;
	}
	PE_parse_boot_argn("ufs_native_leave", &hc_leave, sizeof(hc_leave));
	PE_parse_boot_argn("ufs_native_hang", &hc_hang_after, sizeof(hc_hang_after));
	if (loader->hc_pa != UFSHC_PHYS || loader->area_pa == 0 || loader->slots != SLOTS || (loader->area_pa & 0x3ff) ||
	    loader->ucd_size < UCD_PRDT + 16 * (hc_slot_buffer / PRD_MAX + 1) || (loader->ucd_offset & 0x7f) ||
	    (loader->ucd_size & 0x7f) || loader->ucd_offset < SLOTS * 32 ||
	    loader->area_size < loader->ucd_offset + SLOTS * loader->ucd_size) {
		hc_say("ufs: native: not used: the loader offers no area for a list (or not one as expected: controller %llx, "
		    "area %llx of %u, command descriptors at %u of %u)\n", loader->hc_pa, loader->area_pa, loader->area_size,
		    loader->ucd_offset, loader->ucd_size);
		return false;
	}
	if (pmap_valid_address(loader->area_pa) || pmap_valid_address(loader->area_pa + loader->area_size - 1)) {
		hc_say("ufs: native: not used: the loader's area %llx is memory this kernel manages\n", loader->area_pa);
		return false;
	}
	hc = ml_io_map(UFSHC_PHYS, UFSHC_SIZE);
	cap = hc_read(UFSHC_CAP);
	ver = hc_read(UFSHC_VER);
	hcs = hc_read(UFSHC_HCS);
	hce = hc_read(UFSHC_HCE);
	is = hc_read(UFSHC_IS);
	ie = hc_read(UFSHC_IE);
	iacr = hc_read(UFSHC_UTRIACR);
	ahit = hc_read(UFSHC_AHIT);
	hc_k57_cap_autoh8 = ((cap & HAKIOS_K57_UFS_CAP_AUTOH8) != 0u);
	hc_k57_saved_ahit = ahit;
	os_atomic_store(&hc_k57_cur_ahit, ahit, relaxed);
	(void)PE_parse_boot_argn("ufs_ahit", &hc_k57_ahit_ms, sizeof(hc_k57_ahit_ms));
	base = hc_read(UFSHC_UTRLBA);
	baseu = hc_read(UFSHC_UTRLBAU);
	db = hc_read(UFSHC_UTRLDBR);
	rsr = hc_read(UFSHC_UTRLRSR);
	cnr = hc_read(UFSHC_UTRLCNR);
	tm_base = hc_read(UFSHC_UTMRLBA);
	tm_baseu = hc_read(UFSHC_UTMRLBAU);
	tm_db = hc_read(UFSHC_UTMRLDBR);
	tm_rsr = hc_read(UFSHC_UTMRLRSR);
	if (standalone) {
		hc_loader.uefi_lo = base;
		hc_loader.uefi_hi = baseu;
	}
	hc_say("ufs: native: controller at %llx: CAP %08x (%u slots, 64-bit %s), VER %08x, HCDDID %08x, HCPMID %08x\n",
	    UFSHC_PHYS, cap, CAP_NUTRS(cap), (cap & CAP_64AS) ? "yes" : "no", ver, hc_read(UFSHC_HCDDID),
	    hc_read(UFSHC_HCPMID));
	hc_say("ufs: native: HCE %08x, HCS %08x, IS %08x, IE %08x, UTRIACR %08x, AHIT %08x\n", hce, hcs, is, ie, iacr, ahit);
	hc_say("ufs: native: transfer list %08x:%08x (%s: %08x:%08x), doorbell %08x, run %08x, "
	    "completion %08x; task management list %08x:%08x, doorbell %08x, run %08x\n", baseu, base,
	    standalone ? "standalone ABL" : "the loader's note of UEFI's", hc_loader.uefi_hi,
	    hc_loader.uefi_lo, db, rsr, cnr, tm_baseu, tm_base, tm_db, tm_rsr);
	uefi_pa = (uint64_t)baseu << 32 | base;

	if ((hce & 1) == 0) {
		no = "the controller is not enabled";
	} else if ((hcs & (HCS_DP | HCS_UTRLRDY)) != (HCS_DP | HCS_UTRLRDY)) {
		no = "no device present or the transfer list not ready";
	} else if ((rsr & 1) == 0) {
		no = "the transfer list is not running";
	} else if (ver < 0x200 || ver > 0x400) {
		no = "a controller version other than 2.x..4.0";
	} else if (CAP_NUTRS(cap) < SLOTS) {
		no = "fewer than 32 slots";
	} else if ((cap & CAP_64AS) == 0) {
		no = "no 64-bit addressing";
	} else if (is & IS_FATAL) {
		no = "an error status";
	} else if (!standalone && (base != hc_loader.uefi_lo || baseu != hc_loader.uefi_hi)) {
		no = "the transfer list is not the one the loader noted as UEFI's";
	} else if (db != 0) {
		no = "a request in flight";
	} else if (!standalone && pmap_valid_address(uefi_pa)) {
		no = "UEFI's transfer list is in memory this kernel manages";
	}
	if (no == NULL && !standalone) {
		/* UEFI's list and command descriptor (the page they are in), not cached here, only read */
		hc_uefi_map_pa = uefi_pa & ~(uint64_t)PAGE_MASK;
		hc_uefi_map_size = PAGE_SIZE;
		hc_uefi_map_va = ml_io_map_unmappable((vm_offset_t)hc_uefi_map_pa, PAGE_SIZE, VM_WIMG_WCOMB);
		hc_uefi_list = (volatile uint32_t *)(hc_uefi_map_va + (uefi_pa - hc_uefi_map_pa));
		hc_say("ufs: native: UEFI's slot 0: %08x %08x %08x %08x %08x %08x %08x %08x\n", hc_uefi_list[0], hc_uefi_list[1],
		    hc_uefi_list[2], hc_uefi_list[3], hc_uefi_list[4], hc_uefi_list[5], hc_uefi_list[6], hc_uefi_list[7]);
		no = hc_uefi_slot0(uefi_upiu, &uefi_dw0);
		hc_say("ufs: native: UEFI's last command: UPIU %02x %02x %02x %02x, CDB %02x %02x %02x %02x %02x %02x %02x %02x "
		    "%02x %02x\n", uefi_upiu[0], uefi_upiu[1], uefi_upiu[2], uefi_upiu[3], uefi_upiu[16], uefi_upiu[17],
		    uefi_upiu[18], uefi_upiu[19], uefi_upiu[20], uefi_upiu[21], uefi_upiu[22], uefi_upiu[23], uefi_upiu[24],
		    uefi_upiu[25]);
	}
	if (no != NULL) {
		hc_say("ufs: native: not used: %s\n", no);
		if (standalone) {
			hc_fuxi_prepare(false);
		}
		return false;
	}
	if (only) {
		hc_say("ufs: native: as expected; ufs_native=2 asks for no more than this look\n");
		if (standalone) {
			hc_fuxi_prepare(false);
		}
		return false;
	}

	/* this kernel's list and command descriptors, in the loader's area; every slot TEST UNIT READY to begin with */
	area = ml_io_map_unmappable((vm_offset_t)(loader->area_pa & ~(uint64_t)PAGE_MASK),
	    (vm_size_t)round_page((loader->area_pa & PAGE_MASK) + loader->area_size), VM_WIMG_WCOMB) +
	    (vm_offset_t)(loader->area_pa & PAGE_MASK);
	hc_list_lo = (uint32_t)loader->area_pa;
	hc_list_hi = (uint32_t)(loader->area_pa >> 32);
	for (uint32_t i = 0; i < SLOTS; i++) {
		struct hc_slot *s = &hc_slots[i];
		struct hc_cmd c;

		s->number = i;
		s->utrd = (volatile uint32_t *)(area + 32 * i);
		s->ucd = (volatile uint32_t *)(area + loader->ucd_offset + i * loader->ucd_size);
		s->ucd_pa = loader->area_pa + loader->ucd_offset + i * loader->ucd_size;
		if (i >= 1 && i <= slots) {
			vm_offset_t data = 0;

			if (kmem_alloc_contig(kernel_map, &data, round_page(hc_slot_buffer), PAGE_MASK, 0, 0,
			    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
				hc_say("ufs: native: not used: no memory for the slots' buffers\n");
				if (standalone) hc_fuxi_prepare(false);
				return false;
			}
			s->data = (uint8_t *)data;
			s->data_pa = kvtophys(data);
			if (standalone && hc_fuxi_smmu_max_bits > 0 && hc_fuxi_smmu_max_bits < 64 &&
			    (s->data_pa >= (1ULL << hc_fuxi_smmu_max_bits) ||
			     hc_slot_buffer > (1ULL << hc_fuxi_smmu_max_bits) - s->data_pa)) {
				hc_say("ufs: fuxi: slot %u buffer pa %llx exceeds %u-bit SMMU width\n",
				    i, s->data_pa, hc_fuxi_smmu_max_bits);
				hc_fuxi_prepare(false);
				return false;
			}
			FlushPoC_DcacheRegion(data, hc_slot_buffer);
			s->data_dirty = false;
		}
		hc_make_tur(&c, 0, (uint8_t)i);
		if (hc_place(s, &c, 0) != 0) {
			hc_say("ufs: native: not used: slot %u would not take its TEST UNIT READY\n", i);
			if (standalone) hc_fuxi_prepare(false);
			return false;
		}
	}
	PE_parse_boot_argn("ufs_native_spin", &hc_spin_us, sizeof(hc_spin_us));
	PE_parse_boot_argn("ufs_pre_flush", &hc_pre_flush, sizeof(hc_pre_flush));
	PE_parse_boot_argn("ufs_poll_backoff", &hc_poll_backoff, sizeof(hc_poll_backoff));
	PE_parse_boot_argn("ufs_bg_spin", &hc_bg_spin_us, sizeof(hc_bg_spin_us));
	PE_parse_boot_argn("ufs_poller_yield", &hc_poller_yield, sizeof(hc_poller_yield));
	if (hc_bg_spin_us > 5000u) {
		hc_bg_spin_us = 5000u;
	}
	PE_parse_boot_argn("ufs_zerocopy", &hc_zerocopy, sizeof(hc_zerocopy));
	if (hc_spin_us > 5000) {
		hc_spin_us = 5000;
	}
	{
		thread_t th;

		if (kernel_thread_start(hc_poller, NULL, &th) != KERN_SUCCESS) {
			hc_say("ufs: native: not used: no poller thread\n");
			if (standalone) hc_fuxi_prepare(false);
			return false;
		}
		thread_deallocate(th);
	}
	hc_nslots = slots;
	hc_free = (uint32_t)(((1ULL << (slots + 1)) - 1) & ~1ULL);       /* slots 1..n */
	hc_usable = true;
	hc_say("ufs: native: usable: a list of %u slots at %llx (%s), reads in %u of them, %u KB each%s\n",
	    SLOTS, loader->area_pa, standalone ? "fuxi low-4G" : "the loader's", slots, hc_slot_buffer >> 10,
	    hc_leave ? "; ufs_native_leave=1: the list is left in at the end, for the loader to take back" : "");
	hc_say("ufs: native: r887 K25-BG-Spin-Cap bg_spin=%u us poller_yield=%u (0 IRQ touch)\n",
	    hc_bg_spin_us, hc_poller_yield);
	return true;
}

bool
ufshc_probe(const struct ufshc_loader *loader, bool only)
{
	return hc_probe_internal(loader, only, false);
}

bool
ufshc_probe_fuxi(uint64_t area_pa, uint32_t area_size)
{
	struct ufshc_loader loader = {
		.hc_pa = UFSHC_PHYS,
		.area_pa = area_pa,
		.area_size = area_size,
		.ucd_offset = 0x1000,
		.ucd_size = 0x800,
		.slots = SLOTS,
		.take_back = &hc_local_take_back,
		.list_in = &hc_local_list_in,
		.switched_in = &hc_local_switched_in,
		.switched_out = &hc_local_switched_out,
		.cnr_at_switch = &hc_local_cnr_at_switch,
	};

	hc_local_take_back = 0;
	hc_local_list_in = 0;
	hc_local_cnr_at_switch = 0;
	hc_local_switched_in = 0;
	hc_local_switched_out = 0;
	if (!hc_fuxi_prepare(true)) {
		return false;
	}
	return hc_probe_internal(&loader, false, true);
}

/*
 * Before the kernel gives the phone back to the loader (loader_return, the other processors
 * already stopped): nothing more is sent, what is in flight is waited for, UEFI's list put back.
 * No locks (a stopped processor may hold one).
 */
void
hakios_ufs_quiesce(void)
{
	struct hc_put_back_result r;

	if (hc_kept_count != 0) {
		hc_say_late("ufs: native: what happened in this run, again:\n");
		for (uint32_t i = hc_kept_count > KEPT_LINES ? hc_kept_count - KEPT_LINES : 0; i < hc_kept_count; i++) {
			const char *line = hc_kept[i % KEPT_LINES];

			hc_say_late("> %s%s", line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "...\n");
		}
	}
	if (!hc_usable) {
		return;
	}
	hc_closed = true;
	__asm__ volatile ("dsb sy" ::: "memory");
	hc_say_late("ufs: native: at the end: entered with doorbell %08x, %u reads of this kernel's in flight, its list %s\n",
	    hc_read(UFSHC_UTRLDBR), hc_in_flight, hc_in ? "in" : "out");
	if (!hc_in && hc_read(UFSHC_UTRLBA) == hc_loader.uefi_lo && hc_read(UFSHC_UTRLBAU) == hc_loader.uefi_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1)) {
		hc_say_late("ufs: native: at the end: UEFI's list is in (doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		if (hc_standalone) {
			hc_fuxi_prepare(false);
		}
		return;
	}
	hc_in = false;
	if (hc_leave) {
		hc_say_late("ufs: native: at the end: this kernel's list LEFT IN for the loader to take back "
		    "(ufs_native_leave=1; doorbell %08x)\n", hc_read(UFSHC_UTRLDBR));
		hc_report("at the end", true);
		return;
	}
	bool k57_was_ahit = false;
	if (hc_k57_ahit_armed && hc != 0) {
		uint64_t t_ah;
		for (t_ah = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0u && hc_us_since(t_ah) < 1000000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLDBR) == 0u) {
			hc_write(UFSHC_AHIT, hc_k57_saved_ahit);
			os_atomic_store(&hc_k57_cur_ahit, hc_k57_saved_ahit, release);
			hc_k57_ahit_armed = false;
			k57_was_ahit = true;
		}
	}
	if (k57_was_ahit && !hc_write_armed && !hc_dead && hc_read(UFSHC_UTRLDBR) == 0u &&
	    hc_read(UFSHC_UTRLBA) == hc_list_lo && hc_read(UFSHC_UTRLBAU) == hc_list_hi &&
	    (hc_read(UFSHC_UTRLRSR) & 1u) != 0u) {
		struct hc_slot *s = &hc_slots[SLOT_PROOF];
		struct hc_cmd c;
		uint64_t t_wk;
		hc_make_tur(&c, 0, SLOT_PROOF);
		if (hc_place(s, &c, 0) == 0) {
			hc_write(UFSHC_UTRLDBR, 1u << SLOT_PROOF);
			for (t_wk = mach_absolute_time(); (hc_read(UFSHC_UTRLDBR) & (1u << SLOT_PROOF)) &&
			    hc_us_since(t_wk) < 500000;) {
				__builtin_arm_yield();
			}
		}
	}
	if (hc_standalone && hc_write_armed && !hc_dead) {
		struct hc_slot *s = &hc_slots[SLOT_PROOF];
		struct hc_cmd c;
		uint64_t t;

		for (t = mach_absolute_time(); hc_read(UFSHC_UTRLDBR) != 0 && hc_us_since(t) < 1000000;) {
			__builtin_arm_yield();
		}
		if (hc_read(UFSHC_UTRLDBR) == 0 && hc_read(UFSHC_UTRLBA) == hc_list_lo &&
		    hc_read(UFSHC_UTRLBAU) == hc_list_hi && (hc_read(UFSHC_UTRLRSR) & 1) != 0) {
			hc_make_sync(&c, hc_write_lun, SLOT_PROOF);
			if (hc_place(s, &c, 0) == 0) {
				hc_write(UFSHC_UTRLDBR, 1u << SLOT_PROOF);
				for (t = mach_absolute_time(); (hc_read(UFSHC_UTRLDBR) & (1u << SLOT_PROOF)) &&
				    hc_us_since(t) < 2000000;) {
					__builtin_arm_yield();
				}
				hc_say_late("ufs: fuxi: quiesce SYNCHRONIZE CACHE -> ocs %x\n", s->utrd[2] & 0xff);
			}
		}
	}
	hc_put_back(&r);
	hc_put_back_print("at the end", &r, true);
	hc_report("at the end", true);
	if (hc_standalone) {
		hc_fuxi_prepare(false);
	}
}
