/*
 * AdrenoZero-Metal A740 纹理/采样器/UBO/格式映射表洁净室实现 (az_a740_desc.c)
 */
#include "az_a740_desc.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#define F_INIT(mtl, hw, sw, bb, bw, bh, srgb, dep, stn, flt, si, ui, sn, cmp, alp) \
	{ (mtl), (uint8_t)(hw), (uint8_t)(sw), (bb), (bw), (bh), \
	  (srgb), (dep), (stn), (flt), (si), (ui), (sn), (cmp), 1u, (alp), 0u }

#define F_PVRTC(mtl, srgb, alp, bpp) \
	{ (mtl), (uint8_t)AZ_FMT6_8_8_8_8_UNORM, (uint8_t)AZ_SWAP_WZYX, 4u, 1u, 1u, \
	  (srgb), 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, (alp), (bpp) }

static const az_fmt_info_t g_a740_fmt_table[] = {
	/* 8-bit 规则格式 */
	F_INIT(AZ_MTL_FMT_A8_UNORM,         AZ_FMT6_A8_UNORM,      AZ_SWAP_WZYX, 1,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_R8_UNORM,         AZ_FMT6_8_UNORM,       AZ_SWAP_WZYX, 1,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_R8_UNORM_SRGB,    AZ_FMT6_8_UNORM,       AZ_SWAP_WZYX, 1,1,1, 1,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_R8_SNORM,         AZ_FMT6_8_SNORM,       AZ_SWAP_WZYX, 1,1,1, 0,0,0,0,0,0,1,0, 0),
	F_INIT(AZ_MTL_FMT_R8_UINT,          AZ_FMT6_8_UINT,        AZ_SWAP_WZYX, 1,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_R8_SINT,          AZ_FMT6_8_SINT,        AZ_SWAP_WZYX, 1,1,1, 0,0,0,0,1,0,0,0, 0),

	/* 16-bit 规则格式 */
	F_INIT(AZ_MTL_FMT_R16_UNORM,        AZ_FMT6_16_UNORM,      AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_R16_SNORM,        AZ_FMT6_16_SNORM,      AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,0,1,0, 0),
	F_INIT(AZ_MTL_FMT_R16_UINT,         AZ_FMT6_16_UINT,       AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_R16_SINT,         AZ_FMT6_16_SINT,       AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,1,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_R16_FLOAT,        AZ_FMT6_16_FLOAT,      AZ_SWAP_WZYX, 2,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG8_UNORM,        AZ_FMT6_8_8_UNORM,     AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG8_UNORM_SRGB,   AZ_FMT6_8_8_UNORM,     AZ_SWAP_WZYX, 2,1,1, 1,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG8_SNORM,        AZ_FMT6_8_8_SNORM,     AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,0,1,0, 0),
	F_INIT(AZ_MTL_FMT_RG8_UINT,         AZ_FMT6_8_8_UINT,      AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG8_SINT,         AZ_FMT6_8_8_SINT,      AZ_SWAP_WZYX, 2,1,1, 0,0,0,0,1,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_B5G6R5_UNORM,     AZ_FMT6_5_6_5_UNORM,   AZ_SWAP_WXYZ, 2,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_A1BGR5_UNORM,     AZ_FMT6_1_5_5_5_UNORM, AZ_SWAP_WXYZ, 2,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_ABGR4_UNORM,      AZ_FMT6_4_4_4_4_UNORM, AZ_SWAP_WXYZ, 2,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_BGR5A1_UNORM,     AZ_FMT6_5_5_5_1_UNORM, AZ_SWAP_WXYZ, 2,1,1, 0,0,0,0,0,0,0,0, 1),

	/* 32-bit 规则格式（关键：RGBA8 使用 WZYX=0，BGRA8 使用 WXYZ=1） */
	F_INIT(AZ_MTL_FMT_R32_UINT,         AZ_FMT6_32_UINT,          AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_R32_SINT,         AZ_FMT6_32_SINT,          AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,1,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_R32_FLOAT,        AZ_FMT6_32_FLOAT,         AZ_SWAP_WZYX, 4,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG16_UNORM,       AZ_FMT6_16_16_UNORM,      AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG16_SNORM,       AZ_FMT6_16_16_SNORM,      AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,0,1,0, 0),
	F_INIT(AZ_MTL_FMT_RG16_UINT,        AZ_FMT6_16_16_UINT,       AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG16_SINT,        AZ_FMT6_16_16_SINT,       AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,1,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG16_FLOAT,       AZ_FMT6_16_16_FLOAT,      AZ_SWAP_WZYX, 4,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RGBA8_UNORM,      AZ_FMT6_8_8_8_8_UNORM,    AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA8_UNORM_SRGB, AZ_FMT6_8_8_8_8_UNORM,    AZ_SWAP_WZYX, 4,1,1, 1,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA8_SNORM,      AZ_FMT6_8_8_8_8_SNORM,    AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,0,1,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA8_UINT,       AZ_FMT6_8_8_8_8_UINT,     AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,1,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA8_SINT,       AZ_FMT6_8_8_8_8_SINT,     AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,1,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_BGRA8_UNORM,      AZ_FMT6_8_8_8_8_UNORM,    AZ_SWAP_WXYZ, 4,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_BGRA8_UNORM_SRGB, AZ_FMT6_8_8_8_8_UNORM,    AZ_SWAP_WXYZ, 4,1,1, 1,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGB10A2_UNORM,    AZ_FMT6_10_10_10_2_UNORM, AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGB10A2_UINT,     AZ_FMT6_10_10_10_2_UINT,  AZ_SWAP_WZYX, 4,1,1, 0,0,0,0,0,1,0,0, 1),
	F_INIT(AZ_MTL_FMT_RG11B10_FLOAT,    AZ_FMT6_11_11_10_FLOAT,   AZ_SWAP_WZYX, 4,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RGB9E5_FLOAT,     AZ_FMT6_9_9_9_E5_FLOAT,   AZ_SWAP_WZYX, 4,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_BGR10A2_UNORM,    AZ_FMT6_10_10_10_2_UNORM, AZ_SWAP_WXYZ, 4,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_BGR10_XR,         AZ_FMT6_10_10_10_2_UNORM, AZ_SWAP_WXYZ, 4,1,1, 0,0,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_BGR10_XR_SRGB,    AZ_FMT6_10_10_10_2_UNORM, AZ_SWAP_WXYZ, 4,1,1, 1,0,0,0,0,0,0,0, 0),
	/* 注: Metal BGRA10_XR(552)/BGRA10_XR_SRGB(553) 为 64-bit (8B/px) 扩展格式，A740 无原生硬件格式且已禁 supportsExtendedXR10Formats，不误映射为 4B */

	/* 64-bit 规则格式 */
	F_INIT(AZ_MTL_FMT_RG32_UINT,        AZ_FMT6_32_32_UINT,       AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG32_SINT,        AZ_FMT6_32_32_SINT,       AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,1,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RG32_FLOAT,       AZ_FMT6_32_32_FLOAT,      AZ_SWAP_WZYX, 8,1,1, 0,0,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_RGBA16_UNORM,     AZ_FMT6_16_16_16_16_UNORM,AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,0,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA16_SNORM,     AZ_FMT6_16_16_16_16_SNORM,AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,0,0,1,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA16_UINT,      AZ_FMT6_16_16_16_16_UINT, AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,0,1,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA16_SINT,      AZ_FMT6_16_16_16_16_SINT, AZ_SWAP_WZYX, 8,1,1, 0,0,0,0,1,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA16_FLOAT,     AZ_FMT6_16_16_16_16_FLOAT,AZ_SWAP_WZYX, 8,1,1, 0,0,0,1,0,0,0,0, 1),

	/* 128-bit 规则格式 */
	F_INIT(AZ_MTL_FMT_RGBA32_UINT,      AZ_FMT6_32_32_32_32_UINT, AZ_SWAP_WZYX, 16,1,1, 0,0,0,0,0,1,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA32_SINT,      AZ_FMT6_32_32_32_32_SINT, AZ_SWAP_WZYX, 16,1,1, 0,0,0,0,1,0,0,0, 1),
	F_INIT(AZ_MTL_FMT_RGBA32_FLOAT,     AZ_FMT6_32_32_32_32_FLOAT,AZ_SWAP_WZYX, 16,1,1, 0,0,0,1,0,0,0,0, 1),

	/* PVRTC1 压缩格式（160..167：后备 RGBA8[_sRGB] 存储，上传时 CPU 软解，r698 根治 smoba fmt=166 报错） */
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGB_2BPP,       0, 0, 2u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGB_2BPP_SRGB,  1, 0, 2u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGB_4BPP,       0, 0, 4u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGB_4BPP_SRGB,  1, 0, 4u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGBA_2BPP,      0, 1, 2u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGBA_2BPP_SRGB, 1, 1, 2u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGBA_4BPP,      0, 1, 4u),
	F_PVRTC(AZ_MTL_FMT_PVRTC_RGBA_4BPP_SRGB, 1, 1, 4u),

	/* ETC2 / EAC 压缩格式（A740 硬件原生支持 10 种，对齐 Mesa 26 a6xx_enums.xml） */
	F_INIT(AZ_MTL_FMT_EAC_R11_UNORM,    AZ_FMT6_ETC2_R11_UNORM,  AZ_SWAP_WZYX,  8, 4, 4, 0,0,0,0,0,0,0,1, 0),
	F_INIT(AZ_MTL_FMT_EAC_R11_SNORM,    AZ_FMT6_ETC2_R11_SNORM,  AZ_SWAP_WZYX,  8, 4, 4, 0,0,0,0,0,0,1,1, 0),
	F_INIT(AZ_MTL_FMT_EAC_RG11_UNORM,   AZ_FMT6_ETC2_RG11_UNORM, AZ_SWAP_WZYX, 16, 4, 4, 0,0,0,0,0,0,0,1, 0),
	F_INIT(AZ_MTL_FMT_EAC_RG11_SNORM,   AZ_FMT6_ETC2_RG11_SNORM, AZ_SWAP_WZYX, 16, 4, 4, 0,0,0,0,0,0,1,1, 0),
	F_INIT(AZ_MTL_FMT_EAC_RGBA8,        AZ_FMT6_ETC2_RGBA8,      AZ_SWAP_WZYX, 16, 4, 4, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_EAC_RGBA8_SRGB,   AZ_FMT6_ETC2_RGBA8,      AZ_SWAP_WZYX, 16, 4, 4, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ETC2_RGB8,        AZ_FMT6_ETC2_RGB8,       AZ_SWAP_WZYX,  8, 4, 4, 0,0,0,0,0,0,0,1, 0),
	F_INIT(AZ_MTL_FMT_ETC2_RGB8_SRGB,   AZ_FMT6_ETC2_RGB8,       AZ_SWAP_WZYX,  8, 4, 4, 1,0,0,0,0,0,0,1, 0),
	F_INIT(AZ_MTL_FMT_ETC2_RGB8A1,      AZ_FMT6_ETC2_RGB8A1,     AZ_SWAP_WZYX,  8, 4, 4, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ETC2_RGB8A1_SRGB, AZ_FMT6_ETC2_RGB8A1,     AZ_SWAP_WZYX,  8, 4, 4, 1,0,0,0,0,0,0,1, 1),

	/* ASTC 压缩格式（sRGB / LDR / HDR，A740 统一硬件 ASTC 解码器） */
	F_INIT(AZ_MTL_FMT_ASTC_4x4_SRGB,    AZ_FMT6_ASTC_4x4,   AZ_SWAP_WZYX, 16, 4, 4, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x4_SRGB,    AZ_FMT6_ASTC_5x4,   AZ_SWAP_WZYX, 16, 5, 4, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x5_SRGB,    AZ_FMT6_ASTC_5x5,   AZ_SWAP_WZYX, 16, 5, 5, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x5_SRGB,    AZ_FMT6_ASTC_6x5,   AZ_SWAP_WZYX, 16, 6, 5, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x6_SRGB,    AZ_FMT6_ASTC_6x6,   AZ_SWAP_WZYX, 16, 6, 6, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x5_SRGB,    AZ_FMT6_ASTC_8x5,   AZ_SWAP_WZYX, 16, 8, 5, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x6_SRGB,    AZ_FMT6_ASTC_8x6,   AZ_SWAP_WZYX, 16, 8, 6, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x8_SRGB,    AZ_FMT6_ASTC_8x8,   AZ_SWAP_WZYX, 16, 8, 8, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x5_SRGB,   AZ_FMT6_ASTC_10x5,  AZ_SWAP_WZYX, 16,10, 5, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x6_SRGB,   AZ_FMT6_ASTC_10x6,  AZ_SWAP_WZYX, 16,10, 6, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x8_SRGB,   AZ_FMT6_ASTC_10x8,  AZ_SWAP_WZYX, 16,10, 8, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x10_SRGB,  AZ_FMT6_ASTC_10x10, AZ_SWAP_WZYX, 16,10,10, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x10_SRGB,  AZ_FMT6_ASTC_12x10, AZ_SWAP_WZYX, 16,12,10, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x12_SRGB,  AZ_FMT6_ASTC_12x12, AZ_SWAP_WZYX, 16,12,12, 1,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_4x4_LDR,     AZ_FMT6_ASTC_4x4,   AZ_SWAP_WZYX, 16, 4, 4, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x4_LDR,     AZ_FMT6_ASTC_5x4,   AZ_SWAP_WZYX, 16, 5, 4, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x5_LDR,     AZ_FMT6_ASTC_5x5,   AZ_SWAP_WZYX, 16, 5, 5, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x5_LDR,     AZ_FMT6_ASTC_6x5,   AZ_SWAP_WZYX, 16, 6, 5, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x6_LDR,     AZ_FMT6_ASTC_6x6,   AZ_SWAP_WZYX, 16, 6, 6, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x5_LDR,     AZ_FMT6_ASTC_8x5,   AZ_SWAP_WZYX, 16, 8, 5, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x6_LDR,     AZ_FMT6_ASTC_8x6,   AZ_SWAP_WZYX, 16, 8, 6, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x8_LDR,     AZ_FMT6_ASTC_8x8,   AZ_SWAP_WZYX, 16, 8, 8, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x5_LDR,    AZ_FMT6_ASTC_10x5,  AZ_SWAP_WZYX, 16,10, 5, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x6_LDR,    AZ_FMT6_ASTC_10x6,  AZ_SWAP_WZYX, 16,10, 6, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x8_LDR,    AZ_FMT6_ASTC_10x8,  AZ_SWAP_WZYX, 16,10, 8, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x10_LDR,   AZ_FMT6_ASTC_10x10, AZ_SWAP_WZYX, 16,10,10, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x10_LDR,   AZ_FMT6_ASTC_12x10, AZ_SWAP_WZYX, 16,12,10, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x12_LDR,   AZ_FMT6_ASTC_12x12, AZ_SWAP_WZYX, 16,12,12, 0,0,0,0,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_4x4_HDR,     AZ_FMT6_ASTC_4x4,   AZ_SWAP_WZYX, 16, 4, 4, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x4_HDR,     AZ_FMT6_ASTC_5x4,   AZ_SWAP_WZYX, 16, 5, 4, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_5x5_HDR,     AZ_FMT6_ASTC_5x5,   AZ_SWAP_WZYX, 16, 5, 5, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x5_HDR,     AZ_FMT6_ASTC_6x5,   AZ_SWAP_WZYX, 16, 6, 5, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_6x6_HDR,     AZ_FMT6_ASTC_6x6,   AZ_SWAP_WZYX, 16, 6, 6, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x5_HDR,     AZ_FMT6_ASTC_8x5,   AZ_SWAP_WZYX, 16, 8, 5, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x6_HDR,     AZ_FMT6_ASTC_8x6,   AZ_SWAP_WZYX, 16, 8, 6, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_8x8_HDR,     AZ_FMT6_ASTC_8x8,   AZ_SWAP_WZYX, 16, 8, 8, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x5_HDR,    AZ_FMT6_ASTC_10x5,  AZ_SWAP_WZYX, 16,10, 5, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x6_HDR,    AZ_FMT6_ASTC_10x6,  AZ_SWAP_WZYX, 16,10, 6, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x8_HDR,    AZ_FMT6_ASTC_10x8,  AZ_SWAP_WZYX, 16,10, 8, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_10x10_HDR,   AZ_FMT6_ASTC_10x10, AZ_SWAP_WZYX, 16,10,10, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x10_HDR,   AZ_FMT6_ASTC_12x10, AZ_SWAP_WZYX, 16,12,10, 0,0,0,1,0,0,0,1, 1),
	F_INIT(AZ_MTL_FMT_ASTC_12x12_HDR,   AZ_FMT6_ASTC_12x12, AZ_SWAP_WZYX, 16,12,12, 0,0,0,1,0,0,0,1, 1),

	/* Depth / Stencil 格式 */
	F_INIT(AZ_MTL_FMT_DEPTH16_UNORM,    AZ_FMT6_16_UNORM,          AZ_SWAP_WZYX, 2,1,1, 0,1,0,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_DEPTH32_FLOAT,    AZ_FMT6_32_FLOAT,          AZ_SWAP_WZYX, 4,1,1, 0,1,0,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_STENCIL8,         AZ_FMT6_8_UINT,            AZ_SWAP_WZYX, 1,1,1, 0,0,1,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_DEPTH24_STENCIL8, AZ_FMT6_Z24_UNORM_S8_UINT, AZ_SWAP_WZYX, 4,1,1, 0,1,1,0,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_DEPTH32F_STENCIL8,AZ_FMT6_32_FLOAT,          AZ_SWAP_WZYX, 4,1,1, 0,1,1,1,0,0,0,0, 0),
	F_INIT(AZ_MTL_FMT_X32_STENCIL8,     AZ_FMT6_8_UINT,            AZ_SWAP_WZYX, 4,1,1, 0,0,1,0,0,1,0,0, 0),
	F_INIT(AZ_MTL_FMT_X24_STENCIL8,     AZ_FMT6_8_UINT,            AZ_SWAP_WZYX, 4,1,1, 0,0,1,0,0,1,0,0, 0),
};

static const az_fmt_info_t g_fmt_invalid = { 0 };

static inline uint32_t
az_align_u32(uint32_t v, uint32_t a)
{
	return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint64_t
az_align_u64(uint64_t v, uint64_t a)
{
	return (v + (a - 1ULL)) & ~(a - 1ULL);
}

const az_fmt_info_t *
az_a740_lookup_format(uint32_t mtl_pixel_format)
{
	const size_t n = sizeof(g_a740_fmt_table) / sizeof(g_a740_fmt_table[0]);
	for (size_t i = 0; i < n; i++) {
		if (g_a740_fmt_table[i].mtl_fmt == mtl_pixel_format) {
			return &g_a740_fmt_table[i];
		}
	}
	return &g_fmt_invalid;
}

/* ---- PVRTC1 (2bpp / 4bpp) 纯 C11 洁净室软解器 ---- */
uint64_t
az_pvrtc_level_bytes(uint32_t width, uint32_t height, uint32_t bpp)
{
	const uint32_t bw = (bpp == 2u) ? 8u : 4u;
	const uint32_t bh = 4u;
	uint32_t wb = (width > 0u) ? ((width + bw - 1u) / bw) : 1u;
	uint32_t hb = (height > 0u) ? ((height + bh - 1u) / bh) : 1u;
	if (wb < 2u) wb = 2u;
	if (hb < 2u) hb = 2u;
	return (uint64_t)wb * (uint64_t)hb * 8ULL;
}

static inline uint32_t
az_pvrtc_twiddle(uint32_t x, uint32_t y, uint32_t wb, uint32_t hb)
{
	const uint32_t min_dim = (wb < hb) ? wb : hb;
	uint32_t idx = 0u;
	uint32_t shift = 0u;
	for (uint32_t bit = 1u; bit < min_dim; bit <<= 1) {
		if ((y & bit) != 0u) idx |= (1u << shift);
		shift++;
		if ((x & bit) != 0u) idx |= (1u << shift);
		shift++;
	}
	const uint32_t rest = ((wb > hb) ? x : y) >> (shift / 2u);
	const uint32_t out = idx | (rest << shift);
	const uint32_t total = wb * hb;
	return (out < total) ? out : (out % total);
}

static inline uint32_t
az_pvrtc_word(const uint8_t *src, uint32_t bx, uint32_t by, uint32_t wb, uint32_t hb, uint32_t half)
{
	const uint32_t bi = az_pvrtc_twiddle(bx % wb, by % hb, wb, hb);
	const uint8_t *p = src + (uint64_t)bi * 8ULL + (uint64_t)half * 4ULL;
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
az_pvrtc_decode_endpoints8(uint32_t col, uint32_t a8[4], uint32_t b8[4])
{
	uint32_t ar, ag, ab, aa;
	if ((col & 0x8000u) != 0u) {
		ar = (col >> 10) & 0x1fu;
		ag = (col >> 5) & 0x1fu;
		ab = (col & 0x1eu) | ((col & 0x1eu) >> 4);
		aa = 0xfu;
	} else {
		ar = ((col >> 7) & 0x1eu) | ((col >> 11) & 0x1u);
		ag = ((col >> 3) & 0x1eu) | ((col >> 7) & 0x1u);
		ab = ((col << 1) & 0x1cu) | ((col >> 2) & 0x3u);
		aa = (col >> 11) & 0xeu;
	}
	a8[0] = (ar << 3) | (ar >> 2);
	a8[1] = (ag << 3) | (ag >> 2);
	a8[2] = (ab << 3) | (ab >> 2);
	a8[3] = (aa << 4) | aa;

	uint32_t br, bg, bb, ba;
	if ((col & 0x80000000u) != 0u) {
		br = (col >> 26) & 0x1fu;
		bg = (col >> 21) & 0x1fu;
		bb = (col >> 16) & 0x1fu;
		ba = 0xfu;
	} else {
		br = ((col >> 23) & 0x1eu) | ((col >> 27) & 0x1u);
		bg = ((col >> 19) & 0x1eu) | ((col >> 23) & 0x1u);
		bb = ((col >> 15) & 0x1eu) | ((col >> 19) & 0x1u);
		ba = (col >> 27) & 0xeu;
	}
	b8[0] = (br << 3) | (br >> 2);
	b8[1] = (bg << 3) | (bg >> 2);
	b8[2] = (bb << 3) | (bb >> 2);
	b8[3] = (ba << 4) | ba;
}

static inline uint32_t
az_pvrtc_2bpp_mod_at(const uint8_t *src, uint32_t x, uint32_t y, uint32_t w_wrap, uint32_t h_wrap,
    uint32_t wb, uint32_t hb)
{
	const uint32_t tx = x % w_wrap;
	const uint32_t ty = y % h_wrap;
	const uint32_t bx = tx / 8u;
	const uint32_t by = ty / 4u;
	const uint32_t lx = tx & 7u;
	const uint32_t ly = ty & 3u;
	const uint32_t mod = az_pvrtc_word(src, bx, by, wb, hb, 0u);
	const uint32_t col = az_pvrtc_word(src, bx, by, wb, hb, 1u);
	const uint32_t bit_idx = ly * 8u + lx;
	if ((col & 1u) == 0u) {
		return ((mod >> bit_idx) & 1u) ? 8u : 0u;
	}
	/* 2bpp mode 1: 偶像素直接编码 2-bit 调制值 (0, 3, 5, 8) */
	if (((lx ^ ly) & 1u) == 0u) {
		static const uint32_t k_m4[4] = { 0u, 3u, 5u, 8u };
		if (lx == 0u && ly == 0u) {
			return ((mod & 2u) != 0u) ? 8u : 0u;
		}
		if (lx == 4u && ly == 2u) {
			return ((mod & (1u << 21)) != 0u) ? 8u : 0u;
		}
		return k_m4[(mod >> (bit_idx & ~1u)) & 3u];
	}
	return 4u;
}

void
az_pvrtc_decode_rgba8(const uint8_t *src, uint32_t width, uint32_t height,
    uint32_t bpp, bool opaque_rgb, uint8_t *dst_rgba, uint32_t dst_row_bytes)
{
	if (src == NULL || dst_rgba == NULL || width == 0u || height == 0u || (bpp != 2u && bpp != 4u)) {
		return;
	}
	const uint32_t bw = (bpp == 2u) ? 8u : 4u;
	const uint32_t bh = 4u;
	uint32_t wb = (width + bw - 1u) / bw;
	uint32_t hb = (height + bh - 1u) / bh;
	if (wb < 2u) wb = 2u;
	if (hb < 2u) hb = 2u;
	const uint32_t w_wrap = wb * bw;
	const uint32_t h_wrap = hb * bh;
	const uint32_t weight_total = bw * bh; /* 16 (4bpp) or 32 (2bpp) */
	const uint32_t denom = weight_total * 8u;
	const uint32_t half_round = denom >> 1;

	for (uint32_t y = 0u; y < height; y++) {
		uint8_t *row_out = dst_rgba + (uint64_t)y * (uint64_t)dst_row_bytes;
		const int py = (int)y - (int)(bh / 2u);
		const int by0 = (py >= 0) ? (py / (int)bh) : ((py - (int)bh + 1) / (int)bh);
		const uint32_t wy = (uint32_t)(py - by0 * (int)bh);
		const uint32_t qy0 = (uint32_t)(((by0 % (int)hb) + (int)hb) % (int)hb);
		const uint32_t qy1 = (qy0 + 1u) % hb;
		const uint32_t oy = y / bh;
		const uint32_t ly = y % bh;

		for (uint32_t x = 0u; x < width; x++) {
			const int px = (int)x - (int)(bw / 2u);
			const int bx0 = (px >= 0) ? (px / (int)bw) : ((px - (int)bw + 1) / (int)bw);
			const uint32_t wx = (uint32_t)(px - bx0 * (int)bw);
			const uint32_t qx0 = (uint32_t)(((bx0 % (int)wb) + (int)wb) % (int)wb);
			const uint32_t qx1 = (qx0 + 1u) % wb;

			const uint32_t w00 = (bw - wx) * (bh - wy);
			const uint32_t w10 = wx * (bh - wy);
			const uint32_t w01 = (bw - wx) * wy;
			const uint32_t w11 = wx * wy;
			const uint32_t qx[4] = { qx0, qx1, qx0, qx1 };
			const uint32_t qy[4] = { qy0, qy0, qy1, qy1 };
			const uint32_t wg[4] = { w00, w10, w01, w11 };

			uint32_t sum_a[4] = { 0u, 0u, 0u, 0u };
			uint32_t sum_b[4] = { 0u, 0u, 0u, 0u };
			for (uint32_t k = 0u; k < 4u; k++) {
				if (wg[k] == 0u) continue;
				uint32_t ea[4], eb[4];
				az_pvrtc_decode_endpoints8(az_pvrtc_word(src, qx[k], qy[k], wb, hb, 1u), ea, eb);
				for (uint32_t c = 0u; c < 4u; c++) {
					sum_a[c] += wg[k] * ea[c];
					sum_b[c] += wg[k] * eb[c];
				}
			}

			const uint32_t ox = x / bw;
			const uint32_t lx = x % bw;
			const uint32_t mod = az_pvrtc_word(src, ox, oy, wb, hb, 0u);
			const uint32_t col = az_pvrtc_word(src, ox, oy, wb, hb, 1u);
			uint32_t m8 = 0u;
			bool punch = false;
			if (bpp == 2u) {
				if ((col & 1u) == 0u) {
					m8 = ((mod >> (ly * 8u + lx)) & 1u) ? 8u : 0u;
				} else if (((lx ^ ly) & 1u) == 0u) {
					m8 = az_pvrtc_2bpp_mod_at(src, x, y, w_wrap, h_wrap, wb, hb);
				} else {
					const bool horiz_only = (mod & 1u) != 0u;
					const bool vert_only = ((mod >> 20) & 1u) != 0u;
					const uint32_t ml = az_pvrtc_2bpp_mod_at(src, x + w_wrap - 1u, y, w_wrap, h_wrap, wb, hb);
					const uint32_t mr = az_pvrtc_2bpp_mod_at(src, x + 1u, y, w_wrap, h_wrap, wb, hb);
					const uint32_t mu = az_pvrtc_2bpp_mod_at(src, x, y + h_wrap - 1u, w_wrap, h_wrap, wb, hb);
					const uint32_t md = az_pvrtc_2bpp_mod_at(src, x, y + 1u, w_wrap, h_wrap, wb, hb);
					if (horiz_only) {
						m8 = (ml + mr + 1u) >> 1;
					} else if (vert_only) {
						m8 = (mu + md + 1u) >> 1;
					} else {
						m8 = (ml + mr + mu + md + 2u) >> 2;
					}
				}
			} else {
				const uint32_t idx = ly * 4u + lx;
				const uint32_t v = (mod >> (2u * idx)) & 3u;
				if ((col & 1u) != 0u) {
					if (v == 0u) m8 = 0u;
					else if (v == 3u) m8 = 8u;
					else {
						m8 = 4u;
						if (v == 2u) punch = true;
					}
				} else {
					static const uint32_t k_m4[4] = { 0u, 3u, 5u, 8u };
					m8 = k_m4[v];
				}
			}

			uint8_t *px_out = row_out + (uint64_t)x * 4ULL;
			for (uint32_t c = 0u; c < 3u; c++) {
				const uint32_t num = sum_a[c] * (8u - m8) + sum_b[c] * m8 + half_round;
				const uint32_t val = num / denom;
				px_out[c] = (uint8_t)(val > 255u ? 255u : val);
			}
			if (opaque_rgb) {
				px_out[3] = 255u;
			} else if (punch) {
				px_out[3] = 0u;
			} else {
				const uint32_t num = sum_a[3] * (8u - m8) + sum_b[3] * m8 + half_round;
				const uint32_t val = num / denom;
				px_out[3] = (uint8_t)(val > 255u ? 255u : val);
			}
		}
	}
}

static uint32_t
az_array_layers_from_desc(const az_tex_desc_t *desc)
{
	uint32_t layers = desc->array_length > 0u ? desc->array_length : 1u;
	if (desc->texture_type == AZ_MTL_TEX_CUBE) {
		return 6u;
	}
	if (desc->texture_type == AZ_MTL_TEX_CUBE_ARRAY) {
		return layers * 6u;
	}
	return layers;
}

int
az_a740_calc_tex_layout(const az_tex_desc_t *desc, az_tex_layout_t *out_layout)
{
	if (desc == NULL || out_layout == NULL || desc->width == 0u) {
		return -EINVAL;
	}
	const az_fmt_info_t *f = az_a740_lookup_format(desc->pixel_format);
	if (!f->supported) {
		return -ENOTSUP;
	}
	memset(out_layout, 0, sizeof(*out_layout));
	out_layout->fmt = *f;

	uint32_t mips = desc->mipmap_levels > 0u ? desc->mipmap_levels : 1u;
	if (mips > AZ_MAX_MIP_LEVELS) {
		mips = AZ_MAX_MIP_LEVELS;
	}
	const uint32_t layers = az_array_layers_from_desc(desc);
	const uint32_t samples = (desc->sample_count > 1u) ? desc->sample_count : 1u;
	const bool is_3d = (desc->texture_type == AZ_MTL_TEX_3D);
	out_layout->mip_count = mips;
	out_layout->array_layers = layers;

	uint32_t w = desc->width;
	uint32_t h = desc->height > 0u ? desc->height : 1u;
	uint32_t d = desc->depth > 0u ? desc->depth : 1u;
	const uint32_t bw0 = (w + f->block_w - 1u) / f->block_w;
	const uint32_t mip0_row = az_align_u32(bw0 * f->block_bytes * samples, AZ_HW_TEX_PITCH_ALIGN);
	uint64_t off = 0ULL;

	/* 对齐 Mesa fd6_layout：2D/Array 各 Mip 紧挨后整层 4K 对齐；3D 纹理每 Z-slice 4K 对齐并收敛到 min_3d_layer_size */
	uint64_t min_3d_layer_size = 0ULL;
	uint32_t prev_row_bytes = 0u;
	for (uint32_t i = 0; i < mips; i++) {
		const bool is_rt_pad = !is_3d && !f->is_compressed &&
		    (desc->usage == 0u || (desc->usage & 0x4u) != 0u) && (i == mips - 1u);
		const uint32_t bh = (h + f->block_h - 1u) / f->block_h;
		const uint32_t bh_alloc = (i == mips - 1u) ? az_align_u32(bh, 4u) : bh;
		const uint32_t p_down = (mip0_row >> i) > 0u ? (mip0_row >> i) : 1u;
		const uint32_t row_bytes = (i == 0u) ? mip0_row : az_align_u32(p_down, AZ_HW_TEX_PITCH_ALIGN);
		const uint64_t raw_slice = (uint64_t)row_bytes * (uint64_t)bh_alloc;
		/* 2D RenderTarget 末级 mip 已按 align_up(bh, 4) 分配尾部安全行，同步反映至 slice_bytes 满足 GMEM LoadActionLoad padding 校验 */
		uint64_t slice_bytes = is_rt_pad ? raw_slice : ((uint64_t)row_bytes * (uint64_t)bh);

		if (is_3d) {
			if (i == 0u) {
				slice_bytes = az_align_u64(raw_slice, 4096ULL);
			} else if (min_3d_layer_size != 0ULL) {
				slice_bytes = min_3d_layer_size;
			} else {
				uint64_t s0 = out_layout->mips[0].slice_bytes >> (i * 2u);
				if (s0 == 0ULL) s0 = 1ULL;
				if (row_bytes != (prev_row_bytes >> 1) || s0 < raw_slice || (s0 & 4095ULL) != 0ULL) {
					if (s0 < raw_slice) s0 = raw_slice;
					min_3d_layer_size = az_align_u64(s0, 4096ULL);
					s0 = min_3d_layer_size;
				}
				slice_bytes = s0;
			}
			prev_row_bytes = row_bytes;
		}

		const uint64_t mip_bytes = slice_bytes * (uint64_t)d * (uint64_t)(is_3d ? 1u : layers);

		out_layout->mips[i].offset = off;
		out_layout->mips[i].width = w;
		out_layout->mips[i].height = h;
		out_layout->mips[i].depth = d;
		out_layout->mips[i].row_bytes = row_bytes;
		out_layout->mips[i].slice_bytes = slice_bytes;
		out_layout->mips[i].total_bytes = mip_bytes;

		const uint64_t alloc_step = is_3d ? (slice_bytes * (uint64_t)d)
		    : ((uint64_t)row_bytes * (uint64_t)bh_alloc);
		off += alloc_step;

		w = (w > 1u) ? (w >> 1) : 1u;
		h = (h > 1u) ? (h >> 1) : 1u;
		d = (is_3d && d > 1u) ? (d >> 1) : d;
	}

	if (!is_3d) {
		out_layout->layer_stride = az_align_u64(off, 4096ULL);
		off = out_layout->layer_stride * (uint64_t)layers;
	} else {
		out_layout->layer_stride = 0ULL;
	}

	if (desc->pixel_format == AZ_MTL_FMT_DEPTH32F_STENCIL8) {
		const uint32_t sw = desc->width;
		const uint32_t sh = desc->height > 0u ? desc->height : 1u;
		const uint32_t sd = desc->depth > 0u ? desc->depth : 1u;
		const bool s_rt_pad = !is_3d && (desc->usage == 0u || (desc->usage & 0x4u) != 0u);
		const uint32_t sh_alloc = s_rt_pad ? az_align_u32(sh, 4u) : sh;
		const uint32_t s_row = az_align_u32(sw * samples, AZ_HW_TEX_PITCH_ALIGN);
		const uint64_t s_slice = (uint64_t)s_row * (uint64_t)sh_alloc;
		off = az_align_u64(off, 4096ULL);
		out_layout->has_separate_stencil = true;
		out_layout->stencil_offset = off;
		out_layout->stencil_row_bytes = s_row;
		out_layout->stencil_slice_bytes = s_slice;
		off += s_slice * (uint64_t)sd * (uint64_t)layers;
	}

	out_layout->total_size = az_align_u64(off, 4096ULL);
	return 0;
}

int
az_a740_calc_external_layout(const az_tex_desc_t *desc, uint32_t forced_row_bytes, az_tex_layout_t *out_layout)
{
	if (desc == NULL || out_layout == NULL || desc->width == 0u || forced_row_bytes == 0u) {
		return -EINVAL;
	}
	const az_fmt_info_t *f = az_a740_lookup_format(desc->pixel_format);
	if (!f->supported) {
		return -ENOTSUP;
	}
	memset(out_layout, 0, sizeof(*out_layout));
	out_layout->fmt = *f;
	out_layout->mip_count = 1u;
	out_layout->array_layers = az_array_layers_from_desc(desc);

	const uint32_t h = desc->height > 0u ? desc->height : 1u;
	const uint64_t blocks = 1u + (desc->width - 1u) / f->block_w;
	const uint32_t samples = desc->sample_count ? desc->sample_count : 1u;
	if (blocks * f->block_bytes > forced_row_bytes / samples) return -EINVAL;
	const uint32_t bh = 1u + (h - 1u) / f->block_h;
	const uint64_t slice_bytes = (uint64_t)forced_row_bytes * bh;
	if (!out_layout->array_layers || slice_bytes > UINT64_MAX / out_layout->array_layers)
		return -EINVAL;

	out_layout->mips[0].offset = 0ULL;
	out_layout->mips[0].width = desc->width;
	out_layout->mips[0].height = h;
	out_layout->mips[0].depth = desc->depth > 0u ? desc->depth : 1u;
	out_layout->mips[0].row_bytes = forced_row_bytes;
	out_layout->mips[0].slice_bytes = slice_bytes;
	out_layout->mips[0].total_bytes = slice_bytes * out_layout->array_layers;
	out_layout->total_size = out_layout->mips[0].total_bytes;
	return 0;
}

static uint32_t
az_map_mtl_swiz(uint8_t mtl_swiz, uint32_t identity)
{
	switch (mtl_swiz) {
	case AZ_MTL_SWIZ_ZERO:  return AZ_TEX_SWIZ_ZERO;
	case AZ_MTL_SWIZ_ONE:   return AZ_TEX_SWIZ_ONE;
	case AZ_MTL_SWIZ_RED:   return AZ_TEX_SWIZ_X;
	case AZ_MTL_SWIZ_GREEN: return AZ_TEX_SWIZ_Y;
	case AZ_MTL_SWIZ_BLUE:  return AZ_TEX_SWIZ_Z;
	case AZ_MTL_SWIZ_ALPHA: return AZ_TEX_SWIZ_W;
	default:                return identity;
	}
}

static uint32_t
az_map_hw_tex_type(uint32_t mtl_tex_type)
{
	switch (mtl_tex_type) {
	case AZ_MTL_TEX_1D:
	case AZ_MTL_TEX_1D_ARRAY:   return AZ_TEX_TYPE_1D;
	case AZ_MTL_TEX_CUBE:
	case AZ_MTL_TEX_CUBE_ARRAY: return AZ_TEX_TYPE_CUBE;
	case AZ_MTL_TEX_3D:         return AZ_TEX_TYPE_3D;
	case AZ_MTL_TEX_BUFFER:     return AZ_TEX_TYPE_BUFFER;
	default:                    return AZ_TEX_TYPE_2D;
	}
}

void
az_a740_pack_tex_desc(uint32_t out_dw[16], const az_tex_desc_t *desc,
    const az_tex_layout_t *layout, uint64_t iova_base,
    uint32_t base_level, uint32_t level_count,
    uint32_t base_slice, uint32_t slice_count,
    bool has_swizzle, const uint8_t swizzle_rgba[4])
{
	memset(out_dw, 0, sizeof(uint32_t) * 16u);
	if (desc == NULL || layout == NULL || !layout->fmt.supported) {
		return;
	}
	const az_fmt_info_t *f = &layout->fmt;
	if (base_level >= layout->mip_count) {
		base_level = 0u;
	}
	if (level_count == 0u || base_level + level_count > layout->mip_count) {
		level_count = layout->mip_count - base_level;
	}
	if (slice_count == 0u) {
		slice_count = 1u;
	}

	const uint32_t hw_type = az_map_hw_tex_type(desc->texture_type);
	const bool is_3d = (hw_type == AZ_TEX_TYPE_3D);
	const az_tex_mip_layout_t *mip0 = &layout->mips[base_level];
	const uint64_t slice_stride = az_a740_tex_slice_stride(layout, base_level, is_3d);
	const uint64_t view_iova = iova_base + mip0->offset + (uint64_t)base_slice * slice_stride;

	uint32_t sx = AZ_TEX_SWIZ_X, sy = AZ_TEX_SWIZ_Y, sz = AZ_TEX_SWIZ_Z, sw = AZ_TEX_SWIZ_W;
	if (f->mtl_fmt == AZ_MTL_FMT_A8_UNORM) {
		sx = AZ_TEX_SWIZ_ZERO;
		sy = AZ_TEX_SWIZ_ZERO;
		sz = AZ_TEX_SWIZ_ZERO;
		sw = AZ_TEX_SWIZ_W;
	} else if (f->is_depth) {
		sx = AZ_TEX_SWIZ_X;
		sy = AZ_TEX_SWIZ_X;
		sz = AZ_TEX_SWIZ_X;
		sw = AZ_TEX_SWIZ_ONE;
	} else if (!f->has_alpha) {
		sw = AZ_TEX_SWIZ_ONE;
	}
	if (has_swizzle && swizzle_rgba != NULL) {
		const uint32_t id[4] = { sx, sy, sz, sw };
		uint32_t mapped[4];
		for (int i = 0; i < 4; i++) {
			uint32_t c = az_map_mtl_swiz(swizzle_rgba[i], (uint32_t)i);
			mapped[i] = (c < 4u) ? id[c] : c;
		}
		sx = mapped[0];
		sy = mapped[1];
		sz = mapped[2];
		sw = mapped[3];
	}

	uint32_t samples = AZ_MSAA_1X;
	if (desc->sample_count == 2u) samples = AZ_MSAA_2X;
	else if (desc->sample_count == 4u) samples = AZ_MSAA_4X;
	else if (desc->sample_count >= 8u) samples = AZ_MSAA_8X;

	const uint32_t depth_val = is_3d ? mip0->depth : slice_count;

	/* TEX_MEMOBJ_0: TILE_MODE(0..1), SRGB(2), SWIZ(4..15), MIPLVLS(16..19), SAMPLES(20..21), FMT(22..29), SWAP(30..31) */
	out_dw[0] = (AZ_TILE_LINEAR & 0x3u) |
	            (f->is_srgb ? (1u << 2) : 0u) |
	            ((sx & 0x7u) << 4) |
	            ((sy & 0x7u) << 7) |
	            ((sz & 0x7u) << 10) |
	            ((sw & 0x7u) << 13) |
	            (((level_count - 1u) & 0xfu) << 16) |
	            ((samples & 0x3u) << 20) |
	            (((uint32_t)f->hw_fmt & 0xffu) << 22) |
	            (((uint32_t)f->hw_swap & 0x3u) << 30);

	/* TEX_MEMOBJ_1: WIDTH(0..14), HEIGHT(15..29) */
	out_dw[1] = (mip0->width & 0x7fffu) | ((mip0->height & 0x7fffu) << 15);

	/* TEX_MEMOBJ_2: PITCHALIGN(0..3 = log2(64/64)=0), PITCH(7..28), TYPE(29..31) */
	out_dw[2] = ((mip0->row_bytes & 0x3fffffu) << 7) | ((hw_type & 0x7u) << 29);

	/* TEX_MEMOBJ_3: ARRAY_PITCH(0..22, >> 12)，3D 纹理叠加末级 MIN_LAYERSZ(23..26, >> 12) */
	out_dw[3] = (uint32_t)((slice_stride >> 12) & 0x7fffffu);
	if (is_3d && layout->mip_count > 0u) {
		const uint64_t min_lsz = layout->mips[layout->mip_count - 1u].slice_bytes;
		out_dw[3] |= (uint32_t)(((min_lsz >> 12) & 0xfu) << 23);
	}

	/* TEX_MEMOBJ_4..5: BASE_LO (32B aligned, bits 5..31), BASE_HI (0..16), DEPTH (17..29) */
	out_dw[4] = (uint32_t)(view_iova & 0xffffffe0ULL);
	out_dw[5] = ((uint32_t)(view_iova >> 32) & 0x1ffffu) |
	            ((depth_val & 0x1fffu) << 17);
}

void
az_a740_pack_gmem_fb_read_desc(uint32_t out_dw[16], const az_fmt_info_t *fmt,
    uint32_t fb_w, uint32_t fb_h, uint32_t tile_w, uint32_t samples, uint64_t gmem_addr)
{
	memset(out_dw, 0, sizeof(uint32_t) * 16u);
	if (fmt == NULL || !fmt->supported || fb_w == 0u || fb_h == 0u || tile_w == 0u) {
		return;
	}
	uint32_t sx = AZ_TEX_SWIZ_X, sy = AZ_TEX_SWIZ_Y, sz = AZ_TEX_SWIZ_Z, sw = AZ_TEX_SWIZ_W;
	if (fmt->mtl_fmt == AZ_MTL_FMT_A8_UNORM) {
		sx = AZ_TEX_SWIZ_ZERO;
		sy = AZ_TEX_SWIZ_ZERO;
		sz = AZ_TEX_SWIZ_ZERO;
		sw = AZ_TEX_SWIZ_W;
	} else if (!fmt->has_alpha) {
		sw = AZ_TEX_SWIZ_ONE;
	}
	uint32_t samp_code = AZ_MSAA_1X;
	uint32_t eff_samples = 1u;
	if (samples >= 8u) {
		samp_code = AZ_MSAA_8X;
		eff_samples = 8u;
	} else if (samples >= 4u) {
		samp_code = AZ_MSAA_4X;
		eff_samples = 4u;
	} else if (samples >= 2u) {
		samp_code = AZ_MSAA_2X;
		eff_samples = 2u;
	}

	const uint32_t pitch_bytes = tile_w * (uint32_t)fmt->block_bytes * eff_samples;

	/*
	 * 对齐 Adreno Gen7 A740 硬件规范（Mesa 26.2 fd6_gmem / tu_cmd_buffer）：
	 * 片上 GMEM 中 RB 始终以 TILE6_2 + 逻辑 RGBA 通道序 (SWAP=WZYX) 存储，无 UBWC、单级 Mip，
	 * TPL1 采样时硬件自动扣减 AZ_REG_TPL1_WINDOW_OFFSET (x1, y1)。
	 */
	out_dw[0] = (AZ_TILE_2 & 0x3u) |
	            (fmt->is_srgb ? (1u << 2) : 0u) |
	            ((sx & 0x7u) << 4) |
	            ((sy & 0x7u) << 7) |
	            ((sz & 0x7u) << 10) |
	            ((sw & 0x7u) << 13) |
	            (0u << 16) | /* MIPLVLS = 0 */
	            ((samp_code & 0x3u) << 20) |
	            (((uint32_t)fmt->hw_fmt & 0xffu) << 22) |
	            ((AZ_SWAP_WZYX & 0x3u) << 30);
	out_dw[1] = (fb_w & 0x7fffu) | ((fb_h & 0x7fffu) << 15);
	out_dw[2] = ((pitch_bytes & 0x3fffffu) << 7) | ((AZ_TEX_TYPE_2D & 0x7u) << 29);
	out_dw[3] = 0u;
	out_dw[4] = (uint32_t)(gmem_addr & 0xffffffe0ULL);
	out_dw[5] = ((uint32_t)(gmem_addr >> 32) & 0x1ffffu) | (1u << 17);
}

void
az_a740_pack_sysmem_fb_read_desc(uint32_t out_dw[16], const az_tex_desc_t *desc,
    const az_tex_layout_t *layout, uint64_t iova_base,
    uint32_t att_level, uint32_t att_slice)
{
	memset(out_dw, 0, sizeof(uint32_t) * 16u);
	if (desc == NULL || layout == NULL || !layout->fmt.supported) {
		return;
	}
	const uint32_t lvl = (att_level < layout->mip_count) ? att_level : 0u;
	const az_tex_mip_layout_t *mip = &layout->mips[lvl];
	const bool is_3d = (desc->texture_type == AZ_MTL_TEX_3D);
	const uint64_t slice_stride = az_a740_tex_slice_stride(layout, lvl, is_3d);
	const uint64_t slice_iova = iova_base + mip->offset + (uint64_t)att_slice * slice_stride;
	const az_fmt_info_t *f = &layout->fmt;

	uint32_t sx = AZ_TEX_SWIZ_X, sy = AZ_TEX_SWIZ_Y, sz = AZ_TEX_SWIZ_Z, sw = AZ_TEX_SWIZ_W;
	if (f->mtl_fmt == AZ_MTL_FMT_A8_UNORM) {
		sx = AZ_TEX_SWIZ_ZERO;
		sy = AZ_TEX_SWIZ_ZERO;
		sz = AZ_TEX_SWIZ_ZERO;
		sw = AZ_TEX_SWIZ_W;
	} else if (!f->has_alpha) {
		sw = AZ_TEX_SWIZ_ONE;
	}
	uint32_t samp_code = AZ_MSAA_1X;
	if (desc->sample_count == 2u) samp_code = AZ_MSAA_2X;
	else if (desc->sample_count == 4u) samp_code = AZ_MSAA_4X;
	else if (desc->sample_count >= 8u) samp_code = AZ_MSAA_8X;

	out_dw[0] = (AZ_TILE_LINEAR & 0x3u) |
	            (f->is_srgb ? (1u << 2) : 0u) |
	            ((sx & 0x7u) << 4) |
	            ((sy & 0x7u) << 7) |
	            ((sz & 0x7u) << 10) |
	            ((sw & 0x7u) << 13) |
	            (0u << 16) |
	            ((samp_code & 0x3u) << 20) |
	            (((uint32_t)f->hw_fmt & 0xffu) << 22) |
	            (((uint32_t)f->hw_swap & 0x3u) << 30);
	out_dw[1] = (mip->width & 0x7fffu) | ((mip->height & 0x7fffu) << 15);
	out_dw[2] = ((mip->row_bytes & 0x3fffffu) << 7) | ((AZ_TEX_TYPE_2D & 0x7u) << 29);
	out_dw[3] = (uint32_t)((slice_stride >> 12) & 0x7fffffu);
	out_dw[4] = (uint32_t)(slice_iova & 0xffffffe0ULL);
	out_dw[5] = ((uint32_t)(slice_iova >> 32) & 0x1ffffu) | (1u << 17);
}

void
az_a740_pack_buf_desc(uint32_t out_dw[16], uint32_t mtl_pixel_format,
    uint64_t iova, uint64_t byte_size)
{
	memset(out_dw, 0, sizeof(uint32_t) * 16u);
	const az_fmt_info_t *f = az_a740_lookup_format(mtl_pixel_format);
	if (!f->supported) {
		f = az_a740_lookup_format(AZ_MTL_FMT_R32_UINT);
	}
	const uint32_t elem_size = f->block_bytes > 0u ? f->block_bytes : 4u;
	const uint32_t elements = (uint32_t)(byte_size / elem_size);
	const uint64_t base_iova = iova & ~0x3fULL;
	const uint32_t offset_texels = (uint32_t)((iova & 0x3fULL) / elem_size);

	out_dw[0] = (AZ_TILE_LINEAR & 0x3u) |
	            (f->is_srgb ? (1u << 2) : 0u) |
	            (AZ_TEX_SWIZ_X << 4) |
	            (AZ_TEX_SWIZ_Y << 7) |
	            (AZ_TEX_SWIZ_Z << 10) |
	            (AZ_TEX_SWIZ_W << 13) |
	            (((uint32_t)f->hw_fmt & 0xffu) << 22) |
	            (((uint32_t)f->hw_swap & 0x3u) << 30);
	out_dw[1] = (elements & 0x7fffu) | (((elements >> 15) & 0x7fffu) << 15);
	out_dw[2] = (1u << 4) | /* STRUCTSIZETEXELS = 1 */
	            ((offset_texels & 0x3fu) << 16) |
	            ((AZ_TEX_TYPE_BUFFER & 0x7u) << 29);
	out_dw[4] = (uint32_t)(base_iova & 0xffffffffULL);
	out_dw[5] = (uint32_t)(base_iova >> 32) & 0x1ffffu;
}

static uint32_t
az_map_wrap(uint32_t mtl_addr)
{
	switch (mtl_addr) {
	case 0u: return AZ_TEX_WRAP_CLAMP_TO_EDGE;
	case 1u: return AZ_TEX_WRAP_MIRROR_CLAMP;
	case 2u: return AZ_TEX_WRAP_REPEAT;
	case 3u: return AZ_TEX_WRAP_MIRROR_REPEAT;
	case 4u:
	case 5u: return AZ_TEX_WRAP_CLAMP_TO_BORDER;
	default: return AZ_TEX_WRAP_CLAMP_TO_EDGE;
	}
}

static uint32_t
az_map_filter(uint32_t mtl_filter, uint32_t max_aniso)
{
	if (max_aniso > 1u) {
		return AZ_TEX_FILTER_ANISO;
	}
	return (mtl_filter != 0u) ? AZ_TEX_FILTER_LINEAR : AZ_TEX_FILTER_NEAREST;
}

static uint32_t
az_map_aniso(uint32_t max_aniso)
{
	if (max_aniso >= 16u) return 4u;
	if (max_aniso >= 8u)  return 3u;
	if (max_aniso >= 4u)  return 2u;
	if (max_aniso >= 2u)  return 1u;
	return 0u;
}

static uint32_t
az_pack_ufixed_8(float v, float max_val)
{
	if (v < 0.0f) v = 0.0f;
	if (v > max_val) v = max_val;
	return (uint32_t)lroundf(v * 256.0f);
}

void
az_a740_pack_samp_desc(uint32_t out_dw[4], const az_samp_desc_t *desc,
    float override_lod_min, float override_lod_max, bool override_lod)
{
	memset(out_dw, 0, sizeof(uint32_t) * 4u);
	if (desc == NULL) {
		return;
	}
	const float lmin = override_lod ? override_lod_min : desc->lod_min_clamp;
	const float lmax = override_lod ? override_lod_max : desc->lod_max_clamp;
	const bool mip_linear = (desc->mip_filter == 2u); /* MTLSamplerMipFilterLinear */
	const uint32_t min_f = az_map_filter(desc->min_filter, desc->max_anisotropy);
	const uint32_t mag_f = az_map_filter(desc->mag_filter, desc->max_anisotropy);
	const uint32_t aniso = az_map_aniso(desc->max_anisotropy);

	out_dw[0] = (mip_linear ? 1u : 0u) |
	            ((mag_f & 0x3u) << 1) |
	            ((min_f & 0x3u) << 3) |
	            ((az_map_wrap(desc->s_address) & 0x7u) << 5) |
	            ((az_map_wrap(desc->t_address) & 0x7u) << 8) |
	            ((az_map_wrap(desc->r_address) & 0x7u) << 11) |
	            ((aniso & 0x7u) << 14);

	const uint32_t min_lod = az_pack_ufixed_8(lmin, 15.996f) & 0xfffu;
	const uint32_t max_lod = (desc->mip_filter == 0u) ? 0u : (az_pack_ufixed_8(lmax, 15.996f) & 0xfffu);
	/* r698: 对齐 Mesa 26 fd6_texture / tu_sampler：
	 *   - bit 6 (MIPFILTER_LINEAR_FAR) 置 1 表示 PIPE_TEX_MIPFILTER_NONE（禁用 mipmap），必须仅在 mip_filter==0 时置位；
	 *   - 移除误置位 bit 0 (CLAMPENABLE)。 */
	out_dw[1] = ((desc->compare_function & 0x7u) << 1) |
	            ((desc->normalized_coords == 0u) ? (1u << 5) : 0u) |
	            ((desc->mip_filter == 0u) ? (1u << 6) : 0u) |
	            (max_lod << 8) |
	            (min_lod << 20);

	/* fast border color (0=(0,0,0,0), 1=(0,0,0,1), 2=(1,1,1,0), 3=(1,1,1,1)) */
	uint32_t fast_bc = 0u;
	if (desc->border_color == 1u) fast_bc = 1u;
	else if (desc->border_color == 2u) fast_bc = 3u;
	out_dw[2] = (fast_bc << 2) | (1u << 4); /* FASTBORDERCOLOREN */
}

void
az_a740_pack_ubo_desc(uint32_t out_dw[2], uint64_t iova, uint64_t byte_size)
{
	uint32_t vec4s = (uint32_t)((byte_size + 15ULL) >> 4);
	if (vec4s > 0x7fffu) {
		vec4s = 0x7fffu;
	}
	out_dw[0] = (uint32_t)(iova & 0xffffffffULL);
	out_dw[1] = ((uint32_t)(iova >> 32) & 0x1ffffu) | ((vec4s & 0x7fffu) << 17);
}

static uint32_t
az_clamp_unorm8(double v, bool to_srgb)
{
	if (v <= 0.0) return 0u;
	if (v >= 1.0) return 255u;
	if (to_srgb) {
		v = (v <= 0.0031308) ? (12.92 * v) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
		if (v < 0.0) v = 0.0;
		if (v > 1.0) v = 1.0;
	}
	return (uint32_t)llround(v * 255.0) & 0xffu;
}

static uint16_t
az_f32_to_f16(float f)
{
	uint32_t x;
	memcpy(&x, &f, 4);
	uint32_t sign = (x >> 16) & 0x8000u;
	int32_t exp = (int32_t)((x >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = x & 0x7fffffu;
	if (exp <= 0) {
		return (uint16_t)sign;
	}
	if (exp >= 31) {
		return (uint16_t)(sign | 0x7c00u);
	}
	return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static uint32_t
az_f32_to_uf_n(float v, uint32_t mant_bits)
{
	if (!(v > 0.0f)) return 0u; /* NaN / 负数钳位 0 */
	uint32_t u = 0u;
	memcpy(&u, &v, 4);
	if ((u & 0x7f800000u) == 0x7f800000u) {
		return (0x1fu << mant_bits) | ((u & 0x7fffffu) != 0u ? 1u : 0u);
	}
	int exp = (int)((u >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = u & 0x7fffffu;
	if (exp <= 0) return 0u;
	if (exp >= 31) return (0x1fu << mant_bits);
	return (((uint32_t)exp & 0x1fu) << mant_bits) | ((mant >> (23u - mant_bits)) & ((1u << mant_bits) - 1u));
}

static uint32_t
az_f32_to_r11g11b10f(float r, float g, float b)
{
	return az_f32_to_uf_n(r, 6u) |
	       (az_f32_to_uf_n(g, 6u) << 11) |
	       (az_f32_to_uf_n(b, 5u) << 22);
}

bool
az_a740_pack_clear_pattern32(const az_fmt_info_t *fmt, const double rgba[4], uint32_t *out_pattern32)
{
	if (fmt == NULL || rgba == NULL || out_pattern32 == NULL || !fmt->supported || fmt->block_bytes > 4u) {
		return false;
	}
	const bool srgb = fmt->is_srgb != 0u;
	switch (fmt->mtl_fmt) {
	case AZ_MTL_FMT_BGRA8_UNORM:
	case AZ_MTL_FMT_BGRA8_UNORM_SRGB: {
		uint32_t r = az_clamp_unorm8(rgba[0], srgb);
		uint32_t g = az_clamp_unorm8(rgba[1], srgb);
		uint32_t b = az_clamp_unorm8(rgba[2], srgb);
		uint32_t a = az_clamp_unorm8(rgba[3], false);
		*out_pattern32 = b | (g << 8) | (r << 16) | (a << 24);
		return true;
	}
	case AZ_MTL_FMT_RGBA8_UNORM:
	case AZ_MTL_FMT_RGBA8_UNORM_SRGB: {
		uint32_t r = az_clamp_unorm8(rgba[0], srgb);
		uint32_t g = az_clamp_unorm8(rgba[1], srgb);
		uint32_t b = az_clamp_unorm8(rgba[2], srgb);
		uint32_t a = az_clamp_unorm8(rgba[3], false);
		*out_pattern32 = r | (g << 8) | (b << 16) | (a << 24);
		return true;
	}
	case AZ_MTL_FMT_BGR5A1_UNORM:
	case AZ_MTL_FMT_A1BGR5_UNORM: {
		uint32_t r5 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 31.0) & 0x1fu;
		uint32_t g5 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 31.0) & 0x1fu;
		uint32_t b5 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 31.0) & 0x1fu;
		uint32_t a1 = (rgba[3] >= 0.5) ? 1u : 0u;
		uint32_t p16 = (fmt->mtl_fmt == AZ_MTL_FMT_BGR5A1_UNORM)
		    ? (b5 | (g5 << 5) | (r5 << 10) | (a1 << 15))
		    : (a1 | (b5 << 1) | (g5 << 6) | (r5 << 11));
		*out_pattern32 = p16 | (p16 << 16);
		return true;
	}
	case AZ_MTL_FMT_B5G6R5_UNORM: {
		uint32_t r5 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 31.0) & 0x1fu;
		uint32_t g6 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 63.0) & 0x3fu;
		uint32_t b5 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 31.0) & 0x1fu;
		uint32_t p16 = b5 | (g6 << 5) | (r5 << 11);
		*out_pattern32 = p16 | (p16 << 16);
		return true;
	}
	case AZ_MTL_FMT_ABGR4_UNORM: {
		uint32_t r4 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 15.0) & 0xfu;
		uint32_t g4 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 15.0) & 0xfu;
		uint32_t b4 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 15.0) & 0xfu;
		uint32_t a4 = (uint32_t)llround((rgba[3] < 0.0 ? 0.0 : rgba[3] > 1.0 ? 1.0 : rgba[3]) * 15.0) & 0xfu;
		uint32_t p16 = a4 | (b4 << 4) | (g4 << 8) | (r4 << 12);
		*out_pattern32 = p16 | (p16 << 16);
		return true;
	}
	case AZ_MTL_FMT_RG11B10_FLOAT:
		*out_pattern32 = az_f32_to_r11g11b10f((float)rgba[0], (float)rgba[1], (float)rgba[2]);
		return true;
	case AZ_MTL_FMT_R16_UINT:
	case AZ_MTL_FMT_R16_SINT: {
		uint32_t u16 = (uint32_t)llround(rgba[0]) & 0xffffu;
		*out_pattern32 = u16 | (u16 << 16);
		return true;
	}
	case AZ_MTL_FMT_R16_UNORM: {
		uint32_t u16 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 65535.0) & 0xffffu;
		*out_pattern32 = u16 | (u16 << 16);
		return true;
	}
	case AZ_MTL_FMT_RG8_UNORM:
	case AZ_MTL_FMT_RG8_UNORM_SRGB: {
		uint32_t r = az_clamp_unorm8(rgba[0], srgb);
		uint32_t g = az_clamp_unorm8(rgba[1], srgb);
		uint32_t p16 = r | (g << 8);
		*out_pattern32 = p16 | (p16 << 16);
		return true;
	}
	case AZ_MTL_FMT_R32_FLOAT: {
		float fv = (float)rgba[0];
		memcpy(out_pattern32, &fv, 4);
		return true;
	}
	case AZ_MTL_FMT_R32_UINT:
	case AZ_MTL_FMT_R32_SINT:
		*out_pattern32 = (uint32_t)llround(rgba[0]);
		return true;
	case AZ_MTL_FMT_RG16_FLOAT: {
		uint16_t h0 = az_f32_to_f16((float)rgba[0]);
		uint16_t h1 = az_f32_to_f16((float)rgba[1]);
		*out_pattern32 = (uint32_t)h0 | ((uint32_t)h1 << 16);
		return true;
	}
	case AZ_MTL_FMT_RGB10A2_UNORM:
	case AZ_MTL_FMT_BGR10A2_UNORM:
	case AZ_MTL_FMT_BGR10_XR:
	case AZ_MTL_FMT_BGR10_XR_SRGB:
	case AZ_MTL_FMT_BGRA10_XR:
	case AZ_MTL_FMT_BGRA10_XR_SRGB: {
		uint32_t c0 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 1023.0) & 0x3ffu;
		uint32_t c1 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 1023.0) & 0x3ffu;
		uint32_t c2 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 1023.0) & 0x3ffu;
		uint32_t c3 = (uint32_t)llround((rgba[3] < 0.0 ? 0.0 : rgba[3] > 1.0 ? 1.0 : rgba[3]) * 3.0) & 0x3u;
		if (fmt->mtl_fmt != AZ_MTL_FMT_RGB10A2_UNORM) {
			uint32_t tmp = c0; c0 = c2; c2 = tmp;
		}
		*out_pattern32 = c0 | (c1 << 10) | (c2 << 20) | (c3 << 30);
		return true;
	}
	case AZ_MTL_FMT_A8_UNORM: {
		uint32_t a = az_clamp_unorm8(rgba[3], false);
		*out_pattern32 = a | (a << 8) | (a << 16) | (a << 24);
		return true;
	}
	case AZ_MTL_FMT_R16_FLOAT: {
		uint16_t h0 = az_f32_to_f16((float)rgba[0]);
		*out_pattern32 = (uint32_t)h0 | ((uint32_t)h0 << 16);
		return true;
	}
	case AZ_MTL_FMT_DEPTH16_UNORM: {
		double d = rgba[0] < 0.0 ? 0.0 : (rgba[0] > 1.0 ? 1.0 : rgba[0]);
		uint32_t u16 = (uint32_t)llround(d * 65535.0) & 0xffffu;
		*out_pattern32 = u16 | (u16 << 16);
		return true;
	}
	case AZ_MTL_FMT_DEPTH24_STENCIL8: {
		double d = rgba[0] < 0.0 ? 0.0 : (rgba[0] > 1.0 ? 1.0 : rgba[0]);
		uint32_t u24 = (uint32_t)llround(d * 16777215.0) & 0xffffffu;
		uint32_t s8 = (uint32_t)llround(rgba[1]) & 0xffu;
		*out_pattern32 = u24 | (s8 << 24);
		return true;
	}
	case AZ_MTL_FMT_DEPTH32_FLOAT:
	case AZ_MTL_FMT_DEPTH32F_STENCIL8: {
		float dv = (float)rgba[0];
		memcpy(out_pattern32, &dv, 4);
		return true;
	}
	case AZ_MTL_FMT_STENCIL8: {
		uint32_t s8 = (uint32_t)llround(rgba[0]) & 0xffu;
		*out_pattern32 = s8 | (s8 << 8) | (s8 << 16) | (s8 << 24);
		return true;
	}
	default:
		if (rgba[0] == 0.0 && rgba[1] == 0.0 && rgba[2] == 0.0 && rgba[3] == 0.0) {
			*out_pattern32 = 0u;
			return true;
		}
		return false;
	}
}

static uint32_t
az_clamp_snorm8(double v)
{
	if (v < -1.0) v = -1.0;
	if (v > 1.0) v = 1.0;
	return (uint32_t)((int8_t)llround(v * 127.0)) & 0xffu;
}

static uint32_t
az_clamp_unorm16(double v)
{
	if (v < 0.0) v = 0.0;
	if (v > 1.0) v = 1.0;
	return (uint32_t)llround(v * 65535.0) & 0xffffu;
}

static uint32_t
az_clamp_snorm16(double v)
{
	if (v < -1.0) v = -1.0;
	if (v > 1.0) v = 1.0;
	return (uint32_t)((int16_t)llround(v * 32767.0)) & 0xffffu;
}

bool
az_a740_pack_clear_raw_bytes(const az_fmt_info_t *fmt, const double rgba[4],
    uint32_t out_dw[4], uint32_t *out_bpp)
{
	if (fmt == NULL || rgba == NULL || out_dw == NULL || out_bpp == NULL ||
	    !fmt->supported || fmt->is_compressed) {
		return false;
	}
	memset(out_dw, 0, sizeof(uint32_t) * 4u);
	const uint32_t bpp = fmt->block_bytes;
	if (bpp != 1u && bpp != 2u && bpp != 4u && bpp != 8u && bpp != 16u) {
		return false;
	}
	*out_bpp = bpp;
	const bool srgb = fmt->is_srgb != 0u;

	switch (fmt->mtl_fmt) {
	/* 1B 格式 */
	case AZ_MTL_FMT_A8_UNORM:
		out_dw[0] = az_clamp_unorm8(rgba[3], false);
		return true;
	case AZ_MTL_FMT_R8_UNORM:
	case AZ_MTL_FMT_R8_UNORM_SRGB:
		out_dw[0] = az_clamp_unorm8(rgba[0], srgb);
		return true;
	case AZ_MTL_FMT_R8_SNORM:
		out_dw[0] = az_clamp_snorm8(rgba[0]);
		return true;
	case AZ_MTL_FMT_R8_UINT:
	case AZ_MTL_FMT_R8_SINT:
	case AZ_MTL_FMT_STENCIL8:
		out_dw[0] = (uint32_t)llround(rgba[0]) & 0xffu;
		return true;

	/* 2B 格式 */
	case AZ_MTL_FMT_R16_UNORM:
	case AZ_MTL_FMT_DEPTH16_UNORM:
		out_dw[0] = az_clamp_unorm16(rgba[0]);
		return true;
	case AZ_MTL_FMT_R16_SNORM:
		out_dw[0] = az_clamp_snorm16(rgba[0]);
		return true;
	case AZ_MTL_FMT_R16_UINT:
	case AZ_MTL_FMT_R16_SINT:
		out_dw[0] = (uint32_t)llround(rgba[0]) & 0xffffu;
		return true;
	case AZ_MTL_FMT_R16_FLOAT:
		out_dw[0] = (uint32_t)az_f32_to_f16((float)rgba[0]);
		return true;
	case AZ_MTL_FMT_RG8_UNORM:
	case AZ_MTL_FMT_RG8_UNORM_SRGB:
		out_dw[0] = az_clamp_unorm8(rgba[0], srgb) | (az_clamp_unorm8(rgba[1], srgb) << 8);
		return true;
	case AZ_MTL_FMT_RG8_SNORM:
		out_dw[0] = az_clamp_snorm8(rgba[0]) | (az_clamp_snorm8(rgba[1]) << 8);
		return true;
	case AZ_MTL_FMT_RG8_UINT:
	case AZ_MTL_FMT_RG8_SINT:
		out_dw[0] = ((uint32_t)llround(rgba[0]) & 0xffu) | (((uint32_t)llround(rgba[1]) & 0xffu) << 8);
		return true;
	case AZ_MTL_FMT_B5G6R5_UNORM:
	case AZ_MTL_FMT_BGR5A1_UNORM:
	case AZ_MTL_FMT_A1BGR5_UNORM:
	case AZ_MTL_FMT_ABGR4_UNORM: {
		uint32_t p32 = 0u;
		if (!az_a740_pack_clear_pattern32(fmt, rgba, &p32)) return false;
		out_dw[0] = p32 & 0xffffu;
		return true;
	}

	/* 4B 格式 */
	case AZ_MTL_FMT_RGBA8_SNORM:
		out_dw[0] = az_clamp_snorm8(rgba[0]) | (az_clamp_snorm8(rgba[1]) << 8) |
		            (az_clamp_snorm8(rgba[2]) << 16) | (az_clamp_snorm8(rgba[3]) << 24);
		return true;
	case AZ_MTL_FMT_RGBA8_UINT:
	case AZ_MTL_FMT_RGBA8_SINT:
		out_dw[0] = ((uint32_t)llround(rgba[0]) & 0xffu) |
		            (((uint32_t)llround(rgba[1]) & 0xffu) << 8) |
		            (((uint32_t)llround(rgba[2]) & 0xffu) << 16) |
		            (((uint32_t)llround(rgba[3]) & 0xffu) << 24);
		return true;
	case AZ_MTL_FMT_RG16_UNORM:
		out_dw[0] = az_clamp_unorm16(rgba[0]) | (az_clamp_unorm16(rgba[1]) << 16);
		return true;
	case AZ_MTL_FMT_RG16_SNORM:
		out_dw[0] = az_clamp_snorm16(rgba[0]) | (az_clamp_snorm16(rgba[1]) << 16);
		return true;
	case AZ_MTL_FMT_RG16_UINT:
	case AZ_MTL_FMT_RG16_SINT:
		out_dw[0] = ((uint32_t)llround(rgba[0]) & 0xffffu) | (((uint32_t)llround(rgba[1]) & 0xffffu) << 16);
		return true;
	case AZ_MTL_FMT_RGB10A2_UINT: {
		uint32_t c0 = (uint32_t)llround(rgba[0]) & 0x3ffu;
		uint32_t c1 = (uint32_t)llround(rgba[1]) & 0x3ffu;
		uint32_t c2 = (uint32_t)llround(rgba[2]) & 0x3ffu;
		uint32_t c3 = (uint32_t)llround(rgba[3]) & 0x3u;
		out_dw[0] = c0 | (c1 << 10) | (c2 << 20) | (c3 << 30);
		return true;
	}

	/* 8B 格式 */
	case AZ_MTL_FMT_RGBA16_FLOAT: {
		uint32_t h0 = (uint32_t)az_f32_to_f16((float)rgba[0]);
		uint32_t h1 = (uint32_t)az_f32_to_f16((float)rgba[1]);
		uint32_t h2 = (uint32_t)az_f32_to_f16((float)rgba[2]);
		uint32_t h3 = (uint32_t)az_f32_to_f16((float)rgba[3]);
		out_dw[0] = h0 | (h1 << 16);
		out_dw[1] = h2 | (h3 << 16);
		return true;
	}
	case AZ_MTL_FMT_RGBA16_UNORM:
		out_dw[0] = az_clamp_unorm16(rgba[0]) | (az_clamp_unorm16(rgba[1]) << 16);
		out_dw[1] = az_clamp_unorm16(rgba[2]) | (az_clamp_unorm16(rgba[3]) << 16);
		return true;
	case AZ_MTL_FMT_RGBA16_SNORM:
		out_dw[0] = az_clamp_snorm16(rgba[0]) | (az_clamp_snorm16(rgba[1]) << 16);
		out_dw[1] = az_clamp_snorm16(rgba[2]) | (az_clamp_snorm16(rgba[3]) << 16);
		return true;
	case AZ_MTL_FMT_RGBA16_UINT:
	case AZ_MTL_FMT_RGBA16_SINT:
		out_dw[0] = ((uint32_t)llround(rgba[0]) & 0xffffu) | (((uint32_t)llround(rgba[1]) & 0xffffu) << 16);
		out_dw[1] = ((uint32_t)llround(rgba[2]) & 0xffffu) | (((uint32_t)llround(rgba[3]) & 0xffffu) << 16);
		return true;
	case AZ_MTL_FMT_RG32_FLOAT: {
		float f0 = (float)rgba[0], f1 = (float)rgba[1];
		memcpy(&out_dw[0], &f0, 4);
		memcpy(&out_dw[1], &f1, 4);
		return true;
	}
	case AZ_MTL_FMT_RG32_UINT:
	case AZ_MTL_FMT_RG32_SINT:
		out_dw[0] = (uint32_t)llround(rgba[0]);
		out_dw[1] = (uint32_t)llround(rgba[1]);
		return true;

	/* 16B 格式 */
	case AZ_MTL_FMT_RGBA32_FLOAT:
		for (int i = 0; i < 4; i++) {
			float fv = (float)rgba[i];
			memcpy(&out_dw[i], &fv, 4);
		}
		return true;
	case AZ_MTL_FMT_RGBA32_UINT:
	case AZ_MTL_FMT_RGBA32_SINT:
		for (int i = 0; i < 4; i++) {
			out_dw[i] = (uint32_t)llround(rgba[i]);
		}
		return true;

	default:
		if (bpp == 4u) {
			return az_a740_pack_clear_pattern32(fmt, rgba, &out_dw[0]);
		}
		if (rgba[0] == 0.0 && rgba[1] == 0.0 && rgba[2] == 0.0 && rgba[3] == 0.0) {
			return true;
		}
		return false;
	}
}

uint8_t
az_a740_mrt_hw_fmt(const az_fmt_info_t *fmt)
{
	if (fmt == NULL) return 0u;
	if (fmt->hw_fmt == AZ_FMT6_10_10_10_2_UNORM) {
		return AZ_FMT6_10_10_10_2_UNORM_DST;
	}
	return fmt->hw_fmt;
}

void
az_a740_pack_clear_color_dw4(const az_fmt_info_t *fmt, const double rgba[4], uint32_t out_dw[4])
{
	memset(out_dw, 0, sizeof(uint32_t) * 4u);
	if (fmt == NULL || rgba == NULL) return;
	const bool srgb = fmt->is_srgb != 0u;

	if (fmt->mtl_fmt == AZ_MTL_FMT_A8_UNORM) {
		out_dw[0] = az_clamp_unorm8(rgba[3], false);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_DEPTH32_FLOAT || fmt->mtl_fmt == AZ_MTL_FMT_DEPTH32F_STENCIL8) {
		float dv = (float)rgba[0];
		memcpy(&out_dw[0], &dv, 4);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_DEPTH16_UNORM) {
		double d = rgba[0] < 0.0 ? 0.0 : (rgba[0] > 1.0 ? 1.0 : rgba[0]);
		out_dw[0] = (uint32_t)llround(d * 65535.0) & 0xffffu;
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
		double d = rgba[0] < 0.0 ? 0.0 : (rgba[0] > 1.0 ? 1.0 : rgba[0]);
		out_dw[0] = ((uint32_t)llround(d * 16777215.0) & 0xffffffu) |
		            (((uint32_t)llround(rgba[1]) & 0xffu) << 24);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_STENCIL8) {
		out_dw[0] = (uint32_t)llround(rgba[0]) & 0xffu;
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_RG11B10_FLOAT) {
		out_dw[0] = az_f32_to_r11g11b10f((float)rgba[0], (float)rgba[1], (float)rgba[2]);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_BGR5A1_UNORM || fmt->mtl_fmt == AZ_MTL_FMT_A1BGR5_UNORM) {
		uint32_t r5 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 31.0) & 0x1fu;
		uint32_t g5 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 31.0) & 0x1fu;
		uint32_t b5 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 31.0) & 0x1fu;
		uint32_t a1 = (rgba[3] >= 0.5) ? 1u : 0u;
		out_dw[0] = r5 | (g5 << 5) | (b5 << 10) | (a1 << 15);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_B5G6R5_UNORM) {
		uint32_t r5 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 31.0) & 0x1fu;
		uint32_t g6 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 63.0) & 0x3fu;
		uint32_t b5 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 31.0) & 0x1fu;
		out_dw[0] = r5 | (g6 << 5) | (b5 << 11);
		return;
	}
	if (fmt->is_float) {
		if (fmt->block_bytes <= 8u && fmt->mtl_fmt != AZ_MTL_FMT_R32_FLOAT && fmt->mtl_fmt != AZ_MTL_FMT_RG32_FLOAT) {
			uint16_t h0 = az_f32_to_f16((float)rgba[0]);
			uint16_t h1 = az_f32_to_f16((float)rgba[1]);
			uint16_t h2 = az_f32_to_f16((float)rgba[2]);
			uint16_t h3 = az_f32_to_f16((float)rgba[3]);
			out_dw[0] = (uint32_t)h0 | ((uint32_t)h1 << 16);
			out_dw[1] = (uint32_t)h2 | ((uint32_t)h3 << 16);
		} else {
			for (int i = 0; i < 4; i++) {
				float fv = (float)rgba[i];
				memcpy(&out_dw[i], &fv, 4);
			}
		}
		return;
	}
	if (fmt->is_uint || fmt->is_sint) {
		for (int i = 0; i < 4; i++) out_dw[i] = (uint32_t)llround(rgba[i]);
		return;
	}
	if (fmt->mtl_fmt == AZ_MTL_FMT_RGB10A2_UNORM || fmt->mtl_fmt == AZ_MTL_FMT_BGR10A2_UNORM ||
	    fmt->mtl_fmt == AZ_MTL_FMT_BGR10_XR || fmt->mtl_fmt == AZ_MTL_FMT_BGR10_XR_SRGB ||
	    fmt->mtl_fmt == AZ_MTL_FMT_BGRA10_XR || fmt->mtl_fmt == AZ_MTL_FMT_BGRA10_XR_SRGB) {
		uint32_t c0 = (uint32_t)llround((rgba[0] < 0.0 ? 0.0 : rgba[0] > 1.0 ? 1.0 : rgba[0]) * 1023.0) & 0x3ffu;
		uint32_t c1 = (uint32_t)llround((rgba[1] < 0.0 ? 0.0 : rgba[1] > 1.0 ? 1.0 : rgba[1]) * 1023.0) & 0x3ffu;
		uint32_t c2 = (uint32_t)llround((rgba[2] < 0.0 ? 0.0 : rgba[2] > 1.0 ? 1.0 : rgba[2]) * 1023.0) & 0x3ffu;
		uint32_t c3 = (uint32_t)llround((rgba[3] < 0.0 ? 0.0 : rgba[3] > 1.0 ? 1.0 : rgba[3]) * 3.0) & 0x3u;
		out_dw[0] = c0 | (c1 << 10) | (c2 << 20) | (c3 << 30);
		return;
	}
	/* RB_BLIT_CLEAR_COLOR 通用 R8G8B8A8（硬件在 GMEM 内按 RGBA 存储） */
	uint32_t r = az_clamp_unorm8(rgba[0], srgb);
	uint32_t g = az_clamp_unorm8(rgba[1], srgb);
	uint32_t b = az_clamp_unorm8(rgba[2], srgb);
	uint32_t a = az_clamp_unorm8(rgba[3], false);
	out_dw[0] = r | (g << 8) | (b << 16) | (a << 24);
}
