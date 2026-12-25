#ifndef FUXI_KALAMA_VENC_KERNEL_H
#define FUXI_KALAMA_VENC_KERNEL_H
#include "hakios.venc.h"
#include <stddef.h>
#include <stdint.h>

/* Kernel-private SM8550 Iris3 HFI Gen2 AVC hardware encoder core.
 * All functions run serialized on a sleepable owner mutex; kv_receive() runs
 * from the shared VPU deferred SID router (never a second ring reader).
 * wait() and wait_event() temporarily release that lock while preserving
 * session ownership, waking immediately on GIC SPI 174 IRQ completion. */
enum kv_region { KV_NS = 0, KV_NS_PIXEL = 1 };
enum kv_retirement { KV_NEVER_SENT, KV_CLOSE_ACKED, KV_QUARANTINE };
enum {
    KV_ARP = 0,
    KV_BIN = 1,
    KV_COMV = 2,
    KV_NONCOMV = 3,
    KV_LINE = 4,
    KV_DPB0 = 5,
    KV_DPB1 = 6,
    KV_RAW0 = 7,
    KV_NRAW = 6,
    KV_CODED0 = KV_RAW0 + KV_NRAW,
    KV_NCODED = 6,
    KV_NBUF = KV_CODED0 + KV_NCODED
};

struct kv_req {
    uint32_t type, port, index, bytes;
    enum kv_region region;
};
struct kv_map {
    uint64_t iova;
    void *cpu;
    uint32_t capacity;
    enum kv_region region;
};
struct kv_geometry {
    uint32_t width, height, fps, bitrate, gop_frames;
    uint32_t coded_w, coded_h, crop_right, crop_bottom;
    uint32_t y_stride, y_scanlines, uv_scanlines, uv_offset, raw_bytes, max_au_bytes;
    uint32_t bin_bytes, comv_bytes, non_comv_bytes, line_bytes, dpb_bytes, arp_bytes;
    uint32_t profile, level, cabac;
};

struct kv_session;
struct kv_provider {
    /* Returns 1 iff Iris3 VPU30 HFI, dual-SID SMMU pool, shared RX router and
     * M2-ENC selftest are online. */
    int (*ready)(void *core);
    /* Optional status reporter for VENC_IOC_CAPS (may be NULL in offline tests). */
    void (*status)(void *core, uint32_t *selftest_passed, uint32_t *active_sessions);
    /* Atomic private acquisition of SMMU-mapped non-secure DMA slots for this session.
     * On error publish no lease. On success bind unique SID before any write, zero
     * all DMA storage, map RAW and BITSTREAM slots into CPU, and return kv_map[]. */
    int (*acquire)(void *core, struct kv_session *, const struct kv_req *, size_t,
                   void **lease, uint32_t *sid, struct kv_map *);
    int (*ids)(void *lease, uint32_t *frame_id, uint32_t *packet_id);
    int (*send)(void *lease, const void *wire, size_t len);
    int (*wait)(void *lease, uint32_t packet_id, unsigned timeout_ms);
    /* Optional blocking wait for any session RX completion (RAW/CODED/DRAIN/FAULT). */
    int (*wait_event)(void *lease, unsigned timeout_ms);
    int (*sync)(void *lease, unsigned slot, int to_device, size_t offset, size_t len);
    /* Unbind/drain deferred callbacks before return. QUARANTINE holds backing/SID
     * until VPU reset/quiesce. */
    void (*retire)(void *lease, enum kv_retirement);
    /* Optional read-only diagnostics reporter when ready()==0 (selftest=0).
     * Never authorizes encoding: kv_ioctl forces flags=0 and selftest_passed=0. */
    void (*diag)(void *core, struct hakios_venc_caps *caps);
};

enum kv_state { KV_IDLE, KV_OPENING, KV_RUNNING, KV_DRAINING, KV_FAULT, KV_CLOSING };
struct kv_tag { uint64_t ns, tag; int valid; };
struct kv_event { unsigned slot, offset, length, flags; uint64_t ns, tag; };

struct kv_session {
    const struct kv_provider *provider;
    void *core, *lease;
    uint32_t sid;
    enum kv_state state;
    struct kv_geometry geom;
    unsigned sent, raw_started, coded_started, ack;
    uint32_t want_id, want_type, want_port, drain_id;
    uint32_t last_rx_err_type, last_rx_err_flags, last_rx_err_port;
    unsigned drain_ack, last, eos, headers, had_frame;
    unsigned raw_owned, coded_owned, coded_held, head, count, any_pts;
    uint64_t last_ns;
    uint64_t frames_submitted, frames_completed, bytes_encoded;
    struct kv_map map[KV_NBUF];
    struct kv_tag tag[16];
    struct kv_event events[KV_NCODED];
};

struct kv_copy {
    int (*in)(uint64_t, void *, size_t);
    int (*out)(const void *, uint64_t, size_t);
    uint8_t kernel_va; /* 0 = userland VA (<= INT64_MAX); 1 = kernel selftest high-half VA */
};

int kv_calc_geometry(const struct hakios_venc_open *o, struct kv_geometry *g);
void kv_init(struct kv_session *, const struct kv_provider *, void *core);
int kv_available(const struct kv_session *);
int kv_ioctl(struct kv_session *, unsigned long, void *, const struct kv_copy *);
int kv_receive(struct kv_session *, const void *, size_t);
int kv_service(struct kv_session *);
void kv_core_fault(struct kv_session *);
void kv_close(struct kv_session *);
int kv_xnu_ioctl(struct kv_session *, unsigned long, void *);
#endif
