/*
 * AdrenoZero-Metal M3-Beta A740 Compute PM4 发射器与公共绑定引擎 (az_pm4_a740_compute.c)
 *
 * 100% 洁净室 MIT 纯 C 实现，直接对接 az_ir3_compiler.h 的 az_compiled_shader_t，
 * 并与 az_pm4_a740_3d.c 共享 A740 静态寄存器安全初始化与 Stage 资源绑定 (UBO/SSBO/Tex/Samp/InlineSampler)。
 */
#include "../az_metal_compiler/az_ir3_compiler.h"
#include "../az_metal_compiler/az_pipeline_bridge.h"
#include "az_a740_3d_regs.h"
#include "az_pm4_hooks.h"
#include "az_mip_box_a740.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static az_selftest_compute_pso_fn g_st_cs_hook = NULL;
extern az_selftest_render_pso_fn g_az_st_gfx_hook;

void
az_pm4_set_selftest_pso_hooks(az_selftest_compute_pso_fn cs_fn,
    az_selftest_render_pso_fn gfx_fn)
{
	g_st_cs_hook = cs_fn;
	g_az_st_gfx_hook = gfx_fn;
}

/* ---- PSO 只读桥接契约（弱符号，由 @az-compiler/az_pipeline_bridge.c 或单测提供强实现） ---- */
__attribute__((weak)) bool
az_compute_pso_get_ir3(const az_compute_pso_t *pso,
    const az_compiled_shader_t **out_cs, const az_compute_pso_desc_t **out_desc)
{
	(void)pso;
	if (out_cs != NULL) *out_cs = NULL;
	if (out_desc != NULL) *out_desc = NULL;
	return false;
}

static inline void
az_query_compute_pso(const az_compute_pso_t *pso,
    const az_compiled_shader_t **out_cs, const az_compute_pso_desc_t **out_desc)
{
	if (__builtin_expect(g_st_cs_hook != NULL, 0)) {
		const void *cs_v = NULL;
		if (g_st_cs_hook(pso, &cs_v, out_desc)) {
			if (out_cs != NULL) *out_cs = (const az_compiled_shader_t *)cs_v;
			return;
		}
	}
	(void)az_compute_pso_get_ir3(pso, out_cs, out_desc);
}

static inline void
az_emit_reg(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(reg, 1u));
	az_cmd_emit_dw(gpu, val);
}

/* ---- A740 静态全局寄存器安全初始化（严格屏蔽内核 UCHE 接管寄存器） ---- */
int
az_pm4_ensure_gfx_static_init(az_batch_ctx_t *ctx)
{
	az_dev_t *dev = az_batch_dev(ctx);
	az_gpu_t *gpu = az_batch_gpu(ctx);
	if (dev == NULL || gpu == NULL) {
		return -EINVAL;
	}
	if (dev->gfx_static_inited) {
		return 0;
	}

	/* 严禁触碰内核 hakios.fuxi_adreno.c 接管的 0x0e01, 0x0e07..0x0e0e, 0x0e17, 0x0e19, 0x0e3a, 0x0e3c */
	static const struct {
		uint32_t reg;
		uint32_t val;
	} k_a740_static[] = {
		{ AZ_REG_RB_CCU_CNTL,         0x00000068u }, /* CONCURRENT_RESOLVE=2 | UNRESOLVE=3 (no fast_clear_dis) */
		{ AZ_REG_RB_CCU_CNTL2,        0xc0000000u },
		{ AZ_REG_RB_DBG_ECO_CNTL,     0x00000000u },
		{ AZ_REG_RB_UNKNOWN_8E01,     0x00000000u },
		{ AZ_REG_RB_UNKNOWN_8E06,     0x02080000u },
		{ AZ_REG_RB_UNKNOWN_8811,     0x00000010u },
		{ AZ_REG_SP_FLOAT_CNTL,       0x00000000u },
		{ AZ_REG_SP_DBG_ECO_CNTL,     0x10000000u },
		{ AZ_REG_SP_PERFCTR_ENABLE,   0x0000003fu },
		{ AZ_REG_TPL1_DBG_ECO_CNTL,   0x11100000u },
		{ AZ_REG_TPL1_DBG_ECO_CNTL1,  0x00040724u },
		{ AZ_REG_VPC_DBG_ECO_CNTL,    0x02000000u },
		{ AZ_REG_GRAS_DBG_ECO_CNTL,   0x00004800u },
		{ AZ_REG_SP_CHICKEN_BITS,     0x10001400u },
		{ AZ_REG_SP_UNKNOWN_B182,     0x00000000u },
		{ AZ_REG_SP_UNKNOWN_A9A8,     0x00000000u },
		{ AZ_REG_SP_MODE_CONTROL,     0x00000005u }, /* CONSTANT_DEMOTION_ENABLE | ISAMMODE_GL(2<<1), shared_consts=0 */
		{ AZ_REG_SP_GFX_USIZE,        0x00000000u },
		{ AZ_REG_VFD_ADD_OFFSET,      0x00000003u }, /* 硬件 VFD_MODE_CNTL (0xa009): VERTEX | INSTANCE */
		{ AZ_REG_VFD_MODE_CNTL,       0x00000000u }, /* 硬件 VFD_RENDER_MODE (0xa007): RENDERING_PASS */
		{ AZ_REG_PC_MODE_CNTL,        0x00001f1fu },
		{ AZ_REG_PC_DBG_ECO_CNTL,     0x00100000u },
		{ AZ_REG_PC_UNKNOWN_9E24,     0x21585600u },
		{ AZ_REG_VFD_UNKNOWN_A600,    0x00008000u },
		{ 0xae08u, 0x00400400u }, { 0xae09u, 0x00430800u }, { 0xae0au, 0x00000000u },
		{ 0xae06u, 0x00000000u }, { 0xae6au, 0x00000000u }, { 0xae6bu, 0x00000080u },
		{ 0xae6cu, 0x00000000u }, { 0xae73u, 0x00000000u }, { 0xab01u, 0x00000000u },
		{ 0xab02u, 0x00000000u }, { AZ_REG_SP_UNKNOWN_AB22, 0x00000000u }, { AZ_REG_SP_UNKNOWN_B310, 0x00000000u },
		{ 0x8120u, 0x09510840u }, { 0x8121u, 0x00000a62u },
		{ 0x8009u, 0x00000000u }, { 0x800au, 0x00000000u }, { 0x800bu, 0x00000000u },
		{ 0x800cu, 0x00000000u }, { 0x80a7u, 0x00000000u }, { 0x8008u, 0x00000000u },
		{ 0x8e79u, 0x00000000u }, { 0x8899u, 0x00000000u }, { 0x88f5u, 0x00000000u },
		{ AZ_REG_RB_A2D_DEST_BUFFER_ARRAY_PITCH, 0x00000000u },
		{ AZ_REG_VPC_ROTATION_CNTL,   0x00000000u },
		{ AZ_REG_VPC_SO_DISABLE,      0x00000001u },
		{ AZ_REG_TPL1_PS_SWIZZLE_CNTL, 0x00000000u },
		{ AZ_REG_GRAS_SC_SCREEN_SCISSOR_CNTL, 0x00000000u },
		{ AZ_REG_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0x00000000u },
		{ AZ_REG_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL, 0x00000000u },
		{ AZ_REG_VPC_LB_MODE_CNTL,    0x00000000u },
		{ AZ_REG_PC_CONTEXT_SWITCH_GFX_PREEMPT, 0x00000000u },
		{ AZ_REG_TPL1_MODE_CNTL,      0x000000a2u }, /* ISAMMODE_GL | CLAMP_ROUND_TRUNCATE | DESTDATATYPEOVERRIDE */
		{ AZ_REG_HLSQ_CONTROL_5_REG,  0x0000fcfcu },
		{ AZ_REG_RB_ALPHA_CONTROL,    0x00000000u },
		{ AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(0), 0x00000000u },
		{ AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(1), 0x3fe05ff4u },
		{ AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(2), 0x3fa0ebeeu },
		{ AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(3), 0x3f5193edu },
		{ AZ_REG_TPL1_BICUBIC_WEIGHTS_TABLE(4), 0x3f0243f0u },
		{ AZ_REG_PC_HS_BUFFER_SIZE,   0x00002000u },
		{ AZ_REG_PC_TF_BUFFER_SIZE,   0x00001000u },
		{ AZ_REG_SP_HS_CONFIG,        0x00000000u },
		{ AZ_REG_SP_HS_CONST_CONFIG,  0x00000000u },
		{ AZ_REG_SP_DS_CONFIG,        0x00000000u },
		{ AZ_REG_SP_DS_CONST_CONFIG,  0x00000000u },
		{ AZ_REG_SP_GS_CONFIG,        0x00000000u },
		{ AZ_REG_SP_GS_CONST_CONFIG,  0x00000000u },
		{ AZ_REG_SP_FS_CTRL_REG0,     0x00000000u },
		{ AZ_REG_RB_RENDER_CNTL,      0x00000000u },
		{ AZ_REG_GRAS_SU_RENDER_CNTL, 0x00000000u },
		{ AZ_REG_GRAS_SC_CNTL,        0x00000002u }, /* CCUSINGLECACHELINESIZE = 2 */
		{ AZ_REG_PC_TESS_CNTL,        0x00000000u },
		{ AZ_REG_PC_PS_CNTL,          0x00000000u },
		{ AZ_REG_GRAS_BIN_FOVEAT,     0x00000000u },
		{ AZ_REG_RB_BIN_FOVEAT,       0x00000000u },
		{ AZ_REG_TPL1_RAS_MSAA_CNTL,  0x00000000u },
		{ AZ_REG_TPL1_DEST_MSAA_CNTL, 0x00000004u }, /* 1x MSAA_DISABLE */
		{ AZ_REG_GRAS_SC_RAS_MSAA_CNTL,  0x00000000u },
		{ AZ_REG_GRAS_SC_DEST_MSAA_CNTL, 0x00000004u },
		{ AZ_REG_RB_RAS_MSAA_CNTL,    0x00000000u },
		{ AZ_REG_RB_DEST_MSAA_CNTL,   0x00000004u },
		{ AZ_REG_SP_CS_TEX_COUNT,     0x00000000u },
		{ AZ_REG_SP_CS_USIZE,         0x00000000u },
		{ AZ_REG_SP_VS_TEX_COUNT,     0x00000000u },
		{ AZ_REG_SP_FS_TEX_COUNT,     0x00000000u },
	};
	const uint32_t n = (uint32_t)(sizeof(k_a740_static) / sizeof(k_a740_static[0]));
	int rc = az_batch_reserve_dw(ctx, n * 2u + 40u);
	if (rc != 0) {
		return rc;
	}
	az_batch_end_r2d_if_active(ctx);
	/* 内核默认置 THREAD_CONTROL=BOTH，Compute/3D 启动前必须先切换为独占 BR + 禁用并发 Binning */
	az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
	az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);
	az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_COLOR);
	az_cmd_emit_event(gpu, AZ_EV_CCU_INVALIDATE_DEPTH);
	az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	for (uint32_t i = 0; i < n; i++) {
		az_emit_reg(gpu, k_a740_static[i].reg, k_a740_static[i].val);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_DRAW_STATE, 3u);
	az_cmd_emit_dw(gpu, AZ_CP_DRAW_STATE_DISABLE_ALL_GROUPS);
	az_cmd_emit_qw(gpu, 0ULL);
	for (uint32_t atype = 0u; atype < 3u; atype++) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_CP_SET_AMBLE, 3u);
		az_cmd_emit_qw(gpu, 0ULL);
		az_cmd_emit_dw(gpu, (atype & 0x3u) << 20);
	}
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	dev->gfx_static_inited = true;
	return 0;
}

/* ---- 通用 Stage 资源描述符发射 (UBO / SSBO-IBO / Texture / Sampler / InlineSampler / setBytes) ---- */

static void
az_emit_load_state6_indirect(az_gpu_t *gpu, uint32_t pkt_op, uint32_t dst_off,
    uint32_t state_type, uint32_t state_block, uint32_t num_units, uint64_t src_iova)
{
	az_cmd_emit_pkt7(gpu, pkt_op, 3u);
	az_cmd_emit_dw(gpu, az_hw_load_state6_0(dst_off, state_type, AZ_SS6_INDIRECT, state_block, num_units));
	az_cmd_emit_qw(gpu, src_iova);
}

static void
az_emit_load_state6_direct(az_gpu_t *gpu, uint32_t pkt_op, uint32_t dst_off,
    uint32_t state_type, uint32_t state_block, uint32_t num_units,
    const uint32_t *dwords, uint32_t dw_count)
{
	az_cmd_emit_pkt7(gpu, pkt_op, 3u + dw_count);
	az_cmd_emit_dw(gpu, az_hw_load_state6_0(dst_off, state_type, AZ_SS6_DIRECT, state_block, num_units));
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_dwords(gpu, dwords, dw_count);
}

static float
az_f16_to_f32(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
	uint32_t exp = (h >> 10) & 0x1fu;
	uint32_t mant = h & 0x3ffu;
	uint32_t f;
	if (exp == 0u) {
		f = (mant == 0u) ? sign : sign;
	} else if (exp == 31u) {
		f = sign | 0x7f800000u | (mant << 13);
	} else {
		f = sign | ((exp + 112u) << 23) | (mant << 13);
	}
	float out = 0.0f;
	memcpy(&out, &f, 4);
	return out;
}

static uint32_t
az_map_compiler_samp_addr(az_sampler_address_t a)
{
	switch (a) {
	case AZ_SAMP_CLAMP_TO_EDGE:   return 0u; /* MTLSamplerAddressModeClampToEdge */
	case AZ_SAMP_REPEAT:          return 2u; /* Repeat */
	case AZ_SAMP_MIRRORED_REPEAT: return 3u; /* MirrorRepeat */
	case AZ_SAMP_CLAMP_TO_ZERO:   return 4u; /* ClampToZero */
	case AZ_SAMP_CLAMP_TO_BORDER: return 5u; /* ClampToBorderColor */
	default:                      return 0u;
	}
}

static bool
az_slot_buf_is_writable(az_bind_stage_t stage, const az_compiled_shader_t *sh, uint32_t slot)
{
	if (sh == NULL) {
		return (stage == AZ_BIND_STAGE_COMPUTE);
	}
	bool has_dev = false;
	for (uint32_t i = 0u; i < sh->num_resources; i++) {
		const az_resource_binding_t *r = &sh->resources[i];
		if (r->index == slot && r->kind == AZ_RES_DEVICE_BUFFER) {
			has_dev = true;
			if (r->write) {
				return true;
			}
		}
	}
	if (has_dev) {
		return false;
	}
	/* Compute 未声明详表但有 num_uavs>0 时对未识别槽保守标 WRITE；3D 阶段仅有 UBO/VBO 一律只读 */
	return (stage == AZ_BIND_STAGE_COMPUTE && sh->num_uavs > 0u && sh->num_resources == 0u);
}

/* Fixed vertex fetch registers its own streams. Shader descriptors consume
 * the reflected buffer slots. Keep full residency for indirect bindings,
 * legacy/incomplete reflection, and compute. */
static uint32_t
az_stage_buffer_mask(az_bind_stage_t stage, const az_compiled_shader_t *sh, uint32_t *inline_read_only)
{
	_Static_assert(AZ_MAX_BUFFER_SLOTS > 0 && AZ_MAX_BUFFER_SLOTS <= 32, "buffer mask width");
	const uint32_t all = UINT32_MAX >> (32u - AZ_MAX_BUFFER_SLOTS);
	*inline_read_only = 0u;
	if (stage == AZ_BIND_STAGE_COMPUTE || !sh || !sh->num_resources ||
	    sh->num_resources >= AZ_IR3_MAX_RESOURCES) return all;

	uint32_t slots = 0u, writes = 0u;
	for (uint32_t i = 0; i < sh->num_resources; ++i) {
		const az_resource_binding_t *r = &sh->resources[i];
		if (r->argbuf_set != UINT32_MAX) return all;
		if (r->kind == AZ_RES_CONSTANT_BUFFER || r->kind == AZ_RES_DEVICE_BUFFER) {
			if (r->index >= AZ_MAX_BUFFER_SLOTS) return all;
			slots |= 1u << r->index;
			if (r->write) writes |= 1u << r->index;
		}
	}
	const uint32_t declared = slots;
	for (uint32_t i = 0; i < sh->num_ubo_ranges; ++i) {
		const az_ubo_push_range_t *r = &sh->ubo_ranges[i];
		if (r->bindless) return all;
		if (r->block < AZ_MAX_BUFFER_SLOTS) slots |= 1u << r->block;
	}
	if (!sh->writes_memory) *inline_read_only = declared & ~writes;
	return slots;
}

static int
az_collect_stage_buffers(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_compiled_shader_t *sh, const az_stage_bindings_t *bindings, uint32_t slots, uint32_t inline_read_only,
    uint64_t slot_iova[AZ_MAX_BUFFER_SLOTS], uint64_t slot_len[AZ_MAX_BUFFER_SLOTS])
{
	memset(slot_iova, 0, sizeof(uint64_t) * AZ_MAX_BUFFER_SLOTS);
	memset(slot_len, 0, sizeof(uint64_t) * AZ_MAX_BUFFER_SLOTS);
	if (bindings == NULL) {
		return 0;
	}
	while (slots != 0u) {
		uint32_t s = (uint32_t)__builtin_ctz(slots);
		slots &= slots - 1u;
		const az_slot_buf_t *sb = &bindings->bufs[s];
		if (sb->kind == AZ_BIND_BUFFER && sb->ptr != NULL) {
			az_buf_t *b = (az_buf_t *)sb->ptr;
			int rc = az_batch_add_bo_rw(ctx, b->bo.handle, az_slot_buf_is_writable(stage, sh, s));
			if (rc != 0) return rc;
			az_batch_touch_buf(ctx, b);
			slot_iova[s] = b->bo.iova + sb->offset;
			slot_len[s] = (b->length > sb->offset) ? (b->length - sb->offset) : 0ULL;
		} else if (sb->kind == AZ_BIND_INLINE_BYTES && sb->ptr != NULL && sb->length > 0u) {
			int rc = az_batch_upload_inline(ctx, sb->ptr, sb->length,
			    (inline_read_only & (1u << s)) != 0u, &slot_iova[s]);
			if (rc != 0) return rc;
			slot_len[s] = sb->length < 64u ? 64u : sb->length;
		}
	}
	return 0;
}

/* 确保 UBO / 常量推入满足 A740 64B 对齐且尾部不少于 need_bytes，防止 HostBuffer 子分配错读或越界 */
static int
az_ensure_aligned_ubo_src(az_batch_ctx_t *ctx, const az_stage_bindings_t *bindings,
    uint32_t slot, uint64_t raw_iova, uint64_t raw_len, uint32_t need_bytes,
    uint64_t *out_iova, uint64_t *out_len)
{
	*out_iova = raw_iova;
	*out_len = raw_len;
	if (raw_len == 0ULL) {
		return 0;
	}
	const uint32_t req = (need_bytes > 0u) ? ((need_bytes + 63u) & ~63u) : 64u;
	if ((raw_iova & 63ULL) == 0ULL && raw_len >= (uint64_t)req) {
		return 0;
	}
	const az_slot_buf_t *sb = &bindings->bufs[slot];
	if (sb->kind == AZ_BIND_BUFFER && sb->ptr != NULL) {
		const az_buf_t *b = (const az_buf_t *)sb->ptr;
		if (b->bo.cpu_ptr != NULL && b->length > sb->offset) {
			const uint64_t avail = b->length - sb->offset;
			const uint32_t copy_bytes = (avail < (uint64_t)req) ? (uint32_t)avail : req;
			uint8_t stack_buf[1024];
			uint8_t *tmp = (req <= sizeof(stack_buf)) ? stack_buf : (uint8_t *)calloc(1u, req);
			if (tmp == NULL) {
				return -ENOMEM;
			}
			memset(tmp, 0, req);
			memcpy(tmp, (const uint8_t *)b->bo.cpu_ptr + sb->offset, copy_bytes);
			uint64_t up_iova = 0ULL;
			int rc = az_batch_upload_bytes(ctx, tmp, req, 64u, &up_iova);
			if (tmp != stack_buf) {
				free(tmp);
			}
			if (rc != 0) {
				return rc;
			}
			*out_iova = up_iova;
			*out_len = req;
		}
	}
	return 0;
}

static int
az_fill_stage_uavs(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_stage_bindings_t *bindings, const az_compiled_shader_t *sh,
    const uint64_t slot_iova[AZ_MAX_BUFFER_SLOTS], const uint64_t slot_len[AZ_MAX_BUFFER_SLOTS],
    uint32_t uav_desc[64u * 16u], uint32_t *io_uav_cnt)
{
	if (sh == NULL || bindings == NULL) {
		return 0;
	}
	const uint32_t ibo_base = (stage == AZ_BIND_STAGE_FRAGMENT) ? sh->fs_ibo_base : 0u;
	uint32_t uav_cnt = *io_uav_cnt;

	for (uint32_t i = 0; i < sh->num_resources; i++) {
		const az_resource_binding_t *res = &sh->resources[i];
		const uint32_t slot = res->index;
		if (res->kind == AZ_RES_DEVICE_BUFFER && slot < AZ_MAX_BUFFER_SLOTS) {
			const uint32_t uav_idx = (stage == AZ_BIND_STAGE_COMPUTE) ? slot : (ibo_base + slot);
			if (uav_idx < 64u) {
				if (slot_len[slot] > 0ULL) {
					az_a740_pack_buf_desc(&uav_desc[uav_idx * 16u], AZ_MTL_FMT_R32_UINT,
					    slot_iova[slot], slot_len[slot]);
				}
				if (uav_idx + 1u > uav_cnt) uav_cnt = uav_idx + 1u;
			}
		} else if (res->kind == AZ_RES_IMAGE && slot < AZ_MAX_TEXTURE_SLOTS) {
			/* 编译器 sh->num_ssbos 在 FS 已包含 fs_ibo_base，不再重复叠加 ibo_base */
			const uint32_t img_slot = sh->num_ssbos + slot;
			if (img_slot < 64u) {
				az_tex_t *t = bindings->texs[slot];
				if (t != NULL) {
					if (t->is_memoryless) {
						int brc = az_tex_ensure_backing_bo(t);
						if (brc != 0) return brc;
					}
					int rc = az_batch_add_bo(ctx, t->bo_handle);
					if (rc != 0) return rc;
					az_batch_touch_tex(ctx, t);
					if (res->write && t->upright)
						az_batch_mark_rotated_image_store(ctx, t);
					memcpy(&uav_desc[img_slot * 16u], t->hw_desc, sizeof(uint32_t) * 16u);
				} else {
					memset(&uav_desc[img_slot * 16u], 0, sizeof(uint32_t) * 16u);
				}
				if (img_slot + 1u > uav_cnt) uav_cnt = img_slot + 1u;
			}
		}
	}
	*io_uav_cnt = uav_cnt;
	return 0;
}

static bool
az_shader_may_have_uavs(const az_compiled_shader_t *sh)
{
	if (sh == NULL) return false;
	if (sh->num_uavs > 0u) return true;
	for (uint32_t i = 0u; i < sh->num_resources; i++) {
		const az_resource_binding_t *r = &sh->resources[i];
		if (r->kind == AZ_RES_IMAGE || r->kind == AZ_RES_DEVICE_BUFFER) {
			return true;
		}
	}
	return false;
}

/* Stage binding and the shared graphics table describe the same read-only
 * bytes. Keep mutable inline UAV storage separate from stage constants. */
static int
az_fill_gfx_stage_uavs(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_stage_bindings_t *bindings, const az_compiled_shader_t *sh,
    const az_stage_buffers_t *prepared, uint32_t *descs, uint32_t *count)
{
	if (sh == NULL || bindings == NULL) return 0;
	bool needs_buffers = false;
	bool reusable = prepared != NULL && prepared->seq == az_batch_get_flush_seq(ctx);
	for (uint32_t i = 0; i < sh->num_resources; ++i) {
		const az_resource_binding_t *res = &sh->resources[i];
		if (res->kind != AZ_RES_DEVICE_BUFFER || res->index >= AZ_MAX_BUFFER_SLOTS) continue;
		needs_buffers = true;
		if (res->write && bindings->bufs[res->index].kind == AZ_BIND_INLINE_BYTES)
			reusable = false;
	}
	az_stage_buffers_t fallback;
	if (needs_buffers && !reusable) {
		uint32_t inline_read_only;
		uint32_t slots = az_stage_buffer_mask(stage, sh, &inline_read_only);
		int rc = az_collect_stage_buffers(ctx, stage, sh, bindings, slots, inline_read_only,
		    fallback.iova, fallback.length);
		if (rc != 0) return rc;
		prepared = &fallback;
	}
	return az_fill_stage_uavs(ctx, stage, bindings, sh, prepared ? prepared->iova : NULL,
	    prepared ? prepared->length : NULL, descs, count);
}

int
az_pm4_emit_gfx_uavs(az_batch_ctx_t *ctx,
    const az_stage_bindings_t *vs_bind, const void *vs_shader, const az_stage_buffers_t *vs_buffers,
    const az_stage_bindings_t *fs_bind, const void *fs_shader, const az_stage_buffers_t *fs_buffers)
{
	az_gpu_t *gpu = az_batch_gpu(ctx);
	if (gpu == NULL) return 0;
	const az_compiled_shader_t *vs = (const az_compiled_shader_t *)vs_shader;
	const az_compiled_shader_t *fs = (const az_compiled_shader_t *)fs_shader;

	if (!az_shader_may_have_uavs(vs) && !az_shader_may_have_uavs(fs)) {
		int rc = az_batch_reserve_dw(ctx, 4u);
		if (rc != 0) return rc;
		az_emit_reg(gpu, AZ_REG_SP_GFX_USIZE, 0u);
		return 0;
	}

	uint32_t *uav_desc = NULL;
	az_batch_get_scratch_descs(ctx, &uav_desc, NULL, NULL);
	memset(uav_desc, 0, sizeof(uint32_t) * 64u * 16u);
	uint32_t uav_cnt = 0u;

	int rc = az_fill_gfx_stage_uavs(ctx, AZ_BIND_STAGE_VERTEX, vs_bind, vs, vs_buffers, uav_desc, &uav_cnt);
	if (rc != 0) return rc;
	rc = az_fill_gfx_stage_uavs(ctx, AZ_BIND_STAGE_FRAGMENT, fs_bind, fs, fs_buffers, uav_desc, &uav_cnt);
	if (rc != 0) return rc;
	if (uav_cnt > 0u) {
		if (uav_cnt > 64u) uav_cnt = 64u;
		uint64_t uav_iova = 0ULL;
		int rc = az_batch_upload_bytes(ctx, uav_desc, uav_cnt * 64u, 64u, &uav_iova);
		if (rc != 0) return rc;
		rc = az_batch_reserve_dw(ctx, 14u);
		if (rc != 0) return rc;
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_GFX_UAV_BASE, 2u));
		az_cmd_emit_qw(gpu, uav_iova);
		az_emit_reg(gpu, AZ_REG_SP_GFX_USIZE, uav_cnt & 0x7fu);
		az_emit_load_state6_indirect(gpu, AZ_PM4_LOAD_STATE6, 0u, AZ_ST6_SHADER, AZ_SB6_IBO,
		    uav_cnt, uav_iova);
	} else {
		int rc = az_batch_reserve_dw(ctx, 4u);
		if (rc != 0) return rc;
		az_emit_reg(gpu, AZ_REG_SP_GFX_USIZE, 0u);
	}
	return 0;
}

int
az_pm4_emit_stage_bindings_ex(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_stage_bindings_t *bindings, const void *compiled_shader_ptr,
    const az_fb_read_ctx_t *fb_ctx, az_fs_table_cache_t *cache, az_stage_buffers_t *buffers)
{
	const az_compiled_shader_t *sh = (const az_compiled_shader_t *)compiled_shader_ptr;
	az_gpu_t *gpu = az_batch_gpu(ctx);
	if (sh == NULL || bindings == NULL || gpu == NULL) {
		return 0;
	}

	uint32_t pkt_op = AZ_PM4_LOAD_STATE6_FRAG;
	uint32_t sb_shader = AZ_SB6_CS_SHADER;
	uint32_t sb_tex = AZ_SB6_CS_TEX;

	if (stage == AZ_BIND_STAGE_VERTEX) {
		pkt_op = AZ_PM4_LOAD_STATE6_GEOM;
		sb_shader = AZ_SB6_VS_SHADER;
		sb_tex = AZ_SB6_VS_TEX;
	} else if (stage == AZ_BIND_STAGE_FRAGMENT) {
		pkt_op = AZ_PM4_LOAD_STATE6_FRAG;
		sb_shader = AZ_SB6_FS_SHADER;
		sb_tex = AZ_SB6_FS_TEX;
	}

	/* 预缓存常驻缓冲（支持从 AZ_BIND_INLINE_BYTES 自动提升至 Upload Ring） */
	uint64_t *slot_iova = buffers->iova;
	uint64_t *slot_len = buffers->length;
	buffers->seq = az_batch_get_flush_seq(ctx);
	uint32_t inline_read_only;
	buffers->slot_mask = az_stage_buffer_mask(stage, sh, &inline_read_only);
	int rc = az_collect_stage_buffers(ctx, stage, sh, bindings, buffers->slot_mask, inline_read_only, slot_iova, slot_len);
	if (rc != 0) return rc;

	uint32_t uav_cnt = (stage == AZ_BIND_STAGE_COMPUTE) ? sh->num_uavs : 0u;
	uint32_t tex_cnt = sh->num_tex_slots;
	uint32_t samp_cnt = sh->num_samp;
	uint32_t uav_cap = (uav_cnt < 64u) ? uav_cnt : 64u;
	uint32_t tex_cap = (tex_cnt < AZ_MAX_TEXTURE_SLOTS) ? tex_cnt : AZ_MAX_TEXTURE_SLOTS;
	uint32_t samp_cap = (samp_cnt < AZ_MAX_SAMPLER_SLOTS) ? samp_cnt : AZ_MAX_SAMPLER_SLOTS;
	for (uint32_t i = 0; i < sh->num_resources; i++) {
		const az_resource_binding_t *res = &sh->resources[i];
		if ((res->kind == AZ_RES_IMAGE || res->kind == AZ_RES_DEVICE_BUFFER) &&
		    stage == AZ_BIND_STAGE_COMPUTE) {
			uav_cap = 64u;
		} else if (res->kind == AZ_RES_TEXTURE && res->index < AZ_MAX_TEXTURE_SLOTS && res->index + 1u > tex_cap) {
			tex_cap = res->index + 1u;
		} else if (res->kind == AZ_RES_SAMPLER && res->index < AZ_MAX_SAMPLER_SLOTS && res->index + 1u > samp_cap) {
			samp_cap = res->index + 1u;
		}
	}
	for (uint32_t s = 0u; s < AZ_IR3_MAX_TEX_SLOTS && s < AZ_MAX_TEXTURE_SLOTS; s++) {
		if ((sh->tex_slots[s].kind == AZ_TEX_SLOT_SAMPLED || sh->tex_slots[s].fb_target > 0u) &&
		    s + 1u > tex_cap) {
			tex_cap = s + 1u;
		}
	}

	uint32_t *uav_desc = NULL, *tex_desc = NULL, *samp_desc = NULL;
	az_batch_get_scratch_descs(ctx, &uav_desc, &tex_desc, &samp_desc);
	if (uav_cap > 0u) memset(uav_desc, 0, (size_t)uav_cap * 64u);
	if (tex_cap > 0u) memset(tex_desc, 0, (size_t)tex_cap * 64u);
	if (samp_cap > 0u) memset(samp_desc, 0, (size_t)samp_cap * 16u);
	uint32_t emitted_samp_mask = 0u;
	bool emitted_tex[AZ_IR3_MAX_TEX_SLOTS];
	memset(emitted_tex, 0, sizeof(emitted_tex));

	if (stage == AZ_BIND_STAGE_COMPUTE) {
		rc = az_fill_stage_uavs(ctx, stage, bindings, sh, slot_iova, slot_len, uav_desc, &uav_cnt);
		if (rc != 0) return rc;
	}

	for (uint32_t i = 0; i < sh->num_resources; i++) {
		const az_resource_binding_t *res = &sh->resources[i];
		const uint32_t slot = res->index;

		if (res->kind == AZ_RES_CONSTANT_BUFFER && slot < AZ_MAX_BUFFER_SLOTS) {
			if (slot_len[slot] == 0ULL) continue;
			uint32_t need_bytes = res->size_bytes;
			for (uint32_t r = 0u; r < sh->num_ubo_ranges; r++) {
				const az_ubo_push_range_t *ur = &sh->ubo_ranges[r];
				if (ur->block == slot && ur->size_dwords > 0u) {
					uint32_t end_b = (ur->src_offset_dwords + ur->size_dwords) * 4u;
					if (end_b > need_bytes) need_bytes = end_b;
				}
			}
			uint64_t eff_iova = 0ULL, eff_len = 0ULL;
			rc = az_ensure_aligned_ubo_src(ctx, bindings, slot, slot_iova[slot], slot_len[slot],
			    need_bytes, &eff_iova, &eff_len);
			if (rc != 0) return rc;

			uint32_t ubo_dw[2];
			uint32_t sz = (res->size_bytes > 0u && res->size_bytes < eff_len)
			    ? res->size_bytes : (uint32_t)eff_len;
			az_a740_pack_ubo_desc(ubo_dw, eff_iova, sz);
			rc = az_batch_reserve_dw(ctx, 8u);
			if (rc != 0) return rc;
			az_emit_load_state6_direct(gpu, pkt_op, slot, AZ_ST6_UBO, sb_shader, 1u, ubo_dw, 2u);

			/* 若编译器未启用 preamble 推常量（或存在 ubo_ranges），同时推送 CONSTANTS 寄存器区 */
			if (!sh->load_consts_via_preamble) {
				for (uint32_t r = 0; r < sh->num_ubo_ranges; r++) {
					const az_ubo_push_range_t *ur = &sh->ubo_ranges[r];
					if (ur->block == slot && ur->size_dwords > 0u) {
						uint32_t unit_v4 = (ur->size_dwords + 3u) >> 2;
						rc = az_batch_reserve_dw(ctx, 6u);
						if (rc != 0) return rc;
						az_emit_load_state6_indirect(gpu, pkt_op, ur->dst_offset_vec4,
						    AZ_ST6_CONSTANTS, sb_shader, unit_v4,
						    eff_iova + (uint64_t)ur->src_offset_dwords * 4ULL);
					}
				}
			}
		} else if (res->kind == AZ_RES_DEVICE_BUFFER && slot < AZ_MAX_BUFFER_SLOTS) {
			/* 部分 Metal 编译器把只读 small device buffer 映射为 UBO 读取 */
			if (!res->write && slot_len[slot] > 0ULL) {
				uint64_t eff_iova = 0ULL, eff_len = 0ULL;
				const uint64_t dev_req = (res->size_bytes > 0u) ? (uint64_t)res->size_bytes
				    : ((slot_len[slot] < 65536ULL) ? slot_len[slot] : 65536ULL);
				rc = az_ensure_aligned_ubo_src(ctx, bindings, slot, slot_iova[slot], slot_len[slot],
				    dev_req, &eff_iova, &eff_len);
				if (rc != 0) return rc;
				uint32_t ubo_dw[2];
				az_a740_pack_ubo_desc(ubo_dw, eff_iova, eff_len);
				rc = az_batch_reserve_dw(ctx, 8u);
				if (rc != 0) return rc;
				az_emit_load_state6_direct(gpu, pkt_op, slot, AZ_ST6_UBO, sb_shader, 1u, ubo_dw, 2u);
			}
		} else if (res->kind == AZ_RES_TEXTURE && slot < AZ_MAX_TEXTURE_SLOTS) {
			az_tex_t *t = bindings->texs[slot];
			if (t != NULL) {
				if (t->is_memoryless) {
					rc = az_tex_ensure_backing_bo(t);
					if (rc != 0) return rc;
				}
				rc = az_batch_add_bo_rw(ctx, t->bo_handle, false);
				if (rc != 0) return rc;
				az_batch_touch_tex(ctx, t);
				memcpy(&tex_desc[slot * 16u], t->hw_desc, 64u);
			} else {
				memset(&tex_desc[slot * 16u], 0, 64u);
			}
			if (slot < AZ_IR3_MAX_TEX_SLOTS) emitted_tex[slot] = true;
			if (slot + 1u > tex_cnt) tex_cnt = slot + 1u;
		} else if (res->kind == AZ_RES_SAMPLER && slot < AZ_MAX_SAMPLER_SLOTS) {
			uint32_t sdw[4];
			const az_slot_samp_t *ss = &bindings->samps[slot];
			if (res->inline_sampler) {
				az_samp_desc_t sd;
				memset(&sd, 0, sizeof(sd));
				sd.s_address = az_map_compiler_samp_addr(res->sampler.address[0]);
				sd.t_address = az_map_compiler_samp_addr(res->sampler.address[1]);
				sd.r_address = az_map_compiler_samp_addr(res->sampler.address[2]);
				sd.min_filter = (res->sampler.min_filter != AZ_SAMP_FILTER_NEAREST) ? 1u : 0u;
				sd.mag_filter = (res->sampler.mag_filter != AZ_SAMP_FILTER_NEAREST) ? 1u : 0u;
				sd.mip_filter = (uint32_t)res->sampler.mip_filter;
				sd.normalized_coords = res->sampler.pixel_coord ? 0u : 1u;
				sd.compare_function = res->sampler.compare_func;
				sd.max_anisotropy = res->sampler.max_anisotropy;
				sd.border_color = res->sampler.border_color;
				sd.lod_min_clamp = az_f16_to_f32(res->sampler.lod_min_f16);
				sd.lod_max_clamp = az_f16_to_f32(res->sampler.lod_max_f16);
				if (sd.lod_max_clamp <= 0.0f) sd.lod_max_clamp = 15.0f;
				az_a740_pack_samp_desc(sdw, &sd, 0.0f, 0.0f, false);
			} else if (ss->samp != NULL) {
				/* r698: 仅当编码器显式传 lodMinClamp/lodMaxClamp (>=0) 时覆写；否则 (-1,-1) 严格保留 MTLSamplerDescriptor 自身 LOD 钳位 */
				const bool has_lod_override = (ss->lod_min >= 0.0f && ss->lod_max >= 0.0f);
				az_a740_pack_samp_desc(sdw, &ss->samp->desc, ss->lod_min, ss->lod_max, has_lod_override);
			} else {
				az_samp_desc_t def_sd;
				memset(&def_sd, 0, sizeof(def_sd));
				def_sd.normalized_coords = 1u;
				def_sd.lod_max_clamp = 15.0f;
				az_a740_pack_samp_desc(sdw, &def_sd, 0.0f, 0.0f, false);
			}
			memcpy(&samp_desc[slot * 4u], sdw, sizeof(sdw));
			emitted_samp_mask |= (1u << slot);
			if (slot + 1u > samp_cnt) samp_cnt = slot + 1u;
		}
	}

	/* 补齐仅列于 sh->tex_slots[]、未入 sh->resources[] 的内部采样槽（如 fb_read / isam.1d） */
	for (uint32_t s = 0u; s < AZ_IR3_MAX_TEX_SLOTS && s < AZ_MAX_TEXTURE_SLOTS; s++) {
		if (emitted_tex[s]) continue;
		if (sh->tex_slots[s].kind != AZ_TEX_SLOT_SAMPLED && sh->tex_slots[s].fb_target == 0u) continue;
		if (stage == AZ_BIND_STAGE_FRAGMENT && fb_ctx != NULL && sh->tex_slots[s].fb_target > 0u) {
			/* 交由下方权威 framebuffer_fetch 描述符打包器按 GMEM TILE6_2 或 Sysmem 单层重写 */
			if (s + 1u > tex_cnt) tex_cnt = s + 1u;
			continue;
		}
		az_tex_t *t = bindings->texs[s];
		if (t != NULL) {
			if (t->is_memoryless) {
				rc = az_tex_ensure_backing_bo(t);
				if (rc != 0) return rc;
			}
			rc = az_batch_add_bo_rw(ctx, t->bo_handle, false);
			if (rc != 0) return rc;
			az_batch_touch_tex(ctx, t);
			memcpy(&tex_desc[s * 16u], t->hw_desc, 64u);
		} else {
			memset(&tex_desc[s * 16u], 0, 64u);
		}
		if (s + 1u > tex_cnt) tex_cnt = s + 1u;
	}

	/* 权威重写 Fragment framebuffer_fetch (fb_read) 采样槽：GMEM 走片上 TILE6_2，Sysmem 走精确 level/slice 单层 2D */
	if (stage == AZ_BIND_STAGE_FRAGMENT && fb_ctx != NULL && fb_ctx->rp != NULL &&
	    (sh->fb_read || sh->fbfetch_targets_mask != 0u)) {
		const az_cmd_begin_render_pass_t *rp = fb_ctx->rp;
		for (uint32_t s = 0u; s < AZ_IR3_MAX_TEX_SLOTS && s < AZ_MAX_TEXTURE_SLOTS; s++) {
			if (sh->tex_slots[s].fb_target == 0u) continue;
			const uint32_t cidx = (uint32_t)(sh->tex_slots[s].fb_target - 1u);
			if (cidx >= AZ_MAX_COLOR_ATTACHMENTS || (rp->color_mask & (1u << cidx)) == 0u ||
			    rp->colors[cidx].tex == NULL) {
				memset(&tex_desc[s * 16u], 0, 64u);
				if (s + 1u > tex_cnt) tex_cnt = s + 1u;
				continue;
			}
			const az_pass_attachment_t *att = &rp->colors[cidx];
			az_tex_t *t = att->tex;
			if (fb_ctx->is_gmem) {
				uint32_t samples = (rp->sample_count > 1u) ? rp->sample_count : 1u;
				if (t->desc.sample_count > samples) samples = t->desc.sample_count;
				const uint64_t gmem_addr = fb_ctx->gmem_base + (uint64_t)fb_ctx->color_gmem_off[cidx];
				az_a740_pack_gmem_fb_read_desc(&tex_desc[s * 16u], &t->layout.fmt,
				    fb_ctx->fb_w, fb_ctx->fb_h, fb_ctx->tile_w, samples, gmem_addr);
			} else {
				if (t->is_memoryless) {
					rc = az_tex_ensure_backing_bo(t);
					if (rc != 0) return rc;
				}
				rc = az_batch_add_bo_rw(ctx, t->bo_handle, false);
				if (rc != 0) return rc;
				az_batch_touch_tex(ctx, t);
				az_a740_pack_sysmem_fb_read_desc(&tex_desc[s * 16u], &t->desc, &t->layout,
				    t->iova, att->level, att->slice + att->depth_plane);
			}
			if (s + 1u > tex_cnt) tex_cnt = s + 1u;
		}
	}

	/* 对 SPIR-V combined sampler 等仅列 texture、未单独列 AZ_RES_SAMPLER 的槽位补全采样器描述符 */
	const uint32_t samp_limit = (samp_cnt < AZ_MAX_SAMPLER_SLOTS) ? samp_cnt : AZ_MAX_SAMPLER_SLOTS;
	for (uint32_t s = 0u; s < samp_limit; s++) {
		if ((emitted_samp_mask & (1u << s)) != 0u) continue;
		const az_slot_samp_t *ss = &bindings->samps[s];
		if (ss->samp != NULL) {
			const bool has_lod_override = (ss->lod_min >= 0.0f && ss->lod_max >= 0.0f);
			az_a740_pack_samp_desc(&samp_desc[s * 4u], &ss->samp->desc, ss->lod_min, ss->lod_max, has_lod_override);
		} else {
			az_samp_desc_t def_sd;
			memset(&def_sd, 0, sizeof(def_sd));
			def_sd.normalized_coords = 1u;
			def_sd.lod_max_clamp = 15.0f;
			az_a740_pack_samp_desc(&samp_desc[s * 4u], &def_sd, 0.0f, 0.0f, false);
		}
	}

	/* A740 Bindful UAV/IBO 连续基址表（3D 路径由 az_pm4_emit_gfx_uavs 联合 VS+FS 发射，Compute 独立发射） */
	if (stage == AZ_BIND_STAGE_COMPUTE) {
		if (uav_cnt > 0u) {
			if (uav_cnt > 64u) uav_cnt = 64u;
			uint64_t uav_iova = 0ULL;
			rc = az_batch_upload_bytes(ctx, uav_desc, uav_cnt * 64u, 64u, &uav_iova);
			if (rc != 0) return rc;
			rc = az_batch_reserve_dw(ctx, 14u);
			if (rc != 0) return rc;
			az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_CS_UAV_BASE, 2u));
			az_cmd_emit_qw(gpu, uav_iova);
			az_emit_reg(gpu, AZ_REG_SP_CS_USIZE, uav_cnt & 0x7fu);
			az_emit_load_state6_indirect(gpu, AZ_PM4_LOAD_STATE6_FRAG, 0u, AZ_ST6_IBO, AZ_SB6_CS_SHADER,
			    uav_cnt, uav_iova);
		} else {
			rc = az_batch_reserve_dw(ctx, 4u);
			if (rc != 0) return rc;
			az_emit_reg(gpu, AZ_REG_SP_CS_USIZE, 0u);
		}
	}

	/* A740 Bindful Texture 连续基址表 + TEXMEMOBJ_BASE + TEX_COUNT + 单条 LOAD_STATE6 */
	if (tex_cnt > AZ_MAX_TEXTURE_SLOTS) tex_cnt = AZ_MAX_TEXTURE_SLOTS;
	const uint32_t tex_bytes = tex_cnt * 64u, samp_bytes = samp_limit * 16u;
	const bool keep_tex = cache && tex_bytes && tex_bytes <= sizeof(cache->tex);
	if (cache && !keep_tex) cache->tex_count = 0u;
	if (tex_cnt && !(keep_tex && cache->tex_count == tex_cnt &&
	    cache->tex_seq == az_batch_get_flush_seq(ctx) && !memcmp(cache->tex, tex_desc, tex_bytes))) {
		uint64_t tex_iova = 0ULL;
		int rc = az_batch_upload_bytes(ctx, tex_desc, tex_cnt * 64u, 64u, &tex_iova);
		if (rc != 0) return rc;
		rc = az_batch_reserve_dw(ctx, 12u);
		if (rc != 0) return rc;
		const uint32_t tbase_reg = (stage == AZ_BIND_STAGE_COMPUTE) ? AZ_REG_SP_CS_TEXMEMOBJ_BASE :
		    (stage == AZ_BIND_STAGE_VERTEX ? AZ_REG_SP_VS_TEXMEMOBJ_BASE : AZ_REG_SP_PS_TEXMEMOBJ_BASE);
		const uint32_t tcnt_reg = (stage == AZ_BIND_STAGE_COMPUTE) ? AZ_REG_SP_CS_TEX_COUNT :
		    (stage == AZ_BIND_STAGE_VERTEX ? AZ_REG_SP_VS_TEX_COUNT : AZ_REG_SP_FS_TEX_COUNT);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(tbase_reg, 2u));
		az_cmd_emit_qw(gpu, tex_iova);
		az_emit_reg(gpu, tcnt_reg, tex_cnt & 0xffu);
		az_emit_load_state6_indirect(gpu, pkt_op, 0u, AZ_ST6_CONSTANTS, sb_tex, tex_cnt, tex_iova);
		if (keep_tex) {
			memcpy(cache->tex, tex_desc, tex_bytes);
			cache->tex_count = tex_cnt;
			cache->tex_seq = az_batch_get_flush_seq(ctx);
		}
	}

	/* A740 Bindful Sampler 连续基址表 + SAMPLER_BASE + 单条 LOAD_STATE6 */
	const bool keep_samp = cache && samp_bytes && samp_bytes <= sizeof(cache->samp);
	if (cache && !keep_samp) cache->samp_count = 0u;
	if (samp_limit && !(keep_samp && cache->samp_count == samp_limit &&
	    cache->samp_seq == az_batch_get_flush_seq(ctx) && !memcmp(cache->samp, samp_desc, samp_bytes))) {
		uint64_t samp_iova = 0ULL;
		int rc = az_batch_upload_bytes(ctx, samp_desc, samp_limit * 16u, 16u, &samp_iova);
		if (rc != 0) return rc;
		rc = az_batch_reserve_dw(ctx, 10u);
		if (rc != 0) return rc;
		const uint32_t sbase_reg = (stage == AZ_BIND_STAGE_COMPUTE) ? AZ_REG_SP_CS_SAMPLER_BASE :
		    (stage == AZ_BIND_STAGE_VERTEX ? AZ_REG_SP_VS_SAMPLER_BASE : AZ_REG_SP_PS_SAMPLER_BASE);
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(sbase_reg, 2u));
		az_cmd_emit_qw(gpu, samp_iova);
		az_emit_load_state6_indirect(gpu, pkt_op, 0u, AZ_ST6_SHADER, sb_tex, samp_limit, samp_iova);
		if (keep_samp) {
			memcpy(cache->samp, samp_desc, samp_bytes);
			cache->samp_count = samp_limit;
			cache->samp_seq = az_batch_get_flush_seq(ctx);
		}
	}

	return 0;
}

int
az_pm4_emit_stage_bindings(az_batch_ctx_t *ctx, az_bind_stage_t stage,
    const az_stage_bindings_t *bindings, const void *compiled_shader_ptr)
{
	az_stage_buffers_t buffers;
	return az_pm4_emit_stage_bindings_ex(ctx, stage, bindings, compiled_shader_ptr, NULL, NULL, &buffers);
}

/* ---- A740 Compute Shader 程序与 Dispatch 发射 ---- */

static uint32_t
az_const_ram_mode(uint32_t constlen)
{
	if (constlen > 256u) return 3u; /* CONSTLEN_512 */
	if (constlen > 192u) return 2u; /* CONSTLEN_256 */
	if (constlen > 128u) return 1u; /* CONSTLEN_192 */
	return 0u;                      /* CONSTLEN_128 */
}

static uint32_t
az_calc_cs_ctrl_reg1(const az_compiled_shader_t *cs, const uint32_t tg_mem_len[AZ_MAX_TG_MEM_SLOTS])
{
	uint32_t dyn_tg = 0u;
	for (uint32_t i = 0u; i < AZ_MAX_TG_MEM_SLOTS; i++) {
		dyn_tg += tg_mem_len[i];
	}
	uint32_t static_sz = (cs->threadgroup_static_bytes > cs->shared_size)
	    ? cs->threadgroup_static_bytes : cs->shared_size;
	uint32_t total_shared = static_sz + dyn_tg;
	uint32_t shared_kb = 1u;
	/* A7XX SP_CS_CNTL_1 (0xa9b1).SHARED_SIZE: 0 表示开启全部 32KB，否则启用 (val + 1) KB */
	if (total_shared >= 32768u || (cs->has_threadgroup_arg && dyn_tg == 0u)) {
		shared_kb = 0u;
	} else if (total_shared > 0u) {
		uint32_t kb = (total_shared + 1023u) >> 10;
		shared_kb = (kb <= 2u) ? 1u : ((kb >= 32u) ? 0u : (kb - 1u));
	}
	return (shared_kb & 0x1fu) | ((az_const_ram_mode(cs->constlen) & 0x3u) << 5);
}

static int
az_emit_cs_program(az_batch_ctx_t *ctx, const az_compiled_shader_t *cs, uint32_t cs_ctrl_reg1)
{
	az_dev_t *dev = az_batch_dev(ctx);
	az_gpu_t *gpu = az_batch_gpu(ctx);

	uint64_t bin_iova = 0ULL, pvt_iova = 0ULL;
	uint32_t bin_h = 0u, pvt_h = 0u, per_fiber = 0u, per_sp = 0u;
	int rc = az_dev_get_shader_bo(dev, cs, cs->bin, cs->bin_bytes,
	    cs->pvtmem_size, cs->pvtmem_per_wave,
	    &bin_iova, &bin_h, &pvt_iova, &pvt_h, &per_fiber, &per_sp);
	if (rc != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, bin_h, false)) != 0) return rc;
	if ((rc = az_batch_add_bo_rw(ctx, pvt_h, true)) != 0) return rc;

	const uint32_t imm_vec4 = (cs->num_immediates > 0u && cs->immediates != NULL) ?
	    ((cs->num_immediates + 3u) / 4u) : 0u;
	const uint32_t imm_dw = imm_vec4 * 4u;
	uint32_t const_ubo_ranges = 0u;
	if (cs->constant_data_ubo >= 0 && !cs->load_consts_via_preamble) {
		for (uint32_t r = 0u; r < cs->num_ubo_ranges; r++) {
			if (cs->ubo_ranges[r].block == (uint32_t)cs->constant_data_ubo &&
			    cs->ubo_ranges[r].size_dwords > 0u) {
				const_ubo_ranges++;
			}
		}
	}
	rc = az_batch_reserve_dw(ctx, 64u + (imm_dw > 0u ? (4u + imm_dw) : 0u) + const_ubo_ranges * 4u);
	if (rc != 0) return rc;

	/* 切回 BR 独占（防 R2D / 内核 BOTH 残留）并重刷 SP/TPL1 模式防止同卡 Mesa 污染 */
	az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
	az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);
	az_emit_reg(gpu, AZ_REG_SP_MODE_CONTROL, 0x00000005u);
	az_emit_reg(gpu, AZ_REG_TPL1_MODE_CNTL, 0x000000a2u);

	/* HLSQ_INVALIDATE_CMD: CS_STATE | CS_UAV | CS_BINDLESS(0xff<<9) */
	az_emit_reg(gpu, AZ_REG_HLSQ_INVALIDATE_CMD, (1u << 5) | (1u << 6) | (0xffu << 9));

	/* SP_CS_CONFIG (带 NUAV<<22) & HLSQ_CS_CNTL (constlen shr="2") */
	const uint32_t sp_cfg = (1u << 8) |
	                        ((cs->num_tex_slots & 0xffu) << 9) |
	                        ((cs->num_samp & 0x1fu) << 17) |
	                        ((cs->num_uavs & 0x7fu) << 22);
	az_emit_reg(gpu, AZ_REG_SP_CS_CONFIG, sp_cfg);
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_CNTL, (((cs->constlen >> 2) & 0xffu)) | (1u << 8));
	az_emit_reg(gpu, AZ_REG_SP_CS_TEX_COUNT, cs->num_tex_slots & 0xffu);
	az_emit_reg(gpu, AZ_REG_SP_CS_USIZE, cs->num_uavs & 0x7fu);

	const uint32_t half_fp = (uint32_t)(cs->max_half_reg + 1) & 0x3fu;
	const uint32_t full_fp = (uint32_t)(cs->max_reg + 1) & 0x3fu;
	const uint32_t thrsz = cs->double_threadsize ? AZ_A7XX_THREAD128 : AZ_A7XX_THREAD64;
	const uint32_t ctrl0 = (half_fp << 1) |
	                       (full_fp << 7) |
	                       ((cs->branchstack_hw & 0x7fu) << 13) |
	                       (thrsz << 20) |
	                       (cs->early_preamble ? (1u << 23) : 0u) |
	                       (cs->mergedregs ? (1u << 31) : 0u);
	az_emit_reg(gpu, AZ_REG_SP_CS_CTRL_REG0, ctrl0);
	az_emit_reg(gpu, AZ_REG_SP_CS_INSTRLEN, cs->instrlen & 0x0fffffffu);

	/* SP_CS_OBJ_FIRST_EXEC_OFFSET..SP_CS_PVT_MEM_SIZE (7 连续寄存器) */
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_CS_OBJ_FIRST_EXEC_OFFSET, 7u));
	az_cmd_emit_dw(gpu, 0u);
	az_cmd_emit_qw(gpu, bin_iova);
	az_cmd_emit_dw(gpu, (per_fiber >> 9) & 0xffu);
	az_cmd_emit_qw(gpu, pvt_iova);
	az_cmd_emit_dw(gpu, ((per_sp >> 12) & 0x3ffffu) | (cs->pvtmem_per_wave ? (1u << 31) : 0u));

	az_emit_reg(gpu, AZ_REG_SP_CS_PVT_MEM_HW_STACK_OFFSET, (per_sp >> 11) & 0x7ffffu);
	az_emit_reg(gpu, AZ_REG_SP_CS_VGPR_CONFIG, 0u);

	az_emit_reg(gpu, AZ_REG_SP_CS_CTRL_REG1, cs_ctrl_reg1);

	const uint32_t lsz_y = cs->local_size[1] > 0u ? cs->local_size[1] : 1u;
	const uint32_t tile_h = (lsz_y % 8u == 0u) ? 3u : (lsz_y % 4u == 0u) ? 5u : (lsz_y % 2u == 0u) ? 9u : 17u;
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_CNTL_1,
	    AZ_A7XX_REGID_NONE | (thrsz << 9) | (1u << 11) | (4u << 20) | (tile_h << 26));
	az_emit_reg(gpu, AZ_REG_HLSQ_FS_CNTL_0, AZ_A7XX_THREAD64);

	const uint32_t wgid = (cs->workgroup_id_regid < 252u) ? cs->workgroup_id_regid : AZ_A7XX_REGID_NONE;
	const uint32_t lid = (cs->local_id_regid < 252u) ? cs->local_id_regid : AZ_A7XX_REGID_NONE;
	az_emit_reg(gpu, AZ_REG_SP_CS_CNTL_0,
	    (wgid & 0xffu) | (AZ_A7XX_REGID_NONE << 8) | (AZ_A7XX_REGID_NONE << 16) | ((lid & 0xffu) << 24));
	/* A7XX SP_CS_WIE_CNTL_1: bit 8 = THREADSIZE, bit 15 = WORKITEMRASTORDER_TILED */
	az_emit_reg(gpu, AZ_REG_SP_CS_CNTL_1, AZ_A7XX_REGID_NONE | (thrsz << 8) | (1u << 15));
	az_emit_reg(gpu, AZ_REG_SP_CS_UNKNOWN_A9BE, 0u);

	/* A740 Gen2 (load_consts_via_preamble=false) 需通过 CP_LOAD_STATE6 直接上传 shader immediates */
	if (imm_vec4 > 0u) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_LOAD_STATE6_FRAG, 3u + imm_dw);
		az_cmd_emit_dw(gpu, az_hw_load_state6_0(cs->immediates_offset_vec4,
		    AZ_ST6_CONSTANTS, AZ_SS6_DIRECT, AZ_SB6_CS_SHADER, imm_vec4));
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dwords(gpu, cs->immediates, cs->num_immediates);
		for (uint32_t pad = cs->num_immediates; pad < imm_dw; pad++) {
			az_cmd_emit_dw(gpu, 0u);
		}
	}

	/* 若存在常驻 NIR 常量表，绑定到 constant_data_ubo 并推送相关 ubo_ranges */
	if (cs->constant_data_ubo >= 0 && cs->constant_data_size > 0u) {
		uint32_t ubo_dw[2];
		az_a740_pack_ubo_desc(ubo_dw, bin_iova + cs->constant_data_offset, cs->constant_data_size);
		az_emit_load_state6_direct(gpu, AZ_PM4_LOAD_STATE6_FRAG, (uint32_t)cs->constant_data_ubo,
		    AZ_ST6_UBO, AZ_SB6_CS_SHADER, 1u, ubo_dw, 2u);
		if (!cs->load_consts_via_preamble) {
			for (uint32_t r = 0u; r < cs->num_ubo_ranges; r++) {
				const az_ubo_push_range_t *ur = &cs->ubo_ranges[r];
				if (ur->block == (uint32_t)cs->constant_data_ubo && ur->size_dwords > 0u) {
					uint32_t unit_v4 = (ur->size_dwords + 3u) >> 2;
					az_emit_load_state6_indirect(gpu, AZ_PM4_LOAD_STATE6_FRAG, ur->dst_offset_vec4,
					    AZ_ST6_CONSTANTS, AZ_SB6_CS_SHADER, unit_v4,
					    bin_iova + cs->constant_data_offset + (uint64_t)ur->src_offset_dwords * 4ULL);
				}
			}
		}
	}
	return 0;
}

static int
az_emit_cs_dispatch(az_batch_ctx_t *ctx, const az_compiled_shader_t *cs,
    const az_stage_bindings_t *bindings, bool is_threads,
    const uint32_t grid[3], const uint32_t tg[3],
    az_buf_t *indirect_buf, uint64_t indirect_off)
{
	az_gpu_t *gpu = az_batch_gpu(ctx);
	uint32_t lsz[3];
	for (int i = 0; i < 3; i++) {
		lsz[i] = (tg != NULL && tg[i] > 0u) ? tg[i] : (cs->local_size[i] > 0u ? cs->local_size[i] : 1u);
	}
	if (indirect_buf == NULL && (grid[0] == 0u || grid[1] == 0u || grid[2] == 0u)) {
		return 0;
	}

	int rc = az_pm4_emit_stage_bindings(ctx, AZ_BIND_STAGE_COMPUTE, bindings, cs);
	if (rc != 0) return rc;

	/* 对齐 Mesa 26.2 struct ir3_driver_params_cs (dp[0..2]=num_wg, dp[3]=dim, dp[7]=sg, dp[8..10]=local_sz, dp[11]=sg_shift) */
	if (cs->driver_params_offset_vec4 >= 0 && cs->num_driver_params > 0u) {
		uint32_t dp[12];
		memset(dp, 0, sizeof(dp));
		dp[0] = is_threads ? ((grid[0] + lsz[0] - 1u) / lsz[0]) : grid[0];
		dp[1] = is_threads ? ((grid[1] + lsz[1] - 1u) / lsz[1]) : grid[1];
		dp[2] = is_threads ? ((grid[2] + lsz[2] - 1u) / lsz[2]) : grid[2];
		dp[3] = 3u;
		const uint32_t sg = (cs->subgroup_size > 0u) ? cs->subgroup_size : (cs->double_threadsize ? 128u : 64u);
		dp[7] = sg;
		dp[8] = lsz[0];
		dp[9] = lsz[1];
		dp[10] = lsz[2];
		dp[11] = (sg >= 128u) ? 7u : 6u;
		uint32_t units = (cs->num_driver_params + 3u) >> 2;
		if (units > 3u) units = 3u;
		rc = az_batch_reserve_dw(ctx, 6u + units * 4u);
		if (rc != 0) return rc;
		az_emit_load_state6_direct(gpu, AZ_PM4_LOAD_STATE6_FRAG, (uint32_t)cs->driver_params_offset_vec4,
		    AZ_ST6_CONSTANTS, AZ_SB6_CS_SHADER, units, dp, units * 4u);
	}

	if (indirect_buf != NULL) {
		if ((rc = az_batch_add_bo_rw(ctx, indirect_buf->bo.handle, false)) != 0) return rc;
		az_batch_touch_buf(ctx, indirect_buf);
	}

	rc = az_batch_reserve_dw(ctx, 48u);
	if (rc != 0) return rc;

	az_cmd_emit_pkt7(gpu, AZ_PM4_THREAD_CONTROL, 1u);
	az_cmd_emit_dw(gpu, AZ_CP_THREAD_BR_ONLY);

	az_cmd_emit_pkt7(gpu, AZ_PM4_SET_MARKER, 1u);
	az_cmd_emit_dw(gpu, AZ_PM4_SET_MARKER_MODE_RM6_COMPUTE);

	uint32_t ng[3];
	uint32_t global_sz[3];
	uint32_t last_lsz[3];
	for (int i = 0; i < 3; i++) {
		if (is_threads && indirect_buf == NULL) {
			ng[i] = (grid[i] + lsz[i] - 1u) / lsz[i];
			global_sz[i] = grid[i];
			last_lsz[i] = ((grid[i] - 1u) % lsz[i]) + 1u;
		} else {
			ng[i] = (indirect_buf != NULL) ? 1u : grid[i];
			global_sz[i] = ng[i] * lsz[i];
			last_lsz[i] = lsz[i];
		}
	}

	const uint32_t ndrange[7] = {
		(3u) | (((lsz[0] - 1u) & 0x3ffu) << 2) | (((lsz[1] - 1u) & 0x3ffu) << 12) | (((lsz[2] - 1u) & 0x3ffu) << 22),
		global_sz[0], 0u,
		global_sz[1], 0u,
		global_sz[2], 0u
	};
	az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_HLSQ_CS_NDRANGE_0, 7u));
	az_cmd_emit_dwords(gpu, ndrange, 7u);
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_LAST_LOCAL_SIZE,
	    (((last_lsz[0] - 1u) & 0x3ffu) << 2) |
	    (((last_lsz[1] - 1u) & 0x3ffu) << 12) |
	    (((last_lsz[2] - 1u) & 0x3ffu) << 22));
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_KERNEL_GROUP_X, 1u);
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_KERNEL_GROUP_Y, 1u);
	az_emit_reg(gpu, AZ_REG_HLSQ_CS_KERNEL_GROUP_Z, 1u);

	az_cmd_emit_pkt7(gpu, AZ_PM4_CP_WAIT_FOR_ME, 0u);
	if (indirect_buf != NULL) {
		az_cmd_emit_pkt7(gpu, AZ_PM4_EXEC_CS_INDIRECT, 4u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_qw(gpu, indirect_buf->bo.iova + indirect_off);
		az_cmd_emit_dw(gpu, ((lsz[0] - 1u) & 0x3ffu) | (((lsz[1] - 1u) & 0x3ffu) << 10) | (((lsz[2] - 1u) & 0x3ffu) << 20));
	} else {
		az_cmd_emit_pkt7(gpu, AZ_PM4_EXEC_CS, 4u);
		az_cmd_emit_dw(gpu, 0u);
		az_cmd_emit_dw(gpu, ng[0]);
		az_cmd_emit_dw(gpu, ng[1]);
		az_cmd_emit_dw(gpu, ng[2]);
	}

	/* Compute 完工作内存可见性与 UCHE 缓存同步 */
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
	az_cmd_emit_event(gpu, AZ_EV_CACHE_FLUSH7);
	az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	return 0;
}

static int
az_compute_ensure_atomic_dispatch(az_batch_ctx_t *ctx, const az_compiled_shader_t *cs,
    bool *io_pso_emitted, uint32_t *io_last_seq)
{
	uint32_t est_dw = 1024u + ((cs->num_immediates + 3u) & ~3u) + cs->num_ubo_ranges * 6u;
	const uint32_t cap_dw = az_batch_gpu(ctx)->cmd_cap_dw;
	if (cap_dw > 64u && est_dw > cap_dw / 2u) est_dw = cap_dw / 2u;
	if (az_batch_needs_flush_for(ctx, est_dw)) {
		int frc = az_batch_flush(ctx, NULL);
		if (frc != 0) return frc;
		*io_pso_emitted = false;
		*io_last_seq = az_batch_get_flush_seq(ctx);
	}
	int rc = az_batch_reserve_dw(ctx, est_dw);
	if (rc != 0) return rc;
	const uint32_t cur_seq = az_batch_get_flush_seq(ctx);
	if (cur_seq != *io_last_seq) {
		*io_pso_emitted = false;
		*io_last_seq = cur_seq;
	}
	return 0;
}

static int
az_prepare_cs_dispatch(az_batch_ctx_t *ctx, const az_compiled_shader_t *cs,
    const uint32_t tg_mem_len[AZ_MAX_TG_MEM_SLOTS],
    bool *io_pso_emitted, uint32_t *io_last_seq, uint32_t *io_emitted_ctrl1)
{
	int rc = az_compute_ensure_atomic_dispatch(ctx, cs, io_pso_emitted, io_last_seq);
	if (rc != 0) return rc;
	if ((rc = az_pm4_ensure_gfx_static_init(ctx)) != 0) return rc;
	const uint32_t cur_ctrl1 = az_calc_cs_ctrl_reg1(cs, tg_mem_len);
	if (!*io_pso_emitted) {
		if ((rc = az_emit_cs_program(ctx, cs, cur_ctrl1)) != 0) return rc;
		*io_pso_emitted = true;
		*io_emitted_ctrl1 = cur_ctrl1;
	} else if (cur_ctrl1 != *io_emitted_ctrl1) {
		if ((rc = az_batch_reserve_dw(ctx, 4u)) != 0) return rc;
		az_emit_reg(az_batch_gpu(ctx), AZ_REG_SP_CS_CTRL_REG1, cur_ctrl1);
		*io_emitted_ctrl1 = cur_ctrl1;
	}
	return 0;
}

/* The offline cache carries the compiler ABI and original chip identity.
 * Unit builds without the compiler retain their R2D path. */
#ifdef AZ_HOST_TEST
extern int az_ir3_shader_deserialize(const void *, size_t, az_compiled_shader_t **) __attribute__((weak));
#endif
static pthread_once_t az_box_once = PTHREAD_ONCE_INIT;
static az_compiled_shader_t *az_box_shader;
static _Atomic uint64_t az_box_levels;

static void
az_load_box_shader(void)
{
#ifdef AZ_HOST_TEST
	if (az_ir3_shader_deserialize == NULL) return;
#endif
	az_compiled_shader_t *s = NULL;
	if (az_ir3_shader_deserialize(az_mip_box_cache, sizeof(az_mip_box_cache), &s) == 0)
		az_box_shader = s;
}

uint64_t
az_mip_box_levels_encoded(void)
{
	return atomic_load_explicit(&az_box_levels, memory_order_relaxed);
}

int
az_pm4_mip_box(az_batch_ctx_t *ctx, az_tex_t *tex, uint32_t end_level)
{
	az_gpu_t *gpu = az_batch_gpu(ctx);
	if (gpu->chip_id != AZ_IR3_CHIP_ID_A740 || !tex || !tex->bo_handle || tex->parent_tex ||
	    tex->desc.texture_type != AZ_MTL_TEX_2D || tex->layout.array_layers != 1u ||
	    (tex->desc.pixel_format != AZ_MTL_FMT_BGRA8_UNORM && tex->desc.pixel_format != AZ_MTL_FMT_RGBA8_UNORM))
		return -ENOTSUP;
	if (end_level <= 1u || end_level > tex->layout.mip_count) return -EINVAL;
	for (uint32_t i = 0; i < end_level; ++i) {
		const az_tex_mip_layout_t *m = &tex->layout.mips[i];
		const uint64_t len = (uint64_t)m->row_bytes * m->height;
		if (!m->width || !m->height || m->row_bytes < (uint64_t)m->width*4u ||
		    ((tex->iova + m->offset) & 63u) || (m->row_bytes & 3u) || len/4u >= (1ULL<<30) ||
		    m->offset > tex->layout.total_size || len > tex->layout.total_size - m->offset)
			return -ENOTSUP;
		if (i != 0u) {
			const az_tex_mip_layout_t *s = &tex->layout.mips[i-1u];
			if ((s->width == 1u ? m->width != 1u : s->width != 2u*m->width) ||
			    (s->height == 1u ? m->height != 1u : s->height != 2u*m->height) ||
			    s->offset + (uint64_t)s->row_bytes*s->height > m->offset)
				return -ENOTSUP;
		}
	}
	pthread_once(&az_box_once, az_load_box_shader);
	const az_compiled_shader_t *cs = az_box_shader;
	if (!cs || cs->chip_id != gpu->chip_id || cs->stage != AZ_STAGE_COMPUTE || cs->num_uavs != 3u)
		return -ENOTSUP;

	int rc = az_batch_reserve_dw(ctx, 64u);
	if (rc) return rc;
	az_batch_end_r2d_if_active(ctx);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_MEM_WRITES, 0u);
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_COLOR);
	az_cmd_emit_event(gpu, AZ_EV_CCU_CLEAN_DEPTH);
	az_cmd_emit_event(gpu, AZ_EV_CACHE_FLUSH7);
	az_cmd_emit_event(gpu, AZ_EV_CACHE_INVALIDATE7);
	az_cmd_emit_pkt7(gpu, AZ_PM4_WAIT_FOR_IDLE, 0u);
	bool programmed = false;
	uint32_t seq = az_batch_get_flush_seq(ctx), ctrl = 0u;
	const uint32_t local_mem[AZ_MAX_TG_MEM_SLOTS] = {0};
	for (uint32_t i = 1u; i < end_level; ++i) {
		const az_tex_mip_layout_t *s = &tex->layout.mips[i-1u], *d = &tex->layout.mips[i];
		const uint32_t args[6] = {s->row_bytes/4u, d->row_bytes/4u, d->width, d->height,
		    s->width > 1u ? 1u : 0u, s->height > 1u ? s->row_bytes/4u : 0u};
		const uint32_t grid[3] = {d->width, d->height, 1u};
		uint32_t tables[3][16];
		uint64_t params, table;
		rc = az_prepare_cs_dispatch(ctx, cs, local_mem, &programmed, &seq, &ctrl);
		if (rc) return rc;
		if ((rc = az_batch_add_bo_rw(ctx, tex->bo_handle, true)) != 0) return rc;
		az_batch_touch_tex(ctx, tex);
		if ((rc = az_batch_upload_bytes(ctx, args, sizeof(args), 64u, &params)) != 0) return rc;
		az_a740_pack_buf_desc(tables[0], AZ_MTL_FMT_R32_UINT, tex->iova+s->offset, (uint64_t)s->row_bytes*s->height);
		az_a740_pack_buf_desc(tables[1], AZ_MTL_FMT_R32_UINT, tex->iova+d->offset, (uint64_t)d->row_bytes*d->height);
		az_a740_pack_buf_desc(tables[2], AZ_MTL_FMT_R32_UINT, params, sizeof(args));
		if ((rc = az_batch_upload_bytes(ctx, tables, sizeof(tables), 64u, &table)) != 0) return rc;
		az_cmd_emit_dw(gpu, az_hw_pm4_type4(AZ_REG_SP_CS_UAV_BASE, 2u));
		az_cmd_emit_qw(gpu, table);
		az_emit_reg(gpu, AZ_REG_SP_CS_USIZE, 3u);
		az_emit_load_state6_indirect(gpu, AZ_PM4_LOAD_STATE6_FRAG, 0u, AZ_ST6_IBO, AZ_SB6_CS_SHADER, 3u, table);
		/* Dimensions and storage views above are the complete bindful table.
		 * Each ordinary dispatch drains UCHE before the next level reads it. */
		rc = az_emit_cs_dispatch(ctx, cs, NULL, true, grid, cs->local_size, NULL, 0u);
		if (rc) return rc;
	}
	atomic_fetch_add_explicit(&az_box_levels, end_level-1u, memory_order_relaxed);
	return 0;
}

void
az_pm4_apply_bind_entry(az_stage_bindings_t *dst, const az_bind_entry_t *e)
{
	if (dst == NULL || e == NULL) return;
	if ((e->kind == AZ_BIND_BUFFER || e->kind == AZ_BIND_INLINE_BYTES) && e->slot < AZ_MAX_BUFFER_SLOTS) {
		dst->bufs[e->slot].kind = e->kind;
		dst->bufs[e->slot].length = e->length;
		dst->bufs[e->slot].ptr = e->ptr;
		dst->bufs[e->slot].offset = e->offset;
	} else if (e->kind == AZ_BIND_TEXTURE && e->slot < AZ_MAX_TEXTURE_SLOTS) {
		dst->texs[e->slot] = (az_tex_t *)e->ptr;
	} else if (e->kind == AZ_BIND_SAMPLER && e->slot < AZ_MAX_SAMPLER_SLOTS) {
		dst->samps[e->slot].samp = (az_samp_t *)e->ptr;
		uint32_t lo = (uint32_t)(e->offset & 0xffffffffULL);
		uint32_t hi = (uint32_t)(e->offset >> 32);
		memcpy(&dst->samps[e->slot].lod_min, &lo, 4);
		memcpy(&dst->samps[e->slot].lod_max, &hi, 4);
	} else if (e->kind == AZ_BIND_NONE) {
		/* 对齐前端 #940 解绑契约：length 携带目标类别，0 为全清兜底 */
		if ((e->length == 0u || e->length == AZ_BIND_BUFFER) && e->slot < AZ_MAX_BUFFER_SLOTS) {
			memset(&dst->bufs[e->slot], 0, sizeof(dst->bufs[e->slot]));
		}
		if ((e->length == 0u || e->length == AZ_BIND_TEXTURE) && e->slot < AZ_MAX_TEXTURE_SLOTS) {
			dst->texs[e->slot] = NULL;
		}
		if ((e->length == 0u || e->length == AZ_BIND_SAMPLER) && e->slot < AZ_MAX_SAMPLER_SLOTS) {
			memset(&dst->samps[e->slot], 0, sizeof(dst->samps[e->slot]));
		}
	}
}

/* r481：是否在本次派发后让渡 GPU（大私有内存 + 大网格的重型内核） */
static bool
az_cs_should_yield(const az_compiled_shader_t *cs, const az_cmd_dispatch_t *d)
{
	static int s_on = -1;
	if (s_on < 0) {
		int on = 1;
#ifdef AZ_HOST_TEST
		on = 0;
#endif
		const char *e = getenv("AZ_CS_YIELD");
		if (e != NULL && e[0] != '\0') on = (e[0] != '0');
		s_on = on;
	}
	/*
	 * r485：r482 编译器拆单分量后 VTMTSComputeFunction 已切换为 pvtmem_per_wave（~2.5ms），
	 * 不再需要每派发 flush+wait_fence；继续对 per-wave 内核强行同步让渡会把 SpringBoard 卡死在 enc 里 50~78ms。
	 * 仅对仍退回 per-fiber 且大私有内存的重型内核保留让渡兜底。
	 */
	if (s_on != 1 || cs == NULL || d == NULL || cs->pvtmem_per_wave || cs->pvtmem_size < 1024u) {
		return false;
	}
	uint64_t threads = (uint64_t)d->grid[0] * d->grid[1] * d->grid[2];
	if (!d->is_threads) {
		const uint64_t tx = d->tg[0] ? d->tg[0] : (cs->local_size[0] ? cs->local_size[0] : 1u);
		const uint64_t ty = d->tg[1] ? d->tg[1] : (cs->local_size[1] ? cs->local_size[1] : 1u);
		const uint64_t tz = d->tg[2] ? d->tg[2] : (cs->local_size[2] ? cs->local_size[2] : 1u);
		threads *= tx * ty * tz;
	}
	return threads >= 32768u;
}

int
az_exec_compute_pass(az_batch_ctx_t *ctx, az_cmd_stream_iter_t *it, const az_cmd_hdr_t **io_cur_hdr)
{
	az_compute_pso_t *pso = NULL;
	const az_compiled_shader_t *cs = NULL;
	az_stage_bindings_t bindings;
	memset(&bindings, 0, sizeof(bindings));
	uint32_t tg_mem_len[AZ_MAX_TG_MEM_SLOTS];
	memset(tg_mem_len, 0, sizeof(tg_mem_len));
	bool pso_emitted = false;
	uint32_t last_seq = az_batch_get_flush_seq(ctx);
	uint32_t emitted_cs_ctrl1 = 0u;
	int rc = 0;

	const az_cmd_hdr_t *h = NULL;
	while (rc == 0 && (h = az_cmd_stream_iter_next(it)) != NULL) {
		if (h->op == AZ_OP_END_COMPUTE) {
			break;
		}
		switch (h->op) {
		case AZ_OP_BIND_COMPUTE_PSO: {
			const az_cmd_bind_compute_pso_t *c = (const az_cmd_bind_compute_pso_t *)h;
			if (c->pso != pso) {
				pso = c->pso;
				cs = NULL;
				az_query_compute_pso(pso, &cs, NULL);
				pso_emitted = false;
			}
			break;
		}
		case AZ_OP_SET_BINDINGS: {
			const az_cmd_set_bindings_t *sb = (const az_cmd_set_bindings_t *)h;
			for (uint32_t i = 0; i < sb->count; i++) {
				const az_bind_entry_t *e = &sb->entries[i];
				if (e->stage != AZ_BIND_STAGE_COMPUTE) continue;
				az_pm4_apply_bind_entry(&bindings, e);
			}
			break;
		}
		case AZ_OP_SET_TG_MEMORY: {
			const az_cmd_set_tg_memory_t *tm = (const az_cmd_set_tg_memory_t *)h;
			if (tm->slot < AZ_MAX_TG_MEM_SLOTS) {
				tg_mem_len[tm->slot] = tm->length;
			}
			break;
		}
		case AZ_OP_DISPATCH: {
			const az_cmd_dispatch_t *d = (const az_cmd_dispatch_t *)h;
			if (cs == NULL) {
				az_set_last_error("compute dispatch with no compiled IR3 shader");
				rc = -EINVAL;
				break;
			}
			rc = az_prepare_cs_dispatch(ctx, cs, tg_mem_len, &pso_emitted, &last_seq, &emitted_cs_ctrl1);
			if (rc != 0) break;
			rc = az_emit_cs_dispatch(ctx, cs, &bindings, d->is_threads != 0u, d->grid, d->tg, NULL, 0ULL);
			if (rc == 0) {
				/* r480：记录前 48 次 Compute 派发的内核与尺寸（r479 实测 SpringBoard 单个 Compute Pass 占 GPU 93~120ms） */
				static _Atomic uint32_t s_cs_logs = 0u;
				const uint32_t li = atomic_fetch_add_explicit(&s_cs_logs, 1u, memory_order_relaxed);
				if (li < 48u && getenv("AZ_CS_LOG_OFF") == NULL) {
#ifndef AZ_HOST_TEST
					fprintf(stderr, "[az-cs][%d] #%u '%s' %s grid=%ux%ux%u tg=%ux%ux%u lsz=%ux%ux%u reg=%d hreg=%d waves=%d ss=%u dts=%d pvt=%u%s shared=%u instrs=%u\n",
					    (int)getpid(), li, cs->name, d->is_threads ? "threads" : "groups",
					    d->grid[0], d->grid[1], d->grid[2], d->tg[0], d->tg[1], d->tg[2],
					    cs->local_size[0], cs->local_size[1], cs->local_size[2],
					    (int)cs->max_reg, (int)cs->max_half_reg, (int)cs->max_waves, cs->subgroup_size,
					    cs->double_threadsize ? 1 : 0, cs->pvtmem_size, cs->pvtmem_per_wave ? "/wave" : "",
					    cs->shared_size, (unsigned)cs->instrs_count);
#endif
				}
				/*
				 * r481 重型 Compute 让渡 GPU：r480 实测 SpringBoard 的 VideoToolbox 缩放内核（VTMTSComputeFunction，
				 * 每线程 1536B 私有内存）一次提交 11~12 个派发、独占 GPU 93~120ms，屏幕合成的帧只能干等。
				 * 每个重型派发后单独入核并等它完成，其他进程（backboardd）的提交就能插进来，
				 * 单次阻塞从 ~100ms 降到一个派发（~8ms）。关闭：AZ_CS_YIELD=0。
				 */
				if (az_cs_should_yield(cs, d)) {
					uint32_t yf = 0u;
					rc = az_batch_flush(ctx, &yf);
					az_dev_t *ydev = az_batch_dev(ctx);
					if (rc == 0 && yf != 0u && ydev != NULL) {
						(void)az_dev_wait_fence(ydev, yf, 2000u);
					}
				}
				az_dev_t *dev = az_batch_dev(ctx);
				if (dev != NULL) {
					atomic_fetch_add_explicit(&dev->total_dispatches, 1ULL, memory_order_relaxed);
				}
			}
			break;
		}
		case AZ_OP_DISPATCH_INDIRECT: {
			const az_cmd_dispatch_indirect_t *d = (const az_cmd_dispatch_indirect_t *)h;
			if (cs == NULL || d->indirect_buf == NULL) {
				az_set_last_error("compute indirect dispatch invalid args");
				rc = -EINVAL;
				break;
			}
			rc = az_prepare_cs_dispatch(ctx, cs, tg_mem_len, &pso_emitted, &last_seq, &emitted_cs_ctrl1);
			if (rc != 0) break;
			const uint32_t ones[3] = { 1u, 1u, 1u };
			rc = az_emit_cs_dispatch(ctx, cs, &bindings, false, ones, d->tg, d->indirect_buf, d->indirect_offset);
			if (rc == 0) {
				az_dev_t *dev = az_batch_dev(ctx);
				if (dev != NULL) {
					atomic_fetch_add_explicit(&dev->total_dispatches, 1ULL, memory_order_relaxed);
				}
			}
			break;
		}
		default:
			break;
		}
	}
	*io_cur_hdr = NULL;
	return rc;
}
