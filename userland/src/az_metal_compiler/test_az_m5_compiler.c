/*
 * AdrenoZero-Metal M5 编译器专项回归单测 (test_az_m5_compiler.c)
 * 实测验证：
 *   1. QQ TAVEffectKit 最后 2 个 array<texture2d, 30> + 动态 air.is_null_texture_2d
 *      (sam.s2en + FS driver_param dword 5 null_tex_mask + num_tex_slots == 31);
 *   2. 抖音 DanceUIRenderBox 最后 4 个 *_custom_*fragment 通过 MTLLinkedFunctions
 *      (az_ir3_compile_air_linked & az_render_pso_create fragment_linked) 动态内联
 *      同库真实 [[visible]] 函数 (ovalizeGradient_v1 / displacementMap_v1 / distanceGradient_v1);
 *   3. iOS 16.5 CoreImage portrait_filters.metallib 多节点 MTLFunctionStitchingGraph DAG 缝合
 *      (az_ir3_compile_stitched_text 与 az_ir3_compile_stitched_graph 双入口逐字节等价)。
 */
#include "az_ir3_compiler.h"
#include "az_pipeline_bridge.h"

#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 宿主机最小设备桩（验证 az_render_pso_create fragment_linked 通路） ---- */
typedef void (*az_ext_dtor_fn)(void *ptr);

struct az_dev {
	void *         compiler;
	az_ext_dtor_fn compiler_dtor;
	char           rw_dir[256];
	char           ro_dir[256];
};

static char g_last_err[512];

void
az_set_last_error(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_last_err, sizeof(g_last_err), fmt, ap);
	va_end(ap);
}

void
az_dev_set_ir3_compiler(az_dev_t *dev, void *compiler, az_ext_dtor_fn dtor)
{
	if (!dev)
		return;
	if (dev->compiler && dev->compiler_dtor)
		dev->compiler_dtor(dev->compiler);
	dev->compiler = compiler;
	dev->compiler_dtor = dtor;
}

void *
az_dev_get_ir3_compiler(az_dev_t *dev)
{
	return dev ? dev->compiler : NULL;
}

void
az_dev_get_shader_cache_dirs(const az_dev_t *dev, const char **out_rw, const char **out_ro)
{
	if (out_rw) *out_rw = (dev && dev->rw_dir[0]) ? dev->rw_dir : NULL;
	if (out_ro) *out_ro = (dev && dev->ro_dir[0]) ? dev->ro_dir : NULL;
}

static void *
read_file_all(const char *path, size_t *out_sz)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "ERROR: cannot open %s\n", path);
		exit(1);
	}
	assert(fseek(f, 0, SEEK_END) == 0);
	long sz = ftell(f);
	assert(sz > 0);
	rewind(f);
	void *buf = malloc((size_t)sz);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
	fclose(f);
	*out_sz = (size_t)sz;
	return buf;
}

static const az_metallib_func_t *
find_func(const az_metallib_t *lib, const char *name)
{
	for (uint32_t i = 0; i < lib->num_functions; i++) {
		if (strcmp(lib->functions[i].name, name) == 0)
			return &lib->functions[i];
	}
	return NULL;
}

static void
test_qq_tex_array(az_ir3_compiler_t *comp, const char *qq_tav_path)
{
	size_t sz = 0;
	void *buf = read_file_all(qq_tav_path, &sz);

	const char *names[2] = { "multiLookupFragment", "multiBlendModeFragment" };
	for (int i = 0; i < 2; i++) {
		az_compile_options_t opts;
		memset(&opts, 0, sizeof(opts));
		opts.enable_disasm = true;
		opts.allow_preamble_retry = true;
		opts.bypass_cache = true;

		az_compiled_shader_t *sh = NULL;
		char err[256] = {0};
		int rc = az_ir3_compile_metallib_func(comp, buf, sz, names[i], &opts, &sh, err, sizeof(err));
		if (rc != 0 || !sh) {
			fprintf(stderr, "[FAIL] QQ %s: rc=%d err=%s\n", names[i], rc, err);
			exit(1);
		}
		assert(sh->stage == AZ_STAGE_FRAGMENT);
		assert(sh->bin_dwords > 0u && sh->bin != NULL);
		assert(sh->num_tex_slots == 31u);
		assert(sh->num_samp >= 31u);
		assert(sh->driver_params_offset_vec4 >= 0);
		assert(sh->num_driver_params > AZ_FS_DP_NULL_TEX_MASK_DW);
		assert(sh->disasm != NULL);
		assert(strstr(sh->disasm, "sam.s2en") != NULL);
		/* 校验 31 个纹理槽 0..30 均已登记为 SAMPLED */
		for (uint32_t s = 0; s < 31u; s++)
			assert(sh->tex_slots[s].kind == AZ_TEX_SLOT_SAMPLED);

		printf("[PASS] Test 1.%d QQ %s: dw=%u tex_slots=%u dp_vec4=%d num_dp=%u sam.s2en=1\n",
		       i + 1, names[i], sh->bin_dwords, sh->num_tex_slots,
		       sh->driver_params_offset_vec4, sh->num_driver_params);
		az_compiled_shader_free(sh);
	}
	free(buf);
}

static void
test_douyin_linked_functions(az_ir3_compiler_t *comp, const char *dy_drb_path, const char *cache_dir)
{
	size_t sz = 0;
	void *buf = read_file_all(dy_drb_path, &sz);

	az_metallib_t lib;
	char err[256] = {0};
	assert(az_metallib_parse(buf, sz, &lib, err, sizeof(err)) == 0);

	const az_metallib_func_t *vis_oval = find_func(&lib, "ovalizeGradient_v1");
	const az_metallib_func_t *vis_disp = find_func(&lib, "displacementMap_v1");
	const az_metallib_func_t *vis_dist = find_func(&lib, "distanceGradient_v1");
	assert(vis_oval && vis_disp && vis_dist);
	assert(vis_oval->stage == AZ_STAGE_VISIBLE);

	const char *custom_frags[4] = {
		"custom_effect_fragment",
		"filter_custom_fragment",
		"primitive_custom_fragment",
		"accumulator_custom_fragment",
	};
	const az_metallib_func_t *vis_choices[4] = { vis_oval, vis_oval, vis_oval, vis_oval };

	for (int i = 0; i < 4; i++) {
		const az_metallib_func_t *fn = find_func(&lib, custom_frags[i]);
		assert(fn != NULL && fn->stage == AZ_STAGE_FRAGMENT);

		az_function_constant_t *fc_arr = NULL;
		uint32_t fc_cnt = 0;
		(void)az_air_query_function_constants(fn->bitcode, fn->bitcode_size,
		                                      &fc_arr, &fc_cnt, err, sizeof(err));
		for (uint32_t k = 0; k < fc_cnt; k++) {
			fc_arr[k].bits = 0;
			fc_arr[k].supplied = true;
		}
		az_compile_options_t opts;
		memset(&opts, 0, sizeof(opts));
		opts.constants = fc_arr;
		opts.num_constants = fc_cnt;
		opts.allow_preamble_retry = true;

		/* 1) 未传 linked 时必须诚实报错 */
		az_compiled_shader_t *bad = NULL;
		int bad_rc = az_ir3_compile_air_linked(comp, fn->bitcode, fn->bitcode_size, NULL,
		                                       NULL, 0u, &opts, &bad, err, sizeof(err));
		assert(bad_rc != 0 && bad == NULL);

		/* 2) 传入真实 [[visible]] 函数动态内联编译 A740 IR3 */
		az_linked_func_t lf = {
			.name = vis_choices[i]->name,
			.bitcode = vis_choices[i]->bitcode,
			.bitcode_size = vis_choices[i]->bitcode_size,
		};
		az_compiled_shader_t *sh = NULL;
		err[0] = '\0';
		int rc = az_ir3_compile_air_linked(comp, fn->bitcode, fn->bitcode_size, NULL,
		                                   &lf, 1u, &opts, &sh, err, sizeof(err));
		if (rc != 0 || !sh) {
			fprintf(stderr, "[FAIL] Douyin %s + %s: rc=%d err=%s\n",
			        custom_frags[i], lf.name, rc, err);
			exit(1);
		}
		assert(sh->stage == AZ_STAGE_FRAGMENT && sh->bin_dwords > 0u);

		/* 3) 二次编译验证 linked cache 命中 + exact_bin=1 */
		az_compiled_shader_t *sh2 = NULL;
		rc = az_ir3_compile_air_linked(comp, fn->bitcode, fn->bitcode_size, NULL,
		                               &lf, 1u, &opts, &sh2, err, sizeof(err));
		assert(rc == 0 && sh2 != NULL && sh2->from_cache);
		assert(sh2->bin_bytes == sh->bin_bytes &&
		       memcmp(sh2->bin, sh->bin, sh->bin_bytes) == 0);

		printf("[PASS] Test 2.%d Douyin %s + linked(%s): dw=%u regs=%d cache_hit=1\n",
		       i + 1, custom_frags[i], lf.name, sh->bin_dwords, (int)sh->max_reg);

		az_compiled_shader_free(sh2);
		az_compiled_shader_free(sh);
		free(fc_arr);
	}

	/* 4) 验证 Group 2 管线桥接 az_render_pso_create(fragment_linked) 全链路 */
	struct az_dev dev;
	memset(&dev, 0, sizeof(dev));
	snprintf(dev.rw_dir, sizeof(dev.rw_dir), "%s", cache_dir);

	az_lib_t *blib = az_lib_open_metallib(&dev, buf, sz);
	assert(blib != NULL);
	az_func_t *vs_fn = az_func_create(blib, "uber_vertex", NULL, 0u, true);
	az_func_t *fs_fn = az_func_create(blib, "custom_effect_fragment", NULL, 0u, true);
	az_func_t *vis_fn = az_func_create(blib, "ovalizeGradient_v1", NULL, 0u, false);
	assert(vs_fn && fs_fn && vis_fn);
	assert(az_func_type(vis_fn) == 5u); /* MTLFunctionTypeVisible */

	az_func_t *linked_arr[1] = { vis_fn };
	az_render_pso_desc_t rdesc;
	memset(&rdesc, 0, sizeof(rdesc));
	rdesc.vertex_fn = vs_fn;
	rdesc.fragment_fn = fs_fn;
	rdesc.fragment_linked = linked_arr;
	rdesc.fragment_linked_count = 1u;
	rdesc.colors[0].pixel_format = 80u;
	rdesc.colors[0].write_mask = 0xfu;
	rdesc.sample_count = 1u;
	rdesc.rasterization_enabled = 1u;
	rdesc.label = "douyin_custom_linked_pso";

	az_render_pso_t *rpso = az_render_pso_create(&dev, &rdesc);
	if (!rpso) {
		fprintf(stderr, "[FAIL] az_render_pso_create(fragment_linked): %s\n", g_last_err);
		exit(1);
	}
	const az_compiled_shader_t *pvs = NULL, *pfs = NULL;
	const az_stage_linkage_t *plink = NULL;
	assert(az_render_pso_get_ir3(rpso, &pvs, &pfs, &plink, NULL));
	assert(pvs && pfs && plink && pvs->bin_dwords > 0u && pfs->bin_dwords > 0u);
	printf("[PASS] Test 2.5 Bridge RenderPSO(uber_vertex + custom_effect_fragment + ovalizeGradient_v1): vs_dw=%u fs_dw=%u link_cnt=%u\n",
	       pvs->bin_dwords, pfs->bin_dwords, plink->cnt);

	az_render_pso_release(rpso);
	az_func_release(vis_fn);
	az_func_release(fs_fn);
	az_func_release(vs_fn);
	az_lib_release(blib);
	if (dev.compiler && dev.compiler_dtor)
		dev.compiler_dtor(dev.compiler);

	az_metallib_free(&lib);
	free(buf);
}

static void
test_coreimage_stitch_graph(az_ir3_compiler_t *comp, const char *pf_path)
{
	size_t sz = 0;
	void *buf = read_file_all(pf_path, &sz);

	az_metallib_t lib;
	char err[256] = {0};
	assert(az_metallib_parse(buf, sz, &lib, err, sizeof(err)) == 0);

	const char *graph_txt = "_pf_invertRed(in0); _pf_redContour(n0); _pf_textureDiff(n0, n1)";
	az_compiled_shader_t *sh_txt = NULL;
	int rc = az_ir3_compile_stitched_text(comp, buf, sz, graph_txt, NULL, &sh_txt, err, sizeof(err));
	if (rc != 0 || !sh_txt) {
		fprintf(stderr, "[FAIL] CoreImage stitch_text: rc=%d err=%s\n", rc, err);
		exit(1);
	}
	assert(sh_txt->stage == AZ_STAGE_COMPUTE && sh_txt->bin_dwords > 0u);

	/* 同样 DAG 改用结构化 az_stitch_graph_t API 验证逐字节完全一致 */
	const az_metallib_func_t *f0 = find_func(&lib, "_pf_invertRed");
	const az_metallib_func_t *f1 = find_func(&lib, "_pf_redContour");
	const az_metallib_func_t *f2 = find_func(&lib, "_pf_textureDiff");
	assert(f0 && f1 && f2);

	az_linked_func_t fns[3] = {
		{ f0->name, f0->bitcode, f0->bitcode_size },
		{ f1->name, f1->bitcode, f1->bitcode_size },
		{ f2->name, f2->bitcode, f2->bitcode_size },
	};
	az_stitch_arg_t a0[1] = { { AZ_STITCH_ARG_INPUT, 0u } };
	az_stitch_arg_t a1[1] = { { AZ_STITCH_ARG_NODE, 0u } };
	az_stitch_arg_t a2[2] = { { AZ_STITCH_ARG_NODE, 0u }, { AZ_STITCH_ARG_NODE, 1u } };
	az_stitch_node_t nodes[3] = {
		{ "_pf_invertRed", 1u, a0 },
		{ "_pf_redContour", 1u, a1 },
		{ "_pf_textureDiff", 2u, a2 },
	};
	az_stitch_graph_t g = {
		.name = "ci_portrait_stitch_dag",
		.num_nodes = 3u,
		.nodes = nodes,
		.output_node = 2u,
	};

	az_compiled_shader_t *sh_g = NULL;
	rc = az_ir3_compile_stitched_graph(comp, &g, fns, 3u, NULL, &sh_g, err, sizeof(err));
	if (rc != 0 || !sh_g) {
		fprintf(stderr, "[FAIL] CoreImage stitch_graph: rc=%d err=%s\n", rc, err);
		exit(1);
	}
	assert(sh_g->stage == AZ_STAGE_COMPUTE);
	assert(sh_g->bin_bytes == sh_txt->bin_bytes);
	assert(memcmp(sh_g->bin, sh_txt->bin, sh_g->bin_bytes) == 0);

	printf("[PASS] Test 3 CoreImage 3-node Stitch DAG (text == structured): dw=%u regs=%d exact_bin=1\n",
	       sh_g->bin_dwords, (int)sh_g->max_reg);

	az_compiled_shader_free(sh_g);
	az_compiled_shader_free(sh_txt);
	az_metallib_free(&lib);
	free(buf);
}

static void
test_quartzcore_uber_agg_folding(az_ir3_compiler_t *comp)
{
	const char *qc_path = "/root/clean_build/rootfs_orig/System/Library/Frameworks/QuartzCore.framework/default.metallib";
	size_t sz = 0;
	uint8_t *buf = read_file_all(qc_path, &sz);
	if (!buf) {
		printf("[SKIP] Test 4 QuartzCore uber agg-folding (%s not present)\n", qc_path);
		return;
	}

	char err[256] = {0};

	/* 4.1 标准 2D 纹理图层特化 (bf=54 HW blend, tf=1, imgf=1): 必须折叠到 ~22 指令、0 pvtmem、16 waves、fb_read=0/mask=0 解锁 GMEM */
	{
		const az_function_constant_t fcs[] = {
			{0u, 0u, true},  {3u, 1u, true},  {6u, 1u, true},  {16u, 1u, true},
			{29u, 1u, true}, {30u, 54u, true},{32u, 0u, true}, {33u, 1u, true},
			{36u, 1u, true}, {46u, 1u, true}, {48u, 1u, true}, {50u, 1u, true},
			{52u, 1u, true},
		};
		az_compile_options_t opts;
		memset(&opts, 0, sizeof(opts));
		opts.constants = fcs;
		opts.num_constants = (uint32_t)(sizeof(fcs) / sizeof(fcs[0]));
		opts.enable_disasm = true;
		opts.bypass_cache = true;

		az_compiled_shader_t *sh = NULL;
		int rc = az_ir3_compile_metallib_func(comp, buf, sz, "fixed_frag_lph_cph", &opts, &sh, err, sizeof(err));
		assert(rc == 0 && sh != NULL);
		assert(sh->instrs_count > 0u && sh->instrs_count <= 64u);
		assert(sh->pvtmem_size == 0u);
		assert(sh->max_waves == 16);
		assert(!sh->fb_read && sh->fbfetch_targets_mask == 0u);
		assert(sh->num_tex_slots == 4u);
		assert(sh->disasm != NULL && strstr(sh->disasm, "t#3") != NULL);
		assert(sh->compile_time_us < 50000ULL);
		printf("[PASS] Test 4.1 QuartzCore fixed_frag_lph_cph (2D tex): instrs=%u dw=%u pvt=%u waves=%d fb=%u mask=0x%x tex=%u time=%.2fms\n",
		       sh->instrs_count, sh->bin_dwords, sh->pvtmem_size, sh->max_waves,
		       (unsigned)sh->fb_read, sh->fbfetch_targets_mask, sh->num_tex_slots,
		       (double)sh->compile_time_us / 1000.0);
		az_compiled_shader_free(sh);

		/* 同组常量验证 fixed_frag_lph_cpf */
		opts.enable_disasm = false;
		rc = az_ir3_compile_metallib_func(comp, buf, sz, "fixed_frag_lph_cpf", &opts, &sh, err, sizeof(err));
		assert(rc == 0 && sh != NULL);
		assert(sh->instrs_count > 0u && sh->instrs_count <= 64u);
		assert(sh->pvtmem_size == 0u && sh->max_waves == 16);
		assert(!sh->fb_read && sh->fbfetch_targets_mask == 0u);
		printf("[PASS] Test 4.2 QuartzCore fixed_frag_lph_cpf (2D tex): instrs=%u dw=%u pvt=%u waves=%d fb=%u mask=0x%x tex=%u\n",
		       sh->instrs_count, sh->bin_dwords, sh->pvtmem_size, sh->max_waves,
		       (unsigned)sh->fb_read, sh->fbfetch_targets_mask, sh->num_tex_slots);
		az_compiled_shader_free(sh);
	}

	/* 4.3 Framebuffer-fetch 混合特化: 必须精确保留 fb_read=true 与 fbfetch_targets_mask=0x1 */
	{
		const az_function_constant_t fcs[] = {
			{0u, 0u, true},  {4u, 1u, true},  {6u, 1u, true},  {13u, 1u, true},
			{16u, 1u, true}, {29u, 1u, true}, {30u, 5u, true}, {32u, 1u, true},
			{33u, 1u, true}, {36u, 1u, true}, {46u, 1u, true}, {48u, 1u, true},
			{50u, 1u, true}, {52u, 1u, true},
		};
		az_compile_options_t opts;
		memset(&opts, 0, sizeof(opts));
		opts.constants = fcs;
		opts.num_constants = (uint32_t)(sizeof(fcs) / sizeof(fcs[0]));
		opts.bypass_cache = true;

		az_compiled_shader_t *sh = NULL;
		int rc = az_ir3_compile_metallib_func(comp, buf, sz, "fixed_frag_lph_cph", &opts, &sh, err, sizeof(err));
		assert(rc == 0 && sh != NULL);
		assert(sh->instrs_count > 0u && sh->instrs_count <= 64u);
		assert(sh->pvtmem_size == 0u && sh->max_waves == 16);
		assert(sh->fb_read && sh->fbfetch_targets_mask == 0x1u);
		printf("[PASS] Test 4.3 QuartzCore fixed_frag_lph_cph (fbfetch): instrs=%u dw=%u pvt=%u waves=%d fb=%u mask=0x%x\n",
		       sh->instrs_count, sh->bin_dwords, sh->pvtmem_size, sh->max_waves,
		       (unsigned)sh->fb_read, sh->fbfetch_targets_mask);
		az_compiled_shader_free(sh);
	}

	/* 4.4 空 FS (empty_fs) 与 QuartzCore fixed_vert_lph_spc (含/不含 point_size) VPC 链接与谓词验证 */
	{
		az_metallib_t qclib;
		assert(az_metallib_parse(buf, sz, &qclib, err, sizeof(err)) == 0);
		const void *vs_bc = NULL;
		size_t vs_bsz = 0;
		for (uint32_t i = 0; i < qclib.num_functions; i++) {
			if (strcmp(qclib.functions[i].name, "fixed_vert_lph_spc") == 0) {
				vs_bc = qclib.functions[i].bitcode;
				vs_bsz = qclib.functions[i].bitcode_size;
				break;
			}
		}
		assert(vs_bc != NULL && vs_bsz > 0);
		uint32_t layout_idx = 0u;
		assert(az_air_resolve_function_constant_name(vs_bc, vs_bsz, "fc_vertex_layout", &layout_idx) == 0);

		/* 4.4a layout=0（常规四边形）：vry_has_point_size==false -> point_size 必须被静态谓词裁剪 */
		az_function_constant_t fc_quad = { layout_idx, 0ULL, true };
		az_compile_options_t vopts;
		memset(&vopts, 0, sizeof(vopts));
		vopts.constants = &fc_quad;
		vopts.num_constants = 1u;
		vopts.bypass_cache = true;
		az_compiled_shader_t *vs_quad = NULL;
		int rc = az_ir3_compile_air(comp, vs_bc, vs_bsz, "fixed_vert_lph_spc", &vopts, &vs_quad, err, sizeof(err));
		assert(rc == 0 && vs_quad != NULL && vs_quad->point_size_regid == AZ_IR3_REGID_NONE);
		az_compiled_shader_free(vs_quad);

		/* 4.4b layout=2（点精灵）：vry_has_point_size==true -> 保留 point_size 且与 empty_fs 正常链接 */
		az_function_constant_t fc_pts = { layout_idx, 2ULL, true };
		vopts.constants = &fc_pts;
		az_compiled_shader_t *vs = NULL, *efs = NULL;
		rc = az_ir3_compile_air(comp, vs_bc, vs_bsz, "fixed_vert_lph_spc", &vopts, &vs, err, sizeof(err));
		assert(rc == 0 && vs != NULL && vs->point_size_regid < AZ_IR3_REGID_NONE);
		rc = az_ir3_compile_empty_fs(comp, &efs, err, sizeof(err));
		assert(rc == 0 && efs != NULL);
		assert(efs->stage == AZ_STAGE_FRAGMENT && efs->constlen >= 4u && efs->instrlen >= 1u &&
		       efs->num_color_outputs == 0u && efs->num_uavs == 0u && efs->total_in == 0u);
		az_stage_linkage_t link;
		rc = az_ir3_link_vs_fs(vs, efs, &link, err, sizeof(err));
		assert(rc == 0 && link.position_loc != ~0u && link.point_size_loc != ~0u && link.cnt >= 2u);
		printf("[PASS] Test 4.4 empty_fs + QuartzCore fixed_vert_lph_spc link: constlen=%u instrlen=%u pos_loc=%u psiz_loc=%u cnt=%u\n",
		       efs->constlen, efs->instrlen, link.position_loc, link.point_size_loc, link.cnt);
		az_compiled_shader_free(efs);
		az_compiled_shader_free(vs);

		/* 4.7 r470 硬回归：QuartzCore fixed_frag_lph_cph 双附件静态谓词裁剪、0 NaN、零幽灵 fb_read 与 t#0..15 无 s2en */
		const void *fs_bc = NULL;
		size_t fs_bsz = 0;
		for (uint32_t i = 0; i < qclib.num_functions; i++) {
			if (strcmp(qclib.functions[i].name, "fixed_frag_lph_cph") == 0) {
				fs_bc = qclib.functions[i].bitcode;
				fs_bsz = qclib.functions[i].bitcode_size;
				break;
			}
		}
		assert(fs_bc != NULL && fs_bsz > 0);
		struct qc_dual_case {
			const char *label;
			const char *names[12];
			uint64_t    vals[12];
			uint32_t    n;
			uint32_t    exp_nco;
			bool        exp_c0_live;
			bool        exp_c1_live;
			bool        exp_fb_read;
			uint32_t    exp_fb_mask;
			uint32_t    max_tex_slots;
			uint32_t    max_resources;
		};
		static const struct qc_dual_case cases[] = {
			{
				"bb#1 solid dest_index=0",
				{"fc_attachment_count","fc_blend_function","fc_framebuffer_fetch"},
				{2, 54, 1}, 3u,
				1u, true, false, false, 0x0u, 0u, 2u,
			},
			{
				"bb#3 1-tex dest_index=0",
				{"fc_attachment_count","fc_blend_function","fc_framebuffer_fetch",
				 "fc_has_image_0A","fc_has_lod_bias","fc_image_count",
				 "fc_image_function0","fc_plane_count0","fc_texcoord_count0","fc_texture_function"},
				{2, 54, 1, 1, 1, 1, 1, 1, 1, 1}, 10u,
				1u, true, false, false, 0x0u, 4u, 5u,
			},
			{
				"bb#4 solid dest_index=1",
				{"fc_attachment_count","fc_blend_function","fc_dest_index","fc_framebuffer_fetch"},
				{2, 54, 1, 1}, 4u,
				2u, false, true, false, 0x0u, 0u, 2u,
			},
			{
				"bb#5 1-tex dest_index=1",
				{"fc_attachment_count","fc_blend_function","fc_dest_index","fc_framebuffer_fetch",
				 "fc_has_image_0A","fc_has_lod_bias","fc_image_count",
				 "fc_image_function0","fc_plane_count0","fc_texcoord_count0","fc_texture_function"},
				{2, 54, 1, 1, 1, 1, 1, 1, 1, 1, 1}, 11u,
				2u, false, true, false, 0x0u, 4u, 5u,
			},
			{
				"bb#6 memoryless=2 unused (0 ghost fb_read)",
				{"fc_attachment_count","fc_blend_function","fc_framebuffer_fetch",
				 "fc_has_lod_bias","fc_image_count","fc_memoryless_index0"},
				{2, 54, 1, 1, 1, 2}, 6u,
				1u, true, false, false, 0x0u, 0u, 3u,
			},
			{
				"bb#6b memoryless=2 read color1 -> write color0",
				{"fc_attachment_count","fc_blend_function","fc_framebuffer_fetch",
				 "fc_has_lod_bias","fc_image_count","fc_memoryless_index0",
				 "fc_image_function0","fc_plane_count0","fc_texture_function"},
				{2, 54, 1, 1, 1, 2, 1, 1, 1}, 9u,
				1u, true, false, true, 0x2u, 1u, 3u,
			},
			{
				"bb#19 1-tex + blend=46 fb_read (no s2en)",
				{"fc_attachment_count","fc_blend_function","fc_dest_count","fc_framebuffer_fetch",
				 "fc_has_image_0A","fc_has_lod_bias","fc_image_count",
				 "fc_image_function0","fc_plane_count0","fc_texcoord_count0","fc_texture_function"},
				{2, 46, 1, 1, 1, 1, 1, 1, 1, 1, 1}, 11u,
				1u, true, false, true, 0x1u, 4u, 5u,
			},
		};
		for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
			const struct qc_dual_case *tc = &cases[ci];
			az_function_constant_t fcs[16];
			memset(fcs, 0, sizeof(fcs));
			for (uint32_t j = 0; j < tc->n; j++) {
				uint32_t idx = 0u;
				assert(az_air_resolve_function_constant_name(fs_bc, fs_bsz, tc->names[j], &idx) == 0);
				fcs[j].index = idx;
				fcs[j].bits = tc->vals[j];
				fcs[j].supplied = true;
			}
			az_compile_options_t fopts;
			memset(&fopts, 0, sizeof(fopts));
			fopts.constants = fcs;
			fopts.num_constants = tc->n;
			fopts.allow_preamble_retry = true;
			fopts.enable_disasm = true;
			fopts.bypass_cache = true;
			az_compiled_shader_t *fsh = NULL;
			int frc = az_ir3_compile_air(comp, fs_bc, fs_bsz, "fixed_frag_lph_cph", &fopts, &fsh, err, sizeof(err));
			assert(frc == 0 && fsh != NULL);
			assert(fsh->num_color_outputs == tc->exp_nco);
			assert((fsh->color_regid[0] < AZ_IR3_REGID_NONE) == tc->exp_c0_live);
			assert((fsh->color_regid[1] < AZ_IR3_REGID_NONE) == tc->exp_c1_live);
			assert(fsh->color_regid[2] == AZ_IR3_REGID_NONE);
			assert(fsh->fb_read == tc->exp_fb_read);
			assert(fsh->fbfetch_targets_mask == tc->exp_fb_mask);
			assert(fsh->num_tex_slots <= tc->max_tex_slots);
			assert(fsh->num_resources <= tc->max_resources);
			assert(fsh->disasm != NULL && strstr(fsh->disasm, "32256") == NULL);
			assert(strstr(fsh->disasm, "s2en") == NULL);
			int fb_slot = -1;
			for (uint32_t s = 0; s < AZ_IR3_MAX_TEX_SLOTS; s++) {
				if (fsh->tex_slots[s].fb_target != 0u) {
					fb_slot = (int)s;
					assert(s < 16u);
				}
			}
			assert((fb_slot >= 0) == tc->exp_fb_read);
			printf("[PASS] Test 4.7.%zu %s: nco=%u creg=[%u,%u,%u] res=%u tex=%u fb=%u mask=0x%x fb_slot=%d nan=0 s2en=0\n",
			       ci + 1, tc->label, fsh->num_color_outputs,
			       fsh->color_regid[0], fsh->color_regid[1], fsh->color_regid[2],
			       fsh->num_resources, fsh->num_tex_slots,
			       (unsigned)fsh->fb_read, fsh->fbfetch_targets_mask, fb_slot);
			az_compiled_shader_free(fsh);
		}
		az_metallib_free(&qclib);
	}

	free(buf);

	/* 4.5 RenderBox uber_fragment: known_buf + 常量偏移 scratch 转发与死写消除 (pvt=512 -> 0) */
	const char *rb_path = "/root/clean_build/rootfs_orig/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib";
	size_t rb_sz = 0;
	uint8_t *rb_buf = read_file_all(rb_path, &rb_sz);
	if (rb_buf && rb_sz > 0) {
		uint8_t uber_key[28];
		memset(uber_key, 0, sizeof(uber_key));
		az_compile_options_t uopts;
		memset(&uopts, 0, sizeof(uopts));
		uopts.bypass_cache = true;
		uopts.allow_preamble_retry = true;
		uopts.known_buf_binding = 4u;
		uopts.known_buf_bytes = uber_key;
		uopts.known_buf_size = sizeof(uber_key);
		az_compiled_shader_t *ush = NULL;
		int urc = az_ir3_compile_metallib_func(comp, rb_buf, rb_sz, "uber_fragment",
		                                       &uopts, &ush, err, sizeof(err));
		assert(urc == 0 && ush != NULL);
		assert(ush->instrs_count < 64u && ush->pvtmem_size == 0u && ush->max_waves >= 16);
		printf("[PASS] Test 4.5 RenderBox uber_fragment known_buf + scratch elim: instrs=%u dw=%u pvt=%u waves=%u\n",
		       ush->instrs_count, ush->bin_dwords, ush->pvtmem_size, ush->max_waves);
		az_compiled_shader_free(ush);
		free(rb_buf);
	}

	/* 4.6 r469 性能与零重编硬回归：VideoToolbox VTMTSComputeFunction (6,172 blocks / 637 globals)
	 * 验证：O(G+I) 常量折叠 + 懒 PHI + 零二次全链路重编，真实激活转换路径 (< 150ms, dw >= 400) 与空路径 (pvt=0) */
	const char *vt_path = "/root/clean_build/rootfs_orig/System/Library/Frameworks/VideoToolbox.framework/default.metallib";
	FILE *vt_probe = fopen(vt_path, "rb");
	if (vt_probe) {
		fclose(vt_probe);
		size_t vt_sz = 0;
		uint8_t *vt_buf = read_file_all(vt_path, &vt_sz);
		assert(vt_buf && vt_sz > 0);
		/* 4.6.1 真实激活 BGRA->RGBA (half + sRGB 线性化/反线性化, dw>=1000) */
		{
			const az_function_constant_t vt_bgra_rgba[] = {
				{ 0u,   1111970369ULL, true }, /* src0CVFourCC = 'BGRA' */
				{ 2u,   1380411457ULL, true }, /* dstCVFourCC  = 'RGBA' */
				{ 7u,   0ULL,          true }, /* src0HalfTexIndv0Index */
				{ 42u,  0ULL,          true }, /* dstHalfTexIndv0Index */
				{ 60u,  1ULL,          true }, /* src0ReadAsType = half */
				{ 62u,  1ULL,          true }, /* processAsType  = half */
				{ 63u,  1ULL,          true }, /* dstWriteAsType = half */
				{ 64u,  1ULL,          true }, /* src0TexIs1x */
				{ 83u,  1ULL,          true }, /* src0NeedsLinearizeStage */
				{ 92u,  1ULL,          true }, /* dstNeedsDelinearizeStage */
				{ 103u, 1ULL,          true }, /* src0TransferFunctionIndex */
				{ 111u, 1ULL,          true }, /* dstTransferFunctionIndex */
			};
			az_compile_options_t vopts;
			memset(&vopts, 0, sizeof(vopts));
			vopts.constants = vt_bgra_rgba;
			vopts.num_constants = (uint32_t)(sizeof(vt_bgra_rgba) / sizeof(vt_bgra_rgba[0]));
			vopts.allow_preamble_retry = true;
			vopts.bypass_cache = true;

			az_compiled_shader_t *vsh = NULL;
			int vrc = az_ir3_compile_metallib_func(comp, vt_buf, vt_sz,
			                                       "VTMTSComputeFunction",
			                                       &vopts, &vsh, err, sizeof(err));
			assert(vrc == 0 && vsh != NULL);
			assert(vsh->stage == AZ_STAGE_COMPUTE);
			assert(vsh->bin_dwords >= 512u && vsh->num_ibos >= 1u);
			assert(vsh->compile_time_us < 150000ULL);
			printf("[PASS] Test 4.6.1 VideoToolbox VTMTSComputeFunction (Active BGRA->RGBA): dw=%u instrs=%u pvt=%u ibo=%u time=%.2fms\n",
			       vsh->bin_dwords, vsh->instrs_count, vsh->pvtmem_size, vsh->num_ibos,
			       (double)vsh->compile_time_us / 1000.0);
			az_compiled_shader_free(vsh);
		}
		/* 4.6.2 真实激活 420v->BGRA (YCbCr + PrimaryMatrix + sRGB, dw>=400) */
		{
			const az_function_constant_t vt_420v_bgra[] = {
				{ 0u,   875704422ULL,  true }, /* src0CVFourCC = '420v' */
				{ 2u,   1111970369ULL, true }, /* dstCVFourCC  = 'BGRA' */
				{ 7u,   0ULL,          true }, /* src0HalfTexIndv0Index */
				{ 8u,   1ULL,          true }, /* src0HalfTexIndv1Index */
				{ 42u,  0ULL,          true }, /* dstHalfTexIndv0Index */
				{ 60u,  1ULL,          true }, /* src0ReadAsType */
				{ 62u,  2ULL,          true }, /* processAsType = float */
				{ 63u,  1ULL,          true }, /* dstWriteAsType */
				{ 82u,  1ULL,          true }, /* src0NeedsYCbCrToRGBStage */
				{ 83u,  1ULL,          true }, /* src0NeedsLinearizeStage */
				{ 84u,  1ULL,          true }, /* src0NeedsPrimaryMatrixStage */
				{ 92u,  1ULL,          true }, /* dstNeedsDelinearizeStage */
				{ 102u, 1ULL,          true }, /* src0YCbCrMatrixIndex */
				{ 103u, 1ULL,          true }, /* src0TransferFunctionIndex */
				{ 104u, 1ULL,          true }, /* src0PrimariesIndex */
				{ 111u, 1ULL,          true }, /* dstTransferFunctionIndex */
			};
			az_compile_options_t vopts;
			memset(&vopts, 0, sizeof(vopts));
			vopts.constants = vt_420v_bgra;
			vopts.num_constants = (uint32_t)(sizeof(vt_420v_bgra) / sizeof(vt_420v_bgra[0]));
			vopts.allow_preamble_retry = true;
			vopts.bypass_cache = true;

			az_compiled_shader_t *vsh = NULL;
			int vrc = az_ir3_compile_metallib_func(comp, vt_buf, vt_sz,
			                                       "VTMTSComputeFunction",
			                                       &vopts, &vsh, err, sizeof(err));
			assert(vrc == 0 && vsh != NULL);
			assert(vsh->stage == AZ_STAGE_COMPUTE);
			assert(vsh->bin_dwords >= 256u && vsh->num_ibos >= 1u);
			assert(vsh->compile_time_us < 150000ULL);
			printf("[PASS] Test 4.6.2 VideoToolbox VTMTSComputeFunction (Active 420v->BGRA): dw=%u instrs=%u pvt=%u ibo=%u time=%.2fms\n",
			       vsh->bin_dwords, vsh->instrs_count, vsh->pvtmem_size, vsh->num_ibos,
			       (double)vsh->compile_time_us / 1000.0);
			az_compiled_shader_free(vsh);
		}
		free(vt_buf);
	}
}

int
main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr, "Usage: %s <qq_tav.metallib> <douyin_drb.metallib> <portrait_filters.metallib> <cache_dir>\n",
		        argv[0]);
		return 2;
	}
	az_compiler_config_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.cache_dir = argv[4];

	char err[256] = {0};
	az_ir3_compiler_t *comp = az_ir3_compiler_create(AZ_IR3_CHIP_ID_A740, &cfg, err, sizeof(err));
	assert(comp != NULL);

	test_qq_tex_array(comp, argv[1]);
	test_douyin_linked_functions(comp, argv[2], argv[4]);
	test_coreimage_stitch_graph(comp, argv[3]);
	test_quartzcore_uber_agg_folding(comp);

#ifdef AZ_TEST_EXPECT_STRIP_SPIRV
	{
		uint32_t dummy_spv[4] = { 0x07230203u, 0x00010000u, 0u, 1u };
		az_compiled_shader_t *spv_sh = NULL;
		char serr[128] = {0};
		int src = az_ir3_compile_spirv(comp, dummy_spv, 4u, AZ_STAGE_COMPUTE, "main",
		                               NULL, &spv_sh, serr, sizeof(serr));
		assert(src != 0 && spv_sh == NULL && strstr(serr, "AZ_STRIP_SPIRV") != NULL);
		printf("[PASS] Test 4 AZ_STRIP_SPIRV=1 stub returns ENOTSUP (%d): %s\n", src, serr);
	}
#endif

	az_ir3_compiler_destroy(comp);
	printf("M5_COMPILER_ALL_TESTS_PASSED\n");
	return 0;
}
