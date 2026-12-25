/*
 * AdrenoZero-Metal Group 2 管线桥接实现 (az_pipeline_bridge.c)
 *
 * 完整实现 az_metal_api.h Group 2 全部 22 个符号：
 *   - az_lib_open_metallib / az_lib_open_air / az_lib_retain / az_lib_release
 *   - az_lib_function_count / az_lib_function_name / az_lib_function_type
 *   - az_func_create / az_func_retain / az_func_release / az_func_type / az_func_name / az_func_bitcode
 *   - az_render_pso_create / az_render_pso_retain / az_render_pso_release / az_render_pso_reflection
 *   - az_compute_pso_create / az_compute_pso_retain / az_compute_pso_release / az_compute_pso_reflection
 *   - az_compute_pso_max_threads / az_compute_pso_simd_width / az_compute_pso_static_tg_mem
 * 并向后端 (az_metal_backend) 导出只读 IR3 查询接口：
 *   - az_render_pso_get_ir3 / az_compute_pso_get_ir3
 *
 * 零 Vulkan / 零 Turnip / 零 ObjC / 零 C++，线程安全原子引用计数。
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "az_pipeline_bridge.h"
#include "az_fc_metadata.h"

#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- 与 az_metal_backend/az_core_mem.h 对齐的 4 个设备托管外链符号 -------- */
typedef void (*az_bridge_ext_dtor_fn)(void *ptr);

extern void  az_set_last_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern void  az_dev_set_ir3_compiler(az_dev_t *dev, void *compiler, az_bridge_ext_dtor_fn dtor);
extern void *az_dev_get_ir3_compiler(az_dev_t *dev);
extern void  az_dev_get_shader_cache_dirs(const az_dev_t *dev, const char **out_rw, const char **out_ro);

/* ---- Apple Metal SDK 原始枚举值常量（与 iOS 16.5 Metal.framework 对齐） ---- */
enum {
	AZ_MTL_FUNC_VERTEX   = 1u,
	AZ_MTL_FUNC_FRAGMENT = 2u,
	AZ_MTL_FUNC_KERNEL   = 3u,
	AZ_MTL_FUNC_VISIBLE  = 5u,
};

enum {
	AZ_MTL_TEX_1D         = 0u,
	AZ_MTL_TEX_1D_ARRAY   = 1u,
	AZ_MTL_TEX_2D         = 2u,
	AZ_MTL_TEX_2D_ARRAY   = 3u,
	AZ_MTL_TEX_2D_MS      = 4u,
	AZ_MTL_TEX_CUBE       = 5u,
	AZ_MTL_TEX_CUBE_ARRAY = 6u,
	AZ_MTL_TEX_3D         = 7u,
};

enum {
	AZ_MTL_ACCESS_RO = 0u,
	AZ_MTL_ACCESS_RW = 1u,
	AZ_MTL_ACCESS_WO = 2u,
};

static pthread_mutex_t g_compiler_init_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct az_bridge_compiler_pair {
	az_ir3_compiler_t   *main_c;     /* 主线程建 PSO 专用编译器 */
	az_ir3_compiler_t   *spec_c;     /* 后台异步特化线程独占（懒创建，与 main_c 彻底 0 锁隔离） */
	az_compiler_config_t cfg;        /* 供后台线程懒创建 spec_c 使用 */
	char                *cache_dir;
	char                *seed_dir;
} az_bridge_compiler_pair_t;

static void az_spec_queue_drain_for_pair(const az_bridge_compiler_pair_t *pair);
static char *az_dup_str(const char *s);

/* ---- 紧凑零开销观测日志（stderr -> /dev/console 自动回退，对齐 az_device.m） ---- */
static int            g_bridge_log_fd = -1;
static pthread_once_t g_bridge_log_once = PTHREAD_ONCE_INIT;

static void
az_bridge_log_init(void)
{
	const char *q = getenv("AZ_COMPILER_QUIET");
	if (q != NULL && q[0] == '1' && q[1] == '\0') {
		g_bridge_log_fd = -1;
		return;
	}
	struct stat st_err;
	struct stat st_null;
	int fd = STDERR_FILENO;
	if (fstat(STDERR_FILENO, &st_err) == 0 && stat("/dev/null", &st_null) == 0 &&
	    st_err.st_dev == st_null.st_dev && st_err.st_ino == st_null.st_ino) {
		int cfd = open("/dev/console", O_WRONLY | O_CLOEXEC | O_NOCTTY);
		if (cfd >= 0)
			fd = cfd;
	}
	g_bridge_log_fd = fd;
}

static void
az_bridge_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
az_bridge_log(const char *fmt, ...)
{
	pthread_once(&g_bridge_log_once, az_bridge_log_init);
	if (g_bridge_log_fd < 0 || !fmt)
		return;
	char buf[512];
#ifdef __APPLE__
	const char *pname = getprogname();
#else
	const char *pname = "host";
#endif
	int n = snprintf(buf, sizeof(buf), "[az-metal][%s:%d] ",
	                 pname ? pname : "proc", (int)getpid());
	if (n < 0)
		return;
	size_t off = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
	va_list ap;
	va_start(ap, fmt);
	int m = vsnprintf(buf + off, sizeof(buf) - off, fmt, ap);
	va_end(ap);
	if (m > 0) {
		size_t total = off + (size_t)m;
		if (total >= sizeof(buf) - 1u)
			total = sizeof(buf) - 2u;
		buf[total++] = '\n';
		ssize_t wr = write(g_bridge_log_fd, buf, total);
		(void)wr;
	}
}

/* 进程内原子观测计数器 */
static _Atomic uint32_t g_stat_cold_miss = 0u;
static _Atomic uint32_t g_stat_cold_logged = 0u;
static _Atomic uint64_t g_stat_cold_us = 0u;
static _Atomic uint64_t g_stat_spec_hit = 0u;
static _Atomic uint64_t g_stat_spec_miss = 0u;
static _Atomic uint32_t g_stat_spec_enq = 0u;
static _Atomic uint32_t g_stat_spec_ready = 0u;
static _Atomic uint32_t g_stat_spec_fail = 0u;

static void
az_bridge_compiler_dtor(void *ptr)
{
	az_bridge_compiler_pair_t *pair = (az_bridge_compiler_pair_t *)ptr;
	if (!pair)
		return;
	az_spec_queue_drain_for_pair(pair);
	if (pair->spec_c)
		az_ir3_compiler_destroy(pair->spec_c);
	if (pair->main_c)
		az_ir3_compiler_destroy(pair->main_c);
	free(pair->cache_dir);
	free(pair->seed_dir);
	free(pair);
}

static az_bridge_compiler_pair_t *
az_bridge_get_or_init_pair(az_dev_t *dev)
{
	if (!dev) {
		az_set_last_error("az_pipeline_bridge: null device");
		return NULL;
	}
	az_bridge_compiler_pair_t *pair = (az_bridge_compiler_pair_t *)az_dev_get_ir3_compiler(dev);
	if (pair)
		return pair;

	pthread_mutex_lock(&g_compiler_init_lock);
	pair = (az_bridge_compiler_pair_t *)az_dev_get_ir3_compiler(dev);
	if (!pair) {
		const char *rw_dir = NULL;
		const char *ro_dir = NULL;
		az_dev_get_shader_cache_dirs(dev, &rw_dir, &ro_dir);

		pair = (az_bridge_compiler_pair_t *)calloc(1u, sizeof(*pair));
		if (!pair) {
			pthread_mutex_unlock(&g_compiler_init_lock);
			az_set_last_error("az_pipeline_bridge: out of memory");
			return NULL;
		}
		if (rw_dir && rw_dir[0])
			pair->cache_dir = az_dup_str(rw_dir);
		if (ro_dir && ro_dir[0])
			pair->seed_dir = az_dup_str(ro_dir);
		pair->cfg.cache_dir = pair->cache_dir;
		pair->cfg.cache_seed_dir = pair->seed_dir;
		pair->cfg.push_ubo_with_preamble = false;
		pair->cfg.storage_16bit = false;
		pair->cfg.storage_8bit = false;
		pair->cfg.lower_base_vertex = false;
		pair->cfg.use_bindless = false;

		char err[256] = {0};
		pair->main_c = az_ir3_compiler_create(AZ_IR3_CHIP_ID_A740, &pair->cfg, err, sizeof(err));
		if (!pair->main_c) {
			free(pair->cache_dir);
			free(pair->seed_dir);
			free(pair);
			pthread_mutex_unlock(&g_compiler_init_lock);
			az_set_last_error("az_ir3_compiler_create failed: %s", err[0] ? err : "unknown");
			return NULL;
		}
		az_dev_set_ir3_compiler(dev, pair, az_bridge_compiler_dtor);
	}
	pthread_mutex_unlock(&g_compiler_init_lock);
	return pair;
}

static uint32_t
az_mtl_func_type_from_stage(az_shader_stage_t st)
{
	switch (st) {
	case AZ_STAGE_VERTEX:   return AZ_MTL_FUNC_VERTEX;
	case AZ_STAGE_FRAGMENT: return AZ_MTL_FUNC_FRAGMENT;
	case AZ_STAGE_COMPUTE:  return AZ_MTL_FUNC_KERNEL;
	case AZ_STAGE_VISIBLE:  return AZ_MTL_FUNC_VISIBLE;
	default:                return 0u;
	}
}

static uint32_t
az_mtl_tex_type_from_dim(az_tex_dim_t dim, bool is_array)
{
	switch (dim) {
	case AZ_TEX_DIM_1D:   return is_array ? AZ_MTL_TEX_1D_ARRAY : AZ_MTL_TEX_1D;
	case AZ_TEX_DIM_2D:   return is_array ? AZ_MTL_TEX_2D_ARRAY : AZ_MTL_TEX_2D;
	case AZ_TEX_DIM_3D:   return AZ_MTL_TEX_3D;
	case AZ_TEX_DIM_CUBE: return is_array ? AZ_MTL_TEX_CUBE_ARRAY : AZ_MTL_TEX_CUBE;
	case AZ_TEX_DIM_MS:   return AZ_MTL_TEX_2D_MS;
	default:              return AZ_MTL_TEX_2D;
	}
}

static uint32_t
az_reflect_kind_from_res(az_resource_kind_t k)
{
	switch (k) {
	case AZ_RES_CONSTANT_BUFFER:    return AZ_REFLECT_CONSTANT_BUFFER;
	case AZ_RES_DEVICE_BUFFER:      return AZ_REFLECT_DEVICE_BUFFER;
	case AZ_RES_THREADGROUP_BUFFER: return AZ_REFLECT_THREADGROUP_BUFFER;
	case AZ_RES_TEXTURE:            return AZ_REFLECT_TEXTURE;
	case AZ_RES_IMAGE:              return AZ_REFLECT_IMAGE;
	case AZ_RES_SAMPLER:            return AZ_REFLECT_SAMPLER;
	default:                        return AZ_REFLECT_CONSTANT_BUFFER;
	}
}

static char *
az_dup_str(const char *s)
{
	if (!s)
		return NULL;
	size_t n = strlen(s);
	char *p = (char *)malloc(n + 1u);
	if (p)
		memcpy(p, s, n + 1u);
	return p;
}

static void
az_copy_cstr(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0u)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_sz)
		n = dst_sz - 1u;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* ============================================================================
 * 内部对象定义
 * ============================================================================ */

struct az_lib {
	_Atomic uint32_t ref_count;
	_Atomic(struct az_fc_metadata *) *fc_tables;
	az_dev_t *       dev;
	uint8_t *        backing;      /* 深拷贝原始 .metallib 或裸 AIR bitcode 字节 */
	size_t           backing_size;
	bool             is_raw_air;
	az_metallib_t    parsed;       /* is_raw_air == false 时有效 */
};

typedef struct az_owned_func_const {
	uint32_t index;
	uint32_t data_type;
	char *   name;
	uint8_t  bytes[32];
	uint32_t byte_len;
} az_owned_func_const_t;

struct az_func {
	_Atomic uint32_t       ref_count;
	uint32_t               library_slot;
	az_lib_t *             lib;
	char *                 name;
	uint32_t               mtl_type;
	const void *           bitcode;        /* 指向 lib->backing 内部切片 */
	size_t                 bitcode_size;
	bool                   pass_entry_name;
	bool                   zero_missing_consts;
	az_owned_func_const_t *consts;
	uint32_t               const_count;
};

#define AZ_SPEC_MAX_VARIANTS     64u
#define AZ_SPEC_MAX_BUF_BYTES    256u
#define AZ_SPEC_MIN_UBER_DWORDS  2048u

enum {
	AZ_SPEC_EMPTY   = 0u,
	AZ_SPEC_PENDING = 1u,
	AZ_SPEC_READY   = 2u,
	AZ_SPEC_FAILED  = 3u,
};

typedef struct az_spec_entry {
	_Atomic uint8_t       state;
	uint8_t               key[AZ_SPEC_MAX_BUF_BYTES];
	az_compiled_shader_t *fs;
	az_stage_linkage_t    linkage;
} az_spec_entry_t;

struct az_render_pso {
	_Atomic uint32_t           ref_count;
	az_dev_t *                 dev;
	az_bridge_compiler_pair_t *compiler_pair;
	az_render_pso_desc_t       desc;
	char *                     label_copy;
	az_compiled_shader_t *     vs;
	az_compiled_shader_t *     fs;
	az_stage_linkage_t         linkage;
	bool                       has_linkage;
	az_shader_res_t *          vs_res;
	uint32_t                   vs_res_count;
	az_shader_res_t *          fs_res;
	uint32_t                   fs_res_count;
	/* 运行期 Uber Fragment Shader 异步常量缓冲特化表（256-bit NIR 自动有效字节掩码） */
	bool                       spec_eligible;
	uint32_t                   spec_binding;
	uint32_t                   spec_size;
	uint8_t                    spec_byte_mask[32];
	uint32_t                   spec_mask_bytes;
	uint32_t                   spec_count;
	pthread_mutex_t            spec_lock;
	az_spec_entry_t *          spec_entries;
};

struct az_compute_pso {
	_Atomic uint32_t      ref_count;
	az_dev_t *            dev;
	az_compute_pso_desc_t desc;
	char *                label_copy;
	az_compiled_shader_t *cs;
	az_shader_res_t *     cs_res;
	uint32_t              cs_res_count;
	uint32_t              max_threads;
	uint32_t              simd_width;
	uint32_t              static_tg_mem;
};

/* ============================================================================
 * 1. Library API
 * ============================================================================ */

static bool
az_lib_init_fc_tables(az_lib_t *lib)
{
	uint32_t count = lib->is_raw_air ? 1u : lib->parsed.num_functions;
	if (count) {
		lib->fc_tables = calloc(count, sizeof(*lib->fc_tables));
		if (!lib->fc_tables) {
			az_set_last_error("out of memory creating AIR reflection slots");
			return false;
		}
		for (uint32_t i = 0; i < count; i++)
			atomic_init(&lib->fc_tables[i], NULL);
	}
	return true;
}

az_lib_t *
az_lib_open_metallib(az_dev_t *dev, const void *bytes, size_t size)
{
	if (!bytes || size < 4u) {
		az_set_last_error("az_lib_open_metallib: empty or null metallib data");
		return NULL;
	}
	az_lib_t *lib = (az_lib_t *)calloc(1u, sizeof(*lib));
	if (!lib) {
		az_set_last_error("az_lib_open_metallib: out of memory");
		return NULL;
	}
	lib->backing = (uint8_t *)malloc(size);
	if (!lib->backing) {
		free(lib);
		az_set_last_error("az_lib_open_metallib: out of memory copying %zu bytes", size);
		return NULL;
	}
	memcpy(lib->backing, bytes, size);
	lib->backing_size = size;
	lib->dev = dev;
	lib->is_raw_air = false;

	char err[256] = {0};
	if (az_metallib_parse(lib->backing, lib->backing_size, &lib->parsed, err, sizeof(err)) != 0) {
		az_set_last_error("az_lib_open_metallib: %s", err[0] ? err : "parse failed");
		free(lib->backing);
		free(lib);
		return NULL;
	}
	if (!az_lib_init_fc_tables(lib)) {
		az_metallib_free(&lib->parsed);
		free(lib->backing);
		free(lib);
		return NULL;
	}
	atomic_init(&lib->ref_count, 1u);
	return lib;
}

az_lib_t *
az_lib_open_air(az_dev_t *dev, const void *bitcode, size_t size)
{
	if (!bitcode || size < 4u) {
		az_set_last_error("az_lib_open_air: empty or null bitcode");
		return NULL;
	}
	/* 若误传完整 MTLB/Universal 容器，自动容错走 metallib 解析 */
	const uint8_t *b = (const uint8_t *)bitcode;
	if ((memcmp(b, "MTLB", 4u) == 0) ||
	    (size >= 8u && b[0] == 0xCAu && b[1] == 0xFEu && b[2] == 0xBAu && b[3] == 0xBEu)) {
		return az_lib_open_metallib(dev, bitcode, size);
	}

	az_lib_t *lib = (az_lib_t *)calloc(1u, sizeof(*lib));
	if (!lib) {
		az_set_last_error("az_lib_open_air: out of memory");
		return NULL;
	}
	lib->backing = (uint8_t *)malloc(size);
	if (!lib->backing) {
		free(lib);
		az_set_last_error("az_lib_open_air: out of memory copying %zu bytes", size);
		return NULL;
	}
	memcpy(lib->backing, bitcode, size);
	lib->backing_size = size;
	lib->dev = dev;
	lib->is_raw_air = true;
	if (!az_lib_init_fc_tables(lib)) {
		free(lib->backing);
		free(lib);
		return NULL;
	}
	atomic_init(&lib->ref_count, 1u);
	return lib;
}

void
az_lib_retain(az_lib_t *lib)
{
	if (lib)
		atomic_fetch_add_explicit(&lib->ref_count, 1u, memory_order_relaxed);
}

void
az_lib_release(az_lib_t *lib)
{
	if (!lib)
		return;
	if (atomic_fetch_sub_explicit(&lib->ref_count, 1u, memory_order_acq_rel) == 1u) {
		uint32_t count = lib->is_raw_air ? 1u : lib->parsed.num_functions;
		for (uint32_t i = 0; i < count; i++)
			az_fc_metadata_free(atomic_load_explicit(&lib->fc_tables[i], memory_order_relaxed));
		free(lib->fc_tables);
		if (!lib->is_raw_air)
			az_metallib_free(&lib->parsed);
		free(lib->backing);
		free(lib);
	}
}

uint32_t
az_lib_function_count(const az_lib_t *lib)
{
	if (!lib)
		return 0u;
	if (lib->is_raw_air)
		return 1u;
	return lib->parsed.num_functions;
}

const char *
az_lib_function_name(const az_lib_t *lib, uint32_t index)
{
	if (!lib)
		return NULL;
	if (lib->is_raw_air)
		return index == 0u ? "main" : NULL;
	if (index >= lib->parsed.num_functions)
		return NULL;
	return lib->parsed.functions[index].name;
}

uint32_t
az_lib_function_type(const az_lib_t *lib, uint32_t index)
{
	if (!lib)
		return 0u;
	if (lib->is_raw_air)
		return index == 0u ? AZ_MTL_FUNC_KERNEL : 0u;
	if (index >= lib->parsed.num_functions)
		return 0u;
	return az_mtl_func_type_from_stage(lib->parsed.functions[index].stage);
}

/* ============================================================================
 * 2. Function API
 * ============================================================================ */

az_func_t *
az_func_create(az_lib_t *lib, const char *name, const az_func_const_t *consts,
               uint32_t const_count, bool zero_missing_consts)
{
	if (!lib) {
		az_set_last_error("az_func_create: null library");
		return NULL;
	}

	const void *bc = NULL;
	size_t bc_size = 0u;
	uint32_t mtl_type = 0u;
	const char *resolved_name = name;
	uint32_t library_slot = 0;
	bool pass_entry_name = false;

	if (lib->is_raw_air) {
		bc = lib->backing;
		bc_size = lib->backing_size;
		mtl_type = AZ_MTL_FUNC_KERNEL;
		resolved_name = (name && name[0]) ? name : "main";
		pass_entry_name = (name && name[0]) ? true : false;
	} else {
		if (!name || !name[0]) {
			az_set_last_error("az_func_create: empty function name");
			return NULL;
		}
		uint32_t found = lib->parsed.num_functions;
		for (uint32_t i = 0u; i < lib->parsed.num_functions; i++) {
			if (strcmp(lib->parsed.functions[i].name, name) == 0) {
				found = i;
				break;
			}
		}
		if (found == lib->parsed.num_functions) {
			az_set_last_error("az_func_create: function '%s' not found in library (%u funcs)",
			                  name, lib->parsed.num_functions);
			return NULL;
		}
		const az_metallib_func_t *mf = &lib->parsed.functions[found];
		library_slot = found;
		bc = mf->bitcode;
		bc_size = mf->bitcode_size;
		mtl_type = az_mtl_func_type_from_stage(mf->stage);
		resolved_name = mf->name;
		pass_entry_name = false;
	}

	if (!bc || bc_size == 0u) {
		az_set_last_error("az_func_create: function '%s' has empty bitcode",
		                  resolved_name ? resolved_name : "");
		return NULL;
	}

	az_func_t *fn = (az_func_t *)calloc(1u, sizeof(*fn));
	if (!fn) {
		az_set_last_error("az_func_create: out of memory");
		return NULL;
	}
	fn->name = az_dup_str(resolved_name);
	if (!fn->name) {
		free(fn);
		az_set_last_error("az_func_create: out of memory copying name");
		return NULL;
	}

	if (consts && const_count > 0u) {
		fn->consts = (az_owned_func_const_t *)calloc(const_count, sizeof(*fn->consts));
		if (!fn->consts) {
			free(fn->name);
			free(fn);
			az_set_last_error("az_func_create: out of memory copying constants");
			return NULL;
		}
		fn->const_count = const_count;
		for (uint32_t i = 0u; i < const_count; i++) {
			fn->consts[i].index = consts[i].index;
			fn->consts[i].data_type = consts[i].data_type;
			fn->consts[i].byte_len = consts[i].byte_len <= 32u ? consts[i].byte_len : 32u;
			if (fn->consts[i].byte_len > 0u)
				memcpy(fn->consts[i].bytes, consts[i].bytes, fn->consts[i].byte_len);
			if (consts[i].name)
				fn->consts[i].name = az_dup_str(consts[i].name);
		}
	}

	az_lib_retain(lib);
	fn->lib = lib;
	fn->library_slot = library_slot;
	fn->mtl_type = mtl_type;
	fn->bitcode = bc;
	fn->bitcode_size = bc_size;
	fn->pass_entry_name = pass_entry_name;
	fn->zero_missing_consts = zero_missing_consts;
	atomic_init(&fn->ref_count, 1u);
	return fn;
}

void
az_func_retain(az_func_t *fn)
{
	if (fn)
		atomic_fetch_add_explicit(&fn->ref_count, 1u, memory_order_relaxed);
}

void
az_func_release(az_func_t *fn)
{
	if (!fn)
		return;
	if (atomic_fetch_sub_explicit(&fn->ref_count, 1u, memory_order_acq_rel) == 1u) {
		if (fn->consts) {
			for (uint32_t i = 0u; i < fn->const_count; i++)
				free(fn->consts[i].name);
			free(fn->consts);
		}
		free(fn->name);
		az_lib_release(fn->lib);
		free(fn);
	}
}

uint32_t
az_func_type(const az_func_t *fn)
{
	return fn ? fn->mtl_type : 0u;
}

const char *
az_func_name(const az_func_t *fn)
{
	return fn ? fn->name : NULL;
}

const void *
az_func_bitcode(const az_func_t *fn, size_t *out_size)
{
	if (!fn) {
		if (out_size)
			*out_size = 0u;
		return NULL;
	}
	if (out_size)
		*out_size = fn->bitcode_size;
	return fn->bitcode;
}

/* ============================================================================
 * 3. 编译与反射转换辅助
 * ============================================================================ */

static const struct az_fc_metadata *
az_lib_fc_table(const az_func_t *fn)
{
	_Atomic(struct az_fc_metadata *) *slot = &fn->lib->fc_tables[fn->library_slot];
	struct az_fc_metadata *ready = atomic_load_explicit(slot, memory_order_acquire);
	if (ready)
		return ready;
	struct az_fc_metadata *new_table = az_fc_metadata_read(fn->bitcode, fn->bitcode_size);
	if (!new_table)
		return NULL;
	/* Concurrent first users may parse independently. The immutable winner
	 * stays alive until the final library reference is released. */
	if (!atomic_compare_exchange_strong_explicit(slot, &ready, new_table,
	                                             memory_order_acq_rel, memory_order_acquire)) {
		az_fc_metadata_free(new_table);
		return ready;
	}
	return new_table;
}

static bool
az_find_fc_index(const struct az_fc_metadata *table, const char *name, uint32_t *index)
{
	for (unsigned i = 0; i < table->count; i++) {
		const struct az_fc_declaration *decl = &table->declarations[i];
		if (decl->name && !strcmp(decl->name, name)) {
			*index = decl->named_index;
			return true;
		}
	}
	return false;
}

static int
az_bridge_constants(const az_func_t *fn, az_function_constant_t **out, uint32_t *n)
{
	bool need_table = fn->zero_missing_consts;
	for (uint32_t i = 0; !need_table && i < fn->const_count; i++)
		need_table = fn->consts[i].name && fn->consts[i].name[0];
	const struct az_fc_metadata *table = need_table ? az_lib_fc_table(fn) : NULL;
	if (need_table && !table) {
		az_set_last_error("could not read AIR function constant metadata for '%s'", fn->name);
		return -1;
	}
	uint32_t defaults = fn->zero_missing_consts ? table->count : 0;
	if (fn->const_count > UINT32_MAX - defaults) {
		az_set_last_error("too many function constants");
		return -1;
	}
	uint32_t capacity = defaults + fn->const_count;
	if (!capacity)
		return 0;
	az_function_constant_t *values = calloc(capacity, sizeof(*values));
	if (!values) {
		az_set_last_error("out of memory preparing function constants");
		return -1;
	}
	uint32_t count = 0;
	for (uint32_t i = 0; i < defaults; i++) {
		const struct az_fc_declaration *decl = &table->declarations[i];
		if (decl->has_default) {
			values[count].index = decl->default_index;
			values[count++].supplied = true;
		}
	}
	for (uint32_t i = 0; i < fn->const_count; i++) {
		const az_owned_func_const_t *given = &fn->consts[i];
		uint32_t index = given->index;
		if (given->name && given->name[0] && !az_find_fc_index(table, given->name, &index))
			continue;
		uint32_t dest = 0;
		while (dest < count && values[dest].index != index)
			dest++;
		if (dest == count)
			count++;
		values[dest].index = index;
		values[dest].bits = 0;
		values[dest].supplied = true;
		size_t bytes = given->byte_len < sizeof(values[dest].bits) ? given->byte_len : sizeof(values[dest].bits);
		memcpy(&values[dest].bits, given->bytes, bytes);
	}
	*out = values;
	*n = count;
	return 0;
}

static int
az_bridge_compile_func_ex(az_ir3_compiler_t *compiler, const az_func_t *fn,
                          az_func_t *const *linked_fns, uint32_t linked_count,
                          uint32_t fs_ibo_base,
                          uint32_t known_buf_binding, const void *known_buf_bytes,
                          size_t known_buf_size, const uint8_t *known_buf_mask,
                          az_compiled_shader_t **out_shader)
{
	if (!compiler || !fn || !out_shader)
		return -1;
	*out_shader = NULL;

	az_function_constant_t *fc_arr = NULL;
	uint32_t fc_cnt = 0;
	if (az_bridge_constants(fn, &fc_arr, &fc_cnt))
		return -1;

	az_compile_options_t opts;
	memset(&opts, 0, sizeof(opts));
	opts.constants = fc_arr;
	opts.num_constants = fc_cnt;
	opts.fs_ibo_base = fs_ibo_base;
	opts.allow_preamble_retry = true;
	opts.enable_disasm = false;
	opts.bypass_cache = false;
	if (known_buf_bytes && known_buf_size > 0u) {
		opts.known_buf_binding = known_buf_binding;
		opts.known_buf_bytes = known_buf_bytes;
		opts.known_buf_size = known_buf_size;
		opts.known_buf_mask = known_buf_mask;
	}

	char err[256] = {0};
	int rc;
	if (linked_fns && linked_count > 0u) {
		az_linked_func_t *lf = (az_linked_func_t *)calloc(linked_count, sizeof(*lf));
		if (!lf) {
			free(fc_arr);
			az_set_last_error("az_bridge_compile_func: out of memory allocating linked list");
			return -1;
		}
		uint32_t valid_n = 0u;
		for (uint32_t i = 0u; i < linked_count; i++) {
			if (!linked_fns[i] || !linked_fns[i]->bitcode || linked_fns[i]->bitcode_size == 0u)
				continue;
			lf[valid_n].name = linked_fns[i]->name;
			lf[valid_n].bitcode = linked_fns[i]->bitcode;
			lf[valid_n].bitcode_size = linked_fns[i]->bitcode_size;
			valid_n++;
		}
		rc = az_ir3_compile_air_linked(compiler, fn->bitcode, fn->bitcode_size,
		                               fn->pass_entry_name ? fn->name : NULL,
		                               lf, valid_n, &opts, out_shader, err, sizeof(err));
		free(lf);
	} else {
		rc = az_ir3_compile_air(compiler, fn->bitcode, fn->bitcode_size,
		                        fn->pass_entry_name ? fn->name : NULL,
		                        &opts, out_shader, err, sizeof(err));
	}
	free(fc_arr);
	if (rc != 0) {
		az_set_last_error("az_ir3_compile_air('%s') failed (%d): %s",
		                  fn->name ? fn->name : "", rc, err[0] ? err : "unknown");
		return rc;
	}
	return 0;
}

static void
az_bridge_note_cold_compile(const az_func_t *fn, const az_compiled_shader_t *sh)
{
	if (!sh || sh->from_cache)
		return;
	uint32_t n = atomic_fetch_add_explicit(&g_stat_cold_miss, 1u, memory_order_relaxed) + 1u;
	atomic_fetch_add_explicit(&g_stat_cold_us, sh->compile_time_us, memory_order_relaxed);

	bool important = (n <= 16u) || (sh->compile_time_us >= 15000u);
	if (!important)
		return;
	uint32_t logged = atomic_fetch_add_explicit(&g_stat_cold_logged, 1u, memory_order_relaxed) + 1u;
	if (logged > 32u)
		return;

	char fc_str[128];
	size_t fpos = 0u;
	fc_str[0] = '\0';
	if (fn && fn->const_count > 0u && fn->consts) {
		uint32_t shown = 0u;
		for (uint32_t i = 0u; i < fn->const_count && fpos + 24u < sizeof(fc_str); i++) {
			uint64_t val = 0ULL;
			uint32_t nb = fn->consts[i].byte_len <= 8u ? fn->consts[i].byte_len : 8u;
			if (nb > 0u)
				memcpy(&val, fn->consts[i].bytes, nb);
			if (val == 0ULL && fn->const_count > 4u)
				continue;
			int w;
			if (fn->consts[i].name && fn->consts[i].name[0]) {
				w = snprintf(fc_str + fpos, sizeof(fc_str) - fpos, "%s%s=%" PRIu64,
				             shown ? "," : "", fn->consts[i].name, val);
			} else {
				w = snprintf(fc_str + fpos, sizeof(fc_str) - fpos, "%s%u=%" PRIu64,
				             shown ? "," : "", fn->consts[i].index, val);
			}
			if (w > 0 && fpos + (size_t)w < sizeof(fc_str))
				fpos += (size_t)w;
			if (++shown >= 6u) {
				if (i + 1u < fn->const_count && fpos + 4u < sizeof(fc_str)) {
					memcpy(fc_str + fpos, ",..", 4u);
					fpos += 3u;
				}
				break;
			}
		}
	}
	const char *st = (sh->stage == AZ_STAGE_VERTEX)   ? "VS" :
	                 (sh->stage == AZ_STAGE_FRAGMENT) ? "FS" :
	                 (sh->stage == AZ_STAGE_COMPUTE)  ? "CS" : "?";
	uint32_t mbytes = 0u;
	if (sh->spec_buf_slot >= 0) {
		for (uint32_t b = 0u; b < 32u; b++)
			mbytes += (uint32_t)__builtin_popcount((unsigned)sh->spec_byte_mask[b]);
	}
	az_bridge_log("compiler cold_miss #%u: '%s' stage=%s fc=%u(%s) dw=%u pvt=%u fb=%d time=%.1fms spec=(slot=%d,sz=%u,maskB=%u)",
	              n, (fn && fn->name) ? fn->name : sh->name, st,
	              fn ? fn->const_count : 0u, fc_str, sh->bin_dwords, sh->pvtmem_size,
	              (int)sh->fb_read, (double)sh->compile_time_us / 1000.0,
	              (int)sh->spec_buf_slot, (unsigned)sh->spec_buf_size, mbytes);
}

static int
az_bridge_compile_func(az_ir3_compiler_t *compiler, const az_func_t *fn,
                       az_func_t *const *linked_fns, uint32_t linked_count,
                       uint32_t fs_ibo_base, az_compiled_shader_t **out_shader)
{
	int rc = az_bridge_compile_func_ex(compiler, fn, linked_fns, linked_count,
	                                   fs_ibo_base, 0u, NULL, 0u, NULL, out_shader);
	if (rc == 0 && out_shader && *out_shader)
		az_bridge_note_cold_compile(fn, *out_shader);
	return rc;
}

/* ---- 异步 Uber Fragment Shader 后台特化工作队列（纯 POSIX，4 MiB 栈，独占 spec_c） ---- */
#define AZ_SPEC_QUEUE_CAP 64u

typedef struct az_spec_job {
	az_render_pso_t *          pso;
	az_bridge_compiler_pair_t *pair;
	uint32_t                   slot_idx;
} az_spec_job_t;

static pthread_mutex_t g_spec_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_spec_q_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_spec_q_done_cond = PTHREAD_COND_INITIALIZER;
static az_spec_job_t   g_spec_q[AZ_SPEC_QUEUE_CAP];
static uint32_t        g_spec_q_head = 0u;
static uint32_t        g_spec_q_tail = 0u;
static uint32_t        g_spec_q_count = 0u;
static bool            g_spec_worker_started = false;
static const az_bridge_compiler_pair_t *g_spec_active_pair = NULL;

static bool
az_spec_disabled(void)
{
	const char *e = getenv("AZ_NO_SPEC");
	return (e != NULL && e[0] == '1' && e[1] == '\0');
}

static void *
az_spec_worker_main(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&g_spec_q_lock);
		while (g_spec_q_count == 0u)
			pthread_cond_wait(&g_spec_q_cond, &g_spec_q_lock);

		az_spec_job_t job = g_spec_q[g_spec_q_head];
		g_spec_q_head = (g_spec_q_head + 1u) % AZ_SPEC_QUEUE_CAP;
		g_spec_q_count--;
		g_spec_active_pair = job.pair;
		pthread_mutex_unlock(&g_spec_q_lock);

		az_render_pso_t *pso = job.pso;
		az_spec_entry_t *ent = &pso->spec_entries[job.slot_idx];
		uint8_t key_copy[AZ_SPEC_MAX_BUF_BYTES];
		memcpy(key_copy, ent->key, pso->spec_size);

		/* 后台工作线程独占 spec_c（懒初始化，与主线程 main_c 彻底零锁争用） */
		if (job.pair && !job.pair->spec_c) {
			char cerr[256] = {0};
			job.pair->spec_c = az_ir3_compiler_create(AZ_IR3_CHIP_ID_A740,
			                                          &job.pair->cfg, cerr, sizeof(cerr));
		}
		az_ir3_compiler_t *sc = (job.pair && job.pair->spec_c) ? job.pair->spec_c : NULL;

		az_compiled_shader_t *spec_fs = NULL;
		az_stage_linkage_t spec_link;
		memset(&spec_link, 0, sizeof(spec_link));
		bool ok = false;

		if (sc && az_bridge_compile_func_ex(sc, pso->desc.fragment_fn,
		                                    NULL, 0u, pso->vs->num_ibos,
		                                    pso->spec_binding, key_copy, pso->spec_size,
		                                    pso->spec_byte_mask, &spec_fs) == 0 && spec_fs != NULL) {
			char lerr[128] = {0};
			if (az_ir3_link_vs_fs(pso->vs, spec_fs, &spec_link, lerr, sizeof(lerr)) == 0) {
				ok = true;
			} else {
				az_compiled_shader_free(spec_fs);
				spec_fs = NULL;
			}
		}

		pthread_mutex_lock(&pso->spec_lock);
		if (ok) {
			ent->fs = spec_fs;
			ent->linkage = spec_link;
			atomic_store_explicit(&ent->state, (uint8_t)AZ_SPEC_READY, memory_order_release);
		} else {
			atomic_store_explicit(&ent->state, (uint8_t)AZ_SPEC_FAILED, memory_order_release);
		}
		pthread_mutex_unlock(&pso->spec_lock);

		if (ok) {
			uint32_t rdy = atomic_fetch_add_explicit(&g_stat_spec_ready, 1u, memory_order_relaxed) + 1u;
			if (rdy <= 16u) {
				az_bridge_log("spec ready #%u: '%s' slot=%u maskB=%u dw=%u->%u pvt=%u->%u fb=%d->%d time=%.1fms cache=%d",
				              rdy,
				              (pso->desc.fragment_fn && pso->desc.fragment_fn->name)
				                  ? pso->desc.fragment_fn->name : pso->fs->name,
				              pso->spec_binding, pso->spec_mask_bytes,
				              pso->fs->bin_dwords, spec_fs->bin_dwords,
				              pso->fs->pvtmem_size, spec_fs->pvtmem_size,
				              (int)pso->fs->fb_read, (int)spec_fs->fb_read,
				              (double)spec_fs->compile_time_us / 1000.0,
				              (int)spec_fs->from_cache);
			}
		} else {
			atomic_fetch_add_explicit(&g_stat_spec_fail, 1u, memory_order_relaxed);
		}

		az_render_pso_release(pso);

		pthread_mutex_lock(&g_spec_q_lock);
		g_spec_active_pair = NULL;
		pthread_cond_broadcast(&g_spec_q_done_cond);
		pthread_mutex_unlock(&g_spec_q_lock);
	}
	return NULL;
}

static bool
az_spec_enqueue(az_render_pso_t *pso, uint32_t slot_idx)
{
	pthread_mutex_lock(&g_spec_q_lock);
	if (!g_spec_worker_started) {
		pthread_attr_t attr;
		if (pthread_attr_init(&attr) == 0) {
			(void)pthread_attr_setstacksize(&attr, 4u * 1024u * 1024u);
			(void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			pthread_t tid;
			if (pthread_create(&tid, &attr, az_spec_worker_main, NULL) == 0)
				g_spec_worker_started = true;
			pthread_attr_destroy(&attr);
		}
	}
	if (!g_spec_worker_started || g_spec_q_count >= AZ_SPEC_QUEUE_CAP) {
		pthread_mutex_unlock(&g_spec_q_lock);
		return false;
	}
	az_render_pso_retain(pso);
	g_spec_q[g_spec_q_tail].pso = pso;
	g_spec_q[g_spec_q_tail].pair = pso->compiler_pair;
	g_spec_q[g_spec_q_tail].slot_idx = slot_idx;
	g_spec_q_tail = (g_spec_q_tail + 1u) % AZ_SPEC_QUEUE_CAP;
	g_spec_q_count++;
	atomic_fetch_add_explicit(&g_stat_spec_enq, 1u, memory_order_relaxed);
	pthread_cond_signal(&g_spec_q_cond);
	pthread_mutex_unlock(&g_spec_q_lock);
	return true;
}

static void
az_spec_queue_drain_for_pair(const az_bridge_compiler_pair_t *pair)
{
	if (!pair)
		return;
	az_render_pso_t *dropped[AZ_SPEC_QUEUE_CAP];
	uint32_t ndropped = 0u;

	pthread_mutex_lock(&g_spec_q_lock);
	/* 取消排队中尚未开编的同 pair 任务 */
	uint32_t kept = 0u;
	az_spec_job_t new_q[AZ_SPEC_QUEUE_CAP];
	for (uint32_t i = 0u; i < g_spec_q_count; i++) {
		az_spec_job_t j = g_spec_q[(g_spec_q_head + i) % AZ_SPEC_QUEUE_CAP];
		if (j.pair == pair) {
			dropped[ndropped++] = j.pso;
		} else {
			new_q[kept++] = j;
		}
	}
	for (uint32_t i = 0u; i < kept; i++)
		g_spec_q[i] = new_q[i];
	g_spec_q_head = 0u;
	g_spec_q_tail = kept % AZ_SPEC_QUEUE_CAP;
	g_spec_q_count = kept;

	/* 等待正在执行中的同 pair 单任务彻底结束 */
	while (g_spec_active_pair == pair)
		pthread_cond_wait(&g_spec_q_done_cond, &g_spec_q_lock);
	pthread_mutex_unlock(&g_spec_q_lock);

	for (uint32_t i = 0u; i < ndropped; i++)
		az_render_pso_release(dropped[i]);
}

static az_shader_res_t *
az_bridge_build_reflection_res(const az_compiled_shader_t *s, uint32_t *out_count)
{
	*out_count = 0u;
	if (!s || s->num_resources == 0u)
		return NULL;

	az_shader_res_t *arr = (az_shader_res_t *)calloc(s->num_resources, sizeof(*arr));
	if (!arr)
		return NULL;

	for (uint32_t i = 0u; i < s->num_resources; i++) {
		const az_resource_binding_t *src = &s->resources[i];
		az_shader_res_t *dst = &arr[i];

		dst->kind = az_reflect_kind_from_res(src->kind);
		dst->metal_index = src->index;
		dst->hw_slot = src->index;
		if (s->stage == AZ_STAGE_FRAGMENT &&
		    (src->kind == AZ_RES_DEVICE_BUFFER || src->kind == AZ_RES_IMAGE)) {
			dst->hw_slot = src->index + s->fs_ibo_base;
		}
		dst->data_type = 0u;
		dst->texture_type = (src->kind == AZ_RES_TEXTURE || src->kind == AZ_RES_IMAGE)
		                    ? az_mtl_tex_type_from_dim(src->tex_dim, src->tex_is_array)
		                    : 0u;
		if (src->kind == AZ_RES_THREADGROUP_BUFFER) {
			dst->access = AZ_MTL_ACCESS_RW;
		} else if (src->read && src->write) {
			dst->access = AZ_MTL_ACCESS_RW;
		} else if (src->write) {
			dst->access = AZ_MTL_ACCESS_WO;
		} else {
			dst->access = AZ_MTL_ACCESS_RO;
		}
		dst->size_bytes = src->size_bytes;
		az_copy_cstr(dst->name, sizeof(dst->name), src->name);
	}
	*out_count = s->num_resources;
	return arr;
}

/* ============================================================================
 * 4. Render PSO API
 * ============================================================================ */

az_render_pso_t *
az_render_pso_create(az_dev_t *dev, const az_render_pso_desc_t *desc)
{
	if (!dev || !desc || !desc->vertex_fn) {
		az_set_last_error("az_render_pso_create: invalid device, descriptor, or vertex_fn");
		return NULL;
	}
	az_bridge_compiler_pair_t *pair = az_bridge_get_or_init_pair(dev);
	if (!pair || !pair->main_c)
		return NULL;
	az_ir3_compiler_t *compiler = pair->main_c;

	az_compiled_shader_t *vs = NULL;
	if (az_bridge_compile_func(compiler, desc->vertex_fn,
	                           desc->vertex_linked, desc->vertex_linked_count, 0u, &vs) != 0)
		return NULL;

	az_compiled_shader_t *fs = NULL;
	az_stage_linkage_t linkage;
	memset(&linkage, 0, sizeof(linkage));
	bool has_linkage = false;

	if (desc->fragment_fn) {
		uint32_t fs_ibo_base = vs->num_ibos;
		if (az_bridge_compile_func(compiler, desc->fragment_fn,
		                           desc->fragment_linked, desc->fragment_linked_count,
		                           fs_ibo_base, &fs) != 0) {
			az_compiled_shader_free(vs);
			return NULL;
		}
	} else {
		/* 对齐 Mesa Turnip dev->empty_fs：A740 严禁绑定 SP_FS_CONFIG=0 无效 FS，
		 * fragmentFunction==nil 时自动挂载真编译最小空 FS (constlen>=4, end; nop) 并完成完整 VPC 链接，
		 * 同时保留 pso->desc.fragment_fn==NULL 供后端按需置位 FS_DISABLE。 */
		char eerr[256] = {0};
		if (az_ir3_compile_empty_fs(compiler, &fs, eerr, sizeof(eerr)) != 0) {
			az_set_last_error("az_ir3_compile_empty_fs failed: %s", eerr[0] ? eerr : "unknown");
			az_compiled_shader_free(vs);
			return NULL;
		}
	}

	{
		char lerr[256] = {0};
		if (az_ir3_link_vs_fs(vs, fs, &linkage, lerr, sizeof(lerr)) != 0) {
			az_set_last_error("az_ir3_link_vs_fs failed: %s", lerr[0] ? lerr : "unknown");
			az_compiled_shader_free(fs);
			az_compiled_shader_free(vs);
			return NULL;
		}
		has_linkage = true;
	}

	az_render_pso_t *pso = (az_render_pso_t *)calloc(1u, sizeof(*pso));
	if (!pso) {
		az_compiled_shader_free(fs);
		az_compiled_shader_free(vs);
		az_set_last_error("az_render_pso_create: out of memory");
		return NULL;
	}

	pso->dev = dev;
	pso->compiler_pair = pair;
	pso->desc = *desc;
	pso->desc.vertex_linked = NULL;
	pso->desc.vertex_linked_count = 0u;
	pso->desc.fragment_linked = NULL;
	pso->desc.fragment_linked_count = 0u;
	if (desc->label) {
		pso->label_copy = az_dup_str(desc->label);
		pso->desc.label = pso->label_copy;
	}
	az_func_retain(desc->vertex_fn);
	if (desc->fragment_fn)
		az_func_retain(desc->fragment_fn);

	pso->vs = vs;
	pso->fs = fs;
	pso->linkage = linkage;
	pso->has_linkage = has_linkage;
	pso->vs_res = az_bridge_build_reflection_res(vs, &pso->vs_res_count);
	if (desc->fragment_fn && fs)
		pso->fs_res = az_bridge_build_reflection_res(fs, &pso->fs_res_count);

	/* 识别大型 Uber Fragment Shader（>= 2048 dwords 且含 <= 256B 决定常量缓冲），
	 * 启用运行期零阻塞异步特化，并严格套用 NIR 自动推导的 256-bit spec_byte_mask
	 * 滤除结构体未读 Padding 栈垃圾及动态指针/缓冲偏移，避免 64 槽 Miss 风暴 */
	if (desc->fragment_fn && desc->fragment_linked_count == 0u && fs &&
	    fs->bin_dwords >= AZ_SPEC_MIN_UBER_DWORDS && !az_spec_disabled()) {
		int best_slot = -1;
		uint32_t best_size = 0u;
		uint8_t mask[32] = {0};
		if (fs->spec_buf_slot >= 0 &&
		    fs->spec_buf_size > 0u && fs->spec_buf_size <= AZ_SPEC_MAX_BUF_BYTES) {
			best_slot = (int)fs->spec_buf_slot;
			best_size = (uint32_t)fs->spec_buf_size;
			memcpy(mask, fs->spec_byte_mask, sizeof(mask));
		} else {
			for (uint32_t i = 0u; i < fs->num_resources; i++) {
				const az_resource_binding_t *r = &fs->resources[i];
				if (r->kind == AZ_RES_CONSTANT_BUFFER &&
				    r->size_bytes > 0u && r->size_bytes <= AZ_SPEC_MAX_BUF_BYTES &&
				    (best_slot < 0 || r->index < (uint32_t)best_slot)) {
					best_slot = (int)r->index;
					best_size = r->size_bytes;
				}
			}
			for (uint32_t b = 0u; b < best_size && b < 256u; b++)
				mask[b >> 3] |= (uint8_t)(1u << (b & 7u));
		}
		uint32_t mask_bytes = 0u;
		for (uint32_t i = 0u; i < 32u; i++)
			mask_bytes += (uint32_t)__builtin_popcount((unsigned)mask[i]);

		if (best_slot >= 0 && mask_bytes > 0u) {
			pso->spec_entries = (az_spec_entry_t *)calloc(AZ_SPEC_MAX_VARIANTS, sizeof(*pso->spec_entries));
			if (pso->spec_entries) {
				pthread_mutex_init(&pso->spec_lock, NULL);
				pso->spec_binding = (uint32_t)best_slot;
				pso->spec_size = best_size;
				memcpy(pso->spec_byte_mask, mask, sizeof(mask));
				pso->spec_mask_bytes = mask_bytes;
				pso->spec_eligible = true;
			}
		}
	}

	atomic_init(&pso->ref_count, 1u);
	return pso;
}

void
az_render_pso_retain(az_render_pso_t *pso)
{
	if (pso)
		atomic_fetch_add_explicit(&pso->ref_count, 1u, memory_order_relaxed);
}

void
az_render_pso_release(az_render_pso_t *pso)
{
	if (!pso)
		return;
	if (atomic_fetch_sub_explicit(&pso->ref_count, 1u, memory_order_acq_rel) == 1u) {
		if (pso->spec_eligible && pso->spec_entries) {
			for (uint32_t i = 0u; i < pso->spec_count && i < AZ_SPEC_MAX_VARIANTS; i++)
				az_compiled_shader_free(pso->spec_entries[i].fs);
			free(pso->spec_entries);
			pthread_mutex_destroy(&pso->spec_lock);
		}
		free(pso->vs_res);
		free(pso->fs_res);
		az_compiled_shader_free(pso->vs);
		az_compiled_shader_free(pso->fs);
		az_func_release(pso->desc.vertex_fn);
		az_func_release(pso->desc.fragment_fn);
		free(pso->label_copy);
		free(pso);
	}
}

void
az_render_pso_reflection(const az_render_pso_t *pso, az_bind_stage_t stage, az_shader_reflection_t *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!pso)
		return;

	if (stage == AZ_BIND_STAGE_VERTEX && pso->vs) {
		out->resources = pso->vs_res;
		out->resource_count = pso->vs_res_count;
		out->simd_width = pso->vs->subgroup_size ? pso->vs->subgroup_size : 64u;
		out->max_threads_per_tg = 1024u;
	} else if (stage == AZ_BIND_STAGE_FRAGMENT && pso->fs) {
		out->resources = pso->fs_res;
		out->resource_count = pso->fs_res_count;
		out->simd_width = pso->fs->subgroup_size ? pso->fs->subgroup_size : 64u;
		out->max_threads_per_tg = 1024u;
	}
}

/* ============================================================================
 * 5. Compute PSO API
 * ============================================================================ */

az_compute_pso_t *
az_compute_pso_create(az_dev_t *dev, const az_compute_pso_desc_t *desc)
{
	if (!dev || !desc || !desc->compute_fn) {
		az_set_last_error("az_compute_pso_create: invalid device, descriptor, or compute_fn");
		return NULL;
	}
	az_bridge_compiler_pair_t *pair = az_bridge_get_or_init_pair(dev);
	if (!pair || !pair->main_c)
		return NULL;
	az_ir3_compiler_t *compiler = pair->main_c;

	az_compiled_shader_t *cs = NULL;
	if (az_bridge_compile_func(compiler, desc->compute_fn,
	                           desc->linked, desc->linked_count, 0u, &cs) != 0)
		return NULL;

	az_compute_pso_t *pso = (az_compute_pso_t *)calloc(1u, sizeof(*pso));
	if (!pso) {
		az_compiled_shader_free(cs);
		az_set_last_error("az_compute_pso_create: out of memory");
		return NULL;
	}

	pso->dev = dev;
	pso->desc = *desc;
	pso->desc.linked = NULL;
	pso->desc.linked_count = 0u;
	if (desc->label) {
		pso->label_copy = az_dup_str(desc->label);
		pso->desc.label = pso->label_copy;
	}
	az_func_retain(desc->compute_fn);

	pso->cs = cs;
	pso->cs_res = az_bridge_build_reflection_res(cs, &pso->cs_res_count);

	uint32_t simd = cs->subgroup_size ? (uint32_t)cs->subgroup_size
	                                  : (cs->double_threadsize ? 128u : 64u);
	uint32_t max_t = 1024u;
	if (cs->max_waves > 0) {
		uint32_t hw_cap = (uint32_t)cs->max_waves * simd;
		if (hw_cap < max_t)
			max_t = hw_cap;
	}
	if (desc->max_threads_per_tg > 0u && desc->max_threads_per_tg < max_t)
		max_t = desc->max_threads_per_tg;
	if (max_t < simd)
		max_t = simd;
	if (max_t > 1024u)
		max_t = 1024u;

	uint32_t static_tg = cs->shared_size > cs->threadgroup_static_bytes
	                     ? cs->shared_size
	                     : cs->threadgroup_static_bytes;

	pso->simd_width = simd;
	pso->max_threads = max_t;
	pso->static_tg_mem = static_tg;
	atomic_init(&pso->ref_count, 1u);
	return pso;
}

void
az_compute_pso_retain(az_compute_pso_t *pso)
{
	if (pso)
		atomic_fetch_add_explicit(&pso->ref_count, 1u, memory_order_relaxed);
}

void
az_compute_pso_release(az_compute_pso_t *pso)
{
	if (!pso)
		return;
	if (atomic_fetch_sub_explicit(&pso->ref_count, 1u, memory_order_acq_rel) == 1u) {
		free(pso->cs_res);
		az_compiled_shader_free(pso->cs);
		az_func_release(pso->desc.compute_fn);
		free(pso->label_copy);
		free(pso);
	}
}

void
az_compute_pso_reflection(const az_compute_pso_t *pso, az_shader_reflection_t *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!pso || !pso->cs)
		return;

	out->resources = pso->cs_res;
	out->resource_count = pso->cs_res_count;
	for (int i = 0; i < 3; i++)
		out->wg_size[i] = pso->cs->local_size[i];
	out->static_tg_mem_bytes = pso->static_tg_mem;
	out->max_threads_per_tg = pso->max_threads;
	out->simd_width = pso->simd_width;
}

uint32_t
az_compute_pso_max_threads(const az_compute_pso_t *pso)
{
	return pso ? pso->max_threads : 0u;
}

uint32_t
az_compute_pso_simd_width(const az_compute_pso_t *pso)
{
	return pso ? pso->simd_width : 0u;
}

uint32_t
az_compute_pso_static_tg_mem(const az_compute_pso_t *pso)
{
	return pso ? pso->static_tg_mem : 0u;
}

/* ============================================================================
 * 6. 后端只读 IR3 查询接口 (az_pipeline_bridge.h)
 * ============================================================================ */

bool
az_render_pso_get_ir3(const az_render_pso_t *pso,
                      const az_compiled_shader_t **out_vs,
                      const az_compiled_shader_t **out_fs,
                      const az_stage_linkage_t **out_link,
                      const az_render_pso_desc_t **out_desc)
{
	if (out_vs)   *out_vs = NULL;
	if (out_fs)   *out_fs = NULL;
	if (out_link) *out_link = NULL;
	if (out_desc) *out_desc = NULL;
	if (!pso)
		return false;

	if (out_vs)   *out_vs = pso->vs;
	if (out_fs)   *out_fs = pso->fs;
	if (out_link) *out_link = pso->has_linkage ? &pso->linkage : NULL;
	if (out_desc) *out_desc = &pso->desc;
	return true;
}

bool
az_render_pso_spec_binding(const az_render_pso_t *pso,
                           uint32_t *out_fs_buf_slot,
                           uint32_t *out_byte_size)
{
	if (!pso || !pso->spec_eligible)
		return false;
	if (out_fs_buf_slot) *out_fs_buf_slot = pso->spec_binding;
	if (out_byte_size)   *out_byte_size = pso->spec_size;
	return true;
}

bool
az_render_pso_get_ir3_specialized(az_render_pso_t *pso,
                                  const void *fs_buf_bytes,
                                  uint32_t fs_buf_size,
                                  const az_compiled_shader_t **out_vs,
                                  const az_compiled_shader_t **out_fs,
                                  const az_stage_linkage_t **out_link,
                                  const az_render_pso_desc_t **out_desc)
{
	if (!az_render_pso_get_ir3(pso, out_vs, out_fs, out_link, out_desc))
		return false;
	if (!pso->spec_eligible || !pso->spec_entries || !fs_buf_bytes || fs_buf_size < pso->spec_size)
		return true;

	const uint32_t ksz = pso->spec_size;
	/* 按 NIR 自动 256-bit 掩码规范化键值：非 mask 字节（未读 Padding / 动态指针偏移）统一清零 */
	uint8_t norm_key[AZ_SPEC_MAX_BUF_BYTES];
	const uint8_t *src_bytes = (const uint8_t *)fs_buf_bytes;
	for (uint32_t i = 0u; i < ksz; i++) {
		bool keep = (pso->spec_byte_mask[i >> 3] & (1u << (i & 7u))) != 0u;
		norm_key[i] = keep ? src_bytes[i] : 0u;
	}

	const az_compiled_shader_t *spec_fs = NULL;
	const az_stage_linkage_t *spec_link = NULL;
	int enqueue_slot = -1;

	pthread_mutex_lock(&pso->spec_lock);
	uint32_t found = pso->spec_count;
	for (uint32_t i = 0u; i < pso->spec_count; i++) {
		if (memcmp(pso->spec_entries[i].key, norm_key, ksz) == 0) {
			found = i;
			break;
		}
	}
	if (found < pso->spec_count) {
		uint8_t st = atomic_load_explicit(&pso->spec_entries[found].state, memory_order_acquire);
		if (st == (uint8_t)AZ_SPEC_READY && pso->spec_entries[found].fs != NULL) {
			spec_fs = pso->spec_entries[found].fs;
			spec_link = &pso->spec_entries[found].linkage;
		} else if (st == (uint8_t)AZ_SPEC_EMPTY) {
			atomic_store_explicit(&pso->spec_entries[found].state, (uint8_t)AZ_SPEC_PENDING, memory_order_release);
			enqueue_slot = (int)found;
		}
	} else if (pso->spec_count < AZ_SPEC_MAX_VARIANTS) {
		uint32_t idx = pso->spec_count;
		memcpy(pso->spec_entries[idx].key, norm_key, ksz);
		atomic_store_explicit(&pso->spec_entries[idx].state, (uint8_t)AZ_SPEC_PENDING, memory_order_release);
		pso->spec_count++;
		enqueue_slot = (int)idx;
	}
	pthread_mutex_unlock(&pso->spec_lock);

	if (enqueue_slot >= 0) {
		if (!az_spec_enqueue(pso, (uint32_t)enqueue_slot)) {
			/* 队列满或线程启动失败：回置 EMPTY 允许后续命中重试，不占死槽位 */
			pthread_mutex_lock(&pso->spec_lock);
			atomic_store_explicit(&pso->spec_entries[enqueue_slot].state, (uint8_t)AZ_SPEC_EMPTY, memory_order_release);
			pthread_mutex_unlock(&pso->spec_lock);
		}
	}

	uint64_t hits, misses;
	if (spec_fs != NULL) {
		hits = atomic_fetch_add_explicit(&g_stat_spec_hit, 1u, memory_order_relaxed) + 1u;
		misses = atomic_load_explicit(&g_stat_spec_miss, memory_order_relaxed);
		if (out_fs)   *out_fs = spec_fs;
		if (out_link) *out_link = spec_link;
	} else {
		hits = atomic_load_explicit(&g_stat_spec_hit, memory_order_relaxed);
		misses = atomic_fetch_add_explicit(&g_stat_spec_miss, 1u, memory_order_relaxed) + 1u;
	}
	uint64_t total_q = hits + misses;
	if (total_q == 100u || total_q == 500u || total_q == 2000u ||
	    total_q == 10000u || (total_q >= 50000u && (total_q % 50000u) == 0u)) {
		uint32_t cm = atomic_load_explicit(&g_stat_cold_miss, memory_order_relaxed);
		uint64_t cus = atomic_load_explicit(&g_stat_cold_us, memory_order_relaxed);
		az_bridge_log("spec stats: hit=%" PRIu64 " miss=%" PRIu64 " (%.1f%%) enq=%u ready=%u fail=%u | cold_miss=%u (%.1fms)",
		              hits, misses, 100.0 * (double)hits / (double)total_q,
		              atomic_load_explicit(&g_stat_spec_enq, memory_order_relaxed),
		              atomic_load_explicit(&g_stat_spec_ready, memory_order_relaxed),
		              atomic_load_explicit(&g_stat_spec_fail, memory_order_relaxed),
		              cm, (double)cus / 1000.0);
	}
	return true;
}

bool
az_compute_pso_get_ir3(const az_compute_pso_t *pso,
                       const az_compiled_shader_t **out_cs,
                       const az_compute_pso_desc_t **out_desc)
{
	if (out_cs)   *out_cs = NULL;
	if (out_desc) *out_desc = NULL;
	if (!pso)
		return false;

	if (out_cs)   *out_cs = pso->cs;
	if (out_desc) *out_desc = &pso->desc;
	return true;
}
