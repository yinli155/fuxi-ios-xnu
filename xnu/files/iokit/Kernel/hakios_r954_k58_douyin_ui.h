#ifndef HAKIOS_R954_K58_DOUYIN_UI_H
#define HAKIOS_R954_K58_DOUYIN_UI_H

/*
 * R954-K58: 抖音滑动丢 UI（红心/评论区/收藏/头像/顶底栏整层消失）深度根治模块
 *
 * 物理根因（post-r954 MiniIOMobileFramebuffer.cpp + r943/r944/r945 真机日志实锤）：
 *   1. K58-A（present() 陈旧 HK10(1u) 漏判实时 HKDP(2..4u)）：
 *      backboardd 双缓冲（sid=1/2）在 SwapEnd(present()) 时行 2400 可能仍残留上一帧 HK10(1u)，
 *      随后异步 Metal worker (az_queue_exec) 租用 DPU 物理槽并写入 HKDP(2..4u)（真实像素在
 *      DPU VRAM 槽，surface->pixels() 为全零/陈旧空壳）。MiniIOSurfaceDrawn() 完工后，
 *      tryComposeDualPipeDpu() / composeMultiLayerToNative() / show() 仅在 kind==0u 时重读行 2400，
 *      导致 kind==1u 直接跳过重读：
 *        - tryComposeDualPipeDpu() 把空壳 pixels() 拷进 DMA0 擦空整层 UI，同时泄漏活跃 GPU 租约 100ms
 *          并触发 2-slot 分配失败（r943/r944/r945 fallbacks=49/101/114）；
 *        - composeMultiLayerToNative() 跳过 HKDP DPU 槽读取，在 L8092 读到 HKDP!=HK10 后误入
 *          fuxiK46ShouldRescuePrescaled()（k46_resc=16/15/63，hw1=0 & wc=1），把全零空壳叠到视频上！
 *   2. K58-B（fuxiK46ShouldRescuePrescaled 误救 HKDP 空壳 + gFuxiPrescaledSids/gFuxiHkdpSids 未互斥）：
 *      r936 M36B 每次发布 HKDP 也会清零哨兵像素 (1100,2420)，且 readSurfaceMagicTag() 见到 HKDP 时
 *      未从 gFuxiPrescaledSids 移除该 sid，fuxiK46ShouldRescuePrescaled() 又未检查行 2400 是否为 HKDP
 *      及 sid 是否在 gFuxiHkdpSids，导致活体 HKDP 空壳反复被误救为 HK10（k46_resc=16/15/63）刷空 UI。
 *   3. K58-C（composeMultiLayerToNative 无标签 HKDP 空壳 + L0 绘制窗口期并发转 HKDP 拦截）：
 *      当 l>=1 为曾经的 HKDP 表面且行 2400 瞬态清零，或在 0.5~3ms L0 视频绘制期间 backboardd 并发把
 *      该表面转为 HKDP 空壳时，禁止裸混 surface->pixels()，优先从活跃 DPU 槽/缓存恢复，无源则安全
 *      *outKeepScreen=true 保屏 1 帧，物理杜绝空壳覆写屏幕。
 *   4. K58-D（3 层滑动 L0=视频A + L1=视频B + L2=UI 保留与截屏导出）：
 *      旧 K52-A 仅从 layer==1 记录 fLastLayer1 且仅在 sid1==0 时续接，3 层滑动时 Video B(L1) 会覆写
 *      fLastLayer1 挤掉真正的 1125x2436 UI(L2)，双视频更新帧（L0+L1 非全屏、L2==0）直接丢 UI。
 *      K58-D 识别顶层全屏显示规格 BGRA 叠加层（L1..L3），在双视频无清除帧续接至 effSurfaces[2]，
 *      并在 publishFbFgSurfaceState() 中导出真实顶层 UI 层。
 *   5. K58-E（settle() 缺省 outKeepScreen 守卫补齐）：
 *      fb_filter=2 触发 settle() 调用 composeMultiLayerToNative() 时未传 outKeepScreen，导致已消费
 *      HKDP 前景被跳过而刷出裸视频。
 *
 * 约束遵守：
 *   - 100% 保留 K51/K52/K57 与 120Hz 硬件双管道零掉帧（绝不引入全屏 CPU 拷贝回退）；
 *   - 0 B 默认 boot-args，独立逃生阀 `fuxi_dpu_r954_k58=0`；
 *   - 纯整数 0-FP/SIMD，栈帧 <= 384 B，纯 LF（CR=0）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R954_K58_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R954_K58_NOFP
#endif

#define HAKIOS_R954_K58_SWAP_LAYERS     4u
#define HAKIOS_R954_K58_HKDP_MAGIC      0x484B4450u /* "HKDP" */
#define HAKIOS_R954_K58_HK10_MAGIC      0x484B3130u /* "HK10" */
#define HAKIOS_R954_K58_HKDP_FLAG_MASK  0xFFFFFFCCu
#define HAKIOS_R954_K58_HKDP_FLAG_VAL   0xA740D000u
#define HAKIOS_R954_K58_HK10_FLAG_VAL   0xA7401080u

/* ========================================================================== *
 * K58-A: Post-Fence 权威魔数重读与 stale HK10(1u) -> live HKDP(2..4u) 升级   *
 * ========================================================================== */

/*
 * 判定在 GPU fence (MiniIOSurfaceDrawn) 完成后是否应重读行 2400 魔数：
 *   - k58_enabled == true ：cur_kind <= 1u（含 0u 与 present() 阶段锁存的陈旧 1u HK10）一律重读；
 *   - k58_enabled == false：回退原行为（仅 cur_kind == 0u 重读）。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_should_reread_tag_post_fence(bool k58_enabled, uint8_t cur_kind)
{
	if (!k58_enabled) {
		return cur_kind == 0u;
	}
	return cur_kind <= 1u;
}

/*
 * 将 present() 锁存的 (in_kind, in_slot, in_gen) 与 post-fence 重读到的
 * (read_kind, read_slot, read_gen) 合并为权威状态：
 *   - 当 k58_enabled 且 in_kind <= 1u 时，权威结果严格以 post-fence 重读为准：
 *       * 若重读为 HKDP (2..4u 且 read_gen != 0 && read_slot < 4u)：立即升级为 HKDP，
 *         且若原 in_kind == 1u 置 *out_upgraded_from_hk10 = true（命中核心根因计数）；
 *       * 若重读为 HK10 (1u)：保持/升级为 1u；
 *       * 若重读为 0u：降级为 0u（行 2400 已不再是有效 HK10，防误当 HK10 盲拷）。
 *   - 当 in_kind >= 2u 时（原已为 HKDP）：不覆盖，保留既有 r880 闭环① 租约校验逻辑。
 */
static inline void HAKIOS_R954_K58_NOFP
hakios_r954_k58_resolve_post_fence_tag(
    bool k58_enabled,
    uint8_t in_kind, uint8_t in_slot, uint32_t in_gen,
    uint8_t read_kind, uint8_t read_slot, uint32_t read_gen,
    uint8_t *out_kind, uint8_t *out_slot, uint32_t *out_gen,
    bool *out_upgraded_from_hk10)
{
	if (out_upgraded_from_hk10 != NULL) {
		*out_upgraded_from_hk10 = false;
	}
	if (in_kind >= 2u) {
		if (out_kind != NULL) *out_kind = in_kind;
		if (out_slot != NULL) *out_slot = in_slot;
		if (out_gen != NULL)  *out_gen = in_gen;
		return;
	}
	if (!k58_enabled) {
		if (in_kind == 0u) {
			if (out_kind != NULL) *out_kind = read_kind;
			if (out_slot != NULL) *out_slot = read_slot;
			if (out_gen != NULL)  *out_gen = read_gen;
		} else {
			if (out_kind != NULL) *out_kind = in_kind;
			if (out_slot != NULL) *out_slot = in_slot;
			if (out_gen != NULL)  *out_gen = in_gen;
		}
		return;
	}
	if (read_kind >= 2u && read_kind <= 4u && read_slot < 4u && read_gen != 0u) {
		if (out_kind != NULL) *out_kind = read_kind;
		if (out_slot != NULL) *out_slot = read_slot;
		if (out_gen != NULL)  *out_gen = read_gen;
		if (in_kind == 1u && out_upgraded_from_hk10 != NULL) {
			*out_upgraded_from_hk10 = true;
		}
		return;
	}
	if (read_kind == 1u) {
		if (out_kind != NULL) *out_kind = 1u;
		if (out_slot != NULL) *out_slot = 0u;
		if (out_gen != NULL)  *out_gen = 0u;
		return;
	}
	if (out_kind != NULL) *out_kind = 0u;
	if (out_slot != NULL) *out_slot = 0u;
	if (out_gen != NULL)  *out_gen = 0u;
}

/* ========================================================================== *
 * K58-B: HKDP/HK10 SID 严格互斥与 fuxiK46ShouldRescuePrescaled 空壳铁闸       *
 * ========================================================================== */

static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_tag_words_is_hkdp(const uint32_t tag[5])
{
	if (tag == NULL) {
		return false;
	}
	return tag[0] == HAKIOS_R954_K58_HKDP_MAGIC &&
	       tag[1] == 1080u &&
	       tag[2] == 2400u &&
	       (tag[3] & HAKIOS_R954_K58_HKDP_FLAG_MASK) == HAKIOS_R954_K58_HKDP_FLAG_VAL &&
	       tag[4] != 0u;
}

static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_tag_words_is_hk10(const uint32_t tag[5])
{
	if (tag == NULL) {
		return false;
	}
	return tag[0] == HAKIOS_R954_K58_HK10_MAGIC &&
	       tag[1] == 1080u &&
	       tag[2] == 2400u &&
	       tag[3] == HAKIOS_R954_K58_HK10_FLAG_VAL;
}

/*
 * 当 readSurfaceMagicTag() 读到 HKDP 时，是否应从 gFuxiPrescaledSids 互斥移除该 sid，
 * 避免同一 sid (backboardd sid=1/2) 在 HK10 -> HKDP 切换后被 K46A 误当作 HK10 救援。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_should_remove_prescaled_on_hkdp(bool k58_enabled)
{
	return k58_enabled;
}

/*
 * K46A 哨兵救援前的前置铁闸（拦截 HKDP 空壳误救，100% 保留真 HK10 零 45px 黑边）：
 *   - 若 row 2400 明确为 HKDP 魔数：严禁救援（返回 false，*out_rejected = true）；
 *   - 若 sid 当前在 gFuxiHkdpSids（最近一次确认为 HKDP）且 row 2400 非 HK10：严禁救援（返回 false，*out_rejected = true）；
 *   - 若为真 HK10 历史表面（sid 在 gFuxiPrescaledSids、不在 gFuxiHkdpSids、row 2400 非 HKDP）：允许救援。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_allow_prescale_rescue(
    bool k58_enabled,
    bool in_prescaled_sids,
    bool in_hkdp_sids,
    bool row2400_is_hkdp,
    bool row2400_is_hk10,
    bool sentinel_zero,
    bool *out_rejected_hkdp)
{
	if (out_rejected_hkdp != NULL) {
		*out_rejected_hkdp = false;
	}
	if (!k58_enabled) {
		return in_prescaled_sids && sentinel_zero;
	}
	if (row2400_is_hkdp) {
		if (out_rejected_hkdp != NULL) {
			*out_rejected_hkdp = true;
		}
		return false;
	}
	if (row2400_is_hk10) {
		return true;
	}
	if (in_hkdp_sids) {
		if (out_rejected_hkdp != NULL) {
			*out_rejected_hkdp = true;
		}
		return false;
	}
	return in_prescaled_sids && sentinel_zero;
}

/* ========================================================================== *
 * K58-C: composeMultiLayerToNative 无标签 HKDP 空壳与 L0 期间并发转 HKDP 防护 *
 * ========================================================================== */

/*
 * 判断一个前景层（l >= 1, 全屏显示规格 BGRA, dk == 0u）是否为历史 HKDP 空壳：
 * 若 sid 位于 gFuxiHkdpSids，说明 backboardd 最近对该表面走的是 HKDP（像素在 DPU VRAM，
 * pixels() 为全零透明空壳），严禁直接裸混 pixels()，必须先走 DPU 槽/缓存恢复或保屏。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_is_untagged_hkdp_shell(
    bool k58_enabled,
    uint32_t layer_idx,
    uint8_t dk,
    uint32_t sid,
    bool is_display_bgra,
    bool in_hkdp_sids)
{
	if (!k58_enabled || layer_idx == 0u || dk != 0u || sid == 0u || !is_display_bgra) {
		return false;
	}
	return in_hkdp_sids;
}

/*
 * L0 绘制完成、即将叠加前景层（snapshot==NULL）前的并发 HKDP 检测决策：
 *   0 = 正常继续绘制（非 HKDP）
 *   1 = 检测到行 2400 已被并发改写为 HKDP，必须尝试从 DPU 槽/缓存恢复，失败则保屏（严禁裸混 pixels()）
 */
static inline uint32_t HAKIOS_R954_K58_NOFP
hakios_r954_k58_check_mid_draw_hkdp(
    bool k58_enabled,
    bool already_has_hkdp_buf,
    bool is_display_bgra,
    bool row2400_is_hkdp)
{
	if (!k58_enabled || already_has_hkdp_buf || !is_display_bgra) {
		return 0u;
	}
	return row2400_is_hkdp ? 1u : 0u;
}

/* ========================================================================== *
 * K58-D: 3 层滑动（L0=视频A + L1=视频B + L2=UI）顶层 UI 识别与保留状态机      *
 * ========================================================================== */

/*
 * 从当前帧的 1..3 层中选出最顶层有效 UI 叠加层索引（用于 recordRetainedLayer1 与截屏导出）：
 *   1. 优先从高到低 (3 -> 2 -> 1) 寻找全屏显示规格 (disp_w x disp_h) 的 BGRA 叠加层；
 *      这样在 L0=视频A、L1=视频B、L2=UI(1125x2436 BGRA) 时，精准锁定 L2 绝不被 Video B 覆盖！
 *   2. 若无全屏显示规格 BGRA 叠加层，且仅 layer 1 存在 BGRA（L2/L3 均空），退回 layer 1（兼容 K52-A）；
 *   3. 否则返回 0xffffffffu（不记录，防止把局部视频层误记为 UI）。
 */
static inline uint32_t HAKIOS_R954_K58_NOFP
hakios_r954_k58_pick_ui_overlay_layer(
    bool k58_enabled,
    const bool present[HAKIOS_R954_K58_SWAP_LAYERS],
    const bool is_bgra[HAKIOS_R954_K58_SWAP_LAYERS],
    const uint32_t surf_w[HAKIOS_R954_K58_SWAP_LAYERS],
    const uint32_t surf_h[HAKIOS_R954_K58_SWAP_LAYERS],
    uint32_t disp_w, uint32_t disp_h)
{
	if (present == NULL || is_bgra == NULL || surf_w == NULL || surf_h == NULL) {
		return 0xffffffffu;
	}
	if (!k58_enabled) {
		return (present[1] && is_bgra[1]) ? 1u : 0xffffffffu;
	}
	if (disp_w != 0u && disp_h != 0u) {
		for (uint32_t l = HAKIOS_R954_K58_SWAP_LAYERS - 1u; l >= 1u; l--) {
			if (present[l] && is_bgra[l] && surf_w[l] == disp_w && surf_h[l] == disp_h) {
				return l;
			}
		}
	}
	if (present[1] && is_bgra[1] && !present[2] && !present[3]) {
		return 1u;
	}
	return 0xffffffffu;
}

/*
 * 判断双视频滑动帧（L0=视频A + L1=视频B，两者皆非全屏显示规格 BGRA，且 L2/L3 均未提交）
 * 是否应将保留的顶层 UI（fLastLayer1）无缝续接至 effSurfaces[2]：
 *   - k58_enabled == true；
 *   - sid0 != 0 && sid1 != 0 && sid2 == 0 && sid3 == 0；
 *   - (layers_cleared & 6u) == 0u（既未清 layer 1 也未清 layer 2）；
 *   - last_ui_active && last_ui_sid != 0 && last_ui_sid != sid0 && last_ui_sid != sid1；
 *   - last_ui_is_display_bgra == true（严格限定只续接全屏显示规格 UI 叠加层，绝不续接视频）；
 *   - s0 与 s1 都不是全屏显示规格 BGRA（确认当前帧为双视频滑动过渡帧）。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_should_retain_l2_overlay(
    bool k58_enabled,
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_cleared,
    bool last_ui_active, uint32_t last_ui_sid, bool last_ui_is_display_bgra,
    bool s0_is_disp_bgra, bool s1_is_disp_bgra)
{
	if (!k58_enabled) {
		return false;
	}
	if (sid0 == 0u || sid1 == 0u || sid2 != 0u || sid3 != 0u) {
		return false;
	}
	if ((layers_cleared & 6u) != 0u) {
		return false;
	}
	if (!last_ui_active || last_ui_sid == 0u || !last_ui_is_display_bgra) {
		return false;
	}
	if (last_ui_sid == sid0 || last_ui_sid == sid1) {
		return false;
	}
	if (s0_is_disp_bgra || s1_is_disp_bgra) {
		return false;
	}
	return true;
}

/*
 * 升级 K52-A 清理判据以覆盖 L2 保留源：
 * 若上次保留的 UI 来自 layer >= 2 且本帧 (layers_cleared & (1u << retained_layer)) != 0，
 * 则立即清除保留 UI，严防幽灵残留。
 */
static inline bool HAKIOS_R954_K58_NOFP
hakios_r954_k58_should_clear_retained_for_layer(
    bool k58_enabled,
    uint32_t retained_layer,
    uint32_t layers_cleared)
{
	if (!k58_enabled || retained_layer < 2u || retained_layer >= HAKIOS_R954_K58_SWAP_LAYERS) {
		return false;
	}
	return (layers_cleared & (1u << retained_layer)) != 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R954_K58_DOUYIN_UI_H */
