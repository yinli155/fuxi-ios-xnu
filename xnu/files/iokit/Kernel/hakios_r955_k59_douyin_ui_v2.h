#ifndef HAKIOS_R955_K59_DOUYIN_UI_V2_H
#define HAKIOS_R955_K59_DOUYIN_UI_V2_H

/*
 * R955-K59: 抖音连续多次滑动（第 1/2/3/4/5 次及以上）零丢 UI 终极根治模块（K58 v2）
 *
 * 物理根因（post-r954+K58 MiniIOMobileFramebuffer.cpp 逐行审计 + r955repro1 真机日志实锤）：
 *   1. K59-A（tryComposeDualPipeDpu 致命三连漏洞 — 第 2 次及以后滑动把空壳刷入 DMA0）：
 *      a) K58-B x K52-C 反向击穿：第 1 次滑动将 sid=1/2 写入 gFuxiHkdpSids 后，K58-B 让
 *         fuxiK46ShouldRescuePrescaled() 对 HKDP 历史 sid 返回 false (rescueOk=false)；
 *         但 hakios_r943_k52_dual_nondirect_fg_mode() 仅在 `sentinel_rescue_ok == true` 分支内
 *         检查 `sid_was_hkdp`，导致 rescueOk==false 时绕过 ndMode==3 铁闸退回 ndMode==0，
 *         直接调用 drawLayer(s1, ..., dmaBuf) 把全零空壳刷入硬件 DMA0 擦空整层 UI！
 *      b) VIG0 写窗口期 fgKind==1u 盲区：r955repro1 实测 VIG0 写耗时高达 3.1~3.3ms，且 54/187
 *         双管道帧走 !fgDirect；若进入时 fgKind==1u（陈旧 HK10），VIG0 写期间 Metal 并发切为
 *         HKDP 空壳，但行 7471 仅检查 `fgKind == 0u`，放行 ndMode==1 把空壳拷入 DMA0！
 *      c) 提前清空 gFuxiFgCache：行 7384 在 VIG0 写与 tag1 重读前就把 gFuxiFgCache[sid1] 删空，
 *         导致行 7493 读缓存恒为 nullptr（ndMode==2 死代码），且回退 composeMultiLayer 时已无缓存！
 *   2. K59-B（0x3 <-> 0x1 <-> 0x3 滑动切换槽位元数据丢失 + SID 互斥缺口 + singleDirectSkipped 卡死）：
 *      a) composeMultiLayerToNative 消费鲜活 HKDP 租约后直接 fuxiDpuReleaseDirectLease，未将
 *         (slot, sid, gen) 记入 4 槽 fuxiDpuSlotHkdpMeta，导致下一帧 ReuseFg 必然失败回退 CPU；
 *      b) drawLayer() 与 composeMultiLayer fgWcOut 见到 HK10 时仅 note gFuxiPrescaledSids 未从
 *         gFuxiHkdpSids 移除，导致同一 sid 同时留存两表污染后续滑动；
 *      c) show() 单层路径遇已消费 HKDP 无视 fuxiDpuDualOn 直接 singleDirectSkipped，遗留旧双管道态；
 *      d) drawLayer() 补齐非融合叠加层的 HKDP 空壳末道防线。
 *   3. K59-C（3 层滑动 K58-D cleared 位误杀 L2 UI 与 gFuxiFgCache）：
 *      第 1 次 3 层滑动记录 fLastLayer1Layer==2 (L0=视频A, L1=视频B, L2=UI) 后，滑动结束 CA
 *      发 cleared=0x2 仅清旧视频层 L1（未清 L2），旧 K52/K58 无条件在 cleared&2u 时清空
 *      fLastLayer1 与整张 gFuxiFgCache 并阻断续接，导致第 2 次滑动直接丢 UI。
 *   4. K59-D（settle() 忽略保留 L1 导致滑停 100ms 后裸视频擦空 UI）：
 *      composeMultiLayerToNative 续接保留 L1 (swapLayers==0x1) 后 fLastShowDirect==false，
 *      100ms 后 settle() 见 (swapLayers & ~1u)==0 跌入 else 分支仅画裸视频 L0 并 blitNativeFrame！
 *   5. K59-E（已消费 HKDP post-fence 重读瞬态 0u 误降级丢失 (slot, gen)）：
 *      当 in_kind>=2u 且租约已消费，post-fence 重读若见行 2400 瞬态清零 (read_kind==0u，非 HK10)
 *      且 sid 属于 gFuxiHkdpSids 或处于保留 UI 态时，严禁降级为 0u 丢弃 (slot, gen)，应保持 HKDP
 *      身份交 ReuseFg / 4 槽 / 缓存恢复。
 *   6. K59-F（tryComposeDualPipeDpu 按 sid 4 槽零拷贝 ReuseFg 兜底 + 3 层截屏 retainedL2 导出）：
 *      精确 (slot, gen) 复用失败时，优先从 4 槽元数据表按同 sid1 零拷贝复挂 DMA0（0 us，保 120Hz
 *      硬件双管道不掉回 CPU），且 ndMode==2 同步记录 (dmaIdx, sid1, cachedGen) 供后续帧复用。
 *
 * 约束遵守：
 *   - 100% 保留 K51/K52/K57/K58 与 120Hz 硬件双管道零掉帧；
 *   - 0 B 默认 boot-args，独立逃生阀 `fuxi_dpu_r955_k59=0`（默认 1）；
 *   - 纯整数 0-FP/SIMD，栈帧 <= 384 B，纯 LF（CR=0）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R955_K59_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R955_K59_NOFP
#endif

#define HAKIOS_R955_K59_SWAP_LAYERS     4u
#define HAKIOS_R955_K59_NUM_SLOTS       4u

#define HAKIOS_R955_K59_SETTLE_LEGACY   0u
#define HAKIOS_R955_K59_SETTLE_COMPOSE  1u
#define HAKIOS_R955_K59_SETTLE_SKIP     2u

/* ========================================================================== *
 * K59-A: tryComposeDualPipeDpu 非直扫防空壳铁闸与 VIG0 写窗口全覆盖重检       *
 * ========================================================================== */

/*
 * K59-A2: VIG0 写入完毕后（0.5~3.3ms 窗口后），是否必须重检行 2400 魔数：
 *   - k59_enabled == true ：fg_kind <= 1u（含 0u 与 1u 陈旧 HK10）一律重检；
 *   - k59_enabled == false：回退原行为（仅 fg_kind == 0u 重检）。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_recheck_tag_after_bg(bool k59_enabled, uint8_t fg_kind)
{
	if (!k59_enabled) {
		return fg_kind == 0u;
	}
	return fg_kind <= 1u;
}

/*
 * K59-A2: 解析 VIG0 写窗口结束后重读的行 2400 魔数：
 *   - 若已并发转为 HKDP：立即升级为 2..4u 并解析 (slot, gen)，置 *out_mid_hkdp = true；
 *   - 若为明确 HK10：置 *out_hk10_ok = true，保持 1u；
 *   - 若两者皆非且 k59_enabled && in_kind == 1u：将过期 1u 降级为 0u，严防误走 HK10 盲拷。
 */
static inline void HAKIOS_R955_K59_NOFP
hakios_r955_k59_resolve_mid_vig0_tag(
    bool k59_enabled,
    uint8_t in_kind, uint8_t in_slot, uint32_t in_gen,
    bool tag_is_hk10, bool tag_is_hkdp, uint32_t tag3, uint32_t tag4,
    uint8_t *out_kind, uint8_t *out_slot, uint32_t *out_gen,
    bool *out_hk10_ok, bool *out_mid_hkdp)
{
	uint8_t rk = in_kind;
	uint8_t rs = in_slot;
	uint32_t rg = in_gen;
	bool hk10_ok = false;
	bool mid_hkdp = false;

	if (tag_is_hk10) {
		hk10_ok = true;
		rk = 1u;
		rs = 0u;
		rg = 0u;
	} else if (tag_is_hkdp) {
		rk = ((tag3 & 0x10u) != 0u) ? (((tag3 & 0x20u) != 0u) ? 4u : 3u) : 2u;
		rs = (uint8_t)(tag3 & 3u);
		rg = tag4;
		mid_hkdp = true;
	} else if (k59_enabled && in_kind == 1u) {
		rk = 0u;
		rs = 0u;
		rg = 0u;
	}

	if (out_kind != NULL) *out_kind = rk;
	if (out_slot != NULL) *out_slot = rs;
	if (out_gen != NULL)  *out_gen = rg;
	if (out_hk10_ok != NULL) *out_hk10_ok = hk10_ok;
	if (out_mid_hkdp != NULL) *out_mid_hkdp = mid_hkdp;
}

/*
 * K59-A3: 进入 VIG0 写前是否提前清空 gFuxiFgCache[sid1]：
 *   - k59_enabled == true ：返回 false（延后至确认 ndMode 为非 HKDP 0u/1u 时再失效）；
 *   - k59_enabled == false：返回 true（回退原行为）。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_invalidate_fg_cache_pre_bg(bool k59_enabled)
{
	return !k59_enabled;
}

/*
 * K59-A1: 升级非直扫 (!fgDirect) 前景上传模式选择（彻底封堵 K58-B x K52-C 击穿漏洞）：
 *   0 = 常规 drawLayer（仅限确认非 HKDP 表面）
 *   1 = 1:1 拷 s1->pixels()（仅真 HK10 或非 HKDP 真哨兵救援）
 *   2 = 1:1 拷 Cached gFuxiFgCache（HKDP 命中缓存）
 *   3 = 中止直拷并安全回退（HKDP 空壳或历史 HKDP 无标签空壳且无缓存：严禁拷空壳覆写 DMA0！）
 *
 * 核心修复：当 k59_enabled && is_disp_bgra 且 (fg_kind 属于 2..4u，或 fg_kind==0u && !tag_hk10_ok && sid_was_hkdp)，
 * 无论 sentinel_rescue_ok 为真还是为假，绝不返回 0u！有缓存且 fg_exact_full 返 2u，否则一律返 3u。
 */
static inline uint32_t HAKIOS_R955_K59_NOFP
hakios_r955_k59_dual_nondirect_fg_mode(
    bool k59_enabled, bool k52_enabled, bool guard_enabled,
    bool fg_exact_full, bool is_disp_bgra,
    uint8_t fg_kind, bool tag_hk10_ok, bool sentinel_rescue_ok,
    bool has_cached_fg, bool sid_was_hkdp)
{
	if (!k59_enabled) {
		if (!fg_exact_full) {
			return 0u;
		}
		if (fg_kind == 1u || tag_hk10_ok) {
			return 1u;
		}
		if (fg_kind >= 2u && fg_kind <= 4u) {
			if (has_cached_fg) {
				return 2u;
			}
			return k52_enabled ? 3u : (guard_enabled ? 1u : 0u);
		}
		if (guard_enabled && fg_kind == 0u && sentinel_rescue_ok) {
			if (k52_enabled && sid_was_hkdp) {
				return has_cached_fg ? 2u : 3u;
			}
			return 1u;
		}
		return 0u;
	}

	if (fg_kind >= 2u && fg_kind <= 4u) {
		if (fg_exact_full && has_cached_fg) {
			return 2u;
		}
		return 3u;
	}
	if (fg_exact_full && (fg_kind == 1u || tag_hk10_ok)) {
		return 1u;
	}
	if (is_disp_bgra && fg_kind == 0u && !tag_hk10_ok && sid_was_hkdp) {
		if (fg_exact_full && has_cached_fg) {
			return 2u;
		}
		return 3u;
	}
	if (!fg_exact_full) {
		return 0u;
	}
	if (guard_enabled && fg_kind == 0u && sentinel_rescue_ok && !sid_was_hkdp) {
		return 1u;
	}
	return 0u;
}

/* ========================================================================== *
 * K59-B: 单层跳过双管道门禁与 drawLayer() 末道空壳拦截                        *
 * ========================================================================== */

/*
 * K59-B2: show() 单层路径遇到已消费 HKDP 时，仅在当前非硬件双管道态 (!dual_on) 才允许跳过；
 * 若 dual_on == true，严禁跳过导致硬件永久滞留在旧视频+旧 UI 双管道态。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_allow_single_direct_skip(bool k59_enabled, bool dual_on)
{
	if (!k59_enabled) {
		return true;
	}
	return !dual_on;
}

/*
 * K59-B3: drawLayer() 末道防线（仅用于 alpha_blend && !has_snapshot && !has_bg_fuse）：
 * 若此时行 2400 已是 HKDP 空壳，禁止把全零像素混到已绘底图上。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_drawlayer_abort_hkdp_shell(
    bool k59_enabled,
    bool alpha_blend,
    bool has_snapshot,
    bool has_bg_fuse,
    bool row2400_is_hkdp)
{
	if (!k59_enabled || !alpha_blend || has_snapshot || has_bg_fuse) {
		return false;
	}
	return row2400_is_hkdp;
}

/* ========================================================================== *
 * K59-C: 3 层滑动层级精确感知的 UI 保留与清理状态机                           *
 * ========================================================================== */

static inline uint32_t HAKIOS_R955_K59_NOFP
hakios_r955_k59_norm_retained_layer(uint32_t retained_layer)
{
	return (retained_layer >= 1u && retained_layer < HAKIOS_R955_K59_SWAP_LAYERS)
	    ? retained_layer : 1u;
}

/*
 * K59-C1: 精确判定本帧是否必须清除已保留的 fLastLayer1：
 *   - 全层清空黑屏（sid0..3 == 0 && set & 1u）：总是清除；
 *   - 单层全屏显示规格 BGRA 合成面（sid0 != 0 && sid1..3 == 0 && s0_is_disp_bgra）：总是清除（防退出抖音残留幽灵 UI）；
 *   - layers_cleared：
 *       * k59_enabled == true ：仅当 fLastLayer1 实际来源层 (1u << eff_layer) 被清除时才清！
 *         （当 3 层滑动 fLastLayer1Layer==2 且 CA 仅清 L1 旧视频 cleared==0x2 时，严禁误杀 L2 UI！）
 *       * k59_enabled == false：回退 r954 行为（cleared & 2u 或 cleared & (1u << retained_layer)）。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_clear_retained_ui(
    bool k59_enabled,
    uint32_t retained_layer,
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_set, uint32_t layers_cleared,
    bool s0_is_disp_bgra)
{
	if (sid0 == 0u && sid1 == 0u && sid2 == 0u && sid3 == 0u && (layers_set & 1u) != 0u) {
		return true;
	}
	if (sid0 != 0u && sid1 == 0u && sid2 == 0u && sid3 == 0u && s0_is_disp_bgra) {
		return true;
	}
	if (!k59_enabled) {
		if ((layers_cleared & 2u) != 0u) {
			return true;
		}
		if (retained_layer >= 2u && retained_layer < HAKIOS_R955_K59_SWAP_LAYERS &&
		    (layers_cleared & (1u << retained_layer)) != 0u) {
			return true;
		}
		return false;
	}
	const uint32_t eff_layer = hakios_r955_k59_norm_retained_layer(retained_layer);
	return (layers_cleared & (1u << eff_layer)) != 0u;
}

/*
 * K59-C2: composeMultiLayerToNative() 入口是否清空整张 gFuxiFgCache：
 *   - k59_enabled == true ：仅当实际 UI 所在层被 cleared 且当前帧没有任何新提交的全屏 BGRA UI 层时清空；
 *     避免 3 层 -> 2 层切换（cleared=0x2 清旧视频或 L2->L1 切换）瞬间误清有效缓存。
 *   - k59_enabled == false：回退原行为 (cleared & 2u) != 0u。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_clear_fg_cache_on_cleared(
    bool k59_enabled,
    uint32_t retained_layer,
    uint32_t layers_cleared,
    bool has_live_fg_disp_bgra)
{
	if (!k59_enabled) {
		return (layers_cleared & 2u) != 0u;
	}
	if (has_live_fg_disp_bgra) {
		return false;
	}
	const uint32_t eff_layer = hakios_r955_k59_norm_retained_layer(retained_layer);
	return (layers_cleared & (1u << eff_layer)) != 0u;
}

/*
 * K59-C3a: 层级感知的 L1 保留续接判据（L0=视频，L1..L3 均空）：
 * 当 fLastLayer1Layer==2 且 CA 发 cleared=0x2 清旧 L1 视频（未清 L2）时，仍无缝续接 UI 至 effSurfaces[1]！
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_retain_ui_l1(
    bool k59_enabled, bool k52_enabled,
    uint32_t retained_layer,
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_cleared,
    bool last_ui_active, uint32_t last_ui_sid,
    bool s0_is_disp_bgra)
{
	if (!k52_enabled || sid0 == 0u || sid1 != 0u || sid2 != 0u || sid3 != 0u) {
		return false;
	}
	if (!last_ui_active || last_ui_sid == 0u || last_ui_sid == sid0) {
		return false;
	}
	if (s0_is_disp_bgra) {
		return false;
	}
	if (!k59_enabled) {
		return (layers_cleared & 2u) == 0u;
	}
	const uint32_t eff_layer = hakios_r955_k59_norm_retained_layer(retained_layer);
	return (layers_cleared & (1u << eff_layer)) == 0u;
}

/*
 * K59-C3b: 层级感知的 L2 保留续接判据（双视频过渡帧 L0=视频A + L1=视频B，L2/L3 均空）：
 * 当 fLastLayer1Layer==2 且仅 cleared=0x2 时（未清 L2），允许继续续接至 effSurfaces[2]！
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_should_retain_ui_l2(
    bool k59_enabled, bool k58_enabled,
    uint32_t retained_layer,
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_cleared,
    bool last_ui_active, uint32_t last_ui_sid, bool last_ui_is_disp_bgra,
    bool s0_is_disp_bgra, bool s1_is_disp_bgra)
{
	if (!k58_enabled) {
		return false;
	}
	if (sid0 == 0u || sid1 == 0u || sid2 != 0u || sid3 != 0u) {
		return false;
	}
	if (!last_ui_active || last_ui_sid == 0u || !last_ui_is_disp_bgra) {
		return false;
	}
	if (last_ui_sid == sid0 || last_ui_sid == sid1) {
		return false;
	}
	if (s0_is_disp_bgra || s1_is_disp_bgra) {
		return false;
	}
	if (!k59_enabled) {
		return (layers_cleared & 6u) == 0u;
	}
	const uint32_t eff_layer = hakios_r955_k59_norm_retained_layer(retained_layer);
	return (layers_cleared & (1u << eff_layer)) == 0u;
}

/* ========================================================================== *
 * K59-D: settle() 保留 UI 守卫（根治滑停 100ms 后裸视频擦空 UI）               *
 * ========================================================================== */

/*
 * 返回值：
 *   HAKIOS_R955_K59_SETTLE_LEGACY  (0) = 原单层 settle 循环
 *   HAKIOS_R955_K59_SETTLE_COMPOSE (1) = 走 composeMultiLayerToNative(..., &settleKeep, *out_use_retained_l1)
 *   HAKIOS_R955_K59_SETTLE_SKIP    (2) = 存在活跃保留 UI 但无法安全合成，跳过 settle 防裸视频覆写
 */
static inline uint32_t HAKIOS_R955_K59_NOFP
hakios_r955_k59_settle_action(
    bool k59_enabled,
    uint32_t swap_layers,
    bool has_native_frame,
    bool retain_l1_needed,
    bool *out_use_retained_l1)
{
	if (out_use_retained_l1 != NULL) {
		*out_use_retained_l1 = false;
	}
	if (!k59_enabled) {
		if ((swap_layers & ~1u) != 0u && has_native_frame) {
			return HAKIOS_R955_K59_SETTLE_COMPOSE;
		}
		return HAKIOS_R955_K59_SETTLE_LEGACY;
	}
	if ((swap_layers & ~1u) != 0u || retain_l1_needed) {
		if (has_native_frame) {
			if (out_use_retained_l1 != NULL) {
				*out_use_retained_l1 = retain_l1_needed;
			}
			return HAKIOS_R955_K59_SETTLE_COMPOSE;
		}
		return HAKIOS_R955_K59_SETTLE_SKIP;
	}
	return HAKIOS_R955_K59_SETTLE_LEGACY;
}

/* ========================================================================== *
 * K59-E: 已消费 HKDP post-fence 重读瞬态 0u 防降级丢失 (slot, gen)            *
 * ========================================================================== */

/*
 * 当已知前景为 HKDP (in_kind in 2..4) 且旧租约已消费，post-fence 重读行 2400 得到 (read_kind, read_slot, read_gen)：
 *   - read_kind in 2..4 && read_gen != 0 && read_slot < 4：若 (slot,gen) 变化则更新至新代，置 *out_updated = true；
 *   - read_kind == 1u：明确降级为真 HK10 (1u)，置 *out_updated = true；
 *   - read_kind == 0u（行 2400 瞬态清零/未落盘，且非 HK10）：
 *       * 若 k59_enabled && (in_hkdp_sids || using_retained_ui)：保持原 HKDP (in_kind, in_slot, in_gen) 不降级，
 *         置 *out_held_zero_tag = true，交由 ReuseFg / 4 槽 / gFuxiFgCache 安全恢复真实 UI；
 *       * 否则回退旧行为降级为 0u。
 */
static inline void HAKIOS_R955_K59_NOFP
hakios_r955_k59_resolve_stale_hkdp_reread(
    bool k59_enabled,
    bool in_hkdp_sids,
    bool using_retained_ui,
    uint8_t in_kind, uint8_t in_slot, uint32_t in_gen,
    uint8_t read_kind, uint8_t read_slot, uint32_t read_gen,
    uint8_t *out_kind, uint8_t *out_slot, uint32_t *out_gen,
    bool *out_updated, bool *out_held_zero_tag)
{
	uint8_t ok = in_kind;
	uint8_t os = in_slot;
	uint32_t og = in_gen;
	bool updated = false;
	bool held = false;

	if (read_kind >= 2u && read_kind <= 4u) {
		if (read_gen != 0u && read_slot < HAKIOS_R955_K59_NUM_SLOTS &&
		    (read_slot != in_slot || read_gen != in_gen)) {
			ok = read_kind;
			os = read_slot;
			og = read_gen;
			updated = true;
		}
	} else if (read_kind == 1u) {
		ok = 1u;
		os = 0u;
		og = 0u;
		updated = true;
	} else {
		if (k59_enabled && (in_hkdp_sids || using_retained_ui)) {
			held = true;
		} else {
			ok = 0u;
			os = 0u;
			og = 0u;
			updated = true;
		}
	}

	if (out_kind != NULL) *out_kind = ok;
	if (out_slot != NULL) *out_slot = os;
	if (out_gen != NULL)  *out_gen = og;
	if (out_updated != NULL) *out_updated = updated;
	if (out_held_zero_tag != NULL) *out_held_zero_tag = held;
}

/* ========================================================================== *
 * K59-F: 4 槽按 sid 选择安全可复用 DMA0 槽（排除 VIG0 占用/租用/写占槽）       *
 * ========================================================================== */

static inline uint32_t HAKIOS_R955_K59_NOFP
hakios_r955_k59_pick_reuse_fg_slot_by_sid(
    bool k59_enabled,
    uint32_t flip_mode, bool stopping, bool dual_ready, bool panel_120,
    uint32_t buf_valid_mask,
    uint32_t write_or_lease_mask,
    uint32_t vig_scan, uint32_t vig_front, uint32_t vig_hold, uint32_t vig_pending,
    uint32_t dual_fg_slot, uint32_t dual_fg_sid, uint32_t dual_fg_gen,
    const uint32_t slot_sids[HAKIOS_R955_K59_NUM_SLOTS],
    const uint32_t slot_gens[HAKIOS_R955_K59_NUM_SLOTS],
    uint32_t req_sid,
    uint32_t *out_gen)
{
	if (out_gen != NULL) {
		*out_gen = 0u;
	}
	if (!k59_enabled || req_sid == 0u || flip_mode == 0u || stopping || !dual_ready || !panel_120) {
		return 0xffffffffu;
	}
	uint32_t vig_mask = 0u;
	if (vig_scan < HAKIOS_R955_K59_NUM_SLOTS)    vig_mask |= (1u << vig_scan);
	if (vig_front < HAKIOS_R955_K59_NUM_SLOTS)   vig_mask |= (1u << vig_front);
	if (vig_hold < HAKIOS_R955_K59_NUM_SLOTS)    vig_mask |= (1u << vig_hold);
	if (vig_pending < HAKIOS_R955_K59_NUM_SLOTS) vig_mask |= (1u << vig_pending);
	const uint32_t forbidden = write_or_lease_mask | vig_mask;

	if (dual_fg_slot < HAKIOS_R955_K59_NUM_SLOTS &&
	    dual_fg_sid == req_sid && dual_fg_gen != 0u &&
	    (buf_valid_mask & (1u << dual_fg_slot)) != 0u &&
	    (forbidden & (1u << dual_fg_slot)) == 0u) {
		if (out_gen != NULL) {
			*out_gen = dual_fg_gen;
		}
		return dual_fg_slot;
	}
	uint32_t best_slot = 0xffffffffu;
	uint32_t best_gen = 0u;
	if (slot_sids != NULL && slot_gens != NULL) {
		for (uint32_t s = 0u; s < HAKIOS_R955_K59_NUM_SLOTS; s++) {
			if (slot_sids[s] != req_sid || slot_gens[s] == 0u) {
				continue;
			}
			if ((buf_valid_mask & (1u << s)) == 0u || (forbidden & (1u << s)) != 0u) {
				continue;
			}
			if (best_slot == 0xffffffffu || (int32_t)(slot_gens[s] - best_gen) > 0) {
				best_slot = s;
				best_gen = slot_gens[s];
			}
		}
	}
	if (best_slot < HAKIOS_R955_K59_NUM_SLOTS && out_gen != NULL) {
		*out_gen = best_gen;
	}
	return best_slot;
}

/* ========================================================================== *
 * K59-G: fbRecPublishDualPipeCached() 实时 DMA0 前景补种 + 禁发裸视频铁闸     *
 *   实锤修复 r955pass2 swipe-5 / r2-douyin / r3-douyin 在硬件双管道直出期间   *
 *   因 gFuxiFgCache miss 或 show() 传入陈旧 fgKind<=1u 导致 mirror 截屏/录屏 *
 *   丢弃整层 UI（含状态栏/浮窗/红心/评论/底栏）输出纯裸视频的漏洞。           *
 * ========================================================================== */

static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_rec_dual_should_reread_fg_tag(bool k59_enabled, uint8_t fg_kind)
{
	return k59_enabled && fg_kind <= 1u;
}

static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_rec_dual_is_hkdp_ui(bool k59_enabled, uint8_t fg_kind, bool sid_was_hkdp)
{
	if (fg_kind >= 2u && fg_kind <= 4u) {
		return true;
	}
	if (k59_enabled && sid_was_hkdp && fg_kind != 1u) {
		return true;
	}
	return false;
}

/*
 * 当硬件双管道存在前景 UI 层且其为 HKDP 空壳面，若缓存与实时 DMA0 均未能取得有效像素：
 *   - k59_enabled == true ：返回 false，严禁把无 UI 裸视频发给截屏/录屏；
 *   - k59_enabled == false：返回 true，回退 r930/r954 旧行为。
 */
static inline bool HAKIOS_R955_K59_NOFP
hakios_r955_k59_rec_dual_should_publish(
    bool k59_enabled,
    bool has_fg_surface,
    bool fg_is_hkdp_ui,
    bool fg_drawn)
{
	if (!k59_enabled) {
		return true;
	}
	if (has_fg_surface && fg_is_hkdp_ui && !fg_drawn) {
		return false;
	}
	return true;
}

/* ========================================================================== *
 * K59-H: fbRecPublishSnapOneShot() 硬件双管 VIG0 + DMA0 实时槽位选择          *
 *   实锤修复 r955pass3/pass4 中 GET /screenshot?mode=mirror (fb_rec_snap=1)   *
 *   在 dualOn==true && fNativeLayer0Valid==false 时直抓纯 VIG0 裸视频的漏洞。  *
 * ========================================================================== */

static inline void HAKIOS_R955_K59_NOFP
hakios_r955_k59_pick_snap_dual_slots(
    bool k59_enabled,
    uint32_t buf_valid_mask,
    uint32_t pending_idx, uint32_t dma_pending_idx,
    uint32_t front_idx, bool dual_on,
    uint32_t dma_front_idx, uint32_t dual_fg_slot,
    uint32_t *out_vig_slot, uint32_t *out_dma_slot)
{
	uint32_t vig = front_idx;
	uint32_t dma = 0xffffffffu;

	if (k59_enabled) {
		const bool has_pending = (pending_idx < HAKIOS_R955_K59_NUM_SLOTS &&
		    (buf_valid_mask & (1u << pending_idx)) != 0u);
		if (has_pending) {
			vig = pending_idx;
			dma = dma_pending_idx;
		} else {
			vig = front_idx;
			if (dual_on) {
				if (dma_front_idx < HAKIOS_R955_K59_NUM_SLOTS && dma_front_idx != vig &&
				    (buf_valid_mask & (1u << dma_front_idx)) != 0u) {
					dma = dma_front_idx;
				} else if (dual_fg_slot < HAKIOS_R955_K59_NUM_SLOTS && dual_fg_slot != vig &&
				    (buf_valid_mask & (1u << dual_fg_slot)) != 0u) {
					dma = dual_fg_slot;
				}
			}
		}
		if (vig >= HAKIOS_R955_K59_NUM_SLOTS || (buf_valid_mask & (1u << vig)) == 0u) {
			vig = 0xffffffffu;
			dma = 0xffffffffu;
		} else if (dma >= HAKIOS_R955_K59_NUM_SLOTS || dma == vig ||
		    (buf_valid_mask & (1u << dma)) == 0u) {
			dma = 0xffffffffu;
		}
	}

	if (out_vig_slot != NULL) *out_vig_slot = vig;
	if (out_dma_slot != NULL) *out_dma_slot = dma;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R955_K59_DOUYIN_UI_V2_H */
