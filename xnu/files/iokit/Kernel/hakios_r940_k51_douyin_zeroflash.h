#ifndef HAKIOS_R940_K51_DOUYIN_ZEROFLASH_H
#define HAKIOS_R940_K51_DOUYIN_ZEROFLASH_H

/*
 * R940-K51: 根治抖音滑动视频时 UI 发闪（nf1_skip=34 -> 0）
 *
 * 物理根因（r939 真机日志 + MiniIOMobileFramebuffer.cpp 实锤）：
 *   1. 双管道稳态（tryComposeDualPipeDpu -> fuxiDpuBeginDualFrameDirectFg）每次新代 FG 均调用
 *      hakios_r929_fg_cache_invalidate_sid_diff_gen() 将同 sid1 的 gFuxiFgCache 主动删空（nf1_hit=0）。
 *   2. pickVigLocked 在 Pass 1 回收空闲槽写 VIG0 视频时未同步清理该槽的 FG 元数据。
 *   3. 抖音滑动出现 3 图层（如灵动岛/浮层）回退进 composeMultiLayerToNative() 时，若已消费 HKDP
 *      物理槽被抢占且 gFuxiFgCache 已被提前清空，则 hkdpBuf[layer] == nullptr；而旧保屏守卫
 *      硬限制 sid0 == 0u，导致视频帧（sid0 != 0）直接 continue 丢弃整层抖音 UI（nf1_skip=34），
 *      将无 UI 裸视频刷上屏幕引发剧烈闪烁。
 *
 * 手术刀修复（纯整数 0-FP/SIMD，栈帧 <= 384 B，0 B 默认 boot-args，逃生阀 fuxi_dpu_r940_k51=0）：
 *   - K51-A：pickVigLocked 覆写物理槽时同步清理 FG 槽元数据 + preserveMask 纳入 dual_fg_slot/last_fg_slot；
 *   - K51-B：DirectFg 不提前删空同 sid1 的 gFuxiFgCache 兜底槽（find_exact 仍严格校验 gen==dg，
 *            仅当物理槽 AcquireDualFgReadLock 失败时允许 find_sid 兜底同 sid 最近一代 UI）；
 *   - K51-C：全天候零裸底图保屏铁闸——只要任意前景层 l>=1 为 hkdpTagged && hkdpBuf==nullptr，
 *            无论 sid0==0 还是 sid0!=0，一律干净释放本帧租约/读锁并 *outKeepScreen=true 保屏 1 帧，
 *            物理消灭 nf1_skip 与无 UI 裸底图闪屏。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R940_K51_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R940_K51_NOFP
#endif

#define HAKIOS_R940_DPU_NUM_SLOTS  4u

/*
 * K51-B：DirectFg 路径下是否保留同 sid1 的 gFuxiFgCache 历史兜底槽。
 *   - k51_enabled == true  -> 返回 true（保留，不提前清空）
 *   - k51_enabled == false -> 返回 false（回退 r929 原行为）
 */
static inline bool HAKIOS_R940_K51_NOFP
hakios_r940_k51_should_keep_fg_cache_on_direct_fg(bool k51_enabled)
{
	return k51_enabled;
}

/*
 * K51-A：强化 4-bit preserveMask，将当前有效 dual_fg_slot 与 last_fg_slot 同步纳入优先保护位。
 */
static inline uint32_t HAKIOS_R940_K51_NOFP
hakios_r940_k51_augment_preserve_mask(
    bool k51_enabled,
    uint32_t base_mask,
    uint32_t dual_fg_slot, uint32_t dual_fg_sid, uint32_t dual_fg_gen,
    uint32_t last_fg_slot, uint32_t last_fg_sid, uint32_t last_fg_gen)
{
	uint32_t mask = base_mask & 0xfu;
	if (!k51_enabled) {
		return mask;
	}
	if (dual_fg_slot < HAKIOS_R940_DPU_NUM_SLOTS && dual_fg_sid != 0u && dual_fg_gen != 0u) {
		mask |= (1u << dual_fg_slot);
	}
	if (last_fg_slot < HAKIOS_R940_DPU_NUM_SLOTS && last_fg_sid != 0u && last_fg_gen != 0u) {
		mask |= (1u << last_fg_slot);
	}
	return mask;
}

/*
 * K51-C：全天候前景防丢层保屏判据。
 * 只要任意前景层 l in [1, swap_layers) 存在 surface_present[l] && hkdp_tagged[l] && !hkdp_has_buf[l]，
 * 且 k51_enabled && has_out_keep && graphics_on，则无论底图 sid0 是否在动（如抖音视频播放中），
 * 一律返回 true 令 composeMultiLayerToNative() 保屏 1 帧（*outKeepScreen = true），严禁跳过 UI 刷裸底图！
 */
static inline bool HAKIOS_R940_K51_NOFP
hakios_r940_k51_should_keep_screen_on_missing_hkdp_fg(
    bool k51_enabled,
    bool has_out_keep,
    bool graphics_on,
    uint32_t swap_layers,
    const bool *surface_present,
    const bool *hkdp_tagged,
    const bool *hkdp_has_buf)
{
	if (!k51_enabled || !has_out_keep || !graphics_on ||
	    surface_present == NULL || hkdp_tagged == NULL || hkdp_has_buf == NULL) {
		return false;
	}
	const uint32_t limit = (swap_layers > HAKIOS_R940_DPU_NUM_SLOTS) ? HAKIOS_R940_DPU_NUM_SLOTS : swap_layers;
	for (uint32_t l = 1u; l < limit; l++) {
		if (surface_present[l] && hkdp_tagged[l] && !hkdp_has_buf[l]) {
			return true;
		}
	}
	return false;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R940_K51_DOUYIN_ZEROFLASH_H */
