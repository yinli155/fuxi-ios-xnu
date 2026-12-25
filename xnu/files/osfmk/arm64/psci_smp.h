/*
 * More than one processor on generic (non-Apple) ARMv8 boards: see psci_smp.c.
 */
#ifndef _ARM64_PSCI_SMP_H_
#define _ARM64_PSCI_SMP_H_

#include <mach/mach_types.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/* How far a processor other than the boot processor has come (psci_smp_cpu_reached()). */
#define PSCI_SMP_CPU_ASKED      1       /* the firmware has agreed to start it */
#define PSCI_SMP_CPU_IN_KERNEL  2       /* it runs C code on the kernel's page tables (arm_init_cpu()) */
#define PSCI_SMP_CPU_RUNNING    3       /* it has joined the scheduler (psci_smp_cpu_running()) */
#define PSCI_SMP_CPU_OFF        4       /* it has switched itself off, or is about to */

extern void             psci_smp_init(void);
extern kern_return_t    psci_smp_start_cpu(int cpu);
extern void             psci_smp_cpu_reached(uint32_t stage);
extern void             psci_smp_cpu_running(void);
extern void             psci_smp_cpu_off(void) __dead2;

extern void             psci_smp_stop_others(void);
extern void             psci_smp_stop_here(void);

/* R954-K57A/K57F: safe Standby/Retention probe + secondary CPU physical power-collapse */
extern bool             psci_smp_cpu_idle_enter(void);
extern void             psci_smp_k57_stats(uint32_t *armed, uint32_t *state, uint64_t *ok_cnt, uint64_t *fb_cnt);
extern void             psci_smp_wait_cpu_off(int cpu);
extern bool             psci_smp_k57_park_needs_park(void);
extern void             psci_smp_k57_park_sync(bool want_park);
extern void             psci_smp_k57_park_quiesce(void);
extern void             psci_smp_k57_park_stats(uint32_t *parked_mask, uint32_t *enters, uint32_t *wakes, uint32_t *errs);

/* osfmk/arm64/gic_v3_irq.c */
extern void             gic_v3_irq_signal(uint32_t phys_id);
extern void             gic_v3_irq_signal_stop(uint32_t phys_id);
extern void             gic_v3_irq_quiesce(void);
extern void             gic_v3_irq_cpu_shutdown(void);
extern void             gic_v3_irq_cpu_offline(void);
extern void             gic_v3_spi_reroute_to_boot_cpu(void);

__END_DECLS

#endif /* _ARM64_PSCI_SMP_H_ */
