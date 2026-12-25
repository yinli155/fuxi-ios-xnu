/*
 * AdrenoZero-Metal A740 纹理/采样器/UBO/清屏 硬件描述符打包头文件 (az_a740_desc.h)
 * 100% 洁净室 MIT 纯 C 实现。
 */
#ifndef AZ_A740_DESC_H
#define AZ_A740_DESC_H

#include "../az_metal_frontend/az_metal_api.h"
#include "az_a740_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AZ_MAX_MIP_LEVELS 16u

typedef struct az_fmt_info {
	uint32_t mtl_fmt;
	uint8_t  hw_fmt;        /* enum az_hw_fmt */
	uint8_t  hw_swap;       /* enum az_hw_swap */
	uint8_t  block_bytes;   /* 普通格式为每像素字节数；压缩格式为单块字节数 */
	uint8_t  block_w;
	uint8_t  block_h;
	uint8_t  is_srgb;
	uint8_t  is_depth;
	uint8_t  is_stencil;
	uint8_t  is_float;
	uint8_t  is_sint;
	uint8_t  is_uint;
	uint8_t  is_snorm;
	uint8_t  is_compressed;
	uint8_t  supported;
	uint8_t  has_alpha;     /* 0 = 无 Alpha 通道（TPL1 采样强制 SWIZ_W = ONE） */
	uint8_t  pvrtc_bpp;     /* 0 = 非 PVRTC；2/4 = PVRTC 2bpp/4bpp（CPU 软解入 RGBA8 后备存储） */
} az_fmt_info_t;

typedef struct az_tex_mip_layout {
	uint64_t offset;
	uint32_t width;
	uint32_t height;
	uint32_t depth;
	uint32_t row_bytes;
	uint64_t slice_bytes;
	uint64_t total_bytes;
} az_tex_mip_layout_t;

typedef struct az_tex_layout {
	az_fmt_info_t       fmt;
	az_tex_mip_layout_t mips[AZ_MAX_MIP_LEVELS];
	uint32_t            mip_count;
	uint32_t            array_layers;
	uint64_t            layer_stride;
	uint64_t            total_size;
	/* Depth32Float_Stencil8 (260) 等双平面格式的独立 S8_UINT 模板平面 */
	bool                has_separate_stencil;
	uint64_t            stencil_offset;
	uint32_t            stencil_row_bytes;
	uint64_t            stencil_slice_bytes;
} az_tex_layout_t;

static inline uint64_t
az_a740_tex_slice_stride(const az_tex_layout_t *layout, uint32_t mip_lvl, bool is_3d)
{
	if (layout == NULL) return 0ULL;
	if (!is_3d && layout->layer_stride > 0ULL) {
		return layout->layer_stride;
	}
	return (mip_lvl < layout->mip_count) ? layout->mips[mip_lvl].slice_bytes : 0ULL;
}

/* 查询 Apple MTLPixelFormat -> A740 硬件格式元数据 */
const az_fmt_info_t *az_a740_lookup_format(uint32_t mtl_pixel_format);

/* PVRTC1 (2bpp / 4bpp) 单级字节大小与 CPU 软解至线性 RGBA8 像素缓冲 */
uint64_t az_pvrtc_level_bytes(uint32_t width, uint32_t height, uint32_t bpp);
void az_pvrtc_decode_rgba8(const uint8_t *src, uint32_t width, uint32_t height,
    uint32_t bpp, bool opaque_rgb, uint8_t *dst_rgba, uint32_t dst_row_bytes);

/* 计算线性 64B 对齐的纹理各级 Mip 布局 */
int az_a740_calc_tex_layout(const az_tex_desc_t *desc, az_tex_layout_t *out_layout);

/* 按指定 row_bytes (如 IOSurface / Buffer-backed 纹理) 计算单一 Mip 布局 */
int az_a740_calc_external_layout(const az_tex_desc_t *desc, uint32_t forced_row_bytes, az_tex_layout_t *out_layout);

/* 打包 A740 16-dword 纹理视图描述符 (TEX_MEMOBJ_0..15) */
void az_a740_pack_tex_desc(uint32_t out_dw[16], const az_tex_desc_t *desc,
    const az_tex_layout_t *layout, uint64_t iova_base,
    uint32_t base_level, uint32_t level_count,
    uint32_t base_slice, uint32_t slice_count,
    bool has_swizzle, const uint8_t swizzle_rgba[4]);

/* 打包 A740 片上 GMEM 原生 framebuffer_fetch (fb_read) 描述符 (TILE6_2 + SWAP=WZYX) */
void az_a740_pack_gmem_fb_read_desc(uint32_t out_dw[16], const az_fmt_info_t *fmt,
    uint32_t fb_w, uint32_t fb_h, uint32_t tile_w, uint32_t samples, uint64_t gmem_addr);

/* 打包 A740 Sysmem framebuffer_fetch (fb_read) 单层 2D 描述符（精确对齐 att level/slice） */
void az_a740_pack_sysmem_fb_read_desc(uint32_t out_dw[16], const az_tex_desc_t *desc,
    const az_tex_layout_t *layout, uint64_t iova_base,
    uint32_t att_level, uint32_t att_slice);

/* 打包 A740 16-dword 缓冲视图/UAV 描述符 (A6XX_TEX_BUFFER) */
void az_a740_pack_buf_desc(uint32_t out_dw[16], uint32_t mtl_pixel_format,
    uint64_t iova, uint64_t byte_size);

/* 打包 A740 4-dword 采样器描述符 (TEX_SAMP_0..3) */
void az_a740_pack_samp_desc(uint32_t out_dw[4], const az_samp_desc_t *desc,
    float override_lod_min, float override_lod_max, bool override_lod);

/* 打包 A740 2-dword UBO 描述符 (UBO_0..1) */
void az_a740_pack_ubo_desc(uint32_t out_dw[2], uint64_t iova, uint64_t byte_size);

/* 将 Metal double[4] 清屏颜色按像素格式打包为 32-bit R2D pattern（适用于 <=32bpp 规则格式） */
bool az_a740_pack_clear_pattern32(const az_fmt_info_t *fmt, const double rgba[4], uint32_t *out_pattern32);

/* 将 Metal double[4] 清屏颜色按小端原生像素字节打包为 1/2/4/8/16B RAW R2D 填色载荷 */
bool az_a740_pack_clear_raw_bytes(const az_fmt_info_t *fmt, const double rgba[4],
    uint32_t out_dw[4], uint32_t *out_bpp);

/* 返回格式用于 MRT/RB 目的地的硬件 fmt（例如 10_10_10_2_UNORM -> 10_10_10_2_UNORM_DST） */
uint8_t az_a740_mrt_hw_fmt(const az_fmt_info_t *fmt);

/* 打包 RB_BLIT_CLEAR_COLOR_DW0..DW3（适用于 GMEM BLIT_EVENT_CLEAR，支持 8/16/32/64/128bpp） */
void az_a740_pack_clear_color_dw4(const az_fmt_info_t *fmt, const double rgba[4], uint32_t out_dw[4]);

#ifdef __cplusplus
}
#endif

#endif /* AZ_A740_DESC_H */
