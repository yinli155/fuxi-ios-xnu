/*
 * AdrenoZero-Metal 稳定纯 C 核心契约接口 (az_metal_api.h)
 *
 * 100% 洁净室 MIT 自主设计，严格零 ObjC / 零 C++ / 零 Vulkan / 零 Turnip / 零 Mesa 头文件依赖。
 * 本头文件冻结 ObjC Metal 前端 (userland/src/az_metal_frontend/) 与两大底层引擎之间的 5 组正交 ABI：
 *   1. az_core_mem     : 设备、BO 池、Buffer、Texture、单/双平面 IOSurface、Sampler、DepthStencil
 *   2. az_compiler_abi : .metallib / AIR 解析、IR3 编译 (对接 az_ir3_compiler.h)、Render/Compute PSO、磁盘缓存
 *   3. az_cmd_plan     : Queue 与零锁平铺命令流 (az_cmd_stream_t) 提交、调度/完工回调、Ticket 等待
 *   4. az_sync         : Fence、MTLEvent、MTLSharedEvent 64-bit 单调同步原语
 *   5. az_diag         : 轻量原子遥测摘要与线程局部错误诊断
 *
 * 约定：所有格式/混合/比较/采样/图元/存储模式等枚举直接透传 Apple Metal SDK 原始 uint32_t 数值，
 * 前端热路径不做额外枚举转换表查询。
 */
#ifndef AZ_METAL_API_H
#define AZ_METAL_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AZ_METAL_ABI_VERSION            1u

#define AZ_MAX_COLOR_ATTACHMENTS        8u
#define AZ_MAX_VERTEX_ATTRIBS           31u
#define AZ_MAX_VERTEX_LAYOUTS           31u
#define AZ_MAX_BUFFER_SLOTS             31u
#define AZ_MAX_TEXTURE_SLOTS            128u
#define AZ_MAX_SAMPLER_SLOTS            16u
#define AZ_MAX_TG_MEM_SLOTS             31u
#define AZ_MAX_VIEWPORTS                16u
#define AZ_MAX_SCISSORS                 16u
#define AZ_MAX_INLINE_BYTES             4096u
#define AZ_MAX_IOSURFACE_PLANES         4u

/* ---- 不透明核心对象句柄 ---- */
typedef struct az_dev                   az_dev_t;
typedef struct az_buf                   az_buf_t;
typedef struct az_tex                   az_tex_t;
typedef struct az_samp                  az_samp_t;
typedef struct az_ds                    az_ds_t;
typedef struct az_lib                   az_lib_t;
typedef struct az_func                  az_func_t;
typedef struct az_render_pso            az_render_pso_t;
typedef struct az_compute_pso           az_compute_pso_t;
typedef struct az_queue                 az_queue_t;
typedef struct az_cmd_ticket            az_cmd_ticket_t;
typedef struct az_fence                 az_fence_t;
typedef struct az_event                 az_event_t;
typedef struct az_cmd_stream            az_cmd_stream_t;

/* ---- 基础枚举（独立前缀防与 az_ir3_compiler.h 枚举冲突） ---- */
typedef enum az_bind_stage {
	AZ_BIND_STAGE_VERTEX   = 0,
	AZ_BIND_STAGE_FRAGMENT = 1,
	AZ_BIND_STAGE_COMPUTE  = 2,
} az_bind_stage_t;

/* 对齐 MTLCommandBufferStatus 原始值 */
typedef enum az_cb_status {
	AZ_CB_STATUS_NOT_ENQUEUED = 0,
	AZ_CB_STATUS_ENQUEUED     = 1,
	AZ_CB_STATUS_COMMITTED    = 2,
	AZ_CB_STATUS_SCHEDULED    = 3,
	AZ_CB_STATUS_COMPLETED    = 4,
	AZ_CB_STATUS_ERROR        = 5,
} az_cb_status_t;

typedef enum az_reflect_res_kind {
	AZ_REFLECT_CONSTANT_BUFFER    = 0,
	AZ_REFLECT_DEVICE_BUFFER      = 1,
	AZ_REFLECT_THREADGROUP_BUFFER = 2,
	AZ_REFLECT_TEXTURE            = 3,
	AZ_REFLECT_IMAGE              = 4,
	AZ_REFLECT_SAMPLER            = 5,
	AZ_REFLECT_ARGUMENT_BUFFER    = 6,
} az_reflect_res_kind_t;

/* ---- 通用回调类型 ---- */
typedef void (*az_dealloc_fn)(void *ctx, void *ptr, uint64_t length);
typedef void (*az_cb_notify_fn)(void *ctx, az_cb_status_t status, int32_t error_code);
typedef void (*az_event_notify_fn)(void *ctx, uint64_t signaled_value);

/* ============================================================================
 * Group 1: az_core_mem — 设备、显存 BO、Buffer、Texture、IOSurface、Sampler、DS
 * ============================================================================ */

typedef struct az_dev_caps {
	char     device_name[96];
	char     vendor_name[64];
	uint32_t chip_id;                       /* SM8550 Adreno 740: 0x43050a01 */
	uint32_t gpu_core_count;                /* 建议 8 (MPSCore 需要非零) */
	uint64_t gmem_size;                     /* 3 MiB (3072 KiB) */
	uint64_t max_buffer_length;             /* >= 256 MiB */
	uint64_t shared_memory_size;
	uint32_t max_threads_per_tg[3];         /* {1024, 1024, 1024} */
	uint32_t max_tg_memory_length;          /* 32768 */
	uint32_t linear_texture_align_bytes;    /* Adreno 线性行步距基数 64B */
	uint32_t max_color_attachments;         /* 8 */
	uint32_t max_sample_count;              /* 4 */
	uint8_t  has_unified_memory;            /* 1 (coh=1) */
	uint8_t  has_hardware_coherency;        /* 1 (免 sys_dcache_flush) */
	uint8_t  supports_astc;                 /* 1 */
	uint8_t  supports_bc;                   /* 0 */
	uint8_t  supports_framebuffer_fetch;    /* 0 (防 Flutter Impeller 查不存在变体) */
	uint8_t  supports_xr10_scanout;         /* 0 (防 RenderServer 选 &w4a) */
	uint8_t  supports_tile_shaders;         /* 0 */
	uint8_t  supports_tessellation;         /* 0 */
} az_dev_caps_t;

typedef struct az_tex_desc {
	uint32_t texture_type;                  /* MTLTextureType */
	uint32_t pixel_format;                  /* MTLPixelFormat */
	uint32_t width;
	uint32_t height;
	uint32_t depth;
	uint32_t mipmap_levels;
	uint32_t sample_count;
	uint32_t array_length;
	uint32_t usage;                         /* MTLTextureUsage */
	uint32_t resource_options;              /* MTLResourceOptions */
	uint8_t  rotation;                      /* 0..3 (私有 CoreAnimation 旋转) */
	uint8_t  framebuffer_only;
	uint8_t  is_drawable;
	uint8_t  has_swizzle;
	uint8_t  swizzle_rgba[4];               /* MTLTextureSwizzle */
} az_tex_desc_t;

typedef struct az_iosurface_desc {
	uint32_t      surface_id;
	uint32_t      fourcc;                   /* 'BGRA', '420v', '420f', 'y420', 'f420', 'b3a8' 等 */
	uint32_t      plane;                    /* 请求绑定的 plane 索引 (0..AZ_MAX_IOSURFACE_PLANES-1) */
	uint32_t      plane_count;              /* IOSurfaceGetPlaneCount()，单平面为 0 或 1，NV12 为 2，I420 为 3 */
	uint32_t      surface_width;
	uint32_t      surface_height;
	uint64_t      alloc_size;
	void *        base_cpu;                 /* IOSurfaceGetBaseAddress() */
	uint64_t      plane_offset[AZ_MAX_IOSURFACE_PLANES];    /* plane 0..3 相对 base_cpu 的字节偏移 */
	uint32_t      plane_row_bytes[AZ_MAX_IOSURFACE_PLANES]; /* plane 0..3 行步距 (bytesPerRow) */
	az_dealloc_fn release_fn;               /* GPU 释放最后一个引用后释放 IOSurface */
	void *        release_ctx;
} az_iosurface_desc_t;

typedef struct az_region_3d {
	uint32_t x, y, z;
	uint32_t width, height, depth;
} az_region_3d_t;

typedef struct az_samp_desc {
	uint32_t min_filter;                    /* MTLSamplerMinMagFilter */
	uint32_t mag_filter;
	uint32_t mip_filter;                    /* MTLSamplerMipFilter */
	uint32_t s_address;                     /* MTLSamplerAddressMode */
	uint32_t t_address;
	uint32_t r_address;
	uint32_t border_color;                  /* MTLSamplerBorderColor */
	uint32_t compare_function;              /* MTLCompareFunction */
	uint32_t max_anisotropy;
	uint8_t  normalized_coords;
	uint8_t  lod_average;
	uint8_t  pad[2];
	float    lod_min_clamp;
	float    lod_max_clamp;
} az_samp_desc_t;

typedef struct az_stencil_face_desc {
	uint32_t compare_fn;                    /* MTLCompareFunction */
	uint32_t stencil_fail_op;               /* MTLStencilOperation */
	uint32_t depth_fail_op;
	uint32_t depth_stencil_pass_op;
	uint32_t read_mask;
	uint32_t write_mask;
} az_stencil_face_desc_t;

typedef struct az_ds_desc {
	uint32_t               depth_compare_fn;
	uint8_t                depth_write_enabled;
	uint8_t                has_front_stencil;
	uint8_t                has_back_stencil;
	uint8_t                pad;
	az_stencil_face_desc_t front_stencil;
	az_stencil_face_desc_t back_stencil;
} az_ds_desc_t;

/* 设备生命周期与能力 */
int      az_dev_open(uint64_t registry_id, az_dev_t **out_dev);
void     az_dev_close(az_dev_t *dev);
void     az_dev_get_caps(const az_dev_t *dev, az_dev_caps_t *out_caps);
uint64_t az_dev_allocated_bytes(const az_dev_t *dev);
void     az_dev_trim_caches(az_dev_t *dev, bool purge_all);
uint64_t az_dev_linear_texture_align(const az_dev_t *dev, uint32_t pixel_format);
uint64_t az_dev_linear_bytes_per_row(const az_dev_t *dev, uint32_t pixel_format, uint32_t width);
int      az_dev_set_shader_cache(az_dev_t *dev, const char *rw_dir, const char *ro_seed_dir);

/* Buffer 对象 */
az_buf_t *az_buf_create(az_dev_t *dev, uint64_t length, uint32_t resource_options, const void *initial_bytes);
az_buf_t *az_buf_create_nocopy(az_dev_t *dev, void *ptr, uint64_t length, uint32_t resource_options,
    az_dealloc_fn dealloc_fn, void *dealloc_ctx);
void      az_buf_retain(az_buf_t *buf);
void      az_buf_release(az_buf_t *buf);
void *    az_buf_contents(const az_buf_t *buf);
uint64_t  az_buf_length(const az_buf_t *buf);
uint64_t  az_buf_gpu_address(const az_buf_t *buf);

/* Texture 对象（含单/双平面 IOSurface、Buffer-backed、View/Swizzle） */
az_tex_t *az_tex_create(az_dev_t *dev, const az_tex_desc_t *desc);
az_tex_t *az_tex_create_rotated(az_tex_t *upright, const az_tex_desc_t *desc);
az_tex_t *az_tex_create_iosurface(az_dev_t *dev, const az_tex_desc_t *desc, const az_iosurface_desc_t *surf);
az_tex_t *az_tex_create_from_buffer(az_buf_t *buf, const az_tex_desc_t *desc, uint64_t offset, uint32_t bytes_per_row);
az_tex_t *az_tex_create_view(az_tex_t *parent, uint32_t pixel_format, uint32_t texture_type,
    uint32_t base_level, uint32_t level_count, uint32_t base_slice, uint32_t slice_count,
    bool has_swizzle, const uint8_t swizzle_rgba[4]);
void      az_tex_retain(az_tex_t *tex);
void      az_tex_release(az_tex_t *tex);
void      az_tex_get_desc(const az_tex_t *tex, az_tex_desc_t *out_desc);
uint64_t  az_tex_allocated_bytes(const az_tex_t *tex);
uint32_t  az_tex_bytes_per_row(const az_tex_t *tex);
uint64_t  az_tex_gpu_resource_id(const az_tex_t *tex);
int       az_tex_replace_region(az_tex_t *tex, const az_region_3d_t *region, uint32_t level, uint32_t slice,
    const void *src_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
int       az_tex_get_bytes(az_tex_t *tex, void *dst_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image,
    const az_region_3d_t *region, uint32_t level, uint32_t slice);
int       az_tex_plan_bytes(const az_dev_t *dev, const az_tex_desc_t *desc, uint64_t *out_size, uint64_t *out_align);

/* Sampler 与 DepthStencil 不可变状态对象 */
az_samp_t *az_samp_create(az_dev_t *dev, const az_samp_desc_t *desc);
void       az_samp_retain(az_samp_t *samp);
void       az_samp_release(az_samp_t *samp);
uint64_t   az_samp_gpu_resource_id(const az_samp_t *samp);

az_ds_t   *az_ds_create(az_dev_t *dev, const az_ds_desc_t *desc);
void       az_ds_retain(az_ds_t *ds);
void       az_ds_release(az_ds_t *ds);

/* ============================================================================
 * Group 2: az_compiler_abi — Library / Function / Render & Compute PSO / Reflection
 * ============================================================================ */

typedef struct az_func_const {
	uint32_t    index;
	uint32_t    data_type;                  /* MTLDataType */
	const char *name;                       /* NULL 表示按 index 绑定 */
	uint8_t     bytes[32];
	uint32_t    byte_len;
} az_func_const_t;

typedef struct az_shader_res {
	uint32_t kind;                          /* az_reflect_res_kind_t */
	uint32_t metal_index;                   /* [[buffer/texture/sampler(n)]] */
	uint32_t hw_slot;                       /* A740 硬件槽位 */
	uint32_t data_type;                     /* MTLDataType */
	uint32_t texture_type;                  /* MTLTextureType (仅纹理/镜像) */
	uint32_t access;                        /* MTLArgumentAccess: 0=RO, 1=RW, 2=WO */
	uint32_t size_bytes;
	char     name[64];
} az_shader_res_t;

typedef struct az_shader_reflection {
	const az_shader_res_t *resources;
	uint32_t               resource_count;
	uint32_t               wg_size[3];
	uint32_t               static_tg_mem_bytes;
	uint32_t               max_threads_per_tg;
	uint32_t               simd_width;
} az_shader_reflection_t;

typedef struct az_color_blend_desc {
	uint32_t pixel_format;                  /* MTLPixelFormat */
	uint32_t write_mask;                    /* MTLColorWriteMask */
	uint8_t  blending_enabled;
	uint8_t  pad[3];
	uint32_t src_rgb_factor;                /* MTLBlendFactor */
	uint32_t dst_rgb_factor;
	uint32_t rgb_blend_op;                  /* MTLBlendOperation */
	uint32_t src_alpha_factor;
	uint32_t dst_alpha_factor;
	uint32_t alpha_blend_op;
} az_color_blend_desc_t;

typedef struct az_vertex_attrib_desc {
	uint32_t format;                        /* MTLVertexFormat (0 = Invalid) */
	uint32_t offset;
	uint32_t buffer_index;
} az_vertex_attrib_desc_t;

typedef struct az_vertex_layout_desc {
	uint32_t stride;
	uint32_t step_function;                 /* MTLVertexStepFunction */
	uint32_t step_rate;
} az_vertex_layout_desc_t;

typedef struct az_render_pso_desc {
	az_func_t *             vertex_fn;
	az_func_t *             fragment_fn;    /* NULL 表示 depth-only */
	az_func_t *const *      vertex_linked;
	uint32_t                vertex_linked_count;
	az_func_t *const *      fragment_linked;
	uint32_t                fragment_linked_count;
	az_color_blend_desc_t   colors[AZ_MAX_COLOR_ATTACHMENTS];
	uint32_t                depth_format;
	uint32_t                stencil_format;
	uint32_t                sample_count;
	uint32_t                topology;       /* MTLPrimitiveTopologyClass */
	uint8_t                 rasterization_enabled;
	uint8_t                 alpha_to_coverage;
	uint8_t                 alpha_to_one;
	uint8_t                 has_vertex_desc;
	az_vertex_attrib_desc_t attribs[AZ_MAX_VERTEX_ATTRIBS];
	az_vertex_layout_desc_t layouts[AZ_MAX_VERTEX_LAYOUTS];
	const char *            label;
} az_render_pso_desc_t;

typedef struct az_compute_pso_desc {
	az_func_t *       compute_fn;
	az_func_t *const *linked;
	uint32_t          linked_count;
	uint32_t          max_threads_per_tg;
	uint8_t           tg_size_is_multiple;
	uint8_t           pad[3];
	const char *      label;
} az_compute_pso_desc_t;

az_lib_t         *az_lib_open_metallib(az_dev_t *dev, const void *bytes, size_t size);
az_lib_t         *az_lib_open_air(az_dev_t *dev, const void *bitcode, size_t size);
void              az_lib_retain(az_lib_t *lib);
void              az_lib_release(az_lib_t *lib);
uint32_t          az_lib_function_count(const az_lib_t *lib);
const char       *az_lib_function_name(const az_lib_t *lib, uint32_t index);
uint32_t          az_lib_function_type(const az_lib_t *lib, uint32_t index); /* MTLFunctionType */

az_func_t        *az_func_create(az_lib_t *lib, const char *name, const az_func_const_t *consts,
    uint32_t const_count, bool zero_missing_consts);
void              az_func_retain(az_func_t *fn);
void              az_func_release(az_func_t *fn);
uint32_t          az_func_type(const az_func_t *fn);
const char       *az_func_name(const az_func_t *fn);
const void       *az_func_bitcode(const az_func_t *fn, size_t *out_size);

az_render_pso_t  *az_render_pso_create(az_dev_t *dev, const az_render_pso_desc_t *desc);
void              az_render_pso_retain(az_render_pso_t *pso);
void              az_render_pso_release(az_render_pso_t *pso);
void              az_render_pso_reflection(const az_render_pso_t *pso, az_bind_stage_t stage, az_shader_reflection_t *out);

az_compute_pso_t *az_compute_pso_create(az_dev_t *dev, const az_compute_pso_desc_t *desc);
void              az_compute_pso_retain(az_compute_pso_t *pso);
void              az_compute_pso_release(az_compute_pso_t *pso);
void              az_compute_pso_reflection(const az_compute_pso_t *pso, az_shader_reflection_t *out);
uint32_t          az_compute_pso_max_threads(const az_compute_pso_t *pso);
uint32_t          az_compute_pso_simd_width(const az_compute_pso_t *pso);
uint32_t          az_compute_pso_static_tg_mem(const az_compute_pso_t *pso);

/* ============================================================================
 * Group 3: az_cmd_plan — Queue 与平铺命令流提交执行
 * ============================================================================ */

typedef struct az_cb_submit_info {
	az_cmd_stream_t *stream;                /* 提交后所有权/生命周期由队列管理至 on_completed */
	az_cb_notify_fn  on_scheduled;
	void *           scheduled_ctx;
	az_cb_notify_fn  on_completed;
	void *           completed_ctx;
	bool             has_present;           /* true 表示携带 presentDrawable:，启用低抖动完工轮询 */
} az_cb_submit_info_t;

az_queue_t      *az_queue_create(az_dev_t *dev, uint32_t max_cmd_buffers);
void             az_queue_retain(az_queue_t *q);
void             az_queue_release(az_queue_t *q);
void             az_queue_set_priority(az_queue_t *q, uint32_t fg_prio, uint32_t bg_prio);

az_cmd_ticket_t *az_queue_submit(az_queue_t *q, const az_cb_submit_info_t *info);
void             az_ticket_retain(az_cmd_ticket_t *t);
void             az_ticket_release(az_cmd_ticket_t *t);
az_cb_status_t   az_ticket_status(const az_cmd_ticket_t *t);
int              az_ticket_wait_scheduled(az_cmd_ticket_t *t, uint32_t timeout_ms);
int              az_ticket_wait_completed(az_cmd_ticket_t *t, uint32_t timeout_ms);
void             az_ticket_gpu_times(const az_cmd_ticket_t *t, double *out_start_s, double *out_end_s);
const char      *az_ticket_error_string(const az_cmd_ticket_t *t);

/* ============================================================================
 * Group 4: az_sync — Fence / Event / SharedEvent
 * ============================================================================ */

az_fence_t *az_fence_create(az_dev_t *dev);
void        az_fence_retain(az_fence_t *fence);
void        az_fence_release(az_fence_t *fence);

az_event_t *az_event_create(az_dev_t *dev, bool is_shared);
void        az_event_retain(az_event_t *ev);
void        az_event_release(az_event_t *ev);
uint64_t    az_event_signaled_value(const az_event_t *ev);
void        az_event_signal_cpu(az_event_t *ev, uint64_t value);
bool        az_event_wait_cpu(az_event_t *ev, uint64_t value, uint32_t timeout_ms);
void        az_event_notify(az_event_t *ev, uint64_t value, az_event_notify_fn cb, void *ctx);

/* ============================================================================
 * Group 5: az_diag — 诊断遥测与线程局部错误
 * ============================================================================ */

const char *az_last_error(void);
size_t      az_dev_format_status(const az_dev_t *dev, char *out, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* AZ_METAL_API_H */
