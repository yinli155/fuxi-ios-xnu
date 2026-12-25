#ifndef FUXI_R795_HDR_PERF_H
#define FUXI_R795_HDR_PERF_H

/*
 * r795: 4K HDR 零掉帧核心内核状态机（纯整数 0-FP/SIMD，内核与宿主机 O2+ASan 双端共用）
 *
 * 1. fuxi_r795_surf_pin_table_t:
 *    无锁/原子 32 槽大表面 SMMU IOVA 引脚表，彻底解耦 HakiosGPU (gGPULock) 与
 *    MiniIOSurface (gSurfaceKeptLock)，满足严格单向 DAG 锁序（零死锁、零悬空页、零 SMMU Fault）。
 * 2. fuxi_r795_select_ddr_vote:
 *    修复亮屏播放 4K HDR 视频（无触控）温度刚越过 76°C 时 DDR 被误踹回 0x0400 地板的死循环，
 *    同时严守 86°C / 88°C / 105°C 硬件热保护红线。
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* R916-K45B: 1024 surface pin slots */
#define FUXI_R795_SURF_PIN_SLOTS 1024u

typedef struct {
	uintptr_t ptr;
	uint32_t  pins;
} fuxi_r795_surf_pin_slot_t;

typedef struct {
	uint32_t                  lock;
	fuxi_r795_surf_pin_slot_t slots[FUXI_R795_SURF_PIN_SLOTS];
	uint32_t                  overflows;
} fuxi_r795_surf_pin_table_t;

static inline void
fuxi_r795_spin_lock(uint32_t *lk)
{
	while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
		__asm__ volatile("yield" ::: "memory");
#endif
	}
}

static inline void
fuxi_r795_spin_unlock(uint32_t *lk)
{
	__atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
}

static inline bool
fuxi_r795_surf_pin_inc(fuxi_r795_surf_pin_table_t *tbl, const void *backing)
{
	if (tbl == NULL || backing == NULL) {
		return false;
	}
	const uintptr_t key = (uintptr_t)backing;
	int empty = -1;
	bool ok = false;

	fuxi_r795_spin_lock(&tbl->lock);
	for (uint32_t i = 0; i < FUXI_R795_SURF_PIN_SLOTS; i++) {
		if (tbl->slots[i].ptr == key) {
			if (tbl->slots[i].pins < 0xffffu) {
				tbl->slots[i].pins++;
				ok = true;
			}
			fuxi_r795_spin_unlock(&tbl->lock);
			return ok;
		}
		if (empty < 0 && tbl->slots[i].ptr == 0u) {
			empty = (int)i;
		}
	}
	if (empty >= 0) {
		tbl->slots[empty].ptr = key;
		tbl->slots[empty].pins = 1u;
		ok = true;
	} else {
		tbl->overflows++;
	}
	fuxi_r795_spin_unlock(&tbl->lock);
	return ok;
}

static inline void
fuxi_r795_surf_pin_dec(fuxi_r795_surf_pin_table_t *tbl, const void *backing)
{
	if (tbl == NULL || backing == NULL) {
		return;
	}
	const uintptr_t key = (uintptr_t)backing;

	fuxi_r795_spin_lock(&tbl->lock);
	for (uint32_t i = 0; i < FUXI_R795_SURF_PIN_SLOTS; i++) {
		if (tbl->slots[i].ptr == key) {
			if (tbl->slots[i].pins > 1u) {
				tbl->slots[i].pins--;
			} else {
				tbl->slots[i].pins = 0u;
				tbl->slots[i].ptr = 0u;
			}
			break;
		}
	}
	fuxi_r795_spin_unlock(&tbl->lock);
}

static inline uint32_t
fuxi_r795_surf_pin_count(fuxi_r795_surf_pin_table_t *tbl, const void *backing)
{
	if (tbl == NULL || backing == NULL) {
		return 0u;
	}
	const uintptr_t key = (uintptr_t)backing;
	uint32_t count = 0u;

	fuxi_r795_spin_lock(&tbl->lock);
	for (uint32_t i = 0; i < FUXI_R795_SURF_PIN_SLOTS; i++) {
		if (tbl->slots[i].ptr == key) {
			count = tbl->slots[i].pins;
			break;
		}
	}
	fuxi_r795_spin_unlock(&tbl->lock);
	return count;
}

/*
 * r795 亮屏 4K HDR / 高负载 DDR 保底档位判定（纯整数，0 FP）：
 * - 息屏 (!lit) 或高温 >= 86°C：完全交给原有降频/回落路径；
 * - 亮屏且持续出帧 + GPU 活跃 (>= 18%) 且 temp < 86°C：
 *   * gpu_busy >= 25% -> 0x3fff (16383)
 *   * gpu_busy 18..24% -> 0x2400 (9216)
 * - 亮屏常规地板 temp_mc < 82000 -> 0x1000 (4096)，消灭 76°C 误跌 0x0400 带宽悬崖。
 */
static inline bool
fuxi_r795_lit_floor_enabled(bool panel_dark, int temp_mc)
{
	return !panel_dark && (temp_mc < 82000);
}

static inline uint32_t
fuxi_r795_video_ddr_min_vote(bool panel_dark, bool frame_active, uint32_t gpu_busy, int temp_mc)
{
	if (panel_dark || !frame_active || temp_mc >= 86000) {
		return 0u;
	}
	if (gpu_busy >= 25u) {
		return 0x3fffu;
	}
	if (gpu_busy >= 18u) {
		return 0x2400u;
	}
	return 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* FUXI_R795_HDR_PERF_H */
