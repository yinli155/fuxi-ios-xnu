/*
 * AdrenoZero-Metal 零锁平铺 C 计划层 (IR Command Stream) 头文件 (az_cmd_stream.h)
 *
 * 设计目标：
 *   1. 热路径录制 0 锁、0 ObjC 分配、0 malloc（借用 64 KiB 复用页链 Bump Arena）；
 *   2. 紧凑 8 字节对齐二进制命令流，后端 A740 PM4 发射器单趟线性扫描消费；
 *   3. 内置纯 C Render / Compute 状态脏位掩码跟踪器，冗余绑定/重复状态 100% 剪枝；
 *   4. 内联 setBytes 切片直接分配在同一 Arena（16B 对齐），零独立堆块/临时 BO；
 *   5. 自带文本与 JSON 计划导出器，供宿主机单元测试与离线管线回归验证。
 */
#ifndef AZ_CMD_STREAM_H
#define AZ_CMD_STREAM_H

#include "az_metal_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AZ_ARENA_DEFAULT_CHUNK_BYTES    (64u * 1024u)
#define AZ_CMD_ALIGN                    8u
#define AZ_INLINE_BYTES_ALIGN           16u

/* ---- 二进制命令流 Opcode 定义 ---- */
typedef enum az_cmd_op {
	AZ_OP_NOP                 = 0,
	AZ_OP_BEGIN_RENDER_PASS   = 1,
	AZ_OP_END_RENDER_PASS     = 2,
	AZ_OP_BIND_RENDER_PSO     = 3,
	AZ_OP_SET_VIEWPORT        = 4,
	AZ_OP_SET_SCISSOR         = 5,
	AZ_OP_SET_RASTER_DS       = 6,
	AZ_OP_SET_BINDINGS        = 7,
	AZ_OP_DRAW                = 8,
	AZ_OP_DRAW_INDEXED        = 9,
	AZ_OP_DRAW_INDIRECT       = 10,
	AZ_OP_BEGIN_COMPUTE       = 11,
	AZ_OP_END_COMPUTE         = 12,
	AZ_OP_BIND_COMPUTE_PSO    = 13,
	AZ_OP_SET_TG_MEMORY       = 14,
	AZ_OP_DISPATCH            = 15,
	AZ_OP_DISPATCH_INDIRECT   = 16,
	AZ_OP_BLIT_FILL           = 17,
	AZ_OP_BLIT_COPY_BUF       = 18,
	AZ_OP_BLIT_COPY_TEX       = 19,
	AZ_OP_BLIT_BUF_TO_TEX     = 20,
	AZ_OP_BLIT_TEX_TO_BUF     = 21,
	AZ_OP_BLIT_GEN_MIPS       = 22,
	AZ_OP_SIGNAL_EVENT        = 23,
	AZ_OP_WAIT_EVENT          = 24,
	AZ_OP_UPDATE_FENCE        = 25,
	AZ_OP_WAIT_FENCE          = 26,
	AZ_OP_MEMORY_BARRIER      = 27,
	AZ_OP_COUNT
} az_cmd_op_t;

/* 统一 8 字节命令头：每条指令长度均为 8 字节倍数 */
typedef struct az_cmd_hdr {
	uint16_t op;
	uint16_t flags;
	uint32_t size; /* 含本头部在内的总字节数（8B 对齐） */
} az_cmd_hdr_t;

/* ---- RenderPass 附件与开始包 ---- */
typedef struct az_pass_attachment {
	az_tex_t *tex;
	az_tex_t *resolve_tex;
	uint32_t  level;
	uint32_t  slice;
	uint32_t  depth_plane;
	uint32_t  resolve_level;
	uint32_t  resolve_slice;
	uint32_t  resolve_depth_plane;
	uint32_t  load_action;   /* MTLLoadAction: 0=DontCare, 1=Load, 2=Clear */
	uint32_t  store_action;  /* MTLStoreAction: 0=DontCare, 1=Store, 2=MultisampleResolve, 3=StoreAndResolve */
	uint32_t  resolve_filter;
	uint32_t  pad;
	double    clear_val[4];  /* Color RGBA / Depth [0] / Stencil [0] */
} az_pass_attachment_t;

typedef struct az_cmd_begin_render_pass {
	az_cmd_hdr_t         hdr;
	uint32_t             width;
	uint32_t             height;
	uint32_t             array_length;
	uint32_t             sample_count;
	uint32_t             color_mask; /* 位 i 表示 colors[i].tex != NULL */
	uint32_t             has_depth_stencil; /* bit0=depth, bit1=stencil */
	az_buf_t *           visibility_buf;
	az_pass_attachment_t colors[AZ_MAX_COLOR_ATTACHMENTS];
	az_pass_attachment_t depth;
	az_pass_attachment_t stencil;
} az_cmd_begin_render_pass_t;

typedef struct az_cmd_bind_render_pso {
	az_cmd_hdr_t     hdr;
	az_render_pso_t *pso;
} az_cmd_bind_render_pso_t;

typedef struct az_viewport_desc {
	double x, y, width, height, znear, zfar;
} az_viewport_desc_t;

typedef struct az_scissor_desc {
	uint32_t x, y, width, height;
} az_scissor_desc_t;

typedef struct az_cmd_set_viewport {
	az_cmd_hdr_t       hdr;
	uint32_t           count;
	uint32_t           pad;
	az_viewport_desc_t viewports[1]; /* 柔性数组，按 count 扩展 */
} az_cmd_set_viewport_t;

typedef struct az_cmd_set_scissor {
	az_cmd_hdr_t      hdr;
	uint32_t          count;
	uint32_t          pad;
	az_scissor_desc_t scissors[1]; /* 柔性数组，按 count 扩展 */
} az_cmd_set_scissor_t;

typedef struct az_raster_ds_state {
	uint32_t cull_mode;           /* MTLCullMode */
	uint32_t winding;             /* MTLWinding */
	uint32_t fill_mode;           /* MTLTriangleFillMode */
	uint32_t depth_clip_mode;     /* MTLDepthClipMode */
	float    depth_bias;
	float    depth_slope_scale;
	float    depth_bias_clamp;
	float    line_width;
	az_ds_t *ds_state;
	uint32_t stencil_front_ref;
	uint32_t stencil_back_ref;
	float    blend_color[4];
	uint32_t visibility_mode;     /* MTLVisibilityResultMode */
	uint32_t pad;
	uint64_t visibility_offset;
} az_raster_ds_state_t;

typedef struct az_cmd_set_raster_ds {
	az_cmd_hdr_t         hdr;
	az_raster_ds_state_t state;
} az_cmd_set_raster_ds_t;

/* 紧凑槽位绑定条目（仅对发生变动的脏槽发射） */
typedef enum az_bind_kind {
	AZ_BIND_NONE         = 0,
	AZ_BIND_BUFFER       = 1,
	AZ_BIND_INLINE_BYTES = 2,
	AZ_BIND_TEXTURE      = 3,
	AZ_BIND_SAMPLER      = 4,
} az_bind_kind_t;

typedef struct az_bind_entry {
	uint8_t  stage;       /* az_bind_stage_t */
	uint8_t  kind;        /* az_bind_kind_t */
	uint16_t slot;        /* Metal 索引 0..127 */
	uint32_t length;      /* AZ_BIND_INLINE_BYTES=字节长度；AZ_BIND_NONE=解绑槽位类别(AZ_BIND_BUFFER/TEXTURE/SAMPLER，0=兼容全清) */
	void *   ptr;         /* az_buf_t* / const void* (arena 指针) / az_tex_t* / az_samp_t* */
	uint64_t offset;      /* buffer offset；sampler 时打包 lod_min/lod_max (2×float) */
} az_bind_entry_t;

typedef struct az_cmd_set_bindings {
	az_cmd_hdr_t    hdr;
	uint32_t        count;
	uint32_t        pad;
	az_bind_entry_t entries[1]; /* 柔性数组，按 count 扩展 */
} az_cmd_set_bindings_t;

typedef struct az_cmd_draw {
	az_cmd_hdr_t hdr;
	uint32_t     primitive;
	uint32_t     vertex_start;
	uint32_t     vertex_count;
	uint32_t     instance_count;
	uint32_t     base_instance;
	uint32_t     pad;
} az_cmd_draw_t;

typedef struct az_cmd_draw_indexed {
	az_cmd_hdr_t hdr;
	uint32_t     primitive;
	uint32_t     index_count;
	uint32_t     index_type;      /* 0=UInt16, 1=UInt32 */
	uint32_t     instance_count;
	int32_t      base_vertex;
	uint32_t     base_instance;
	az_buf_t *   index_buf;
	uint64_t     index_offset;
} az_cmd_draw_indexed_t;

typedef struct az_cmd_draw_indirect {
	az_cmd_hdr_t hdr;
	uint32_t     primitive;
	uint32_t     is_indexed;
	uint32_t     index_type;
	uint32_t     pad;
	az_buf_t *   indirect_buf;
	uint64_t     indirect_offset;
	az_buf_t *   index_buf;
	uint64_t     index_offset;
} az_cmd_draw_indirect_t;

typedef struct az_cmd_bind_compute_pso {
	az_cmd_hdr_t      hdr;
	az_compute_pso_t *pso;
} az_cmd_bind_compute_pso_t;

typedef struct az_cmd_set_tg_memory {
	az_cmd_hdr_t hdr;
	uint32_t     slot;
	uint32_t     length;
} az_cmd_set_tg_memory_t;

typedef struct az_cmd_dispatch {
	az_cmd_hdr_t hdr;
	uint32_t     is_threads; /* 0=dispatchThreadgroups, 1=dispatchThreads */
	uint32_t     pad;
	uint32_t     grid[3];
	uint32_t     tg[3];
} az_cmd_dispatch_t;

typedef struct az_cmd_dispatch_indirect {
	az_cmd_hdr_t hdr;
	az_buf_t *   indirect_buf;
	uint64_t     indirect_offset;
	uint32_t     tg[3];
	uint32_t     pad;
} az_cmd_dispatch_indirect_t;

typedef struct az_cmd_blit_fill {
	az_cmd_hdr_t hdr;
	az_buf_t *   dst_buf;
	uint64_t     offset;
	uint64_t     length;
	uint32_t     value8;
	uint32_t     pad;
} az_cmd_blit_fill_t;

typedef struct az_cmd_blit_copy_buf {
	az_cmd_hdr_t hdr;
	az_buf_t *   src_buf;
	uint64_t     src_offset;
	az_buf_t *   dst_buf;
	uint64_t     dst_offset;
	uint64_t     size;
} az_cmd_blit_copy_buf_t;

typedef struct az_cmd_blit_copy_tex {
	az_cmd_hdr_t hdr;
	az_tex_t *   src_tex;
	uint32_t     src_slice;
	uint32_t     src_level;
	uint32_t     src_origin[3];
	uint32_t     size[3];
	az_tex_t *   dst_tex;
	uint32_t     dst_slice;
	uint32_t     dst_level;
	uint32_t     dst_origin[3];
	uint32_t     pad;
} az_cmd_blit_copy_tex_t;

typedef struct az_cmd_blit_buf_tex {
	az_cmd_hdr_t hdr;
	az_buf_t *   buf;
	uint64_t     buf_offset;
	uint64_t     bytes_per_row;
	uint64_t     bytes_per_image;
	az_tex_t *   tex;
	uint32_t     slice;
	uint32_t     level;
	uint32_t     origin[3];
	uint32_t     size[3];
} az_cmd_blit_buf_tex_t;

typedef struct az_cmd_blit_gen_mips {
	az_cmd_hdr_t hdr;
	az_tex_t *   tex;
} az_cmd_blit_gen_mips_t;

typedef struct az_cmd_event_op {
	az_cmd_hdr_t hdr;
	az_event_t * event;
	uint64_t     value;
} az_cmd_event_op_t;

typedef struct az_cmd_fence_op {
	az_cmd_hdr_t hdr;
	az_fence_t * fence;
	uint32_t     stages;
	uint32_t     pad;
} az_cmd_fence_op_t;

typedef struct az_cmd_memory_barrier {
	az_cmd_hdr_t hdr;
	uint32_t     scope;
	uint32_t     after_stages;
	uint32_t     before_stages;
	uint32_t     pad;
} az_cmd_memory_barrier_t;

/* ---- 页链 Bump Arena（双通道：指令区 + 内联数据区，互不交错便于线性遍历） ---- */
typedef struct az_arena_chunk {
	struct az_arena_chunk *next;
	uint32_t               capacity;
	uint32_t               used;
	uint8_t                data[]; /* 16B 对齐起址 */
} az_arena_chunk_t;

typedef struct az_arena {
	az_arena_chunk_t *head;
	az_arena_chunk_t *cur;
	uint32_t          default_chunk_bytes;
	uint32_t          chunk_count;
	uint64_t          total_allocated_bytes;
} az_arena_t;

/* ---- 状态跟踪器（内置脏位剪枝，Render/Compute 零锁复用） ---- */
typedef struct az_slot_buf {
	uint8_t     kind;    /* AZ_BIND_NONE / AZ_BIND_BUFFER / AZ_BIND_INLINE_BYTES */
	uint8_t     pad[3];
	uint32_t    length;  /* 仅 inline bytes 有效 */
	const void *ptr;     /* az_buf_t* 或 inline arena 指针 */
	uint64_t    offset;
} az_slot_buf_t;

typedef struct az_slot_samp {
	az_samp_t *samp;
	float      lod_min;
	float      lod_max;
} az_slot_samp_t;

typedef struct az_stage_bindings {
	az_slot_buf_t  bufs[AZ_MAX_BUFFER_SLOTS];
	az_tex_t *     texs[AZ_MAX_TEXTURE_SLOTS];
	az_slot_samp_t samps[AZ_MAX_SAMPLER_SLOTS];
	uint32_t       dirty_buf_mask;
	uint64_t       dirty_tex_mask[2]; /* 128 位掩码覆盖 0..127 */
	uint32_t       dirty_samp_mask;
} az_stage_bindings_t;

#define AZ_DIRTY_PSO        (1u << 0)
#define AZ_DIRTY_VIEWPORT   (1u << 1)
#define AZ_DIRTY_SCISSOR    (1u << 2)
#define AZ_DIRTY_RASTER_DS  (1u << 3)
#define AZ_DIRTY_BINDINGS   (1u << 4)

typedef struct az_render_tracker {
	az_cmd_begin_render_pass_t *active_rp;
	az_render_pso_t *           pso;
	az_viewport_desc_t   viewports[AZ_MAX_VIEWPORTS];
	uint32_t             viewport_count;
	az_scissor_desc_t    scissors[AZ_MAX_SCISSORS];
	uint32_t             scissor_count;
	az_raster_ds_state_t raster_ds;
	az_stage_bindings_t  vs;
	az_stage_bindings_t  fs;
	uint32_t             dirty_flags;
	uint16_t             memoryless_att_mask; /* bit0..7=color[0..7], bit8=depth, bit9=stencil */
	uint8_t              has_viewport;
	uint8_t              has_scissor;
	uint8_t              active;
	uint8_t              pad[3];
} az_render_tracker_t;

typedef struct az_compute_tracker {
	az_compute_pso_t *  pso;
	az_stage_bindings_t cs;
	uint32_t            tg_mem_len[AZ_MAX_TG_MEM_SLOTS];
	uint32_t            dirty_tg_mask;
	uint32_t            dirty_flags;
	uint8_t             active;
	uint8_t             pad[3];
} az_compute_tracker_t;

typedef struct az_cmd_stream_stats {
	uint32_t cmd_count;
	uint32_t render_passes;
	uint32_t draws;
	uint32_t dispatches;
	uint32_t blits;
	uint32_t pruned_calls;
	uint64_t cmd_bytes;
	uint64_t inline_bytes;
} az_cmd_stream_stats_t;

struct az_cmd_stream {
	az_arena_t            cmd_arena;    /* 纯指令流页链（每页仅含紧邻 az_cmd_hdr_t 包） */
	az_arena_t            data_arena;   /* setBytes 内联切片页链（16B 对齐） */
	az_render_tracker_t   render;
	az_compute_tracker_t  compute;
	az_cmd_stream_stats_t stats;
	bool                  has_error;
	char                  error_msg[192];
};

typedef struct az_cmd_stream_iter {
	const az_arena_chunk_t *chunk;
	uint32_t                offset;
} az_cmd_stream_iter_t;

/* ---- 命令流生命周期与池化复用 ---- */
void az_cmd_stream_init(az_cmd_stream_t *s, uint32_t chunk_bytes);
void az_cmd_stream_reset(az_cmd_stream_t *s); /* 归零但保留页链，后续录制 0 malloc */
void az_cmd_stream_destroy(az_cmd_stream_t *s);
void az_cmd_stream_fail(az_cmd_stream_t *s, const char *reason);

/* ---- Render Pass 录制 API（全部 O(1) 零锁，冗余调用自动剪枝） ---- */
int  az_cmd_begin_render_pass(az_cmd_stream_t *s, const az_cmd_begin_render_pass_t *pass_template);
void az_cmd_set_pass_memoryless_mask(az_cmd_stream_t *s, uint16_t memoryless_att_mask);
int  az_cmd_end_render_pass(az_cmd_stream_t *s);
void az_cmd_set_color_store_action(az_cmd_stream_t *s, uint32_t index, uint32_t store_action);
void az_cmd_set_depth_store_action(az_cmd_stream_t *s, uint32_t store_action);
void az_cmd_set_stencil_store_action(az_cmd_stream_t *s, uint32_t store_action);
void az_cmd_set_render_pso(az_cmd_stream_t *s, az_render_pso_t *pso);
void az_cmd_set_viewports(az_cmd_stream_t *s, const az_viewport_desc_t *vps, uint32_t count);
void az_cmd_set_scissors(az_cmd_stream_t *s, const az_scissor_desc_t *scs, uint32_t count);
void az_cmd_set_cull_mode(az_cmd_stream_t *s, uint32_t cull_mode);
void az_cmd_set_front_winding(az_cmd_stream_t *s, uint32_t winding);
void az_cmd_set_fill_mode(az_cmd_stream_t *s, uint32_t fill_mode);
void az_cmd_set_depth_clip_mode(az_cmd_stream_t *s, uint32_t clip_mode);
void az_cmd_set_depth_bias(az_cmd_stream_t *s, float bias, float slope, float clamp);
void az_cmd_set_line_width(az_cmd_stream_t *s, float width);
void az_cmd_set_depth_stencil(az_cmd_stream_t *s, az_ds_t *ds);
void az_cmd_set_stencil_ref(az_cmd_stream_t *s, uint32_t front_ref, uint32_t back_ref);
void az_cmd_set_blend_color(az_cmd_stream_t *s, float r, float g, float b, float a);
void az_cmd_set_visibility_mode(az_cmd_stream_t *s, uint32_t mode, uint64_t offset);

void az_cmd_set_buffer(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_buf_t *buf, uint64_t offset);
void az_cmd_set_buffer_offset(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, uint64_t offset);
int  az_cmd_set_bytes(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, const void *bytes, uint32_t length);
void az_cmd_set_texture(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_tex_t *tex);
void az_cmd_set_sampler(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_samp_t *samp, float lod_min, float lod_max);

int  az_cmd_draw(az_cmd_stream_t *s, uint32_t primitive, uint32_t vertex_start, uint32_t vertex_count,
    uint32_t instance_count, uint32_t base_instance);
int  az_cmd_draw_indexed(az_cmd_stream_t *s, uint32_t primitive, uint32_t index_count, uint32_t index_type,
    az_buf_t *index_buf, uint64_t index_offset, uint32_t instance_count, int32_t base_vertex, uint32_t base_instance);
int  az_cmd_draw_indirect(az_cmd_stream_t *s, uint32_t primitive, bool is_indexed, uint32_t index_type,
    az_buf_t *indirect_buf, uint64_t indirect_offset, az_buf_t *index_buf, uint64_t index_offset);

/* ---- Compute 录制 API ---- */
int  az_cmd_begin_compute(az_cmd_stream_t *s);
int  az_cmd_end_compute(az_cmd_stream_t *s);
void az_cmd_set_compute_pso(az_cmd_stream_t *s, az_compute_pso_t *pso);
void az_cmd_set_tg_memory(az_cmd_stream_t *s, uint32_t slot, uint32_t length);
int  az_cmd_dispatch(az_cmd_stream_t *s, bool is_threads, const uint32_t grid[3], const uint32_t tg[3]);
int  az_cmd_dispatch_indirect(az_cmd_stream_t *s, az_buf_t *indirect_buf, uint64_t offset, const uint32_t tg[3]);

/* ---- Blit 录制 API ---- */
int  az_cmd_blit_fill(az_cmd_stream_t *s, az_buf_t *dst, uint64_t offset, uint64_t length, uint8_t value);
int  az_cmd_blit_copy_buf(az_cmd_stream_t *s, az_buf_t *src, uint64_t src_off,
    az_buf_t *dst, uint64_t dst_off, uint64_t size);
int  az_cmd_blit_copy_tex(az_cmd_stream_t *s, az_tex_t *src, uint32_t src_slice, uint32_t src_level,
    const uint32_t src_origin[3], const uint32_t size[3],
    az_tex_t *dst, uint32_t dst_slice, uint32_t dst_level, const uint32_t dst_origin[3]);
int  az_cmd_blit_buf_to_tex(az_cmd_stream_t *s, az_buf_t *src, uint64_t src_off, uint64_t row_bytes, uint64_t img_bytes,
    const uint32_t size[3], az_tex_t *dst, uint32_t dst_slice, uint32_t dst_level, const uint32_t dst_origin[3]);
int  az_cmd_blit_tex_to_buf(az_cmd_stream_t *s, az_tex_t *src, uint32_t src_slice, uint32_t src_level,
    const uint32_t src_origin[3], const uint32_t size[3],
    az_buf_t *dst, uint64_t dst_off, uint64_t row_bytes, uint64_t img_bytes);
int  az_cmd_blit_gen_mips(az_cmd_stream_t *s, az_tex_t *tex);

/* ---- 同步原语录制 API ---- */
int  az_cmd_signal_event(az_cmd_stream_t *s, az_event_t *ev, uint64_t value);
int  az_cmd_wait_event(az_cmd_stream_t *s, az_event_t *ev, uint64_t value);
int  az_cmd_update_fence(az_cmd_stream_t *s, az_fence_t *fence, uint32_t stages);
int  az_cmd_wait_fence(az_cmd_stream_t *s, az_fence_t *fence, uint32_t stages);
int  az_cmd_memory_barrier(az_cmd_stream_t *s, uint32_t scope, uint32_t after_stages, uint32_t before_stages);

/* ---- 遍历与宿主机可读导出 ---- */
void                az_cmd_stream_iter_begin(const az_cmd_stream_t *s, az_cmd_stream_iter_t *it);
const az_cmd_hdr_t *az_cmd_stream_iter_next(az_cmd_stream_iter_t *it);
const char         *az_cmd_op_name(uint16_t op);
size_t              az_cmd_stream_dump_text(const az_cmd_stream_t *s, char *out, size_t cap);
size_t              az_cmd_stream_dump_json(const az_cmd_stream_t *s, char *out, size_t cap);

/* ---- 三大 App 兼容纯 C 共享逻辑（单一事实源，供 ObjC 前端与宿主机回归直测） ---- */
typedef struct az_iosurf_raw_plane {
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint64_t rel_offset;                    /* 相对 base 的偏移；未知/未 lock 时填 UINT64_MAX */
} az_iosurf_raw_plane_t;

typedef struct az_iosurf_raw_query {
	uint32_t              surface_id;
	uint32_t              fourcc;
	uint32_t              plane_count;      /* 0=单平面, 1..4=多平面 (NV12=2, I420=3) */
	uint32_t              full_width;
	uint32_t              full_height;
	uint32_t              full_bytes_per_row;
	uint64_t              alloc_size;
	void *                base_cpu;
	az_iosurf_raw_plane_t planes[AZ_MAX_IOSURFACE_PLANES];
} az_iosurf_raw_query_t;

bool     az_cmd_resolve_iosurface_plane(const az_iosurf_raw_query_t *q, uint32_t plane, az_iosurface_desc_t *out);
void     az_cmd_compute_threadgroups(bool is_threads, const uint32_t grid[3], const uint32_t tg[3], uint32_t out_groups[3]);
size_t   az_cmd_format_msl_std_flag(uint32_t lang_version, char *out, size_t out_size);
uint32_t az_cmd_tex_swizzle_key(uint8_t has_swizzle, const uint8_t swizzle_rgba[4]);
uint32_t az_cmd_default_sample_positions(uint32_t sample_count, float *out_xy_pairs);
bool     az_cmd_standalone_process_allowed(const char *proc_name, const char *exec_path,
             const char *env_az_metal, const char *bootargs);
bool     az_cmd_convert_ycbcr420_to_rgba8(uint32_t pixel_format, uint8_t bt709, uint8_t full_range,
             uint32_t width, uint32_t height,
             const uint8_t *y_plane, size_t y_stride,
             const uint8_t *uv_plane, size_t uv_stride, uint32_t uv_width, uint32_t uv_height,
             uint8_t *dst_rgba);

/* ---- 非 64B 对齐 IOSurface Shadow 判定、差分合并回写、NoCopy 纹理步距解析与设备级只读 Shadow/YCbCr LRU 缓存 ---- */
bool     az_cmd_iosurface_needs_shadow(uint32_t row_bytes, uint64_t plane_offset,
             uint32_t width, uint32_t height, uint32_t bpp, uint64_t alloc_size);
bool     az_cmd_shadow_merge_diff(uint8_t *dst_surface, const uint8_t *gpu_now, const uint8_t *base_snap,
             uint32_t width_bytes, uint32_t height, size_t surf_stride, size_t buf_stride);
bool     az_cmd_resolve_nocopy_tex_pitch(uint32_t width, uint32_t height, uint32_t bpp,
             uint64_t length, uint64_t *out_pitch);
bool     az_cmd_resolve_cb_retained_refs(bool requested_retained);
bool     az_cmd_should_wait_scheduled_after_submit(bool is_backboardd, bool has_wait_event,
             bool sched_already_done);
bool     az_cmd_is_memoryless_resource_options(uint32_t resource_options);
void     az_cmd_normalize_memoryless_actions(bool is_memoryless, uint32_t *io_load_action,
             uint32_t *io_store_action);
bool     az_cmd_should_count_iosurface_use(bool is_backboardd);

#define AZ_SHADOW_CACHE_CAP 32u

typedef struct az_shadow_cache_entry {
	uint8_t  in_use;
	uint8_t  is_ycbcr;
	uint8_t  plane;
	uint8_t  _pad0;
	uint32_t surface_id;
	uint32_t pixel_format;
	uint32_t width;
	uint32_t height;
	uint32_t seed;
	uint64_t lru_tick;
	void *   tex_handle;
} az_shadow_cache_entry_t;

typedef struct az_shadow_cache {
	az_shadow_cache_entry_t entries[AZ_SHADOW_CACHE_CAP];
	uint64_t                tick;
	uint64_t                hits;
	uint64_t                misses;
} az_shadow_cache_t;

void    *az_shadow_cache_lookup(az_shadow_cache_t *c, uint32_t surface_id, uint32_t pixel_format,
             uint32_t width, uint32_t height, uint8_t plane, uint8_t is_ycbcr, uint32_t cur_seed,
             bool *out_seed_match);
void     az_shadow_cache_store(az_shadow_cache_t *c, uint32_t surface_id, uint32_t pixel_format,
             uint32_t width, uint32_t height, uint8_t plane, uint8_t is_ycbcr, uint32_t seed,
             void *tex_handle, void **out_evicted);
void     az_shadow_cache_update_seed(az_shadow_cache_t *c, void *tex_handle, uint32_t new_seed);
void    *az_shadow_cache_invalidate_handle(az_shadow_cache_t *c, void *tex_handle);
uint32_t az_shadow_cache_clear(az_shadow_cache_t *c, void **out_handles, uint32_t max_handles);

#ifdef __cplusplus
}
#endif

#endif /* AZ_CMD_STREAM_H */
