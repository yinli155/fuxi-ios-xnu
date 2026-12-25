#ifndef HAKIOS_R925_ISLAND_K40_K44B_H
#define HAKIOS_R925_ISLAND_K40_K44B_H

/*
 * R925-ISLAND-NOFLICKER + K40-NO-EXT-WF + K44B-TOUCH-GRACE:
 * Pure-Integer (0-FP/SIMD, bounded-stack) single-source-of-truth kernel logic shared by:
 *   - iokit/Kernel/MiniIOMobileFramebuffer.cpp (lastHkdpFgSlot -> nf1_skip == 0)
 *   - bsd/dev/hakios.cpufreq.c + bsd/kern/kern_memorystatus.c (K40 ext wf isolation)
 *   - iokit/Kernel/hakios.gpu.cpp (K44B 650ms touch-return fast-pass)
 *   - Host O2+ASan/UBSan test suite (test_r925_kernel_island_wifi.c)
 *
 * Escape hatches (0 B default boot-args, all default ON = 1):
 *   - `k40_no_ext_wf=0`: disables K40 background wallpaper/overlay extension [launch-wf] filter.
 *   - `k44b_touch_grace=0`: disables K44B 650ms touch-window pace_sleep_us exemption.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R925_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R925_NOFP
#endif

#define HAKIOS_R925_DPU_SLOT_NONE       0xffffffffu
#define HAKIOS_R925_DPU_NUM_SLOTS       4u
#define HAKIOS_R925_K44B_TOUCH_GRACE_MS 650u

/* ========================================================================== *
 * 1. DPU Last Valid HKDP Foreground Slot Tracker (nf1_skip == 0)             *
 * ========================================================================== */

typedef struct {
	uint32_t slot;  /* 0..3 or HAKIOS_R925_DPU_SLOT_NONE */
	uint32_t sid;   /* surfaces[1] IOSurface ID */
	uint32_t gen;   /* consumed HKDP lease generation */
} hakios_r925_dpu_last_fg_t;

static inline void HAKIOS_R925_NOFP
hakios_r925_dpu_last_fg_clear(hakios_r925_dpu_last_fg_t *st)
{
	if (st == NULL) {
		return;
	}
	st->slot = HAKIOS_R925_DPU_SLOT_NONE;
	st->sid = 0u;
	st->gen = 0u;
}

static inline void HAKIOS_R925_NOFP
hakios_r925_dpu_last_fg_record(hakios_r925_dpu_last_fg_t *st,
    uint32_t slot, uint32_t sid, uint32_t gen)
{
	if (st == NULL) {
		return;
	}
	if (slot < HAKIOS_R925_DPU_NUM_SLOTS && sid != 0u && gen != 0u) {
		st->slot = slot;
		st->sid = sid;
		st->gen = gen;
	} else {
		hakios_r925_dpu_last_fg_clear(st);
	}
}

/*
 * Invalidate ONLY when physical slot `slot` is actually about to be overwritten
 * by a new CPU write (BeginFrame / BeginDualFrame / needWriteBg vigIdx) or a
 * new GPU direct lease (GrantDirectLease / CommitDirectSingle).
 * NEVER called on CommitLocked single-pipe transition to another slot!
 */
static inline void HAKIOS_R925_NOFP
hakios_r925_dpu_last_fg_invalidate_slot(hakios_r925_dpu_last_fg_t *st, uint32_t slot)
{
	if (st == NULL || slot >= HAKIOS_R925_DPU_NUM_SLOTS) {
		return;
	}
	if (st->slot == slot) {
		hakios_r925_dpu_last_fg_clear(st);
	}
}

/*
 * Non-blocking 2-pass free-slot selector:
 *   Pass 0: pick first free slot != preserve_slot so untouched lastHkdpFg pixels
 *           survive 1-2 single-pipe transition frames until frozen into fNativeLayer1.
 *   Pass 1: fall back to preserve_slot if it is the only free slot (zero starvation).
 */
static inline uint32_t HAKIOS_R925_NOFP
hakios_r925_dpu_pick_free_prefer_preserve(uint32_t start_cursor, uint32_t total_slots,
    uint32_t busy_mask, uint32_t preserve_slot)
{
	if (total_slots == 0u || total_slots > HAKIOS_R925_DPU_NUM_SLOTS) {
		return HAKIOS_R925_DPU_SLOT_NONE;
	}
	for (uint32_t k = 0u; k < total_slots; k++) {
		uint32_t s = (start_cursor + k) % total_slots;
		if (s != preserve_slot && (busy_mask & (1u << s)) == 0u) {
			return s;
		}
	}
	if (preserve_slot < total_slots && (busy_mask & (1u << preserve_slot)) == 0u) {
		return preserve_slot;
	}
	return HAKIOS_R925_DPU_SLOT_NONE;
}

/*
 * Relaxed read-lock eligibility check for fuxiDpuAcquireDualFgReadLock():
 * Allows locking `req_slot` for streaming freeze into Cached fNativeLayer1 when:
 *   - Hardware DPU buffers are live (`flip_mode != 0`, `dual_ready`, `panel_120`, `!stopping`);
 *   - NO GPU lease or CPU write currently holds `req_slot` (zero race / zero UAF);
 *   - EITHER live dual-pipe metadata matches (`dual_on || req_slot == dma_pending`),
 *     OR preserved untouched `last_fg` metadata matches (`req_slot == last_fg->slot &&
 *     req_gen == last_fg->gen && req_sid == last_fg->sid`, even after `dual_on == false`!).
 */
static inline bool HAKIOS_R925_NOFP
hakios_r925_dpu_can_acquire_fg_read_lock(
    uint32_t flip_mode, bool stopping, bool dual_ready, bool panel_120, bool buf_mapped,
    bool dual_on, uint32_t dual_fg_slot, uint32_t dual_fg_gen, uint32_t dual_fg_sid,
    uint32_t dma_front, uint32_t dma_pending, uint32_t write_or_lease_mask,
    const hakios_r925_dpu_last_fg_t *last_fg,
    uint32_t req_slot, uint32_t req_gen, uint32_t req_sid)
{
	if (req_slot >= HAKIOS_R925_DPU_NUM_SLOTS || req_gen == 0u || req_sid == 0u) {
		return false;
	}
	if (flip_mode == 0u || stopping || !dual_ready || !panel_120 || !buf_mapped) {
		return false;
	}
	if ((write_or_lease_mask & (1u << req_slot)) != 0u) {
		return false;
	}
	if ((dual_on || req_slot == dma_pending) &&
	    req_slot == dual_fg_slot && req_gen == dual_fg_gen && req_sid == dual_fg_sid &&
	    (req_slot == dma_front || req_slot == dma_pending)) {
		return true;
	}
	if (last_fg != NULL &&
	    req_slot == last_fg->slot && req_gen == last_fg->gen && req_sid == last_fg->sid) {
		return true;
	}
	return false;
}

/* ========================================================================== *
 * 2. K40 Launch-Waterfall Background Extension Isolation                     *
 * ========================================================================== */

static inline bool HAKIOS_R925_NOFP
hakios_r925_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
		char ca = a[i];
		char cb = b[i];
		if (ca != cb) {
			return false;
		}
		if (ca == '\0') {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_R925_NOFP
hakios_r925_strprefix(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
		char cp = prefix[i];
		if (cp == '\0') {
			return true;
		}
		if (s[i] != cp) {
			return false;
		}
	}
	return false;
}

/*
 * Returns true if `comm` is a background wallpaper or system overlay extension
 * that must NEVER hijack [launch-wf] or K40B X3/A510 launch-privilege preemption.
 * Prefix matches handle BSD XNU MAXCOMLEN (15/16-char p_comm truncation) cleanly.
 */
static inline bool HAKIOS_R925_NOFP
hakios_r925_k40_is_blocked_ext(const char *comm)
{
	if (comm == NULL || comm[0] == '\0') {
		return false;
	}
	return hakios_r925_streq(comm, "AegirPoster") ||
	       hakios_r925_strprefix(comm, "GradientPosterE") ||
	       hakios_r925_strprefix(comm, "PhotosPosterPro") ||
	       hakios_r925_streq(comm, "PosterBoard") ||
	       hakios_r925_streq(comm, "MediaRemoteUI") ||
	       hakios_r925_streq(comm, "ClockAngel") ||
	       hakios_r925_strprefix(comm, "widget_kit_exte");
}

static inline bool HAKIOS_R925_NOFP
hakios_r925_k40_should_block_ext_wf(bool enabled, const char *comm)
{
	return enabled && hakios_r925_k40_is_blocked_ext(comm);
}

/* ========================================================================== *
 * 3. K44B Touch-Return Fast-Pass (<= 650ms Touch Boost Window)               *
 * ========================================================================== */

/*
 * During an active touch interaction window (<= 650ms, e.g. tapping Dynamic Island
 * to return to QQMusic), exempt K44B's 16ms `pace_sleep_us` sleep while keeping
 * `comp_yield_us` (compositor micro-yield) and all other K44B protections intact.
 * Returns true if a non-zero `pace_sleep_us` was exempted.
 */
static inline bool HAKIOS_R925_NOFP
hakios_r925_k44b_apply_touch_grace(bool touch_grace_en, bool touch_active,
    uint32_t *pace_sleep_us)
{
	if (pace_sleep_us == NULL || !touch_grace_en || !touch_active) {
		return false;
	}
	if (*pace_sleep_us > 0u) {
		*pace_sleep_us = 0u;
		return true;
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R925_ISLAND_K40_K44B_H */
