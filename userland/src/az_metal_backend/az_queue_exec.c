/*
 * AdrenoZero-Metal M3-Alpha 队列执行引擎、Fence/Event 同步与 R2D Blit 实现 (az_queue_exec.c)
 *
 * 架构职责：
 *   - Group 3 (az_queue_create/submit/wait/status/times) 与 Group 4 (az_fence/az_event)；
 *   - 单工作线程 (QOS_CLASS_USER_INTERACTIVE) 线性扫描 az_cmd_stream_t 并合并批处理发射 A740 PM4；
 *   - 独立完工观测线程严格按提交 FIFO 推进 Event、通知 on_completed（杜绝 present 撕裂/乱序）。
 */
#include "az_queue_exec.h"
#include "az_present_poll.h"
#include "az_a740_vsc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

static bool
az_metal_diag_enabled(void)
{
	static _Atomic int cached = -1;
	int v = atomic_load_explicit(&cached, memory_order_relaxed);
	if (v < 0) {
		const char *e = getenv("AZ_METAL_DIAG");
		v = (e != NULL && e[0] == '1' && e[1] == '\0') ? 1 : 0;
		atomic_store_explicit(&cached, v, memory_order_relaxed);
	}
	return v != 0;
}

static double
az_now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void
az_abs_timespec_ms(uint32_t timeout_ms, struct timespec *out_ts)
{
	clock_gettime(CLOCK_REALTIME, out_ts);
	uint64_t ns = (uint64_t)out_ts->tv_nsec + (uint64_t)(timeout_ms % 1000u) * 1000000ULL;
	out_ts->tv_sec += (time_t)(timeout_ms / 1000u) + (time_t)(ns / 1000000000ULL);
	out_ts->tv_nsec = (long)(ns % 1000000000ULL);
}

static void
az_abs_timespec_us(uint32_t timeout_us, struct timespec *out_ts)
{
	clock_gettime(CLOCK_REALTIME, out_ts);
	uint64_t ns = (uint64_t)out_ts->tv_nsec + (uint64_t)(timeout_us % 1000000u) * 1000ULL;
	out_ts->tv_sec += (time_t)(timeout_us / 1000000u) + (time_t)(ns / 1000000000ULL);
	out_ts->tv_nsec = (long)(ns % 1000000000ULL);
}

/* ============================================================================
 * Group 4: Fence 与 Event / SharedEvent
 * ============================================================================ */

az_fence_t *
az_fence_create(az_dev_t *dev)
{
	if (dev == NULL) {
		return NULL;
	}
	az_fence_t *f = (az_fence_t *)calloc(1, sizeof(*f));
	if (f == NULL) {
		return NULL;
	}
	atomic_init(&f->ref_count, 1u);
	f->dev = dev;
	pthread_mutex_init(&f->lock, NULL);
	return f;
}

void
az_fence_retain(az_fence_t *fence)
{
	if (fence != NULL) {
		atomic_fetch_add_explicit(&fence->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_fence_release(az_fence_t *fence)
{
	if (fence == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&fence->ref_count, 1u, memory_order_acq_rel) == 1u) {
		pthread_mutex_destroy(&fence->lock);
		free(fence);
	}
}

az_event_t *
az_event_create(az_dev_t *dev, bool is_shared)
{
	if (dev == NULL) {
		return NULL;
	}
	az_event_t *ev = (az_event_t *)calloc(1, sizeof(*ev));
	if (ev == NULL) {
		return NULL;
	}
	atomic_init(&ev->ref_count, 1u);
	ev->dev = dev;
	ev->is_shared = is_shared;
	pthread_mutex_init(&ev->lock, NULL);
	pthread_cond_init(&ev->cond, NULL);
	return ev;
}

void
az_event_retain(az_event_t *ev)
{
	if (ev != NULL) {
		atomic_fetch_add_explicit(&ev->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_event_release(az_event_t *ev)
{
	if (ev == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&ev->ref_count, 1u, memory_order_acq_rel) == 1u) {
		az_event_waiter_t *w = ev->waiters;
		while (w != NULL) {
			az_event_waiter_t *next = w->next;
			free(w);
			w = next;
		}
		pthread_cond_destroy(&ev->cond);
		pthread_mutex_destroy(&ev->lock);
		free(ev);
	}
}

uint64_t
az_event_signaled_value(const az_event_t *ev)
{
	if (ev == NULL) {
		return 0ULL;
	}
	az_event_t *mev = (az_event_t *)(uintptr_t)ev;
	pthread_mutex_lock(&mev->lock);
	uint64_t v = mev->signaled_value;
	pthread_mutex_unlock(&mev->lock);
	return v;
}

void
az_event_signal_cpu(az_event_t *ev, uint64_t value)
{
	if (ev == NULL) {
		return;
	}
	az_event_waiter_t *ready_head = NULL;
	pthread_mutex_lock(&ev->lock);
	if (value > ev->signaled_value) {
		ev->signaled_value = value;
	}
	const uint64_t cur = ev->signaled_value;
	az_event_waiter_t **pp = &ev->waiters;
	while (*pp != NULL) {
		az_event_waiter_t *w = *pp;
		if (cur >= w->target_value) {
			*pp = w->next;
			w->next = ready_head;
			ready_head = w;
		} else {
			pp = &w->next;
		}
	}
	pthread_cond_broadcast(&ev->cond);
	pthread_mutex_unlock(&ev->lock);

	while (ready_head != NULL) {
		az_event_waiter_t *w = ready_head;
		ready_head = w->next;
		if (w->cb != NULL) {
			w->cb(w->ctx, cur);
		}
		free(w);
	}
}

bool
az_event_wait_cpu(az_event_t *ev, uint64_t value, uint32_t timeout_ms)
{
	if (ev == NULL) {
		return false;
	}
	pthread_mutex_lock(&ev->lock);
	if (ev->signaled_value >= value) {
		pthread_mutex_unlock(&ev->lock);
		return true;
	}
	if (timeout_ms == 0u) {
		while (ev->signaled_value < value) {
			pthread_cond_wait(&ev->cond, &ev->lock);
		}
		pthread_mutex_unlock(&ev->lock);
		return true;
	}
	struct timespec ts;
	az_abs_timespec_ms(timeout_ms, &ts);
	while (ev->signaled_value < value) {
		int rc = pthread_cond_timedwait(&ev->cond, &ev->lock, &ts);
		if (rc == ETIMEDOUT) {
			break;
		}
	}
	const bool ok = (ev->signaled_value >= value);
	pthread_mutex_unlock(&ev->lock);
	return ok;
}

void
az_event_notify(az_event_t *ev, uint64_t value, az_event_notify_fn cb, void *ctx)
{
	if (ev == NULL || cb == NULL) {
		return;
	}
	pthread_mutex_lock(&ev->lock);
	if (ev->signaled_value >= value) {
		const uint64_t cur = ev->signaled_value;
		pthread_mutex_unlock(&ev->lock);
		cb(ctx, cur);
		return;
	}
	az_event_waiter_t *w = (az_event_waiter_t *)calloc(1, sizeof(*w));
	if (w == NULL) {
		pthread_mutex_unlock(&ev->lock);
		return;
	}
	w->target_value = value;
	w->cb = cb;
	w->ctx = ctx;
	w->next = ev->waiters;
	ev->waiters = w;
	pthread_mutex_unlock(&ev->lock);
}

/* ============================================================================
 * 批处理命令录制上下文 (az_batch_ctx) —— 对接 R2D / 3D / Compute
 * ============================================================================ */

#define AZ_BATCH_STACK_BOS        256u
#define AZ_BATCH_STACK_TOUCH      64u
#define AZ_BATCH_BO_HASH_SIZE     4096u
#define AZ_BATCH_BO_HASH_MAX_LOAD 3072u
#define AZ_BATCH_TOUCH_HASH_SIZE     512u
#define AZ_BATCH_TOUCH_HASH_MAX_LOAD 384u

struct az_batch_ctx {
	az_dev_t *dev;
	struct az_rotation_pass *rotation_pass;
	az_queue_t *queue;
	az_screen_sample_t *screen_sample;
	uint32_t previous_screen_bo, previous_screen_flush;
	uint32_t screen_loads, screen_stores, adjacent_reloads, same_submit_reloads;
	uint32_t upload_copies, upload_submissions;
	uint8_t *upload_tail_cpu;
	uint64_t upload_tail_iova;
	uint32_t upload_tail_bytes, upload_range_hits;
	/* Cleared on every submit or lock release, including an empty IB. */
	uint32_t inline_valid, inline_queries, inline_hits;
	uint64_t inline_saved_bytes;
	struct {
		const void *source;
		uint32_t length;
		uint64_t iova;
	} inline_slots[16];
	bool screen_io_seen, previous_screen_unsplit;
	bool      active;
	bool      r2d_active;
	bool      holds_cmd_lock;
	uint32_t  start_dw;
	uint32_t  last_fence;
	uint32_t  flush_seq;
	uint32_t  gmem_exit_end_dw;
	uint32_t  gmem_exit_restore_dw;
	uint32_t  upload_seg_mask;
	uint32_t  screen_present_mask;
	uint32_t  screen_direct_mask;
	uint8_t   screen_direct_slots[AZ_SCREEN_SHADOW_MAX];
	uint32_t  screen_direct_gens[AZ_SCREEN_SHADOW_MAX];
	uint8_t  *screen_surface_cpu[AZ_SCREEN_SHADOW_MAX];

	/* M4 GMEM 单次录制捕获状态（将 Draw PM4 暂存至堆缓冲，避免多 Tile 反复消耗 Upload Ring） */
	bool      capturing;
	void     *saved_cmd_ptr;
	uint32_t  saved_cmd_cap;
	uint32_t  saved_cmd_head;
	uint32_t *cap_buf;
	uint32_t  cap_cap_dw;
	uint32_t  capture_reuses, capture_begins;

	uint32_t  stack_bos[AZ_BATCH_STACK_BOS];
	uint32_t  stack_bo_flags[AZ_BATCH_STACK_BOS];
	uint32_t *bos;
	uint32_t *bo_flags;
	uint32_t  bo_count;
	uint32_t  bo_cap;
	/* One-based candidates in the submit array. Open-addressing hash with
	 * O(1) generation-stamped reset (zeroed on uint32 wrap) eliminates O(N) scans. */
	uint16_t  bo_hash_idx[AZ_BATCH_BO_HASH_SIZE];
	uint32_t  bo_hash_gen[AZ_BATCH_BO_HASH_SIZE];
	uint32_t  bo_hash_cur_gen;
	uint32_t  bo_hash_used;
	uint32_t  bo_lookups, bo_hint_hits;

	/* r468: 本批触碰的缓冲与纹理引用表，用于 flush 拿到 fence 后逐资源回填 last_gpu_fence */
	az_buf_t  *stack_touch_bufs[AZ_BATCH_STACK_TOUCH];
	az_tex_t  *stack_touch_texs[AZ_BATCH_STACK_TOUCH];
	az_buf_t **touch_bufs;
	az_tex_t **touch_texs;
	uint32_t   touch_buf_count;
	uint32_t   touch_buf_cap;
	uint32_t   touch_tex_count;
	uint32_t   touch_tex_cap;
	/* Open-addressing hash tables (512 slots each) with O(1) generation reset. */
	uint32_t   touch_buf_hash_idx[AZ_BATCH_TOUCH_HASH_SIZE];
	uint32_t   touch_buf_hash_gen[AZ_BATCH_TOUCH_HASH_SIZE];
	uint32_t   touch_buf_hash_cur_gen;
	uint32_t   touch_buf_hash_used;
	uint32_t   touch_tex_hash_idx[AZ_BATCH_TOUCH_HASH_SIZE];
	uint32_t   touch_tex_hash_gen[AZ_BATCH_TOUCH_HASH_SIZE];
	uint32_t   touch_tex_hash_cur_gen;
	uint32_t   touch_tex_hash_used;
	uint32_t   touch_queries, touch_hits;

	/* 环形 4x4MiB 满载溢出时的按需暂存 BO（避免 GMEM 捕获期回绕静默覆写前序 Draw 描述符） */
	az_bo_t   overflow_bos[16];
	uint32_t  overflow_bo_count;
	uint32_t  overflow_head;
	bool      pin_uploads;

	/* 纹理 replaceRegion 异步 Staging 节点（待当前 batch 提交拿到 fence 后回收 BO 与递减计数） */
	az_pending_tex_upload_t *staged_uploads_head;
	az_pending_tex_upload_t *staged_uploads_tail;
	bool                     owns_tex_drain_ref;

	/* M7-C: 每批复用的描述符暂存缓冲区，消除每 Draw/Dispatch 的栈上清零开销 */
	uint32_t  scratch_uav[64u * 16u];
	uint32_t  scratch_tex[AZ_MAX_TEXTURE_SLOTS * 16u];
	uint32_t  scratch_samp[AZ_MAX_SAMPLER_SLOTS * 4u];
};

static inline void
az_batch_bo_hash_reset(az_batch_ctx_t *ctx)
{
	ctx->bo_hash_cur_gen++;
	ctx->bo_hash_used = 0u;
	if (ctx->bo_hash_cur_gen == 0u) {
		memset(ctx->bo_hash_gen, 0, sizeof(ctx->bo_hash_gen));
		ctx->bo_hash_cur_gen = 1u;
	}
}

static inline void
az_batch_touch_buf_hash_reset(az_batch_ctx_t *ctx)
{
	ctx->touch_buf_hash_cur_gen++;
	ctx->touch_buf_hash_used = 0u;
	if (ctx->touch_buf_hash_cur_gen == 0u) {
		memset(ctx->touch_buf_hash_gen, 0, sizeof(ctx->touch_buf_hash_gen));
		ctx->touch_buf_hash_cur_gen = 1u;
	}
}

static inline void
az_batch_touch_tex_hash_reset(az_batch_ctx_t *ctx)
{
	ctx->touch_tex_hash_cur_gen++;
	ctx->touch_tex_hash_used = 0u;
	if (ctx->touch_tex_hash_cur_gen == 0u) {
		memset(ctx->touch_tex_hash_gen, 0, sizeof(ctx->touch_tex_hash_gen));
		ctx->touch_tex_hash_cur_gen = 1u;
	}
}

static void
az_batch_init(az_batch_ctx_t *ctx, az_dev_t *dev)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->dev = dev;
	ctx->bos = ctx->stack_bos;
	ctx->bo_flags = ctx->stack_bo_flags;
	ctx->bo_cap = AZ_BATCH_STACK_BOS;
	ctx->touch_bufs = ctx->stack_touch_bufs;
	ctx->touch_buf_cap = AZ_BATCH_STACK_TOUCH;
	ctx->touch_texs = ctx->stack_touch_texs;
	ctx->touch_tex_cap = AZ_BATCH_STACK_TOUCH;
	ctx->bo_hash_cur_gen = 1u;
	ctx->touch_buf_hash_cur_gen = 1u;
	ctx->touch_tex_hash_cur_gen = 1u;
}

static void
az_batch_commit_touched(az_batch_ctx_t *ctx, uint32_t fence, bool release_all)
{
	if (ctx == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < ctx->touch_buf_count; i++) {
		az_buf_t *b = ctx->touch_bufs[i];
		if (b != NULL) {
			if (fence != 0u) {
				az_fence_store_max(&b->last_gpu_fence, fence);
			}
			if (release_all) {
				az_buf_release(b);
				ctx->touch_bufs[i] = NULL;
			}
		}
	}
	for (uint32_t i = 0u; i < ctx->touch_tex_count; i++) {
		az_tex_t *t = ctx->touch_texs[i];
		if (t != NULL) {
			if (fence != 0u) {
				az_fence_store_max(&t->last_gpu_fence, fence);
				if (t->parent_tex != NULL) {
					az_fence_store_max(&t->parent_tex->last_gpu_fence, fence);
				}
				if (t->parent_buf != NULL) {
					az_fence_store_max(&t->parent_buf->last_gpu_fence, fence);
				}
			}
			if (release_all) {
				az_tex_release(t);
				ctx->touch_texs[i] = NULL;
			}
		}
	}
	if (release_all) {
		ctx->touch_buf_count = 0u;
		ctx->touch_tex_count = 0u;
		az_batch_touch_buf_hash_reset(ctx);
		az_batch_touch_tex_hash_reset(ctx);
	}
}

static inline uint32_t
az_touch_bucket(const void *object)
{
	uint64_t v = (uint64_t)((uintptr_t)object >> 4u);
	return (uint32_t)((v * 11400714819323198485ULL) >> 55) & (AZ_BATCH_TOUCH_HASH_SIZE - 1u);
}

static inline uint32_t
az_bo_hash_bucket(uint32_t bo_handle)
{
	return ((bo_handle * 2654435761u) >> 20) & (AZ_BATCH_BO_HASH_SIZE - 1u);
}

void
az_batch_touch_buf(az_batch_ctx_t *ctx, az_buf_t *buf)
{
	if (ctx == NULL || buf == NULL) {
		return;
	}
	const uint32_t cur_gen = ctx->touch_buf_hash_cur_gen;
	uint32_t slot = az_touch_bucket(buf);
	uint32_t empty_slot = AZ_BATCH_TOUCH_HASH_SIZE;
	ctx->touch_queries++;
	for (uint32_t probe = 0u; probe < AZ_BATCH_TOUCH_HASH_SIZE; probe++) {
		if (ctx->touch_buf_hash_gen[slot] != cur_gen) {
			empty_slot = slot;
			break;
		}
		const uint32_t idx = ctx->touch_buf_hash_idx[slot] - 1u;
		if (idx < ctx->touch_buf_count && ctx->touch_bufs[idx] == buf) {
			ctx->touch_hits++;
			return;
		}
		slot = (slot + 1u) & (AZ_BATCH_TOUCH_HASH_SIZE - 1u);
	}
	if (ctx->touch_buf_hash_used >= AZ_BATCH_TOUCH_HASH_MAX_LOAD) {
		for (uint32_t i = ctx->touch_buf_hash_used; i < ctx->touch_buf_count; i++) {
			if (ctx->touch_bufs[i] == buf) {
				return;
			}
		}
	}
	if (ctx->touch_buf_count >= ctx->touch_buf_cap) {
		uint32_t new_cap = (ctx->touch_buf_cap > 0u) ? (ctx->touch_buf_cap * 2u) : AZ_BATCH_STACK_TOUCH;
		az_buf_t **nb = (az_buf_t **)malloc((size_t)new_cap * sizeof(az_buf_t *));
		if (nb == NULL) {
			return;
		}
		if (ctx->touch_buf_count > 0u) {
			memcpy(nb, ctx->touch_bufs, (size_t)ctx->touch_buf_count * sizeof(az_buf_t *));
		}
		if (ctx->touch_bufs != ctx->stack_touch_bufs) {
			free(ctx->touch_bufs);
		}
		ctx->touch_bufs = nb;
		ctx->touch_buf_cap = new_cap;
	}
	az_buf_retain(buf);
	ctx->touch_bufs[ctx->touch_buf_count++] = buf;
	if (ctx->touch_buf_hash_used < AZ_BATCH_TOUCH_HASH_MAX_LOAD && empty_slot < AZ_BATCH_TOUCH_HASH_SIZE) {
		ctx->touch_buf_hash_gen[empty_slot] = cur_gen;
		ctx->touch_buf_hash_idx[empty_slot] = ctx->touch_buf_count;
		ctx->touch_buf_hash_used++;
	}
}

void
az_batch_touch_tex(az_batch_ctx_t *ctx, az_tex_t *tex)
{
	if (ctx == NULL || tex == NULL) {
		return;
	}
	const uint32_t cur_gen = ctx->touch_tex_hash_cur_gen;
	uint32_t slot = az_touch_bucket(tex);
	uint32_t empty_slot = AZ_BATCH_TOUCH_HASH_SIZE;
	ctx->touch_queries++;
	for (uint32_t probe = 0u; probe < AZ_BATCH_TOUCH_HASH_SIZE; probe++) {
		if (ctx->touch_tex_hash_gen[slot] != cur_gen) {
			empty_slot = slot;
			break;
		}
		const uint32_t idx = ctx->touch_tex_hash_idx[slot] - 1u;
		if (idx < ctx->touch_tex_count && ctx->touch_texs[idx] == tex) {
			ctx->touch_hits++;
			return;
		}
		slot = (slot + 1u) & (AZ_BATCH_TOUCH_HASH_SIZE - 1u);
	}
	if (ctx->touch_tex_hash_used >= AZ_BATCH_TOUCH_HASH_MAX_LOAD) {
		for (uint32_t i = ctx->touch_tex_hash_used; i < ctx->touch_tex_count; i++) {
			if (ctx->touch_texs[i] == tex) {
				return;
			}
		}
	}
	if (ctx->touch_tex_count >= ctx->touch_tex_cap) {
		uint32_t new_cap = (ctx->touch_tex_cap > 0u) ? (ctx->touch_tex_cap * 2u) : AZ_BATCH_STACK_TOUCH;
		az_tex_t **nt = (az_tex_t **)malloc((size_t)new_cap * sizeof(az_tex_t *));
		if (nt == NULL) {
			return;
		}
		if (ctx->touch_tex_count > 0u) {
			memcpy(nt, ctx->touch_texs, (size_t)ctx->touch_tex_count * sizeof(az_tex_t *));
		}
		if (ctx->touch_texs != ctx->stack_touch_texs) {
			free(ctx->touch_texs);
		}
		ctx->touch_texs = nt;
		ctx->touch_tex_cap = new_cap;
	}
	az_tex_retain(tex);
	ctx->touch_texs[ctx->touch_tex_count++] = tex;
	if (ctx->touch_tex_hash_used < AZ_BATCH_TOUCH_HASH_MAX_LOAD && empty_slot < AZ_BATCH_TOUCH_HASH_SIZE) {
		ctx->touch_tex_hash_gen[empty_slot] = cur_gen;
		ctx->touch_tex_hash_idx[empty_slot] = ctx->touch_tex_count;
		ctx->touch_tex_hash_used++;
	}
}

static void
az_batch_lock_cmd(az_batch_ctx_t *ctx)
{
	if (ctx != NULL && ctx->dev != NULL && !ctx->holds_cmd_lock) {
		pthread_mutex_lock(&ctx->dev->cmd_lock);
		ctx->holds_cmd_lock = true;
	}
}

static void
az_batch_unlock_cmd(az_batch_ctx_t *ctx)
{
	if (ctx != NULL && ctx->dev != NULL && ctx->holds_cmd_lock) {
		ctx->upload_tail_bytes = 0u;
		ctx->inline_valid = 0u;
		ctx->holds_cmd_lock = false;
		pthread_mutex_unlock(&ctx->dev->cmd_lock);
	}
}

static int az_batch_flush_ex(az_batch_ctx_t *ctx, uint32_t *out_fence, bool keep_lock);

/* Report the first few real inputs of each kind to the BootOnce trace. */
static void
az_note_empty_ib(bool wrapping, const az_batch_ctx_t *ctx)
{
	static _Atomic unsigned samples[2];
	_Atomic unsigned *count = &samples[wrapping ? 1 : 0];
	if (atomic_load_explicit(count, memory_order_relaxed) < 6u &&
	    atomic_fetch_add_explicit(count, 1u, memory_order_relaxed) < 6u) {
		fprintf(stderr, "[az-empty-ib] pid=%d wrap=%u start=%u bos=%u pin=%u\n",
		    (int)getpid(), (unsigned)wrapping, ctx->start_dw, ctx->bo_count,
		    (unsigned)ctx->pin_uploads);
	}
}

static void
az_batch_destroy(az_batch_ctx_t *ctx)
{
	if (ctx->capturing && ctx->dev != NULL) {
		ctx->dev->gpu.cmd_bo.cpu_ptr = ctx->saved_cmd_ptr;
		ctx->dev->gpu.cmd_cap_dw = ctx->saved_cmd_cap;
		ctx->dev->gpu.cmd_head_dw = ctx->saved_cmd_head;
		ctx->capturing = false;
	}
	if (ctx->cap_buf != NULL) {
		free(ctx->cap_buf);
		ctx->cap_buf = NULL;
	}
	if (ctx->capture_begins) {
		atomic_fetch_add_explicit(&ctx->dev->capture_reuses, ctx->capture_reuses, memory_order_relaxed);
		atomic_fetch_add_explicit(&ctx->dev->capture_begins, ctx->capture_begins, memory_order_relaxed);
	}
	if (ctx->bos != NULL && ctx->bos != ctx->stack_bos) {
		free(ctx->bos);
	}
	if (ctx->bo_flags != NULL && ctx->bo_flags != ctx->stack_bo_flags) {
		free(ctx->bo_flags);
	}
	ctx->bos = NULL;
	ctx->bo_flags = NULL;
	az_batch_commit_touched(ctx, ctx->last_fence, true);
	if (ctx->touch_bufs != NULL && ctx->touch_bufs != ctx->stack_touch_bufs) {
		free(ctx->touch_bufs);
	}
	if (ctx->touch_texs != NULL && ctx->touch_texs != ctx->stack_touch_texs) {
		free(ctx->touch_texs);
	}
	ctx->touch_bufs = NULL;
	ctx->touch_texs = NULL;
	if (ctx->dev != NULL) {
		if (ctx->staged_uploads_head != NULL || ctx->owns_tex_drain_ref) {
			az_pending_tex_upload_t *sl = ctx->staged_uploads_head;
			const bool dec = ctx->owns_tex_drain_ref;
			ctx->staged_uploads_head = NULL;
			ctx->staged_uploads_tail = NULL;
			ctx->owns_tex_drain_ref = false;
			az_dev_finish_drained_tex_uploads(ctx->dev, sl, ctx->last_fence, dec);
		}
		for (uint32_t i = 0u; i < ctx->overflow_bo_count; i++) {
			az_dev_recycle_bo(ctx->dev, &ctx->overflow_bos[i], ctx->last_fence);
		}
		ctx->overflow_bo_count = 0u;
		ctx->overflow_head = 0u;
	}
	az_batch_unlock_cmd(ctx);
}

az_gpu_t *
az_batch_gpu(az_batch_ctx_t *ctx)
{
	return (ctx != NULL && ctx->dev != NULL) ? &ctx->dev->gpu : NULL;
}

az_dev_t *
az_batch_dev(az_batch_ctx_t *ctx)
{
	return (ctx != NULL) ? ctx->dev : NULL;
}

/* One submitter per Metal queue. Its commands are ordered on the same GPU
 * queue. This private MRT is never exported or shared between submitters. */
az_tex_t *
az_batch_screen_scratch(az_batch_ctx_t *ctx, const az_tex_t *transient)
{
	if (!ctx || !ctx->queue || !transient || !transient->is_memoryless) return NULL;
	az_tex_t *scratch = ctx->queue->screen_sys_scratch;
	if (scratch && (scratch->desc.width != transient->desc.width ||
	    scratch->desc.height != transient->desc.height ||
	    scratch->desc.pixel_format != transient->desc.pixel_format)) return NULL;
	if (!scratch) {
		az_tex_desc_t desc = transient->desc;
		desc.resource_options &= ~AZ_MTL_RESOURCE_STORAGE_MODE_MASK;
		scratch = az_tex_create(ctx->dev, &desc);
		ctx->queue->screen_sys_scratch = scratch;
	}
	return scratch;
}

az_screen_sample_t *
az_batch_screen_sample(az_batch_ctx_t *ctx)
{
	return ctx->screen_sample;
}

/* Same-queue BR commands consume the working stream before the next binning
 * pass reuses it. Keep the CPU-visible sample in a different BO: subsequent
 * passes must neither overwrite its receipt nor wait for the CPU to read it. */
bool
az_can_bin_screen(uint32_t draws)
{
#ifdef __APPLE__
	const char *name = getprogname();
	return name && (!strcmp(name, "backboardd") ||
	    (draws == 59u && !strcmp(name, "az_metal_3d_selftest")));
#else
	(void)draws;
	return true;
#endif
}

az_buf_t *
az_batch_screen_vsc(az_batch_ctx_t *ctx, uint32_t draws, bool timing_route, uint32_t *sample_cookie)
{
	az_queue_t *q = ctx->queue;
	*sample_cookie = 0;
	if (!q || !az_can_bin_screen(draws)) return NULL;
	if (timing_route) goto regular;
	const uint32_t sequence = q->screen_vsc_eligible++;
	if (!az_metal_diag_enabled() || (sequence & 63u)) goto regular;
	if (!q->screen_vsc_buffer) {
		q->screen_vsc_buffer = az_buf_create(ctx->dev, AZ_VSC_BYTES, 0, NULL);
		if (!q->screen_vsc_buffer) goto regular;
	}
	volatile uint32_t *words = az_buf_contents(q->screen_vsc_buffer);
	if (!words) goto regular;
	const uint32_t prev = q->screen_vsc_cookie;
	if (prev) {
		if (words[AZ_VSC_RECEIPT/4u] != prev) goto regular;
		az_cpu_read_barrier();
		const volatile uint64_t *clocks = (const volatile uint64_t *)(words + AZ_VSC_CLOCK/4u);
		uint32_t visited = words[AZ_VSC_RECEIPT/4u + 1u], executed = 0;
		for (unsigned slot = 0u; slot < 32u; ++slot)
			if (words[AZ_VSC_DRAW_MARKS/4u + slot] == slot+1u) executed |= 1u << slot;
		fprintf(stderr, "[az-vsc-screen] pid=%d cookie=%u at=%llu draws=%u visited=%08x "
		    "raw=%08x effective=%08x executed=%08x prim=%u draw=%u bin_ticks=%llu total_ticks=%llu "
		    "stream_ok=%u stream_tiles=%08x regular=%u\n",
		    (int)getpid(), prev, (unsigned long long)q->screen_vsc_record_us, q->screen_vsc_draws,
		    visited, words[AZ_VSC_STATE/4u], words[AZ_VSC_EFFECTIVE/4u], executed,
		    words[AZ_VSC_LENGTHS/4u], words[AZ_VSC_LENGTHS/4u+1u],
		    (unsigned long long)(clocks[1]-clocks[0]), (unsigned long long)(clocks[2]-clocks[0]),
		    words[AZ_VSC_STREAM_OK/4u], words[AZ_VSC_STREAM_TILES/4u], q->screen_vsc_regular);
		if (q->screen_vsc_phase_slot < 32u) {
			const volatile uint64_t *tile = (const volatile uint64_t *)(words + AZ_VSC_TILE_CLOCK/4u);
			const az_screen_sample_t *s = &q->screen_vsc_phase_draws;
			fprintf(stderr, "[az-vsc-tile] pid=%d cookie=%u at=%llu slot=%u "
			    "read=%u,%u,%u,%u write=%u,%u,%u,%u waits=%u disjoint=%u "
			    "ticks=%llu,%llu,%llu,%llu\n", (int)getpid(), prev,
			    (unsigned long long)q->screen_vsc_record_us, q->screen_vsc_phase_slot,
			    s->reads[0], s->reads[1], s->reads[2], s->reads[3],
			    s->writes[0], s->writes[1], s->writes[2], s->writes[3], s->waits, s->disjoint_waits,
			    (unsigned long long)(tile[0]-clocks[0]), (unsigned long long)(tile[1]-clocks[0]),
			    (unsigned long long)(tile[2]-clocks[0]), (unsigned long long)(tile[3]-clocks[0]));
		}
		q->screen_vsc_cookie = 0;
	}
#ifdef __APPLE__
	/* The scene markers and panel interval windows use mach_absolute_time. */
	mach_timebase_info_data_t tb;
	if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.denom) goto regular;
	const uint64_t ticks = mach_absolute_time();
	q->screen_vsc_record_us = ((ticks/tb.denom)*tb.numer + (ticks%tb.denom)*tb.numer/tb.denom)/1000u;
#else
	q->screen_vsc_record_us = (uint64_t)(az_now_sec()*1e6);
#endif
	q->screen_vsc_draws = draws;
	/* Only publish the pending cookie after its receipt packet is encoded. */
	*sample_cookie = sequence + 1u;
	return q->screen_vsc_buffer;
regular:
	if (!q->screen_vsc_work)
		q->screen_vsc_work = az_buf_create(ctx->dev, AZ_VSC_BYTES, 0, NULL);
	return q->screen_vsc_work;
}

void
az_batch_note_screen_vsc(az_batch_ctx_t *ctx, uint32_t sample_cookie, uint32_t phase_slot,
    const az_screen_sample_t *draws)
{
	az_queue_t *q = ctx->queue;
	if (sample_cookie) {
		q->screen_vsc_phase_slot = phase_slot;
		if (phase_slot < 32u) q->screen_vsc_phase_draws = *draws;
		q->screen_vsc_cookie = sample_cookie;
	} else ++q->screen_vsc_regular;
}

bool
az_can_bin_app(uint32_t draws)
{
	if (draws < 48u || draws > 512u) {
		return false;
	}
	/* r698: 通用 3D App VSC 默认关闭（单 Pipe 16 KiB 在复杂 3D 场景易溢出且易污染状态），
	 * 仅保留 backboardd 专属 screen_visibility 默认开；需显式 AZ_ENABLE_APP_VSC=1 才开启。 */
	const char *dis = getenv("AZ_DISABLE_APP_VSC");
	if (dis != NULL && dis[0] == '1' && dis[1] == '\0') {
		return false;
	}
#ifdef AZ_HOST_TEST
	const char *en = getenv("AZ_ENABLE_APP_VSC");
	return (en != NULL && en[0] == '1' && en[1] == '\0');
#else
	static _Atomic int s_enabled = -1;
	int v = atomic_load_explicit(&s_enabled, memory_order_relaxed);
	if (v < 0) {
		const char *en = getenv("AZ_ENABLE_APP_VSC");
		v = (en != NULL && en[0] == '1' && en[1] == '\0') ? 1 : 0;
		atomic_store_explicit(&s_enabled, v, memory_order_relaxed);
	}
	if (v == 0) {
		return false;
	}
#ifdef __APPLE__
	const char *name = getprogname();
	/* backboardd 走专属的 screen_visibility 管线与遥测，不与通用 App VSC 重叠 */
	if (name != NULL && strcmp(name, "backboardd") == 0) {
		return false;
	}
#endif
	return true;
#endif
}

az_buf_t *
az_batch_app_vsc(az_batch_ctx_t *ctx, uint32_t draws)
{
	if (ctx == NULL || ctx->queue == NULL || !az_can_bin_app(draws)) {
		return NULL;
	}
	az_queue_t *q = ctx->queue;
	if (q->app_vsc_work == NULL) {
		q->app_vsc_work = az_buf_create(ctx->dev, AZ_VSC_BYTES, 0, NULL);
	}
	return q->app_vsc_work;
}

/* Count emitted transfers at the logical surface extent. All state is local
 * to one ticket. Different Metal wrappers can cover the same shadow BO. */
void
az_batch_note_screen_io(az_batch_ctx_t *ctx, const az_tex_t *tex,
    bool full_load, bool full_store, uint32_t first_flush_seq)
{
	const bool unsplit = first_flush_seq == ctx->flush_seq;
	if (full_load) {
		++ctx->screen_loads;
		if (tex->bo_handle == ctx->previous_screen_bo) {
			++ctx->adjacent_reloads;
			if (ctx->previous_screen_unsplit && unsplit && ctx->previous_screen_flush == first_flush_seq)
				++ctx->same_submit_reloads;
		}
	}
	if (full_store) ++ctx->screen_stores;
	ctx->previous_screen_bo = full_store ? tex->bo_handle : 0u;
	ctx->previous_screen_flush = ctx->flush_seq;
	ctx->previous_screen_unsplit = unsplit;
	ctx->screen_io_seen = true;
}

void
az_batch_get_scratch_descs(az_batch_ctx_t *ctx, uint32_t **out_uav,
    uint32_t **out_tex, uint32_t **out_samp)
{
	if (ctx == NULL) {
		if (out_uav != NULL) *out_uav = NULL;
		if (out_tex != NULL) *out_tex = NULL;
		if (out_samp != NULL) *out_samp = NULL;
		return;
	}
	if (out_uav != NULL) *out_uav = ctx->scratch_uav;
	if (out_tex != NULL) *out_tex = ctx->scratch_tex;
	if (out_samp != NULL) *out_samp = ctx->scratch_samp;
}

int
az_batch_add_bo_rw(az_batch_ctx_t *ctx, uint32_t bo_handle, bool write)
{
	if (ctx == NULL || bo_handle == 0u || bo_handle == ctx->dev->gpu.cmd_bo.handle) {
		return 0;
	}
	const uint32_t flags = AZ_MSM_SUBMIT_BO_READ | (write ? AZ_MSM_SUBMIT_BO_WRITE : 0u);
	uint32_t cur_gen = ctx->bo_hash_cur_gen;
	uint32_t slot = az_bo_hash_bucket(bo_handle);
	uint32_t empty_slot = AZ_BATCH_BO_HASH_SIZE;
	ctx->bo_lookups++;
	for (uint32_t probe = 0u; probe < AZ_BATCH_BO_HASH_SIZE; probe++) {
		if (ctx->bo_hash_gen[slot] != cur_gen) {
			empty_slot = slot;
			break;
		}
		const uint32_t index = (uint32_t)ctx->bo_hash_idx[slot] - 1u;
		if (index < ctx->bo_count && ctx->bos[index] == bo_handle) {
			ctx->bo_flags[index] |= flags;
			ctx->bo_hint_hits++;
			return 0;
		}
		slot = (slot + 1u) & (AZ_BATCH_BO_HASH_SIZE - 1u);
	}
	if (ctx->bo_hash_used >= AZ_BATCH_BO_HASH_MAX_LOAD) {
		for (uint32_t i = ctx->bo_hash_used; i < ctx->bo_count; i++) {
			if (ctx->bos[i] == bo_handle) {
				ctx->bo_flags[i] |= flags;
				return 0;
			}
		}
	}
	if (ctx->bo_count >= 8000u) {
		int rc = az_batch_flush(ctx, NULL);
		if (rc != 0) {
			return rc;
		}
		cur_gen = ctx->bo_hash_cur_gen;
		empty_slot = az_bo_hash_bucket(bo_handle);
	}
	if (ctx->bo_count >= ctx->bo_cap) {
		uint32_t new_cap = ctx->bo_cap * 2u;
		uint32_t *nb = (uint32_t *)malloc((size_t)new_cap * sizeof(uint32_t));
		uint32_t *nf = (uint32_t *)malloc((size_t)new_cap * sizeof(uint32_t));
		if (nb == NULL || nf == NULL) {
			free(nb);
			free(nf);
			return -ENOMEM;
		}
		memcpy(nb, ctx->bos, (size_t)ctx->bo_count * sizeof(uint32_t));
		memcpy(nf, ctx->bo_flags, (size_t)ctx->bo_count * sizeof(uint32_t));
		if (ctx->bos != ctx->stack_bos) {
			free(ctx->bos);
		}
		if (ctx->bo_flags != ctx->stack_bo_flags) {
			free(ctx->bo_flags);
		}
		ctx->bos = nb;
		ctx->bo_flags = nf;
		ctx->bo_cap = new_cap;
	}
	ctx->bos[ctx->bo_count] = bo_handle;
	ctx->bo_flags[ctx->bo_count] = flags;
	ctx->bo_count++;
	if (ctx->bo_hash_used < AZ_BATCH_BO_HASH_MAX_LOAD && empty_slot < AZ_BATCH_BO_HASH_SIZE) {
		ctx->bo_hash_gen[empty_slot] = cur_gen;
		ctx->bo_hash_idx[empty_slot] = (uint16_t)ctx->bo_count; /* capped at 8000 */
		ctx->bo_hash_used++;
	}
	return 0;
}

int
az_batch_add_bo(az_batch_ctx_t *ctx, uint32_t bo_handle)
{
	return az_batch_add_bo_rw(ctx, bo_handle, true);
}

int
az_batch_reserve_dw(az_batch_ctx_t *ctx, uint32_t need_dw)
{
	if (ctx == NULL || ctx->dev == NULL) {
		return -EINVAL;
	}
	az_gpu_t *gpu = &ctx->dev->gpu;
	if (ctx->capturing) {
		if (gpu->cmd_head_dw + need_dw > gpu->cmd_cap_dw) {
			uint32_t new_cap = (gpu->cmd_cap_dw > 0u) ? (gpu->cmd_cap_dw * 2u) : 4096u;
			while (new_cap < gpu->cmd_head_dw + need_dw) {
				if (new_cap > (1u << 24)) {
					return -ENOMEM;
				}
				new_cap *= 2u;
			}
			uint32_t *nb = (uint32_t *)realloc(ctx->cap_buf, (size_t)new_cap * sizeof(uint32_t));
			if (nb == NULL) {
				return -ENOMEM;
			}
			ctx->cap_buf = nb;
			ctx->cap_cap_dw = new_cap;
			gpu->cmd_bo.cpu_ptr = nb;
			gpu->cmd_cap_dw = new_cap;
		}
		return 0;
	}
	if (!ctx->active) {
		az_batch_lock_cmd(ctx);
		int rc = az_cmd_begin(gpu, need_dw, &ctx->start_dw);
		if (rc != 0) {
			az_batch_unlock_cmd(ctx);
			return rc;
		}
		ctx->active = true;
		ctx->r2d_active = false;
		ctx->bo_count = 0u;
		az_batch_bo_hash_reset(ctx);
		if (!ctx->pin_uploads) {
			ctx->upload_seg_mask = 0u;
		}
		return 0;
	}
	if (gpu->cmd_head_dw + need_dw > gpu->cmd_cap_dw) {
		/* IB2 capture may have pinned uploads and BOs without emitting any IB1
		 * words. Move this same batch to the ring head while retaining its refs.
		 * az_cmd_begin waits for the previous hardware fence before wrapping. */
		if (gpu->cmd_head_dw == ctx->start_dw && !ctx->r2d_active) {
			az_note_empty_ib(true, ctx);
			return az_cmd_begin(gpu, need_dw, &ctx->start_dw);
		}
		/* 命令环当前段余量不足：保持 cmd_lock 连续提交现有批处理，再从环首续录，避免跨队列插队 */
		int rc = az_batch_flush_ex(ctx, NULL, true);
		if (rc != 0) {
			az_batch_unlock_cmd(ctx);
			return rc;
		}
		rc = az_cmd_begin(gpu, need_dw, &ctx->start_dw);
		if (rc != 0) {
			az_batch_unlock_cmd(ctx);
			return rc;
		}
		ctx->active = true;
		ctx->r2d_active = false;
		ctx->bo_count = 0u;
		az_batch_bo_hash_reset(ctx);
		if (!ctx->pin_uploads) {
			ctx->upload_seg_mask = 0u;
		}
	}
	return 0;
}

void
az_batch_ensure_r2d_preamble(az_batch_ctx_t *ctx)
{
	if (ctx == NULL || ctx->r2d_active) {
		return;
	}
	az_r2d_record_preamble(&ctx->dev->gpu);
	ctx->r2d_active = true;
}

void
az_batch_r2d_barrier(az_batch_ctx_t *ctx)
{
	if (ctx == NULL || !ctx->r2d_active) {
		return;
	}
	/* 同批连续 R2D 操作可能存在写后读 (RB_2D_DST -> TPL1_2D_SRC) 依赖，必须刷清 BLIT/CCU/UCHE */
	az_r2d_record_flush(&ctx->dev->gpu);
}

void
az_batch_end_r2d_if_active(az_batch_ctx_t *ctx)
{
	if (ctx == NULL || !ctx->r2d_active) {
		return;
	}
	az_r2d_record_flush(&ctx->dev->gpu);
	ctx->r2d_active = false;
	ctx->dev->gpu.r2d_inited = true;
}

int
az_batch_upload_bytes(az_batch_ctx_t *ctx, const void *data, uint32_t size, uint32_t align,
    uint64_t *out_iova)
{
	if (ctx == NULL || data == NULL || size == 0u || out_iova == NULL) {
		return -EINVAL;
	}
	/* Several hundred inline uniforms and small tables can share an IB.
	 * Adjacent private ranges share residency and its submit fence. A new
	 * submission starts its own range, even while tile replays keep a pin. */
	const uint32_t alignment = align < 16u ? 16u : align;
	const bool small = ctx->active && ctx->holds_cmd_lock && ctx->upload_copies >= 8u &&
	    size <= 256u && alignment <= 64u && !(alignment & (alignment-1u));
	if (small && ctx->upload_tail_bytes) {
		const uint32_t padding = (uint32_t)(0u - ctx->upload_tail_iova) & (alignment-1u);
		if (padding + size <= ctx->upload_tail_bytes) {
			memcpy(ctx->upload_tail_cpu + padding, data, size);
			*out_iova = ctx->upload_tail_iova + padding;
			ctx->upload_tail_cpu += padding + size;
			ctx->upload_tail_iova += padding + size;
			ctx->upload_tail_bytes -= padding + size;
			++ctx->upload_copies;
			++ctx->upload_range_hits;
			return 0;
		}
	}
	void *cpu = NULL;
	uint64_t iova = 0ULL;
	uint32_t handle = 0u;
	uint32_t seg_idx = 0u;
	uint32_t capacity;
	int rc = az_dev_upload_alloc_range(ctx->dev, size, small ? 2048u : size, align,
	    ctx->upload_seg_mask, &cpu, &iova, &handle, &seg_idx, &capacity);
	if (rc == 0) {
		memcpy(cpu, data, size);
		/* This private range is first consumed by an IB submitted by this
		 * recording thread. az_cmd_submit_with_flags publishes both the IB
		 * and its input ranges with a DSB ISHST before the driver call. */
		++ctx->upload_copies;
		ctx->upload_seg_mask |= (1u << seg_idx);
		rc = az_batch_add_bo_rw(ctx, handle, false);
		if (rc != 0) {
			return rc;
		}
		if (small && ctx->active && ctx->holds_cmd_lock &&
		    (ctx->upload_seg_mask & (1u << seg_idx))) {
			ctx->upload_tail_cpu = (uint8_t *)cpu + size;
			ctx->upload_tail_iova = iova + size;
			ctx->upload_tail_bytes = capacity - size;
		}
		*out_iova = iova;
		return 0;
	}
	if (rc != -ENOSPC) {
		return rc;
	}

	/* Upload Ring 全 3 段均处于本批锁定状态：借用临时设备 BO 隔离防覆写 */
	const uint32_t a = (align >= 16u) ? align : 16u;
	uint32_t aligned_head = 0u;
	bool need_new = (ctx->overflow_bo_count == 0u);
	if (!need_new) {
		const az_bo_t *cur = &ctx->overflow_bos[ctx->overflow_bo_count - 1u];
		aligned_head = (ctx->overflow_head + (a - 1u)) & ~(a - 1u);
		if (aligned_head + size > cur->size) {
			need_new = true;
		}
	}
	if (need_new) {
		if (ctx->overflow_bo_count >= 16u) {
			return -ENOSPC;
		}
		const uint64_t alloc_sz = (size > AZ_UPLOAD_SEG_BYTES)
		    ? (((uint64_t)size + 4095ULL) & ~4095ULL)
		    : (uint64_t)AZ_UPLOAD_SEG_BYTES;
		az_bo_t new_bo;
		memset(&new_bo, 0, sizeof(new_bo));
		rc = az_dev_acquire_bo(ctx->dev, alloc_sz, &new_bo);
		if (rc != 0) {
			return rc;
		}
		ctx->overflow_bos[ctx->overflow_bo_count++] = new_bo;
		ctx->overflow_head = 0u;
		aligned_head = 0u;
	}
	const az_bo_t *bo = &ctx->overflow_bos[ctx->overflow_bo_count - 1u];
	memcpy((uint8_t *)bo->cpu_ptr + aligned_head, data, size);
	++ctx->upload_copies;
	ctx->overflow_head = aligned_head + size;
	rc = az_batch_add_bo_rw(ctx, bo->handle, false);
	if (rc != 0) {
		return rc;
	}
	*out_iova = bo->iova + aligned_head;
	return 0;
}

int
az_batch_upload_inline(az_batch_ctx_t *ctx, const void *data, uint32_t size,
    bool read_only, uint64_t *out_iova)
{
	if (!ctx || !data || !size || !out_iova) return -EINVAL;
	const bool eligible = read_only && ctx->active && ctx->holds_cmd_lock && size <= 256u;
	const uintptr_t key = (uintptr_t)data;
	const uint32_t index = (uint32_t)((key >> 4) ^ (key >> 8) ^ (key >> 12)) & 15u;
	const uint32_t bit = 1u << index;
	if (eligible) {
		++ctx->inline_queries;
		if ((ctx->inline_valid & bit) && ctx->inline_slots[index].source == data &&
		    ctx->inline_slots[index].length == size) {
			*out_iova = ctx->inline_slots[index].iova;
			++ctx->inline_hits;
			ctx->inline_saved_bytes += size < 64u ? 64u : size;
			return 0;
		}
	}
	uint8_t padded[64];
	const void *bytes = data;
	uint32_t length = size;
	if (size < sizeof(padded)) {
		memcpy(padded, data, size);
		memset(padded + size, 0, sizeof(padded) - size);
		bytes = padded;
		length = sizeof(padded);
	}
	const uint32_t seq = ctx->flush_seq;
	int rc = az_batch_upload_bytes(ctx, bytes, length, 64u, out_iova);
	/* Overflow BOs may retire when an IB2 pin is released. Only retain
	 * addresses in a resident upload ring of this uninterrupted IB. */
	if (!rc && eligible && ctx->active && ctx->holds_cmd_lock && seq == ctx->flush_seq &&
	    !ctx->overflow_bo_count) {
		ctx->inline_slots[index].source = data;
		ctx->inline_slots[index].length = size;
		ctx->inline_slots[index].iova = *out_iova;
		ctx->inline_valid |= bit;
	}
	return rc;
}

static int
az_batch_flush_ex(az_batch_ctx_t *ctx, uint32_t *out_fence, bool keep_lock)
{
	if (ctx == NULL || ctx->dev == NULL) {
		return -EINVAL;
	}
	ctx->upload_tail_bytes = 0u;
	ctx->inline_valid = 0u;
	if (!ctx->active) {
		if (out_fence != NULL) {
			*out_fence = ctx->last_fence;
		}
		if (!keep_lock) {
			az_batch_unlock_cmd(ctx);
		}
		return 0;
	}
	/* The recorded tail belongs exclusively to the unsubmitted IB1. */
	ctx->gmem_exit_end_dw = 0u;
	if (ctx->r2d_active) {
		if (az_batch_reserve_dw(ctx, 16u) != 0) {
			if (!keep_lock) {
				az_batch_unlock_cmd(ctx);
			}
			return -EIO;
		}
		az_r2d_record_flush(&ctx->dev->gpu);
		ctx->r2d_active = false;
	}
	/* A render pass with only culled/zero-count draws can reserve IB1 and
	 * legitimately emit nothing. Keep queue ordering without issuing an empty
	 * hardware submission. Leave malformed backwards cursors to the driver. */
	if (!ctx->capturing && ctx->dev->gpu.cmd_head_dw == ctx->start_dw) {
		az_note_empty_ib(false, ctx);
		ctx->last_fence = ctx->dev->gpu.last_fence;
		ctx->active = false;
		ctx->bo_count = 0u;
		az_batch_bo_hash_reset(ctx);
		if (!ctx->pin_uploads) az_batch_set_upload_pin(ctx, false);
		if (out_fence != NULL) *out_fence = ctx->last_fence;
		if (!keep_lock) az_batch_unlock_cmd(ctx);
		return 0;
	}
	const double t0 = az_now_sec();
	uint32_t fence = 0u;
	int rc = az_cmd_submit_with_flags(&ctx->dev->gpu, ctx->start_dw, ctx->bos, ctx->bo_flags,
	    ctx->bo_count, &fence);
	const double t1 = az_now_sec();
	ctx->active = false;
	ctx->bo_count = 0u;
	az_batch_bo_hash_reset(ctx);
	if (rc != 0) {
		if (!ctx->pin_uploads) {
			az_batch_commit_touched(ctx, 0u, true);
		}
		az_set_last_error("az_cmd_submit failed: %d", rc);
		if (!keep_lock) {
			az_batch_unlock_cmd(ctx);
		}
		return rc;
	}
	if (t1 > t0) {
		const uint64_t ns = (uint64_t)((t1 - t0) * 1e9);
		atomic_fetch_add_explicit(&ctx->dev->submit_ns_total, ns, memory_order_relaxed);
	}
	ctx->dev->gpu.r2d_inited = true;
	ctx->last_fence = fence;
	++ctx->upload_submissions;
	az_batch_commit_touched(ctx, fence, !ctx->pin_uploads);

	pthread_mutex_lock(&ctx->dev->lock);
	if ((int32_t)(fence - ctx->dev->submitted_fence) > 0 || ctx->dev->submitted_fence == 0u) {
		ctx->dev->submitted_fence = fence;
	}
	pthread_mutex_unlock(&ctx->dev->lock);
	atomic_fetch_add_explicit(&ctx->dev->total_submits, 1ULL, memory_order_relaxed);

	if (ctx->upload_seg_mask != 0u) {
		az_dev_upload_tag_fence(ctx->dev, ctx->upload_seg_mask, fence);
		if (!ctx->pin_uploads) {
			ctx->upload_seg_mask = 0u;
		}
	}
	if (!ctx->pin_uploads && ctx->overflow_bo_count > 0u) {
		for (uint32_t i = 0u; i < ctx->overflow_bo_count; i++) {
			az_dev_recycle_bo(ctx->dev, &ctx->overflow_bos[i], fence);
		}
		ctx->overflow_bo_count = 0u;
		ctx->overflow_head = 0u;
	}
	if (ctx->staged_uploads_head != NULL) {
		az_pending_tex_upload_t *sl = ctx->staged_uploads_head;
		ctx->staged_uploads_head = NULL;
		ctx->staged_uploads_tail = NULL;
		/* 仅最终 !keep_lock flush 且不再持有未录完节点时才递减 draining，中途 flush 仅安全回收已发完节点 */
		const bool dec = !keep_lock && ctx->owns_tex_drain_ref;
		if (dec) {
			ctx->owns_tex_drain_ref = false;
		}
		az_dev_finish_drained_tex_uploads(ctx->dev, sl, fence, dec);
	} else if (!keep_lock && ctx->owns_tex_drain_ref) {
		ctx->owns_tex_drain_ref = false;
		az_dev_finish_drained_tex_uploads(ctx->dev, NULL, fence, true);
	}
	ctx->flush_seq++;
	if (!keep_lock) {
		az_batch_unlock_cmd(ctx);
	}
	if (out_fence != NULL) {
		*out_fence = fence;
	}
	return 0;
}

int
az_batch_flush(az_batch_ctx_t *ctx, uint32_t *out_fence)
{
	return az_batch_flush_ex(ctx, out_fence, false);
}

int
az_selftest_submit_batch(az_dev_t *dev, int (*record)(az_batch_ctx_t *, void *), void *arg)
{
	if (!dev || !record) return -EINVAL;
	az_batch_ctx_t batch;
	az_batch_init(&batch, dev);
	uint32_t fence = 0;
	int rc = record(&batch, arg);
	if (rc == 0) rc = az_batch_flush(&batch, &fence);
	if (rc == 0) rc = fence ? az_gpu_wait_fence(&dev->gpu, fence, 2000u) : -EIO;
	az_batch_destroy(&batch);
	return rc;
}

int
az_batch_begin_capture(az_batch_ctx_t *ctx, uint32_t init_dw)
{
	if (ctx == NULL || ctx->dev == NULL || ctx->capturing) {
		return -EINVAL;
	}
	if (!ctx->active) {
		int rc = az_batch_reserve_dw(ctx, 16u);
		if (rc != 0) {
			return rc;
		}
	}
	az_batch_end_r2d_if_active(ctx);
	uint32_t cap = (init_dw >= 512u) ? init_dw : 512u;
	/* The command buffer owns the scratch, including across a ring flush.
	 * Large captures release their peak allocation at the next pass. */
	if (ctx->cap_cap_dw < cap || ctx->cap_cap_dw > 65536u) {
		uint32_t *buf = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
		if (!buf) return -ENOMEM;
		free(ctx->cap_buf);
		ctx->cap_buf = buf;
		ctx->cap_cap_dw = cap;
	} else {
		ctx->capture_reuses++;
	}
	ctx->capture_begins++;
	az_gpu_t *gpu = &ctx->dev->gpu;
	ctx->saved_cmd_ptr = gpu->cmd_bo.cpu_ptr;
	ctx->saved_cmd_cap = gpu->cmd_cap_dw;
	ctx->saved_cmd_head = gpu->cmd_head_dw;
	ctx->capturing = true;
	gpu->cmd_bo.cpu_ptr = ctx->cap_buf;
	gpu->cmd_cap_dw = ctx->cap_cap_dw;
	gpu->cmd_head_dw = 0u;
	return 0;
}

int
az_batch_end_capture_view(az_batch_ctx_t *ctx, const uint32_t **out_dw, uint32_t *out_count)
{
	if (ctx == NULL || ctx->dev == NULL || !ctx->capturing || !out_dw || !out_count) {
		return -EINVAL;
	}
	az_gpu_t *gpu = &ctx->dev->gpu;
	uint32_t count = gpu->cmd_head_dw;
	gpu->cmd_bo.cpu_ptr = ctx->saved_cmd_ptr;
	gpu->cmd_cap_dw = ctx->saved_cmd_cap;
	gpu->cmd_head_dw = ctx->saved_cmd_head;
	ctx->capturing = false;

	*out_dw = ctx->cap_buf;
	*out_count = count;
	return 0;
}

int
az_batch_end_capture(az_batch_ctx_t *ctx, uint32_t **out_dw, uint32_t *out_count)
{
	const uint32_t *view;
	uint32_t count;
	int rc = az_batch_end_capture_view(ctx, &view, &count);
	if (rc) return rc;
	uint32_t *buf = ctx->cap_buf;
	ctx->cap_buf = NULL;
	ctx->cap_cap_dw = 0u;
	if (out_dw != NULL && out_count != NULL) {
		*out_dw = buf;
		*out_count = count;
	} else {
		free(buf);
	}
	return 0;
}

uint32_t
az_batch_get_flush_seq(const az_batch_ctx_t *ctx)
{
	return (ctx != NULL) ? ctx->flush_seq : 0u;
}

void
az_batch_mark_gmem_exit(az_batch_ctx_t *ctx, uint32_t restore_dw)
{
	ctx->gmem_exit_restore_dw = restore_dw;
	ctx->gmem_exit_end_dw = ctx->dev->gpu.cmd_head_dw;
}

bool
az_batch_take_gmem_exit(az_batch_ctx_t *ctx, uint32_t *restore_dw)
{
	const uint32_t end = ctx->gmem_exit_end_dw;
	ctx->gmem_exit_end_dw = 0u;
	if (!ctx->active || !ctx->holds_cmd_lock || ctx->capturing || ctx->r2d_active ||
	    end != ctx->dev->gpu.cmd_head_dw || ctx->gmem_exit_restore_dw <= ctx->start_dw ||
	    ctx->gmem_exit_restore_dw >= end || end > ctx->dev->gpu.cmd_cap_dw)
		return false;
	*restore_dw = ctx->gmem_exit_restore_dw;
	return true;
}

bool
az_batch_needs_flush_for(const az_batch_ctx_t *ctx, uint32_t need_dw)
{
	if (ctx == NULL || ctx->dev == NULL || ctx->capturing || !ctx->active) {
		return false;
	}
	const az_gpu_t *gpu = &ctx->dev->gpu;
	return (gpu->cmd_head_dw + need_dw > gpu->cmd_cap_dw) || (ctx->bo_count + 128u >= 8000u);
}

int
az_batch_snapshot_refs_rw(const az_batch_ctx_t *ctx, uint32_t *out_bos, uint32_t *out_flags,
    uint32_t max_bos, uint32_t *out_bo_count, uint32_t *out_upload_mask)
{
	if (ctx == NULL || out_bo_count == NULL || out_upload_mask == NULL) {
		return -EINVAL;
	}
	uint32_t n = (ctx->bo_count <= max_bos) ? ctx->bo_count : max_bos;
	if (out_bos != NULL && n > 0u) {
		memcpy(out_bos, ctx->bos, (size_t)n * sizeof(uint32_t));
	}
	if (out_flags != NULL && n > 0u) {
		memcpy(out_flags, ctx->bo_flags, (size_t)n * sizeof(uint32_t));
	}
	*out_bo_count = n;
	*out_upload_mask = ctx->upload_seg_mask;
	return (ctx->bo_count <= max_bos) ? 0 : -ENOSPC;
}

int
az_batch_snapshot_refs(const az_batch_ctx_t *ctx, uint32_t *out_bos, uint32_t max_bos,
    uint32_t *out_bo_count, uint32_t *out_upload_mask)
{
	return az_batch_snapshot_refs_rw(ctx, out_bos, NULL, max_bos, out_bo_count, out_upload_mask);
}

int
az_batch_restore_refs_rw(az_batch_ctx_t *ctx, const uint32_t *bos, const uint32_t *flags,
    uint32_t bo_count, uint32_t upload_mask)
{
	if (ctx == NULL) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < bo_count; i++) {
		const bool is_wr = (flags == NULL) || ((flags[i] & AZ_MSM_SUBMIT_BO_WRITE) != 0u);
		int rc = az_batch_add_bo_rw(ctx, bos[i], is_wr);
		if (rc != 0) {
			return rc;
		}
	}
	ctx->upload_seg_mask |= upload_mask;
	for (uint32_t i = 0u; i < ctx->overflow_bo_count; i++) {
		int rc = az_batch_add_bo_rw(ctx, ctx->overflow_bos[i].handle, false);
		if (rc != 0) {
			return rc;
		}
	}
	return 0;
}

int
az_batch_restore_refs(az_batch_ctx_t *ctx, const uint32_t *bos, uint32_t bo_count,
    uint32_t upload_mask)
{
	return az_batch_restore_refs_rw(ctx, bos, NULL, bo_count, upload_mask);
}

void
az_batch_set_upload_pin(az_batch_ctx_t *ctx, bool pinned)
{
	if (ctx == NULL || ctx->dev == NULL) {
		return;
	}
	ctx->pin_uploads = pinned;
	if (!pinned) {
		if (ctx->upload_seg_mask != 0u) {
			if (ctx->last_fence != 0u) {
				az_dev_upload_tag_fence(ctx->dev, ctx->upload_seg_mask, ctx->last_fence);
			}
			if (!ctx->active) {
				ctx->upload_seg_mask = 0u;
			}
		}
		if (!ctx->active && ctx->overflow_bo_count > 0u) {
			for (uint32_t i = 0u; i < ctx->overflow_bo_count; i++) {
				az_dev_recycle_bo(ctx->dev, &ctx->overflow_bos[i], ctx->last_fence);
			}
			ctx->overflow_bo_count = 0u;
			ctx->overflow_head = 0u;
		}
		if (!ctx->active) {
			az_batch_commit_touched(ctx, ctx->last_fence, true);
		}
	}
}

/* ============================================================================
 * Blit 与 R2D Clear RenderPass 执行器
 * ============================================================================ */

/* r477：同步 flush+等待的次数与耗时（计入 az-lat 统计）、GPU 生成 Mip 次数 */
static _Atomic uint64_t g_sync_blit_n, g_sync_blit_us, g_gpu_mips_n;
static int g_gpu_mips_on = -1;

#ifdef AZ_HOST_TEST
void az_gpu_mips_test_set(int on);
void
az_gpu_mips_test_set(int on)
{
	g_gpu_mips_on = on;
}
#endif

static int
az_exec_flush_and_wait_inner(az_batch_ctx_t *ctx)
{
	uint32_t f = 0u;
	int rc = az_batch_flush(ctx, &f);
	if (rc != 0) {
		return rc;
	}
	if (f != 0u) {
		return az_dev_wait_fence(ctx->dev, f, 2000u);
	}
	pthread_mutex_lock(&ctx->dev->lock);
	const uint32_t latest = ctx->dev->submitted_fence;
	pthread_mutex_unlock(&ctx->dev->lock);
	return (latest != 0u) ? az_dev_wait_fence(ctx->dev, latest, 2000u) : 0;
}

static int
az_exec_flush_and_wait(az_batch_ctx_t *ctx)
{
	const double t0 = az_now_sec();
	int rc = az_exec_flush_and_wait_inner(ctx);
	const double dt = az_now_sec() - t0;
	atomic_fetch_add_explicit(&g_sync_blit_n, 1ULL, memory_order_relaxed);
	atomic_fetch_add_explicit(&g_sync_blit_us, (uint64_t)(dt * 1e6), memory_order_relaxed);
	return rc;
}

/* r477：GPU R2D 双线性缩放拷贝（定义见下文） */
static void az_emit_r2d_blit_scaled(az_gpu_t *g, uint64_t src_iova, uint32_t src_pitch, uint32_t src_w, uint32_t src_h,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dst_w, uint32_t dst_h, uint32_t fmt6, uint32_t swap);

/*
 * r477：Mip 链由 GPU R2D 逐级 2x 双线性下采样生成（精确 2x 缩小时双线性采样点落在 2x2 中心 = 盒式平均）。
 * 旧实现每次都 flush + 等 GPU + CPU 逐像素处理，大纹理会把提交线程卡住几十毫秒（r477 实测 enc 峰值 45~95ms）。
 * 仅处理 8888 UNORM 线性布局、行距 64B 对齐的级别；返回第一个仍需 CPU 处理的级别（全部由 GPU 完成则返回 mip_count）。
 * 关闭：AZ_GPU_MIPS=0。
 */
/* Minimal R2D-only builds do not link the compute emitter. */
__attribute__((weak)) int
az_pm4_mip_box(az_batch_ctx_t *ctx, az_tex_t *tex, uint32_t end_level)
{
	(void)ctx; (void)tex; (void)end_level;
	return -ENOTSUP;
}

static int
az_gen_mips_gpu(az_batch_ctx_t *ctx, az_tex_t *tex)
{
	if (g_gpu_mips_on < 0) {
		int on = 1;
#ifdef AZ_HOST_TEST
		on = 0;   /* 主机 mock 不执行 PM4，默认走 CPU 路径以校验像素 */
#endif
		const char *e = getenv("AZ_GPU_MIPS");
		if (e != NULL && e[0] != '\0') on = (e[0] != '0');
		g_gpu_mips_on = on;
	}
	const int s_on = g_gpu_mips_on;
	const az_fmt_info_t *f = &tex->layout.fmt;
	if (s_on != 1 || f->block_bytes != 4u || f->hw_fmt != 0x30u || f->is_compressed ||
	    tex->desc.texture_type == AZ_MTL_TEX_3D || tex->desc.sample_count > 1u || tex->bo_handle == 0u ||
	    tex->iova == 0ULL) {
		return 1u;
	}
	uint32_t lvl_end = 1u;
	for (uint32_t lvl = 1u; lvl < tex->layout.mip_count; lvl++) {
		const az_tex_mip_layout_t *sm = &tex->layout.mips[lvl - 1u];
		const az_tex_mip_layout_t *dm = &tex->layout.mips[lvl];
		if ((sm->row_bytes & 63u) != 0u || (dm->row_bytes & 63u) != 0u ||
		    ((tex->iova + sm->offset) & 63u) != 0u || ((tex->iova + dm->offset) & 63u) != 0u ||
		    dm->width == 0u || dm->height == 0u || sm->width == 0u || sm->height == 0u) {
			break;
		}
		lvl_end = lvl + 1u;
	}
	if (lvl_end <= 1u) {
		return 1u;
	}
	int exact = az_pm4_mip_box(ctx, tex, lvl_end);
	if (exact == 0) {
		atomic_fetch_add_explicit(&g_gpu_mips_n, 1ULL, memory_order_relaxed);
		return (int)lvl_end;
	}
	if (exact != -ENOTSUP) return exact;
	if (az_batch_reserve_dw(ctx, 16u) != 0 || az_batch_add_bo_rw(ctx, tex->bo_handle, true) != 0) {
		return 1u;
	}
	az_batch_touch_tex(ctx, tex);
	az_gpu_t *g = &ctx->dev->gpu;
	/* 前序 3D/GMEM 写入 level0 -> 2D 引擎读取：先把 CCU/UCHE 全部落盘 */
	az_batch_end_r2d_if_active(ctx);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_MEM_WRITES, 0u);
	az_cmd_emit_event(g, AZ_EV_CCU_CLEAN_COLOR);
	az_cmd_emit_event(g, AZ_EV_CCU_CLEAN_DEPTH);
	az_cmd_emit_event(g, AZ_EV_CACHE_FLUSH7);
	az_cmd_emit_event(g, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_FOR_IDLE, 0u);
	const uint32_t layers = (tex->layout.array_layers > 0u) ? tex->layout.array_layers : 1u;
	for (uint32_t slice = 0u; slice < layers; slice++) {
		for (uint32_t lvl = 1u; lvl < lvl_end; lvl++) {
			const az_tex_mip_layout_t *sm = &tex->layout.mips[lvl - 1u];
			const az_tex_mip_layout_t *dm = &tex->layout.mips[lvl];
			const uint64_t s_stride = az_a740_tex_slice_stride(&tex->layout, lvl - 1u, false);
			const uint64_t d_stride = az_a740_tex_slice_stride(&tex->layout, lvl, false);
			if (az_batch_reserve_dw(ctx, 160u) != 0 || az_batch_add_bo_rw(ctx, tex->bo_handle, true) != 0) {
				return 1u;
			}
			az_batch_ensure_r2d_preamble(ctx);
			az_emit_r2d_blit_scaled(g,
			    tex->iova + sm->offset + (uint64_t)slice * s_stride, sm->row_bytes, sm->width, sm->height,
			    tex->iova + dm->offset + (uint64_t)slice * d_stride, dm->row_bytes, dm->width, dm->height,
			    f->hw_fmt, f->hw_swap);
			/* 下一级要读本级结果：刷清 BLIT/CCU/UCHE */
			az_batch_r2d_barrier(ctx);
		}
	}
	atomic_fetch_add_explicit(&g_gpu_mips_n, 1ULL, memory_order_relaxed);
	return lvl_end;
}

static int
az_exec_blit_fill(az_batch_ctx_t *ctx, const az_cmd_blit_fill_t *cmd)
{
	az_buf_t *dst = cmd->dst_buf;
	if (dst == NULL || cmd->length == 0ULL || cmd->offset + cmd->length > dst->length) {
		return -EINVAL;
	}
	const uint64_t dst_iova = dst->bo.iova + cmd->offset;
	const uint8_t v = (uint8_t)cmd->value8;
	const uint32_t pat32 = (uint32_t)v | ((uint32_t)v << 8) | ((uint32_t)v << 16) | ((uint32_t)v << 24);

	/* 64B 对齐大块填充走 R2D 并行硬件引擎 */
	if ((dst_iova & 63ULL) == 0ULL && (cmd->length & 63ULL) == 0ULL && cmd->length >= 4096ULL) {
		const uint64_t total_rows = cmd->length / 4096ULL;
		const uint32_t rem_bytes = (uint32_t)(cmd->length % 4096ULL);
		const uint32_t rects = (uint32_t)((total_rows + 16383ULL) / 16384ULL) + (rem_bytes ? 1u : 0u);
		int rc = az_batch_reserve_dw(ctx, 64u + rects * 32u + 16u);
		if (rc != 0) return rc;
		rc = az_batch_add_bo(ctx, dst->bo.handle);
		if (rc != 0) return rc;
		az_batch_touch_buf(ctx, dst);

		az_batch_r2d_barrier(ctx);
		az_batch_ensure_r2d_preamble(ctx);
		uint64_t done = 0ULL;
		uint64_t rem_rows = total_rows;
		while (rem_rows > 0ULL) {
			uint32_t h = (rem_rows > 16384ULL) ? 16384u : (uint32_t)rem_rows;
			az_r2d_record_fill_rect32(&ctx->dev->gpu, dst_iova + done, 4096u,
			    0u, 0u, 1024u, h, pat32, 0x4bu, 0u, false);
			done += (uint64_t)h * 4096ULL;
			rem_rows -= h;
		}
		if (rem_bytes >= 64u) {
			az_r2d_record_fill_rect32(&ctx->dev->gpu, dst_iova + done, rem_bytes,
			    0u, 0u, rem_bytes / 4u, 1u, pat32, 0x4bu, 0u, false);
		}
		return 0;
	}

	/* 中小块 4B 对齐填充：mem_write + 级联 CP_MEMCPY；未对齐尾字节回退同步 CPU memset */
	if ((dst_iova & 3ULL) == 0ULL && (cmd->length & 3ULL) == 0ULL && cmd->length <= (64ULL << 20)) {
		const uint64_t total_dw = cmd->length / 4ULL;
		const uint32_t seed_dw = (total_dw < 16ULL) ? (uint32_t)total_dw : 16u;
		uint32_t steps = 0u;
		for (uint64_t sim = seed_dw; sim < total_dw;) {
			uint64_t rem = total_dw - sim;
			uint64_t step = (sim < rem) ? sim : rem;
			if (step > 65536ULL) step = 65536ULL;
			sim += step;
			steps++;
		}
		int rc = az_batch_reserve_dw(ctx, 16u + seed_dw * 4u + steps * 7u + 8u);
		if (rc != 0) return rc;
		az_batch_end_r2d_if_active(ctx);
		rc = az_batch_add_bo(ctx, dst->bo.handle);
		if (rc != 0) return rc;
		az_batch_touch_buf(ctx, dst);

		for (uint32_t i = 0; i < seed_dw; i++) {
			az_cmd_put_mem_write32(&ctx->dev->gpu, dst_iova + (uint64_t)i * 4ULL, pat32);
		}
		uint64_t filled = seed_dw;
		while (filled < total_dw) {
			uint64_t rem = total_dw - filled;
			uint64_t step = (filled < rem) ? filled : rem;
			if (step > 65536ULL) step = 65536ULL;
			az_cmd_emit_pkt7(&ctx->dev->gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
			az_cmd_put_memcpy(&ctx->dev->gpu, dst_iova, dst_iova + filled * 4ULL, (uint32_t)step, false);
			filled += step;
		}
		az_cmd_put_flush_and_idle(&ctx->dev->gpu);
		return 0;
	}

	if (dst->bo.cpu_ptr == NULL) {
		return -EINVAL;
	}
	int rc = az_exec_flush_and_wait(ctx);
	if (rc != 0) return rc;
	memset((uint8_t *)dst->bo.cpu_ptr + cmd->offset, v, (size_t)cmd->length);
	az_cpu_write_barrier();
	return 0;
}

static int
az_exec_blit_copy_buf(az_batch_ctx_t *ctx, const az_cmd_blit_copy_buf_t *cmd)
{
	az_buf_t *src = cmd->src_buf;
	az_buf_t *dst = cmd->dst_buf;
	if (src == NULL || dst == NULL || cmd->size == 0ULL ||
	    cmd->src_offset + cmd->size > src->length ||
	    cmd->dst_offset + cmd->size > dst->length) {
		return -EINVAL;
	}
	const uint64_t src_iova = src->bo.iova + cmd->src_offset;
	const uint64_t dst_iova = dst->bo.iova + cmd->dst_offset;

	if ((src_iova & 63ULL) == 0ULL && (dst_iova & 63ULL) == 0ULL &&
	    (cmd->size & 63ULL) == 0ULL && cmd->size >= 4096ULL) {
		const uint64_t total_rows = cmd->size / 4096ULL;
		const uint32_t rem_bytes = (uint32_t)(cmd->size % 4096ULL);
		const uint32_t rects = (uint32_t)((total_rows + 16383ULL) / 16384ULL) + (rem_bytes ? 1u : 0u);
		int rc = az_batch_reserve_dw(ctx, 64u + rects * 36u + 16u);
		if (rc != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, src->bo.handle, false)) != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, dst->bo.handle, true)) != 0) return rc;
		az_batch_touch_buf(ctx, src);
		az_batch_touch_buf(ctx, dst);

		az_batch_r2d_barrier(ctx);
		az_batch_ensure_r2d_preamble(ctx);
		uint64_t done = 0ULL;
		uint64_t rem_rows = total_rows;
		while (rem_rows > 0ULL) {
			uint32_t h = (rem_rows > 16384ULL) ? 16384u : (uint32_t)rem_rows;
			az_r2d_record_copy_rect(&ctx->dev->gpu, src_iova + done, 4096u, 0u, 0u,
			    dst_iova + done, 4096u, 0u, 0u, 1024u, h, 0x4bu, 0u, 4u, false);
			done += (uint64_t)h * 4096ULL;
			rem_rows -= h;
		}
		if (rem_bytes >= 64u) {
			az_r2d_record_copy_rect(&ctx->dev->gpu, src_iova + done, rem_bytes, 0u, 0u,
			    dst_iova + done, rem_bytes, 0u, 0u, rem_bytes / 4u, 1u, 0x4bu, 0u, 4u, false);
		}
		return 0;
	}

	if ((src_iova & 3ULL) == 0ULL && (dst_iova & 3ULL) == 0ULL && (cmd->size & 3ULL) == 0ULL) {
		const uint64_t total_dw = cmd->size / 4ULL;
		const uint32_t chunks = (uint32_t)((total_dw + 65535ULL) / 65536ULL);
		int rc = az_batch_reserve_dw(ctx, 16u + chunks * 6u + 8u);
		if (rc != 0) return rc;
		az_batch_end_r2d_if_active(ctx);
		if ((rc = az_batch_add_bo_rw(ctx, src->bo.handle, false)) != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, dst->bo.handle, true)) != 0) return rc;
		az_batch_touch_buf(ctx, src);
		az_batch_touch_buf(ctx, dst);

		uint64_t done = 0ULL;
		while (done < cmd->size) {
			uint64_t rem_dw = (cmd->size - done) / 4ULL;
			uint32_t chunk_dw = (rem_dw > 65536ULL) ? 65536u : (uint32_t)rem_dw;
			az_cmd_put_memcpy(&ctx->dev->gpu, src_iova + done, dst_iova + done, chunk_dw, false);
			done += (uint64_t)chunk_dw * 4ULL;
		}
		az_cmd_put_flush_and_idle(&ctx->dev->gpu);
		return 0;
	}

	if (src->bo.cpu_ptr == NULL || dst->bo.cpu_ptr == NULL) {
		return -EINVAL;
	}
	int rc = az_exec_flush_and_wait(ctx);
	if (rc != 0) return rc;
	az_cpu_read_barrier();
	memcpy((uint8_t *)dst->bo.cpu_ptr + cmd->dst_offset,
	    (const uint8_t *)src->bo.cpu_ptr + cmd->src_offset, (size_t)cmd->size);
	az_cpu_write_barrier();
	return 0;
}

static bool
az_r2d_bpp_supported(uint32_t bpp)
{
	return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

static int
az_exec_blit_copy_tex(az_batch_ctx_t *ctx, const az_cmd_blit_copy_tex_t *cmd)
{
	az_tex_t *src = cmd->src_tex;
	az_tex_t *dst = cmd->dst_tex;
	if (src == NULL || dst == NULL || cmd->size[0] == 0u || cmd->size[1] == 0u || cmd->size[2] == 0u ||
	    cmd->src_level >= src->layout.mip_count || cmd->dst_level >= dst->layout.mip_count) {
		return -EINVAL;
	}
	if (src->is_memoryless) {
		int brc = az_tex_ensure_backing_bo(src);
		if (brc != 0) return brc;
	}
	if (dst->is_memoryless) {
		int brc = az_tex_ensure_backing_bo(dst);
		if (brc != 0) return brc;
	}
	const az_fmt_info_t *sf = &src->layout.fmt;
	const az_fmt_info_t *df = &dst->layout.fmt;
	const az_tex_mip_layout_t *sm = &src->layout.mips[cmd->src_level];
	const az_tex_mip_layout_t *dm = &dst->layout.mips[cmd->dst_level];
	const uint32_t slices = cmd->size[2];
	const uint32_t src_layers = src->layout.array_layers > 0u ? src->layout.array_layers : 1u;
	const uint32_t dst_layers = dst->layout.array_layers > 0u ? dst->layout.array_layers : 1u;
	const uint64_t src_avail_z = (uint64_t)(sm->depth > 0u ? sm->depth : 1u) * (uint64_t)src_layers;
	const uint64_t dst_avail_z = (uint64_t)(dm->depth > 0u ? dm->depth : 1u) * (uint64_t)dst_layers;

	if (cmd->src_origin[0] > sm->width || cmd->size[0] > sm->width - cmd->src_origin[0] ||
	    cmd->src_origin[1] > sm->height || cmd->size[1] > sm->height - cmd->src_origin[1] ||
	    cmd->dst_origin[0] > dm->width || cmd->size[0] > dm->width - cmd->dst_origin[0] ||
	    cmd->dst_origin[1] > dm->height || cmd->size[1] > dm->height - cmd->dst_origin[1] ||
	    (uint64_t)cmd->src_slice + (uint64_t)cmd->src_origin[2] + (uint64_t)slices > src_avail_z ||
	    (uint64_t)cmd->dst_slice + (uint64_t)cmd->dst_origin[2] + (uint64_t)slices > dst_avail_z) {
		az_set_last_error("blit_copy_tex out of bounds");
		return -EINVAL;
	}
	const uint32_t sx = cmd->src_origin[0] / sf->block_w;
	const uint32_t sy = cmd->src_origin[1] / sf->block_h;
	const uint32_t dx = cmd->dst_origin[0] / df->block_w;
	const uint32_t dy = cmd->dst_origin[1] / df->block_h;
	const uint32_t bw = (cmd->size[0] + sf->block_w - 1u) / sf->block_w;
	const uint32_t bh = (cmd->size[1] + sf->block_h - 1u) / sf->block_h;
	if ((uint64_t)(sx + bw) * sf->block_bytes > sm->row_bytes ||
	    (uint64_t)(dx + bw) * df->block_bytes > dm->row_bytes) {
		az_set_last_error("blit_copy_tex row_bytes overflow");
		return -EINVAL;
	}

	const uint64_t src_stride = az_a740_tex_slice_stride(&src->layout, cmd->src_level,
	    src->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t dst_stride = az_a740_tex_slice_stride(&dst->layout, cmd->dst_level,
	    dst->desc.texture_type == AZ_MTL_TEX_3D);

	/* 同块尺寸的 R2D bit-exact 硬件拷贝 */
	if (sf->block_bytes == df->block_bytes && sf->block_w == df->block_w && sf->block_h == df->block_h &&
	    az_r2d_bpp_supported(sf->block_bytes) && (dm->row_bytes & 63u) == 0u && (sm->row_bytes & 7u) == 0u) {
		bool can_r2d = true;
		for (uint32_t z = 0; z < slices; z++) {
			uint64_t si = src->iova + sm->offset + (uint64_t)(cmd->src_slice + cmd->src_origin[2] + z) * src_stride;
			uint64_t di = dst->iova + dm->offset + (uint64_t)(cmd->dst_slice + cmd->dst_origin[2] + z) * dst_stride;
			if ((di & 63ULL) != 0ULL || (si % sf->block_bytes) != 0ULL) {
				can_r2d = false;
				break;
			}
		}
		if (can_r2d) {
			int rc = az_batch_reserve_dw(ctx, 72u + slices * 40u + 16u);
			if (rc != 0) return rc;
			if ((rc = az_batch_add_bo_rw(ctx, src->bo_handle, false)) != 0) return rc;
			if ((rc = az_batch_add_bo_rw(ctx, dst->bo_handle, true)) != 0) return rc;
			az_batch_touch_tex(ctx, src);
			az_batch_touch_tex(ctx, dst);
			az_batch_r2d_barrier(ctx);
			az_batch_ensure_r2d_preamble(ctx);
			for (uint32_t z = 0; z < slices; z++) {
				uint64_t si = src->iova + sm->offset + (uint64_t)(cmd->src_slice + cmd->src_origin[2] + z) * src_stride;
				uint64_t di = dst->iova + dm->offset + (uint64_t)(cmd->dst_slice + cmd->dst_origin[2] + z) * dst_stride;
				az_r2d_record_copy_rect(&ctx->dev->gpu, si, sm->row_bytes, sx, sy,
				    di, dm->row_bytes, dx, dy, bw, bh, 0u, 0u, sf->block_bytes, false);
			}
			return 0;
		}
	}

	/* 回退：flush + CPU 逐块行拷贝 */
	if (src->cpu_ptr == NULL || dst->cpu_ptr == NULL || sf->block_bytes != df->block_bytes) {
		return -ENOTSUP;
	}
	int rc = az_exec_flush_and_wait(ctx);
	if (rc != 0) return rc;
	az_cpu_read_barrier();

	const size_t row_bytes = (size_t)bw * sf->block_bytes;

	for (uint32_t z = 0; z < slices; z++) {
		const uint8_t *sp = (const uint8_t *)src->cpu_ptr + sm->offset +
		    (uint64_t)(cmd->src_slice + cmd->src_origin[2] + z) * src_stride;
		uint8_t *dp = (uint8_t *)dst->cpu_ptr + dm->offset +
		    (uint64_t)(cmd->dst_slice + cmd->dst_origin[2] + z) * dst_stride;
		for (uint32_t r = 0; r < bh; r++) {
			memcpy(dp + (uint64_t)(dy + r) * dm->row_bytes + (uint64_t)dx * df->block_bytes,
			       sp + (uint64_t)(sy + r) * sm->row_bytes + (uint64_t)sx * sf->block_bytes,
			       row_bytes);
		}
	}
	az_cpu_write_barrier();
	return 0;
}

static int
az_exec_blit_buf_tex(az_batch_ctx_t *ctx, const az_cmd_blit_buf_tex_t *cmd, bool buf_to_tex)
{
	az_buf_t *buf = cmd->buf;
	az_tex_t *tex = cmd->tex;
	if (buf == NULL || tex == NULL || cmd->size[0] == 0u || cmd->size[1] == 0u || cmd->size[2] == 0u ||
	    cmd->level >= tex->layout.mip_count) {
		return -EINVAL;
	}
	if (tex->is_memoryless) {
		int brc = az_tex_ensure_backing_bo(tex);
		if (brc != 0) return brc;
	}
	const az_fmt_info_t *f = &tex->layout.fmt;
	const az_tex_mip_layout_t *mip = &tex->layout.mips[cmd->level];
	const uint32_t tex_layers = tex->layout.array_layers > 0u ? tex->layout.array_layers : 1u;
	const uint64_t tex_avail_z = (uint64_t)(mip->depth > 0u ? mip->depth : 1u) * (uint64_t)tex_layers;
	if (cmd->origin[0] > mip->width || cmd->size[0] > mip->width - cmd->origin[0] ||
	    cmd->origin[1] > mip->height || cmd->size[1] > mip->height - cmd->origin[1] ||
	    (uint64_t)cmd->slice + (uint64_t)cmd->origin[2] + (uint64_t)cmd->size[2] > tex_avail_z) {
		return -EINVAL;
	}
	const uint32_t slices = cmd->size[2];
	const uint64_t tex_stride = az_a740_tex_slice_stride(&tex->layout, cmd->level,
	    tex->desc.texture_type == AZ_MTL_TEX_3D);

	/* r698: PVRTC1 (160..167) 经 Blit copyFromBuffer:toTexture: 上传时按 PVRTC 块尺寸校验并实时 CPU 软解写入 RGBA8 后备 */
	if (f->pvrtc_bpp != 0u) {
		if (!buf_to_tex || buf->bo.cpu_ptr == NULL || tex->cpu_ptr == NULL) {
			return -ENOTSUP;
		}
		const uint64_t lvl_bytes = az_pvrtc_level_bytes(cmd->size[0], cmd->size[1], f->pvrtc_bpp);
		const uint64_t buf_img = (cmd->bytes_per_image != 0ULL) ? cmd->bytes_per_image : lvl_bytes;
		if (cmd->buf_offset > buf->length ||
		    (uint64_t)(slices - 1u) * buf_img > buf->length - cmd->buf_offset ||
		    lvl_bytes > buf->length - cmd->buf_offset - (uint64_t)(slices - 1u) * buf_img) {
			return -EINVAL;
		}
		int rc = az_exec_flush_and_wait(ctx);
		if (rc != 0) return rc;
		az_cpu_read_barrier();
		const bool opaque_rgb = (f->has_alpha == 0u);
		for (uint32_t z = 0u; z < slices; z++) {
			const uint8_t *bp = (const uint8_t *)buf->bo.cpu_ptr + cmd->buf_offset + (uint64_t)z * buf_img;
			uint8_t *tp = (uint8_t *)tex->cpu_ptr + mip->offset +
			    (uint64_t)(cmd->slice + cmd->origin[2] + z) * tex_stride +
			    (uint64_t)cmd->origin[1] * mip->row_bytes + (uint64_t)cmd->origin[0] * 4ULL;
			az_pvrtc_decode_rgba8(bp, cmd->size[0], cmd->size[1],
			    f->pvrtc_bpp, opaque_rgb, tp, mip->row_bytes);
		}
		az_cpu_write_barrier();
		return 0;
	}

	const uint32_t bw = (cmd->size[0] + f->block_w - 1u) / f->block_w;
	const uint32_t bh = (cmd->size[1] + f->block_h - 1u) / f->block_h;
	const uint32_t tx = cmd->origin[0] / f->block_w;
	const uint32_t ty = cmd->origin[1] / f->block_h;
	const uint64_t buf_row = (cmd->bytes_per_row != 0ULL) ? cmd->bytes_per_row : ((uint64_t)bw * f->block_bytes);
	const uint64_t buf_img = (cmd->bytes_per_image != 0ULL) ? cmd->bytes_per_image : (buf_row * bh);
	const size_t copy_bytes = (size_t)bw * f->block_bytes;
	if (copy_bytes == 0u || buf_row < copy_bytes || mip->row_bytes < copy_bytes ||
	    (uint64_t)(tx + bw) * f->block_bytes > mip->row_bytes ||
	    cmd->buf_offset + (uint64_t)(slices - 1u) * buf_img + (uint64_t)(bh - 1u) * buf_row + copy_bytes > buf->length) {
		return -EINVAL;
	}

	if (az_r2d_bpp_supported(f->block_bytes) && buf_row <= 0xffffffULL) {
		bool can_r2d = true;
		for (uint32_t z = 0; z < slices; z++) {
			uint64_t bi = buf->bo.iova + cmd->buf_offset + (uint64_t)z * buf_img;
			uint64_t ti = tex->iova + mip->offset + (uint64_t)(cmd->slice + cmd->origin[2] + z) * tex_stride;
			if (buf_to_tex) {
				/* r698: 防御性收紧非 64B 对齐 buf_row 走安全 CPU memcpy，杜绝非对齐 2D/IMG_BUFFER 拷贝条纹 */
				if ((ti & 63ULL) != 0ULL || (mip->row_bytes & 63u) != 0u ||
				    (bi % f->block_bytes) != 0ULL || (buf_row & 63ULL) != 0ULL) {
					can_r2d = false;
					break;
				}
			} else {
				if ((bi & 63ULL) != 0ULL || (buf_row & 63ULL) != 0ULL ||
				    (ti % f->block_bytes) != 0ULL || (mip->row_bytes & 63u) != 0u) {
					can_r2d = false;
					break;
				}
			}
		}
		if (can_r2d) {
			int rc = az_batch_reserve_dw(ctx, 72u + slices * 40u + 16u);
			if (rc != 0) return rc;
			if ((rc = az_batch_add_bo_rw(ctx, buf->bo.handle, !buf_to_tex)) != 0) return rc;
			if ((rc = az_batch_add_bo_rw(ctx, tex->bo_handle, buf_to_tex)) != 0) return rc;
			az_batch_touch_buf(ctx, buf);
			az_batch_touch_tex(ctx, tex);
			az_batch_r2d_barrier(ctx);
			az_batch_ensure_r2d_preamble(ctx);
			for (uint32_t z = 0; z < slices; z++) {
				uint64_t bi = buf->bo.iova + cmd->buf_offset + (uint64_t)z * buf_img;
				uint64_t ti = tex->iova + mip->offset + (uint64_t)(cmd->slice + cmd->origin[2] + z) * tex_stride;
				if (buf_to_tex) {
					az_r2d_record_copy_rect(&ctx->dev->gpu, bi, (uint32_t)buf_row, 0u, 0u,
					    ti, mip->row_bytes, tx, ty, bw, bh, 0u, 0u, f->block_bytes, false);
				} else {
					az_r2d_record_copy_rect(&ctx->dev->gpu, ti, mip->row_bytes, tx, ty,
					    bi, (uint32_t)buf_row, 0u, 0u, bw, bh, 0u, 0u, f->block_bytes, false);
				}
			}
			return 0;
		}
	}

	if (buf->bo.cpu_ptr == NULL || tex->cpu_ptr == NULL) {
		return -ENOTSUP;
	}
	int rc = az_exec_flush_and_wait(ctx);
	if (rc != 0) return rc;
	if (!buf_to_tex) {
		az_cpu_read_barrier();
	}
	for (uint32_t z = 0; z < slices; z++) {
		uint8_t *bp = (uint8_t *)buf->bo.cpu_ptr + cmd->buf_offset + (uint64_t)z * buf_img;
		uint8_t *tp = (uint8_t *)tex->cpu_ptr + mip->offset +
		    (uint64_t)(cmd->slice + cmd->origin[2] + z) * tex_stride;
		for (uint32_t r = 0; r < bh; r++) {
			uint8_t *trow = tp + (uint64_t)(ty + r) * mip->row_bytes + (uint64_t)tx * f->block_bytes;
			uint8_t *brow = bp + (uint64_t)r * buf_row;
			if (buf_to_tex) {
				memcpy(trow, brow, copy_bytes);
			} else {
				memcpy(brow, trow, copy_bytes);
			}
		}
	}
	az_cpu_write_barrier();
	return 0;
}

static float
az_mip_f16_to_f32(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	uint32_t u = (exp == 0u) ? sign : ((exp == 31u) ? (sign | 0x7f800000u | (mant << 13)) : (sign | ((exp + 112u) << 23) | (mant << 13)));
	float out = 0.0f;
	memcpy(&out, &u, 4);
	return out;
}

static uint16_t
az_mip_f32_to_f16(float v)
{
	uint32_t u = 0u;
	memcpy(&u, &v, 4);
	uint32_t sign = (u >> 16) & 0x8000u;
	int32_t exp = (int32_t)((u >> 23) & 0xffu) - 127 + 15;
	uint32_t mant = u & 0x7fffffu;
	if (exp <= 0) return (uint16_t)sign;
	if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
	return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static int
az_exec_blit_gen_mips(az_batch_ctx_t *ctx, const az_cmd_blit_gen_mips_t *cmd)
{
	az_tex_t *tex = cmd->tex;
	if (tex == NULL || tex->layout.mip_count <= 1u) {
		return 0;
	}
	const az_fmt_info_t *f = &tex->layout.fmt;
	const uint32_t bpp = f->block_bytes;
	if (tex->cpu_ptr == NULL || f->is_compressed || (bpp != 1u && bpp != 2u && bpp != 4u && bpp != 8u)) {
		/* 非规则 1/2/4/8B 格式或无 CPU 映射时保底只完成前置工作而不崩溃 */
		return az_exec_flush_and_wait(ctx);
	}
	/* r477：先用 GPU 生成能处理的级别；全部完成则无需任何 CPU 等待 */
	const int generated = az_gen_mips_gpu(ctx, tex);
	if (generated < 0) return generated;
	const uint32_t first_cpu_lvl = (uint32_t)generated;
	if (first_cpu_lvl >= tex->layout.mip_count) {
		return 0;
	}
	int rc = az_exec_flush_and_wait(ctx);
	if (rc != 0) return rc;
	az_cpu_read_barrier();

	const uint32_t layers = tex->layout.array_layers;
	for (uint32_t slice = 0; slice < layers; slice++) {
		for (uint32_t lvl = first_cpu_lvl; lvl < tex->layout.mip_count; lvl++) {
			const az_tex_mip_layout_t *sm = &tex->layout.mips[lvl - 1u];
			const az_tex_mip_layout_t *dm = &tex->layout.mips[lvl];
			const bool is_3d = (tex->desc.texture_type == AZ_MTL_TEX_3D);
			const uint64_t s_stride = az_a740_tex_slice_stride(&tex->layout, lvl - 1u, is_3d);
			const uint64_t d_stride = az_a740_tex_slice_stride(&tex->layout, lvl, is_3d);
			const uint8_t *sp = (const uint8_t *)tex->cpu_ptr + sm->offset + (uint64_t)slice * s_stride;
			uint8_t *dp = (uint8_t *)tex->cpu_ptr + dm->offset + (uint64_t)slice * d_stride;
			for (uint32_t y = 0; y < dm->height; y++) {
				const uint32_t sy0 = y * 2u;
				const uint32_t sy1 = (sy0 + 1u < sm->height) ? (sy0 + 1u) : sy0;
				const uint8_t *r0 = sp + (uint64_t)sy0 * sm->row_bytes;
				const uint8_t *r1 = sp + (uint64_t)sy1 * sm->row_bytes;
				uint8_t *dr = dp + (uint64_t)y * dm->row_bytes;
				for (uint32_t x = 0; x < dm->width; x++) {
					const uint32_t sx0 = x * 2u;
					const uint32_t sx1 = (sx0 + 1u < sm->width) ? (sx0 + 1u) : sx0;
					if (f->is_float && (f->mtl_fmt == AZ_MTL_FMT_R32_FLOAT ||
					    f->mtl_fmt == AZ_MTL_FMT_RG32_FLOAT ||
					    f->mtl_fmt == AZ_MTL_FMT_RGBA32_FLOAT)) {
						const uint32_t chans = bpp / 4u;
						for (uint32_t c = 0; c < chans; c++) {
							float v0, v1, v2, v3;
							memcpy(&v0, r0 + (sx0 * chans + c) * 4u, 4);
							memcpy(&v1, r0 + (sx1 * chans + c) * 4u, 4);
							memcpy(&v2, r1 + (sx0 * chans + c) * 4u, 4);
							memcpy(&v3, r1 + (sx1 * chans + c) * 4u, 4);
							float avg = 0.25f * (v0 + v1 + v2 + v3);
							memcpy(dr + (x * chans + c) * 4u, &avg, 4);
						}
					} else if (f->is_float &&
					    (f->mtl_fmt == AZ_MTL_FMT_R16_FLOAT ||
					     f->mtl_fmt == AZ_MTL_FMT_RG16_FLOAT ||
					     f->mtl_fmt == AZ_MTL_FMT_RGBA16_FLOAT)) {
						const uint32_t chans = bpp / 2u;
						for (uint32_t c = 0; c < chans; c++) {
							uint16_t h0, h1, h2, h3;
							memcpy(&h0, r0 + (sx0 * chans + c) * 2u, 2);
							memcpy(&h1, r0 + (sx1 * chans + c) * 2u, 2);
							memcpy(&h2, r1 + (sx0 * chans + c) * 2u, 2);
							memcpy(&h3, r1 + (sx1 * chans + c) * 2u, 2);
							uint16_t avg = az_mip_f32_to_f16(0.25f * (
							    az_mip_f16_to_f32(h0) + az_mip_f16_to_f32(h1) +
							    az_mip_f16_to_f32(h2) + az_mip_f16_to_f32(h3)));
							memcpy(dr + (x * chans + c) * 2u, &avg, 2);
						}
					} else if (f->mtl_fmt == AZ_MTL_FMT_R16_UNORM || f->mtl_fmt == AZ_MTL_FMT_R16_UINT) {
						uint16_t u0, u1, u2, u3;
						memcpy(&u0, r0 + sx0 * 2u, 2); memcpy(&u1, r0 + sx1 * 2u, 2);
						memcpy(&u2, r1 + sx0 * 2u, 2); memcpy(&u3, r1 + sx1 * 2u, 2);
						uint16_t avg = (uint16_t)(((uint32_t)u0 + u1 + u2 + u3 + 2u) >> 2);
						memcpy(dr + x * 2u, &avg, 2);
					} else {
						for (uint32_t c = 0; c < bpp; c++) {
							uint32_t sum = r0[sx0 * bpp + c] + r0[sx1 * bpp + c] +
							               r1[sx0 * bpp + c] + r1[sx1 * bpp + c];
							dr[x * bpp + c] = (uint8_t)((sum + 2u) >> 2);
						}
					}
				}
			}
		}
	}
	az_cpu_write_barrier();
	return 0;
}

/* M3-Alpha R2D Clear RenderPass 默认回退实现（由 M3-Beta az_pm4_a740_3d.c 覆盖弱符号或直接替换） */
__attribute__((weak)) int
az_exec_render_pass(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr)
{
	/* 消费本 RenderPass 内部所有包直至 END_RENDER_PASS */
	bool saw_draw = false;
	const az_cmd_hdr_t *h = NULL;
	while ((h = az_cmd_stream_iter_next(it)) != NULL) {
		if (h->op == AZ_OP_END_RENDER_PASS) {
			break;
		}
		if (h->op == AZ_OP_DRAW || h->op == AZ_OP_DRAW_INDEXED || h->op == AZ_OP_DRAW_INDIRECT) {
			saw_draw = true;
		}
	}
	*io_cur_hdr = NULL;

	/* 对所有 load_action == Clear 的附件使用 R2D 硬件 2D 并行清屏 */
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		az_tex_t *t = att->tex;
		if (t == NULL || att->load_action != AZ_MTL_LOAD_CLEAR || att->level >= t->layout.mip_count) {
			continue;
		}
		if (t->is_memoryless) {
			int brc = az_tex_ensure_backing_bo(t);
			if (brc != 0) return brc;
		}
		const az_tex_mip_layout_t *mip = &t->layout.mips[att->level];
		uint32_t pat32 = 0u;
		if (az_a740_pack_clear_pattern32(&t->layout.fmt, att->clear_val, &pat32) &&
		    (mip->row_bytes & 63u) == 0u) {
			uint64_t dst_iova = t->iova + mip->offset +
			    (uint64_t)(att->slice + att->depth_plane) * mip->slice_bytes;
			if ((dst_iova & 63ULL) == 0ULL) {
				int rc = az_batch_reserve_dw(ctx, 64u + 32u);
				if (rc != 0) return rc;
				if ((rc = az_batch_add_bo(ctx, t->bo_handle)) != 0) return rc;
				az_batch_touch_tex(ctx, t);
				az_batch_ensure_r2d_preamble(ctx);
				const uint32_t w = (rp->width > 0u && rp->width <= mip->width) ? rp->width : mip->width;
				const uint32_t h_px = (rp->height > 0u && rp->height <= mip->height) ? rp->height : mip->height;
				az_r2d_record_fill_rect32(&ctx->dev->gpu, dst_iova, mip->row_bytes,
				    0u, 0u, w, h_px, pat32, 0x4bu, 0u, false);
			}
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.load_action == AZ_MTL_LOAD_CLEAR && rp->depth.level < rp->depth.tex->layout.mip_count) {
		az_tex_t *dt = rp->depth.tex;
		if (dt->is_memoryless) {
			int brc = az_tex_ensure_backing_bo(dt);
			if (brc != 0) return brc;
		}
		const az_tex_mip_layout_t *dm = &dt->layout.mips[rp->depth.level];
		uint32_t pat32 = 0u;
		if (az_a740_pack_clear_pattern32(&dt->layout.fmt, rp->depth.clear_val, &pat32) &&
		    (dm->row_bytes & 63u) == 0u) {
			uint64_t dst_iova = dt->iova + dm->offset + (uint64_t)rp->depth.slice * dm->slice_bytes;
			if ((dst_iova & 63ULL) == 0ULL) {
				int rc = az_batch_reserve_dw(ctx, 64u + 32u);
				if (rc != 0) return rc;
				if ((rc = az_batch_add_bo(ctx, dt->bo_handle)) != 0) return rc;
				az_batch_touch_tex(ctx, dt);
				az_batch_ensure_r2d_preamble(ctx);
				const uint32_t w = (rp->width > 0u && rp->width <= dm->width) ? rp->width : dm->width;
				const uint32_t h_px = (rp->height > 0u && rp->height <= dm->height) ? rp->height : dm->height;
				az_r2d_record_fill_rect32(&ctx->dev->gpu, dst_iova, dm->row_bytes,
				    0u, 0u, w, h_px, pat32, 0x4bu, 0u, false);
			}
		}
	}
	(void)saw_draw;
	return 0;
}

__attribute__((weak)) int
az_exec_compute_pass(az_batch_ctx_t *ctx, az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr)
{
	(void)ctx;
	const az_cmd_hdr_t *h = NULL;
	while ((h = az_cmd_stream_iter_next(it)) != NULL) {
		if (h->op == AZ_OP_END_COMPUTE) {
			break;
		}
	}
	*io_cur_hdr = NULL;
	return 0;
}

/* ============================================================================
 * 主屏影子帧末预缩放上屏 (1125x2436 影子 -> GPU 2D 双线性 -> IOSurface 左上 1080x2400)
 * ============================================================================ */

/* ============================================================================
 * GPU 分段计时探针。显式开启后默认每 30 个命令缓冲取 1 个。
 * 在顶层操作（RenderPass / Compute / Blit / 主屏预缩放）之间插入 WFI + CP_REG_TO_MEM(CP_ALWAYS_ON_COUNTER)，
 * 完成后按类别与 Pass 形状聚合，每 5 秒打印一行，用于在真机上直接量出卡顿的 GPU 热点。
 * AZ_GPU_PROF=1 开启；保留 az_no_gpu_prof 否决开关。屏幕帧间隔统计不依赖此探针。
 * ============================================================================ */
#define AZ_PROF_MAX_OPS   60u
#define AZ_PROF_SLOTS     64u
#define AZ_PROF_CLASSES   24u
#define AZ_PROF_TICK_HZ   19200000ULL   /* A740 CP_ALWAYS_ON_COUNTER = 19.2 MHz 晶振 */
#define AZ_PROF_REG_AON   0x0980u
#define AZ_PROF_PKT_R2M   0x3eu         /* CP_REG_TO_MEM */

enum { AZ_PK_RP_GMEM = 0, AZ_PK_RP_SYS, AZ_PK_COMPUTE, AZ_PK_BLIT, AZ_PK_PRESENT, AZ_PK_WAIT, AZ_PK_COUNT };
static const char *const k_az_pk_name[AZ_PK_COUNT] = { "gmem", "sys", "cs", "blit", "present", "wait" };

typedef struct az_prof_op {
	uint8_t  kind;
	uint8_t  ncolor;
	uint8_t  ls0;      /* att0 load<<4 | store */
	uint8_t  ls1;      /* att1 load<<4 | store */
	uint8_t  flags;    /* b0 att0 主屏影子 b1 att0 IOSurface b2 att1 memoryless b3 att1 IOSurface b4 深度/模板 */
	uint16_t w, h;
	uint32_t draws;
	uint16_t dirty_pm; /* 脏区占帧千分比 */
	uint16_t moved_pm; /* GMEM 实际 Load/Store 搬运千分比（Sysmem 为 0） */
} az_prof_op_t;

typedef struct az_prof_class {
	bool         used;
	az_prof_op_t key;
	uint64_t     count, sum_ticks, max_ticks, draws, dirty_pm, moved_pm;
} az_prof_class_t;

static pthread_mutex_t g_prof_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int      g_prof_mode = ATOMIC_VAR_INIT(-1);
static uint32_t        g_prof_every = 30u;
static uint64_t        g_prof_seq;
static az_bo_t         g_prof_bo;
static bool            g_prof_bo_ok;
static az_batch_ctx_t *g_prof_owner;
static bool            g_prof_pending;
static uint32_t        g_prof_fence;
static uint32_t        g_prof_nops;
static uint8_t         g_prof_ab;
static az_prof_op_t    g_prof_ops[AZ_PROF_MAX_OPS];
static az_screen_sample_t g_screen_ops[AZ_PROF_MAX_OPS];
typedef struct {
	az_screen_sample_t sum, peak;
	uint32_t passes;
	uint64_t ticks, peak_ticks;
} az_screen_window_t;
static az_screen_window_t g_screen_windows[2];
static uint64_t        g_agg_cb[2], g_agg_total[2], g_agg_max[2], g_agg_ops[2];
static uint64_t        g_agg_kind_ticks[2][AZ_PK_COUNT], g_agg_kind_n[2][AZ_PK_COUNT];
static az_prof_class_t g_agg_cls[2][AZ_PROF_CLASSES];
static double          g_agg_last_print;
static uint64_t        g_agg_dropped;

/* 弱符号兜底：未链接 3D 发射器的单测里恒为相位 S；正式库由 az_pm4_a740_3d.c 提供强实现 */
__attribute__((weak)) uint32_t
az_light_ab_phase(void)
{
	return 0u;
}

__attribute__((weak)) uint32_t
az_last_pass_dirty_permille(void)
{
	return 1000u;
}

__attribute__((weak)) uint32_t
az_gmem_last_moved_permille(void)
{
	return 0u;
}

__attribute__((weak)) void
az_tune_ticket_begin(az_dev_t *dev)
{
	(void)dev;
}

__attribute__((weak)) void
az_tune_ticket_end(int rc, uint32_t tail_fence)
{
	(void)rc;
	(void)tail_fence;
}

static const char *
az_prof_proc_name(void)
{
#if defined(__APPLE__)
	const char *p = getprogname();
	return (p != NULL) ? p : "?";
#else
	return "host";
#endif
}

static bool
az_prof_enabled_locked(void)
{
	if (atomic_load_explicit(&g_prof_mode, memory_order_relaxed) < 0) {
		/* Intrusive per-op WAIT_FOR_IDLE belongs in a trace, not a frame-pacing run. */
		int on = 0;
		const char *env = getenv("AZ_GPU_PROF");
		if (env != NULL && env[0] != '\0') {
			on = (env[0] != '0');
		}
#if defined(__APPLE__)
		if (on && access("/private/var/db/az_no_gpu_prof", F_OK) == 0) {
			on = 0;
		}
#endif
		const char *ev = getenv("AZ_GPU_PROF_EVERY");
		if (ev != NULL && ev[0] != '\0') {
			const int v = atoi(ev);
			g_prof_every = (v >= 1) ? (uint32_t)v : 1u;
		}
#if defined(__APPLE__)
		else {
			/* r479：SpringBoard 每个提交全部计时（实测其少量提交单个完工 ~95ms，需拆解） */
			const char *pn = getprogname();
			if (pn != NULL && strcmp(pn, "SpringBoard") == 0) {
				g_prof_every = 1u;
			}
		}
#endif
		atomic_store_explicit(&g_prof_mode, on, memory_order_release);
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
		fprintf(stderr, "[az-prof-policy] enabled=%d every=%u\n", on, g_prof_every);
#endif
	}
	return atomic_load_explicit(&g_prof_mode, memory_order_relaxed) == 1;
}

static void
az_prof_agg_op(uint32_t ab, const az_prof_op_t *op, uint64_t ticks)
{
	g_agg_kind_ticks[ab][op->kind] += ticks;
	g_agg_kind_n[ab][op->kind]++;
	if (op->kind != AZ_PK_RP_GMEM && op->kind != AZ_PK_RP_SYS) {
		return;
	}
	az_prof_class_t *slot = NULL;
	for (uint32_t i = 0u; i < AZ_PROF_CLASSES; i++) {
		az_prof_class_t *c = &g_agg_cls[ab][i];
		if (!c->used) {
			if (slot == NULL) slot = c;
			continue;
		}
		if (c->key.kind == op->kind && c->key.w == op->w && c->key.h == op->h &&
		    c->key.ncolor == op->ncolor && c->key.ls0 == op->ls0 && c->key.ls1 == op->ls1 &&
		    c->key.flags == op->flags) {
			slot = c;
			break;
		}
	}
	if (slot == NULL) {
		return;
	}
	if (!slot->used) {
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->key = *op;
		slot->key.draws = 0u;
	}
	slot->count++;
	slot->sum_ticks += ticks;
	if (ticks > slot->max_ticks) slot->max_ticks = ticks;
	slot->draws += op->draws;
	slot->dirty_pm += op->dirty_pm;
	slot->moved_pm += op->moved_pm;
}

static inline uint64_t
az_prof_us(uint64_t ticks)
{
	return (ticks * 1000000ULL) / AZ_PROF_TICK_HZ;
}

static void
az_prof_screen_add(az_screen_window_t *window, const az_screen_sample_t *s, uint64_t ticks)
{
	if (!s->tiles) return;
	window->passes++;
	window->ticks += ticks;
	if (ticks > window->peak_ticks) {
		window->peak_ticks = ticks;
		window->peak = *s;
	}
	for (unsigned i = 0; i < AZ_SS_SHAPES; ++i) window->sum.shapes[i] += s->shapes[i];
	for (unsigned i = 0; i < 4; ++i) {
		window->sum.reads[i] += s->reads[i];
		window->sum.writes[i] += s->writes[i];
	}
	for (unsigned i = 0; i < 2; ++i) window->sum.full_write[i] += s->full_write[i];
	window->sum.waits += s->waits;
	window->sum.disjoint_waits += s->disjoint_waits;
	window->sum.tiles += s->tiles;
}

static void
az_prof_screen_print(uint32_t ab)
{
	const az_screen_window_t *window = &g_screen_windows[ab];
	if (!window->passes) return;
	for (unsigned peak = 0; peak < 2; ++peak) {
		const az_screen_sample_t *s = peak ? &window->peak : &window->sum;
		fprintf(stderr, "[az-screen][%s:%d] ab=%c group=%s passes=%u us=%llu tiles=%u "
		    "shape=%u,%u,%u,%u,%u,%u read=%u,%u,%u,%u write=%u,%u,%u,%u "
		    "fullwrite=%u,%u sync=%u,%u rect=%u,%u,%u,%u\n",
		    az_prof_proc_name(), (int)getpid(), ab ? 'G' : 'S', peak ? "peak" : "sum",
		    peak ? 1u : window->passes,
		    (unsigned long long)az_prof_us(peak ? window->peak_ticks : window->ticks), s->tiles,
		    s->shapes[0], s->shapes[1], s->shapes[2], s->shapes[3], s->shapes[4], s->shapes[5],
		    s->reads[0], s->reads[1], s->reads[2], s->reads[3],
		    s->writes[0], s->writes[1], s->writes[2], s->writes[3],
		    s->full_write[0], s->full_write[1], s->waits, s->disjoint_waits,
		    s->first_partial.left, s->first_partial.top, s->first_partial.right, s->first_partial.bottom);
	}
}

static void
az_prof_print_locked(double now)
{
	for (uint32_t ab = 0u; ab < 2u; ab++) {
		if (g_agg_cb[ab] == 0u) {
			continue;
		}
		char line[1400];
		int n = snprintf(line, sizeof(line),
		    "[az-prof][%s:%d] ab=%c cb=%llu ops/cb=%.1f gpu_avg=%lluus max=%lluus |",
		    az_prof_proc_name(), (int)getpid(), ab == 0u ? 'S' : 'G',
		    (unsigned long long)g_agg_cb[ab], (double)g_agg_ops[ab] / (double)g_agg_cb[ab],
		    (unsigned long long)az_prof_us(g_agg_total[ab] / g_agg_cb[ab]),
		    (unsigned long long)az_prof_us(g_agg_max[ab]));
		for (uint32_t k = 0u; k < AZ_PK_COUNT && n > 0 && (size_t)n < sizeof(line); k++) {
			if (g_agg_kind_n[ab][k] == 0u) continue;
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %s n/cb=%.2f avg=%lluus/cb=%lluus",
			    k_az_pk_name[k], (double)g_agg_kind_n[ab][k] / (double)g_agg_cb[ab],
			    (unsigned long long)az_prof_us(g_agg_kind_ticks[ab][k] / g_agg_kind_n[ab][k]),
			    (unsigned long long)az_prof_us(g_agg_kind_ticks[ab][k] / g_agg_cb[ab]));
		}
		/* 按总耗时取前 5 个 Pass 形状 */
		bool shown[AZ_PROF_CLASSES];
		memset(shown, 0, sizeof(shown));
		for (uint32_t r = 0u; r < 5u && n > 0 && (size_t)n < sizeof(line); r++) {
			int best = -1;
			for (uint32_t i = 0u; i < AZ_PROF_CLASSES; i++) {
				const az_prof_class_t *c = &g_agg_cls[ab][i];
				if (!c->used || shown[i]) continue;
				if (best < 0 || c->sum_ticks > g_agg_cls[ab][best].sum_ticks) best = (int)i;
			}
			if (best < 0) break;
			shown[best] = true;
			const az_prof_class_t *c = &g_agg_cls[ab][best];
			n += snprintf(line + n, sizeof(line) - (size_t)n,
			    " | %s %ux%u c%u ls=%02x/%02x f=%02x d=%.1f dz=%llu mv=%llu n=%llu avg=%lluus max=%lluus",
			    k_az_pk_name[c->key.kind], c->key.w, c->key.h, c->key.ncolor, c->key.ls0, c->key.ls1,
			    c->key.flags, (double)c->draws / (double)c->count,
			    (unsigned long long)(c->dirty_pm / c->count), (unsigned long long)(c->moved_pm / c->count),
			    (unsigned long long)c->count,
			    (unsigned long long)az_prof_us(c->sum_ticks / c->count),
			    (unsigned long long)az_prof_us(c->max_ticks));
		}
		fprintf(stderr, "%s drop=%llu\n", line, (unsigned long long)g_agg_dropped);
		az_prof_screen_print(ab);
	}
	memset(g_screen_windows, 0, sizeof(g_screen_windows));
	memset(g_agg_cb, 0, sizeof(g_agg_cb));
	memset(g_agg_total, 0, sizeof(g_agg_total));
	memset(g_agg_max, 0, sizeof(g_agg_max));
	memset(g_agg_ops, 0, sizeof(g_agg_ops));
	memset(g_agg_kind_ticks, 0, sizeof(g_agg_kind_ticks));
	memset(g_agg_kind_n, 0, sizeof(g_agg_kind_n));
	memset(g_agg_cls, 0, sizeof(g_agg_cls));
	g_agg_dropped = 0u;
	g_agg_last_print = now;
}

/* 收割已完成的在途记录（持 g_prof_lock） */
static void
az_prof_harvest_locked(az_dev_t *dev)
{
	if (!g_prof_pending || !g_prof_bo_ok) {
		return;
	}
	if (g_prof_fence != 0u && !az_dev_probe_fence_nowait(dev, g_prof_fence)) {
		return;
	}
	g_prof_pending = false;
	az_cpu_read_barrier();
	const volatile uint64_t *ts = (const volatile uint64_t *)g_prof_bo.cpu_ptr;
	const uint32_t ab = g_prof_ab & 1u;
	bool ok = (ts != NULL && g_prof_nops > 0u && ts[0] != 0u);
	for (uint32_t i = 0u; ok && i < g_prof_nops; i++) {
		if (ts[i + 1u] < ts[i] || ts[i + 1u] - ts[i] > AZ_PROF_TICK_HZ) {
			ok = false;
		}
	}
	if (!ok) {
		g_agg_dropped++;
		return;
	}
	for (uint32_t i = 0u; i < g_prof_nops; i++) {
		az_prof_agg_op(ab, &g_prof_ops[i], ts[i + 1u] - ts[i]);
		if (g_prof_ops[i].kind == AZ_PK_RP_GMEM)
			az_prof_screen_add(&g_screen_windows[ab], &g_screen_ops[i], ts[i + 1u] - ts[i]);
	}
	const uint64_t total = ts[g_prof_nops] - ts[0];
	/* r479：单个命令缓冲 GPU 耗时 > 8ms 时立即逐操作拆解打印（限 24 次），定位长尾卡顿 */
	static uint32_t s_slow_dumps = 0u;
	if (az_prof_us(total) > 8000u && s_slow_dumps < 24u) {
		s_slow_dumps++;
		char line[1200];
		int n = snprintf(line, sizeof(line), "[az-prof-slow][%s:%d] total=%lluus ops=%u:",
		    az_prof_proc_name(), (int)getpid(), (unsigned long long)az_prof_us(total), g_prof_nops);
		for (uint32_t i = 0u; i < g_prof_nops && n > 0 && (size_t)n < sizeof(line) - 64u; i++) {
			const az_prof_op_t *o = &g_prof_ops[i];
			const uint64_t us = az_prof_us(ts[i + 1u] - ts[i]);
			if (us < 200u && g_prof_nops > 12u) continue;
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %s%ux%u/c%u/d%u/ls%02x/f%02x=%lluus",
			    k_az_pk_name[o->kind], o->w, o->h, o->ncolor, o->draws, o->ls0, o->flags,
			    (unsigned long long)us);
		}
		fprintf(stderr, "%s\n", line);
	}
	g_agg_cb[ab]++;
	g_agg_ops[ab] += g_prof_nops;
	g_agg_total[ab] += total;
	if (total > g_agg_max[ab]) g_agg_max[ab] = total;
	const double now = az_now_sec();
	if (g_agg_last_print == 0.0) {
		g_agg_last_print = now;
	} else if (now - g_agg_last_print >= 5.0) {
		az_prof_print_locked(now);
	}
}

static void
az_prof_emit_stamp(az_batch_ctx_t *ctx, uint32_t slot)
{
	if (az_batch_reserve_dw(ctx, 12u) != 0 || az_batch_add_bo_rw(ctx, g_prof_bo.handle, true) != 0) {
		return;
	}
	az_gpu_t *g = &ctx->dev->gpu;
	const uint64_t at = g_prof_bo.iova + (uint64_t)slot * 8ULL;
	az_batch_end_r2d_if_active(ctx);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_FOR_IDLE, 0u);
	az_cmd_emit_pkt7(g, AZ_PROF_PKT_R2M, 3u);
	az_cmd_emit_dw(g, AZ_PROF_REG_AON | (2u << 18) | (1u << 30));
	az_cmd_emit_dw(g, (uint32_t)(at & 0xffffffffULL));
	az_cmd_emit_dw(g, (uint32_t)(at >> 32));
}

/* 命令缓冲开头：收割上一条记录，并按采样周期决定本缓冲是否计时 */
static bool
az_prof_begin(az_batch_ctx_t *ctx)
{
	if (atomic_load_explicit(&g_prof_mode, memory_order_acquire) == 0) return false;
	pthread_mutex_lock(&g_prof_lock);
	if (!az_prof_enabled_locked()) {
		pthread_mutex_unlock(&g_prof_lock);
		return false;
	}
	az_prof_harvest_locked(ctx->dev);
	const bool pick = (++g_prof_seq % g_prof_every) == 0u;
	if (pick && !g_prof_pending && g_prof_owner == NULL) {
		if (!g_prof_bo_ok) {
			g_prof_bo_ok = (az_bo_alloc(&ctx->dev->gpu, 4096ULL, true, &g_prof_bo) == 0 &&
			    g_prof_bo.cpu_ptr != NULL);
		}
		if (g_prof_bo_ok) {
			memset(g_prof_bo.cpu_ptr, 0, AZ_PROF_SLOTS * 8u);
			az_cpu_write_barrier();
			g_prof_owner = ctx;
			g_prof_nops = 0u;
			memset(g_screen_ops, 0, sizeof(g_screen_ops));
			g_prof_ab = (uint8_t)az_light_ab_phase();
		}
	}
	const bool mine = (g_prof_owner == ctx);
	pthread_mutex_unlock(&g_prof_lock);
	if (mine) {
		az_prof_emit_stamp(ctx, 0u);
	}
	return mine;
}

static void
az_prof_after_op(az_batch_ctx_t *ctx, const az_prof_op_t *op)
{
	if (g_prof_nops >= AZ_PROF_MAX_OPS) {
		return;
	}
	g_prof_ops[g_prof_nops] = *op;
	g_prof_nops++;
	az_prof_emit_stamp(ctx, g_prof_nops);
}

static void
az_prof_end(az_batch_ctx_t *ctx, int rc, uint32_t tail_fence)
{
	pthread_mutex_lock(&g_prof_lock);
	if (g_prof_owner != ctx) {
		pthread_mutex_unlock(&g_prof_lock);
		return;
	}
	g_prof_owner = NULL;
	if (rc == 0 && g_prof_nops > 0u) {
		g_prof_pending = true;
		g_prof_fence = tail_fence;
	}
	pthread_mutex_unlock(&g_prof_lock);
}

#ifdef AZ_HOST_TEST
/* 主机单测钩子：重置探针开关与采样周期、读取计时 BO 与聚合结果 */
void     az_prof_test_reset(int mode, uint32_t every);
void *   az_prof_test_bo_cpu(void);
uint64_t az_prof_test_agg_cb(uint32_t ab);
uint64_t az_prof_test_kind_n(uint32_t ab, uint32_t kind);
uint64_t az_prof_test_dropped(void);
uint32_t az_prof_test_nops(void);

void
az_prof_test_reset(int mode, uint32_t every)
{
	pthread_mutex_lock(&g_prof_lock);
	atomic_store_explicit(&g_prof_mode, mode, memory_order_release);
	g_prof_every = (every >= 1u) ? every : 1u;
	g_prof_seq = 0u;
	g_prof_pending = false;
	memset(g_screen_windows, 0, sizeof(g_screen_windows));
	g_prof_owner = NULL;
	g_prof_nops = 0u;
	memset(g_agg_cb, 0, sizeof(g_agg_cb));
	memset(g_agg_total, 0, sizeof(g_agg_total));
	memset(g_agg_max, 0, sizeof(g_agg_max));
	memset(g_agg_ops, 0, sizeof(g_agg_ops));
	memset(g_agg_kind_ticks, 0, sizeof(g_agg_kind_ticks));
	memset(g_agg_kind_n, 0, sizeof(g_agg_kind_n));
	memset(g_agg_cls, 0, sizeof(g_agg_cls));
	g_agg_dropped = 0u;
	g_agg_last_print = 0.0;
	pthread_mutex_unlock(&g_prof_lock);
}

void *
az_prof_test_bo_cpu(void)
{
	return g_prof_bo_ok ? g_prof_bo.cpu_ptr : NULL;
}

uint64_t
az_prof_test_agg_cb(uint32_t ab)
{
	return g_agg_cb[ab & 1u];
}

uint64_t
az_prof_test_kind_n(uint32_t ab, uint32_t kind)
{
	return (kind < AZ_PK_COUNT) ? g_agg_kind_n[ab & 1u][kind] : 0u;
}

uint64_t
az_prof_test_dropped(void)
{
	return g_agg_dropped;
}

uint32_t
az_prof_test_nops(void)
{
	return g_prof_nops;
}
#endif

static void
az_prof_desc_rp(az_prof_op_t *op, const az_cmd_begin_render_pass_t *rp, bool gmem, uint32_t draws)
{
	memset(op, 0, sizeof(*op));
	op->kind = gmem ? AZ_PK_RP_GMEM : AZ_PK_RP_SYS;
	op->w = (uint16_t)(rp->width > 0xffffu ? 0xffffu : rp->width);
	op->h = (uint16_t)(rp->height > 0xffffu ? 0xffffu : rp->height);
	op->draws = draws;
	uint32_t seen = 0u;
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		const uint8_t ls = (uint8_t)(((att->load_action & 0xfu) << 4) | (att->store_action & 0xfu));
		if (seen == 0u) {
			op->ls0 = ls;
			if (att->tex->screen_shadow != 0u) op->flags |= 0x01u;
			if (att->tex->iosurf_slot >= 0) op->flags |= 0x02u;
		} else if (seen == 1u) {
			op->ls1 = ls;
			if (att->tex->is_memoryless) op->flags |= 0x04u;
			if (att->tex->iosurf_slot >= 0) op->flags |= 0x08u;
		}
		seen++;
	}
	op->ncolor = (uint8_t)seen;
	if (rp->has_depth_stencil != 0u) op->flags |= 0x10u;
}

/* Keep the CPU mapping from the ticket's texture. A cached BO may have been
 * imported through a different mapping of the same IOSurface. */
static uint32_t
az_note_screen_write(az_batch_ctx_t *ctx, const az_tex_t *tex)
{
	const uint32_t bit = az_tex_screen_shadow_bit(tex);
	if (bit != 0u) {
		ctx->screen_surface_cpu[__builtin_ctz(bit)] = tex->screen_surface_cpu;
	}
	return bit;
}

/* RenderPass 写入了哪些主屏影子（store_action != DontCare 的颜色/解析附件） */
static uint32_t
az_rp_screen_shadow_writes(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp)
{
	uint32_t mask = 0u;
	if (rp == NULL) {
		return 0u;
	}
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) {
			continue;
		}
		const az_pass_attachment_t *att = &rp->colors[i];
		if (att->tex != NULL && att->store_action != 0u) {
			mask |= az_note_screen_write(ctx, att->tex);
		}
		if (att->resolve_tex != NULL) {
			mask |= az_note_screen_write(ctx, att->resolve_tex);
		}
	}
	return mask;
}

static inline void
az_emit_reg1_q(az_gpu_t *g, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(g, az_hw_pm4_type4(reg, 1u));
	az_cmd_emit_dw(g, val);
}

/*
 * A740 R2D 缩放拷贝（对标 Turnip blit_image 的 r2d 路径）：
 * 源/目标矩形尺寸不同即由 2D 引擎缩放，SP_PS_2D_SRC_INFO.FILTER(bit16) 打开双线性滤波。
 * 源与目标使用同一格式/通道序，逐通道滤波，不做 sRGB 转换（与 hakios-gl GL_LINEAR 预缩放一致）。
 */
static void
az_emit_r2d_blit_scaled(az_gpu_t *g, uint64_t src_iova, uint32_t src_pitch, uint32_t src_w, uint32_t src_h,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dst_w, uint32_t dst_h, uint32_t fmt6, uint32_t swap)
{
	const uint32_t blit_cntl = ((fmt6 & 0xffu) << 8) | (0xfu << 20) | (0u << 24); /* IFMT = R2D_UNORM8 */
	const uint32_t sp_dst = ((fmt6 & 0xffu) << 3) | (0xfu << 12);
	az_emit_reg1_q(g, 0xb2d1u, 0x00000000u);       /* TPL1_A2D_WINDOW_OFFSET 归零 */
	az_emit_reg1_q(g, 0x8c01u, 0x00000000u);       /* RB_2D_UNKNOWN_8C01 */
	az_emit_reg1_q(g, 0x8c00u, blit_cntl);         /* RB_2D_BLIT_CNTL */
	az_emit_reg1_q(g, 0x8400u, blit_cntl);         /* GRAS_2D_BLIT_CNTL */
	az_emit_reg1_q(g, 0xb2d2u, (1u << 29));        /* TPL1_2D_SRC_CNTL: TEX_2D */
	az_emit_reg1_q(g, 0xa9bfu, sp_dst);            /* SP_2D_DST_FORMAT */

	const uint32_t src_info =
	    (fmt6 & 0xffu) |
	    ((swap & 3u) << 10) |
	    (1u << 16) |                               /* FILTER：双线性 */
	    0x00500000u;                               /* UNK20 | UNK22 */
	az_cmd_emit_dw(g, az_hw_pm4_type4(0xb2c0u, 5u)); /* SP_PS_2D_SRC_INFO..PITCH */
	az_cmd_emit_dw(g, src_info);
	az_cmd_emit_dw(g, (src_w & 0x7fffu) | ((src_h & 0x7fffu) << 15));
	az_cmd_emit_dw(g, (uint32_t)(src_iova & 0xffffffffULL));
	az_cmd_emit_dw(g, (uint32_t)(src_iova >> 32));
	az_cmd_emit_dw(g, src_pitch << 3);

	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8401u, 4u)); /* GRAS_2D_SRC_TL_X..BR_Y */
	az_cmd_emit_dw(g, 0u);
	az_cmd_emit_dw(g, ((src_w - 1u) << 8) & 0x01ffff00u);
	az_cmd_emit_dw(g, 0u);
	az_cmd_emit_dw(g, ((src_h - 1u) << 8) & 0x01ffff00u);

	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8c17u, 4u)); /* RB_2D_DST_INFO..PITCH */
	az_cmd_emit_dw(g, (fmt6 & 0xffu) | ((swap & 3u) << 10));
	az_cmd_emit_dw(g, (uint32_t)(dst_iova & 0xffffffffULL));
	az_cmd_emit_dw(g, (uint32_t)(dst_iova >> 32));
	az_cmd_emit_dw(g, dst_pitch >> 6);

	az_cmd_emit_dw(g, az_hw_pm4_type4(0x8405u, 2u)); /* GRAS_2D_DST_TL / BR */
	az_cmd_emit_dw(g, 0u);
	az_cmd_emit_dw(g, ((dst_w - 1u) & 0x3fffu) | (((dst_h - 1u) & 0x3fffu) << 16));

	az_cmd_emit_pkt7(g, AZ_PM4_CP_BLIT, 1u);
	az_cmd_emit_dw(g, 3u);                         /* BLIT_OP_SCALE */
}

static int
az_emit_screen_present(az_batch_ctx_t *ctx, uint32_t mask)
{
	const bool single_screen = mask != 0u && (mask & (mask - 1u)) == 0u;
	for (uint32_t idx = 0u; idx < AZ_SCREEN_SHADOW_MAX; idx++) {
		if ((mask & (1u << idx)) == 0u) {
			continue;
		}
		az_screen_shadow_t s;
		if (!az_dev_get_screen_shadow(ctx->dev, idx, &s)) {
			continue;
		}
		int rc = az_batch_reserve_dw(ctx, 128u);
		if (rc != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, s.shadow_bo.handle, false)) != 0) return rc;

		/* Direct is strictly single-surface per submit; all lease/import failures retain the HK10 path. */
		az_bo_t direct_bo;
		memset(&direct_bo, 0, sizeof(direct_bo));
		const az_bo_t *dst_bo = &s.surf_bo;
		uint64_t dst_plane_off = s.surf_plane_off;
		uint32_t dst_row = s.surf_row;
		uint8_t direct_slot = 0u;
		uint32_t direct_gen = 0u;
		bool use_direct = false;
		if (single_screen && !s.direct_lease_disabled &&
		    az_gpu_dpu_direct_lease(&ctx->dev->gpu, &direct_slot, &direct_gen) == 0 &&
		    az_dev_get_dpu_direct_bo(ctx->dev, direct_slot, &direct_bo) == 0) {
			use_direct = true;
			dst_bo = &direct_bo;
			dst_plane_off = 0u;
			dst_row = 4352u;
		}
		if ((rc = az_batch_add_bo_rw(ctx, dst_bo->handle, true)) != 0) return rc;

		az_gpu_t *g = &ctx->dev->gpu;
		/* 本帧 3D/GMEM 写入影子 -> 2D 引擎读取：先把 CCU/UCHE 全部落盘 */
		az_batch_end_r2d_if_active(ctx);
		az_cmd_emit_pkt7(g, AZ_PM4_WAIT_MEM_WRITES, 0u);
		az_cmd_emit_event(g, AZ_EV_CCU_CLEAN_COLOR);
		az_cmd_emit_event(g, AZ_EV_CCU_CLEAN_DEPTH);
		az_cmd_emit_event(g, AZ_EV_CACHE_FLUSH7);
		az_cmd_emit_event(g, AZ_EV_CACHE_INVALIDATE7);
		az_cmd_emit_pkt7(g, AZ_PM4_WAIT_FOR_IDLE, 0u);
		az_batch_ensure_r2d_preamble(ctx);
		az_emit_r2d_blit_scaled(g, s.shadow_bo.iova, s.shadow_row, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
		    dst_bo->iova + dst_plane_off, dst_row, AZ_SCREEN_PANEL_W, AZ_SCREEN_PANEL_H,
		    s.hw_fmt, s.hw_swap);
		ctx->screen_present_mask |= 1u << idx;
		if (use_direct) {
			ctx->screen_direct_mask |= 1u << idx;
			ctx->screen_direct_slots[idx] = direct_slot;
			ctx->screen_direct_gens[idx] = direct_gen;
		}

		const uint64_t n = atomic_fetch_add_explicit(&ctx->dev->screen_blits, 1ULL, memory_order_relaxed) + 1ULL;
		if (n == 1ULL || n == 600ULL || (n % 7200ULL) == 0ULL) {
			fprintf(stderr, "[az-metal] screen prescale %s #%llu (sid=%u %ux%u -> %ux%u)\n",
			    use_direct ? "direct" : "HK10", (unsigned long long)n, s.surface_id, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H,
			    AZ_SCREEN_PANEL_W, AZ_SCREEN_PANEL_H);
		}
	}
	return 0;
}

/* Keep the producer-to-R2D ordering even when no old destination pixels
 * need importing. The caller reserves command space before this sequence. */
static void
az_order_rotation(az_batch_ctx_t *ctx)
{
	az_gpu_t *g = &ctx->dev->gpu;
	az_batch_end_r2d_if_active(ctx);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_MEM_WRITES, 0u);
	az_cmd_emit_event(g, AZ_EV_CCU_CLEAN_COLOR);
	az_cmd_emit_event(g, AZ_EV_CACHE_FLUSH7);
	az_cmd_emit_event(g, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_FOR_IDLE, 0u);
}

static int
az_copy_rotated_surface(az_batch_ctx_t *ctx, az_tex_t *drawn, bool store)
{
	az_tex_t *upright = drawn->upright;
	az_tex_t *src = store ? drawn : upright;
	az_tex_t *dst = store ? upright : drawn;
	const uint32_t rot = store ? drawn->desc.rotation : 4u - drawn->desc.rotation;
	int rc = az_batch_reserve_dw(ctx, 160u);
	if (rc) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, src->bo_handle, false))) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, dst->bo_handle, true))) return rc;
	az_batch_touch_tex(ctx, src);
	az_batch_touch_tex(ctx, dst);
	az_gpu_t *g = &ctx->dev->gpu;
	az_order_rotation(ctx);
	az_batch_ensure_r2d_preamble(ctx);
	az_r2d_record_copy_rect_rot(g, src->iova, src->layout.mips[0].row_bytes, 0u, 0u,
	    dst->iova, dst->layout.mips[0].row_bytes, 0u, 0u, src->desc.width, src->desc.height,
	    0u, 0u, upright->layout.fmt.block_bytes, false, rot);
	az_batch_end_r2d_if_active(ctx);
	if (store) {
		static atomic_uint logged[2];
		atomic_uint *count = &logged[drawn->screen_shadow != 0u];
		if (atomic_load_explicit(count, memory_order_relaxed) < 4u &&
		    atomic_fetch_add_explicit(count, 1u, memory_order_relaxed) < 4u) {
			fprintf(stderr, "[az-rotation] record %s rot=%u %ux%u pitch=%u -> %ux%u pitch=%u\n",
			    drawn->screen_shadow ? "screen" : "surface", rot, src->desc.width, src->desc.height,
			    src->layout.mips[0].row_bytes, dst->desc.width, dst->desc.height, dst->layout.mips[0].row_bytes);
		}
	}
	return 0;
}

typedef struct {
	az_tex_t *root;
	bool load, store;
} az_rotation_access_t;

typedef struct az_rotation_pass {
	az_rotation_access_t local[4], *items;
	size_t count, capacity;
} az_rotation_pass_t;

static int
az_rotation_access(az_rotation_pass_t *p, az_tex_t *tex, bool load, bool store)
{
	if (!tex || !tex->upright || (!load && !store)) return 0;
	while (tex->parent_tex) tex = tex->parent_tex;
	for (size_t i = 0; i < p->count; ++i) {
		if (p->items[i].root == tex) {
			p->items[i].load |= load;
			p->items[i].store |= store;
			return 0;
		}
	}
	if (p->count == p->capacity) {
		if (p->capacity > SIZE_MAX / (2u * sizeof(*p->items))) return -ENOMEM;
		az_rotation_access_t *items = malloc(p->capacity * 2u * sizeof(*items));
		if (!items) return -ENOMEM;
		memcpy(items, p->items, p->count * sizeof(*items));
		if (p->items != p->local) free(p->items);
		p->items = items;
		p->capacity *= 2u;
	}
	p->items[p->count++] = (az_rotation_access_t){ tex, load, store };
	return 0;
}

/* A sampled binding can alias the active render target and still carry
 * ShaderWrite usage. Only an emitted writable image descriptor needs a store. */
void
az_batch_mark_rotated_image_store(az_batch_ctx_t *ctx, az_tex_t *tex)
{
	az_rotation_pass_t *p = ctx->rotation_pass;
	if (!p) return;
	while (tex->parent_tex) tex = tex->parent_tex;
	for (size_t i = 0; i < p->count; ++i) {
		if (p->items[i].root == tex) {
			p->items[i].store = true;
			break;
		}
	}
}

/* Only discard the old destination when all canonical pixels are replaced.
 * Keep unusual/reinterpreted views and non-pixel transfers conservative. */
static bool
az_rotation_full_blit(const az_tex_t *dst, const uint32_t at[3], const uint32_t size[3],
    uint32_t slice, uint32_t level)
{
	if (!dst || !dst->upright || slice || level || at[0] || at[1] || at[2] || size[2] != 1u)
		return false;
	const az_tex_t *root = dst;
	while (root->parent_tex) {
		if (root->base_level || root->base_slice || root->level_count != 1u || root->slice_count != 1u)
			return false;
		root = root->parent_tex;
	}
	return dst->desc.texture_type == AZ_MTL_TEX_2D && dst->desc.pixel_format == root->desc.pixel_format &&
	    dst->iova == root->iova && size[0] == root->desc.width && size[1] == root->desc.height &&
	    dst->layout.mips[0].row_bytes == root->layout.mips[0].row_bytes &&
	    dst->layout.fmt.block_w == 1u && dst->layout.fmt.block_h == 1u;
}

/* Synchronize on encoder boundaries. Another encoder in the same command
 * buffer can consume the same IOSurface through an unrotated import. */
static int
az_collect_rotations(az_rotation_pass_t *p, const az_cmd_hdr_t *header, az_cmd_stream_iter_t next)
{
	int rc;
	switch (header->op) {
	case AZ_OP_BEGIN_RENDER_PASS: {
		const az_cmd_begin_render_pass_t *rp = (const az_cmd_begin_render_pass_t *)header;
		for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; ++i) {
			if (!(rp->color_mask & (1u << i))) continue;
			const az_pass_attachment_t *a = &rp->colors[i];
			const bool partial = a->tex && (rp->width < a->tex->desc.width || rp->height < a->tex->desc.height);
			const bool store = a->store_action != AZ_MTL_STORE_DONT_CARE && a->store_action != AZ_MTL_STORE_MS_RESOLVE;
			rc = az_rotation_access(p, a->tex, a->load_action == AZ_MTL_LOAD_LOAD || partial, store);
			if (rc) return rc;
			if (a->resolve_tex && (a->store_action == AZ_MTL_STORE_MS_RESOLVE ||
			    a->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) {
				rc = az_rotation_access(p, a->resolve_tex, rp->width < a->resolve_tex->desc.width ||
				    rp->height < a->resolve_tex->desc.height, true);
				if (rc) return rc;
			}
		}
		break;
	}
	case AZ_OP_BEGIN_COMPUTE:
		break;
	case AZ_OP_BLIT_COPY_TEX: {
		const az_cmd_blit_copy_tex_t *copy = (const az_cmd_blit_copy_tex_t *)header;
		rc = az_rotation_access(p, copy->src_tex, true, false);
		if (rc) return rc;
		const bool full = az_rotation_full_blit(copy->dst_tex, copy->dst_origin, copy->size,
		    copy->dst_slice, copy->dst_level) && copy->src_tex &&
		    copy->src_tex->desc.sample_count <= 1u &&
		    copy->src_tex->desc.pixel_format == copy->dst_tex->desc.pixel_format;
		return az_rotation_access(p, copy->dst_tex, !full, true);
	}
	case AZ_OP_BLIT_BUF_TO_TEX: {
		const az_cmd_blit_buf_tex_t *copy = (const az_cmd_blit_buf_tex_t *)header;
		return az_rotation_access(p, copy->tex,
		    !az_rotation_full_blit(copy->tex, copy->origin, copy->size, copy->slice, copy->level), true);
	}
	case AZ_OP_BLIT_TEX_TO_BUF:
		return az_rotation_access(p, ((const az_cmd_blit_buf_tex_t *)header)->tex, true, false);
	default:
		return 0;
	}
	const az_cmd_hdr_t *h;
	while ((h = az_cmd_stream_iter_next(&next)) != NULL) {
		if (h->op == AZ_OP_END_RENDER_PASS || h->op == AZ_OP_END_COMPUTE) break;
		if (h->op != AZ_OP_SET_BINDINGS) continue;
		const az_cmd_set_bindings_t *bindings = (const az_cmd_set_bindings_t *)h;
		for (uint32_t i = 0; i < bindings->count; ++i) {
			if (bindings->entries[i].kind != AZ_BIND_TEXTURE) continue;
			az_tex_t *tex = bindings->entries[i].ptr;
			rc = az_rotation_access(p, tex, true, false);
			if (rc) return rc;
		}
	}
	return 0;
}

static void
az_batch_track_staged_upload(az_batch_ctx_t *ctx, az_pending_tex_upload_t *n)
{
	n->next = NULL;
	if (ctx->staged_uploads_tail != NULL) {
		ctx->staged_uploads_tail->next = n;
	} else {
		ctx->staged_uploads_head = n;
	}
	ctx->staged_uploads_tail = n;
}

/* A740 SQE CP_MEMCPY 单包硬上限为 65536 dwords (256 KiB)，按块切分防止大 ASTC 贴图被 20-bit 计数器截断 */
static int
az_emit_chunked_tex_cp_memcpy(az_batch_ctx_t *ctx, uint32_t src_bo_handle, az_tex_t *tex,
    uint64_t src_iova, uint64_t dst_iova, uint32_t total_dw)
{
	const uint32_t max_dw = 65536u;
	uint64_t off_bytes = 0ULL;
	uint32_t rem_dw = total_dw;
	while (rem_dw > 0u) {
		const uint32_t chunk_dw = (rem_dw > max_dw) ? max_dw : rem_dw;
		int rc = az_batch_reserve_dw(ctx, 16u);
		if (rc != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, src_bo_handle, false)) != 0) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, tex->bo_handle, true)) != 0) return rc;
		az_batch_touch_tex(ctx, tex);
		az_cmd_put_memcpy(&ctx->dev->gpu, src_iova + off_bytes, dst_iova + off_bytes,
		    chunk_dw, false);
		off_bytes += (uint64_t)chunk_dw * 4ULL;
		rem_dw -= chunk_dw;
	}
	return 0;
}

/* 在 CommandBuffer 头部按严格 FIFO 排空全部异步 replaceRegion Staging 拷贝（优先 R2D，次选 CP_MEMCPY） */
static int
az_exec_drain_pending_tex_uploads(az_batch_ctx_t *ctx)
{
	az_pending_tex_upload_t *remaining = NULL;
	if (!az_dev_take_pending_tex_uploads(ctx->dev, &remaining) || remaining == NULL) {
		return 0;
	}
	ctx->owns_tex_drain_ref = true;
	int rc = 0;
	bool emitted_any = false;

	while (rc == 0 && remaining != NULL) {
		az_pending_tex_upload_t *n = remaining;
		remaining = n->next;
		n->next = NULL;

		const uint64_t src_img = (uint64_t)n->src_row_bytes * (uint64_t)n->h_blk;
		if (n->use_r2d) {
			const uint32_t est_dw = 72u + n->depth * 40u + 16u;
			rc = az_batch_reserve_dw(ctx, est_dw);
			if (rc == 0) rc = az_batch_add_bo_rw(ctx, n->staging_bo.handle, false);
			if (rc == 0) rc = az_batch_add_bo_rw(ctx, n->tex->bo_handle, true);
			if (rc == 0) {
				az_batch_touch_tex(ctx, n->tex);
				az_batch_r2d_barrier(ctx);
				az_batch_ensure_r2d_preamble(ctx);
				for (uint32_t z = 0u; z < n->depth; z++) {
					const uint64_t si = n->staging_bo.iova + (uint64_t)z * src_img;
					const uint64_t ti = n->dst_plane_iova +
					    (uint64_t)(n->z_origin + z) * n->dst_slice_bytes;
					az_r2d_record_copy_rect(&ctx->dev->gpu, si, n->src_row_bytes, 0u, 0u,
					    ti, n->dst_row_bytes, n->x_blk, n->y_blk, n->w_blk, n->h_blk,
					    0u, 0u, n->block_bytes, false);
				}
				emitted_any = true;
			}
		} else {
			az_batch_end_r2d_if_active(ctx);
			const uint32_t row_dw = n->row_copy / 4u;
			if (n->row_copy == n->dst_row_bytes && n->x_blk == 0u && n->depth == 1u) {
				const uint64_t dst_iova = n->dst_plane_iova +
				    (uint64_t)n->z_origin * n->dst_slice_bytes +
				    (uint64_t)n->y_blk * n->dst_row_bytes;
				const uint32_t total_dw = row_dw * n->h_blk;
				rc = az_emit_chunked_tex_cp_memcpy(ctx, n->staging_bo.handle, n->tex,
				    n->staging_bo.iova, dst_iova, total_dw);
				if (rc == 0 && total_dw > 0u) {
					emitted_any = true;
				}
			} else {
				for (uint32_t z = 0u; rc == 0 && z < n->depth; z++) {
					const uint64_t src_z = n->staging_bo.iova + (uint64_t)z * src_img;
					const uint64_t dst_z = n->dst_plane_iova +
					    (uint64_t)(n->z_origin + z) * n->dst_slice_bytes +
					    (uint64_t)n->x_blk * n->block_bytes;
					for (uint32_t row = 0u; rc == 0 && row < n->h_blk; row++) {
						rc = az_emit_chunked_tex_cp_memcpy(ctx, n->staging_bo.handle, n->tex,
						    src_z + (uint64_t)row * n->src_row_bytes,
						    dst_z + (uint64_t)(n->y_blk + row) * n->dst_row_bytes,
						    row_dw);
						if (rc == 0 && row_dw > 0u) {
							emitted_any = true;
						}
					}
				}
			}
		}
		az_batch_track_staged_upload(ctx, n);
	}
	/* 若中途出错，把剩余节点同样挂入 staged_uploads 确保 az_batch_destroy 统一零泄漏回收 */
	while (remaining != NULL) {
		az_pending_tex_upload_t *n = remaining;
		remaining = n->next;
		az_batch_track_staged_upload(ctx, n);
	}
	if (rc == 0 && emitted_any) {
		rc = az_batch_reserve_dw(ctx, 16u);
		if (rc == 0) {
			az_batch_end_r2d_if_active(ctx);
			az_cmd_emit_pkt7(&ctx->dev->gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
			az_cmd_emit_event(&ctx->dev->gpu, AZ_EV_CACHE_FLUSH7);
			az_cmd_emit_event(&ctx->dev->gpu, AZ_EV_CACHE_INVALIDATE7);
			az_cmd_emit_pkt7(&ctx->dev->gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
		}
	}
	return rc;
}

static int
az_exec_ticket_stream(az_queue_t *q, az_cmd_ticket_t *tk)
{
	az_batch_ctx_t batch;
	az_batch_init(&batch, q->dev);
	batch.queue = q;

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(tk->info.stream, &it);

	int rc = 0;
	uint32_t screen_mask = 0u; /* 本命令缓冲写过的主屏影子 */
	const az_cmd_hdr_t *hdr = NULL;
	az_tune_ticket_begin(q->dev);
	const bool prof_on = az_prof_begin(&batch);
	if (atomic_load_explicit(&q->dev->pending_tex_upload_cnt, memory_order_acquire) != 0u) {
		rc = az_exec_drain_pending_tex_uploads(&batch);
	}
	az_rotation_pass_t rotated = { .items = rotated.local, .capacity = 4u };
	const bool has_rotations = atomic_load_explicit(&q->dev->rotated_textures, memory_order_relaxed) != 0u;
	batch.rotation_pass = has_rotations ? &rotated : NULL;
	while (rc == 0 && (hdr = az_cmd_stream_iter_next(&it)) != NULL) {
		const uint32_t op_code = hdr->op;
		batch.screen_io_seen = false;
		if (has_rotations) {
			rotated.count = 0;
			rc = az_collect_rotations(&rotated, hdr, it);
			for (size_t i = 0; !rc && i < rotated.count; ++i) {
				if (rotated.items[i].load) rc = az_copy_rotated_surface(&batch, rotated.items[i].root, false);
				else if (op_code == AZ_OP_BLIT_BUF_TO_TEX || op_code == AZ_OP_BLIT_COPY_TEX) {
					rc = az_batch_reserve_dw(&batch, 160u);
					if (!rc) az_order_rotation(&batch);
				}
			}
			if (rc) break;
		}
		switch (hdr->op) {
		case AZ_OP_NOP:
			break;
		case AZ_OP_BEGIN_RENDER_PASS: {
			const az_cmd_begin_render_pass_t *rp = (const az_cmd_begin_render_pass_t *)hdr;
			screen_mask |= az_rp_screen_shadow_writes(&batch, rp);
			const uint64_t g0 = prof_on ? atomic_load_explicit(&q->dev->passes_gmem, memory_order_relaxed) : 0u;
			const uint64_t d0 = prof_on ? atomic_load_explicit(&q->dev->total_draws, memory_order_relaxed) : 0u;
			if (prof_on && g_prof_nops < AZ_PROF_MAX_OPS && rp->width == AZ_SCREEN_LOGICAL_W &&
			    rp->height == AZ_SCREEN_LOGICAL_H && rp->color_mask == 3u && !rp->has_depth_stencil &&
			    rp->sample_count == 1u && rp->colors[0].tex && rp->colors[0].tex->screen_shadow &&
			    rp->colors[0].load_action == AZ_MTL_LOAD_LOAD && rp->colors[0].store_action == AZ_MTL_STORE_STORE &&
			    rp->colors[1].tex && rp->colors[1].tex->is_memoryless &&
			    rp->colors[1].load_action == AZ_MTL_LOAD_DONT_CARE && rp->colors[1].store_action == AZ_MTL_STORE_DONT_CARE)
				batch.screen_sample = &g_screen_ops[g_prof_nops];
			rc = az_exec_render_pass(&batch, rp, &it, &hdr);
			batch.screen_sample = NULL;
			if (prof_on && rc == 0) {
				az_prof_op_t pop;
				const uint64_t g1 = atomic_load_explicit(&q->dev->passes_gmem, memory_order_relaxed);
				const uint64_t d1 = atomic_load_explicit(&q->dev->total_draws, memory_order_relaxed);
				az_prof_desc_rp(&pop, rp, g1 != g0, (uint32_t)(d1 - d0));
				pop.dirty_pm = (uint16_t)az_last_pass_dirty_permille();
				pop.moved_pm = (g1 != g0) ? (uint16_t)az_gmem_last_moved_permille() : 0u;
				az_prof_after_op(&batch, &pop);
			}
			break;
		}
		case AZ_OP_BEGIN_COMPUTE:
			rc = az_exec_compute_pass(&batch, &it, &hdr);
			break;
		case AZ_OP_BLIT_FILL:
			rc = az_exec_blit_fill(&batch, (const az_cmd_blit_fill_t *)hdr);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_BLIT_COPY_BUF:
			rc = az_exec_blit_copy_buf(&batch, (const az_cmd_blit_copy_buf_t *)hdr);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_BLIT_COPY_TEX:
			screen_mask |= az_note_screen_write(&batch, ((const az_cmd_blit_copy_tex_t *)hdr)->dst_tex);
			rc = az_exec_blit_copy_tex(&batch, (const az_cmd_blit_copy_tex_t *)hdr);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_BLIT_BUF_TO_TEX:
			screen_mask |= az_note_screen_write(&batch, ((const az_cmd_blit_buf_tex_t *)hdr)->tex);
			rc = az_exec_blit_buf_tex(&batch, (const az_cmd_blit_buf_tex_t *)hdr, true);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_BLIT_TEX_TO_BUF:
			rc = az_exec_blit_buf_tex(&batch, (const az_cmd_blit_buf_tex_t *)hdr, false);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_BLIT_GEN_MIPS:
			rc = az_exec_blit_gen_mips(&batch, (const az_cmd_blit_gen_mips_t *)hdr);
			if (rc == 0) atomic_fetch_add_explicit(&q->dev->total_blits, 1ULL, memory_order_relaxed);
			break;
		case AZ_OP_SIGNAL_EVENT: {
			const az_cmd_event_op_t *ev = (const az_cmd_event_op_t *)hdr;
			if (ev->event != NULL && tk->signal_count < AZ_MAX_SIGNALS_PER_CB) {
				az_event_retain(ev->event);
				tk->signals[tk->signal_count].event = ev->event;
				tk->signals[tk->signal_count].value = ev->value;
				tk->signal_count++;
			}
			break;
		}
		case AZ_OP_WAIT_EVENT: {
			const az_cmd_event_op_t *ev = (const az_cmd_event_op_t *)hdr;
			rc = az_batch_flush(&batch, NULL);
			if (rc == 0 && ev->event != NULL) {
				if (!az_event_wait_cpu(ev->event, ev->value, 5000u)) {
					az_set_last_error("wait event timeout (target=%llu)",
					    (unsigned long long)ev->value);
					rc = -ETIMEDOUT;
				}
			}
			break;
		}
		case AZ_OP_UPDATE_FENCE: {
			const az_cmd_fence_op_t *fo = (const az_cmd_fence_op_t *)hdr;
			uint32_t f = 0u;
			rc = az_batch_flush(&batch, &f);
			if (rc == 0 && fo->fence != NULL) {
				pthread_mutex_lock(&fo->fence->lock);
				fo->fence->gpu_fence = f;
				pthread_mutex_unlock(&fo->fence->lock);
			}
			break;
		}
		case AZ_OP_WAIT_FENCE: {
			const az_cmd_fence_op_t *fo = (const az_cmd_fence_op_t *)hdr;
			if (fo->fence != NULL) {
				pthread_mutex_lock(&fo->fence->lock);
				uint32_t target = fo->fence->gpu_fence;
				pthread_mutex_unlock(&fo->fence->lock);
				if (target != 0u && !az_dev_probe_fence_nowait(q->dev, target)) {
					/* 单物理硬件 Ring 严格按序执行：已入核的前序提交仅需片上 GPU 全内存屏障，零 CPU wait_fence 阻塞 */
					rc = az_batch_reserve_dw(&batch, 12u);
					if (rc == 0) {
						az_batch_end_r2d_if_active(&batch);
						az_cmd_emit_pkt7(&q->dev->gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
						az_cmd_emit_event(&q->dev->gpu, AZ_EV_CCU_CLEAN_COLOR);
						az_cmd_emit_event(&q->dev->gpu, AZ_EV_CCU_CLEAN_DEPTH);
						az_cmd_emit_event(&q->dev->gpu, AZ_EV_CACHE_FLUSH7);
						az_cmd_emit_event(&q->dev->gpu, AZ_EV_CACHE_INVALIDATE7);
						az_cmd_emit_pkt7(&q->dev->gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
					}
				}
			}
			break;
		}
		case AZ_OP_MEMORY_BARRIER:
			rc = az_batch_reserve_dw(&batch, 8u);
			if (rc == 0) {
				az_batch_end_r2d_if_active(&batch);
				az_cmd_emit_pkt7(&q->dev->gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
				az_cmd_emit_event(&q->dev->gpu, AZ_EV_CACHE_FLUSH7);
				az_cmd_emit_event(&q->dev->gpu, AZ_EV_CACHE_INVALIDATE7);
				az_cmd_emit_pkt7(&q->dev->gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
			}
			break;
		default:
			break;
		}
		for (size_t i = 0; !rc && i < rotated.count; ++i) {
			if (rotated.items[i].store) {
				az_tex_t *root = rotated.items[i].root;
				rc = az_copy_rotated_surface(&batch, root, true);
				if (!rc) screen_mask |= az_note_screen_write(&batch, root);
			}
		}
		if (!batch.screen_io_seen && op_code != AZ_OP_NOP) batch.previous_screen_bo = 0u;
		if (prof_on && rc == 0 && op_code != AZ_OP_BEGIN_RENDER_PASS) {
			uint8_t kind = 0xffu;
			if (op_code == AZ_OP_BEGIN_COMPUTE) {
				kind = AZ_PK_COMPUTE;
			} else if (op_code == AZ_OP_BLIT_FILL || op_code == AZ_OP_BLIT_COPY_BUF ||
			    op_code == AZ_OP_BLIT_COPY_TEX || op_code == AZ_OP_BLIT_BUF_TO_TEX ||
			    op_code == AZ_OP_BLIT_TEX_TO_BUF || op_code == AZ_OP_BLIT_GEN_MIPS) {
				kind = AZ_PK_BLIT;
			} else if (op_code == AZ_OP_WAIT_EVENT) {
				kind = AZ_PK_WAIT;
			}
			if (kind != 0xffu) {
				az_prof_op_t pop;
				memset(&pop, 0, sizeof(pop));
				pop.kind = kind;
				az_prof_after_op(&batch, &pop);
			}
		}
	}

	uint32_t tail_fence = 0u;
	if (rotated.items != rotated.local) free(rotated.items);
	if (rc == 0 && screen_mask != 0u) {
		/* 帧末：主屏影子 -> 真实 IOSurface（GPU 双线性预缩放），与本帧同一次提交入核 */
		int prc = az_emit_screen_present(&batch, screen_mask);
		if (prc != 0) {
			rc = prc;
			static int warned = 0;
			if (!warned) {
				warned = 1;
				fprintf(stderr, "[az-metal] screen present blit failed: %d\n", prc);
			}
		} else if (prof_on) {
			az_prof_op_t pop;
			memset(&pop, 0, sizeof(pop));
			pop.kind = AZ_PK_PRESENT;
			az_prof_after_op(&batch, &pop);
		}
	}
	if (rc == 0) {
		rc = az_batch_flush(&batch, &tail_fence);
	} else {
		uint32_t dummy = 0u;
		(void)az_batch_flush(&batch, &dummy);
	}
	if (tail_fence == 0u) {
		pthread_mutex_lock(&q->dev->lock);
		tail_fence = q->dev->submitted_fence;
		pthread_mutex_unlock(&q->dev->lock);
	}
	if (rc == 0 && tail_fence != 0u) {
		if (batch.screen_stores || batch.screen_loads) {
			atomic_fetch_add_explicit(&q->dev->screen_full_loads, batch.screen_loads, memory_order_relaxed);
			atomic_fetch_add_explicit(&q->dev->screen_full_stores, batch.screen_stores, memory_order_relaxed);
			atomic_fetch_add_explicit(&q->dev->screen_adjacent_reloads, batch.adjacent_reloads, memory_order_relaxed);
			atomic_fetch_add_explicit(&q->dev->screen_same_submit_reloads, batch.same_submit_reloads, memory_order_relaxed);
		}
		for (uint32_t idx = 0u; idx < AZ_SCREEN_SHADOW_MAX; idx++) {
			const uint32_t bit = 1u << idx;
			if ((batch.screen_present_mask & bit) == 0u) {
				continue;
			}
			const bool direct = (batch.screen_direct_mask & bit) != 0u;
			az_dev_commit_screen_present(q->dev, idx, batch.screen_surface_cpu[idx], direct,
			    batch.screen_direct_slots[idx], batch.screen_direct_gens[idx]);
		}
	}
	if (prof_on) az_prof_end(&batch, rc, tail_fence);
	az_tune_ticket_end(rc, tail_fence);
	tk->tail_fence = tail_fence;
	tk->screen_present = rc == 0 && tail_fence && batch.screen_present_mask;
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	/* Counts are local to this recording thread. One line per 512 buffers when AZ_METAL_DIAG=1. */
	if (az_metal_diag_enabled()) {
		static _Thread_local uint32_t hint_batches;
		static _Thread_local uint64_t hint_queries, hint_hits, touch_queries, touch_hits;
		static _Thread_local uint64_t private_copies, actual_submissions;
		static _Thread_local uint64_t range_hits;
		static _Thread_local uint64_t inline_queries, inline_hits, inline_bytes;
		inline_queries += batch.inline_queries;
		inline_hits += batch.inline_hits;
		inline_bytes += batch.inline_saved_bytes;
		private_copies += batch.upload_copies;
		range_hits += batch.upload_range_hits;
		actual_submissions += batch.upload_submissions;
		hint_queries += batch.bo_lookups;
		hint_hits += batch.bo_hint_hits;
		touch_queries += batch.touch_queries;
		touch_hits += batch.touch_hits;
		if (++hint_batches == 512u) {
			az_shader_report_compares();
			fprintf(stderr, "[az-upload-publish][%s:%d] cb=%u copies=%llu submits=%llu\n",
			    getprogname(), (int)getpid(), hint_batches, (unsigned long long)private_copies,
			    (unsigned long long)actual_submissions);
			fprintf(stderr, "[az-upload-range][%s:%d] cb=%u copies=%llu reused=%llu\n",
			    getprogname(), (int)getpid(), hint_batches, (unsigned long long)private_copies,
			    (unsigned long long)range_hits);
			range_hits = 0u;
			fprintf(stderr, "[az-inline-const][%s:%d] cb=%u eligible=%llu reused=%llu bytes=%llu\n",
			    getprogname(), (int)getpid(), hint_batches, (unsigned long long)inline_queries,
			    (unsigned long long)inline_hits, (unsigned long long)inline_bytes);
			inline_queries = inline_hits = inline_bytes = 0u;
			private_copies = actual_submissions = 0u;
			fprintf(stderr, "[az-bo-index][%s:%d] cb=%u lookups=%llu hits=%llu\n",
			    getprogname(), (int)getpid(), hint_batches, (unsigned long long)hint_queries,
			    (unsigned long long)hint_hits);
			fprintf(stderr, "[az-touch-index][%s:%d] cb=%u lookups=%llu hits=%llu\n",
			    getprogname(), (int)getpid(), hint_batches, (unsigned long long)touch_queries,
			    (unsigned long long)touch_hits);
			hint_batches = 0u;
			hint_hits = hint_queries = 0u;
			touch_hits = touch_queries = 0u;
		}
	}
#endif
	az_batch_destroy(&batch);
	return rc;
}

/* ============================================================================
 * Group 3: Queue 双线程流水线 (Inline 零竞态同步入核 + Submit Worker + Ordered Completion)
 * ============================================================================ */

static bool
az_stream_has_wait_event(const az_cmd_stream_t *stream)
{
	if (stream == NULL) {
		return false;
	}
	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(stream, &it);
	const az_cmd_hdr_t *hdr = NULL;
	while ((hdr = az_cmd_stream_iter_next(&it)) != NULL) {
		if (hdr->op == AZ_OP_WAIT_EVENT) {
			return true;
		}
	}
	return false;
}

/*
 * r476 提交链路延迟统计（每 5 秒一行）：
 *   q    = az_queue_submit -> 开始录制（排队等待）
 *   enc  = 录制 PM4 + 入核（CPU 耗时）
 *   done = 入核 -> 完工线程确认 GPU 完成（含 GPU 执行 + 探活退避延迟）
 * 用于区分卡顿是 GPU 慢、CPU 录制慢还是完工通知慢。
 */
static pthread_mutex_t g_lat_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_lat_n, g_lat_urgent, g_lat_slow;
static double   g_lat_q, g_lat_enc, g_lat_done, g_lat_qmax, g_lat_encmax, g_lat_donemax, g_lat_last;

static void
az_lat_note(const az_cmd_ticket_t *tk)
{
	if (tk == NULL || tk->t_submit_s <= 0.0 || tk->t_flush_s <= 0.0) {
		return;
	}
	const double q = tk->gpu_start_s - tk->t_submit_s;
	const double enc = tk->t_flush_s - tk->gpu_start_s;
	const double done = tk->gpu_end_s - tk->t_flush_s;
	pthread_mutex_lock(&g_lat_lock);
	g_lat_n++;
	g_lat_q += q; g_lat_enc += enc; g_lat_done += done;
	if (q > g_lat_qmax) g_lat_qmax = q;
	if (enc > g_lat_encmax) g_lat_encmax = enc;
	if (done > g_lat_donemax) g_lat_donemax = done;
	if (atomic_load_explicit(&((az_cmd_ticket_t *)tk)->urgent_wait, memory_order_relaxed)) g_lat_urgent++;
	if (done > 0.004) g_lat_slow++;
	static uint32_t s_lat_dumps = 0u;
	if (done > 0.040 && s_lat_dumps < 16u) {
		s_lat_dumps++;
#ifndef AZ_HOST_TEST
		fprintf(stderr, "[az-lat-slow][%d] q=%.0fus enc=%.0fus done=%.0fus fence=%u urgent=%d\n",
		    (int)getpid(), q * 1e6, enc * 1e6, done * 1e6, tk->tail_fence,
		    (int)atomic_load_explicit(&((az_cmd_ticket_t *)tk)->urgent_wait, memory_order_relaxed));
#endif
	}
	const double now = tk->gpu_end_s;
	if (g_lat_last == 0.0) {
		g_lat_last = now;
	} else if (now - g_lat_last >= 5.0 && g_lat_n > 0u) {
#if defined(__APPLE__)
		const char *pn = getprogname();
#else
		const char *pn = "host";
#endif
#ifndef AZ_HOST_TEST
		fprintf(stderr, "[az-lat][%s:%d] cb=%llu q=%.0f/%.0fus enc=%.0f/%.0fus done=%.0f/%.0fus urgent=%llu done>4ms=%llu sync=%llu/%lluus gpumips=%llu\n",
		    pn != NULL ? pn : "?", (int)getpid(), (unsigned long long)g_lat_n,
		    g_lat_q * 1e6 / (double)g_lat_n, g_lat_qmax * 1e6,
		    g_lat_enc * 1e6 / (double)g_lat_n, g_lat_encmax * 1e6,
		    g_lat_done * 1e6 / (double)g_lat_n, g_lat_donemax * 1e6,
		    (unsigned long long)g_lat_urgent, (unsigned long long)g_lat_slow,
		    (unsigned long long)atomic_exchange_explicit(&g_sync_blit_n, 0ULL, memory_order_relaxed),
		    (unsigned long long)atomic_exchange_explicit(&g_sync_blit_us, 0ULL, memory_order_relaxed),
		    (unsigned long long)atomic_exchange_explicit(&g_gpu_mips_n, 0ULL, memory_order_relaxed));
#else
		(void)pn;
#endif
		g_lat_n = g_lat_urgent = g_lat_slow = 0u;
		g_lat_q = g_lat_enc = g_lat_done = g_lat_qmax = g_lat_encmax = g_lat_donemax = 0.0;
		g_lat_last = now;
	}
	pthread_mutex_unlock(&g_lat_lock);
}

/* 调用前调用方必须在 q->lock 下先独占置位 q->submit_in_flight = true */
static void
az_queue_run_ticket_submit(az_queue_t *q, az_cmd_ticket_t *tk)
{
	tk->gpu_start_s = az_now_sec();
	int rc = az_exec_ticket_stream(q, tk);
	tk->t_flush_s = az_now_sec();
	az_dev_note_submit_drained(q->dev, tk->submit_seq);

	/* 先更新状态并触发 on_scheduled 回调，再标记 sched_notified 唤醒 wait_scheduled */
	pthread_mutex_lock(&tk->lock);
	tk->status = (rc == 0) ? AZ_CB_STATUS_SCHEDULED : AZ_CB_STATUS_ERROR;
	tk->error_code = rc;
	if (rc != 0) {
		snprintf(tk->error_msg, sizeof(tk->error_msg), "%s", az_last_error());
	}
	pthread_mutex_unlock(&tk->lock);

	if (tk->info.on_scheduled != NULL) {
		tk->info.on_scheduled(tk->info.scheduled_ctx, tk->status, rc);
	}

	pthread_mutex_lock(&tk->lock);
	tk->sched_notified = true;
	pthread_cond_broadcast(&tk->cond);
	pthread_mutex_unlock(&tk->lock);

	/* 送入 Ordered Completion 队列并归还 submit_in_flight，严格保持 FIFO 提交与回调顺序 */
	pthread_mutex_lock(&q->lock);
	if (q->comp_tail != NULL) {
		q->comp_tail->next = tk;
	} else {
		q->comp_head = tk;
	}
	q->comp_tail = tk;
	q->submit_in_flight = false;
	pthread_cond_signal(&q->comp_cond);
	if (q->submit_head != NULL || q->shutting_down) {
		pthread_cond_broadcast(&q->submit_cond);
	}
	pthread_mutex_unlock(&q->lock);
}

static void *
az_queue_submit_worker(void *arg)
{
	az_queue_t *q = (az_queue_t *)arg;
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	pthread_setname_np("AZMetal.Submit");
#endif
	for (;;) {
		pthread_mutex_lock(&q->lock);
		while ((q->submit_head == NULL || q->submit_in_flight) &&
		       (!q->shutting_down || q->submit_in_flight)) {
			pthread_cond_wait(&q->submit_cond, &q->lock);
		}
		if (q->submit_head == NULL && q->shutting_down && !q->submit_in_flight) {
			pthread_mutex_unlock(&q->lock);
			break;
		}
		az_cmd_ticket_t *tk = q->submit_head;
		q->submit_head = tk->next;
		if (q->submit_head == NULL) {
			q->submit_tail = NULL;
		}
		tk->next = NULL;
		q->submit_in_flight = true;
		pthread_mutex_unlock(&q->lock);

		az_queue_run_ticket_submit(q, tk);
	}
	return NULL;
}

static void *
az_queue_comp_worker(void *arg)
{
	az_queue_t *q = (az_queue_t *)arg;
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	pthread_setname_np("AZMetal.Completion");
#endif
	struct az_present_poll history = {0};
	unsigned screens = 0u, folds = 0u, probes = 0u, timed_waits = 0u;
	for (;;) {
		pthread_mutex_lock(&q->lock);
		while (q->comp_head == NULL && !q->shutting_down) {
			pthread_cond_wait(&q->comp_cond, &q->lock);
		}
		if (q->comp_head == NULL && q->shutting_down) {
			pthread_mutex_unlock(&q->lock);
			break;
		}
		az_cmd_ticket_t *tk = q->comp_head;
		q->comp_head = tk->next;
		if (q->comp_head == NULL) {
			q->comp_tail = NULL;
		}
		tk->next = NULL;
		pthread_mutex_unlock(&q->lock);

		int wait_rc = 0;
		const bool present = tk->screen_present && tk->signal_count == 0u;
		const bool app_present = !present && tk->info.has_present;
		const uint64_t submit_us = (uint64_t)(tk->t_flush_s * 1e6);
		bool slow_present = false;
		if (tk->tail_fence != 0u) {
			/*
			 * r468 驯服后台 comp_worker：内核 kHakiosWaitFence 轮询间隔为 25~50us，
			 * 每帧后台主动调用会把 kernel_task 打到 149% 且触发热节流。
			 * 改为先零睡眠探活，普通任务温和退避 (250us->350us->500us->1000us)；
			 * r697: 携带 presentDrawable: 的 App/3D 呈现帧改用低抖动退避 (150us->200us->300us->400us)，
			 * 消除 1ms 尾延迟导致的 VSync 边缘丢帧，同时避免忙等打高 kernel_task；
			 * 一旦前台调用 waitUntilCompleted 立即通过 urgent_cond 唤醒直通 wait_fence。
			 */
			if (present) probes++;
			if (!az_dev_probe_fence_nowait(q->dev, tk->tail_fence)) {
				bool done = false;
				bool urgent = atomic_load_explicit(&tk->urgent_wait, memory_order_acquire);
				static const uint32_t k_backoff_us[4] = { 250u, 350u, 500u, 1000u };
				static const uint32_t k_app_present_backoff_us[4] = { 150u, 200u, 300u, 400u };
				const uint32_t *backoff_tbl = app_present ? k_app_present_backoff_us : k_backoff_us;
				uint32_t step = 0u;
				const double begin = az_now_sec();
				const uint64_t begin_us = (uint64_t)(begin * 1e6);
				bool fold = present && az_present_fold_first_wait(&history, submit_us, begin_us);
#ifdef AZ_HOST_TEST
				/* Mock devices may retire a pending fence only on the blocking call. */
				const double deadline = begin + 0.002;
#else
				const double deadline = begin + 2.0;
#endif
				while (!done && !urgent && az_now_sec() < deadline) {
					uint32_t wait_us = backoff_tbl[step];
					if (fold) {
						/* Wake at the old third deadline. A foreground waiter still
						 * signals urgent_cond and gets the immediate hardware wait. */
						wait_us = 1100u - (uint32_t)(begin_us - submit_us);
						step = 3u;
					} else if (step < 3u) {
						++step;
					}
					pthread_mutex_lock(&q->lock);
					urgent = atomic_load_explicit(&tk->urgent_wait, memory_order_acquire);
					if (!urgent && !q->shutting_down) {
						struct timespec ts;
						az_abs_timespec_us(wait_us, &ts);
						if (present) {
							timed_waits++;
							if (fold) folds++;
						}
						(void)pthread_cond_timedwait(&q->urgent_cond, &q->lock, &ts);
					}
					const bool stopping = q->shutting_down;
					pthread_mutex_unlock(&q->lock);
					fold = false;
					if (present) probes++;
					/* The time before a negative probe is a lower bound on
					 * completion. A delayed positive callback cannot train it. */
					bool past_third = present && step == 3u &&
					    az_now_sec() - tk->t_flush_s >= 0.001100;
					if (az_dev_probe_fence_nowait(q->dev, tk->tail_fence)) {
						done = true;
						break;
					}
					if (past_third) slow_present = true;
					urgent = atomic_load_explicit(&tk->urgent_wait, memory_order_acquire);
					if (stopping) {
						urgent = true;
						break;
					}
				}
				if (!done) {
					atomic_fetch_add_explicit(&q->dev->wait_fence_urgent, 1ULL, memory_order_relaxed);
					wait_rc = az_dev_wait_fence(q->dev, tk->tail_fence, urgent ? 2000u : 200u);
				}
			}
		}
		if (present) {
			az_present_poll_observed(&history, submit_us, slow_present && !wait_rc &&
			    !atomic_load_explicit(&tk->urgent_wait, memory_order_acquire));
			if (++screens == 512u) {
				if (az_metal_diag_enabled()) {
					fprintf(stderr, "[az-present-poll] pid=%d screens=%u folded=%u probes=%u timed_waits=%u\n",
					    (int)getpid(), screens, folds, probes, timed_waits);
				}
				screens = folds = probes = timed_waits = 0u;
			}
		}
		tk->gpu_end_s = az_now_sec();
		az_lat_note(tk);

		/* 在回调 on_completed 之前按序触发所有已录制的 Event 信号 */
		for (uint32_t i = 0; i < tk->signal_count; i++) {
			if (tk->signals[i].event != NULL) {
				az_event_signal_cpu(tk->signals[i].event, tk->signals[i].value);
				az_event_release(tk->signals[i].event);
				tk->signals[i].event = NULL;
			}
		}
		tk->signal_count = 0u;

		pthread_mutex_lock(&tk->lock);
		if (tk->error_code == 0 && wait_rc != 0) {
			tk->error_code = wait_rc;
			snprintf(tk->error_msg, sizeof(tk->error_msg), "GPU wait_fence(%u) err=%d",
			    tk->tail_fence, wait_rc);
		}
		tk->status = (tk->error_code == 0) ? AZ_CB_STATUS_COMPLETED : AZ_CB_STATUS_ERROR;
		const az_cb_status_t st = tk->status;
		const int32_t ec = tk->error_code;
		pthread_mutex_unlock(&tk->lock);

		if (tk->info.on_completed != NULL) {
			tk->info.on_completed(tk->info.completed_ctx, st, ec);
		}

		pthread_mutex_lock(&tk->lock);
		tk->comp_notified = true;
		tk->queue = NULL;
		pthread_cond_broadcast(&tk->cond);
		pthread_mutex_unlock(&tk->lock);

		/* 释放队列对 Ticket 的持有引用 */
		az_ticket_release(tk);
	}
	return NULL;
}

az_queue_t *
az_queue_create(az_dev_t *dev, uint32_t max_cmd_buffers)
{
	if (dev == NULL) {
		return NULL;
	}
	az_queue_t *q = (az_queue_t *)calloc(1, sizeof(*q));
	if (q == NULL) {
		return NULL;
	}
	atomic_init(&q->ref_count, 1u);
	q->dev = dev;
	q->max_cmd_buffers = (max_cmd_buffers > 0u) ? max_cmd_buffers : 64u;
	pthread_mutex_init(&q->lock, NULL);
	pthread_cond_init(&q->submit_cond, NULL);
	pthread_cond_init(&q->comp_cond, NULL);
	pthread_cond_init(&q->urgent_cond, NULL);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
#if defined(__APPLE__)
	pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	if (pthread_create(&q->submit_thread, &attr, az_queue_submit_worker, q) != 0) {
		pthread_attr_destroy(&attr);
		pthread_cond_destroy(&q->urgent_cond);
		pthread_cond_destroy(&q->comp_cond);
		pthread_cond_destroy(&q->submit_cond);
		pthread_mutex_destroy(&q->lock);
		free(q);
		return NULL;
	}
	if (pthread_create(&q->comp_thread, &attr, az_queue_comp_worker, q) != 0) {
		pthread_attr_destroy(&attr);
		pthread_mutex_lock(&q->lock);
		q->shutting_down = true;
		pthread_cond_broadcast(&q->submit_cond);
		pthread_mutex_unlock(&q->lock);
		pthread_join(q->submit_thread, NULL);
		pthread_cond_destroy(&q->urgent_cond);
		pthread_cond_destroy(&q->comp_cond);
		pthread_cond_destroy(&q->submit_cond);
		pthread_mutex_destroy(&q->lock);
		free(q);
		return NULL;
	}
	pthread_attr_destroy(&attr);
	return q;
}

void
az_queue_retain(az_queue_t *q)
{
	if (q != NULL) {
		atomic_fetch_add_explicit(&q->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_queue_release(az_queue_t *q)
{
	if (q == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&q->ref_count, 1u, memory_order_acq_rel) != 1u) {
		return;
	}
	pthread_mutex_lock(&q->lock);
	q->shutting_down = true;
	pthread_cond_broadcast(&q->submit_cond);
	pthread_cond_broadcast(&q->comp_cond);
	pthread_cond_broadcast(&q->urgent_cond);
	pthread_mutex_unlock(&q->lock);

	pthread_join(q->submit_thread, NULL);
	/* 等 submit_worker 把剩余 item 全推进 comp 队列后再次广播 comp_cond / urgent_cond */
	pthread_mutex_lock(&q->lock);
	pthread_cond_broadcast(&q->comp_cond);
	pthread_cond_broadcast(&q->urgent_cond);
	pthread_mutex_unlock(&q->lock);
	pthread_join(q->comp_thread, NULL);
	if (q->screen_sys_scratch) az_tex_release(q->screen_sys_scratch);
	if (q->screen_vsc_buffer) az_buf_release(q->screen_vsc_buffer);
	if (q->screen_vsc_work) az_buf_release(q->screen_vsc_work);
	if (q->app_vsc_work) az_buf_release(q->app_vsc_work);

	pthread_cond_destroy(&q->urgent_cond);
	pthread_cond_destroy(&q->comp_cond);
	pthread_cond_destroy(&q->submit_cond);
	pthread_mutex_destroy(&q->lock);
	free(q);
}

void
az_queue_set_priority(az_queue_t *q, uint32_t fg_prio, uint32_t bg_prio)
{
	if (q != NULL) {
		q->fg_prio = fg_prio;
		q->bg_prio = bg_prio;
	}
}

az_cmd_ticket_t *
az_queue_submit(az_queue_t *q, const az_cb_submit_info_t *info)
{
	if (q == NULL || info == NULL || info->stream == NULL) {
		az_set_last_error("az_queue_submit invalid args");
		return NULL;
	}
	az_cmd_ticket_t *tk = (az_cmd_ticket_t *)calloc(1, sizeof(*tk));
	if (tk == NULL) {
		return NULL;
	}
	/* 引用计数初值为 2：1 份归队列执行完毕释放，1 份返回给调用方 */
	atomic_init(&tk->ref_count, 2u);
	pthread_mutex_init(&tk->lock, NULL);
	pthread_cond_init(&tk->cond, NULL);
	tk->status = AZ_CB_STATUS_COMMITTED;
	tk->queue = q;
	tk->t_submit_s = az_now_sec();
	atomic_init(&tk->urgent_wait, false);
	tk->info = *info;

	const bool has_wait_ev = az_stream_has_wait_event(info->stream);
	az_dev_note_submit_enqueued(q->dev, &tk->submit_seq);
	pthread_mutex_lock(&q->lock);
	if (q->shutting_down) {
		pthread_mutex_unlock(&q->lock);
		az_dev_note_submit_drained(q->dev, tk->submit_seq);
		pthread_cond_destroy(&tk->cond);
		pthread_mutex_destroy(&tk->lock);
		free(tk);
		return NULL;
	}
	if (!has_wait_ev && q->submit_head == NULL && !q->submit_in_flight) {
		/*
		 * r469 全进程零竞态同步入核快路径：无 WAIT_EVENT 且提交队列空闲时，直接在调用线程完成
		 * PM4 录制 + kHakiosSubmit 入核（挂好跨进程 IOSurface surface->drawn fence）并交由 comp_worker
		 * 异步退避完工；零跨线程唤醒且并发/回调重入时自动回退 submit_head 保严格 FIFO 零死锁。
		 */
		q->submit_in_flight = true;
		pthread_mutex_unlock(&q->lock);
		az_queue_run_ticket_submit(q, tk);
		return tk;
	}
	if (q->submit_tail != NULL) {
		q->submit_tail->next = tk;
	} else {
		q->submit_head = tk;
	}
	q->submit_tail = tk;
	if (!q->submit_in_flight) {
		pthread_cond_signal(&q->submit_cond);
	}
	pthread_mutex_unlock(&q->lock);
	return tk;
}

void
az_ticket_retain(az_cmd_ticket_t *t)
{
	if (t != NULL) {
		atomic_fetch_add_explicit(&t->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_ticket_release(az_cmd_ticket_t *t)
{
	if (t == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&t->ref_count, 1u, memory_order_acq_rel) == 1u) {
		for (uint32_t i = 0; i < t->signal_count; i++) {
			if (t->signals[i].event != NULL) {
				az_event_release(t->signals[i].event);
			}
		}
		pthread_cond_destroy(&t->cond);
		pthread_mutex_destroy(&t->lock);
		free(t);
	}
}

az_cb_status_t
az_ticket_status(const az_cmd_ticket_t *t)
{
	if (t == NULL) {
		return AZ_CB_STATUS_ERROR;
	}
	az_cmd_ticket_t *mt = (az_cmd_ticket_t *)(uintptr_t)t;
	pthread_mutex_lock(&mt->lock);
	az_cb_status_t st = mt->status;
	pthread_mutex_unlock(&mt->lock);
	return st;
}

int
az_ticket_wait_scheduled(az_cmd_ticket_t *t, uint32_t timeout_ms)
{
	if (t == NULL) {
		return -EINVAL;
	}
	/* 严禁在 wait_scheduled 中置位 urgent_wait（仅 waitUntilCompleted 才可唤醒 comp_worker 直通 wait_fence） */
	pthread_mutex_lock(&t->lock);
	if (timeout_ms == 0u) {
		while (!t->sched_notified) {
			pthread_cond_wait(&t->cond, &t->lock);
		}
		pthread_mutex_unlock(&t->lock);
		return 0;
	}
	struct timespec ts;
	az_abs_timespec_ms(timeout_ms, &ts);
	while (!t->sched_notified) {
		if (pthread_cond_timedwait(&t->cond, &t->lock, &ts) == ETIMEDOUT) {
			break;
		}
	}
	const bool ok = t->sched_notified;
	pthread_mutex_unlock(&t->lock);
	return ok ? 0 : -ETIMEDOUT;
}

int
az_ticket_wait_completed(az_cmd_ticket_t *t, uint32_t timeout_ms)
{
	if (t == NULL) {
		return -EINVAL;
	}
	pthread_mutex_lock(&t->lock);
	if (!t->comp_notified) {
		atomic_store_explicit(&t->urgent_wait, true, memory_order_release);
		if (t->queue != NULL) {
			pthread_mutex_lock(&t->queue->lock);
			pthread_cond_broadcast(&t->queue->urgent_cond);
			pthread_mutex_unlock(&t->queue->lock);
		}
	}
	if (timeout_ms == 0u) {
		while (!t->comp_notified) {
			pthread_cond_wait(&t->cond, &t->lock);
		}
		pthread_mutex_unlock(&t->lock);
		return 0;
	}
	struct timespec ts;
	az_abs_timespec_ms(timeout_ms, &ts);
	while (!t->comp_notified) {
		if (pthread_cond_timedwait(&t->cond, &t->lock, &ts) == ETIMEDOUT) {
			break;
		}
	}
	const bool ok = t->comp_notified;
	pthread_mutex_unlock(&t->lock);
	return ok ? 0 : -ETIMEDOUT;
}

void
az_ticket_gpu_times(const az_cmd_ticket_t *t, double *out_start_s, double *out_end_s)
{
	if (t == NULL) {
		if (out_start_s != NULL) *out_start_s = 0.0;
		if (out_end_s != NULL) *out_end_s = 0.0;
		return;
	}
	if (out_start_s != NULL) *out_start_s = t->gpu_start_s;
	if (out_end_s != NULL) *out_end_s = t->gpu_end_s;
}

const char *
az_ticket_error_string(const az_cmd_ticket_t *t)
{
	if (t == NULL) {
		return "null ticket";
	}
	return t->error_msg[0] != '\0' ? t->error_msg : "";
}
