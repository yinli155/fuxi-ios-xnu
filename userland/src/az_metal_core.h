/*
 * AdrenoZero-Metal M1 洁净室核心引擎头文件
 * 100% 独立自主设计与编写：纯 C 1 跳直连 HakiosGPU IOUserClient，直接发射 SM8550 Adreno 740 原生 PM4 硬件命令流，
 * 零依赖 libvulkan_freedreno.dylib 与 metal2vulkan 运行时，原生兼容 Adreno 740 双向硬件一致性 (coh=1)。
 */
#ifndef AZ_METAL_CORE_H
#define AZ_METAL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	AZ_BO_GEM = 0,
	AZ_BO_USERPTR = 1,
	AZ_BO_IOSURFACE = 2,
} az_bo_kind_t;

typedef struct az_bo {
	uint32_t        handle;
	uint64_t        iova;
	uint64_t        size;
	void *          cpu_ptr;
	az_bo_kind_t    kind;
	bool            mapped_by_driver;
} az_bo_t;

#define AZ_A740_DEFAULT_GMEM_BASE 0x01000000ULL

typedef struct az_gpu {
	uint32_t        conn;           /* io_connect_t */
	az_bo_t         cmd_bo;         /* 持久化 4 MiB PM4 环形命令缓冲 */
	uint32_t        cmd_cap_dw;
	uint32_t        cmd_head_dw;
	uint32_t        last_fence;
	uint32_t        chip_id;
	uint64_t        gmem_size;
	uint64_t        gmem_base;      /* 片上 GMEM UCHE 映射基址 (SM8550 A740 默认 0x01000000) */
	bool            r2d_inited;     /* 本会话 A740 R2D 硬件状态是否已初始化 */
} az_gpu_t;

typedef struct az_surface_desc {
	uint64_t        size;
	uint32_t        offset;
	uint32_t        row_bytes;
	uint32_t        width;
	uint32_t        height;
	uint32_t        pixel_format;
	uint32_t        planes;
} az_surface_desc_t;

/* 打开 / 关闭直连 HakiosGPU 会话（预建 4 MiB 持久化 PM4 环形命令缓冲） */
int az_gpu_open(az_gpu_t *gpu);
void az_gpu_close(az_gpu_t *gpu);

/* 缓冲管理：普通 GEM / 任意页对齐用户内存 userptr (coh=1) / 跨进程 IOSurface (coh=1) */
int az_bo_alloc(az_gpu_t *gpu, uint64_t size, bool map_cpu, az_bo_t *out_bo);
int az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t size, az_bo_t *out_bo);
int az_bo_import_iosurface(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr, az_bo_t *out_bo);
int az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr,
    az_bo_t *out_bo, az_surface_desc_t *out_desc);
/* Lease one DPU scanout slot through HakiosGPU selector 0x7e; publish its tag only after submit. */
int az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen);
void az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo);

/* 原生 A740 PM4 命令录制与提交（az_cmd_submit 突破 14 槽限制，直通内核 8192 BO 上限） */
int az_cmd_begin(az_gpu_t *gpu, uint32_t reserve_dw, uint32_t *out_start_dw);
void az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw);
void az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw);
void az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *dwords, uint32_t count);
void az_cmd_emit_reg1(az_gpu_t *gpu, uint32_t reg, uint32_t val);
void az_cmd_emit_reg_seq(az_gpu_t *gpu, uint32_t base_reg, const uint32_t *vals, uint32_t count);
void az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t opcode, uint32_t payload_dwords);
void az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev);
void az_cmd_put_memcpy(az_gpu_t *gpu, uint64_t src_iova, uint64_t dst_iova, uint32_t dwords, bool flush_cache);
void az_cmd_put_mem_write32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t value);
void az_cmd_put_flush_and_idle(az_gpu_t *gpu);
#ifndef AZ_MSM_SUBMIT_BO_READ
#define AZ_MSM_SUBMIT_BO_READ   0x0001u
#define AZ_MSM_SUBMIT_BO_WRITE  0x0002u
#endif

int az_cmd_submit(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles, uint32_t bo_count, uint32_t *out_fence);
int az_cmd_submit_with_flags(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles,
    const uint32_t *bo_flags, uint32_t bo_count, uint32_t *out_fence);
int az_gpu_wait_fence(az_gpu_t *gpu, uint32_t fence, uint32_t timeout_ms);
uint32_t az_gpu_query_completed_fence(az_gpu_t *gpu);
bool az_gpu_is_fence_done(az_gpu_t *gpu, uint32_t fence);

/* 高频 Blit 原生硬件直通（零 Shader 编译、零 Vulkan/m2v 翻译层；满足 64B 对齐自动走 A740 R2D 并行引擎，否则回退 CP_MEMCPY） */
int az_gpu_blit_copy_async(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off,
    const az_bo_t *dst, uint64_t dst_off, uint64_t bytes, uint32_t *out_fence);
int az_gpu_blit_copy_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off,
    const az_bo_t *dst, uint64_t dst_off, uint64_t bytes, uint32_t timeout_ms);
int az_gpu_blit_fill32_sync(az_gpu_t *gpu, const az_bo_t *dst, uint64_t dst_off,
    uint64_t bytes, uint32_t pattern32, uint32_t timeout_ms);

/* Adreno 740 R2D 原生 2D 并行硬件引擎直通（支持任意 stride / pitch 矩形直拷、硬件 90/180/270 旋转与 32-bit 填充） */
enum {
	AZ_R2D_ROTATE_0     = 0u,
	AZ_R2D_ROTATE_90    = 1u,
	AZ_R2D_ROTATE_180   = 2u,
	AZ_R2D_ROTATE_270   = 3u,
	AZ_R2D_ROTATE_HFLIP = 4u,
	AZ_R2D_ROTATE_VFLIP = 5u,
};

int az_gpu_r2d_copy2d_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off, uint32_t src_pitch,
    const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t timeout_ms);
int az_gpu_r2d_copy2d_rot_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off, uint32_t src_pitch,
    const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t rotation, uint32_t timeout_ms);
int az_gpu_r2d_fill2d32_sync(az_gpu_t *gpu, const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t pattern32, uint32_t timeout_ms);

/* M3/M5 增强异步 R2D 命令录制原语（只写入当前命令流，不立即 submit；供 az_metal_backend 批处理提交） */
void az_r2d_record_preamble(az_gpu_t *gpu);
void az_r2d_record_copy_rect(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb);
void az_r2d_record_copy_rect_rot(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb,
    uint32_t rotation);
void az_r2d_record_copy_rect_msaa(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb,
    uint32_t src_samples, bool is_ds);
void az_r2d_record_fill_rect32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t width_px, uint32_t height_px, uint32_t pattern32,
    uint32_t fmt6, uint32_t swap, bool srgb);
void az_r2d_record_fill_raw_bpp(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t width_px, uint32_t height_px,
    const uint32_t raw_dw[4], uint32_t bpp_bytes, uint32_t write_mask);
void az_r2d_record_flush(az_gpu_t *gpu);

#ifdef __cplusplus
}
#endif

#endif /* AZ_METAL_CORE_H */
