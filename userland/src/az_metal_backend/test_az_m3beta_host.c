/*
 * AdrenoZero-Metal M3-Beta Compute + Sysmem 3D 硬件 PM4 编码自测 (test_az_m3beta_host.c)
 *
 * 验证项目：
 *   1. 全套 A740 静态寄存器初始化绝不写入内核接管的 UCHE 保护寄存器；
 *   2. Compute Pass: CS Program + IBO/UBO/TEX/SAMP 加载 + setBytes + DriverParams + RM6_COMPUTE + CP_EXEC_CS；
 *   3. Sysmem 3D Pass: RM6_DIRECT_RENDER + BGRA8 MRT (swap=1<<13) + VS/FS + VPC + VFD + Blend/DS + NV12 Y/UV 双平面绑定 + Direct & Indexed Draw；
 *   4. 对提交进 Ring 的每一条 PM4 Type-4 与 Type-7 数据包头进行严格奇偶校验位 (Parity) 数学检查。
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 强实现 PSO 桥接：绑定模拟编译出的 IR3 Shader 与 Linkage ---- */
typedef struct mock_compute_pso {
	az_compiled_shader_t cs;
	az_compute_pso_desc_t desc;
} mock_compute_pso_t;

typedef struct mock_render_pso {
	az_compiled_shader_t vs;
	az_compiled_shader_t fs;
	az_stage_linkage_t   link;
	az_render_pso_desc_t desc;
} mock_render_pso_t;

bool az_compute_pso_get_ir3(const az_compute_pso_t *pso,
    const az_compiled_shader_t **out_cs, const az_compute_pso_desc_t **out_desc) {
	const mock_compute_pso_t *m = (const mock_compute_pso_t *)pso;
	if (out_cs) *out_cs = m ? &m->cs : NULL;
	if (out_desc) *out_desc = m ? &m->desc : NULL;
	return m != NULL;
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

/* ---- Mock az_metal_core + PM4 字节码解码与内核寄存器红线审计 ---- */
static uint32_t g_next_h = 100u, g_next_f = 1u;
static _Atomic uint32_t g_done_f = 0u;
static uint32_t g_pkts[16384];
static uint32_t g_pkt_len = 0u;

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
void az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo) { (void)gpu; if (bo && bo->kind == AZ_BO_GEM && bo->cpu_ptr) free(bo->cpu_ptr); if (bo) memset(bo, 0, sizeof(*bo)); }
int az_cmd_begin(az_gpu_t *gpu, uint32_t resv, uint32_t *s) { if (gpu->cmd_head_dw + resv > gpu->cmd_cap_dw) gpu->cmd_head_dw = 0; *s = gpu->cmd_head_dw; return 0; }
void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw) { ((uint32_t *)gpu->cmd_bo.cpu_ptr)[gpu->cmd_head_dw++] = dw; }
void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw) { az_cmd_emit_dw(gpu, (uint32_t)qw); az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32)); }
void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *p, uint32_t n) { for (uint32_t i = 0; i < n; i++) az_cmd_emit_dw(gpu, p[i]); }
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
	if (n > 16384u) n = 16384u;
	memcpy(g_pkts, (uint32_t *)g->cmd_bo.cpu_ptr + s, n * 4u);
	g_pkt_len = n;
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

/* ---- PM4 完整解包审计器 ---- */
typedef struct pm4_audit {
	uint32_t type4_cnt;
	uint32_t type7_cnt;
	bool     saw_uche_forbidden;
	bool     saw_exec_cs;
	bool     saw_rm6_compute;
	bool     saw_rm6_direct;
	bool     saw_mrt0_bgra;
	bool     saw_draw_auto;
	bool     saw_draw_indexed_u16;
	bool     saw_load_tex_constants;
	bool     saw_load_samp_shader;
	bool     saw_load_ubo;
	bool     saw_load_cs_ibo;
	bool     saw_load_immediates;
} pm4_audit_t;

static bool is_kernel_uche_reg(uint32_t r) {
	return r == 0x0e01u || r == 0x0e07u || r == 0x0e08u || r == 0x0e09u || r == 0x0e0au ||
	       r == 0x0e0bu || r == 0x0e0cu || r == 0x0e0du || r == 0x0e0eu ||
	       r == 0x0e17u || r == 0x0e19u || r == 0x0e3au || r == 0x0e3cu;
}

static void audit_pm4_stream(pm4_audit_t *a) {
	memset(a, 0, sizeof(*a));
	uint32_t i = 0u;
	while (i < g_pkt_len) {
		uint32_t hdr = g_pkts[i];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t cnt_p = (hdr >> 7) & 1u;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			uint32_t reg_p = (hdr >> 27) & 1u;
			assert(cnt_p == parity_odd(cnt));
			assert(reg_p == parity_odd(reg));
			assert(i + 1u + cnt <= g_pkt_len);
			a->type4_cnt++;
			for (uint32_t k = 0u; k < cnt; k++) {
				uint32_t r = reg + k;
				uint32_t v = g_pkts[i + 1u + k];
				if (is_kernel_uche_reg(r)) a->saw_uche_forbidden = true;
				if (r == AZ_REG_RB_MRT_BUF_INFO(0)) {
					if ((v & 0xffu) == AZ_FMT6_8_8_8_8_UNORM && ((v >> 13) & 3u) == AZ_SWAP_WXYZ) {
						a->saw_mrt0_bgra = true;
					}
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
			assert(i + 1u + cnt <= g_pkt_len);
			a->type7_cnt++;
			if (op == AZ_PM4_EXEC_CS) a->saw_exec_cs = true;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u) {
				if (g_pkts[i + 1u] == AZ_PM4_SET_MARKER_MODE_RM6_COMPUTE) a->saw_rm6_compute = true;
				if (g_pkts[i + 1u] == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) a->saw_rm6_direct = true;
			}
			if (op == AZ_PM4_DRAW_INDX_OFFSET && cnt >= 1u) {
				uint32_t init = g_pkts[i + 1u];
				uint32_t src_sel = (init >> 6) & 3u;
				uint32_t idx_sz = (init >> 10) & 3u;
				if (src_sel == 2u) a->saw_draw_auto = true;
				if (src_sel == 0u && idx_sz == 1u) a->saw_draw_indexed_u16 = true;
			}
			if (op == AZ_PM4_LOAD_STATE6 || op == AZ_PM4_LOAD_STATE6_GEOM || op == AZ_PM4_LOAD_STATE6_FRAG) {
				uint32_t w0 = g_pkts[i + 1u];
				uint32_t st = (w0 >> 14) & 3u;
				uint32_t sb = (w0 >> 18) & 0xfu;
				if (st == AZ_ST6_UBO) a->saw_load_ubo = true;
				if (st == AZ_ST6_IBO && sb == AZ_SB6_CS_SHADER) a->saw_load_cs_ibo = true;
				if (st == AZ_ST6_CONSTANTS && (sb == AZ_SB6_FS_TEX || sb == AZ_SB6_CS_TEX)) a->saw_load_tex_constants = true;
				if (st == AZ_ST6_CONSTANTS && (sb == AZ_SB6_VS_SHADER || sb == AZ_SB6_FS_SHADER || sb == AZ_SB6_CS_SHADER)) a->saw_load_immediates = true;
				if (st == AZ_ST6_SHADER && (sb == AZ_SB6_FS_TEX || sb == AZ_SB6_CS_TEX)) a->saw_load_samp_shader = true;
			}
			i += 1u + cnt;
		} else {
			assert(!"unexpected PM4 packet header");
		}
	}
}

#if defined(AZ_HOST_TEST)
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen) {
	(void)gpu; (void)out_slot; (void)out_gen; return -1;
}
#endif

int main(void) {
	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0);
	az_queue_t *q = az_queue_create(dev, 16u);
	assert(q != NULL);

	static uint32_t dummy_bin[32] = { 0x00000000u, 0x03000000u }; /* ir3 NOP + END 占位 */
	static uint32_t dummy_imm[4] = { 0x3f800000u, 0x00000000u, 0x00000000u, 0x40000000u };

	/* 1. Compute Pass 验证 */
	mock_compute_pso_t cpso;
	memset(&cpso, 0, sizeof(cpso));
	cpso.cs.stage = AZ_STAGE_COMPUTE;
	cpso.cs.bin = dummy_bin;
	cpso.cs.bin_dwords = 32u;
	cpso.cs.bin_bytes = sizeof(dummy_bin);
	cpso.cs.instrlen = 1u;
	cpso.cs.constlen = 4u;
	cpso.cs.immediates = dummy_imm;
	cpso.cs.num_immediates = 4u;
	cpso.cs.immediates_offset_vec4 = 1u;
	cpso.cs.local_size[0] = 8u; cpso.cs.local_size[1] = 8u; cpso.cs.local_size[2] = 1u;
	cpso.cs.num_resources = 2u;
	cpso.cs.resources[0].kind = AZ_RES_CONSTANT_BUFFER; cpso.cs.resources[0].index = 0u;
	cpso.cs.resources[1].kind = AZ_RES_DEVICE_BUFFER;   cpso.cs.resources[1].index = 0u; cpso.cs.resources[1].write = true;

	az_buf_t *out_buf = az_buf_create(dev, 4096u, 0u, NULL);
	az_cmd_stream_t cs_stream;
	az_cmd_stream_init(&cs_stream, 4096u);
	assert(az_cmd_begin_compute(&cs_stream) == 0);
	az_cmd_set_compute_pso(&cs_stream, (az_compute_pso_t *)&cpso);
	const uint32_t params[4] = { 1u, 2u, 3u, 4u };
	assert(az_cmd_set_bytes(&cs_stream, AZ_BIND_STAGE_COMPUTE, 0u, params, sizeof(params)) == 0);
	az_cmd_set_buffer(&cs_stream, AZ_BIND_STAGE_COMPUTE, 0u, out_buf, 0ULL);
	const uint32_t grid[3] = { 64u, 64u, 1u }, tg[3] = { 8u, 8u, 1u };
	assert(az_cmd_dispatch(&cs_stream, 1u, grid, tg) == 0);
	assert(az_cmd_end_compute(&cs_stream) == 0);

	az_cb_submit_info_t cinfo = { &cs_stream, NULL, NULL, NULL, NULL, false };
	az_cmd_ticket_t *ctk = az_queue_submit(q, &cinfo);
	assert(ctk != NULL && az_ticket_wait_completed(ctk, 0u) == 0);
	assert(az_ticket_status(ctk) == AZ_CB_STATUS_COMPLETED);
	pm4_audit_t ca;
	audit_pm4_stream(&ca);
	assert(!ca.saw_uche_forbidden);
	assert(ca.saw_rm6_compute && ca.saw_exec_cs && ca.saw_load_cs_ibo && ca.saw_load_immediates);
	printf("COMPUTE PM4 OK: type4=%u type7=%u exec_cs=%d cs_ibo=%d imm=%d\n",
	    ca.type4_cnt, ca.type7_cnt, ca.saw_exec_cs, ca.saw_load_cs_ibo, ca.saw_load_immediates);
	az_ticket_release(ctk);
	az_cmd_stream_destroy(&cs_stream);

	/* 2. Sysmem 3D Pass (NV12 双平面采样 + 顶点缓冲 + 索引绘制 + Clear + AlphaBlend) 验证 */
	setenv("AZ_SYSMEM_ONLY", "1", 1);
	mock_render_pso_t rpso;
	memset(&rpso, 0, sizeof(rpso));
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.colors[0].write_mask = 0xfu;
	rpso.desc.colors[0].blending_enabled = 1u;
	rpso.desc.colors[0].src_rgb_factor = 4u; /* SrcAlpha */
	rpso.desc.colors[0].dst_rgb_factor = 5u; /* OneMinusSrcAlpha */
	rpso.desc.has_vertex_desc = 1u;
	rpso.desc.attribs[0].format = 29u; /* Float2 */
	rpso.desc.attribs[0].buffer_index = 0u;
	rpso.desc.layouts[0].stride = 16u;
	rpso.desc.layouts[0].step_function = 1u;

	rpso.vs.stage = AZ_STAGE_VERTEX; rpso.vs.bin = dummy_bin; rpso.vs.bin_bytes = sizeof(dummy_bin); rpso.vs.instrlen = 1u; rpso.vs.constlen = 2u;
	rpso.vs.immediates = dummy_imm; rpso.vs.num_immediates = 4u; rpso.vs.immediates_offset_vec4 = 1u;
	rpso.vs.position_regid = 0u;
	rpso.vs.num_inputs = 1u; rpso.vs.inputs[0].slot = 16u; rpso.vs.inputs[0].regid = 0u; rpso.vs.inputs[0].compmask = 3u;
	rpso.fs.stage = AZ_STAGE_FRAGMENT; rpso.fs.bin = dummy_bin; rpso.fs.bin_bytes = sizeof(dummy_bin); rpso.fs.instrlen = 1u; rpso.fs.constlen = 4u;
	rpso.fs.num_color_outputs = 1u; rpso.fs.color_regid[0] = 0u;
	rpso.fs.num_resources = 4u;
	rpso.fs.resources[0].kind = AZ_RES_TEXTURE; rpso.fs.resources[0].index = 0u; /* NV12 Y */
	rpso.fs.resources[1].kind = AZ_RES_TEXTURE; rpso.fs.resources[1].index = 1u; /* NV12 UV */
	rpso.fs.resources[2].kind = AZ_RES_SAMPLER; rpso.fs.resources[2].index = 0u; rpso.fs.resources[2].inline_sampler = true;
	rpso.fs.resources[3].kind = AZ_RES_CONSTANT_BUFFER; rpso.fs.resources[3].index = 0u;
	rpso.link.cnt = 1u; rpso.link.max_loc = 4u; rpso.link.position_loc = 0u; rpso.link.point_size_loc = 0xffu;
	rpso.link.primid_loc = 0xffu; rpso.link.viewid_loc = 0xffu; rpso.link.clip0_loc = 0xffu; rpso.link.clip1_loc = 0xffu;
	rpso.link.var[0].regid = 0u; rpso.link.var[0].compmask = 0xfu; rpso.link.var[0].loc = 0u;

	az_tex_desc_t rtd; memset(&rtd, 0, sizeof(rtd));
	rtd.texture_type = AZ_MTL_TEX_2D; rtd.pixel_format = AZ_MTL_FMT_BGRA8_UNORM; rtd.width = 1080u; rtd.height = 2400u; rtd.mipmap_levels = 1u;
	az_tex_t *rt = az_tex_create(dev, &rtd);

	uint8_t fake_nv12[16] = {0};
	az_tex_desc_t yd = { AZ_MTL_TEX_2D, AZ_MTL_FMT_R8_UNORM, 1920u, 1080u, 1u, 1u, 1u, 1u, 1u, 0u, 0,0,0,0,{0} };
	az_tex_desc_t uvd = yd; uvd.pixel_format = AZ_MTL_FMT_RG8_UNORM; uvd.width = 960u; uvd.height = 540u;
	az_iosurface_desc_t sd; memset(&sd, 0, sizeof(sd));
	sd.surface_id = 0x777u; sd.plane_count = 2u; sd.base_cpu = fake_nv12; sd.alloc_size = 8u*1024u*1024u;
	sd.plane_offset[0] = 0ULL; sd.plane_offset[1] = 2073600ULL; sd.plane_row_bytes[0] = 1920u; sd.plane_row_bytes[1] = 1920u;
	sd.plane = 0u; az_tex_t *nv12_y = az_tex_create_iosurface(dev, &yd, &sd);
	sd.plane = 1u; az_tex_t *nv12_uv = az_tex_create_iosurface(dev, &uvd, &sd);

	az_buf_t *vb = az_buf_create(dev, 4096u, 0u, NULL);
	az_buf_t *ib = az_buf_create(dev, 4096u, 0u, NULL);

	az_cmd_stream_t gs;
	az_cmd_stream_init(&gs, 4096u);
	az_cmd_begin_render_pass_t rp; memset(&rp, 0, sizeof(rp));
	rp.width = 1080u; rp.height = 2400u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[3] = 1.0;
	assert(az_cmd_begin_render_pass(&gs, &rp) == 0);
	az_cmd_set_render_pso(&gs, (az_render_pso_t *)&rpso);
	az_viewport_desc_t vp = { 0.0, 0.0, 1080.0, 2400.0, 0.0, 1.0 };
	az_cmd_set_viewports(&gs, &vp, 1u);
	az_scissor_desc_t sc = { 0u, 0u, 1080u, 2400u };
	az_cmd_set_scissors(&gs, &sc, 1u);
	az_cmd_set_buffer(&gs, AZ_BIND_STAGE_VERTEX, 0u, vb, 0ULL);
	assert(az_cmd_set_bytes(&gs, AZ_BIND_STAGE_FRAGMENT, 0u, params, sizeof(params)) == 0);
	az_cmd_set_texture(&gs, AZ_BIND_STAGE_FRAGMENT, 0u, nv12_y);
	az_cmd_set_texture(&gs, AZ_BIND_STAGE_FRAGMENT, 1u, nv12_uv);
	assert(az_cmd_draw(&gs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_draw_indexed(&gs, 3u, 6u, 0u, ib, 0ULL, 1u, 0, 0u) == 0);
	assert(az_cmd_end_render_pass(&gs) == 0);

	az_cb_submit_info_t ginfo = { &gs, NULL, NULL, NULL, NULL, false };
	az_cmd_ticket_t *gtk = az_queue_submit(q, &ginfo);
	assert(gtk != NULL && az_ticket_wait_completed(gtk, 0u) == 0);
	assert(az_ticket_status(gtk) == AZ_CB_STATUS_COMPLETED);
	pm4_audit_t ga;
	audit_pm4_stream(&ga);
	assert(!ga.saw_uche_forbidden);
	assert(ga.saw_rm6_direct && ga.saw_mrt0_bgra);
	assert(ga.saw_load_ubo && ga.saw_load_tex_constants && ga.saw_load_samp_shader && ga.saw_load_immediates);
	assert(ga.saw_draw_auto && ga.saw_draw_indexed_u16);
	printf("3D SYSMEM PM4 OK: type4=%u type7=%u direct=%d bgra_mrt=%d tex=%d samp=%d imm=%d draw=%d idx=%d\n",
	    ga.type4_cnt, ga.type7_cnt, ga.saw_rm6_direct, ga.saw_mrt0_bgra,
	    ga.saw_load_tex_constants, ga.saw_load_samp_shader, ga.saw_load_immediates, ga.saw_draw_auto, ga.saw_draw_indexed_u16);

	az_ticket_release(gtk);
	az_cmd_stream_destroy(&gs);
	az_buf_release(vb); az_buf_release(ib); az_buf_release(out_buf);
	az_tex_release(nv12_y); az_tex_release(nv12_uv); az_tex_release(rt);
	az_queue_release(q);
	az_dev_close(dev);
	printf("ALL M3-BETA COMPUTE + 3D PM4 AUDIT TESTS PASSED!\n");
	return 0;
}
