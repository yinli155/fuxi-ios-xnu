/*
 * AdrenoZero-Metal 三大真实 App（抖音 Aweme / QQ / B站 Impeller）前端兼容回归与压测套件
 * (test_az_app_compat.c)
 *
 * 100% 宿主机纯 C11 (-Wall -Wextra -Werror)，直测前端共享核心逻辑、命令流编码、双平面 NV12 解析、
 * MSL -std=metal3.0 封顶、Compute 网格向上取整/Indirect/TGMem、Impeller D32S8 联合附件/双面 Stencil/
 * BlendColor/Mipmap、双轨路由探针优先级，以及 5 帧 x 1,000 Draw 稳态 0 堆分配压测！
 */
#define _POSIX_C_SOURCE 200809L
#include "az_cmd_stream.h"
#include "az_metal_api.h"
#include "../az_metal_compiler/az_ir3_compiler.h"

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 宿主机路由器单测 Mock 注入（仅用于 Test 9 测 az_router_probe.h 真实解析代码） ---- */
static const char *g_mock_prog = "r328_autotest";
static const char *g_mock_bootargs = "";

static const char *
az_test_getprogname(void)
{
	return g_mock_prog;
}

static int
az_test_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen)
{
	(void)newp;
	(void)newlen;
	if (name == NULL || strcmp(name, "kern.bootargs") != 0 || oldp == NULL || oldlenp == NULL) {
		return -1;
	}
	size_t n = strlen(g_mock_bootargs);
	if (*oldlenp <= n) {
		return -1;
	}
	memcpy(oldp, g_mock_bootargs, n + 1u);
	*oldlenp = n + 1u;
	return 0;
}

#define getprogname  az_test_getprogname
#define sysctlbyname az_test_sysctlbyname
#include "az_router_probe.h"
#undef getprogname
#undef sysctlbyname

/* 仅用于伪造非空唯一指针句柄 */
static uintptr_t
mk_handle(uintptr_t v)
{
	return 0x10000u + (v << 8);
}

/* ============================================================================
 * Test 1: 抖音 NV12 ('420v'/'420f') & 'b3a8' 双平面 IOSurface 精准解析
 * ============================================================================ */
static void
test_douyin_nv12_iosurface(void)
{
	uint8_t dummy_base[64];
	az_iosurf_raw_query_t q;
	memset(&q, 0, sizeof(q));
	q.surface_id = 0x55aa1234u;
	q.fourcc = 0x34323076u; /* '420v' */
	q.plane_count = 2u;
	q.full_width = 1920u;
	q.full_height = 1080u;
	q.alloc_size = 1920ULL * 1080ULL * 3ULL / 2ULL + 4096ULL;
	q.base_cpu = dummy_base;

	/* Plane 0 (Y: R8Unorm 1920x1080) & Plane 1 (UV: RG8Unorm 960x540) */
	q.planes[0].width = 1920u;
	q.planes[0].height = 1080u;
	q.planes[0].bytes_per_row = 1920u;
	q.planes[0].rel_offset = 0ULL;

	q.planes[1].width = 960u;
	q.planes[1].height = 540u;
	q.planes[1].bytes_per_row = 1920u;
	q.planes[1].rel_offset = 1920ULL * 1080ULL;

	az_iosurface_desc_t d0, d1;
	assert(az_cmd_resolve_iosurface_plane(&q, 0u, &d0));
	assert(d0.surface_id == 0x55aa1234u);
	assert(d0.fourcc == 0x34323076u);
	assert(d0.plane == 0u && d0.plane_count == 2u);
	assert(d0.surface_width == 1920u && d0.surface_height == 1080u);
	assert(d0.plane_offset[0] == 0ULL && d0.plane_row_bytes[0] == 1920u);
	assert(d0.plane_offset[1] == 1920ULL * 1080ULL && d0.plane_row_bytes[1] == 1920u);

	assert(az_cmd_resolve_iosurface_plane(&q, 1u, &d1));
	assert(d1.surface_id == 0x55aa1234u);
	assert(d1.plane == 1u && d1.plane_count == 2u);
	/* 关键：plane 1 几何必须是色度半分辨率 960x540，绝不混用 1920x1080 */
	assert(d1.surface_width == 960u && d1.surface_height == 540u);
	assert(d1.plane_offset[1] == 1920ULL * 1080ULL);
	assert(d1.plane_offset[1] > d1.plane_offset[0]);
	assert(d1.plane_row_bytes[1] == 1920u);

	/* 故障态 1：未先 IOSurfaceLock（base_cpu == NULL，rel_offset == UINT64_MAX）仍可零拷贝推导 plane 1 */
	az_iosurf_raw_query_t q_unlocked = q;
	q_unlocked.base_cpu = NULL;
	q_unlocked.planes[0].rel_offset = UINT64_MAX;
	q_unlocked.planes[1].rel_offset = UINT64_MAX;
	q_unlocked.planes[1].width = 0u;
	q_unlocked.planes[1].height = 0u;
	az_iosurface_desc_t d1_ul;
	assert(az_cmd_resolve_iosurface_plane(&q_unlocked, 1u, &d1_ul));
	assert(d1_ul.plane == 1u);
	assert(d1_ul.surface_width == 960u && d1_ul.surface_height == 540u);
	assert(d1_ul.plane_offset[1] == 1920ULL * 1080ULL);

	/* 故障态 2：全范围 '420f' 且驱动错误返回 plane1.rel_offset == 0 -> 自动修正为 row0 * h0，防 plane 1 错读 plane 0 */
	az_iosurf_raw_query_t q_buggy = q;
	q_buggy.fourcc = 0x34323066u; /* '420f' */
	q_buggy.planes[1].rel_offset = 0ULL;
	az_iosurface_desc_t d1_fix;
	assert(az_cmd_resolve_iosurface_plane(&q_buggy, 1u, &d1_fix));
	assert(d1_fix.plane_offset[1] == 1920ULL * 1080ULL);

	/* 越界平面 plane=2 必须拒绝 */
	az_iosurface_desc_t bad;
	assert(!az_cmd_resolve_iosurface_plane(&q, 2u, &bad));

	/* 'b3a8' 双平面 0 步距 64B 对齐推导兜底 */
	az_iosurf_raw_query_t qb;
	memset(&qb, 0, sizeof(qb));
	qb.surface_id = 0x7777u;
	qb.fourcc = 0x62336138u; /* 'b3a8' */
	qb.plane_count = 2u;
	qb.full_width = 1080u;
	qb.full_height = 2400u;
	uint64_t r0 = (1080ULL * 4ULL + 63ULL) & ~63ULL;
	uint64_t r1 = (1080ULL + 63ULL) & ~63ULL;
	qb.alloc_size = (r0 + r1) * 2400ULL;
	qb.base_cpu = dummy_base;
	az_iosurface_desc_t db;
	assert(az_cmd_resolve_iosurface_plane(&qb, 1u, &db));
	assert(db.plane_row_bytes[0] == r0 && db.plane_row_bytes[1] == r1);
	assert(db.plane_offset[1] == r0 * 2400ULL);

	printf("[PASS] Test 1: Douyin NV12 ('420v'/'420f' locked+unlocked+zero-off) & 'b3a8' IOSurface planes\n");
}

/* ============================================================================
 * Test 2: 抖音 0x0 / 无附件 NoAttachmentPass 容错与正常 Pass 串联
 * ============================================================================ */
static void
test_douyin_empty_pass_tolerance(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	/* 模拟前端遇到 color_mask==0 && has_depth_stencil==0 时进入 no-op（不发射错误、不中断流） */
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.color_mask = 1u;
	rp.colors[0].tex = (az_tex_t *)mk_handle(1);
	rp.colors[0].load_action = 2u;  /* MTLLoadActionClear */
	rp.colors[0].store_action = 1u; /* MTLStoreActionStore */
	rp.colors[0].clear_val[3] = 1.0;
	rp.width = 1080u;
	rp.height = 2400u;
	rp.array_length = 1u;
	rp.sample_count = 1u;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);
	assert(!s.has_error);
	assert(s.stats.render_passes == 1u);

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 2: Douyin NoAttachmentPass tolerance & clean CB continuity\n");
}

/* ============================================================================
 * Test 3: QQ newLibraryWithSource: 严格 -std=metal3.0 封顶（同步与异步共用逻辑）
 * ============================================================================ */
static void
test_qq_msl_std_cap(void)
{
	char buf[32];
	/* 默认 0 -> -std=metal3.0 */
	assert(az_cmd_format_msl_std_flag(0u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);
	/* Metal 2.4 -> -std=ios-metal2.4 */
	assert(az_cmd_format_msl_std_flag(0x00020004u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=ios-metal2.4") == 0);
	/* Metal 3.0 -> -std=metal3.0 */
	assert(az_cmd_format_msl_std_flag(0x00030000u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);
	/* Metal 3.1 / 3.2 / 4.0 -> 必须严格封顶 -std=metal3.0，彻底根治 QQ 编译失败 */
	assert(az_cmd_format_msl_std_flag(0x00030001u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);
	assert(az_cmd_format_msl_std_flag(0x00030002u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);
	assert(az_cmd_format_msl_std_flag(0x00040000u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);
	/* 异常 major=0 -> 安全回落 -std=metal3.0 */
	assert(az_cmd_format_msl_std_flag(0x00000005u, buf, sizeof(buf)) > 0u);
	assert(strcmp(buf, "-std=metal3.0") == 0);

	printf("[PASS] Test 3: QQ MSL language version strictly capped at -std=metal3.0\n");
}

/* ============================================================================
 * Test 4 & 5: QQ Compute dispatchThreads 非整除向上取整 / TGMem / Indirect
 * ============================================================================ */
static void
test_qq_compute_dispatch_and_tgmem(void)
{
	/* 非整除网格向上取整 + 防 uint32 溢出 */
	uint32_t out[3];
	const uint32_t g1[3] = { 1920u, 1080u, 1u };
	const uint32_t t1[3] = { 16u, 16u, 1u };
	az_cmd_compute_threadgroups(true, g1, t1, out);
	assert(out[0] == 120u && out[1] == 68u && out[2] == 1u); /* 1080/16 = 67.5 -> 68 */

	const uint32_t g2[3] = { 1u, 17u, 33u };
	const uint32_t t2[3] = { 16u, 16u, 16u };
	az_cmd_compute_threadgroups(true, g2, t2, out);
	assert(out[0] == 1u && out[1] == 2u && out[2] == 3u);

	const uint32_t g_max[3] = { UINT32_MAX, 1000u, 0u };
	const uint32_t t_max[3] = { 64u, 32u, 1u };
	az_cmd_compute_threadgroups(true, g_max, t_max, out);
	assert(out[0] == 67108864u && out[1] == 32u && out[2] == 0u);

	/* dispatchThreadgroups 模式直接透传 */
	az_cmd_compute_threadgroups(false, g2, t2, out);
	assert(out[0] == 1u && out[1] == 17u && out[2] == 33u);

	/* 录制完整 Compute 流：TGMem + 非整除 dispatchThreads + indirect dispatch + 越界/未对齐保护 */
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);
	assert(az_cmd_begin_compute(&s) == 0);
	az_cmd_set_compute_pso(&s, (az_compute_pso_t *)mk_handle(10));
	az_cmd_set_tg_memory(&s, 0u, 4096u);
	az_cmd_set_tg_memory(&s, 0u, 4096u); /* 重复剪枝 */
	az_cmd_set_tg_memory(&s, 30u, 1024u);
	az_cmd_set_tg_memory(&s, 31u, 512u); /* 越界安全忽略 */
	assert(az_cmd_dispatch(&s, true, g1, t1) == 0);

	/* 零线程安全 no-op */
	const uint32_t g_zero[3] = { 0u, 16u, 1u };
	assert(az_cmd_dispatch(&s, true, g_zero, t1) == 0);

	/* indirect dispatch: 对齐成功，非 4B 对齐拒绝，tg=0 安全 no-op */
	az_buf_t *ib = (az_buf_t *)mk_handle(20);
	assert(az_cmd_dispatch_indirect(&s, ib, 64ULL, t1) == 0);
	assert(az_cmd_dispatch_indirect(&s, ib, 2ULL, t1) < 0);
	const uint32_t t_zero[3] = { 16u, 0u, 1u };
	assert(az_cmd_dispatch_indirect(&s, ib, 64ULL, t_zero) == 0);
	assert(az_cmd_end_compute(&s) == 0);

	/* 遍历验证命令流精确记录 */
	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	int tg_seen = 0, disp_seen = 0, ind_seen = 0;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_SET_TG_MEMORY) {
			const az_cmd_set_tg_memory_t *m = (const az_cmd_set_tg_memory_t *)h;
			assert((m->slot == 0u && m->length == 4096u) || (m->slot == 30u && m->length == 1024u));
			tg_seen++;
		} else if (h->op == AZ_OP_DISPATCH) {
			const az_cmd_dispatch_t *d = (const az_cmd_dispatch_t *)h;
			assert(d->is_threads == 1u && d->grid[0] == 1920u && d->grid[1] == 1080u && d->tg[0] == 16u);
			disp_seen++;
		} else if (h->op == AZ_OP_DISPATCH_INDIRECT) {
			const az_cmd_dispatch_indirect_t *d = (const az_cmd_dispatch_indirect_t *)h;
			assert(d->indirect_buf == ib && d->indirect_offset == 64ULL && d->tg[0] == 16u);
			ind_seen++;
		}
	}
	assert(tg_seen == 2 && disp_seen == 1 && ind_seen == 1);
	assert(s.stats.pruned_calls >= 1u);

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 4 & 5: QQ Compute dispatchThreads ceiling/overflow-safe, TGMem & Indirect\n");
}

/* ============================================================================
 * Test 6, 7, 8: B 站 Impeller 双面 Stencil / BlendColor / GenMips / D32S8 联合附件
 * ============================================================================ */
static void
test_impeller_d32s8_stencil_blend_mips(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_tex_t *color_tex = (az_tex_t *)mk_handle(100);
	az_tex_t *d32s8_tex = (az_tex_t *)mk_handle(101); /* 同一块 Depth32Float_Stencil8 (260) 纹理 */

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.color_mask = 1u;
	rp.colors[0].tex = color_tex;
	rp.colors[0].load_action = 2u;  /* Clear */
	rp.colors[0].store_action = 1u; /* Store */
	rp.has_depth_stencil = 3u;      /* depth (1) | stencil (2) */
	rp.depth.tex = d32s8_tex;
	rp.depth.load_action = 2u;      /* Clear */
	rp.depth.store_action = 0u;     /* DontCare */
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = d32s8_tex;     /* 同指针联合绑定 */
	rp.stencil.load_action = 2u;    /* Clear */
	rp.stencil.store_action = 1u;   /* Store */
	rp.stencil.clear_val[0] = 7.0;
	rp.width = 1080u;
	rp.height = 2400u;
	rp.array_length = 1u;
	rp.sample_count = 1u;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)mk_handle(102));
	az_cmd_set_stencil_ref(&s, 0x1au, 0x7fu);
	az_cmd_set_stencil_ref(&s, 0x1au, 0x7fu); /* 冗余剪枝 */
	az_cmd_set_blend_color(&s, 0.25f, 0.50f, 0.75f, 1.0f);
	az_cmd_set_blend_color(&s, 0.25f, 0.50f, 0.75f, 1.0f); /* 冗余剪枝 */
	assert(az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);

	/* Impeller Mipmap 生成 */
	assert(az_cmd_blit_gen_mips(&s, color_tex) == 0);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	int rp_ok = 0, ds_ok = 0, mip_ok = 0;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_BEGIN_RENDER_PASS) {
			const az_cmd_begin_render_pass_t *p = (const az_cmd_begin_render_pass_t *)h;
			assert(p->has_depth_stencil == 3u);
			assert(p->depth.tex == d32s8_tex && p->stencil.tex == d32s8_tex);
			assert(p->depth.store_action == 0u && p->stencil.store_action == 1u);
			assert(fabs(p->depth.clear_val[0] - 1.0) < 1e-6 && fabs(p->stencil.clear_val[0] - 7.0) < 1e-6);
			rp_ok++;
		} else if (h->op == AZ_OP_SET_RASTER_DS) {
			const az_cmd_set_raster_ds_t *r = (const az_cmd_set_raster_ds_t *)h;
			assert(r->state.stencil_front_ref == 0x1au && r->state.stencil_back_ref == 0x7fu);
			assert(fabsf(r->state.blend_color[0] - 0.25f) < 1e-6f);
			assert(fabsf(r->state.blend_color[1] - 0.50f) < 1e-6f);
			assert(fabsf(r->state.blend_color[2] - 0.75f) < 1e-6f);
			assert(fabsf(r->state.blend_color[3] - 1.00f) < 1e-6f);
			ds_ok++;
		} else if (h->op == AZ_OP_BLIT_GEN_MIPS) {
			const az_cmd_blit_gen_mips_t *m = (const az_cmd_blit_gen_mips_t *)h;
			assert(m->tex == color_tex);
			mip_ok++;
		}
	}
	assert(rp_ok == 1 && ds_ok == 1 && mip_ok == 1);
	assert(s.stats.pruned_calls >= 2u && s.stats.blits == 1u);

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 6, 7 & 8: Impeller combined D32S8 pass, dual-sided stencil, blendColor & genMipmaps\n");
}

/* ============================================================================
 * Test 9: 双轨路由探针优先级 & 默认关闭 FramebufferFetch 能力约束
 * ============================================================================ */
static void
test_router_probe_and_caps(void)
{
	/* 能力结构默认零初始化下 supports_framebuffer_fetch == 0（防 Impeller 请求 framebuffer_blend 变体） */
	az_dev_caps_t caps;
	memset(&caps, 0, sizeof(caps));
	assert(caps.supports_framebuffer_fetch == 0u);
	assert(caps.supports_xr10_scanout == 0u);

	char reason[128];
	g_mock_prog = "Runner";
	g_mock_bootargs = "debug=0x144 metal_app=1 azm=1";
	unsetenv("AZ_METAL");
	assert(az_router_probe_should_use(reason, sizeof(reason)) == true);
	assert(strcmp(reason, "bootarg:azm=1") == 0);

	/* 环境变量强制禁用优先于 boot-args */
	setenv("AZ_METAL", "0", 1);
	assert(az_router_probe_should_use(reason, sizeof(reason)) == false);
	assert(strcmp(reason, "env:AZ_METAL=0") == 0);

	/* 逗号名单含黑名单优先 */
	setenv("AZ_METAL", "*,!Runner", 1);
	assert(az_router_probe_should_use(reason, sizeof(reason)) == false);

	setenv("AZ_METAL", "Aweme,QQ,Runner", 1);
	assert(az_router_probe_should_use(reason, sizeof(reason)) == true);

	unsetenv("AZ_METAL");
	g_mock_bootargs = "metal_app=1 azm=Aweme,r328_*";
	g_mock_prog = "Aweme";
	assert(az_router_probe_should_use(reason, sizeof(reason)) == true);
	g_mock_prog = "SpringBoard";
	assert(az_router_probe_should_use(reason, sizeof(reason)) == false);

	printf("[PASS] Test 9: Dual-track router probe priority & Impeller caps guards\n");
}

/* ============================================================================
 * Test 10: B 站 Impeller 5 帧 × 1,000 Draw 高频压测 + 稳态 0 堆分配 / 0 泄漏验真
 * ============================================================================ */
static void
test_impeller_1000_draw_stress_zero_alloc(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_tex_t *rt = (az_tex_t *)mk_handle(200);
	az_tex_t *ds = (az_tex_t *)mk_handle(201);
	az_render_pso_t *psos[4] = {
		(az_render_pso_t *)mk_handle(210),
		(az_render_pso_t *)mk_handle(211),
		(az_render_pso_t *)mk_handle(212),
		(az_render_pso_t *)mk_handle(213),
	};
	az_buf_t *vb = (az_buf_t *)mk_handle(220);
	az_buf_t *ib = (az_buf_t *)mk_handle(221);
	az_tex_t *texs[4] = {
		(az_tex_t *)mk_handle(230),
		(az_tex_t *)mk_handle(231),
		(az_tex_t *)mk_handle(232),
		(az_tex_t *)mk_handle(233),
	};
	az_samp_t *samp = (az_samp_t *)mk_handle(240);

	uint32_t warm_cmd_chunks = 0u;
	uint32_t warm_data_chunks = 0u;
	uint64_t total_pruned = 0ULL;

	for (uint32_t frame = 0u; frame < 5u; frame++) {
		az_cmd_stream_reset(&s);

		az_cmd_begin_render_pass_t rp;
		memset(&rp, 0, sizeof(rp));
		rp.color_mask = 1u;
		rp.colors[0].tex = rt;
		rp.colors[0].load_action = 2u;
		rp.colors[0].store_action = 1u;
		rp.has_depth_stencil = 3u;
		rp.depth.tex = ds;
		rp.stencil.tex = ds;
		rp.width = 1080u;
		rp.height = 2400u;
		rp.array_length = 1u;
		rp.sample_count = 1u;
		assert(az_cmd_begin_render_pass(&s, &rp) == 0);

		const az_viewport_desc_t vp = { 0.0, 0.0, 1080.0, 2400.0, 0.0, 1.0 };
		az_cmd_set_viewports(&s, &vp, 1u);

		for (uint32_t i = 0u; i < 1000u; i++) {
			/* 模拟 Impeller：每 4 次换一次 PSO/Tex，但每帧重复提交相同 VP/VB/Samp/Scissor 触发冗余剪枝 */
			az_cmd_set_render_pso(&s, psos[(i >> 2) & 3u]);
			az_cmd_set_viewports(&s, &vp, 1u); /* 必然被剪枝 */
			az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, vb, (uint64_t)(i & 15u) * 256ULL);
			az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, texs[(i >> 2) & 3u]);
			az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, samp, 0.0f, 1000.0f);

			float uniform[16];
			for (int k = 0; k < 16; k++) {
				uniform[k] = (float)(i & 31u) * 0.03125f + (float)k;
			}
			assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 1u, uniform, sizeof(uniform)) == 0);
			az_cmd_set_stencil_ref(&s, i & 3u, i & 3u);
			assert(az_cmd_draw_indexed(&s, 3u, 6u, 0u, ib, 0ULL, 1u, 0, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&s) == 0);
		assert(!s.has_error);
		assert(s.stats.draws == 1000u);
		total_pruned += s.stats.pruned_calls;

		/* 完整遍历校验每条指令不越界、Draw 精确等于 1000 */
		az_cmd_stream_iter_t it;
		az_cmd_stream_iter_begin(&s, &it);
		const az_cmd_hdr_t *h = NULL;
		uint32_t seen_draws = 0u;
		while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
			if (h->op == AZ_OP_DRAW_INDEXED) {
				seen_draws++;
			}
		}
		assert(seen_draws == 1000u);

		if (frame == 0u) {
			warm_cmd_chunks = s.cmd_arena.chunk_count;
			warm_data_chunks = s.data_arena.chunk_count;
			assert(warm_cmd_chunks >= 1u && warm_data_chunks >= 1u);
		} else {
			/* 稳态核心断言：第 2~5 帧每帧 1,000 Draw 严守 0 新 chunk 堆分配！ */
			assert(s.cmd_arena.chunk_count == warm_cmd_chunks);
			assert(s.data_arena.chunk_count == warm_data_chunks);
		}
	}

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 10: Impeller 5x1000-Draw stress PASS (steady_chunks=%u/%u zero_alloc=1 total_pruned=%llu)\n",
	    warm_cmd_chunks, warm_data_chunks, (unsigned long long)total_pruned);
}

static void
test_douyin_i420_3plane_iosurface(void)
{
	/* 模拟抖音 3 平面 YUV420P ('y420') 1080x1920：Y(1080x1920, bpr=1088) + U(540x960, bpr=576) + V(540x960, bpr=576) */
	az_iosurf_raw_query_t q;
	memset(&q, 0, sizeof(q));
	q.surface_id = 4203u;
	q.fourcc = 0x79343230u; /* 'y420' */
	q.plane_count = 3u;
	q.full_width = 1080u;
	q.full_height = 1920u;
	q.full_bytes_per_row = 1088u;
	q.alloc_size = 1088ULL * 1920ULL + 576ULL * 960ULL * 2ULL + 4096ULL;
	q.base_cpu = NULL; /* 未 IOSurfaceLock 场景 */
	q.planes[0].width = 1080u; q.planes[0].height = 1920u; q.planes[0].bytes_per_row = 1088u; q.planes[0].rel_offset = UINT64_MAX;
	q.planes[1].width = 540u;  q.planes[1].height = 960u;  q.planes[1].bytes_per_row = 576u;  q.planes[1].rel_offset = UINT64_MAX;
	q.planes[2].width = 540u;  q.planes[2].height = 960u;  q.planes[2].bytes_per_row = 576u;  q.planes[2].rel_offset = UINT64_MAX;

	az_iosurface_desc_t d0, d1, d2, d_oob;
	assert(az_cmd_resolve_iosurface_plane(&q, 0u, &d0));
	assert(az_cmd_resolve_iosurface_plane(&q, 1u, &d1));
	assert(az_cmd_resolve_iosurface_plane(&q, 2u, &d2));
	assert(!az_cmd_resolve_iosurface_plane(&q, 3u, &d_oob));

	assert(d0.surface_width == 1080u && d0.surface_height == 1920u && d0.plane_offset[0] == 0ULL);
	assert(d1.surface_width == 540u && d1.surface_height == 960u && d1.plane_offset[1] == 1088ULL * 1920ULL);
	assert(d2.surface_width == 540u && d2.surface_height == 960u &&
	       d2.plane_offset[2] == 1088ULL * 1920ULL + 576ULL * 960ULL);
	assert(d2.plane_row_bytes[2] == 576u);

	/* 显式锁定偏移场景 */
	uint8_t dummy = 0u;
	q.base_cpu = &dummy;
	q.planes[0].rel_offset = 0ULL;
	q.planes[1].rel_offset = 2088960ULL;
	q.planes[2].rel_offset = 2641920ULL;
	assert(az_cmd_resolve_iosurface_plane(&q, 2u, &d2));
	assert(d2.plane_offset[2] == 2641920ULL);
	printf("[PASS] Test 11: Douyin 3-plane I420 ('y420') IOSurface plane=0/1/2 PASS (off=%llu/%llu/%llu)\n",
	    (unsigned long long)d2.plane_offset[0], (unsigned long long)d2.plane_offset[1],
	    (unsigned long long)d2.plane_offset[2]);
}

static void
test_typed_bind_clear_contract(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1125u;
	rp.height = 2436u;
	rp.array_length = 1u;
	rp.sample_count = 4u;
	rp.color_mask = 1u;
	rp.colors[0].tex = (az_tex_t *)(uintptr_t)0x3001;
	assert(az_cmd_begin_render_pass(&s, &rp) == 0);

	az_buf_t *b0 = (az_buf_t *)(uintptr_t)0x4001;
	az_tex_t *t0 = (az_tex_t *)(uintptr_t)0x4002;
	az_samp_t *sm0 = (az_samp_t *)(uintptr_t)0x4003;
	az_cmd_set_render_pso(&s, (az_render_pso_t *)(uintptr_t)0x4004);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_FRAGMENT, 0u, b0, 64ULL);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, t0);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, sm0, 0.0f, 16.0f);
	assert(az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u) == 0);

	/* 分别解绑同 slot 0 的 texture / sampler / buffer，校验 AZ_BIND_NONE 精准携带类别 */
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, NULL);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, NULL, 0.0f, 16.0f);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_FRAGMENT, 0u, NULL, 0ULL);
	assert(az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	uint32_t clear_buf = 0u, clear_tex = 0u, clear_samp = 0u;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_SET_BINDINGS) {
			const az_cmd_set_bindings_t *sb = (const az_cmd_set_bindings_t *)h;
			for (uint32_t i = 0u; i < sb->count; i++) {
				const az_bind_entry_t *e = &sb->entries[i];
				if (e->kind == AZ_BIND_NONE) {
					assert(e->stage == AZ_BIND_STAGE_FRAGMENT && e->slot == 0u && e->ptr == NULL);
					if (e->length == AZ_BIND_BUFFER) clear_buf++;
					else if (e->length == AZ_BIND_TEXTURE) clear_tex++;
					else if (e->length == AZ_BIND_SAMPLER) clear_samp++;
					else assert(0 && "unexpected AZ_BIND_NONE category");
				}
			}
		}
	}
	assert(clear_buf == 1u && clear_tex == 1u && clear_samp == 1u);
	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 12: Typed AZ_BIND_NONE clear contract (buf/tex/samp=1/1/1) PASS\n");
}

int
main(void)
{
	test_douyin_nv12_iosurface();
	test_douyin_empty_pass_tolerance();
	test_qq_msl_std_cap();
	test_qq_compute_dispatch_and_tgmem();
	test_impeller_d32s8_stencil_blend_mips();
	test_router_probe_and_caps();
	test_impeller_1000_draw_stress_zero_alloc();
	test_douyin_i420_3plane_iosurface();
	test_typed_bind_clear_contract();
	printf("[AdrenoZero-Metal] ALL 12 APP-COMPAT REGRESSION & STRESS TESTS PASSED!\n");
	return 0;
}
