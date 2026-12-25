/*
 * More than one processor on generic (non-Apple) ARMv8 boards.
 *
 * On Apple hardware the other cores are powered up by closed drivers. Here
 * the firmware does it, through the standard power interface of ARM systems
 * (PSCI): CPU_ON starts a core at an address of the caller's choice, CPU_OFF
 * stops the calling core for good. The address we give is the kernel's own
 * reset vector (LowResetVectorBase in start.s), so that a new core takes the
 * path Apple's cores take: it finds its cpu data by its MPIDR, turns the MMU
 * on and comes out in arm_init_cpu(). The calls are made with SMC or, under
 * a hypervisor that implements them itself, with HVC; the boot loader says
 * which (/chosen/psci-method).
 *
 * The platform expert (iokit/Kernel/GenericARMPE.cpp) registers the cores of
 * the device tree and starts them here, one after the other. Signals between
 * processors are interrupts of the GIC (gic_v3_irq.c).
 *
 * A new core begins with its MMU and caches off, and what it reads then it
 * reads from memory. On real hardware that is not the same as what the
 * running processors see: under Qualcomm's hypervisor (the phone this was
 * written for) a line that is dirty in another core's cache is simply not
 * there yet. QEMU has no cache and shows none of this. So before CPU_ON
 * everything that core will read before its MMU is on is written back to
 * memory (psci_smp_start_cpu()), and what it writes in that state is read
 * only after throwing away the reader's cached copy.
 *
 * The other half is the way out. The kernel ends by returning to the boot
 * loader (loader_return.c), and the loader gets back only what it started:
 * one core, the boot processor's. psci_smp_stop_others() makes every other
 * core switch itself off first, wherever it is.
 */
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>
#include <libkern/kernel_mach_header.h>
#include <machine/atomic.h>
#include <arm/caches_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <kern/locks.h>
#include <kern/processor.h>
#include <arm64/psci_smp.h>
#include "hakios_r954_k57_standby_power.h"
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <vm/pmap.h>

#if defined(GENERIC_PSCI_SMP)

#define PSCI_VERSION            0x84000000u
#define PSCI_CPU_SUSPEND_64     0xC4000001u
#define PSCI_CPU_OFF            0x84000002u
#define PSCI_CPU_ON             0xC4000003u
#define PSCI_AFFINITY_INFO      0xC4000004u
#define PSCI_FEATURES           0x8400000Au
#define PSCI_AFFINITY_OFF       1

extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
static uint32_t psci_k57_mode = HAKIOS_K57_PSCI_DEFAULT_MODE;
static uint32_t psci_k57_armed = 0u;
static uint32_t psci_k57_state = HAKIOS_K57_PSCI_DEFAULT_STATE;
static uint64_t psci_k57_ok_cnt = 0ULL;
static uint64_t psci_k57_fb_cnt = 0ULL;
static int64_t  psci_k57_last_rc = 0;
/* R954-K57F: Secondary CPU physical power-collapse state */
static uint32_t psci_k57_park_en = HAKIOS_K57_CPU_PARK_DEFAULT_EN;
static uint32_t psci_k57_park_mask = HAKIOS_K57_CPU_PARK_DEFAULT_MASK;
static volatile uint32_t psci_k57_park_armed = 1u;
static volatile uint32_t psci_k57_park_quiescing = 0u;
static volatile uint32_t psci_k57_park_inflight = 0u;
static volatile uint32_t psci_k57_parked_mask = 0u;
static volatile uint32_t psci_k57_park_enters = 0u;
static volatile uint32_t psci_k57_park_wakes = 0u;
static volatile uint32_t psci_k57_park_errs = 0u;
static bool psci_smp_ro_cleaned = false;
static LCK_GRP_DECLARE(psci_k57_park_lck_grp, "psci.k57_park");
static LCK_MTX_DECLARE(psci_k57_park_lock, &psci_k57_park_lck_grp);

#define PSCI_SMP_START_SECONDS  5       /* how long a started core is waited for */
#define PSCI_SMP_STOP_SECONDS   3       /* ... and the cores that were told to stop */

extern void loader_return(void);
extern void loader_log_putc(char c);
extern unsigned long gVirtBase, gPhysBase;

/* The firmware is called with HVC, not SMC. (start.s reads this too, at its physical address.) */
uint32_t psci_smp_hvc;

/*
 * Left by a core that took an exception between its first instruction and the kernel's vectors
 * (Lsecondary_early_exception in start.s). That core writes it with its cache off; it has a
 * cache line to itself so that looking at memory does not disturb anything else.
 */
struct psci_smp_start_fault {
	uint64_t valid, mpidr, esr, elr, far, lr, sp, unused;
} psci_smp_start_fault __attribute__((aligned(64)));
_Static_assert(sizeof(struct psci_smp_start_fault) == 64, "one cache line");

static uint32_t psci_smp_cpu_stage[MAX_CPUS];   /* PSCI_SMP_CPU_*, by cpu number */
static uint32_t psci_smp_started;               /* a bit per core that CPU_ON was granted for */

static int      psci_smp_stop_owner = -1;       /* the processor that began the return to the boot loader */
static bool     psci_smp_boot_wanted;           /* it was not the boot processor: that one is to finish */
static bool     psci_smp_boot_busy;             /* ... and has begun to */
static bool     psci_smp_stopping;              /* every other core switches itself off */

static int64_t
psci_call(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = arg2;
	register uint64_t x3 __asm__("x3") = arg3;

	if (psci_smp_hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	return (int64_t)x0;
}

static const char *
psci_error(int64_t status)
{
	static const char *const names[] = {
		"success", "not supported", "invalid parameters", "denied", "already on", "on pending",
		"internal failure", "not present", "disabled", "invalid address",
	};

	return (status <= 0 && status > -(int64_t)(sizeof(names) / sizeof(names[0]))) ? names[-status] : "?";
}

void
psci_smp_init(void)
{
	DTEntry chosen;
	void const *prop;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "psci-method", &prop, &size) == kSuccess &&
	    size >= 3 && strncmp((const char *)prop, "hvc", 3) == 0) {
		psci_smp_hvc = 1;
	}
	uint32_t mode = HAKIOS_K57_PSCI_DEFAULT_MODE;
	uint32_t raw_state = HAKIOS_K57_PSCI_DEFAULT_STATE;
	(void)PE_parse_boot_argn("fuxi_psci_idle", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("fuxi_psci_state", &raw_state, sizeof(raw_state));
	(void)PE_parse_boot_argn("fuxi_cpu_park", &psci_k57_park_en, sizeof(psci_k57_park_en));
	(void)PE_parse_boot_argn("fuxi_cpu_park_mask", &psci_k57_park_mask, sizeof(psci_k57_park_mask));
	psci_k57_mode = mode;
	psci_k57_state = hakios_k57_psci_sanitize_standby_state(raw_state);
	int64_t ver = psci_call(PSCI_VERSION, 0, 0, 0);
	int64_t feat = -1;
	uint32_t ext_sid = 0u, osi = 0u;
	if (hakios_k57_psci_version_ok(ver)) {
		feat = psci_call(PSCI_FEATURES, PSCI_CPU_SUSPEND_64, 0, 0);
		if (feat >= 0) {
			osi = (uint32_t)(feat & 1LL);
			ext_sid = (uint32_t)((feat >> 1) & 1LL);
			if (psci_k57_mode != HAKIOS_K57_PSCI_MODE_OFF) {
				os_atomic_store(&psci_k57_armed, 1u, release);
			}
		}
	}
	printf("psci: r954-k57 ver=%u.%u feat=%#llx ext_sid=%u osi=%u mode=%u armed=%u state=%#x park=%u(mask=%#x) method=%s\n",
	    ver > 0 ? (unsigned)(((uint32_t)ver >> 16) & 0xffffu) : 0u,
	    ver > 0 ? (unsigned)((uint32_t)ver & 0xffffu) : 0u,
	    (unsigned long long)feat, ext_sid, osi, psci_k57_mode,
	    os_atomic_load(&psci_k57_armed, relaxed), psci_k57_state,
	    psci_k57_park_en, psci_k57_park_mask,
	    psci_smp_hvc ? "hvc" : "smc");
}

bool
psci_smp_cpu_idle_enter(void)
{
	uint32_t armed = os_atomic_load(&psci_k57_armed, acquire);
	bool dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
	if (!hakios_k57_psci_should_suspend(psci_k57_mode, armed != 0u, dark)) {
		return false;
	}
	uint32_t st = hakios_k57_psci_sanitize_standby_state(os_atomic_load(&psci_k57_state, acquire));
	int64_t rc = psci_call(PSCI_CPU_SUSPEND_64, (uint64_t)st, 0ULL, 0ULL);
	if (rc == 0) {
		os_atomic_inc(&psci_k57_ok_cnt, relaxed);
		return true;
	}
	os_atomic_store(&psci_k57_last_rc, rc, relaxed);
	os_atomic_inc(&psci_k57_fb_cnt, relaxed);
	bool keep = false;
	uint32_t next_st = hakios_k57_psci_next_state_on_err(st, &keep);
	os_atomic_store(&psci_k57_state, next_st, release);
	if (!keep) {
		os_atomic_store(&psci_k57_armed, 0u, release);
	}
	return false;
}

void
psci_smp_k57_stats(uint32_t *armed, uint32_t *state, uint64_t *ok_cnt, uint64_t *fb_cnt)
{
	if (armed != NULL) {
		*armed = os_atomic_load(&psci_k57_armed, relaxed);
	}
	if (state != NULL) {
		*state = os_atomic_load(&psci_k57_state, relaxed);
	}
	if (ok_cnt != NULL) {
		*ok_cnt = os_atomic_load(&psci_k57_ok_cnt, relaxed);
	}
	if (fb_cnt != NULL) {
		*fb_cnt = os_atomic_load(&psci_k57_fb_cnt, relaxed);
	}
}

void
psci_smp_wait_cpu_off(int cpu)
{
	cpu_data_t *cdp = cpu_datap(cpu);
	if (cdp == NULL || cpu == master_cpu) {
		return;
	}
	for (uint32_t tries = 0u; tries < 4000u; tries++) {
		int64_t st = psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0);
		if (st == PSCI_AFFINITY_OFF || st < 0) {
			return;
		}
		delay(50);
	}
}

bool
psci_smp_k57_park_needs_park(void)
{
	if (psci_k57_park_en == 0u || os_atomic_load(&psci_k57_park_armed, acquire) == 0u ||
	    os_atomic_load(&psci_smp_stopping, acquire) ||
	    os_atomic_load(&psci_k57_park_quiescing, acquire) != 0u) {
		return false;
	}
	int max_cpu = ml_get_max_cpu_number();
	if (max_cpu <= 0) {
		return false;
	}
	uint32_t valid_mask = hakios_k57_cpu_park_sanitize_mask(psci_k57_park_mask, (uint32_t)max_cpu, (uint32_t)master_cpu);
	if (valid_mask == 0u) {
		return false;
	}
	return os_atomic_load(&psci_k57_parked_mask, acquire) != valid_mask;
}

void
psci_smp_k57_park_quiesce(void)
{
	os_atomic_store(&psci_k57_park_quiescing, 1u, release);
	if (ml_get_interrupts_enabled()) {
		for (uint32_t i = 0u; i < 200u && os_atomic_load(&psci_k57_park_inflight, acquire) != 0u; i++) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
}

void
psci_smp_k57_park_stats(uint32_t *parked_mask, uint32_t *enters, uint32_t *wakes, uint32_t *errs)
{
	if (parked_mask != NULL) {
		*parked_mask = os_atomic_load(&psci_k57_parked_mask, relaxed);
	}
	if (enters != NULL) {
		*enters = os_atomic_load(&psci_k57_park_enters, relaxed);
	}
	if (wakes != NULL) {
		*wakes = os_atomic_load(&psci_k57_park_wakes, relaxed);
	}
	if (errs != NULL) {
		*errs = os_atomic_load(&psci_k57_park_errs, relaxed);
	}
}

static void
psci_k57_unpark_locked(int max_cpu)
{
	uint32_t cur = os_atomic_load(&psci_k57_parked_mask, acquire);
	if (cur == 0u) {
		return;
	}
	uint32_t woke_mask = 0u;
	for (int c = 0; c <= max_cpu && c < 32; c++) {
		if ((cur & (1u << c)) == 0u || c == master_cpu) {
			continue;
		}
		processor_t proc = cpu_to_processor(c);
		if (proc == PROCESSOR_NULL) {
			os_atomic_andnot(&psci_k57_parked_mask, 1u << c, release);
			continue;
		}
		kern_return_t kr = processor_start_reason(proc, REASON_SYSTEM, SHUTDOWN_TEMPORARY | WAIT_FOR_START);
		if (kr == KERN_SUCCESS) {
			os_atomic_andnot(&psci_k57_parked_mask, 1u << c, release);
			woke_mask |= (1u << c);
		} else {
			os_atomic_inc(&psci_k57_park_errs, relaxed);
			os_atomic_store(&psci_k57_park_armed, 0u, release);
			printf("psci: r954-k57 cpu-unpark cpu=%d FAILED kr=%d (disarming)\n", c, (int)kr);
		}
	}
	if (woke_mask != 0u) {
		os_atomic_inc(&psci_k57_park_wakes, relaxed);
		printf("psci: r954-k57 cpu-unpark done (woke=%#x remain=%#x wakes=%u errs=%u)\n",
		    woke_mask, os_atomic_load(&psci_k57_parked_mask, relaxed),
		    os_atomic_load(&psci_k57_park_wakes, relaxed),
		    os_atomic_load(&psci_k57_park_errs, relaxed));
	}
}

void
psci_smp_k57_park_sync(bool want_park)
{
	if (!ml_get_interrupts_enabled() || os_atomic_load(&psci_smp_stopping, acquire) ||
	    os_atomic_load(&psci_k57_park_quiescing, acquire) != 0u) {
		return;
	}
	int max_cpu = ml_get_max_cpu_number();
	if (max_cpu <= 0) {
		return;
	}
	if (!want_park) {
		if (os_atomic_load(&psci_k57_parked_mask, acquire) == 0u) {
			return;
		}
		os_atomic_inc(&psci_k57_park_inflight, acq_rel);
		lck_mtx_lock(&psci_k57_park_lock);
		if (!os_atomic_load(&psci_smp_stopping, acquire) &&
		    os_atomic_load(&psci_k57_park_quiescing, acquire) == 0u) {
			psci_k57_unpark_locked(max_cpu);
		}
		lck_mtx_unlock(&psci_k57_park_lock);
		os_atomic_dec(&psci_k57_park_inflight, release);
		return;
	}
	uint32_t valid_mask = hakios_k57_cpu_park_sanitize_mask(psci_k57_park_mask, (uint32_t)max_cpu, (uint32_t)master_cpu);
	if (psci_k57_park_en == 0u || os_atomic_load(&psci_k57_park_armed, acquire) == 0u || valid_mask == 0u) {
		return;
	}
	if (os_atomic_load(&psci_k57_parked_mask, acquire) == valid_mask) {
		return;
	}
	os_atomic_inc(&psci_k57_park_inflight, acq_rel);
	lck_mtx_lock(&psci_k57_park_lock);
	if (os_atomic_load(&psci_k57_park_armed, acquire) != 0u &&
	    !os_atomic_load(&psci_smp_stopping, acquire) &&
	    os_atomic_load(&psci_k57_park_quiescing, acquire) == 0u &&
	    os_atomic_load(&psci_k57_parked_mask, acquire) != valid_mask) {
		gic_v3_spi_reroute_to_boot_cpu();
		bool aborted = false;
		uint32_t newly_parked = 0u;
		for (int c = max_cpu; c >= 0; c--) {
			if (c >= 32 || (valid_mask & (1u << c)) == 0u || c == master_cpu) {
				continue;
			}
			if ((os_atomic_load(&psci_k57_parked_mask, acquire) & (1u << c)) != 0u) {
				continue;
			}
			if (os_atomic_load(&psci_smp_stopping, acquire) ||
			    os_atomic_load(&psci_k57_park_quiescing, acquire) != 0u ||
			    hakios_fb_panel_is_dark == NULL || hakios_fb_panel_is_dark() == 0) {
				aborted = true;
				break;
			}
			processor_t proc = cpu_to_processor(c);
			if (proc == PROCESSOR_NULL) {
				continue;
			}
			kern_return_t kr = processor_exit_reason(proc, REASON_SYSTEM, SHUTDOWN_TEMPORARY);
			if (kr == KERN_SUCCESS) {
				os_atomic_or(&psci_k57_parked_mask, 1u << c, release);
				newly_parked |= (1u << c);
			} else {
				os_atomic_inc(&psci_k57_park_errs, relaxed);
				os_atomic_store(&psci_k57_park_armed, 0u, release);
				printf("psci: r954-k57 cpu-park cpu=%d FAILED kr=%d (disarming)\n", c, (int)kr);
				break;
			}
		}
		if (aborted && !os_atomic_load(&psci_smp_stopping, acquire) &&
		    os_atomic_load(&psci_k57_park_quiescing, acquire) == 0u) {
			psci_k57_unpark_locked(max_cpu);
		} else if (newly_parked != 0u) {
			os_atomic_inc(&psci_k57_park_enters, relaxed);
			printf("psci: r954-k57 cpu-park entered (parked=%#x enters=%u errs=%u)\n",
			    os_atomic_load(&psci_k57_parked_mask, relaxed),
			    os_atomic_load(&psci_k57_park_enters, relaxed),
			    os_atomic_load(&psci_k57_park_errs, relaxed));
		}
	}
	lck_mtx_unlock(&psci_k57_park_lock);
	os_atomic_dec(&psci_k57_park_inflight, release);
}

/* A processor other than the boot processor says how far it has come. */
void
psci_smp_cpu_reached(uint32_t stage)
{
	os_atomic_store(&psci_smp_cpu_stage[cpu_number()], stage, release);
}

/* ... all the way: from GenericARMCPU::initCPU(), where the scheduler takes it. */
void
psci_smp_cpu_running(void)
{
	psci_smp_cpu_reached(PSCI_SMP_CPU_RUNNING);
}

static void
psci_smp_clean_segment(const char *name)
{
	unsigned long size = 0;
	vm_offset_t start = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, name, &size);

	if (start != 0 && size != 0) {
		CleanPoC_DcacheRegion(start, size);
	}
}

/*
 * Start a registered processor: the platform's half of cpu_start(). Waits until the core has
 * joined the scheduler, and says what became of it if it has not: on a phone the log is all
 * there is to go by.
 */
kern_return_t
psci_smp_start_cpu(int cpu)
{
	cpu_data_t *cdp = cpu_datap(cpu);
	uint32_t phys_id = cdp->cpu_phys_id, stage;
	uint64_t entry = ml_static_vtop((vm_offset_t)&LowResetVectorBase);
	uint64_t now, deadline;
	int64_t status;

	/*
	 * What that core reads with its MMU off: the code and the page tables of start.s, and what
	 * the reset vector finds its way by (ResetHandlerData, CpuDataEntries, the boot arguments,
	 * cpu_ttep, psci_smp_hvc ...), all of it in the kernel's own segments; and the cpu data of
	 * every processor, which the reset vector goes through looking for its own.
	 * Clean, not flush: the processors that are running keep using all of it.
	 */
	psci_smp_start_fault.valid = 0;
	if (!psci_smp_ro_cleaned) {
		psci_smp_clean_segment("__TEXT");
		psci_smp_clean_segment("__DATA_CONST");
		psci_smp_clean_segment("__TEXT_EXEC");
		psci_smp_ro_cleaned = true;
	}
	psci_smp_clean_segment("__DATA");
	psci_smp_clean_segment("__BOOTDATA");
	CleanPoC_DcacheRegion((vm_offset_t)&psci_smp_start_fault, sizeof(psci_smp_start_fault));
	CleanPoC_DcacheRegion((vm_offset_t)&CpuDataEntries[cpu], sizeof(cpu_data_entry_t));
	for (int other = 0; other <= ml_get_max_cpu_number(); other++) {
		if (cpu_datap(other) != NULL) {
			CleanPoC_DcacheRegion((vm_offset_t)cpu_datap(other), sizeof(cpu_data_t));
		}
	}
	__builtin_arm_dsb(DSB_SY);

	os_atomic_store(&psci_smp_cpu_stage[cpu], PSCI_SMP_CPU_ASKED, release);
	status = psci_call(PSCI_CPU_ON, phys_id, entry, 0);
	for (unsigned retry = 0u; (status == -4 || status == -5) && retry < 20u; retry++) {
		delay_for_interval(1, NSEC_PER_MSEC);
		status = psci_call(PSCI_CPU_ON, phys_id, entry, 0);
	}
	if (status != 0) {
		os_atomic_store(&psci_smp_cpu_stage[cpu], 0, release);
		printf("psci: cpu %d (MPIDR 0x%x) was not started: the firmware answers %lld (%s)\n",
		    cpu, phys_id, status, psci_error(status));
		return KERN_FAILURE;
	}
	os_atomic_or(&psci_smp_started, 1u << cpu, relaxed);

	clock_interval_to_deadline(PSCI_SMP_START_SECONDS, NSEC_PER_SEC, &deadline);
	do {
		stage = os_atomic_load(&psci_smp_cpu_stage[cpu], acquire);
		if (stage >= PSCI_SMP_CPU_RUNNING) {
			return KERN_SUCCESS;
		}
		/* memory, not this processor's copy of it */
		FlushPoC_DcacheRegion((vm_offset_t)&psci_smp_start_fault, sizeof(psci_smp_start_fault));
		if (psci_smp_start_fault.valid != 0) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
		now = mach_absolute_time();
	} while (now < deadline);

	if (psci_smp_start_fault.valid != 0) {
		struct psci_smp_start_fault *f = &psci_smp_start_fault;
		uint64_t to_virtual = gVirtBase - gPhysBase;

		printf("psci: cpu %d (MPIDR 0x%llx) took an exception on its way in and has switched itself off: "
		    "ESR 0x%llx ELR 0x%llx FAR 0x%llx LR 0x%llx SP 0x%llx (ELR and LR as kernel addresses: 0x%llx 0x%llx)\n",
		    cpu, f->mpidr, f->esr, f->elr, f->far, f->lr, f->sp, f->elr + to_virtual, f->lr + to_virtual);
		os_atomic_andnot(&psci_smp_started, 1u << cpu, relaxed);        /* nothing of it is left to stop */
	} else {
		printf("psci: cpu %d (MPIDR 0x%x) was started %d seconds ago and has not joined: %s\n",
		    cpu, phys_id, PSCI_SMP_START_SECONDS,
		    stage >= PSCI_SMP_CPU_IN_KERNEL ? "it got as far as arm_init_cpu()" : "no sign of it since the firmware took the request");
	}
	return KERN_FAILURE;
}

/*
 * The calling processor switches itself off. Its interrupted work, if any, is abandoned where
 * it was: only for the end of the system.
 */
void
psci_smp_cpu_off(void)
{
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	int me = cpu_number();
	cpu_data_t *cdp = cpu_datap(me);
	/* leave nothing behind that would interrupt a core that is no longer there */
	__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
	if (os_atomic_load(&psci_smp_stopping, acquire)) {
		gic_v3_irq_cpu_shutdown();
	} else {
		gic_v3_irq_cpu_offline();
		os_atomic_andnot(&psci_smp_started, 1u << me, release);
	}
	os_atomic_store(&psci_smp_cpu_stage[me], PSCI_SMP_CPU_OFF, release);
	if (cdp != NULL) {
		cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
		__builtin_arm_dsb(DSB_ISH);
		CleanPoC_DcacheRegion((vm_offset_t)cdp, sizeof(cpu_data_t));
	}
	__builtin_arm_dsb(DSB_SY);

	(void) psci_call(PSCI_CPU_OFF, 0, 0, 0);
	for (;;) {
		__builtin_arm_wfi();    /* the firmware refused: stay out of the way all the same */
	}
}

static void
psci_smp_note(const char *what, int cpu)
{
	static const char prefix[] = "\npsci: cpu ";

	for (const char *c = prefix; *c; c++) {
		loader_log_putc(*c);
	}
	loader_log_putc((char)('0' + cpu));
	for (const char *c = what; *c; c++) {
		loader_log_putc(*c);
	}
}

/* Tell every core but this one to switch itself off (psci_smp_stop_here() is where they hear it). */
static void
psci_smp_stop_rest(void)
{
	int me = cpu_number(), max_cpu = ml_get_max_cpu_number();

	os_atomic_store(&psci_smp_stopping, true, release);
	__builtin_arm_dsb(DSB_SY);
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu != me && cdp != NULL && (cpu == master_cpu || (psci_smp_started & (1u << cpu)))) {
			gic_v3_irq_signal_stop(cdp->cpu_phys_id);
		}
	}
	/* for those that wait with their interrupts off (wait_while_mp_kdp_trap(), after a panic) */
	__builtin_arm_sev();
}

/*
 * The system is going back to the boot loader (loader_return()). Returns on the boot processor
 * only, once the other cores are off -- or have been given up on. On any other processor it
 * does not return: that one hands the job to the boot processor, which the loader's side of
 * the return belongs to, and switches itself off like the rest.
 */
void
psci_smp_stop_others(void)
{
	int me, max_cpu;
	uint64_t now, deadline;

	if (psci_smp_started == 0) {
		return;                 /* there is only this one */
	}
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	me = cpu_number();
	max_cpu = ml_get_max_cpu_number();
	if (!os_atomic_cmpxchg(&psci_smp_stop_owner, -1, me, acq_rel) && psci_smp_stop_owner != me && me != master_cpu) {
		psci_smp_cpu_off();     /* another processor is at it already */
	}

	if (me != master_cpu) {
		/*
		 * Nobody is stopped before the boot processor has answered: a core that is switched
		 * off while it holds a lock the boot processor is waiting for would take the return
		 * with it.
		 */
		psci_smp_note(" ends the system: the return to the boot loader is the boot processor's to make\n", me);
		os_atomic_store(&psci_smp_boot_wanted, true, release);
		__builtin_arm_dsb(DSB_SY);
		gic_v3_irq_signal_stop(cpu_datap(master_cpu)->cpu_phys_id);
		__builtin_arm_sev();
		now = mach_absolute_time();
		nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
		deadline += now;
		while (!os_atomic_load(&psci_smp_stopping, acquire) && now < deadline) {
			now = mach_absolute_time();
		}
		if (!os_atomic_load(&psci_smp_stopping, acquire)) {
			/*
			 * It does not hear (stuck with its interrupts off). There is no return without
			 * it; a loader that watches from its own core will find the kernel silent and
			 * take the log as it is, and so this goes into the log.
			 */
			psci_smp_note(" cannot return to the boot loader and the boot processor does not answer: all cores stop here\n", me);
			psci_smp_stop_rest();
		}
		psci_smp_cpu_off();
	}

	psci_smp_stop_rest();
	now = mach_absolute_time();
	nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
	deadline += now;
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu == me || cdp == NULL || !(psci_smp_started & (1u << cpu))) {
			continue;
		}
		while (now < deadline) {
			if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) == PSCI_SMP_CPU_OFF) {
				/* it has said it is going; the firmware knows when it has gone (if it can tell at all) */
				int64_t state = psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0);

				if (state == PSCI_AFFINITY_OFF || state < 0) {
					break;
				}
			}
			now = mach_absolute_time();
		}
		if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) != PSCI_SMP_CPU_OFF &&
		    psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0) != PSCI_AFFINITY_OFF) {
			psci_smp_note(" did not stop: it is left running\n", cpu);
		}
	}
}

/*
 * Where a processor learns that the system is ending: the interrupt psci_smp_stop_rest() sends,
 * and the loop in which the processors wait while another one panics (they have their
 * interrupts off there). Comes back if there is nothing of the kind going on.
 */
void
psci_smp_stop_here(void)
{
	if (psci_smp_started == 0) {
		return;
	}
	if (cpu_number() != master_cpu) {
		if (os_atomic_load(&psci_smp_stopping, acquire)) {
			psci_smp_cpu_off();
		}
		return;
	}
	if (os_atomic_load(&psci_smp_boot_wanted, acquire) && !psci_smp_boot_busy) {
		psci_smp_boot_busy = true;
		loader_return();        /* stops the rest (psci_smp_stop_others()); back only if no loader listens */
		for (;;) {
			__builtin_arm_wfi();
		}
	}
}

#endif /* defined(GENERIC_PSCI_SMP) */
