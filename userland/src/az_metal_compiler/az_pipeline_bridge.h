/*
 * AdrenoZero-Metal Group 2 管线桥接头文件 (az_pipeline_bridge.h)
 *
 * 100% 洁净室 MIT 纯 C11 契约，承接 az_metal_api.h Group 2 (Library / Function /
 * Render PSO / Compute PSO / Reflection) 并向后端 (@anim-perf) 暴露只读 A740 IR3 查询接口。
 *
 * 严格零 ObjC / 零 C++ / 零 Vulkan / 零 Turnip / 零 Mesa 私有头依赖。
 */
#ifndef AZ_PIPELINE_BRIDGE_H
#define AZ_PIPELINE_BRIDGE_H

#include "../az_metal_frontend/az_metal_api.h"
#include "az_ir3_compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 供后端 (az_metal_backend) 消费的只读 IR3 与描述子查询接口 ----------- */

/*
 * 查询已编译 Render PSO 的 VS / FS A740 IR3 产物、VPC 硬件链接表与冻结描述子。
 * 任意 out_* 参数可传 NULL 表示不关心；若 pso 为 NULL 返回 false。
 * 返回指针的生命周期绑定于 pso（至少在持有 pso 引用期间只读有效）。
 */
bool az_render_pso_get_ir3(const az_render_pso_t *pso,
                           const az_compiled_shader_t **out_vs,
                           const az_compiled_shader_t **out_fs,
                           const az_stage_linkage_t **out_link,
                           const az_render_pso_desc_t **out_desc);

/*
 * 查询 Render PSO 是否支持基于 FS 常量缓冲内容的运行期异步特化
 * （例如 CoreAnimation fixed_frag_lph_cpf [slot=0, 52B] 与 RenderBox uber_fragment [slot=4, 28B]）。
 * 普通 PSO 直接返回 false（零开销快路径）；可特化 PSO 返回 true 并输出决定槽位与字节数。
 */
bool az_render_pso_spec_binding(const az_render_pso_t *pso,
                                uint32_t *out_fs_buf_slot,
                                uint32_t *out_byte_size);

/*
 * 按当前 Draw 绑定的 FS 决定常量缓冲字节查询已就绪的特化 IR3（绝对零阻塞）：
 * - 已命中就绪特化变体：输出特化 (vs, spec_fs, &spec_link, desc) 并返回 true；
 * - 首次见到该字节内容：异步投递至后台专用编译线程（4 MiB 栈，复用 .azsc 缓存）并立即返回基础变体；
 * - 任意参数无效或非可特化 PSO：安全退回基础 az_render_pso_get_ir3()。
 */
bool az_render_pso_get_ir3_specialized(az_render_pso_t *pso,
                                       const void *fs_buf_bytes,
                                       uint32_t fs_buf_size,
                                       const az_compiled_shader_t **out_vs,
                                       const az_compiled_shader_t **out_fs,
                                       const az_stage_linkage_t **out_link,
                                       const az_render_pso_desc_t **out_desc);

/*
 * 查询已编译 Compute PSO 的 CS A740 IR3 产物与冻结描述子。
 * 任意 out_* 参数可传 NULL 表示不关心；若 pso 为 NULL 返回 false。
 */
bool az_compute_pso_get_ir3(const az_compute_pso_t *pso,
                            const az_compiled_shader_t **out_cs,
                            const az_compute_pso_desc_t **out_desc);

#ifdef __cplusplus
}
#endif

#endif /* AZ_PIPELINE_BRIDGE_H */
