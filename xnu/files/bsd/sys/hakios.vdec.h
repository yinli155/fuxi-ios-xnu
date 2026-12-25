/*
 * /dev/hakios-vdec: AdrenoZero-VPU (SM8550 Iris v3) 多会话硬件视频解码 ABI 契约。
 *
 * 本头文件供 XNU 内核驱动 (drivers/video/hakios.fuxi_vdec.c) 与用户态 VideoToolbox
 * 桥接层 (userland/src/inject_media_kit.m) 共同包含，所有结构体均为显式对齐的 64-bit
 * 定长布局，无指针尺寸歧义：
 *   - 1 fd = 1 独立硬件解码会话（支持最多 8 路并发，close(fd) 自动彻底回收硬件资源）
 *   - 支持 H.264 (AVC) 与 HEVC (HVC1/HEV1) 8-bit 线性 NV12 硬件解码与原生 B 帧重排
 */
#ifndef _SYS_HAKIOS_VDEC_H_
#define _SYS_HAKIOS_VDEC_H_

#include <stdint.h>
#include <sys/ioccom.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAKIOS_VDEC_DEVICE              "/dev/hakios-vdec"
#define HAKIOS_VDEC_ABI_VERSION         1u
#define HAKIOS_VDEC_MAX_SESSIONS        8u
#define HAKIOS_VDEC_MIN_DIM             64u
#define HAKIOS_VDEC_MAX_DIM             4096u
#define HAKIOS_VDEC_MAX_SUBMIT_BYTES    (4u * 1024u * 1024u)
#define HAKIOS_VDEC_MAX_CSD_BYTES       (64u * 1024u)

/* 支持的硬件解码编解码器（8-bit） */
#define HAKIOS_VDEC_CODEC_H264          1u
#define HAKIOS_VDEC_CODEC_HEVC          2u

/* 输出线性 NV12 / P010 颜色范围（bit 0 向后兼容 0=VIDEO / 1=FULL） */
#define HAKIOS_VDEC_RANGE_VIDEO         0u      /* Limited / Video range ('420v' / 'x420') */
#define HAKIOS_VDEC_RANGE_FULL          1u      /* Full range ('420f' / 'xf20') */
#define HAKIOS_VDEC_RANGE_MASK          0x00000001u

/*
 * VDEC_IOC_DEQUEUE.color_range 高位色彩与位深标志（仅在启用 HAKIOS_VDEC_OPEN_ALLOW_10BIT 时置位，
 * 未启用时高位恒为 0，老 8-bit 调用方 100% 零感知零回归）：
 */
#define HAKIOS_VDEC_DEQ_FMT_P010        (1u << 8)  /* 输出为 10-bit 线性 P010 ('x420'/'xf20') */
#define HAKIOS_VDEC_DEQ_PRIM_BT2020     (1u << 9)  /* CICP primaries = BT.2020 (9) */
#define HAKIOS_VDEC_DEQ_PRIM_P3         (1u << 10) /* CICP primaries = Display P3 (12) */
#define HAKIOS_VDEC_DEQ_XFER_PQ         (1u << 11) /* CICP transfer = SMPTE ST 2084 PQ (16) */
#define HAKIOS_VDEC_DEQ_XFER_HLG        (1u << 12) /* CICP transfer = ITU-R BT.2100 HLG (18) */
#define HAKIOS_VDEC_DEQ_MAT_BT2020      (1u << 13) /* CICP matrix = BT.2020 (9/10) */
#define HAKIOS_VDEC_DEQ_MAT_BT709       (1u << 14) /* CICP matrix = BT.709 (1) */
#define HAKIOS_VDEC_DEQ_MAT_BT601       (1u << 15) /* CICP matrix = BT.601 (5/6) */
#define HAKIOS_VDEC_DEQ_ZERO_COPY       (1u << 16) /* r883 Tier 3: VPU DMA 直写 MiniIOSurface (out_iosurface_id 返回目标 SID) */

/* VDEC_IOC_OPEN.flags 位定义 */
#define HAKIOS_VDEC_OPEN_DECODE_ORDER   (1u << 0) /* 启用解码序立即出帧（无 TemporalProcessing 时 1 进 1 出） */
#define HAKIOS_VDEC_OPEN_ALLOW_10BIT    (1u << 1) /* 允许 SM8550 Iris3 HEVC Main10 10-bit -> 线性 P010 硬解 */

/* VDEC_IOC_SUBMIT.flags 位定义 */
#define HAKIOS_VDEC_SUBMIT_KEYFRAME     (1u << 0)
#define HAKIOS_VDEC_SUBMIT_CSD          (1u << 1)
#define HAKIOS_VDEC_SUBMIT_EOS          (1u << 2)

/* VDEC_IOC_DEQUEUE.status / VDEC_IOC_FLUSH.status 返回状态码 */
#define HAKIOS_VDEC_STATUS_OK           0u      /* 成功输出一帧线性 NV12 或刷新完成 */
#define HAKIOS_VDEC_STATUS_AGAIN        1u      /* 超时暂无新帧可取，非致命错误 */
#define HAKIOS_VDEC_STATUS_EOS          2u      /* 会话已排空结束 */
#define HAKIOS_VDEC_STATUS_RES_CHANGE   3u      /* 分辨率/裁剪尺寸变更，请按新宽高重调 DEQUEUE */
#define HAKIOS_VDEC_STATUS_ERROR        4u      /* 硬件或码流错误，调用方应优雅回退软解 */

/* VDEC_IOC_FLUSH.mode 模式定义 */
#define HAKIOS_VDEC_FLUSH_DRAIN         0u      /* 排空硬件 DPB 中全部延迟 B 帧 */
#define HAKIOS_VDEC_FLUSH_RESET         1u      /* Seek / 切视频：立即清空管线并丢弃未出帧 */

/* 1. 打开并初始化单路硬件解码会话（64 字节定长） */
struct hakios_vdec_open {
	uint32_t abi_version;           /* 入参：HAKIOS_VDEC_ABI_VERSION（0 按 v1 兼容） */
	uint32_t codec;                 /* 入参：HAKIOS_VDEC_CODEC_H264 / HAKIOS_VDEC_CODEC_HEVC */
	uint32_t width;                 /* 入参：初始编码宽度 (64..4096) */
	uint32_t height;                /* 入参：初始编码高度 (64..4096) */
	uint32_t flags;                 /* 入参：HAKIOS_VDEC_OPEN_*（默认 0=显示序） */
	uint32_t csd_len;               /* 入参：Annex-B SPS/PPS/VPS 长度（可为 0） */
	uint64_t csd_ptr;               /* 入参：用户态 Annex-B CSD 地址（可为 0） */
	uint32_t out_width;             /* 出参：对齐后的解码宽度 */
	uint32_t out_height;            /* 出参：对齐后的解码高度 */
	uint32_t crop_w;                /* 出参：有效可视宽度 */
	uint32_t crop_h;                /* 出参：有效可视高度 */
	uint32_t y_stride;              /* 出参：硬件 Y 平面步长（128B 对齐） */
	uint32_t uv_stride;             /* 出参：硬件 UV 平面步长（128B 对齐） */
	uint32_t uv_offset;             /* 出参：硬件 NV12 中 UV 平面偏移 */
	uint32_t max_frame_bytes;       /* 出参：单帧硬件 NV12 最大字节数 */
};

/* 2. 送入单帧 Annex-B 压缩码流（40 字节定长） */
struct hakios_vdec_submit {
	uint64_t in_ptr;                /* 入参：用户态 Annex-B 码流地址 */
	uint32_t in_len;                /* 入参：码流字节数（<= HAKIOS_VDEC_MAX_SUBMIT_BYTES） */
	uint32_t flags;                 /* 入参：HAKIOS_VDEC_SUBMIT_* */
	int64_t  pts_us;                /* 入参：显示时间戳（微秒，硬件原样透传） */
	uint64_t user_tag;              /* 入参：64-bit 调用方标签（硬件原样透传支持 B 帧重排） */
	uint32_t timeout_ms;            /* 入参：输入环满时最长等待毫秒数（0=默认 50ms） */
	uint32_t reserved;              /* 保留（传 0） */
};

/* 3. 取出按显示序完成解码的线性 NV12 帧（96 字节定长） */
struct hakios_vdec_dequeue {
	uint64_t out_y_ptr;             /* 入参：用户态目标 Y 平面地址 */
	uint64_t out_uv_ptr;            /* 入参：用户态目标 UV 平面地址 */
	uint32_t out_y_stride;          /* 入参：目标 Y 行步长（字节，须 >= crop_w） */
	uint32_t out_y_cap;             /* 入参：目标 Y 缓冲总容量（字节） */
	uint32_t out_uv_stride;         /* 入参：目标 UV 行步长（字节，须 >= crop_w） */
	uint32_t out_uv_cap;            /* 入参：目标 UV 缓冲总容量（字节） */
	uint32_t timeout_ms;            /* 入参：最长等待毫秒数（0=非阻塞） */
	uint32_t out_iosurface_id;      /* 入参：预留 M3+ 零拷贝 IOSurfaceID（首版传 0） */
	uint32_t status;                /* 出参：HAKIOS_VDEC_STATUS_* */
	uint32_t width;                 /* 出参：编码宽度 */
	uint32_t height;                /* 出参：编码高度 */
	uint32_t crop_x;                /* 出参：可视裁剪左偏移 */
	uint32_t crop_y;                /* 出参：可视裁剪上偏移 */
	uint32_t crop_w;                /* 出参：有效可视宽度（消除 1088 vs 1080 绿条） */
	uint32_t crop_h;                /* 出参：有效可视高度 */
	uint32_t color_range;           /* 出参：HAKIOS_VDEC_RANGE_VIDEO / FULL */
	int64_t  pts_us;                /* 出参：硬件原样回传的显示时间戳（微秒） */
	uint64_t user_tag;              /* 出参：硬件原样回传的 64-bit 调用方标签 */
	uint32_t y_stride;              /* 出参：硬件实际 Y 步长 */
	uint32_t uv_stride;             /* 出参：硬件实际 UV 步长 */
};

/* 4. 排空延迟 B 帧或重置解码管线（16 字节定长） */
struct hakios_vdec_flush {
	uint32_t mode;                  /* 入参：HAKIOS_VDEC_FLUSH_DRAIN / RESET */
	uint32_t timeout_ms;            /* 入参：最长等待毫秒数（0=默认 500ms） */
	uint32_t status;                /* 出参：HAKIOS_VDEC_STATUS_* */
	uint32_t reserved;              /* 保留（传 0） */
};

/* 5. r883 Tier 3: 预绑定用户态 MiniIOSurface 池用于 Iris3 VPU 零拷贝直写 (96 字节定长) */
#define HAKIOS_VDEC_MAX_ZC_SURFACES     16u /* r888: matches sids[16], 96 B ioctl ABI unchanged */

struct hakios_vdec_bind_raw {
	uint32_t count;                 /* 入参：0=解绑释放；1..16=绑定 sids[0..count-1] */
	uint32_t flags;                 /* 入参：保留传 0 */
	uint32_t sids[16];              /* 入参：不重复的 biplanar NV12/P010 MiniIOSurface IDs */
	uint32_t bound_count;           /* 出参：实际成功映射并生效的槽数 */
	uint32_t stride_bytes;          /* 出参：当前会话硬件 Y/UV 行步长（字节） */
	uint32_t scan_y;                /* 出参：当前会话硬件 Y 扫描行数（32 行对齐） */
	uint32_t raw_need;              /* 出参：单帧所需最小字节数 */
	uint32_t status;                /* 出参：HAKIOS_VDEC_STATUS_OK / ERROR / AGAIN */
	uint32_t reserved;              /* 保留（传 0） */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct hakios_vdec_open) == 64, "hakios_vdec_open must be 64 bytes");
_Static_assert(sizeof(struct hakios_vdec_submit) == 40, "hakios_vdec_submit must be 40 bytes");
_Static_assert(sizeof(struct hakios_vdec_dequeue) == 96, "hakios_vdec_dequeue must be 96 bytes");
_Static_assert(sizeof(struct hakios_vdec_flush) == 16, "hakios_vdec_flush must be 16 bytes");
_Static_assert(sizeof(struct hakios_vdec_bind_raw) == 96, "hakios_vdec_bind_raw must be 96 bytes");
_Static_assert(HAKIOS_VDEC_MAX_ZC_SURFACES == 16u && HAKIOS_VDEC_MAX_ZC_SURFACES <= (sizeof(((struct hakios_vdec_bind_raw *)0)->sids) / sizeof(uint32_t)), "r888 HAKIOS_VDEC_MAX_ZC_SURFACES must equal 16 and fit sids[16]");
#endif

#define VDEC_IOC_OPEN                   _IOWR('V', 1, struct hakios_vdec_open)
#define VDEC_IOC_SUBMIT                 _IOW ('V', 2, struct hakios_vdec_submit)
#define VDEC_IOC_DEQUEUE                _IOWR('V', 3, struct hakios_vdec_dequeue)
#define VDEC_IOC_FLUSH                  _IOWR('V', 4, struct hakios_vdec_flush)
#define VDEC_IOC_BIND_RAW_SURFACES      _IOWR('V', 5, struct hakios_vdec_bind_raw)
#define VDEC_IOC_RELEASE_RAW_SURFACE    _IOW ('V', 6, uint32_t)

#ifdef KERNEL
void hakios_fuxi_vdec_quiesce(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _SYS_HAKIOS_VDEC_H_ */
