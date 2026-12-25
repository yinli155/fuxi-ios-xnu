#ifndef HAKIOS_R929_ISLAND_DOUYIN_DPU_H
#define HAKIOS_R929_ISLAND_DOUYIN_DPU_H

/*
 * R929-ISLAND120-DOUYIN-ZEROFLASH-K40EXT:
 * Pure-Integer (0-FP/SIMD, bounded-stack <= 384 B) single-source-of-truth logic shared by:
 *   - iokit/Kernel/MiniIOMobileFramebuffer.cpp:
 *       * K1 (`dpu_same_frame_reuse`, default 1, `=0` reverts to r865):
 *         Same-frame unqueued `prevSlot` in-place direct lease reuse eliminating
 *         Dynamic Island / multi-pass `expired=+21/+37` & 4-core CPU fallback.
 *       * K2 (`dpu_r929_slot4`, default 1, `=0` reverts to r925):
 *         - 4-slot independent HKDP FG metadata table (`slots[0..3] = {sid, gen}`)
 *           + 4-bit `preserveMask` free-slot selection (non-blocking 2-pass, zero starvation)
 *           + upgraded `fuxiDpuBeginDualFrameReuseFg` (eliminates `fallbacks=107`)
 *           + upgraded `fuxiDpuAcquireDualFgReadLock` (4-slot untouched FG lock)
 *         - 2-slot ping-pong Cached FG metadata tracker (`fNativeLayer1` + lazy
 *           `gFuxiNativeLayer1Alt`, LRU, never clears another `sid`)
 *         - Full 4-layer (`SWAP_LAYERS=4`) `HKDP` parsing, compositing, and lease release.
 *   - bsd/dev/hakios.cpufreq.c:
 *       * K3 (`k40_no_ext_wf`, default 1, `=0` disables):
 *         Generic background extension `[launch-wf]` isolation extending r925's 7 rules
 *         with `"Poster"`, `"Exten"`, `"exten"`, `"notificationext"`, and exact prefix
 *         `"com.apple.Safari"` (16B `p_comm` for `Safari.History`), strictly preserving
 *         `"MobileSafari"`, `"com.apple.WebKit"`, and all normal foreground apps.
 *   - Host O2+ASan/UBSan test suite (`test_r929_kernel_dpu_island_douyin.c`).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R929_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R929_NOFP
#endif

#define HAKIOS_R929_DPU_SLOT_NONE   0xffffffffu
#define HAKIOS_R929_DPU_NUM_SLOTS   4u
#define HAKIOS_R929_FG_CACHE_SLOTS  2u

/* ========================================================================== *
 * K1: Same-Frame Unqueued prevSlot In-Place Direct Lease Reuse               *
 * ========================================================================== */

/*
 * Returns true when `hakios_fuxi_dpu_lease_direct(prevSlot, prevGen, ...)` can
 * safely renew `prevSlot` in-place under `fuxiPanelLock` without waiting >=25ms
 * or consuming a second DPU slot:
 *   - `enabled` (`gFuxiDpuSameFrameReuse != 0`)
 *   - `prev_slot` in 0..3 and `prev_gen != 0`
 *   - DPU flip path is active, not stopping, panel 120Hz active, regs & buf mapped
 *   - `prev_slot` is currently GPU-leased with exact matching `prev_gen`
 *   - `prev_gen` has NOT been queued into `IOMobileFramebuffer::present()` (`swap_queued_gen != prev_gen`)
 *   - `prev_slot` is NOT referenced by any of the 9 DPU/CPU busy states
 *     (VIG0 Scan/Front/Hold/Pending, DMA0 Scan/Front/Hold/Pending, CpuWriteMask).
 *
 * Race-freedom verified against `hakios.gpu.cpp`: `gGPUDirectSlotFence[4]` &
 * `gGPUDirectSlotPendingGen[4]` are written strictly synchronously on the Adreno
 * FIFO ringbuffer (never in an IRQ), so reusing `prev_slot` for a subsequent pass
 * of the same Metal frame preserves strict FIFO fence ordering (`fence2 > fence1`).
 */
static inline bool HAKIOS_R929_NOFP
hakios_r929_dpu_can_same_frame_reuse(
    bool enabled,
    int prev_slot, uint32_t prev_gen,
    uint32_t flip_mode, bool stopping, bool panel_120, bool regs_mapped, bool buf_mapped,
    uint32_t gpu_lease_mask, uint32_t slot_lease_gen, uint32_t swap_queued_gen,
    uint32_t vig_scan, uint32_t vig_front, uint32_t vig_hold, uint32_t vig_pending,
    uint32_t dma_scan, uint32_t dma_front, uint32_t dma_hold, uint32_t dma_pending,
    uint32_t cpu_write_mask)
{
	if (!enabled || prev_slot < 0 || prev_slot >= (int)HAKIOS_R929_DPU_NUM_SLOTS || prev_gen == 0u) {
		return false;
	}
	if (flip_mode == 0u || stopping || !panel_120 || !regs_mapped || !buf_mapped) {
		return false;
	}
	const uint32_t ps = (uint32_t)prev_slot;
	if ((gpu_lease_mask & (1u << ps)) == 0u || slot_lease_gen != prev_gen) {
		return false;
	}
	if (swap_queued_gen == prev_gen) {
		return false;
	}
	if (ps == vig_scan || ps == vig_front || ps == vig_hold || ps == vig_pending ||
	    ps == dma_scan || ps == dma_front || ps == dma_hold || ps == dma_pending ||
	    (cpu_write_mask & (1u << ps)) != 0u) {
		return false;
	}
	return true;
}

/* ========================================================================== *
 * K2a: 4-Slot Independent HKDP FG Metadata Table & Reuse/ReadLock Guards     *
 * ========================================================================== */

typedef struct {
	uint32_t sid; /* surfaces[1] IOSurface ID (0 = invalid/empty) */
	uint32_t gen; /* consumed HKDP lease generation (0 = invalid/empty) */
} hakios_r929_dpu_slot_meta_t;

typedef struct {
	hakios_r929_dpu_slot_meta_t slots[HAKIOS_R929_DPU_NUM_SLOTS];
} hakios_r929_dpu_slot_table_t;

static inline void HAKIOS_R929_NOFP
hakios_r929_dpu_slot_table_clear(hakios_r929_dpu_slot_table_t *tbl)
{
	if (tbl == NULL) {
		return;
	}
	for (uint32_t s = 0u; s < HAKIOS_R929_DPU_NUM_SLOTS; s++) {
		tbl->slots[s].sid = 0u;
		tbl->slots[s].gen = 0u;
	}
}

static inline void HAKIOS_R929_NOFP
hakios_r929_dpu_slot_table_invalidate(hakios_r929_dpu_slot_table_t *tbl, uint32_t slot)
{
	if (tbl == NULL || slot >= HAKIOS_R929_DPU_NUM_SLOTS) {
		return;
	}
	tbl->slots[slot].sid = 0u;
	tbl->slots[slot].gen = 0u;
}

static inline void HAKIOS_R929_NOFP
hakios_r929_dpu_slot_table_record(hakios_r929_dpu_slot_table_t *tbl,
    uint32_t slot, uint32_t sid, uint32_t gen)
{
	if (tbl == NULL || slot >= HAKIOS_R929_DPU_NUM_SLOTS) {
		return;
	}
	if (sid != 0u && gen != 0u) {
		tbl->slots[slot].sid = sid;
		tbl->slots[slot].gen = gen;
	} else {
		tbl->slots[slot].sid = 0u;
		tbl->slots[slot].gen = 0u;
	}
}

static inline bool HAKIOS_R929_NOFP
hakios_r929_dpu_slot_table_matches(const hakios_r929_dpu_slot_table_t *tbl,
    uint32_t slot, uint32_t sid, uint32_t gen)
{
	if (tbl == NULL || slot >= HAKIOS_R929_DPU_NUM_SLOTS || sid == 0u || gen == 0u) {
		return false;
	}
	return (tbl->slots[slot].sid == sid && tbl->slots[slot].gen == gen);
}

static inline uint32_t HAKIOS_R929_NOFP
hakios_r929_dpu_slot_table_preserve_mask(const hakios_r929_dpu_slot_table_t *tbl)
{
	if (tbl == NULL) {
		return 0u;
	}
	uint32_t mask = 0u;
	for (uint32_t s = 0u; s < HAKIOS_R929_DPU_NUM_SLOTS; s++) {
		if (tbl->slots[s].sid != 0u && tbl->slots[s].gen != 0u) {
			mask |= (1u << s);
		}
	}
	return mask;
}

/*
 * Non-blocking 2-pass free-slot selector with 4-bit preserve_mask:
 *   Pass 0: pick first free slot NOT in `preserve_mask` so ALL untouched ping-pong
 *           HKDP FG slots survive transient single-pipe / dual-pipe BG flips.
 *   Pass 1: fall back to any free slot (even in `preserve_mask`) -> zero starvation.
 */
static inline uint32_t HAKIOS_R929_NOFP
hakios_r929_dpu_pick_free_prefer_preserve_mask(uint32_t start_cursor, uint32_t total_slots,
    uint32_t busy_mask, uint32_t preserve_mask)
{
	if (total_slots == 0u || total_slots > HAKIOS_R929_DPU_NUM_SLOTS) {
		return HAKIOS_R929_DPU_SLOT_NONE;
	}
	for (uint32_t k = 0u; k < total_slots; k++) {
		const uint32_t s = (start_cursor + k) % total_slots;
		if ((busy_mask & (1u << s)) == 0u && (preserve_mask & (1u << s)) == 0u) {
			return s;
		}
	}
	for (uint32_t k = 0u; k < total_slots; k++) {
		const uint32_t s = (start_cursor + k) % total_slots;
		if ((busy_mask & (1u << s)) == 0u) {
			return s;
		}
	}
	return HAKIOS_R929_DPU_SLOT_NONE;
}

/*
 * Eligibility check for `fuxiDpuBeginDualFrameReuseFg()` (both entry and wait-loop):
 *   - When `slot4_enabled == false`: exact legacy r880/r925 single-slot condition.
 *   - When `slot4_enabled == true`: allows zero-copy in-place DMA0 reuse of `req_slot`
 *     whenever EITHER legacy live dual-pipe metadata matches OR `slot_tbl->slots[req_slot]`
 *     matches `(req_sid, req_gen)`, provided:
 *       1. Hardware DPU/dual resources are active and mapped;
 *       2. `req_slot` is NOT currently GPU-leased (`gpu_lease_mask`);
 *       3. On entry (`check_cpu_write_mask == true`), `req_slot` is NOT in `cpu_write_mask`
 *          (on wait-loop re-check after taking our own `cpu_write_mask` bit, `check_cpu_write_mask`
 *          is `false` so we do not block on our own lock bit);
 *       4. `req_slot` is NOT currently on VIG0 (`vig_scan/vig_front/vig_hold/vig_pending`).
 */
static inline bool HAKIOS_R929_NOFP
hakios_r929_dpu_can_reuse_fg_slot(
    bool slot4_enabled,
    uint32_t flip_mode, bool stopping, bool dual_ready, bool panel_120, bool hw_mapped,
    bool dual_on, uint32_t dual_fg_slot, uint32_t dual_fg_gen, uint32_t dual_fg_sid,
    uint32_t dma_front, uint32_t dma_pending,
    uint32_t vig_scan, uint32_t vig_front, uint32_t vig_hold, uint32_t vig_pending,
    uint32_t gpu_lease_mask, uint32_t cpu_write_mask, bool check_cpu_write_mask,
    const hakios_r929_dpu_slot_table_t *slot_tbl,
    uint32_t req_slot, uint32_t req_gen, uint32_t req_sid)
{
	if (req_slot >= HAKIOS_R929_DPU_NUM_SLOTS || req_gen == 0u || req_sid == 0u) {
		return false;
	}
	if (flip_mode == 0u || stopping || !dual_ready || !panel_120 || !hw_mapped) {
		return false;
	}
	if ((gpu_lease_mask & (1u << req_slot)) != 0u) {
		return false;
	}
	if (check_cpu_write_mask && (cpu_write_mask & (1u << req_slot)) != 0u) {
		return false;
	}
	const bool legacy_ok =
	    (dual_on || req_slot == dma_pending) &&
	    req_slot == dual_fg_slot && req_gen == dual_fg_gen && req_sid == dual_fg_sid &&
	    (req_slot == dma_front || req_slot == dma_pending);
	if (legacy_ok) {
		return true;
	}
	if (!slot4_enabled) {
		return false;
	}
	if (req_slot == vig_scan || req_slot == vig_front ||
	    req_slot == vig_hold || req_slot == vig_pending) {
		return false;
	}
	return hakios_r929_dpu_slot_table_matches(slot_tbl, req_slot, req_sid, req_gen);
}

/*
 * Eligibility check for `fuxiDpuAcquireDualFgReadLock()` with 4-slot table upgrade:
 *   - When `slot4_enabled == false`: strictly falls back to r925 single `last_fg` match.
 *   - When `slot4_enabled == true`: also accepts any untouched `slot_tbl->slots[req_slot]`
 *     matching `(req_sid, req_gen)` when `((gpu_lease_mask | cpu_write_mask) & (1u << req_slot)) == 0`.
 */
static inline bool HAKIOS_R929_NOFP
hakios_r929_dpu_can_acquire_fg_read_lock_slot4(
    bool slot4_enabled,
    uint32_t flip_mode, bool stopping, bool dual_ready, bool panel_120, bool buf_mapped,
    bool dual_on, uint32_t dual_fg_slot, uint32_t dual_fg_gen, uint32_t dual_fg_sid,
    uint32_t dma_front, uint32_t dma_pending, uint32_t write_or_lease_mask,
    uint32_t last_fg_slot, uint32_t last_fg_gen, uint32_t last_fg_sid,
    const hakios_r929_dpu_slot_table_t *slot_tbl,
    uint32_t req_slot, uint32_t req_gen, uint32_t req_sid)
{
	if (req_slot >= HAKIOS_R929_DPU_NUM_SLOTS || req_gen == 0u || req_sid == 0u) {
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
	if (req_slot == last_fg_slot && req_gen == last_fg_gen && req_sid == last_fg_sid) {
		return true;
	}
	if (!slot4_enabled) {
		return false;
	}
	return hakios_r929_dpu_slot_table_matches(slot_tbl, req_slot, req_sid, req_gen);
}

/* ========================================================================== *
 * K2b: 2-Slot Ping-Pong Cached FG Metadata Tracker (fNativeLayer1 + Alt)     *
 * ========================================================================== */

typedef struct {
	uint32_t sid;
	uint32_t gen;
	uint64_t last_use;
	bool valid;
} hakios_r929_fg_cache_slot_t;

typedef struct {
	hakios_r929_fg_cache_slot_t slots[HAKIOS_R929_FG_CACHE_SLOTS];
	uint64_t lru_clock;
} hakios_r929_fg_cache_t;

static inline void HAKIOS_R929_NOFP
hakios_r929_fg_cache_clear_all(hakios_r929_fg_cache_t *c)
{
	if (c == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R929_FG_CACHE_SLOTS; i++) {
		c->slots[i].sid = 0u;
		c->slots[i].gen = 0u;
		c->slots[i].last_use = 0ULL;
		c->slots[i].valid = false;
	}
}

static inline void HAKIOS_R929_NOFP
hakios_r929_fg_cache_invalidate_sid(hakios_r929_fg_cache_t *c, uint32_t sid)
{
	if (c == NULL || sid == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R929_FG_CACHE_SLOTS; i++) {
		if (c->slots[i].valid && c->slots[i].sid == sid) {
			c->slots[i].sid = 0u;
			c->slots[i].gen = 0u;
			c->slots[i].last_use = 0ULL;
			c->slots[i].valid = false;
		}
	}
}

/*
 * Invalidate ONLY cached slot matching `sid` when its cached `gen != new_gen`.
 * NEVER touches another `sid`'s cached slot (protects Douyin 2-surface ping-pong).
 */
static inline void HAKIOS_R929_NOFP
hakios_r929_fg_cache_invalidate_sid_diff_gen(hakios_r929_fg_cache_t *c, uint32_t sid, uint32_t new_gen)
{
	if (c == NULL || sid == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R929_FG_CACHE_SLOTS; i++) {
		if (c->slots[i].valid && c->slots[i].sid == sid && c->slots[i].gen != new_gen) {
			c->slots[i].sid = 0u;
			c->slots[i].gen = 0u;
			c->slots[i].last_use = 0ULL;
			c->slots[i].valid = false;
		}
	}
}

static inline int HAKIOS_R929_NOFP
hakios_r929_fg_cache_find_exact(const hakios_r929_fg_cache_t *c,
    uint32_t sid, uint32_t gen, bool has_slot1)
{
	if (c == NULL || sid == 0u || gen == 0u) {
		return -1;
	}
	const uint32_t limit = has_slot1 ? HAKIOS_R929_FG_CACHE_SLOTS : 1u;
	for (uint32_t i = 0u; i < limit; i++) {
		if (c->slots[i].valid && c->slots[i].sid == sid && c->slots[i].gen == gen) {
			return (int)i;
		}
	}
	return -1;
}

static inline int HAKIOS_R929_NOFP
hakios_r929_fg_cache_find_sid(const hakios_r929_fg_cache_t *c,
    uint32_t sid, bool has_slot1)
{
	if (c == NULL || sid == 0u) {
		return -1;
	}
	const uint32_t limit = has_slot1 ? HAKIOS_R929_FG_CACHE_SLOTS : 1u;
	int best = -1;
	uint64_t best_use = 0ULL;
	for (uint32_t i = 0u; i < limit; i++) {
		if (c->slots[i].valid && c->slots[i].sid == sid) {
			if (best < 0 || c->slots[i].last_use >= best_use) {
				best = (int)i;
				best_use = c->slots[i].last_use;
			}
		}
	}
	return best;
}

static inline uint32_t HAKIOS_R929_NOFP
hakios_r929_fg_cache_pick_write_slot(const hakios_r929_fg_cache_t *c,
    uint32_t sid, bool has_slot1)
{
	if (c == NULL || !has_slot1) {
		return 0u;
	}
	/* 1. Reuse existing slot for the same sid in-place */
	if (sid != 0u) {
		for (uint32_t i = 0u; i < HAKIOS_R929_FG_CACHE_SLOTS; i++) {
			if (c->slots[i].valid && c->slots[i].sid == sid) {
				return i;
			}
		}
	}
	/* 2. Prefer an empty slot */
	for (uint32_t i = 0u; i < HAKIOS_R929_FG_CACHE_SLOTS; i++) {
		if (!c->slots[i].valid) {
			return i;
		}
	}
	/* 3. Evict least-recently-used slot */
	return (c->slots[0].last_use <= c->slots[1].last_use) ? 0u : 1u;
}

static inline void HAKIOS_R929_NOFP
hakios_r929_fg_cache_store(hakios_r929_fg_cache_t *c, uint32_t idx, uint32_t sid, uint32_t gen)
{
	if (c == NULL || idx >= HAKIOS_R929_FG_CACHE_SLOTS) {
		return;
	}
	if (sid != 0u && gen != 0u) {
		c->lru_clock++;
		c->slots[idx].sid = sid;
		c->slots[idx].gen = gen;
		c->slots[idx].last_use = c->lru_clock;
		c->slots[idx].valid = true;
	} else {
		c->slots[idx].sid = 0u;
		c->slots[idx].gen = 0u;
		c->slots[idx].last_use = 0ULL;
		c->slots[idx].valid = false;
	}
}

static inline void HAKIOS_R929_NOFP
hakios_r929_fg_cache_touch(hakios_r929_fg_cache_t *c, uint32_t idx)
{
	if (c == NULL || idx >= HAKIOS_R929_FG_CACHE_SLOTS || !c->slots[idx].valid) {
		return;
	}
	c->lru_clock++;
	c->slots[idx].last_use = c->lru_clock;
}

/* ========================================================================== *
 * K3: Generic Background Extension [launch-wf] Isolation                     *
 * ========================================================================== */

static inline bool HAKIOS_R929_NOFP
hakios_r929_streq(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
		const char ca = a[i];
		const char cb = b[i];
		if (ca != cb) {
			return false;
		}
		if (ca == '\0') {
			return true;
		}
	}
	return false;
}

static inline bool HAKIOS_R929_NOFP
hakios_r929_strprefix(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	for (size_t i = 0u; i < 64u; i++) {
		const char cp = prefix[i];
		if (cp == '\0') {
			return true;
		}
		if (s[i] != cp) {
			return false;
		}
	}
	return false;
}

static inline bool HAKIOS_R929_NOFP
hakios_r929_strcontains(const char *haystack, const char *needle)
{
	if (haystack == NULL || needle == NULL || needle[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < 64u && haystack[i] != '\0'; i++) {
		size_t j = 0u;
		for (; j < 64u && needle[j] != '\0' && (i + j) < 64u; j++) {
			if (haystack[i + j] != needle[j]) {
				break;
			}
		}
		if (needle[j] == '\0') {
			return true;
		}
	}
	return false;
}

/*
 * Returns true if `comm` is a background wallpaper, widget, notification, or
 * Safari.History extension that must NOT hijack `[launch-wf]` or K40B preemption:
 *   - Inherits all 7 r925 rules (`AegirPoster`, `GradientPosterE`, `PhotosPosterPro`,
 *     `PosterBoard`, `MediaRemoteUI`, `ClockAngel`, `widget_kit_exte`);
 *   - Substring matches: `"Poster"`, `"Exten"`, `"exten"`, `"notificationext"`;
 *   - Exact prefix `"com.apple.Safari"` (16B BSD `p_comm` for `Safari.History`);
 *   - Explicitly NEVER matches `"MobileSafari"`, `"com.apple.WebKit"`, `"Chrome"`,
 *     `"CoolMarket"`, `"Aweme"`, `"QQMusic"`, `"Compass"`, or `"SpringBoard"`.
 */
static inline bool HAKIOS_R929_NOFP
hakios_r929_k40_is_blocked_ext(const char *comm)
{
	if (comm == NULL || comm[0] == '\0') {
		return false;
	}
	return hakios_r929_streq(comm, "AegirPoster") ||
	       hakios_r929_strprefix(comm, "GradientPosterE") ||
	       hakios_r929_strprefix(comm, "PhotosPosterPro") ||
	       hakios_r929_streq(comm, "PosterBoard") ||
	       hakios_r929_streq(comm, "MediaRemoteUI") ||
	       hakios_r929_streq(comm, "ClockAngel") ||
	       hakios_r929_strprefix(comm, "widget_kit_exte") ||
	       hakios_r929_strcontains(comm, "Poster") ||
	       hakios_r929_strcontains(comm, "Exten") ||
	       hakios_r929_strcontains(comm, "exten") ||
	       hakios_r929_strcontains(comm, "notificationext") ||
	       hakios_r929_strprefix(comm, "com.apple.Safari");
}

static inline bool HAKIOS_R929_NOFP
hakios_r929_k40_should_block_ext_wf(bool enabled, const char *comm)
{
	return enabled && hakios_r929_k40_is_blocked_ext(comm);
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R929_ISLAND_DOUYIN_DPU_H */
