/*
 * AdrenoZero-Metal 宿主机离线 IR3 编译器与验证工具 (az_ir3_tool)
 * 支持：
 *   1. --metallib <file.metallib> [--func <name>] [--sweep]
 *   2. --air <file.bc>
 *   3. --spv <file.spv> --stage <vs|fs|cs> [--entry main]
 *   4. --link <vs.metallib|vs.spv> <vs_func> <fs.metallib|fs.spv> <fs_func>
 *   5. --disasm  --cache-dir <dir>  --chip-id <hex>
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "az_ir3_compiler.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void *
read_whole_file(const char *path, size_t *out_size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long sz = ftell(f);
	if (sz < 0) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	void *buf = malloc((size_t)sz + 1u);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (n != (size_t)sz) {
		free(buf);
		return NULL;
	}
	((uint8_t *)buf)[sz] = 0;
	*out_size = (size_t)sz;
	return buf;
}

static az_shader_stage_t
parse_stage(const char *s)
{
	if (!s)
		return AZ_STAGE_NONE;
	if (strcmp(s, "vs") == 0 || strcmp(s, "vert") == 0 || strcmp(s, "vertex") == 0)
		return AZ_STAGE_VERTEX;
	if (strcmp(s, "fs") == 0 || strcmp(s, "frag") == 0 || strcmp(s, "fragment") == 0)
		return AZ_STAGE_FRAGMENT;
	if (strcmp(s, "cs") == 0 || strcmp(s, "comp") == 0 || strcmp(s, "compute") == 0)
		return AZ_STAGE_COMPUTE;
	return AZ_STAGE_NONE;
}

static bool
func_in_csv_filter(const char *csv, const char *name)
{
	if (!csv || !csv[0])
		return true;
	if (!name || !name[0])
		return false;
	size_t nlen = strlen(name);
	const char *p = csv;
	while (*p) {
		const char *comma = strchr(p, ',');
		size_t tok_len = comma ? (size_t)(comma - p) : strlen(p);
		if (tok_len == nlen && memcmp(p, name, nlen) == 0)
			return true;
		if (!comma)
			break;
		p = comma + 1;
	}
	return false;
}

typedef struct {
	bool              any_ok;
	az_shader_stage_t ok_stage;
	uint32_t          saw_ibos;
	uint32_t          written;
	uint32_t          dedup;
	uint32_t          fs_ibo_extra;
	uint64_t          total_us;
	bool              count_fs_ibo;
} seed_emit_stats_t;

static void
emit_seed_one(az_ir3_compiler_t *comp,
              const az_metallib_func_t *fn,
              const az_compile_options_t *opts,
              seed_emit_stats_t *st)
{
	char err[256] = {0};
	az_compiled_shader_t *sh = NULL;
	if (az_ir3_compile_air(comp, fn->bitcode, fn->bitcode_size, NULL,
	                       opts, &sh, err, sizeof(err)) == 0) {
		st->any_ok = true;
		st->ok_stage = sh->stage;
		if (sh->num_ibos > st->saw_ibos)
			st->saw_ibos = sh->num_ibos;
		if (!st->count_fs_ibo)
			st->total_us += sh->compile_time_us;
		if (sh->from_cache) {
			st->dedup++;
		} else {
			st->written++;
			if (st->count_fs_ibo)
				st->fs_ibo_extra++;
		}
		az_compiled_shader_free(sh);
	}
}

static bool
is_mps_boot_blur_func(const char *name)
{
	return name &&
	       (strcmp(name, "D8F18H") == 0 || strcmp(name, "D8F18V") == 0 ||
	        strcmp(name, "D2F10H") == 0 || strcmp(name, "D2F10V") == 0 ||
	        strcmp(name, "F9H") == 0 || strcmp(name, "F9V") == 0 ||
	        strcmp(name, "U16P3F3H") == 0 || strcmp(name, "U16P3F3V") == 0);
}

static void
emit_seed_special_variants(az_ir3_compiler_t *comp,
                           const az_metallib_func_t *fn,
                           const az_compile_options_t *base_opts,
                           az_function_constant_t *fc_arr,
                           uint32_t fc_cnt,
                           seed_emit_stats_t *st)
{
	/* 1) QuartzCore 核心 Uber 着色器：预热 fc_generic=1（单常量 + 全常量双形态） */
	if (fc_cnt > 0 && fc_arr) {
		uint32_t gen_idx = 0xffffffffu;
		if (az_air_resolve_function_constant_name(fn->bitcode, fn->bitcode_size,
		                                          "fc_generic", &gen_idx) == 0) {
			az_function_constant_t single_gen = {
				.index = gen_idx,
				.bits = 1ULL,
				.supplied = true,
			};
			az_compile_options_t gopts = *base_opts;
			gopts.constants = &single_gen;
			gopts.num_constants = 1u;
			emit_seed_one(comp, fn, &gopts, st);

			for (uint32_t k = 0; k < fc_cnt; k++) {
				fc_arr[k].bits = (fc_arr[k].index == gen_idx) ? 1ULL : 0ULL;
				fc_arr[k].supplied = true;
			}
			gopts.constants = fc_arr;
			gopts.num_constants = fc_cnt;
			emit_seed_one(comp, fn, &gopts, st);
		}
	}

	/* 2) SiriUICore.framework siriChipVert：真机 SpringBoard 传入 fc=1(0=1) 与 fc=1(0=0) */
	if (fn->name[0] && strcmp(fn->name, "siriChipVert") == 0 && fc_cnt == 1u) {
		const az_function_constant_t siri_one = { .index = 0u, .bits = 1ULL, .supplied = true };
		az_compile_options_t sopts = *base_opts;
		sopts.constants = &siri_one;
		sopts.num_constants = 1u;
		emit_seed_one(comp, fn, &sopts, st);
	}

	/* 3) MPSImage.framework 启动必需高斯模糊 CS：真机 SpringBoard 传入 fc=2(0=0, 127=1164) */
	if (is_mps_boot_blur_func(fn->name)) {
		const az_function_constant_t mps_fcs[2] = {
			{ .index = 0u,   .bits = 0ULL,    .supplied = true },
			{ .index = 127u, .bits = 1164ULL, .supplied = true },
		};
		az_compile_options_t mopts = *base_opts;
		mopts.constants = mps_fcs;
		mopts.num_constants = 2u;
		emit_seed_one(comp, fn, &mopts, st);
	}

	/* 4) BiliSail Flutter Impeller (imp_*) 实机函数常量组合 */
	if (fn->name[0] && strncmp(fn->name, "imp_", 4) == 0 && fc_cnt > 0 && fc_arr) {
		const uint64_t f_pos1 = 1065353216ULL; /* +1.0f */
		const uint64_t f_neg1 = 3212836864ULL; /* -1.0f */
		if (fc_cnt == 1u && fc_arr[0].index == 0u) {
			/* imp_glyph_atlas / imp_gaussian / imp_tiled_texture_fill / imp_vertices_uber_{1,2} /
			 * imp_morphology_filter / imp_conical_gradient_ssbo_fill: 均以 0=1.0f 起步 */
			az_function_constant_t one = { .index = 0u, .bits = f_pos1, .supplied = true };
			az_compile_options_t iopts = *base_opts;
			iopts.constants = &one;
			iopts.num_constants = 1u;
			emit_seed_one(comp, fn, &iopts, st);

			if (strcmp(fn->name, "imp_conical_gradient_ssbo_fill_fragment_main") == 0) {
				static const uint64_t conical_vals[2] = {
					1073741824ULL, /* 2.0f */
					1077936128ULL, /* 3.0f */
				};
				for (uint32_t c = 0; c < 2u; c++) {
					one.bits = conical_vals[c];
					emit_seed_one(comp, fn, &iopts, st);
				}
			}
		} else if (fc_cnt == 2u && fc_arr[0].index == 0u && fc_arr[1].index == 1u &&
		           (strcmp(fn->name, "imp_framebuffer_blend_fragment_main") == 0 ||
		            strcmp(fn->name, "imp_advanced_blend_fragment_main") == 0)) {
			/* Flutter 全 15 种高级混合模式 m=0..14 (float32 bits), idx 1 = 1.0f */
			for (uint32_t m = 0; m < 15u; m++) {
				float mf = (float)m;
				uint32_t mbits = 0;
				memcpy(&mbits, &mf, sizeof(mbits));
				const az_function_constant_t bfc[2] = {
					{ .index = 0u, .bits = (uint64_t)mbits, .supplied = true },
					{ .index = 1u, .bits = f_pos1,          .supplied = true },
				};
				az_compile_options_t iopts = *base_opts;
				iopts.constants = bfc;
				iopts.num_constants = 2u;
				emit_seed_one(comp, fn, &iopts, st);
			}
		} else if (fc_cnt == 6u &&
		           strcmp(fn->name, "imp_porter_duff_blend_fragment_main") == 0) {
			/* Flutter Porter-Duff 15 种标准模式（实机 Runner cold_miss #9..#22, #24 精确系数） */
			static const uint64_t pd_cases[15][6] = {
				{ 1065353216ULL, 0ULL,          0ULL,          0ULL,          0ULL,          0ULL          },
				{ 1065353216ULL, 1065353216ULL, 0ULL,          0ULL,          0ULL,          0ULL          },
				{ 1065353216ULL, 0ULL,          0ULL,          1065353216ULL, 0ULL,          0ULL          },
				{ 1065353216ULL, 1065353216ULL, 0ULL,          1065353216ULL, 3212836864ULL, 0ULL          },
				{ 1065353216ULL, 1065353216ULL, 3212836864ULL, 1065353216ULL, 0ULL,          0ULL          },
				{ 1065353216ULL, 0ULL,          1065353216ULL, 0ULL,          0ULL,          0ULL          },
				{ 1065353216ULL, 0ULL,          0ULL,          0ULL,          1065353216ULL, 0ULL          },
				{ 1065353216ULL, 1065353216ULL, 3212836864ULL, 0ULL,          0ULL,          0ULL          },
				{ 1065353216ULL, 0ULL,          1065353216ULL, 1065353216ULL, 3212836864ULL, 0ULL          },
				{ 1065353216ULL, 0ULL,          0ULL,          1065353216ULL, 3212836864ULL, 0ULL          },
				{ 1065353216ULL, 1065353216ULL, 3212836864ULL, 0ULL,          1065353216ULL, 0ULL          },
				{ 1065353216ULL, 1065353216ULL, 3212836864ULL, 1065353216ULL, 3212836864ULL, 0ULL          },
				{ 1065353216ULL, 1065353216ULL, 0ULL,          1065353216ULL, 0ULL,          0ULL          },
				{ 1065353216ULL, 0ULL,          0ULL,          1065353216ULL, 0ULL,          3212836864ULL },
				{ 1065353216ULL, 0ULL,          0ULL,          0ULL,          0ULL,          1065353216ULL },
			};
			(void)f_neg1;
			for (uint32_t p = 0; p < 15u; p++) {
				az_function_constant_t pdfc[6];
				for (uint32_t k = 0; k < 6u; k++) {
					pdfc[k].index = k;
					pdfc[k].bits = pd_cases[p][k];
					pdfc[k].supplied = true;
				}
				az_compile_options_t iopts = *base_opts;
				iopts.constants = pdfc;
				iopts.num_constants = 6u;
				emit_seed_one(comp, fn, &iopts, st);
			}
		}
	}
}

static void
usage(const char *argv0)
{
	fprintf(stderr,
	        "Usage:\n"
	        "  %s --metallib <file> [--func <name>] [--sweep] [--disasm] [--cache-dir <dir>] [--seed-dir <dir>]\n"
	        "  %s --metallib <file> --emit-seed <dir> [--only-funcs <csv>] [--extra-fs-ibo <n>]\n"
	        "  %s --air <file.bc> [--disasm] [--cache-dir <dir>] [--seed-dir <dir>]\n"
	        "  %s --spv <file.spv> --stage <vs|fs|cs> [--entry main] [--disasm] [--cache-dir <dir>]\n"
	        "  %s --link-metallib <file.metallib> <vs_name> <fs_name>\n",
	        argv0, argv0, argv0, argv0, argv0);
}

int
main(int argc, char **argv)
{
	const char *metallib_path = NULL;
	const char *air_path = NULL;
	const char *spv_path = NULL;
	const char *func_name = NULL;
	const char *entry_name = "main";
	const char *stage_str = NULL;
	const char *cache_dir = NULL;
	const char *seed_dir = NULL;
	const char *emit_seed_dir = NULL;
	const char *only_funcs_csv = NULL;
	const char *link_mtlb = NULL;
	const char *link_vs = NULL;
	const char *link_fs = NULL;
	uint64_t chip_id = AZ_IR3_CHIP_ID_A740;
	uint32_t extra_fs_ibo[16];
	uint32_t num_extra_fs_ibo = 0;
	bool sweep = false;
	bool sweep_all_fails = false;
	bool sweep_isolate = false;
	bool zero_consts = false;
	bool disasm = false;
	bool test_cache = false;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--metallib") == 0 && i + 1 < argc) {
			metallib_path = argv[++i];
		} else if (strcmp(argv[i], "--air") == 0 && i + 1 < argc) {
			air_path = argv[++i];
		} else if (strcmp(argv[i], "--spv") == 0 && i + 1 < argc) {
			spv_path = argv[++i];
		} else if (strcmp(argv[i], "--func") == 0 && i + 1 < argc) {
			func_name = argv[++i];
		} else if (strcmp(argv[i], "--entry") == 0 && i + 1 < argc) {
			entry_name = argv[++i];
		} else if (strcmp(argv[i], "--stage") == 0 && i + 1 < argc) {
			stage_str = argv[++i];
		} else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
			cache_dir = argv[++i];
		} else if (strcmp(argv[i], "--seed-dir") == 0 && i + 1 < argc) {
			seed_dir = argv[++i];
		} else if (strcmp(argv[i], "--emit-seed") == 0 && i + 1 < argc) {
			emit_seed_dir = argv[++i];
		} else if (strcmp(argv[i], "--only-funcs") == 0 && i + 1 < argc) {
			only_funcs_csv = argv[++i];
		} else if (strcmp(argv[i], "--extra-fs-ibo") == 0 && i + 1 < argc) {
			uint32_t v = (uint32_t)strtoul(argv[++i], NULL, 0);
			if (v > 0u && num_extra_fs_ibo < 16u)
				extra_fs_ibo[num_extra_fs_ibo++] = v;
		} else if (strcmp(argv[i], "--chip-id") == 0 && i + 1 < argc) {
			chip_id = strtoull(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--link-metallib") == 0 && i + 3 < argc) {
			link_mtlb = argv[++i];
			link_vs = argv[++i];
			link_fs = argv[++i];
		} else if (strcmp(argv[i], "--sweep") == 0) {
			sweep = true;
		} else if (strcmp(argv[i], "--sweep-all-fails") == 0) {
			sweep = true;
			sweep_all_fails = true;
		} else if (strcmp(argv[i], "--isolate") == 0) {
			sweep_isolate = true;
		} else if (strcmp(argv[i], "--zero-consts") == 0) {
			zero_consts = true;
		} else if (strcmp(argv[i], "--disasm") == 0) {
			disasm = true;
		} else if (strcmp(argv[i], "--test-cache") == 0) {
			test_cache = true;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	az_compiler_config_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.cache_dir = emit_seed_dir ? emit_seed_dir : cache_dir;
	cfg.cache_seed_dir = seed_dir;

	char err[512] = {0};
	az_ir3_compiler_t *comp = az_ir3_compiler_create(chip_id, &cfg, err, sizeof(err));
	if (!comp) {
		fprintf(stderr, "ERROR: az_ir3_compiler_create: %s\n", err);
		return 1;
	}
	fprintf(stderr, "[az_ir3_tool] fingerprint=%s\n", az_ir3_compiler_fingerprint(comp));

	az_compile_options_t copts;
	memset(&copts, 0, sizeof(copts));
	copts.enable_disasm = disasm;
	copts.allow_preamble_retry = true;

	int exit_code = 0;

	if (link_mtlb) {
		size_t sz = 0;
		void *data = read_whole_file(link_mtlb, &sz);
		if (!data) {
			fprintf(stderr, "ERROR: cannot read %s\n", link_mtlb);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_compiled_shader_t *vs = NULL, *fs = NULL;
		if (az_ir3_compile_metallib_func(comp, data, sz, link_vs, &copts, &vs, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR VS (%s): %s\n", link_vs, err);
			free(data);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		if (az_ir3_compile_metallib_func(comp, data, sz, link_fs, &copts, &fs, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR FS (%s): %s\n", link_fs, err);
			az_compiled_shader_free(vs);
			free(data);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_stage_linkage_t link;
		if (az_ir3_link_vs_fs(vs, fs, &link, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR LINK: %s\n", err);
			exit_code = 1;
		} else {
			printf("{\"vs\": \"%s\", \"fs\": \"%s\", \"vs_dw\": %u, \"fs_dw\": %u, "
			       "\"link_cnt\": %u, \"max_loc\": %u, \"pos_loc\": %u, "
			       "\"varmask0\": \"0x%08x\"}\n",
			       vs->name, fs->name, vs->bin_dwords, fs->bin_dwords,
			       link.cnt, link.max_loc, link.position_loc, link.varmask[0]);
		}
		az_compiled_shader_free(vs);
		az_compiled_shader_free(fs);
		free(data);
	} else if (metallib_path && emit_seed_dir) {
		size_t sz = 0;
		void *data = read_whole_file(metallib_path, &sz);
		if (!data) {
			fprintf(stderr, "ERROR: cannot read %s\n", metallib_path);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		/* 支持标准 thin/universal .metallib，及拼接多个 MTLB 块的 .pipelinelib/functions */
		az_metallib_func_t *all_funcs = NULL;
		uint32_t num_all_funcs = 0, cap_all_funcs = 0;
		az_metallib_t lib;
		memset(&lib, 0, sizeof(lib));
		if (az_metallib_parse(data, sz, &lib, err, sizeof(err)) == 0) {
			all_funcs = lib.functions;
			num_all_funcs = lib.num_functions;
			lib.functions = NULL;
			lib.num_functions = 0;
		} else {
			const uint8_t *bytes = (const uint8_t *)data;
			size_t pos = 0;
			while (pos + 0x58 <= sz) {
				const uint8_t *m = NULL;
				for (size_t q = pos; q + 0x58 <= sz; q++) {
					if (bytes[q] == 'M' && bytes[q + 1] == 'T' &&
					    bytes[q + 2] == 'L' && bytes[q + 3] == 'B') {
						m = bytes + q;
						break;
					}
				}
				if (!m)
					break;
				size_t off = (size_t)(m - bytes);
				uint64_t chunk_sz = 0;
				memcpy(&chunk_sz, m + 0x10, 8);
				if (chunk_sz < 0x58 || off + chunk_sz > sz) {
					pos = off + 4;
					continue;
				}
				az_metallib_t sub;
				memset(&sub, 0, sizeof(sub));
				if (az_metallib_parse(m, (size_t)chunk_sz, &sub, err, sizeof(err)) == 0) {
					if (num_all_funcs + sub.num_functions > cap_all_funcs) {
						uint32_t nc = cap_all_funcs ? cap_all_funcs * 2u : 64u;
						while (nc < num_all_funcs + sub.num_functions)
							nc *= 2u;
						az_metallib_func_t *nf = realloc(all_funcs, (size_t)nc * sizeof(*nf));
						if (!nf) {
							az_metallib_free(&sub);
							free(all_funcs);
							free(data);
							az_ir3_compiler_destroy(comp);
							return 1;
						}
						all_funcs = nf;
						cap_all_funcs = nc;
					}
					memcpy(all_funcs + num_all_funcs, sub.functions,
					       (size_t)sub.num_functions * sizeof(*all_funcs));
					num_all_funcs += sub.num_functions;
					az_metallib_free(&sub);
				}
				pos = off + (size_t)chunk_sz;
			}
			if (num_all_funcs == 0u) {
				fprintf(stderr, "ERROR parse: %s\n", err);
				free(all_funcs);
				free(data);
				az_ir3_compiler_destroy(comp);
				return 1;
			}
		}
		uint32_t ok_vs = 0, ok_fs = 0, ok_cs = 0, skipped_vis = 0, skipped_other = 0;
		uint32_t failed = 0, written = 0, dedup = 0, fs_ibo_extra = 0;
		uint64_t total_us = 0;
		uint32_t vs_ibo_bases[16];
		uint32_t num_vs_ibo_bases = 0;
		for (uint32_t b = 0; b < num_extra_fs_ibo && num_vs_ibo_bases < 16u; b++) {
			bool seen = false;
			for (uint32_t k = 0; k < num_vs_ibo_bases; k++)
				if (vs_ibo_bases[k] == extra_fs_ibo[b])
					seen = true;
			if (!seen)
				vs_ibo_bases[num_vs_ibo_bases++] = extra_fs_ibo[b];
		}
		bool *fs_has_ibo = calloc(num_all_funcs ? num_all_funcs : 1u, sizeof(bool));

		for (uint32_t i = 0; i < num_all_funcs; i++) {
			const az_metallib_func_t *fn = &all_funcs[i];
			if (fn->stage == AZ_STAGE_VISIBLE) {
				skipped_vis++;
				continue;
			}
			if (fn->stage == AZ_STAGE_NONE || !fn->bitcode || fn->bitcode_size == 0u ||
			    !func_in_csv_filter(only_funcs_csv, fn->name)) {
				skipped_other++;
				continue;
			}

			az_function_constant_t *fc_arr = NULL;
			uint32_t fc_cnt = 0;
			char qerr[128] = {0};
			(void)az_air_query_function_constants(fn->bitcode, fn->bitcode_size,
			                                      &fc_arr, &fc_cnt, qerr, sizeof(qerr));

			seed_emit_stats_t st;
			memset(&st, 0, sizeof(st));
			st.ok_stage = fn->stage;

			/* 变体 1：num_constants = 0（匹配运行时 newFunctionWithName: / zeroRest:NO） */
			emit_seed_one(comp, fn, &copts, &st);

			/* 变体 2：若存在 function constants，同时预热全 0 特化（匹配 zero_missing_consts=true） */
			if (fc_cnt > 0 && fc_arr) {
				for (uint32_t k = 0; k < fc_cnt; k++) {
					fc_arr[k].bits = 0;
					fc_arr[k].supplied = true;
				}
				az_compile_options_t fopts = copts;
				fopts.constants = fc_arr;
				fopts.num_constants = fc_cnt;
				emit_seed_one(comp, fn, &fopts, &st);
			}

			/* 变体 3+：QuartzCore / SiriUICore / MPSImage / Flutter Impeller 高频实机特化组合 */
			emit_seed_special_variants(comp, fn, &copts, fc_arr, fc_cnt, &st);
			free(fc_arr);

			written += st.written;
			dedup += st.dedup;
			total_us += st.total_us;

			if (st.any_ok) {
				if (st.ok_stage == AZ_STAGE_VERTEX) {
					ok_vs++;
					if (st.saw_ibos > 0 && num_vs_ibo_bases < 16u) {
						bool seen = false;
						for (uint32_t b = 0; b < num_vs_ibo_bases; b++)
							if (vs_ibo_bases[b] == st.saw_ibos)
								seen = true;
						if (!seen)
							vs_ibo_bases[num_vs_ibo_bases++] = st.saw_ibos;
					}
				} else if (st.ok_stage == AZ_STAGE_FRAGMENT) {
					ok_fs++;
					if (fs_has_ibo && st.saw_ibos > 0)
						fs_has_ibo[i] = true;
				} else if (st.ok_stage == AZ_STAGE_COMPUTE) {
					ok_cs++;
				}
			} else {
				failed++;
			}
		}

		/* 若同库存在使用 SSBO/image 的 VS，为同样使用 SSBO/image 的 FS 补预热对应 fs_ibo_base */
		if (num_vs_ibo_bases > 0 && fs_has_ibo) {
			for (uint32_t i = 0; i < num_all_funcs; i++) {
				if (!fs_has_ibo[i])
					continue;
				const az_metallib_func_t *fn = &all_funcs[i];
				az_function_constant_t *fc_arr = NULL;
				uint32_t fc_cnt = 0;
				char qerr[128] = {0};
				(void)az_air_query_function_constants(fn->bitcode, fn->bitcode_size,
				                                      &fc_arr, &fc_cnt, qerr, sizeof(qerr));
				for (uint32_t b = 0; b < num_vs_ibo_bases; b++) {
					seed_emit_stats_t st;
					memset(&st, 0, sizeof(st));
					st.count_fs_ibo = true;
					az_compile_options_t fopts = copts;
					fopts.fs_ibo_base = vs_ibo_bases[b];
					emit_seed_one(comp, fn, &fopts, &st);
					if (fc_cnt > 0 && fc_arr) {
						for (uint32_t k = 0; k < fc_cnt; k++) {
							fc_arr[k].bits = 0;
							fc_arr[k].supplied = true;
						}
						az_compile_options_t zopts = fopts;
						zopts.constants = fc_arr;
						zopts.num_constants = fc_cnt;
						emit_seed_one(comp, fn, &zopts, &st);
					}
					emit_seed_special_variants(comp, fn, &fopts, fc_arr, fc_cnt, &st);
					written += st.written;
					dedup += st.dedup;
					fs_ibo_extra += st.fs_ibo_extra;
				}
				free(fc_arr);
			}
		}

		free(fs_has_ibo);
		uint32_t eligible = num_all_funcs - skipped_vis - skipped_other;
		printf("SEED %s: total=%u eligible=%u ok=%u vs_ok=%u fs_ok=%u cs_ok=%u written=%u dedup=%u fs_ibo_extra=%u fail=%u time_ms=%.2f\n",
		       metallib_path, num_all_funcs, eligible, ok_vs + ok_fs + ok_cs,
		       ok_vs, ok_fs, ok_cs, written, dedup, fs_ibo_extra, failed,
		       (double)total_us / 1000.0);
		free(all_funcs);
		free(data);
	} else if (metallib_path && sweep) {
		size_t sz = 0;
		void *data = read_whole_file(metallib_path, &sz);
		if (!data) {
			fprintf(stderr, "ERROR: cannot read %s\n", metallib_path);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_metallib_t lib;
		if (az_metallib_parse(data, sz, &lib, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR parse: %s\n", err);
			free(data);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		uint32_t ok_vs = 0, ok_fs = 0, ok_cs = 0, skipped_vis = 0, skipped_other = 0;
		uint32_t failed = 0, crashed = 0;
		uint64_t total_us = 0;
		for (uint32_t i = 0; i < lib.num_functions; i++) {
			const az_metallib_func_t *fn = &lib.functions[i];
			if (fn->stage == AZ_STAGE_VISIBLE) {
				skipped_vis++;
				continue;
			}
			if (fn->stage == AZ_STAGE_NONE || !fn->bitcode || fn->bitcode_size == 0u) {
				skipped_other++;
				continue;
			}

			az_compile_options_t fopts = copts;
			az_function_constant_t *fc_arr = NULL;
			uint32_t fc_cnt = 0;
			if (zero_consts) {
				char qerr[128] = {0};
				(void)az_air_query_function_constants(fn->bitcode, fn->bitcode_size,
				                                      &fc_arr, &fc_cnt, qerr, sizeof(qerr));
				for (uint32_t k = 0; k < fc_cnt; k++) {
					fc_arr[k].bits = 0;
					fc_arr[k].supplied = true;
				}
				fopts.constants = fc_arr;
				fopts.num_constants = fc_cnt;
			}

			if (sweep_isolate) {
				int pfd[2];
				if (pipe(pfd) != 0) {
					free(fc_arr);
					failed++;
					continue;
				}
				fflush(stdout);
				fflush(stderr);
				pid_t pid = fork();
				if (pid == 0) {
					close(pfd[0]);
					az_compiled_shader_t *sh = NULL;
					char cerr[512] = {0};
					int rc = az_ir3_compile_air(comp, fn->bitcode, fn->bitcode_size, NULL,
					                            &fopts, &sh, cerr, sizeof(cerr));
					struct {
						int      rc;
						uint32_t stage;
						uint64_t us;
						char     err[256];
					} msg;
					memset(&msg, 0, sizeof(msg));
					msg.rc = rc;
					if (rc == 0 && sh) {
						msg.stage = (uint32_t)sh->stage;
						msg.us = sh->compile_time_us;
						az_compiled_shader_free(sh);
					} else {
						snprintf(msg.err, sizeof(msg.err), "%s", cerr);
					}
					ssize_t wr = write(pfd[1], &msg, sizeof(msg));
					(void)wr;
					close(pfd[1]);
					_exit(0);
				}
				close(pfd[1]);
				struct {
					int      rc;
					uint32_t stage;
					uint64_t us;
					char     err[256];
				} msg;
				memset(&msg, 0, sizeof(msg));
				ssize_t rd = read(pfd[0], &msg, sizeof(msg));
				close(pfd[0]);
				int status = 0;
				waitpid(pid, &status, 0);
				free(fc_arr);

				if (WIFSIGNALED(status) || rd != (ssize_t)sizeof(msg)) {
					crashed++;
					int sig = WIFSIGNALED(status) ? WTERMSIG(status) : -1;
					if (sweep_all_fails || crashed <= 10)
						fprintf(stderr, "  CRASH [%u] t=%d %s: signal=%d\n",
						        i, fn->raw_type, fn->name, sig);
				} else if (msg.rc == 0) {
					total_us += msg.us;
					if (msg.stage == AZ_STAGE_VERTEX) ok_vs++;
					else if (msg.stage == AZ_STAGE_FRAGMENT) ok_fs++;
					else if (msg.stage == AZ_STAGE_COMPUTE) ok_cs++;
				} else {
					failed++;
					if (sweep_all_fails || failed <= 10)
						fprintf(stderr, "  FAIL [%u] t=%d %s: %s\n",
						        i, fn->raw_type, fn->name, msg.err);
				}
			} else {
				az_compiled_shader_t *sh = NULL;
				int rc = az_ir3_compile_air(comp, fn->bitcode, fn->bitcode_size, NULL,
				                            &fopts, &sh, err, sizeof(err));
				free(fc_arr);
				if (rc == 0) {
					total_us += sh->compile_time_us;
					if (sh->stage == AZ_STAGE_VERTEX) ok_vs++;
					else if (sh->stage == AZ_STAGE_FRAGMENT) ok_fs++;
					else if (sh->stage == AZ_STAGE_COMPUTE) ok_cs++;
					az_compiled_shader_free(sh);
				} else {
					failed++;
					if (sweep_all_fails || failed <= 10)
						fprintf(stderr, "  FAIL [%u] t=%d %s: %s\n",
						        i, fn->raw_type, fn->name, err);
				}
			}
		}
		printf("SWEEP %s: total=%u vs_ok=%u fs_ok=%u cs_ok=%u visible_skip=%u other_skip=%u fail=%u crash=%u time_ms=%.2f\n",
		       metallib_path, lib.num_functions, ok_vs, ok_fs, ok_cs,
		       skipped_vis, skipped_other, failed, crashed, (double)total_us / 1000.0);
		az_metallib_free(&lib);
		free(data);
	} else if (metallib_path) {
		size_t sz = 0;
		void *data = read_whole_file(metallib_path, &sz);
		if (!data) {
			fprintf(stderr, "ERROR: cannot read %s\n", metallib_path);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_compiled_shader_t *sh = NULL;
		if (az_ir3_compile_metallib_func(comp, data, sz, func_name, &copts, &sh, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR: %s\n", err);
			exit_code = 1;
		} else {
			az_ir3_shader_dump_json(sh, stdout);
			if (disasm && sh->disasm)
				fprintf(stderr, "\n--- IR3 DISASM (%s) ---\n%s\n", sh->name, sh->disasm);
			if (test_cache && cache_dir) {
				az_compiled_shader_t *sh2 = NULL;
				if (az_ir3_compile_metallib_func(comp, data, sz, func_name, &copts, &sh2, err, sizeof(err)) == 0) {
					bool match = sh2->from_cache &&
					             sh2->bin_dwords == sh->bin_dwords &&
					             memcmp(sh2->bin, sh->bin, sh->bin_bytes) == 0;
					fprintf(stderr, "[cache-verify] from_cache=%d exact_bin=%d time_us=%" PRIu64 "\n",
					        (int)sh2->from_cache, (int)match, sh2->compile_time_us);
					if (!match)
						exit_code = 1;
					az_compiled_shader_free(sh2);
				} else {
					exit_code = 1;
				}
			}
			az_compiled_shader_free(sh);
		}
		free(data);
	} else if (air_path) {
		size_t sz = 0;
		void *data = read_whole_file(air_path, &sz);
		if (!data) {
			fprintf(stderr, "ERROR: cannot read %s\n", air_path);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_compiled_shader_t *sh = NULL;
		if (az_ir3_compile_air(comp, data, sz, NULL, &copts, &sh, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR: %s\n", err);
			exit_code = 1;
		} else {
			az_ir3_shader_dump_json(sh, stdout);
			if (disasm && sh->disasm)
				fprintf(stderr, "\n--- IR3 DISASM (%s) ---\n%s\n", sh->name, sh->disasm);
			az_compiled_shader_free(sh);
		}
		free(data);
	} else if (spv_path) {
		az_shader_stage_t st = parse_stage(stage_str);
		if (st == AZ_STAGE_NONE) {
			fprintf(stderr, "ERROR: --stage <vs|fs|cs> required for --spv\n");
			az_ir3_compiler_destroy(comp);
			return 2;
		}
		size_t sz = 0;
		void *data = read_whole_file(spv_path, &sz);
		if (!data || (sz % 4u) != 0) {
			fprintf(stderr, "ERROR: cannot read valid SPIR-V %s\n", spv_path);
			free(data);
			az_ir3_compiler_destroy(comp);
			return 1;
		}
		az_compiled_shader_t *sh = NULL;
		if (az_ir3_compile_spirv(comp, (const uint32_t *)data, sz / 4u, st, entry_name,
		                         &copts, &sh, err, sizeof(err)) != 0) {
			fprintf(stderr, "ERROR: %s\n", err);
			exit_code = 1;
		} else {
			az_ir3_shader_dump_json(sh, stdout);
			if (disasm && sh->disasm)
				fprintf(stderr, "\n--- IR3 DISASM (%s) ---\n%s\n", sh->name, sh->disasm);
			az_compiled_shader_free(sh);
		}
		free(data);
	} else {
		usage(argv[0]);
		exit_code = 2;
	}

	az_ir3_compiler_destroy(comp);
	return exit_code;
}
