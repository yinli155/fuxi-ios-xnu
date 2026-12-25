/*
 * AdrenoZero-Metal M1 洁净室核心引擎实现
 * 100% 独立自主设计与编写：通过 IOKit 直连 HakiosGPU IOUserClient，使用持久化环形命令缓冲直接发射
 * SM8550 Adreno 740 原生 PM4 Type-7 硬件指令，完全绕过 metal2vulkan / Turnip 翻译层。
 */
#include "az_metal_core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- IOKit 最小 C 声明（规避 iPhoneOS SDK 缺失 IOKitLib.h） ---- */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector,
    const void *inputStruct, size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
    mach_vm_address_t atAddress);

#define AZ_IOMAP_ANYWHERE       0x00000001u

/* ---- HakiosGPU IOUserClient 精确 ABI（对齐 drivers/gpu/hakios.gpu.cpp） ---- */
enum {
	AZ_SEL_GEM_CLOSE        = 0x09u,
	AZ_SEL_GET_PARAM        = 0x40u,
	AZ_SEL_GEM_NEW          = 0x42u,
	AZ_SEL_GEM_INFO         = 0x43u,
	AZ_SEL_GEM_SUBMIT       = 0x46u,
	AZ_SEL_WAIT_FENCE       = 0x47u,
	AZ_SEL_USER_MEMORY      = 0x7du,
	AZ_SEL_SURFACE          = 0x7eu,
};

#define AZ_MSM_PARAM_GPU_ID     0x01u
#define AZ_MSM_PARAM_GMEM_SIZE  0x02u
#define AZ_MSM_PARAM_CHIP_ID    0x03u
#define AZ_MSM_PARAM_GMEM_BASE  0x06u
#define AZ_MSM_INFO_GET_IOVA    1u
#define AZ_MSM_SUBMIT_CMD_BUF   1u

struct az_msm_timespec {
	int64_t seconds;
	int64_t nanoseconds;
};

struct az_msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};

struct az_msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};

struct az_msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};

struct az_msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};

struct az_msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};

struct az_msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};

struct az_msm_wait_fence {
	uint32_t fence, flags;
	struct az_msm_timespec timeout;
	uint32_t queueid;
};

struct az_drm_gem_close {
	uint32_t handle, pad;
};

struct az_hakios_user_memory {
	uint64_t address, size;
	uint32_t handle, flags;
};

struct az_hakios_surface {
	uint32_t surface, handle;
	uint64_t size;
	uint32_t offset, rowBytes;
	uint32_t width, height, pixelFormat, planes;
};

/* ---- SM8550 Adreno 740 原生 PM4 Type-4 / Type-7 编码 ---- */
#define AZ_PM4_WAIT_MEM_WRITES          0x12u
#define AZ_PM4_THREAD_CONTROL           0x17u
#define AZ_PM4_WAIT_FOR_IDLE            0x26u
#define AZ_PM4_CP_BLIT                  0x2cu
#define AZ_PM4_MEM_WRITE                0x3du
#define AZ_PM4_EVENT_WRITE7             0x46u
#define AZ_PM4_MEMCPY                   0x75u

#define AZ_EVENT_CCU_INVALIDATE_DEPTH   0x18u
#define AZ_EVENT_CCU_INVALIDATE_COLOR   0x19u
#define AZ_EVENT_CCU_CLEAN_BLIT_CACHE   0x1au
#define AZ_EVENT_CCU_CLEAN_COLOR        0x21u
#define AZ_EVENT_UNK_40                 0x28u
#define AZ_EVENT_CACHE_FLUSH7           0x32u
#define AZ_EVENT_CACHE_INVALIDATE7      0x33u

#define AZ_BLIT_OP_SCALE                3u
#define AZ_FMT_32_UINT                  75u
#define AZ_R2D_PREAMBLE_MAX_DW          72u
#define AZ_R2D_FILL_MAX_DW              32u
#define AZ_R2D_COPY_MAX_DW              40u
#define AZ_R2D_FLUSH_DW                 8u
#define AZ_R2D_ROW_BYTES                4096u
#define AZ_R2D_ROW_PIXELS               1024u
#define AZ_R2D_MAX_DIM                  16384u

/* 内核上报 SM8550 Adreno 740 CHIP_ID (0x43050a01) */
#define AZ_A740_CHIP_ID                 0x43050a01u

/* 4 MiB 持久化环形命令缓冲（满足 3D/Compute 多 Draw 连续批处理并降低回绕频率），与内核 GPU_SUBMIT_BOS=8192 对齐 */
#define AZ_CMD_RING_BYTES               (4u * 1024u * 1024u)
#define AZ_MAX_SUBMIT_BOS               8192u
/* Adreno 740 SQE 微码 PM4_MEMCPY 单包长度字段 < 20 位 (0x100000 会触发 rbbm=0x800005 int=0x800000 挂起)，
 * 严格按 65536 dwords (256 KiB) 分片，兼顾 SQE 绝对安全与 1080x2400 单次提交 */
#define AZ_MEMCPY_MAX_DW                65536u

static inline uint32_t
az_odd_parity(uint32_t v)
{
	return (uint32_t)((__builtin_parity(v) ^ 1) & 1);
}

static inline uint32_t
az_pm4_type4(uint32_t reg, uint32_t count)
{
	return 0x40000000u |
	       (count & 0x7fu) | (az_odd_parity(count & 0x7fu) << 7) |
	       ((reg & 0x3ffffu) << 8) | (az_odd_parity(reg & 0x3ffffu) << 27);
}

static inline uint32_t
az_pm4_type7(uint32_t opcode, uint32_t count)
{
	return 0x70000000u | (count & 0x7fffu) | (az_odd_parity(count & 0x7fffu) << 15) |
	       ((opcode & 0x7fu) << 16) | (az_odd_parity(opcode & 0x7fu) << 23);
}

static int
az_ioctl(uint32_t conn, uint32_t sel, void *payload, size_t bytes)
{
	size_t out_bytes = bytes;
	kern_return_t kr = IOConnectCallStructMethod(conn, sel, payload, bytes, payload, &out_bytes);
	return kr == KERN_SUCCESS ? 0 : -EIO;
}

static int
az_query_iova(uint32_t conn, uint32_t handle, uint64_t *out_iova)
{
	struct az_msm_gem_info info;
	memset(&info, 0, sizeof(info));
	info.handle = handle;
	info.info = AZ_MSM_INFO_GET_IOVA;
	if (az_ioctl(conn, AZ_SEL_GEM_INFO, &info, sizeof(info)) != 0 || info.value == 0) {
		return -EIO;
	}
	*out_iova = info.value;
	return 0;
}

int
az_gpu_open(az_gpu_t *gpu)
{
	if (gpu == NULL) {
		return -EINVAL;
	}
	memset(gpu, 0, sizeof(*gpu));

	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
	if (svc == 0) {
		return -ENODEV;
	}
	io_connect_t conn = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == 0) {
		return -EACCES;
	}
	gpu->conn = conn;

	/* 读取芯片 ID 与 GMEM 大小（容错非致命） */
	struct az_msm_param p;
	memset(&p, 0, sizeof(p));
	p.param = AZ_MSM_PARAM_CHIP_ID;
	if (az_ioctl(conn, AZ_SEL_GET_PARAM, &p, sizeof(p)) == 0) {
		gpu->chip_id = (uint32_t)p.value;
	}
	memset(&p, 0, sizeof(p));
	p.param = AZ_MSM_PARAM_GMEM_SIZE;
	if (az_ioctl(conn, AZ_SEL_GET_PARAM, &p, sizeof(p)) == 0) {
		gpu->gmem_size = p.value;
	}
	gpu->gmem_base = AZ_A740_DEFAULT_GMEM_BASE;
	memset(&p, 0, sizeof(p));
	p.param = AZ_MSM_PARAM_GMEM_BASE;
	if (az_ioctl(conn, AZ_SEL_GET_PARAM, &p, sizeof(p)) == 0 && p.value != 0ULL) {
		gpu->gmem_base = p.value;
	}

	/* 预分配单块 4 MiB 持久化 PM4 环形命令缓冲，后续每笔提交 0 次分配 */
	if (az_bo_alloc(gpu, AZ_CMD_RING_BYTES, true, &gpu->cmd_bo) != 0) {
		IOServiceClose(conn);
		memset(gpu, 0, sizeof(*gpu));
		return -ENOMEM;
	}
	gpu->cmd_cap_dw = AZ_CMD_RING_BYTES / 4u;
	gpu->cmd_head_dw = 0u;
	gpu->last_fence = 0u;
	return 0;
}

void
az_gpu_close(az_gpu_t *gpu)
{
	if (gpu == NULL || gpu->conn == 0) {
		return;
	}
	if (gpu->last_fence != 0u) {
		(void)az_gpu_wait_fence(gpu, gpu->last_fence, 1000u);
	}
	az_bo_destroy(gpu, &gpu->cmd_bo);
	IOServiceClose(gpu->conn);
	memset(gpu, 0, sizeof(*gpu));
}

int
az_bo_alloc(az_gpu_t *gpu, uint64_t size, bool map_cpu, az_bo_t *out_bo)
{
	if (gpu == NULL || gpu->conn == 0 || out_bo == NULL || size == 0) {
		return -EINVAL;
	}
	memset(out_bo, 0, sizeof(*out_bo));

	struct az_msm_gem_new req;
	memset(&req, 0, sizeof(req));
	req.size = (size + 4095ULL) & ~4095ULL;
	if (az_ioctl(gpu->conn, AZ_SEL_GEM_NEW, &req, sizeof(req)) != 0 || req.handle == 0) {
		return -ENOMEM;
	}

	uint64_t iova = 0;
	if (az_query_iova(gpu->conn, req.handle, &iova) != 0) {
		struct az_drm_gem_close cl = { req.handle, 0 };
		(void)az_ioctl(gpu->conn, AZ_SEL_GEM_CLOSE, &cl, sizeof(cl));
		return -EIO;
	}

	void *cpu_ptr = NULL;
	if (map_cpu) {
		mach_vm_address_t addr = 0;
		mach_vm_size_t mapped = 0;
		kern_return_t kr = IOConnectMapMemory64(gpu->conn, req.handle, mach_task_self(), &addr, &mapped, AZ_IOMAP_ANYWHERE);
		if (kr != KERN_SUCCESS || addr == 0) {
			struct az_drm_gem_close cl = { req.handle, 0 };
			(void)az_ioctl(gpu->conn, AZ_SEL_GEM_CLOSE, &cl, sizeof(cl));
			return -ENOMEM;
		}
		cpu_ptr = (void *)(uintptr_t)addr;
	}

	out_bo->handle = req.handle;
	out_bo->iova = iova;
	out_bo->size = req.size;
	out_bo->cpu_ptr = cpu_ptr;
	out_bo->kind = AZ_BO_GEM;
	out_bo->mapped_by_driver = map_cpu;
	return 0;
}

int
az_bo_import_userptr(az_gpu_t *gpu, void *ptr, uint64_t size, az_bo_t *out_bo)
{
	if (gpu == NULL || gpu->conn == 0 || out_bo == NULL || ptr == NULL || size == 0) {
		return -EINVAL;
	}
	memset(out_bo, 0, sizeof(*out_bo));

	struct az_hakios_user_memory req;
	memset(&req, 0, sizeof(req));
	req.address = (uint64_t)(uintptr_t)ptr;
	req.size = size;
	if (az_ioctl(gpu->conn, AZ_SEL_USER_MEMORY, &req, sizeof(req)) != 0 || req.handle == 0) {
		return -EINVAL;
	}

	uint64_t iova = 0;
	if (az_query_iova(gpu->conn, req.handle, &iova) != 0) {
		struct az_drm_gem_close cl = { req.handle, 0 };
		(void)az_ioctl(gpu->conn, AZ_SEL_GEM_CLOSE, &cl, sizeof(cl));
		return -EIO;
	}

	out_bo->handle = req.handle;
	out_bo->iova = iova;
	out_bo->size = size;
	out_bo->cpu_ptr = ptr;
	out_bo->kind = AZ_BO_USERPTR;
	out_bo->mapped_by_driver = false;
	return 0;
}

int
az_bo_import_iosurface_ex(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr,
    az_bo_t *out_bo, az_surface_desc_t *out_desc)
{
	if (gpu == NULL || gpu->conn == 0 || out_bo == NULL || surface_id == 0) {
		return -EINVAL;
	}
	memset(out_bo, 0, sizeof(*out_bo));

	struct az_hakios_surface req;
	memset(&req, 0, sizeof(req));
	req.surface = surface_id;
	if (az_ioctl(gpu->conn, AZ_SEL_SURFACE, &req, sizeof(req)) != 0 || req.handle == 0) {
		return -ENOENT;
	}

	uint64_t iova = 0;
	if (az_query_iova(gpu->conn, req.handle, &iova) != 0) {
		struct az_drm_gem_close cl = { req.handle, 0 };
		(void)az_ioctl(gpu->conn, AZ_SEL_GEM_CLOSE, &cl, sizeof(cl));
		return -EIO;
	}

	out_bo->handle = req.handle;
	out_bo->iova = iova;
	out_bo->size = req.size;
	out_bo->cpu_ptr = cpu_ptr;
	out_bo->kind = AZ_BO_IOSURFACE;
	out_bo->mapped_by_driver = false;
	if (out_desc != NULL) {
		out_desc->size = req.size;
		out_desc->offset = req.offset;
		out_desc->row_bytes = req.rowBytes;
		out_desc->width = req.width;
		out_desc->height = req.height;
		out_desc->pixel_format = req.pixelFormat;
		out_desc->planes = req.planes;
	}
	return 0;
}

int
az_bo_import_iosurface(az_gpu_t *gpu, uint32_t surface_id, void *cpu_ptr, az_bo_t *out_bo)
{
	return az_bo_import_iosurface_ex(gpu, surface_id, cpu_ptr, out_bo, NULL);
}

int
az_gpu_dpu_direct_lease(az_gpu_t *gpu, uint8_t *out_slot, uint32_t *out_gen)
{
	if (gpu == NULL || gpu->conn == 0u || out_slot == NULL || out_gen == NULL) {
		return -EINVAL;
	}
	/* Kernel's current lease contract ignores previous slot/gen and grants at most one in-flight slot. */
	struct az_hakios_surface req;
	memset(&req, 0, sizeof(req));
	req.surface = 0xf0000010u;
	req.offset = 0xffffffffu;
	if (az_ioctl(gpu->conn, AZ_SEL_SURFACE, &req, sizeof(req)) != 0) {
		return -EBUSY;
	}
	if (req.handle >= 4u || req.offset == 0u) {
		return -EIO;
	}
	*out_slot = (uint8_t)req.handle;
	*out_gen = req.offset;
	return 0;
}

void
az_bo_destroy(az_gpu_t *gpu, az_bo_t *bo)
{
	if (gpu == NULL || gpu->conn == 0 || bo == NULL || bo->handle == 0) {
		return;
	}
	if (bo->mapped_by_driver && bo->cpu_ptr != NULL) {
		(void)IOConnectUnmapMemory64(gpu->conn, bo->handle, mach_task_self(),
		    (mach_vm_address_t)(uintptr_t)bo->cpu_ptr);
	}
	struct az_drm_gem_close cl = { bo->handle, 0 };
	(void)az_ioctl(gpu->conn, AZ_SEL_GEM_CLOSE, &cl, sizeof(cl));
	memset(bo, 0, sizeof(*bo));
}

int
az_cmd_begin(az_gpu_t *gpu, uint32_t reserve_dw, uint32_t *out_start_dw)
{
	if (gpu == NULL || gpu->cmd_bo.cpu_ptr == NULL || out_start_dw == NULL || reserve_dw == 0 ||
	    reserve_dw > gpu->cmd_cap_dw) {
		return -EINVAL;
	}
	/* 环形回绕前先同步上一轮末尾 fence，物理杜绝覆写在飞 PM4 命令 */
	if (gpu->cmd_head_dw + reserve_dw > gpu->cmd_cap_dw) {
		if (gpu->last_fence != 0u) {
			int wr = az_gpu_wait_fence(gpu, gpu->last_fence, 2000u);
			if (wr != 0) {
				return wr;
			}
		}
		gpu->cmd_head_dw = 0u;
	}
	*out_start_dw = gpu->cmd_head_dw;
	return 0;
}

void
az_cmd_emit_dw(az_gpu_t *gpu, uint32_t dw)
{
	if (gpu != NULL && gpu->cmd_bo.cpu_ptr != NULL && gpu->cmd_head_dw < gpu->cmd_cap_dw) {
		uint32_t *ring = (uint32_t *)gpu->cmd_bo.cpu_ptr;
		ring[gpu->cmd_head_dw++] = dw;
	}
}

void
az_cmd_emit_qw(az_gpu_t *gpu, uint64_t qw)
{
	az_cmd_emit_dw(gpu, (uint32_t)(qw & 0xffffffffULL));
	az_cmd_emit_dw(gpu, (uint32_t)(qw >> 32));
}

void
az_cmd_emit_dwords(az_gpu_t *gpu, const uint32_t *dwords, uint32_t count)
{
	if (gpu == NULL || gpu->cmd_bo.cpu_ptr == NULL || dwords == NULL || count == 0u) {
		return;
	}
	if (gpu->cmd_head_dw + count <= gpu->cmd_cap_dw) {
		uint32_t *ring = (uint32_t *)gpu->cmd_bo.cpu_ptr;
		memcpy(ring + gpu->cmd_head_dw, dwords, (size_t)count * 4u);
		gpu->cmd_head_dw += count;
	}
}

void
az_cmd_emit_reg1(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_cmd_emit_dw(gpu, az_pm4_type4(reg, 1u));
	az_cmd_emit_dw(gpu, val);
}

void
az_cmd_emit_reg_seq(az_gpu_t *gpu, uint32_t base_reg, const uint32_t *vals, uint32_t count)
{
	if (vals == NULL || count == 0u) {
		return;
	}
	uint32_t off = 0u;
	while (off < count) {
		uint32_t chunk = count - off;
		if (chunk > 127u) {
			chunk = 127u;
		}
		az_cmd_emit_dw(gpu, az_pm4_type4(base_reg + off, chunk));
		az_cmd_emit_dwords(gpu, vals + off, chunk);
		off += chunk;
	}
}

void
az_cmd_emit_pkt7(az_gpu_t *gpu, uint32_t opcode, uint32_t payload_dwords)
{
	az_cmd_emit_dw(gpu, az_pm4_type7(opcode, payload_dwords));
}

void
az_cmd_emit_event(az_gpu_t *gpu, uint32_t ev)
{
	az_cmd_emit_dw(gpu, az_pm4_type7(AZ_PM4_EVENT_WRITE7, 1u));
	az_cmd_emit_dw(gpu, ev);
}

static inline void
az_emit_dw(az_gpu_t *gpu, uint32_t dw)
{
	az_cmd_emit_dw(gpu, dw);
}

void
az_cmd_put_memcpy(az_gpu_t *gpu, uint64_t src_iova, uint64_t dst_iova, uint32_t dwords, bool flush_cache)
{
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_MEMCPY, 5u));
	az_emit_dw(gpu, dwords);
	az_emit_dw(gpu, (uint32_t)(src_iova & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(src_iova >> 32));
	az_emit_dw(gpu, (uint32_t)(dst_iova & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	if (flush_cache) {
		az_cmd_put_flush_and_idle(gpu);
	}
}

void
az_cmd_put_mem_write32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t value)
{
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_MEM_WRITE, 3u));
	az_emit_dw(gpu, (uint32_t)(dst_iova & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_emit_dw(gpu, value);
}

void
az_cmd_put_flush_and_idle(az_gpu_t *gpu)
{
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_MEM_WRITES, 0u));
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_EVENT_WRITE7, 1u));
	az_emit_dw(gpu, AZ_EVENT_CACHE_FLUSH7);
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u));
}

int
az_cmd_submit_with_flags(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles,
    const uint32_t *bo_flags, uint32_t bo_count, uint32_t *out_fence)
{
	if (gpu == NULL || gpu->conn == 0 || gpu->cmd_head_dw <= start_dw ||
	    bo_count > (AZ_MAX_SUBMIT_BOS - 1u) || (bo_count && !bo_handles)) {
		return -EINVAL;
	}
	/* 确保 CPU 对 WCOMB 环形缓冲的写入对 SQE DMA 立即可见 */
	__asm__ volatile ("dsb ishst" ::: "memory");

	/* The r535 QQ drag names about 125 BOs per submit. Keep the ABI list
	 * in first-use order, with a separate index for merging access flags. */
	struct az_msm_gem_submit_bo stack_bos[128];
	uint16_t stack_slots[256];
	struct az_msm_gem_submit_bo *bos = stack_bos;
	uint16_t *slots = stack_slots;
	uint32_t slot_count = 0u;
	if (bo_count > 8u) {
		slot_count = 32u;
		while (slot_count < 2u * bo_count)
			slot_count <<= 1;
	}
	if (bo_count + 1u > sizeof(stack_bos) / sizeof(stack_bos[0])) {
		size_t bytes = ((size_t)bo_count + 1u) * sizeof(*bos);
		bos = malloc(bytes + slot_count * sizeof(*slots));
		if (!bos) return -ENOMEM;
		slots = (uint16_t *)((uint8_t *)bos + bytes);
	}
	memset(slots, 0, slot_count * sizeof(*slots));
	uint32_t nbos = 1u;
	bos[0] = (struct az_msm_gem_submit_bo){ .handle = gpu->cmd_bo.handle, .flags = AZ_MSM_SUBMIT_BO_READ };
	_Static_assert(AZ_MAX_SUBMIT_BOS - 1u <= UINT16_MAX, "descriptor index fits in a slot");

	for (uint32_t i = 0; i < bo_count; i++) {
		const uint32_t h = bo_handles[i];
		const uint32_t fl = (bo_flags != NULL && bo_flags[i] != 0u)
		    ? bo_flags[i] : (AZ_MSM_SUBMIT_BO_READ | AZ_MSM_SUBMIT_BO_WRITE);
		if (h == 0u || h == gpu->cmd_bo.handle) {
			continue;
		}
		uint32_t index;
		if (slot_count) {
			uint32_t hash = (h ^ (h >> 16)) * 0x7feb352du;
			uint32_t slot = (hash ^ (hash >> 15)) & (slot_count - 1u);
			while ((index = slots[slot]) != 0u && bos[index].handle != h)
				slot = (slot + 1u) & (slot_count - 1u);
			if (index == 0u) {
				slots[slot] = (uint16_t)nbos;
				index = nbos;
			}
		} else {
			/* Small blits usually name just one or two buffers. */
			for (index = 1u; index < nbos && bos[index].handle != h; ++index) {}
		}
		if (index == nbos)
			bos[nbos++] = (struct az_msm_gem_submit_bo){ .handle = h, .flags = fl };
		else
			bos[index].flags |= fl;
	}

	struct az_msm_gem_submit_cmd cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.type = AZ_MSM_SUBMIT_CMD_BUF;
	cmd.submit_idx = 0u;
	cmd.submit_offset = start_dw * 4u;
	cmd.size = (gpu->cmd_head_dw - start_dw) * 4u;

	struct az_msm_gem_submit sub;
	memset(&sub, 0, sizeof(sub));
	sub.nr_bos = nbos;
	sub.nr_cmds = 1u;
	sub.bos = (uint64_t)(uintptr_t)bos;
	sub.cmds = (uint64_t)(uintptr_t)&cmd;

	int rc = 0;
	if (az_ioctl(gpu->conn, AZ_SEL_GEM_SUBMIT, &sub, sizeof(sub)) != 0 || sub.fence == 0u) {
		rc = -EIO;
	} else {
		gpu->last_fence = sub.fence;
		if (out_fence != NULL) {
			*out_fence = sub.fence;
		}
	}
	if (bos != stack_bos) {
		free(bos);
	}
	return rc;
}

int
az_cmd_submit(az_gpu_t *gpu, uint32_t start_dw, const uint32_t *bo_handles, uint32_t bo_count, uint32_t *out_fence)
{
	return az_cmd_submit_with_flags(gpu, start_dw, bo_handles, NULL, bo_count, out_fence);
}

bool
az_gpu_is_fence_done(az_gpu_t *gpu, uint32_t fence)
{
	if (gpu == NULL || gpu->conn == 0) {
		return false;
	}
	if (fence == 0u) {
		return true;
	}
	struct az_msm_wait_fence wf;
	memset(&wf, 0, sizeof(wf));
	wf.fence = fence;
	if (az_ioctl(gpu->conn, AZ_SEL_WAIT_FENCE, &wf, sizeof(wf)) == 0) {
		__asm__ volatile ("dmb ishld" ::: "memory");
		return true;
	}
	return false;
}

uint32_t
az_gpu_query_completed_fence(az_gpu_t *gpu)
{
	if (gpu == NULL || gpu->conn == 0 || gpu->last_fence == 0u) {
		return 0u;
	}
	return az_gpu_is_fence_done(gpu, gpu->last_fence) ? gpu->last_fence : 0u;
}

int
az_gpu_wait_fence(az_gpu_t *gpu, uint32_t fence, uint32_t timeout_ms)
{
	if (gpu == NULL || gpu->conn == 0) {
		return -EINVAL;
	}
	if (fence == 0u) {
		return 0;
	}

	/* 内核 HakiosGPU 使用 mach_continuous_time()，用户态必须对齐 CLOCK_MONOTONIC_RAW */
	struct timespec ts;
	memset(&ts, 0, sizeof(ts));
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	int64_t ns = (int64_t)ts.tv_nsec + (int64_t)(timeout_ms % 1000u) * 1000000LL;
	int64_t sec = (int64_t)ts.tv_sec + (int64_t)(timeout_ms / 1000u) + ns / 1000000000LL;
	ns %= 1000000000LL;

	struct az_msm_wait_fence wf;
	memset(&wf, 0, sizeof(wf));
	wf.fence = fence;
	wf.timeout.seconds = sec;
	wf.timeout.nanoseconds = ns;
	int rc = az_ioctl(gpu->conn, AZ_SEL_WAIT_FENCE, &wf, sizeof(wf));
	if (rc == 0) {
		__asm__ volatile ("dmb ishld" ::: "memory");
	}
	return rc;
}

/* ---- SM8550 Adreno 740 原生 R2D (CP_BLIT 2D 并行引擎) 实现 ---- */

static inline bool
az_is_a740(const az_gpu_t *gpu)
{
	return gpu != NULL && (gpu->chip_id == AZ_A740_CHIP_ID || (gpu->chip_id >> 24) == 7u);
}

static inline void
az_emit_reg1(az_gpu_t *gpu, uint32_t reg, uint32_t val)
{
	az_emit_dw(gpu, az_pm4_type4(reg, 1u));
	az_emit_dw(gpu, val);
}

static inline void
az_emit_event(az_gpu_t *gpu, uint32_t ev)
{
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_EVENT_WRITE7, 1u));
	az_emit_dw(gpu, ev);
}

/* 发射 A740 R2D 前导初始化序列（绝不覆盖内核 UCHE_CACHE_WAYS / UCHE_MODE_CNTL 等配置） */
void
az_r2d_record_preamble(az_gpu_t *gpu)
{
	static const struct {
		uint32_t reg;
		uint32_t val;
	} r2d_static_regs[] = {
		{ 0x8e07u, 0x00000068u }, /* RB_CCU_CNTL: CONCURRENT_RESOLVE/UNRESOLVE */
		{ 0x88e5u, 0xc0000000u }, /* RB_CCU_CNTL2: color_offset=1.5MiB */
		{ 0x8e04u, 0x00000000u }, /* RB_DBG_ECO_CNTL */
		{ 0x8e01u, 0x00000000u },
		{ 0x8e06u, 0x02080000u },
		{ 0x8811u, 0x00000010u },
		{ 0x8818u, 0x00000000u },
		{ 0x88f0u, 0x00000000u },
		{ 0x8899u, 0x00000000u },
		{ 0x88f5u, 0x00000000u },
		{ 0x8c34u, 0x00000000u },
		{ 0x8e79u, 0x00000000u },
		{ 0x8600u, 0x00004800u }, /* GRAS_DBG_ECO_CNTL */
		{ 0x8110u, 0x00000000u },
		{ 0xb600u, 0x11100000u }, /* TPL1_DBG_ECO_CNTL */
		{ 0xb602u, 0x00040724u }, /* TPL1_DBG_ECO_CNTL1 */
		{ 0xae00u, 0x10000000u }, /* SP_DBG_ECO_CNTL */
		{ 0xae03u, 0x10001400u }, /* SP_CHICKEN_BITS */
		{ 0xae04u, 0x00000000u }, /* SP_FLOAT_CNTL */
		{ 0xa9a8u, 0x00000000u },
		{ 0xb2d1u, 0x00000000u }, /* TPL1_A2D_WINDOW_OFFSET 强制归零，避免 GMEM 退出后污染 */
		{ 0x840au, 0x00000000u }, /* GRAS_A2D_SCISSOR_TL */
		{ 0x840bu, 0x00000000u }  /* GRAS_A2D_SCISSOR_BR */
	};

	/* CP_THREAD_CONTROL: BR 线程 + 禁用并发 Bin 干扰 */
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_THREAD_CONTROL, 1u));
	az_emit_dw(gpu, 0x08000001u);

	if (!gpu->r2d_inited) {
		az_emit_event(gpu, AZ_EVENT_CCU_INVALIDATE_COLOR);
		az_emit_event(gpu, AZ_EVENT_CCU_INVALIDATE_DEPTH);
		az_emit_event(gpu, AZ_EVENT_UNK_40);
		az_emit_event(gpu, AZ_EVENT_CACHE_INVALIDATE7);
		az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u));
	}

	for (uint32_t i = 0; i < (uint32_t)(sizeof(r2d_static_regs) / sizeof(r2d_static_regs[0])); i++) {
		az_emit_reg1(gpu, r2d_static_regs[i].reg, r2d_static_regs[i].val);
	}
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u));
}

static uint32_t
az_r2d_ifmt_from_fmt6(uint32_t fmt6, bool srgb, bool *out_sint, bool *out_uint)
{
	*out_sint = false;
	*out_uint = false;
	if (srgb) {
		return 1u; /* R2D_UNORM8_SRGB */
	}
	switch (fmt6) {
	case 0x05u: /* FMT6_8_UINT */
	case 0x11u: /* FMT6_8_8_UINT */
	case 0x33u: /* FMT6_8_8_8_8_UINT */
	case 0x3au: /* FMT6_10_10_10_2_UINT */
		*out_uint = true;
		return 5u; /* R2D_INT8 */
	case 0x06u: /* FMT6_8_SINT */
	case 0x12u: /* FMT6_8_8_SINT */
	case 0x34u: /* FMT6_8_8_8_8_SINT */
	case 0x3bu: /* FMT6_10_10_10_2_SINT */
		*out_sint = true;
		return 5u; /* R2D_INT8 */
	case 0x18u: /* FMT6_16_UINT */
	case 0x46u: /* FMT6_16_16_UINT */
	case 0x63u: /* FMT6_16_16_16_16_UINT */
		*out_uint = true;
		return 6u; /* R2D_INT16 */
	case 0x19u: /* FMT6_16_SINT */
	case 0x47u: /* FMT6_16_16_SINT */
	case 0x64u: /* FMT6_16_16_16_16_SINT */
		*out_sint = true;
		return 6u; /* R2D_INT16 */
	case 0x4bu: /* FMT6_32_UINT */
	case 0x68u: /* FMT6_32_32_UINT */
	case 0x83u: /* FMT6_32_32_32_32_UINT */
		*out_uint = true;
		return 7u; /* R2D_INT32 */
	case 0x4cu: /* FMT6_32_SINT */
	case 0x69u: /* FMT6_32_32_SINT */
	case 0x84u: /* FMT6_32_32_32_32_SINT */
		*out_sint = true;
		return 7u; /* R2D_INT32 */
	case 0x17u: /* FMT6_16_FLOAT */
	case 0x45u: /* FMT6_16_16_FLOAT */
	case 0x62u: /* FMT6_16_16_16_16_FLOAT */
	case 0x42u: /* FMT6_11_11_10_FLOAT */
		return 3u; /* R2D_FLOAT16 */
	case 0x15u: /* FMT6_16_UNORM */
	case 0x43u: /* FMT6_16_16_UNORM */
	case 0x60u: /* FMT6_16_16_16_16_UNORM */
	case 0x4au: /* FMT6_32_FLOAT */
	case 0x67u: /* FMT6_32_32_FLOAT */
	case 0x82u: /* FMT6_32_32_32_32_FLOAT */
		return 4u; /* R2D_FLOAT32 */
	case 0x36u: /* FMT6_10_10_10_2_UNORM */
	case 0x37u: /* FMT6_10_10_10_2_UNORM_DST */
		return 3u; /* R2D_FLOAT16 (对齐 Turnip format_to_ifmt) */
	default:
		return 0u; /* R2D_UNORM8 (a6xx_2d_ifmt) */
	}
}

static uint32_t
az_r2d_raw_fmt6_for_bpp(uint32_t bpp_bytes)
{
	switch (bpp_bytes) {
	case 1u:  return 0x05u; /* FMT6_8_UINT */
	case 2u:  return 0x18u; /* FMT6_16_UINT */
	case 4u:  return 0x4bu; /* FMT6_32_UINT */
	case 8u:  return 0x68u; /* FMT6_32_32_UINT */
	case 16u: return 0x83u; /* FMT6_32_32_32_32_UINT */
	default:  return 0x4bu;
	}
}

static void
az_r2d_record_copy_rect_impl(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb,
    uint32_t rotation, uint32_t src_samples, bool is_ds)
{
	if (gpu == NULL || width_px == 0u || height_px == 0u) {
		return;
	}
	const uint32_t rot = (rotation <= 5u) ? rotation : 0u;
	const uint32_t actual_fmt6 = (fmt6 != 0u) ? fmt6 : az_r2d_raw_fmt6_for_bpp(bpp_bytes);
	const uint32_t actual_swap = (fmt6 != 0u) ? (swap & 3u) : 0u;
	const bool actual_srgb = (fmt6 != 0u) && srgb;
	bool is_sint = false, is_uint = false;
	const uint32_t ifmt = az_r2d_ifmt_from_fmt6(actual_fmt6, actual_srgb, &is_sint, &is_uint);

	const uint32_t blit_cntl =
	    (rot & 0x7u) |
	    ((actual_fmt6 & 0xffu) << 8) |
	    (0xfu << 20) |
	    ((ifmt & 0x7u) << 24);
	const uint32_t sp_fmt = (actual_fmt6 == 0x37u) ? 0x62u : actual_fmt6;
	const bool half_prec = !is_ds &&
	    (actual_fmt6 == 0x17u || actual_fmt6 == 0x45u ||
	     actual_fmt6 == 0x62u || actual_fmt6 == 0x42u);
	const uint32_t sp_dst =
	    (half_prec ? 1u : 0u) |
	    (is_sint ? (1u << 1) : 0u) |
	    (is_uint ? (1u << 2) : 0u) |
	    ((sp_fmt & 0xffu) << 3) |
	    (actual_srgb ? (1u << 11) : 0u) |
	    (0xfu << 12);

	/* 若源地址/pitch 非 64B 对齐，使用 A740 A6XX_TEX_IMG_BUFFER (TYPE=5) + start_offset_texels */
	uint32_t tex_type = 1u; /* A6XX_TEX_2D */
	uint32_t start_offset_texels = 0u;
	uint64_t aligned_src = src_iova;
	if (src_samples <= 1u &&
	    ((src_iova & 63ULL) != 0ULL || (src_pitch & 63u) != 0u) && bpp_bytes > 0u) {
		tex_type = 5u; /* A6XX_TEX_IMG_BUFFER */
		start_offset_texels = (uint32_t)((src_iova & 63ULL) / bpp_bytes);
		aligned_src = src_iova & ~63ULL;
	}
	const uint32_t tpl1_src_cntl =
	    ((start_offset_texels & 0x3fu) << 16) |
	    ((tex_type & 0x7u) << 29);

	/* 强制清零 TPL1_A2D_WINDOW_OFFSET，隔离上一 GMEM Pass Tile 窗口偏移 */
	az_emit_reg1(gpu, 0xb2d1u, 0x00000000u);       /* TPL1_A2D_WINDOW_OFFSET */
	az_emit_reg1(gpu, 0x8c01u, 0x00000000u);       /* RB_2D_UNKNOWN_8C01 */
	az_emit_reg1(gpu, 0x8c00u, blit_cntl);         /* RB_2D_BLIT_CNTL */
	az_emit_reg1(gpu, 0x8400u, blit_cntl);         /* GRAS_2D_BLIT_CNTL */
	az_emit_reg1(gpu, 0xb2d2u, tpl1_src_cntl);     /* TPL1_2D_SRC_CNTL */
	az_emit_reg1(gpu, 0xa9bfu, sp_dst);            /* SP_2D_DST_FORMAT */

	uint32_t msaa_code = 0u;
	if (src_samples >= 8u) msaa_code = 3u;
	else if (src_samples >= 4u) msaa_code = 2u;
	else if (src_samples >= 2u) msaa_code = 1u;
	const bool samples_avg = (src_samples > 1u) && !is_sint && !is_uint && !is_ds;
	const uint32_t src_info =
	    (actual_fmt6 & 0xffu) |
	    ((actual_swap & 3u) << 10) |
	    (actual_srgb ? (1u << 13) : 0u) |
	    ((msaa_code & 0x3u) << 14) |
	    (samples_avg ? (1u << 18) : 0u) |
	    0x00500000u;                               /* UNK20 | UNK22 */
	const uint32_t src_w = sx + width_px;
	const uint32_t src_h = sy + height_px;
	az_emit_dw(gpu, az_pm4_type4(0xb2c0u, 5u));    /* SP_PS_2D_SRC_INFO..PITCH */
	az_emit_dw(gpu, src_info);
	az_emit_dw(gpu, (src_w & 0x7fffu) | ((src_h & 0x7fffu) << 15));
	az_emit_dw(gpu, (uint32_t)(aligned_src & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(aligned_src >> 32));
	az_emit_dw(gpu, src_pitch << 3);

	az_emit_dw(gpu, az_pm4_type4(0x8401u, 4u));    /* GRAS_2D_SRC_TL_X..BR_Y (16.8 fixed) */
	az_emit_dw(gpu, (sx << 8) & 0x01ffff00u);
	az_emit_dw(gpu, ((sx + width_px - 1u) << 8) & 0x01ffff00u);
	az_emit_dw(gpu, (sy << 8) & 0x01ffff00u);
	az_emit_dw(gpu, ((sy + height_px - 1u) << 8) & 0x01ffff00u);

	const uint32_t dst_info =
	    (actual_fmt6 & 0xffu) |
	    ((actual_swap & 3u) << 10) |
	    (actual_srgb ? (1u << 13) : 0u);
	az_emit_dw(gpu, az_pm4_type4(0x8c17u, 4u));    /* RB_2D_DST_INFO..PITCH */
	az_emit_dw(gpu, dst_info);
	az_emit_dw(gpu, (uint32_t)(dst_iova & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_emit_dw(gpu, dst_pitch >> 6);

	/* 90°/270° 旋转时目标写入矩形宽高交换 */
	const bool swap_wh = (rot == AZ_R2D_ROTATE_90 || rot == AZ_R2D_ROTATE_270);
	const uint32_t dst_w = swap_wh ? height_px : width_px;
	const uint32_t dst_h = swap_wh ? width_px : height_px;
	az_emit_dw(gpu, az_pm4_type4(0x8405u, 2u));    /* GRAS_2D_DST_TL / BR */
	az_emit_dw(gpu, (dx & 0x3fffu) | ((dy & 0x3fffu) << 16));
	az_emit_dw(gpu, ((dx + dst_w - 1u) & 0x3fffu) | (((dy + dst_h - 1u) & 0x3fffu) << 16));

	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_CP_BLIT, 1u));
	az_emit_dw(gpu, AZ_BLIT_OP_SCALE);
}

void
az_r2d_record_copy_rect_rot(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb,
    uint32_t rotation)
{
	az_r2d_record_copy_rect_impl(gpu, src_iova, src_pitch, sx, sy, dst_iova, dst_pitch,
	    dx, dy, width_px, height_px, fmt6, swap, bpp_bytes, srgb, rotation, 1u, false);
}

void
az_r2d_record_copy_rect_msaa(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb,
    uint32_t src_samples, bool is_ds)
{
	az_r2d_record_copy_rect_impl(gpu, src_iova, src_pitch, sx, sy, dst_iova, dst_pitch,
	    dx, dy, width_px, height_px, fmt6, swap, bpp_bytes, srgb, AZ_R2D_ROTATE_0, src_samples, is_ds);
}

void
az_r2d_record_copy_rect(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch, uint32_t sx, uint32_t sy,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t dx, uint32_t dy,
    uint32_t width_px, uint32_t height_px, uint32_t fmt6, uint32_t swap, uint32_t bpp_bytes, bool srgb)
{
	az_r2d_record_copy_rect_rot(gpu, src_iova, src_pitch, sx, sy, dst_iova, dst_pitch,
	    dx, dy, width_px, height_px, fmt6, swap, bpp_bytes, srgb, AZ_R2D_ROTATE_0);
}

void
az_r2d_record_fill_raw_bpp(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t width_px, uint32_t height_px,
    const uint32_t raw_dw[4], uint32_t bpp_bytes, uint32_t write_mask)
{
	if (gpu == NULL || raw_dw == NULL || width_px == 0u || height_px == 0u) {
		return;
	}
	uint32_t mask = write_mask & 0xfu;
	if (mask == 0u) {
		mask = 0xfu;
	}
	uint32_t fmt6 = 0u;
	uint32_t ifmt = 0u;
	uint32_t eff_mask = 0xfu;
	uint32_t solid[4] = { 0u, 0u, 0u, 0u };

	/* 按目标字节宽度采用 A740 RAW UINT 原生格式精确按位填色，支持任意奇偶宽与部分字节掩码 */
	switch (bpp_bytes) {
	case 1u:
		fmt6 = 0x05u; /* FMT6_8_UINT */
		ifmt = 5u;    /* R2D_INT8 */
		solid[0] = raw_dw[0] & 0xffu;
		break;
	case 2u:
		fmt6 = 0x18u; /* FMT6_16_UINT */
		ifmt = 6u;    /* R2D_INT16 */
		solid[0] = raw_dw[0] & 0xffffu;
		break;
	case 4u:
		if (mask == 0xfu) {
			fmt6 = AZ_FMT_32_UINT; /* 0x4b FMT6_32_UINT */
			ifmt = 7u;             /* R2D_INT32 */
			solid[0] = raw_dw[0];
		} else {
			/* 4B 部分字节掩码（如 D24S8 仅清 Z24=0x7 或仅清 S8=0x8）拆为 8_8_8_8_UINT 逐字节写 */
			fmt6 = 0x33u; /* FMT6_8_8_8_8_UINT */
			ifmt = 5u;    /* R2D_INT8 */
			eff_mask = mask;
			solid[0] = raw_dw[0] & 0xffu;
			solid[1] = (raw_dw[0] >> 8) & 0xffu;
			solid[2] = (raw_dw[0] >> 16) & 0xffu;
			solid[3] = (raw_dw[0] >> 24) & 0xffu;
		}
		break;
	case 8u:
		fmt6 = 0x68u; /* FMT6_32_32_UINT */
		ifmt = 7u;    /* R2D_INT32 */
		solid[0] = raw_dw[0];
		solid[1] = raw_dw[1];
		break;
	case 16u:
		fmt6 = 0x83u; /* FMT6_32_32_32_32_UINT */
		ifmt = 7u;    /* R2D_INT32 */
		solid[0] = raw_dw[0];
		solid[1] = raw_dw[1];
		solid[2] = raw_dw[2];
		solid[3] = raw_dw[3];
		break;
	default:
		return;
	}

	const uint32_t blit_cntl = (1u << 7) | ((fmt6 & 0xffu) << 8) | ((eff_mask & 0xfu) << 20) | ((ifmt & 0xfu) << 24);
	const uint32_t sp_dst = (1u << 2) | ((fmt6 & 0xffu) << 3) | ((eff_mask & 0xfu) << 12);

	az_emit_reg1(gpu, 0xb2d1u, 0x00000000u);       /* TPL1_A2D_WINDOW_OFFSET 归零 */
	az_emit_reg1(gpu, 0x8c01u, 0x00000000u);       /* RB_2D_UNKNOWN_8C01 */
	az_emit_reg1(gpu, 0x8c00u, blit_cntl);         /* RB_2D_BLIT_CNTL */
	az_emit_reg1(gpu, 0x8400u, blit_cntl);         /* GRAS_2D_BLIT_CNTL */
	az_emit_reg1(gpu, 0xb2d2u, 0x20000000u);       /* TPL1_2D_SRC_CNTL: TEX_2D */
	az_emit_reg1(gpu, 0xa9bfu, sp_dst);            /* SP_2D_DST_FORMAT */

	az_emit_dw(gpu, az_pm4_type4(0x8c2cu, 4u));    /* RB_2D_SRC_SOLID_C0..C3 */
	az_emit_dw(gpu, solid[0]);
	az_emit_dw(gpu, solid[1]);
	az_emit_dw(gpu, solid[2]);
	az_emit_dw(gpu, solid[3]);

	az_emit_dw(gpu, az_pm4_type4(0x8c17u, 4u));    /* RB_2D_DST_INFO..PITCH */
	az_emit_dw(gpu, fmt6);
	az_emit_dw(gpu, (uint32_t)(dst_iova & 0xffffffffULL));
	az_emit_dw(gpu, (uint32_t)(dst_iova >> 32));
	az_emit_dw(gpu, dst_pitch >> 6);

	az_emit_dw(gpu, az_pm4_type4(0x8405u, 2u));    /* GRAS_2D_DST_TL / BR */
	az_emit_dw(gpu, (dx & 0x3fffu) | ((dy & 0x3fffu) << 16));
	az_emit_dw(gpu, ((dx + width_px - 1u) & 0x3fffu) | (((dy + height_px - 1u) & 0x3fffu) << 16));

	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_CP_BLIT, 1u));
	az_emit_dw(gpu, AZ_BLIT_OP_SCALE);
}

void
az_r2d_record_fill_rect32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch,
    uint32_t dx, uint32_t dy, uint32_t width_px, uint32_t height_px, uint32_t pattern32,
    uint32_t fmt6, uint32_t swap, bool srgb)
{
	(void)fmt6;
	(void)swap;
	(void)srgb;
	const uint32_t raw_dw[4] = { pattern32, 0u, 0u, 0u };
	az_r2d_record_fill_raw_bpp(gpu, dst_iova, dst_pitch, dx, dy, width_px, height_px, raw_dw, 4u, 0xfu);
}

void
az_r2d_record_flush(az_gpu_t *gpu)
{
	if (gpu == NULL) {
		return;
	}
	az_emit_event(gpu, AZ_EVENT_CCU_CLEAN_COLOR);
	az_emit_event(gpu, AZ_EVENT_CCU_CLEAN_BLIT_CACHE);
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_MEM_WRITES, 0u));
	az_emit_event(gpu, AZ_EVENT_CACHE_FLUSH7);
	az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_FOR_IDLE, 0u));
}

static inline void
az_r2d_emit_preamble(az_gpu_t *gpu)
{
	az_r2d_record_preamble(gpu);
}

static inline void
az_r2d_emit_fill2d32(az_gpu_t *gpu, uint64_t dst_iova, uint32_t dst_pitch, uint32_t w, uint32_t h, uint32_t pattern32)
{
	az_r2d_record_fill_rect32(gpu, dst_iova, dst_pitch, 0u, 0u, w, h, pattern32, AZ_FMT_32_UINT, 0u, false);
}

static inline void
az_r2d_emit_copy2d(az_gpu_t *gpu, uint64_t src_iova, uint32_t src_pitch,
    uint64_t dst_iova, uint32_t dst_pitch, uint32_t w, uint32_t h)
{
	az_r2d_record_copy_rect(gpu, src_iova, src_pitch, 0u, 0u,
	    dst_iova, dst_pitch, 0u, 0u, w, h, AZ_FMT_32_UINT, 0u, 4u, false);
}

static inline void
az_r2d_emit_flush(az_gpu_t *gpu)
{
	az_r2d_record_flush(gpu);
}

int
az_gpu_r2d_copy2d_rot_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off, uint32_t src_pitch,
    const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t rotation, uint32_t timeout_ms)
{
	const bool swap_wh = (rotation == AZ_R2D_ROTATE_90 || rotation == AZ_R2D_ROTATE_270);
	const uint32_t dst_w = swap_wh ? height_px : width_px;
	const uint32_t dst_h = swap_wh ? width_px : height_px;
	if (!az_is_a740(gpu) || src == NULL || dst == NULL || width_px == 0u || height_px == 0u ||
	    rotation > AZ_R2D_ROTATE_VFLIP ||
	    width_px > AZ_R2D_MAX_DIM || height_px > AZ_R2D_MAX_DIM ||
	    (src_pitch & 63u) != 0u || (dst_pitch & 63u) != 0u ||
	    src_pitch < width_px * 4u || dst_pitch < dst_w * 4u) {
		return -EINVAL;
	}
	const uint64_t src_iova = src->iova + src_off;
	const uint64_t dst_iova = dst->iova + dst_off;
	const uint64_t src_span = (uint64_t)(height_px - 1u) * src_pitch + (uint64_t)width_px * 4ULL;
	const uint64_t dst_span = (uint64_t)(dst_h - 1u) * dst_pitch + (uint64_t)dst_w * 4ULL;
	if ((src_iova & 63ULL) != 0ULL || (dst_iova & 63ULL) != 0ULL ||
	    src_off + src_span > src->size || dst_off + dst_span > dst->size) {
		return -EINVAL;
	}

	uint32_t start_dw = 0;
	const uint32_t need_dw = AZ_R2D_PREAMBLE_MAX_DW + AZ_R2D_COPY_MAX_DW + AZ_R2D_FLUSH_DW;
	int rc = az_cmd_begin(gpu, need_dw, &start_dw);
	if (rc != 0) {
		return rc;
	}
	az_r2d_emit_preamble(gpu);
	az_r2d_record_copy_rect_rot(gpu, src_iova, src_pitch, 0u, 0u,
	    dst_iova, dst_pitch, 0u, 0u, width_px, height_px, AZ_FMT_32_UINT, 0u, 4u, false, rotation);
	az_r2d_emit_flush(gpu);

	uint32_t fence = 0;
	uint32_t handles[2] = { src->handle, dst->handle };
	rc = az_cmd_submit(gpu, start_dw, handles, 2u, &fence);
	if (rc != 0) {
		return rc;
	}
	gpu->r2d_inited = true;
	return az_gpu_wait_fence(gpu, fence, timeout_ms);
}

int
az_gpu_r2d_copy2d_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off, uint32_t src_pitch,
    const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t timeout_ms)
{
	return az_gpu_r2d_copy2d_rot_sync(gpu, src, src_off, src_pitch, dst, dst_off, dst_pitch,
	    width_px, height_px, AZ_R2D_ROTATE_0, timeout_ms);
}

int
az_gpu_r2d_fill2d32_sync(az_gpu_t *gpu, const az_bo_t *dst, uint64_t dst_off, uint32_t dst_pitch,
    uint32_t width_px, uint32_t height_px, uint32_t pattern32, uint32_t timeout_ms)
{
	if (!az_is_a740(gpu) || dst == NULL || width_px == 0u || height_px == 0u ||
	    width_px > AZ_R2D_MAX_DIM || height_px > AZ_R2D_MAX_DIM ||
	    (dst_pitch & 63u) != 0u || dst_pitch < width_px * 4u) {
		return -EINVAL;
	}
	const uint64_t dst_iova = dst->iova + dst_off;
	const uint64_t dst_span = (uint64_t)(height_px - 1u) * dst_pitch + (uint64_t)width_px * 4ULL;
	if ((dst_iova & 63ULL) != 0ULL || dst_off + dst_span > dst->size) {
		return -EINVAL;
	}

	uint32_t start_dw = 0;
	const uint32_t need_dw = AZ_R2D_PREAMBLE_MAX_DW + AZ_R2D_FILL_MAX_DW + AZ_R2D_FLUSH_DW;
	int rc = az_cmd_begin(gpu, need_dw, &start_dw);
	if (rc != 0) {
		return rc;
	}
	az_r2d_emit_preamble(gpu);
	az_r2d_emit_fill2d32(gpu, dst_iova, dst_pitch, width_px, height_px, pattern32);
	az_r2d_emit_flush(gpu);

	uint32_t fence = 0;
	uint32_t handle = dst->handle;
	rc = az_cmd_submit(gpu, start_dw, &handle, 1u, &fence);
	if (rc != 0) {
		return rc;
	}
	gpu->r2d_inited = true;
	return az_gpu_wait_fence(gpu, fence, timeout_ms);
}

int
az_gpu_blit_copy_async(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off,
    const az_bo_t *dst, uint64_t dst_off, uint64_t bytes, uint32_t *out_fence)
{
	if (gpu == NULL || src == NULL || dst == NULL || bytes == 0 || (bytes & 3ULL) != 0 ||
	    (src_off & 3ULL) != 0 || (dst_off & 3ULL) != 0 ||
	    src_off + bytes > src->size || dst_off + bytes > dst->size) {
		return -EINVAL;
	}

	const uint64_t src_iova = src->iova + src_off;
	const uint64_t dst_iova = dst->iova + dst_off;
	/* 满足 64B 对齐且 >= 4KiB 时，自动启用 A740 R2D 并行 2D 硬件引擎；尾余不足 64B 由 CP_MEMCPY 收尾 */
	if (az_is_a740(gpu) && (src_iova & 63ULL) == 0ULL && (dst_iova & 63ULL) == 0ULL &&
	    bytes >= AZ_R2D_ROW_BYTES) {
		const uint64_t total_rows = bytes / AZ_R2D_ROW_BYTES;
		const uint32_t rects = (uint32_t)((total_rows + AZ_R2D_MAX_DIM - 1ULL) / AZ_R2D_MAX_DIM);
		const uint64_t rem_bytes = bytes % AZ_R2D_ROW_BYTES;
		const uint32_t tail_r2d = (uint32_t)(rem_bytes & ~63ULL);
		const uint32_t tail_scalar = (uint32_t)(rem_bytes & 63ULL);
		const uint32_t need_dw = AZ_R2D_PREAMBLE_MAX_DW +
		    (rects + (tail_r2d != 0u ? 1u : 0u)) * AZ_R2D_COPY_MAX_DW +
		    AZ_R2D_FLUSH_DW + (tail_scalar != 0u ? 10u : 0u);

		uint32_t start_dw = 0;
		int rc = az_cmd_begin(gpu, need_dw, &start_dw);
		if (rc != 0) {
			return rc;
		}
		az_r2d_emit_preamble(gpu);
		uint64_t done = 0;
		uint64_t rem_rows = total_rows;
		while (rem_rows > 0) {
			uint32_t h = rem_rows > AZ_R2D_MAX_DIM ? AZ_R2D_MAX_DIM : (uint32_t)rem_rows;
			az_r2d_emit_copy2d(gpu, src_iova + done, AZ_R2D_ROW_BYTES,
			    dst_iova + done, AZ_R2D_ROW_BYTES, AZ_R2D_ROW_PIXELS, h);
			done += (uint64_t)h * AZ_R2D_ROW_BYTES;
			rem_rows -= h;
		}
		if (tail_r2d >= 64u) {
			az_r2d_emit_copy2d(gpu, src_iova + done, tail_r2d,
			    dst_iova + done, tail_r2d, tail_r2d / 4u, 1u);
			done += tail_r2d;
		}
		az_r2d_emit_flush(gpu);
		if (tail_scalar > 0u) {
			az_cmd_put_memcpy(gpu, src_iova + done, dst_iova + done, tail_scalar / 4u, true);
		}
		uint32_t handles[2] = { src->handle, dst->handle };
		rc = az_cmd_submit(gpu, start_dw, handles, 2u, out_fence);
		if (rc == 0) {
			gpu->r2d_inited = true;
		}
		return rc;
	}

	const uint64_t total_dw = bytes / 4ULL;
	/* 回退路径：单条 PM4_MEMCPY 严格封顶 AZ_MEMCPY_MAX_DW (65536 dwords = 256 KiB)，杜绝 SQE 20 位计数溢出挂起 */
	const uint32_t max_chunk_dw = AZ_MEMCPY_MAX_DW;
	const uint32_t chunks = (uint32_t)((total_dw + max_chunk_dw - 1ULL) / max_chunk_dw);
	const uint32_t need_dw = chunks * 6u + 4u;

	uint32_t start_dw = 0;
	int rc = az_cmd_begin(gpu, need_dw, &start_dw);
	if (rc != 0) {
		return rc;
	}
	uint64_t done_bytes = 0;
	while (done_bytes < bytes) {
		uint64_t rem_dw = (bytes - done_bytes) / 4ULL;
		uint32_t chunk_dw = rem_dw > max_chunk_dw ? max_chunk_dw : (uint32_t)rem_dw;
		az_cmd_put_memcpy(gpu, src_iova + done_bytes, dst_iova + done_bytes, chunk_dw, false);
		done_bytes += (uint64_t)chunk_dw * 4ULL;
	}
	az_cmd_put_flush_and_idle(gpu);

	uint32_t handles[2] = { src->handle, dst->handle };
	return az_cmd_submit(gpu, start_dw, handles, 2u, out_fence);
}

int
az_gpu_blit_copy_sync(az_gpu_t *gpu, const az_bo_t *src, uint64_t src_off,
    const az_bo_t *dst, uint64_t dst_off, uint64_t bytes, uint32_t timeout_ms)
{
	uint32_t fence = 0;
	int rc = az_gpu_blit_copy_async(gpu, src, src_off, dst, dst_off, bytes, &fence);
	if (rc != 0) {
		return rc;
	}
	return az_gpu_wait_fence(gpu, fence, timeout_ms);
}

int
az_gpu_blit_fill32_sync(az_gpu_t *gpu, const az_bo_t *dst, uint64_t dst_off,
    uint64_t bytes, uint32_t pattern32, uint32_t timeout_ms)
{
	if (gpu == NULL || dst == NULL || bytes == 0 || bytes > (64ULL << 20) || (bytes & 3ULL) != 0 ||
	    (dst_off & 3ULL) != 0 || dst_off + bytes > dst->size) {
		return -EINVAL;
	}

	const uint64_t base_iova = dst->iova + dst_off;
	/* 满足 64B 对齐且 >= 4KiB 时，自动启用 A740 R2D 单发矩形并行填充（免除 16-dw 种子倍增） */
	if (az_is_a740(gpu) && (base_iova & 63ULL) == 0ULL && bytes >= AZ_R2D_ROW_BYTES) {
		const uint64_t total_rows = bytes / AZ_R2D_ROW_BYTES;
		const uint32_t rects = (uint32_t)((total_rows + AZ_R2D_MAX_DIM - 1ULL) / AZ_R2D_MAX_DIM);
		const uint64_t rem_bytes = bytes % AZ_R2D_ROW_BYTES;
		const uint32_t tail_r2d = (uint32_t)(rem_bytes & ~63ULL);
		const uint32_t tail_scalar_dw = (uint32_t)((rem_bytes & 63ULL) / 4ULL);
		const uint32_t need_dw = AZ_R2D_PREAMBLE_MAX_DW +
		    (rects + (tail_r2d != 0u ? 1u : 0u)) * AZ_R2D_FILL_MAX_DW +
		    AZ_R2D_FLUSH_DW + tail_scalar_dw * 4u + 4u;

		uint32_t start_dw = 0;
		int rc = az_cmd_begin(gpu, need_dw, &start_dw);
		if (rc != 0) {
			return rc;
		}
		az_r2d_emit_preamble(gpu);
		uint64_t done = 0;
		uint64_t rem_rows = total_rows;
		while (rem_rows > 0) {
			uint32_t h = rem_rows > AZ_R2D_MAX_DIM ? AZ_R2D_MAX_DIM : (uint32_t)rem_rows;
			az_r2d_emit_fill2d32(gpu, base_iova + done, AZ_R2D_ROW_BYTES, AZ_R2D_ROW_PIXELS, h, pattern32);
			done += (uint64_t)h * AZ_R2D_ROW_BYTES;
			rem_rows -= h;
		}
		if (tail_r2d >= 64u) {
			az_r2d_emit_fill2d32(gpu, base_iova + done, tail_r2d, tail_r2d / 4u, 1u, pattern32);
			done += tail_r2d;
		}
		az_r2d_emit_flush(gpu);
		if (tail_scalar_dw > 0u) {
			for (uint32_t i = 0; i < tail_scalar_dw; i++) {
				az_cmd_put_mem_write32(gpu, base_iova + done + (uint64_t)i * 4ULL, pattern32);
			}
			az_cmd_put_flush_and_idle(gpu);
		}
		uint32_t fence = 0;
		uint32_t handle = dst->handle;
		rc = az_cmd_submit(gpu, start_dw, &handle, 1u, &fence);
		if (rc != 0) {
			return rc;
		}
		gpu->r2d_inited = true;
		return az_gpu_wait_fence(gpu, fence, timeout_ms);
	}

	/* 回退路径：硬件级联倍增填充 */
	const uint64_t total_dw = bytes / 4ULL;
	const uint32_t seed_dw = total_dw < 16ULL ? (uint32_t)total_dw : 16u;
	uint32_t steps = 0u;
	for (uint64_t sim = seed_dw; sim < total_dw;) {
		uint64_t rem = total_dw - sim;
		uint64_t step = sim < rem ? sim : rem;
		if (step > AZ_MEMCPY_MAX_DW) {
			step = AZ_MEMCPY_MAX_DW;
		}
		sim += step;
		steps++;
	}
	const uint32_t need_dw = seed_dw * 4u + steps * 7u + 4u;
	uint32_t start_dw = 0;
	int rc = az_cmd_begin(gpu, need_dw, &start_dw);
	if (rc != 0) {
		return rc;
	}

	for (uint32_t i = 0; i < seed_dw; i++) {
		az_cmd_put_mem_write32(gpu, base_iova + (uint64_t)i * 4ULL, pattern32);
	}

	uint64_t filled_dw = seed_dw;
	while (filled_dw < total_dw) {
		uint64_t rem_dw = total_dw - filled_dw;
		uint64_t step_dw = filled_dw < rem_dw ? filled_dw : rem_dw;
		if (step_dw > AZ_MEMCPY_MAX_DW) {
			step_dw = AZ_MEMCPY_MAX_DW;
		}
		az_emit_dw(gpu, az_pm4_type7(AZ_PM4_WAIT_MEM_WRITES, 0u));
		az_cmd_put_memcpy(gpu, base_iova, base_iova + filled_dw * 4ULL, (uint32_t)step_dw, false);
		filled_dw += step_dw;
	}
	az_cmd_put_flush_and_idle(gpu);

	uint32_t fence = 0;
	uint32_t handle = dst->handle;
	rc = az_cmd_submit(gpu, start_dw, &handle, 1u, &fence);
	if (rc != 0) {
		return rc;
	}
	return az_gpu_wait_fence(gpu, fence, timeout_ms);
}
