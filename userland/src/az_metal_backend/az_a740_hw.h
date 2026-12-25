/*
 * AdrenoZero-Metal SM8550 Adreno 740 (0x43050a01, Gen7) 硬件寄存器与编码规范头文件 (az_a740_hw.h)
 *
 * 100% 洁净室 MIT 纯 C 自主编写：零 Vulkan / 零 Turnip / 零 Mesa 头文件依赖。
 * 收录并严格校验自 Adreno Gen7 硬件寄存器规范与 Apple iOS 16.5 Metal SDK 常量定义。
 */
#ifndef AZ_A740_HW_H
#define AZ_A740_HW_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Adreno 740 核心身份与硬件对齐常量 ---- */
#define AZ_HW_A740_CHIP_ID              0x43050a01u
#define AZ_HW_A740_GMEM_BYTES           (3u * 1024u * 1024u)
#define AZ_HW_TEX_PITCH_ALIGN           64u
#define AZ_HW_TEX_BASE_ALIGN            32u
#define AZ_HW_BUFFER_BASE_ALIGN         64u
#define AZ_HW_R2D_ALIGN                 64u
#define AZ_HW_SHADER_ALIGN              128u
#define AZ_HW_PVTMEM_ALIGN              512u
#define AZ_HW_TEX_DESC_DW               16u
#define AZ_HW_SAMP_DESC_DW              4u
#define AZ_HW_UBO_DESC_DW               2u

/* ---- PM4 通用奇偶校验与 Type-4 / Type-7 编码 ---- */
static inline uint32_t
az_hw_odd_parity(uint32_t v)
{
	return (uint32_t)((__builtin_parity(v) ^ 1) & 1);
}

static inline uint32_t
az_hw_pm4_type4(uint32_t reg, uint32_t count)
{
	return 0x40000000u |
	       (count & 0x7fu) | (az_hw_odd_parity(count & 0x7fu) << 7) |
	       ((reg & 0x3ffffu) << 8) | (az_hw_odd_parity(reg & 0x3ffffu) << 27);
}

static inline uint32_t
az_hw_pm4_type7(uint32_t opcode, uint32_t payload_dw)
{
	return 0x70000000u |
	       (payload_dw & 0x7fffu) | (az_hw_odd_parity(payload_dw & 0x7fffu) << 15) |
	       ((opcode & 0x7fu) << 16) | (az_hw_odd_parity(opcode & 0x7fu) << 23);
}

/* ---- PM4 Type-7 操作码 (Adreno Gen7) ---- */
enum az_hw_pm4_opcode {
	AZ_PM4_NOP                  = 0x10u,
	AZ_PM4_WAIT_MEM_WRITES      = 0x12u,
	AZ_PM4_SET_BIN_DATA5_OFFSET = 0x2eu,
	AZ_PM4_WAIT_FOR_IDLE        = 0x26u,
	AZ_PM4_WAIT_FOR_ME          = 0x13u,
	AZ_PM4_THREAD_CONTROL       = 0x17u,
	AZ_PM4_DRAW_INDX_OFFSET     = 0x38u,
	AZ_PM4_INDIRECT_BUFFER      = 0x3fu,
	AZ_PM4_DRAW_INDIRECT        = 0x28u,
	AZ_PM4_DRAW_INDX_INDIRECT   = 0x29u,
	AZ_PM4_CP_BLIT              = 0x2cu,
	AZ_PM4_SET_DRAW_STATE       = 0x43u,
	AZ_PM4_EXEC_CS              = 0x33u,
	AZ_PM4_EXEC_CS_INDIRECT     = 0x41u,
	AZ_PM4_MEM_WRITE            = 0x3du,
	AZ_PM4_EVENT_WRITE7         = 0x46u,
	AZ_PM4_WAIT_REG_MEM         = 0x3cu,
	AZ_PM4_LOAD_STATE6_GEOM     = 0x32u,
	AZ_PM4_LOAD_STATE6_FRAG     = 0x34u,
	AZ_PM4_LOAD_STATE6          = 0x36u,
	AZ_PM4_SET_MARKER           = 0x65u,
	AZ_PM4_MEMCPY               = 0x75u,
	AZ_PM4_SET_SUBDRAW_SIZE     = 0x35u,
};

/* ---- PM4 EVENT_WRITE7 事件码 ---- */
enum az_hw_event {
	AZ_EV_PC_CACHE_FLUSH_TS   = 0x04u,
	AZ_EV_RB_DONE_TS          = 0x16u,
	AZ_EV_CCU_INVALIDATE_DEPTH= 0x18u,
	AZ_EV_CCU_INVALIDATE_COLOR= 0x19u,
	AZ_EV_CCU_CLEAN_BLIT      = 0x1au,
	AZ_EV_CCU_RESOLVE         = 0x1eu, /* BLIT / Resolve event */
	AZ_EV_CCU_END_RESOLVE_GROUP=0x1fu,
	AZ_EV_CCU_CLEAN_DEPTH     = 0x20u,
	AZ_EV_CCU_CLEAN_COLOR     = 0x21u,
	AZ_EV_UNK_40              = 0x28u,
	AZ_EV_CS_DONE_TS          = 0x30u,
	AZ_EV_CACHE_FLUSH7        = 0x32u,
	AZ_EV_CACHE_INVALIDATE7   = 0x33u,
};

/* ---- CP_LOAD_STATE6 块/类型/源枚举 ---- */
enum az_hw_state_block {
	AZ_SB6_VS_TEX    = 0x0u,
	AZ_SB6_HS_TEX    = 0x1u,
	AZ_SB6_DS_TEX    = 0x2u,
	AZ_SB6_GS_TEX    = 0x3u,
	AZ_SB6_FS_TEX    = 0x4u,
	AZ_SB6_CS_TEX    = 0x5u,
	AZ_SB6_VS_SHADER = 0x8u,
	AZ_SB6_HS_SHADER = 0x9u,
	AZ_SB6_DS_SHADER = 0xau,
	AZ_SB6_GS_SHADER = 0xbu,
	AZ_SB6_FS_SHADER = 0xcu,
	AZ_SB6_CS_SHADER = 0xdu,
	AZ_SB6_IBO       = 0xeu,
	AZ_SB6_CS_IBO    = 0xfu,
};

enum az_hw_state_type {
	AZ_ST6_SHADER    = 0u,
	AZ_ST6_CONSTANTS = 1u,
	AZ_ST6_UBO       = 2u,
	AZ_ST6_IBO       = 3u,
};

enum az_hw_state_src {
	AZ_SS6_DIRECT   = 0u,
	AZ_SS6_BINDLESS = 1u,
	AZ_SS6_INDIRECT = 2u,
	AZ_SS6_UBO      = 3u,
};

static inline uint32_t
az_hw_load_state6_0(uint32_t dst_off, uint32_t state_type, uint32_t state_src,
    uint32_t state_block, uint32_t num_unit)
{
	return (dst_off & 0x3fffu) |
	       ((state_type & 0x3u) << 14) |
	       ((state_src & 0x3u) << 16) |
	       ((state_block & 0xfu) << 18) |
	       ((num_unit & 0x3ffu) << 22);
}

/* ---- Adreno Gen6/Gen7 基础纹理格式 (a6xx_format) ---- */
enum az_hw_fmt {
	AZ_FMT6_A8_UNORM            = 0x02u,
	AZ_FMT6_8_UNORM             = 0x03u,
	AZ_FMT6_8_SNORM             = 0x04u,
	AZ_FMT6_8_UINT              = 0x05u,
	AZ_FMT6_8_SINT              = 0x06u,
	AZ_FMT6_4_4_4_4_UNORM       = 0x08u,
	AZ_FMT6_5_5_5_1_UNORM       = 0x0au,
	AZ_FMT6_1_5_5_5_UNORM       = 0x0cu,
	AZ_FMT6_5_6_5_UNORM         = 0x0eu,
	AZ_FMT6_8_8_UNORM           = 0x0fu,
	AZ_FMT6_8_8_SNORM           = 0x10u,
	AZ_FMT6_8_8_UINT            = 0x11u,
	AZ_FMT6_8_8_SINT            = 0x12u,
	AZ_FMT6_16_UNORM            = 0x15u,
	AZ_FMT6_16_SNORM            = 0x16u,
	AZ_FMT6_16_FLOAT            = 0x17u,
	AZ_FMT6_16_UINT             = 0x18u,
	AZ_FMT6_16_SINT             = 0x19u,
	AZ_FMT6_8_8_8_UNORM         = 0x21u,
	AZ_FMT6_8_8_8_SNORM         = 0x22u,
	AZ_FMT6_8_8_8_UINT          = 0x23u,
	AZ_FMT6_8_8_8_SINT          = 0x24u,
	AZ_FMT6_8_8_8_8_UNORM       = 0x30u,
	AZ_FMT6_8_8_8_X8_UNORM      = 0x31u,
	AZ_FMT6_8_8_8_8_SNORM       = 0x32u,
	AZ_FMT6_8_8_8_8_UINT        = 0x33u,
	AZ_FMT6_8_8_8_8_SINT        = 0x34u,
	AZ_FMT6_9_9_9_E5_FLOAT      = 0x35u,
	AZ_FMT6_10_10_10_2_UNORM    = 0x36u,
	AZ_FMT6_10_10_10_2_UNORM_DST= 0x37u,
	AZ_FMT6_10_10_10_2_UINT     = 0x3au,
	AZ_FMT6_11_11_10_FLOAT      = 0x42u,
	AZ_FMT6_16_16_UNORM         = 0x43u,
	AZ_FMT6_16_16_SNORM         = 0x44u,
	AZ_FMT6_16_16_FLOAT         = 0x45u,
	AZ_FMT6_16_16_UINT          = 0x46u,
	AZ_FMT6_16_16_SINT          = 0x47u,
	AZ_FMT6_32_FLOAT            = 0x4au,
	AZ_FMT6_32_UINT             = 0x4bu,
	AZ_FMT6_32_SINT             = 0x4cu,
	AZ_FMT6_16_16_16_UNORM      = 0x58u,
	AZ_FMT6_16_16_16_SNORM      = 0x59u,
	AZ_FMT6_16_16_16_FLOAT      = 0x5au,
	AZ_FMT6_16_16_16_UINT       = 0x5bu,
	AZ_FMT6_16_16_16_SINT       = 0x5cu,
	AZ_FMT6_16_16_16_16_UNORM   = 0x60u,
	AZ_FMT6_16_16_16_16_SNORM   = 0x61u,
	AZ_FMT6_16_16_16_16_FLOAT   = 0x62u,
	AZ_FMT6_16_16_16_16_UINT    = 0x63u,
	AZ_FMT6_16_16_16_16_SINT    = 0x64u,
	AZ_FMT6_32_32_FLOAT         = 0x67u,
	AZ_FMT6_32_32_UINT          = 0x68u,
	AZ_FMT6_32_32_SINT          = 0x69u,
	AZ_FMT6_32_32_32_FLOAT      = 0x74u,
	AZ_FMT6_32_32_32_UINT       = 0x72u,
	AZ_FMT6_32_32_32_SINT       = 0x73u,
	AZ_FMT6_32_32_32_32_FLOAT   = 0x82u,
	AZ_FMT6_32_32_32_32_UINT    = 0x83u,
	AZ_FMT6_32_32_32_32_SINT    = 0x84u,
	AZ_FMT6_G8R8B8R8_422_UNORM  = 0x8cu,
	AZ_FMT6_R8G8R8B8_422_UNORM  = 0x8du,
	AZ_FMT6_Z24_UNORM_S8_UINT_R = 0x91u,
	AZ_FMT6_Z24_UNORM_S8_UINT   = 0xa0u,
	AZ_FMT6_ETC2_RG11_UNORM     = 0xabu,
	AZ_FMT6_ETC2_RG11_SNORM     = 0xacu,
	AZ_FMT6_ETC2_R11_UNORM      = 0xadu,
	AZ_FMT6_ETC2_R11_SNORM      = 0xaeu,
	AZ_FMT6_ETC2_RGB8           = 0xb0u,
	AZ_FMT6_ETC2_RGBA8          = 0xb1u,
	AZ_FMT6_ETC2_RGB8A1         = 0xb2u,
	AZ_FMT6_ASTC_4x4            = 0xc1u,
	AZ_FMT6_ASTC_5x4            = 0xc2u,
	AZ_FMT6_ASTC_5x5            = 0xc3u,
	AZ_FMT6_ASTC_6x5            = 0xc4u,
	AZ_FMT6_ASTC_6x6            = 0xc5u,
	AZ_FMT6_ASTC_8x5            = 0xc6u,
	AZ_FMT6_ASTC_8x6            = 0xc7u,
	AZ_FMT6_ASTC_8x8            = 0xc8u,
	AZ_FMT6_ASTC_10x5           = 0xc9u,
	AZ_FMT6_ASTC_10x6           = 0xcau,
	AZ_FMT6_ASTC_10x8           = 0xcbu,
	AZ_FMT6_ASTC_10x10          = 0xccu,
	AZ_FMT6_ASTC_12x10          = 0xcdu,
	AZ_FMT6_ASTC_12x12          = 0xceu,
	AZ_FMT6_NONE                = 0xffu,
};

enum az_hw_swap {
	AZ_SWAP_WZYX = 0u, /* RGBA 内存顺序 */
	AZ_SWAP_WXYZ = 1u, /* BGRA 内存顺序 */
	AZ_SWAP_ZYXW = 2u,
	AZ_SWAP_XYZW = 3u,
};

enum az_hw_tile_mode {
	AZ_TILE_LINEAR = 0u,
	AZ_TILE_2      = 2u,
	AZ_TILE_3      = 3u,
};

enum az_hw_tex_type {
	AZ_TEX_TYPE_1D         = 0u,
	AZ_TEX_TYPE_2D         = 1u,
	AZ_TEX_TYPE_CUBE       = 2u,
	AZ_TEX_TYPE_3D         = 3u,
	AZ_TEX_TYPE_BUFFER     = 4u,
	AZ_TEX_TYPE_IMG_BUFFER = 5u,
};

enum az_hw_tex_swiz {
	AZ_TEX_SWIZ_X    = 0u,
	AZ_TEX_SWIZ_Y    = 1u,
	AZ_TEX_SWIZ_Z    = 2u,
	AZ_TEX_SWIZ_W    = 3u,
	AZ_TEX_SWIZ_ZERO = 4u,
	AZ_TEX_SWIZ_ONE  = 5u,
};

enum az_hw_tex_filter {
	AZ_TEX_FILTER_NEAREST = 0u,
	AZ_TEX_FILTER_LINEAR  = 1u,
	AZ_TEX_FILTER_ANISO   = 2u,
};

enum az_hw_tex_clamp {
	AZ_TEX_WRAP_REPEAT          = 0u,
	AZ_TEX_WRAP_CLAMP_TO_EDGE   = 1u,
	AZ_TEX_WRAP_MIRROR_REPEAT   = 2u,
	AZ_TEX_WRAP_CLAMP_TO_BORDER = 3u,
	AZ_TEX_WRAP_MIRROR_CLAMP    = 4u,
};

enum az_hw_msaa {
	AZ_MSAA_1X = 0u,
	AZ_MSAA_2X = 1u,
	AZ_MSAA_4X = 2u,
	AZ_MSAA_8X = 3u,
};

/* ---- Apple iOS 16.5 Metal SDK 原始数值镜像 (零 ObjC 头文件依赖) ---- */
enum az_mtl_pixel_format {
	AZ_MTL_FMT_INVALID              = 0u,
	AZ_MTL_FMT_A8_UNORM             = 1u,
	AZ_MTL_FMT_R8_UNORM             = 10u,
	AZ_MTL_FMT_R8_UNORM_SRGB        = 11u,
	AZ_MTL_FMT_R8_SNORM             = 12u,
	AZ_MTL_FMT_R8_UINT              = 13u,
	AZ_MTL_FMT_R8_SINT              = 14u,
	AZ_MTL_FMT_R16_UNORM            = 20u,
	AZ_MTL_FMT_R16_SNORM            = 22u,
	AZ_MTL_FMT_R16_UINT             = 23u,
	AZ_MTL_FMT_R16_SINT             = 24u,
	AZ_MTL_FMT_R16_FLOAT            = 25u,
	AZ_MTL_FMT_RG8_UNORM            = 30u,
	AZ_MTL_FMT_RG8_UNORM_SRGB       = 31u,
	AZ_MTL_FMT_RG8_SNORM            = 32u,
	AZ_MTL_FMT_RG8_UINT             = 33u,
	AZ_MTL_FMT_RG8_SINT             = 34u,
	AZ_MTL_FMT_B5G6R5_UNORM         = 40u,
	AZ_MTL_FMT_A1BGR5_UNORM         = 41u,
	AZ_MTL_FMT_ABGR4_UNORM          = 42u,
	AZ_MTL_FMT_BGR5A1_UNORM         = 43u,
	AZ_MTL_FMT_R32_UINT             = 53u,
	AZ_MTL_FMT_R32_SINT             = 54u,
	AZ_MTL_FMT_R32_FLOAT            = 55u,
	AZ_MTL_FMT_RG16_UNORM           = 60u,
	AZ_MTL_FMT_RG16_SNORM           = 62u,
	AZ_MTL_FMT_RG16_UINT            = 63u,
	AZ_MTL_FMT_RG16_SINT            = 64u,
	AZ_MTL_FMT_RG16_FLOAT           = 65u,
	AZ_MTL_FMT_RGBA8_UNORM          = 70u,
	AZ_MTL_FMT_RGBA8_UNORM_SRGB     = 71u,
	AZ_MTL_FMT_RGBA8_SNORM          = 72u,
	AZ_MTL_FMT_RGBA8_UINT           = 73u,
	AZ_MTL_FMT_RGBA8_SINT           = 74u,
	AZ_MTL_FMT_BGRA8_UNORM          = 80u,
	AZ_MTL_FMT_BGRA8_UNORM_SRGB     = 81u,
	AZ_MTL_FMT_RGB10A2_UNORM        = 90u,
	AZ_MTL_FMT_RGB10A2_UINT         = 91u,
	AZ_MTL_FMT_RG11B10_FLOAT        = 92u,
	AZ_MTL_FMT_RGB9E5_FLOAT         = 93u,
	AZ_MTL_FMT_BGR10A2_UNORM        = 94u,
	AZ_MTL_FMT_RG32_UINT            = 103u,
	AZ_MTL_FMT_RG32_SINT            = 104u,
	AZ_MTL_FMT_RG32_FLOAT           = 105u,
	AZ_MTL_FMT_RGBA16_UNORM         = 110u,
	AZ_MTL_FMT_RGBA16_SNORM         = 112u,
	AZ_MTL_FMT_RGBA16_UINT          = 113u,
	AZ_MTL_FMT_RGBA16_SINT          = 114u,
	AZ_MTL_FMT_RGBA16_FLOAT         = 115u,
	AZ_MTL_FMT_RGBA32_UINT          = 123u,
	AZ_MTL_FMT_RGBA32_SINT          = 124u,
	AZ_MTL_FMT_RGBA32_FLOAT         = 125u,
	AZ_MTL_FMT_PVRTC_RGB_2BPP       = 160u,
	AZ_MTL_FMT_PVRTC_RGB_2BPP_SRGB  = 161u,
	AZ_MTL_FMT_PVRTC_RGB_4BPP       = 162u,
	AZ_MTL_FMT_PVRTC_RGB_4BPP_SRGB  = 163u,
	AZ_MTL_FMT_PVRTC_RGBA_2BPP      = 164u,
	AZ_MTL_FMT_PVRTC_RGBA_2BPP_SRGB = 165u,
	AZ_MTL_FMT_PVRTC_RGBA_4BPP      = 166u,
	AZ_MTL_FMT_PVRTC_RGBA_4BPP_SRGB = 167u,
	AZ_MTL_FMT_EAC_R11_UNORM        = 170u,
	AZ_MTL_FMT_EAC_R11_SNORM        = 172u,
	AZ_MTL_FMT_EAC_RG11_UNORM       = 174u,
	AZ_MTL_FMT_EAC_RG11_SNORM       = 176u,
	AZ_MTL_FMT_EAC_RGBA8            = 178u,
	AZ_MTL_FMT_EAC_RGBA8_SRGB       = 179u,
	AZ_MTL_FMT_ETC2_RGB8            = 180u,
	AZ_MTL_FMT_ETC2_RGB8_SRGB       = 181u,
	AZ_MTL_FMT_ETC2_RGB8A1          = 182u,
	AZ_MTL_FMT_ETC2_RGB8A1_SRGB     = 183u,
	AZ_MTL_FMT_ASTC_4x4_SRGB        = 186u,
	AZ_MTL_FMT_ASTC_5x4_SRGB        = 187u,
	AZ_MTL_FMT_ASTC_5x5_SRGB        = 188u,
	AZ_MTL_FMT_ASTC_6x5_SRGB        = 189u,
	AZ_MTL_FMT_ASTC_6x6_SRGB        = 190u,
	AZ_MTL_FMT_ASTC_8x5_SRGB        = 192u,
	AZ_MTL_FMT_ASTC_8x6_SRGB        = 193u,
	AZ_MTL_FMT_ASTC_8x8_SRGB        = 194u,
	AZ_MTL_FMT_ASTC_10x5_SRGB       = 195u,
	AZ_MTL_FMT_ASTC_10x6_SRGB       = 196u,
	AZ_MTL_FMT_ASTC_10x8_SRGB       = 197u,
	AZ_MTL_FMT_ASTC_10x10_SRGB      = 198u,
	AZ_MTL_FMT_ASTC_12x10_SRGB      = 199u,
	AZ_MTL_FMT_ASTC_12x12_SRGB      = 200u,
	AZ_MTL_FMT_ASTC_4x4_LDR         = 204u,
	AZ_MTL_FMT_ASTC_5x4_LDR         = 205u,
	AZ_MTL_FMT_ASTC_5x5_LDR         = 206u,
	AZ_MTL_FMT_ASTC_6x5_LDR         = 207u,
	AZ_MTL_FMT_ASTC_6x6_LDR         = 208u,
	AZ_MTL_FMT_ASTC_8x5_LDR         = 210u,
	AZ_MTL_FMT_ASTC_8x6_LDR         = 211u,
	AZ_MTL_FMT_ASTC_8x8_LDR         = 212u,
	AZ_MTL_FMT_ASTC_10x5_LDR        = 213u,
	AZ_MTL_FMT_ASTC_10x6_LDR        = 214u,
	AZ_MTL_FMT_ASTC_10x8_LDR        = 215u,
	AZ_MTL_FMT_ASTC_10x10_LDR       = 216u,
	AZ_MTL_FMT_ASTC_12x10_LDR       = 217u,
	AZ_MTL_FMT_ASTC_12x12_LDR       = 218u,
	AZ_MTL_FMT_ASTC_4x4_HDR         = 222u,
	AZ_MTL_FMT_ASTC_5x4_HDR         = 223u,
	AZ_MTL_FMT_ASTC_5x5_HDR         = 224u,
	AZ_MTL_FMT_ASTC_6x5_HDR         = 225u,
	AZ_MTL_FMT_ASTC_6x6_HDR         = 226u,
	AZ_MTL_FMT_ASTC_8x5_HDR         = 228u,
	AZ_MTL_FMT_ASTC_8x6_HDR         = 229u,
	AZ_MTL_FMT_ASTC_8x8_HDR         = 230u,
	AZ_MTL_FMT_ASTC_10x5_HDR        = 231u,
	AZ_MTL_FMT_ASTC_10x6_HDR        = 232u,
	AZ_MTL_FMT_ASTC_10x8_HDR        = 233u,
	AZ_MTL_FMT_ASTC_10x10_HDR       = 234u,
	AZ_MTL_FMT_ASTC_12x10_HDR       = 235u,
	AZ_MTL_FMT_ASTC_12x12_HDR       = 236u,
	AZ_MTL_FMT_GBGR422              = 240u,
	AZ_MTL_FMT_BGRG422              = 241u,
	AZ_MTL_FMT_DEPTH16_UNORM        = 250u,
	AZ_MTL_FMT_DEPTH32_FLOAT        = 252u,
	AZ_MTL_FMT_STENCIL8             = 253u,
	AZ_MTL_FMT_DEPTH24_STENCIL8     = 255u,
	AZ_MTL_FMT_DEPTH32F_STENCIL8    = 260u,
	AZ_MTL_FMT_X32_STENCIL8         = 261u,
	AZ_MTL_FMT_X24_STENCIL8         = 262u,
	AZ_MTL_FMT_BGRA10_XR            = 552u,
	AZ_MTL_FMT_BGRA10_XR_SRGB       = 553u,
	AZ_MTL_FMT_BGR10_XR             = 554u,
	AZ_MTL_FMT_BGR10_XR_SRGB        = 555u,
};

enum az_mtl_tex_type {
	AZ_MTL_TEX_1D         = 0u,
	AZ_MTL_TEX_1D_ARRAY   = 1u,
	AZ_MTL_TEX_2D         = 2u,
	AZ_MTL_TEX_2D_ARRAY   = 3u,
	AZ_MTL_TEX_2D_MS      = 4u,
	AZ_MTL_TEX_CUBE       = 5u,
	AZ_MTL_TEX_CUBE_ARRAY = 6u,
	AZ_MTL_TEX_3D         = 7u,
	AZ_MTL_TEX_2D_MS_ARRAY= 8u,
	AZ_MTL_TEX_BUFFER     = 9u,
};

enum az_mtl_swizzle {
	AZ_MTL_SWIZ_ZERO  = 0u,
	AZ_MTL_SWIZ_ONE   = 1u,
	AZ_MTL_SWIZ_RED   = 2u,
	AZ_MTL_SWIZ_GREEN = 3u,
	AZ_MTL_SWIZ_BLUE  = 4u,
	AZ_MTL_SWIZ_ALPHA = 5u,
};

enum az_mtl_load_action {
	AZ_MTL_LOAD_DONT_CARE = 0u,
	AZ_MTL_LOAD_LOAD      = 1u,
	AZ_MTL_LOAD_CLEAR     = 2u,
};

enum az_mtl_store_action {
	AZ_MTL_STORE_DONT_CARE        = 0u,
	AZ_MTL_STORE_STORE            = 1u,
	AZ_MTL_STORE_MS_RESOLVE       = 2u,
	AZ_MTL_STORE_STORE_MS_RESOLVE = 3u,
	AZ_MTL_STORE_UNKNOWN          = 4u,
};

#ifdef __cplusplus
}
#endif

#endif /* AZ_A740_HW_H */
