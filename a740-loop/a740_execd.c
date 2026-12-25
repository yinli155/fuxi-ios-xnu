/*
 * a740_execd.c - Adreno 740 (SM8550 / KGSL) 秒级真机 PM4 硬件验证执行器
 *
 * 通过 /dev/kgsl-3d0 直接向真实 Adreno 740 硬件提交 PM4 IB1 命令流，
 * 采集硬件 ALWAYSON 19.2MHz 计时与 GPU Fault 快照，通过本地 TCP (配合 adb forward)
 * 为宿主机自动测试框架提供 1~3 秒级真机硬件执行与像素回读闭环。
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef __user
#define __user
#endif
#include "msm_kgsl.h"

#define A740_MAGIC 0x30343741u /* 'A740' */

enum a740_op {
	OP_INFO       = 1,
	OP_ALLOC      = 2,
	OP_FREE       = 3,
	OP_WRITE      = 4,
	OP_READ       = 5,
	OP_SUBMIT_PM4 = 6,
	OP_RESET_CTX  = 7,
	OP_SHUTDOWN   = 8,
};

struct __attribute__((packed)) a740_req_hdr {
	uint32_t magic;
	uint32_t op;
	uint32_t arg0;
	uint32_t arg1;
	uint32_t payload_len;
	uint32_t reserved;
};

struct __attribute__((packed)) a740_rsp_hdr {
	uint32_t magic;
	int32_t  status;
	uint64_t val0;
	uint64_t val1;
	uint64_t val2;
	uint32_t payload_len;
	uint32_t reserved;
};

struct __attribute__((packed)) a740_submit_ib_desc {
	uint64_t gpuaddr;     /* 0 表示紧跟的 inline PM4 数据 */
	uint32_t size_bytes;
	uint32_t bo_handle;   /* gpuaddr != 0 时的 BO 句柄(可选，0 则自动按地址查找) */
};

struct gpu_bo {
	bool     in_use;
	uint32_t handle;      /* 1..MAX_BOS 对外句柄 */
	uint32_t kgsl_id;
	uint64_t gpuaddr;
	size_t   req_size;
	size_t   mmap_size;
	void    *cpu_ptr;
};

#define MAX_BOS 256
#define MAX_INLINE_IB_BYTES (4u * 1024u * 1024u)

static int g_kgsl_fd = -1;
static uint32_t g_ctx_id = 0;
static struct kgsl_devinfo g_devinfo;
static uint64_t g_uche_gmem_vaddr = 0;
static struct gpu_bo g_bos[MAX_BOS];
static struct gpu_bo g_inline_cmd_bo;
static struct gpu_bo g_prof_bo;
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int safe_ioctl(int fd, unsigned long req, void *arg) {
	int ret;
	do {
		ret = ioctl(fd, req, arg);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static int read_full(int fd, void *buf, size_t len) {
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t n = recv(fd, p, len, 0);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (n == 0) return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len) {
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (n == 0) return -1;
		p += (size_t)n;
		len -= (size_t)n;
	}
	return 0;
}

static uint64_t read_sysfs_u64(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	unsigned long long v = 0;
	if (fscanf(f, "%llu", &v) != 1) v = 0;
	fclose(f);
	return (uint64_t)v;
}

static size_t read_fault_snapshot(char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	buf[0] = '\0';
	FILE *p = popen("dmesg | grep -iE 'kgsl|adreno|fault|hang|iommu|smmu' | tail -n 24 2>&1", "r");
	if (!p) return 0;
	size_t used = 0;
	while (used + 1 < cap) {
		size_t n = fread(buf + used, 1, cap - 1 - used, p);
		if (n == 0) break;
		used += n;
	}
	pclose(p);
	buf[used] = '\0';
	return used;
}

static int kgsl_alloc_raw(size_t size, uint32_t mode_flags, struct gpu_bo *out) {
	memset(out, 0, sizeof(*out));
	if (size == 0) size = 4096;
	size = (size + 4095u) & ~4095u;

	struct kgsl_gpumem_alloc_id req;
	memset(&req, 0, sizeof(req));
	req.size = size;
	if (mode_flags == 0) {
		/* 默认使用硬件 IO 一致性 + writeback，CPU/GPU 零拷贝读写立即一致 */
		req.flags = KGSL_MEMFLAGS_IOCOHERENT | (KGSL_CACHEMODE_WRITEBACK << KGSL_CACHEMODE_SHIFT);
	} else {
		req.flags = (KGSL_CACHEMODE_WRITECOMBINE << KGSL_CACHEMODE_SHIFT);
	}

	if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &req) != 0) {
		/* 若内核/硬件不支持 IOCOHERENT，自动回退 WRITECOMBINE */
		if (mode_flags == 0) {
			memset(&req, 0, sizeof(req));
			req.size = size;
			req.flags = (KGSL_CACHEMODE_WRITECOMBINE << KGSL_CACHEMODE_SHIFT);
			if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &req) != 0) {
				return -errno;
			}
		} else {
			return -errno;
		}
	}

	off_t off = (off_t)((uint64_t)req.id << 12);
	void *ptr = mmap(NULL, req.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, g_kgsl_fd, off);
	if (ptr == MAP_FAILED) {
		int e = errno;
		struct kgsl_gpumem_free_id fr = { .id = req.id };
		safe_ioctl(g_kgsl_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &fr);
		return -e;
	}

	out->in_use = true;
	out->kgsl_id = req.id;
	out->gpuaddr = req.gpuaddr;
	out->req_size = size;
	out->mmap_size = req.mmapsize;
	out->cpu_ptr = ptr;
	return 0;
}

static void kgsl_free_raw(struct gpu_bo *bo) {
	if (!bo || !bo->in_use) return;
	if (bo->cpu_ptr && bo->cpu_ptr != MAP_FAILED) {
		munmap(bo->cpu_ptr, bo->mmap_size);
	}
	struct kgsl_gpumem_free_id fr = { .id = bo->kgsl_id };
	safe_ioctl(g_kgsl_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &fr);
	memset(bo, 0, sizeof(*bo));
}

static int kgsl_create_ctx(void) {
	struct kgsl_drawctxt_create req;
	memset(&req, 0, sizeof(req));
	req.flags = KGSL_CONTEXT_SAVE_GMEM |
	            KGSL_CONTEXT_NO_GMEM_ALLOC |
	            KGSL_CONTEXT_PREAMBLE |
	            KGSL_CONTEXT_PER_CONTEXT_TS;
	if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DRAWCTXT_CREATE, &req) != 0) {
		/* 某些内核不认 PER_CONTEXT_TS 时回退 */
		memset(&req, 0, sizeof(req));
		req.flags = KGSL_CONTEXT_SAVE_GMEM |
		            KGSL_CONTEXT_NO_GMEM_ALLOC |
		            KGSL_CONTEXT_PREAMBLE;
		if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DRAWCTXT_CREATE, &req) != 0) {
			return -errno;
		}
	}
	g_ctx_id = req.drawctxt_id;
	return 0;
}

static void kgsl_destroy_ctx(void) {
	if (g_ctx_id != 0) {
		struct kgsl_drawctxt_destroy req = { .drawctxt_id = g_ctx_id };
		safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &req);
		g_ctx_id = 0;
	}
}

static int kgsl_init_all(void) {
	g_kgsl_fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
	if (g_kgsl_fd < 0) {
		perror("open /dev/kgsl-3d0");
		return -errno;
	}

	struct kgsl_device_getproperty prop;
	memset(&prop, 0, sizeof(prop));
	prop.type = KGSL_PROP_DEVICE_INFO;
	prop.value = &g_devinfo;
	prop.sizebytes = sizeof(g_devinfo);
	if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop) != 0) {
		perror("KGSL_PROP_DEVICE_INFO");
		return -errno;
	}

	memset(&prop, 0, sizeof(prop));
	prop.type = KGSL_PROP_UCHE_GMEM_VADDR;
	prop.value = &g_uche_gmem_vaddr;
	prop.sizebytes = sizeof(g_uche_gmem_vaddr);
	(void)safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop);

	int rc = kgsl_create_ctx();
	if (rc != 0) {
		fprintf(stderr, "kgsl_create_ctx failed: %d\n", rc);
		return rc;
	}

	rc = kgsl_alloc_raw(MAX_INLINE_IB_BYTES, 0, &g_inline_cmd_bo);
	if (rc != 0) {
		fprintf(stderr, "alloc inline cmd bo failed: %d\n", rc);
		return rc;
	}

	rc = kgsl_alloc_raw(4096, 0, &g_prof_bo);
	if (rc != 0) {
		fprintf(stderr, "alloc prof bo failed: %d\n", rc);
		return rc;
	}

	fprintf(stderr,
	    "a740_execd: ready device_id=%u chip_id=0x%08x gpu_id=%u gmem_size=%zu gmem_base=0x%lx uche_gmem=0x%llx ctx=%u\n",
	    g_devinfo.device_id, g_devinfo.chip_id, g_devinfo.gpu_id,
	    (size_t)g_devinfo.gmem_sizebytes, g_devinfo.gmem_gpubaseaddr,
	    (unsigned long long)g_uche_gmem_vaddr, g_ctx_id);
	return 0;
}

static struct gpu_bo *find_bo(uint32_t handle) {
	if (handle == 0 || handle > MAX_BOS) return NULL;
	struct gpu_bo *bo = &g_bos[handle - 1];
	return bo->in_use ? bo : NULL;
}

static struct gpu_bo *find_bo_by_gpuaddr(uint64_t gpuaddr) {
	for (uint32_t i = 0; i < MAX_BOS; i++) {
		if (!g_bos[i].in_use) continue;
		if (gpuaddr >= g_bos[i].gpuaddr && gpuaddr < g_bos[i].gpuaddr + g_bos[i].mmap_size) {
			return &g_bos[i];
		}
	}
	return NULL;
}

static int send_rsp(int cfd, int32_t status, uint64_t v0, uint64_t v1, uint64_t v2,
                    const void *payload, uint32_t plen) {
	struct a740_rsp_hdr rsp;
	memset(&rsp, 0, sizeof(rsp));
	rsp.magic = A740_MAGIC;
	rsp.status = status;
	rsp.val0 = v0;
	rsp.val1 = v1;
	rsp.val2 = v2;
	rsp.payload_len = plen;
	if (write_full(cfd, &rsp, sizeof(rsp)) != 0) return -1;
	if (plen > 0 && payload != NULL) {
		if (write_full(cfd, payload, plen) != 0) return -1;
	}
	return 0;
}

static void handle_client(int cfd) {
	int one = 1;
	setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	for (;;) {
		struct a740_req_hdr req;
		if (read_full(cfd, &req, sizeof(req)) != 0) break;
		if (req.magic != A740_MAGIC) {
			send_rsp(cfd, -EINVAL, 0, 0, 0, NULL, 0);
			break;
		}
		if (req.payload_len > 64u * 1024u * 1024u) {
			send_rsp(cfd, -E2BIG, 0, 0, 0, NULL, 0);
			break;
		}

		uint8_t *payload = NULL;
		if (req.payload_len > 0) {
			payload = (uint8_t *)malloc(req.payload_len);
			if (!payload) {
				send_rsp(cfd, -ENOMEM, 0, 0, 0, NULL, 0);
				break;
			}
			if (read_full(cfd, payload, req.payload_len) != 0) {
				free(payload);
				break;
			}
		}

		if (req.op == OP_INFO) {
			char info_json[512];
			uint64_t gpuclk = read_sysfs_u64("/sys/class/kgsl/kgsl-3d0/gpuclk");
			uint64_t faults = read_sysfs_u64("/sys/class/kgsl/kgsl-3d0/snapshot/faultcount");
			int n = snprintf(info_json, sizeof(info_json),
			    "{\"device_id\":%u,\"chip_id\":\"0x%08x\",\"gpu_id\":%u,"
			    "\"gmem_size\":%zu,\"gmem_base\":\"0x%lx\",\"uche_gmem\":\"0x%llx\","
			    "\"ctx_id\":%u,\"gpuclk\":%llu,\"faultcount\":%llu}",
			    g_devinfo.device_id, g_devinfo.chip_id, g_devinfo.gpu_id,
			    (size_t)g_devinfo.gmem_sizebytes, g_devinfo.gmem_gpubaseaddr,
			    (unsigned long long)g_uche_gmem_vaddr, g_ctx_id,
			    (unsigned long long)gpuclk, (unsigned long long)faults);
			send_rsp(cfd, 0, g_devinfo.chip_id, g_devinfo.gmem_sizebytes, g_uche_gmem_vaddr,
			    info_json, (uint32_t)(n > 0 ? n : 0));
		} else if (req.op == OP_ALLOC) {
			/* arg0 = size, arg1 = mode_flags (0=iocoherent, 1=wc) */
			int slot = -1;
			for (int i = 0; i < MAX_BOS; i++) {
				if (!g_bos[i].in_use) { slot = i; break; }
			}
			if (slot < 0) {
				send_rsp(cfd, -ENOSPC, 0, 0, 0, NULL, 0);
			} else {
				int rc = kgsl_alloc_raw(req.arg0, req.arg1, &g_bos[slot]);
				if (rc != 0) {
					send_rsp(cfd, rc, 0, 0, 0, NULL, 0);
				} else {
					g_bos[slot].handle = (uint32_t)(slot + 1);
					memset(g_bos[slot].cpu_ptr, 0, g_bos[slot].req_size);
					send_rsp(cfd, 0, g_bos[slot].gpuaddr, g_bos[slot].mmap_size, g_bos[slot].handle, NULL, 0);
				}
			}
		} else if (req.op == OP_FREE) {
			struct gpu_bo *bo = find_bo(req.arg0);
			if (!bo) {
				send_rsp(cfd, -ENOENT, 0, 0, 0, NULL, 0);
			} else {
				kgsl_free_raw(bo);
				send_rsp(cfd, 0, 0, 0, 0, NULL, 0);
			}
		} else if (req.op == OP_WRITE) {
			/* arg0 = handle, arg1 = offset, payload = bytes */
			struct gpu_bo *bo = find_bo(req.arg0);
			if (!bo) {
				send_rsp(cfd, -ENOENT, 0, 0, 0, NULL, 0);
			} else if ((uint64_t)req.arg1 + req.payload_len > bo->mmap_size) {
				send_rsp(cfd, -ERANGE, 0, 0, 0, NULL, 0);
			} else {
				if (req.payload_len > 0) {
					memcpy((uint8_t *)bo->cpu_ptr + req.arg1, payload, req.payload_len);
					__sync_synchronize();
				}
				send_rsp(cfd, 0, req.payload_len, 0, 0, NULL, 0);
			}
		} else if (req.op == OP_READ) {
			/* arg0 = handle, arg1 = offset, reserved = read_len */
			struct gpu_bo *bo = find_bo(req.arg0);
			uint32_t rlen = req.reserved;
			if (!bo) {
				send_rsp(cfd, -ENOENT, 0, 0, 0, NULL, 0);
			} else if ((uint64_t)req.arg1 + rlen > bo->mmap_size) {
				send_rsp(cfd, -ERANGE, 0, 0, 0, NULL, 0);
			} else {
				__sync_synchronize();
				send_rsp(cfd, 0, rlen, 0, 0, (uint8_t *)bo->cpu_ptr + req.arg1, rlen);
			}
		} else if (req.op == OP_RESET_CTX) {
			kgsl_destroy_ctx();
			int rc = kgsl_create_ctx();
			send_rsp(cfd, rc, g_ctx_id, 0, 0, NULL, 0);
		} else if (req.op == OP_SUBMIT_PM4) {
			/* arg0 = num_ibs (1..16), arg1 = timeout_ms */
			uint32_t num_ibs = req.arg0;
			uint32_t timeout_ms = req.arg1 ? req.arg1 : 2000u;
			if (num_ibs == 0 || num_ibs > 16 ||
			    req.payload_len < num_ibs * sizeof(struct a740_submit_ib_desc)) {
				send_rsp(cfd, -EINVAL, 0, 0, 0, NULL, 0);
			} else {
				struct a740_submit_ib_desc *descs = (struct a740_submit_ib_desc *)payload;
				size_t inline_off = num_ibs * sizeof(struct a740_submit_ib_desc);
				size_t cmd_cursor = 0;
				struct kgsl_command_object cmds[16];
				memset(cmds, 0, sizeof(cmds));
				int parse_err = 0;

				for (uint32_t i = 0; i < num_ibs; i++) {
					uint32_t sz = descs[i].size_bytes;
					if (sz == 0 || (sz & 3u) != 0) {
						parse_err = -EINVAL;
						break;
					}
					if (descs[i].gpuaddr == 0) {
						if (inline_off + sz > req.payload_len ||
						    cmd_cursor + sz > g_inline_cmd_bo.mmap_size) {
							parse_err = -ERANGE;
							break;
						}
						memcpy((uint8_t *)g_inline_cmd_bo.cpu_ptr + cmd_cursor,
						    payload + inline_off, sz);
						cmds[i].offset = cmd_cursor;
						cmds[i].gpuaddr = g_inline_cmd_bo.gpuaddr + cmd_cursor;
						cmds[i].size = sz;
						cmds[i].flags = KGSL_CMDLIST_IB;
						cmds[i].id = g_inline_cmd_bo.kgsl_id;
						inline_off += sz;
						cmd_cursor = (cmd_cursor + sz + 63u) & ~63u;
					} else {
						struct gpu_bo *bo = descs[i].bo_handle ?
						    find_bo(descs[i].bo_handle) : find_bo_by_gpuaddr(descs[i].gpuaddr);
						if (!bo) {
							parse_err = -ENOENT;
							break;
						}
						cmds[i].offset = descs[i].gpuaddr - bo->gpuaddr;
						cmds[i].gpuaddr = descs[i].gpuaddr;
						cmds[i].size = sz;
						cmds[i].flags = KGSL_CMDLIST_IB;
						cmds[i].id = bo->kgsl_id;
					}
				}

				if (parse_err != 0) {
					send_rsp(cfd, parse_err, 0, 0, 0, NULL, 0);
				} else {
					__sync_synchronize();
					struct kgsl_cmdbatch_profiling_buffer *prof =
					    (struct kgsl_cmdbatch_profiling_buffer *)g_prof_bo.cpu_ptr;
					memset(prof, 0, sizeof(*prof));
					struct kgsl_command_object prof_obj;
					memset(&prof_obj, 0, sizeof(prof_obj));
					prof_obj.offset = 0;
					prof_obj.gpuaddr = g_prof_bo.gpuaddr;
					prof_obj.size = sizeof(*prof);
					prof_obj.flags = KGSL_OBJLIST_MEMOBJ | KGSL_OBJLIST_PROFILE;
					prof_obj.id = g_prof_bo.kgsl_id;

					uint64_t fault_before = read_sysfs_u64("/sys/class/kgsl/kgsl-3d0/snapshot/faultcount");
					uint64_t t0 = mono_ns();

					struct kgsl_gpu_command cmd;
					memset(&cmd, 0, sizeof(cmd));
					cmd.flags = KGSL_CMDBATCH_SUBMIT_IB_LIST | KGSL_CMDBATCH_PROFILING;
					cmd.cmdlist = (uintptr_t)cmds;
					cmd.cmdsize = sizeof(struct kgsl_command_object);
					cmd.numcmds = num_ibs;
					cmd.objlist = (uintptr_t)&prof_obj;
					cmd.objsize = sizeof(struct kgsl_command_object);
					cmd.numobjs = 1;
					cmd.context_id = g_ctx_id;

					int rc = safe_ioctl(g_kgsl_fd, IOCTL_KGSL_GPU_COMMAND, &cmd);
					int err = (rc == 0) ? 0 : -errno;

					if (err == 0) {
						struct kgsl_device_waittimestamp_ctxtid wt;
						memset(&wt, 0, sizeof(wt));
						wt.context_id = g_ctx_id;
						wt.timestamp = cmd.timestamp;
						wt.timeout = timeout_ms;
						if (safe_ioctl(g_kgsl_fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wt) != 0) {
							err = -errno;
						}
					}

					uint64_t wall_ns = mono_ns() - t0;
					__sync_synchronize();
					uint64_t fault_after = read_sysfs_u64("/sys/class/kgsl/kgsl-3d0/snapshot/faultcount");
					uint64_t fault_delta = (fault_after >= fault_before) ? (fault_after - fault_before) : 0;

					uint64_t gpu_exec_ns = 0;
					uint64_t gpu_total_ns = 0;
					if (prof->gpu_ticks_retired >= prof->gpu_ticks_submitted && prof->gpu_ticks_submitted != 0) {
						gpu_exec_ns = ((prof->gpu_ticks_retired - prof->gpu_ticks_submitted) * 1000000000ULL) / 19200000ULL;
					}
					if (prof->gpu_ticks_retired >= prof->gpu_ticks_queued && prof->gpu_ticks_queued != 0) {
						gpu_total_ns = ((prof->gpu_ticks_retired - prof->gpu_ticks_queued) * 1000000000ULL) / 19200000ULL;
					}

					if (err != 0 || fault_delta > 0) {
						char snap[4096];
						size_t slen = read_fault_snapshot(snap, sizeof(snap));
						/* 发生 Fault/Hang 后自动重建干净上下文，保证下一轮不死 */
						kgsl_destroy_ctx();
						(void)kgsl_create_ctx();
						int32_t st = (err != 0) ? err : -EIO;
						send_rsp(cfd, st, gpu_exec_ns, wall_ns, fault_delta, snap, (uint32_t)slen);
					} else {
						send_rsp(cfd, 0, gpu_exec_ns, wall_ns, gpu_total_ns, NULL, 0);
					}
				}
			}
		} else if (req.op == OP_SHUTDOWN) {
			send_rsp(cfd, 0, 0, 0, 0, NULL, 0);
			g_stop = 1;
			free(payload);
			break;
		} else {
			send_rsp(cfd, -ENOSYS, 0, 0, 0, NULL, 0);
		}

		free(payload);
	}
}

int main(int argc, char **argv) {
	int port = 19090;
	if (argc >= 2) {
		port = atoi(argv[1]);
		if (port <= 0 || port > 65535) port = 19090;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	if (kgsl_init_all() != 0) {
		return 1;
	}

	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	if (sfd < 0) {
		perror("socket");
		return 1;
	}
	int one = 1;
	setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons((uint16_t)port);

	if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		perror("bind");
		close(sfd);
		return 1;
	}
	if (listen(sfd, 8) != 0) {
		perror("listen");
		close(sfd);
		return 1;
	}

	fprintf(stderr, "a740_execd: listening on 127.0.0.1:%d\n", port);
	while (!g_stop) {
		int cfd = accept(sfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) continue;
			perror("accept");
			break;
		}
		handle_client(cfd);
		close(cfd);
	}

	close(sfd);
	for (int i = 0; i < MAX_BOS; i++) kgsl_free_raw(&g_bos[i]);
	kgsl_free_raw(&g_prof_bo);
	kgsl_free_raw(&g_inline_cmd_bo);
	kgsl_destroy_ctx();
	if (g_kgsl_fd >= 0) close(g_kgsl_fd);
	return 0;
}
