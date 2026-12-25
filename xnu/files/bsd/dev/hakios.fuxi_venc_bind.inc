/*
 * SM8550 (fuxi/Kalama) Iris3 VPU30 hardware H.264/AVC encoder kernel binding.
 * Included inside hakios.fuxi_vdec.c so encoder and decoder share:
 *   - az_vdec_mtx (sleepable serialization lock)
 *   - PAS 9 Xtensa firmware, clocks, GDSC, RPMh and idle power-collapse/resume
 *   - Dual-SID Stage-1 SMMU (0x1940/0x1947) 2032 MiB dynamic IOVA pool
 *   - WCOMB HFI Gen2 command/message rings + GIC SPI 174 (INTID 206) RX thread
 *   - /dev/hakios-venc clone cdev (ABI v2, 0666, max 4 sessions) + M2-ENC selftest
 */
#include "kalama_venc_kernel.h"

#define AZ_VENC_MAX_SESSIONS   4u
#define AZ_VENC_SELFTEST_SLOT  AZ_VENC_MAX_SESSIONS
#define AZ_VENC_TOTAL_SLOTS    (AZ_VENC_MAX_SESSIONS + 1u)
#define AZ_VENC_MAX_QUARANTINE 4u

struct az_venc_mem {
	bool                 allocated;
	bool                 mapped;
	uint32_t             blk_start;
	uint32_t             blk_cnt;
	struct az_vdec_segbuf bin_seg;              /* KV_BIN: up to ~26 MiB, segmented <=16 MiB */
	struct az_vdec_chunk  chunks[KV_NBUF];      /* All other slots (chunks[KV_BIN] unused) */
};

struct az_venc_slot {
	uint32_t           slot;
	bool               fd_open;
	bool               open_busy;
	bool               closing;
	uint32_t           inflight_io;
	bool               lease_bound;
	bool               is_selftest;
	int                wait_ev;
	uint32_t           rx_seq;
	struct kv_session  sess;
	struct az_venc_mem mem;
};

static struct az_venc_slot az_venc_slots[AZ_VENC_TOTAL_SLOTS];
static struct az_venc_mem  az_venc_quarantined[AZ_VENC_MAX_QUARANTINE];
static uint32_t az_venc_quarantine_cnt = 0u;
static uint32_t az_venc_active_cnt = 0u;
static uint32_t az_venc_clone_rr = 0u;
static uint32_t az_venc_selftest_passed = 0u;
static bool     az_venc_cdev_ready = false;

static uint64_t az_venc_stat_opens = 0ULL;
static uint64_t az_venc_stat_subs = 0ULL;
static uint64_t az_venc_stat_frames = 0ULL;
static uint64_t az_venc_stat_bytes = 0ULL;
static uint64_t az_venc_stat_errs = 0ULL;

/* Read-only boot M2-ENC diagnostic snapshot exposed via VENC_IOC_CAPS when selftest==0 */
static uint32_t az_venc_selftest_diag[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
static uint32_t az_venc_last_rx_pkt0[4] = { 0u, 0u, 0u, 0u };
static uint32_t az_venc_last_rx_len = 0u;
static char     az_venc_selftest_diag_str[64] = "DIAG pending";

static void
az_venc_mem_kfree_unlocked(struct az_venc_mem *m)
{
	if (m == NULL || !m->allocated) {
		return;
	}
	az_segbuf_kfree_unlocked(&m->bin_seg);
	for (unsigned i = 0; i < KV_NBUF; i++) {
		if (i == KV_BIN) {
			continue;
		}
		az_chunk_kfree_unlocked(&m->chunks[i]);
	}
	bzero(m, sizeof(*m));
}

static void
az_venc_mem_smmu_unmap_locked(struct az_venc_mem *m)
{
	bool any = false;

	if (m == NULL || !m->mapped || !az_smmu_bound) {
		if (m != NULL) {
			m->mapped = false;
		}
		return;
	}
	if (m->bin_seg.total_bytes > 0u) {
		az_smmu_unmap_range_ex(m->bin_seg.total_bytes, m->bin_seg.iova_off, false);
		any = true;
	}
	for (unsigned i = 0; i < KV_NBUF; i++) {
		if (i == KV_BIN) {
			continue;
		}
		if (m->chunks[i].va != 0 && m->chunks[i].bytes > 0u) {
			az_smmu_unmap_range_ex(m->chunks[i].bytes, m->chunks[i].iova_off, false);
			any = true;
		}
	}
	m->mapped = false;
	if (any) {
		if (az_vpu_power_collapsed) {
			az_smmu_tlb_dirty = true;
		} else {
			az_smmu_tlb_flush_cb();
		}
	}
}

static bool
az_venc_mem_smmu_map_locked(struct az_venc_mem *m)
{
	if (!az_segbuf_smmu_map_noflush_locked(&m->bin_seg)) {
		m->mapped = true;
		az_venc_mem_smmu_unmap_locked(m);
		return false;
	}
	for (unsigned i = 0; i < KV_NBUF; i++) {
		if (i == KV_BIN) {
			continue;
		}
		if (!az_smmu_map_range_ex(m->chunks[i].va, m->chunks[i].bytes, m->chunks[i].iova_off, false)) {
			m->mapped = true;
			az_venc_mem_smmu_unmap_locked(m);
			return false;
		}
		az_dma_sync_for_dev(m->chunks[i].va, m->chunks[i].bytes);
	}
	m->mapped = true;
	az_smmu_tlb_flush_cb();
	return true;
}

static bool
az_venc_mem_kalloc_unlocked(struct az_venc_mem *m, const struct kv_req *r, size_t count,
    uint64_t base_iova_off, uint32_t blk_start, uint32_t blk_cnt)
{
	uint64_t off = base_iova_off;

	bzero(m, sizeof(*m));
	m->blk_start = blk_start;
	m->blk_cnt = blk_cnt;

	for (size_t i = 0; i < count; i++) {
		uint32_t sz = AZ_ALIGN_UP(r[i].bytes, 4096u);
		if (i == KV_BIN) {
			if (!az_segbuf_kalloc_unlocked(&m->bin_seg, sz, off, true)) {
				m->allocated = true;
				az_venc_mem_kfree_unlocked(m);
				return false;
			}
			off += m->bin_seg.total_bytes;
		} else {
			if (!az_chunk_kalloc_unlocked(&m->chunks[i], sz, off, true)) {
				m->allocated = true;
				az_venc_mem_kfree_unlocked(m);
				return false;
			}
			off += m->chunks[i].bytes;
		}
	}
	m->allocated = true;
	return true;
}

/* ---- kv_provider callbacks (called strictly under az_vdec_mtx) ---- */

static int
az_venc_prov_ready(void *core)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)core;
	/* Note: when VPU is idle power-collapsed (az_vpu_power_collapsed == true), az_hfi_ready is
	 * intentionally false until az_venc_prov_acquire() hot-resumes via az_vpu_resume_locked(). */
	if (az_vpu_leaving || hakios_is_quiescing() ||
	    (!az_hfi_ready && !az_vpu_power_collapsed) ||
	    az_vpu_state < AZ_VPU_M2_PASS) {
		return 0;
	}
	if (slot != NULL && slot->is_selftest) {
		return 1;
	}
	return (az_venc_selftest_passed == 1u) ? 1 : 0;
}

static void
az_venc_prov_status(void *core __unused, uint32_t *selftest_passed, uint32_t *active_sessions)
{
	if (selftest_passed != NULL) {
		*selftest_passed = az_venc_selftest_passed;
	}
	if (active_sessions != NULL) {
		*active_sessions = az_venc_active_cnt;
	}
}

static void
az_venc_prov_diag(void *core __unused, struct hakios_venc_caps *caps)
{
	if (caps == NULL) {
		return;
	}
	caps->hw_sessions_active = az_venc_active_cnt;
	for (unsigned i = 0; i < 6u; i++) {
		caps->reserved[i] = az_venc_selftest_diag[i];
	}
	snprintf(caps->encoder_id, sizeof(caps->encoder_id), "%.63s", az_venc_selftest_diag_str);
}

static int
az_venc_prov_acquire(void *core, struct kv_session *sess __unused, const struct kv_req *r, size_t count,
    void **lease_out, uint32_t *sid_out, struct kv_map *maps)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)core;
	uint64_t total_bytes = 0ULL;
	uint32_t blk_start = 0u, blk_cnt = 0u;
	bool iova_ok = false;
	struct az_venc_mem tmp;

	if (slot == NULL || count != KV_NBUF || slot->lease_bound || az_vpu_leaving || hakios_is_quiescing()) {
		return ENXIO;
	}
	for (size_t i = 0; i < count; i++) {
		total_bytes += (uint64_t)AZ_ALIGN_UP(r[i].bytes, 4096u);
	}
	if (total_bytes == 0ULL || total_bytes > 256ULL * 1024ULL * 1024ULL) {
		return ENOMEM;
	}

	/* Evict idle kept decoder pools if needed (heap scratch off 16 KiB kernel stack) */
	for (uint32_t tries = 0u; tries <= HAKIOS_VDEC_MAX_SESSIONS; tries++) {
		if (az_vdec_iova_alloc_locked(total_bytes, &blk_start, &blk_cnt)) {
			iova_ok = true;
			break;
		}
		lck_mtx_unlock(&az_vdec_mtx);
		struct az_vdec_pool_reap *ev = (struct az_vdec_pool_reap *)kalloc_data(sizeof(*ev), Z_WAITOK | Z_ZERO);
		lck_mtx_lock(&az_vdec_mtx);
		if (ev == NULL) {
			break;
		}
		if (az_vpu_leaving || hakios_is_quiescing() || slot->lease_bound) {
			lck_mtx_unlock(&az_vdec_mtx);
			kfree_data(ev, sizeof(*ev));
			lck_mtx_lock(&az_vdec_mtx);
			return ENODEV;
		}
		if (!az_vdec_evict_one_kept_locked(false, 0ULL, HAKIOS_VDEC_MAX_SESSIONS, &ev->in, &ev->out, true)) {
			lck_mtx_unlock(&az_vdec_mtx);
			kfree_data(ev, sizeof(*ev));
			lck_mtx_lock(&az_vdec_mtx);
			break;
		}
		lck_mtx_unlock(&az_vdec_mtx);
		az_out_pool_kfree_unlocked(&ev->out);
		az_in_pool_kfree_unlocked(&ev->in);
		kfree_data(ev, sizeof(*ev));
		lck_mtx_lock(&az_vdec_mtx);
		if (az_vpu_leaving || hakios_is_quiescing() || slot->lease_bound) {
			return ENODEV;
		}
	}
	if (!iova_ok) {
		az_log("AdrenoZero-VPU: venc[%u] SMMU IOVA pool exhausted (%llu MB)\n",
		    slot->slot, (unsigned long long)(total_bytes >> 20));
		return ENOMEM;
	}

	uint64_t base_off = az_vdec_iova_blk_to_off(blk_start);
	lck_mtx_unlock(&az_vdec_mtx);
	bool alloc_ok = az_venc_mem_kalloc_unlocked(&tmp, r, count, base_off, blk_start, blk_cnt);
	lck_mtx_lock(&az_vdec_mtx);

	if (!alloc_ok || az_vpu_leaving || hakios_is_quiescing()) {
		az_vdec_iova_free_locked(blk_start, blk_cnt);
		if (alloc_ok) {
			lck_mtx_unlock(&az_vdec_mtx);
			az_venc_mem_kfree_unlocked(&tmp);
			lck_mtx_lock(&az_vdec_mtx);
		}
		return alloc_ok ? ENODEV : ENOMEM;
	}
	if (!az_vpu_resume_locked()) {
		az_vdec_iova_free_locked(blk_start, blk_cnt);
		lck_mtx_unlock(&az_vdec_mtx);
		az_venc_mem_kfree_unlocked(&tmp);
		lck_mtx_lock(&az_vdec_mtx);
		return EIO;
	}
	if (!az_venc_mem_smmu_map_locked(&tmp)) {
		az_vdec_iova_free_locked(blk_start, blk_cnt);
		lck_mtx_unlock(&az_vdec_mtx);
		az_venc_mem_kfree_unlocked(&tmp);
		lck_mtx_lock(&az_vdec_mtx);
		return ENOMEM;
	}

	slot->mem = tmp;
	slot->lease_bound = true;
	slot->rx_seq = 0u;

	uint32_t sid = az_vdec_sid_gen++;
	if (sid == 0u) {
		sid = az_vdec_sid_gen++;
	}
	*sid_out = sid;
	*lease_out = slot;

	for (size_t i = 0; i < count; i++) {
		if (i == KV_BIN) {
			maps[i].iova = AZ_IOVA_BASE + slot->mem.bin_seg.iova_off;
			maps[i].cpu = NULL;
			maps[i].capacity = slot->mem.bin_seg.total_bytes;
			maps[i].region = r[i].region;
		} else {
			maps[i].iova = AZ_IOVA_BASE + slot->mem.chunks[i].iova_off;
			maps[i].cpu = (i >= KV_RAW0) ? (void *)slot->mem.chunks[i].va : NULL;
			maps[i].capacity = slot->mem.chunks[i].bytes;
			maps[i].region = r[i].region;
		}
	}

	az_vdec_active_cnt++;
	az_venc_active_cnt++;
	az_venc_stat_opens++;
	thread_wakeup((event_t)&az_vdec_rx_wake);
	return 0;
}

static int
az_venc_prov_ids(void *lease __unused, uint32_t *frame_id, uint32_t *packet_id)
{
	if (az_vpu_leaving || hakios_is_quiescing() || !az_hfi_ready || az_vpu_power_collapsed) {
		return EIO;
	}
	*frame_id = az_hfi_seq_gen++;
	*packet_id = az_hfi_pkt_gen++;
	return 0;
}

static int
az_venc_prov_send(void *lease __unused, const void *wire, size_t len)
{
	if (az_vpu_leaving || hakios_is_quiescing() || !az_hfi_ready || az_vpu_power_collapsed) {
		return EIO;
	}
	if (!az_hfi_ring_push_cmd(wire, (uint32_t)len)) {
		return EIO;
	}
	thread_wakeup((event_t)&az_vdec_rx_wake);
	return 0;
}

static int
az_venc_prov_wait(void *lease, uint32_t packet_id __unused, unsigned timeout_ms)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)lease;
	uint64_t end_abs;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &end_abs);
	while (!slot->sess.ack && slot->sess.state != KV_FAULT && !az_vpu_leaving && !hakios_is_quiescing()) {
		if (az_vdec_pump_locked()) {
			continue;
		}
		if (mach_absolute_time() >= end_abs) {
			return ETIMEDOUT;
		}
		uint64_t step_dl;
		clock_interval_to_deadline(az_vpu_irq_active() ? 5u : 1u, NSEC_PER_MSEC, &step_dl);
		if (step_dl > end_abs) {
			step_dl = end_abs;
		}
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&slot->wait_ev,
		    THREAD_UNINT, step_dl);
	}
	if (az_vpu_leaving || hakios_is_quiescing() || slot->sess.state == KV_FAULT) {
		return EIO;
	}
	return slot->sess.ack ? 0 : ETIMEDOUT;
}

static int
az_venc_prov_wait_event(void *lease, unsigned timeout_ms)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)lease;
	uint64_t end_abs;
	uint32_t start_seq = slot->rx_seq;

	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &end_abs);
	while (slot->rx_seq == start_seq && slot->sess.state != KV_FAULT && !slot->closing && !az_vpu_leaving && !hakios_is_quiescing()) {
		if (az_vdec_pump_locked()) {
			if (slot->rx_seq != start_seq || slot->sess.state == KV_FAULT) {
				break;
			}
		}
		if (mach_absolute_time() >= end_abs) {
			return EAGAIN;
		}
		uint64_t step_dl;
		clock_interval_to_deadline(az_vpu_irq_active() ? 5u : 1u, NSEC_PER_MSEC, &step_dl);
		if (step_dl > end_abs) {
			step_dl = end_abs;
		}
		wait_result_t wr = lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
		    (event_t)&slot->wait_ev, THREAD_ABORTSAFE, step_dl);
		if (wr == THREAD_INTERRUPTED) {
			return EINTR;
		}
	}
	return (slot->sess.state == KV_FAULT || slot->closing || az_vpu_leaving || hakios_is_quiescing()) ? EIO : 0;
}

static int
az_venc_prov_sync(void *lease, unsigned idx, int to_device, size_t offset, size_t len)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)lease;
	if (slot == NULL || idx < KV_RAW0 || idx >= KV_NBUF || !slot->mem.allocated) {
		return EINVAL;
	}
	vm_offset_t va = slot->mem.chunks[idx].va;
	if (va == 0 || offset > slot->mem.chunks[idx].bytes || len > slot->mem.chunks[idx].bytes - offset) {
		return EINVAL;
	}
	if (to_device) {
		az_dma_sync_for_dev(va + (vm_offset_t)offset, (uint32_t)len);
	} else {
		az_dma_sync_for_cpu(va + (vm_offset_t)offset, (uint32_t)len);
	}
	return 0;
}

static void
az_venc_prov_retire(void *lease, enum kv_retirement how)
{
	struct az_venc_slot *slot = (struct az_venc_slot *)lease;
	struct az_venc_mem reap;

	if (slot == NULL || !slot->lease_bound) {
		return;
	}
	if (!slot->is_selftest) {
		az_venc_stat_subs += slot->sess.frames_submitted;
		az_venc_stat_frames += slot->sess.frames_completed;
		az_venc_stat_bytes += slot->sess.bytes_encoded;
		if (how == KV_QUARANTINE) {
			az_venc_stat_errs++;
		}
		az_log("AdrenoZero-VPU: venc[%u] closed (%ux%u@%u sub=%llu done=%llu bytes=%llu disp=%u)\n",
		    slot->slot, slot->sess.geom.width, slot->sess.geom.height, slot->sess.geom.fps,
		    (unsigned long long)slot->sess.frames_submitted,
		    (unsigned long long)slot->sess.frames_completed,
		    (unsigned long long)slot->sess.bytes_encoded,
		    (unsigned)how);
	}

	slot->lease_bound = false;
	if (az_vdec_active_cnt > 0u) {
		az_vdec_active_cnt--;
	}
	if (az_venc_active_cnt > 0u) {
		az_venc_active_cnt--;
	}
	thread_wakeup((event_t)&slot->wait_ev);
	thread_wakeup((event_t)&az_vdec_rx_wake);

	if (how == KV_QUARANTINE) {
		/* Retain SMMU mapping & backing pages until VPU power-down/quiesce */
		if (az_venc_quarantine_cnt < AZ_VENC_MAX_QUARANTINE) {
			az_venc_quarantined[az_venc_quarantine_cnt++] = slot->mem;
		}
		bzero(&slot->mem, sizeof(slot->mem));
		az_log("AdrenoZero-VPU: venc[%u] QUARANTINED (total=%u)\n", slot->slot, az_venc_quarantine_cnt);
		return;
	}

	reap = slot->mem;
	bzero(&slot->mem, sizeof(slot->mem));
	az_venc_mem_smmu_unmap_locked(&reap);
	az_vdec_iova_free_locked(reap.blk_start, reap.blk_cnt);
	lck_mtx_unlock(&az_vdec_mtx);
	az_venc_mem_kfree_unlocked(&reap);
	lck_mtx_lock(&az_vdec_mtx);
}

static const struct kv_provider az_venc_provider = {
	.ready      = az_venc_prov_ready,
	.status     = az_venc_prov_status,
	.acquire    = az_venc_prov_acquire,
	.ids        = az_venc_prov_ids,
	.send       = az_venc_prov_send,
	.wait       = az_venc_prov_wait,
	.wait_event = az_venc_prov_wait_event,
	.sync       = az_venc_prov_sync,
	.retire     = az_venc_prov_retire,
	.diag       = az_venc_prov_diag,
};

/* ---- Shared RX router & watchdog hook (called under az_vdec_mtx) ---- */

static void
az_venc_dispatch_frame_locked(const uint8_t *rx_buf, uint32_t rx_len)
{
	if (rx_len < sizeof(struct az_hfi_frame_hdr)) {
		return;
	}
	const struct az_hfi_frame_hdr *fh = (const struct az_hfi_frame_hdr *)rx_buf;
	if (fh->session_id == 0u) {
		return;
	}
	for (uint32_t i = 0; i < AZ_VENC_TOTAL_SLOTS; i++) {
		struct az_venc_slot *slot = &az_venc_slots[i];
		if (slot->lease_bound && slot->sess.sid == fh->session_id) {
			int rc = kv_receive(&slot->sess, rx_buf, rx_len);
			if (rc != 0 && rc != ENOENT) {
				uint32_t p0_type = 0u, p0_flags = 0u, p0_port = 0u, p0_id = 0u;
				if (rx_len >= sizeof(struct az_hfi_frame_hdr) + sizeof(struct az_hfi_pkt_hdr)) {
					const struct az_hfi_pkt_hdr *ph0 = (const struct az_hfi_pkt_hdr *)(rx_buf + sizeof(struct az_hfi_frame_hdr));
					p0_type = ph0->type;
					p0_flags = ph0->flags;
					p0_port = ph0->port;
					p0_id = ph0->pkt_id;
				}
				az_venc_last_rx_pkt0[0] = p0_type;
				az_venc_last_rx_pkt0[1] = p0_flags;
				az_venc_last_rx_pkt0[2] = p0_port;
				az_venc_last_rx_pkt0[3] = p0_id;
				az_venc_last_rx_len = rx_len;
				az_log("AdrenoZero-VPU: venc[%u] rx error rc=%d sid=%u len=%u err=(%#x,%#x,%u) pkt0=(%#x,%#x,%u,%u)\n",
				    slot->slot, rc, fh->session_id, rx_len,
				    slot->sess.last_rx_err_type, slot->sess.last_rx_err_flags, slot->sess.last_rx_err_port,
				    p0_type, p0_flags, p0_port, p0_id);
			}
			slot->rx_seq++;
			thread_wakeup((event_t)&slot->wait_ev);
			return;
		}
	}
}

static void
az_venc_on_watchdog_locked(void)
{
	for (uint32_t i = 0; i < AZ_VENC_TOTAL_SLOTS; i++) {
		if (az_venc_slots[i].lease_bound) {
			kv_core_fault(&az_venc_slots[i].sess);
			az_venc_slots[i].rx_seq++;
			thread_wakeup((event_t)&az_venc_slots[i].wait_ev);
		}
	}
}

static uint32_t
az_venc_quiesce_stop_active_locked(void)
{
	uint32_t stopped = 0u;
	for (uint32_t i = 0; i < AZ_VENC_TOTAL_SLOTS; i++) {
		struct az_venc_slot *slot = &az_venc_slots[i];
		if (slot->lease_bound && slot->sess.sid != 0u && az_hfi_ready && !az_vpu_power_collapsed) {
			uint32_t sid = slot->sess.sid;
			if (slot->sess.raw_started) {
				(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
				    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
				    AZ_HFI_PAY_NONE, AZ_HFI_PORT_RAW, NULL, 0u);
			}
			if (slot->sess.coded_started) {
				(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_STOP,
				    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
				    AZ_HFI_PAY_NONE, AZ_HFI_PORT_BITSTREAM, NULL, 0u);
			}
			(void)az_hfi_send_sess_pkt(sid, AZ_HFI_CMD_CLOSE,
			    AZ_HFI_HF_RESP | AZ_HFI_HF_INTR | AZ_HFI_HF_NON_DISCARD,
			    AZ_HFI_PAY_NONE, AZ_HFI_PORT_NONE, NULL, 0u);
			stopped++;
		}
	}
	if (stopped > 0u) {
		uint64_t end_abs;
		clock_interval_to_deadline(80u, NSEC_PER_MSEC, &end_abs);
		while (mach_absolute_time() < end_abs) {
			(void)az_vdec_pump_locked();
			uint64_t step_dl;
			clock_interval_to_deadline(2u, NSEC_PER_MSEC, &step_dl);
			(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT,
			    (event_t)&az_vdec_rx_wake, THREAD_UNINT, step_dl);
		}
	}
	return stopped;
}

static void
az_venc_quiesce_active_locked(void)
{
	for (uint32_t i = 0; i < AZ_VENC_TOTAL_SLOTS; i++) {
		if (az_venc_slots[i].lease_bound || az_venc_slots[i].fd_open) {
			kv_core_fault(&az_venc_slots[i].sess);
			az_venc_slots[i].rx_seq++;
			thread_wakeup((event_t)&az_venc_slots[i].wait_ev);
		}
	}
}

/* ---- Boot-time M2-ENC real hardware H.264 encode selftest (256x256, 2 frames) ---- */

static int
az_venc_kcopy_in(uint64_t src, void *dst, size_t n)
{
	memcpy(dst, (const void *)(uintptr_t)src, n);
	return 0;
}

static int
az_venc_kcopy_out(const void *src, uint64_t dst, size_t n)
{
	memcpy((void *)(uintptr_t)dst, src, n);
	return 0;
}

static bool
az_venc_m2_selftest(void)
{
	static const struct kv_copy kcopy = { az_venc_kcopy_in, az_venc_kcopy_out, 1u };
	struct az_venc_slot *slot = &az_venc_slots[AZ_VENC_SELFTEST_SLOT];
	uint64_t t0 = mach_absolute_time(), dt_ns = 0ULL;
	uint8_t *yuv = NULL;
	uint8_t *au_buf = NULL;
	uint32_t yuv_sz = 0u, au_cap = 0u;
	struct hakios_venc_open op;
	bool ok = false;
	unsigned got_cfg = 0u, got_idr = 0u, got_frames = 0u, got_eos = 0u;
	uint64_t total_bytes = 0ULL;
	uint32_t diag_stage = 0u;
	int diag_rc = 0;
	uint32_t err_type = 0u, err_flags = 0u, err_port = 0u;

	bzero(slot, sizeof(*slot));
	bzero(az_venc_last_rx_pkt0, sizeof(az_venc_last_rx_pkt0));
	az_venc_last_rx_len = 0u;
	slot->slot = AZ_VENC_SELFTEST_SLOT;
	slot->is_selftest = true;
	kv_init(&slot->sess, &az_venc_provider, slot);

	bzero(&op, sizeof(op));
	op.abi_version = HAKIOS_VENC_ABI_VERSION;
	op.width = 256u;
	op.height = 256u;
	op.fps = 30u;
	op.bitrate = 1000000u;
	op.format = HAKIOS_VENC_NV12_VIDEO;
	op.gop_frames = 30u;

	lck_mtx_lock(&az_vdec_mtx);
	int rc = kv_ioctl(&slot->sess, VENC_IOC_OPEN, &op, &kcopy);
	err_type = slot->sess.last_rx_err_type;
	err_flags = slot->sess.last_rx_err_flags;
	err_port = slot->sess.last_rx_err_port;
	lck_mtx_unlock(&az_vdec_mtx);
	if (rc != 0) {
		diag_stage = 1u;
		diag_rc = rc;
		az_log("AdrenoZero-VPU: M2-ENC FAIL: OPEN rc=%d\n", rc);
		goto record_diag;
	}

	yuv_sz = op.raw_bytes;
	au_cap = op.max_au_bytes;
	yuv = kalloc_data(yuv_sz, Z_WAITOK);
	au_buf = kalloc_data(au_cap, Z_WAITOK);
	if (yuv == NULL || au_buf == NULL) {
		diag_stage = 2u;
		diag_rc = ENOMEM;
		az_log("AdrenoZero-VPU: M2-ENC FAIL: kalloc failed\n");
		goto cleanup;
	}

	/* Generate deterministic 256x256 limited-range BT.601 colorbars & submit 2 frames */
	for (unsigned f = 0; f < 2u; f++) {
		bzero(yuv, yuv_sz);
		for (unsigned y = 0; y < 256u; y++) {
			for (unsigned x = 0; x < 256u; x++) {
				yuv[y * op.y_stride + x] = (uint8_t)(16u + (((x / 32u + y / 32u + f * 3u) & 7u) * 28u));
			}
		}
		for (unsigned y = 0; y < 128u; y++) {
			uint8_t *uv = yuv + op.uv_offset + y * op.y_stride;
			for (unsigned x = 0; x < 256u; x += 2u) {
				uv[x]     = (uint8_t)(80u + ((x / 4u + f * 16u) & 63u));
				uv[x + 1] = (uint8_t)(176u - ((y / 2u + f * 16u) & 63u));
			}
		}
		struct hakios_venc_submit sub;
		bzero(&sub, sizeof(sub));
		sub.nv12_ptr = (uint64_t)(uintptr_t)yuv;
		sub.user_tag = 0x53454C4600000001ULL + f;
		sub.pts_ns = (int64_t)(f + 1u) * 33333333LL;
		sub.bytes = yuv_sz;
		sub.flags = (f == 0u) ? HAKIOS_VENC_SUB_FORCE_IDR : 0u;
		sub.timeout_ms = 500u;

		lck_mtx_lock(&az_vdec_mtx);
		rc = kv_ioctl(&slot->sess, VENC_IOC_SUBMIT, &sub, &kcopy);
		err_type = slot->sess.last_rx_err_type;
		err_flags = slot->sess.last_rx_err_flags;
		err_port = slot->sess.last_rx_err_port;
		lck_mtx_unlock(&az_vdec_mtx);
		if (rc != 0) {
			diag_stage = 3u + f;
			diag_rc = rc;
			az_log("AdrenoZero-VPU: M2-ENC FAIL: SUBMIT[%u] rc=%d\n", f, rc);
			goto cleanup;
		}
	}

	lck_mtx_lock(&az_vdec_mtx);
	rc = kv_ioctl(&slot->sess, VENC_IOC_DRAIN, NULL, &kcopy);
	err_type = slot->sess.last_rx_err_type;
	err_flags = slot->sess.last_rx_err_flags;
	err_port = slot->sess.last_rx_err_port;
	lck_mtx_unlock(&az_vdec_mtx);
	if (rc != 0) {
		diag_stage = 5u;
		diag_rc = rc;
		az_log("AdrenoZero-VPU: M2-ENC FAIL: DRAIN rc=%d\n", rc);
		goto cleanup;
	}

	for (unsigned poll = 0; poll < 32u && !got_eos; poll++) {
		struct hakios_venc_dequeue dq;
		bzero(&dq, sizeof(dq));
		dq.out_ptr = (uint64_t)(uintptr_t)au_buf;
		dq.cap = au_cap;
		dq.timeout_ms = 1000u;

		lck_mtx_lock(&az_vdec_mtx);
		rc = kv_ioctl(&slot->sess, VENC_IOC_DEQUEUE, &dq, &kcopy);
		err_type = slot->sess.last_rx_err_type;
		err_flags = slot->sess.last_rx_err_flags;
		err_port = slot->sess.last_rx_err_port;
		lck_mtx_unlock(&az_vdec_mtx);
		if (rc == EAGAIN) {
			continue;
		}
		if (rc != 0) {
			diag_stage = 6u;
			diag_rc = rc;
			az_log("AdrenoZero-VPU: M2-ENC FAIL: DEQUEUE rc=%d (frames=%u cfg=%u idr=%u last_err=(%#x,%#x,%u))\n",
			    rc, got_frames, got_cfg, got_idr, err_type, err_flags, err_port);
			goto cleanup;
		}
		if (dq.flags & HAKIOS_VENC_CONFIG) got_cfg++;
		if (dq.flags & HAKIOS_VENC_IDR)    got_idr++;
		if (dq.flags & HAKIOS_VENC_FRAME)  got_frames++;
		total_bytes += dq.bytes;
		if (dq.flags & HAKIOS_VENC_EOS)    got_eos = 1u;
	}

	ok = (got_cfg >= 1u && got_idr >= 1u && got_frames == 2u && got_eos == 1u && total_bytes >= 64ULL);
	diag_stage = ok ? 8u : 7u;
	diag_rc = ok ? 0 : ETIMEDOUT;

cleanup:
	lck_mtx_lock(&az_vdec_mtx);
	if (err_type == 0u) {
		err_type = slot->sess.last_rx_err_type;
		err_flags = slot->sess.last_rx_err_flags;
		err_port = slot->sess.last_rx_err_port;
	}
	kv_close(&slot->sess);
	lck_mtx_unlock(&az_vdec_mtx);

	if (yuv != NULL) {
		kfree_data(yuv, yuv_sz);
	}
	if (au_buf != NULL) {
		kfree_data(au_buf, au_cap);
	}
record_diag:
	az_venc_selftest_diag[0] = (diag_stage << 16) | ((uint32_t)diag_rc & 0xffffu);
	az_venc_selftest_diag[1] = ((got_cfg & 0xffu) << 24) | ((got_idr & 0xffu) << 16) |
	                           ((got_frames & 0xffu) << 8) | (got_eos & 0xffu);
	az_venc_selftest_diag[2] = (uint32_t)total_bytes;
	az_venc_selftest_diag[3] = err_type;
	az_venc_selftest_diag[4] = err_flags;
	az_venc_selftest_diag[5] = ((err_port & 0xffffu) << 16) | (az_venc_last_rx_len & 0xffffu);
	snprintf(az_venc_selftest_diag_str, sizeof(az_venc_selftest_diag_str),
	    "DIAG s=%u rc=%d f=%u/%u/%u/%u b=%u p0=%x/%x/%u",
	    diag_stage, diag_rc, got_cfg, got_idr, got_frames, got_eos,
	    (unsigned)total_bytes, az_venc_last_rx_pkt0[0], az_venc_last_rx_pkt0[1],
	    az_venc_last_rx_pkt0[2]);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
	if (ok) {
		az_venc_selftest_passed = 1u;
		az_log("AdrenoZero-VPU: M2-ENC ALL GREEN (256x256->%lluB, cfg=%u, idr=%u, frames=%u, dt=%llums)\n",
		    (unsigned long long)total_bytes, got_cfg, got_idr, got_frames,
		    (unsigned long long)(dt_ns / NSEC_PER_MSEC));
	} else {
		az_venc_selftest_passed = 0u;
		az_log("AdrenoZero-VPU: M2-ENC FAIL (cfg=%u idr=%u frames=%u eos=%u bytes=%llu dt=%llums)\n",
		    got_cfg, got_idr, got_frames, got_eos, (unsigned long long)total_bytes,
		    (unsigned long long)(dt_ns / NSEC_PER_MSEC));
	}
	return ok;
}

/* ---- /dev/hakios-venc clone cdev (0666, max 4 concurrent sessions) ---- */

static int
az_venc_dev_clone(__unused dev_t dev, int action)
{
	int minor_out = (int)AZ_VENC_MAX_SESSIONS;

	if (action == DEVFS_CLONE_FREE) {
		return 0;
	}
	if (action != DEVFS_CLONE_ALLOC) {
		return -1;
	}
	lck_mtx_lock(&az_vdec_mtx);
	for (uint32_t k = 0; k < AZ_VENC_MAX_SESSIONS; k++) {
		uint32_t idx = (az_venc_clone_rr + k) % AZ_VENC_MAX_SESSIONS;
		if (!az_venc_slots[idx].fd_open && !az_venc_slots[idx].open_busy &&
		    az_venc_slots[idx].inflight_io == 0u && !az_venc_slots[idx].lease_bound) {
			minor_out = (int)idx;
			az_venc_clone_rr = (idx + 1u) % AZ_VENC_MAX_SESSIONS;
			break;
		}
	}
	lck_mtx_unlock(&az_vdec_mtx);
	return minor_out;
}

static int
az_venc_dev_open(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int m = minor(dev);

	if (az_vpu_leaving || hakios_is_quiescing() || az_vpu_state < AZ_VPU_M2_PASS) {
		return ENODEV;
	}
	if (m < 0 || (uint32_t)m >= AZ_VENC_MAX_SESSIONS) {
		return EBUSY;
	}
	lck_mtx_lock(&az_vdec_mtx);
	struct az_venc_slot *slot = &az_venc_slots[m];
	if (slot->fd_open || slot->open_busy || slot->inflight_io != 0u || slot->lease_bound) {
		lck_mtx_unlock(&az_vdec_mtx);
		return EBUSY;
	}
	bzero(slot, sizeof(*slot));
	slot->slot = (uint32_t)m;
	slot->fd_open = true;
	kv_init(&slot->sess, &az_venc_provider, slot);
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_venc_dev_close(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int m = minor(dev);

	if (m < 0 || (uint32_t)m >= AZ_VENC_MAX_SESSIONS) {
		return 0;
	}
	lck_mtx_lock(&az_vdec_mtx);
	struct az_venc_slot *slot = &az_venc_slots[m];
	slot->closing = true;
	thread_wakeup((event_t)&slot->wait_ev);
	while ((slot->open_busy || slot->inflight_io > 0u) && !az_vpu_leaving && !hakios_is_quiescing()) {
		uint64_t dl;
		clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
		(void)lck_mtx_sleep_deadline(&az_vdec_mtx, LCK_SLEEP_DEFAULT, (event_t)&slot->wait_ev,
		    THREAD_UNINT, dl);
	}
	if (slot->fd_open) {
		kv_close(&slot->sess);
		slot->fd_open = false;
	}
	slot->closing = false;
	lck_mtx_unlock(&az_vdec_mtx);
	return 0;
}

static int
az_venc_dev_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int m = minor(dev);
	int rc;

	if (m < 0 || (uint32_t)m >= AZ_VENC_MAX_SESSIONS) {
		return ENODEV;
	}
	lck_mtx_lock(&az_vdec_mtx);
	struct az_venc_slot *slot = &az_venc_slots[m];
	if (!slot->fd_open || slot->closing || az_vpu_leaving || hakios_is_quiescing()) {
		lck_mtx_unlock(&az_vdec_mtx);
		return ENODEV;
	}
	if (cmd == VENC_IOC_CAPS) {
		rc = kv_xnu_ioctl(&slot->sess, cmd, data);
		lck_mtx_unlock(&az_vdec_mtx);
		return rc;
	}
	if (cmd == VENC_IOC_OPEN) {
		if (slot->open_busy || slot->inflight_io > 0u) {
			lck_mtx_unlock(&az_vdec_mtx);
			return EBUSY;
		}
		slot->open_busy = true;
		rc = kv_xnu_ioctl(&slot->sess, cmd, data);
		slot->open_busy = false;
		thread_wakeup((event_t)&slot->wait_ev);
		lck_mtx_unlock(&az_vdec_mtx);
		return rc;
	}
	/* SUBMIT / DEQUEUE / DRAIN: serialized by az_vdec_mtx without stalling each other during wait_event */
	if (slot->open_busy) {
		lck_mtx_unlock(&az_vdec_mtx);
		return EBUSY;
	}
	slot->inflight_io++;
	rc = kv_xnu_ioctl(&slot->sess, cmd, data);
	if (slot->inflight_io > 0u) {
		slot->inflight_io--;
	}
	if (cmd == VENC_IOC_DRAIN || slot->inflight_io == 0u) {
		thread_wakeup((event_t)&slot->wait_ev);
	}
	lck_mtx_unlock(&az_vdec_mtx);
	return rc;
}

static const struct cdevsw az_venc_cdevsw = {
	.d_open     = az_venc_dev_open,
	.d_close    = az_venc_dev_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = az_venc_dev_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0
};

static bool
az_venc_register_cdev(void)
{
	int major;

	if (az_venc_cdev_ready) {
		return true;
	}
	major = cdevsw_add(-1, &az_venc_cdevsw);
	if (major < 0 ||
	    devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	        az_venc_dev_clone, "hakios-venc") == NULL) {
		az_log("AdrenoZero-VPU: M2-ENC FAIL: register /dev/hakios-venc failed (major=%d)\n", major);
		return false;
	}
	az_venc_cdev_ready = true;
	az_log("AdrenoZero-VPU: M2-ENC READY: /dev/hakios-venc (0666, ABI v%u, selftest=%u, 60fps 1080x2400/1124x2436, enc=%s)\n",
	    HAKIOS_VENC_ABI_VERSION, az_venc_selftest_passed, HAKIOS_VENC_ENCODER_ID);
	return true;
}

static int
sysctl_venc_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char line[256];

	lck_mtx_lock(&az_vdec_mtx);
	snprintf(line, sizeof(line),
	    "abi=%u selftest=%u ready=%u active=%u opens=%llu subs=%llu frames=%llu bytes=%llu errs=%llu quar=%u diag=\"%s\" enc=%s",
	    HAKIOS_VENC_ABI_VERSION, az_venc_selftest_passed, (unsigned)az_venc_cdev_ready, az_venc_active_cnt,
	    (unsigned long long)az_venc_stat_opens, (unsigned long long)az_venc_stat_subs,
	    (unsigned long long)az_venc_stat_frames, (unsigned long long)az_venc_stat_bytes,
	    (unsigned long long)az_venc_stat_errs, az_venc_quarantine_cnt, az_venc_selftest_diag_str, HAKIOS_VENC_ENCODER_ID);
	lck_mtx_unlock(&az_vdec_mtx);
	return SYSCTL_OUT(req, line, strnlen(line, sizeof(line) - 1u) + 1u);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, venc_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_venc_stats, "A", "SM8550 Iris3 hardware AVC encoder stats");
