// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_face_algo.h — r959 Real 2D Visual Face Quality Gate, 256-dim HOG+LBP
 * Identity Descriptor, Strict Anti-Spoof Matcher & 0ms-Stop LockScreen Scan FSM.
 *
 * Pure C11, zero external ML dependencies, deterministic across Host & iOS arm64.
 * Honest disclosure: operates on 2D RGB/luma frames from Xiaomi 13 front OV32C
 * camera (not Apple TrueDepth 3D infrared hardware).
 */
#ifndef HAKIOS_FACE_ALGO_H
#define HAKIOS_FACE_ALGO_H

#include "hakios_auth_core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HAKIOS_FACE_ROI_SIZE          64u
#define HAKIOS_FACE_QUALITY_MIN_MEAN  28.0f
#define HAKIOS_FACE_QUALITY_MAX_MEAN  235.0f
#define HAKIOS_FACE_QUALITY_MIN_STD   14.0f
#define HAKIOS_FACE_QUALITY_MIN_EDGE  4.5f

/* Strict anti-fake match thresholds */
#define HAKIOS_FACE_MATCH_COS_MIN     0.80f
#define HAKIOS_FACE_MATCH_GEOM_MAX    0.14f
#define HAKIOS_FACE_CONSEC_MATCHES    2u
#define HAKIOS_FACE_MAX_SCAN_MS       3000ULL
#define HAKIOS_FACE_MAX_SCAN_FRAMES   12u

struct hakios_face_quality {
    float mean_luma;
    float std_luma;
    float edge_energy;
    bool  passed;
};

struct hakios_face_match_result {
    float best_cosine;
    float best_geom_dist;
    int   best_index;
    bool  matched;
};

/*
 * Downsample + crop an arbitrary 8-bit grayscale (Y-plane) image ROI
 * [rx, ry, rw, rh] into a 64x64 uint8_t patch using bilinear sampling.
 */
bool hakios_face_crop_luma_64x64(const uint8_t *luma,
                                 uint32_t img_w, uint32_t img_h, uint32_t stride,
                                 float rx, float ry, float rw, float rh,
                                 uint8_t out_patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE]);

/*
 * EXIF-orientation-aware crop from a raw 8-bit grayscale Y-plane into an upright
 * 64x64 patch. (bb_x, bb_y, bb_w, bb_h) are Vision normalized boundingBox coords
 * (origin at bottom-left of the EXIF-oriented upright image), and exif_orient is
 * CGImagePropertyOrientation (1=Up, 2=UpMirrored, 3=Down, 4=DownMirrored,
 * 5=LeftMirrored, 6=Right, 7=RightMirrored, 8=Left).
 */
bool hakios_face_crop_luma_oriented_64x64(
    const uint8_t *luma,
    uint32_t img_w, uint32_t img_h, uint32_t stride,
    float bb_x, float bb_y, float bb_w, float bb_h,
    uint32_t exif_orient,
    uint8_t out_patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE]);

/*
 * Evaluate photometric quality of a 64x64 face patch.
 * Strictly rejects pure black/covered lens, blown-out white wall, flat wall, or blur.
 */
void hakios_face_eval_quality(const uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE],
                              struct hakios_face_quality *out_q);

/*
 * Extract 256-dim L2-normalized illumination-invariant HOG (128) + spatial LBP (128)
 * identity descriptor from a 64x64 face patch.
 * Returns false if quality gate fails (blank/dark/covered/featureless).
 */
bool hakios_face_extract_descriptor(const uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE],
                                    struct hakios_face_template *out_tpl,
                                    struct hakios_face_quality *out_q);

/*
 * Compute 16-dim normalized facial landmark geometric ratios from 5 canonical
 * normalized points (left_eye, right_eye, nose_tip, mouth_left, mouth_right)
 * plus face box aspect ratio (w/h).
 */
bool hakios_face_build_geom(float lx, float ly,
                            float rx, float ry,
                            float nx, float ny,
                            float mlx, float mly,
                            float mrx, float mry,
                            float box_aspect,
                            float out_geom[HAKIOS_FACE_GEOM_DIM]);

/*
 * Compare a candidate face template against an enrolled vault.
 * Requires strict cosine similarity >= HAKIOS_FACE_MATCH_COS_MIN AND
 * (if both candidate and template have landmarks) geom L2 dist <= HAKIOS_FACE_MATCH_GEOM_MAX.
 */
void hakios_face_match_vault(const struct hakios_faceid_vault *vault,
                             const struct hakios_face_template *cand,
                             struct hakios_face_match_result *out_res);

/* --- LockScreen Scan Lifecycle FSM (0ms camera stop on screen-off / unlock) --- */
enum hakios_face_scan_state {
    HAKIOS_SCAN_IDLE = 0,
    HAKIOS_SCAN_ACTIVE = 1,
    HAKIOS_SCAN_SUCCEEDED = 2,
    HAKIOS_SCAN_REJECTED = 3,
};

struct hakios_face_scan_fsm {
    enum hakios_face_scan_state state;
    bool     camera_running;
    uint64_t start_ms;
    uint32_t frames_seen;
    uint32_t consecutive_matches;
    uint32_t stop_count;
};

void hakios_face_scan_fsm_init(struct hakios_face_scan_fsm *fsm);
bool hakios_face_scan_fsm_try_start(struct hakios_face_scan_fsm *fsm,
                                    bool screen_on,
                                    bool is_locked,
                                    bool has_passcode,
                                    bool faceid_enrolled,
                                    bool faceid_unlock_enabled,
                                    bool faceid_escaped,
                                    uint64_t now_ms);
/* Returns true if this frame achieved verified unlock (2 consecutive strict matches) */
bool hakios_face_scan_fsm_on_frame(struct hakios_face_scan_fsm *fsm,
                                   bool face_detected,
                                   const struct hakios_face_match_result *match_res,
                                   uint64_t now_ms,
                                   bool *out_should_stop_camera);
void hakios_face_scan_fsm_force_stop(struct hakios_face_scan_fsm *fsm);

/*
 * Helper: convert MIPI RAW10 (5 bytes -> 4 pixels) from /dev/hakios-camera
 * into a 4x downsampled 8-bit grayscale frame for direct OV32C probe / fallback.
 */
bool hakios_raw10_to_luma_quarter(const uint8_t *raw10,
                                  uint32_t raw_w, uint32_t raw_h, uint32_t raw_stride,
                                  uint8_t *out_luma,
                                  uint32_t *out_w, uint32_t *out_h);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_FACE_ALGO_H */
