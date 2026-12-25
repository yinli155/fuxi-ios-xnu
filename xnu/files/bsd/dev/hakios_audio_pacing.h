/*
 * hakios_audio_pacing.h (r790) - Pure-integer (0 FP/SIMD) lossless 1:1 PCM buffer with
 * automatic post-idle re-prebuffering (fixes the r788/r789 32-frame starved-ring bug!),
 * natural 120 Hz 2nd-order Butterworth HPF, gentle transparent envelope limiter, and
 * precise mid-stream glitch diagnostic probe for SM8550 fuxi-audio.
 *
 * Root cause fixed in r790:
 *   When fa.stream_active stayed true across a 0.3..3.9 s silence gap (between videos or
 *   UI sounds), the ring drained to 0, then the next 512-frame CoreAudio write bypassed
 *   fa_pacing_should_start() and was consumed immediately (512 - 480 = 32 frames left!),
 *   trapping playback on a 0.66 ms knife-edge (r789 log: ring=[32..11776], holds=2254,
 *   adsp_dry=4, underruns=4 -> intermittent clicks/pops).
 *   Now any ring exhaustion sets rebuffer_needed=true: incoming audio accumulates a full
 *   80 ms (3840-frame) cushion (or 45 ms timeout for short UI clicks) while feeding clean
 *   silence to ADSP, then opens smoothly with an 8 ms linear fade-in.
 */
#ifndef _HAKIOS_AUDIO_PACING_H_
#define _HAKIOS_AUDIO_PACING_H_

#include <stdbool.h>
#include <stdint.h>

#ifndef FA_CHANNELS
#define FA_CHANNELS                     2u
#endif
#ifndef FA_PERIOD_FRAMES
#define FA_PERIOD_FRAMES                480u
#endif
#ifndef FA_IN_FLIGHT
#define FA_IN_FLIGHT                    6u      /* 60 ms ADSP in-flight pipeline */
#endif
#ifndef FA_RING_FRAMES
#define FA_RING_FRAMES                  32768u  /* 682 ms power-of-two ring (128 KiB) */
#endif
#ifndef FA_RING_MASK
#define FA_RING_MASK                    (FA_RING_FRAMES - 1u)
#endif

/* Pre-buffering and micro-ppm PLL anti-drift watermarks (48 kHz frames) */
#define FA_PREBUFFER_FRAMES             4800u   /* 100 ms solid reservoir before opening playback */
#define FA_PLL_CENTER_FRAMES            4800u   /* 100 ms PLL target center (hysteresis exit) */
#define FA_PLL_LO_ENTER                 3600u   /* 75 ms -> gentle +0.208% (479->480, +100 fps > 85 fps drift) */
#define FA_PLL_LO2_ENTER                2400u   /* 50 ms -> +0.417% (478->480, +200 fps rescue) */
#define FA_PLL_HI_ENTER                 6240u   /* 130 ms -> gentle -0.208% (481->480, -100 fps drain) */
#define FA_PLL_HI2_ENTER                9600u   /* 200 ms -> -0.417% (482->480, -200 fps drain) */
#define FA_PREBUFFER_TIMEOUT_MS         45u     /* max wait for short notification clicks */
#define FA_HOLD_WRITER_ACTIVE_MS        250u    /* hold partial remainders through <=250 ms stalls */
#define FA_UNDERRUN_ACCOUNT_MS          500u    /* count empty period within 500 ms of active audio */
#define FA_HOLD_MIN_INFLIGHT            2u      /* keep >=20 ms queued in ADSP before allowing a brief hold */
#define FA_HOLD_MAX_CONSEC              3u      /* after 3 consecutive holds, cleanly fade-out & rebuffer */
#define FA_RING_TARGET_LAT              4800u   /* 100 ms target after extreme overflow trim */
#define FA_RING_HIGH_WATER              24576u  /* 512 ms hard latency cap */
#define FA_FADE_IN_FRAMES_SAFE          384u    /* 8 ms linear fade-in */
#define FA_FADE_OUT_FRAMES_SAFE         144u    /* 3 ms linear fade-out */

/*
 * Q30 2nd-order Butterworth HPF coefficients (fs=48000 Hz, fc=120 Hz, Q=0.70710678):
 * Natural full-bodied sound (removes DC and sub-60 Hz rumble without thinning music/voice):
 *   b0 =  0.98895432 ->  1061881538  (exact zero DC: b0 + b1 + b2 == 0)
 *   b1 = -1.97790864 -> -2123763076
 *   b2 =  0.98895432 ->  1061881538
 *  -a1 =  1.97778663 ->  2123632067
 *  -a2 = -0.97803064 -> -1050152262
 */
#define FA_BQ_SHIFT                     30
#define FA_BQ_B0_Q30                    1061881538LL
#define FA_BQ_B1_Q30                    (-2123763076LL)
#define FA_BQ_B2_Q30                    1061881538LL
#define FA_BQ_NEG_A1_Q30                2123632067LL
#define FA_BQ_NEG_A2_Q30                (-1050152262LL)

/* Transparent smooth stereo-linked Q15 envelope limiter (only engages near full scale) */
#define FA_LIM_UNITY_Q15                32768
#define FA_LIM_THRESH                   24000   /* 73% FS: bit-transparent for normal audio */
#define FA_LIM_HARD_CEIL                30000   /* prevents hard digital wrap/clipping */

enum fa_pull_result {
	FA_PULL_HOLD = 0,
	FA_PULL_OK_FULL = 1,
	FA_PULL_UNDERRUN = 2,
};

#define FA_XRAY_EV_MAX                  8u
#define FA_XRAY_JUMP_THRESH             3500    /* |x[i]-x[i-1]| > 3500 (~10.7% FS step) */

struct fa_xray_event {
	uint64_t ms;
	uint32_t pos;      /* frame offset or ring_used */
	uint32_t extra;    /* write count / gap_ms / in_flight / zrun len */
	int16_t prev_l;
	int16_t cur_l;
	int16_t prev_r;
	int16_t cur_r;
	uint8_t kind;      /* 1=IN_BDR 2=IN_INTRA 3=IN_ZRUN 4=OUT_BDR 5=OUT_INTRA 6=OUT_ZRUN */
};

struct fa_pacing_state {
	uint64_t ring_rd;
	uint64_t ring_wr;
	uint64_t first_buffered_ms;
	uint64_t last_write_ms;
	bool media_need_fade_in;
	bool media_had_sound;
	bool rebuffer_needed;
	int16_t media_last_l;
	int16_t media_last_r;
	/* r792 Micro-ppm hysteretic PLL state (0=1:1 lossless, -1/-2=479/478->480, +1/+2=481/482->480) */
	int8_t pll_mode;
	int16_t pll_prev_l;
	int16_t pll_prev_r;
	bool pll_prev_valid;
	uint32_t consec_holds;

	/* Q30 2nd-order Butterworth 120 Hz HPF state (stereo, internal Q14 fractional precision) */
	int64_t bq_z1_l;
	int64_t bq_z2_l;
	int64_t bq_z1_r;
	int64_t bq_z2_r;

	/* Q15 smooth stereo-linked envelope limiter gain (32768 = 1.0) */
	int32_t lim_gain_q15;
	uint64_t lim_active_frames;

	/* Input waveform diagnostic probe (before ring) */
	int16_t probe_prev_in_l;
	int16_t probe_prev_in_r;
	bool probe_in_active;
	bool probe_in_zero;
	uint32_t probe_zrun_cur;
	uint64_t in_bdr_jumps;
	uint64_t in_intra_jumps;
	uint64_t in_zruns;
	uint64_t in_mid_zruns;
	uint64_t in_clips;
	uint32_t in_max_gap_ms;
	uint32_t in_wr_min_frames;
	uint32_t in_wr_max_frames;
	uint32_t in_gap_gt15;
	uint32_t in_gap_gt25;

	/* Output waveform diagnostic probe (after ring/HPF/limiter, right before ADSP DMA) */
	int16_t probe_prev_out_l;
	int16_t probe_prev_out_r;
	bool probe_out_active;
	bool probe_out_zero;
	uint32_t probe_out_zrun_cur;
	uint64_t out_bdr_jumps;
	uint64_t out_intra_jumps;
	uint64_t out_mid_zruns;

	/* First 8 input / output glitch event snapshots for exact root-cause forensics */
	struct fa_xray_event in_ev[FA_XRAY_EV_MAX];
	uint32_t in_ev_n;
	struct fa_xray_event out_ev[FA_XRAY_EV_MAX];
	uint32_t out_ev_n;

	/* Output / pacing telemetry */
	uint64_t underruns;
	uint64_t partial_holds;
	uint64_t rebuffer_events;
	uint64_t drift_slow_periods;
	uint64_t drift_fast_periods;
	uint64_t hw_trims;
	uint64_t adsp_dry_events;
	uint64_t last_submit_ms;
	uint32_t adsp_max_gap_ms;
	uint32_t ring_min_frames;
	uint32_t ring_max_frames;
	bool ring_minmax_valid;
};

static inline void
fa_pacing_reset_stream(struct fa_pacing_state *st)
{
	st->media_need_fade_in = true;
	st->media_had_sound = false;
	st->rebuffer_needed = false;
	st->media_last_l = 0;
	st->media_last_r = 0;
	st->pll_mode = 0;
	st->pll_prev_l = 0;
	st->pll_prev_r = 0;
	st->pll_prev_valid = false;
	st->consec_holds = 0u;
	st->bq_z1_l = 0;
	st->bq_z2_l = 0;
	st->bq_z1_r = 0;
	st->bq_z2_r = 0;
	st->lim_gain_q15 = FA_LIM_UNITY_Q15;
	st->last_submit_ms = 0u;
	st->probe_out_active = false;
	st->probe_out_zero = false;
	st->probe_out_zrun_cur = 0u;
	st->probe_prev_out_l = 0;
	st->probe_prev_out_r = 0;
}

static inline bool
fa_pacing_should_start(const struct fa_pacing_state *st, uint64_t now_ms_val)
{
	uint64_t buffered = st->ring_wr - st->ring_rd;

	if (buffered == 0u) {
		return false;
	}
	if (buffered >= FA_PREBUFFER_FRAMES) {
		return true;
	}
	bool writer_paused = (st->last_write_ms != 0u && now_ms_val >= st->last_write_ms &&
	    (now_ms_val - st->last_write_ms) >= 25u);
	uint64_t limit_ms = writer_paused ? FA_PREBUFFER_TIMEOUT_MS : 120u;
	if (st->first_buffered_ms != 0u && now_ms_val >= st->first_buffered_ms &&
	    (now_ms_val - st->first_buffered_ms) >= limit_ms) {
		return true;
	}
	return false;
}

static inline int16_t
fa_clamp_ceil_s16(int32_t v)
{
	if (v > FA_LIM_HARD_CEIL) {
		return (int16_t)FA_LIM_HARD_CEIL;
	}
	if (v < -FA_LIM_HARD_CEIL) {
		return (int16_t)(-FA_LIM_HARD_CEIL);
	}
	return (int16_t)v;
}

static inline void
fa_pacing_hpf_limit_inplace(struct fa_pacing_state *st, int16_t *buf, uint32_t frames)
{
	int64_t z1l = st->bq_z1_l;
	int64_t z2l = st->bq_z2_l;
	int64_t z1r = st->bq_z1_r;
	int64_t z2r = st->bq_z2_r;
	int32_t gain = st->lim_gain_q15;

	if (gain <= 0 || gain > FA_LIM_UNITY_Q15) {
		gain = FA_LIM_UNITY_Q15;
	}

	for (uint32_t i = 0u; i < frames; i++) {
		int64_t xl = (int64_t)buf[2u * i] * 16384LL;
		int64_t xr = (int64_t)buf[2u * i + 1u] * 16384LL;

		int64_t yl_q14 = (FA_BQ_B0_Q30 * xl + z1l) >> FA_BQ_SHIFT;
		z1l = FA_BQ_B1_Q30 * xl + FA_BQ_NEG_A1_Q30 * yl_q14 + z2l;
		z2l = FA_BQ_B2_Q30 * xl + FA_BQ_NEG_A2_Q30 * yl_q14;

		int64_t yr_q14 = (FA_BQ_B0_Q30 * xr + z1r) >> FA_BQ_SHIFT;
		z1r = FA_BQ_B1_Q30 * xr + FA_BQ_NEG_A1_Q30 * yr_q14 + z2r;
		z2r = FA_BQ_B2_Q30 * xr + FA_BQ_NEG_A2_Q30 * yr_q14;

		int64_t yl = yl_q14 >> 14;
		int64_t yr = yr_q14 >> 14;

		if (yl > 32767) yl = 32767;
		else if (yl < -32768) yl = -32768;
		if (yr > 32767) yr = 32767;
		else if (yr < -32768) yr = -32768;

		int32_t al = (int32_t)(yl < 0 ? -yl : yl);
		int32_t ar = (int32_t)(yr < 0 ? -yr : yr);
		int32_t pk = (al > ar) ? al : ar;
		int32_t target_g = FA_LIM_UNITY_Q15;

		if (pk > FA_LIM_THRESH) {
			target_g = (int32_t)(((int64_t)FA_LIM_THRESH * (int64_t)FA_LIM_UNITY_Q15) / (int64_t)pk);
			if (target_g < 8192) {
				target_g = 8192;
			}
		}

		if (target_g < gain) {
			int32_t step = (gain - target_g) >> 4;
			if (step < 1) step = 1;
			gain -= step;
			if (gain < target_g) gain = target_g;
			st->lim_active_frames++;
		} else if (target_g > gain) {
			int32_t step = (target_g - gain) >> 11;
			if (step < 1) step = 1;
			gain += step;
			if (gain > target_g) gain = target_g;
		}

		int32_t out_l = (int32_t)((yl * (int64_t)gain) >> 15);
		int32_t out_r = (int32_t)((yr * (int64_t)gain) >> 15);
		buf[2u * i] = fa_clamp_ceil_s16(out_l);
		buf[2u * i + 1u] = fa_clamp_ceil_s16(out_r);
	}

	st->bq_z1_l = z1l;
	st->bq_z2_l = z2l;
	st->bq_z1_r = z1r;
	st->bq_z2_r = z2r;
	st->lim_gain_q15 = gain;
}

static inline void
fa_xray_record(struct fa_xray_event *arr, uint32_t *cnt, uint8_t kind, uint64_t ms,
    uint32_t pos, uint32_t extra, int16_t pl, int16_t cl, int16_t pr, int16_t cr)
{
	if (*cnt >= FA_XRAY_EV_MAX) {
		return;
	}
	struct fa_xray_event *e = &arr[*cnt];
	e->ms = ms;
	e->pos = pos;
	e->extra = extra;
	e->prev_l = pl;
	e->cur_l = cl;
	e->prev_r = pr;
	e->cur_r = cr;
	e->kind = kind;
	(*cnt)++;
}

static inline void
fa_pacing_probe_input_locked(struct fa_pacing_state *st, const int16_t *frames, uint32_t count, uint64_t now_ms_val)
{
	if (count == 0u) {
		return;
	}
	if (st->in_wr_min_frames == 0u || count < st->in_wr_min_frames) {
		st->in_wr_min_frames = count;
	}
	if (count > st->in_wr_max_frames) {
		st->in_wr_max_frames = count;
	}
	uint32_t cur_gap_ms = 0u;
	if (st->last_write_ms != 0u && now_ms_val >= st->last_write_ms) {
		uint64_t gap = now_ms_val - st->last_write_ms;
		if (gap < 1000u) {
			cur_gap_ms = (uint32_t)gap;
			if (cur_gap_ms > st->in_max_gap_ms) {
				st->in_max_gap_ms = cur_gap_ms;
			}
			if (cur_gap_ms > 15u) {
				st->in_gap_gt15++;
			}
			if (cur_gap_ms > 25u) {
				st->in_gap_gt25++;
			}
		}
		if (gap >= 500u) {
			st->probe_in_active = false;
			st->probe_in_zero = false;
			st->probe_zrun_cur = 0u;
		}
	}
	if (st->probe_in_active) {
		int32_t dl = (int32_t)frames[0] - (int32_t)st->probe_prev_in_l;
		int32_t dr = (int32_t)frames[1] - (int32_t)st->probe_prev_in_r;
		if (dl < 0) dl = -dl;
		if (dr < 0) dr = -dr;
		if (dl > FA_XRAY_JUMP_THRESH || dr > FA_XRAY_JUMP_THRESH) {
			st->in_bdr_jumps++;
			fa_xray_record(st->in_ev, &st->in_ev_n, 1u, now_ms_val, count, cur_gap_ms,
			    st->probe_prev_in_l, frames[0], st->probe_prev_in_r, frames[1]);
		}
	}
	bool blk_sound = false;
	int16_t pl = frames[0], pr = frames[1];
	for (uint32_t i = 0u; i < count; i++) {
		int16_t sl = frames[2u * i];
		int16_t sr = frames[2u * i + 1u];
		if (i > 0u) {
			int32_t dl = (int32_t)sl - (int32_t)pl;
			int32_t dr = (int32_t)sr - (int32_t)pr;
			if (dl < 0) dl = -dl;
			if (dr < 0) dr = -dr;
			if (dl > FA_XRAY_JUMP_THRESH || dr > FA_XRAY_JUMP_THRESH) {
				st->in_intra_jumps++;
				fa_xray_record(st->in_ev, &st->in_ev_n, 2u, now_ms_val, i, count, pl, sl, pr, sr);
			}
		}
		pl = sl;
		pr = sr;
		int32_t al = sl < 0 ? -(int32_t)sl : (int32_t)sl;
		int32_t ar = sr < 0 ? -(int32_t)sr : (int32_t)sr;
		if (al >= 32700 || ar >= 32700) {
			st->in_clips++;
		}
		if (al > 16 || ar > 16) {
			blk_sound = true;
			if (st->probe_in_zero) {
				/* Short mid-stream silence hole (16..2400 frames = 0.33..50 ms) followed by sound */
				if (st->probe_zrun_cur >= 16u && st->probe_zrun_cur <= 2400u) {
					st->in_mid_zruns++;
					fa_xray_record(st->in_ev, &st->in_ev_n, 3u, now_ms_val, i, st->probe_zrun_cur,
					    0, sl, 0, sr);
				}
				st->probe_in_zero = false;
			}
			st->probe_zrun_cur = 0u;
		} else if (st->probe_in_active) {
			st->probe_zrun_cur++;
			if (st->probe_zrun_cur == 16u) {
				st->probe_in_zero = true;
			}
			if (st->probe_zrun_cur == 64u) {
				st->in_zruns++;
			}
		}
	}
	st->probe_prev_in_l = frames[2u * (count - 1u)];
	st->probe_prev_in_r = frames[2u * (count - 1u) + 1u];
	if (blk_sound) {
		st->probe_in_active = true;
	}
}

static inline void
fa_pacing_probe_output_locked(struct fa_pacing_state *st, const int16_t *out, uint32_t frames,
    uint32_t ring_used, uint32_t in_flight, uint64_t now_ms_val)
{
	if (frames == 0u) {
		return;
	}
	if (st->probe_out_active) {
		int32_t dl = (int32_t)out[0] - (int32_t)st->probe_prev_out_l;
		int32_t dr = (int32_t)out[1] - (int32_t)st->probe_prev_out_r;
		if (dl < 0) dl = -dl;
		if (dr < 0) dr = -dr;
		if (dl > FA_XRAY_JUMP_THRESH || dr > FA_XRAY_JUMP_THRESH) {
			st->out_bdr_jumps++;
			fa_xray_record(st->out_ev, &st->out_ev_n, 4u, now_ms_val, ring_used, in_flight,
			    st->probe_prev_out_l, out[0], st->probe_prev_out_r, out[1]);
		}
	}
	bool blk_sound = false;
	int16_t pl = out[0], pr = out[1];
	for (uint32_t i = 0u; i < frames; i++) {
		int16_t sl = out[2u * i];
		int16_t sr = out[2u * i + 1u];
		if (i > 0u) {
			int32_t dl = (int32_t)sl - (int32_t)pl;
			int32_t dr = (int32_t)sr - (int32_t)pr;
			if (dl < 0) dl = -dl;
			if (dr < 0) dr = -dr;
			if (dl > FA_XRAY_JUMP_THRESH || dr > FA_XRAY_JUMP_THRESH) {
				st->out_intra_jumps++;
				fa_xray_record(st->out_ev, &st->out_ev_n, 5u, now_ms_val, ring_used, i, pl, sl, pr, sr);
			}
		}
		pl = sl;
		pr = sr;
		int32_t al = sl < 0 ? -(int32_t)sl : (int32_t)sl;
		int32_t ar = sr < 0 ? -(int32_t)sr : (int32_t)sr;
		if (al > 16 || ar > 16) {
			blk_sound = true;
			if (st->probe_out_zero) {
				if (st->probe_out_zrun_cur >= 16u && st->probe_out_zrun_cur <= 2400u) {
					st->out_mid_zruns++;
					fa_xray_record(st->out_ev, &st->out_ev_n, 6u, now_ms_val, ring_used, st->probe_out_zrun_cur,
					    0, sl, 0, sr);
				}
				st->probe_out_zero = false;
			}
			st->probe_out_zrun_cur = 0u;
		} else if (st->probe_out_active) {
			st->probe_out_zrun_cur++;
			if (st->probe_out_zrun_cur == 16u) {
				st->probe_out_zero = true;
			}
		}
	}
	st->probe_prev_out_l = out[2u * (frames - 1u)];
	st->probe_prev_out_r = out[2u * (frames - 1u) + 1u];
	if (blk_sound) {
		st->probe_out_active = true;
	}
}

static inline uint32_t
fa_pacing_push_locked(struct fa_pacing_state *st, int16_t *pcm_ring, uint32_t ring_frames,
    const int16_t *frames, uint32_t count, uint64_t now_ms_val)
{
	uint32_t mask = ring_frames - 1u;
	uint64_t used = st->ring_wr - st->ring_rd;

	fa_pacing_probe_input_locked(st, frames, count, now_ms_val);

	if (used == 0u) {
		st->first_buffered_ms = now_ms_val;
	}
	if (used > FA_RING_HIGH_WATER) {
		st->ring_rd = st->ring_wr - FA_RING_TARGET_LAT;
		used = FA_RING_TARGET_LAT;
		st->hw_trims++;
		st->media_need_fade_in = true;
	}
	uint32_t avail = (used < ring_frames) ? (uint32_t)(ring_frames - used) : 0u;
	uint32_t taken = (count < avail) ? count : avail;

	if (taken > 0u) {
		uint32_t at = (uint32_t)(st->ring_wr & mask);
		uint32_t head = (ring_frames - at < taken) ? (ring_frames - at) : taken;
		for (uint32_t i = 0u; i < head * FA_CHANNELS; i++) {
			pcm_ring[at * FA_CHANNELS + i] = frames[i];
		}
		if (head < taken) {
			uint32_t tail = taken - head;
			for (uint32_t i = 0u; i < tail * FA_CHANNELS; i++) {
				pcm_ring[i] = frames[head * FA_CHANNELS + i];
			}
		}
		st->ring_wr += taken;
	}
	st->last_write_ms = now_ms_val;
	return taken;
}

static inline enum fa_pull_result
fa_pacing_pull_locked(struct fa_pacing_state *st, const int16_t *pcm_ring, uint32_t ring_frames,
    uint32_t in_flight, uint64_t now_ms_val, int16_t *out)
{
	uint32_t mask = ring_frames - 1u;
	uint64_t used = st->ring_wr - st->ring_rd;
	bool writer_active = (st->last_write_ms != 0u && now_ms_val >= st->last_write_ms &&
	    (now_ms_val - st->last_write_ms) < FA_HOLD_WRITER_ACTIVE_MS);
	bool recently_streaming = (st->last_write_ms != 0u && now_ms_val >= st->last_write_ms &&
	    (now_ms_val - st->last_write_ms) < FA_UNDERRUN_ACCOUNT_MS);

	/*
	 * r790 Post-idle reservoir guard:
	 * After any silence gap empties the ring, NEVER steal the first 512-frame write
	 * (which left only 32 frames = 0.66 ms in r788/r789!). Keep feeding clean silence
	 * to ADSP until a full 80 ms (3840 frames) reservoir accumulates (or 45 ms timeout
	 * for short UI clicks), then open with an 8 ms fade-in.
	 */
	if (st->rebuffer_needed) {
		bool writer_paused = (st->last_write_ms != 0u && now_ms_val >= st->last_write_ms &&
		    (now_ms_val - st->last_write_ms) >= 25u);
		uint64_t limit_ms = writer_paused ? FA_PREBUFFER_TIMEOUT_MS : 120u;
		bool ready = (used >= FA_PREBUFFER_FRAMES) ||
		    (used > 0u && st->first_buffered_ms != 0u && now_ms_val >= st->first_buffered_ms &&
		     (now_ms_val - st->first_buffered_ms) >= limit_ms);
		if (!ready) {
			for (uint32_t i = 0u; i < FA_PERIOD_FRAMES * FA_CHANNELS; i++) {
				out[i] = 0;
			}
			st->media_last_l = 0;
			st->media_last_r = 0;
			st->media_had_sound = false;
			return FA_PULL_UNDERRUN;
		}
		st->rebuffer_needed = false;
		st->media_need_fade_in = true;
		st->rebuffer_events++;
	}

	if (recently_streaming && st->media_had_sound && in_flight == 0u) {
		st->adsp_dry_events++;
	}
	if (writer_active && used > 0u) {
		uint32_t u32 = (used > ring_frames) ? ring_frames : (uint32_t)used;
		if (!st->ring_minmax_valid) {
			st->ring_min_frames = u32;
			st->ring_max_frames = u32;
			st->ring_minmax_valid = true;
		} else {
			if (u32 < st->ring_min_frames) {
				st->ring_min_frames = u32;
			}
			if (u32 > st->ring_max_frames) {
				st->ring_max_frames = u32;
			}
		}
	}

	/*
	 * r792 Micro-ppm hysteretic PLL (fixes r791 proven 47,915 Hz vs 48,000 Hz = -85 fps clock drift
	 * that drained the 80 ms reservoir at t=40s into ring_min=32 / holds=3318):
	 * - Deadband [75..130 ms]: strict 1:1 bit-exact 480->480 passthrough.
	 * - Below 75 ms: imperceptible +0.208% (479->480, +100 fps > 85 fps drift) with cross-period
	 *   C0-continuous Q16 linear interpolation (zero boundary click, >85 dB SNR) back to 100 ms.
	 */
	if (writer_active) {
		if (used < FA_PLL_LO2_ENTER) {
			st->pll_mode = -2;
		} else if (used < FA_PLL_LO_ENTER) {
			if (st->pll_mode >= 0) {
				st->pll_mode = -1;
			}
		} else if (used > FA_PLL_HI2_ENTER) {
			st->pll_mode = 2;
		} else if (used > FA_PLL_HI_ENTER) {
			if (st->pll_mode <= 0) {
				st->pll_mode = 1;
			}
		} else if (st->pll_mode < 0 && used >= FA_PLL_CENTER_FRAMES) {
			st->pll_mode = 0;
		} else if (st->pll_mode == -2 && used >= FA_PLL_LO_ENTER) {
			st->pll_mode = -1;
		} else if (st->pll_mode > 0 && used <= FA_PLL_CENTER_FRAMES) {
			st->pll_mode = 0;
		} else if (st->pll_mode == 2 && used <= FA_PLL_HI_ENTER) {
			st->pll_mode = 1;
		}
	} else {
		st->pll_mode = 0;
	}

	const uint32_t in_need = (uint32_t)((int32_t)FA_PERIOD_FRAMES + (int32_t)st->pll_mode);

	if (used < in_need && writer_active && in_flight >= FA_HOLD_MIN_INFLIGHT &&
	    st->consec_holds < FA_HOLD_MAX_CONSEC) {
		st->partial_holds++;
		st->consec_holds++;
		return FA_PULL_HOLD;
	}
	st->consec_holds = 0u;

	uint32_t got_out = 0u;
	if (used >= in_need) {
		if (in_need == FA_PERIOD_FRAMES) {
			uint32_t at = (uint32_t)(st->ring_rd & (uint64_t)mask);
			uint32_t head = (ring_frames - at < FA_PERIOD_FRAMES) ? (ring_frames - at) : FA_PERIOD_FRAMES;
			for (uint32_t i = 0u; i < head * FA_CHANNELS; i++) {
				out[i] = pcm_ring[at * FA_CHANNELS + i];
			}
			if (head < FA_PERIOD_FRAMES) {
				uint32_t tail = FA_PERIOD_FRAMES - head;
				for (uint32_t i = 0u; i < tail * FA_CHANNELS; i++) {
					out[head * FA_CHANNELS + i] = pcm_ring[i];
				}
			}
			st->pll_prev_l = out[2u * (FA_PERIOD_FRAMES - 1u)];
			st->pll_prev_r = out[2u * (FA_PERIOD_FRAMES - 1u) + 1u];
			st->pll_prev_valid = true;
		} else {
			/* C0-continuous cross-period Q16 linear interpolation: maps i=0..479 -> s(-1..in_need-1) */
			int16_t prev_l = st->pll_prev_valid ? st->pll_prev_l : pcm_ring[(st->ring_rd & (uint64_t)mask) * FA_CHANNELS];
			int16_t prev_r = st->pll_prev_valid ? st->pll_prev_r : pcm_ring[(st->ring_rd & (uint64_t)mask) * FA_CHANNELS + 1u];
			for (uint32_t i = 0u; i < FA_PERIOD_FRAMES; i++) {
				if (i == FA_PERIOD_FRAMES - 1u) {
					uint32_t last_idx = (uint32_t)((st->ring_rd + in_need - 1u) & (uint64_t)mask);
					out[2u * i] = pcm_ring[last_idx * FA_CHANNELS];
					out[2u * i + 1u] = pcm_ring[last_idx * FA_CHANNELS + 1u];
				} else {
					uint32_t pos_q16 = (uint32_t)((((uint64_t)(i + 1u) * (uint64_t)in_need) << 16) / (uint64_t)FA_PERIOD_FRAMES);
					int32_t k = (int32_t)(pos_q16 >> 16) - 1;
					int64_t f = (int64_t)(pos_q16 & 0xffffu);
					int32_t al, ar, bl, br;
					if (k < 0) {
						al = prev_l;
						ar = prev_r;
					} else {
						uint32_t ia = (uint32_t)((st->ring_rd + (uint64_t)k) & (uint64_t)mask);
						al = pcm_ring[ia * FA_CHANNELS];
						ar = pcm_ring[ia * FA_CHANNELS + 1u];
					}
					uint32_t ib = (uint32_t)((st->ring_rd + (uint64_t)(k + 1)) & (uint64_t)mask);
					bl = pcm_ring[ib * FA_CHANNELS];
					br = pcm_ring[ib * FA_CHANNELS + 1u];
					int32_t vl = al + (int32_t)((((int64_t)(bl - al) * f) + 32768LL) >> 16);
					int32_t vr = ar + (int32_t)((((int64_t)(br - ar) * f) + 32768LL) >> 16);
					if (vl > 32767) vl = 32767; else if (vl < -32768) vl = -32768;
					if (vr > 32767) vr = 32767; else if (vr < -32768) vr = -32768;
					out[2u * i] = (int16_t)vl;
					out[2u * i + 1u] = (int16_t)vr;
				}
			}
			uint32_t end_idx = (uint32_t)((st->ring_rd + in_need - 1u) & (uint64_t)mask);
			st->pll_prev_l = pcm_ring[end_idx * FA_CHANNELS];
			st->pll_prev_r = pcm_ring[end_idx * FA_CHANNELS + 1u];
			st->pll_prev_valid = true;
			if (st->pll_mode < 0) {
				st->drift_slow_periods++;
			} else {
				st->drift_fast_periods++;
			}
		}
		st->ring_rd += in_need;
		got_out = FA_PERIOD_FRAMES;
	} else if (used > 0u) {
		got_out = (uint32_t)used;
		uint32_t at = (uint32_t)(st->ring_rd & (uint64_t)mask);
		uint32_t head = (ring_frames - at < got_out) ? (ring_frames - at) : got_out;
		for (uint32_t i = 0u; i < head * FA_CHANNELS; i++) {
			out[i] = pcm_ring[at * FA_CHANNELS + i];
		}
		if (head < got_out) {
			uint32_t tail = got_out - head;
			for (uint32_t i = 0u; i < tail * FA_CHANNELS; i++) {
				out[head * FA_CHANNELS + i] = pcm_ring[i];
			}
		}
		st->ring_rd += got_out;
	}

	if (st->ring_rd == st->ring_wr) {
		st->first_buffered_ms = 0u;
	}

	if (got_out > 0u) {
		fa_pacing_hpf_limit_inplace(st, out, got_out);
	}

	bool has_sound = false;
	for (uint32_t i = 0u; i < got_out * FA_CHANNELS; i++) {
		int32_t v = out[i];
		if (v > 8 || v < -8) {
			has_sound = true;
			break;
		}
	}

	if (st->media_need_fade_in && has_sound) {
		uint32_t fade_n = got_out < FA_FADE_IN_FRAMES_SAFE ? got_out : FA_FADE_IN_FRAMES_SAFE;
		for (uint32_t i = 0u; i < fade_n; i++) {
			int32_t l = out[2u * i];
			int32_t r = out[2u * i + 1u];
			out[2u * i] = (int16_t)((l * (int32_t)i) / (int32_t)fade_n);
			out[2u * i + 1u] = (int16_t)((r * (int32_t)i) / (int32_t)fade_n);
		}
		st->media_need_fade_in = false;
	}

	if (got_out < FA_PERIOD_FRAMES) {
		/* Ring exhausted: arm rebuffer_needed so next stream rebuilds full 100 ms reservoir! */
		st->rebuffer_needed = true;
		st->pll_mode = 0;
		st->pll_prev_valid = false;
		st->first_buffered_ms = 0u;

		if (recently_streaming && (has_sound || st->media_had_sound)) {
			st->underruns++;
		}
		if (got_out > 0u && has_sound) {
			uint32_t tail_n = got_out < FA_FADE_OUT_FRAMES_SAFE ? got_out : FA_FADE_OUT_FRAMES_SAFE;
			uint32_t start = got_out - tail_n;
			for (uint32_t i = 0u; i < tail_n; i++) {
				uint32_t idx = start + i;
				int32_t rem = (int32_t)(tail_n - 1u - i);
				out[2u * idx] = (int16_t)(((int32_t)out[2u * idx] * rem) / (int32_t)tail_n);
				out[2u * idx + 1u] = (int16_t)(((int32_t)out[2u * idx + 1u] * rem) / (int32_t)tail_n);
			}
			st->media_need_fade_in = true;
		}
		for (uint32_t i = got_out * FA_CHANNELS; i < FA_PERIOD_FRAMES * FA_CHANNELS; i++) {
			out[i] = 0;
		}
		if (got_out == 0u) {
			if (st->media_last_l > 8 || st->media_last_l < -8 ||
			    st->media_last_r > 8 || st->media_last_r < -8) {
				for (uint32_t i = 0u; i < FA_FADE_OUT_FRAMES_SAFE; i++) {
					int32_t rem = (int32_t)(FA_FADE_OUT_FRAMES_SAFE - 1u - i);
					out[2u * i] = (int16_t)(((int32_t)st->media_last_l * rem) / (int32_t)FA_FADE_OUT_FRAMES_SAFE);
					out[2u * i + 1u] = (int16_t)(((int32_t)st->media_last_r * rem) / (int32_t)FA_FADE_OUT_FRAMES_SAFE);
				}
				st->media_need_fade_in = true;
				st->media_had_sound = false;
			} else if (st->media_had_sound) {
				st->media_need_fade_in = true;
				st->media_had_sound = false;
			}
		}
		st->media_last_l = 0;
		st->media_last_r = 0;
		if (has_sound) {
			st->media_had_sound = true;
		}
		fa_pacing_probe_output_locked(st, out, FA_PERIOD_FRAMES, (uint32_t)(st->ring_wr - st->ring_rd), in_flight, now_ms_val);
		return FA_PULL_UNDERRUN;
	}

	if (st->last_submit_ms != 0u && now_ms_val >= st->last_submit_ms) {
		uint64_t g = now_ms_val - st->last_submit_ms;
		if (g < 1000u && (uint32_t)g > st->adsp_max_gap_ms) {
			st->adsp_max_gap_ms = (uint32_t)g;
		}
	}
	st->last_submit_ms = now_ms_val;

	fa_pacing_probe_output_locked(st, out, got_out, (uint32_t)(st->ring_wr - st->ring_rd), in_flight, now_ms_val);
	st->media_last_l = out[2u * (got_out - 1u)];
	st->media_last_r = out[2u * (got_out - 1u) + 1u];
	if (has_sound) {
		st->media_had_sound = true;
	}
	return FA_PULL_OK_FULL;
}

#endif /* _HAKIOS_AUDIO_PACING_H_ */
