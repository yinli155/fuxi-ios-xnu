/*
 * What ath12k (Linux 7.0.14) uses of Linux beyond what LinuxKPI 15.1 and wifi/lx/include give ath11k.
 * Small things each; filled in as tools/mk-ath12k.sh reports them (scratch/ath12k-check/GAPS.md).
 */
#ifndef _LX12_MORE_H_
#define _LX12_MORE_H_

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/delay.h>		/* mdelay: Linux has it through other headers */
#include <linux/pm.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/cleanup.h>
#include <linux/rcupdate.h>
#include <linux/skbuff.h>
#include <linux/of.h>
#include <net/cfg80211.h>
#include <net/mac80211.h>
#include <lx12_radiotap.h>

/* --- RCU: there is no lock checker; the warning is never given, the check always passes */
#ifndef RCU_LOCKDEP_WARN
#define RCU_LOCKDEP_WARN(c, s)	do { (void)sizeof(c); } while (0)
#endif
#define rcu_read_lock_any_held()	(1)

/* --- allocation: LinuxKPI 15.1's kmalloc_objs gives size_mul one argument (n * size); kzalloc_objs
 * beside it is right. Same meaning, two arguments. */
#undef kmalloc_objs
#define kmalloc_objs(_p, _n, ...)					\
    kmalloc(size_mul((_n), sizeof(typeof(_p))), default_gfp(__VA_ARGS__))

/* --- lists */
#ifndef LIST_HEAD_INIT
#define LIST_HEAD_INIT(name)	LINUX_LIST_HEAD_INIT(name)
#endif

/* Safe against zero-initialized list_head during error teardown before setup completes. */
#undef list_for_each_entry
#define list_for_each_entry(p, h, field)				\
	for (p = ((h)->next != NULL ? list_entry((h)->next, typeof(*p), field) : (typeof(p))NULL); \
	    p != NULL && &(p)->field != (h);				\
	    p = ((p)->field.next != NULL ? list_entry((p)->field.next, typeof(*p), field) : (typeof(p))NULL))

#undef list_for_each_entry_safe
#define list_for_each_entry_safe(p, n, h, field)			\
	for (p = ((h)->next != NULL ? list_entry((h)->next, typeof(*p), field) : (typeof(p))NULL), \
	    n = (p != NULL && (p)->field.next != NULL ? list_entry((p)->field.next, typeof(*p), field) : (typeof(p))NULL); \
	    p != NULL && &(p)->field != (h);				\
	    p = n, n = (n != NULL && n->field.next != NULL ? list_entry(n->field.next, typeof(*n), field) : (typeof(n))NULL))

/* Move the entries of HEAD before ENTRY to LIST (LIST is overwritten); ENTRY stays first of HEAD. */
static inline void
list_cut_before(struct list_head *list, struct list_head *head, struct list_head *entry)
{
	if (head->next == entry) {
		INIT_LIST_HEAD(list);
		return;
	}
	list->next = head->next;
	list->next->prev = list;
	list->prev = entry->prev;
	list->prev->next = list;
	head->next = entry;
	entry->prev = head;
}

/* --- work: the structure a work item is in. There is no softirq; "BH" work runs in a thread of
 * the highest priority, as the rest of the driver's interrupt work does. */
#ifndef from_work
#define from_work(var, callback_work, work_fieldname) \
	container_of(callback_work, typeof(*var), work_fieldname)
#endif
#define system_bh_wq	system_highpri_wq

/* --- interrupts: the hint is the affinity */
#define irq_set_affinity_and_hint(irq, mask)	irq_set_affinity_hint((irq), (mask))

/* --- power: the phone's sleep is not offered to the driver (no CONFIG_PM_SLEEP); no callbacks */
#ifndef SET_SYSTEM_SLEEP_PM_OPS
#define SET_SYSTEM_SLEEP_PM_OPS(_suspend, _resume)
#endif
#ifndef SET_LATE_SYSTEM_SLEEP_PM_OPS
#define SET_LATE_SYSTEM_SLEEP_PM_OPS(_suspend, _resume)
#endif

/* --- locks: guard(spinlock_bh) */
DEFINE_LOCK_GUARD_1(spinlock_bh, spinlock_t,
    spin_lock_bh(_T->lock),
    spin_unlock_bh(_T->lock))

/* --- reserved memory: only the IPQ radios (ahb.c, fixed_mem_region) have a "memory-region"; for
 * the WCN7850 on PCIe the firmware's memory is allocated by the host (qmi.c), the lookup finds
 * nothing and is never reached. */
struct reserved_mem_ops;
struct reserved_mem {
	const char			*name;
	unsigned long			fdt_node;
	const struct reserved_mem_ops	*ops;
	phys_addr_t			base;
	phys_addr_t			size;
	void				*priv;
};

static inline struct reserved_mem *
of_reserved_mem_lookup(struct device_node *np)
{
	return (NULL);
}

/* --- skb: LinuxKPI's buffers are one piece. The trailer is the buffer itself; it must already
 * have the room (the stack gives ath12k its headroom and tailroom: hw->extra_tx_headroom). */
static inline int
skb_cow_data(struct sk_buff *skb, int tailbits, struct sk_buff **trailer)
{
	if (skb_is_nonlinear(skb) || (int)skb_tailroom(skb) < tailbits)
		return (-ENOMEM);
	*trailer = skb;
	return (1);
}

static inline void *
pskb_put(struct sk_buff *skb, struct sk_buff *tail, int len)
{
	return (skb_put(tail, len));
}

/* --- elements: the extension element of id EXT_EID (its first data byte) */
static inline const struct element *
cfg80211_find_ext_elem(u8 ext_eid, const u8 *ies, int len)
{
	uint8_t id = ext_eid;

	return (lkpi_cfg80211_find_elem_pattern((enum ieee80211_eid)255 /* WLAN_EID_EXTENSION */, ies, len, &id, 1));
}

/* --- mac80211: whether the driver stopped queue Q. LinuxKPI 15.1 stops and wakes, but cannot be
 * asked; implemented by wifi/lx (GAPS.md). */
int ieee80211_queue_stopped(struct ieee80211_hw *hw, int queue);

/* --- MHI beyond LinuxKPI 15.1's mhi.h (implemented with the MHI host, GAPS.md) */
struct mhi_controller;
void mhi_power_down_keep_dev(struct mhi_controller *mhi_cntrl, bool graceful);
int mhi_download_rddm_image(struct mhi_controller *mhi_cntrl, bool in_panic);

/* --- 802.11 numbers (values of the standard, as Linux 7.0.14 has them) */
#define KHZ_TO_MHZ(freq)			((freq) / 1000)
#define IEEE80211_TPE_EIRP_ENTRIES_320MHZ	5
#define IEEE80211_TPE_PSD_ENTRIES_320MHZ	16
#define WLAN_EXT_CAPA11_BCN_PROTECT		BIT(4)
#define WLAN_EID_NON_TX_BSSID_CAP		83
#define WLAN_ACTION_ADDBA_RESP			1
#define IEEE80211_EHT_PHY_CAP4_PSR_SR_SUPP	0x02
#define IEEE80211_EHT_OPER_MCS15_DISABLE	0x40

/*
 * --- EML Capabilities (802.11be-2024 9.4.2.322.2.3; wmi.c, peer assoc of an EMLSR station).
 * The field's masks are written out: LinuxKPI 15.1 has names of its own for some of them
 * (cfg80211.h) with other values, and those are left alone.
 */
#define _LX12_EML_PADDING_DELAY(c)	(((c) >> 1) & 0x7)	/* bits 1-3 */
#define _LX12_EML_TRANSITION_DELAY(c)	(((c) >> 4) & 0x7)	/* bits 4-6 */
#define _LX12_EML_TRANSITION_TIMEOUT(c)	(((c) >> 11) & 0xf)	/* bits 11-14 */

/* Table 9-417i: 0, 32, 64, 128, 256 us; reserved values as 0 */
static inline u32
ieee80211_emlsr_pad_delay_in_us(u16 eml_cap)
{
	u32 v = _LX12_EML_PADDING_DELAY(eml_cap);

	return ((v == 0 || v > 4) ? 0 : 32u << (v - 1));
}

/* Table 9-417j: 0, 16, 32, 64, 128, 256 us */
static inline u32
ieee80211_emlsr_trans_delay_in_us(u16 eml_cap)
{
	u32 v = _LX12_EML_TRANSITION_DELAY(eml_cap);

	return ((v == 0 || v > 5) ? 0 : 16u << (v - 1));
}

/* Table 9-417m: 0, 128 us .. 128 TU, doubling */
static inline u32
ieee80211_eml_trans_timeout_in_us(u16 eml_cap)
{
	u32 v = _LX12_EML_TRANSITION_TIMEOUT(eml_cap);

	return ((v == 0 || v > 11) ? 0 : 128u << (v - 1));
}

/*
 * --- the size of the EHT-MCS map in an EHT Capabilities element (9.4.2.323.4): 3 bytes for each
 * width above 80 MHz that HE or EHT supports, else 3 (from an AP) or 4 (20 MHz-only STA).
 */
static inline u8
ieee80211_eht_mcs_nss_size(const struct ieee80211_he_cap_elem *he_cap,
    const struct ieee80211_eht_cap_elem_fixed *eht_cap, bool from_ap)
{
	u8 count = 0;

	if (he_cap->phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G)
		return (3);
	if (he_cap->phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G)
		count += 3;
	if (he_cap->phy_cap_info[0] & IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G)
		count += 3;
	if (eht_cap->phy_cap_info[0] & IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ)
		count += 3;
	if (count)
		return (count);
	return (from_ap ? 3 : 4);
}

#endif
