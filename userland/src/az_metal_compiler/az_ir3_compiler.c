/*
 * AdrenoZero-Metal IR3 编译器与着色器反射核心实现（纯 C11）
 * 100% 脱离 Vulkan / Turnip / Rust / metal2vulkan：
 *   - 主通路：AIR (.metallib / LLVM bitcode) -> libair (NIR) -> Mesa 26.2 freedreno/ir3 -> A740 (0x43050a01)
 *   - 单测通路：SPIR-V -> libvtn (NIR) -> Mesa 26.2 freedreno/ir3 -> A740 (0x43050a01)
 *   - 内置 VS+FS VPC 链接、防 spill preamble 回退、二进制持久化磁盘缓存 (AZSC) 与 JSON 反射导出。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "az_ir3_compiler.h"
#include "az_fc_metadata.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "compiler/air/nir_air.h"
#include "compiler/air/air_module.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_serialize.h"
#ifndef AZ_STRIP_SPIRV
#include "compiler/spirv/nir_spirv.h"
#include "compiler/spirv/spirv_info.h"
#endif
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"

/* ---- 工具宏与错误处理 ---------------------------------------------------- */

static void
az_set_err(char *buf, size_t size, const char *fmt, ...)
{
	if (!buf || size == 0)
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, size, fmt, ap);
	va_end(ap);
}

static uint64_t
az_now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static uint32_t
az_rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void
az_copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (!dst || dst_sz == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_sz)
		n = dst_sz - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* ---- 编译器句柄、4 槽并发 IR3 实例池、2048 槽 RAM 缓存与异步磁盘落盘 ------ */

#define AZ_IR3_RAM_CACHE_SETS     256u
#define AZ_IR3_RAM_CACHE_WAYS     8u
#define AZ_IR3_RAM_CACHE_SLOTS    (AZ_IR3_RAM_CACHE_SETS * AZ_IR3_RAM_CACHE_WAYS)
#define AZ_IR3_COMPILER_POOL_SIZE 4u
#define AZ_DISK_CACHE_MAX_QUEUE   256u

typedef struct az_ram_cache_entry {
	bool                  occupied;
	uint64_t              hash;
	_Atomic uint64_t      lru_tick;
	char                  key[64];
	az_compiled_shader_t *shader;
} az_ram_cache_entry_t;

typedef struct az_ir3_slot {
	pthread_mutex_t               lock;
	_Atomic(struct ir3_compiler *) ir3;
} az_ir3_slot_t;

typedef struct az_disk_write_job {
	char                      file_suffix[64];
	void                     *blob;
	size_t                    blob_sz;
	struct az_disk_write_job *next;
} az_disk_write_job_t;

struct az_ir3_compiler {
	pthread_mutex_t              lock;
	pthread_rwlock_t             ram_cache_lock;
	az_ram_cache_entry_t        *ram_cache;
	_Atomic uint64_t             ram_cache_tick;
	struct fd_dev_id             dev_id;
	const struct fd_dev_info    *dev_info;
	struct ir3_compiler_options  ir3_opts;
	az_ir3_slot_t                pool[AZ_IR3_COMPILER_POOL_SIZE];
	_Atomic uint32_t             pool_rr;
	az_compiler_config_t         cfg;
	char                        *cache_dir;
	char                        *cache_seed_dir;
	void                        *empty_fs_blob;
	size_t                       empty_fs_blob_size;
	char                         fingerprint[128];

	/* 有界低优先级异步磁盘缓存落盘线程（绝不在编译锁内同步 fopen/fwrite/rename） */
	pthread_mutex_t              disk_lock;
	pthread_cond_t               disk_cond;
	az_disk_write_job_t         *disk_head;
	az_disk_write_job_t         *disk_tail;
	uint32_t                     disk_pending;
	bool                         disk_shutdown;
	bool                         disk_thread_started;
	pthread_t                    disk_thread;
};

static pthread_once_t g_glsl_types_once = PTHREAD_ONCE_INIT;

static void
az_init_glsl_types_once(void)
{
	glsl_type_singleton_init_or_ref();
}

/* 进程级一次预热 ir3_nir 内部静态配置（如 ir3_nir.c:gcm），保证后续多槽并发编译 0 data race */
static pthread_mutex_t g_ir3_warmup_lock = PTHREAD_MUTEX_INITIALIZER;
static bool            g_ir3_warmup_done = false;

static void
az_ir3_warmup_nir_once(struct ir3_compiler *ir3)
{
	if (!ir3)
		return;
	pthread_mutex_lock(&g_ir3_warmup_lock);
	if (!g_ir3_warmup_done) {
		nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
		                                               ir3_get_compiler_options(ir3),
		                                               "az_warmup");
		struct ir3_optimize_options opt;
		memset(&opt, 0, sizeof(opt));
		ir3_optimize_loop(ir3, &opt, b.shader);
		ralloc_free(b.shader);
		g_ir3_warmup_done = true;
	}
	pthread_mutex_unlock(&g_ir3_warmup_lock);
}

static struct ir3_compiler *
az_ir3_acquire_slot(az_ir3_compiler_t *c, uint32_t *out_idx)
{
	/* 1. 优先非阻塞获取已有空闲编译槽（acquire 读取避免 C11 Data Race 与 ARM64 弱内存序重排） */
	for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++) {
		struct ir3_compiler *inst = atomic_load_explicit(&c->pool[i].ir3, memory_order_acquire);
		if (inst != NULL && pthread_mutex_trylock(&c->pool[i].lock) == 0) {
			*out_idx = i;
			return inst;
		}
	}
	/* 2. 全忙时按需懒创建未初始化的槽（单线程小进程仅保留 1 槽零额外内存） */
	pthread_mutex_lock(&c->lock);
	for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++) {
		if (atomic_load_explicit(&c->pool[i].ir3, memory_order_relaxed) == NULL) {
			struct ir3_compiler *inst = ir3_compiler_create(NULL, &c->dev_id, c->dev_info, &c->ir3_opts);
			if (inst != NULL) {
				pthread_mutex_lock(&c->pool[i].lock);
				atomic_store_explicit(&c->pool[i].ir3, inst, memory_order_release);
				pthread_mutex_unlock(&c->lock);
				*out_idx = i;
				return inst;
			}
			break;
		}
	}
	pthread_mutex_unlock(&c->lock);
	/* 3. 全部 4 槽均已创建且忙碌：轮询均衡等待 */
	const uint32_t start = atomic_fetch_add_explicit(&c->pool_rr, 1u, memory_order_relaxed) %
	                       AZ_IR3_COMPILER_POOL_SIZE;
	for (uint32_t k = 0u; k < AZ_IR3_COMPILER_POOL_SIZE; k++) {
		const uint32_t idx = (start + k) % AZ_IR3_COMPILER_POOL_SIZE;
		struct ir3_compiler *inst = atomic_load_explicit(&c->pool[idx].ir3, memory_order_acquire);
		if (inst != NULL) {
			pthread_mutex_lock(&c->pool[idx].lock);
			*out_idx = idx;
			return inst;
		}
	}
	pthread_mutex_lock(&c->pool[0].lock);
	*out_idx = 0u;
	return atomic_load_explicit(&c->pool[0].ir3, memory_order_acquire);
}

static inline void
az_ir3_release_slot(az_ir3_compiler_t *c, uint32_t idx)
{
	pthread_mutex_unlock(&c->pool[idx].lock);
}

static void
az_disk_write_one(const char *cache_dir, const char *file_suffix, const void *blob, size_t blob_sz)
{
	static _Atomic uint32_t s_tmp_seq = 0u;
	uint32_t seq = atomic_fetch_add_explicit(&s_tmp_seq, 1u, memory_order_relaxed);
	char path[1024], tmp[1088];
	snprintf(path, sizeof(path), "%s%s", cache_dir, file_suffix);
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%u", path, (int)getpid(), seq);

	FILE *f = fopen(tmp, "wb");
	if (f) {
		bool ok = (fwrite(blob, 1, blob_sz, f) == blob_sz);
		fclose(f);
		if (!ok || rename(tmp, path) != 0)
			remove(tmp);
	}
}

static void *
az_disk_cache_worker(void *arg)
{
	az_ir3_compiler_t *c = (az_ir3_compiler_t *)arg;
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	pthread_setname_np("AZMetal.DiskCache");
#endif
	if (c->cache_dir && c->cache_dir[0])
		mkdir(c->cache_dir, 0777);

	for (;;) {
		pthread_mutex_lock(&c->disk_lock);
		while (c->disk_head == NULL && !c->disk_shutdown) {
			pthread_cond_wait(&c->disk_cond, &c->disk_lock);
		}
		if (c->disk_head == NULL && c->disk_shutdown) {
			pthread_mutex_unlock(&c->disk_lock);
			break;
		}
		az_disk_write_job_t *job = c->disk_head;
		c->disk_head = job->next;
		if (c->disk_head == NULL)
			c->disk_tail = NULL;
		if (c->disk_pending > 0u)
			c->disk_pending--;
		pthread_mutex_unlock(&c->disk_lock);

		if (c->cache_dir && c->cache_dir[0] && job->blob && job->blob_sz > 0u)
			az_disk_write_one(c->cache_dir, job->file_suffix, job->blob, job->blob_sz);
		free(job->blob);
		free(job);
	}
	return NULL;
}

az_ir3_compiler_t *
az_ir3_compiler_create(uint64_t chip_id, const az_compiler_config_t *cfg,
                       char *err_buf, size_t err_size)
{
	pthread_once(&g_glsl_types_once, az_init_glsl_types_once);

	az_ir3_compiler_t *c = calloc(1, sizeof(*c));
	if (!c) {
		az_set_err(err_buf, err_size, "out of memory allocating az_ir3_compiler");
		return NULL;
	}
	pthread_mutex_init(&c->lock, NULL);
	pthread_rwlock_init(&c->ram_cache_lock, NULL);
	pthread_mutex_init(&c->disk_lock, NULL);
	pthread_cond_init(&c->disk_cond, NULL);
	for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++) {
		pthread_mutex_init(&c->pool[i].lock, NULL);
		atomic_init(&c->pool[i].ir3, NULL);
	}
	atomic_init(&c->ram_cache_tick, 0ULL);
	atomic_init(&c->pool_rr, 0u);
	c->ram_cache = calloc(AZ_IR3_RAM_CACHE_SLOTS, sizeof(*c->ram_cache));

	if (cfg)
		c->cfg = *cfg;

	c->dev_id.gpu_id = 0;
	c->dev_id.chip_id = chip_id ? chip_id : AZ_IR3_CHIP_ID_A740;

	const struct fd_dev_info *dev_info = fd_dev_info_raw(&c->dev_id);
	if (!dev_info) {
		az_set_err(err_buf, err_size, "unknown Adreno chip_id 0x%" PRIx64, c->dev_id.chip_id);
		free(c->ram_cache);
		for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++)
			pthread_mutex_destroy(&c->pool[i].lock);
		pthread_cond_destroy(&c->disk_cond);
		pthread_mutex_destroy(&c->disk_lock);
		pthread_rwlock_destroy(&c->ram_cache_lock);
		pthread_mutex_destroy(&c->lock);
		free(c);
		return NULL;
	}
	c->dev_info = dev_info;

	memset(&c->ir3_opts, 0, sizeof(c->ir3_opts));
	c->ir3_opts.disable_cache = true;
	c->ir3_opts.bindless_fb_read_descriptor = -1;
	c->ir3_opts.push_ubo_with_preamble = c->cfg.push_ubo_with_preamble;
	c->ir3_opts.storage_16bit = c->cfg.storage_16bit;
	c->ir3_opts.storage_8bit = c->cfg.storage_8bit;
	c->ir3_opts.lower_base_vertex = c->cfg.lower_base_vertex;
	c->ir3_opts.uche_trap_base = c->cfg.uche_trap_base;

	struct ir3_compiler *ir3_0 = ir3_compiler_create(NULL, &c->dev_id, dev_info, &c->ir3_opts);
	if (!ir3_0) {
		az_set_err(err_buf, err_size, "ir3_compiler_create failed for chip 0x%" PRIx64,
		           c->dev_id.chip_id);
		free(c->ram_cache);
		for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++)
			pthread_mutex_destroy(&c->pool[i].lock);
		pthread_cond_destroy(&c->disk_cond);
		pthread_mutex_destroy(&c->disk_lock);
		pthread_rwlock_destroy(&c->ram_cache_lock);
		pthread_mutex_destroy(&c->lock);
		free(c);
		return NULL;
	}
	atomic_store_explicit(&c->pool[0].ir3, ir3_0, memory_order_release);
	az_ir3_warmup_nir_once(ir3_0);

	if (c->cfg.cache_dir && c->cfg.cache_dir[0])
		c->cache_dir = strdup(c->cfg.cache_dir);
	if (c->cfg.cache_seed_dir && c->cfg.cache_seed_dir[0])
		c->cache_seed_dir = strdup(c->cfg.cache_seed_dir);

	snprintf(c->fingerprint, sizeof(c->fingerprint),
	         "AZIR3-M26.2-ABI%u-CHIP%" PRIx64 "-G%u-P%u-S16%u-S8%u-BV%u-BL%u-AF5",
	         AZ_IR3_ABI_VERSION, c->dev_id.chip_id, (unsigned)ir3_0->gen,
	         (unsigned)c->cfg.push_ubo_with_preamble,
	         (unsigned)c->cfg.storage_16bit, (unsigned)c->cfg.storage_8bit,
	         (unsigned)c->cfg.lower_base_vertex, (unsigned)c->cfg.use_bindless);

	return c;
}

void
az_ir3_compiler_destroy(az_ir3_compiler_t *c)
{
	if (!c)
		return;
	/* 先排空并 join 异步磁盘缓存写线程，确保落盘完毕后再释放 cache_dir 与内存 */
	pthread_mutex_lock(&c->disk_lock);
	c->disk_shutdown = true;
	const bool join_disk = c->disk_thread_started;
	pthread_cond_broadcast(&c->disk_cond);
	pthread_mutex_unlock(&c->disk_lock);
	if (join_disk)
		pthread_join(c->disk_thread, NULL);
	while (c->disk_head != NULL) {
		az_disk_write_job_t *job = c->disk_head;
		c->disk_head = job->next;
		free(job->blob);
		free(job);
	}
	c->disk_tail = NULL;
	c->disk_pending = 0u;
	pthread_cond_destroy(&c->disk_cond);
	pthread_mutex_destroy(&c->disk_lock);

	if (c->ram_cache) {
		pthread_rwlock_wrlock(&c->ram_cache_lock);
		for (uint32_t i = 0u; i < AZ_IR3_RAM_CACHE_SLOTS; i++) {
			if (c->ram_cache[i].occupied && c->ram_cache[i].shader) {
				az_compiled_shader_free(c->ram_cache[i].shader);
				c->ram_cache[i].shader = NULL;
				c->ram_cache[i].occupied = false;
			}
		}
		pthread_rwlock_unlock(&c->ram_cache_lock);
		free(c->ram_cache);
		c->ram_cache = NULL;
	}
	pthread_rwlock_destroy(&c->ram_cache_lock);
	for (uint32_t i = 0u; i < AZ_IR3_COMPILER_POOL_SIZE; i++) {
		struct ir3_compiler *inst = atomic_exchange_explicit(&c->pool[i].ir3, NULL, memory_order_acq_rel);
		if (inst) {
			ir3_compiler_destroy(inst);
		}
		pthread_mutex_destroy(&c->pool[i].lock);
	}
	free(c->cache_dir);
	free(c->cache_seed_dir);
	free(c->empty_fs_blob);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

const char *
az_ir3_compiler_fingerprint(const az_ir3_compiler_t *c)
{
	return c ? c->fingerprint : "";
}

/* ---- .metallib 容器解析（支持 thin 与 universal 0xCAFEBABE AIR64） -------- */

static bool
az_metallib_unwrap_universal(const void *data, size_t size,
                             const void **out_slice, size_t *out_size,
                             char *err_buf, size_t err_size)
{
	const uint8_t *b = (const uint8_t *)data;
	if (size >= 4 && memcmp(b, "MTLB", 4) == 0) {
		*out_slice = data;
		*out_size = size;
		return true;
	}
	/* Universal Fat Mach-O / MetalLib 容器 (big-endian 0xCAFEBABE) */
	if (size >= 8 && az_rd_be32(b) == 0xCAFEBABEu) {
		uint32_t nfat = az_rd_be32(b + 4);
		if (nfat == 0 || nfat > 64 || 8u + (size_t)nfat * 20u > size) {
			az_set_err(err_buf, err_size, "invalid universal metallib fat header");
			return false;
		}
		for (uint32_t i = 0; i < nfat; i++) {
			const uint8_t *ent = b + 8u + (size_t)i * 20u;
			uint32_t off = az_rd_be32(ent + 8);
			uint32_t len = az_rd_be32(ent + 12);
			if ((size_t)off + (size_t)len <= size && len >= 4 &&
			    memcmp(b + off, "MTLB", 4) == 0) {
				*out_slice = b + off;
				*out_size = len;
				return true;
			}
		}
		az_set_err(err_buf, err_size, "universal metallib contains no AIR MTLB slice");
		return false;
	}
	az_set_err(err_buf, err_size, "input is neither thin MTLB nor universal metallib");
	return false;
}

static az_shader_stage_t
az_stage_from_metallib_type(int type)
{
	switch (type) {
	case 0: return AZ_STAGE_VERTEX;
	case 1: return AZ_STAGE_FRAGMENT;
	case 2: return AZ_STAGE_COMPUTE;
	case 4: return AZ_STAGE_VISIBLE;
	default: return AZ_STAGE_NONE;
	}
}

static az_shader_stage_t
az_stage_from_mesa(mesa_shader_stage st)
{
	switch (st) {
	case MESA_SHADER_VERTEX: return AZ_STAGE_VERTEX;
	case MESA_SHADER_FRAGMENT: return AZ_STAGE_FRAGMENT;
	case MESA_SHADER_COMPUTE:
	case MESA_SHADER_KERNEL: return AZ_STAGE_COMPUTE;
	default: return AZ_STAGE_NONE;
	}
}

static mesa_shader_stage
az_stage_to_mesa(az_shader_stage_t st)
{
	switch (st) {
	case AZ_STAGE_VERTEX: return MESA_SHADER_VERTEX;
	case AZ_STAGE_FRAGMENT: return MESA_SHADER_FRAGMENT;
	case AZ_STAGE_COMPUTE: return MESA_SHADER_COMPUTE;
	default: return MESA_SHADER_NONE;
	}
}

int
az_metallib_parse(const void *data, size_t size, az_metallib_t *out_lib,
                  char *err_buf, size_t err_size)
{
	if (!data || !out_lib) {
		az_set_err(err_buf, err_size, "null argument to az_metallib_parse");
		return -EINVAL;
	}
	memset(out_lib, 0, sizeof(*out_lib));

	const void *slice = NULL;
	size_t slice_size = 0;
	if (!az_metallib_unwrap_universal(data, size, &slice, &slice_size, err_buf, err_size))
		return -EINVAL;

	void *mem = ralloc_context(NULL);
	struct air_metallib raw;
	const char *air_err = NULL;
	if (!air_metallib_parse(mem, slice, slice_size, &raw, &air_err)) {
		az_set_err(err_buf, err_size, "air_metallib_parse: %s",
		           air_err ? air_err : "unknown error");
		ralloc_free(mem);
		return -EINVAL;
	}

	out_lib->version_major = raw.version_major;
	out_lib->version_minor = raw.version_minor;
	out_lib->num_functions = raw.num_functions;
	if (raw.num_functions > 0) {
		out_lib->functions = calloc(raw.num_functions, sizeof(az_metallib_func_t));
		if (!out_lib->functions) {
			ralloc_free(mem);
			az_set_err(err_buf, err_size, "out of memory for metallib function list");
			return -ENOMEM;
		}
		for (uint32_t i = 0; i < raw.num_functions; i++) {
			az_metallib_func_t *dst = &out_lib->functions[i];
			const struct air_metallib_function *src = &raw.functions[i];
			az_copy_str(dst->name, sizeof(dst->name), src->name);
			dst->raw_type = src->type;
			dst->stage = az_stage_from_metallib_type(src->type);
			dst->bitcode = src->bitcode;
			dst->bitcode_size = src->bitcode_size;
		}
	}

	ralloc_free(mem);
	return 0;
}

void
az_metallib_free(az_metallib_t *lib)
{
	if (!lib)
		return;
	free(lib->functions);
	memset(lib, 0, sizeof(*lib));
}

/* ---- Function Constants & Argument Buffer 布局查询 ----------------------- */

/* Keep only the declaration table. Free the instruction graph as soon as the
 * one metadata walk completes. Existing scalar APIs remain the reference
 * for both name lookup and the zero-missing default enumeration. */
struct az_fc_metadata *
az_fc_metadata_read(const void *bitcode, size_t size)
{
	void *ctx = ralloc_context(NULL);
	if (!ctx)
		return NULL;
	const char *error = NULL;
	struct air_module *module = air_module_read(ctx, bitcode, size, &error);
	struct az_fc_metadata *table = NULL;
	if (!module)
		goto done;
	const struct air_named_md *md = NULL;
	for (unsigned i = 0; i < module->num_named_md; i++) {
		if (!strcmp(module->named_md[i].name, "air.function_constants")) {
			md = &module->named_md[i];
			break;
		}
	}
	size_t count = md ? md->num_ops : 0;
	if (count > (SIZE_MAX - sizeof(*table)) / sizeof(table->declarations[0]))
		goto done;
	table = rzalloc_size(NULL, sizeof(*table) + count * sizeof(table->declarations[0]));
	if (!table)
		goto done;
	table->count = (unsigned)count;
	for (unsigned i = 0; i < count; i++) {
		const struct air_md *node = md->ops[i];
		if (!node || node->kind != AIR_MD_NODE)
			continue;
		struct az_fc_declaration *decl = &table->declarations[i];
		const char *name = NULL;
		bool first_integer = true;
		for (unsigned k = 0; k < node->num_ops; k++) {
			const struct air_md *operand = node->ops[k];
			if (!operand)
				continue;
			if (operand->kind == AIR_MD_STRING && first_integer) {
				name = air_md_string(operand);
				continue;
			}
			uint64_t index;
			if (operand->kind != AIR_MD_VALUE || !air_const_uint(operand->value, &index))
				continue;
			if (first_integer && name) {
				decl->name = ralloc_strdup(table, name);
				if (!decl->name) {
					ralloc_free(table);
					table = NULL;
					goto done;
				}
				decl->named_index = (uint32_t)index;
			}
			first_integer = false;
			/* The legacy enumeration starts with operand one. */
			if (k != 0) {
				decl->default_index = (uint32_t)index;
				decl->has_default = true;
				break;
			}
		}
	}
done:
	ralloc_free(ctx);
	return table;
}

void
az_fc_metadata_free(struct az_fc_metadata *metadata)
{
	ralloc_free(metadata);
}

int
az_air_query_function_constants(const void *bitcode, size_t size,
                                az_function_constant_t **out_consts,
                                uint32_t *out_count,
                                char *err_buf, size_t err_size)
{
	if (!bitcode || !size || !out_consts || !out_count) {
		az_set_err(err_buf, err_size, "null argument to az_air_query_function_constants");
		return -EINVAL;
	}
	*out_consts = NULL;
	*out_count = 0;

	void *mem = ralloc_context(NULL);
	struct air_constant_value *fc = NULL;
	unsigned n = air_module_function_constants(mem, bitcode, size, &fc);
	if (n > 0) {
		az_function_constant_t *arr = calloc(n, sizeof(*arr));
		if (!arr) {
			ralloc_free(mem);
			az_set_err(err_buf, err_size, "out of memory");
			return -ENOMEM;
		}
		for (unsigned i = 0; i < n; i++) {
			arr[i].index = fc[i].index;
			arr[i].bits = fc[i].bits;
			arr[i].supplied = fc[i].supplied;
		}
		*out_consts = arr;
		*out_count = n;
	}
	ralloc_free(mem);
	return 0;
}

int
az_air_resolve_function_constant_name(const void *bitcode, size_t size,
                                      const char *name, uint32_t *out_index)
{
	if (!bitcode || !size || !name || !name[0] || !out_index)
		return -EINVAL;
	unsigned idx = 0u;
	if (!air_module_resolve_function_constant_name(bitcode, size, name, &idx))
		return -ENOENT;
	*out_index = (uint32_t)idx;
	return 0;
}

static az_resource_kind_t
az_res_kind_from_air(enum air_resource_kind k)
{
	switch (k) {
	case AIR_RESOURCE_CONSTANT_BUFFER: return AZ_RES_CONSTANT_BUFFER;
	case AIR_RESOURCE_DEVICE_BUFFER: return AZ_RES_DEVICE_BUFFER;
	case AIR_RESOURCE_THREADGROUP_BUFFER: return AZ_RES_THREADGROUP_BUFFER;
	case AIR_RESOURCE_TEXTURE: return AZ_RES_TEXTURE;
	case AIR_RESOURCE_IMAGE: return AZ_RES_IMAGE;
	case AIR_RESOURCE_SAMPLER: return AZ_RES_SAMPLER;
	default: return AZ_RES_CONSTANT_BUFFER;
	}
}

int
az_air_query_argbuf_layout(const void *bitcode, size_t size, uint32_t set_index,
                           az_argbuf_member_t **out_members, uint32_t *out_count,
                           char *err_buf, size_t err_size)
{
	if (!bitcode || !size || !out_members || !out_count) {
		az_set_err(err_buf, err_size, "null argument to az_air_query_argbuf_layout");
		return -EINVAL;
	}
	*out_members = NULL;
	*out_count = 0;

	pthread_once(&g_glsl_types_once, az_init_glsl_types_once);

	void *mem = ralloc_context(NULL);
	struct air_to_nir_options opts;
	memset(&opts, 0, sizeof(opts));
	opts.interface_only = true;

	nir_shader_compiler_options dummy_nir_opts;
	memset(&dummy_nir_opts, 0, sizeof(dummy_nir_opts));

	struct air_shader_info info;
	memset(&info, 0, sizeof(info));
	const char *air_err = NULL;

	nir_shader *nir = air_to_nir(mem, bitcode, size, NULL, &opts, &dummy_nir_opts, &info, &air_err);
	if (!nir) {
		az_set_err(err_buf, err_size, "air interface query failed: %s",
		           air_err ? air_err : "unknown");
		ralloc_free(mem);
		return -EINVAL;
	}

	uint32_t count = 0;
	for (unsigned i = 0; i < info.num_resources; i++) {
		if (info.resources[i].argbuf_set == set_index)
			count++;
	}
	if (count > 0) {
		az_argbuf_member_t *arr = calloc(count, sizeof(*arr));
		if (!arr) {
			ralloc_free(mem);
			az_set_err(err_buf, err_size, "out of memory");
			return -ENOMEM;
		}
		uint32_t w = 0;
		for (unsigned i = 0; i < info.num_resources; i++) {
			const struct air_resource *r = &info.resources[i];
			if (r->argbuf_set != set_index)
				continue;
			arr[w].id = r->argbuf_id;
			arr[w].offset = r->argbuf_offset;
			arr[w].kind = az_res_kind_from_air(r->kind);
			arr[w].allocated_slot = r->index;
			w++;
		}
		*out_members = arr;
		*out_count = count;
	}

	ralloc_free(mem);
	return 0;
}

/* ---- 持久化二进制缓存 (AZSC v1 / 紧凑零游程 AZSZ v1) -------------------- */

#define AZ_CACHE_MAGIC   0x43535A41u /* "AZSC" - uncompressed v1 */
#define AZ_ABI_FLAG_SCRATCH_SPLIT (1u << 16) /* r482：Compute 已做 scratch 单 dword 拆分 */
#define AZ_CACHE_MAGIC_Z 0x5A535A41u /* "AZSZ" - RLE0-compressed compact v1 */

typedef struct az_buf_writer {
	uint8_t *data;
	size_t   len;
	size_t   cap;
	bool     oom;
} az_buf_writer_t;

static void
bw_write(az_buf_writer_t *w, const void *src, size_t n)
{
	if (w->oom || n == 0)
		return;
	if (w->len + n > w->cap) {
		size_t ncap = w->cap ? w->cap * 2 : 4096;
		while (ncap < w->len + n)
			ncap *= 2;
		uint8_t *p = realloc(w->data, ncap);
		if (!p) {
			w->oom = true;
			return;
		}
		w->data = p;
		w->cap = ncap;
	}
	memcpy(w->data + w->len, src, n);
	w->len += n;
}

static void
bw_u8(az_buf_writer_t *w, uint8_t v)
{
	bw_write(w, &v, 1);
}

static void
bw_u32(az_buf_writer_t *w, uint32_t v)
{
	bw_write(w, &v, 4);
}

typedef struct az_buf_reader {
	const uint8_t *p;
	const uint8_t *end;
	bool           ok;
} az_buf_reader_t;

static bool
br_read(az_buf_reader_t *r, void *dst, size_t n)
{
	if (!r->ok || (size_t)(r->end - r->p) < n) {
		r->ok = false;
		return false;
	}
	if (n > 0)
		memcpy(dst, r->p, n);
	r->p += n;
	return true;
}

static uint32_t
br_u32(az_buf_reader_t *r)
{
	uint32_t v = 0;
	br_read(r, &v, 4);
	return v;
}

static int
az_shader_unpack_raw(const uint8_t *raw, size_t raw_size, az_compiled_shader_t **out_shader)
{
	az_buf_reader_t r = {
		.p = raw,
		.end = raw + raw_size,
		.ok = true,
	};

	az_compiled_shader_t *s = calloc(1, sizeof(*s));
	if (!s)
		return -ENOMEM;

	if (!br_read(&r, s, sizeof(*s))) {
		free(s);
		return -EINVAL;
	}
	s->bin = NULL;
	s->immediates = NULL;
	s->disasm = NULL;

	uint32_t bin_dw = br_u32(&r);
	if (bin_dw > 0) {
		s->bin = malloc((size_t)bin_dw * 4u);
		if (!s->bin || !br_read(&r, s->bin, (size_t)bin_dw * 4u)) {
			az_compiled_shader_free(s);
			return -EINVAL;
		}
	}
	s->bin_dwords = bin_dw;
	s->bin_bytes = bin_dw * 4u;

	uint32_t imm_cnt = br_u32(&r);
	if (imm_cnt > 0) {
		s->immediates = malloc((size_t)imm_cnt * 4u);
		if (!s->immediates || !br_read(&r, s->immediates, (size_t)imm_cnt * 4u)) {
			az_compiled_shader_free(s);
			return -EINVAL;
		}
	}
	s->num_immediates = imm_cnt;

	uint32_t disasm_len = br_u32(&r);
	if (disasm_len > 0) {
		s->disasm = malloc((size_t)disasm_len + 1u);
		if (!s->disasm || !br_read(&r, s->disasm, disasm_len)) {
			az_compiled_shader_free(s);
			return -EINVAL;
		}
		s->disasm[disasm_len] = '\0';
	}

	if (!r.ok || r.p != r.end) {
		az_compiled_shader_free(s);
		return -EINVAL;
	}
	*out_shader = s;
	return 0;
}

int
az_ir3_shader_serialize(const az_compiled_shader_t *s, void **out_buf, size_t *out_size)
{
	if (!s || !out_buf || !out_size)
		return -EINVAL;

	az_buf_writer_t raw = {0};
	az_compiled_shader_t flat;
	memset(&flat, 0, sizeof(flat));
	flat = *s;
	flat.from_cache = false;
	flat.compile_time_us = 0u;
	flat.bin = NULL;
	flat.immediates = NULL;
	flat.disasm = NULL;
	bw_write(&raw, &flat, sizeof(flat));

	bw_u32(&raw, s->bin_dwords);
	if (s->bin_dwords > 0 && s->bin)
		bw_write(&raw, s->bin, (size_t)s->bin_dwords * 4u);

	bw_u32(&raw, s->num_immediates);
	if (s->num_immediates > 0 && s->immediates)
		bw_write(&raw, s->immediates, (size_t)s->num_immediates * 4u);

	uint32_t disasm_len = s->disasm ? (uint32_t)strlen(s->disasm) : 0u;
	bw_u32(&raw, disasm_len);
	if (disasm_len > 0)
		bw_write(&raw, s->disasm, disasm_len);

	if (raw.oom || raw.len > 64u * 1024u * 1024u) {
		free(raw.data);
		return -ENOMEM;
	}

	/* 紧凑零游程编码 (AZSZ): 非零字节原样写入，连续 1..255 个 0x00 编码为 {0x00, run} */
	az_buf_writer_t z = {0};
	bw_u32(&z, AZ_CACHE_MAGIC_Z);
	bw_u32(&z, AZ_IR3_ABI_VERSION);
	bw_u32(&z, (uint32_t)sizeof(*s));
	bw_u32(&z, (uint32_t)raw.len);
	for (size_t i = 0; i < raw.len && !z.oom; ) {
		if (raw.data[i] == 0u) {
			uint32_t run = 1u;
			while (i + run < raw.len && raw.data[i + run] == 0u && run < 255u)
				run++;
			bw_u8(&z, 0u);
			bw_u8(&z, (uint8_t)run);
			i += run;
		} else {
			bw_u8(&z, raw.data[i]);
			i++;
		}
	}

	if (!z.oom && z.len < raw.len + 12u) {
		free(raw.data);
		*out_buf = z.data;
		*out_size = z.len;
		return 0;
	}
	free(z.data);

	/* 回退未压缩 AZSC */
	az_buf_writer_t w = {0};
	bw_u32(&w, AZ_CACHE_MAGIC);
	bw_u32(&w, AZ_IR3_ABI_VERSION);
	bw_u32(&w, (uint32_t)sizeof(*s));
	bw_write(&w, raw.data, raw.len);
	free(raw.data);
	if (w.oom) {
		free(w.data);
		return -ENOMEM;
	}
	*out_buf = w.data;
	*out_size = w.len;
	return 0;
}

int
az_ir3_shader_deserialize(const void *buf, size_t size, az_compiled_shader_t **out_shader)
{
	if (!buf || size < 12u || !out_shader)
		return -EINVAL;
	*out_shader = NULL;

	az_buf_reader_t r = {
		.p = (const uint8_t *)buf,
		.end = (const uint8_t *)buf + size,
		.ok = true,
	};
	uint32_t magic = br_u32(&r);
	uint32_t abi_ver = br_u32(&r);
	uint32_t struct_sz = br_u32(&r);
	if (abi_ver != AZ_IR3_ABI_VERSION || struct_sz != (uint32_t)sizeof(az_compiled_shader_t))
		return -EINVAL;

	if (magic == AZ_CACHE_MAGIC)
		return az_shader_unpack_raw(r.p, (size_t)(r.end - r.p), out_shader);

	if (magic == AZ_CACHE_MAGIC_Z) {
		uint32_t raw_len = br_u32(&r);
		if (!r.ok || raw_len < (uint32_t)sizeof(az_compiled_shader_t) + 12u ||
		    raw_len > 64u * 1024u * 1024u)
			return -EINVAL;
		uint8_t *raw = malloc(raw_len);
		if (!raw)
			return -ENOMEM;
		size_t out_pos = 0;
		while (r.p < r.end) {
			uint8_t b = *r.p++;
			if (b == 0u) {
				if (r.p >= r.end) {
					free(raw);
					return -EINVAL;
				}
				uint8_t run = *r.p++;
				if (run == 0u || out_pos + run > raw_len) {
					free(raw);
					return -EINVAL;
				}
				memset(raw + out_pos, 0, run);
				out_pos += run;
			} else {
				if (out_pos >= raw_len) {
					free(raw);
					return -EINVAL;
				}
				raw[out_pos++] = b;
			}
		}
		if (out_pos != raw_len) {
			free(raw);
			return -EINVAL;
		}
		int rc = az_shader_unpack_raw(raw, raw_len, out_shader);
		free(raw);
		return rc;
	}

	return -EINVAL;
}

static void
az_hash_mix(uint64_t h[2], const void *data, size_t len)
{
	const uint8_t *b = (const uint8_t *)data;
	for (size_t i = 0; i < len; i++) {
		h[0] = (h[0] ^ b[i]) * 0x100000001b3ULL;
		h[1] = (h[1] ^ b[i]) * 0x1000193ULL + (h[1] >> 29);
	}
}

static int
az_fc_cmp_index(const void *a, const void *b)
{
	const az_function_constant_t *ca = (const az_function_constant_t *)a;
	const az_function_constant_t *cb = (const az_function_constant_t *)b;
	if (ca->index < cb->index)
		return -1;
	if (ca->index > cb->index)
		return 1;
	return 0;
}

static void
az_hash_compile_options(uint64_t h[2], const az_compile_options_t *opts)
{
	if (!opts)
		return;
	az_hash_mix(h, &opts->fs_ibo_base, sizeof(opts->fs_ibo_base));
	uint8_t flags[2] = {
		(uint8_t)opts->enable_disasm,
		(uint8_t)opts->allow_preamble_retry
	};
	az_hash_mix(h, flags, sizeof(flags));

	/* 按 index 排序规范化函数常量后再哈希，消除 NSDictionary 随机顺序引起的跨进程缓存 Miss */
	if (opts->constants && opts->num_constants > 0u) {
		az_function_constant_t stack_fc[128];
		az_function_constant_t *sorted = stack_fc;
		if (opts->num_constants > 128u) {
			sorted = (az_function_constant_t *)malloc(
			    (size_t)opts->num_constants * sizeof(*sorted));
		}
		if (sorted) {
			memcpy(sorted, opts->constants,
			       (size_t)opts->num_constants * sizeof(*sorted));
			if (opts->num_constants > 1u)
				qsort(sorted, opts->num_constants, sizeof(*sorted), az_fc_cmp_index);
			for (uint32_t i = 0; i < opts->num_constants; i++) {
				az_hash_mix(h, &sorted[i].index, sizeof(uint32_t));
				az_hash_mix(h, &sorted[i].bits, sizeof(uint64_t));
				uint8_t sup = (uint8_t)sorted[i].supplied;
				az_hash_mix(h, &sup, 1);
			}
			if (sorted != stack_fc)
				free(sorted);
		} else {
			for (uint32_t i = 0; i < opts->num_constants; i++) {
				az_hash_mix(h, &opts->constants[i].index, sizeof(uint32_t));
				az_hash_mix(h, &opts->constants[i].bits, sizeof(uint64_t));
				uint8_t sup = (uint8_t)opts->constants[i].supplied;
				az_hash_mix(h, &sup, 1);
			}
		}
	}

	if (opts->known_buf_bytes && opts->known_buf_size > 0) {
		uint32_t ksz = (uint32_t)opts->known_buf_size;
		az_hash_mix(h, &opts->known_buf_binding, sizeof(uint32_t));
		az_hash_mix(h, &ksz, sizeof(uint32_t));
		if (opts->known_buf_mask) {
			uint8_t mtag = 1u;
			az_hash_mix(h, &mtag, 1u);
			az_hash_mix(h, opts->known_buf_mask, 32u);
			const uint8_t *src = (const uint8_t *)opts->known_buf_bytes;
			uint8_t norm[256];
			size_t n = opts->known_buf_size <= 256u ? opts->known_buf_size : 256u;
			for (size_t i = 0; i < n; i++) {
				bool keep = (opts->known_buf_mask[i >> 3] & (1u << (i & 7u))) != 0u;
				norm[i] = keep ? src[i] : 0u;
			}
			az_hash_mix(h, norm, n);
			if (opts->known_buf_size > 256u)
				az_hash_mix(h, src + 256u, opts->known_buf_size - 256u);
		} else {
			uint8_t mtag = 0u;
			az_hash_mix(h, &mtag, 1u);
			az_hash_mix(h, opts->known_buf_bytes, opts->known_buf_size);
		}
	}
}

static void
az_make_cache_filename(const az_ir3_compiler_t *c, uint32_t input_kind,
                       uint32_t stage_hint, const char *entry_name,
                       const void *input, size_t input_size,
                       const az_compile_options_t *opts,
                       char out_name[64])
{
	uint64_t h[2] = {0xcbf29ce484222325ULL, 0x84222325cbf29ce4ULL};
	uint32_t meta[4] = {
		AZ_IR3_ABI_VERSION, (uint32_t)sizeof(az_compiled_shader_t),
		input_kind, stage_hint
	};
	az_hash_mix(h, c->fingerprint, strlen(c->fingerprint));
	az_hash_mix(h, meta, sizeof(meta));
	if (entry_name)
		az_hash_mix(h, entry_name, strlen(entry_name));
	az_hash_mix(h, input, input_size);
	az_hash_compile_options(h, opts);
	snprintf(out_name, 64, "/%016" PRIx64 "%016" PRIx64 ".azsc", h[0], h[1]);
}

static az_compiled_shader_t *
az_cache_try_load_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long fsz = ftell(f);
	if (fsz <= 0 || fsz > 32 * 1024 * 1024) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	void *buf = malloc((size_t)fsz);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t rd = fread(buf, 1, (size_t)fsz, f);
	fclose(f);

	az_compiled_shader_t *s = NULL;
	if (rd == (size_t)fsz && az_ir3_shader_deserialize(buf, rd, &s) == 0) {
		s->from_cache = true;
		free(buf);
		/* r482：旧版编译的 Compute 着色器若使用 per-fiber 私有内存布局（未经 scratch 单 dword 拆分），
		 * 视为未命中重新编译，其余着色器缓存保持有效 */
		if (s->stage == AZ_STAGE_COMPUTE && s->pvtmem_size > 0u && !s->pvtmem_per_wave &&
		    (s->abi_version & AZ_ABI_FLAG_SCRATCH_SPLIT) == 0u) {
			az_compiled_shader_free(s);
			return NULL;
		}
		return s;
	}
	free(buf);
	return NULL;
}

static uint64_t
az_ram_cache_hash_key(const char *key)
{
	uint64_t h = 14695981039346656037ULL;
	for (const unsigned char *p = (const unsigned char *)key; *p != '\0'; p++) {
		h ^= (uint64_t)(*p);
		h *= 1099511628211ULL;
	}
	return h;
}

static az_compiled_shader_t *
az_compiled_shader_clone(const az_compiled_shader_t *src)
{
	if (!src)
		return NULL;
	az_compiled_shader_t *dst = malloc(sizeof(*dst));
	if (!dst)
		return NULL;
	*dst = *src;
	dst->bin = NULL;
	dst->immediates = NULL;
	dst->disasm = NULL;

	if (src->bin && (src->bin_bytes > 0u || src->bin_dwords > 0u)) {
		size_t bsz = (src->bin_bytes > 0u) ? (size_t)src->bin_bytes : ((size_t)src->bin_dwords * 4u);
		dst->bin = malloc(bsz);
		if (!dst->bin) {
			az_compiled_shader_free(dst);
			return NULL;
		}
		memcpy(dst->bin, src->bin, bsz);
	}
	if (src->immediates && src->num_immediates > 0u) {
		size_t isz = (size_t)src->num_immediates * sizeof(uint32_t);
		dst->immediates = malloc(isz);
		if (!dst->immediates) {
			az_compiled_shader_free(dst);
			return NULL;
		}
		memcpy(dst->immediates, src->immediates, isz);
	}
	if (src->disasm) {
		dst->disasm = strdup(src->disasm);
		if (!dst->disasm) {
			az_compiled_shader_free(dst);
			return NULL;
		}
	}
	return dst;
}

static az_compiled_shader_t *
az_ram_cache_lookup(az_ir3_compiler_t *c, const char *key)
{
	if (!c || !c->ram_cache || !key || !key[0])
		return NULL;
	const uint64_t h = az_ram_cache_hash_key(key);
	const uint32_t base = (uint32_t)(h & (AZ_IR3_RAM_CACHE_SETS - 1u)) * AZ_IR3_RAM_CACHE_WAYS;
	az_compiled_shader_t *clone = NULL;

	pthread_rwlock_rdlock(&c->ram_cache_lock);
	for (uint32_t w = 0u; w < AZ_IR3_RAM_CACHE_WAYS; w++) {
		az_ram_cache_entry_t *e = &c->ram_cache[base + w];
		if (e->occupied && e->hash == h && e->shader && strcmp(e->key, key) == 0) {
			clone = az_compiled_shader_clone(e->shader);
			if (clone) {
				clone->from_cache = true;
				uint64_t tick = atomic_fetch_add_explicit(&c->ram_cache_tick, 1ULL, memory_order_relaxed) + 1ULL;
				atomic_store_explicit(&e->lru_tick, tick, memory_order_relaxed);
			}
			break;
		}
	}
	pthread_rwlock_unlock(&c->ram_cache_lock);
	return clone;
}

static void
az_ram_cache_store(az_ir3_compiler_t *c, const char *key, const az_compiled_shader_t *s)
{
	if (!c || !c->ram_cache || !key || !key[0] || !s)
		return;
	size_t klen = strlen(key);
	if (klen >= sizeof(c->ram_cache[0].key))
		return;
	az_compiled_shader_t *copy = az_compiled_shader_clone(s);
	if (!copy)
		return;
	copy->from_cache = true;

	const uint64_t h = az_ram_cache_hash_key(key);
	const uint32_t base = (uint32_t)(h & (AZ_IR3_RAM_CACHE_SETS - 1u)) * AZ_IR3_RAM_CACHE_WAYS;
	const uint64_t tick = atomic_fetch_add_explicit(&c->ram_cache_tick, 1ULL, memory_order_relaxed) + 1ULL;
	az_compiled_shader_t *evicted = NULL;

	pthread_rwlock_wrlock(&c->ram_cache_lock);
	int same_idx = -1;
	int empty_idx = -1;
	uint32_t oldest_idx = base;
	uint64_t oldest = UINT64_MAX;
	for (uint32_t w = 0u; w < AZ_IR3_RAM_CACHE_WAYS; w++) {
		az_ram_cache_entry_t *e = &c->ram_cache[base + w];
		if (!e->occupied) {
			if (empty_idx < 0)
				empty_idx = (int)(base + w);
			continue;
		}
		if (e->hash == h && strcmp(e->key, key) == 0) {
			same_idx = (int)(base + w);
			break;
		}
		uint64_t t = atomic_load_explicit(&e->lru_tick, memory_order_relaxed);
		if (t < oldest) {
			oldest = t;
			oldest_idx = base + w;
		}
	}
	uint32_t target = (same_idx >= 0) ? (uint32_t)same_idx
	                : ((empty_idx >= 0) ? (uint32_t)empty_idx : oldest_idx);
	az_ram_cache_entry_t *dst = &c->ram_cache[target];
	if (dst->occupied && dst->shader) {
		evicted = dst->shader;
	}
	dst->occupied = true;
	dst->hash = h;
	memcpy(dst->key, key, klen + 1u);
	dst->shader = copy;
	atomic_store_explicit(&dst->lru_tick, tick, memory_order_relaxed);
	pthread_rwlock_unlock(&c->ram_cache_lock);

	if (evicted)
		az_compiled_shader_free(evicted);
}

static az_compiled_shader_t *
az_cache_lookup(az_ir3_compiler_t *c, const char *file_suffix)
{
	az_compiled_shader_t *ram_hit = az_ram_cache_lookup(c, file_suffix);
	if (ram_hit)
		return ram_hit;

	char path[1024];
	if (c->cache_dir && c->cache_dir[0]) {
		snprintf(path, sizeof(path), "%s%s", c->cache_dir, file_suffix);
		az_compiled_shader_t *s = az_cache_try_load_file(path);
		if (s) {
			az_ram_cache_store(c, file_suffix, s);
			return s;
		}
	}
	if (c->cache_seed_dir && c->cache_seed_dir[0]) {
		const char *p = c->cache_seed_dir;
		while (p && *p) {
			const char *colon = strchr(p, ':');
			size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
			if (dlen > 0 && dlen + strlen(file_suffix) + 1 < sizeof(path)) {
				memcpy(path, p, dlen);
				strcpy(path + dlen, file_suffix);
				az_compiled_shader_t *s = az_cache_try_load_file(path);
				if (s) {
					az_ram_cache_store(c, file_suffix, s);
					return s;
				}
			}
			p = colon ? colon + 1 : NULL;
		}
	}
	return NULL;
}

static void
az_cache_store(az_ir3_compiler_t *c, const char *file_suffix,
               const az_compiled_shader_t *s)
{
	if (!c || !file_suffix || !s)
		return;
	/* 先写入 2048 槽进程内 RAM 缓存，立即可见 */
	az_ram_cache_store(c, file_suffix, s);
	if (!c->cache_dir || !c->cache_dir[0])
		return;

	void *blob = NULL;
	size_t blob_sz = 0;
	if (az_ir3_shader_serialize(s, &blob, &blob_sz) != 0 || !blob || blob_sz == 0u) {
		free(blob);
		return;
	}

	az_disk_write_job_t *job = (az_disk_write_job_t *)calloc(1, sizeof(*job));
	if (!job) {
		free(blob);
		return;
	}
	az_copy_str(job->file_suffix, sizeof(job->file_suffix), file_suffix);
	job->blob = blob;
	job->blob_sz = blob_sz;

	bool fallback_sync = false;
	pthread_mutex_lock(&c->disk_lock);
	if (c->disk_shutdown || c->disk_pending >= AZ_DISK_CACHE_MAX_QUEUE) {
		pthread_mutex_unlock(&c->disk_lock);
		free(job->blob);
		free(job);
		return;
	}
	if (!c->disk_thread_started) {
		pthread_attr_t attr;
		pthread_attr_init(&attr);
#if defined(__APPLE__)
		pthread_attr_set_qos_class_np(&attr, QOS_CLASS_BACKGROUND, 0);
#endif
		if (pthread_create(&c->disk_thread, &attr, az_disk_cache_worker, c) == 0) {
			c->disk_thread_started = true;
		} else {
			fallback_sync = true;
		}
		pthread_attr_destroy(&attr);
	}
	if (!fallback_sync) {
		if (c->disk_tail != NULL)
			c->disk_tail->next = job;
		else
			c->disk_head = job;
		c->disk_tail = job;
		c->disk_pending++;
		pthread_cond_signal(&c->disk_cond);
	}
	pthread_mutex_unlock(&c->disk_lock);

	if (fallback_sync) {
		mkdir(c->cache_dir, 0777);
		az_disk_write_one(c->cache_dir, job->file_suffix, job->blob, job->blob_sz);
		free(job->blob);
		free(job);
	}
}

/* ---- NIR 辅助与 Lowering Pass ------------------------------------------- */

static az_tex_dim_t
az_tex_dim_from_glsl(enum glsl_sampler_dim dim)
{
	switch (dim) {
	case GLSL_SAMPLER_DIM_1D: return AZ_TEX_DIM_1D;
	case GLSL_SAMPLER_DIM_2D: return AZ_TEX_DIM_2D;
	case GLSL_SAMPLER_DIM_3D: return AZ_TEX_DIM_3D;
	case GLSL_SAMPLER_DIM_CUBE: return AZ_TEX_DIM_CUBE;
	case GLSL_SAMPLER_DIM_MS: return AZ_TEX_DIM_MS;
	default: return AZ_TEX_DIM_NONE;
	}
}

static az_elem_class_t
az_elem_from_nir_alu(nir_alu_type t)
{
	switch (nir_alu_type_get_base_type(t)) {
	case nir_type_uint: return AZ_ELEM_UINT;
	case nir_type_int: return AZ_ELEM_INT;
	default: return AZ_ELEM_FLOAT;
	}
}

typedef struct az_known_buf_ctx {
	uint32_t       binding;
	const uint8_t *bytes;
	size_t         size;
	const uint8_t *mask; /* 可选 32B (256-bit) 掩码，NULL=全有效 */
} az_known_buf_ctx_t;

static bool
az_fold_known_ubo_load(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	const az_known_buf_ctx_t *k = (const az_known_buf_ctx_t *)data;
	if (intr->intrinsic != nir_intrinsic_load_ubo ||
	    !nir_src_is_const(intr->src[0]) || !nir_src_is_const(intr->src[1]))
		return false;
	if (nir_src_as_uint(intr->src[0]) != k->binding)
		return false;
	unsigned bits = intr->def.bit_size;
	unsigned comps = intr->def.num_components;
	uint64_t at = nir_src_as_uint(intr->src[1]);
	uint64_t nbytes = (uint64_t)comps * (bits / 8u);
	if (bits % 8 != 0 || nbytes == 0 || at + nbytes > k->size)
		return false;
	if (k->mask) {
		for (uint64_t off = at; off < at + nbytes; off++) {
			if (off >= 256u || (k->mask[off >> 3] & (1u << (off & 7u))) == 0u)
				return false;
		}
	}
	nir_const_value vals[NIR_MAX_VEC_COMPONENTS];
	for (unsigned i = 0; i < comps; i++) {
		uint64_t v = 0;
		memcpy(&v, k->bytes + at + i * (bits / 8), bits / 8);
		vals[i] = nir_const_value_for_raw_uint(v, bits);
	}
	b->cursor = nir_before_instr(&intr->instr);
	nir_def_replace(&intr->def, nir_build_imm(b, comps, bits, vals));
	return true;
}

static bool
az_nir_alu_is_cf_pred(nir_op op)
{
	switch (op) {
	case nir_op_ieq:
	case nir_op_ine:
	case nir_op_ilt:
	case nir_op_ige:
	case nir_op_ult:
	case nir_op_uge:
	case nir_op_feq:
	case nir_op_fneu:
	case nir_op_flt:
	case nir_op_fge:
	case nir_op_bcsel:
	case nir_op_b2b1:
	case nir_op_b2i8:
	case nir_op_b2i16:
	case nir_op_b2i32:
	case nir_op_b2i64:
	case nir_op_b2f16:
	case nir_op_b2f32:
	case nir_op_bany_inequal2:
	case nir_op_bany_inequal3:
	case nir_op_bany_inequal4:
	case nir_op_ball_iequal2:
	case nir_op_ball_iequal3:
	case nir_op_ball_iequal4:
	case nir_op_bany_fnequal2:
	case nir_op_bany_fnequal3:
	case nir_op_bany_fnequal4:
	case nir_op_ball_fequal2:
	case nir_op_ball_fequal3:
	case nir_op_ball_fequal4:
		return true;
	default:
		return false;
	}
}

static bool
az_nir_src_is_mem_offset(const nir_intrinsic_instr *ui, const nir_src *src)
{
	switch (ui->intrinsic) {
	case nir_intrinsic_load_ssbo:
	case nir_intrinsic_load_ubo:
	case nir_intrinsic_ssbo_atomic:
	case nir_intrinsic_ssbo_atomic_swap:
		return src == &ui->src[1];
	case nir_intrinsic_store_ssbo:
		return src == &ui->src[2];
	case nir_intrinsic_load_global:
	case nir_intrinsic_load_global_constant:
	case nir_intrinsic_load_scratch:
	case nir_intrinsic_global_atomic:
	case nir_intrinsic_global_atomic_swap:
		return src == &ui->src[0];
	case nir_intrinsic_store_global:
	case nir_intrinsic_store_scratch:
		return src == &ui->src[1];
	default:
		return false;
	}
}

/* NIR 自动 256-bit spec_byte_mask 分析器：
 * 识别 FS 候选决定常量缓冲（最小 index 且 0 < size <= 256B），逐字节追踪其 load_ubo 消费去向：
 *   1. 未读取的 Padding 字节自动排除（过滤 QuartzCore FragmentShaderConfig 9B+ 栈垃圾）；
 *   2. 仅流向内存地址/偏移操作数的字节自动排除（过滤 RenderBox UberGlobals offset 22..23 动态 SSBO 偏移）；
 *   3. 仅保留实际读取且参与控制流/配置判定的有效字节，存入 out->spec_byte_mask[32]。 */
static void
az_analyze_spec_byte_mask(nir_shader *nir, az_compiled_shader_t *out)
{
	out->spec_buf_slot = -1;
	out->spec_buf_size = 0u;
	memset(out->spec_byte_mask, 0, sizeof(out->spec_byte_mask));

	if (!nir || nir->info.stage != MESA_SHADER_FRAGMENT)
		return;

	int best_slot = -1;
	uint32_t best_size = 0u;
	for (uint32_t i = 0u; i < out->num_resources; i++) {
		const az_resource_binding_t *r = &out->resources[i];
		if (r->kind == AZ_RES_CONSTANT_BUFFER &&
		    r->size_bytes > 0u && r->size_bytes <= 256u &&
		    (best_slot < 0 || r->index < (uint32_t)best_slot)) {
			best_slot = (int)r->index;
			best_size = r->size_bytes;
		}
	}
	if (best_slot < 0 || best_size == 0u || best_size > 256u)
		return;

	uint8_t read_mask[32] = {0};
	uint8_t cf_mask[32] = {0};
	uint8_t addr_only_mask[32] = {0};
	bool has_any_cf = false;

	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
				if (intr->intrinsic != nir_intrinsic_load_ubo ||
				    !nir_src_is_const(intr->src[0]) ||
				    !nir_src_is_const(intr->src[1]))
					continue;
				if (nir_src_as_uint(intr->src[0]) != (uint64_t)best_slot)
					continue;

				unsigned bits = intr->def.bit_size;
				unsigned comps = intr->def.num_components;
				uint64_t off = nir_src_as_uint(intr->src[1]);
				uint64_t nbytes = (uint64_t)comps * (bits / 8u);
				if (bits % 8u != 0u || nbytes == 0u || off >= best_size)
					continue;

				/* 有界 BFS 追踪当前 load_ubo 的 SSA 消费者 */
				nir_def *q[32];
				uint8_t qd[32];
				uint32_t qh = 0u, qt = 0u;
				q[qt] = &intr->def;
				qd[qt] = 0u;
				qt++;
				bool feeds_cf = false;
				bool feeds_addr = false;

				while (qh < qt) {
					nir_def *cur = q[qh];
					uint8_t dep = qd[qh];
					qh++;

					nir_foreach_if_use(if_src, cur) {
						(void)if_src;
						feeds_cf = true;
					}
					nir_foreach_use(src, cur) {
						nir_instr *u = nir_src_use_instr(src);
						if (!u)
							continue;
						if (u->type == nir_instr_type_intrinsic) {
							nir_intrinsic_instr *ui = nir_instr_as_intrinsic(u);
							if (az_nir_src_is_mem_offset(ui, src))
								feeds_addr = true;
						} else if (u->type == nir_instr_type_alu) {
							nir_alu_instr *a = nir_instr_as_alu(u);
							if (az_nir_alu_is_cf_pred(a->op)) {
								feeds_cf = true;
							} else if (dep < 6u && qt < 32u) {
								bool seen = false;
								for (uint32_t v = 0u; v < qt; v++) {
									if (q[v] == &a->def) {
										seen = true;
										break;
									}
								}
								if (!seen) {
									q[qt] = &a->def;
									qd[qt] = (uint8_t)(dep + 1u);
									qt++;
								}
							}
						} else if (u->type == nir_instr_type_phi && dep < 6u && qt < 32u) {
							nir_phi_instr *phi = nir_instr_as_phi(u);
							bool seen = false;
							for (uint32_t v = 0u; v < qt; v++) {
								if (q[v] == &phi->def) {
									seen = true;
									break;
								}
							}
							if (!seen) {
								q[qt] = &phi->def;
								qd[qt] = (uint8_t)(dep + 1u);
								qt++;
							}
						}
					}
				}

				uint64_t end = off + nbytes;
				if (end > best_size)
					end = best_size;
				for (uint64_t b = off; b < end; b++) {
					uint8_t bit = (uint8_t)(1u << (b & 7u));
					if (feeds_addr && !feeds_cf) {
						addr_only_mask[b >> 3] |= bit;
					} else {
						read_mask[b >> 3] |= bit;
						if (feeds_cf) {
							cf_mask[b >> 3] |= bit;
							has_any_cf = true;
						}
					}
				}
			}
		}
	}

	if (!has_any_cf)
		return;

	uint8_t any_nonzero = 0u;
	for (uint32_t i = 0u; i < 32u; i++) {
		uint8_t m = (uint8_t)(read_mask[i] & (uint8_t)~addr_only_mask[i]);
		out->spec_byte_mask[i] = m;
		any_nonzero |= m;
	}
	if (any_nonzero != 0u) {
		out->spec_buf_slot = (int8_t)best_slot;
		out->spec_buf_size = (uint16_t)best_size;
	}
}

static bool
az_lower_point_coord(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	(void)data;
	if (intr->intrinsic != nir_intrinsic_load_point_coord)
		return false;
	nir_variable *pc = nir_find_variable_with_location(b->shader, nir_var_shader_in,
	                                                   VARYING_SLOT_PNTC);
	if (!pc) {
		pc = nir_create_variable_with_location(b->shader, nir_var_shader_in,
		                                       VARYING_SLOT_PNTC, glsl_vec_type(2));
	}
	b->cursor = nir_before_instr(&intr->instr);
	nir_def_rewrite_uses(&intr->def, nir_load_var(b, pc));
	nir_instr_remove(&intr->instr);
	return true;
}

static bool
az_lower_half_deriv(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	(void)data;
	switch (intr->intrinsic) {
	case nir_intrinsic_ddx:
	case nir_intrinsic_ddx_fine:
	case nir_intrinsic_ddx_coarse:
	case nir_intrinsic_ddy:
	case nir_intrinsic_ddy_fine:
	case nir_intrinsic_ddy_coarse:
		break;
	default:
		return false;
	}
	if (intr->def.bit_size != 16)
		return false;
	b->cursor = nir_before_instr(&intr->instr);
	nir_def *wide = nir_f2f32(b, intr->src[0].ssa);
	nir_intrinsic_instr *d = nir_intrinsic_instr_create(b->shader, intr->intrinsic);
	d->num_components = intr->num_components;
	d->src[0] = nir_src_for_ssa(wide);
	nir_def_init(&d->instr, &d->def, intr->num_components, 32);
	nir_builder_instr_insert(b, &d->instr);
	nir_def_rewrite_uses(&intr->def, nir_f2f16(b, &d->def));
	nir_instr_remove(&intr->instr);
	return true;
}

static nir_def *
az_clz32(nir_builder *b, nir_def *v)
{
	return nir_isub(b, nir_imm_int(b, 31), nir_ufind_msb(b, v));
}

static bool
az_lower_uclz(nir_builder *b, nir_instr *instr, void *data)
{
	(void)data;
	if (instr->type != nir_instr_type_alu)
		return false;
	nir_alu_instr *alu = nir_instr_as_alu(instr);
	if (alu->op != nir_op_uclz)
		return false;
	b->cursor = nir_before_instr(instr);
	nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
	nir_def *r;
	if (x->bit_size == 64) {
		nir_def *hi = nir_unpack_64_2x32_split_y(b, x);
		nir_def *lo = nir_unpack_64_2x32_split_x(b, x);
		r = nir_bcsel(b, nir_ieq_imm(b, hi, 0),
		              nir_iadd_imm(b, az_clz32(b, lo), 32), az_clz32(b, hi));
	} else if (x->bit_size < 32) {
		r = nir_iadd_imm(b, az_clz32(b, nir_u2u32(b, x)), -(int64_t)(32 - x->bit_size));
	} else {
		r = az_clz32(b, x);
	}
	nir_def_replace(&alu->def, r);
	return true;
}

static bool
az_lower_ffma_to_fmad(nir_builder *b, nir_instr *instr, void *data)
{
	(void)data;
	if (instr->type != nir_instr_type_alu)
		return false;
	nir_alu_instr *alu = nir_instr_as_alu(instr);
	if (alu->op != nir_op_ffma)
		return false;
	b->cursor = nir_before_instr(instr);
	nir_def *a = nir_ssa_for_alu_src(b, alu, 0);
	nir_def *m = nir_ssa_for_alu_src(b, alu, 1);
	nir_def *d = nir_ssa_for_alu_src(b, alu, 2);
	nir_def_replace(&alu->def, nir_fmad(b, a, m, d));
	return true;
}

static bool
az_shift_ssbo(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	int src;
	switch (intr->intrinsic) {
	case nir_intrinsic_load_ssbo:
	case nir_intrinsic_ssbo_atomic:
	case nir_intrinsic_ssbo_atomic_swap:
	case nir_intrinsic_get_ssbo_size:
		src = 0;
		break;
	case nir_intrinsic_store_ssbo:
		src = 1;
		break;
	default:
		return false;
	}
	uint32_t base = *(const uint32_t *)data;
	b->cursor = nir_before_instr(&intr->instr);
	nir_src_rewrite(&intr->src[src], nir_iadd_imm(b, intr->src[src].ssa, (int64_t)base));
	return true;
}

static bool
az_widen_half_varying(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	(void)data;
	if (intr->intrinsic == nir_intrinsic_store_output &&
	    b->shader->info.stage == MESA_SHADER_VERTEX) {
		if (nir_src_bit_size(intr->src[0]) != 16)
			return false;
		nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_src_type(intr));
		b->cursor = nir_before_instr(&intr->instr);
		nir_def *w = (base == nir_type_float) ? nir_f2f32(b, intr->src[0].ssa) :
		             (base == nir_type_int)   ? nir_i2i32(b, intr->src[0].ssa) :
		                                        nir_u2u32(b, intr->src[0].ssa);
		nir_src_rewrite(&intr->src[0], w);
		nir_intrinsic_set_src_type(intr, (nir_alu_type)(base | 32));
		return true;
	}
	if ((intr->intrinsic == nir_intrinsic_load_interpolated_input ||
	     intr->intrinsic == nir_intrinsic_load_input) &&
	    b->shader->info.stage == MESA_SHADER_FRAGMENT) {
		if (intr->def.bit_size != 16)
			return false;
		nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
		nir_intrinsic_instr *wide =
			nir_instr_as_intrinsic(nir_instr_clone(b->shader, &intr->instr));
		wide->def.bit_size = 32;
		nir_intrinsic_set_dest_type(wide, (nir_alu_type)(base | 32));
		b->cursor = nir_before_instr(&intr->instr);
		nir_builder_instr_insert(b, &wide->instr);
		nir_def *n = (base == nir_type_float) ? nir_f2f16(b, &wide->def) :
		                                        nir_u2u16(b, &wide->def);
		nir_def_rewrite_uses(&intr->def, n);
		nir_instr_remove(&intr->instr);
		return true;
	}
	return false;
}

typedef struct az_fb_counts {
	unsigned layer;
	unsigned sample;
} az_fb_counts_t;

static bool
az_count_layer_sample(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
	(void)b;
	az_fb_counts_t *c = (az_fb_counts_t *)data;
	if (in->intrinsic == nir_intrinsic_load_layer_id)
		c->layer++;
	if (in->intrinsic == nir_intrinsic_load_sample_id)
		c->sample++;
	return false;
}

static bool
az_zero_layer_sample(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
	const az_fb_counts_t *own = (const az_fb_counts_t *)data;
	if (!((in->intrinsic == nir_intrinsic_load_layer_id && own->layer == 0) ||
	      (in->intrinsic == nir_intrinsic_load_sample_id && own->sample == 0)))
		return false;
	b->cursor = nir_before_instr(&in->instr);
	nir_def_rewrite_uses(&in->def, nir_imm_intN_t(b, 0, in->def.bit_size));
	nir_instr_remove(&in->instr);
	return true;
}

typedef struct az_scratch_slot {
	uint32_t off;
	uint32_t bytes;
	uint8_t  bit_size;
	uint8_t  comp;
	nir_def *val;
} az_scratch_slot_t;

typedef struct az_scratch_range {
	uint32_t lo;
	uint32_t hi;
} az_scratch_range_t;

/*
 * 严格保守的常量偏移私有栈优化 Pass：
 *   仅当整个函数不存在任何非常量偏移的 load_scratch / store_scratch，
 *   且不存在 load_scratch_base_ptr（未取栈指针）时启用：
 *   1) 基本块内按分量定常偏移 Store-to-Load Forwarding（写前必清除一切字节重叠项，不跨位宽双关）；
 *   2) 全函数精确死字节区间 store_scratch 消除；
 *   3) 若全函数不再有任何 load_scratch，彻底删除全部残留 store_scratch 并将 nir->scratch_size 归零。
 */
/*
 * r482：Compute 着色器把多分量 32-bit scratch 读写拆成单 dword。
 * ir3 只在全部 ldp/stp 都是单分量时才对 Compute 启用 per-wave 私有内存布局（同一偏移的相邻线程地址连续、访存合并）；
 * 否则退回 per-fiber 布局，一条 vec4 ldp 会打散成一个 wave 线程数那么多条缓存行。
 * r480 实测 VideoToolbox 的 VTMTSComputeFunction（每线程 1536B scratch）单次提交独占 GPU 93~120ms。
 */

static bool
az_split_scratch_instr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	(void)data;
	if (intr->intrinsic == nir_intrinsic_load_scratch) {
		const unsigned nc = intr->def.num_components;
		const unsigned bits = intr->def.bit_size;
		if (nc <= 1u || (bits != 32u && bits != 16u) || nc > NIR_MAX_VEC_COMPONENTS)
			return false;
		const unsigned eb = bits / 8u;
		b->cursor = nir_before_instr(&intr->instr);
		nir_def *off = intr->src[0].ssa;
		const unsigned am = nir_intrinsic_align_mul(intr) ? nir_intrinsic_align_mul(intr) : eb;
		const unsigned ao = nir_intrinsic_align_offset(intr);
		nir_def *comps[NIR_MAX_VEC_COMPONENTS];
		for (unsigned i = 0; i < nc; i++) {
			comps[i] = nir_load_scratch(b, 1, bits, nir_iadd_imm(b, off, (int64_t)(i * eb)),
			                            .align_mul = am, .align_offset = (ao + i * eb) % am);
		}
		nir_def_replace(&intr->def, nir_vec(b, comps, nc));
		return true;
	}
	if (intr->intrinsic == nir_intrinsic_store_scratch) {
		nir_def *val = intr->src[0].ssa;
		const unsigned nc = val->num_components;
		const unsigned bits = val->bit_size;
		if (nc <= 1u || (bits != 32u && bits != 16u))
			return false;
		const unsigned eb = bits / 8u;
		b->cursor = nir_before_instr(&intr->instr);
		nir_def *off = intr->src[1].ssa;
		const unsigned am = nir_intrinsic_align_mul(intr) ? nir_intrinsic_align_mul(intr) : eb;
		const unsigned ao = nir_intrinsic_align_offset(intr);
		const unsigned wm = nir_intrinsic_write_mask(intr);
		for (unsigned i = 0; i < nc; i++) {
			if ((wm & (1u << i)) == 0u)
				continue;
			nir_store_scratch(b, nir_channel(b, val, i), nir_iadd_imm(b, off, (int64_t)(i * eb)),
			                  .align_mul = am, .align_offset = (ao + i * eb) % am, .write_mask = 0x1);
		}
		nir_instr_remove(&intr->instr);
		return true;
	}
	return false;
}

static bool
az_opt_const_scratch(nir_shader *nir)
{
	if (!nir || nir->scratch_size == 0)
		return false;
	nir_function_impl *impl = nir_shader_get_entrypoint(nir);
	if (!impl)
		return false;

	bool any_load = false;
	bool any_store = false;
	nir_foreach_block(block, impl) {
		nir_foreach_instr(instr, block) {
			if (instr->type != nir_instr_type_intrinsic)
				continue;
			nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
			if (intr->intrinsic == nir_intrinsic_load_scratch_base_ptr)
				return false;
			if (intr->intrinsic == nir_intrinsic_load_scratch) {
				if (!nir_src_is_const(intr->src[0]) || (intr->def.bit_size % 8) != 0)
					return false;
				any_load = true;
			} else if (intr->intrinsic == nir_intrinsic_store_scratch) {
				unsigned bs = nir_src_bit_size(intr->src[0]);
				if (!nir_src_is_const(intr->src[1]) || (bs % 8) != 0)
					return false;
				any_store = true;
			}
		}
	}

	bool progress = false;

	/* 阶段 1：块内常量偏移 Store-to-Load Forwarding */
	if (any_load && any_store) {
		nir_builder b = nir_builder_create(impl);
		nir_foreach_block(block, impl) {
			az_scratch_slot_t slots[256];
			uint32_t nslots = 0;

			nir_foreach_instr_safe(instr, block) {
				if (instr->type == nir_instr_type_call) {
					nslots = 0;
					continue;
				}
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
				if (intr->intrinsic == nir_intrinsic_store_scratch) {
					uint32_t off = (uint32_t)nir_src_as_uint(intr->src[1]);
					unsigned bs = nir_src_bit_size(intr->src[0]);
					uint32_t eb = bs / 8u;
					unsigned comps = intr->num_components;
					unsigned wrmask = nir_intrinsic_write_mask(intr);
					uint32_t s_lo = off;
					uint32_t s_hi = off + (uint32_t)comps * eb;

					/* 清除所有与当前写区间 [s_lo, s_hi) 字节重叠的旧记录 */
					uint32_t dst_i = 0;
					for (uint32_t k = 0; k < nslots; k++) {
						uint32_t e_lo = slots[k].off;
						uint32_t e_hi = e_lo + slots[k].bytes;
						if (e_lo < s_hi && s_lo < e_hi)
							continue;
						if (dst_i != k)
							slots[dst_i] = slots[k];
						dst_i++;
					}
					nslots = dst_i;

					/* 拆成按分量记录，天然支持向量写 -> 标量/子向量读与部分写掩码 */
					nir_def *val = intr->src[0].ssa;
					for (unsigned c = 0; c < comps; c++) {
						if ((wrmask & (1u << c)) == 0)
							continue;
						if (nslots < 256u) {
							slots[nslots].off = off + (uint32_t)c * eb;
							slots[nslots].bytes = eb;
							slots[nslots].bit_size = (uint8_t)bs;
							slots[nslots].comp = (uint8_t)c;
							slots[nslots].val = val;
							nslots++;
						}
					}
				} else if (intr->intrinsic == nir_intrinsic_load_scratch) {
					uint32_t off = (uint32_t)nir_src_as_uint(intr->src[0]);
					unsigned bs = intr->def.bit_size;
					uint32_t eb = bs / 8u;
					unsigned comps = intr->def.num_components;
					if (comps == 0 || comps > NIR_MAX_VEC_COMPONENTS)
						continue;

					nir_def *found_val[NIR_MAX_VEC_COMPONENTS];
					uint8_t found_comp[NIR_MAX_VEC_COMPONENTS];
					bool all_hit = true;
					for (unsigned c = 0; c < comps; c++) {
						uint32_t want_off = off + (uint32_t)c * eb;
						bool hit = false;
						for (uint32_t k = 0; k < nslots; k++) {
							if (slots[k].off == want_off &&
							    slots[k].bytes == eb &&
							    slots[k].bit_size == bs) {
								found_val[c] = slots[k].val;
								found_comp[c] = slots[k].comp;
								hit = true;
								break;
							}
						}
						if (!hit) {
							all_hit = false;
							break;
						}
					}
					if (all_hit) {
						b.cursor = nir_before_instr(&intr->instr);
						nir_def *repl = NULL;
						if (comps == 1 && found_val[0]->num_components == 1 && found_comp[0] == 0) {
							repl = found_val[0];
						} else {
							nir_def *parts[NIR_MAX_VEC_COMPONENTS];
							for (unsigned c = 0; c < comps; c++) {
								if (found_val[c]->num_components == 1 && found_comp[c] == 0)
									parts[c] = found_val[c];
								else
									parts[c] = nir_channel(&b, found_val[c], found_comp[c]);
							}
							repl = (comps == 1) ? parts[0] : nir_vec(&b, parts, comps);
						}
						nir_def_rewrite_uses(&intr->def, repl);
						nir_instr_remove(&intr->instr);
						progress = true;
					}
				}
			}
		}
	}

	/* 阶段 2：全函数死字节区间 store_scratch 消除 & 无读时 scratch_size 归零 */
	az_scratch_range_t reads[512];
	uint32_t nreads = 0;
	bool reads_overflow = false;
	nir_foreach_block(block, impl) {
		nir_foreach_instr(instr, block) {
			if (instr->type != nir_instr_type_intrinsic)
				continue;
			nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
			if (intr->intrinsic != nir_intrinsic_load_scratch)
				continue;
			uint32_t r_lo = (uint32_t)nir_src_as_uint(intr->src[0]);
			uint32_t r_hi = r_lo + (uint32_t)intr->def.num_components * (intr->def.bit_size / 8u);
			bool dup = false;
			for (uint32_t k = 0; k < nreads; k++) {
				if (reads[k].lo == r_lo && reads[k].hi == r_hi) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				if (nreads < 512u) {
					reads[nreads].lo = r_lo;
					reads[nreads].hi = r_hi;
					nreads++;
				} else {
					reads_overflow = true;
				}
			}
		}
	}

	if (!reads_overflow) {
		uint32_t min_off = UINT32_MAX;
		uint32_t max_hi = 0u;
		nir_foreach_block(block, impl) {
			nir_foreach_instr_safe(instr, block) {
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
				if (intr->intrinsic == nir_intrinsic_store_scratch) {
					uint32_t s_lo = (uint32_t)nir_src_as_uint(intr->src[1]);
					uint32_t s_hi = s_lo + (uint32_t)intr->num_components *
					                (nir_src_bit_size(intr->src[0]) / 8u);
					bool live = false;
					for (uint32_t k = 0; k < nreads; k++) {
						if (s_lo < reads[k].hi && reads[k].lo < s_hi) {
							live = true;
							break;
						}
					}
					if (!live) {
						nir_instr_remove(&intr->instr);
						progress = true;
					} else {
						if (s_lo < min_off) min_off = s_lo;
						if (s_hi > max_hi) max_hi = s_hi;
					}
				} else if (intr->intrinsic == nir_intrinsic_load_scratch) {
					uint32_t r_lo = (uint32_t)nir_src_as_uint(intr->src[0]);
					uint32_t r_hi = r_lo + (uint32_t)intr->def.num_components *
					                (intr->def.bit_size / 8u);
					if (r_lo < min_off) min_off = r_lo;
					if (r_hi > max_hi) max_hi = r_hi;
				}
			}
		}
		if (nreads == 0) {
			nir->scratch_size = 0;
			progress = true;
		} else if (min_off != UINT32_MAX && max_hi > min_off) {
			/* 阶段 3：活跃常量私有栈紧缩重映射，剥离死分支前端 alloca/global 占位空洞 */
			uint32_t base_shift = min_off & ~15u;
			uint32_t new_sz = (max_hi - base_shift + 15u) & ~15u;
			if (base_shift > 0u || new_sz < nir->scratch_size) {
				if (base_shift > 0u) {
					nir_builder rb = nir_builder_create(impl);
					nir_foreach_block(block, impl) {
						nir_foreach_instr(instr, block) {
							if (instr->type != nir_instr_type_intrinsic)
								continue;
							nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
							if (intr->intrinsic == nir_intrinsic_load_scratch) {
								uint32_t old_off = (uint32_t)nir_src_as_uint(intr->src[0]);
								rb.cursor = nir_before_instr(instr);
								nir_src_rewrite(&intr->src[0], nir_imm_int(&rb, (int)(old_off - base_shift)));
							} else if (intr->intrinsic == nir_intrinsic_store_scratch) {
								uint32_t old_off = (uint32_t)nir_src_as_uint(intr->src[1]);
								rb.cursor = nir_before_instr(instr);
								nir_src_rewrite(&intr->src[1], nir_imm_int(&rb, (int)(old_off - base_shift)));
							}
						}
					}
				}
				nir->scratch_size = new_sz;
				progress = true;
			}
		}
	}

	if (progress) {
		nir_progress(true, impl, nir_metadata_control_flow);
		nir_opt_copy_prop(nir);
		nir_opt_dce(nir);
	}
	return progress;
}

static bool
az_lower_fb_read(nir_shader *nir, const az_compiled_shader_t *out,
                 uint8_t fb_targets[AZ_IR3_MAX_TEX_SLOTS],
                 char *err_buf, size_t err_size)
{
	if (nir->info.stage != MESA_SHADER_FRAGMENT || !nir->info.fs.uses_fbfetch_output)
		return true;

	az_fb_counts_t own = {0};
	nir_shader_intrinsics_pass(nir, az_count_layer_sample, nir_metadata_all, &own);
	nir_lower_fb_read(nir);
	nir_shader_intrinsics_pass(nir, az_zero_layer_sample, nir_metadata_control_flow, &own);

	/* 仅避让优化后真实存活的纹理指令槽与存活绑定资源槽，避免死纹理位把 fb_read
	 * 挤到 >= 16 的槽位（超出 A740 isam 立即数上限 t#0..15 而退化为 s2en 3 指令路径）。 */
	uint32_t used_tex_mask = 0u;
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_tex)
					continue;
				nir_tex_instr *tx = nir_instr_as_tex(instr);
				if (tx->op == nir_texop_txf_ms_fb)
					continue;
				if (tx->texture_index < AZ_IR3_MAX_TEX_SLOTS)
					used_tex_mask |= (1u << tx->texture_index);
				if (nir_tex_instr_src_index(tx, nir_tex_src_texture_offset) >= 0) {
					for (unsigned s = tx->texture_index; s < AZ_IR3_MAX_TEX_SLOTS; s++) {
						if (BITSET_TEST(nir->info.textures_used, s))
							used_tex_mask |= (1u << s);
					}
				}
			}
		}
	}
	if (out) {
		for (uint32_t i = 0; i < out->num_resources; i++) {
			const az_resource_binding_t *r = &out->resources[i];
			if (r->kind == AZ_RES_TEXTURE && r->index < AZ_IR3_MAX_TEX_SLOTS)
				used_tex_mask |= (1u << r->index);
		}
	}

	int slot_of[AZ_IR3_MAX_COLOR_OUTPUTS];
	for (unsigned i = 0; i < AZ_IR3_MAX_COLOR_OUTPUTS; i++)
		slot_of[i] = -1;
	unsigned next_free = 0;
	bool ok = true;

	nir_foreach_function_impl(impl, nir) {
		nir_builder b = nir_builder_create(impl);
		nir_foreach_block(block, impl) {
			nir_foreach_instr_safe(instr, block) {
				if (instr->type != nir_instr_type_tex)
					continue;
				nir_tex_instr *fb = nir_instr_as_tex(instr);
				if (fb->op != nir_texop_txf_ms_fb)
					continue;
				int h = nir_tex_instr_src_index(fb, nir_tex_src_texture_handle);
				int c = nir_tex_instr_src_index(fb, nir_tex_src_coord);
				unsigned target = (h >= 0 && nir_src_is_const(fb->src[h].src))
				                  ? (unsigned)nir_src_as_uint(fb->src[h].src)
				                  : 0u;
				if (target >= AZ_IR3_MAX_COLOR_OUTPUTS || c < 0) {
					ok = false;
					continue;
				}
				if (slot_of[target] < 0) {
					while (next_free < AZ_IR3_MAX_TEX_SLOTS &&
					       (used_tex_mask & (1u << next_free)) != 0u)
						next_free++;
					if (next_free >= AZ_IR3_MAX_TEX_SLOTS) {
						ok = false;
						continue;
					}
					slot_of[target] = (int)next_free;
					used_tex_mask |= (1u << next_free);
					next_free++;
				}
				unsigned slot = (unsigned)slot_of[target];
				b.cursor = nir_before_instr(instr);
				nir_def *coord = fb->src[c].src.ssa;
				nir_tex_instr *tx = nir_tex_instr_create(nir, 2);
				tx->op = nir_texop_txf;
				tx->sampler_dim = GLSL_SAMPLER_DIM_2D;
				tx->coord_components = 2;
				tx->dest_type = nir_type_float32;
				tx->texture_index = slot;
				tx->sampler_index = 0;
				tx->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord,
				                                 nir_trim_vector(&b, coord, 2));
				tx->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
				nir_def_init(&tx->instr, &tx->def, 4, 32);
				nir_builder_instr_insert(&b, &tx->instr);
				nir_def_rewrite_uses(&fb->def, &tx->def);
				nir_instr_remove(instr);
				BITSET_SET(nir->info.textures_used, slot);
				fb_targets[slot] = (uint8_t)(target + 1);
			}
		}
		nir_progress(true, impl, nir_metadata_control_flow);
	}
	if (!ok) {
		az_set_err(err_buf, err_size, "framebuffer fetch exceeded texture slot budget");
		return false;
	}
	bool any_fb = false;
	for (unsigned i = 0; i < AZ_IR3_MAX_TEX_SLOTS; i++) {
		if (fb_targets[i] != 0) {
			any_fb = true;
			break;
		}
	}
	if (!any_fb) {
		nir->info.fs.uses_fbfetch_output = false;
		nir->info.fs.fbfetch_coherent = false;
		nir->info.outputs_read &= ~(BITFIELD64_MASK(AZ_IR3_MAX_COLOR_OUTPUTS) << FRAG_RESULT_DATA0);
	}
	return true;
}

static bool
az_needs_quad_helpers(nir_shader *nir)
{
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type == nir_instr_type_tex &&
				    nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr)))
					return true;
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				switch (nir_instr_as_intrinsic(instr)->intrinsic) {
				case nir_intrinsic_ddx:
				case nir_intrinsic_ddx_fine:
				case nir_intrinsic_ddx_coarse:
				case nir_intrinsic_ddy:
				case nir_intrinsic_ddy_fine:
				case nir_intrinsic_ddy_coarse:
					return true;
				default:
					break;
				}
			}
		}
	}
	return false;
}

static bool
az_uses_subgroup(nir_shader *nir)
{
	static const char *const kWords[] = {
		"subgroup", "ballot", "vote", "shuffle", "reduce",
		"scan", "read_invocation", "read_first_invocation", "elect", "rotate"
	};
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				const char *nm = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
				if (strncmp(nm, "quad_", 5) == 0)
					continue;
				for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++) {
					if (strstr(nm, kWords[i]))
						return true;
				}
			}
		}
	}
	return false;
}

static bool
az_writes_memory(nir_shader *nir)
{
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_intrinsic)
					continue;
				nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
				switch (in->intrinsic) {
				case nir_intrinsic_store_ssbo:
				case nir_intrinsic_ssbo_atomic:
				case nir_intrinsic_ssbo_atomic_swap:
				case nir_intrinsic_store_global:
				case nir_intrinsic_global_atomic:
				case nir_intrinsic_global_atomic_swap:
					return true;
				case nir_intrinsic_store_deref:
				case nir_intrinsic_deref_atomic:
				case nir_intrinsic_deref_atomic_swap: {
					nir_deref_instr *d = nir_src_as_deref(in->src[0]);
					if (nir_deref_mode_may_be(d, nir_var_mem_ssbo | nir_var_mem_global))
						return true;
					break;
				}
				default:
					break;
				}
			}
		}
	}
	return false;
}

/* ---- SPIR-V 独立零 Vulkan Bindful 降低辅助 ------------------------------- */

#ifndef AZ_STRIP_SPIRV

typedef struct az_spv_bind_stats {
	uint32_t max_ubo_plus1;
	uint32_t max_ssbo_plus1;
	uint32_t max_img_plus1;
} az_spv_bind_stats_t;

static bool
az_spv_lower_vulkan_res(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
	az_spv_bind_stats_t *st = (az_spv_bind_stats_t *)data;
	if (intr->intrinsic == nir_intrinsic_vulkan_resource_index) {
		uint32_t binding = nir_intrinsic_binding(intr);
		b->cursor = nir_before_instr(&intr->instr);
		nir_def *idx = nir_iadd_imm(b, intr->src[0].ssa, (int64_t)binding);
		nir_def_rewrite_uses(&intr->def, idx);
		nir_instr_remove(&intr->instr);
		return true;
	}
	if (intr->intrinsic == nir_intrinsic_load_vulkan_descriptor) {
		b->cursor = nir_before_instr(&intr->instr);
		nir_def *src = intr->src[0].ssa;
		nir_def *vec = nir_vec2(b, src, nir_imm_int(b, 0));
		if (intr->def.num_components == 1)
			nir_def_rewrite_uses(&intr->def, src);
		else
			nir_def_rewrite_uses(&intr->def, vec);
		nir_instr_remove(&intr->instr);
		return true;
	}
	if (intr->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(intr->src[0])) {
		uint32_t blk = (uint32_t)nir_src_as_uint(intr->src[0]);
		if (blk + 1 > st->max_ubo_plus1)
			st->max_ubo_plus1 = blk + 1;
	}
	if ((intr->intrinsic == nir_intrinsic_load_ssbo ||
	     intr->intrinsic == nir_intrinsic_ssbo_atomic ||
	     intr->intrinsic == nir_intrinsic_ssbo_atomic_swap ||
	     intr->intrinsic == nir_intrinsic_get_ssbo_size) &&
	    nir_src_is_const(intr->src[0])) {
		uint32_t blk = (uint32_t)nir_src_as_uint(intr->src[0]);
		if (blk + 1 > st->max_ssbo_plus1)
			st->max_ssbo_plus1 = blk + 1;
	}
	if (intr->intrinsic == nir_intrinsic_store_ssbo && nir_src_is_const(intr->src[1])) {
		uint32_t blk = (uint32_t)nir_src_as_uint(intr->src[1]);
		if (blk + 1 > st->max_ssbo_plus1)
			st->max_ssbo_plus1 = blk + 1;
	}
	return false;
}

static bool
az_spv_lower_tex_derefs(nir_shader *nir)
{
	bool progress = false;
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_tex)
					continue;
				nir_tex_instr *tex = nir_instr_as_tex(instr);
				int td = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
				if (td >= 0) {
					nir_deref_instr *d = nir_src_as_deref(tex->src[td].src);
					nir_variable *v = nir_deref_instr_get_variable(d);
					if (v) {
						tex->texture_index = v->data.binding;
						tex->sampler_index = v->data.binding;
						BITSET_SET(nir->info.textures_used, tex->texture_index);
					}
					nir_tex_instr_remove_src(tex, td);
					progress = true;
				}
				int sd = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
				if (sd >= 0) {
					nir_deref_instr *d = nir_src_as_deref(tex->src[sd].src);
					nir_variable *v = nir_deref_instr_get_variable(d);
					if (v)
						tex->sampler_index = v->data.binding;
					nir_tex_instr_remove_src(tex, sd);
					progress = true;
				}
			}
		}
		nir_progress(progress, impl, nir_metadata_control_flow);
	}
	return progress;
}

static void
az_collect_spv_resources(nir_shader *nir, az_compiled_shader_t *out)
{
	uint32_t count = 0;
	nir_foreach_variable_with_modes(v, nir,
	                                nir_var_mem_ubo | nir_var_mem_ssbo | nir_var_uniform) {
		if (count >= AZ_IR3_MAX_RESOURCES)
			break;
		az_resource_binding_t *r = &out->resources[count];
		memset(r, 0, sizeof(*r));
		r->argbuf_set = ~0u;
		r->index = v->data.binding;
		az_copy_str(r->name, sizeof(r->name), v->name);
		if (v->data.mode == nir_var_mem_ubo) {
			r->kind = AZ_RES_CONSTANT_BUFFER;
			r->read = true;
			count++;
		} else if (v->data.mode == nir_var_mem_ssbo) {
			r->kind = AZ_RES_DEVICE_BUFFER;
			r->read = true;
			r->write = !(v->data.access & ACCESS_NON_WRITEABLE);
			r->ir_write = r->write;
			count++;
		} else if (v->data.mode == nir_var_uniform) {
			const struct glsl_type *t = glsl_without_array(v->type);
			if (glsl_type_is_sampler(t)) {
				r->kind = AZ_RES_TEXTURE;
				r->read = true;
				r->tex_dim = az_tex_dim_from_glsl(glsl_get_sampler_dim(t));
				r->tex_is_array = glsl_sampler_type_is_array(t);
				count++;
			} else if (glsl_type_is_image(t)) {
				r->kind = AZ_RES_IMAGE;
				r->read = !(v->data.access & ACCESS_NON_READABLE);
				r->write = !(v->data.access & ACCESS_NON_WRITEABLE);
				r->tex_dim = az_tex_dim_from_glsl(glsl_get_sampler_dim(t));
				r->tex_is_array = glsl_sampler_type_is_array(t);
				count++;
			}
		}
	}
	out->num_resources = count;
}

#endif /* !AZ_STRIP_SPIRV */

/* ---- 反射表与 A740 硬件字段提取 ------------------------------------------ */

static bool
az_walk_textures(nir_shader *nir, az_compiled_shader_t *out,
                 uint32_t *out_highest_sampler, bool *out_has_dyn_sampler,
                 char *err_buf, size_t err_size)
{
	*out_highest_sampler = 0;
	if (out_has_dyn_sampler)
		*out_has_dyn_sampler = false;
	bool any_sampler = false;

	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type == nir_instr_type_tex) {
					nir_tex_instr *tex = nir_instr_as_tex(instr);
					if (tex->op == nir_texop_txf_ms_fb)
						continue;
					if (tex->texture_index >= AZ_IR3_MAX_TEX_SLOTS) {
						az_set_err(err_buf, err_size, "texture slot %u exceeds %u",
						           tex->texture_index, AZ_IR3_MAX_TEX_SLOTS);
						return false;
					}
					az_tex_slot_info_t *ts = &out->tex_slots[tex->texture_index];
					ts->kind = AZ_TEX_SLOT_SAMPLED;
					ts->dim = az_tex_dim_from_glsl(tex->sampler_dim);
					ts->is_array = tex->is_array;
					if (!nir_tex_instr_is_query(tex))
						ts->elem_class = az_elem_from_nir_alu(tex->dest_type);
					ts->read = true;
					if (nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0) {
						for (uint32_t s = tex->texture_index; s < AZ_IR3_MAX_TEX_SLOTS; s++) {
							if (BITSET_TEST(nir->info.textures_used, s)) {
								az_tex_slot_info_t *ats = &out->tex_slots[s];
								ats->kind = AZ_TEX_SLOT_SAMPLED;
								ats->dim = ts->dim;
								ats->is_array = ts->is_array;
								ats->elem_class = ts->elem_class;
								ats->read = true;
							}
						}
					}

					if (nir_tex_instr_need_sampler(tex)) {
						if (nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0 &&
						    out_has_dyn_sampler)
							*out_has_dyn_sampler = true;
						if (tex->sampler_index < AZ_IR3_MAX_SAMP_SLOTS) {
							out->sampler_mask |= (1u << tex->sampler_index);
							if (!any_sampler || tex->sampler_index > *out_highest_sampler)
								*out_highest_sampler = tex->sampler_index;
							any_sampler = true;
						}
					}
				} else if (instr->type == nir_instr_type_intrinsic) {
					nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
					bool is_load = (in->intrinsic == nir_intrinsic_image_load);
					bool is_store = (in->intrinsic == nir_intrinsic_image_store);
					bool is_size = (in->intrinsic == nir_intrinsic_image_size ||
					                in->intrinsic == nir_intrinsic_image_levels ||
					                in->intrinsic == nir_intrinsic_image_samples);
					if (!is_load && !is_store && !is_size)
						continue;
					if (!nir_src_is_const(in->src[0]))
						continue;
					uint32_t idx = (uint32_t)nir_src_as_uint(in->src[0]);
					if (idx >= AZ_IR3_MAX_TEX_SLOTS)
						continue;
					az_tex_slot_info_t *ts = &out->tex_slots[idx];
					ts->kind = AZ_TEX_SLOT_IMAGE;
					ts->dim = az_tex_dim_from_glsl(nir_intrinsic_image_dim(in));
					ts->is_array = nir_intrinsic_image_array(in);
					if (is_store) {
						ts->elem_class = az_elem_from_nir_alu(nir_intrinsic_src_type(in));
						ts->bits = (uint8_t)nir_src_bit_size(in->src[3]);
						ts->write = true;
					} else if (is_load) {
						ts->elem_class = az_elem_from_nir_alu(nir_intrinsic_dest_type(in));
						ts->bits = (uint8_t)in->def.bit_size;
						ts->read = true;
					}
				}
			}
		}
	}

	out->num_tex_slots = 0;
	for (uint32_t i = 0; i < AZ_IR3_MAX_TEX_SLOTS; i++) {
		if (out->tex_slots[i].kind == AZ_TEX_SLOT_SAMPLED)
			out->num_tex_slots = i + 1;
	}
	return true;
}

typedef struct az_output_classes {
	az_elem_class_t cls[96];
	bool            known[96];
} az_output_classes_t;

static void
az_walk_output_classes(nir_shader *nir, az_output_classes_t *oc)
{
	memset(oc, 0, sizeof(*oc));
	nir_foreach_shader_out_variable(var, nir) {
		unsigned loc = var->data.location;
		if (loc >= 96)
			continue;
		const struct glsl_type *t = glsl_without_array(var->type);
		oc->cls[loc] = glsl_type_is_float_16_32_64(t) ? AZ_ELEM_FLOAT :
		               glsl_type_is_integer_32(t) && glsl_type_is_int_16_32(t) ? AZ_ELEM_INT :
		               AZ_ELEM_UINT;
		oc->known[loc] = true;
	}
}

static void
az_fix_prefetch_samplers(nir_shader *nir, struct ir3_shader_variant *v)
{
	uint8_t samp_of[AZ_IR3_MAX_TEX_SLOTS];
	memset(samp_of, 0xfe, sizeof(samp_of));
	nir_foreach_function_impl(impl, nir) {
		nir_foreach_block(block, impl) {
			nir_foreach_instr(instr, block) {
				if (instr->type != nir_instr_type_tex)
					continue;
				nir_tex_instr *tex = nir_instr_as_tex(instr);
				if (!nir_tex_instr_need_sampler(tex) ||
				    tex->texture_index >= AZ_IR3_MAX_TEX_SLOTS)
					continue;
				uint8_t *s = &samp_of[tex->texture_index];
				*s = (*s == 0xfe) ? (uint8_t)tex->sampler_index :
				     (*s == tex->sampler_index) ? *s : 0xff;
			}
		}
	}
	for (unsigned i = 0; i < v->num_sampler_prefetch; i++) {
		struct ir3_sampler_prefetch *p = &v->sampler_prefetch[i];
		if (!p->bindless && p->tex_id < AZ_IR3_MAX_TEX_SLOTS &&
		    samp_of[p->tex_id] != 0xfe && samp_of[p->tex_id] != 0xff) {
			p->samp_id = samp_of[p->tex_id];
		}
	}
}

static int
az_written_output_idx(const struct ir3_shader_variant *v, unsigned slot)
{
	for (unsigned i = 0; i < v->outputs_count; i++) {
		if (v->outputs[i].slot == slot && v->outputs[i].regid != AZ_IR3_REGID_NONE)
			return (int)i;
	}
	return -1;
}

static uint32_t
az_written_output_regid(const struct ir3_shader_variant *v, unsigned slot)
{
	int k = az_written_output_idx(v, slot);
	return k < 0 ? AZ_IR3_REGID_NONE : ir3_get_output_regid(&v->outputs[k]);
}

static void
az_populate_air_reflection(const struct air_shader_info *info, az_compiled_shader_t *out)
{
	if (!info)
		return;

	out->threadgroup_static_bytes = info->threadgroup_bytes;
	out->has_threadgroup_arg = info->has_threadgroup_arg;
	out->threadgroup_arg_base = info->threadgroup_arg_base;
	out->fbfetch_targets_mask = info->fbfetch_targets;

	uint32_t nr = info->num_resources;
	if (nr > AZ_IR3_MAX_RESOURCES)
		nr = AZ_IR3_MAX_RESOURCES;
	out->num_resources = nr;
	for (uint32_t i = 0; i < nr; i++) {
		const struct air_resource *src = &info->resources[i];
		az_resource_binding_t *dst = &out->resources[i];
		memset(dst, 0, sizeof(*dst));
		dst->kind = az_res_kind_from_air(src->kind);
		dst->index = src->index;
		dst->size_bytes = src->size;
		dst->read = src->read;
		dst->write = src->write;
		dst->ir_write = src->ir_write;
		dst->null_texture = src->null_texture;
		dst->inline_sampler = src->inline_sampler;
		dst->argbuf_set = src->argbuf_set;
		dst->argbuf_id = src->argbuf_id;
		dst->argbuf_offset = src->argbuf_offset;
		az_copy_str(dst->name, sizeof(dst->name), src->name);
		az_copy_str(dst->type_name, sizeof(dst->type_name), src->type_name);

		if (src->inline_sampler) {
			for (int a = 0; a < 3; a++)
				dst->sampler.address[a] = (az_sampler_address_t)src->sampler.address[a];
			dst->sampler.mag_filter = (az_sampler_filter_t)src->sampler.mag_filter;
			dst->sampler.min_filter = (az_sampler_filter_t)src->sampler.min_filter;
			dst->sampler.mip_filter = (az_sampler_mip_filter_t)src->sampler.mip_filter;
			dst->sampler.pixel_coord = src->sampler.pixel_coord;
			dst->sampler.compare_func = src->sampler.compare_func;
			dst->sampler.max_anisotropy = src->sampler.max_anisotropy;
			dst->sampler.lod_min_f16 = src->sampler.lod_min;
			dst->sampler.lod_max_f16 = src->sampler.lod_max;
			dst->sampler.border_color = src->sampler.border_color;
			dst->sampler.raw_word = src->sampler_state;
		}
		if ((dst->kind == AZ_RES_TEXTURE || dst->kind == AZ_RES_IMAGE) &&
		    dst->index < AZ_IR3_MAX_TEX_SLOTS) {
			const az_tex_slot_info_t *ts = &out->tex_slots[dst->index];
			dst->tex_dim = ts->dim;
			dst->tex_is_array = ts->is_array;
			dst->elem_class = ts->elem_class;
			dst->elem_bits = ts->bits;
			if (src->null_texture && ts->kind == AZ_TEX_SLOT_SAMPLED)
				out->tex_slots[dst->index].is_null = true;
		}
	}

	uint32_t nv = info->num_varyings;
	if (nv > AZ_IR3_MAX_VARYINGS)
		nv = AZ_IR3_MAX_VARYINGS;
	out->num_varyings = nv;
	for (uint32_t i = 0; i < nv; i++) {
		const struct air_varying *sv = &info->varyings[i];
		az_varying_info_t *dv = &out->varyings[i];
		az_copy_str(dv->name, sizeof(dv->name), sv->name);
		dv->slot = sv->slot;
		dv->components = (uint8_t)sv->components;
		dv->flat = sv->flat;
		dv->centroid = sv->centroid;
		dv->sample = sv->sample;
		dv->no_perspective = sv->no_perspective;
	}

	uint32_t na = info->num_vertex_attributes;
	if (na > AZ_IR3_MAX_VERTEX_ATTRIBS)
		na = AZ_IR3_MAX_VERTEX_ATTRIBS;
	out->num_vertex_attribs = na;
	out->vertex_attribs_read_mask = info->vertex_attributes_read;
	for (uint32_t i = 0; i < na; i++) {
		const struct air_vertex_attribute *sa = &info->vertex_attributes[i];
		az_vertex_attrib_t *da = &out->vertex_attribs[i];
		da->index = sa->index;
		da->location = sa->location;
		da->driver_location = sa->driver_location;
		da->components = (uint8_t)sa->components;
		da->bit_size = (uint8_t)sa->bit_size;
		da->base_type = (sa->base_type == AIR_ATTRIB_UINT) ? AZ_ELEM_UINT :
		                (sa->base_type == AIR_ATTRIB_INT)  ? AZ_ELEM_INT  :
		                                                     AZ_ELEM_FLOAT;
		da->used = sa->used;
		az_copy_str(da->name, sizeof(da->name), sa->name);
		az_copy_str(da->type_name, sizeof(da->type_name), sa->type_name);
	}
}

/* 核心公共后端：将已准备好的 NIR 编译为 A740 IR3 并填入 az_compiled_shader_t */
static int
az_compile_nir_once(az_ir3_compiler_t *c, struct ir3_compiler *ir3, nir_shader *nir,
                    const struct air_shader_info *air_info,
                    const az_compile_options_t *opts,
                    az_compiled_shader_t **out_shader,
                    char *err_buf, size_t err_size)
{
	az_compiled_shader_t *out = calloc(1, sizeof(*out));
	if (!out) {
		az_set_err(err_buf, err_size, "out of memory for az_compiled_shader");
		return -ENOMEM;
	}
	out->abi_version = AZ_IR3_ABI_VERSION;
	out->stage = az_stage_from_mesa(nir->info.stage);
	out->chip_id = c->dev_id.chip_id;
	out->gpu_gen = ir3->gen;
	out->constant_data_ubo = -1;
	out->driver_params_offset_vec4 = -1;
	out->spec_buf_slot = -1;
	out->local_id_regid = AZ_IR3_REGID_NONE;
	out->workgroup_id_regid = AZ_IR3_REGID_NONE;
	out->position_regid = AZ_IR3_REGID_NONE;
	out->point_size_regid = AZ_IR3_REGID_NONE;
	out->vertex_id_regid = AZ_IR3_REGID_NONE;
	out->instance_id_regid = AZ_IR3_REGID_NONE;
	out->frag_coord_regid = AZ_IR3_REGID_NONE;
	out->face_regid = AZ_IR3_REGID_NONE;
	out->sample_id_regid = AZ_IR3_REGID_NONE;
	out->sample_mask_in_regid = AZ_IR3_REGID_NONE;
	out->depth_regid = AZ_IR3_REGID_NONE;
	out->sample_mask_regid = AZ_IR3_REGID_NONE;
	out->stencil_ref_regid = AZ_IR3_REGID_NONE;
	for (uint32_t i = 0; i < AZ_IR3_MAX_IJ; i++)
		out->ij_regid[i] = AZ_IR3_REGID_NONE;
	for (uint32_t i = 0; i < AZ_IR3_MAX_COLOR_OUTPUTS; i++)
		out->color_regid[i] = AZ_IR3_REGID_NONE;
	az_copy_str(out->name, sizeof(out->name),
	            (air_info && air_info->entry_point) ? air_info->entry_point :
	            (nir->info.name ? nir->info.name : "shader"));

	uint32_t highest_sampler = 0;
	bool has_dyn_sampler = false;
	if (!az_walk_textures(nir, out, &highest_sampler, &has_dyn_sampler, err_buf, err_size)) {
		az_compiled_shader_free(out);
		return -EINVAL;
	}

	az_output_classes_t oc;
	az_walk_output_classes(nir, &oc);
	out->writes_memory = az_writes_memory(nir);

	if (air_info)
		az_populate_air_reflection(air_info, out);
#ifndef AZ_STRIP_SPIRV
	else
		az_collect_spv_resources(nir, out);
#endif

	/* 仅对未特化的基础 FS 自动推导 256-bit 决定常量缓冲有效字节掩码（剔除 Padding 与动态地址偏移） */
	if (nir->info.stage == MESA_SHADER_FRAGMENT &&
	    !(opts && opts->known_buf_bytes && opts->known_buf_size > 0))
		az_analyze_spec_byte_mask(nir, out);

	/* 3D 管线 FS 的 SSBO 在共享 IBO 表的偏移 */
	if (opts && opts->fs_ibo_base != 0 &&
	    nir->info.stage == MESA_SHADER_FRAGMENT && nir->info.num_ssbos != 0) {
		uint32_t ibo_base = opts->fs_ibo_base;
		nir_shader_intrinsics_pass(nir, az_shift_ssbo, nir_metadata_control_flow, &ibo_base);
		nir->info.num_ssbos += ibo_base;
		out->fs_ibo_base = ibo_base;
	}

	/* 通用 + Metal/IR3 Lowering */
	nir_lower_system_values(nir);
	{
		struct nir_lower_compute_system_values_options cs_sv_opts;
		memset(&cs_sv_opts, 0, sizeof(cs_sv_opts));
		nir_lower_compute_system_values(nir, &cs_sv_opts);
	}
	if (nir->info.stage == MESA_SHADER_FRAGMENT)
		nir_shader_intrinsics_pass(nir, az_lower_point_coord, nir_metadata_control_flow, NULL);
	nir_shader_intrinsics_pass(nir, az_lower_half_deriv, nir_metadata_control_flow, NULL);
	nir_shader_instructions_pass(nir, az_lower_uclz, nir_metadata_control_flow, NULL);
	nir_shader_instructions_pass(nir, az_lower_ffma_to_fmad, nir_metadata_control_flow, NULL);
	ir3_nir_lower_io_vars_to_temporaries(nir);
	ir3_nir_lower_io(nir);

	/* 预优化：在 ir3_finalize_nir 之前先转发块内常量偏移 scratch，释放后续常量折叠与死分支剪枝 */
	if (nir->scratch_size > 0)
		(void)az_opt_const_scratch(nir);

	struct ir3_shader_nir_options nir_opts;
	memset(&nir_opts, 0, sizeof(nir_opts));
	ir3_finalize_nir(ir3, &nir_opts, nir);

	/* 再次清除折叠后暴露出的常量偏移 scratch 读写与死私有栈 store_scratch，
	 * 彻底归零 RenderBox / CoreAnimation 特化着色器无用的 512B pvtmem (12MiB BO + 降 waves) */
	if (nir->scratch_size > 0 && az_opt_const_scratch(nir)) {
		struct ir3_optimize_options scratch_opt;
		memset(&scratch_opt, 0, sizeof(scratch_opt));
		ir3_optimize_loop(ir3, &scratch_opt, nir);
	}

	/* 在 ir3_finalize_nir 死码消除之后刷新真实存活的纹理/采样器槽，并剔除已被 DCE 的合成
	 * (null texture) 与未被引用的 inline sampler 幽灵条目，同时收敛 nir->info.textures_used 供下游精确分配。 */
	memset(out->tex_slots, 0, sizeof(out->tex_slots));
	out->num_tex_slots = 0;
	out->sampler_mask = 0;
	highest_sampler = 0;
	has_dyn_sampler = false;
	if (!az_walk_textures(nir, out, &highest_sampler, &has_dyn_sampler, err_buf, err_size)) {
		az_compiled_shader_free(out);
		return -EINVAL;
	}
	{
		uint32_t w = 0;
		for (uint32_t i = 0; i < out->num_resources; i++) {
			az_resource_binding_t *r = &out->resources[i];
			if (r->kind == AZ_RES_TEXTURE && r->null_texture &&
			    r->index < AZ_IR3_MAX_TEX_SLOTS &&
			    out->tex_slots[r->index].kind == AZ_TEX_SLOT_NONE)
				continue;
			if (!has_dyn_sampler &&
			    r->kind == AZ_RES_SAMPLER && r->inline_sampler &&
			    r->index < AZ_IR3_MAX_SAMP_SLOTS &&
			    (out->sampler_mask & (1u << r->index)) == 0u)
				continue;
			if (w != i)
				out->resources[w] = *r;
			if ((out->resources[w].kind == AZ_RES_TEXTURE ||
			     out->resources[w].kind == AZ_RES_IMAGE) &&
			    out->resources[w].index < AZ_IR3_MAX_TEX_SLOTS) {
				const az_tex_slot_info_t *ts = &out->tex_slots[out->resources[w].index];
				if (ts->kind != AZ_TEX_SLOT_NONE) {
					out->resources[w].tex_dim = ts->dim;
					out->resources[w].tex_is_array = ts->is_array;
					out->resources[w].elem_class = ts->elem_class;
					out->resources[w].elem_bits = ts->bits;
					if (out->resources[w].null_texture && ts->kind == AZ_TEX_SLOT_SAMPLED)
						out->tex_slots[out->resources[w].index].is_null = true;
				}
			}
			w++;
		}
		out->num_resources = w;

		BITSET_ZERO(nir->info.textures_used);
		uint32_t live_num_tex = 0u;
		for (uint32_t s = 0; s < AZ_IR3_MAX_TEX_SLOTS; s++) {
			if (out->tex_slots[s].kind == AZ_TEX_SLOT_SAMPLED) {
				BITSET_SET(nir->info.textures_used, s);
				live_num_tex = s + 1u;
			}
		}
		for (uint32_t i = 0; i < out->num_resources; i++) {
			const az_resource_binding_t *r = &out->resources[i];
			if (r->kind == AZ_RES_TEXTURE && r->index < AZ_IR3_MAX_TEX_SLOTS) {
				BITSET_SET(nir->info.textures_used, r->index);
				if (r->index + 1u > live_num_tex)
					live_num_tex = r->index + 1u;
			}
		}
		nir->info.num_textures = live_num_tex;
	}

	uint8_t fb_targets[AZ_IR3_MAX_TEX_SLOTS] = {0};
	if (!az_lower_fb_read(nir, out, fb_targets, err_buf, err_size)) {
		az_compiled_shader_free(out);
		return -EINVAL;
	}

	struct ir3_shader *shader = rzalloc(NULL, struct ir3_shader);
	if (!shader) {
		az_compiled_shader_free(out);
		az_set_err(err_buf, err_size, "out of memory for ir3_shader");
		return -ENOMEM;
	}
	shader->compiler = ir3;
	shader->id = ++ir3->shader_count;
	shader->type = nir->info.stage;
	shader->nir = nir;
	shader->cs.req_local_mem = nir->info.shared_size;
	ir3_nir_post_finalize(shader);
	shader->nir_finalized = true;

	/* post_finalize 可能通过 nir_lower_vars_to_scratch_global 降出新的常量偏移栈，再次转发与紧缩 */
	if (nir->scratch_size > 0 && az_opt_const_scratch(nir)) {
		struct ir3_optimize_options scratch_opt2;
		memset(&scratch_opt2, 0, sizeof(scratch_opt2));
		ir3_optimize_loop(ir3, &scratch_opt2, nir);
	}

	/* r482：Compute 多分量 scratch 拆单 dword -> ir3 启用 per-wave 私有内存布局 */
	if ((nir->info.stage == MESA_SHADER_COMPUTE || nir->info.stage == MESA_SHADER_KERNEL)) {
		out->abi_version |= AZ_ABI_FLAG_SCRATCH_SPLIT;
		if (nir->scratch_size > 0 && getenv("AZ_SCRATCH_SPLIT_OFF") == NULL)
			(void)nir_shader_intrinsics_pass(nir, az_split_scratch_instr, nir_metadata_control_flow, NULL);
	}

	if (nir_shader_intrinsics_pass(nir, az_widen_half_varying, nir_metadata_control_flow, NULL)) {
		struct ir3_optimize_options opt_opts;
		memset(&opt_opts, 0, sizeof(opt_opts));
		ir3_optimize_loop(ir3, &opt_opts, nir);
	}

	const bool want_quad_helpers = (nir->info.stage == MESA_SHADER_FRAGMENT) && az_needs_quad_helpers(nir);
	const bool uses_subgrp = az_uses_subgroup(nir);
	if (want_quad_helpers) {
		nir->info.fs.needs_coarse_quad_helper_invocations = true;
		nir->info.fs.needs_full_quad_helper_invocations = true;
	}

	const uint32_t pvt_align = ir3->pvtmem_per_fiber_align ? ir3->pvtmem_per_fiber_align : 512u;
	const uint32_t base_scratch_pvt = nir->scratch_size
	    ? ((nir->scratch_size + pvt_align - 1u) / pvt_align) * pvt_align
	    : 0u;

	struct ir3_shader_variant *v = rzalloc(shader, struct ir3_shader_variant);
	v->id = 1;
	v->shader = shader;
	v->shader_id = shader->id;
	v->type = shader->type;
	v->compiler = ir3;
	v->const_state = rzalloc(v, struct ir3_const_state);
	v->const_state->allocs = shader->options.const_allocs;
	v->const_state->push_consts_type = shader->options.push_consts_type;
	v->const_state->consts_ubo.idx = -1;
	v->const_state->driver_params_ubo.idx = -1;
	v->const_state->primitive_map_ubo.idx = -1;
	v->const_state->primitive_param_ubo.idx = -1;
	v->const_state->num_app_ubos = nir->info.num_ubos > 1u ? nir->info.num_ubos : 1u;
	v->mergedregs = ir3->mergedregs;
	v->num_ssbos = nir->info.num_ssbos;
	v->num_uavs = nir->info.num_ssbos + nir->info.num_images;
	v->name = ralloc_strdup(v, out->name);

	if (v->type == MESA_SHADER_FRAGMENT) {
		v->fs.early_fragment_tests = nir->info.fs.early_fragment_tests;
		v->fs.color_is_dual_source = nir->info.fs.color_is_dual_source;
		v->fs.uses_fbfetch_output = nir->info.fs.uses_fbfetch_output;
		v->fs.fbfetch_coherent = nir->info.fs.fbfetch_coherent;
		if (!uses_subgrp) {
			v->shader_options.api_wavesize = IR3_SINGLE_OR_DOUBLE;
			v->shader_options.real_wavesize = IR3_SINGLE_OR_DOUBLE;
		}
	} else if (v->type == MESA_SHADER_COMPUTE || v->type == MESA_SHADER_KERNEL) {
		v->cs.req_local_mem = shader->cs.req_local_mem;
		v->cs.force_linear_dispatch = shader->cs.force_linear_dispatch;
		v->cs.round_robin_mode = nir->info.occupancy_bounded_workgroup_fairness;
		v->local_size[0] = nir->info.workgroup_size[0];
		v->local_size[1] = nir->info.workgroup_size[1];
		v->local_size[2] = nir->info.workgroup_size[2];
		v->local_size_variable = nir->info.workgroup_size_variable ||
		                         (v->local_size[0] == 0 &&
		                          v->local_size[1] == 0 &&
		                          v->local_size[2] == 0);
		if (!uses_subgrp) {
			v->shader_options.api_wavesize = IR3_SINGLE_OR_DOUBLE;
			v->shader_options.real_wavesize = IR3_SINGLE_OR_DOUBLE;
		}
	}

	shader->variants = v;
	shader->variant_count = 1;

	int ret = ir3_compile_shader_nir(ir3, shader, v);
	if (ret != 0) {
		az_set_err(err_buf, err_size, "ir3_compile_shader_nir failed (%d) for %s", ret, out->name);
		if (v->ir)
			ir3_destroy(v->ir);
		ralloc_free(shader);
		az_compiled_shader_free(out);
		return -EINVAL;
	}

	/* 零重解析 NIR 层 preamble 重试：仅当 IR3 RA 真实溢出 (v->pvtmem_size > base_scratch_pvt)
	 * 时，在同一已优化的 shader->nir 上关闭 has_preamble 仅重跑 IR3 后端并择优，
	 * 彻底消灭因固有 scratch 误触发的 2x air_to_nir 全链路重编！ */
	if (opts && opts->allow_preamble_retry && ir3->has_preamble &&
	    v->pvtmem_size > base_scratch_pvt) {
		struct ir3_shader_variant *v2 = rzalloc(shader, struct ir3_shader_variant);
		if (v2) {
			v2->id = 2;
			v2->shader = shader;
			v2->shader_id = shader->id;
			v2->type = shader->type;
			v2->compiler = ir3;
			v2->const_state = rzalloc(v2, struct ir3_const_state);
			v2->const_state->allocs = shader->options.const_allocs;
			v2->const_state->push_consts_type = shader->options.push_consts_type;
			v2->const_state->consts_ubo.idx = -1;
			v2->const_state->driver_params_ubo.idx = -1;
			v2->const_state->primitive_map_ubo.idx = -1;
			v2->const_state->primitive_param_ubo.idx = -1;
			v2->const_state->num_app_ubos = nir->info.num_ubos > 1u ? nir->info.num_ubos : 1u;
			v2->mergedregs = ir3->mergedregs;
			v2->num_ssbos = nir->info.num_ssbos;
			v2->num_uavs = nir->info.num_ssbos + nir->info.num_images;
			v2->name = ralloc_strdup(v2, out->name);
			if (v2->type == MESA_SHADER_FRAGMENT) {
				v2->fs = v->fs;
				v2->shader_options = v->shader_options;
			} else if (v2->type == MESA_SHADER_COMPUTE || v2->type == MESA_SHADER_KERNEL) {
				v2->cs = v->cs;
				for (int i = 0; i < 3; i++)
					v2->local_size[i] = v->local_size[i];
				v2->local_size_variable = v->local_size_variable;
				v2->shader_options = v->shader_options;
			}
			ir3->has_preamble = false;
			int ret2 = ir3_compile_shader_nir(ir3, shader, v2);
			ir3->has_preamble = true;
			if (ret2 == 0) {
				bool prefer_v2 = (v2->pvtmem_size < v->pvtmem_size) ||
				                 (v2->pvtmem_size == v->pvtmem_size &&
				                  v2->info.max_reg < v->info.max_reg);
				if (prefer_v2) {
					if (v->ir) {
						ir3_destroy(v->ir);
						v->ir = NULL;
					}
					v = v2;
					shader->variants = v2;
				} else if (v2->ir) {
					ir3_destroy(v2->ir);
					v2->ir = NULL;
				}
			} else if (v2->ir) {
				ir3_destroy(v2->ir);
				v2->ir = NULL;
			}
		}
	}

	az_fix_prefetch_samplers(nir, v);

	uint32_t *bin = (uint32_t *)ir3_shader_assemble(v);
	v->bin = bin;
	if (!bin || v->info.size == 0) {
		az_set_err(err_buf, err_size, "ir3_shader_assemble failed for %s", out->name);
		if (v->ir)
			ir3_destroy(v->ir);
		ralloc_free(shader);
		az_compiled_shader_free(out);
		return -EINVAL;
	}

	/* 拷贝 IR3 机器码 */
	out->bin_bytes = v->info.size;
	out->bin_dwords = v->info.size / 4u;
	out->bin = malloc(out->bin_bytes);
	if (!out->bin) {
		if (v->ir)
			ir3_destroy(v->ir);
		ralloc_free(shader);
		az_compiled_shader_free(out);
		az_set_err(err_buf, err_size, "out of memory copying IR3 binary");
		return -ENOMEM;
	}
	memcpy(out->bin, bin, out->bin_bytes);

	/* 常量与 A740 preamble 立即数语义 */
	const struct ir3_const_state *cs = ir3_const_state(v);
	out->constant_data_offset = v->info.constant_data_offset;
	out->constant_data_size = v->constant_data_size;
	out->constant_data_ubo = (cs->consts_ubo.idx >= 0) ? (int32_t)cs->consts_ubo.idx : -1;
	out->load_consts_via_preamble = ir3->info->props.load_shader_consts_via_preamble;
	out->immediates_offset_vec4 = cs->allocs.max_const_offset_vec4;
	if (!out->load_consts_via_preamble && v->imm_state.count > 0 && v->imm_state.values) {
		uint32_t aligned_cnt = (v->imm_state.count + 3u) & ~3u;
		if (aligned_cnt > v->imm_state.size)
			aligned_cnt = v->imm_state.size;
		out->num_immediates = aligned_cnt;
		out->immediates = malloc((size_t)aligned_cnt * 4u);
		if (out->immediates)
			memcpy(out->immediates, v->imm_state.values, (size_t)aligned_cnt * 4u);
	}

	/* A740 SP/HLSQ 执行参数 */
	out->instrlen = v->instrlen;
	out->constlen = v->constlen;
	out->max_reg = v->info.max_reg;
	out->max_half_reg = v->info.max_half_reg;
	out->max_waves = v->info.max_waves;
	out->subgroup_size = v->info.subgroup_size;
	out->mergedregs = v->mergedregs;
	out->double_threadsize = v->info.double_threadsize;
	out->early_preamble = v->early_preamble || v->info.early_preamble;
	out->branchstack = v->branchstack;
	out->branchstack_hw = ir3_shader_branchstack_hw(v);
	out->pvtmem_size = v->pvtmem_size;
	out->pvtmem_per_wave = v->pvtmem_per_wave;
	out->shared_size = v->shared_size;
	out->instrs_count = v->info.instrs_count;
	out->preamble_instrs_count = v->info.preamble_instrs_count;
	out->nops_count = v->info.nops_count;
	out->stp_count = v->info.stp_count;
	out->ldp_count = v->info.ldp_count;

	/* Compute */
	for (int i = 0; i < 3; i++)
		out->local_size[i] = v->local_size[i];
	out->local_size_variable = v->local_size_variable;
	out->local_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
	out->workgroup_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);

	/* 常量与描述符表 */
	out->driver_params_offset_vec4 =
		ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)
		? (int32_t)cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4
		: -1;
	out->num_driver_params = cs->num_driver_params;
	out->num_ubos = cs->num_ubos;
	out->num_app_ubos = cs->num_app_ubos;
	out->num_ssbos = v->num_ssbos;
	out->num_ibos = v->num_uavs;
	out->num_uavs = v->num_uavs;

	uint32_t num_samp = (v->num_samp > 0) ? (uint32_t)v->num_samp : 0u;
	if (out->sampler_mask != 0 && highest_sampler + 1u > num_samp)
		num_samp = highest_sampler + 1u;
	out->num_samp = num_samp;

	uint32_t nur = cs->ubo_state.num_enabled;
	if (nur > AZ_IR3_MAX_UBO_RANGES)
		nur = AZ_IR3_MAX_UBO_RANGES;
	out->num_ubo_ranges = nur;
	for (uint32_t i = 0; i < nur; i++) {
		const struct ir3_ubo_range *r = &cs->ubo_state.range[i];
		out->ubo_ranges[i].block = r->ubo.block;
		out->ubo_ranges[i].dst_offset_vec4 = r->offset / 16u;
		out->ubo_ranges[i].src_offset_dwords = r->start / 4u;
		out->ubo_ranges[i].size_dwords = (r->end - r->start) / 4u;
		out->ubo_ranges[i].bindless = r->ubo.bindless;
		out->ubo_ranges[i].bindless_base = r->ubo.bindless_base;
	}
	out->image_dims_mask = cs->image_dims.mask;
	for (uint32_t i = 0; i < AZ_IR3_MAX_IMAGE_DIMS; i++)
		out->image_dims_offset_vec4[i] = cs->image_dims.off[i];

	/* Stage IO */
	uint32_t nin = v->inputs_count;
	if (nin > AZ_IR3_MAX_STAGE_INPUTS)
		nin = AZ_IR3_MAX_STAGE_INPUTS;
	out->num_inputs = nin;
	for (uint32_t i = 0; i < nin; i++) {
		out->inputs[i].slot = v->inputs[i].slot;
		out->inputs[i].regid = v->inputs[i].regid;
		out->inputs[i].compmask = v->inputs[i].compmask;
		out->inputs[i].inloc = v->inputs[i].inloc;
		out->inputs[i].sysval = v->inputs[i].sysval;
		out->inputs[i].bary = v->inputs[i].bary;
		out->inputs[i].flat = v->inputs[i].flat;
		out->inputs[i].half = v->inputs[i].half;
	}

	uint32_t nout = 0;
	for (unsigned i = 0; i < v->outputs_count && nout < AZ_IR3_MAX_STAGE_OUTPUTS; i++) {
		const struct ir3_shader_output *o = &v->outputs[i];
		if (o->regid == AZ_IR3_REGID_NONE)
			continue;
		out->outputs[nout].slot = o->slot;
		out->outputs[nout].regid = o->regid;
		out->outputs[nout].half = o->half;
		out->outputs[nout].elem_class =
			(o->slot < 96 && oc.known[o->slot]) ? oc.cls[o->slot] : AZ_ELEM_FLOAT;
		nout++;
	}
	out->num_outputs = nout;

	if (v->type == MESA_SHADER_VERTEX) {
		out->position_regid = az_written_output_regid(v, VARYING_SLOT_POS);
		out->point_size_regid = az_written_output_regid(v, VARYING_SLOT_PSIZ);
		out->vertex_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID);
		out->instance_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_INSTANCE_ID);
		out->clip_mask = v->clip_mask;
		out->cull_mask = v->cull_mask;
		out->writes_layer = (az_written_output_idx(v, VARYING_SLOT_LAYER) >= 0);
		out->writes_viewport = (az_written_output_idx(v, VARYING_SLOT_VIEWPORT) >= 0);
	} else if (v->type == MESA_SHADER_FRAGMENT) {
		out->total_in = v->total_in;
		out->frag_coord_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRAG_COORD);
		out->fragcoord_compmask = v->fragcoord_compmask;
		for (uint32_t i = 0; i < AZ_IR3_MAX_IJ; i++)
			out->ij_regid[i] = ir3_find_sysval_regid(v, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + i);
		out->face_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_FRONT_FACE);
		out->sample_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_ID);
		out->sample_mask_in_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_SAMPLE_MASK_IN);
		out->num_color_outputs = 0;
		for (uint32_t i = 0; i < AZ_IR3_MAX_COLOR_OUTPUTS; i++) {
			int k = az_written_output_idx(v, FRAG_RESULT_DATA0 + i);
			if (k >= 0) {
				out->color_regid[i] = v->outputs[k].regid;
				out->color_half[i] = v->outputs[k].half;
				out->color_elem_class[i] =
					((FRAG_RESULT_DATA0 + i) < 96 && oc.known[FRAG_RESULT_DATA0 + i])
					? oc.cls[FRAG_RESULT_DATA0 + i]
					: AZ_ELEM_FLOAT;
				out->num_color_outputs = i + 1;
			}
		}
		out->depth_regid = az_written_output_regid(v, FRAG_RESULT_DEPTH);
		out->sample_mask_regid = az_written_output_regid(v, FRAG_RESULT_SAMPLE_MASK);
		out->stencil_ref_regid = az_written_output_regid(v, FRAG_RESULT_STENCIL);
		out->writes_pos = v->writes_pos;
		out->writes_smask = v->writes_smask;
		out->writes_stencilref = v->writes_stencilref;
		out->dual_src_blend = v->dual_src_blend;
		out->has_kill = v->has_kill;
		out->per_samp = v->sample_shading;
		out->reads_primid = v->reads_primid;
		out->fb_read = v->fb_read;
		out->need_pixlod = v->need_pixlod;
		out->need_full_quad = v->need_full_quad;
		out->early_fragment_tests = v->fs.early_fragment_tests;

		uint32_t np = v->num_sampler_prefetch;
		if (np > AZ_IR3_MAX_PREFETCH)
			np = AZ_IR3_MAX_PREFETCH;
		out->num_prefetch = np;
		for (uint32_t i = 0; i < np; i++) {
			const struct ir3_sampler_prefetch *p = &v->sampler_prefetch[i];
			out->prefetch[i].src = p->src;
			out->prefetch[i].samp_id = p->samp_id;
			out->prefetch[i].tex_id = p->tex_id;
			out->prefetch[i].samp_bindless_id = p->samp_bindless_id;
			out->prefetch[i].tex_bindless_id = p->tex_bindless_id;
			out->prefetch[i].dst = p->dst;
			out->prefetch[i].wrmask = p->wrmask;
			out->prefetch[i].half_precision = p->half_precision;
			out->prefetch[i].is_sam = (p->tex_opc == OPC_SAM);
			out->prefetch[i].bindless = p->bindless;
		}
		out->prefetch_end_of_quad = v->prefetch_end_of_quad;

		/* 记录实际存活的 framebuffer fetch 占用槽，并据此精确收敛 fbfetch_targets_mask
		 *（防止已由 Function Constants 折叠裁剪掉的 [[color(N)]] 残留虚假位迫使整 Pass 放弃 3MiB GMEM） */
		uint32_t live_fb_mask = 0u;
		for (uint32_t i = 0; i < AZ_IR3_MAX_TEX_SLOTS; i++) {
			if (fb_targets[i] == 0)
				continue;
			az_tex_slot_info_t *ts = &out->tex_slots[i];
			memset(ts, 0, sizeof(*ts));
			ts->kind = AZ_TEX_SLOT_SAMPLED;
			ts->dim = AZ_TEX_DIM_2D;
			ts->elem_class = AZ_ELEM_FLOAT;
			ts->read = true;
			ts->fb_target = fb_targets[i];
			if (i + 1u > out->num_tex_slots)
				out->num_tex_slots = i + 1u;
			if (fb_targets[i] >= 1u && fb_targets[i] <= 32u)
				live_fb_mask |= (1u << (fb_targets[i] - 1u));
			out->fb_read = true;
		}
		if (live_fb_mask != 0u) {
			out->fbfetch_targets_mask = live_fb_mask;
		} else if (!out->fb_read) {
			out->fbfetch_targets_mask = 0u;
		}
	}

	/* 可选反汇编 */
	if (opts && opts->enable_disasm) {
		char *text = NULL;
		size_t tlen = 0;
		FILE *ms = open_memstream(&text, &tlen);
		if (ms) {
			ir3_shader_disasm(v, bin, ms);
			fclose(ms);
			out->disasm = text;
		}
	}

	if (v->ir) {
		ir3_destroy(v->ir);
		v->ir = NULL;
	}
	ralloc_free(shader);
	*out_shader = out;
	return 0;
}

/* ---- 主通路：AIR -> NIR -> A740 IR3 ------------------------------------- */

static int
az_compile_air_internal(az_ir3_compiler_t *c, struct ir3_compiler *ir3,
                        const void *bitcode, size_t bitcode_size,
                        const char *entry_name,
                        const az_linked_func_t *linked, uint32_t num_linked,
                        const az_compile_options_t *opts,
                        az_compiled_shader_t **out_shader,
                        char *err_buf, size_t err_size)
{
	void *mem = ralloc_context(NULL);
	struct air_constant_value *fc = NULL;
	unsigned num_fc = 0;
	if (opts && opts->constants && opts->num_constants > 0) {
		num_fc = opts->num_constants;
		fc = rzalloc_array(mem, struct air_constant_value, num_fc);
		if (!fc) {
			ralloc_free(mem);
			az_set_err(err_buf, err_size, "out of memory allocating function constants");
			return -ENOMEM;
		}
		for (uint32_t s = 0; s < opts->num_constants; s++) {
			fc[s].index = opts->constants[s].index;
			fc[s].bits = opts->constants[s].bits;
			fc[s].supplied = opts->constants[s].supplied;
		}
	}

	struct air_to_nir_options air_opts;
	memset(&air_opts, 0, sizeof(air_opts));
	air_opts.constants = fc;
	air_opts.num_constants = num_fc;
	air_opts.default_missing_constants_zero = true;

	struct air_stitch_function *lf = NULL;
	if (linked && num_linked > 0) {
		lf = rzalloc_array(mem, struct air_stitch_function, num_linked);
		if (!lf) {
			ralloc_free(mem);
			az_set_err(err_buf, err_size, "out of memory allocating linked functions");
			return -ENOMEM;
		}
		for (uint32_t i = 0; i < num_linked; i++) {
			lf[i].name = linked[i].name;
			lf[i].bitcode = linked[i].bitcode;
			lf[i].size = linked[i].bitcode_size;
		}
		air_opts.linked_functions = lf;
		air_opts.num_linked_functions = num_linked;
	}

	struct air_shader_info info;
	memset(&info, 0, sizeof(info));
	const char *air_err = NULL;

	nir_shader *nir = air_to_nir(mem, bitcode, bitcode_size, entry_name, &air_opts,
	                             ir3_get_compiler_options(ir3), &info, &air_err);
	if (!nir) {
		az_set_err(err_buf, err_size, "air_to_nir: %s", air_err ? air_err : "failed");
		ralloc_free(mem);
		return -EINVAL;
	}

	if (opts && opts->known_buf_bytes && opts->known_buf_size > 0) {
		az_known_buf_ctx_t kctx = {
			.binding = opts->known_buf_binding,
			.bytes = (const uint8_t *)opts->known_buf_bytes,
			.size = opts->known_buf_size,
			.mask = opts->known_buf_mask,
		};
		for (bool progress = true; progress;) {
			progress = false;
			progress = nir_opt_copy_prop(nir) || progress;
			progress = nir_opt_constant_folding(nir) || progress;
			progress = nir_shader_intrinsics_pass(nir, az_fold_known_ubo_load,
			                                      nir_metadata_control_flow, &kctx) || progress;
			progress = nir_opt_algebraic(nir) || progress;
			progress = nir_opt_dead_cf(nir) || progress;
			progress = nir_opt_dce(nir) || progress;
		}
	} else if (nir->info.stage == MESA_SHADER_FRAGMENT) {
		/* 先常量化偏移并清理死指令，确保 az_analyze_spec_byte_mask 精确识别所有静态 load_ubo */
		nir_opt_copy_prop(nir);
		nir_opt_constant_folding(nir);
		nir_opt_dce(nir);
	}

	int rc = az_compile_nir_once(c, ir3, nir, &info, opts, out_shader, err_buf, err_size);
	ralloc_free(mem);
	return rc;
}

static void
az_make_linked_cache_filename(const az_ir3_compiler_t *c,
                              const char *entry_name,
                              const void *bitcode, size_t bitcode_size,
                              const az_linked_func_t *linked, uint32_t num_linked,
                              const az_compile_options_t *opts,
                              char out_name[64])
{
	if (!linked || num_linked == 0) {
		az_make_cache_filename(c, 1u, 0u, entry_name, bitcode, bitcode_size, opts, out_name);
		return;
	}
	uint64_t h[2] = {0xcbf29ce484222325ULL, 0x84222325cbf29ce4ULL};
	uint32_t meta[4] = {
		AZ_IR3_ABI_VERSION, (uint32_t)sizeof(az_compiled_shader_t),
		4u, num_linked
	};
	az_hash_mix(h, c->fingerprint, strlen(c->fingerprint));
	az_hash_mix(h, meta, sizeof(meta));
	if (entry_name)
		az_hash_mix(h, entry_name, strlen(entry_name));
	az_hash_mix(h, bitcode, bitcode_size);
	for (uint32_t i = 0; i < num_linked; i++) {
		if (linked[i].name)
			az_hash_mix(h, linked[i].name, strlen(linked[i].name));
		if (linked[i].bitcode && linked[i].bitcode_size > 0)
			az_hash_mix(h, linked[i].bitcode, linked[i].bitcode_size);
	}
	az_hash_compile_options(h, opts);
	snprintf(out_name, 64, "/%016" PRIx64 "%016" PRIx64 ".azsc", h[0], h[1]);
}

int
az_ir3_compile_air_linked(az_ir3_compiler_t *c,
                          const void *bitcode, size_t bitcode_size,
                          const char *entry_name,
                          const az_linked_func_t *linked, uint32_t num_linked,
                          const az_compile_options_t *opts,
                          az_compiled_shader_t **out_shader,
                          char *err_buf, size_t err_size)
{
	if (!c || !bitcode || bitcode_size == 0 || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_air_linked");
		return -EINVAL;
	}
	*out_shader = NULL;

	az_compile_options_t def_opts;
	memset(&def_opts, 0, sizeof(def_opts));
	def_opts.allow_preamble_retry = true;
	const az_compile_options_t *eff = opts ? opts : &def_opts;

	uint64_t t0 = az_now_us();
	char cache_name[64] = {0};
	bool use_cache = (!eff->bypass_cache);

	/* 无锁优先快查 2048 槽进程内 RAM 缓存 + 只读种子与持久化磁盘缓存 */
	if (use_cache) {
		az_make_linked_cache_filename(c, entry_name, bitcode, bitcode_size,
		                              linked, num_linked, eff, cache_name);
		az_compiled_shader_t *hit = az_cache_lookup(c, cache_name);
		if (hit) {
			hit->compile_time_us = az_now_us() - t0;
			*out_shader = hit;
			return 0;
		}
	}

	/* 从 4 槽并发 IR3 编译池独占一个槽进行真并发编译，缓存写回与异步落盘完全在槽锁外执行 */
	uint32_t slot_idx = 0u;
	struct ir3_compiler *ir3 = az_ir3_acquire_slot(c, &slot_idx);
	if (use_cache) {
		az_compiled_shader_t *hit = az_ram_cache_lookup(c, cache_name);
		if (hit) {
			az_ir3_release_slot(c, slot_idx);
			hit->compile_time_us = az_now_us() - t0;
			*out_shader = hit;
			return 0;
		}
	}

	az_compiled_shader_t *chosen = NULL;
	int rc = az_compile_air_internal(c, ir3, bitcode, bitcode_size, entry_name,
	                                 linked, num_linked, eff,
	                                 &chosen, err_buf, err_size);
	az_ir3_release_slot(c, slot_idx);

	if (rc == 0 && chosen) {
		chosen->compile_time_us = az_now_us() - t0;
		chosen->from_cache = false;
		if (use_cache)
			az_cache_store(c, cache_name, chosen);
		*out_shader = chosen;
	}
	return rc;
}

int
az_ir3_compile_air(az_ir3_compiler_t *c,
                   const void *bitcode, size_t bitcode_size,
                   const char *entry_name,
                   const az_compile_options_t *opts,
                   az_compiled_shader_t **out_shader,
                   char *err_buf, size_t err_size)
{
	return az_ir3_compile_air_linked(c, bitcode, bitcode_size, entry_name,
	                                 NULL, 0u, opts, out_shader, err_buf, err_size);
}

/* ---- 缝合着色器通路：MTLFunctionStitchingGraph (air_stitch) -> A740 IR3 -- */

static int
az_compile_stitched_internal(az_ir3_compiler_t *c, struct ir3_compiler *ir3,
                             const struct air_stitch_graph *g,
                             const struct air_stitch_function *fns,
                             unsigned num_fns,
                             const az_compile_options_t *opts,
                             az_compiled_shader_t **out_shader,
                             char *err_buf, size_t err_size)
{
	if (!g || !fns || num_fns == 0 || !fns[0].bitcode || fns[0].size == 0) {
		az_set_err(err_buf, err_size, "invalid stitch graph or function list");
		return -EINVAL;
	}
	void *mem = ralloc_context(NULL);
	struct air_to_nir_options air_opts;
	memset(&air_opts, 0, sizeof(air_opts));
	air_opts.stitch = g;
	air_opts.stitch_functions = fns;
	air_opts.num_stitch_functions = num_fns;

	struct air_shader_info info;
	memset(&info, 0, sizeof(info));
	const char *air_err = NULL;

	nir_shader *nir = air_to_nir(mem, fns[0].bitcode, fns[0].size, NULL, &air_opts,
	                             ir3_get_compiler_options(ir3), &info, &air_err);
	if (!nir) {
		az_set_err(err_buf, err_size, "air_to_nir(stitch): %s", air_err ? air_err : "failed");
		ralloc_free(mem);
		return -EINVAL;
	}

	int rc = az_compile_nir_once(c, ir3, nir, &info, opts, out_shader, err_buf, err_size);
	ralloc_free(mem);
	return rc;
}

int
az_ir3_compile_stitched_graph(az_ir3_compiler_t *c,
                              const az_stitch_graph_t *graph,
                              const az_linked_func_t *functions, uint32_t num_functions,
                              const az_compile_options_t *opts,
                              az_compiled_shader_t **out_shader,
                              char *err_buf, size_t err_size)
{
	if (!c || !graph || !graph->nodes || graph->num_nodes == 0 ||
	    !functions || num_functions == 0 || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_stitched_graph");
		return -EINVAL;
	}
	*out_shader = NULL;

	void *mem = ralloc_context(NULL);
	struct air_stitch_node *nodes = rzalloc_array(mem, struct air_stitch_node, graph->num_nodes);
	struct air_stitch_function *fns = rzalloc_array(mem, struct air_stitch_function, num_functions);
	if (!nodes || !fns) {
		ralloc_free(mem);
		az_set_err(err_buf, err_size, "out of memory");
		return -ENOMEM;
	}

	for (uint32_t i = 0; i < graph->num_nodes; i++) {
		nodes[i].function = graph->nodes[i].function_name;
		nodes[i].num_args = graph->nodes[i].num_args;
		if (graph->nodes[i].num_args > 0) {
			struct air_stitch_arg *args =
				rzalloc_array(mem, struct air_stitch_arg, graph->nodes[i].num_args);
			if (!args) {
				ralloc_free(mem);
				az_set_err(err_buf, err_size, "out of memory");
				return -ENOMEM;
			}
			for (uint32_t a = 0; a < graph->nodes[i].num_args; a++) {
				args[a].kind = (enum air_stitch_arg_kind)graph->nodes[i].args[a].kind;
				args[a].index = graph->nodes[i].args[a].index;
			}
			nodes[i].args = args;
		}
	}
	for (uint32_t i = 0; i < num_functions; i++) {
		fns[i].name = functions[i].name;
		fns[i].bitcode = functions[i].bitcode;
		fns[i].size = functions[i].bitcode_size;
	}

	struct air_stitch_graph ag;
	memset(&ag, 0, sizeof(ag));
	ag.name = (graph->name && graph->name[0]) ? graph->name : "stitched";
	ag.num_nodes = graph->num_nodes;
	ag.nodes = nodes;
	ag.output_node = graph->output_node;

	az_compile_options_t def_opts;
	memset(&def_opts, 0, sizeof(def_opts));
	def_opts.allow_preamble_retry = true;
	const az_compile_options_t *eff = opts ? opts : &def_opts;

	uint64_t t0 = az_now_us();
	uint32_t slot_idx = 0u;
	struct ir3_compiler *ir3 = az_ir3_acquire_slot(c, &slot_idx);
	az_compiled_shader_t *chosen = NULL;
	int rc = az_compile_stitched_internal(c, ir3, &ag, fns, num_functions, eff,
	                                      &chosen, err_buf, err_size);
	az_ir3_release_slot(c, slot_idx);
	if (rc == 0 && chosen) {
		chosen->compile_time_us = az_now_us() - t0;
		chosen->from_cache = false;
		*out_shader = chosen;
	}
	ralloc_free(mem);
	return rc;
}

int
az_ir3_compile_stitched_text(az_ir3_compiler_t *c,
                             const void *metallib_data, size_t metallib_size,
                             const char *graph_text,
                             const az_compile_options_t *opts,
                             az_compiled_shader_t **out_shader,
                             char *err_buf, size_t err_size)
{
	if (!c || !metallib_data || metallib_size == 0 || !graph_text || !graph_text[0] || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_stitched_text");
		return -EINVAL;
	}
	*out_shader = NULL;

	const void *slice = NULL;
	size_t slice_size = 0;
	if (!az_metallib_unwrap_universal(metallib_data, metallib_size, &slice, &slice_size,
	                                  err_buf, err_size))
		return -EINVAL;

	void *mem = ralloc_context(NULL);
	char perr[256] = {0};
	const struct air_stitch_graph *g = air_stitch_parse(mem, graph_text, perr, sizeof(perr));
	if (!g) {
		az_set_err(err_buf, err_size, "air_stitch_parse: %s", perr[0] ? perr : "invalid graph");
		ralloc_free(mem);
		return -EINVAL;
	}

	struct air_stitch_function *fns = NULL;
	unsigned nfns = air_stitch_functions_of(mem, g, slice, slice_size, &fns, perr, sizeof(perr));
	if (nfns == 0 || !fns) {
		az_set_err(err_buf, err_size, "air_stitch_functions_of: %s", perr[0] ? perr : "missing functions");
		ralloc_free(mem);
		return -ENOENT;
	}

	az_compile_options_t def_opts;
	memset(&def_opts, 0, sizeof(def_opts));
	def_opts.allow_preamble_retry = true;
	const az_compile_options_t *eff = opts ? opts : &def_opts;

	uint64_t t0 = az_now_us();
	uint32_t slot_idx = 0u;
	struct ir3_compiler *ir3 = az_ir3_acquire_slot(c, &slot_idx);
	az_compiled_shader_t *res = NULL;
	int rc = az_compile_stitched_internal(c, ir3, g, fns, nfns, eff, &res, err_buf, err_size);
	az_ir3_release_slot(c, slot_idx);
	if (rc == 0 && res) {
		res->compile_time_us = az_now_us() - t0;
		res->from_cache = false;
		*out_shader = res;
	}
	ralloc_free(mem);
	return rc;
}

int
az_ir3_compile_metallib_func(az_ir3_compiler_t *c,
                             const void *metallib_data, size_t metallib_size,
                             const char *func_name,
                             const az_compile_options_t *opts,
                             az_compiled_shader_t **out_shader,
                             char *err_buf, size_t err_size)
{
	if (!c || !metallib_data || metallib_size == 0 || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_metallib_func");
		return -EINVAL;
	}
	*out_shader = NULL;

	az_metallib_t lib;
	int rc = az_metallib_parse(metallib_data, metallib_size, &lib, err_buf, err_size);
	if (rc != 0)
		return rc;

	uint32_t pick = lib.num_functions;
	for (uint32_t i = 0; i < lib.num_functions; i++) {
		if (func_name) {
			if (strcmp(lib.functions[i].name, func_name) == 0) {
				pick = i;
				break;
			}
		} else if (lib.functions[i].stage == AZ_STAGE_VERTEX ||
		           lib.functions[i].stage == AZ_STAGE_FRAGMENT ||
		           lib.functions[i].stage == AZ_STAGE_COMPUTE) {
			pick = i;
			break;
		}
	}

	if (pick == lib.num_functions) {
		az_set_err(err_buf, err_size, "function '%s' not found in metallib (%u funcs)",
		           func_name ? func_name : "(first entrypoint)", lib.num_functions);
		az_metallib_free(&lib);
		return -ENOENT;
	}

	const void *bc = lib.functions[pick].bitcode;
	size_t bc_sz = lib.functions[pick].bitcode_size;
	char picked_name[AZ_IR3_MAX_NAME_LEN];
	az_copy_str(picked_name, sizeof(picked_name), lib.functions[pick].name);
	az_metallib_free(&lib);

	return az_ir3_compile_air(c, bc, bc_sz, NULL, opts, out_shader, err_buf, err_size);
}

/* ---- 辅助/单测通路：SPIR-V -> NIR -> A740 IR3 --------------------------- */

int
az_ir3_compile_spirv(az_ir3_compiler_t *c,
                     const uint32_t *spirv_words, size_t num_words,
                     az_shader_stage_t stage, const char *entry_name,
                     const az_compile_options_t *opts,
                     az_compiled_shader_t **out_shader,
                     char *err_buf, size_t err_size)
{
#ifdef AZ_STRIP_SPIRV
	(void)c;
	(void)spirv_words;
	(void)num_words;
	(void)stage;
	(void)entry_name;
	(void)opts;
	if (out_shader)
		*out_shader = NULL;
	az_set_err(err_buf, err_size, "SPIR-V frontend stripped in AZ_STRIP_SPIRV production build");
	return -ENOTSUP;
#else
	if (!c || !spirv_words || num_words == 0 || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_spirv");
		return -EINVAL;
	}
	mesa_shader_stage mstage = az_stage_to_mesa(stage);
	if (mstage == MESA_SHADER_NONE) {
		az_set_err(err_buf, err_size, "unsupported shader stage %d for SPIR-V", (int)stage);
		return -EINVAL;
	}
	*out_shader = NULL;
	const char *ep = (entry_name && entry_name[0]) ? entry_name : "main";

	az_compile_options_t def_opts;
	memset(&def_opts, 0, sizeof(def_opts));
	def_opts.allow_preamble_retry = true;
	const az_compile_options_t *eff = opts ? opts : &def_opts;

	uint64_t t0 = az_now_us();
	char cache_name[64] = {0};
	bool use_cache = (!eff->bypass_cache);

	if (use_cache) {
		az_make_cache_filename(c, 2u, (uint32_t)stage, ep, spirv_words, num_words * 4u,
		                       eff, cache_name);
		az_compiled_shader_t *hit = az_cache_lookup(c, cache_name);
		if (hit) {
			hit->compile_time_us = az_now_us() - t0;
			*out_shader = hit;
			return 0;
		}
	}

	uint32_t slot_idx = 0u;
	struct ir3_compiler *ir3 = az_ir3_acquire_slot(c, &slot_idx);
	if (use_cache) {
		az_compiled_shader_t *hit = az_ram_cache_lookup(c, cache_name);
		if (hit) {
			az_ir3_release_slot(c, slot_idx);
			hit->compile_time_us = az_now_us() - t0;
			*out_shader = hit;
			return 0;
		}
	}

	struct spirv_capabilities spv_caps;
	memset(&spv_caps, 0, sizeof(spv_caps));
	spirv_capabilities_set(&spv_caps, SpvCapabilityShader, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityMatrix, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityFloat16, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityInt16, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityInt8, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityStorageBuffer16BitAccess, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityStorageBuffer8BitAccess, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityGroupNonUniform, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityGroupNonUniformBallot, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityGroupNonUniformShuffle, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityGroupNonUniformVote, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityGroupNonUniformArithmetic, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityStorageImageReadWithoutFormat, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityStorageImageWriteWithoutFormat, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityShaderLayer, true);
	spirv_capabilities_set(&spv_caps, SpvCapabilityShaderViewportIndex, true);

	struct spirv_to_nir_options spv_opts;
	memset(&spv_opts, 0, sizeof(spv_opts));
	spv_opts.environment = NIR_SPIRV_VULKAN;
	spv_opts.capabilities = &spv_caps;
	spv_opts.ubo_addr_format = nir_address_format_32bit_index_offset;
	spv_opts.ssbo_addr_format = nir_address_format_32bit_index_offset;
	spv_opts.shared_addr_format = nir_address_format_32bit_offset;
	spv_opts.phys_ssbo_addr_format = nir_address_format_64bit_global;
	spv_opts.skip_os_break_in_debug_build = true;

	nir_shader *nir = spirv_to_nir(spirv_words, num_words, NULL, mstage, ep,
	                               &spv_opts, ir3_get_compiler_options(ir3));
	if (!nir) {
		az_ir3_release_slot(c, slot_idx);
		az_set_err(err_buf, err_size, "spirv_to_nir failed for entry '%s'", ep);
		return -EINVAL;
	}

	/* 清理 SPIR-V 变量并将 Vulkan resource index 转为直接 bindful 槽位（零 Vulkan 运行时） */
	nir_lower_variable_initializers(nir, nir_var_function_temp);
	nir_lower_returns(nir);
	nir_inline_functions(nir);
	nir_remove_non_entrypoints(nir);
	nir_opt_copy_prop(nir);
	nir_opt_deref(nir);
	nir_lower_constant_to_temp(nir);
	nir_lower_variable_initializers(nir, (nir_variable_mode)~0);
	nir_lower_global_vars_to_local(nir);
	nir_split_var_copies(nir);
	nir_lower_var_copies(nir);
	nir_lower_vars_to_ssa(nir);
	nir_remove_dead_variables(nir, nir_var_function_temp, NULL);

	nir_lower_explicit_io(nir, nir_var_mem_ubo | nir_var_mem_ssbo,
	                      nir_address_format_32bit_index_offset);
	nir_lower_explicit_io(nir, nir_var_mem_shared, nir_address_format_32bit_offset);
	nir_lower_explicit_io(nir, nir_var_mem_global, nir_address_format_64bit_global);

	az_spv_bind_stats_t bst = {0};
	nir_shader_intrinsics_pass(nir, az_spv_lower_vulkan_res, nir_metadata_control_flow, &bst);
	az_spv_lower_tex_derefs(nir);
	nir_opt_copy_prop(nir);
	nir_opt_constant_folding(nir);
	nir_opt_dce(nir);

	/* 分配 IO driver_location 并更新 UBO/SSBO 计数 */
	nir_assign_io_var_locations(nir, nir_var_shader_in);
	nir_assign_io_var_locations(nir, nir_var_shader_out);
	nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
	if (bst.max_ubo_plus1 > nir->info.num_ubos)
		nir->info.num_ubos = bst.max_ubo_plus1;
	if (bst.max_ssbo_plus1 > nir->info.num_ssbos)
		nir->info.num_ssbos = bst.max_ssbo_plus1;

	az_compiled_shader_t *res = NULL;
	int rc = az_compile_nir_once(c, ir3, nir, NULL, eff, &res, err_buf, err_size);
	ralloc_free(nir);
	az_ir3_release_slot(c, slot_idx);

	if (rc == 0 && res) {
		res->compile_time_us = az_now_us() - t0;
		res->from_cache = false;
		if (use_cache)
			az_cache_store(c, cache_name, res);
		*out_shader = res;
	}
	return rc;
#endif /* AZ_STRIP_SPIRV */
}

int
az_ir3_compile_empty_fs(az_ir3_compiler_t *c,
                        az_compiled_shader_t **out_shader,
                        char *err_buf, size_t err_size)
{
	if (!c || !out_shader) {
		az_set_err(err_buf, err_size, "invalid argument to az_ir3_compile_empty_fs");
		return -EINVAL;
	}
	*out_shader = NULL;

	uint64_t t0 = az_now_us();
	pthread_mutex_lock(&c->lock);
	if (c->empty_fs_blob && c->empty_fs_blob_size > 0) {
		az_compiled_shader_t *cached = NULL;
		int drc = az_ir3_shader_deserialize(c->empty_fs_blob, c->empty_fs_blob_size, &cached);
		if (drc == 0 && cached) {
			cached->from_cache = true;
			cached->compile_time_us = az_now_us() - t0;
			*out_shader = cached;
			pthread_mutex_unlock(&c->lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&c->lock);

	uint32_t slot_idx = 0u;
	struct ir3_compiler *ir3 = az_ir3_acquire_slot(c, &slot_idx);
	nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
	                                               ir3_get_compiler_options(ir3),
	                                               "az_empty_fs");
	nir_shader_gather_info(b.shader, b.impl);

	az_compile_options_t def_opts;
	memset(&def_opts, 0, sizeof(def_opts));
	def_opts.allow_preamble_retry = false;
	def_opts.bypass_cache = true;

	az_compiled_shader_t *res = NULL;
	int rc = az_compile_nir_once(c, ir3, b.shader, NULL, &def_opts, &res, err_buf, err_size);
	ralloc_free(b.shader);
	az_ir3_release_slot(c, slot_idx);

	if (rc == 0 && res) {
		res->compile_time_us = az_now_us() - t0;
		res->from_cache = false;
		pthread_mutex_lock(&c->lock);
		if (!c->empty_fs_blob) {
			void *blob = NULL;
			size_t blob_sz = 0;
			if (az_ir3_shader_serialize(res, &blob, &blob_sz) == 0 && blob && blob_sz > 0) {
				c->empty_fs_blob = blob;
				c->empty_fs_blob_size = blob_sz;
			} else {
				free(blob);
			}
		}
		pthread_mutex_unlock(&c->lock);
		*out_shader = res;
	}
	return rc;
}

void
az_compiled_shader_free(az_compiled_shader_t *s)
{
	if (!s)
		return;
	free(s->bin);
	free(s->immediates);
	free(s->disasm);
	free(s);
}

/* ---- VS + FS VPC 硬件链接器 ---------------------------------------------- */

static void
az_fill_link_variant(const az_compiled_shader_t *s, struct ir3_shader_variant *v)
{
	memset(v, 0, sizeof(*v));
	v->type = az_stage_to_mesa(s->stage);
	v->inputs_count = s->num_inputs;
	for (uint32_t i = 0; i < s->num_inputs; i++) {
		v->inputs[i].slot = s->inputs[i].slot;
		v->inputs[i].regid = s->inputs[i].regid;
		v->inputs[i].compmask = s->inputs[i].compmask;
		v->inputs[i].inloc = s->inputs[i].inloc;
		v->inputs[i].sysval = s->inputs[i].sysval;
		v->inputs[i].bary = s->inputs[i].bary;
		v->inputs[i].flat = s->inputs[i].flat;
		v->inputs[i].half = s->inputs[i].half;
	}
	v->outputs_count = s->num_outputs;
	for (uint32_t i = 0; i < s->num_outputs; i++) {
		v->outputs[i].slot = s->outputs[i].slot;
		v->outputs[i].regid = s->outputs[i].regid;
		v->outputs[i].half = s->outputs[i].half;
	}
	v->total_in = s->total_in;
}

int
az_ir3_link_vs_fs(const az_compiled_shader_t *vs, const az_compiled_shader_t *fs,
                  az_stage_linkage_t *out_link, char *err_buf, size_t err_size)
{
	if (!vs || !fs || !out_link) {
		az_set_err(err_buf, err_size, "null argument to az_ir3_link_vs_fs");
		return -EINVAL;
	}
	if (vs->stage != AZ_STAGE_VERTEX || fs->stage != AZ_STAGE_FRAGMENT) {
		az_set_err(err_buf, err_size, "az_ir3_link_vs_fs expects VERTEX + FRAGMENT");
		return -EINVAL;
	}
	if (vs->position_regid == AZ_IR3_REGID_NONE) {
		az_set_err(err_buf, err_size, "vertex shader '%s' does not write position", vs->name);
		return -EINVAL;
	}

	struct ir3_shader_variant *mv = calloc(1, sizeof(*mv));
	struct ir3_shader_variant *mf = calloc(1, sizeof(*mf));
	if (!mv || !mf) {
		free(mv);
		free(mf);
		az_set_err(err_buf, err_size, "out of memory");
		return -ENOMEM;
	}

	az_fill_link_variant(vs, mv);
	az_fill_link_variant(fs, mf);

	struct ir3_shader_linkage ml;
	memset(&ml, 0, sizeof(ml));
	ir3_link_shaders(&ml, mv, mf, true);

	memset(out_link, 0, sizeof(*out_link));
	for (int i = 0; i < 4; i++)
		out_link->varmask[i] = ml.varmask[i];

	/* 对齐 Turnip tu_pipeline.cc:842-886：补齐 VS 写但 FS 未读的 VIEWPORT / CLIP_DIST0 / CLIP_DIST1 */
	const uint32_t view_regid = ir3_find_output_regid(mv, VARYING_SLOT_VIEWPORT);
	if (ml.viewid_loc == 0xff && view_regid != regid(63, 0)) {
		ml.viewid_loc = (uint8_t)ml.max_loc;
		ir3_link_add(&ml, VARYING_SLOT_VIEWPORT, (uint8_t)view_regid, 0x1, (uint8_t)ml.max_loc);
	}

	out_link->position_loc = ml.max_loc;
	ir3_link_add(&ml, VARYING_SLOT_POS, (uint8_t)vs->position_regid, 0xf, (uint8_t)ml.max_loc);

	if (vs->point_size_regid != AZ_IR3_REGID_NONE) {
		out_link->point_size_loc = ml.max_loc;
		ir3_link_add(&ml, VARYING_SLOT_PSIZ, (uint8_t)vs->point_size_regid, 0x1, (uint8_t)ml.max_loc);
	} else {
		out_link->point_size_loc = ~0u;
	}

	const uint8_t clip_cull_mask = (uint8_t)((vs->clip_mask | vs->cull_mask) & 0xffu);
	const uint32_t clip0_regid = ir3_find_output_regid(mv, VARYING_SLOT_CLIP_DIST0);
	if (ml.clip0_loc == 0xff && clip0_regid != regid(63, 0) && (clip_cull_mask & 0xfu) != 0u) {
		ml.clip0_loc = (uint8_t)ml.max_loc;
		ir3_link_add(&ml, VARYING_SLOT_CLIP_DIST0, (uint8_t)clip0_regid,
		             clip_cull_mask & 0xfu, (uint8_t)ml.max_loc);
	}
	const uint32_t clip1_regid = ir3_find_output_regid(mv, VARYING_SLOT_CLIP_DIST1);
	if (ml.clip1_loc == 0xff && clip1_regid != regid(63, 0) && ((clip_cull_mask >> 4) & 0xfu) != 0u) {
		ml.clip1_loc = (uint8_t)ml.max_loc;
		ir3_link_add(&ml, VARYING_SLOT_CLIP_DIST1, (uint8_t)clip1_regid,
		             (clip_cull_mask >> 4) & 0xfu, (uint8_t)ml.max_loc);
	}

	out_link->cnt = ml.cnt;
	out_link->max_loc = ml.max_loc;
	out_link->primid_loc = ml.primid_loc;
	out_link->viewid_loc = ml.viewid_loc;
	out_link->clip0_loc = ml.clip0_loc;
	out_link->clip1_loc = ml.clip1_loc;
	for (uint32_t i = 0; i < ml.cnt && i < AZ_IR3_MAX_LINK_VARS; i++) {
		out_link->var[i].slot = ml.var[i].slot;
		out_link->var[i].regid = ml.var[i].regid;
		out_link->var[i].compmask = ml.var[i].compmask;
		out_link->var[i].loc = ml.var[i].loc;
	}

	free(mv);
	free(mf);
	return 0;
}

/* ---- JSON 反射与机器码摘要导出 ------------------------------------------- */

static const char *
az_stage_str(az_shader_stage_t st)
{
	switch (st) {
	case AZ_STAGE_VERTEX: return "vertex";
	case AZ_STAGE_FRAGMENT: return "fragment";
	case AZ_STAGE_COMPUTE: return "compute";
	case AZ_STAGE_VISIBLE: return "visible";
	default: return "none";
	}
}

static const char *
az_res_kind_str(az_resource_kind_t k)
{
	switch (k) {
	case AZ_RES_CONSTANT_BUFFER: return "ubo";
	case AZ_RES_DEVICE_BUFFER: return "ssbo";
	case AZ_RES_THREADGROUP_BUFFER: return "threadgroup";
	case AZ_RES_TEXTURE: return "texture";
	case AZ_RES_IMAGE: return "image";
	case AZ_RES_SAMPLER: return "sampler";
	default: return "unknown";
	}
}

int
az_ir3_shader_dump_json(const az_compiled_shader_t *s, FILE *out)
{
	if (!s || !out)
		return -EINVAL;

	fprintf(out, "{\n");
	fprintf(out, "  \"name\": \"%s\",\n", s->name);
	fprintf(out, "  \"stage\": \"%s\",\n", az_stage_str(s->stage));
	fprintf(out, "  \"chip_id\": \"0x%" PRIx64 "\",\n", s->chip_id);
	fprintf(out, "  \"gpu_gen\": %u,\n", (unsigned)s->gpu_gen);
	fprintf(out, "  \"from_cache\": %s,\n", s->from_cache ? "true" : "false");
	fprintf(out, "  \"compile_time_us\": %" PRIu64 ",\n", s->compile_time_us);
	fprintf(out, "  \"binary\": {\n");
	fprintf(out, "    \"dwords\": %u,\n", s->bin_dwords);
	fprintf(out, "    \"bytes\": %u,\n", s->bin_bytes);
	fprintf(out, "    \"instrlen\": %u,\n", s->instrlen);
	fprintf(out, "    \"instrs_count\": %u,\n", (unsigned)s->instrs_count);
	fprintf(out, "    \"preamble_instrs\": %u,\n", (unsigned)s->preamble_instrs_count);
	fprintf(out, "    \"load_consts_via_preamble\": %s,\n",
	        s->load_consts_via_preamble ? "true" : "false");
	fprintf(out, "    \"immediates_offset_vec4\": %u,\n", s->immediates_offset_vec4);
	fprintf(out, "    \"num_immediates\": %u,\n", s->num_immediates);
	fprintf(out, "    \"constant_data_offset\": %u,\n", s->constant_data_offset);
	fprintf(out, "    \"constant_data_size\": %u,\n", s->constant_data_size);
	fprintf(out, "    \"constant_data_ubo\": %d,\n", s->constant_data_ubo);
	fprintf(out, "    \"first_words\": [");
	uint32_t show = s->bin_dwords < 8u ? s->bin_dwords : 8u;
	for (uint32_t i = 0; i < show; i++)
		fprintf(out, "%s\"0x%08x\"", i ? ", " : "", s->bin[i]);
	fprintf(out, "]\n  },\n");

	fprintf(out, "  \"hw\": {\n");
	fprintf(out, "    \"max_reg\": %d,\n", (int)s->max_reg);
	fprintf(out, "    \"max_half_reg\": %d,\n", (int)s->max_half_reg);
	fprintf(out, "    \"constlen\": %u,\n", s->constlen);
	fprintf(out, "    \"max_waves\": %d,\n", (int)s->max_waves);
	fprintf(out, "    \"subgroup_size\": %u,\n", (unsigned)s->subgroup_size);
	fprintf(out, "    \"mergedregs\": %s,\n", s->mergedregs ? "true" : "false");
	fprintf(out, "    \"double_threadsize\": %s,\n", s->double_threadsize ? "true" : "false");
	fprintf(out, "    \"early_preamble\": %s,\n", s->early_preamble ? "true" : "false");
	fprintf(out, "    \"branchstack\": %u,\n", s->branchstack);
	fprintf(out, "    \"branchstack_hw\": %u,\n", s->branchstack_hw);
	fprintf(out, "    \"pvtmem_size\": %u,\n", s->pvtmem_size);
	fprintf(out, "    \"pvtmem_per_wave\": %s,\n", s->pvtmem_per_wave ? "true" : "false");
	fprintf(out, "    \"shared_size\": %u,\n", s->shared_size);
	fprintf(out, "    \"local_size\": [%u, %u, %u],\n",
	        s->local_size[0], s->local_size[1], s->local_size[2]);
	fprintf(out, "    \"driver_params_offset_vec4\": %d,\n", s->driver_params_offset_vec4);
	fprintf(out, "    \"num_ubos\": %u, \"num_ssbos\": %u, \"num_uavs\": %u, \"num_samp\": %u, \"num_tex_slots\": %u\n",
	        s->num_ubos, s->num_ssbos, s->num_uavs, s->num_samp, s->num_tex_slots);
	fprintf(out, "  },\n");

	fprintf(out, "  \"ubo_ranges\": [");
	for (uint32_t i = 0; i < s->num_ubo_ranges; i++) {
		const az_ubo_push_range_t *r = &s->ubo_ranges[i];
		fprintf(out, "%s{\"block\": %u, \"dst_vec4\": %u, \"src_dw\": %u, \"size_dw\": %u}",
		        i ? ", " : "", r->block, r->dst_offset_vec4, r->src_offset_dwords, r->size_dwords);
	}
	fprintf(out, "],\n");

	fprintf(out, "  \"resources\": [");
	for (uint32_t i = 0; i < s->num_resources; i++) {
		const az_resource_binding_t *r = &s->resources[i];
		fprintf(out, "%s{\"kind\": \"%s\", \"index\": %u, \"name\": \"%s\", \"type\": \"%s\", \"read\": %s, \"write\": %s}",
		        i ? ", " : "", az_res_kind_str(r->kind), r->index, r->name, r->type_name,
		        r->read ? "true" : "false", r->write ? "true" : "false");
	}
	fprintf(out, "],\n");

	fprintf(out, "  \"inputs_count\": %u,\n", s->num_inputs);
	fprintf(out, "  \"outputs_count\": %u,\n", s->num_outputs);
	fprintf(out, "  \"num_color_outputs\": %u,\n", s->num_color_outputs);
	fprintf(out, "  \"position_regid\": %u,\n", s->position_regid);
	fprintf(out, "  \"num_prefetch\": %u\n", s->num_prefetch);
	fprintf(out, "}\n");
	return 0;
}
