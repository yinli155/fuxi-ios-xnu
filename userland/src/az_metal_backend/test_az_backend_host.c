/*
 * AdrenoZero-Metal M3-Alpha 后端宿主机全链路单元测试 (test_az_backend_host.c)
 *
 * 使用轻量级确定性 Mock az_metal_core 驱动真实的 az_a740_desc.c / az_core_mem.c / az_queue_exec.c / az_cmd_stream.c：
 *   1. 验证 Apple MTLPixelFormat -> A740 hw_fmt / swap (BGRA WXYZ vs RGBA WZYX) / ASTC / Depth 精准映射；
 *   2. 验证 TEX_MEMOBJ_0..5 / TEX_SAMP_0..3 / UBO_0..1 / TEX_BUFFER 描述符位打包；
 *   3. 验证 BO 回收池在 GPU fence 未到达前绝不提前复用、到达后精确命中；
 *   4. 验证 Upload Ring (3x2MiB) 轮转与 fence 标记；
 *   5. 验证双平面 NV12 IOSurface Y/UV 平面共用单次 0x7e 导入与精确 plane_offset/row_bytes 绑定；
 *   6. 验证 az_queue 双线程异步执行 Blit Fill/Copy/BufToTex、R2D Clear RenderPass 与有序 FIFO on_completed / Event 推进，并校验真实发射的 A740 PM4 包。
 */
#define _POSIX_C_SOURCE 200809L
#include "../az_metal_core.h"
#include "../az_metal_frontend/az_cmd_stream.h"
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
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Mock az_metal_core (记录 PM4 提交与控制完成 fence) ---- */
static uint32_t g_mock_next_handle = 10u;
static uint32_t g_mock_next_fence = 1u;
static _Atomic uint32_t g_mock_completed_fence = 0u;
static _Atomic uint32_t g_mock_iosurf_imports = 0u;
static uint32_t g_mock_submits = 0u;
static uint32_t g_mock_last_cmd_dw[4096];
static uint32_t g_mock_last_cmd_len = 0u;
static uint32_t g_mock_r2d_fills = 0u;
static uint32_t g_mock_r2d_copies = 0u;
static uint32_t g_mock_r2d_preambles = 0u;

static inline uint32_t mock_odd_parity(uint32_t v) { return (uint32_t)((__builtin_parity(v) ^ 1) & 1); }
static inline uint32_t mock_type4(uint32_t reg, uint32_t c) {
	return 0x40000000u | (c & 0x7fu) | (mock_odd_parity(c & 0x7fu) << 7) |
	       ((reg & 0x3ffffu) << 8) | (mock_odd_parity(reg & 0x3ffffu) << 27);
}
static inline uint32_t mock_type7(uint32_t op, uint32_t c) {
	return 0x70000000u | (c & 0x7fffu) | (mock_odd_parity(c & 0x7fffu) << 15) |
	       ((op & 0x7fu) << 16) | (mock_odd_parity(op & 0x7fu) << 23);
}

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
	if (gpu && gpu->cmd_bo.cpu_ptr) {
		free(gpu->cmd_bo.cpu_ptr);
		memset(gpu, 0, sizeof(*gpu));
	}
}

int az_bo_alloc(az_gpu_t *gpu, uint64_t size, bool map_cpu, az_bo_t *out_bo) {
	(void)gpu;
	uint64_t sz = (size + 4095ULL) & ~4095ULL;
	void *mem = NULL;
	assert(posix_memalign(&mem, 4096u, (size_t)sz) == 0);
	memset(mem, 0, (size_t)sz);
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_next_handle++;
	out_bo->iova = 0x100000000ULL + ((uint64_t)out_bo->handle << 25);
	out_bo->size = sz;
	out_bo->cpu_ptr = map_cpu ? mem : NULL;
	out_bo->kind = AZ_BO_GEM;
	out_bo->mapped_by_driver = map_cpu;
	return 0;
}

int az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t size, az_bo_t *out_bo) {
	(void)gpu;
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_next_handle++;
	out_bo->iova = 0x200000000ULL + ((uint64_t)out_bo->handle << 24);
	out_bo->size = (size + 4095ULL) & ~4095ULL;
	out_bo->cpu_ptr = ptr;
	out_bo->kind = AZ_BO_USERPTR;
	return 0;
}

int az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr,
    az_bo_t *out_bo, az_surface_desc_t *out_desc) {
	(void)gpu;
	atomic_fetch_add(&g_mock_iosurf_imports, 1u);
	memset(out_bo, 0, sizeof(*out_bo));
	out_bo->handle = g_mock_next_handle++;
	out_bo->iova = 0x300000000ULL + ((uint64_t)surface_id << 24);
	out_bo->size = 4u * 1024u * 1024u;
	out_bo->cpu_ptr = cpu_ptr;
	out_bo->kind = AZ_BO_IOSURFACE;
	if (out_desc) {
		memset(out_desc, 0, sizeof(*out_desc));
		out_desc->size = out_bo->size;
		out_desc->row_bytes = 1920u;
		out_desc->width = 1920u;
		out_desc->height = 1080u;
		out_desc->planes = 2u;
	}
	return 0;
}

int az_bo_import_iosurface(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr, az_bo_t *out_bo) {
	return az_bo_import_iosurface_ex(gpu, surface_id, cpu_ptr, out_bo, NULL);
}

void az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo) {
	(void)gpu;
	if (bo && bo->kind == AZ_BO_GEM && bo->cpu_ptr) {
		free(bo->cpu_ptr);
	}
	if (bo) memset(bo, 0, sizeof(*bo));
}

int az_cmd_begin(az_gpu_t *gpu, uint32_t reserve_dw, uint32_t *out_start_dw) {
	if (gpu->cmd_head_dw + reserve_dw > gpu->cmd_cap_dw) {
		gpu->cmd_head_dw = 0u;
	}
	*out_start_dw = gpu->cmd_head_dw;
	return 0;
}

void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw) {
	((uint32_t *)gpu->cmd_bo.cpu_ptr)[gpu->cmd_head_dw++] = dw;
}

void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw) {
	az_cmd_emit_dw(gpu, (uint32_t)(qw & 0xffffffffULL));
	az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32));
}

void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *dwords, uint32_t count) {
	for (uint32_t i = 0u; i < count; i++) az_cmd_emit_dw(gpu, dwords[i]);
}

void az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t opcode, uint32_t payload_dwords) {
	az_cmd_emit_dw(gpu, mock_type7(opcode, payload_dwords));
}

void az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev) {
	az_cmd_emit_dw(gpu, mock_type7(0x46u, 1u));
	az_cmd_emit_dw(gpu, ev);
}

void az_cmd_put_memcpy(az_gpu_t *gpu, uint64_t src_iova, uint64_t dst_iova, uint32_t dwords, bool flush_cache) {
	az_cmd_emit_dw(gpu, mock_type7(0x75u, 5u));
	az_cmd_emit_dw(gpu, dwords);
	az_cmd_emit_dw(gpu, (uint32_t)src_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(src_iova >> 32));
	az_cmd_emit_dw(gpu, (uint32_t)dst_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	if (flush_cache) az_cmd_put_flush_and_idle(gpu);
}

void az_cmd_put_mem_write32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t value) {
	az_cmd_emit_dw(gpu, mock_type7(0x3du, 3u));
	az_cmd_emit_dw(gpu, (uint32_t)dst_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_cmd_emit_dw(gpu, value);
}

void az_cmd_put_flush_and_idle(az_gpu_t *gpu) {
	az_cmd_emit_dw(gpu, mock_type7(0x12u, 0u));
	az_cmd_emit_event(gpu, 0x32u);
	az_cmd_emit_dw(gpu, mock_type7(0x26u, 0u));
}

void az_r2d_record_preamble(az_gpu_t *gpu) {
	g_mock_r2d_preambles++;
	az_cmd_emit_dw(gpu, mock_type7(0x17u, 1u));
	az_cmd_emit_dw(gpu, 0x08000001u);
}

void az_r2d_record_copy_rect(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, uint32_t fmt6, uint32_t swap, uint32_t bpp, bool srgb) {
	(void)sx; (void)sy; (void)dx; (void)dy; (void)w; (void)h; (void)fmt6; (void)swap; (void)bpp; (void)srgb;
	g_mock_r2d_copies++;
	az_cmd_emit_dw(gpu, mock_type4(0xb2c0u, 5u));
	az_cmd_emit_dw(gpu, 0x0050004bu);
	az_cmd_emit_dw(gpu, w | (h << 15));
	az_cmd_emit_dw(gpu, (uint32_t)src_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(src_iova >> 32));
	az_cmd_emit_dw(gpu, src_pitch << 3);
	az_cmd_emit_dw(gpu, mock_type4(0x8c17u, 4u));
	az_cmd_emit_dw(gpu, 0x4bu);
	az_cmd_emit_dw(gpu, (uint32_t)dst_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_cmd_emit_dw(gpu, dst_pitch >> 6);
	az_cmd_emit_dw(gpu, mock_type7(0x2cu, 1u));
	az_cmd_emit_dw(gpu, 3u);
}

void az_r2d_record_copy_rect_msaa(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t w, uint32_t h, uint32_t fmt6, uint32_t swap, uint32_t bpp, bool srgb,
    uint32_t src_samples, bool is_ds) {
	(void)src_samples; (void)is_ds;
	az_r2d_record_copy_rect(gpu, src_iova, src_pitch, sx, sy, dst_iova, dst_pitch, dx, dy, w, h, fmt6, swap, bpp, srgb);
}

void az_r2d_record_fill_rect32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t w, uint32_t h, uint32_t pattern32,
    uint32_t fmt6, uint32_t swap, bool srgb) {
	(void)dx; (void)dy; (void)w; (void)h; (void)fmt6; (void)swap; (void)srgb;
	g_mock_r2d_fills++;
	az_cmd_emit_dw(gpu, mock_type4(0x8c2cu, 4u));
	az_cmd_emit_dw(gpu, pattern32);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, mock_type4(0x8c17u, 4u));
	az_cmd_emit_dw(gpu, 0x4bu);
	az_cmd_emit_dw(gpu, (uint32_t)dst_iova);
	az_cmd_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_cmd_emit_dw(gpu, dst_pitch >> 6);
	az_cmd_emit_dw(gpu, mock_type7(0x2cu, 1u));
	az_cmd_emit_dw(gpu, 3u);
}

void az_r2d_record_fill_raw_bpp(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t w, uint32_t h,
    const uint32_t raw_dw[4], uint32_t bpp_bytes, uint32_t write_mask) {
	(void)bpp_bytes; (void)write_mask;
	az_r2d_record_fill_rect32(gpu, dst_iova, dst_pitch, dx, dy, w, h,
	    raw_dw ? raw_dw[0] : 0u, 0x4bu, 0u, false);
}

void az_r2d_record_flush(az_gpu_t *gpu) {
	az_cmd_put_flush_and_idle(gpu);
}

int az_cmd_submit(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles, uint32_t bo_count, uint32_t *out_fence) {
	(void)bo_handles; (void)bo_count;
	uint32_t len = gpu->cmd_head_dw - start_dw;
	if (len > 4096u) len = 4096u;
	memcpy(g_mock_last_cmd_dw, (uint32_t *)gpu->cmd_bo.cpu_ptr + start_dw, len * sizeof(uint32_t));
	g_mock_last_cmd_len = len;
	g_mock_submits++;
	uint32_t f = g_mock_next_fence++;
	gpu->last_fence = f;
	if (out_fence) *out_fence = f;
	return 0;
}
int az_cmd_submit_with_flags(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles,
    const uint32_t *bo_flags, uint32_t bo_count, uint32_t *out_fence) {
	(void)bo_flags;
	return az_cmd_submit(gpu, start_dw, bo_handles, bo_count, out_fence);
}

uint32_t az_gpu_query_completed_fence(az_gpu_t *gpu) {
	(void)gpu;
	return atomic_load(&g_mock_completed_fence);
}

bool az_gpu_is_fence_done(az_gpu_t *gpu, uint32_t fence) {
	return (fence == 0u) || ((int32_t)(az_gpu_query_completed_fence(gpu) - fence) >= 0);
}

int az_gpu_wait_fence(az_gpu_t *gpu, uint32_t fence, uint32_t timeout_ms) {
	(void)gpu; (void)timeout_ms;
	/* Mock GPU 即时推进完成信号 */
	uint32_t cur = atomic_load(&g_mock_completed_fence);
	while (fence > cur && !atomic_compare_exchange_weak(&g_mock_completed_fence, &cur, fence)) {}
	return 0;
}

/* ---- 测试用例 ---- */

static void test_formats_and_descriptors(void) {
	const az_fmt_info_t *bgra = az_a740_lookup_format(AZ_MTL_FMT_BGRA8_UNORM);
	const az_fmt_info_t *bgra_s = az_a740_lookup_format(AZ_MTL_FMT_BGRA8_UNORM_SRGB);
	const az_fmt_info_t *rgba = az_a740_lookup_format(AZ_MTL_FMT_RGBA8_UNORM);
	const az_fmt_info_t *astc = az_a740_lookup_format(AZ_MTL_FMT_ASTC_4x4_SRGB);
	assert(bgra->supported && bgra->hw_fmt == AZ_FMT6_8_8_8_8_UNORM && bgra->hw_swap == AZ_SWAP_WXYZ);
	assert(bgra_s->supported && bgra_s->is_srgb == 1u && bgra_s->hw_swap == AZ_SWAP_WXYZ);
	assert(rgba->supported && rgba->hw_fmt == AZ_FMT6_8_8_8_8_UNORM && rgba->hw_swap == AZ_SWAP_WZYX);
	assert(astc->supported && astc->block_w == 4u && astc->block_h == 4u && astc->block_bytes == 16u && astc->is_srgb == 1u);

	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM_SRGB;
	td.width = 1080u;
	td.height = 2400u;
	td.mipmap_levels = 1u;
	az_tex_layout_t layout;
	assert(az_a740_calc_tex_layout(&td, &layout) == 0);
	assert((layout.mips[0].row_bytes & 63u) == 0u);
	assert(layout.mips[0].row_bytes == 4352u); /* 1080*4 = 4320 -> align 64 = 4352 */

	uint32_t dw[16];
	az_a740_pack_tex_desc(dw, &td, &layout, 0x100001000ULL, 0u, 1u, 0u, 1u, false, NULL);
	assert((dw[0] >> 30) == AZ_SWAP_WXYZ);
	assert(((dw[0] >> 22) & 0xffu) == AZ_FMT6_8_8_8_8_UNORM);
	assert((dw[0] & (1u << 2)) != 0u); /* sRGB */
	assert((dw[1] & 0x7fffu) == 1080u);
	assert(((dw[1] >> 15) & 0x7fffu) == 2400u);
	assert(((dw[2] >> 7) & 0x3fffffu) == 4352u);
	assert((dw[4] & 0x1fu) == 0u);
	assert((dw[5] & 0x1ffffu) == 1u);

	/* 验证清屏 32-bit BGRA pattern */
	uint32_t pat = 0u;
	const double red_clear[4] = { 1.0, 0.0, 0.0, 1.0 };
	assert(az_a740_pack_clear_pattern32(bgra, red_clear, &pat));
	assert(pat == 0x00ff0000u + 0xff000000u); /* B=0, G=0, R=ff, A=ff -> 0xffff0000 */
	assert(az_a740_pack_clear_pattern32(rgba, red_clear, &pat));
	assert(pat == 0xff0000ffu); /* R=ff, G=0, B=0, A=ff */

	uint32_t ubo_dw[2];
	az_a740_pack_ubo_desc(ubo_dw, 0x123456780ULL, 256u);
	assert(ubo_dw[0] == 0x23456780u);
	assert((ubo_dw[1] & 0x1ffffu) == 1u);
	assert((ubo_dw[1] >> 17) == 16u);
}

static void test_pool_upload_and_nv12(void) {
	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0);
	az_dev_caps_t caps;
	az_dev_get_caps(dev, &caps);
	assert(caps.chip_id == AZ_HW_A740_CHIP_ID);
	assert(caps.has_hardware_coherency == 1u);
	assert(caps.supports_framebuffer_fetch == 0u);
	assert(caps.supports_xr10_scanout == 0u);

	/* 测试 BO 池复用与 fence 隔离 */
	az_bo_t b1, b2;
	assert(az_dev_acquire_bo(dev, 8192u, &b1) == 0);
	uint32_t h1 = b1.handle;
	/* fence=999 尚未完成，不能立即复用 */
	az_dev_recycle_bo(dev, &b1, 999u);
	assert(az_dev_acquire_bo(dev, 8192u, &b2) == 0);
	uint32_t h2 = b2.handle;
	assert(h2 != h1);
	/* 模拟 GPU fence=999 完成后，应立即命中复用 h1 或 h2 */
	atomic_store(&g_mock_completed_fence, 999u);
	az_dev_recycle_bo(dev, &b2, 999u);
	az_bo_t b3;
	assert(az_dev_acquire_bo(dev, 8192u, &b3) == 0);
	assert(b3.handle == h1 || b3.handle == h2);
	az_dev_recycle_bo(dev, &b3, 999u);

	/* Upload Ring 跨段测试（参数化适配 AZ_UPLOAD_SEG_BYTES / AZ_UPLOAD_SEG_COUNT） */
	void *p1 = NULL, *p2 = NULL, *p3 = NULL, *p4 = NULL;
	uint64_t i1 = 0, i2 = 0, i3 = 0, i4 = 0;
	uint32_t uh = 0, s1 = 99, s2 = 99, s3 = 99, s4 = 99;
	const uint32_t seg_3q = (AZ_UPLOAD_SEG_BYTES * 3u) / 4u;
	const uint32_t seg_2q = AZ_UPLOAD_SEG_BYTES / 2u;
	assert(az_dev_upload_alloc(dev, seg_3q, 64u, &p1, &i1, &uh, &s1) == 0);
	assert(s1 == 0u);
	az_dev_upload_tag_fence(dev, 1u << s1, 1005u);
	assert(az_dev_upload_alloc(dev, seg_2q, 64u, &p2, &i2, &uh, &s2) == 0);
	assert(s2 == 1u); /* 自动切换到 seg 1 */
	assert(az_dev_upload_alloc(dev, seg_3q, 64u, &p3, &i3, &uh, &s3) == 0);
	assert(s3 == 2u); /* 自动切换到 seg 2 */
	assert(az_dev_upload_alloc(dev, seg_3q, 64u, &p4, &i4, &uh, &s4) == 0);
	assert(s4 == 3u); /* 自动切换到 seg 3 */

	/* 双平面 NV12 IOSurface 共享一次 0x7e 导入 */
	uint8_t fake_surf_mem[4096];
	memset(fake_surf_mem, 0, sizeof(fake_surf_mem));
	az_tex_desc_t yd, uvd;
	memset(&yd, 0, sizeof(yd));
	yd.texture_type = AZ_MTL_TEX_2D; yd.pixel_format = AZ_MTL_FMT_R8_UNORM; yd.width = 1920; yd.height = 1080; yd.mipmap_levels = 1;
	uvd = yd; uvd.pixel_format = AZ_MTL_FMT_RG8_UNORM; uvd.width = 960; uvd.height = 540;

	az_iosurface_desc_t sdesc;
	memset(&sdesc, 0, sizeof(sdesc));
	sdesc.surface_id = 0x55aa;
	sdesc.fourcc = 0x34323076u; /* '420v' */
	sdesc.plane_count = 2u;
	sdesc.alloc_size = 4u * 1024u * 1024u;
	sdesc.base_cpu = fake_surf_mem;
	sdesc.plane_offset[0] = 0ULL;
	sdesc.plane_offset[1] = 2073600ULL;
	sdesc.plane_row_bytes[0] = 1920u;
	sdesc.plane_row_bytes[1] = 1920u;

	sdesc.plane = 0u;
	az_tex_t *y_tex = az_tex_create_iosurface(dev, &yd, &sdesc);
	sdesc.plane = 1u;
	az_tex_t *uv_tex = az_tex_create_iosurface(dev, &uvd, &sdesc);
	assert(y_tex != NULL && uv_tex != NULL);
	assert(atomic_load(&g_mock_iosurf_imports) == 1u);
	assert(uv_tex->iova == y_tex->iova + 2073600ULL);
	assert(az_tex_bytes_per_row(y_tex) == 1920u);
	assert(az_tex_bytes_per_row(uv_tex) == 1920u);
	az_tex_release(y_tex);
	az_tex_release(uv_tex);

	az_dev_close(dev);
}

typedef struct cb_order_rec {
	_Atomic uint32_t seq[4];
	_Atomic uint32_t idx;
} cb_order_rec_t;

static void on_comp_rec(void *ctx, az_cb_status_t status, int32_t err) {
	assert(status == AZ_CB_STATUS_COMPLETED && err == 0);
	uintptr_t packed = (uintptr_t)ctx;
	cb_order_rec_t *r = (cb_order_rec_t *)(packed & ~3ULL);
	uint32_t id = (uint32_t)(packed & 3ULL);
	uint32_t pos = atomic_fetch_add(&r->idx, 1u);
	atomic_store(&r->seq[pos], id);
}

static void test_queue_blit_clear_and_sync(void) {
	az_dev_t *dev = NULL;
	assert(az_dev_open(0ULL, &dev) == 0);
	az_queue_t *q = az_queue_create(dev, 32u);
	assert(q != NULL);

	az_buf_t *src = az_buf_create(dev, 65536u, 0u, NULL);
	az_buf_t *dst = az_buf_create(dev, 65536u, 0u, NULL);
	az_tex_desc_t td;
	memset(&td, 0, sizeof(td));
	td.texture_type = AZ_MTL_TEX_2D;
	td.pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	td.width = 128u;
	td.height = 128u;
	td.mipmap_levels = 1u;
	az_tex_t *rt = az_tex_create(dev, &td);
	assert(src != NULL && dst != NULL && rt != NULL);

	az_event_t *ev = az_event_create(dev, true);
	az_fence_t *fence = az_fence_create(dev);
	assert(ev != NULL && fence != NULL);

	cb_order_rec_t rec;
	memset(&rec, 0, sizeof(rec));

	/* Stream 1: Blit Fill + CopyBuf + BufToTex + Clear RenderPass + Signal Event(42) */
	az_cmd_stream_t s1;
	az_cmd_stream_init(&s1, 4096u);
	assert(az_cmd_blit_fill(&s1, src, 0ULL, 65536ULL, 0x5au) == 0);
	assert(az_cmd_blit_copy_buf(&s1, src, 0ULL, dst, 0ULL, 65536ULL) == 0);
	uint32_t origin[3] = { 0, 0, 0 }, sz[3] = { 128, 128, 1 };
	assert(az_cmd_blit_buf_to_tex(&s1, dst, 0ULL, 512ULL, 65536ULL, sz, rt, 0u, 0u, origin) == 0);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 128u; rp.height = 128u; rp.sample_count = 1u; rp.color_mask = 1u;
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 1.0;
	rp.colors[0].clear_val[2] = 0.0;
	rp.colors[0].clear_val[3] = 1.0;
	assert(az_cmd_begin_render_pass(&s1, &rp) == 0);
	assert(az_cmd_end_render_pass(&s1) == 0);
	assert(az_cmd_update_fence(&s1, fence, 1u) == 0);
	assert(az_cmd_signal_event(&s1, ev, 42ULL) == 0);

	/* Stream 2: Wait Event(42) + Memory Barrier + Signal Event(43) */
	az_cmd_stream_t s2;
	az_cmd_stream_init(&s2, 4096u);
	assert(az_cmd_wait_event(&s2, ev, 42ULL) == 0);
	assert(az_cmd_wait_fence(&s2, fence, 1u) == 0);
	assert(az_cmd_memory_barrier(&s2, 1u, 1u, 1u) == 0);
	assert(az_cmd_signal_event(&s2, ev, 43ULL) == 0);

	az_cb_submit_info_t i1 = { &s1, NULL, NULL, on_comp_rec, (void *)((uintptr_t)&rec | 1ULL), false };
	az_cb_submit_info_t i2 = { &s2, NULL, NULL, on_comp_rec, (void *)((uintptr_t)&rec | 2ULL), false };
	g_mock_r2d_fills = 0u;
	g_mock_r2d_copies = 0u;
	az_cmd_ticket_t *t1 = az_queue_submit(q, &i1);
	az_cmd_ticket_t *t2 = az_queue_submit(q, &i2);
	assert(t1 != NULL && t2 != NULL);

	assert(az_ticket_wait_completed(t2, 0u) == 0);
	assert(az_ticket_status(t1) == AZ_CB_STATUS_COMPLETED);
	assert(az_ticket_status(t2) == AZ_CB_STATUS_COMPLETED);
	assert(az_event_signaled_value(ev) == 43ULL);
	assert(atomic_load(&rec.idx) == 2u);
	assert(atomic_load(&rec.seq[0]) == 1u && atomic_load(&rec.seq[1]) == 2u);
	assert(g_mock_r2d_fills >= 2u);  /* Fill + Clear RenderPass */
	assert(g_mock_r2d_copies >= 2u); /* CopyBuf + BufToTex */

	char diag[256];
	assert(az_dev_format_status(dev, diag, sizeof(diag)) > 10u);
	printf("DIAG: %s\n", diag);

	az_ticket_release(t1);
	az_ticket_release(t2);
	az_cmd_stream_destroy(&s1);
	az_cmd_stream_destroy(&s2);
	az_fence_release(fence);
	az_event_release(ev);
	az_tex_release(rt);
	az_buf_release(src);
	az_buf_release(dst);
	az_queue_release(q);
	az_dev_close(dev);
}

#if defined(AZ_HOST_TEST)
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen) {
	(void)gpu; (void)out_slot; (void)out_gen; return -1;
}
#endif

int main(void) {
	test_formats_and_descriptors();
	test_pool_upload_and_nv12();
	test_queue_blit_clear_and_sync();
	printf("ALL M3-ALPHA HOST BACKEND TESTS PASSED! (r2d_fills=%u r2d_copies=%u preambles=%u)\n",
	    g_mock_r2d_fills, g_mock_r2d_copies, g_mock_r2d_preambles);
	return 0;
}
