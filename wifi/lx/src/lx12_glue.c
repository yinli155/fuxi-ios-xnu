/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * LinuxKPI / NAPI / wiphy_work / FreeBSD kernel glue and ath12k lifecycle
 * entry points (lx_start, lx_stop, lx_prepare, lx_transmit) for WCN7850 on HakiOS.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/cpuset.h>
#include <sys/interrupt.h>
#include <sys/pcpu.h>
#include <sys/sx.h>
#include <sys/time.h>

#include <linux/bitops.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/mm.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

#define LX_QMI_AS_IT_IS
#include <linux/soc/qcom/qmi.h>
#include <lx_os.h>
#include "lx.h"
#include "core.h"
#include "dp.h"
#include "dp_rx.h"
#include "mac.h"

extern unsigned int ath12k_debug_mask;
extern int ath12k_wifi7_pci_init(void);
extern void ath12k_wifi7_pci_exit(void);
extern struct sk_buff *linuxkpi_dev_alloc_skb(size_t size, gfp_t gfp);
extern int lx_pci_set_power(int on);

/* ---- High-priority workqueue ---------------------------------------------------------------- */

struct workqueue_struct *system_highpri_wq;

/* ---- NAPI & dummy netdev -------------------------------------------------------------------- */

struct net_device *
linuxkpi_alloc_netdev(size_t sizeof_priv, const char *name, uint32_t name_assign_type,
    void (*setup)(struct net_device *))
{
	struct net_device *ndev = kzalloc(roundup2(sizeof(*ndev), 64) + sizeof_priv, GFP_KERNEL);

	if (ndev == NULL)
		return (NULL);
	if (name != NULL)
		strlcpy(ndev->name, name, sizeof(ndev->name));
	ndev->name_assign_type = (int)name_assign_type;
	ndev->reg_state = NETREG_DUMMY;
	if (setup != NULL)
		setup(ndev);
	return (ndev);
}

void
linuxkpi_free_netdev(struct net_device *ndev)
{
	kfree(ndev);
}

#define LX_NAPI_MAX 32

static struct {
	struct napi_struct	*list[LX_NAPI_MAX];
	unsigned		count;
	bool			thread_started;
	bool			paused;
	bool			busy;
	int			wake;
	struct napi_struct	*running;
} lx_napi;

static void lx12_maybe_replenish_rx(void);

void
lx_napi_quiesce(int pause)
{
	lx_os_lock();
	lx_napi.paused = (pause != 0);
	if (lx_napi.paused) {
		lx_napi.count = 0;
		bzero(lx_napi.list, sizeof(lx_napi.list));
		lx_os_wakeup(&lx_napi.wake);
		while (lx_napi.busy || lx_napi.running != NULL)
			lx_os_sleep(&lx_napi.running, 5000000ull);
	}
	lx_os_unlock();
}

static void
lx_napi_worker(void *arg)
{
	(void)arg;
	for (;;) {
		struct napi_struct *run = NULL;
		bool paused;

		lx_os_lock();
		paused = lx_napi.paused;
		if (!paused)
			lx_napi.busy = true;
		lx_os_unlock();

		if (!paused)
			lx12_maybe_replenish_rx();

		lx_os_lock();
		lx_napi.busy = false;
		lx_napi.running = NULL;
		lx_os_wakeup(&lx_napi.running);
		for (unsigned i = 0; !lx_napi.paused && i < lx_napi.count; i++) {
			struct napi_struct *n = lx_napi.list[i];
			if (n == NULL)
				continue;
			if (test_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &n->state) &&
			    !test_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &n->state) &&
			    !test_bit(LKPI_NAPI_FLAG_SHUTDOWN, &n->state)) {
				run = n;
				break;
			}
		}
		if (run == NULL) {
			(void)lx_os_sleep(&lx_napi.wake, 5000000ull);
			lx_os_unlock();
			continue;
		}
		lx_napi.running = run;
		lx_os_unlock();

		(void)run->poll(run, run->budget > 0 ? run->budget : NAPI_POLL_WEIGHT);
	}
}

void
linuxkpi_netif_napi_add(struct net_device *ndev, struct napi_struct *napi,
    int (*napi_poll)(struct napi_struct *, int))
{
	if (napi == NULL)
		return;
	bzero(napi, sizeof(*napi));
	napi->dev = ndev;
	napi->poll = napi_poll;
	napi->budget = NAPI_POLL_WEIGHT;
	INIT_LIST_HEAD(&napi->rx_list);
	set_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state);

	lx_os_lock();
	if (!lx_napi.thread_started) {
		lx_napi.thread_started = true;
		lx_os_unlock();
		(void)lx_os_thread("wifi-napi", lx_napi_worker, NULL);
		lx_os_lock();
	}
	for (unsigned i = 0; i < LX_NAPI_MAX; i++) {
		if (i >= lx_napi.count) {
			lx_napi.list[lx_napi.count++] = napi;
			break;
		}
		if (lx_napi.list[i] == NULL || lx_napi.list[i] == napi) {
			lx_napi.list[i] = napi;
			break;
		}
	}
	lx_os_unlock();
}

void
linuxkpi_netif_napi_del(struct napi_struct *napi)
{
	if (napi == NULL)
		return;
	lx_os_lock();
	set_bit(LKPI_NAPI_FLAG_SHUTDOWN, &napi->state);
	set_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state);
	while (lx_napi.running == napi)
		(void)lx_os_sleep(&lx_napi.running, 2000000ull);
	for (unsigned i = 0; i < lx_napi.count; i++) {
		if (lx_napi.list[i] == napi)
			lx_napi.list[i] = NULL;
	}
	lx_os_unlock();
}

void
linuxkpi_napi_enable(struct napi_struct *napi)
{
	if (napi == NULL)
		return;
	lx_os_lock();
	clear_bit(LKPI_NAPI_FLAG_SHUTDOWN, &napi->state);
	clear_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state);
	clear_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state);
	clear_bit(LKPI_NAPI_FLAG_LOST_RACE_TRY_AGAIN, &napi->state);
	lx_os_unlock();
}

void
linuxkpi_napi_disable(struct napi_struct *napi)
{
	if (napi == NULL)
		return;
	lx_os_lock();
	set_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state);
	while (test_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state) || lx_napi.running == napi)
		(void)lx_os_sleep(&lx_napi.running, 2000000ull);
	lx_os_unlock();
}

void
linuxkpi_napi_synchronize(struct napi_struct *napi)
{
	if (napi == NULL)
		return;
	lx_os_lock();
	while (test_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state) || lx_napi.running == napi)
		(void)lx_os_sleep(&lx_napi.running, 2000000ull);
	lx_os_unlock();
}

bool
linuxkpi_napi_schedule(struct napi_struct *napi)
{
	bool scheduled = false;

	if (napi == NULL)
		return (false);
	lx_os_lock();
	if (!test_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state) &&
	    !test_bit(LKPI_NAPI_FLAG_SHUTDOWN, &napi->state)) {
		if (test_and_set_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state)) {
			set_bit(LKPI_NAPI_FLAG_LOST_RACE_TRY_AGAIN, &napi->state);
		} else {
			scheduled = true;
		}
		lx_os_wakeup(&lx_napi.wake);
	}
	lx_os_unlock();
	return (scheduled);
}

bool
linuxkpi_napi_complete_done(struct napi_struct *napi, int work_done)
{
	bool cleared = false;

	(void)work_done;
	if (napi == NULL)
		return (false);
	lx_os_lock();
	if (test_and_clear_bit(LKPI_NAPI_FLAG_LOST_RACE_TRY_AGAIN, &napi->state) &&
	    !test_bit(LKPI_NAPI_FLAG_DISABLE_PENDING, &napi->state) &&
	    !test_bit(LKPI_NAPI_FLAG_SHUTDOWN, &napi->state)) {
		set_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state);
		lx_os_wakeup(&lx_napi.wake);
		cleared = false;
	} else {
		clear_bit(LKPI_NAPI_FLAG_IS_SCHEDULED, &napi->state);
		lx_os_wakeup(&lx_napi.running);
		cleared = true;
	}
	lx_os_unlock();
	return (cleared);
}

/* ---- wiphy work queue ----------------------------------------------------------------------- */

#define LX_WIPHY_WORK_MAX 64

static struct {
	struct wiphy		*wiphy[LX_WIPHY_WORK_MAX];
	struct wiphy_work	*items[LX_WIPHY_WORK_MAX];
	unsigned		head;
	unsigned		count;
	struct wiphy_work	*pending_mtx;
	bool			pending_canceled;
	struct wiphy_work	*running;
	void			*thread;
	bool			started;
	int			wake;
} lx_wiphy_wq;

static void
lx_wiphy_worker(void *arg)
{
	(void)arg;
	lx_wiphy_wq.thread = lx_os_thread_self();
	for (;;) {
		struct wiphy *w;
		struct wiphy_work *wwk;
		bool skip;

		lx_os_lock();
		lx_wiphy_wq.running = NULL;
		lx_os_wakeup(&lx_wiphy_wq.running);
		while (lx_wiphy_wq.count == 0)
			(void)lx_os_sleep(&lx_wiphy_wq.wake, 5000000ull);
		w = lx_wiphy_wq.wiphy[lx_wiphy_wq.head];
		wwk = lx_wiphy_wq.items[lx_wiphy_wq.head];
		lx_wiphy_wq.head = (lx_wiphy_wq.head + 1u) % LX_WIPHY_WORK_MAX;
		lx_wiphy_wq.count--;
		lx_wiphy_wq.pending_mtx = wwk;
		lx_wiphy_wq.pending_canceled = false;
		lx_os_unlock();

		if (w != NULL)
			mutex_lock(&w->mtx);
		lx_os_lock();
		skip = (lx_wiphy_wq.pending_mtx == wwk && lx_wiphy_wq.pending_canceled);
		lx_wiphy_wq.pending_mtx = NULL;
		lx_wiphy_wq.pending_canceled = false;
		if (!skip)
			lx_wiphy_wq.running = wwk;
		lx_os_unlock();

		if (!skip && wwk != NULL && wwk->fn != NULL)
			wwk->fn(w, wwk);

		if (!skip) {
			lx_os_lock();
			lx_wiphy_wq.running = NULL;
			lx_os_wakeup(&lx_wiphy_wq.running);
			lx_os_unlock();
		}
		if (w != NULL)
			mutex_unlock(&w->mtx);
	}
}

void
linuxkpi_wiphy_work_queue(struct wiphy *wiphy, struct wiphy_work *wwk)
{
	if (wwk == NULL)
		return;
	lx_os_lock();
	if (!lx_wiphy_wq.started) {
		lx_wiphy_wq.started = true;
		lx_os_unlock();
		(void)lx_os_thread("wifi-wiphy", lx_wiphy_worker, NULL);
		lx_os_lock();
	}
	for (unsigned i = 0; i < lx_wiphy_wq.count; i++) {
		unsigned idx = (lx_wiphy_wq.head + i) % LX_WIPHY_WORK_MAX;
		if (lx_wiphy_wq.items[idx] == wwk) {
			lx_os_unlock();
			return;
		}
	}
	if (lx_wiphy_wq.count < LX_WIPHY_WORK_MAX) {
		unsigned idx = (lx_wiphy_wq.head + lx_wiphy_wq.count) % LX_WIPHY_WORK_MAX;
		lx_wiphy_wq.wiphy[idx] = wiphy;
		lx_wiphy_wq.items[idx] = wwk;
		lx_wiphy_wq.count++;
		lx_os_wakeup(&lx_wiphy_wq.wake);
	}
	lx_os_unlock();
}

void
linuxkpi_wiphy_work_cancel(struct wiphy *wiphy, struct wiphy_work *wwk)
{
	(void)wiphy;
	if (wwk == NULL)
		return;
	lx_os_lock();
	for (unsigned i = 0; i < lx_wiphy_wq.count; i++) {
		unsigned idx = (lx_wiphy_wq.head + i) % LX_WIPHY_WORK_MAX;
		if (lx_wiphy_wq.items[idx] == wwk) {
			for (; i + 1 < lx_wiphy_wq.count; i++) {
				unsigned dst = (lx_wiphy_wq.head + i) % LX_WIPHY_WORK_MAX;
				unsigned src = (lx_wiphy_wq.head + i + 1u) % LX_WIPHY_WORK_MAX;
				lx_wiphy_wq.wiphy[dst] = lx_wiphy_wq.wiphy[src];
				lx_wiphy_wq.items[dst] = lx_wiphy_wq.items[src];
			}
			lx_wiphy_wq.count--;
			break;
		}
	}
	if (lx_wiphy_wq.pending_mtx == wwk)
		lx_wiphy_wq.pending_canceled = true;
	lx_os_unlock();
}

void
linuxkpi_wiphy_work_flush(struct wiphy *wiphy, struct wiphy_work *wwk)
{
	struct wiphy *w = wiphy;
	bool run_inline = false;

	if (wwk == NULL)
		return;
	lx_os_lock();
	for (unsigned i = 0; i < lx_wiphy_wq.count; i++) {
		unsigned idx = (lx_wiphy_wq.head + i) % LX_WIPHY_WORK_MAX;
		if (lx_wiphy_wq.items[idx] == wwk) {
			if (w == NULL)
				w = lx_wiphy_wq.wiphy[idx];
			for (; i + 1 < lx_wiphy_wq.count; i++) {
				unsigned dst = (lx_wiphy_wq.head + i) % LX_WIPHY_WORK_MAX;
				unsigned src = (lx_wiphy_wq.head + i + 1u) % LX_WIPHY_WORK_MAX;
				lx_wiphy_wq.wiphy[dst] = lx_wiphy_wq.wiphy[src];
				lx_wiphy_wq.items[dst] = lx_wiphy_wq.items[src];
			}
			lx_wiphy_wq.count--;
			run_inline = true;
			break;
		}
	}
	if (lx_wiphy_wq.pending_mtx == wwk && !lx_wiphy_wq.pending_canceled) {
		lx_wiphy_wq.pending_canceled = true;
		run_inline = true;
	}
	if (run_inline) {
		lx_os_unlock();
		if (wwk->fn != NULL)
			wwk->fn(w, wwk);
		return;
	}
	while (lx_wiphy_wq.running == wwk && lx_wiphy_wq.thread != lx_os_thread_self())
		(void)lx_os_sleep(&lx_wiphy_wq.running, 2000000ull);
	lx_os_unlock();
}

/* ---- SKB copy ------------------------------------------------------------------------------- */

struct sk_buff *
linuxkpi_skb_copy(const struct sk_buff *skb, gfp_t gfp)
{
	unsigned int headroom;
	size_t req;
	struct sk_buff *copy;

	if (skb == NULL)
		return (NULL);
	headroom = (unsigned int)(skb->data - skb->head);
	req = (headroom > NET_SKB_PAD ? headroom - NET_SKB_PAD : 0) + skb->len;
	copy = linuxkpi_dev_alloc_skb(req, gfp);
	if (copy == NULL)
		return (NULL);
	copy->data = copy->head;
	skb_reset_tail_pointer(copy);
	skb_reserve(copy, headroom);
	if (skb->len > 0)
		memcpy(skb_put(copy, skb->len), skb->data, skb->len);
	copy->protocol = skb->protocol;
	copy->priority = skb->priority;
	copy->ip_summed = skb->ip_summed;
	copy->qmap = skb->qmap;
	memcpy(copy->cb, skb->cb, sizeof(copy->cb));
	return (copy);
}

/* ---- Device / Open Firmware / CPU / FreeBSD glue -------------------------------------------- */

void
DELAY(int usec)
{
	unsigned long long target;

	if (usec <= 0)
		return;
	target = lx_os_nanoseconds() + (unsigned long long)usec * 1000ull;
	while (lx_os_nanoseconds() < target)
		__asm__ volatile("yield");
}

void
si_meminfo(struct sysinfo *si)
{
	if (si == NULL)
		return;
	bzero(si, sizeof(*si));
	si->mem_unit = 4096u;
	si->totalram = (12ull << 30) / 4096u;
	si->freeram = (4ull << 30) / 4096u;
}

static cpumask_t lx_single_cpu_mask;

cpumask_t *
lkpi_get_static_single_cpu_mask(int cpu)
{
	bzero(&lx_single_cpu_mask, sizeof(lx_single_cpu_mask));
	CPU_SET(cpu >= 0 && cpu < MAXCPU ? cpu : 0, &lx_single_cpu_mask);
	return (&lx_single_cpu_mask);
}

const struct property *
of_find_property(const struct device_node *np, const char *name, int *lenp)
{
	(void)np;
	(void)name;
	if (lenp != NULL)
		*lenp = 0;
	return (NULL);
}

struct device_node *
of_parse_phandle(const struct device_node *np, const char *name, int index)
{
	(void)np;
	(void)name;
	(void)index;
	return (NULL);
}

int
of_property_read_string(const struct device_node *np, const char *name, const char **out)
{
	(void)np;
	(void)name;
	if (out != NULL)
		*out = NULL;
	return (-ENOENT);
}

int
linuxkpi_device_get_mac_address(struct device *dev, char *address)
{
	(void)dev;
	return (lx_os_radio_address((unsigned char *)address) ? 0 : -ENOENT);
}

int
eventratecheck(struct timeval *lasttime, int *curpps, int maxpps)
{
	(void)lasttime;
	(void)curpps;
	(void)maxpps;
	return (1);
}

void
sx_sysinit(const void *arg)
{
	(void)arg;
}

cpuset_t *cpuset_root = NULL;

int
intr_setaffinity(int irq, int mode, const void *mask)
{
	(void)irq;
	(void)mode;
	(void)mask;
	return (0);
}

void
_intr_drain(int irq)
{
	(void)irq;
}

/* FreeBSD pcpu linker-set bounds (__start_set_pcpu / __stop_set_pcpu in Mach-O). */
uintptr_t *_start_set_pcpu = NULL;
uintptr_t *_stop_set_pcpu = NULL;

/* ---- Debug hex dump helper for CONFIG_ATH12K_DEBUG ------------------------------------------ */

int
lkpi_hex_dump_to_buffer(const void *buf, size_t len, int rowsize, int groupsize,
    char *linebuf, size_t linebuflen, bool ascii)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t n = 0;

	(void)groupsize;
	if (linebuf == NULL || linebuflen == 0)
		return (0);
	if (rowsize != 16 && rowsize != 32)
		rowsize = 16;
	if (len > (size_t)rowsize)
		len = (size_t)rowsize;
	linebuf[0] = '\0';
	for (size_t i = 0; i < len && n + 4 < linebuflen; i++) {
		int w = snprintf(linebuf + n, linebuflen - n, i == 0 ? "%02x" : " %02x", p[i]);
		if (w <= 0)
			break;
		n += (size_t)w;
	}
	if (ascii && len > 0 && n + 4 < linebuflen) {
		int w = snprintf(linebuf + n, linebuflen - n, "  ");
		if (w > 0)
			n += (size_t)w;
		for (size_t i = 0; i < len && n + 2 < linebuflen; i++)
			linebuf[n++] = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '.';
		linebuf[n] = '\0';
	}
	return ((int)n);
}

/* ---- QMI passthrough ------------------------------------------------------------------------ */

#define LX12_QMI_WLFW_M3_INFO_REQ_V01		0x003c
#define LX12_QMI_WLFW_QDSS_CFG_DL_REQ_V01	0x0044
#define LX12_QMI_WLFW_QDSS_MAX_DATA_V01		6144u
#define LX12_QMI_WLFW_QDSS_REQ_MAX_LEN_V01	0x1817u

struct lx12_qdss_req {
	uint32_t total_size;
	uint32_t seg_id;
	uint32_t data_len;
	uint8_t  data[LX12_QMI_WLFW_QDSS_MAX_DATA_V01];
	uint8_t  end;
};

struct lx12_qdss_resp {
	struct qmi_response_type_v01 resp;
};

struct lx12_qdss_job {
	struct qmi_handle *qmi;
	struct sockaddr_qrtr sq;
	bool sq_valid;
	const uint8_t *fw_data;
	unsigned long fw_len;
};

static const struct qmi_elem_info lx12_qdss_req_ei[] = {
	{
		.data_type = QMI_UNSIGNED_4_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint32_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct lx12_qdss_req, total_size),
	},
	{
		.data_type = QMI_UNSIGNED_4_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint32_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x11,
		.offset = offsetof(struct lx12_qdss_req, seg_id),
	},
	{
		.data_type = QMI_DATA_LEN,
		.elem_len = 1,
		.elem_size = sizeof(uint16_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x12,
		.offset = offsetof(struct lx12_qdss_req, data_len),
	},
	{
		.data_type = QMI_UNSIGNED_1_BYTE,
		.elem_len = LX12_QMI_WLFW_QDSS_MAX_DATA_V01,
		.elem_size = sizeof(uint8_t),
		.array_type = VAR_LEN_ARRAY,
		.tlv_type = 0x12,
		.offset = offsetof(struct lx12_qdss_req, data),
	},
	{
		.data_type = QMI_UNSIGNED_1_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(uint8_t),
		.array_type = NO_ARRAY,
		.tlv_type = 0x13,
		.offset = offsetof(struct lx12_qdss_req, end),
	},
	{
		.data_type = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info lx12_qdss_resp_ei[] = {
	{
		.data_type = QMI_STRUCT,
		.elem_len = 1,
		.elem_size = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type = 0x02,
		.offset = offsetof(struct lx12_qdss_resp, resp),
		.ei_array = qmi_response_type_v01_ei,
	},
	{
		.data_type = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type = QMI_COMMON_TLV_TYPE,
	},
};

static void
lx12_qdss_worker(void *arg)
{
	struct lx12_qdss_job *job = (struct lx12_qdss_job *)arg;
	struct lx12_qdss_req *req = NULL;
	const uint8_t *cur;
	uint32_t remaining, seg_id = 0;
	int rc = 0;
	struct lx12_qdss_resp resp;

	if (job == NULL || job->qmi == NULL || job->fw_data == NULL || job->fw_len == 0)
		goto out;

	/* Let ath12k consume the 0x003c M3_INFO reply before downloading QDSS config. */
	for (unsigned i = 0; i < 10u; i++) {
		if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
			goto out;
		lx_pause_ms(2);
	}
	if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&job->qmi->sock, __ATOMIC_ACQUIRE) == NULL)
		goto out;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (req == NULL) {
		lx_tell("lx: qdss req alloc failed\n");
		goto out;
	}

	cur = job->fw_data;
	remaining = (uint32_t)job->fw_len;
	while (remaining > 0u) {
		struct qmi_txn txn;
		uint32_t chunk = remaining > LX12_QMI_WLFW_QDSS_MAX_DATA_V01 ?
		    LX12_QMI_WLFW_QDSS_MAX_DATA_V01 : remaining;

		memset(req, 0, sizeof(*req));
		memset(&resp, 0, sizeof(resp));
		req->total_size = remaining;
		req->seg_id = seg_id;
		req->data_len = chunk;
		memcpy(req->data, cur, chunk);
		req->end = (chunk == remaining) ? 1u : 0u;

		rc = qmi_txn_init(job->qmi, &txn, lx12_qdss_resp_ei, &resp);
		if (rc < 0)
			break;
		rc = qmi_send_request(job->qmi, job->sq_valid ? &job->sq : NULL, &txn,
		    LX12_QMI_WLFW_QDSS_CFG_DL_REQ_V01, LX12_QMI_WLFW_QDSS_REQ_MAX_LEN_V01,
		    lx12_qdss_req_ei, req);
		if (rc < 0) {
			qmi_txn_cancel(&txn);
			break;
		}
		rc = hakios_qmi_txn_wait_ms(&txn, 5000u);
		if (rc < 0)
			break;
		if (resp.resp.result != QMI_RESULT_SUCCESS_V01) {
			rc = -EINVAL;
			break;
		}
		remaining -= chunk;
		cur += chunk;
		seg_id++;
	}

	lx_tell("lx: qdss cfg download size=%lu segs=%u rc=%d res=%u err=%u\n",
	    job->fw_len, seg_id, rc, (unsigned)resp.resp.result, (unsigned)resp.resp.error);

out:
	if (req != NULL)
		kfree(req);
	if (job != NULL)
		kfree(job);
}

static void
lx12_maybe_schedule_qdss(struct qmi_handle *qmi, struct sockaddr_qrtr *sq)
{
	const void *fw_data = NULL;
	unsigned long fw_len = 0;
	struct lx12_qdss_job *job;
	int err;

	if (qmi == NULL || __atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
		return;
	if (lx_os_firmware("qdss_trace_config_v2.cfg", &fw_data, &fw_len) != 0 ||
	    fw_data == NULL || fw_len == 0)
		return;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (job == NULL)
		return;
	job->qmi = qmi;
	if (sq != NULL) {
		job->sq = *sq;
		job->sq_valid = true;
	}
	job->fw_data = (const uint8_t *)fw_data;
	job->fw_len = fw_len;

	err = lx_os_thread("wifi-qdss", lx12_qdss_worker, job);
	if (err != 0) {
		lx_tell("lx: qdss thread failed (%d)\n", err);
		kfree(job);
	}
}

int
lx_qmi_send_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq, struct qmi_txn *txn,
    int msg_id, size_t largest, const struct qmi_elem_info *ei, const void *structure)
{
	if (lx_mhi_crashed())
		return (-ENETDOWN);

	/*
	 * SM8550 wires PMK8550 32.768 kHz external sleep clock to WCN7850, unlike x86/laptop
	 * platforms where ath12k sets hw_params->internal_sleep_clock = true and sends
	 * nm_modem = HOST_CSTATE_BIT | SLEEP_CLOCK_SELECT_INTERNAL_BIT | PCIE_GLOBAL_RESET (0x0e).
	 * Strip TLV 0x13 (nm_modem) from QMI_WLANFW_HOST_CAP_REQ_V01 (0x0034) without patching GPL code.
	 */
	if (msg_id == 0x0034 && ei != NULL && structure != NULL) {
		uint8_t copy[1024];
		size_t struct_sz = 0;

		for (const struct qmi_elem_info *e = ei; e->data_type != QMI_EOTI; e++) {
			size_t len = e->elem_len ? (size_t)e->elem_len : 1u;
			size_t esz = e->elem_size ? (size_t)e->elem_size : 1u;
			size_t end = (size_t)e->offset + len * esz;
			if (end > struct_sz)
				struct_sz = end;
		}
		if (struct_sz > 0u && struct_sz <= sizeof(copy)) {
			bool cleared = false;

			memset(copy, 0, sizeof(copy));
			memcpy(copy, structure, struct_sz);
			for (const struct qmi_elem_info *e = ei; e->data_type != QMI_EOTI; e++) {
				if (e->tlv_type == 0x13u &&
				    (e->data_type == QMI_OPT_FLAG || e->data_type == QMI_UNSIGNED_1_BYTE) &&
				    e->offset < struct_sz) {
					if (copy[e->offset] != 0u) {
						copy[e->offset] = 0u;
						cleared = true;
					}
				}
			}
			if (cleared)
				lx_tell("lx: QMI HOST_CAP stripped nm_modem (external alt_sleep_clk)\n");
			return (qmi_send_request(qmi, sq, txn, msg_id, largest, ei, copy));
		}
	}
	if (msg_id == LX12_QMI_WLFW_M3_INFO_REQ_V01) {
		int rc = qmi_send_request(qmi, sq, txn, msg_id, largest, ei, structure);

		if (rc >= 0)
			lx12_maybe_schedule_qdss(qmi, sq);
		return (rc);
	}
	return (qmi_send_request(qmi, sq, txn, msg_id, largest, ei, structure));
}

/* ---- Tracepoints (WMI diag capture) --------------------------------------------------------- */

struct ath12k;
struct ath12k_base;

void
trace_ath12k_htt_pktlog(struct ath12k *ar, const void *buf, u16 buf_len, u32 pktlog_checksum)
{
	(void)ar;
	(void)buf;
	(void)buf_len;
	(void)pktlog_checksum;
}

void
trace_ath12k_htt_ppdu_stats(struct ath12k *ar, const void *data, size_t len)
{
	(void)ar;
	(void)data;
	(void)len;
}

void
trace_ath12k_htt_rxdesc(struct ath12k *ar, const void *data, size_t type, size_t len)
{
	(void)ar;
	(void)data;
	(void)type;
	(void)len;
}

#define LX_DIAG_RING_SLOTS 8u
#define LX_DIAG_MAX_BYTES  1536u

static struct {
	uint32_t	seq;
	size_t		len;
	uint8_t		data[LX_DIAG_MAX_BYTES];
} lx_diag_ring[LX_DIAG_RING_SLOTS];
struct ath12k_base;
static uint32_t lx_diag_total;
static struct ath12k_base *lx_last_ab;
static volatile int lx_refill_busy;
static uint32_t lx_refill_count;
static bool lx_refill_dry_logged;

extern void ath12k_hal_dump_srng_stats(struct ath12k_base *ab);

static void
lx12_maybe_replenish_rx(void)
{
	struct ath12k_base *ab;
	struct ath12k_dp *dp;
	struct dp_rxdma_ring *rx_ring;
	struct hal_srng *srng;
	u32 ring_id;
	int num_free;

	if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE))
		return;
	__atomic_store_n(&lx_refill_busy, 1, __ATOMIC_SEQ_CST);
	ab = __atomic_load_n(&lx_last_ab, __ATOMIC_SEQ_CST);
	if (ab == NULL || __atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE) ||
	    test_bit(ATH12K_FLAG_CRASH_FLUSH, &ab->dev_flags) ||
	    test_bit(ATH12K_FLAG_RECOVERY, &ab->dev_flags) ||
	    test_bit(ATH12K_FLAG_UNREGISTERING, &ab->dev_flags))
		goto out;

	dp = ath12k_ab_to_dp(ab);
	if (dp == NULL || dp->hal == NULL)
		goto out;
	rx_ring = &dp->rx_refill_buf_ring;
	if (rx_ring->bufs_max <= 0)
		goto out;
	ring_id = rx_ring->refill_buf_ring.ring_id;
	if (ring_id >= HAL_SRNG_RING_ID_MAX)
		goto out;
	srng = &dp->hal->srng_list[ring_id];
	if (!srng->initialized || srng->u.src_ring.tp_addr == NULL ||
	    srng->entry_size == 0)
		goto out;

	spin_lock_bh(&srng->lock);
	num_free = ath12k_hal_srng_src_num_free(ab, srng, true);
	spin_unlock_bh(&srng->lock);

	/*
	 * WCN7850 leaves host2rxdma empty in ring_mask and delivers 0 RXDMA
	 * MSIs on this bringup, yet FW's two rx_mac_buf_rings (id 161+169,
	 * 2047+2047) drain id 160 (4095) at init. Keep id 160 supplied once
	 * >= 1/4 of its slots free up, bounded by rx_desc_free_list.
	 */
	if (num_free >= (rx_ring->bufs_max / 4)) {
		LIST_HEAD(used_list);
		int added = ath12k_dp_rx_bufs_replenish(dp, rx_ring, &used_list, num_free);
		if (added > 0) {
			uint32_t seq = ++lx_refill_count;
			lx_refill_dry_logged = false;
			if (seq <= 16u || (seq % 64u) == 0u)
				lx_tell("lx: replenished rx_refill_buf_ring#%u (+%d, was %d free of %d)\n",
				    seq, added, num_free, rx_ring->bufs_max);
		} else if (!lx_refill_dry_logged && num_free >= rx_ring->bufs_max - 16) {
			lx_refill_dry_logged = true;
			lx_tell("lx: rx_refill_buf_ring refill returned 0 (num_free=%d)\n", num_free);
		}
	}

out:
	__atomic_store_n(&lx_refill_busy, 0, __ATOMIC_RELEASE);
}

static void
lx_diag_print_one(uint32_t seq, const uint8_t *p, size_t len)
{
	char hex[132];
	static const char hx[] = "0123456789abcdef";

	lx_tell("lx: wmi_diag#%u len=%zu\n", seq, len);
	for (size_t off = 0; off < len; off += 64) {
		size_t chunk = len - off;
		if (chunk > 64)
			chunk = 64;
		for (size_t i = 0; i < chunk; i++) {
			hex[i * 2] = hx[(p[off + i] >> 4) & 0xf];
			hex[i * 2 + 1] = hx[p[off + i] & 0xf];
		}
		hex[chunk * 2] = '\0';
		lx_tell("lx: wd#%u+%03zx %s\n", seq, off, hex);
	}
}

void
lx_diag_dump_last(void)
{
	uint32_t total = __atomic_load_n(&lx_diag_total, __ATOMIC_ACQUIRE);
	uint32_t start = total > LX_DIAG_RING_SLOTS ? total - LX_DIAG_RING_SLOTS : 0u;
	struct ath12k_base *ab = __atomic_load_n(&lx_last_ab, __ATOMIC_ACQUIRE);

	lx_tell("lx: wmi_diag total=%u dumping [%u..%u)\n", total, start + 1u, total + 1u);
	for (uint32_t idx = start; idx < total; idx++) {
		uint32_t slot = idx % LX_DIAG_RING_SLOTS;
		size_t len = lx_diag_ring[slot].len;
		if (len > 0u && len <= LX_DIAG_MAX_BYTES)
			lx_diag_print_one(lx_diag_ring[slot].seq, lx_diag_ring[slot].data, len);
	}
	if (ab != NULL) {
		lx_tell("lx: dumping ath12k SRNG/IRQ stats\n");
		ath12k_hal_dump_srng_stats(ab);
	}
}

void
trace_ath12k_wmi_diag(struct ath12k_base *ab, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t seq;
	uint32_t slot;
	size_t keep;

	if (ab != NULL)
		__atomic_store_n(&lx_last_ab, ab, __ATOMIC_RELEASE);
	if (p == NULL || len == 0)
		return;
	seq = __atomic_add_fetch(&lx_diag_total, 1u, __ATOMIC_ACQ_REL);
	slot = (seq - 1u) % LX_DIAG_RING_SLOTS;
	keep = len <= LX_DIAG_MAX_BYTES ? len : LX_DIAG_MAX_BYTES;
	lx_diag_ring[slot].seq = seq;
	lx_diag_ring[slot].len = keep;
	memcpy(lx_diag_ring[slot].data, p, keep);
	if (seq <= 16u)
		lx_diag_print_one(seq, p, len);
}

/* ---- HakiOS driver lifecycle entry points --------------------------------------------------- */

static volatile bool ath12k_up;
static volatile int lx_pci_registered;
static bool lx_pool_dirty;

int
lx_prepare(void)
{
	if (lx_base_init() != 0 || lx_pool_init() != 0)
		return (ENOMEM);
	if (lx_pool_dirty) {
		if (lx_pool_reset() != 0)
			return (ENOMEM);
		lx_pool_dirty = false;
	}
	if (system_highpri_wq == NULL)
		system_highpri_wq = alloc_workqueue("wifi-hipri", 0, 1);
	return (system_highpri_wq != NULL ? 0 : ENOMEM);
}

int
lx_start(void)
{
	unsigned long long began;
	int ret;

	if (ath12k_up)
		return (0);
	__atomic_store_n(&lx_stopping, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&lx_last_ab, NULL, __ATOMIC_RELEASE);
	lx_diag_total = 0;
	lx_refill_count = 0;
	lx_refill_dry_logged = false;
	if (lx_prepare() != 0) {
		lx_tell("lx: no thread, or no memory for WCN7850\n");
		return (ENOMEM);
	}
	if (lx_os_option("wifi_quiet"))
		ath12k_debug_mask = 0;
	else if (lx_os_option("wifi_verbose"))
		ath12k_debug_mask = 0x00001376u; /* WMI|HTC|MAC|BOOT|QMI|MGMT|REG|PCI */
	else
		ath12k_debug_mask = 0x00000260u; /* BOOT|QMI|REG (quiet per-packet/scan logs) */

	lx_tell("lx: starting ath12k PCIe driver for WCN7850\n");
	lx_mhi_clear_crash();
	lx_pool_dirty = true;
	__atomic_store_n(&lx_pci_registered, 1, __ATOMIC_RELEASE);
	ret = ath12k_wifi7_pci_init();
	lx_tell("lx: ath12k_wifi7_pci_init returned %d\n", ret);
	if (ret != 0) {
		__atomic_store_n(&lx_stopping, 1, __ATOMIC_SEQ_CST);
		__atomic_store_n(&lx_last_ab, NULL, __ATOMIC_SEQ_CST);
		while (__atomic_load_n(&lx_refill_busy, __ATOMIC_ACQUIRE) != 0)
			lx_pause_ms(1);
		ath12k_wifi7_pci_exit();
		__atomic_store_n(&lx_pci_registered, 0, __ATOMIC_RELEASE);
		return (ret < 0 ? -ret : ret);
	}

	began = lx_os_nanoseconds();
	while (!lx_station_ready() && !lx_mhi_crashed() &&
	       !__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE) &&
	       lx_os_nanoseconds() - began < 45000000000ull)
		lx_pause_ms(20);

	if (__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE)) {
		lx_tell("lx: stop requested before WCN7850 mac_register\n");
		return (ECANCELED);
	}
	if (!lx_station_ready()) {
		bool crashed = lx_mhi_crashed();
		if (crashed)
			lx_tell("lx: aborting mac_register wait early after MHI SYS_ERROR/RDDM (%llu ms)\n",
			    (lx_os_nanoseconds() - began) / 1000000ull);
		else
			lx_tell("lx: ath12k did not reach mac_register within 45 s\n");
		lx_stop();
		return (crashed ? EIO : ETIMEDOUT);
	}

	ath12k_up = true;
	lx_tell("lx: WCN7850 ready %llu ms after PCIe probe\n",
	    (lx_os_nanoseconds() - began) / 1000000ull);

	if (lx_os_option("wifi_station")) {
		if ((ret = lx_station_offer()) == 0)
			return (0);
	} else if (lx_os_option("wifi_join")) {
		if ((ret = lx_station_join()) == 0) {
			if (lx_os_option("wifi_hold")) {
				for (unsigned s = 0; s < lx_os_option("wifi_hold") * 10u &&
				     !__atomic_load_n(&lx_stopping, __ATOMIC_ACQUIRE); s++)
					lx_pause_ms(100);
				lx_station_say();
			}
			return (0);
		}
	} else if (lx_os_option("wifi_scan")) {
		ret = lx_station_scan();
	} else {
		ret = 0;
	}

	lx_stop();
	return (ret);
}

void
lx_stop(void)
{
	bool was_up = ath12k_up;

	if (!was_up && !__atomic_load_n(&lx_pci_registered, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&lx_stopping, 1, __ATOMIC_SEQ_CST);
		return;
	}
	ath12k_up = false;
	if (was_up) {
		lx_tell("lx: stop withdrawing station\n");
		lx_station_withdraw();
		lx_tell("lx: stop leaving station\n");
		lx_station_leave();
	}
	__atomic_store_n(&lx_in_remove, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&lx_stopping, 1, __ATOMIC_SEQ_CST);
	__atomic_store_n(&lx_last_ab, NULL, __ATOMIC_SEQ_CST);
	lx_os_lock();
	lx_os_wakeup(&lx_napi.wake);
	lx_os_wakeup(&lx_wiphy_wq.wake);
	lx_os_unlock();
	while (__atomic_load_n(&lx_refill_busy, __ATOMIC_ACQUIRE) != 0)
		lx_pause_ms(1);
	if (__atomic_exchange_n(&lx_pci_registered, 0, __ATOMIC_ACQ_REL)) {
		lx_tell("lx: stop calling pci_exit\n");
		ath12k_wifi7_pci_exit();
	}
	__atomic_store_n(&lx_in_remove, 0, __ATOMIC_RELEASE);
	lx_tell("lx: WCN7850 stopped\n");
}

#undef regulatory_set_wiphy_regd
int
lx12_regulatory_set_wiphy_regd(struct wiphy *wiphy, struct linuxkpi_ieee80211_regdomain *regd)
{
	struct ieee80211_hw *hw = wiphy != NULL ? linuxkpi_wiphy_to_ieee80211_hw(wiphy) : NULL;
	struct ath12k_hw *ah = hw != NULL ? (struct ath12k_hw *)hw->priv : NULL;

	/*
	 * ath12k_regd_update() skips 5 GHz when ar->supports_6ghz is set and only consults
	 * ab->reg_freq_6ghz; on WCN7850 in regions without 6 GHz rules (e.g. CN) that leaves
	 * ar->freq_range stuck at 2402..2482 MHz and drops all 5 GHz scan channels.
	 */
	if (ah != NULL && ah->hw == hw && ah->num_radio > 0u && ah->num_radio <= MAX_RADIOS) {
		for (u8 i = 0; i < ah->num_radio; i++) {
			struct ath12k *ar = &ah->radio[i];

			if (ar->ab != NULL && ar->pdev != NULL && ar->supports_6ghz &&
			    (ar->pdev->cap.supported_bands & WMI_HOST_WLAN_5GHZ_CAP) &&
			    ar->ab->reg_freq_5ghz.end_freq > ar->ab->reg_freq_5ghz.start_freq) {
				u32 phy_id = (ar->ab->hw_params != NULL && ar->ab->hw_params->single_pdev_only) ?
				    ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id : ar->pdev_idx;

				if (phy_id < MAX_RADIOS) {
					const struct ath12k_wmi_hal_reg_capabilities_ext_arg *reg_cap =
					    &ar->ab->hal_reg_cap[phy_id];
					u32 freq_low = max(reg_cap->low_5ghz_chan, ar->ab->reg_freq_5ghz.start_freq);
					u32 freq_high = min(reg_cap->high_5ghz_chan, ar->ab->reg_freq_5ghz.end_freq);

					if (freq_low <= freq_high &&
					    (ar->freq_range.start_freq == 0u || ar->freq_range.end_freq == 0u ||
					     KHZ_TO_MHZ(ar->freq_range.end_freq) < freq_high ||
					     KHZ_TO_MHZ(ar->freq_range.start_freq) > freq_low)) {
						ath12k_mac_update_freq_range(ar, freq_low, freq_high);
						lx_tell("lx: restored 5 GHz freq_range pdev=%u -> %u..%u MHz\n",
						    i, KHZ_TO_MHZ(ar->freq_range.start_freq),
						    KHZ_TO_MHZ(ar->freq_range.end_freq));
					}
				}
			}
		}
	}
	return (linuxkpi_regulatory_set_wiphy_regd_sync(wiphy, regd));
}

int
lx_transmit(const unsigned char *frame, unsigned long length)
{
	return (ath12k_up ? lx_station_send(frame, length) : ENETDOWN);
}
