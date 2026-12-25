/*
 * AdrenoZero-Metal M4 A740 Gen2 (0x43050a01) 片上 GMEM 分箱渲染引擎 (az_pm4_a740_gmem.c)
 *
 * 100% 洁净室 MIT 纯 C 实现，直接依据 Adreno Gen7 A740 硬件规范：
 *   - 2 MiB 片上 GMEM 分块规划（96x32 / 192x32 对齐、24576 B 块对齐、蛇形遍历）；
 *   - 单次 Capture + 重放架构：RenderPass Draw 与 Upload Ring 分配只执行一次，零爆环风险；
 *   - RB_BLIT 片上清屏/加载 (`BLIT_EVENT_CLEAR` / `BLIT_EVENT_LOAD`)；
 *   - 混合回写策略：`16x4` 对齐 Tile 走硬件 `BLIT_EVENT_STORE`，非对齐画布（如 1080x2400 右边缘）
 *     无缝切换 R2D `TILE6_2` `store_cp_blit` 裁剪写回线性内存，杜绝行跨度越界与色彩通道错位；
 *   - 完整支持 MRT0..7、Depth16/24S8/32F/32FS8 独立 Stencil 平面及跨批 flush 自动状态重入。
 */
#include "az_a740_3d_regs.h"
#include "az_pm4_hooks.h"
#include "az_a740_vsc.h"

#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AZ_GMEM_MAX_TRACKED_BOS   2048u
#define AZ_GMEM_STACK_TRACKED_BOS 512u
#define AZ_A740_CCU_SYSMEM 0xc0000000u
#define AZ_A740_CCU_GMEM   0x7a600004u

static inline void
az_emit32(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(reg, 1u));
	az_cmd_emit_dw(gpu, val);
}

typedef struct az_gmem_plan {
	uint32_t fb_w;
	uint32_t fb_h;
	uint32_t tile_w;
	uint32_t tile_h;
	uint32_t nx;
	uint32_t ny;
	uint32_t used_gmem_bytes;

	uint32_t color_gmem_off[AZ_MAX_COLOR_ATTACHMENTS];
	uint32_t depth_gmem_off;
	uint32_t stencil_gmem_off;

	bool     has_depth;
	bool     has_separate_stencil;
	az_tex_t *stencil_tex;
	uint32_t stencil_slice;
	uint32_t stencil_level;
	uint32_t stencil_load_action;
	uint32_t stencil_store_action;
	uint8_t  stencil_clear_val;
} az_gmem_plan_t;

static inline uint32_t
az_gmem_align_up(uint32_t v, uint32_t a)
{
	/* A740 tile_align_w 为非 2 次幂 96/192，严禁使用 ~(a-1) 位掩码，必须整除向上取整 */
	return (a > 1u) ? (((v + a - 1u) / a) * a) : v;
}

static inline uint32_t
az_gmem_msaa_code(uint32_t samples)
{
	if (samples >= 8u) return 3u;
	if (samples >= 4u) return 2u;
	if (samples >= 2u) return 1u;
	return 0u;
}

static bool
az_gmem_add_plane(uint32_t pixels, uint32_t cpp, uint32_t samples,
    uint32_t budget, uint32_t *used)
{
	const uint64_t raw = (uint64_t)pixels * cpp * samples;
	const uint64_t blk = AZ_A740_GMEM_BLOCK_ALIGN;
	const uint64_t end = *used + ((raw + blk - 1u) / blk) * blk;
	if (end > budget) return false;
	*used = (uint32_t)end;
	return true;
}

static inline uint32_t
az_gmem_att_samples(const az_cmd_begin_render_pass_t *rp, const az_tex_t *t)
{
	uint32_t s = (rp != NULL && rp->sample_count > 1u) ? rp->sample_count : 1u;
	if (t != NULL && t->desc.sample_count > s) {
		s = t->desc.sample_count;
	}
	return s;
}

static uint32_t
az_gmem_usable_bytes(const az_gpu_t *gpu)
{
	if (gpu != NULL && gpu->gmem_size > 0ULL && gpu->gmem_size < (uint64_t)AZ_A740_GMEM_TOTAL_BYTES) {
		const uint64_t reserve = 48ULL * 1024ULL;
		if (gpu->gmem_size > reserve + AZ_A740_GMEM_BLOCK_ALIGN) {
			return (uint32_t)(((gpu->gmem_size - reserve) / AZ_A740_GMEM_BLOCK_ALIGN) *
			    AZ_A740_GMEM_BLOCK_ALIGN);
		}
	}
	return AZ_A740_GMEM_USABLE_BYTES;
}

static bool
az_gmem_fit_offsets(uint32_t pixels, uint32_t max_bytes, const az_cmd_begin_render_pass_t *rp,
    const az_gmem_plan_t *meta, uint32_t *out_color_offs, uint32_t *out_depth_off,
    uint32_t *out_stencil_off, uint32_t *out_total)
{
	uint32_t off = 0u;
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) != 0u && rp->colors[i].tex != NULL) {
			const uint32_t cpp = rp->colors[i].tex->layout.fmt.block_bytes;
			const uint32_t samp = az_gmem_att_samples(rp, rp->colors[i].tex);
			if (out_color_offs != NULL) out_color_offs[i] = off;
			if (!az_gmem_add_plane(pixels, cpp, samp, max_bytes, &off)) return false;
		} else if (out_color_offs != NULL) {
			out_color_offs[i] = 0u;
		}
	}
	if (meta->has_depth && rp->depth.tex != NULL) {
		const uint32_t dsamp = az_gmem_att_samples(rp, rp->depth.tex);
		if (out_depth_off != NULL) *out_depth_off = off;
		if (!az_gmem_add_plane(pixels, rp->depth.tex->layout.fmt.block_bytes,
		    dsamp, max_bytes, &off)) return false;
	} else if (out_depth_off != NULL) {
		*out_depth_off = 0u;
	}
	if (meta->has_separate_stencil) {
		const uint32_t ssamp = az_gmem_att_samples(rp, meta->stencil_tex);
		if (out_stencil_off != NULL) *out_stencil_off = off;
		if (!az_gmem_add_plane(pixels, 1u, ssamp, max_bytes, &off)) return false;
	} else if (out_stencil_off != NULL) {
		*out_stencil_off = 0u;
	}
	if (out_total != NULL) *out_total = off;
	return off > 0u;
}

static bool
az_gmem_att_has_blit_padding(const az_tex_t *t, uint32_t lvl, uint32_t slice_or_dp,
    uint32_t fb_w, uint32_t fb_h)
{
	if (t == NULL || lvl >= t->layout.mip_count) {
		return false;
	}
	const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
	if (mip->width != fb_w || mip->height != fb_h || t->layout.fmt.block_bytes == 0u) {
		return false;
	}
	const uint32_t samples = (t->desc.sample_count > 1u) ? t->desc.sample_count : 1u;
	const uint32_t aw = az_gmem_align_up(fb_w, AZ_A740_GMEM_ALIGN_W);
	const uint32_t ah = az_gmem_align_up(fb_h, AZ_A740_GMEM_ALIGN_H);
	const uint64_t need_row = (uint64_t)aw * (uint64_t)t->layout.fmt.block_bytes * (uint64_t)samples;
	if ((uint64_t)mip->row_bytes < need_row || (mip->row_bytes & 63u) != 0u) {
		return false;
	}
	/* 非最后一级 Mip 的高度若未 4 对齐则无 y2 padding（紧邻下一 Mip），必须禁止越界 BLIT_EVENT */
	if (ah > fb_h && lvl + 1u < t->layout.mip_count &&
	    t->desc.texture_type != AZ_MTL_TEX_3D) {
		return false;
	}
	const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
	    t->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t rel_off = mip->offset + (uint64_t)slice_or_dp * slice_stride;
	const uint64_t need_end = rel_off + (uint64_t)(ah - 1u) * (uint64_t)mip->row_bytes + need_row;
	if (ah > fb_h && (uint64_t)ah * (uint64_t)mip->row_bytes > mip->slice_bytes) {
		return false;
	}
	/* 若带独立 stencil 平面，深度平面不得越界侵入 stencil_offset */
	const uint64_t avail_raw = (t->backing_bytes > 0ULL) ? t->backing_bytes : t->layout.total_size;
	const uint64_t avail = (t->layout.has_separate_stencil && t->layout.stencil_offset > 0ULL &&
	    t->layout.stencil_offset < avail_raw) ? t->layout.stencil_offset : avail_raw;
	return avail >= need_end;
}

static bool
az_gmem_stencil_has_blit_padding(const az_tex_t *t, uint32_t lvl, uint32_t slice,
    uint32_t fb_w, uint32_t fb_h)
{
	if (t == NULL) return false;
	if (!t->layout.has_separate_stencil) {
		return az_gmem_att_has_blit_padding(t, lvl, slice, fb_w, fb_h);
	}
	if (t->desc.width != fb_w || t->desc.height != fb_h) return false;
	const uint32_t samples = (t->desc.sample_count > 1u) ? t->desc.sample_count : 1u;
	const uint32_t aw = az_gmem_align_up(fb_w, AZ_A740_GMEM_ALIGN_W);
	const uint32_t ah = az_gmem_align_up(fb_h, AZ_A740_GMEM_ALIGN_H);
	const uint64_t need_row = (uint64_t)aw * (uint64_t)samples;
	const uint32_t srow = t->layout.stencil_row_bytes;
	if ((uint64_t)srow < need_row || (srow & 63u) != 0u) return false;
	if (ah > fb_h && (uint64_t)ah * (uint64_t)srow > t->layout.stencil_slice_bytes) return false;
	const uint64_t rel_off = t->layout.stencil_offset + (uint64_t)slice * t->layout.stencil_slice_bytes;
	const uint64_t need_end = rel_off + (uint64_t)(ah - 1u) * (uint64_t)srow + need_row;
	const uint64_t avail = (t->backing_bytes > 0ULL) ? t->backing_bytes : t->layout.total_size;
	return avail >= need_end;
}

/* Check both paths on the effective attachments, after removal of dead MRTs.
 * A small render area alone does not bound the cost of backing a transient
 * texture. Only admit private single-level allocations of the same extent. */
bool
az_gmem_small_tune_candidate(const az_cmd_begin_render_pass_t *rp)
{
	if (!rp || rp->width < 16u || !rp->height || rp->width > 512u || rp->height > 512u ||
	    (uint64_t)rp->width * rp->height >= 256u * 256u || rp->sample_count != 1u ||
	    rp->array_length > 1u || rp->has_depth_stencil || rp->visibility_buf ||
	    (rp->color_mask != 1u && rp->color_mask != 3u))
		return false;
	for (uint32_t i = 0; i < (rp->color_mask == 3u ? 2u : 1u); ++i) {
		const az_pass_attachment_t *att = &rp->colors[i];
		const az_tex_t *t = att->tex;
		if (!t || att->resolve_tex || att->level || att->slice || att->depth_plane ||
		    t->parent_tex || t->parent_buf || t->iosurf_slot >= 0 || t->screen_shadow ||
		    t->desc.texture_type != AZ_MTL_TEX_2D || t->desc.sample_count > 1u ||
		    t->layout.mip_count != 1u || t->desc.array_length > 1u ||
		    t->layout.mips[0].width != rp->width || t->layout.mips[0].height != rp->height ||
		    t->layout.fmt.mtl_fmt != AZ_MTL_FMT_BGRA8_UNORM)
			return false;
		if (i == 0) {
			if (t->is_memoryless || !t->bo_handle || (t->iova & 63u) ||
			    att->load_action != AZ_MTL_LOAD_LOAD || att->store_action != AZ_MTL_STORE_STORE ||
			    !az_gmem_att_has_blit_padding(t, 0u, 0u, rp->width, rp->height))
				return false;
		} else if (!t->is_memoryless || t->layout.total_size > 256u * 1024u ||
		    att->load_action != AZ_MTL_LOAD_DONT_CARE || att->store_action != AZ_MTL_STORE_DONT_CARE) {
			return false;
		}
	}
	return true;
}

/* 依据 A740 硬件 0x2f4000 (3 MiB - 48 KiB CCU) 容量、96x32/192x32 网格对齐及 24576B 块对齐规划最优分箱 */
static bool az_gmem_target_can_fast_store(const az_tex_t *t, uint32_t lvl, uint32_t slice,
    uint32_t depth_plane, uint32_t x1, uint32_t y1, uint32_t tw_cur, uint32_t th_cur,
    uint32_t src_samples, bool is_resolve);

/* Tile origins are 96x32 aligned. For plain color passes, asking the store
 * encoder about the full rectangle checks both possible unaligned edges.
 * A slow store on any attachment keeps the original edge cost. */
static bool
az_gmem_color_edges_fast(const az_cmd_begin_render_pass_t *rp)
{
	if (rp->has_depth_stencil || rp->sample_count > 1u) return false;
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; ++i) {
		const az_pass_attachment_t *att = &rp->colors[i];
		const az_tex_t *tex = att->tex;
		if (!(rp->color_mask & (1u << i)) || !tex) continue;
		if (att->resolve_tex || tex->desc.sample_count > 1u) return false;
		if (tex->is_memoryless || att->store_action == AZ_MTL_STORE_DONT_CARE) continue;
		if (att->store_action != AZ_MTL_STORE_STORE || att->level >= tex->layout.mip_count ||
		    !az_gmem_target_can_fast_store(tex, att->level, att->slice, att->depth_plane,
		        0u, 0u, rp->width, rp->height, 1u, false))
			return false;
	}
	return true;
}

static bool
az_a740_calc_gmem_plan(const az_cmd_begin_render_pass_t *rp, uint32_t usable_bytes, az_gmem_plan_t *out_plan)
{
	if (rp == NULL || out_plan == NULL || usable_bytes < AZ_A740_GMEM_BLOCK_ALIGN) return false;
	memset(out_plan, 0, sizeof(*out_plan));

	out_plan->fb_w = rp->width > 0u ? rp->width : 1u;
	out_plan->fb_h = rp->height > 0u ? rp->height : 1u;
	const bool fb_aligned = ((out_plan->fb_w & 15u) == 0u) && ((out_plan->fb_h & 3u) == 0u);

	uint32_t align_w = AZ_A740_TILE_ALIGN_W;
	const uint32_t align_h = AZ_A740_TILE_ALIGN_H;
	uint32_t active_att_cnt = 0u;

	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
		const az_tex_t *t = rp->colors[i].tex;
		const az_fmt_info_t *f = &t->layout.fmt;
		if (f->is_compressed || f->block_bytes == 0u) return false;
		const uint32_t lvl = (rp->colors[i].level < t->layout.mip_count) ? rp->colors[i].level : 0u;
		/* 非 16x4 对齐画布的 LoadActionLoad：Memoryless 不读主存；实存表面需具备 16x4 对齐尾部安全 padding */
		if (!fb_aligned && !t->is_memoryless) {
			if (rp->colors[i].load_action == AZ_MTL_LOAD_LOAD &&
			    !az_gmem_att_has_blit_padding(t, lvl,
			        rp->colors[i].slice + rp->colors[i].depth_plane,
			        out_plan->fb_w, out_plan->fb_h)) {
				return false;
			}
			if (az_gmem_att_samples(rp, t) > 1u &&
			    (rp->colors[i].store_action == AZ_MTL_STORE_STORE ||
			     rp->colors[i].store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
			    !az_gmem_target_can_fast_store(t, lvl, rp->colors[i].slice, rp->colors[i].depth_plane,
			        0u, 0u, out_plan->fb_w, out_plan->fb_h, az_gmem_att_samples(rp, t), false)) {
				return false;
			}
		}
		const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
		if (!t->is_memoryless && ((mip->row_bytes & 63u) != 0u || (t->iova & 63ULL) != 0ULL)) return false;
		if ((rp->colors[i].store_action == AZ_MTL_STORE_MS_RESOLVE ||
		     rp->colors[i].store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
		    rp->colors[i].resolve_tex != NULL) {
			const az_tex_t *rt = rp->colors[i].resolve_tex;
			const uint32_t rlvl = (rp->colors[i].resolve_level < rt->layout.mip_count)
			    ? rp->colors[i].resolve_level : 0u;
			if (rt->layout.fmt.is_compressed || rt->layout.fmt.block_bytes == 0u ||
			    (rt->layout.mips[rlvl].row_bytes & 63u) != 0u || (rt->iova & 63ULL) != 0ULL) {
				return false;
			}
		}
		if (f->block_bytes == 1u) align_w = AZ_A740_TILE_ALIGN_W * 2u; /* 192px 确保 1B 平面满足 64B 对齐 */
		active_att_cnt++;
	}

	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.tex->layout.fmt.mtl_fmt != AZ_MTL_FMT_STENCIL8) {
		const az_tex_t *dt = rp->depth.tex;
		const az_fmt_info_t *df = &dt->layout.fmt;
		if (df->block_bytes == 0u) return false;
		const uint32_t lvl = (rp->depth.level < dt->layout.mip_count) ? rp->depth.level : 0u;
		if (!fb_aligned && !dt->is_memoryless) {
			if (rp->depth.load_action == AZ_MTL_LOAD_LOAD &&
			    !az_gmem_att_has_blit_padding(dt, lvl, rp->depth.slice,
			        out_plan->fb_w, out_plan->fb_h)) {
				return false;
			}
			if (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
			    (rp->has_depth_stencil & 2u) != 0u && rp->stencil.load_action == AZ_MTL_LOAD_LOAD &&
			    !az_gmem_att_has_blit_padding(dt, lvl, rp->depth.slice,
			        out_plan->fb_w, out_plan->fb_h)) {
				return false;
			}
			const bool store_d = (rp->depth.store_action == AZ_MTL_STORE_STORE ||
			    rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE);
			const bool store_s_packed = (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
			    (rp->has_depth_stencil & 2u) != 0u &&
			    (rp->stencil.store_action == AZ_MTL_STORE_STORE ||
			     rp->stencil.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE));
			if (az_gmem_att_samples(rp, dt) > 1u && (store_d || store_s_packed) &&
			    !az_gmem_target_can_fast_store(dt, lvl, rp->depth.slice, 0u,
			        0u, 0u, out_plan->fb_w, out_plan->fb_h, az_gmem_att_samples(rp, dt), false)) {
				return false;
			}
		}
		if (!dt->is_memoryless && ((dt->layout.mips[lvl].row_bytes & 63u) != 0u || (dt->iova & 63ULL) != 0ULL)) return false;
		out_plan->has_depth = true;
		active_att_cnt++;
	}

	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL &&
	    (rp->stencil.tex->layout.has_separate_stencil ||
	     rp->stencil.tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_STENCIL8)) {
		out_plan->has_separate_stencil = true;
		out_plan->stencil_tex = rp->stencil.tex;
		out_plan->stencil_slice = rp->stencil.slice;
		out_plan->stencil_level = rp->stencil.level;
		out_plan->stencil_load_action = rp->stencil.load_action;
		out_plan->stencil_store_action = rp->stencil.store_action;
		out_plan->stencil_clear_val = (uint8_t)(((uint32_t)rp->stencil.clear_val[0]) & 0xffu);
	} else if (out_plan->has_depth && rp->depth.tex->layout.has_separate_stencil) {
		out_plan->has_separate_stencil = true;
		out_plan->stencil_tex = rp->depth.tex;
		out_plan->stencil_slice = rp->depth.slice;
		out_plan->stencil_level = rp->depth.level;
		if ((rp->has_depth_stencil & 2u) != 0u) {
			out_plan->stencil_load_action = rp->stencil.load_action;
			out_plan->stencil_store_action = rp->stencil.store_action;
			out_plan->stencil_clear_val = (uint8_t)(((uint32_t)rp->stencil.clear_val[0]) & 0xffu);
		} else {
			out_plan->stencil_load_action = rp->depth.load_action;
			out_plan->stencil_store_action = rp->depth.store_action;
			out_plan->stencil_clear_val = (uint8_t)(((uint32_t)rp->depth.clear_val[0]) & 0xffu);
		}
	}

	if (out_plan->has_separate_stencil) {
		if (!fb_aligned && !out_plan->stencil_tex->is_memoryless &&
		    out_plan->stencil_load_action == AZ_MTL_LOAD_LOAD &&
		    !az_gmem_stencil_has_blit_padding(out_plan->stencil_tex, out_plan->stencil_level,
		        out_plan->stencil_slice, out_plan->fb_w, out_plan->fb_h)) {
			return false;
		}
		align_w = AZ_A740_TILE_ALIGN_W * 2u; /* 192px 对齐 1B S8 */
		active_att_cnt++;
	}
	if (active_att_cnt == 0u) return false;

	const uint32_t max_w = az_gmem_align_up(out_plan->fb_w, align_w);
	const uint32_t max_h = az_gmem_align_up(out_plan->fb_h, align_h);
	const uint32_t cap_w = (max_w <= AZ_A740_TILE_MAX_W) ? max_w : (AZ_A740_TILE_MAX_W - (AZ_A740_TILE_MAX_W % align_w));
	const uint32_t cap_h = (max_h <= AZ_A740_TILE_MAX_H) ? max_h : (AZ_A740_TILE_MAX_H - (AZ_A740_TILE_MAX_H % align_h));

	uint32_t best_w = 0u, best_h = 0u;
	uint64_t best_score = UINT64_MAX;

	const bool x_unaligned = (out_plan->fb_w & (AZ_A740_GMEM_ALIGN_W - 1u)) != 0u;
	const bool y_unaligned = (out_plan->fb_h & (AZ_A740_GMEM_ALIGN_H - 1u)) != 0u;

	/* 若整帧本身不超过硬件单 Tile 上限且完全放入可用 GMEM，直接单 Tile */
	if (max_w <= cap_w && max_h <= cap_h &&
	    az_gmem_fit_offsets(max_w * max_h, usable_bytes, rp, out_plan, NULL, NULL, NULL, NULL)) {
		best_w = max_w;
		best_h = max_h;
	} else {
		/* Every plane's block-rounded allocation depends only on pixel area.
		 * Find the largest number of alignment cells once for this pass.
		 * For each width, the greatest legal height then follows by division. */
		const bool slow_edge = !fb_aligned && !az_gmem_color_edges_fast(rp);
		const uint32_t cell_pixels = align_w * align_h;
		const uint32_t cols = cap_w / align_w;
		const uint32_t rows = cap_h / align_h;
		uint32_t cells = 0u, upper = cols * rows;
		while (cells < upper) {
			const uint32_t mid = cells + (upper - cells + 1u) / 2u;
			if (az_gmem_fit_offsets(mid * cell_pixels, usable_bytes, rp, out_plan,
			    NULL, NULL, NULL, NULL)) {
				cells = mid;
			} else {
				upper = mid - 1u;
			}
		}
		for (uint32_t col_count = 1u; col_count <= cols; col_count++) {
			const uint32_t fit_rows = cells / col_count;
			if (fit_rows == 0u) break;
			const uint32_t tw = col_count * align_w;
			const uint32_t th_hi = (fit_rows < rows ? fit_rows : rows) * align_h;
			const uint32_t nx = (out_plan->fb_w + tw - 1u) / tw;
			const uint32_t ny = (out_plan->fb_h + th_hi - 1u) / th_hi;
			const uint32_t nr = nx * ny;
			/* Penalize an unaligned edge only if it can require a CP_BLIT. */
			const uint32_t r2d_tiles = (x_unaligned ? ny : 0u) +
			    (y_unaligned ? (x_unaligned ? (nx - 1u) : nx) : 0u);
			const uint32_t cost = nr * 2u + (slow_edge ? r2d_tiles : 0u);
			const uint32_t aspect_diff = (tw >= th_hi) ? (tw - th_hi) : (th_hi - tw);
			const uint64_t score = ((uint64_t)cost << 32) | ((uint64_t)nr << 20) | (uint64_t)aspect_diff;
			if (score < best_score) {
				best_score = score;
				best_w = tw;
				best_h = th_hi;
			}
		}
	}

	if (best_w == 0u || best_h == 0u ||
	    (best_w % align_w) != 0u || (best_h % align_h) != 0u ||
	    max_w < out_plan->fb_w || max_h < out_plan->fb_h) {
		return false;
	}

	out_plan->tile_w = best_w;
	out_plan->tile_h = best_h;
	out_plan->nx = (out_plan->fb_w + best_w - 1u) / best_w;
	out_plan->ny = (out_plan->fb_h + best_h - 1u) / best_h;
	return az_gmem_fit_offsets(best_w * best_h, usable_bytes, rp, out_plan,
	    out_plan->color_gmem_off, &out_plan->depth_gmem_off,
	    &out_plan->stencil_gmem_off, &out_plan->used_gmem_bytes);
}

static uint32_t
az_gmem_r2d_ifmt(uint32_t fmt6, bool srgb, bool *out_sint, bool *out_uint)
{
	*out_sint = false;
	*out_uint = false;
	if (srgb) return 1u; /* R2D_UNORM8_SRGB */
	switch (fmt6) {
	case AZ_FMT6_8_UINT:
	case AZ_FMT6_8_8_UINT:
	case AZ_FMT6_8_8_8_8_UINT:
	case AZ_FMT6_10_10_10_2_UINT:
		*out_uint = true;
		return 5u;
	case AZ_FMT6_8_SINT:
	case AZ_FMT6_8_8_SINT:
	case AZ_FMT6_8_8_8_8_SINT:
	case 0x3bu: /* FMT6_10_10_10_2_SINT */
		*out_sint = true;
		return 5u;
	case AZ_FMT6_16_UINT:
	case AZ_FMT6_16_16_UINT:
	case AZ_FMT6_16_16_16_16_UINT:
		*out_uint = true;
		return 6u;
	case AZ_FMT6_16_SINT:
	case AZ_FMT6_16_16_SINT:
	case AZ_FMT6_16_16_16_16_SINT:
		*out_sint = true;
		return 6u;
	case AZ_FMT6_32_UINT:
	case AZ_FMT6_32_32_UINT:
	case AZ_FMT6_32_32_32_32_UINT:
		*out_uint = true;
		return 7u;
	case AZ_FMT6_32_SINT:
	case AZ_FMT6_32_32_SINT:
	case AZ_FMT6_32_32_32_32_SINT:
		*out_sint = true;
		return 7u;
	case AZ_FMT6_16_FLOAT:
	case AZ_FMT6_16_16_FLOAT:
	case AZ_FMT6_16_16_16_16_FLOAT:
	case AZ_FMT6_11_11_10_FLOAT:
		return 3u;
	case AZ_FMT6_16_UNORM:
	case AZ_FMT6_16_16_UNORM:
	case AZ_FMT6_16_16_16_16_UNORM:
	case AZ_FMT6_32_FLOAT:
	case AZ_FMT6_32_32_FLOAT:
	case AZ_FMT6_32_32_32_32_FLOAT:
		return 4u;
	case AZ_FMT6_10_10_10_2_UNORM_DST:
	case AZ_FMT6_10_10_10_2_UNORM:
		return 3u; /* R2D_FLOAT16 (对齐 Turnip format_to_ifmt) */
	default:
		return 0u; /* R2D_UNORM8 (a6xx_2d_ifmt) */
	}
}

/* 写入 GMEM 全局 Tile 渲染前导态，跨批提交后亦可调用重入 */
static int
az_gmem_emit_pass_preamble(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_gmem_plan_t *plan)
{
	int rc = az_pm4_ensure_gfx_static_init(ctx);
	if (rc != 0) return rc;

	az_batch_end_r2d_if_active(ctx);
	rc = az_batch_reserve_dw(ctx, 184u);
	if (rc != 0) return rc;

	az_gpu_t *gpu = az_batch_gpu(ctx);

	/* 切回 BR 独占 + 禁用并发 Binning，并重置 Amble / DrawState */
	uint32_t restore_dw = 0u;
	bool same_ccu = false;
	if (az_batch_take_gmem_exit(ctx, &restore_dw)) {
		uint32_t *ib = gpu->cmd_bo.cpu_ptr;
		if (ib[restore_dw - 1u] == az_hw_pm4_type4(AZ_REG_RB_CCU_CNTL2, 1u) &&
		    ib[restore_dw] == AZ_A740_CCU_SYSMEM) {
			/* Keep one partition across these two passes. All tile stores,
			 * CCU cleans, invalidations and the final WFI of the first pass
			 * stay in the stream. Only its idle sysmem detour is folded. */
			ib[restore_dw] = AZ_A740_CCU_GMEM;
			same_ccu = true;
			atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_ccu_joins, 1ULL, memory_order_relaxed);
		}
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
	az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);
	for (uint32_t atype = 0u; atype < 3u; atype++) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_AMBLE, 3u);
		az_cmd_emit_qw(gpu, 0ULL);
		az_cmd_emit_dw(gpu, (atype & 0x3u) << 20);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_DRAW_STATE, 3u);
	az_cmd_emit_dw(gpu, AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS);
	az_cmd_emit_qw(gpu, 0ULL);

	/* 先 Clean/Invalidate CCU 并 WFI，再切换 GMEM 模式与 CCU 分区 (tu_cmd_buffer.cc:717-750) */
	if (!same_ccu) {
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
		az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_COLOR);
		az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_DEPTH);
		az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	}
	az_pm4_emit_shared_3d_baseline(gpu);

	/* tu7_emit_tile_render_begin_regs + GMEM CLEAR_MODE + CCU 避让 0..2MiB GMEM 末尾 (0x2f4000, EIGHTH) */
	az_emit32(gpu, AZ_REG_RB_RENDER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_GRAS_SU_RENDER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_GRAS_SC_CNTL, 2u);
	az_emit32(gpu, AZ_REG_VPC_UNKNOWN_CNTL, 0u);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8812, 0u);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8E06, 0x02080000u); /* A740 GMEM 必须保持 0x02080000u */
	az_emit32(gpu, AZ_REG_GRAS_UNKNOWN_8007, 0u);
	az_emit32(gpu, AZ_REG_GRAS_UNKNOWN_8110, 2u);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8E09, 7u);
	az_emit32(gpu, AZ_REG_GRAS_BIN_FOVEAT, 0u);
	az_emit32(gpu, AZ_REG_RB_BIN_FOVEAT, 0u);
	az_emit32(gpu, AZ_REG_RB_BLIT_CLEAR_MODE, 1u); /* CLEAR_MODE_GMEM */
	az_emit32(gpu, AZ_REG_RB_CCU_CNTL2, AZ_A740_CCU_GMEM);

	/* 无 HW Binning：全部 32 条 VSC_STATE 置全 1 使得各 Tile 完整重放绘制 */
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VSC_STATE(0), 32u));
	for (uint32_t i = 0; i < 32u; i++) {
		az_cmd_emit_dw(gpu, 0xffffffffu);
	}

	return az_pm4_3d_emit_attachments(ctx, rp, plan->color_gmem_off,
	    plan->depth_gmem_off, plan->stencil_gmem_off, true);
}

static void
az_gmem_pack_ds_clear_dw(const az_fmt_info_t *f, double depth_val, uint32_t stencil_val,
    bool is_stencil_only, uint32_t out_dw[4])
{
	out_dw[0] = 0u;
	out_dw[1] = 0u;
	out_dw[2] = 0u;
	out_dw[3] = 0u;
	if (is_stencil_only || f->mtl_fmt == AZ_MTL_FMT_STENCIL8) {
		out_dw[0] = stencil_val & 0xffu;
		return;
	}
	double z = depth_val;
	if (z < 0.0) z = 0.0;
	if (z > 1.0) z = 1.0;
	if (f->mtl_fmt == AZ_MTL_FMT_DEPTH16_UNORM) {
		out_dw[0] = (uint32_t)(z * 65535.0 + 0.5) & 0xffffu;
	} else if (f->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
		uint32_t z24 = (uint32_t)(z * 16777215.0 + 0.5) & 0xffffffu;
		out_dw[0] = ((stencil_val & 0xffu) << 24) | z24;
	} else {
		float fz = (float)depth_val;
		memcpy(&out_dw[0], &fz, sizeof(float));
	}
}

static uint32_t
az_gmem_ds_blit_fmt6(const az_fmt_info_t *f, bool is_stencil_only, bool is_clear)
{
	if (is_stencil_only || f->mtl_fmt == AZ_MTL_FMT_STENCIL8) return AZ_FMT6_8_UINT;
	if (f->mtl_fmt == AZ_MTL_FMT_DEPTH16_UNORM) return AZ_FMT6_16_UNORM;
	if (f->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
		/* 对齐 Turnip blit_base_format vs fd6_view：BLIT_EVENT_CLEAR 用 _AS_R8G8B8A8(0x91)，LOAD/STORE 用 0xa0 */
		return is_clear ? AZ_FMT6_Z24_UNORM_S8_UINT_R : AZ_FMT6_Z24_UNORM_S8_UINT;
	}
	return AZ_FMT6_32_FLOAT;
}

static void
az_gmem_emit_blit_event(az_gpu_t *gpu, uint32_t blit_type, uint32_t buffer_id,
    bool is_ds, bool is_int, uint32_t clear_mask,
    uint32_t dst_fmt6, uint32_t dst_swap, uint64_t sysmem_addr,
    uint32_t row_bytes, uint64_t slice_bytes, uint32_t gmem_off,
    uint32_t src_samples, uint32_t dst_samples, const uint32_t clear_dw[4])
{
	if (blit_type == 2u) { /* BLIT_EVENT_CLEAR: 对齐 Turnip clear_gmem_attachment，必写 0x88d5 SAMPLES */
		const uint32_t dst_info = (dst_fmt6 & 0xffu) << 7;
		const uint32_t blit_info =
		    2u |
		    ((clear_mask & 0xfu) << 4) |
		    ((buffer_id & 0xfu) << 12);
		az_emit32(gpu, AZ_REG_RB_BLIT_GMEM_MSAA_CNTL,
		    (az_gmem_msaa_code(src_samples) & 0x3u) << 3);
		az_emit32(gpu, AZ_REG_RB_BLIT_DST_INFO, dst_info);
		az_emit32(gpu, AZ_REG_RB_BLIT_INFO, blit_info);
		az_emit32(gpu, AZ_REG_RB_BLIT_BASE_GMEM, gmem_off);
		az_emit32(gpu, AZ_REG_RB_UNKNOWN_88D0, 0u);
		if (clear_dw != NULL) {
			az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_BLIT_CLEAR_COLOR_DW0, 4u));
			az_cmd_emit_dw(gpu, clear_dw[0]);
			az_cmd_emit_dw(gpu, clear_dw[1]);
			az_cmd_emit_dw(gpu, clear_dw[2]);
			az_cmd_emit_dw(gpu, clear_dw[3]);
		}
		az_cmd_emit_event(gpu, AZ_EV_CCU_RESOLVE);
		return;
	}

	az_emit32(gpu, AZ_REG_RB_BLIT_GMEM_MSAA_CNTL,
	    (az_gmem_msaa_code(src_samples) & 0x3u) << 3);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_88D0, 0u);

	const uint32_t blit_info =
	    (blit_type & 0x3u) |
	    ((is_ds || is_int) ? (1u << 2) : 0u) |
	    (is_ds ? (1u << 3) : 0u) |
	    ((clear_mask & 0xfu) << 4) |
	    ((buffer_id & 0xfu) << 12);
	az_emit32(gpu, AZ_REG_RB_BLIT_INFO, blit_info);

	const uint32_t dst_info =
	    ((az_gmem_msaa_code(dst_samples) & 0x3u) << 3) |
	    ((dst_swap & 0x3u) << 5) |
	    ((dst_fmt6 & 0xffu) << 7);
	az_emit32(gpu, AZ_REG_RB_BLIT_DST_INFO, dst_info);
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_BLIT_DST, 2u));
	az_cmd_emit_qw(gpu, sysmem_addr);
	az_emit32(gpu, AZ_REG_RB_BLIT_DST_PITCH, row_bytes >> 6);
	az_emit32(gpu, AZ_REG_RB_BLIT_DST_ARRAY_PITCH, (uint32_t)(slice_bytes >> 6));
	az_emit32(gpu, AZ_REG_RB_BLIT_BASE_GMEM, gmem_off);

	az_cmd_emit_event(gpu, AZ_EV_CCU_RESOLVE);
}

/* 非 16x4 对齐边缘或独立 S8 写回：使用 R2D TILE6_2 从 GMEM 安全裁剪拷回线性 Sysmem */
static void
az_gmem_store_cp_blit(az_batch_ctx_t *ctx, az_gpu_t *gpu, const az_fmt_info_t *f,
    bool is_stencil_only, bool is_depth, uint32_t gmem_off, uint32_t tile_w, uint32_t tile_h,
    uint32_t fb_w, uint32_t fb_h, uint32_t src_samples, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t x1, uint32_t y1, uint32_t tw_cur, uint32_t th_cur)
{
	(void)ctx;
	(void)tile_h;

	uint32_t src_fmt6 = f->hw_fmt;
	uint32_t dst_fmt6 = az_a740_mrt_hw_fmt(f);
	uint32_t cpp = f->block_bytes;
	uint32_t dst_swap = f->hw_swap;
	bool srgb = f->is_srgb != 0;

	if (is_stencil_only) {
		src_fmt6 = AZ_FMT6_8_UINT;
		dst_fmt6 = AZ_FMT6_8_UINT;
		cpp = 1u;
		dst_swap = AZ_SWAP_WZYX;
		srgb = false;
	} else if (is_depth) {
		srgb = false;
		dst_swap = AZ_SWAP_WZYX;
		if (f->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
			/* A7XX 对 GMEM D24S8 使用 Z24_UNORM_S8_UINT_AS_R8G8B8A8 读取并写出 8_8_8_8_UNORM */
			src_fmt6 = AZ_FMT6_Z24_UNORM_S8_UINT_R;
			dst_fmt6 = AZ_FMT6_8_8_8_8_UNORM;
		} else if (f->mtl_fmt == AZ_MTL_FMT_DEPTH16_UNORM) {
			src_fmt6 = AZ_FMT6_16_UNORM;
			dst_fmt6 = AZ_FMT6_16_UNORM;
		} else {
			src_fmt6 = AZ_FMT6_32_FLOAT;
			dst_fmt6 = AZ_FMT6_32_FLOAT;
		}
	} else if (dst_fmt6 == AZ_FMT6_10_10_10_2_UNORM_DST) {
		src_fmt6 = AZ_FMT6_10_10_10_2_UNORM;
	}

	bool is_sint = false, is_uint = false;
	const uint32_t ifmt = az_gmem_r2d_ifmt(dst_fmt6, srgb, &is_sint, &is_uint);
	const uint32_t blit_cntl =
	    ((dst_fmt6 & 0xffu) << 8) |
	    (1u << 16) | /* SCISSOR: 配合 GRAS_A2D_SCISSOR 裁剪至当前 Tile */
	    ((src_fmt6 == AZ_FMT6_Z24_UNORM_S8_UINT_R) ? (1u << 19) : 0u) | /* IS_SRC_YUV */
	    (0xfu << 20) |
	    ((ifmt & 0x7u) << 24);
	const uint32_t sp_fmt = (dst_fmt6 == AZ_FMT6_10_10_10_2_UNORM_DST) ? 0x62u : dst_fmt6;
	const bool half_prec = !is_stencil_only && !is_depth &&
	    (f->mtl_fmt == AZ_MTL_FMT_R16_FLOAT || f->mtl_fmt == AZ_MTL_FMT_RG16_FLOAT ||
	     f->mtl_fmt == AZ_MTL_FMT_RGBA16_FLOAT || f->mtl_fmt == AZ_MTL_FMT_RG11B10_FLOAT);
	const uint32_t sp_dst =
	    (half_prec ? 1u : 0u) |
	    (is_sint ? (1u << 1) : 0u) |
	    (is_uint ? (1u << 2) : 0u) |
	    ((sp_fmt & 0xffu) << 3) |
	    (srgb ? (1u << 11) : 0u) |
	    (0xfu << 12);

	az_emit32(gpu, AZ_REG_RB_2D_UNKNOWN_8C01, 0u);
	az_emit32(gpu, AZ_REG_RB_2D_BLIT_CNTL, blit_cntl);
	az_emit32(gpu, AZ_REG_GRAS_2D_BLIT_CNTL, blit_cntl);
	az_emit32(gpu, AZ_REG_TPL1_2D_SRC_CNTL, (1u << 29)); /* A6XX_TEX_2D */
	az_emit32(gpu, AZ_REG_SP_2D_DST_FORMAT, sp_dst);

	/* 关键：片上 GMEM 始终为未交换 WZYX，TILE_MODE = TILE6_2 (2 << 8) */
	const uint32_t msaa_code = az_gmem_msaa_code(src_samples);
	const bool samples_avg = (!is_depth && !is_stencil_only && !(f->is_sint || f->is_uint));
	const uint32_t src_info =
	    (src_fmt6 & 0xffu) |
	    (2u << 8) |          /* TILE6_2 */
	    (0u << 10) |         /* GMEM swap = WZYX */
	    (srgb ? (1u << 13) : 0u) |
	    ((msaa_code & 0x3u) << 14) |
	    (samples_avg ? (1u << 18) : 0u) | /* SAMPLES_AVERAGE */
	    0x00500000u;         /* UNK20 | UNK22 */
	const uint64_t gmem_base = (gpu->gmem_base != 0ULL) ? gpu->gmem_base : AZ_A740_GMEM_BASE;
	const uint64_t gmem_src_addr = gmem_base + (uint64_t)gmem_off;
	const uint32_t gmem_pitch = tile_w * cpp * (src_samples > 1u ? src_samples : 1u);

	/* A740 TPL1_A2D_WINDOW_OFFSET 已设为 (x1,y1)：SRC_SIZE 填整帧尺寸，SRC 坐标填全局坐标 (由硬件扣减偏移) */
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_PS_2D_SRC_INFO, 5u));
	az_cmd_emit_dw(gpu, src_info);
	az_cmd_emit_dw(gpu, (fb_w & 0x7fffu) | ((fb_h & 0x7fffu) << 15));
	az_cmd_emit_qw(gpu, gmem_src_addr);
	az_cmd_emit_dw(gpu, gmem_pitch << 3);

	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_2D_SRC_TL_X, 4u));
	az_cmd_emit_dw(gpu, (x1 << 8) & 0x01ffff00u);
	az_cmd_emit_dw(gpu, ((x1 + tw_cur - 1u) << 8) & 0x01ffff00u);
	az_cmd_emit_dw(gpu, (y1 << 8) & 0x01ffff00u);
	az_cmd_emit_dw(gpu, ((y1 + th_cur - 1u) << 8) & 0x01ffff00u);

	const uint32_t dst_info =
	    (dst_fmt6 & 0xffu) |
	    ((dst_swap & 0x3u) << 10) |
	    (srgb ? (1u << 13) : 0u);
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_2D_DST_INFO, 4u));
	az_cmd_emit_dw(gpu, dst_info);
	az_cmd_emit_qw(gpu, dst_iova);
	az_cmd_emit_dw(gpu, dst_pitch >> 6);

	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_2D_DST_TL, 2u));
	az_cmd_emit_dw(gpu, (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16));
	az_cmd_emit_dw(gpu, ((x1 + tw_cur - 1u) & 0x3fffu) | (((y1 + th_cur - 1u) & 0x3fffu) << 16));

	/* 同步片上 GMEM 写入与 Cache，再触发 CP_BLIT_OP_SCALE(3) + CCU_CLEAN_COLOR */
	az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_BLIT);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);

	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_BLIT, 1u);
	az_cmd_emit_dw(gpu, 3u); /* AZ_BLIT_OP_SCALE */
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	gpu->r2d_inited = true; /* 标记已同步使用 R2D */
}

/* 对齐 Mesa tu_clear_blit.cc blit_can_resolve(): SNORM / float / 大通道颜色 / RG8 禁走硬件 BLIT_EVENT Resolve */
static bool
az_gmem_blit_can_resolve(const az_fmt_info_t *f)
{
	if (f == NULL || !f->supported) return false;
	if (f->is_snorm) return false;
	if (!f->is_depth && !f->is_stencil) {
		if (f->is_float || f->block_bytes >= 8u) return false;
		if (f->mtl_fmt == AZ_MTL_FMT_RG8_UNORM || f->mtl_fmt == AZ_MTL_FMT_RG8_UNORM_SRGB ||
		    f->mtl_fmt == AZ_MTL_FMT_RG8_UINT || f->mtl_fmt == AZ_MTL_FMT_RG8_SINT ||
		    f->mtl_fmt == AZ_MTL_FMT_R16_UNORM || f->mtl_fmt == AZ_MTL_FMT_R16_UINT ||
		    f->mtl_fmt == AZ_MTL_FMT_R16_SINT) {
			return false;
		}
	}
	return true;
}

/*
 * r486 对齐 Mesa Turnip tu_attachment_store_unaligned()：
 *   A740 BLIT_EVENT_STORE 以 16x4 粒度写出，当 Tile 右/下边界到达纹理边界（x2+1==width / y2+1==height）
 *   且行距/尾行 padding 足够容纳 16x4 向上对齐后的写出时，直接走硬件 BLIT_EVENT_STORE，
 *   避免 1125x2436 / 1091x2308 / 1127x2438 边缘 Tile 退化为慢速 R2D cp_blit + 每附件双 WAIT_FOR_IDLE。
 *   开关：AZ_GMEM_PAD_STORE=0 关闭；主机单测默认 0（保留历史 TILE6_2 回退单测），可由环境变量显式开启测试。
 */
static int g_gmem_pad_store = -1;

static bool
az_gmem_pad_store_enabled(void)
{
	if (g_gmem_pad_store < 0) {
		int on = 1;
#ifdef AZ_HOST_TEST
		on = 0;
#endif
		const char *e = getenv("AZ_GMEM_PAD_STORE");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] != '0');
		}
		g_gmem_pad_store = on;
	}
	return g_gmem_pad_store == 1;
}

#ifdef AZ_HOST_TEST
void
az_gmem_pad_store_test_set(int on)
{
	g_gmem_pad_store = (on != 0) ? 1 : 0;
}
#endif

static bool
az_gmem_target_can_fast_store(const az_tex_t *t, uint32_t lvl, uint32_t slice, uint32_t depth_plane,
    uint32_t x1, uint32_t y1, uint32_t tw_cur, uint32_t th_cur,
    uint32_t src_samples, bool is_resolve)
{
	if (t == NULL || tw_cur == 0u || th_cur == 0u) return false;
	const az_fmt_info_t *f = &t->layout.fmt;
	const uint32_t dst_samples = (t->desc.sample_count > 1u) ? t->desc.sample_count : 1u;
	const bool can_blit_resolve = !is_resolve || (src_samples <= dst_samples) || az_gmem_blit_can_resolve(f);
	if (!can_blit_resolve) return false;

	const uint32_t x2_end = x1 + tw_cur;
	const uint32_t y2_end = y1 + th_cur;
	if ((x1 & 15u) != 0u || (y1 & 3u) != 0u) return false;
	const bool x_aligned = ((x2_end & 15u) == 0u);
	const bool y_aligned = ((y2_end & 3u) == 0u);
	if (x_aligned && y_aligned) return true;
	if (!az_gmem_pad_store_enabled()) return false;

	const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
	const uint32_t bpp = (f->block_bytes > 0u) ? f->block_bytes : 4u;
	if (!x_aligned) {
		if (x2_end != mip->width) return false;
		const uint64_t need_row = (uint64_t)az_gmem_align_up(mip->width, 16u) * (uint64_t)bpp * (uint64_t)dst_samples;
		if (need_row > (uint64_t)mip->row_bytes) return false;
	}
	if (!y_aligned) {
		/* 仅对非外部 IOSurface（或私有 shadow）且位于最后一级 Mip、尾行 padding 明确安全时允许向下对齐写出 */
		if (y2_end != mip->height || lvl + 1u < t->layout.mip_count) return false;
		if (t->iosurf_slot >= 0 && t->screen_shadow == 0u) return false;
		const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
		    t->desc.texture_type == AZ_MTL_TEX_3D);
		const uint64_t off_in_bo = mip->offset + (uint64_t)(slice + depth_plane) * slice_stride;
		const uint64_t need_h = (uint64_t)az_gmem_align_up(mip->height, 4u) * (uint64_t)mip->row_bytes;
		const uint64_t avail_raw = (t->backing_bytes > 0ULL) ? t->backing_bytes : t->layout.total_size;
		const uint64_t avail = (t->layout.has_separate_stencil && t->layout.stencil_offset > 0ULL &&
		    t->layout.stencil_offset < avail_raw) ? t->layout.stencil_offset : avail_raw;
		if (off_in_bo + need_h > avail) return false;
		if ((slice + depth_plane + 1u) < t->layout.array_layers && need_h > slice_stride) return false;
	}
	return true;
}

/* 共享 Store / MSAA Resolve 写出目标实现，杜绝主附件与 resolve_tex 重复编码 */
static void
az_gmem_emit_store_target(az_batch_ctx_t *ctx, az_gpu_t *gpu, const az_tex_t *t,
    uint32_t lvl_in, uint32_t slice, uint32_t depth_plane,
    uint32_t *io_blit_buf_id, bool is_ds, uint32_t gmem_off,
    uint32_t tile_w, uint32_t tile_h, uint32_t fb_w, uint32_t fb_h,
    uint32_t x1, uint32_t y1, uint32_t tw_cur, uint32_t th_cur,
    uint32_t src_samples, bool is_resolve, bool *io_used_blit_store, uint32_t *io_cp_blit_cnt)
{
	const az_fmt_info_t *f = &t->layout.fmt;
	const uint32_t lvl = (lvl_in < t->layout.mip_count) ? lvl_in : 0u;
	const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
	const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
	    t->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t addr = t->iova + mip->offset +
	    (uint64_t)(slice + depth_plane) * slice_stride;
	const uint32_t dst_samples = (t->desc.sample_count > 1u) ? t->desc.sample_count : 1u;

	if (az_gmem_target_can_fast_store(t, lvl, slice, depth_plane, x1, y1, tw_cur, th_cur, src_samples, is_resolve)) {
		/* 对齐 Turnip tu_resolve_group_include_buffer：Color 0..7，Depth 强制 0x8 */
		uint32_t buffer_id = 0u;
		if (is_ds) {
			if ((*io_blit_buf_id & (1u << 8)) != 0u) {
				az_cmd_emit_event(gpu, AZ_EV_CCU_END_RESOLVE_GROUP);
				*io_blit_buf_id = 0u;
			}
			buffer_id = 8u;
			*io_blit_buf_id |= (1u << 8);
		} else {
			uint32_t cid = *io_blit_buf_id & 0xfu;
			if (cid >= 8u) {
				az_cmd_emit_event(gpu, AZ_EV_CCU_END_RESOLVE_GROUP);
				*io_blit_buf_id = 0u;
				cid = 0u;
			}
			buffer_id = cid;
			*io_blit_buf_id = (*io_blit_buf_id & ~0xfu) | (cid + 1u);
		}
		const uint32_t fmt6 = is_ds ? az_gmem_ds_blit_fmt6(f, false, false) : az_a740_mrt_hw_fmt(f);
		const uint32_t swap = is_ds ? AZ_SWAP_WZYX : f->hw_swap;
		az_gmem_emit_blit_event(gpu, 0u /* STORE */, buffer_id, is_ds,
		    (is_ds || f->is_sint || f->is_uint) != 0, 0u,
		    fmt6, swap, addr, mip->row_bytes, slice_stride,
		    gmem_off, src_samples, dst_samples, NULL);
		*io_used_blit_store = true;
	} else {
		az_gmem_store_cp_blit(ctx, gpu, f, false, is_ds,
		    gmem_off, tile_w, tile_h, fb_w, fb_h, src_samples,
		    addr, mip->row_bytes, x1, y1, tw_cur, th_cur);
		if (io_cp_blit_cnt != NULL) (*io_cp_blit_cnt)++;
	}
}

static bool
az_gmem_can_clip_dirty_tiles(const az_cmd_begin_render_pass_t *rp, const az_gmem_plan_t *plan,
    uint32_t draw_count, const az_gmem_exec_opts_t *opts);

/* r473：本线程上一个 GMEM Pass 实际 Load/Store 搬运的像素占帧面积的千分比（供 az-prof 统计） */
static _Thread_local uint32_t az_gmem_last_moved_pm;

uint32_t
az_gmem_last_moved_permille(void)
{
	return az_gmem_last_moved_pm;
}

static bool
az_gmem_can_clip_dirty_tiles(const az_cmd_begin_render_pass_t *rp, const az_gmem_plan_t *plan,
    uint32_t draw_count, const az_gmem_exec_opts_t *opts)
{
	if (rp == NULL || plan == NULL || opts == NULL || !opts->has_dirty_rect || draw_count == 0u ||
	    opts->dirty_x0 >= opts->dirty_x1 || opts->dirty_y0 >= opts->dirty_y1) {
		return false;
	}
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		if (att->load_action == AZ_MTL_LOAD_CLEAR) return false;
		if ((att->store_action == AZ_MTL_STORE_MS_RESOLVE ||
		     att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) && att->resolve_tex != NULL) {
			return false;
		}
		if (!att->tex->is_memoryless &&
		    (att->store_action == AZ_MTL_STORE_STORE ||
		     att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
		    att->load_action == AZ_MTL_LOAD_DONT_CARE) {
			return false;
		}
	}
	if (plan->has_depth && rp->depth.tex != NULL) {
		if (rp->depth.load_action == AZ_MTL_LOAD_CLEAR) return false;
		if ((rp->depth.store_action == AZ_MTL_STORE_MS_RESOLVE ||
		     rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) && rp->depth.resolve_tex != NULL) {
			return false;
		}
		if (!rp->depth.tex->is_memoryless &&
		    (rp->depth.store_action == AZ_MTL_STORE_STORE ||
		     rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
		    rp->depth.load_action == AZ_MTL_LOAD_DONT_CARE) {
			return false;
		}
		if (rp->depth.tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
		    (rp->has_depth_stencil & 2u) != 0u) {
			if (rp->stencil.load_action == AZ_MTL_LOAD_CLEAR) return false;
			if (!rp->depth.tex->is_memoryless &&
			    (rp->stencil.store_action == AZ_MTL_STORE_STORE ||
			     rp->stencil.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
			    rp->stencil.load_action == AZ_MTL_LOAD_DONT_CARE) {
				return false;
			}
		}
	}
	if (plan->has_separate_stencil && plan->stencil_tex != NULL) {
		if (plan->stencil_load_action == AZ_MTL_LOAD_CLEAR) return false;
		if (!plan->stencil_tex->is_memoryless &&
		    (plan->stencil_store_action == AZ_MTL_STORE_STORE ||
		     plan->stencil_store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
		    plan->stencil_load_action == AZ_MTL_LOAD_DONT_CARE) {
			return false;
		}
	}
	return true;
}

/* Return the hull of the dirty pixels within this tile. A bounded list of
 * scissors can exclude the space between distant UI updates. Each resulting
 * rectangle still uses the ordinary aligned LOAD/STORE path. */
static bool
az_gmem_tile_damage(const az_gmem_exec_opts_t *opts, uint32_t x0, uint32_t y0,
    uint32_t x1, uint32_t y1, az_damage_rect_t *out)
{
	const az_damage_rect_t hull = {
	    opts->dirty_x0 > x0 ? opts->dirty_x0 : x0, opts->dirty_y0 > y0 ? opts->dirty_y0 : y0,
	    opts->dirty_x1 < x1 ? opts->dirty_x1 : x1, opts->dirty_y1 < y1 ? opts->dirty_y1 : y1 };
	if (hull.x0 >= hull.x1 || hull.y0 >= hull.y1) return false;
	if (!opts->regions || !opts->region_count || opts->region_count > AZ_GMEM_DAMAGE_RECTS) {
		*out = hull;
		return true;
	}
	az_damage_rect_t kept = {hull.x1, hull.y1, hull.x0, hull.y0};
	for (uint32_t i = 0; i < opts->region_count; i++) {
		const az_damage_rect_t *r = &opts->regions[i];
		uint32_t left = r->x0 > hull.x0 ? r->x0 : hull.x0;
		uint32_t top = r->y0 > hull.y0 ? r->y0 : hull.y0;
		uint32_t right = r->x1 < hull.x1 ? r->x1 : hull.x1;
		uint32_t bottom = r->y1 < hull.y1 ? r->y1 : hull.y1;
		if (left >= right || top >= bottom) continue;
		if (left < kept.x0) kept.x0 = left;
		if (top < kept.y0) kept.y0 = top;
		if (right > kept.x1) kept.x1 = right;
		if (bottom > kept.y1) kept.y1 = bottom;
	}
	*out = kept;
	return kept.x0 < kept.x1 && kept.y0 < kept.y1;
}

static bool
az_scissor_hits_tile(const az_scissor_desc_t *s, uint32_t x0, uint32_t y0,
    uint32_t x1, uint32_t y1)
{
	return s->width && s->height && s->x <= x1 && s->y <= y1 &&
	    (uint64_t)s->x + s->width > x0 && (uint64_t)s->y + s->height > y0;
}

static bool
az_rects_overlap(const az_damage_rect_t *a, const az_damage_rect_t *b)
{
	return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

/* Keep all state and draw dependencies through the last draw touching this
 * tile. LOAD, CLEAR and STORE live outside the shared IB and still execute. */
static uint32_t
az_tile_prefix_dw(const az_tile_draw_tail_t *tail, uint32_t x0, uint32_t y0,
    uint32_t x1, uint32_t y1)
{
	uint32_t slot = tail->next;
	for (uint32_t i = 0; i < tail->count; ++i) {
		slot = (slot + AZ_TILE_TAIL_RUNS - 1u) % AZ_TILE_TAIL_RUNS;
		const az_scissor_desc_t *s = &tail->runs[slot].scissor;
		if (az_scissor_hits_tile(s, x0, y0, x1, y1))
			return tail->runs[slot].end_dw;
	}
	return tail->prefix_dw;
}

static void
az_emit_ib_slice(az_gpu_t *gpu, uint64_t base, uint32_t first_dw, uint32_t end_dw)
{
	if (first_dw == end_dw) return;
	az_cmd_emit_pkt7(gpu, AZ_PM4_INDIRECT_BUFFER, 3u);
	az_cmd_emit_qw(gpu, base + (uint64_t)first_dw * sizeof(uint32_t));
	az_cmd_emit_dw(gpu, end_dw - first_dw);
}

/* The same IB may be entered at any dword-aligned packet boundary. Split
 * around direct draw packets only. Registers, resource bindings and cache
 * barriers emitted before an invisible draw still reach subsequent draws. */
static uint32_t
az_emit_tile_draw_ib(az_gpu_t *gpu, const az_tile_draw_tail_t *tail, uint64_t base,
    uint32_t size_dw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
    uint32_t tile_index, uint32_t split_limit, uint32_t *coalesced_draws, uint32_t *extra_draws,
    uint32_t *extra_calls, uint32_t *dead_scratch_draws)
{
	uint32_t first = 0u, skipped = 0u, splits = 0u;
	if (tail && tail->collect_cuts) {
		for (uint32_t i = 0; i < tail->cut_count; ++i) {
			if (tail->cuts[i].end_dw > size_dw) break;
			const bool touches = az_scissor_hits_tile(&tail->cuts[i].scissor, x0, y0, x1, y1);
			const bool scratch_dead = tail->scratch_cols && tail->cuts[i].only_scratch &&
			    tail->last_scratch_read[tile_index] <= tail->cuts[i].end_dw;
			if (touches && !scratch_dead) continue;
			if (first != tail->cuts[i].first_dw) {
				if (splits == split_limit) break;
				az_emit_ib_slice(gpu, base, first, tail->cuts[i].first_dw);
				splits++;
			}
			first = tail->cuts[i].end_dw;
			skipped += tail->cuts[i].draws;
			if (touches && scratch_dead) *dead_scratch_draws += tail->cuts[i].draws;
			if (splits > AZ_TILE_MAX_SPLITS) *extra_draws += tail->cuts[i].draws;
			*coalesced_draws += tail->cuts[i].draws - 1u;
		}
	}
	az_emit_ib_slice(gpu, base, first, size_dw);
	if (splits > AZ_TILE_MAX_SPLITS) *extra_calls += splits-AZ_TILE_MAX_SPLITS;
	return skipped;
}

/* Compare the same number of tiles. A wide horizontal scissor usually
 * crosses fewer one-column tiles. Include narrow vertical draws in the
 * comparison as they can have the opposite effect. Each grid uses the
 * normal GMEM layout and the existing framebuffer-fetch descriptors. */
static uint32_t
az_gmem_choose_row_tiles(const az_cmd_begin_render_pass_t *rp, const az_gmem_exec_opts_t *opts,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, uint32_t draws, uint32_t budget,
    az_gmem_plan_t *plan)
{
	if (!opts || !opts->tile_prefix_safe || !opts->has_fbfetch || !opts->has_dirty_rect ||
	    opts->region_count || opts->store0_bounds || opts->dirty_x0 || opts->dirty_y0 ||
	    opts->dirty_x1 != plan->fb_w || opts->dirty_y1 != plan->fb_h ||
	    plan->nx != 2u || plan->ny < 2u || draws < 12u || draws > 256u ||
	    rp->color_mask != 3u || rp->has_depth_stencil || rp->sample_count != 1u ||
	    !rp->colors[0].tex || !rp->colors[1].tex || rp->colors[0].tex->is_memoryless ||
	    !rp->colors[1].tex->is_memoryless || rp->colors[0].tex->layout.fmt.block_bytes != 4u ||
	    rp->colors[1].tex->layout.fmt.block_bytes != 4u || !az_gmem_color_edges_fast(rp))
		return 0u;

	const uint32_t width = az_gmem_align_up(plan->fb_w, AZ_A740_TILE_ALIGN_W);
	if (width > AZ_A740_TILE_MAX_W) return 0u;
	const uint32_t rows = plan->nx * plan->ny;
	const uint32_t old_area = plan->tile_w * plan->tile_h;
	const uint32_t height = (old_area / width / AZ_A740_TILE_ALIGN_H) * AZ_A740_TILE_ALIGN_H;
	if (!height || height > AZ_A740_TILE_MAX_H || (plan->fb_h + height - 1u) / height != rows)
		return 0u;

	int delta = 0, saved = 0;
	for (uint32_t i = 0u; i < cmd_count; ++i) {
		const az_cmd_hdr_t *h = cmds[i];
		if (h->op == AZ_OP_SET_SCISSOR) {
			const az_cmd_set_scissor_t *change = (const az_cmd_set_scissor_t *)h;
			if (change->count != 1u) return 0u;
			const az_scissor_desc_t *s = &change->scissors[0];
			delta = 0;
			if (!s->width || !s->height || s->x >= plan->fb_w || s->y >= plan->fb_h) continue;
			const uint32_t x1 = s->x + (s->width < plan->fb_w-s->x ? s->width : plan->fb_w-s->x) - 1u;
			const uint32_t y1 = s->y + (s->height < plan->fb_h-s->y ? s->height : plan->fb_h-s->y) - 1u;
			if (!s->x && !s->y && x1 == plan->fb_w-1u && y1 == plan->fb_h-1u) continue;
			const uint32_t columns = 1u + x1/plan->tile_w - s->x/plan->tile_w;
			const uint32_t old_rows = 1u + y1/plan->tile_h - s->y/plan->tile_h;
			const uint32_t new_rows = 1u + y1/height - s->y/height;
			delta = (int)(columns * old_rows) - (int)new_rows;
		} else if (h->op == AZ_OP_DRAW || h->op == AZ_OP_DRAW_INDEXED) {
			saved += delta;
		}
	}
	if (saved < 8 || saved < (int)(draws / 4u)) return 0u;

	az_gmem_plan_t next = *plan;
	if (!az_gmem_fit_offsets(width * height, budget, rp, &next, next.color_gmem_off,
	    &next.depth_gmem_off, &next.stencil_gmem_off, &next.used_gmem_bytes)) return 0u;
	next.tile_w = width;
	next.tile_h = height;
	next.nx = 1u;
	next.ny = rows;
	*plan = next;
	return (uint32_t)saved;
}

/* Only consume a mask on its exact grid. A finer grid fits the same GMEM
 * budget but requires recalculating all attachment offsets. */
static bool
az_gmem_use_visibility_grid(const az_gmem_tile_visibility_t *v, const az_cmd_begin_render_pass_t *rp,
    uint32_t budget, az_gmem_plan_t *plan)
{
	if (!v || !v->buffer || !v->buffer->bo.handle || !v->buffer->bo.iova ||
	    v->width != plan->fb_w || v->height != plan->fb_h ||
	    !v->tile_w || !v->tile_h || v->tile_w > AZ_A740_TILE_MAX_W || v->tile_h > AZ_A740_TILE_MAX_H ||
	    v->tile_w % AZ_A740_TILE_ALIGN_W || v->tile_h % AZ_A740_TILE_ALIGN_H ||
	    (v->mask_offset & 3u) || (uint64_t)v->mask_offset+4u > v->buffer->length ||
	    rp->has_depth_stencil || rp->visibility_buf || rp->array_length > 1u)
		return false;
	for (unsigned i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; ++i)
		if ((rp->color_mask & (1u << i)) && (!rp->colors[i].tex ||
		    rp->colors[i].tex->layout.fmt.block_bytes != 4u)) return false;
	const uint32_t nx = (plan->fb_w-1u)/v->tile_w+1u, ny = (plan->fb_h-1u)/v->tile_h+1u;
	if ((uint64_t)nx*ny > 32u) return false;
	if (v->per_draw && !v->stream_pitch) return false;
	if (v->stream_pitch && (v->stream_pitch <= AZ_VSC_PAD || v->stream_pitch > AZ_VSC_PITCH ||
	    (v->stream_pitch & 63u) || v->mask_offset != AZ_VSC_EFFECTIVE ||
	    v->buffer->length < AZ_VSC_BYTES)) return false;
	if (v->mark_offset && ((v->mark_offset & 3u) ||
	    (uint64_t)v->mark_offset+nx*ny*4u > v->buffer->length ||
	    (v->mark_offset <= v->mask_offset && v->mask_offset-v->mark_offset < nx*ny*4u))) return false;
	az_gmem_plan_t next = *plan;
	if (!az_gmem_fit_offsets(v->tile_w*v->tile_h, budget, rp, &next, next.color_gmem_off,
	    &next.depth_gmem_off, &next.stencil_gmem_off, &next.used_gmem_bytes)) return false;
	next.tile_w=v->tile_w; next.tile_h=v->tile_h; next.nx=nx; next.ny=ny;
	*plan=next;
	return true;
}

/* Record the same VS, vertex buffers, index parameters and raster state as the
 * uncut rendering list. Fragment resources have no role in visibility. Both
 * indirect buffers stay pinned until the last tile has used them. */
static int
az_gmem_capture_binning(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, uint64_t *ib, uint32_t *length)
{
	int rc = az_batch_begin_capture(ctx, 4096u);
	if (rc) return rc;
	az_fb_read_ctx_t geo = {.rp=rp,.binning_only=true};
	rc = az_pm4_3d_record_pass_draws(ctx, rp, cmds, cmd_count, &geo);
	const uint32_t *words = NULL;
	int end = az_batch_end_capture_view(ctx, &words, length);
	if (rc || end) return rc ? rc : end;
	if (!words || !*length || *length > 0xfffffu) return -E2BIG;
	return az_batch_upload_bytes(ctx, words, *length * sizeof(*words), 64u, ib);
}

static void
az_vsc_stamp_at(az_gpu_t *gpu, uint64_t address)
{
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0);
	az_vsc_copy_regs(gpu, 0x0980u | (1u << 30), 2u, address);
}

/* The caller has reserved a whole tile in this command BO. Scratch word
 * zero contains the effective mask, including the all-tiles overflow rule. */
static uint32_t
az_gmem_begin_occupied(az_gpu_t *gpu, uint32_t slot)
{
	az_vsc_packet(gpu, AZ_VSC_CP_REG_TEST, (1u<<18) | (slot<<20) | (1u<<25));
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_COND_REG_EXEC, 2u);
	az_cmd_emit_dw(gpu, 1u<<28);
	az_cmd_emit_dw(gpu, 0u);
	return gpu->cmd_head_dw;
}

static void
az_gmem_end_occupied(az_gpu_t *gpu, uint32_t start)
{
	if (start)
		((uint32_t *)gpu->cmd_bo.cpu_ptr)[start-1u] = gpu->cmd_head_dw-start;
}

int
az_exec_render_pass_gmem(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, uint32_t draw_count,
    const az_gmem_exec_opts_t *opts, bool *out_fallback_sysmem)
{
	az_gmem_last_moved_pm = 0u;
	if (out_fallback_sysmem != NULL) *out_fallback_sysmem = false;
	if (ctx == NULL || rp == NULL) return -EINVAL;

	az_gpu_t *gpu = az_batch_gpu(ctx);
	const bool has_fbfetch = (opts != NULL && opts->has_fbfetch);
	const uint32_t usable_bytes = az_gmem_usable_bytes(gpu);
	const uint32_t first_flush_seq = az_batch_get_flush_seq(ctx);

	az_gmem_plan_t plan;
	if (!az_a740_calc_gmem_plan(rp, usable_bytes, &plan)) {
		if (out_fallback_sysmem != NULL) *out_fallback_sysmem = true;
		return 0;
	}

	/* 预统计受 Dirty Rect 裁剪后实际需要执行的 Tile 数，局部更新可跳过 75%~90% 无交集 Tile */
	const uint32_t row_pairs_saved = az_gmem_choose_row_tiles(rp, opts, cmds, cmd_count,
	    draw_count, usable_bytes, &plan);
	const az_gmem_tile_visibility_t *vis = opts ? opts->visibility : NULL;
	if (vis && !az_gmem_use_visibility_grid(vis, rp, usable_bytes, &plan)) vis = NULL;
	const bool can_clip_tiles = az_gmem_can_clip_dirty_tiles(rp, &plan, draw_count, opts);
	const az_damage_rect_t *store0 = can_clip_tiles ? opts->store0_bounds : NULL;
	uint32_t store0_skipped_tiles = 0u;
	uint64_t store0_trimmed_px = 0u;
	uint32_t tiles_to_run = 0u;
	for (uint32_t ty = 0u; ty < plan.ny; ty++) {
		const uint32_t y1 = ty * plan.tile_h;
		const uint32_t y2 = ((y1 + plan.tile_h) < plan.fb_h ? (y1 + plan.tile_h) : plan.fb_h) - 1u;
		for (uint32_t tx = 0u; tx < plan.nx; tx++) {
			const uint32_t x1 = tx * plan.tile_w;
			const uint32_t x2 = ((x1 + plan.tile_w) < plan.fb_w ? (x1 + plan.tile_w) : plan.fb_w) - 1u;
			az_damage_rect_t damage;
			if (can_clip_tiles && !az_gmem_tile_damage(opts, x1, y1, x2+1u, y2+1u, &damage)) {
				continue;
			}
			if (store0 && !az_rects_overlap(store0, &damage)) {
				store0_skipped_tiles++;
				continue;
			}
			tiles_to_run++;
		}
	}
	if (tiles_to_run == 0u) {
		return 0;
	}
	az_screen_sample_t *screen_sample = rp->color_mask == 3u ? az_batch_screen_sample(ctx) : NULL;
	if (screen_sample) screen_sample->tiles = tiles_to_run;

	/* 若有绘制命令：单次录制 Draw PM4；多 Tile 时上传 1 份 IB2 (CP_INDIRECT_BUFFER 0x3f) 消除 N× 内联膨胀与中途拆批 */
	const uint32_t *cap_dw = NULL;
	uint32_t cap_cnt = 0u;
	uint64_t ib2_iova = 0ULL;
	uint64_t bin_ib = 0;
	uint32_t bin_dw = 0, sample_cookie = 0, visited_slots = 0;
	az_gmem_tile_visibility_t screen_vis = {0};
	az_screen_sample_t phase_draws;
	uint32_t phase_ordinal = UINT32_MAX, phase_slot = UINT32_MAX;
	bool use_ib2 = false;
	bool app_vsc_used = false;
	uint32_t stack_tracked_bos[AZ_GMEM_STACK_TRACKED_BOS];
	uint32_t stack_tracked_bo_flags[AZ_GMEM_STACK_TRACKED_BOS];
	uint32_t *tracked_bos = stack_tracked_bos;
	uint32_t *tracked_bo_flags = stack_tracked_bo_flags;
	uint32_t tracked_bo_cnt = 0u;
	uint32_t tracked_upload_mask = 0u;

	az_fb_read_ctx_t fb_ctx;
	memset(&fb_ctx, 0, sizeof(fb_ctx));
	az_tile_draw_tail_t tail;
	/* The compositor also replays short, scissored passes on eight tiles.
	 * Limit their indirect-buffer calls independently of long draw lists. */
	const bool mid_replay = tiles_to_run >= 8u && draw_count >= 6u && draw_count < 64u;
	if (tiles_to_run >= 2u && opts && opts->tile_prefix_safe) {
		tail.next = tail.count = tail.prefix_dw = 0u;
		tail.cut_count = 0u;
		tail.scratch_cols = 0u;
		if (opts->scratch_liveness && plan.nx * plan.ny == 8u) {
			tail.scratch_cols = plan.nx;
			tail.scratch_rows = plan.ny;
			tail.tile_width = plan.tile_w;
			tail.tile_height = plan.tile_h;
			memset(tail.last_scratch_read, 0, sizeof(tail.last_scratch_read));
		}
		tail.collect_cuts = draw_count >= 64u || mid_replay || tail.scratch_cols;
		fb_ctx.draw_tail = &tail;
	}
	fb_ctx.rp = rp;
	fb_ctx.screen_sample = screen_sample;
	fb_ctx.scratch_read_scissor = opts ? opts->scratch_read_scissor : NULL;
	fb_ctx.is_gmem = true;
	/* The tile prologue completes this LOAD or CLEAR, invalidates UCHE and
	 * issues WFI before entering the captured draw stream on every tile. */
	fb_ctx.color0_ready_at_tile_start = has_fbfetch && (rp->color_mask & 1u) &&
	    rp->colors[0].tex && !rp->colors[0].tex->is_memoryless && rp->colors[0].tex->bo_handle &&
	    (rp->colors[0].load_action == AZ_MTL_LOAD_LOAD || rp->colors[0].load_action == AZ_MTL_LOAD_CLEAR);
	fb_ctx.gmem_base = (gpu->gmem_base != 0ULL) ? gpu->gmem_base : AZ_A740_GMEM_BASE;
	fb_ctx.fb_w = plan.fb_w;
	fb_ctx.fb_h = plan.fb_h;
	fb_ctx.tile_w = plan.tile_w;
	memcpy(fb_ctx.color_gmem_off, plan.color_gmem_off, sizeof(fb_ctx.color_gmem_off));

	az_batch_set_upload_pin(ctx, true);
	if (draw_count > 0u) {
		if (!vis && opts && opts->screen_visibility && tiles_to_run >= 4u && plan.nx*plan.ny <= 32u) {
			az_buf_t *buf = az_batch_screen_vsc(ctx, draw_count, opts->timed_screen_binned != NULL, &sample_cookie);
			if (buf) {
				screen_vis = (az_gmem_tile_visibility_t){buf, plan.fb_w, plan.fb_h,
				    plan.tile_w, plan.tile_h, AZ_VSC_EFFECTIVE,
				    sample_cookie ? AZ_VSC_DRAW_MARKS : 0u, AZ_VSC_PITCH, true};
				vis = &screen_vis;
				/* Both recordings must see the same draw order and scissors. */
				fb_ctx.scratch_read_scissor = NULL;
				fb_ctx.draw_tail = NULL;
				/* Alternate controls and phase probes. Rotate one tile per
				 * detailed pass. Never drain the other tiles for a timestamp. */
				if (sample_cookie && !((sample_cookie-1u) & 64u)) {
					phase_ordinal = ((sample_cookie-1u) / 128u) % tiles_to_run;
					if (!fb_ctx.screen_sample) {
						memset(&phase_draws, 0, sizeof(phase_draws));
						fb_ctx.screen_sample = &phase_draws;
					}
				}
			}
		} else if (!vis && opts && opts->app_visibility && tiles_to_run >= 4u && plan.nx*plan.ny <= 32u) {
			az_buf_t *buf = az_batch_app_vsc(ctx, draw_count);
			if (buf) {
				screen_vis = (az_gmem_tile_visibility_t){buf, plan.fb_w, plan.fb_h,
				    plan.tile_w, plan.tile_h, AZ_VSC_EFFECTIVE,
				    0u, AZ_VSC_PITCH, true};
				vis = &screen_vis;
				app_vsc_used = true;
				fb_ctx.scratch_read_scissor = NULL;
				fb_ctx.draw_tail = NULL;
			}
		}
		int rc = az_batch_begin_capture(ctx, 4096u);
		if (rc != 0) {
			az_batch_set_upload_pin(ctx, false);
			return rc;
		}
		rc = az_pm4_3d_record_pass_draws(ctx, rp, cmds, cmd_count, &fb_ctx);
		int end_rc = az_batch_end_capture_view(ctx, &cap_dw, &cap_cnt);
		if (rc != 0 || end_rc != 0) {
			az_batch_set_upload_pin(ctx, false);
			return (rc != 0) ? rc : end_rc;
		}
		if (fb_ctx.draw_tail) {
			uint32_t last = tail.count ? tail.runs[(tail.next + AZ_TILE_TAIL_RUNS - 1u) %
			    AZ_TILE_TAIL_RUNS].end_dw : tail.prefix_dw;
			/* A new encoder epilogue must run on every tile until modeled. */
			if (last != cap_cnt) fb_ctx.draw_tail = NULL;
		}
		if (cap_cnt > 0u && cap_dw != NULL && tiles_to_run >= 2u && cap_cnt >= 64u &&
		    cap_cnt <= 0x000fffffu) {
			if (az_batch_upload_bytes(ctx, cap_dw, cap_cnt * 4u, 64u, &ib2_iova) == 0 && ib2_iova != 0ULL) {
				use_ib2 = true;
				cap_dw = NULL;
			}
		}
		if (!use_ib2 && cap_cnt + 512u >= gpu->cmd_cap_dw) {
			/* 极端巨型 Pass 且无法上传 IB2 时，安全回退流式 Sysmem */
			az_batch_set_upload_pin(ctx, false);
			if (out_fallback_sysmem != NULL) *out_fallback_sysmem = true;
			return 0;
		}
		if (vis && vis->stream_pitch) {
			/* A second capture invalidates cap_dw. The normal IB must already
			 * have its own upload. Never issue a predicate without its producer. */
			if (!use_ib2 || az_gmem_capture_binning(ctx, rp, cmds, cmd_count, &bin_ib, &bin_dw) || !bin_ib) {
				vis = NULL;
				app_vsc_used = false;
				sample_cookie = 0;
				phase_ordinal = UINT32_MAX;
				bin_ib = 0;
			}
		}
		if (vis) {
			rc = az_batch_add_bo_rw(ctx, vis->buffer->bo.handle, vis->stream_pitch || vis->mark_offset);
			if (rc) { az_batch_set_upload_pin(ctx, false); return rc; }
			az_batch_touch_buf(ctx, vis->buffer);
		}
		/* 在 IB2 上传完成后再做 refs 快照；常规 Pass 走 512 栈数组 0 malloc，超 512 自动堆扩至 2048 槽 */
		int snap_rc = az_batch_snapshot_refs_rw(ctx, tracked_bos, tracked_bo_flags,
		    AZ_GMEM_STACK_TRACKED_BOS, &tracked_bo_cnt, &tracked_upload_mask);
		if (snap_rc == -ENOSPC) {
			uint32_t *hb = (uint32_t *)malloc(AZ_GMEM_MAX_TRACKED_BOS * sizeof(uint32_t));
			uint32_t *hf = (uint32_t *)malloc(AZ_GMEM_MAX_TRACKED_BOS * sizeof(uint32_t));
			if (hb != NULL && hf != NULL) {
				tracked_bos = hb;
				tracked_bo_flags = hf;
				snap_rc = az_batch_snapshot_refs_rw(ctx, tracked_bos, tracked_bo_flags,
				    AZ_GMEM_MAX_TRACKED_BOS, &tracked_bo_cnt, &tracked_upload_mask);
			} else {
				free(hb);
				free(hf);
			}
		}
		if (snap_rc != 0) {
			if (tracked_bos != stack_tracked_bos) {
				free(tracked_bos);
				free(tracked_bo_flags);
			}
			az_batch_set_upload_pin(ctx, false);
			if (out_fallback_sysmem != NULL) *out_fallback_sysmem = true;
			return 0;
		}
	}

	/* 登记本 GMEM Pass 涉及的全部实存渲染附件（跳过零 BO 的 Memoryless 附件） */
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) continue;
		if (rp->colors[i].tex != NULL && rp->colors[i].tex->bo_handle != 0u) {
			az_batch_touch_tex(ctx, rp->colors[i].tex);
		}
		if (rp->colors[i].resolve_tex != NULL && rp->colors[i].resolve_tex->bo_handle != 0u) {
			az_batch_touch_tex(ctx, rp->colors[i].resolve_tex);
		}
	}
	if (plan.has_depth && rp->depth.tex != NULL) {
		if (rp->depth.tex->bo_handle != 0u) az_batch_touch_tex(ctx, rp->depth.tex);
		if (rp->depth.resolve_tex != NULL && rp->depth.resolve_tex->bo_handle != 0u) {
			az_batch_touch_tex(ctx, rp->depth.resolve_tex);
		}
	}
	if (plan.has_separate_stencil && plan.stencil_tex != NULL && plan.stencil_tex->bo_handle != 0u) {
		az_batch_touch_tex(ctx, plan.stencil_tex);
	}

	uint32_t last_seq = az_batch_get_flush_seq(ctx);
	int rc = 0;
	if (bin_ib) {
		rc = az_pm4_ensure_gfx_static_init(ctx);
		if (!rc) {
			az_batch_end_r2d_if_active(ctx);
			rc = az_batch_reserve_dw(ctx, 512u);
		}
		if (!rc && last_seq != az_batch_get_flush_seq(ctx)) {
			rc = az_batch_restore_refs_rw(ctx, tracked_bos, tracked_bo_flags, tracked_bo_cnt, tracked_upload_mask);
			last_seq = az_batch_get_flush_seq(ctx);
		}
		if (!rc) {
			const uint64_t base = vis->buffer->bo.iova;
			if (sample_cookie) {
				az_cmd_emit_pkt7(gpu, AZ_PM4_MEM_WRITE, 34u);
				az_cmd_emit_qw(gpu, base+AZ_VSC_DRAW_MARKS);
				for (unsigned slot=0; slot<32u; ++slot) az_cmd_emit_dw(gpu, 0);
				az_vsc_stamp_at(gpu, base+AZ_VSC_CLOCK);
			}
			/* r698: Binning Pass 严禁继承前一 Pass 残留的 MSAA 状态，先清零 RAS/DEST_MSAA_CNTL */
			az_emit32(gpu, AZ_REG_TPL1_RAS_MSAA_CNTL, 0u);
			az_emit32(gpu, AZ_REG_TPL1_DEST_MSAA_CNTL, 1u << 2);
			az_emit32(gpu, AZ_REG_GRAS_SC_RAS_MSAA_CNTL, 0u);
			az_emit32(gpu, AZ_REG_GRAS_SC_DEST_MSAA_CNTL, 1u << 2);
			az_emit32(gpu, AZ_REG_RB_RAS_MSAA_CNTL, 0u);
			az_emit32(gpu, AZ_REG_RB_DEST_MSAA_CNTL, 1u << 2);
			az_vsc_begin(gpu, base, vis->stream_pitch, plan.fb_w, plan.fb_h,
			    plan.tile_w, plan.tile_h, plan.nx, plan.ny);
			az_emit_ib_slice(gpu, bin_ib, 0u, bin_dw);
			az_vsc_complete(gpu, base, vis->stream_pitch, vis->per_draw);
			az_vsc_restore(gpu);
			if (sample_cookie) az_vsc_stamp_at(gpu, base+AZ_VSC_CLOCK+8u);
		}
	}
	if (!rc) rc = az_gmem_emit_pass_preamble(ctx, rp, &plan);
	if (rc == 0) {
		const uint32_t pre_seq = az_batch_get_flush_seq(ctx);
		if (pre_seq != last_seq) {
			rc = az_batch_restore_refs_rw(ctx, tracked_bos, tracked_bo_flags,
			    tracked_bo_cnt, tracked_upload_mask);
			if (rc == 0) {
				rc = az_gmem_emit_pass_preamble(ctx, rp, &plan);
				last_seq = az_batch_get_flush_seq(ctx);
			}
		}
	}
	if (rc != 0) {
		if (tracked_bos != stack_tracked_bos) {
			free(tracked_bos);
			free(tracked_bo_flags);
		}
		az_batch_set_upload_pin(ctx, false);
		return rc;
	}

	const uint32_t binw = (plan.tile_w >> 5) & 0x3fu;
	const uint32_t binh = (plan.tile_h >> 4) & 0x7fu;
	const uint32_t bin_cntl = binw | (binh << 8) | (1u << 21); /* RENDERING_PASS(0) | FORCE_LRZ_WRITE_DIS */
	const uint32_t bin_cntl2 = binw | (binh << 8);
	const uint32_t aligned_fb_w = az_gmem_align_up(plan.fb_w, AZ_A740_GMEM_ALIGN_W);
	const uint32_t aligned_fb_h = az_gmem_align_up(plan.fb_h, AZ_A740_GMEM_ALIGN_H);
	/* r473 Tile 内裁剪开关：默认开，AZ_GMEM_INNER_CLIP=0 关闭 */
	static int s_inner_clip = -1;
	if (s_inner_clip < 0) {
		const char *e = getenv("AZ_GMEM_INNER_CLIP");
		s_inner_clip = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	const bool clip_inner = (s_inner_clip == 1);
	uint64_t gmem_px_moved = 0u;
	uint32_t cp_blit_store_cnt = 0u;
	uint64_t skipped_draw_dw = 0;
	uint32_t skipped_middle_draws = 0u;
	uint32_t dead_scratch_draws = 0u;
	uint32_t coalesced_draws = 0u;
	/* On high-replay passes the 16th noncontiguous cut left valid, off-tile
	 * draw packets in the remaining IB. Bound extra calls and their reservation together. */
	uint32_t split_limit = AZ_TILE_MAX_SPLITS;
	if (mid_replay) split_limit = 8u;
	else if (tiles_to_run >= 8u && draw_count >= 64u) split_limit *= 2u;
	uint32_t extra_draws = 0u, extra_calls = 0u;

	/* 预先计算当前 RenderPass 涉及的高频 BO 确保全部挂在当前 Batch */
	/* Without a fragment, a single-sample LOAD followed by STORE preserves
	 * the pixels already in memory. A second memoryless discard/discard
	 * attachment adds no external obligation. CLEAR and resolve stay unconditional. */
	const az_pass_attachment_t *keep = &rp->colors[0], *tmp = &rp->colors[1];
	const bool conditional_io = bin_ib && vis && vis->per_draw && !rp->has_depth_stencil &&
	    !rp->visibility_buf && rp->array_length <= 1u && rp->sample_count == 1u &&
	    (rp->color_mask == 1u || (rp->color_mask == 3u && tmp->tex && tmp->tex->is_memoryless &&
	    !tmp->resolve_tex && tmp->load_action == AZ_MTL_LOAD_DONT_CARE && tmp->store_action == AZ_MTL_STORE_DONT_CARE)) &&
	    keep->tex && !keep->tex->is_memoryless && keep->tex->bo_handle && !keep->resolve_tex &&
	    keep->load_action == AZ_MTL_LOAD_LOAD && keep->store_action == AZ_MTL_STORE_STORE;
	uint32_t visibility_seq = UINT32_MAX;
	for (uint32_t ty = 0; ty < plan.ny && rc == 0; ty++) {
		for (uint32_t step_x = 0; step_x < plan.nx && rc == 0; step_x++) {
			const uint32_t tx = ((ty & 1u) == 0u) ? step_x : (plan.nx - 1u - step_x);
			const uint32_t x1 = tx * plan.tile_w;
			const uint32_t y1 = ty * plan.tile_h;
			const uint32_t x2 = ((x1 + plan.tile_w) < plan.fb_w ? (x1 + plan.tile_w) : plan.fb_w) - 1u;
			const uint32_t y2 = ((y1 + plan.tile_h) < plan.fb_h ? (y1 + plan.tile_h) : plan.fb_h) - 1u;
			const uint32_t tw_cur = x2 - x1 + 1u;
			const uint32_t th_cur = y2 - y1 + 1u;

			az_damage_rect_t damage;
			if (can_clip_tiles && !az_gmem_tile_damage(opts, x1, y1, x2+1u, y2+1u, &damage)) {
				continue;
			}
			if (store0 && !az_rects_overlap(store0, &damage)) continue;

			/*
			 * r473 Tile 内脏矩形裁剪：Load / Store 只搬运 Tile∩Dirty（16x4 对齐外扩）。
			 * 本 Pass 全部 Draw 的像素都在 Dirty 内（Dirty = 各 Draw Viewport∩Scissor 的并集），
			 * 框外 GMEM 既不被绘制、也不写回，内存中的旧像素保持不变；
			 * 实测主屏局部 Pass 的固定开销约 700us 几乎全是整 Tile Load+Store。
			 */
			uint32_t cx1 = x1, cy1 = y1, cx2 = x2, cy2 = y2;
			if (can_clip_tiles && clip_inner) {
				uint32_t ix1 = damage.x0, iy1 = damage.y0;
				uint32_t ix2 = damage.x1 - 1u, iy2 = damage.y1 - 1u;
				ix1 &= ~15u;
				iy1 &= ~3u;
				if (ix1 < x1) ix1 = x1;
				if (iy1 < y1) iy1 = y1;
				ix2 = ((ix2 + 16u) & ~15u) - 1u;
				iy2 = ((iy2 + 4u) & ~3u) - 1u;
				if (ix2 > x2) ix2 = x2;
				if (iy2 > y2) iy2 = y2;
				if (ix1 <= ix2 && iy1 <= iy2) {
					cx1 = ix1; cy1 = iy1; cx2 = ix2; cy2 = iy2;
				}
			}
			const uint32_t cw_cur = cx2 - cx1 + 1u;
			const uint32_t ch_cur = cy2 - cy1 + 1u;
			const uint32_t cxy1 = (cx1 & 0x3fffu) | ((cy1 & 0x3fffu) << 16);
			gmem_px_moved += (uint64_t)cw_cur * (uint64_t)ch_cur;
			(void)tw_cur;
			(void)th_cur;

			const uint32_t extra_ib_dw = use_ib2 && fb_ctx.draw_tail && tail.cut_count ?
			    4u * split_limit : 0u;
			const uint32_t need_dw = 1536u + (use_ib2 ? 8u + extra_ib_dw : cap_cnt);
			rc = az_batch_reserve_dw(ctx, need_dw);
			if (rc != 0) break;

			/* 跨批自动刷新检测：如刚提交过前批，立刻恢复 BO 与 GMEM 前导态 */
			const uint32_t cur_seq = az_batch_get_flush_seq(ctx);
			if (cur_seq != last_seq) {
				rc = az_batch_restore_refs_rw(ctx, tracked_bos, tracked_bo_flags,
				    tracked_bo_cnt, tracked_upload_mask);
				if (rc != 0) break;
				rc = az_gmem_emit_pass_preamble(ctx, rp, &plan);
				if (rc != 0) break;
				last_seq = az_batch_get_flush_seq(ctx);
				rc = az_batch_reserve_dw(ctx, need_dw);
				if (rc != 0) break;
			}

			/* 1. Tile Start */
			az_cmd_emit_pkt7(gpu, AZ_PM4_SET_MARKER, 1u);
			az_cmd_emit_dw(gpu, AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START | AZ_PM4_SET_MARKER_USES_GMEM);
			az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
			az_cmd_emit_dw(gpu, 0u);

			az_emit32(gpu, AZ_REG_GRAS_UNKNOWN_8110, 2u);
			az_emit32(gpu, AZ_REG_GRAS_SC_CNTL, 2u); /* 每 Tile 入口重置 SINGLE_PRIM_MODE 与录制初始态一致 */
			az_emit32(gpu, AZ_REG_RB_BIN_CONTROL, bin_cntl);
			az_emit32(gpu, AZ_REG_RB_BIN_CONTROL2, bin_cntl2);
			az_emit32(gpu, AZ_REG_GRAS_BIN_CONTROL, bin_cntl);
			az_emit32(gpu, AZ_REG_VFD_MODE_CNTL, 0u);

			const uint32_t xy1 = (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16);
			const uint32_t xy2 = (x2 & 0x3fffu) | ((y2 & 0x3fffu) << 16);
			az_emit32(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL, xy1);
			az_emit32(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR, xy2);
			az_emit32(gpu, AZ_REG_SP_WINDOW_OFFSET, xy1);
			az_emit32(gpu, AZ_REG_RB_WINDOW_OFFSET, xy1);
			az_emit32(gpu, AZ_REG_RB_RESOLVE_WINDOW_OFFSET, xy1);
			az_emit32(gpu, AZ_REG_TPL1_WINDOW_OFFSET, xy1);
			az_emit32(gpu, AZ_REG_TPL1_A2D_WINDOW_OFFSET, xy1);
			az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_1, xy1); /* GRAS_A2D_SCISSOR_TL */
			az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_2, xy2); /* GRAS_A2D_SCISSOR_BR */

			az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 1u);
			az_cmd_emit_dw(gpu, 1u);
			az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_MODE, 1u);
			az_cmd_emit_dw(gpu, 0u);

			const uint32_t slot = ty*plan.nx + tx;
			if (vis && cap_cnt && visibility_seq != last_seq) {
				az_cmd_emit_pkt7(gpu, AZ_VSC_CP_MEM_TO_SCRATCH, 4u);
				az_cmd_emit_dw(gpu, 1u); az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_qw(gpu, vis->buffer->bo.iova + vis->mask_offset);
				if (vis->per_draw) {
					az_cmd_emit_pkt7(gpu, AZ_VSC_CP_MEM_TO_SCRATCH, 4u);
					az_cmd_emit_dw(gpu, 1u); az_cmd_emit_dw(gpu, 1u);
					az_cmd_emit_qw(gpu, vis->buffer->bo.iova + AZ_VSC_STREAM_TILES);
				}
				visibility_seq = last_seq;
			}
			uint64_t tile_clock = 0;
			if (phase_ordinal != UINT32_MAX && phase_ordinal-- == 0u) {
				phase_slot = slot;
				tile_clock = vis->buffer->bo.iova + AZ_VSC_TILE_CLOCK;
				az_vsc_stamp_at(gpu, tile_clock);
			}
			uint32_t load_guard = conditional_io ? az_gmem_begin_occupied(gpu,slot) : 0u;
			/* 2. Tile Clear / Load (RB_BLIT_SCISSOR 按 16x4 对齐且不超过 Tile 尺寸；r473 起只覆盖 Tile∩Dirty) */
			uint32_t b_x2 = cx1 + az_gmem_align_up(cw_cur, AZ_A740_GMEM_ALIGN_W) - 1u;
			uint32_t b_y2 = cy1 + az_gmem_align_up(ch_cur, AZ_A740_GMEM_ALIGN_H) - 1u;
			if (b_x2 >= aligned_fb_w) b_x2 = aligned_fb_w - 1u;
			if (b_y2 >= aligned_fb_h) b_y2 = aligned_fb_h - 1u;
			az_emit32(gpu, AZ_REG_RB_BLIT_SCISSOR_TL, cxy1);
			az_emit32(gpu, AZ_REG_RB_BLIT_SCISSOR_BR, (b_x2 & 0x3fffu) | ((b_y2 & 0x3fffu) << 16));

			bool any_load_clear = false;
			bool ds_load_clear = false;
			for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
				if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
				const az_pass_attachment_t *att = &rp->colors[i];
				az_tex_t *t = att->tex;
				if (!t->is_memoryless && t->bo_handle != 0u) {
					if ((rc = az_batch_add_bo(ctx, t->bo_handle)) != 0) break;
				}
				const az_fmt_info_t *f = &t->layout.fmt;
				const uint32_t lvl = (att->level < t->layout.mip_count) ? att->level : 0u;
				const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
				const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
				    t->desc.texture_type == AZ_MTL_TEX_3D);
				const uint64_t addr = (!t->is_memoryless && t->bo_handle != 0u)
				    ? (t->iova + mip->offset + (uint64_t)(att->slice + att->depth_plane) * slice_stride)
				    : 0ULL;
				const uint32_t dst_fmt6 = az_a740_mrt_hw_fmt(f);

				if (att->load_action == AZ_MTL_LOAD_CLEAR) {
					uint32_t cdw[4];
					az_gmem_pack_ds_clear_dw(f, 0.0, 0u, false, cdw); /* zero init */
					(void)az_a740_pack_clear_color_dw4(f, att->clear_val, cdw);
					az_gmem_emit_blit_event(gpu, 2u /* CLEAR */, i, false,
					    (f->is_sint || f->is_uint) != 0, 0xfu,
					    dst_fmt6, f->hw_swap, addr, mip->row_bytes, slice_stride,
					    plan.color_gmem_off[i],
					    az_gmem_att_samples(rp, t), az_gmem_att_samples(rp, t), cdw);
					any_load_clear = true;
				} else if (!t->is_memoryless && att->load_action == AZ_MTL_LOAD_LOAD) {
					az_gmem_emit_blit_event(gpu, 3u /* LOAD */, i, false,
					    (f->is_sint || f->is_uint) != 0, 0u,
					    dst_fmt6, f->hw_swap, addr, mip->row_bytes, slice_stride,
					    plan.color_gmem_off[i],
					    az_gmem_att_samples(rp, t), az_gmem_att_samples(rp, t), NULL);
					any_load_clear = true;
				}
				if ((att->store_action == AZ_MTL_STORE_MS_RESOLVE ||
				     att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
				    att->resolve_tex != NULL && att->resolve_tex->bo_handle != 0u) {
					if ((rc = az_batch_add_bo(ctx, att->resolve_tex->bo_handle)) != 0) break;
				}
			}
			if (rc != 0) break;

			if (plan.has_depth && rp->depth.tex != NULL) {
				az_tex_t *dt = rp->depth.tex;
				if (!dt->is_memoryless && dt->bo_handle != 0u) {
					if ((rc = az_batch_add_bo(ctx, dt->bo_handle)) != 0) break;
				}
				if ((rp->depth.store_action == AZ_MTL_STORE_MS_RESOLVE ||
				     rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
				    rp->depth.resolve_tex != NULL && rp->depth.resolve_tex->bo_handle != 0u) {
					if ((rc = az_batch_add_bo(ctx, rp->depth.resolve_tex->bo_handle)) != 0) break;
				}
				const az_fmt_info_t *df = &dt->layout.fmt;
				const uint32_t lvl = (rp->depth.level < dt->layout.mip_count) ? rp->depth.level : 0u;
				const az_tex_mip_layout_t *dm = &dt->layout.mips[lvl];
				const uint64_t daddr = (!dt->is_memoryless && dt->bo_handle != 0u)
				    ? (dt->iova + dm->offset + (uint64_t)rp->depth.slice * dm->slice_bytes)
				    : 0ULL;
				const uint32_t dfmt6_clear = az_gmem_ds_blit_fmt6(df, false, true);
				const uint32_t dfmt6_load = az_gmem_ds_blit_fmt6(df, false, false);
				const uint32_t dsamp = az_gmem_att_samples(rp, dt);

				const bool clear_d = (rp->depth.load_action == AZ_MTL_LOAD_CLEAR);
				const bool clear_s_packed = (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
				    (rp->has_depth_stencil & 2u) != 0u && rp->stencil.load_action == AZ_MTL_LOAD_CLEAR);
				const bool load_d = !dt->is_memoryless && (rp->depth.load_action == AZ_MTL_LOAD_LOAD);
				const bool load_s_packed = !dt->is_memoryless &&
				    (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
				     (rp->has_depth_stencil & 2u) != 0u && rp->stencil.load_action == AZ_MTL_LOAD_LOAD);

				if (clear_d || clear_s_packed) {
					uint32_t dcdw[4];
					const uint32_t s_val = (rp->has_depth_stencil & 2u)
					    ? (uint32_t)rp->stencil.clear_val[0] : (uint32_t)rp->depth.clear_val[0];
					uint32_t cmask = 0xfu;
					if (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
						/* 对齐 Turnip aspect_write_mask：0x91(_AS_R8G8B8A8) 中 RGB(0x7)=Z24, A(0x8)=S8 */
						cmask = (clear_d && clear_s_packed) ? 0xfu : (clear_d ? 0x7u : 0x8u);
					}
					az_gmem_pack_ds_clear_dw(df, rp->depth.clear_val[0], s_val, false, dcdw);
					az_gmem_emit_blit_event(gpu, 2u /* CLEAR */, 8u, true, true, cmask,
					    dfmt6_clear, AZ_SWAP_WZYX, daddr, dm->row_bytes, dm->slice_bytes,
					    plan.depth_gmem_off, dsamp, dsamp, dcdw);
					any_load_clear = true;
					ds_load_clear = true;
				}
				if (load_d || load_s_packed) {
					az_gmem_emit_blit_event(gpu, 3u /* LOAD */, 8u, true, true, 0u,
					    dfmt6_load, AZ_SWAP_WZYX, daddr, dm->row_bytes, dm->slice_bytes,
					    plan.depth_gmem_off, dsamp, dsamp, NULL);
					any_load_clear = true;
					ds_load_clear = true;
				}
			}

			if (plan.has_separate_stencil && plan.stencil_tex != NULL) {
				az_tex_t *st = plan.stencil_tex;
				if (!st->is_memoryless && st->bo_handle != 0u) {
					if ((rc = az_batch_add_bo(ctx, st->bo_handle)) != 0) break;
				}
				uint64_t saddr = 0ULL;
				uint32_t srow = 0u;
				uint64_t sslice_sz = 0ULL;
				const bool st_zero_bo = (st->is_memoryless && st->bo_handle == 0u);
				if (st->layout.has_separate_stencil) {
					if (!st_zero_bo) {
						saddr = st->iova + st->layout.stencil_offset +
						    (uint64_t)plan.stencil_slice * st->layout.stencil_slice_bytes;
					}
					srow = st->layout.stencil_row_bytes;
					sslice_sz = st->layout.stencil_slice_bytes;
				} else {
					const az_tex_mip_layout_t *sm = &st->layout.mips[(plan.stencil_level < st->layout.mip_count) ? plan.stencil_level : 0u];
					if (!st_zero_bo) {
						saddr = st->iova + sm->offset + (uint64_t)plan.stencil_slice * sm->slice_bytes;
					}
					srow = sm->row_bytes;
					sslice_sz = sm->slice_bytes;
				}
				const uint32_t ssamp = az_gmem_att_samples(rp, st);
				if (plan.stencil_load_action == AZ_MTL_LOAD_CLEAR) {
					uint32_t scdw[4];
					az_gmem_pack_ds_clear_dw(&st->layout.fmt, 0.0, plan.stencil_clear_val, true, scdw);
					az_gmem_emit_blit_event(gpu, 2u /* CLEAR */, 9u, true, true, 0xfu,
					    AZ_FMT6_8_UINT, AZ_SWAP_WZYX, saddr, srow, sslice_sz,
					    plan.stencil_gmem_off, ssamp, ssamp, scdw);
					any_load_clear = true;
					ds_load_clear = true;
				} else if (!st->is_memoryless && plan.stencil_load_action == AZ_MTL_LOAD_LOAD) {
					az_gmem_emit_blit_event(gpu, 3u /* LOAD */, 9u, true, true, 0u,
					    AZ_FMT6_8_UINT, AZ_SWAP_WZYX, saddr, srow, sslice_sz,
					    plan.stencil_gmem_off, ssamp, ssamp, NULL);
					any_load_clear = true;
					ds_load_clear = true;
				}
			}

			if (any_load_clear) {
				az_cmd_emit_event(gpu, AZ_EV_CCU_END_RESOLVE_GROUP);
				az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_BLIT);
				if (has_fbfetch) {
					/* 对齐 Turnip tu_flush_dynamic_input_attachments: 清 UCHE 旧行并等 BLIT 落盘 */
					az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
				}
				if (ds_load_clear || has_fbfetch) {
					az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
				}
			} else if (has_fbfetch) {
				/* 即使无 Load/Clear，也必须失效 UCHE 以清除上一 Tile 同 GMEM 地址残留旧行 */
				az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
			}

			/* 3. 重放 Draw 流：多 Tile 走 A740 CP_INDIRECT_BUFFER (IB2) 零拷贝 4 DW 调用，单 Tile 直接内联 */
			az_gmem_end_occupied(gpu,load_guard);
			if (tile_clock) az_vsc_stamp_at(gpu, tile_clock+8u);
			uint32_t cond_end = 0;
			if (vis && cap_cnt) {
				visited_slots |= 1u << slot;
				if (vis->per_draw)
					az_vsc_select_draw_stream(gpu, plan.nx*plan.ny, slot, vis->buffer->bo.iova);
				cond_end = az_gmem_begin_occupied(gpu,slot);
			}
			if (use_ib2 && vis && vis->per_draw) {
				/* Skipping even an off-tile draw on the CPU would desynchronize
				 * the primitive stream from all following draws in this tile. */
				az_emit_ib_slice(gpu, ib2_iova, 0u, cap_cnt);
			} else if (use_ib2) {
				const uint32_t dw = fb_ctx.draw_tail ?
				    az_tile_prefix_dw(&tail, x1, y1, x2, y2) : cap_cnt;
				skipped_draw_dw += cap_cnt - dw;
				skipped_middle_draws += az_emit_tile_draw_ib(gpu, fb_ctx.draw_tail,
				    ib2_iova, dw, x1, y1, x2, y2, ty * plan.nx + tx, split_limit,
				    &coalesced_draws, &extra_draws, &extra_calls, &dead_scratch_draws);
			} else if (cap_cnt > 0u && cap_dw != NULL) {
				az_cmd_emit_dwords(gpu, cap_dw, cap_cnt);
			}
			if (cond_end) {
				if (vis->mark_offset)
					az_cmd_put_mem_write32(gpu, vis->buffer->bo.iova+vis->mark_offset+4u*slot, slot+1u);
				az_gmem_end_occupied(gpu,cond_end);
			}
			if (vis && vis->per_draw) {
				az_vsc_if_stream_tile(gpu, slot, 2u);
				az_vsc_packet(gpu, AZ_PM4_SET_MARKER,
				    AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS | AZ_PM4_SET_MARKER_USES_GMEM);
				az_vsc_packet(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 1u);
			}

			/* 4. Tile Store (Resolve)：16x4 对齐或具安全边界 padding 走 BLIT_EVENT_STORE，其余边缘或独立 S8 走 R2D TILE6_2 */
			if (tile_clock) az_vsc_stamp_at(gpu, tile_clock+16u);
			az_cmd_emit_pkt7(gpu, AZ_PM4_SET_MARKER, 1u);
			az_cmd_emit_dw(gpu, AZ_PM4_SET_MARKER_MODE_RM6_BIN_RESOLVE | AZ_PM4_SET_MARKER_USES_GMEM);

			uint32_t store_guard = conditional_io ? az_gmem_begin_occupied(gpu,slot) : 0u;
			/* The retained tile has completed its original LOAD and all draws,
			 * including full-width writes to scratch. Only color 0 is stored. */
			uint32_t sx = cx1, sy = cy1, ex = cx2+1u, ey = cy2+1u;
			if (store0) {
				if (sx < store0->x0) sx = store0->x0;
				if (sy < store0->y0) sy = store0->y0;
				if (ex > store0->x1) ex = store0->x1;
				if (ey > store0->y1) ey = store0->y1;
				store0_trimmed_px += (uint64_t)cw_cur * ch_cur - (uint64_t)(ex-sx) * (ey-sy);
				b_x2 = az_gmem_align_up(ex, AZ_A740_GMEM_ALIGN_W) - 1u;
				b_y2 = az_gmem_align_up(ey, AZ_A740_GMEM_ALIGN_H) - 1u;
			}
			/* RB_BLIT_SCISSOR 使用 16x4 对齐后的 (cx1,cy1)..(b_x2,b_y2)，对齐 Turnip tu_cmd_buffer.cc:1119 */
			az_emit32(gpu, AZ_REG_RB_BLIT_SCISSOR_TL, (sx & 0x3fffu) | ((sy & 0x3fffu) << 16));
			az_emit32(gpu, AZ_REG_RB_BLIT_SCISSOR_BR, (b_x2 & 0x3fffu) | ((b_y2 & 0x3fffu) << 16));

			bool used_blit_store = false;
			uint32_t blit_buf_id = 0u;
			for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
				if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
				const az_pass_attachment_t *att = &rp->colors[i];
				const uint32_t src_samp = az_gmem_att_samples(rp, att->tex);
				const bool need_store = !att->tex->is_memoryless &&
				    (att->store_action == AZ_MTL_STORE_STORE ||
				     att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE);
				const bool need_resolve = ((att->store_action == AZ_MTL_STORE_MS_RESOLVE ||
				    att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) && att->resolve_tex != NULL &&
				    !att->resolve_tex->is_memoryless);
				if (need_store) {
					az_gmem_emit_store_target(ctx, gpu, att->tex, att->level, att->slice,
					    att->depth_plane, &blit_buf_id, false, plan.color_gmem_off[i],
					    plan.tile_w, plan.tile_h, plan.fb_w, plan.fb_h, sx, sy, ex-sx, ey-sy,
					    src_samp, false, &used_blit_store, &cp_blit_store_cnt);
				}
				if (need_resolve) {
					az_gmem_emit_store_target(ctx, gpu, att->resolve_tex, att->resolve_level,
					    att->resolve_slice, att->resolve_depth_plane, &blit_buf_id, false,
					    plan.color_gmem_off[i], plan.tile_w, plan.tile_h, plan.fb_w, plan.fb_h,
					    cx1, cy1, cw_cur, ch_cur,
					    src_samp, true, &used_blit_store, &cp_blit_store_cnt);
				}
			}

			if (plan.has_depth && rp->depth.tex != NULL) {
				az_tex_t *dt = rp->depth.tex;
				const az_fmt_info_t *df = &dt->layout.fmt;
				const uint32_t dsamp = az_gmem_att_samples(rp, dt);
				const bool store_d = !dt->is_memoryless &&
				    (rp->depth.store_action == AZ_MTL_STORE_STORE ||
				     rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE);
				const bool store_s_packed = !dt->is_memoryless &&
				    (df->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8 &&
				     (rp->has_depth_stencil & 2u) != 0u &&
				     (rp->stencil.store_action == AZ_MTL_STORE_STORE ||
				      rp->stencil.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE));
				const bool resolve_d = ((rp->depth.store_action == AZ_MTL_STORE_MS_RESOLVE ||
				    rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) &&
				    rp->depth.resolve_tex != NULL && !rp->depth.resolve_tex->is_memoryless);
				if (store_d || store_s_packed) {
					az_gmem_emit_store_target(ctx, gpu, dt, rp->depth.level, rp->depth.slice,
					    0u, &blit_buf_id, true, plan.depth_gmem_off, plan.tile_w, plan.tile_h,
					    plan.fb_w, plan.fb_h, cx1, cy1, cw_cur, ch_cur,
					    dsamp, false, &used_blit_store, &cp_blit_store_cnt);
				}
				if (resolve_d) {
					az_gmem_emit_store_target(ctx, gpu, rp->depth.resolve_tex,
					    rp->depth.resolve_level, rp->depth.resolve_slice,
					    rp->depth.resolve_depth_plane, &blit_buf_id, true, plan.depth_gmem_off,
					    plan.tile_w, plan.tile_h, plan.fb_w, plan.fb_h, cx1, cy1, cw_cur, ch_cur,
					    dsamp, true, &used_blit_store, &cp_blit_store_cnt);
				}
			}

			if (plan.has_separate_stencil && plan.stencil_tex != NULL &&
			    !plan.stencil_tex->is_memoryless &&
			    (plan.stencil_store_action == AZ_MTL_STORE_STORE ||
			     plan.stencil_store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) {
				az_tex_t *st = plan.stencil_tex;
				uint64_t saddr = 0ULL;
				uint32_t srow = 0u;
				if (st->layout.has_separate_stencil) {
					saddr = st->iova + st->layout.stencil_offset +
					    (uint64_t)plan.stencil_slice * st->layout.stencil_slice_bytes;
					srow = st->layout.stencil_row_bytes;
				} else {
					const az_tex_mip_layout_t *sm = &st->layout.mips[(plan.stencil_level < st->layout.mip_count) ? plan.stencil_level : 0u];
					saddr = st->iova + sm->offset + (uint64_t)plan.stencil_slice * sm->slice_bytes;
					srow = sm->row_bytes;
				}
				/* 独立 S8 平面统一走 R2D TILE6_2 安全精准回写 */
				az_gmem_store_cp_blit(ctx, gpu, &st->layout.fmt, true, false,
				    plan.stencil_gmem_off, plan.tile_w, plan.tile_h, plan.fb_w, plan.fb_h,
				    az_gmem_att_samples(rp, st),
				    saddr, srow, cx1, cy1, cw_cur, ch_cur);
			}

			if (used_blit_store) {
				az_cmd_emit_event(gpu, AZ_EV_CCU_END_RESOLVE_GROUP);
			}
			az_gmem_end_occupied(gpu,store_guard);

			/* 5. Tile End（对齐 fd6_gmem.cc:1979：BLIT_EVENT_STORE 由 CCU Resolve 队列与 RM6_BIN_RENDER_END 自动保序，省去每 Tile WFI 气泡） */
			az_cmd_emit_pkt7(gpu, AZ_PM4_SET_MARKER, 1u);
			az_cmd_emit_dw(gpu, AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_END);
			if (tile_clock) az_vsc_stamp_at(gpu, tile_clock+24u);
		}
	}

	if (rc == 0) {
		rc = az_batch_reserve_dw(ctx, 64u);
		if (rc == 0) {
			az_batch_end_r2d_if_active(ctx);
			if (sample_cookie) {
				rc = az_batch_add_bo_rw(ctx, vis->buffer->bo.handle, true);
				if (rc) {
					if (tracked_bos != stack_tracked_bos) {
						free(tracked_bos);
						free(tracked_bo_flags);
					}
					az_batch_set_upload_pin(ctx, false);
					return rc;
				}
				az_batch_touch_buf(ctx, vis->buffer);
				const uint64_t base = vis->buffer->bo.iova;
				az_vsc_stamp_at(gpu, base+AZ_VSC_CLOCK+16u);
				az_cmd_put_mem_write32(gpu, base+AZ_VSC_RECEIPT+4u, visited_slots);
				az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0);
				az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
				az_cmd_put_mem_write32(gpu, base+AZ_VSC_RECEIPT, sample_cookie);
			}
			if (vis == &screen_vis) {
				if (app_vsc_used) {
					atomic_fetch_add_explicit(&az_batch_dev(ctx)->app_vsc_passes, 1ULL, memory_order_relaxed);
				} else {
					az_batch_note_screen_vsc(ctx, sample_cookie, phase_slot, fb_ctx.screen_sample);
					if (opts->timed_screen_binned) *opts->timed_screen_binned = true;
				}
			}
			/* 跨批绕回安全：显式维持 BR_ONLY 再恢复 Sysmem CCU，杜绝落入内核 BOTH */
			az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
			az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);
			/* 退出 GMEM 前先 Clean/Invalidate CCU 并 WFI，再清零全部 5 个 WINDOW_OFFSET 与 A2D 裁剪 */
			az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_BLIT);
			az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
			az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
			az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_COLOR);
			az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_DEPTH);
			az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
			az_emit32(gpu, AZ_REG_SP_WINDOW_OFFSET, 0u);
			az_emit32(gpu, AZ_REG_RB_WINDOW_OFFSET, 0u);
			az_emit32(gpu, AZ_REG_RB_RESOLVE_WINDOW_OFFSET, 0u);
			az_emit32(gpu, AZ_REG_TPL1_WINDOW_OFFSET, 0u);
			az_emit32(gpu, AZ_REG_TPL1_A2D_WINDOW_OFFSET, 0u);
			az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_1, 0u);
			az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_2, 0u);
			az_emit32(gpu, AZ_REG_RB_BLIT_CLEAR_MODE, 0u); /* 恢复 CLEAR_MODE_SYSMEM */
			const uint32_t restore_dw = gpu->cmd_head_dw + 1u;
			az_emit32(gpu, AZ_REG_RB_CCU_CNTL2, AZ_A740_CCU_SYSMEM);
			az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
			az_cmd_emit_event(gpu, AZ_EV_CACHE_FLUSH7);
			az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
			az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
			az_batch_mark_gmem_exit(ctx, restore_dw);
		}
	}
	az_batch_set_upload_pin(ctx, false);
	if (tracked_bos != stack_tracked_bos) {
		free(tracked_bos);
		free(tracked_bo_flags);
		tracked_bos = NULL;
		tracked_bo_flags = NULL;
	}
	if (rc == 0) {
		const uint64_t fb_px = (uint64_t)plan.fb_w * (uint64_t)plan.fb_h;
		const az_pass_attachment_t *color = &rp->colors[0];
		const az_tex_t *out = color->tex;
		/* Logical pixels inside the render area exclude alignment padding.
		 * Bounded stores can cover less than the union of draw regions. */
		if ((rp->color_mask & 1u) && plan.fb_w == AZ_SCREEN_LOGICAL_W &&
		    plan.fb_h == AZ_SCREEN_LOGICAL_H && gmem_px_moved == fb_px &&
		    out && out->screen_shadow && out->bo_handle && !out->is_memoryless &&
		    !out->parent_tex && !out->parent_buf && !color->level && !color->slice &&
		    !color->depth_plane && !color->resolve_tex && out->desc.sample_count == 1u &&
		    out->desc.width == plan.fb_w && out->desc.height == plan.fb_h) {
			az_batch_note_screen_io(ctx, out, !conditional_io && color->load_action == AZ_MTL_LOAD_LOAD,
			    !conditional_io && !store0 && color->store_action == AZ_MTL_STORE_STORE, first_flush_seq);
		}
		if (row_pairs_saved) {
			az_dev_t *dev = az_batch_dev(ctx);
			atomic_fetch_add_explicit(&dev->gmem_row_layouts, 1u, memory_order_relaxed);
			atomic_fetch_add_explicit(&dev->gmem_row_pair_savings, row_pairs_saved, memory_order_relaxed);
		}
		if (store0 && (store0_skipped_tiles || store0_trimmed_px)) {
			az_dev_t *dev = az_batch_dev(ctx);
			atomic_fetch_add_explicit(&dev->gmem_store0_passes, 1u, memory_order_relaxed);
			atomic_fetch_add_explicit(&dev->gmem_store0_skipped_tiles, store0_skipped_tiles, memory_order_relaxed);
			atomic_fetch_add_explicit(&dev->gmem_store0_trimmed_px, store0_trimmed_px, memory_order_relaxed);
		}
		if (mid_replay && skipped_middle_draws)
			atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_mid_draws_skipped,
			    skipped_middle_draws, memory_order_relaxed);
		if (dead_scratch_draws)
			atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_dead_scratch_draws,
			    dead_scratch_draws, memory_order_relaxed);
		if (extra_draws) {
			static _Thread_local unsigned wide_samples;
			if (wide_samples++ < 4u) {
				fprintf(stderr, "[az-tile-wide] %ux%u tiles=%u draws=%u skipped=%u extra_draws=%u extra_ib=%u\n",
				    plan.fb_w, plan.fb_h, tiles_to_run, draw_count, skipped_middle_draws, extra_draws, extra_calls);
			}
		}
		if (coalesced_draws) {
			static _Thread_local unsigned samples;
			if (samples < 4u) {
				++samples;
				fprintf(stderr, "[az-tile-runs] %ux%u tiles=%u draws=%u skipped=%u grouped=%u\n",
				    plan.fb_w, plan.fb_h, tiles_to_run, draw_count, skipped_middle_draws, coalesced_draws);
			}
		}
		if (skipped_middle_draws) {
			static _Thread_local unsigned middle_samples;
			if (middle_samples < 6u) {
				++middle_samples;
				fprintf(stderr, "[az-tile-interior] %ux%u tiles=%u draws=%u skipped_draws=%u\n",
				    plan.fb_w, plan.fb_h, tiles_to_run, draw_count, skipped_middle_draws);
			}
		}
		if (skipped_draw_dw) {
			static _Thread_local unsigned samples;
			if (samples < 4u) {
				++samples;
				fprintf(stderr, "[az-tile-prefix] %ux%u tiles=%u draws=%u skipped_dw=%llu full_dw=%llu\n",
				    plan.fb_w, plan.fb_h, tiles_to_run, draw_count, (unsigned long long)skipped_draw_dw,
				    (unsigned long long)cap_cnt * tiles_to_run);
			}
		}
		az_gmem_last_moved_pm = (fb_px > 0u) ? (uint32_t)((gmem_px_moved * 1000u) / fb_px) : 0u;
		static atomic_uint g_gmem_diag_cnt = 0u;
		const uint32_t d_idx = atomic_fetch_add_explicit(&g_gmem_diag_cnt, 1u, memory_order_relaxed);
		if (d_idx < 12u) {
			const uint32_t f0 = ((rp->color_mask & 1u) != 0u && rp->colors[0].tex != NULL)
			    ? rp->colors[0].tex->layout.fmt.mtl_fmt : 0u;
			const uint32_t f1 = ((rp->color_mask & 2u) != 0u && rp->colors[1].tex != NULL)
			    ? rp->colors[1].tex->layout.fmt.mtl_fmt : 0u;
			const uint32_t l0 = ((rp->color_mask & 1u) != 0u) ? rp->colors[0].load_action : 0u;
			const uint32_t s0 = ((rp->color_mask & 1u) != 0u) ? rp->colors[0].store_action : 0u;
			const uint32_t l1 = ((rp->color_mask & 2u) != 0u) ? rp->colors[1].load_action : 0u;
			const uint32_t s1 = ((rp->color_mask & 2u) != 0u) ? rp->colors[1].store_action : 0u;
			const uint32_t ml1 = ((rp->color_mask & 2u) != 0u && rp->colors[1].tex != NULL && rp->colors[1].tex->is_memoryless) ? 1u : 0u;
			fprintf(stderr,
			    "[az-metal] gmem[%u]: %ux%u tile=%ux%u(%ux%u,run=%u) cmask=0x%x ds=0x%x f=(%u,%u) ls0=(%u,%u) ls1=(%u,%u,ml=%u) fb=%u ib2=%u cpst=%u draws=%u cap_dw=%u\n",
			    d_idx, plan.fb_w, plan.fb_h, plan.tile_w, plan.tile_h,
			    plan.nx, plan.ny, tiles_to_run, rp->color_mask, rp->has_depth_stencil,
			    f0, f1, l0, s0, l1, s1, ml1, has_fbfetch ? 1u : 0u, use_ib2 ? 1u : 0u,
			    cp_blit_store_cnt, draw_count, cap_cnt);
		}
	}
	return rc;
}
