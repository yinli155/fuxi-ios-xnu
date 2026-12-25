/*
 * AdrenoZero-Metal 零锁平铺 C 计划层实现 (az_cmd_stream.c)
 *
 * 100% 纯 C11 零锁实现，可同时在宿主机 x86_64 单元测试和 iOS 16.5 ARM64 真机编译运行。
 */
#include "az_cmd_stream.h"

#include <errno.h>
#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

static inline uint32_t
az_align_up_u32(uint32_t v, uint32_t align)
{
	return (v + (align - 1u)) & ~(align - 1u);
}

static inline uint64_t
az_pack_f32_pair(float a, float b)
{
	uint32_t ua = 0u, ub = 0u;
	memcpy(&ua, &a, sizeof(ua));
	memcpy(&ub, &b, sizeof(ub));
	return (uint64_t)ua | ((uint64_t)ub << 32);
}

static inline bool
az_f32_eq(float a, float b)
{
	uint32_t ua = 0u, ub = 0u;
	memcpy(&ua, &a, sizeof(ua));
	memcpy(&ub, &b, sizeof(ub));
	return ua == ub;
}

/* ---- 页链 Bump Arena ---- */

static void
az_arena_init(az_arena_t *a, uint32_t default_chunk_bytes)
{
	memset(a, 0, sizeof(*a));
	a->default_chunk_bytes = default_chunk_bytes >= 4096u ? default_chunk_bytes : AZ_ARENA_DEFAULT_CHUNK_BYTES;
}

static void
az_arena_reset(az_arena_t *a)
{
	for (az_arena_chunk_t *c = a->head; c != NULL; c = c->next) {
		c->used = 0u;
	}
	a->cur = a->head;
}

static void
az_arena_destroy(az_arena_t *a)
{
	az_arena_chunk_t *c = a->head;
	while (c != NULL) {
		az_arena_chunk_t *next = c->next;
		free(c);
		c = next;
	}
	memset(a, 0, sizeof(*a));
}

static void *
az_arena_alloc(az_arena_t *a, uint32_t bytes, uint32_t align)
{
	const uint32_t req = az_align_up_u32(bytes, align);
	az_arena_chunk_t *c = a->cur;

	/* 沿既有空闲页链复用，命中时 0 次 malloc */
	while (c != NULL) {
		uint32_t off = az_align_up_u32(c->used, align);
		if (off <= c->capacity && req <= c->capacity - off) {
			c->used = off + req;
			a->cur = c;
			return c->data + off;
		}
		if (c->next == NULL) {
			break;
		}
		c = c->next;
	}

	uint32_t cap = a->default_chunk_bytes;
	if (req > cap) {
		cap = az_align_up_u32(req, 4096u);
	}
	az_arena_chunk_t *fresh = (az_arena_chunk_t *)malloc(sizeof(az_arena_chunk_t) + cap);
	if (fresh == NULL) {
		return NULL;
	}
	fresh->next = NULL;
	fresh->capacity = cap;
	fresh->used = req;

	if (a->head == NULL) {
		a->head = fresh;
	} else {
		/* 挂在链尾 */
		az_arena_chunk_t *tail = c != NULL ? c : a->head;
		while (tail->next != NULL) {
			tail = tail->next;
		}
		tail->next = fresh;
	}
	a->cur = fresh;
	a->chunk_count++;
	a->total_allocated_bytes += sizeof(az_arena_chunk_t) + cap;
	return fresh->data;
}

static void *
az_stream_emit_raw(az_cmd_stream_t *s, uint16_t op, uint16_t flags, uint32_t total_size)
{
	if (s == NULL || s->has_error) {
		return NULL;
	}
	const uint32_t aligned = az_align_up_u32(total_size, AZ_CMD_ALIGN);
	az_cmd_hdr_t *hdr = (az_cmd_hdr_t *)az_arena_alloc(&s->cmd_arena, aligned, AZ_CMD_ALIGN);
	if (hdr == NULL) {
		az_cmd_stream_fail(s, "cmd_arena out of memory");
		return NULL;
	}
	memset(hdr, 0, aligned);
	hdr->op = op;
	hdr->flags = flags;
	hdr->size = aligned;
	s->stats.cmd_count++;
	s->stats.cmd_bytes += aligned;
	return hdr;
}

/* ---- 跟踪器初始化与重置 ---- */

static void
az_stage_bindings_reset(az_stage_bindings_t *b)
{
	memset(b, 0, sizeof(*b));
	for (uint32_t i = 0u; i < AZ_MAX_SAMPLER_SLOTS; i++) {
		b->samps[i].lod_min = 0.0f;
		b->samps[i].lod_max = FLT_MAX;
	}
}

static void
az_render_tracker_reset(az_render_tracker_t *r)
{
	memset(r, 0, sizeof(*r));
	r->raster_ds.line_width = 1.0f;
	az_stage_bindings_reset(&r->vs);
	az_stage_bindings_reset(&r->fs);
}

static void
az_compute_tracker_reset(az_compute_tracker_t *c)
{
	memset(c, 0, sizeof(*c));
	az_stage_bindings_reset(&c->cs);
}

static inline az_stage_bindings_t *
az_pick_stage(az_cmd_stream_t *s, az_bind_stage_t stage)
{
	if (stage == AZ_BIND_STAGE_VERTEX) {
		return &s->render.vs;
	}
	if (stage == AZ_BIND_STAGE_FRAGMENT) {
		return &s->render.fs;
	}
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		return &s->compute.cs;
	}
	return NULL;
}

static inline uint32_t
az_count_dirty_stage(const az_stage_bindings_t *b)
{
	uint32_t n = 0u;
	n += (uint32_t)__builtin_popcount(b->dirty_buf_mask);
	n += (uint32_t)__builtin_popcountll(b->dirty_tex_mask[0]);
	n += (uint32_t)__builtin_popcountll(b->dirty_tex_mask[1]);
	n += (uint32_t)__builtin_popcount(b->dirty_samp_mask);
	return n;
}

static uint32_t
az_pack_dirty_stage(az_stage_bindings_t *b, uint8_t stage, az_bind_entry_t *out, uint32_t idx)
{
	uint32_t bm = b->dirty_buf_mask;
	while (bm != 0u) {
		uint32_t slot = (uint32_t)__builtin_ctz(bm);
		bm &= bm - 1u;
		const az_slot_buf_t *sb = &b->bufs[slot];
		out[idx].stage = stage;
		out[idx].kind = sb->kind;
		out[idx].slot = (uint16_t)slot;
		out[idx].length = (sb->kind == (uint8_t)AZ_BIND_NONE) ? (uint32_t)AZ_BIND_BUFFER : sb->length;
		out[idx].ptr = (void *)sb->ptr;
		out[idx].offset = sb->offset;
		idx++;
	}
	b->dirty_buf_mask = 0u;

	for (uint32_t w = 0u; w < 2u; w++) {
		uint64_t tm = b->dirty_tex_mask[w];
		while (tm != 0ULL) {
			uint32_t bit = (uint32_t)__builtin_ctzll(tm);
			tm &= tm - 1ULL;
			uint32_t slot = w * 64u + bit;
			out[idx].stage = stage;
			out[idx].kind = b->texs[slot] != NULL ? (uint8_t)AZ_BIND_TEXTURE : (uint8_t)AZ_BIND_NONE;
			out[idx].slot = (uint16_t)slot;
			out[idx].length = b->texs[slot] != NULL ? 0u : (uint32_t)AZ_BIND_TEXTURE;
			out[idx].ptr = b->texs[slot];
			out[idx].offset = 0ULL;
			idx++;
		}
		b->dirty_tex_mask[w] = 0ULL;
	}

	uint32_t sm = b->dirty_samp_mask;
	while (sm != 0u) {
		uint32_t slot = (uint32_t)__builtin_ctz(sm);
		sm &= sm - 1u;
		const az_slot_samp_t *ss = &b->samps[slot];
		out[idx].stage = stage;
		out[idx].kind = ss->samp != NULL ? (uint8_t)AZ_BIND_SAMPLER : (uint8_t)AZ_BIND_NONE;
		out[idx].slot = (uint16_t)slot;
		out[idx].length = ss->samp != NULL ? 0u : (uint32_t)AZ_BIND_SAMPLER;
		out[idx].ptr = ss->samp;
		out[idx].offset = az_pack_f32_pair(ss->lod_min, ss->lod_max);
		idx++;
	}
	b->dirty_samp_mask = 0u;
	return idx;
}

static int
az_flush_render_dirty(az_cmd_stream_t *s)
{
	az_render_tracker_t *r = &s->render;
	const uint32_t flags = r->dirty_flags;
	if (flags == 0u) {
		return 0;
	}

	if ((flags & AZ_DIRTY_PSO) != 0u && r->pso != NULL) {
		az_cmd_bind_render_pso_t *cmd = (az_cmd_bind_render_pso_t *)az_stream_emit_raw(
		    s, AZ_OP_BIND_RENDER_PSO, 0u, (uint32_t)sizeof(*cmd));
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->pso = r->pso;
	}

	if ((flags & AZ_DIRTY_VIEWPORT) != 0u && r->has_viewport && r->viewport_count > 0u) {
		uint32_t sz = (uint32_t)offsetof(az_cmd_set_viewport_t, viewports) +
		    r->viewport_count * (uint32_t)sizeof(az_viewport_desc_t);
		az_cmd_set_viewport_t *cmd = (az_cmd_set_viewport_t *)az_stream_emit_raw(
		    s, AZ_OP_SET_VIEWPORT, 0u, sz);
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->count = r->viewport_count;
		memcpy(cmd->viewports, r->viewports, r->viewport_count * sizeof(az_viewport_desc_t));
	}

	if ((flags & AZ_DIRTY_SCISSOR) != 0u && r->has_scissor && r->scissor_count > 0u) {
		uint32_t sz = (uint32_t)offsetof(az_cmd_set_scissor_t, scissors) +
		    r->scissor_count * (uint32_t)sizeof(az_scissor_desc_t);
		az_cmd_set_scissor_t *cmd = (az_cmd_set_scissor_t *)az_stream_emit_raw(
		    s, AZ_OP_SET_SCISSOR, 0u, sz);
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->count = r->scissor_count;
		memcpy(cmd->scissors, r->scissors, r->scissor_count * sizeof(az_scissor_desc_t));
	}

	if ((flags & AZ_DIRTY_RASTER_DS) != 0u) {
		az_cmd_set_raster_ds_t *cmd = (az_cmd_set_raster_ds_t *)az_stream_emit_raw(
		    s, AZ_OP_SET_RASTER_DS, 0u, (uint32_t)sizeof(*cmd));
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->state = r->raster_ds;
	}

	if ((flags & AZ_DIRTY_BINDINGS) != 0u) {
		uint32_t total = az_count_dirty_stage(&r->vs) + az_count_dirty_stage(&r->fs);
		if (total > 0u) {
			uint32_t sz = (uint32_t)offsetof(az_cmd_set_bindings_t, entries) +
			    total * (uint32_t)sizeof(az_bind_entry_t);
			az_cmd_set_bindings_t *cmd = (az_cmd_set_bindings_t *)az_stream_emit_raw(
			    s, AZ_OP_SET_BINDINGS, 0u, sz);
			if (cmd == NULL) {
				return -ENOMEM;
			}
			cmd->count = total;
			uint32_t idx = az_pack_dirty_stage(&r->vs, (uint8_t)AZ_BIND_STAGE_VERTEX, cmd->entries, 0u);
			(void)az_pack_dirty_stage(&r->fs, (uint8_t)AZ_BIND_STAGE_FRAGMENT, cmd->entries, idx);
		}
	}

	r->dirty_flags = 0u;
	return 0;
}

static int
az_flush_compute_dirty(az_cmd_stream_t *s)
{
	az_compute_tracker_t *c = &s->compute;
	const uint32_t flags = c->dirty_flags;
	if (flags == 0u && c->dirty_tg_mask == 0u) {
		return 0;
	}

	if ((flags & AZ_DIRTY_PSO) != 0u && c->pso != NULL) {
		az_cmd_bind_compute_pso_t *cmd = (az_cmd_bind_compute_pso_t *)az_stream_emit_raw(
		    s, AZ_OP_BIND_COMPUTE_PSO, 0u, (uint32_t)sizeof(*cmd));
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->pso = c->pso;
	}

	uint32_t tgm = c->dirty_tg_mask;
	while (tgm != 0u) {
		uint32_t slot = (uint32_t)__builtin_ctz(tgm);
		tgm &= tgm - 1u;
		az_cmd_set_tg_memory_t *cmd = (az_cmd_set_tg_memory_t *)az_stream_emit_raw(
		    s, AZ_OP_SET_TG_MEMORY, 0u, (uint32_t)sizeof(*cmd));
		if (cmd == NULL) {
			return -ENOMEM;
		}
		cmd->slot = slot;
		cmd->length = c->tg_mem_len[slot];
	}
	c->dirty_tg_mask = 0u;

	if ((flags & AZ_DIRTY_BINDINGS) != 0u) {
		uint32_t total = az_count_dirty_stage(&c->cs);
		if (total > 0u) {
			uint32_t sz = (uint32_t)offsetof(az_cmd_set_bindings_t, entries) +
			    total * (uint32_t)sizeof(az_bind_entry_t);
			az_cmd_set_bindings_t *cmd = (az_cmd_set_bindings_t *)az_stream_emit_raw(
			    s, AZ_OP_SET_BINDINGS, 0u, sz);
			if (cmd == NULL) {
				return -ENOMEM;
			}
			cmd->count = total;
			(void)az_pack_dirty_stage(&c->cs, (uint8_t)AZ_BIND_STAGE_COMPUTE, cmd->entries, 0u);
		}
	}

	c->dirty_flags = 0u;
	return 0;
}

/* ---- 公开生命周期 API ---- */

void
az_cmd_stream_init(az_cmd_stream_t *s, uint32_t chunk_bytes)
{
	if (s == NULL) {
		return;
	}
	memset(s, 0, sizeof(*s));
	az_arena_init(&s->cmd_arena, chunk_bytes);
	az_arena_init(&s->data_arena, chunk_bytes);
	az_render_tracker_reset(&s->render);
	az_compute_tracker_reset(&s->compute);
}

void
az_cmd_stream_reset(az_cmd_stream_t *s)
{
	if (s == NULL) {
		return;
	}
	az_arena_reset(&s->cmd_arena);
	az_arena_reset(&s->data_arena);
	az_render_tracker_reset(&s->render);
	az_compute_tracker_reset(&s->compute);
	memset(&s->stats, 0, sizeof(s->stats));
	s->has_error = false;
	s->error_msg[0] = '\0';
}

void
az_cmd_stream_destroy(az_cmd_stream_t *s)
{
	if (s == NULL) {
		return;
	}
	az_arena_destroy(&s->cmd_arena);
	az_arena_destroy(&s->data_arena);
	memset(s, 0, sizeof(*s));
}

void
az_cmd_stream_fail(az_cmd_stream_t *s, const char *reason)
{
	if (s == NULL || s->has_error) {
		return;
	}
	s->has_error = true;
	snprintf(s->error_msg, sizeof(s->error_msg), "%s", reason != NULL ? reason : "unknown stream error");
}

/* ---- Render Pass 录制 ---- */

int
az_cmd_begin_render_pass(az_cmd_stream_t *s, const az_cmd_begin_render_pass_t *pass_template)
{
	if (s == NULL || pass_template == NULL) {
		return -EINVAL;
	}
	az_cmd_begin_render_pass_t *cmd = (az_cmd_begin_render_pass_t *)az_stream_emit_raw(
	    s, AZ_OP_BEGIN_RENDER_PASS, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	az_cmd_hdr_t saved_hdr = cmd->hdr;
	*cmd = *pass_template;
	cmd->hdr = saved_hdr;

	az_render_tracker_reset(&s->render);
	s->render.active_rp = cmd;
	s->render.active = 1u;
	s->stats.render_passes++;
	return 0;
}

void
az_cmd_set_pass_memoryless_mask(az_cmd_stream_t *s, uint16_t memoryless_att_mask)
{
	if (s == NULL || s->has_error || !s->render.active || s->render.active_rp == NULL) {
		return;
	}
	s->render.memoryless_att_mask = memoryless_att_mask;
	az_cmd_begin_render_pass_t *rp = s->render.active_rp;
	for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
		if ((rp->color_mask & (1u << i)) != 0u && (memoryless_att_mask & (uint16_t)(1u << i)) != 0u) {
			az_cmd_normalize_memoryless_actions(true, &rp->colors[i].load_action, &rp->colors[i].store_action);
		}
	}
	if ((rp->has_depth_stencil & 1u) != 0u && (memoryless_att_mask & (uint16_t)(1u << 8)) != 0u) {
		az_cmd_normalize_memoryless_actions(true, &rp->depth.load_action, &rp->depth.store_action);
	}
	if ((rp->has_depth_stencil & 2u) != 0u && (memoryless_att_mask & (uint16_t)(1u << 9)) != 0u) {
		az_cmd_normalize_memoryless_actions(true, &rp->stencil.load_action, &rp->stencil.store_action);
	}
}

void
az_cmd_set_color_store_action(az_cmd_stream_t *s, uint32_t index, uint32_t store_action)
{
	if (s == NULL || s->has_error || !s->render.active || s->render.active_rp == NULL ||
	    index >= AZ_MAX_COLOR_ATTACHMENTS) {
		return;
	}
	if ((s->render.memoryless_att_mask & (uint16_t)(1u << index)) != 0u) {
		az_cmd_normalize_memoryless_actions(true, NULL, &store_action);
	}
	s->render.active_rp->colors[index].store_action = store_action;
}

void
az_cmd_set_depth_store_action(az_cmd_stream_t *s, uint32_t store_action)
{
	if (s == NULL || s->has_error || !s->render.active || s->render.active_rp == NULL) {
		return;
	}
	if ((s->render.memoryless_att_mask & (uint16_t)(1u << 8)) != 0u) {
		az_cmd_normalize_memoryless_actions(true, NULL, &store_action);
	}
	s->render.active_rp->depth.store_action = store_action;
}

void
az_cmd_set_stencil_store_action(az_cmd_stream_t *s, uint32_t store_action)
{
	if (s == NULL || s->has_error || !s->render.active || s->render.active_rp == NULL) {
		return;
	}
	if ((s->render.memoryless_att_mask & (uint16_t)(1u << 9)) != 0u) {
		az_cmd_normalize_memoryless_actions(true, NULL, &store_action);
	}
	s->render.active_rp->stencil.store_action = store_action;
}

int
az_cmd_end_render_pass(az_cmd_stream_t *s)
{
	if (s == NULL) {
		return -EINVAL;
	}
	/* 兜底保护：Memoryless 附件严格归一化 (禁止写回 DDR)；非 Memoryless 附件若以 MTLStoreActionUnknown (4) 开启却未定案，按 resolve 存在与否安全补全 */
	if (s->render.active_rp != NULL) {
		az_cmd_begin_render_pass_t *rp = s->render.active_rp;
		const uint16_t ml_mask = s->render.memoryless_att_mask;
		for (uint32_t i = 0u; i < AZ_MAX_COLOR_ATTACHMENTS; i++) {
			if ((rp->color_mask & (1u << i)) == 0u) {
				continue;
			}
			if ((ml_mask & (uint16_t)(1u << i)) != 0u) {
				az_cmd_normalize_memoryless_actions(true, &rp->colors[i].load_action, &rp->colors[i].store_action);
			} else if (rp->colors[i].store_action == 4u) {
				rp->colors[i].store_action = (rp->colors[i].resolve_tex != NULL) ? 2u : 1u;
			}
		}
		if ((rp->has_depth_stencil & 1u) != 0u) {
			if ((ml_mask & (uint16_t)(1u << 8)) != 0u) {
				az_cmd_normalize_memoryless_actions(true, &rp->depth.load_action, &rp->depth.store_action);
			} else if (rp->depth.store_action == 4u) {
				rp->depth.store_action = (rp->depth.resolve_tex != NULL) ? 2u : 1u;
			}
		}
		if ((rp->has_depth_stencil & 2u) != 0u) {
			if ((ml_mask & (uint16_t)(1u << 9)) != 0u) {
				az_cmd_normalize_memoryless_actions(true, &rp->stencil.load_action, &rp->stencil.store_action);
			} else if (rp->stencil.store_action == 4u) {
				rp->stencil.store_action = 1u;
			}
		}
		s->render.active_rp = NULL;
		s->render.memoryless_att_mask = 0u;
	}
	az_cmd_hdr_t *cmd = (az_cmd_hdr_t *)az_stream_emit_raw(
	    s, AZ_OP_END_RENDER_PASS, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	s->render.active = 0u;
	return 0;
}

void
az_cmd_set_render_pso(az_cmd_stream_t *s, az_render_pso_t *pso)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.pso == pso) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.pso = pso;
	s->render.dirty_flags |= AZ_DIRTY_PSO;
}

void
az_cmd_set_viewports(az_cmd_stream_t *s, const az_viewport_desc_t *vps, uint32_t count)
{
	if (s == NULL || s->has_error || vps == NULL || count == 0u) {
		return;
	}
	if (count > AZ_MAX_VIEWPORTS) {
		count = AZ_MAX_VIEWPORTS;
	}
	if (s->render.has_viewport && s->render.viewport_count == count &&
	    memcmp(s->render.viewports, vps, count * sizeof(az_viewport_desc_t)) == 0) {
		s->stats.pruned_calls++;
		return;
	}
	memcpy(s->render.viewports, vps, count * sizeof(az_viewport_desc_t));
	s->render.viewport_count = count;
	s->render.has_viewport = 1u;
	s->render.dirty_flags |= AZ_DIRTY_VIEWPORT;
}

void
az_cmd_set_scissors(az_cmd_stream_t *s, const az_scissor_desc_t *scs, uint32_t count)
{
	if (s == NULL || s->has_error || scs == NULL || count == 0u) {
		return;
	}
	if (count > AZ_MAX_SCISSORS) {
		count = AZ_MAX_SCISSORS;
	}
	if (s->render.has_scissor && s->render.scissor_count == count &&
	    memcmp(s->render.scissors, scs, count * sizeof(az_scissor_desc_t)) == 0) {
		s->stats.pruned_calls++;
		return;
	}
	memcpy(s->render.scissors, scs, count * sizeof(az_scissor_desc_t));
	s->render.scissor_count = count;
	s->render.has_scissor = 1u;
	s->render.dirty_flags |= AZ_DIRTY_SCISSOR;
}

void
az_cmd_set_cull_mode(az_cmd_stream_t *s, uint32_t cull_mode)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.raster_ds.cull_mode == cull_mode) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.cull_mode = cull_mode;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_front_winding(az_cmd_stream_t *s, uint32_t winding)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.raster_ds.winding == winding) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.winding = winding;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_fill_mode(az_cmd_stream_t *s, uint32_t fill_mode)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.raster_ds.fill_mode == fill_mode) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.fill_mode = fill_mode;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_depth_clip_mode(az_cmd_stream_t *s, uint32_t clip_mode)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.raster_ds.depth_clip_mode == clip_mode) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.depth_clip_mode = clip_mode;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_depth_bias(az_cmd_stream_t *s, float bias, float slope, float clamp)
{
	if (s == NULL || s->has_error) {
		return;
	}
	az_raster_ds_state_t *st = &s->render.raster_ds;
	if (az_f32_eq(st->depth_bias, bias) && az_f32_eq(st->depth_slope_scale, slope) &&
	    az_f32_eq(st->depth_bias_clamp, clamp)) {
		s->stats.pruned_calls++;
		return;
	}
	st->depth_bias = bias;
	st->depth_slope_scale = slope;
	st->depth_bias_clamp = clamp;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_line_width(az_cmd_stream_t *s, float width)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (az_f32_eq(s->render.raster_ds.line_width, width)) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.line_width = width;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_depth_stencil(az_cmd_stream_t *s, az_ds_t *ds)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->render.raster_ds.ds_state == ds) {
		s->stats.pruned_calls++;
		return;
	}
	s->render.raster_ds.ds_state = ds;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_stencil_ref(az_cmd_stream_t *s, uint32_t front_ref, uint32_t back_ref)
{
	if (s == NULL || s->has_error) {
		return;
	}
	az_raster_ds_state_t *st = &s->render.raster_ds;
	if (st->stencil_front_ref == front_ref && st->stencil_back_ref == back_ref) {
		s->stats.pruned_calls++;
		return;
	}
	st->stencil_front_ref = front_ref;
	st->stencil_back_ref = back_ref;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_blend_color(az_cmd_stream_t *s, float r, float g, float b, float a)
{
	if (s == NULL || s->has_error) {
		return;
	}
	float *bc = s->render.raster_ds.blend_color;
	if (az_f32_eq(bc[0], r) && az_f32_eq(bc[1], g) && az_f32_eq(bc[2], b) && az_f32_eq(bc[3], a)) {
		s->stats.pruned_calls++;
		return;
	}
	bc[0] = r;
	bc[1] = g;
	bc[2] = b;
	bc[3] = a;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

void
az_cmd_set_visibility_mode(az_cmd_stream_t *s, uint32_t mode, uint64_t offset)
{
	if (s == NULL || s->has_error) {
		return;
	}
	az_raster_ds_state_t *st = &s->render.raster_ds;
	if (st->visibility_mode == mode && st->visibility_offset == offset) {
		s->stats.pruned_calls++;
		return;
	}
	st->visibility_mode = mode;
	st->visibility_offset = offset;
	s->render.dirty_flags |= AZ_DIRTY_RASTER_DS;
}

/* ---- 跨 Stage 统一资源绑定（零锁 + 脏掩码剪枝） ---- */

void
az_cmd_set_buffer(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_buf_t *buf, uint64_t offset)
{
	if (s == NULL || s->has_error || slot >= AZ_MAX_BUFFER_SLOTS) {
		return;
	}
	az_stage_bindings_t *b = az_pick_stage(s, stage);
	if (b == NULL) {
		return;
	}
	const uint8_t kind = buf != NULL ? (uint8_t)AZ_BIND_BUFFER : (uint8_t)AZ_BIND_NONE;
	az_slot_buf_t *cur = &b->bufs[slot];
	if (cur->kind == kind && cur->ptr == buf && cur->offset == offset && cur->length == 0u) {
		s->stats.pruned_calls++;
		return;
	}
	cur->kind = kind;
	cur->length = 0u;
	cur->ptr = buf;
	cur->offset = offset;
	b->dirty_buf_mask |= (1u << slot);
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
	} else {
		s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
	}
}

void
az_cmd_set_buffer_offset(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, uint64_t offset)
{
	if (s == NULL || s->has_error || slot >= AZ_MAX_BUFFER_SLOTS) {
		return;
	}
	az_stage_bindings_t *b = az_pick_stage(s, stage);
	if (b == NULL) {
		return;
	}
	az_slot_buf_t *cur = &b->bufs[slot];
	if (cur->kind != AZ_BIND_BUFFER) {
		return;
	}
	if (cur->offset == offset) {
		s->stats.pruned_calls++;
		return;
	}
	cur->offset = offset;
	b->dirty_buf_mask |= (1u << slot);
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
	} else {
		s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
	}
}

int
az_cmd_set_bytes(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, const void *bytes, uint32_t length)
{
	if (s == NULL || s->has_error) {
		return -EINVAL;
	}
	if (slot >= AZ_MAX_BUFFER_SLOTS || length > AZ_MAX_INLINE_BYTES) {
		az_cmd_stream_fail(s, "setBytes slot or length (>4096) out of range");
		return -EINVAL;
	}
	az_stage_bindings_t *b = az_pick_stage(s, stage);
	if (b == NULL) {
		return -EINVAL;
	}
	az_slot_buf_t *cur = &b->bufs[slot];
	if (bytes == NULL || length == 0u) {
		if (cur->kind == AZ_BIND_NONE) {
			s->stats.pruned_calls++;
			return 0;
		}
		cur->kind = AZ_BIND_NONE;
		cur->ptr = NULL;
		cur->length = 0u;
		cur->offset = 0ULL;
		b->dirty_buf_mask |= (1u << slot);
		if (stage == AZ_BIND_STAGE_COMPUTE) {
			s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
		} else {
			s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
		}
		return 0;
	}

	/* 若上一次绑定的内联字节内容完全一致，直接 0 分配剪枝 */
	if (cur->kind == AZ_BIND_INLINE_BYTES && cur->length == length && cur->ptr != NULL &&
	    memcmp(cur->ptr, bytes, length) == 0) {
		s->stats.pruned_calls++;
		return 0;
	}

	void *copy = az_arena_alloc(&s->data_arena, length, AZ_INLINE_BYTES_ALIGN);
	if (copy == NULL) {
		az_cmd_stream_fail(s, "data_arena out of memory");
		return -ENOMEM;
	}
	memcpy(copy, bytes, length);
	s->stats.inline_bytes += length;

	cur->kind = AZ_BIND_INLINE_BYTES;
	cur->length = length;
	cur->ptr = copy;
	cur->offset = 0ULL;
	b->dirty_buf_mask |= (1u << slot);
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
	} else {
		s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
	}
	return 0;
}

void
az_cmd_set_texture(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_tex_t *tex)
{
	if (s == NULL || s->has_error || slot >= AZ_MAX_TEXTURE_SLOTS) {
		return;
	}
	az_stage_bindings_t *b = az_pick_stage(s, stage);
	if (b == NULL) {
		return;
	}
	if (b->texs[slot] == tex) {
		s->stats.pruned_calls++;
		return;
	}
	b->texs[slot] = tex;
	b->dirty_tex_mask[slot >> 6] |= (1ULL << (slot & 63u));
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
	} else {
		s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
	}
}

void
az_cmd_set_sampler(az_cmd_stream_t *s, az_bind_stage_t stage, uint32_t slot, az_samp_t *samp, float lod_min, float lod_max)
{
	if (s == NULL || s->has_error || slot >= AZ_MAX_SAMPLER_SLOTS) {
		return;
	}
	az_stage_bindings_t *b = az_pick_stage(s, stage);
	if (b == NULL) {
		return;
	}
	az_slot_samp_t *cur = &b->samps[slot];
	if (cur->samp == samp && az_f32_eq(cur->lod_min, lod_min) && az_f32_eq(cur->lod_max, lod_max)) {
		s->stats.pruned_calls++;
		return;
	}
	cur->samp = samp;
	cur->lod_min = lod_min;
	cur->lod_max = lod_max;
	b->dirty_samp_mask |= (1u << slot);
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		s->compute.dirty_flags |= AZ_DIRTY_BINDINGS;
	} else {
		s->render.dirty_flags |= AZ_DIRTY_BINDINGS;
	}
}

/* ---- Draw 命令 ---- */

int
az_cmd_draw(az_cmd_stream_t *s, uint32_t primitive, uint32_t vertex_start, uint32_t vertex_count,
    uint32_t instance_count, uint32_t base_instance)
{
	if (s == NULL || s->has_error) {
		return -EINVAL;
	}
	if (vertex_count == 0u || instance_count == 0u) {
		return 0;
	}
	int rc = az_flush_render_dirty(s);
	if (rc != 0) {
		return rc;
	}
	az_cmd_draw_t *cmd = (az_cmd_draw_t *)az_stream_emit_raw(s, AZ_OP_DRAW, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->primitive = primitive;
	cmd->vertex_start = vertex_start;
	cmd->vertex_count = vertex_count;
	cmd->instance_count = instance_count;
	cmd->base_instance = base_instance;
	s->stats.draws++;
	return 0;
}

int
az_cmd_draw_indexed(az_cmd_stream_t *s, uint32_t primitive, uint32_t index_count, uint32_t index_type,
    az_buf_t *index_buf, uint64_t index_offset, uint32_t instance_count, int32_t base_vertex, uint32_t base_instance)
{
	if (s == NULL || s->has_error || index_buf == NULL) {
		return -EINVAL;
	}
	if (index_count == 0u || instance_count == 0u) {
		return 0;
	}
	int rc = az_flush_render_dirty(s);
	if (rc != 0) {
		return rc;
	}
	az_cmd_draw_indexed_t *cmd = (az_cmd_draw_indexed_t *)az_stream_emit_raw(
	    s, AZ_OP_DRAW_INDEXED, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->primitive = primitive;
	cmd->index_count = index_count;
	cmd->index_type = index_type;
	cmd->instance_count = instance_count;
	cmd->base_vertex = base_vertex;
	cmd->base_instance = base_instance;
	cmd->index_buf = index_buf;
	cmd->index_offset = index_offset;
	s->stats.draws++;
	return 0;
}

int
az_cmd_draw_indirect(az_cmd_stream_t *s, uint32_t primitive, bool is_indexed, uint32_t index_type,
    az_buf_t *indirect_buf, uint64_t indirect_offset, az_buf_t *index_buf, uint64_t index_offset)
{
	if (s == NULL || s->has_error || indirect_buf == NULL || (is_indexed && index_buf == NULL)) {
		return -EINVAL;
	}
	int rc = az_flush_render_dirty(s);
	if (rc != 0) {
		return rc;
	}
	az_cmd_draw_indirect_t *cmd = (az_cmd_draw_indirect_t *)az_stream_emit_raw(
	    s, AZ_OP_DRAW_INDIRECT, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->primitive = primitive;
	cmd->is_indexed = is_indexed ? 1u : 0u;
	cmd->index_type = index_type;
	cmd->indirect_buf = indirect_buf;
	cmd->indirect_offset = indirect_offset;
	cmd->index_buf = index_buf;
	cmd->index_offset = index_offset;
	s->stats.draws++;
	return 0;
}

/* ---- Compute 录制 ---- */

int
az_cmd_begin_compute(az_cmd_stream_t *s)
{
	if (s == NULL) {
		return -EINVAL;
	}
	az_cmd_hdr_t *cmd = (az_cmd_hdr_t *)az_stream_emit_raw(s, AZ_OP_BEGIN_COMPUTE, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	az_compute_tracker_reset(&s->compute);
	s->compute.active = 1u;
	return 0;
}

int
az_cmd_end_compute(az_cmd_stream_t *s)
{
	if (s == NULL) {
		return -EINVAL;
	}
	az_cmd_hdr_t *cmd = (az_cmd_hdr_t *)az_stream_emit_raw(s, AZ_OP_END_COMPUTE, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	s->compute.active = 0u;
	return 0;
}

void
az_cmd_set_compute_pso(az_cmd_stream_t *s, az_compute_pso_t *pso)
{
	if (s == NULL || s->has_error) {
		return;
	}
	if (s->compute.pso == pso) {
		s->stats.pruned_calls++;
		return;
	}
	s->compute.pso = pso;
	s->compute.dirty_flags |= AZ_DIRTY_PSO;
}

void
az_cmd_set_tg_memory(az_cmd_stream_t *s, uint32_t slot, uint32_t length)
{
	if (s == NULL || s->has_error || slot >= AZ_MAX_TG_MEM_SLOTS) {
		return;
	}
	if (s->compute.tg_mem_len[slot] == length) {
		s->stats.pruned_calls++;
		return;
	}
	s->compute.tg_mem_len[slot] = length;
	s->compute.dirty_tg_mask |= (1u << slot);
}

int
az_cmd_dispatch(az_cmd_stream_t *s, bool is_threads, const uint32_t grid[3], const uint32_t tg[3])
{
	if (s == NULL || s->has_error || grid == NULL || tg == NULL) {
		return -EINVAL;
	}
	if (grid[0] == 0u || grid[1] == 0u || grid[2] == 0u || tg[0] == 0u || tg[1] == 0u || tg[2] == 0u) {
		return 0;
	}
	int rc = az_flush_compute_dirty(s);
	if (rc != 0) {
		return rc;
	}
	az_cmd_dispatch_t *cmd = (az_cmd_dispatch_t *)az_stream_emit_raw(
	    s, AZ_OP_DISPATCH, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->is_threads = is_threads ? 1u : 0u;
	memcpy(cmd->grid, grid, sizeof(cmd->grid));
	memcpy(cmd->tg, tg, sizeof(cmd->tg));
	s->stats.dispatches++;
	return 0;
}

int
az_cmd_dispatch_indirect(az_cmd_stream_t *s, az_buf_t *indirect_buf, uint64_t offset, const uint32_t tg[3])
{
	if (s == NULL || s->has_error || indirect_buf == NULL || tg == NULL || (offset & 3ULL) != 0ULL) {
		return -EINVAL;
	}
	if (tg[0] == 0u || tg[1] == 0u || tg[2] == 0u) {
		return 0;
	}
	int rc = az_flush_compute_dirty(s);
	if (rc != 0) {
		return rc;
	}
	az_cmd_dispatch_indirect_t *cmd = (az_cmd_dispatch_indirect_t *)az_stream_emit_raw(
	    s, AZ_OP_DISPATCH_INDIRECT, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->indirect_buf = indirect_buf;
	cmd->indirect_offset = offset;
	memcpy(cmd->tg, tg, sizeof(cmd->tg));
	s->stats.dispatches++;
	return 0;
}

/* ---- Blit 录制 ---- */

int
az_cmd_blit_fill(az_cmd_stream_t *s, az_buf_t *dst, uint64_t offset, uint64_t length, uint8_t value)
{
	if (s == NULL || s->has_error || dst == NULL) {
		return -EINVAL;
	}
	if (length == 0ULL) {
		return 0;
	}
	az_cmd_blit_fill_t *cmd = (az_cmd_blit_fill_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_FILL, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->dst_buf = dst;
	cmd->offset = offset;
	cmd->length = length;
	cmd->value8 = (uint32_t)value;
	s->stats.blits++;
	return 0;
}

int
az_cmd_blit_copy_buf(az_cmd_stream_t *s, az_buf_t *src, uint64_t src_off,
    az_buf_t *dst, uint64_t dst_off, uint64_t size)
{
	if (s == NULL || s->has_error || src == NULL || dst == NULL) {
		return -EINVAL;
	}
	if (size == 0ULL) {
		return 0;
	}
	az_cmd_blit_copy_buf_t *cmd = (az_cmd_blit_copy_buf_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_COPY_BUF, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->src_buf = src;
	cmd->src_offset = src_off;
	cmd->dst_buf = dst;
	cmd->dst_offset = dst_off;
	cmd->size = size;
	s->stats.blits++;
	return 0;
}

int
az_cmd_blit_copy_tex(az_cmd_stream_t *s, az_tex_t *src, uint32_t src_slice, uint32_t src_level,
    const uint32_t src_origin[3], const uint32_t size[3],
    az_tex_t *dst, uint32_t dst_slice, uint32_t dst_level, const uint32_t dst_origin[3])
{
	if (s == NULL || s->has_error || src == NULL || dst == NULL || src_origin == NULL || size == NULL || dst_origin == NULL) {
		return -EINVAL;
	}
	az_cmd_blit_copy_tex_t *cmd = (az_cmd_blit_copy_tex_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_COPY_TEX, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->src_tex = src;
	cmd->src_slice = src_slice;
	cmd->src_level = src_level;
	memcpy(cmd->src_origin, src_origin, sizeof(cmd->src_origin));
	memcpy(cmd->size, size, sizeof(cmd->size));
	cmd->dst_tex = dst;
	cmd->dst_slice = dst_slice;
	cmd->dst_level = dst_level;
	memcpy(cmd->dst_origin, dst_origin, sizeof(cmd->dst_origin));
	s->stats.blits++;
	return 0;
}

int
az_cmd_blit_buf_to_tex(az_cmd_stream_t *s, az_buf_t *src, uint64_t src_off, uint64_t row_bytes, uint64_t img_bytes,
    const uint32_t size[3], az_tex_t *dst, uint32_t dst_slice, uint32_t dst_level, const uint32_t dst_origin[3])
{
	if (s == NULL || s->has_error || src == NULL || dst == NULL || size == NULL || dst_origin == NULL) {
		return -EINVAL;
	}
	az_cmd_blit_buf_tex_t *cmd = (az_cmd_blit_buf_tex_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_BUF_TO_TEX, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->buf = src;
	cmd->buf_offset = src_off;
	cmd->bytes_per_row = row_bytes;
	cmd->bytes_per_image = img_bytes;
	cmd->tex = dst;
	cmd->slice = dst_slice;
	cmd->level = dst_level;
	memcpy(cmd->origin, dst_origin, sizeof(cmd->origin));
	memcpy(cmd->size, size, sizeof(cmd->size));
	s->stats.blits++;
	return 0;
}

int
az_cmd_blit_tex_to_buf(az_cmd_stream_t *s, az_tex_t *src, uint32_t src_slice, uint32_t src_level,
    const uint32_t src_origin[3], const uint32_t size[3],
    az_buf_t *dst, uint64_t dst_off, uint64_t row_bytes, uint64_t img_bytes)
{
	if (s == NULL || s->has_error || src == NULL || dst == NULL || src_origin == NULL || size == NULL) {
		return -EINVAL;
	}
	az_cmd_blit_buf_tex_t *cmd = (az_cmd_blit_buf_tex_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_TEX_TO_BUF, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->buf = dst;
	cmd->buf_offset = dst_off;
	cmd->bytes_per_row = row_bytes;
	cmd->bytes_per_image = img_bytes;
	cmd->tex = src;
	cmd->slice = src_slice;
	cmd->level = src_level;
	memcpy(cmd->origin, src_origin, sizeof(cmd->origin));
	memcpy(cmd->size, size, sizeof(cmd->size));
	s->stats.blits++;
	return 0;
}

int
az_cmd_blit_gen_mips(az_cmd_stream_t *s, az_tex_t *tex)
{
	if (s == NULL || s->has_error || tex == NULL) {
		return -EINVAL;
	}
	az_cmd_blit_gen_mips_t *cmd = (az_cmd_blit_gen_mips_t *)az_stream_emit_raw(
	    s, AZ_OP_BLIT_GEN_MIPS, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->tex = tex;
	s->stats.blits++;
	return 0;
}

/* ---- 同步原语录制 ---- */

int
az_cmd_signal_event(az_cmd_stream_t *s, az_event_t *ev, uint64_t value)
{
	if (s == NULL || s->has_error || ev == NULL) {
		return -EINVAL;
	}
	az_cmd_event_op_t *cmd = (az_cmd_event_op_t *)az_stream_emit_raw(
	    s, AZ_OP_SIGNAL_EVENT, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->event = ev;
	cmd->value = value;
	return 0;
}

int
az_cmd_wait_event(az_cmd_stream_t *s, az_event_t *ev, uint64_t value)
{
	if (s == NULL || s->has_error || ev == NULL) {
		return -EINVAL;
	}
	az_cmd_event_op_t *cmd = (az_cmd_event_op_t *)az_stream_emit_raw(
	    s, AZ_OP_WAIT_EVENT, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->event = ev;
	cmd->value = value;
	return 0;
}

int
az_cmd_update_fence(az_cmd_stream_t *s, az_fence_t *fence, uint32_t stages)
{
	if (s == NULL || s->has_error || fence == NULL) {
		return -EINVAL;
	}
	az_cmd_fence_op_t *cmd = (az_cmd_fence_op_t *)az_stream_emit_raw(
	    s, AZ_OP_UPDATE_FENCE, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->fence = fence;
	cmd->stages = stages;
	return 0;
}

int
az_cmd_wait_fence(az_cmd_stream_t *s, az_fence_t *fence, uint32_t stages)
{
	if (s == NULL || s->has_error || fence == NULL) {
		return -EINVAL;
	}
	az_cmd_fence_op_t *cmd = (az_cmd_fence_op_t *)az_stream_emit_raw(
	    s, AZ_OP_WAIT_FENCE, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->fence = fence;
	cmd->stages = stages;
	return 0;
}

int
az_cmd_memory_barrier(az_cmd_stream_t *s, uint32_t scope, uint32_t after_stages, uint32_t before_stages)
{
	if (s == NULL || s->has_error) {
		return -EINVAL;
	}
	az_cmd_memory_barrier_t *cmd = (az_cmd_memory_barrier_t *)az_stream_emit_raw(
	    s, AZ_OP_MEMORY_BARRIER, 0u, (uint32_t)sizeof(*cmd));
	if (cmd == NULL) {
		return -ENOMEM;
	}
	cmd->scope = scope;
	cmd->after_stages = after_stages;
	cmd->before_stages = before_stages;
	return 0;
}

/* ---- 线性迭代与文本/JSON 计划导出 ---- */

void
az_cmd_stream_iter_begin(const az_cmd_stream_t *s, az_cmd_stream_iter_t *it)
{
	if (it == NULL) {
		return;
	}
	it->chunk = s != NULL ? s->cmd_arena.head : NULL;
	it->offset = 0u;
}

const az_cmd_hdr_t *
az_cmd_stream_iter_next(az_cmd_stream_iter_t *it)
{
	if (it == NULL) {
		return NULL;
	}
	while (it->chunk != NULL) {
		if (it->offset + sizeof(az_cmd_hdr_t) <= it->chunk->used) {
			const az_cmd_hdr_t *hdr = (const az_cmd_hdr_t *)(const void *)(it->chunk->data + it->offset);
			if (hdr->size < sizeof(az_cmd_hdr_t) || it->offset + hdr->size > it->chunk->used) {
				it->chunk = NULL;
				return NULL;
			}
			it->offset += hdr->size;
			return hdr;
		}
		it->chunk = it->chunk->next;
		it->offset = 0u;
	}
	return NULL;
}

const char *
az_cmd_op_name(uint16_t op)
{
	static const char *const names[AZ_OP_COUNT] = {
		"NOP",
		"BEGIN_RENDER_PASS",
		"END_RENDER_PASS",
		"BIND_RENDER_PSO",
		"SET_VIEWPORT",
		"SET_SCISSOR",
		"SET_RASTER_DS",
		"SET_BINDINGS",
		"DRAW",
		"DRAW_INDEXED",
		"DRAW_INDIRECT",
		"BEGIN_COMPUTE",
		"END_COMPUTE",
		"BIND_COMPUTE_PSO",
		"SET_TG_MEMORY",
		"DISPATCH",
		"DISPATCH_INDIRECT",
		"BLIT_FILL",
		"BLIT_COPY_BUF",
		"BLIT_COPY_TEX",
		"BLIT_BUF_TO_TEX",
		"BLIT_TEX_TO_BUF",
		"BLIT_GEN_MIPS",
		"SIGNAL_EVENT",
		"WAIT_EVENT",
		"UPDATE_FENCE",
		"WAIT_FENCE",
		"MEMORY_BARRIER",
	};
	return op < AZ_OP_COUNT ? names[op] : "UNKNOWN";
}

static void
az_sb_printf(char *out, size_t cap, size_t *pos, const char *fmt, ...)
{
	if (out == NULL || cap == 0u || *pos >= cap) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(out + *pos, cap - *pos, fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t add = (size_t)n;
		*pos = (*pos + add < cap) ? (*pos + add) : (cap - 1u);
	}
}

size_t
az_cmd_stream_dump_text(const az_cmd_stream_t *s, char *out, size_t cap)
{
	if (s == NULL || out == NULL || cap == 0u) {
		return 0u;
	}
	size_t pos = 0u;
	out[0] = '\0';
	az_sb_printf(out, cap, &pos,
	    "az_cmd_stream: cmds=%u rp=%u draws=%u disp=%u blits=%u pruned=%u cmd_bytes=%llu inline_bytes=%llu err=%d\n",
	    s->stats.cmd_count, s->stats.render_passes, s->stats.draws, s->stats.dispatches, s->stats.blits,
	    s->stats.pruned_calls, (unsigned long long)s->stats.cmd_bytes, (unsigned long long)s->stats.inline_bytes,
	    s->has_error ? 1 : 0);

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(s, &it);
	uint32_t idx = 0u;
	const az_cmd_hdr_t *hdr = NULL;
	while ((hdr = az_cmd_stream_iter_next(&it)) != NULL) {
		az_sb_printf(out, cap, &pos, "  [%u] %s (sz=%u)", idx++, az_cmd_op_name(hdr->op), hdr->size);
		switch (hdr->op) {
		case AZ_OP_BEGIN_RENDER_PASS: {
			const az_cmd_begin_render_pass_t *c = (const az_cmd_begin_render_pass_t *)hdr;
			az_sb_printf(out, cap, &pos, " %ux%u samples=%u color_mask=0x%x ds=0x%x c0_load=%u c0_store=%u",
			    c->width, c->height, c->sample_count, c->color_mask, c->has_depth_stencil,
			    c->colors[0].load_action, c->colors[0].store_action);
			break;
		}
		case AZ_OP_SET_BINDINGS: {
			const az_cmd_set_bindings_t *c = (const az_cmd_set_bindings_t *)hdr;
			az_sb_printf(out, cap, &pos, " n=%u", c->count);
			for (uint32_t i = 0u; i < c->count; i++) {
				const az_bind_entry_t *e = &c->entries[i];
				az_sb_printf(out, cap, &pos, " (st=%u k=%u slot=%u len=%u off=%llu)",
				    e->stage, e->kind, e->slot, e->length, (unsigned long long)e->offset);
			}
			break;
		}
		case AZ_OP_DRAW: {
			const az_cmd_draw_t *c = (const az_cmd_draw_t *)hdr;
			az_sb_printf(out, cap, &pos, " prim=%u start=%u cnt=%u inst=%u base=%u",
			    c->primitive, c->vertex_start, c->vertex_count, c->instance_count, c->base_instance);
			break;
		}
		case AZ_OP_DRAW_INDEXED: {
			const az_cmd_draw_indexed_t *c = (const az_cmd_draw_indexed_t *)hdr;
			az_sb_printf(out, cap, &pos, " prim=%u cnt=%u type=%u off=%llu inst=%u bv=%d bi=%u",
			    c->primitive, c->index_count, c->index_type, (unsigned long long)c->index_offset,
			    c->instance_count, c->base_vertex, c->base_instance);
			break;
		}
		case AZ_OP_DISPATCH: {
			const az_cmd_dispatch_t *c = (const az_cmd_dispatch_t *)hdr;
			az_sb_printf(out, cap, &pos, " threads=%u grid=(%u,%u,%u) tg=(%u,%u,%u)",
			    c->is_threads, c->grid[0], c->grid[1], c->grid[2], c->tg[0], c->tg[1], c->tg[2]);
			break;
		}
		case AZ_OP_BLIT_FILL: {
			const az_cmd_blit_fill_t *c = (const az_cmd_blit_fill_t *)hdr;
			az_sb_printf(out, cap, &pos, " off=%llu len=%llu val=0x%02x",
			    (unsigned long long)c->offset, (unsigned long long)c->length, c->value8 & 0xffu);
			break;
		}
		case AZ_OP_BLIT_COPY_BUF: {
			const az_cmd_blit_copy_buf_t *c = (const az_cmd_blit_copy_buf_t *)hdr;
			az_sb_printf(out, cap, &pos, " src_off=%llu dst_off=%llu size=%llu",
			    (unsigned long long)c->src_offset, (unsigned long long)c->dst_offset,
			    (unsigned long long)c->size);
			break;
		}
		default:
			break;
		}
		az_sb_printf(out, cap, &pos, "\n");
	}
	return pos;
}

size_t
az_cmd_stream_dump_json(const az_cmd_stream_t *s, char *out, size_t cap)
{
	if (s == NULL || out == NULL || cap == 0u) {
		return 0u;
	}
	size_t pos = 0u;
	out[0] = '\0';
	az_sb_printf(out, cap, &pos,
	    "{\"cmd_count\":%u,\"render_passes\":%u,\"draws\":%u,\"dispatches\":%u,\"blits\":%u,"
	    "\"pruned_calls\":%u,\"cmd_bytes\":%llu,\"inline_bytes\":%llu,\"has_error\":%s,\"ops\":[",
	    s->stats.cmd_count, s->stats.render_passes, s->stats.draws, s->stats.dispatches, s->stats.blits,
	    s->stats.pruned_calls, (unsigned long long)s->stats.cmd_bytes, (unsigned long long)s->stats.inline_bytes,
	    s->has_error ? "true" : "false");

	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(s, &it);
	bool first = true;
	const az_cmd_hdr_t *hdr = NULL;
	while ((hdr = az_cmd_stream_iter_next(&it)) != NULL) {
		az_sb_printf(out, cap, &pos, "%s{\"op\":\"%s\",\"size\":%u}",
		    first ? "" : ",", az_cmd_op_name(hdr->op), hdr->size);
		first = false;
	}
	az_sb_printf(out, cap, &pos, "]}\n");
	return pos;
}

/* ============================================================================
 * 三大 App 兼容共享纯 C 逻辑：NV12/b3a8 双平面解析、Compute 网格向上取整、MSL 3.0 封顶
 * ============================================================================ */

static bool
az_fourcc_is_yuv420_chroma_half(uint32_t fourcc)
{
	/* NV12 ('420v'/'420f'), 10-bit P010 ('x420'/'xf20'), 3-plane I420 ('y420'/'f420') */
	return fourcc == 0x34323076u || fourcc == 0x34323066u ||
	       fourcc == 0x79343230u || fourcc == 0x66343230u ||
	       fourcc == 0x78343230u || fourcc == 0x78663230u;
}

bool
az_cmd_resolve_iosurface_plane(const az_iosurf_raw_query_t *q, uint32_t plane, az_iosurface_desc_t *out)
{
	if (q == NULL || out == NULL || q->alloc_size == 0ULL) {
		return false;
	}
	/* 允许未先 IOSurfaceLock（base_cpu == NULL）但具备合法 surface_id 的零拷贝导入 */
	if (q->base_cpu == NULL && q->surface_id == 0u) {
		return false;
	}
	if (q->plane_count > 0u ? (plane >= q->plane_count) : (plane != 0u)) {
		return false;
	}
	if (plane >= AZ_MAX_IOSURFACE_PLANES) {
		return false;
	}

	memset(out, 0, sizeof(*out));
	out->surface_id = q->surface_id;
	out->fourcc = q->fourcc;
	out->plane = plane;
	out->plane_count = q->plane_count;
	out->alloc_size = q->alloc_size;
	out->base_cpu = q->base_cpu;

	if (q->plane_count == 0u) {
		if (q->full_bytes_per_row == 0u) {
			return false;
		}
		out->surface_width = q->full_width;
		out->surface_height = q->full_height;
		out->plane_offset[0] = 0ULL;
		out->plane_row_bytes[0] = q->full_bytes_per_row;
		return true;
	}

	const bool chroma_half = az_fourcc_is_yuv420_chroma_half(q->fourcc);

	/* 精准按目标平面返回宽/高（NV12/I420 色度平面为半分辨率，绝不混用 plane 0 尺寸） */
	uint32_t pw = q->planes[plane].width;
	uint32_t ph = q->planes[plane].height;
	if (pw == 0u) {
		pw = (plane > 0u && chroma_half) ? ((q->full_width + 1u) >> 1) : q->full_width;
	}
	if (ph == 0u) {
		ph = (plane > 0u && chroma_half) ? ((q->full_height + 1u) >> 1) : q->full_height;
	}
	out->surface_width = pw;
	out->surface_height = ph;

	/* 'b3a8' (RGB10A8_2P_XR10) 偶发平面步距为 0 时的 64B 对齐推导兜底 */
	bool use_b3a8_fallback = false;
	if (q->fourcc == 0x62336138u && q->plane_count == 2u &&
	    (q->planes[0].bytes_per_row == 0u || q->planes[1].bytes_per_row == 0u)) {
		uint64_t row0 = ((uint64_t)q->full_width * 4ULL + 63ULL) & ~63ULL;
		uint64_t row1 = ((uint64_t)q->full_width + 63ULL) & ~63ULL;
		uint64_t h = q->full_height;
		if (q->full_width > 0u && h > 0u && row0 * h + row1 * h <= q->alloc_size) {
			out->plane_offset[0] = 0ULL;
			out->plane_row_bytes[0] = (uint32_t)row0;
			out->plane_offset[1] = row0 * h;
			out->plane_row_bytes[1] = (uint32_t)row1;
			use_b3a8_fallback = true;
		}
	}

	if (!use_b3a8_fallback) {
		uint32_t n = q->plane_count < AZ_MAX_IOSURFACE_PLANES ? q->plane_count : AZ_MAX_IOSURFACE_PLANES;
		for (uint32_t p = 0u; p < n; p++) {
			uint32_t rb = q->planes[p].bytes_per_row;
			uint64_t off = q->planes[p].rel_offset;
			if (rb == 0u) {
				if (p == 0u && q->full_bytes_per_row > 0u) {
					rb = q->full_bytes_per_row;
				} else {
					return false;
				}
			}
			if (p == 0u) {
				if (off == UINT64_MAX) {
					off = 0ULL;
				}
				if (off >= q->alloc_size) {
					return false;
				}
			} else {
				/* NV12 / I420 等多平面未 lock 或驱动返回 0/UINT64_MAX 时按前一平面末尾链式推导，严防错读前平面 */
				if (off == UINT64_MAX || (off == 0ULL && chroma_half)) {
					uint32_t prev_h = q->planes[p - 1u].height;
					if (prev_h == 0u) {
						prev_h = (p == 1u) ? q->full_height
						                   : (chroma_half ? ((q->full_height + 1u) >> 1) : q->full_height);
					}
					uint64_t derived = out->plane_offset[p - 1u] +
					    (uint64_t)out->plane_row_bytes[p - 1u] * (uint64_t)prev_h;
					if (derived == 0ULL || derived >= q->alloc_size) {
						return false;
					}
					off = derived;
				}
				if (off >= q->alloc_size) {
					return false;
				}
			}
			out->plane_offset[p] = off;
			out->plane_row_bytes[p] = rb;
		}
	}

	/* 最终红线断言：多平面 YUV 请求 plane > 0 时偏移必须严格大于前一平面 */
	if (plane > 0u && chroma_half && out->plane_offset[plane] <= out->plane_offset[plane - 1u]) {
		return false;
	}
	return true;
}

void
az_cmd_compute_threadgroups(bool is_threads, const uint32_t grid[3], const uint32_t tg[3], uint32_t out_groups[3])
{
	if (out_groups == NULL) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		uint32_t g = grid != NULL ? grid[i] : 0u;
		uint32_t t = tg != NULL ? tg[i] : 0u;
		if (g == 0u || t == 0u) {
			out_groups[i] = 0u;
		} else if (is_threads) {
			/* 防 uint32 溢出向上取整：ceil(g / t) == 1 + (g - 1) / t */
			out_groups[i] = 1u + (g - 1u) / t;
		} else {
			out_groups[i] = g;
		}
	}
}

size_t
az_cmd_format_msl_std_flag(uint32_t lang_version, char *out, size_t out_size)
{
	if (out == NULL || out_size == 0u) {
		return 0u;
	}
	/* 关键修复：iOS 16.5 MTLCompiler 最高支持 metal3.0，绝不传递 metal3.1+（根治 QQ 编译失败） */
	uint32_t ver = lang_version != 0u ? lang_version : 0x00030000u;
	uint32_t major = ver >> 16;
	uint32_t minor = ver & 0xffffu;
	if (major == 0u) {
		major = 3u;
		minor = 0u;
	} else if (major > 3u || (major == 3u && minor > 0u)) {
		major = 3u;
		minor = 0u;
	}
	int n;
	if (major >= 3u) {
		n = snprintf(out, out_size, "-std=metal%u.%u", major, minor);
	} else {
		n = snprintf(out, out_size, "-std=ios-metal%u.%u", major, minor);
	}
	return n > 0 ? (size_t)n : 0u;
}

uint32_t
az_cmd_tex_swizzle_key(uint8_t has_swizzle, const uint8_t swizzle_rgba[4])
{
	if (!has_swizzle || swizzle_rgba == NULL) {
		return 0u;
	}
	/* Metal MTLTextureSwizzle: Zero=0, One=1, Red=2, Green=3, Blue=4, Alpha=5 */
	if (swizzle_rgba[0] == 2u && swizzle_rgba[1] == 3u &&
	    swizzle_rgba[2] == 4u && swizzle_rgba[3] == 5u) {
		return 0u;
	}
	return ((uint32_t)(swizzle_rgba[0] & 0x0fu)) |
	       ((uint32_t)(swizzle_rgba[1] & 0x0fu) << 4) |
	       ((uint32_t)(swizzle_rgba[2] & 0x0fu) << 8) |
	       ((uint32_t)(swizzle_rgba[3] & 0x0fu) << 12);
}

uint32_t
az_cmd_default_sample_positions(uint32_t sample_count, float *out_xy_pairs)
{
	static const float kPos1[2] = { 0.5f, 0.5f };
	static const float kPos2[4] = { 0.25f, 0.75f, 0.75f, 0.25f };
	static const float kPos4[8] = {
		0.375f, 0.125f,
		0.875f, 0.375f,
		0.125f, 0.625f,
		0.625f, 0.875f,
	};
	const float *src = NULL;
	uint32_t n = 0u;
	if (sample_count == 1u) {
		src = kPos1;
		n = 1u;
	} else if (sample_count == 2u) {
		src = kPos2;
		n = 2u;
	} else if (sample_count == 4u) {
		src = kPos4;
		n = 4u;
	} else {
		return 0u;
	}
	if (out_xy_pairs != NULL) {
		memcpy(out_xy_pairs, src, (size_t)n * 2u * sizeof(float));
	}
	return n;
}

static bool
az_bootarg_has_token(const char *bootargs, const char *tok)
{
	if (bootargs == NULL || tok == NULL || tok[0] == '\0') {
		return false;
	}
	size_t tlen = strlen(tok);
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *s = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
			p++;
		}
		if ((size_t)(p - s) == tlen && memcmp(s, tok, tlen) == 0) {
			return true;
		}
	}
	return false;
}

bool
az_cmd_standalone_process_allowed(const char *proc_name, const char *exec_path,
    const char *env_az_metal, const char *bootargs)
{
	if (env_az_metal != NULL && env_az_metal[0] != '\0') {
		if (strcmp(env_az_metal, "0") == 0 || strcmp(env_az_metal, "off") == 0 ||
		    strcmp(env_az_metal, "false") == 0 || strcmp(env_az_metal, "no") == 0) {
			return false;
		}
		if (strcmp(env_az_metal, "1") == 0 || strcmp(env_az_metal, "on") == 0 ||
		    strcmp(env_az_metal, "true") == 0 || strcmp(env_az_metal, "yes") == 0) {
			return true;
		}
	}

	if (az_bootarg_has_token(bootargs, "metal_all=1") || az_bootarg_has_token(bootargs, "azm=all")) {
		return true;
	}

	bool is_bb = (proc_name != NULL && strcmp(proc_name, "backboardd") == 0);
	bool is_redwood_tool = (exec_path != NULL && strstr(exec_path, "/redwood/bin/") != NULL) ||
	    (proc_name != NULL && (strstr(proc_name, "_autotest") != NULL ||
	                           strncmp(proc_name, "az_metal_", 9) == 0 ||
	                           strcmp(proc_name, "m2v_test") == 0 ||
	                           strcmp(proc_name, "metal_test") == 0));

	if (az_bootarg_has_token(bootargs, "metal_app=1")) {
		if (is_redwood_tool) {
			return true;
		}
		if (is_bb && (az_bootarg_has_token(bootargs, "azm=ca") || az_bootarg_has_token(bootargs, "metal_ca=1"))) {
			return true;
		}
		bool is_app = (exec_path != NULL) && (
		    strncmp(exec_path, "/private/var/containers/Bundle/Application/", 43) == 0 ||
		    strncmp(exec_path, "/var/containers/Bundle/Application/", 35) == 0);
		if (is_app && proc_name != NULL &&
		    (strcmp(proc_name, "CamTest") == 0 || strcmp(proc_name, "LocTest") == 0)) {
			is_app = false;
		}
		return is_app;
	}

	/* 默认纯单轨安全护栏：放行 backboardd 与 /redwood/bin 测试工具，拦截无 AIR 的 SpringBoard/SiriUICore */
	return is_bb || is_redwood_tool;
}

static inline uint8_t
az_clamp_u8_i32(int32_t v)
{
	if (v <= 0) return 0u;
	if (v >= 255) return 255u;
	return (uint8_t)v;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
/* One chroma term per two pixels. Keep signed 32-bit Q14 precision until the
 * same rounding step as the scalar path (the blue coefficient can exceed INT16_MAX). */
static inline uint8x8_t
az_nv12_channel8(int32x4_t y0, int32x4_t y1, int32x4_t chroma)
{
	int32x4_t lo = vaddq_s32(y0, vzip1q_s32(chroma, chroma));
	int32x4_t hi = vaddq_s32(y1, vzip2q_s32(chroma, chroma));
	return vqmovun_s16(vcombine_s16(vrshrn_n_s32(lo, 14), vrshrn_n_s32(hi, 14)));
}
#endif

bool
az_cmd_convert_ycbcr420_to_rgba8(uint32_t pixel_format, uint8_t bt709, uint8_t full_range,
    uint32_t width, uint32_t height,
    const uint8_t *y_plane, size_t y_stride,
    const uint8_t *uv_plane, size_t uv_stride, uint32_t uv_width, uint32_t uv_height,
    uint8_t *dst_rgba)
{
	if (width == 0u || height == 0u || uv_width == 0u || uv_height == 0u ||
	    y_plane == NULL || uv_plane == NULL || dst_rgba == NULL) {
		return false;
	}
	const uint32_t pairs = width / 2u + width % 2u;
	const uint32_t read_pairs = uv_width < pairs ? uv_width : pairs;
	const uint32_t chroma_rows = height / 2u + height % 2u;
	const uint32_t read_rows = uv_height < chroma_rows ? uv_height : chroma_rows;
	const uint64_t uv_read = (uint64_t)read_pairs * 2u;
	if (y_stride < width || uv_stride < uv_read || (uint64_t)width * height > SIZE_MAX / 4u ||
	    (height > 1u && y_stride > (SIZE_MAX - width) / (height - 1u)) ||
	    (read_rows > 1u && uv_stride > (SIZE_MAX - uv_read) / (read_rows - 1u))) return false;
#if defined(__aarch64__) && defined(__ARM_NEON)
	/* Do not vector-read any padding. A short chroma plane is edge-replicated by the scalar tail. */
	const uint32_t vec_end = (uint32_t)(uv_read < width ? uv_read : width) & ~7u;
#endif
	/* fmt=540/541 (MTLPixelFormatRGB8_420_2P[_sRGB]): VideoToolbox 原始通道打包 (R=Cr, G=Y, B=Cb, A=255) */
	if (pixel_format == 540u || pixel_format == 541u) {
		for (uint32_t j = 0u; j < height; j++) {
			const uint32_t cy = (j >> 1) < uv_height ? (j >> 1) : (uv_height - 1u);
			const uint8_t *yl = y_plane + (size_t)j * y_stride;
			const uint8_t *cl = uv_plane + (size_t)cy * uv_stride;
			uint8_t *out = dst_rgba + (size_t)j * (size_t)width * 4u;
			uint32_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
			for (; i < vec_end; i += 8u) {
				uint8x8_t uv = vld1_u8(cl + i);
				uint8x8_t u = vuzp1_u8(uv, uv), v = vuzp2_u8(uv, uv);
				uint8x8x4_t px = {{vzip1_u8(v, v), vld1_u8(yl + i), vzip1_u8(u, u), vdup_n_u8(255)}};
				vst4_u8(out + (size_t)i * 4u, px);
			}
#endif
			for (; i < width; i++) {
				const uint32_t cx = (i >> 1) < uv_width ? (i >> 1) : (uv_width - 1u);
				const size_t c = (size_t)cx * 2u;
				out[4u * i + 0u] = cl[c + 1u];
				out[4u * i + 1u] = yl[i];
				out[4u * i + 2u] = cl[c + 0u];
				out[4u * i + 3u] = 255u;
			}
		}
		return true;
	}

	/* fmt=500/505 (Apple 私有双平面 YCbCr420): Q14 定点整数高精度转 RGBA8 (BT.601 / BT.709, Full / Video) */
	const int32_t y_off = full_range ? 0 : 16;
	const int32_t y_mul = full_range ? 16384 : 19077;
	int32_t r_cr, g_cr, g_cb, b_cb;
	if (bt709) {
		r_cr = full_range ? 25802 : 29372;
		g_cr = full_range ?  7670 :  8731;
		g_cb = full_range ?  3069 :  3494;
		b_cb = full_range ? 30402 : 34609;
	} else {
		r_cr = full_range ? 22970 : 26149;
		g_cr = full_range ? 11700 : 13319;
		g_cb = full_range ?  5638 :  6418;
		b_cb = full_range ? 29032 : 33050;
	}

	for (uint32_t j = 0u; j < height; j++) {
		const uint32_t cy = (j >> 1) < uv_height ? (j >> 1) : (uv_height - 1u);
		const uint8_t *yl = y_plane + (size_t)j * y_stride;
		const uint8_t *cl = uv_plane + (size_t)cy * uv_stride;
		uint8_t *out = dst_rgba + (size_t)j * (size_t)width * 4u;
		uint32_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
		for (; i < vec_end; i += 8u) {
			uint8x8_t uv = vld1_u8(cl + i);
			int16x8_t ys = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(yl + i))), vdupq_n_s16((int16_t)y_off));
			int32x4_t y0 = vmull_n_s16(vget_low_s16(ys), (int16_t)y_mul);
			int32x4_t y1 = vmull_n_s16(vget_high_s16(ys), (int16_t)y_mul);
			int32x4_t cb = vsubl_s16(vget_low_s16(vreinterpretq_s16_u16(vmovl_u8(vuzp1_u8(uv, uv)))), vdup_n_s16(128));
			int32x4_t cr = vsubl_s16(vget_low_s16(vreinterpretq_s16_u16(vmovl_u8(vuzp2_u8(uv, uv)))), vdup_n_s16(128));
			int32x4_t green = vmlsq_n_s32(vmulq_n_s32(cr, -g_cr), cb, g_cb);
			uint8x8x4_t px = {{az_nv12_channel8(y0, y1, vmulq_n_s32(cr, r_cr)),
			                   az_nv12_channel8(y0, y1, green),
			                   az_nv12_channel8(y0, y1, vmulq_n_s32(cb, b_cb)), vdup_n_u8(255)}};
			vst4_u8(out + (size_t)i * 4u, px);
		}
#endif
		for (; i < width; i++) {
			const uint32_t cx = (i >> 1) < uv_width ? (i >> 1) : (uv_width - 1u);
			const size_t c = (size_t)cx * 2u;
			const int32_t yv = ((int32_t)yl[i] - y_off) * y_mul;
			const int32_t cb = (int32_t)cl[c + 0u] - 128;
			const int32_t cr = (int32_t)cl[c + 1u] - 128;
			const int32_t r = (yv + r_cr * cr + 8192) >> 14;
			const int32_t g = (yv - g_cr * cr - g_cb * cb + 8192) >> 14;
			const int32_t b = (yv + b_cb * cb + 8192) >> 14;
			out[4u * i + 0u] = az_clamp_u8_i32(r);
			out[4u * i + 1u] = az_clamp_u8_i32(g);
			out[4u * i + 2u] = az_clamp_u8_i32(b);
			out[4u * i + 3u] = 255u;
		}
	}
	return true;
}

bool
az_cmd_iosurface_needs_shadow(uint32_t row_bytes, uint64_t plane_offset,
    uint32_t width, uint32_t height, uint32_t bpp, uint64_t alloc_size)
{
	if (width == 0u || height == 0u || bpp == 0u || row_bytes == 0u) {
		return false;
	}
	const uint64_t min_row = (uint64_t)width * (uint64_t)bpp;
	if ((uint64_t)row_bytes < min_row) {
		return false;
	}
	const uint64_t span = (uint64_t)row_bytes * (height - 1u) + min_row;
	if (alloc_size && (plane_offset > alloc_size || span > alloc_size - plane_offset)) {
		return false;
	}
	return ((row_bytes & 63u) != 0u) || ((plane_offset & 63ULL) != 0ULL);
}

bool
az_cmd_shadow_merge_diff(uint8_t *dst_surface, const uint8_t *gpu_now, const uint8_t *base_snap,
    uint32_t width_bytes, uint32_t height, size_t surf_stride, size_t buf_stride)
{
	if (dst_surface == NULL || gpu_now == NULL || width_bytes == 0u || height == 0u ||
	    surf_stride < width_bytes || buf_stride < width_bytes) {
		return false;
	}
	if (base_snap == NULL) {
		for (uint32_t y = 0u; y < height; y++) {
			memcpy(dst_surface + (size_t)y * surf_stride,
			    gpu_now + (size_t)y * buf_stride, width_bytes);
		}
		return true;
	}
	for (uint32_t y = 0u; y < height; y++) {
		uint8_t *d = dst_surface + (size_t)y * surf_stride;
		const uint8_t *n = gpu_now + (size_t)y * buf_stride;
		const uint8_t *b = base_snap + (size_t)y * buf_stride;
		if (memcmp(n, b, width_bytes) == 0) {
			continue;
		}
		for (uint32_t x = 0u; x < width_bytes; x++) {
			if (n[x] != b[x]) {
				d[x] = n[x];
			}
		}
	}
	return true;
}

bool
az_cmd_resolve_nocopy_tex_pitch(uint32_t width, uint32_t height, uint32_t bpp,
    uint64_t length, uint64_t *out_pitch)
{
	if (out_pitch != NULL) {
		*out_pitch = 0ULL;
	}
	if (width == 0u || height == 0u || bpp == 0u || length == 0ULL || out_pitch == NULL) {
		return false;
	}
	const uint64_t min_row = (uint64_t)width * (uint64_t)bpp;
	const uint64_t pitch = length / (uint64_t)height;
	if (pitch < min_row) {
		return false;
	}
	*out_pitch = pitch;
	return true;
}

void *
az_shadow_cache_lookup(az_shadow_cache_t *c, uint32_t surface_id, uint32_t pixel_format,
    uint32_t width, uint32_t height, uint8_t plane, uint8_t is_ycbcr, uint32_t cur_seed,
    bool *out_seed_match)
{
	if (out_seed_match != NULL) {
		*out_seed_match = false;
	}
	if (c == NULL || surface_id == 0u) {
		return NULL;
	}
	for (uint32_t i = 0u; i < AZ_SHADOW_CACHE_CAP; i++) {
		az_shadow_cache_entry_t *e = &c->entries[i];
		if (e->in_use && e->surface_id == surface_id && e->pixel_format == pixel_format &&
		    e->width == width && e->height == height && e->plane == plane && e->is_ycbcr == is_ycbcr) {
			e->lru_tick = ++c->tick;
			if (e->seed == cur_seed) {
				c->hits++;
				if (out_seed_match != NULL) {
					*out_seed_match = true;
				}
			} else {
				c->misses++;
			}
			return e->tex_handle;
		}
	}
	c->misses++;
	return NULL;
}

void
az_shadow_cache_store(az_shadow_cache_t *c, uint32_t surface_id, uint32_t pixel_format,
    uint32_t width, uint32_t height, uint8_t plane, uint8_t is_ycbcr, uint32_t seed,
    void *tex_handle, void **out_evicted)
{
	if (out_evicted != NULL) {
		*out_evicted = NULL;
	}
	if (c == NULL || surface_id == 0u || tex_handle == NULL) {
		return;
	}
	int free_idx = -1;
	int oldest_idx = 0;
	uint64_t oldest_tick = UINT64_MAX;
	for (uint32_t i = 0u; i < AZ_SHADOW_CACHE_CAP; i++) {
		az_shadow_cache_entry_t *e = &c->entries[i];
		if (e->in_use && e->surface_id == surface_id && e->pixel_format == pixel_format &&
		    e->width == width && e->height == height && e->plane == plane && e->is_ycbcr == is_ycbcr) {
			if (out_evicted != NULL && e->tex_handle != tex_handle) {
				*out_evicted = e->tex_handle;
			}
			e->seed = seed;
			e->tex_handle = tex_handle;
			e->lru_tick = ++c->tick;
			return;
		}
		if (!e->in_use && free_idx < 0) {
			free_idx = (int)i;
		} else if (e->in_use && e->lru_tick < oldest_tick) {
			oldest_tick = e->lru_tick;
			oldest_idx = (int)i;
		}
	}
	int slot = (free_idx >= 0) ? free_idx : oldest_idx;
	az_shadow_cache_entry_t *dst = &c->entries[slot];
	if (dst->in_use && out_evicted != NULL) {
		*out_evicted = dst->tex_handle;
	}
	dst->in_use = 1u;
	dst->is_ycbcr = is_ycbcr;
	dst->plane = plane;
	dst->_pad0 = 0u;
	dst->surface_id = surface_id;
	dst->pixel_format = pixel_format;
	dst->width = width;
	dst->height = height;
	dst->seed = seed;
	dst->lru_tick = ++c->tick;
	dst->tex_handle = tex_handle;
}

void
az_shadow_cache_update_seed(az_shadow_cache_t *c, void *tex_handle, uint32_t new_seed)
{
	if (c == NULL || tex_handle == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < AZ_SHADOW_CACHE_CAP; i++) {
		if (c->entries[i].in_use && c->entries[i].tex_handle == tex_handle) {
			c->entries[i].seed = new_seed;
			c->entries[i].lru_tick = ++c->tick;
			return;
		}
	}
}

void *
az_shadow_cache_invalidate_handle(az_shadow_cache_t *c, void *tex_handle)
{
	if (c == NULL || tex_handle == NULL) {
		return NULL;
	}
	for (uint32_t i = 0u; i < AZ_SHADOW_CACHE_CAP; i++) {
		if (c->entries[i].in_use && c->entries[i].tex_handle == tex_handle) {
			void *old = c->entries[i].tex_handle;
			memset(&c->entries[i], 0, sizeof(c->entries[i]));
			return old;
		}
	}
	return NULL;
}

uint32_t
az_shadow_cache_clear(az_shadow_cache_t *c, void **out_handles, uint32_t max_handles)
{
	if (c == NULL) {
		return 0u;
	}
	uint32_t cnt = 0u;
	for (uint32_t i = 0u; i < AZ_SHADOW_CACHE_CAP; i++) {
		if (c->entries[i].in_use) {
			if (out_handles != NULL && cnt < max_handles) {
				out_handles[cnt++] = c->entries[i].tex_handle;
			}
			memset(&c->entries[i], 0, sizeof(c->entries[i]));
		}
	}
	return cnt;
}

bool
az_cmd_resolve_cb_retained_refs(bool requested_retained)
{
	/* r469: 对拍 HakiosMetalCA.m:5107/5234/5307，强制所有 CommandBuffer 内部保活绑定资源，
	 * 杜绝 QuartzCore/RenderBox unretained CB 提前释放临时 AZMetalTexture (IOSurfaceUseCount) 与 BO 池致闪 */
	(void)requested_retained;
	return true;
}

bool
az_cmd_should_wait_scheduled_after_submit(bool is_backboardd, bool has_wait_event,
    bool sched_already_done)
{
	/* r469: 后端 submit_in_flight 快路径同步入核后 sched_already_done 已为 true，直接返回 false (0 唤醒)；
	 * 仅极端并发回落异步队列且无 waitEvent 时为 backboardd 安全兜底等待入核 */
	return is_backboardd && !has_wait_event && !sched_already_done;
}

bool
az_cmd_is_memoryless_resource_options(uint32_t resource_options)
{
	/* Metal 规范: MTLResourceStorageModeMask = 0xF0, MTLResourceStorageModeMemoryless = (3u << 4) = 0x30 */
	return (resource_options & 0xF0u) == 0x30u;
}

void
az_cmd_normalize_memoryless_actions(bool is_memoryless, uint32_t *io_load_action,
    uint32_t *io_store_action)
{
	if (!is_memoryless) {
		return;
	}
	/* r470: Memoryless 附件仅活在片上 GMEM，无物理 DDR 语义：
	 *   LoadAction:  Load(1) -> DontCare(0)，保留 DontCare(0) 与 Clear(2)
	 *   StoreAction: Store(1)/Unknown(4) -> DontCare(0)，StoreAndMultisampleResolve(3) -> MultisampleResolve(2) */
	if (io_load_action != NULL && *io_load_action == 1u) {
		*io_load_action = 0u;
	}
	if (io_store_action != NULL) {
		if (*io_store_action == 1u || *io_store_action == 4u) {
			*io_store_action = 0u;
		} else if (*io_store_action == 3u) {
			*io_store_action = 2u;
		}
	}
}

bool
az_cmd_should_count_iosurface_use(bool is_backboardd)
{
	/* r470: 对齐 HakiosMetalCA.m（0 处调用 IOSurfaceIncrementUseCount）：
	 * 内核 surfaceBuffer() 已通过 MiniIOSurfaceCopy() 持有对象且靠 surface->drawn 硬件 fence 保护扫屏，
	 * 叠加 CB 强保活 + CFRetain 已 100% 消除 UAF；关闭冗余 useCount 计数可彻底消除 comp_worker
	 * 0.3~2ms 退避造成的 IOSurfaceIsInUse()==YES 假扣留与 120Hz 跳帧顿闪 */
	(void)is_backboardd;
	return false;
}
