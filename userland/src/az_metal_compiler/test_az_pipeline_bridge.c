/*
 * AdrenoZero-Metal Group 2 管线桥接宿主机端到端单测 (test_az_pipeline_bridge.c)
 * 验证：真实 iOS 16.5 .metallib -> az_lib_* -> az_func_* -> az_render_pso_* / az_compute_pso_*
 *       -> 前端反射 az_shader_reflection_t + 后端只读查询 az_*_pso_get_ir3 + 磁盘缓存命中 + 0 泄漏销毁。
 */
#define _POSIX_C_SOURCE 200809L
#include "az_pipeline_bridge.h"

#include <assert.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- 宿主机最小设备桩（精确模拟 az_metal_backend/az_core_mem.c 托管行为） --- */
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
	assert(f != NULL);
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

static int
verify_seed_corpus(const char *seed_dir, int nfiles, char **files)
{
	struct az_dev dev_ro;
	memset(&dev_ro, 0, sizeof(dev_ro));
	snprintf(dev_ro.ro_dir, sizeof(dev_ro.ro_dir), "%s", seed_dir);

	/* 独立参考编译器：关闭缓存用于对比 exact_bin=1 */
	az_compiler_config_t ref_cfg;
	memset(&ref_cfg, 0, sizeof(ref_cfg));
	char err[256] = {0};
	az_ir3_compiler_t *ref_comp = az_ir3_compiler_create(AZ_IR3_CHIP_ID_A740, &ref_cfg, err, sizeof(err));
	assert(ref_comp != NULL);

	uint32_t total_ok = 0u, total_hits = 0u, total_exact = 0u, total_exact_checked = 0u;
	uint64_t total_hit_us = 0ULL;
	az_func_t *global_anchor_vs = NULL;

	for (int fi = 0; fi < nfiles; fi++) {
		size_t sz = 0u;
		void *bytes = read_file_all(files[fi], &sz);
		az_lib_t *lib = az_lib_open_metallib(&dev_ro, bytes, sz);
		free(bytes);
		assert(lib != NULL);

		uint32_t n = az_lib_function_count(lib);
		/* 找库中第一个可用 0-IBO VS（用来给独立 FS 凑 Render PSO；若纯 FS 库则借用全局锚点 VS） */
		az_func_t *anchor_vs = NULL;
		for (uint32_t i = 0u; i < n && !anchor_vs; i++) {
			if (az_lib_function_type(lib, i) != 1u)
				continue;
			const char *nm = az_lib_function_name(lib, i);
			az_func_t *cand = az_func_create(lib, nm, NULL, 0u, false);
			if (!cand)
				continue;
			az_render_pso_desc_t d;
			memset(&d, 0, sizeof(d));
			d.vertex_fn = cand;
			az_render_pso_t *p = az_render_pso_create(&dev_ro, &d);
			if (p) {
				const az_compiled_shader_t *vs = NULL;
				if (az_render_pso_get_ir3(p, &vs, NULL, NULL, NULL) && vs && vs->num_ibos == 0u) {
					anchor_vs = cand;
					az_func_retain(anchor_vs);
					if (!global_anchor_vs) {
						global_anchor_vs = cand;
						az_func_retain(global_anchor_vs);
					}
				}
				az_render_pso_release(p);
			}
			az_func_release(cand);
		}
		az_func_t *use_vs = anchor_vs ? anchor_vs : global_anchor_vs;

		for (uint32_t i = 0u; i < n; i++) {
			uint32_t ftype = az_lib_function_type(lib, i);
			if (ftype != 1u && ftype != 2u && ftype != 3u)
				continue;
			const char *nm = az_lib_function_name(lib, i);

			for (int mode = 0; mode < 2; mode++) {
				bool zero_rest = (mode == 1);
				az_func_t *fn = az_func_create(lib, nm, NULL, 0u, zero_rest);
				if (!fn)
					continue;
				const az_compiled_shader_t *sh = NULL;
				az_render_pso_t *rpso = NULL;
				az_compute_pso_t *cpso = NULL;

				if (ftype == 1u) {
					az_render_pso_desc_t d;
					memset(&d, 0, sizeof(d));
					d.vertex_fn = fn;
					rpso = az_render_pso_create(&dev_ro, &d);
					if (rpso)
						az_render_pso_get_ir3(rpso, &sh, NULL, NULL, NULL);
				} else if (ftype == 2u) {
					if (!use_vs) {
						az_func_release(fn);
						break;
					}
					az_render_pso_desc_t d;
					memset(&d, 0, sizeof(d));
					d.vertex_fn = use_vs;
					d.fragment_fn = fn;
					rpso = az_render_pso_create(&dev_ro, &d);
					if (rpso)
						az_render_pso_get_ir3(rpso, NULL, &sh, NULL, NULL);
				} else {
					az_compute_pso_desc_t d;
					memset(&d, 0, sizeof(d));
					d.compute_fn = fn;
					cpso = az_compute_pso_create(&dev_ro, &d);
					if (cpso)
						az_compute_pso_get_ir3(cpso, &sh, NULL);
				}

				if (sh) {
					total_ok++;
					if (sh->from_cache) {
						total_hits++;
						total_hit_us += sh->compile_time_us;
					}
					/* 每库至少校验前 3 个着色器 + 每 16 个抽检 1 个与无缓存实时编译逐字节 exact_bin=1 */
					if (i < 3u || (total_ok % 16u) == 0u) {
						size_t bc_sz = 0u;
						const void *bc = az_func_bitcode(fn, &bc_sz);
						az_function_constant_t *fc_arr = NULL;
						uint32_t fc_cnt = 0u;
						if (zero_rest) {
							char qerr[128] = {0};
							(void)az_air_query_function_constants(bc, bc_sz, &fc_arr, &fc_cnt, qerr, sizeof(qerr));
							for (uint32_t k = 0u; k < fc_cnt; k++) {
								fc_arr[k].bits = 0ULL;
								fc_arr[k].supplied = true;
							}
						}
						az_compile_options_t ropts;
						memset(&ropts, 0, sizeof(ropts));
						ropts.constants = fc_arr;
						ropts.num_constants = fc_cnt;
						ropts.allow_preamble_retry = true;
						ropts.bypass_cache = true;
						az_compiled_shader_t *ref_sh = NULL;
						int rc = az_ir3_compile_air(ref_comp, bc, bc_sz, NULL, &ropts, &ref_sh, err, sizeof(err));
						free(fc_arr);
						assert(rc == 0 && ref_sh != NULL);
						total_exact_checked++;
						bool exact = (ref_sh->bin_bytes == sh->bin_bytes &&
						              ref_sh->bin_dwords == sh->bin_dwords &&
						              memcmp(ref_sh->bin, sh->bin, sh->bin_bytes) == 0 &&
						              ref_sh->max_reg == sh->max_reg &&
						              ref_sh->constlen == sh->constlen &&
						              ref_sh->num_resources == sh->num_resources);
						if (exact)
							total_exact++;
						else
							fprintf(stderr, "MISMATCH: %s::%s (mode=%d)\n", files[fi], nm, mode);
						az_compiled_shader_free(ref_sh);
					}
					az_render_pso_release(rpso);
					az_compute_pso_release(cpso);
					az_func_release(fn);
					break; /* 命中默认或 zero_rest 即计入该入口函数 */
				}
				az_func_release(fn);
			}
		}

		az_func_release(anchor_vs);
		az_lib_release(lib);
	}

	az_func_release(global_anchor_vs);
	az_ir3_compiler_destroy(ref_comp);
	if (dev_ro.compiler && dev_ro.compiler_dtor)
		dev_ro.compiler_dtor(dev_ro.compiler);

	double avg_us = total_hits ? (double)total_hit_us / (double)total_hits : 0.0;
	printf("SEED_BRIDGE_VERIFY: files=%d compiled=%u from_cache=%u (%.2f%%) exact_bin=%u/%u avg_hit_us=%.1f\n",
	       nfiles, total_ok, total_hits,
	       total_ok ? (100.0 * (double)total_hits / (double)total_ok) : 0.0,
	       total_exact, total_exact_checked, avg_us);
	if (total_ok == 0u || total_hits != total_ok || total_exact != total_exact_checked)
		return 1;
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc >= 4 && strcmp(argv[1], "--verify-seed") == 0)
		return verify_seed_corpus(argv[2], argc - 3, argv + 3);

	if (argc < 4) {
		fprintf(stderr, "Usage: %s <gfx.metallib> <compute.metallib> <cache_dir>\n"
		                "       %s --verify-seed <seed_dir> <metallib1> [metallib2 ...]\n",
		        argv[0], argv[0]);
		return 2;
	}
	const char *gfx_path = argv[1];
	const char *cs_path = argv[2];
	const char *cache_dir = argv[3];

	struct az_dev dev;
	memset(&dev, 0, sizeof(dev));
	snprintf(dev.rw_dir, sizeof(dev.rw_dir), "%s", cache_dir);

	/* 1. Graphics .metallib -> Library -> Functions -> Render PSO -> Reflection + IR3 Getter */
	size_t gfx_sz = 0;
	void *gfx_bytes = read_file_all(gfx_path, &gfx_sz);
	az_lib_t *gfx_lib = az_lib_open_metallib(&dev, gfx_bytes, gfx_sz);
	free(gfx_bytes); /* 验证 lib 已深拷贝，释放原 buffer 后完全安全 */
	assert(gfx_lib != NULL);
	assert(az_lib_function_count(gfx_lib) == 274u);

	az_func_t *vs_fn = az_func_create(gfx_lib, "clearVertex", NULL, 0u, false);
	az_func_t *fs_fn = az_func_create(gfx_lib, "clearFragment01", NULL, 0u, false);
	assert(vs_fn != NULL && fs_fn != NULL);
	assert(az_func_type(vs_fn) == 1u); /* MTLFunctionTypeVertex */
	assert(az_func_type(fs_fn) == 2u); /* MTLFunctionTypeFragment */
	assert(strcmp(az_func_name(vs_fn), "clearVertex") == 0);
	size_t bc_sz = 0;
	assert(az_func_bitcode(vs_fn, &bc_sz) != NULL && bc_sz > 0u);

	az_render_pso_desc_t rdesc;
	memset(&rdesc, 0, sizeof(rdesc));
	rdesc.vertex_fn = vs_fn;
	rdesc.fragment_fn = fs_fn;
	rdesc.colors[0].pixel_format = 80u; /* BGRA8Unorm */
	rdesc.colors[0].write_mask = 0xfu;
	rdesc.sample_count = 1u;
	rdesc.rasterization_enabled = 1u;
	rdesc.label = "clear_pso";

	az_render_pso_t *rpso = az_render_pso_create(&dev, &rdesc);
	assert(rpso != NULL);
	assert(dev.compiler != NULL); /* 验证懒初始化并自动托管到 dev */

	const az_compiled_shader_t *ir3_vs = NULL, *ir3_fs = NULL;
	const az_stage_linkage_t *link = NULL;
	const az_render_pso_desc_t *saved_rdesc = NULL;
	assert(az_render_pso_get_ir3(rpso, &ir3_vs, &ir3_fs, &link, &saved_rdesc));
	assert(ir3_vs != NULL && ir3_vs->bin_dwords > 0u && ir3_vs->gpu_gen == 7u);
	assert(ir3_fs != NULL && ir3_fs->bin_dwords > 0u && ir3_fs->gpu_gen == 7u);
	assert(link != NULL && link->cnt >= 1u);
	assert(saved_rdesc != NULL && strcmp(saved_rdesc->label, "clear_pso") == 0);

	az_shader_reflection_t vref, fref;
	az_render_pso_reflection(rpso, AZ_BIND_STAGE_VERTEX, &vref);
	az_render_pso_reflection(rpso, AZ_BIND_STAGE_FRAGMENT, &fref);
	assert(vref.resource_count == 1u && vref.resources[0].metal_index == 14u);
	assert(fref.resource_count == 1u && fref.resources[0].metal_index == 14u);

	/* 二次创建验证磁盘缓存命中 */
	az_render_pso_t *rpso2 = az_render_pso_create(&dev, &rdesc);
	assert(rpso2 != NULL);
	const az_compiled_shader_t *ir3_vs2 = NULL, *ir3_fs2 = NULL;
	assert(az_render_pso_get_ir3(rpso2, &ir3_vs2, &ir3_fs2, NULL, NULL));
	assert(ir3_vs2->from_cache && ir3_fs2->from_cache);
	assert(ir3_vs2->bin_bytes == ir3_vs->bin_bytes &&
	       memcmp(ir3_vs2->bin, ir3_vs->bin, ir3_vs->bin_bytes) == 0);

	/* 1b. 验证 fragmentFunction == NULL（深度/模板纯写管线）自动挂载合法 A740 empty_fs + 完整 VPC 链接 */
	az_render_pso_desc_t nilfs_desc;
	memset(&nilfs_desc, 0, sizeof(nilfs_desc));
	nilfs_desc.vertex_fn = vs_fn;
	nilfs_desc.fragment_fn = NULL;
	nilfs_desc.depth_format = 252u; /* Depth32Float */
	nilfs_desc.sample_count = 1u;
	nilfs_desc.rasterization_enabled = 1u;
	nilfs_desc.label = "depth_only_nilfs_pso";

	az_render_pso_t *rpso_nilfs = az_render_pso_create(&dev, &nilfs_desc);
	assert(rpso_nilfs != NULL);
	const az_compiled_shader_t *n_vs = NULL, *n_fs = NULL;
	const az_stage_linkage_t *n_link = NULL;
	const az_render_pso_desc_t *n_desc = NULL;
	assert(az_render_pso_get_ir3(rpso_nilfs, &n_vs, &n_fs, &n_link, &n_desc));
	assert(n_vs != NULL && n_fs != NULL && n_link != NULL && n_desc != NULL);
	assert(n_desc->fragment_fn == NULL);
	assert(n_fs->stage == AZ_STAGE_FRAGMENT && n_fs->constlen >= 4u && n_fs->instrlen >= 1u && n_fs->bin_dwords > 0u);
	assert(n_fs->num_color_outputs == 0u && n_fs->num_uavs == 0u && n_fs->total_in == 0u && !n_fs->has_kill && !n_fs->writes_pos);
	assert(n_link->cnt >= 1u && n_link->max_loc >= 4u);
	az_shader_reflection_t n_fref;
	az_render_pso_reflection(rpso_nilfs, AZ_BIND_STAGE_FRAGMENT, &n_fref);
	assert(n_fref.resource_count == 0u);

	/* 二次创建 fragment_fn == NULL 验证 empty_fs 内存缓存快速复用与字节完全一致 */
	az_render_pso_t *rpso_nilfs2 = az_render_pso_create(&dev, &nilfs_desc);
	assert(rpso_nilfs2 != NULL);
	const az_compiled_shader_t *n_fs2 = NULL;
	assert(az_render_pso_get_ir3(rpso_nilfs2, NULL, &n_fs2, NULL, NULL));
	assert(n_fs2 != NULL && n_fs2->from_cache && n_fs2->bin_bytes == n_fs->bin_bytes &&
	       memcmp(n_fs2->bin, n_fs->bin, n_fs->bin_bytes) == 0);
	az_render_pso_release(rpso_nilfs2);
	az_render_pso_release(rpso_nilfs);

	/* 2. Compute .metallib -> Library -> Function (含 zero_missing_consts) -> Compute PSO */
	size_t cs_sz = 0;
	void *cs_bytes = read_file_all(cs_path, &cs_sz);
	az_lib_t *cs_lib = az_lib_open_metallib(&dev, cs_bytes, cs_sz);
	free(cs_bytes);
	assert(cs_lib != NULL);
	assert(az_lib_function_count(cs_lib) == 36u);

	az_func_t *cs_fn = az_func_create(cs_lib, "MetalFaceMask_InitMinMax", NULL, 0u, true);
	assert(cs_fn != NULL && az_func_type(cs_fn) == 3u); /* MTLFunctionTypeKernel */

	/* 3. 验证裸 AIR bitcode 打开通路 az_lib_open_air */
	size_t raw_bc_sz = 0;
	const void *raw_bc = az_func_bitcode(cs_fn, &raw_bc_sz);
	az_lib_t *raw_lib = az_lib_open_air(&dev, raw_bc, raw_bc_sz);
	assert(raw_lib != NULL && az_lib_function_count(raw_lib) == 1u);
	az_func_t *raw_fn = az_func_create(raw_lib, NULL, NULL, 0u, false);
	assert(raw_fn != NULL);

	az_compute_pso_desc_t cdesc;
	memset(&cdesc, 0, sizeof(cdesc));
	cdesc.compute_fn = cs_fn;
	cdesc.label = "init_minmax_pso";

	az_compute_pso_t *cpso = az_compute_pso_create(&dev, &cdesc);
	assert(cpso != NULL);
	assert(az_compute_pso_simd_width(cpso) >= 64u);
	assert(az_compute_pso_max_threads(cpso) >= 64u && az_compute_pso_max_threads(cpso) <= 1024u);

	const az_compiled_shader_t *ir3_cs = NULL;
	const az_compute_pso_desc_t *saved_cdesc = NULL;
	assert(az_compute_pso_get_ir3(cpso, &ir3_cs, &saved_cdesc));
	assert(ir3_cs != NULL && ir3_cs->bin_dwords > 0u && ir3_cs->num_ssbos == 1u);
	assert(saved_cdesc != NULL && strcmp(saved_cdesc->label, "init_minmax_pso") == 0);

	az_shader_reflection_t cref;
	az_compute_pso_reflection(cpso, &cref);
	assert(cref.resource_count == 1u && cref.resources[0].kind == AZ_REFLECT_DEVICE_BUFFER);
	assert(cref.resources[0].access == 1u); /* RW */

	/* 用裸 AIR 函数也编一个 Compute PSO 验证全链路 */
	cdesc.compute_fn = raw_fn;
	az_compute_pso_t *cpso_raw = az_compute_pso_create(&dev, &cdesc);
	assert(cpso_raw != NULL);

	uint32_t out_vs_dw = ir3_vs->bin_dwords;
	uint32_t out_fs_dw = ir3_fs->bin_dwords;
	uint32_t out_link_cnt = link->cnt;
	uint32_t out_cs_dw = ir3_cs->bin_dwords;
	uint32_t out_simd = az_compute_pso_simd_width(cpso);
	uint32_t out_max_t = az_compute_pso_max_threads(cpso);

	/* 3b. 验证 Uber Fragment Shader 运行期零阻塞异步特化 (QuartzCore fixed_frag_lph_cpf) */
	{
		const char *qc_path = "/root/clean_build/rootfs_orig/System/Library/Frameworks/QuartzCore.framework/default.metallib";
		size_t qsz = 0u;
		void *qbytes = read_file_all(qc_path, &qsz);
		if (qbytes && qsz > 0u) {
			az_lib_t *qlib = az_lib_open_metallib(&dev, qbytes, qsz);
			free(qbytes);
			assert(qlib != NULL);
			az_func_const_t fc_gen;
			memset(&fc_gen, 0, sizeof(fc_gen));
			fc_gen.index = 0u;
			fc_gen.data_type = 53u;
			fc_gen.bytes[0] = 1u;
			fc_gen.byte_len = 1u;
			az_func_t *qvs = az_func_create(qlib, "fixed_vert_lph_spc", NULL, 0u, true);
			az_func_t *qfs = az_func_create(qlib, "fixed_frag_lph_cpf", &fc_gen, 1u, true);
			assert(qvs && qfs);
			az_render_pso_desc_t qd;
			memset(&qd, 0, sizeof(qd));
			qd.vertex_fn = qvs;
			qd.fragment_fn = qfs;
			az_render_pso_t *qpso = az_render_pso_create(&dev, &qd);
			assert(qpso != NULL);

			uint32_t spec_slot = 99u, spec_sz = 0u;
			assert(az_render_pso_spec_binding(qpso, &spec_slot, &spec_sz));
			assert(spec_slot == 0u && spec_sz == 52u);

			const az_compiled_shader_t *base_fs = NULL, *cur_fs = NULL;
			const az_stage_linkage_t *cur_link = NULL;
			assert(az_render_pso_get_ir3(qpso, NULL, &base_fs, NULL, NULL));
			assert(base_fs && base_fs->instrs_count >= 5000u);
			assert(base_fs->spec_buf_slot == 0 && base_fs->spec_buf_size == 52u);
			/* 验真 NIR 自动掩码已自动剔除 FragmentShaderConfig 全部 9B 结构体末尾 Padding ([13..15], [29..31], [49..51]) */
			static const uint32_t qc_pad_offs[9] = { 13u, 14u, 15u, 29u, 30u, 31u, 49u, 50u, 51u };
			for (size_t p = 0u; p < 9u; p++) {
				uint32_t b = qc_pad_offs[p];
				assert((base_fs->spec_byte_mask[b >> 3] & (1u << (b & 7u))) == 0u);
			}

			uint8_t cfg[52];
			memset(cfg, 0, sizeof(cfg));
			cfg[0] = 1u;
			cfg[34] = 54u;
			cfg[36] = 1u;
			cfg[38] = 1u;
			/* 首次入队即在 9B Padding 填入非零栈垃圾 */
			for (size_t p = 0u; p < 9u; p++)
				cfg[qc_pad_offs[p]] = (uint8_t)(0xA0u + p);

			assert(az_render_pso_get_ir3_specialized(qpso, cfg, sizeof(cfg), NULL, &cur_fs, &cur_link, NULL));
			/* 后台特化正在编译期间，验证主线程对已缓存 PSO 的重建完全零锁阻塞 (< 20 ms) */
			{
				struct timespec t0, t1;
				clock_gettime(CLOCK_MONOTONIC, &t0);
				az_render_pso_t *fast_pso = az_render_pso_create(&dev, &rdesc);
				clock_gettime(CLOCK_MONOTONIC, &t1);
				assert(fast_pso != NULL);
				double fast_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
				                 (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
				assert(fast_ms < 20.0);
				az_render_pso_release(fast_pso);
			}
			for (int t = 0; t < 600 && cur_fs == base_fs; t++) {
				struct timespec ts = { 0, 5000000L };
				nanosleep(&ts, NULL);
				assert(az_render_pso_get_ir3_specialized(qpso, cfg, sizeof(cfg), NULL, &cur_fs, &cur_link, NULL));
			}
			assert(cur_fs != base_fs && cur_fs->instrs_count <= 48u &&
			       !cur_fs->fb_read && cur_fs->pvtmem_size == 0u && cur_link != NULL);

			/* 连续 8 次往全部未读 Padding/非 mask 字节填入不同伪随机垃圾，强断言 8/8 100% 槽位复用命中同一特化指针 */
			for (uint32_t trial = 1u; trial <= 8u; trial++) {
				uint8_t dirty_cfg[52];
				memcpy(dirty_cfg, cfg, sizeof(cfg));
				for (uint32_t b = 0u; b < 52u; b++) {
					if ((base_fs->spec_byte_mask[b >> 3] & (1u << (b & 7u))) == 0u)
						dirty_cfg[b] = (uint8_t)((trial * 37u + b * 13u) & 0xffu);
				}
				const az_compiled_shader_t *hit_fs = NULL;
				const az_stage_linkage_t *hit_link = NULL;
				assert(az_render_pso_get_ir3_specialized(qpso, dirty_cfg, sizeof(dirty_cfg),
				                                         NULL, &hit_fs, &hit_link, NULL));
				assert(hit_fs == cur_fs && hit_link == cur_link);
			}
			az_render_pso_release(qpso);
			az_func_release(qfs);
			az_func_release(qvs);
			az_lib_release(qlib);
		}
	}

	/* 3c. 验证 RenderBox uber_fragment (CB[4], 28B) NIR 掩码自动剔除 offset 22..23 动态指针偏移并 100% 复用槽位 */
	{
		const char *rb_path = "/root/clean_build/rootfs_orig/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib";
		size_t rbsz = 0u;
		void *rbbytes = read_file_all(rb_path, &rbsz);
		if (rbbytes && rbsz > 0u) {
			az_lib_t *rblib = az_lib_open_metallib(&dev, rbbytes, rbsz);
			free(rbbytes);
			assert(rblib != NULL);
			az_func_t *rbvs = az_func_create(rblib, "uber_vertex", NULL, 0u, true);
			az_func_t *rbfs = az_func_create(rblib, "uber_fragment", NULL, 0u, true);
			assert(rbvs && rbfs);
			az_render_pso_desc_t rbd;
			memset(&rbd, 0, sizeof(rbd));
			rbd.vertex_fn = rbvs;
			rbd.fragment_fn = rbfs;
			az_render_pso_t *rbpso = az_render_pso_create(&dev, &rbd);
			assert(rbpso != NULL);

			uint32_t spec_slot = 99u, spec_sz = 0u;
			assert(az_render_pso_spec_binding(rbpso, &spec_slot, &spec_sz));
			assert(spec_slot == 4u && spec_sz == 28u);

			const az_compiled_shader_t *base_fs = NULL, *cur_fs = NULL;
			const az_stage_linkage_t *cur_link = NULL;
			assert(az_render_pso_get_ir3(rbpso, NULL, &base_fs, NULL, NULL));
			assert(base_fs && base_fs->bin_dwords >= 8000u);
			assert(base_fs->spec_buf_slot == 4 && base_fs->spec_buf_size == 28u);
			/* 强断言：offset 22..23 (load_ssbo 动态字节偏移) 与未读 12..13/26..27 均已被 NIR 自动清零 */
			assert((base_fs->spec_byte_mask[22 >> 3] & (1u << (22 & 7u))) == 0u);
			assert((base_fs->spec_byte_mask[23 >> 3] & (1u << (23 & 7u))) == 0u);
			assert((base_fs->spec_byte_mask[12 >> 3] & (1u << (12 & 7u))) == 0u);
			assert((base_fs->spec_byte_mask[13 >> 3] & (1u << (13 & 7u))) == 0u);
			/* 强断言：shape/fill 控制流开关 (offset 16..19) 仍在掩码中 */
			assert((base_fs->spec_byte_mask[16 >> 3] & (1u << (16 & 7u))) != 0u);
			assert((base_fs->spec_byte_mask[18 >> 3] & (1u << (18 & 7u))) != 0u);

			uint8_t ucfg[28];
			memset(ucfg, 0, sizeof(ucfg));
			ucfg[16] = 2u; /* shape kind = 2 (solid rect) */
			ucfg[18] = 1u; /* fill kind = 1 (gradient/image, 读取 offset 22..23 动态 SSBO 偏移) */
			ucfg[22] = 0x10u;
			ucfg[23] = 0x00u;

			assert(az_render_pso_get_ir3_specialized(rbpso, ucfg, sizeof(ucfg), NULL, &cur_fs, &cur_link, NULL));
			for (int t = 0; t < 600 && cur_fs == base_fs; t++) {
				struct timespec ts = { 0, 5000000L };
				nanosleep(&ts, NULL);
				assert(az_render_pso_get_ir3_specialized(rbpso, ucfg, sizeof(ucfg), NULL, &cur_fs, &cur_link, NULL));
			}
			assert(cur_fs != base_fs && cur_fs->instrs_count <= 64u &&
			       cur_fs->pvtmem_size == 0u && cur_fs->max_waves >= 16 &&
			       cur_fs->num_ubo_ranges >= 1u && cur_fs->ubo_ranges[0].block == 4u &&
			       cur_link != NULL);

			/* 连续 8 次更改 offset 22..23 动态缓冲偏移（及未读字节），强断言 8/8 100% 命中同一特化槽位 */
			for (uint32_t trial = 1u; trial <= 8u; trial++) {
				uint8_t dyn_cfg[28];
				memcpy(dyn_cfg, ucfg, sizeof(ucfg));
				uint16_t dyn_off = (uint16_t)(trial * 64u);
				dyn_cfg[22] = (uint8_t)(dyn_off & 0xffu);
				dyn_cfg[23] = (uint8_t)((dyn_off >> 8) & 0xffu);
				dyn_cfg[12] = (uint8_t)(trial * 19u);
				dyn_cfg[13] = (uint8_t)(trial * 23u);
				dyn_cfg[26] = (uint8_t)(trial * 29u);
				dyn_cfg[27] = (uint8_t)(trial * 31u);
				const az_compiled_shader_t *hit_fs = NULL;
				const az_stage_linkage_t *hit_link = NULL;
				assert(az_render_pso_get_ir3_specialized(rbpso, dyn_cfg, sizeof(dyn_cfg),
				                                         NULL, &hit_fs, &hit_link, NULL));
				assert(hit_fs == cur_fs && hit_link == cur_link);
			}

			az_render_pso_release(rbpso);
			az_func_release(rbfs);
			az_func_release(rbvs);
			az_lib_release(rblib);
		}
	}

	/* 4. 验证只读种子目录 (rw_dir=NULL, ro_dir=cache_dir) 跨设备零编译命中 + exact_bin=1 */
	struct az_dev dev_ro;
	memset(&dev_ro, 0, sizeof(dev_ro));
	snprintf(dev_ro.ro_dir, sizeof(dev_ro.ro_dir), "%s", cache_dir);

	size_t ro_gfx_sz = 0u, ro_cs_sz = 0u;
	void *ro_gfx_bytes = read_file_all(gfx_path, &ro_gfx_sz);
	void *ro_cs_bytes = read_file_all(cs_path, &ro_cs_sz);
	az_lib_t *ro_gfx_lib = az_lib_open_metallib(&dev_ro, ro_gfx_bytes, ro_gfx_sz);
	az_lib_t *ro_cs_lib = az_lib_open_metallib(&dev_ro, ro_cs_bytes, ro_cs_sz);
	free(ro_gfx_bytes);
	free(ro_cs_bytes);
	assert(ro_gfx_lib != NULL && ro_cs_lib != NULL);

	az_func_t *ro_vs_fn = az_func_create(ro_gfx_lib, "clearVertex", NULL, 0u, false);
	az_func_t *ro_fs_fn = az_func_create(ro_gfx_lib, "clearFragment01", NULL, 0u, false);
	az_func_t *ro_cs_fn = az_func_create(ro_cs_lib, "MetalFaceMask_InitMinMax", NULL, 0u, true);
	assert(ro_vs_fn && ro_fs_fn && ro_cs_fn);

	az_render_pso_desc_t ro_rdesc = rdesc;
	ro_rdesc.vertex_fn = ro_vs_fn;
	ro_rdesc.fragment_fn = ro_fs_fn;
	az_render_pso_t *ro_rpso = az_render_pso_create(&dev_ro, &ro_rdesc);
	assert(ro_rpso != NULL);
	const az_compiled_shader_t *ro_vs = NULL, *ro_fs = NULL;
	assert(az_render_pso_get_ir3(ro_rpso, &ro_vs, &ro_fs, NULL, NULL));
	assert(ro_vs->from_cache && ro_fs->from_cache);
	assert(ro_vs->bin_bytes == ir3_vs->bin_bytes &&
	       memcmp(ro_vs->bin, ir3_vs->bin, ir3_vs->bin_bytes) == 0);
	assert(ro_fs->bin_bytes == ir3_fs->bin_bytes &&
	       memcmp(ro_fs->bin, ir3_fs->bin, ir3_fs->bin_bytes) == 0);

	az_compute_pso_desc_t ro_cdesc = cdesc;
	ro_cdesc.compute_fn = ro_cs_fn;
	az_compute_pso_t *ro_cpso = az_compute_pso_create(&dev_ro, &ro_cdesc);
	assert(ro_cpso != NULL);
	const az_compiled_shader_t *ro_cs = NULL;
	assert(az_compute_pso_get_ir3(ro_cpso, &ro_cs, NULL));
	assert(ro_cs->from_cache);
	assert(ro_cs->bin_bytes == ir3_cs->bin_bytes &&
	       memcmp(ro_cs->bin, ir3_cs->bin, ir3_cs->bin_bytes) == 0);
	uint64_t seed_hit_us = ro_vs->compile_time_us;

	az_compute_pso_release(ro_cpso);
	az_render_pso_release(ro_rpso);
	az_func_release(ro_cs_fn);
	az_func_release(ro_fs_fn);
	az_func_release(ro_vs_fn);
	az_lib_release(ro_cs_lib);
	az_lib_release(ro_gfx_lib);
	if (dev_ro.compiler && dev_ro.compiler_dtor)
		dev_ro.compiler_dtor(dev_ro.compiler);

	/* 清理所有对象并触发托管编译器析构 */
	az_compute_pso_release(cpso_raw);
	az_compute_pso_release(cpso);
	az_func_release(raw_fn);
	az_lib_release(raw_lib);
	az_func_release(cs_fn);
	az_lib_release(cs_lib);
	az_render_pso_release(rpso2);
	az_render_pso_release(rpso);
	az_func_release(fs_fn);
	az_func_release(vs_fn);
	az_lib_release(gfx_lib);
	if (dev.compiler && dev.compiler_dtor)
		dev.compiler_dtor(dev.compiler);

	printf("PIPELINE_BRIDGE_TEST_PASS: vs_dw=%u fs_dw=%u link_cnt=%u cs_dw=%u simd=%u max_t=%u cache_hit=1 ro_seed_hit=1 exact_bin=1 seed_us=%" PRIu64 "\n",
	       out_vs_dw, out_fs_dw, out_link_cnt, out_cs_dw, out_simd, out_max_t, seed_hit_us);
	return 0;
}
