#ifndef HAKIOS_R943_K52_DOUYIN_UI_SS_H
#define HAKIOS_R943_K52_DOUYIN_UI_SS_H

/*
 * R943-K52: 抖音上滑丢红心/评论区 UI 根治 + 双管道前景状态 sysctl 导出 + 截屏防撕裂加固
 *
 * 物理根因（实机日志 + post-r940 MiniIOMobileFramebuffer.cpp 实锤）：
 *   1. K52-A（L0 单层更新丢弃保留前景 L1）：
 *      抖音播放/上滑切新视频时，CoreAnimation 经常发出仅更新底层视频 L0（surfaces[0]!=null,
 *      surfaces[1]==null, cleared==0，即未清除 layer 1）的帧。旧代码仅对 L0 做了对称保留
 *      (hasRetainedLayer0/fLastLayer0)，完全未保留 L1，导致 tryComposeDualPipeDpu() 直接退回、
 *      composeMultiLayerToNative() 跳过 L1、blitNativeFrame() 关掉 DMA0 双管道并刷上裸视频，
 *      整层红心/点赞/评论区 UI 从屏幕彻底消失。
 *   2. K52-B（!needWriteBg && fuxiDpuDualOn 无校验跳过前景切换）：
 *      tryComposeDualPipeDpu() 遇到已消费 HKDP 前景且 !needWriteBg 时无条件 fuxiDpuDirectSkipped
 *      直接 return true，未验证硬件 DMA0 当前扫屏槽是否正是本帧请求的 (fgSlot, fgGen, sid1)，
 *      导致上滑切换新视频或弹出评论区时 DMA0 停留在旧/空过渡 UI 槽上。
 *   3. K52-C（HKDP 空壳污染 gFuxiPrescaledSids 引发全透明刷入 DMA0）：
 *      readSurfaceMagicTag() 把 HKDP 也记入 gFuxiPrescaledSids，而 HKDP 表面 pixels() 0..2399 行
 *      全为 0x00000000（含哨兵像素 (1100,2420)==0），瞬态 tag 未刷新时被误判为 HK10 并拷入
 *      DMA0，把整层 UI 刷成全透明；同时非直扫路径在 fgKind 属于 HKDP 且无缓存时严禁裸拷空壳。
 *   4. K52-D（4 槽物理 FG 槽按 sid 兜底读锁）：
 *      上滑切视频/评论区 3 层回退 composeMultiLayerToNative() 时，若原 (slot, gen) 已被换代，
 *      优先在 4 槽元数据表与 live DMA0 中按同 sid 寻找最新完好物理槽，将 k51_keep 压向 0。
 *   5. K52-E（双管道前景叠加层只读 sysctl + fbDirectSnapOneShot 锁槽加固）：
 *      导出只读无锁 seqlock sysctl `kern.hakios.fb_fg_surface`（struct hakios_fb_fg_surface_v1），
 *      精准通告用户态当前双管道/多图层状态、bg_sid/fg_sid、尺寸、像素格式、目的矩形与 HKDP 标志；
 *      同时 fbDirectSnapOneShot() 拷贝 VIG0/DMA0 前在 fuxiPanelLock 下置位 CpuWriteMask 防 GPU 抢槽。
 *
 * 约束遵守：
 *   - 100% 保留 R940-K51 及全部历史补丁；
 *   - 0 B 默认 boot-args，逃生阀 `fuxi_dpu_r943_k52=0`；
 *   - 纯整数 0-FP/SIMD，栈帧 <= 384 B，纯 LF（CR=0）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__aarch64__) && defined(__clang__)
#define HAKIOS_R943_K52_NOFP __attribute__((target("no-fp-armv8,no-neon")))
#else
#define HAKIOS_R943_K52_NOFP
#endif

#define HAKIOS_R943_DPU_NUM_SLOTS       4u
#define HAKIOS_R943_HKDP_SID_CAP        16u

/* ========================================================================== *
 * K52-E: 内核 <-> SpringBoard 共享 ABI（kern.hakios.fb_fg_surface）           *
 * ========================================================================== */

#define HAKIOS_FB_FG_SURFACE_MAGIC      0x484B4647u /* 'HKFG' */
#define HAKIOS_FB_FG_SURFACE_VERSION    1u

#define HAKIOS_FB_FG_FLAG_DUAL_ACTIVE   (1u << 0) /* 硬件双管道 DMA0 激活中 */
#define HAKIOS_FB_FG_FLAG_MULTI_LAYER   (1u << 1) /* 当前帧为多图层输出（含硬件双管道或软件合成） */
#define HAKIOS_FB_FG_FLAG_FG_IS_HKDP    (1u << 2) /* 前景 L1 为 HKDP 空壳（真实像素在 DPU VRAM） */
#define HAKIOS_FB_FG_FLAG_BG_IS_YUV     (1u << 3) /* 底层 L0 为 NV12/P010/HDR 非 BGRA 格式 */
#define HAKIOS_FB_FG_FLAG_BG_IS_HKDP    (1u << 4) /* 底层 L0 为 HKDP 空壳 */
#define HAKIOS_FB_FG_FLAG_RETAINED_L1   (1u << 5) /* 前景 L1 由 K52-A 保留态续接 */

typedef struct hakios_fb_fg_surface_v1 {
	uint32_t magic;       /* HAKIOS_FB_FG_SURFACE_MAGIC */
	uint32_t version;     /* HAKIOS_FB_FG_SURFACE_VERSION */
	uint32_t flags;       /* HAKIOS_FB_FG_FLAG_* 位图 */
	uint32_t dual_active; /* 1=硬件双管道活跃，0=单管道 */
	uint32_t layer_count; /* 当前帧有效图层数（1..4） */
	uint32_t bg_sid;      /* 底层 L0 IOSurface ID */
	uint32_t fg_sid;      /* 前景 L1 IOSurface ID（单层为 0） */
	uint32_t panel_w;     /* 物理面板宽（1080） */
	uint32_t panel_h;     /* 物理面板高（2400） */
	uint32_t disp_w;      /* 逻辑显示宽（1125） */
	uint32_t disp_h;      /* 逻辑显示高（2436） */
	uint32_t bg_w;        /* L0 表面像素宽 */
	uint32_t bg_h;        /* L0 表面像素高 */
	uint32_t bg_fourcc;   /* L0 像素格式 fourcc */
	uint32_t fg_w;        /* L1 表面像素宽 */
	uint32_t fg_h;        /* L1 表面像素高 */
	uint32_t fg_fourcc;   /* L1 像素格式 fourcc */
	int32_t  bg_dst[4];   /* L0 目的矩形 (x, y, w, h) */
	int32_t  fg_dst[4];   /* L1 目的矩形 (x, y, w, h) */
	uint32_t scale_x100;  /* 逻辑倍率 * 100（如 300 表示 3.0x） */
	uint32_t rotation;    /* 扫描旋转角（0/90/180/270） */
	uint32_t reserved;    /* 显式对齐保留位，保证 64-bit 零填充洞 */
	uint64_t frame_seq;   /* 单调递增帧序号 */
} hakios_fb_fg_surface_v1_t;

typedef struct hakios_fb_fg_seqlock {
	uint32_t seq;
	hakios_fb_fg_surface_v1_t state;
} hakios_fb_fg_seqlock_t;

static inline void HAKIOS_R943_K52_NOFP
hakios_r943_fb_fg_seqlock_write(hakios_fb_fg_seqlock_t *sl, const hakios_fb_fg_surface_v1_t *in)
{
	if (sl == NULL || in == NULL) {
		return;
	}
	uint32_t s = __atomic_load_n(&sl->seq, __ATOMIC_RELAXED);
	__atomic_store_n(&sl->seq, s + 1u, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_ACQ_REL);
	sl->state = *in;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&sl->seq, s + 2u, __ATOMIC_RELEASE);
}

static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_fb_fg_seqlock_read(const hakios_fb_fg_seqlock_t *sl, hakios_fb_fg_surface_v1_t *out)
{
	if (sl == NULL || out == NULL) {
		return false;
	}
	for (uint32_t retry = 0u; retry < 4u; retry++) {
		const uint32_t s0 = __atomic_load_n(&sl->seq, __ATOMIC_ACQUIRE);
		if ((s0 & 1u) != 0u) {
			continue;
		}
		hakios_fb_fg_surface_v1_t tmp = sl->state;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		const uint32_t s1 = __atomic_load_n(&sl->seq, __ATOMIC_ACQUIRE);
		if (s0 == s1) {
			*out = tmp;
			return true;
		}
	}
	return false;
}

/* ========================================================================== *
 * K52-A: 保留前景 L1（fLastLayer1）状态判据                                   *
 * ========================================================================== */

/*
 * 判断 L0 是否属于 backboardd 全屏合成面（1125x2436 BGRA）：
 * 抖音/B 站等视频底层（1145x2187 / 1231x2187 / 1080x1920 / NV12 / P010）必然返回 false；
 * 回到桌面、切换多任务或单层全屏合成（1125x2436 BGRA）返回 true。
 */
static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_k52_is_fullscreen_composite_bg(bool s0_is_bgra,
    uint32_t s0_w, uint32_t s0_h, uint32_t disp_w, uint32_t disp_h)
{
	return s0_is_bgra && disp_w != 0u && disp_h != 0u &&
	       s0_w == disp_w && s0_h == disp_h;
}

/*
 * 判断本帧是否必须清除已保留的 L1（严防退出视频/回主屏时残留幽灵 UI）：
 *   1) cleared & 2u != 0（显式清除 layer 1）
 *   2) 仅 L0 存在且 L0 是全屏 1125x2436 BGRA 合成面（backboardd 已切回单层全屏）
 *   3) 全层清空黑屏（sid0..3 全 0 且 set & 1u != 0）
 */
static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_k52_should_clear_retained_layer1(
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_set, uint32_t layers_cleared,
    bool s0_is_bgra, uint32_t s0_w, uint32_t s0_h,
    uint32_t disp_w, uint32_t disp_h)
{
	if ((layers_cleared & 2u) != 0u) {
		return true;
	}
	if (sid0 == 0u && sid1 == 0u && sid2 == 0u && sid3 == 0u && (layers_set & 1u) != 0u) {
		return true;
	}
	if (sid0 != 0u && sid1 == 0u && sid2 == 0u && sid3 == 0u &&
	    hakios_r943_k52_is_fullscreen_composite_bg(s0_is_bgra, s0_w, s0_h, disp_w, disp_h)) {
		return true;
	}
	return false;
}

/*
 * 判断本帧（仅提交 L0 视频更新，未提交 L1 且未清除 L1）是否应续接保留的 L1 红心/评论区 UI：
 *   - k52_enabled 为真；
 *   - 仅 L0 非空（sid0 != 0, sid1 == 0, sid2 == 0, sid3 == 0）；
 *   - (layers_cleared & 2u) == 0；
 *   - 存在有效未别名的保留前景（last_l1_active && last_l1_sid != 0 && last_l1_sid != sid0）；
 *   - L0 不是 1125x2436 全屏 BGRA 合成面（即 L0 确为视频/底层内容面）。
 */
static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_k52_should_retain_layer1(
    bool k52_enabled,
    uint32_t sid0, uint32_t sid1, uint32_t sid2, uint32_t sid3,
    uint32_t layers_cleared,
    bool last_l1_active, uint32_t last_l1_sid,
    bool s0_is_bgra, uint32_t s0_w, uint32_t s0_h,
    uint32_t disp_w, uint32_t disp_h)
{
	if (!k52_enabled || sid0 == 0u || sid1 != 0u || sid2 != 0u || sid3 != 0u) {
		return false;
	}
	if ((layers_cleared & 2u) != 0u) {
		return false;
	}
	if (!last_l1_active || last_l1_sid == 0u || last_l1_sid == sid0) {
		return false;
	}
	if (hakios_r943_k52_is_fullscreen_composite_bg(s0_is_bgra, s0_w, s0_h, disp_w, disp_h)) {
		return false;
	}
	return true;
}

/* ========================================================================== *
 * K52-B: 双管道静态同帧跳过精确校验（杜绝 DMA0 卡在旧/空 UI 槽）                *
 * ========================================================================== */

/*
 * 仅当硬件双管道 DMA0 确确实实正在显示或即将翻上同一个 (req_slot, req_gen, req_sid)
 * 且没有其它待翻页 DMA0 槽时，才允许在 !needWriteBg 下跳过翻页。
 */
static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_k52_can_skip_dual_fg_same(
    bool k52_enabled,
    bool dual_on,
    uint32_t dual_fg_slot, uint32_t dual_fg_gen, uint32_t dual_fg_sid,
    uint32_t dma_front, uint32_t dma_pending,
    uint32_t req_slot, uint32_t req_gen, uint32_t req_sid)
{
	if (!dual_on) {
		return false;
	}
	if (!k52_enabled) {
		return true;
	}
	if (req_slot >= HAKIOS_R943_DPU_NUM_SLOTS || req_gen == 0u || req_sid == 0u) {
		return false;
	}
	if (dual_fg_slot != req_slot || dual_fg_gen != req_gen || dual_fg_sid != req_sid) {
		return false;
	}
	if (dma_pending < HAKIOS_R943_DPU_NUM_SLOTS) {
		return dma_pending == req_slot;
	}
	return dma_front == req_slot;
}

/* ========================================================================== *
 * K52-C: 彻底隔离 HKDP 空壳与 HK10 预缩放表面（防全零透明空壳刷入 DMA0）        *
 * ========================================================================== */

static inline void HAKIOS_R943_K52_NOFP
hakios_r943_sid16_remove(uint32_t sids[HAKIOS_R943_HKDP_SID_CAP], uint32_t sid)
{
	if (sids == NULL || sid == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < HAKIOS_R943_HKDP_SID_CAP; i++) {
		if (__atomic_load_n(&sids[i], __ATOMIC_RELAXED) == sid) {
			__atomic_store_n(&sids[i], 0u, __ATOMIC_RELEASE);
		}
	}
}

/*
 * 决定 readSurfaceMagicTag() 是否应将 sid 写入 HK10 预缩放保护表（gFuxiPrescaledSids）：
 *   - k52_enabled == true ：仅 HK10 (tag_kind == 1) 写入；HKDP (tag_kind 2..4) 严禁写入！
 *   - k52_enabled == false：回退 r930 原行为（HK10 与 HKDP 均写入）。
 */
static inline bool HAKIOS_R943_K52_NOFP
hakios_r943_k52_should_note_prescaled_sid(bool k52_enabled, uint8_t tag_kind)
{
	if (!k52_enabled) {
		return tag_kind >= 1u && tag_kind <= 4u;
	}
	return tag_kind == 1u;
}

/*
 * 非直扫 (!fgDirect) 前景上传模式选择（升级 r930 K46A）：
 *   0 = 常规 drawLayer（非预缩放表面）
 *   1 = 1:1 拷 s1->pixels()（仅真 HK10 或真 HK10 哨兵救援）
 *   2 = 1:1 拷 Cached gFuxiFgCache（HKDP 命中缓存）
 *   3 = 中止直拷（HKDP 空壳且无缓存：严禁拷全零空壳覆盖 DMA0，必须回退安全合成/保屏！）
 */
static inline uint32_t HAKIOS_R943_K52_NOFP
hakios_r943_k52_dual_nondirect_fg_mode(
    bool k52_enabled, bool guard_enabled, bool fg_exact_full,
    uint8_t fg_kind, bool tag_hk10_ok, bool sentinel_rescue_ok,
    bool has_cached_fg, bool sid_was_hkdp)
{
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

/* ========================================================================== *
 * K52-D: 4 槽物理 FG 槽按同 sid 兜底选取最新完好代号（压低 k51_keep -> 0）      *
 * ========================================================================== */

/*
 * 当精确 (req_slot, req_gen) 物理槽已被覆写时，在 4 槽中按同 req_sid 寻找最近一代
 * 且未被写入/租用的完好物理 FG 槽（返回 0..3，找不到返回 0xffffffffu）。
 */
static inline uint32_t HAKIOS_R943_K52_NOFP
hakios_r943_k52_find_best_live_fg_slot_by_sid(
    bool k52_enabled,
    uint32_t flip_mode, bool stopping, bool dual_ready, bool panel_120,
    uint32_t write_or_lease_mask,
    uint32_t buf_valid_mask,
    uint32_t dual_fg_slot, uint32_t dual_fg_sid, uint32_t dual_fg_gen,
    const uint32_t slot_sids[HAKIOS_R943_DPU_NUM_SLOTS],
    const uint32_t slot_gens[HAKIOS_R943_DPU_NUM_SLOTS],
    uint32_t req_sid,
    uint32_t *out_gen)
{
	if (out_gen != NULL) {
		*out_gen = 0u;
	}
	if (!k52_enabled || req_sid == 0u || flip_mode == 0u || stopping || !dual_ready || !panel_120) {
		return 0xffffffffu;
	}
	/* 1. 优先命中当前 live dual_fg_slot（正在 DMA0 显示的同 sid 最新前景） */
	if (dual_fg_slot < HAKIOS_R943_DPU_NUM_SLOTS &&
	    dual_fg_sid == req_sid && dual_fg_gen != 0u &&
	    (buf_valid_mask & (1u << dual_fg_slot)) != 0u &&
	    (write_or_lease_mask & (1u << dual_fg_slot)) == 0u) {
		if (out_gen != NULL) {
			*out_gen = dual_fg_gen;
		}
		return dual_fg_slot;
	}
	/* 2. 在 4 槽表中找同 req_sid 且未被占用的最大代号（按无符号环绕差判新旧） */
	uint32_t best_slot = 0xffffffffu;
	uint32_t best_gen = 0u;
	if (slot_sids != NULL && slot_gens != NULL) {
		for (uint32_t s = 0u; s < HAKIOS_R943_DPU_NUM_SLOTS; s++) {
			if (slot_sids[s] != req_sid || slot_gens[s] == 0u) {
				continue;
			}
			if ((buf_valid_mask & (1u << s)) == 0u ||
			    (write_or_lease_mask & (1u << s)) != 0u) {
				continue;
			}
			if (best_slot == 0xffffffffu || (int32_t)(slot_gens[s] - best_gen) > 0) {
				best_slot = s;
				best_gen = slot_gens[s];
			}
		}
	}
	if (best_slot < HAKIOS_R943_DPU_NUM_SLOTS && out_gen != NULL) {
		*out_gen = best_gen;
	}
	return best_slot;
}

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_R943_K52_DOUYIN_UI_SS_H */
