/*
 * AdrenoZero-Metal IR3 编译器与着色器反射稳定 C ABI 头文件
 * 100% 洁净室设计：零 Vulkan / 零 Turnip / 零 Rust 依赖，彻底隔离 Mesa 内部头文件。
 * 支持主通路 AIR (.metallib / LLVM bitcode) -> NIR -> Adreno 740 (0x43050a01, gen=7) IR3 机器码，
 * 以及辅助/单测通路 SPIR-V -> NIR -> A740 IR3 机器码、VS+FS VPC 链接与持久化磁盘管线缓存。
 */
#ifndef AZ_IR3_COMPILER_H
#define AZ_IR3_COMPILER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ABI 版本与 Adreno 740 常量 ------------------------------------------ */

#define AZ_IR3_ABI_VERSION          1u
#define AZ_IR3_CHIP_ID_A740         0x43050a01ULL
#define AZ_IR3_REGID_NONE           252u /* regid(63, 0) / INVALID_REG */

/*
 * FS 动态纹理数组 air.is_null_texture_* 运行期空纹理掩码硬件契约（零 ABI 结构体扩展）：
 * 当 FS 编译产物 driver_params_offset_vec4 >= 0 且 num_driver_params > AZ_FS_DP_NULL_TEX_MASK_DW 时，
 * 后端须在 FS 常量寄存器 c[driver_params_offset_vec4 + AZ_FS_DP_NULL_TEX_MASK_VEC4].y (dword 5)
 * 上传 32-bit null_tex_mask：bit k == 1 表示该阶段 texture(k) 未绑定(nil)，bit k == 0 表示已绑定有效纹理。
 */
#define AZ_FS_DP_NULL_TEX_MASK_DW   5u
#define AZ_FS_DP_NULL_TEX_MASK_VEC4 1u
#define AZ_FS_DP_NULL_TEX_MASK_COMP 1u /* .y */

#define AZ_IR3_MAX_RESOURCES        64u
#define AZ_IR3_MAX_VARYINGS         32u
#define AZ_IR3_MAX_VERTEX_ATTRIBS   32u
#define AZ_IR3_MAX_STAGE_INPUTS     32u
#define AZ_IR3_MAX_STAGE_OUTPUTS    32u
#define AZ_IR3_MAX_COLOR_OUTPUTS    8u
#define AZ_IR3_MAX_UBO_RANGES       32u
#define AZ_IR3_MAX_TEX_SLOTS        32u
#define AZ_IR3_MAX_SAMP_SLOTS       16u
#define AZ_IR3_MAX_IMAGE_DIMS       32u
#define AZ_IR3_MAX_PREFETCH         4u
#define AZ_IR3_MAX_IJ               7u
#define AZ_IR3_MAX_LINK_VARS        32u
#define AZ_IR3_MAX_NAME_LEN         128u
#define AZ_IR3_MAX_SHORT_NAME       64u

/* ---- 枚举定义 ------------------------------------------------------------ */

typedef enum az_shader_stage {
	AZ_STAGE_NONE     = 0,
	AZ_STAGE_VERTEX   = 1,
	AZ_STAGE_FRAGMENT = 2,
	AZ_STAGE_COMPUTE  = 3,
	AZ_STAGE_VISIBLE  = 4,
} az_shader_stage_t;

typedef enum az_resource_kind {
	AZ_RES_CONSTANT_BUFFER    = 0, /* Metal constant buffer -> UBO */
	AZ_RES_DEVICE_BUFFER      = 1, /* Metal device buffer -> SSBO / IBO */
	AZ_RES_THREADGROUP_BUFFER = 2, /* Metal [[threadgroup(n)]] */
	AZ_RES_TEXTURE            = 3, /* Sampled texture view */
	AZ_RES_IMAGE              = 4, /* Storage image (read_write/write) */
	AZ_RES_SAMPLER            = 5, /* API sampler or constexpr inline sampler */
} az_resource_kind_t;

typedef enum az_tex_dim {
	AZ_TEX_DIM_NONE = 0,
	AZ_TEX_DIM_1D   = 1,
	AZ_TEX_DIM_2D   = 2,
	AZ_TEX_DIM_3D   = 3,
	AZ_TEX_DIM_CUBE = 4,
	AZ_TEX_DIM_MS   = 5,
} az_tex_dim_t;

typedef enum az_elem_class {
	AZ_ELEM_FLOAT = 0,
	AZ_ELEM_UINT  = 1,
	AZ_ELEM_INT   = 2,
} az_elem_class_t;

typedef enum az_tex_slot_kind {
	AZ_TEX_SLOT_NONE    = 0,
	AZ_TEX_SLOT_SAMPLED = 1,
	AZ_TEX_SLOT_IMAGE   = 2,
} az_tex_slot_kind_t;

typedef enum az_sampler_address {
	AZ_SAMP_CLAMP_TO_ZERO   = 0,
	AZ_SAMP_CLAMP_TO_EDGE   = 1,
	AZ_SAMP_REPEAT          = 2,
	AZ_SAMP_MIRRORED_REPEAT = 3,
	AZ_SAMP_CLAMP_TO_BORDER = 4,
} az_sampler_address_t;

typedef enum az_sampler_filter {
	AZ_SAMP_FILTER_NEAREST = 0,
	AZ_SAMP_FILTER_LINEAR  = 1,
	AZ_SAMP_FILTER_BICUBIC = 2,
} az_sampler_filter_t;

typedef enum az_sampler_mip_filter {
	AZ_SAMP_MIP_NONE    = 0,
	AZ_SAMP_MIP_NEAREST = 1,
	AZ_SAMP_MIP_LINEAR  = 2,
} az_sampler_mip_filter_t;

/* 索引与 Mesa enum ir3_bary 一一对应 */
typedef enum az_bary_mode {
	AZ_BARY_PERSP_PIXEL      = 0,
	AZ_BARY_PERSP_SAMPLE     = 1,
	AZ_BARY_PERSP_CENTROID   = 2,
	AZ_BARY_PERSP_CENTER_RHW = 3,
	AZ_BARY_LINEAR_PIXEL     = 4,
	AZ_BARY_LINEAR_CENTROID  = 5,
	AZ_BARY_LINEAR_SAMPLE    = 6,
} az_bary_mode_t;

/* ---- .metallib 容器解析接口 ---------------------------------------------- */

typedef struct az_metallib_func {
	char              name[AZ_IR3_MAX_NAME_LEN];
	az_shader_stage_t stage;
	int               raw_type;
	const void       *bitcode;      /* 指向原始输入缓冲内的 0x0B17C0DE bitcode 切片 */
	size_t            bitcode_size;
} az_metallib_func_t;

typedef struct az_metallib {
	uint32_t            version_major;
	uint32_t            version_minor;
	uint32_t            num_functions;
	az_metallib_func_t *functions;
} az_metallib_t;

/* 解析 thin 或 universal (0xCAFEBABE -> AIR64 切片) .metallib 容器；调用方须保持 data 生命周期 */
int az_metallib_parse(const void *data, size_t size, az_metallib_t *out_lib,
                      char *err_buf, size_t err_size);
void az_metallib_free(az_metallib_t *lib);

/* ---- Function Constants 与 Argument Buffer 布局查询 ---------------------- */

typedef struct az_function_constant {
	uint32_t index;
	uint64_t bits;
	bool     supplied;
} az_function_constant_t;

typedef struct az_argbuf_member {
	uint32_t           id;       /* Metal [[id(n)]] */
	uint32_t           offset;   /* 参数缓冲内字节偏移 */
	az_resource_kind_t kind;
	uint32_t           allocated_slot;
} az_argbuf_member_t;

/* 查询单个 AIR bitcode 声明的 function constants 索引表 */
int az_air_query_function_constants(const void *bitcode, size_t size,
                                    az_function_constant_t **out_consts,
                                    uint32_t *out_count,
                                    char *err_buf, size_t err_size);

/* 按名称解析 AIR bitcode 中声明的命名 function constant 对应的 index（找到返回 0，未找到返回 -ENOENT） */
int az_air_resolve_function_constant_name(const void *bitcode, size_t size,
                                          const char *name, uint32_t *out_index);

/* 仅解析接口元数据 (interface_only)，返回指定 [[buffer(set)]] 参数缓冲的成员布局 */
int az_air_query_argbuf_layout(const void *bitcode, size_t size, uint32_t set_index,
                               az_argbuf_member_t **out_members, uint32_t *out_count,
                               char *err_buf, size_t err_size);

/* ---- 编译器句柄与选项 ---------------------------------------------------- */

typedef struct az_ir3_compiler az_ir3_compiler_t;

typedef struct az_compiler_config {
	bool        push_ubo_with_preamble; /* A740 ldc.k preamble 推 UBO 开关 */
	bool        storage_16bit;          /* IBO 是否支持 16-bit 宽度描述符 */
	bool        storage_8bit;           /* IBO 是否支持 8-bit 宽度描述符 */
	bool        lower_base_vertex;      /* 是否在 NIR 层降低 base_vertex */
	bool        use_bindless;           /* 预留：统一 Bindless 描述符模式 */
	uint64_t    uche_trap_base;         /* 调试陷阱基址（默认 0） */
	const char *cache_dir;              /* 可写持久化磁盘缓存目录，可为 NULL */
	const char *cache_seed_dir;         /* 只读预热种子目录（':' 分隔），可为 NULL */
} az_compiler_config_t;

typedef struct az_compile_options {
	const az_function_constant_t *constants;
	uint32_t                      num_constants;
	uint32_t                      fs_ibo_base;         /* FS SSBO 在 3D 共享 IBO 表的基址偏移 */
	uint32_t                      known_buf_binding;   /* 可选：常量缓冲特化绑定号 */
	const void                   *known_buf_bytes;     /* 可选：常量缓冲特化字节（NULL=关闭） */
	size_t                        known_buf_size;
	const uint8_t                *known_buf_mask;      /* 可选：32B (256-bit) 有效字节掩码（NULL=全部有效） */
	bool                          enable_disasm;       /* 是否生成 IR3 反汇编文本（默认 false 省 ~20% 耗时） */
	bool                          allow_preamble_retry;/* 若 preamble 导致 spill，自动关 preamble 重编择优 */
	bool                          bypass_cache;        /* true=强制跳过磁盘缓存重编 */
} az_compile_options_t;

/* ---- 反射表与 A740 硬件寄存器元数据结构体 -------------------------------- */

typedef struct az_sampler_state {
	az_sampler_address_t    address[3]; /* s, t, r */
	az_sampler_filter_t     mag_filter;
	az_sampler_filter_t     min_filter;
	az_sampler_mip_filter_t mip_filter;
	bool                    pixel_coord;
	uint32_t                compare_func;
	uint32_t                max_anisotropy;
	uint16_t                lod_min_f16;
	uint16_t                lod_max_f16;
	uint32_t                border_color;
	uint64_t                raw_word;
} az_sampler_state_t;

typedef struct az_resource_binding {
	az_resource_kind_t kind;
	uint32_t           index;          /* Metal [[buffer/texture/sampler(n)]]，argbuf 成员为分配槽位 */
	uint32_t           size_bytes;     /* air.buffer_size，未知为 0 */
	bool               read;
	bool               write;
	bool               ir_write;       /* IR 中是否实际发生写操作 */
	az_tex_dim_t       tex_dim;
	bool               tex_is_array;
	az_elem_class_t    elem_class;
	uint8_t            elem_bits;
	bool               null_texture;   /* 需绑定 1x1 零纹理的保留槽 */
	bool               inline_sampler; /* constexpr sampler，由 sampler 字段描述 */
	uint8_t            fb_target;      /* 非 0 表示 framebuffer fetch 槽，对应 color(fb_target-1) */
	uint32_t           argbuf_set;     /* 非参数缓冲成员时为 ~0u */
	uint32_t           argbuf_id;
	uint32_t           argbuf_offset;
	az_sampler_state_t sampler;
	char               name[AZ_IR3_MAX_SHORT_NAME];
	char               type_name[AZ_IR3_MAX_SHORT_NAME];
} az_resource_binding_t;

typedef struct az_tex_slot_info {
	az_tex_slot_kind_t kind;
	az_tex_dim_t       dim;
	bool               is_array;
	az_elem_class_t    elem_class;
	uint8_t            bits;
	bool               read;
	bool               write;
	bool               is_null;
	uint8_t            fb_target; /* 非 0 表示读取颜色附件 (fb_target - 1) */
} az_tex_slot_info_t;

typedef struct az_ubo_push_range {
	uint32_t block;              /* UBO 槽位号 */
	uint32_t dst_offset_vec4;    /* 目标常量寄存器偏移（单位 vec4） */
	uint32_t src_offset_dwords;  /* UBO 内源偏移（单位 dword） */
	uint32_t size_dwords;        /* 推送长度（单位 dword） */
	bool     bindless;
	uint16_t bindless_base;
} az_ubo_push_range_t;

typedef struct az_stage_input {
	uint8_t slot;      /* gl_varying_slot / gl_vert_attrib / gl_system_value */
	uint8_t regid;
	uint8_t compmask;
	uint8_t inloc;
	bool    sysval;
	bool    bary;
	bool    flat;
	bool    half;
} az_stage_input_t;

typedef struct az_stage_output {
	uint8_t         slot;       /* gl_varying_slot / gl_frag_result */
	uint8_t         regid;
	bool            half;
	az_elem_class_t elem_class;
} az_stage_output_t;

typedef struct az_vertex_attrib {
	uint32_t        index;           /* Metal [[attribute(n)]] */
	uint32_t        location;        /* VERT_ATTRIB_GENERIC0 + index */
	uint32_t        driver_location; /* VFD 位置索引，未用为 ~0u */
	uint8_t         components;      /* 1..4 */
	uint8_t         bit_size;        /* 8 / 16 / 32 */
	az_elem_class_t base_type;
	bool            used;
	char            name[AZ_IR3_MAX_SHORT_NAME];
	char            type_name[AZ_IR3_MAX_SHORT_NAME];
} az_vertex_attrib_t;

typedef struct az_varying_info {
	char     name[AZ_IR3_MAX_SHORT_NAME];
	uint32_t slot;
	uint8_t  components;
	bool     flat;
	bool     centroid;
	bool     sample;
	bool     no_perspective;
} az_varying_info_t;

typedef struct az_sampler_prefetch {
	uint8_t  src;
	uint8_t  samp_id;
	uint8_t  tex_id;
	uint16_t samp_bindless_id;
	uint16_t tex_bindless_id;
	uint8_t  dst;
	uint8_t  wrmask;
	uint8_t  half_precision;
	bool     is_sam;
	bool     bindless;
} az_sampler_prefetch_t;

/* 完整编译产物（可直接送入 A740 PM4 发射器，亦可序列化落盘缓存） */
typedef struct az_compiled_shader {
	uint32_t          abi_version;
	az_shader_stage_t stage;
	char              name[AZ_IR3_MAX_NAME_LEN];
	uint64_t          chip_id;
	uint8_t           gpu_gen;         /* Adreno 740 = 7 */
	bool              from_cache;
	uint64_t          compile_time_us;

	/* ---- IR3 机器码二进制 ---- */
	uint32_t *bin;                     /* 长度 = bin_dwords（bin_bytes 字节，已含 padding 与内嵌常量数据） */
	uint32_t  bin_dwords;
	uint32_t  bin_bytes;
	uint32_t  constant_data_offset;    /* bin 内 NIR 常量表字节偏移 */
	uint32_t  constant_data_size;
	int32_t   constant_data_ubo;       /* >=0 表示需绑定常驻常量表的 UBO 索引，-1=无 */

	/* A6xx 遗留立即数上传（A740 上 load_consts_via_preamble=true 时立即数已烤入 preamble，num_immediates=0） */
	uint32_t *immediates;
	uint32_t  num_immediates;
	uint32_t  immediates_offset_vec4;

	/* ---- A740 SP/HLSQ 硬件执行元数据 ---- */
	uint32_t instrlen;
	uint32_t constlen;                 /* vec4 单元数 */
	int8_t   max_reg;                  /* 最高 full GPR 索引，-1 表示未用 */
	int8_t   max_half_reg;             /* 最高 half GPR 索引，-1 表示未用 */
	int8_t   max_waves;
	uint8_t  subgroup_size;
	bool     mergedregs;
	bool     double_threadsize;
	bool     early_preamble;
	bool     load_consts_via_preamble; /* A740 = true */
	uint32_t branchstack;
	uint32_t branchstack_hw;           /* 对齐后的硬件分支栈寄存器值 */
	uint32_t pvtmem_size;              /* 每 fiber 私有内存字节数（spill/scratch） */
	bool     pvtmem_per_wave;
	uint32_t shared_size;              /* IR3 局部/线程组共享内存字节数 */

	/* 指令统计 */
	uint16_t instrs_count;
	uint16_t preamble_instrs_count;
	uint16_t nops_count;
	uint16_t stp_count;
	uint16_t ldp_count;

	/* ---- Compute 专属元数据 ---- */
	uint32_t local_size[3];
	bool     local_size_variable;
	uint32_t local_id_regid;
	uint32_t workgroup_id_regid;
	uint32_t threadgroup_static_bytes;
	bool     has_threadgroup_arg;
	uint32_t threadgroup_arg_base;

	/* ---- 常量与描述符表布局 ---- */
	int32_t             driver_params_offset_vec4; /* -1 表示不需要 driver_params */
	uint32_t            num_driver_params;
	uint32_t            num_ubos;
	uint32_t            num_app_ubos;
	uint32_t            num_ssbos;
	uint32_t            num_ibos;
	uint32_t            num_uavs;
	uint32_t            num_samp;
	uint32_t            num_tex_slots;
	uint32_t            sampler_mask;
	uint32_t            fs_ibo_base;
	uint32_t            num_ubo_ranges;
	az_ubo_push_range_t ubo_ranges[AZ_IR3_MAX_UBO_RANGES];
	uint32_t            image_dims_mask;
	uint32_t            image_dims_offset_vec4[AZ_IR3_MAX_IMAGE_DIMS];

	/* ---- Stage IO & 系统值寄存器 ---- */
	uint32_t          num_inputs;
	az_stage_input_t  inputs[AZ_IR3_MAX_STAGE_INPUTS];
	uint32_t          num_outputs;
	az_stage_output_t outputs[AZ_IR3_MAX_STAGE_OUTPUTS];

	/* VS 专属 */
	uint32_t           position_regid;
	uint32_t           point_size_regid;
	uint32_t           vertex_id_regid;
	uint32_t           instance_id_regid;
	uint32_t           clip_mask;
	uint32_t           cull_mask;
	bool               writes_layer;
	bool               writes_viewport;
	uint32_t           num_vertex_attribs;
	uint32_t           vertex_attribs_read_mask;
	az_vertex_attrib_t vertex_attribs[AZ_IR3_MAX_VERTEX_ATTRIBS];

	/* FS 专属 */
	uint32_t              total_in;
	uint32_t              frag_coord_regid;
	uint8_t               fragcoord_compmask;
	uint32_t              ij_regid[AZ_IR3_MAX_IJ];
	uint32_t              face_regid;
	uint32_t              sample_id_regid;
	uint32_t              sample_mask_in_regid;
	uint32_t              num_color_outputs;
	uint32_t              color_regid[AZ_IR3_MAX_COLOR_OUTPUTS];
	bool                  color_half[AZ_IR3_MAX_COLOR_OUTPUTS];
	az_elem_class_t       color_elem_class[AZ_IR3_MAX_COLOR_OUTPUTS];
	uint32_t              depth_regid;
	uint32_t              sample_mask_regid;
	uint32_t              stencil_ref_regid;
	bool                  writes_pos;
	bool                  writes_smask;
	bool                  writes_stencilref;
	bool                  dual_src_blend;
	bool                  has_kill;
	bool                  per_samp;
	bool                  reads_primid;
	bool                  fb_read;
	uint32_t              fbfetch_targets_mask;
	bool                  need_pixlod;
	bool                  need_full_quad;
	bool                  early_fragment_tests;
	bool                  writes_memory;
	uint32_t              num_prefetch;
	az_sampler_prefetch_t prefetch[AZ_IR3_MAX_PREFETCH];
	bool                  prefetch_end_of_quad;

	/* ---- 完整资源反射表 ---- */
	uint32_t              num_resources;
	az_resource_binding_t resources[AZ_IR3_MAX_RESOURCES];
	uint32_t              num_varyings;
	az_varying_info_t     varyings[AZ_IR3_MAX_VARYINGS];
	az_tex_slot_info_t    tex_slots[AZ_IR3_MAX_TEX_SLOTS];

	/* ---- 运行期 Uber Shader 常量缓冲特化元数据（NIR 自动分析生成） ---- */
	int8_t                spec_buf_slot;               /* -1 表示无候选决定常量缓冲 */
	uint16_t              spec_buf_size;               /* 候选常量缓冲声明字节大小 (<=256) */
	uint8_t               spec_byte_mask[32];          /* 256-bit 有效配置字节掩码（剔除未读 Padding 与纯地址偏移） */

	/* ---- 可选反汇编文本 ---- */
	char *disasm;
} az_compiled_shader_t;

/* ---- VS + FS VPC 硬件链接表 ---------------------------------------------- */

typedef struct az_link_var {
	uint8_t slot;
	uint8_t regid;
	uint8_t compmask;
	uint8_t loc;
} az_link_var_t;

typedef struct az_stage_linkage {
	uint32_t      cnt;
	uint32_t      max_loc;
	uint32_t      position_loc;
	uint32_t      point_size_loc; /* ~0u 表示未写点大小 */
	uint8_t       primid_loc;     /* 0xff 表示未用 */
	uint8_t       viewid_loc;     /* 0xff 表示未用 */
	uint8_t       clip0_loc;      /* 0xff 表示未用 */
	uint8_t       clip1_loc;      /* 0xff 表示未用 */
	uint32_t      varmask[4];
	az_link_var_t var[AZ_IR3_MAX_LINK_VARS];
} az_stage_linkage_t;

/* ---- 编译器生命周期与核心编译 API ---------------------------------------- */

/* chip_id 传 0 默认使用 AZ_IR3_CHIP_ID_A740 (0x43050a01)；cfg 可为 NULL 使用 A740 安全默认值 */
az_ir3_compiler_t *az_ir3_compiler_create(uint64_t chip_id,
                                          const az_compiler_config_t *cfg,
                                          char *err_buf, size_t err_size);
void az_ir3_compiler_destroy(az_ir3_compiler_t *compiler);

/* 获取编译器构建指纹（用于外部管线缓存 key 拼接） */
const char *az_ir3_compiler_fingerprint(const az_ir3_compiler_t *compiler);

/* 主通路：编译单个 AIR LLVM bitcode 模块 -> A740 IR3 */
int az_ir3_compile_air(az_ir3_compiler_t *compiler,
                       const void *bitcode, size_t bitcode_size,
                       const char *entry_name,
                       const az_compile_options_t *opts,
                       az_compiled_shader_t **out_shader,
                       char *err_buf, size_t err_size);

/* 便捷通路：直接从 .metallib 按函数名编译 -> A740 IR3（func_name 为 NULL 取首个入口函数） */
int az_ir3_compile_metallib_func(az_ir3_compiler_t *compiler,
                                 const void *metallib_data, size_t metallib_size,
                                 const char *func_name,
                                 const az_compile_options_t *opts,
                                 az_compiled_shader_t **out_shader,
                                 char *err_buf, size_t err_size);

/* 辅助/单测通路：编译 SPIR-V -> NIR -> A740 IR3 */
int az_ir3_compile_spirv(az_ir3_compiler_t *compiler,
                         const uint32_t *spirv_words, size_t num_words,
                         az_shader_stage_t stage, const char *entry_name,
                         const az_compile_options_t *opts,
                         az_compiled_shader_t **out_shader,
                         char *err_buf, size_t err_size);

/* 为 fragmentFunction == nil 的 RenderPSO 生成合法最小 A740 空片元着色器 (constlen>=4, end; nop) */
int az_ir3_compile_empty_fs(az_ir3_compiler_t *compiler,
                            az_compiled_shader_t **out_shader,
                            char *err_buf, size_t err_size);

void az_compiled_shader_free(az_compiled_shader_t *shader);

/* 使用 Mesa ir3_link_shaders 算法链接 VS + FS 输出 A740 VPC 寄存器表 */
int az_ir3_link_vs_fs(const az_compiled_shader_t *vs,
                      const az_compiled_shader_t *fs,
                      az_stage_linkage_t *out_link,
                      char *err_buf, size_t err_size);

/* 持久化二进制序列化 / 反序列化（调用方用 free() 释放 *out_buf） */
int az_ir3_shader_serialize(const az_compiled_shader_t *shader,
                            void **out_buf, size_t *out_size);
int az_ir3_shader_deserialize(const void *buf, size_t size,
                              az_compiled_shader_t **out_shader);

/* 导出人类/脚本可读 JSON 反射与硬件元数据摘要 */
int az_ir3_shader_dump_json(const az_compiled_shader_t *shader, FILE *out);

/* ---- 运行期 MTLLinkedFunctions 与 MTLFunctionStitchingGraph (air_stitch) ABI ---- */

typedef struct az_linked_func {
	const char *name;         /* 逻辑引用名或 [[visible]] 函数名 */
	const void *bitcode;      /* [[visible]] 函数的 AIR LLVM bitcode 切片 */
	size_t      bitcode_size;
} az_linked_func_t;

typedef enum az_stitch_arg_kind {
	AZ_STITCH_ARG_NODE          = 0, /* 前置节点 nN 的输出 */
	AZ_STITCH_ARG_INPUT         = 1, /* 缝合函数自身入参 inN */
	AZ_STITCH_ARG_TEXTURE       = 2, /* 绑定纹理槽 texN */
	AZ_STITCH_ARG_SAMPLER       = 3, /* 绑定采样器槽 sampN */
	AZ_STITCH_ARG_BUFFER        = 4, /* 绑定常量缓冲槽 bufN */
	AZ_STITCH_ARG_GRID_POSITION = 5, /* thread_position_in_grid */
} az_stitch_arg_kind_t;

typedef struct az_stitch_arg {
	az_stitch_arg_kind_t kind;
	uint32_t             index;
} az_stitch_arg_t;

typedef struct az_stitch_node {
	const char            *function_name; /* 调用的 [[visible]] 函数名 */
	uint32_t               num_args;
	const az_stitch_arg_t *args;
} az_stitch_node_t;

typedef struct az_stitch_graph {
	const char             *name;        /* 缝合产物名称（可为 NULL 默认 "stitched"） */
	uint32_t                num_nodes;
	const az_stitch_node_t *nodes;       /* 拓扑有序节点数组 */
	uint32_t                output_node; /* 输出节点索引 */
} az_stitch_graph_t;

/* 携带运行期 MTLLinkedFunctions 编译 AIR bitcode -> A740 IR3 */
int az_ir3_compile_air_linked(az_ir3_compiler_t *compiler,
                              const void *bitcode, size_t bitcode_size,
                              const char *entry_name,
                              const az_linked_func_t *linked, uint32_t num_linked,
                              const az_compile_options_t *opts,
                              az_compiled_shader_t **out_shader,
                              char *err_buf, size_t err_size);

/* 按结构化 MTLFunctionStitchingGraph DAG 缝合并编译为 A740 IR3 */
int az_ir3_compile_stitched_graph(az_ir3_compiler_t *compiler,
                                  const az_stitch_graph_t *graph,
                                  const az_linked_func_t *functions, uint32_t num_functions,
                                  const az_compile_options_t *opts,
                                  az_compiled_shader_t **out_shader,
                                  char *err_buf, size_t err_size);

/* 便捷文本语法缝合入口：如 "_pf_invertRed(in0); _pf_redContour(n0)" + .metallib -> A740 IR3 */
int az_ir3_compile_stitched_text(az_ir3_compiler_t *compiler,
                                 const void *metallib_data, size_t metallib_size,
                                 const char *graph_text,
                                 const az_compile_options_t *opts,
                                 az_compiled_shader_t **out_shader,
                                 char *err_buf, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif /* AZ_IR3_COMPILER_H */
