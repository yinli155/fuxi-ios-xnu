/*
 * hakios_vdec_p010.h — Pure-C SM8550 Iris3 (VPU30 / HFI Gen2) 8-bit NV12 & 10-bit P010
 * geometry, TP10_UBWC DPB sizing, HFI_PROP_LINEAR_STRIDE_SCANLINE packing,
 * HFI_PROP_SIGNAL_COLOR_INFO decoding, and output-pool planning helpers.
 *
 * Shared cleanly between kernel (bsd/dev/hakios.fuxi_vdec.c, -mgeneral-regs-only safe)
 * and host O2 + ASan/UBSan unit tests.
 *
 * Hardware layout verified against both Linux mainline drivers/media/platform/qcom/iris
 * (iris_buffer.c, iris_hfi_gen2_command.c, iris_hfi_gen2_response.c) and Qualcomm SM8550
 * Kalama OEM driver (msm_media_info.h, hfi_buffer_iris3.h, msm_venc.c):
 *   - HFI_COLOR_FMT_NV12 = 1, HFI_COLOR_FMT_P010 = 3, HFI_COLOR_FMT_TP10_UBWC = 4
 *   - BIT_DEPTH_8 = (8 << 16) | 8, BIT_DEPTH_10 = (10 << 16) | 10
 *   - HFI_PROP_LINEAR_STRIDE_SCANLINE carries PIXEL stride = ALIGN(w, 128) for BOTH NV12 and P010,
 *     while linear memory byte stride is ALIGN(w, 128) for NV12 and ALIGN(w * 2, 256) for P010!
 *   - Linear P010 layout (16-bit LE MSB-aligned 10-bit Y + interleaved UV) is bit-for-bit identical
 *     to Apple CoreVideo kCVPixelFormatType_420YpCbCr10BiPlanar{Video,Full}Range ('x420' / 'xf20').
 */
#ifndef _HAKIOS_VDEC_P010_H
#define _HAKIOS_VDEC_P010_H

#include <stdint.h>
#include <stdbool.h>

#ifndef AZ_VDEC_P010_ALIGN_UP
#define AZ_VDEC_P010_ALIGN_UP(v, a)  (((uint32_t)(v) + ((uint32_t)(a) - 1u)) & ~((uint32_t)(a) - 1u))
#endif

#ifndef AZ_VDEC_P010_DIV_UP
#define AZ_VDEC_P010_DIV_UP(v, d)    (((uint32_t)(v) + ((uint32_t)(d) - 1u)) / (uint32_t)(d))
#endif

#define AZ_VDEC_P010_ROUNDUP(v, m)   (AZ_VDEC_P010_DIV_UP((v), (m)) * (uint32_t)(m))

/* SM8550 HFI Gen2 color format enums (verified in iris_hfi_gen2_defines.h & hfi_property.h) */
#define AZ_HFI_FMT_NV12_VAL          1u
#define AZ_HFI_FMT_NV12_UBWC_VAL     2u
#define AZ_HFI_FMT_P010_VAL          3u
#define AZ_HFI_FMT_TP10_UBWC_VAL     4u

/* Bit-depth HFI wire values */
#define AZ_HFI_BIT_DEPTH_8           ((8u << 16) | 8u)
#define AZ_HFI_BIT_DEPTH_10          ((10u << 16) | 10u)

/* Output pool memory caps: 8-bit strictly unchanged (284 MiB); 10-bit allows 4K TP10 DPB + P010 RAW (416 MiB) */
#define AZ_VDEC_OUT_CAP_8BIT         0x11c00000u  /* 284 MiB */
#define AZ_VDEC_OUT_CAP_10BIT        0x1a000000u  /* 416 MiB */

/* Input pool pre-alloc alignment & cap: 64px covers HEVC max CTU (64) and H.264 MB (16) */
#define AZ_VDEC_PREALLOC_MIN_DIM     192u         /* 3 * 64 */
#define AZ_VDEC_PREALLOC_ALIGN       64u          /* 1920x1080->1920x1088, 3840x2160->3840x2176 */
#define AZ_VDEC_IN_CAP_BYTES         0x0dc00000u  /* 220 MiB */
#define AZ_VDEC_HFI_PIPE_SM8550      4u
#define AZ_VDEC_CODEC_H264_VAL       1u
#define AZ_VDEC_CODEC_HEVC_VAL       2u

/* ITU-T H.273 / CICP values carried in HFI_PROP_SIGNAL_COLOR_INFO */
#define AZ_HFI_PRIMARIES_BT709       1u
#define AZ_HFI_PRIMARIES_BT2020      9u
#define AZ_HFI_PRIMARIES_P3_D65      12u
#define AZ_HFI_TRANSFER_BT709        1u
#define AZ_HFI_TRANSFER_SRGB         13u
#define AZ_HFI_TRANSFER_PQ           16u
#define AZ_HFI_TRANSFER_HLG          18u
#define AZ_HFI_MATRIX_BT709          1u
#define AZ_HFI_MATRIX_BT601_625      5u
#define AZ_HFI_MATRIX_BT601_525      6u
#define AZ_HFI_MATRIX_BT2020_NCL     9u
#define AZ_HFI_MATRIX_BT2020_CL      10u

/* High-bit metadata packed in hakios_vdec_dequeue.color_range (bit 0 preserved: 0=VIDEO, 1=FULL) */
#define AZ_VDEC_RANGE_MASK           0x00000001u
#define AZ_VDEC_META_P010_BIT        (1u << 8)
#define AZ_VDEC_META_PRIM_BT2020     (1u << 9)
#define AZ_VDEC_META_PRIM_P3         (1u << 10)
#define AZ_VDEC_META_XFER_PQ         (1u << 11)
#define AZ_VDEC_META_XFER_HLG        (1u << 12)
#define AZ_VDEC_META_MAT_BT2020      (1u << 13)
#define AZ_VDEC_META_MAT_BT709       (1u << 14)
#define AZ_VDEC_META_MAT_BT601       (1u << 15)

struct az_vdec_out_plan {
	bool     is_10bit;
	uint32_t dpb_cnt;
	uint32_t raw_cnt;
	uint32_t sz_dpb_each;       /* 4096-aligned bytes per DPB buffer (QC08C or TP10_UBWC) */
	uint32_t raw_need;          /* exact frame bytes (y_plane + uv_plane) */
	uint32_t sz_raw_each;       /* 4096-aligned bytes per RAW buffer */
	uint32_t stride_bytes;      /* linear memory byte stride per row (NV12: ALIGN(w,128); P010: ALIGN(w*2,256)) */
	uint32_t hfi_stride_pix;    /* pixel stride for HFI_PROP_LINEAR_STRIDE_SCANLINE: ALIGN(w, 128) */
	uint32_t scan_y;            /* ALIGN(h, 32) */
	uint32_t uv_offset;         /* byte offset of UV plane = stride_bytes * scan_y */
	uint32_t hfi_color_fmt;     /* AZ_HFI_FMT_NV12_VAL or AZ_HFI_FMT_P010_VAL */
	uint32_t out_cap_bytes;     /* cap applied (284 MiB or 416 MiB) */
	uint64_t total_out_bytes;   /* dpb_cnt * sz_dpb_each + raw_cnt * sz_raw_each */
};

/*
 * Check whether a PSC stream bit-depth is supported by this session.
 * - 8-bit (luma<=8 && chroma<=8, incl. 0 when firmware omits bit_depth): ALWAYS allowed for H.264 & HEVC.
 * - 10-bit (luma==10 && chroma==10): allowed ONLY when allow_10bit==true AND codec==HEVC.
 * - Any asymmetric, >10-bit, or H.264 10-bit stream: strictly rejected (falls back cleanly to SW).
 */
static inline bool
az_vdec_bit_depth_supported(uint32_t codec, bool allow_10bit, uint32_t luma_bd, uint32_t chroma_bd, bool *is_10bit_out)
{
	if (luma_bd <= 8u && chroma_bd <= 8u) {
		if (is_10bit_out != NULL) *is_10bit_out = false;
		return true;
	}
	/* codec == 2 is HAKIOS_VDEC_CODEC_HEVC */
	if (allow_10bit && codec == 2u && luma_bd == 10u && chroma_bd == 10u) {
		if (is_10bit_out != NULL) *is_10bit_out = true;
		return true;
	}
	if (is_10bit_out != NULL) *is_10bit_out = false;
	return false;
}

/* 8-bit NV12_UBWC (QC08C) DPB size — bit-exact match to existing az_calc_dpb_qc08c_sz. */
static inline uint32_t
az_vdec_calc_dpb_qc08c_sz(uint32_t w, uint32_t h)
{
	uint32_t dw = AZ_VDEC_P010_ALIGN_UP(w, 128u);
	uint32_t dh = AZ_VDEC_P010_ALIGN_UP(h, 32u);
	uint32_t ym_s = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(dw, 32u), 64u);
	uint32_t ym_p = AZ_VDEC_P010_ALIGN_UP(ym_s * AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(dh, 8u), 16u), 4096u);
	uint32_t yp   = AZ_VDEC_P010_ALIGN_UP(dw * dh, 4096u);
	uint32_t uvm_s = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(dw / 2u, 16u), 64u);
	uint32_t uvm_p = AZ_VDEC_P010_ALIGN_UP(uvm_s * AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(dh / 2u, 8u), 16u), 4096u);
	uint32_t uvp  = AZ_VDEC_P010_ALIGN_UP(dw * AZ_VDEC_P010_ALIGN_UP(dh / 2u, 32u), 4096u);

	return AZ_VDEC_P010_ALIGN_UP(ym_p + yp + uvm_p + uvp, 4096u);
}

/*
 * 10-bit TP10_UBWC (QC10C) DPB size — verified against Linux iris_buffer.c:357-391
 * and Qualcomm OEM msm_media_info.h VIDEO_Y_STRIDE_BYTES / VIDEO_RAW_BUFFER_SIZE (TP10C):
 *   y_w_pix      = ROUNDUP(w, 192)
 *   y_stride     = ALIGN(y_w_pix * 4 / 3, 256)
 *   y_scanlines  = ALIGN(h, 16)
 *   uv_scanlines = ALIGN((h + 1) >> 1, 16)
 *   y_meta       = ALIGN(ALIGN(DIV_UP(w, 48), 64) * ALIGN(DIV_UP(h, 4), 16), 4096)
 *   uv_meta      = ALIGN(ALIGN(DIV_UP((w + 1) >> 1, 24), 64) * ALIGN(DIV_UP((h + 1) >> 1, 4), 16), 4096)
 */
static inline uint32_t
az_vdec_calc_dpb_tp10c_sz(uint32_t w, uint32_t h)
{
	uint32_t y_w_pix = AZ_VDEC_P010_ROUNDUP(w, 192u);
	uint32_t y_stride = AZ_VDEC_P010_ALIGN_UP((y_w_pix * 4u) / 3u, 256u);
	uint32_t y_scan = AZ_VDEC_P010_ALIGN_UP(h, 16u);
	uint32_t uv_scan = AZ_VDEC_P010_ALIGN_UP((h + 1u) >> 1, 16u);

	uint32_t yp = AZ_VDEC_P010_ALIGN_UP(y_stride * y_scan, 4096u);
	uint32_t uvp = AZ_VDEC_P010_ALIGN_UP(y_stride * uv_scan, 4096u);

	uint32_t ym_s = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(w, 48u), 64u);
	uint32_t ym_h = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(h, 4u), 16u);
	uint32_t ym_p = AZ_VDEC_P010_ALIGN_UP(ym_s * ym_h, 4096u);

	uint32_t uvm_s = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP((w + 1u) >> 1, 24u), 64u);
	uint32_t uvm_h = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP((h + 1u) >> 1, 4u), 16u);
	uint32_t uvm_p = AZ_VDEC_P010_ALIGN_UP(uvm_s * uvm_h, 4096u);

	return AZ_VDEC_P010_ALIGN_UP(ym_p + yp + uvm_p + uvp, 4096u);
}

/* Linear NV12 RAW size (8-bit): stride_bytes = ALIGN(w, 128), hfi_stride_pix = ALIGN(w, 128). */
static inline uint32_t
az_vdec_calc_raw_nv12_sz(uint32_t w, uint32_t h,
    uint32_t *stride_bytes_out, uint32_t *hfi_stride_pix_out, uint32_t *scan_out, uint32_t *uv_off_out)
{
	uint32_t sy = AZ_VDEC_P010_ALIGN_UP(w, 128u);
	uint32_t sc = AZ_VDEC_P010_ALIGN_UP(h, 32u);
	uint32_t y_bytes = sy * sc;
	uint32_t uv_bytes = sy * (sc / 2u);

	if (stride_bytes_out != NULL) *stride_bytes_out = sy;
	if (hfi_stride_pix_out != NULL) *hfi_stride_pix_out = sy;
	if (scan_out != NULL) *scan_out = sc;
	if (uv_off_out != NULL) *uv_off_out = y_bytes;
	return y_bytes + uv_bytes;
}

/*
 * Linear P010 RAW size (10-bit, 16-bit LE MSB-aligned samples):
 *   hfi_stride_pix = ALIGN(w, 128)        (sent in HFI_PROP_LINEAR_STRIDE_SCANLINE!)
 *   stride_bytes   = ALIGN(w * 2, 256)    (== hfi_stride_pix * 2; exact byte stride in RAM & CVPixelBuffer!)
 *   scan_y         = ALIGN(h, 32)
 *   uv_scanlines   = scan_y / 2           (multiple of 16 since scan_y is multiple of 32)
 */
static inline uint32_t
az_vdec_calc_raw_p010_sz(uint32_t w, uint32_t h,
    uint32_t *stride_bytes_out, uint32_t *hfi_stride_pix_out, uint32_t *scan_out, uint32_t *uv_off_out)
{
	uint32_t spix = AZ_VDEC_P010_ALIGN_UP(w, 128u);
	uint32_t sbytes = AZ_VDEC_P010_ALIGN_UP(w * 2u, 256u);
	uint32_t sc = AZ_VDEC_P010_ALIGN_UP(h, 32u);
	uint32_t y_bytes = sbytes * sc;
	uint32_t uv_bytes = sbytes * (sc / 2u);

	if (stride_bytes_out != NULL) *stride_bytes_out = sbytes;
	if (hfi_stride_pix_out != NULL) *hfi_stride_pix_out = spix;
	if (scan_out != NULL) *scan_out = sc;
	if (uv_off_out != NULL) *uv_off_out = y_bytes;
	return y_bytes + uv_bytes;
}

/* Pack HFI_PROP_LINEAR_STRIDE_SCANLINE payload (always in PIXEL units per Linux & OEM drivers). */
static inline void
az_vdec_pack_linear_stride(uint32_t hfi_stride_pix, uint32_t scan_y, uint32_t payload_out[2])
{
	payload_out[0] = (hfi_stride_pix << 16) | (scan_y & 0xffffu);
	payload_out[1] = (hfi_stride_pix << 16) | ((scan_y / 2u) & 0xffffu);
}

/* Compute complete output buffer plan for 8-bit NV12 or 10-bit P010. */
static inline bool
az_vdec_plan_out_pool(uint32_t w, uint32_t h, uint32_t min_out, bool is_10bit,
    uint32_t max_dpb_slots, uint32_t max_raw_slots, struct az_vdec_out_plan *plan)
{
	if (plan == NULL || w < 64u || h < 64u || w > 4096u || h > 4096u) {
		return false;
	}
	uint32_t dpb_cnt = (min_out < 4u) ? 4u : min_out;
	uint32_t raw_cnt = (min_out < 4u) ? 4u : min_out;
	if (dpb_cnt > max_dpb_slots) dpb_cnt = max_dpb_slots;
	if (raw_cnt > max_raw_slots) raw_cnt = max_raw_slots;

	uint32_t sz_dpb_each = is_10bit ? az_vdec_calc_dpb_tp10c_sz(w, h) : az_vdec_calc_dpb_qc08c_sz(w, h);
	uint32_t sbytes = 0u, spix = 0u, scan_y = 0u, uv_off = 0u;
	uint32_t raw_need = is_10bit
	    ? az_vdec_calc_raw_p010_sz(w, h, &sbytes, &spix, &scan_y, &uv_off)
	    : az_vdec_calc_raw_nv12_sz(w, h, &sbytes, &spix, &scan_y, &uv_off);
	uint32_t sz_raw_each = AZ_VDEC_P010_ALIGN_UP(raw_need, 4096u);
	uint32_t cap = is_10bit ? AZ_VDEC_OUT_CAP_10BIT : AZ_VDEC_OUT_CAP_8BIT;

	while (raw_cnt > 4u &&
	    (uint64_t)sz_dpb_each * dpb_cnt + (uint64_t)sz_raw_each * raw_cnt > (uint64_t)cap) {
		raw_cnt--;
	}
	uint64_t total = (uint64_t)sz_dpb_each * dpb_cnt + (uint64_t)sz_raw_each * raw_cnt;
	if (total > (uint64_t)cap) {
		return false;
	}

	plan->is_10bit = is_10bit;
	plan->dpb_cnt = dpb_cnt;
	plan->raw_cnt = raw_cnt;
	plan->sz_dpb_each = sz_dpb_each;
	plan->raw_need = raw_need;
	plan->sz_raw_each = sz_raw_each;
	plan->stride_bytes = sbytes;
	plan->hfi_stride_pix = spix;
	plan->scan_y = scan_y;
	plan->uv_offset = uv_off;
	plan->hfi_color_fmt = is_10bit ? AZ_HFI_FMT_P010_VAL : AZ_HFI_FMT_NV12_VAL;
	plan->out_cap_bytes = cap;
	plan->total_out_bytes = total;
	return true;
}

/*
 * Pack firmware HFI_PROP_SIGNAL_COLOR_INFO + bit depth into hakios_vdec_dequeue.color_range:
 * - Legacy 8-bit callers (allow_10bit == false): strictly returns 0 (VIDEO) or 1 (FULL), 100% ABI compatible!
 * - 10-bit-aware callers (allow_10bit == true): bit 0 stays 0/1 (VIDEO/FULL), high bits carry P010 + CICP tags.
 */
static inline uint32_t
az_vdec_pack_color_meta(uint32_t hfi_color_info, bool is_10bit, bool allow_10bit)
{
	uint32_t range = ((hfi_color_info & 0x02000000u) != 0u) ? 1u : 0u;
	if (!allow_10bit) {
		return range;
	}
	uint32_t flags = range;
	if (is_10bit) {
		flags |= AZ_VDEC_META_P010_BIT;
	}
	uint32_t vst_present = (hfi_color_info >> 29) & 1u;
	uint32_t col_present = (hfi_color_info >> 24) & 1u;
	if (vst_present != 0u && col_present != 0u) {
		uint32_t mat = hfi_color_info & 0xffu;
		uint32_t xfer = (hfi_color_info >> 8) & 0xffu;
		uint32_t prim = (hfi_color_info >> 16) & 0xffu;
		if (prim == AZ_HFI_PRIMARIES_BT2020) {
			flags |= AZ_VDEC_META_PRIM_BT2020;
		} else if (prim == AZ_HFI_PRIMARIES_P3_D65) {
			flags |= AZ_VDEC_META_PRIM_P3;
		}
		if (xfer == AZ_HFI_TRANSFER_PQ) {
			flags |= AZ_VDEC_META_XFER_PQ;
		} else if (xfer == AZ_HFI_TRANSFER_HLG) {
			flags |= AZ_VDEC_META_XFER_HLG;
		}
		if (mat == AZ_HFI_MATRIX_BT2020_NCL || mat == AZ_HFI_MATRIX_BT2020_CL) {
			flags |= AZ_VDEC_META_MAT_BT2020;
		} else if (mat == AZ_HFI_MATRIX_BT709) {
			flags |= AZ_VDEC_META_MAT_BT709;
		} else if (mat == AZ_HFI_MATRIX_BT601_525 || mat == AZ_HFI_MATRIX_BT601_625) {
			flags |= AZ_VDEC_META_MAT_BT601;
		}
	}
	return flags;
}

/*
 * Validate userland dequeue destination buffer geometry for 8-bit NV12 (bpc=1) or 10-bit P010 (bpc=2).
 * Returns false if destination buffer is too small (caller should return HAKIOS_VDEC_STATUS_RES_CHANGE).
 */
static inline bool
az_vdec_dequeue_dst_fits(uint64_t out_y_ptr, uint64_t out_uv_ptr,
    uint32_t out_y_stride, uint32_t out_y_cap,
    uint32_t out_uv_stride, uint32_t out_uv_cap,
    uint32_t crop_w, uint32_t crop_h, bool is_10bit)
{
	if (out_y_ptr == 0ULL || out_uv_ptr == 0ULL || crop_w == 0u || crop_h < 2u) {
		return false;
	}
	uint32_t bpc = is_10bit ? 2u : 1u;
	uint32_t y_row_bytes = crop_w * bpc;
	uint32_t uv_w_samples = (crop_w + 1u) & ~1u;
	uint32_t uv_row_bytes = uv_w_samples * bpc;
	uint32_t uv_h = crop_h / 2u;

	if (out_y_stride < y_row_bytes || out_uv_stride < uv_row_bytes) {
		return false;
	}
	if ((uint64_t)out_y_stride * crop_h > (uint64_t)out_y_cap ||
	    (uint64_t)out_uv_stride * uv_h > (uint64_t)out_uv_cap) {
		return false;
	}
	return true;
}

/* Validate decoded frame crop bounds against linear DMA plane stride_bytes and scan_y. */
static inline bool
az_vdec_dequeue_src_valid(uint32_t crop_x, uint32_t crop_y, uint32_t crop_w, uint32_t crop_h,
    uint32_t stride_bytes, uint32_t scan_y, bool is_10bit)
{
	if (crop_w == 0u || crop_h < 2u || stride_bytes == 0u || scan_y < 2u) {
		return false;
	}
	uint32_t bpc = is_10bit ? 2u : 1u;
	if ((uint64_t)(crop_x + crop_w) * bpc > (uint64_t)stride_bytes) {
		return false;
	}
	if (crop_y + crop_h > scan_y) {
		return false;
	}
	return true;
}

/*
 * Align VDEC input-pool pre-allocation dimensions to SM8550 Iris3 macroblock/CTU boundaries
 * so coded SPS dimensions reported at PSC (e.g. HEVC 3840x2160 -> 3840x2176,
 * 1920x1080 -> 1920x1088, H.264 1920x1080 -> 1920x1088) NEVER trip the pre-alloc check
 * in az_vdec_handle_psc_locked().
 *   - Floor: AZ_VDEC_PREALLOC_MIN_DIM = 192 (3 * 64)
 *   - Granularity: AZ_VDEC_PREALLOC_ALIGN = 64 (HEVC max CTU; multiple of 16px H.264 MB & 32px CTU)
 *   - Ceiling: max_dim (4096, exact multiple of 64)
 */
static inline uint32_t
az_vdec_align_prealloc_dim(uint32_t dim, uint32_t max_dim)
{
	uint32_t eff = (dim > AZ_VDEC_PREALLOC_MIN_DIM) ? dim : AZ_VDEC_PREALLOC_MIN_DIM;
	uint32_t aligned = AZ_VDEC_P010_ALIGN_UP(eff, AZ_VDEC_PREALLOC_ALIGN);
	if (max_dim >= AZ_VDEC_PREALLOC_MIN_DIM && aligned > max_dim) {
		aligned = max_dim;
	}
	return aligned;
}

static inline uint32_t
az_vdec_calc_persist_sz(uint32_t codec)
{
	if (codec == AZ_VDEC_CODEC_HEVC_VAL) {
		return AZ_VDEC_P010_ALIGN_UP(1024u * 100u + 3072u * 48u + (128u * 32u + 1u) * 4u + 32u * 4096u, 4096u);
	}
	return AZ_VDEC_P010_ALIGN_UP(512u * 288u + 3328u * 66u + 32u * 4096u, 4096u);
}

static inline uint32_t
az_vdec_calc_bin_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	uint32_t aw = AZ_VDEC_P010_ALIGN_UP(w, 16u);
	uint32_t ah = AZ_VDEC_P010_ALIGN_UP(h, 16u);
	uint32_t pix = aw * ah;
	uint32_t thresh = 1280u * 736u;
	uint32_t yuv = (pix <= thresh) ? ((thresh * 3u) >> 1) : ((pix * 3u) >> 1);
	uint32_t hdr_ratio = (codec == AZ_VDEC_CODEC_HEVC_VAL) ? 2u : 1u;
	uint32_t res_ratio = (codec == AZ_VDEC_CODEC_HEVC_VAL) ? 2u : 3u;
	uint32_t hdr = AZ_VDEC_P010_ALIGN_UP((yuv * hdr_ratio) / AZ_VDEC_HFI_PIPE_SM8550, 256u) * AZ_VDEC_HFI_PIPE_SM8550;
	uint32_t res = AZ_VDEC_P010_ALIGN_UP((yuv * res_ratio) / AZ_VDEC_HFI_PIPE_SM8550, 256u) * AZ_VDEC_HFI_PIPE_SM8550;

	return AZ_VDEC_P010_ALIGN_UP(hdr + res, 4096u);
}

/*
 * Monotonic COMV buffer sizing: reserves 20 ref slots up to FHD coded dims (1920x1088)
 * and 16 ref slots above FHD, clamped to the FHD floor so size is strictly non-decreasing
 * for all (w1 <= w2, h1 <= h2) in [64..4096]^2 (no cliff drop when dims cross 1920x1088).
 */
static inline uint32_t
az_vdec_calc_comv_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	uint32_t mbw = AZ_VDEC_P010_DIV_UP(w, 16u);
	uint32_t mbh = AZ_VDEC_P010_DIV_UP(h, 16u);

	if (codec == AZ_VDEC_CODEC_HEVC_VAL) {
		uint32_t per_frm = AZ_VDEC_P010_ALIGN_UP((mbw * mbh) << 8, 512u);
		uint32_t fhd_pf = AZ_VDEC_P010_ALIGN_UP((120u * 68u) << 8, 512u);
		if (per_frm <= fhd_pf) {
			return AZ_VDEC_P010_ALIGN_UP(per_frm * 20u + 512u, 4096u);
		}
		uint32_t sz = AZ_VDEC_P010_ALIGN_UP(per_frm * 16u + 512u, 4096u);
		uint32_t fhd_floor = AZ_VDEC_P010_ALIGN_UP(fhd_pf * 20u + 512u, 4096u);
		return (sz < fhd_floor) ? fhd_floor : sz;
	}
	{
		uint32_t cz_w = AZ_VDEC_P010_ALIGN_UP(mbw << 2, 16u);
		uint32_t mv_w = AZ_VDEC_P010_ALIGN_UP(mbw << 7, 16u);
		uint32_t half_h = (mbh + 1u) >> 1;
		uint32_t cz = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(cz_w * half_h, 64u) << 1, 512u);
		uint32_t mv = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(mv_w * half_h, 64u) << 1, 512u);
		uint32_t per_frm = mv + cz + 512u;

		uint32_t f_cz = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(120u << 2, 16u) * 34u, 64u) << 1, 512u);
		uint32_t f_mv = AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(120u << 7, 16u) * 34u, 64u) << 1, 512u);
		uint32_t fhd_pf = f_mv + f_cz + 512u;
		if (per_frm <= fhd_pf) {
			return AZ_VDEC_P010_ALIGN_UP(per_frm * 20u + 512u, 4096u);
		}
		uint32_t sz = AZ_VDEC_P010_ALIGN_UP(per_frm * 16u + 512u, 4096u);
		uint32_t fhd_floor = AZ_VDEC_P010_ALIGN_UP(fhd_pf * 20u + 512u, 4096u);
		return (sz < fhd_floor) ? fhd_floor : sz;
	}
}

static inline uint32_t
az_vdec_calc_non_comv_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	if (codec == AZ_VDEC_CODEC_HEVC_VAL) {
		uint32_t lcu_w = AZ_VDEC_P010_ALIGN_UP(w, 64u) / 16u;
		uint32_t lcu_h = AZ_VDEC_P010_ALIGN_UP(h, 64u) / 16u;
		uint32_t slices = AZ_VDEC_P010_ALIGN_UP(lcu_w * lcu_h * 32u, 256u);
		if (slices > 3601u) {
			slices = 3601u;
		}
		uint32_t bse = 2u * slices * 64u;
		uint32_t vpp = 2u * AZ_VDEC_P010_ALIGN_UP(slices, 4u) * 256u;
		if (vpp > (1u << 20)) {
			vpp = (1u << 20);
		}
		uint32_t sz = AZ_VDEC_P010_ALIGN_UP(bse, 256u) + AZ_VDEC_P010_ALIGN_UP(vpp, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(32u * 20u * 22u * 4u, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(4u * lcu_w * lcu_h, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(32u * 2048u, 256u) + 4096u;
		return AZ_VDEC_P010_ALIGN_UP(sz, 4096u);
	}
	{
		uint32_t ah = AZ_VDEC_P010_ALIGN_UP(h, 32u);
		uint32_t slices = AZ_VDEC_P010_DIV_UP(ah, 16u) * 48u;
		if (slices > 1800u) {
			slices = 1800u;
		}
		uint32_t bse = slices * 128u;
		uint32_t vpp = slices * 512u;
		if (vpp > (1u << 20)) {
			vpp = (1u << 20);
		}
		return AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(bse, 256u) + AZ_VDEC_P010_ALIGN_UP(vpp, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(32u * 2048u, 256u), 4096u);
	}
}

static inline uint32_t
az_vdec_calc_line_sz(uint32_t codec, uint32_t w, uint32_t h)
{
	uint32_t pipes = AZ_VDEC_HFI_PIPE_SM8550;
	uint32_t vpss_top = AZ_VDEC_P010_ALIGN_UP((AZ_VDEC_P010_ALIGN_UP(w, 32u) / 32u) * 256u, 256u) + 31u * 256u;
	uint32_t vpss_alt = 32u * AZ_VDEC_P010_ALIGN_UP(h, 8u);
	uint32_t vpss_llb = AZ_VDEC_P010_ALIGN_UP((AZ_VDEC_P010_ALIGN_UP(h, 8u) / 2u) * 64u, 32u);
	uint32_t vpss_lb;
	uint32_t sz;

	if (vpss_alt > vpss_top) {
		vpss_top = vpss_alt;
	}
	vpss_lb = vpss_top * 2u + vpss_llb * 2u;

	if (codec == AZ_VDEC_CODEC_HEVC_VAL) {
		uint32_t aw64 = AZ_VDEC_P010_ALIGN_UP(w, 64u);
		uint32_t ah64 = AZ_VDEC_P010_ALIGN_UP(h, 64u);
		uint32_t se_l = ((h + 15u) / 8u) * 16u;
		sz = AZ_VDEC_P010_ALIGN_UP(640u * (aw64 + 8u) * 2u, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(64u * (aw64 / 16u), 256u) +
		    AZ_VDEC_P010_ALIGN_UP(64u * (ah64 / 16u), 256u) * pipes +
		    AZ_VDEC_P010_ALIGN_UP(se_l, 256u) * pipes +
		    AZ_VDEC_P010_ALIGN_UP(64u * ((w + 15u) >> 4), 256u) +
		    AZ_VDEC_P010_ALIGN_UP(384u * (AZ_VDEC_P010_ALIGN_UP(w, 16u) / 16u), 256u) +
		    AZ_VDEC_P010_ALIGN_UP(((w + 63u) >> 6) * 128u, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(((h + 63u) >> 6) * 128u, 256u) * pipes +
		    AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(h, 16u) * 32u, 256u) * 4u +
		    AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(w, 64u) * AZ_VDEC_P010_DIV_UP(h, 64u) * 128u, 256u);
	} else {
		uint32_t aw = AZ_VDEC_P010_ALIGN_UP(w, 16u);
		uint32_t ah = AZ_VDEC_P010_ALIGN_UP(h, 16u);
		uint32_t mbw = AZ_VDEC_P010_DIV_UP(w, 16u);
		uint32_t mbh = AZ_VDEC_P010_DIV_UP(h, 16u);
		sz = AZ_VDEC_P010_ALIGN_UP(640u * aw * 3u, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(64u * mbw, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(64u * mbh, 256u) * pipes +
		    AZ_VDEC_P010_ALIGN_UP(16u * mbw, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(16u * mbh, 256u) * pipes +
		    AZ_VDEC_P010_ALIGN_UP(384u * mbw, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(mbw << 7, 256u) +
		    AZ_VDEC_P010_ALIGN_UP(ah * 32u, 256u) * 2u +
		    AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_DIV_UP(w, 64u) * AZ_VDEC_P010_DIV_UP(h, 64u) * 128u, 256u);
	}
	return AZ_VDEC_P010_ALIGN_UP(AZ_VDEC_P010_ALIGN_UP(sz, 256u) + vpss_lb, 4096u);
}

/*
 * Bitstream slot sizing aligned to 64px CTU tiers:
 *   <= 720p CTU (1280x768)   -> 1 MiB/slot (no bloat when 1280x720 aligns to 1280x768)
 *   <= 1080p CTU (1920x1088) -> 2 MiB/slot (no bloat when 1920x1080 aligns to 1920x1088)
 *   >  1080p (2K/4K)         -> 4 MiB/slot
 */
static inline uint32_t
az_vdec_calc_bs_each_sz(uint32_t eff_w, uint32_t eff_h)
{
	uint64_t pix = (uint64_t)eff_w * (uint64_t)eff_h;
	if (pix > 1920ULL * 1088ULL) {
		return 4u * 1024u * 1024u;
	}
	if (pix > 1280ULL * 768ULL) {
		return 2u * 1024u * 1024u;
	}
	return 1u * 1024u * 1024u;
}

static inline uint64_t
az_vdec_calc_in_pool_sizes(uint32_t codec, uint32_t w, uint32_t h, uint32_t max_dim, uint32_t bs_slots,
    uint32_t *eff_w_out, uint32_t *eff_h_out,
    uint32_t *sz_persist_out, uint32_t *sz_bin_out, uint32_t *sz_comv_out,
    uint32_t *sz_non_comv_out, uint32_t *sz_line_out, uint32_t *sz_bs_out)
{
	uint32_t eff_w = az_vdec_align_prealloc_dim(w, max_dim);
	uint32_t eff_h = az_vdec_align_prealloc_dim(h, max_dim);
	uint32_t sz_persist = az_vdec_calc_persist_sz(codec);
	uint32_t sz_bin = az_vdec_calc_bin_sz(codec, eff_w, eff_h);
	uint32_t sz_comv = az_vdec_calc_comv_sz(codec, eff_w, eff_h);
	uint32_t sz_non_comv = az_vdec_calc_non_comv_sz(codec, eff_w, eff_h);
	uint32_t sz_line = az_vdec_calc_line_sz(codec, eff_w, eff_h);
	uint32_t sz_bs_each = az_vdec_calc_bs_each_sz(eff_w, eff_h);

	if (eff_w_out != NULL) *eff_w_out = eff_w;
	if (eff_h_out != NULL) *eff_h_out = eff_h;
	if (sz_persist_out != NULL) *sz_persist_out = sz_persist;
	if (sz_bin_out != NULL) *sz_bin_out = sz_bin;
	if (sz_comv_out != NULL) *sz_comv_out = sz_comv;
	if (sz_non_comv_out != NULL) *sz_non_comv_out = sz_non_comv;
	if (sz_line_out != NULL) *sz_line_out = sz_line;
	if (sz_bs_out != NULL) *sz_bs_out = sz_bs_each;
	return (uint64_t)sz_persist + sz_bin + sz_comv + sz_non_comv + sz_line +
	    (uint64_t)sz_bs_each * (uint64_t)bs_slots;
}

#endif /* _HAKIOS_VDEC_P010_H */
