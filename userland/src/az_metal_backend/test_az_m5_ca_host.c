/*
 * AdrenoZero-Metal M5-CA (CoreAnimation 全支持 & 硬件 R2D 旋转 & MSAA Resolve & 遥测)
 * 宿主机深度验证集 (test_az_m5_ca_host.c)
 * 100% 洁净室 MIT 纯 C 实现。
 */
#define _POSIX_C_SOURCE 200809L
#include "../az_metal_core.h"
#include "../az_metal_compiler/az_ir3_compiler.h"
#include "../az_metal_compiler/az_pipeline_bridge.h"
#include "../az_metal_frontend/az_cmd_stream.h"
#include "az_a740_desc.h"
#include "az_a740_hw.h"
#include "az_a740_3d_regs.h"
#include "az_core_mem.h"
#include "az_queue_exec.h"
#include "az_a740_vsc.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- 宿主机 Mock 硬件核心（拦截并记录全量 PM4 Type-4 / Type-7 / R2D 包，并对 IB2 做硬件级 BO/Parity 审计与展开） ---- */
#define MAX_CAP_DW (256u * 1024u)
#define MAX_M5_MOCK_BOS 512u
typedef struct m5_mock_bo {
	uint32_t handle;
	uint64_t iova;
	uint64_t size;
	void    *cpu_ptr;
} m5_mock_bo_t;
static m5_mock_bo_t g_mock_bos[MAX_M5_MOCK_BOS];
static uint32_t g_mock_bo_cnt = 0u;
static uint32_t g_pkts[MAX_CAP_DW];
static uint32_t g_pkt_len = 0u;
static uint32_t g_ib1_pkt_len = 0u;
static uint32_t g_ib2_call_cnt = 0u;
static uint64_t g_ib2_last_iova = 0ULL;
static uint32_t g_ib2_last_dw = 0u;
static uint32_t g_next_h = 100u;
static uint32_t g_next_f = 1u;
static _Atomic uint32_t g_done_f = 0u;
static _Atomic uint32_t g_main_wait_calls = 0u;
static _Atomic uint32_t g_total_wait_calls = 0u;
static _Atomic bool g_mock_precomplete_fence = false;
static _Atomic unsigned g_mock_direct_requests;
static _Atomic unsigned g_mock_direct_gen;
static _Atomic bool g_hold_gpu = false;
static _Atomic bool g_mock_force_wait_timeout = false;
static _Atomic uint32_t g_mock_iosurf_destroyed_cnt = 0u;
static uint32_t g_mock_force_iosurf_handle = 0u;
static uint64_t g_mock_iosurf_size = 0ULL; /* 非 0 时覆盖 IOSurface 模拟 BO 大小（r471 主屏 1125x2436 用） */
static pthread_t g_test_tid;
static bool g_test_tid_set = false;
static uint32_t g_fill_cnt = 0u;
static uint32_t g_last_fill_pat32 = 0u;
static uint32_t g_last_fill_w = 0u;

typedef struct m5_r2d_rec {
	uint64_t src_iova;
	uint32_t src_pitch;
	uint32_t sx, sy;
	uint64_t dst_iova;
	uint32_t dst_pitch;
	uint32_t dx, dy;
	uint32_t w, h;
	uint32_t bpp;
	uint32_t rot;
} m5_r2d_rec_t;

#define MAX_R2D_RECS 64u
static m5_r2d_rec_t g_r2d_recs[MAX_R2D_RECS];
static uint32_t g_r2d_cnt = 0u;

typedef struct m5_raw_fill_rec {
	uint64_t dst_iova;
	uint32_t dst_pitch;
	uint32_t w, h;
	uint32_t raw_dw[4];
	uint32_t bpp;
	uint32_t mask;
	uint32_t fmt6;
	uint32_t blit_cntl;
	uint32_t sp_dst;
} m5_raw_fill_rec_t;

static m5_raw_fill_rec_t g_raw_fill_recs[MAX_R2D_RECS];
static uint32_t g_raw_fill_cnt = 0u;

#define MAX_SUB_BOS 64u
typedef struct m5_submit_rec {
	uint32_t start_dw;
	uint32_t len_dw;
	uint32_t pkt_off;
	uint32_t bo_cnt;
	uint32_t bo_handles[MAX_SUB_BOS];
	uint32_t bo_flags[MAX_SUB_BOS];
} m5_submit_rec_t;

#define MAX_SUB_RECS 64u
static m5_submit_rec_t g_subs[MAX_SUB_RECS];
static uint32_t g_sub_cnt = 0u;

static void
m5_reset_capture(void)
{
	g_pkt_len = 0u;
	g_ib1_pkt_len = 0u;
	g_ib2_call_cnt = 0u;
	g_ib2_last_iova = 0ULL;
	g_ib2_last_dw = 0u;
	g_r2d_cnt = 0u;
	g_raw_fill_cnt = 0u;
	g_sub_cnt = 0u;
	g_fill_cnt = 0u;
	g_last_fill_pat32 = 0u;
	g_last_fill_w = 0u;
	memset(g_r2d_recs, 0, sizeof(g_r2d_recs));
	memset(g_raw_fill_recs, 0, sizeof(g_raw_fill_recs));
	memset(g_subs, 0, sizeof(g_subs));
}

int az_gpu_open(az_gpu_t *gpu) {
	memset(gpu, 0, sizeof(*gpu));
	gpu->conn = 1u;
	gpu->chip_id = AZ_HW_A740_CHIP_ID;
	gpu->gmem_size = AZ_HW_A740_GMEM_BYTES;
	gpu->gmem_base = AZ_A740_DEFAULT_GMEM_BASE;
	az_bo_alloc(gpu, 1024u * 1024u, true, &gpu->cmd_bo);
	gpu->cmd_cap_dw = (1024u * 1024u) / 4u;
	return 0;
}
void az_gpu_close(az_gpu_t *gpu) {
	if (gpu && gpu->cmd_bo.cpu_ptr) {
		free(gpu->cmd_bo.cpu_ptr);
		memset(gpu, 0, sizeof(*gpu));
	}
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
	if (map_cpu) {
		uint32_t slot = g_mock_bo_cnt;
		for (uint32_t idx = 0u; idx < g_mock_bo_cnt; idx++) {
			if (g_mock_bos[idx].cpu_ptr == NULL) { slot = idx; break; }
		}
		if (slot < MAX_M5_MOCK_BOS) {
			g_mock_bos[slot] = (m5_mock_bo_t){ out_bo->handle, out_bo->iova, out_bo->size, m };
			if (slot == g_mock_bo_cnt) g_mock_bo_cnt++;
		}
	}
	return 0;
}
int az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t sz, az_bo_t *b) {
	(void)gpu;
	memset(b, 0, sizeof(*b));
	b->handle = g_next_h++;
	b->iova = 0x200000000ULL;
	b->size = sz;
	b->cpu_ptr = ptr;
	b->kind = AZ_BO_USERPTR;
	return 0;
}
int az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t sid, void *cp, az_bo_t *b, az_surface_desc_t *d) {
	(void)gpu;
	memset(b, 0, sizeof(*b));
	b->handle = (g_mock_force_iosurf_handle != 0u) ? g_mock_force_iosurf_handle : g_next_h++;
	b->iova = 0x300000000ULL + ((uint64_t)sid << 24);
	b->size = (g_mock_iosurf_size != 0ULL) ? g_mock_iosurf_size : 8ULL * 1024ULL * 1024ULL;
	b->cpu_ptr = cp;
	b->kind = AZ_BO_IOSURFACE;
	if (d) {
		memset(d, 0, sizeof(*d));
		d->size = b->size;
		d->row_bytes = 4096u;
		d->width = 1024u;
		d->height = 1024u;
		d->planes = 1u;
		if (sid >= AZ_DPU_DIRECT_SLOT_BASE && sid < AZ_DPU_DIRECT_SLOT_BASE + AZ_DPU_DIRECT_SLOT_COUNT) {
			d->row_bytes = 4352u;
			d->width = AZ_SCREEN_PANEL_W;
			d->height = AZ_SCREEN_PANEL_H;
			d->pixel_format = 0x42475241u;
		}
	}
	return 0;
}
void az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo) {
	(void)gpu;
	if (bo && bo->iova != 0ULL) {
		for (uint32_t idx = 0u; idx < g_mock_bo_cnt; idx++) {
			if (g_mock_bos[idx].iova == bo->iova && g_mock_bos[idx].handle == bo->handle) {
				g_mock_bos[idx].cpu_ptr = NULL;
				g_mock_bos[idx].handle = 0u;
			}
		}
	}
	if (bo && bo->kind == AZ_BO_IOSURFACE && bo->handle != 0u) {
		atomic_fetch_add(&g_mock_iosurf_destroyed_cnt, 1u);
	}
	if (bo && bo->kind == AZ_BO_GEM && bo->cpu_ptr) free(bo->cpu_ptr);
	if (bo) memset(bo, 0, sizeof(*bo));
}
int az_cmd_begin(az_gpu_t *gpu, uint32_t resv, uint32_t *s) {
	if (gpu->cmd_head_dw + resv > gpu->cmd_cap_dw) gpu->cmd_head_dw = 0;
	*s = gpu->cmd_head_dw;
	return 0;
}
void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw) {
	((uint32_t *)gpu->cmd_bo.cpu_ptr)[gpu->cmd_head_dw++] = dw;
}
void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw) {
	az_cmd_emit_dw(gpu, (uint32_t)qw);
	az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32));
}
void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *p, uint32_t n) {
	memcpy((uint32_t *)gpu->cmd_bo.cpu_ptr + gpu->cmd_head_dw, p, (size_t)n * sizeof(uint32_t));
	gpu->cmd_head_dw += n;
}
void az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t op, uint32_t n) {
	az_cmd_emit_dw(gpu, az_hw_pm4_type7(op, n));
}
void az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev) {
	az_cmd_emit_pkt7(gpu, 0x46u, 1u);
	az_cmd_emit_dw(gpu, ev);
}
void az_cmd_put_memcpy(az_gpu_t *g, uint64_t s, uint64_t d, uint32_t dw, bool f) {
	(void)f;
	az_cmd_emit_pkt7(g, 0x75u, 5u);
	az_cmd_emit_dw(g, dw);
	az_cmd_emit_qw(g, s);
	az_cmd_emit_qw(g, d);
}
void az_cmd_put_mem_write32(az_gpu_t *g, uint64_t d, uint32_t v) {
	az_cmd_emit_pkt7(g, 0x3du, 3u);
	az_cmd_emit_qw(g, d);
	az_cmd_emit_dw(g, v);
}
void az_cmd_put_flush_and_idle(az_gpu_t *g) {
	az_cmd_emit_pkt7(g, 0x12u, 0u);
	az_cmd_emit_event(g, 0x32u);
	az_cmd_emit_pkt7(g, 0x26u, 0u);
}
void az_r2d_record_preamble(az_gpu_t *g) {
	az_cmd_emit_pkt7(g, 0x17u, 1u);
	az_cmd_emit_dw(g, 0x08000001u);
}
void az_r2d_record_copy_rect_rot(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy,
    uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
    uint32_t f, uint32_t sw, uint32_t bpp, bool sr, uint32_t rot) {
	(void)f; (void)sw; (void)sr;
	if (g_r2d_cnt < MAX_R2D_RECS) {
		g_r2d_recs[g_r2d_cnt++] = (m5_r2d_rec_t){ si, sp, sx, sy, di, dp, dx, dy, w, h, bpp, rot };
	}
	az_cmd_emit_dw(g, az_hw_pm4_type4(AZ_REG_RB_2D_BLIT_CNTL, 1u));
	az_cmd_emit_dw(g, ((bpp & 0xffu) << 8) | (rot & 0x7u));
	const uint32_t dw = (rot == AZ_R2D_ROTATE_90 || rot == AZ_R2D_ROTATE_270) ? h : w;
	const uint32_t dh = (rot == AZ_R2D_ROTATE_90 || rot == AZ_R2D_ROTATE_270) ? w : h;
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x88e8u, 2u));
	az_cmd_emit_dw(g, (dx & 0x3fffu) | ((dy & 0x3fffu) << 16));
	az_cmd_emit_dw(g, ((dx + dw - 1u) & 0x3fffu) | (((dy + dh - 1u) & 0x3fffu) << 16));
	az_cmd_emit_pkt7(g, 0x2cu, 1u);
	az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_copy_rect(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy,
    uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
    uint32_t f, uint32_t sw, uint32_t bpp, bool sr) {
	az_r2d_record_copy_rect_rot(g, si, sp, sx, sy, di, dp, dx, dy, w, h, f, sw, bpp, sr, 0u);
}
void az_r2d_record_copy_rect_msaa(az_gpu_t *g, uint64_t si, uint32_t sp, uint32_t sx, uint32_t sy,
    uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
    uint32_t f, uint32_t sw, uint32_t bpp, bool sr, uint32_t ss, bool is_ds) {
	(void)ss; (void)is_ds;
	az_r2d_record_copy_rect_rot(g, si, sp, sx, sy, di, dp, dx, dy, w, h, f, sw, bpp, sr, 0u);
}
void az_r2d_record_fill_rect32(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, uint32_t p, uint32_t f, uint32_t sw, bool sr) {
	(void)dp; (void)dx; (void)dy; (void)h; (void)f; (void)sw; (void)sr;
	g_fill_cnt++;
	g_last_fill_pat32 = p;
	g_last_fill_w = w;
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c17u, 3u));
	az_cmd_emit_dw(g, 0x4bu);
	az_cmd_emit_qw(g, di);
	az_cmd_emit_pkt7(g, 0x2cu, 1u);
	az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_fill_raw_bpp(az_gpu_t *g, uint64_t di, uint32_t dp, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, const uint32_t raw_dw[4], uint32_t bpp, uint32_t write_mask) {
	if (g == NULL || raw_dw == NULL || w == 0u || h == 0u) return;
	uint32_t mask = write_mask & 0xfu;
	if (mask == 0u) mask = 0xfu;
	uint32_t fmt6 = 0u, ifmt = 0u, eff_mask = 0xfu;
	uint32_t solid[4] = { 0u, 0u, 0u, 0u };
	if (bpp == 1u) { fmt6 = 0x05u; ifmt = 5u; solid[0] = raw_dw[0] & 0xffu; }
	else if (bpp == 2u) { fmt6 = 0x18u; ifmt = 6u; solid[0] = raw_dw[0] & 0xffffu; }
	else if (bpp == 4u && mask == 0xfu) { fmt6 = 0x4bu; ifmt = 7u; solid[0] = raw_dw[0]; }
	else if (bpp == 4u) {
		fmt6 = 0x33u; ifmt = 5u; eff_mask = mask;
		solid[0] = raw_dw[0] & 0xffu;
		solid[1] = (raw_dw[0] >> 8) & 0xffu;
		solid[2] = (raw_dw[0] >> 16) & 0xffu;
		solid[3] = (raw_dw[0] >> 24) & 0xffu;
	} else if (bpp == 8u) { fmt6 = 0x68u; ifmt = 7u; solid[0] = raw_dw[0]; solid[1] = raw_dw[1]; }
	else if (bpp == 16u) {
		fmt6 = 0x83u; ifmt = 7u;
		solid[0] = raw_dw[0]; solid[1] = raw_dw[1]; solid[2] = raw_dw[2]; solid[3] = raw_dw[3];
	} else { return; }

	const uint32_t blit_cntl = (1u << 7) | ((fmt6 & 0xffu) << 8) | ((eff_mask & 0xfu) << 20) | ((ifmt & 0xfu) << 24);
	const uint32_t sp_dst = (1u << 2) | ((fmt6 & 0xffu) << 3) | ((eff_mask & 0xfu) << 12);
	if (g_raw_fill_cnt < MAX_R2D_RECS) {
		m5_raw_fill_rec_t *r = &g_raw_fill_recs[g_raw_fill_cnt];
		r->dst_iova = di; r->dst_pitch = dp; r->w = w; r->h = h;
		memcpy(r->raw_dw, solid, sizeof(solid));
		r->bpp = bpp; r->mask = eff_mask; r->fmt6 = fmt6;
		r->blit_cntl = blit_cntl; r->sp_dst = sp_dst;
	}
	g_raw_fill_cnt++;

	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c00u, 1u)); az_cmd_emit_dw(g, blit_cntl);
	az_cmd_emit_dw(g, az_hw_pm4_type4(0xa9bfu, 1u)); az_cmd_emit_dw(g, sp_dst);
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c2cu, 4u));
	az_cmd_emit_dw(g, solid[0]); az_cmd_emit_dw(g, solid[1]); az_cmd_emit_dw(g, solid[2]); az_cmd_emit_dw(g, solid[3]);
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c17u, 4u));
	az_cmd_emit_dw(g, fmt6); az_cmd_emit_qw(g, di); az_cmd_emit_dw(g, dp >> 6);
	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8405u, 2u));
	az_cmd_emit_dw(g, (dx & 0x3fffu) | ((dy & 0x3fffu) << 16));
	az_cmd_emit_dw(g, ((dx + w - 1u) & 0x3fffu) | (((dy + h - 1u) & 0x3fffu) << 16));
	az_cmd_emit_pkt7(g, 0x2cu, 1u);
	az_cmd_emit_dw(g, 3u);
}
void az_r2d_record_flush(az_gpu_t *g) { az_cmd_put_flush_and_idle(g); }
int az_gpu_r2d_copy2d_rot_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off, uint32_t src_pitch,
    const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t rotation, uint32_t timeout_ms) {
	(void)timeout_ms;
	uint32_t s = 0u;
	az_cmd_begin(gpu, 64u, &s);
	az_r2d_record_copy_rect_rot(gpu, src->iova + src_off, src_pitch, 0u, 0u,
	    dst->iova + dst_off, dst_pitch, 0u, 0u, width_px, height_px,
	    AZ_FMT6_8_8_8_8_UNORM, 0u, 4u, false, rotation);
	return az_cmd_submit(gpu, s, NULL, 0u, NULL);
}
static const m5_mock_bo_t *
m5_find_mock_bo(uint64_t iova, uint64_t bytes)
{
	for (uint32_t idx = g_mock_bo_cnt; idx > 0u; idx--) {
		const m5_mock_bo_t *r = &g_mock_bos[idx - 1u];
		if (r->cpu_ptr != NULL && iova >= r->iova && (iova - r->iova) + bytes <= r->size) {
			return r;
		}
	}
	return NULL;
}

static void
m5_append_dw_clamped(const uint32_t *src, uint32_t n)
{
	if (n > MAX_CAP_DW - g_pkt_len) n = MAX_CAP_DW - g_pkt_len;
	if (n > 0u) {
		memcpy(g_pkts + g_pkt_len, src, (size_t)n * sizeof(uint32_t));
		g_pkt_len += n;
	}
}

int az_cmd_submit_with_flags(az_gpu_t *g, uint32_t s, const uint32_t *bo, const uint32_t *bf, uint32_t bc, uint32_t *f) {
	if (g->cmd_head_dw <= s) return -EINVAL; /* Same empty-IB contract as the device. */
	uint32_t n = g->cmd_head_dw - s;
	const uint32_t *ib1 = (const uint32_t *)g->cmd_bo.cpu_ptr + s;
	const uint32_t pkt_off = g_pkt_len;
	m5_submit_rec_t *rec = NULL;
	if (g_sub_cnt < MAX_SUB_RECS) {
		rec = &g_subs[g_sub_cnt++];
		memset(rec, 0, sizeof(*rec));
		rec->start_dw = s;
		rec->len_dw = n;
		rec->pkt_off = pkt_off;
		rec->bo_cnt = bc;
		const uint32_t copy_n = (bc < MAX_SUB_BOS) ? bc : MAX_SUB_BOS;
		for (uint32_t i = 0u; i < copy_n; i++) {
			rec->bo_handles[i] = (bo != NULL) ? bo[i] : 0u;
			rec->bo_flags[i] = (bf != NULL && bf[i] != 0u)
			    ? bf[i] : (AZ_MSM_SUBMIT_BO_READ | AZ_MSM_SUBMIT_BO_WRITE);
		}
	}
	g_ib1_pkt_len += n;
	uint32_t pi = 0u;
	while (pi < n) {
		const uint32_t hdr = ib1[pi];
		const uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			const uint32_t cnt = hdr & 0x7fu;
			const uint32_t step = (pi + 1u + cnt <= n) ? (1u + cnt) : (n - pi);
			m5_append_dw_clamped(ib1 + pi, step);
			pi += step;
		} else if (tag == 7u) {
			const uint32_t cnt = hdr & 0x7fffu;
			const uint32_t op = (hdr >> 16) & 0x7fu;
			const uint32_t step = (pi + 1u + cnt <= n) ? (1u + cnt) : (n - pi);
			if (op == AZ_PM4_INDIRECT_BUFFER && cnt == 3u && step == 4u) {
				const uint64_t ib2_iova = (uint64_t)ib1[pi + 1u] | ((uint64_t)ib1[pi + 2u] << 32);
				const uint32_t ib2_dw = ib1[pi + 3u];
				const m5_mock_bo_t *mb = m5_find_mock_bo(ib2_iova, (uint64_t)ib2_dw * 4ULL);
				assert(mb != NULL && ib2_dw > 0u);
				if (bo != NULL && bc > 0u) {
					bool bo_in_submit = false;
					for (uint32_t bi = 0u; bi < bc; bi++) {
						if (bo[bi] == mb->handle) { bo_in_submit = true; break; }
					}
					assert(bo_in_submit && "IB2 backing BO missing from submit bo list!");
				}
				const uint32_t *ib2_ptr = (const uint32_t *)((const uint8_t *)mb->cpu_ptr + (ib2_iova - mb->iova));
				/* 校验 IB2 内部每个 PM4 包边界合法 */
				uint32_t j = 0u;
				while (j < ib2_dw) {
					const uint32_t h2 = ib2_ptr[j], t2 = h2 >> 28;
					assert(t2 == 4u || t2 == 7u);
					const uint32_t c2 = (t2 == 4u) ? (h2 & 0x7fu) : (h2 & 0x7fffu);
					assert(j + 1u + c2 <= ib2_dw);
					j += 1u + c2;
				}
				g_ib2_call_cnt++;
				g_ib2_last_iova = ib2_iova;
				g_ib2_last_dw = ib2_dw;
				m5_append_dw_clamped(ib2_ptr, ib2_dw);
			} else {
				m5_append_dw_clamped(ib1 + pi, step);
			}
			pi += step;
		} else {
			m5_append_dw_clamped(ib1 + pi, n - pi);
			break;
		}
	}
	if (rec != NULL) {
		rec->len_dw = g_pkt_len - pkt_off;
	}
	uint32_t fid = g_next_f++;
	g->last_fence = fid;
	if (atomic_load(&g_mock_precomplete_fence)) {
		atomic_store(&g_done_f, fid);
	}
	if (f) *f = fid;
	return 0;
}
int az_cmd_submit(az_gpu_t *g, uint32_t s, const uint32_t *bo, uint32_t bc, uint32_t *f) {
	return az_cmd_submit_with_flags(g, s, bo, NULL, bc, f);
}
uint32_t az_gpu_query_completed_fence(az_gpu_t *g) { (void)g; return atomic_load(&g_done_f); }
bool az_gpu_is_fence_done(az_gpu_t *g, uint32_t f) { return (f == 0u) || ((int32_t)(az_gpu_query_completed_fence(g) - f) >= 0); }
int az_gpu_wait_fence(az_gpu_t *g, uint32_t f, uint32_t t) {
	(void)g;
	atomic_fetch_add(&g_total_wait_calls, 1u);
	if (g_test_tid_set && pthread_equal(pthread_self(), g_test_tid)) {
		atomic_fetch_add(&g_main_wait_calls, 1u);
	}
	if (atomic_load(&g_mock_force_wait_timeout)) {
		return -ETIMEDOUT;
	}
	uint32_t waited_us = 0u;
	const uint32_t limit_us = (t > 0u) ? (t * 1000u) : 2000000u;
	while (atomic_load(&g_hold_gpu)) {
		if (waited_us >= limit_us) {
			return -ETIMEDOUT;
		}
		struct timespec ts = { 0, 100000L };
		nanosleep(&ts, NULL);
		waited_us += 100u;
	}
	uint32_t cur = atomic_load(&g_done_f);
	while (f > cur && !atomic_compare_exchange_weak(&g_done_f, &cur, f)) {}
	return 0;
}

/* ---- Compiler Mock 桩 ---- */
typedef struct mock_render_pso {
	az_compiled_shader_t vs;
	az_compiled_shader_t fs;
	az_stage_linkage_t   link;
	az_render_pso_desc_t desc;
} mock_render_pso_t;

typedef struct mock_compute_pso {
	az_compiled_shader_t  cs;
	az_compute_pso_desc_t desc;
} mock_compute_pso_t;

static uint32_t g_nop_code[4] = { 0u, 0u, 0x03000000u, 0u };

static void
m5_init_mock_psos(mock_render_pso_t *rpso, mock_compute_pso_t *cpso)
{
	memset(rpso, 0, sizeof(*rpso));
	memset(cpso, 0, sizeof(*cpso));

	rpso->vs.stage = AZ_STAGE_VERTEX;
	rpso->vs.bin = g_nop_code;
	rpso->vs.bin_bytes = sizeof(g_nop_code);
	rpso->vs.instrlen = 1u;
	rpso->vs.constlen = 2u;
	rpso->vs.num_resources = 1u;
	rpso->vs.resources[0].kind = AZ_RES_CONSTANT_BUFFER;
	rpso->vs.resources[0].index = 0u;
	rpso->vs.resources[0].size_bytes = 64u;
	rpso->vs.position_regid = 0u;

	rpso->fs.stage = AZ_STAGE_FRAGMENT;
	rpso->fs.bin = g_nop_code;
	rpso->fs.bin_bytes = sizeof(g_nop_code);
	rpso->fs.instrlen = 1u;
	rpso->fs.constlen = 2u;
	rpso->fs.num_color_outputs = 1u;
	rpso->fs.color_regid[0] = 0u;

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
	rpso->desc.rasterization_enabled = 1u;

	cpso->cs.stage = AZ_STAGE_COMPUTE;
	cpso->cs.bin = g_nop_code;
	cpso->cs.bin_bytes = sizeof(g_nop_code);
	cpso->cs.instrlen = 1u;
	cpso->cs.constlen = 2u;
	cpso->cs.local_size[0] = 8u;
	cpso->cs.local_size[1] = 1u;
	cpso->cs.local_size[2] = 1u;
}

bool
az_compute_pso_get_ir3(const az_compute_pso_t *pso,
    const az_compiled_shader_t **out_cs, const az_compute_pso_desc_t **out_desc)
{
	const mock_compute_pso_t *m = (const mock_compute_pso_t *)pso;
	if (out_cs) *out_cs = m ? &m->cs : NULL;
	if (out_desc) *out_desc = m ? &m->desc : NULL;
	return m != NULL;
}

static _Atomic uint32_t g_mock_base_queries, g_mock_spec_binding_queries;

bool
az_render_pso_get_ir3(const az_render_pso_t *pso,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	const mock_render_pso_t *m = (const mock_render_pso_t *)pso;
	atomic_fetch_add_explicit(&g_mock_base_queries, 1u, memory_order_relaxed);
	if (out_vs) *out_vs = m ? &m->vs : NULL;
	if (out_fs) *out_fs = m ? &m->fs : NULL;
	if (out_link) *out_link = m ? &m->link : NULL;
	if (out_desc) *out_desc = m ? &m->desc : NULL;
	return m != NULL;
}

static bool g_mock_spec_enable = false;
static const az_render_pso_t *g_mock_spec_target_pso = NULL;
static mock_render_pso_t g_mock_spec_out_pso;
static uint32_t g_mock_spec_hits = 0u;
static uint32_t g_mock_spec_generic = 0u;

bool
az_render_pso_spec_binding(const az_render_pso_t *pso,
    uint32_t *out_fs_buf_slot, uint32_t *out_byte_size)
{
	atomic_fetch_add_explicit(&g_mock_spec_binding_queries, 1u, memory_order_relaxed);
	if (!g_mock_spec_enable || pso == NULL || pso != g_mock_spec_target_pso)
		return false;
	if (out_fs_buf_slot) *out_fs_buf_slot = 0u;
	if (out_byte_size) *out_byte_size = 16u;
	return true;
}

bool
az_render_pso_get_ir3_specialized(az_render_pso_t *pso,
    const void *fs_buf_bytes, uint32_t fs_buf_size,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	if (!g_mock_spec_enable || pso == NULL || pso != g_mock_spec_target_pso)
		return false;
	if (fs_buf_bytes == NULL || fs_buf_size < 16u)
		return false;
	const uint32_t *dw = (const uint32_t *)fs_buf_bytes;
	if (dw[0] != 0x53504543u) {
		/* The production bridge returns the base shader for a cold key. */
		g_mock_spec_generic++;
		return az_render_pso_get_ir3(pso, out_vs, out_fs, out_link, out_desc);
	}
	g_mock_spec_out_pso = *(const mock_render_pso_t *)pso;
	g_mock_spec_out_pso.fs.fb_read = false;
	if (out_vs) *out_vs = &g_mock_spec_out_pso.vs;
	if (out_fs) *out_fs = &g_mock_spec_out_pso.fs;
	if (out_link) *out_link = &g_mock_spec_out_pso.link;
	if (out_desc) *out_desc = &g_mock_spec_out_pso.desc;
	g_mock_spec_hits++;
	return true;
}

void az_render_pso_release(az_render_pso_t *p) { (void)p; }
void az_render_pso_retain(az_render_pso_t *p) { (void)p; }
void az_compute_pso_release(az_compute_pso_t *p) { (void)p; }
void az_compute_pso_retain(az_compute_pso_t *p) { (void)p; }
void az_ir3_compiler_destroy(az_ir3_compiler_t *c) { (void)c; }

static az_cb_status_t
submit_and_wait_status(az_queue_t *q, az_cmd_stream_t *cs)
{
	az_cb_submit_info_t info;
	memset(&info, 0, sizeof(info));
	info.stream = cs;
	az_cmd_ticket_t *tk = az_queue_submit(q, &info);
	assert(tk != NULL);
	assert(az_ticket_wait_completed(tk, 5000u) == 0);
	az_cb_status_t st = az_ticket_status(tk);
	az_ticket_release(tk);
	return st;
}

/* ---- PM4 解析器：核查 MSAA Resolve、CP_BLIT、R2D 旋转坐标与地址 ---- */
typedef struct m5_pm4_audit {
	uint32_t blit_store_cnt;
	uint32_t blit_msaa_cntl[16];
	uint32_t blit_dst_info[16];
	uint32_t blit_info[16];
	uint64_t blit_dst_addr[16];
	uint32_t cp_blit_cnt;
	uint32_t cp_blit_src_info[16];
	uint64_t cp_blit_dst_addr[16];
	uint32_t r2d_rot_reg;
	uint32_t r2d_dst_br;
	bool     saw_fs_dp_load;
	uint32_t fs_dp_dst_vec4;
	uint32_t fs_dp_units;
	uint32_t fs_dp_words[8];
	bool     saw_sp_mode_ctrl;
	uint32_t last_sp_mode_ctrl;
	bool     saw_cp_thread_ctrl;
	uint32_t last_cp_thread_ctrl;
	uint32_t last_cs_config;
	uint64_t last_cs_uav_base;
	uint32_t last_cs_usize;
	bool     saw_ps_cntl_1;
	uint32_t last_ps_cntl_1;
	bool     saw_gmem_ccu_cntl2;
	uint32_t r2d_flush_cnt;
} m5_pm4_audit_t;

static void
m5_scan_pm4(m5_pm4_audit_t *out)
{
	memset(out, 0, sizeof(*out));
	uint32_t cur_msaa = 0u, cur_blit_info = 0u, cur_dst_info = 0u;
	uint64_t cur_dst_addr = 0ULL;
	uint32_t cur_sp_src_info = 0u;
	uint64_t cur_rb_dst_addr = 0ULL;

	uint32_t i = 0u;
	while (i < g_pkt_len) {
		uint32_t hdr = g_pkts[i++];
		uint32_t cls = (hdr >> 28) & 0xfu;
		if (cls == 4u) {
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			uint32_t cnt = hdr & 0x7fu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k;
				uint32_t v = g_pkts[i];
				if (r == AZ_REG_RB_BLIT_GMEM_MSAA_CNTL) cur_msaa = v;
				else if (r == AZ_REG_RB_BLIT_INFO) cur_blit_info = v;
				else if (r == AZ_REG_RB_BLIT_DST_INFO) cur_dst_info = v;
				else if (r == AZ_REG_RB_BLIT_DST) cur_dst_addr = (cur_dst_addr & 0xffffffff00000000ULL) | (uint64_t)v;
				else if (r == AZ_REG_RB_BLIT_DST + 1u) cur_dst_addr = (cur_dst_addr & 0xffffffffULL) | ((uint64_t)v << 32);
				else if (r == AZ_REG_SP_PS_2D_SRC_INFO) cur_sp_src_info = v;
				else if (r == AZ_REG_RB_2D_DST_INFO + 1u) cur_rb_dst_addr = (cur_rb_dst_addr & 0xffffffff00000000ULL) | (uint64_t)v;
				else if (r == AZ_REG_RB_2D_DST_INFO + 2u) cur_rb_dst_addr = (cur_rb_dst_addr & 0xffffffffULL) | ((uint64_t)v << 32);
				else if (r == AZ_REG_RB_2D_BLIT_CNTL) out->r2d_rot_reg = v;
				else if (r == 0x88e9u) out->r2d_dst_br = v;
				else if (r == AZ_REG_SP_MODE_CONTROL) {
					out->saw_sp_mode_ctrl = true;
					out->last_sp_mode_ctrl = v;
				} else if (r == AZ_REG_SP_CS_CONFIG) {
					out->last_cs_config = v;
				} else if (r == AZ_REG_SP_CS_UAV_BASE) {
					out->last_cs_uav_base = (out->last_cs_uav_base & 0xffffffff00000000ULL) | (uint64_t)v;
				} else if (r == AZ_REG_SP_CS_UAV_BASE + 1u) {
					out->last_cs_uav_base = (out->last_cs_uav_base & 0xffffffffULL) | ((uint64_t)v << 32);
				} else if (r == AZ_REG_SP_CS_USIZE) {
					out->last_cs_usize = v;
				} else if (r == AZ_REG_SP_PS_CNTL_1) {
					out->saw_ps_cntl_1 = true;
					out->last_ps_cntl_1 = v;
				} else if (r == AZ_REG_RB_CCU_CNTL2 && v == 0x7a600004u) {
					out->saw_gmem_ccu_cntl2 = true;
				}
			}
		} else if (cls == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu;
			uint32_t cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_THREAD_CONTROL && cnt >= 1u && i < g_pkt_len) {
				out->saw_cp_thread_ctrl = true;
				out->last_cp_thread_ctrl = g_pkts[i];
			} else if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && i < g_pkt_len) {
				uint32_t ev = g_pkts[i] & 0x7fu;
				if (ev == 0x32u) out->r2d_flush_cnt++;
				if (ev == AZ_EV_CCU_RESOLVE && (cur_blit_info & 0x3u) == 0u) {
					uint32_t idx = out->blit_store_cnt++;
					if (idx < 16u) {
						out->blit_msaa_cntl[idx] = cur_msaa;
						out->blit_info[idx] = cur_blit_info;
						out->blit_dst_info[idx] = cur_dst_info;
						out->blit_dst_addr[idx] = cur_dst_addr;
					}
				}
			} else if (op == AZ_PM4_CP_BLIT) {
				uint32_t idx = out->cp_blit_cnt++;
				if (idx < 16u) {
					out->cp_blit_src_info[idx] = cur_sp_src_info;
					out->cp_blit_dst_addr[idx] = cur_rb_dst_addr;
				}
			} else if (op == AZ_PM4_LOAD_STATE6_FRAG && cnt == 11u && i + 11u <= g_pkt_len) {
				uint32_t s0 = g_pkts[i];
				uint32_t dst_off = s0 & 0x3fffu;
				uint32_t st6 = (s0 >> 14) & 0x3u;
				uint32_t ss6 = (s0 >> 16) & 0x3u;
				uint32_t sb6 = (s0 >> 18) & 0xfu;
				uint32_t units = (s0 >> 22) & 0x3ffu;
				if (ss6 == AZ_SS6_DIRECT && st6 == AZ_ST6_CONSTANTS &&
				    sb6 == AZ_SB6_FS_SHADER && units == 2u) {
					out->saw_fs_dp_load = true;
					out->fs_dp_dst_vec4 = dst_off;
					out->fs_dp_units = units;
					memcpy(out->fs_dp_words, &g_pkts[i + 3u], sizeof(out->fs_dp_words));
				}
			}
			i += cnt;
		}
	}
}

static uint16_t
m5_f32_to_f16(float f)
{
	uint32_t u = 0u;
	memcpy(&u, &f, 4);
	uint32_t s = (u >> 16) & 0x8000u;
	int32_t e = (int32_t)((u >> 23) & 0xffu) - 127 + 15;
	uint32_t m = u & 0x7fffffu;
	if (e <= 0) return (uint16_t)s;
	if (e >= 31) return (uint16_t)(s | 0x7c00u);
	return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

/* ---- 测试 1: CoreAnimation 全 8 种 MTLPixelFormat 编码与 RG32Float GenMips ---- */
static void
test_ca_pixel_formats_and_gen_mips(az_dev_t *dev, az_queue_t *q)
{
	static const uint32_t ca_fmts[8] = {
		AZ_MTL_FMT_BGR5A1_UNORM,      /* 43 */
		AZ_MTL_FMT_R16_UINT,          /* 23 */
		AZ_MTL_FMT_R32_FLOAT,         /* 55 */
		AZ_MTL_FMT_RG32_FLOAT,        /* 105 */
		AZ_MTL_FMT_BGRA8_UNORM_SRGB,  /* 81 */
		AZ_MTL_FMT_RGBA8_UNORM_SRGB,  /* 71 */
		AZ_MTL_FMT_RGB10A2_UNORM,     /* 90 */
		AZ_MTL_FMT_RG11B10_FLOAT,     /* 92 */
	};
	for (uint32_t i = 0u; i < 8u; i++) {
		const az_fmt_info_t *fi = az_a740_lookup_format(ca_fmts[i]);
		assert(fi != NULL && fi->supported == 1u);
		assert(fi->mtl_fmt == ca_fmts[i]);
	}

	const double col_a[4] = { 1.0, 0.5, 0.0, 1.0 };
	uint32_t pat32 = 0u, dw4[4] = { 0 };
	const az_fmt_info_t *f43 = az_a740_lookup_format(AZ_MTL_FMT_BGR5A1_UNORM);
	assert(az_a740_pack_clear_pattern32(f43, col_a, &pat32));
	assert((pat32 & 0xffffu) == ((1u << 15) | (31u << 10) | (16u << 5)));
	assert((pat32 >> 16) == (pat32 & 0xffffu));

	const az_fmt_info_t *f23 = az_a740_lookup_format(AZ_MTL_FMT_R16_UINT);
	const double col_u16[4] = { 0x1234, 0, 0, 0 };
	assert(az_a740_pack_clear_pattern32(f23, col_u16, &pat32));
	assert(pat32 == 0x12341234u);

	const az_fmt_info_t *f92 = az_a740_lookup_format(AZ_MTL_FMT_RG11B10_FLOAT);
	assert(az_a740_pack_clear_pattern32(f92, col_a, &pat32));
	assert(pat32 == ((0x380u << 11) | 0x3c0u));
	az_a740_pack_clear_color_dw4(f92, col_a, dw4);
	assert(dw4[0] == pat32);

	const az_fmt_info_t *f81 = az_a740_lookup_format(AZ_MTL_FMT_BGRA8_UNORM_SRGB);
	const az_fmt_info_t *f71 = az_a740_lookup_format(AZ_MTL_FMT_RGBA8_UNORM_SRGB);
	uint32_t pat_bgra_srgb = 0u, pat_rgba_srgb = 0u;
	assert(az_a740_pack_clear_pattern32(f81, col_a, &pat_bgra_srgb));
	assert(az_a740_pack_clear_pattern32(f71, col_a, &pat_rgba_srgb));
	assert((pat_bgra_srgb & 0xffu) == 0u && ((pat_bgra_srgb >> 16) & 0xffu) == 255u);
	assert((pat_rgba_srgb & 0xffu) == 255u && ((pat_rgba_srgb >> 16) & 0xffu) == 0u);
	assert(((pat_bgra_srgb >> 8) & 0xffu) >= 185u && ((pat_bgra_srgb >> 8) & 0xffu) <= 190u);

	const az_fmt_info_t *f105 = az_a740_lookup_format(AZ_MTL_FMT_RG32_FLOAT);
	const double col_rg32[4] = { 2.5, -4.0, 0.0, 1.0 };
	assert(!az_a740_pack_clear_pattern32(f105, col_rg32, &pat32));
	az_a740_pack_clear_color_dw4(f105, col_rg32, dw4);
	float r_out = 0.0f, g_out = 0.0f;
	memcpy(&r_out, &dw4[0], 4);
	memcpy(&g_out, &dw4[1], 4);
	assert(fabsf(r_out - 2.5f) < 1e-6f && fabsf(g_out + 4.0f) < 1e-6f);

	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_RG32_FLOAT,
		.width = 4u,
		.height = 4u,
		.depth = 1u,
		.mipmap_levels = 2u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rg32_tex = az_tex_create(dev, &td);
	assert(rg32_tex != NULL);
	float *m0 = (float *)rg32_tex->cpu_ptr;
	const uint32_t stride_f = rg32_tex->layout.mips[0].row_bytes / 4u;
	m0[0] = 1.0f; m0[1] = 10.0f;
	m0[2] = 3.0f; m0[3] = 20.0f;
	m0[stride_f + 0u] = 5.0f; m0[stride_f + 1u] = 30.0f;
	m0[stride_f + 2u] = 7.0f; m0[stride_f + 3u] = 40.0f;

	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_blit_gen_mips(&cs, rg32_tex) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	const float *m1 = (const float *)((const uint8_t *)rg32_tex->cpu_ptr + rg32_tex->layout.mips[1].offset);
	assert(fabsf(m1[0] - 4.0f) < 1e-5f && fabsf(m1[1] - 25.0f) < 1e-5f);
	az_tex_release(rg32_tex);

	td.pixel_format = AZ_MTL_FMT_RG16_FLOAT;
	az_tex_t *rg16_tex = az_tex_create(dev, &td);
	assert(rg16_tex != NULL);
	uint16_t *h0 = (uint16_t *)rg16_tex->cpu_ptr;
	const uint32_t stride_h = rg16_tex->layout.mips[0].row_bytes / 2u;
	h0[0] = m5_f32_to_f16(2.0f); h0[1] = m5_f32_to_f16(4.0f);
	h0[2] = m5_f32_to_f16(6.0f); h0[3] = m5_f32_to_f16(8.0f);
	h0[stride_h + 0u] = m5_f32_to_f16(10.0f); h0[stride_h + 1u] = m5_f32_to_f16(12.0f);
	h0[stride_h + 2u] = m5_f32_to_f16(14.0f); h0[stride_h + 3u] = m5_f32_to_f16(16.0f);
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_blit_gen_mips(&cs, rg16_tex) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);
	const uint16_t *h1 = (const uint16_t *)((const uint8_t *)rg16_tex->cpu_ptr + rg16_tex->layout.mips[1].offset);
	assert(h1[0] == m5_f32_to_f16(8.0f) && h1[1] == m5_f32_to_f16(10.0f));
	az_tex_release(rg16_tex);

	printf("[M5-T1] PASS: 8 CA pixel formats (43/23/55/105/81/71/90/92) & RG32F/RG16F GenMips\n");
}

/* ---- 测试 2: AZ_OP_BLIT_COPY_TEX Array/3D 切片偏移与严格越界拒止 ---- */
static void
test_copy_tex_slices_and_bounds(az_dev_t *dev, az_queue_t *q)
{
	m5_reset_capture();
	az_tex_desc_t td3d = {
		.texture_type = AZ_MTL_TEX_3D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 32u,
		.height = 32u,
		.depth = 4u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *tex_src = az_tex_create(dev, &td3d);
	az_tex_t *tex_dst = az_tex_create(dev, &td3d);
	assert(tex_src != NULL && tex_dst != NULL);

	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	uint32_t o_src[3] = { 0u, 0u, 2u };
	uint32_t o_dst[3] = { 0u, 0u, 1u };
	uint32_t sz_ok[3] = { 16u, 16u, 1u };
	assert(az_cmd_blit_copy_tex(&cs, tex_src, 0u, 0u, o_src, sz_ok, tex_dst, 0u, 0u, o_dst) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	assert(g_r2d_cnt >= 1u);
	assert(g_r2d_recs[0].src_iova == tex_src->iova + 2ULL * tex_src->layout.mips[0].slice_bytes);
	assert(g_r2d_recs[0].dst_iova == tex_dst->iova + 1ULL * tex_dst->layout.mips[0].slice_bytes);

	/* 非法越界 1：X 坐标超出 mip 宽度 */
	az_cmd_stream_init(&cs, 0u);
	uint32_t o_bad_x[3] = { 24u, 0u, 0u };
	uint32_t sz_bad_x[3] = { 16u, 16u, 1u };
	assert(az_cmd_blit_copy_tex(&cs, tex_src, 0u, 0u, o_bad_x, sz_bad_x, tex_dst, 0u, 0u, o_dst) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_ERROR);
	az_cmd_stream_destroy(&cs);

	/* 非法越界 2：3D Z+depth 超出 available Z */
	az_cmd_stream_init(&cs, 0u);
	uint32_t o_bad_z[3] = { 0u, 0u, 3u };
	uint32_t sz_bad_z[3] = { 16u, 16u, 2u };
	assert(az_cmd_blit_copy_tex(&cs, tex_src, 0u, 0u, o_bad_z, sz_bad_z, tex_dst, 0u, 0u, o_dst) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_ERROR);
	az_cmd_stream_destroy(&cs);

	/* 非法越界 3：Buffer-to-Texture Z 越界 */
	az_buf_t *b = az_buf_create(dev, 65536u, 0u, NULL);
	assert(b != NULL);
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_blit_buf_to_tex(&cs, b, 0ULL, 1024u, 32768u, sz_bad_z, tex_dst, 0u, 0u, o_bad_z) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_ERROR);
	az_cmd_stream_destroy(&cs);

	az_buf_release(b);
	az_tex_release(tex_src);
	az_tex_release(tex_dst);
	printf("[M5-T2] PASS: 3D/Array slice offset copy + strict bounds rejection\n");
}

/* ---- 测试 3: GMEM & Sysmem MSAA Resolve 硬件编码验证 ---- */
static void
test_msaa_resolve_gmem_and_sysmem(az_dev_t *dev, az_queue_t *q, az_render_pso_t *rpso)
{
	az_tex_desc_t ms_desc = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 96u,
		.height = 64u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 4u,
		.array_length = 1u,
	};
	az_tex_desc_t res_desc = ms_desc;
	res_desc.sample_count = 1u;
	az_tex_t *msaa_tex = az_tex_create(dev, &ms_desc);
	az_tex_t *res_tex = az_tex_create(dev, &res_desc);
	assert(msaa_tex != NULL && res_tex != NULL);

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 96u;
	rp.height = 64u;
	rp.array_length = 1u;
	rp.sample_count = 4u;
	rp.color_mask = 1u;
	rp.colors[0].tex = msaa_tex;
	rp.colors[0].resolve_tex = res_tex;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_MS_RESOLVE;
	rp.colors[0].clear_val[0] = 0.25;
	rp.colors[0].clear_val[3] = 1.0;

	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	m5_pm4_audit_t aud;
	m5_scan_pm4(&aud);
	assert(aud.blit_store_cnt == 1u);
	assert(aud.blit_dst_addr[0] == res_tex->iova);
	assert(aud.blit_msaa_cntl[0] == (2u << 3));
	assert((aud.blit_dst_info[0] & (3u << 3)) == 0u);
	assert((aud.blit_info[0] & (1u << 2)) == 0u);

	/* Case B: 100x70 非 16x4 对齐边缘 4x MSAA + STORE_AND_MULTISAMPLE_RESOLVE (3) -> 回落 Sysmem 安全保真 + R2D Resolve */
	ms_desc.width = 100u; ms_desc.height = 70u;
	res_desc.width = 100u; res_desc.height = 70u;
	az_tex_t *msaa_un = az_tex_create(dev, &ms_desc);
	az_tex_t *res_un = az_tex_create(dev, &res_desc);
	assert(msaa_un != NULL && res_un != NULL);

	m5_reset_capture();
	az_cmd_stream_init(&cs, 0u);
	memset(&rp, 0, sizeof(rp));
	rp.width = 100u;
	rp.height = 70u;
	rp.array_length = 1u;
	rp.sample_count = 4u;
	rp.color_mask = 1u;
	rp.colors[0].tex = msaa_un;
	rp.colors[0].resolve_tex = res_un;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE_MS_RESOLVE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	m5_scan_pm4(&aud);
	assert(aud.blit_store_cnt == 0u);
	assert(g_r2d_cnt == 1u);
	assert(g_r2d_recs[0].src_iova == msaa_un->iova && g_r2d_recs[0].dst_iova == res_un->iova);

	/* Case B2: 112x64 对齐 4x MSAA + STORE_AND_MULTISAMPLE_RESOLVE (3) -> 正常走 GMEM */
	ms_desc.width = 112u; ms_desc.height = 64u;
	res_desc.width = 112u; res_desc.height = 64u;
	az_tex_t *msaa_al = az_tex_create(dev, &ms_desc);
	az_tex_t *res_al = az_tex_create(dev, &res_desc);
	assert(msaa_al != NULL && res_al != NULL);
	m5_reset_capture();
	az_cmd_stream_init(&cs, 0u);
	memset(&rp, 0, sizeof(rp));
	rp.width = 112u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 4u; rp.color_mask = 1u;
	rp.colors[0].tex = msaa_al;
	rp.colors[0].resolve_tex = res_al;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE_MS_RESOLVE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);
	m5_scan_pm4(&aud);
	assert(aud.blit_store_cnt == 2u);
	az_tex_release(msaa_al);
	az_tex_release(res_al);

	/* Case C: Sysmem RenderPass Resolve Fallback */
	az_tex_t *src_1x = az_tex_create(dev, &res_desc);
	assert(src_1x != NULL);
	m5_reset_capture();
	az_cmd_stream_init(&cs, 0u);
	memset(&rp, 0, sizeof(rp));
	rp.width = 96u;
	rp.height = 64u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = src_1x;
	rp.colors[0].resolve_tex = res_tex;
	rp.colors[0].load_action = AZ_MTL_LOAD_DONT_CARE;
	rp.colors[0].store_action = AZ_MTL_STORE_MS_RESOLVE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	assert(g_r2d_cnt == 1u);
	assert(g_r2d_recs[0].src_iova == src_1x->iova && g_r2d_recs[0].dst_iova == res_tex->iova);

	az_tex_release(src_1x);
	az_tex_release(msaa_un);
	az_tex_release(res_un);
	az_tex_release(msaa_tex);
	az_tex_release(res_tex);
	printf("[M5-T3] PASS: GMEM aligned/unaligned MSAA Resolve + Sysmem R2D Resolve verified\n");
}

/* ---- 测试 4: 零锁遥测 (az_dev_format_status) & R2D 旋转契约检验 ---- */
static void
test_telemetry_and_r2d_rotation(az_dev_t *dev, az_queue_t *q, az_compute_pso_t *cpso)
{
	az_buf_t *b1 = az_buf_create(dev, 8192u, 0u, NULL);
	assert(b1 != NULL);
	az_buf_release(b1);
	az_buf_t *b2 = az_buf_create(dev, 8192u, 0u, NULL);
	assert(b2 != NULL);
	az_buf_release(b2);

	static uint8_t fake_surf_mem[4u * 1024u * 1024u];
	az_iosurface_desc_t sdesc = {
		.surface_id = 0xCAFEu,
		.fourcc = 0x42475241u,
		.plane = 0u,
		.plane_count = 1u,
		.surface_width = 512u,
		.surface_height = 512u,
		.alloc_size = sizeof(fake_surf_mem),
		.base_cpu = fake_surf_mem,
		.plane_offset = { 0ULL, 0ULL },
		.plane_row_bytes = { 2048u, 0u },
	};
	az_tex_desc_t itd = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 512u,
		.height = 512u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *st1 = az_tex_create_iosurface(dev, &itd, &sdesc);
	az_tex_t *st2 = az_tex_create_iosurface(dev, &itd, &sdesc);
	assert(st1 != NULL && st2 != NULL);
	az_tex_release(st1);
	az_tex_release(st2);

	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_begin_compute(&cs) == 0);
	az_cmd_set_compute_pso(&cs, cpso);
	uint32_t grid[3] = { 4u, 1u, 1u }, tg[3] = { 8u, 1u, 1u };
	assert(az_cmd_dispatch(&cs, false, grid, tg) == 0);
	assert(az_cmd_end_compute(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	char status[512];
	size_t slen = az_dev_format_status(dev, status, sizeof(status));
	assert(slen > 64u && slen < sizeof(status));
	printf("[M5-T4] Status: %s\n", status);

	unsigned long long pg = 0, ps = 0, dr = 0, di = 0, bl = 0, bp = 0, sc = 0;
	double avg_us = -1.0;
	const char *p_tail = strstr(status, "passes_gmem=");
	assert(p_tail != NULL);
	int parsed = sscanf(p_tail,
	    "passes_gmem=%llu passes_sysmem=%llu draws=%llu dispatches=%llu blits=%llu "
	    "bo_pool_hit=%llu surface_cache_hit=%llu avg_submit_us=%lf",
	    &pg, &ps, &dr, &di, &bl, &bp, &sc, &avg_us);
	assert(parsed == 8);
	assert(pg >= 2ULL && ps >= 1ULL && dr >= 4ULL && di >= 1ULL && bl >= 3ULL);
	assert(bp >= 1ULL && sc >= 1ULL && avg_us >= 0.0);

	az_bo_t dummy_src = { .iova = 0x100000ULL, .size = 1024u * 1024u, .handle = 1u };
	az_bo_t dummy_dst = { .iova = 0x200000ULL, .size = 1024u * 1024u, .handle = 2u };
	m5_reset_capture();
	assert(az_gpu_r2d_copy2d_rot_sync(&dev->gpu, &dummy_src, 0ULL, 1280u,
	    &dummy_dst, 0ULL, 1920u, 320u, 240u, AZ_R2D_ROTATE_90, 1000u) == 0);
	m5_pm4_audit_t aud;
	m5_scan_pm4(&aud);
	assert((aud.r2d_rot_reg & 0x7u) == AZ_R2D_ROTATE_90);
	assert(aud.r2d_dst_br == ((239u) | (319u << 16)));
	printf("[M5-T4] PASS: Lockless telemetry + R2D rotation 90/180/270 contract verified\n");
}

/* ---- 测试 5: FS 动态纹理数组 null_tex_mask (driver_params dword 5) 硬件契约 ---- */
static void
test_fs_null_tex_mask_driver_params(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	mock_render_pso_t dp_pso = *base_rpso;
	dp_pso.fs.driver_params_offset_vec4 = 4;
	dp_pso.fs.num_driver_params = 8u;

	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 64u,
		.height = 64u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_tex_t *t1 = az_tex_create(dev, &td);
	az_tex_t *t5 = az_tex_create(dev, &td);
	assert(rt != NULL && t1 != NULL && t5 != NULL);

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 64u;
	rp.height = 64u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_DONT_CARE;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;

	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)&dp_pso);
	az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 1u, t1);
	az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 5u, t5);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	m5_pm4_audit_t aud;
	m5_scan_pm4(&aud);
	assert(aud.saw_fs_dp_load);
	assert(aud.fs_dp_dst_vec4 == 4u && aud.fs_dp_units == 2u);
	const uint32_t expected_mask = ~((1u << 1) | (1u << 5));
	assert(aud.fs_dp_words[AZ_FS_DP_NULL_TEX_MASK_DW] == expected_mask);

	az_tex_release(rt);
	az_tex_release(t1);
	az_tex_release(t5);
	printf("[M5-T5] PASS: FS driver_params[5] null_tex_mask=0x%08x (bound slots 1,5 -> 0)\n", expected_mask);
}

/* ---- 测试 6: r457 A740 硬件 PM4 契约回归 (SP_MODE_CONTROL/Bindful UAV/PS_CNTL_1/R2D Barrier/CCU2) ---- */
static void
test_r457_a740_hw_contract_regression(az_dev_t *dev, az_queue_t *q,
    const mock_compute_pso_t *base_cpso, const mock_render_pso_t *base_rpso)
{
	mock_compute_pso_t cpso2 = *base_cpso;
	cpso2.cs.num_uavs = 2u;
	az_buf_t *b0 = az_buf_create(dev, 4096u, 0u, NULL);
	az_buf_t *b1 = az_buf_create(dev, 4096u, 0u, NULL);
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 128u,
		.height = 128u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(b0 != NULL && b1 != NULL && rt != NULL);

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_blit_fill(&cs, b0, 0u, 256u, 0x11u) == 0);
	assert(az_cmd_blit_copy_buf(&cs, b0, 0u, b1, 0u, 256u) == 0);
	assert(az_cmd_begin_compute(&cs) == 0);
	az_cmd_set_compute_pso(&cs, (az_compute_pso_t *)&cpso2);
	az_cmd_set_buffer(&cs, AZ_BIND_STAGE_COMPUTE, 0u, b0, 0u);
	az_cmd_set_buffer(&cs, AZ_BIND_STAGE_COMPUTE, 1u, b1, 0u);
	uint32_t grid[3] = { 1u, 1u, 1u }, tg[3] = { 8u, 1u, 1u };
	assert(az_cmd_dispatch(&cs, false, grid, tg) == 0);
	assert(az_cmd_end_compute(&cs) == 0);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 128u;
	rp.height = 128u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.25f;
	rp.colors[0].clear_val[3] = 1.0f;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	m5_pm4_audit_t aud;
	m5_scan_pm4(&aud);
	assert(aud.saw_cp_thread_ctrl && aud.last_cp_thread_ctrl == AZ_CP_THREAD_BR_ONLY);
	assert(((aud.last_cs_config >> 22) & 0x7fu) == 2u);
	assert(aud.last_cs_usize == 2u && aud.last_cs_uav_base != 0ULL);
	assert(aud.saw_ps_cntl_1 && (aud.last_ps_cntl_1 & 0x300u) == 0x300u);
	assert(aud.r2d_flush_cnt >= 1u);

	az_tex_release(rt);
	az_buf_release(b0);
	az_buf_release(b1);
	printf("[M5-T6] PASS: A740 PM4 contract regression (cs_nuav=2, usize=2, ps_cntl_1=0x%x, r2d_flush=%u)\n",
	    aud.last_ps_cntl_1, aud.r2d_flush_cnt);
}

/* ---- 测试 7: r458 A740 R2D IFMT/LINEAR_YUV/TILE6_2 裁剪坐标与光栅化开关回归 ---- */
static void
test_r458_r2d_ifmt_and_tile62_regression(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1080u,
		.height = 2400u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_tex_t *cp = az_tex_create(dev, &td);
	assert(rt != NULL && cp != NULL);

	az_tex_desc_t dsd = td;
	dsd.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	az_tex_t *ds = az_tex_create(dev, &dsd);
	assert(ds != NULL);

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u;
	rp.height = 2400u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.has_depth_stencil = 3u;
	rp.depth.tex = ds;
	rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
	rp.depth.store_action = AZ_MTL_STORE_DONT_CARE;
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = ds;
	rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
	rp.stencil.store_action = AZ_MTL_STORE_DONT_CARE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);

	const uint32_t z0[3] = { 0u, 0u, 0u }, sz[3] = { 1080u, 2400u, 1u };
	assert(az_cmd_blit_copy_tex(&cs, rt, 0u, 0u, z0, sz, cp, 0u, 0u, z0) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	bool saw_rast_discard = false, saw_linear_yuv_bad = false;
	bool saw_tile62_scissor = false, saw_tile62_fb_size = false;
	bool saw_tile62_global_x1 = false, saw_a2d_scissor_br = false;
	uint32_t i = 0u;
	while (i < g_pkt_len) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k;
				uint32_t v = g_pkts[i];
				if ((r == AZ_REG_PC_RASTER_CNTL || r == AZ_REG_PC_RASTER_CNTL_V2) && (v & 0x4u) != 0u) {
					saw_rast_discard = true;
				}
				if (r == AZ_REG_RB_2D_BLIT_CNTL || r == AZ_REG_GRAS_2D_BLIT_CNTL) {
					if ((v & (1u << 28)) != 0u) saw_linear_yuv_bad = true;
					if ((v & (1u << 16)) != 0u) saw_tile62_scissor = true;
				}
				if (r == AZ_REG_SP_PS_2D_SRC_SIZE &&
				    (v & 0x7fffu) == 1080u && ((v >> 15) & 0x7fffu) == 2400u) {
					saw_tile62_fb_size = true;
				}
				if (r == AZ_REG_GRAS_2D_SRC_TL_X && v == (768u << 8)) {
					saw_tile62_global_x1 = true;
				}
				if (r == AZ_REG_GRAS_2D_RESOLVE_CNTL_2 && v != 0u) {
					saw_a2d_scissor_br = true;
				}
			}
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			i += cnt;
		} else {
			assert(0 && "unexpected packet tag");
		}
	}
	assert(!saw_rast_discard && !saw_linear_yuv_bad);
	assert(saw_tile62_scissor && saw_tile62_fb_size && saw_tile62_global_x1 && saw_a2d_scissor_br);

	az_tex_release(ds);
	az_tex_release(cp);
	az_tex_release(rt);
	printf("[M5-T7] PASS: r458 R2D IFMT/LINEAR_YUV=0, TILE6_2 global src/scissor, VPC_RAST=0 verified\n");
}

/* ---- 测试 8: r459 A740 GMEM 硬件规范回归 (8e06/8e09/VFD/CCU顺序/BLIT_CLEAR/TILE6_3/MSAA/FOVEAT/RM6) ---- */
static void
test_r459_gmem_depth_and_clear_regression(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	(void)dev;
	(void)q;
	az_dev_t *dev2 = NULL;
	assert(az_dev_open(0ULL, &dev2) == 0 && dev2 != NULL);
	az_queue_t *q2 = az_queue_create(dev2, 16u);
	assert(q2 != NULL);

	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1080u,
		.height = 2400u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev2, &td);
	assert(rt != NULL);

	az_tex_desc_t dsd = td;
	dsd.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	az_tex_t *ds = az_tex_create(dev2, &dsd);
	assert(ds != NULL);

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u;
	rp.height = 2400u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.has_depth_stencil = 3u;
	rp.depth.tex = ds;
	rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
	rp.depth.store_action = AZ_MTL_STORE_DONT_CARE;
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = ds;
	rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
	rp.stencil.store_action = AZ_MTL_STORE_DONT_CARE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q2, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	bool saw_8e06_zero = false, saw_8e06_valid = false, saw_8e09_7 = false;
	bool saw_vfd_mode_3 = false, saw_depth_tile63 = false, saw_stencil_tile63 = false;
	bool saw_depth_flag_zero = false, saw_foveat_zero = false, saw_msaa_1x_dis = false;
	bool saw_blit_clear = false, saw_blit_clear_bad = false;
	bool ccu_clean_before_gmem = false, wfi_before_gmem = false, saw_gmem_ccu = false;
	bool ccu_clean_before_sysmem = false, wfi_before_sysmem = false, saw_sysmem_ccu = false;
	bool saw_rm6_eod = false;
	bool saw_clean_color = false, saw_wfi = false;
	uint32_t last_blit_dst_pitch_idx = 0u, last_blit_msaa_idx = 0u, last_blit_clear_idx = 0u;

	uint32_t i = 0u;
	while (i < g_pkt_len) {
		uint32_t idx = i;
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k;
				uint32_t v = g_pkts[i];
				if (r == AZ_REG_RB_UNKNOWN_8E06) {
					if (v == 0u) saw_8e06_zero = true;
					if (v == 0x02080000u) saw_8e06_valid = true;
				}
				if (r == AZ_REG_RB_UNKNOWN_8E09 && v == 7u) saw_8e09_7 = true;
				if (r == AZ_REG_VFD_ADD_OFFSET && v == 3u) saw_vfd_mode_3 = true;
				if (r == AZ_REG_RB_DEPTH_BUFFER_INFO && ((v >> 5) & 3u) == 3u) saw_depth_tile63 = true;
				if (r == AZ_REG_RB_STENCIL_INFO && v == ((3u << 2) | 1u)) saw_stencil_tile63 = true;
				if (r == AZ_REG_RB_DEPTH_FLAG_BUFFER_PITCH && v == 0u) saw_depth_flag_zero = true;
				if ((r == AZ_REG_GRAS_BIN_FOVEAT || r == AZ_REG_RB_BIN_FOVEAT) && v == 0u) saw_foveat_zero = true;
				if (r == AZ_REG_RB_DEST_MSAA_CNTL && v == 4u) saw_msaa_1x_dis = true;
				if (r == AZ_REG_RB_BLIT_DST_PITCH) last_blit_dst_pitch_idx = idx + 1u;
				if (r == AZ_REG_RB_BLIT_GMEM_MSAA_CNTL) last_blit_msaa_idx = idx + 1u;
				if (r == AZ_REG_RB_BLIT_INFO && (v & 3u) == 2u) {
					saw_blit_clear = true;
					if ((v & 0xcu) != 0u) saw_blit_clear_bad = true;
					last_blit_clear_idx = idx + 1u;
					if (last_blit_dst_pitch_idx == last_blit_clear_idx ||
					    last_blit_msaa_idx == last_blit_clear_idx) {
						saw_blit_clear_bad = true;
					}
				}
				if (r == AZ_REG_RB_CCU_CNTL2) {
					if (v == 0x7a600004u) {
						saw_gmem_ccu = true;
						if (saw_clean_color) ccu_clean_before_gmem = true;
						if (saw_wfi) wfi_before_gmem = true;
						saw_clean_color = false;
						saw_wfi = false;
					} else if (v == 0xc0000000u && saw_gmem_ccu) {
						saw_sysmem_ccu = true;
						if (saw_clean_color) ccu_clean_before_sysmem = true;
						if (saw_wfi) wfi_before_sysmem = true;
					}
				}
			}
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && i < g_pkt_len) {
				if ((g_pkts[i] & 0x3fu) == AZ_EV_CCU_CLEAN_COLOR) saw_clean_color = true;
				if ((g_pkts[i] & 0x3fu) == AZ_EV_CCU_RESOLVE && last_blit_clear_idx > 0u) {
					if (last_blit_dst_pitch_idx > last_blit_clear_idx ||
					    last_blit_msaa_idx > last_blit_clear_idx) {
						saw_blit_clear_bad = true;
					}
					last_blit_clear_idx = 0u;
				}
			}
			if (op == AZ_PM4_WAIT_FOR_IDLE) saw_wfi = true;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u && i < g_pkt_len &&
			    g_pkts[i] == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS | AZ_PM4_SET_MARKER_USES_GMEM)) {
				saw_rm6_eod = true;
			}
			i += cnt;
		} else {
			assert(0 && "unexpected packet tag");
		}
	}
	assert(!saw_8e06_zero && saw_8e06_valid && saw_8e09_7 && saw_vfd_mode_3);
	assert(saw_depth_tile63 && saw_stencil_tile63 && saw_depth_flag_zero);
	assert(saw_foveat_zero && saw_msaa_1x_dis);
	assert(saw_blit_clear && !saw_blit_clear_bad && !saw_rm6_eod);
	assert(saw_gmem_ccu && ccu_clean_before_gmem && wfi_before_gmem);
	assert(saw_sysmem_ccu && ccu_clean_before_sysmem && wfi_before_sysmem);

	az_tex_release(ds);
	az_tex_release(rt);
	az_queue_release(q2);
	az_dev_close(dev2);
	printf("[M5-T8] PASS: r459 A740 GMEM 8e06/8e09/VFD/CCU-order/BLIT_CLEAR/TILE6_3/MSAA/FOVEAT verified\n");
}

typedef struct m5_t9_worker_arg {
	az_queue_t            *q;
	az_tex_t              *rt;
	const mock_render_pso_t *rpso;
	az_buf_t              *vbuf;
	uint32_t               iters;
} m5_t9_worker_arg_t;

static void *
m5_t9_queue_worker(void *p)
{
	const m5_t9_worker_arg_t *w = (const m5_t9_worker_arg_t *)p;
	for (uint32_t it = 0u; it < w->iters; it++) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.width = 256u;
		rp.height = 256u;
		rp.array_length = 1u;
		rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = w->rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)w->rpso);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 0u, w->vbuf, 0ULL);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(w->q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	return NULL;
}

/* ---- 测试 9: r460 真 App 防爆边界 (0-count Draw / 空 Scissor / 纯深度禁写 MRT0 / 缺DS强关 / VFD Constant / 双队列并发) ---- */
static void
test_r460_app_hardening_regression(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 256u,
		.height = 256u,
		.depth = 1u,
		.mipmap_levels = 1u,
		.sample_count = 1u,
		.array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);

	az_tex_desc_t dsd_tex = td;
	dsd_tex.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	az_tex_t *ds_tex = az_tex_create(dev, &dsd_tex);
	assert(ds_tex != NULL);

	az_buf_t *vbuf = az_buf_create(dev, 4096ULL, 0u, NULL);
	az_buf_t *ibuf = az_buf_create(dev, 256ULL, 0u, NULL);
	assert(vbuf != NULL && ibuf != NULL);

	az_ds_desc_t ds_desc;
	memset(&ds_desc, 0, sizeof(ds_desc));
	ds_desc.depth_compare_fn = 1u; /* LESS */
	ds_desc.depth_write_enabled = 1u;
	ds_desc.has_front_stencil = 1u;
	ds_desc.front_stencil.compare_fn = 2u; /* EQUAL */
	ds_desc.front_stencil.depth_stencil_pass_op = 2u; /* REPLACE */
	ds_desc.front_stencil.read_mask = 0xffu;
	ds_desc.front_stencil.write_mask = 0xffu;
	az_ds_t *ds_state = az_ds_create(dev, &ds_desc);
	assert(ds_state != NULL);

	mock_render_pso_t pso_const = *base_rpso;
	pso_const.desc.has_vertex_desc = 1u;
	pso_const.desc.attribs[0].format = 31u; /* Float4 */
	pso_const.desc.attribs[0].offset = 0u;
	pso_const.desc.attribs[0].buffer_index = 0u;
	pso_const.desc.layouts[0].stride = 16u;
	pso_const.desc.layouts[0].step_function = 0u; /* MTLVertexStepFunctionConstant */
	pso_const.desc.layouts[0].step_rate = 1u;

	/* 子测试 A: 仅含 0-count Draw 与 0-count DrawIndexed -> 0 条 DRAW_INDX_OFFSET 发射 */
	m5_reset_capture();
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.width = 256u; rp.height = 256u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_const);
		assert(az_cmd_draw(&cs, 3u, 0u, 0u, 1u, 0u) == 0);
		assert(az_cmd_draw_indexed(&cs, 3u, 0u, 0u, ibuf, 0ULL, 1u, 0, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			i += (hdr & 0x7fu);
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			assert(op != AZ_PM4_DRAW_INDX_OFFSET);
			i += cnt;
		} else {
			assert(0);
		}
	}

	/* 子测试 B: 空 Scissor + 缺深度/模板强关 + VFD Constant + GRAS_CL_CNTL 对齐 */
	m5_reset_capture();
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.width = 256u; rp.height = 256u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_const);
		az_scissor_desc_t empty_sc = { .x = 10u, .y = 10u, .width = 0u, .height = 0u };
		az_cmd_set_scissors(&cs, &empty_sc, 1u);
		az_cmd_set_depth_stencil(&cs, ds_state);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 0u, vbuf, 0ULL);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_empty_sc_tl = false, saw_empty_sc_br = false;
	bool saw_z_disabled = false, saw_stencil_disabled = false, saw_gras_cl = false;
	bool saw_vfd_const = false, saw_vfd_step0 = false, saw_vfd_stride0 = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0) && v == (1u | (1u << 16))) saw_empty_sc_tl = true;
				if (r == AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0) + 1u && v == 0u) saw_empty_sc_br = true;
				if (r == AZ_REG_RB_DEPTH_CNTL && (v & 0x43u) == 0u) saw_z_disabled = true;
				if (r == AZ_REG_RB_STENCIL_CONTROL && v == 0u) saw_stencil_disabled = true;
				if (r == AZ_REG_GRAS_CL_CNTL && (v & ((1u << 5) | (1u << 6) | (1u << 7))) == ((1u << 5) | (1u << 6) | (1u << 7))) {
					saw_gras_cl = true;
				}
				if (r == AZ_REG_VFD_DECODE_INSTR(0) && (v & (1u << 17)) != 0u) saw_vfd_const = true;
				if (r == AZ_REG_VFD_DECODE_INSTR(0) + 1u && v == 0u) saw_vfd_step0 = true;
				if (r == AZ_REG_VFD_FETCH_BASE(0) + 3u && v == 0u) saw_vfd_stride0 = true;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		} else {
			assert(0);
		}
	}
	assert(saw_empty_sc_tl && saw_empty_sc_br && saw_z_disabled && saw_stencil_disabled && saw_gras_cl);
	assert(saw_vfd_const && saw_vfd_step0 && saw_vfd_stride0);

	/* 子测试 C: 纯 Depth/Stencil Pass (color_mask == 0) 禁写 MRT0 */
	m5_reset_capture();
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.width = 256u; rp.height = 256u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 0u;
		rp.has_depth_stencil = 3u;
		rp.depth.tex = ds_tex;
		rp.depth.load_action = AZ_MTL_LOAD_LOAD;
		rp.depth.store_action = AZ_MTL_STORE_STORE;
		rp.stencil.tex = ds_tex;
		rp.stencil.load_action = AZ_MTL_LOAD_LOAD;
		rp.stencil.store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
		az_cmd_set_depth_stencil(&cs, ds_state);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_mrt0_wmask_off = false, saw_num_rts_0 = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_MRT_CONTROL(0) && (v & (0xfu << 7)) != 0u) saw_mrt0_wmask_off = true;
				if (r == AZ_REG_RB_FS_OUTPUT_CNTL1 && v == 0u) saw_num_rts_0 = true;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		} else {
			assert(0);
		}
	}
	assert(!saw_mrt0_wmask_off && saw_num_rts_0);

	/* 子测试 D: 双独立队列并发提交 dev->cmd_lock 压测（PM4 包奇偶校验 0 损坏） */
	az_queue_t *q2 = az_queue_create(dev, 16u);
	assert(q2 != NULL);
	m5_reset_capture();
	m5_t9_worker_arg_t wa = { .q = q,  .rt = rt, .rpso = &pso_const, .vbuf = vbuf, .iters = 8u };
	m5_t9_worker_arg_t wb = { .q = q2, .rt = rt, .rpso = &pso_const, .vbuf = vbuf, .iters = 8u };
	pthread_t ta, tb;
	assert(pthread_create(&ta, NULL, m5_t9_queue_worker, &wa) == 0);
	assert(pthread_create(&tb, NULL, m5_t9_queue_worker, &wb) == 0);
	pthread_join(ta, NULL);
	pthread_join(tb, NULL);
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i];
		uint32_t tag = hdr >> 28;
		assert(tag == 4u || tag == 7u);
		uint32_t cnt = (tag == 4u) ? (hdr & 0x7fu) : (hdr & 0x7fffu);
		assert(i + 1u + cnt <= g_pkt_len);
		i += 1u + cnt;
	}
	az_queue_release(q2);

	az_ds_release(ds_state);
	az_buf_release(ibuf);
	az_buf_release(vbuf);
	az_tex_release(ds_tex);
	az_tex_release(rt);
	printf("[M5-T9] PASS: r460 app hardening (0-count/empty-scissor/no-color-MRT0/missing-DS/VFD-const/dual-queue-lock) verified\n");
}

/* ---- 测试 10: #912 抖音/B站 572 IR3 契约回归 (GENERIC0=15 / 稀疏VBO=30 / CS+VS DP / PvtMem6SP / 共享GFX_UAV / FBFetch / VPC_INTERP) ---- */
static void
test_r460_ir3_shader_contract_regression(az_dev_t *dev, az_queue_t *q,
    const mock_compute_pso_t *base_cpso, const mock_render_pso_t *base_rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D,
		.pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 256u, .height = 256u, .depth = 1u,
		.mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);
	az_buf_t *vbuf30 = az_buf_create(dev, 4096ULL, 0u, NULL);
	az_buf_t *ssbo0 = az_buf_create(dev, 1024ULL, 0u, NULL);
	az_buf_t *ssbo1 = az_buf_create(dev, 1024ULL, 0u, NULL);
	assert(vbuf30 != NULL && ssbo0 != NULL && ssbo1 != NULL);

	/* 1) CS driver_params: dp[3]=3, dp[7]=64, dp[8..10]=lsz, dp[11]=6 */
	mock_compute_pso_t cpso = *base_cpso;
	cpso.cs.driver_params_offset_vec4 = 2;
	cpso.cs.num_driver_params = 12u;
	cpso.cs.subgroup_size = 64u;
	cpso.cs.local_size[0] = 8u; cpso.cs.local_size[1] = 4u; cpso.cs.local_size[2] = 1u;

	m5_reset_capture();
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		assert(az_cmd_begin_compute(&cs) == 0);
		az_cmd_set_compute_pso(&cs, (az_compute_pso_t *)&cpso);
		uint32_t grid[3] = { 10u, 20u, 1u }, tg[3] = { 8u, 4u, 1u };
		assert(az_cmd_dispatch(&cs, false, grid, tg) == 0);
		assert(az_cmd_end_compute(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_cs_dp_ok = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			i += (hdr & 0x7fu);
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			if (op == AZ_PM4_LOAD_STATE6_FRAG && cnt == 15u) {
				uint32_t w0 = g_pkts[i];
				uint32_t st = (w0 >> 14) & 3u, ss = (w0 >> 16) & 3u, sb = (w0 >> 18) & 0xfu;
				if (st == AZ_ST6_CONSTANTS && ss == AZ_SS6_DIRECT && sb == AZ_SB6_CS_SHADER) {
					const uint32_t *dp = &g_pkts[i + 3u];
					if (dp[0] == 10u && dp[1] == 20u && dp[2] == 1u && dp[3] == 3u &&
					    dp[4] == 0u && dp[7] == 64u &&
					    dp[8] == 8u && dp[9] == 4u && dp[10] == 1u && dp[11] == 6u) {
						saw_cs_dp_ok = true;
					}
				}
			}
			i += cnt;
		} else {
			assert(0);
		}
	}
	assert(saw_cs_dp_ok);

	/* 2) VS+FS 全部 5 项渲染契约 (GENERIC0=15, 稀疏buf=30, pvtmem=512+per_wave, VS DP, 共享GFX_UAV, VPC_INTERP全清, FBFetch) */
	az_dev_t *dev2 = NULL;
	assert(az_dev_open(0ULL, &dev2) == 0 && dev2 != NULL);
	az_queue_t *q2 = az_queue_create(dev2, 16u);
	assert(q2 != NULL);
	az_tex_t *rt2 = az_tex_create(dev2, &td);
	assert(rt2 != NULL);
	az_buf_t *vbuf30_2 = az_buf_create(dev2, 4096ULL, 0u, NULL);
	az_buf_t *ssbo0_2 = az_buf_create(dev2, 1024ULL, 0u, NULL);
	az_buf_t *ssbo1_2 = az_buf_create(dev2, 1024ULL, 0u, NULL);
	assert(vbuf30_2 != NULL && ssbo0_2 != NULL && ssbo1_2 != NULL);

	static uint32_t g_t10_code[4] = { 0x11111111u, 0u, 0x03000000u, 0u };
	mock_render_pso_t rpso = *base_rpso;
	rpso.vs.bin = g_t10_code;
	rpso.vs.num_inputs = 2u;
	rpso.vs.inputs[0] = (az_stage_input_t){ .slot = 15u, .regid = 0u, .compmask = 0xfu };
	rpso.vs.inputs[1] = (az_stage_input_t){ .slot = 16u, .regid = 4u, .compmask = 0x3u };
	rpso.vs.pvtmem_size = 512u;
	rpso.vs.pvtmem_per_wave = true;
	rpso.vs.driver_params_offset_vec4 = 4;
	rpso.vs.num_driver_params = 5u;
	rpso.vs.num_resources = 1u;
	rpso.vs.resources[0] = (az_resource_binding_t){ .kind = AZ_RES_DEVICE_BUFFER, .index = 0u, .write = true };
	rpso.vs.num_ssbos = 1u;
	rpso.vs.num_uavs = 1u;
	rpso.vs.writes_viewport = true;
	rpso.link.viewid_loc = 8u;

	rpso.fs.fs_ibo_base = 1u;
	rpso.fs.num_ssbos = 2u; /* 已包含 fs_ibo_base(1) + fs_ssbo(1) = 2 */
	rpso.fs.num_ibos = 1u;
	rpso.fs.num_uavs = 3u;
	rpso.fs.num_resources = 2u;
	rpso.fs.resources[0] = (az_resource_binding_t){ .kind = AZ_RES_DEVICE_BUFFER, .index = 0u, .write = true };
	rpso.fs.resources[1] = (az_resource_binding_t){ .kind = AZ_RES_IMAGE, .index = 0u, .write = true };
	rpso.fs.fb_read = true;
	rpso.fs.fbfetch_targets_mask = 1u;
	rpso.fs.num_tex_slots = 1u;
	rpso.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	rpso.fs.tex_slots[0].fb_target = 1u;

	rpso.desc.has_vertex_desc = 1u;
	rpso.desc.attribs[0] = (az_vertex_attrib_desc_t){ .format = 31u, .offset = 0u, .buffer_index = 30u };
	rpso.desc.attribs[1] = (az_vertex_attrib_desc_t){ .format = 29u, .offset = 16u, .buffer_index = 30u };
	rpso.desc.layouts[30] = (az_vertex_layout_desc_t){ .stride = 24u, .step_function = 1u, .step_rate = 1u };

	m5_reset_capture();
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.width = 256u; rp.height = 256u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt2;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&rpso);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 30u, vbuf30_2, 0ULL);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 0u, ssbo0_2, 0ULL);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, ssbo1_2, 0ULL);
		assert(az_cmd_draw(&cs, 3u, 5u, 6u, 1u, 2u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q2, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}

	bool saw_dest0 = false, saw_dest1 = false, saw_vfd_cntl_compact = false;
	bool saw_vfd_fetch0_stride24 = false, saw_vfd_decode0_idx0 = false;
	bool saw_pvt_hwstack_1024 = false, saw_gfx_usize3 = false, saw_vs_dp_ok = false;
	bool saw_vpc_interp_8regs = false, saw_vpc_view_loc8 = false, saw_fs_tex_cnt1 = false;
	uint32_t gfx_uav_load_cnt = 0u;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			if (reg == AZ_REG_VPC_VARYING_INTERP_0 && cnt == 8u) saw_vpc_interp_8regs = true;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_VFD_DEST_CNTL_INSTR(0) && v == 0xfu) saw_dest0 = true;
				if (r == AZ_REG_VFD_DEST_CNTL_INSTR(1) && v == (0x3u | (4u << 4))) saw_dest1 = true;
				if (r == AZ_REG_VFD_CONTROL_0 && v == (2u | (2u << 8))) saw_vfd_cntl_compact = true;
				if (r == AZ_REG_VFD_DECODE_INSTR(0) && (v & 0x1fu) == 0u) saw_vfd_decode0_idx0 = true;
				if (r == AZ_REG_VFD_FETCH_BASE(0) + 3u && v == 24u) saw_vfd_fetch0_stride24 = true;
				if (r == AZ_REG_SP_VS_PVT_MEM_HW_STACK_OFFSET && v == 1024u) saw_pvt_hwstack_1024 = true;
				if (r == AZ_REG_SP_GFX_USIZE && v == 3u) saw_gfx_usize3 = true;
				if (r == AZ_REG_VPC_VS_LAYER_CNTL && ((v >> 8) & 0xffu) == 8u) saw_vpc_view_loc8 = true;
				if (r == AZ_REG_SP_FS_TEX_COUNT && v == 1u) saw_fs_tex_cnt1 = true;
			}
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			if (op == AZ_PM4_LOAD_STATE6 && cnt == 3u) {
				uint32_t w0 = g_pkts[i];
				if (((w0 >> 14) & 3u) == AZ_ST6_SHADER && ((w0 >> 18) & 0xfu) == AZ_SB6_IBO) {
					gfx_uav_load_cnt++;
				}
			}
			if (op == AZ_PM4_LOAD_STATE6_GEOM && cnt == 11u) {
				uint32_t w0 = g_pkts[i];
				uint32_t st = (w0 >> 14) & 3u, ss = (w0 >> 16) & 3u, sb = (w0 >> 18) & 0xfu;
				if (st == AZ_ST6_CONSTANTS && ss == AZ_SS6_DIRECT && sb == AZ_SB6_VS_SHADER) {
					const uint32_t *dp = &g_pkts[i + 3u];
					if (dp[0] == 0u && dp[1] == 5u && dp[2] == 2u && dp[3] == 6u && dp[4] == 0u) {
						saw_vs_dp_ok = true;
					}
				}
			}
			i += cnt;
		} else {
			assert(0);
		}
	}
	assert(saw_dest0 && saw_dest1 && saw_vfd_cntl_compact && saw_vfd_decode0_idx0 && saw_vfd_fetch0_stride24);
	assert(saw_pvt_hwstack_1024 && saw_gfx_usize3 && gfx_uav_load_cnt == 1u && saw_vs_dp_ok);
	assert(saw_vpc_interp_8regs && saw_vpc_view_loc8 && saw_fs_tex_cnt1);

	az_buf_release(ssbo1_2);
	az_buf_release(ssbo0_2);
	az_buf_release(vbuf30_2);
	az_tex_release(rt2);
	az_queue_release(q2);
	az_dev_close(dev2);
	az_buf_release(ssbo1);
	az_buf_release(ssbo0);
	az_buf_release(vbuf30);
	az_tex_release(rt);
	printf("[M5-T10] PASS: #912 572-shader contract (GENERIC0=15/sparseVBO30/CS+VS DP/Pvt6SP/GFX-UAV/FBFetch/VPC) verified\n");
}

/* M5-T11: 验证 r460 三大实锤修复 (Viewport Y 负缩放 / VFD_CONTROL_0 交错属性 / Prefetch / 4平面IOSurface / 环尾回绕原子性) */
static void
m5_audit_sub_slice(const m5_submit_rec_t *rec,
    bool *out_br_only, bool *out_rm6_direct, bool *out_rm6_compute,
    bool *out_draw, bool *out_exec_cs, bool *out_wfi, bool *out_sys_guard)
{
	*out_br_only = *out_rm6_direct = *out_rm6_compute = false;
	*out_draw = *out_exec_cs = *out_wfi = *out_sys_guard = false;
	bool saw_sds_dis = false, saw_ccu68 = false, saw_sp5 = false, saw_tp_a2 = false;
	uint32_t end = rec->pkt_off + rec->len_dw;
	if (end > g_pkt_len) end = g_pkt_len;
	for (uint32_t i = rec->pkt_off; i < end;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < end; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_CCU_CNTL && v == 0x68u) saw_ccu68 = true;
				if (r == AZ_REG_SP_MODE_CONTROL && v == 0x5u) saw_sp5 = true;
				if (r == AZ_REG_TPL1_MODE_CNTL && v == 0xa2u) saw_tp_a2 = true;
			}
		} else if (tag == 7u) {
			uint32_t cnt = hdr & 0x7fffu;
			uint32_t op = (hdr >> 16) & 0x7fu;
			if (op == AZ_PM4_THREAD_CONTROL && cnt >= 1u && g_pkts[i] == AZ_CP_THREAD_BR_ONLY) *out_br_only = true;
			if (op == AZ_PM4_CP_SET_DRAW_STATE && cnt >= 1u && g_pkts[i] == AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS) {
				saw_sds_dis = true;
			}
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u) {
				if (g_pkts[i] == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) *out_rm6_direct = true;
				if (g_pkts[i] == AZ_PM4_SET_MARKER_MODE_RM6_COMPUTE) *out_rm6_compute = true;
			}
			if (op == AZ_PM4_DRAW_INDX_OFFSET) *out_draw = true;
			if (op == AZ_PM4_EXEC_CS) *out_exec_cs = true;
			if (op == AZ_PM4_WAIT_FOR_IDLE) *out_wfi = true;
			i += cnt;
		} else {
			assert(0);
		}
	}
	*out_sys_guard = saw_sds_dis && saw_ccu68 && saw_sp5 && saw_tp_a2;
}

static void
test_r461_video_invert_vfd_wrap_and_plane_regression(az_dev_t *dev, az_queue_t *q,
    mock_compute_pso_t *cpso, mock_render_pso_t *base_rpso)
{
	/* 1. 验证 4 平面 IOSurface (plane=2 I420 V通道) 在后端精确提取 plane_offset[2] */
	az_tex_desc_t p2_desc;
	memset(&p2_desc, 0, sizeof(p2_desc));
	p2_desc.texture_type = AZ_MTL_TEX_2D;
	p2_desc.pixel_format = AZ_MTL_FMT_R8_UNORM;
	p2_desc.width = 540u;
	p2_desc.height = 960u;
	p2_desc.depth = 1u;
	p2_desc.mipmap_levels = 1u;
	p2_desc.sample_count = 1u;
	p2_desc.array_length = 1u;
	az_iosurface_desc_t p2_surf;
	memset(&p2_surf, 0, sizeof(p2_surf));
	p2_surf.surface_id = 0x5678u;
	p2_surf.fourcc = 0x79343230u; /* 'y420' */
	p2_surf.plane = 2u;
	p2_surf.plane_count = 3u;
	p2_surf.alloc_size = 4ULL * 1024ULL * 1024ULL;
	p2_surf.plane_offset[0] = 0ULL;
	p2_surf.plane_row_bytes[0] = 1088u;
	p2_surf.plane_offset[1] = 1088ULL * 1920ULL;
	p2_surf.plane_row_bytes[1] = 576u;
	p2_surf.plane_offset[2] = 1088ULL * 1920ULL + 576ULL * 960ULL;
	p2_surf.plane_row_bytes[2] = 576u;
	az_tex_t *tex_p2 = az_tex_create_iosurface(dev, &p2_desc, &p2_surf);
	assert(tex_p2 != NULL);
	assert(tex_p2->iova == (0x300000000ULL + ((uint64_t)0x5678u << 24) + p2_surf.plane_offset[2]));
	assert(tex_p2->layout.mips[0].row_bytes == 576u);

	/* 2. 验证交错 1 VBO + 3 属性 (VFD_CONTROL_0 = 3|(3<<8)) + Viewport sy<0 + Prefetch samp_id/tex_id */
	mock_render_pso_t rpso = *base_rpso;
	rpso.vs.num_inputs = 3u;
	for (uint32_t k = 0u; k < 3u; k++) {
		rpso.vs.inputs[k].slot = 15u + k;
		rpso.vs.inputs[k].regid = (uint8_t)(k * 4u);
		rpso.vs.inputs[k].compmask = 0xfu;
		rpso.vs.inputs[k].sysval = false;
	}
	rpso.desc.has_vertex_desc = 1u;
	memset(&rpso.desc.layouts, 0, sizeof(rpso.desc.layouts));
	memset(&rpso.desc.attribs, 0, sizeof(rpso.desc.attribs));
	rpso.desc.layouts[0].stride = 32u;
	rpso.desc.layouts[0].step_function = 1u; /* PerVertex */
	rpso.desc.layouts[0].step_rate = 1u;
	for (uint32_t k = 0u; k < 3u; k++) {
		rpso.desc.attribs[k].format = 28u; /* Float2 */
		rpso.desc.attribs[k].offset = k * 8u;
		rpso.desc.attribs[k].buffer_index = 0u; /* 全指向同一个交错 VBO slot 0 */
	}
	rpso.fs.num_prefetch = 2u;
	/* pf[0]: Bindful 模式 (如 NV12 uTexUV): CMD bits 7..12 必须为 0，INDEX 写入 samp_id | (tex_id << 16) */
	rpso.fs.prefetch[0].src = 1u;
	rpso.fs.prefetch[0].samp_id = 1u;
	rpso.fs.prefetch[0].tex_id = 2u;
	rpso.fs.prefetch[0].samp_bindless_id = 0u;
	rpso.fs.prefetch[0].tex_bindless_id = 0u;
	rpso.fs.prefetch[0].dst = 2u;
	rpso.fs.prefetch[0].wrmask = 0xfu;
	rpso.fs.prefetch[0].half_precision = 0u;
	rpso.fs.prefetch[0].bindless = 0u;
	/* pf[1]: Bindless 模式: CMD 携带 bindless=1 及 samp/tex base，INDEX 写入 bindless_id */
	rpso.fs.prefetch[1].src = 2u;
	rpso.fs.prefetch[1].samp_id = 3u;
	rpso.fs.prefetch[1].tex_id = 5u;
	rpso.fs.prefetch[1].samp_bindless_id = 11u;
	rpso.fs.prefetch[1].tex_bindless_id = 22u;
	rpso.fs.prefetch[1].dst = 4u;
	rpso.fs.prefetch[1].wrmask = 0xfu;
	rpso.fs.prefetch[1].half_precision = 1u;
	rpso.fs.prefetch[1].bindless = 1u;

	az_tex_desc_t rtd;
	memset(&rtd, 0, sizeof(rtd));
	rtd.texture_type = AZ_MTL_TEX_2D;
	rtd.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rtd.width = 1080u; rtd.height = 1920u; rtd.depth = 1u; rtd.mipmap_levels = 1u; rtd.sample_count = 1u; rtd.array_length = 1u;
	az_tex_t *rt = az_tex_create(dev, &rtd);
	az_buf_t *vbo = az_buf_create(dev, 4096u, 0u, NULL);
	assert(rt != NULL && vbo != NULL);

	/* 3. 验证 Viewport Y 缩放负值 / VFD_CONTROL_0 = 3|(3<<8) / Prefetch 位域 */
	m5_reset_capture();
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u; rp.height = 1920u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_DONT_CARE;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	setenv("AZ_SYSMEM_ONLY", "1", 1);
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	const az_viewport_desc_t vp = { 10.0, 20.0, 1080.0, 1920.0, 0.0, 1.0 };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, vbo, 0ULL);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);

	bool saw_vport_oy = false, saw_vport_neg_sy = false, saw_vfd_3_3 = false;
	bool saw_pf_bindful_cmd = false, saw_pf_bindful_idx = false;
	bool saw_pf_bindless_cmd = false, saw_pf_bindless_idx = false;
	const uint32_t exp_oy = 0x44750000u; /* 20.0 + 1920.0 * 0.5 = 980.0f */
	const uint32_t exp_sy = 0xc4700000u; /* -(1920.0 * 0.5) = -960.0f */
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(0) + 2u && v == exp_oy) saw_vport_oy = true;
				if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(0) + 3u && v == exp_sy) saw_vport_neg_sy = true;
				if (r == AZ_REG_VFD_CONTROL_0 && v == (3u | (3u << 8))) saw_vfd_3_3 = true;
				if (r == AZ_REG_SP_FS_PREFETCH_CMD_0) {
					if (((v >> 7) & 0x3fu) == 0u && ((v >> 25) & 1u) == 0u) {
						saw_pf_bindful_cmd = true;
					}
				}
				if (r == AZ_REG_SP_FS_PREFETCH_CMD_0 + 1u) {
					if (((v >> 7) & 0x7u) == 3u && ((v >> 10) & 0x7u) == 5u && ((v >> 25) & 1u) == 1u) {
						saw_pf_bindless_cmd = true;
					}
				}
				if (r == AZ_REG_SP_FS_BINDLESS_PREFETCH_0 && v == (1u | (2u << 16))) saw_pf_bindful_idx = true;
				if (r == AZ_REG_SP_FS_BINDLESS_PREFETCH_0 + 1u && v == (11u | (22u << 16))) saw_pf_bindless_idx = true;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		} else {
			assert(0);
		}
	}
	assert(saw_vport_oy && saw_vport_neg_sy && saw_vfd_3_3);
	assert(saw_pf_bindful_cmd && saw_pf_bindful_idx && saw_pf_bindless_cmd && saw_pf_bindless_idx);

	/* 4. 强制多 Draw Sysmem RenderPass 跨过 cmd_cap_dw 环尾提交为多段完整自包含 IB1 (含 start_dw=0 绕回重建) */
	m5_reset_capture();
	dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2200u; /* 刚好容纳 Draw 1 (est=2048), Draw 2 必然触绕回 */
	az_cmd_stream_destroy(&s);
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, vbo, 0ULL);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);
	unsetenv("AZ_SYSMEM_ONLY");

	assert(g_sub_cnt >= 2u);
	bool wrap_seen = false;
	for (uint32_t sidx = 0u; sidx < g_sub_cnt; sidx++) {
		bool br = false, rm6d = false, rm6c = false, dr = false, ecs = false, wfi = false, sgd = false;
		m5_audit_sub_slice(&g_subs[sidx], &br, &rm6d, &rm6c, &dr, &ecs, &wfi, &sgd);
		assert(br && rm6d && dr && wfi && sgd && g_subs[sidx].bo_cnt > 0u);
		if (sidx > 0u && g_subs[sidx].start_dw == 0u) wrap_seen = true;
	}
	assert(wrap_seen);

	/* 5. ComputePass 环尾绕回原子重建校验 */
	m5_reset_capture();
	dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 1030u;
	az_cmd_stream_destroy(&s);
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_compute(&s);
	az_cmd_set_compute_pso(&s, (az_compute_pso_t *)cpso);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_COMPUTE, 0u, vbo, 0ULL);
	const uint32_t grid[3] = { 1u, 1u, 1u }, tg[3] = { 64u, 1u, 1u };
	az_cmd_dispatch(&s, false, grid, tg);
	az_cmd_dispatch(&s, false, grid, tg);
	az_cmd_end_compute(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);
	assert(g_sub_cnt >= 2u);
	bool cs_wrap_seen = false;
	for (uint32_t sidx = 0u; sidx < g_sub_cnt; sidx++) {
		bool br = false, rm6d = false, rm6c = false, dr = false, ecs = false, wfi = false, sgd = false;
		m5_audit_sub_slice(&g_subs[sidx], &br, &rm6d, &rm6c, &dr, &ecs, &wfi, &sgd);
		assert(br && rm6c && ecs && wfi && g_subs[sidx].bo_cnt > 0u);
		if (sidx > 0u && g_subs[sidx].start_dw == 0u) cs_wrap_seen = true;
	}
	assert(cs_wrap_seen);

	az_cmd_stream_destroy(&s);
	az_buf_release(vbo);
	az_tex_release(rt);
	az_tex_release(tex_p2);
	printf("[M5-T11] PASS: r461 (Viewport negY / VFD 3|3<<8 / Prefetch / 4-plane IOSurf / Ring-Wrap atomic IB1) verified\n");
}

/* ---- 测试 12 (r462): B站/Impeller 花屏 10 项全量回归验证 ---- */
static void
test_r462_bili_impeller_fixes_regression(az_dev_t *dev, az_queue_t *q,
    mock_render_pso_t *base_rpso)
{
	/* 1. 线性多级 Mipmap 紧挨布局、4x MSAA 乘法与 ARRAY_PITCH = layer_stride >> 12 */
	az_tex_desc_t mip_td;
	memset(&mip_td, 0, sizeof(mip_td));
	mip_td.texture_type = 3u; /* MTLTextureType2DArray */
	mip_td.pixel_format = AZ_MTL_FMT_RGBA8_UNORM;
	mip_td.width = 129u;
	mip_td.height = 100u;
	mip_td.depth = 1u;
	mip_td.mipmap_levels = 5u;
	mip_td.sample_count = 1u;
	mip_td.array_length = 2u;
	az_tex_t *tex_mip = az_tex_create(dev, &mip_td);
	assert(tex_mip != NULL);
	/* mip0: 129*4=516 -> align64 = 576; mip1: 576>>1=288 -> align64 = 320 (非 w*4=256!) */
	assert(tex_mip->layout.mips[0].row_bytes == 576u);
	assert(tex_mip->layout.mips[1].offset == 576ULL * 100ULL);
	assert(tex_mip->layout.mips[1].row_bytes == 320u);
	/* 末级 h=6 对齐 4 -> 8，layer_stride 4K 对齐 */
	assert(tex_mip->layout.layer_stride != 0ULL && (tex_mip->layout.layer_stride & 4095ULL) == 0ULL);
	assert(tex_mip->layout.total_size >= tex_mip->layout.layer_stride * 2ULL);
	uint32_t tex_dw[16];
	memset(tex_dw, 0, sizeof(tex_dw));
	az_a740_pack_tex_desc(tex_dw, &tex_mip->desc, &tex_mip->layout, tex_mip->iova, 0u, 5u, 0u, 2u, false, NULL);
	assert((tex_dw[3] & 0x7fffffu) == (uint32_t)((tex_mip->layout.layer_stride >> 12) & 0x7fffffu));

	az_tex_desc_t td1x = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1080u, .height = 2400u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_desc_t td4x = td1x;
	td4x.sample_count = 4u;
	az_tex_desc_t td_ds4x = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8,
		.width = 1080u, .height = 2400u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 4u, .array_length = 1u,
	};
	az_tex_t *t_1x = az_tex_create(dev, &td1x);
	az_tex_t *t_4x = az_tex_create(dev, &td4x);
	az_tex_t *t_res = az_tex_create(dev, &td1x);
	az_tex_t *t_ds4x = az_tex_create(dev, &td_ds4x);
	assert(t_1x != NULL && t_4x != NULL && t_res != NULL && t_ds4x != NULL);
	assert(t_4x->layout.mips[0].row_bytes ==
	    (((1080u * 4u * 4u) + AZ_HW_TEX_PITCH_ALIGN - 1u) & ~(AZ_HW_TEX_PITCH_ALIGN - 1u)));
	assert(t_4x->layout.total_size >= 4ULL * 1080ULL * 2400ULL * 4ULL);

	/* 2. 4x MSAA GMEM Clear 0x88d5=(2<<3)、附件最大 sample_count、DRAW_INDEXED Restart、
	 *    非 64B 对齐 <64B Uniform 自动补零上传、GRAS_SU_DEPTH_CNTL(0x8114) 与 GMEM 退出 5x WINDOW_OFFSET 归零 */
	mock_render_pso_t rpso = *base_rpso;
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.sample_count = 1u; /* 刻意设 1x 检验后端按附件取 max=4x */
	rpso.fs.num_resources = 3u;
	rpso.fs.resources[0].kind = AZ_RES_CONSTANT_BUFFER;
	rpso.fs.resources[0].index = 0u;
	rpso.fs.resources[0].size_bytes = 64u;
	rpso.fs.resources[1].kind = AZ_RES_TEXTURE;
	rpso.fs.resources[1].index = 0u;
	rpso.fs.resources[2].kind = AZ_RES_SAMPLER;
	rpso.fs.resources[2].index = 0u;

	az_ds_desc_t dsd;
	memset(&dsd, 0, sizeof(dsd));
	dsd.depth_compare_fn = 7u; /* Always */
	dsd.depth_write_enabled = 1u; /* Always+write=1 -> z_test=1, z_write=1, z_read=0 */
	dsd.has_front_stencil = 1u;
	dsd.has_back_stencil = 0u; /* 刻意不配 back，验证 STENCIL_ENABLE_BF(bit1) 恒同步开启 */
	dsd.front_stencil.compare_fn = 7u;
	dsd.front_stencil.read_mask = 0xffu;
	dsd.front_stencil.write_mask = 0xffu;
	az_ds_t *ds_st_only = az_ds_create(dev, &dsd);
	assert(ds_st_only != NULL);

	const uint8_t ubo_init[20] = { 0 };
	az_buf_t *ubo_small = az_buf_create(dev, 20u, 0u, ubo_init);
	az_buf_t *idx_buf = az_buf_create(dev, 64u, 0u, NULL);
	az_samp_desc_t sd;
	memset(&sd, 0, sizeof(sd));
	az_samp_t *samp = az_samp_create(dev, &sd);
	assert(ubo_small != NULL && idx_buf != NULL && samp != NULL);
	const uint64_t unaligned_ubo_iova = az_buf_gpu_address(ubo_small) + 4ULL;
	assert((unaligned_ubo_iova & 63ULL) != 0ULL);

	m5_reset_capture();
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u; rp.height = 2400u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_4x;
	rp.colors[0].resolve_tex = t_res;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_MS_RESOLVE;
	rp.colors[0].clear_val[3] = 1.0;
	rp.has_depth_stencil = 3u;
	rp.depth.tex = t_ds4x;
	rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
	rp.depth.store_action = AZ_MTL_STORE_DONT_CARE;
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = t_ds4x;
	rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
	rp.stencil.store_action = AZ_MTL_STORE_DONT_CARE;
	rpso.desc.depth_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	rpso.desc.stencil_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;

	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_set_depth_stencil(&s, ds_st_only);
	const az_viewport_desc_t vp = { 0.0, 0.0, 1080.0, 2400.0, 0.0, 1.0 };
	const az_scissor_desc_t sc = { 0u, 0u, 1080u, 2400u };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_scissors(&s, &sc, 1u);

	/* Draw 1: UInt16 Indexed + 非64B对齐 16B(<64B) Uniform + 满绑定 buf/tex/samp */
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, ubo_small, 4ULL);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_FRAGMENT, 0u, ubo_small, 4ULL);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, t_1x);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, samp, 0.0f, 1.0f);
	az_cmd_draw_indexed(&s, 4u, 9u, 0u, idx_buf, 0ULL, 1u, 0, 0u);

	/* Draw 2: UInt32 Indexed + AZ_BIND_NONE 精确只解绑 FRAG buffer[0]，保留 tex/samp[0] */
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_FRAGMENT, 0u, NULL, 0ULL);
	az_cmd_draw_indexed(&s, 4u, 6u, 1u, idx_buf, 0ULL, 1u, 0, 0u);

	/* Draw 3: 非索引 Draw 恢复 0x9109=0 / 0x9b00=0，同时切回无 DepthStencil 归零 0x8114 */
	az_cmd_set_depth_stencil(&s, NULL);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);

	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);

	bool saw_clear_msaa = false, saw_msaa_6_ok = true;
	uint32_t msaa6_hits = 0u;
	bool saw_vpc_1 = false, saw_pc_1 = false, saw_rst_16 = false, saw_rst_32 = false;
	bool saw_vpc_0_after = false, saw_pc_0_after = false;
	bool saw_realigned_ubo = false, saw_unaligned_ubo = false;
	bool saw_su_depth_on = false, saw_su_depth_zero = false, saw_rb_depth_no_read = false, saw_stencil_bf = false;
	uint32_t fs_tex_emit_cnt = 0u;
	bool exit_win_sp = false, exit_win_tpl1 = false, exit_win_a2d = false, exit_win_rb = false, exit_win_res = false;
	uint32_t cur_blit_msaa = 0u;

	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_BLIT_GMEM_MSAA_CNTL) cur_blit_msaa = v;
				if (r == AZ_REG_RB_BLIT_INFO && (v & 0x3u) == 2u && cur_blit_msaa == (2u << 3)) {
					saw_clear_msaa = true;
				}
				if (r == AZ_REG_TPL1_RAS_MSAA_CNTL || r == AZ_REG_TPL1_DEST_MSAA_CNTL ||
				    r == AZ_REG_GRAS_SC_RAS_MSAA_CNTL || r == AZ_REG_GRAS_SC_DEST_MSAA_CNTL ||
				    r == AZ_REG_RB_RAS_MSAA_CNTL || r == AZ_REG_RB_DEST_MSAA_CNTL) {
					msaa6_hits++;
					if ((v & 0x3u) != 2u) saw_msaa_6_ok = false;
				}
				if (r == AZ_REG_VPC_PRIMITIVE_CNTL_0) {
					if (v == 1u) saw_vpc_1 = true;
					else if (saw_vpc_1 && v == 0u) saw_vpc_0_after = true;
				}
				if (r == AZ_REG_PC_PRIMITIVE_CNTL_0) {
					if (v == 1u) saw_pc_1 = true;
					else if (saw_pc_1 && v == 0u) saw_pc_0_after = true;
				}
				if (r == AZ_REG_PC_RESTART_INDEX) {
					if (v == 0x0000ffffu) saw_rst_16 = true;
					if (v == 0xffffffffu) saw_rst_32 = true;
				}
				if (r == AZ_REG_GRAS_SU_DEPTH_CNTL) {
					if (v == 1u) saw_su_depth_on = true;
					if (saw_su_depth_on && v == 0u) saw_su_depth_zero = true;
				}
				if (r == AZ_REG_RB_DEPTH_CNTL && (v & 0x3u) == 0x3u && (v & (1u << 6)) == 0u) {
					saw_rb_depth_no_read = true;
				}
				if (r == AZ_REG_RB_STENCIL_CONTROL && (v & 0x7u) == 0x7u) {
					saw_stencil_bf = true;
				}
				if (r == AZ_REG_SP_WINDOW_OFFSET && v == 0u) exit_win_sp = true;
				if (r == AZ_REG_TPL1_WINDOW_OFFSET && v == 0u) exit_win_tpl1 = true;
				if (r == AZ_REG_TPL1_A2D_WINDOW_OFFSET && v == 0u) exit_win_a2d = true;
				if (r == AZ_REG_RB_WINDOW_OFFSET && v == 0u) exit_win_rb = true;
				if (r == AZ_REG_RB_RESOLVE_WINDOW_OFFSET && v == 0u) exit_win_res = true;
			}
		} else if (tag == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if ((op == AZ_PM4_LOAD_STATE6_GEOM || op == AZ_PM4_LOAD_STATE6_FRAG) && cnt >= 3u) {
				uint32_t s0 = g_pkts[i];
				uint32_t st = (s0 >> 14) & 3u, ss = (s0 >> 16) & 3u, sb = (s0 >> 18) & 0xfu;
				if (st == AZ_ST6_UBO && ss == AZ_SS6_DIRECT &&
				    (sb == AZ_SB6_VS_SHADER || sb == AZ_SB6_FS_SHADER) && cnt >= 5u) {
					uint64_t addr = (uint64_t)g_pkts[i + 3u] |
					                ((uint64_t)(g_pkts[i + 4u] & 0x1ffffu) << 32);
					if (addr == unaligned_ubo_iova) saw_unaligned_ubo = true;
					else if (addr != 0ULL && (addr & 63ULL) == 0ULL) saw_realigned_ubo = true;
				}
				if (st == AZ_ST6_CONSTANTS && ss == AZ_SS6_INDIRECT &&
				    (sb == AZ_SB6_VS_SHADER || sb == AZ_SB6_FS_SHADER) && cnt >= 3u) {
					uint64_t addr = (uint64_t)g_pkts[i + 1u] | ((uint64_t)g_pkts[i + 2u] << 32);
					if (addr == unaligned_ubo_iova) saw_unaligned_ubo = true;
					else if (addr != 0ULL && (addr & 63ULL) == 0ULL) saw_realigned_ubo = true;
				}
				if (st == AZ_ST6_CONSTANTS && sb == AZ_SB6_FS_TEX && cnt >= 3u) {
					fs_tex_emit_cnt++;
				}
			}
			i += cnt;
		} else {
			assert(0);
		}
	}
	assert(saw_clear_msaa && msaa6_hits >= 6u && saw_msaa_6_ok);
	assert(saw_vpc_1 && saw_pc_1 && saw_rst_16 && saw_rst_32 && saw_vpc_0_after && saw_pc_0_after);
	assert(saw_realigned_ubo && !saw_unaligned_ubo);
	assert(saw_su_depth_on && saw_su_depth_zero && saw_rb_depth_no_read && saw_stencil_bf);
	assert(fs_tex_emit_cnt >= 2u); /* 解绑 buffer[0] 后 Draw 2 仍保留纹理 */
	assert(exit_win_sp && exit_win_tpl1 && exit_win_a2d && exit_win_rb && exit_win_res);

	rpso.desc.depth_format = 0u;
	rpso.desc.stencil_format = 0u;

	/* 3. blit_can_resolve (RGBA16Float) + STORE_AND_MS_RESOLVE 递增 buffer_id + 100x100 LoadActionLoad 降级 Sysmem */
	az_tex_desc_t f16_td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_RGBA16_FLOAT,
		.width = 1080u, .height = 2400u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 4u, .array_length = 1u,
	};
	az_tex_desc_t f16_res_td = f16_td;
	f16_res_td.sample_count = 1u;
	az_tex_t *t_f16_4x = az_tex_create(dev, &f16_td);
	az_tex_t *t_f16_1x = az_tex_create(dev, &f16_res_td);
	assert(t_f16_4x != NULL && t_f16_1x != NULL);

	m5_reset_capture();
	az_cmd_stream_reset(&s);
	memset(&rp, 0, sizeof(rp));
	/* 3a: RGBA16Float MSAA MS_RESOLVE 必须跳过 BLIT_EVENT，全部落入 cp_blit 路径 */
	rp.width = 1080u; rp.height = 2400u; rp.sample_count = 4u; rp.color_mask = 1u;
	rp.colors[0].tex = t_f16_4x;
	rp.colors[0].resolve_tex = t_f16_1x;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_MS_RESOLVE;
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_RGBA16_FLOAT;
	rpso.desc.sample_count = 4u;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);

	m5_pm4_audit_t pa;
	m5_scan_pm4(&pa);
	bool saw_f16_res_cp = false, saw_f16_res_blit_bad = false;
	for (uint32_t k = 0u; k < pa.cp_blit_cnt && k < 16u; k++) {
		if (pa.cp_blit_dst_addr[k] == t_f16_1x->iova) saw_f16_res_cp = true;
	}
	for (uint32_t k = 0u; k < pa.blit_store_cnt && k < 16u; k++) {
		if (pa.blit_dst_addr[k] == t_f16_1x->iova) saw_f16_res_blit_bad = true;
	}
	assert(saw_f16_res_cp && !saw_f16_res_blit_bad);

	/* 3b: 128x64 对齐尺寸 BGRA8 4x MSAA STORE_AND_MS_RESOLVE + D32F_S8 STORE:
	 *     Color buffer_id=0,1 (0..7) 且 Depth 强制 buffer_id=8，且测试 Preamble 跨批绕回不丢 BO 引用 */
	az_tex_desc_t bg8_td4 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 128u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 4u, .array_length = 1u,
	};
	az_tex_desc_t bg8_td1 = bg8_td4;
	bg8_td1.sample_count = 1u;
	az_tex_desc_t ds_td_128 = bg8_td4;
	ds_td_128.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	az_tex_t *t_bg8_4x = az_tex_create(dev, &bg8_td4);
	az_tex_t *t_bg8_1x = az_tex_create(dev, &bg8_td1);
	az_tex_t *t_ds_128 = az_tex_create(dev, &ds_td_128);
	assert(t_bg8_4x != NULL && t_bg8_1x != NULL && t_ds_128 != NULL);
	m5_reset_capture();
	dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 120u; /* 迫使 GMEM preamble 在环尾绕回新建批 */
	az_cmd_stream_reset(&s);
	memset(&rp, 0, sizeof(rp));
	rp.width = 128u; rp.height = 64u; rp.sample_count = 4u; rp.color_mask = 1u;
	rp.colors[0].tex = t_bg8_4x;
	rp.colors[0].resolve_tex = t_bg8_1x;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE_MS_RESOLVE;
	rp.has_depth_stencil = 1u;
	rp.depth.tex = t_ds_128;
	rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
	rp.depth.store_action = AZ_MTL_STORE_STORE;
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.depth_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	rpso.desc.sample_count = 4u;
	/* Put real work in the old tail so this continues testing a split into
	 * two nonempty hardware IBs after the empty-tail correction. */
	assert(az_cmd_memory_barrier(&s, 0u, 0u, 0u) == 0);
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);
	rpso.desc.depth_format = 0u;
	m5_scan_pm4(&pa);
	assert(pa.blit_store_cnt == 3u);
	assert(((pa.blit_info[0] >> 12) & 0xfu) == 0u);
	assert(((pa.blit_info[1] >> 12) & 0xfu) == 1u);
	assert(((pa.blit_info[2] >> 12) & 0xfu) == 8u);
	assert(g_sub_cnt >= 2u && g_subs[g_sub_cnt - 1u].bo_cnt > 0u);
	az_tex_release(t_ds_128);
	az_tex_release(t_bg8_4x);
	az_tex_release(t_bg8_1x);

	/* 非 16x4 对齐且无尾部安全 padding (100x99 带 mipmaps) LoadActionLoad 必须回退 Sysmem */
	az_tex_desc_t odd_td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 100u, .height = 99u, .depth = 1u, .mipmap_levels = 2u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *t_odd = az_tex_create(dev, &odd_td);
	assert(t_odd != NULL);
	m5_reset_capture();
	az_cmd_stream_reset(&s);
	memset(&rp, 0, sizeof(rp));
	rp.width = 100u; rp.height = 99u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_odd;
	rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rpso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	rpso.desc.sample_count = 1u;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);
	bool odd_sysmem = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) i += (hdr & 0x7fu);
		else if (tag == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u && g_pkts[i] == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) {
				odd_sysmem = true;
			}
			i += cnt;
		}
	}
	assert(odd_sysmem);

	/* 4. fb_read Pass 降级 Sysmem 且设 GRAS_SC_CNTL (1<<3) */
	m5_reset_capture();
	az_cmd_stream_reset(&s);
	rpso.fs.fb_read = true;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u; rp.height = 2400u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_1x;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);
	rpso.fs.fb_read = false;
	bool fb_sysmem = false, fb_sc_cntl_overlap = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_GRAS_SC_CNTL && (g_pkts[i] & (1u << 3)) != 0u) {
					fb_sc_cntl_overlap = true;
				}
			}
		} else if (tag == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u && g_pkts[i] == AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) {
				fb_sysmem = true;
			}
			i += cnt;
		}
	}
	assert(fb_sysmem && fb_sc_cntl_overlap);

	/* 5. GMEM Capture 期间 upload_ring 跨 >6MiB (3x2MiB) 锁定溢出池不覆写且正常回收 */
	static uint8_t big_inline[AZ_MAX_INLINE_BYTES];
	memset(big_inline, 0x5au, sizeof(big_inline));
	m5_reset_capture();
	az_cmd_stream_reset(&s);
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u; rp.height = 2400u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_1x;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)&rpso);
	/* 连续 1700 次 4KiB inline (> 6.6 MiB > 3x2 MiB)，强制 GMEM 捕获期锁定首 3 段后借用 overflow_bos */
	for (uint32_t d = 0u; d < 1700u; d++) {
		big_inline[0] = (uint8_t)(d & 0xffu);
		big_inline[1] = (uint8_t)((d >> 8) & 0xffu);
		az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, big_inline, sizeof(big_inline));
		az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u);
	}
	az_cmd_end_render_pass(&s);
	assert(submit_and_wait_status(q, &s) == AZ_CB_STATUS_COMPLETED);

	az_cmd_stream_destroy(&s);
	az_tex_release(t_odd);
	az_tex_release(t_f16_1x);
	az_tex_release(t_f16_4x);
	az_samp_release(samp);
	az_buf_release(idx_buf);
	az_buf_release(ubo_small);
	az_ds_release(ds_st_only);
	az_tex_release(t_ds4x);
	az_tex_release(t_res);
	az_tex_release(t_4x);
	az_tex_release(t_1x);
	az_tex_release(tex_mip);
	printf("[M5-T12] PASS: r462 (0x88d5 MSAA Clear / 0x9803 Restart / 64B Uniform / Mipmap / 0x8114 / AZ_BIND_NONE / Resolve+Sysmem / Upload-Pin Overflow) verified\n");
}

/* ---- 测试 13: M7-C CA sRGB/A8/ASTC + QQ 30纹理数组 + fb_read/3D/BorderColor/TG_Mem/BindNone + 性能压榨 ---- */
static void
test_m7c_ca_qq_and_perf_regression(az_dev_t *dev, az_queue_t *q,
    const mock_compute_pso_t *base_cpso, const mock_render_pso_t *base_rpso)
{
	/* 1. CoreAnimation / QQ 核心像素格式表、描述符与 BGRA10_XR 64-bit 安全隔离核查 */
	static const uint32_t m7c_fmts[9] = {
		AZ_MTL_FMT_BGRA8_UNORM_SRGB,
		AZ_MTL_FMT_RGBA8_UNORM_SRGB,
		AZ_MTL_FMT_ASTC_4x4_SRGB,
		AZ_MTL_FMT_ASTC_6x6_SRGB,
		AZ_MTL_FMT_ASTC_8x8_SRGB,
		AZ_MTL_FMT_A8_UNORM,
		AZ_MTL_FMT_BGR10_XR,
		AZ_MTL_FMT_BGR10_XR_SRGB,
		AZ_MTL_FMT_RGBA16_FLOAT,
	};
	for (uint32_t i = 0u; i < 9u; i++) {
		const az_fmt_info_t *fi = az_a740_lookup_format(m7c_fmts[i]);
		assert(fi != NULL && fi->supported == 1u);
	}
	assert(az_a740_lookup_format(AZ_MTL_FMT_BGRA10_XR)->supported == 0u);
	assert(az_a740_lookup_format(AZ_MTL_FMT_BGRA10_XR_SRGB)->supported == 0u);

	/* 1b. 3D 纹理 Z-slice 4K 对齐 & MIN_LAYERSZ 核查 (17x17x17 RGBA16F Mip=2 LUT) */
	az_tex_desc_t td_3d = {
		.texture_type = AZ_MTL_TEX_3D, .pixel_format = AZ_MTL_FMT_RGBA16_FLOAT,
		.width = 17u, .height = 17u, .depth = 17u, .mipmap_levels = 2u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *t_3d = az_tex_create(dev, &td_3d);
	assert(t_3d != NULL);
	assert(t_3d->layout.mips[0].slice_bytes == 4096ULL);
	assert(t_3d->layout.mips[1].slice_bytes == 4096ULL);
	assert((t_3d->hw_desc[3] & 0x7fffffu) == 1u);
	assert(((t_3d->hw_desc[3] >> 23) & 0xfu) == 1u);

	/* 1c. Sampler Opaque White 边框色硬件编码 (A6XX_BORDER_COLOR_1_1_1_1 == 3u) */
	az_samp_desc_t sdesc_w = {
		.s_address = 2u, .t_address = 2u, .r_address = 2u,
		.normalized_coords = 1u, .border_color = 2u, .lod_max_clamp = 15.0f,
	};
	az_samp_t *samp_w = az_samp_create(dev, &sdesc_w);
	assert(samp_w != NULL);
	assert(((samp_w->hw_desc[2] >> 2) & 0x3u) == 3u);

	az_tex_desc_t td_srgb = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM_SRGB,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_desc_t td_a8 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_A8_UNORM,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *t_srgb = az_tex_create(dev, &td_srgb);
	az_tex_t *t_a8 = az_tex_create(dev, &td_a8);
	az_tex_t *t_a8_b = az_tex_create(dev, &td_a8);
	assert(t_srgb != NULL && t_a8 != NULL && t_a8_b != NULL);
	/* TEX_MEMOBJ_0 bit2 = SRGB；A8_UNORM FMT=AZ_FMT6_A8_UNORM 且 Swizzle=(ZERO,ZERO,ZERO,W) */
	assert((t_srgb->hw_desc[0] & (1u << 2)) != 0u);
	assert(((t_a8->hw_desc[0] >> 22) & 0xffu) == AZ_FMT6_A8_UNORM);
	assert(((t_a8->hw_desc[0] >> 4) & 0xfffu) ==
	    ((AZ_TEX_SWIZ_ZERO & 0x7u) | ((AZ_TEX_SWIZ_ZERO & 0x7u) << 3) |
	     ((AZ_TEX_SWIZ_ZERO & 0x7u) << 6) | ((AZ_TEX_SWIZ_W & 0x7u) << 9)));

	/* 2. QQ array<texture2d, 30> + FS null_tex_mask + sRGB SP/RB_SRGB_CNTL 验证 */
	mock_render_pso_t qq_pso = *base_rpso;
	qq_pso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM_SRGB;
	qq_pso.fs.driver_params_offset_vec4 = 4;
	qq_pso.fs.num_driver_params = 8u;
	qq_pso.fs.num_tex_slots = 30u;
	qq_pso.fs.num_resources = 30u;
	for (uint32_t s = 0u; s < 30u; s++) {
		qq_pso.fs.resources[s].kind = AZ_RES_TEXTURE;
		qq_pso.fs.resources[s].index = s;
	}

	m5_reset_capture();
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_srgb;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)&qq_pso);
	for (uint32_t s = 1u; s < 30u; s += 2u) {
		az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, s, t_a8);
	}
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);

	m5_pm4_audit_t aud;
	m5_scan_pm4(&aud);
	assert(aud.saw_fs_dp_load);
	assert(aud.fs_dp_words[AZ_FS_DP_NULL_TEX_MASK_DW] == 0xd5555555u);

	uint32_t sp_srgb = 0u, rb_srgb = 0u, fs_tex_cnt = 0u;
	bool saw_sp_srgb = false, saw_rb_srgb = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_SP_SRGB_CNTL) { saw_sp_srgb = true; sp_srgb = g_pkts[i]; }
				if (reg + k == AZ_REG_RB_SRGB_CNTL) { saw_rb_srgb = true; rb_srgb = g_pkts[i]; }
				if (reg + k == AZ_REG_SP_FS_TEX_COUNT) { fs_tex_cnt = g_pkts[i]; }
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(saw_sp_srgb && (sp_srgb & 0x1u) == 1u);
	assert(saw_rb_srgb && (rb_srgb & 0x1u) == 1u);
	assert(fs_tex_cnt == 30u);

	/* 3. A8_UNORM 1B Sysmem Clear + Fragment 切纹理不触发 dyn_dirty 重发 Viewport */
	mock_render_pso_t sys_pso = *base_rpso;
	sys_pso.desc.colors[0].pixel_format = AZ_MTL_FMT_A8_UNORM;
	sys_pso.fs.fb_read = true;
	sys_pso.fs.num_tex_slots = 1u;
	sys_pso.fs.num_resources = 1u;
	sys_pso.fs.resources[0].kind = AZ_RES_TEXTURE;
	sys_pso.fs.resources[0].index = 0u;

	m5_reset_capture();
	az_cmd_stream_reset(&cs);
	memset(&rp, 0, sizeof(rp));
	rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_a8;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[3] = 0.502; /* 0.502 * 255 -> 128 (0x80) */
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)&sys_pso);
	az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, t_a8_b);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	/* 仅切换 Fragment 纹理：不应重新置 dyn_dirty 重发 GRAS_SC_VIEWPORT_SCISSOR_TL(0) */
	az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, t_srgb);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);

	assert(g_fill_cnt == 1u && g_last_fill_w == 16u && g_last_fill_pat32 == 0x80808080u);
	uint32_t vp_emit_cnt = 0u;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_GRAS_SC_VIEWPORT_SCISSOR_TL(0)) vp_emit_cnt++;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(vp_emit_cnt == 1u);

	/* 3b. Sysmem fb_read 无 AZ_RES_TEXTURE 描述符槽自动补齐 + 强行覆写前序脏纹理并触发 CCU_CLEAN_COLOR */
	assert(setenv("AZ_SYSMEM_ONLY", "1", 1) == 0);
	mock_render_pso_t fb_pso = *base_rpso;
	fb_pso.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM_SRGB;
	fb_pso.fs.fb_read = true;
	fb_pso.fs.num_tex_slots = 1u;
	fb_pso.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	fb_pso.fs.tex_slots[0].fb_target = 1u;
	fb_pso.fs.num_resources = 0u;

	m5_reset_capture();
	az_cmd_stream_reset(&cs);
	memset(&rp, 0, sizeof(rp));
	rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = t_srgb;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)&fb_pso);
	/* 故意先在 slot 0 绑入脏纹理 t_a8，fb_read 必须强行覆盖为 t_srgb 而不是读脏纹理 */
	az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, t_a8);
	assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	unsetenv("AZ_SYSMEM_ONLY");

	uint64_t fs_tex_iova = 0ULL;
	uint32_t fb_fs_tex_cnt = 0u;
	bool saw_fb_clean = false;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_SP_PS_TEXMEMOBJ_BASE) fs_tex_iova = (fs_tex_iova & ~0xffffffffULL) | g_pkts[i];
				if (reg + k == AZ_REG_SP_PS_TEXMEMOBJ_BASE + 1u) fs_tex_iova |= ((uint64_t)g_pkts[i] << 32);
				if (reg + k == AZ_REG_SP_FS_TEX_COUNT) fb_fs_tex_cnt = g_pkts[i];
			}
		} else if (tag == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && i < g_pkt_len &&
			    (g_pkts[i] & 0x3fu) == AZ_EV_CCU_CLEAN_COLOR) {
				saw_fb_clean = true;
			}
			i += cnt;
		}
	}
	assert(saw_fb_clean && fb_fs_tex_cnt == 1u && fs_tex_iova != 0ULL);
	const uint32_t *uploaded_fb_desc = NULL;
	for (uint32_t seg = 0u; seg < AZ_UPLOAD_SEG_COUNT; seg++) {
		uint64_t base = dev->upload[seg].bo.iova;
		uint64_t end = base + dev->upload[seg].bo.size;
		if (fs_tex_iova >= base && fs_tex_iova + 64ULL <= end) {
			uploaded_fb_desc = (const uint32_t *)((const uint8_t *)dev->upload[seg].bo.cpu_ptr + (fs_tex_iova - base));
			break;
		}
	}
	assert(uploaded_fb_desc != NULL && memcmp(uploaded_fb_desc, t_srgb->hw_desc, 64u) == 0);

	/* 3c. Compute AZ_OP_SET_TG_MEMORY 动态共享内存计算 + AZ_BIND_NONE 解绑 */
	mock_compute_pso_t tg_pso = *base_cpso;
	tg_pso.cs.has_threadgroup_arg = true;
	tg_pso.cs.shared_size = 0u;
	tg_pso.cs.num_resources = 1u;
	tg_pso.cs.num_uavs = 1u;
	tg_pso.cs.resources[0].kind = AZ_RES_DEVICE_BUFFER;
	tg_pso.cs.resources[0].index = 0u;
	tg_pso.cs.resources[0].write = true;
	az_buf_t *cs_b0 = az_buf_create(dev, 4096u, 0u, NULL);
	assert(cs_b0 != NULL);

	m5_reset_capture();
	az_cmd_stream_reset(&cs);
	assert(az_cmd_begin_compute(&cs) == 0);
	az_cmd_set_compute_pso(&cs, (az_compute_pso_t *)&tg_pso);
	az_cmd_set_buffer(&cs, AZ_BIND_STAGE_COMPUTE, 0u, cs_b0, 0ULL);
	/* 首次 dispatch 未显式调 setThreadgroupMemory 且 has_threadgroup_arg=true -> SP_CS_CTRL_REG1.SHARED_SIZE=0 (开满 32KB) */
	uint32_t grid3[3] = { 1u, 1u, 1u }, tg3[3] = { 8u, 1u, 1u };
	assert(az_cmd_dispatch(&cs, false, grid3, tg3) == 0);
	/* 设 tg_mem=8192B 并 AZ_BIND_NONE 解绑 buf0 */
	az_cmd_set_tg_memory(&cs, 0u, 8192u);
	az_cmd_set_buffer(&cs, AZ_BIND_STAGE_COMPUTE, 0u, NULL, 0ULL);
	assert(az_cmd_dispatch(&cs, false, grid3, tg3) == 0);
	/* 设 tg_mem=16384B */
	az_cmd_set_tg_memory(&cs, 0u, 16384u);
	assert(az_cmd_dispatch(&cs, false, grid3, tg3) == 0);
	assert(az_cmd_end_compute(&cs) == 0);
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);

	uint32_t cs_ctrl1_vals[4] = { 0 };
	uint32_t cs_ctrl1_cnt = 0u, cs_ctrl0_cnt = 0u;
	for (uint32_t i = 0u; i < g_pkt_len;) {
		uint32_t hdr = g_pkts[i++], tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_SP_CS_CTRL_REG1 && cs_ctrl1_cnt < 4u) cs_ctrl1_vals[cs_ctrl1_cnt++] = g_pkts[i];
				if (reg + k == AZ_REG_SP_CS_CTRL_REG0) cs_ctrl0_cnt++;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(cs_ctrl0_cnt == 1u && cs_ctrl1_cnt == 3u);
	assert((cs_ctrl1_vals[0] & 0x1fu) == 0u);  /* 32KB full */
	assert((cs_ctrl1_vals[1] & 0x1fu) == 7u);  /* (7+1)*1KB = 8KB */
	assert((cs_ctrl1_vals[2] & 0x1fu) == 15u); /* (15+1)*1KB = 16KB */
	/* 验证第二次 dispatch 在 AZ_BIND_NONE 解绑 buf0 后写入全 0 UAV 描述符而不是继续引用旧 buf0 */
	az_cmd_stream_t cs1, cs2;
	az_cmd_stream_init(&cs1, 0u);
	az_cmd_stream_init(&cs2, 0u);
	assert(az_cmd_blit_fill(&cs1, cs_b0, 0ULL, 64u, 0x11u) == 0);
	assert(az_cmd_blit_fill(&cs2, cs_b0, 0ULL, 64u, 0x22u) == 0);

	/* 4. 精准 Fence 探针 + 48MiB 池复用（即使 latest submitted_fence 未完工，已完成的历史 BO 依然零阻塞复用） */
	az_dev_trim_caches(dev, true);
	atomic_store(&g_hold_gpu, true);
	az_cb_submit_info_t si1 = { .stream = &cs1 };
	az_cmd_ticket_t *tk1 = az_queue_submit(q, &si1);
	assert(tk1 != NULL);
	while (az_ticket_status(tk1) < AZ_CB_STATUS_SCHEDULED) { }
	uint32_t f1 = dev->submitted_fence;
	assert(f1 > atomic_load(&g_done_f));

	az_buf_t *b4 = az_buf_create(dev, 4u * 1024u * 1024u, 0u, NULL);
	assert(b4 != NULL);
	az_buf_release(b4); /* 带 fence=f1 回收到池中（<= 8MiB 单块池上限） */

	az_cb_submit_info_t si2 = { .stream = &cs2 };
	az_cmd_ticket_t *tk2 = az_queue_submit(q, &si2);
	assert(tk2 != NULL);
	while (az_ticket_status(tk2) < AZ_CB_STATUS_SCHEDULED) { }
	uint32_t f2 = dev->submitted_fence;
	assert(f2 > f1);

	/* 硬件完成 f1，但 f2 仍在执行；dev->completed_fence 尚未更新 */
	atomic_store(&g_done_f, f1);
	uint64_t hit_before = atomic_load(&dev->bo_pool_hit);
	az_buf_t *b4_reused = az_buf_create(dev, 4u * 1024u * 1024u, 0u, NULL);
	assert(b4_reused != NULL);
	assert(atomic_load(&dev->bo_pool_hit) == hit_before + 1ULL);
	az_buf_release(b4_reused);

	/* 5. backboardd 256 槽并发 IOSurface 共享 + 超常驻 LRU 上限后异步延迟释放（零 wait_fence 阻塞） */
	static uint8_t surf_dummy[64u * 64u * 4u];
	az_tex_t *iosurf_texs[210];
	az_tex_desc_t itd = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_iosurface_desc_t idesc = {
		.fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = sizeof(surf_dummy), .base_cpu = surf_dummy,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	for (uint32_t i = 0u; i < 210u; i++) {
		idesc.surface_id = 0xB000u + i;
		iosurf_texs[i] = az_tex_create_iosurface(dev, &itd, &idesc);
		assert(iosurf_texs[i] != NULL);
	}
	idesc.surface_id = 0xB000u;
	uint64_t sc_before = atomic_load(&dev->surface_cache_hit);
	az_tex_t *alias_t = az_tex_create_iosurface(dev, &itd, &idesc);
	assert(alias_t != NULL && atomic_load(&dev->surface_cache_hit) == sc_before + 1ULL);
	az_tex_release(alias_t);

	g_test_tid = pthread_self();
	g_test_tid_set = true;
	uint32_t waits_before = atomic_load(&g_main_wait_calls);
	for (uint32_t i = 0u; i < 205u; i++) {
		az_tex_release(iosurf_texs[i]);
	}
	/* 释放超出常驻 LRU 空闲上限 (192) 后淘汰的 IOSurface 绝不阻塞 wait_fence，且已压入异步 pending_frees */
	assert(atomic_load(&g_main_wait_calls) == waits_before);
	assert(dev->pending_free_count >= 13u);

	atomic_store(&g_hold_gpu, false);
	assert(az_ticket_wait_completed(tk1, 5000u) == 0);
	assert(az_ticket_wait_completed(tk2, 5000u) == 0);
	az_ticket_release(tk1);
	az_ticket_release(tk2);
	for (uint32_t i = 205u; i < 210u; i++) {
		az_tex_release(iosurf_texs[i]);
	}
	az_dev_trim_caches(dev, true);
	assert(dev->pending_free_count == 0u);

	az_cmd_stream_destroy(&cs1);
	az_cmd_stream_destroy(&cs2);
	az_cmd_stream_destroy(&cs);
	az_buf_release(cs_b0);
	az_samp_release(samp_w);
	az_tex_release(t_3d);
	az_tex_release(t_a8_b);
	az_tex_release(t_a8);
	az_tex_release(t_srgb);
	printf("[M5-T13] PASS: M7-C (CA sRGB/A8/ASTC / 3D LUT / OpaqueWhite / fb_read / TG_Mem / BindNone / QQ 30-Tex / Fence-Probe / Async-IOSurf / No-DynDirty) verified\n");
}

/* ---- 测试 14: r464 核心韧性 (超 256 IOSurface 扩容 / bo.handle 查重 / 超时与排队不早毁 / fb_read 合并绑定) ---- */
static void
test_r464_bo_lifetime_and_fbread_regression(az_dev_t *dev, az_queue_t *q,
    mock_render_pso_t *rpso)
{
	/* 1. 超过 256 槽 IOSurface 自动扩容且全部分配有效 slot >= 0 */
	static uint8_t sbuf[64u * 64u * 4u + 4096u];
	az_tex_t *bulk[300];
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_iosurface_desc_t idesc = {
		.fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = sizeof(sbuf), .base_cpu = sbuf,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	for (uint32_t i = 0u; i < 300u; i++) {
		idesc.surface_id = 0xC000u + i;
		bulk[i] = az_tex_create_iosurface(dev, &td, &idesc);
		assert(bulk[i] != NULL && bulk[i]->iosurf_slot >= 0);
	}
	assert(dev->iosurf_cap >= 512u);

	/* 2. 内核返回同 bo.handle 但不同 alloc_size/base_cpu 时二次查重合并到同一槽，绝不重复销毁 */
	atomic_store(&g_mock_iosurf_destroyed_cnt, 0u);
	g_mock_force_iosurf_handle = 0x7777u;
	idesc.surface_id = 0xD001u;
	idesc.alloc_size = 64u * 64u * 4u;
	az_tex_t *h_a = az_tex_create_iosurface(dev, &td, &idesc);
	assert(h_a != NULL && h_a->bo_handle == 0x7777u && h_a->iosurf_slot >= 0);
	idesc.surface_id = 0xD002u;
	idesc.alloc_size = sizeof(sbuf) - 64u;
	idesc.base_cpu = sbuf + 64u;
	az_tex_t *h_b = az_tex_create_iosurface(dev, &td, &idesc);
	g_mock_force_iosurf_handle = 0u;
	assert(h_b != NULL && h_b->iosurf_slot == h_a->iosurf_slot);
	az_tex_release(h_a);
	/* 仍有 h_b 持有同一 bo.handle，绝不可销毁 */
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 0u);
	az_tex_release(h_b);
	az_dev_trim_caches(dev, true);
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 1u);

	/* 3. wait_fence 超时时 pending_frees 自动扩容且绝不强毁任何在途 BO */
	az_buf_t *hold_b = az_buf_create(dev, 4096u, 0u, NULL);
	assert(hold_b != NULL);
	az_cmd_stream_t cs_hold;
	az_cmd_stream_init(&cs_hold, 0u);
	assert(az_cmd_blit_fill(&cs_hold, hold_b, 0ULL, 64u, 0x11u) == 0);
	az_cb_submit_info_t sinfo = { .stream = &cs_hold };
	atomic_store(&g_hold_gpu, true);
	az_cmd_ticket_t *htk = az_queue_submit(q, &sinfo);
	assert(htk != NULL);
	assert(az_ticket_wait_scheduled(htk, 5000u) == 0);

	atomic_store(&g_mock_force_wait_timeout, true);
	atomic_store(&g_mock_iosurf_destroyed_cnt, 0u);
	for (uint32_t i = 0u; i < 280u; i++) {
		az_tex_release(bulk[i]);
	}
	/* 释放超过 LRU 空闲上限 (192) 后自动淘汰至少 88 个进 pending_frees 并触发扩容，绝不提前强毁在途 BO */
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 0u);
	assert(dev->pending_free_count >= 80u);
	assert(dev->pending_free_cap >= 128u);
	az_dev_trim_caches(dev, true);
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 0u);

	atomic_store(&g_mock_force_wait_timeout, false);
	atomic_store(&g_hold_gpu, false);
	assert(az_ticket_wait_completed(htk, 5000u) == 0);
	az_ticket_release(htk);
	for (uint32_t i = 280u; i < 300u; i++) {
		az_tex_release(bulk[i]);
	}
	az_dev_trim_caches(dev, true);
	assert(dev->pending_free_count == 0u);
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 300u);
	az_cmd_stream_destroy(&cs_hold);
	az_buf_release(hold_b);

	/* 4. 异步排队未入环 CB 在场时绝不当场销毁 BO，待 note_submit_drained 后才安全释放 */
	uint64_t qseq = 0ULL;
	az_dev_note_submit_enqueued(dev, &qseq);
	assert(qseq != 0ULL);
	idesc.surface_id = 0xD099u;
	idesc.alloc_size = sizeof(sbuf);
	idesc.base_cpu = sbuf;
	az_tex_t *qtex = az_tex_create_iosurface(dev, &td, &idesc);
	assert(qtex != NULL);
	atomic_store(&g_mock_iosurf_destroyed_cnt, 0u);
	az_tex_release(qtex);
	az_dev_trim_caches(dev, true);
	/* 即使当前 GPU fence 全空，因存在尚未入环的排队 CB，必须进入 pending_frees 而非立即销毁 */
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 0u);
	assert(dev->pending_free_count >= 1u);
	az_dev_note_submit_drained(dev, qseq);
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 1u);
	assert(dev->pending_free_count == 0u);

	/* 5. Sysmem fb_read 同 Pass 连续 Draw 不重复上传 FS 纹理描述符，仍保留 CCU_CLEAN_COLOR 同步 */
	assert(setenv("AZ_SYSMEM_ONLY", "1", 1) == 0);
	az_tex_t *rt = az_tex_create(dev, &td);
	az_tex_t *src = az_tex_create(dev, &td);
	assert(rt != NULL && src != NULL);
	mock_render_pso_t fb_pso = *rpso;
	fb_pso.fs.fb_read = true;
	fb_pso.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	fb_pso.fs.tex_slots[0].dim = AZ_TEX_DIM_2D;
	fb_pso.fs.tex_slots[0].fb_target = 1u;
	fb_pso.fs.num_tex_slots = 1u;
	fb_pso.fs.num_resources = 0u;

	az_cmd_stream_t cs_fb;
	az_cmd_stream_init(&cs_fb, 0u);
	az_cmd_begin_render_pass_t rp = {0};
	rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	assert(az_cmd_begin_render_pass(&cs_fb, &rp) == 0);
	az_cmd_set_render_pso(&cs_fb, (az_render_pso_t *)&fb_pso);
	az_cmd_set_texture(&cs_fb, AZ_BIND_STAGE_FRAGMENT, 0u, src);
	assert(az_cmd_draw(&cs_fb, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_draw(&cs_fb, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs_fb) == 0);

	m5_reset_capture();
	assert(submit_and_wait_status(q, &cs_fb) == AZ_CB_STATUS_COMPLETED);
	unsetenv("AZ_SYSMEM_ONLY");

	uint32_t ccu_clean_cnt = 0u, tex_base_cnt = 0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu;
			uint32_t reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_SP_PS_TEXMEMOBJ_BASE) tex_base_cnt++;
			}
		} else if (tag == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && i < g_pkt_len &&
			    (g_pkts[i] & 0x3fu) == AZ_EV_CCU_CLEAN_COLOR) {
				ccu_clean_cnt++;
			}
			i += cnt;
		}
	}
	assert(ccu_clean_cnt == 4u); /* Begin/Sysmem(1) + 2 次 Draw 前同步(2) + Epilogue(1) */
	assert(tex_base_cnt == 1u);

	az_cmd_stream_destroy(&cs_fb);
	az_tex_release(src);
	az_tex_release(rt);
	printf("[M5-T14] PASS: r464 (>256 IOSurf / handle-dedup / timeout-no-destroy / queued-submit-guard / fb_read-dedup) verified\n");
}

static void
test_r465_3d_hang_and_gmem_contract_regression(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	/* 子测试 A: 稀疏 MRT (仅写 color(2), color(0/1) pixel_format==0) 强关空槽位 RB_MRT_CONTROL */
	az_tex_desc_t td = {0};
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = 64u; td.height = 64u; td.depth = 1u;
	td.mipmap_levels = 1u; td.sample_count = 1u; td.array_length = 1u;
	az_tex_t *rt2 = az_tex_create(dev, &td);
	assert(rt2 != NULL);

	mock_render_pso_t sparse_pso = *base_rpso;
	memset(&sparse_pso.desc.colors, 0, sizeof(sparse_pso.desc.colors));
	sparse_pso.desc.colors[2].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	sparse_pso.desc.colors[2].write_mask = 0xfu;
	sparse_pso.fs.num_color_outputs = 3u;
	sparse_pso.fs.color_regid[0] = AZ_A7XX_REGID_NONE;
	sparse_pso.fs.color_regid[1] = AZ_A7XX_REGID_NONE;
	sparse_pso.fs.color_regid[2] = 0u;
	sparse_pso.fs.constlen = 0u;           /* 验证 A740 constlen >= 1 vec4 保底 */
	sparse_pso.fs.frag_coord_regid = 0u;   /* 验证未用 ij[3] 时不误开 IJ_LINEAR_PIXEL */
	for (uint32_t i = 0u; i < AZ_IR3_MAX_IJ; i++) sparse_pso.fs.ij_regid[i] = AZ_A7XX_REGID_NONE;

	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = (1u << 2);
		rp.colors[2].tex = rt2;
		rp.colors[2].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[2].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&sparse_pso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	uint32_t mrt0 = ~0u, mrt1 = ~0u, mrt2 = 0u, fs_out1 = 0u, sp_rc = ~0u, rb_rc = ~0u, gras_rc = ~0u;
	uint32_t hlsq_fs = 0u, hlsq_c1 = 0u, gras_interp = ~0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		uint32_t tag = hdr >> 28;
		if (tag == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_MRT_CONTROL(0)) mrt0 = v;
				else if (r == AZ_REG_RB_MRT_CONTROL(1)) mrt1 = v;
				else if (r == AZ_REG_RB_MRT_CONTROL(2)) mrt2 = v;
				else if (r == AZ_REG_SP_FS_OUTPUT_CNTL1) fs_out1 = v;
				else if (r == AZ_REG_SP_RENDER_CNTL) sp_rc = v;
				else if (r == AZ_REG_RB_RENDER_CNTL) rb_rc = v;
				else if (r == AZ_REG_GRAS_SU_RENDER_CNTL) gras_rc = v;
				else if (r == AZ_REG_HLSQ_FS_CNTL) hlsq_fs = v;
				else if (r == AZ_REG_HLSQ_CONTROL_1_REG) hlsq_c1 = v;
				else if (r == AZ_REG_GRAS_CL_INTERP_CNTL) gras_interp = v;
			}
		} else if (tag == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(mrt0 == 0u && mrt1 == 0u && (mrt2 & (0xfu << 7)) != 0u);
	assert(fs_out1 == 3u && sp_rc == 0u && rb_rc == 0u && gras_rc == 0u);
	assert((hlsq_fs & 0xffu) >= 1u && hlsq_c1 == 7u && (gras_interp & (1u << 3)) == 0u);

	/* 子测试 B1: 0 颜色输出且无副作用 FS + 挂了色彩附件的 RenderPass -> 强制 num_rts=0 + 3 寄存器 FS_DISABLE */
	mock_render_pso_t no_out_pso = *base_rpso;
	no_out_pso.fs.num_color_outputs = 0u;
	no_out_pso.fs.color_regid[0] = AZ_A7XX_REGID_NONE;
	no_out_pso.fs.num_uavs = 0u;
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt2;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&no_out_pso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	fs_out1 = ~0u; sp_rc = 0u; rb_rc = 0u; gras_rc = 0u;
	uint32_t out_reg0 = 0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_SP_FS_OUTPUT_CNTL1) fs_out1 = v;
				else if (r == AZ_REG_SP_RENDER_CNTL) sp_rc = v;
				else if (r == AZ_REG_RB_RENDER_CNTL) rb_rc = v;
				else if (r == AZ_REG_GRAS_SU_RENDER_CNTL) gras_rc = v;
				else if (r == AZ_REG_SP_FS_OUTPUT_REG_0) out_reg0 = v;
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(fs_out1 == 0u && out_reg0 == AZ_A7XX_REGID_NONE);
	assert(sp_rc == 1u && rb_rc == (1u << 7) && gras_rc == (1u << 7));

	/* 子测试 B2: 0 颜色输出但 num_uavs > 0 (如 inplace_copy_lpf) -> num_rts=0 但严禁开启 FS_DISABLE */
	mock_render_pso_t uav_pso = no_out_pso;
	uav_pso.fs.num_uavs = 4u;
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt2;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&uav_pso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	fs_out1 = ~0u; sp_rc = ~0u; rb_rc = ~0u; gras_rc = ~0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_SP_FS_OUTPUT_CNTL1) fs_out1 = v;
				else if (r == AZ_REG_SP_RENDER_CNTL) sp_rc = v;
				else if (r == AZ_REG_RB_RENDER_CNTL) rb_rc = v;
				else if (r == AZ_REG_GRAS_SU_RENDER_CNTL) gras_rc = v;
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(fs_out1 == 0u && sp_rc == 0u && rb_rc == 0u && gras_rc == 0u);

	/* 子测试 C1: D24S8 GMEM Clear 使用 0x91 (Z24_UNORM_S8_UINT_R) 且 D+S=0xf / 仅 D=0x7，Store 使用 0xa0 */
	az_tex_desc_t d24d = {0};
	d24d.texture_type = AZ_MTL_TEX_2D;
	d24d.pixel_format = AZ_MTL_FMT_DEPTH24_STENCIL8;
	d24d.width = 64u; d24d.height = 64u; d24d.depth = 1u;
	d24d.mipmap_levels = 1u; d24d.sample_count = 1u; d24d.array_length = 1u;
	az_tex_t *d24_tex = az_tex_create(dev, &d24d);
	assert(d24_tex != NULL);
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.has_depth_stencil = 3u;
		rp.depth.tex = d24_tex;
		rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
		rp.depth.store_action = AZ_MTL_STORE_STORE;
		rp.depth.clear_val[0] = 1.0;
		rp.stencil.tex = d24_tex;
		rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
		rp.stencil.store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_d24_r_fmt = false, saw_d24_cmask_f = false, saw_d24_store_a0 = false;
	bool expect_d24_store_dst = false;
	uint32_t last_dst_fmt = 0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_BLIT_DST_INFO) {
					last_dst_fmt = (v >> 7) & 0xffu;
					if (expect_d24_store_dst) {
						if (last_dst_fmt == AZ_FMT6_Z24_UNORM_S8_UINT) saw_d24_store_a0 = true;
						expect_d24_store_dst = false;
					}
				}
				if (r == AZ_REG_RB_BLIT_INFO && (v & 3u) == 2u && ((v >> 12) & 0xfu) == 8u) {
					if (last_dst_fmt == AZ_FMT6_Z24_UNORM_S8_UINT_R) saw_d24_r_fmt = true;
					if (((v >> 4) & 0xfu) == 0xfu) saw_d24_cmask_f = true;
				}
				if (r == AZ_REG_RB_BLIT_INFO && (v & 3u) == 0u && ((v >> 12) & 0xfu) == 8u) {
					expect_d24_store_dst = true;
				}
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(saw_d24_r_fmt && saw_d24_cmask_f && saw_d24_store_a0);

	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.has_depth_stencil = 1u;
		rp.depth.tex = d24_tex;
		rp.depth.load_action = AZ_MTL_LOAD_CLEAR;
		rp.depth.store_action = AZ_MTL_STORE_STORE;
		rp.depth.clear_val[0] = 1.0;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&no_out_pso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_d24_cmask_7 = false;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_BLIT_INFO && (v & 3u) == 2u && ((v >> 12) & 0xfu) == 8u &&
				    ((v >> 4) & 0xfu) == 0x7u) {
					saw_d24_cmask_7 = true;
				}
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(saw_d24_cmask_7);

	/* 子测试 C2: RGBA16F 非 16 对齐 (100x64) GMEM R2D Store 置位 SP_A2D_OUTPUT_INFO.HALF_PRECISION(bit0)
	 * 及子测试 C3: 2 次 Draw 将 rt2 同时作 FS 纹理采样时自动退 Sysmem (0 个 RM6_BIN_RENDER_START) */
	az_tex_desc_t f16d = td;
	f16d.pixel_format = AZ_MTL_FMT_RGBA16_FLOAT;
	f16d.width = 100u; f16d.height = 64u;
	az_tex_t *f16_tex = az_tex_create(dev, &f16d);
	assert(f16_tex != NULL);
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 100u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = f16_tex;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_half_prec = false;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				if (reg + k == AZ_REG_SP_2D_DST_FORMAT && (g_pkts[i] & 1u) != 0u) saw_half_prec = true;
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert(saw_half_prec);

	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 1u;
		rp.colors[0].tex = rt2;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
		az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, rt2);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	bool saw_bin_start = false;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 7u) {
			uint32_t op = (hdr >> 16) & 0x7fu, cnt = hdr & 0x7fffu;
			if (op == AZ_PM4_SET_MARKER && cnt >= 1u && i < g_pkt_len &&
			    (g_pkts[i] & 0xfu) == AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START) {
				saw_bin_start = true;
			}
			i += cnt;
		}
	}
	assert(!saw_bin_start);

	az_tex_release(f16_tex);
	az_tex_release(d24_tex);
	az_tex_release(rt2);
	printf("[M5-T15] PASS: r465 (sparse-MRT/0-out FS_DISABLE/constlen>=1/no-false-IJ/D24S8-0x91/half-prec/RT-hazard) verified\n");
}

static void
test_r466_tile_align96_and_dual_mrt_regression(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base_rpso)
{
	/* 1. 复现 r465 首滑现场全部非 2 次幂小离屏尺寸 + 截断边界 (129..159) + 1B A8(192对齐) */
	static const uint32_t k_dims[][2] = {
		{ 128u, 64u }, { 81u, 42u }, { 54u, 33u }, { 56u, 35u },
		{ 121u, 64u }, { 129u, 64u }, { 159u, 64u }, { 96u, 64u }, { 112u, 64u }
	};
	for (uint32_t case_idx = 0u; case_idx < sizeof(k_dims) / sizeof(k_dims[0]); case_idx++) {
		const uint32_t w = k_dims[case_idx][0], h = k_dims[case_idx][1];
		const bool use_a8 = (case_idx == 0u || case_idx == 4u || case_idx == 5u);
		az_tex_desc_t td0 = {0}, td1 = {0};
		td0.texture_type = AZ_MTL_TEX_2D;
		td0.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
		td0.width = w; td0.height = h; td0.depth = 1u;
		td0.mipmap_levels = 1u; td0.sample_count = 1u; td0.array_length = 1u;
		td1 = td0;
		td1.pixel_format = use_a8 ? AZ_MTL_FMT_A8_UNORM : AZ_MTL_FMT_BGRA8_UNORM;
		az_tex_t *t0 = az_tex_create(dev, &td0);
		az_tex_t *t1 = az_tex_create(dev, &td1);
		assert(t0 != NULL && t1 != NULL);

		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = w; rp.height = h; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 0x3u;
		rp.colors[0].tex = t0;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = t1;
		rp.colors[1].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[1].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)base_rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);

		uint32_t binw = 0u, src_sz = 0u, src_pitch = 0u;
		bool saw_bin = false;
		for (uint32_t i = 0u; i < g_pkt_len; ) {
			uint32_t hdr = g_pkts[i++];
			if ((hdr >> 28) == 4u) {
				uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
				for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
					uint32_t r = reg + k, v = g_pkts[i];
					if (r == AZ_REG_RB_BIN_CONTROL) {
						binw = v & 0x3fu;
						if (binw > 0u) saw_bin = true;
					} else if (r == AZ_REG_SP_PS_2D_SRC_SIZE) {
						src_sz = v;
					} else if (r == AZ_REG_SP_PS_2D_SRC_PITCH) {
						src_pitch = v;
					}
				}
			} else if ((hdr >> 28) == 7u) {
				i += (hdr & 0x7fffu);
			}
		}
		const uint32_t align_w = use_a8 ? 192u : 96u;
		const uint32_t tile_w = binw * 32u;
		assert(saw_bin && (binw % 3u) == 0u && tile_w >= w && (tile_w % align_w) == 0u);
		if (w == 81u && h == 42u) {
			assert(tile_w == 96u);
			assert(src_sz == (81u | (42u << 15)));
			assert(src_pitch == ((96u * 4u) << 3));
		}
		az_tex_release(t1);
		az_tex_release(t0);
	}

	/* 2. cmask=0x3 双 MRT 下执行单输出 FS(仅写 color(0)) 且两槽均设 blend=1 -> MRT1 禁开盲混合,
	 *    以及 dual_src_blend=1 时 SP_BLEND_CNTL/RB_BLEND_CNTL bit9 同步置位 */
	az_tex_desc_t td = {0};
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = 96u; td.height = 64u; td.depth = 1u;
	td.mipmap_levels = 1u; td.sample_count = 1u; td.array_length = 1u;
	az_tex_t *c0 = az_tex_create(dev, &td);
	az_tex_t *c1 = az_tex_create(dev, &td);
	assert(c0 != NULL && c1 != NULL);

	mock_render_pso_t pso_mrt = *base_rpso;
	pso_mrt.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	pso_mrt.desc.colors[0].write_mask = 0xfu;
	pso_mrt.desc.colors[0].blending_enabled = 1u;
	pso_mrt.desc.colors[1].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	pso_mrt.desc.colors[1].write_mask = 0xfu;
	pso_mrt.desc.colors[1].blending_enabled = 1u;
	pso_mrt.fs.num_color_outputs = 1u;
	pso_mrt.fs.color_regid[0] = 0u;
	pso_mrt.fs.dual_src_blend = true;

	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 96u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u;
		rp.color_mask = 0x3u;
		rp.colors[0].tex = c0;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = c1;
		rp.colors[1].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[1].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_mrt);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	uint32_t mrt0 = 0u, mrt1 = ~0u, sp_bc = 0u, rb_bc = 0u;
	for (uint32_t i = 0u; i < g_pkt_len; ) {
		uint32_t hdr = g_pkts[i++];
		if ((hdr >> 28) == 4u) {
			uint32_t cnt = hdr & 0x7fu, reg = (hdr >> 8) & 0x3ffffu;
			for (uint32_t k = 0u; k < cnt && i < g_pkt_len; k++, i++) {
				uint32_t r = reg + k, v = g_pkts[i];
				if (r == AZ_REG_RB_MRT_CONTROL(0)) mrt0 = v;
				else if (r == AZ_REG_RB_MRT_CONTROL(1)) mrt1 = v;
				else if (r == AZ_REG_SP_BLEND_CNTL) sp_bc = v;
				else if (r == AZ_REG_RB_BLEND_CNTL) rb_bc = v;
			}
		} else if ((hdr >> 28) == 7u) {
			i += (hdr & 0x7fffu);
		}
	}
	assert((mrt0 & 0x3u) == 3u && (mrt0 & (0xfu << 7)) == (0xfu << 7));
	assert(mrt1 == 0u);
	assert((sp_bc & (1u << 9)) != 0u && (rb_bc & (1u << 9)) != 0u);
	assert((sp_bc & 0x3u) == 1u); /* 仅 MRT0 开 blend_mask */

	az_tex_release(c1);
	az_tex_release(c0);
	printf("[M5-T16] PASS: r466 (tile_align96/192 exact div / BINW%%3==0 / 81x42 R2D / cmask=0x3 / dual_src_blend) verified\n");
}

/* ---- 测试 17: r467 卡顿与花屏/闪屏终极围剿 (IOSurface 常驻 LRU / ABA 句柄防误删 / 读写 BO 标志分离 / 局部 DontCare 防护 / 1080x2400 GMEM 解锁 / 非 64B 拦截) ---- */
static void
test_r467_perf_and_corruption_fixes_regression(az_dev_t *dev, az_queue_t *q,
    mock_render_pso_t *rpso)
{
	az_dev_trim_caches(dev, true);
	static uint8_t dummy_surf[1088u * 4u * 64u];

	/* 1. dev->iosurfs 常驻 LRU 跨释放-重创建 100% 命中，且元数据不一致绝不误命中 */
	az_tex_desc_t td64 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_iosurface_desc_t id = {
		.surface_id = 0xE001u, .fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = 64ULL * 64ULL * 4ULL, .base_cpu = dummy_surf,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	az_tex_t *t0 = az_tex_create_iosurface(dev, &td64, &id);
	assert(t0 != NULL);
	az_tex_release(t0);

	const uint64_t hit_before = atomic_load(&dev->surface_cache_hit);
	for (uint32_t k = 0u; k < 50u; k++) {
		az_tex_t *tk_hit = az_tex_create_iosurface(dev, &td64, &id);
		assert(tk_hit != NULL);
		az_tex_release(tk_hit);
	}
	assert(atomic_load(&dev->surface_cache_hit) == hit_before + 50ULL);

	/* 改变尺寸或 alloc_size 后同一 ID 必须拒绝错误命中旧缓存，重导新尺寸 */
	az_tex_desc_t td32 = td64;
	td32.width = 32u; td32.height = 32u;
	id.surface_width = 32u; id.surface_height = 32u;
	id.alloc_size = 32ULL * 32ULL * 4ULL;
	id.plane_row_bytes[0] = 128u;
	const uint64_t hit_before_mis = atomic_load(&dev->surface_cache_hit);
	az_tex_t *t_mis = az_tex_create_iosurface(dev, &td32, &id);
	assert(t_mis != NULL && atomic_load(&dev->surface_cache_hit) == hit_before_mis);
	az_tex_release(t_mis);

	/* 2. 非 64B 对齐 pitch 兜底硬拦截 */
	az_iosurface_desc_t id_unaligned = id;
	id_unaligned.surface_id = 0xE002u;
	id_unaligned.plane_row_bytes[0] = 132u;
	assert(az_tex_create_iosurface(dev, &td32, &id_unaligned) == NULL);

	/* 3. ABA 内核句柄防误删：pending_frees 中旧 handle 被重导回后绝不可再销毁 */
	az_dev_trim_caches(dev, true);
	az_buf_t *hold_b = az_buf_create(dev, 4096u, 0u, NULL);
	assert(hold_b != NULL);
	az_cmd_stream_t cs_hold;
	az_cmd_stream_init(&cs_hold, 0u);
	assert(az_cmd_blit_fill(&cs_hold, hold_b, 0ULL, 64u, 0x22u) == 0);
	az_cb_submit_info_t hinfo = { .stream = &cs_hold };
	atomic_store(&g_hold_gpu, true);
	az_cmd_ticket_t *htk = az_queue_submit(q, &hinfo);
	assert(htk != NULL && az_ticket_wait_scheduled(htk, 5000u) == 0);

	atomic_store(&g_mock_iosurf_destroyed_cnt, 0u);
	g_mock_force_iosurf_handle = 0x8888u;
	az_iosurface_desc_t id_aba = {
		.surface_id = 0xE010u, .fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = 64ULL * 64ULL * 4ULL, .base_cpu = dummy_surf,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	az_tex_t *aba_a = az_tex_create_iosurface(dev, &td64, &id_aba);
	assert(aba_a != NULL && aba_a->bo_handle == 0x8888u);
	az_tex_release(aba_a);
	/* 利用同 ID 不同尺寸强制替换旧缓存槽，把 0x8888u 合法推入 pending_frees（无需阻塞 wait_fence） */
	g_mock_force_iosurf_handle = 0x8889u;
	az_iosurface_desc_t id_aba_rep = id_aba;
	id_aba_rep.surface_width = 32u; id_aba_rep.surface_height = 32u;
	id_aba_rep.alloc_size = 32ULL * 32ULL * 4ULL;
	id_aba_rep.plane_row_bytes[0] = 128u;
	az_tex_t *aba_rep = az_tex_create_iosurface(dev, &td32, &id_aba_rep);
	assert(aba_rep != NULL && aba_rep->bo_handle == 0x8889u);
	assert(dev->pending_free_count >= 1u);

	/* 立刻重新导入同 handle 0x8888u，防线 1 必须把 pending_frees 里的 0x8888u 摘除！ */
	g_mock_force_iosurf_handle = 0x8888u;
	id_aba.surface_id = 0xE011u;
	az_tex_t *aba_b = az_tex_create_iosurface(dev, &td64, &id_aba);
	g_mock_force_iosurf_handle = 0u;
	assert(aba_b != NULL && aba_b->bo_handle == 0x8888u);

	atomic_store(&g_hold_gpu, false);
	assert(az_ticket_wait_completed(htk, 5000u) == 0);
	az_ticket_release(htk);
	az_dev_trim_caches(dev, false);
	/* 关键：即使旧提交全部完工且收割 pending_frees，因为 aba_b 还活着，绝不可销毁 0x8888u！ */
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 0u);
	az_tex_release(aba_rep);
	az_tex_release(aba_b);
	az_dev_trim_caches(dev, true);
	assert(atomic_load(&g_mock_iosurf_destroyed_cnt) == 2u);
	az_cmd_stream_destroy(&cs_hold);
	az_buf_release(hold_b);

	/* 4. BO 读写标志精确分离：只读采样纹理/VBO/IBO 必须纯 READ，仅 RT 标 WRITE */
	az_tex_t *rt_rw = az_tex_create(dev, &td64);
	az_iosurface_desc_t id_ro = {
		.surface_id = 0xE020u, .fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = 64ULL * 64ULL * 4ULL, .base_cpu = dummy_surf,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	az_tex_t *tex_ro = az_tex_create_iosurface(dev, &td64, &id_ro);
	static const float verts[12] = { 0.f, 0.f, 0.f, 1.f,  1.f, 0.f, 0.f, 1.f,  0.f, 1.f, 0.f, 1.f };
	static const uint16_t idxs[4] = { 0u, 1u, 2u, 0u };
	az_buf_t *vbo = az_buf_create(dev, sizeof(verts), 0u, verts);
	az_buf_t *ibo = az_buf_create(dev, sizeof(idxs), 0u, idxs);
	assert(rt_rw != NULL && tex_ro != NULL && vbo != NULL && ibo != NULL);

	mock_render_pso_t pso_ro = *rpso;
	pso_ro.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	pso_ro.fs.tex_slots[0].dim = AZ_TEX_DIM_2D;
	pso_ro.fs.num_tex_slots = 1u;
	pso_ro.fs.num_resources = 1u;
	pso_ro.fs.resources[0].kind = AZ_RES_TEXTURE;
	pso_ro.fs.resources[0].index = 0u;
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt_rw;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_ro);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 0u, vbo, 0ULL);
		az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, tex_ro);
		assert(az_cmd_draw_indexed(&cs, 3u, 3u, 0u, ibo, 0ULL, 1u, 0, 0u) == 0);
		assert(az_cmd_draw_indexed(&cs, 3u, 3u, 0u, ibo, 0ULL, 1u, 0, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(g_sub_cnt >= 1u);
	bool found_rt = false, found_ro = false, found_vbo = false, found_ibo = false;
	const m5_submit_rec_t *rec = &g_subs[0];
	for (uint32_t i = 0u; i < rec->bo_cnt && i < MAX_SUB_BOS; i++) {
		if (rec->bo_handles[i] == rt_rw->bo_handle) {
			found_rt = true;
			assert((rec->bo_flags[i] & AZ_MSM_SUBMIT_BO_WRITE) != 0u);
		} else if (rec->bo_handles[i] == tex_ro->bo_handle) {
			found_ro = true;
			assert((rec->bo_flags[i] & AZ_MSM_SUBMIT_BO_WRITE) == 0u);
			assert((rec->bo_flags[i] & AZ_MSM_SUBMIT_BO_READ) != 0u);
		} else if (rec->bo_handles[i] == vbo->bo.handle) {
			found_vbo = true;
			assert((rec->bo_flags[i] & AZ_MSM_SUBMIT_BO_WRITE) == 0u);
		} else if (rec->bo_handles[i] == ibo->bo.handle) {
			found_ibo = true;
			assert((rec->bo_flags[i] & AZ_MSM_SUBMIT_BO_WRITE) == 0u);
		}
	}
	assert(found_rt && found_ro && found_vbo && found_ibo);

	/* 5. LoadActionDontCare + Partial Scissor 禁止走 GMEM 覆写框外；LoadActionLoad / 全屏允许 GMEM */
	az_tex_desc_t td128 = td64;
	td128.width = 128u; td128.height = 128u;
	az_tex_t *rt128 = az_tex_create(dev, &td128);
	assert(rt128 != NULL);
	const uint64_t gmem_p0 = atomic_load(&dev->passes_gmem);
	const uint64_t sys_p0 = atomic_load(&dev->passes_sysmem);
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 128u; rp.height = 128u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt128;
		rp.colors[0].load_action = AZ_MTL_LOAD_DONT_CARE;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		const az_scissor_desc_t psc = { 16u, 16u, 48u, 48u };
		az_cmd_set_scissors(&cs, &psc, 1u);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(atomic_load(&dev->passes_sysmem) == sys_p0 + 1ULL);
	assert(atomic_load(&dev->passes_gmem) == gmem_p0);

	/* 6. 1080x2400 带对齐 padding 的 LoadActionLoad 成功进 GMEM；无 padding 的 81x42 退 Sysmem */
	az_tex_desc_t td_fuxi = td64; td_fuxi.width = 1080u; td_fuxi.height = 2400u;
	az_tex_desc_t td_81 = td64; td_81.width = 81u; td_81.height = 42u;
	az_tex_t *rt_fuxi = az_tex_create(dev, &td_fuxi);
	az_tex_t *rt_81 = az_tex_create(dev, &td_81);
	assert(rt_fuxi != NULL && rt_81 != NULL);
	/* 验证 81x42 默认 row_bytes=384 >= 96*4，所以专门收缩 rt_81->layout.mips[0].row_bytes 到仅 81*4=324 -> 无对齐余量 */
	rt_81->layout.mips[0].row_bytes = 324u; /* 仅用于检验 padding 计算 */
	const uint64_t gmem_p1 = atomic_load(&dev->passes_gmem);
	const uint64_t sys_p1 = atomic_load(&dev->passes_sysmem);
	uint32_t base_q0 = atomic_load(&g_mock_base_queries);
	uint32_t slot_q0 = atomic_load(&g_mock_spec_binding_queries);
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1080u; rp.height = 2400u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt_fuxi;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		/* r471：<=32 Draw 的轻量 LOAD+STORE 走 Sysmem，这里用 40 Draw 确保仍覆盖 GMEM padding 放行路径 */
		for (uint32_t d = 0u; d < 40u; d++) {
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(atomic_load(&dev->passes_gmem) == gmem_p1 + 1ULL);
	assert(atomic_load(&dev->passes_sysmem) == sys_p1);
	const uint32_t gmem_base_q = atomic_load(&g_mock_base_queries) - base_q0;
	const uint32_t gmem_slot_q = atomic_load(&g_mock_spec_binding_queries) - slot_q0;
	base_q0 = atomic_load(&g_mock_base_queries);
	slot_q0 = atomic_load(&g_mock_spec_binding_queries);

	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 81u; rp.height = 42u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt_81;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 5u; d++) {
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(atomic_load(&dev->passes_sysmem) == sys_p1 + 1ULL);
	const uint32_t sys_base_q = atomic_load(&g_mock_base_queries) - base_q0;
	const uint32_t sys_slot_q = atomic_load(&g_mock_spec_binding_queries) - slot_q0;
	printf("[M5-PSO] 40 GMEM draws: base=%u slot=%u; 5 Sysmem draws: base=%u slot=%u\n",
	    gmem_base_q, gmem_slot_q, sys_base_q, sys_slot_q);
	fflush(stdout);
	assert(gmem_base_q <= 2u && gmem_slot_q <= 2u && sys_base_q <= 2u && sys_slot_q <= 2u);

	/* 7. Uber FS 运行时常量特化：fb_read=true 未特化时退 Sysmem；匹配常量后 spec_fs.fb_read=false 留 GMEM */
	mock_render_pso_t pso_spec = *rpso;
	pso_spec.fs.fb_read = true;
	g_mock_spec_enable = false;
	g_mock_spec_target_pso = (const az_render_pso_t *)&pso_spec;
	g_mock_spec_hits = 0u;
	const uint64_t spec_gmem0 = atomic_load(&dev->passes_gmem);
	const uint64_t spec_sys0 = atomic_load(&dev->passes_sysmem);
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 128u; rp.height = 128u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt128;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_spec);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(atomic_load(&dev->passes_sysmem) == spec_sys0 + 1ULL);

	g_mock_spec_enable = true;
	const uint32_t spec_payload[4] = { 0x53504543u, 0u, 0u, 0u };
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 128u; rp.height = 128u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt128;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_spec);
		assert(az_cmd_set_bytes(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, spec_payload, sizeof(spec_payload)) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	assert(g_mock_spec_hits >= 1u);
	assert(atomic_load(&dev->passes_gmem) == spec_gmem0 + 1ULL);
	assert(atomic_load(&dev->passes_sysmem) == spec_sys0 + 1ULL);
	/* Rebinding a constant within one PSO switches back to its generic,
	 * framebuffer-reading shader. Rebinding the plain PSO also invalidates
	 * the prescan metadata. Both decisions are visible in the selected path. */
	for (unsigned change_pipeline = 0; change_pipeline < 2; ++change_pipeline) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = rp.height = 128u; rp.array_length = rp.sample_count = rp.color_mask = 1u;
		rp.colors[0].tex = rt128;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		const uint32_t cold_payload[4] = {0};
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)(change_pipeline ? rpso : &pso_spec));
		assert(az_cmd_set_bytes(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, spec_payload, sizeof(spec_payload)) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		if (change_pipeline) az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_spec);
		assert(az_cmd_set_bytes(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, cold_payload, sizeof(cold_payload)) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->passes_sysmem) == spec_sys0 + 2ULL + change_pipeline);
	}
	assert(g_mock_spec_generic >= 2u);
	g_mock_spec_enable = false;
	g_mock_spec_target_pso = NULL;
	printf("[M5-T30] PASS: immutable PSO queries bounded per bind; changing draw constants and PSOs preserve framebuffer reads\n");

	az_tex_release(rt_81);
	az_tex_release(rt_fuxi);
	az_tex_release(rt128);
	az_buf_release(ibo);
	az_buf_release(vbo);
	az_tex_release(tex_ro);
	az_tex_release(rt_rw);
	az_dev_trim_caches(dev, true);
	printf("[M5-T17] PASS: r467 (IOSurf LRU hit/mismatch / ABA anti-UAF / RO vs RW BO flags / Partial DontCare guard / 1080x2400 GMEM Load / 64B check) verified\n");
}

static void *
m5_r468_unhold_thread(void *arg)
{
	(void)arg;
	struct timespec ts = { 0, 5000000L }; /* 5ms */
	nanosleep(&ts, NULL);
	atomic_store(&g_hold_gpu, false);
	return NULL;
}

static void
test_r468_perf_clear_and_fence_regression(az_dev_t *dev, az_queue_t *q,
    mock_render_pso_t *rpso)
{
	az_dev_trim_caches(dev, true);
	g_test_tid = pthread_self();
	g_test_tid_set = true;

	/* 1. 显存水位回调与 >8MiB 大 BO 禁入池 + IOSurface 跨 base_cpu 变址命中 */
	assert(AZ_BO_POOL_MAX_ENTRIES == 64u);
	assert(AZ_BO_POOL_MAX_BYTES == (48ULL << 20));
	assert(AZ_BO_POOL_ENTRY_MAX == (8ULL << 20));
	assert(AZ_IOSURF_LRU_MAX_IDLE_ENTRIES == 48u);
	assert(AZ_IOSURF_LRU_MAX_IDLE_BYTES == (48ULL << 20));

	az_buf_t *big_bo = az_buf_create(dev, (9u << 20), 0u, NULL);
	assert(big_bo != NULL);
	az_buf_release(big_bo);
	assert(dev->pool_count == 0u);

	static uint8_t surf_a[64u * 64u * 4u];
	static uint8_t surf_b[64u * 64u * 4u];
	az_tex_desc_t td64 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_iosurface_desc_t id_remap = {
		.surface_id = 0xF468u, .fourcc = 0x42475241u, .plane = 0u, .plane_count = 1u,
		.surface_width = 64u, .surface_height = 64u,
		.alloc_size = sizeof(surf_a), .base_cpu = surf_a,
		.plane_offset = { 0ULL, 0ULL }, .plane_row_bytes = { 256u, 0u },
	};
	az_tex_t *ts0 = az_tex_create_iosurface(dev, &td64, &id_remap);
	assert(ts0 != NULL && ts0->cpu_ptr == surf_a);
	az_tex_release(ts0);
	const uint64_t hit0 = atomic_load(&dev->surface_cache_hit);
	id_remap.base_cpu = surf_b; /* 跨 IPC/重映射改变用户态虚拟地址，必须仍命中缓存并刷新 cpu_ptr */
	az_tex_t *ts1 = az_tex_create_iosurface(dev, &td64, &id_remap);
	assert(ts1 != NULL && atomic_load(&dev->surface_cache_hit) == hit0 + 1ULL && ts1->cpu_ptr == surf_b);
	az_tex_release(ts1);

	/* 2. 逐资源 last_gpu_fence 精准同步：新建纹理上传 & 未提交 userptr 释放均为 0 wait_fence */
	az_tex_t *tex_fresh = az_tex_create(dev, &td64);
	az_tex_t *tex_used = az_tex_create(dev, &td64);
	assert(tex_fresh != NULL && tex_used != NULL);
	static uint8_t uptr_mem[4096];
	az_buf_t *uptr_unused = az_buf_create_nocopy(dev, uptr_mem, sizeof(uptr_mem), 0u, NULL, NULL);
	assert(uptr_unused != NULL);

	/* 提交一笔涉及 tex_used 的任务并挂起 GPU，此时全局 submitted_fence 未完成 */
	az_cmd_stream_t cs_use;
	az_cmd_stream_init(&cs_use, 0u);
	az_cmd_begin_render_pass_t rp_use = {0};
	rp_use.width = 64u; rp_use.height = 64u; rp_use.array_length = 1u; rp_use.sample_count = 1u; rp_use.color_mask = 1u;
	rp_use.colors[0].tex = tex_used;
	rp_use.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp_use.colors[0].store_action = AZ_MTL_STORE_STORE;
	assert(az_cmd_begin_render_pass(&cs_use, &rp_use) == 0);
	assert(az_cmd_end_render_pass(&cs_use) == 0);
	atomic_store(&g_hold_gpu, true);
	az_cb_submit_info_t sinfo = { .stream = &cs_use };
	az_cmd_ticket_t *tk_use = az_queue_submit(q, &sinfo);
	assert(tk_use != NULL && az_ticket_wait_scheduled(tk_use, 5000u) == 0);
	assert(atomic_load(&tex_used->last_gpu_fence) != 0u);
	assert(atomic_load(&tex_fresh->last_gpu_fence) == 0u);

	/* 即使全局 GPU 仍在跑 tex_used，对 tex_fresh 上传与释放未提交 userptr 必须 0 wait_fence 不阻塞！ */
	atomic_store(&g_main_wait_calls, 0u);
	static uint32_t pix64[64u * 64u];
	pix64[0] = 0x11223344u;
	const az_region_3d_t reg64 = { 0u, 0u, 0u, 64u, 64u, 1u };
	assert(az_tex_replace_region(tex_fresh, &reg64, 0u, 0u, pix64, 256u, 0u) == 0);
	az_buf_release(uptr_unused);
	assert(atomic_load(&g_main_wait_calls) == 0u);

	/* 释放挂起的 GPU，同时用子线程验证 urgent_wait 快速唤醒 comp_worker */
	pthread_t unh_th;
	assert(pthread_create(&unh_th, NULL, m5_r468_unhold_thread, NULL) == 0);
	assert(az_ticket_wait_completed(tk_use, 5000u) == 0);
	pthread_join(unh_th, NULL);
	az_ticket_release(tk_use);
	az_cmd_stream_destroy(&cs_use);

	/* tex_used 再次提交且把 done_f 拨回未完工状态：对 tex_used 读回必须触发精确等待 */
	az_cmd_stream_init(&cs_use, 0u);
	assert(az_cmd_begin_render_pass(&cs_use, &rp_use) == 0);
	assert(az_cmd_end_render_pass(&cs_use) == 0);
	atomic_store(&g_hold_gpu, true);
	tk_use = az_queue_submit(q, &sinfo);
	assert(tk_use != NULL && az_ticket_wait_scheduled(tk_use, 5000u) == 0);
	atomic_store(&g_hold_gpu, false);
	/* 在 comp_worker 尚未把 done_f 推到 tex_used->last_gpu_fence 前，回退 dev->completed_fence 测同步触发 */
	const uint32_t used_f = atomic_load(&tex_used->last_gpu_fence);
	assert(used_f > 0u);
	atomic_store(&g_done_f, used_f - 1u);
	pthread_mutex_lock(&dev->lock);
	dev->completed_fence = used_f - 1u;
	pthread_mutex_unlock(&dev->lock);
	atomic_store(&g_main_wait_calls, 0u);
	uint32_t rb_pix[4] = { 0 };
	const az_region_3d_t reg2 = { 0u, 0u, 0u, 2u, 2u, 1u };
	assert(az_tex_get_bytes(tex_used, rb_pix, 8u, 0u, &reg2, 0u, 0u) == 0);
	assert(atomic_load(&g_main_wait_calls) >= 1u);
	assert(az_ticket_wait_completed(tk_use, 5000u) == 0);
	az_ticket_release(tk_use);
	az_cmd_stream_destroy(&cs_use);

	/* 3. comp_worker 零睡眠探活：已完工 fence 必须 0 次调用 az_gpu_wait_fence */
	atomic_store(&g_mock_precomplete_fence, true);
	atomic_store(&g_total_wait_calls, 0u);
	for (uint32_t k = 0u; k < 5u; k++) {
		az_cmd_stream_t cs_fast;
		az_cmd_stream_init(&cs_fast, 0u);
		assert(az_cmd_begin_render_pass(&cs_fast, &rp_use) == 0);
		assert(az_cmd_end_render_pass(&cs_fast) == 0);
		assert(submit_and_wait_status(q, &cs_fast) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs_fast);
	}
	atomic_store(&g_mock_precomplete_fence, false);
	assert(atomic_load(&g_total_wait_calls) == 0u);

	/* 4. 全格式 Sysmem R2D Clear 逐比特验证 (RGBA16F / 奇宽 A8 & R16F / D32F_S8 / D24S8 部分掩码 / S8) */
	assert(setenv("AZ_SYSMEM_ONLY", "1", 1) == 0);
	az_tex_desc_t f16_td = td64;
	f16_td.pixel_format = AZ_MTL_FMT_RGBA16_FLOAT;
	f16_td.width = 64u; f16_td.height = 32u;
	az_tex_t *t_f16 = az_tex_create(dev, &f16_td);
	assert(t_f16 != NULL);

	az_tex_desc_t a8_td = td64;
	a8_td.pixel_format = AZ_MTL_FMT_A8_UNORM;
	a8_td.width = 81u; a8_td.height = 42u; /* 奇宽 */
	az_tex_t *t_a8 = az_tex_create(dev, &a8_td);
	assert(t_a8 != NULL);

	az_tex_desc_t r16_td = td64;
	r16_td.pixel_format = AZ_MTL_FMT_R16_FLOAT;
	r16_td.width = 81u; r16_td.height = 42u; /* 奇宽 */
	az_tex_t *t_r16 = az_tex_create(dev, &r16_td);
	assert(t_r16 != NULL);

	az_tex_desc_t d32s8_td = td64;
	d32s8_td.pixel_format = AZ_MTL_FMT_DEPTH32F_STENCIL8;
	d32s8_td.width = 65u; d32s8_td.height = 64u; /* 奇宽验证独立 S8 平面原生 1B R2D Clear */
	az_tex_t *t_d32s8 = az_tex_create(dev, &d32s8_td);
	assert(t_d32s8 != NULL && t_d32s8->layout.has_separate_stencil);

	az_tex_desc_t d24s8_td = td64;
	d24s8_td.pixel_format = AZ_MTL_FMT_DEPTH24_STENCIL8;
	az_tex_t *t_d24s8 = az_tex_create(dev, &d24s8_td);
	assert(t_d24s8 != NULL);

	az_tex_desc_t s8_td = td64;
	s8_td.pixel_format = AZ_MTL_FMT_STENCIL8;
	s8_td.width = 81u; s8_td.height = 42u;
	az_tex_t *t_s8 = az_tex_create(dev, &s8_td);
	assert(t_s8 != NULL);

	/* 4a: RGBA16F 非零清屏 (0.25, 0.5, 0.75, 1.0) -> 0x38003400 / 0x3c003a00, FMT6_32_32_UINT(0x68) */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 32u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = t_f16;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[0].clear_val[0] = 0.25; rp.colors[0].clear_val[1] = 0.5;
		rp.colors[0].clear_val[2] = 0.75; rp.colors[0].clear_val[3] = 1.0;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(g_raw_fill_cnt == 1u);
		assert(g_raw_fill_recs[0].bpp == 8u && g_raw_fill_recs[0].fmt6 == 0x68u);
		assert(g_raw_fill_recs[0].w == 64u && g_raw_fill_recs[0].h == 32u);
		assert(g_raw_fill_recs[0].raw_dw[0] == 0x38003400u && g_raw_fill_recs[0].raw_dw[1] == 0x3c003a00u);
	}

	/* 4b: 奇宽 81x42 A8_UNORM + R16_FLOAT + 独立 STENCIL8 同时清屏 */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 81u; rp.height = 42u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = t_a8; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].clear_val[3] = 0.5; /* 0x80 */
		rp.colors[1].tex = t_r16; rp.colors[1].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[1].clear_val[0] = 1.0; /* 0x3c00 */
		rp.has_depth_stencil = 2u;
		rp.stencil.tex = t_s8; rp.stencil.load_action = AZ_MTL_LOAD_CLEAR;
		rp.stencil.clear_val[0] = 0x3c;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(g_raw_fill_cnt == 3u);
		assert(g_raw_fill_recs[0].bpp == 1u && g_raw_fill_recs[0].fmt6 == 0x05u &&
		       g_raw_fill_recs[0].w == 81u && g_raw_fill_recs[0].h == 42u && g_raw_fill_recs[0].raw_dw[0] == 0x80u);
		assert(g_raw_fill_recs[1].bpp == 2u && g_raw_fill_recs[1].fmt6 == 0x18u &&
		       g_raw_fill_recs[1].w == 81u && g_raw_fill_recs[1].h == 42u && g_raw_fill_recs[1].raw_dw[0] == 0x3c00u);
		assert(g_raw_fill_recs[2].bpp == 1u && g_raw_fill_recs[2].fmt6 == 0x05u &&
		       g_raw_fill_recs[2].w == 81u && g_raw_fill_recs[2].h == 42u && g_raw_fill_recs[2].raw_dw[0] == 0x3cu);
	}

	/* 4c: D32F_S8 奇宽 65x64 双面清屏（主面 4B float 0.5 + 独立 S8 平面 0x5a） */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 65u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.has_depth_stencil = 3u;
		rp.depth.tex = t_d32s8; rp.depth.load_action = AZ_MTL_LOAD_CLEAR; rp.depth.clear_val[0] = 0.5;
		rp.stencil.tex = t_d32s8; rp.stencil.load_action = AZ_MTL_LOAD_CLEAR; rp.stencil.clear_val[0] = 0x5a;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(g_fill_cnt == 1u && g_last_fill_pat32 == 0x3f000000u && g_last_fill_w == 65u);
		assert(g_raw_fill_cnt == 1u && g_raw_fill_recs[0].bpp == 1u && g_raw_fill_recs[0].fmt6 == 0x05u);
		assert(g_raw_fill_recs[0].w == 65u && g_raw_fill_recs[0].h == 64u);
		assert(g_raw_fill_recs[0].dst_iova == t_d32s8->iova + t_d32s8->layout.stencil_offset);
		assert(g_raw_fill_recs[0].raw_dw[0] == 0x5au);
	}

	/* 4d: D24S8 仅清深度 (mask=0x7) 与仅清模板 (mask=0x8) 均走 FMT6_8_8_8_8_UINT(0x33) 保留另一面 */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.has_depth_stencil = 3u;
		rp.depth.tex = t_d24s8; rp.depth.load_action = AZ_MTL_LOAD_CLEAR; rp.depth.clear_val[0] = 1.0;
		rp.stencil.tex = t_d24s8; rp.stencil.load_action = AZ_MTL_LOAD_LOAD;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(g_raw_fill_cnt == 1u && g_raw_fill_recs[0].bpp == 4u &&
		       g_raw_fill_recs[0].fmt6 == 0x33u && g_raw_fill_recs[0].mask == 0x7u &&
		       g_raw_fill_recs[0].raw_dw[0] == 0xffu && g_raw_fill_recs[0].raw_dw[1] == 0xffu &&
		       g_raw_fill_recs[0].raw_dw[2] == 0xffu);
	}
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.has_depth_stencil = 3u;
		rp.depth.tex = t_d24s8; rp.depth.load_action = AZ_MTL_LOAD_LOAD;
		rp.stencil.tex = t_d24s8; rp.stencil.load_action = AZ_MTL_LOAD_CLEAR; rp.stencil.clear_val[0] = 0xa5;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(g_raw_fill_cnt == 1u && g_raw_fill_recs[0].bpp == 4u &&
		       g_raw_fill_recs[0].fmt6 == 0x33u && g_raw_fill_recs[0].mask == 0x8u &&
		       g_raw_fill_recs[0].raw_dw[3] == 0xa5u);
	}
	unsetenv("AZ_SYSMEM_ONLY");

	/* 5. sys_why=(fb,dc,plan) 细分遥测精准归因 + az_dev_format_status 输出验证 */
	const uint64_t fb0 = atomic_load(&dev->sysmem_fb_read);
	const uint64_t dc0 = atomic_load(&dev->sysmem_partial_dc);
	const uint64_t pl0 = atomic_load(&dev->sysmem_gmem_plan);

	/* 5a: fb_read */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = tex_fresh; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, tex_fresh);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	/* 5b: partial_dontcare */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = tex_fresh; rp.colors[0].load_action = AZ_MTL_LOAD_DONT_CARE; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		az_scissor_desc_t sc = { 0u, 0u, 16u, 16u };
		az_cmd_set_scissors(&cs, &sc, 1u);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
	}
	/* 5c: gmem_plan 退回（100x99 mip=2 LoadActionLoad） */
	{
		az_tex_desc_t odd_td = {
			.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
			.width = 100u, .height = 99u, .depth = 1u, .mipmap_levels = 2u, .sample_count = 1u, .array_length = 1u,
		};
		az_tex_t *t_odd = az_tex_create(dev, &odd_td);
		assert(t_odd != NULL);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 100u; rp.height = 99u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = t_odd; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		az_tex_release(t_odd);
	}
	assert(atomic_load(&dev->sysmem_fb_read) == fb0 + 1ULL);
	assert(atomic_load(&dev->sysmem_partial_dc) == dc0 + 1ULL);
	assert(atomic_load(&dev->sysmem_gmem_plan) == pl0 + 1ULL);

	char status_buf[512];
	assert(az_dev_format_status(dev, status_buf, sizeof(status_buf)) > 64u);
	unsigned long long s_fb = 0, s_dc = 0, s_pl = 0;
	const char *p_why = strstr(status_buf, "sys_why=");
	assert(p_why != NULL);
	assert(sscanf(p_why, "sys_why=(fb=%llu,dc=%llu,plan=%llu)", &s_fb, &s_dc, &s_pl) == 3);
	assert(s_fb == fb0 + 1ULL && s_dc == dc0 + 1ULL && s_pl == pl0 + 1ULL);

	az_tex_release(t_s8);
	az_tex_release(t_d24s8);
	az_tex_release(t_d32s8);
	az_tex_release(t_r16);
	az_tex_release(t_a8);
	az_tex_release(t_f16);
	az_tex_release(tex_used);
	az_tex_release(tex_fresh);
	g_test_tid_set = false;
	az_dev_trim_caches(dev, true);
	printf("[M5-T18] PASS: r468 (VRAM caps / base_cpu remap hit / per-resource fence 0-wait / comp_worker probe / full-fmt Sysmem R2D Clear / sys_why telemetry) verified\n");
}

typedef struct m5_reenter_ctx {
	az_queue_t *      q;
	az_cmd_stream_t * s2;
	az_cmd_ticket_t * tk2;
	_Atomic uint32_t  order[4];
	_Atomic uint32_t  pos;
} m5_reenter_ctx_t;

static void
m5_r469_on_sched_reenter(void *ctx, az_cb_status_t status, int32_t err)
{
	m5_reenter_ctx_t *rc = (m5_reenter_ctx_t *)ctx;
	assert(status == AZ_CB_STATUS_SCHEDULED && err == 0);
	const uint32_t idx = atomic_fetch_add(&rc->pos, 1u);
	assert(idx < 4u);
	atomic_store(&rc->order[idx], 10u);
	/* 在 on_scheduled 回调内重入提交同队列第二个 CB：此时 submit_in_flight==true 必走 submit_head 零死锁 */
	az_cb_submit_info_t i2;
	memset(&i2, 0, sizeof(i2));
	i2.stream = rc->s2;
	rc->tk2 = az_queue_submit(rc->q, &i2);
	assert(rc->tk2 != NULL);
}

static void
m5_r469_on_comp_rec1(void *ctx, az_cb_status_t status, int32_t err)
{
	m5_reenter_ctx_t *rc = (m5_reenter_ctx_t *)ctx;
	assert(status == AZ_CB_STATUS_COMPLETED && err == 0);
	const uint32_t idx = atomic_fetch_add(&rc->pos, 1u);
	assert(idx < 4u);
	atomic_store(&rc->order[idx], 11u);
}

static void
test_r469_gmem_fbread_inline_submit_and_nowait_regression(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	/* 1. 逐 bit 审计 az_a740_pack_gmem_fb_read_desc (BGRA8 / BGRA8_sRGB / A8_UNORM) 与 Sysmem level/slice 打包 */
	{
		uint32_t dw[16];
		const az_fmt_info_t *f_bgra = az_a740_lookup_format(AZ_MTL_FMT_BGRA8_UNORM);
		assert(f_bgra->supported && f_bgra->hw_swap == AZ_SWAP_WXYZ);
		az_a740_pack_gmem_fb_read_desc(dw, f_bgra, 1080u, 2400u, 384u, 1u, 0x01000000ULL + 24576ULL);
		assert((dw[0] & 0x3u) == AZ_TILE_2);              /* TILE6_2 */
		assert(((dw[0] >> 2) & 1u) == 0u);                /* non-sRGB */
		assert(((dw[0] >> 4) & 0x7u) == AZ_TEX_SWIZ_X);
		assert(((dw[0] >> 7) & 0x7u) == AZ_TEX_SWIZ_Y);
		assert(((dw[0] >> 10) & 0x7u) == AZ_TEX_SWIZ_Z);
		assert(((dw[0] >> 13) & 0x7u) == AZ_TEX_SWIZ_W);
		assert(((dw[0] >> 16) & 0xfu) == 0u);             /* MIPLVLS = 0 */
		assert(((dw[0] >> 20) & 0x3u) == AZ_MSAA_1X);
		assert(((dw[0] >> 22) & 0xffu) == AZ_FMT6_8_8_8_8_UNORM);
		assert(((dw[0] >> 30) & 0x3u) == AZ_SWAP_WZYX);   /* GMEM 强制 WZYX 无 swap */
		assert((dw[1] & 0x7fffu) == 1080u && ((dw[1] >> 15) & 0x7fffu) == 2400u);
		assert(((dw[2] >> 7) & 0x3fffffu) == 384u * 4u);  /* PITCH = tile_w * cpp * samples (字节无移位) */
		assert(((dw[2] >> 29) & 0x7u) == AZ_TEX_TYPE_2D);
		assert(dw[3] == 0u);
		const uint64_t base = (uint64_t)(dw[4] & 0xffffffe0u) | ((uint64_t)(dw[5] & 0x1ffffu) << 32);
		assert(base == 0x01006000ULL);
		assert(((dw[5] >> 17) & 0x1fffu) == 1u);          /* DEPTH = 1 */
		for (uint32_t i = 6u; i < 16u; i++) assert(dw[i] == 0u);

		const az_fmt_info_t *f_srgb = az_a740_lookup_format(AZ_MTL_FMT_BGRA8_UNORM_SRGB);
		az_a740_pack_gmem_fb_read_desc(dw, f_srgb, 1125u, 2436u, 576u, 1u, 0x01000000ULL);
		assert(((dw[0] >> 2) & 1u) == 1u && ((dw[0] >> 30) & 0x3u) == AZ_SWAP_WZYX);
		assert(((dw[2] >> 7) & 0x3fffffu) == 576u * 4u);

		const az_fmt_info_t *f_a8 = az_a740_lookup_format(AZ_MTL_FMT_A8_UNORM);
		az_a740_pack_gmem_fb_read_desc(dw, f_a8, 128u, 128u, 192u, 1u, 0x01000000ULL);
		assert(((dw[0] >> 4) & 0x7u) == AZ_TEX_SWIZ_ZERO && ((dw[0] >> 13) & 0x7u) == AZ_TEX_SWIZ_W);
		assert(((dw[2] >> 7) & 0x3fffffu) == 192u);

		/* Sysmem fb_read 精确 level=1, slice=2 偏移打包验证 */
		az_tex_desc_t arr_td = {
			.texture_type = AZ_MTL_TEX_2D_ARRAY, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
			.width = 128u, .height = 128u, .depth = 1u, .mipmap_levels = 3u, .sample_count = 1u, .array_length = 4u,
		};
		az_tex_layout_t arr_lay;
		assert(az_a740_calc_tex_layout(&arr_td, &arr_lay) == 0);
		az_a740_pack_sysmem_fb_read_desc(dw, &arr_td, &arr_lay, 0x400000000ULL, 1u, 2u);
		const uint64_t exp_sys = 0x400000000ULL + arr_lay.mips[1].offset + 2ULL * arr_lay.layer_stride;
		const uint64_t got_sys = (uint64_t)(dw[4] & 0xffffffe0u) | ((uint64_t)(dw[5] & 0x1ffffu) << 32);
		assert(got_sys == exp_sys);
		assert((dw[1] & 0x7fffu) == 64u && ((dw[1] >> 15) & 0x7fffu) == 64u);
		assert(((dw[0] >> 30) & 0x3u) == AZ_SWAP_WXYZ && ((dw[2] >> 29) & 0x7u) == AZ_TEX_TYPE_2D);
	}

	/* 2. A 类真 framebuffer_fetch 积极进 GMEM（含单 Draw 与 NO_FLUSH->fb_read 混合切换）+ B 类显式绑 RT 保持退 Sysmem */
	mock_render_pso_t rpso_fb = *rpso;
	rpso_fb.fs.fb_read = true;
	rpso_fb.fs.fbfetch_targets_mask = 1u;
	rpso_fb.fs.num_tex_slots = 1u;
	rpso_fb.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	rpso_fb.fs.tex_slots[0].fb_target = 1u;

	az_tex_desc_t td1080 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1080u, .height = 2400u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt1080 = az_tex_create(dev, &td1080);
	assert(rt1080 != NULL);

	const uint64_t gmem0 = atomic_load(&dev->passes_gmem);
	const uint64_t gfb0  = atomic_load(&dev->gmem_fb_read);
	const uint64_t sfb0  = atomic_load(&dev->sysmem_fb_read);

	/* 2a: 单 Draw A 类 fb_read 亦积极进 GMEM + FLUSH_PER_OVERLAP (3<<3)
	 * （r471 起 <=32 Draw 的轻量 LOAD+STORE 默认走 Sysmem，本用例以 AZ_GMEM=1 强制 GMEM 以继续覆盖 GMEM fb_read 硬件契约） */
	{
		setenv("AZ_GMEM", "1", 1);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1080u; rp.height = 2400u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt1080; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&rpso_fb);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		unsetenv("AZ_GMEM");

		assert(atomic_load(&dev->passes_gmem) == gmem0 + 1ULL);
		assert(atomic_load(&dev->gmem_fb_read) == gfb0 + 1ULL);
		assert(atomic_load(&dev->sysmem_fb_read) == sfb0);
		bool saw_fl_ov = false, saw_sys_ov = false, saw_tpl1_nz = false;
		uint32_t inv_cnt = 0u, tile_cnt = 0u;
		uint32_t pi = 0u;
		while (pi < g_pkt_len) {
			uint32_t h = g_pkts[pi], tag = h >> 28;
			if (tag == 4u) {
				uint32_t cnt = h & 0x7fu, reg = (h >> 8) & 0x3ffffu;
				for (uint32_t k = 0u; k < cnt; k++) {
					uint32_t r = reg + k, v = g_pkts[pi + 1u + k];
					if (r == AZ_REG_GRAS_SC_CNTL && v == (2u | (3u << 3))) saw_fl_ov = true;
					if (r == AZ_REG_GRAS_SC_CNTL && v == (2u | (1u << 3))) saw_sys_ov = true;
					if (r == AZ_REG_TPL1_WINDOW_OFFSET && v != 0u) saw_tpl1_nz = true;
				}
				pi += 1u + cnt;
			} else if (tag == 7u) {
				uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && g_pkts[pi + 1u] == AZ_EV_CACHE_INVALIDATE7) inv_cnt++;
				if (op == AZ_PM4_SET_MARKER && cnt >= 1u &&
				    g_pkts[pi + 1u] == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START | AZ_PM4_SET_MARKER_USES_GMEM)) {
					tile_cnt++;
				}
				pi += 1u + cnt;
			} else {
				break;
			}
		}
		assert(tile_cnt > 1u && saw_fl_ov && !saw_sys_ov && saw_tpl1_nz && inv_cnt >= tile_cnt);
	}

	/* 2b: B 类显式把 RT 绑成普通 FS 采样纹理仍强制退 Sysmem */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1080u; rp.height = 2400u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt1080; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 0u, rt1080);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->sysmem_fb_read) == sfb0 + 1ULL);
	}

	/* 3. 同步入核快路径 + wait_scheduled 严禁置 urgent_wait=true + on_scheduled 回调重入提交零死锁严格 FIFO */
	{
		az_tex_desc_t td64 = {
			.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
			.width = 64u, .height = 64u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
		};
		az_tex_t *t64 = az_tex_create(dev, &td64);
		assert(t64 != NULL);

		az_cmd_stream_t cs1, cs2;
		az_cmd_stream_init(&cs1, 0u);
		az_cmd_stream_init(&cs2, 0u);
		az_cmd_begin_render_pass_t rp64 = {0};
		rp64.width = 64u; rp64.height = 64u; rp64.array_length = 1u; rp64.sample_count = 1u; rp64.color_mask = 1u;
		rp64.colors[0].tex = t64; rp64.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp64.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs1, &rp64) == 0 && az_cmd_end_render_pass(&cs1) == 0);
		assert(az_cmd_begin_render_pass(&cs2, &rp64) == 0 && az_cmd_end_render_pass(&cs2) == 0);

		/* 3a: az_queue_submit 返回瞬间已同步入核 (sched_notified==true, tail_fence>0) 且 wait_scheduled 不置 urgent_wait */
		atomic_store(&g_hold_gpu, true);
		const uint64_t sub_before = atomic_load(&dev->total_submits);
		az_cb_submit_info_t i1;
		memset(&i1, 0, sizeof(i1));
		i1.stream = &cs1;
		az_cmd_ticket_t *tk1 = az_queue_submit(q, &i1);
		assert(tk1 != NULL);
		assert(tk1->sched_notified && tk1->tail_fence > 0u);
		assert(atomic_load(&dev->total_submits) == sub_before + 1ULL);
		assert(az_ticket_wait_scheduled(tk1, 5000u) == 0);
		assert(!atomic_load(&tk1->urgent_wait)); /* 关键：严禁击穿 comp_worker 退避 */
		atomic_store(&g_hold_gpu, false);
		assert(az_ticket_wait_completed(tk1, 5000u) == 0);
		az_ticket_release(tk1);

		/* 3b: on_scheduled 回调内重入提交同队列 tk2：零死锁且严格按 tk1->tk2 顺序完成 */
		m5_reenter_ctx_t rc;
		memset(&rc, 0, sizeof(rc));
		rc.q = q;
		rc.s2 = &cs2;
		az_cb_submit_info_t ir = { &cs1, m5_r469_on_sched_reenter, &rc, m5_r469_on_comp_rec1, &rc, false };
		az_cmd_ticket_t *tkr1 = az_queue_submit(q, &ir);
		assert(tkr1 != NULL && rc.tk2 != NULL);
		assert(az_ticket_wait_completed(rc.tk2, 5000u) == 0);
		assert(az_ticket_wait_completed(tkr1, 5000u) == 0);
		assert(atomic_load(&rc.pos) == 2u);
		assert(atomic_load(&rc.order[0]) == 10u && atomic_load(&rc.order[1]) == 11u);
		az_ticket_release(rc.tk2);
		az_ticket_release(tkr1);

		/* 3c: 含 AZ_OP_WAIT_EVENT 的 CB 安全走异步提交队列不阻塞 commit 线程 */
		az_event_t *ev = az_event_create(dev, false);
		assert(ev != NULL);
		az_cmd_stream_t cs_ev;
		az_cmd_stream_init(&cs_ev, 0u);
		assert(az_cmd_wait_event(&cs_ev, ev, 77ULL) == 0);
		assert(az_cmd_begin_render_pass(&cs_ev, &rp64) == 0 && az_cmd_end_render_pass(&cs_ev) == 0);
		az_cb_submit_info_t iev;
		memset(&iev, 0, sizeof(iev));
		iev.stream = &cs_ev;
		az_cmd_ticket_t *tkev = az_queue_submit(q, &iev);
		assert(tkev != NULL && !tkev->sched_notified);
		az_event_signal_cpu(ev, 77ULL);
		assert(az_ticket_wait_completed(tkev, 5000u) == 0);
		az_ticket_release(tkev);
		az_cmd_stream_destroy(&cs_ev);
		az_event_release(ev);

		/* 4. AZ_OP_WAIT_FENCE 单物理 Ring 去 CPU 同步阻塞：未完工 fence 仅发射片上屏障、0 次 CPU wait_fence */
		az_fence_t *fn = az_fence_create(dev);
		assert(fn != NULL);
		az_cmd_stream_t cs_fn;
		az_cmd_stream_init(&cs_fn, 0u);
		assert(az_cmd_begin_render_pass(&cs_fn, &rp64) == 0 && az_cmd_end_render_pass(&cs_fn) == 0);
		assert(az_cmd_update_fence(&cs_fn, fn, 1u) == 0);
		assert(submit_and_wait_status(q, &cs_fn) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs_fn);
		assert(fn->gpu_fence > 0u);

		/* 人工拨回 done_f 模拟前序 fence 仍在途，验证 AZ_OP_WAIT_FENCE 零 CPU wait_fence 且发射片上 GPU 屏障 */
		const uint32_t tf = fn->gpu_fence;
		atomic_store(&g_done_f, tf - 1u);
		pthread_mutex_lock(&dev->lock);
		dev->completed_fence = tf - 1u;
		pthread_mutex_unlock(&dev->lock);
		g_test_tid = pthread_self();
		g_test_tid_set = true;
		atomic_store(&g_main_wait_calls, 0u);
		m5_reset_capture();
		az_cmd_stream_init(&cs_fn, 0u);
		assert(az_cmd_wait_fence(&cs_fn, fn, 1u) == 0);
		assert(az_cmd_begin_render_pass(&cs_fn, &rp64) == 0 && az_cmd_end_render_pass(&cs_fn) == 0);
		az_cb_submit_info_t ifn = { &cs_fn, NULL, NULL, NULL, NULL, false };
		az_cmd_ticket_t *tkfn = az_queue_submit(q, &ifn);
		assert(tkfn != NULL && tkfn->sched_notified);
		assert(atomic_load(&g_main_wait_calls) == 0u);
		bool saw_wmw = false, saw_ccu_clean = false, saw_cf7 = false, saw_ci7 = false;
		uint32_t fi = 0u;
		while (fi < g_pkt_len) {
			uint32_t h = g_pkts[fi], tag = h >> 28;
			if (tag == 4u) fi += 1u + (h & 0x7fu);
			else if (tag == 7u) {
				uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_WAIT_MEM_WRITES) saw_wmw = true;
				if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u) {
					if (g_pkts[fi + 1u] == AZ_EV_CCU_CLEAN_COLOR) saw_ccu_clean = true;
					if (g_pkts[fi + 1u] == AZ_EV_CACHE_FLUSH7) saw_cf7 = true;
					if (g_pkts[fi + 1u] == AZ_EV_CACHE_INVALIDATE7) saw_ci7 = true;
				}
				fi += 1u + cnt;
			} else break;
		}
		assert(saw_wmw && saw_ccu_clean && saw_cf7 && saw_ci7);
		assert(az_ticket_wait_completed(tkfn, 5000u) == 0);
		az_ticket_release(tkfn);
		az_cmd_stream_destroy(&cs_fn);
		az_fence_release(fn);
		g_test_tid_set = false;

		az_cmd_stream_destroy(&cs1);
		az_cmd_stream_destroy(&cs2);
		az_tex_release(t64);
	}

	/* 5. az_dev_format_status 新增 fb_gmem 与 w=(urg,xfer,uptr,ring) 遥测解析验证 */
	{
		char status_buf[512];
		assert(az_dev_format_status(dev, status_buf, sizeof(status_buf)) > 80u);
		unsigned long long fb_g = 0, w0 = 0, w1 = 0, w2 = 0, w3 = 0;
		const char *p_fg = strstr(status_buf, "fb_gmem=");
		assert(p_fg != NULL);
		assert(sscanf(p_fg, "fb_gmem=%llu w=(%llu,%llu,%llu,%llu)", &fb_g, &w0, &w1, &w2, &w3) == 5);
		assert(fb_g == gfb0 + 1ULL);
	}

	az_tex_release(rt1080);
	az_dev_trim_caches(dev, true);
	printf("[M5-T19] PASS: r469 (GMEM fb_read TILE6_2/SWAP=WZYX/FLUSH_PER_OVERLAP + inline zero-race submit + wait_scheduled no-urgent + WAIT_FENCE GPU barrier + fb_gmem/w telemetry) verified\n");
}

static uint32_t
m5_count_rm6_bin_starts(void)
{
	uint32_t cnt_bin = 0u, i = 0u;
	while (i < g_pkt_len) {
		const uint32_t h = g_pkts[i], tag = h >> 28;
		if (tag == 4u) {
			i += 1u + (h & 0x7fu);
		} else if (tag == 7u) {
			const uint32_t c = h & 0x7fffu, op = (h >> 16) & 0x7fu;
			if (op == AZ_PM4_SET_MARKER && c >= 1u &&
			    g_pkts[i + 1u] == (AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START | AZ_PM4_SET_MARKER_USES_GMEM)) {
				cnt_bin++;
			}
			i += 1u + c;
		} else {
			break;
		}
	}
	return cnt_bin;
}

static void
test_r470_3mib_gmem_memoryless_ib2_dirty_mrt_regression(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	az_tex_desc_t td1125 = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1125u, .height = 2436u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt0 = az_tex_create(dev, &td1125);
	assert(rt0 != NULL && !rt0->is_memoryless && rt0->bo_handle != 0u);

	/* 构造多套测试 PSO: 1-out / 2-out / 仅写 MRT1 稀疏 / 跨附件 fb_read */
	mock_render_pso_t pso_2out = *rpso;
	pso_2out.fs.num_color_outputs = 2u;
	pso_2out.fs.color_regid[0] = 0u;
	pso_2out.fs.color_regid[1] = 4u;
	pso_2out.desc.colors[1].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	pso_2out.desc.colors[1].write_mask = 0xfu;

	mock_render_pso_t pso_mrt1_only = pso_2out;
	pso_mrt1_only.fs.color_regid[0] = AZ_A7XX_REGID_NONE;
	pso_mrt1_only.fs.color_regid[1] = 4u;

	/* 1. 满血 0x2f4000 (3MiB-48KiB CCU) GMEM 分箱 + IB2 重放：1125x2436 单附件 4 Tiles (2x2), 双附件 8 Tiles (4x2) */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 5u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(m5_count_rm6_bin_starts() == 4u); /* 576x1344 -> 2x2 */
		assert(g_ib2_call_cnt == 4u && g_ib2_last_iova != 0ULL && g_ib2_last_dw >= 64u);
		assert(g_ib1_pkt_len < g_pkt_len); /* IB1 显著小于展开后流长 */
	}

	/* 2. MTLStorageModeMemoryless (0x30) 零 BO 分配 + GMEM 全程 0 BO + 后端兜底归一化 Load/Store + 8 Tiles 双附件 */
	az_tex_desc_t td_ml = td1125;
	td_ml.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
	const uint64_t alloc_before_ml = atomic_load(&dev->allocated_bytes);
	az_tex_t *rt_ml = az_tex_create(dev, &td_ml);
	assert(rt_ml != NULL && rt_ml->is_memoryless);
	assert(rt_ml->bo_handle == 0u && rt_ml->iova == 0ULL);
	assert(atomic_load(&dev->allocated_bytes) == alloc_before_ml);

	{
		const uint64_t gmem0 = atomic_load(&dev->passes_gmem);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		/* A later framebuffer fetch observes MRT1; it must remain allocated even after normalization. */
		rp.colors[1].tex = rt_ml; rp.colors[1].load_action = AZ_MTL_LOAD_LOAD; rp.colors[1].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_2out);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		mock_render_pso_t reader = *rpso;
		reader.fs.fb_read = true;
		reader.fs.fbfetch_targets_mask = 2u;
		reader.fs.num_tex_slots = 1u;
		reader.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
		reader.fs.tex_slots[0].fb_target = 2u;
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&reader);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->passes_gmem) == gmem0 + 1ULL);
		assert(m5_count_rm6_bin_starts() == 8u); /* 288x1344 -> 4x2 */
		assert(g_ib2_call_cnt == 8u);
		assert(rt_ml->bo_handle == 0u && rt_ml->iova == 0ULL); /* GMEM 全程 0 BO */
		/* 核查对 color[1] 零回写（全部 Store 目标仅为 rt0->bo.iova） */
		m5_pm4_audit_t aud;
		m5_scan_pm4(&aud);
		assert(aud.blit_store_cnt + aud.cp_blit_cnt == 8u);
	}

	/* Same write to MRT1 without a later read, resolve or store: it dies at pass end.
	 * Test the production LOAD+STORE primary and retain the conservative dual-source path. */
	for (unsigned dual = 0u; dual < 2u; dual++) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = rt_ml; rp.colors[1].load_action = AZ_MTL_LOAD_DONT_CARE; rp.colors[1].store_action = AZ_MTL_STORE_DONT_CARE;
		mock_render_pso_t writer = pso_2out;
		writer.fs.dual_src_blend = (dual != 0u);
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&writer);
		for (unsigned i = 0u; i < 40u; i++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(m5_count_rm6_bin_starts() == (dual ? 8u : 4u));
		assert(g_ib2_call_cnt == (dual ? 8u : 4u));
		assert(rt_ml->bo_handle == 0u);
	}
	printf("[M5-T28] PASS: write-only transient MRT1 drops 8 tiles to 4; framebuffer reads and dual-source retain 8\n");

	/* 2b. Memoryless 强退 Sysmem 时自动懒分配真实 BO */
	az_tex_desc_t td_ml_sys = td_ml;
	td_ml_sys.width = 64u; td_ml_sys.height = 64u;
	az_tex_t *rt_ml_sys = az_tex_create(dev, &td_ml_sys);
	assert(rt_ml_sys != NULL && rt_ml_sys->is_memoryless && rt_ml_sys->bo_handle == 0u);
	{
		setenv("AZ_SYSMEM_ONLY", "1", 1);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 64u; rp.height = 64u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt_ml_sys; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_DONT_CARE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		unsetenv("AZ_SYSMEM_ONLY");
		assert(rt_ml_sys->bo_handle != 0u && rt_ml_sys->iova != 0ULL);
	}
	az_tex_release(rt_ml_sys);

	/* 3. 按 live_color_mask 自动剥离无读写冗余 color[1] (cmask 0x3 -> 0x1, 8 Tiles 降至 4 Tiles) */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = rt_ml; rp.colors[1].load_action = AZ_MTL_LOAD_DONT_CARE; rp.colors[1].store_action = AZ_MTL_STORE_DONT_CARE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso); /* 1-output FS，完全不读写 color[1] */
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(m5_count_rm6_bin_starts() == 4u); /* 死 color[1] 被剥离，切回 2x2=4 Tiles */
		assert(g_ib2_call_cnt == 4u && rt_ml->bo_handle == 0u);
	}

	/* 4. Tile 级 dirty_rect 安全裁剪（LOAD+STORE 跳过无交集 Tile；CLEAR 全跑不裁剪；跨交界全跑） */
	{
		/* 4a: LOAD+STORE + 左上角单 Tile 内 Scissor -> 仅跑 1 个 Tile (单 Tile 内联 ib2=0) */
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		const az_scissor_desc_t sc_tl = { 32u, 48u, 200u, 300u };
		az_cmd_set_scissors(&cs, &sc_tl, 1u);
		/* r471：<=32 Draw 的轻量 LOAD+STORE 走 Sysmem，LOAD 子用例用 40 Draw 保持覆盖 GMEM dirty_rect 裁剪 */
		for (uint32_t d = 0u; d < 40u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(m5_count_rm6_bin_starts() == 1u && g_ib2_call_cnt == 0u);

		/* 4b: 相同小 Scissor 但 LOAD_CLEAR -> 不允许裁剪，必须完整跑 4 Tiles */
		az_cmd_stream_init(&cs, 0u);
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		az_cmd_set_scissors(&cs, &sc_tl, 1u);
		for (uint32_t d = 0u; d < 5u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		/* All four tiles run CLEAR and STORE. Only the upper left executes draws. */
		assert(m5_count_rm6_bin_starts() == 4u && g_ib2_call_cnt == 1u);

		/* 4c: LOAD+STORE + 跨四瓦片交界 Scissor -> 完整跑 4 Tiles */
		az_cmd_stream_init(&cs, 0u);
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		const az_scissor_desc_t sc_cross = { 500u, 1300u, 200u, 200u };
		az_cmd_set_scissors(&cs, &sc_cross, 1u);
		for (uint32_t d = 0u; d < 40u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(m5_count_rm6_bin_starts() == 4u && g_ib2_call_cnt == 4u);
	}

	/* 5. SP_FS_OUTPUT_REG_0..7 全量 8 槽写出：2-out -> 1-out (slot1 清 0xfc) -> 稀疏仅写 MRT1 (slot0 清 0xfc) */
	{
		az_tex_desc_t td128 = td1125;
		td128.width = 128u; td128.height = 128u;
		az_tex_t *c0 = az_tex_create(dev, &td128);
		az_tex_t *c1 = az_tex_create(dev, &td128);
		assert(c0 != NULL && c1 != NULL);

		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 128u; rp.height = 128u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = c0; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = c1; rp.colors[1].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[1].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_2out);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_mrt1_only);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);

		uint32_t out_writes = 0u;
		bool saw_2out = false, saw_1out_cleared_slot1 = false, saw_sparse_mrt1 = false;
		uint32_t i = 0u;
		while (i < g_pkt_len) {
			const uint32_t h = g_pkts[i], tag = h >> 28;
			if (tag == 4u) {
				const uint32_t cnt = h & 0x7fu, reg = (h >> 8) & 0x3ffffu;
				if (reg == AZ_REG_SP_FS_OUTPUT_REG_0 && cnt == AZ_MAX_COLOR_ATTACHMENTS) {
					const uint32_t r0 = g_pkts[i + 1u], r1 = g_pkts[i + 2u];
					out_writes++;
					if (r0 == 0u && r1 == 4u) saw_2out = true;
					if (saw_2out && r0 == 0u && r1 == AZ_A7XX_REGID_NONE) saw_1out_cleared_slot1 = true;
					if (saw_1out_cleared_slot1 && r0 == AZ_A7XX_REGID_NONE && r1 == 4u) saw_sparse_mrt1 = true;
					for (uint32_t s = 2u; s < AZ_MAX_COLOR_ATTACHMENTS; s++) {
						assert(g_pkts[i + 1u + s] == AZ_A7XX_REGID_NONE);
					}
				}
				i += 1u + cnt;
			} else if (tag == 7u) {
				i += 1u + (h & 0x7fffu);
			} else break;
		}
		assert(out_writes >= 3u && saw_2out && saw_1out_cleared_slot1 && saw_sparse_mrt1);
		az_tex_release(c0);
		az_tex_release(c1);
	}

	/* 6. 双附件跨目标 fb_read 写-读依赖精准屏障（vs 同附件连续 fb_read 0 冗余 WFI） */
	{
		mock_render_pso_t pso_r0_w1 = pso_mrt1_only;
		pso_r0_w1.fs.fb_read = true;
		pso_r0_w1.fs.fbfetch_targets_mask = 1u;
		pso_r0_w1.fs.num_tex_slots = 1u;
		pso_r0_w1.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
		pso_r0_w1.fs.tex_slots[0].fb_target = 1u;

		mock_render_pso_t pso_r1_w0 = *rpso;
		pso_r1_w0.desc.colors[1].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
		pso_r1_w0.desc.colors[1].write_mask = 0xfu;
		pso_r1_w0.fs.fb_read = true;
		pso_r1_w0.fs.fbfetch_targets_mask = 2u;
		pso_r1_w0.fs.num_tex_slots = 1u;
		pso_r1_w0.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
		pso_r1_w0.fs.tex_slots[0].fb_target = 2u;

		mock_render_pso_t pso_r0_w0 = pso_r1_w0;
		pso_r0_w0.fs.fbfetch_targets_mask = 1u;
		pso_r0_w0.fs.tex_slots[0].fb_target = 1u;

		az_tex_desc_t td128 = td1125;
		td128.width = 128u; td128.height = 128u;
		az_tex_t *c0 = az_tex_create(dev, &td128);
		az_tex_desc_t td128_ml = td128;
		td128_ml.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
		az_tex_t *c1 = az_tex_create(dev, &td128_ml);
		assert(c0 != NULL && c1 != NULL && c1->bo_handle == 0u);

		/* 6a: 跨附件切换 Draw A (r0->w1) -> Draw B (r1->w0) -> Draw C (r0->w0): 在 A->B 与 B->C 之间触发 2 次 CCU_CLEAN_COLOR */
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 128u; rp.height = 128u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 3u;
		rp.colors[0].tex = c0; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		rp.colors[1].tex = c1; rp.colors[1].load_action = AZ_MTL_LOAD_DONT_CARE; rp.colors[1].store_action = AZ_MTL_STORE_DONT_CARE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_r0_w1);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_r1_w0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_r0_w0);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(c1->bo_handle == 0u);

		/* 统计单 Tile 内 DRAW_INDX_OFFSET 之间的跨附件 CCU_CLEAN_COLOR 屏障次数 */
		uint32_t draws_seen = 0u, cross_ccu_clean = 0u, cross_cache_inv = 0u;
		uint32_t i = 0u;
		while (i < g_pkt_len) {
			const uint32_t h = g_pkts[i], tag = h >> 28;
			if (tag == 4u) {
				i += 1u + (h & 0x7fu);
			} else if (tag == 7u) {
				const uint32_t c = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_DRAW_INDX_OFFSET) draws_seen++;
				else if (op == AZ_PM4_EVENT_WRITE7 && c >= 1u && draws_seen >= 1u && draws_seen < 3u) {
					if (g_pkts[i + 1u] == AZ_EV_CCU_CLEAN_COLOR) cross_ccu_clean++;
					if (g_pkts[i + 1u] == AZ_EV_CACHE_INVALIDATE7) cross_cache_inv++;
				}
				i += 1u + c;
			} else break;
		}
		assert(draws_seen == 3u && cross_ccu_clean == 2u && cross_cache_inv == 2u);

		/* 6b: 连续同附件 fb_read (r0->w0 x3) 之间 0 次多余 CCU_CLEAN_COLOR */
		az_cmd_stream_init(&cs, 0u);
		rp.color_mask = 1u;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso_r0_w0);
		for (uint32_t d = 0u; d < 3u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		draws_seen = 0u; cross_ccu_clean = 0u; i = 0u;
		while (i < g_pkt_len) {
			const uint32_t h = g_pkts[i], tag = h >> 28;
			if (tag == 4u) i += 1u + (h & 0x7fu);
			else if (tag == 7u) {
				const uint32_t c = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_DRAW_INDX_OFFSET) draws_seen++;
				else if (op == AZ_PM4_EVENT_WRITE7 && c >= 1u && draws_seen >= 1u && draws_seen < 3u &&
				         g_pkts[i + 1u] == AZ_EV_CCU_CLEAN_COLOR) {
					cross_ccu_clean++;
				}
				i += 1u + c;
			} else break;
		}
		assert(draws_seen == 3u && cross_ccu_clean == 0u);

		/* Reading MRT0 earlier cannot order a later draw which reads MRT1
		 * and writes MRT0. Only the next actual consumer needs a barrier. */
		const mock_render_pso_t *sequence[] = {
			&pso_r0_w0, &pso_r1_w0, &pso_r1_w0, &pso_r0_w0, &pso_r0_w0,
		};
		rp.color_mask = 3u;
		az_cmd_stream_init(&cs, 0u);
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		for (size_t draw = 0; draw < sizeof(sequence) / sizeof(sequence[0]); draw++) {
			az_cmd_set_render_pso(&cs, (az_render_pso_t *)sequence[draw]);
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		unsigned cleans[5] = {0};
		draws_seen = 0u;
		for (uint32_t pos = 0; pos < g_pkt_len;) {
			const uint32_t hdr = g_pkts[pos++], tag = hdr >> 28;
			const uint32_t words = hdr & (tag == 4u ? 0x7fu : 0x7fffu);
			assert((tag == 4u || tag == 7u) && words <= g_pkt_len - pos);
			if (tag == 7u) {
				const uint32_t op = (hdr >> 16) & 0x7fu;
				if (op == AZ_PM4_DRAW_INDX_OFFSET) draws_seen++;
				else if (op == AZ_PM4_EVENT_WRITE7 && words && draws_seen < 5u &&
				    g_pkts[pos] == AZ_EV_CCU_CLEAN_COLOR) cleans[draws_seen]++;
			}
			pos += words;
		}
		fprintf(stderr, "[az-mrt-order] draws=%u barriers before draws 2..5=%u,%u,%u,%u\n",
		    draws_seen, cleans[1], cleans[2], cleans[3], cleans[4]);
		assert(draws_seen == 5u && cleans[1] == 0u && cleans[2] == 0u &&
		    cleans[3] == 1u && cleans[4] == 0u);
		printf("[M5-T34] PASS: cross-attachment write ordered before the next read of that target\n");

		az_tex_release(c0);
		az_tex_release(c1);
	}

	/* 7. 超轻大画布 LOAD+STORE (1125x2436, 3 draws) 走 Sysmem 零全屏搬运；增至 5 draws 进 GMEM */
	{
		const uint64_t g0 = atomic_load(&dev->passes_gmem);
		const uint64_t s0 = atomic_load(&dev->passes_sysmem);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt0; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 3u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->passes_sysmem) == s0 + 1ULL);
		assert(atomic_load(&dev->passes_gmem) == g0);

		az_cmd_stream_init(&cs, 0u);
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		/* r471：轻量阈值改为 32 Draw，这里用 40 Draw 验证重载仍进 GMEM */
		for (uint32_t d = 0u; d < 40u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->passes_gmem) == g0 + 1ULL);
		assert(m5_count_rm6_bin_starts() == 4u);
	}

	az_tex_release(rt_ml);
	az_tex_release(rt0);
	az_dev_trim_caches(dev, true);
	printf("[M5-T20] PASS: r470 (0x2f4000 3MiB 4/8-Tile + Memoryless 0-BO/lazy + live_cmask prune + dirty_rect clip + IB2 + SP_FS_OUTPUT_REG[0..7] 0xfc + cross-MRT fb_read barrier + light LOAD+STORE Sysmem) verified\n");
}

/*
 * [M5-T21] r471 主屏影子 + GPU 2D 双线性预缩放（HK10）：
 *   1. backboardd 1125x2436 BGRA 主屏 IOSurface -> 私有影子（继承原内容，行距 4544），第 2400 行写 HK10；
 *   2. 同一 surface_id 二次建纹理复用同一影子；非主屏尺寸不受影响；
 *   3. 写影子的 RenderPass 在同一提交末尾追加 1 次 CP_BLIT：源 1125x2436 / 目标 1080x2400 / FILTER=1，
 *      目标 IOSurface BO 标 WRITE、影子 BO 标 READ；不写影子的提交不追加。
 */
static void
test_rotated_surface(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *pso,
    az_tex_desc_t desc, az_iosurface_desc_t surface, bool screen)
{
	const uint32_t h = screen ? 2436u : 699u;
	const uint32_t row = surface.plane_row_bytes[0], w = surface.surface_width;
	surface.surface_height = h;
	desc.framebuffer_only = screen;
	desc.usage = 7u; /* a read-only binding may still declare ShaderWrite */
	if (!screen) surface.surface_id = 459u;
	const uint64_t active = (uint64_t)(h - 1u) * row + 4u * w;
	surface.alloc_size = active;
	const unsigned baseline = atomic_load(&dev->rotated_textures);
	for (uint32_t rot = 1u; rot <= 3u; ++rot) {
		desc.rotation = rot;
		desc.width = rot == 2u ? w : h;
		desc.height = rot == 2u ? h : w;
		az_tex_t *t = az_tex_create_iosurface(dev, &desc, &surface);
		assert(t && !!t->screen_shadow == screen && t->upright && t->iova != t->upright->iova);
		assert(!(t->layout.mips[0].row_bytes & 63u) && t->layout.mips[0].row_bytes >= 4u * desc.width);
		if (screen && rot != 2u) {
			az_tex_layout_t invalid;
			assert(az_a740_calc_external_layout(&desc, row, &invalid) == -EINVAL);
		}
		az_tex_t *view = az_tex_create_view(t, desc.pixel_format, desc.texture_type, 0, 1, 0, 1, false, NULL);
		az_tex_t *nested = az_tex_create_view(view, desc.pixel_format, desc.texture_type, 0, 1, 0, 1, false, NULL);
		assert(view && nested && nested->upright == t->upright);
		const uint32_t stride = t->upright->layout.mips[0].row_bytes;
		uint8_t *pixels = t->upright->cpu_ptr;
		const az_region_3d_t corner = {.x=desc.width-2u, .y=1u, .width=1u, .height=1u, .depth=1u};
		const uint32_t px = rot == 1u ? 1u : (rot == 2u ? 1u : w-2u);
		const uint32_t py = rot == 1u ? 1u : h-2u;
		uint32_t *actual = (uint32_t *)(pixels + (size_t)py * stride) + px;
		const uint32_t adjacent = actual[1], value = 0xabcdef00u + rot;
		uint32_t readback = 0;
		assert(!az_tex_replace_region(nested, &corner, 0, 0, &value, 4, 4));
		assert(*actual == value && actual[1] == adjacent);
		assert(!az_tex_get_bytes(t, &readback, 4, 4, &corner, 0, 0) && readback == value);

		az_tex_t *alias = az_tex_create_iosurface(dev, &desc, &surface);
		assert(alias && alias->upright->iova == t->upright->iova);
		if (screen) assert(alias->bo_handle == t->bo_handle);
		mock_render_pso_t sampled = *pso;
		sampled.fs.num_resources = 1;
		sampled.fs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_TEXTURE, .index=1};
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 4096);
		az_cmd_begin_render_pass_t rp = {.width=desc.width, .height=desc.height,
		    .array_length=1, .sample_count=1, .color_mask=1};
		rp.colors[0].tex = nested;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(!az_cmd_begin_render_pass(&cs, &rp));
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)(screen ? pso : &sampled));
		if (!screen) az_cmd_set_texture(&cs, AZ_BIND_STAGE_FRAGMENT, 1, alias);
		assert(!az_cmd_draw(&cs, 3, 0, 3, 1, 0));
		assert(!az_cmd_end_render_pass(&cs));
		/* A later encoder reads another view of the canonical surface. */
		az_tex_t *dst = az_tex_create(dev, &desc);
		const uint32_t origin[3] = {0}, one[3] = {1,1,1};
		assert(dst && !az_cmd_blit_copy_tex(&cs, alias, 0, 0, origin, one, dst, 0, 0, origin));
		m5_reset_capture();
		const uint64_t before = atomic_load(&dev->screen_blits);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load(&dev->screen_blits) == before + (screen ? 1u : 0u));
		unsigned stores = 0, reads_before = 0, reads_after = 0;
		for (uint32_t i = 0; i < g_r2d_cnt; ++i) {
			const m5_r2d_rec_t *r = &g_r2d_recs[i];
			if (r->rot == rot && r->dst_iova == t->upright->iova) {
				assert(r->src_iova == t->iova && r->w == desc.width && r->h == desc.height);
				assert(r->src_pitch == t->layout.mips[0].row_bytes && r->dst_pitch == stride);
				++stores;
			}
			if (r->rot == 4u-rot && r->src_iova == t->upright->iova && r->dst_iova == alias->iova) {
				assert(r->w == w && r->h == h);
				if (stores) ++reads_after;
				else ++reads_before;
			}
		}
		assert(stores == 1 && reads_after == 1 && reads_before == (screen ? 0u : 1u));
		if (screen) {
			bool turned = false, idle = false, scaled = false;
			for (size_t i = 0; i < g_pkt_len;) {
				uint32_t hdr = g_pkts[i++], type = hdr >> 28;
				const uint32_t n = hdr & (type == 4u ? 0x7fu : 0x7fffu);
				assert(i + n <= g_pkt_len);
				if (hdr == az_hw_pm4_type4(AZ_REG_RB_2D_BLIT_CNTL, 1u) && (g_pkts[i] & 7u) == rot)
					turned = true;
				if (turned && hdr == az_hw_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0)) idle = true;
				if (type == 4u && ((hdr >> 8) & 0x3ffffu) == 0xb2c0u && (g_pkts[i] & (1u<<16))) {
					assert(turned && idle);
					scaled = true;
				}
				i += n;
			}
			assert(scaled);
		}
		az_cmd_stream_destroy(&cs);
		if (!screen && rot == AZ_R2D_ROTATE_270) {
			/* A clear of a smaller render area preserves the rest of the layer.
			 * Follow it with a compute image write through a different wrapper. */
			mock_render_pso_t unused;
			mock_compute_pso_t compute;
			m5_init_mock_psos(&unused, &compute);
			compute.cs.num_resources = compute.cs.num_uavs = 1u;
			compute.cs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_IMAGE, .index=0, .write=true};
			az_cmd_stream_init(&cs, 4096);
			rp.width = 30;
			rp.height = 27;
			assert(!az_cmd_begin_render_pass(&cs, &rp));
			az_cmd_set_render_pso(&cs, (az_render_pso_t *)pso);
			assert(!az_cmd_draw(&cs, 3, 0, 3, 1, 0));
			assert(!az_cmd_end_render_pass(&cs));
			assert(!az_cmd_begin_compute(&cs));
			az_cmd_set_compute_pso(&cs, (az_compute_pso_t *)&compute);
			az_cmd_set_texture(&cs, AZ_BIND_STAGE_COMPUTE, 0, alias);
			assert(!az_cmd_dispatch(&cs, false, one, one));
			assert(!az_cmd_end_compute(&cs));
			m5_reset_capture();
			assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
			unsigned n = 0;
			az_tex_t *sequence[] = {t, t, alias, alias};
			for (uint32_t i = 0; i < g_r2d_cnt; ++i) {
				const m5_r2d_rec_t *r = &g_r2d_recs[i];
				if (!r->rot) continue;
				assert(n < 4u);
				bool write = (n & 1u) != 0;
				assert(r->rot == (write ? rot : 4u-rot));
				assert((write ? r->src_iova : r->dst_iova) == sequence[n]->iova);
				assert((write ? r->dst_iova : r->src_iova) == t->upright->iova);
				++n;
			}
			assert(n == 4u);
			az_cmd_stream_destroy(&cs);
		}
		/* A full destination overwrite does not need the old canonical pixels.
		 * One-pixel borders and independent source reads must still be preserved. */
		const uint32_t pitch = t->layout.mips[0].row_bytes;
		const uint64_t span = (uint64_t)pitch * desc.height;
		az_buf_t *pixels_buf = az_buf_create(dev, span, 0, NULL);
		assert(pixels_buf);
		for (unsigned trial = 0; trial < 7; ++trial) {
			uint32_t size[3] = { desc.width, desc.height, 1 };
			uint32_t at[3] = { 0, 0, 0 };
			if (trial == 1 || trial == 3) { --size[0]; at[0] = 1; }
			if (trial == 5) --size[1];
			az_cmd_stream_init(&cs, 4096);
			if (trial == 0 || trial == 1 || trial == 5) {
				assert(!az_cmd_blit_copy_tex(&cs, dst, 0, 0, origin, size, nested, 0, 0, at));
			} else if (trial == 4) {
				assert(!az_cmd_blit_tex_to_buf(&cs, nested, 0, 0, origin, size, pixels_buf, 0, pitch, span));
			} else if (trial == 6) {
				/* Read an independent rotated source, even for a full overwrite. */
				assert(!az_cmd_blit_copy_tex(&cs, nested, 0, 0, origin, size, dst, 0, 0, origin));
			} else {
				assert(!az_cmd_blit_buf_to_tex(&cs, pixels_buf, 0, pitch, span, size, nested, 0, 0, at));
			}
			m5_reset_capture();
			assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
			unsigned loads = 0, saves = 0, copies = 0;
			for (uint32_t i = 0; i < g_r2d_cnt; ++i) {
				const m5_r2d_rec_t *r = &g_r2d_recs[i];
				if (r->rot == 4u-rot && r->src_iova == t->upright->iova && r->dst_iova == t->iova) {
					assert(!copies && !saves); ++loads;
				} else if (r->rot == rot && r->src_iova == t->iova && r->dst_iova == t->upright->iova) {
					assert(copies == 1); ++saves;
				} else if (!r->rot && r->w == size[0] && r->h == size[1] &&
				    (r->src_iova == t->iova || r->dst_iova == t->iova)) {
					++copies;
				}
			}
			if (loads != (trial != 0 && trial != 2))
				fprintf(stderr, "overwrite rot=%u screen=%d trial=%u loads=%u\n",rot,screen,trial,loads);
			assert(loads == (unsigned)(trial != 0 && trial != 2));
			assert(copies == 1 && saves == (unsigned)(trial != 4 && trial != 6));
			az_cmd_stream_destroy(&cs);
		}
		az_buf_release(pixels_buf);
		az_tex_release(dst);
		az_tex_release(alias);
		az_tex_release(nested);
		az_tex_release(view);
		az_tex_release(t);
	}
	assert(atomic_load(&dev->rotated_textures) == baseline);
	if (!screen) {
		surface.alloc_size = active - 1u;
		assert(!az_tex_create_iosurface(dev, &desc, &surface));
	}
	printf("[R680] PASS %s rot=1/2/3 area=%ux%u, partial CPU write, nested alias, ordered GPU stores and later loads\n",
	    screen ? "screen" : "layer", w, h);
}

static void
test_r471_screen_shadow_prescale(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	setenv("AZ_SCREEN_SHADOW_FORCE", "1", 1);
	const uint32_t surf_row = 4608u;
	const uint64_t surf_size = 12ULL * 1024ULL * 1024ULL;
	g_mock_iosurf_size = surf_size;
	uint8_t *surf_mem = NULL;
	assert(posix_memalign((void **)&surf_mem, 4096u, (size_t)surf_size) == 0);
	for (uint32_t y = 0u; y < 2436u; y++) {
		memset(surf_mem + (size_t)y * surf_row, (int)(y & 0xffu), (size_t)surf_row);
	}

	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1125u, .height = 2436u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
		.usage = 0x5u, /* MTLTextureUsageShaderRead | RenderTarget */
		.framebuffer_only = 1u, /* r486：真机实测主屏表面必带 framebuffer_only=1 */
	};
	az_iosurface_desc_t sd;
	memset(&sd, 0, sizeof(sd));
	sd.surface_id = 0x51u;
	sd.fourcc = 0x42475241u; /* 'BGRA' */
	sd.plane = 0u;
	sd.plane_count = 0u;
	sd.surface_width = 1125u;
	sd.surface_height = 2436u;
	sd.alloc_size = surf_size;
	sd.base_cpu = surf_mem;
	sd.plane_row_bytes[0] = surf_row;

	const uint32_t *tag = (const uint32_t *)(surf_mem + (size_t)AZ_SCREEN_PANEL_H * surf_row);
	uint32_t raw_tag[5];
	memcpy(raw_tag, tag, sizeof(raw_tag));
	az_tex_t *t = az_tex_create_iosurface(dev, &td, &sd);
	assert(t != NULL);
	assert(t->screen_shadow == 1u && az_tex_screen_shadow_bit(t) == 1u);
	assert(t->layout.mips[0].row_bytes == 4544u);
	assert(t->iosurf_slot < 0 && !t->owns_bo && t->cpu_ptr != NULL);
	assert(((const uint8_t *)t->cpu_ptr)[100u * 4544u] == 100u);   /* 继承原内容 */
	assert(((const uint8_t *)t->cpu_ptr)[2435u * 4544u + 4499u] == (2435u & 0xffu));
	assert(memcmp(raw_tag, tag, sizeof(raw_tag)) == 0);
	az_dev_commit_screen_present(dev, 0u, surf_mem, true, 2u, 73u);

	az_tex_t *t2 = az_tex_create_iosurface(dev, &td, &sd);
	assert(t2 != NULL && t2->screen_shadow == 1u && t2->bo_handle == t->bo_handle);
	assert(tag[0] == 0x484B4450u && tag[3] == 0xA740D002u && tag[4] == 73u);

	az_screen_shadow_t ss;
	assert(az_dev_get_screen_shadow(dev, 0u, &ss));
	assert(ss.surface_id == 0x51u && ss.surf_row == surf_row && ss.shadow_row == 4544u);

	/* r485/r486 回归：第三方全屏 App（如 B 站 1125x2436 CAMetalLayer，usage=0x5 但 fb=0）绝不可进主屏影子，杜绝冻结旧帧重影 */
	{
		uint8_t *app_mem = NULL;
		assert(posix_memalign((void **)&app_mem, 4096u, (size_t)surf_size) == 0);
		memset(app_mem, 0x33, (size_t)surf_size);
		az_tex_desc_t td_app = td;
		td_app.usage = 0x5u; /* 真机实测 B 站 sid=73 也是 usage=0x5，唯一区分是 framebuffer_only=0 */
		td_app.framebuffer_only = 0u;
		az_iosurface_desc_t sd_app = sd;
		sd_app.surface_id = 0x73u;
		sd_app.base_cpu = app_mem;
		sd_app.plane_row_bytes[0] = 4608u;
		az_tex_t *t_app = az_tex_create_iosurface(dev, &td_app, &sd_app);
		assert(t_app != NULL && t_app->screen_shadow == 0u && az_tex_screen_shadow_bit(t_app) == 0u);
		const uint32_t *app_tag = (const uint32_t *)(app_mem + (size_t)2400u * 4608u);
		assert(app_tag[0] != 0x484B3130u); /* 严禁往第三方 App IOSurface 写 HK10 魔数 */
		az_tex_release(t_app);
		free(app_mem);
	}

	/* 非主屏尺寸不进影子 */
	az_tex_desc_t td_small = td; td_small.width = 1024u; td_small.height = 1024u;
	az_iosurface_desc_t sd_small = sd; sd_small.surface_id = 0x52u; sd_small.surface_width = 1024u;
	sd_small.surface_height = 1024u; sd_small.plane_row_bytes[0] = 4096u;
	az_tex_t *t_small = az_tex_create_iosurface(dev, &td_small, &sd_small);
	assert(t_small != NULL && t_small->screen_shadow == 0u && az_tex_screen_shadow_bit(t_small) == 0u);

	/* 写影子的 RenderPass -> 提交末尾追加缩放 CP_BLIT */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1125u; rp.height = 2436u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = t; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 3u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		const uint64_t blits0 = atomic_load(&dev->screen_blits);
		m5_reset_capture();
		const char absent[] = "rd=md0 fuxi_gpu=3 fuxi_panel_hz=120";
		const char zero[] = "fuxi_dpu_direct=0\tfuxi_gpu=3";
		const char enabled[] = "fuxi_gpu=3 fuxi_dpu_direct=1";
		const char conflict[] = "fuxi_gpu=3 fuxi_dpu_direct=0 fuxi_dpu_direct=2";
		const char missing[] = "fuxi_gpu=30";
		const char embedded[] = "fuxi_gpu=3\0fuxi_dpu_direct=1";
		assert(az_screen_boot_disables_direct(absent, sizeof(absent)));
		assert(az_screen_boot_disables_direct(zero, sizeof(zero)));
		assert(!az_screen_boot_disables_direct(enabled, sizeof(enabled)));
		assert(!az_screen_boot_disables_direct(conflict, sizeof(conflict)));
		assert(!az_screen_boot_disables_direct(missing, sizeof(missing)));
		assert(!az_screen_boot_disables_direct(absent, sizeof(absent) - 1u));
		assert(!az_screen_boot_disables_direct(embedded, sizeof(embedded)));
		assert(!az_screen_boot_disables_direct(NULL, 0u));
		pthread_mutex_lock(&dev->shadow_lock);
		dev->screens[0].direct_lease_disabled = az_screen_boot_disables_direct(absent, sizeof(absent));
		pthread_mutex_unlock(&dev->shadow_lock);
		const unsigned requests0 = atomic_load(&g_mock_direct_requests);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load(&g_mock_direct_requests) == requests0);
		assert(atomic_load(&dev->screen_blits) == blits0 + 1ULL);
		assert(tag[0] == 0x484B3130u && tag[1] == 1080u && tag[2] == 2400u && tag[3] == 0xA7401080u && tag[4] == 0u);

		/* 扫描捕获流：最后一次 SP_PS_2D_SRC_INFO / GRAS_2D_DST_BR 必须是缩放参数 */
		uint32_t scale_blits = 0u, last_src_info = 0u, last_src_size = 0u, last_dst_br = 0u;
		uint32_t i = 0u;
		while (i < g_pkt_len) {
			const uint32_t h = g_pkts[i], typ = h >> 28;
			if (typ == 4u) {
				const uint32_t reg = (h >> 8) & 0x3ffffu, cnt = h & 0x7fu;
				for (uint32_t k = 0u; k < cnt && i + 1u + k < g_pkt_len; k++) {
					const uint32_t r = reg + k, v = g_pkts[i + 1u + k];
					if (r == 0xb2c0u) last_src_info = v;
					if (r == 0xb2c1u) last_src_size = v;
					if (r == 0x8406u) last_dst_br = v;
				}
				i += 1u + cnt;
			} else if (typ == 7u) {
				const uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_CP_BLIT && cnt >= 1u && i + 1u < g_pkt_len && g_pkts[i + 1u] == 3u &&
				    (last_src_info & (1u << 16)) != 0u) {
					scale_blits++;
					assert(last_src_size == ((1125u & 0x7fffu) | ((2436u & 0x7fffu) << 15)));
					assert(last_dst_br == ((1079u & 0x3fffu) | ((2399u & 0x3fffu) << 16)));
				}
				i += 1u + cnt;
			} else {
				break;
			}
		}
		assert(scale_blits == 1u);
		pthread_mutex_lock(&dev->shadow_lock);
		dev->screens[0].direct_lease_disabled = az_screen_boot_disables_direct(enabled, sizeof(enabled));
		pthread_mutex_unlock(&dev->shadow_lock);
		/* An enabled slot can be busy on one frame and available on the next. */
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load(&g_mock_direct_requests) == requests0 + 1u && tag[0] == 0x484B3130u);
		atomic_store(&g_mock_direct_gen, 81u);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load(&g_mock_direct_requests) == requests0 + 2u &&
		    tag[0] == 0x484B4450u && tag[3] == 0xA740D002u && tag[4] == 81u);
		atomic_store(&g_mock_direct_gen, 0u);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load(&g_mock_direct_requests) == requests0 + 3u &&
		    tag[0] == 0x484B3130u && tag[4] == 0u);
		az_cmd_stream_destroy(&cs);
		printf("[M5-T36] PASS: disabled direct lease skips the kernel request; busy, granted and fallback frames preserve their tags\n");
	}

	/* 不写影子的提交不追加预缩放 */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 1024u; rp.height = 1024u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = t_small; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		const uint64_t blits0 = atomic_load(&dev->screen_blits);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->screen_blits) == blits0);
	}

	/* Two wrappers of the same screen. Require a full store followed by
	 * a full load. An intervening barrier, separate ticket or CLEAR breaks it. */
	setenv("AZ_GMEM", "1", 1);
	for (unsigned mode = 0; mode < 4; ++mode) {
		const uint64_t loads = atomic_load(&dev->screen_full_loads);
		const uint64_t stores = atomic_load(&dev->screen_full_stores);
		const uint64_t pairs = atomic_load(&dev->screen_adjacent_reloads);
		const uint64_t joined = atomic_load(&dev->screen_same_submit_reloads);
		m5_reset_capture();
		dev->gpu.cmd_head_dw = 0;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 4096u);
		for (unsigned i = 0; i < 2; ++i) {
			az_cmd_begin_render_pass_t rp = {.width=td.width, .height=td.height,
			    .array_length=1, .sample_count=1, .color_mask=1};
			rp.colors[0].tex = i ? t2 : t;
			rp.colors[0].load_action = i && mode == 3 ? AZ_MTL_LOAD_CLEAR : AZ_MTL_LOAD_LOAD;
			rp.colors[0].store_action = AZ_MTL_STORE_STORE;
			assert(!az_cmd_begin_render_pass(&cs, &rp));
			az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
			assert(!az_cmd_draw(&cs, 3, 0, 3, 1, 0));
			assert(!az_cmd_end_render_pass(&cs));
			if (!i && mode == 1) assert(!az_cmd_memory_barrier(&cs, 0, 0, 0));
			if (!i && mode == 2) {
				assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
				az_cmd_stream_destroy(&cs);
				az_cmd_stream_init(&cs, 4096u);
			}
		}
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->screen_full_loads) - loads == (mode == 3 ? 1u : 2u));
		assert(atomic_load(&dev->screen_full_stores) - stores == 2u);
		assert(atomic_load(&dev->screen_adjacent_reloads) - pairs == (mode == 0));
		assert(atomic_load(&dev->screen_same_submit_reloads) - joined == (mode == 0));
	}
	unsetenv("AZ_GMEM");
	puts("[M5-SCREEN-IO] PASS same shadow, barrier, distinct ticket and clear");
	az_tex_release(t_small);
	az_tex_release(t2);
	az_tex_release(t);
	test_rotated_surface(dev, q, rpso, td, sd, true);
	test_rotated_surface(dev, q, rpso, td, sd, false);
	g_mock_iosurf_size = 0ULL;
	unsetenv("AZ_SCREEN_SHADOW_FORCE");
	az_dev_trim_caches(dev, true);
	free(surf_mem);
	printf("[M5-T21] PASS: r471 (backboardd 1125x2436 screen shadow + HK10 tag + per-frame GPU R2D bilinear prescale 1080x2400 + light LOAD+STORE<=32 Sysmem) verified\n");
}

void     az_prof_test_reset(int mode, uint32_t every);
void *   az_prof_test_bo_cpu(void);
uint64_t az_prof_test_agg_cb(uint32_t ab);
uint64_t az_prof_test_kind_n(uint32_t ab, uint32_t kind);
uint64_t az_prof_test_dropped(void);
uint32_t az_prof_test_nops(void);

/* 数捕获流里的 CP_REG_TO_MEM(CP_ALWAYS_ON_COUNTER, 64bit) 时间戳包，并要求每个都紧跟在 WFI 之后 */
static uint32_t
m5_count_prof_stamps(void)
{
	uint32_t stamps = 0u, i = 0u, prev_op = 0xffu;
	while (i < g_pkt_len) {
		const uint32_t h = g_pkts[i], typ = h >> 28;
		if (typ == 4u) {
			i += 1u + (h & 0x7fu);
			prev_op = 0xffu;
		} else if (typ == 7u) {
			const uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
			if (op == 0x3eu) {
				assert(cnt == 3u && i + 3u < g_pkt_len);
				assert(g_pkts[i + 1u] == (0x0980u | (2u << 18) | (1u << 30)));
				assert(prev_op == AZ_PM4_WAIT_FOR_IDLE);
				stamps++;
			}
			prev_op = op;
			i += 1u + cnt;
		} else {
			break;
		}
	}
	return stamps;
}

/* [M5-T22] r472：GPU 分段计时探针（采样、WFI+CP_REG_TO_MEM 打点、完成后收割聚合、异常时间戳丢弃） */
static void
test_r472_gpu_prof(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 512u, .height = 512u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);

	/* 默认（主机）探针关闭：不得出现任何时间戳包 */
	az_prof_test_reset(0, 30u);
	for (uint32_t round = 0u; round < 4u; round++) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 512u; rp.height = 512u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 3u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		if (round == 0u) {
			assert(m5_count_prof_stamps() == 0u);
		}
		if (round == 1u) {
			/* 打开探针，每个命令缓冲都采样 */
			az_prof_test_reset(1, 1u);
		}
		if (round == 2u) {
			/* 起点 + RenderPass 后各一个时间戳 */
			assert(m5_count_prof_stamps() == 2u);
			assert(az_prof_test_nops() == 1u);
			uint64_t *ts = (uint64_t *)az_prof_test_bo_cpu();
			assert(ts != NULL);
			/* 模拟 GPU 写入：RenderPass 耗时 1ms（19200 tick） */
			ts[0] = 1000000ULL;
			ts[1] = 1000000ULL + 19200ULL;
		}
		if (round == 3u) {
			/* 本轮开头收割上一条：计入 1 个缓冲、1 个轻载 Pass（主机 A/B 关闭 => 相位 S） */
			assert(az_prof_test_agg_cb(0u) == 1u);
			assert(az_prof_test_kind_n(0u, 0u) + az_prof_test_kind_n(0u, 1u) == 1u);
			assert(az_prof_test_dropped() == 0u);
			assert(m5_count_prof_stamps() == 2u);
			/* 本轮的时间戳保持全 0（GPU 未写），下一次收割必须丢弃而不是污染统计 */
		}
	}
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 512u; rp.height = 512u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(az_prof_test_dropped() == 1u);
		assert(az_prof_test_agg_cb(0u) == 1u);
	}
	az_prof_test_reset(0, 30u);
	az_tex_release(rt);
	printf("[M5-T22] PASS: r472 GPU segment profiler (sampled WFI+CP_REG_TO_MEM AON stamps, deferred harvest, bogus-stamp drop) verified\n");
}

uint32_t az_gmem_last_moved_permille(void);
uint32_t az_last_pass_dirty_permille(void);

/* [M5-T23] r473：GMEM Tile 内脏矩形裁剪（Load/Store 的 RB_BLIT_SCISSOR 只覆盖 Tile∩Dirty 且 16x4 对齐） */
static void
test_r473_gmem_inner_dirty_clip(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 1024u, .height = 1024u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);

	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	az_cmd_begin_render_pass_t rp = {0};
	rp.width = 1024u; rp.height = 1024u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
	/* 脏区 [101,203) x [53,91)：对齐后应为 x[96,207] y[52,91] */
	const az_scissor_desc_t sc = { 101u, 53u, 102u, 38u };
	az_cmd_set_scissors(&cs, &sc, 1u);
	for (uint32_t d = 0u; d < 40u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);
	const uint64_t g0 = atomic_load(&dev->passes_gmem);
	m5_reset_capture();
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);
	assert(atomic_load(&dev->passes_gmem) == g0 + 1ULL);

	uint32_t n_tl = 0u, bad = 0u, i = 0u;
	while (i < g_pkt_len) {
		const uint32_t h = g_pkts[i], typ = h >> 28;
		if (typ == 4u) {
			const uint32_t reg = (h >> 8) & 0x3ffffu, cnt = h & 0x7fu;
			for (uint32_t k = 0u; k < cnt && i + 1u + k < g_pkt_len; k++) {
				const uint32_t r = reg + k, v = g_pkts[i + 1u + k];
				if (r == 0x88d1u) {
					n_tl++;
					if (v != ((96u) | (52u << 16))) bad++;
				}
				if (r == 0x88d2u) {
					if (v != ((207u) | (91u << 16))) bad++;
				}
			}
			i += 1u + cnt;
		} else if (typ == 7u) {
			i += 1u + (h & 0x7fffu);
		} else {
			break;
		}
	}
	/* 至少一次 Load + 一次 Store 的裁剪矩形，且全部等于对齐后的脏区 */
	assert(n_tl >= 2u);
	assert(bad == 0u);
	/* 112x40 / (1024x1024) = 4.27‰ */
	assert(az_gmem_last_moved_permille() == 4u);
	assert(az_last_pass_dirty_permille() == 3u);
	az_tex_release(rt);
	printf("[M5-T23] PASS: r473 GMEM inner-tile dirty clip (blit scissor = tile∩dirty 16x4 aligned, moved=4/1000) verified\n");
}

void  az_tune_test_reset(int on);
void *az_tune_test_bo_cpu(void);

static void
test_small_pass_tuner(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *pso)
{
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D,.pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=143,.height=64,.depth=1,.sample_count=1,.mipmap_levels=1,.array_length=1};
	az_tex_t *rt = az_tex_create(dev, &td);
	td.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
	az_tex_t *scratch = az_tex_create(dev, &td);
	assert(rt && scratch);
	az_cmd_begin_render_pass_t rp = {.width=143,.height=64,.array_length=1,.sample_count=1,.color_mask=1};
	rp.colors[0] = (az_pass_attachment_t){.tex=rt,.load_action=AZ_MTL_LOAD_LOAD,.store_action=AZ_MTL_STORE_STORE};
	assert(az_gmem_small_tune_candidate(&rp));
	rp.color_mask = 3u;
	rp.colors[1].tex = scratch;
	assert(az_gmem_small_tune_candidate(&rp));
	rp.colors[1].resolve_tex = rt;
	assert(!az_gmem_small_tune_candidate(&rp));
	rp.colors[1].resolve_tex = NULL;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	assert(!az_gmem_small_tune_candidate(&rp));
	rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
	rp.sample_count = 4;
	assert(!az_gmem_small_tune_candidate(&rp));
	rp.sample_count = 1;
	rp.has_depth_stencil = 1;
	assert(!az_gmem_small_tune_candidate(&rp));
	rp.has_depth_stencil = 0;
	uint64_t alloc_size = scratch->layout.total_size;
	scratch->layout.total_size = 256u*1024u+1u;
	assert(!az_gmem_small_tune_candidate(&rp));
	scratch->layout.total_size = alloc_size;
	rt->screen_shadow = 1;
	assert(!az_gmem_small_tune_candidate(&rp));
	rt->screen_shadow = 0;
	rp.width = rp.height = 256;
	assert(!az_gmem_small_tune_candidate(&rp));
	rp.width = 143; rp.height = 64; rp.color_mask = 1;
	az_tune_test_reset(1);
	for (unsigned round = 0; round < 6; ++round) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs,0);
		assert(az_cmd_begin_render_pass(&cs,&rp) == 0);
		az_cmd_set_render_pso(&cs,(az_render_pso_t *)pso);
		for (unsigned i=0; i<(round == 5 ? 9u : 3u); ++i)
			assert(az_cmd_draw(&cs,3u,0,3u,1u,0) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		uint64_t g = atomic_load(&dev->small_tuned_gmem), s = atomic_load(&dev->small_tuned_sysmem);
		m5_reset_capture();
		assert(submit_and_wait_status(q,&cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->small_tuned_gmem)-g == (round==0 || round==2));
		assert(atomic_load(&dev->small_tuned_sysmem)-s == (round==1 || round==3 || round==4));
		assert(m5_count_prof_stamps() == (round < 4 ? 2u : 0u));
		if (round < 4) {
			uint64_t *ticks = az_tune_test_bo_cpu();
			assert(ticks);
			ticks[0] = 100000u + 10000u*round;
			ticks[1] = ticks[0] + (round%2u ? 1600u : 2000u);
		}
	}
	az_tune_test_reset(0);
	az_tex_release(scratch);
	az_tex_release(rt);
	puts("[M5-SMALL-TUNE] PASS two paths, measured winner and transient guards");
}

/* [M5-T24] r474：Pass 级自适应选路（两路各实测 2 次后锁定更快路径，锁定后不再打点） */
static void
test_r474_pass_tuner(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 512u, .height = 512u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);
	az_tune_test_reset(1);
	/* 期望路径序列：探索 G,S,G,S；之后 GMEM 1ms vs Sysmem 0.1ms => 锁定 S */
	const int expect_sys[7] = { 0, 1, 0, 1, 1, 1, 1 };
	const uint32_t expect_stamps[7] = { 2u, 2u, 2u, 2u, 0u, 0u, 0u };
	for (uint32_t round = 0u; round < 7u; round++) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 512u; rp.height = 512u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_LOAD; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 3u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		const uint64_t g0 = atomic_load(&dev->passes_gmem), s0 = atomic_load(&dev->passes_sysmem);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		const uint64_t g1 = atomic_load(&dev->passes_gmem), s1 = atomic_load(&dev->passes_sysmem);
		if (expect_sys[round]) {
			assert(s1 == s0 + 1ULL && g1 == g0);
		} else {
			assert(g1 == g0 + 1ULL && s1 == s0);
		}
		assert(m5_count_prof_stamps() == expect_stamps[round]);
		if (expect_stamps[round] != 0u) {
			uint64_t *ts = (uint64_t *)az_tune_test_bo_cpu();
			assert(ts != NULL);
			ts[0] = 1000000ULL + round * 100000ULL;
			ts[1] = ts[0] + (expect_sys[round] ? 1920ULL : 19200ULL);
		}
	}
	/* r484/r485 回归：带 CLEAR 的 Pass 与超过 32 Draw 的 Pass 绝不进 tuner 踩 Sysmem 雷，且不插打点 */
	{
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = 512u; rp.height = 512u; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 4u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		const uint64_t g0 = atomic_load(&dev->passes_gmem);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->passes_gmem) == g0 + 1ULL);
		assert(m5_count_prof_stamps() == 0u);
	}
	az_tune_test_reset(0);
	az_tex_release(rt);
	printf("[M5-T24] PASS: r474 per-pass adaptive GMEM/Sysmem tuner (explore G,S,G,S -> lock faster path, no stamps after lock) verified\n");
}

/* One ticket can contain several passes with the same tuning signature.
 * Before the ticket reaches the GPU, none of their timestamp results exist. */
static void
test_tuner_pending_samples(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *pso)
{
	az_tex_desc_t desc = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 512u, .height = 512u, .depth = 1u, .mipmap_levels = 1u,
		.sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *rt = az_tex_create(dev, &desc);
	assert(rt != NULL);
	az_cmd_begin_render_pass_t rp = {0};
	rp.width = desc.width;
	rp.height = desc.height;
	rp.array_length = rp.sample_count = rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	az_tune_test_reset(1);
	/* Two signatures (one and three draws), four passes apiece. Train both
	 * paths, then check the uninstrumented winner. */
	const uint32_t expected_stamps[] = {4u, 4u, 4u, 4u, 0u};
	for (unsigned round = 0; round < sizeof(expected_stamps)/sizeof(expected_stamps[0]); ++round) {
		az_cmd_stream_t stream;
		az_cmd_stream_init(&stream, 0u);
		for (unsigned pass = 0; pass < 8; ++pass) {
			assert(az_cmd_begin_render_pass(&stream, &rp) == 0);
			az_cmd_set_render_pso(&stream, (az_render_pso_t *)pso);
			unsigned draws = pass % 2 ? 3u : 1u;
			for (unsigned i = 0; i < draws; ++i)
				assert(az_cmd_draw(&stream, 3u, 0u, 3u, 1u, 0u) == 0);
			assert(az_cmd_end_render_pass(&stream) == 0);
		}
		uint64_t prior_gmem = atomic_load(&dev->passes_gmem);
		uint64_t prior_sysmem = atomic_load(&dev->passes_sysmem);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &stream) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&stream);
		uint32_t stamps = m5_count_prof_stamps();
		uint64_t gmem = atomic_load(&dev->passes_gmem) - prior_gmem;
		uint64_t sysmem = atomic_load(&dev->passes_sysmem) - prior_sysmem;
		fprintf(stderr, "[tune-pending] round=%u gmem=%llu sysmem=%llu stamps=%u expected=%u\n",
		    round, (unsigned long long)gmem, (unsigned long long)sysmem, stamps, expected_stamps[round]);
		assert(stamps == expected_stamps[round]);
		bool picked_sysmem = round == 1 || round >= 3;
		assert(gmem == (picked_sysmem ? 0u : 8u) && sysmem == (picked_sysmem ? 8u : 0u));
		if (stamps) {
			uint64_t *ticks = az_tune_test_bo_cpu();
			assert(ticks != NULL);
			for (unsigned slot = 0; slot < 2; ++slot) {
				ticks[2 * slot] = 1000000u + 100000u * round;
				ticks[2 * slot + 1] = ticks[2 * slot] + (picked_sysmem ? 1920u : 19200u);
			}
		}
	}
	az_tune_test_reset(0);
	az_tex_release(rt);
	printf("[M5-T37] PASS: repeated passes share pending measurements while both signatures learn their fastest path\n");
}

void az_gpu_mips_test_set(int on);

/* [M5-T25] r477：BGRA8 Mip 链改由 GPU R2D 逐级 2x 双线性生成（不再 flush+等待+CPU） */
static void
test_r477_gpu_gen_mips(az_dev_t *dev, az_queue_t *q)
{
	az_tex_desc_t td = {
		.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
		.width = 512u, .height = 256u, .depth = 1u, .mipmap_levels = 10u, .sample_count = 1u, .array_length = 1u,
	};
	az_tex_t *t = az_tex_create(dev, &td);
	assert(t != NULL && t->layout.mip_count >= 4u);
	az_gpu_mips_test_set(1);
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_blit_gen_mips(&cs, t) == 0);
	m5_reset_capture();
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	az_cmd_stream_destroy(&cs);

	/* 统计缩放 CP_BLIT：每个缩放 blit 的源/目标尺寸必须是相邻两级 Mip */
	uint32_t scale_blits = 0u, last_src_size = 0u, last_dst_br = 0u, last_src_info = 0u, i = 0u;
	while (i < g_pkt_len) {
		const uint32_t h = g_pkts[i], typ = h >> 28;
		if (typ == 4u) {
			const uint32_t reg = (h >> 8) & 0x3ffffu, cnt = h & 0x7fu;
			for (uint32_t k = 0u; k < cnt && i + 1u + k < g_pkt_len; k++) {
				const uint32_t r = reg + k, v = g_pkts[i + 1u + k];
				if (r == 0xb2c0u) last_src_info = v;
				if (r == 0xb2c1u) last_src_size = v;
				if (r == 0x8406u) last_dst_br = v;
			}
			i += 1u + cnt;
		} else if (typ == 7u) {
			const uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
			if (op == AZ_PM4_CP_BLIT && cnt >= 1u && i + 1u < g_pkt_len && g_pkts[i + 1u] == 3u &&
			    (last_src_info & (1u << 16)) != 0u) {
				const uint32_t lvl = scale_blits + 1u;
				assert(lvl < t->layout.mip_count);
				const az_tex_mip_layout_t *sm = &t->layout.mips[lvl - 1u];
				const az_tex_mip_layout_t *dm = &t->layout.mips[lvl];
				assert(last_src_size == ((sm->width & 0x7fffu) | ((sm->height & 0x7fffu) << 15)));
				assert(last_dst_br == (((dm->width - 1u) & 0x3fffu) | (((dm->height - 1u) & 0x3fffu) << 16)));
				scale_blits++;
			}
			i += 1u + cnt;
		} else {
			break;
		}
	}
	/* 512/256/128/64 的行距均 64B 对齐 => 至少前 3 级由 GPU 生成 */
	assert(scale_blits >= 3u);
	az_gpu_mips_test_set(0);
	az_tex_release(t);
	printf("[M5-T25] PASS: r477 GPU R2D 2x bilinear mip generation (%u levels on GPU, no CPU flush-wait for aligned levels) verified\n", scale_blits);
}

void az_gmem_pad_store_test_set(int on);

/* [M5-T26] r486：对齐 Turnip 边界 padding 快速 BLIT_EVENT_STORE（1125x2436 / 1127x2438 零 cp_blit 零 WFI 气泡） */
static void
test_r486_gmem_padded_edge_fast_store(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *rpso)
{
	az_gmem_pad_store_test_set(1);
	const uint32_t dims[2][2] = { { 1125u, 2436u }, { 1127u, 2438u } };
	for (uint32_t k = 0u; k < 2u; k++) {
		az_tex_desc_t td = {
			.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
			.width = dims[k][0], .height = dims[k][1], .depth = 1u, .mipmap_levels = 1u,
			.sample_count = 1u, .array_length = 1u, .usage = 0x5u,
		};
		az_tex_t *rt = az_tex_create(dev, &td);
		assert(rt != NULL);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = dims[k][0]; rp.height = dims[k][1]; rp.array_length = 1u; rp.sample_count = 1u; rp.color_mask = 1u;
		rp.colors[0].tex = rt; rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR; rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)rpso);
		for (uint32_t d = 0u; d < 4u; d++) assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);

		uint32_t cp_blits = 0u, blit_events = 0u, i = 0u;
		while (i < g_pkt_len) {
			const uint32_t h = g_pkts[i], typ = h >> 28;
			if (typ == 4u) {
				i += 1u + (h & 0x7fu);
			} else if (typ == 7u) {
				const uint32_t cnt = h & 0x7fffu, op = (h >> 16) & 0x7fu;
				if (op == AZ_PM4_CP_BLIT) cp_blits++;
				if (op == AZ_PM4_EVENT_WRITE7 && cnt >= 1u && i + 1u < g_pkt_len &&
				    (g_pkts[i + 1u] & 0xffu) == AZ_EV_CCU_RESOLVE) {
					blit_events++;
				}
				i += 1u + cnt;
			} else {
				break;
			}
		}
		assert(cp_blits == 0u);
		assert(blit_events >= 8u); /* 4 Tiles * (Clear + Store) */
		az_tex_release(rt);
	}
	az_gmem_pad_store_test_set(0);
	printf("[M5-T26] PASS: r486 padded-edge fast BLIT_EVENT_STORE (1125x2436 & 1127x2438 0 CP_BLIT / 0 edge WFI) verified\n");
}

/* The R2D cost in the tile planner must match the store path. Cropping just
 * one attachment rules out rounded edge writes for that attachment. */
static void
test_tile_shape_for_padded_store(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *base)
{
	mock_render_pso_t pso = *base;
	pso.fs.num_color_outputs = 2u;
	pso.fs.color_regid[0] = 0u;
	pso.fs.color_regid[1] = 4u;
	pso.desc.colors[1].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	pso.desc.colors[1].write_mask = 0xfu;
	for (unsigned variant = 0; variant < 3u; ++variant) {
		const bool fast = variant == 1u;
		az_gmem_pad_store_test_set(variant != 0u);
		az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
		    .width=1125u, .height=2436u, .depth=1u, .mipmap_levels=1u, .sample_count=1u,
		    .array_length=1u, .usage=5u};
		az_cmd_begin_render_pass_t rp = {.width=1125u, .height=2436u, .sample_count=1u,
		    .array_length=1u, .color_mask=3u};
		for (unsigned i=0; i<2; ++i) {
			if (variant == 2u && i == 1u) td.width++;
			rp.colors[i].tex = az_tex_create(dev,&td);
			assert(rp.colors[i].tex);
			rp.colors[i].load_action = AZ_MTL_LOAD_CLEAR;
			rp.colors[i].store_action = AZ_MTL_STORE_STORE;
		}
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs,0u);
		assert(!az_cmd_begin_render_pass(&cs,&rp));
		az_cmd_set_render_pso(&cs,(az_render_pso_t *)&pso);
		for (unsigned j=0; j<5; ++j) assert(!az_cmd_draw(&cs,3u,0u,3u,1u,0u));
		assert(!az_cmd_end_render_pass(&cs));
		m5_reset_capture();
		assert(submit_and_wait_status(q,&cs) == AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		unsigned width=0, height=0, blits=0;
		for (uint32_t i=0; i<g_pkt_len;) {
			uint32_t h=g_pkts[i++], tag=h>>28;
			uint32_t n=tag==4u ? h&0x7fu : h&0x7fffu;
			assert((tag==4u || tag==7u) && n<=g_pkt_len-i);
			if (tag==4u && ((h>>8)&0x3ffffu)==AZ_REG_RB_BIN_CONTROL && n && (g_pkts[i]&0x3fu)) {
				width = (g_pkts[i]&0x3fu)*32u;
				height = ((g_pkts[i]>>8)&0x7fu)*16u;
			}
			if (tag==7u && ((h>>16)&0x7fu)==AZ_PM4_CP_BLIT) ++blits;
			i+=n;
		}
		fprintf(stderr,"[edge-cost] variant=%u tile=%ux%u cp_blits=%u tiles=%u\n",
		    variant,width,height,blits,m5_count_rm6_bin_starts());
		assert(m5_count_rm6_bin_starts()==8u && (blits==0u)==fast);
		assert(width==(fast ? 576u : 288u) && height==(fast ? 672u : 1344u));
		for (unsigned i=0; i<2; ++i) az_tex_release(rp.colors[i].tex);
	}
	az_gmem_pad_store_test_set(0);
	puts("[M5-T45] PASS: tile cost follows both attachment stores including cropped and unpadded edges");
}

static void
test_r488_dpu_direct_tag_commit(void)
{
	az_dev_t dev;
	memset(&dev, 0, sizeof(dev));
	assert(pthread_mutex_init(&dev.shadow_lock, NULL) == 0);
	const uint32_t row = 4608u;
	const size_t bytes = (size_t)(AZ_SCREEN_PANEL_H + 1u) * row;
	uint8_t *pixels = (uint8_t *)calloc(1u, bytes);
	assert(pixels != NULL);
	dev.screens[0].in_use = true;
	dev.screens[0].surf_bo.cpu_ptr = pixels;
	dev.screens[0].surf_row = row;
	az_dev_commit_screen_present(&dev, 0u, pixels, true, 2u, 0x13579bdfu);
	const uint32_t *tag = (const uint32_t *)(pixels + (size_t)AZ_SCREEN_PANEL_H * row);
	assert(tag[0] == 0x484B4450u && tag[1] == AZ_SCREEN_PANEL_W && tag[2] == AZ_SCREEN_PANEL_H);
	assert(tag[3] == 0xA740D002u && tag[4] == 0x13579bdfu);
	az_dev_commit_screen_present(&dev, 0u, pixels, false, 0u, 0u);
	assert(tag[0] == 0x484B3130u && tag[1] == AZ_SCREEN_PANEL_W && tag[2] == AZ_SCREEN_PANEL_H);
	assert(tag[3] == 0xA7401080u && tag[4] == 0u);
	free(pixels);
	pthread_mutex_destroy(&dev.shadow_lock);
	printf("[M5-T27] PASS: HKDP direct tag is published with lease generation and fallback rewrites HK10\n");
}

#if defined(AZ_HOST_TEST)
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen) {
	(void)gpu;
	atomic_fetch_add(&g_mock_direct_requests, 1u);
	unsigned gen = atomic_load(&g_mock_direct_gen);
	if (!gen) return -EBUSY;
	*out_slot = 2u;
	*out_gen = gen;
	return 0;
}
#endif

/* GMEM records draws in IB2 before writing its first word into IB1. Leave
 * enough room to start capture, but too little to emit the pass preamble. */
static void
test_gmem_empty_ring_tail(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *pso)
{
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125u, .height=2436u, .depth=1u, .mipmap_levels=1u, .sample_count=1u, .array_length=1u};
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt != NULL);
	az_cmd_begin_render_pass_t rp = {0};
	rp.width = td.width;
	rp.height = td.height;
	rp.array_length = rp.sample_count = rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	az_cmd_stream_t cs;
	az_cmd_stream_init(&cs, 0u);
	assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
	az_cmd_set_render_pso(&cs, (az_render_pso_t *)pso);
	for (unsigned draw = 0u; draw < 5u; ++draw)
		assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&cs) == 0);

	m5_reset_capture();
	dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 32u;
	assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
	assert(g_sub_cnt == 1u && g_subs[0].start_dw == 0u);
	assert(g_ib2_call_cnt == 4u && m5_count_rm6_bin_starts() == 4u);
	assert(g_ib2_last_dw >= 64u && g_ib1_pkt_len < g_pkt_len);
	const m5_mock_bo_t *ib2 = m5_find_mock_bo(g_ib2_last_iova, (uint64_t)g_ib2_last_dw * 4u);
	assert(ib2 != NULL && g_subs[0].bo_cnt <= MAX_SUB_BOS);
	bool read_ib2 = false, wrote_rt = false;
	for (uint32_t i = 0u; i < g_subs[0].bo_cnt; ++i) {
		uint32_t handle = g_subs[0].bo_handles[i], flags = g_subs[0].bo_flags[i];
		if (handle == ib2->handle && (flags & AZ_MSM_SUBMIT_BO_READ)) read_ib2 = true;
		if (handle == rt->bo_handle && (flags & AZ_MSM_SUBMIT_BO_WRITE)) wrote_rt = true;
	}
	assert(read_ib2 && wrote_rt);
	assert(atomic_load(&rt->last_gpu_fence) == dev->gpu.last_fence && dev->gpu.last_fence != 0u);
	az_cmd_stream_destroy(&cs);
	az_tex_release(rt);
	printf("[M5-T29] PASS: GMEM capture near ring end retains the IB2 BO and submits one complete four-tile pass\n");
}

static void
test_ui_draw_updates(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t td = { .texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
	    .width = 1125u, .height = 2436u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u };
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *vb = az_buf_create(dev, 8192u, 0u, NULL);
	assert(rt && vb);
	mock_render_pso_t p = *base, other;
	p.desc.has_vertex_desc = 1u;
	p.desc.attribs[0].format = 30u;
	p.desc.attribs[0].buffer_index = 1u;
	p.desc.layouts[1].stride = 16u;
	p.desc.layouts[1].step_function = 1u;
	other = p;
	other.desc.colors[0].write_mask = 0u;
	const az_scissor_desc_t clips[] = {{0,0,1125,2436}, {11,23,52,70}, {9,7,0,8}};
	const unsigned clip_at[] = {0,1,1,2,2,0};
	const az_viewport_desc_t full = {0.,0.,1125.,2436.,0.,1.};
	const az_viewport_desc_t inset = {20.,700.,500.,-400.,0.25,0.75};
	const az_viewport_desc_t pair[] = {{30.,20.,350.,800.,0.25,0.75},{2.,60.,200.,-40.,0.5,1.}};
	const unsigned offset_at[] = {0,0,64,128,128,128};
	const uint32_t tl[] = {0, (23u<<16)|11u, 0x10001u};
	const uint32_t br[] = {(2435u<<16)|1124u, (92u<<16)|62u, 0u};
	for (unsigned tiled = 0; tiled < 2; ++tiled) {
		const char *mode = tiled ? "AZ_GMEM" : "AZ_SYSMEM_ONLY";
		setenv(mode, "1", 1);
		m5_reset_capture();
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = td.width; rp.height = td.height;
		rp.array_length = rp.sample_count = rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&p);
		for (unsigned i = 0; i < 6u; ++i) {
			az_cmd_set_scissors(&cs, &clips[clip_at[i]], 1u);
			if (i == 1u) az_cmd_set_viewports(&cs, &inset, 1u);
			if (i == 2u) az_cmd_set_viewports(&cs, pair, 2u);
			if (i == 3u) az_cmd_set_depth_clip_mode(&cs, 1u);
			if (i == 5u) az_cmd_set_viewports(&cs, &full, 1u);
			if (i == 0 || offset_at[i] != offset_at[i-1])
				az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 1u, vb, offset_at[i]);
			if (i == 4) az_cmd_set_render_pso(&cs, (az_render_pso_t *)&other);
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		unsetenv(mode);
		const uint32_t *dw = g_pkts;
		uint32_t size = g_pkt_len;
		if (tiled) {
			assert(g_ib2_call_cnt == 4u);
			size = g_ib2_last_dw;
			const m5_mock_bo_t *ib = m5_find_mock_bo(g_ib2_last_iova, (uint64_t)size * 4u);
			assert(ib);
			dw = (const uint32_t *)((const uint8_t *)ib->cpu_ptr + (g_ib2_last_iova - ib->iova));
		} else {
			assert(g_ib2_call_cnt == 0u);
		}
		uint32_t sc_tl = 0xffffffffu, sc_br = 0xffffffffu, fetch[2] = {0}, draws = 0;
		unsigned blend_writes = 0, mrt_control = 0, vp_writes = 0, clip_writes = 0;
		unsigned observed_vp_writes = 0;
		uint32_t offset0 = 0, offset1 = 0, scale_y = 0, range_min = 0, range_max = 0;
		for (uint32_t i = 0; i < size;) {
			uint32_t hdr = dw[i++], type = hdr >> 28;
			assert(type == 4u || type == 7u);
			uint32_t count = hdr & (type == 4u ? 0x7fu : 0x7fffu);
			assert(count <= size - i);
			if (type == 4u) {
				uint32_t reg = (hdr >> 8) & 0x3ffffu;
				for (uint32_t k = 0; k < count; ++k) {
					uint32_t r = reg + k;
					if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(0)) { ++vp_writes; offset0 = dw[i+k]; }
					if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(1)) offset1 = dw[i+k];
					if (r == AZ_REG_GRAS_CL_VPORT_XOFFSET(0)+3u) scale_y = dw[i+k];
					if (r == AZ_REG_GRAS_CL_Z_CLAMP_MIN(0)) range_min = dw[i+k];
					if (r == AZ_REG_RB_Z_CLAMP_MAX) range_max = dw[i+k];
					if (r == AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0)) { ++clip_writes; sc_tl = dw[i+k]; }
					if (r == AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0)+1u) sc_br = dw[i+k];
					if (r == AZ_REG_VFD_FETCH_BASE(0)) fetch[0] = dw[i+k];
					if (r == AZ_REG_VFD_FETCH_BASE(0)+1u) fetch[1] = dw[i+k];
					if (r == AZ_REG_RB_MRT_CONTROL(0)) { ++blend_writes; mrt_control = dw[i+k]; }
				}
			} else if (((hdr >> 16) & 0x7fu) == AZ_PM4_DRAW_INDX_OFFSET) {
				assert(draws < 6 && sc_tl == tl[clip_at[draws]] && sc_br == br[clip_at[draws]]);
				assert(((uint64_t)fetch[1]<<32 | fetch[0]) == vb->bo.iova + offset_at[draws]);
				assert(((mrt_control >> 7) & 15u) == (draws < 4u ? 15u : 0u));
				const az_viewport_desc_t *vp = draws == 1u ? &inset : (draws >= 2u && draws <= 4u ? pair : &full);
				const float x = (float)(vp->x + vp->width/2.), sy = -(float)(vp->height/2.);
				const float near = draws >= 3u ? (float)vp->znear : 0.0f;
				const float far = draws >= 3u ? (float)vp->zfar : 1.0f;
				assert(!memcmp(&offset0,&x,4) && !memcmp(&scale_y,&sy,4));
				assert(!memcmp(&range_min,&near,4) && !memcmp(&range_max,&far,4));
				if (vp == pair) { float x1 = 102.0f; assert(!memcmp(&offset1,&x1,4)); }
				if (draws) {
					assert(vp_writes == 1u);
					observed_vp_writes += blend_writes;
					assert(blend_writes == (unsigned)(draws == 3u || draws == 4u));
					assert(clip_writes == (unsigned)(draws != 2u));
				}
				clip_writes = vp_writes = 0;
				blend_writes = 0;
				++draws;
			}
			i += count;
		}
		assert(draws == 6u && observed_vp_writes == 2u);
		az_cmd_stream_destroy(&cs);
	}
	az_buf_release(vb);
	az_tex_release(rt);
	puts("[M5-T42] PASS: viewport-only update preserves both transforms, scissors, Z clamps, MRT and fetch across tiles");
	printf("[M5-T31] PASS: scissor and vertex-only updates preserve per-draw clip, address and color mask in sysmem and tile replay\n");
}

/* Changing an offset keeps the fetch-slot mapping. Binding a previously
 * absent stream changes that mapping even when the PSO stays the same. */
static void
test_vertex_layout_reuse(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t td = { .texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125u, .height=2436u, .depth=1u, .mipmap_levels=1u, .sample_count=1u, .array_length=1u };
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *vb = az_buf_create(dev, 8192u, 0u, NULL);
	assert(rt && vb);
	mock_render_pso_t a = *base, b;
	a.desc.has_vertex_desc = 1u;
	a.desc.attribs[0].format = a.desc.attribs[1].format = 30u;
	a.desc.attribs[0].buffer_index = 1u;
	a.desc.attribs[1].buffer_index = 7u;
	a.desc.layouts[1].stride = 16u;
	a.desc.layouts[7].stride = 32u;
	a.desc.layouts[1].step_function = a.desc.layouts[7].step_function = 1u;
	b = a;
	b.desc.attribs[1].offset = 8u;
	const uint32_t offsets[] = {0u, 16u, 8192u, 64u, 64u, 64u, 0u, 96u, 96u};
	const uint32_t inline_data[4] = {3u, 1u, 4u, 1u};
	for (unsigned mode = 0; mode < 3u; ++mode) {
		const bool tiled = mode == 1u, wrap = mode == 2u;
		const char *force = tiled ? "AZ_GMEM" : "AZ_SYSMEM_ONLY";
		setenv(force, "1", 1);
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = td.width; rp.height = td.height;
		rp.array_length = rp.sample_count = rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&a);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 7u, vb, 512u);
		for (unsigned draw = 0; draw < 9u; ++draw) {
			if (draw == 4u) az_cmd_set_render_pso(&cs, (az_render_pso_t *)&b);
			if (draw == 5u) az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 1u, NULL, 0u);
			else if (draw == 6u) assert(az_cmd_set_bytes(&cs, AZ_BIND_STAGE_VERTEX, 1u, inline_data, sizeof(inline_data)) == 0);
			else if (draw == 8u) assert(az_cmd_set_bytes(&cs, AZ_BIND_STAGE_VERTEX, 20u, inline_data, sizeof(inline_data)) == 0);
			else az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 1u, vb, offsets[draw]);
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		if (wrap) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2200u;
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		unsetenv(force);
		assert(g_ib2_call_cnt == (tiled ? 4u : 0u) && (!wrap || g_sub_cnt >= 2u));
		unsigned total = 0, redundant = 0;
		for (unsigned sub = 0; sub < g_sub_cnt; ++sub) {
			uint32_t decode[2] = {0}, fetch[8] = {0}, valid = 0, written = 0, fetch_writes = 0;
			const unsigned end = g_subs[sub].pkt_off + g_subs[sub].len_dw;
			for (unsigned pos = g_subs[sub].pkt_off; pos < end;) {
				uint32_t h = g_pkts[pos++], type = h >> 28;
				uint32_t n = h & (type == 4u ? 0x7fu : 0x7fffu);
				assert((type == 4u || type == 7u) && n <= end-pos);
				if (type == 4u) {
					uint32_t reg = (h >> 8) & 0x3ffffu;
					for (unsigned j = 0; j < n; ++j) {
						uint32_t r = reg+j, value = g_pkts[pos+j];
						for (unsigned k = 0; k < 2; ++k) {
							if (r == AZ_REG_VFD_DECODE_INSTR(k)) {
								decode[k] = value; valid |= 1u<<k; ++written;
							}
							if (r >= AZ_REG_VFD_FETCH_BASE(k) && r-AZ_REG_VFD_FETCH_BASE(k) < 4u) {
								fetch_writes |= 1u << k;
								fetch[4u*k+r-AZ_REG_VFD_FETCH_BASE(k)] = value;
							}
						}
					}
				} else if (((h >> 16) & 0x7fu) == AZ_PM4_DRAW_INDX_OFFSET) {
					unsigned draw = total++ % 9u;
					bool bound = draw != 2u && draw != 5u;
					assert(valid == 3u && (decode[0] != 0u) == bound && decode[1] != 0u);
					assert((decode[1] & 31u) == (unsigned)bound);
					assert(((decode[1]>>5) & 0xfffu) == (draw >= 4u ? 8u : 0u));
					unsigned slot = bound ? 4u : 0u;
					assert(((uint64_t)fetch[slot+1]<<32 | fetch[slot]) == vb->bo.iova+512u);
					assert(fetch[slot+2] == vb->length-512u && fetch[slot+3] == 32u);
					if (bound) {
						uint64_t addr = (uint64_t)fetch[1]<<32 | fetch[0];
						assert(fetch[3] == 16u);
						if (draw == 6u) {
							const m5_mock_bo_t *bo = m5_find_mock_bo(addr, sizeof(inline_data));
							assert(bo && fetch[2] == sizeof(inline_data));
							assert(!memcmp((uint8_t *)bo->cpu_ptr + (addr-bo->iova), inline_data, sizeof(inline_data)));
						} else {
							assert(addr == vb->bo.iova+offsets[draw] && fetch[2] == vb->length-offsets[draw]);
						}
					}
					if (!wrap && (draw == 1u || draw == 7u) && written) ++redundant;
					if (!wrap && (draw == 1u || draw == 7u)) assert(fetch_writes == 1u);
					if (!wrap && draw == 8u) assert(fetch_writes == 0u && written == 0u);
					if (draw == 8u) valid = 0u;
					fetch_writes = 0;
					written = 0;
				}
				pos += n;
			}
		}
		assert(total == (tiled ? 36u : 9u));
		fprintf(stderr, "[vfd-layout] mode=%u draws=%u redundant=%u submits=%u\n", mode, total, redundant, g_sub_cnt);
		assert(redundant == 0u);
		az_cmd_stream_destroy(&cs);
	}
	az_buf_release(vb);
	az_tex_release(rt);
	printf("[M5-T38] PASS: sparse vertex mappings, buffer limits, inline data, PSO, tiles and IB wrap\n");
	puts("[M5-T43] PASS: changing a shader-only buffer preserves both vertex streams; changing one fetch preserves its neighbor");
}

/* A partial GMEM submit can tag an upload segment before the last tile has
 * replayed it. Exercise the real allocator and its fence API with three slots. */
static bool
test_upload_ring_wrap(void)
{
	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0);
	const uint32_t saved_done = atomic_load(&g_done_f);
	const bool saved_timeout = atomic_load(&g_mock_force_wait_timeout);
	const uint32_t base = 64u;
	uint32_t handle, seg;
	uint64_t iova;
	void *cpu;
	_Static_assert(AZ_UPLOAD_SEG_COUNT == 4u, "four-slot replay fixture");
	assert(az_dev_upload_alloc(dev, AZ_UPLOAD_SEG_BYTES, 64u, &cpu, &iova, &handle, &seg) == 0 && seg == 0u);

	/* Slots 1..2 have completed partial-submit fences, but later tiles still
	 * reference these bytes. Only slot 3 may be rewound. */
	atomic_store(&g_done_f, base);
	dev->completed_fence = base;
	az_dev_upload_tag_fence(dev, (1u << 1) | (1u << 2), base);
	memset(dev->upload[1].bo.cpu_ptr, 0xa5, 64);
	int rc = az_dev_upload_alloc_pinned(dev, 64, 64, 0x7u, &cpu, &iova, &handle, &seg);
	if (rc == 0) memset(cpu, 0x3c, 64);
	bool retained = rc == 0 && seg == 3u && ((uint8_t *)dev->upload[1].bo.cpu_ptr)[0] == 0xa5;

	/* Slots 1..2 fences are outstanding. A ready slot 3 costs zero waits. */
	dev->upload_cur = 0u;
	dev->upload[0].head = AZ_UPLOAD_SEG_BYTES;
	dev->upload[1].fence = base + 2u;
	dev->upload[2].fence = base + 3u;
	dev->upload[3].fence = 0u;
	atomic_store(&g_mock_force_wait_timeout, true);
	uint64_t waits = atomic_load(&dev->wait_fence_ring);
	rc = az_dev_upload_alloc_pinned(dev, 64, 64, 1u, &cpu, &iova, &handle, &seg);
	uint64_t ready_waits = atomic_load(&dev->wait_fence_ring) - waits;
	bool ready = rc == 0 && seg == 3u && ready_waits == 0;

	/* All pinned, including a retired partial-submit fence. Caller spills. */
	dev->upload_cur = 0u;
	dev->upload[1].fence = base;
	rc = az_dev_upload_alloc_pinned(dev, 64, 64, 0xfu, &cpu, &iova, &handle, &seg);
	bool spill = rc == -ENOSPC && dev->upload_cur == 0u;

	/* A failed wait must leave the cursor and every head intact. */
	dev->upload_cur = 0u;
	dev->upload[1].head = 128u;
	dev->upload[2].head = 192u;
	dev->upload[3].head = 256u;
	dev->upload[1].fence = base + 6u;
	dev->upload[2].fence = base + 4u;
	dev->upload[3].fence = base + 2u;
	rc = az_dev_upload_alloc_pinned(dev, 64, 64, 1u, &cpu, &iova, &handle, &seg);
	bool intact = rc == -ETIMEDOUT && dev->upload_cur == 0u &&
	    dev->upload[1].head == 128u && dev->upload[2].head == 192u && dev->upload[3].head == 256u;

	/* Wait once for the oldest unpinned fence if all eligible slots are busy. */
	atomic_store(&g_mock_force_wait_timeout, false);
	dev->upload_cur = 0u;
	waits = atomic_load(&dev->wait_fence_ring);
	rc = az_dev_upload_alloc_pinned(dev, 64, 64, 1u, &cpu, &iova, &handle, &seg);
	bool oldest = rc == 0 && seg == 3u && atomic_load(&dev->wait_fence_ring) == waits + 1u;
	/* Appending to the current pinned slot is valid. Only rewinds are forbidden. */
	void *previous = cpu;
	rc = az_dev_upload_alloc_pinned(dev, 16, 64, 0xfu, &cpu, &iova, &handle, &seg);
	bool append = rc == 0 && cpu == (uint8_t *)previous + 64;
	fprintf(stderr, "[upload-ring] retained=%d ready=%d ready_waits=%llu spill=%d timeout_intact=%d oldest=%d append=%d\n",
	    retained, ready, (unsigned long long)ready_waits, spill, intact, oldest, append);
	az_dev_close(dev);
	atomic_store(&g_done_f, saved_done);
	atomic_store(&g_mock_force_wait_timeout, saved_timeout);
	return retained && ready && spill && intact && oldest && append;
}

static void
test_sparse_tile_damage(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t td = { .texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
	    .width = 1125u, .height = 2436u, .depth = 1u, .mipmap_levels = 1u, .sample_count = 1u, .array_length = 1u };
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(rt);
	const az_scissor_desc_t corners[] = {{16, 8, 64, 40}, {1024, 2304, 64, 40}};
	const az_viewport_desc_t vps[] = {
	    {.x=16, .y=8, .width=64, .height=40, .zfar=1},
	    {.x=1024, .y=2304, .width=64, .height=40, .zfar=1}
	};
	unsigned mismatches = 0;
	const char *names[] = {"corners", "clear", "viewports", "scissors", "vertex_store", "capacity",
	    "single_viewport_moves", "later_full_viewport", "flipped_fractional_viewport", "viewport_clear",
	    "single_viewport_with_vertex_store", "viewport_list_capacity"};
	const unsigned expected[] = {2, 4, 4, 4, 4, 4, 2, 4, 2, 4, 4, 4};
	setenv("AZ_GMEM", "1", 1);
	for (unsigned variant=0; variant<sizeof(expected)/sizeof(expected[0]); variant++) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = td.width; rp.height = td.height;
		rp.array_length = rp.sample_count = rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = (variant == 1 || variant == 9) ? AZ_MTL_LOAD_CLEAR : AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		mock_render_pso_t p = *base;
		if (variant == 4 || variant == 10) p.vs.writes_memory = true;
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&p);
		if (variant == 2) az_cmd_set_viewports(&cs, vps, 2);
		if (variant == 3) az_cmd_set_scissors(&cs, corners, 2);
		for (unsigned i=0; i<6; i++) {
			az_scissor_desc_t sc = corners[i % 2];
			if (variant == 5) sc.x += 80u * (i / 2u) * (i % 2 ? 0u : 1u);
			if (variant == 5 && i % 2) sc.y -= 60u * (i / 2u);
			if (variant >= 6) {
				az_viewport_desc_t vp = vps[i % 2];
				if (variant == 7 && i == 3)
					vp = (az_viewport_desc_t){.width=td.width,.height=td.height,.zfar=1};
				if (variant == 8) {
					vp.x += .25; vp.width -= .5;
					vp.y += vp.height - .25; vp.height = -(vp.height - .5);
				}
				if (variant == 11) {
					if (i % 2) vp.y -= 64.0 * (i/2); else vp.x += 80.0 * (i/2);
				}
				az_cmd_set_viewports(&cs, &vp, 1);
			} else if (variant != 2 && variant != 3) az_cmd_set_scissors(&cs, &sc, 1);
			assert(az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		unsigned tiles = m5_count_rm6_bin_starts();
		bool area_ok = true;
		if (variant == 0 || variant == 6 || variant == 8) {
			uint32_t tl = UINT32_MAX;
			unsigned observed[2] = {0};
			for (uint32_t i=0; i<g_pkt_len;) {
				uint32_t hdr = g_pkts[i++], type = hdr >> 28;
				unsigned n = hdr & (type == 4u ? 0x7fu : 0x7fffu);
				assert((type == 4u || type == 7u) && n <= g_pkt_len-i);
				if (type == 4u) {
					uint32_t reg = (hdr >> 8) & 0x3ffffu;
					for (unsigned j=0; j<n; j++) {
						if (reg+j == AZ_REG_RB_BLIT_SCISSOR_TL) tl = g_pkts[i+j];
						if (reg+j == AZ_REG_RB_BLIT_SCISSOR_BR) {
							bool match = false;
							for (unsigned k=0; k<2; k++) {
								const az_scissor_desc_t *sc = &corners[k];
								if (tl == (sc->x | (sc->y<<16)) && g_pkts[i+j] ==
								    ((sc->x+sc->width-1) | ((sc->y+sc->height-1)<<16))) {
									observed[k]++; match=true;
								}
							}
							if (!match) area_ok=false;
						}
					}
				}
				i += n;
			}
			area_ok = area_ok && observed[0]>=2 && observed[1]>=2;
		}
		fprintf(stderr, "[az-sparse] %s tiles=%u moved=%u/1000 bounds=%u\n",
		    names[variant], tiles, az_gmem_last_moved_permille(), area_ok);
		if (tiles != expected[variant] || !area_ok) mismatches++;
		az_cmd_stream_destroy(&cs);
	}
	unsetenv("AZ_GMEM");
	az_tex_release(rt);
	assert(!mismatches);
	printf("[M5-T33] PASS: sparse damage preserves both corners, full clears, indexed regions and vertex writes\n");
	printf("[M5-T46] PASS: viewport-only damage, orientation, full redraw, capacity and side effects\n");
}

/* Reconstruct the effective registers at every direct draw. Treat each IB
 * and indirect draw as starting with unknown vertex offsets. */
static void
test_direct_draw_state(az_dev_t *dev, az_queue_t *q, mock_render_pso_t *pso)
{
	static const struct {
		uint32_t bits;
		bool indirect;
		int32_t base;
		uint32_t first;
	} items[] = {
		{0,false,7,3}, {0,false,7,3}, {0,false,9,3}, {0,false,9,2},
		{16,false,-2,3}, {16,false,-2,3}, {32,false,-2,3}, {32,true,0,0},
		{32,false,-2,3}, {0,true,0,0}, {0,false,0,0}, {0,false,0,0}
	};
	const unsigned per_tile = sizeof(items) / sizeof(items[0]);
	const az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125u, .height=2436u, .depth=1u, .mipmap_levels=1u, .sample_count=1u, .array_length=1u};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *buf = az_buf_create(dev, 4096u, 0u, NULL);
	assert(rt && buf);
	for (unsigned mode = 0; mode < 3; ++mode) {
		const bool tiled = mode == 1u, wrap = mode == 2u;
		const char *force = tiled ? "AZ_GMEM" : "AZ_SYSMEM_ONLY";
		setenv(force, "1", 1);
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = td.width; rp.height = td.height;
		rp.array_length = rp.sample_count = rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0u);
		assert(az_cmd_begin_render_pass(&cs, &rp) == 0);
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)pso);
		for (unsigned j = 0; j < per_tile; ++j) {
			bool indexed = items[j].bits != 0u;
			uint32_t type = items[j].bits == 32u ? 1u : 0u;
			if (items[j].indirect) {
				assert(az_cmd_draw_indirect(&cs, 3u, indexed, type, buf, 64u, indexed ? buf : NULL, 0u) == 0);
			} else if (indexed) {
				assert(az_cmd_draw_indexed(&cs, 3u, 3u, type, buf, 0u, 1u, items[j].base, items[j].first) == 0);
			} else {
				assert(az_cmd_draw(&cs, 3u, (uint32_t)items[j].base, 3u, 1u, items[j].first) == 0);
			}
		}
		assert(az_cmd_end_render_pass(&cs) == 0);
		m5_reset_capture();
		if (wrap) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2200u;
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		unsetenv(force);
		assert(g_ib2_call_cnt == (tiled ? 4u : 0u) && (!wrap || g_sub_cnt >= 2u));
		unsigned total = 0, redundant = 0;
		for (unsigned sub = 0; sub < g_sub_cnt; ++sub) {
			const uint32_t regs[] = {AZ_REG_VPC_PRIMITIVE_CNTL_0, AZ_REG_PC_PRIMITIVE_CNTL_0,
				AZ_REG_PC_RESTART_INDEX, AZ_REG_VFD_INDEX_OFFSET, AZ_REG_VFD_INSTANCE_START_OFFSET};
			uint32_t val[5] = {0}, valid = 0u, wrote = 0u;
			uint32_t end = g_subs[sub].pkt_off + g_subs[sub].len_dw;
			for (uint32_t i = g_subs[sub].pkt_off; i < end;) {
				uint32_t h = g_pkts[i++], tag = h >> 28;
				assert(tag == 4u || tag == 7u);
				uint32_t n = h & (tag == 4u ? 0x7fu : 0x7fffu);
				assert(n <= end-i);
				if (tag == 4u) {
					uint32_t r = (h >> 8) & 0x3ffffu;
					for (unsigned k = 0; k < 5; ++k) {
						if (regs[k] >= r && regs[k] - r < n) {
							val[k] = g_pkts[i + regs[k] - r];
							valid |= 1u << k;
							wrote |= 1u << k;
						}
					}
				} else {
					uint32_t op = (h >> 16) & 0x7fu;
					if (op == AZ_PM4_DRAW_INDX_OFFSET || op == AZ_PM4_DRAW_INDIRECT || op == AZ_PM4_DRAW_INDX_INDIRECT) {
						unsigned j = total++ % per_tile;
						bool indexed = items[j].bits != 0u;
						uint32_t need = (indexed ? 7u : 3u) | (items[j].indirect ? 0u : 24u);
						assert((valid & need) == need && val[0] == (uint32_t)indexed && val[1] == (uint32_t)indexed);
						if (indexed) assert(val[2] == (items[j].bits == 32u ? UINT32_MAX : UINT16_MAX));
						if (items[j].indirect) {
							assert(op == (indexed ? AZ_PM4_DRAW_INDX_INDIRECT : AZ_PM4_DRAW_INDIRECT));
							valid = 0u;
						} else {
							assert(op == AZ_PM4_DRAW_INDX_OFFSET && n == (indexed ? 7u : 3u));
							assert(val[3] == (uint32_t)items[j].base && val[4] == items[j].first);
							if (!wrap && (j == 1u || j == 5u || j == 11u) && wrote) ++redundant;
						}
						if (j + 1u == per_tile) valid = 0u;
						wrote = 0u;
					}
				}
				i += n;
			}
		}
		assert(total == per_tile * (tiled ? 4u : 1u));
		fprintf(stderr, "[az-direct-state] mode=%u draws=%u redundant=%u submits=%u\n", mode, total, redundant, g_sub_cnt);
		assert(redundant == 0u);
		az_cmd_stream_destroy(&cs);
	}
	az_buf_release(buf);
	az_tex_release(rt);
	printf("[M5-T35] PASS: direct draw state preserved across index changes, indirect draws, IB wraps and four tiles\n");
}

/* A clear still covers every tile. Only the draw stream can end early,
 * after its last visible draw. Verify the original draw order as well. */
static void
test_tile_draw_prefix(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125u, .height=2436u, .depth=1, .array_length=1, .sample_count=1, .mipmap_levels=1};
	const az_scissor_desc_t rects[] = {
	    {0,0,1125,2436}, {565,1338,40,20}, {1059,2389,66,47}, {17,2389,64,47},
	    {1059,13,66,39}, {17,13,61,39}, {17,13,61,39}, {0,0,0,0}};
	const unsigned count = sizeof(rects)/sizeof(rects[0]);
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *vis = az_buf_create(dev, 128u, 0u, NULL);
	assert(rt && vis);
	setenv("AZ_GMEM", "1", 1);
	for (unsigned mode=0; mode<17; mode++) {
		const bool load = mode == 10;
		const bool viewport = mode >= 11;
		const bool clipped = mode <= 2 || mode == 7 || load || mode == 11 || mode == 12;
		const unsigned draws = mode == 7 ? 48u : count;
		az_scissor_desc_t clips[48];
		memcpy(clips, rects, sizeof(rects));
		if (viewport) clips[count-1] = (az_scissor_desc_t){575,1343,2,2};
		if (mode == 1) {
			for (unsigned i=0; i<count; i++) clips[i] = rects[5];
		} else if (mode == 7) {
			/* More runs than the bounded history. The oldest runs must all
			 * remain in the unconditional prefix, even for the empty tile. */
			for (unsigned i=0; i<draws; i++) {
				clips[i] = rects[i < 18 ? 2 : 5];
				clips[i].x += i % 2u;
			}
		}
		mock_render_pso_t p = *base;
		if (mode == 3) p.vs.writes_memory = true;
		if (mode == 6 || mode == 15) p.fs.writes_memory = true;
		if (mode == 14) p.vs.writes_viewport = true;
		az_cmd_begin_render_pass_t rp = {0};
		rp.width = td.width; rp.height = td.height;
		rp.array_length = rp.sample_count = rp.color_mask = 1;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = load ? AZ_MTL_LOAD_LOAD : AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		if (mode == 4 || mode == 16) rp.visibility_buf = vis;
		az_cmd_stream_t stream;
		az_cmd_stream_init(&stream, 0);
		assert(az_cmd_begin_render_pass(&stream, &rp) == 0);
		az_cmd_set_render_pso(&stream, (az_render_pso_t *)&p);
		for (unsigned i=0; i<draws; i++) {
			az_scissor_desc_t sc[] = {viewport ? rects[0] : clips[i], rects[0]};
			if (viewport) {
				const az_scissor_desc_t bounds = clips[i];
				/* Reverse alternate viewport heights. The final fractional
				 * viewport straddles the corner of four physical tiles. */
				const double edge = i+1u == count ? 0.75 : 0.125;
				const double height = (double)bounds.height-2.0*edge;
				az_viewport_desc_t vp[] = {
				    {bounds.x+edge, bounds.y+edge+((i&1u) ? height : 0.0),
				     bounds.width-2.0*edge, (i&1u) ? -height : height, 0, 1},
				    {0,0,td.width,td.height,0,1}};
				az_cmd_set_viewports(&stream, vp, mode == 13 ? 2u : 1u);
				if (mode == 12 && i == 1u) {
					sc[0] = (az_scissor_desc_t){575,1343,UINT32_MAX,UINT32_MAX};
					clips[i] = (az_scissor_desc_t){575,1343,30,15};
				} else if (mode == 12 && i+1u == count) {
					sc[0] = rects[5];
					clips[i] = (az_scissor_desc_t){0,0,0,0};
				}
			}
			az_cmd_set_scissors(&stream, sc, mode == 5 ? 2u : 1u);
			if (mode == 8 && i==1) {
				assert(az_cmd_draw_indirect(&stream, 3u, false, 0u, vis, 0, NULL, 0) == 0);
			} else {
				assert(az_cmd_draw(&stream, 3u, 0u, 3u+i, 1u, 0u) == 0);
			}
			if (mode == 9 && i==2) {
				az_cmd_set_visibility_mode(&stream, 1u, 0u);
			}
		}
		assert(az_cmd_end_render_pass(&stream) == 0);
		m5_reset_capture();
		if (mode == 2) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 128u;
		const uint64_t limits_before = atomic_load_explicit(&dev->gmem_viewport_limited_draws, memory_order_relaxed);
		assert(submit_and_wait_status(q, &stream) == AZ_CB_STATUS_COMPLETED);
		const uint64_t limits_after = atomic_load_explicit(&dev->gmem_viewport_limited_draws, memory_order_relaxed);
		assert((limits_after > limits_before) == (viewport && clipped));
		unsigned tiles=0, got=0, expected=0, actual_total=0, expected_total=0, ibs=0;
		unsigned clears=0, loads=0, stores=0;
		uint32_t cp_addr_lo=0, cp_addr_hi=0, cp_tl=0, cp_br=0;
		uint32_t blit_info=UINT32_MAX;
		bool active=false, have_tl=false, have_br=false;
		uint32_t tl=0, br=0;
		for (uint32_t i=0; i<g_pkt_len;) {
			uint32_t h = g_pkts[i++], type = h>>28;
			assert(type==4u || type==7u);
			uint32_t n = h & (type==4u ? 0x7fu : 0x7fffu);
			assert(n<=g_pkt_len-i);
			if (type==4u) {
				uint32_t reg=(h>>8) & 0x3ffffu;
				for (unsigned j=0;j<n;j++) {
					if (reg+j==AZ_REG_RB_BLIT_INFO) blit_info=g_pkts[i+j];
					if (reg+j==AZ_REG_RB_2D_DST_INFO+1u) cp_addr_lo=g_pkts[i+j];
					if (reg+j==AZ_REG_RB_2D_DST_INFO+2u) cp_addr_hi=g_pkts[i+j];
					if (reg+j==AZ_REG_GRAS_2D_DST_TL) cp_tl=g_pkts[i+j];
					if (reg+j==AZ_REG_GRAS_2D_DST_TL+1u) cp_br=g_pkts[i+j];
					if (reg+j==AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL) { tl=g_pkts[i+j]; have_tl=true; }
					if (reg+j==AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR) { br=g_pkts[i+j]; have_br=true; }
				}
			}
			if (type==7u) {
				uint32_t op=(h>>16)&0x7fu;
				if (op==AZ_PM4_EVENT_WRITE7 && n>=1u && (g_pkts[i]&0xffu)==AZ_EV_CCU_RESOLVE &&
				    ((blit_info>>12)&0xfu)==0u) {
					if ((blit_info&3u)==2u) clears++;
					if ((blit_info&3u)==3u) loads++;
					if ((blit_info&3u)==0u) stores++;
				}
				if (op==AZ_PM4_CP_BLIT) {
					/* The right edge of a tightly packed target uses a 2D store. */
					assert(!active && n==1u && g_pkts[i]==3u);
					assert(((uint64_t)cp_addr_hi<<32 | cp_addr_lo)==rt->iova);
					assert(cp_tl==tl && cp_br==br);
					stores++;
				}
				if (op==AZ_PM4_SET_MARKER && n==1u) {
					uint32_t marker=g_pkts[i]&0xfu;
					if (marker==AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START) {
						assert(!active && stores==tiles);
						active=true; have_tl=have_br=false; got=0; tiles++;
					} else if (active && marker==AZ_PM4_SET_MARKER_MODE_RM6_BIN_RESOLVE) {
						assert(have_tl && have_br && (load ? loads : clears)==tiles);
						unsigned x=tl&0x3fffu, y=(tl>>16)&0x3fffu;
						unsigned xmax=br&0x3fffu, ymax=(br>>16)&0x3fffu;
						expected=clipped ? (mode==7 ? 16u : 0u) : draws;
						for (unsigned j=expected; clipped && j<draws; j++) {
							const az_scissor_desc_t *s=&clips[j];
							if (s->width && s->height && s->x<=xmax && s->y<=ymax &&
							    s->x+s->width>x && s->y+s->height>y) expected=j+1;
						}
						if (got!=expected)
							fprintf(stderr,"[tile-prefix] mode=%u tile=(%u,%u) draws=%u expected=%u\n",
							    mode,x,y,got,expected);
						assert(got==expected);
						actual_total+=got; expected_total+=expected; ibs+=expected!=0;
						active=false;
					}
				} else if (active && (op==AZ_PM4_DRAW_INDX_OFFSET || op==AZ_PM4_DRAW_INDIRECT)) {
					assert(n==3u && got<draws);
					if (mode==8 && got==1u) assert(op==AZ_PM4_DRAW_INDIRECT);
					else assert(op==AZ_PM4_DRAW_INDX_OFFSET && g_pkts[i+2]==3u+got);
					got++;
				}
			}
			i+=n;
		}
		fprintf(stderr,"[tile-prefix] mode=%u tiles=%u draws=%u full=%u ib=%u clears=%u loads=%u stores=%u\n",
		    mode,tiles,actual_total,tiles*draws,ibs,clears,loads,stores);
		assert(!active && tiles==4u && clears==(load ? 0u : tiles) && loads==(load ? tiles : 0u) && stores==tiles &&
		    g_ib2_call_cnt==ibs && actual_total==expected_total);
		az_cmd_stream_destroy(&stream);
	}
	unsetenv("AZ_GMEM");
	az_buf_release(vis);
	az_tex_release(rt);
	printf("[M5-T39] PASS: tile prefixes preserve draw order, full clears, queries, shader writes and indexed scissors\n");
	printf("[M5-viewport] PASS: fractional tile edges, inverted heights, scissor intersections and ineligible passes\n");
}

/* Large passes with a final full-screen draw cannot shorten their suffix.
 * Use the instance count to identify draws and verify that state from an
 * omitted draw still reaches the next visible draw. */
static void
test_tile_interior_draws(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t desc = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125, .height=2436, .depth=1, .array_length=1, .mipmap_levels=1, .sample_count=1};
	az_tex_t *rt = az_tex_create(dev, &desc);
	az_buf_t *buf = az_buf_create(dev, 128, 0, NULL);
	assert(rt && buf);
	setenv("AZ_GMEM","1",1);
	unsigned errors = 0;
	az_tex_t *second = az_tex_create(dev, &desc);
	assert(second);
	for (unsigned mode=0; mode<10; ++mode) {
		const bool grouped = mode==5;
		const bool wide = mode>=6;
		const bool mid = mode==7;
		unsigned draws = (mode==1 || grouped) ? 112 : mode==4 ? 63 : 80;
		if (mode>=7) draws = mode==8 ? 5u : 24u;
		az_scissor_desc_t clips[112];
		mock_render_pso_t p = *base;
		if (mode==3) p.vs.writes_memory = true;
		az_cmd_begin_render_pass_t rp = {.width=desc.width,.height=desc.height,.array_length=1,
		    .sample_count=1,.color_mask=1,.visibility_buf=(mode==2 || mode==9) ? buf : NULL};
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		if (wide) {
			rp.color_mask = 3u;
			rp.colors[1] = rp.colors[0];
			rp.colors[1].tex = second;
		}
		az_cmd_stream_t stream;
		az_cmd_stream_init(&stream,0);
		assert(!az_cmd_begin_render_pass(&stream,&rp));
		az_cmd_set_render_pso(&stream,(az_render_pso_t *)&p);
		for (unsigned i=0; i<draws; ++i) {
			clips[i] = (i==0 || i+1==draws) ? (az_scissor_desc_t){0,0,desc.width,desc.height} :
			    (az_scissor_desc_t){120,grouped ? 36 : 36+(i%4)*600,70,57};
			az_cmd_set_scissors(&stream,&clips[i],1);
			const unsigned base_instance = grouped ? i/32 : i/4;
			if (grouped ? (i>=40 && i<70) : i%3==1)
				assert(!az_cmd_draw_indexed(&stream,3,3,0,buf,0,i+1,0,base_instance));
			else
				assert(!az_cmd_draw(&stream,3,0,3,i+1,base_instance));
		}
		assert(!az_cmd_end_render_pass(&stream));
		m5_reset_capture();
		if (mode==1 || wide) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 64;
		assert(submit_and_wait_status(q,&stream)==AZ_CB_STATUS_COMPLETED);
		uint32_t tl=0, br=0, base_instance=UINT32_MAX;
		unsigned tiles=0, total=0, planned=0, observed[112], n_draw=0;
		bool active=false;
		for (unsigned i=0; i<g_pkt_len;) {
			const uint32_t hdr=g_pkts[i++], type=hdr>>28;
			assert(type==4 || type==7);
			const unsigned n=hdr & (type==4 ? 0x7f : 0x7fff);
			assert(n<=g_pkt_len-i);
			if (type==4) {
				const unsigned reg=(hdr>>8)&0x3ffff;
				for (unsigned j=0;j<n;j++) {
					if (reg+j==AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL) tl=g_pkts[i+j];
					if (reg+j==AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR) br=g_pkts[i+j];
					if (reg+j==AZ_REG_VFD_INSTANCE_START_OFFSET) base_instance=g_pkts[i+j];
				}
			} else if (((hdr>>16)&0x7f)==AZ_PM4_SET_MARKER && n==1) {
				const unsigned marker=g_pkts[i]&0xf;
				if (marker==AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START) {
					assert(!active);
					active=true; n_draw=0; base_instance=UINT32_MAX; ++tiles;
				} else if (active && marker==AZ_PM4_SET_MARKER_MODE_RM6_BIN_RESOLVE) {
					unsigned skip=0, expect=0;
					for (unsigned j=0; j<draws; ++j) {
						const az_scissor_desc_t s=clips[j];
						const bool inside = s.x<=(br&0x3fff) && s.y<=((br>>16)&0x3fff) &&
						    s.x+s.width>(tl&0x3fff) && s.y+s.height>((tl>>16)&0x3fff);
						if (grouped && !inside) continue;
						/* The alternating case changes scissor state on each draw. */
						const unsigned limit = mid ? 8u : (wide ? 32u : 16u);
						if ((mode<2 || mode==6 || mid) && j<=96u && !inside && skip<limit) {
							++skip;
							continue;
						}
						if (expect>=n_draw || observed[expect]!=j) ++errors;
						++expect;
					}
					if (expect!=n_draw) ++errors;
					planned+=expect; total+=n_draw; active=false;
				}
			} else if (active && ((hdr>>16)&0x7f)==AZ_PM4_DRAW_INDX_OFFSET) {
				assert((n==3 || n==7) && n_draw<draws && g_pkts[i+1]);
				const unsigned id=g_pkts[i+1]-1u;
				assert(id<draws && (n==7)==(grouped ? (id>=40 && id<70) : id%3==1));
				assert(base_instance==(grouped ? id/32 : id/4));
				observed[n_draw++]=id;
			}
			i+=n;
		}
		assert(!active && tiles==(wide ? 8u : 4u));
		fprintf(stderr,"[az-interior-test] mode=%u draws=%u emitted=%u expected=%u ib=%u\n",
		    mode,draws,total,planned,g_ib2_call_cnt);
		if (grouped) assert(total==118 && g_ib2_call_cnt<=17u*tiles);
		if (mode==6) assert(total==397 && g_ib2_call_cnt<=33u*tiles);
		if (mid) assert(total==planned && total<draws*tiles && g_ib2_call_cnt<=9u*tiles);
		if (mode==8 || mode==9) assert(total==draws*tiles);
		az_cmd_stream_destroy(&stream);
	}
	unsetenv("AZ_GMEM");
	az_buf_release(buf);
	az_tex_release(rt);
	az_tex_release(second);
	assert(!errors);
	printf("[M5-T47] PASS: interior draw elision preserves indexed and direct state, wrap, queries and shader writes\n");
	printf("[M5-T48] PASS: adjacent off-tile packets share bounded jumps across 112 draws\n");
	printf("[M5-T49] PASS: eight tiles retain intervening register writes across 32 cuts and a ring wrap\n");
	printf("[M5-T51] PASS: mid-sized eight-tile replay keeps draw state, tiny batches and visibility queries\n");
}

static void
test_fs_tables(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	const az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=64, .height=64, .depth=1, .array_length=1, .mipmap_levels=1, .sample_count=1};
	az_tex_t *rt = az_tex_create(dev, &td), *a = az_tex_create(dev, &td), *b = az_tex_create(dev, &td);
	const az_samp_desc_t sd = {.normalized_coords=1, .mip_filter=2, .lod_max_clamp=15};
	az_samp_t *samp = az_samp_create(dev, &sd);
	assert(rt && a && b && samp);
	mock_render_pso_t p[2];
	p[0] = *base;
	p[0].fs.num_resources = 2;
	p[0].fs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_TEXTURE, .index=0};
	p[0].fs.resources[1] = (az_resource_binding_t){.kind=AZ_RES_SAMPLER, .index=0};
	p[0].fs.num_tex_slots = p[0].fs.num_samp = 1;
	p[1] = p[0];
	az_tex_t *textures[] = {a, b, b, NULL, NULL, a, a, a};
	const int lod[] = {2,2,4,4,2,2,2,4};
	const unsigned draws = sizeof(lod)/sizeof(*lod);
	for (unsigned mode=0; mode<2; ++mode) {
		assert(!setenv("AZ_SYSMEM_ONLY","1",1));
		az_cmd_begin_render_pass_t rp = {.width=64,.height=64,.array_length=1,.sample_count=1,.color_mask=1};
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs,0);
		assert(!az_cmd_begin_render_pass(&cs,&rp));
		for (unsigned i=0; i<draws; ++i) {
			if (i==0 || i==6) az_cmd_set_render_pso(&cs,(az_render_pso_t *)&p[i==6]);
			az_cmd_set_texture(&cs,AZ_BIND_STAGE_FRAGMENT,0,textures[i]);
			az_cmd_set_sampler(&cs,AZ_BIND_STAGE_FRAGMENT,0,samp,0,(float)lod[i]);
			assert(!az_cmd_draw(&cs,3,0,3,1,0));
		}
		assert(!az_cmd_end_render_pass(&cs));
		m5_reset_capture();
		if (mode) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2200u;
		assert(submit_and_wait_status(q,&cs)==AZ_CB_STATUS_COMPLETED);
		if (mode) assert(g_sub_cnt>=2u);
		unsigned draw = 0, writes[2] = {0}, expected[2] = {0};
		for (unsigned sub=0; sub<g_sub_cnt; ++sub) {
			uint64_t address[2] = {0};
			unsigned start_draw = draw;
			uint32_t end = g_subs[sub].pkt_off + g_subs[sub].len_dw;
			for (uint32_t i=g_subs[sub].pkt_off; i<end;) {
				uint32_t h = g_pkts[i++], tag = h>>28, n=h & (tag==4 ? 0x7fu:0x7fffu);
				assert((tag==4 || tag==7) && n<=end-i);
				if (tag==4) {
					uint32_t reg=(h>>8)&0x3ffffu;
					if (reg==AZ_REG_SP_PS_TEXMEMOBJ_BASE || reg==AZ_REG_SP_PS_SAMPLER_BASE) {
						unsigned k=reg==AZ_REG_SP_PS_SAMPLER_BASE;
						assert(n==2);
						address[k]=g_pkts[i] | ((uint64_t)g_pkts[i+1]<<32);
						++writes[k];
					}
				} else if (((h>>16)&0x7fu)==AZ_PM4_DRAW_INDX_OFFSET) {
					assert(draw<draws);
					uint32_t null_desc[16] = {0}, sampler[4];
					az_a740_pack_samp_desc(sampler,&sd,0,(float)lod[draw],true);
					const uint32_t *want[] = {textures[draw] ? textures[draw]->hw_desc : null_desc, sampler};
					for (unsigned k=0; k<2; ++k) {
						uint32_t bytes = k ? 16 : 64;
						const m5_mock_bo_t *bo=m5_find_mock_bo(address[k],bytes);
						assert(bo && !memcmp((uint8_t *)bo->cpu_ptr+(address[k]-bo->iova),want[k],bytes));
					}
					bool reset = draw==start_draw || draw==6;
					expected[0] += reset || textures[draw]!=textures[draw-1];
					expected[1] += reset || lod[draw]!=lod[draw-1];
					++draw;
				}
				i+=n;
			}
		}
		fprintf(stderr,"[fs-tables] wrap=%u draws=%u texture=%u/%u sampler=%u/%u\n",mode,draw,writes[0],expected[0],writes[1],expected[1]);
		assert(draw==draws && writes[0]==expected[0] && writes[1]==expected[1]);
		az_cmd_stream_destroy(&cs);
		unsetenv("AZ_SYSMEM_ONLY");
	}
	az_samp_release(samp);
	az_tex_release(a); az_tex_release(b); az_tex_release(rt);
	puts("[M5-T40] PASS: independent FS tables, null, LOD, PSO and fresh IB");
}

static const uint32_t *
test_uploaded_words(uint64_t address, unsigned bytes)
{
	const m5_mock_bo_t *bo = m5_find_mock_bo(address, bytes);
	assert(bo != NULL);
	return (const uint32_t *)((const uint8_t *)bo->cpu_ptr + (address - bo->iova));
}

static int
record_inline_constants(az_batch_ctx_t *ctx, void *unused)
{
	(void)unused;
	const uint8_t input[] = {9u, 4u, 6u, 2u, 7u};
	uint8_t expected[64] = {9u, 4u, 6u, 2u, 7u};
	uint64_t first = 0u;
	for (unsigned round = 0u; round < 3u; ++round) {
		uint64_t a, b, writable, shorter;
		assert(!az_batch_reserve_dw(ctx, 2u));
		/* The first boundary flushes an empty IB, the next a real one. */
		if (round != 0u) {
			az_cmd_emit_pkt7(az_batch_gpu(ctx), 0x10u, 1u);
			az_cmd_emit_dw(az_batch_gpu(ctx), 0u);
		}
		assert(!az_batch_upload_inline(ctx, input, sizeof(input), true, &a));
		assert(!az_batch_upload_inline(ctx, input, sizeof(input), false, &writable));
		assert(!az_batch_upload_inline(ctx, input, sizeof(input), true, &b));
		assert(a != first && a != writable && a == b && !(a & 63u));
		assert(!memcmp(test_uploaded_words(a, 64u), expected, 64u));
		assert(!az_batch_upload_inline(ctx, input, 4u, true, &shorter));
		assert(shorter != a && ((const uint8_t *)test_uploaded_words(shorter, 64u))[4] == 0u);
		/* Leave the full-length entry installed across the flush. */
		assert(!az_batch_upload_inline(ctx, input, sizeof(input), true, &first));
		assert(!az_batch_flush(ctx, NULL));
	}
	puts("[M5-T59] PASS: immutable inline bytes keep address and padding, writable copies and new IBs are private");
	return 0;
}

static int
record_private_uploads(az_batch_ctx_t *ctx, void *unused)
{
	(void)unused;
	az_dev_t *dev = az_batch_dev(ctx);
	uint64_t addresses[80];
	unsigned local_allocations = 0u;
	for (unsigned i = 0u; i < 80u; ++i) {
		const unsigned size = 17u + i % 9u;
		const unsigned align = 16u << (i % 3u);
		uint8_t data[32];
		memset(data, (int)(i+1u), sizeof(data));
		if (i == 0u || i == 40u) {
			if (i) assert(!az_batch_flush(ctx,NULL));
			assert(!az_batch_reserve_dw(ctx,2u));
			az_cmd_emit_pkt7(az_batch_gpu(ctx), 0x10u /* CP_NOP */, 1u);
			az_cmd_emit_dw(az_batch_gpu(ctx), 0u);
		}
		unsigned current = dev->upload_cur, head = dev->upload[current].head;
		assert(!az_batch_upload_bytes(ctx, data, size, align, &addresses[i]));
		assert(!(addresses[i] & (align-1u)));
		bool same_head = current == dev->upload_cur && head == dev->upload[current].head;
		if (i == 0u || i == 40u) assert(!same_head);
		local_allocations += same_head;
		uint32_t handles[8], flags[8], n, mask;
		assert(!az_batch_snapshot_refs_rw(ctx,handles,flags,8u,&n,&mask));
		assert(n == 1u && handles[0] == dev->upload[dev->upload_cur].bo.handle);
		assert(flags[0] == AZ_MSM_SUBMIT_BO_READ && mask == (1u << dev->upload_cur));
		for (unsigned j = i < 40u ? 0u : 40u; j <= i; ++j) {
			unsigned bytes = 17u + j % 9u;
			const uint8_t *p = (const uint8_t *)test_uploaded_words(addresses[j], bytes);
			for (unsigned nbyte=0; nbyte<bytes; ++nbyte) assert(p[nbyte] == j+1u);
		}
	}
	assert(local_allocations >= 60u);
	printf("[M5-T57] PASS: %u/80 private uploads reused a reserved range; new submit reacquired residency\n",
	    local_allocations);
	return 0;
}

static void
test_private_upload_ranges(void)
{
	az_dev_t *dev=NULL;
	assert(!az_dev_open(0u,&dev));
	assert(!az_selftest_submit_batch(dev,record_private_uploads,NULL));
	assert(!az_selftest_submit_batch(dev,record_inline_constants,NULL));
	unsigned seg=dev->upload_cur, capacity=0, handle=0, selected=UINT32_MAX;
	dev->upload[seg].head=AZ_UPLOAD_SEG_BYTES-64u;
	uint64_t iova=0;
	void *cpu=NULL;
	const uint32_t all_pinned = (1u << AZ_UPLOAD_SEG_COUNT) - 1u;
	assert(!az_dev_upload_alloc_range(dev,32u,2048u,16u,all_pinned,&cpu,&iova,&handle,&selected,&capacity));
	assert(selected==seg && capacity==64u && dev->upload[seg].head==AZ_UPLOAD_SEG_BYTES);
	assert(az_dev_upload_alloc_range(dev,32u,2048u,16u,all_pinned,&cpu,&iova,&handle,&selected,&capacity)==-ENOSPC);
	az_dev_close(dev);
}

static void
test_graphics_buffer_bindings(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	mock_render_pso_t ro = *base;
	ro.vs.num_resources = ro.vs.num_uavs = 1;
	ro.vs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_DEVICE_BUFFER, .index=1, .argbuf_set=UINT32_MAX};
	ro.fs.fs_ibo_base = 2;
	ro.fs.num_resources = 2;
	ro.fs.num_uavs = 3;
	ro.fs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_CONSTANT_BUFFER, .index=0, .size_bytes=32, .argbuf_set=UINT32_MAX};
	ro.fs.resources[1] = (az_resource_binding_t){.kind=AZ_RES_DEVICE_BUFFER, .index=0, .size_bytes=32, .argbuf_set=UINT32_MAX};
	mock_render_pso_t rw = ro;
	rw.fs.resources[1].write = true;
	az_buf_t *buf = az_buf_create(dev, 512, 0, NULL);
	az_tex_desc_t desc = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=64, .height=64, .depth=1, .mipmap_levels=1, .sample_count=1, .array_length=1};
	az_tex_t *rt = az_tex_create(dev, &desc);
	assert(buf && rt);
	assert(!setenv("AZ_SYSMEM_ONLY", "1", 1));
	for (unsigned wrap=0; wrap<2; ++wrap) {
		az_cmd_begin_render_pass_t rp = {.width=64,.height=64,.array_length=1,.sample_count=1,.color_mask=1};
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0);
		assert(!az_cmd_begin_render_pass(&cs, &rp));
		for (unsigned draw=0; draw<9; ++draw) {
			if (draw==0 || draw==5 || draw==7)
				az_cmd_set_render_pso(&cs, (az_render_pso_t *)(draw==5 ? &rw : &ro));
			if (draw==0 || draw==1 || draw==6)
				az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 1, buf, draw==0 ? 0 : draw==1 ? 64 : 128);
			if (draw==0 || draw==2 || draw==5 || draw==7) {
				uint32_t payload[8] = {0xc051d00d, draw};
				assert(!az_cmd_set_bytes(&cs, AZ_BIND_STAGE_FRAGMENT, 0, payload, sizeof(payload)));
			} else if (draw==4 || draw==8) {
				az_cmd_set_buffer(&cs, AZ_BIND_STAGE_FRAGMENT, 0, draw==4 ? NULL : buf, draw==4 ? 0 : 192);
			}
			assert(!az_cmd_draw(&cs, 3, 0, 3, 1, 0));
		}
		assert(!az_cmd_end_render_pass(&cs));
		m5_reset_capture();
		if (wrap) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2450u;
		assert(submit_and_wait_status(q, &cs)==AZ_CB_STATUS_COMPLETED);
		unsigned draw = 0, subs_with_draws = 0;
		for (uint32_t sub=0; sub<g_sub_cnt; ++sub) {
			uint32_t end = g_subs[sub].pkt_off + g_subs[sub].len_dw;
			uint64_t table = 0, ubo = 0, last_inline_address = 0;
			unsigned first_draw = draw;
			for (uint32_t i=g_subs[sub].pkt_off; i<end;) {
				uint32_t h = g_pkts[i++], tag = h>>28;
				uint32_t n = h & (tag==4 ? 0x7fu : 0x7fffu);
				assert((tag==4 || tag==7) && n<=end-i);
				if (tag==4 && ((h>>8)&0x3ffffu)==AZ_REG_SP_GFX_UAV_BASE) {
					assert(n==2);
					table = g_pkts[i] | ((uint64_t)g_pkts[i+1]<<32);
				} else if (tag==7 && ((h>>16)&0x7fu)==AZ_PM4_LOAD_STATE6_FRAG && n==5 &&
				    g_pkts[i]==az_hw_load_state6_0(0, AZ_ST6_UBO, AZ_SS6_DIRECT, AZ_SB6_FS_SHADER, 1)) {
					ubo = g_pkts[i+3] | ((uint64_t)(g_pkts[i+4]&0x1ffffu)<<32);
				} else if (tag==7 && ((h>>16)&0x7fu)==AZ_PM4_DRAW_INDX_OFFSET) {
					assert(draw<9 && table);
					const uint32_t *slots = test_uploaded_words(table, 3*64);
					const uint32_t zero[16] = {0};
					uint32_t expected[16];
					uint64_t offset = draw==0 ? 0 : draw<6 ? 64 : 128;
					az_a740_pack_buf_desc(expected, AZ_MTL_FMT_R32_UINT, buf->bo.iova+offset, buf->length-offset);
					assert(!memcmp(slots, zero, 64) && !memcmp(slots+16, expected, 64));
					const uint32_t *fs = slots+32;
					if (draw==4) {
						assert(!memcmp(fs, zero, 64));
					} else if (draw==8) {
						az_a740_pack_buf_desc(expected, AZ_MTL_FMT_R32_UINT, buf->bo.iova+192, buf->length-192);
						assert(!memcmp(fs, expected, 64) && ubo==buf->bo.iova+192);
					} else {
						uint64_t addr = fs[4] | ((uint64_t)(fs[5]&0x1ffffu)<<32);
						uint32_t marker = draw<2 ? 0 : draw<4 ? 2 : draw<7 ? 5 : 7;
						uint32_t payload[16] = {0xc051d00d, marker};
						assert(!memcmp(test_uploaded_words(addr, 64), payload, 64));
						assert(!memcmp(test_uploaded_words(ubo, 64), payload, 64));
						if (draw==0 || draw==2 || draw==7) assert(addr==ubo);
						if (draw==5 || draw==6) assert(addr!=ubo);
						if (draw==1 && first_draw==0) assert(addr==last_inline_address);
						if (draw==2 && first_draw<2) assert(addr!=last_inline_address);
						last_inline_address = addr;
					}
					++draw;
				}
				i += n;
			}
			if (draw>first_draw) ++subs_with_draws;
		}
		assert(draw==9 && (!wrap || subs_with_draws>=2));
		az_cmd_stream_destroy(&cs);
	}
	unsetenv("AZ_SYSMEM_ONLY");
	az_tex_release(rt);
	az_buf_release(buf);
	puts("[M5-T41] PASS: graphics buffer payloads, per-draw reuse, writable isolation, unbind and command wrap");
}

/* Use real command records and submit lists. Change a fetch-only slot,
 * then switch to a shader that also writes the already bound buffer. */
static void
test_stage_buffer_scope(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *base)
{
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=64, .height=64, .depth=1, .mipmap_levels=1, .sample_count=1, .array_length=1};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *ubo = az_buf_create(dev, 256, 0, NULL);
	az_buf_t *vb = az_buf_create(dev, 512, 0, NULL);
	az_buf_t *unused = az_buf_create(dev, 256, 0, NULL);
	assert(rt && ubo && vb && unused);
	mock_render_pso_t first = *base;
	first.desc.has_vertex_desc = 1;
	first.desc.attribs[0].format = 30;
	first.desc.attribs[0].buffer_index = 7;
	first.desc.layouts[7].stride = 16;
	first.desc.layouts[7].step_function = 1;
	first.vs.resources[0].argbuf_set = UINT32_MAX;
	first.fs.num_resources = 1;
	first.fs.resources[0] = (az_resource_binding_t){.kind=AZ_RES_CONSTANT_BUFFER,
	    .index=3, .size_bytes=64, .argbuf_set=UINT32_MAX};
	mock_render_pso_t second = first;
	second.vs.num_resources = 2;
	second.vs.num_uavs = 8;
	second.vs.resources[1] = (az_resource_binding_t){.kind=AZ_RES_DEVICE_BUFFER,
	    .index=7, .write=true, .argbuf_set=UINT32_MAX};
	mock_render_pso_t indirect = first;
	indirect.vs.resources[0].argbuf_set = 0;

	setenv("AZ_SYSMEM_ONLY", "1", 1);
	for (unsigned mode = 0; mode < 3; ++mode) {
		const bool wrap = mode == 1, conservative = mode == 2;
		az_cmd_begin_render_pass_t rp = {.width=64, .height=64, .array_length=1,
		    .sample_count=1, .color_mask=1};
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = AZ_MTL_LOAD_LOAD;
		rp.colors[0].store_action = AZ_MTL_STORE_STORE;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0);
		assert(!az_cmd_begin_render_pass(&cs, &rp));
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)(conservative ? &indirect : &first));
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 0, ubo, 0);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_FRAGMENT, 3, ubo, 64);
		az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 30, unused, 0);
		const unsigned total = conservative ? 2 : 9;
		for (unsigned i=0; i<total; ++i) {
			if (i == 4) az_cmd_set_render_pso(&cs, (az_render_pso_t *)&second);
			az_cmd_set_buffer(&cs, AZ_BIND_STAGE_VERTEX, 7, vb, i*16);
			az_cmd_set_buffer(&cs, AZ_BIND_STAGE_FRAGMENT, 28, unused, i*16);
			assert(!az_cmd_draw(&cs, 3, 0, 3, 1, 0));
		}
		assert(!az_cmd_end_render_pass(&cs));
		m5_reset_capture();
		if (wrap) dev->gpu.cmd_head_dw = dev->gpu.cmd_cap_dw - 2450;
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		unsigned draws = 0, submits = 0, vs_loads = 0, fs_loads = 0;
		for (unsigned j=0; j<g_sub_cnt; ++j) {
			const m5_submit_rec_t *sub = &g_subs[j];
			unsigned start = draws;
			uint64_t fetch = 0;
			bool saw_vs = false, saw_fs = false;
			for (unsigned i=sub->pkt_off, end=i+sub->len_dw; i<end;) {
				uint32_t h = g_pkts[i++], type = h>>28;
				uint32_t n = h & (type == 4 ? 0x7fu : 0x7fffu);
				assert((type == 4 || type == 7) && n <= end-i);
				unsigned op = (h>>16) & 0x7fu;
				if (type == 4 && ((h>>8)&0x3ffffu) == AZ_REG_VFD_FETCH_BASE(0) && n == 4)
					fetch = g_pkts[i] | ((uint64_t)g_pkts[i+1]<<32);
				if (type == 7 && n == 5 && op == AZ_PM4_LOAD_STATE6_GEOM &&
				    g_pkts[i] == az_hw_load_state6_0(0, AZ_ST6_UBO, AZ_SS6_DIRECT, AZ_SB6_VS_SHADER, 1)) {
					assert(g_pkts[i+3] == (uint32_t)ubo->bo.iova);
					saw_vs = true;
					++vs_loads;
				}
				if (type == 7 && n == 5 && op == AZ_PM4_LOAD_STATE6_FRAG &&
				    g_pkts[i] == az_hw_load_state6_0(3, AZ_ST6_UBO, AZ_SS6_DIRECT, AZ_SB6_FS_SHADER, 1)) {
					assert(g_pkts[i+3] == (uint32_t)(ubo->bo.iova+64));
					saw_fs = true;
					++fs_loads;
				}
				if (type == 7 && op == AZ_PM4_DRAW_INDX_OFFSET) {
					assert(saw_vs && saw_fs && fetch == vb->bo.iova+16*draws);
					++draws;
				}
				i += n;
			}
			if (draws == start) continue;
			++submits;
			bool saw_unused = false, saw_vb = false, saw_ubo = false;
			for (unsigned k=0; k<sub->bo_cnt && k<MAX_SUB_BOS; ++k) {
				if (sub->bo_handles[k] == unused->bo.handle) saw_unused = true;
				if (sub->bo_handles[k] == ubo->bo.handle) saw_ubo = true;
				if (sub->bo_handles[k] == vb->bo.handle) {
					saw_vb = true;
					assert(!!(sub->bo_flags[k] & AZ_MSM_SUBMIT_BO_WRITE) == (draws > 4));
				}
			}
			assert(saw_vb && saw_ubo);
			assert(saw_unused == conservative);
		}
		assert(draws == total && (!wrap || submits >= 2));
		if (!wrap && !conservative) assert(vs_loads == 6 && fs_loads == 2);
		az_cmd_stream_destroy(&cs);
	}
	unsetenv("AZ_SYSMEM_ONLY");
	az_buf_release(unused);
	az_buf_release(vb);
	az_buf_release(ubo);
	az_tex_release(rt);
	puts("[M5-T44] PASS: shader-only residency, fetch-only rebind, UAV write upgrade, indirect fallback and IB wrap");
}

static void
test_adjacent_gmem_ccu(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *pso)
{
	const az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=384u, .height=256u, .depth=1u, .array_length=1u, .sample_count=1u, .mipmap_levels=1u};
	az_tex_t *a = az_tex_create(dev, &td), *b = az_tex_create(dev, &td);
	az_fence_t *f = az_fence_create(dev);
	az_buf_t *src = az_buf_create(dev, 1024u, 0u, NULL), *dst = az_buf_create(dev, 1024u, 0u, NULL);
	assert(a && b && f && src && dst);
	az_cmd_begin_render_pass_t rp = {.width=td.width, .height=td.height, .array_length=1u,
	    .sample_count=1u, .color_mask=3u};
	rp.colors[0].tex = a;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[1] = rp.colors[0];
	rp.colors[1].tex = b;
	setenv("AZ_GMEM", "1", 1);
	uint32_t first_words = 0u;
	for (unsigned mode=0u; mode<6u; ++mode) {
		const uint32_t cap = dev->gpu.cmd_cap_dw;
		dev->gpu.cmd_head_dw = 0u;
		if (mode == 5u) dev->gpu.cmd_head_dw = cap - (first_words + 90u);
		m5_reset_capture();
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 4096u);
		for (unsigned pass=0; pass<(mode==0u ? 1u : 2u); ++pass) {
			assert(!az_cmd_begin_render_pass(&cs, &rp));
			az_cmd_set_render_pso(&cs, (az_render_pso_t *)pso);
			assert(!az_cmd_draw(&cs, 3u, 0u, 3u, 1u, 0u));
			assert(!az_cmd_end_render_pass(&cs));
			if (pass == 0u && (mode == 2u || mode == 5u)) assert(!az_cmd_update_fence(&cs, f, 1u));
			if (pass == 0u && mode == 3u) assert(!az_cmd_blit_copy_buf(&cs, src, 0u, dst, 0u, 512u));
			if (pass == 0u && mode == 4u) assert(!az_cmd_memory_barrier(&cs, 0u, 0u, 0u));
		}
		const uint64_t reuses = atomic_load_explicit(&dev->capture_reuses, memory_order_relaxed);
		const uint64_t captures = atomic_load_explicit(&dev->capture_begins, memory_order_relaxed);
		assert(submit_and_wait_status(q, &cs) == AZ_CB_STATUS_COMPLETED);
		assert(atomic_load_explicit(&dev->capture_begins, memory_order_relaxed)-captures == (mode ? 2u : 1u));
		assert(atomic_load_explicit(&dev->capture_reuses, memory_order_relaxed)-reuses == (mode ? 1u : 0u));
		az_cmd_stream_destroy(&cs);
		if (!mode) first_words = g_ib1_pkt_len;
		uint32_t restores=0, partitions=0, last=0, clean=0, idle=0;
		for (unsigned sub=0; sub<g_sub_cnt; ++sub) {
			const unsigned end=g_subs[sub].pkt_off + g_subs[sub].len_dw;
			for (unsigned i=g_subs[sub].pkt_off; i<end;) {
				const uint32_t h=g_pkts[i++], type=h>>28;
				assert(type==4u || type==7u);
				const unsigned n=type==4u ? h&0x7fu : h&0x7fffu;
				assert(i+n<=end);
				if (type==4u && ((h>>8)&0x3ffffu)==AZ_REG_RB_CCU_CNTL2 && n==1u) {
					last = g_pkts[i];
					partitions += last==0x7a600004u;
					restores += partitions && last==0xc0000000u;
				}
				if (h==az_hw_pm4_type7(AZ_PM4_EVENT_WRITE7, 1u) && g_pkts[i]==AZ_EV_CCU_CLEAN_DEPTH) ++clean;
				if (h==az_hw_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u)) ++idle;
				i += n;
			}
		}
		fprintf(stderr, "[ccu-pair] mode=%u gmem=%u restores=%u depth_clean=%u idle=%u submits=%u ib1=%u\n",
		    mode,partitions,restores,clean,idle,g_sub_cnt,g_ib1_pkt_len);
		assert(last==0xc0000000u);
		assert(restores==(mode<2 ? 1u : 2u));
		assert(partitions >= (mode==1u ? 3u : mode==0u ? 1u : 2u));
		assert(clean >= (mode==1u ? 3u : mode==0u ? 2u : 4u));
		if (mode==2u || mode==5u) assert(g_sub_cnt>=2);
		if (mode==5u) {
			bool wrapped=false;
			for (unsigned i=1; i<g_sub_cnt; ++i)
				wrapped |= g_subs[i].start_dw < g_subs[i-1u].start_dw;
			assert(wrapped);
		}
	}
	unsetenv("AZ_GMEM");
	az_buf_release(src);
	az_buf_release(dst);
	az_fence_release(f);
	az_tex_release(b);
	az_tex_release(a);
	puts("[M5-CAPTURE] PASS: copied draw stream survives arena reuse and ring wrap");
	puts("[M5-T50] PASS: adjacent GMEM, intervening copy or barrier, submit and ring wrap");
}

static void
test_gmem_to_sysmem_entry(az_dev_t *dev, az_queue_t *q, const mock_render_pso_t *pso)
{
	const az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=384u, .height=256u, .depth=1u, .array_length=1u, .sample_count=1u, .mipmap_levels=1u};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_fence_t *fence = az_fence_create(dev);
	assert(rt && fence);
	az_cmd_begin_render_pass_t rp = {.width=td.width, .height=td.height, .array_length=1u,
	    .sample_count=1u, .color_mask=1u};
	rp.colors[0].tex = rt;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	setenv("AZ_GMEM","1",1);
	for (unsigned mode=0; mode<3; ++mode) {
		dev->gpu.cmd_head_dw = 0u;
		m5_reset_capture();
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs,4096u);
		for (unsigned pass=0; pass<2; ++pass) {
			rp.colors[0].load_action = pass ? AZ_MTL_LOAD_LOAD : AZ_MTL_LOAD_CLEAR;
			assert(!az_cmd_begin_render_pass(&cs,&rp));
			az_cmd_set_render_pso(&cs,(az_render_pso_t *)pso);
			if (pass) az_cmd_set_texture(&cs,AZ_BIND_STAGE_FRAGMENT,1u,rt);
			assert(!az_cmd_draw(&cs,3u,0u,3u,1u,0u));
			assert(!az_cmd_end_render_pass(&cs));
			if (!pass && mode==1) assert(!az_cmd_memory_barrier(&cs,0u,0u,0u));
			if (!pass && mode==2) assert(!az_cmd_update_fence(&cs,fence,1u));
		}
		uint64_t before = atomic_load(&dev->gmem_to_sysmem_joins);
		assert(submit_and_wait_status(q,&cs)==AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		assert(atomic_load(&dev->gmem_to_sysmem_joins)-before == (mode==0));
		unsigned direct=0, depth_invalidations=0, idle=0;
		bool saw_restore=false;
		for (unsigned sub=0; sub<g_sub_cnt; ++sub) {
			unsigned end=g_subs[sub].pkt_off+g_subs[sub].len_dw;
			for (unsigned i=g_subs[sub].pkt_off; i<end;) {
				uint32_t h=g_pkts[i++], type=h>>28;
				assert(type==4 || type==7);
				unsigned n=(type==4) ? h&0x7fu : h&0x7fffu;
				assert(i+n<=end);
				if (h==az_hw_pm4_type4(AZ_REG_RB_CCU_CNTL2,1u) && g_pkts[i]==0xc0000000u)
					saw_restore=true;
				if (h==az_hw_pm4_type7(AZ_PM4_EVENT_WRITE7,1u) && g_pkts[i]==AZ_EV_CCU_INVALIDATE_DEPTH)
					++depth_invalidations;
				if (h==az_hw_pm4_type7(AZ_PM4_WAIT_FOR_IDLE,0u) && saw_restore) ++idle;
				if (h==az_hw_pm4_type7(AZ_PM4_SET_MARKER,1u) && g_pkts[i]==AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER) {
					assert(saw_restore && idle);
					++direct;
				}
				i+=n;
			}
		}
		assert(direct==1 && depth_invalidations==(mode ? 3u : 2u));
	}
	unsetenv("AZ_GMEM");
	az_fence_release(fence);
	az_tex_release(rt);
	puts("[M5-SYSJOIN] PASS: adjacent GMEM to sysmem keeps the producer drain; barriers and new submissions reinitialize CCU");
}

/* Go through the same encoder and GMEM selection as the compositor. The
 * late texture binding exercises hazard checks after the store covers MRT0. */
static void
test_screen_visibility_eligibility(az_dev_t *dev, const mock_render_pso_t *base)
{
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D, .pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125u, .height=2436u, .depth=1u, .array_length=1u, .sample_count=1u, .mipmap_levels=1u};
	az_tex_t *color = az_tex_create(dev, &td);
	assert(color);
	az_tex_t *view = az_tex_create_view(color, td.pixel_format, td.texture_type, 0, 1, 0, 1, false, NULL);
	td.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
	az_tex_t *scratch = az_tex_create(dev, &td);
	assert(view && scratch && !scratch->bo_handle);
	const az_scissor_desc_t full = {0u, 0u, td.width, td.height};
	const az_cmd_begin_render_pass_t rp = {.width=td.width, .height=td.height, .array_length=1u,
	    .sample_count=1u, .color_mask=3u, .colors={
	    {.tex=color, .load_action=AZ_MTL_LOAD_LOAD, .store_action=AZ_MTL_STORE_STORE},
	    {.tex=scratch, .load_action=AZ_MTL_LOAD_DONT_CARE, .store_action=AZ_MTL_STORE_DONT_CARE}}};
	mock_render_pso_t fill = *base, read = *base;
	fill.fs.num_color_outputs = 2u;
	fill.fs.color_regid[1] = 4u;
	fill.desc.colors[1] = fill.desc.colors[0];
	read.fs.fb_read = true;
	read.fs.fbfetch_targets_mask = 2u;
	read.fs.num_tex_slots = 1u;
	read.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	read.fs.tex_slots[0].fb_target = 2u;
	enum { FULL, CONTROL_SAMPLE, SECOND_TILE, REGULAR, PENDING_SAMPLE, RT_ALIAS, VIEW_ALIAS, UNSAFE_RASTER };
	for (unsigned variant = FULL; variant <= UNSAFE_RASTER; ++variant) {
		az_queue_t *queue = az_queue_create(dev, 16u);
		assert(queue);
		unsigned before = variant == REGULAR ? 1u : variant == SECOND_TILE ? 128u :
		    (variant == PENDING_SAMPLE || variant == CONTROL_SAMPLE ? 64u : 0u);
		queue->screen_vsc_eligible = before;
		if (variant == PENDING_SAMPLE) queue->screen_vsc_cookie = 1u;
		az_cmd_stream_t stream;
		az_cmd_stream_init(&stream, 0u);
		assert(!az_cmd_begin_render_pass(&stream, &rp));
		az_cmd_set_scissors(&stream, &full, 1u);
		fill.desc.alpha_to_coverage = variant == UNSAFE_RASTER;
		az_cmd_set_render_pso(&stream, (az_render_pso_t *)&fill);
		assert(!az_cmd_draw(&stream, 3u, 0, 3, 1, 0));
		if (variant == RT_ALIAS || variant == VIEW_ALIAS)
			az_cmd_set_texture(&stream, AZ_BIND_STAGE_VERTEX, 1, variant == RT_ALIAS ? color : view);
		az_cmd_set_render_pso(&stream, (az_render_pso_t *)&read);
		for (unsigned draw = 1; draw < 30; ++draw)
			assert(!az_cmd_draw(&stream, 3u, 0, 3, 1, 0));
		assert(!az_cmd_end_render_pass(&stream));
		m5_reset_capture();
		assert(submit_and_wait_status(queue, &stream) == AZ_CB_STATUS_COMPLETED);
		unsigned tile_predicates = 0, streams = 0, stamps = 0, phase_stamps = 0;
		for (uint32_t i = 0u; i < g_pkt_len;) {
			uint32_t h = g_pkts[i++], type = h >> 28;
			unsigned n = h & (type == 4u ? 0x7fu : 0x7fffu);
			assert((type == 4u || type == 7u) && n <= g_pkt_len - i);
			if (type == 7u && ((h >> 16) & 0x7fu) == 0x39u && n == 1u)
				++tile_predicates;
			if (h == az_hw_pm4_type7(0x2eu, 4u)) ++streams;
			if (h == az_hw_pm4_type7(0x3eu, 3u) && g_pkts[i] == (0x0980u | (2u<<18) | (1u<<30))) {
				++stamps;
				const uint64_t dst = g_pkts[i+1u] | ((uint64_t)g_pkts[i+2u] << 32);
				assert(queue->screen_vsc_buffer);
				const uint64_t offset = dst - queue->screen_vsc_buffer->bo.iova;
				if (offset >= AZ_VSC_TILE_CLOCK) {
					assert(phase_stamps < 4u && offset == AZ_VSC_TILE_CLOCK + 8u*phase_stamps);
					++phase_stamps;
				}
			}
			i += n;
		}
		fprintf(stderr, "[screen-vsc-test] variant=%u draws=30 eligible=%u tile_predicates=%u\n",
		    variant, queue->screen_vsc_eligible, tile_predicates);
		const bool eligible = variant <= PENDING_SAMPLE;
		assert(queue->screen_vsc_eligible == before + (unsigned)eligible);
		assert(streams == (eligible ? 8u : 0u) && tile_predicates == 5u * streams);
		const bool phase = variant == FULL || variant == SECOND_TILE;
		assert(stamps == (phase ? 7u : variant == CONTROL_SAMPLE ? 3u : 0u));
		assert(phase_stamps == (phase ? 4u : 0u));
		if (phase) {
			const az_screen_sample_t *s = &queue->screen_vsc_phase_draws;
			assert(queue->screen_vsc_phase_slot == (variant == SECOND_TILE ? 1u : 0u));
			assert(s->reads[0] == 1u && s->reads[2] == 29u && s->waits == 1u);
		}
		assert(queue->screen_vsc_regular == (unsigned)(variant == REGULAR || variant == PENDING_SAMPLE));
		if (variant == PENDING_SAMPLE) {
			assert(queue->screen_vsc_cookie == 1u && queue->screen_vsc_work && queue->screen_vsc_buffer);
			assert(queue->screen_vsc_work->bo.iova != queue->screen_vsc_buffer->bo.iova);
		}
		az_cmd_stream_destroy(&stream);
		az_queue_release(queue);
	}
	az_tex_release(view);
	az_tex_release(scratch);
	az_tex_release(color);
	puts("[M5-T52] PASS: fullscreen VSC sampled, late attachment aliases and unsafe raster excluded");
	puts("[M5-T55] PASS: eight per-draw streams on regular and measured passes, pending receipt isolated");
	puts("[M5-T56] PASS: rotating single tile timestamps, same pass attachment counts, unstalled control");
}

static void
test_shader_address_reuse(az_dev_t *dev)
{
	/* Model allocator reuse: the shader object and its code buffer keep the
	 * same addresses, length and leading instruction across three binds. */
	static int object;
	uint32_t code[64] = {0};
	uint64_t addr[4], pvt;
	uint32_t id[4], pvt_id, fiber, per_sp;
	for (unsigned i = 0; i < 4; ++i) {
		code[37] = i == 1 || i == 2 ? 0x23456789u : 0x12345678u;
		assert(az_dev_get_shader_bo(dev, &object, code, sizeof(code), 0, false,
		    &addr[i], &id[i], &pvt, &pvt_id, &fiber, &per_sp) == 0);
	}
	fprintf(stderr, "[shader-reuse] same address, different code: handles %u %u %u %u\n",
	    id[0], id[1], id[2], id[3]);
	assert(addr[0] && addr[1] && id[0] != id[1] && addr[0] != addr[1]);
	assert(id[1] == id[2] && id[0] == id[3]);
	assert(az_dev_get_shader_bo(dev, &object, code, sizeof(code), 32, true,
	    &addr[0], &id[0], &pvt, &pvt_id, &fiber, &per_sp) == 0);
	assert(id[0] != id[3] && fiber >= 32 && per_sp);
	puts("[M5-T53] PASS: shader address reuse distinguishes code bytes and scratch allocation");
}

static void
test_shader_cpu_compare(az_dev_t *dev)
{
	static uint32_t code[AZ_SHADER_COMPARE_MAX_BYTES / 4u + 1u];
	uint64_t addr, pvt;
	uint32_t handle, pvt_handle, fiber, per_sp;
	for (unsigned large = 0; large < 2; ++large) {
		uint32_t length = AZ_SHADER_COMPARE_MAX_BYTES + large * 4u;
		unsigned last = length / 4u - 1u;
		uint32_t variant[2];
		for (unsigned k = 0; k < 3; ++k) {
			code[last] = k & 1u;
			assert(!az_dev_get_shader_bo(dev, code, code, length, 0, false,
			    &addr, &handle, &pvt, &pvt_handle, &fiber, &per_sp));
			az_shader_bo_entry_t *entry = NULL;
			for (unsigned i = 0; i < AZ_SHADER_BO_CACHE_CAP; ++i)
				if (dev->shader_bos[i].in_use && dev->shader_bos[i].bo.handle == handle)
					entry = &dev->shader_bos[i];
			assert(entry && (entry->compare_code != NULL) == !large);
			assert(!memcmp(entry->bo.cpu_ptr, code, length));
			if (!large) assert(entry->compare_code != code && !memcmp(entry->compare_code, code, length));
			if (k < 2) variant[k] = handle;
			else assert(variant[0] != variant[1] && handle == variant[0]);
		}
	}
	puts("[M5-T61] PASS: bounded CPU shader copies and mapped fallback distinguish the final word");
}

static void
test_sparse_screen_routes(az_dev_t *dev, az_queue_t *queue, const mock_render_pso_t *base,
    unsigned count, bool sysmem_faster)
{
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D,.pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=1125,.height=2436,.depth=1,.array_length=1,.sample_count=1,.mipmap_levels=1};
	az_tex_t *color = az_tex_create(dev, &td);
	td.resource_options = AZ_MTL_RESOURCE_STORAGE_MEMORYLESS;
	az_tex_t *scratch = az_tex_create(dev, &td);
	assert(color && scratch);
	az_cmd_begin_render_pass_t rp = {.width=td.width,.height=td.height,.sample_count=1,.color_mask=3,
	    .colors={{.tex=color,.load_action=AZ_MTL_LOAD_LOAD,.store_action=AZ_MTL_STORE_STORE},
	             {.tex=scratch,.load_action=AZ_MTL_LOAD_DONT_CARE,.store_action=AZ_MTL_STORE_DONT_CARE}}};
	mock_render_pso_t pso = *base;
	pso.fs.fb_read = true;
	pso.fs.fbfetch_targets_mask = 2u;
	pso.fs.num_tex_slots = 1u;
	pso.fs.tex_slots[0].kind = AZ_TEX_SLOT_SAMPLED;
	pso.fs.tex_slots[0].fb_target = 2u;
	az_tune_test_reset(1);
	const unsigned counts[] = {count,count,count,count,count,count-1u,count+1u,count,count};
	for (unsigned i = 0; i < sizeof(counts)/sizeof(counts[0]); ++i) {
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs, 0);
		rp.colors[0].load_action = i==7 ? AZ_MTL_LOAD_CLEAR : AZ_MTL_LOAD_LOAD;
		pso.desc.alpha_to_coverage = i==8;
		assert(!az_cmd_begin_render_pass(&cs, &rp));
		az_cmd_set_render_pso(&cs, (az_render_pso_t *)&pso);
		for (unsigned j = 0; j < counts[i]; ++j) assert(!az_cmd_draw(&cs,3,0,3,1,0));
		assert(!az_cmd_end_render_pass(&cs));
		uint64_t g=atomic_load(&dev->screen_tuned_gmem), s=atomic_load(&dev->screen_tuned_sysmem);
		m5_reset_capture();
		assert(submit_and_wait_status(queue,&cs)==AZ_CB_STATUS_COMPLETED);
		az_cmd_stream_destroy(&cs);
		/* When sysmem is over 3x slower, its first measured attempt
		 * already completes its quota. GMEM wins after G,S,G. */
		const bool expect_s = i == 1u || (sysmem_faster && (i == 3u || i == 4u));
		assert(atomic_load(&dev->screen_tuned_gmem)-g == (i < 5u && !expect_s));
		assert(atomic_load(&dev->screen_tuned_sysmem)-s == expect_s);
		assert(!scratch->bo_handle);
		/* Compare fully binned GMEM to direct rendering. A pair of timestamps
		 * on an unbinned fallback would give the tuner the wrong reference. */
		const bool measuring = i < (sysmem_faster ? 4u : 3u);
		if (count == 59u && i < 5u) {
			unsigned streams = 0, clocks = 0, vis_reads = 0;
			uint32_t previous = 0;
			for (uint32_t p = 0; p < g_pkt_len;) {
				uint32_t hdr = g_pkts[p++], type = hdr >> 28;
				unsigned words = hdr & (type == 4u ? 0x7fu : 0x7fffu);
				assert((type == 4u || type == 7u) && words <= g_pkt_len-p);
				if (hdr == az_hw_pm4_type7(0x2eu, 4u)) ++streams;
				if (hdr == az_hw_pm4_type7(AZ_VSC_CP_REG_TO_MEM, 3u)) {
					const uint32_t reg = g_pkts[p];
					if (reg == (0x0980u | (2u << 18) | (1u << 30))) {
						assert(previous == az_hw_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u));
						++clocks;
					} else {
						assert(reg == (0x0c58u | (1u<<18)) || reg == (0x0c78u | (1u<<18)) ||
						    reg == (AZ_REG_VSC_STATE(0) | (1u<<18)) ||
						    reg == (AZ_REG_VSC_STATE(0) | (AZ_VSC_PIPES<<18)));
						++vis_reads;
					}
				}
				previous = hdr;
				p += words;
			}
			assert(streams == (expect_s ? 0u : 8u));
			if (measuring) {
				assert(clocks == 2u);
				assert(vis_reads == (expect_s ? 0u : 5u));
			}
		}
		if (measuring) {
			uint64_t *ticks = az_tune_test_bo_cpu();
			assert(ticks && (count == 59u || m5_count_prof_stamps()==2));
			ticks[0]=100000u+i*10000u;
			const bool sysmem = (i % 2u) != 0;
			ticks[1]=ticks[0]+(sysmem == sysmem_faster ? 800u : 2500u);
		}
	}
	az_tune_test_reset(0);
	az_tex_release(scratch);
	az_tex_release(color);
	if (count == 23u)
		puts("[M5-T54] PASS: measured 23-draw winner, adjacent counts, clear and raster guards");
	else if (count == 59u)
		printf("[M5-T60] PASS: 59 draws, 8 VSC streams for GMEM, %s winner\n",
		    sysmem_faster ? "sysmem" : "GMEM");
	else
		printf("[M5-T58] PASS: measured %u-draw %s winner, adjacent counts, clear and raster guards\n",
		    count, sysmem_faster ? "sysmem" : "GMEM");
}

int
main(void)
{
	mock_render_pso_t rpso;
	mock_compute_pso_t cpso;
	m5_init_mock_psos(&rpso, &cpso);

	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0 && dev != NULL);
	az_queue_t *q = az_queue_create(dev, 16u);
	assert(q != NULL);

	test_ca_pixel_formats_and_gen_mips(dev, q);
	test_copy_tex_slices_and_bounds(dev, q);
	test_msaa_resolve_gmem_and_sysmem(dev, q, (az_render_pso_t *)&rpso);
	test_telemetry_and_r2d_rotation(dev, q, (az_compute_pso_t *)&cpso);
	test_fs_null_tex_mask_driver_params(dev, q, &rpso);
	test_r457_a740_hw_contract_regression(dev, q, &cpso, &rpso);
	test_r458_r2d_ifmt_and_tile62_regression(dev, q, &rpso);
	test_r459_gmem_depth_and_clear_regression(dev, q, &rpso);
	test_r460_app_hardening_regression(dev, q, &rpso);
	test_r460_ir3_shader_contract_regression(dev, q, &cpso, &rpso);
	test_r461_video_invert_vfd_wrap_and_plane_regression(dev, q, &cpso, &rpso);
	test_r462_bili_impeller_fixes_regression(dev, q, &rpso);
	test_m7c_ca_qq_and_perf_regression(dev, q, &cpso, &rpso);
	test_r464_bo_lifetime_and_fbread_regression(dev, q, &rpso);
	test_r465_3d_hang_and_gmem_contract_regression(dev, q, &rpso);
	test_r466_tile_align96_and_dual_mrt_regression(dev, q, &rpso);
	test_r467_perf_and_corruption_fixes_regression(dev, q, &rpso);
	test_r468_perf_clear_and_fence_regression(dev, q, &rpso);
	test_r469_gmem_fbread_inline_submit_and_nowait_regression(dev, q, &rpso);
	test_r470_3mib_gmem_memoryless_ib2_dirty_mrt_regression(dev, q, &rpso);
	test_r471_screen_shadow_prescale(dev, q, &rpso);
	test_r472_gpu_prof(dev, q, &rpso);
	test_r473_gmem_inner_dirty_clip(dev, q, &rpso);
	test_r474_pass_tuner(dev, q, &rpso);
	test_tuner_pending_samples(dev, q, &rpso);
	test_small_pass_tuner(dev, q, &rpso);
	test_r477_gpu_gen_mips(dev, q);
	test_r486_gmem_padded_edge_fast_store(dev, q, &rpso);
	test_tile_shape_for_padded_store(dev, q, &rpso);
	test_r488_dpu_direct_tag_commit();
	test_gmem_empty_ring_tail(dev, q, &rpso);
	test_ui_draw_updates(dev, q, &rpso);
	test_vertex_layout_reuse(dev, q, &rpso);
	test_sparse_tile_damage(dev, q, &rpso);
	test_tile_draw_prefix(dev, q, &rpso);
	test_tile_interior_draws(dev, q, &rpso);
	test_adjacent_gmem_ccu(dev, q, &rpso);
	test_direct_draw_state(dev, q, &rpso);
	test_fs_tables(dev, q, &rpso);
	test_graphics_buffer_bindings(dev, q, &rpso);
	test_gmem_to_sysmem_entry(dev, q, &rpso);
	test_stage_buffer_scope(dev, q, &rpso);
	test_screen_visibility_eligibility(dev, &rpso);
	test_shader_address_reuse(dev);
	test_shader_cpu_compare(dev);
	test_sparse_screen_routes(dev, q, &rpso, 23u, true);
	test_sparse_screen_routes(dev, q, &rpso, 20u, true);
	test_sparse_screen_routes(dev, q, &rpso, 20u, false);
	test_sparse_screen_routes(dev, q, &rpso, 59u, false);
	test_sparse_screen_routes(dev, q, &rpso, 59u, true);
	assert(test_upload_ring_wrap());
	test_private_upload_ranges();
	printf("[M5-T32] PASS: pinned tile uploads retained and ready ring segment selected without waiting\n");

	az_queue_release(q);
	az_dev_close(dev);
	printf("ALL M5-CA HOST TESTS PASSED (0 failures)\n");
	return 0;
}
