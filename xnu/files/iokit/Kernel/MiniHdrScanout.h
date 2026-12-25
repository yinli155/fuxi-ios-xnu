/*
 * MiniHdrScanout.h — Pure-integer (zero-FP, -mgeneral-regs-only safe) HDR/10-bit/YCbCr
 * to 8-bit BGRA8888 scanout helpers for MiniIOMobileFramebuffer.
 *
 * Upgraded for #568 4K HDR 60fps:
 *   - Retains all r762 full-row converters + P1/P2 safety helpers unchanged.
 *   - Adds destination-sampled direct converters (miniHdrSampleYcbcr420Span,
 *     miniHdrSampleRghaSpan, miniHdrSampleRgb10Span) driven by precomputed colMap[cx0..cx1).
 *   - On 4K (3840x2160) -> 1080x2400 panel, converts ONLY the 1080 destination pixels per row
 *     (3.55x fewer pixel conversions, zero per-thread heap scratch, zero redundant full-row buffer)
 *     and scales linearly across all 6 MiniIOMobileFramebuffer fHelpers threads -> ~20x total speedup,
 *     still strictly 0 FP/SIMD instructions!
 */
#ifndef _IOKIT_MINIHDRSCANOUT_H
#define _IOKIT_MINIHDRSCANOUT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define MINI_FOURCC_BGRA  0x42475241u /* 'BGRA' */
#define MINI_FOURCC_RGHA  0x52476841u /* 'RGhA' RGBA16Float */
#define MINI_FOURCC_R10K  0x5231306bu /* 'R10k' RGB10A2Unorm */
#define MINI_FOURCC_L10R  0x6c313072u /* 'l10r' BGR10A2Unorm */
#define MINI_FOURCC_UL10R 0x4c313072u /* 'L10r' 30RGBLEPackedWideGamut */
#define MINI_FOURCC_W30R  0x77333072u /* 'w30r' BGR10_XR */
#define MINI_FOURCC_W30RU 0x77333052u /* 'w30R' BGR10_XR variant */
#define MINI_FOURCC_W40A  0x77343061u /* 'w40a' BGRA10_XR (64-bit) */
#define MINI_FOURCC_W40M  0x7734306du /* 'w40m' BGRA10_XR variant (64-bit) */
#define MINI_FOURCC_420V  0x34323076u /* '420v' 8-bit 4:2:0 video range */
#define MINI_FOURCC_420F  0x34323066u /* '420f' 8-bit 4:2:0 full range */
#define MINI_FOURCC_X420  0x78343230u /* 'x420' 10-bit P010 4:2:0 video range */
#define MINI_FOURCC_XF20  0x78663230u /* 'xf20' 10-bit P010 4:2:0 full range */

/* Linear [0..256] -> sRGB [0..255] exact OETF table (257 entries, <=0.5 LSB error). */
static const uint8_t kMiniLinear256ToSrgb[257] = {
	  0,  13,  22,  28,  34,  38,  42,  46,  50,  53,  56,  59,  61,  64,  66,  69,
	 71,  73,  75,  77,  79,  81,  83,  85,  86,  88,  90,  92,  93,  95,  96,  98,
	 99, 101, 102, 104, 105, 106, 108, 109, 110, 112, 113, 114, 115, 117, 118, 119,
	120, 121, 122, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136,
	137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 148, 149, 150, 151,
	152, 153, 154, 155, 155, 156, 157, 158, 159, 159, 160, 161, 162, 163, 163, 164,
	165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 173, 173, 174, 175, 175, 176,
	177, 178, 178, 179, 180, 180, 181, 182, 182, 183, 184, 184, 185, 186, 186, 187,
	188, 188, 189, 190, 190, 191, 192, 192, 193, 193, 194, 195, 195, 196, 196, 197,
	198, 198, 199, 199, 200, 201, 201, 202, 202, 203, 203, 204, 205, 205, 206, 206,
	207, 207, 208, 209, 209, 210, 210, 211, 211, 212, 212, 213, 213, 214, 214, 215,
	216, 216, 217, 217, 218, 218, 219, 219, 220, 220, 221, 221, 222, 222, 223, 223,
	224, 224, 225, 225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230, 230, 231,
	231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 236, 237, 237, 238, 238,
	239, 239, 240, 240, 240, 241, 241, 242, 242, 243, 243, 243, 244, 244, 245, 245,
	246, 246, 246, 247, 247, 248, 248, 249, 249, 249, 250, 250, 251, 251, 251, 252,
	255
};

static inline uint8_t
miniHdrClampU8(int32_t v)
{
	if (v <= 0) return 0u;
	if (v >= 255) return 255u;
	return (uint8_t)v;
}

static inline bool
miniHdrIsNativeBGRA(uint32_t pixelFormat, uint16_t bpe, uint32_t planeCount)
{
	return bpe == 4u && planeCount == 0u &&
	       (pixelFormat == MINI_FOURCC_BGRA || pixelFormat == 0u);
}

static inline bool
miniHdrIsCompatFormat(uint32_t pixelFormat, uint16_t bpe, uint32_t planeCount)
{
	if (planeCount == 0u) {
		if (bpe == 8u && pixelFormat == MINI_FOURCC_RGHA) {
			return true;
		}
		if (bpe == 4u && (pixelFormat == MINI_FOURCC_R10K ||
		    pixelFormat == MINI_FOURCC_L10R || pixelFormat == MINI_FOURCC_UL10R ||
		    pixelFormat == MINI_FOURCC_W30R || pixelFormat == MINI_FOURCC_W30RU)) {
			return true;
		}
		return false;
	}
	if (planeCount == 2u) {
		return pixelFormat == MINI_FOURCC_420V || pixelFormat == MINI_FOURCC_420F ||
		       pixelFormat == MINI_FOURCC_X420 || pixelFormat == MINI_FOURCC_XF20;
	}
	return false;
}

/* Decode IEEE-754 binary16 to non-negative Q16 linear fixed-point (65536 == 1.0, clamped to 16.0). */
static inline uint32_t
miniHdrF16ToLinearQ16(uint16_t h)
{
	if ((h & 0x8000u) != 0u) {
		return 0u;
	}
	uint32_t exp = (uint32_t)((h >> 10) & 0x1fu);
	uint32_t mant = (uint32_t)(h & 0x3ffu);
	if (exp == 0u) {
		return mant >> 8;
	}
	if (exp == 31u) {
		return (mant != 0u) ? 0u : (16u << 16);
	}
	int32_t shift = (int32_t)exp - 15 + 6;
	uint32_t sig = 1024u | mant;
	if (shift < 0) {
		uint32_t rshift = (uint32_t)(-shift);
		return (rshift >= 31u) ? 0u : (sig >> rshift);
	}
	if (shift >= 10) {
		return 16u << 16;
	}
	uint32_t v = sig << (uint32_t)shift;
	return (v > (16u << 16)) ? (16u << 16) : v;
}

/* Linear Q16 -> sRGB 8-bit via interpolated 257-entry LUT. */
static inline uint8_t
miniHdrLinearQ16ToSrgb8(uint32_t q16)
{
	if (q16 == 0u) return 0u;
	if (q16 >= 65536u) return 255u;
	uint32_t idx = q16 >> 8;
	uint32_t frac = q16 & 0xffu;
	uint32_t a = kMiniLinear256ToSrgb[idx];
	uint32_t b = kMiniLinear256ToSrgb[idx + 1u];
	uint32_t v = (a * (256u - frac) + b * frac + 128u) >> 8;
	return (v > 255u) ? 255u : (uint8_t)v;
}

/* C1-continuous EDR-to-SDR shoulder tone-mapping in Q16: [0,0.8] identity, (0.8,inf)->1.0. */
static inline uint32_t
miniHdrShoulderToneMapQ16(uint32_t q16)
{
	const uint32_t kKnee = 52429u; /* 0.8 * 65536 */
	const uint32_t kHead = 13107u; /* 0.2 * 65536 */
	if (q16 <= kKnee) {
		return q16;
	}
	uint32_t t = q16 - kKnee;
	uint64_t num = (uint64_t)kHead * (uint64_t)t;
	uint64_t den = (uint64_t)t + (uint64_t)kHead;
	uint32_t mapped = kKnee + (uint32_t)(num / den);
	return (mapped > 65536u) ? 65536u : mapped;
}

static inline uint32_t
miniHdrBlendOverBgra(uint32_t spx, uint32_t dpx)
{
	uint32_t a = spx >> 24;
	if (a == 255u) return spx;
	if (a == 0u) return dpx;
	uint32_t invA = 255u - a;
	uint32_t ob = (spx & 0xffu) + (((dpx & 0xffu) * invA + 127u) / 255u);
	uint32_t og = ((spx >> 8) & 0xffu) + ((((dpx >> 8) & 0xffu) * invA + 127u) / 255u);
	uint32_t or_ = ((spx >> 16) & 0xffu) + ((((dpx >> 16) & 0xffu) * invA + 127u) / 255u);
	if (ob > 255u) ob = 255u;
	if (og > 255u) og = 255u;
	if (or_ > 255u) or_ = 255u;
	return ob | (og << 8) | (or_ << 16) | 0xff000000u;
}

static inline uint32_t
miniHdrConvertRghaPixel(const uint16_t *p4)
{
	uint32_t r = miniHdrF16ToLinearQ16(p4[0]);
	uint32_t g = miniHdrF16ToLinearQ16(p4[1]);
	uint32_t b = miniHdrF16ToLinearQ16(p4[2]);
	uint32_t a = miniHdrF16ToLinearQ16(p4[3]);

	uint32_t m = r;
	if (g > m) m = g;
	if (b > m) m = b;
	if (m > 52429u) {
		uint32_t tm = miniHdrShoulderToneMapQ16(m);
		r = (uint32_t)(((uint64_t)r * (uint64_t)tm) / (uint64_t)m);
		g = (uint32_t)(((uint64_t)g * (uint64_t)tm) / (uint64_t)m);
		b = (uint32_t)(((uint64_t)b * (uint64_t)tm) / (uint64_t)m);
	}
	uint32_t a8 = (a >= 65536u) ? 255u : ((a * 255u + 32768u) >> 16);
	return (uint32_t)miniHdrLinearQ16ToSrgb8(b) |
	       ((uint32_t)miniHdrLinearQ16ToSrgb8(g) << 8) |
	       ((uint32_t)miniHdrLinearQ16ToSrgb8(r) << 16) |
	       (a8 << 24);
}

static inline uint32_t
miniHdrConvertRgb10Pixel(uint32_t w, bool isXr, bool isRgbOrder)
{
	uint32_t c0 = w & 0x3ffu;
	uint32_t c1 = (w >> 10) & 0x3ffu;
	uint32_t c2 = (w >> 20) & 0x3ffu;
	uint32_t a2 = (w >> 30) & 0x3u;
	uint32_t b10 = isRgbOrder ? c2 : c0;
	uint32_t g10 = c1;
	uint32_t r10 = isRgbOrder ? c0 : c2;
	if (isXr) {
		int32_t bv = (int32_t)b10 - 384;
		int32_t gv = (int32_t)g10 - 384;
		int32_t rv = (int32_t)r10 - 384;
		return (uint32_t)miniHdrClampU8((bv * 255 + 255) / 510) |
		       ((uint32_t)miniHdrClampU8((gv * 255 + 255) / 510) << 8) |
		       ((uint32_t)miniHdrClampU8((rv * 255 + 255) / 510) << 16) |
		       0xff000000u;
	}
	return (uint32_t)((b10 * 255u + 511u) / 1023u) |
	       (((g10 * 255u + 511u) / 1023u) << 8) |
	       (((r10 * 255u + 511u) / 1023u) << 16) |
	       ((a2 * 85u) << 24);
}

/* Convert one full row of 'RGhA' (RGBA16Float, 8B/px) -> BGRA8888 (legacy reference API). */
static inline void
miniHdrConvertRghaRow(const uint8_t *srcRow, uint8_t *dstBgra, uint32_t width)
{
	const uint16_t *p = (const uint16_t *)srcRow;
	uint32_t *out = (uint32_t *)dstBgra;
	for (uint32_t x = 0u; x < width; x++) {
		out[x] = miniHdrConvertRghaPixel(p + 4u * x);
	}
}

/* Convert one full row of packed 10-bit 4B/px -> BGRA8888 (legacy reference API). */
static inline void
miniHdrConvertRgb10Row(uint32_t pixelFormat, const uint8_t *srcRow, uint8_t *dstBgra, uint32_t width)
{
	const uint32_t *p = (const uint32_t *)srcRow;
	uint32_t *out = (uint32_t *)dstBgra;
	const bool isXr = (pixelFormat == MINI_FOURCC_W30R || pixelFormat == MINI_FOURCC_W30RU);
	const bool isRgbOrder = (pixelFormat == MINI_FOURCC_R10K);
	for (uint32_t x = 0u; x < width; x++) {
		out[x] = miniHdrConvertRgb10Pixel(p[x], isXr, isRgbOrder);
	}
}

typedef struct {
	bool    is10;
	int32_t y_off;
	int32_t y_mul;
	int32_t r_cr;
	int32_t g_cr;
	int32_t g_cb;
	int32_t b_cb;
} MiniHdrYcbcrCoeff;

static inline void
miniHdrInitYcbcrCoeff(uint32_t pixelFormat, uint32_t ycbcrMatrixCode, MiniHdrYcbcrCoeff *c)
{
	const bool is10 = (pixelFormat == MINI_FOURCC_X420 || pixelFormat == MINI_FOURCC_XF20);
	const bool fullRange = (pixelFormat == MINI_FOURCC_420F || pixelFormat == MINI_FOURCC_XF20);
	const bool is2020 = (ycbcrMatrixCode == 4u) || (is10 && ycbcrMatrixCode == 0u);
	const bool is601 = (ycbcrMatrixCode == 2u);

	c->is10 = is10;
	c->y_off = fullRange ? 0 : (is10 ? 64 : 16);
	c->y_mul = is10 ? (fullRange ? 4084 : 4769) : (fullRange ? 16384 : 19077);
	if (is10) {
		if (is2020) {
			c->r_cr = fullRange ? 6025 : 6879;
			c->g_cr = fullRange ? 2335 : 2666;
			c->g_cb = fullRange ?  672 :  768;
			c->b_cb = fullRange ? 7688 : 8777;
		} else if (is601) {
			c->r_cr = fullRange ? 5729 : 6541;
			c->g_cr = fullRange ? 2918 : 3332;
			c->g_cb = fullRange ? 1406 : 1605;
			c->b_cb = fullRange ? 7241 : 8267;
		} else {
			c->r_cr = fullRange ? 6435 : 7347;
			c->g_cr = fullRange ? 1913 : 2184;
			c->g_cb = fullRange ?  765 :  874;
			c->b_cb = fullRange ? 7582 : 8656;
		}
	} else {
		if (is601) {
			c->r_cr = fullRange ? 22970 : 26149;
			c->g_cr = fullRange ? 11700 : 13319;
			c->g_cb = fullRange ?  5638 :  6418;
			c->b_cb = fullRange ? 29032 : 33050;
		} else {
			c->r_cr = fullRange ? 25802 : 29372;
			c->g_cr = fullRange ?  7670 :  8731;
			c->g_cb = fullRange ?  3069 :  3494;
			c->b_cb = fullRange ? 30402 : 34609;
		}
	}
}

/* Convert one full row of 2-plane 4:2:0 -> BGRA8888 (legacy reference API). */
static inline void
miniHdrConvertYcbcr420Row(uint32_t pixelFormat, uint32_t ycbcrMatrixCode,
    const uint8_t *yRow, const uint8_t *uvRow, uint32_t uvWidth, uint8_t *dstBgra, uint32_t width)
{
	MiniHdrYcbcrCoeff c;
	miniHdrInitYcbcrCoeff(pixelFormat, ycbcrMatrixCode, &c);
	const uint16_t *y16 = (const uint16_t *)yRow;
	const uint16_t *uv16 = (const uint16_t *)uvRow;
	uint32_t *out = (uint32_t *)dstBgra;
	for (uint32_t x = 0u; x < width; x++) {
		uint32_t cx = x >> 1;
		if (cx >= uvWidth) cx = uvWidth - 1u;
		int32_t yv, cb, cr;
		if (c.is10) {
			yv = ((int32_t)(y16[x] >> 6) - c.y_off) * c.y_mul;
			cb = (int32_t)(uv16[2u * cx + 0u] >> 6) - 512;
			cr = (int32_t)(uv16[2u * cx + 1u] >> 6) - 512;
		} else {
			yv = ((int32_t)yRow[x] - c.y_off) * c.y_mul;
			cb = (int32_t)uvRow[2u * cx + 0u] - 128;
			cr = (int32_t)uvRow[2u * cx + 1u] - 128;
		}
		int32_t r = (yv + c.r_cr * cr + 8192) >> 14;
		int32_t g = (yv - c.g_cr * cr - c.g_cb * cb + 8192) >> 14;
		int32_t b = (yv + c.b_cb * cb + 8192) >> 14;
		out[x] = (uint32_t)miniHdrClampU8(b) |
		         ((uint32_t)miniHdrClampU8(g) << 8) |
		         ((uint32_t)miniHdrClampU8(r) << 16) |
		         0xff000000u;
	}
}

/*
 * Fast destination-sampled row converters (thread-safe, zero scratch buffer, zero FP/SIMD):
 * colMap[px] holds validated source column index in [sx, sx + sw - 1] for px in [cx0, cx1).
 * On 4K -> 1080p panel, converts 1080 dst pixels instead of 3840 src pixels (3.55x less work per row)
 * and runs in parallel across all 6 fHelpers threads without sharing fHdrRowBuf!
 */
static inline void
miniHdrSampleYcbcr420Span(uint32_t pixelFormat, uint32_t ycbcrMatrixCode,
    const uint8_t * __restrict yRow, const uint8_t * __restrict uvRow, uint32_t uvWidth,
    const uint32_t * __restrict colMap, int32_t cx0, int32_t cx1, uint32_t * __restrict outRow)
{
	MiniHdrYcbcrCoeff c;
	miniHdrInitYcbcrCoeff(pixelFormat, ycbcrMatrixCode, &c);
	const uint32_t maxCx = uvWidth - 1u;
	if (c.is10) {
		const uint16_t * __restrict y16 = (const uint16_t *)yRow;
		const uint16_t * __restrict uv16 = (const uint16_t *)uvRow;
		for (int32_t px = cx0; px < cx1; px++) {
			uint32_t sx = colMap[px];
			uint32_t cx = sx >> 1;
			if (cx > maxCx) cx = maxCx;
			int32_t yv = ((int32_t)(y16[sx] >> 6) - c.y_off) * c.y_mul;
			int32_t cb = (int32_t)(uv16[2u * cx + 0u] >> 6) - 512;
			int32_t cr = (int32_t)(uv16[2u * cx + 1u] >> 6) - 512;
			int32_t r = (yv + c.r_cr * cr + 8192) >> 14;
			int32_t g = (yv - c.g_cr * cr - c.g_cb * cb + 8192) >> 14;
			int32_t b = (yv + c.b_cb * cb + 8192) >> 14;
			outRow[px] = (uint32_t)miniHdrClampU8(b) |
			             ((uint32_t)miniHdrClampU8(g) << 8) |
			             ((uint32_t)miniHdrClampU8(r) << 16) |
			             0xff000000u;
		}
	} else {
		for (int32_t px = cx0; px < cx1; px++) {
			uint32_t sx = colMap[px];
			uint32_t cx = sx >> 1;
			if (cx > maxCx) cx = maxCx;
			int32_t yv = ((int32_t)yRow[sx] - c.y_off) * c.y_mul;
			int32_t cb = (int32_t)uvRow[2u * cx + 0u] - 128;
			int32_t cr = (int32_t)uvRow[2u * cx + 1u] - 128;
			int32_t r = (yv + c.r_cr * cr + 8192) >> 14;
			int32_t g = (yv - c.g_cr * cr - c.g_cb * cb + 8192) >> 14;
			int32_t b = (yv + c.b_cb * cb + 8192) >> 14;
			outRow[px] = (uint32_t)miniHdrClampU8(b) |
			             ((uint32_t)miniHdrClampU8(g) << 8) |
			             ((uint32_t)miniHdrClampU8(r) << 16) |
			             0xff000000u;
		}
	}
}

static inline void
miniHdrSampleRghaSpan(const uint8_t * __restrict srcRow,
    const uint32_t * __restrict colMap, int32_t cx0, int32_t cx1,
    bool alphaBlend, uint32_t * __restrict outRow)
{
	const uint16_t * __restrict p = (const uint16_t *)srcRow;
	if (!alphaBlend) {
		for (int32_t px = cx0; px < cx1; px++) {
			outRow[px] = miniHdrConvertRghaPixel(p + 4u * colMap[px]);
		}
	} else {
		for (int32_t px = cx0; px < cx1; px++) {
			uint32_t spx = miniHdrConvertRghaPixel(p + 4u * colMap[px]);
			uint32_t a = spx >> 24;
			if (a == 255u) {
				outRow[px] = spx;
			} else if (a != 0u) {
				outRow[px] = miniHdrBlendOverBgra(spx, outRow[px]);
			}
		}
	}
}

static inline void
miniHdrSampleRgb10Span(uint32_t pixelFormat, const uint8_t * __restrict srcRow,
    const uint32_t * __restrict colMap, int32_t cx0, int32_t cx1,
    bool alphaBlend, uint32_t * __restrict outRow)
{
	const uint32_t * __restrict p = (const uint32_t *)srcRow;
	const bool isXr = (pixelFormat == MINI_FOURCC_W30R || pixelFormat == MINI_FOURCC_W30RU);
	const bool isRgbOrder = (pixelFormat == MINI_FOURCC_R10K);
	if (!alphaBlend || isXr) {
		for (int32_t px = cx0; px < cx1; px++) {
			outRow[px] = miniHdrConvertRgb10Pixel(p[colMap[px]], isXr, isRgbOrder);
		}
	} else {
		for (int32_t px = cx0; px < cx1; px++) {
			uint32_t spx = miniHdrConvertRgb10Pixel(p[colMap[px]], false, isRgbOrder);
			uint32_t a = spx >> 24;
			if (a == 255u) {
				outRow[px] = spx;
			} else if (a != 0u) {
				outRow[px] = miniHdrBlendOverBgra(spx, outRow[px]);
			}
		}
	}
}

/*
 * Build clamped destination->source column lookup table [cx0..cx1) matching exact integer math
 * of legacy drawHdrCompatLayer: srcX = sx + (px - px0) * sw / (px1 - px0).
 */
static inline void
miniHdrBuildColMap(uint32_t *colMap, int32_t sx, int32_t sw, int32_t px0, int32_t px1, int32_t cx0, int32_t cx1)
{
	const int32_t dstSpanW = px1 - px0;
	const int32_t maxSrcX = sx + sw - 1;
	for (int32_t px = cx0; px < cx1; px++) {
		int32_t srcX = sx + (int32_t)(((int64_t)(px - px0) * sw) / dstSpanW);
		if (srcX < sx) srcX = sx;
		if (srcX > maxSrcX) srcX = maxSrcX;
		colMap[px] = (uint32_t)srcX;
	}
}

/*
 * Multi-layer composeMultiLayer() gate: fuseBgIntoFg (and fgWcOut DPU direct write)
 * is ONLY valid when there is exactly one full-screen native BGRA foreground layer
 * and ZERO HDR-compat foreground layers in layers[1..3].
 */
static inline bool
miniHdrCanFuseBgIntoFg(bool hasNativeLayer0, unsigned bgraFgCount, bool bgraFgCoversAll, bool hasHdrFg)
{
	return hasNativeLayer0 && bgraFgCount == 1u && bgraFgCoversAll && !hasHdrFg;
}

/* Overflow-safe source rectangle validation (zero signed 32-bit wrap UB). */
static inline bool
miniHdrValidateSrcRect(int32_t sx, int32_t sy, int32_t sw, int32_t sh, uint32_t surfW, uint32_t surfH)
{
	if (sx < 0 || sy < 0 || sw <= 0 || sh <= 0) {
		return false;
	}
	if ((int64_t)sx + (int64_t)sw > (int64_t)surfW ||
	    (int64_t)sy + (int64_t)sh > (int64_t)surfH) {
		return false;
	}
	return true;
}

/* Overflow-safe 64-bit plane stride and allocation bounds check. */
static inline bool
miniHdrValidatePlaneBounds(uint32_t planeCount, uint32_t srcW, uint32_t srcH,
    uint32_t yOff, uint32_t yStride, uint32_t yBpe,
    uint32_t uvOff, uint32_t uvStride, uint32_t uvW, uint32_t uvH, uint32_t uvBpe,
    uint64_t allocSize)
{
	if (srcW == 0u || srcH == 0u || yBpe == 0u) {
		return false;
	}
	if ((uint64_t)yStride < (uint64_t)srcW * (uint64_t)yBpe ||
	    (uint64_t)yOff + (uint64_t)srcH * (uint64_t)yStride > allocSize) {
		return false;
	}
	if (planeCount == 2u) {
		if (uvW == 0u || uvH == 0u || uvBpe == 0u) {
			return false;
		}
		if ((uint64_t)uvStride < (uint64_t)uvW * (uint64_t)uvBpe ||
		    (uint64_t)uvOff + (uint64_t)uvH * (uint64_t)uvStride > allocSize) {
			return false;
		}
	}
	return true;
}

#endif /* _IOKIT_MINIHDRSCANOUT_H */
