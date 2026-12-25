/*
 * AdrenoZero-Metal 核心显存、BO 回收池、Upload Ring 与资源管理实现 (az_core_mem.c)
 */
#include "az_core_mem.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif

static _Thread_local char g_tls_last_error[256];

void
az_set_last_error(const char *fmt, ...)
{
	if (fmt == NULL) {
		g_tls_last_error[0] = '\0';
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_tls_last_error, sizeof(g_tls_last_error), fmt, ap);
	va_end(ap);
}

const char *
az_last_error(void)
{
	return g_tls_last_error;
}

static inline uint64_t
az_align_page(uint64_t size)
{
	if (size == 0ULL) {
		return 4096ULL;
	}
	return (size + 4095ULL) & ~4095ULL;
}

static inline uint32_t
az_align_up_u32(uint32_t v, uint32_t a)
{
	return (v + (a - 1u)) & ~(a - 1u);
}

static inline bool
az_fence_reached(uint32_t completed, uint32_t target)
{
	if (target == 0u) {
		return true;
	}
	return (int32_t)(completed - target) >= 0;
}

static bool
az_dev_probe_fence_locked(az_dev_t *dev, uint32_t fence)
{
	if (fence == 0u || az_fence_reached(dev->completed_fence, fence)) {
		return true;
	}
	if (dev->gpu_opened && az_gpu_is_fence_done(&dev->gpu, fence)) {
		if ((int32_t)(fence - dev->completed_fence) > 0) {
			dev->completed_fence = fence;
		}
		return true;
	}
	return false;
}

static bool
az_iosurf_handle_live_locked(const az_dev_t *dev, uint32_t handle)
{
	if (dev->iosurfs == NULL || handle == 0u) {
		return false;
	}
	for (uint32_t i = 0u; i < dev->iosurf_cap; i++) {
		if (dev->iosurfs[i].in_use && dev->iosurfs[i].bo.handle == handle) {
			return true;
		}
	}
	return false;
}

static void
az_iosurf_untrack_pending_handle_locked(az_dev_t *dev, uint32_t handle)
{
	if (dev->pending_frees == NULL || handle == 0u) {
		return;
	}
	uint32_t i = 0u;
	while (i < dev->pending_free_count) {
		if (dev->pending_frees[i].bo.handle == handle &&
		    dev->pending_frees[i].bo.kind == AZ_BO_IOSURFACE) {
			/* ABA 防线：内核 surfaceBuffer 重新借回了仍在延迟销毁队列里的同一 handle，立即摘除防误删 */
			dev->pending_frees[i] = dev->pending_frees[dev->pending_free_count - 1u];
			dev->pending_free_count--;
		} else {
			i++;
		}
	}
}

static void
az_dev_reap_pending_frees_locked(az_dev_t *dev, bool force_all)
{
	if (dev->pending_frees == NULL) {
		return;
	}
	uint32_t i = 0u;
	while (i < dev->pending_free_count) {
		az_pool_entry_t *e = &dev->pending_frees[i];
		const bool queued = (e->last_used_seq > dev->drained_submit_seq);
		if (force_all || (!queued && az_dev_probe_fence_locked(dev, e->fence))) {
			az_bo_t bo = e->bo;
			dev->pending_frees[i] = dev->pending_frees[dev->pending_free_count - 1u];
			dev->pending_free_count--;
			if (!force_all && bo.kind == AZ_BO_IOSURFACE &&
			    az_iosurf_handle_live_locked(dev, bo.handle)) {
				continue;
			}
			az_bo_destroy(&dev->gpu, &bo);
		} else {
			i++;
		}
	}
}

void
az_dev_note_submit_enqueued(az_dev_t *dev, uint64_t *out_seq)
{
	if (out_seq != NULL) {
		*out_seq = 0ULL;
	}
	if (dev == NULL) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	dev->enqueued_submit_seq++;
	if (out_seq != NULL) {
		*out_seq = dev->enqueued_submit_seq;
	}
	pthread_mutex_unlock(&dev->lock);
}

void
az_dev_note_submit_drained(az_dev_t *dev, uint64_t seq)
{
	if (dev == NULL || seq == 0ULL) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	if (seq > dev->drained_submit_seq) {
		dev->drained_submit_seq = seq;
	}
	/* 若有 BO 在仍有排队 CB 时申请延迟销毁，推进其 fence 覆盖本次实际已入环的提交 */
	for (uint32_t i = 0u; i < dev->pending_free_count; i++) {
		az_pool_entry_t *e = &dev->pending_frees[i];
		if (e->last_used_seq != 0ULL && e->last_used_seq <= dev->drained_submit_seq) {
			e->fence = dev->submitted_fence;
			e->last_used_seq = 0ULL;
		}
	}
	az_dev_reap_pending_frees_locked(dev, false);
	pthread_mutex_unlock(&dev->lock);
}

uint32_t
az_dev_poll_completed_fence_locked(az_dev_t *dev)
{
	if (dev == NULL || !dev->gpu_opened) {
		return 0u;
	}
	if (dev->submitted_fence != 0u && az_fence_reached(dev->completed_fence, dev->submitted_fence)) {
		return dev->completed_fence;
	}
	uint32_t q = az_gpu_query_completed_fence(&dev->gpu);
	if (q != 0u && (int32_t)(q - dev->completed_fence) > 0) {
		dev->completed_fence = q;
	}
	return dev->completed_fence;
}

bool
az_dev_probe_fence_nowait(az_dev_t *dev, uint32_t fence)
{
	if (dev == NULL || fence == 0u) {
		return true;
	}
	pthread_mutex_lock(&dev->lock);
	if (az_fence_reached(dev->completed_fence, fence)) {
		pthread_mutex_unlock(&dev->lock);
		return true;
	}
	az_gpu_t gpu_copy = dev->gpu;
	const bool opened = dev->gpu_opened;
	pthread_mutex_unlock(&dev->lock);

	if (!opened) {
		return false;
	}
	/* 零睡眠非阻塞探测（不进入内核 25us/50us 定时器轮询，不持 dev->lock） */
	if (az_gpu_is_fence_done(&gpu_copy, fence)) {
		pthread_mutex_lock(&dev->lock);
		if ((int32_t)(fence - dev->completed_fence) > 0) {
			dev->completed_fence = fence;
		}
		pthread_mutex_unlock(&dev->lock);
		return true;
	}
	return false;
}

int
az_dev_wait_fence(az_dev_t *dev, uint32_t fence, uint32_t timeout_ms)
{
	if (dev == NULL) {
		return -EINVAL;
	}
	if (fence == 0u) {
		return 0;
	}
	pthread_mutex_lock(&dev->lock);
	if (az_fence_reached(dev->completed_fence, fence)) {
		pthread_mutex_unlock(&dev->lock);
		return 0;
	}
	az_gpu_t gpu_copy = dev->gpu;
	pthread_mutex_unlock(&dev->lock);

	/* wait_fence 仅做 IOKit ioctl，不阻塞 dev->lock */
	int rc = az_gpu_wait_fence(&gpu_copy, fence, timeout_ms);
	if (rc == 0) {
		pthread_mutex_lock(&dev->lock);
		if ((int32_t)(fence - dev->completed_fence) > 0) {
			dev->completed_fence = fence;
		}
		pthread_mutex_unlock(&dev->lock);
	}
	return rc;
}

int
az_dev_acquire_bo(az_dev_t *dev, uint64_t size, az_bo_t *out_bo)
{
	if (dev == NULL || out_bo == NULL) {
		return -EINVAL;
	}
	const uint64_t aligned = az_align_page(size);
	memset(out_bo, 0, sizeof(*out_bo));

	pthread_mutex_lock(&dev->lock);
	az_dev_reap_pending_frees_locked(dev, false);
	(void)az_dev_poll_completed_fence_locked(dev);
	int best_idx = -1;
	uint64_t best_size = UINT64_MAX;
	const uint64_t max_fit = (aligned <= 16384ULL) ? (aligned * 4ULL) : (aligned * 2ULL);
	for (uint32_t i = 0; i < dev->pool_count; i++) {
		if (dev->pool[i].bo.size >= aligned && dev->pool[i].bo.size <= max_fit &&
		    dev->pool[i].bo.size < best_size &&
		    az_dev_probe_fence_locked(dev, dev->pool[i].fence)) {
			best_size = dev->pool[i].bo.size;
			best_idx = (int)i;
		}
	}
	if (best_idx >= 0) {
		*out_bo = dev->pool[best_idx].bo;
		dev->pool_bytes -= out_bo->size;
		dev->pool[best_idx] = dev->pool[dev->pool_count - 1u];
		dev->pool_count--;
		pthread_mutex_unlock(&dev->lock);
		atomic_fetch_add_explicit(&dev->bo_pool_hit, 1ULL, memory_order_relaxed);
		return 0;
	}
	int rc = az_bo_alloc(&dev->gpu, aligned, true, out_bo);
	pthread_mutex_unlock(&dev->lock);
	if (rc != 0) {
		az_set_last_error("az_bo_alloc(%llu) failed: %d", (unsigned long long)aligned, rc);
	}
	return rc;
}

void
az_dev_recycle_bo(az_dev_t *dev, az_bo_t *bo, uint32_t last_fence)
{
	if (dev == NULL || bo == NULL || bo->handle == 0u) {
		return;
	}
	if (bo->kind != AZ_BO_GEM) {
		pthread_mutex_lock(&dev->lock);
		az_bo_destroy(&dev->gpu, bo);
		pthread_mutex_unlock(&dev->lock);
		return;
	}

	pthread_mutex_lock(&dev->lock);
	az_dev_reap_pending_frees_locked(dev, false);
	if (bo->size <= AZ_BO_POOL_ENTRY_MAX) {
		/* 先清理最老已完工条目腾出槽位与字节配额 */
		while ((dev->pool_count >= AZ_BO_POOL_MAX_ENTRIES ||
		        dev->pool_bytes + bo->size > AZ_BO_POOL_MAX_BYTES) &&
		       dev->pool_count > 0u) {
			int oldest_idx = -1;
			uint64_t oldest_seq = UINT64_MAX;
			for (uint32_t i = 0; i < dev->pool_count; i++) {
				if (az_dev_probe_fence_locked(dev, dev->pool[i].fence) &&
				    dev->pool[i].last_used_seq < oldest_seq) {
					oldest_seq = dev->pool[i].last_used_seq;
					oldest_idx = (int)i;
				}
			}
			if (oldest_idx < 0) {
				break;
			}
			az_bo_t old = dev->pool[oldest_idx].bo;
			dev->pool_bytes -= old.size;
			dev->pool[oldest_idx] = dev->pool[dev->pool_count - 1u];
			dev->pool_count--;
			az_bo_destroy(&dev->gpu, &old);
		}
		if (dev->pool_count < AZ_BO_POOL_MAX_ENTRIES &&
		    dev->pool_bytes + bo->size <= AZ_BO_POOL_MAX_BYTES) {
			az_pool_entry_t *e = &dev->pool[dev->pool_count++];
			e->bo = *bo;
			e->fence = last_fence;
			e->last_used_seq = ++dev->alloc_seq;
			dev->pool_bytes += bo->size;
			memset(bo, 0, sizeof(*bo));
			pthread_mutex_unlock(&dev->lock);
			return;
		}
	}
	az_bo_destroy(&dev->gpu, bo);
	pthread_mutex_unlock(&dev->lock);
}

static int
az_dev_init_upload_ring_locked(az_dev_t *dev)
{
	if (dev->upload_inited) {
		return 0;
	}
	for (uint32_t i = 0; i < AZ_UPLOAD_SEG_COUNT; i++) {
		int rc = az_bo_alloc(&dev->gpu, AZ_UPLOAD_SEG_BYTES, true, &dev->upload[i].bo);
		if (rc != 0) {
			for (uint32_t j = 0; j < i; j++) {
				az_bo_destroy(&dev->gpu, &dev->upload[j].bo);
			}
			return rc;
		}
		dev->upload[i].head = 0u;
		dev->upload[i].fence = 0u;
	}
	dev->upload_cur = 0u;
	dev->upload_inited = true;
	return 0;
}

int
az_dev_upload_alloc_range(az_dev_t *dev, uint32_t size, uint32_t preferred, uint32_t align,
    uint32_t pinned_mask, void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle,
    uint32_t *out_seg_idx, uint32_t *out_capacity)
{
	if (dev == NULL || size == 0u || size > AZ_UPLOAD_SEG_BYTES || preferred < size || !out_capacity ||
	    out_cpu == NULL || out_iova == NULL || out_bo_handle == NULL || out_seg_idx == NULL) {
		return -EINVAL;
	}
	if (align < 16u) {
		align = 16u;
	}

	pthread_mutex_lock(&dev->lock);
	int rc = az_dev_init_upload_ring_locked(dev);
	if (rc != 0) {
		pthread_mutex_unlock(&dev->lock);
		return rc;
	}

	az_upload_seg_t *seg;
	uint32_t aligned_head;
	for (;;) {
		seg = &dev->upload[dev->upload_cur];
		aligned_head = az_align_up_u32(seg->head, align);
		if (aligned_head <= AZ_UPLOAD_SEG_BYTES - size) {
			break;
		}

		/* A fence covers tiles already submitted. The batch keeps a pin
		 * until its last replay, so even a retired pinned slot cannot rewind. */
		int ready = -1, oldest = -1;
		for (uint32_t step = 1u; step <= AZ_UPLOAD_SEG_COUNT; step++) {
			const uint32_t cand = (dev->upload_cur + step) % AZ_UPLOAD_SEG_COUNT;
			if (pinned_mask & (1u << cand)) {
				continue;
			}
			const uint32_t fence = dev->upload[cand].fence;
			if (az_fence_reached(dev->completed_fence, fence)) {
				ready = (int)cand;
				break;
			}
			if (oldest < 0 || (int32_t)(fence - dev->upload[oldest].fence) < 0) {
				oldest = (int)cand;
			}
		}
		if (ready < 0 && oldest < 0) {
			pthread_mutex_unlock(&dev->lock);
			return -ENOSPC;
		}
		if (ready < 0 && az_dev_probe_fence_locked(dev, dev->upload[oldest].fence)) {
			ready = oldest;
		}
		if (ready >= 0) {
			dev->upload_cur = (uint32_t)ready;
			seg = &dev->upload[ready];
			seg->fence = 0u;
			aligned_head = 0u;
			break;
		}

		/* Keep the current cursor intact while the lock is dropped. After
		 * waiting, reselect against the current heads, pins and fence tags. */
		const uint32_t need_fence = dev->upload[oldest].fence;
		az_gpu_t gpu_copy = dev->gpu;
		pthread_mutex_unlock(&dev->lock);
		atomic_fetch_add_explicit(&dev->wait_fence_ring, 1ULL, memory_order_relaxed);
		rc = az_gpu_wait_fence(&gpu_copy, need_fence, 2000u);
		if (rc != 0) {
			az_set_last_error("upload ring wait fence %u timeout", need_fence);
			return rc;
		}
		pthread_mutex_lock(&dev->lock);
		if ((int32_t)(need_fence - dev->completed_fence) > 0) {
			dev->completed_fence = need_fence;
		}
	}

	*out_cpu = (uint8_t *)seg->bo.cpu_ptr + aligned_head;
	*out_iova = seg->bo.iova + aligned_head;
	*out_bo_handle = seg->bo.handle;
	*out_seg_idx = dev->upload_cur;
	/* Select the segment using only the required bytes. Spare capacity on
	 * this segment can be granted without another fence wait or rewind. */
	const uint32_t room = AZ_UPLOAD_SEG_BYTES - aligned_head;
	*out_capacity = preferred < room ? preferred : room;
	seg->head = aligned_head + *out_capacity;
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

int
az_dev_upload_alloc_pinned(az_dev_t *dev, uint32_t size, uint32_t align, uint32_t pinned_mask,
    void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle, uint32_t *out_seg_idx)
{
	uint32_t capacity;
	return az_dev_upload_alloc_range(dev, size, size, align, pinned_mask, out_cpu, out_iova,
	    out_bo_handle, out_seg_idx, &capacity);
}

int
az_dev_upload_alloc(az_dev_t *dev, uint32_t size, uint32_t align,
    void **out_cpu, uint64_t *out_iova, uint32_t *out_bo_handle, uint32_t *out_seg_idx)
{
	return az_dev_upload_alloc_pinned(dev, size, align, 0u,
	    out_cpu, out_iova, out_bo_handle, out_seg_idx);
}

void
az_dev_upload_tag_fence(az_dev_t *dev, uint32_t seg_mask, uint32_t fence)
{
	if (dev == NULL || seg_mask == 0u || fence == 0u) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	for (uint32_t i = 0; i < AZ_UPLOAD_SEG_COUNT; i++) {
		if ((seg_mask & (1u << i)) != 0u) {
			if ((int32_t)(fence - dev->upload[i].fence) > 0 || dev->upload[i].fence == 0u) {
				dev->upload[i].fence = fence;
			}
		}
	}
	pthread_mutex_unlock(&dev->lock);
}

/* ---- 设备生命周期与能力查询 ---- */

int
az_dev_open(uint64_t registry_id, az_dev_t **out_dev)
{
	(void)registry_id;
	if (out_dev == NULL) {
		return -EINVAL;
	}
	*out_dev = NULL;

	az_dev_t *dev = (az_dev_t *)calloc(1, sizeof(*dev));
	if (dev == NULL) {
		az_set_last_error("az_dev calloc failed");
		return -ENOMEM;
	}
	dev->iosurfs = (az_iosurf_share_t *)calloc(AZ_IOSURF_SHARE_CAP, sizeof(*dev->iosurfs));
	dev->pending_frees = (az_pool_entry_t *)calloc(AZ_PENDING_FREE_CAP, sizeof(*dev->pending_frees));
	if (dev->iosurfs == NULL || dev->pending_frees == NULL) {
		free(dev->iosurfs);
		free(dev->pending_frees);
		free(dev);
		az_set_last_error("az_dev cache alloc failed");
		return -ENOMEM;
	}
	dev->iosurf_cap = AZ_IOSURF_SHARE_CAP;
	for (uint32_t i = 0u; i < AZ_IOSURF_SHARE_CAP; i++) {
		dev->iosurfs[i].hash_next = -1;
	}
	for (uint32_t i = 0u; i < AZ_IOSURF_HASH_BUCKETS; i++) {
		dev->iosurf_buckets[i] = -1;
	}
	dev->pending_free_cap = AZ_PENDING_FREE_CAP;
	pthread_mutex_init(&dev->lock, NULL);
	pthread_mutex_init(&dev->cmd_lock, NULL);
	pthread_mutex_init(&dev->shadow_lock, NULL);
	pthread_mutex_init(&dev->tex_upload_lock, NULL);
	pthread_cond_init(&dev->tex_upload_cond, NULL);

	int rc = az_gpu_open(&dev->gpu);
	if (rc != 0) {
		az_set_last_error("az_gpu_open failed: %d", rc);
		pthread_cond_destroy(&dev->tex_upload_cond);
		pthread_mutex_destroy(&dev->tex_upload_lock);
		pthread_mutex_destroy(&dev->shadow_lock);
		pthread_mutex_destroy(&dev->cmd_lock);
		pthread_mutex_destroy(&dev->lock);
		free(dev->iosurfs);
		free(dev->pending_frees);
		free(dev);
		return rc;
	}
	dev->gpu_opened = true;
	atomic_init(&dev->allocated_bytes, 0ULL);
	atomic_init(&dev->rotated_textures, 0u);
	atomic_init(&dev->total_submits, 0ULL);
	atomic_init(&dev->next_resource_id, 1ULL);
	atomic_init(&dev->pending_tex_upload_cnt, 0u);
	atomic_init(&dev->tex_upload_draining, 0u);
	atomic_init(&dev->tex_upload_staged, 0ULL);
	atomic_init(&dev->app_vsc_passes, 0ULL);

	*out_dev = dev;
	return 0;
}

void
az_dev_close(az_dev_t *dev)
{
	if (dev == NULL) {
		return;
	}
	if (dev->ir3_compiler != NULL && dev->ir3_compiler_dtor != NULL) {
		dev->ir3_compiler_dtor(dev->ir3_compiler);
		dev->ir3_compiler = NULL;
		dev->ir3_compiler_dtor = NULL;
	}
	/* 先释放所有未提交的异步纹理 Staging 节点，确保 BO 与纹理引用计数零泄漏 */
	pthread_mutex_lock(&dev->tex_upload_lock);
	az_pending_tex_upload_t *leftover_uploads = dev->tex_upload_head;
	dev->tex_upload_head = NULL;
	dev->tex_upload_tail = NULL;
	dev->tex_upload_queued = 0u;
	dev->tex_upload_bytes = 0ULL;
	atomic_store_explicit(&dev->pending_tex_upload_cnt, 0u, memory_order_release);
	pthread_mutex_unlock(&dev->tex_upload_lock);
	while (leftover_uploads != NULL) {
		az_pending_tex_upload_t *next = leftover_uploads->next;
		if (leftover_uploads->staging_bo.handle != 0u) {
			az_bo_destroy(&dev->gpu, &leftover_uploads->staging_bo);
		}
		if (leftover_uploads->tex != NULL) {
			atomic_fetch_sub_explicit(&leftover_uploads->tex->pending_upload_count, 1u, memory_order_acq_rel);
			az_tex_release(leftover_uploads->tex);
		}
		free(leftover_uploads);
		leftover_uploads = next;
	}
	pthread_mutex_lock(&dev->lock);
	if (dev->gpu_opened && dev->submitted_fence != 0u) {
		(void)az_gpu_wait_fence(&dev->gpu, dev->submitted_fence, 2000u);
	}
	for (uint32_t i = 0; i < dev->pool_count; i++) {
		az_bo_destroy(&dev->gpu, &dev->pool[i].bo);
	}
	dev->pool_count = 0u;
	dev->pool_bytes = 0ULL;

	if (dev->upload_inited) {
		for (uint32_t i = 0; i < AZ_UPLOAD_SEG_COUNT; i++) {
			az_bo_destroy(&dev->gpu, &dev->upload[i].bo);
		}
		dev->upload_inited = false;
	}
	/* 主屏影子：私有影子 BO 自行销毁；真实 IOSurface BO 随下方共享表统一销毁 */
	for (uint32_t i = 0; i < AZ_SCREEN_SHADOW_MAX; i++) {
		if (dev->screens[i].in_use) {
			for (size_t r = 0; r < 3; ++r) {
				if (dev->screens[i].rotated[r].handle)
					az_bo_destroy(&dev->gpu, &dev->screens[i].rotated[r]);
			}
			az_bo_destroy(&dev->gpu, &dev->screens[i].shadow_bo);
			dev->screens[i].in_use = false;
		}
	}
	for (uint32_t i = 0; i < AZ_DPU_DIRECT_SLOT_COUNT; i++) {
		if (dev->dpu_direct_bos[i].handle != 0u) {
			az_bo_destroy(&dev->gpu, &dev->dpu_direct_bos[i]);
		}
	}
	if (dev->iosurfs != NULL) {
		for (uint32_t i = 0; i < dev->iosurf_cap; i++) {
			if (dev->iosurfs[i].in_use) {
				az_bo_destroy(&dev->gpu, &dev->iosurfs[i].bo);
				dev->iosurfs[i].in_use = false;
				dev->iosurfs[i].hash_next = -1;
			}
		}
		free(dev->iosurfs);
		dev->iosurfs = NULL;
		dev->iosurf_cap = 0u;
	}
	for (uint32_t i = 0u; i < AZ_IOSURF_HASH_BUCKETS; i++) {
		dev->iosurf_buckets[i] = -1;
	}
	az_dev_reap_pending_frees_locked(dev, true);
	free(dev->pending_frees);
	dev->pending_frees = NULL;
	dev->pending_free_cap = 0u;
	for (uint32_t i = 0; i < AZ_SHADER_BO_CACHE_CAP; i++) {
		if (dev->shader_bos[i].in_use) {
			free(dev->shader_bos[i].compare_code);
			az_bo_destroy(&dev->gpu, &dev->shader_bos[i].bo);
			if (dev->shader_bos[i].pvtmem_bo.handle != 0u) {
				az_bo_destroy(&dev->gpu, &dev->shader_bos[i].pvtmem_bo);
			}
			dev->shader_bos[i].in_use = false;
		}
	}
	if (dev->dummy_pvtmem_bo.handle != 0u) {
		az_bo_destroy(&dev->gpu, &dev->dummy_pvtmem_bo);
	}
	if (dev->gpu_opened) {
		az_gpu_close(&dev->gpu);
		dev->gpu_opened = false;
	}
	pthread_mutex_unlock(&dev->lock);
	pthread_cond_destroy(&dev->tex_upload_cond);
	pthread_mutex_destroy(&dev->tex_upload_lock);
	pthread_mutex_destroy(&dev->shadow_lock);
	pthread_mutex_destroy(&dev->cmd_lock);
	pthread_mutex_destroy(&dev->lock);
	free(dev);
}

void
az_dev_get_caps(const az_dev_t *dev, az_dev_caps_t *out_caps)
{
	if (out_caps == NULL) {
		return;
	}
	memset(out_caps, 0, sizeof(*out_caps));
	snprintf(out_caps->device_name, sizeof(out_caps->device_name), "AdrenoZero 740 (SM8550)");
	snprintf(out_caps->vendor_name, sizeof(out_caps->vendor_name), "Qualcomm / AdrenoZero");
	out_caps->chip_id = (dev != NULL && dev->gpu.chip_id != 0u) ? dev->gpu.chip_id : AZ_HW_A740_CHIP_ID;
	out_caps->gpu_core_count = 8u;
	out_caps->gmem_size = (dev != NULL && dev->gpu.gmem_size != 0ULL) ? dev->gpu.gmem_size : AZ_HW_A740_GMEM_BYTES;
	out_caps->max_buffer_length = 256ULL * 1024ULL * 1024ULL;
	out_caps->shared_memory_size = 4ULL * 1024ULL * 1024ULL * 1024ULL;
	out_caps->max_threads_per_tg[0] = 1024u;
	out_caps->max_threads_per_tg[1] = 1024u;
	out_caps->max_threads_per_tg[2] = 1024u;
	out_caps->max_tg_memory_length = 32768u;
	out_caps->linear_texture_align_bytes = AZ_HW_TEX_PITCH_ALIGN;
	out_caps->max_color_attachments = AZ_MAX_COLOR_ATTACHMENTS;
	out_caps->max_sample_count = 4u;
	out_caps->has_unified_memory = 1u;
	out_caps->has_hardware_coherency = 1u;
	out_caps->supports_astc = 1u;
	out_caps->supports_bc = 0u;
	out_caps->supports_framebuffer_fetch = 0u;
	out_caps->supports_xr10_scanout = 0u;
	out_caps->supports_tile_shaders = 0u;
	out_caps->supports_tessellation = 0u;
}

uint64_t
az_dev_allocated_bytes(const az_dev_t *dev)
{
	if (dev == NULL) {
		return 0ULL;
	}
	return atomic_load_explicit(&dev->allocated_bytes, memory_order_relaxed);
}

static inline bool
az_iosurf_is_direct_slot_id(uint32_t surface_id)
{
	return (surface_id >= 0xf0000000u && surface_id < 0xf0000004u);
}

static void az_dev_defer_bo_destroy_locked(az_dev_t *dev, az_bo_t *bo, uint32_t fence);

static inline uint32_t
az_iosurf_bucket_idx(uint32_t surface_id)
{
	return ((surface_id * 2654435761u) >> 23) & (AZ_IOSURF_HASH_BUCKETS - 1u);
}

static void
az_iosurf_hash_insert_locked(az_dev_t *dev, int slot)
{
	if (dev == NULL || dev->iosurfs == NULL || slot < 0 || (uint32_t)slot >= dev->iosurf_cap) {
		return;
	}
	const uint32_t b = az_iosurf_bucket_idx(dev->iosurfs[slot].surface_id);
	dev->iosurfs[slot].hash_next = dev->iosurf_buckets[b];
	dev->iosurf_buckets[b] = (int32_t)slot;
}

static void
az_iosurf_hash_remove_locked(az_dev_t *dev, int slot)
{
	if (dev == NULL || dev->iosurfs == NULL || slot < 0 || (uint32_t)slot >= dev->iosurf_cap) {
		return;
	}
	const uint32_t b = az_iosurf_bucket_idx(dev->iosurfs[slot].surface_id);
	int32_t *pp = &dev->iosurf_buckets[b];
	while (*pp >= 0) {
		if (*pp == (int32_t)slot) {
			*pp = dev->iosurfs[slot].hash_next;
			dev->iosurfs[slot].hash_next = -1;
			return;
		}
		const int32_t cur = *pp;
		if ((uint32_t)cur >= dev->iosurf_cap) {
			break;
		}
		pp = &dev->iosurfs[cur].hash_next;
	}
	dev->iosurfs[slot].hash_next = -1;
}

static void
az_iosurf_evict_lru_locked(az_dev_t *dev, uint32_t max_idle_entries, uint64_t max_idle_bytes,
    bool include_direct)
{
	if (dev->iosurfs == NULL) {
		return;
	}
	for (;;) {
		uint32_t idle_cnt = 0u;
		uint64_t idle_bytes = 0ULL;
		int oldest_idx = -1;
		uint64_t oldest_seq = UINT64_MAX;
		for (uint32_t i = 0u; i < dev->iosurf_cap; i++) {
			const az_iosurf_share_t *s = &dev->iosurfs[i];
			if (!s->in_use || s->ref_count != 0u) {
				continue;
			}
			if (!include_direct && az_iosurf_is_direct_slot_id(s->surface_id)) {
				continue;
			}
			idle_cnt++;
			idle_bytes += s->bo.size;
			if (s->last_used_seq < oldest_seq) {
				oldest_seq = s->last_used_seq;
				oldest_idx = (int)i;
			}
		}
		if (oldest_idx < 0 || (idle_cnt <= max_idle_entries && idle_bytes <= max_idle_bytes)) {
			break;
		}
		az_iosurf_share_t *ev = &dev->iosurfs[oldest_idx];
		az_bo_t dead = ev->bo;
		az_iosurf_hash_remove_locked(dev, oldest_idx);
		ev->in_use = false;
		ev->ref_count = 0u;
		memset(&ev->bo, 0, sizeof(ev->bo));
		az_dev_defer_bo_destroy_locked(dev, &dead, dev->submitted_fence);
	}
}

void
az_dev_trim_caches(az_dev_t *dev, bool purge_all)
{
	if (dev == NULL) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	if (purge_all) {
		az_iosurf_evict_lru_locked(dev, 0u, 0ULL, true);
	} else {
		az_iosurf_evict_lru_locked(dev, AZ_IOSURF_LRU_MAX_IDLE_ENTRIES,
		    AZ_IOSURF_LRU_MAX_IDLE_BYTES, false);
	}
	bool safe_force = false;
	if (purge_all) {
		bool waited_ok = true;
		if (dev->submitted_fence != 0u) {
			az_gpu_t gpu_copy = dev->gpu;
			uint32_t f = dev->submitted_fence;
			pthread_mutex_unlock(&dev->lock);
			int wrc = az_gpu_wait_fence(&gpu_copy, f, 1000u);
			pthread_mutex_lock(&dev->lock);
			if (wrc == 0 && (int32_t)(f - dev->completed_fence) > 0) {
				dev->completed_fence = f;
			}
			waited_ok = (wrc == 0) || az_dev_probe_fence_locked(dev, f);
		}
		safe_force = waited_ok && (dev->enqueued_submit_seq == dev->drained_submit_seq);
	}
	const uint32_t completed = az_dev_poll_completed_fence_locked(dev);
	uint32_t i = 0u;
	while (i < dev->pool_count) {
		if (safe_force || az_fence_reached(completed, dev->pool[i].fence) ||
		    az_dev_probe_fence_locked(dev, dev->pool[i].fence)) {
			az_bo_t bo = dev->pool[i].bo;
			dev->pool_bytes -= bo.size;
			dev->pool[i] = dev->pool[dev->pool_count - 1u];
			dev->pool_count--;
			az_bo_destroy(&dev->gpu, &bo);
		} else {
			i++;
		}
	}
	az_dev_reap_pending_frees_locked(dev, safe_force);
	pthread_mutex_unlock(&dev->lock);
}

uint64_t
az_dev_linear_texture_align(const az_dev_t *dev, uint32_t pixel_format)
{
	(void)dev;
	(void)pixel_format;
	return AZ_HW_TEX_PITCH_ALIGN;
}

uint64_t
az_dev_linear_bytes_per_row(const az_dev_t *dev, uint32_t pixel_format, uint32_t width)
{
	(void)dev;
	const az_fmt_info_t *f = az_a740_lookup_format(pixel_format);
	if (!f->supported || width == 0u) {
		return 0ULL;
	}
	const uint64_t bw = ((uint64_t)width + f->block_w - 1ULL) / f->block_w;
	const uint64_t raw = bw * f->block_bytes;
	return (raw + (AZ_HW_TEX_PITCH_ALIGN - 1ULL)) & ~(uint64_t)(AZ_HW_TEX_PITCH_ALIGN - 1ULL);
}

int
az_dev_set_shader_cache(az_dev_t *dev, const char *rw_dir, const char *ro_seed_dir)
{
	if (dev == NULL) {
		return -EINVAL;
	}
	pthread_mutex_lock(&dev->lock);
	if (rw_dir != NULL) {
		snprintf(dev->rw_cache_dir, sizeof(dev->rw_cache_dir), "%s", rw_dir);
	} else {
		dev->rw_cache_dir[0] = '\0';
	}
	if (ro_seed_dir != NULL) {
		snprintf(dev->ro_seed_dir, sizeof(dev->ro_seed_dir), "%s", ro_seed_dir);
	} else {
		dev->ro_seed_dir[0] = '\0';
	}
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

void
az_dev_set_ir3_compiler(az_dev_t *dev, void *compiler, az_ext_dtor_fn dtor)
{
	if (dev == NULL) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	if (dev->ir3_compiler != NULL && dev->ir3_compiler_dtor != NULL && dev->ir3_compiler != compiler) {
		dev->ir3_compiler_dtor(dev->ir3_compiler);
	}
	dev->ir3_compiler = compiler;
	dev->ir3_compiler_dtor = dtor;
	pthread_mutex_unlock(&dev->lock);
}

void *
az_dev_get_ir3_compiler(az_dev_t *dev)
{
	if (dev == NULL) {
		return NULL;
	}
	pthread_mutex_lock(&dev->lock);
	void *c = dev->ir3_compiler;
	pthread_mutex_unlock(&dev->lock);
	return c;
}

void
az_dev_get_shader_cache_dirs(const az_dev_t *dev, const char **out_rw, const char **out_ro)
{
	if (out_rw != NULL) {
		*out_rw = (dev != NULL && dev->rw_cache_dir[0] != '\0') ? dev->rw_cache_dir : NULL;
	}
	if (out_ro != NULL) {
		*out_ro = (dev != NULL && dev->ro_seed_dir[0] != '\0') ? dev->ro_seed_dir : NULL;
	}
}

size_t
az_dev_format_status(const az_dev_t *dev, char *out, size_t size)
{
	if (out == NULL || size == 0u) {
		return 0u;
	}
	if (dev == NULL) {
		return (size_t)snprintf(out, size, "az_dev=NULL");
	}
	const uint64_t bytes = atomic_load_explicit(&dev->allocated_bytes, memory_order_relaxed);
	const uint64_t subs = atomic_load_explicit(&dev->total_submits, memory_order_relaxed);
	const uint64_t pgmem = atomic_load_explicit(&dev->passes_gmem, memory_order_relaxed);
	const uint64_t psys = atomic_load_explicit(&dev->passes_sysmem, memory_order_relaxed);
	const uint64_t gfb = atomic_load_explicit(&dev->gmem_fb_read, memory_order_relaxed);
	const uint64_t sfb = atomic_load_explicit(&dev->sysmem_fb_read, memory_order_relaxed);
	const uint64_t sdc = atomic_load_explicit(&dev->sysmem_partial_dc, memory_order_relaxed);
	const uint64_t splan = atomic_load_explicit(&dev->sysmem_gmem_plan, memory_order_relaxed);
	const uint64_t wurg = atomic_load_explicit(&dev->wait_fence_urgent, memory_order_relaxed);
	const uint64_t wxfer = atomic_load_explicit(&dev->wait_fence_xfer, memory_order_relaxed);
	const uint64_t wuptr = atomic_load_explicit(&dev->wait_fence_uptr, memory_order_relaxed);
	const uint64_t wring = atomic_load_explicit(&dev->wait_fence_ring, memory_order_relaxed);
	const uint64_t draws = atomic_load_explicit(&dev->total_draws, memory_order_relaxed);
	const uint64_t disps = atomic_load_explicit(&dev->total_dispatches, memory_order_relaxed);
	const uint64_t blits = atomic_load_explicit(&dev->total_blits, memory_order_relaxed);
	const uint64_t bphit = atomic_load_explicit(&dev->bo_pool_hit, memory_order_relaxed);
	const uint64_t schit = atomic_load_explicit(&dev->surface_cache_hit, memory_order_relaxed);
	const uint64_t subns = atomic_load_explicit(&dev->submit_ns_total, memory_order_relaxed);
	const double avg_submit_us = (subs > 0ULL) ? ((double)subns / ((double)subs * 1000.0)) : 0.0;
	int n = snprintf(out, size,
	    "AdrenoZero740 chip=0x%08x alloc=%lluB pool=%u(%lluB) submits=%llu fence=%u/%u "
	    "passes_gmem=%llu passes_sysmem=%llu draws=%llu dispatches=%llu blits=%llu "
	    "bo_pool_hit=%llu surface_cache_hit=%llu avg_submit_us=%.1f "
	    "sys_why=(fb=%llu,dc=%llu,plan=%llu) fb_gmem=%llu w=(%llu,%llu,%llu,%llu) cap_reuse=%llu/%llu sys_join=%llu mid_skip=%llu vp_clip=%llu store0=%llu/%llu/%llu row_layout=%llu/%llu independent=%llu initial_read=%llu scratch_skip=%llu scratch_clip=%llu screen_io=%llu/%llu/%llu/%llu small_route=%llu/%llu screen_route=%llu/%llu ccu_join=%llu",
	    dev->gpu.chip_id, (unsigned long long)bytes, dev->pool_count,
	    (unsigned long long)dev->pool_bytes, (unsigned long long)subs,
	    dev->completed_fence, dev->submitted_fence,
	    (unsigned long long)pgmem, (unsigned long long)psys,
	    (unsigned long long)draws, (unsigned long long)disps,
	    (unsigned long long)blits, (unsigned long long)bphit,
	    (unsigned long long)schit, avg_submit_us,
	    (unsigned long long)sfb, (unsigned long long)sdc, (unsigned long long)splan,
	    (unsigned long long)gfb,
	    (unsigned long long)wurg, (unsigned long long)wxfer,
	    (unsigned long long)wuptr, (unsigned long long)wring,
	    (unsigned long long)atomic_load_explicit(&dev->capture_reuses, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->capture_begins, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_to_sysmem_joins, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_mid_draws_skipped, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_viewport_limited_draws, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_store0_passes, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_store0_skipped_tiles, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_store0_trimmed_px, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_row_layouts, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_row_pair_savings, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_independent_reads, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_initial_reads, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_dead_scratch_draws, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_scratch_scissors, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_full_loads, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_full_stores, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_adjacent_reloads, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_same_submit_reloads, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->small_tuned_gmem, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->small_tuned_sysmem, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_tuned_gmem, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->screen_tuned_sysmem, memory_order_relaxed),
	    (unsigned long long)atomic_load_explicit(&dev->gmem_ccu_joins, memory_order_relaxed));
	return n > 0 ? (size_t)n : 0u;
}

/* ---- Buffer 对象 ---- */

az_buf_t *
az_buf_create(az_dev_t *dev, uint64_t length, uint32_t resource_options, const void *initial_bytes)
{
	if (dev == NULL || length == 0ULL) {
		az_set_last_error("az_buf_create invalid args");
		return NULL;
	}
	az_buf_t *b = (az_buf_t *)calloc(1, sizeof(*b));
	if (b == NULL) {
		return NULL;
	}
	if (az_dev_acquire_bo(dev, length, &b->bo) != 0) {
		free(b);
		return NULL;
	}
	atomic_init(&b->ref_count, 1u);
	b->dev = dev;
	b->length = length;
	b->resource_options = resource_options;
	b->owns_bo = true;
	b->tracked_bytes = true;
	atomic_fetch_add_explicit(&dev->allocated_bytes, b->bo.size, memory_order_relaxed);

	if (initial_bytes != NULL && b->bo.cpu_ptr != NULL) {
		memcpy(b->bo.cpu_ptr, initial_bytes, (size_t)length);
		az_cpu_write_barrier();
	}
	return b;
}

az_buf_t *
az_buf_create_nocopy(az_dev_t *dev, void *ptr, uint64_t length, uint32_t resource_options,
    az_dealloc_fn dealloc_fn, void *dealloc_ctx)
{
	if (dev == NULL || ptr == NULL || length == 0ULL) {
		az_set_last_error("az_buf_create_nocopy invalid args");
		return NULL;
	}
	az_buf_t *b = (az_buf_t *)calloc(1, sizeof(*b));
	if (b == NULL) {
		return NULL;
	}
	const uintptr_t addr = (uintptr_t)ptr;
	const uint64_t page_sz = az_align_page(length);
	if ((addr & 4095ULL) == 0ULL) {
		pthread_mutex_lock(&dev->lock);
		int rc = az_bo_import_userptr(&dev->gpu, ptr, page_sz, &b->bo);
		pthread_mutex_unlock(&dev->lock);
		if (rc == 0) {
			atomic_init(&b->ref_count, 1u);
			b->dev = dev;
			b->length = length;
			b->resource_options = resource_options;
			b->owns_bo = true;
			b->dealloc_fn = dealloc_fn;
			b->dealloc_ctx = dealloc_ctx;
			b->orig_ptr = ptr;
			b->orig_len = length;
			return b;
		}
	}

	/* 非页对齐指针回退：分配托管 BO 并同步原始数据，释放时按约触发 dealloc_fn */
	if (az_dev_acquire_bo(dev, length, &b->bo) != 0) {
		free(b);
		return NULL;
	}
	memcpy(b->bo.cpu_ptr, ptr, (size_t)length);
	az_cpu_write_barrier();
	atomic_init(&b->ref_count, 1u);
	b->dev = dev;
	b->length = length;
	b->resource_options = resource_options;
	b->owns_bo = true;
	b->tracked_bytes = true;
	b->dealloc_fn = dealloc_fn;
	b->dealloc_ctx = dealloc_ctx;
	b->orig_ptr = ptr;
	b->orig_len = length;
	atomic_fetch_add_explicit(&dev->allocated_bytes, b->bo.size, memory_order_relaxed);
	return b;
}

void
az_buf_retain(az_buf_t *buf)
{
	if (buf != NULL) {
		atomic_fetch_add_explicit(&buf->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_buf_release(az_buf_t *buf)
{
	if (buf == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&buf->ref_count, 1u, memory_order_acq_rel) != 1u) {
		return;
	}
	az_dev_t *dev = buf->dev;
	if (dev != NULL && buf->owns_bo) {
		if (buf->tracked_bytes) {
			atomic_fetch_sub_explicit(&dev->allocated_bytes, buf->bo.size, memory_order_relaxed);
		}
		if (buf->bo.kind == AZ_BO_USERPTR) {
			/* 仅在该 userptr 实际被 GPU 提交使用且对应 fence 未完工时同步，零提交直接 0 wait_fence */
			const uint32_t need_f = atomic_load_explicit(&buf->last_gpu_fence, memory_order_acquire);
			if (need_f != 0u && !az_dev_probe_fence_nowait(dev, need_f)) {
				atomic_fetch_add_explicit(&dev->wait_fence_uptr, 1ULL, memory_order_relaxed);
				(void)az_dev_wait_fence(dev, need_f, 1000u);
			}
		}
		pthread_mutex_lock(&dev->lock);
		const uint32_t latest = dev->submitted_fence;
		pthread_mutex_unlock(&dev->lock);
		az_dev_recycle_bo(dev, &buf->bo, latest);
	}
	if (buf->dealloc_fn != NULL) {
		buf->dealloc_fn(buf->dealloc_ctx, buf->orig_ptr, buf->orig_len);
	}
	free(buf);
}

void *
az_buf_contents(const az_buf_t *buf)
{
	if (buf == NULL) {
		return NULL;
	}
	return buf->bo.cpu_ptr;
}

uint64_t
az_buf_length(const az_buf_t *buf)
{
	return (buf != NULL) ? buf->length : 0ULL;
}

uint64_t
az_buf_gpu_address(const az_buf_t *buf)
{
	return (buf != NULL) ? buf->bo.iova : 0ULL;
}

/* ---- Texture 对象 ---- */

static bool
az_iosurf_entry_matches(const az_iosurf_share_t *s, const az_iosurface_desc_t *surf)
{
	/* MiniIOSurface 跨次 lookup 通过 kIOMapAnywhere 可能映射到不同虚拟地址 base_cpu，
	 * 不得用 base_cpu 变化误杀物理相同的 IOSurface 槽（底层由 surface_id + alloc_size + fourcc + 主平面几何唯一确定） */
	if (s->surface_id != surf->surface_id) {
		return false;
	}
	if (surf->alloc_size != 0ULL && s->alloc_size != surf->alloc_size) {
		return false;
	}
	if (surf->fourcc != 0u && s->pixel_format != 0u && s->pixel_format != surf->fourcc) {
		return false;
	}
	/* 多平面纹理 (plane > 0) 与主平面共享同一底层 IOSurface BO，仅在主平面核查整体几何/pitch */
	if (surf->plane == 0u) {
		if (surf->surface_width != 0u && s->width != 0u && s->width != surf->surface_width) {
			return false;
		}
		if (surf->surface_height != 0u && s->height != 0u && s->height != surf->surface_height) {
			return false;
		}
		if (surf->plane_row_bytes[0] != 0u && s->bytes_per_row != 0u &&
		    s->bytes_per_row != surf->plane_row_bytes[0]) {
			return false;
		}
	}
	return true;
}

static int
az_iosurf_acquire_shared(az_dev_t *dev, const az_iosurface_desc_t *surf,
    int *out_slot, az_bo_t *out_bo, az_surface_desc_t *out_sdesc)
{
	const uint32_t bucket = az_iosurf_bucket_idx(surf->surface_id);
	pthread_mutex_lock(&dev->lock);
	for (int32_t idx = dev->iosurf_buckets[bucket]; idx >= 0; ) {
		az_iosurf_share_t *s = &dev->iosurfs[idx];
		const int32_t next_idx = s->hash_next;
		if (s->in_use && s->surface_id == surf->surface_id) {
			if (az_iosurf_entry_matches(s, surf)) {
				s->ref_count++;
				s->last_used_seq = ++dev->alloc_seq;
				if (surf->base_cpu != NULL) {
					s->base_cpu = surf->base_cpu;
				}
				*out_slot = (int)idx;
				*out_bo = s->bo;
				*out_sdesc = s->sdesc;
				pthread_mutex_unlock(&dev->lock);
				atomic_fetch_add_explicit(&dev->surface_cache_hit, 1ULL, memory_order_relaxed);
				return 0;
			}
			/* 同 surface_id 但属性/尺寸变化且已无活跃纹理引用：剔除旧缓存再重新导入，杜绝复用脏元数据 */
			if (s->ref_count == 0u) {
				az_bo_t dead = s->bo;
				az_iosurf_hash_remove_locked(dev, (int)idx);
				s->in_use = false;
				memset(&s->bo, 0, sizeof(s->bo));
				az_dev_defer_bo_destroy_locked(dev, &dead, dev->submitted_fence);
			}
		}
		idx = next_idx;
	}

	/* 将耗时的内核 HakiosGPU surfaceBuffer 导入移出 dev->lock 临界区，消除多图标批量导入时的全局锁串行阻塞 */
	if (!dev->gpu_opened) {
		pthread_mutex_unlock(&dev->lock);
		return -ENODEV;
	}
	az_gpu_t gpu_copy = dev->gpu;
	pthread_mutex_unlock(&dev->lock);

	az_bo_t bo;
	az_surface_desc_t sdesc;
	memset(&bo, 0, sizeof(bo));
	memset(&sdesc, 0, sizeof(sdesc));
	int rc = az_bo_import_iosurface_ex(&gpu_copy, surf->surface_id, surf->base_cpu, &bo, &sdesc);
	if (rc != 0) {
		return rc;
	}

	pthread_mutex_lock(&dev->lock);
	/* 若该 handle 正躺在 pending_frees 待销毁队列里，立刻撤出防 ABA 误删！ */
	if (bo.handle != 0u) {
		az_iosurf_untrack_pending_handle_locked(dev, bo.handle);
	}

	/* 二次检查同 surface_id（并发另一线程已在无锁导入窗口抢先插入则复用该槽并释放多余独立 BO） */
	for (int32_t idx = dev->iosurf_buckets[bucket]; idx >= 0; ) {
		az_iosurf_share_t *s = &dev->iosurfs[idx];
		const int32_t next_idx = s->hash_next;
		if (s->in_use && s->surface_id == surf->surface_id && az_iosurf_entry_matches(s, surf)) {
			s->ref_count++;
			s->last_used_seq = ++dev->alloc_seq;
			if (surf->base_cpu != NULL) {
				s->base_cpu = surf->base_cpu;
			}
			az_bo_t dup_bo;
			memset(&dup_bo, 0, sizeof(dup_bo));
			if (bo.handle != 0u && bo.handle != s->bo.handle) {
				dup_bo = bo;
			}
			*out_slot = (int)idx;
			*out_bo = s->bo;
			*out_sdesc = s->sdesc;
			pthread_mutex_unlock(&dev->lock);
			if (dup_bo.handle != 0u) {
				az_bo_destroy(&gpu_copy, &dup_bo);
			}
			atomic_fetch_add_explicit(&dev->surface_cache_hit, 1ULL, memory_order_relaxed);
			return 0;
		}
		idx = next_idx;
	}

	/* 若内核 HakiosGPU surfaceBuffer 返回同一 bo.handle（不同 alloc_size/base_cpu），强行复用既有槽防双持双毁 */
	if (bo.handle != 0u) {
		for (uint32_t i = 0; i < dev->iosurf_cap; i++) {
			az_iosurf_share_t *s = &dev->iosurfs[i];
			if (s->in_use && s->bo.handle == bo.handle) {
				s->ref_count++;
				s->last_used_seq = ++dev->alloc_seq;
				*out_slot = (int)i;
				*out_bo = s->bo;
				*out_sdesc = s->sdesc;
				pthread_mutex_unlock(&dev->lock);
				atomic_fetch_add_explicit(&dev->surface_cache_hit, 1ULL, memory_order_relaxed);
				return 0;
			}
		}
	}

	int free_slot = -1;
	for (uint32_t i = 0; i < dev->iosurf_cap; i++) {
		if (!dev->iosurfs[i].in_use) {
			free_slot = (int)i;
			break;
		}
	}
	if (free_slot < 0) {
		/* 优先淘汰 1 个最久未用的空闲 LRU 缓存条目腾出槽位，避免无谓扩展表格 */
		uint64_t oldest_seq = UINT64_MAX;
		int evict_idx = -1;
		for (uint32_t i = 0; i < dev->iosurf_cap; i++) {
			const az_iosurf_share_t *s = &dev->iosurfs[i];
			if (s->in_use && s->ref_count == 0u &&
			    !az_iosurf_is_direct_slot_id(s->surface_id) &&
			    s->last_used_seq < oldest_seq) {
				oldest_seq = s->last_used_seq;
				evict_idx = (int)i;
			}
		}
		if (evict_idx >= 0) {
			az_iosurf_share_t *ev = &dev->iosurfs[evict_idx];
			az_bo_t dead = ev->bo;
			az_iosurf_hash_remove_locked(dev, evict_idx);
			ev->in_use = false;
			memset(&ev->bo, 0, sizeof(ev->bo));
			az_dev_defer_bo_destroy_locked(dev, &dead, dev->submitted_fence);
			free_slot = evict_idx;
		}
	}
	if (free_slot < 0 && dev->iosurf_cap < AZ_IOSURF_SHARE_MAX) {
		uint32_t new_cap = dev->iosurf_cap * 2u;
		if (new_cap == 0u) new_cap = AZ_IOSURF_SHARE_CAP;
		if (new_cap > AZ_IOSURF_SHARE_MAX) new_cap = AZ_IOSURF_SHARE_MAX;
		az_iosurf_share_t *grown = (az_iosurf_share_t *)realloc(
		    dev->iosurfs, (size_t)new_cap * sizeof(*grown));
		if (grown != NULL) {
			memset(grown + dev->iosurf_cap, 0, (size_t)(new_cap - dev->iosurf_cap) * sizeof(*grown));
			for (uint32_t i = dev->iosurf_cap; i < new_cap; i++) {
				grown[i].hash_next = -1;
			}
			free_slot = (int)dev->iosurf_cap;
			dev->iosurfs = grown;
			dev->iosurf_cap = new_cap;
		}
	}
	if (free_slot >= 0) {
		az_iosurf_share_t *s = &dev->iosurfs[free_slot];
		s->in_use = true;
		s->surface_id = surf->surface_id;
		s->base_cpu = surf->base_cpu;
		s->alloc_size = surf->alloc_size;
		s->width = surf->surface_width;
		s->height = surf->surface_height;
		s->pixel_format = surf->fourcc;
		s->bytes_per_row = surf->plane_row_bytes[0];
		s->bo = bo;
		s->sdesc = sdesc;
		s->last_used_seq = ++dev->alloc_seq;
		s->ref_count = 1u;
		s->hash_next = -1;
		az_iosurf_hash_insert_locked(dev, free_slot);
		*out_slot = free_slot;
	} else {
		*out_slot = -1;
	}
	*out_bo = bo;
	*out_sdesc = sdesc;
	pthread_mutex_unlock(&dev->lock);
	return 0;
}

static void
az_dev_defer_bo_destroy_locked(az_dev_t *dev, az_bo_t *bo, uint32_t fence)
{
	if (bo == NULL || bo->handle == 0u) {
		return;
	}
	const bool has_queued = (dev->enqueued_submit_seq > dev->drained_submit_seq);
	az_dev_reap_pending_frees_locked(dev, false);
	if (!has_queued && az_dev_probe_fence_locked(dev, fence)) {
		az_bo_destroy(&dev->gpu, bo);
		return;
	}
	if (dev->pending_frees == NULL) {
		return;
	}
	if (dev->pending_free_count == dev->pending_free_cap) {
		bool slot_freed = false;
		/* 优先倍增扩容待销毁队列至 AZ_PENDING_FREE_MAX，零阻塞主合成线程；仅满硬上限时才同步等待最老 fence */
		if (dev->pending_free_cap < AZ_PENDING_FREE_MAX) {
			uint32_t new_cap = dev->pending_free_cap * 2u;
			if (new_cap == 0u) new_cap = AZ_PENDING_FREE_CAP;
			if (new_cap > AZ_PENDING_FREE_MAX) new_cap = AZ_PENDING_FREE_MAX;
			az_pool_entry_t *grown = (az_pool_entry_t *)realloc(
			    dev->pending_frees, (size_t)new_cap * sizeof(*grown));
			if (grown != NULL) {
				dev->pending_frees = grown;
				dev->pending_free_cap = new_cap;
				slot_freed = true;
			}
		}
		if (!slot_freed && dev->pending_free_count > 0u && dev->pending_frees[0].last_used_seq == 0ULL) {
			const uint32_t oldest_f = dev->pending_frees[0].fence;
			az_gpu_t gpu_copy = dev->gpu;
			pthread_mutex_unlock(&dev->lock);
			int wrc = az_gpu_wait_fence(&gpu_copy, oldest_f, 1000u);
			pthread_mutex_lock(&dev->lock);
			if (wrc == 0 && (int32_t)(oldest_f - dev->completed_fence) > 0) {
				dev->completed_fence = oldest_f;
			}
			az_dev_reap_pending_frees_locked(dev, false);
			if (dev->pending_free_count < dev->pending_free_cap) {
				slot_freed = true;
			}
		}
		if (!slot_freed) {
			/* 等待超时且到达队列硬上限时绝不强毁在途 BO，宁可保守保留也不触发 buffer is not there */
			memset(bo, 0, sizeof(*bo));
			return;
		}
	}
	az_pool_entry_t *e = &dev->pending_frees[dev->pending_free_count++];
	e->bo = *bo;
	e->fence = has_queued ? dev->submitted_fence : fence;
	e->last_used_seq = has_queued ? dev->enqueued_submit_seq : 0ULL;
	memset(bo, 0, sizeof(*bo));
}

static void
az_iosurf_release_shared(az_dev_t *dev, int slot, az_bo_t *fallback_bo, bool drop_from_cache)
{
	if (dev == NULL) {
		return;
	}
	pthread_mutex_lock(&dev->lock);
	if (slot >= 0 && (uint32_t)slot < dev->iosurf_cap && dev->iosurfs != NULL && dev->iosurfs[slot].in_use) {
		az_iosurf_share_t *s = &dev->iosurfs[slot];
		if (s->ref_count > 1u) {
			s->ref_count--;
			pthread_mutex_unlock(&dev->lock);
			return;
		}
		if (!drop_from_cache && s->bo.kind == AZ_BO_IOSURFACE) {
			/* 降到 0 后常驻 LRU 缓存供下帧高频复用；仅在超空闲限额时异步淘汰最旧条目 */
			s->ref_count = 0u;
			s->last_used_seq = ++dev->alloc_seq;
			az_iosurf_evict_lru_locked(dev, AZ_IOSURF_LRU_MAX_IDLE_ENTRIES,
			    AZ_IOSURF_LRU_MAX_IDLE_BYTES, false);
			pthread_mutex_unlock(&dev->lock);
			return;
		}
		az_bo_t dead = s->bo;
		az_iosurf_hash_remove_locked(dev, slot);
		s->in_use = false;
		s->ref_count = 0u;
		memset(&s->bo, 0, sizeof(s->bo));
		az_dev_defer_bo_destroy_locked(dev, &dead, dev->submitted_fence);
		pthread_mutex_unlock(&dev->lock);
		return;
	}
	if (fallback_bo != NULL && fallback_bo->handle != 0u) {
		az_dev_defer_bo_destroy_locked(dev, fallback_bo, dev->submitted_fence);
	}
	pthread_mutex_unlock(&dev->lock);
}

az_tex_t *
az_tex_create(az_dev_t *dev, const az_tex_desc_t *desc)
{
	if (dev == NULL || desc == NULL) {
		return NULL;
	}
	az_tex_layout_t layout;
	int rc = az_a740_calc_tex_layout(desc, &layout);
	if (rc != 0) {
		az_set_last_error("az_tex_create unsupported fmt=%u: %d", desc->pixel_format, rc);
		return NULL;
	}
	az_tex_t *t = (az_tex_t *)calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	const bool is_memoryless =
	    ((desc->resource_options & AZ_MTL_RESOURCE_STORAGE_MODE_MASK) == AZ_MTL_RESOURCE_STORAGE_MEMORYLESS);
	atomic_init(&t->ref_count, 1u);
	t->dev = dev;
	t->desc = *desc;
	t->layout = layout;
	t->is_memoryless = is_memoryless;
	t->iosurf_slot = -1;
	t->base_level = 0u;
	t->level_count = layout.mip_count;
	t->base_slice = 0u;
	t->slice_count = layout.array_layers;
	t->resource_id = atomic_fetch_add_explicit(&dev->next_resource_id, 1ULL, memory_order_relaxed);

	if (!is_memoryless) {
		if (az_dev_acquire_bo(dev, layout.total_size, &t->owned_bo) != 0) {
			free(t);
			return NULL;
		}
		t->owns_bo = true;
		t->tracked_bytes = true;
		t->bo_handle = t->owned_bo.handle;
		t->iova = t->owned_bo.iova;
		t->cpu_ptr = t->owned_bo.cpu_ptr;
		t->backing_bytes = t->owned_bo.size;
		atomic_fetch_add_explicit(&dev->allocated_bytes, t->owned_bo.size, memory_order_relaxed);
	}

	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    0u, t->level_count, 0u, t->slice_count, desc->has_swizzle != 0u, desc->swizzle_rgba);
	return t;
}

int
az_tex_ensure_backing_bo(az_tex_t *tex)
{
	if (tex == NULL) {
		return -EINVAL;
	}
	if (tex->parent_tex != NULL) {
		int prc = az_tex_ensure_backing_bo(tex->parent_tex);
		if (prc != 0) {
			return prc;
		}
		if (tex->bo_handle != 0u) {
			atomic_thread_fence(memory_order_acquire);
			return 0;
		}
		if (tex->parent_tex->bo_handle != 0u) {
			pthread_mutex_lock(&tex->dev->lock);
			if (tex->bo_handle == 0u) {
				tex->iova = tex->parent_tex->iova;
				tex->cpu_ptr = tex->parent_tex->cpu_ptr;
				tex->backing_bytes = tex->parent_tex->backing_bytes;
				az_a740_pack_tex_desc(tex->hw_desc, &tex->desc, &tex->layout, tex->iova,
				    tex->base_level, tex->level_count, tex->base_slice, tex->slice_count,
				    tex->desc.has_swizzle != 0u, tex->desc.swizzle_rgba);
				atomic_thread_fence(memory_order_release);
				tex->bo_handle = tex->parent_tex->bo_handle;
			}
			pthread_mutex_unlock(&tex->dev->lock);
		}
		return 0;
	}
	if (!tex->is_memoryless) {
		return 0;
	}
	if (tex->bo_handle != 0u) {
		atomic_thread_fence(memory_order_acquire);
		return 0;
	}
	az_dev_t *dev = tex->dev;
	if (dev == NULL) {
		return -EINVAL;
	}
	az_bo_t bo;
	memset(&bo, 0, sizeof(bo));
	int rc = az_dev_acquire_bo(dev, tex->layout.total_size, &bo);
	if (rc != 0) {
		return rc;
	}
	bool recycled = false;
	pthread_mutex_lock(&dev->lock);
	if (tex->bo_handle != 0u) {
		recycled = true;
	} else {
		tex->owned_bo = bo;
		tex->owns_bo = true;
		tex->tracked_bytes = true;
		tex->iova = bo.iova;
		tex->cpu_ptr = bo.cpu_ptr;
		tex->backing_bytes = bo.size;
		atomic_fetch_add_explicit(&dev->allocated_bytes, bo.size, memory_order_relaxed);
		az_a740_pack_tex_desc(tex->hw_desc, &tex->desc, &tex->layout, tex->iova,
		    tex->base_level, tex->level_count, tex->base_slice, tex->slice_count,
		    tex->desc.has_swizzle != 0u, tex->desc.swizzle_rgba);
		atomic_thread_fence(memory_order_release);
		tex->bo_handle = bo.handle;
	}
	pthread_mutex_unlock(&dev->lock);
	if (recycled) {
		az_dev_recycle_bo(dev, &bo, 0u);
	}
	return 0;
}

/* ============================================================================
 * 主屏影子渲染目标 (backboardd 1125x2436 -> GPU 2D 双线性预缩放 1080x2400 + HK10)
 * ============================================================================ */

/* r452 defaults direct scanout off. A failed lease also means temporarily busy,
 * so never infer this boot policy from a failed lease. Unknown inputs keep probing. */
bool
az_screen_boot_disables_direct(const char *args, size_t bytes)
{
	static const char key[] = "fuxi_dpu_direct";
	static const char fuxi[] = "fuxi_gpu=3";
	static const char whitespace[] = " \t\n\r";
	if (args == NULL || bytes <= 1u || memchr(args, '\0', bytes) != args + bytes - 1u)
		return false;
	bool known_fuxi = false;
	const char *p = args;
	for (;;) {
		p += strspn(p, whitespace);
		if (*p == '\0') break;
		size_t len = strcspn(p, whitespace);
		if (len == sizeof(fuxi) - 1u && !memcmp(p, fuxi, len))
			known_fuxi = true;
		if (len >= sizeof(key) - 1u && !memcmp(p, key, sizeof(key) - 1u) &&
		    (len == sizeof(key) - 1u || p[sizeof(key) - 1u] == '=')) {
			if (len != sizeof(key) + 1u || p[sizeof(key)] != '0')
				return false;
		}
		p += len;
	}
	return known_fuxi;
}

#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
static pthread_once_t az_direct_boot_once = PTHREAD_ONCE_INIT;
static bool az_direct_boot_disabled;

static void
az_read_direct_boot(void)
{
	char args[1024];
	size_t bytes = sizeof(args);
	if (sysctlbyname("kern.bootargs", args, &bytes, NULL, 0) == 0 && bytes <= sizeof(args))
		az_direct_boot_disabled = az_screen_boot_disables_direct(args, bytes);
}
#endif

static bool
az_screen_shadow_proc_allowed(void)
{
	static int cached = -1;
	if (cached >= 0) {
		return cached == 1;
	}
	int allow = 0;
	const char *force = getenv("AZ_SCREEN_SHADOW_FORCE");
	if (force != NULL && force[0] == '1') {
		allow = 1;
	} else {
#if defined(__APPLE__)
		const char *p = getprogname();
		allow = (p != NULL && strcmp(p, "backboardd") == 0) ? 1 : 0;
#endif
	}
	if (allow) {
		const char *env = getenv("AZ_SCREEN_SHADOW");
		if (env != NULL && env[0] == '0') {
			allow = 0;
		}
#if defined(__APPLE__)
		/* 真机免重编应急回退开关：存在该文件即关闭主屏影子，回到旧路径 */
		if (allow && access("/private/var/db/az_no_screen_shadow", F_OK) == 0) {
			allow = 0;
		}
#endif
	}
	cached = allow;
	return allow == 1;
}

static void
az_screen_write_hk10_tag(uint8_t *surf_cpu, uint32_t surf_row)
{
	if (surf_cpu == NULL || surf_row < AZ_SCREEN_PANEL_W * 4u) {
		return;
	}
	volatile uint32_t *tag = (volatile uint32_t *)(surf_cpu + (size_t)AZ_SCREEN_PANEL_H * surf_row);
	if (tag[0] == 0x484B3130u && tag[1] == AZ_SCREEN_PANEL_W && tag[2] == AZ_SCREEN_PANEL_H &&
	    tag[3] == 0xA7401080u) {
		return;
	}
	tag[0] = 0x484B3130u; /* "HK10"：显示驱动据此认定本表面左上 1080x2400 已由 GPU 预缩放 */
	tag[1] = AZ_SCREEN_PANEL_W;
	tag[2] = AZ_SCREEN_PANEL_H;
	tag[3] = 0xA7401080u;
	tag[4] = 0u;
	az_cpu_write_barrier();
}

static void
az_screen_write_hkdp_tag(uint8_t *surf_cpu, uint32_t surf_row, uint32_t slot, uint32_t gen)
{
	if (surf_cpu == NULL || surf_row < AZ_SCREEN_PANEL_W * 4u || slot >= AZ_DPU_DIRECT_SLOT_COUNT || gen == 0u) {
		return;
	}
	volatile uint32_t *tag = (volatile uint32_t *)(surf_cpu + (size_t)AZ_SCREEN_PANEL_H * surf_row);
	tag[0] = 0x484B4450u; /* "HKDP" */
	tag[1] = AZ_SCREEN_PANEL_W;
	tag[2] = AZ_SCREEN_PANEL_H;
	tag[3] = 0xA740D000u | slot;
	tag[4] = gen;
	az_cpu_write_barrier();
}

uint32_t
az_tex_screen_shadow_bit(const az_tex_t *tex)
{
	for (uint32_t depth = 0u; tex != NULL && depth < 4u; depth++) {
		if (tex->screen_shadow != 0u && tex->screen_shadow <= AZ_SCREEN_SHADOW_MAX) {
			return 1u << (tex->screen_shadow - 1u);
		}
		tex = tex->parent_tex;
	}
	return 0u;
}

bool
az_dev_get_screen_shadow(az_dev_t *dev, uint32_t idx, az_screen_shadow_t *out)
{
	if (dev == NULL || out == NULL || idx >= AZ_SCREEN_SHADOW_MAX) {
		return false;
	}
	pthread_mutex_lock(&dev->shadow_lock);
	const bool ok = dev->screens[idx].in_use;
	if (ok) {
		*out = dev->screens[idx];
	}
	pthread_mutex_unlock(&dev->shadow_lock);
	return ok;
}

int
az_dev_get_dpu_direct_bo(az_dev_t *dev, uint32_t slot, az_bo_t *out_bo)
{
	if (dev == NULL || out_bo == NULL || slot >= AZ_DPU_DIRECT_SLOT_COUNT) {
		return -EINVAL;
	}
	memset(out_bo, 0, sizeof(*out_bo));
	pthread_mutex_lock(&dev->lock);
	az_bo_t *bo = &dev->dpu_direct_bos[slot];
	int rc = 0;
	if (bo->handle == 0u) {
		az_surface_desc_t desc;
		memset(&desc, 0, sizeof(desc));
		rc = az_bo_import_iosurface_ex(&dev->gpu, AZ_DPU_DIRECT_SLOT_BASE + slot, NULL, bo, &desc);
		if (rc == 0 && (desc.offset != 0u || desc.row_bytes != 4352u || desc.width != AZ_SCREEN_PANEL_W ||
		    desc.height != AZ_SCREEN_PANEL_H || desc.pixel_format != 0x42475241u ||
		    bo->size < (uint64_t)desc.row_bytes * desc.height || bo->iova == 0u)) {
			az_bo_destroy(&dev->gpu, bo);
			rc = -EINVAL;
		}
	}
	if (rc == 0) {
		*out_bo = *bo;
	}
	pthread_mutex_unlock(&dev->lock);
	return rc;
}

void
az_dev_commit_screen_present(az_dev_t *dev, uint32_t idx, uint8_t *surface, bool direct, uint32_t slot, uint32_t gen)
{
	if (dev == NULL || idx >= AZ_SCREEN_SHADOW_MAX) {
		return;
	}
	pthread_mutex_lock(&dev->shadow_lock);
	az_screen_shadow_t *s = &dev->screens[idx];
	if (s->in_use && surface != NULL) {
		if (direct && slot < AZ_DPU_DIRECT_SLOT_COUNT && gen != 0u) {
			az_screen_write_hkdp_tag(surface, s->surf_row, slot, gen);
			static int direct_logged;
			if (__sync_bool_compare_and_swap(&direct_logged, 0, 1)) {
				fprintf(stderr, "[az-metal] AZ DPU direct GPU->scanout active (A740 R2D, slot=%u, stride=4352, fence-tagged)\n", slot);
			}
		} else {
			/* If a prior frame used HKDP, publish HK10 only after this fallback submit is accepted. */
			az_screen_write_hk10_tag(surface, s->surf_row);
		}
	}
	pthread_mutex_unlock(&dev->shadow_lock);
}

/* 查找或创建主屏影子；返回下标，不适用/失败返回 -1（调用方回退普通 IOSurface 直写路径） */
static int
az_screen_shadow_acquire(az_dev_t *dev, const az_tex_desc_t *desc, const az_iosurface_desc_t *surf)
{
	const uint32_t plane = (surf->plane < AZ_MAX_IOSURFACE_PLANES) ? surf->plane : 0u;
	/*
	 * r486 根治 B 站重影（r485 真机日志实锤）：
	 *   r485 真机实测：主屏 3 个表面（sid=1/2/38）均为 usage=0x5 fb=1，
	 *   而 B 站全屏外部图层（sid=73）也是 usage=0x5，但 framebuffer_only=0（fb=0）！
	 *   因此必须严格要求 framebuffer_only != 0 且具备 RenderTarget(0x4)，
	 *   才能彻底杜绝外部 App 全屏图层被截进静态 shadow_bo 导致 120Hz 新旧帧交替重影。
	 */
	const bool is_screen_fb = (desc->framebuffer_only != 0u) && ((desc->usage & 0x4u) != 0u);
	if (plane != 0u || surf->plane_count > 1u || surf->base_cpu == NULL ||
	    surf->surface_width != AZ_SCREEN_LOGICAL_W || surf->surface_height != AZ_SCREEN_LOGICAL_H ||
	    desc->width != AZ_SCREEN_LOGICAL_W || desc->height != AZ_SCREEN_LOGICAL_H ||
	    (desc->pixel_format != 80u && desc->pixel_format != 81u) ||    /* BGRA8Unorm / BGRA8Unorm_sRGB */
	    desc->texture_type != 2u || desc->sample_count > 1u || desc->array_length > 1u ||
	    !is_screen_fb || !az_screen_shadow_proc_allowed()) {
		return -1;
	}

	pthread_mutex_lock(&dev->shadow_lock);
	for (uint32_t i = 0u; i < AZ_SCREEN_SHADOW_MAX; i++) {
		az_screen_shadow_t *s = &dev->screens[i];
		if (s->in_use && s->surface_id == surf->surface_id) {
			/* Re-import is not a present. The last accepted frame can still own an HKDP lease. */
			const bool same_plane = surf->plane_offset[0] == s->surf_plane_off &&
			    (surf->plane_row_bytes[0] == 0u || surf->plane_row_bytes[0] == s->surf_row);
			pthread_mutex_unlock(&dev->shadow_lock);
			return same_plane ? (int)i : -1;
		}
	}
	int free_idx = -1;
	for (uint32_t i = 0u; i < AZ_SCREEN_SHADOW_MAX; i++) {
		if (!dev->screens[i].in_use) {
			free_idx = (int)i;
			break;
		}
	}
	if (free_idx < 0) {
		pthread_mutex_unlock(&dev->shadow_lock);
		return -1;
	}

	az_bo_t surf_bo;
	az_surface_desc_t sdesc;
	int slot = -1;
	if (az_iosurf_acquire_shared(dev, surf, &slot, &surf_bo, &sdesc) != 0) {
		pthread_mutex_unlock(&dev->shadow_lock);
		return -1;
	}
	const uint64_t plane_off = surf->plane_offset[0];
	uint32_t surf_row = surf->plane_row_bytes[0];
	if (surf_row == 0u) {
		surf_row = sdesc.row_bytes;
	}
	const uint64_t available = surf->alloc_size && surf->alloc_size < surf_bo.size
	    ? surf->alloc_size : surf_bo.size;
	if (surf_row < AZ_SCREEN_LOGICAL_W * 4u || (surf_row & 63u) != 0u ||
	    ((surf_bo.iova + plane_off) & 63ULL) != 0ULL || plane_off > available ||
	    (uint64_t)(AZ_SCREEN_LOGICAL_H - 1u) * surf_row + AZ_SCREEN_LOGICAL_W * 4u > available - plane_off) {
		az_iosurf_release_shared(dev, slot, (slot < 0) ? &surf_bo : NULL, false);
		pthread_mutex_unlock(&dev->shadow_lock);
		return -1;
	}

	const uint32_t shadow_row = (AZ_SCREEN_LOGICAL_W * 4u + 63u) & ~63u;
	az_bo_t shadow_bo;
	memset(&shadow_bo, 0, sizeof(shadow_bo));
	if (az_bo_alloc(&dev->gpu, az_align_page((uint64_t)shadow_row * AZ_SCREEN_LOGICAL_H), true, &shadow_bo) != 0 ||
	    shadow_bo.cpu_ptr == NULL) {
		if (shadow_bo.handle != 0u) {
			az_bo_destroy(&dev->gpu, &shadow_bo);
		}
		az_iosurf_release_shared(dev, slot, (slot < 0) ? &surf_bo : NULL, false);
		pthread_mutex_unlock(&dev->shadow_lock);
		return -1;
	}
	/* 继承表面现有内容（开机画面/上一帧），保证首帧 LoadActionLoad 读到的旧像素正确 */
	const uint8_t *src = (const uint8_t *)surf->base_cpu + plane_off;
	uint8_t *dst = (uint8_t *)shadow_bo.cpu_ptr;
	for (uint32_t y = 0u; y < AZ_SCREEN_LOGICAL_H; y++) {
		memcpy(dst + (size_t)y * shadow_row, src + (size_t)y * surf_row, (size_t)AZ_SCREEN_LOGICAL_W * 4u);
	}
	az_cpu_write_barrier();

	const az_fmt_info_t *f = az_a740_lookup_format(80u);
	az_screen_shadow_t *s = &dev->screens[free_idx];
	memset(s, 0, sizeof(*s));
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	pthread_once(&az_direct_boot_once, az_read_direct_boot);
	s->direct_lease_disabled = az_direct_boot_disabled;
#endif
	s->surface_id = surf->surface_id;
	s->shadow_bo = shadow_bo;
	s->shadow_row = shadow_row;
	s->surf_slot = slot;
	s->surf_bo = surf_bo;
	s->surf_plane_off = plane_off;
	s->surf_row = surf_row;
	s->hw_fmt = (f != NULL && f->supported) ? f->hw_fmt : 0x30u; /* FMT6_8_8_8_8_UNORM */
	s->hw_swap = (f != NULL && f->supported) ? f->hw_swap : 0u;
	s->in_use = true;
	pthread_mutex_unlock(&dev->shadow_lock);

	fprintf(stderr, "[az-metal] screen shadow #%d active: sid=%u %ux%u surf_row=%u shadow_row=%u usage=0x%x fb=%u drw=%u -> GPU prescale %ux%u (present pending) dpu_probe=%u\n",
	    free_idx, surf->surface_id, AZ_SCREEN_LOGICAL_W, AZ_SCREEN_LOGICAL_H, surf_row, shadow_row,
	    desc->usage, (unsigned)desc->framebuffer_only, (unsigned)desc->is_drawable,
	    AZ_SCREEN_PANEL_W, AZ_SCREEN_PANEL_H, (unsigned)!s->direct_lease_disabled);
	return free_idx;
}

static az_tex_t *
az_tex_create_screen_shadow(az_dev_t *dev, const az_tex_desc_t *desc, const az_iosurface_desc_t *surf)
{
	const int idx = az_screen_shadow_acquire(dev, desc, surf);
	if (idx < 0) {
		return NULL;
	}
	az_screen_shadow_t s;
	if (!az_dev_get_screen_shadow(dev, (uint32_t)idx, &s)) {
		return NULL;
	}
	az_tex_layout_t layout;
	if (az_a740_calc_external_layout(desc, s.shadow_row, &layout) != 0 ||
	    layout.total_size > s.shadow_bo.size) {
		return NULL;
	}
	az_tex_t *t = (az_tex_t *)calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	atomic_init(&t->ref_count, 1u);
	t->dev = dev;
	t->desc = *desc;
	t->desc.mipmap_levels = 1u;
	t->layout = layout;
	t->owns_bo = false;
	t->iosurf_slot = -1;
	t->surf_release_fn = surf->release_fn;
	t->surf_release_ctx = surf->release_ctx;
	t->bo_handle = s.shadow_bo.handle;
	t->iova = s.shadow_bo.iova;
	t->cpu_ptr = s.shadow_bo.cpu_ptr;
	t->backing_bytes = s.shadow_bo.size;
	t->base_level = 0u;
	t->level_count = 1u;
	t->base_slice = 0u;
	t->slice_count = layout.array_layers;
	t->screen_shadow = (uint8_t)(idx + 1);
	t->screen_surface_cpu = (uint8_t *)surf->base_cpu + s.surf_plane_off;
	t->resource_id = atomic_fetch_add_explicit(&dev->next_resource_id, 1ULL, memory_order_relaxed);
	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    0u, 1u, 0u, t->slice_count, desc->has_swizzle != 0u, desc->swizzle_rgba);
	return t;
}

static az_tex_t *
az_import_upright_surface(az_dev_t *dev, const az_tex_desc_t *desc, const az_iosurface_desc_t *surf)
{
	if (dev == NULL || desc == NULL || surf == NULL || surf->surface_id == 0u) {
		az_set_last_error("az_tex_create_iosurface invalid args");
		return NULL;
	}
	{
		az_tex_t *st = az_tex_create_screen_shadow(dev, desc, surf);
		if (st != NULL) {
			return st;
		}
	}
	const uint32_t plane = (surf->plane < AZ_MAX_IOSURFACE_PLANES) ? surf->plane : 0u;
	const uint64_t plane_off = surf->plane_offset[plane];
	const uint32_t req_row = surf->plane_row_bytes[plane];

	az_bo_t bo;
	az_surface_desc_t sdesc;
	int slot = -1;
	int rc = az_iosurf_acquire_shared(dev, surf, &slot, &bo, &sdesc);
	if (rc != 0) {
		az_set_last_error("az_bo_import_iosurface_ex(id=%u) failed: %d", surf->surface_id, rc);
		return NULL;
	}

	uint32_t row_bytes = req_row;
	if (row_bytes == 0u && plane == 0u) {
		row_bytes = sdesc.row_bytes;
	}
	if (row_bytes == 0u) {
		const az_fmt_info_t *f = az_a740_lookup_format(desc->pixel_format);
		row_bytes = f->supported ? ((desc->width * f->block_bytes + 63u) & ~63u) : (desc->width * 4u);
	}

	/* A740 TEX_MEMOBJ_2 / RB_MRT_PITCH 硬约束 64B 对齐，防止漏网非对齐 IOSurface 直接写出斜纹花屏 */
	if ((row_bytes & 63u) != 0u || ((bo.iova + plane_off) & 63ULL) != 0ULL) {
		az_iosurf_release_shared(dev, slot, &bo, true);
		az_set_last_error("iosurface unaligned 64B pitch/offset (id=%u row=%u iova=%#llx off=%llu)",
		    surf->surface_id, row_bytes, (unsigned long long)bo.iova, (unsigned long long)plane_off);
		return NULL;
	}

	az_tex_layout_t layout;
	rc = az_a740_calc_external_layout(desc, row_bytes, &layout);
	const uint64_t available = (surf->alloc_size && surf->alloc_size < bo.size) ? surf->alloc_size : bo.size;
	/* The last row may end exactly after its active pixels. Other rows and
	 * layers still advance by the full declared pitch. */
	uint64_t span = 0;
	if (!rc) {
		const uint64_t blocks = 1u + (desc->width - 1u) / layout.fmt.block_w;
		const uint32_t samples = desc->sample_count ? desc->sample_count : 1u;
		span = layout.total_size - row_bytes + blocks * layout.fmt.block_bytes * samples;
	}
	if (rc != 0 || plane_off >= available || span > available - plane_off) {
		az_iosurf_release_shared(dev, slot, &bo, true);
		az_set_last_error("iosurface layout/offset invalid (fmt=%u plane_off=%llu bo=%llu)",
		    desc->pixel_format, (unsigned long long)plane_off, (unsigned long long)bo.size);
		return NULL;
	}

	az_tex_t *t = (az_tex_t *)calloc(1, sizeof(*t));
	if (t == NULL) {
		az_iosurf_release_shared(dev, slot, &bo, false);
		return NULL;
	}
	atomic_init(&t->ref_count, 1u);
	t->dev = dev;
	t->desc = *desc;
	t->desc.mipmap_levels = 1u;
	t->layout = layout;
	t->owns_bo = (slot < 0);
	t->owned_bo = bo;
	t->iosurf_slot = slot;
	t->surf_release_fn = surf->release_fn;
	t->surf_release_ctx = surf->release_ctx;
	t->bo_handle = bo.handle;
	t->iova = bo.iova + plane_off;
	t->cpu_ptr = (surf->base_cpu != NULL) ? ((uint8_t *)surf->base_cpu + plane_off) : NULL;
	t->backing_bytes = available - plane_off;
	t->base_level = 0u;
	t->level_count = 1u;
	t->base_slice = 0u;
	t->slice_count = layout.array_layers;
	t->resource_id = atomic_fetch_add_explicit(&dev->next_resource_id, 1ULL, memory_order_relaxed);

	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    0u, 1u, 0u, t->slice_count, desc->has_swizzle != 0u, desc->swizzle_rgba);
	return t;
}

/* A rotated attachment has a logical drawing layout and an upright backing.
 * Only the upright texture owns the IOSurface import and its release callback. */
az_tex_t *
az_tex_create_rotated(az_tex_t *upright, const az_tex_desc_t *desc)
{
	if (!upright || !desc || desc->rotation < 1u || desc->rotation > 3u) return NULL;
	const az_fmt_info_t *fmt = &upright->layout.fmt;
	const bool quarter = desc->rotation != AZ_R2D_ROTATE_180;
	if (desc->texture_type != AZ_MTL_TEX_2D || desc->sample_count > 1u ||
	    desc->mipmap_levels > 1u || desc->array_length > 1u || desc->depth > 1u ||
	    fmt->is_compressed || fmt->is_depth || fmt->is_stencil || !fmt->block_bytes ||
	    upright->desc.pixel_format != desc->pixel_format ||
	    desc->width != (quarter ? upright->desc.height : upright->desc.width) ||
	    desc->height != (quarter ? upright->desc.width : upright->desc.height) ||
	    !desc->width || !desc->height || desc->width > 16384u || desc->height > 16384u) {
		az_set_last_error("rotated IOSurface geometry or format invalid (rot=%u %ux%u over %ux%u fmt=%u)",
		    desc->rotation, desc->width, desc->height, upright->desc.width, upright->desc.height, desc->pixel_format);
		return NULL;
	}
	/* Pad the final GMEM tile to 16 pixels by four rows. */
	const uint32_t pitch = (((desc->width + 15u) & ~15u) * fmt->block_bytes + 63u) & ~63u;
	const uint64_t bytes = az_align_page((uint64_t)pitch * ((desc->height + 3u) & ~3u));
	az_tex_t *t = calloc(1, sizeof(*t));
	if (!t) return NULL;
	if (az_a740_calc_external_layout(desc, pitch, &t->layout) != 0) {
		free(t);
		return NULL;
	}
	az_dev_t *dev = upright->dev;
	az_bo_t bo = {0};
	if (upright->screen_shadow) {
		pthread_mutex_lock(&dev->shadow_lock);
		az_bo_t *cached = &dev->screens[upright->screen_shadow - 1u].rotated[desc->rotation - 1u];
		if (!cached->handle) {
			if (az_bo_alloc(&dev->gpu, bytes, true, &bo) == 0 && bo.cpu_ptr) {
				memset(bo.cpu_ptr, 0, bytes);
				az_cpu_write_barrier();
				*cached = bo;
			} else if (bo.handle) {
				az_bo_destroy(&dev->gpu, &bo);
			}
		}
		bo = *cached;
		pthread_mutex_unlock(&dev->shadow_lock);
	} else if (az_dev_acquire_bo(dev, bytes, &bo) == 0 && bo.handle) {
		if (!bo.cpu_ptr) {
			az_dev_recycle_bo(dev, &bo, 0u);
			free(t);
			return NULL;
		}
		memset(bo.cpu_ptr, 0, bytes);
		az_cpu_write_barrier();
		t->owned_bo = bo;
		t->owns_bo = t->tracked_bytes = true;
		atomic_fetch_add_explicit(&dev->allocated_bytes, bo.size, memory_order_relaxed);
	}
	if (!bo.handle) {
		free(t);
		return NULL;
	}
	atomic_init(&t->ref_count, 1u);
	t->dev = dev;
	t->desc = *desc;
	t->desc.mipmap_levels = t->level_count = t->slice_count = 1u;
	t->iosurf_slot = -1;
	t->bo_handle = bo.handle;
	t->iova = bo.iova;
	t->cpu_ptr = bo.cpu_ptr;
	t->backing_bytes = bo.size;
	t->upright = upright;
	az_tex_retain(upright);
	t->screen_shadow = upright->screen_shadow;
	t->screen_surface_cpu = upright->screen_surface_cpu;
	t->resource_id = atomic_fetch_add_explicit(&dev->next_resource_id, 1u, memory_order_relaxed);
	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    0u, 1u, 0u, 1u, desc->has_swizzle != 0u, desc->swizzle_rgba);
	atomic_fetch_add_explicit(&dev->rotated_textures, 1u, memory_order_relaxed);
	return t;
}

az_tex_t *
az_tex_create_iosurface(az_dev_t *dev, const az_tex_desc_t *desc, const az_iosurface_desc_t *surf)
{
	if (!desc || !desc->rotation) return az_import_upright_surface(dev, desc, surf);
	if (!surf || surf->plane || surf->plane_count > 1u) return NULL;
	az_tex_desc_t storage = *desc;
	const bool quarter = desc->rotation != AZ_R2D_ROTATE_180;
	storage.width = quarter ? desc->height : desc->width;
	storage.height = quarter ? desc->width : desc->height;
	if (!storage.width || !storage.height || storage.width > surf->surface_width ||
	    storage.height > surf->surface_height) return NULL;
	storage.rotation = 0u;
	az_tex_t *upright = az_import_upright_surface(dev, &storage, surf);
	if (!upright) return NULL;
	az_tex_t *drawn = az_tex_create_rotated(upright, desc);
	if (!drawn) upright->surf_release_fn = NULL; /* caller still owns the import callback */
	az_tex_release(upright);
	return drawn;
}

az_tex_t *
az_tex_create_from_buffer(az_buf_t *buf, const az_tex_desc_t *desc, uint64_t offset, uint32_t bytes_per_row)
{
	if (buf == NULL || desc == NULL || bytes_per_row == 0u || offset >= buf->length) {
		return NULL;
	}
	az_tex_layout_t layout;
	int rc = az_a740_calc_external_layout(desc, bytes_per_row, &layout);
	if (rc != 0 || offset + layout.total_size > buf->length) {
		az_set_last_error("az_tex_create_from_buffer invalid layout/bounds");
		return NULL;
	}
	az_tex_t *t = (az_tex_t *)calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	az_buf_retain(buf);
	atomic_init(&t->ref_count, 1u);
	t->dev = buf->dev;
	t->desc = *desc;
	t->desc.mipmap_levels = 1u;
	t->layout = layout;
	t->iosurf_slot = -1;
	t->parent_buf = buf;
	t->bo_handle = buf->bo.handle;
	t->iova = buf->bo.iova + offset;
	t->cpu_ptr = (buf->bo.cpu_ptr != NULL) ? ((uint8_t *)buf->bo.cpu_ptr + offset) : NULL;
	t->backing_bytes = buf->length - offset;
	t->base_level = 0u;
	t->level_count = 1u;
	t->base_slice = 0u;
	t->slice_count = layout.array_layers;
	t->resource_id = atomic_fetch_add_explicit(&buf->dev->next_resource_id, 1ULL, memory_order_relaxed);

	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    0u, 1u, 0u, t->slice_count, desc->has_swizzle != 0u, desc->swizzle_rgba);
	return t;
}

az_tex_t *
az_tex_create_view(az_tex_t *parent, uint32_t pixel_format, uint32_t texture_type,
    uint32_t base_level, uint32_t level_count, uint32_t base_slice, uint32_t slice_count,
    bool has_swizzle, const uint8_t swizzle_rgba[4])
{
	if (parent == NULL || base_level >= parent->layout.mip_count) {
		return NULL;
	}
	const az_fmt_info_t *f = az_a740_lookup_format(pixel_format);
	if (!f->supported) {
		az_set_last_error("az_tex_create_view unsupported fmt=%u", pixel_format);
		return NULL;
	}
	az_tex_t *t = (az_tex_t *)calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	az_tex_retain(parent);
	atomic_init(&t->ref_count, 1u);
	t->dev = parent->dev;
	t->desc = parent->desc;
	t->desc.pixel_format = pixel_format;
	t->desc.texture_type = texture_type;
	t->desc.width = parent->layout.mips[base_level].width;
	t->desc.height = parent->layout.mips[base_level].height;
	t->desc.depth = parent->layout.mips[base_level].depth;
	t->desc.mipmap_levels = (level_count > 0u) ? level_count : (parent->layout.mip_count - base_level);
	if (has_swizzle && swizzle_rgba != NULL) {
		if (parent->desc.has_swizzle != 0u) {
			/* Metal 规范：子 TextureView 的 swizzle 在父 TextureView swizzle 之上复合 */
			uint8_t composed[4];
			for (uint32_t i = 0u; i < 4u; i++) {
				const uint8_t s = swizzle_rgba[i];
				if (s >= AZ_MTL_SWIZ_RED && s <= AZ_MTL_SWIZ_ALPHA) {
					composed[i] = parent->desc.swizzle_rgba[s - AZ_MTL_SWIZ_RED];
				} else {
					composed[i] = s;
				}
			}
			t->desc.has_swizzle = 1u;
			memcpy(t->desc.swizzle_rgba, composed, 4);
		} else {
			t->desc.has_swizzle = 1u;
			memcpy(t->desc.swizzle_rgba, swizzle_rgba, 4);
		}
	}
	t->layout = parent->layout;
	t->layout.fmt = *f;
	t->is_memoryless = parent->is_memoryless;
	t->iosurf_slot = -1;
	t->parent_tex = parent;
	t->upright = parent->upright;
	t->screen_shadow = parent->screen_shadow;
	t->screen_surface_cpu = parent->screen_surface_cpu;
	t->bo_handle = parent->bo_handle;
	t->iova = parent->iova;
	t->cpu_ptr = parent->cpu_ptr;
	t->backing_bytes = parent->backing_bytes;
	t->base_level = base_level;
	t->level_count = t->desc.mipmap_levels;
	t->base_slice = base_slice;
	t->slice_count = (slice_count > 0u) ? slice_count : 1u;
	t->resource_id = atomic_fetch_add_explicit(&parent->dev->next_resource_id, 1ULL, memory_order_relaxed);

	az_a740_pack_tex_desc(t->hw_desc, &t->desc, &t->layout, t->iova,
	    t->base_level, t->level_count, t->base_slice, t->slice_count,
	    t->desc.has_swizzle != 0u, t->desc.swizzle_rgba);
	return t;
}

void
az_tex_retain(az_tex_t *tex)
{
	if (tex != NULL) {
		atomic_fetch_add_explicit(&tex->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_tex_release(az_tex_t *tex)
{
	if (tex == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&tex->ref_count, 1u, memory_order_acq_rel) != 1u) {
		return;
	}
	az_dev_t *dev = tex->dev;
	if (tex->upright && !tex->parent_tex) {
		atomic_fetch_sub_explicit(&dev->rotated_textures, 1u, memory_order_relaxed);
		az_tex_release(tex->upright);
	}
	if (tex->parent_tex != NULL) {
		az_tex_release(tex->parent_tex);
	} else if (tex->parent_buf != NULL) {
		az_buf_release(tex->parent_buf);
	} else if (tex->iosurf_slot >= 0 || tex->surf_release_fn != NULL ||
	    (tex->owns_bo && tex->owned_bo.kind == AZ_BO_IOSURFACE)) {
		az_iosurf_release_shared(dev, tex->iosurf_slot, tex->owns_bo ? &tex->owned_bo : NULL, false);
		if (tex->surf_release_fn != NULL) {
			tex->surf_release_fn(tex->surf_release_ctx, NULL, 0ULL);
		}
	} else if (dev != NULL && tex->owns_bo) {
		if (tex->tracked_bytes) {
			atomic_fetch_sub_explicit(&dev->allocated_bytes, tex->owned_bo.size, memory_order_relaxed);
		}
		pthread_mutex_lock(&dev->lock);
		const uint32_t latest = dev->submitted_fence;
		pthread_mutex_unlock(&dev->lock);
		az_dev_recycle_bo(dev, &tex->owned_bo, latest);
	}
	free(tex);
}

void
az_tex_get_desc(const az_tex_t *tex, az_tex_desc_t *out_desc)
{
	if (tex != NULL && out_desc != NULL) {
		*out_desc = tex->desc;
	}
}

uint64_t
az_tex_allocated_bytes(const az_tex_t *tex)
{
	return (tex != NULL) ? tex->layout.total_size : 0ULL;
}

uint32_t
az_tex_bytes_per_row(const az_tex_t *tex)
{
	return (tex != NULL) ? tex->layout.mips[0].row_bytes : 0u;
}

uint64_t
az_tex_gpu_resource_id(const az_tex_t *tex)
{
	return (tex != NULL) ? tex->resource_id : 0ULL;
}

static inline bool
az_tex_staging_r2d_bpp_ok(uint32_t bpp)
{
	return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

static uint32_t
az_tex_max_gpu_fence(const az_tex_t *tex, bool is_upload)
{
	uint32_t need_f = atomic_load_explicit(&((az_tex_t *)tex)->last_gpu_fence, memory_order_acquire);
	if (tex->upright) {
		const uint32_t f = atomic_load_explicit(&tex->upright->last_gpu_fence, memory_order_acquire);
		if (f && (!need_f || (int32_t)(f - need_f) > 0)) need_f = f;
	}
	if (tex->parent_tex != NULL) {
		const uint32_t pf = atomic_load_explicit(&tex->parent_tex->last_gpu_fence, memory_order_acquire);
		if (pf != 0u && (need_f == 0u || (int32_t)(pf - need_f) > 0)) {
			need_f = pf;
		}
	}
	if (tex->parent_buf != NULL) {
		const uint32_t bf = atomic_load_explicit(&tex->parent_buf->last_gpu_fence, memory_order_acquire);
		if (bf != 0u && (need_f == 0u || (int32_t)(bf - need_f) > 0)) {
			need_f = bf;
		}
	}
	if (!is_upload && tex->iosurf_slot >= 0 && need_f == 0u && tex->dev != NULL) {
		pthread_mutex_lock(&tex->dev->lock);
		need_f = tex->dev->submitted_fence;
		pthread_mutex_unlock(&tex->dev->lock);
	}
	return need_f;
}

bool
az_dev_take_pending_tex_uploads(az_dev_t *dev, az_pending_tex_upload_t **out_head)
{
	if (out_head != NULL) *out_head = NULL;
	if (dev == NULL || out_head == NULL) {
		return false;
	}
	pthread_mutex_lock(&dev->tex_upload_lock);
	if (dev->tex_upload_head == NULL) {
		pthread_mutex_unlock(&dev->tex_upload_lock);
		return false;
	}
	*out_head = dev->tex_upload_head;
	dev->tex_upload_head = NULL;
	dev->tex_upload_tail = NULL;
	dev->tex_upload_queued = 0u;
	dev->tex_upload_bytes = 0ULL;
	atomic_store_explicit(&dev->pending_tex_upload_cnt, 0u, memory_order_release);
	atomic_fetch_add_explicit(&dev->tex_upload_draining, 1u, memory_order_acq_rel);
	pthread_mutex_unlock(&dev->tex_upload_lock);
	return true;
}

void
az_dev_finish_drained_tex_uploads(az_dev_t *dev, az_pending_tex_upload_t *head, uint32_t fence, bool dec_draining)
{
	if (dev == NULL) {
		return;
	}
	for (az_pending_tex_upload_t *n = head; n != NULL; n = n->next) {
		if (n->tex != NULL) {
			if (fence != 0u) {
				az_fence_store_max(&n->tex->last_gpu_fence, fence);
				if (n->tex->parent_tex != NULL) {
					az_fence_store_max(&n->tex->parent_tex->last_gpu_fence, fence);
				}
				if (n->tex->parent_buf != NULL) {
					az_fence_store_max(&n->tex->parent_buf->last_gpu_fence, fence);
				}
			}
			atomic_fetch_sub_explicit(&n->tex->pending_upload_count, 1u, memory_order_acq_rel);
		}
	}
	if (dec_draining) {
		pthread_mutex_lock(&dev->tex_upload_lock);
		const uint32_t prev_d = atomic_load_explicit(&dev->tex_upload_draining, memory_order_acquire);
		if (prev_d > 0u) {
			if (atomic_fetch_sub_explicit(&dev->tex_upload_draining, 1u, memory_order_acq_rel) == 1u) {
				pthread_cond_broadcast(&dev->tex_upload_cond);
			}
		}
		pthread_mutex_unlock(&dev->tex_upload_lock);
	}

	while (head != NULL) {
		az_pending_tex_upload_t *next = head->next;
		if (head->staging_bo.handle != 0u) {
			az_dev_recycle_bo(dev, &head->staging_bo, fence);
		}
		if (head->tex != NULL) {
			az_tex_release(head->tex);
		}
		free(head);
		head = next;
	}
}

void
az_dev_replay_tex_uploads_cpu(az_dev_t *dev, az_tex_t *tex)
{
	if (dev == NULL || tex == NULL) {
		return;
	}
	bool waited_drain = false;
	az_pending_tex_upload_t *mine_head = NULL;
	az_pending_tex_upload_t *mine_tail = NULL;

	pthread_mutex_lock(&dev->tex_upload_lock);
	while (atomic_load_explicit(&dev->tex_upload_draining, memory_order_acquire) > 0u) {
		waited_drain = true;
		pthread_cond_wait(&dev->tex_upload_cond, &dev->tex_upload_lock);
	}
	az_pending_tex_upload_t **pp = &dev->tex_upload_head;
	az_pending_tex_upload_t *prev = NULL;
	while (*pp != NULL) {
		az_pending_tex_upload_t *cur = *pp;
		const bool match = (cur->tex == tex) ||
		    (tex->bo_handle != 0u && cur->tex != NULL && cur->tex->bo_handle == tex->bo_handle);
		if (match) {
			*pp = cur->next;
			if (dev->tex_upload_tail == cur) {
				dev->tex_upload_tail = prev;
			}
			cur->next = NULL;
			if (mine_tail != NULL) {
				mine_tail->next = cur;
			} else {
				mine_head = cur;
			}
			mine_tail = cur;
			if (dev->tex_upload_queued > 0u) dev->tex_upload_queued--;
			if (dev->tex_upload_bytes >= cur->staging_bo.size) {
				dev->tex_upload_bytes -= cur->staging_bo.size;
			} else {
				dev->tex_upload_bytes = 0ULL;
			}
			atomic_fetch_sub_explicit(&dev->pending_tex_upload_cnt, 1u, memory_order_acq_rel);
		} else {
			prev = cur;
			pp = &cur->next;
		}
	}
	pthread_mutex_unlock(&dev->tex_upload_lock);

	if (waited_drain) {
		const uint32_t post_f = az_tex_max_gpu_fence(tex, false);
		if (post_f != 0u && !az_dev_probe_fence_nowait(dev, post_f)) {
			atomic_fetch_add_explicit(&dev->wait_fence_xfer, 1ULL, memory_order_relaxed);
			(void)az_dev_wait_fence(dev, post_f, 1000u);
		}
	}
	if (mine_head == NULL) {
		return;
	}
	const uint32_t f_before = az_tex_max_gpu_fence(tex, false);
	if (f_before != 0u && !az_dev_probe_fence_nowait(dev, f_before)) {
		atomic_fetch_add_explicit(&dev->wait_fence_xfer, 1ULL, memory_order_relaxed);
		(void)az_dev_wait_fence(dev, f_before, 1000u);
	}
	az_cpu_read_barrier();

	while (mine_head != NULL) {
		az_pending_tex_upload_t *n = mine_head;
		mine_head = n->next;
		if (n->tex != NULL && n->tex->cpu_ptr != NULL && n->staging_bo.cpu_ptr != NULL) {
			uint8_t *tex_base = (uint8_t *)n->tex->cpu_ptr + n->dst_plane_off;
			const uint8_t *src_base = (const uint8_t *)n->staging_bo.cpu_ptr;
			const uint64_t src_img = (uint64_t)n->src_row_bytes * (uint64_t)n->h_blk;
			for (uint32_t z = 0u; z < n->depth; z++) {
				const uint64_t dst_z_off = (uint64_t)(n->z_origin + z) * n->dst_slice_bytes;
				const uint64_t src_z_off = (uint64_t)z * src_img;
				for (uint32_t row = 0u; row < n->h_blk; row++) {
					uint8_t *dst_p = tex_base + dst_z_off +
					    (uint64_t)(n->y_blk + row) * n->dst_row_bytes +
					    (uint64_t)n->x_blk * n->block_bytes;
					const uint8_t *src_p = src_base + src_z_off +
					    (uint64_t)row * n->src_row_bytes;
					memcpy(dst_p, src_p, n->row_copy);
				}
			}
		}
		if (n->staging_bo.handle != 0u) {
			az_dev_recycle_bo(dev, &n->staging_bo, 0u);
		}
		if (n->tex != NULL) {
			atomic_fetch_sub_explicit(&n->tex->pending_upload_count, 1u, memory_order_acq_rel);
			az_tex_release(n->tex);
		}
		free(n);
	}
	az_cpu_write_barrier();
}

static bool
az_tex_try_enqueue_async_upload(az_tex_t *tex, const az_region_3d_t *region, uint32_t level, uint32_t slice,
    const void *user_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image)
{
	az_dev_t *dev = tex->dev;
	if (dev == NULL || tex->upright != NULL || tex->is_memoryless ||
	    tex->parent_buf != NULL || tex->desc.sample_count > 1u ||
	    tex->bo_handle == 0u || tex->iova == 0ULL) {
		return false;
	}
	const az_tex_mip_layout_t *mip = &tex->layout.mips[level];
	const az_fmt_info_t *f = &tex->layout.fmt;
	if (f->pvrtc_bpp != 0u || f->block_w == 0u || f->block_h == 0u || f->block_bytes == 0u) {
		return false;
	}
	const uint32_t x_blk = region->x / f->block_w;
	const uint32_t y_blk = region->y / f->block_h;
	const uint32_t w_blk = (region->width + f->block_w - 1u) / f->block_w;
	const uint32_t h_blk = (region->height + f->block_h - 1u) / f->block_h;
	const uint64_t row_copy64 = (uint64_t)w_blk * (uint64_t)f->block_bytes;
	if (row_copy64 == 0ULL || row_copy64 > 0x00ffffffULL || h_blk == 0u || region->depth == 0u) {
		return false;
	}
	const uint32_t row_copy = (uint32_t)row_copy64;
	const uint64_t slice_stride = az_a740_tex_slice_stride(&tex->layout, level,
	    tex->desc.texture_type == AZ_MTL_TEX_3D);
	const uint64_t dst_plane_off = mip->offset + (uint64_t)slice * slice_stride;
	const uint64_t dst_plane_iova = tex->iova + dst_plane_off;

	/* 优先 A740 R2D 硬件矩形拷（守卫 GRAS_2D_DST_BR 14-bit 上限与单批 3D depth）；非规则/压缩且满足 4B 对齐走 CP_MEMCPY；都不满足则交回同步回退 */
	const bool can_r2d = !f->is_compressed && az_tex_staging_r2d_bpp_ok(f->block_bytes) &&
	    region->depth <= 64u &&
	    ((uint64_t)x_blk + (uint64_t)w_blk <= 16384ULL) &&
	    ((uint64_t)y_blk + (uint64_t)h_blk <= 16384ULL) &&
	    (dst_plane_iova & 63ULL) == 0ULL && (mip->row_bytes & 63u) == 0u &&
	    (slice_stride & 63ULL) == 0ULL && mip->row_bytes <= 0x00ffffffu;
	const uint64_t total_rows = (uint64_t)h_blk * (uint64_t)region->depth;
	const bool can_cp = !can_r2d &&
	    ((row_copy & 3u) == 0u) && ((mip->row_bytes & 3u) == 0u) &&
	    (((dst_plane_iova + (uint64_t)x_blk * f->block_bytes) & 3ULL) == 0ULL) &&
	    ((slice_stride & 3ULL) == 0ULL) && total_rows <= 1024ULL;
	if (!can_r2d && !can_cp) {
		return false;
	}

	const uint32_t src_row_bytes = can_r2d ? ((row_copy + 63u) & ~63u) : row_copy;
	const uint64_t src_img = (uint64_t)src_row_bytes * (uint64_t)h_blk;
	if (src_img == 0ULL || src_img > AZ_TEX_STAGING_SINGLE_MAX / (uint64_t)region->depth) {
		return false;
	}
	const uint64_t staging_bytes = src_img * (uint64_t)region->depth;
	if (staging_bytes == 0ULL || staging_bytes > AZ_TEX_STAGING_SINGLE_MAX) {
		return false;
	}

	/* 先检查队列容量上限，防内存暴涨 */
	pthread_mutex_lock(&dev->tex_upload_lock);
	const bool queue_full = (dev->tex_upload_queued >= AZ_TEX_STAGING_MAX_QUEUE) ||
	    (dev->tex_upload_bytes + staging_bytes > AZ_TEX_STAGING_MAX_BYTES);
	pthread_mutex_unlock(&dev->tex_upload_lock);
	if (queue_full) {
		return false;
	}

	az_pending_tex_upload_t *node = (az_pending_tex_upload_t *)calloc(1, sizeof(*node));
	if (node == NULL) {
		return false;
	}
	if (az_dev_acquire_bo(dev, staging_bytes, &node->staging_bo) != 0 ||
	    node->staging_bo.cpu_ptr == NULL || node->staging_bo.handle == 0u) {
		if (node->staging_bo.handle != 0u) {
			az_dev_recycle_bo(dev, &node->staging_bo, 0u);
		}
		free(node);
		return false;
	}

	const uint64_t src_stride = (bytes_per_row != 0ULL) ? bytes_per_row : (uint64_t)row_copy;
	const uint64_t usr_img = (bytes_per_image != 0ULL) ? bytes_per_image : src_stride * h_blk;
	uint8_t *stg_base = (uint8_t *)node->staging_bo.cpu_ptr;
	for (uint32_t z = 0u; z < region->depth; z++) {
		const uint64_t stg_z = (uint64_t)z * src_img;
		const uint64_t usr_z = (uint64_t)z * usr_img;
		for (uint32_t row = 0u; row < h_blk; row++) {
			memcpy(stg_base + stg_z + (uint64_t)row * src_row_bytes,
			    (const uint8_t *)user_bytes + usr_z + (uint64_t)row * src_stride,
			    row_copy);
		}
	}
	az_cpu_write_barrier();

	node->tex = tex;
	node->dst_plane_iova = dst_plane_iova;
	node->dst_plane_off = dst_plane_off;
	node->dst_slice_bytes = slice_stride;
	node->dst_row_bytes = mip->row_bytes;
	node->src_row_bytes = src_row_bytes;
	node->row_copy = row_copy;
	node->x_blk = x_blk;
	node->y_blk = y_blk;
	node->w_blk = w_blk;
	node->h_blk = h_blk;
	node->z_origin = region->z;
	node->depth = region->depth;
	node->block_bytes = f->block_bytes;
	node->use_r2d = can_r2d ? 1u : 0u;
	node->next = NULL;

	az_tex_retain(tex);
	atomic_fetch_add_explicit(&tex->pending_upload_count, 1u, memory_order_acq_rel);

	pthread_mutex_lock(&dev->tex_upload_lock);
	if (dev->tex_upload_queued >= AZ_TEX_STAGING_MAX_QUEUE ||
	    dev->tex_upload_bytes + node->staging_bo.size > AZ_TEX_STAGING_MAX_BYTES) {
		pthread_mutex_unlock(&dev->tex_upload_lock);
		atomic_fetch_sub_explicit(&tex->pending_upload_count, 1u, memory_order_acq_rel);
		az_dev_recycle_bo(dev, &node->staging_bo, 0u);
		az_tex_release(tex);
		free(node);
		return false;
	}
	if (dev->tex_upload_tail != NULL) {
		dev->tex_upload_tail->next = node;
	} else {
		dev->tex_upload_head = node;
	}
	dev->tex_upload_tail = node;
	dev->tex_upload_queued++;
	dev->tex_upload_bytes += node->staging_bo.size;
	atomic_fetch_add_explicit(&dev->pending_tex_upload_cnt, 1u, memory_order_release);
	pthread_mutex_unlock(&dev->tex_upload_lock);

	atomic_fetch_add_explicit(&dev->tex_upload_staged, 1ULL, memory_order_relaxed);
	return true;
}

static int
az_tex_xfer_region(az_tex_t *tex, const az_region_3d_t *region, uint32_t level, uint32_t slice,
    void *user_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image, bool is_upload)
{
	if (tex == NULL || region == NULL || user_bytes == NULL ||
	    level >= tex->layout.mip_count) {
		return -EINVAL;
	}
	if (tex->is_memoryless) {
		if (az_tex_ensure_backing_bo(tex) != 0) {
			return -ENOMEM;
		}
	}
	if (tex->cpu_ptr == NULL) {
		return -EINVAL;
	}
	const az_tex_mip_layout_t *mip = &tex->layout.mips[level];
	const az_fmt_info_t *f = &tex->layout.fmt;
	if (region->width == 0u || region->height == 0u || region->depth == 0u ||
	    region->x > mip->width || region->width > mip->width - region->x ||
	    region->y > mip->height || region->height > mip->height - region->y ||
	    region->z > mip->depth || region->depth > mip->depth - region->z) {
		return -EINVAL;
	}
	/* 逐资源精准 Fence 同步：
	 *   - 空闲纹理 (idle 且无待排空 staging)：直接零拷贝 CPU memcpy，0 wait_fence；
	 *   - 在飞纹理 replaceRegion：优先入异步 Staging BO 队列（0 wait_fence），下个 CommandBuffer 头部由 GPU FIFO 拷入；
	 *   - getBytes 或超大/队列满回退：等待 GPU 完工并按序 CPU 回放本纹理所有待提交 staging，保证 100% 强一致。 */
	if (tex->dev != NULL) {
		const uint32_t need_f = az_tex_max_gpu_fence(tex, is_upload);
		const bool gpu_busy = (need_f != 0u && !az_dev_probe_fence_nowait(tex->dev, need_f));
		const bool has_pending_any =
		    (atomic_load_explicit(&tex->pending_upload_count, memory_order_acquire) != 0u) ||
		    (atomic_load_explicit(&tex->dev->pending_tex_upload_cnt, memory_order_acquire) != 0u) ||
		    (atomic_load_explicit(&tex->dev->tex_upload_draining, memory_order_acquire) != 0u);
		if (is_upload && (gpu_busy || atomic_load_explicit(&tex->pending_upload_count, memory_order_acquire) != 0u)) {
			if (az_tex_try_enqueue_async_upload(tex, region, level, slice,
			    user_bytes, bytes_per_row, bytes_per_image)) {
				return 0;
			}
		}
		if (gpu_busy) {
			atomic_fetch_add_explicit(&tex->dev->wait_fence_xfer, 1ULL, memory_order_relaxed);
			const int rc = az_dev_wait_fence(tex->dev, need_f, 1000u);
			if (tex->upright && rc) return rc;
		}
		if (has_pending_any) {
			az_dev_replay_tex_uploads_cpu(tex->dev, tex);
		}
	}
	if (!is_upload) {
		az_cpu_read_barrier();
	}

	/* CPU transfers address the canonical surface too. A partial upload must
	 * preserve pixels outside its region for a subsequent Load or alias. */
	if (tex->upright) {
		const az_tex_t *u = tex->upright;
		const size_t bpp = u->layout.fmt.block_bytes;
		const size_t row = bytes_per_row ? bytes_per_row : (size_t)region->width * bpp;
		if (!u->cpu_ptr || slice || level || row < (size_t)region->width * bpp ||
		    row > SIZE_MAX / region->height) return -EINVAL;
		for (uint32_t y = 0; y < region->height; ++y) {
			for (uint32_t x = 0; x < region->width; ++x) {
				const uint32_t sx = region->x + x, sy = region->y + y;
				uint32_t dx, dy;
				switch (tex->desc.rotation) {
				case AZ_R2D_ROTATE_90: dx = sy; dy = mip->width - 1u - sx; break;
				case AZ_R2D_ROTATE_180: dx = mip->width - 1u - sx; dy = mip->height - 1u - sy; break;
				default: dx = mip->height - 1u - sy; dy = sx; break;
				}
				uint8_t *pixel = (uint8_t *)u->cpu_ptr + (size_t)dy * u->layout.mips[0].row_bytes + dx * bpp;
				uint8_t *user = (uint8_t *)user_bytes + y * row + x * bpp;
				if (is_upload) memcpy(pixel, user, bpp);
				else memcpy(user, pixel, bpp);
			}
		}
		if (is_upload) az_cpu_write_barrier();
		return 0;
	}

	if (f->pvrtc_bpp != 0u) {
		if (!is_upload) {
			return -ENOTSUP;
		}
		const uint64_t slice_stride = az_a740_tex_slice_stride(&tex->layout, level,
		    tex->desc.texture_type == AZ_MTL_TEX_3D);
		const uint64_t lvl_bytes = az_pvrtc_level_bytes(region->width, region->height, f->pvrtc_bpp);
		const uint64_t src_img = (bytes_per_image != 0ULL) ? bytes_per_image : lvl_bytes;
		uint8_t *tex_base = (uint8_t *)tex->cpu_ptr + mip->offset + (uint64_t)slice * slice_stride;
		const bool opaque_rgb = (f->has_alpha == 0u);
		for (uint32_t z = 0u; z < region->depth; z++) {
			uint8_t *dst_z = tex_base + (uint64_t)(region->z + z) * slice_stride +
			    (uint64_t)region->y * mip->row_bytes + (uint64_t)region->x * 4ULL;
			const uint8_t *src_z = (const uint8_t *)user_bytes + (uint64_t)z * src_img;
			az_pvrtc_decode_rgba8(src_z, region->width, region->height,
			    f->pvrtc_bpp, opaque_rgb, dst_z, mip->row_bytes);
		}
		az_cpu_write_barrier();
		return 0;
	}

	const uint32_t x_blk = region->x / f->block_w;
	const uint32_t y_blk = region->y / f->block_h;
	const uint32_t w_blk = (region->width + f->block_w - 1u) / f->block_w;
	const uint32_t h_blk = (region->height + f->block_h - 1u) / f->block_h;
	const size_t row_copy = (size_t)w_blk * (size_t)f->block_bytes;
	const uint64_t src_stride = (bytes_per_row != 0ULL) ? bytes_per_row : (uint64_t)row_copy;
	const uint64_t src_img = (bytes_per_image != 0ULL) ? bytes_per_image : src_stride * h_blk;

	const uint64_t slice_stride = az_a740_tex_slice_stride(&tex->layout, level,
	    tex->desc.texture_type == AZ_MTL_TEX_3D);
	uint8_t *tex_base = (uint8_t *)tex->cpu_ptr + mip->offset + (uint64_t)slice * slice_stride;
	for (uint32_t z = 0; z < region->depth; z++) {
		const uint64_t dst_z_off = (uint64_t)(region->z + z) * mip->slice_bytes;
		const uint64_t usr_z_off = (uint64_t)z * src_img;
		for (uint32_t row = 0; row < h_blk; row++) {
			uint8_t *tex_p = tex_base + dst_z_off +
			    (uint64_t)(y_blk + row) * mip->row_bytes + (uint64_t)x_blk * f->block_bytes;
			uint8_t *usr_p = (uint8_t *)user_bytes + usr_z_off + (uint64_t)row * src_stride;
			if (is_upload) {
				memcpy(tex_p, usr_p, row_copy);
			} else {
				memcpy(usr_p, tex_p, row_copy);
			}
		}
	}
	if (is_upload) {
		az_cpu_write_barrier();
	}
	return 0;
}

int
az_tex_replace_region(az_tex_t *tex, const az_region_3d_t *region, uint32_t level, uint32_t slice,
    const void *src_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image)
{
	return az_tex_xfer_region(tex, region, level, slice, (void *)(uintptr_t)src_bytes,
	    bytes_per_row, bytes_per_image, true);
}

int
az_tex_get_bytes(az_tex_t *tex, void *dst_bytes, uint64_t bytes_per_row, uint64_t bytes_per_image,
    const az_region_3d_t *region, uint32_t level, uint32_t slice)
{
	return az_tex_xfer_region(tex, region, level, slice, dst_bytes,
	    bytes_per_row, bytes_per_image, false);
}

int
az_tex_plan_bytes(const az_dev_t *dev, const az_tex_desc_t *desc, uint64_t *out_size, uint64_t *out_align)
{
	(void)dev;
	if (desc == NULL || out_size == NULL) {
		return -EINVAL;
	}
	az_tex_layout_t layout;
	int rc = az_a740_calc_tex_layout(desc, &layout);
	if (rc != 0) {
		return rc;
	}
	*out_size = layout.total_size;
	if (out_align != NULL) {
		*out_align = 4096ULL;
	}
	return 0;
}

/* ---- Sampler & DepthStencil ---- */

az_samp_t *
az_samp_create(az_dev_t *dev, const az_samp_desc_t *desc)
{
	if (dev == NULL || desc == NULL) {
		return NULL;
	}
	az_samp_t *s = (az_samp_t *)calloc(1, sizeof(*s));
	if (s == NULL) {
		return NULL;
	}
	atomic_init(&s->ref_count, 1u);
	s->dev = dev;
	s->desc = *desc;
	s->resource_id = atomic_fetch_add_explicit(&dev->next_resource_id, 1ULL, memory_order_relaxed);
	az_a740_pack_samp_desc(s->hw_desc, &s->desc, 0.0f, 0.0f, false);
	return s;
}

void
az_samp_retain(az_samp_t *samp)
{
	if (samp != NULL) {
		atomic_fetch_add_explicit(&samp->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_samp_release(az_samp_t *samp)
{
	if (samp == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&samp->ref_count, 1u, memory_order_acq_rel) == 1u) {
		free(samp);
	}
}

uint64_t
az_samp_gpu_resource_id(const az_samp_t *samp)
{
	return (samp != NULL) ? samp->resource_id : 0ULL;
}

az_ds_t *
az_ds_create(az_dev_t *dev, const az_ds_desc_t *desc)
{
	if (dev == NULL || desc == NULL) {
		return NULL;
	}
	az_ds_t *ds = (az_ds_t *)calloc(1, sizeof(*ds));
	if (ds == NULL) {
		return NULL;
	}
	atomic_init(&ds->ref_count, 1u);
	ds->dev = dev;
	ds->desc = *desc;
	return ds;
}

void
az_ds_retain(az_ds_t *ds)
{
	if (ds != NULL) {
		atomic_fetch_add_explicit(&ds->ref_count, 1u, memory_order_relaxed);
	}
}

void
az_ds_release(az_ds_t *ds)
{
	if (ds == NULL) {
		return;
	}
	if (atomic_fetch_sub_explicit(&ds->ref_count, 1u, memory_order_acq_rel) == 1u) {
		free(ds);
	}
}

#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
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

/* Timed pairs read the very same two byte strings, alternating the order.
 * Report after releasing the device lock through the regular queue counter. */
static _Thread_local struct {
	uint64_t comparisons, cpu_bytes, mapped_bytes, sampled_bytes;
	uint64_t cpu_ticks[2], mapped_ticks[2];
	uint32_t samples[2], mismatch, phase;
} shader_cmp;

void
az_shader_report_compares(void)
{
	if (!az_metal_diag_enabled()) {
		return;
	}
	fprintf(stderr, "[az-shader-compare][%s:%d] n=%llu cpu_bytes=%llu mapped_bytes=%llu "
	    "sample_bytes=%llu pairs=%u,%u cpu_ticks=%llu,%llu mapped_ticks=%llu,%llu mismatch=%u\n",
	    getprogname(), (int)getpid(), (unsigned long long)shader_cmp.comparisons,
	    (unsigned long long)shader_cmp.cpu_bytes, (unsigned long long)shader_cmp.mapped_bytes,
	    (unsigned long long)shader_cmp.sampled_bytes, shader_cmp.samples[0], shader_cmp.samples[1],
	    (unsigned long long)shader_cmp.cpu_ticks[0], (unsigned long long)shader_cmp.cpu_ticks[1],
	    (unsigned long long)shader_cmp.mapped_ticks[0], (unsigned long long)shader_cmp.mapped_ticks[1],
	    shader_cmp.mismatch);
	uint32_t phase = shader_cmp.phase;
	memset(&shader_cmp, 0, sizeof(shader_cmp));
	shader_cmp.phase = phase;
}

static bool
az_timed_shader_equal(const void *stored, const void *code, uint32_t length, uint64_t *ticks)
{
	uint64_t start = mach_absolute_time();
	atomic_signal_fence(memory_order_seq_cst);
	bool equal = !memcmp(stored, code, length);
	atomic_signal_fence(memory_order_seq_cst);
	*ticks += mach_absolute_time() - start;
	return equal;
}
#endif

/* A shader can die while its old upload is still resident. Check every byte,
 * including constant data, against an owned copy in ordinary CPU memory. */
static bool
az_shader_bo_matches(az_shader_bo_entry_t *e, const void *key, const uint32_t *code,
    uint32_t length, uint32_t scratch, bool per_wave)
{
	if (!e->in_use || e->key != key || e->bin_bytes != length || e->word0 != code[0] ||
	    e->requested_pvtmem != scratch || e->requested_per_wave != per_wave) return false;
#if defined(__APPLE__) && !defined(AZ_HOST_TEST)
	if (az_metal_diag_enabled()) {
		++shader_cmp.comparisons;
		if (e->compare_code) {
			shader_cmp.cpu_bytes += length;
			if (!(++shader_cmp.phase & 255u)) {
				unsigned order = (shader_cmp.phase >> 8) & 1u;
				bool mapped, cpu;
				if (order == 0u) {
					cpu = az_timed_shader_equal(e->compare_code, code, length, &shader_cmp.cpu_ticks[order]);
					mapped = az_timed_shader_equal(e->bo.cpu_ptr, code, length, &shader_cmp.mapped_ticks[order]);
				} else {
					mapped = az_timed_shader_equal(e->bo.cpu_ptr, code, length, &shader_cmp.mapped_ticks[order]);
					cpu = az_timed_shader_equal(e->compare_code, code, length, &shader_cmp.cpu_ticks[order]);
				}
				++shader_cmp.samples[order];
				shader_cmp.sampled_bytes += length;
				if (cpu != mapped) {
					++shader_cmp.mismatch;
					free(e->compare_code);
					e->compare_code = NULL;
				}
				return mapped;
			}
		} else shader_cmp.mapped_bytes += length;
	}
#endif
	return memcmp(e->compare_code ? (const void *)e->compare_code : e->bo.cpu_ptr, code, length) == 0;
}

int
az_dev_get_shader_bo(az_dev_t *dev, const void *key, const uint32_t *bin_words, uint32_t bin_bytes,
    uint32_t pvtmem_size, bool pvtmem_per_wave,
    uint64_t *out_bin_iova, uint32_t *out_bin_handle,
    uint64_t *out_pvt_iova, uint32_t *out_pvt_handle,
    uint32_t *out_per_fiber, uint32_t *out_per_sp)
{
	if (dev == NULL || key == NULL || bin_words == NULL || bin_bytes < sizeof(*bin_words)) {
		return -EINVAL;
	}
	const uint32_t w0 = bin_words[0];
	pthread_mutex_lock(&dev->lock);

	if (dev->dummy_pvtmem_bo.handle == 0u) {
		int rc = az_bo_alloc(&dev->gpu, 4096ULL, true, &dev->dummy_pvtmem_bo);
		if (rc != 0) {
			pthread_mutex_unlock(&dev->lock);
			return rc;
		}
	}

	/* The common rebind checks one candidate. A hint collision or a recycled
	 * object address falls through to the ordinary fully associative lookup. */
	const uintptr_t address = (uintptr_t)key;
	const unsigned bucket = (unsigned)((address >> 4) ^ (address >> 12)) % AZ_SHADER_BO_CACHE_CAP;
	const unsigned hint = dev->shader_bo_hint[bucket];
	az_shader_bo_entry_t *dst;
	if (hint && az_shader_bo_matches(&dev->shader_bos[hint-1u], key, bin_words, bin_bytes,
	    pvtmem_size, pvtmem_per_wave)) {
		dst = &dev->shader_bos[hint-1u];
		goto found;
	}
	int free_idx = -1;
	int oldest_idx = 0;
	uint64_t oldest_tick = UINT64_MAX;
	for (uint32_t i = 0; i < AZ_SHADER_BO_CACHE_CAP; i++) {
		az_shader_bo_entry_t *e = &dev->shader_bos[i];
		if (i+1u != hint && az_shader_bo_matches(e, key, bin_words, bin_bytes, pvtmem_size, pvtmem_per_wave)) {
			dev->shader_bo_hint[bucket] = (uint16_t)(i+1u);
			dst = e;
			goto found;
		}
		if (!e->in_use && free_idx < 0) {
			free_idx = (int)i;
		} else if (e->in_use && e->lru_tick < oldest_tick) {
			oldest_tick = e->lru_tick;
			oldest_idx = (int)i;
		}
	}

	int slot = free_idx;
	if (slot < 0) {
		slot = oldest_idx;
		const uint32_t f = dev->submitted_fence;
		const bool has_queued = (dev->enqueued_submit_seq > dev->drained_submit_seq);
		const bool fence_ok = (f == 0u) || az_dev_probe_fence_locked(dev, f);
		az_shader_bo_entry_t *old = &dev->shader_bos[slot];
		if (fence_ok && !has_queued) {
			az_bo_destroy(&dev->gpu, &old->bo);
			if (old->pvtmem_bo.handle != 0u) {
				az_bo_destroy(&dev->gpu, &old->pvtmem_bo);
			}
		} else {
			/* 零同步 wait_fence：旧 Shader/PvtMem BO 直接交异步延迟队列待 GPU 完工回收 */
			az_dev_defer_bo_destroy_locked(dev, &old->bo, f);
			if (old->pvtmem_bo.handle != 0u) {
				az_dev_defer_bo_destroy_locked(dev, &old->pvtmem_bo, f);
			}
		}
		free(old->compare_code);
		memset(old, 0, sizeof(*old));
	}

	dst = &dev->shader_bos[slot];
	memset(dst, 0, sizeof(*dst));
	int rc = az_bo_alloc(&dev->gpu, az_align_page(bin_bytes), true, &dst->bo);
	if (rc != 0) {
		pthread_mutex_unlock(&dev->lock);
		return rc;
	}
	/* 若有寄存器溢出 pvtmem_size > 0，对齐 Turnip tu_shader.cc 与 A740 硬件 (6 SP, 4096 fibers/SP) */
	if (pvtmem_size > 0u) {
		uint32_t per_fiber = (pvtmem_size + 511u) & ~511u;
		uint32_t pow2 = 512u;
		while (pow2 < per_fiber && pow2 < (1u << 20)) {
			pow2 <<= 1;
		}
		per_fiber = pow2;
		const uint32_t fibers_per_sp = 4096u; /* A740 128*2*16 = 4096 fibers/SP */
		const uint32_t per_sp = ((per_fiber * fibers_per_sp) + 4095u) & ~4095u;
		const uint64_t total_pvt = (uint64_t)per_sp * 6ULL; /* A740 num_sp_cores = 6 */
		rc = az_bo_alloc(&dev->gpu, total_pvt, true, &dst->pvtmem_bo);
		if (rc != 0) {
			az_bo_destroy(&dev->gpu, &dst->bo);
			memset(dst, 0, sizeof(*dst));
			pthread_mutex_unlock(&dev->lock);
			return rc;
		}
		dst->pvtmem_per_fiber = per_fiber;
		dst->pvtmem_per_sp = per_sp;
	}

	if (bin_bytes <= AZ_SHADER_COMPARE_MAX_BYTES) {
		dst->compare_code = malloc(bin_bytes);
		if (dst->compare_code) memcpy(dst->compare_code, bin_words, bin_bytes);
	}
	memcpy(dst->bo.cpu_ptr, dst->compare_code ? dst->compare_code : bin_words, bin_bytes);
	az_cpu_write_barrier();
	dst->key = key;
	dst->bin_bytes = bin_bytes;
	dst->word0 = w0;
	dst->requested_pvtmem = pvtmem_size;
	dst->requested_per_wave = pvtmem_per_wave;
	dst->in_use = true;
	dev->shader_bo_hint[bucket] = (uint16_t)(slot+1);

found:
	dst->lru_tick = ++dev->alloc_seq;
	*out_bin_iova = dst->bo.iova;
	*out_bin_handle = dst->bo.handle;
	*out_pvt_iova = (dst->pvtmem_bo.handle != 0u) ? dst->pvtmem_bo.iova : dev->dummy_pvtmem_bo.iova;
	*out_pvt_handle = (dst->pvtmem_bo.handle != 0u) ? dst->pvtmem_bo.handle : dev->dummy_pvtmem_bo.handle;
	*out_per_fiber = dst->pvtmem_per_fiber;
	*out_per_sp = dst->pvtmem_per_sp;
	pthread_mutex_unlock(&dev->lock);
	return 0;
}
