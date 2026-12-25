/*
 * hakios.fuxi_wifi.c - Xiaomi 13 (fuxi, SM8550 + WCN7850) runtime Wi-Fi bridge.
 *
 * Bridges Linux ath12k (ath12k.o + wifi/lx) to HakiOS on fuxi when fuxi_pcie=8
 * brings the PCIe 0 link up:
 *   - PCIe config, BAR0, DesignWare iMSI (GIC SPI 141), SMMU stage-1 (80 MiB pool + MSI page)
 *   - QRTR-over-MHI IPCR v1/v2 transport plugged into hakios.qmi.c
 *   - Firmware, MAC, Wi-Fi config (/redwood/fw/wifi.cfg), and network (/redwood/fw/network)
 *     served directly from the bootstrap APFS container (keeping the 607-char cmdline small)
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/hakios.input.h>
#include <sys/hakios.lx.h>
#include "hakios_r924_wifi_corpse.h"
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread);
#include <sys/hakios.lx_pci.h>
#include <sys/hakios.qmi.h>
#include <sys/hakios.qrtr.h>
#include <sys/hakios.sta.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include "hakios.fuxi_pcie.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern void hakios_spmi_lock(void);
extern void hakios_spmi_unlock(void);

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_detach(uint32_t intid);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);
extern void thread_set_thread_name(thread_t thread, const char *name);
extern kern_return_t thread_terminate(thread_t thread);

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern int hakios_lx_prepare(void);
extern int hakios_lx_start(void);
extern void hakios_lx_stop(void);
extern void lx_tx_set_paused(bool paused);
extern int hakios_fb_panel_is_dark(void) __attribute__((weak));
extern void hakios_fuxi_pcie_dark_tick(bool is_dark) __attribute__((weak));
extern void hakios_fuxi_pcie_wake_now(void) __attribute__((weak));
#include "hakios_r954_k57_io_display.h"

#define FWIFI_PCIE0_MSI_INTID   (32u + 141u)    /* SM8550 PCIe 0 DWC iMSI SPI 141, level-high */
#define FWIFI_MAX_VECTORS       32u
#define FWIFI_MAX_CFG           24u
#define FWIFI_QRTR_MAX          (8192u - 32u)   /* fits MHI_IPCR_BUF_SZ (8192 B) with 32 B v1 header */

/* ---- Logging ---------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(fwifi_lck_grp, "hakios-fuxi-wifi");

int
hakios_wifi_say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	return 0;
}

int
hakios_wifi_tell(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	printf("%s", line);
	return 0;
}

/* ---- /redwood/fw/wifi.cfg options & firmware files -------------------------------------------- */

static struct {
	char key[32];
	uint32_t val;
} fwifi_cfg[FWIFI_MAX_CFG];
static unsigned fwifi_cfg_count;
static bool fwifi_cfg_loaded;

static void
fwifi_parse_u32(const char *s, unsigned len, uint32_t *out)
{
	uint32_t v = 0, base = 10u;
	unsigned i = 0;

	if (len >= 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16u;
		i = 2u;
	}
	for (; i < len; i++) {
		char c = s[i];
		uint32_t d;
		if (c >= '0' && c <= '9')
			d = (uint32_t)(c - '0');
		else if (base == 16u && c >= 'a' && c <= 'f')
			d = (uint32_t)(c - 'a' + 10);
		else if (base == 16u && c >= 'A' && c <= 'F')
			d = (uint32_t)(c - 'A' + 10);
		else
			break;
		v = v * base + d;
	}
	*out = v;
}

static void
fwifi_load_cfg(void)
{
	uint64_t size = 0;
	const uint8_t *data;

	if (fwifi_cfg_loaded)
		return;
	fwifi_cfg_loaded = true;
	fwifi_cfg_count = 0;
	data = hakios_image_file("fw", "wifi.cfg", &size, NULL);
	if (data == NULL || size == 0)
		return;
	const char *p = (const char *)data;
	const char *end = p + size;
	while (p < end && fwifi_cfg_count < FWIFI_MAX_CFG) {
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
			p++;
		if (p >= end)
			break;
		const char *eol = p;
		while (eol < end && *eol != '\r' && *eol != '\n')
			eol++;
		if (*p != '#') {
			const char *eq = p;
			while (eq < eol && *eq != '=')
				eq++;
			if (eq > p && eq + 1 < eol) {
				unsigned klen = (unsigned)(eq - p);
				while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t'))
					klen--;
				if (klen > 0 && klen < sizeof(fwifi_cfg[0].key)) {
					memcpy(fwifi_cfg[fwifi_cfg_count].key, p, klen);
					fwifi_cfg[fwifi_cfg_count].key[klen] = '\0';
					const char *vp = eq + 1;
					while (vp < eol && (*vp == ' ' || *vp == '\t'))
						vp++;
					fwifi_parse_u32(vp, (unsigned)(eol - vp), &fwifi_cfg[fwifi_cfg_count].val);
					fwifi_cfg_count++;
				}
			}
		}
		p = eol;
	}
	printf("fuxi-wifi: loaded fw/wifi.cfg (%u option(s))\n", fwifi_cfg_count);
}

uint32_t
hakios_wifi_option(const char *name)
{
	uint32_t val = 0;

	if (name == NULL)
		return 0;
	/* r954-k57 v7 bridge for ath12k_r954.o dynamic WMI STA Power Save & dark ticker */
	if (strcmp(name, "fuxi_panel_dark_now") == 0)
		return (hakios_fb_panel_is_dark != NULL && hakios_fb_panel_is_dark() != 0) ? 1u : 0u;
	if (strcmp(name, "fuxi_ath12k_ps") == 0) {
		static int fuxi_ath12k_ps_cached = -1;
		if (fuxi_ath12k_ps_cached < 0) {
			uint32_t wb1 = 1u, ps = 1u;
			(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			(void)PE_parse_boot_argn("fuxi_ath12k_ps", &ps, sizeof(ps));
			fuxi_ath12k_ps_cached = (wb1 != 0u && ps != 0u) ? 1 : 0;
		}
		return (uint32_t)fuxi_ath12k_ps_cached;
	}
	if (strcmp(name, "fuxi_ath12k_k63") == 0) {
		static int fuxi_ath12k_k63_cached = -1;
		if (fuxi_ath12k_k63_cached < 0) {
			uint32_t wb1 = 1u, k63 = 1u;
			(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			(void)PE_parse_boot_argn("fuxi_ath12k_k63", &k63, sizeof(k63));
			fuxi_ath12k_k63_cached = (wb1 != 0u && k63 != 0u) ? 1 : 0;
		}
		return (uint32_t)fuxi_ath12k_k63_cached;
	}
	if (strcmp(name, "fuxi_ath12k_dark_txp") == 0) {
		static int fuxi_ath12k_dtxp_cached = -1;
		if (fuxi_ath12k_dtxp_cached < 0) {
			uint32_t wb1 = 1u, dtxp = 1u;
			(void)PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			(void)PE_parse_boot_argn("fuxi_ath12k_dark_txp", &dtxp, sizeof(dtxp));
			fuxi_ath12k_dtxp_cached = (wb1 != 0u && dtxp != 0u) ? 1 : 0;
		}
		return (uint32_t)fuxi_ath12k_dtxp_cached;
	}
	if (PE_parse_boot_argn(name, &val, sizeof(val)))
		return val;
	/* 默认忽略历史 fw/wifi.cfg 中的 wifi_ps=1，避免 BMPS 空口休眠造成 70~80% 丢包与 200ms+ 延迟；可通过 boot-arg wifi_ps=1 回退开启 */
	if (strcmp(name, "wifi_ps") == 0)
		return 0;
	if (!fwifi_cfg_loaded)
		fwifi_load_cfg();
	for (unsigned i = 0; i < fwifi_cfg_count; i++) {
		if (strcmp(fwifi_cfg[i].key, name) == 0)
			return fwifi_cfg[i].val;
	}
	/* 未在 boot-arg 或 fw/wifi.cfg 显式覆写时，默认开启 80MHz 频宽与 Block Ack 聚合 */
	/* r921: default-enable wifi_he (802.11ax Wi-Fi 6) alongside wifi_wide/wifi_ba; wifi_he=0 reverts to VHT80 */
	if (strcmp(name, "wifi_wide") == 0 || strcmp(name, "wifi_ba") == 0 ||
	    strcmp(name, "wifi_he") == 0)
		return 1u;
	return 0;
}

const uint8_t *
hakios_wifi_driver_file(const char *name, uint64_t *size)
{
	static const struct {
		const char *req;
		const char *alt;
	} aliases[] = {
		{ "amss.bin",  "amss20.bin" },
		{ "m3.bin",    "phy_ucode20.elf" },
		{ "board.bin", "bd_m3.elf" },
		{ "regdb.bin", "regdb_xiaomi.bin" },
	};
	const char *base, *slash;
	const uint8_t *data;
	uint64_t len = 0;

	if (name == NULL || size == NULL)
		return NULL;
	*size = 0;
	slash = strrchr(name, '/');
	base = slash ? slash + 1 : name;

	data = hakios_image_file("fw", base, &len, NULL);
	if (data != NULL) {
		*size = len;
		return data;
	}
	for (unsigned i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
		if (strcmp(base, aliases[i].req) == 0) {
			data = hakios_image_file("fw", aliases[i].alt, &len, NULL);
			if (data != NULL) {
				*size = len;
				return data;
			}
		}
	}
	return NULL;
}

static int
fwifi_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool
fwifi_parse_mac(const char *s, unsigned len, uint8_t out[6])
{
	uint8_t parsed[6];
	unsigned n = 0, i = 0;

	while (i < len && n < 6) {
		if (s[i] == ':' || s[i] == '-' || s[i] == ' ' || s[i] == '\t') {
			i++;
			continue;
		}
		if (i + 1 >= len)
			return false;
		int hi = fwifi_hex_nibble(s[i]);
		int lo = fwifi_hex_nibble(s[i + 1]);
		if (hi < 0 || lo < 0)
			return false;
		parsed[n++] = (uint8_t)((hi << 4) | lo);
		i += 2;
	}
	if (n != 6)
		return false;
	memcpy(out, parsed, 6);
	return true;
}

bool
hakios_wifi_radio_address(uint8_t *address)
{
	static const uint8_t fallback[6] = { 0x02, 0x78, 0x50, 0x13, 0x00, 0x01 };
	char arg[32] = { 0 };
	uint64_t size = 0;
	const uint8_t *file;

	if (address == NULL)
		return false;
	if (PE_parse_boot_argn("wifi_mac", arg, sizeof(arg)) &&
	    fwifi_parse_mac(arg, (unsigned)strlen(arg), address))
		return true;
	file = hakios_image_file("fw", "mac", &size, NULL);
	if (file != NULL) {
		if (size == 6) {
			memcpy(address, file, 6);
			return true;
		}
		if (size >= 17 && fwifi_parse_mac((const char *)file, (unsigned)min(size, 32ull), address))
			return true;
	}
	memcpy(address, fallback, 6);
	return true;
}

static bool
fwifi_ascii_isspace(uint8_t c)
{
	return c == ' ' || c == '\t';
}

static uint8_t
fwifi_ascii_lower(uint8_t c)
{
	return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}

static bool
fwifi_strip_kv_prefix(const uint8_t **p, unsigned *len, const char * const *keys, unsigned key_count)
{
	const uint8_t *s = *p;
	unsigned n = *len;

	for (unsigned k = 0; k < key_count; k++) {
		const char *key = keys[k];
		unsigned kl = (unsigned)strlen(key);
		unsigned i = 0;

		if (n <= kl)
			continue;
		while (i < kl && fwifi_ascii_lower(s[i]) == (uint8_t)key[i])
			i++;
		if (i != kl)
			continue;
		while (i < n && fwifi_ascii_isspace(s[i]))
			i++;
		if (i >= n || s[i] != '=')
			continue;
		i++;
		while (i < n && fwifi_ascii_isspace(s[i]))
			i++;
		s += i;
		n -= i;
		while (n > 0 && fwifi_ascii_isspace(s[n - 1]))
			n--;
		if (n >= 2 && ((s[0] == '"' && s[n - 1] == '"') || (s[0] == '\'' && s[n - 1] == '\''))) {
			s++;
			n -= 2;
		}
		*p = s;
		*len = n;
		return true;
	}
	return false;
}

bool
hakios_wifi_network(uint8_t *name, unsigned *name_length, uint8_t *passphrase, unsigned *pass_length)
{
	static const char * const ssid_keys[] = { "ssid", "network", "name" };
	static const char * const psk_keys[] = { "passphrase", "password", "psk", "pass" };
	uint64_t size = 0;
	const uint8_t *data;
	unsigned i = 0, lines = 0, comments = 0, n1 = 0, n2 = 0;
	const uint8_t *v1 = NULL, *v2 = NULL;
	unsigned l1 = 0, l2 = 0;
	bool kv1 = false, kv2 = false;

	if (name == NULL || name_length == NULL || passphrase == NULL || pass_length == NULL)
		return false;
	data = hakios_image_file("fw", "network", &size, NULL);
	if (data == NULL || size == 0) {
		printf("fuxi-wifi: fw/network missing or empty (present=%u size=%llu)\n",
		    data != NULL ? 1u : 0u, (unsigned long long)size);
		return false;
	}
	if (size >= 3 && data[0] == 0xefu && data[1] == 0xbbu && data[2] == 0xbfu)
		i = 3;
	while (i < size) {
		unsigned line_start = i, line_end, trim_start, trim_end;

		while (i < size && data[i] != '\n' && data[i] != '\r')
			i++;
		line_end = i;
		if (i < size && data[i] == '\r')
			i++;
		if (i < size && data[i] == '\n')
			i++;

		trim_start = line_start;
		while (trim_start < line_end && fwifi_ascii_isspace(data[trim_start]))
			trim_start++;
		trim_end = line_end;
		while (trim_end > trim_start && fwifi_ascii_isspace(data[trim_end - 1]))
			trim_end--;
		if (trim_start >= trim_end)
			continue;
		if (data[trim_start] == '#' || data[trim_start] == ';' ||
		    (trim_end - trim_start >= 2 && data[trim_start] == '/' && data[trim_start + 1] == '/')) {
			comments++;
			continue;
		}
		lines++;
		if (lines == 1) {
			v1 = data + trim_start;
			l1 = trim_end - trim_start;
			kv1 = fwifi_strip_kv_prefix(&v1, &l1, ssid_keys, 3);
			if (!kv1) {
				v1 = data + line_start;
				l1 = line_end - line_start;
			}
		} else if (lines == 2) {
			v2 = data + trim_start;
			l2 = trim_end - trim_start;
			kv2 = fwifi_strip_kv_prefix(&v2, &l2, psk_keys, 4);
			if (!kv2) {
				v2 = data + line_start;
				l2 = line_end - line_start;
			}
		} else {
			/* If earlier lines were long un-prefixed note lines, slide forward to the trailing valid pair */
			if (l1 > *name_length || l2 > *pass_length || l2 < 8) {
				const uint8_t *vn = data + trim_start;
				unsigned ln = trim_end - trim_start;
				bool kvn = kv1 ? fwifi_strip_kv_prefix(&vn, &ln, psk_keys, 4) :
				    (fwifi_strip_kv_prefix(&vn, &ln, ssid_keys, 3) || fwifi_strip_kv_prefix(&vn, &ln, psk_keys, 4));
				if (!kvn) {
					vn = data + line_start;
					ln = line_end - line_start;
				}
				v1 = v2;
				l1 = l2;
				kv1 = kv2;
				v2 = vn;
				l2 = ln;
				kv2 = kvn;
			}
		}
	}
	if (v1 != NULL && l1 > 0 && l1 <= *name_length && v2 != NULL && l2 >= 8 && l2 <= *pass_length) {
		n1 = l1;
		n2 = l2;
		memcpy(name, v1, n1);
		memcpy(passphrase, v2, n2);
		*name_length = n1;
		*pass_length = n2;
		printf("fuxi-wifi: fw/network parsed (size=%llu comments=%u lines=%u kv=%u/%u ssid_len=%u psk_len=%u)\n",
		    (unsigned long long)size, comments, lines, kv1 ? 1u : 0u, kv2 ? 1u : 0u, n1, n2);
		return true;
	}
	printf("fuxi-wifi: fw/network rejected (size=%llu comments=%u lines=%u l1=%u max1=%u l2=%u max2=%u)\n",
	    (unsigned long long)size, comments, lines, l1, *name_length, l2, *pass_length);
	return false;
}

/* ---- SMMU / Legacy ath11k Compatibility Hooks ------------------------------------------------- */

static struct {
	bool			started;
	bool			stopping;
	bool			restarting;
	bool			hold_sleeping;
	bool			lx_stopped;
	bool			pcie_stopped;
	bool			pci_attached;
	bool			msi_active;
	uint64_t		msi_iova;
	uint32_t		nvec;

	/* Interrupt demux (SPI 141 or iMSI poll -> worker thread) */
	bool			spi_attached;
	bool			spi_fallback_pending;
	bool			irq_stop;
	uint32_t		irq_spurious_streak;
	thread_t		irq_thread;
	bool			irq_thread_exited;
	uint32_t		irq_mask_hw;
	uint32_t		irq_pending;
	void			(*vec_fn[FWIFI_MAX_VECTORS])(void *);
	void			*vec_arg[FWIFI_MAX_VECTORS];
	uint32_t		vec_hits[FWIFI_MAX_VECTORS];

	/* Main start thread */
	thread_t		start_thread;
	bool			start_exited;
} fwifi = {
	.irq_mask_hw = 0xffffffffu,
};

static LCK_MTX_DECLARE(fwifi_irq_lock, &fwifi_lck_grp);

static bool
fwifi_wait_flag_ms(bool *flag, unsigned timeout_ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	while (!*flag) {
		wait_result_t wr = lck_mtx_sleep_deadline(&fwifi_irq_lock, LCK_SLEEP_DEFAULT,
		    flag, THREAD_UNINT, deadline);
		if (wr == THREAD_TIMED_OUT && !*flag)
			return false;
	}
	return true;
}

bool
hakios_wifi_radio_map(uint64_t physical, uint64_t size, unsigned long long *address)
{
	uint64_t iova = 0, msi_iova = 0;

	if (address == NULL)
		return false;
	if (!hakios_fuxi_pcie_smmu_map_wifi(physical, size, &iova, &msi_iova))
		return false;
	fwifi.msi_iova = msi_iova;
	*address = iova;
	return true;
}

bool
hakios_wifi_radio_msi(__unused unsigned long long *address, __unused uint32_t *data, __unused uint32_t *first_spi)
{
	return false;
}

bool
hakios_wifi_dsp_is_up(void)
{
	return false;
}

/* ---- SPI 141 / DesignWare iMSI Interrupt Demux ------------------------------------------------ */

static void
fwifi_imsi_isr(__unused void *context, __unused uint32_t intid)
{
	uint32_t mask = os_atomic_load(&fwifi.irq_mask_hw, acquire);
	uint32_t active = hakios_fuxi_pcie_imsi_poll_ack(mask);

	if (active != 0u) {
		os_atomic_store(&fwifi.irq_spurious_streak, 0u, relaxed);
		os_atomic_or(&fwifi.irq_pending, active, relaxed);
		thread_wakeup((event_t)&fwifi.irq_pending);
		return;
	}
	/* Level-high SPI 141: mask and fall back to polling if an unexpected storm occurs. */
	if (os_atomic_inc_orig(&fwifi.irq_spurious_streak, relaxed) + 1u >= 2000u) {
		gic_v3_spi_mask(FWIFI_PCIE0_MSI_INTID);
		fwifi.spi_attached = false;
		os_atomic_store(&fwifi.spi_fallback_pending, true, release);
		thread_wakeup((event_t)&fwifi.irq_pending);
	}
}

static void
fwifi_irq_worker(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t idle_polls = 0;

	while (!os_atomic_load(&fwifi.irq_stop, acquire)) {
		if (os_atomic_xchg(&fwifi.spi_fallback_pending, false, acq_rel)) {
			printf("fuxi-wifi: WARNING: GIC SPI %u spurious storm (>=2000); masked and fell back to iMSI polling\n",
			    FWIFI_PCIE0_MSI_INTID - 32u);
		}
		uint32_t mask = os_atomic_load(&fwifi.irq_mask_hw, acquire);
		uint32_t pending = os_atomic_xchg(&fwifi.irq_pending, 0u, acquire);

		pending |= hakios_fuxi_pcie_imsi_poll_ack(mask);
		pending &= ~mask;
		if (pending != 0u) {
			void (*fn_snap[FWIFI_MAX_VECTORS])(void *);
			void *arg_snap[FWIFI_MAX_VECTORS];
			uint32_t active = pending;

			idle_polls = 0;
			/* 单次持锁快照全部待处理向量，避免按 bit 反复抢放 fwifi_irq_lock */
			lck_mtx_lock(&fwifi_irq_lock);
			for (uint32_t v = 0; v < FWIFI_MAX_VECTORS && active != 0u; v++) {
				if (!(active & (1u << v))) {
					fn_snap[v] = NULL;
					arg_snap[v] = NULL;
					continue;
				}
				fn_snap[v] = fwifi.vec_fn[v];
				arg_snap[v] = fwifi.vec_arg[v];
				active &= ~(1u << v);
			}
			lck_mtx_unlock(&fwifi_irq_lock);

			for (uint32_t v = 0; v < FWIFI_MAX_VECTORS && pending != 0u; v++) {
				if (!(pending & (1u << v)))
					continue;
				if (fn_snap[v] != NULL) {
					os_atomic_inc(&fwifi.vec_hits[v], relaxed);
					fn_snap[v](arg_snap[v]);
				}
				pending &= ~(1u << v);
			}
			continue;
		}
		if (os_atomic_load(&fwifi.irq_stop, acquire))
			break;

		/* 硬中断已挂接时兜底放宽至 200ms (亮屏 5Hz) / 500ms (Wave B1 暗屏 2Hz)，真实收发包仍由 SPI 141 0ms 瞬醒 */
		static int fwifi_dark_poll_cached = -1;
		static uint32_t fwifi_k57_ps_en = 1u;
		if (fwifi_dark_poll_cached < 0) {
			uint32_t wb1 = 1u, v = 1u;
			PE_parse_boot_argn("wb1", &wb1, sizeof(wb1));
			PE_parse_boot_argn("fuxi_dark_poll", &v, sizeof(v));
			PE_parse_boot_argn("fuxi_wifi_ps", &fwifi_k57_ps_en, sizeof(fwifi_k57_ps_en));
			if (wb1 == 0u) { fwifi_k57_ps_en = 0u; }
			fwifi_dark_poll_cached = (wb1 != 0u && v != 0u) ? 1 : 0;
			printf("fuxi-wifi: r954-k57 dark-standby armed (wifi_ps=%u dark_poll_us=%u)\n",
			    fwifi_k57_ps_en,
			    hakios_k57_wifi_irq_wait_us(fwifi_k57_ps_en, fwifi_dark_poll_cached != 0, true));
		}
		uint32_t wait_us;
		if (fwifi.spi_attached) {
			bool is_dark = (hakios_fb_panel_is_dark != NULL) && (hakios_fb_panel_is_dark() != 0);
			if (hakios_fuxi_pcie_dark_tick != NULL) {
				hakios_fuxi_pcie_dark_tick(is_dark);
			}
			wait_us = hakios_k57_wifi_irq_wait_us(fwifi_k57_ps_en, fwifi_dark_poll_cached != 0, is_dark);
		} else {
			if (idle_polls < 40u) {
				wait_us = 500u;
			} else if (idle_polls < 80u) {
				wait_us = 1000u;
			} else if (idle_polls < 140u) {
				wait_us = 2000u;
			} else if (idle_polls < 200u) {
				wait_us = 4000u;
			} else {
				wait_us = 8000u;
			}
			if (idle_polls < 220u) {
				idle_polls++;
			}
		}

		uint64_t deadline;
		clock_interval_to_deadline(wait_us, NSEC_PER_USEC, &deadline);
		assert_wait_deadline((event_t)&fwifi.irq_pending, THREAD_UNINT, deadline);
		if (os_atomic_load(&fwifi.irq_stop, acquire) ||
		    os_atomic_load(&fwifi.irq_pending, acquire) != 0u) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			idle_polls = 0;
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	lck_mtx_lock(&fwifi_irq_lock);
	fwifi.irq_thread_exited = true;
	wakeup(&fwifi.irq_thread_exited);
	lck_mtx_unlock(&fwifi_irq_lock);
	thread_terminate(current_thread());
}

static int
fwifi_irq_prepare(void)
{
	if (fwifi.irq_thread == THREAD_NULL) {
		uint32_t use_spi = hakios_wifi_option("wifi_irq");

		os_atomic_store(&fwifi.irq_stop, false, release);
		os_atomic_store(&fwifi.irq_pending, 0u, release);
		os_atomic_store(&fwifi.irq_spurious_streak, 0u, release);
		os_atomic_store(&fwifi.spi_fallback_pending, false, release);
		os_atomic_store(&fwifi.irq_mask_hw, 0xffffffffu, release);
		fwifi.irq_thread_exited = false;
		uint32_t hi_pri_en = 1u;
		PE_parse_boot_argn("wifi_hi_pri", &hi_pri_en, sizeof(hi_pri_en));
		kern_return_t irq_kr = hakios_r924_wifi_use_hi_pri(hi_pri_en)
		    ? kernel_thread_start_priority(fwifi_irq_worker, NULL, HAKIOS_R924_WIFI_THREAD_PRI, &fwifi.irq_thread)
		    : kernel_thread_start(fwifi_irq_worker, NULL, &fwifi.irq_thread);
		if (irq_kr != KERN_SUCCESS) {
			fwifi.irq_thread = THREAD_NULL;
			return -ENOMEM;
		}
		thread_set_thread_name(fwifi.irq_thread, "fuxi-wifi-irq");
		if (use_spi != 0u) {
			printf("fuxi-wifi: attaching level GIC SPI %u (intid %u)\n",
			    FWIFI_PCIE0_MSI_INTID - 32u, FWIFI_PCIE0_MSI_INTID);
			if (gic_v3_spi_attach(FWIFI_PCIE0_MSI_INTID, false, fwifi_imsi_isr, NULL) != KERN_SUCCESS) {
				printf("fuxi-wifi: GIC SPI attach failed; using 1 ms iMSI polling\n");
				fwifi.spi_attached = false;
				return 0;
			}
			gic_v3_spi_unmask(FWIFI_PCIE0_MSI_INTID);
			fwifi.spi_attached = true;
			printf("fuxi-wifi: attached level GIC SPI %u (intid %u)\n",
			    FWIFI_PCIE0_MSI_INTID - 32u, FWIFI_PCIE0_MSI_INTID);
		} else {
			fwifi.spi_attached = false;
			printf("fuxi-wifi: using 1 ms DWC iMSI polling (wifi_irq=0)\n");
		}
	}
	return 0;
}

static void
fwifi_irq_teardown(bool quiesce)
{
	os_atomic_store(&fwifi.irq_mask_hw, 0xffffffffu, release);
	hakios_fuxi_pcie_imsi_set_mask(0xffffffffu);
	if (fwifi.spi_attached) {
		gic_v3_spi_mask(FWIFI_PCIE0_MSI_INTID);
		gic_v3_spi_detach(FWIFI_PCIE0_MSI_INTID);
		fwifi.spi_attached = false;
	}
	if (quiesce)
		return;
	if (fwifi.irq_thread != THREAD_NULL) {
		os_atomic_store(&fwifi.irq_stop, true, release);
		thread_wakeup((event_t)&fwifi.irq_pending);
		lck_mtx_lock(&fwifi_irq_lock);
		bool exited = fwifi_wait_flag_ms(&fwifi.irq_thread_exited, 1000u);
		lck_mtx_unlock(&fwifi_irq_lock);
		if (exited) {
			thread_deallocate(fwifi.irq_thread);
			fwifi.irq_thread = THREAD_NULL;
		} else {
			printf("fuxi-wifi: warning: irq worker did not exit within 1000 ms\n");
		}
	}
}

/* ---- sys/hakios.lx_pci.h Implementation ------------------------------------------------------- */

void *
lx_pci_attach(unsigned short *vendor, unsigned short *device, int *domain)
{
	uint32_t id;

	if (!hakios_fuxi_pcie_wifi_ready())
		return NULL;
	id = hakios_fuxi_pcie_result()->vendor_device;
	if ((id & 0xffffu) != 0x17cbu || (id >> 16) != 0x1107u)
		return NULL;
	if (vendor)
		*vendor = (unsigned short)(id & 0xffffu);
	if (device)
		*device = (unsigned short)(id >> 16);
	if (domain)
		*domain = 0;
	fwifi.pci_attached = true;
	return &fwifi;
}

void
lx_pci_detach(void *pci)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return;
	fwifi_irq_teardown(false);
	hakios_fuxi_pcie_msi_setup(false, 0, 0, NULL);
	fwifi.msi_active = false;
	fwifi.nvec = 0;
	fwifi.pci_attached = false;
}

int
lx_pci_config_read(void *pci, unsigned offset, unsigned size, unsigned *value)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return ENODEV;
	return hakios_fuxi_pcie_cfg_read(offset, size, value) == 0 ? 0 : EIO;
}

int
lx_pci_config_write(void *pci, unsigned offset, unsigned size, unsigned value)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return ENODEV;
	return hakios_fuxi_pcie_cfg_write(offset, size, value) == 0 ? 0 : EIO;
}

int
lx_pci_enable(void *pci, int bus_master)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return ENODEV;
	return hakios_fuxi_pcie_enable(bus_master) == 0 ? 0 : EIO;
}

void
lx_pci_disable(void *pci)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return;
	hakios_fuxi_pcie_disable();
}

unsigned long
lx_pci_bar_length(void *pci, int bar)
{
	if (pci != &fwifi || !fwifi.pci_attached || bar != 0)
		return 0ul;
	return (unsigned long)hakios_fuxi_pcie_bar0_len();
}

volatile void *
lx_pci_bar_map(void *pci, int bar)
{
	if (pci != &fwifi || !fwifi.pci_attached || bar != 0)
		return NULL;
	return hakios_fuxi_pcie_bar0_map();
}

int
lx_pci_vectors(void *pci, int wanted, int *msi)
{
	uint32_t granted = 0;

	if (pci != &fwifi || !fwifi.pci_attached || wanted <= 0 || fwifi.msi_iova == 0)
		return -EINVAL;
	/* Mask/clear DWC iMSI before attaching SPI 141 or starting the poll worker. */
	if (hakios_fuxi_pcie_msi_setup(true, (uint32_t)wanted, (uint32_t)fwifi.msi_iova, &granted) != 0)
		return -ENOSPC;
	if (fwifi_irq_prepare() != 0) {
		hakios_fuxi_pcie_msi_setup(false, 0, 0, NULL);
		return -EIO;
	}
	if (granted > FWIFI_MAX_VECTORS)
		granted = FWIFI_MAX_VECTORS;
	fwifi.nvec = granted;
	fwifi.msi_active = true;
	if (msi != NULL)
		*msi = 1;
	return (int)granted;
}

void
lx_pci_vectors_free(void *pci)
{
	if (pci != &fwifi || !fwifi.pci_attached)
		return;
	fwifi_irq_teardown(false);
	hakios_fuxi_pcie_msi_setup(false, 0, 0, NULL);
	lck_mtx_lock(&fwifi_irq_lock);
	bzero(fwifi.vec_fn, sizeof(fwifi.vec_fn));
	bzero(fwifi.vec_arg, sizeof(fwifi.vec_arg));
	lck_mtx_unlock(&fwifi_irq_lock);
	fwifi.msi_active = false;
	fwifi.nvec = 0;
}

int
lx_pci_handler(void *pci, int n, void (*handler)(void *argument), void *argument, int masked)
{
	uint32_t bit;

	if (pci != &fwifi || !fwifi.pci_attached || n < 0 || (uint32_t)n >= FWIFI_MAX_VECTORS)
		return -EINVAL;
	bit = 1u << (uint32_t)n;
	lck_mtx_lock(&fwifi_irq_lock);
	fwifi.vec_fn[n] = handler;
	fwifi.vec_arg[n] = argument;
	lck_mtx_unlock(&fwifi_irq_lock);

	if (handler == NULL || masked) {
		os_atomic_or(&fwifi.irq_mask_hw, bit, acq_rel);
	} else {
		os_atomic_andnot(&fwifi.irq_mask_hw, bit, acq_rel);
	}
	hakios_fuxi_pcie_imsi_set_mask(os_atomic_load(&fwifi.irq_mask_hw, acquire));
	if (handler != NULL && !masked) {
		uint32_t latched = hakios_fuxi_pcie_imsi_poll_ack(~bit) & bit;
		if (latched) {
			os_atomic_or(&fwifi.irq_pending, latched, relaxed);
			thread_wakeup((event_t)&fwifi.irq_pending);
		}
	}
	return 0;
}

void
lx_pci_mask(void *pci, int n)
{
	uint32_t bit;

	if (pci != &fwifi || n < 0 || (uint32_t)n >= FWIFI_MAX_VECTORS)
		return;
	bit = 1u << (uint32_t)n;
	os_atomic_or(&fwifi.irq_mask_hw, bit, acq_rel);
	hakios_fuxi_pcie_imsi_set_mask(os_atomic_load(&fwifi.irq_mask_hw, acquire));
}

void
lx_pci_unmask(void *pci, int n)
{
	uint32_t bit, latched;

	if (pci != &fwifi || n < 0 || (uint32_t)n >= FWIFI_MAX_VECTORS)
		return;
	bit = 1u << (uint32_t)n;
	os_atomic_andnot(&fwifi.irq_mask_hw, bit, acq_rel);
	hakios_fuxi_pcie_imsi_set_mask(os_atomic_load(&fwifi.irq_mask_hw, acquire));
	latched = hakios_fuxi_pcie_imsi_poll_ack(~bit) & bit;
	if (latched) {
		os_atomic_or(&fwifi.irq_pending, latched, relaxed);
		thread_wakeup((event_t)&fwifi.irq_pending);
	}
}

int
lx_pci_dma_bits(void *pci, int asked, int *given)
{
	(void)pci;
	if (given != NULL)
		*given = (asked >= 36) ? 36 : 32;
	return 0;
}

int
lx_pci_power(void *pci, int on)
{
	(void)pci;
	(void)on;
	return 0;
}

/* ---- QRTR-over-MHI IPCR Transport (sys/hakios.qrtr.h + lx_os_qrtr_*) ------------------------- */

enum {
	FWIFI_QRTR_US		= 1u,
	FWIFI_QRTR_CONTROL	= 0xfffffffeu,
	FWIFI_QRTR_FIRST_PORT	= 0x4000u,
	FWIFI_QRTR_MAX_PORTS	= 8u,
	FWIFI_QRTR_MAX_LOOKUPS	= 4u,
	FWIFI_QRTR_MAX_SERVERS	= 32u,
};

enum {
	FWIFI_QRTR_DATA		= 1u,
	FWIFI_QRTR_HELLO	= 2u,
	FWIFI_QRTR_BYE		= 3u,
	FWIFI_QRTR_NEW_SERVER	= 4u,
	FWIFI_QRTR_DEL_SERVER	= 5u,
	FWIFI_QRTR_DEL_CLIENT	= 6u,
	FWIFI_QRTR_RESUME_TX	= 7u,
};

struct __attribute__((packed)) fwifi_qrtr_hdr_v1 {
	uint32_t version;
	uint32_t type;
	uint32_t from_node;
	uint32_t from_port;
	uint32_t confirm;
	uint32_t size;
	uint32_t to_node;
	uint32_t to_port;
};

struct __attribute__((packed)) fwifi_qrtr_ctrl {
	uint32_t command;
	uint32_t words[4];
};

struct hakios_qrtr_port {
	uint32_t		number;
	hakios_qrtr_receive_t	receive;
	hakios_qrtr_server_t	server;
	void			*context;
	struct {
		bool		asked;
		uint32_t	service;
		uint32_t	instance;
	} lookups[FWIFI_QRTR_MAX_LOOKUPS];
};

static struct {
	int (*send_fn)(const void *data, unsigned long length);
	uint32_t next_port;
	uint32_t peer_node;
	bool hello_replied;
	struct hakios_qrtr_port ports[FWIFI_QRTR_MAX_PORTS];
	struct {
		bool		there;
		uint32_t	service;
		uint32_t	instance;
		uint32_t	node;
		uint32_t	port;
	} servers[FWIFI_QRTR_MAX_SERVERS];
} fwifi_qrtr = {
	.next_port = FWIFI_QRTR_FIRST_PORT,
};

static LCK_MTX_DECLARE(fwifi_qrtr_lock, &fwifi_lck_grp);

static int
fwifi_qrtr_out(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length)
{
	int (*tx)(const void *, unsigned long);
	uint32_t padded = (length + 3u) & ~3u;
	struct fwifi_qrtr_hdr_v1 *pkt;
	size_t total = sizeof(*pkt) + padded;
	int rc;

	if (length == 0 || length > FWIFI_QRTR_MAX)
		return EMSGSIZE;
	lck_mtx_lock(&fwifi_qrtr_lock);
	tx = fwifi_qrtr.send_fn;
	lck_mtx_unlock(&fwifi_qrtr_lock);
	if (tx == NULL)
		return ENXIO;

	pkt = kalloc_data(total, Z_WAITOK | Z_ZERO);
	if (pkt == NULL)
		return ENOMEM;
	pkt->version = 1u;
	pkt->type = type;
	pkt->from_node = FWIFI_QRTR_US;
	pkt->from_port = from_port;
	pkt->confirm = 0u;
	pkt->size = length;
	pkt->to_node = to_node;
	pkt->to_port = to_port;
	memcpy(pkt + 1, data, length);
	rc = tx(pkt, (unsigned long)total);
	kfree_data(pkt, total);
	{
		static uint32_t qrtr_tx_cnt;
		if (qrtr_tx_cnt < 32u || rc != 0) {
			qrtr_tx_cnt++;
			printf("fuxi-wifi: qrtr tx#%u type=%u from=%u to=%u:%u len=%u total=%zu rc=%d\n",
			    qrtr_tx_cnt, type, from_port, to_node, to_port, length, total, rc);
		}
	}
	return rc;
}

static bool
fwifi_qrtr_matches(uint32_t want_svc, uint32_t want_inst, uint32_t svc, uint32_t inst)
{
	return svc == want_svc && (want_inst == 0 || inst == want_inst);
}

static void
fwifi_qrtr_notify_service(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port_num, bool arrived)
{
	for (unsigned p = 0; p < FWIFI_QRTR_MAX_PORTS; p++) {
		for (unsigned l = 0; l < FWIFI_QRTR_MAX_LOOKUPS; l++) {
			hakios_qrtr_server_t cb = NULL;
			void *ctx = NULL;

			lck_mtx_lock(&fwifi_qrtr_lock);
			if (fwifi_qrtr.ports[p].number != 0 && fwifi_qrtr.ports[p].lookups[l].asked &&
			    fwifi_qrtr_matches(fwifi_qrtr.ports[p].lookups[l].service,
				fwifi_qrtr.ports[p].lookups[l].instance, svc, inst)) {
				cb = fwifi_qrtr.ports[p].server;
				ctx = fwifi_qrtr.ports[p].context;
			}
			lck_mtx_unlock(&fwifi_qrtr_lock);
			if (cb != NULL)
				cb(ctx, arrived, svc, inst & 0xffu, inst >> 8, node, port_num);
		}
	}
}

static void
fwifi_qrtr_handle_ctrl(const struct fwifi_qrtr_hdr_v1 *hdr, const struct fwifi_qrtr_ctrl *ctrl)
{
	struct fwifi_qrtr_ctrl hello = { .command = FWIFI_QRTR_HELLO };

	switch (ctrl->command) {
	case FWIFI_QRTR_HELLO: {
		bool send_hello = false;
		lck_mtx_lock(&fwifi_qrtr_lock);
		if (!fwifi_qrtr.hello_replied) {
			fwifi_qrtr.hello_replied = true;
			send_hello = true;
		}
		lck_mtx_unlock(&fwifi_qrtr_lock);
		if (send_hello) {
			int rc = fwifi_qrtr_out(FWIFI_QRTR_HELLO, FWIFI_QRTR_CONTROL,
			    hdr->from_node, FWIFI_QRTR_CONTROL, &hello, sizeof(hello));
			printf("fuxi-wifi: qrtr HELLO from node %u; reply rc=%d\n", hdr->from_node, rc);
		}
		break;
	}
	case FWIFI_QRTR_NEW_SERVER: {
		int found = -1;
		uint32_t svc = ctrl->words[0], inst = ctrl->words[1];
		uint32_t node = ctrl->words[2], port = ctrl->words[3];

		lck_mtx_lock(&fwifi_qrtr_lock);
		for (unsigned i = 0; i < FWIFI_QRTR_MAX_SERVERS; i++) {
			if (fwifi_qrtr.servers[i].there &&
			    fwifi_qrtr.servers[i].node == node && fwifi_qrtr.servers[i].port == port) {
				found = (int)i;
				break;
			}
			if (!fwifi_qrtr.servers[i].there && found < 0)
				found = (int)i;
		}
		if (found >= 0) {
			fwifi_qrtr.servers[found].there = true;
			fwifi_qrtr.servers[found].service = svc;
			fwifi_qrtr.servers[found].instance = inst;
			fwifi_qrtr.servers[found].node = node;
			fwifi_qrtr.servers[found].port = port;
		}
		lck_mtx_unlock(&fwifi_qrtr_lock);
		printf("fuxi-wifi: qrtr NEW_SERVER svc=%#x ver=%u inst=%u at %u:%u\n",
		    svc, inst & 0xffu, inst >> 8, node, port);
		fwifi_qrtr_notify_service(svc, inst, node, port, true);
		break;
	}
	case FWIFI_QRTR_DEL_SERVER:
	case FWIFI_QRTR_BYE:
		for (unsigned i = 0; i < FWIFI_QRTR_MAX_SERVERS; i++) {
			bool gone = false;
			uint32_t svc = 0, inst = 0, node = 0, port = 0;

			lck_mtx_lock(&fwifi_qrtr_lock);
			if (fwifi_qrtr.servers[i].there) {
				bool match = (ctrl->command == FWIFI_QRTR_BYE)
				    ? (fwifi_qrtr.servers[i].node == hdr->from_node)
				    : (fwifi_qrtr.servers[i].node == ctrl->words[2] &&
				       fwifi_qrtr.servers[i].port == ctrl->words[3]);
				if (match) {
					gone = true;
					svc = fwifi_qrtr.servers[i].service;
					inst = fwifi_qrtr.servers[i].instance;
					node = fwifi_qrtr.servers[i].node;
					port = fwifi_qrtr.servers[i].port;
					fwifi_qrtr.servers[i].there = false;
				}
			}
			lck_mtx_unlock(&fwifi_qrtr_lock);
			if (gone)
				fwifi_qrtr_notify_service(svc, inst, node, port, false);
		}
		break;
	default:
		break;
	}
}

void
lx_os_qrtr_set_send(int (*send_fn)(const void *data, unsigned long length))
{
	lck_mtx_lock(&fwifi_qrtr_lock);
	fwifi_qrtr.send_fn = send_fn;
	if (send_fn == NULL) {
		fwifi_qrtr.hello_replied = false;
		fwifi_qrtr.peer_node = 0;
		bzero(fwifi_qrtr.servers, sizeof(fwifi_qrtr.servers));
	}
	lck_mtx_unlock(&fwifi_qrtr_lock);
}

void
lx_os_qrtr_input(const void *data, unsigned long length)
{
	const uint8_t *bytes = (const uint8_t *)data;
	struct fwifi_qrtr_hdr_v1 hdr;
	hakios_qrtr_receive_t rx_cb = NULL;
	void *rx_ctx = NULL;
	uint32_t off;

	if (bytes == NULL || length == 0)
		return;
	if (length >= sizeof(hdr) && bytes[0] == 1u) {
		memcpy(&hdr, bytes, sizeof(hdr));
		off = (uint32_t)sizeof(hdr);
	} else if (length >= 16u && bytes[0] == 3u) {
		bzero(&hdr, sizeof(hdr));
		hdr.version = 3u;
		hdr.type = bytes[1];
		hdr.confirm = bytes[2] & 1u;
		memcpy(&hdr.size, bytes + 4, 4);
		hdr.from_node = (uint32_t)(bytes[8] | (bytes[9] << 8));
		hdr.from_port = (uint32_t)(bytes[10] | (bytes[11] << 8));
		hdr.to_node = (uint32_t)(bytes[12] | (bytes[13] << 8));
		hdr.to_port = (uint32_t)(bytes[14] | (bytes[15] << 8));
		if (hdr.from_port == 0xfffeu)
			hdr.from_port = FWIFI_QRTR_CONTROL;
		if (hdr.to_port == 0xfffeu)
			hdr.to_port = FWIFI_QRTR_CONTROL;
		off = 16u + bytes[3];
	} else {
		return;
	}
	if (hdr.size == 0 || off > length || hdr.size > length - off)
		return;
	if (fwifi_qrtr.peer_node == 0)
		fwifi_qrtr.peer_node = hdr.from_node;
	if (hdr.type == FWIFI_QRTR_RESUME_TX)
		return;
	if (hdr.confirm) {
		struct fwifi_qrtr_ctrl resume = {
			.command = FWIFI_QRTR_RESUME_TX,
			.words = { hdr.to_node, hdr.to_port, 0u, 0u },
		};
		(void)fwifi_qrtr_out(FWIFI_QRTR_RESUME_TX, hdr.to_port,
		    hdr.from_node, hdr.from_port, &resume, sizeof(resume));
	}
	if (hdr.to_port == FWIFI_QRTR_CONTROL || hdr.to_port == 0xffffu) {
		struct fwifi_qrtr_ctrl ctrl = { 0 };
		memcpy(&ctrl, bytes + off, hdr.size < sizeof(ctrl) ? hdr.size : sizeof(ctrl));
		fwifi_qrtr_handle_ctrl(&hdr, &ctrl);
		return;
	}
	if (hdr.type != FWIFI_QRTR_DATA)
		return;
	lck_mtx_lock(&fwifi_qrtr_lock);
	for (unsigned p = 0; p < FWIFI_QRTR_MAX_PORTS; p++) {
		if (fwifi_qrtr.ports[p].number == hdr.to_port) {
			rx_cb = fwifi_qrtr.ports[p].receive;
			rx_ctx = fwifi_qrtr.ports[p].context;
			break;
		}
	}
	lck_mtx_unlock(&fwifi_qrtr_lock);
	{
		static uint32_t qrtr_rx_cnt;
		if (qrtr_rx_cnt < 32u || rx_cb == NULL) {
			qrtr_rx_cnt++;
			printf("fuxi-wifi: qrtr rx#%u ver=%u type=%u from=%u:%u to=%u:%u len=%u off=%u cb=%u\n",
			    qrtr_rx_cnt, hdr.version, hdr.type, hdr.from_node, hdr.from_port,
			    hdr.to_node, hdr.to_port, hdr.size, off, rx_cb != NULL ? 1u : 0u);
		}
	}
	if (rx_cb != NULL)
		rx_cb(rx_ctx, hdr.from_node, hdr.from_port, bytes + off, hdr.size);
}

static struct hakios_qrtr_port *
fwifi_qrtr_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	struct hakios_qrtr_port *port = NULL;

	lck_mtx_lock(&fwifi_qrtr_lock);
	for (unsigned p = 0; p < FWIFI_QRTR_MAX_PORTS; p++) {
		if (fwifi_qrtr.ports[p].number == 0) {
			port = &fwifi_qrtr.ports[p];
			bzero(port, sizeof(*port));
			port->number = fwifi_qrtr.next_port++;
			port->receive = receive;
			port->server = server;
			port->context = context;
			break;
		}
	}
	lck_mtx_unlock(&fwifi_qrtr_lock);
	return port;
}

static int
fwifi_qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > FWIFI_QRTR_MAX)
		return EINVAL;
	return fwifi_qrtr_out(FWIFI_QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

static int
fwifi_qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	uint32_t want_inst = instance != 0 ? ((version & 0xffu) | (instance << 8)) : 0u;
	struct {
		uint32_t svc, inst, node, port;
	} matches[FWIFI_QRTR_MAX_SERVERS];
	unsigned n_matches = 0;
	hakios_qrtr_server_t cb = NULL;
	void *ctx = NULL;
	int err = ENOSPC;

	lck_mtx_lock(&fwifi_qrtr_lock);
	for (unsigned l = 0; l < FWIFI_QRTR_MAX_LOOKUPS && port != NULL && port->number != 0; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].asked = true;
			port->lookups[l].service = service;
			port->lookups[l].instance = want_inst;
			cb = port->server;
			ctx = port->context;
			err = 0;
			break;
		}
	}
	if (err == 0 && cb != NULL) {
		for (unsigned i = 0; i < FWIFI_QRTR_MAX_SERVERS; i++) {
			if (fwifi_qrtr.servers[i].there &&
			    fwifi_qrtr_matches(service, want_inst, fwifi_qrtr.servers[i].service, fwifi_qrtr.servers[i].instance)) {
				matches[n_matches].svc = fwifi_qrtr.servers[i].service;
				matches[n_matches].inst = fwifi_qrtr.servers[i].instance;
				matches[n_matches].node = fwifi_qrtr.servers[i].node;
				matches[n_matches].port = fwifi_qrtr.servers[i].port;
				n_matches++;
			}
		}
	}
	lck_mtx_unlock(&fwifi_qrtr_lock);

	for (unsigned i = 0; i < n_matches; i++)
		cb(ctx, true, matches[i].svc, matches[i].inst & 0xffu, matches[i].inst >> 8,
		    matches[i].node, matches[i].port);
	printf("fuxi-wifi: qrtr lookup svc=%#x ver=%u inst=%u want=%#x matches=%u err=%d\n",
	    service, version, instance, want_inst, n_matches, err);
	return err;
}

static void
fwifi_qrtr_close(struct hakios_qrtr_port *port)
{
	uint32_t pnum, peer;

	if (port == NULL || port->number == 0)
		return;
	lck_mtx_lock(&fwifi_qrtr_lock);
	pnum = port->number;
	peer = fwifi_qrtr.peer_node;
	port->number = 0;
	lck_mtx_unlock(&fwifi_qrtr_lock);
	if (peer != 0) {
		struct fwifi_qrtr_ctrl bye = {
			.command = FWIFI_QRTR_DEL_CLIENT,
			.words = { FWIFI_QRTR_US, pnum, 0u, 0u },
		};
		(void)fwifi_qrtr_out(FWIFI_QRTR_DEL_CLIENT, pnum, peer, FWIFI_QRTR_CONTROL,
		    &bye, sizeof(bye));
	}
}

static const struct hakios_qrtr_ops fwifi_qrtr_ops = {
	.open = fwifi_qrtr_open,
	.send = fwifi_qrtr_send,
	.lookup = fwifi_qrtr_lookup,
	.close = fwifi_qrtr_close,
};

/* ---- Init / Start / Stop / Quiesce Lifecycle -------------------------------------------------- */

#define FWIFI_SPMI_CORE_PHYS     0x0c400000u
#define FWIFI_SPMI_CORE_SIZE     0x3000u
#define FWIFI_SPMI_CNFG_PHYS     0x0c42d000u
#define FWIFI_SPMI_CNFG_SIZE     0x1000u
#define FWIFI_SPMI_OBSV_PHYS     0x0c440000u
#define FWIFI_SPMI_OBSV_SIZE     0x8000u
#define FWIFI_SPMI_CHNLS_PHYS    0x0c500000u
#define FWIFI_SPMI_CHNL_SIZE     0x1000u
#define FWIFI_SPMI_MAX_CH        1024u
#define FWIFI_SPMI_CMD_WRITE     0u
#define FWIFI_SPMI_CMD_READ      (1u << 27)
#define FWIFI_SPMI_STS_DONE      0x1u
#define FWIFI_SPMI_STS_FAILURE   0x2u
#define FWIFI_SPMI_STS_DENIED    0x4u
#define FWIFI_SPMI_STS_DROPPED   0x8u
#define FWIFI_MMIO_PAGE_MASK     0x3fffu

/* PMK8550 GPIO_LV (0x10/0x12) pinctrl registers for alt_sleep_clk (gpio3 = 0xba). */
#define FWIFI_PMIC_GPIO_MODE_CTL 0x40u
#define FWIFI_PMIC_GPIO_PULL_CTL 0x42u
#define FWIFI_PMIC_GPIO_SRC_CTL  0x44u
#define FWIFI_PMIC_GPIO_EN_CTL   0x46u
#define FWIFI_PMIC_MODE_DIG_OUT  0x01u
#define FWIFI_PMIC_PULL_DISABLE  0x05u
#define FWIFI_PMIC_FUNC_FUNC1    0x02u
#define FWIFI_PMIC_MASTER_EN     0x80u

static vm_offset_t
fwifi_io_map_aligned(vm_offset_t phys, vm_size_t size, vm_offset_t *raw_va, vm_size_t *raw_sz)
{
	vm_offset_t base = phys & ~(vm_offset_t)FWIFI_MMIO_PAGE_MASK;
	vm_offset_t off = phys - base;
	vm_size_t span = (off + size + FWIFI_MMIO_PAGE_MASK) & ~(vm_size_t)FWIFI_MMIO_PAGE_MASK;
	vm_offset_t va = ml_io_map_unmappable(base, span, VM_WIMG_IO);

	*raw_va = va;
	*raw_sz = va ? span : 0;
	return va ? (va + off) : 0;
}

static void
fwifi_io_unmap_aligned(vm_offset_t *raw_va, vm_size_t *raw_sz)
{
	if (*raw_va && *raw_sz)
		ml_io_unmap(*raw_va, *raw_sz);
	*raw_va = 0;
	*raw_sz = 0;
}

static uint32_t
fwifi_spmi_wait_done(vm_offset_t slot)
{
	uint64_t t0, now, ns;
	uint32_t sts;

	t0 = mach_absolute_time();
	do {
		sts = *(volatile uint32_t *)(slot + 0x08u);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now - t0, &ns);
	} while (!(sts & FWIFI_SPMI_STS_DONE) && ns < 2000000ull);
	return sts;
}

static bool
fwifi_spmi_v7_read(vm_offset_t obsv_base, uint32_t ch, uint8_t reg, uint8_t *out, uint32_t count)
{
	vm_offset_t slot = obsv_base + 0x20u * ch;

	if (count == 0u || count > 8u)
		return false;
	for (unsigned tries = 0; tries < 3u; tries++) {
		uint32_t sts = 0, d0 = 0, d1 = 0;

		hakios_spmi_lock();
		*(volatile uint32_t *)(slot + 0x00u) = FWIFI_SPMI_CMD_READ | ((uint32_t)reg << 4) | (count - 1u);
		__asm__ volatile("dsb sy" ::: "memory");
		sts = fwifi_spmi_wait_done(slot);
		d0 = *(volatile uint32_t *)(slot + 0x18u);
		d1 = count > 4u ? *(volatile uint32_t *)(slot + 0x1cu) : 0u;
		hakios_spmi_unlock();

		if (!(sts & FWIFI_SPMI_STS_DONE))
			return false;
		if (sts & FWIFI_SPMI_STS_DROPPED)
			continue;
		if (sts & (FWIFI_SPMI_STS_DENIED | FWIFI_SPMI_STS_FAILURE))
			return false;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t w = (i < 4u) ? d0 : d1;
			out[i] = (uint8_t)(w >> (8u * (i & 3u)));
		}
		return true;
	}
	return false;
}

static bool
fwifi_spmi_v7_write_byte(vm_offset_t chnl_slot, uint8_t reg, uint8_t val)
{
	for (unsigned tries = 0; tries < 3u; tries++) {
		uint32_t sts = 0;

		hakios_spmi_lock();
		*(volatile uint32_t *)(chnl_slot + 0x10u) = (uint32_t)val;
		__asm__ volatile("dsb sy" ::: "memory");
		*(volatile uint32_t *)(chnl_slot + 0x00u) = FWIFI_SPMI_CMD_WRITE | ((uint32_t)reg << 4);
		__asm__ volatile("dsb sy" ::: "memory");
		sts = fwifi_spmi_wait_done(chnl_slot);
		hakios_spmi_unlock();

		if (!(sts & FWIFI_SPMI_STS_DONE))
			return false;
		if (sts & FWIFI_SPMI_STS_DROPPED)
			continue;
		return !(sts & (FWIFI_SPMI_STS_DENIED | FWIFI_SPMI_STS_FAILURE));
	}
	return false;
}

/* Probe PMK8550 gpios and configure gpio3 (0xba, alt_sleep_clk) as func1 output per fuxi DT. */
void
hakios_fuxi_wifi_sleep_clk(void)
{
	static bool fwifi_sleep_clk_logged;
	vm_offset_t core_raw = 0, cnfg_raw = 0, obsv_raw = 0, core, cnfg, obsv;
	vm_size_t core_sz = 0, cnfg_sz = 0, obsv_sz = 0;
	uint32_t ver, channels;
	bool verbose = !fwifi_sleep_clk_logged;

	core = fwifi_io_map_aligned(FWIFI_SPMI_CORE_PHYS, FWIFI_SPMI_CORE_SIZE, &core_raw, &core_sz);
	cnfg = fwifi_io_map_aligned(FWIFI_SPMI_CNFG_PHYS, FWIFI_SPMI_CNFG_SIZE, &cnfg_raw, &cnfg_sz);
	obsv = fwifi_io_map_aligned(FWIFI_SPMI_OBSV_PHYS, FWIFI_SPMI_OBSV_SIZE, &obsv_raw, &obsv_sz);
	if (!core || !cnfg || !obsv) {
		printf("fuxi-wifi: pmk8550 spmi map failed\n");
		goto out;
	}
	ver = *(volatile uint32_t *)(core + 0x000u);
	channels = *(volatile uint32_t *)(core + 0x004u) & 0x7ffu;
	if (ver < 0x70000000u || ver >= 0x80000000u) {
		printf("fuxi-wifi: pmk8550 spmi unexpected arb ver=%#x\n", ver);
		goto out;
	}
	if (channels == 0u || channels > FWIFI_SPMI_MAX_CH)
		channels = FWIFI_SPMI_MAX_CH;

	for (uint32_t periph = 0xb8u; periph <= 0xbdu; periph++) {
		int found = -1;
		uint8_t typ[2] = { 0 }, sts[1] = { 0 }, rt[1] = { 0 }, ctl[8] = { 0 };
		uint32_t owner = 0xffu;

		for (uint32_t ch = 0; ch < channels; ch++) {
			uint32_t map = *(volatile uint32_t *)(core + 0x2000u + 4u * ch);
			uint32_t id = (map >> 8) & 0xfffu;
			uint32_t ch_owner;

			if (map == 0u || id != periph)
				continue;
			ch_owner = *(volatile uint32_t *)(cnfg + 4u * ch) & 0x7u;
			if (found < 0 || ch_owner == 0u) {
				found = (int)ch;
				owner = ch_owner;
			}
		}
		if (found < 0)
			continue;
		if (!fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x04u, typ, 2u))
			continue;
		(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x08u, sts, 1u);
		(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x10u, rt, 1u);
		(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x40u, ctl, 8u);
		if (verbose) {
			printf("fuxi-wifi: pmk8550 spmi periph=%#04x ch=%d own=%u type=%#x/%#x sts=%#x rt=%#x "
			    "ctl=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
			    periph, found, owner, typ[0], typ[1], sts[0], rt[0],
			    ctl[0], ctl[1], ctl[2], ctl[3], ctl[4], ctl[5], ctl[6], ctl[7]);
		}

		if (periph == 0xbau) {
			if (owner != 0u) {
				printf("fuxi-wifi: pmk8550 gpio3 owned by ee=%u, skipping\n", owner);
				continue;
			}
			vm_offset_t chnl_raw = 0, chnl;
			vm_size_t chnl_sz = 0;
			bool ok = true;

			chnl = fwifi_io_map_aligned(
			    FWIFI_SPMI_CHNLS_PHYS + (vm_offset_t)found * FWIFI_SPMI_CHNL_SIZE,
			    FWIFI_SPMI_CHNL_SIZE, &chnl_raw, &chnl_sz);
			if (!chnl) {
				printf("fuxi-wifi: pmk8550 gpio3 chnl map failed\n");
				continue;
			}
			static const struct {
				uint8_t reg;
				uint8_t val;
			} cfg[] = {
				{ FWIFI_PMIC_GPIO_PULL_CTL, FWIFI_PMIC_PULL_DISABLE },
				{ FWIFI_PMIC_GPIO_MODE_CTL, FWIFI_PMIC_MODE_DIG_OUT },
				{ FWIFI_PMIC_GPIO_SRC_CTL,  FWIFI_PMIC_FUNC_FUNC1 },
				{ FWIFI_PMIC_GPIO_EN_CTL,   FWIFI_PMIC_MASTER_EN },
			};
			for (unsigned i = 0; i < sizeof(cfg) / sizeof(cfg[0]); i++) {
				if (!fwifi_spmi_v7_write_byte(chnl, cfg[i].reg, cfg[i].val)) {
					printf("fuxi-wifi: pmk8550 gpio3 write reg=%#x val=%#x failed\n",
					    cfg[i].reg, cfg[i].val);
					ok = false;
					break;
				}
			}
			fwifi_io_unmap_aligned(&chnl_raw, &chnl_sz);
			(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x08u, sts, 1u);
			(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x10u, rt, 1u);
			(void)fwifi_spmi_v7_read(obsv, (uint32_t)found, 0x40u, ctl, 8u);
			if (verbose || !ok) {
				printf("fuxi-wifi: pmk8550 gpio3 after alt_sleep_clk ok=%u sts=%#x rt=%#x "
				    "ctl=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
				    ok ? 1u : 0u, sts[0], rt[0],
				    ctl[0], ctl[1], ctl[2], ctl[3], ctl[4], ctl[5], ctl[6], ctl[7]);
			}
			if (ok)
				fwifi_sleep_clk_logged = true;
		}
	}
out:
	fwifi_io_unmap_aligned(&obsv_raw, &obsv_sz);
	fwifi_io_unmap_aligned(&cnfg_raw, &cnfg_sz);
	fwifi_io_unmap_aligned(&core_raw, &core_sz);
}

static void
fwifi_join_from_file(void)
{
	static struct hakios_sta_join req;
	struct hakios_sta_state *st;
	unsigned ssid_len = sizeof(req.ssid), pass_len = sizeof(req.passphrase);
	int err;

	bzero(&req, sizeof(req));
	if (!hakios_wifi_network(req.ssid, &ssid_len, req.passphrase, &pass_len)) {
		printf("fuxi-wifi: no fw/network file; waiting for Darwin/wifid\n");
		bzero(&req, sizeof(req));
		return;
	}
	req.ssid_length = (uint8_t)ssid_len;
	req.passphrase_length = (uint8_t)pass_len;
	req.security = HAKIOS_STA_WPA2_PSK;
	printf("fuxi-wifi: joining network from fw/network (ssid len=%u)\n", ssid_len);
	err = hakios_sta_ask_join_standing(&req);
	bzero(&req, sizeof(req));
	for (unsigned w = 0; err == 0 && hakios_sta_busy() &&
	     !os_atomic_load(&fwifi.stopping, relaxed) && w < 300u; w++)
		delay_for_interval(100, NSEC_PER_MSEC);
	st = kalloc_data(sizeof(*st), Z_WAITOK | Z_ZERO);
	if (st == NULL)
		return;
	hakios_sta_state(st);
	printf("fuxi-wifi: station join phase=%d err=%d/%d\n", st->phase, err, st->last_error);
	kfree_data(st, sizeof(*st));
}

static void
fwifi_start_thread(__unused void *parameter, __unused wait_result_t result)
{
	int rc = EIO;
	bool keep_up;

	printf("fuxi-wifi: starting ath12k stack (station=%u join=%u scan=%u quiet=%u)\n",
	    hakios_wifi_option("wifi_station"), hakios_wifi_option("wifi_join"),
	    hakios_wifi_option("wifi_scan"), hakios_wifi_option("wifi_quiet"));
	hakios_fuxi_wifi_sleep_clk();
	for (int attempt = 0; attempt < 3; attempt++) {
		if (attempt > 0) {
			lck_mtx_lock(&fwifi_irq_lock);
			if (fwifi.stopping) {
				lck_mtx_unlock(&fwifi_irq_lock);
				break;
			}
			fwifi.restarting = true;
			lck_mtx_unlock(&fwifi_irq_lock);

			printf("fuxi-wifi: cold-resetting WCN7850 for retry %d/2 after rc=%d\n", attempt, rc);
			hakios_lx_stop();
			fwifi_irq_teardown(false);
			hakios_qmi_set_transport(NULL);
			hakios_fuxi_wifi_sleep_clk();
			int prc = hakios_fuxi_pcie_wifi_cold_cycle(500u);
			if (os_atomic_load(&fwifi.stopping, acquire)) {
				hakios_fuxi_pcie_wifi_stop(false);
				lck_mtx_lock(&fwifi_irq_lock);
				fwifi.restarting = false;
				fwifi.lx_stopped = true;
				fwifi.pcie_stopped = true;
				lck_mtx_unlock(&fwifi_irq_lock);
				break;
			}
			printf("fuxi-wifi: retry %d/2 pcie rc=%d ready=%u\n",
			    attempt, prc, (unsigned)hakios_fuxi_pcie_wifi_ready());
			lck_mtx_lock(&fwifi_irq_lock);
			fwifi.restarting = false;
			bool stopping_now = fwifi.stopping;
			lck_mtx_unlock(&fwifi_irq_lock);
			if (stopping_now) {
				hakios_fuxi_pcie_wifi_stop(false);
				lck_mtx_lock(&fwifi_irq_lock);
				fwifi.lx_stopped = true;
				fwifi.pcie_stopped = true;
				lck_mtx_unlock(&fwifi_irq_lock);
				break;
			}
			if (prc != 0 || !hakios_fuxi_pcie_wifi_ready()) {
				rc = prc != 0 ? prc : EIO;
				continue;
			}
			hakios_qmi_set_transport(&fwifi_qrtr_ops);
		}
		rc = hakios_lx_start();
		printf("fuxi-wifi: hakios_lx_start returned %d (attempt %d/3)\n", rc, attempt + 1);
		if (rc == 0 || os_atomic_load(&fwifi.stopping, acquire))
			break;
	}
	keep_up = (rc == 0 && !os_atomic_load(&fwifi.stopping, relaxed) &&
	    hakios_wifi_option("wifi_station") != 0);
	if (keep_up) {
		uint32_t hold_stop;
		uint32_t ret_after = 0;

		fwifi_join_from_file();
		hold_stop = hakios_wifi_option("wifi_hold_stop");
		/*
		 * 当 wifi_hold_stop=0 时，若本次启动带有限时返回参数 loader_return_after=N，
		 * 自动对齐到 N-15 秒在当前普通内核线程内完成优雅拆网（避免在 loader_return_timer
		 * 的 thread_call 回调里执行阻塞拆网触发看门狗复位）；若未设定返回时限则永久保活。
		 */
		if (hold_stop == 0 &&
		    PE_parse_boot_argn("loader_return_after", &ret_after, sizeof(ret_after)) &&
		    ret_after > 20u) {
			hold_stop = ret_after - 15u;
			printf("fuxi-wifi: wifi_hold_stop=0 auto-aligned to %u s (loader_return_after=%u)\n",
			    hold_stop, ret_after);
		}
		if (hold_stop != 0) {
			printf("fuxi-wifi: holding station %u s before start-thread teardown\n", hold_stop);
			lck_mtx_lock(&fwifi_irq_lock);
			fwifi.hold_sleeping = true;
			if (!fwifi.stopping)
				(void)fwifi_wait_flag_ms(&fwifi.stopping, hold_stop * 1000u);
			fwifi.hold_sleeping = false;
			if (!fwifi.stopping) {
				lck_mtx_unlock(&fwifi_irq_lock);
				printf("fuxi-wifi: wifi_hold_stop=%u elapsed; tearing down on start thread\n",
				    hold_stop);
				keep_up = false;
			} else {
				lck_mtx_unlock(&fwifi_irq_lock);
			}
		}
	}

	if (!keep_up) {
		bool do_teardown = false;
		lck_mtx_lock(&fwifi_irq_lock);
		if (!fwifi.stopping && !fwifi.lx_stopped && !fwifi.pcie_stopped) {
			fwifi.lx_stopped = true;
			fwifi.pcie_stopped = true;
			do_teardown = true;
		}
		lck_mtx_unlock(&fwifi_irq_lock);
		if (do_teardown) {
			printf("fuxi-wifi: start-thread teardown step 1 hakios_lx_stop\n");
			hakios_lx_stop();
			printf("fuxi-wifi: start-thread teardown step 2 fwifi_irq_teardown\n");
			fwifi_irq_teardown(false);
			hakios_qmi_set_transport(NULL);
			printf("fuxi-wifi: start-thread teardown step 3 pcie_wifi_stop\n");
			hakios_fuxi_pcie_wifi_stop(false);
			printf("fuxi-wifi: runtime idle teardown complete\n");
		}
	}

	lck_mtx_lock(&fwifi_irq_lock);
	fwifi.start_exited = true;
	wakeup(&fwifi.start_exited);
	lck_mtx_unlock(&fwifi_irq_lock);
	thread_terminate(current_thread());
}

void
hakios_wifi_init(void)
{
	uint64_t fw_sz = 0;

	if (!hakios_fuxi_pcie_wifi_ready())
		return;
	fwifi_load_cfg();
	if (hakios_wifi_driver_file("amss.bin", &fw_sz) == NULL || fw_sz == 0) {
		printf("fuxi-wifi: missing fw/amss.bin or fw/amss20.bin; tearing down PCIe\n");
		hakios_fuxi_pcie_wifi_stop(false);
		return;
	}
	printf("fuxi-wifi: amss firmware %llu B; preparing 80 MiB DMA pool & SMMU\n", fw_sz);
	if (hakios_lx_prepare() != 0) {
		printf("fuxi-wifi: hakios_lx_prepare failed (pool/SMMU); tearing down PCIe\n");
		hakios_fuxi_pcie_wifi_stop(false);
		return;
	}
	hakios_qmi_set_transport(&fwifi_qrtr_ops);
	hakios_lx_net_early();
	fwifi.started = true;
	fwifi.stopping = false;
	fwifi.hold_sleeping = false;
	fwifi.lx_stopped = false;
	fwifi.pcie_stopped = false;
	fwifi.start_exited = false;
	if (kernel_thread_start(fwifi_start_thread, NULL, &fwifi.start_thread) != KERN_SUCCESS) {
		fwifi.start_thread = THREAD_NULL;
		fwifi.started = false;
		hakios_fuxi_pcie_wifi_stop(false);
		return;
	}
	thread_set_thread_name(fwifi.start_thread, "fuxi-wifi");
	printf("fuxi-wifi: WCN7850 bring-up launched beside system boot\n");
}

extern void hakios_apple80211_summary(void);

static bool
fwifi_wait_start_exit_locked(void)
{
	if (fwifi.start_thread == THREAD_NULL)
		return true;
	if (!fwifi_wait_flag_ms(&fwifi.start_exited, 5000u))
		return false;
	thread_deallocate(fwifi.start_thread);
	fwifi.start_thread = THREAD_NULL;
	return true;
}

void
hakios_wifi_stop(void)
{
	bool exited;
	bool already_stopped;
	bool wait_first;

	if (!fwifi.started)
		return;
	if (ml_get_interrupts_enabled() && hakios_fuxi_pcie_wake_now != NULL) {
		hakios_fuxi_pcie_wake_now();
	}
	printf("fuxi-wifi: stopping WCN7850 stack (msi hits v0..15=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u mask=%#x)\n",
	    fwifi.vec_hits[0], fwifi.vec_hits[1], fwifi.vec_hits[2], fwifi.vec_hits[3],
	    fwifi.vec_hits[4], fwifi.vec_hits[5], fwifi.vec_hits[6], fwifi.vec_hits[7],
	    fwifi.vec_hits[8], fwifi.vec_hits[9], fwifi.vec_hits[10], fwifi.vec_hits[11],
	    fwifi.vec_hits[12], fwifi.vec_hits[13], fwifi.vec_hits[14], fwifi.vec_hits[15],
	    os_atomic_load(&fwifi.irq_mask_hw, relaxed));
	hakios_apple80211_summary();
	lck_mtx_lock(&fwifi_irq_lock);
	fwifi.stopping = true;
	wakeup(&fwifi.stopping);
	wait_first = (fwifi.start_exited || fwifi.hold_sleeping || fwifi.lx_stopped || fwifi.restarting);
	if (wait_first && !fwifi_wait_start_exit_locked())
		printf("fuxi-wifi: warning: start thread did not exit within 5000 ms (early wait)\n");
	exited = fwifi.start_exited;
	if (exited && fwifi.start_thread != THREAD_NULL) {
		thread_deallocate(fwifi.start_thread);
		fwifi.start_thread = THREAD_NULL;
	}
	already_stopped = fwifi.pcie_stopped;
	lck_mtx_unlock(&fwifi_irq_lock);

	if (exited && already_stopped) {
		fwifi.started = false;
		printf("fuxi-wifi: stop complete (already torn down)\n");
		return;
	}

	/*
	 * 若尚未经 wifi_hold_stop 完成优雅拆网（如五指 2 秒提前退场 / xl stop），
	 * 严禁在 8 核活跃态跳过 hakios_lx_stop() 直接调 fwifi_irq_teardown(true) /
	 * hakios_fuxi_pcie_wifi_stop(true) 拆 SMMU/重置 MHI/拉 PERST#（否则活跃 ath12k 立刻触发 SError 硬复位）。
	 * 此处仅置停发队列并保留 fwifi.started = true，把硬件 quiesce 延后至 loader_return() 关停其余 7 核+中断后的
	 * 单核 hakios_wifi_quiesce() 安全执行。
	 */
	lx_tx_set_paused(true);
	printf("fuxi-wifi: deferring PCIe/SMMU teardown to single-core quiesce (exited=%u pcie_stopped=%u)\n",
	    (unsigned)exited, (unsigned)already_stopped);
}

void
hakios_wifi_quiesce(void)
{
	if (!fwifi.started)
		return;
	fwifi.stopping = true;
	if (!fwifi.pcie_stopped) {
		fwifi_irq_teardown(true);
		hakios_fuxi_pcie_wifi_stop(true);
		fwifi.pcie_stopped = true;
	}
	fwifi.started = false;
}
