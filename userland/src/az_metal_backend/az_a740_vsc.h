/* A740 VSC binning on the primary rendering thread, one pipe per tile grid. */
#ifndef AZ_A740_VSC_H
#define AZ_A740_VSC_H

#include "az_a740_3d_regs.h"
#include "az_pm4_hooks.h"

enum {
	AZ_VSC_PIPES = 32, AZ_VSC_PITCH = 16384, AZ_VSC_PAD = 64,
	AZ_VSC_PRIM = 0,
	AZ_VSC_DRAW = AZ_VSC_PIPES * AZ_VSC_PITCH + 4096,
	AZ_VSC_SIZES = AZ_VSC_DRAW + AZ_VSC_PIPES * AZ_VSC_PITCH + 4096,
	AZ_VSC_STATE = AZ_VSC_SIZES + 128,
	AZ_VSC_MARKS = AZ_VSC_STATE + 128,
	AZ_VSC_LENGTHS = AZ_VSC_MARKS + 64,
	AZ_VSC_DONE = AZ_VSC_LENGTHS + 8,
	AZ_VSC_EFFECTIVE = AZ_VSC_DONE + 4,
	AZ_VSC_DRAW_MARKS = AZ_VSC_EFFECTIVE + 4,
	AZ_VSC_CLOCK = AZ_VSC_SIZES + 512, AZ_VSC_RECEIPT = AZ_VSC_CLOCK + 24,
	AZ_VSC_STREAM_OK = AZ_VSC_RECEIPT + 8,
	AZ_VSC_STREAM_TILES = AZ_VSC_STREAM_OK + 4,
	AZ_VSC_TILE_CLOCK = AZ_VSC_STREAM_TILES + 4,
	AZ_VSC_BYTES = AZ_VSC_SIZES + 4096
};
_Static_assert(AZ_VSC_TILE_CLOCK % 8 == 0 && AZ_VSC_TILE_CLOCK + 32 <= AZ_VSC_BYTES,
    "four tile timestamps must fit after the visibility receipt");
enum {
	AZ_VSC_CP_PSEUDO_REG = 0x56, AZ_VSC_CP_REG_TO_MEM = 0x3e, AZ_VSC_CP_MEM_TO_SCRATCH = 0x49,
	AZ_VSC_CP_REG_TEST = 0x39, AZ_VSC_CP_COND_REG_EXEC = 0x47,
	AZ_VSC_BEGIN = 0x2c, AZ_VSC_END = 0x2d, AZ_VSC_CACHE_CLEAN = 0x31
};
static inline void
az_vsc_reg(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(reg, 1u));
	az_cmd_emit_dw(gpu, val);
}

static inline void
az_vsc_packet(az_gpu_t *gpu, uint32_t op, uint32_t val)
{
	az_cmd_emit_pkt7(gpu, op, 1u);
	az_cmd_emit_dw(gpu, val);
}

static inline void
az_vsc_copy_regs(az_gpu_t *gpu, uint32_t reg, uint32_t count, uint64_t dst)
{
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_REG_TO_MEM, 3u);
	az_cmd_emit_dw(gpu, reg | (count << 18));
	az_cmd_emit_qw(gpu, dst);
}

static inline void
az_vsc_check_size(az_gpu_t *gpu, uint32_t reg, uint32_t limit, uint64_t dst, uint32_t value)
{
	az_cmd_emit_pkt7(gpu, 0x45u /* CP_COND_WRITE5 */, 8u);
	az_cmd_emit_dw(gpu, 5u | (1u << 8)); /* register >= limit, write memory */
	az_cmd_emit_dw(gpu, reg);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, limit);
	az_cmd_emit_dw(gpu, UINT32_MAX);
	az_cmd_emit_qw(gpu, dst);
	az_cmd_emit_dw(gpu, value);
}

static inline void
az_vsc_begin(az_gpu_t *gpu, uint64_t base, uint32_t pitch, uint32_t width, uint32_t height,
    uint32_t tile_w, uint32_t tile_h, uint32_t nx, uint32_t ny)
{
	const uint32_t tile = (tile_w >> 5) | ((tile_h >> 4) << 8);
	const uint32_t br = (width - 1u) | ((height - 1u) << 16);
	az_vsc_packet(gpu, AZ_PM4_THREAD_CONTROL, AZ_CP_THREAD_BR_ONLY);
	for (uint32_t i = 0; i < 3; ++i) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_AMBLE, 3);
		az_cmd_emit_qw(gpu, 0);
		az_cmd_emit_dw(gpu, i << 20);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_DRAW_STATE, 3);
	az_cmd_emit_dw(gpu, AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS);
	az_cmd_emit_qw(gpu, 0);
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
	az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_COLOR);
	az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_DEPTH);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0);
	az_pm4_emit_shared_3d_baseline(gpu);
	az_vsc_reg(gpu, AZ_REG_RB_CCU_CNTL2, 0x7a600004u);
	az_vsc_reg(gpu, AZ_REG_RB_UNKNOWN_8812, 0);
	az_vsc_reg(gpu, AZ_REG_RB_BLIT_CLEAR_MODE, 1);
	az_vsc_reg(gpu, AZ_REG_GRAS_BIN_FOVEAT, 0);
	az_vsc_reg(gpu, AZ_REG_RB_BIN_FOVEAT, 0);
	az_vsc_packet(gpu, AZ_PM4_CP_SKIP_IB2_ENABLE_GLOBAL, 0);
	/* These pseudo-registers program the real VSC on BR with concurrent binning disabled. */
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_PSEUDO_REG, 9);
	az_cmd_emit_dw(gpu, 8); az_cmd_emit_qw(gpu, base + AZ_VSC_DRAW);
	az_cmd_emit_dw(gpu, 9); az_cmd_emit_qw(gpu, base + AZ_VSC_SIZES);
	az_cmd_emit_dw(gpu, 10); az_cmd_emit_qw(gpu, base + AZ_VSC_PRIM);
	az_vsc_reg(gpu, AZ_REG_GRAS_BIN_CONTROL, tile | (1u << 18));
	az_vsc_reg(gpu, AZ_REG_RB_BIN_CONTROL, tile | (1u << 18));
	az_vsc_reg(gpu, AZ_REG_RB_BIN_CONTROL2, tile);
	az_vsc_reg(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_TL, 0);
	az_vsc_reg(gpu, AZ_REG_GRAS_SC_WINDOW_SCISSOR_BR, br);
	az_vsc_reg(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_1, 0);
	az_vsc_reg(gpu, AZ_REG_GRAS_2D_RESOLVE_CNTL_2, br);
	az_vsc_packet(gpu, AZ_PM4_SET_MARKER, AZ_PM4_SET_MARKER_MODE_RM6_BIN_VISIBILITY);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 1);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_MODE, 1);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0);
	az_vsc_reg(gpu, AZ_REG_VFD_MODE_CNTL, 1);
	az_vsc_reg(gpu, 0x0c02u, tile); /* VSC_BIN_SIZE */
	az_vsc_reg(gpu, 0x0c06u, (nx << 1) | (ny << 11));
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(0x0c10u, AZ_VSC_PIPES));
	az_cmd_emit_dw(gpu, (nx << 20) | (ny << 26)); /* pipe 0 covers the complete tile grid */
	for (unsigned i = 1; i < AZ_VSC_PIPES; ++i) az_cmd_emit_dw(gpu, 0);
	az_vsc_reg(gpu, 0x0c32u, pitch);
	az_vsc_reg(gpu, 0x0c33u, pitch - AZ_VSC_PAD);
	az_vsc_reg(gpu, 0x0c36u, pitch);
	az_vsc_reg(gpu, 0x0c37u, pitch - AZ_VSC_PAD);
	az_vsc_reg(gpu, 0x0d08u, 0);
	az_cmd_emit_event(gpu, AZ_VSC_BEGIN);
	az_vsc_reg(gpu, AZ_REG_RB_WINDOW_OFFSET, 0);
	az_vsc_reg(gpu, AZ_REG_TPL1_WINDOW_OFFSET, 0);
	az_vsc_reg(gpu, AZ_REG_SP_WINDOW_OFFSET, 0);
	az_vsc_reg(gpu, AZ_REG_GRAS_SC_CNTL, 2);
}

static inline void
az_vsc_complete(az_gpu_t *gpu, uint64_t base, uint32_t pitch, bool per_draw)
{
	az_cmd_emit_event(gpu, AZ_VSC_END);
	az_cmd_emit_event(gpu, AZ_VSC_CACHE_CLEAN);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
	az_vsc_copy_regs(gpu, 0x0c58u, 1, base + AZ_VSC_LENGTHS);
	az_vsc_copy_regs(gpu, 0x0c78u, 1, base + AZ_VSC_LENGTHS + 4);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 0);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_MODE, 0);
	az_vsc_copy_regs(gpu, AZ_REG_VSC_STATE(0), AZ_VSC_PIPES, base + AZ_VSC_STATE);
	az_vsc_copy_regs(gpu, AZ_REG_VSC_STATE(0), 1, base + AZ_VSC_EFFECTIVE);
	if (per_draw) {
		az_cmd_put_mem_write32(gpu, base+AZ_VSC_STREAM_OK, 1u);
		az_vsc_copy_regs(gpu, AZ_REG_VSC_STATE(0), 1, base+AZ_VSC_STREAM_TILES);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
	az_vsc_check_size(gpu, 0x0c58u, pitch-AZ_VSC_PAD, base+AZ_VSC_EFFECTIVE, UINT32_MAX);
	az_vsc_check_size(gpu, 0x0c78u, pitch-AZ_VSC_PAD, base+AZ_VSC_EFFECTIVE, UINT32_MAX);
	if (per_draw) {
		az_vsc_check_size(gpu, 0x0c58u, pitch-AZ_VSC_PAD, base+AZ_VSC_STREAM_OK, 0u);
		az_vsc_check_size(gpu, 0x0c78u, pitch-AZ_VSC_PAD, base+AZ_VSC_STREAM_OK, 0u);
		az_vsc_check_size(gpu, 0x0c58u, pitch-AZ_VSC_PAD, base+AZ_VSC_STREAM_TILES, 0u);
		az_vsc_check_size(gpu, 0x0c78u, pitch-AZ_VSC_PAD, base+AZ_VSC_STREAM_TILES, 0u);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
}

/* Scratch word 1 holds populated bins with a usable stream. On overflow
 * this mask is zero while the separate replay mask includes all tiles. */
static inline void
az_vsc_if_stream_tile(az_gpu_t *gpu, unsigned slot, unsigned body_dw)
{
	az_vsc_packet(gpu, AZ_VSC_CP_REG_TEST, (1u<<18) | 1u | (slot<<20) | (1u<<25));
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_COND_REG_EXEC, 2);
	az_cmd_emit_dw(gpu, 1u<<28);
	az_cmd_emit_dw(gpu, body_dw);
}

/* LOAD/CLEAR and STORE run with visibility overridden. Only a populated
 * tile that actually runs the full draw IB may open a CP visibility stream. */
static inline void
az_vsc_select_draw_stream(az_gpu_t *gpu, unsigned slots, unsigned slot, uint64_t base)
{
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_ME, 0);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_MODE, 0);
	/* Restore pseudo-registers if a tile followed a command buffer wrap. */
	az_cmd_emit_pkt7(gpu, AZ_VSC_CP_PSEUDO_REG, 9);
	az_cmd_emit_dw(gpu, 8); az_cmd_emit_qw(gpu, base+AZ_VSC_DRAW);
	az_cmd_emit_dw(gpu, 9); az_cmd_emit_qw(gpu, base+AZ_VSC_SIZES);
	az_cmd_emit_dw(gpu, 10); az_cmd_emit_qw(gpu, base+AZ_VSC_PRIM);
	az_vsc_if_stream_tile(gpu, slot, 9u);
	az_cmd_emit_pkt7(gpu, 0x2eu /* CP_SET_BIN_DATA5_OFFSET */, 4);
	az_cmd_emit_dw(gpu, 1u | (slots << 16) | (slot << 22));
	az_cmd_emit_dw(gpu, 0); /* draw stream, pipe 0 */
	az_cmd_emit_dw(gpu, 0); /* recorded size, pipe 0 */
	az_cmd_emit_dw(gpu, 0); /* primitive stream, pipe 0 */
	az_vsc_packet(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 0);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_MODE, 0);
}

static inline void
az_vsc_restore(az_gpu_t *gpu)
{
	az_vsc_reg(gpu, AZ_REG_VFD_MODE_CNTL, 0);
	az_vsc_reg(gpu, AZ_REG_RB_BIN_CONTROL, 1u << 21);
	az_vsc_reg(gpu, AZ_REG_GRAS_BIN_CONTROL, 1u << 21);
	az_vsc_reg(gpu, AZ_REG_RB_BIN_CONTROL2, 0);
	az_vsc_reg(gpu, AZ_REG_RB_BLIT_CLEAR_MODE, 0);
	az_vsc_reg(gpu, AZ_REG_RB_UNKNOWN_8812, 0x3ffu);
	az_vsc_reg(gpu, AZ_REG_RB_CCU_CNTL2, 0xc0000000u);
	az_vsc_packet(gpu, AZ_PM4_SET_MARKER, AZ_PM4_SET_MARKER_MODE_RM6_DIRECT_RENDER);
	az_vsc_packet(gpu, AZ_PM4_CP_SET_VISIBILITY_OVERRIDE, 1);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0);
}

#endif
