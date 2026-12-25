// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_face_algo.c — r959 Pure C11 2D Visual Face Quality Gate,
 * 256-dim Illumination-Invariant HOG+LBP Descriptor, Landmark Geometry & Scan FSM.
 */
#include "hakios_face_algo.h"

#include <math.h>
#include <string.h>

static inline float
clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

bool
hakios_face_crop_luma_64x64(const uint8_t *luma,
                            uint32_t img_w, uint32_t img_h, uint32_t stride,
                            float rx, float ry, float rw, float rh,
                            uint8_t out_patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE])
{
    if (luma == NULL || out_patch == NULL || img_w < 16u || img_h < 16u ||
        stride < img_w || rw < 8.0f || rh < 8.0f) {
        return false;
    }
    for (uint32_t py = 0u; py < HAKIOS_FACE_ROI_SIZE; ++py) {
        float sy = ry + ((float)py + 0.5f) * rh / (float)HAKIOS_FACE_ROI_SIZE - 0.5f;
        sy = clampf(sy, 0.0f, (float)(img_h - 1u));
        uint32_t y0 = (uint32_t)sy;
        uint32_t y1 = (y0 + 1u < img_h) ? (y0 + 1u) : y0;
        float wy = sy - (float)y0;
        const uint8_t *row0 = luma + (size_t)y0 * stride;
        const uint8_t *row1 = luma + (size_t)y1 * stride;

        for (uint32_t px = 0u; px < HAKIOS_FACE_ROI_SIZE; ++px) {
            float sx = rx + ((float)px + 0.5f) * rw / (float)HAKIOS_FACE_ROI_SIZE - 0.5f;
            sx = clampf(sx, 0.0f, (float)(img_w - 1u));
            uint32_t x0 = (uint32_t)sx;
            uint32_t x1 = (x0 + 1u < img_w) ? (x0 + 1u) : x0;
            float wx = sx - (float)x0;

            float top = (float)row0[x0] * (1.0f - wx) + (float)row0[x1] * wx;
            float bot = (float)row1[x0] * (1.0f - wx) + (float)row1[x1] * wx;
            float val = top * (1.0f - wy) + bot * wy;
            int iv = (int)(val + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            out_patch[py * HAKIOS_FACE_ROI_SIZE + px] = (uint8_t)iv;
        }
    }
    return true;
}

bool
hakios_face_crop_luma_oriented_64x64(
    const uint8_t *luma,
    uint32_t img_w, uint32_t img_h, uint32_t stride,
    float bb_x, float bb_y, float bb_w, float bb_h,
    uint32_t exif_orient,
    uint8_t out_patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE])
{
    if (luma == NULL || out_patch == NULL || img_w < 16u || img_h < 16u ||
        stride < img_w || bb_w <= 0.01f || bb_h <= 0.01f) {
        return false;
    }
    /* Convert Vision bottom-left normalized bbox to top-left upright normalized [u0..u1, v0..v1] */
    float u0 = clampf(bb_x, 0.0f, 1.0f);
    float u1 = clampf(bb_x + bb_w, 0.0f, 1.0f);
    float v0 = clampf(1.0f - bb_y - bb_h, 0.0f, 1.0f);
    float v1 = clampf(1.0f - bb_y, 0.0f, 1.0f);
    float du = u1 - u0;
    float dv = v1 - v0;
    if (du <= 0.01f || dv <= 0.01f) {
        return false;
    }

    for (uint32_t py = 0u; py < HAKIOS_FACE_ROI_SIZE; ++py) {
        float v = v0 + ((float)py + 0.5f) * dv / (float)HAKIOS_FACE_ROI_SIZE;
        for (uint32_t px = 0u; px < HAKIOS_FACE_ROI_SIZE; ++px) {
            float u = u0 + ((float)px + 0.5f) * du / (float)HAKIOS_FACE_ROI_SIZE;
            /* Inverse EXIF map from upright (u,v) -> raw buffer top-left normalized (snx,sny) */
            float snx = u;
            float sny = v;
            switch (exif_orient) {
            case 2u: /* UpMirrored */
                snx = 1.0f - u; sny = v; break;
            case 3u: /* Down */
                snx = 1.0f - u; sny = 1.0f - v; break;
            case 4u: /* DownMirrored */
                snx = u; sny = 1.0f - v; break;
            case 5u: /* LeftMirrored (transpose: 0th row=left, 0th col=top) */
                snx = v; sny = u; break;
            case 6u: /* Right (90 deg CW: 0th row=right, 0th col=top) */
                snx = v; sny = 1.0f - u; break;
            case 7u: /* RightMirrored (0th row=right, 0th col=bottom) */
                snx = 1.0f - v; sny = 1.0f - u; break;
            case 8u: /* Left (90 deg CCW: 0th row=left, 0th col=bottom) */
                snx = 1.0f - v; sny = u; break;
            case 1u: /* Up */
            default:
                snx = u; sny = v; break;
            }

            float sx = clampf(snx * (float)img_w - 0.5f, 0.0f, (float)(img_w - 1u));
            float sy = clampf(sny * (float)img_h - 0.5f, 0.0f, (float)(img_h - 1u));
            uint32_t x0 = (uint32_t)sx;
            uint32_t x1 = (x0 + 1u < img_w) ? (x0 + 1u) : x0;
            uint32_t y0 = (uint32_t)sy;
            uint32_t y1 = (y0 + 1u < img_h) ? (y0 + 1u) : y0;
            float wx = sx - (float)x0;
            float wy = sy - (float)y0;

            const uint8_t *row0 = luma + (size_t)y0 * stride;
            const uint8_t *row1 = luma + (size_t)y1 * stride;
            float top = (float)row0[x0] * (1.0f - wx) + (float)row0[x1] * wx;
            float bot = (float)row1[x0] * (1.0f - wx) + (float)row1[x1] * wx;
            float val = top * (1.0f - wy) + bot * wy;
            int iv = (int)(val + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            out_patch[py * HAKIOS_FACE_ROI_SIZE + px] = (uint8_t)iv;
        }
    }
    return true;
}

void
hakios_face_eval_quality(const uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE],
                         struct hakios_face_quality *out_q)
{
    if (out_q == NULL) {
        return;
    }
    memset(out_q, 0, sizeof(*out_q));
    if (patch == NULL) {
        return;
    }
    const uint32_t N = HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE;
    double sum = 0.0;
    double sum2 = 0.0;
    for (uint32_t i = 0u; i < N; ++i) {
        double v = (double)patch[i];
        sum += v;
        sum2 += v * v;
    }
    double mean = sum / (double)N;
    double var = (sum2 / (double)N) - (mean * mean);
    if (var < 0.0) var = 0.0;
    double stddev = sqrt(var);

    /* Laplacian edge energy on interior (rejects flat walls & severe blur) */
    double edge_sum = 0.0;
    uint32_t edge_cnt = 0u;
    for (uint32_t y = 1u; y < HAKIOS_FACE_ROI_SIZE - 1u; ++y) {
        for (uint32_t x = 1u; x < HAKIOS_FACE_ROI_SIZE - 1u; ++x) {
            int c = (int)patch[y * HAKIOS_FACE_ROI_SIZE + x];
            int lap = 4 * c
                    - (int)patch[(y - 1u) * HAKIOS_FACE_ROI_SIZE + x]
                    - (int)patch[(y + 1u) * HAKIOS_FACE_ROI_SIZE + x]
                    - (int)patch[y * HAKIOS_FACE_ROI_SIZE + (x - 1u)]
                    - (int)patch[y * HAKIOS_FACE_ROI_SIZE + (x + 1u)];
            edge_sum += (double)(lap < 0 ? -lap : lap);
            ++edge_cnt;
        }
    }
    double edge_energy = (edge_cnt > 0u) ? (edge_sum / (double)edge_cnt) : 0.0;

    out_q->mean_luma = (float)mean;
    out_q->std_luma = (float)stddev;
    out_q->edge_energy = (float)edge_energy;
    out_q->passed = (out_q->mean_luma >= HAKIOS_FACE_QUALITY_MIN_MEAN) &&
                    (out_q->mean_luma <= HAKIOS_FACE_QUALITY_MAX_MEAN) &&
                    (out_q->std_luma >= HAKIOS_FACE_QUALITY_MIN_STD) &&
                    (out_q->edge_energy >= HAKIOS_FACE_QUALITY_MIN_EDGE);
}

static void
l2_normalize(float *v, size_t n)
{
    double s = 0.0;
    for (size_t i = 0u; i < n; ++i) {
        s += (double)v[i] * (double)v[i];
    }
    if (s <= 1e-12) {
        return;
    }
    float inv = (float)(1.0 / sqrt(s));
    for (size_t i = 0u; i < n; ++i) {
        v[i] *= inv;
    }
}

bool
hakios_face_extract_descriptor(const uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE],
                               struct hakios_face_template *out_tpl,
                               struct hakios_face_quality *out_q)
{
    if (patch == NULL || out_tpl == NULL) {
        return false;
    }
    struct hakios_face_quality q;
    hakios_face_eval_quality(patch, &q);
    if (out_q != NULL) {
        *out_q = q;
    }
    if (!q.passed) {
        return false;
    }

    /* Illumination-invariant Z-score normalized 64x64 float plane */
    float norm[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE];
    float inv_std = 1.0f / (q.std_luma + 1e-3f);
    for (uint32_t i = 0u; i < HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE; ++i) {
        norm[i] = clampf(((float)patch[i] - q.mean_luma) * inv_std, -3.0f, 3.0f);
    }

    memset(out_tpl->desc, 0, sizeof(out_tpl->desc));

    /* Part A [0..127]: 4x4 spatial grid x 8 orientation-bin HOG (128 dims) */
    const float kPi = 3.14159265358979323846f;
    for (uint32_t cy = 0u; cy < 4u; ++cy) {
        for (uint32_t cx = 0u; cx < 4u; ++cx) {
            float *bins = &out_tpl->desc[(cy * 4u + cx) * 8u];
            uint32_t y0 = cy * 16u;
            uint32_t x0 = cx * 16u;
            for (uint32_t y = y0 + 1u; y < y0 + 15u; ++y) {
                for (uint32_t x = x0 + 1u; x < x0 + 15u; ++x) {
                    float gx = norm[y * 64u + (x + 1u)] - norm[y * 64u + (x - 1u)];
                    float gy = norm[(y + 1u) * 64u + x] - norm[(y - 1u) * 64u + x];
                    float mag = sqrtf(gx * gx + gy * gy);
                    if (mag < 1e-4f) {
                        continue;
                    }
                    float ang = atan2f(gy, gx); /* [-pi, pi] */
                    if (ang < 0.0f) {
                        ang += 2.0f * kPi;
                    }
                    float fb = ang * (4.0f / kPi); /* [0, 8) */
                    unsigned b0 = ((unsigned)fb) & 7u;
                    unsigned b1 = (b0 + 1u) & 7u;
                    float frac = fb - floorf(fb);
                    bins[b0] += mag * (1.0f - frac);
                    bins[b1] += mag * frac;
                }
            }
            l2_normalize(bins, 8u);
        }
    }

    /* Part B [128..255]: 4x4 spatial grid x 8-neighbor signed LBP directional texture (128 dims) */
    static const int dx[8] = { -2,  0,  2,  2,  2,  0, -2, -2 };
    static const int dy[8] = { -2, -2, -2,  0,  2,  2,  2,  0 };
    for (uint32_t cy = 0u; cy < 4u; ++cy) {
        for (uint32_t cx = 0u; cx < 4u; ++cx) {
            float *lbp = &out_tpl->desc[128u + (cy * 4u + cx) * 8u];
            uint32_t y0 = cy * 16u;
            uint32_t x0 = cx * 16u;
            for (uint32_t y = y0 + 2u; y < y0 + 14u; ++y) {
                for (uint32_t x = x0 + 2u; x < x0 + 14u; ++x) {
                    float center = norm[y * 64u + x];
                    for (unsigned k = 0u; k < 8u; ++k) {
                        float nbr = norm[(uint32_t)((int)y + dy[k]) * 64u +
                                         (uint32_t)((int)x + dx[k])];
                        float diff = nbr - center;
                        /* Soft-signed local contrast preserves structure across lighting changes */
                        lbp[k] += (diff >= 0.0f) ? 1.0f : -1.0f;
                    }
                }
            }
            l2_normalize(lbp, 8u);
        }
    }

    /* Global L2 normalization over all 256 dims */
    l2_normalize(out_tpl->desc, HAKIOS_FACE_DESC_DIM);
    out_tpl->quality_score = clampf((q.std_luma / 60.0f) * 0.5f + (q.edge_energy / 40.0f) * 0.5f,
                                    0.0f, 1.0f);
    return true;
}

bool
hakios_face_build_geom(float lx, float ly,
                       float rx, float ry,
                       float nx, float ny,
                       float mlx, float mly,
                       float mrx, float mry,
                       float box_aspect,
                       float out_geom[HAKIOS_FACE_GEOM_DIM])
{
    if (out_geom == NULL) {
        return false;
    }
    float edx = rx - lx;
    float edy = ry - ly;
    float iod = sqrtf(edx * edx + edy * edy);
    if (iod < 0.05f || box_aspect < 0.35f || box_aspect > 2.2f) {
        return false;
    }
    float ecx = 0.5f * (lx + rx);
    float ecy = 0.5f * (ly + ry);
    float mcx = 0.5f * (mlx + mrx);
    float mcy = 0.5f * (mly + mry);
    float mw = sqrtf((mrx - mlx) * (mrx - mlx) + (mry - mly) * (mry - mly));

    /* Rotation-normalized local facial coordinate ratios relative to inter-ocular distance */
    float inv = 1.0f / iod;
    out_geom[0]  = sqrtf((nx - ecx) * (nx - ecx) + (ny - ecy) * (ny - ecy)) * inv; /* eye-mid to nose */
    out_geom[1]  = sqrtf((mcx - ecx) * (mcx - ecx) + (mcy - ecy) * (mcy - ecy)) * inv; /* eye-mid to mouth */
    out_geom[2]  = sqrtf((mcx - nx) * (mcx - nx) + (mcy - ny) * (mcy - ny)) * inv; /* nose to mouth */
    out_geom[3]  = mw * inv;                                                       /* mouth width / IOD */
    out_geom[4]  = sqrtf((nx - lx) * (nx - lx) + (ny - ly) * (ny - ly)) * inv;     /* L-eye to nose */
    out_geom[5]  = sqrtf((nx - rx) * (nx - rx) + (ny - ry) * (ny - ry)) * inv;     /* R-eye to nose */
    out_geom[6]  = sqrtf((mlx - lx) * (mlx - lx) + (mly - ly) * (mly - ly)) * inv; /* L-eye to L-mouth */
    out_geom[7]  = sqrtf((mrx - rx) * (mrx - rx) + (mry - ry) * (mry - ry)) * inv; /* R-eye to R-mouth */
    out_geom[8]  = sqrtf((mlx - nx) * (mlx - nx) + (mly - ny) * (mly - ny)) * inv; /* nose to L-mouth */
    out_geom[9]  = sqrtf((mrx - nx) * (mrx - nx) + (mry - ny) * (mry - ny)) * inv; /* nose to R-mouth */
    out_geom[10] = box_aspect;
    out_geom[11] = (out_geom[1] > 1e-4f) ? (out_geom[0] / out_geom[1]) : 0.0f;     /* nose ratio */
    out_geom[12] = (out_geom[1] > 1e-4f) ? (out_geom[2] / out_geom[1]) : 0.0f;     /* lower-face ratio */
    out_geom[13] = (out_geom[1] > 1e-4f) ? (out_geom[3] / out_geom[1]) : 0.0f;     /* mouth/height ratio */
    out_geom[14] = fabsf(out_geom[4] - out_geom[5]);                               /* eye-nose symmetry */
    out_geom[15] = fabsf(out_geom[6] - out_geom[7]);                               /* eye-mouth symmetry */
    return true;
}

void
hakios_face_match_vault(const struct hakios_faceid_vault *vault,
                        const struct hakios_face_template *cand,
                        struct hakios_face_match_result *out_res)
{
    if (out_res == NULL) {
        return;
    }
    out_res->best_cosine = -1.0f;
    out_res->best_geom_dist = 99.0f;
    out_res->best_index = -1;
    out_res->matched = false;

    if (vault == NULL || cand == NULL || vault->template_count == 0u ||
        vault->template_count > HAKIOS_FACE_MAX_TEMPLATES) {
        return;
    }

    for (uint32_t t = 0u; t < vault->template_count; ++t) {
        const struct hakios_face_template *ref = &vault->templates[t];
        double dot = 0.0;
        double na = 0.0, nb = 0.0;
        for (uint32_t i = 0u; i < HAKIOS_FACE_DESC_DIM; ++i) {
            double a = (double)cand->desc[i];
            double b = (double)ref->desc[i];
            dot += a * b;
            na += a * a;
            nb += b * b;
        }
        float cos_sim = (na > 1e-12 && nb > 1e-12) ? (float)(dot / sqrt(na * nb)) : -1.0f;

        float geom_dist = 0.0f;
        if (cand->has_geom && ref->has_geom) {
            double gd2 = 0.0;
            for (uint32_t i = 0u; i < HAKIOS_FACE_GEOM_DIM; ++i) {
                double d = (double)cand->geom[i] - (double)ref->geom[i];
                gd2 += d * d;
            }
            geom_dist = (float)sqrt(gd2 / (double)HAKIOS_FACE_GEOM_DIM);
        }

        if (cos_sim > out_res->best_cosine) {
            out_res->best_cosine = cos_sim;
            out_res->best_geom_dist = geom_dist;
            out_res->best_index = (int)t;
        }
        if (cos_sim >= HAKIOS_FACE_MATCH_COS_MIN &&
            (!cand->has_geom || !ref->has_geom || geom_dist <= HAKIOS_FACE_MATCH_GEOM_MAX)) {
            out_res->matched = true;
        }
    }
}

/* ========================================================================= */
/* LockScreen Scan Lifecycle FSM (0ms camera teardown invariant)             */
/* ========================================================================= */

void
hakios_face_scan_fsm_init(struct hakios_face_scan_fsm *fsm)
{
    if (fsm == NULL) {
        return;
    }
    memset(fsm, 0, sizeof(*fsm));
    fsm->state = HAKIOS_SCAN_IDLE;
    fsm->camera_running = false;
}

bool
hakios_face_scan_fsm_try_start(struct hakios_face_scan_fsm *fsm,
                               bool screen_on,
                               bool is_locked,
                               bool has_passcode,
                               bool faceid_enrolled,
                               bool faceid_unlock_enabled,
                               bool faceid_escaped,
                               uint64_t now_ms)
{
    if (fsm == NULL) {
        return false;
    }
    if (!screen_on || !is_locked || !has_passcode || !faceid_enrolled ||
        !faceid_unlock_enabled || faceid_escaped) {
        hakios_face_scan_fsm_force_stop(fsm);
        return false;
    }
    if (fsm->state == HAKIOS_SCAN_ACTIVE && fsm->camera_running) {
        return false; /* already running */
    }
    fsm->state = HAKIOS_SCAN_ACTIVE;
    fsm->camera_running = true;
    fsm->start_ms = now_ms;
    fsm->frames_seen = 0u;
    fsm->consecutive_matches = 0u;
    return true;
}

bool
hakios_face_scan_fsm_on_frame(struct hakios_face_scan_fsm *fsm,
                              bool face_detected,
                              const struct hakios_face_match_result *match_res,
                              uint64_t now_ms,
                              bool *out_should_stop_camera)
{
    if (out_should_stop_camera != NULL) {
        *out_should_stop_camera = false;
    }
    if (fsm == NULL || fsm->state != HAKIOS_SCAN_ACTIVE || !fsm->camera_running) {
        return false;
    }
    fsm->frames_seen += 1u;

    if (face_detected && match_res != NULL && match_res->matched) {
        fsm->consecutive_matches += 1u;
        if (fsm->consecutive_matches >= HAKIOS_FACE_CONSEC_MATCHES) {
            fsm->state = HAKIOS_SCAN_SUCCEEDED;
            fsm->camera_running = false;
            fsm->stop_count += 1u;
            if (out_should_stop_camera != NULL) {
                *out_should_stop_camera = true;
            }
            return true;
        }
    } else {
        fsm->consecutive_matches = 0u;
    }

    bool timed_out = (now_ms >= fsm->start_ms) && ((now_ms - fsm->start_ms) >= HAKIOS_FACE_MAX_SCAN_MS);
    if (timed_out || fsm->frames_seen >= HAKIOS_FACE_MAX_SCAN_FRAMES) {
        fsm->state = HAKIOS_SCAN_REJECTED;
        fsm->camera_running = false;
        fsm->stop_count += 1u;
        if (out_should_stop_camera != NULL) {
            *out_should_stop_camera = true;
        }
    }
    return false;
}

void
hakios_face_scan_fsm_force_stop(struct hakios_face_scan_fsm *fsm)
{
    if (fsm == NULL) {
        return;
    }
    if (fsm->camera_running) {
        fsm->camera_running = false;
        fsm->stop_count += 1u;
    }
    fsm->state = HAKIOS_SCAN_IDLE;
    fsm->consecutive_matches = 0u;
}

bool
hakios_raw10_to_luma_quarter(const uint8_t *raw10,
                             uint32_t raw_w, uint32_t raw_h, uint32_t raw_stride,
                             uint8_t *out_luma,
                             uint32_t *out_w, uint32_t *out_h)
{
    if (raw10 == NULL || out_luma == NULL || raw_w < 8u || raw_h < 8u ||
        raw_stride < (raw_w * 5u) / 4u) {
        return false;
    }
    uint32_t qw = raw_w / 4u;
    uint32_t qh = raw_h / 4u;
    /* In MIPI RAW10, each 5 bytes holds 4 pixels' top-8 MSBs in bytes [0..3].
     * Averaging each 4x4 Bayer block directly yields a clean 8-bit luma pixel. */
    for (uint32_t y = 0u; y < qh; ++y) {
        const uint8_t *r0 = raw10 + (size_t)(y * 4u + 0u) * raw_stride;
        const uint8_t *r1 = raw10 + (size_t)(y * 4u + 1u) * raw_stride;
        const uint8_t *r2 = raw10 + (size_t)(y * 4u + 2u) * raw_stride;
        const uint8_t *r3 = raw10 + (size_t)(y * 4u + 3u) * raw_stride;
        uint8_t *dst = out_luma + (size_t)y * qw;
        for (uint32_t x = 0u; x < qw; ++x) {
            size_t o = (size_t)x * 5u;
            uint32_t acc =
                (uint32_t)r0[o + 0u] + r0[o + 1u] + r0[o + 2u] + r0[o + 3u] +
                (uint32_t)r1[o + 0u] + r1[o + 1u] + r1[o + 2u] + r1[o + 3u] +
                (uint32_t)r2[o + 0u] + r2[o + 1u] + r2[o + 2u] + r2[o + 3u] +
                (uint32_t)r3[o + 0u] + r3[o + 1u] + r3[o + 2u] + r3[o + 3u];
            /* Simple black-level subtract (~16 in 8-bit) and clamp */
            uint32_t avg = acc >> 4;
            dst[x] = (avg > 16u) ? (uint8_t)(((avg - 16u) * 255u) / 239u) : 0u;
        }
    }
    if (out_w != NULL) *out_w = qw;
    if (out_h != NULL) *out_h = qh;
    return true;
}
