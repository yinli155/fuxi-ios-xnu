// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_r959_face_algo.c — Host C11 (O2 + ASan/UBSan) verification suite for
 * hakios_face_algo.c (quality gate, anti-blank-wall/dark rejection, 256-dim
 * HOG+LBP + 16-dim landmark geometry matcher, 2-frame consecutive lockscreen
 * FSM, 0ms screen-off/unlock camera stop, RAW10->luma).
 */
#include "hakios_face_algo.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
make_synthetic_face(uint8_t out[64 * 64], int subject, int dx, int dy, float gain, float bias)
{
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            int sx = x - dx;
            int sy = y - dy;
            double v = 120.0;
            if (subject == 0) {
                /* Subject A */
                double ox = (sx - 32.0) / 21.0, oy = (sy - 32.0) / 26.0;
                if (ox * ox + oy * oy < 1.0) v += 46.0;
                if ((sx - 21) * (sx - 21) + (sy - 23) * (sy - 23) < 22) v -= 72.0;
                if ((sx - 43) * (sx - 43) + (sy - 23) * (sy - 23) < 22) v -= 72.0;
                if (abs(sx - 32) <= 3 && sy >= 25 && sy <= 40) v += 38.0;
                if (abs(sy - 47) <= 2 && sx >= 22 && sx <= 42) v -= 60.0;
                if (abs(sy - 17) <= 1 && ((sx >= 16 && sx <= 27) || (sx >= 37 && sx <= 48))) v -= 45.0;
            } else if (subject == 1) {
                /* Subject B: completely different facial structure & spatial frequency */
                v = 118.0 + 52.0 * sin((double)sx * 0.37 + (double)sy * 0.21)
                          + 38.0 * cos((double)sy * 0.49 - (double)sx * 0.19);
                if (abs(sx - 32) < 12 && abs(sy - 32) < 8) v -= 40.0;
            } else {
                /* Subject C: checkerboard / diagonal stripes */
                v = (((sx / 6) + (sy / 6)) & 1) ? 195.0 : 55.0;
            }
            double adj = v * (double)gain + (double)bias;
            if (adj < 0.0) adj = 0.0;
            if (adj > 255.0) adj = 255.0;
            out[y * 64 + x] = (uint8_t)adj;
        }
    }
}

static void
test_quality_gate_rejects_spoofs(void)
{
    uint8_t patch[64 * 64];
    struct hakios_face_template tpl;
    struct hakios_face_quality q;

    /* 1. Pure black / covered camera lens -> REJECT */
    memset(patch, 4, sizeof(patch));
    assert(!hakios_face_extract_descriptor(patch, &tpl, &q));
    assert(!q.passed);

    /* 2. Pure white / overexposed ceiling -> REJECT */
    memset(patch, 248, sizeof(patch));
    assert(!hakios_face_extract_descriptor(patch, &tpl, &q));
    assert(!q.passed);

    /* 3. Flat uniform wall (mid brightness, 0 texture) -> REJECT */
    memset(patch, 130, sizeof(patch));
    assert(!hakios_face_extract_descriptor(patch, &tpl, &q));
    assert(!q.passed);

    /* 4. Smooth gradient wall (has std, no sharp facial edges) -> REJECT */
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            patch[y * 64 + x] = (uint8_t)(60 + (x * 120) / 63);
        }
    }
    assert(!hakios_face_extract_descriptor(patch, &tpl, &q));
    assert(!q.passed);
}

static void
test_positive_and_negative_matching(void)
{
    uint8_t pA_ref[64 * 64], pA_probe[64 * 64], pB[64 * 64], pC[64 * 64];
    make_synthetic_face(pA_ref,   0, 0, 0, 1.00f,  0.0f);
    make_synthetic_face(pA_probe, 0, 1, 0, 0.85f, 15.0f); /* different lighting + slight shift */
    make_synthetic_face(pB,       1, 0, 0, 1.00f,  0.0f);
    make_synthetic_face(pC,       2, 0, 0, 1.00f,  0.0f);

    struct hakios_face_template tRef, tPos, tNegB, tNegC, tBadGeom;
    struct hakios_face_quality q;
    memset(&tRef, 0, sizeof(tRef));
    memset(&tPos, 0, sizeof(tPos));
    memset(&tNegB, 0, sizeof(tNegB));
    memset(&tNegC, 0, sizeof(tNegC));

    assert(hakios_face_extract_descriptor(pA_ref, &tRef, &q));
    assert(hakios_face_extract_descriptor(pA_probe, &tPos, &q));
    assert(hakios_face_extract_descriptor(pB, &tNegB, &q));
    assert(hakios_face_extract_descriptor(pC, &tNegC, &q));

    /* Attach landmark geometry */
    assert(hakios_face_build_geom(0.32f, 0.65f, 0.68f, 0.65f, 0.50f, 0.48f, 0.36f, 0.25f, 0.64f, 0.25f, 0.82f, tRef.geom));
    tRef.has_geom = 1u;
    assert(hakios_face_build_geom(0.33f, 0.64f, 0.69f, 0.65f, 0.51f, 0.47f, 0.37f, 0.25f, 0.65f, 0.26f, 0.83f, tPos.geom));
    tPos.has_geom = 1u;
    assert(hakios_face_build_geom(0.28f, 0.72f, 0.72f, 0.72f, 0.50f, 0.40f, 0.30f, 0.16f, 0.70f, 0.16f, 1.15f, tNegB.geom));
    tNegB.has_geom = 1u;

    /* Same texture as Subject A, but markedly different landmark geometry -> MUST REJECT */
    tBadGeom = tPos;
    memcpy(tBadGeom.geom, tNegB.geom, sizeof(tBadGeom.geom));
    tBadGeom.has_geom = 1u;

    struct hakios_faceid_vault vault;
    memset(&vault, 0, sizeof(vault));
    vault.template_count = 1u;
    vault.unlock_enabled = 1u;
    vault.templates[0] = tRef;

    struct hakios_face_match_result rPos, rNegB, rNegC, rBadG;
    hakios_face_match_vault(&vault, &tPos, &rPos);
    hakios_face_match_vault(&vault, &tNegB, &rNegB);
    hakios_face_match_vault(&vault, &tNegC, &rNegC);
    hakios_face_match_vault(&vault, &tBadGeom, &rBadG);

    assert(rPos.matched && rPos.best_cosine >= HAKIOS_FACE_MATCH_COS_MIN && rPos.best_geom_dist <= HAKIOS_FACE_MATCH_GEOM_MAX);
    assert(!rNegB.matched);
    assert(!rNegC.matched);
    assert(!rBadG.matched);
}

static void
test_lockscreen_scan_fsm_0ms_power_discipline(void)
{
    struct hakios_face_scan_fsm fsm;
    hakios_face_scan_fsm_init(&fsm);

    /* MUST NOT start when screen is OFF (dark-screen 0mW invariant!) */
    assert(!hakios_face_scan_fsm_try_start(&fsm, false, true, true, true, true, false, 1000ULL));
    assert(!fsm.camera_running);

    /* MUST NOT start when unlocked */
    assert(!hakios_face_scan_fsm_try_start(&fsm, true, false, true, true, true, false, 1000ULL));
    assert(!fsm.camera_running);

    /* MUST NOT start when no passcode, unenrolled, disabled, or escaped */
    assert(!hakios_face_scan_fsm_try_start(&fsm, true, true, false, true, true, false, 1000ULL));
    assert(!hakios_face_scan_fsm_try_start(&fsm, true, true, true, false, true, false, 1000ULL));
    assert(!hakios_face_scan_fsm_try_start(&fsm, true, true, true, true, false, false, 1000ULL));
    assert(!hakios_face_scan_fsm_try_start(&fsm, true, true, true, true, true, true, 1000ULL));

    /* Starts cleanly when all 6 conditions hold */
    assert(hakios_face_scan_fsm_try_start(&fsm, true, true, true, true, true, false, 1000ULL));
    assert(fsm.camera_running && fsm.state == HAKIOS_SCAN_ACTIVE);

    /* 1 match + 1 miss resets consecutive count -> MUST NOT unlock on single lucky frame */
    struct hakios_face_match_result ok_m = { 0.91f, 0.04f, 0, true };
    struct hakios_face_match_result bad_m = { 0.35f, 0.40f, 0, false };
    bool stop = false;
    assert(!hakios_face_scan_fsm_on_frame(&fsm, true, &ok_m, 1100ULL, &stop));
    assert(!stop && fsm.consecutive_matches == 1u);
    assert(!hakios_face_scan_fsm_on_frame(&fsm, true, &bad_m, 1200ULL, &stop));
    assert(!stop && fsm.consecutive_matches == 0u);

    /* 2 consecutive matches -> UNLOCK + 0ms immediate camera stop! */
    assert(!hakios_face_scan_fsm_on_frame(&fsm, true, &ok_m, 1300ULL, &stop));
    assert(!stop && fsm.consecutive_matches == 1u);
    assert(hakios_face_scan_fsm_on_frame(&fsm, true, &ok_m, 1400ULL, &stop));
    assert(stop && !fsm.camera_running && fsm.state == HAKIOS_SCAN_SUCCEEDED);

    /* Timeout test: >= 3000ms immediately stops camera and rejects */
    assert(hakios_face_scan_fsm_try_start(&fsm, true, true, true, true, true, false, 5000ULL));
    assert(!hakios_face_scan_fsm_on_frame(&fsm, false, &bad_m, 8100ULL, &stop));
    assert(stop && !fsm.camera_running && fsm.state == HAKIOS_SCAN_REJECTED);

    /* Screen-off force stop -> 0ms immediate teardown */
    assert(hakios_face_scan_fsm_try_start(&fsm, true, true, true, true, true, false, 9000ULL));
    assert(fsm.camera_running);
    hakios_face_scan_fsm_force_stop(&fsm);
    assert(!fsm.camera_running && fsm.state == HAKIOS_SCAN_IDLE);
}

static void
test_raw10_to_luma_and_crop(void)
{
    /* 16x16 RAW10 image: stride = 20 bytes */
    uint8_t raw10[16 * 20];
    memset(raw10, 140, sizeof(raw10));
    uint8_t luma[4 * 4];
    uint32_t ow = 0, oh = 0;
    assert(hakios_raw10_to_luma_quarter(raw10, 16u, 16u, 20u, luma, &ow, &oh));
    assert(ow == 4u && oh == 4u);
    assert(luma[0] > 100u && luma[0] < 160u);
}

static void
test_oriented_crop_exif_roundtrip(void)
{
    /* Build an upright 120x160 portrait image containing Subject A at Vision bbox
     * x=[0.25..0.75], y=[0.25..0.75] (bottom-left origin -> top-left u=[0.25..0.75], v=[0.25..0.75]). */
    const uint32_t uw = 128u, uh = 160u;
    uint8_t upright[128 * 160];
    memset(upright, 90, sizeof(upright));
    uint8_t face64[64 * 64];
    make_synthetic_face(face64, 0, 0, 0, 1.0f, 0.0f);

    /* Stamp face64 into upright[x=32..95, y=40..103] (exact 64x64 at u=[0.25..0.75], v=[0.25..0.65]) */
    for (uint32_t fy = 0u; fy < 64u; ++fy) {
        for (uint32_t fx = 0u; fx < 64u; ++fx) {
            upright[(40u + fy) * uw + (32u + fx)] = face64[fy * 64u + fx];
        }
    }
    /* Vision bbox (bottom-left origin): x=32/128=0.25, w=64/128=0.5, y=(160-104)/160=0.35, h=64/160=0.40 */
    const float bb_x = 0.25f, bb_y = 0.35f, bb_w = 0.50f, bb_h = 0.40f;

    struct hakios_face_template ref_tpl;
    struct hakios_face_quality q;
    memset(&ref_tpl, 0, sizeof(ref_tpl));
    assert(hakios_face_extract_descriptor(face64, &ref_tpl, &q));

    struct hakios_faceid_vault vault;
    memset(&vault, 0, sizeof(vault));
    vault.template_count = 1u;
    vault.unlock_enabled = 1u;
    vault.templates[0] = ref_tpl;

    /* Test EXIF 1 (Up), 2 (UpMirrored), 5 (LeftMirrored 160x128 landscape!),
     * 6 (Right 160x128 landscape!), 8 (Left 160x128 landscape!) */
    const uint32_t orients[5] = { 1u, 2u, 5u, 6u, 8u };
    for (size_t oi = 0u; oi < 5u; ++oi) {
        uint32_t orient = orients[oi];
        bool swapped = (orient >= 5u);
        uint32_t rw = swapped ? uh : uw;
        uint32_t rh = swapped ? uw : uh;
        uint8_t raw[160 * 160];
        memset(raw, 0, sizeof(raw));

        /* Forward-encode upright(ux, uy) -> raw(rx, ry) so applying EXIF orient recovers upright */
        for (uint32_t uy = 0u; uy < uh; ++uy) {
            for (uint32_t ux = 0u; ux < uw; ++ux) {
                uint32_t rx = ux, ry = uy;
                if (orient == 2u) { rx = uw - 1u - ux; ry = uy; }
                else if (orient == 5u) { rx = uy; ry = ux; }
                else if (orient == 6u) { rx = uy; ry = uw - 1u - ux; }
                else if (orient == 8u) { rx = uh - 1u - uy; ry = ux; }
                raw[ry * rw + rx] = upright[uy * uw + ux];
            }
        }

        uint8_t cropped[64 * 64];
        assert(hakios_face_crop_luma_oriented_64x64(raw, rw, rh, rw, bb_x, bb_y, bb_w, bb_h, orient, cropped));

        /* Verify exact pixel alignment + descriptor cosine >= 0.98 against upright reference! */
        int max_diff = 0;
        for (uint32_t i = 0u; i < 64u * 64u; ++i) {
            int d = abs((int)cropped[i] - (int)face64[i]);
            if (d > max_diff) max_diff = d;
        }
        assert(max_diff <= 2);

        struct hakios_face_template got_tpl;
        memset(&got_tpl, 0, sizeof(got_tpl));
        assert(hakios_face_extract_descriptor(cropped, &got_tpl, &q));
        struct hakios_face_match_result mr;
        hakios_face_match_vault(&vault, &got_tpl, &mr);
        assert(mr.matched && mr.best_cosine >= 0.98f);
    }
}

int
main(void)
{
    test_quality_gate_rejects_spoofs();
    test_positive_and_negative_matching();
    test_lockscreen_scan_fsm_0ms_power_discipline();
    test_raw10_to_luma_and_crop();
    test_oriented_crop_exif_roundtrip();
    printf("PASS: test_r959_face_algo (quality+pos+neg+geom+2frame-fsm+0ms-stop+raw10+exif-orient)\n");
    return 0;
}
