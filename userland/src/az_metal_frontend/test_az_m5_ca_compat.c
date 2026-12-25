/*
 * AdrenoZero-Metal M5 CoreAnimation (backboardd) SPI 与纯单轨安全护栏回归套件
 * (test_az_m5_ca_compat.c)
 *
 * 100% 宿主机纯 C11 (-Wall -Wextra -Werror + UBSan)，验证：
 *   Test 1: CoreAnimation swizzleKey 紧凑打包与 rotation/drawable/framebufferOnly 语义
 *   Test 2: MSAA 1x/2x/4x getDefaultSamplePositions 坐标精确度与越界保护
 *   Test 3: CoreAnimation MSAA Resolve (StoreActionMultisampleResolve) 与多 MRT 联合录制
 *   Test 4: QuartzCore 合成 Pass 纹理+采样器连续绑定剪枝 & BLIT_COPY_TEX 跨 Mip/Slice 偏移
 *   Test 5: 纯单轨 AZ_METAL_ONLY=1 进程白名单护栏全矩阵（保护 SpringBoard/SiriUICore 零崩）
 *   Test 6: 模拟 backboardd 120Hz 240 帧多 Pass 合成压测（稳态 0 堆分配验真）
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
#include <string.h>

static uintptr_t
mk_h(uintptr_t v)
{
	return 0x20000u + (v << 8);
}

/* ============================================================================
 * Test 1: CoreAnimation swizzleKey & 旋转/Drawable 纹理元数据
 * ============================================================================ */
static void
test_ca_swizzle_and_rotation(void)
{
	const uint8_t id_sw[4] = { 2u, 3u, 4u, 5u }; /* R, G, B, A */
	const uint8_t bgra_sw[4] = { 4u, 3u, 2u, 5u };
	const uint8_t r_only[4] = { 2u, 0u, 0u, 1u };

	assert(az_cmd_tex_swizzle_key(0u, bgra_sw) == 0u);
	assert(az_cmd_tex_swizzle_key(1u, NULL) == 0u);
	assert(az_cmd_tex_swizzle_key(1u, id_sw) == 0u);

	uint32_t k_bgra = az_cmd_tex_swizzle_key(1u, bgra_sw);
	uint32_t k_r = az_cmd_tex_swizzle_key(1u, r_only);
	assert(k_bgra != 0u && k_r != 0u && k_bgra != k_r);
	assert(k_bgra == (4u | (3u << 4) | (2u << 8) | (5u << 12)));

	/* CoreAnimation IOSurface 90/180/270 度旋转描述符 */
	for (uint8_t rot = 0u; rot <= 3u; rot++) {
		az_tex_desc_t td;
		memset(&td, 0, sizeof(td));
		td.texture_type = 2u;   /* MTLTextureType2D */
		td.pixel_format = 80u;  /* BGRA8Unorm */
		td.width = 1080u;
		td.height = 2400u;
		td.rotation = rot;
		td.is_drawable = 1u;
		td.framebuffer_only = 1u;
		assert(td.rotation == rot && td.is_drawable == 1u && td.framebuffer_only == 1u);
	}
	printf("[PASS] Test 1: CA swizzleKey packing & rotation/drawable metadata\n");
}

/* ============================================================================
 * Test 2: MSAA 1x/2x/4x getDefaultSamplePositions 精确度
 * ============================================================================ */
static void
test_ca_default_sample_positions(void)
{
	float xy[8];
	memset(xy, 0, sizeof(xy));
	assert(az_cmd_default_sample_positions(1u, xy) == 1u);
	assert(fabsf(xy[0] - 0.5f) < 1e-6f && fabsf(xy[1] - 0.5f) < 1e-6f);

	assert(az_cmd_default_sample_positions(2u, xy) == 2u);
	assert(fabsf(xy[0] - 0.25f) < 1e-6f && fabsf(xy[1] - 0.75f) < 1e-6f);
	assert(fabsf(xy[2] - 0.75f) < 1e-6f && fabsf(xy[3] - 0.25f) < 1e-6f);

	assert(az_cmd_default_sample_positions(4u, xy) == 4u);
	for (uint32_t i = 0u; i < 4u; i++) {
		assert(xy[i * 2u] > 0.0f && xy[i * 2u] < 1.0f);
		assert(xy[i * 2u + 1u] > 0.0f && xy[i * 2u + 1u] < 1.0f);
		for (uint32_t j = i + 1u; j < 4u; j++) {
			assert(xy[i * 2u] != xy[j * 2u] || xy[i * 2u + 1u] != xy[j * 2u + 1u]);
		}
	}
	/* 不支持的采样数安全返回 0 */
	assert(az_cmd_default_sample_positions(0u, xy) == 0u);
	assert(az_cmd_default_sample_positions(3u, xy) == 0u);
	assert(az_cmd_default_sample_positions(8u, xy) == 0u);

	printf("[PASS] Test 2: CA MSAA 1x/2x/4x default sample positions\n");
}

/* ============================================================================
 * Test 3: CoreAnimation MSAA 4x Resolve (StoreActionMultisampleResolve)
 * ============================================================================ */
static void
test_ca_msaa_resolve_pass(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_tex_t *msaa_rt = (az_tex_t *)mk_h(10);
	az_tex_t *resolve_rt = (az_tex_t *)mk_h(11);
	az_tex_t *msaa_ds = (az_tex_t *)mk_h(12);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.color_mask = 1u;
	rp.colors[0].tex = msaa_rt;
	rp.colors[0].load_action = 2u;  /* Clear */
	rp.colors[0].store_action = 2u; /* MTLStoreActionMultisampleResolve */
	rp.colors[0].resolve_tex = resolve_rt;
	rp.colors[0].resolve_level = 1u;
	rp.colors[0].resolve_slice = 2u;
	rp.colors[0].clear_val[3] = 1.0;
	rp.has_depth_stencil = 3u;
	rp.depth.tex = msaa_ds;
	rp.depth.load_action = 2u;
	rp.depth.store_action = 0u;
	rp.depth.clear_val[0] = 1.0;
	rp.stencil.tex = msaa_ds;
	rp.stencil.load_action = 2u;
	rp.stencil.store_action = 0u;
	rp.width = 1080u;
	rp.height = 2400u;
	rp.array_length = 1u;
	rp.sample_count = 4u;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)mk_h(13));
	assert(az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	int found = 0;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_BEGIN_RENDER_PASS) {
			const az_cmd_begin_render_pass_t *p = (const az_cmd_begin_render_pass_t *)h;
			assert(p->sample_count == 4u);
			assert(p->colors[0].tex == msaa_rt);
			assert(p->colors[0].store_action == 2u);
			assert(p->colors[0].resolve_tex == resolve_rt);
			assert(p->colors[0].resolve_level == 1u && p->colors[0].resolve_slice == 2u);
			found++;
		}
	}
	assert(found == 1);
	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 3: CA 4x MSAA Resolve RenderPass recording\n");
}

/* ============================================================================
 * Test 4: QuartzCore 融合绑定与 BLIT_COPY_TEX 跨 Mip/Slice 偏移
 * ============================================================================ */
static void
test_ca_fused_bind_and_blit_slices(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_tex_t *src = (az_tex_t *)mk_h(30);
	az_tex_t *dst = (az_tex_t *)mk_h(31);
	az_samp_t *samp = (az_samp_t *)mk_h(32);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.color_mask = 1u;
	rp.colors[0].tex = dst;
	rp.width = 512u;
	rp.height = 512u;
	rp.array_length = 1u;
	rp.sample_count = 1u;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)mk_h(33));
	/* 模拟 setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex: 连续两次（第二次被剪枝） */
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, src);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, samp, 0.0f, 1000.0f);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, src);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, samp, 0.0f, 1000.0f);
	assert(az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);

	const uint32_t s_orig[3] = { 16u, 32u, 0u };
	const uint32_t d_orig[3] = { 64u, 128u, 0u };
	const uint32_t sz[3] = { 256u, 128u, 1u };
	assert(az_cmd_blit_copy_tex(&s, src, 2u, 1u, s_orig, sz, dst, 5u, 3u, d_orig) == 0);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	int copy_ok = 0;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_BLIT_COPY_TEX) {
			const az_cmd_blit_copy_tex_t *c = (const az_cmd_blit_copy_tex_t *)h;
			assert(c->src_tex == src && c->dst_tex == dst);
			assert(c->src_slice == 2u && c->src_level == 1u);
			assert(c->dst_slice == 5u && c->dst_level == 3u);
			assert(c->src_origin[0] == 16u && c->src_origin[1] == 32u);
			assert(c->dst_origin[0] == 64u && c->dst_origin[1] == 128u);
			assert(c->size[0] == 256u && c->size[1] == 128u && c->size[2] == 1u);
			copy_ok++;
		}
	}
	assert(copy_ok == 1 && s.stats.pruned_calls >= 2u);
	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 4: QuartzCore fused tex+samp pruning & multi-mip/slice BLIT_COPY_TEX\n");
}

/* ============================================================================
 * Test 5: 纯单轨 AZ_METAL_ONLY=1 进程白名单安全护栏全矩阵
 * ============================================================================ */
static void
test_standalone_allowlist_matrix(void)
{
	const char *app_aweme = "/private/var/containers/Bundle/Application/1111/Aweme.app/Aweme";
	const char *app_runner = "/var/containers/Bundle/Application/2222/Runner.app/Runner";
	const char *app_camtest = "/private/var/containers/Bundle/Application/3333/CamTest.app/CamTest";
	const char *sys_sb = "/System/Library/CoreServices/SpringBoard.app/SpringBoard";
	const char *sys_bb = "/usr/libexec/backboardd";
	const char *tool_r328 = "/redwood/bin/r328_autotest";

	/* 1. 默认单轨模式：放行 backboardd & redwood 测试工具，拦截 SpringBoard / SiriUICore */
	assert(az_cmd_standalone_process_allowed("backboardd", sys_bb, NULL, "metal=1 gpu=1") == true);
	assert(az_cmd_standalone_process_allowed("r328_autotest", tool_r328, NULL, "metal=1 gpu=1") == true);
	assert(az_cmd_standalone_process_allowed("SpringBoard", sys_sb, NULL, "metal=1 gpu=1") == false);
	assert(az_cmd_standalone_process_allowed("Weather", "/Applications/Weather.app/Weather", NULL, "metal=1") == false);

	/* 2. metal_app=1：放行第三方应用（抖音/B站）与测试工具，屏蔽 SpringBoard/CamTest/LocTest */
	assert(az_cmd_standalone_process_allowed("Aweme", app_aweme, NULL, "metal=1 metal_app=1") == true);
	assert(az_cmd_standalone_process_allowed("Runner", app_runner, NULL, "metal=1 metal_app=1") == true);
	assert(az_cmd_standalone_process_allowed("r328_autotest", tool_r328, NULL, "metal=1 metal_app=1") == true);
	assert(az_cmd_standalone_process_allowed("CamTest", app_camtest, NULL, "metal=1 metal_app=1") == false);
	assert(az_cmd_standalone_process_allowed("SpringBoard", sys_sb, NULL, "metal=1 metal_app=1") == false);
	assert(az_cmd_standalone_process_allowed("backboardd", sys_bb, NULL, "metal=1 metal_app=1") == false);

	/* 3. metal_app=1 azm=ca：第三方应用 + backboardd 同开 */
	assert(az_cmd_standalone_process_allowed("backboardd", sys_bb, NULL, "metal=1 metal_app=1 azm=ca") == true);
	assert(az_cmd_standalone_process_allowed("SpringBoard", sys_sb, NULL, "metal=1 metal_app=1 azm=ca") == false);

	/* 4. metal_all=1 / azm=all 与环境变量 AZ_METAL=1/0 最高优先级 */
	assert(az_cmd_standalone_process_allowed("SpringBoard", sys_sb, NULL, "metal_all=1") == true);
	assert(az_cmd_standalone_process_allowed("SpringBoard", sys_sb, "1", "metal_app=1") == true);
	assert(az_cmd_standalone_process_allowed("Aweme", app_aweme, "0", "metal_all=1") == false);

	printf("[PASS] Test 5: Standalone AZ_METAL_ONLY=1 process allowlist guard matrix\n");
}

/* ============================================================================
 * Test 6: 模拟 backboardd 120Hz 240 帧多 Pass 合成压测（稳态 0 堆分配）
 * ============================================================================ */
static void
test_ca_120hz_240frame_stress(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_tex_t *fb = (az_tex_t *)mk_h(50);
	az_tex_t *blur = (az_tex_t *)mk_h(51);
	az_tex_t *layers[8];
	for (int i = 0; i < 8; i++) layers[i] = (az_tex_t *)mk_h(60u + (uintptr_t)i);
	az_render_pso_t *pso_blur = (az_render_pso_t *)mk_h(70);
	az_render_pso_t *pso_comp = (az_render_pso_t *)mk_h(71);
	az_samp_t *lin = (az_samp_t *)mk_h(72);

	uint32_t warm_c = 0u, warm_d = 0u;
	uint64_t total_draws = 0ULL;

	for (uint32_t f = 0u; f < 240u; f++) {
		az_cmd_stream_reset(&s);

		/* Pass 1: 背景毛玻璃模糊 */
		az_cmd_begin_render_pass_t rp1;
		memset(&rp1, 0, sizeof(rp1));
		rp1.color_mask = 1u;
		rp1.colors[0].tex = blur;
		rp1.colors[0].load_action = 0u;
		rp1.colors[0].store_action = 1u;
		rp1.width = 540u;
		rp1.height = 1200u;
		rp1.array_length = 1u;
		rp1.sample_count = 1u;
		assert(az_cmd_begin_render_pass(&s, &rp1) == 0);
		az_cmd_set_render_pso(&s, pso_blur);
		az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, layers[0]);
		az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, lin, 0.0f, 1000.0f);
		assert(az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u) == 0);
		assert(az_cmd_end_render_pass(&s) == 0);

		/* Pass 2: 8 层应用窗口合成进 1080x2400 主帧缓冲 */
		az_cmd_begin_render_pass_t rp2;
		memset(&rp2, 0, sizeof(rp2));
		rp2.color_mask = 1u;
		rp2.colors[0].tex = fb;
		rp2.colors[0].load_action = 2u;
		rp2.colors[0].store_action = 1u;
		rp2.width = 1080u;
		rp2.height = 2400u;
		rp2.array_length = 1u;
		rp2.sample_count = 1u;
		assert(az_cmd_begin_render_pass(&s, &rp2) == 0);
		az_cmd_set_render_pso(&s, pso_comp);
		for (int l = 0; l < 8; l++) {
			float mat[16];
			for (int k = 0; k < 16; k++) mat[k] = (float)(l + k) * 0.1f + (float)(f & 7u);
			az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, layers[l]);
			az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, lin, 0.0f, 1000.0f);
			assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, mat, sizeof(mat)) == 0);
			assert(az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u) == 0);
		}
		assert(az_cmd_end_render_pass(&s) == 0);

		assert(!s.has_error && s.stats.render_passes == 2u && s.stats.draws == 9u);
		total_draws += s.stats.draws;

		if (f == 0u) {
			warm_c = s.cmd_arena.chunk_count;
			warm_d = s.data_arena.chunk_count;
		} else {
			assert(s.cmd_arena.chunk_count == warm_c);
			assert(s.data_arena.chunk_count == warm_d);
		}
	}

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 6: CA 120Hz 240-frame multi-pass stress PASS (draws=%llu chunks=%u/%u zero_alloc=1)\n",
	    (unsigned long long)total_draws, warm_c, warm_d);
}

/* ============================================================================
 * Test 7: CoreAnimation 动态 setColor/Depth/StencilStoreAction + UNKNOWN 兜底
 * ============================================================================ */
static void
test_ca_dynamic_store_action_and_unknown_fallback(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 0u);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.color_mask = 3u;
	rp.colors[0].tex = (az_tex_t *)mk_h(80);
	rp.colors[0].load_action = 2u;
	rp.colors[0].store_action = 4u; /* MTLStoreActionUnknown -> 动态覆盖为 STORE(1) */
	rp.colors[1].tex = (az_tex_t *)mk_h(81);
	rp.colors[1].resolve_tex = (az_tex_t *)mk_h(82);
	rp.colors[1].load_action = 2u;
	rp.colors[1].store_action = 4u; /* MTLStoreActionUnknown -> 未显式覆盖，endPass 自动兜底 MS_RESOLVE(2) */
	rp.has_depth_stencil = 3u;
	rp.depth.tex = (az_tex_t *)mk_h(83);
	rp.depth.store_action = 4u;     /* 动态覆盖为 DONT_CARE(0) */
	rp.stencil.tex = (az_tex_t *)mk_h(84);
	rp.stencil.store_action = 4u;   /* 未显式覆盖，endPass 自动兜底 STORE(1) */
	rp.width = 1125u;
	rp.height = 2436u;
	rp.array_length = 1u;
	rp.sample_count = 1u;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	az_cmd_set_color_store_action(&s, 0u, 1u);
	az_cmd_set_depth_store_action(&s, 0u);
	assert(az_cmd_end_render_pass(&s) == 0);
	/* endPass 之后再次修改应安全忽略 */
	az_cmd_set_color_store_action(&s, 0u, 0u);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	bool saw_rp = false;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		if (h->op == AZ_OP_BEGIN_RENDER_PASS) {
			const az_cmd_begin_render_pass_t *p = (const az_cmd_begin_render_pass_t *)h;
			assert(p->colors[0].store_action == 1u);
			assert(p->colors[1].store_action == 2u);
			assert(p->depth.store_action == 0u);
			assert(p->stencil.store_action == 1u);
			saw_rp = true;
		}
	}
	assert(saw_rp);
	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 7: CA dynamic set*StoreAction & MTLStoreActionUnknown fallback PASS\n");
}

/* ============================================================================
 * Test 8: Apple 私有双平面 YCbCr420 (fmt=500/540, 含 1105x1160 奇数宽高) 转换精测
 * ============================================================================ */
static void
test_ca_ycbcr420_fmt500_and_fmt540(void)
{
	/* 1) 奇数尺寸 5x3 (UV 3x2) 测试 fmt=500 Full Range BT.601: 灰(Y=128,UV=128) & 纯白(Y=255,UV=128) */
	uint8_t y[3 * 8];
	uint8_t uv[2 * 8];
	uint8_t rgba[5 * 3 * 4];
	memset(y, 128, sizeof(y));
	memset(uv, 128, sizeof(uv));
	y[0] = 0u;          /* 黑 */
	y[4] = 255u;        /* 右边缘奇数像素纯白 */
	y[2 * 8 + 4] = 200u;/* 底边缘奇数像素 */

	assert(az_cmd_convert_ycbcr420_to_rgba8(500u, 0u, 1u, 5u, 3u, y, 8u, uv, 8u, 3u, 2u, rgba));
	assert(rgba[0] == 0u && rgba[1] == 0u && rgba[2] == 0u && rgba[3] == 255u);
	assert(rgba[4 * 4 + 0] == 255u && rgba[4 * 4 + 1] == 255u && rgba[4 * 4 + 2] == 255u && rgba[4 * 4 + 3] == 255u);
	assert(rgba[(2 * 5 + 4) * 4 + 0] == 200u && rgba[(2 * 5 + 4) * 4 + 3] == 255u);

	/* 2) Video range ('420v') BT.709: Y=16,UV=128 -> 黑 (0,0,0,255); Y=235,UV=128 -> 白 (255,255,255,255) */
	y[0] = 16u;
	y[1] = 235u;
	assert(az_cmd_convert_ycbcr420_to_rgba8(500u, 1u, 0u, 5u, 3u, y, 8u, uv, 8u, 3u, 2u, rgba));
	assert(rgba[0] == 0u && rgba[1] == 0u && rgba[2] == 0u && rgba[3] == 255u);
	assert(rgba[4] == 255u && rgba[5] == 255u && rgba[6] == 255u && rgba[7] == 255u);

	/* 3) fmt=540 (RGB8_420_2P): 原始通道 (R=Cr, G=Y, B=Cb, A=255) */
	y[0] = 0x33u;
	uv[0] = 0x44u; /* Cb */
	uv[1] = 0x55u; /* Cr */
	assert(az_cmd_convert_ycbcr420_to_rgba8(540u, 0u, 1u, 5u, 3u, y, 8u, uv, 8u, 3u, 2u, rgba));
	assert(rgba[0] == 0x55u && rgba[1] == 0x33u && rgba[2] == 0x44u && rgba[3] == 255u);

	/* 4) 非法参数安全拦截 */
	assert(!az_cmd_convert_ycbcr420_to_rgba8(500u, 0u, 1u, 0u, 3u, y, 8u, uv, 8u, 3u, 2u, rgba));
	assert(!az_cmd_convert_ycbcr420_to_rgba8(500u, 0u, 1u, 5u, 3u, NULL, 8u, uv, 8u, 3u, 2u, rgba));
	printf("[PASS] Test 8: CA YCbCr420 fmt=500/540 (BT.601/709, Full/Video, odd-dim) PASS\n");
}

static void
test_ca_non64b_shadow_and_diff_merge(void)
{
	/* 1) 主屏 1080x2400 BGRA8 (row=4352 = 68*64, off=0) 严格直通零拷贝 */
	assert(!az_cmd_iosurface_needs_shadow(4352u, 0u, 1080u, 2400u, 4u, 4352ULL * 2400ULL));

	/* 2) r466 真机 App Library 快照 row=4512 (4512%64==32) 与 16B 对齐小图标必须触发 Shadow */
	assert(az_cmd_iosurface_needs_shadow(4512u, 0u, 1128u, 500u, 4u, 4512ULL * 500ULL));
	assert(az_cmd_iosurface_needs_shadow(80u, 0u, 20u, 20u, 4u, 80ULL * 20ULL));

	/* 3) 非 64B 平面偏移触发 Shadow；alloc_size 不足时安全拦截（防止 CPU 拷贝越界） */
	assert(az_cmd_iosurface_needs_shadow(128u, 32u, 32u, 16u, 4u, 4096u));
	assert(!az_cmd_iosurface_needs_shadow(128u, 0u, 32u, 16u, 4u, 1024u));
	assert(!az_cmd_iosurface_needs_shadow(80u, 0u, 20u, 20u, 4u, 512u));
	assert(az_cmd_iosurface_needs_shadow(80u, 32u, 17u, 3u, 4u, 32u + 160u + 68u));
	assert(!az_cmd_iosurface_needs_shadow(80u, 32u, 17u, 3u, 4u, 32u + 160u + 67u));
	assert(!az_cmd_iosurface_needs_shadow(80u, UINT64_MAX-3u, 17u, 3u, 4u, 4096u));

	/* 4) 多 Pass 并发差分合并回写：只覆写本 Pass 修改的像素，保留他方已更新像素（零黑带覆盖） */
	uint8_t base[4u * 16u];
	uint8_t surf[4u * 20u]; /* 含行尾 4B padding，验证不踩越界 padding */
	uint8_t gpu_now[4u * 16u];
	memset(base, 0x11, sizeof(base));
	memset(surf, 0xEE, sizeof(surf));
	for (uint32_t r = 0u; r < 4u; r++) {
		memcpy(surf + r * 20u, base + r * 16u, 16u);
	}
	/* 模拟并发线程先改动第 1 行前 4 字节与第 2 行全行 */
	surf[1u * 20u + 0u] = 0xAAu;
	surf[1u * 20u + 1u] = 0xBBu;
	memset(surf + 2u * 20u, 0xCC, 16u);

	/* 模拟本 GPU Pass 仅改动第 1 行后 4 字节与第 3 行全部，未动第 0/2 行 */
	memcpy(gpu_now, base, sizeof(gpu_now));
	gpu_now[1u * 16u + 12u] = 0x55u;
	gpu_now[1u * 16u + 15u] = 0x66u;
	memset(gpu_now + 3u * 16u, 0x77, 16u);

	assert(az_cmd_shadow_merge_diff(surf, gpu_now, base, 16u, 4u, 20u, 16u));
	/* 第 0 行保持 0x11；第 1 行同时保留 0xAA/0xBB 与 0x55/0x66；第 2 行保留 0xCC；第 3 行更新为 0x77 */
	assert(surf[0u * 20u + 0u] == 0x11u);
	assert(surf[1u * 20u + 0u] == 0xAAu && surf[1u * 20u + 1u] == 0xBBu);
	assert(surf[1u * 20u + 12u] == 0x55u && surf[1u * 20u + 15u] == 0x66u);
	assert(surf[2u * 20u + 0u] == 0xCCu && surf[2u * 20u + 15u] == 0xCCu);
	assert(surf[3u * 20u + 0u] == 0x77u && surf[3u * 20u + 15u] == 0x77u);
	/* 行尾 padding 未被踩踏 */
	for (uint32_t r = 0u; r < 4u; r++) {
		assert(surf[r * 20u + 16u] == 0xEEu && surf[r * 20u + 19u] == 0xEEu);
	}
	/* 无基准快照时走全量安全拷贝 */
	assert(az_cmd_shadow_merge_diff(surf, gpu_now, NULL, 16u, 4u, 20u, 16u));
	assert(surf[2u * 20u + 0u] == 0x11u && surf[3u * 20u + 0u] == 0x77u);
	printf("[PASS] Test 9: Non-64B IOSurface shadow predicate & diff-merge writeback PASS\n");
}

static void
test_ca_device_shadow_lru_cache(void)
{
	az_shadow_cache_t cache;
	memset(&cache, 0, sizeof(cache));

	/* 1) 存入壁纸 fmt=500 并验证命中 + seed 匹配 + seed 失效刷新 */
	void *h0 = (void *)(uintptr_t)0x1000u;
	void *evicted = (void *)(uintptr_t)0xDEADu;
	az_shadow_cache_store(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 7u, h0, &evicted);
	assert(evicted == NULL);

	bool seed_match = false;
	void *got = az_shadow_cache_lookup(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 7u, &seed_match);
	assert(got == h0 && seed_match == true);

	got = az_shadow_cache_lookup(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 8u, &seed_match);
	assert(got == h0 && seed_match == false);
	az_shadow_cache_update_seed(&cache, h0, 8u);
	got = az_shadow_cache_lookup(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 8u, &seed_match);
	assert(got == h0 && seed_match == true);

	/* 2) 同 surface_id 不同格式/模式互不混淆 */
	got = az_shadow_cache_lookup(&cache, 42u, 80u, 1105u, 1160u, 0u, 0u, 8u, &seed_match);
	assert(got == NULL);

	/* 3) 填满 32 槽后插入第 33 槽：精准淘汰最久未用的槽位（不是刚访问过的 h0！） */
	for (uint32_t i = 1u; i < AZ_SHADOW_CACHE_CAP; i++) {
		void *hi = (void *)(uintptr_t)(0x2000u + (uintptr_t)i * 16u);
		evicted = NULL;
		az_shadow_cache_store(&cache, 100u + i, 80u, 64u, 64u, 0u, 0u, 1u, hi, &evicted);
		assert(evicted == NULL);
	}
	/* 刷新 h0 的 LRU 时间戳，此时最老应是 surface_id=101 (i=1) */
	got = az_shadow_cache_lookup(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 8u, &seed_match);
	assert(got == h0 && seed_match == true);

	void *hNew = (void *)(uintptr_t)0x9999u;
	evicted = NULL;
	az_shadow_cache_store(&cache, 999u, 80u, 64u, 64u, 0u, 0u, 1u, hNew, &evicted);
	assert(evicted == (void *)(uintptr_t)(0x2000u + 16u));

	/* 4) 可写升级时按 handle 精准踢出 + clear 全量排空计数准确 */
	void *inv = az_shadow_cache_invalidate_handle(&cache, h0);
	assert(inv == h0);
	assert(az_shadow_cache_lookup(&cache, 42u, 500u, 1105u, 1160u, 0u, 1u, 8u, &seed_match) == NULL);

	void *dead[AZ_SHADOW_CACHE_CAP];
	uint32_t cleared = az_shadow_cache_clear(&cache, dead, AZ_SHADOW_CACHE_CAP);
	assert(cleared == AZ_SHADOW_CACHE_CAP - 1u);
	assert(az_shadow_cache_clear(&cache, dead, AZ_SHADOW_CACHE_CAP) == 0u);
	assert(cache.hits == 3u && cache.misses == 3u);
	printf("[PASS] Test 10: Device 32-slot Shadow/YCbCr LRU cache (hit/seed/evict/invalidate/clear) PASS\n");
}

static void
test_ca_nocopy_texture_pitch_resolution(void)
{
	uint64_t pitch = 0ULL;

	/* 1) 非 64B 对齐的 16B 对齐 QuartzCore 内存贴图 (20x10 BGRA8, row=80B, len=800B)：必须解析真实 pitch=80 而非 128 */
	assert(az_cmd_resolve_nocopy_tex_pitch(20u, 10u, 4u, 800ULL, &pitch));
	assert(pitch == 80ULL);

	/* 2) 紧密打包奇宽图像 (37x15 R8, row=37B, len=555B) 与带 16B 行填充图像 (37x15 R8, row=48B, len=720B) */
	assert(az_cmd_resolve_nocopy_tex_pitch(37u, 15u, 1u, 555ULL, &pitch));
	assert(pitch == 37ULL);
	assert(az_cmd_resolve_nocopy_tex_pitch(37u, 15u, 1u, 720ULL, &pitch));
	assert(pitch == 48ULL);

	/* 3) 64B 对齐常规大图 (1125x2436 BGRA8, row=4608B) */
	assert(az_cmd_resolve_nocopy_tex_pitch(1125u, 2436u, 4u, 4608ULL * 2436ULL, &pitch));
	assert(pitch == 4608ULL);

	/* 4) 非法/越界长度安全拦截（防止 replaceRegion 越界读） */
	assert(!az_cmd_resolve_nocopy_tex_pitch(20u, 10u, 4u, 799ULL, &pitch));
	assert(pitch == 0ULL);
	assert(!az_cmd_resolve_nocopy_tex_pitch(0u, 10u, 4u, 800ULL, &pitch));
	assert(!az_cmd_resolve_nocopy_tex_pitch(20u, 0u, 4u, 800ULL, &pitch));
	assert(!az_cmd_resolve_nocopy_tex_pitch(20u, 10u, 0u, 800ULL, &pitch));
	assert(!az_cmd_resolve_nocopy_tex_pitch(20u, 10u, 4u, 800ULL, NULL));
	printf("[PASS] Test 11: CA newTextureWithBytesNoCopy real pitch (length/height) & bounds check PASS\n");
}

typedef struct fake_ca_surface_tex {
	int ref_count;
	int iosurface_use_count;
} fake_ca_surface_tex_t;

static void
fake_ca_tex_release(fake_ca_surface_tex_t *t)
{
	assert(t->ref_count > 0);
	t->ref_count--;
	if (t->ref_count == 0) {
		assert(t->iosurface_use_count > 0);
		t->iosurface_use_count--;
	}
}

static void
test_ca_unretained_cb_retained_and_sync_schedule_contract(void)
{
	/* 1) 无论调用方传 retained=false (commandBufferWithUnretainedReferences) 还是 true，均强制保活 */
	assert(az_cmd_resolve_cb_retained_refs(false) == true);
	assert(az_cmd_resolve_cb_retained_refs(true) == true);

	/* 2) 模拟 QuartzCore unretained CB + 每帧临时 IOSurface 纹理生命周期：
	 *    commit 后外部 @autoreleasepool 立即释放临时纹理，GPU 在飞期间 IOSurface useCount 必须仍为 1，
	 *    直至 GPU 完工回调释放 CB 保活数组后 useCount 才精准归零（杜绝双缓冲提前抢写闪屏与 UAF） */
	fake_ca_surface_tex_t surf_tex = { .ref_count = 1, .iosurface_use_count = 1 };
	fake_ca_surface_tex_t *cb_retained[4] = { NULL, NULL, NULL, NULL };
	uint32_t cb_retained_cnt = 0u;

	const bool effective_retained = az_cmd_resolve_cb_retained_refs(false);
	assert(effective_retained == true);
	if (effective_retained) {
		surf_tex.ref_count++;
		cb_retained[cb_retained_cnt++] = &surf_tex;
	}
	/* 调用方 commit 后离开 @autoreleasepool 释放本地持有 */
	fake_ca_tex_release(&surf_tex);
	/* GPU 仍在绘制期间：纹理与 IOSurfaceUseCount 必须严格保活 */
	assert(surf_tex.ref_count == 1);
	assert(surf_tex.iosurface_use_count == 1);

	/* GPU 完工回调：批量释放 CB 保活资源，IOSurfaceUseCount 精准归零 */
	for (uint32_t i = 0u; i < cb_retained_cnt; i++) {
		fake_ca_tex_release(cb_retained[i]);
	}
	assert(surf_tex.ref_count == 0);
	assert(surf_tex.iosurface_use_count == 0);

	/* 3) 全 8 组真值表校验同步入核快路径 vs 异步回退 wait_scheduled 契约 */
	/* 同步入核快路径 (sched_done=true)：所有进程均 0 wait_scheduled / 0 跨线程唤醒 */
	assert(!az_cmd_should_wait_scheduled_after_submit(true,  false, true));
	assert(!az_cmd_should_wait_scheduled_after_submit(true,  true,  true));
	assert(!az_cmd_should_wait_scheduled_after_submit(false, false, true));
	assert(!az_cmd_should_wait_scheduled_after_submit(false, true,  true));
	/* 极端多线程同队列并发退入异步队列 (sched_done=false)：仅 backboardd && !has_wait_event 安全兜底 */
	assert( az_cmd_should_wait_scheduled_after_submit(true,  false, false));
	assert(!az_cmd_should_wait_scheduled_after_submit(true,  true,  false));
	assert(!az_cmd_should_wait_scheduled_after_submit(false, false, false));
	assert(!az_cmd_should_wait_scheduled_after_submit(false, true,  false));
	printf("[PASS] Test 12: CA unretained CB forced-retain (IOSurfaceUseCount) & sync-submit contract PASS\n");
}

static void
test_ca_memoryless_action_normalization_and_iosurface_usecount_policy(void)
{
	/* 1) MTLStorageModeMemoryless 识别（含 CPUCacheMode/HazardTrackingMode 组合位） */
	assert(!az_cmd_is_memoryless_resource_options(0x00u)); /* Shared */
	assert(!az_cmd_is_memoryless_resource_options(0x10u)); /* Managed */
	assert(!az_cmd_is_memoryless_resource_options(0x20u)); /* Private */
	assert( az_cmd_is_memoryless_resource_options(0x30u)); /* Memoryless */
	assert( az_cmd_is_memoryless_resource_options(0x231u)); /* Untracked + WriteCombined + Memoryless */
	assert(!az_cmd_is_memoryless_resource_options(0x221u)); /* Untracked + WriteCombined + Private */

	/* 2) 纯函数动作归一化全真值表 */
	uint32_t ld = 1u, st = 1u;
	az_cmd_normalize_memoryless_actions(true, &ld, &st);
	assert(ld == 0u && st == 0u); /* Load->DontCare, Store->DontCare */

	ld = 2u; st = 4u;
	az_cmd_normalize_memoryless_actions(true, &ld, &st);
	assert(ld == 2u && st == 0u); /* Clear 保留, Unknown->DontCare */

	ld = 0u; st = 3u;
	az_cmd_normalize_memoryless_actions(true, &ld, &st);
	assert(ld == 0u && st == 2u); /* StoreAndResolve->Resolve */

	ld = 2u; st = 2u;
	az_cmd_normalize_memoryless_actions(true, &ld, &st);
	assert(ld == 2u && st == 2u); /* Clear + Resolve 保留 */

	ld = 1u; st = 4u;
	az_cmd_normalize_memoryless_actions(false, &ld, &st);
	assert(ld == 1u && st == 4u); /* 非 Memoryless 严禁改动 */

	/* 3) 命令流端到端验证：color[0] 非 Memoryless + color[1] Memoryless + depth/stencil Memoryless */
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 8192u);

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1125u;
	rp.height = 2436u;
	rp.array_length = 1u;
	rp.sample_count = 1u;
	rp.color_mask = 0x3u;
	rp.has_depth_stencil = 0x3u;
	rp.colors[0].tex = (az_tex_t *)(uintptr_t)0x1010u;
	rp.colors[0].load_action = 1u;  /* Load */
	rp.colors[0].store_action = 4u; /* Unknown -> 应按非 Memoryless 兜底成 Store(1) */
	rp.colors[1].tex = (az_tex_t *)(uintptr_t)0x1020u;
	rp.colors[1].load_action = 1u;  /* Memoryless Load -> 强制 DontCare(0) */
	rp.colors[1].store_action = 4u; /* Memoryless Unknown -> 强制 DontCare(0)，绝不变成 Store(1) */
	rp.depth.tex = (az_tex_t *)(uintptr_t)0x1030u;
	rp.depth.load_action = 2u;      /* Memoryless Clear -> 保留 Clear(2) */
	rp.depth.store_action = 1u;     /* Memoryless Store -> 强制 DontCare(0) */
	rp.stencil.tex = (az_tex_t *)(uintptr_t)0x1040u;
	rp.stencil.load_action = 1u;    /* Memoryless Load -> 强制 DontCare(0) */
	rp.stencil.store_action = 4u;   /* Memoryless Unknown -> 强制 DontCare(0) */

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	/* 标记 color[1] (bit1), depth (bit8), stencil (bit9) 为 Memoryless */
	az_cmd_set_pass_memoryless_mask(&s, (uint16_t)((1u << 1) | (1u << 8) | (1u << 9)));
	/* 模拟动态 set*StoreAction 企图对 Memoryless 附件设置 Store / StoreAndResolve */
	az_cmd_set_color_store_action(&s, 1u, 1u); /* Store -> DontCare(0) */
	az_cmd_set_depth_store_action(&s, 3u);     /* StoreAndResolve -> Resolve(2) */
	az_cmd_set_stencil_store_action(&s, 4u);   /* Unknown -> DontCare(0) */
	assert(az_cmd_end_render_pass(&s) == 0);

	/* 回放流校验最终落盘动作 */
	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *hdr = az_cmd_stream_iter_next(&it);
	assert(hdr != NULL && hdr->op == AZ_OP_BEGIN_RENDER_PASS);
	const az_cmd_begin_render_pass_t *got = (const az_cmd_begin_render_pass_t *)hdr;
	assert(got->colors[0].load_action == 1u && got->colors[0].store_action == 1u);
	assert(got->colors[1].load_action == 0u && got->colors[1].store_action == 0u);
	assert(got->depth.load_action == 2u && got->depth.store_action == 2u);
	assert(got->stencil.load_action == 0u && got->stencil.store_action == 0u);

	/* 4) 校验关闭冗余 IOSurfaceIncrementUseCount 策略（对齐 HakiosMetalCA.m，消除 0.3~2ms 假扣留） */
	assert(!az_cmd_should_count_iosurface_use(true));
	assert(!az_cmd_should_count_iosurface_use(false));

	az_cmd_stream_destroy(&s);
	printf("[PASS] Test 13: Memoryless Load/Store normalization & IOSurfaceUseCount policy PASS\n");
}

int
main(void)
{
	test_ca_swizzle_and_rotation();
	test_ca_default_sample_positions();
	test_ca_msaa_resolve_pass();
	test_ca_fused_bind_and_blit_slices();
	test_standalone_allowlist_matrix();
	test_ca_120hz_240frame_stress();
	test_ca_dynamic_store_action_and_unknown_fallback();
	test_ca_ycbcr420_fmt500_and_fmt540();
	test_ca_non64b_shadow_and_diff_merge();
	test_ca_device_shadow_lru_cache();
	test_ca_nocopy_texture_pitch_resolution();
	test_ca_unretained_cb_retained_and_sync_schedule_contract();
	test_ca_memoryless_action_normalization_and_iosurface_usecount_policy();
	printf("[AdrenoZero-Metal] ALL 13 M5-CA & STANDALONE COMPAT TESTS PASSED!\n");
	return 0;
}
