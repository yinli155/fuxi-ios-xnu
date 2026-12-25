#ifndef HAKIOS_R930_DPU_DUAL_REC_H
#define HAKIOS_R930_DPU_DUAL_REC_H

/*
 * R930-K46A (Zero 45px Right Black-Bar + Zero diag_f156 1-Frame Black BG)
 * + R930-K46B (recActive Hardware Dual-Pipe 60Hz Cached-Only Screen Recording)
 * + R930-K46C Audio Tail-Grace Helper:
 *
 * Pure-Integer C11 (0-FP/SIMD, bounded stack <= 256 B) single-source-of-truth logic
 * shared by:
 *   - iokit/Kernel/MiniIOMobileFramebuffer.cpp (K46A + K46B)
 *   - bsd/dev/hakios.fuxi_audio.c (K46C 2000ms audio tail-grace)
 *   - Host O2+ASan/UBSan test suite (`test_r930_dpu_blackbar_rec.c`)
 *
 * Boot-arg Kill-Switches (0 B default boot-args, all default ON = 1):
 *   - `fuxi_k46_noscale_guard=0`: disables K46A prescaled-sid rescue & HKDP 1:1 guard.
 *   - `fuxi_dpu_rec_dual=0`: reverts recActive dual-pipe to r929 (!recActive).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R930_DPU_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R930_DPU_NOFP
#endif

#define HAKIOS_R930_PRESCALED_SID_CAP     16u
#define HAKIOS_R930_SENTINEL_X            1100u
#define HAKIOS_R930_SENTINEL_Y            2420u
#define HAKIOS_R930_REC_DUAL_MIN_US       16000ULL
#define HAKIOS_R930_AUDIO_TAIL_GRACE_MS   2000ULL

/* ========================================================================== *
 * K46A: 16-Slot Lock-Free Prescaled Display-SID Registry & Sentinel Rescue   *
 * ========================================================================== */

typedef struct {
	uint32_t sids[HAKIOS_R930_PRESCALED_SID_CAP];
	uint32_t next_idx;
} hakios_r930_sid16_t;

static inline void HAKIOS_R930_DPU_NOFP
hakios_r930_sid16_clear(hakios_r930_sid16_t *tbl)
{
	if (tbl == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_PRESCALED_SID_CAP; i++) {
		__atomic_store_n(&tbl->sids[i], 0u, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&tbl->next_idx, 0u, __ATOMIC_RELEASE);
}

static inline void HAKIOS_R930_DPU_NOFP
hakios_r930_sid16_note(hakios_r930_sid16_t *tbl, uint32_t sid)
{
	if (tbl == NULL || sid == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_PRESCALED_SID_CAP; i++) {
		if (__atomic_load_n(&tbl->sids[i], __ATOMIC_RELAXED) == sid) {
			return;
		}
	}
	const uint32_t idx =
	    __atomic_fetch_add(&tbl->next_idx, 1u, __ATOMIC_RELAXED) &
	    (HAKIOS_R930_PRESCALED_SID_CAP - 1u);
	__atomic_store_n(&tbl->sids[idx], sid, __ATOMIC_RELEASE);
}

static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_sid16_contains(const hakios_r930_sid16_t *tbl, uint32_t sid)
{
	if (tbl == NULL || sid == 0u) {
		return false;
	}
	for (uint32_t i = 0u; i < HAKIOS_R930_PRESCALED_SID_CAP; i++) {
		if (__atomic_load_n(&tbl->sids[i], __ATOMIC_ACQUIRE) == sid) {
			return true;
		}
	}
	return false;
}

/*
 * Filter for `fuxiFbNoteDisplaySid`: accept ONLY single-plane 4-byte BGRA
 * surfaces matching full display geometry (`fWidth x fHeight`, e.g. 1125x2436)
 * so Douyin NV12/P010 video layers never evict real display surfaces from the
 * 8-slot `gFuxiDisplaySids` ring.
 */
static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_is_display_sid_eligible(bool guard_enabled, bool is_native_bgra,
    uint32_t surf_w, uint32_t surf_h, uint32_t disp_w, uint32_t disp_h)
{
	if (!guard_enabled) {
		return true;
	}
	return is_native_bgra && surf_w != 0u && surf_h != 0u &&
	       surf_w == disp_w && surf_h == disp_h;
}

/*
 * Check geometry + bounds for reading the outer right/bottom dead-zone sentinel
 * pixel at `(x=1100, y=2420)` inside a `1125x2436` BGRA IOSurface rendered for
 * a `1080x2400` panel.
 */
static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_prescale_sentinel_bounds_ok(uint32_t panel_w, uint32_t panel_h,
    uint32_t disp_w, uint32_t disp_h,
    uint32_t surf_w, uint32_t surf_h,
    uint32_t bytes_per_row, uint64_t alloc_size)
{
	if (panel_w != 1080u || panel_h != 2400u) {
		return false;
	}
	if (disp_w <= HAKIOS_R930_SENTINEL_X || disp_h <= HAKIOS_R930_SENTINEL_Y) {
		return false;
	}
	if (surf_w != disp_w || surf_h != disp_h) {
		return false;
	}
	if (bytes_per_row < (HAKIOS_R930_SENTINEL_X + 1u) * 4u) {
		return false;
	}
	const uint64_t need_bytes =
	    (uint64_t)(HAKIOS_R930_SENTINEL_Y + 1u) * (uint64_t)bytes_per_row;
	return need_bytes <= alloc_size;
}

/*
 * Rescue predicate when transient concurrency causes `readSurfaceMagicTag()` to
 * observe `tag_ref == 0`: if `sid` is in `gFuxiPrescaledSids[16]` AND the outer
 * right/bottom dead-zone sentinel `(1100, 2420)` is `0x00000000`, force 1:1
 * `1080x2400` prescaled handling (preventing 1125->1080 double-scale 45px bar).
 */
static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_prescale_should_rescue(bool guard_enabled,
    const hakios_r930_sid16_t *tbl, uint32_t sid,
    bool bounds_ok, uint32_t sentinel_px)
{
	if (!guard_enabled || !bounds_ok || sentinel_px != 0u) {
		return false;
	}
	return hakios_r930_sid16_contains(tbl, sid);
}

/*
 * Sealing Point 1 decision for `tryComposeDualPipeDpu()` non-direct (`!fgDirect`)
 * foreground upload:
 *   0 = normal `drawLayer` (only for genuinely un-prescaled `fgKind == 0` surfaces)
 *   1 = 1:1 `copyFrameParallel` from `s1->pixels()` (`HK10` or rescued prescaled `sid` or fallback `HKDP`)
 *   2 = 1:1 `copyFrameParallel` from Cached `gFuxiFgCache` (`HKDP` with cached 1080x2400 buffer)
 *
 * Critically, when `guard_enabled && fg_exact_full && fg_kind >= 2 && fg_kind <= 4`,
 * NEVER returns 0 (`drawLayer` double-scale): returns 2 if Cached FG exists, else 1.
 */
static inline uint32_t HAKIOS_R930_DPU_NOFP
hakios_r930_dual_nondirect_fg_mode(bool guard_enabled, bool fg_exact_full,
    uint8_t fg_kind, bool tag_hk10_ok, bool sentinel_rescue_ok, bool has_cached_fg)
{
	if (!fg_exact_full) {
		return 0u;
	}
	if (fg_kind == 1u || tag_hk10_ok) {
		return 1u;
	}
	if (guard_enabled) {
		if (fg_kind >= 2u && fg_kind <= 4u) {
			return has_cached_fg ? 2u : 1u;
		}
		if (fg_kind == 0u && sentinel_rescue_ok) {
			return 1u;
		}
	}
	return 0u;
}

/* ========================================================================== *
 * K46B: recActive Hardware Dual-Pipe 60Hz Cached-Only Recording Gate         *
 * ========================================================================== */

static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_rec_dual_allow_hw_pipe(bool dpu_flip, bool dual_active,
    bool rec_active, bool rec_dual_enabled,
    bool rec_base_null, bool scroll_trace_off)
{
	if (!dpu_flip || !dual_active || !rec_base_null || !scroll_trace_off) {
		return false;
	}
	return !rec_active || rec_dual_enabled;
}

/*
 * 60Hz screen-recording throttle gate (>= 16000 us between emitted frames).
 * Non-emit ticks return `false` in O(1) with ZERO CPU composition & ZERO WC reads.
 */
static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_rec_dual_should_emit(bool rec_dual_enabled, bool rec_active,
    bool pending_flip_ready, uint64_t now_us, uint64_t last_pub_us)
{
	if (!rec_dual_enabled || !rec_active || pending_flip_ready) {
		return false;
	}
	if (last_pub_us == 0ULL) {
		return true;
	}
	if (now_us < last_pub_us) {
		return false;
	}
	return (now_us - last_pub_us) >= HAKIOS_R930_REC_DUAL_MIN_US;
}

/* ========================================================================== *
 * K46C: Lock-Free Audio Active + 2000ms Tail-Grace Predicate                 *
 * ========================================================================== */

static inline bool HAKIOS_R930_DPU_NOFP
hakios_r930_audio_tail_active(bool stream_active, bool voice_active,
    uint64_t now_ms, uint64_t last_active_ms)
{
	if (stream_active || voice_active) {
		return true;
	}
	if (last_active_ms == 0ULL) {
		return false;
	}
	if (now_ms <= last_active_ms) {
		return true;
	}
	return (now_ms - last_active_ms) < HAKIOS_R930_AUDIO_TAIL_GRACE_MS;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R930_DPU_DUAL_REC_H */
