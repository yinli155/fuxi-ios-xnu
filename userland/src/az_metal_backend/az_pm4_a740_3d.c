/*
 * AdrenoZero-Metal M3-Beta A740 Sysmem 3D 硬件 PM4 发射器 (az_pm4_a740_3d.c)
 *
 * 100% 洁净室 MIT 纯 C 实现：
 *   - 空绘制 RenderPass 直接走 R2D 硬件并行清屏；
 *   - 有绘制命令的 RenderPass 启用 A740 RM6_DIRECT_RENDER Sysmem 管线，完整支持：
 *     * 多格式 MRT (BGRA8/RGBA8/RGBA16F/RGBA32F/R8/RG8/Depth32F/Depth24S8)
 *     * 顶点缓冲 (VFD_FETCH/DECODE/DEST) 与无缓冲 vertex_id 全屏三角/矩形 (Aweme / CA 主力场景)
 *     * VS + FS Program、VPC 链接表 (az_stage_linkage_t)、flat/smooth 插值
 *     * UBO / SSBO / setBytes / Texture / NV12 双平面采样 / API & Inline Sampler
 *     * Viewport / Scissor / Cull / Winding / DepthStencil / Independent Blend / Direct+Indexed Draw
 */
#include "../az_metal_compiler/az_ir3_compiler.h"
#include "../az_metal_compiler/az_pipeline_bridge.h"
#include "az_a740_3d_regs.h"
#include "az_pm4_hooks.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

az_selftest_render_pso_fn g_az_st_gfx_hook = NULL;

/*
 * r472 轻载局部重绘选路在线 A/B：
 *   真机默认每 10 秒在「≤32 Draw 的 LOAD+STORE Pass 走 Sysmem」(相位 S) 与「全部走 GMEM」(相位 G) 之间切换，
 *   配合 az-prof GPU 分段计时，在同一次开机、同一批画面上直接对比两条路径的真实耗时。
 *   AZ_LIGHT_SYSMEM_DRAWS=<n> 固定阈值（关闭 A/B）；AZ_LIGHT_SYSMEM_AB=0 关闭 A/B 并固定为 32。
 *   主机单测（AZ_HOST_TEST）默认关闭 A/B。
 */
static int g_light_cfg = -1;      /* -1 未初始化；>=0 固定阈值；-2 A/B */
static int g_light_dirty_pm = -1; /* r473：轻载 Sysmem 还要求脏区占帧面积 ≤ 该千分比 */

/* r473：本线程上一个 RenderPass 的脏区千分比（供 az-prof 统计） */
static _Thread_local uint32_t s_last_pass_dirty_pm;

uint32_t
az_last_pass_dirty_permille(void)
{
	return s_last_pass_dirty_pm;
}

static void
az_light_cfg_init(void)
{
	if (g_light_cfg != -1) {
		return;
	}
	/* r473：r472 实测 A/B 已完成，默认固定 32；AZ_LIGHT_SYSMEM_AB=1 可重新打开 10 秒轮换 */
	int cfg = 32;
	const char *ab = getenv("AZ_LIGHT_SYSMEM_AB");
	if (ab != NULL && ab[0] == '1') {
		cfg = -2;
	}
	const char *env_light = getenv("AZ_LIGHT_SYSMEM_DRAWS");
	if (env_light != NULL && env_light[0] != '\0') {
		const int v = atoi(env_light);
		cfg = (v < 0) ? 0 : v;
	}
	int dpm = 60;
#ifdef AZ_HOST_TEST
	dpm = 1000;   /* 主机单测保持 r471 的纯 Draw 数门限语义 */
#endif
	const char *env_dpm = getenv("AZ_LIGHT_SYSMEM_DIRTY_PM");
	if (env_dpm != NULL && env_dpm[0] != '\0') {
		const int v = atoi(env_dpm);
		dpm = (v < 0) ? 0 : (v > 1000 ? 1000 : v);
	}
	g_light_dirty_pm = dpm;
	g_light_cfg = cfg;
}

uint32_t
az_light_ab_phase(void)
{
	az_light_cfg_init();
	if (g_light_cfg >= 0) {
		return (g_light_cfg > 0) ? 0u : 1u;
	}
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((ts.tv_sec / 10) & 1);
}

static uint32_t
az_light_sysmem_limit(void)
{
	az_light_cfg_init();
	if (g_light_cfg >= 0) {
		return (uint32_t)g_light_cfg;
	}
	return (az_light_ab_phase() == 0u) ? 32u : 0u;
}

/*
 * ============================================================================
 * r474 Pass 级自适应选路（GPU 实测择优）
 * r472/r473 实测：CoreAnimation 每个 Pass 都是全屏 Viewport/Scissor（脏区恒为 100%），
 * 同一类主屏 Pass 走 GMEM 稳定约 700~1000us（整屏 Load+Store），走 Sysmem 时从 20us 到 4ms 不等，
 * Draw 数、面积都无法预判。于是按 Pass 结构签名（尺寸/附件/动作/PSO 序列/Draw 数）
 * 对两条路径各实测若干次（WFI + CP_ALWAYS_ON_COUNTER 打点），之后永远走更快的那条，
 * 并定期复测。两条路径的像素结果由 Test 7/7b/8 真机逐像素对拍保证一致。
 * 关闭：AZ_PASS_TUNE=0 或真机存在 /private/var/db/az_no_pass_tune。
 * ============================================================================
 */
#define AZ_TUNE_ENT    256u
#define AZ_SMALL_TUNE_ENT 128u
#define AZ_SCREEN_TUNE_ENT 32u
#define AZ_TUNE_SLOTS  64u
#define AZ_TUNE_MAXDRAWS 160u

typedef struct az_tune_ent {
	uint64_t sig;
	uint32_t n[2];      /* 0 = GMEM，1 = Sysmem */
	uint64_t sum[2];    /* tick 累计（n 达 16 时与 n 一起减半，形成滑动平均） */
	uint64_t uses;
	bool     used;
	bool     reported;
} az_tune_ent_t;

typedef struct az_tune_slot {
	uint64_t sig;
	uint32_t fence;
	uint16_t ent;
	uint8_t  mode;
	uint8_t  state;     /* 0 空闲 1 已发射待定 fence 2 等 fence 完成 */
	bool     ignore_sample;
} az_tune_slot_t;

static pthread_mutex_t g_tune_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_tune_on = -1;
static az_bo_t         g_tune_bo;
static bool            g_tune_bo_ok;
static az_tune_ent_t   g_tune_ent[AZ_TUNE_ENT + AZ_SMALL_TUNE_ENT + AZ_SCREEN_TUNE_ENT];
static unsigned        g_small_reports;
static az_tune_slot_t  g_tune_slot[AZ_TUNE_SLOTS];
static uint64_t        g_tune_pick[2], g_tune_meas, g_tune_drop, g_tune_shared;
static double          g_tune_last_print;
static _Thread_local uint64_t t_tune_mine;

static double
az_tune_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool
az_tune_enabled(void)
{
	if (g_tune_on < 0) {
		int on = 1;
#ifdef AZ_HOST_TEST
		on = 0;
#endif
		const char *e = getenv("AZ_PASS_TUNE");
		if (e != NULL && e[0] != '\0') {
			on = (e[0] != '0');
		}
#if defined(__APPLE__)
		if (on && access("/private/var/db/az_no_pass_tune", F_OK) == 0) {
			on = 0;
		}
#endif
		g_tune_on = on;
	}
	return g_tune_on == 1;
}

static inline uint64_t
az_tune_mix(uint64_t h, uint64_t v)
{
	h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
	return h * 0x100000001b3ULL;
}

/* 选路：返回 0 = GMEM，1 = Sysmem；需要实测时 *out_slot >= 0 */
static int
az_tune_decide(az_dev_t *dev, uint64_t sig, int *out_slot, const az_cmd_begin_render_pass_t *small,
    uint32_t draws, uint32_t fetch)
{
	*out_slot = -1;
	pthread_mutex_lock(&g_tune_lock);
	if (!g_tune_bo_ok) {
		g_tune_bo_ok = (az_bo_alloc(&dev->gpu, 4096ULL, true, &g_tune_bo) == 0 && g_tune_bo.cpu_ptr != NULL);
		if (!g_tune_bo_ok) {
			g_tune_on = 0;
			pthread_mutex_unlock(&g_tune_lock);
			return -1;
		}
	}
	const uint32_t hash = (uint32_t)(sig ^ (sig >> 31) ^ (sig >> 17));
	const bool screen_probe = small && small->width == AZ_SCREEN_LOGICAL_W && small->height == AZ_SCREEN_LOGICAL_H;
	uint32_t idx = hash & (AZ_TUNE_ENT - 1u);
	if (screen_probe) idx = AZ_TUNE_ENT + AZ_SMALL_TUNE_ENT + (hash & (AZ_SCREEN_TUNE_ENT - 1u));
	else if (small) idx = AZ_TUNE_ENT + (hash & (AZ_SMALL_TUNE_ENT - 1u));
	az_tune_ent_t *e = &g_tune_ent[idx];
	if (!e->used || e->sig != sig) {
		memset(e, 0, sizeof(*e));
		e->used = true;
		e->sig = sig;
	}
	e->uses++;
	int mode;
	bool measure = false;
	if (e->n[0] < 2u || e->n[1] < 2u) {
		mode = (e->n[1] < e->n[0]) ? 1 : 0;
		measure = true;
	} else {
		const uint64_t a0 = e->sum[0] / e->n[0];
		const uint64_t a1 = e->sum[1] / e->n[1];
		mode = (a1 < a0) ? 1 : 0;
		if (small && !e->reported && g_small_reports < 48u) {
			e->reported = true;
			++g_small_reports;
#if defined(__APPLE__)
			const char *name = getprogname();
#else
			const char *name = "host";
#endif
			fprintf(stderr, "[az-%s-tune][%s:%d] sig=%llx example=%ux%u draws=%u mask=%x fetch=%x g_ticks=%llu s_ticks=%llu pick=%c\n",
			    screen_probe ? "screen" : "small", name ? name : "?", (int)getpid(), (unsigned long long)sig, small->width, small->height,
			    draws, small->color_mask, fetch, (unsigned long long)a0, (unsigned long long)a1, mode ? 'S' : 'G');
		}
		/* r475：落败路径接近（< 1.5x）时每 512 次复测，差距大时每 4096 次才复测，避免反复踩慢路径 */
		const uint64_t win = (a1 < a0) ? a1 : a0, lose = (a1 < a0) ? a0 : a1;
		const uint64_t reexp_mask = (lose * 2u < win * 3u) ? 511u : 4095u;
		if ((e->uses & reexp_mask) == 0u) {
			mode ^= 1;          /* 定期复测落败路径，适应画面变化 */
			measure = true;
		} else if ((e->uses & 63u) == 0u) {
			measure = true;     /* 定期刷新胜出路径 */
		}
	}
	if (measure) {
		int s = -1;
		for (uint32_t i = 0u; i < AZ_TUNE_SLOTS; i++) {
			const az_tune_slot_t *slot = &g_tune_slot[i];
			if (slot->state == 0u) {
				if (s < 0) s = (int)i;
			} else if (slot->sig == sig && slot->mode == (uint8_t)mode) {
				/* A previous pass already timed this choice, either in the
				 * current recording or behind an outstanding fence. */
				g_tune_shared++;
				s = -1;
				break;
			}
		}
		if (s >= 0) {
			az_tune_slot_t *sl = &g_tune_slot[s];
			sl->sig = sig;
			sl->ent = (uint16_t)idx;
			sl->mode = (uint8_t)mode;
			sl->state = 1u;
			sl->ignore_sample = false;
			sl->fence = 0u;
			volatile uint64_t *ts = (volatile uint64_t *)g_tune_bo.cpu_ptr;
			ts[2u * (uint32_t)s] = 0u;
			ts[2u * (uint32_t)s + 1u] = 0u;
			az_cpu_write_barrier();
			t_tune_mine |= (1ULL << (uint32_t)s);
			*out_slot = s;
			g_tune_meas++;
		} else if (e->n[0] >= 2u && e->n[1] >= 2u) {
			/* Keep the known winner when no new sample will be taken. */
			mode = ((e->sum[1] / e->n[1]) < (e->sum[0] / e->n[0])) ? 1 : 0;
		}
	}
	g_tune_pick[mode]++;
	pthread_mutex_unlock(&g_tune_lock);
	return mode;
}

static void
az_tune_stamp(az_batch_ctx_t *ctx, int slot, uint32_t end)
{
	if (az_batch_reserve_dw(ctx, 12u) != 0 || az_batch_add_bo_rw(ctx, g_tune_bo.handle, true) != 0) {
		return;
	}
	az_gpu_t *g = az_batch_gpu(ctx);
	const uint64_t at = g_tune_bo.iova + ((uint64_t)(2u * (uint32_t)slot + end) * 8ULL);
	az_batch_end_r2d_if_active(ctx);
	az_cmd_emit_pkt7(g, AZ_PM4_WAIT_FOR_IDLE, 0u);
	az_cmd_emit_pkt7(g, 0x3eu, 3u);                         /* CP_REG_TO_MEM */
	az_cmd_emit_dw(g, 0x0980u | (2u << 18) | (1u << 30));    /* CP_ALWAYS_ON_COUNTER, 64bit */
	az_cmd_emit_dw(g, (uint32_t)(at & 0xffffffffULL));
	az_cmd_emit_dw(g, (uint32_t)(at >> 32));
}

static void
az_tune_cancel(int slot)
{
	if (slot < 0) return;
	pthread_mutex_lock(&g_tune_lock);
	g_tune_slot[slot].state = 0u;
	t_tune_mine &= ~(1ULL << (uint32_t)slot);
	pthread_mutex_unlock(&g_tune_lock);
}

#ifdef AZ_HOST_TEST
void  az_tune_test_reset(int on);
void *az_tune_test_bo_cpu(void);

void
az_tune_test_reset(int on)
{
	pthread_mutex_lock(&g_tune_lock);
	g_tune_on = on;
	memset(g_tune_ent, 0, sizeof(g_tune_ent));
	memset(g_tune_slot, 0, sizeof(g_tune_slot));
	t_tune_mine = 0u;
	g_tune_last_print = 0.0;
	pthread_mutex_unlock(&g_tune_lock);
}

void *
az_tune_test_bo_cpu(void)
{
	return g_tune_bo_ok ? g_tune_bo.cpu_ptr : NULL;
}
#endif

void
az_tune_ticket_end(int rc, uint32_t tail_fence)
{
	if (t_tune_mine == 0u) return;
	pthread_mutex_lock(&g_tune_lock);
	for (uint32_t i = 0u; i < AZ_TUNE_SLOTS; i++) {
		if ((t_tune_mine & (1ULL << i)) == 0u || g_tune_slot[i].state != 1u) continue;
		if (rc == 0 && tail_fence != 0u) {
			g_tune_slot[i].state = 2u;
			g_tune_slot[i].fence = tail_fence;
		} else {
			g_tune_slot[i].state = 0u;
		}
	}
	t_tune_mine = 0u;
	pthread_mutex_unlock(&g_tune_lock);
}

void
az_tune_ticket_begin(az_dev_t *dev)
{
	if (g_tune_on != 1 || !g_tune_bo_ok || dev == NULL) return;
	pthread_mutex_lock(&g_tune_lock);
	const volatile uint64_t *ts = (const volatile uint64_t *)g_tune_bo.cpu_ptr;
	bool any = false;
	for (uint32_t i = 0u; i < AZ_TUNE_SLOTS; i++) {
		az_tune_slot_t *sl = &g_tune_slot[i];
		if (sl->state != 2u) continue;
		if (!az_dev_probe_fence_nowait(dev, sl->fence)) continue;
		if (!any) { az_cpu_read_barrier(); any = true; }
		const uint64_t t0 = ts[2u * i], t1 = ts[2u * i + 1u];
		sl->state = 0u;
		if (sl->ignore_sample) continue;
		if (t0 == 0u || t1 <= t0 || t1 - t0 > 19200000ULL) {
			g_tune_drop++;
			continue;
		}
		az_tune_ent_t *e = &g_tune_ent[sl->ent];
		if (!e->used || e->sig != sl->sig) continue;
		const uint32_t m = sl->mode & 1u;
		const uint64_t dt = t1 - t0;
		const uint32_t o = m ^ 1u;
		/* r475：探索期首个样本已比另一路径慢 3 倍以上，直接按 2 个样本计，省掉第二次慢路径实测 */
		if (e->n[m] == 0u && e->n[o] >= 1u && dt > 3u * (e->sum[o] / e->n[o])) {
			e->n[m] = 2u;
			e->sum[m] = 2u * dt;
			continue;
		}
		e->n[m]++;
		e->sum[m] += dt;
		if (e->n[m] >= 16u) {
			e->n[m] /= 2u;
			e->sum[m] /= 2u;
		}
	}
	const double now = az_tune_now();
	if (g_tune_last_print == 0.0) {
		g_tune_last_print = now;
	} else if (now - g_tune_last_print >= 5.0) {
		uint32_t ents = 0u, win_sys = 0u, win_gmem = 0u;
		uint64_t gain = 0u;
		for (uint32_t i = 0u; i < AZ_TUNE_ENT; i++) {
			const az_tune_ent_t *e = &g_tune_ent[i];
			if (!e->used) continue;
			ents++;
			if (e->n[0] >= 2u && e->n[1] >= 2u) {
				const uint64_t a0 = e->sum[0] / e->n[0], a1 = e->sum[1] / e->n[1];
				if (a1 < a0) { win_sys++; gain += a0 - a1; } else { win_gmem++; gain += a1 - a0; }
			}
		}
#if defined(__APPLE__)
		const char *pn = getprogname();
#else
		const char *pn = "host";
#endif
		fprintf(stderr, "[az-tune][%s:%d] ent=%u decided(sys=%u gmem=%u) pick(gmem=%llu sys=%llu) meas=%llu drop=%llu avg_gain_per_sig=%lluus shared=%llu\n",
		    pn != NULL ? pn : "?", (int)getpid(), ents, win_sys, win_gmem,
		    (unsigned long long)g_tune_pick[0], (unsigned long long)g_tune_pick[1],
		    (unsigned long long)g_tune_meas, (unsigned long long)g_tune_drop,
		    (unsigned long long)(((win_sys + win_gmem) > 0u) ? (gain * 1000000ULL / 19200000ULL) / (win_sys + win_gmem) : 0u),
		    (unsigned long long)g_tune_shared);
		g_tune_pick[0] = g_tune_pick[1] = 0u;
		g_tune_meas = 0u;
		g_tune_drop = 0u;
		g_tune_shared = 0u;
		g_tune_last_print = now;
	}
	pthread_mutex_unlock(&g_tune_lock);
}

/* ---- PSO 只读桥接契约（弱符号，由 @az-compiler/az_pipeline_bridge.c 或单测提供强实现） ---- */
__attribute__((weak)) bool
az_render_pso_get_ir3(const az_render_pso_t *pso,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	(void)pso;
	if (out_vs != NULL) *out_vs = NULL;
	if (out_fs != NULL) *out_fs = NULL;
	if (out_link != NULL) *out_link = NULL;
	if (out_desc != NULL) *out_desc = NULL;
	return false;
}

#ifdef AZ_HOST_TEST
__attribute__((weak)) bool
az_render_pso_spec_binding(const az_render_pso_t *pso,
    uint32_t *out_fs_buf_slot, uint32_t *out_byte_size)
{
	(void)pso;
	if (out_fs_buf_slot != NULL) *out_fs_buf_slot = 0u;
	if (out_byte_size != NULL) *out_byte_size = 0u;
	return false;
}

__attribute__((weak)) bool
az_render_pso_get_ir3_specialized(az_render_pso_t *pso,
    const void *fs_buf_bytes, uint32_t fs_buf_size,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	(void)fs_buf_bytes;
	(void)fs_buf_size;
	return az_render_pso_get_ir3(pso, out_vs, out_fs, out_link, out_desc);
}
#endif

static inline void
az_query_render_pso_spec(const az_render_pso_t *pso, const az_stage_bindings_t *fs_bind,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	if (__builtin_expect(g_az_st_gfx_hook != NULL, 0)) {
		const void *vs_v = NULL, *fs_v = NULL, *link_v = NULL;
		if (g_az_st_gfx_hook(pso, &vs_v, &fs_v, &link_v, out_desc)) {
			if (out_vs != NULL) *out_vs = (const az_compiled_shader_t *)vs_v;
			if (out_fs != NULL) *out_fs = (const az_compiled_shader_t *)fs_v;
			if (out_link != NULL) *out_link = (const az_stage_linkage_t *)link_v;
			return;
		}
	}
	uint32_t spec_slot = 0u, spec_bytes = 0u;
	if (pso != NULL && fs_bind != NULL &&
	    az_render_pso_spec_binding(pso, &spec_slot, &spec_bytes) &&
	    spec_slot < AZ_MAX_BUFFER_SLOTS && spec_bytes > 0u) {
		const az_slot_buf_t *sb = &fs_bind->bufs[spec_slot];
		const void *buf_bytes = NULL;
		if (sb->kind == AZ_BIND_INLINE_BYTES && sb->ptr != NULL && sb->length >= spec_bytes) {
			buf_bytes = sb->ptr;
		} else if (sb->kind == AZ_BIND_BUFFER && sb->ptr != NULL) {
			const az_buf_t *b = (const az_buf_t *)sb->ptr;
			if (b->bo.cpu_ptr != NULL && b->length >= sb->offset &&
			    (b->length - sb->offset) >= (uint64_t)spec_bytes) {
				buf_bytes = (const uint8_t *)b->bo.cpu_ptr + sb->offset;
			}
		}
		if (buf_bytes != NULL) {
			(void)az_render_pso_get_ir3_specialized((az_render_pso_t *)(uintptr_t)pso,
			    buf_bytes, spec_bytes, out_vs, out_fs, out_link, out_desc);
			return;
		}
	}
	(void)az_render_pso_get_ir3(pso, out_vs, out_fs, out_link, out_desc);
}

static inline void
az_query_render_pso(const az_render_pso_t *pso,
    const az_compiled_shader_t **out_vs, const az_compiled_shader_t **out_fs,
    const az_stage_linkage_t **out_link, const az_render_pso_desc_t **out_desc)
{
	az_query_render_pso_spec(pso, NULL, out_vs, out_fs, out_link, out_desc);
}

/* Specialization eligibility is fixed when the PSO is created. Tests can
 * install a hook over opaque PSOs, so always resolve those at the draw. */
static inline bool
az_render_pso_varies_by_draw(const az_render_pso_t *pso)
{
	return __builtin_expect(g_az_st_gfx_hook != NULL, 0) ||
	    (pso != NULL && az_render_pso_spec_binding(pso, NULL, NULL));
}

static inline void
az_emit32(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(reg, 1u));
	az_cmd_emit_dw(gpu, val);
}

static inline uint32_t
az_f2u(float f)
{
	uint32_t u = 0u;
	memcpy(&u, &f, 4);
	return u;
}

static uint32_t
az_map_blend_factor(uint32_t mtl_f)
{
	switch (mtl_f) {
	case 0u:  return 0u;  /* Zero */
	case 1u:  return 1u;  /* One */
	case 2u:  return 4u;  /* SourceColor */
	case 3u:  return 5u;  /* OneMinusSourceColor */
	case 4u:  return 6u;  /* SourceAlpha */
	case 5u:  return 7u;  /* OneMinusSourceAlpha */
	case 6u:  return 8u;  /* DestinationColor */
	case 7u:  return 9u;  /* OneMinusDestinationColor */
	case 8u:  return 10u; /* DestinationAlpha */
	case 9u:  return 11u; /* OneMinusDestinationAlpha */
	case 10u: return 16u; /* SourceAlphaSaturated */
	case 11u: return 12u; /* BlendColor */
	case 12u: return 13u; /* OneMinusBlendColor */
	case 13u: return 14u; /* BlendAlpha */
	case 14u: return 15u; /* OneMinusBlendAlpha */
	case 15u: return 20u; /* Source1Color */
	case 16u: return 21u; /* OneMinusSource1Color */
	case 17u: return 22u; /* Source1Alpha */
	case 18u: return 23u; /* OneMinusSource1Alpha */
	default:  return 1u;
	}
}

static uint32_t
az_map_blend_op(uint32_t mtl_op)
{
	return (mtl_op <= 4u) ? mtl_op : 0u;
}

static uint32_t
az_map_color_write_mask(uint32_t mtl_mask)
{
	/* Metal: R=8,G=4,B=2,A=1 -> Adreno: R=1,G=2,B=4,A=8 */
	return ((mtl_mask & 8u) >> 3) |
	       ((mtl_mask & 4u) >> 1) |
	       ((mtl_mask & 2u) << 1) |
	       ((mtl_mask & 1u) << 3);
}

static void
az_map_vertex_format(uint32_t mtl_vfmt, uint32_t *out_hw_fmt, uint32_t *out_swap, bool *out_float)
{
	*out_swap = AZ_SWAP_WZYX;
	*out_float = true;
	switch (mtl_vfmt) {
	case 1u:  *out_hw_fmt = AZ_FMT6_8_8_UINT; *out_float = false; break;
	case 2u:  *out_hw_fmt = AZ_FMT6_8_8_8_UINT; *out_float = false; break;
	case 3u:  *out_hw_fmt = AZ_FMT6_8_8_8_8_UINT; *out_float = false; break;
	case 4u:  *out_hw_fmt = AZ_FMT6_8_8_SINT; *out_float = false; break;
	case 5u:  *out_hw_fmt = AZ_FMT6_8_8_8_SINT; *out_float = false; break;
	case 6u:  *out_hw_fmt = AZ_FMT6_8_8_8_8_SINT; *out_float = false; break;
	case 7u:  *out_hw_fmt = AZ_FMT6_8_8_UNORM; break;
	case 8u:  *out_hw_fmt = AZ_FMT6_8_8_8_UNORM; break;
	case 9u:  *out_hw_fmt = AZ_FMT6_8_8_8_8_UNORM; break;
	case 10u: *out_hw_fmt = AZ_FMT6_8_8_SNORM; break;
	case 11u: *out_hw_fmt = AZ_FMT6_8_8_8_SNORM; break;
	case 12u: *out_hw_fmt = AZ_FMT6_8_8_8_8_SNORM; break;
	case 13u: *out_hw_fmt = AZ_FMT6_16_16_UINT; *out_float = false; break;
	case 14u: *out_hw_fmt = AZ_FMT6_16_16_16_UINT; *out_float = false; break;
	case 15u: *out_hw_fmt = AZ_FMT6_16_16_16_16_UINT; *out_float = false; break;
	case 16u: *out_hw_fmt = AZ_FMT6_16_16_SINT; *out_float = false; break;
	case 17u: *out_hw_fmt = AZ_FMT6_16_16_16_SINT; *out_float = false; break;
	case 18u: *out_hw_fmt = AZ_FMT6_16_16_16_16_SINT; *out_float = false; break;
	case 19u: *out_hw_fmt = AZ_FMT6_16_16_UNORM; break;
	case 20u: *out_hw_fmt = AZ_FMT6_16_16_16_UNORM; break;
	case 21u: *out_hw_fmt = AZ_FMT6_16_16_16_16_UNORM; break;
	case 22u: *out_hw_fmt = AZ_FMT6_16_16_SNORM; break;
	case 23u: *out_hw_fmt = AZ_FMT6_16_16_16_SNORM; break;
	case 24u: *out_hw_fmt = AZ_FMT6_16_16_16_16_SNORM; break;
	case 25u: *out_hw_fmt = AZ_FMT6_16_16_FLOAT; break;
	case 26u: *out_hw_fmt = AZ_FMT6_16_16_16_FLOAT; break;
	case 27u: *out_hw_fmt = AZ_FMT6_16_16_16_16_FLOAT; break;
	case 28u: *out_hw_fmt = AZ_FMT6_32_FLOAT; break;
	case 29u: *out_hw_fmt = AZ_FMT6_32_32_FLOAT; break;
	case 30u: *out_hw_fmt = AZ_FMT6_32_32_32_FLOAT; break;
	case 31u: *out_hw_fmt = AZ_FMT6_32_32_32_32_FLOAT; break;
	case 32u: *out_hw_fmt = AZ_FMT6_32_SINT; *out_float = false; break;
	case 33u: *out_hw_fmt = AZ_FMT6_32_32_SINT; *out_float = false; break;
	case 34u: *out_hw_fmt = AZ_FMT6_32_32_32_SINT; *out_float = false; break;
	case 35u: *out_hw_fmt = AZ_FMT6_32_32_32_32_SINT; *out_float = false; break;
	case 36u: *out_hw_fmt = AZ_FMT6_32_UINT; *out_float = false; break;
	case 37u: *out_hw_fmt = AZ_FMT6_32_32_UINT; *out_float = false; break;
	case 38u: *out_hw_fmt = AZ_FMT6_32_32_32_UINT; *out_float = false; break;
	case 39u: *out_hw_fmt = AZ_FMT6_32_32_32_32_UINT; *out_float = false; break;
	case 40u: *out_hw_fmt = 0x39u; break; /* 10_10_10_2_SNORM */
	case 41u: *out_hw_fmt = AZ_FMT6_10_10_10_2_UNORM; break;
	case 42u: *out_hw_fmt = AZ_FMT6_8_8_8_8_UNORM; *out_swap = AZ_SWAP_WXYZ; break; /* UChar4Normalized_BGRA */
	case 45u: *out_hw_fmt = AZ_FMT6_8_UINT; *out_float = false; break;
	case 46u: *out_hw_fmt = AZ_FMT6_8_SINT; *out_float = false; break;
	case 47u: *out_hw_fmt = AZ_FMT6_8_UNORM; break;
	case 48u: *out_hw_fmt = AZ_FMT6_8_SNORM; break;
	case 49u: *out_hw_fmt = AZ_FMT6_16_UINT; *out_float = false; break;
	case 50u: *out_hw_fmt = AZ_FMT6_16_SINT; *out_float = false; break;
	case 51u: *out_hw_fmt = AZ_FMT6_16_UNORM; break;
	case 52u: *out_hw_fmt = AZ_FMT6_16_SNORM; break;
	case 53u: *out_hw_fmt = AZ_FMT6_16_FLOAT; break;
	default:  *out_hw_fmt = AZ_FMT6_32_32_32_32_FLOAT; break;
	}
}

static uint32_t
az_map_primtype(uint32_t mtl_prim)
{
	switch (mtl_prim) {
	case 0u: return 9u; /* Point -> DI_PT_POINTLIST */
	case 1u: return 2u; /* Line -> DI_PT_LINELIST */
	case 2u: return 3u; /* LineStrip -> DI_PT_LINESTRIP */
	case 3u: return 4u; /* Triangle -> DI_PT_TRILIST */
	case 4u: return 6u; /* TriangleStrip -> DI_PT_TRISTRIP */
	default: return 4u;
	}
}

/* ---- Sysmem RenderPass 前置清屏与开始/MRT/Depth 设置 ---- */

static int
az_r2d_clear_att_raw(az_batch_ctx_t *ctx, az_tex_t *t, uint64_t dst_iova, uint32_t row_bytes,
    uint32_t w, uint32_t h, uint32_t samp, const uint32_t raw_dw[4], uint32_t bpp, uint32_t write_mask)
{
	const uint32_t w_eff = w * ((samp > 1u) ? samp : 1u);
	if (t == NULL || w_eff == 0u || w_eff > 16384u || h == 0u || h > 16384u ||
	    (row_bytes & 63u) != 0u || (dst_iova & 63ULL) != 0ULL) {
		return 0;
	}
	int rc = az_batch_reserve_dw(ctx, 72u + 36u);
	if (rc != 0) return rc;
	if ((rc = az_batch_add_bo(ctx, t->bo_handle)) != 0) return rc;
	az_batch_touch_tex(ctx, t);
	az_batch_ensure_r2d_preamble(ctx);
	if (bpp == 4u && (write_mask & 0xfu) == 0xfu) {
		az_r2d_record_fill_rect32(az_batch_gpu(ctx), dst_iova, row_bytes,
		    0u, 0u, w_eff, h, raw_dw[0], 0x4bu, 0u, false);
	} else if (bpp == 1u && (w_eff & 3u) == 0u) {
		const uint32_t b = raw_dw[0] & 0xffu;
		const uint32_t pat32 = b | (b << 8) | (b << 16) | (b << 24);
		az_r2d_record_fill_rect32(az_batch_gpu(ctx), dst_iova, row_bytes,
		    0u, 0u, w_eff >> 2, h, pat32, 0x4bu, 0u, false);
	} else if (bpp == 2u && (w_eff & 1u) == 0u) {
		const uint32_t u16 = raw_dw[0] & 0xffffu;
		const uint32_t pat32 = u16 | (u16 << 16);
		az_r2d_record_fill_rect32(az_batch_gpu(ctx), dst_iova, row_bytes,
		    0u, 0u, w_eff >> 1, h, pat32, 0x4bu, 0u, false);
	} else {
		az_r2d_record_fill_raw_bpp(az_batch_gpu(ctx), dst_iova, row_bytes,
		    0u, 0u, w_eff, h, raw_dw, bpp, write_mask);
	}
	return 0;
}

static int
az_r2d_clear_att_mip(az_batch_ctx_t *ctx, az_tex_t *t, uint32_t lvl, uint32_t slice,
    uint32_t depth_plane, uint32_t fb_w, uint32_t fb_h,
    const uint32_t raw_dw[4], uint32_t bpp, uint32_t write_mask)
{
	if (t == NULL || lvl >= t->layout.mip_count) {
		return 0;
	}
	const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
	const uint32_t samp = (t->desc.sample_count > 1u) ? t->desc.sample_count : 1u;
	const uint32_t w = (fb_w > 0u && fb_w <= mip->width) ? fb_w : mip->width;
	const uint32_t h = (fb_h > 0u && fb_h <= mip->height) ? fb_h : mip->height;
	const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
	    t->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t dst_iova = t->iova + mip->offset +
	    (uint64_t)(slice + depth_plane) * slice_stride;
	return az_r2d_clear_att_raw(ctx, t, dst_iova, mip->row_bytes, w, h, samp, raw_dw, bpp, write_mask);
}

static int
az_r2d_clear_attachments(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp)
{
	if (ctx != NULL) {
		int brc = az_batch_reserve_dw(ctx, 16u);
		if (brc != 0) return brc;
		az_batch_r2d_barrier(ctx);
	}
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		az_tex_t *t = att->tex;
		if (t == NULL || att->load_action != AZ_MTL_LOAD_CLEAR || att->level >= t->layout.mip_count) {
			continue;
		}
		uint32_t raw_dw[4] = { 0u, 0u, 0u, 0u };
		uint32_t bpp = 0u;
		if (az_a740_pack_clear_raw_bytes(&t->layout.fmt, att->clear_val, raw_dw, &bpp)) {
			int rc = az_r2d_clear_att_mip(ctx, t, att->level, att->slice,
			    att->depth_plane, rp->width, rp->height, raw_dw, bpp, 0xfu);
			if (rc != 0) return rc;
		}
	}

	const bool has_d = (rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.level < rp->depth.tex->layout.mip_count;
	const bool has_s = (rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL;

	/* Packed Depth24_Stencil8：支持全清(0xf)、仅清 Z24(0x7) 或仅清 S8(0x8)，严禁覆写未请求清除平面 */
	az_tex_t *d24s8_tex = NULL;
	if (has_d && rp->depth.tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
		d24s8_tex = rp->depth.tex;
	} else if (has_s && rp->stencil.tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) {
		d24s8_tex = rp->stencil.tex;
	}
	if (d24s8_tex != NULL) {
		const bool clear_d = has_d && (rp->depth.tex == d24s8_tex) &&
		    (rp->depth.load_action == AZ_MTL_LOAD_CLEAR);
		const bool clear_s = has_s && (rp->stencil.tex == d24s8_tex) &&
		    (rp->stencil.load_action == AZ_MTL_LOAD_CLEAR);
		if (clear_d || clear_s) {
			const uint32_t lvl = clear_d ? rp->depth.level : rp->stencil.level;
			const uint32_t slice = clear_d ? rp->depth.slice : rp->stencil.slice;
			const uint32_t dp = clear_d ? rp->depth.depth_plane : rp->stencil.depth_plane;
			const double ds_val[4] = {
				clear_d ? rp->depth.clear_val[0] : 1.0,
				clear_s ? rp->stencil.clear_val[0] : 0.0,
				0.0, 0.0
			};
			uint32_t raw_dw[4] = { 0u, 0u, 0u, 0u };
			uint32_t bpp = 0u;
			if (az_a740_pack_clear_raw_bytes(&d24s8_tex->layout.fmt, ds_val, raw_dw, &bpp)) {
				const uint32_t mask = (clear_d && clear_s) ? 0xfu : (clear_d ? 0x7u : 0x8u);
				int rc = az_r2d_clear_att_mip(ctx, d24s8_tex, lvl, slice, dp,
				    rp->width, rp->height, raw_dw, bpp, mask);
				if (rc != 0) return rc;
			}
		}
	}

	/* 非 D24S8 深度主面（D16 / D32F / D32F_S8 的深度面） */
	if (has_d && rp->depth.tex != d24s8_tex &&
	    rp->depth.tex->layout.fmt.mtl_fmt != AZ_MTL_FMT_STENCIL8 &&
	    rp->depth.load_action == AZ_MTL_LOAD_CLEAR) {
		az_tex_t *dt = rp->depth.tex;
		uint32_t raw_dw[4] = { 0u, 0u, 0u, 0u };
		uint32_t bpp = 0u;
		if (az_a740_pack_clear_raw_bytes(&dt->layout.fmt, rp->depth.clear_val, raw_dw, &bpp)) {
			int rc = az_r2d_clear_att_mip(ctx, dt, rp->depth.level, rp->depth.slice,
			    rp->depth.depth_plane, rp->width, rp->height, raw_dw, bpp, 0xfu);
			if (rc != 0) return rc;
		}
	}

	/* 独立模板平面（D32F_S8 的 stencil_offset 独立 S8 平面，或独立 Stencil8 纹理） */
	if (has_s && rp->stencil.tex != d24s8_tex && rp->stencil.load_action == AZ_MTL_LOAD_CLEAR) {
		az_tex_t *st = rp->stencil.tex;
		const uint32_t s8 = (uint32_t)llround(rp->stencil.clear_val[0]) & 0xffu;
		const uint32_t raw_dw[4] = { s8, 0u, 0u, 0u };
		const uint32_t samp = (st->desc.sample_count > 1u) ? st->desc.sample_count : 1u;
		if (st->layout.has_separate_stencil) {
			const uint32_t mw = st->layout.mips[0].width;
			const uint32_t mh = st->layout.mips[0].height;
			const uint32_t w = (rp->width > 0u && rp->width <= mw) ? rp->width : mw;
			const uint32_t h = (rp->height > 0u && rp->height <= mh) ? rp->height : mh;
			const uint64_t saddr = st->iova + st->layout.stencil_offset +
			    (uint64_t)rp->stencil.slice * st->layout.stencil_slice_bytes;
			int rc = az_r2d_clear_att_raw(ctx, st, saddr, st->layout.stencil_row_bytes,
			    w, h, samp, raw_dw, 1u, 0xfu);
			if (rc != 0) return rc;
		} else if (rp->stencil.level < st->layout.mip_count && st->layout.fmt.block_bytes == 1u) {
			int rc = az_r2d_clear_att_mip(ctx, st, rp->stencil.level, rp->stencil.slice,
			    rp->stencil.depth_plane, rp->width, rp->height, raw_dw, 1u, 0xfu);
			if (rc != 0) return rc;
		}
	}
	return 0;
}

int
az_pm4_3d_emit_attachments(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const uint32_t *gmem_color_offs, uint32_t gmem_depth_off, uint32_t gmem_stencil_off,
    bool is_gmem)
{
	az_gpu_t *gpu = az_batch_gpu(ctx);
	int rc = az_batch_reserve_dw(ctx, 144u);
	if (rc != 0) return rc;

	/* 对齐 tu6_emit_msaa：取 rp->sample_count 与全部附件最大 sample_count 再编程 6 件套 */
	uint32_t eff_samples = rp->sample_count > 1u ? rp->sample_count : 1u;
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) != 0u && rp->colors[i].tex != NULL &&
		    rp->colors[i].tex->desc.sample_count > eff_samples) {
			eff_samples = rp->colors[i].tex->desc.sample_count;
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.tex->desc.sample_count > eff_samples) {
		eff_samples = rp->depth.tex->desc.sample_count;
	}
	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL &&
	    rp->stencil.tex->desc.sample_count > eff_samples) {
		eff_samples = rp->stencil.tex->desc.sample_count;
	}
	uint32_t msaa_code = 0u;
	if (eff_samples >= 8u) msaa_code = 3u;
	else if (eff_samples >= 4u) msaa_code = 2u;
	else if (eff_samples >= 2u) msaa_code = 1u;
	const uint32_t dest_msaa = msaa_code | ((msaa_code == 0u) ? (1u << 2) : 0u);
	az_emit32(gpu, AZ_REG_TPL1_RAS_MSAA_CNTL, msaa_code);
	az_emit32(gpu, AZ_REG_TPL1_DEST_MSAA_CNTL, dest_msaa);
	az_emit32(gpu, AZ_REG_GRAS_SC_RAS_MSAA_CNTL, msaa_code);
	az_emit32(gpu, AZ_REG_GRAS_SC_DEST_MSAA_CNTL, dest_msaa);
	az_emit32(gpu, AZ_REG_RB_RAS_MSAA_CNTL, msaa_code);
	az_emit32(gpu, AZ_REG_RB_DEST_MSAA_CNTL, dest_msaa);

	/* MRT 0..7 写入目标内存布局与 GMEM 偏移 */
	uint32_t srgb_mask = 0u;
	uint32_t mrt0_fmt = AZ_FMT6_NONE;
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) != 0u && rp->colors[i].tex != NULL) {
			az_tex_t *t = rp->colors[i].tex;
			const az_fmt_info_t *f = &t->layout.fmt;
			const uint32_t lvl = (rp->colors[i].level < t->layout.mip_count) ? rp->colors[i].level : 0u;
			const az_tex_mip_layout_t *mip = &t->layout.mips[lvl];
			const uint64_t slice_stride = az_a740_tex_slice_stride(&t->layout, lvl,
			    t->desc.texture_type == AZ_MTL_TEX_3D);
			uint64_t addr = 0ULL;
			if (!is_gmem && t->is_memoryless) {
				if ((rc = az_tex_ensure_backing_bo(t)) != 0) return rc;
			}
			if (!(is_gmem && t->is_memoryless)) {
				addr = t->iova + mip->offset +
				    (uint64_t)(rp->colors[i].slice + rp->colors[i].depth_plane) * slice_stride;
				if ((rc = az_batch_add_bo(ctx, t->bo_handle)) != 0) return rc;
				az_batch_touch_tex(ctx, t);
			}

			const uint32_t dst_fmt = az_a740_mrt_hw_fmt(f);
			const uint32_t mrt_buf_info =
			    (dst_fmt & 0xffu) |
			    (((uint32_t)f->hw_swap & 0x3u) << 13);
			const uint32_t sp_mrt =
			    (dst_fmt & 0xffu) |
			    (f->is_sint ? (1u << 8) : 0u) |
			    (f->is_uint ? (1u << 9) : 0u);
			const uint32_t goff = (is_gmem && gmem_color_offs != NULL) ? gmem_color_offs[i] : 0u;

			az_emit32(gpu, AZ_REG_RB_MRT_BUF_INFO(i), mrt_buf_info);
			az_emit32(gpu, AZ_REG_RB_MRT_PITCH(i), mip->row_bytes >> 6);
			az_emit32(gpu, AZ_REG_RB_MRT_ARRAY_PITCH(i), (uint32_t)(slice_stride >> 6));
			az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_MRT_BASE(i), 2u));
			az_cmd_emit_qw(gpu, addr);
			az_emit32(gpu, AZ_REG_RB_MRT_BASE_GMEM(i), goff);
			az_emit32(gpu, AZ_REG_SP_FS_MRT_REG_0 + i, sp_mrt);

			if (f->is_srgb) srgb_mask |= (1u << i);
			if (i == 0u) mrt0_fmt = dst_fmt;
		} else {
			az_emit32(gpu, AZ_REG_RB_MRT_BUF_INFO(i), 0u);
			az_emit32(gpu, AZ_REG_RB_MRT_PITCH(i), 0u);
			az_emit32(gpu, AZ_REG_RB_MRT_ARRAY_PITCH(i), 0u);
			az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_MRT_BASE(i), 2u));
			az_cmd_emit_qw(gpu, 0ULL);
			az_emit32(gpu, AZ_REG_RB_MRT_BASE_GMEM(i), 0u);
			az_emit32(gpu, AZ_REG_SP_FS_MRT_REG_0 + i, 0u);
		}
	}
	az_emit32(gpu, AZ_REG_GRAS_LRZ_MRT_BUF_INFO_0, mrt0_fmt & 0xffu);
	az_emit32(gpu, AZ_REG_RB_DITHER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_SP_DITHER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_RB_SRGB_CNTL, srgb_mask);
	az_emit32(gpu, AZ_REG_SP_SRGB_CNTL, srgb_mask);
	az_emit32(gpu, AZ_REG_GRAS_MAX_LAYER_INDEX, 0u);
	az_emit32(gpu, AZ_REG_GRAS_LRZ_CNTL, 0u);
	az_emit32(gpu, AZ_REG_RB_LRZ_CNTL, 0u);

	/* 深度缓冲配置（支持 D16 / D24S8 / D32F / D32F_S8 深度部分） */
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.tex->layout.fmt.mtl_fmt != AZ_MTL_FMT_STENCIL8) {
		az_tex_t *dt = rp->depth.tex;
		const az_tex_mip_layout_t *dm = &dt->layout.mips[(rp->depth.level < dt->layout.mip_count) ? rp->depth.level : 0u];
		uint64_t daddr = 0ULL;
		if (!is_gmem && dt->is_memoryless) {
			if ((rc = az_tex_ensure_backing_bo(dt)) != 0) return rc;
		}
		if (!(is_gmem && dt->is_memoryless)) {
			daddr = dt->iova + dm->offset + (uint64_t)rp->depth.slice * dm->slice_bytes;
			if ((rc = az_batch_add_bo(ctx, dt->bo_handle)) != 0) return rc;
			az_batch_touch_tex(ctx, dt);
		}
		uint32_t dfmt = 4u; /* DEPTH6_32 */
		if (dt->layout.fmt.mtl_fmt == AZ_MTL_FMT_DEPTH16_UNORM) dfmt = 1u;
		else if (dt->layout.fmt.mtl_fmt == AZ_MTL_FMT_DEPTH24_STENCIL8) dfmt = 2u;
		const uint32_t depth_info = is_gmem ? (dfmt | (3u << 5)) : dfmt; /* GMEM 强制 TILE6_3 */
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_INFO, depth_info);
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_BUFFER_INFO, dfmt);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_PITCH, dm->row_bytes >> 6);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_ARRAY_PITCH, (uint32_t)(dm->slice_bytes >> 6));
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_DEPTH_BUFFER_BASE, 2u));
		az_cmd_emit_qw(gpu, daddr);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_BASE_GMEM, is_gmem ? gmem_depth_off : 0u);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_DEPTH_FLAG_BUFFER_BASE, 3u));
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, 0u);
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_PLANE_CNTL, 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_PLANE_CNTL, 0u);
	} else {
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_INFO, 0u);
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_BUFFER_INFO, 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_PITCH, 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_ARRAY_PITCH, 0u);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_DEPTH_BUFFER_BASE, 2u));
		az_cmd_emit_qw(gpu, 0ULL);
		az_emit32(gpu, AZ_REG_RB_DEPTH_BUFFER_BASE_GMEM, 0u);
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_PLANE_CNTL, 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_PLANE_CNTL, 0u);
	}

	/* 独立 Stencil 平面配置（Depth32Float_Stencil8 或独立 Stencil8 附件） */
	az_tex_t *stex = NULL;
	uint32_t sslice = 0u;
	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL &&
	    (rp->stencil.tex->layout.has_separate_stencil ||
	     rp->stencil.tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_STENCIL8)) {
		stex = rp->stencil.tex;
		sslice = rp->stencil.slice;
	} else if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	           rp->depth.tex->layout.has_separate_stencil) {
		stex = rp->depth.tex;
		sslice = rp->depth.slice;
	}
	if (stex != NULL) {
		if (!is_gmem && stex->is_memoryless) {
			if ((rc = az_tex_ensure_backing_bo(stex)) != 0) return rc;
		}
		uint64_t saddr = 0ULL;
		uint32_t s_row = 0u;
		uint64_t s_slice_sz = 0ULL;
		const bool stex_zero_bo = (is_gmem && stex->is_memoryless);
		if (!stex_zero_bo) {
			if ((rc = az_batch_add_bo(ctx, stex->bo_handle)) != 0) return rc;
			az_batch_touch_tex(ctx, stex);
		}
		if (stex->layout.has_separate_stencil) {
			if (!stex_zero_bo) {
				saddr = stex->iova + stex->layout.stencil_offset +
				    (uint64_t)sslice * stex->layout.stencil_slice_bytes;
			}
			s_row = stex->layout.stencil_row_bytes;
			s_slice_sz = stex->layout.stencil_slice_bytes;
		} else {
			const az_tex_mip_layout_t *sm = &stex->layout.mips[(rp->stencil.level < stex->layout.mip_count) ? rp->stencil.level : 0u];
			if (!stex_zero_bo) {
				saddr = stex->iova + sm->offset + (uint64_t)sslice * sm->slice_bytes;
			}
			s_row = sm->row_bytes;
			s_slice_sz = sm->slice_bytes;
		}
		az_emit32(gpu, AZ_REG_RB_STENCIL_INFO, is_gmem ? (1u | (3u << 2)) : 1u); /* SEPARATE_STENCIL (+TILE6_3 in GMEM) */
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_PITCH, s_row >> 6);
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_ARRAY_PITCH, (uint32_t)(s_slice_sz >> 6));
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_STENCIL_BUFFER_BASE, 2u));
		az_cmd_emit_qw(gpu, saddr);
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_BASE_GMEM, is_gmem ? gmem_stencil_off : 0u);
	} else {
		az_emit32(gpu, AZ_REG_RB_STENCIL_INFO, 0u);
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_PITCH, 0u);
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_ARRAY_PITCH, 0u);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_STENCIL_BUFFER_BASE, 2u));
		az_cmd_emit_qw(gpu, 0ULL);
		az_emit32(gpu, AZ_REG_RB_STENCIL_BUFFER_BASE_GMEM, 0u);
	}
	return 0;
}

void
az_pm4_emit_shared_3d_baseline(az_gpu_t *gpu)
{
	/* 跨进程共享物理 GPU 时重刷核心基线寄存器，杜绝同卡 Mesa Freedreno 动态状态跨进程残留污染 */
	az_emit32(gpu, AZ_REG_RB_CCU_CNTL, 0x00000068u);
	az_emit32(gpu, AZ_REG_SP_MODE_CONTROL, 0x00000005u);
	az_emit32(gpu, AZ_REG_TPL1_MODE_CNTL, 0x000000a2u);
	az_emit32(gpu, AZ_REG_VFD_ADD_OFFSET, 0x00000003u);
	az_emit32(gpu, AZ_REG_VPC_SO_DISABLE, 0x00000001u);
	az_emit32(gpu, AZ_REG_RB_ALPHA_CONTROL, 0x00000000u);
	az_emit32(gpu, AZ_REG_GRAS_SC_SCREEN_SCISSOR_CNTL, 0x00000000u);
	az_emit32(gpu, AZ_REG_PC_TESS_CNTL, 0x00000000u);
	az_emit32(gpu, AZ_REG_PC_PS_CNTL, 0x00000000u);
	az_emit32(gpu, AZ_REG_SP_RENDER_CNTL, 0x00000000u);
	az_emit32(gpu, AZ_REG_GRAS_SU_POINT_MINMAX, 0xffc00001u); /* min=1/16, max=4092.0 */
	az_emit32(gpu, AZ_REG_GRAS_SU_POINT_SIZE, 0x00000010u);   /* 1.0 (fixed4) */
}

static int
az_begin_sysmem_3d(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp)
{
	int rc = az_pm4_ensure_gfx_static_init(ctx);
	if (rc != 0) return rc;

	az_gpu_t *gpu = az_batch_gpu(ctx);
	const uint32_t w = rp->width > 0u ? rp->width : 1u;
	const uint32_t h = rp->height > 0u ? rp->height : 1u;

	rc = az_batch_reserve_dw(ctx, 152u);
	if (rc != 0) return rc;
	az_batch_end_r2d_if_active(ctx);

	uint32_t restore_dw = 0u;
	bool clean_sysmem = false;
	if (az_batch_take_gmem_exit(ctx, &restore_dw)) {
		const uint32_t *ib = gpu->cmd_bo.cpu_ptr;
		clean_sysmem = ib[restore_dw-1u] == az_hw_pm4_type4(AZ_REG_RB_CCU_CNTL2, 1u) &&
		    ib[restore_dw] == 0xc0000000u;
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
	az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);
	for (uint32_t atype = 0u; atype < 3u; atype++) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_AMBLE, 3u);
		az_cmd_emit_qw(gpu, 0ULL);
		az_cmd_emit_dw(gpu, (atype & 0x3u) << 20);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_DRAW_STATE, 3u);
	az_cmd_emit_dw(gpu, AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS);
	az_cmd_emit_qw(gpu, 0ULL);

	/* The immediately preceding GMEM epilogue drained color/depth, restored
	 * sysmem CCU and waited for writes. Any intervening packet or submission
	 * invalidates the marker and requires the ordinary transition. */
	if (clean_sysmem) {
		atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_to_sysmem_joins, 1ULL, memory_order_relaxed);
	} else {
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
		az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_COLOR);
		az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_DEPTH);
		az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	}

	az_pm4_emit_shared_3d_baseline(gpu);

	/* 窗口裁剪与偏移 */
	az_emit32(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL, 0u);
	az_emit32(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR, ((w - 1u) & 0x3fffu) | (((h - 1u) & 0x3fffu) << 16));
	az_emit32(gpu, AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0), 0u);
	az_emit32(gpu, AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0) + 1u, ((w - 1u) & 0x3fffu) | (((h - 1u) & 0x3fffu) << 16));
	az_emit32(gpu, AZ_REG_SP_WINDOW_OFFSET, 0u);
	az_emit32(gpu, AZ_REG_RB_WINDOW_OFFSET, 0u);
	az_emit32(gpu, AZ_REG_RB_RESOLVE_WINDOW_OFFSET, 0u);
	az_emit32(gpu, AZ_REG_TPL1_WINDOW_OFFSET, 0u);
	az_emit32(gpu, AZ_REG_TPL1_A2D_WINDOW_OFFSET, 0u);
	az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_1, 0u);
	az_emit32(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_2, ((w - 1u) & 0x3fffu) | (((h - 1u) & 0x3fffu) << 16));

	/* Sysmem 模式配置 (RM6_DIRECT_RENDER) + Full CCU 1.5MiB 偏移 */
	az_emit32(gpu, AZ_REG_RB_CCU_CNTL2, 0xc0000000u);
	az_emit32(gpu, AZ_REG_RB_RENDER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_GRAS_SU_RENDER_CNTL, 0u);
	az_emit32(gpu, AZ_REG_GRAS_SC_CNTL, 2u); /* CCUSINGLECACHELINESIZE = 2 */
	az_emit32(gpu, AZ_REG_VPC_UNKNOWN_CNTL, 0u);
	az_emit32(gpu, AZ_REG_RB_BIN_CONTROL, (1u << 21)); /* RENDERING_PASS(0) | FORCE_LRZ_WRITE_DIS */
	az_emit32(gpu, AZ_REG_GRAS_BIN_CONTROL, (1u << 21));
	az_emit32(gpu, AZ_REG_VFD_MODE_CNTL, 0u);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8812, 0x000003ffu);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8E06, 0x02080000u);
	az_emit32(gpu, AZ_REG_GRAS_UNKNOWN_8007, 0u);
	az_emit32(gpu, AZ_REG_GRAS_UNKNOWN_8110, 2u);
	az_emit32(gpu, AZ_REG_RB_UNKNOWN_8E09, 7u);
	az_emit32(gpu, AZ_REG_GRAS_BIN_FOVEAT, 0u);
	az_emit32(gpu, AZ_REG_RB_BIN_FOVEAT, 0u);
	az_emit32(gpu, AZ_REG_RB_BLIT_CLEAR_MODE, 0u); /* CLEAR_MODE_SYSMEM = 0 */

	az_cmd_emit_pkt7(gpu, AZ_PM4_SET_MARKER, 1u);
	az_cmd_emit_dw(gpu, AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER);
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
	az_cmd_emit_dw(gpu, 0u);

	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 1u);
	az_cmd_emit_dw(gpu, 1u);
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_MODE, 1u);
	az_cmd_emit_dw(gpu, 0u);

	return az_pm4_3d_emit_attachments(ctx, rp, NULL, 0u, 0u, false);
}

static int
az_emit_3d_stage_shader(az_batch_ctx_t *ctx, az_bind_stage_t stage, const az_compiled_shader_t *sh)
{
	az_dev_t *dev = az_batch_dev(ctx);
	az_gpu_t *gpu = az_batch_gpu(ctx);
	const bool is_vs = (stage == AZ_BIND_STAGE_VERTEX);

	if (sh == NULL) {
		int rc = az_batch_reserve_dw(ctx, 16u);
		if (rc != 0) return rc;
		az_emit32(gpu, is_vs ? AZ_REG_SP_VS_CONFIG : AZ_REG_SP_FS_CONFIG, 0u);
		az_emit32(gpu, is_vs ? AZ_REG_HLSQ_VS_CNTL : AZ_REG_HLSQ_FS_CNTL, 0u);
		az_emit32(gpu, is_vs ? AZ_REG_SP_VS_TEX_COUNT : AZ_REG_SP_FS_TEX_COUNT, 0u);
		az_emit32(gpu, is_vs ? AZ_REG_SP_VS_CTRL_REG0 : AZ_REG_SP_FS_CTRL_REG0, 0u);
		az_emit32(gpu, is_vs ? AZ_REG_SP_VS_INSTRLEN : AZ_REG_SP_FS_INSTRLEN, 0u);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(is_vs ? AZ_REG_SP_VS_OBJ_START : AZ_REG_SP_FS_OBJ_START, 2u));
		az_cmd_emit_qw(gpu, 0ULL);
		return 0;
	}

	uint64_t bin_iova = 0ULL, pvt_iova = 0ULL;
	uint32_t bin_h = 0u, pvt_h = 0u, per_fiber = 0u, per_sp = 0u;
	int rc = az_dev_get_shader_bo(dev, sh, sh->bin, sh->bin_bytes,
	    sh->pvtmem_size, sh->pvtmem_per_wave,
	    &bin_iova, &bin_h, &pvt_iova, &pvt_h, &per_fiber, &per_sp);
	if (rc != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, bin_h, false)) != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, pvt_h, true)) != 0) return rc;

	const uint32_t imm_vec4 = (sh->num_immediates > 0u && sh->immediates != NULL) ?
	    ((sh->num_immediates + 3u) / 4u) : 0u;
	const uint32_t imm_dw = imm_vec4 * 4u;
	uint32_t const_ubo_ranges = 0u;
	if (sh->constant_data_ubo >= 0 && !sh->load_consts_via_preamble) {
		for (uint32_t r = 0u; r < sh->num_ubo_ranges; r++) {
			if (sh->ubo_ranges[r].block == (uint32_t)sh->constant_data_ubo &&
			    sh->ubo_ranges[r].size_dwords > 0u) {
				const_ubo_ranges++;
			}
		}
	}
	rc = az_batch_reserve_dw(ctx, 40u + (imm_dw > 0u ? (4u + imm_dw) : 0u) + const_ubo_ranges * 4u);
	if (rc != 0) return rc;

	const uint32_t sp_cfg = (1u << 8) |
	                        ((sh->num_tex_slots & 0xffu) << 9) |
	                        ((sh->num_samp & 0x1fu) << 17) |
	                        ((sh->num_uavs & 0x7fu) << 22);
	uint32_t constlen_v4 = (sh->constlen >> 2) & 0xffu;
	if (!is_vs && constlen_v4 == 0u) {
		/* A740 (a7xx_gen2) fs_must_have_non_zero_constlen_quirk 保底 >= 1 vec4 */
		constlen_v4 = 1u;
	}
	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_CONFIG : AZ_REG_SP_FS_CONFIG, sp_cfg);
	az_emit32(gpu, is_vs ? AZ_REG_HLSQ_VS_CNTL : AZ_REG_HLSQ_FS_CNTL, constlen_v4 | (1u << 8));
	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_TEX_COUNT : AZ_REG_SP_FS_TEX_COUNT, sh->num_tex_slots & 0xffu);

	const uint32_t half_fp = (uint32_t)(sh->max_half_reg + 1) & 0x3fu;
	const uint32_t full_fp = (uint32_t)(sh->max_reg + 1) & 0x3fu;
	uint32_t ctrl0 = (half_fp << 1) | (full_fp << 7) | ((sh->branchstack_hw & 0x7fu) << 13);
	if (is_vs) {
		ctrl0 |= (sh->mergedregs ? (1u << 20) : 0u) |
		         (sh->early_preamble ? (1u << 21) : 0u);
	} else {
		const uint32_t thrsz = sh->double_threadsize ? AZ_A7XX_THREAD128 : AZ_A7XX_THREAD64;
		ctrl0 |= (thrsz << 20) |
		         ((sh->total_in != 0u) ? (1u << 22) : 0u) |
		         (sh->need_full_quad ? (1u << 23) : 0u) |
		         (1u << 24) | /* UNK24 */
		         (sh->need_pixlod ? (1u << 26) : 0u) |
		         (sh->early_preamble ? (1u << 28) : 0u) |
		         (sh->mergedregs ? (1u << 31) : 0u);
	}
	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_CTRL_REG0 : AZ_REG_SP_FS_CTRL_REG0, ctrl0);
	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_INSTRLEN : AZ_REG_SP_FS_INSTRLEN, sh->instrlen & 0x0fffffffu);

	az_cmd_emit_dw(gpu, az_hw_pm4_type4(is_vs ? AZ_REG_SP_VS_OBJ_FIRST_EXEC_OFFSET : AZ_REG_SP_FS_OBJ_FIRST_EXEC_OFFSET, 7u));
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_qw(gpu, bin_iova);
	az_cmd_emit_dw(gpu, (per_fiber >> 9) & 0xffu);
	az_cmd_emit_qw(gpu, pvt_iova);
	az_cmd_emit_dw(gpu, ((per_sp >> 12) & 0x3ffffu) | (sh->pvtmem_per_wave ? (1u << 31) : 0u));

	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_PVT_MEM_HW_STACK_OFFSET : AZ_REG_SP_FS_PVT_MEM_HW_STACK_OFFSET, (per_sp >> 11) & 0x7ffffu);
	az_emit32(gpu, is_vs ? AZ_REG_SP_VS_VGPR_CONFIG : AZ_REG_SP_FS_VGPR_CONFIG, 0u);

	/* A740 Gen2 (load_consts_via_preamble=false) 需通过 CP_LOAD_STATE6 上传 shader immediates */
	if (imm_vec4 > 0u) {
		az_cmd_emit_pkt7(gpu, is_vs ? AZ_PM4_LOAD_STATE6_GEOM : AZ_PM4_LOAD_STATE6_FRAG, 3u + imm_dw);
		az_cmd_emit_dw(gpu, az_hw_load_state6_0(sh->immediates_offset_vec4, AZ_ST6_CONSTANTS, AZ_SS6_DIRECT,
		    is_vs ? AZ_SB6_VS_SHADER : AZ_SB6_FS_SHADER, imm_vec4));
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dwords(gpu, sh->immediates, sh->num_immediates);
		for (uint32_t pad = sh->num_immediates; pad < imm_dw; pad++) {
			az_cmd_emit_dw(gpu, 0u);
		}
	}

	if (sh->constant_data_ubo >= 0 && sh->constant_data_size > 0u) {
		const uint32_t pkt_op = is_vs ? AZ_PM4_LOAD_STATE6_GEOM : AZ_PM4_LOAD_STATE6_FRAG;
		const uint32_t sb_sh = is_vs ? AZ_SB6_VS_SHADER : AZ_SB6_FS_SHADER;
		uint32_t ubo_dw[2];
		az_a740_pack_ubo_desc(ubo_dw, bin_iova + sh->constant_data_offset, sh->constant_data_size);
		az_cmd_emit_pkt7(gpu, pkt_op, 5u);
		az_cmd_emit_dw(gpu, az_hw_load_state6_0((uint32_t)sh->constant_data_ubo, AZ_ST6_UBO, AZ_SS6_DIRECT, sb_sh, 1u));
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dwords(gpu, ubo_dw, 2u);
		if (!sh->load_consts_via_preamble) {
			for (uint32_t r = 0u; r < sh->num_ubo_ranges; r++) {
				const az_ubo_push_range_t *ur = &sh->ubo_ranges[r];
				if (ur->block == (uint32_t)sh->constant_data_ubo && ur->size_dwords > 0u) {
					uint32_t unit_v4 = (ur->size_dwords + 3u) >> 2;
					az_cmd_emit_pkt7(gpu, pkt_op, 3u);
					az_cmd_emit_dw(gpu, az_hw_load_state6_0(ur->dst_offset_vec4,
					    AZ_ST6_CONSTANTS, AZ_SS6_INDIRECT, sb_sh, unit_v4));
					az_cmd_emit_qw(gpu, bin_iova + sh->constant_data_offset +
					    (uint64_t)ur->src_offset_dwords * 4ULL);
				}
			}
		}
	}
	return 0;
}

static int
az_emit_3d_program_and_linkage(az_batch_ctx_t *ctx,
    const az_compiled_shader_t *vs, const az_compiled_shader_t *fs, const az_stage_linkage_t *link)
{
	int rc = az_batch_reserve_dw(ctx, 24u);
	if (rc != 0) return rc;
	az_gpu_t *gpu = az_batch_gpu(ctx);

	/* 失效 VS/HS/DS/GS/FS/GFX IBO 与 GFX_BINDLESS 状态，并关闭未用着色阶段 */
	az_emit32(gpu, AZ_REG_HLSQ_INVALIDATE_CMD,
	    (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 7) | (0xffu << 17));
	az_emit32(gpu, AZ_REG_SP_HS_CONFIG, 0u);
	az_emit32(gpu, AZ_REG_SP_HS_CONST_CONFIG, 0u);
	az_emit32(gpu, AZ_REG_SP_DS_CONFIG, 0u);
	az_emit32(gpu, AZ_REG_SP_DS_CONST_CONFIG, 0u);
	az_emit32(gpu, AZ_REG_SP_GS_CONFIG, 0u);
	az_emit32(gpu, AZ_REG_SP_GS_CONST_CONFIG, 0u);

	if ((rc = az_emit_3d_stage_shader(ctx, AZ_BIND_STAGE_VERTEX, vs)) != 0) return rc;
	if ((rc = az_emit_3d_stage_shader(ctx, AZ_BIND_STAGE_FRAGMENT, fs)) != 0) return rc;

	/* VFD_DEST_CNTL & VFD_CONTROL_1 (VERT_ATTRIB_GENERIC0 = 15, 对齐 Mesa shader_enums.h) */
	int32_t input_for_attr[AZ_IR3_MAX_VERTEX_ATTRIBS];
	for (uint32_t i = 0; i < AZ_IR3_MAX_VERTEX_ATTRIBS; i++) input_for_attr[i] = -1;
	uint32_t attr_cnt = 0u;
	for (uint32_t i = 0; i < vs->num_inputs; i++) {
		if (vs->inputs[i].sysval || vs->inputs[i].regid >= AZ_A7XX_REGID_NONE) continue;
		if (vs->inputs[i].slot >= 15u) {
			uint32_t loc = vs->inputs[i].slot - 15u; /* VERT_ATTRIB_GENERIC0 = 15 */
			if (loc < AZ_IR3_MAX_VERTEX_ATTRIBS) {
				input_for_attr[loc] = (int32_t)i;
				if (loc + 1u > attr_cnt) attr_cnt = loc + 1u;
			}
		}
	}

	rc = az_batch_reserve_dw(ctx, 224u);
	if (rc != 0) return rc;

	az_emit32(gpu, AZ_REG_PC_MULTIVIEW_CNTL, 0u);
	az_emit32(gpu, AZ_REG_VFD_MULTIVIEW_CNTL, 0u);
	az_emit32(gpu, AZ_REG_VPC_MULTIVIEW_CNTL, 0u);
	az_emit32(gpu, AZ_REG_VPC_MULTIVIEW_MASK, 0u);
	az_emit32(gpu, AZ_REG_VFD_CONTROL_0, (attr_cnt & 0x3fu) | ((attr_cnt & 0x3fu) << 8));
	if (attr_cnt > 0u) {
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VFD_DEST_CNTL_INSTR(0), attr_cnt));
		for (uint32_t i = 0; i < attr_cnt; i++) {
			if (input_for_attr[i] >= 0) {
				const az_stage_input_t *in = &vs->inputs[input_for_attr[i]];
				az_cmd_emit_dw(gpu, (in->compmask & 0xfu) | ((in->regid & 0xffu) << 4));
			} else {
				az_cmd_emit_dw(gpu, (AZ_A7XX_REGID_NONE << 4));
			}
		}
	}
	const uint32_t vtxid = vs->vertex_id_regid < 252u ? vs->vertex_id_regid : AZ_A7XX_REGID_NONE;
	const uint32_t instid = vs->instance_id_regid < 252u ? vs->instance_id_regid : AZ_A7XX_REGID_NONE;
	az_emit32(gpu, AZ_REG_VFD_CONTROL_1,
	    (vtxid & 0xffu) | ((instid & 0xffu) << 8) | (AZ_A7XX_REGID_NONE << 16) | (AZ_A7XX_REGID_NONE << 24));
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VFD_CONTROL_2, 5u));
	az_cmd_emit_dw(gpu, 0x0000fcfcu); /* VFD_CNTL_2: HSRELPATCHID/INVOCATIONID = INVALID_REG */
	az_cmd_emit_dw(gpu, 0xfcfcfcfcu); /* VFD_CNTL_3: DSPRIMID/DSRELPATCHID/TESSX/TESSY = INVALID_REG */
	az_cmd_emit_dw(gpu, 0x000000fcu); /* VFD_CNTL_4: DSVIEWID = INVALID_REG */
	az_cmd_emit_dw(gpu, 0x0000fcfcu); /* VFD_CNTL_5: GSHEADER/GSVIEWID = INVALID_REG */
	az_cmd_emit_dw(gpu, 0x00000000u); /* VFD_CNTL_6: PRIMID4PSEN = 0 */

	/* VPC 硬件链接表 */
	az_stage_linkage_t local_link;
	if (link != NULL) {
		local_link = *link;
	} else {
		memset(&local_link, 0, sizeof(local_link));
		local_link.position_loc = 0u;
		local_link.point_size_loc = 0xffu;
		local_link.primid_loc = 0xffu;
		local_link.viewid_loc = 0xffu;
		local_link.clip0_loc = 0xffu;
		local_link.clip1_loc = 0xffu;
		const uint32_t pos_reg = vs->position_regid < 252u ? vs->position_regid : 0u;
		local_link.cnt = 1u;
		local_link.max_loc = 4u;
		local_link.var[0].regid = (uint8_t)pos_reg;
		local_link.var[0].compmask = 0xfu;
		local_link.var[0].loc = 0u;
	}
	if (local_link.cnt == 0u) {
		local_link.cnt = 1u;
		local_link.max_loc = 1u;
		local_link.var[0].compmask = 1u;
	}

	uint32_t sp_out[16];
	uint32_t sp_vpc_dst[8];
	memset(sp_out, 0, sizeof(sp_out));
	memset(sp_vpc_dst, 0, sizeof(sp_vpc_dst));
	const uint32_t vcnt = local_link.cnt <= 32u ? local_link.cnt : 32u;
	for (uint32_t i = 0; i < vcnt; i++) {
		uint16_t entry = (uint16_t)((local_link.var[i].regid & 0xffu) | ((local_link.var[i].compmask & 0xfu) << 8));
		((uint16_t *)sp_out)[i] = entry;
		((uint8_t *)sp_vpc_dst)[i] = local_link.var[i].loc;
	}
	const uint32_t sp_out_n = (vcnt + 1u) / 2u;
	const uint32_t sp_dst_n = (vcnt + 3u) / 4u;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_VS_OUT_REG_0, sp_out_n));
	az_cmd_emit_dwords(gpu, sp_out, sp_out_n);
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_VS_VPC_DST_REG_0, sp_dst_n));
	az_cmd_emit_dwords(gpu, sp_vpc_dst, sp_dst_n);

	const uint32_t pos_loc = local_link.position_loc & 0xffu;
	const uint32_t psiz_loc = (local_link.point_size_loc < 256u) ? (local_link.point_size_loc & 0xffu) : 0xffu;
	const uint32_t stride_vpc = local_link.max_loc & 0xffu;
	const uint32_t cc_mask = (vs->clip_mask | vs->cull_mask) & 0xffu;
	const uint32_t clip_cntl = cc_mask | ((uint32_t)local_link.clip0_loc << 8) | ((uint32_t)local_link.clip1_loc << 16);

	az_emit32(gpu, AZ_REG_VPC_VS_PACK, stride_vpc | (pos_loc << 8) | (psiz_loc << 16));
	az_emit32(gpu, AZ_REG_VPC_VS_CLIP_CNTL, clip_cntl);
	az_emit32(gpu, AZ_REG_VPC_VS_CLIP_CNTL_V2, clip_cntl);
	az_emit32(gpu, AZ_REG_GRAS_VS_CL_CNTL, (vs->clip_mask & 0xffu) | ((vs->cull_mask & 0xffu) << 8));
	az_emit32(gpu, AZ_REG_PC_VS_OUT_CNTL,
	    stride_vpc |
	    ((psiz_loc != 0xffu) ? (1u << 8) : 0u) |
	    (vs->writes_layer ? (1u << 9) : 0u) |
	    (vs->writes_viewport ? (1u << 10) : 0u) |
	    (cc_mask << 16));
	az_emit32(gpu, AZ_REG_SP_VS_PRIMITIVE_CNTL, (vcnt & 0x3fu) | (AZ_A7XX_REGID_NONE << 6));
	const uint32_t view_loc = (local_link.viewid_loc < 0xffu) ? (uint32_t)local_link.viewid_loc : 0xffu;
	const bool has_view = (vs->writes_viewport && view_loc < 0xffu);
	const uint32_t vpc_layer = 0xff00ffu | (view_loc << 8);
	az_emit32(gpu, AZ_REG_VPC_VS_LAYER_CNTL, vpc_layer);
	az_emit32(gpu, AZ_REG_VPC_VS_LAYER_CNTL_V2, vpc_layer);
	az_emit32(gpu, AZ_REG_GRAS_VS_LAYER_CNTL, (vs->writes_layer ? 1u : 0u) | (has_view ? 2u : 0u));
	az_emit32(gpu, AZ_REG_VPC_SO_CNTL, 0u);
	az_emit32(gpu, AZ_REG_VPC_SO_DISABLE, 1u);

	/* VPC 插值模式（smooth=0, flat=1）与 varmask */
	uint32_t interp_modes[8] = {0};
	uint32_t ps_repl_modes[8] = {0};
	uint32_t interp_regs = 0u;
	uint32_t varmask[4] = {0};
	if (fs != NULL) {
		for (uint32_t i = 0; i < fs->num_inputs; i++) {
			const az_stage_input_t *in = &fs->inputs[i];
			if (in->sysval || in->inloc >= fs->total_in) continue;
			for (uint32_t b = 0; b < 4u; b++) {
				if ((in->compmask & (1u << b)) == 0u) continue;
				uint32_t cl = in->inloc + b;
				if (cl < 128u) varmask[cl >> 5] |= (1u << (cl & 31u));
			}
			if (in->flat) {
				uint32_t bitpos = in->inloc * 2u;
				uint32_t n = bitpos / 32u;
				uint32_t sh = bitpos % 32u;
				uint32_t pat = 0u, max_bits = 0u;
				for (uint32_t b = 0; b < 4u; b++) {
					if (in->compmask & (1u << b)) {
						pat |= (1u << (b * 2u)); /* INTERP_FLAT = 1 */
						max_bits = (b + 1u) * 2u;
					}
				}
				if (n < 8u && max_bits > 0u) {
					interp_modes[n] |= (pat << sh);
					if (sh + max_bits > 32u && n + 1u < 8u) {
						interp_modes[n + 1u] |= (pat >> (32u - sh));
						n++;
					}
					if (n + 1u > interp_regs) interp_regs = n + 1u;
				}
			}
		}
	}
	/* 始终写入完整的 VPC_VARYING_INTERP_0..7 & PS_REPL_0..7，防止 flat 位跨 PSO 残留 */
	(void)interp_regs;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VPC_VARYING_INTERP_0, 8u));
	az_cmd_emit_dwords(gpu, interp_modes, 8u);
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VPC_VARYING_PS_REPL_0, 8u));
	az_cmd_emit_dwords(gpu, ps_repl_modes, 8u);
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VPC_VAR_DISABLE_0, 4u));
	az_cmd_emit_dw(gpu, ~varmask[0]);
	az_cmd_emit_dw(gpu, ~varmask[1]);
	az_cmd_emit_dw(gpu, ~varmask[2]);
	az_cmd_emit_dw(gpu, ~varmask[3]);

	const uint32_t total_in = (fs != NULL) ? fs->total_in : 0u;
	az_emit32(gpu, AZ_REG_VPC_CNTL_0,
	    (total_in & 0xffu) | ((uint32_t)local_link.primid_loc << 8) |
	    ((total_in > 0u) ? (1u << 16) : 0u) | ((uint32_t)local_link.viewid_loc << 24));

	/* FS 输入 Sysval 与插值器 (HLSQ_CONTROL_1..5 & RB_RENDER_CONTROL0..1) */
	uint32_t ij[AZ_IR3_MAX_IJ];
	for (uint32_t i = 0; i < AZ_IR3_MAX_IJ; i++) {
		ij[i] = (fs != NULL && fs->ij_regid[i] < 252u) ? fs->ij_regid[i] : AZ_A7XX_REGID_NONE;
	}
	const uint32_t face = (fs != NULL && fs->face_regid < 252u) ? fs->face_regid : AZ_A7XX_REGID_NONE;
	const uint32_t sid = (fs != NULL && fs->sample_id_regid < 252u) ? fs->sample_id_regid : AZ_A7XX_REGID_NONE;
	const uint32_t sm_in = (fs != NULL && fs->sample_mask_in_regid < 252u) ? fs->sample_mask_in_regid : AZ_A7XX_REGID_NONE;
	const uint32_t fcoord = (fs != NULL && fs->frag_coord_regid < 252u) ? fs->frag_coord_regid : AZ_A7XX_REGID_NONE;
	const uint32_t zwcoord = (fcoord < 252u) ? (fcoord + 2u) : AZ_A7XX_REGID_NONE;
	const uint32_t fcmask = (fs != NULL) ? (fs->fragcoord_compmask & 0xfu) : 0u;
	const bool per_samp = (fs != NULL && fs->per_samp);

	const uint32_t npref = (fs != NULL && fs->num_prefetch <= 4u) ? fs->num_prefetch : 0u;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_FS_PREFETCH_CNTL, 1u + npref));
	/* A7XX SP_PS_INITIAL_TEX_LOAD_CNTL: CONSTSLOTID[6..14]=0x1ff, CONSTSLOTID4COORD[16..24]=0x1ff */
	az_cmd_emit_dw(gpu,
	    (npref & 0x7u) |
	    ((ij[0] >= 252u) ? (1u << 3) : 0u) |
	    ((fs != NULL && fs->prefetch_end_of_quad) ? (1u << 4) : 0u) |
	    (0x1ffu << 6) | (0x1ffu << 16));
	for (uint32_t i = 0; i < npref; i++) {
		const az_sampler_prefetch_t *pf = &fs->prefetch[i];
		/* A7XX SP_PS_INITIAL_TEX_LOAD_CMD: 仅 bindless 模式写 SAMP_ID[9:7]/TEX_ID[12:10] base；bindful 置 0 并走 SP_PS_INITIAL_TEX_INDEX */
		const uint32_t cmd_s = pf->bindless ? (pf->samp_id & 0x7u) : 0u;
		const uint32_t cmd_t = pf->bindless ? (pf->tex_id & 0x7u) : 0u;
		az_cmd_emit_dw(gpu,
		    (pf->src & 0x7fu) |
		    (cmd_s << 7) |
		    (cmd_t << 10) |
		    ((pf->dst & 0x3fu) << 13) |
		    ((pf->wrmask & 0xfu) << 19) |
		    ((pf->half_precision & 1u) << 23) |
		    ((pf->bindless & 1u) << 25) |
		    (1u << 26)); /* TEX_PREFETCH_SAM */
	}
	if (npref > 0u) {
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_FS_BINDLESS_PREFETCH_0, npref));
		for (uint32_t i = 0; i < npref; i++) {
			const az_sampler_prefetch_t *pf = &fs->prefetch[i];
			const uint32_t idx_s = pf->bindless ? pf->samp_bindless_id : pf->samp_id;
			const uint32_t idx_t = pf->bindless ? pf->tex_bindless_id : pf->tex_id;
			az_cmd_emit_dw(gpu,
			    (idx_s & 0xffffu) | ((idx_t & 0xffffu) << 16));
		}
	}

	az_emit32(gpu, AZ_REG_HLSQ_CONTROL_1_REG, 7u); /* A740 SP_LB_PARAM_LIMIT.PRIMALLOCTHRESHOLD = 7 */
	az_emit32(gpu, AZ_REG_HLSQ_CONTROL_2_REG,
	    face | (sid << 8) | (sm_in << 16) | (ij[3] << 24));
	az_emit32(gpu, AZ_REG_HLSQ_CONTROL_3_REG,
	    ij[0] | (ij[4] << 8) | (ij[2] << 16) | (ij[5] << 24));
	az_emit32(gpu, AZ_REG_HLSQ_CONTROL_4_REG,
	    ij[1] | (ij[6] << 8) | (fcoord << 16) | (zwcoord << 24));
	az_emit32(gpu, AZ_REG_HLSQ_CONTROL_5_REG, 0x0000fcfcu); /* LINELENGTHREGID=0xfc | FOVEATIONQUALITYREGID=0xfc */

	uint32_t sysval_regs = 0u;
	for (uint32_t i = 0u; i < AZ_IR3_MAX_IJ; i++) {
		if (ij[i] < 252u) {
			sysval_regs += (i == AZ_BARY_PERSP_CENTER_RHW) ? 1u : 2u;
		}
	}
	if (face < 252u) sysval_regs += 1u;
	if (sid < 252u) sysval_regs += 1u;
	if (sm_in < 252u) sysval_regs += 1u;
	if (fcoord < 252u) sysval_regs += 2u;
	if (zwcoord < 252u) sysval_regs += 2u;
	az_emit32(gpu, AZ_REG_SP_PS_CNTL_1,
	    (sysval_regs & 0xffu) | (1u << 8) /* DEFER_WAVE_ALLOC_DIS */ | (1u << 9) /* EVICT_BUF_MODE=1 */);

	const uint32_t fs_thrsz = (fs != NULL && fs->double_threadsize) ? AZ_A7XX_THREAD128 : AZ_A7XX_THREAD64;
	az_emit32(gpu, AZ_REG_HLSQ_FS_CNTL_0,
	    (fs_thrsz & 1u) | ((total_in > 0u) ? (1u << 1) : 0u));

	const bool need_size = !per_samp && (ij[3] < 252u); /* A740 has_implicit_fragface_fragcoord_ij_linear=True */
	const bool need_size_persamp = per_samp && (ij[3] < 252u);
	const uint32_t interp_common =
	    ((ij[0] < 252u) ? (1u << 0) : 0u) |
	    ((ij[2] < 252u) ? (1u << 1) : 0u) |
	    ((ij[1] < 252u) ? (1u << 2) : 0u) |
	    (((ij[4] < 252u) || need_size) ? (1u << 3) : 0u) |
	    ((ij[5] < 252u) ? (1u << 4) : 0u) |
	    (((ij[6] < 252u) || need_size_persamp) ? (1u << 5) : 0u) |
	    (fcmask << 6);
	const uint32_t rc0 = interp_common | ((total_in > 0u) ? (1u << 10) : 0u);
	const uint32_t gras_interp = interp_common |
	    ((face < 252u) ? (1u << 10) : 0u) |
	    ((ij[3] < 252u) ? (1u << 11) : 0u);
	const uint32_t rc1 =
	    ((sm_in < 252u) ? (1u << 0) : 0u) |
	    ((face < 252u) ? (1u << 2) : 0u) |
	    ((sid < 252u) ? (1u << 3) : 0u) |
	    (per_samp ? (1u << 4) : 0u) |
	    ((ij[3] < 252u) ? (1u << 6) : 0u);
	az_emit32(gpu, AZ_REG_GRAS_CL_INTERP_CNTL, gras_interp);
	az_emit32(gpu, AZ_REG_RB_RENDER_CONTROL0, rc0);
	az_emit32(gpu, AZ_REG_RB_RENDER_CONTROL1, rc1);
	az_emit32(gpu, AZ_REG_RB_SAMPLE_CNTL, per_samp ? 1u : 0u);
	az_emit32(gpu, AZ_REG_GRAS_SAMPLE_CNTL, per_samp ? 1u : 0u);
	az_emit32(gpu, AZ_REG_GRAS_LRZ_PS_INPUT_CNTL, ((sid < 252u) ? 1u : 0u) | (per_samp ? (1u << 1) : 0u));
	az_emit32(gpu, AZ_REG_PC_TESS_CNTL, 0u);
	az_emit32(gpu, AZ_REG_PC_PS_CNTL, 0u);

	/* FS 颜色/深度输出 */
	const uint32_t depth_reg = (fs != NULL && fs->depth_regid < 252u) ? fs->depth_regid : AZ_A7XX_REGID_NONE;
	const uint32_t smask_reg = (fs != NULL && fs->sample_mask_regid < 252u) ? fs->sample_mask_regid : AZ_A7XX_REGID_NONE;
	const uint32_t sref_reg = (fs != NULL && fs->stencil_ref_regid < 252u) ? fs->stencil_ref_regid : AZ_A7XX_REGID_NONE;
	az_emit32(gpu, AZ_REG_SP_FS_OUTPUT_CNTL0,
	    ((fs != NULL && fs->dual_src_blend) ? 1u : 0u) |
	    (depth_reg << 8) | (smask_reg << 16) | (sref_reg << 24));

	/* 始终显式编程全部 8 个 SP_FS_OUTPUT_REG_0..7，切回少输出 PSO 时彻底清零残留槽为 0xfc，防止跨 PSO 污染未写 MRT */
	uint32_t out_cnt = (fs != NULL && fs->num_color_outputs <= AZ_MAX_COLOR_ATTACHMENTS) ? fs->num_color_outputs : 0u;
	uint32_t render_comp = 0u;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_FS_OUTPUT_REG_0, AZ_MAX_COLOR_ATTACHMENTS));
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if (i < out_cnt && fs->color_regid[i] < AZ_A7XX_REGID_NONE) {
			uint32_t reg = fs->color_regid[i];
			uint32_t half = fs->color_half[i] ? (1u << 8) : 0u;
			az_cmd_emit_dw(gpu, (reg & 0xffu) | half);
			render_comp |= (0xfu << (i * 4u));
		} else {
			az_cmd_emit_dw(gpu, AZ_A7XX_REGID_NONE);
		}
	}
	az_emit32(gpu, AZ_REG_SP_FS_RENDER_COMPONENTS, render_comp);
	az_emit32(gpu, AZ_REG_SP_PS_ALIASED_COMP_CTRL, 0u);
	az_emit32(gpu, AZ_REG_SP_PS_ALIASED_COMPONENTS, 0u);
	az_emit32(gpu, AZ_REG_RB_FS_OUTPUT_CNTL0,
	    ((fs != NULL && fs->dual_src_blend) ? 1u : 0u) |
	    ((fs != NULL && fs->writes_pos) ? (1u << 1) : 0u) |
	    ((fs != NULL && fs->writes_smask) ? (1u << 2) : 0u) |
	    ((fs != NULL && fs->writes_stencilref) ? (1u << 3) : 0u));
	az_emit32(gpu, AZ_REG_RB_RENDER_COMPONENTS, render_comp);
	return 0;
}

static void
az_emit_3d_scissors(az_gpu_t *gpu, const az_scissor_desc_t *scs, uint32_t sc_count)
{
	/* Scissors (空矩形对标 Turnip: TL=(1,1) BR=(0,0) 防止误切出 1x1 像素) */
	const uint32_t nsc = (sc_count > 0u && sc_count <= AZ_MAX_SCISSORS) ? sc_count : 1u;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_SC_SCREEN_SCISSOR_TL(0), nsc * 2u));
	for (uint32_t i = 0; i < nsc; i++) {
		uint32_t x0, y0, x1, y1;
		if (scs[i].width == 0u || scs[i].height == 0u) {
			x0 = 1u; y0 = 1u;
			x1 = 0u; y1 = 0u;
		} else {
			x0 = (scs[i].x <= 0x3fffu) ? scs[i].x : 0x3fffu;
			y0 = (scs[i].y <= 0x3fffu) ? scs[i].y : 0x3fffu;
			uint64_t ex = (uint64_t)scs[i].x + (uint64_t)scs[i].width - 1ULL;
			uint64_t ey = (uint64_t)scs[i].y + (uint64_t)scs[i].height - 1ULL;
			x1 = (ex <= 0x3fffULL) ? (uint32_t)ex : 0x3fffu;
			y1 = (ey <= 0x3fffULL) ? (uint32_t)ey : 0x3fffu;
		}
		az_cmd_emit_dw(gpu, (x0 & 0x3fffu) | ((y0 & 0x3fffu) << 16));
		az_cmd_emit_dw(gpu, (x1 & 0x3fffu) | ((y1 & 0x3fffu) << 16));
	}
}

/* The GRAS viewport scissor uses inclusive 14-bit endpoints. Keep a
 * half-open copy of those exact register values for tile draw selection. */
static uint32_t
az_clamp_view_edge(double edge, uint32_t limit)
{
	if (edge <= 0.0) return 0u;
	if (edge >= (double)limit) return limit;
	return (uint32_t)edge;
}

static void
az_emit_3d_viewports(az_gpu_t *gpu, const az_cmd_begin_render_pass_t *rp,
    const az_viewport_desc_t *vps, uint32_t vp_count, bool clamp_z, az_scissor_desc_t *first_clip)
{
	const double rp_w = (rp != NULL && rp->width > 0u) ? (double)rp->width : 1.0;
	const double rp_h = (rp != NULL && rp->height > 0u) ? (double)rp->height : 1.0;

	/* Viewports */
	const uint32_t nvp = (vp_count > 0u && vp_count <= AZ_MAX_VIEWPORTS) ? vp_count : 1u;
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_CL_VPORT_XOFFSET(0), nvp * 6u));
	for (uint32_t i = 0; i < nvp; i++) {
		const az_viewport_desc_t *v = &vps[i];
		const bool v_ok = isfinite(v->x) && isfinite(v->y) && isfinite(v->width) && isfinite(v->height);
		const double vx = v_ok ? v->x : 0.0;
		const double vy = v_ok ? v->y : 0.0;
		const double vw = (v_ok && v->width != 0.0) ? v->width : rp_w;
		const double vh = (v_ok && v->height != 0.0) ? v->height : rp_h;
		/* Metal NDC +Y 向上 (+1 顶 / -1 底)，Viewport Y 缩放必须取负并同步恢复正面屏幕绕序 */
		float sx = (float)(vw * 0.5);
		float sy = -(float)(vh * 0.5);
		float sz = (float)(v->zfar - v->znear);
		float ox = (float)(vx + vw * 0.5);
		float oy = (float)(vy + vh * 0.5);
		float oz = (float)v->znear;
		az_cmd_emit_dw(gpu, az_f2u(ox));
		az_cmd_emit_dw(gpu, az_f2u(sx));
		az_cmd_emit_dw(gpu, az_f2u(oy));
		az_cmd_emit_dw(gpu, az_f2u(sy));
		az_cmd_emit_dw(gpu, az_f2u(oz));
		az_cmd_emit_dw(gpu, az_f2u(sz));
	}

	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_SC_VIEWPORT_SCISSOR_TL(0), nvp * 2u));
	for (uint32_t i = 0; i < nvp; i++) {
		const az_viewport_desc_t *v = &vps[i];
		const bool v_ok = isfinite(v->x) && isfinite(v->y) && isfinite(v->width) && isfinite(v->height);
		const double vx = v_ok ? v->x : 0.0;
		const double vy = v_ok ? v->y : 0.0;
		const double vw = v_ok ? v->width : rp_w;
		const double vh = v_ok ? v->height : rp_h;
		const uint32_t minx = az_clamp_view_edge(vx, 0x3fffu);
		const uint32_t miny = az_clamp_view_edge(vh >= 0.0 ? vy : vy + vh, 0x3fffu);
		uint32_t maxx = az_clamp_view_edge(ceil(vx + vw), 0x4000u);
		uint32_t maxy = az_clamp_view_edge(ceil(vh >= 0.0 ? vy + vh : vy), 0x4000u);
		if (maxx <= minx) maxx = minx + 1u;
		if (maxy <= miny) maxy = miny + 1u;
		az_cmd_emit_dw(gpu, minx | (miny << 16));
		az_cmd_emit_dw(gpu, (maxx - 1u) | ((maxy - 1u) << 16));
		if (first_clip && i == 0u)
			*first_clip = (az_scissor_desc_t){minx, miny, maxx-minx, maxy-miny};
	}

	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_GRAS_CL_Z_CLAMP_MIN(0), nvp * 2u));
	float rb_z0 = 0.0f, rb_z1 = 1.0f;
	for (uint32_t i = 0; i < nvp; i++) {
		float z0 = (float)(vps[i].znear < vps[i].zfar ? vps[i].znear : vps[i].zfar);
		float z1 = (float)(vps[i].znear > vps[i].zfar ? vps[i].znear : vps[i].zfar);
		if (i == 0u && clamp_z) {
			rb_z0 = z0;
			rb_z1 = z1;
		}
		az_cmd_emit_dw(gpu, az_f2u(clamp_z ? z0 : 0.0f));
		az_cmd_emit_dw(gpu, az_f2u(clamp_z ? z1 : 1.0f));
	}
	az_emit32(gpu, AZ_REG_RB_Z_CLAMP_MIN, az_f2u(rb_z0));
	az_emit32(gpu, AZ_REG_RB_Z_CLAMP_MAX, az_f2u(rb_z1));
	az_emit32(gpu, AZ_REG_GRAS_CL_GUARDBAND_CLIP_ADJ, 0u);
}

static int
az_emit_3d_dynamic_states(az_batch_ctx_t *ctx,
    const az_cmd_begin_render_pass_t *rp,
    const az_compiled_shader_t *fs,
    const az_render_pso_desc_t *pdesc,
    const az_viewport_desc_t *vps, uint32_t vp_count,
    const az_scissor_desc_t *scs, uint32_t sc_count,
    const az_raster_ds_state_t *rds, az_scissor_desc_t *first_clip,
    bool binning_only)
{
	az_gpu_t *gpu = az_batch_gpu(ctx);
	int rc = az_batch_reserve_dw(ctx, 352u);
	if (rc != 0) return rc;

	const bool clamp_z = (rds->depth_clip_mode == 1u);
	az_emit_3d_viewports(gpu, rp, vps, vp_count, clamp_z, first_clip);
	az_emit_3d_scissors(gpu, scs, sc_count);

	/* Rasterizer */
	const bool cull_front = (rds->cull_mode == 1u);
	const bool cull_back = (rds->cull_mode == 2u);
	const bool front_cw = (rds->winding == 0u); /* MTLWindingClockwise=0 */
	const uint32_t lhw = (uint32_t)((int32_t)(rds->line_width * 2.0f) & 0xff);
	const bool poly_off = (rds->depth_bias != 0.0f || rds->depth_slope_scale != 0.0f);
	az_emit32(gpu, AZ_REG_GRAS_SU_CNTL,
	    (cull_front ? 1u : 0u) |
	    (cull_back ? (1u << 1) : 0u) |
	    (front_cw ? (1u << 2) : 0u) |
	    ((lhw & 0xffu) << 3) |
	    (poly_off ? (1u << 11) : 0u));
	az_emit32(gpu, AZ_REG_GRAS_SU_POLY_OFFSET_SCALE, az_f2u(rds->depth_slope_scale));
	az_emit32(gpu, AZ_REG_GRAS_SU_POLY_OFFSET_SCALE + 1u, az_f2u(rds->depth_bias));
	az_emit32(gpu, AZ_REG_GRAS_SU_POLY_OFFSET_SCALE + 2u, az_f2u(rds->depth_bias_clamp));

	const bool rast_dis = (pdesc != NULL && pdesc->rasterization_enabled == 0u);
	az_emit32(gpu, AZ_REG_PC_RASTER_CNTL, rast_dis ? (1u << 2) : 0u);
	az_emit32(gpu, AZ_REG_PC_RASTER_CNTL_V2, rast_dis ? (1u << 2) : 0u);
	const uint32_t poly_mode = (rds->fill_mode == 1u) ? 1u : 0u;
	az_emit32(gpu, AZ_REG_VPC_RAST_CNTL, poly_mode);
	az_emit32(gpu, AZ_REG_PC_DGEN_RAST_CNTL, poly_mode);
	az_emit32(gpu, AZ_REG_VPC_POLYGON_MODE2, poly_mode);
	az_emit32(gpu, AZ_REG_GRAS_CL_CNTL,
	    (1u << 5) | /* Z_CLAMP_ENABLE */
	    (1u << 6) | /* ZERO_GB_SCALE_Z: Metal [0,1] Z */
	    (1u << 7) | /* VP_CLIP_CODE_IGNORE */
	    (clamp_z ? ((1u << 1) | (1u << 2)) : 0u)); /* Clamp 模式下禁用近/远平面裁剪 */

	/* Depth / Stencil（无对应硬件附件或 VSC Binning 几何分箱阶段强制禁用，杜绝读写 VA=0） */
	const bool a2c = (pdesc != NULL && pdesc->alpha_to_coverage != 0u);
	const bool a2o = (pdesc != NULL && pdesc->alpha_to_one != 0u);
	const bool has_depth_att = (!binning_only && rp != NULL && (rp->has_depth_stencil & 1u) != 0u &&
	    rp->depth.tex != NULL && rp->depth.tex->layout.fmt.mtl_fmt != AZ_MTL_FMT_STENCIL8);
	const bool has_stencil_att = (!binning_only && rp != NULL &&
	    (((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL) ||
	     (has_depth_att && rp->depth.tex->layout.has_separate_stencil)));
	bool z_test = false, z_write = false, st_any = false;
	if (rds->ds_state != NULL) {
		const az_ds_desc_t *ds = &rds->ds_state->desc;
		z_test = has_depth_att && ((ds->depth_compare_fn != 7u) || ds->depth_write_enabled);
		z_write = has_depth_att && (ds->depth_write_enabled != 0u);
		const bool z_read = z_test && (ds->depth_compare_fn != 0u) && (ds->depth_compare_fn != 7u);
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_CNTL, z_test ? 1u : 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_CNTL,
		    (z_test ? (1u << 0) : 0u) |
		    (z_write ? (1u << 1) : 0u) |
		    (((has_depth_att ? ds->depth_compare_fn : 7u) & 0x7u) << 2) |
		    (1u << 5) |
		    (z_read ? (1u << 6) : 0u));
		const bool st_on = has_stencil_att && (ds->has_front_stencil != 0u);
		const bool st_bf = has_stencil_att && (ds->has_back_stencil != 0u);
		st_any = st_on || st_bf;
		az_emit32(gpu, AZ_REG_GRAS_SU_STENCIL_CNTL, st_any ? 1u : 0u);
		az_emit32(gpu, AZ_REG_RB_STENCIL_CONTROL, st_any ? (
		    1u |
		    (1u << 1) | /* STENCIL_ENABLE_BF: 恒同步启用，防背面误套正面操作 */
		    (1u << 2) |
		    ((ds->front_stencil.compare_fn & 0x7u) << 8) |
		    ((ds->front_stencil.stencil_fail_op & 0x7u) << 11) |
		    ((ds->front_stencil.depth_stencil_pass_op & 0x7u) << 14) |
		    ((ds->front_stencil.depth_fail_op & 0x7u) << 17) |
		    ((ds->back_stencil.compare_fn & 0x7u) << 20) |
		    ((ds->back_stencil.stencil_fail_op & 0x7u) << 23) |
		    ((ds->back_stencil.depth_stencil_pass_op & 0x7u) << 26) |
		    ((ds->back_stencil.depth_fail_op & 0x7u) << 29)) : 0u);
		az_emit32(gpu, AZ_REG_RB_STENCILREF,
		    (rds->stencil_front_ref & 0xffu) | ((rds->stencil_back_ref & 0xffu) << 8));
		az_emit32(gpu, AZ_REG_RB_STENCILMASK,
		    (ds->front_stencil.read_mask & 0xffu) | ((ds->back_stencil.read_mask & 0xffu) << 8));
		az_emit32(gpu, AZ_REG_RB_STENCILWRMASK,
		    (ds->front_stencil.write_mask & 0xffu) | ((ds->back_stencil.write_mask & 0xffu) << 8));
	} else {
		az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_CNTL, 0u);
		az_emit32(gpu, AZ_REG_RB_DEPTH_CNTL, (7u << 2) | (1u << 5)); /* ALWAYS */
		az_emit32(gpu, AZ_REG_GRAS_SU_STENCIL_CNTL, 0u);
		az_emit32(gpu, AZ_REG_RB_STENCIL_CONTROL, 0u);
	}
	/* r698: 对标 Mesa 26 fd6_zsa / tu_pipeline，按 FS 语义动态切换 A6XX_EARLY_Z(0) / A6XX_LATE_Z(1)，
	 * 彻底解决 Alpha-Test (discard/has_kill)、FS 写深度/SampleMask/StencilRef、A2C 及关深/模板测试时的错误 Early-Z 遮挡。 */
	const bool fs_kill = (fs != NULL && fs->has_kill);
	const bool fs_writes_depth = (fs != NULL && (fs->depth_regid < 252u || fs->writes_pos));
	const bool fs_writes_smask = (fs != NULL && (fs->writes_smask || fs->writes_stencilref));
	const bool need_late_z = (!z_test && !st_any) ||
	    fs_writes_depth || fs_writes_smask ||
	    ((fs_kill || a2c) && (z_write || st_any));
	const uint32_t depth_plane_cntl = need_late_z ? 1u : 0u;
	az_emit32(gpu, AZ_REG_GRAS_SU_DEPTH_PLANE_CNTL, depth_plane_cntl);
	az_emit32(gpu, AZ_REG_RB_DEPTH_PLANE_CNTL, depth_plane_cntl);

	/* Blend 状态（纯 Depth/Stencil Pass 禁止写空 MRT 地址） */
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_RB_BLEND_RED_F32, 4u));
	for (int i = 0; i < 4; i++) {
		az_cmd_emit_dw(gpu, az_f2u(rds->blend_color[i]));
	}
	uint32_t fs_color_mask = 0u;
	if (fs != NULL) {
		const uint32_t out_n = (fs->num_color_outputs <= AZ_MAX_COLOR_ATTACHMENTS)
		    ? fs->num_color_outputs : AZ_MAX_COLOR_ATTACHMENTS;
		for (uint32_t i = 0; i < out_n; i++) {
			if (fs->color_regid[i] < AZ_A7XX_REGID_NONE) {
				fs_color_mask |= (1u << i);
			}
		}
	}
	uint32_t blend_mask = 0u;
	const uint32_t rp_cmask = (rp != NULL) ? rp->color_mask : 0xffu;
	const bool fs_outputs_color = (fs != NULL && fs_color_mask != 0u);
	uint32_t num_rts = 0u;
	if (!fs_outputs_color || rp_cmask == 0u) {
		/* 0 颜色输出 FS 或纯 Depth/Stencil Pass：严禁向空 MRT 打开 write_mask 或设 num_rts>=1 */
		num_rts = a2c ? 1u : 0u;
		if (num_rts > 0u) {
			az_emit32(gpu, AZ_REG_RB_MRT_CONTROL(0), 0u);
			az_emit32(gpu, AZ_REG_RB_MRT_BLEND_CONTROL(0), 0u);
		}
	} else if (pdesc != NULL) {
		for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
			if (pdesc->colors[i].pixel_format != 0u && (rp_cmask & (1u << i)) != 0u) {
				num_rts = i + 1u;
			}
		}
		if (num_rts == 0u) {
			num_rts = a2c ? 1u : 0u;
			if (num_rts > 0u) {
				az_emit32(gpu, AZ_REG_RB_MRT_CONTROL(0), 0u);
				az_emit32(gpu, AZ_REG_RB_MRT_BLEND_CONTROL(0), 0u);
			}
		} else {
			for (uint32_t i = 0; i < num_rts; i++) {
				const az_color_blend_desc_t *cb = &pdesc->colors[i];
				const bool slot_active = (cb->pixel_format != 0u) && ((rp_cmask & (1u << i)) != 0u);
				if (!slot_active) {
					/* 稀疏 MRT 空槽位强关写掩码与混合，杜绝向 VA=0 / FMT6_NONE 写出 */
					az_emit32(gpu, AZ_REG_RB_MRT_CONTROL(i), 0u);
					az_emit32(gpu, AZ_REG_RB_MRT_BLEND_CONTROL(i), 0u);
					continue;
				}
				const uint32_t wm = ((fs_color_mask & (1u << i)) != 0u && cb->write_mask != 0u)
				    ? az_map_color_write_mask(cb->write_mask & 0xfu) : 0u;
				const bool slot_blend = (cb->blending_enabled != 0u) && (wm != 0u);
				if (slot_blend) blend_mask |= (1u << i);
				az_emit32(gpu, AZ_REG_RB_MRT_CONTROL(i),
				    (slot_blend ? 3u : 0u) | ((wm & 0xfu) << 7));
				az_emit32(gpu, AZ_REG_RB_MRT_BLEND_CONTROL(i),
				    (az_map_blend_factor(cb->src_rgb_factor) & 0x1fu) |
				    ((az_map_blend_op(cb->rgb_blend_op) & 0x7u) << 5) |
				    ((az_map_blend_factor(cb->dst_rgb_factor) & 0x1fu) << 8) |
				    ((az_map_blend_factor(cb->src_alpha_factor) & 0x1fu) << 16) |
				    ((az_map_blend_op(cb->alpha_blend_op) & 0x7u) << 21) |
				    ((az_map_blend_factor(cb->dst_alpha_factor) & 0x1fu) << 24));
			}
		}
	} else {
		num_rts = 1u;
		az_emit32(gpu, AZ_REG_RB_MRT_CONTROL(0), (0xfu << 7));
		az_emit32(gpu, AZ_REG_RB_MRT_BLEND_CONTROL(0), 0u);
	}
	/* A7XX 三寄存器 FS_DISABLE 契约：仅无颜色输出且无 UAV/depth/sampleMask/stencilRef/discard/A2C 时置 1 */
	const bool fs_has_side_effect = (fs != NULL) &&
	    (fs_color_mask != 0u || fs->num_uavs > 0u || fs->writes_pos ||
	     fs->writes_smask || fs->writes_stencilref || fs->has_kill);
	const bool fs_disable = !fs_has_side_effect && !a2c;
	az_emit32(gpu, AZ_REG_RB_RENDER_CNTL, fs_disable ? (1u << 7) : 0u);
	az_emit32(gpu, AZ_REG_GRAS_SU_RENDER_CNTL, fs_disable ? (1u << 7) : 0u);
	az_emit32(gpu, AZ_REG_SP_RENDER_CNTL, fs_disable ? 1u : 0u);
	az_emit32(gpu, AZ_REG_SP_FS_OUTPUT_CNTL1, num_rts & 0xfu);
	az_emit32(gpu, AZ_REG_RB_FS_OUTPUT_CNTL1, num_rts & 0xfu);
	const uint32_t dual_bit = (fs != NULL && fs->dual_src_blend) ? (1u << 9) : 0u;
	az_emit32(gpu, AZ_REG_SP_BLEND_CNTL, (blend_mask & 0xffu) | (1u << 8) | dual_bit | (a2c ? (1u << 10) : 0u));
	az_emit32(gpu, AZ_REG_RB_BLEND_CNTL, (blend_mask & 0xffu) | (1u << 8) | dual_bit | (a2c ? (1u << 10) : 0u) |
	    (a2o ? (1u << 11) : 0u) | (0xffffu << 16));

	return 0;
}

/* A vertex decoder depends on the PSO and on which Metal slots have a
 * readable stream. A new address in an existing slot changes only FETCH.
 * Each replay starts with unknown hardware state, including the first tile. */
typedef struct az_vfd_layout {
	uint32_t referenced_mask, present_mask, flush_seq, fetch_count, decode_count;
	uint8_t slots[AZ_MAX_BUFFER_SLOTS];
	bool valid;
} az_vfd_layout_t;

static void
az_emit_vfd_layout(az_gpu_t *gpu, const az_compiled_shader_t *vs,
    const az_render_pso_desc_t *pdesc, uint32_t valid_buf_mask, az_vfd_layout_t *layout)
{
	uint32_t vs_attr_cnt = 0u;
	if (vs != NULL) {
		for (uint32_t i = 0; i < vs->num_inputs; i++) {
			if (vs->inputs[i].sysval || vs->inputs[i].regid >= AZ_A7XX_REGID_NONE) continue;
			if (vs->inputs[i].slot >= 15u) {
				uint32_t loc = vs->inputs[i].slot - 15u;
				if (loc < AZ_IR3_MAX_VERTEX_ATTRIBS && loc + 1u > vs_attr_cnt) {
					vs_attr_cnt = loc + 1u;
				}
			}
		}
	}

	int8_t fetch_idx_for_buf[AZ_MAX_BUFFER_SLOTS];
	for (uint32_t s = 0; s < AZ_MAX_BUFFER_SLOTS; s++) fetch_idx_for_buf[s] = -1;
	uint32_t fetch_cnt = 0u;
	uint32_t max_attr = 0u;
	layout->referenced_mask = 0u;

	for (uint32_t i = 0; i < AZ_MAX_VERTEX_ATTRIBS; i++) {
		if (pdesc->attribs[i].format != 0u) {
			max_attr = i + 1u;
			const uint32_t bi = pdesc->attribs[i].buffer_index;
			if (bi >= AZ_MAX_VERTEX_LAYOUTS || bi >= AZ_MAX_BUFFER_SLOTS) continue;
			layout->referenced_mask |= 1u << bi;
			if ((valid_buf_mask & (1u << bi)) != 0u && fetch_idx_for_buf[bi] < 0) {
				fetch_idx_for_buf[bi] = (int8_t)fetch_cnt;
				layout->slots[fetch_cnt] = (uint8_t)bi;
				fetch_cnt++;
			}
		}
	}

	const uint32_t decode_cnt = (max_attr > vs_attr_cnt) ? max_attr : vs_attr_cnt;
	if (decode_cnt > vs_attr_cnt) {
		const uint32_t extra = decode_cnt - vs_attr_cnt;
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VFD_DEST_CNTL_INSTR(vs_attr_cnt), extra));
		for (uint32_t i = 0u; i < extra; i++) {
			az_cmd_emit_dw(gpu, (AZ_A7XX_REGID_NONE << 4));
		}
	}
	if (decode_cnt > 0u) {
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VFD_DECODE_INSTR(0), decode_cnt * 2u));
		for (uint32_t i = 0; i < decode_cnt; i++) {
			if (i >= max_attr) {
				az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_dw(gpu, 0u);
				continue;
			}
			const az_vertex_attrib_desc_t *va = &pdesc->attribs[i];
			const uint32_t bi = va->buffer_index;
			if (va->format == 0u || bi >= AZ_MAX_VERTEX_LAYOUTS ||
			    bi >= AZ_MAX_BUFFER_SLOTS || fetch_idx_for_buf[bi] < 0) {
				az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_dw(gpu, 0u);
				continue;
			}
			const az_vertex_layout_desc_t *vl = &pdesc->layouts[bi];
			uint32_t hw_f = 0u, sw = 0u;
			bool is_f = true;
			az_map_vertex_format(va->format, &hw_f, &sw, &is_f);
			const bool is_const = (vl->step_function == 0u);
			const bool inst = (vl->step_function == 2u) || is_const;
			const uint32_t step_rate = is_const ? 0u : (inst ? vl->step_rate : 0u);
			az_cmd_emit_dw(gpu,
			    ((uint32_t)fetch_idx_for_buf[bi] & 0x1fu) |
			    ((va->offset & 0xfffu) << 5) |
			    (inst ? (1u << 17) : 0u) |
			    ((hw_f & 0xffu) << 20) |
			    ((sw & 0x3u) << 28) |
			    (1u << 30) |
			    (is_f ? (1u << 31) : 0u));
			az_cmd_emit_dw(gpu, step_rate);
		}
	}
	layout->fetch_count = fetch_cnt;
	layout->decode_count = decode_cnt;
}

static int
az_emit_3d_vertex_input(az_batch_ctx_t *ctx, const az_compiled_shader_t *vs,
    const az_render_pso_desc_t *pdesc, const az_stage_bindings_t *vs_bind,
    uint32_t present_mask, uint32_t changed_slots, az_vfd_layout_t *layout)
{
	if (pdesc == NULL || !pdesc->has_vertex_desc || vs_bind == NULL) return 0;
	az_gpu_t *gpu = az_batch_gpu(ctx);
	const uint32_t seq = az_batch_get_flush_seq(ctx);
	const bool rebuild = !layout->valid || layout->flush_seq != seq ||
	    ((layout->present_mask ^ present_mask) & layout->referenced_mask) != 0u;
	if (rebuild) {
		az_emit_vfd_layout(gpu, vs, pdesc, present_mask, layout);
		layout->present_mask = present_mask;
		layout->flush_seq = seq;
		layout->valid = true;
	}
	int rc;
	for (uint32_t f = 0; f < layout->fetch_count; f++) {
		const uint32_t s = layout->slots[f];
		if (!rebuild && !(changed_slots & (1u << s))) continue;
		const az_slot_buf_t *sb = &vs_bind->bufs[s];
		uint64_t biova = 0ULL;
		uint32_t bsz = 0u;
		if (sb->kind == AZ_BIND_BUFFER && sb->ptr != NULL) {
			az_buf_t *b = (az_buf_t *)sb->ptr;
			if ((rc = az_batch_add_bo_rw(ctx, b->bo.handle, false)) != 0) return rc;
			az_batch_touch_buf(ctx, b);
			biova = b->bo.iova + sb->offset;
			bsz = (uint32_t)((b->length > sb->offset) ? (b->length - sb->offset) : 0ULL);
		} else if (sb->kind == AZ_BIND_INLINE_BYTES && sb->ptr != NULL && sb->length > 0u) {
			if ((rc = az_batch_upload_inline(ctx, sb->ptr, sb->length, true, &biova)) != 0) return rc;
			bsz = sb->length;
		}
		const bool valid_stride = (s < AZ_MAX_VERTEX_LAYOUTS && pdesc->layouts[s].step_function != 0u &&
		    !(pdesc->layouts[s].step_function == 2u && pdesc->layouts[s].step_rate == 0u));
		const uint32_t stride = valid_stride ? (pdesc->layouts[s].stride & 0xfffu) : 0u;
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_VFD_FETCH_BASE(f), 4u));
		az_cmd_emit_qw(gpu, biova);
		az_cmd_emit_dw(gpu, bsz);
		az_cmd_emit_dw(gpu, stride);
	}
	if (rebuild) {
		/* Interleaved attributes need a decode count, not a distinct buffer count. */
		uint32_t count = layout->decode_count & 0x3fu;
		az_emit32(gpu, AZ_REG_VFD_CONTROL_0, count | (count << 8));
	}
	return 0;
}

/* ---- 3D RenderPass 命令流重放器 + Sysmem/GMEM 安全双模执行入口 ---- */

/* The sysmem-only backend has no GMEM path to compare. The full backend
 * supplies the same attachment and padding checks used by its tile planner. */
__attribute__((weak)) bool
az_gmem_small_tune_candidate(const az_cmd_begin_render_pass_t *rp)
{
	(void)rp;
	return false;
}

__attribute__((weak)) int
az_exec_render_pass_gmem(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, uint32_t draw_count,
    const az_gmem_exec_opts_t *opts, bool *out_fallback_sysmem)
{
	(void)ctx;
	(void)rp;
	(void)cmds;
	(void)cmd_count;
	(void)draw_count;
	(void)opts;
	if (out_fallback_sysmem != NULL) *out_fallback_sysmem = true;
	return 0;
}

static bool
az_rp_needs_gmem_clear(const az_cmd_begin_render_pass_t *rp)
{
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		az_tex_t *t = att->tex;
		if (t == NULL || att->load_action != AZ_MTL_LOAD_CLEAR || att->level >= t->layout.mip_count) {
			continue;
		}
		const az_tex_mip_layout_t *mip = &t->layout.mips[att->level];
		if (t->layout.fmt.block_bytes != 4u || (mip->row_bytes & 63u) != 0u) {
			return true;
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.load_action == AZ_MTL_LOAD_CLEAR && rp->depth.level < rp->depth.tex->layout.mip_count) {
		az_tex_t *dt = rp->depth.tex;
		const az_tex_mip_layout_t *dm = &dt->layout.mips[rp->depth.level];
		if (dt->layout.fmt.block_bytes != 4u || dt->layout.has_separate_stencil || (dm->row_bytes & 63u) != 0u) {
			return true;
		}
	}
	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL &&
	    rp->stencil.load_action == AZ_MTL_LOAD_CLEAR) {
		return true;
	}
	return false;
}

static bool
az_rp_needs_msaa_gmem(const az_cmd_begin_render_pass_t *rp)
{
	if (rp->sample_count > 1u) return true;
	for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) != 0u && rp->colors[i].tex != NULL &&
		    rp->colors[i].tex->desc.sample_count > 1u) {
			return true;
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.tex->desc.sample_count > 1u) {
		return true;
	}
	return false;
}

static int
az_emit_fs_null_tex_driver_params(az_batch_ctx_t *ctx, const az_compiled_shader_t *fs,
    const az_stage_bindings_t *fs_bind)
{
	if (fs == NULL || fs->driver_params_offset_vec4 < 0 ||
	    fs->num_driver_params <= AZ_FS_DP_NULL_TEX_MASK_DW) {
		return 0;
	}
	uint32_t null_mask = 0u;
	for (uint32_t k = 0u; k < 32u; k++) {
		if (k >= AZ_MAX_TEXTURE_SLOTS || fs_bind == NULL || fs_bind->texs[k] == NULL) {
			null_mask |= (1u << k);
		}
	}
	uint32_t dp[8];
	memset(dp, 0, sizeof(dp));
	dp[AZ_FS_DP_NULL_TEX_MASK_DW] = null_mask;

	int rc = az_batch_reserve_dw(ctx, 16u);
	if (rc != 0) return rc;
	az_gpu_t *gpu = az_batch_gpu(ctx);
	az_cmd_emit_pkt7(gpu, AZ_PM4_LOAD_STATE6_FRAG, 3u + 8u);
	az_cmd_emit_dw(gpu, az_hw_load_state6_0((uint32_t)fs->driver_params_offset_vec4,
	    AZ_ST6_CONSTANTS, AZ_SS6_DIRECT, AZ_SB6_FS_SHADER, 2u));
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dwords(gpu, dp, 8u);
	return 0;
}

static void
az_emit_sysmem_3d_epilogue(az_batch_ctx_t *ctx)
{
	if (az_batch_reserve_dw(ctx, 16u) == 0) {
		az_gpu_t *gpu = az_batch_gpu(ctx);
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
		az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
		az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
		az_cmd_emit_event(gpu, AZ_EV_CACHE_FLUSH7);
		az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
		az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	}
}

static uint32_t
az_sysmem_draw_est_dw(const az_compiled_shader_t *vs, const az_compiled_shader_t *fs)
{
	uint32_t dw = 2048u;
	if (vs != NULL) {
		dw += ((vs->num_immediates + 3u) & ~3u) + vs->num_ubo_ranges * 6u;
	}
	if (fs != NULL) {
		dw += ((fs->num_immediates + 3u) & ~3u) + fs->num_ubo_ranges * 6u;
	}
	return dw;
}

/* State belongs to one recorded draw list. Its first direct draw writes
 * every input even when the list will be replayed on several GMEM tiles. */
typedef struct {
	bool valid;
	uint32_t flush_seq;
	uint32_t restart_bits;
	uint32_t vertex_base;
	uint32_t first_instance;
} az_direct_draw_state_t;

static void
az_emit_direct_draw_state(az_gpu_t *gpu, az_direct_draw_state_t *last, uint32_t seq,
    uint32_t restart_bits, uint32_t vertex_base, uint32_t first_instance)
{
	const bool known = last->valid && last->flush_seq == seq;
	const bool indexed = restart_bits != 0u;
	if (!known || (last->restart_bits != 0u) != indexed) {
		az_emit32(gpu, AZ_REG_VPC_PRIMITIVE_CNTL_0, indexed ? 1u : 0u);
		az_emit32(gpu, AZ_REG_PC_PRIMITIVE_CNTL_0, indexed ? 1u : 0u);
	}
	if (indexed && (!known || last->restart_bits != restart_bits))
		az_emit32(gpu, AZ_REG_PC_RESTART_INDEX, restart_bits == 32u ? UINT32_MAX : UINT16_MAX);
	if (!known || last->vertex_base != vertex_base)
		az_emit32(gpu, AZ_REG_VFD_INDEX_OFFSET, vertex_base);
	if (!known || last->first_instance != first_instance)
		az_emit32(gpu, AZ_REG_VFD_INSTANCE_START_OFFSET, first_instance);
	last->valid = true;
	last->flush_seq = seq;
	last->restart_bits = restart_bits;
	last->vertex_base = vertex_base;
	last->first_instance = first_instance;
}

static void
az_note_scratch_reader(az_tile_draw_tail_t *tail, const az_scissor_desc_t *sc, uint32_t end_dw)
{
	for (uint32_t y = 0u; y < tail->scratch_rows; ++y) {
		const uint32_t top = y * tail->tile_height;
		if (!sc->height || (uint64_t)sc->y + sc->height <= top || sc->y >= top + tail->tile_height) continue;
		for (uint32_t x = 0u; x < tail->scratch_cols; ++x) {
			const uint32_t left = x * tail->tile_width;
			if (sc->width && (uint64_t)sc->x + sc->width > left && sc->x < left + tail->tile_width)
				tail->last_scratch_read[y * tail->scratch_cols + x] = end_dw;
		}
	}
}

static void
az_note_draw_end(az_tile_draw_tail_t *tail, const az_scissor_desc_t *sc,
    uint32_t packet_dw, uint32_t end_dw, uint32_t fb_w, uint32_t fb_h, bool only_scratch)
{
	const bool full = !sc->x && !sc->y && sc->width >= fb_w && sc->height >= fb_h;
	if (tail->collect_cuts && (!full || only_scratch) && packet_dw < end_dw) {
		uint32_t n = tail->cut_count;
		/* An exact packet boundary matters: even a single state word
		 * between draws must remain visible to every following draw. */
		if (n && !only_scratch && !tail->cuts[n - 1u].only_scratch && tail->cuts[n - 1u].end_dw == packet_dw &&
		    !memcmp(&tail->cuts[n - 1u].scissor, sc, sizeof(*sc))) {
			tail->cuts[n - 1u].end_dw = end_dw;
			tail->cuts[n - 1u].draws++;
		} else if (n < AZ_TILE_DRAW_CUTS) {
			tail->cuts[n].scissor = *sc;
			tail->cuts[n].first_dw = packet_dw;
			tail->cuts[n].end_dw = end_dw;
			tail->cuts[n].draws = 1u;
			tail->cuts[n].only_scratch = only_scratch;
			tail->cut_count++;
		}
	}
	if (full) {
		tail->prefix_dw = end_dw;
		tail->count = 0;
		tail->next = 0;
		return;
	}
	uint32_t slot = tail->next;
	if (tail->count) {
		uint32_t last = (slot + AZ_TILE_TAIL_RUNS - 1u) % AZ_TILE_TAIL_RUNS;
		if (!memcmp(&tail->runs[last].scissor, sc, sizeof(*sc))) {
			tail->runs[last].end_dw = end_dw;
			return;
		}
	}
	if (tail->count == AZ_TILE_TAIL_RUNS)
		tail->prefix_dw = tail->runs[slot].end_dw;
	else
		tail->count++;
	tail->runs[slot].scissor = *sc;
	tail->runs[slot].end_dw = end_dw;
	tail->next = (slot + 1u) % AZ_TILE_TAIL_RUNS;
}

/* The caller has a single scissor and a framebuffer smaller than 0x4000
 * in both dimensions. The screen scissor can still contain UINT32_MAX. */
static bool
az_limit_tile_draw(const az_scissor_desc_t *sc, const az_scissor_desc_t *vp,
    uint32_t fb_w, uint32_t fb_h, az_scissor_desc_t *result)
{
	*result = *sc;
	if (!sc->width || !sc->height || sc->x >= fb_w || sc->y >= fb_h) return false;
	const uint32_t right = sc->width < fb_w-sc->x ? sc->x+sc->width : fb_w;
	const uint32_t bottom = sc->height < fb_h-sc->y ? sc->y+sc->height : fb_h;
	const uint32_t vx1 = vp->x + vp->width, vy1 = vp->y + vp->height;
	if (vp->x <= sc->x && vp->y <= sc->y && vx1 >= right && vy1 >= bottom) return false;
	const uint32_t x0 = sc->x > vp->x ? sc->x : vp->x;
	const uint32_t y0 = sc->y > vp->y ? sc->y : vp->y;
	const uint32_t x1 = right < vx1 ? right : vx1;
	const uint32_t y1 = bottom < vy1 ? bottom : vy1;
	*result = (az_scissor_desc_t){x0, y0, x1 > x0 ? x1-x0 : 0u, y1 > y0 ? y1-y0 : 0u};
	return true;
}

static int
az_replay_3d_cmd_list(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, bool lazy_begin_sysmem,
    const az_fb_read_ctx_t *fb_ctx, bool *out_sysmem_started)
{
	int rc = 0;
	az_render_pso_t *pso = NULL;
	const az_compiled_shader_t *vs = NULL;
	const az_compiled_shader_t *fs = NULL;
	const az_stage_linkage_t *link = NULL;
	const az_render_pso_desc_t *pdesc = NULL;

	az_viewport_desc_t vps[AZ_MAX_VIEWPORTS];
	memset(vps, 0, sizeof(vps));
	vps[0].width = (double)(rp->width > 0u ? rp->width : 1u);
	vps[0].height = (double)(rp->height > 0u ? rp->height : 1u);
	vps[0].zfar = 1.0;
	uint32_t vp_cnt = 1u;

	az_scissor_desc_t scs[AZ_MAX_SCISSORS];
	memset(scs, 0, sizeof(scs));
	scs[0].width = rp->width > 0u ? rp->width : 1u;
	scs[0].height = rp->height > 0u ? rp->height : 1u;
	uint32_t sc_cnt = 1u;
	const bool track_tile_draws = fb_ctx != NULL && fb_ctx->draw_tail != NULL;
	az_scissor_desc_t viewport_clip = scs[0], tile_draw_clip = scs[0];
	bool viewport_limited = false;
	uint32_t limited_draws = 0u;
	uint32_t clipped_scratch = 0u;

	az_raster_ds_state_t rds;
	memset(&rds, 0, sizeof(rds));
	rds.winding = 0u; /* Clockwise */
	rds.line_width = 1.0f;

	az_stage_bindings_t vs_bind, fs_bind;
	memset(&vs_bind, 0, sizeof(vs_bind));
	memset(&fs_bind, 0, sizeof(fs_bind));

	bool sysmem_started = false;
	bool pso_varies_by_draw = false;
	bool prog_dirty = true;
	bool dyn_dirty = true;
	bool viewport_dirty = false, scissor_dirty = false;
	uint32_t changed_vertex_slots = 0u;
	bool vs_bind_dirty = true;
	bool fs_bind_dirty = true;
	uint32_t vs_buffer_mask = UINT32_MAX, fs_buffer_mask = UINT32_MAX;
	/* Valid until a new FS binding, pipeline, specialization or IB. The
	 * per-draw dependency test still runs even when descriptors are reused. */
	az_stage_bindings_t fb_bind;
	uint32_t bound_fb_mask = 0u;
	uint32_t pending_external_writes = 0u;
	const bool is_gmem_fb = (fb_ctx != NULL && fb_ctx->is_gmem);
	const bool independent_planes = is_gmem_fb && rp->color_mask == 3u &&
	    rp->sample_count == 1u && !rp->has_depth_stencil && !rp->visibility_buf &&
	    rp->colors[0].tex && rp->colors[1].tex && !rp->colors[0].tex->is_memoryless &&
	    rp->colors[1].tex->is_memoryless && !rp->colors[1].tex->bo_handle &&
	    fb_ctx->color_gmem_off[0] != fb_ctx->color_gmem_off[1];
	bool initial_color0 = independent_planes && fb_ctx->color0_ready_at_tile_start;
	uint32_t synchronized_planes = initial_color0 ? 1u : 0u;
	uint32_t independent_reads = 0u, initial_reads = 0u;
	az_screen_sample_t *sample = is_gmem_fb ? fb_ctx->screen_sample : NULL;
	az_sample_box_t sample_pending[2] = {{0}};
	az_fb_read_ctx_t sys_fb_ctx;
	memset(&sys_fb_ctx, 0, sizeof(sys_fb_ctx));
	sys_fb_ctx.rp = rp;
	sys_fb_ctx.is_gmem = false;
	const az_fb_read_ctx_t *eff_fb_ctx = is_gmem_fb ? fb_ctx : &sys_fb_ctx;
	uint32_t cur_sc_cntl = 2u;
	uint32_t last_seq = az_batch_get_flush_seq(ctx);
	az_direct_draw_state_t direct_state = {0};
	az_vfd_layout_t vertex_layout = {0};
	az_fs_table_cache_t fs_tables;
	uint32_t vertex_present_mask = 0u;

	for (uint32_t idx = 0; rc == 0 && idx < cmd_count; idx++) {
		const az_cmd_hdr_t *h = cmds[idx];
		if (h == NULL) continue;
		switch (h->op) {
		case AZ_OP_BIND_RENDER_PSO: {
			const az_cmd_bind_render_pso_t *p = (const az_cmd_bind_render_pso_t *)h;
			if (p->pso != pso) {
				pso = p->pso;
				vs = NULL; fs = NULL; link = NULL; pdesc = NULL;
				az_query_render_pso(pso, &vs, &fs, &link, &pdesc);
				if (fb_ctx && fb_ctx->binning_only) fs = NULL;
				pso_varies_by_draw = az_render_pso_varies_by_draw(pso);
				prog_dirty = true;
				dyn_dirty = true;
				vs_bind_dirty = true;
				fs_bind_dirty = true;
				bound_fb_mask = 0u;
			}
			break;
		}
		case AZ_OP_SET_VIEWPORT: {
			const az_cmd_set_viewport_t *v = (const az_cmd_set_viewport_t *)h;
			uint32_t n = v->count <= AZ_MAX_VIEWPORTS ? v->count : AZ_MAX_VIEWPORTS;
			if (n > 0u && (n != vp_cnt || memcmp(vps, v->viewports, n * sizeof(*vps)) != 0)) {
				memcpy(vps, v->viewports, n * sizeof(*vps));
				vp_cnt = n;
				viewport_dirty = true;
			}
			break;
		}
		case AZ_OP_SET_SCISSOR: {
			const az_cmd_set_scissor_t *s = (const az_cmd_set_scissor_t *)h;
			uint32_t n = s->count <= AZ_MAX_SCISSORS ? s->count : AZ_MAX_SCISSORS;
			if (n > 0u && (sc_cnt != n || memcmp(scs, s->scissors, n * sizeof(*scs)) != 0)) {
				memcpy(scs, s->scissors, n * sizeof(*scs));
				sc_cnt = n;
				scissor_dirty = true;
			}
			break;
		}
		case AZ_OP_SET_RASTER_DS: {
			const az_cmd_set_raster_ds_t *r = (const az_cmd_set_raster_ds_t *)h;
			rds = r->state;
			dyn_dirty = true;
			break;
		}
		case AZ_OP_SET_BINDINGS: {
			const az_cmd_set_bindings_t *sb = (const az_cmd_set_bindings_t *)h;
			for (uint32_t i = 0; i < sb->count; i++) {
				const az_bind_entry_t *e = &sb->entries[i];
				az_stage_bindings_t *dst = (e->stage == AZ_BIND_STAGE_VERTEX) ? &vs_bind : &fs_bind;
				const bool buffer_only = e->slot < AZ_MAX_BUFFER_SLOTS &&
				    (e->kind == AZ_BIND_BUFFER || e->kind == AZ_BIND_INLINE_BYTES ||
				     (e->kind == AZ_BIND_NONE && e->length == AZ_BIND_BUFFER));
				if (e->stage == AZ_BIND_STAGE_VERTEX) {
					if (!buffer_only || (vs_buffer_mask & (1u << e->slot))) vs_bind_dirty = true;
				} else if (e->stage == AZ_BIND_STAGE_FRAGMENT) {
					if (!buffer_only || (fs_buffer_mask & (1u << e->slot))) {
						fs_bind_dirty = true;
						bound_fb_mask = 0u;
					}
				} else continue;

				az_pm4_apply_bind_entry(dst, e);
				if (e->stage == AZ_BIND_STAGE_VERTEX && e->slot < AZ_MAX_BUFFER_SLOTS &&
				    (e->kind == AZ_BIND_BUFFER || e->kind == AZ_BIND_INLINE_BYTES ||
				     (e->kind == AZ_BIND_NONE && (e->length == 0u || e->length == AZ_BIND_BUFFER)))) {
					const az_slot_buf_t *slot = &vs_bind.bufs[e->slot];
					bool present = slot->ptr != NULL &&
					    ((slot->kind == AZ_BIND_BUFFER && slot->offset < ((const az_buf_t *)slot->ptr)->length) ||
					     (slot->kind == AZ_BIND_INLINE_BYTES && slot->length != 0u));
					uint32_t bit = 1u << e->slot;
					if (present) vertex_present_mask |= bit;
					else vertex_present_mask &= ~bit;
					changed_vertex_slots |= bit;
				}
			}
			break;
		}
		case AZ_OP_DRAW:
		case AZ_OP_DRAW_INDEXED:
		case AZ_OP_DRAW_INDIRECT: {
			if (h->op == AZ_OP_DRAW) {
				const az_cmd_draw_t *d = (const az_cmd_draw_t *)h;
				if (d->vertex_count == 0u || d->instance_count == 0u) break;
			} else if (h->op == AZ_OP_DRAW_INDEXED) {
				const az_cmd_draw_indexed_t *d = (const az_cmd_draw_indexed_t *)h;
				if (d->index_count == 0u || d->instance_count == 0u) break;
				if (d->index_buf == NULL || d->index_offset >= d->index_buf->length) {
					rc = -EINVAL;
					break;
				}
			}
			if (pso != NULL && pso_varies_by_draw) {
				const az_compiled_shader_t *t_vs = NULL, *t_fs = NULL;
				const az_stage_linkage_t *t_link = NULL;
				const az_render_pso_desc_t *t_desc = NULL;
				az_query_render_pso_spec(pso, &fs_bind, &t_vs, &t_fs, &t_link, &t_desc);
				if (fb_ctx && fb_ctx->binning_only) t_fs = NULL;
				if (t_vs != vs || t_fs != fs || t_link != link) {
					if (t_vs != vs) vs_bind_dirty = true;
					vs = t_vs;
					fs = t_fs;
					link = t_link;
					pdesc = t_desc;
					prog_dirty = true;
					dyn_dirty = true;
					fs_bind_dirty = true;
					bound_fb_mask = 0u;
				}
			}
			if (vs == NULL) {
				az_set_last_error("3D draw with no compiled VS IR3 shader");
				rc = -EINVAL;
				break;
			}
			/* Sysmem 单笔 Draw 原子保底：严禁在 THREAD_CONTROL=BR_ONLY 中途绕回拆分 IB1 */
			if (lazy_begin_sysmem) {
				uint32_t est_dw = az_sysmem_draw_est_dw(vs, fs);
				const uint32_t cap_dw = az_batch_gpu(ctx)->cmd_cap_dw;
				if (cap_dw > 64u && est_dw > cap_dw / 2u) est_dw = cap_dw / 2u;
				if (az_batch_needs_flush_for(ctx, est_dw)) {
					if (sysmem_started) {
						az_emit_sysmem_3d_epilogue(ctx);
					}
					rc = az_batch_flush(ctx, NULL);
					if (rc != 0) break;
					sysmem_started = false;
					prog_dirty = true;
					dyn_dirty = true;
					vs_bind_dirty = true;
					fs_bind_dirty = true;
					bound_fb_mask = 0u;
					pending_external_writes = 0u;
					cur_sc_cntl = 2u;
					last_seq = az_batch_get_flush_seq(ctx);
				}
				rc = az_batch_reserve_dw(ctx, est_dw);
				if (rc != 0) break;
				const uint32_t cur_seq = az_batch_get_flush_seq(ctx);
				if (cur_seq != last_seq) {
					sysmem_started = false;
					prog_dirty = true;
					dyn_dirty = true;
					vs_bind_dirty = true;
					fs_bind_dirty = true;
					bound_fb_mask = 0u;
					pending_external_writes = 0u;
					cur_sc_cntl = 2u;
					last_seq = cur_seq;
				}
			}
			if (lazy_begin_sysmem && !sysmem_started) {
				rc = az_begin_sysmem_3d(ctx, rp);
				if (rc != 0) break;
				sysmem_started = true;
				cur_sc_cntl = 2u;
			}
			if (prog_dirty) {
				fs_tables.tex_count = 0u;
				fs_tables.samp_count = 0u;
				direct_state.valid = false;
				vertex_layout.valid = false;
				rc = az_emit_3d_program_and_linkage(ctx, vs, fs, link);
				if (rc != 0) break;
				prog_dirty = false;
			}
			/* State starts empty on each replay and after every IB wrap.
			 * A UI clip or a new vertex offset can otherwise replay all
			 * raster, blend and depth registers on every GMEM tile. */
			const bool vertex_input_dirty = pdesc && pdesc->has_vertex_desc && changed_vertex_slots &&
			    (!vertex_layout.valid || vertex_layout.flush_seq != az_batch_get_flush_seq(ctx) ||
			     (changed_vertex_slots & vertex_layout.referenced_mask) != 0u);
			if (dyn_dirty || viewport_dirty || scissor_dirty || vertex_input_dirty) {
				if (dyn_dirty) {
					rc = az_emit_3d_dynamic_states(ctx, rp, fs, pdesc, vps, vp_cnt, scs, sc_cnt, &rds,
					    track_tile_draws ? &viewport_clip : NULL,
					    (fb_ctx != NULL && fb_ctx->binning_only));
				} else {
					/* Viewport transform, viewport scissor, GRAS/RB depth clamps and guardband.
					 * Vertex fetch owns a separate reservation when updated together. */
					uint32_t reserve = vertex_input_dirty ? 344u : 0u;
					if (viewport_dirty) reserve += 9u + 10u * vp_cnt;
					if (scissor_dirty) reserve += 1u + 2u * sc_cnt;
					rc = az_batch_reserve_dw(ctx, reserve);
					if (rc == 0 && viewport_dirty)
						az_emit_3d_viewports(az_batch_gpu(ctx), rp, vps, vp_cnt, rds.depth_clip_mode == 1u,
						    track_tile_draws ? &viewport_clip : NULL);
					if (rc == 0 && scissor_dirty) az_emit_3d_scissors(az_batch_gpu(ctx), scs, sc_cnt);
				}
				if (rc == 0 && (dyn_dirty || vertex_input_dirty))
					rc = az_emit_3d_vertex_input(ctx, vs, pdesc, &vs_bind, vertex_present_mask,
					    dyn_dirty ? UINT32_MAX : changed_vertex_slots, &vertex_layout);
				if (rc != 0) break;
				if (track_tile_draws && (dyn_dirty || viewport_dirty || scissor_dirty))
					viewport_limited = az_limit_tile_draw(&scs[0], &viewport_clip,
					    rp->width, rp->height, &tile_draw_clip);
				dyn_dirty = viewport_dirty = scissor_dirty = false;
			}
			changed_vertex_slots = 0u;
			const bool update_vs = vs_bind_dirty, update_fs = fs_bind_dirty;
			az_stage_buffers_t vs_buffers, fs_buffers;
			if (vs_bind_dirty) {
				rc = az_pm4_emit_stage_bindings_ex(ctx, AZ_BIND_STAGE_VERTEX, &vs_bind, vs,
				    NULL, NULL, &vs_buffers);
				if (rc != 0) break;
				vs_buffer_mask = vs_buffers.slot_mask;
				vs_bind_dirty = false;
			}
			const bool draw_uses_fb = (fs != NULL && (fs->fb_read || fs->fbfetch_targets_mask != 0u));
			uint32_t cur_fb_read_mask = bound_fb_mask;
			uint32_t cur_mrt_write_mask = 0u;
			bool sampled_sync = false;
			if (fs != NULL) {
				const uint32_t out_n = (fs->num_color_outputs <= AZ_MAX_COLOR_ATTACHMENTS)
				    ? fs->num_color_outputs : AZ_MAX_COLOR_ATTACHMENTS;
				for (uint32_t ci = 0u; ci < out_n; ci++) {
					if (fs->color_regid[ci] < AZ_A7XX_REGID_NONE &&
					    (rp->color_mask & (1u << ci)) != 0u &&
					    (pdesc == NULL ||
					     (pdesc->colors[ci].pixel_format != 0u && pdesc->colors[ci].write_mask != 0u))) {
						cur_mrt_write_mask |= (1u << ci);
					}
				}
			}
			if (fs != NULL && (fs_bind_dirty || draw_uses_fb)) {
				if (draw_uses_fb && fs_bind_dirty) {
					for (uint32_t slot = 0u; slot < AZ_IR3_MAX_TEX_SLOTS && slot < AZ_MAX_TEXTURE_SLOTS; slot++) {
						if (fs->tex_slots[slot].fb_target > 0u) {
							uint32_t cidx = (uint32_t)(fs->tex_slots[slot].fb_target - 1u);
							if (cidx < AZ_MAX_COLOR_ATTACHMENTS && (rp->color_mask & (1u << cidx)) != 0u &&
							    rp->colors[cidx].tex != NULL) {
								if (!cur_fb_read_mask) fb_bind = fs_bind;
								fb_bind.texs[slot] = rp->colors[cidx].tex;
								cur_fb_read_mask |= (1u << cidx);
							}
						}
					}
				}
				/*
				 * GMEM fb_read 精准跨目标写-读依赖屏障：
				 *   1) 前序普通 NO_FLUSH Draw 写过本 Draw 要读取的附件 -> 发 1 次片上 CCU/UCHE 同步；
				 *   2) 跨附件切换 (如 Draw A 读 color[0] 写 color[1] -> Draw B 读 color[1]) -> 发 1 次片上同步防 UCHE 旧行脏读；
				 *   3) 连续同附件自读自写 (如 [[color(0)]] -> color[0]) 靠硬件 FLUSH_PER_OVERLAP 零 WFI 流水。
				 */
				const bool gmem_need_fb_sync = is_gmem_fb &&
				    (pending_external_writes & cur_fb_read_mask) != 0u;
				sampled_sync = gmem_need_fb_sync;
				if (cur_fb_read_mask && (lazy_begin_sysmem || gmem_need_fb_sync)) {
					rc = az_batch_reserve_dw(ctx, 8u);
					if (rc != 0) break;
					az_gpu_t *fgpu = az_batch_gpu(ctx);
					az_cmd_emit_event(fgpu, AZ_EV_CCU_CLEAN_COLOR);
					az_cmd_emit_event(fgpu, AZ_EV_CACHE_INVALIDATE7);
					az_cmd_emit_pkt7(fgpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
					pending_external_writes = 0u;
					if (independent_planes) synchronized_planes = rp->color_mask;
					initial_color0 = false;
				}
				if (fs_bind_dirty) {
					const az_stage_bindings_t *bindings = cur_fb_read_mask ? &fb_bind : &fs_bind;
					rc = az_pm4_emit_stage_bindings_ex(ctx, AZ_BIND_STAGE_FRAGMENT,
					    bindings, fs, eff_fb_ctx, &fs_tables, &fs_buffers);
					if (rc != 0) break;
					rc = az_emit_fs_null_tex_driver_params(ctx, fs, bindings);
					if (rc != 0) break;
					fs_buffer_mask = fs_buffers.slot_mask;
					fs_bind_dirty = false;
					bound_fb_mask = cur_fb_read_mask;
				}
			} else {
				fs_bind_dirty = false;
			}
			if (update_vs || (fs != NULL && update_fs)) {
				rc = az_pm4_emit_gfx_uavs(ctx, &vs_bind, vs, update_vs ? &vs_buffers : NULL,
				    cur_fb_read_mask ? &fb_bind : &fs_bind, fs, (fs != NULL && update_fs) ? &fs_buffers : NULL);
				if (rc != 0) break;
			}

			az_gpu_t *gpu = az_batch_gpu(ctx);
			rc = az_batch_reserve_dw(ctx, 56u);
			if (rc != 0) break;

			/* 对齐 a6xx.xml:1706-1730 / fd6_emit.cc:525-542:
			 * GMEM fb_read 用 FLUSH_PER_OVERLAP (3 << 3)，Sysmem fb_read 用 FLUSH_PER_OVERLAP_AND_OVERWRITE (1 << 3) */
			const uint32_t fb_prim_mode = is_gmem_fb ? (3u << 3) : (1u << 3);
			/* A completed clean/invalidate/WFI makes the input plane readable.
			 * If this draw writes only the other GMEM plane, overlapping
			 * primitives cannot change its input. Subsequent writes end the proof. */
			const bool independent_read = independent_planes && draw_uses_fb && pdesc &&
			    cur_fb_read_mask && cur_fb_read_mask == fs->fbfetch_targets_mask &&
			    (cur_fb_read_mask & ~synchronized_planes) == 0u && cur_mrt_write_mask &&
			    !(cur_fb_read_mask & cur_mrt_write_mask) && !fs->dual_src_blend &&
			    !vs->writes_memory && !fs->writes_memory && !vs->num_uavs && !fs->num_uavs;
			independent_reads += independent_read;
			initial_reads += independent_read && initial_color0 && cur_fb_read_mask == 1u;
			const uint32_t want_sc_cntl = 2u | ((draw_uses_fb && !independent_read) ? fb_prim_mode : 0u);
			if (want_sc_cntl != cur_sc_cntl) {
				az_emit32(gpu, AZ_REG_GRAS_SC_CNTL, want_sc_cntl);
				cur_sc_cntl = want_sc_cntl;
			}

			/* 上传 VS driver_params (dp[0..4]: draw_id, vtxid_base, instid_base, vtxcnt_max, is_indexed_draw) */
			if (vs->driver_params_offset_vec4 >= 0 && vs->num_driver_params > 0u) {
				uint32_t dp[8];
				memset(dp, 0, sizeof(dp));
				if (h->op == AZ_OP_DRAW) {
					const az_cmd_draw_t *d = (const az_cmd_draw_t *)h;
					dp[1] = d->vertex_start;
					dp[2] = d->base_instance;
					dp[3] = d->vertex_count;
					dp[4] = 0u;
				} else if (h->op == AZ_OP_DRAW_INDEXED) {
					const az_cmd_draw_indexed_t *d = (const az_cmd_draw_indexed_t *)h;
					const uint32_t elem_sz = (d->index_type == 1u) ? 4u : 2u;
					const uint32_t max_idx = (uint32_t)((d->index_buf->length - d->index_offset) / elem_sz);
					dp[1] = (uint32_t)d->base_vertex;
					dp[2] = d->base_instance;
					dp[3] = max_idx;
					dp[4] = 1u;
				} else {
					const az_cmd_draw_indirect_t *d = (const az_cmd_draw_indirect_t *)h;
					dp[4] = d->is_indexed ? 1u : 0u;
				}
				uint32_t units = (vs->num_driver_params + 3u) >> 2;
				if (units > 2u) units = 2u;
				az_cmd_emit_pkt7(gpu, AZ_PM4_LOAD_STATE6_GEOM, 3u + units * 4u);
				az_cmd_emit_dw(gpu, az_hw_load_state6_0((uint32_t)vs->driver_params_offset_vec4,
				    AZ_ST6_CONSTANTS, AZ_SS6_DIRECT, AZ_SB6_VS_SHADER, units));
				az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_dwords(gpu, dp, units * 4u);
			}

			/* The next draw must reinstall its own screen scissor even when
			 * the Metal encoder has left the original scissor unchanged. */
			if (is_gmem_fb && fb_ctx->scratch_read_scissor && sc_cnt == 1u &&
			    cur_mrt_write_mask == 2u && !(cur_fb_read_mask & 2u)) {
				az_scissor_desc_t clip;
				if (az_limit_tile_draw(&scs[0], fb_ctx->scratch_read_scissor,
				    rp->width, rp->height, &clip) && clip.width && clip.height) {
					rc = az_batch_reserve_dw(ctx, 3u);
					if (rc != 0) break;
					az_emit_3d_scissors(az_batch_gpu(ctx), &clip, 1u);
					scissor_dirty = true;
					clipped_scratch++;
				}
			}
			uint32_t packet_dw = UINT32_MAX;
			if (h->op == AZ_OP_DRAW) {
				const az_cmd_draw_t *d = (const az_cmd_draw_t *)h;
				az_emit_direct_draw_state(gpu, &direct_state, az_batch_get_flush_seq(ctx),
				    0u, d->vertex_start, d->base_instance);
				const uint32_t init = (az_map_primtype(d->primitive) & 0x3fu) |
				                      (2u << 6) | /* DI_SRC_SEL_AUTO_INDEX */
				                      (1u << 8);  /* USE_VISIBILITY (overridden) */
				packet_dw = gpu->cmd_head_dw;
				az_cmd_emit_pkt7(gpu, AZ_PM4_DRAW_INDX_OFFSET, 3u);
				az_cmd_emit_dw(gpu, init);
				az_cmd_emit_dw(gpu, d->instance_count);
				az_cmd_emit_dw(gpu, d->vertex_count);
			} else if (h->op == AZ_OP_DRAW_INDEXED) {
				const az_cmd_draw_indexed_t *d = (const az_cmd_draw_indexed_t *)h;
				if (d->index_buf == NULL) { rc = -EINVAL; break; }
				if ((rc = az_batch_add_bo_rw(ctx, d->index_buf->bo.handle, false)) != 0) break;
				az_batch_touch_buf(ctx, d->index_buf);
				const uint64_t ib_iova = d->index_buf->bo.iova + d->index_offset;
				const uint32_t elem_sz = (d->index_type == 1u) ? 4u : 2u;
				const uint32_t max_idx = (uint32_t)((d->index_buf->length > d->index_offset)
				    ? ((d->index_buf->length - d->index_offset) / elem_sz) : 0ULL);
				const uint32_t hw_idx_sz = (d->index_type == 1u) ? 2u : 1u; /* 16-bit=1, 32-bit=2 */
				az_emit_direct_draw_state(gpu, &direct_state, az_batch_get_flush_seq(ctx),
				    d->index_type == 1u ? 32u : 16u, (uint32_t)d->base_vertex, d->base_instance);
				const uint32_t init = (az_map_primtype(d->primitive) & 0x3fu) |
				                      (0u << 6) | /* DI_SRC_SEL_DMA */
				                      (1u << 8) |
				                      (hw_idx_sz << 10);
				packet_dw = gpu->cmd_head_dw;
				az_cmd_emit_pkt7(gpu, AZ_PM4_DRAW_INDX_OFFSET, 7u);
				az_cmd_emit_dw(gpu, init);
				az_cmd_emit_dw(gpu, d->instance_count);
				az_cmd_emit_dw(gpu, d->index_count);
				az_cmd_emit_dw(gpu, 0u);
				az_cmd_emit_qw(gpu, ib_iova);
				az_cmd_emit_dw(gpu, max_idx);
			} else {
				const az_cmd_draw_indirect_t *d = (const az_cmd_draw_indirect_t *)h;
				/* The command processor fetches indirect parameters from memory. */
				direct_state.valid = false;
				if (d->indirect_buf == NULL) { rc = -EINVAL; break; }
				if ((rc = az_batch_add_bo_rw(ctx, d->indirect_buf->bo.handle, false)) != 0) break;
				az_batch_touch_buf(ctx, d->indirect_buf);
				const uint64_t ind_iova = d->indirect_buf->bo.iova + d->indirect_offset;
				if (d->is_indexed) {
					if (d->index_buf == NULL || d->index_offset >= d->index_buf->length) { rc = -EINVAL; break; }
					if ((rc = az_batch_add_bo_rw(ctx, d->index_buf->bo.handle, false)) != 0) break;
					az_batch_touch_buf(ctx, d->index_buf);
					const uint64_t ib_iova = d->index_buf->bo.iova + d->index_offset;
					const uint32_t elem_sz = (d->index_type == 1u) ? 4u : 2u;
					const uint32_t max_idx = (uint32_t)((d->index_buf->length > d->index_offset)
					    ? ((d->index_buf->length - d->index_offset) / elem_sz) : 0ULL);
					const uint32_t hw_idx_sz = (d->index_type == 1u) ? 2u : 1u;
					az_emit32(gpu, AZ_REG_VPC_PRIMITIVE_CNTL_0, 1u);
					az_emit32(gpu, AZ_REG_PC_PRIMITIVE_CNTL_0, 1u);
					az_emit32(gpu, AZ_REG_PC_RESTART_INDEX, (d->index_type == 1u) ? 0xffffffffu : 0x0000ffffu);
					const uint32_t init = (az_map_primtype(d->primitive) & 0x3fu) | (0u << 6) | (1u << 8) | (hw_idx_sz << 10);
					az_cmd_emit_pkt7(gpu, AZ_PM4_DRAW_INDX_INDIRECT, 6u);
					az_cmd_emit_dw(gpu, init);
					az_cmd_emit_qw(gpu, ib_iova);
					az_cmd_emit_dw(gpu, max_idx);
					az_cmd_emit_qw(gpu, ind_iova);
				} else {
					az_emit32(gpu, AZ_REG_VPC_PRIMITIVE_CNTL_0, 0u);
					az_emit32(gpu, AZ_REG_PC_PRIMITIVE_CNTL_0, 0u);
					const uint32_t init = (az_map_primtype(d->primitive) & 0x3fu) | (2u << 6) | (1u << 8);
					az_cmd_emit_pkt7(gpu, AZ_PM4_DRAW_INDIRECT, 3u);
					az_cmd_emit_dw(gpu, init);
					az_cmd_emit_qw(gpu, ind_iova);
				}
			}
			if (track_tile_draws) {
				az_tile_draw_tail_t *tail = fb_ctx->draw_tail;
				bool only_scratch = false;
				if (tail->scratch_cols) {
					if (!fs || !pdesc || sc_cnt != 1u || cur_fb_read_mask != fs->fbfetch_targets_mask ||
					    (draw_uses_fb && !cur_fb_read_mask)) {
						tail->scratch_cols = 0u;
					} else {
						if (cur_fb_read_mask & 2u)
							az_note_scratch_reader(tail, &scs[0], gpu->cmd_head_dw);
						only_scratch = cur_mrt_write_mask == 2u && !(cur_fb_read_mask & 2u);
					}
				}
				limited_draws += viewport_limited;
				az_note_draw_end(tail, &tile_draw_clip, packet_dw, gpu->cmd_head_dw,
				    rp->width, rp->height, only_scratch);
			}
			/* FLUSH_PER_OVERLAP orders a self-fetch by this draw. Reads by
			 * earlier draws say nothing about the provenance of its writes. */
			if (sample) az_screen_sample_draw(sample, sample_pending, rp->width, rp->height, sc_cnt,
			    scs[0].x, scs[0].y, scs[0].width, scs[0].height,
			    cur_fb_read_mask, cur_mrt_write_mask, sampled_sync);
			pending_external_writes |= cur_mrt_write_mask & ~cur_fb_read_mask;
			if (independent_planes) {
				if (!fs || !pdesc || fs->dual_src_blend || fs->writes_memory || vs->writes_memory ||
				    fs->num_uavs || vs->num_uavs) synchronized_planes = 0u;
				else synchronized_planes &= ~cur_mrt_write_mask;
				if (!(synchronized_planes & 1u)) initial_color0 = false;
			}
			break;
		}
		default:
			break;
		}
	}

	if (independent_reads && rc == 0)
		atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_independent_reads,
		    independent_reads, memory_order_relaxed);
	if (initial_reads && rc == 0)
		atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_initial_reads, initial_reads, memory_order_relaxed);
	if (clipped_scratch && rc == 0)
		atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_scratch_scissors, clipped_scratch, memory_order_relaxed);
	if (limited_draws && rc == 0)
		atomic_fetch_add_explicit(&az_batch_dev(ctx)->gmem_viewport_limited_draws,
		    limited_draws, memory_order_relaxed);
	if (out_sysmem_started != NULL) *out_sysmem_started = sysmem_started;
	return rc;
}

int
az_pm4_3d_record_pass_draws(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    const az_cmd_hdr_t *const *cmds, uint32_t cmd_count, const az_fb_read_ctx_t *fb_ctx)
{
	bool dummy = false;
	return az_replay_3d_cmd_list(ctx, rp, cmds, cmd_count, false, fb_ctx, &dummy);
}

static int
az_sysmem_resolve_attachment(az_batch_ctx_t *ctx, const az_pass_attachment_t *att,
    uint32_t rp_w, uint32_t rp_h)
{
	if (att == NULL || att->tex == NULL || att->resolve_tex == NULL ||
	    (att->store_action != AZ_MTL_STORE_MS_RESOLVE &&
	     att->store_action != AZ_MTL_STORE_STORE_MS_RESOLVE)) {
		return 0;
	}
	az_tex_t *src = att->tex;
	az_tex_t *dst = att->resolve_tex;
	const uint32_t slvl = (att->level < src->layout.mip_count) ? att->level : 0u;
	const uint32_t dlvl = (att->resolve_level < dst->layout.mip_count) ? att->resolve_level : 0u;
	const az_tex_mip_layout_t *sm = &src->layout.mips[slvl];
	const az_tex_mip_layout_t *dm = &dst->layout.mips[dlvl];
	const az_fmt_info_t *sf = &src->layout.fmt;
	const az_fmt_info_t *df = &dst->layout.fmt;
	const uint32_t bpp = sf->block_bytes;
	if (bpp != df->block_bytes || (bpp != 1u && bpp != 2u && bpp != 4u && bpp != 8u && bpp != 16u) ||
	    (dm->row_bytes & 63u) != 0u || (sm->row_bytes & 7u) != 0u) {
		return -ENOTSUP;
	}
	const uint64_t src_stride = az_a740_tex_slice_stride(&src->layout, slvl,
	    src->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t dst_stride = az_a740_tex_slice_stride(&dst->layout, dlvl,
	    dst->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t si = src->iova + sm->offset +
	    (uint64_t)(att->slice + att->depth_plane) * src_stride;
	const uint64_t di = dst->iova + dm->offset +
	    (uint64_t)(att->resolve_slice + att->resolve_depth_plane) * dst_stride;
	if ((di & 63ULL) != 0ULL || (si % bpp) != 0ULL) {
		return -ENOTSUP;
	}
	uint32_t w = (rp_w > 0u) ? rp_w : sm->width;
	uint32_t h = (rp_h > 0u) ? rp_h : sm->height;
	if (w > sm->width) w = sm->width;
	if (w > dm->width) w = dm->width;
	if (h > sm->height) h = sm->height;
	if (h > dm->height) h = dm->height;
	if (w == 0u || h == 0u) return 0;

	int rc = az_batch_reserve_dw(ctx, 72u + 48u);
	if (rc != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, src->bo_handle, false)) != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, dst->bo_handle, true)) != 0) return rc;
	az_batch_touch_tex(ctx, src);
	az_batch_touch_tex(ctx, dst);
	az_batch_r2d_barrier(ctx);
	az_batch_ensure_r2d_preamble(ctx);
	if (src->desc.sample_count > 1u && dst->desc.sample_count <= 1u) {
		az_r2d_record_copy_rect_msaa(az_batch_gpu(ctx), si, sm->row_bytes, 0u, 0u,
		    di, dm->row_bytes, 0u, 0u, w, h, sf->hw_fmt, sf->hw_swap, bpp,
		    sf->is_srgb != 0, src->desc.sample_count, sf->is_depth || sf->is_stencil);
	} else {
		az_r2d_record_copy_rect(az_batch_gpu(ctx), si, sm->row_bytes, 0u, 0u,
		    di, dm->row_bytes, 0u, 0u, w, h, 0u, 0u, bpp, false);
	}
	return 0;
}

static bool
az_rp_has_dontcare_store(const az_cmd_begin_render_pass_t *rp)
{
	if (rp == NULL) return false;
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u || rp->colors[i].tex == NULL) continue;
		const az_pass_attachment_t *att = &rp->colors[i];
		const bool memless = att->tex->is_memoryless;
		const bool stores = (!memless && (att->store_action == AZ_MTL_STORE_STORE ||
		    att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) ||
		    (((att->store_action == AZ_MTL_STORE_MS_RESOLVE) ||
		      (att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) && att->resolve_tex != NULL);
		if (stores && att->load_action == AZ_MTL_LOAD_DONT_CARE) {
			return true;
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL) {
		const bool memless = rp->depth.tex->is_memoryless;
		const bool stores = (!memless && (rp->depth.store_action == AZ_MTL_STORE_STORE ||
		    rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) ||
		    (((rp->depth.store_action == AZ_MTL_STORE_MS_RESOLVE) ||
		      (rp->depth.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) && rp->depth.resolve_tex != NULL);
		if (stores && rp->depth.load_action == AZ_MTL_LOAD_DONT_CARE) {
			return true;
		}
	}
	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL) {
		const bool memless = rp->stencil.tex->is_memoryless;
		const bool stores = !memless && (rp->stencil.store_action == AZ_MTL_STORE_STORE ||
		    rp->stencil.store_action == AZ_MTL_STORE_STORE_MS_RESOLVE);
		if (stores && rp->stencil.load_action == AZ_MTL_LOAD_DONT_CARE) {
			return true;
		}
	}
	return false;
}

static void
az_normalize_view_att(az_pass_attachment_t *att)
{
	if (att == NULL) return;
	if (att->tex != NULL && (att->tex->base_level != 0u || att->tex->base_slice != 0u)) {
		uint32_t nl = att->level + att->tex->base_level;
		if (nl < att->tex->layout.mip_count) att->level = nl;
		att->slice += att->tex->base_slice;
	}
	if (att->resolve_tex != NULL && (att->resolve_tex->base_level != 0u || att->resolve_tex->base_slice != 0u)) {
		uint32_t nl = att->resolve_level + att->resolve_tex->base_level;
		if (nl < att->resolve_tex->layout.mip_count) att->resolve_level = nl;
		att->resolve_slice += att->resolve_tex->base_slice;
	}
}

static void
az_upgrade_dontcare_to_load(az_pass_attachment_t *att)
{
	if (att == NULL || att->tex == NULL || att->tex->is_memoryless) return;
	const bool stores = (att->store_action == AZ_MTL_STORE_STORE ||
	    att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) ||
	    ((att->store_action == AZ_MTL_STORE_MS_RESOLVE ||
	      att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) && att->resolve_tex != NULL);
	if (stores && att->load_action == AZ_MTL_LOAD_DONT_CARE) {
		att->load_action = AZ_MTL_LOAD_LOAD;
	}
}

static void
az_normalize_memoryless_att(az_pass_attachment_t *att)
{
	if (att == NULL || att->tex == NULL || !att->tex->is_memoryless) {
		return;
	}
	if (att->load_action == AZ_MTL_LOAD_LOAD) {
		att->load_action = AZ_MTL_LOAD_DONT_CARE;
	}
	if (att->store_action == AZ_MTL_STORE_STORE || att->store_action == AZ_MTL_STORE_UNKNOWN) {
		att->store_action = AZ_MTL_STORE_DONT_CARE;
	} else if (att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) {
		att->store_action = (att->resolve_tex != NULL) ? AZ_MTL_STORE_MS_RESOLVE : AZ_MTL_STORE_DONT_CARE;
	}
}

static int
az_ensure_sysmem_rp_backing(const az_cmd_begin_render_pass_t *rp)
{
	if (rp == NULL) return 0;
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) == 0u) continue;
		if (rp->colors[i].tex != NULL && rp->colors[i].tex->is_memoryless) {
			int rc = az_tex_ensure_backing_bo(rp->colors[i].tex);
			if (rc != 0) return rc;
		}
		if (rp->colors[i].resolve_tex != NULL && rp->colors[i].resolve_tex->is_memoryless) {
			int rc = az_tex_ensure_backing_bo(rp->colors[i].resolve_tex);
			if (rc != 0) return rc;
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex != NULL &&
	    rp->depth.tex->is_memoryless) {
		int rc = az_tex_ensure_backing_bo(rp->depth.tex);
		if (rc != 0) return rc;
	}
	if ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex != NULL &&
	    rp->stencil.tex->is_memoryless) {
		int rc = az_tex_ensure_backing_bo(rp->stencil.tex);
		if (rc != 0) return rc;
	}
	return 0;
}

static bool
az_shader_has_write_uav(const az_compiled_shader_t *sh)
{
	if (!sh || sh->writes_memory) {
		return true;
	}
	const uint32_t n = (sh->num_resources <= AZ_IR3_MAX_RESOURCES)
	    ? sh->num_resources : AZ_IR3_MAX_RESOURCES;
	for (uint32_t i = 0u; i < n; i++) {
		if (sh->resources[i].write || sh->resources[i].kind == AZ_RES_IMAGE) {
			return true;
		}
	}
	return false;
}

int
az_exec_render_pass(az_batch_ctx_t *ctx, const az_cmd_begin_render_pass_t *rp,
    az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr)
{
	const az_cmd_hdr_t *stack_cmds[128];
	const az_cmd_hdr_t **cmds = stack_cmds;
	uint32_t cmd_count = 0u;
	uint32_t cmd_cap = 128u;
	uint32_t draw_count = 0u;
	uint32_t draw_write_cmask = 0u;
	uint32_t draw_fbfetch_cmask = 0u;
	uint32_t declared_fetch_cmask = 0u;
	bool can_discard_mrt1 = true;
	bool has_rt_tex_hazard = false;
	bool has_fbfetch = false;
	const az_render_pso_t *scan_pso = NULL;
	bool scan_pso_varies = false;
	bool scan_metadata_seen = false;
	az_stage_bindings_t scan_fs_bind;
	memset(&scan_fs_bind, 0, sizeof(scan_fs_bind));
	const uint32_t fb_w = (rp->width > 0u) ? rp->width : 1u;
	const uint32_t fb_h = (rp->height > 0u) ? rp->height : 1u;
	uint32_t cur_vp_x0 = 0u, cur_vp_y0 = 0u, cur_vp_x1 = fb_w, cur_vp_y1 = fb_h;
	/* A full-screen draw into scratch color 1 can feed a clipped draw into
	 * color 0. Only writes to color 0 are observable after this encoder. */
	const az_pass_attachment_t *out0 = &rp->colors[0], *scratch1 = &rp->colors[1];
	const bool screen_pair = fb_w == AZ_SCREEN_LOGICAL_W && fb_h == AZ_SCREEN_LOGICAL_H &&
	    rp->color_mask == 3u && out0->tex && scratch1->tex && scratch1->tex->is_memoryless;
	bool screen_sample_alias = false;
	const bool store0_pair = rp->color_mask == 3u && !rp->has_depth_stencil &&
	    rp->sample_count == 1u && out0->tex && scratch1->tex &&
	    !out0->tex->is_memoryless && scratch1->tex->is_memoryless &&
	    !out0->tex->parent_tex && !out0->tex->parent_buf && !scratch1->tex->parent_tex &&
	    !scratch1->tex->bo_handle && !out0->resolve_tex && !scratch1->resolve_tex &&
	    out0->tex->desc.texture_type == AZ_MTL_TEX_2D && scratch1->tex->desc.texture_type == AZ_MTL_TEX_2D &&
	    !out0->level && !out0->slice && !out0->depth_plane &&
	    out0->load_action == AZ_MTL_LOAD_LOAD && out0->store_action == AZ_MTL_STORE_STORE &&
	    scratch1->load_action == AZ_MTL_LOAD_DONT_CARE && scratch1->store_action == AZ_MTL_STORE_DONT_CARE;
	/* A full scissor ends damage accumulation. Geometry can still leave
	 * tiles empty, so it must not revoke eligibility for VSC sampling. */
	bool track_store0 = store0_pair;
	bool scan_writes0 = true;
	az_damage_rect_t store0 = {fb_w, fb_h, 0u, 0u};
	bool scan_reads1 = false, exact_fetch_masks = true, binning_raster_safe = true;
	az_sample_box_t scratch_reads = {0};
	uint32_t cur_sc_x0 = 0u, cur_sc_y0 = 0u, cur_sc_x1 = fb_w, cur_sc_y1 = fb_h;
	uint32_t dirty_x0 = fb_w, dirty_y0 = fb_h, dirty_x1 = 0u, dirty_y1 = 0u;
	bool saw_valid_draw_rect = false;
	bool tile_clip_safe = true, app_vsc_safe = true, new_damage = true;
	bool viewport_inside = true, used_viewport_region = false;
	bool saw_partial_scissor = false, saw_partial_viewport = false;
	bool tile_prefix_safe = rp->visibility_buf == NULL && rp->array_length <= 1u &&
	    rp->sample_count == 1u && fb_w <= 0x3fffu && fb_h <= 0x3fffu;
	az_damage_rect_t damage[AZ_GMEM_DAMAGE_RECTS];
	uint32_t damage_count = 0u;
	int rc = 0;

	const az_cmd_hdr_t *h = NULL;
	while ((h = az_cmd_stream_iter_next(it)) != NULL) {
		if (h->op == AZ_OP_END_RENDER_PASS) {
			break;
		}
		if (cmd_count >= cmd_cap) {
			uint32_t new_cap = cmd_cap * 2u;
			const az_cmd_hdr_t **nc = (const az_cmd_hdr_t **)malloc(
			    (size_t)new_cap * sizeof(const az_cmd_hdr_t *));
			if (nc == NULL) {
				rc = -ENOMEM;
				break;
			}
			memcpy(nc, cmds, (size_t)cmd_count * sizeof(const az_cmd_hdr_t *));
			if (cmds != stack_cmds) free(cmds);
			cmds = nc;
			cmd_cap = new_cap;
		}
		cmds[cmd_count++] = h;
		if (h->op == AZ_OP_BIND_RENDER_PSO) {
			const az_cmd_bind_render_pso_t *p = (const az_cmd_bind_render_pso_t *)h;
			if (p->pso != scan_pso) {
				scan_pso = p->pso;
				scan_pso_varies = az_render_pso_varies_by_draw(scan_pso);
				scan_metadata_seen = false;
			}
		} else if (h->op == AZ_OP_SET_BINDINGS) {
			const az_cmd_set_bindings_t *sb = (const az_cmd_set_bindings_t *)h;
			for (uint32_t i = 0; i < sb->count; i++) {
				const az_bind_entry_t *e = &sb->entries[i];
				/* Any shader stage may sample an attachment or a texture view of it. */
				if (e->kind == AZ_BIND_TEXTURE && e->ptr != NULL && rp->colors[1].tex != NULL) {
					const az_tex_t *bound = (const az_tex_t *)e->ptr;
					for (; bound != NULL; bound = bound->parent_tex) {
						if (track_store0 && (bound == out0->tex ||
						    (out0->tex->bo_handle && bound->bo_handle == out0->tex->bo_handle)))
							track_store0 = false;
						if (bound == rp->colors[1].tex) { can_discard_mrt1 = false; break; }
					}
				}
				if (screen_pair && !screen_sample_alias && e->kind == AZ_BIND_TEXTURE) {
					for (const az_tex_t *t = (const az_tex_t *)e->ptr; t; t = t->parent_tex) {
						if (t == scratch1->tex || t == out0->tex ||
						    (t->bo_handle && t->bo_handle == out0->tex->bo_handle)) {
							screen_sample_alias = true;
							break;
						}
					}
				}
				if (e->stage != AZ_BIND_STAGE_FRAGMENT) {
					continue;
				}
				az_pm4_apply_bind_entry(&scan_fs_bind, e);
				if (e->kind != AZ_BIND_TEXTURE || e->ptr == NULL) {
					continue;
				}
				const az_tex_t *bt = (const az_tex_t *)e->ptr;
				for (uint32_t c = 0; c < AZ_MAX_COLOR_ATTACHMENTS; c++) {
					if ((rp->color_mask & (1u << c)) != 0u && rp->colors[c].tex == bt) {
						has_rt_tex_hazard = true;
					}
				}
				if (((rp->has_depth_stencil & 1u) != 0u && rp->depth.tex == bt) ||
				    ((rp->has_depth_stencil & 2u) != 0u && rp->stencil.tex == bt)) {
					has_rt_tex_hazard = true;
				}
			}
		} else if (h->op == AZ_OP_SET_VIEWPORT) {
			const az_cmd_set_viewport_t *v = (const az_cmd_set_viewport_t *)h;
			/* The hardware can select any array entry. Entry zero alone is
			 * insufficient to bound the fragments or attachment stores. */
			if (v->count > 1u) { tile_clip_safe = false; app_vsc_safe = false; }
			if (v->count > 0u) {
				const az_viewport_desc_t *vp = &v->viewports[0];
				new_damage = true;
				const double right = vp->x + vp->width;
				const double other_y = vp->y + vp->height;
				if (!isfinite(vp->x) || !isfinite(vp->y) || !isfinite(vp->width) ||
				    !isfinite(vp->height) || !isfinite(right) || !isfinite(other_y) ||
				    vp->width <= 0.0 || vp->height == 0.0) {
					tile_clip_safe = false;
					app_vsc_safe = false;
				} else {
					double top = vp->height > 0.0 ? vp->y : other_y;
					double bottom = vp->height > 0.0 ? other_y : vp->y;
					viewport_inside = vp->x >= 0 && right <= fb_w && top >= 0 && bottom <= fb_h;
					cur_vp_x0 = vp->x <= 0 ? 0u : vp->x >= fb_w ? fb_w : (uint32_t)vp->x;
					cur_vp_y0 = top <= 0 ? 0u : top >= fb_h ? fb_h : (uint32_t)top;
					cur_vp_x1 = right <= 0 ? 0u : right >= fb_w ? fb_w : (uint32_t)ceil(right);
					cur_vp_y1 = bottom <= 0 ? 0u : bottom >= fb_h ? fb_h : (uint32_t)ceil(bottom);
					if (cur_vp_x0 || cur_vp_y0 || cur_vp_x1 < fb_w || cur_vp_y1 < fb_h)
						saw_partial_viewport = true;
				}
			}
		} else if (h->op == AZ_OP_SET_SCISSOR) {
			const az_cmd_set_scissor_t *s = (const az_cmd_set_scissor_t *)h;
			if (s->count > 1u) { tile_clip_safe = false; app_vsc_safe = false; }
			new_damage = true;
			if (s->count > 0u) {
				const az_scissor_desc_t *sc = &s->scissors[0];
				if (sc->x || sc->y || sc->width < fb_w || sc->height < fb_h)
					saw_partial_scissor = true;
				if (sc->width == 0u || sc->height == 0u) {
					cur_sc_x0 = 0u; cur_sc_y0 = 0u; cur_sc_x1 = 0u; cur_sc_y1 = 0u;
				} else {
					const uint64_t ex = (uint64_t)sc->x + (uint64_t)sc->width;
					const uint64_t ey = (uint64_t)sc->y + (uint64_t)sc->height;
					cur_sc_x0 = (sc->x < fb_w) ? sc->x : fb_w;
					cur_sc_y0 = (sc->y < fb_h) ? sc->y : fb_h;
					cur_sc_x1 = (ex < fb_w) ? (uint32_t)ex : fb_w;
					cur_sc_y1 = (ey < fb_h) ? (uint32_t)ey : fb_h;
				}
			}
		} else if (h->op == AZ_OP_SET_RASTER_DS) {
			const az_cmd_set_raster_ds_t *state = (const az_cmd_set_raster_ds_t *)h;
			if (state->state.visibility_mode) { tile_clip_safe = false; app_vsc_safe = false; }
		} else if (h->op == AZ_OP_DRAW || h->op == AZ_OP_DRAW_INDEXED || h->op == AZ_OP_DRAW_INDIRECT) {
			if (h->op == AZ_OP_DRAW_INDIRECT) tile_prefix_safe = false;
			bool empty_draw = false;
			if (h->op == AZ_OP_DRAW) {
				const az_cmd_draw_t *d = (const az_cmd_draw_t *)h;
				empty_draw = (d->vertex_count == 0u || d->instance_count == 0u);
			} else if (h->op == AZ_OP_DRAW_INDEXED) {
				const az_cmd_draw_indexed_t *d = (const az_cmd_draw_indexed_t *)h;
				empty_draw = (d->index_count == 0u || d->instance_count == 0u);
			}
			draw_count++;
			if (!empty_draw) {
				if (scan_pso == NULL) {
					can_discard_mrt1 = false;
					tile_clip_safe = false;
					app_vsc_safe = false;
				}
				/* The attachment decisions below accumulate over the pass. An
				 * immutable PSO contributes once per binding. Scissors, texture
				 * hazards and draw bounds are still inspected for each command. */
				if (scan_pso != NULL && (!scan_metadata_seen || scan_pso_varies)) {
					const az_compiled_shader_t *p_vs = NULL, *p_fs = NULL;
					const az_stage_linkage_t *p_link = NULL;
					const az_render_pso_desc_t *p_desc = NULL;
					az_query_render_pso_spec(scan_pso, scan_pso_varies ? &scan_fs_bind : NULL,
					    &p_vs, &p_fs, &p_link, &p_desc);
					scan_metadata_seen = true;
					scan_writes0 = !p_fs || !p_desc || (p_fs->num_color_outputs &&
					    p_fs->color_regid[0] < AZ_A7XX_REGID_NONE &&
					    p_desc->colors[0].pixel_format && p_desc->colors[0].write_mask);
					if (!p_desc || !p_vs || p_vs->writes_layer) tile_prefix_safe = false;
					if (!p_desc || p_desc->alpha_to_coverage || !p_desc->rasterization_enabled)
						binning_raster_safe = false;
					if (!p_vs || !p_fs || p_vs->writes_viewport || p_vs->writes_memory ||
					    p_fs->writes_memory || p_vs->num_uavs || p_fs->num_uavs) tile_clip_safe = false;
					/* App VSC binning allows read-only device buffers (num_uavs > 0) while strictly rejecting any memory/image writes, discard, depth writes, or fb_fetch. */
					if (!p_vs || !p_fs || p_vs->writes_viewport ||
					    p_fs->has_kill || p_fs->writes_pos || p_fs->fb_read || p_fs->fbfetch_targets_mask != 0u ||
					    az_shader_has_write_uav(p_vs) || az_shader_has_write_uav(p_fs)) app_vsc_safe = false;
					if (p_fs) declared_fetch_cmask |= p_fs->fbfetch_targets_mask;
					scan_reads1 = p_fs && (p_fs->fbfetch_targets_mask & 2u);
					if (!p_vs || !p_fs || !p_desc || p_fs->dual_src_blend ||
					    p_vs->num_uavs || p_fs->num_uavs || p_vs->writes_memory || p_fs->writes_memory)
						can_discard_mrt1 = false;
					if (p_fs != NULL) {
						const uint32_t out_n = (p_fs->num_color_outputs <= AZ_MAX_COLOR_ATTACHMENTS)
						    ? p_fs->num_color_outputs : AZ_MAX_COLOR_ATTACHMENTS;
						for (uint32_t ci = 0u; ci < out_n; ci++) {
							if (p_fs->color_regid[ci] < AZ_A7XX_REGID_NONE &&
							    (rp->color_mask & (1u << ci)) != 0u &&
							    (p_desc == NULL ||
							     (p_desc->colors[ci].pixel_format != 0u && p_desc->colors[ci].write_mask != 0u))) {
								draw_write_cmask |= (1u << ci);
							}
						}
					}
					if (p_fs != NULL && (p_fs->fb_read || p_fs->fbfetch_targets_mask != 0u)) {
						/*
						 * 区分 A 类真片上 framebuffer_fetch（可安全高效走 A740 GMEM TILE6_2）与
						 * 不满足片上单采样条件的异常情形（MSAA / 压缩格式 / fb_w<16 / 附件缺失 -> 安全退 Sysmem）
						 */
						bool gmem_fb_ok = (fb_w >= 16u && rp->sample_count <= 1u);
						uint32_t fb_slots_found = 0u, slot_mask = 0u;
						for (uint32_t s = 0u; s < AZ_IR3_MAX_TEX_SLOTS && s < AZ_MAX_TEXTURE_SLOTS; s++) {
							if (p_fs->tex_slots[s].fb_target == 0u) continue;
							fb_slots_found++;
							const uint32_t cidx = (uint32_t)(p_fs->tex_slots[s].fb_target - 1u);
							if (cidx < AZ_MAX_COLOR_ATTACHMENTS) {
								draw_fbfetch_cmask |= (1u << cidx);
								slot_mask |= 1u << cidx;
							}
							if (cidx >= AZ_MAX_COLOR_ATTACHMENTS ||
							    (rp->color_mask & (1u << cidx)) == 0u ||
							    rp->colors[cidx].tex == NULL ||
							    rp->colors[cidx].tex->layout.fmt.is_compressed ||
							    rp->colors[cidx].tex->desc.sample_count > 1u) {
								gmem_fb_ok = false;
							}
						}
						if (slot_mask != p_fs->fbfetch_targets_mask) exact_fetch_masks = false;
						if (gmem_fb_ok && fb_slots_found > 0u) {
							has_fbfetch = true;
						} else {
							has_rt_tex_hazard = true;
						}
					}
				}
				if (scan_reads1) az_sample_union(&scratch_reads,
				    (az_sample_box_t){cur_sc_x0, cur_sc_y0, cur_sc_x1, cur_sc_y1});
				/* Use the hardware screen scissor alone so transforms, derivatives
				 * and triangle bounds cannot shrink a persistent write by mistake. */
				if (track_store0 && scan_writes0 && cur_sc_x0 < cur_sc_x1 && cur_sc_y0 < cur_sc_y1) {
					if (cur_sc_x0 < store0.x0) store0.x0 = cur_sc_x0;
					if (cur_sc_y0 < store0.y0) store0.y0 = cur_sc_y0;
					if (cur_sc_x1 > store0.x1) store0.x1 = cur_sc_x1;
					if (cur_sc_y1 > store0.y1) store0.y1 = cur_sc_y1;
					if (!store0.x0 && !store0.y0 && store0.x1 == fb_w && store0.y1 == fb_h)
						track_store0 = false;
				}
				const uint32_t dx0 = (cur_vp_x0 > cur_sc_x0) ? cur_vp_x0 : cur_sc_x0;
				const uint32_t dy0 = (cur_vp_y0 > cur_sc_y0) ? cur_vp_y0 : cur_sc_y0;
				const uint32_t dx1 = (cur_vp_x1 < cur_sc_x1) ? cur_vp_x1 : cur_sc_x1;
				const uint32_t dy1 = (cur_vp_y1 < cur_sc_y1) ? cur_vp_y1 : cur_sc_y1;
				if (dx0 < dx1 && dy0 < dy1) {
					/* A full screen scissor still intersects the hardware viewport
					 * scissor. Retain disjoint in-frame viewports in that case.
					 * Partial scissors keep enclosing all draws using each one. */
					if (new_damage && tile_clip_safe && damage_count <= AZ_GMEM_DAMAGE_RECTS) {
						new_damage = false;
						az_damage_rect_t r = {cur_sc_x0, cur_sc_y0, cur_sc_x1, cur_sc_y1};
						if (viewport_inside && !r.x0 && !r.y0 && r.x1 == fb_w && r.y1 == fb_h &&
						    (dx0 || dy0 || dx1 < fb_w || dy1 < fb_h)) {
							r = (az_damage_rect_t){dx0, dy0, dx1, dy1};
							used_viewport_region = true;
						}
						if (!r.x0 && !r.y0 && r.x1 == fb_w && r.y1 == fb_h) {
							damage_count = AZ_GMEM_DAMAGE_RECTS + 1u;
						} else {
							uint32_t j = 0u;
							for (; j < damage_count; j++) {
								if (r.x0 >= damage[j].x0 && r.x1 <= damage[j].x1 &&
								    r.y0 >= damage[j].y0 && r.y1 <= damage[j].y1) break;
							}
							if (j == damage_count) {
								if (j < AZ_GMEM_DAMAGE_RECTS) {
									damage[j] = r;
								}
								damage_count++;
							}
						}
					}
					if (!saw_valid_draw_rect) {
						dirty_x0 = dx0; dirty_y0 = dy0; dirty_x1 = dx1; dirty_y1 = dy1;
						saw_valid_draw_rect = true;
					} else {
						if (dx0 < dirty_x0) dirty_x0 = dx0;
						if (dy0 < dirty_y0) dirty_y0 = dy0;
						if (dx1 > dirty_x1) dirty_x1 = dx1;
						if (dy1 > dirty_y1) dirty_y1 = dy1;
					}
				}
			}
		} else {
			/* A new command with observable work must define its tile behaviour. */
			tile_prefix_safe = false;
		}
	}

	if (rc == 0) {
		/* 对 Memoryless 附件二次归一化，叠加 TextureView base_level/base_slice，并按本 Pass 实际活跃读写 live_color_mask 剥离未触碰冗余附件 (12->4 Tiles) */
		az_cmd_begin_render_pass_t eff_rp = *rp;
		for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
			if ((eff_rp.color_mask & (1u << i)) != 0u) {
				az_normalize_memoryless_att(&eff_rp.colors[i]);
				az_normalize_view_att(&eff_rp.colors[i]);
			}
		}
		if ((eff_rp.has_depth_stencil & 1u) != 0u) {
			az_normalize_memoryless_att(&eff_rp.depth);
			az_normalize_view_att(&eff_rp.depth);
		}
		if ((eff_rp.has_depth_stencil & 2u) != 0u) {
			az_normalize_memoryless_att(&eff_rp.stencil);
			az_normalize_view_att(&eff_rp.stencil);
		}

		const uint32_t draw_live_cmask = draw_write_cmask | draw_fbfetch_cmask;
		uint32_t pruned_cmask = eff_rp.color_mask;
		if (draw_count > 0u) {
			for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
				if ((pruned_cmask & (1u << i)) == 0u || eff_rp.colors[i].tex == NULL) continue;
				const az_pass_attachment_t *att = &eff_rp.colors[i];
				const bool used_by_draws = ((draw_live_cmask & (1u << i)) != 0u);
				const bool stores_out = (!att->tex->is_memoryless &&
				    (att->store_action == AZ_MTL_STORE_STORE ||
				     att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE)) ||
				    ((att->store_action == AZ_MTL_STORE_MS_RESOLVE ||
				      att->store_action == AZ_MTL_STORE_STORE_MS_RESOLVE) && att->resolve_tex != NULL);
				const bool dead_memless = att->tex->is_memoryless && !used_by_draws && !stores_out;
				const bool dead_unused = !att->tex->is_memoryless && !used_by_draws &&
				    att->load_action == AZ_MTL_LOAD_DONT_CARE && !stores_out;
				/* Write-only, single-sample memoryless MRT1 has no observable output. Its
				 * local blends alone cannot affect MRT0. Keep it for fetch/alias/resolve,
				 * dual-source blending, side effects or incomplete shader metadata. */
				const bool dead_write = i == 1u && can_discard_mrt1 && !has_rt_tex_hazard &&
				    rp->sample_count == 1u && eff_rp.color_mask == 3u && eff_rp.colors[0].tex != NULL &&
				    eff_rp.colors[0].tex != att->tex && !eff_rp.colors[0].tex->is_memoryless &&
				    eff_rp.colors[0].store_action == AZ_MTL_STORE_STORE &&
				    att->tex->is_memoryless && !att->tex->parent_tex && !att->tex->bo_handle &&
				    att->load_action == AZ_MTL_LOAD_DONT_CARE && att->store_action == AZ_MTL_STORE_DONT_CARE &&
				    !att->resolve_tex && !(2u & (draw_fbfetch_cmask | declared_fetch_cmask)) &&
				    (draw_write_cmask & 2u);
				if (dead_memless || dead_unused || dead_write) {
					pruned_cmask &= ~(1u << i);
				}
				/* Bounded evidence from actual full-size two-target passes, not a per-frame trace. */
				if (i == 1u && att->tex->is_memoryless && fb_w > 1000u && fb_h > 2000u) {
					static atomic_uint reported_mrt1[2];
					const unsigned drop = (pruned_cmask & 2u) ? 0u : 1u;
					if (atomic_load_explicit(&reported_mrt1[drop], memory_order_relaxed) < 8u &&
					    atomic_fetch_add_explicit(&reported_mrt1[drop], 1u, memory_order_relaxed) < 8u)
						fprintf(stderr, "[az-mrt1] %ux%u draws=%u write=%x read=%x eligible=%u discarded=%u\n",
						    fb_w, fb_h, draw_count, draw_write_cmask, draw_fbfetch_cmask | declared_fetch_cmask,
						    (unsigned)can_discard_mrt1, drop);
				}
			}
			if (pruned_cmask != 0u || eff_rp.has_depth_stencil != 0u) {
				eff_rp.color_mask = pruned_cmask;
			}
		}

		bool has_live_memoryless = false;
		bool any_clear = false;
		bool all_load_store = (eff_rp.color_mask != 0u);
		for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
			if ((eff_rp.color_mask & (1u << i)) == 0u || eff_rp.colors[i].tex == NULL) continue;
			const az_pass_attachment_t *att = &eff_rp.colors[i];
			if (att->tex->is_memoryless) has_live_memoryless = true;
			if (att->load_action == AZ_MTL_LOAD_CLEAR) any_clear = true;
			if (att->load_action != AZ_MTL_LOAD_LOAD || att->store_action != AZ_MTL_STORE_STORE) {
				all_load_store = false;
			}
		}
		if ((eff_rp.has_depth_stencil & 1u) != 0u && eff_rp.depth.tex != NULL) {
			if (eff_rp.depth.tex->is_memoryless) has_live_memoryless = true;
			if (eff_rp.depth.load_action == AZ_MTL_LOAD_CLEAR) any_clear = true;
		}
		if ((eff_rp.has_depth_stencil & 2u) != 0u && eff_rp.stencil.tex != NULL) {
			if (eff_rp.stencil.tex->is_memoryless) has_live_memoryless = true;
			if (eff_rp.stencil.load_action == AZ_MTL_LOAD_CLEAR) any_clear = true;
		}

		const char *env_sys = getenv("AZ_SYSMEM_ONLY");
		const char *env_gmem = getenv("AZ_GMEM");
		const bool force_sysmem = (env_sys != NULL && env_sys[0] == '1' && env_sys[1] == '\0');
		const bool force_gmem = (env_gmem != NULL && env_gmem[0] == '1' && env_gmem[1] == '\0');
		const bool need_gmem_clear = az_rp_needs_gmem_clear(&eff_rp);
		const bool need_msaa_gmem = az_rp_needs_msaa_gmem(&eff_rp);
		/* 局部脏矩形重绘 (DontCare + Store 且 Viewport∩Scissor 未铺满全画布) 禁走 GMEM 全帧写回，防止框外旧像素被 GMEM 残余垃圾覆写致花屏/狂闪；
		 * r698: 若 Pass 带 Depth/Stencil，A740 硬件不支持 SYSMEM 线性深度 (TILE6_LINEAR)，故将 DontCare+Store 安全升格为 LOAD 并留在 GMEM (TILE6_3)！ */
		const bool partial_draw = (draw_count > 0u) &&
		    (!saw_valid_draw_rect || dirty_x0 > 0u || dirty_y0 > 0u || dirty_x1 < fb_w || dirty_y1 < fb_h);
		bool has_partial_dontcare = partial_draw && az_rp_has_dontcare_store(&eff_rp);
		if (has_partial_dontcare && eff_rp.has_depth_stencil != 0u && !force_sysmem && !has_rt_tex_hazard) {
			for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
				if ((eff_rp.color_mask & (1u << i)) != 0u) {
					az_upgrade_dontcare_to_load(&eff_rp.colors[i]);
				}
			}
			if ((eff_rp.has_depth_stencil & 1u) != 0u) az_upgrade_dontcare_to_load(&eff_rp.depth);
			if ((eff_rp.has_depth_stencil & 2u) != 0u) az_upgrade_dontcare_to_load(&eff_rp.stencil);
			has_partial_dontcare = false;
		}
		/* 对标 Turnip use_sysmem_rendering：无 Clear/深度/Memoryless 的轻量 LOAD+STORE 局部重绘放回 Sysmem。
		 * 真机实测（同一通话界面每帧 22 Draw）：Sysmem 167~174us vs 4-Tile GMEM 1,007~1,040us，
		 * GMEM 每帧整屏 Load+Store 的固定开销远大于其节省；Sysmem 只触碰实际绘制像素。
		 * 阈值内含 fb_read 的 Pass 同样走 Sysmem（Sysmem fb_read 路径逐 Draw 精确屏障，r468 已实测轻载 <0.2ms）。
		 * 默认阈值 32，可用 AZ_LIGHT_SYSMEM_DRAWS 环境变量调整（0 = 关闭）。 */
		const uint32_t light_draw_limit = az_light_sysmem_limit();
		const uint64_t fb_area = (uint64_t)fb_w * (uint64_t)fb_h;
		const uint64_t dirty_area = (saw_valid_draw_rect && dirty_x0 < dirty_x1 && dirty_y0 < dirty_y1)
		    ? (uint64_t)(dirty_x1 - dirty_x0) * (uint64_t)(dirty_y1 - dirty_y0) : fb_area;
		const uint32_t dirty_pm = (fb_area > 0u) ? (uint32_t)((dirty_area * 1000u) / fb_area) : 1000u;
		s_last_pass_dirty_pm = dirty_pm;
		const bool light_load_store_sysmem = !force_gmem && !has_live_memoryless &&
		    !need_gmem_clear && !need_msaa_gmem && (eff_rp.has_depth_stencil == 0u) &&
		    !any_clear && all_load_store && (draw_count > 0u) &&
		    (draw_count <= light_draw_limit) &&
		    (dirty_pm <= (uint32_t)g_light_dirty_pm) &&
		    (fb_area >= 256ULL * 256ULL);
		const bool want_gmem_rule = !force_sysmem && !has_rt_tex_hazard && !has_partial_dontcare &&
		    !light_load_store_sysmem &&
		    (force_gmem || has_fbfetch || has_live_memoryless || draw_count >= 2u ||
		     (eff_rp.has_depth_stencil != 0u) || need_gmem_clear || need_msaa_gmem);

		/*
		 * r474/r484/r485 Pass 级自适应选路：
		 *   1. 仅限 !any_clear && all_load_store（r484 实测 CLEAR 走 Sysmem 炸 5.5~9.6ms）；
		 *   2. r485 实测 has_fbfetch 走 Sysmem 需逐 Draw WFI+刷全屏缓存，draw>8 必炸 1.5~5.3ms，
		 *      故 has_fbfetch 上限锁死 <=8 Draw，普通 Pass 上限 <=32 Draw；
		 *   3. 尺寸按 128px 分桶、Draw 按档位分桶、不再哈希易变 PSO 指针，
		 *      把动画期间 160+ 签名爆炸压缩到 ~10 个，消除反复冷试探踩雷。
		 */
		int tune_slot = -1;
		int tune_mode = -1;
		const uint32_t tune_max_draws = has_fbfetch ? 8u : 32u;
		const bool small_tune = fb_area < 256u * 256u && draw_count >= 2u && draw_count <= 8u &&
		    can_discard_mrt1 && exact_fetch_masks && az_gmem_small_tune_candidate(&eff_rp);
		/* Few draws can still pay eight tiles of load/store on the screen.
		 * The only other output is an internal, single-sample scratch plane.
		 * Explicit texture bindings disqualify it during the PSO scan above. */
		/* During the r615 chat scroll, 116 sampled 20-draw passes each
		 * covered five of eight bins. Measure this workload independently
		 * of the 23-draw case. The signature below contains the exact count. */
		const bool probe_sparse_screen = (draw_count == 20u || draw_count == 23u) &&
		    tile_prefix_safe && binning_raster_safe;
		/* The 59-draw class accounted for 22 of 107 measured QQ screen passes.
		 * Compare its existing per-draw visibility path against direct rendering. */
		const bool probe_dense_screen = draw_count == 59u && tile_prefix_safe &&
		    binning_raster_safe && az_can_bin_screen(draw_count);
		const bool screen_tune = screen_pair && !screen_sample_alias && !has_rt_tex_hazard &&
		    !need_msaa_gmem && !eff_rp.has_depth_stencil && tile_clip_safe &&
		    draw_count >= 2u && (draw_count <= 8u || probe_sparse_screen || probe_dense_screen) && has_fbfetch &&
		    can_discard_mrt1 && exact_fetch_masks && (draw_fbfetch_cmask & 2u) &&
		    eff_rp.color_mask == 3u && !eff_rp.visibility_buf && eff_rp.array_length <= 1u &&
		    rp->sample_count == 1u && out0->tex && scratch1->tex && !out0->tex->is_memoryless &&
		    out0->tex->bo_handle && !out0->tex->parent_tex && !out0->tex->parent_buf &&
		    out0->tex->iosurf_slot < 0 && !out0->level && !out0->slice && !out0->depth_plane &&
		    out0->tex->desc.texture_type == AZ_MTL_TEX_2D && out0->tex->layout.mip_count == 1u &&
		    out0->tex->desc.width == fb_w && out0->tex->desc.height == fb_h &&
		    out0->tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_BGRA8_UNORM &&
		    out0->load_action == AZ_MTL_LOAD_LOAD && out0->store_action == AZ_MTL_STORE_STORE &&
		    scratch1->tex->is_memoryless && !scratch1->tex->bo_handle && !scratch1->tex->parent_tex &&
		    !scratch1->tex->parent_buf && !scratch1->level && !scratch1->slice && !scratch1->depth_plane &&
		    scratch1->tex->desc.texture_type == AZ_MTL_TEX_2D && scratch1->tex->desc.sample_count <= 1u &&
		    !scratch1->tex->desc.has_swizzle && scratch1->tex->desc.array_length <= 1u &&
		    scratch1->tex->layout.mip_count == 1u &&
		    scratch1->tex->desc.width == fb_w && scratch1->tex->desc.height == fb_h &&
		    scratch1->tex->layout.fmt.mtl_fmt == AZ_MTL_FMT_BGRA8_UNORM &&
		    scratch1->load_action == AZ_MTL_LOAD_DONT_CARE && scratch1->store_action == AZ_MTL_STORE_DONT_CARE &&
		    !out0->resolve_tex && !scratch1->resolve_tex;
		if (az_tune_enabled() && !force_gmem && !force_sysmem && !has_rt_tex_hazard && !has_partial_dontcare &&
		    !need_gmem_clear && !need_msaa_gmem && (eff_rp.has_depth_stencil == 0u) && !any_clear &&
		    draw_count > 0u && (draw_count <= tune_max_draws || screen_tune) &&
		    (small_tune || screen_tune || (all_load_store && fb_area >= 256ULL * 256ULL))) {
			az_dev_t *tdev = az_batch_dev(ctx);
			if (tdev != NULL) {
				const uint32_t shift = small_tune ? 5u : 7u;
				const uint64_t wb = ((fb_w - 1u) >> shift) + 1u;
				const uint64_t hb = ((fb_h - 1u) >> shift) + 1u;
				const uint32_t db = (draw_count <= 2u) ? 0u :
				    ((draw_count <= 4u) ? 1u : ((draw_count <= 8u) ? 2u :
				    ((draw_count <= 16u) ? 3u : 4u)));
				uint64_t tune_sig = az_tune_mix(
				    az_tune_mix(1469598103934665603ULL, (wb << 32) | hb),
				    eff_rp.color_mask);
				for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
					if ((eff_rp.color_mask & (1u << i)) == 0u || eff_rp.colors[i].tex == NULL) continue;
					tune_sig = az_tune_mix(tune_sig, ((uint64_t)eff_rp.colors[i].tex->layout.fmt.mtl_fmt << 8) |
					    ((uint64_t)eff_rp.colors[i].tex->is_memoryless << 4) | i);
				}
				tune_sig = az_tune_mix(tune_sig, ((uint64_t)db << 1) | (has_fbfetch ? 1u : 0u));
				if (small_tune || screen_tune) tune_sig = az_tune_mix(tune_sig, draw_fbfetch_cmask);
				/* Screen fills and clips with different draw counts have very
				 * different fragment costs. Keep these few expensive keys distinct. */
				if (screen_tune) tune_sig = az_tune_mix(tune_sig, ((uint64_t)draw_count << 1) |
				    (saw_partial_scissor ? 1u : 0u));
				tune_mode = az_tune_decide(tdev, tune_sig, &tune_slot, (small_tune || screen_tune) ? &eff_rp : NULL,
				    draw_count, draw_fbfetch_cmask);
			}
		}
		if (screen_tune && (tune_mode == 1 || force_sysmem)) {
			az_tex_t *scratch = az_batch_screen_scratch(ctx, scratch1->tex);
			if (scratch) {
				eff_rp.colors[1].tex = scratch;
			} else {
				/* No packets reference this timing slot yet. Keep rendering in GMEM. */
				if (tune_slot >= 0) az_tune_cancel(tune_slot);
				tune_slot = tune_mode = -1;
			}
		}
		const bool want_gmem = (tune_mode == 0) ? true : ((tune_mode == 1) ? false : want_gmem_rule);
		if (tune_slot >= 0) {
			az_tune_stamp(ctx, tune_slot, 0u);
		}

		bool fallback_sysmem = !want_gmem;
		if (want_gmem) {
			az_gmem_exec_opts_t gopts;
			bool timed_binned = false;
			memset(&gopts, 0, sizeof(gopts));
			gopts.has_fbfetch = has_fbfetch;
			gopts.force_gmem = force_gmem;
			if (probe_dense_screen && screen_tune && (tune_slot >= 0 || force_gmem))
				gopts.timed_screen_binned = &timed_binned;
			gopts.screen_visibility = (tune_slot < 0 || probe_dense_screen) && screen_pair && store0_pair && !screen_sample_alias &&
			    eff_rp.color_mask == 3u && tile_clip_safe && tile_prefix_safe && binning_raster_safe &&
			    !has_rt_tex_hazard && can_discard_mrt1 && exact_fetch_masks &&
			    draw_count >= 16u && draw_count <= 128u && out0->tex->layout.fmt.block_bytes == 4u &&
			    scratch1->tex->layout.fmt.block_bytes == 4u;
			gopts.tile_prefix_safe = tile_prefix_safe && tile_clip_safe &&
			    (saw_partial_scissor || saw_partial_viewport) && !has_rt_tex_hazard && draw_count >= 2u;
			gopts.app_visibility = !gopts.screen_visibility && !gopts.tile_prefix_safe &&
			    app_vsc_safe && tile_prefix_safe && binning_raster_safe &&
			    !has_rt_tex_hazard && !eff_rp.visibility_buf &&
			    eff_rp.array_length <= 1u && eff_rp.sample_count <= 1u &&
			    draw_count >= 48u && draw_count <= 512u;
			gopts.scratch_liveness = gopts.tile_prefix_safe && can_discard_mrt1 && has_fbfetch &&
			    eff_rp.color_mask == 3u && !rp->has_depth_stencil && rp->sample_count == 1u &&
			    out0->tex && !out0->tex->is_memoryless && scratch1->tex && scratch1->tex->is_memoryless &&
			    !scratch1->tex->bo_handle && !scratch1->tex->parent_tex && !scratch1->tex->parent_buf &&
			    !scratch1->resolve_tex && scratch1->load_action == AZ_MTL_LOAD_DONT_CARE &&
			    scratch1->store_action == AZ_MTL_STORE_DONT_CARE;
			/* Scratch is observable only through pixel-local framebuffer fetches.
			 * Enclose every consumer and its helper quad at the scissor edges. */
			az_scissor_desc_t scratch_clip;
			if (gopts.scratch_liveness && exact_fetch_masks && !az_sample_empty(scratch_reads)) {
				uint32_t x0 = scratch_reads.left > 2u ? (scratch_reads.left-2u) & ~1u : 0u;
				uint32_t y0 = scratch_reads.top > 2u ? (scratch_reads.top-2u) & ~1u : 0u;
				uint32_t x1 = (scratch_reads.right+3u) & ~1u;
				uint32_t y1 = (scratch_reads.bottom+3u) & ~1u;
				if (x1 > fb_w) x1 = fb_w;
				if (y1 > fb_h) y1 = fb_h;
				scratch_clip = (az_scissor_desc_t){x0, y0, x1-x0, y1-y0};
				if ((uint64_t)scratch_clip.width * scratch_clip.height <= fb_area / 2u)
					gopts.scratch_read_scissor = &scratch_clip;
			}
			gopts.has_dirty_rect = tile_clip_safe && saw_valid_draw_rect && (dirty_x0 < dirty_x1) && (dirty_y0 < dirty_y1);
			gopts.dirty_x0 = dirty_x0;
			gopts.dirty_y0 = dirty_y0;
			gopts.dirty_x1 = dirty_x1;
			gopts.dirty_y1 = dirty_y1;
			if (track_store0 && can_discard_mrt1 && eff_rp.color_mask == 3u &&
			    gopts.tile_prefix_safe && store0.x0 < store0.x1 && store0.y0 < store0.y1) {
				store0.x0 &= ~15u;
				store0.y0 &= ~3u;
				store0.x1 = (store0.x1 + 15u) & ~15u;
				store0.y1 = (store0.y1 + 3u) & ~3u;
				if (store0.x0 > dirty_x0 || store0.y0 > dirty_y0 ||
				    store0.x1 < dirty_x1 || store0.y1 < dirty_y1)
					gopts.store0_bounds = &store0;
			}
			if (gopts.has_dirty_rect && damage_count > 1u && damage_count <= AZ_GMEM_DAMAGE_RECTS) {
				gopts.regions = damage;
				gopts.region_count = damage_count;
			}
			rc = az_exec_render_pass_gmem(ctx, &eff_rp, cmds, cmd_count, draw_count,
			    &gopts, &fallback_sysmem);
			if (gopts.timed_screen_binned && !timed_binned && tune_slot >= 0) {
				pthread_mutex_lock(&g_tune_lock);
				g_tune_slot[tune_slot].ignore_sample = true;
				pthread_mutex_unlock(&g_tune_lock);
			}
			if (rc == 0 && !fallback_sysmem && used_viewport_region && gopts.regions &&
			    !any_clear && fb_w >= 1000u && fb_h >= 2000u) {
				static atomic_uint reported;
				if (atomic_load_explicit(&reported, memory_order_relaxed) < 6u &&
				    atomic_fetch_add_explicit(&reported, 1u, memory_order_relaxed) < 6u)
					fprintf(stderr, "[az-viewport-regions] %ux%u draws=%u regions=%u moved_pm=%u\n",
					    fb_w, fb_h, draw_count, damage_count, az_gmem_last_moved_permille());
			}
		}
		if (rc == 0 && fallback_sysmem) {
			/* A fallback timed as GMEM would teach a sysmem-vs-sysmem comparison. */
			if ((small_tune || screen_tune) && tune_slot >= 0 && want_gmem) {
				pthread_mutex_lock(&g_tune_lock);
				g_tune_slot[tune_slot].ignore_sample = true;
				pthread_mutex_unlock(&g_tune_lock);
			}
			rc = az_ensure_sysmem_rp_backing(&eff_rp);
			if (rc == 0) {
				rc = az_r2d_clear_attachments(ctx, &eff_rp);
			}
			if (rc == 0) {
				bool sysmem_started = false;
				rc = az_replay_3d_cmd_list(ctx, &eff_rp, cmds, cmd_count, true, NULL, &sysmem_started);
				if (rc == 0 && sysmem_started) {
					az_emit_sysmem_3d_epilogue(ctx);
				}
				if (rc == 0) {
					for (uint32_t i = 0; i < AZ_MAX_COLOR_ATTACHMENTS && rc == 0; i++) {
						if ((eff_rp.color_mask & (1u << i)) != 0u) {
							rc = az_sysmem_resolve_attachment(ctx, &eff_rp.colors[i],
							    eff_rp.width, eff_rp.height);
						}
					}
					if (rc == 0 && (eff_rp.has_depth_stencil & 1u) != 0u) {
						rc = az_sysmem_resolve_attachment(ctx, &eff_rp.depth,
						    eff_rp.width, eff_rp.height);
					}
				}
			}
		}
		if (rc == 0) {
			az_dev_t *dev = az_batch_dev(ctx);
			if (tune_slot >= 0) {
				az_tune_stamp(ctx, tune_slot, 1u);
			}
			if (dev != NULL) {
				if (small_tune && tune_mode >= 0)
					atomic_fetch_add_explicit(fallback_sysmem ? &dev->small_tuned_sysmem :
					    &dev->small_tuned_gmem, 1u, memory_order_relaxed);
				if (screen_tune && tune_mode >= 0)
					atomic_fetch_add_explicit(fallback_sysmem ? &dev->screen_tuned_sysmem :
					    &dev->screen_tuned_gmem, 1u, memory_order_relaxed);
				atomic_fetch_add_explicit(
				    fallback_sysmem ? &dev->passes_sysmem : &dev->passes_gmem,
				    1ULL, memory_order_relaxed);
				if (!fallback_sysmem && has_fbfetch) {
					atomic_fetch_add_explicit(&dev->gmem_fb_read, 1ULL, memory_order_relaxed);
				}
				if (fallback_sysmem) {
					if (has_rt_tex_hazard) {
						atomic_fetch_add_explicit(&dev->sysmem_fb_read, 1ULL, memory_order_relaxed);
					} else if (has_partial_dontcare) {
						atomic_fetch_add_explicit(&dev->sysmem_partial_dc, 1ULL, memory_order_relaxed);
					} else if (want_gmem) {
						atomic_fetch_add_explicit(&dev->sysmem_gmem_plan, 1ULL, memory_order_relaxed);
					}
				}
				if (draw_count > 0u) {
					atomic_fetch_add_explicit(&dev->total_draws,
					    (uint64_t)draw_count, memory_order_relaxed);
				}
			}
		} else if (tune_slot >= 0) {
			az_tune_cancel(tune_slot);
		}
	}

	if (cmds != stack_cmds) {
		free(cmds);
	}
	*io_cur_hdr = NULL;
	return rc;
}
