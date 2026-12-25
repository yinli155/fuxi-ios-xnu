/*
 * AdrenoZero-Metal 核心显存、BO 回收池、Upload Ring 与资源对象头文件 (az_core_mem.h)
 * 100% 洁净室 MIT 纯 C 实现。
 */
#ifndef AZ_CORE_MEM_H
#define AZ_CORE_MEM_H

#include "../az_metal_core.h"
#include "../az_metal_frontend/az_metal_api.h"
#include "az_a740_desc.h"
#include "az_a740_hw.h"

#include <pthread.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AZ_BO_POOL_MAX_ENTRIES        64u
#define AZ_BO_POOL_MAX_BYTES          (48ULL * 1024ULL * 1024ULL)
#define AZ_BO_POOL_ENTRY_MAX          (8ULL * 1024ULL * 1024ULL)
#define AZ_UPLOAD_SEG_COUNT           4u
#define AZ_UPLOAD_SEG_BYTES           (4u * 1024u * 1024u)
#define AZ_TEX_STAGING_MAX_QUEUE      256u
#define AZ_TEX_STAGING_MAX_BYTES      (16ULL * 1024ULL * 1024ULL)
#define AZ_TEX_STAGING_SINGLE_MAX     (4ULL * 1024ULL * 1024ULL)
#define AZ_IOSURF_SHARE_CAP           256u
#define AZ_IOSURF_SHARE_MAX           8192u
#define AZ_IOSURF_HASH_BUCKETS        512u
#define AZ_IOSURF_LRU_MAX_IDLE_ENTRIES 48u
#define AZ_IOSURF_LRU_MAX_IDLE_BYTES   (48ULL * 1024ULL * 1024ULL)
#define AZ_PENDING_FREE_CAP           64u
#define AZ_PENDING_FREE_MAX           4096u
#define AZ_SHADER_BO_CACHE_CAP        256u
#define AZ_SHADER_COMPARE_MAX_BYTES   16384u

typedef void (*az_ext_dtor_fn)(void *ptr);

typedef struct az_shader_bo_entry {
	const void *key;
	uint32_t   *compare_code;
	uint32_t    bin_bytes;
	uint32_t    word0;
	uint32_t    requested_pvtmem;
	bool        requested_per_wave;
	az_bo_t     bo;
	az_bo_t     pvtmem_bo;
	uint32_t    pvtmem_per_fiber;
	uint32_t    pvtmem_per_sp;
	uint64_t    lru_tick;
	bool        in_use;
} az_shader_bo_entry_t;

typedef struct az_pool_entry {
	az_bo_t  bo;
	uint32_t fence;
	uint64_t last_used_seq;
} az_pool_entry_t;

typedef struct az_upload_seg {
	az_bo_t  bo;
	uint32_t head;
	uint32_t fence;
} az_upload_seg_t;

typedef struct az_pending_tex_upload {
	az_tex_t *tex;
	az_bo_t   staging_bo;
	uint64_t  dst_plane_iova;
	uint64_t  dst_plane_off;
	uint64_t  dst_slice_bytes;
	uint32_t  dst_row_bytes;
	uint32_t  src_row_bytes;
	uint32_t  row_copy;
	uint32_t  x_blk;
	uint32_t  y_blk;
	uint32_t  w_blk;
	uint32_t  h_blk;
	uint32_t  z_origin;
	uint32_t  depth;
	uint32_t  block_bytes;
	uint32_t  use_r2d;
	struct az_pending_tex_upload *next;
} az_pending_tex_upload_t;

typedef struct az_iosurf_share {
	uint32_t           surface_id;
	void *             base_cpu;
	uint64_t           alloc_size;
	uint32_t           width;
	uint32_t           height;
	uint32_t           pixel_format;
	uint32_t           bytes_per_row;
	az_bo_t            bo;
	az_surface_desc_t  sdesc;
	uint64_t           last_used_seq;
	uint32_t           ref_count;
	int32_t            hash_next;
	bool               in_use;
} az_iosurf_share_t;

/*
 * 主屏影子渲染目标（backboardd 1125x2436 主屏 IOSurface）：
 * QuartzCore 的全部渲染改写进进程私有的影子缓冲（保持 1125x2436 原分辨率与局部重绘语义），
 * 每帧末由 GPU 一次 2D 双线性缩放写入真实 IOSurface 左上 1080x2400 区域，并在第 2400 行打 HK10 标记，
 * 显示驱动据此走「GPU 已预缩放」快路径（1:1 直拷 DPU），彻底去掉每帧 CPU 双线性缩放。
 */
#define AZ_SCREEN_SHADOW_MAX          4u
#define AZ_SCREEN_LOGICAL_W           1125u
#define AZ_SCREEN_LOGICAL_H           2436u
#define AZ_SCREEN_PANEL_W             1080u
#define AZ_SCREEN_PANEL_H             2400u
#define AZ_DPU_DIRECT_SLOT_COUNT       4u
#define AZ_DPU_DIRECT_SLOT_BASE       0xf0000000u

typedef struct az_screen_shadow {
	bool               in_use;
	bool               direct_lease_disabled;
	uint32_t           surface_id;
	az_bo_t            shadow_bo;      /* 私有 1125x2436 渲染目标 */
	uint32_t           shadow_row;
	az_bo_t            rotated[3];     /* Lazily allocated render targets for each orientation. */
	int                surf_slot;      /* 真实 IOSurface 在共享表中的槽（常驻持有一个引用） */
	az_bo_t            surf_bo;
	uint64_t           surf_plane_off;
	uint32_t           surf_row;
	uint32_t           hw_fmt;
	uint32_t           hw_swap;
} az_screen_shadow_t;

struct az_dev {
	pthread_mutex_t    lock;
	pthread_mutex_t    cmd_lock;
	_Atomic uint32_t   rotated_textures;
	az_gpu_t           gpu;
	bool               gpu_opened;

	/* Fence 进度跟踪 */
	uint32_t           submitted_fence;
	uint32_t           completed_fence;
	uint64_t           alloc_seq;
	_Atomic uint64_t   allocated_bytes;
	_Atomic uint64_t   total_submits;
	_Atomic uint64_t   next_resource_id;
	_Atomic uint64_t   passes_gmem;
	_Atomic uint64_t   small_tuned_gmem, small_tuned_sysmem;
	_Atomic uint64_t   screen_tuned_gmem, screen_tuned_sysmem;
	_Atomic uint64_t   gmem_ccu_joins;
	_Atomic uint64_t   gmem_to_sysmem_joins;
	_Atomic uint64_t   gmem_mid_draws_skipped;
	_Atomic uint64_t   gmem_viewport_limited_draws;
	_Atomic uint64_t   gmem_store0_passes, gmem_store0_skipped_tiles, gmem_store0_trimmed_px;
	_Atomic uint64_t   gmem_row_layouts, gmem_row_pair_savings;
	_Atomic uint64_t   gmem_independent_reads;
	_Atomic uint64_t   gmem_initial_reads;
	_Atomic uint64_t   gmem_dead_scratch_draws;
	_Atomic uint64_t   gmem_scratch_scissors;
	_Atomic uint64_t   screen_full_loads, screen_full_stores;
	_Atomic uint64_t   screen_adjacent_reloads, screen_same_submit_reloads;
	_Atomic uint64_t   capture_reuses, capture_begins;
	_Atomic uint64_t   passes_sysmem;
	_Atomic uint64_t   gmem_fb_read;
	_Atomic uint64_t   sysmem_fb_read;
	_Atomic uint64_t   sysmem_partial_dc;
	_Atomic uint64_t   sysmem_gmem_plan;
	_Atomic uint64_t   wait_fence_urgent;
	_Atomic uint64_t   wait_fence_xfer;
	_Atomic uint64_t   wait_fence_uptr;
	_Atomic uint64_t   wait_fence_ring;
	_Atomic uint64_t   total_draws;
	_Atomic uint64_t   total_dispatches;
	_Atomic uint64_t   total_blits;
	_Atomic uint64_t   bo_pool_hit;
	_Atomic uint64_t   surface_cache_hit;
	_Atomic uint64_t   submit_ns_total;
	_Atomic uint64_t   tex_upload_staged;
	_Atomic uint64_t   app_vsc_passes;

	/* 纹理 replaceRegion 异步 Staging 队列（消除在飞纹理 CPU wait_fence 管线停顿） */
	pthread_mutex_t          tex_upload_lock;
	pthread_cond_t           tex_upload_cond;
	az_pending_tex_upload_t *tex_upload_head;
	az_pending_tex_upload_t *tex_upload_tail;
	uint32_t                 tex_upload_queued;
	uint64_t                 tex_upload_bytes;
	_Atomic uint32_t         tex_upload_draining;
	_Atomic uint32_t         pending_tex_upload_cnt;

	/* 惰性回收 BO 池 */
	az_pool_entry_t    pool[AZ_BO_POOL_MAX_ENTRIES];
	uint32_t           pool_count;
	uint64_t           pool_bytes;

	/* 3x2MiB 轮转直传环形缓冲（setBytes / 描述符表 / 小块 staging） */
	az_upload_seg_t    upload[AZ_UPLOAD_SEG_COUNT];
	uint32_t           upload_cur;
	bool               upload_inited;

	/* 活跃 IOSurface 共享表（确保多平面与跨进程合成共用 0x7e BO，支持按需动态扩容 + 512 桶 O(1) 索引） */
	az_iosurf_share_t *iosurfs;
	uint32_t           iosurf_cap;
	int32_t            iosurf_buckets[AZ_IOSURF_HASH_BUCKETS];
	/* Lazily imported physical DPU slots; retained to avoid per-frame map/close churn. */
	az_bo_t            dpu_direct_bos[AZ_DPU_DIRECT_SLOT_COUNT];

	/* 异步延迟销毁队列：避免 IOSurface 释放时同步 wait_fence 阻塞合成线程，且支持超时动态扩容防早毁 */
	az_pool_entry_t *  pending_frees;
	uint32_t           pending_free_count;
	uint32_t           pending_free_cap;
	uint64_t           enqueued_submit_seq;
	uint64_t           drained_submit_seq;

	/* 编译器扩展托管（对接 @az-compiler Group 2） */
	void *             ir3_compiler;
	az_ext_dtor_fn     ir3_compiler_dtor;
	char               rw_cache_dir[512];
	char               ro_seed_dir[512];

	/* 3D / Compute 硬件静态状态与常驻 Shader Binary BO 缓存 */
	bool                   gfx_static_inited;
	az_bo_t                dummy_pvtmem_bo;
	az_shader_bo_entry_t   shader_bos[AZ_SHADER_BO_CACHE_CAP];
	uint16_t               shader_bo_hint[AZ_SHADER_BO_CACHE_CAP];

	/* 主屏影子渲染目标表（仅 backboardd 使用） */
	pthread_mutex_t        shadow_lock;
	az_screen_shadow_t     screens[AZ_SCREEN_SHADOW_MAX];
	_Atomic uint64_t       screen_blits;
};

struct az_buf {
	_Atomic uint32_t   ref_count;
	_Atomic uint32_t   last_gpu_fence;
	az_dev_t *         dev;
	az_bo_t            bo;
	uint64_t           length;
	uint32_t           resource_options;
	bool               owns_bo;
	bool               tracked_bytes;
	az_dealloc_fn      dealloc_fn;
	void *             dealloc_ctx;
	void *             orig_ptr;
	uint64_t           orig_len;
};

struct az_tex {
	_Atomic uint32_t   ref_count;
	_Atomic uint32_t   last_gpu_fence;
	_Atomic uint32_t   pending_upload_count;
	az_dev_t *         dev;
	az_tex_desc_t      desc;
	az_tex_layout_t    layout;
	uint32_t           hw_desc[AZ_HW_TEX_DESC_DW];
	uint64_t           resource_id;

	/* 底层显存来源（GEM / 活跃 IOSurface / Parent Buffer / Parent Texture） */
	az_bo_t            owned_bo;
	bool               owns_bo;
	bool               tracked_bytes;
	bool               is_memoryless;
	int                iosurf_slot;
	az_dealloc_fn      surf_release_fn;
	void *             surf_release_ctx;
	az_buf_t *         parent_buf;
	az_tex_t *         parent_tex;
	az_tex_t *         upright;        /* Owned by a rotated root, borrowed by its views. */

	uint32_t           bo_handle;
	uint64_t           iova;
	void *             cpu_ptr;
	uint64_t           backing_bytes;
	uint32_t           base_level;
	uint32_t           level_count;
	uint32_t           base_slice;
	uint32_t           slice_count;
	uint8_t            screen_shadow;  /* 0=普通纹理；否则为 dev->screens 下标 + 1 */
	uint8_t           *screen_surface_cpu; /* IOSurface plane mapping held by this texture or its parent */
};

struct az_samp {
	_Atomic uint32_t   ref_count;
	az_dev_t *         dev;
	az_samp_desc_t     desc;
	uint32_t           hw_desc[AZ_HW_SAMP_DESC_DW];
	uint64_t           resource_id;
};

struct az_ds {
	_Atomic uint32_t   ref_count;
	az_dev_t *         dev;
	az_ds_desc_t       desc;
};

/* ---- 内部工具与供执行器/编译器桥接的接口 ---- */
void az_set_last_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static inline void
az_cpu_write_barrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile ("dsb ishst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
az_cpu_read_barrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile ("dmb ishld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* 对接 @az-compiler Group 2 编译器生命周期托管 */
void  az_dev_set_ir3_compiler(az_dev_t *dev, void *compiler, az_ext_dtor_fn dtor);
void *az_dev_get_ir3_compiler(az_dev_t *dev);
void  az_dev_get_shader_cache_dirs(const az_dev_t *dev, const char **out_rw, const char **out_ro);

/* BO 池与 Upload Ring 内部接口 */
#define AZ_MTL_RESOURCE_STORAGE_MODE_MASK  0x000000f0u
#define AZ_MTL_RESOURCE_STORAGE_MEMORYLESS 0x00000030u /* MTLStorageModeMemoryless (3 << 4) */

int  az_tex_ensure_backing_bo(az_tex_t *tex);
int  az_dev_acquire_bo(az_dev_t *dev, uint64_t size, az_bo_t *out_bo);
void az_dev_recycle_bo(az_dev_t *dev, az_bo_t *bo, uint32_t last_fence);
int  az_dev_upload_alloc(az_dev_t *dev, uint32_t size, uint32_t align,
    void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle, uint32_t *out_seg_idx);
int  az_dev_upload_alloc_pinned(az_dev_t *dev, uint32_t size, uint32_t align, uint32_t pinned_mask,
    void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle, uint32_t *out_seg_idx);
int  az_dev_upload_alloc_range(az_dev_t *dev, uint32_t size, uint32_t preferred, uint32_t align,
    uint32_t pinned_mask, void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle,
    uint32_t *out_seg_idx, uint32_t *out_capacity);
void az_dev_upload_tag_fence(az_dev_t *dev, uint32_t seg_mask, uint32_t fence);

static inline void
az_fence_store_max(_Atomic uint32_t *dst, uint32_t fence)
{
	if (dst == NULL || fence == 0u) {
		return;
	}
	uint32_t cur = atomic_load_explicit(dst, memory_order_relaxed);
	while (cur == 0u || (int32_t)(fence - cur) > 0) {
		if (atomic_compare_exchange_weak_explicit(dst, &cur, fence,
		    memory_order_release, memory_order_relaxed)) {
			break;
		}
	}
}

/* 更新并读取已完成 Fence（非阻塞探查 + 有界阻塞） */
uint32_t az_dev_poll_completed_fence_locked(az_dev_t *dev);
bool     az_dev_probe_fence_nowait(az_dev_t *dev, uint32_t fence);
int      az_dev_wait_fence(az_dev_t *dev, uint32_t fence, uint32_t timeout_ms);
void     az_dev_note_submit_enqueued(az_dev_t *dev, uint64_t *out_seq);
void     az_dev_note_submit_drained(az_dev_t *dev, uint64_t seq);

/* 纹理 replaceRegion 异步 Staging 队列内部接口（供队列执行器在 CommandBuffer 头部统一 FIFO 排空） */
bool     az_dev_take_pending_tex_uploads(az_dev_t *dev, az_pending_tex_upload_t **out_head);
void     az_dev_finish_drained_tex_uploads(az_dev_t *dev, az_pending_tex_upload_t *head,
             uint32_t fence, bool dec_draining);
void     az_dev_replay_tex_uploads_cpu(az_dev_t *dev, az_tex_t *tex);

/* 主屏影子渲染目标：返回纹理（或其父纹理）对应的影子位掩码，非影子返回 0 */
uint32_t az_tex_screen_shadow_bit(const az_tex_t *tex);
/* 读取主屏影子条目快照（idx 越界或未使用返回 false） */
bool     az_dev_get_screen_shadow(az_dev_t *dev, uint32_t idx, az_screen_shadow_t *out);
bool     az_screen_boot_disables_direct(const char *args, size_t bytes);
int      az_dev_get_dpu_direct_bo(az_dev_t *dev, uint32_t slot, az_bo_t *out_bo);
void     az_dev_commit_screen_present(az_dev_t *dev, uint32_t idx, uint8_t *surface, bool direct, uint32_t slot, uint32_t gen);

/* 获取或上传常驻 128B 对齐 IR3 Shader Binary 与 PvtMem BO */
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
void az_shader_report_compares(void);
#endif
int az_dev_get_shader_bo(az_dev_t *dev, const void *key, const uint32_t *bin_words, uint32_t bin_bytes,
    uint32_t pvtmem_size, bool pvtmem_per_wave,
    uint64_t *out_bin_iova, uint32_t *out_bin_handle,
    uint64_t *out_pvt_iova, uint32_t *out_pvt_handle,
    uint32_t *out_per_fiber, uint32_t *out_per_sp);

#ifdef __cplusplus
}
#endif

#endif /* AZ_CORE_MEM_H */
