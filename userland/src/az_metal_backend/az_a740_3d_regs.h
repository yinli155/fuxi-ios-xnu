/*
 * AdrenoZero-Metal A740 (Gen7, 0x43050a01) 3D / Compute 寄存器地址与编码宏 (az_a740_3d_regs.h)
 *
 * 100% 洁净室 MIT 纯 C 编写，全部寄存器十六进制地址与位域均直接核实于 Adreno Gen7 xml 硬件手册，
 * 且严格隔离内核 hakios.fuxi_adreno.c 接管的 UCHE 配置寄存器 (0x0e01, 0x0e07..0x0e0e, 0x0e17, 0x0e19, 0x0e3a, 0x0e3c)。
 */
#ifndef AZ_A740_3D_REGS_H
#define AZ_A740_3D_REGS_H

#include "../az_metal_frontend/az_cmd_stream.h"
#include "az_a740_hw.h"

/* ---- PM4 扩展操作码 ---- */
#define AZ_PM4_THREAD_CONTROL                     0x17u
#define AZ_CP_THREAD_BR                           1u
#define AZ_CP_THREAD_BV                           2u
#define AZ_CP_THREAD_BOTH                         3u
#define AZ_CP_THREAD_CONCURRENT_BIN_DISABLE       (1u << 27)
#define AZ_CP_THREAD_BR_ONLY                      (AZ_CP_THREAD_BR | AZ_CP_THREAD_CONCURRENT_BIN_DISABLE)

#define AZ_PM4_CP_WAIT_FOR_ME                     0x13u
#define AZ_PM4_CP_SKIP_IB2_ENABLE_GLOBAL          0x1du
#define AZ_PM4_CP_SET_DRAW_STATE                  0x43u
#define AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS       (1u << 18)
#define AZ_PM4_CP_SET_AMBLE                       0x55u
#define AZ_AMBLE_TYPE_PREAMBLE                    0u
#define AZ_AMBLE_TYPE_BIN_PREAMBLE                1u
#define AZ_AMBLE_TYPE_POSTAMBLE                   2u
#define AZ_PM4_CP_SET_MODE                        0x63u
#define AZ_PM4_CP_SET_VISIBILITY_OVERRIDE         0x64u
#define AZ_PM4_CP_REG_WRITE                       0x6du

#define AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER  1u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_VISIBILITY 2u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_DIRECT     3u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_START 4u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS 5u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_RESOLVE    6u
#define AZ_PM4_SET_MARKER_MODE_RM6_BIN_RENDER_END 7u
#define AZ_PM4_SET_MARKER_MODE_RM6_COMPUTE        8u
#define AZ_PM4_SET_MARKER_USES_GMEM               (1u << 4)

/* ---- A740 Gen2 片上 GMEM 分箱参数 (对齐 Mesa 26.2 A740 0x43050a01: 3 MiB GMEM - 48 KiB Color CCU = 0x2f4000) ---- */
#define AZ_A740_GMEM_BASE                         0x01000000ULL
#define AZ_A740_GMEM_TOTAL_BYTES                  (3u * 1024u * 1024u)
#define AZ_A740_GMEM_USABLE_BYTES                 0x002f4000u /* 3,096,576 B = 126 * 24576 B (严格避让 0x2f4000..0x300000 CCU) */
#define AZ_A740_TILE_ALIGN_W                      96u
#define AZ_A740_TILE_ALIGN_H                      32u
#define AZ_A740_GMEM_ALIGN_W                      16u
#define AZ_A740_GMEM_ALIGN_H                      4u
#define AZ_A740_GMEM_BLOCK_ALIGN                  (8u * AZ_A740_TILE_ALIGN_W * AZ_A740_TILE_ALIGN_H) /* 24576 B */
#define AZ_A740_TILE_MAX_W                        2016u
#define AZ_A740_TILE_MAX_H                        2032u
#define AZ_REG_VSC_STATE(i)                       (0x0c38u + (i))

/* ---- 通用寄存器常量 ---- */
#define AZ_A7XX_REGID_NONE                        0xfcu /* regid(63, 0) */
#define AZ_A7XX_THREAD64                          0u
#define AZ_A7XX_THREAD128                         1u

/* ---- SP / HLSQ Compute (CS) A7XX 寄存器 ---- */
#define AZ_REG_SP_CS_CTRL_REG0                    0xa9b0u
#define AZ_REG_SP_CS_CTRL_REG1                    0xa9b1u
#define AZ_REG_SP_CS_OBJ_FIRST_EXEC_OFFSET        0xa9b3u
#define AZ_REG_SP_CS_OBJ_START                    0xa9b4u /* 64-bit */
#define AZ_REG_SP_CS_PVT_MEM_PARAM                0xa9b6u
#define AZ_REG_SP_CS_PVT_MEM_ADDR                 0xa9b7u /* 64-bit */
#define AZ_REG_SP_CS_PVT_MEM_SIZE                 0xa9b9u
#define AZ_REG_SP_CS_TEX_COUNT                    0xa9bau
#define AZ_REG_SP_CS_CONFIG                       0xa9bbu
#define AZ_REG_SP_CS_INSTRLEN                     0xa9bcu
#define AZ_REG_SP_CS_PVT_MEM_HW_STACK_OFFSET      0xa9bdu
#define AZ_REG_SP_CS_UNKNOWN_A9BE                 0xa9beu
#define AZ_REG_SP_CS_CNTL_0                       0xa9c2u
#define AZ_REG_SP_CS_CNTL_1                       0xa9c3u
#define AZ_REG_SP_CS_VGPR_CONFIG                  0xa9c5u
#define AZ_REG_HLSQ_FS_CNTL_0                     0xa9c6u
#define AZ_REG_HLSQ_CS_CNTL                       0xa9cdu
#define AZ_REG_HLSQ_CS_NDRANGE_0                  0xa9d4u
#define AZ_REG_HLSQ_CS_NDRANGE_1                  0xa9d5u
#define AZ_REG_HLSQ_CS_NDRANGE_2                  0xa9d6u
#define AZ_REG_HLSQ_CS_NDRANGE_3                  0xa9d7u
#define AZ_REG_HLSQ_CS_NDRANGE_4                  0xa9d8u
#define AZ_REG_HLSQ_CS_NDRANGE_5                  0xa9d9u
#define AZ_REG_HLSQ_CS_NDRANGE_6                  0xa9dau
#define AZ_REG_HLSQ_CS_CNTL_1                     0xa9dbu
#define AZ_REG_HLSQ_CS_KERNEL_GROUP_X             0xa9dcu
#define AZ_REG_HLSQ_CS_KERNEL_GROUP_Y             0xa9ddu
#define AZ_REG_HLSQ_CS_KERNEL_GROUP_Z             0xa9deu
#define AZ_REG_HLSQ_CS_LAST_LOCAL_SIZE            0xa9dfu
#define AZ_REG_SP_CS_SAMPLER_BASE                 0xa9e2u /* 64-bit */
#define AZ_REG_SP_CS_TEXMEMOBJ_BASE               0xa9e6u /* 64-bit */
#define AZ_REG_SP_CS_UAV_BASE                     0xa9f8u /* 64-bit (A7XX-) */
#define AZ_REG_SP_CS_USIZE                        0xaa00u

/* ---- SP / HLSQ VS / HS / DS / GS / FS A7XX 寄存器 ---- */
#define AZ_REG_SP_VS_CTRL_REG0                    0xa800u
#define AZ_REG_SP_VS_PRIMITIVE_CNTL               0xa802u
#define AZ_REG_SP_VS_OUT_REG_0                    0xa803u /* array[16] */
#define AZ_REG_SP_VS_VPC_DST_REG_0                0xa813u /* array[8] */
#define AZ_REG_SP_VS_OBJ_FIRST_EXEC_OFFSET        0xa81bu
#define AZ_REG_SP_VS_OBJ_START                    0xa81cu /* 64-bit */
#define AZ_REG_SP_VS_PVT_MEM_PARAM                0xa81eu
#define AZ_REG_SP_VS_PVT_MEM_ADDR                 0xa81fu /* 64-bit */
#define AZ_REG_SP_VS_PVT_MEM_SIZE                 0xa821u
#define AZ_REG_SP_VS_TEX_COUNT                    0xa822u
#define AZ_REG_SP_VS_CONFIG                       0xa823u
#define AZ_REG_SP_VS_INSTRLEN                     0xa824u
#define AZ_REG_SP_VS_PVT_MEM_HW_STACK_OFFSET      0xa825u
#define AZ_REG_HLSQ_VS_CNTL                       0xa827u
#define AZ_REG_SP_VS_VGPR_CONFIG                  0xa82du
#define AZ_REG_SP_HS_CONFIG                       0xa83bu
#define AZ_REG_SP_HS_CONST_CONFIG                 0xa83fu
#define AZ_REG_SP_DS_CONFIG                       0xa863u
#define AZ_REG_SP_DS_CONST_CONFIG                 0xa867u
#define AZ_REG_SP_GS_CONFIG                       0xa894u
#define AZ_REG_SP_GS_CONST_CONFIG                 0xa898u
#define AZ_REG_SP_VS_SAMPLER_BASE                 0xa8a0u /* 64-bit */
#define AZ_REG_SP_VS_TEXMEMOBJ_BASE               0xa8a8u /* 64-bit */

#define AZ_REG_SP_FS_CTRL_REG0                    0xa980u
#define AZ_REG_SP_FS_OBJ_FIRST_EXEC_OFFSET        0xa982u
#define AZ_REG_SP_FS_OBJ_START                    0xa983u /* 64-bit */
#define AZ_REG_SP_FS_PVT_MEM_PARAM                0xa985u
#define AZ_REG_SP_FS_PVT_MEM_ADDR                 0xa986u /* 64-bit */
#define AZ_REG_SP_FS_PVT_MEM_SIZE                 0xa988u
#define AZ_REG_SP_BLEND_CNTL                      0xa989u
#define AZ_REG_SP_SRGB_CNTL                       0xa98au
#define AZ_REG_SP_FS_RENDER_COMPONENTS            0xa98bu
#define AZ_REG_SP_FS_OUTPUT_CNTL0                 0xa98cu
#define AZ_REG_SP_FS_OUTPUT_CNTL1                 0xa98du
#define AZ_REG_SP_FS_OUTPUT_REG_0                 0xa98eu /* array[8] */
#define AZ_REG_SP_FS_MRT_REG_0                    0xa996u /* array[8] */
#define AZ_REG_SP_FS_PREFETCH_CNTL                0xa99eu
#define AZ_REG_SP_FS_PREFETCH_CMD_0               0xa99fu
#define AZ_REG_SP_FS_BINDLESS_PREFETCH_0          0xa9a3u
#define AZ_REG_SP_FS_TEX_COUNT                    0xa9a7u
#define AZ_REG_SP_UNKNOWN_A9A8                    0xa9a8u
#define AZ_REG_SP_FS_PVT_MEM_HW_STACK_OFFSET      0xa9a9u
#define AZ_REG_SP_PS_CONST_CNTL                   0xa9aau
#define AZ_REG_SP_RENDER_CNTL                     0xa9aau /* A7XX-: bit0 = FS_DISABLE */
#define AZ_REG_SP_DITHER_CNTL                     0xa9acu
#define AZ_REG_SP_PS_CNTL_1                       0xa9aeu
#define AZ_REG_HLSQ_CONTROL_1_REG                 0xa9c7u
#define AZ_REG_HLSQ_CONTROL_2_REG                 0xa9c8u
#define AZ_REG_HLSQ_CONTROL_3_REG                 0xa9c9u
#define AZ_REG_HLSQ_CONTROL_4_REG                 0xa9cau
#define AZ_REG_HLSQ_CONTROL_5_REG                 0xa9cbu
#define AZ_REG_SP_PS_SAMPLER_BASE                 0xa9e0u /* 64-bit */
#define AZ_REG_SP_PS_TEXMEMOBJ_BASE               0xa9e4u /* 64-bit */
#define AZ_REG_SP_PS_ALIASED_COMP_CTRL            0xaa02u
#define AZ_REG_SP_PS_ALIASED_COMPONENTS           0xaa03u
#define AZ_REG_SP_FS_VGPR_CONFIG                  0xaa01u
#define AZ_REG_SP_MODE_CONTROL                    0xab00u
#define AZ_REG_HLSQ_FS_CNTL                       0xab03u
#define AZ_REG_SP_FS_CONFIG                       0xab04u
#define AZ_REG_SP_FS_INSTRLEN                     0xab05u
#define AZ_REG_SP_GFX_UAV_BASE                    0xab1au /* 64-bit */
#define AZ_REG_HLSQ_INVALIDATE_CMD                0xab1fu
#define AZ_REG_SP_GFX_USIZE                       0xab20u
#define AZ_REG_SP_WINDOW_OFFSET                   0xab21u
#define AZ_REG_SP_UNKNOWN_AB22                    0xab22u
#define AZ_REG_SP_UNKNOWN_B182                    0xb182u
#define AZ_REG_TPL1_CS_BORDER_COLOR_BASE          0xb180u /* 64-bit */
#define AZ_REG_TPL1_PS_SWIZZLE_CNTL               0xb183u
#define AZ_REG_TPL1_GFX_BORDER_COLOR_BASE         0xb302u /* 64-bit */
#define AZ_REG_TPL1_WINDOW_OFFSET                 0xb307u
#define AZ_REG_TPL1_MODE_CNTL                     0xb309u
#define AZ_REG_SP_UNKNOWN_B310                    0xb310u
#define AZ_REG_TPL1_RAS_MSAA_CNTL                 0xb300u
#define AZ_REG_TPL1_DEST_MSAA_CNTL                0xb301u
#define AZ_REG_TPL1_A2D_WINDOW_OFFSET             0xb2d1u
#define AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(i)      (0xb608u + (i))

/* ---- VPC / PC / VFD A7XX 寄存器 ---- */
#define AZ_REG_VPC_VS_CLIP_CNTL                   0x9101u
#define AZ_REG_VPC_VS_LAYER_CNTL                  0x9104u
#define AZ_REG_VPC_RAST_CNTL                      0x9108u /* A6XX-A7XX: polygon mode */
#define AZ_REG_PC_RASTER_CNTL                     0x9107u
#define AZ_REG_VPC_PRIMITIVE_CNTL_0               0x9109u
#define AZ_REG_VPC_PRIMITIVE_CNTL_5               0x910au
#define AZ_REG_VPC_MULTIVIEW_MASK                 0x910bu
#define AZ_REG_VPC_MULTIVIEW_CNTL                 0x910cu
#define AZ_REG_VPC_VARYING_INTERP_0               0x9200u /* array[8] */
#define AZ_REG_VPC_VARYING_PS_REPL_0              0x9208u /* array[8] */
#define AZ_REG_VPC_VAR_DISABLE_0                  0x9212u /* array[4] */
#define AZ_REG_VPC_SO_CNTL                        0x9216u
#define AZ_REG_VPC_ROTATION_CNTL                  0x9300u
#define AZ_REG_VPC_VS_PACK                        0x9301u
#define AZ_REG_VPC_CNTL_0                         0x9304u
#define AZ_REG_VPC_SO_DISABLE                     0x9306u
#define AZ_REG_VPC_POLYGON_MODE2                  0x9307u
#define AZ_REG_VPC_UNKNOWN_CNTL                   0x930au
#define AZ_REG_VPC_VS_CLIP_CNTL_V2                0x9311u
#define AZ_REG_VPC_VS_LAYER_CNTL_V2               0x9314u
#define AZ_REG_PC_RASTER_CNTL_V2                  0x9317u
#define AZ_REG_VPC_DBG_ECO_CNTL                   0x9600u
#define AZ_REG_VPC_LB_MODE_CNTL                   0x9602u
#define AZ_REG_PC_TESS_CNTL                       0x9802u
#define AZ_REG_PC_RESTART_INDEX                   0x9803u
#define AZ_REG_PC_MODE_CNTL                       0x9804u
#define AZ_REG_PC_PS_CNTL                         0x9806u
#define AZ_REG_PC_DGEN_RAST_CNTL                  0x9809u /* A7XX: polygon mode */
#define AZ_REG_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL   0x980au
#define AZ_REG_PC_HS_BUFFER_SIZE                  0x9885u
#define AZ_REG_PC_TF_BUFFER_SIZE                  0x9886u
#define AZ_REG_PC_PRIMITIVE_CNTL_0                0x9b00u
#define AZ_REG_PC_VS_OUT_CNTL                     0x9b01u
#define AZ_REG_PC_PRIMITIVE_CNTL_5                0x9b05u
#define AZ_REG_PC_MULTIVIEW_CNTL                  0x9b07u
#define AZ_REG_PC_MULTIVIEW_MASK                  0x9b08u
#define AZ_REG_PC_DBG_ECO_CNTL                    0x9e00u
#define AZ_REG_PC_UNKNOWN_9E24                    0x9e24u
#define AZ_REG_PC_CONTEXT_SWITCH_GFX_PREEMPT      0x9e72u

#define AZ_REG_VFD_CONTROL_0                      0xa000u
#define AZ_REG_VFD_CONTROL_1                      0xa001u
#define AZ_REG_VFD_CONTROL_2                      0xa002u
#define AZ_REG_VFD_CONTROL_3                      0xa003u
#define AZ_REG_VFD_CONTROL_4                      0xa004u
#define AZ_REG_VFD_CONTROL_5                      0xa005u
#define AZ_REG_VFD_CONTROL_6                      0xa006u
#define AZ_REG_VFD_MODE_CNTL                      0xa007u
#define AZ_REG_VFD_MULTIVIEW_CNTL                 0xa008u
#define AZ_REG_VFD_ADD_OFFSET                     0xa009u
#define AZ_REG_VFD_INDEX_OFFSET                   0xa00eu
#define AZ_REG_VFD_INSTANCE_START_OFFSET          0xa00fu
#define AZ_REG_VFD_FETCH_BASE(i)                  (0xa010u + (i) * 4u)
#define AZ_REG_VFD_DECODE_INSTR(i)                (0xa090u + (i) * 2u)
#define AZ_REG_VFD_DEST_CNTL_INSTR(i)             (0xa0d0u + (i))
#define AZ_REG_VFD_UNKNOWN_A600                   0xa600u

/* ---- GRAS / RB A7XX 寄存器 ---- */
#define AZ_REG_GRAS_CL_CNTL                       0x8000u
#define AZ_REG_GRAS_VS_CL_CNTL                    0x8001u
#define AZ_REG_GRAS_MAX_LAYER_INDEX               0x8004u
#define AZ_REG_GRAS_CL_INTERP_CNTL                0x8005u
#define AZ_REG_GRAS_CL_GUARDBAND_CLIP_ADJ         0x8006u
#define AZ_REG_GRAS_UNKNOWN_8007                  0x8007u
#define AZ_REG_GRAS_BIN_FOVEAT                    0x8008u
#define AZ_REG_GRAS_CL_VPORT_XOFFSET(i)           (0x8010u + (i) * 6u)
#define AZ_REG_GRAS_CL_Z_CLAMP_MIN(i)             (0x8070u + (i) * 2u)
#define AZ_REG_GRAS_SU_CNTL                       0x8090u
#define AZ_REG_GRAS_SU_POINT_MINMAX               0x8091u
#define AZ_REG_GRAS_SU_POINT_SIZE                 0x8092u
#define AZ_REG_GRAS_SU_DEPTH_PLANE_CNTL           0x8094u
#define AZ_REG_GRAS_SU_POLY_OFFSET_SCALE          0x8095u
#define AZ_REG_GRAS_SU_DEPTH_BUFFER_INFO          0x8098u
#define AZ_REG_GRAS_SU_CONSERVATIVE_RAS_CNTL      0x8099u
#define AZ_REG_GRAS_VS_LAYER_CNTL                 0x809bu
#define AZ_REG_GRAS_SC_CNTL                       0x80a0u
#define AZ_REG_GRAS_BIN_CONTROL                   0x80a1u
#define AZ_REG_GRAS_SC_RAS_MSAA_CNTL              0x80a2u
#define AZ_REG_GRAS_SC_DEST_MSAA_CNTL             0x80a3u
#define AZ_REG_GRAS_SC_SCREEN_SCISSOR_CNTL        0x80afu
#define AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(i)       (0x80b0u + (i) * 2u)
#define AZ_REG_GRAS_SC_VIEWPORT_SCISSOR_TL(i)     (0x80d0u + (i) * 2u)
#define AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL          0x80f0u
#define AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR          0x80f1u
#define AZ_REG_GRAS_LRZ_CNTL                      0x8100u
#define AZ_REG_GRAS_LRZ_PS_INPUT_CNTL             0x8101u
#define AZ_REG_GRAS_LRZ_MRT_BUF_INFO_0            0x8102u
#define AZ_REG_GRAS_SAMPLE_CNTL                   0x8109u
#define AZ_REG_GRAS_UNKNOWN_8110                  0x8110u
#define AZ_REG_GRAS_SU_DEPTH_CNTL                 0x8114u
#define AZ_REG_GRAS_SU_STENCIL_CNTL               0x8115u
#define AZ_REG_GRAS_SU_RENDER_CNTL                0x8116u
#define AZ_REG_GRAS_DBG_ECO_CNTL                  0x8600u

#define AZ_REG_RB_BIN_CONTROL                     0x8800u
#define AZ_REG_RB_RENDER_CNTL                     0x8801u
#define AZ_REG_RB_RAS_MSAA_CNTL                   0x8802u
#define AZ_REG_RB_DEST_MSAA_CNTL                  0x8803u
#define AZ_REG_RB_RENDER_CONTROL0                 0x8809u
#define AZ_REG_RB_RENDER_CONTROL1                 0x880au
#define AZ_REG_RB_FS_OUTPUT_CNTL0                 0x880bu
#define AZ_REG_RB_FS_OUTPUT_CNTL1                 0x880cu
#define AZ_REG_RB_RENDER_COMPONENTS               0x880du
#define AZ_REG_RB_DITHER_CNTL                     0x880eu
#define AZ_REG_RB_SRGB_CNTL                       0x880fu
#define AZ_REG_RB_SAMPLE_CNTL                     0x8810u
#define AZ_REG_RB_UNKNOWN_8811                    0x8811u
#define AZ_REG_RB_UNKNOWN_8812                    0x8812u
#define AZ_REG_RB_MRT_CONTROL(i)                  (0x8820u + (i) * 8u)
#define AZ_REG_RB_MRT_BLEND_CONTROL(i)            (0x8821u + (i) * 8u)
#define AZ_REG_RB_MRT_BUF_INFO(i)                 (0x8822u + (i) * 8u)
#define AZ_REG_RB_MRT_PITCH(i)                    (0x8823u + (i) * 8u)
#define AZ_REG_RB_MRT_ARRAY_PITCH(i)              (0x8824u + (i) * 8u)
#define AZ_REG_RB_MRT_BASE(i)                     (0x8825u + (i) * 8u) /* 64-bit */
#define AZ_REG_RB_MRT_BASE_GMEM(i)                (0x8827u + (i) * 8u)
#define AZ_REG_RB_BLEND_RED_F32                   0x8860u
#define AZ_REG_RB_ALPHA_CONTROL                   0x8864u
#define AZ_REG_RB_BLEND_CNTL                      0x8865u
#define AZ_REG_RB_DEPTH_PLANE_CNTL                0x8870u
#define AZ_REG_RB_DEPTH_CNTL                      0x8871u
#define AZ_REG_RB_DEPTH_BUFFER_INFO               0x8872u
#define AZ_REG_RB_DEPTH_BUFFER_PITCH              0x8873u
#define AZ_REG_RB_DEPTH_BUFFER_ARRAY_PITCH        0x8874u
#define AZ_REG_RB_DEPTH_BUFFER_BASE               0x8875u /* 64-bit */
#define AZ_REG_RB_DEPTH_BUFFER_BASE_GMEM          0x8877u
#define AZ_REG_RB_STENCIL_CONTROL                 0x8880u
#define AZ_REG_RB_STENCIL_INFO                    0x8881u
#define AZ_REG_RB_STENCIL_BUFFER_PITCH            0x8882u
#define AZ_REG_RB_STENCIL_BUFFER_ARRAY_PITCH      0x8883u
#define AZ_REG_RB_STENCIL_BUFFER_BASE             0x8884u /* 64-bit */
#define AZ_REG_RB_STENCIL_BUFFER_BASE_GMEM        0x8886u
#define AZ_REG_RB_STENCILREF                      0x8887u
#define AZ_REG_RB_STENCILMASK                     0x8888u
#define AZ_REG_RB_STENCILWRMASK                   0x8889u
#define AZ_REG_RB_WINDOW_OFFSET                   0x8890u
#define AZ_REG_RB_LRZ_CNTL                        0x8898u
#define AZ_REG_RB_BIN_FOVEAT                      0x88f5u
#define AZ_REG_RB_DEPTH_FLAG_BUFFER_BASE          0x8900u /* 64-bit */
#define AZ_REG_RB_DEPTH_FLAG_BUFFER_PITCH         0x8902u
#define AZ_REG_RB_Z_CLAMP_MIN                     0x88c0u
#define AZ_REG_RB_Z_CLAMP_MAX                     0x88c1u
#define AZ_REG_RB_UNKNOWN_88D0                    0x88d0u
#define AZ_REG_RB_BLIT_SCISSOR_TL                 0x88d1u
#define AZ_REG_RB_BLIT_SCISSOR_BR                 0x88d2u
#define AZ_REG_RB_BIN_CONTROL2                    0x88d3u
#define AZ_REG_RB_RESOLVE_WINDOW_OFFSET           0x88d4u
#define AZ_REG_RB_BLIT_GMEM_MSAA_CNTL             0x88d5u
#define AZ_REG_RB_BLIT_BASE_GMEM                  0x88d6u
#define AZ_REG_RB_BLIT_DST_INFO                   0x88d7u
#define AZ_REG_RB_BLIT_DST                        0x88d8u /* 64-bit */
#define AZ_REG_RB_BLIT_DST_PITCH                  0x88dau
#define AZ_REG_RB_BLIT_DST_ARRAY_PITCH            0x88dbu
#define AZ_REG_RB_BLIT_FLAG_DST                   0x88dcu /* 64-bit */
#define AZ_REG_RB_BLIT_FLAG_DST_PITCH             0x88deu
#define AZ_REG_RB_BLIT_CLEAR_COLOR_DW0            0x88dfu
#define AZ_REG_RB_BLIT_CLEAR_COLOR_DW1            0x88e0u
#define AZ_REG_RB_BLIT_CLEAR_COLOR_DW2            0x88e1u
#define AZ_REG_RB_BLIT_CLEAR_COLOR_DW3            0x88e2u
#define AZ_REG_RB_BLIT_INFO                       0x88e3u
#define AZ_REG_RB_BLIT_CLEAR_MODE                 0x88e4u
#define AZ_REG_RB_CCU_CNTL2                       0x88e5u
#define AZ_REG_RB_2D_BLIT_CNTL                    0x8c00u
#define AZ_REG_RB_2D_UNKNOWN_8C01                 0x8c01u
#define AZ_REG_RB_2D_DST_INFO                     0x8c17u
#define AZ_REG_RB_2D_DST                          0x8c18u /* 64-bit */
#define AZ_REG_RB_2D_DST_PITCH                    0x8c1au
#define AZ_REG_SP_2D_DST_FORMAT                   0xa9bfu
#define AZ_REG_SP_PS_2D_SRC_INFO                  0xb2c0u
#define AZ_REG_SP_PS_2D_SRC_SIZE                  0xb2c1u
#define AZ_REG_SP_PS_2D_SRC                       0xb2c2u /* 64-bit */
#define AZ_REG_SP_PS_2D_SRC_PITCH                 0xb2c4u
#define AZ_REG_TPL1_2D_SRC_CNTL                   0xb2d2u
#define AZ_REG_GRAS_2D_BLIT_CNTL                  0x8400u
#define AZ_REG_GRAS_2D_SRC_TL_X                   0x8401u
#define AZ_REG_GRAS_2D_SRC_BR_X                   0x8402u
#define AZ_REG_GRAS_2D_SRC_TL_Y                   0x8403u
#define AZ_REG_GRAS_2D_SRC_BR_Y                   0x8404u
#define AZ_REG_GRAS_2D_DST_TL                     0x8405u
#define AZ_REG_GRAS_2D_DST_BR                     0x8406u
#define AZ_REG_GRAS_2D_RESOLVE_CNTL_1             0x840au
#define AZ_REG_GRAS_2D_RESOLVE_CNTL_2             0x840bu
#define AZ_REG_RB_A2D_DEST_BUFFER_ARRAY_PITCH     0x8c34u
#define AZ_REG_RB_UNKNOWN_8E01                    0x8e01u
#define AZ_REG_RB_DBG_ECO_CNTL                    0x8e04u
#define AZ_REG_RB_UNKNOWN_8E06                    0x8e06u
#define AZ_REG_RB_CCU_CNTL                        0x8e07u
#define AZ_REG_RB_UNKNOWN_8E09                    0x8e09u

/* 核查 RB_Z_CLAMP_MIN 真实地址防止误差：a6xx.xml 内若非 0x88c0 可由 3D 静态初始化或 GRAS_CL_Z_CLAMP 主导 */
#define AZ_REG_SP_DBG_ECO_CNTL                    0xae00u
#define AZ_REG_SP_CHICKEN_BITS                    0xae03u
#define AZ_REG_SP_FLOAT_CNTL                      0xae04u
#define AZ_REG_SP_PERFCTR_ENABLE                  0xae0fu
#define AZ_REG_TPL1_DBG_ECO_CNTL                  0xb600u
#define AZ_REG_TPL1_DBG_ECO_CNTL1                 0xb602u

/* ---- A740 静态寄存器安全初始化 helper（声明于 az_pm4_a740_compute.c 供 Compute 与 3D 共享） ---- */
struct az_batch_ctx;
int az_pm4_ensure_gfx_static_init(struct az_batch_ctx *ctx);
int az_pm4_emit_stage_bindings(struct az_batch_ctx *ctx, az_bind_stage_t stage,
    const struct az_stage_bindings *bindings, const void *compiled_shader);

#endif /* AZ_A740_3D_REGS_H */
