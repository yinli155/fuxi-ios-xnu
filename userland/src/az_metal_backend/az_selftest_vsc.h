/* Standalone A740 visibility test. The ordinary compositor never calls this. */
#include "az_selftest_vsc_spv.h"

#include "az_a740_vsc.h"

enum { ST_VSC_W=768, ST_VSC_H=256, ST_TILE_W=192, ST_TILE_H=128 };
#define ST_VSC_COOKIE 0x56435300u
#define ST_VSC_POISON 0xd6d6d6d6u

typedef struct {
	az_buf_t *streams;
	st_render_pso_t pso;
	uint32_t first, vertices, repeats, pitch;
} st_vsc_case_t;

static int
st_vsc_record(az_batch_ctx_t *ctx, void *arg)
{
	st_vsc_case_t *c = arg;
	az_gpu_t *gpu = az_batch_gpu(ctx);
	/* All references, stream addresses and the entire experiment belong to one IB1. */
	int rc = az_batch_reserve_dw(ctx, 8192u);
	if (rc) return rc;
	rc = az_pm4_ensure_gfx_static_init(ctx);
	if (rc) return rc;
	rc = az_batch_add_bo_rw(ctx, c->streams->bo.handle, true);
	if (rc) return rc;
	az_batch_touch_buf(ctx, c->streams);
	const uint64_t base = c->streams->bo.iova;
	az_vsc_begin(gpu, base, c->pitch, ST_VSC_W, ST_VSC_H, ST_TILE_W, ST_TILE_H, 4u, 2u);

	const az_cmd_begin_render_pass_t rp = {.width = ST_VSC_W, .height = ST_VSC_H, .sample_count = 1};
	const az_cmd_bind_render_pso_t bind = {.hdr = {.op = AZ_OP_BIND_RENDER_PSO}, .pso = (az_render_pso_t *)&c->pso};
	const az_cmd_draw_t draw = {.hdr = {.op = AZ_OP_DRAW}, .primitive = 3, .vertex_start = c->first,
	    .vertex_count = c->vertices, .instance_count = 1};
	const az_cmd_hdr_t *cmds[] = {&bind.hdr, &draw.hdr};
	rc = az_pm4_3d_record_pass_draws(ctx, &rp, cmds, 2, NULL);
	if (rc) return rc;
	for (uint32_t i=1; i<c->repeats; ++i) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_DRAW_INDX_OFFSET, 3);
		az_cmd_emit_dw(gpu, 4u | (2u<<6) | (1u<<8));
		az_cmd_emit_dw(gpu, 1u);
		az_cmd_emit_dw(gpu, c->vertices);
	}

	az_vsc_complete(gpu, base, c->pitch, false);
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_MEM_TO_SCRATCH, 4);
	az_cmd_emit_dw(gpu, AZ_VSC_PIPES);
	az_cmd_emit_dw(gpu, 0);
	az_cmd_emit_qw(gpu, base + AZ_VSC_STATE);
	for (uint32_t slot = 0; slot < 8u; ++slot) {
		az_vsc_packet(gpu, AZ_VSC_CP_REG_TEST, (1u << 18) | (slot << 20) | (1u << 25));
		az_cmd_emit_pkt7(gpu, AZ_VSC_CP_COND_REG_EXEC, 2);
		az_cmd_emit_dw(gpu, 1u << 28); /* PRED_TEST */
		az_cmd_emit_dw(gpu, 4); /* skip exactly one CP_MEM_WRITE */
		az_cmd_put_mem_write32(gpu, base + AZ_VSC_MARKS + slot * 4u, ST_VSC_COOKIE + slot);
	}
	az_cmd_put_mem_write32(gpu, base + AZ_VSC_DONE, ST_VSC_COOKIE + 8u);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
	az_vsc_restore(gpu);
	return 0;
}

#ifdef AZ_HOST_TEST
static uint64_t
st_vsc_qword(const uint32_t *p)
{
	return p[0] | ((uint64_t)p[1] << 32);
}

/* Walk packet boundaries. No expected visibility bits are ever written to VSC_STATE. */
static bool
st_vsc_check_packets(const st_vsc_case_t *c)
{
	st_pm4_audit_t audit;
	if (!st_audit_captured_pm4(&audit)) return false;
	unsigned phase = 0, slots = 0, draws = 0, clean = 0, fences = 0, overflow_checks = 0;
	const uint64_t base = c->streams->bo.iova;
	for (unsigned i = 0; i < g_mock_pkt_len;) {
		const uint32_t header = g_mock_pkts[i++];
		const uint32_t *p = g_mock_pkts + i;
		if ((header >> 28) == 4u) {
			unsigned reg = (header >> 8) & 0x3ffffu, n = header & 127u;
			if (reg < AZ_REG_VSC_STATE(32) && reg + n > AZ_REG_VSC_STATE(0)) return false;
			i += n;
			continue;
		}
		unsigned n = header & 0x7fffu, op = (header >> 16) & 0x7fu;
		if (op == AZ_VSC_CP_PSEUDO_REG && n == 9 && phase == 0 && p[0] == 8 && p[3] == 9 && p[6] == 10 &&
		    st_vsc_qword(p+1) == base + AZ_VSC_DRAW && st_vsc_qword(p+4) == base + AZ_VSC_SIZES &&
		    st_vsc_qword(p+7) == base + AZ_VSC_PRIM) phase = 1;
		else if (op == AZ_PM4_EVENT_WRITE7 && p[0] == AZ_VSC_BEGIN && phase == 1) phase = 2;
		else if (op == AZ_PM4_DRAW_INDX_OFFSET && phase == 2 && n == 3 && p[2] == c->vertices) draws++;
		else if (op == AZ_PM4_EVENT_WRITE7 && p[0] == AZ_VSC_END && phase == 2 && draws == c->repeats) phase = 3;
		else if (op == AZ_PM4_EVENT_WRITE7 && p[0] == AZ_VSC_CACHE_CLEAN && phase == 3) clean++;
		else if (op == AZ_PM4_WAIT_FOR_IDLE && phase == 3 && clean == 1) fences = 1;
		else if (op == AZ_PM4_WAIT_FOR_ME && phase == 3 && fences == 1) fences = 2;
		else if (op == AZ_VSC_CP_REG_TO_MEM && n == 3 && p[0] == (AZ_REG_VSC_STATE(0) | (32u << 18)) &&
		    st_vsc_qword(p+1) == base + AZ_VSC_STATE && phase == 3 && fences == 2) phase = 4;
		else if (op == AZ_VSC_CP_REG_TO_MEM && n == 3 && p[0] == (AZ_REG_VSC_STATE(0) | (1u << 18)) &&
		    st_vsc_qword(p+1) == base + AZ_VSC_EFFECTIVE && phase == 4) phase = 11;
		else if (op == AZ_PM4_WAIT_MEM_WRITES && phase == 11) phase = 12;
		else if (op == AZ_PM4_WAIT_FOR_ME && phase == 12) phase = 13;
		else if (op == 0x45u && n == 8 && phase == 13 && overflow_checks < 2 && p[0] == 0x105u &&
		    p[1] == (overflow_checks ? 0x0c78u : 0x0c58u) && !p[2] && p[3] == c->pitch-AZ_VSC_PAD &&
		    p[4] == UINT32_MAX && st_vsc_qword(p+5) == base+AZ_VSC_EFFECTIVE && p[7] == UINT32_MAX)
			++overflow_checks;
		else if (op == AZ_PM4_WAIT_MEM_WRITES && phase == 13 && overflow_checks == 2) phase = 5;
		else if (op == AZ_PM4_WAIT_FOR_ME && phase == 5) phase = 6;
		else if (op == AZ_VSC_CP_MEM_TO_SCRATCH && phase == 6 && n == 4 && p[0] == 32 && !p[1] &&
		    st_vsc_qword(p+2) == base + AZ_VSC_STATE) phase = 7;
		else if (op == AZ_VSC_CP_REG_TEST && phase == 7 && slots < 8 && n == 1 &&
		    p[0] == ((1u << 18) | (slots << 20) | (1u << 25))) phase = 8;
		else if (op == AZ_VSC_CP_COND_REG_EXEC && phase == 8 && n == 2 && p[0] == (1u << 28) && p[1] == 4) phase = 9;
		else if (op == AZ_PM4_MEM_WRITE && phase == 9 && n == 3 &&
		    st_vsc_qword(p) == base + AZ_VSC_MARKS + slots*4u && p[2] == ST_VSC_COOKIE + slots) {
			++slots; phase = 7;
		} else if (op == AZ_PM4_MEM_WRITE && slots == 8 && phase == 7 && n == 3 &&
		    st_vsc_qword(p) == base + AZ_VSC_DONE && p[2] == ST_VSC_COOKIE + 8u) phase = 10;
		i += n;
	}
	return phase == 10 && slots == 8 && draws == c->repeats;
}
#endif

/* A regular sysmem draw supplies an independent, pixel-derived tile mask. */
static int
st_vsc_raster(az_queue_t *q, st_render_pso_t *pso, az_tex_t *rt, az_buf_t *pixels,
    uint32_t first, uint32_t vertices, uint32_t *mask)
{
	az_cmd_begin_render_pass_t rp = {.width = ST_VSC_W, .height = ST_VSC_H, .color_mask = 1, .sample_count = 1};
	rp.colors[0].tex = rt;
	rp.colors[0].load_action = AZ_MTL_LOAD_CLEAR;
	rp.colors[0].store_action = AZ_MTL_STORE_STORE;
	rp.colors[0].clear_val[2] = rp.colors[0].clear_val[3] = 1.0;
	az_cmd_stream_t s;
	az_cmd_stream_init(&s, 4096);
	az_cmd_begin_render_pass(&s, &rp);
	az_cmd_set_render_pso(&s, (az_render_pso_t *)pso);
	az_cmd_draw(&s, 3, first, vertices, 1, 0);
	az_cmd_end_render_pass(&s);
	const uint32_t origin[3] = {0,0,0}, extent[3] = {ST_VSC_W,ST_VSC_H,1};
	az_cmd_blit_tex_to_buf(&s, rt, 0, 0, origin, extent, pixels, 0, ST_VSC_W*4u, ST_VSC_W*ST_VSC_H*4u);
	int rc = submit_and_wait(q, &s);
	az_cmd_stream_destroy(&s);
	if (rc) return -1;
	*mask = 0;
#ifndef AZ_HOST_TEST
	az_cpu_read_barrier();
	const uint32_t *px = az_buf_contents(pixels);
	if (!px) return 1;
	for (unsigned y = 0; y < ST_VSC_H; ++y)
		for (unsigned x = 0; x < ST_VSC_W; ++x) {
			uint32_t color = px[y*ST_VSC_W+x];
			if (color == 0xffff0000u) *mask |= 1u << (4u*(y/ST_TILE_H) + x/ST_TILE_W);
			else if (color != 0xff0000ffu) return 1;
		}
#endif
	return 0;
}

typedef struct {
	az_cmd_begin_render_pass_t rp;
	az_gmem_exec_opts_t opts;
	const az_cmd_hdr_t *cmds[258];
	unsigned draws;
} st_vsc_render_t;

static int
st_vsc_tile_replay(az_batch_ctx_t *ctx, void *arg)
{
	st_vsc_render_t *render = arg;
	bool fallback = false;
	int rc = az_exec_render_pass_gmem(ctx, &render->rp, render->cmds, render->draws+1u,
	    render->draws, &render->opts, &fallback);
	return rc ? rc : fallback ? -1 : 0;
}

#ifdef AZ_HOST_TEST
static bool
st_vsc_check_replay(const st_vsc_case_t *c, bool per_draw, bool preserve_empty)
{
	st_pm4_audit_t audit;
	if (!st_audit_captured_pm4(&audit) || audit.rm6_bin_start_cnt != 8u) return false;
	const uint64_t base = c->streams->bo.iova;
	unsigned observed = 0, with_mask = 0, producer = 0;
	uint32_t loads = 0, stores = 0;
	uint32_t selected = 0, closed = 0, overflow_guards = 0, tile_guards = 0;
	bool valid_written = false, tiles_written = false, tiles_loaded = false;
	for (unsigned i = 0; i < g_mock_pkt_len;) {
		const uint32_t header = g_mock_pkts[i++];
		const uint32_t *p = g_mock_pkts + i;
		if ((header >> 28) == 4u) { i += header & 127u; continue; }
		const unsigned n = header & 0x7fffu, op = (header >> 16) & 0x7fu;
		if (op == AZ_PM4_MEM_WRITE && n == 3u && st_vsc_qword(p) == base+AZ_VSC_STREAM_OK &&
		    p[2] == 1u) valid_written = true;
		if (op == 0x45u && n == 8u && p[0] == 0x105u && !p[2] && p[3] == c->pitch-AZ_VSC_PAD &&
		    p[4] == UINT32_MAX && st_vsc_qword(p+5) == base+AZ_VSC_STREAM_OK && !p[7]) {
			if (!valid_written) return false;
			if (p[1] == 0x0c58u) overflow_guards |= 1u;
			if (p[1] == 0x0c78u) overflow_guards |= 2u;
		}
		if (op == AZ_VSC_CP_REG_TO_MEM && n == 3u && p[0] == (AZ_REG_VSC_STATE(0) | (1u<<18)) &&
		    st_vsc_qword(p+1) == base+AZ_VSC_STREAM_TILES) tiles_written = true;
		if (op == 0x45u && n == 8u && p[0] == 0x105u && !p[2] && p[3] == c->pitch-AZ_VSC_PAD &&
		    p[4] == UINT32_MAX && st_vsc_qword(p+5) == base+AZ_VSC_STREAM_TILES && !p[7]) {
			if (!tiles_written) return false;
			if (p[1] == 0x0c58u) tile_guards |= 1u;
			if (p[1] == 0x0c78u) tile_guards |= 2u;
		}
		if (op == AZ_VSC_CP_MEM_TO_SCRATCH && n == 4 && p[0] == 1 && p[1] == 1 &&
		    st_vsc_qword(p+2) == base+AZ_VSC_STREAM_TILES)
			tiles_loaded = overflow_guards == 3u && tile_guards == 3u;
		if (op == AZ_VSC_CP_REG_TEST && n == 1u && (p[0] & 0x3ffffu) == 1u) {
			const unsigned slot = (p[0] >> 20) & 31u;
			if (!per_draw || !tiles_loaded || slot >= 8u || p[0] != ((1u<<25)|(slot<<20)|(1u<<18)|1u) ||
			    i+6u > g_mock_pkt_len || p[1] != az_hw_pm4_type7(AZ_VSC_CP_COND_REG_EXEC,2u) ||
			    p[2] != (1u<<28)) return false;
			if (p[3] == 9u) {
				if ((selected & (1u<<slot)) || i+13u > g_mock_pkt_len ||
				    p[4] != az_hw_pm4_type7(0x2eu,4u) || p[5] != (1u | (8u<<16) | (slot<<22)) ||
				    p[6] || p[7] || p[8] || p[9] != az_hw_pm4_type7(AZ_PM4_CP_SET_VISIBILITY_OVERRIDE,1u) ||
				    p[10] || p[11] != az_hw_pm4_type7(AZ_PM4_CP_SET_MODE,1u) || p[12]) return false;
				selected |= 1u<<slot;
			} else {
				if (p[3] != 2u || !(observed & (1u<<slot)) || (closed & (1u<<slot)) ||
				    i+8u > g_mock_pkt_len || p[4] != az_hw_pm4_type7(AZ_PM4_SET_MARKER,1u) ||
				    p[5] != (AZ_PM4_SET_MARKER_MODE_RM6_BIN_END_OF_DRAWS | AZ_PM4_SET_MARKER_USES_GMEM) ||
				    p[6] != az_hw_pm4_type7(AZ_PM4_CP_SET_VISIBILITY_OVERRIDE,1u) || p[7] != 1u)
					return false;
				closed |= 1u<<slot;
			}
			i += n;
			continue;
		}
		if (op == AZ_VSC_CP_PSEUDO_REG && n == 9u && producer == 0 &&
		    st_vsc_qword(p+1) == base+AZ_VSC_DRAW) producer = 1;
		if (op == AZ_PM4_EVENT_WRITE7 && p[0] == AZ_VSC_BEGIN && producer == 1) producer = 2;
		if (op == AZ_PM4_INDIRECT_BUFFER && n == 3u && st_vsc_qword(p) && p[2] && producer == 2)
			producer = 3;
		if (op == AZ_PM4_EVENT_WRITE7 && p[0] == AZ_VSC_END && producer == 3) producer = 4;
		if (op == AZ_VSC_CP_MEM_TO_SCRATCH && n == 4 && p[0] == 1 && !p[1] &&
		    st_vsc_qword(p+2) == base+AZ_VSC_EFFECTIVE) ++with_mask;
		if (op == AZ_VSC_CP_REG_TEST) {
			const unsigned slot = (p[0] >> 20) & 31u;
			if (preserve_empty && p[3] != 8u) {
				if (!with_mask || slot >= 8u || n != 1u ||
				    p[0] != ((1u<<18)|(slot<<20)|(1u<<25)) ||
				    p[1] != az_hw_pm4_type7(AZ_VSC_CP_COND_REG_EXEC,2u) ||
				    p[2] != (1u<<28) || p[3] > g_mock_pkt_len-i-4u) return false;
				const unsigned end = i + 4u + p[3];
				unsigned blits = 0, kind = 0, resolves = 0;
				for (unsigned at=i+4u; at<end;) {
					const uint32_t head = g_mock_pkts[at++];
					const unsigned type = head>>28, len = head & (type == 4u ? 127u : 0x7fffu);
					if ((type!=4u && type!=7u) || len > end-at) return false;
					if (head == az_hw_pm4_type4(AZ_REG_RB_BLIT_INFO,1u)) {
						++blits;
						kind = g_mock_pkts[at]&3u;
					}
					if (head == az_hw_pm4_type7(AZ_PM4_EVENT_WRITE7,1u) &&
					    (g_mock_pkts[at]&0x7fu) == AZ_EV_CCU_RESOLVE) ++resolves;
					if (head == az_hw_pm4_type7(AZ_PM4_INDIRECT_BUFFER,3u) ||
					    head == az_hw_pm4_type7(AZ_PM4_SET_MARKER,1u)) return false;
					at += len;
				}
				if (blits!=1u || resolves!=1u) return false;
				if (kind==3u && !(loads&(1u<<slot)) && !(observed&(1u<<slot))) loads |= 1u<<slot;
				else if (kind==0u && !(stores&(1u<<slot)) && (observed&(1u<<slot))) stores |= 1u<<slot;
				else return false;
				i += n;
				continue;
			}
			if (!with_mask || n != 1 || slot >= 8 || (observed & (1u<<slot)) ||
			    p[0] != ((1u<<18) | (slot<<20) | (1u<<25)) || i+12u > g_mock_pkt_len ||
			    p[1] != az_hw_pm4_type7(AZ_VSC_CP_COND_REG_EXEC,2u) || p[2] != (1u<<28) ||
			    p[3] != 8u || p[4] != az_hw_pm4_type7(AZ_PM4_INDIRECT_BUFFER,3u) ||
			    !st_vsc_qword(p+5) || !p[7] || p[8] != az_hw_pm4_type7(AZ_PM4_MEM_WRITE,3u) ||
			    st_vsc_qword(p+9) != base+AZ_VSC_DRAW_MARKS+4u*slot || p[11] != slot+1u)
				return false;
			if (per_draw && !(selected & (1u<<slot))) return false;
			observed |= 1u<<slot;
		}
		i += n;
	}
	return observed == 255u && producer == 4 && selected == (per_draw ? 255u : 0u) &&
	    closed == selected && loads == (preserve_empty ? 255u : 0u) && stores == loads;
}
#endif

static int
st_vsc_pixels(az_dev_t *dev, az_queue_t *q, st_render_pso_t *normal, const st_vsc_case_t *c,
    unsigned sample, bool load, uint32_t raster, uint32_t effective, bool per_draw)
{
	const uint32_t size[] = {ST_VSC_W,ST_VSC_H,1u}, origin[] = {0u,0u,0u};
	const unsigned count = ST_VSC_W * ST_VSC_H;
	az_tex_desc_t td = {.texture_type=AZ_MTL_TEX_2D,.pixel_format=AZ_MTL_FMT_BGRA8_UNORM,
	    .width=ST_VSC_W,.height=ST_VSC_H,.depth=1,.mipmap_levels=1,.sample_count=1,.array_length=1};
	az_buf_t *readback[2] = {NULL,NULL};
	az_tex_t *target[2] = {NULL,NULL}, *msaa = NULL;
	st_render_pso_t pso = *normal;
	pso.desc.sample_count = sample;
	az_cmd_bind_render_pso_t bind = {.hdr={.op=AZ_OP_BIND_RENDER_PSO},.pso=(az_render_pso_t *)&pso};
	az_cmd_draw_t draw = {.hdr={.op=AZ_OP_DRAW},.primitive=3,.vertex_start=c->first,
	    .vertex_count=c->vertices,.instance_count=1};
	az_cmd_draw_t left = draw, right = draw;
	left.vertex_start = 0u; left.vertex_count = 3u;
	right.vertex_start = 3u; right.vertex_count = 3u;
	az_gmem_tile_visibility_t visibility = {c->streams,ST_VSC_W,ST_VSC_H,ST_TILE_W,ST_TILE_H,
	    AZ_VSC_EFFECTIVE,AZ_VSC_DRAW_MARKS,c->pitch,per_draw};
	st_vsc_render_t render = { .rp={.width=ST_VSC_W,.height=ST_VSC_H,.color_mask=1,.sample_count=sample},
	    .opts={.force_gmem=true,.visibility=&visibility}, .draws=c->repeats };
	int rc = 1;
	if (!c->repeats || c->repeats > 256u) return 1;
	render.cmds[0]=&bind.hdr;
	const bool split = per_draw && c->vertices == 6u;
	if (split && render.draws < 8u) render.draws = 8u;
	for (unsigned i=1; i<=render.draws; ++i)
		render.cmds[i] = split ? (i%2u ? &left.hdr : &right.hdr) : &draw.hdr;
	if (sample > 1u) {
		td.sample_count=sample;
		msaa=az_tex_create(dev,&td);
		td.sample_count=1;
		if (!msaa) goto out;
	}
	for (unsigned path=0; path<2u; ++path) {
		target[path]=az_tex_create(dev,&td);
		readback[path]=az_buf_create(dev,count*4u,0,NULL);
		if (!target[path] || !target[path]->cpu_ptr || !readback[path] || !az_buf_contents(readback[path])) goto out;
		const az_tex_mip_layout_t *mip=&target[path]->layout.mips[0];
		for (unsigned y=0; y<ST_VSC_H; ++y) {
			uint32_t *row=(uint32_t *)((uint8_t *)target[path]->cpu_ptr+mip->offset+(size_t)y*mip->row_bytes);
			for (unsigned x=0; x<ST_VSC_W; ++x)
				row[x]=load ? (0xff200040u | (((x+3u*y)&255u)<<8)) : (path ? 0xff116611u : 0xff661166u);
		}
		memset(az_buf_contents(readback[path]), path ? 0x5c : 0x39, count*4u);
		az_cpu_write_barrier();
		az_pass_attachment_t *att=&render.rp.colors[0];
		att->tex=msaa ? msaa : target[path];
		att->resolve_tex=msaa ? target[path] : NULL;
		att->load_action=load ? AZ_MTL_LOAD_LOAD : AZ_MTL_LOAD_CLEAR;
		att->store_action=msaa ? AZ_MTL_STORE_MS_RESOLVE : AZ_MTL_STORE_STORE;
		att->clear_val[2]=att->clear_val[3]=1;
		az_cmd_stream_t cs;
		az_cmd_stream_init(&cs,65536u);
		int err=0;
		const char *phase = path ? "stream_render" : "reference_render";
		if (!path) {
			/* Same geometry. Use ordinary sysmem for LOAD/STORE and
			 * ordinary unconditional GMEM for the multisample resolve. */
			const char *mode=msaa ? "AZ_GMEM" : "AZ_SYSMEM_ONLY";
			err=setenv(mode,"1",1);
			if (!err) {
				err=az_cmd_begin_render_pass(&cs,&render.rp);
				if (!err) az_cmd_set_render_pso(&cs,(az_render_pso_t *)&pso);
				for (unsigned i=1; !err && i<=render.draws; ++i) {
					const az_cmd_draw_t *d = (const az_cmd_draw_t *)render.cmds[i];
					err=az_cmd_draw(&cs,3,d->vertex_start,d->vertex_count,1,0);
				}
				if (!err) err=az_cmd_end_render_pass(&cs);
				if (!err) err=submit_and_wait(q,&cs);
				unsetenv(mode);
			}
			az_cmd_stream_destroy(&cs);
			az_cmd_stream_init(&cs,4096u);
		} else {
			/* A missing or stale producer in this GMEM batch cannot pass. */
			uint32_t *stream_data = az_buf_contents(c->streams);
			stream_data[AZ_VSC_EFFECTIVE/4u] = ~effective;
			for (unsigned slot=0; slot<8u; ++slot)
				stream_data[AZ_VSC_DRAW_MARKS/4u+slot] = ST_VSC_POISON;
			stream_data[AZ_VSC_STREAM_OK/4u] = ST_VSC_POISON;
			stream_data[AZ_VSC_STREAM_TILES/4u] = ST_VSC_POISON;
			az_cpu_write_barrier();
#ifdef AZ_HOST_TEST
			st_mock_reset_capture();
#endif
			err=az_selftest_submit_batch(dev,st_vsc_tile_replay,&render);
#ifdef AZ_HOST_TEST
			if (!err && !st_vsc_check_replay(c,per_draw,per_draw && load && sample==1u)) err=1;
#endif
		}
		if (!err) {
			phase = path ? "stream_readback" : "reference_readback";
			err=az_cmd_blit_tex_to_buf(&cs,target[path],0,0,origin,size,readback[path],0,
			    ST_VSC_W*4u,count*4u);
		}
		if (!err) err=submit_and_wait(q,&cs);
		az_cmd_stream_destroy(&cs);
		if (err) {
			az_cpu_read_barrier();
			const volatile uint32_t *v=az_buf_contents(c->streams);
			uint32_t marked=0;
			for (unsigned slot=0; slot<8; ++slot)
				if (v[AZ_VSC_DRAW_MARKS/4u+slot] == slot+1u) marked |= 1u<<slot;
			printf("[az-vsc-error] phase=%s rc=%d per_draw=%u draws=%u mask=%08x stream=%08x "
			    "valid=%08x marked=%02x prim=%u draw=%u size=%u\n", phase,err,(unsigned)per_draw,
			    render.draws,v[AZ_VSC_EFFECTIVE/4u],v[AZ_VSC_STREAM_TILES/4u],v[AZ_VSC_STREAM_OK/4u],
			    marked,v[AZ_VSC_LENGTHS/4u],v[AZ_VSC_LENGTHS/4u+1],v[AZ_VSC_SIZES/4u]);
			rc=err;
			goto out;
		}
	}
#ifdef AZ_HOST_TEST
	(void)raster; (void)effective;
	rc=0;
#else
	az_cpu_read_barrier();
	const uint32_t *want=az_buf_contents(readback[0]), *got=az_buf_contents(readback[1]);
	const uint32_t *marks=(const uint32_t *)az_buf_contents(c->streams)+AZ_VSC_DRAW_MARKS/4u;
	uint32_t mask=0, diff=0, bad=0, drawn=0;
	unsigned max_err=0;
	for (unsigned i=0; i<8; ++i) {
		if (marks[i]==i+1u) mask |= 1u<<i;
		else if (marks[i]!=ST_VSC_POISON) ++bad;
	}
	for (unsigned i=0; i<count; ++i) {
		unsigned x=i%ST_VSC_W, y=i/ST_VSC_W, slot=4u*(y/ST_TILE_H)+x/ST_TILE_W;
		uint32_t background=load ? (0xff200040u | (((x+3u*y)&255u)<<8)) : 0xff0000ffu;
		if (got[i]!=background) drawn |= 1u<<slot;
		if (got[i]==want[i]) continue;
		++diff;
		for (unsigned ch=0; ch<32u; ch+=8u) {
			unsigned d=(unsigned)abs((int)((want[i]>>ch)&255u)-(int)((got[i]>>ch)&255u));
			if (d>max_err) max_err=d;
		}
	}
	if (per_draw) {
		const uint32_t *words = az_buf_contents(c->streams);
		const uint32_t ok = words[AZ_VSC_STREAM_OK/4u];
		const bool expect_ok = c->pitch == AZ_VSC_PITCH;
		if (ok != (uint32_t)expect_ok) ++bad;
		if (words[AZ_VSC_STREAM_TILES/4u] != (expect_ok ? raster : 0u)) ++bad;
		printf("[az-vsc-per-draw] draws=%u stream_ok=%u samples=%u load=%u executed=%02x painted=%02x "
		    "pixels=%u diff=%u max_err=%u bad=%u\n", render.draws,ok,sample,(unsigned)load,
		    mask,drawn,count,diff,max_err,bad);
	} else {
		printf("[az-vsc-pixels] samples=%u load=%u effective=%02x executed=%02x painted=%02x "
		    "pixels=%u diff=%u max_err=%u bad=%u\n",sample,(unsigned)load,effective,mask,drawn,count,diff,max_err,bad);
	}
	rc=(mask!=effective || drawn!=raster || diff || bad);
#endif
out:
	az_tex_release(msaa);
	for (unsigned i=0; i<2u; ++i) { az_buf_release(readback[i]); az_tex_release(target[i]); }
	return rc;
}

/* Reuse both CPU addresses while alternating two real vertex programs. The
 * reference path retains distinct shader objects for the whole test. */
static int
st_vsc_shader_reuse(az_ir3_compiler_t *comp, az_queue_t *q, st_render_pso_t *ref,
    az_tex_t *rt, az_buf_t *pixels, char *err, size_t err_size)
{
	uint32_t spv[sizeof(st_vsc_vs_spv)/sizeof(uint32_t)];
	memcpy(spv, st_vsc_vs_spv, sizeof(spv));
	/* Reflect the six distinct X coordinates in vsc_probe.vert. */
	const uint32_t xbits[6] = {0xbf6b851fu,0xbf147ae1u,0xbf400000u,0x3da3d70au,0x3ed70a3du,0x3e800000u};
	unsigned changed = 0;
	for (size_t at = 5; at < sizeof(spv)/sizeof(spv[0]);) {
		const unsigned words = spv[at] >> 16;
		if (!words || words > sizeof(spv)/sizeof(spv[0])-at) return 1;
		if ((spv[at] & 0xffffu) == 43u && words == 4u) { /* OpConstant */
			for (unsigned j = 0; j < 6; ++j)
				if (spv[at+3] == xbits[j]) { spv[at+3] ^= 0x80000000u; ++changed; break; }
		}
		at += words;
	}
	if (changed != 6) return 1;
	az_compiled_shader_t *mirrored = NULL;
	if (az_ir3_compile_spirv(comp, spv, sizeof(spv)/sizeof(spv[0]), AZ_STAGE_VERTEX,
	    "main", NULL, &mirrored, err, err_size)) return 1;
	const az_compiled_shader_t *original = ref->vs;
	const unsigned bytes = original->bin_bytes;
	const unsigned image_bytes = ST_VSC_W*ST_VSC_H*4u;
	az_compiled_shader_t *slot = malloc(sizeof(*slot));
	uint32_t *code = malloc(bytes);
	void *gold = malloc(image_bytes);
	int rc = 1;
	if (!slot || !code || !gold || !bytes || mirrored->bin_bytes != bytes ||
	    mirrored->bin[0] != original->bin[0] || !memcmp(mirrored->bin,original->bin,bytes)) goto out;
	st_render_pso_t render = *ref;
	for (unsigned step = 0; step < 3; ++step) {
		const az_compiled_shader_t *program = step == 1 ? original : mirrored;
		uint32_t reference_mask = 0, actual_mask = 0;
		render.vs = program;
		if (az_ir3_link_vs_fs(program, ref->fs, &render.link, err, err_size) ||
		    st_vsc_raster(q, &render, rt, pixels, 0, 6, &reference_mask)) goto out;
		memcpy(gold, az_buf_contents(pixels), image_bytes);
		*slot = *program;
		memcpy(code, program->bin, bytes);
		slot->bin = code;
		render.vs = slot;
		if (st_vsc_raster(q, &render, rt, pixels, 0, 6, &actual_mask)) goto out;
#ifndef AZ_HOST_TEST
		const uint32_t wanted = step == 1 ? 0x41u : 0x28u;
		const int identical = !memcmp(gold, az_buf_contents(pixels), image_bytes);
		printf("[az-shader-reuse] step=%u bytes=%u reference=%02x actual=%02x identical=%d\n",
		    step, bytes, reference_mask, actual_mask, identical);
		if (reference_mask != wanted || actual_mask != wanted || !identical) goto out;
#endif
	}
	rc = 0;
#ifdef AZ_HOST_TEST
	puts("[TEST 8] PASS(host-shader-reuse): two distinct IR3 binaries share length and first word");
#else
	puts("[TEST 8] PASS(HW-shader-reuse): three address reuses matched all 196608 reference pixels max_err=0");
#endif
out:
	free(gold);
	free(code);
	free(slot);
	az_compiled_shader_free(mirrored);
	return rc;
}

static int
st_check_vsc(az_dev_t *dev, az_queue_t *q, az_ir3_compiler_t *comp)
{
	char err[256] = {0};
	az_compiled_shader_t *vs = NULL, *fs = NULL;
	st_vsc_case_t c = {0};
	st_render_pso_t ref = {0};
	az_tex_desc_t td = {.texture_type = AZ_MTL_TEX_2D, .pixel_format = AZ_MTL_FMT_BGRA8_UNORM,
	    .width = ST_VSC_W, .height = ST_VSC_H, .mipmap_levels = 1};
	az_tex_t *rt = az_tex_create(dev, &td);
	az_buf_t *pixels = az_buf_create(dev, ST_VSC_W*ST_VSC_H*4u, 0, NULL);
	c.streams = az_buf_create(dev, AZ_VSC_BYTES, 0, NULL);
	int result = 1;
	if (!rt || !pixels || !az_buf_contents(pixels) || !c.streams || !az_buf_contents(c.streams)) goto done;
	if (az_ir3_compile_spirv(comp, st_vsc_vs_spv, sizeof(st_vsc_vs_spv)/4, AZ_STAGE_VERTEX, "main", NULL, &vs, err, sizeof(err)) ||
	    az_ir3_compile_spirv(comp, k_spv_t3_frag, sizeof(k_spv_t3_frag)/4, AZ_STAGE_FRAGMENT, "main", NULL, &fs, err, sizeof(err)) ||
	    az_ir3_link_vs_fs(vs, fs, &ref.link, err, sizeof(err))) goto done;
	ref.vs = vs;
	ref.fs = fs;
	ref.desc.rasterization_enabled = 1;
	ref.desc.colors[0].pixel_format = AZ_MTL_FMT_BGRA8_UNORM;
	ref.desc.colors[0].write_mask = 15;
	if (st_vsc_shader_reuse(comp, q, &ref, rt, pixels, err, sizeof(err))) goto done;
	c.pso = ref;
	c.pso.fs = NULL; /* constant red FS has no varyings. Same position linkage in both passes. */
	const uint32_t starts[] = {0,3,0,0}, counts[] = {6,3,3,6};
#ifndef AZ_HOST_TEST
	const uint32_t expected[] = {0x41,0x40,0x01,0x41};
#endif
	for (unsigned i = 0; i < 4; ++i) {
		const bool stress = i==3u;
		c.pitch = stress ? 128u : AZ_VSC_PITCH;
		c.repeats = stress ? 256u : 1u;
		c.first = starts[i];
		c.vertices = counts[i];
		uint32_t raster = 0;
		result = st_vsc_raster(q, &ref, rt, pixels, c.first, c.vertices, &raster);
		if (result) break;
		uint32_t *data = az_buf_contents(c.streams);
		memset(data, 0xd6, AZ_VSC_BYTES);
		az_cpu_write_barrier();
#ifdef AZ_HOST_TEST
		st_mock_reset_capture();
#endif
		result = az_selftest_submit_batch(dev, st_vsc_record, &c);
		if (result) { result = -1; break; }
		uint32_t effective = 0;
#ifdef AZ_HOST_TEST
		if (!st_vsc_check_packets(&c)) { result = 1; break; }
#else
		az_cpu_read_barrier();
		const uint32_t raw = data[AZ_VSC_STATE/4], prim = data[AZ_VSC_LENGTHS/4];
		const uint32_t draw = data[AZ_VSC_LENGTHS/4+1], bytes = data[AZ_VSC_SIZES/4];
		uint32_t pred = 0, bad = 0;
		for (unsigned slot = 0; slot < 8; ++slot) {
			uint32_t mark = data[AZ_VSC_MARKS/4+slot];
			if (mark == ST_VSC_COOKIE+slot) pred |= 1u << slot;
			else if (mark != ST_VSC_POISON) ++bad;
		}
		for (unsigned j = 0; j < 4096/4; ++j)
			if (data[(AZ_VSC_DRAW-4096)/4+j] != ST_VSC_POISON ||
			    data[(AZ_VSC_SIZES-4096)/4+j] != ST_VSC_POISON) ++bad;
		if (data[AZ_VSC_DONE/4] != ST_VSC_COOKIE+8u) ++bad;
		printf("[az-vsc-probe] case=%u raster=%02x visibility=%08x pred=%02x prim=%u draw=%u size=%u bad=%u\n",
		    i, raster, raw, pred, prim, draw, bytes, bad);
		fflush(stdout);
		const uint32_t limit=c.pitch-AZ_VSC_PAD;
		const bool overflow=prim>=limit || draw>=limit;
		const uint32_t word=data[AZ_VSC_EFFECTIVE/4];
		effective=word & 255u;
		if (stress) {
			for (unsigned off=AZ_VSC_PIPES*c.pitch; off<AZ_VSC_PIPES*c.pitch+4096u; off+=4)
				if (data[(AZ_VSC_PRIM+off)/4] != ST_VSC_POISON ||
				    data[(AZ_VSC_DRAW+off)/4] != ST_VSC_POISON) ++bad;
			printf("[az-vsc-overflow] repeats=%u capacity=%u prim=%u draw=%u effective=%08x bad=%u\n",
			    c.repeats,limit,prim,draw,word,bad);
		}
		if (raster != expected[i] || bad || overflow != stress ||
		    (!stress && ((raw & 255u)!=raster || pred!=raster || word!=raw || bytes>=limit)) ||
		    (stress && word!=UINT32_MAX)) { result = 1; break; }
#endif
		result=st_vsc_pixels(dev,q,&ref,&c,i==2u ? 4u : 1u,i==1u,raster,effective,false);
		if (!result) result=st_vsc_pixels(dev,q,&ref,&c,i==2u ? 4u : 1u,i==1u,raster,effective,true);
		if (result) break;
	}
done:
	if (result) printf("[TEST 8] FAIL(vsc): rc=%d %s\n", result, err);
#ifdef AZ_HOST_TEST
	else {
		puts("[TEST 8] PASS(host-vsc): binning draw, ordered visibility readback and eight conditional writes");
		puts("[TEST 8] PASS(host-vsc-replay): checked overflow packets and eight guarded GMEM draws");
		puts("[TEST 8] PASS(host-vsc-inline): same-pass geometry IB precedes tile predicates");
		puts("[TEST 8] PASS(host-vsc-per-draw): eight four-word tile selectors and two overflow guards");
		puts("[TEST 8] PASS(host-vsc-empty-io): eight conditional LOAD/STORE pairs, CLEAR and resolve unconditional");
	}
#else
	else {
		puts("[TEST 8] PASS(HW-vsc): three raster masks match VSC and eight predicates max_err=0");
		puts("[TEST 8] PASS(HW-vsc-replay): clear, load, MS resolve and real stream overflow max_err=0");
		puts("[TEST 8] PASS(HW-vsc-inline): same-pass geometry replaces poisoned mask max_err=0");
		puts("[TEST 8] PASS(HW-vsc-per-draw): split draws, load, resolve and overflow max_err=0");
		puts("[TEST 8] PASS(HW-vsc-empty-io): sparse LOAD/STORE preserved patterned pixels across eight tiles max_err=0");
	}
#endif
	fflush(stdout);
	az_buf_release(pixels);
	az_buf_release(c.streams);
	az_tex_release(rt);
	if (fs) az_compiled_shader_free(fs);
	if (vs) az_compiled_shader_free(vs);
	return result;
}
