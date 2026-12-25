/*
 * ath12k registers for the kernel's panic (core.c: to have the firmware dump its memory). XNU's
 * panic is not offered to the driver: the chain exists, and nobody ever calls it.
 */
#ifndef _LX12_LINUX_PANIC_NOTIFIER_H
#define _LX12_LINUX_PANIC_NOTIFIER_H

#include <linux/notifier.h>

struct atomic_notifier_head { int unused; };
static struct atomic_notifier_head panic_notifier_list __attribute__((unused));

static inline int
atomic_notifier_chain_register(struct atomic_notifier_head *h, struct notifier_block *nb)
{
	return (0);
}

static inline int
atomic_notifier_chain_unregister(struct atomic_notifier_head *h, struct notifier_block *nb)
{
	return (0);
}

#endif
