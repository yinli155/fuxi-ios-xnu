/*
 * AdrenoZero-Metal 真机端到端 8 项硬件像素黄金验收工具 (az_metal_3d_selftest.c)
 *
 * 100% 纯洁净室 MIT C11，直接链接 libaz_metal_backend.a + libaz_ir3_compiler.a + az_cmd_stream.o。
 * 支持双模式：
 *   - 真机模式（默认，iOS 16.5 ARM64）：直连 HakiosGPU + IOSurfaceCreate 跑真实 A740 硬件并逐像素回读验真；
 *   - 干跑模式（宿主机编译 -DAZ_HOST_TEST=1 或命令行加 --host-dryrun）：调用真实 az_ir3_compile_spirv /
 *     az_ir3_compile_air / az_ir3_link_vs_fs 编译 A740 IR3、完整驱动后端生成 PM4 硬件命令流，逐条审计
 *     Type-4/Type-7/IB2 奇偶校验、UCHE 内核接管寄存器红线及核心寄存器/描述符布局。
 *
 * 8 项黄金验收：
 *   Test 1: Blit (4 MiB CP_MEMCPY) + 1080x2400 BGRA8 R2D 填充/拷贝 + IOSurface 零拷贝像素校验；
 *   Test 2: A740 Compute IR3 硬件执行 (out[i] = in[i] * 3u + 7u, 1024 uint32 逐元素校验)；
 *   Test 3: A740 Sysmem 3D 三角形 RenderPass (Clear 蓝底 0xff0000ff + 绘制纯红三角形 0xffff0000)；
 *   Test 4: A740 Sysmem 3D 双平面 NV12 1920x1080 (Y=R8 + UV=RG8) -> BGRA8 彩条采样（误差 <= 2）；
 *   Test 5: A740 GMEM 3 MiB (0x2f4000) 分箱 + IB2 + D32F_S8 深度遮挡 + 非 16 对齐右边缘 TILE6_2 回写像素校验；
 *   Test 6: A740 4x MSAA 1080x2400 GMEM Clear + UInt16 TriangleStrip 0xFFFF Restart + 非64B对齐 16B UBO + Resolve + 紧接 R2D Blit；
 *   Test 7: A740 1080x2400 片上 GMEM 原生 framebuffer_fetch (fb_read) 多层透明混合（Clear + 普通 Draw + 2 层 [[color(0)]] 跨 Tile 重叠混合，逐像素对拍 Sysmem 黄金参考 max_err=0）；
 *   Test 8: A740 1080x2400 双附件 (cmask=0x3, color[1]=MTLStorageModeMemoryless 零 BO) 稀疏 MRT1 写入 0 污染 color[0] + 跨附件 [[color(0)]]+[[color(1)]] fb_read 混合写回 color[0]（逐像素对拍 Sysmem 黄金参考 max_err=0）。
 */
#define _POSIX_C_SOURCE 200809L
#include "../az_metal_core.h"
#include "../az_metal_compiler/az_ir3_compiler.h"
#include "../az_metal_compiler/az_pipeline_bridge.h"
#include "../az_metal_frontend/az_cmd_stream.h"
#include "az_a740_3d_regs.h"
#include "az_a740_desc.h"
#include "az_core_mem.h"
#include "az_pm4_hooks.h"
#include "az_selftest_spv.h"
#include "az_selftest_cross_plane.h"
#include "az_queue_exec.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef AZ_HOST_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#endif

/* ---- 自测 PSO 包装与只读钩子（避免覆盖 libaz_ir3_compiler.a 强符号） ---- */
typedef struct st_compute_pso {
	const az_compiled_shader_t *cs;
	az_compute_pso_desc_t       desc;
} st_compute_pso_t;

typedef struct st_render_pso {
	const az_compiled_shader_t *vs;
	const az_compiled_shader_t *fs;
	az_stage_linkage_t          link;
	az_render_pso_desc_t        desc;
} st_render_pso_t;

static bool
st_lookup_compute_pso(const az_compute_pso_t *pso,
    const void **out_cs, const az_compute_pso_desc_t **out_desc)
{
	const st_compute_pso_t *m = (const st_compute_pso_t *)pso;
	if (m == NULL) return false;
	if (out_cs != NULL) *out_cs = m->cs;
	if (out_desc != NULL) *out_desc = &m->desc;
	return true;
}

static bool
st_lookup_render_pso(const az_render_pso_t *pso,
    const void **out_vs, const void **out_fs,
    const void **out_link, const az_render_pso_desc_t **out_desc)
{
	const st_render_pso_t *m = (const st_render_pso_t *)pso;
	if (m == NULL) return false;
	if (out_vs != NULL) *out_vs = m->vs;
	if (out_fs != NULL) *out_fs = m->fs;
	if (out_link != NULL) *out_link = &m->link;
	if (out_desc != NULL) *out_desc = &m->desc;
	return true;
}

/* ---- 宿主机 Mock az_metal_core 与确定性 PM4 流审计器 ---- */
#ifdef AZ_HOST_TEST
static uint32_t g_mock_handle = 100u;
static uint32_t g_mock_fence = 1u;
static _Atomic uint32_t g_mock_done_fence = 0u;
static _Atomic uint32_t g_mock_iosurf_imports = 0u;
static uint32_t g_mock_pkts[131072];
static uint32_t g_mock_pkt_len = 0u;
static uint32_t g_mock_r2d_preambles = 0u;
static uint32_t g_mock_r2d_fills = 0u;
static uint32_t g_mock_r2d_copies = 0u;
static uint32_t g_mock_r2d_flushes = 0u;
static uint32_t g_mock_fill_pat = 0u;

typedef struct st_mock_bo_map {
	uint64_t iova;
	uint64_t size;
	void *   cpu_ptr;
} st_mock_bo_map_t;
static st_mock_bo_map_t g_mock_bo_maps[128];
static uint32_t g_mock_bo_map_cnt = 0u;

static const void *
st_mock_iova_to_cpu(uint64_t iova, uint64_t need_bytes)
{
	for (uint32_t i = 0u; i < g_mock_bo_map_cnt; i++) {
		if (g_mock_bo_maps[i].cpu_ptr != NULL &&
		    iova >= g_mock_bo_maps[i].iova &&
		    iova + need_bytes <= g_mock_bo_maps[i].iova + g_mock_bo_maps[i].size) {
			return (const uint8_t *)g_mock_bo_maps[i].cpu_ptr + (iova - g_mock_bo_maps[i].iova);
		}
	}
	return NULL;
}

static inline uint32_t
st_odd_parity(uint32_t v)
{
	return (uint32_t)((__builtin_parity(v) ^ 1) & 1);
}

static void
st_mock_reset_capture(void)
{
	g_mock_pkt_len = 0u;
	g_mock_r2d_preambles = 0u;
	g_mock_r2d_fills = 0u;
	g_mock_r2d_copies = 0u;
	g_mock_r2d_flushes = 0u;
	g_mock_fill_pat = 0u;
}

int
az_gpu_open(az_gpu_t *gpu)
{
	if (gpu == NULL) return -22;
	memset(gpu, 0, sizeof(*gpu));
	gpu->conn = 1u;
	gpu->chip_id = AZ_HW_A740_CHIP_ID;
	gpu->gmem_size = AZ_HW_A740_GMEM_BYTES;
	gpu->gmem_base = AZ_A740_DEFAULT_GMEM_BASE;
	g_mock_bo_map_cnt = 0u;
	int rc = az_bo_alloc(gpu, 1024u * 1024u, true, &gpu->cmd_bo);
	if (rc != 0) return rc;
	gpu->cmd_cap_dw = (1024u * 1024u) / 4u;
	return 0;
}

void
az_gpu_close(az_gpu_t *gpu)
{
	if (gpu != NULL && gpu->cmd_bo.cpu_ptr != NULL) {
		free(gpu->cmd_bo.cpu_ptr);
		memset(gpu, 0, sizeof(*gpu));
	}
}

int
az_bo_alloc(az_gpu_t *gpu, uint64_t size, bool map_cpu, az_bo_t *out_bo)
{
	(void)gpu;
	uint64_t sz = (size + 4095ULL) & ~4095ULL;
	void *mem = NULL;
	if (posix_memalign(&mem, 4096u, (size_t)sz) != 0) return -12;
	memset(mem, 0, (size_t)sz);
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_handle++;
	out_bo->iova = 0x100000000ULL + ((uint64_t)out_bo->handle << 24);
	out_bo->size = sz;
	out_bo->cpu_ptr = map_cpu ? mem : NULL;
	out_bo->kind = AZ_BO_GEM;
	out_bo->mapped_by_driver = map_cpu;
	if (map_cpu && g_mock_bo_map_cnt < 128u) {
		g_mock_bo_maps[g_mock_bo_map_cnt].iova = out_bo->iova;
		g_mock_bo_maps[g_mock_bo_map_cnt].size = out_bo->size;
		g_mock_bo_maps[g_mock_bo_map_cnt].cpu_ptr = mem;
		g_mock_bo_map_cnt++;
	}
	return 0;
}

int
az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t size, az_bo_t *out_bo)
{
	(void)gpu;
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_handle++;
	out_bo->iova = 0x200000000ULL + ((uint64_t)out_bo->handle << 24);
	out_bo->size = (size + 4095ULL) & ~4095ULL;
	out_bo->cpu_ptr = ptr;
	out_bo->kind = AZ_BO_USERPTR;
	return 0;
}

int
az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr,
    az_bo_t *out_bo, az_surface_desc_t *out_desc)
{
	(void)gpu;
	atomic_fetch_add(&g_mock_iosurf_imports, 1u);
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_handle++;
	out_bo->iova = 0x300000000ULL + ((uint64_t)surface_id << 24);
	out_bo->size = 16u * 1024u * 1024u;
	out_bo->cpu_ptr = cpu_ptr;
	out_bo->kind = AZ_BO_IOSURFACE;
	if (out_desc != NULL) {
		memset(out_desc, 0, sizeof(*out_desc));
		out_desc->size = out_bo->size;
		out_desc->row_bytes = (surface_id == 0x420fu) ? 1920u : (1080u * 4u);
		out_desc->width = (surface_id == 0x420fu) ? 1920u : 1080u;
		out_desc->height = (surface_id == 0x420fu) ? 1080u : 2400u;
		out_desc->planes = (surface_id == 0x420fu) ? 2u : 1u;
	}
	return 0;
}

int
az_bo_import_iosurface(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr, az_bo_t *out_bo)
{
	return az_bo_import_iosurface_ex(gpu, surface_id, cpu_ptr, out_bo, NULL);
}

void
az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo)
{
	(void)gpu;
	if (bo != NULL && bo->kind == AZ_BO_GEM && bo->cpu_ptr != NULL) {
		for (uint32_t i = 0u; i < g_mock_bo_map_cnt; i++) {
			if (g_mock_bo_maps[i].cpu_ptr == bo->cpu_ptr) {
				g_mock_bo_maps[i].cpu_ptr = NULL;
			}
		}
		free(bo->cpu_ptr);
	}
	if (bo != NULL) memset(bo, 0, sizeof(*bo));
}

int
az_cmd_begin(az_gpu_t *gpu, uint32_t reserve_dw, uint32_t *out_start_dw)
{
	if (gpu->cmd_head_dw + reserve_dw > gpu->cmd_cap_dw) gpu->cmd_head_dw = 0u;
	*out_start_dw = gpu->cmd_head_dw;
	return 0;
}

void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw) { ((uint32_t *)gpu->cmd_bo.cpu_ptr)[gpu->cmd_head_dw++] = dw; }
void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw) { az_cmd_emit_dw(gpu, (uint32_t)qw); az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32)); }
void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *p, uint32_t n) { for (uint32_t i = 0u; i < n; i++) az_cmd_emit_dw(gpu, p[i]); }
void az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t op, uint32_t n) { az_cmd_emit_dw(gpu, az_hw_pm4_type7(op, n)); }
void az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev) { az_cmd_emit_pkt7(gpu, 0x46u, 1u); az_cmd_emit_dw(gpu, ev); }

void
az_cmd_put_memcpy(az_gpu_t *g, uint64_t s, uint64_t d, uint32_t dw, bool f)
{
	(void)f;
	az_cmd_emit_pkt7(g, 0x75u, 5u);
	az_cmd_emit_dw(g, dw);
	az_cmd_emit_qw(g, s);
	az_cmd_emit_qw(g, d);
}

void
az_cmd_put_mem_write32(az_gpu_t *g, uint64_t d, uint32_t v)
{
	az_cmd_emit_pkt7(g, 0x3du, 3u);
	az_cmd_emit_qw(g, d);
	az_cmd_emit_dw(g, v);
}

void
az_cmd_put_flush_and_idle(az_gpu_t *g)
{
	az_cmd_emit_pkt7(g, 0x12u, 0u);
	az_cmd_emit_event(g, 0x32u);
	az_cmd_emit_pkt7(g, 0x26u, 0u);
}

void az_r2d_record_preamble(az_gpu_t *g) { g_mock_r2d_preambles++; az_cmd_emit_pkt7(g, 0x17u, 1u); az_cmd_emit_dw(g, 0x08000001u); }
void az_r2d_record_copy_rect(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy,
    uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t f, uint32_t sw, uint32_t bpp, bool sr)
{
	(void)si; (void)sp; (void)sx; (void)sy; (void)di; (void)dp; (void)dx; (void)dy; (void)w; (void)h; (void)f; (void)sw; (void)bpp; (void)sr;
	g_mock_r2d_copies++;
	az_cmd_emit_pkt7(g, 0x2cu, 1u);
	az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_copy_rect_msaa(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy,
    uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t f, uint32_t sw, uint32_t bpp, bool sr,
    uint32_t ss, bool is_ds)
{
	(void)ss; (void)is_ds;
	az_r2d_record_copy_rect(g, si, sp, sx, sy, di, dp, dx, dy, w, h, f, sw, bpp, sr);
}
void az_r2d_record_fill_rect32(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, uint32_t pat32, uint32_t f, uint32_t sw, bool sr)
{
	(void)dp; (void)dx; (void)dy; (void)w; (void)h; (void)f; (void)sw; (void)sr;
	g_mock_r2d_fills++;
	g_mock_fill_pat = pat32;
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c17u, 3u));
	az_cmd_emit_dw(g, 0x4bu);
	az_cmd_emit_qw(g, di);
	az_cmd_emit_pkt7(g, 0x2cu, 1u);
	az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_fill_raw_bpp(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, const uint32_t raw_dw[4], uint32_t bpp, uint32_t wm)
{
	(void)bpp; (void)wm;
	az_r2d_record_fill_rect32(g, di, dp, dx, dy, w, h, raw_dw ? raw_dw[0] : 0u, 0x4bu, 0u, false);
}
void az_r2d_record_flush(az_gpu_t *g) { g_mock_r2d_flushes++; az_cmd_put_flush_and_idle(g); }

int
az_cmd_submit(az_gpu_t *g, uint32_t s, const uint32_t *bo, uint32_t bc, uint32_t *f)
{
	(void)bo; (void)bc;
	uint32_t n = g->cmd_head_dw - s;
	if (n > 131072u) n = 131072u;
	uint32_t space = 131072u - g_mock_pkt_len;
	uint32_t cp = (n < space) ? n : space;
	memcpy(g_mock_pkts + g_mock_pkt_len, (uint32_t *)g->cmd_bo.cpu_ptr + s, cp * 4u);
	g_mock_pkt_len += cp;
	uint32_t fid = g_mock_fence++;
	g->last_fence = fid;
	if (f != NULL) *f = fid;
	return 0;
}
int
az_cmd_submit_with_flags(az_gpu_t *g, uint32_t s, const uint32_t *bo, const uint32_t *bf, uint32_t bc, uint32_t *f)
{
	(void)bf;
	return az_cmd_submit(g, s, bo, bc, f);
}

uint32_t az_gpu_query_completed_fence(az_gpu_t *g) { (void)g; return atomic_load(&g_mock_done_fence); }
bool az_gpu_is_fence_done(az_gpu_t *g, uint32_t f) { return (f == 0u) || ((int32_t)(az_gpu_query_completed_fence(g) - f) >= 0); }
int az_gpu_wait_fence(az_gpu_t *g, uint32_t f, uint32_t t) { (void)g; (void)t; atomic_store(&g_mock_done_fence, f); return 0; }

typedef struct st_pm4_audit {
	uint32_t type4_cnt;
	uint32_t type7_cnt;
	uint32_t cp_memcpy_max_dw;
	uint32_t tex_const_cnt;
	uint32_t tex_samp_cnt;
	uint32_t cs_ibo_cnt;
	uint32_t imm_cnt;
	bool     uche_bad;
	bool     parity_bad;
	bool     saw_rm6_compute;
	bool     saw_rm6_direct;
	bool     saw_exec_cs;
	bool     saw_mrt0_bgra;
	bool     saw_draw_auto;
	uint32_t rm6_bin_start_cnt;
	uint32_t rm6_bin_end_cnt;
	uint32_t blit_store_cnt;
	uint32_t r2d_tile62_cnt;
	bool     saw_depth_gmem;
	bool     saw_stencil_gmem;
	bool     saw_thread_br_only;
	bool     saw_sp_mode_0x5;
	bool     saw_sp_mode_bad;
	uint32_t cs_cfg_nuav;
	uint32_t cs_usize;
	bool     saw_cs_uav_base;
	uint32_t cs_wie_cntl1;
	bool     saw_ps_wave_cntl;
	bool     saw_ps_cntl_1;
	bool     saw_gras_cl_interp;
	bool     saw_ps_prefetch_idx;
	bool     saw_ps_texmemobj_base;
	bool     saw_ps_sampler_base;
	bool     saw_gmem_ccu_7a6;
	bool     saw_sysmem_ccu_c0;
	bool     saw_rast_discard;
	bool     saw_r2d_linear_yuv_bad;
	bool     saw_r2d_scissor_on;
	bool     saw_r2d_src_size_fb;
	bool     saw_gras_resolve_clip;
	bool     saw_gmem_8e06_zero;
	bool     saw_gmem_8e06_valid;
	bool     saw_8e09_7;
	bool     saw_blit_clear_ds_bad;
	bool     saw_depth_tile63;
	bool     saw_msaa_1x_dis;
	bool     saw_vport_neg_yscale;
	uint32_t rm6_bin_eod_cnt;
	bool     saw_clear_msaa_4x;
	bool     saw_resolve_msaa_4x;
	bool     saw_vpc_restart_1;
	bool     saw_pc_restart_1;
	bool     saw_restart_idx_u16;
	bool     saw_fs_ubo_aligned;
	bool     saw_fs_ubo_unaligned;
	bool     saw_win_zero_sp;
	bool     saw_win_zero_tpl1;
	bool     saw_win_zero_a2d;
	bool     saw_win_zero_rb;
	bool     saw_win_zero_res;
	bool     saw_gmem_fb_prim_mode;
	bool     saw_sysmem_fb_prim_mode;
	bool     saw_tpl1_win_nonzero;
	bool     saw_gmem_fb_desc_tile62;
	uint32_t gmem_fb_desc_pitch;
	uint64_t gmem_fb_desc_base;
	bool     saw_gmem_fb_desc1_tile62;
	uint32_t gmem_fb_desc1_pitch;
	uint64_t gmem_fb_desc1_base;
	bool     saw_sparse_mrt1_only;
	bool     saw_clear_mrt1_0xfc;
	uint32_t ib2_cnt;
	uint32_t ib2_draws;
	uint32_t inline_draws;
	uint32_t cache_inv_cnt;
	uint32_t ccu_clean_color_cnt;
} st_pm4_audit_t;

static bool
st_is_uche_forbidden(uint32_t r)
{
	return r == 0x0e01u || (r >= 0x0e07u && r <= 0x0e0eu) ||
	       r == 0x0e17u || r == 0x0e19u || r == 0x0e3au || r == 0x0e3cu;
}

static bool
st_audit_pm4_buf(const uint32_t *pkts, uint32_t len, st_pm4_audit_t *a, int depth)
{
	uint32_t cur_blit_msaa = 0u;
	uint32_t ps_tex_base_lo = 0u;
	uint32_t ps_tex_base_hi = 0u;
	uint32_t i = 0u;
	while (i < len) {
		uint32_t hdr = pkts[i];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			if (((hdr >> 7) & 1u) != st_odd_parity(cnt) ||
			    ((hdr >> 27) & 1u) != st_odd_parity(reg) ||
			    i + 1u + cnt > len) {
				a->parity_bad = true;
				return false;
			}
			a->type4_cnt++;
			if (reg == AZ_REG_SP_FS_OUTPUT_REG_0 && cnt == AZ_MAX_COLOR_ATTACHMENTS) {
				const uint32_t r0 = pkts[i + 1u];
				const uint32_t r1 = pkts[i + 2u];
				if (r0 == AZ_A7XX_REGID_NONE && r1 < AZ_A7XX_REGID_NONE) a->saw_sparse_mrt1_only = true;
				if (r0 < AZ_A7XX_REGID_NONE && r1 == AZ_A7XX_REGID_NONE) a->saw_clear_mrt1_0xfc = true;
			}
			for (uint32_t k = 0u; k < cnt; k++) {
				uint32_t r = reg + k;
				uint32_t v = pkts[i + 1u + k];
				if (st_is_uche_forbidden(r)) a->uche_bad = true;
				if (r == AZ_REG_RB_MRT_BUF_INFO(0) &&
				    (v & 0xffu) == AZ_FMT6_8_8_8_8_UNORM &&
				    ((v >> 13) & 3u) == AZ_SWAP_WXYZ) {
					a->saw_mrt0_bgra = true;
				}
				if (r == AZ_REG_RB_DEPTH_BUFFER_BASE_GMEM && v > 0u) a->saw_depth_gmem = true;
				if (r == AZ_REG_RB_STENCIL_BUFFER_BASE_GMEM && v > 0u) a->saw_stencil_gmem = true;
				if (r == AZ_REG_RB_DEPTH_BUFFER_INFO && ((v >> 5) & 0x3u) == 3u) a->saw_depth_tile63 = true;
				if (r == AZ_REG_RB_DEST_MSAA_CNTL && (v & 0x4u) != 0u) a->saw_msaa_1x_dis = true;
				if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(0) + 3u && (v & 0x80000000u) != 0u) {
					a->saw_vport_neg_yscale = true;
				}
				if (r == AZ_REG_RB_UNKNOWN_8E06) {
					if (v == 0u) a->saw_gmem_8e06_zero = true;
					if (v == 0x02080000u) a->saw_gmem_8e06_valid = true;
				}
				if (r == AZ_REG_RB_UNKNOWN_8E09 && v == 7u) a->saw_8e09_7 = true;
				if (r == AZ_REG_RB_BLIT_GMEM_MSAA_CNTL) cur_blit_msaa = v;
				if (r == AZ_REG_RB_BLIT_INFO) {
					if ((v & 0x3u) == 0u) {
						a->blit_store_cnt++;
						if (cur_blit_msaa == (2u << 3)) a->saw_resolve_msaa_4x = true;
					}
					if ((v & 0x3u) == 2u) {
						if ((v & 0xcu) != 0u) a->saw_blit_clear_ds_bad = true;
						if (cur_blit_msaa == (2u << 3)) a->saw_clear_msaa_4x = true;
					}
				}
				if (r == AZ_REG_VPC_PRIMITIVE_CNTL_0 && v == 1u) a->saw_vpc_restart_1 = true;
				if (r == AZ_REG_PC_PRIMITIVE_CNTL_0 && v == 1u) a->saw_pc_restart_1 = true;
				if (r == AZ_REG_PC_RESTART_INDEX && v == 0x0000ffffu) a->saw_restart_idx_u16 = true;
				if (r == AZ_REG_SP_WINDOW_OFFSET && v == 0u) a->saw_win_zero_sp = true;
				if (r == AZ_REG_TPL1_WINDOW_OFFSET) {
					if (v == 0u) a->saw_win_zero_tpl1 = true;
					else a->saw_tpl1_win_nonzero = true;
				}
				if (r == AZ_REG_GRAS_SC_CNTL) {
					if (v == (2u | (3u << 3))) a->saw_gmem_fb_prim_mode = true;
					if (v == (2u | (1u << 3))) a->saw_sysmem_fb_prim_mode = true;
				}
				if (r == AZ_REG_TPL1_A2D_WINDOW_OFFSET && v == 0u) a->saw_win_zero_a2d = true;
				if (r == AZ_REG_RB_WINDOW_OFFSET && v == 0u) a->saw_win_zero_rb = true;
				if (r == AZ_REG_RB_RESOLVE_WINDOW_OFFSET && v == 0u) a->saw_win_zero_res = true;
				if (r == AZ_REG_SP_PS_2D_SRC_INFO && ((v >> 8) & 0x3u) == 2u) a->r2d_tile62_cnt++;
				if (r == AZ_REG_SP_MODE_CONTROL) {
					if (v == 0x5u) a->saw_sp_mode_0x5 = true;
					else a->saw_sp_mode_bad = true;
				}
				if (r == AZ_REG_SP_CS_CONFIG) a->cs_cfg_nuav = (v >> 22) & 0x7fu;
				if (r == AZ_REG_SP_CS_USIZE && v > 0u) a->cs_usize = v;
				if (r == AZ_REG_SP_CS_UAV_BASE && v != 0u) a->saw_cs_uav_base = true;
				if (r == AZ_REG_SP_CS_CNTL_1) a->cs_wie_cntl1 = v;
				if (r == AZ_REG_HLSQ_FS_CNTL_0) a->saw_ps_wave_cntl = true;
				if (r == AZ_REG_SP_PS_CNTL_1) a->saw_ps_cntl_1 = true;
				if (r == AZ_REG_GRAS_CL_INTERP_CNTL) a->saw_gras_cl_interp = true;
				if (r == AZ_REG_SP_FS_BINDLESS_PREFETCH_0) a->saw_ps_prefetch_idx = true;
				if (r == AZ_REG_SP_PS_TEXMEMOBJ_BASE) {
					ps_tex_base_lo = v;
					if (v != 0u) a->saw_ps_texmemobj_base = true;
				}
				if (r == AZ_REG_SP_PS_TEXMEMOBJ_BASE + 1u) {
					ps_tex_base_hi = v;
					const uint64_t tiova = (uint64_t)ps_tex_base_lo | ((uint64_t)ps_tex_base_hi << 32);
					const uint32_t *tdw = (const uint32_t *)st_mock_iova_to_cpu(tiova, 64u);
					if (tdw != NULL) {
						const uint32_t tmode = tdw[0] & 0x3u;
						const uint32_t tfmt = (tdw[0] >> 22) & 0xffu;
						const uint32_t tswap = (tdw[0] >> 30) & 0x3u;
						const uint32_t tw = tdw[1] & 0x7fffu;
						const uint32_t th = (tdw[1] >> 15) & 0x7fffu;
						const uint32_t tpitch = (tdw[2] >> 7) & 0x3fffffu;
						const uint32_t ttype = (tdw[2] >> 29) & 0x7u;
						const uint64_t tbase = (uint64_t)(tdw[4] & 0xffffffe0u) |
						                       ((uint64_t)(tdw[5] & 0x1ffffu) << 32);
						const uint32_t tdepth = (tdw[5] >> 17) & 0x1fffu;
						if (tmode == AZ_TILE_2 && tswap == AZ_SWAP_WZYX &&
						    tfmt == AZ_FMT6_8_8_8_8_UNORM &&
						    tw == 1080u && th == 2400u &&
						    ttype == AZ_TEX_TYPE_2D && tdw[3] == 0u &&
						    tdepth == 1u && tpitch > 0u && (tpitch % (96u * 4u)) == 0u &&
						    tbase == AZ_A740_DEFAULT_GMEM_BASE) {
							a->saw_gmem_fb_desc_tile62 = true;
							a->gmem_fb_desc_pitch = tpitch;
							a->gmem_fb_desc_base = tbase;
						}
					}
					const uint32_t *tdw1 = (const uint32_t *)st_mock_iova_to_cpu(tiova + 64ULL, 64u);
					if (tdw1 != NULL) {
						const uint32_t tmode1 = tdw1[0] & 0x3u;
						const uint32_t tfmt1 = (tdw1[0] >> 22) & 0xffu;
						const uint32_t tswap1 = (tdw1[0] >> 30) & 0x3u;
						const uint32_t tw1 = tdw1[1] & 0x7fffu;
						const uint32_t th1 = (tdw1[1] >> 15) & 0x7fffu;
						const uint32_t tpitch1 = (tdw1[2] >> 7) & 0x3fffffu;
						const uint32_t ttype1 = (tdw1[2] >> 29) & 0x7u;
						const uint64_t tbase1 = (uint64_t)(tdw1[4] & 0xffffffe0u) |
						                        ((uint64_t)(tdw1[5] & 0x1ffffu) << 32);
						const uint32_t tdepth1 = (tdw1[5] >> 17) & 0x1fffu;
						if (tmode1 == AZ_TILE_2 && tswap1 == AZ_SWAP_WZYX &&
						    tfmt1 == AZ_FMT6_8_8_8_8_UNORM &&
						    tw1 == 1080u && th1 == 2400u &&
						    ttype1 == AZ_TEX_TYPE_2D && tdw1[3] == 0u &&
						    tdepth1 == 1u && tpitch1 > 0u && (tpitch1 % (96u * 4u)) == 0u &&
						    tbase1 > AZ_A740_DEFAULT_GMEM_BASE &&
						    tbase1 < AZ_A740_DEFAULT_GMEM_BASE + AZ_A740_GMEM_USABLE_BYTES) {
							a->saw_gmem_fb_desc1_tile62 = true;
							a->gmem_fb_desc1_pitch = tpitch1;
							a->gmem_fb_desc1_base = tbase1;
						}
					}
				}
				if (r == AZ_REG_SP_PS_SAMPLER_BASE && v != 0u) a->saw_ps_sampler_base = true;
				if (r == AZ_REG_RB_CCU_CNTL2) {
					if (v == 0x7a600004u) a->saw_gmem_ccu_7a6 = true;
					if (v == 0xc0000000u) a->saw_sysmem_ccu_c0 = true;
				}
				if ((r == AZ_REG_PC_RASTER_CNTL || r == AZ_REG_PC_RASTER_CNTL_V2) && (v & 0x4u) != 0u) {
					a->saw_rast_discard = true;
				}
				if (r == AZ_REG_RB_2D_BLIT_CNTL || r == AZ_REG_GRAS_2D_BLIT_CNTL) {
					if ((v & (1u << 28)) != 0u) a->saw_r2d_linear_yuv_bad = true;
					if ((v & (1u << 16)) != 0u) a->saw_r2d_scissor_on = true;
				}
				if (r == AZ_REG_SP_PS_2D_SRC_SIZE &&
				    (v & 0x7fffu) == 1080u && ((v >> 15) & 0x7fffu) == 2400u) {
					a->saw_r2d_src_size_fb = true;
				}
				if (r == AZ_REG_GRAS_2D_RESOLVE_CNTL_2 && v != 0u) {
					a->saw_gras_resolve_clip = true;
				}
			}
			i += 1u + cnt;
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			if (((hdr >> 15) & 1u) != st_odd_parity(cnt) ||
			    ((hdr >> 23) & 1u) != st_odd_parity(op) ||
			    i + 1u + cnt > len) {
				a->parity_bad = true;
				return false;
			}
			a->type7_cnt++;
			if (op == AZ_PM4_INDIRECT_BUFFER && cnt == 3u && depth == 0) {
				const uint64_t ib2_iova = (uint64_t)pkts[i + 1u] | ((uint64_t)pkts[i + 2u] << 32);
				const uint32_t ib2_dw = pkts[i + 3u];
				const uint32_t *ib2_ptr = (const uint32_t *)st_mock_iova_to_cpu(ib2_iova, (uint64_t)ib2_dw * 4ULL);
				if (ib2_ptr == NULL || ib2_dw == 0u) {
					a->parity_bad = true;
					return false;
				}
				a->ib2_cnt++;
				if (!st_audit_pm4_buf(ib2_ptr, ib2_dw, a, depth + 1)) {
					return false;
				}
			}
			if (op == AZ_PM4_THREAD_CONTROL && cnt >= 1u && pkts[i + 1u] == AZ_CP_THREAD_BR_ONLY) {
				a->saw_thread_br_only = true;
			}
			if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u) {
				if (pkts[i + 1u] == AZ_EV_CACHE_INVALIDATE7) a->cache_inv_cnt++;
				if (pkts[i + 1u] == AZ_EV_CCU_CLEAN_COLOR) a->ccu_clean_color_cnt++;
			}
			if (op == 0x75u && cnt >= 1u) {
				uint32_t dw = pkts[i + 1u];
				if (dw > a->cp_memcpy_max_dw) a->cp_memcpy_max_dw = dw;
			}
			if (op == AZ_PM4_EXEC_CS) a->saw_exec_cs = true;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u) {
				if (pkts[i + 1u] == AZ_PM4_SET_MARKER_MODE_RM6_COMPUTE) a->saw_rm6_compute = true;
				if (pkts[i + 1u] == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) a->saw_rm6_direct = true;
				if (pkts[i + 1u] == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START | AZ_PM4_SET_MARKER_USES_GMEM)) a->rm6_bin_start_cnt++;
				if (pkts[i + 1u] == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS | AZ_PM4_SET_MARKER_USES_GMEM)) a->rm6_bin_eod_cnt++;
				if (pkts[i + 1u] == AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_END) a->rm6_bin_end_cnt++;
			}
			if (op == AZ_PM4_DRAW_INDX_OFFSET && cnt >= 1u) {
				if (depth == 1) a->ib2_draws++;
				if (depth == 0) a->inline_draws++;
				if (((pkts[i + 1u] >> 6) & 3u) == 2u) a->saw_draw_auto = true;
			}
			if (op == AZ_PM4_LOAD_STATE6 || op == AZ_PM4_LOAD_STATE6_GEOM || op == AZ_PM4_LOAD_STATE6_FRAG) {
				uint32_t w0 = pkts[i + 1u];
				uint32_t st = (w0 >> 14) & 3u;
				uint32_t ss = (w0 >> 16) & 3u;
				uint32_t sb = (w0 >> 18) & 0xfu;
				uint32_t nu = (w0 >> 22) & 0x3ffu;
				if (nu == 0u) nu = 1u;
				if (st == AZ_ST6_IBO && sb == AZ_SB6_CS_SHADER) a->cs_ibo_cnt += nu;
				if (st == AZ_ST6_CONSTANTS && (sb == AZ_SB6_FS_TEX || sb == AZ_SB6_CS_TEX)) a->tex_const_cnt += nu;
				if (st == AZ_ST6_SHADER && (sb == AZ_SB6_FS_TEX || sb == AZ_SB6_CS_TEX)) a->tex_samp_cnt += nu;
				if ((st == AZ_ST6_CONSTANTS || st == AZ_ST6_UBO) &&
				    (sb == AZ_SB6_VS_SHADER || sb == AZ_SB6_FS_SHADER || sb == AZ_SB6_CS_SHADER)) {
					if (st == AZ_ST6_CONSTANTS) a->imm_cnt++;
					if (sb == AZ_SB6_FS_SHADER && st == AZ_ST6_CONSTANTS && ss == AZ_SS6_INDIRECT && cnt >= 3u) {
						uint64_t addr = (uint64_t)pkts[i + 2u] |
						                ((uint64_t)pkts[i + 3u] << 32);
						if (addr != 0ULL && (addr & 63ULL) == 0ULL) a->saw_fs_ubo_aligned = true;
						else if (addr != 0ULL) a->saw_fs_ubo_unaligned = true;
					}
					if (sb == AZ_SB6_FS_SHADER && st == AZ_ST6_UBO && ss == AZ_SS6_DIRECT && cnt >= 5u) {
						uint64_t addr = (uint64_t)pkts[i + 4u] |
						                ((uint64_t)(pkts[i + 5u] & 0x1ffffu) << 32);
						if (addr != 0ULL && (addr & 63ULL) == 0ULL) a->saw_fs_ubo_aligned = true;
						else if (addr != 0ULL) a->saw_fs_ubo_unaligned = true;
					}
				}
			}
			i += 1u + cnt;
		} else {
			a->parity_bad = true;
			return false;
		}
	}
	return !a->parity_bad && !a->uche_bad;
}

static bool
st_audit_captured_pm4(st_pm4_audit_t *a)
{
	memset(a, 0, sizeof(*a));
	return st_audit_pm4_buf(g_mock_pkts, g_mock_pkt_len, a, 0);
}
#endif

static void
on_cb_done(void *ctx, az_cb_status_t status, int32_t error_code)
{
	int *flag = (int *)ctx;
	*flag = (status == AZ_CB_STATUS_COMPLETED && error_code == 0) ? 1 : -1;
}

static int
submit_and_wait(az_queue_t *q, az_cmd_stream_t *s)
{
	int cb_done = 0;
	az_cb_submit_info_t info = { s, NULL, NULL, on_cb_done, &cb_done, false };
	az_cmd_ticket_t *tk = az_queue_submit(q, &info);
	if (tk == NULL) {
		printf("  submit failed: %s\n", az_last_error());
		fflush(stdout);
		return -1;
	}
	int rc = az_ticket_wait_completed(tk, 5000u);
	az_cb_status_t st = az_ticket_status(tk);
	const char *err = az_ticket_error_string(tk);
	az_ticket_release(tk);
	if (rc != 0 || st != AZ_CB_STATUS_COMPLETED || cb_done != 1) {
		printf("  wait failed (rc=%d st=%d cb=%d): %s\n", rc, (int)st, cb_done, err ? err : "");
		fflush(stdout);
		return -1;
	}
	return 0;
}

#ifndef AZ_HOST_TEST
static CFNumberRef
st_cfnum(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

static IOSurfaceRef
st_make_iosurf(int width, int height, uint32_t fourcc, int bpe)
{
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (props == NULL) return NULL;
	CFNumberRef n = st_cfnum(width); CFDictionarySetValue(props, kIOSurfaceWidth, n); CFRelease(n);
	n = st_cfnum(height); CFDictionarySetValue(props, kIOSurfaceHeight, n); CFRelease(n);
	n = st_cfnum((int)fourcc); CFDictionarySetValue(props, kIOSurfacePixelFormat, n); CFRelease(n);
	if (bpe > 0) {
		n = st_cfnum(bpe); CFDictionarySetValue(props, kIOSurfaceBytesPerElement, n); CFRelease(n);
	}
	IOSurfaceRef surf = IOSurfaceCreate(props);
	CFRelease(props);
	return surf;
}
#endif

static uint8_t
st_clamp_u8(float v)
{
	if (v < 0.0f) return 0u;
	if (v > 255.0f) return 255u;
	return (uint8_t)lroundf(v);
}

static void
st_fill_nv12_colorbars(uint8_t *y_ptr, uint32_t y_stride, uint8_t *uv_ptr, uint32_t uv_stride,
    uint32_t w, uint32_t h, uint8_t exp_bgr[4][3])
{
	/* 4 条等宽垂直彩条: 白 / 红 / 绿 / 蓝 (每条宽 480 px 偶数对齐) */
	static const uint8_t k_y[4]  = { 255u,  76u, 150u,  29u };
	static const uint8_t k_cb[4] = { 128u,  85u,  44u, 255u };
	static const uint8_t k_cr[4] = { 128u, 255u,  21u, 107u };
	const uint32_t bar_w = w / 4u;

	for (uint32_t b = 0u; b < 4u; b++) {
		float fy = (float)k_y[b] / 255.0f;
		float fcb = (float)k_cb[b] / 255.0f - 0.5f;
		float fcr = (float)k_cr[b] / 255.0f - 0.5f;
		float rr = fy + 1.402f * fcr;
		float gg = fy - 0.344136f * fcb - 0.714136f * fcr;
		float bb = fy + 1.772f * fcb;
		exp_bgr[b][0] = st_clamp_u8(bb * 255.0f);
		exp_bgr[b][1] = st_clamp_u8(gg * 255.0f);
		exp_bgr[b][2] = st_clamp_u8(rr * 255.0f);
	}

	for (uint32_t y = 0u; y < h; y++) {
		uint8_t *row = y_ptr + (size_t)y * y_stride;
		for (uint32_t x = 0u; x < w; x++) {
			uint32_t b = x / bar_w;
			if (b > 3u) b = 3u;
			row[x] = k_y[b];
		}
	}
	for (uint32_t y = 0u; y < h / 2u; y++) {
		uint8_t *row = uv_ptr + (size_t)y * uv_stride;
		for (uint32_t x = 0u; x < w / 2u; x++) {
			uint32_t b = (x * 2u) / bar_w;
			if (b > 3u) b = 3u;
			row[x * 2u + 0u] = k_cb[b];
			row[x * 2u + 1u] = k_cr[b];
		}
	}
}

/* ---- Test 1: Blit (4 MiB CP_MEMCPY) + 1080x2400 BGRA8 R2D + IOSurface 零拷贝 ---- */
/* Each level must be produced by an actual integer compute dispatch. */
#ifdef AZ_HOST_TEST
void az_gpu_mips_test_set(int on);
#endif
static int
st_hw_gpu_mips_check(az_dev_t *dev, az_queue_t *q)
{
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = 512u; td.height = 256u; td.depth = 1u; td.mipmap_levels = 10u;
	td.sample_count = 1u; td.array_length = 1u;
	az_tex_t *t = az_tex_create(dev, &td);
	if (t == NULL || t->cpu_ptr == NULL || t->layout.mip_count < 4u) {
		printf("[TEST 1] FAIL(HW-mips): tex create\n");
		if (t) az_tex_release(t);
		return 1;
	}
	const az_tex_mip_layout_t *m0 = &t->layout.mips[0];
	for (uint32_t y = 0u; y < m0->height; y++) {
		uint8_t *row = (uint8_t *)t->cpu_ptr + m0->offset + (uint64_t)y * m0->row_bytes;
		for (uint32_t x = 0u; x < m0->width; x++) {
			row[x * 4u + 0u] = (uint8_t)(x * 7u + y * 3u);
			row[x * 4u + 1u] = (uint8_t)((x ^ y) * 5u);
			row[x * 4u + 2u] = (uint8_t)(y * 11u);
			row[x * 4u + 3u] = (uint8_t)(255u - x);
		}
	}
	az_cpu_write_barrier();
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 256u);
	az_cmd_blit_gen_mips(&s, t);
	const uint64_t encoded = az_mip_box_levels_encoded();
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
	az_gpu_mips_test_set(1);
#endif
	const int rc = submit_and_wait(q, &s);
#ifdef AZ_HOST_TEST
	az_gpu_mips_test_set(0);
#endif
	az_cmd_stream_destroy(&s);
	const uint64_t dispatches = az_mip_box_levels_encoded() - encoded;
	if (rc != 0 || dispatches != 9u) {
		printf("[TEST 1] FAIL(HW-mips): submit rc=%d integer_dispatches=%llu\n", rc, (unsigned long long)dispatches);
		az_tex_release(t);
		return 1;
	}
#ifdef AZ_HOST_TEST
	st_pm4_audit_t a;
	const bool ok = st_audit_captured_pm4(&a) && a.saw_rm6_compute && a.saw_exec_cs &&
	    a.cs_ibo_cnt >= 3u && a.cs_usize == 3u && a.cs_cfg_nuav == 3u && a.saw_cs_uav_base;
	az_tex_release(t);
	printf("[TEST 1] %s(host-mips): A740 integer box dispatches=%llu UAVs=%u\n",
	    ok ? "PASS" : "FAIL", (unsigned long long)dispatches, a.cs_usize);
	return ok ? 0 : 1;
#else
	az_cpu_read_barrier();
	int max_err = 0;
	uint32_t bad = 0u, levels = 0u, fl = 0u, fx = 0u, fy = 0u;
	for (uint32_t lvl = 1u; lvl < t->layout.mip_count; lvl++) {
		const az_tex_mip_layout_t *sm = &t->layout.mips[lvl - 1u];
		const az_tex_mip_layout_t *dm = &t->layout.mips[lvl];
		const uint8_t *sp = (const uint8_t *)t->cpu_ptr + sm->offset;
		const uint8_t *dp = (const uint8_t *)t->cpu_ptr + dm->offset;
		for (uint32_t y = 0u; y < dm->height; y++) {
			const uint32_t sy0 = y * 2u, sy1 = (y * 2u + 1u < sm->height) ? y * 2u + 1u : y * 2u;
			for (uint32_t x = 0u; x < dm->width; x++) {
				const uint32_t sx0 = x * 2u, sx1 = (x * 2u + 1u < sm->width) ? x * 2u + 1u : x * 2u;
				for (uint32_t c = 0u; c < 4u; c++) {
					const uint32_t sum = sp[(uint64_t)sy0 * sm->row_bytes + sx0 * 4u + c] +
					    sp[(uint64_t)sy0 * sm->row_bytes + sx1 * 4u + c] +
					    sp[(uint64_t)sy1 * sm->row_bytes + sx0 * 4u + c] +
					    sp[(uint64_t)sy1 * sm->row_bytes + sx1 * 4u + c];
					int d = (int)dp[(uint64_t)y * dm->row_bytes + x * 4u + c] - (int)((sum + 2u) >> 2);
					if (d < 0) d = -d;
					if (d > max_err) max_err = d;
					if (d != 0) {
						if (bad == 0u) { fl = lvl; fx = x; fy = y; }
						bad++;
					}
				}
			}
		}
		levels++;
	}
	az_tex_release(t);
	if (bad != 0u) {
		printf("[TEST 1] FAIL(HW-mips): GPU mip vs 2x2 box bad=%u max_err=%d first@lvl%u(%u,%u)\n", bad, max_err, fl, fx, fy);
		return 1;
	}
	printf("[TEST 1] PASS(HW-mips): GPU integer mip chain 512x256 %u levels vs 2x2 box max_err=%d\n", levels, max_err);
	return 0;
#endif
}

static int
run_test1_blit_r2d_iosurf(az_dev_t *dev, az_queue_t *q, bool dryrun)
{
	const uint32_t W = 1080u, H = 2400u;
	const uint64_t copy_bytes = 4ULL * 1024ULL * 1024ULL;
	const uint32_t pitch = W * 4u;
	const uint64_t img_bytes = (uint64_t)pitch * H;

	az_buf_t *src = az_buf_create(dev, copy_bytes, 0u, NULL);
	az_buf_t *dst = az_buf_create(dev, copy_bytes, 0u, NULL);
	az_buf_t *out_px = az_buf_create(dev, img_bytes, 0u, NULL);
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = W;
	td.height = H;
	td.mipmap_levels = 1u;
	az_tex_t *rt = az_tex_create(dev, &td);

	az_tex_t *surf_tex = NULL;
	az_iosurface_desc_t sd;
	memset(&sd, 0, sizeof(sd));
#ifdef AZ_HOST_TEST
	const uint32_t surf_pitch = (W * 4u + 63u) & ~63u;
	const uint64_t surf_bytes = (uint64_t)surf_pitch * H;
	void *mock_surf_mem = NULL;
	if (posix_memalign(&mock_surf_mem, 4096u, (size_t)surf_bytes) != 0) return 1;
	memset(mock_surf_mem, 0, (size_t)surf_bytes);
	sd.surface_id = 0x1080u;
	sd.fourcc = 0x42475241u;
	sd.plane_count = 1u;
	sd.surface_width = W;
	sd.surface_height = H;
	sd.alloc_size = surf_bytes;
	sd.base_cpu = mock_surf_mem;
	sd.plane_row_bytes[0] = surf_pitch;
	surf_tex = az_tex_create_iosurface(dev, &td, &sd);
	uint32_t *surf_cpu = (uint32_t *)mock_surf_mem;
#else
	IOSurfaceRef iosurf = st_make_iosurf((int)W, (int)H, 'BGRA', 4);
	if (iosurf == NULL) {
		printf("[TEST 1] FAIL: IOSurfaceCreate 1080x2400 BGRA returned NULL\n");
		return 1;
	}
	uint32_t real_pitch = (uint32_t)IOSurfaceGetBytesPerRow(iosurf);
	void *real_base = IOSurfaceGetBaseAddress(iosurf);
	sd.surface_id = IOSurfaceGetID(iosurf);
	sd.fourcc = 'BGRA';
	sd.plane_count = 1u;
	sd.surface_width = W;
	sd.surface_height = H;
	sd.alloc_size = IOSurfaceGetAllocSize(iosurf);
	sd.base_cpu = real_base;
	sd.plane_row_bytes[0] = real_pitch;
	surf_tex = az_tex_create_iosurface(dev, &td, &sd);
#endif
	if (src == NULL || dst == NULL || out_px == NULL || rt == NULL || surf_tex == NULL) {
		printf("[TEST 1] FAIL: resource alloc failed: %s\n", az_last_error());
		return 1;
	}

	uint32_t *s_dw = (uint32_t *)az_buf_contents(src);
	for (uint32_t i = 0u; i < (uint32_t)(copy_bytes / 4ULL); i++) {
		s_dw[i] = 0x11223344u ^ (i * 0x9e3779b1u);
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	/* 4 MiB 64B 对齐走 R2D 并行拷贝 + 非 64B 偏移小块触发 CP_MEMCPY(0x75) 路径全覆盖 */
	az_cmd_blit_copy_buf(&s, src, 0ULL, dst, 0ULL, copy_bytes);
	az_cmd_blit_copy_buf(&s, src, 4ULL, dst, 4ULL, 1024ULL);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 1.0;
	rp.colors[0].clear_val[2] = 0.0;
	rp.colors[0].clear_val[3] = 1.0;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_end_render_pass(&s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_copy_tex(&s, rt, 0u, 0u, z0, sz3, surf_tex, 0u, 0u, z0);
	az_cmd_blit_tex_to_buf(&s, surf_tex, 0u, 0u, z0, sz3, out_px, 0ULL, pitch, img_bytes);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 1] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_tex_release(surf_tex);
		az_tex_release(rt);
		az_buf_release(src);
		az_buf_release(dst);
		az_buf_release(out_px);
#ifdef AZ_HOST_TEST
		free(mock_surf_mem);
#else
		CFRelease(iosurf);
#endif
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)surf_cpu;
	(void)dryrun;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || a.cp_memcpy_max_dw < 256u ||
	    g_mock_r2d_fills == 0u || g_mock_r2d_copies == 0u || g_mock_r2d_flushes < 2u ||
	    g_mock_fill_pat != 0xff00ff00u) {
		printf("[TEST 1] FAIL(dryrun): PM4 audit mismatch (memcpy_dw=%u fills=%u copies=%u flushes=%u pat=0x%08x)\n",
		    a.cp_memcpy_max_dw, g_mock_r2d_fills, g_mock_r2d_copies, g_mock_r2d_flushes, g_mock_fill_pat);
		fail = 1;
	} else {
		printf("[TEST 1] PASS(host-dryrun): 4MiB R2D-copy + CP_MEMCPY(%u dw) + 1080x2400 R2D(fills=%u copies=%u flushes=%u pat=0x%08x) + IOSurf zero-copy BO OK\n",
		    a.cp_memcpy_max_dw, g_mock_r2d_fills, g_mock_r2d_copies, g_mock_r2d_flushes, g_mock_fill_pat);
	}
	if (!fail) fail = st_hw_gpu_mips_check(dev, q);
#else
	if (dryrun) {
		printf("[TEST 1] PASS(dryrun): 4MiB Blit + 1080x2400 R2D + IOSurface %u encoded OK\n", sd.surface_id);
	} else {
		uint32_t bad_cpy = 0u, bad_px = 0u, bad_surf = 0u;
		uint32_t first_bad_idx = 0u, first_bad_val = 0u;
		const uint32_t *d_dw = (const uint32_t *)az_buf_contents(dst);
		for (uint32_t i = 0u; i < (uint32_t)(copy_bytes / 4ULL); i++) {
			if (d_dw[i] != s_dw[i]) bad_cpy++;
		}
		const uint32_t *out_dw = (const uint32_t *)az_buf_contents(out_px);
		for (uint32_t i = 0u; i < W * H; i++) {
			if (out_dw[i] != 0xff00ff00u) {
				if (bad_px == 0u) { first_bad_idx = i; first_bad_val = out_dw[i]; }
				bad_px++;
			}
		}
		IOSurfaceLock(iosurf, kIOSurfaceLockReadOnly, NULL);
		for (uint32_t y = 0u; y < H; y++) {
			const uint32_t *row = (const uint32_t *)((const uint8_t *)real_base + (size_t)y * real_pitch);
			for (uint32_t x = 0u; x < W; x++) {
				if (row[x] != 0xff00ff00u) bad_surf++;
			}
		}
		IOSurfaceUnlock(iosurf, kIOSurfaceLockReadOnly, NULL);
		if (bad_cpy != 0u || bad_px != 0u || bad_surf != 0u) {
			printf("[TEST 1] FAIL: bad_cpy=%u bad_px=%u bad_iosurf=%u px0=0x%08x first_bad[%u]=0x%08x\n",
			    bad_cpy, bad_px, bad_surf, out_dw[0], first_bad_idx, first_bad_val);
			fail = 1;
		} else {
			printf("[TEST 1] PASS(HW): 4MiB CP_MEMCPY + 1080x2400 R2D + IOSurface(id=%u) 2,592,000 px = 0x%08x (0 bad)\n",
			    sd.surface_id, out_dw[0]);
			fflush(stdout);
			fail = st_hw_gpu_mips_check(dev, q);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_tex_release(surf_tex);
	az_tex_release(rt);
	az_buf_release(src);
	az_buf_release(dst);
	az_buf_release(out_px);
#ifdef AZ_HOST_TEST
	free(mock_surf_mem);
#else
	CFRelease(iosurf);
#endif
	return fail;
}

/* ---- Test 2: A740 Compute IR3 硬件执行 (out[i] = in[i] * 3u + 7u) ---- */
static int
run_test2_compute_ir3(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *cs_sh = NULL;
	int rc = az_ir3_compile_spirv(comp, k_spv_t2_comp, sizeof(k_spv_t2_comp) / 4u,
	    AZ_STAGE_COMPUTE, "main", NULL, &cs_sh, err, sizeof(err));
	if (rc != 0 || cs_sh == NULL) {
		printf("[TEST 2] FAIL: az_ir3_compile_spirv(compute) failed (%d): %s\n", rc, err);
		return 1;
	}

	st_compute_pso_t cpso;
	memset(&cpso, 0, sizeof(cpso));
	cpso.cs = cs_sh;

	const uint32_t N = 1024u;
	az_buf_t *in_buf = az_buf_create(dev, (uint64_t)N * 4ULL, 0u, NULL);
	az_buf_t *out_buf = az_buf_create(dev, (uint64_t)N * 4ULL, 0u, NULL);
	if (in_buf == NULL || out_buf == NULL) {
		az_compiled_shader_free(cs_sh);
		return 1;
	}
	uint32_t *in_p = (uint32_t *)az_buf_contents(in_buf);
	uint32_t *out_p = (uint32_t *)az_buf_contents(out_buf);
	for (uint32_t i = 0u; i < N; i++) {
		in_p[i] = i * 17u + 5u;
		out_p[i] = 0u;
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_compute(&s);
	az_cmd_set_compute_pso(&s, (az_compute_pso_t *)&cpso);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_COMPUTE, 0u, in_buf, 0ULL);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_COMPUTE, 1u, out_buf, 0ULL);
	const uint32_t grid[3] = { N, 1u, 1u }, tg[3] = { 64u, 1u, 1u };
	az_cmd_dispatch(&s, true, grid, tg);
	az_cmd_end_compute(&s);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 2] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_buf_release(in_buf);
		az_buf_release(out_buf);
		az_compiled_shader_free(cs_sh);
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || !a.saw_rm6_compute || !a.saw_exec_cs ||
	    a.cs_ibo_cnt < 2u || a.imm_cnt == 0u || cs_sh->instrlen == 0u ||
	    !a.saw_thread_br_only || !a.saw_sp_mode_0x5 || a.saw_sp_mode_bad ||
	    a.cs_cfg_nuav < 2u || a.cs_usize < 2u || !a.saw_cs_uav_base ||
	    (a.cs_wie_cntl1 & (1u << 15)) == 0u) {
		printf("[TEST 2] FAIL(dryrun): rm6=%d exec_cs=%d ibo=%u imm=%u thr_br=%d sp_mode=%d/%d nuav=%u usize=%u uav_base=%d wie=0x%x\n",
		    a.saw_rm6_compute, a.saw_exec_cs, a.cs_ibo_cnt, a.imm_cnt,
		    a.saw_thread_br_only, a.saw_sp_mode_0x5, a.saw_sp_mode_bad,
		    a.cs_cfg_nuav, a.cs_usize, a.saw_cs_uav_base, a.cs_wie_cntl1);
		fail = 1;
	} else {
		printf("[TEST 2] PASS(host-dryrun): IR3 CS(%u dw, imm=%u) + RM6_COMPUTE + CP_EXEC_CS + IBO=%u nuav=%u (type4=%u type7=%u)\n",
		    cs_sh->bin_dwords, cs_sh->num_immediates, a.cs_ibo_cnt, a.cs_cfg_nuav, a.type4_cnt, a.type7_cnt);
	}
#else
	if (dryrun) {
		printf("[TEST 2] PASS(dryrun): IR3 CS(%u dw) compiled\n", cs_sh->bin_dwords);
	} else {
		uint32_t bad = 0u;
		for (uint32_t i = 0u; i < N; i++) {
			uint32_t exp = in_p[i] * 3u + 7u;
			if (out_p[i] != exp) bad++;
		}
		if (bad != 0u) {
			printf("[TEST 2] FAIL: compute mismatch bad=%u out[0..3]=%u,%u,%u,%u (exp=%u)\n",
			    bad, out_p[0], out_p[1], out_p[2], out_p[3], in_p[0] * 3u + 7u);
			fail = 1;
		} else {
			printf("[TEST 2] PASS(HW): Compute IR3 1024 elements exact match (out[0]=%u, out[1023]=%u)\n",
			    out_p[0], out_p[1023]);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_buf_release(in_buf);
	az_buf_release(out_buf);
	az_compiled_shader_free(cs_sh);
	return fail;
}

/* ---- Test 3: A740 Sysmem 3D 三角形 RenderPass (蓝底 0xff0000ff + 红三角 0xffff0000) ---- */
static int
run_test3_3d_triangle(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t3_vert, sizeof(k_spv_t3_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t3_frag, sizeof(k_spv_t3_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs, err, sizeof(err)) != 0) {
		printf("[TEST 3] FAIL: compile SPIR-V VS/FS failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		return 1;
	}

	st_render_pso_t rpso;
	memset(&rpso, 0, sizeof(rpso));
	rpso.vs = vs;
	rpso.fs = fs;
	if (az_ir3_link_vs_fs(vs, fs, &rpso.link, err, sizeof(err)) != 0) {
		printf("[TEST 3] FAIL: az_ir3_link_vs_fs failed: %s\n", err);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.colors[0].write_mask = 0xfu;
	rpso.desc.rasterization_enabled = 1u;

	const uint32_t W = 512u, H = 512u;
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = W; td.height = H; td.mipmap_levels = 1u;
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *out = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	if (rt == NULL || out == NULL) {
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 1.0;
	rp.colors[0].clear_val[3] = 1.0;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_scissors(&s, &sc, 1u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_tex_to_buf(&s, rt, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 3] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_tex_release(rt);
		az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || !a.saw_rm6_direct || !a.saw_mrt0_bgra ||
	    !a.saw_draw_auto || g_mock_fill_pat != 0xff0000ffu || !a.saw_vport_neg_yscale ||
	    !a.saw_thread_br_only || !a.saw_ps_wave_cntl || !a.saw_ps_cntl_1 ||
	    !a.saw_gras_cl_interp || !a.saw_sysmem_ccu_c0 || a.saw_rast_discard) {
		printf("[TEST 3] FAIL(dryrun): direct=%d mrt=%d draw=%d pat=0x%08x negy=%d thr=%d psw=%d psc=%d interp=%d ccu=%d discard=%d\n",
		    a.saw_rm6_direct, a.saw_mrt0_bgra, a.saw_draw_auto, g_mock_fill_pat, a.saw_vport_neg_yscale,
		    a.saw_thread_br_only, a.saw_ps_wave_cntl, a.saw_ps_cntl_1, a.saw_gras_cl_interp, a.saw_sysmem_ccu_c0,
		    a.saw_rast_discard);
		fail = 1;
	} else {
		printf("[TEST 3] PASS(host-dryrun): IR3 VS+FS(%u/%u dw, c_ubo=%d) + RM6_DIRECT_RENDER + BGRA MRT + Draw(auto) (type4=%u type7=%u)\n",
		    vs->bin_dwords, fs->bin_dwords, vs->constant_data_ubo, a.type4_cnt, a.type7_cnt);
	}
#else
	if (dryrun) {
		printf("[TEST 3] PASS(dryrun): VS+FS(%u/%u dw) compiled & linked\n", vs->bin_dwords, fs->bin_dwords);
	} else {
		const uint32_t *px = (const uint32_t *)az_buf_contents(out);
		uint32_t bad_out = 0u, bad_in = 0u;
		/* Metal NDC +Y 向上：(0,-0.5) 在下方 y=384 尖顶，(+-0.5,+0.5) 在上方 y=128 底边，直接锁死 Y 轴方向 */
		const uint32_t corners[7][2] = {
			{8u, 8u}, {503u, 8u}, {8u, 503u}, {503u, 503u},
			{200u, 350u}, {312u, 350u}, {256u, 400u}
		};
		for (int c = 0; c < 7; c++) {
			if (px[corners[c][1] * W + corners[c][0]] != 0xff0000ffu) bad_out++;
		}
		for (uint32_t y = 160u; y <= 240u; y++) {
			for (uint32_t x = 210u; x <= 300u; x++) {
				if (px[y * W + x] != 0xffff0000u) bad_in++;
			}
		}
		if (px[360u * W + 256u] != 0xffff0000u) bad_in++;
		if (bad_out != 0u || bad_in != 0u) {
			printf("[TEST 3] FAIL: top_in=0x%08x bot_out=0x%08x corner=0x%08x bad_in=%u bad_out=%u\n",
			    px[200u * W + 256u], px[350u * W + 200u], px[8u * W + 8u], bad_in, bad_out);
			fail = 1;
		} else {
			printf("[TEST 3] PASS(HW): Sysmem 3D Triangle (Metal +Y up) top=0x%08x tip=0x%08x out=0x%08x (0 bad)\n",
			    px[200u * W + 256u], px[360u * W + 256u], px[350u * W + 200u]);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_tex_release(rt);
	az_buf_release(out);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs);
	return fail;
}

/* ---- Test 4: A740 Sysmem 3D 双平面 NV12 1920x1080 -> BGRA8 采样（仿真抖音核心渲染） ---- */
static int
run_test4_nv12_render(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t4_vert, sizeof(k_spv_t4_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t4_frag, sizeof(k_spv_t4_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs, err, sizeof(err)) != 0) {
		printf("[TEST 4] FAIL: compile NV12 SPIR-V failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		return 1;
	}

	st_render_pso_t rpso;
	memset(&rpso, 0, sizeof(rpso));
	rpso.vs = vs;
	rpso.fs = fs;
	if (az_ir3_link_vs_fs(vs, fs, &rpso.link, err, sizeof(err)) != 0) {
		printf("[TEST 4] FAIL: az_ir3_link_vs_fs(NV12) failed: %s\n", err);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.colors[0].write_mask = 0xfu;
	rpso.desc.rasterization_enabled = 1u;

	const uint32_t W = 1920u, H = 1080u;
	uint8_t exp_bgr[4][3];

	az_tex_desc_t yd, uvd, rtd;
	memset(&yd, 0, sizeof(yd));
	yd.texture_type = AZ_MTL_TEX_2D; yd.pixel_format = AZ_MTL_FMT_R8_UNORM;
	yd.width = W; yd.height = H; yd.mipmap_levels = 1u;
	uvd = yd; uvd.pixel_format = AZ_MTL_FMT_RG8_UNORM; uvd.width = W / 2u; uvd.height = H / 2u;
	rtd = yd; rtd.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;

	az_iosurface_desc_t sd;
	memset(&sd, 0, sizeof(sd));
#ifdef AZ_HOST_TEST
	const uint64_t nv12_sz = 1920ULL * 1080ULL * 2ULL;
	uint8_t *nv12_cpu = (uint8_t *)calloc(1u, (size_t)nv12_sz);
	if (nv12_cpu == NULL) return 1;
	st_fill_nv12_colorbars(nv12_cpu, W, nv12_cpu + (size_t)W * H, W, W, H, exp_bgr);
	sd.surface_id = 0x420fu;
	sd.fourcc = 0x34323076u;
	sd.plane_count = 2u;
	sd.surface_width = W;
	sd.surface_height = H;
	sd.alloc_size = nv12_sz;
	sd.base_cpu = nv12_cpu;
	sd.plane_offset[0] = 0ULL;
	sd.plane_offset[1] = (uint64_t)W * H;
	sd.plane_row_bytes[0] = W;
	sd.plane_row_bytes[1] = W;
	uint32_t imp_before = atomic_load(&g_mock_iosurf_imports);
#else
	IOSurfaceRef yuv = st_make_iosurf((int)W, (int)H, '420v', 0);
	if (yuv == NULL || IOSurfaceGetPlaneCount(yuv) != 2u) {
		printf("[TEST 4] FAIL: IOSurfaceCreate('420v') failed\n");
		return 1;
	}
	IOSurfaceLock(yuv, 0, NULL);
	uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(yuv);
	uint8_t *p0 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(yuv, 0u);
	uint8_t *p1 = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(yuv, 1u);
	uint32_t s0 = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(yuv, 0u);
	uint32_t s1 = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(yuv, 1u);
	st_fill_nv12_colorbars(p0, s0, p1, s1, W, H, exp_bgr);
	IOSurfaceUnlock(yuv, 0, NULL);
	sd.surface_id = IOSurfaceGetID(yuv);
	sd.fourcc = '420v';
	sd.plane_count = 2u;
	sd.surface_width = W;
	sd.surface_height = H;
	sd.alloc_size = IOSurfaceGetAllocSize(yuv);
	sd.base_cpu = base;
	sd.plane_offset[0] = (uint64_t)(p0 - base);
	sd.plane_offset[1] = (uint64_t)(p1 - base);
	sd.plane_row_bytes[0] = s0;
	sd.plane_row_bytes[1] = s1;
#endif

	sd.plane = 0u;
	az_tex_t *tex_y = az_tex_create_iosurface(dev, &yd, &sd);
	sd.plane = 1u;
	az_tex_t *tex_uv = az_tex_create_iosurface(dev, &uvd, &sd);
	az_tex_t *rt = az_tex_create(dev, &rtd);
	az_buf_t *out = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);

	az_samp_desc_t samp_d;
	memset(&samp_d, 0, sizeof(samp_d));
	samp_d.normalized_coords = 1u;
	samp_d.lod_max_clamp = 15.0f;
	az_samp_t *samp = az_samp_create(dev, &samp_d);

	if (tex_y == NULL || tex_uv == NULL || rt == NULL || out == NULL || samp == NULL) {
		printf("[TEST 4] FAIL: NV12 resource creation failed: %s\n", az_last_error());
		return 1;
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 1.0;
	rp.colors[0].clear_val[3] = 1.0;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_scissors(&s, &sc, 1u);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, tex_y);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 1u, tex_uv);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, samp, 0.0f, 0.0f);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 1u, samp, 0.0f, 0.0f);
	az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u);
	az_cmd_end_render_pass(&s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_tex_to_buf(&s, rt, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 4] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_samp_release(samp);
		az_tex_release(tex_y);
		az_tex_release(tex_uv);
		az_tex_release(rt);
		az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
#ifdef AZ_HOST_TEST
		free(nv12_cpu);
#else
		CFRelease(yuv);
#endif
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	uint32_t imp_delta = atomic_load(&g_mock_iosurf_imports) - imp_before;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || !a.saw_rm6_direct || !a.saw_draw_auto ||
	    a.tex_const_cnt < 2u || a.tex_samp_cnt < 2u || a.imm_cnt < 2u || imp_delta != 1u ||
	    !a.saw_ps_prefetch_idx || !a.saw_ps_texmemobj_base || !a.saw_ps_sampler_base ||
	    a.saw_rast_discard) {
		printf("[TEST 4] FAIL(dryrun): tex=%u samp=%u imm=%u imp=%u direct=%d draw=%d pf_idx=%d tbase=%d sbase=%d discard=%d\n",
		    a.tex_const_cnt, a.tex_samp_cnt, a.imm_cnt, imp_delta, a.saw_rm6_direct, a.saw_draw_auto,
		    a.saw_ps_prefetch_idx, a.saw_ps_texmemobj_base, a.saw_ps_sampler_base, a.saw_rast_discard);
		fail = 1;
	} else {
		printf("[TEST 4] PASS(host-dryrun): NV12 1920x1080 single-import=%u tex=%u samp=%u imm=%u link_vars=%u (exp BGR[0]=%u,%u,%u [1]=%u,%u,%u)\n",
		    imp_delta, a.tex_const_cnt, a.tex_samp_cnt, a.imm_cnt, rpso.link.cnt,
		    exp_bgr[0][0], exp_bgr[0][1], exp_bgr[0][2], exp_bgr[1][0], exp_bgr[1][1], exp_bgr[1][2]);
	}
#else
	if (dryrun) {
		printf("[TEST 4] PASS(dryrun): NV12 VS+FS(%u/%u dw) compiled & linked\n", vs->bin_dwords, fs->bin_dwords);
	} else {
		const uint8_t *px = (const uint8_t *)az_buf_contents(out);
		const uint32_t bar_w = W / 4u;
		uint32_t bad = 0u;
		int max_err = 0;
		for (uint32_t b = 0u; b < 4u; b++) {
			for (uint32_t y = 128u; y < H - 128u; y += 8u) {
				for (uint32_t x = b * bar_w + 48u; x < (b + 1u) * bar_w - 48u; x += 8u) {
					const uint8_t *p = px + ((size_t)y * W + x) * 4u;
					for (int c = 0; c < 3; c++) {
						int d = (int)p[c] - (int)exp_bgr[b][c];
						if (d < 0) d = -d;
						if (d > max_err) max_err = d;
						if (d > 2) bad++;
					}
				}
			}
		}
		if (bad != 0u) {
			const uint8_t *p0 = px + ((size_t)(H / 2u) * W + bar_w / 2u) * 4u;
			const uint8_t *p1 = px + ((size_t)(H / 2u) * W + bar_w + bar_w / 2u) * 4u;
			printf("[TEST 4] FAIL: NV12 RGB diff > 2 count=%u max_err=%d bar0=(%u,%u,%u exp %u,%u,%u) bar1=(%u,%u,%u exp %u,%u,%u)\n",
			    bad, max_err, p0[0], p0[1], p0[2], exp_bgr[0][0], exp_bgr[0][1], exp_bgr[0][2],
			    p1[0], p1[1], p1[2], exp_bgr[1][0], exp_bgr[1][1], exp_bgr[1][2]);
			fail = 1;
		} else {
			printf("[TEST 4] PASS(HW): NV12 1920x1080 -> BGRA8 4-bar check OK (max_err=%d <= 2)\n", max_err);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_samp_release(samp);
	az_tex_release(tex_y);
	az_tex_release(tex_uv);
	az_tex_release(rt);
	az_buf_release(out);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs);
#ifdef AZ_HOST_TEST
	free(nv12_cpu);
#else
	CFRelease(yuv);
#endif
	return fail;
}

/* ---- Test 5: A740 GMEM 2 MiB 片上分箱 + D32F_S8 深度遮挡与非 16 对齐右边缘 TILE6_2 回写黄金验收 ---- */
static int
run_test5_gmem_depth(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t5_vert, sizeof(k_spv_t5_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t5_frag, sizeof(k_spv_t5_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs, err, sizeof(err)) != 0) {
		printf("[TEST 5] FAIL: compile GMEM depth SPIR-V failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		return 1;
	}

	st_render_pso_t rpso;
	memset(&rpso, 0, sizeof(rpso));
	rpso.vs = vs;
	rpso.fs = fs;
	if (az_ir3_link_vs_fs(vs, fs, &rpso.link, err, sizeof(err)) != 0) {
		printf("[TEST 5] FAIL: az_ir3_link_vs_fs failed: %s\n", err);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.colors[0].write_mask = 0xfu;
	rpso.desc.depth_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	rpso.desc.stencil_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	rpso.desc.rasterization_enabled = 1u;

	const uint32_t W = 1080u, H = 2400u;
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = W; td.height = H; td.mipmap_levels = 1u;
	az_tex_t *rt = az_tex_create(dev, &td);

	td.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	az_tex_t *ds_tex = az_tex_create(dev, &td);

	az_ds_desc_t dsd;
	memset(&dsd, 0, sizeof(dsd));
	dsd.depth_compare_fn = 1u; /* MTLCompareFunctionLess */
	dsd.depth_write_enabled = 1u;
	az_ds_t *ds_state = az_ds_create(dev, &dsd);

	az_buf_t *out = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	if (rt == NULL || ds_tex == NULL || ds_state == NULL || out == NULL) {
		if (rt) az_tex_release(rt);
		if (ds_tex) az_tex_release(ds_tex);
		if (ds_state) az_ds_release(ds_state);
		if (out) az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}

	uint32_t *out_init = (uint32_t *)az_buf_contents(out);
	if (out_init != NULL) {
		out_init[1200u * W + 120u] = 0x11223344u;
		out_init[1200u * W + 1072u] = 0x11223344u;
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 0.0;
	rp.colors[0].clear_val[3] = 1.0;

	rp.has_depth_stencil = 3u;
	rp.depth.tex = ds_tex;
	rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
	rp.depth.store_action = AZ_MTL_STORE_DONT_CARE;
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = ds_tex;
	rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
	rp.stencil.store_action = AZ_MTL_STORE_DONT_CARE;
	rp.stencil.clear_val[0] = 0.0;

	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_set_depth_stencil(&s, ds_state);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_scissors(&s, &sc, 1u);

	/* Draw 1 (先绘制近处红色 z=0.25，x_left_ndc=0.60 -> x in [864..1079]) */
	const float vs_p1[4] = { 0.60f, 0.25f, 0.0f, 0.0f };
	const float fs_c1[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
	az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, vs_p1, sizeof(vs_p1));
	az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c1, sizeof(fs_c1));
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);

	/* Draw 2 (后绘制远处更大绿色 z=0.75，x_left_ndc=-0.20 -> x in [432..1079]，重叠区必须被深度测试遮挡裁切) */
	const float vs_p2[4] = { -0.20f, 0.75f, 0.0f, 0.0f };
	const float fs_c2[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
	az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, vs_p2, sizeof(vs_p2));
	az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c2, sizeof(fs_c2));
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);

	az_cmd_end_render_pass(&s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_tex_to_buf(&s, rt, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 5] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_ds_release(ds_state);
		az_tex_release(ds_tex);
		az_tex_release(rt);
		az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || a.rm6_bin_start_cnt <= 1u ||
	    a.rm6_bin_start_cnt != a.rm6_bin_end_cnt || a.rm6_bin_eod_cnt != 0u ||
	    !a.saw_depth_gmem || !a.saw_stencil_gmem || !a.saw_depth_tile63 || !a.saw_msaa_1x_dis ||
	    a.blit_store_cnt == 0u || a.r2d_tile62_cnt == 0u ||
	    !a.saw_thread_br_only || !a.saw_gmem_ccu_7a6 || !a.saw_sysmem_ccu_c0 ||
	    a.saw_gmem_8e06_zero || !a.saw_gmem_8e06_valid || !a.saw_8e09_7 || a.saw_blit_clear_ds_bad ||
	    a.saw_rast_discard || a.saw_r2d_linear_yuv_bad ||
	    !a.saw_r2d_scissor_on || !a.saw_r2d_src_size_fb || !a.saw_gras_resolve_clip) {
		printf("[TEST 5] FAIL(dryrun): tiles=%u/%u eod=%u depth=%d st=%d t63=%d msaa1x=%d store=%u tile62=%u thr=%d gmem_ccu=%d sys_ccu=%d e06z=%d e06v=%d e09=%d clrbad=%d discard=%d yuv_bad=%d sc=%d fb=%d clip=%d\n",
		    a.rm6_bin_start_cnt, a.rm6_bin_end_cnt, a.rm6_bin_eod_cnt, a.saw_depth_gmem, a.saw_stencil_gmem,
		    a.saw_depth_tile63, a.saw_msaa_1x_dis, a.blit_store_cnt, a.r2d_tile62_cnt,
		    a.saw_thread_br_only, a.saw_gmem_ccu_7a6, a.saw_sysmem_ccu_c0,
		    a.saw_gmem_8e06_zero, a.saw_gmem_8e06_valid, a.saw_8e09_7, a.saw_blit_clear_ds_bad,
		    a.saw_rast_discard, a.saw_r2d_linear_yuv_bad, a.saw_r2d_scissor_on,
		    a.saw_r2d_src_size_fb, a.saw_gras_resolve_clip);
		fail = 1;
	} else {
		printf("[TEST 5] PASS(host-dryrun): 1080x2400 GMEM+D32S8 (%u tiles, blit_store=%u, r2d_tile62=%u, type4=%u type7=%u)\n",
		    a.rm6_bin_start_cnt, a.blit_store_cnt, a.r2d_tile62_cnt, a.type4_cnt, a.type7_cnt);
	}
#else
	if (dryrun) {
		printf("[TEST 5] PASS(dryrun): GMEM VS+FS(%u/%u dw) compiled & linked\n", vs->bin_dwords, fs->bin_dwords);
	} else {
		const uint32_t *px = (const uint32_t *)az_buf_contents(out);
		uint32_t bad_bg = 0u, bad_green = 0u, bad_red = 0u, bad_edge = 0u;
		for (uint32_t y = 1170u; y <= 1230u; y += 10u) {
			if (px[y * W + 120u] != 0xff000000u) bad_bg++;    /* 背景黑 */
			if (px[y * W + 640u] != 0xff00ff00u) bad_green++; /* 仅远处绿 */
			if (px[y * W + 920u] != 0xffff0000u) bad_red++;   /* 深度遮挡保留近处红(对齐Tile) */
			if (px[y * W + 1072u] != 0xffff0000u) bad_edge++; /* 非16对齐右边缘 TILE6_2 红 */
		}
		if (bad_bg != 0u || bad_green != 0u || bad_red != 0u || bad_edge != 0u) {
			printf("[TEST 5] FAIL: bg=0x%08x green=0x%08x red=0x%08x edge=0x%08x (bad=%u/%u/%u/%u)\n",
			    px[1200u * W + 120u], px[1200u * W + 640u], px[1200u * W + 920u], px[1200u * W + 1072u],
			    bad_bg, bad_green, bad_red, bad_edge);
			fail = 1;
		} else {
			printf("[TEST 5] PASS(HW): GMEM 1080x2400 D32S8 bg=0x%08x green=0x%08x red=0x%08x edge_tile62=0x%08x\n",
			    px[1200u * W + 120u], px[1200u * W + 640u], px[1200u * W + 920u], px[1200u * W + 1072u]);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_ds_release(ds_state);
	az_tex_release(ds_tex);
	az_tex_release(rt);
	az_buf_release(out);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs);
	return fail;
}

/* ---- Test 6: 4x MSAA 1080x2400 GMEM Clear + UInt16 0xFFFF Restart + 非64B对齐 16B UBO + Resolve + R2D Blit ---- */
static int
run_test6_msaa_gmem_restart_and_r2d(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t6_vert, sizeof(k_spv_t6_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t5_frag, sizeof(k_spv_t5_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs, err, sizeof(err)) != 0) {
		printf("[TEST 6] FAIL: compile MSAA+Restart SPIR-V failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		return 1;
	}

	st_render_pso_t rpso;
	memset(&rpso, 0, sizeof(rpso));
	rpso.vs = vs;
	rpso.fs = fs;
	if (az_ir3_link_vs_fs(vs, fs, &rpso.link, err, sizeof(err)) != 0) {
		printf("[TEST 6] FAIL: az_ir3_link_vs_fs failed: %s\n", err);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.colors[0].write_mask = 0xfu;
	rpso.desc.sample_count = 4u;
	rpso.desc.rasterization_enabled = 1u;

	const uint32_t W = 1080u, H = 2400u;
	az_tex_desc_t td_msaa = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = W, .height = H, .depth = 1u, .mipmap_levels = 1u, .sample_count = 4u, .array_length = 1u,
	};
	az_tex_desc_t td_1x = td_msaa;
	td_1x.sample_count = 1u;
	az_tex_t *rt_msaa = az_tex_create(dev, &td_msaa);
	az_tex_t *rt_res = az_tex_create(dev, &td_1x);
	az_tex_t *rt_copy = az_tex_create(dev, &td_1x);

	/* 20B 缓冲在 +4 偏移处写入 16B (<64B) vec4 纯红颜色，刻意构造非 64B 对齐小 Uniform */
	uint8_t ubo_raw[20];
	memset(ubo_raw, 0, sizeof(ubo_raw));
	const float red_col[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
	memcpy(ubo_raw + 4u, red_col, sizeof(red_col));
	az_buf_t *ubo_buf = az_buf_create(dev, sizeof(ubo_raw), 0u, ubo_raw);

	/* 9 个 UInt16 索引：左右两段独立 TriangleStrip，中间以 0xFFFF Primitive Restart 隔断 */
	const uint16_t indices[9] = { 0u, 1u, 2u, 3u, 0xffffu, 4u, 5u, 6u, 7u };
	az_buf_t *idx_buf = az_buf_create(dev, sizeof(indices), 0u, indices);
	az_buf_t *out = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	if (rt_msaa == NULL || rt_res == NULL || rt_copy == NULL || ubo_buf == NULL || idx_buf == NULL || out == NULL) {
		if (rt_msaa) az_tex_release(rt_msaa);
		if (rt_res) az_tex_release(rt_res);
		if (rt_copy) az_tex_release(rt_copy);
		if (ubo_buf) az_buf_release(ubo_buf);
		if (idx_buf) az_buf_release(idx_buf);
		if (out) az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return 1;
	}

	uint32_t *out_init = (uint32_t *)az_buf_contents(out);
	if (out_init != NULL) {
		out_init[1200u * W + 216u] = 0x11223344u;
		out_init[1200u * W + 540u] = 0x11223344u;
		out_init[1200u * W + 864u] = 0x11223344u;
	}

#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif

	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 4u; rp.color_mask = 1u;
	rp.colors[0].tex = rt_msaa;
	rp.colors[0].resolve_tex = rt_res;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_MS_RESOLVE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 0.0;
	rp.colors[0].clear_val[3] = 1.0;

	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_scissors(&s, &sc, 1u);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_FRAGMENT, 0u, ubo_buf, 4ULL);
	az_cmd_draw_indexed(&s, 4u /* TriangleStrip */, 9u, 0u /* UInt16 */, idx_buf, 0ULL, 1u, 0, 0u);
	az_cmd_end_render_pass(&s);

	/* 紧接 GMEM 退出后下发 R2D 纹理拷贝 + 回读，实测 0xb2d1 / WINDOW_OFFSET 归零不歪斜 */
	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_copy_tex(&s, rt_res, 0u, 0u, z0, sz3, rt_copy, 0u, 0u, z0);
	az_cmd_blit_tex_to_buf(&s, rt_copy, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);

	if (submit_and_wait(q, &s) != 0) {
		printf("[TEST 6] FAIL: GPU submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s);
		az_tex_release(rt_msaa);
		az_tex_release(rt_res);
		az_tex_release(rt_copy);
		az_buf_release(ubo_buf);
		az_buf_release(idx_buf);
		az_buf_release(out);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		return -1;
	}

	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!st_audit_captured_pm4(&a) || a.rm6_bin_start_cnt <= 1u ||
	    a.rm6_bin_start_cnt != a.rm6_bin_end_cnt || a.rm6_bin_eod_cnt != 0u ||
	    !a.saw_clear_msaa_4x || !a.saw_resolve_msaa_4x ||
	    !a.saw_vpc_restart_1 || !a.saw_pc_restart_1 || !a.saw_restart_idx_u16 ||
	    !a.saw_fs_ubo_aligned || a.saw_fs_ubo_unaligned ||
	    !a.saw_win_zero_sp || !a.saw_win_zero_tpl1 || !a.saw_win_zero_a2d ||
	    !a.saw_win_zero_rb || !a.saw_win_zero_res || g_mock_r2d_copies == 0u) {
		printf("[TEST 6] FAIL(dryrun): tiles=%u/%u clr4x=%d res4x=%d vpc=%d pc=%d rst=%d ubo_al=%d ubo_unal=%d win=%d/%d/%d/%d/%d r2d=%u\n",
		    a.rm6_bin_start_cnt, a.rm6_bin_end_cnt, a.saw_clear_msaa_4x, a.saw_resolve_msaa_4x,
		    a.saw_vpc_restart_1, a.saw_pc_restart_1, a.saw_restart_idx_u16,
		    a.saw_fs_ubo_aligned, a.saw_fs_ubo_unaligned,
		    a.saw_win_zero_sp, a.saw_win_zero_tpl1, a.saw_win_zero_a2d,
		    a.saw_win_zero_rb, a.saw_win_zero_res, g_mock_r2d_copies);
		fail = 1;
	} else {
		printf("[TEST 6] PASS(host-dryrun): 4xMSAA+0xFFFF+RealignUBO+Resolve+R2D (%u tiles, type4=%u type7=%u)\n",
		    a.rm6_bin_start_cnt, a.type4_cnt, a.type7_cnt);
	}
#else
	if (dryrun) {
		printf("[TEST 6] PASS(dryrun): MSAA+Restart VS+FS(%u/%u dw) compiled & linked\n", vs->bin_dwords, fs->bin_dwords);
	} else {
		const uint32_t *px = (const uint32_t *)az_buf_contents(out);
		uint32_t bad_left = 0u, bad_right = 0u, bad_gap = 0u, bad_bg = 0u;
		for (uint32_t y = 1100u; y <= 1300u; y += 20u) {
			if (px[y * W + 216u] != 0xffff0000u) bad_left++;  /* 左侧 Strip 必须纯红 */
			if (px[y * W + 864u] != 0xffff0000u) bad_right++; /* 右侧 Strip 必须纯红 */
			if (px[y * W + 540u] != 0xff000000u) bad_gap++;   /* 中间必须保持 Clear 黑(无飞线) */
		}
		if (px[200u * W + 540u] != 0xff000000u || px[2200u * W + 540u] != 0xff000000u) {
			bad_bg++;
		}
		if (bad_left != 0u || bad_right != 0u || bad_gap != 0u || bad_bg != 0u) {
			printf("[TEST 6] FAIL: left=0x%08x gap=0x%08x right=0x%08x top=0x%08x (bad=%u/%u/%u/%u)\n",
			    px[1200u * W + 216u], px[1200u * W + 540u], px[1200u * W + 864u], px[200u * W + 540u],
			    bad_left, bad_gap, bad_right, bad_bg);
			fail = 1;
		} else {
			printf("[TEST 6] PASS(HW): 4xMSAA+0xFFFF+RealignUBO+Resolve+R2D left=0x%08x gap=0x%08x right=0x%08x\n",
			    px[1200u * W + 216u], px[1200u * W + 540u], px[1200u * W + 864u]);
		}
	}
#endif
	fflush(stdout);

	az_cmd_stream_destroy(&s);
	az_tex_release(rt_msaa);
	az_tex_release(rt_res);
	az_tex_release(rt_copy);
	az_buf_release(ubo_buf);
	az_buf_release(idx_buf);
	az_buf_release(out);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs);
	return fail;
}

/* ---- Test 7: A740 1080x2400 片上 GMEM 原生 framebuffer_fetch (fb_read) 多层透明混合黄金像素自测 ---- */
static void
st_record_t7_pass(az_cmd_stream_t *s, az_tex_t *rt, az_buf_t *out, uint32_t W, uint32_t H,
    st_render_pso_t *rpso_plain, st_render_pso_t *rpso_fb)
{
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 0.5;
	rp.colors[0].clear_val[3] = 1.0;

	az_cmd_begin_render_pass(s, &rp);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(s, &vp, 1u);
	az_cmd_set_scissors(s, &sc, 1u);

	/* Draw 0: 普通非 fb_read 底层绿色三角形 (NO_FLUSH, x in [270..1079]) */
	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_plain);
	const float vs_p0[4] = { -0.50f, 0.5f, 0.0f, 0.0f };
	const float fs_c0[4] = { 0.0f, 0.8f, 0.0f, 1.0f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p0, sizeof(vs_p0));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c0, sizeof(fs_c0));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	/* Draw 1: 切入 [[color(0)]] fb_read (FLUSH_PER_OVERLAP) 半透红叠加 (x in [540..1079]) */
	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_fb);
	const float vs_p1[4] = { 0.00f, 0.5f, 0.0f, 0.0f };
	const float fs_c1[4] = { 1.0f, 0.0f, 0.0f, 0.5f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p1, sizeof(vs_p1));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c1, sizeof(fs_c1));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	/* Draw 2: 连续第二层 [[color(0)]] fb_read 半透蓝跨 Tile + 非 16 对齐右边缘重叠混合 (x in [756..1079]) */
	const float vs_p2[4] = { 0.40f, 0.5f, 0.0f, 0.0f };
	const float fs_c2[4] = { 0.0f, 0.0f, 1.0f, 0.5f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p2, sizeof(vs_p2));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c2, sizeof(fs_c2));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	az_cmd_end_render_pass(s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_tex_to_buf(s, rt, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);
}

#ifndef AZ_HOST_TEST
/*
 * r473 Test 7b：在 Test 7 结果之上再做一次 LOAD+STORE 局部 Pass（非 16x4 对齐、跨 Tile 的 Scissor），
 * GMEM 路径启用 Tile 内脏矩形裁剪（只 Load/Store Tile∩Dirty），与 Sysmem 逐像素对拍：
 * 框内 fb_read 混合结果、框外旧像素必须全部一致。
 */
static void
st_record_t7_partial(az_cmd_stream_t *s, az_tex_t *rt, az_buf_t *out, uint32_t W, uint32_t H,
    st_render_pso_t *rpso_plain, st_render_pso_t *rpso_fb)
{
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	az_cmd_begin_render_pass(s, &rp);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 301u, 997u, 457u, 411u };
	az_cmd_set_viewports(s, &vp, 1u);
	az_cmd_set_scissors(s, &sc, 1u);

	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_fb);
	const float vs_a[4] = { -0.90f, 0.5f, 0.0f, 0.0f };
	const float fs_a[4] = { 0.0f, 0.0f, 1.0f, 0.5f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_a, sizeof(vs_a));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_a, sizeof(fs_a));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_plain);
	const float vs_b[4] = { 0.10f, 0.5f, 0.0f, 0.0f };
	const float fs_b[4] = { 0.8f, 0.8f, 0.0f, 1.0f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_b, sizeof(vs_b));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_b, sizeof(fs_b));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_fb);
	const float vs_c[4] = { -0.30f, 0.5f, 0.0f, 0.0f };
	const float fs_c[4] = { 1.0f, 0.0f, 0.0f, 0.5f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_c, sizeof(vs_c));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c, sizeof(fs_c));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	az_cmd_blit_tex_to_buf(s, rt, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);
}

static int
st_t7_partial_check(az_queue_t *q, az_tex_t *rt_ref, az_tex_t *rt_gmem, az_buf_t *out_ref, az_buf_t *out_gmem,
    uint32_t W, uint32_t H, st_render_pso_t *rpso_plain, st_render_pso_t *rpso_fb)
{
	az_cmd_stream_t s1, s2;
	setenv("AZ_SYSMEM_ONLY", "1", 1);
	az_cmd_stream_init(&s1, 4096u);
	st_record_t7_partial(&s1, rt_ref, out_ref, W, H, rpso_plain, rpso_fb);
	const int rc1 = submit_and_wait(q, &s1);
	unsetenv("AZ_SYSMEM_ONLY");
	setenv("AZ_GMEM", "1", 1);
	az_cmd_stream_init(&s2, 4096u);
	st_record_t7_partial(&s2, rt_gmem, out_gmem, W, H, rpso_plain, rpso_fb);
	const int rc2 = submit_and_wait(q, &s2);
	unsetenv("AZ_GMEM");
	az_cmd_stream_destroy(&s1);
	az_cmd_stream_destroy(&s2);
	if (rc1 != 0 || rc2 != 0) {
		printf("[TEST 7] FAIL(HW-partial): submit rc=%d/%d\n", rc1, rc2);
		return 1;
	}
	const uint8_t *p_ref = (const uint8_t *)az_buf_contents(out_ref);
	const uint8_t *p_gm  = (const uint8_t *)az_buf_contents(out_gmem);
	uint32_t diff_px = 0u, in_px = 0u, fx = 0u, fy = 0u;
	int max_err = 0;
	for (uint32_t y = 0u; y < H; y++) {
		for (uint32_t x = 0u; x < W; x++) {
			const size_t off = ((size_t)y * W + x) * 4u;
			int px_err = 0;
			for (int c = 0; c < 4; c++) {
				int d = (int)p_gm[off + (size_t)c] - (int)p_ref[off + (size_t)c];
				if (d < 0) d = -d;
				if (d > px_err) px_err = d;
			}
			if (px_err > max_err) max_err = px_err;
			if (px_err != 0) {
				if (diff_px == 0u) { fx = x; fy = y; }
				diff_px++;
			}
			if (x >= 301u && x < 758u && y >= 997u && y < 1408u) in_px++;
		}
	}
	/* 框内必须真的画了东西（与 Test 7 结果不同），防止双路都没画而假通过 */
	const size_t pin = ((size_t)1200u * W + 700u) * 4u;
	const bool drew = !(p_gm[pin] == 128u && p_gm[pin + 1u] == 51u && p_gm[pin + 2u] == 64u) &&
	    !(p_gm[pin] == 0u && p_gm[pin + 1u] == 102u && p_gm[pin + 2u] == 128u);
	if (max_err != 0 || diff_px != 0u || !drew) {
		const size_t boff = ((size_t)fy * W + fx) * 4u;
		printf("[TEST 7] FAIL(HW-partial): inner-tile dirty clip max_err=%d diff_px=%u drew=%d first@(%u,%u) gm=(%u,%u,%u) ref=(%u,%u,%u)\n",
		    max_err, diff_px, (int)drew, fx, fy, p_gm[boff], p_gm[boff + 1], p_gm[boff + 2],
		    p_ref[boff], p_ref[boff + 1], p_ref[boff + 2]);
		return 1;
	}
	printf("[TEST 7] PASS(HW-partial): GMEM inner-tile dirty clip (scissor 301,997 457x411, %u px) vs Sysmem exact match (max_err=0) in=(%u,%u,%u)\n",
	    in_px, p_gm[pin], p_gm[pin + 1u], p_gm[pin + 2u]);
	return 0;
}
#endif

/* Two distant unaligned draws over loaded or cleared BGRA contents. Check
 * every pixel, including tiles whose command list ends before any draw. */
enum st_corner_test { ST_SPARSE, ST_TILE_PREFIX, ST_TILE_INTERIOR, ST_TILE_RUNS, ST_TILE_WIDE, ST_CCU_CHAIN,
    ST_TILE_MID, ST_CCU_SYSMEM, ST_TILE_VIEWPORT };

static int
st_t7_two_corners(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp,
    st_render_pso_t *plain, enum st_corner_test pattern)
{
	static const char *const labels[] = {"sparse", "tile-prefix", "tile-interior", "tile-runs", "tile-wide", "ccu-chain",
	    "tile-mid", "ccu-sysmem", "tile-viewport"};
	const char *label = labels[pattern];
	const bool sys_chain = pattern == ST_CCU_SYSMEM;
	const bool chain = pattern == ST_CCU_CHAIN || sys_chain;
	const bool viewport = pattern == ST_TILE_VIEWPORT;
	const bool medium = pattern == ST_TILE_MID || viewport;
	const bool wide = pattern == ST_TILE_WIDE || chain || medium;
	const bool clear = pattern != ST_SPARSE, interior = pattern == ST_TILE_INTERIOR || wide;
	const bool groups = pattern == ST_TILE_RUNS;
	const unsigned strips = medium ? 8u : 32u;
	const uint32_t w = 1125u, h = 2436u;
	const az_scissor_desc_t rects[] = {{17, 13, 61, 39}, {1059, 2389, 66, 47}};
	const float colors[][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}};
	const float increments[][4] = {{1.0f/255.0f, 0, 0, 0}, {0, 1.0f/255.0f, 0, 0}};
	const az_tex_desc_t desc = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=w, .height=h, .depth=1, .mipmap_levels=1, .sample_count=1, .array_length=1};
	az_tex_t *rt = az_tex_create(dev, &desc);
	az_buf_t *out = az_buf_create(dev, (uint64_t)w * h * 4u, 0u, NULL);
	az_tex_t *other = wide ? az_tex_create(dev, &desc) : NULL;
	az_buf_t *other_out = wide ? az_buf_create(dev, (uint64_t)w * h * 4u, 0u, NULL) : NULL;
	az_compiled_shader_t *vs = NULL;
	az_cmd_stream_t cmds;
	az_cmd_stream_init(&cmds, 4096u);
	st_render_pso_t pso = *plain;
	if (groups) {
		az_color_blend_desc_t *blend = &pso.desc.colors[0];
		blend->blending_enabled = 1u;
		blend->src_rgb_factor = blend->dst_rgb_factor = 1u;
		blend->src_alpha_factor = blend->dst_alpha_factor = 1u;
	}
	char err[256] = {0};
	int fail = 1;
	if (!rt || !rt->cpu_ptr || !out || !az_buf_contents(out)) goto finish;
	if (wide && (!other || !other_out || !az_buf_contents(other_out))) goto finish;
	if (az_ir3_compile_spirv(comp, k_spv_t4_vert, sizeof(k_spv_t4_vert)/sizeof(uint32_t),
	    AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err))) goto finish;
	pso.vs = vs;
	if (az_ir3_link_vs_fs(vs, pso.fs, &pso.link, err, sizeof(err))) goto finish;
#ifndef AZ_HOST_TEST
	const az_tex_mip_layout_t *mip = &rt->layout.mips[0];
	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)((uint8_t *)rt->cpu_ptr + mip->offset + y*(size_t)mip->row_bytes);
		for (uint32_t x = 0; x < w; x++) row[x] = 0xff400080u | (((x + 3u*y) & 0xffu) << 8);
	}
	memset(az_buf_contents(out), 0x59, (size_t)w * h * 4u);
	if (wide) memset(az_buf_contents(other_out), 0x59, (size_t)w * h * 4u);
	az_cpu_write_barrier();
#endif
	az_cmd_begin_render_pass_t rp = {.width=w, .height=h, .array_length=1, .sample_count=1, .color_mask=1};
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = clear ? AZ_MTL_LOAD_CLEAR : AZ_MTL_LOAD_LOAD;
	rp.colors[0].clear_val[2] = groups ? 0.0 : 1.0;
	rp.colors[0].clear_val[3] = 1.0;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	if (wide) {
		/* A second stored RT forces eight tiles. Its clear must survive all
		 * 64 changes of scissor and fragment constants on the first RT. */
		rp.color_mask = 3u;
		rp.colors[1] = rp.colors[0];
		rp.colors[1].tex = other;
		rp.colors[1].clear_val[0] = 1.0;
	}
	if (az_cmd_begin_render_pass(&cmds, &rp)) goto finish;
	az_cmd_set_render_pso(&cmds, (az_render_pso_t *)&pso);
	for (unsigned draw = 0; draw < (groups ? 4u : interior ? 2u*strips : 2u); ++draw) {
		const unsigned i = draw % 2u;
		az_scissor_desc_t clip = rects[i];
		if (interior) {
			/* Every draw paints its own strip exactly once. Missing even one
			 * draw or retaining the preceding colour changes the readback. */
			const unsigned strip = draw / 2u;
			const unsigned left = strip * clip.width / strips;
			clip.x += left;
			clip.width = (strip + 1u) * clip.width / strips - left;
		}
		if (viewport) {
			/* Pixel centers remain inside. The two corners use opposite Y
			 * directions and retain the default full-frame screen scissor. */
			const double top = clip.y + 0.125, extent = clip.height - 0.25;
			const az_viewport_desc_t vp = {clip.x + 0.125, i ? top+extent : top,
			    clip.width - 0.25, i ? -extent : extent, 0, 1};
			az_cmd_set_viewports(&cmds, &vp, 1u);
		} else {
			az_cmd_set_scissors(&cmds, &clip, 1u);
		}
		if (az_cmd_set_bytes(&cmds, AZ_BIND_STAGE_FRAGMENT, 0,
		        groups ? increments[i] : colors[i], sizeof(colors[i]))) goto finish;
		/* With additive blending every retained draw changes the expected byte. */
		for (unsigned repeat = 0; repeat < (groups ? 40u : 1u); ++repeat)
			if (az_cmd_draw(&cmds, 3u, 0u, 6u, 1u, 0u)) goto finish;
	}
	const uint32_t origin[3] = {0, 0, 0}, size[3] = {w, h, 1};
	if (az_cmd_end_render_pass(&cmds)) goto finish;
	const az_scissor_desc_t center = {390u, 880u, 77u, 63u};
	if (chain) {
		/* Swap the two stored RTs. The second pass loads their different
		 * contents, then paints only the center of the formerly clear RT. */
		rp.colors[0].tex = other;
		rp.colors[1].tex = rt;
		rp.colors[0].load_action = rp.colors[1].load_action = AZ_MTL_LOAD_LOAD;
		if (az_cmd_begin_render_pass(&cmds, &rp)) goto finish;
		az_cmd_set_render_pso(&cmds, (az_render_pso_t *)&pso);
		/* A fragment-stage binding aliasing an RT forces the normal sysmem path.
		 * The solid-color shader does not read this slot. */
		if (sys_chain) az_cmd_set_texture(&cmds, AZ_BIND_STAGE_FRAGMENT, 1u, other);
		az_cmd_set_scissors(&cmds, &center, 1u);
		if (az_cmd_set_bytes(&cmds, AZ_BIND_STAGE_FRAGMENT, 0, colors[1], sizeof(colors[1])) ||
		    az_cmd_draw(&cmds, 3u, 0u, 6u, 1u, 0u) || az_cmd_end_render_pass(&cmds)) goto finish;
	}
	if (az_cmd_blit_tex_to_buf(&cmds, rt, 0, 0, origin, size, out, 0, w*4u, (uint64_t)w*h*4u)) goto finish;
	if (wide && az_cmd_blit_tex_to_buf(&cmds, other, 0, 0, origin, size, other_out, 0,
	        w*4u, (uint64_t)w*h*4u)) goto finish;
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif
	const uint64_t previous = atomic_load_explicit(&dev->passes_gmem, memory_order_relaxed);
	const uint64_t joins_before = atomic_load_explicit(&dev->gmem_ccu_joins, memory_order_relaxed);
	const uint64_t vp_before = atomic_load_explicit(&dev->gmem_viewport_limited_draws, memory_order_relaxed);
	const uint64_t mid_before = atomic_load_explicit(&dev->gmem_mid_draws_skipped, memory_order_relaxed);
	const uint64_t buffers_reused = atomic_load_explicit(&dev->capture_reuses, memory_order_relaxed);
	const uint64_t sys_before = atomic_load_explicit(&dev->passes_sysmem, memory_order_relaxed);
	const uint64_t sys_joins_before = atomic_load_explicit(&dev->gmem_to_sysmem_joins, memory_order_relaxed);
	if (setenv("AZ_GMEM", "1", 1) != 0) goto finish;
	const int rc = submit_and_wait(q, &cmds);
	unsetenv("AZ_GMEM");
	if (chain) printf("[TEST 7] CCU pair completed rc=%d passes=%llu joins=%llu\n", rc,
	    (unsigned long long)(atomic_load_explicit(&dev->passes_gmem, memory_order_relaxed) - previous),
	    (unsigned long long)(atomic_load_explicit(&dev->gmem_ccu_joins, memory_order_relaxed) - joins_before));
	if (rc || atomic_load_explicit(&dev->passes_gmem, memory_order_relaxed) != previous + (chain && !sys_chain ? 2u : 1u)) goto finish;
	if (sys_chain && (atomic_load_explicit(&dev->passes_sysmem, memory_order_relaxed) != sys_before + 1u ||
	    atomic_load_explicit(&dev->gmem_to_sysmem_joins, memory_order_relaxed) != sys_joins_before + 1u)) goto finish;
	if (chain && !sys_chain) {
		if (atomic_load_explicit(&dev->gmem_ccu_joins, memory_order_relaxed) != joins_before + 1u) goto finish;
		uint64_t reused = atomic_load_explicit(&dev->capture_reuses, memory_order_relaxed) - buffers_reused;
		printf("[TEST 7] capture pair reused=%llu\n", (unsigned long long)reused);
		if (reused != 1u) goto finish;
	}
	if (medium && atomic_load_explicit(&dev->gmem_mid_draws_skipped, memory_order_relaxed) == mid_before) goto finish;
	if (viewport && atomic_load_explicit(&dev->gmem_viewport_limited_draws, memory_order_relaxed) != vp_before + 2u*strips)
		goto finish;
#ifdef AZ_HOST_TEST
	st_pm4_audit_t audit;
	const unsigned tiles = wide ? 8u : clear ? 4u : 2u;
	if (!st_audit_captured_pm4(&audit) || audit.rm6_bin_end_cnt != audit.rm6_bin_start_cnt) goto finish;
	if (chain) {
		printf("[TEST 7] CCU pair tile visits=%u ib2 draws=%u inline draws=%u\n",
		    audit.rm6_bin_start_cnt, audit.ib2_draws, audit.inline_draws);
		/* The second pass touches only the center tile and emits its one draw inline. */
		if (audit.rm6_bin_start_cnt != tiles + (sys_chain ? 0u : 1u) ||
		    audit.ib2_draws != 64u || audit.inline_draws != 1u || (sys_chain && !audit.saw_rm6_direct)) goto finish;
	} else if (audit.rm6_bin_start_cnt != tiles) goto finish;
	else if (medium) {
		if (audit.ib2_cnt <= tiles || audit.ib2_cnt > 9u*tiles || audit.ib2_draws != 2u*strips) goto finish;
	} else if (wide) {
		/* Every strip is visible in exactly one tile. Even empty tiles still
		 * execute state writes in their conservatively retained prefixes. */
		if (audit.ib2_cnt <= 17u*tiles || audit.ib2_cnt > 33u*tiles || audit.ib2_draws != 64u) {
			printf("[TEST 7] wide packet count tiles=%u ib=%u draws=%u\n", tiles, audit.ib2_cnt, audit.ib2_draws);
			goto finish;
		}
	} else if (groups) {
		if (!audit.ib2_cnt || audit.ib2_cnt > 17u*tiles || audit.ib2_draws != 160u) goto finish;
	} else if (interior ? (audit.ib2_cnt <= tiles || audit.ib2_cnt > 17u*tiles || audit.ib2_draws != 127u) :
	    (audit.ib2_cnt != 2u || audit.ib2_draws != 3u)) goto finish;
	printf("[TEST 7] PASS(host-%s): tiles=%u ib=%u draws=%u\n", label, tiles, audit.ib2_cnt, audit.ib2_draws);
#else
	az_cpu_read_barrier();
	const uint32_t *px = (const uint32_t *)az_buf_contents(out);
	const uint32_t *other_px = wide ? (const uint32_t *)az_buf_contents(other_out) : NULL;
	const uint32_t words[2] = {groups ? 0xff500000u : 0xffff0000u, groups ? 0xff005000u : 0xff00ff00u};
	uint32_t mismatches[3] = {0}, counts[3] = {0};
	unsigned max_err = 0;
	for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
		const bool painted = chain && x >= center.x && x-center.x < center.width &&
		    y >= center.y && y-center.y < center.height;
		if (wide && other_px[(size_t)y*w + x] != (painted ? 0xff00ff00u : 0xffff00ffu)) {
			printf("[TEST 7] FAIL(HW-%s): second RT differs at (%u,%u) got=%08x\n",
			    label, x, y, other_px[(size_t)y*w + x]);
			goto finish;
		}
		uint32_t area = 2u;
		for (uint32_t i = 0; i < 2u; i++) {
			const az_scissor_desc_t *r = &rects[i];
			if (x >= r->x && x-r->x < r->width && y >= r->y && y-r->y < r->height) area = i;
		}
		const uint32_t background = groups ? 0xff000000u : clear ? 0xff0000ffu : (0xff400080u | (((x + 3u*y) & 0xffu) << 8));
		const uint32_t expected = area < 2 ? words[area] : background;
		const uint32_t got = px[(size_t)y*w + x];
		counts[area]++;
		if (got == expected) continue;
		mismatches[area]++;
		for (unsigned shift = 0; shift < 32; shift += 8) {
			unsigned d = (unsigned)abs((int)((got >> shift) & 255u) - (int)((expected >> shift) & 255u));
			if (d > max_err) max_err = d;
		}
	}
	printf("[TEST 7] %s(HW-%s): %ux%u pixels=%u/%u/%u bad=%u/%u/%u max_err=%u\n",
	    max_err ? "FAIL" : "PASS", label, w, h, counts[0], counts[1], counts[2],
	    mismatches[0], mismatches[1], mismatches[2], max_err);
	if (max_err) goto finish;
#endif
	fail = 0;
finish:
	if (fail) printf("[TEST 7] FAIL(%s): two-corner test incomplete or mismatched %s\n",
	    label, err);
	az_cmd_stream_destroy(&cmds);
	if (vs) az_compiled_shader_free(vs);
	if (other_out) az_buf_release(other_out);
	if (other) az_tex_release(other);
	if (out) az_buf_release(out);
	if (rt) az_tex_release(rt);
	return fail;
}

static int
run_test7_gmem_fb_read(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs_plain = NULL, *fs_fb = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t5_vert, sizeof(k_spv_t5_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t5_frag, sizeof(k_spv_t5_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs_plain, err, sizeof(err)) != 0 ||
	    az_ir3_compile_air(comp, k_air_t7_fbfetch_frag, sizeof(k_air_t7_fbfetch_frag), "t7_fbfetch_blend", NULL, &fs_fb, err, sizeof(err)) != 0) {
		printf("[TEST 7] FAIL: compile VS/FS(fb_read) failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		if (fs_plain) az_compiled_shader_free(fs_plain);
		if (fs_fb) az_compiled_shader_free(fs_fb);
		return 1;
	}
	if (!fs_fb->fb_read || (fs_fb->fbfetch_targets_mask & 1u) == 0u || fs_fb->tex_slots[0].fb_target != 1u) {
		printf("[TEST 7] FAIL: compiled AIR shader missing fb_read metadata (fb=%d mask=0x%x tgt=%u)\n",
		    (int)fs_fb->fb_read, fs_fb->fbfetch_targets_mask, (unsigned)fs_fb->tex_slots[0].fb_target);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_fb);
		return 1;
	}

	st_render_pso_t rpso_plain, rpso_fb;
	memset(&rpso_plain, 0, sizeof(rpso_plain));
	memset(&rpso_fb, 0, sizeof(rpso_fb));
	rpso_plain.vs = vs; rpso_plain.fs = fs_plain;
	rpso_fb.vs = vs;    rpso_fb.fs = fs_fb;
	if (az_ir3_link_vs_fs(vs, fs_plain, &rpso_plain.link, err, sizeof(err)) != 0 ||
	    az_ir3_link_vs_fs(vs, fs_fb, &rpso_fb.link, err, sizeof(err)) != 0) {
		printf("[TEST 7] FAIL: az_ir3_link_vs_fs failed: %s\n", err);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_fb);
		return 1;
	}
	rpso_plain.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso_plain.desc.colors[0].write_mask = 0xfu;
	rpso_plain.desc.rasterization_enabled = 1u;
	rpso_fb.desc = rpso_plain.desc;

	const uint32_t W = 1080u, H = 2400u;
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = W; td.height = H; td.mipmap_levels = 1u;
	az_tex_t *rt_ref = az_tex_create(dev, &td);
	az_tex_t *rt_gmem = az_tex_create(dev, &td);
	az_buf_t *out_ref = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	az_buf_t *out_gmem = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	if (rt_ref == NULL || rt_gmem == NULL || out_ref == NULL || out_gmem == NULL) {
		if (rt_ref) az_tex_release(rt_ref);
		if (rt_gmem) az_tex_release(rt_gmem);
		if (out_ref) az_buf_release(out_ref);
		if (out_gmem) az_buf_release(out_gmem);
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_fb);
		return 1;
	}

	/* Pass A: Sysmem 黄金参考 */
	setenv("AZ_SYSMEM_ONLY", "1", 1);
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif
	az_cmd_stream_t s_ref;
	az_cmd_stream_init(&s_ref, 4096u);
	st_record_t7_pass(&s_ref, rt_ref, out_ref, W, H, &rpso_plain, &rpso_fb);
	int s_rc = submit_and_wait(q, &s_ref);
	unsetenv("AZ_SYSMEM_ONLY");
#ifdef AZ_HOST_TEST
	st_pm4_audit_t a_ref;
	bool ref_audit_ok = (s_rc == 0) && st_audit_captured_pm4(&a_ref);
#endif
	if (s_rc != 0) {
		printf("[TEST 7] FAIL: Sysmem reference submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s_ref);
		az_tex_release(rt_ref); az_tex_release(rt_gmem);
		az_buf_release(out_ref); az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain); az_compiled_shader_free(fs_fb);
		return -1;
	}

	/* Pass B: 片上 GMEM 原生 framebuffer_fetch (TILE6_2 + FLUSH_PER_OVERLAP) */
	const uint64_t gfb_before = atomic_load_explicit(&dev->gmem_fb_read, memory_order_relaxed);
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif
	az_cmd_stream_t s_gmem;
	az_cmd_stream_init(&s_gmem, 4096u);
	st_record_t7_pass(&s_gmem, rt_gmem, out_gmem, W, H, &rpso_plain, &rpso_fb);
	s_rc = submit_and_wait(q, &s_gmem);
	if (s_rc != 0) {
		printf("[TEST 7] FAIL: GMEM fb_read submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s_ref);
		az_cmd_stream_destroy(&s_gmem);
		az_tex_release(rt_ref); az_tex_release(rt_gmem);
		az_buf_release(out_ref); az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain); az_compiled_shader_free(fs_fb);
		return -1;
	}

	const uint64_t gfb_after = atomic_load_explicit(&dev->gmem_fb_read, memory_order_relaxed);
	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!ref_audit_ok || !a_ref.saw_rm6_direct || !a_ref.saw_sysmem_fb_prim_mode ||
	    !st_audit_captured_pm4(&a) || a.rm6_bin_start_cnt <= 1u ||
	    a.rm6_bin_start_cnt != a.rm6_bin_end_cnt || a.rm6_bin_eod_cnt != 0u ||
	    !a.saw_gmem_fb_prim_mode || a.saw_sysmem_fb_prim_mode ||
	    !a.saw_tpl1_win_nonzero || !a.saw_gmem_fb_desc_tile62 ||
	    a.cache_inv_cnt < a.rm6_bin_start_cnt || a.ccu_clean_color_cnt < a.rm6_bin_start_cnt ||
	    gfb_after != gfb_before + 1ULL) {
		printf("[TEST 7] FAIL(dryrun): ref_ok=%d ref_dir=%d ref_pm=%d tiles=%u/%u gmem_pm=%d sys_pm=%d tpl1=%d desc62=%d(pitch=%u base=0x%llx) inv=%u ccu=%u gfb=%llu->%llu\n",
		    ref_audit_ok, a_ref.saw_rm6_direct, a_ref.saw_sysmem_fb_prim_mode,
		    a.rm6_bin_start_cnt, a.rm6_bin_end_cnt, a.saw_gmem_fb_prim_mode, a.saw_sysmem_fb_prim_mode,
		    a.saw_tpl1_win_nonzero, a.saw_gmem_fb_desc_tile62, a.gmem_fb_desc_pitch,
		    (unsigned long long)a.gmem_fb_desc_base, a.cache_inv_cnt, a.ccu_clean_color_cnt,
		    (unsigned long long)gfb_before, (unsigned long long)gfb_after);
		fail = 1;
	} else {
		printf("[TEST 7] PASS(host-dryrun): 1080x2400 GMEM fb_read (%u tiles, TILE6_2 SWAP=WZYX base=0x%llx pitch=%u FLUSH_PER_OVERLAP inv=%u fb_gmem=%llu)\n",
		    a.rm6_bin_start_cnt, (unsigned long long)a.gmem_fb_desc_base, a.gmem_fb_desc_pitch,
		    a.cache_inv_cnt, (unsigned long long)gfb_after);
	}
#else
	if (dryrun) {
		printf("[TEST 7] PASS(dryrun): GMEM fb_read VS+FS_fb(%u/%u dw) compiled & linked\n",
		    vs->bin_dwords, fs_fb->bin_dwords);
	} else {
		const uint8_t *p_ref = (const uint8_t *)az_buf_contents(out_ref);
		const uint8_t *p_gm  = (const uint8_t *)az_buf_contents(out_gmem);
		uint32_t diff_px = 0u;
		int max_err = 0;
		uint32_t first_bad_x = 0u, first_bad_y = 0u;
		for (uint32_t y = 0u; y < H; y++) {
			for (uint32_t x = 0u; x < W; x++) {
				const size_t off = ((size_t)y * W + x) * 4u;
				int px_err = 0;
				for (int c = 0; c < 4; c++) {
					int d = (int)p_gm[off + (size_t)c] - (int)p_ref[off + (size_t)c];
					if (d < 0) d = -d;
					if (d > px_err) px_err = d;
				}
				if (px_err > max_err) max_err = px_err;
				if (px_err != 0) {
					if (diff_px == 0u) { first_bad_x = x; first_bad_y = y; }
					diff_px++;
				}
			}
		}
		/* 同时核验 5 处代表像素的 BGRA 理论解析解，杜绝双路同错 */
		const uint32_t probes[5][5] = {
			/* x,   y,     B,   G,   R */
			{ 100u, 1200u, 128u,   0u,   0u }, /* Clear 深蓝 */
			{ 420u, 1200u,   0u, 204u,   0u }, /* Draw 0 普通绿 */
			{ 640u, 1200u,   0u, 102u, 128u }, /* Draw 1 fb_read 半透红叠绿 */
			{ 900u, 1200u, 128u,  51u,  64u }, /* Draw 2 fb_read 连续半透蓝(齐Tile) */
			{1072u, 1200u, 128u,  51u,  64u }, /* Draw 2 fb_read 连续半透蓝(非16对齐右边缘) */
		};
		uint32_t bad_theory = 0u;
		for (int k = 0; k < 5; k++) {
			const size_t off = ((size_t)probes[k][1] * W + probes[k][0]) * 4u;
			for (int c = 0; c < 3; c++) {
				int d = (int)p_gm[off + (size_t)c] - (int)probes[k][2 + c];
				if (d < 0) d = -d;
				if (d > 2) bad_theory++;
			}
		}
		if (gfb_after != gfb_before + 1ULL || max_err != 0 || diff_px != 0u || bad_theory != 0u) {
			const size_t boff = ((size_t)first_bad_y * W + first_bad_x) * 4u;
			const size_t eoff = ((size_t)1200u * W + 1072u) * 4u;
			printf("[TEST 7] FAIL(HW): gfb=%llu->%llu max_err=%d diff_px=%u bad_theory=%u first@(%u,%u) gm=(%u,%u,%u,%u) ref=(%u,%u,%u,%u) edge1072=(%u,%u,%u)\n",
			    (unsigned long long)gfb_before, (unsigned long long)gfb_after,
			    max_err, diff_px, bad_theory, first_bad_x, first_bad_y,
			    p_gm[boff], p_gm[boff + 1], p_gm[boff + 2], p_gm[boff + 3],
			    p_ref[boff], p_ref[boff + 1], p_ref[boff + 2], p_ref[boff + 3],
			    p_gm[eoff], p_gm[eoff + 1], p_gm[eoff + 2]);
			fail = 1;
		} else {
			const size_t o2 = ((size_t)1200u * W + 640u) * 4u;
			const size_t o3 = ((size_t)1200u * W + 900u) * 4u;
			const size_t o4 = ((size_t)1200u * W + 1072u) * 4u;
			printf("[TEST 7] PASS(HW): 1080x2400 GMEM fb_read vs Sysmem 2,592,000px exact match (max_err=0) L1=(%u,%u,%u) L2=(%u,%u,%u) edge1072=(%u,%u,%u)\n",
			    p_gm[o2], p_gm[o2 + 1], p_gm[o2 + 2],
			    p_gm[o3], p_gm[o3 + 1], p_gm[o3 + 2],
			    p_gm[o4], p_gm[o4 + 1], p_gm[o4 + 2]);
			fflush(stdout);
			fail = st_t7_partial_check(q, rt_ref, rt_gmem, out_ref, out_gmem, W, H, &rpso_plain, &rpso_fb);
		}
	}
#endif
	if (!fail) {
#ifndef AZ_HOST_TEST
		if (!dryrun)
#endif
		{
			fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_SPARSE);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_PREFIX);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_INTERIOR);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_RUNS);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_WIDE);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_CCU_CHAIN);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_MID);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_CCU_SYSMEM);
			if (!fail) fail = st_t7_two_corners(dev, q, comp, &rpso_plain, ST_TILE_VIEWPORT);
		}
	}
	fflush(stdout);

	az_cmd_stream_destroy(&s_ref);
	az_cmd_stream_destroy(&s_gmem);
	az_tex_release(rt_ref);
	az_tex_release(rt_gmem);
	az_buf_release(out_ref);
	az_buf_release(out_gmem);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs_plain);
	az_compiled_shader_free(fs_fb);
	return fail;
}

/* ---- Test 8: A740 1080x2400 双附件 (cmask=0x3, color[1]=Memoryless 0-BO) 稀疏 MRT1 写 0 污染 + 跨附件 fb_read 黄金像素自测 ---- */
static void
st_record_t8_pass(az_cmd_stream_t *s, az_tex_t *rt0, az_tex_t *rt1_ml, az_buf_t *out, uint32_t W, uint32_t H,
    st_render_pso_t *rpso_plain, st_render_pso_t *rpso_mrt1, st_render_pso_t *rpso_dual_fb,
    const az_scissor_desc_t *primary_clip, bool bands, float scratch_alpha, bool scratch_tiles, unsigned extra_fill)
{
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = W; rp.height = H; rp.sample_count = 1u; rp.color_mask = 0x3u;
	rp.colors[0].tex = rt0;
	rp.colors[0].load_action = primary_clip ? AZ_MTL_LOAD_LOAD : AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.0;
	rp.colors[0].clear_val[2] = 0.8;
	rp.colors[0].clear_val[3] = 1.0;
	rp.colors[1].tex = rt1_ml;
	rp.colors[1].load_action = AZ_MTL_LOAD_DONT_CARE;
	rp.colors[1].store_action = AZ_MTL_STORE_DONT_CARE;

	az_cmd_begin_render_pass(s, &rp);
	const az_viewport_desc_t vp = { 0.0, 0.0, (double)W, (double)H, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, W, H };
	az_cmd_set_viewports(s, &vp, 1u);
	az_cmd_set_scissors(s, primary_clip ? primary_clip : &sc, 1u);

	/* Draw 0: 普通 1-out FS 写 MRT 0 为纯绿 (x in [216..1079]) */
	if (rpso_plain != NULL) {
		az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_plain);
		const float vs_p0[4] = { -0.60f, 0.5f, 0.0f, 0.0f };
		const float fs_c0[4] = { 0.0f, 0.8f, 0.0f, 1.0f };
		az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p0, sizeof(vs_p0));
		az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c0, sizeof(fs_c0));
		for (unsigned i = 0; i <= extra_fill; ++i)
			az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
	}
	if (bands && rpso_plain != NULL) {
		for (unsigned i = 0; i < 28u; ++i) {
			const az_scissor_desc_t band = {0u, i * 83u + 3u, W, 53u};
			const float color[4] = { (float)(i & 1u), 0.25f, 0.75f, 1.0f };
			az_cmd_set_scissors(s, &band, 1u);
			az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, color, sizeof(color));
			az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
		}
		az_cmd_set_scissors(s, &sc, 1u);
	}

	/* Draw 1: 稀疏仅写 MRT 1 (color_regid[0]=0xfc, color_regid[1]=0) 写 (0.8,0.2,0.4,1.0)，x in [432..1079]，严禁污染 MRT 0 */
	if (primary_clip) az_cmd_set_scissors(s, &sc, 1u);
	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_mrt1);
	const float vs_p1[4] = { -0.20f, 0.5f, 0.0f, 0.0f };
	const float fs_c1[4] = { 0.8f, 0.2f, 0.4f, scratch_alpha };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p1, sizeof(vs_p1));
	az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, fs_c1, sizeof(fs_c1));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
	if (scratch_tiles && rpso_plain) {
		/* No Metal scissor change here. A scratch producer's temporary
		 * scissor must be gone for this persistent full-screen draw. */
		const float restore_color[4] = {0.6f,0.3f,0.8f,1.0f};
		az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_plain);
		az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, restore_color, sizeof(restore_color));
		az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
	}

	/* Draw 2: 跨双附件 fb_read 同时读 [[color(0)]] + [[color(1)]] 输出 0.5*(c0+c1) 回写 MRT 0 (x in [648..1079]) */
	if (primary_clip) az_cmd_set_scissors(s, primary_clip, 1u);
	az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_dual_fb);
	const az_scissor_desc_t first_reader = {540u,1152u,500u,96u};
	if (scratch_tiles) az_cmd_set_scissors(s, &first_reader, 1u);
	const float vs_p2[4] = { 0.20f, 0.5f, 0.0f, 0.0f };
	az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p2, sizeof(vs_p2));
	az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);

	if (scratch_tiles) {
		const float next_color[4] = {0.2f,0.8f,0.7f,1.0f};
		const az_scissor_desc_t second_reader = {704u,1312u,320u,200u};
		az_cmd_set_scissors(s, &sc, 1u);
		az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_mrt1);
		az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p1, sizeof(vs_p1));
		az_cmd_set_bytes(s, AZ_BIND_STAGE_FRAGMENT, 0u, next_color, sizeof(next_color));
		az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
		az_cmd_set_scissors(s, &second_reader, 1u);
		az_cmd_set_render_pso(s, (az_render_pso_t *)rpso_dual_fb);
		az_cmd_set_bytes(s, AZ_BIND_STAGE_VERTEX, 0u, vs_p2, sizeof(vs_p2));
		az_cmd_draw(s, 3u, 0u, 3u, 1u, 0u);
	}
	az_cmd_end_render_pass(s);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz3[3] = { W, H, 1u };
	if (out) az_cmd_blit_tex_to_buf(s, rt0, 0u, 0u, z0, sz3, out, 0ULL, W * 4u, (uint64_t)W * H * 4ULL);
}

/* QQ compositor sizes, including an unaligned right edge. Both paths must
 * keep the loaded background and consume MRT1 produced in this same pass. */
static int
st_compare_mrt_paths(az_dev_t *dev, az_queue_t *q, uint32_t w, uint32_t h,
    st_render_pso_t *plain, st_render_pso_t *producer, st_render_pso_t *reader, unsigned extra_fill)
{
	const uint32_t stride = (w * 4u + 63u) & ~63u;
	const size_t bytes = (size_t)stride * h;
	const az_scissor_desc_t clip = {3u, 3u, w - 7u, h - 8u};
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=w, .height=h, .depth=1u, .mipmap_levels=1u, .array_length=1u, .sample_count=1u};
	az_tex_t *color = az_tex_create(dev, &td);
	td.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
	az_tex_t *scratch = az_tex_create(dev, &td);
	az_buf_t *out[2] = {az_buf_create(dev, bytes, 0u, NULL), az_buf_create(dev, bytes, 0u, NULL)};
	const bool screen = w == AZ_SCREEN_LOGICAL_W && h == AZ_SCREEN_LOGICAL_H;
	uint32_t proxy_bo = 0u;
	int failed = !color || !scratch || !out[0] || !out[1];
	for (unsigned path = 0; !failed && path < 3u; ++path) {
		/* Render again in GMEM after the sysmem pass allocated the scratch BO. */
		const bool sys = path == 1u;
		az_buf_t *result = out[path ? 1u : 0u];
#ifndef AZ_HOST_TEST
		if (!color->cpu_ptr || !az_buf_contents(result)) { failed = 1; break; }
		const az_tex_mip_layout_t *mip = &color->layout.mips[0];
		for (uint32_t y = 0; y < h; ++y) {
			uint32_t *row = (uint32_t *)((uint8_t *)color->cpu_ptr + mip->offset + (size_t)y * mip->row_bytes);
			for (uint32_t x = 0; x < w; ++x) row[x] = 0xff610029u | (((x+3u*y)&255u)<<8);
		}
		memset(az_buf_contents(result), (int)(0x38u + path), bytes);
		az_cpu_write_barrier();
#else
		st_mock_reset_capture();
#endif
		const char *override = sys ? "AZ_SYSMEM_ONLY" : "AZ_GMEM";
		const uint64_t old_g = atomic_load(&dev->passes_gmem), old_s = atomic_load(&dev->passes_sysmem);
		const uint32_t old_regular = q->screen_vsc_regular;
		setenv(override, "1", 1);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 4096u);
		st_record_t8_pass(&cs, color, scratch, NULL, w, h, plain, producer, reader, &clip, false, 1.0f, false, extra_fill);
		const uint32_t origin[3] = {0,0,0}, extent[3] = {w,h,1u};
		int rc = az_cmd_blit_tex_to_buf(&cs, color, 0, 0, origin, extent, result, 0, stride, bytes);
		if (!rc) rc = submit_and_wait(q, &cs);
		az_cmd_stream_destroy(&cs);
		unsetenv(override);
		failed = rc || atomic_load(&dev->passes_gmem) - old_g != (uint64_t)!sys ||
		    atomic_load(&dev->passes_sysmem) - old_s != (uint64_t)sys ||
		    !!scratch->bo_handle != (!screen && path > 0u);
		if (screen && extra_fill == 56u && q->screen_vsc_regular - old_regular != (unsigned)!sys)
			failed = 1;
		if (!failed && screen && path) {
			az_tex_t *proxy = q->screen_sys_scratch;
			failed = !proxy || !proxy->bo_handle || proxy->is_memoryless || proxy == scratch ||
			    proxy->bo_handle == color->bo_handle || (proxy_bo && proxy->bo_handle != proxy_bo);
			if (!failed) proxy_bo = proxy->bo_handle;
		}
#ifndef AZ_HOST_TEST
		if (failed || !path) continue;
		az_cpu_read_barrier();
		const uint8_t *reference = az_buf_contents(out[0]), *actual = az_buf_contents(result);
		for (uint32_t y = 0; y < h && !failed; ++y) {
			const uint32_t *row = (const uint32_t *)(actual + (size_t)y * stride);
			if (memcmp(row, reference + (size_t)y * stride, (size_t)w*4u)) failed = 1;
			for (uint32_t x = 0; x < w; ++x) {
				if (x >= clip.x && x < clip.x + clip.width && y >= clip.y && y < clip.y + clip.height) continue;
				if (row[x] != (0xff610029u | (((x+3u*y)&255u)<<8))) failed = 1;
			}
		}
		const uint8_t *middle = actual + (size_t)(h/2u)*stride;
		const uint8_t *green = middle + 4u*(w*48u/100u);
		const uint8_t *mixed = middle + 4u*(w*72u/100u);
		if (green[0] || green[1] != 204u || green[2] || green[3] != 255u ||
		    mixed[0] != 51u || (mixed[1] != 127u && mixed[1] != 128u) ||
		    mixed[2] != 102u || mixed[3] != 255u) failed = 1;
#endif
	}
	if (out[0]) az_buf_release(out[0]);
	if (out[1]) az_buf_release(out[1]);
	if (color) az_tex_release(color);
	if (scratch) az_tex_release(scratch);
	return failed;
}

static int
st_t8_store_bounds(az_dev_t *dev, az_queue_t *q, az_tex_t *colors[2], az_tex_t *scratch[2],
    az_buf_t *out[2], st_render_pso_t *plain, st_render_pso_t *mrt1, st_render_pso_t *fetch)
{
	const uint32_t w = 1080u, h = 2400u;
	const az_scissor_desc_t rect = {701u, 641u, w-701u, 599u};
	const uint64_t tiles = atomic_load_explicit(&dev->gmem_store0_skipped_tiles, memory_order_relaxed);
	const uint64_t trimmed = atomic_load_explicit(&dev->gmem_store0_trimmed_px, memory_order_relaxed);
	for (unsigned path = 0u; path < 2u; ++path) {
#ifndef AZ_HOST_TEST
		const az_tex_mip_layout_t *mip = &colors[path]->layout.mips[0];
		if (!colors[path]->cpu_ptr || !az_buf_contents(out[path])) return 1;
		for (uint32_t y = 0u; y < h; ++y) {
			uint32_t *row = (uint32_t *)((uint8_t *)colors[path]->cpu_ptr + mip->offset + (size_t)y*mip->row_bytes);
			for (uint32_t x = 0u; x < w; ++x) row[x] = 0xff610029u | (((x+3u*y)&255u)<<8);
		}
		memset(az_buf_contents(out[path]), path ? 0x59 : 0xb2, (size_t)w*h*4u);
		az_cpu_write_barrier();
#else
		st_mock_reset_capture();
#endif
		if (!path) setenv("AZ_SYSMEM_ONLY", "1", 1);
		az_cmd_stream_t cmds;
		az_cmd_stream_init(&cmds, 4096u);
		st_record_t8_pass(&cmds, colors[path], scratch[path], out[path], w, h, plain, mrt1, fetch, &rect, false, 1.0f, false, 0u);
		const int rc = submit_and_wait(q, &cmds);
		az_cmd_stream_destroy(&cmds);
		if (!path) unsetenv("AZ_SYSMEM_ONLY");
		if (rc != 0) return 1;
	}
	const uint64_t skipped = atomic_load_explicit(&dev->gmem_store0_skipped_tiles, memory_order_relaxed) - tiles;
	const uint64_t pixels = atomic_load_explicit(&dev->gmem_store0_trimmed_px, memory_order_relaxed) - trimmed;
	if (!skipped || skipped >= 8u || !pixels || scratch[1]->bo_handle) return 1;
#ifdef AZ_HOST_TEST
	st_pm4_audit_t captured;
	if (!st_audit_captured_pm4(&captured) || captured.rm6_bin_start_cnt + skipped != 8u ||
	    captured.rm6_bin_start_cnt != captured.rm6_bin_end_cnt) return 1;
	printf("[TEST 8] PASS(host-store-bounds): tiles=%u skipped=%llu trimmed_px=%llu\n",
	    captured.rm6_bin_start_cnt, (unsigned long long)skipped, (unsigned long long)pixels);
#else
	az_cpu_read_barrier();
	const uint32_t *ref = az_buf_contents(out[0]), *actual = az_buf_contents(out[1]);
	unsigned max_err = 0u, outside_bad = 0u, changed = 0u;
	for (uint32_t y = 0u; y < h; ++y) {
		for (uint32_t x = 0u; x < w; ++x) {
			const size_t i = (size_t)y*w+x;
			const uint32_t seed = 0xff610029u | (((x+3u*y)&255u)<<8);
			if (x >= rect.x && y >= rect.y && y < rect.y+rect.height)
				changed += actual[i] != seed;
			else
				outside_bad += actual[i] != seed;
			for (uint32_t c = 0u; c < 32u; c += 8u) {
				const int a = (int)((actual[i] >> c) & 255u), b = (int)((ref[i] >> c) & 255u);
				const unsigned err = (unsigned)abs(a-b);
				if (err > max_err) max_err = err;
			}
		}
	}
	if (max_err || outside_bad || !changed) {
		printf("[TEST 8] FAIL(HW-store-bounds): max_err=%u outside_bad=%u changed=%u\n", max_err, outside_bad, changed);
		return 1;
	}
	printf("[TEST 8] PASS(HW-store-bounds): skipped=%llu trimmed_px=%llu changed=%u outside_bad=0 max_err=0\n",
	    (unsigned long long)skipped, (unsigned long long)pixels, changed);
#endif
	return 0;
}

enum st_plane_start { ST_PLANE_PRODUCER, ST_PLANE_CLEAR, ST_PLANE_LOAD };

#ifndef AZ_HOST_TEST
static uint32_t
st_plane_seed(uint32_t x, uint32_t y)
{
	/* Distinct colors across tile boundaries expose stale tile data. */
	return 0xff000000u | ((x + 3u*y) & 255u) |
	    (((x/7u + y/13u) & 255u) << 8) | (((x/11u + y/3u) & 255u) << 16);
}
#endif

static int
st_check_plane_order(az_dev_t *dev, az_queue_t *q,
    az_tex_t *colors[2], az_tex_t *scratch[2], az_buf_t *outputs[2],
    st_render_pso_t *plain, st_render_pso_t *cross, st_render_pso_t *dual,
    uint32_t w, uint32_t h, enum st_plane_start start)
{
	static const char *const names[] = {"independent-plane", "initial-clear", "initial-load"};
	const az_scissor_desc_t full = {0, 0, w, h};
	int failed = 0;
	const uint64_t before = atomic_load(&dev->gmem_independent_reads);
	const uint64_t initial_before = atomic_load(&dev->gmem_initial_reads);
	for (unsigned path = 0; path < 2 && !failed; ++path) {
#ifdef AZ_HOST_TEST
		st_mock_reset_capture();
#else
		if (!colors[path]->cpu_ptr || !az_buf_contents(outputs[path])) return 1;
		if (start == ST_PLANE_LOAD) {
			const az_tex_mip_layout_t *mip = &colors[path]->layout.mips[0];
			for (uint32_t y = 0; y < h; ++y) {
				uint8_t *line = (uint8_t *)colors[path]->cpu_ptr + mip->offset + (size_t)y*mip->row_bytes;
				for (uint32_t x = 0; x < w; ++x) ((uint32_t *)line)[x] = st_plane_seed(x, y);
			}
		}
		memset(az_buf_contents(outputs[path]), path ? 0xf1 : 0x31, (size_t)w*h*4);
		az_cpu_write_barrier();
#endif
		az_cmd_stream_t stream;
		az_cmd_stream_init(&stream, 4096u);
		if (!path) setenv("AZ_SYSMEM_ONLY", "1", 1);
		st_record_t8_pass(&stream, colors[path], scratch[path], outputs[path], w, h,
		    start == ST_PLANE_PRODUCER ? plain : NULL, cross, dual,
		    start == ST_PLANE_LOAD ? &full : NULL, false, 0.5f, false, 0u);
		failed = submit_and_wait(q, &stream) != 0;
		if (!path) unsetenv("AZ_SYSMEM_ONLY");
		az_cmd_stream_destroy(&stream);
	}
	const uint64_t independent = atomic_load(&dev->gmem_independent_reads)-before;
	const uint64_t initial = atomic_load(&dev->gmem_initial_reads)-initial_before;
	if (independent != 1u || initial != (uint64_t)(start != ST_PLANE_PRODUCER) ||
	    scratch[1]->bo_handle) failed = 1;
#ifdef AZ_HOST_TEST
	st_pm4_audit_t capture;
	if (!st_audit_captured_pm4(&capture) || capture.rm6_bin_start_cnt != 8u ||
	    capture.rm6_bin_end_cnt != 8u || !capture.saw_gmem_fb_prim_mode) failed = 1;
	printf("[TEST 8] %s(host-%s): independent=%llu initial_read=%llu\n", failed ? "FAIL" : "PASS",
	    names[start], (unsigned long long)independent, (unsigned long long)initial);
#else
	az_cpu_read_barrier();
	const uint8_t *ref = az_buf_contents(outputs[0]), *got = az_buf_contents(outputs[1]);
	unsigned max_err = 0;
	for (size_t i = 0; i < (size_t)w*h*4; ++i) {
		unsigned error_byte = (unsigned)abs((int)ref[i]-(int)got[i]);
		if (error_byte > max_err) max_err = error_byte;
	}
	/* The first fetch averages the original pixel with the uniform color.
	 * The dependent dual fetch then averages the original with that result. */
	const uint32_t probe_x[] = {100u, 520u, 760u, 1072u};
	const unsigned uniform_bgr[] = {102u, 51u, 204u};
	for (unsigned j = 0; j < 4u; ++j) {
		const uint32_t x = probe_x[j], y = h/2u;
		uint32_t base = start == ST_PLANE_LOAD ? st_plane_seed(x, y) : 0xff0000ccu;
		if (start == ST_PLANE_PRODUCER && j != 0u) base = 0xff00cc00u;
		for (unsigned channel = 0; channel < 3u; ++channel) {
			unsigned expected = (base >> (8u*channel)) & 255u;
			if (j >= 2u) expected = (3u*expected + uniform_bgr[channel] + 2u)/4u;
			if (abs((int)got[((size_t)y*w+x)*4+channel] - (int)expected) > 2) failed = 1;
		}
	}
	if (max_err) failed = 1;
	printf("[TEST 8] %s(HW-%s): pixels=%u independent=%llu initial_read=%llu max_err=%u\n",
	    failed ? "FAIL" : "PASS", names[start], w*h, (unsigned long long)independent,
	    (unsigned long long)initial, max_err);
#endif
	return failed;
}

static int
st_check_scratch_tiles(az_dev_t *dev, az_queue_t *q, az_tex_t *colors[2], az_tex_t *scratch[2],
    az_buf_t *outputs[2], st_render_pso_t *plain, st_render_pso_t *only_second, st_render_pso_t *dual,
    uint32_t w, uint32_t h)
{
	const uint64_t before = atomic_load(&dev->gmem_dead_scratch_draws);
	const uint64_t before_clip = atomic_load(&dev->gmem_scratch_scissors);
	for (unsigned path = 0u; path < 2u; ++path) {
#ifdef AZ_HOST_TEST
		st_mock_reset_capture();
#else
		memset(az_buf_contents(outputs[path]), path ? 0x8e : 0xf3, (size_t)w*h*4u);
		az_cpu_write_barrier();
#endif
		if (!path) setenv("AZ_SYSMEM_ONLY", "1", 1);
		az_cmd_stream_t cmd;
		az_cmd_stream_init(&cmd, 4096u);
		st_record_t8_pass(&cmd, colors[path], scratch[path], outputs[path], w, h,
		    plain, only_second, dual, NULL, false, 1.0f, true, 0u);
		const int rc = submit_and_wait(q, &cmd);
		az_cmd_stream_destroy(&cmd);
		if (!path) unsetenv("AZ_SYSMEM_ONLY");
		if (rc) return 1;
	}
	const uint64_t skipped = atomic_load(&dev->gmem_dead_scratch_draws) - before;
	const uint64_t clipped = atomic_load(&dev->gmem_scratch_scissors) - before_clip;
	if (clipped != 2u) return 1;
	if (!skipped || skipped >= 16u || scratch[1]->bo_handle) return 1;
#ifdef AZ_HOST_TEST
	st_pm4_audit_t audit;
	if (!st_audit_captured_pm4(&audit) || audit.rm6_bin_start_cnt != 8u || audit.rm6_bin_end_cnt != 8u)
		return 1;
	printf("[TEST 8] PASS(host-scratch-tiles): tiles=8 skipped=%llu\n", (unsigned long long)skipped);
	printf("[TEST 8] PASS(host-scratch-clip): producers=%llu\n", (unsigned long long)clipped);
#else
	az_cpu_read_barrier();
	const uint32_t *ref = az_buf_contents(outputs[0]), *got = az_buf_contents(outputs[1]);
	const uint32_t first = got[(size_t)1190*w+850], second = got[(size_t)1400*w+850];
	const uint32_t gap = got[(size_t)1278*w+850];
	if (first == second || first == gap || gap == second || memcmp(ref,got,(size_t)w*h*4u)) return 1;
	printf("[TEST 8] PASS(HW-scratch-tiles): pixels=%u skipped=%llu max_err=0\n",
	    w*h, (unsigned long long)skipped);
	printf("[TEST 8] PASS(HW-scratch-clip): pixels=%u producers=%llu max_err=0\n",
	    w*h, (unsigned long long)clipped);
#endif
	return 0;
}

static int
st_check_independent_plane(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp,
    az_tex_t *colors[2], az_tex_t *scratch[2], az_buf_t *outputs[2],
    st_render_pso_t *plain, st_render_pso_t *dual, uint32_t w, uint32_t h)
{
	char error[256] = {0};
	az_compiled_shader_t *fs = NULL;
	if (az_ir3_compile_air(comp, k_air_cross_plane, sizeof(k_air_cross_plane), "t8_cross_plane",
	    NULL, &fs, error, sizeof(error)) != 0) return 1;
	st_render_pso_t cross = {.vs = plain->vs, .fs = fs, .desc = plain->desc};
	int failed = fs->fbfetch_targets_mask != 1u || fs->num_color_outputs != 2u ||
	    fs->color_regid[0] != AZ_A7XX_REGID_NONE || fs->color_regid[1] >= AZ_A7XX_REGID_NONE ||
	    az_ir3_link_vs_fs(cross.vs, fs, &cross.link, error, sizeof(error)) != 0;
	for (enum st_plane_start start = ST_PLANE_PRODUCER; start <= ST_PLANE_LOAD && !failed; ++start)
		failed = st_check_plane_order(dev, q, colors, scratch, outputs, plain, &cross, dual, w, h, start);
	az_compiled_shader_free(fs);
	return failed;
}

static int
run_test8_dual_mrt_memoryless_fb_read(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp, bool dryrun)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs_plain = NULL, *fs_mrt1 = NULL, *fs_dual_fb = NULL;
	if (az_ir3_compile_spirv(comp, k_spv_t5_vert, sizeof(k_spv_t5_vert) / 4u, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) != 0 ||
	    az_ir3_compile_spirv(comp, k_spv_t5_frag, sizeof(k_spv_t5_frag) / 4u, AZ_STAGE_FRAGMENT, "main", NULL, &fs_plain, err, sizeof(err)) != 0 ||
	    az_ir3_compile_air(comp, k_air_t8_mrt1_only_frag, sizeof(k_air_t8_mrt1_only_frag), "t8_mrt1_only", NULL, &fs_mrt1, err, sizeof(err)) != 0 ||
	    az_ir3_compile_air(comp, k_air_t8_dual_fbfetch_frag, sizeof(k_air_t8_dual_fbfetch_frag), "t8_dual_fbfetch", NULL, &fs_dual_fb, err, sizeof(err)) != 0) {
		printf("[TEST 8] FAIL: compile VS/FS(mrt1/dual_fb) failed: %s\n", err);
		if (vs) az_compiled_shader_free(vs);
		if (fs_plain) az_compiled_shader_free(fs_plain);
		if (fs_mrt1) az_compiled_shader_free(fs_mrt1);
		if (fs_dual_fb) az_compiled_shader_free(fs_dual_fb);
		return 1;
	}
	if (fs_mrt1->num_color_outputs < 2u || fs_mrt1->color_regid[0] != AZ_A7XX_REGID_NONE ||
	    fs_mrt1->color_regid[1] >= AZ_A7XX_REGID_NONE ||
	    !fs_dual_fb->fb_read || (fs_dual_fb->fbfetch_targets_mask & 0x3u) != 0x3u) {
		printf("[TEST 8] FAIL: shader metadata mismatch (mrt1_n=%u r0=0x%x r1=0x%x dual_fb=%d mask=0x%x)\n",
		    fs_mrt1->num_color_outputs, fs_mrt1->color_regid[0], fs_mrt1->color_regid[1],
		    (int)fs_dual_fb->fb_read, fs_dual_fb->fbfetch_targets_mask);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return 1;
	}

	st_render_pso_t rpso_plain, rpso_mrt1, rpso_dual_fb;
	memset(&rpso_plain, 0, sizeof(rpso_plain));
	memset(&rpso_mrt1, 0, sizeof(rpso_mrt1));
	memset(&rpso_dual_fb, 0, sizeof(rpso_dual_fb));
	rpso_plain.vs = vs;   rpso_plain.fs = fs_plain;
	rpso_mrt1.vs = vs;    rpso_mrt1.fs = fs_mrt1;
	rpso_dual_fb.vs = vs; rpso_dual_fb.fs = fs_dual_fb;
	if (az_ir3_link_vs_fs(vs, fs_plain, &rpso_plain.link, err, sizeof(err)) != 0 ||
	    az_ir3_link_vs_fs(vs, fs_mrt1, &rpso_mrt1.link, err, sizeof(err)) != 0 ||
	    az_ir3_link_vs_fs(vs, fs_dual_fb, &rpso_dual_fb.link, err, sizeof(err)) != 0) {
		printf("[TEST 8] FAIL: az_ir3_link_vs_fs failed: %s\n", err);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return 1;
	}
	rpso_plain.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso_plain.desc.colors[0].write_mask = 0xfu;
	rpso_plain.desc.colors[1].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso_plain.desc.colors[1].write_mask = 0xfu;
	rpso_plain.desc.rasterization_enabled = 1u;
	rpso_mrt1.desc = rpso_plain.desc;
	rpso_dual_fb.desc = rpso_plain.desc;

	const uint32_t W = 1080u, H = 2400u;
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = W; td.height = H; td.mipmap_levels = 1u;
	az_tex_desc_t td_ml = td;
	td_ml.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;

	az_tex_t *rt_ref = az_tex_create(dev, &td);
	az_tex_t *rt_ml_ref = az_tex_create(dev, &td_ml);
	az_tex_t *rt_gmem = az_tex_create(dev, &td);
	az_tex_t *rt_ml_gmem = az_tex_create(dev, &td_ml);
	az_buf_t *out_ref = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	az_buf_t *out_gmem = az_buf_create(dev, (uint64_t)W * H * 4ULL, 0u, NULL);
	if (rt_ref == NULL || rt_ml_ref == NULL || rt_gmem == NULL || rt_ml_gmem == NULL ||
	    out_ref == NULL || out_gmem == NULL) {
		if (rt_ref) az_tex_release(rt_ref);
		if (rt_ml_ref) az_tex_release(rt_ml_ref);
		if (rt_gmem) az_tex_release(rt_gmem);
		if (rt_ml_gmem) az_tex_release(rt_ml_gmem);
		if (out_ref) az_buf_release(out_ref);
		if (out_gmem) az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return 1;
	}
	if (!rt_ml_gmem->is_memoryless || rt_ml_gmem->bo_handle != 0u || rt_ml_gmem->iova != 0ULL) {
		printf("[TEST 8] FAIL: Memoryless tex unexpectedly allocated BO (ml=%d bo=%u iova=0x%llx)\n",
		    (int)rt_ml_gmem->is_memoryless, rt_ml_gmem->bo_handle, (unsigned long long)rt_ml_gmem->iova);
		az_tex_release(rt_ref); az_tex_release(rt_ml_ref);
		az_tex_release(rt_gmem); az_tex_release(rt_ml_gmem);
		az_buf_release(out_ref); az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return 1;
	}

	/* Pass A: Sysmem 黄金参考（Memoryless 自动懒分配 BO） */
	setenv("AZ_SYSMEM_ONLY", "1", 1);
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif
	az_cmd_stream_t s_ref;
	az_cmd_stream_init(&s_ref, 4096u);
	st_record_t8_pass(&s_ref, rt_ref, rt_ml_ref, out_ref, W, H, &rpso_plain, &rpso_mrt1, &rpso_dual_fb, NULL, false, 1.0f, false, 0u);
	int s_rc = submit_and_wait(q, &s_ref);
	unsetenv("AZ_SYSMEM_ONLY");
#ifdef AZ_HOST_TEST
	st_pm4_audit_t a_ref;
	bool ref_audit_ok = (s_rc == 0) && st_audit_captured_pm4(&a_ref);
#endif
	if (s_rc != 0 || rt_ml_ref->bo_handle == 0u) {
		printf("[TEST 8] FAIL: Sysmem ref error (rc=%d ml_ref_bo=%u)\n", s_rc, rt_ml_ref->bo_handle);
		fflush(stdout);
		az_cmd_stream_destroy(&s_ref);
		az_tex_release(rt_ref); az_tex_release(rt_ml_ref);
		az_tex_release(rt_gmem); az_tex_release(rt_ml_gmem);
		az_buf_release(out_ref); az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return -1;
	}

	/* Pass B: 片上 3 MiB GMEM 双附件 + IB2 + Memoryless 0-BO + 跨附件 fb_read */
	const uint64_t gfb_before = atomic_load_explicit(&dev->gmem_fb_read, memory_order_relaxed);
#ifdef AZ_HOST_TEST
	st_mock_reset_capture();
#endif
	az_cmd_stream_t s_gmem;
	az_cmd_stream_init(&s_gmem, 4096u);
	st_record_t8_pass(&s_gmem, rt_gmem, rt_ml_gmem, out_gmem, W, H, &rpso_plain, &rpso_mrt1, &rpso_dual_fb, NULL, false, 1.0f, false, 0u);
	s_rc = submit_and_wait(q, &s_gmem);
	if (s_rc != 0) {
		printf("[TEST 8] FAIL: GMEM dual-MRT submit/wait error\n");
		fflush(stdout);
		az_cmd_stream_destroy(&s_ref); az_cmd_stream_destroy(&s_gmem);
		az_tex_release(rt_ref); az_tex_release(rt_ml_ref);
		az_tex_release(rt_gmem); az_tex_release(rt_ml_gmem);
		az_buf_release(out_ref); az_buf_release(out_gmem);
		az_compiled_shader_free(vs); az_compiled_shader_free(fs_plain);
		az_compiled_shader_free(fs_mrt1); az_compiled_shader_free(fs_dual_fb);
		return -1;
	}

	const uint64_t gfb_after = atomic_load_explicit(&dev->gmem_fb_read, memory_order_relaxed);
	const bool ml_zero_bo = (rt_ml_gmem->bo_handle == 0u && rt_ml_gmem->iova == 0ULL);
	int fail = 0;
#ifdef AZ_HOST_TEST
	(void)dryrun;
	st_pm4_audit_t a;
	if (!ref_audit_ok || !a_ref.saw_rm6_direct || !a_ref.saw_sysmem_fb_prim_mode ||
	    !st_audit_captured_pm4(&a) || a.rm6_bin_start_cnt != 8u || a.ib2_cnt != 8u ||
	    a.rm6_bin_start_cnt != a.rm6_bin_end_cnt || a.rm6_bin_eod_cnt != 0u ||
	    !ml_zero_bo || !a.saw_sparse_mrt1_only || !a.saw_clear_mrt1_0xfc ||
	    !a.saw_gmem_fb_prim_mode || a.saw_sysmem_fb_prim_mode ||
	    !a.saw_gmem_fb_desc_tile62 || !a.saw_gmem_fb_desc1_tile62 ||
	    a.cache_inv_cnt < 8u || a.ccu_clean_color_cnt < 8u ||
	    gfb_after != gfb_before + 1ULL) {
		printf("[TEST 8] FAIL(dryrun): ref_ok=%d tiles=%u/%u ib2=%u ml0=%d sp_m1=%d clr_m1=%d d0=%d(0x%llx) d1=%d(0x%llx) inv=%u ccu=%u gfb=%llu->%llu\n",
		    ref_audit_ok, a.rm6_bin_start_cnt, a.rm6_bin_end_cnt, a.ib2_cnt, ml_zero_bo,
		    a.saw_sparse_mrt1_only, a.saw_clear_mrt1_0xfc,
		    a.saw_gmem_fb_desc_tile62, (unsigned long long)a.gmem_fb_desc_base,
		    a.saw_gmem_fb_desc1_tile62, (unsigned long long)a.gmem_fb_desc1_base,
		    a.cache_inv_cnt, a.ccu_clean_color_cnt,
		    (unsigned long long)gfb_before, (unsigned long long)gfb_after);
		fail = 1;
	} else {
		printf("[TEST 8] PASS(host-dryrun): 1080x2400 dual-MRT Memoryless(0-BO) GMEM (%u tiles, ib2=%u, mrt1_base=0x%llx pitch=%u, sparse_mrt1=1, fb_gmem=%llu)\n",
		    a.rm6_bin_start_cnt, a.ib2_cnt, (unsigned long long)a.gmem_fb_desc1_base,
		    a.gmem_fb_desc1_pitch, (unsigned long long)gfb_after);
	}
#else
	if (dryrun) {
		printf("[TEST 8] PASS(dryrun): dual-MRT Memoryless VS+FS(%u/%u/%u dw) compiled & linked\n",
		    vs->bin_dwords, fs_mrt1->bin_dwords, fs_dual_fb->bin_dwords);
	} else {
		const uint8_t *p_ref = (const uint8_t *)az_buf_contents(out_ref);
		const uint8_t *p_gm  = (const uint8_t *)az_buf_contents(out_gmem);
		uint32_t diff_px = 0u;
		int max_err = 0;
		uint32_t first_bad_x = 0u, first_bad_y = 0u;
		for (uint32_t y = 0u; y < H; y++) {
			for (uint32_t x = 0u; x < W; x++) {
				const size_t off = ((size_t)y * W + x) * 4u;
				int px_err = 0;
				for (int c = 0; c < 4; c++) {
					int d = (int)p_gm[off + (size_t)c] - (int)p_ref[off + (size_t)c];
					if (d < 0) d = -d;
					if (d > px_err) px_err = d;
				}
				if (px_err > max_err) max_err = px_err;
				if (px_err != 0) {
					if (diff_px == 0u) { first_bad_x = x; first_bad_y = y; }
					diff_px++;
				}
			}
		}
		/* 5 处解析探针 (BGRA): 外框蓝 / Draw0 绿 / Draw1 仅写 MRT1 0污染 MRT0 / Draw2 跨双附件混合(齐Tile & 非16对齐边) */
		const uint32_t probes[5][5] = {
			{  100u, 1200u, 204u,   0u,   0u }, /* Clear 深蓝 */
			{  320u, 1200u,   0u, 204u,   0u }, /* Draw 0 纯绿 */
			{  520u, 1200u,   0u, 204u,   0u }, /* Draw 1 仅写 MRT1 -> MRT0 必须 0 污染仍纯绿 */
			{  760u, 1200u,  51u, 128u, 102u }, /* Draw 2 跨双附件 fb_read(c0,c1) = 0.5*(c0+c1) */
			{ 1072u, 1200u,  51u, 128u, 102u }, /* Draw 2 跨 Tile + 非16对齐右边缘 */
		};
		uint32_t bad_theory = 0u;
		for (int k = 0; k < 5; k++) {
			const size_t off = ((size_t)probes[k][1] * W + probes[k][0]) * 4u;
			for (int c = 0; c < 3; c++) {
				int d = (int)p_gm[off + (size_t)c] - (int)probes[k][2 + c];
				if (d < 0) d = -d;
				if (d > 2) bad_theory++;
			}
		}
		if (!ml_zero_bo || gfb_after != gfb_before + 1ULL || max_err != 0 || diff_px != 0u || bad_theory != 0u) {
			const size_t boff = ((size_t)first_bad_y * W + first_bad_x) * 4u;
			const size_t moff = ((size_t)1200u * W + 520u) * 4u;
			const size_t eoff = ((size_t)1200u * W + 1072u) * 4u;
			printf("[TEST 8] FAIL(HW): ml0=%d gfb=%llu->%llu max_err=%d diff_px=%u bad_theory=%u first@(%u,%u) gm=(%u,%u,%u,%u) ref=(%u,%u,%u,%u) m1band=(%u,%u,%u) edge1072=(%u,%u,%u)\n",
			    ml_zero_bo, (unsigned long long)gfb_before, (unsigned long long)gfb_after,
			    max_err, diff_px, bad_theory, first_bad_x, first_bad_y,
			    p_gm[boff], p_gm[boff + 1], p_gm[boff + 2], p_gm[boff + 3],
			    p_ref[boff], p_ref[boff + 1], p_ref[boff + 2], p_ref[boff + 3],
			    p_gm[moff], p_gm[moff + 1], p_gm[moff + 2],
			    p_gm[eoff], p_gm[eoff + 1], p_gm[eoff + 2]);
			fail = 1;
		} else {
			const size_t om = ((size_t)1200u * W + 520u) * 4u;
			const size_t ob = ((size_t)1200u * W + 760u) * 4u;
			const size_t oe = ((size_t)1200u * W + 1072u) * 4u;
			printf("[TEST 8] PASS(HW): 1080x2400 dual-MRT Memoryless(0-BO) GMEM vs Sysmem 2,592,000px exact match (max_err=0) M1Band=(%u,%u,%u) Blend=(%u,%u,%u) edge1072=(%u,%u,%u)\n",
			    p_gm[om], p_gm[om + 1], p_gm[om + 2],
			    p_gm[ob], p_gm[ob + 1], p_gm[ob + 2],
			    p_gm[oe], p_gm[oe + 1], p_gm[oe + 2]);
		}
	}
#endif
	fflush(stdout);

	if (!fail) {
#ifndef AZ_HOST_TEST
		if (!dryrun)
#endif
		{
			az_tex_t *colors[] = {rt_ref, rt_gmem}, *scratch[] = {rt_ml_ref, rt_ml_gmem};
			az_buf_t *buffers[] = {out_ref, out_gmem};
			fail = st_t8_store_bounds(dev, q, colors, scratch, buffers, &rpso_plain, &rpso_mrt1, &rpso_dual_fb);
			if (fail) puts("[TEST 8] FAIL(store-bounds)");
			if (!fail) {
				const uint64_t prior = atomic_load(&dev->gmem_row_layouts);
				const uint64_t pairs = atomic_load(&dev->gmem_row_pair_savings);
#ifdef AZ_HOST_TEST
				/* The target uses the padded store path for 1080-pixel rows. */
				void az_gmem_pad_store_test_set(int);
				az_gmem_pad_store_test_set(1);
#endif
				for (unsigned path = 0; path < 2u && !fail; ++path) {
#ifdef AZ_HOST_TEST
					st_mock_reset_capture();
#else
					memset(az_buf_contents(buffers[path]), path ? 0x39 : 0xd6, (size_t)W * H * 4u);
					az_cpu_write_barrier();
#endif
					if (!path) setenv("AZ_SYSMEM_ONLY", "1", 1);
					az_cmd_stream_t bands;
					az_cmd_stream_init(&bands, 4096u);
					st_record_t8_pass(&bands, colors[path], scratch[path], buffers[path], W, H,
					    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, NULL, true, 1.0f, false, 0u);
					fail = submit_and_wait(q, &bands) != 0;
					az_cmd_stream_destroy(&bands);
					if (!path) unsetenv("AZ_SYSMEM_ONLY");
				}
				const unsigned long long saved = (unsigned long long)(atomic_load(&dev->gmem_row_pair_savings) - pairs);
				if (atomic_load(&dev->gmem_row_layouts) != prior + 1u || saved < 8u || rt_ml_gmem->bo_handle) fail = 1;
#ifdef AZ_HOST_TEST
				st_pm4_audit_t layout;
				az_gmem_pad_store_test_set(0);
				if (!st_audit_captured_pm4(&layout) || layout.rm6_bin_start_cnt != 8u ||
				    layout.rm6_bin_end_cnt != 8u || !layout.saw_gmem_fb_desc1_tile62) fail = 1;
				if (!fail) printf("[TEST 8] PASS(host-row-layout): tiles=8 saved_pairs=%llu\n", saved);
#else
				az_cpu_read_barrier();
				const uint32_t *ref = az_buf_contents(out_ref), *got = az_buf_contents(out_gmem);
				const size_t bytes = (size_t)W * H * 4u;
				/* At x=400 the green triangle contains these middle scanlines.
				 * Band 14, its gap, and band 15 have three distinct colors. */
				if (memcmp(ref, got, bytes) || got[(size_t)1180*W+400] == got[(size_t)1228*W+400] ||
				    got[(size_t)1180*W+400] == got[(size_t)1264*W+400] ||
				    got[(size_t)1228*W+400] == got[(size_t)1264*W+400]) fail = 1;
				if (!fail) printf("[TEST 8] PASS(HW-row-layout): pixels=%u saved_pairs=%llu max_err=0\n", W*H, saved);
#endif
				if (fail) puts("[TEST 8] FAIL(row-layout)");
			}
			if (!fail)
				fail = st_check_independent_plane(dev, q, comp, colors, scratch, buffers,
				    &rpso_plain, &rpso_dual_fb, W, H);
			if (!fail) {
				fail = st_check_scratch_tiles(dev, q, colors, scratch, buffers,
				    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, W, H);
				if (fail) puts("[TEST 8] FAIL(scratch-tiles)");
			}
			if (!fail) {
				fail = st_compare_mrt_paths(dev, q, 143u, 64u, &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 0u) ||
				    st_compare_mrt_paths(dev, q, 284u, 68u, &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 0u);
				if (fail) puts("[TEST 8] FAIL(small-mrt)");
#ifdef AZ_HOST_TEST
				else puts("[TEST 8] PASS(host-small-mrt): 143x64 and 284x68 GMEM/Sysmem/GMEM");
#else
				else puts("[TEST 8] PASS(HW-small-mrt): 143x64 and 284x68 GMEM/Sysmem/GMEM max_err=0");
#endif
			}
			if (!fail) {
				fail = st_compare_mrt_paths(dev, q, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
				    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 0u);
				if (fail) puts("[TEST 8] FAIL(screen-sysmem)");
#ifdef AZ_HOST_TEST
				else puts("[TEST 8] PASS(host-screen-sysmem): private scratch retained, original zero BO");
#else
				else puts("[TEST 8] PASS(HW-screen-sysmem): 1125x2436 private scratch and zero BO max_err=0");
#endif
			}
			if (!fail) {
				fail = st_compare_mrt_paths(dev, q, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
				    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 20u);
				if (fail) puts("[TEST 8] FAIL(screen-sysmem23)");
#ifdef AZ_HOST_TEST
				else puts("[TEST 8] PASS(host-screen-sysmem23): 23 draws on both memory paths");
#else
				else puts("[TEST 8] PASS(HW-screen-sysmem23): 23 draws GMEM/Sysmem/GMEM max_err=0");
#endif
			}
			if (!fail) {
				fail = st_compare_mrt_paths(dev, q, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
				    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 17u);
				if (fail) puts("[TEST 8] FAIL(screen-sysmem20)");
#ifdef AZ_HOST_TEST
				else puts("[TEST 8] PASS(host-screen-sysmem20): 20 draws on both memory paths");
#else
				else puts("[TEST 8] PASS(HW-screen-sysmem20): 20 draws GMEM/Sysmem/GMEM max_err=0");
#endif
			}
			if (!fail) {
				fail = st_compare_mrt_paths(dev, q, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
				    &rpso_plain, &rpso_mrt1, &rpso_dual_fb, 56u);
				if (fail) puts("[TEST 8] FAIL(screen-vsc-sysmem59)");
#ifdef AZ_HOST_TEST
				else puts("[TEST 8] PASS(host-screen-vsc-sysmem59): 59 draws, two ordinary binned passes");
#else
				else puts("[TEST 8] PASS(HW-screen-vsc-sysmem59): 59 draws VSC/Sysmem/VSC max_err=0");
#endif
			}
		}
	}
	az_cmd_stream_destroy(&s_ref);
	az_cmd_stream_destroy(&s_gmem);
	az_tex_release(rt_ref);
	az_tex_release(rt_ml_ref);
	az_tex_release(rt_gmem);
	az_tex_release(rt_ml_gmem);
	az_buf_release(out_ref);
	az_buf_release(out_gmem);
	az_compiled_shader_free(vs);
	az_compiled_shader_free(fs_plain);
	az_compiled_shader_free(fs_mrt1);
	az_compiled_shader_free(fs_dual_fb);
	return fail;
}

#include "az_selftest_vsc.h"

#if defined(AZ_HOST_TEST)
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen) {
	(void)gpu; (void)out_slot; (void)out_gen; return -1;
}
#endif

int
main(int argc, char **argv)
{
	bool dryrun = false;
	uint32_t run_mask = 0xffu; /* 默认跑满全部 1~8 项 */
#ifdef AZ_HOST_TEST
	dryrun = true;
#endif
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--host-dryrun") == 0) {
			dryrun = true;
		} else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
			const char *p = argv[++i];
			uint32_t m = 0u;
			while (*p != '\0') {
				if (*p >= '1' && *p <= '8') {
					m |= (1u << (uint32_t)(*p - '1'));
				}
				p++;
			}
			if (m != 0u) run_mask = m;
		}
	}

	az_dev_t *dev = NULL;
	if (az_dev_open(0ULL, &dev) != 0 || dev == NULL) {
		printf("az_metal_3d_selftest: az_dev_open failed: %s\n", az_last_error());
		return 1;
	}
	az_dev_caps_t caps;
	az_dev_get_caps(dev, &caps);
	printf("az_metal_3d_selftest: %s chip=0x%08x gmem=%llu coh=%u mode=%s mask=0x%x\n",
	    caps.device_name, caps.chip_id, (unsigned long long)caps.gmem_size,
	    caps.has_hardware_coherency, dryrun ? "host-dryrun" : "hw-device", run_mask);
	fflush(stdout);

	char cerr[256] = {0};
	az_ir3_compiler_t *comp = az_ir3_compiler_create(AZ_IR3_CHIP_ID_A740, NULL, cerr, sizeof(cerr));
	if (comp == NULL) {
		printf("az_metal_3d_selftest: az_ir3_compiler_create failed: %s\n", cerr);
		az_dev_close(dev);
		return 1;
	}
	az_pm4_set_selftest_pso_hooks(st_lookup_compute_pso, st_lookup_render_pso);

	az_queue_t *q = az_queue_create(dev, 32u);
	if (q == NULL) {
		az_ir3_compiler_destroy(comp);
		az_dev_close(dev);
		return 1;
	}

	int failed = 0;
	bool aborted = false;
	for (uint32_t t = 0u; t < 8u && !aborted; t++) {
		if ((run_mask & (1u << t)) == 0u) continue;
		int r = 0;
		switch (t) {
		case 0u: r = run_test1_blit_r2d_iosurf(dev, q, dryrun); break;
		case 1u: r = run_test2_compute_ir3(dev, q, comp, dryrun); break;
		case 2u: r = run_test3_3d_triangle(dev, q, comp, dryrun); break;
		case 3u: r = run_test4_nv12_render(dev, q, comp, dryrun); break;
		case 4u: r = run_test5_gmem_depth(dev, q, comp, dryrun); break;
		case 5u: r = run_test6_msaa_gmem_restart_and_r2d(dev, q, comp, dryrun); break;
		case 6u: r = run_test7_gmem_fb_read(dev, q, comp, dryrun); break;
		case 7u:
			r = run_test8_dual_mrt_memoryless_fb_read(dev, q, comp, dryrun);
#ifndef AZ_HOST_TEST
			if (!dryrun)
#endif
			{
				if (!r) r = st_check_vsc(dev, q, comp);
			}
			break;
		default: break;
		}
		if (r < 0) {
			/* GPU 提交/超时或硬错误：立即安全返回，禁止继续向疑似卡死设备灌后续 IB */
			failed++;
			aborted = true;
			printf("az_metal_3d_selftest: ABORTED at test %u due to GPU submit/wait error\n", t + 1u);
			fflush(stdout);
		} else if (r > 0) {
			failed++;
		}
	}

	char diag[384];
	az_dev_format_status(dev, diag, sizeof(diag));
	printf("az_metal_3d_selftest: %s (failed=%d aborted=%d) [%s]\n",
	    (failed == 0 && !aborted) ? "ALL 8 GOLDEN TESTS PASSED" : "FAILED",
	    failed, aborted ? 1 : 0, diag);
	fflush(stdout);

	az_pm4_set_selftest_pso_hooks(NULL, NULL);
	az_queue_release(q);
	az_ir3_compiler_destroy(comp);
	az_dev_close(dev);
	return (failed == 0 && !aborted) ? 0 : 2;
}
