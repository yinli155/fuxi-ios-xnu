/*
 * fuxi_dpu_phase4.h — Pure-integer (0-FP, -mgeneral-regs-only safe) SM8550 DPU
 * scanline-predictive TE lock helper for r794 Phase 4.
 *
 * Used by fuxiDpuFlipThreadMain() to replace coarse 150us busy-polling of
 * CTL0_FLUSH with a hardware INTF_LINE_COUNT predictive sleep + 35us fine-lock
 * right across the TE zero-crossing.
 */
#ifndef _IOKIT_FUXI_DPU_PHASE4_H
#define _IOKIT_FUXI_DPU_PHASE4_H

#include <stdint.h>
#include <stdbool.h>

#define FUXI_DPU_TE_FINE_POLL_US   35u
#define FUXI_DPU_TE_FALLBACK_US    100u
#define FUXI_DPU_TE_PRE_MARGIN_US      90u
#define FUXI_DPU_TE_PRED_MIN_US        150u
#define FUXI_DPU_TE_MAX_SLEEP_US       2200u
#define FUXI_DPU_TE_ONESHOT_MARGIN_US  120u
#define FUXI_DPU_TE_ONESHOT_MAX_US     7800u
#define FUXI_DPU_TE_K32_FAR_MARGIN_US  60u
#define FUXI_DPU_TE_K32_FAR_LEEWAY_US  20u
#define FUXI_DPU_TE_K32_NEAR_THRESH_US 80u
#define FUXI_DPU_TE_K32_CROSS_OVER_US  15u
#define FUXI_DPU_TE_K32_MIN_CROSS_US   20u
#define FUXI_DPU_TE_K32_MAX_CROSS_US   95u
#define FUXI_DPU_TE_K36_CROSS_MIN_US   15u
#define FUXI_DPU_TE_K36_CROSS_MAX_US   280u
#define FUXI_DPU_TE_K36_STEP_PER_POLL  20u
#define FUXI_DPU_TE_K36_STEP_MAX_US    40u
#define FUXI_DPU_TE_K36_DECAY_US       5u
#define FUXI_DPU_TE_K36_MAX_CROSS_US   360u
#define FUXI_DPU_TE_K38_FAR_MARGIN_US  120u
#define FUXI_DPU_TE_K38_FAR_LEEWAY_US  10u
#define FUXI_DPU_TE_K38_NEAR_THRESH_US 150u
#define FUXI_DPU_TE_K38_PORCH_MAX_US   260u
#define FUXI_DPU_TE_K38_PORCH_POLL_CAP 6u
#define FUXI_DPU_TE_K38_MAX_CROSS_US   450u
#define FUXI_DPU_TE_K38_V2_PORCH_CAL   1u

/*
 * Predict microseconds to sleep before CTL0_FLUSH clears at next TE (line wrap -> 0).
 *   - line:     current hardware INTF_LINE_COUNT
 *   - lines:    total panel scan lines including blanking (e.g. ~2420..2500)
 *   - periodUs: measured hardware frame period in microseconds (e.g. ~8257 us @ 121.1 Hz)
 *   - outPredicted: set true when hardware scanline prediction shortened poll wakeups
 */
static inline uint32_t
fuxiDpuPredictTeWaitUsEx(uint32_t line, uint32_t lines, uint32_t periodUs,
    uint32_t maxSleepUs, uint32_t marginUs, bool *outPredicted)
{
	if (outPredicted != NULL) {
		*outPredicted = false;
	}
	/* Reject invalid/uncalibrated beam geometry safely */
	if (lines < 256u || lines > 16384u || periodUs < 4000u || periodUs > 25000u) {
		return FUXI_DPU_TE_FALLBACK_US;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	const uint32_t remLines = lines - line;
	const uint32_t remUs = (uint32_t)(((uint64_t)remLines * (uint64_t)periodUs) / (uint64_t)lines);
	const uint32_t minPredUs = (marginUs + FUXI_DPU_TE_FINE_POLL_US > FUXI_DPU_TE_PRED_MIN_US)
	    ? (marginUs + FUXI_DPU_TE_FINE_POLL_US) : FUXI_DPU_TE_PRED_MIN_US;
	if (remUs >= minPredUs) {
		uint32_t sleepUs = remUs - marginUs;
		if (sleepUs > maxSleepUs) {
			sleepUs = maxSleepUs;
		}
		if (sleepUs < FUXI_DPU_TE_FINE_POLL_US) {
			sleepUs = FUXI_DPU_TE_FINE_POLL_US;
		}
		if (outPredicted != NULL) {
			*outPredicted = true;
		}
		return sleepUs;
	}
	return FUXI_DPU_TE_FINE_POLL_US;
}

static inline uint32_t
fuxiDpuPredictTeWaitUs(uint32_t line, uint32_t lines, uint32_t periodUs, bool *outPredicted)
{
	return fuxiDpuPredictTeWaitUsEx(line, lines, periodUs,
	    FUXI_DPU_TE_MAX_SLEEP_US, FUXI_DPU_TE_PRE_MARGIN_US, outPredicted);
}


/*
 * r893 K32: Two-stage precision TE landing (0 FP/SIMD, -mgeneral-regs-only safe).
 *   - Stage 1 (remUs > 80us): jump to TE-60us (capped at maxSleepUs) with 20us leeway.
 *   - Stage 2 (remUs <= 80us): single precision cross-edge hop remUs+15us (0us leeway)
 *     to clear CTL0_FLUSH in one wakeup instead of 3-4 consecutive 35us fine_polls.
 */
static inline uint32_t
fuxiDpuPredictTeWaitK32(uint32_t line, uint32_t lines, uint32_t periodUs,
    uint32_t maxSleepUs, uint32_t *outLeewayUs, bool *outPredicted)
{
	if (outPredicted != NULL) {
		*outPredicted = false;
	}
	if (outLeewayUs != NULL) {
		*outLeewayUs = 0u;
	}
	if (lines < 256u || lines > 16384u || periodUs < 4000u || periodUs > 25000u) {
		return FUXI_DPU_TE_FALLBACK_US;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	const uint32_t remLines = lines - line;
	const uint32_t remUs = (uint32_t)(((uint64_t)remLines * (uint64_t)periodUs) / (uint64_t)lines);
	if (remUs > FUXI_DPU_TE_K32_NEAR_THRESH_US) {
		uint32_t sleepUs = remUs - FUXI_DPU_TE_K32_FAR_MARGIN_US;
		if (sleepUs > maxSleepUs) {
			sleepUs = maxSleepUs;
		}
		if (sleepUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
			sleepUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
		}
		if (outLeewayUs != NULL) {
			*outLeewayUs = FUXI_DPU_TE_K32_FAR_LEEWAY_US;
		}
		if (outPredicted != NULL) {
			*outPredicted = true;
		}
		return sleepUs;
	}
	uint32_t crossUs = remUs + FUXI_DPU_TE_K32_CROSS_OVER_US;
	if (crossUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
		crossUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
	} else if (crossUs > FUXI_DPU_TE_K32_MAX_CROSS_US) {
		crossUs = FUXI_DPU_TE_K32_MAX_CROSS_US;
	}
	if (outLeewayUs != NULL) {
		*outLeewayUs = 0u;
	}
	if (outPredicted != NULL) {
		*outPredicted = true;
	}
	return crossUs;
}

/*
 * r898 K36B: Adaptive Porch Cross-Edge Predictor & Calibrator (pure integer, 0 FP/SIMD).
 *   - Stage 1 (remUs > 80us): identical to K32 (jump to TE-60us, 20us leeway).
 *   - Stage 2 (remUs <= 80us): hop remUs + clamp(crossOverUs, 15..160) (clamped 20..240us,
 *     0us leeway) so SM8550 command-autorefresh CTL0_FLUSH clears in 1 wakeup instead of
 *     2.86x consecutive 35us fine_polls.
 */
static inline uint32_t
fuxiDpuClampCrossOverK36(uint32_t crossOverUs)
{
	if (crossOverUs < FUXI_DPU_TE_K36_CROSS_MIN_US) {
		return FUXI_DPU_TE_K36_CROSS_MIN_US;
	}
	if (crossOverUs > FUXI_DPU_TE_K36_CROSS_MAX_US) {
		return FUXI_DPU_TE_K36_CROSS_MAX_US;
	}
	return crossOverUs;
}

static inline uint32_t
fuxiDpuPredictTeWaitK36(uint32_t line, uint32_t lines, uint32_t periodUs,
    uint32_t maxSleepUs, uint32_t crossOverUs, uint32_t *outLeewayUs, bool *outPredicted)
{
	if (outPredicted != NULL) {
		*outPredicted = false;
	}
	if (outLeewayUs != NULL) {
		*outLeewayUs = 0u;
	}
	if (lines < 256u || lines > 16384u || periodUs < 4000u || periodUs > 25000u) {
		return FUXI_DPU_TE_FALLBACK_US;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	const uint32_t remLines = lines - line;
	const uint32_t remUs = (uint32_t)(((uint64_t)remLines * (uint64_t)periodUs) / (uint64_t)lines);
	if (remUs > FUXI_DPU_TE_K32_NEAR_THRESH_US) {
		uint32_t sleepUs = remUs - FUXI_DPU_TE_K32_FAR_MARGIN_US;
		if (sleepUs > maxSleepUs) {
			sleepUs = maxSleepUs;
		}
		if (sleepUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
			sleepUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
		}
		if (outLeewayUs != NULL) {
			*outLeewayUs = FUXI_DPU_TE_K32_FAR_LEEWAY_US;
		}
		if (outPredicted != NULL) {
			*outPredicted = true;
		}
		return sleepUs;
	}
	const uint32_t clampedCross = fuxiDpuClampCrossOverK36(crossOverUs);
	uint32_t crossUs = remUs + clampedCross;
	if (crossUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
		crossUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
	} else if (crossUs > FUXI_DPU_TE_K36_MAX_CROSS_US) {
		crossUs = FUXI_DPU_TE_K36_MAX_CROSS_US;
	}
	if (outLeewayUs != NULL) {
		*outLeewayUs = 0u;
	}
	if (outPredicted != NULL) {
		*outPredicted = true;
	}
	return crossUs;
}

static inline uint32_t
fuxiDpuAdaptCrossOverK36(uint32_t curCrossUs, bool didCross, uint32_t postCrossFinePolls, bool flushCleared)
{
	const uint32_t cur = fuxiDpuClampCrossOverK36(curCrossUs);
	if (!didCross || !flushCleared) {
		return cur;
	}
	if (postCrossFinePolls > 0u) {
		uint32_t add = (postCrossFinePolls >= 2u) ? FUXI_DPU_TE_K36_STEP_MAX_US : FUXI_DPU_TE_K36_STEP_PER_POLL;
		uint32_t next = cur + add;
		return (next > FUXI_DPU_TE_K36_CROSS_MAX_US) ? FUXI_DPU_TE_K36_CROSS_MAX_US : next;
	}
	if (cur > FUXI_DPU_TE_K36_CROSS_MIN_US) {
		return (cur > FUXI_DPU_TE_K36_CROSS_MIN_US + FUXI_DPU_TE_K36_DECAY_US)
		    ? (cur - FUXI_DPU_TE_K36_DECAY_US) : FUXI_DPU_TE_K36_CROSS_MIN_US;
	}
	return cur;
}

/*
 * r901 K38A: Porch-Zone Entry Guard + Wrap-Aware K36B Adaptive TE Predictor (0 FP/SIMD).
 *   1) Porch-Zone Entry Guard: when tries==0 (or active porch guard < 4 polls) lands right
 *      after TE wrap (elapsedUs <= 165us, ~48 lines), never oversleep 7800us for next TE;
 *      hop remaining porch or fine-poll 35us up to 4 times, then fall back to Stage 1 if
 *      CTL0_FLUSH truly belongs to the current frame.
 *   2) Stage 1 far margin widened 60us -> 120us (leeway 20us -> 10us) so pri=92 wakeup
 *      jitter lands cleanly in Stage 2 (<= 150us) and activates K36B adaptation.
 *   3) Wrap-Aware Stage 2: if extreme jitter still wraps past line 0 before Stage 2, hop
 *      remaining porch (clampedCross - elapsedUs) or fine-poll while setting *ioCrossed=true
 *      so fuxiDpuAdaptCrossOverK36 still converges.
 */
static inline uint32_t
fuxiDpuElapsedAfterTeUs(uint32_t line, uint32_t lines, uint32_t periodUs)
{
	if (lines < 256u || lines > 16384u || periodUs < 4000u || periodUs > 25000u) {
		return 0xffffffffu;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	return (uint32_t)(((uint64_t)line * (uint64_t)periodUs) / (uint64_t)lines);
}

static inline uint32_t
fuxiDpuPredictTeWaitK38(uint32_t line, uint32_t lines, uint32_t periodUs,
    uint32_t maxSleepUs, uint32_t crossOverUs, unsigned tries, uint32_t prevLine,
    bool *ioCrossed, uint32_t *ioPorchPolls, uint32_t *ioPostCrossPolls,
    uint32_t *outLeewayUs, bool *outPredicted)
{
	if (outPredicted != NULL) {
		*outPredicted = false;
	}
	if (outLeewayUs != NULL) {
		*outLeewayUs = 0u;
	}
	if (lines < 256u || lines > 16384u || periodUs < 4000u || periodUs > 25000u) {
		return FUXI_DPU_TE_FALLBACK_US;
	}
	if (line >= lines) {
		line = lines - 1u;
	}
	const bool alreadyCrossed = (ioCrossed != NULL && *ioCrossed);
	if (alreadyCrossed) {
		if (ioPostCrossPolls != NULL) {
			(*ioPostCrossPolls)++;
		}
		return FUXI_DPU_TE_FINE_POLL_US;
	}
	const uint32_t elapsedUs = fuxiDpuElapsedAfterTeUs(line, lines, periodUs);
	const uint32_t clampedCross = fuxiDpuClampCrossOverK36(crossOverUs);
	const bool wrapped = (tries > 0u && prevLine != 0xffffffffu && line < prevLine);
	if (wrapped) {
		if (ioCrossed != NULL) {
			*ioCrossed = true;
		}
		if (elapsedUs < clampedCross) {
			uint32_t remPorch = clampedCross - elapsedUs;
			if (remPorch < FUXI_DPU_TE_K32_MIN_CROSS_US) {
				remPorch = FUXI_DPU_TE_K32_MIN_CROSS_US;
			} else if (remPorch > FUXI_DPU_TE_K36_CROSS_MAX_US) {
				remPorch = FUXI_DPU_TE_K36_CROSS_MAX_US;
			}
			if (outPredicted != NULL) {
				*outPredicted = true;
			}
			return remPorch;
		}
		if (ioPostCrossPolls != NULL) {
			(*ioPostCrossPolls)++;
		}
		return FUXI_DPU_TE_FINE_POLL_US;
	}
	const uint32_t curPorchPolls = (ioPorchPolls != NULL) ? *ioPorchPolls : FUXI_DPU_TE_K38_PORCH_POLL_CAP;
	if ((tries == 0u || curPorchPolls > 0u) && elapsedUs <= FUXI_DPU_TE_K38_PORCH_MAX_US &&
	    curPorchPolls < FUXI_DPU_TE_K38_PORCH_POLL_CAP) {
		if (ioPorchPolls != NULL) {
			(*ioPorchPolls)++;
		}
		if (curPorchPolls == 0u && elapsedUs + FUXI_DPU_TE_K36_CROSS_MIN_US < clampedCross) {
			uint32_t remPorch = clampedCross - elapsedUs;
			if (remPorch < FUXI_DPU_TE_K32_MIN_CROSS_US) {
				remPorch = FUXI_DPU_TE_K32_MIN_CROSS_US;
			} else if (remPorch > FUXI_DPU_TE_K36_CROSS_MAX_US) {
				remPorch = FUXI_DPU_TE_K36_CROSS_MAX_US;
			}
			if (outPredicted != NULL) {
				*outPredicted = true;
			}
			return remPorch;
		}
		return FUXI_DPU_TE_FINE_POLL_US;
	}
	const uint32_t remLines = lines - line;
	const uint32_t remUs = (uint32_t)(((uint64_t)remLines * (uint64_t)periodUs) / (uint64_t)lines);
	if (remUs > FUXI_DPU_TE_K38_NEAR_THRESH_US) {
		uint32_t sleepUs = remUs - FUXI_DPU_TE_K38_FAR_MARGIN_US;
		if (sleepUs > maxSleepUs) {
			sleepUs = maxSleepUs;
		}
		if (sleepUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
			sleepUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
		}
		if (outLeewayUs != NULL) {
			*outLeewayUs = FUXI_DPU_TE_K38_FAR_LEEWAY_US;
		}
		if (outPredicted != NULL) {
			*outPredicted = true;
		}
		return sleepUs;
	}
	uint32_t crossUs = remUs + clampedCross;
	if (crossUs < FUXI_DPU_TE_K32_MIN_CROSS_US) {
		crossUs = FUXI_DPU_TE_K32_MIN_CROSS_US;
	} else if (crossUs > FUXI_DPU_TE_K38_MAX_CROSS_US) {
		crossUs = FUXI_DPU_TE_K38_MAX_CROSS_US;
	}
	if (ioCrossed != NULL) {
		*ioCrossed = true;
	}
	if (outPredicted != NULL) {
		*outPredicted = true;
	}
	return crossUs;
}

#endif /* _IOKIT_FUXI_DPU_PHASE4_H */
