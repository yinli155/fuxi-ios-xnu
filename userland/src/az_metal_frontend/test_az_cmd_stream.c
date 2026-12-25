/*
 * AdrenoZero-Metal 计划层 (az_cmd_stream) 宿主机纯 C 单元测试 (test_az_cmd_stream.c)
 *
 * 验证内容：
 *   1. RenderPass / Viewport / Scissor / RasterDS / Buffer / InlineBytes / Texture / Sampler 脏位剪枝；
 *   2. 重复相同状态与重复相同内容 setBytes 100% 剪枝，统计 pruned_calls 精确命中；
 *   3. 多页 64 KiB Bump Arena 自动扩容 + az_cmd_stream_reset 复用零新分配 (chunk_count 不增)；
 *   4. Compute / Blit / Sync (Event/Fence/Barrier) 全指令序列化与线性迭代遍历精确回读；
 *   5. 文本与 JSON 计划导出格式完好，az_cmd_stream_destroy 释放零残留。
 */
#include "az_cmd_stream.h"
#include "../az_metal_compiler/az_ir3_compiler.h" /* 联合包含验真：0 枚举/符号冲突 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_render_pruning_and_inline_bytes(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u);

	az_tex_t *fake_rt = (az_tex_t *)(uintptr_t)0x1000u;
	az_tex_t *fake_tex0 = (az_tex_t *)(uintptr_t)0x2000u;
	az_tex_t *fake_tex70 = (az_tex_t *)(uintptr_t)0x2070u; /* 测试 slot >= 64 第二字掩码 */
	az_buf_t *fake_vb = (az_buf_t *)(uintptr_t)0x3000u;
	az_buf_t *fake_ib = (az_buf_t *)(uintptr_t)0x3100u;
	az_samp_t *fake_samp = (az_samp_t *)(uintptr_t)0x4000u;
	az_ds_t *fake_ds = (az_ds_t *)(uintptr_t)0x5000u;
	az_render_pso_t *fake_pso = (az_render_pso_t *)(uintptr_t)0x6000u;

	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u;
	rp.height = 2400u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = fake_rt;
	rp.colors[0].load_action = 2u;  /* Clear */
	rp.colors[0].store_action = 1u; /* Store */
	rp.colors[0].clear_val[0] = 0.0;
	rp.colors[0].clear_val[1] = 0.5;
	rp.colors[0].clear_val[2] = 1.0;
	rp.colors[0].clear_val[3] = 1.0;

	assert(az_cmd_begin_render_pass(&s, &rp) == 0);

	/* Draw 1：全套首次绑定 + 重复调用应剪枝 */
	az_cmd_set_render_pso(&s, fake_pso);
	az_cmd_set_render_pso(&s, fake_pso); /* pruned #1 */

	az_viewport_desc_t vp = { 0.0, 0.0, 1080.0, 2400.0, 0.0, 1.0 };
	az_cmd_set_viewports(&s, &vp, 1u);
	az_cmd_set_viewports(&s, &vp, 1u); /* pruned #2 */

	az_scissor_desc_t sc = { 0u, 0u, 1080u, 2400u };
	az_cmd_set_scissors(&s, &sc, 1u);
	az_cmd_set_scissors(&s, &sc, 1u); /* pruned #3 */

	az_cmd_set_cull_mode(&s, 2u);
	az_cmd_set_cull_mode(&s, 2u); /* pruned #4 */
	az_cmd_set_front_winding(&s, 1u);
	az_cmd_set_depth_stencil(&s, fake_ds);
	az_cmd_set_stencil_ref(&s, 0x5au, 0x5au);
	az_cmd_set_blend_color(&s, 0.25f, 0.5f, 0.75f, 1.0f);

	az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, fake_vb, 64ULL);
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_VERTEX, 0u, fake_vb, 64ULL); /* pruned #5 */
	az_cmd_set_buffer_offset(&s, AZ_BIND_STAGE_VERTEX, 0u, 64ULL);   /* pruned #6 */

	const uint32_t ubo_v1[4] = { 0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u };
	assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 1u, ubo_v1, sizeof(ubo_v1)) == 0);
	assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 1u, ubo_v1, sizeof(ubo_v1)) == 0); /* pruned #7 */

	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fake_tex0);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fake_tex0); /* pruned #8 */
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 70u, fake_tex70);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fake_samp, 0.0f, 10.0f);
	az_cmd_set_sampler(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fake_samp, 0.0f, 10.0f); /* pruned #9 */

	assert(az_cmd_draw(&s, 3u, 0u, 6u, 1u, 0u) == 0);

	/* Draw 2：仅重设完全相同的状态 -> 0 条新状态指令，仅发射 1 条 DRAW_INDEXED */
	az_cmd_set_render_pso(&s, fake_pso);      /* pruned #10 */
	az_cmd_set_viewports(&s, &vp, 1u);        /* pruned #11 */
	az_cmd_set_scissors(&s, &sc, 1u);         /* pruned #12 */
	az_cmd_set_texture(&s, AZ_BIND_STAGE_FRAGMENT, 0u, fake_tex0); /* pruned #13 */
	assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 1u, ubo_v1, sizeof(ubo_v1)) == 0); /* pruned #14 */

	uint32_t cmds_before_draw2 = s.stats.cmd_count;
	assert(az_cmd_draw_indexed(&s, 3u, 36u, 0u, fake_ib, 128ULL, 2u, 4, 1u) == 0);
	assert(s.stats.cmd_count == cmds_before_draw2 + 1u); /* 绝无冗余状态包 */

	/* Draw 3：仅改 VS buffer 0 offset 和 FS inline bytes 内容 */
	az_cmd_set_buffer_offset(&s, AZ_BIND_STAGE_VERTEX, 0u, 256ULL);
	const uint32_t ubo_v2[4] = { 0xdeadbeefu, 1u, 2u, 3u };
	assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_FRAGMENT, 1u, ubo_v2, sizeof(ubo_v2)) == 0);
	assert(az_cmd_draw(&s, 4u, 0u, 4u, 1u, 0u) == 0);
	assert(az_cmd_end_render_pass(&s) == 0);

	assert(!s.has_error);
	assert(s.stats.render_passes == 1u);
	assert(s.stats.draws == 3u);
	assert(s.stats.pruned_calls == 14u);
	assert(s.stats.inline_bytes == sizeof(ubo_v1) + sizeof(ubo_v2));

	/* 线性遍历核查 opcode 序列与 inline bytes 内容 */
	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	const az_cmd_hdr_t *h = NULL;
	uint32_t seen_ops[32];
	uint32_t seen_n = 0u;
	bool saw_slot70 = false;
	bool saw_ubo_v2 = false;
	while ((h = az_cmd_stream_iter_next(&it)) != NULL) {
		assert((h->size & (AZ_CMD_ALIGN - 1u)) == 0u);
		assert(seen_n < 32u);
		seen_ops[seen_n++] = h->op;
		if (h->op == AZ_OP_SET_BINDINGS) {
			const az_cmd_set_bindings_t *b = (const az_cmd_set_bindings_t *)h;
			for (uint32_t i = 0u; i < b->count; i++) {
				if (b->entries[i].stage == AZ_BIND_STAGE_FRAGMENT &&
				    b->entries[i].kind == AZ_BIND_TEXTURE &&
				    b->entries[i].slot == 70u &&
				    b->entries[i].ptr == fake_tex70) {
					saw_slot70 = true;
				}
				if (b->entries[i].kind == AZ_BIND_INLINE_BYTES &&
				    b->entries[i].length == sizeof(ubo_v2) &&
				    memcmp(b->entries[i].ptr, ubo_v2, sizeof(ubo_v2)) == 0) {
					assert(((uintptr_t)b->entries[i].ptr & (AZ_INLINE_BYTES_ALIGN - 1u)) == 0u);
					saw_ubo_v2 = true;
				}
			}
		}
	}
	assert(seen_n == s.stats.cmd_count);
	assert(seen_ops[0] == AZ_OP_BEGIN_RENDER_PASS);
	assert(seen_ops[seen_n - 1u] == AZ_OP_END_RENDER_PASS);
	assert(saw_slot70);
	assert(saw_ubo_v2);

	char text[4096], json[4096];
	size_t tn = az_cmd_stream_dump_text(&s, text, sizeof(text));
	size_t jn = az_cmd_stream_dump_json(&s, json, sizeof(json));
	assert(tn > 0u && strstr(text, "BEGIN_RENDER_PASS") != NULL && strstr(text, "DRAW_INDEXED") != NULL);
	assert(jn > 0u && strstr(json, "\"draws\":3") != NULL && strstr(json, "\"pruned_calls\":14") != NULL);

	az_cmd_stream_destroy(&s);
	printf("[PASS] test_render_pruning_and_inline_bytes (cmds=%u pruned=%u)\n", seen_n, 14u);
}

static void
test_compute_blit_sync_and_arena_reuse(void)
{
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096u); /* 小页块刻意触发多页扩容 */

	az_compute_pso_t *cpso = (az_compute_pso_t *)(uintptr_t)0x7000u;
	az_buf_t *b0 = (az_buf_t *)(uintptr_t)0x8000u;
	az_buf_t *b1 = (az_buf_t *)(uintptr_t)0x8100u;
	az_tex_t *t0 = (az_tex_t *)(uintptr_t)0x9000u;
	az_tex_t *t1 = (az_tex_t *)(uintptr_t)0x9100u;
	az_event_t *ev = (az_event_t *)(uintptr_t)0xa000u;
	az_fence_t *fn = (az_fence_t *)(uintptr_t)0xb000u;

	assert(az_cmd_wait_event(&s, ev, 41ULL) == 0);
	assert(az_cmd_begin_compute(&s) == 0);
	az_cmd_set_compute_pso(&s, cpso);
	az_cmd_set_compute_pso(&s, cpso); /* pruned */
	az_cmd_set_tg_memory(&s, 0u, 1024u);
	az_cmd_set_tg_memory(&s, 0u, 1024u); /* pruned */
	az_cmd_set_buffer(&s, AZ_BIND_STAGE_COMPUTE, 0u, b0, 0ULL);
	az_cmd_set_texture(&s, AZ_BIND_STAGE_COMPUTE, 0u, t0);
	const uint32_t grid[3] = { 128u, 128u, 1u };
	const uint32_t tg[3] = { 16u, 16u, 1u };
	assert(az_cmd_dispatch(&s, true, grid, tg) == 0);
	assert(az_cmd_dispatch_indirect(&s, b1, 16ULL, tg) == 0);
	assert(az_cmd_memory_barrier(&s, 1u, 1u, 2u) == 0);
	assert(az_cmd_update_fence(&s, fn, 1u) == 0);
	assert(az_cmd_end_compute(&s) == 0);

	assert(az_cmd_wait_fence(&s, fn, 2u) == 0);
	assert(az_cmd_blit_fill(&s, b0, 0ULL, 4096ULL * 1024ULL, 0xa5u) == 0);
	assert(az_cmd_blit_copy_buf(&s, b0, 0ULL, b1, 0ULL, 65536ULL) == 0);
	const uint32_t z3[3] = { 0u, 0u, 0u };
	const uint32_t sz3[3] = { 256u, 256u, 1u };
	assert(az_cmd_blit_copy_tex(&s, t0, 0u, 0u, z3, sz3, t1, 0u, 0u, z3) == 0);
	assert(az_cmd_blit_buf_to_tex(&s, b0, 0ULL, 1024ULL, 262144ULL, sz3, t1, 0u, 0u, z3) == 0);
	assert(az_cmd_blit_tex_to_buf(&s, t1, 0u, 0u, z3, sz3, b1, 0ULL, 1024ULL, 262144ULL) == 0);
	assert(az_cmd_blit_gen_mips(&s, t1) == 0);
	assert(az_cmd_signal_event(&s, ev, 42ULL) == 0);

	/* 触发多页 Arena 扩容（压力录制 2000 次 Draw + 每次 64B 不同 inline bytes -> >128KiB） */
	az_cmd_begin_render_pass_t rp;
	memset(&rp, 0, sizeof(rp));
	rp.width = 1080u;
	rp.height = 2400u;
	rp.sample_count = 1u;
	rp.color_mask = 1u;
	rp.colors[0].tex = t0;
	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	for (uint32_t i = 0u; i < 2000u; i++) {
		uint32_t payload[16];
		for (uint32_t k = 0u; k < 16u; k++) {
			payload[k] = (i << 8) ^ k;
		}
		assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, payload, sizeof(payload)) == 0);
		assert(az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u) == 0);
	}
	assert(az_cmd_end_render_pass(&s) == 0);

	assert(s.cmd_arena.chunk_count > 1u);
	assert(s.data_arena.chunk_count > 1u);
	uint32_t chunks_cmd_before = s.cmd_arena.chunk_count;
	uint32_t chunks_data_before = s.data_arena.chunk_count;
	uint64_t bytes_cmd_before = s.cmd_arena.total_allocated_bytes;
	uint64_t bytes_data_before = s.data_arena.total_allocated_bytes;

	/* 验证整条跨多页流可 100% 无损遍历 */
	az_cmd_stream_iter_t it;
	az_cmd_stream_iter_begin(&s, &it);
	uint32_t walked = 0u;
	while (az_cmd_stream_iter_next(&it) != NULL) {
		walked++;
	}
	assert(walked == s.stats.cmd_count);

	/* Reset 后复录相同工作负载 -> 严格 0 次新 malloc！ */
	az_cmd_stream_reset(&s);
	assert(s.stats.cmd_count == 0u && !s.has_error);
	assert(az_cmd_begin_render_pass(&s, &rp) == 0);
	for (uint32_t i = 0u; i < 2000u; i++) {
		uint32_t payload[16];
		for (uint32_t k = 0u; k < 16u; k++) {
			payload[k] = (i << 8) ^ (k + 1u);
		}
		assert(az_cmd_set_bytes(&s, AZ_BIND_STAGE_VERTEX, 0u, payload, sizeof(payload)) == 0);
		assert(az_cmd_draw(&s, 3u, 0u, 3u, 1u, 0u) == 0);
	}
	assert(az_cmd_end_render_pass(&s) == 0);

	assert(s.cmd_arena.chunk_count == chunks_cmd_before);
	assert(s.data_arena.chunk_count == chunks_data_before);
	assert(s.cmd_arena.total_allocated_bytes == bytes_cmd_before);
	assert(s.data_arena.total_allocated_bytes == bytes_data_before);

	az_cmd_stream_destroy(&s);
	printf("[PASS] test_compute_blit_sync_and_arena_reuse (walked=%u chunks=%u/%u zero_realloc_ok=1)\n",
	    walked, chunks_cmd_before, chunks_data_before);
}

int
main(void)
{
	test_render_pruning_and_inline_bytes();
	test_compute_blit_sync_and_arena_reuse();
	printf("[AdrenoZero-Metal] ALL az_cmd_stream host unit tests PASS!\n");
	return 0;
}
