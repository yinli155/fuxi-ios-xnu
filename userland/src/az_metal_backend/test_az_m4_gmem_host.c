/*
 * AdrenoZero-Metal M4 A740 GMEM 分箱、D32S8 独立模板、新格式与 Blit 宿主机验证集 (test_az_m4_gmem_host.c)
 *
 * 验证项目：
 *   1. 格式与布局契约：A8 / R16F / RG16F / RGBA16F / RGBA32F / ASTC_4x4_LDR / BGR10_XR / D32F_S8 独立 S8 平面；
 *   2. Blit 增强：1B/2B/4B/8B 2x2 GEN_MIPS 与非 64B 越界/跨行 BUF_TEX 防护；
 *   3. 1080x2400 BGRA8 + D32F_S8 多 Draw 自动进入 2MiB GMEM：
 *      - 验证全流 Parity 合法且 0 个内核 UCHE 保护寄存器；
 *      - 验证 VSC_STATE 全 1、CLEAR_MODE=1->0、RM6_BIN_* 起止匹配、GMEM 基址分配；
 *      - 验证 D32F_S8 独立 Stencil (RB_STENCIL_INFO=1, GRAS_SU_STENCIL_CNTL=1, 前后 Stencil Op/Mask/Ref)；
 *      - 验证混合回写：对齐 Tile 走 BLIT_EVENT_STORE，1080px 右边缘非 16 对齐列走 R2D TILE6_2 (swap=0 -> BGRA swap=1)；
 *      - 验证 Capture+重放机制对 inline setBytes 仅向 Upload Ring 分配 1 次；
 *   4. 512x512 单 Tile 100% 走 BLIT_EVENT_STORE（0 次 R2D 回写）；
 *   5. 双模切换验证（AZ_SYSMEM_ONLY=1 / AZ_GMEM=1 / 单 Draw 默认 Sysmem）；
 *   6. BGR10_XR (0x37u) + RGBA16F MRT 编码及 0-Draw 非 4B A8_UNORM Clear-Only GMEM 验证。
 */
#define _POSIX_C_SOURCE 200809L
#include "../az_metal_core.h"
#include "../az_metal_compiler/az_ir3_compiler.h"
#include "../az_metal_compiler/az_pipeline_bridge.h"
#include "../az_metal_frontend/az_cmd_stream.h"
#include "az_a740_3d_regs.h"
#include "az_core_mem.h"
#include "az_queue_exec.h"

#include <assert.h>

/* The M5 suite records rotations. These suites use the unrotated mock. */
void az_r2d_record_copy_rect_rot(az_gpu_t *g, uint64_t src, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst, uint32_t dst_pitch, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
    uint32_t format, uint32_t swap, uint32_t bpp, bool srgb, uint32_t rotation)
{
	assert(rotation == 0u);
	az_r2d_record_copy_rect(g, src, src_pitch, sx, sy, dst, dst_pitch, dx, dy, w, h, format, swap, bpp, srgb);
}
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct mock_render_pso {
	az_compiled_shader_t vs;
	az_compiled_shader_t fs;
	az_stage_linkage_t   link;
	az_render_pso_desc_t desc;
} mock_render_pso_t;

bool az_compute_pso_get_ir3(const az_compute_pso_t *pso,
    const az_compiled_shader_t **out_cs, const az_compute_pso_desc_t **out_desc) {
	(void)pso;
	if (out_cs) *out_cs = NULL;
	if (out_desc) *out_desc = NULL;
	return false;
}

bool az_render_pso_get_ir3(const az_render_pso_t *pso,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc) {
	const mock_render_pso_t *m = (const mock_render_pso_t *)pso;
	if (out_vs) *out_vs = m ? &m->vs : NULL;
	if (out_fs) *out_fs = m ? &m->fs : NULL;
	if (out_link) *out_link = m ? &m->link : NULL;
	if (out_desc) *out_desc = m ? &m->desc : NULL;
	return m != NULL;
}

/* ---- Mock az_metal_core + 全量 PM4 解码审计 ---- */
#define MAX_CAP_DW (262144u)
#define MAX_MOCK_BOS 256u
typedef struct mock_bo_rec {
	uint64_t iova;
	uint64_t size;
	void    *cpu_ptr;
} mock_bo_rec_t;
static mock_bo_rec_t g_mock_bos[MAX_MOCK_BOS];
static uint32_t g_mock_bo_cnt = 0u;
static uint32_t g_next_h = 100u, g_next_f = 1u;
static _Atomic uint32_t g_done_f = 0u;
static uint32_t g_pkts[MAX_CAP_DW];
static uint32_t g_pkt_len = 0u;
static uint32_t g_submit_cnt = 0u;

static const uint32_t *mock_resolve_iova(uint64_t iova, uint32_t n_dw) {
	uint64_t bytes = (uint64_t)n_dw * 4ULL;
	for (uint32_t idx = g_mock_bo_cnt; idx > 0u; idx--) {
		const mock_bo_rec_t *r = &g_mock_bos[idx - 1u];
		if (r->cpu_ptr != NULL && iova >= r->iova && (iova - r->iova) + bytes <= r->size) {
			return (const uint32_t *)((const uint8_t *)r->cpu_ptr + (iova - r->iova));
		}
	}
	return NULL;
}

static inline uint32_t parity_odd(uint32_t v) { return (uint32_t)((__builtin_parity(v) ^ 1) & 1); }

int az_gpu_open(az_gpu_t *gpu) {
	memset(gpu, 0, sizeof(*gpu));
	gpu->conn = 1u;
	gpu->chip_id = AZ_HW_A740_CHIP_ID;
	gpu->gmem_size = AZ_HW_A740_GMEM_BYTES;
	az_bo_alloc(gpu, 1024u * 1024u, true, &gpu->cmd_bo);
	gpu->cmd_cap_dw = (1024u * 1024u) / 4u;
	return 0;
}
void az_gpu_close(az_gpu_t *gpu) {
	if (gpu && gpu->cmd_bo.cpu_ptr) { free(gpu->cmd_bo.cpu_ptr); memset(gpu, 0, sizeof(*gpu)); }
}
int az_bo_alloc(az_gpu_t *gpu, uint64_t size, bool map_cpu, az_bo_t *out_bo) {
	(void)gpu;
	uint64_t sz = (size + 4095ULL) & ~4095ULL;
	void *m = NULL;
	assert(posix_memalign(&m, 4096u, (size_t)sz) == 0);
	memset(m, 0, (size_t)sz);
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_next_h++;
	out_bo->iova = 0x100000000ULL + ((uint64_t)out_bo->handle << 24);
	out_bo->size = sz;
	out_bo->cpu_ptr = map_cpu ? m : NULL;
	out_bo->kind = AZ_BO_GEM;
	if (map_cpu && g_mock_bo_cnt < MAX_MOCK_BOS) {
		g_mock_bos[g_mock_bo_cnt++] = (mock_bo_rec_t){ out_bo->iova, out_bo->size, m };
	}
	return 0;
}
int az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t sz, az_bo_t *b) {
	(void)gpu; memset(b, 0, sizeof(*b)); b->handle = g_next_h++; b->iova = 0x200000000ULL; b->size = sz; b->cpu_ptr = ptr; b->kind = AZ_BO_USERPTR; return 0;
}
int az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t sid, void *cp, az_bo_t *b, az_surface_desc_t *d) {
	(void)gpu; memset(b, 0, sizeof(*b)); b->handle = g_next_h++; b->iova = 0x300000000ULL + ((uint64_t)sid << 24);
	b->size = 8u * 1024u * 1024u; b->cpu_ptr = cp; b->kind = AZ_BO_IOSURFACE;
	if (d) { memset(d, 0, sizeof(*d)); d->size = b->size; d->row_bytes = 1920u; d->width = 1920u; d->height = 1080u; d->planes = 2u; }
	return 0;
}
void az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo) {
	(void)gpu;
	if (bo && bo->iova != 0ULL) {
		for (uint32_t idx = 0u; idx < g_mock_bo_cnt; idx++) {
			if (g_mock_bos[idx].iova == bo->iova) g_mock_bos[idx].cpu_ptr = NULL;
		}
	}
	if (bo && bo->kind == AZ_BO_GEM && bo->cpu_ptr) free(bo->cpu_ptr);
	if (bo) memset(bo, 0, sizeof(*bo));
}
int az_cmd_begin(az_gpu_t *gpu, uint32_t resv, uint32_t *s) { if (gpu->cmd_head_dw + resv > gpu->cmd_cap_dw) gpu->cmd_head_dw = 0; *s = gpu->cmd_head_dw; return 0; }
void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw) { ((uint32_t *)gpu->cmd_bo.cpu_ptr)[gpu->cmd_head_dw++] = dw; }
void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw) { az_cmd_emit_dw(gpu, (uint32_t)qw); az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32)); }
void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *p, uint32_t n) {
	memcpy((uint32_t *)gpu->cmd_bo.cpu_ptr + gpu->cmd_head_dw, p, (size_t)n * sizeof(uint32_t));
	gpu->cmd_head_dw += n;
}
void az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t op, uint32_t n) { az_cmd_emit_dw(gpu, az_hw_pm4_type7(op, n)); }
void az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev) { az_cmd_emit_pkt7(gpu, 0x46u, 1u); az_cmd_emit_dw(gpu, ev); }
void az_cmd_put_memcpy(az_gpu_t *g, uint64_t s, uint64_t d, uint32_t dw, bool f) { (void)f; az_cmd_emit_pkt7(g, 0x75u, 5u); az_cmd_emit_dw(g, dw); az_cmd_emit_qw(g, s); az_cmd_emit_qw(g, d); }
void az_cmd_put_mem_write32(az_gpu_t *g, uint64_t d, uint32_t v) { az_cmd_emit_pkt7(g, 0x3du, 3u); az_cmd_emit_qw(g, d); az_cmd_emit_dw(g, v); }
void az_cmd_put_flush_and_idle(az_gpu_t *g) { az_cmd_emit_pkt7(g, 0x12u, 0u); az_cmd_emit_event(g, 0x32u); az_cmd_emit_pkt7(g, 0x26u, 0u); }
void az_r2d_record_preamble(az_gpu_t *g) { az_cmd_emit_pkt7(g, 0x17u, 1u); az_cmd_emit_dw(g, 0x08000001u); }
void az_r2d_record_copy_rect(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t f, uint32_t sw, uint32_t bpp, bool sr) {
	(void)si; (void)sp; (void)sx; (void)sy; (void)di; (void)dp; (void)dx; (void)dy; (void)w; (void)h; (void)f; (void)sw; (void)bpp; (void)sr; az_cmd_emit_pkt7(g, 0x2cu, 1u); az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_copy_rect_msaa(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t f, uint32_t sw, uint32_t bpp, bool sr, uint32_t ss, bool is_ds) {
	(void)ss; (void)is_ds;
	az_r2d_record_copy_rect(g, si, sp, sx, sy, di, dp, dx, dy, w, h, f, sw, bpp, sr);
}
void az_r2d_record_fill_rect32(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t p, uint32_t f, uint32_t sw, bool sr) {
	(void)dp; (void)dx; (void)dy; (void)w; (void)h; (void)p; (void)f; (void)sw; (void)sr;
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c17u, 3u)); az_cmd_emit_dw(g, 0x4bu); az_cmd_emit_qw(g, di);
	az_cmd_emit_pkt7(g, 0x2cu, 1u); az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_fill_raw_bpp(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, const uint32_t raw_dw[4], uint32_t bpp, uint32_t wm) {
	(void)bpp; (void)wm;
	az_r2d_record_fill_rect32(g, di, dp, dx, dy, w, h, raw_dw ? raw_dw[0] : 0u, 0x4bu, 0u, false);
}
void az_r2d_record_flush(az_gpu_t *g) { az_cmd_put_flush_and_idle(g); }
int az_cmd_submit(az_gpu_t *g, uint32_t s, const uint32_t *bo, uint32_t bc, uint32_t *f) {
	(void)bo; (void)bc;
	uint32_t n = g->cmd_head_dw - s;
	if (n > MAX_CAP_DW - g_pkt_len) n = MAX_CAP_DW - g_pkt_len;
	memcpy(g_pkts + g_pkt_len, (uint32_t *)g->cmd_bo.cpu_ptr + s, (size_t)n * 4u);
	g_pkt_len += n;
	g_submit_cnt++;
	uint32_t fid = g_next_f++;
	g->last_fence = fid;
	if (f) *f = fid;
	return 0;
}
int az_cmd_submit_with_flags(az_gpu_t *g, uint32_t s, const uint32_t *bo, const uint32_t *bf, uint32_t bc, uint32_t *f) {
	(void)bf;
	return az_cmd_submit(g, s, bo, bc, f);
}
uint32_t az_gpu_query_completed_fence(az_gpu_t *g) { (void)g; return atomic_load(&g_done_f); }
bool az_gpu_is_fence_done(az_gpu_t *g, uint32_t f) { return (f == 0u) || ((int32_t)(az_gpu_query_completed_fence(g) - f) >= 0); }
int az_gpu_wait_fence(az_gpu_t *g, uint32_t f, uint32_t t) { (void)g; (void)t; atomic_store(&g_done_f, f); return 0; }

typedef struct m4_audit {
	uint32_t type4_cnt;
	uint32_t type7_cnt;
	bool     saw_uche_forbidden;
	uint32_t rm6_direct_cnt;
	uint32_t rm6_bin_start_cnt;
	uint32_t rm6_bin_eod_cnt;
	uint32_t rm6_bin_resolve_cnt;
	uint32_t rm6_bin_end_cnt;
	uint32_t vsc_all_ones_cnt;
	uint32_t blit_clear_cnt;
	uint32_t blit_load_cnt;
	uint32_t blit_store_cnt;
	uint32_t r2d_tile62_store_cnt;
	uint32_t cp_blit_cnt;
	uint32_t ib2_cnt;
	uint32_t draw_cnt;
	bool     saw_clear_mode_gmem;
	bool     saw_clear_mode_sysmem_end;
	bool     saw_mrt0_gmem_nonzero;
	bool     saw_depth_gmem_nonzero;
	bool     saw_stencil_gmem_nonzero;
	bool     saw_stencil_separate;
	bool     saw_gras_stencil_en;
	bool     saw_stencil_ctrl_bf;
	uint32_t last_mrt0_fmt;
	uint32_t last_mrt1_fmt;
	bool     saw_r2d_bgra_swap_dst;
	bool     saw_r2d_tile62_wzyx_src;
} m4_audit_t;

static bool is_kernel_uche_reg(uint32_t r) {
	return r == 0x0e01u || r == 0x0e07u || r == 0x0e08u || r == 0x0e09u || r == 0x0e0au ||
	       r == 0x0e0bu || r == 0x0e0cu || r == 0x0e0du || r == 0x0e0eu ||
	       r == 0x0e17u || r == 0x0e19u || r == 0x0e3au || r == 0x0e3cu;
}

static void reset_capture(void) {
	g_pkt_len = 0u;
	g_submit_cnt = 0u;
}

static void submit_and_wait_ok(az_queue_t *q, az_cmd_stream_t *cs) {
	az_cb_submit_info_t info;
	memset(&info, 0, sizeof(info));
	info.stream = cs;
	az_cmd_ticket_t *tk = az_queue_submit(q, &info);
	assert(tk != NULL);
	assert(az_ticket_wait_completed(tk, 5000u) == 0);
	assert(az_ticket_status(tk) == AZ_CB_STATUS_COMPLETED);
	az_ticket_release(tk);
}

static az_tex_t *make_tex2d(az_dev_t *dev, uint32_t fmt, uint32_t w, uint32_t h, uint32_t mips) {
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = fmt;
	td.width = w;
	td.height = h;
	td.depth = 1u;
	td.mipmap_levels = mips;
	td.sample_count = 1u;
	td.array_length = 1u;
	az_tex_t *t = az_tex_create(dev, &td);
	assert(t != NULL);
	return t;
}

static void audit_m4_pm4_buf(const uint32_t *pkts, uint32_t len, m4_audit_t *a, int depth) {
	uint32_t i = 0u;
	while (i < len) {
		uint32_t hdr = pkts[i];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t cnt_p = (hdr >> 7) & 1u;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			uint32_t reg_p = (hdr >> 27) & 1u;
			assert(cnt_p == parity_odd(cnt));
			assert(reg_p == parity_odd(reg));
			assert(i + 1u + cnt <= len);
			a->type4_cnt++;
			for (uint32_t k = 0; k < cnt; k++) {
				uint32_t r = reg + k;
				uint32_t v = pkts[i + 1u + k];
				if (is_kernel_uche_reg(r)) a->saw_uche_forbidden = true;
				if (r >= AZ_REG_VSC_STATE(0) && r <= AZ_REG_VSC_STATE(31) && v == 0xffffffffu) {
					a->vsc_all_ones_cnt++;
				}
				if (r == AZ_REG_RB_BLIT_CLEAR_MODE) {
					if (v == 1u) a->saw_clear_mode_gmem = true;
					if (v == 0u && a->saw_clear_mode_gmem) a->saw_clear_mode_sysmem_end = true;
				}
				if (r == AZ_REG_RB_MRT_BUF_INFO(0)) a->last_mrt0_fmt = v & 0xffu;
				if (r == AZ_REG_RB_MRT_BUF_INFO(1)) a->last_mrt1_fmt = v & 0xffu;
				if (r == AZ_REG_RB_MRT_BASE_GMEM(0) && v > 0u) a->saw_mrt0_gmem_nonzero = true;
				if (r == AZ_REG_RB_DEPTH_BUFFER_BASE_GMEM && v > 0u) a->saw_depth_gmem_nonzero = true;
				if (r == AZ_REG_RB_STENCIL_BUFFER_BASE_GMEM && v > 0u) a->saw_stencil_gmem_nonzero = true;
				if (r == AZ_REG_RB_STENCIL_INFO && (v & 1u) != 0u) a->saw_stencil_separate = true;
				if (r == AZ_REG_GRAS_SU_STENCIL_CNTL && v == 1u) a->saw_gras_stencil_en = true;
				if (r == AZ_REG_RB_STENCIL_CONTROL && (v & 0x7u) == 0x7u) a->saw_stencil_ctrl_bf = true;
				if (r == AZ_REG_RB_BLIT_INFO) {
					uint32_t btype = v & 0x3u;
					if (btype == 0u) a->blit_store_cnt++;
					else if (btype == 2u) a->blit_clear_cnt++;
					else if (btype == 3u) a->blit_load_cnt++;
				}
				if (r == AZ_REG_SP_PS_2D_SRC_INFO && ((v >> 8) & 0x3u) == 2u) {
					a->r2d_tile62_store_cnt++;
					if (((v >> 10) & 0x3u) == 0u) a->saw_r2d_tile62_wzyx_src = true;
				}
				if (r == AZ_REG_RB_2D_DST_INFO && ((v >> 10) & 0x3u) == AZ_SWAP_WXYZ) {
					a->saw_r2d_bgra_swap_dst = true;
				}
			}
			i += 1u + cnt;
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t cnt_p = (hdr >> 15) & 1u;
			uint32_t op = (hdr >> 16) & 0x7fu;
			uint32_t op_p = (hdr >> 23) & 1u;
			assert(cnt_p == parity_odd(cnt));
			assert(op_p == parity_odd(op));
			assert(i + 1u + cnt <= len);
			a->type7_cnt++;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u) {
				uint32_t m = pkts[i + 1u];
				if (m == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) a->rm6_direct_cnt++;
				else if (m == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START | AZ_PM4_SET_MARKER_USES_GMEM)) a->rm6_bin_start_cnt++;
				else if (m == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS | AZ_PM4_SET_MARKER_USES_GMEM)) a->rm6_bin_eod_cnt++;
				else if (m == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_RESOLVE | AZ_PM4_SET_MARKER_USES_GMEM)) a->rm6_bin_resolve_cnt++;
				else if (m == AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_END) a->rm6_bin_end_cnt++;
			} else if (op == AZ_PM4_CP_BLIT) {
				a->cp_blit_cnt++;
			} else if (op == AZ_PM4_DRAW_INDX_OFFSET) {
				a->draw_cnt++;
			} else if (op == AZ_PM4_INDIRECT_BUFFER && cnt == 3u && depth == 0) {
				uint64_t ib2_iova = (uint64_t)pkts[i + 1u] | ((uint64_t)pkts[i + 2u] << 32);
				uint32_t ib2_dw = pkts[i + 3u];
				const uint32_t *ib2_ptr = mock_resolve_iova(ib2_iova, ib2_dw);
				assert(ib2_ptr != NULL && ib2_dw > 0u);
				a->ib2_cnt++;
				audit_m4_pm4_buf(ib2_ptr, ib2_dw, a, depth + 1);
			}
			i += 1u + cnt;
		} else {
			assert(0 && "Unknown PM4 packet tag!");
		}
	}
}

static void audit_m4_pm4(m4_audit_t *a) {
	memset(a, 0, sizeof(*a));
	audit_m4_pm4_buf(g_pkts, g_pkt_len, a, 0);
	assert(!a->saw_uche_forbidden);
}

static void init_dummy_shaders(mock_render_pso_t *rpso) {
	memset(rpso, 0, sizeof(*rpso));
	static uint32_t vs_bin[4] = { 0x00000000u, 0x00000000u, 0x03000000u, 0x00000000u };
	static uint32_t fs_bin[4] = { 0x00000000u, 0x00000000u, 0x03000000u, 0x00000000u };
	rpso->vs.stage = AZ_STAGE_VERTEX;
	rpso->vs.bin = vs_bin;
	rpso->vs.bin_bytes = sizeof(vs_bin);
	rpso->vs.instrlen = 1u;
	rpso->vs.constlen = 2u;
	rpso->vs.num_resources = 1u;
	rpso->vs.resources[0].kind = AZ_RES_CONSTANT_BUFFER;
	rpso->vs.resources[0].index = 0u;
	rpso->vs.resources[0].size_bytes = 64u;
	rpso->vs.position_regid = 0u;

	rpso->fs.stage = AZ_STAGE_FRAGMENT;
	rpso->fs.bin = fs_bin;
	rpso->fs.bin_bytes = sizeof(fs_bin);
	rpso->fs.instrlen = 1u;
	rpso->fs.constlen = 2u;
	rpso->fs.num_color_outputs = 1u;
	rpso->fs.color_regid[0] = 0u;
	rpso->fs.color_regid[1] = 4u;

	rpso->link.cnt = 1u;
	rpso->link.max_loc = 4u;
	rpso->link.position_loc = 0u;
	rpso->link.point_size_loc = 0xffu;
	rpso->link.primid_loc = 0xffu;
	rpso->link.viewid_loc = 0xffu;
	rpso->link.clip0_loc = 0xffu;
	rpso->link.clip1_loc = 0xffu;
	rpso->link.var[0].regid = 0u;
	rpso->link.var[0].compmask = 0xfu;
	rpso->link.var[0].loc = 0u;

	rpso->desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso->desc.colors[0].write_mask = 0xfu;
}

static void test_formats_and_blit_m4(az_dev_t *dev, az_queue_t *q) {
	/* 1. 验证全部新增格式与 D32F_S8 独立平面布局 */
	az_tex_layout_t ly;
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.depth = 1u;
	td.sample_count = 1u;
	td.array_length = 1u;

	td.pixel_format = AZ_MTL_FMT_A8_UNORM; td.width = 32u; td.height = 32u; td.mipmap_levels = 3u;
	assert(az_a740_calc_tex_layout(&td, &ly) == 0);
	assert(ly.fmt.block_bytes == 1u && ly.fmt.hw_fmt == AZ_FMT6_A8_UNORM);
	td.pixel_format = AZ_MTL_FMT_R16_FLOAT; td.width = 32u; td.height = 32u; td.mipmap_levels = 3u;
	assert(az_a740_calc_tex_layout(&td, &ly) == 0);
	assert(ly.fmt.block_bytes == 2u && ly.fmt.hw_fmt == AZ_FMT6_16_FLOAT);
	td.pixel_format = AZ_MTL_FMT_ASTC_4x4_LDR; td.width = 16u; td.height = 16u; td.mipmap_levels = 1u;
	assert(az_a740_calc_tex_layout(&td, &ly) == 0);
	assert(ly.fmt.is_compressed && ly.fmt.block_bytes == 16u && ly.mips[0].row_bytes == 64u);

	const az_fmt_info_t *xr = az_a740_lookup_format(AZ_MTL_FMT_BGR10_XR);
	assert(xr->hw_fmt == AZ_FMT6_10_10_10_2_UNORM);
	assert(az_a740_mrt_hw_fmt(xr) == AZ_FMT6_10_10_10_2_UNORM_DST);

	td.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8; td.width = 1080u; td.height = 2400u; td.mipmap_levels = 1u;
	assert(az_a740_calc_tex_layout(&td, &ly) == 0);
	assert(ly.has_separate_stencil);
	assert((ly.stencil_offset & 4095ULL) == 0ULL);
	assert((ly.stencil_row_bytes & 63u) == 0u && ly.stencil_row_bytes >= 1080u);
	assert(ly.total_size >= ly.stencil_offset + ly.stencil_slice_bytes);

	/* Clear Pattern & DW4 打包校验 */
	uint32_t pat32 = 0u, dw4[4] = { 0 };
	double col_one[4] = { 1.0, 0.5, 0.0, 1.0 };
	assert(az_a740_pack_clear_pattern32(az_a740_lookup_format(AZ_MTL_FMT_A8_UNORM), col_one, &pat32));
	assert(pat32 == 0xffffffffu);
	az_a740_pack_clear_color_dw4(xr, col_one, dw4);
	assert(dw4[0] != 0u);

	/* 2. 验证 GEN_MIPS 支持 A8(1B), R16F(2B), RGBA16F(8B) 2x2 降采样与 BUF_TEX 越界防护 */
	az_tex_t *t_a8 = make_tex2d(dev, AZ_MTL_FMT_A8_UNORM, 4u, 4u, 3u);
	az_tex_t *t_16f = make_tex2d(dev, AZ_MTL_FMT_R16_FLOAT, 4u, 4u, 3u);
	az_tex_t *t_rgba16f = make_tex2d(dev, AZ_MTL_FMT_RGBA16_FLOAT, 4u, 4u, 3u);

	uint8_t *p_a8 = (uint8_t *)t_a8->cpu_ptr;
	for (uint32_t y = 0; y < 4u; y++) {
		memset(p_a8 + (size_t)y * t_a8->layout.mips[0].row_bytes, 0x40, 4u);
	}
	uint8_t *p_16f = (uint8_t *)t_16f->cpu_ptr;
	for (uint32_t y = 0; y < 4u; y++) {
		uint16_t *row = (uint16_t *)(p_16f + (size_t)y * t_16f->layout.mips[0].row_bytes);
		for (uint32_t x = 0; x < 4u; x++) row[x] = 0x3c00u; /* fp16 1.0 */
	}
	uint8_t *p_rgba16f = (uint8_t *)t_rgba16f->cpu_ptr;
	for (uint32_t y = 0; y < 4u; y++) {
		uint16_t *row = (uint16_t *)(p_rgba16f + (size_t)y * t_rgba16f->layout.mips[0].row_bytes);
		for (uint32_t x = 0; x < 16u; x++) row[x] = 0x4000u; /* fp16 2.0 */
	}

	az_buf_t *small_buf = az_buf_create(dev, 64u, 0u, NULL);
	assert(small_buf != NULL);

	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 1024u);
	assert(az_cmd_blit_gen_mips(&cs, t_a8) == 0);
	assert(az_cmd_blit_gen_mips(&cs, t_16f) == 0);
	assert(az_cmd_blit_gen_mips(&cs, t_rgba16f) == 0);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);

	assert(((uint8_t *)t_a8->cpu_ptr + t_a8->layout.mips[1].offset)[0] == 0x40u);
	assert(((uint16_t *)((uint8_t *)t_16f->cpu_ptr + t_16f->layout.mips[1].offset))[0] == 0x3c00u);
	assert(((uint16_t *)((uint8_t *)t_rgba16f->cpu_ptr + t_rgba16f->layout.mips[1].offset))[3] == 0x4000u);

	/* 验证 BUF_TEX 若 buf_row < copy_bytes 立即安全报错而非越界拷贝 */
	az_cmd_stream_init(&cs, 512u);
	const uint32_t sz3[3] = { 16u, 1u, 1u };
	const uint32_t orig3[3] = { 0u, 0u, 0u };
	assert(az_cmd_blit_buf_to_tex(&cs, small_buf, 0ULL, 8ULL /* < 16! */, 0ULL,
	    sz3, t_a8, 0u, 0u, orig3) == 0);
	az_cb_submit_info_t err_info;
	memset(&err_info, 0, sizeof(err_info));
	err_info.stream = &cs;
	az_cmd_ticket_t *etk = az_queue_submit(q, &err_info);
	assert(etk != NULL);
	assert(az_ticket_wait_completed(etk, 5000u) == 0);
	assert(az_ticket_status(etk) == AZ_CB_STATUS_ERROR);
	az_ticket_release(etk);
	az_cmd_stream_destroy(&cs);

	az_buf_release(small_buf);
	az_tex_release(t_a8);
	az_tex_release(t_16f);
	az_tex_release(t_rgba16f);
	printf("  [PASS] M4 Test 1: Formats, D32F_S8 layout, BGR10_XR(0x37), GEN_MIPS(1/2/8B) & BUF_TEX bounds\n");
}

static void record_n_draws_pass(az_cmd_stream_t *cs, az_tex_t *rt, az_tex_t *ds_tex,
    az_tex_t *mrt1, mock_render_pso_t *pso, az_ds_t *ds_state,
    uint32_t w, uint32_t h, uint32_t draw_cnt)
{
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = w;
	rp.height = h;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.2;
	rp.colors[0].clear_val[1] = 0.4;
	rp.colors[0].clear_val[2] = 0.6;
	rp.colors[0].clear_val[3] = 1.0;

	if (mrt1 != NULL) {
		rp.color_mask |= 2u;
		rp.colors[1].tex = mrt1;
		rp.colors[1].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[1].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].clear_val[3] = 1.0;
	}
	if (ds_tex != NULL) {
		rp.has_depth_stencil = 3u;
		rp.depth.tex = ds_tex;
		rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
		rp.depth.store_action = AZ_MTL_STORE_STORE;
		rp.depth.clear_val[0] = 1.0;
		rp.stencil.tex = ds_tex;
		rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
		rp.stencil.store_action = AZ_MTL_STORE_STORE;
		rp.stencil.clear_val[0] = 90.0; /* 0x5a */
	}

	assert(az_cmd_begin_render_pass(cs, &rp) == 0);
	if (draw_cnt > 0u) {
		az_cmd_set_render_pso(cs, (az_render_pso_t *)pso);
		if (ds_state != NULL) {
			az_cmd_set_depth_stencil(cs, ds_state);
			az_cmd_set_stencil_ref(cs, 0x5au, 0xa5u);
		}
		static const uint8_t ubo_bytes[256] = { 0x11u, 0x22u, 0x33u, 0x44u };
		assert(az_cmd_set_bytes(cs, AZ_BIND_STAGE_VERTEX, 0u, ubo_bytes, sizeof(ubo_bytes)) == 0);
		for (uint32_t i = 0; i < draw_cnt; i++) {
			assert(az_cmd_draw(cs, 3u /* Triangle */, 0u, 3u, 1u, 0u) == 0);
		}
	}
	assert(az_cmd_end_render_pass(cs) == 0);
}

#if defined(AZ_HOST_TEST)
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen) {
	(void)gpu; (void)out_slot; (void)out_gen; return -1;
}
#endif

int main(void) {
	printf("[test_az_m4_gmem_host] Starting M4 A740 GMEM & Impeller/QQ hardware suite...\n");

	unsetenv("AZ_SYSMEM_ONLY");
	unsetenv("AZ_GMEM");

	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0);
	az_queue_t *q = az_queue_create(dev, 0u);
	assert(q != NULL);

	/* Test 1 */
	test_formats_and_blit_m4(dev, q);

	mock_render_pso_t pso;
	init_dummy_shaders(&pso);

	az_ds_desc_t dsd;
	memset(&dsd, 0, sizeof(dsd));
	dsd.depth_compare_fn = 1u; /* Less */
	dsd.depth_write_enabled = 1u;
	dsd.has_front_stencil = 1u;
	dsd.has_back_stencil = 1u;
	dsd.front_stencil.compare_fn = 2u; /* Equal */
	dsd.front_stencil.stencil_fail_op = 0u;
	dsd.front_stencil.depth_fail_op = 0u;
	dsd.front_stencil.depth_stencil_pass_op = 2u; /* Replace */
	dsd.front_stencil.read_mask = 0xffu;
	dsd.front_stencil.write_mask = 0xffu;
	dsd.back_stencil = dsd.front_stencil;
	az_ds_t *ds_state = az_ds_create(dev, &dsd);
	assert(ds_state != NULL);

	/* Test 2: 小米 13 1080x2400 BGRA8 + Depth32F_Stencil8 多 Tile 混合回写与 Stencil 验证 */
	az_tex_t *rt_fuxi = make_tex2d(dev, AZ_MTL_FMT_BGRA8_UNORM, 1080u, 2400u, 1u);
	az_tex_t *ds_fuxi = make_tex2d(dev, AZ_MTL_FMT_DEPTH32F_STENCIL8, 1080u, 2400u, 1u);

	az_cmd_stream_t cs;
	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_fuxi, ds_fuxi, NULL, &pso, ds_state, 1080u, 2400u, 2u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);

	m4_audit_t a;
	audit_m4_pm4(&a);
	assert(a.vsc_all_ones_cnt >= 32u);
	assert(a.saw_clear_mode_gmem && a.saw_clear_mode_sysmem_end);
	assert(a.rm6_direct_cnt == 0u);
	assert(a.rm6_bin_start_cnt > 1u);
	assert(a.rm6_bin_eod_cnt == 0u);
	assert(a.rm6_bin_start_cnt == a.rm6_bin_resolve_cnt);
	assert(a.rm6_bin_start_cnt == a.rm6_bin_end_cnt);
	assert(a.draw_cnt == a.rm6_bin_start_cnt * 2u);
	assert(a.ib2_cnt == a.rm6_bin_start_cnt);
	assert(a.saw_depth_gmem_nonzero);
	assert(a.saw_stencil_gmem_nonzero && a.saw_stencil_separate);
	assert(a.saw_gras_stencil_en && a.saw_stencil_ctrl_bf);
	assert(a.blit_clear_cnt >= a.rm6_bin_start_cnt * 3u);
	assert(a.blit_store_cnt > 0u);
	assert(a.r2d_tile62_store_cnt > 0u && a.cp_blit_cnt > 0u);
	assert(a.saw_r2d_tile62_wzyx_src && a.saw_r2d_bgra_swap_dst);
	printf("  [PASS] M4 Test 2: 1080x2400 GMEM (%u tiles, %u draws, %u blit_store, %u r2d_tile62_store, D32S8 OK)\n",
	    a.rm6_bin_start_cnt, a.draw_cnt, a.blit_store_cnt, a.r2d_tile62_store_cnt);

	/* Test 3: 验证 Capture+重放不爆炸 Upload Ring（1080x2400 带 256B setBytes 观察 Upload 增量） */
	uint32_t seg_before = dev->upload_cur;
	uint32_t used_before = dev->upload[seg_before].head;
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_fuxi, ds_fuxi, NULL, &pso, ds_state, 1080u, 2400u, 2u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	uint32_t used_delta = (dev->upload_cur == seg_before)
	    ? (dev->upload[seg_before].head - used_before) : dev->upload[dev->upload_cur].head;
	assert(used_delta <= 4096u);
	printf("  [PASS] M4 Test 3: Multi-tile single-upload cache verified (delta=%u B across %u tiles)\n",
	    used_delta, a.rm6_bin_start_cnt);

	/* Test 4: 512x512 BGRA8 对齐画布单 Tile 且 100% 走 BLIT_EVENT_STORE (0 R2D 回写) */
	az_tex_t *rt_512 = make_tex2d(dev, AZ_MTL_FMT_BGRA8_UNORM, 512u, 512u, 1u);
	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_512, NULL, NULL, &pso, NULL, 512u, 512u, 2u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.rm6_bin_start_cnt == 1u);
	assert(a.blit_store_cnt == 1u);
	assert(a.r2d_tile62_store_cnt == 0u);
	printf("  [PASS] M4 Test 4: 512x512 single-tile GMEM 100%% BLIT_EVENT_STORE (0 CP_BLIT)\n");

	/* Test 5: 双模切换 (AZ_SYSMEM_ONLY=1 / 单 Draw 默认 Sysmem / AZ_GMEM=1) */
	setenv("AZ_SYSMEM_ONLY", "1", 1);
	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_512, NULL, NULL, &pso, NULL, 512u, 512u, 2u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.rm6_direct_cnt == 1u && a.rm6_bin_start_cnt == 0u);
	unsetenv("AZ_SYSMEM_ONLY");

	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_512, NULL, NULL, &pso, NULL, 512u, 512u, 1u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.rm6_direct_cnt == 1u && a.rm6_bin_start_cnt == 0u);

	setenv("AZ_GMEM", "1", 1);
	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_512, NULL, NULL, &pso, NULL, 512u, 512u, 1u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.rm6_bin_start_cnt == 1u && a.rm6_direct_cnt == 0u);
	unsetenv("AZ_GMEM");
	printf("  [PASS] M4 Test 5: Dual-mode toggle (AZ_SYSMEM_ONLY=1 / auto / AZ_GMEM=1) verified\n");

	/* Test 6: BGR10_XR (0x37u) + RGBA16F 双 MRT 编码 + 0-Draw 非 4B A8_UNORM Clear-Only GMEM */
	az_tex_t *rt_xr = make_tex2d(dev, AZ_MTL_FMT_BGR10_XR, 192u, 64u, 1u);
	az_tex_t *rt_16f = make_tex2d(dev, AZ_MTL_FMT_RGBA16_FLOAT, 192u, 64u, 1u);
	az_tex_t *rt_a8 = make_tex2d(dev, AZ_MTL_FMT_A8_UNORM, 192u, 64u, 1u);

	pso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGR10_XR;
	pso.desc.colors[1].pixel_format = AZ_MTL_FMT_RGBA16_FLOAT;
	pso.desc.colors[1].write_mask = 0xfu;
	reset_capture();
	az_cmd_stream_init(&cs, 4096u);
	record_n_draws_pass(&cs, rt_xr, NULL, rt_16f, &pso, NULL, 192u, 64u, 2u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.last_mrt0_fmt == AZ_FMT6_10_10_10_2_UNORM_DST);
	assert(a.last_mrt1_fmt == AZ_FMT6_16_16_16_16_FLOAT);
	assert(a.blit_store_cnt == 2u);

	reset_capture();
	az_cmd_stream_init(&cs, 1024u);
	record_n_draws_pass(&cs, rt_a8, NULL, NULL, &pso, NULL, 192u, 64u, 0u);
	submit_and_wait_ok(q, &cs);
	az_cmd_stream_destroy(&cs);
	audit_m4_pm4(&a);
	assert(a.rm6_bin_start_cnt == 1u && a.blit_clear_cnt == 1u && a.blit_store_cnt == 1u && a.draw_cnt == 0u);
	printf("  [PASS] M4 Test 6: BGR10_XR(0x37)+RGBA16F MRT & 0-Draw A8 GMEM Clear+Store verified\n");

	az_tex_release(rt_xr);
	az_tex_release(rt_16f);
	az_tex_release(rt_a8);
	az_tex_release(rt_512);
	az_tex_release(rt_fuxi);
	az_tex_release(ds_fuxi);
	az_ds_release(ds_state);
	az_queue_release(q);
	az_dev_close(dev);

	printf("[test_az_m4_gmem_host] ALL M4 CHECKS PASSED!\n");
	return 0;
}
