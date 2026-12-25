#ifndef HAKIOS_VENC_H
#define HAKIOS_VENC_H
#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_VENC_DEVICE           "/dev/hakios-venc"
#define HAKIOS_VENC_ENCODER_ID       "com.hakios.videotoolbox.videoencoder.h264.iris3"
#define HAKIOS_VENC_ABI_VERSION      2u

#define HAKIOS_VENC_CAP_SESSION      (1u << 0)
#define HAKIOS_VENC_CAP_HW_IRIS3     (1u << 1)
#define HAKIOS_VENC_CAP_NATIVE_60FPS (1u << 2)
#define HAKIOS_VENC_CAP_FORCE_IDR    (1u << 3)
#define HAKIOS_VENC_CAP_NONSEC_ARP   (1u << 4)

#define HAKIOS_VENC_MIN_DIM          128u
#define HAKIOS_VENC_MAX_DIM          4096u
#define HAKIOS_VENC_MAX_FPS          60u
#define HAKIOS_VENC_MIN_BITRATE      100000u
#define HAKIOS_VENC_MAX_BITRATE      60000000u

#define HAKIOS_VENC_NV12_VIDEO       1u

#define HAKIOS_VENC_SUB_FORCE_IDR    (1u << 0)

#define HAKIOS_VENC_CONFIG           (1u << 0)
#define HAKIOS_VENC_FRAME            (1u << 1)
#define HAKIOS_VENC_IDR              (1u << 2)
#define HAKIOS_VENC_EOS              (1u << 3)

struct hakios_venc_caps {
    uint32_t abi_version;
    uint32_t flags;
    uint32_t min_width;
    uint32_t min_height;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_fps;
    uint32_t max_bitrate;
    uint32_t selftest_passed;
    uint32_t hw_sessions_active;
    uint32_t reserved[6];
    char     encoder_id[64];
};

struct hakios_venc_open {
    uint32_t abi_version;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate;
    uint32_t format;
    uint32_t gop_frames;
    uint32_t flags;
    uint32_t y_stride;
    uint32_t y_scanlines;
    uint32_t uv_offset;
    uint32_t raw_bytes;
    uint32_t max_au_bytes;
    uint32_t reserved[3];
};

struct hakios_venc_submit {
    uint64_t nv12_ptr;
    uint64_t user_tag;
    int64_t  pts_ns;
    uint32_t bytes;
    uint32_t flags;
    uint32_t timeout_ms;
    uint32_t reserved;
};

struct hakios_venc_dequeue {
    uint64_t out_ptr;
    uint64_t user_tag;
    int64_t  pts_ns;
    uint32_t cap;
    uint32_t bytes;
    uint32_t flags;
    uint32_t timeout_ms;
};

_Static_assert(sizeof(struct hakios_venc_caps) == 128, "v2 caps ABI");
_Static_assert(sizeof(struct hakios_venc_open) == 64, "v2 open ABI");
_Static_assert(sizeof(struct hakios_venc_submit) == 40, "v2 submit ABI");
_Static_assert(sizeof(struct hakios_venc_dequeue) == 40, "v2 dequeue ABI");

#define VENC_IOC_CAPS    _IOR('e', 1, struct hakios_venc_caps)
#define VENC_IOC_OPEN    _IOWR('e', 2, struct hakios_venc_open)
#define VENC_IOC_SUBMIT  _IOW('e', 3, struct hakios_venc_submit)
#define VENC_IOC_DEQUEUE _IOWR('e', 4, struct hakios_venc_dequeue)
#define VENC_IOC_DRAIN   _IO('e', 5)
#endif
