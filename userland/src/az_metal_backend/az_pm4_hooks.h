/*
 * AdrenoZero-Metal M3-Beta 3D / Compute PM4 发射器内部契约接口 (az_pm4_hooks.h)
 * 100% 洁净室 MIT 纯 C 实现。
 */
#ifndef AZ_PM4_HOOKS_H
#define AZ_PM4_HOOKS_H

#include "../az_metal_frontend/az_cmd_stream.h"
#include "az_core_mem.h"
#include "az_screen_sample.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct az_batch_ctx az_batch_ctx_t;

/* Run a standalone hardware self-test with the normal BO and fence lifetime. */
int az_selftest_submit_batch(az_dev_t *dev, int (*record)(az_batch_ctx_t *, void *), void *arg);

/* 由 az_queue_exec 实现的批处理 BO/命令流收集器接口，供 R2D / 3D / Compute 发射器共享 */
int  az_batch_reserve_dw(az_batch_ctx_t *ctx, uint32_t need_dw);
int  az_batch_add_bo(az_batch_ctx_t *ctx, uint32_t bo_handle);
int  az_batch_add_bo_rw(az_batch_ctx_t *ctx, uint32_t bo_handle, bool write);
void az_batch_touch_buf(az_batch_ctx_t *ctx, az_buf_t *buf);
void az_batch_touch_tex(az_batch_ctx_t *ctx, az_tex_t *tex);
void az_batch_mark_rotated_image_store(az_batch_ctx_t *ctx, az_tex_t *tex);
int az_pm4_mip_box(az_batch_ctx_t *ctx, az_tex_t *tex, uint32_t end_level);
uint64_t az_mip_box_levels_encoded(void);
int  az_batch_flush(az_batch_ctx_t *ctx, uint32_t *out_fence);
void az_batch_ensure_r2d_preamble(az_batch_ctx_t *ctx);
void az_batch_r2d_barrier(az_batch_ctx_t *ctx);
void az_batch_end_r2d_if_active(az_batch_ctx_t *ctx);
int  az_batch_upload_bytes(az_batch_ctx_t *ctx, const void *data, uint32_t size, uint32_t align,
    uint64_t *out_iova);
/* data is an immutable setBytes snapshot. Writable shader storage must use
 * a private copy. Short constants occupy a zero-padded 64-byte slot. */
int  az_batch_upload_inline(az_batch_ctx_t *ctx, const void *data, uint32_t size,
    bool read_only, uint64_t *out_iova);

az_gpu_t *az_batch_gpu(az_batch_ctx_t *ctx);
az_dev_t *az_batch_dev(az_batch_ctx_t *ctx);
az_tex_t *az_batch_screen_scratch(az_batch_ctx_t *ctx, const az_tex_t *transient);
bool az_can_bin_screen(uint32_t draws);
az_buf_t *az_batch_screen_vsc(az_batch_ctx_t *ctx, uint32_t draws, bool timing_route, uint32_t *sample_cookie);
bool az_can_bin_app(uint32_t draws);
az_buf_t *az_batch_app_vsc(az_batch_ctx_t *ctx, uint32_t draws);
void az_batch_note_screen_vsc(az_batch_ctx_t *ctx, uint32_t sample_cookie, uint32_t phase_slot,
    const az_screen_sample_t *draws);
az_screen_sample_t *az_batch_screen_sample(az_batch_ctx_t *ctx);
void az_batch_note_screen_io(az_batch_ctx_t *ctx, const az_tex_t *tex,
    bool full_load, bool full_store, uint32_t first_flush_seq);
void      az_batch_get_scratch_descs(az_batch_ctx_t *ctx, uint32_t **out_uav,
              uint32_t **out_tex, uint32_t **out_samp);

/* M4 GMEM 多 Tile 重放捕获与跨批 BO/UploadSeg 状态快照接口 */
int      az_batch_begin_capture(az_batch_ctx_t *ctx, uint32_t init_dw);
int      az_batch_end_capture(az_batch_ctx_t *ctx, uint32_t **out_dw, uint32_t *out_count);
/* Read-only until the next begin_capture or batch destruction. */
int      az_batch_end_capture_view(az_batch_ctx_t *ctx, const uint32_t **out_dw, uint32_t *out_count);
uint32_t az_batch_get_flush_seq(const az_batch_ctx_t *ctx);
void     az_batch_mark_gmem_exit(az_batch_ctx_t *ctx, uint32_t restore_dw);
bool     az_batch_take_gmem_exit(az_batch_ctx_t *ctx, uint32_t *restore_dw);
bool     az_batch_needs_flush_for(const az_batch_ctx_t *ctx, uint32_t need_dw);
int      az_batch_snapshot_refs(const az_batch_ctx_t *ctx, uint32_t *out_bos, uint32_t max_bos,
             uint32_t *out_bo_count, uint32_t *out_upload_mask);
int      az_batch_snapshot_refs_rw(const az_batch_ctx_t *ctx, uint32_t *out_bos, uint32_t *out_flags,
             uint32_t max_bos, uint32_t *out_bo_count, uint32_t *out_upload_mask);
int      az_batch_restore_refs(az_batch_ctx_t *ctx, const uint32_t *bos, uint32_t bo_count,
             uint32_t upload_mask);
int      az_batch_restore_refs_rw(az_batch_ctx_t *ctx, const uint32_t *bos, const uint32_t *flags,
             uint32_t bo_count, uint32_t upload_mask);
void     az_batch_set_upload_pin(az_batch_ctx_t *ctx, bool pinned);

/* The last scissor runs in a shared tile draw list. Earlier commands remain
 * in the unconditional prefix if a long pass exhausts this bounded history. */
#define AZ_TILE_TAIL_RUNS 32u
#define AZ_TILE_DRAW_CUTS 96u
#define AZ_TILE_MAX_SPLITS 16u
typedef struct az_tile_draw_tail {
	struct {
		az_scissor_desc_t scissor;
		uint32_t end_dw;
	} runs[AZ_TILE_TAIL_RUNS];
	uint32_t next, count, prefix_dw;
	/* Packet boundaries in the shared draw IB. Intermediate state updates
	 * always run, including those made by a draw outside the current tile. */
	struct {
		az_scissor_desc_t scissor;
		uint32_t first_dw, end_dw, draws;
		bool only_scratch;
	} cuts[AZ_TILE_DRAW_CUTS];
	uint32_t cut_count;
	bool collect_cuts;
	/* The last packet that may read the memoryless second attachment on each
	 * tile. Zero columns disables this proof, including previously seen cuts. */
	uint32_t scratch_cols, scratch_rows, tile_width, tile_height;
	uint32_t last_scratch_read[8];
} az_tile_draw_tail_t;

/* RenderPass framebuffer_fetch (fb_read) 描述符重写上下文（支持片上 GMEM TILE6_2 与 Sysmem 单层视图） */
typedef struct az_fb_read_ctx {
	const az_cmd_begin_render_pass_t *rp;
	bool     is_gmem;
	bool     binning_only;
	bool     color0_ready_at_tile_start;
	uint64_t gmem_base;
	uint32_t fb_w;
	uint32_t fb_h;
	uint32_t tile_w;
	uint32_t color_gmem_off[AZ_MAX_COLOR_ATTACHMENTS];
	az_tile_draw_tail_t *draw_tail;
	az_screen_sample_t *screen_sample;
	const az_scissor_desc_t *scratch_read_scissor;
} az_fb_read_ctx_t;

/* M4 GMEM 裁剪与执行选项 */
#define AZ_GMEM_DAMAGE_RECTS 4u
typedef struct az_damage_rect {
	uint32_t x0, y0, x1, y1; /* Half-open framebuffer coordinates. */
} az_damage_rect_t;

/* One VSC pipe, with slots numbered in raster order. The effective word is
 * produced by the GPU and becomes all ones when either stream fills up. */
typedef struct az_gmem_tile_visibility {
	az_buf_t *buffer;
	uint32_t width, height, tile_w, tile_h, mask_offset;
	/* Optional per-slot GPU execution counters for the physical pixel test. */
	uint32_t mark_offset;
	/* Nonzero requests a new mask from this pass's own geometry. */
	uint32_t stream_pitch;
	/* Replay the complete draw list against this pass's primitive stream. */
	bool per_draw;
} az_gmem_tile_visibility_t;

typedef struct az_gmem_exec_opts {
	bool     has_fbfetch;
	bool     force_gmem;
	bool     has_dirty_rect;
	bool     tile_prefix_safe;
	bool     scratch_liveness;
	bool     screen_visibility;
	bool     app_visibility;
	/* A route timer needs the ordinary VSC stream, and confirmation that it ran. */
	bool     *timed_screen_binned;
	const az_scissor_desc_t *scratch_read_scissor;
	uint32_t dirty_x0;
	uint32_t dirty_y0;
	uint32_t dirty_x1;
	uint32_t dirty_y1;
	uint32_t region_count;
	const az_damage_rect_t *regions;
	/* Aligned bounds of writes to the only persistent color attachment. */
	const az_damage_rect_t *store0_bounds;
	const az_gmem_tile_visibility_t *visibility;
} az_gmem_exec_opts_t;

/* M4 3D 与 GMEM 分箱共享发射器接口 */
bool az_gmem_small_tune_candidate(const az_cmd_begin_render_pass_t *rp);
void az_pm4_apply_bind_entry(az_stage_bindings_t *dst, const az_bind_entry_t *e);
void az_pm4_emit_shared_3d_baseline(az_gpu_t *gpu);
/* Only adjacent draws within one replay share installed FS state. Compare the
 * final hardware words, including null descriptors, LOD and fb_read layout. */
typedef struct az_fs_table_cache {
	uint32_t tex_count, samp_count, tex_seq, samp_seq;
	uint32_t tex[4 * 16], samp[8 * 4];
} az_fs_table_cache_t;
/* Addresses installed by a single stage bind in this draw and command segment. */
typedef struct az_stage_buffers {
	uint64_t iova[AZ_MAX_BUFFER_SLOTS], length[AZ_MAX_BUFFER_SLOTS];
	uint32_t seq, slot_mask;
} az_stage_buffers_t;
int az_pm4_emit_stage_bindings_ex(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_stage_bindings_t *bindings, const void *compiled_shader_ptr,
    const az_fb_read_ctx_t *fb_ctx, az_fs_table_cache_t *cache, az_stage_buffers_t *buffers);
int az_pm4_emit_gfx_uavs(az_batch_ctx_t *ctx,
    const az_stage_bindings_t *vs_bind, const void *vs_shader, const az_stage_buffers_t *vs_buffers,
    const az_stage_bindings_t *fs_bind, const void *fs_shader, const az_stage_buffers_t *fs_buffers);
int az_pm4_3d_emit_attachments(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const uint32_t *gmem_color_offs, uint32_t gmem_depth_off, uint32_t gmem_stencil_off,
    bool is_gmem);
int az_pm4_3d_record_pass_draws(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, const az_fb_read_ctx_t *fb_ctx);
int az_exec_render_pass_gmem(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, uint32_t draw_count,
    const az_gmem_exec_opts_t *opts, bool *out_fallback_sysmem);

/* RenderPass / Compute 执行器状态机：消费完整 Pass，成功返回 0 */
int az_exec_render_pass(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr);
int az_exec_compute_pass(az_batch_ctx_t *ctx,
    az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr);

/* 自测专用只读 PSO 劫持钩子（平时为 NULL 零开销，避免在直接链接 libaz_ir3_compiler.a 时重定义强符号） */
typedef bool (*az_selftest_compute_pso_fn)(const az_compute_pso_t *pso,
    const void **out_cs, const az_compute_pso_desc_t **out_desc);
typedef bool (*az_selftest_render_pso_fn)(const az_render_pso_t *pso,
    const void **out_vs, const void **out_fs,
    const void **out_link, const az_render_pso_desc_t **out_desc);
void az_pm4_set_selftest_pso_hooks(az_selftest_compute_pso_fn cs_fn,
    az_selftest_render_pso_fn gfx_fn);

/* r472 轻载局部重绘 Sysmem/GMEM 在线 A/B：返回当前相位（0 = 轻载走 Sysmem，1 = 全部走 GMEM） */
uint32_t az_light_ab_phase(void);
/* r473：本线程上一个 RenderPass 的脏区千分比 / 上一个 GMEM Pass 实际搬运像素千分比 */
uint32_t az_last_pass_dirty_permille(void);
uint32_t az_gmem_last_moved_permille(void);
/* r474 Pass 级自适应选路：命令缓冲开始时收割已完成的实测，结束时为本线程在途实测绑定 fence */
void     az_tune_ticket_begin(az_dev_t *dev);
void     az_tune_ticket_end(int rc, uint32_t tail_fence);

#ifdef __cplusplus
}
#endif

#endif /* AZ_PM4_HOOKS_H */
