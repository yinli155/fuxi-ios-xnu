// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hakios_auth_probe.m — r959 CLI Diagnostic, Live Passcode/FaceID Verifier &
 * Guaranteed Cleanup Utility (/redwood/bin/hakios_auth_probe).
 *
 * Subcommands:
 *   --status                       Print JSON status (passcode, lockstate, faceid, escape hatches)
 *   --set-passcode <pin>           Set new passcode (when unset) and verify
 *   --verify-passcode <pin>        Verify passcode (exit 0 on match, 3 on mismatch)
 *   --change-passcode <old> <new>  Change passcode after verifying <old>
 *   --clear-passcode <old>         Turn off passcode after verifying <old>
 *   --lock                         Lock device immediately (skip grace)
 *   --unlock <pin>                 Unlock device with <pin>
 *   --force-clear                  Unconditionally clear test passcode & FaceID templates (cleanup!)
 *   --camera-front-probe           Open /dev/hakios-camera sensor 2 (OV32C), read 3 real frames,
 *                                  evaluate luma/quality, close immediately (0ms power-down)
 *   --faceid-selftest              Run positive/negative FaceID template match & anti-spoof test
 *   --faceid-clear                 Clear enrolled FaceID templates
 */
#import <Foundation/Foundation.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <notify.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios_auth_core.h"
#include "hakios_face_algo.h"

/* Match bsd/sys/hakios.camera.h layout bit-exact */
#define HAKIOS_CAM_DEV     "/dev/hakios-camera"
#define HAKIOS_CAM_MAGIC   "RWFRAME1"
#define HAKIOS_CAM_SENSOR  3u

struct hakios_cam_frame_hdr {
    char     magic[8];
    uint32_t header_bytes;
    uint32_t width, height;
    uint32_t stride;
    uint32_t format;
    uint32_t bayer;
    uint32_t black;
    uint64_t sequence;
    uint64_t time;
    uint32_t exposure_lines;
    uint32_t line_ns;
    uint32_t gain;
    uint32_t gain_unity;
    uint32_t gain_max;
    uint32_t frame_lines;
    uint32_t frame_lines_min;
    uint32_t frame_lines_max;
    uint32_t margin;
    uint32_t sensor;
    uint32_t focus;
    uint32_t reserved[5];
};

struct hakios_cam_cmd {
    uint32_t command;
    uint32_t bytes;
    uint32_t a, b, c, d;
};

static void
broadcast_change(bool pc_set, bool locked, bool pc_changed)
{
    int tok = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(HAKIOS_AUTH_NOTIFY_PASSCODE, &tok) == NOTIFY_STATUS_OK && tok != NOTIFY_TOKEN_INVALID) {
        (void)notify_set_state(tok, pc_set ? 1ULL : 0ULL);
        (void)notify_post(HAKIOS_AUTH_NOTIFY_PASSCODE);
        (void)notify_cancel(tok);
    }
    tok = NOTIFY_TOKEN_INVALID;
    if (notify_register_check(HAKIOS_AUTH_NOTIFY_LOCK, &tok) == NOTIFY_STATUS_OK && tok != NOTIFY_TOKEN_INVALID) {
        (void)notify_set_state(tok, locked ? 1ULL : 0ULL);
        (void)notify_post(HAKIOS_AUTH_NOTIFY_LOCK);
        (void)notify_cancel(tok);
    }
    if (pc_changed) {
        (void)notify_post(HAKIOS_AUTH_NOTIFY_MC_PC);
    }
    (void)notify_post(HAKIOS_AUTH_NOTIFY_CHANGED);
}

static int
cmd_status(const struct hakios_auth_paths *p)
{
    uint64_t now = hakios_auth_monotonic_ms();
    uint32_t failed = 0u;
    bool pc_set = hakios_passcode_is_set(p);
    int mkb_state = hakios_auth_get_mkb_lock_state(p, now, &failed);
    int32_t stype = 0, smtype = 1;
    (void)hakios_passcode_get_screen_type(p, &stype, &smtype);
    uint32_t grace = hakios_passcode_get_grace_period(p);

    struct hakios_faceid_vault fv;
    bool fi_enrolled = hakios_faceid_vault_load(p, &fv);
    uint32_t fi_tpls = fi_enrolled ? fv.template_count : 0u;
    bool fi_unlock = fi_enrolled && (fv.unlock_enabled != 0u);
    hakios_secure_zero(&fv, sizeof(fv));

    bool pc_esc = hakios_auth_passcode_escaped(p);
    bool fi_esc = hakios_auth_faceid_escaped(p);
    bool cam_dev_ok = (access(HAKIOS_CAM_DEV, R_OK | W_OK) == 0);

    printf("{\"passcode_set\":%s,\"mkb_lock_state\":%d,\"locked\":%s,"
           "\"failed_attempts\":%u,\"screen_type\":%d,\"simple_type\":%d,"
           "\"grace_period_sec\":%u,\"should_wipe\":false,\"permanently_blocked\":false,"
           "\"faceid_mode\":\"ov32c_2d_rgb_visual\",\"faceid_enrolled\":%s,"
           "\"faceid_unlock_enabled\":%s,\"faceid_templates\":%u,"
           "\"passcode_escaped\":%s,\"faceid_escaped\":%s,\"camera_dev_ready\":%s}\n",
           pc_set ? "true" : "false",
           mkb_state,
           (mkb_state == HAKIOS_MKB_STATE_LOCKED) ? "true" : "false",
           failed, stype, smtype, grace,
           fi_enrolled ? "true" : "false",
           fi_unlock ? "true" : "false",
           fi_tpls,
           pc_esc ? "true" : "false",
           fi_esc ? "true" : "false",
           cam_dev_ok ? "true" : "false");
    return 0;
}

static int
cmd_camera_front_probe(void)
{
    int fd = open(HAKIOS_CAM_DEV, O_RDWR);
    if (fd < 0) {
        printf("R959_FRONT_CAM_PROBE_FAIL open_errno=%d\n", errno);
        return 1;
    }
    /* Select sensor 2 = front (OV32C), default mode (~0u) */
    struct hakios_cam_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.command = HAKIOS_CAM_SENSOR;
    cmd.bytes = 0u;
    cmd.a = 2u;
    cmd.b = ~0u;
    if (write(fd, &cmd, sizeof(cmd)) != (ssize_t)sizeof(cmd)) {
        int e = errno;
        close(fd);
        printf("R959_FRONT_CAM_PROBE_FAIL select_sensor2_errno=%d\n", e);
        return 2;
    }

    /* Probe header first to learn exact frame size */
    struct hakios_cam_frame_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    ssize_t n = read(fd, &hdr, sizeof(hdr));
    if (n < (ssize_t)sizeof(hdr) || memcmp(hdr.magic, HAKIOS_CAM_MAGIC, 8u) != 0) {
        int e = errno;
        close(fd);
        printf("R959_FRONT_CAM_PROBE_FAIL hdr_read=%zd errno=%d\n", n, e);
        return 3;
    }

    size_t frame_bytes = (size_t)hdr.stride * (size_t)hdr.height;
    if (frame_bytes == 0u || frame_bytes > 32u * 1024u * 1024u) {
        close(fd);
        printf("R959_FRONT_CAM_PROBE_FAIL bad_size=%zu\n", frame_bytes);
        return 4;
    }
    size_t total_buf = sizeof(hdr) + frame_bytes;
    uint8_t *buf = (uint8_t *)malloc(total_buf);
    if (buf == NULL) {
        close(fd);
        return 5;
    }

    uint32_t frames_ok = 0u;
    float last_mean = 0.0f, last_std = 0.0f, last_edge = 0.0f;
    uint32_t last_w = hdr.width, last_h = hdr.height, last_sensor = hdr.sensor;

    for (int f = 0; f < 3; ++f) {
        ssize_t r = read(fd, buf, total_buf);
        if (r < (ssize_t)sizeof(hdr)) {
            continue;
        }
        const struct hakios_cam_frame_hdr *fh = (const struct hakios_cam_frame_hdr *)buf;
        if (memcmp(fh->magic, HAKIOS_CAM_MAGIC, 8u) != 0 || fh->sensor != 2u) {
            continue;
        }
        last_w = fh->width;
        last_h = fh->height;
        last_sensor = fh->sensor;
        size_t payload = (size_t)r - sizeof(hdr);
        if (payload >= (size_t)fh->stride * (size_t)fh->height) {
            uint32_t qw = fh->width / 4u;
            uint32_t qh = fh->height / 4u;
            uint8_t *luma = (uint8_t *)malloc((size_t)qw * (size_t)qh);
            if (luma != NULL) {
                uint32_t ow = 0u, oh = 0u;
                if (hakios_raw10_to_luma_quarter(buf + sizeof(hdr), fh->width, fh->height,
                                                 fh->stride, luma, &ow, &oh)) {
                    uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE];
                    if (hakios_face_crop_luma_64x64(luma, ow, oh, ow,
                                                    (float)ow * 0.25f, (float)oh * 0.25f,
                                                    (float)ow * 0.5f, (float)oh * 0.5f, patch)) {
                        struct hakios_face_quality q;
                        hakios_face_eval_quality(patch, &q);
                        last_mean = q.mean_luma;
                        last_std = q.std_luma;
                        last_edge = q.edge_energy;
                        ++frames_ok;
                    }
                }
                free(luma);
            }
        }
    }
    free(buf);
    /* Immediate close -> kernel hakios.fuxi_camera.c powers down OV32C to 0mW! */
    close(fd);

    if (frames_ok == 0u) {
        printf("R959_FRONT_CAM_PROBE_FAIL no_valid_ov32c_frames\n");
        return 6;
    }
    printf("R959_FRONT_CAM_PROBE_OK sensor=%u dims=%ux%u frames=%u mean=%.1f std=%.1f edge=%.1f closed=1\n",
           last_sensor, last_w, last_h, frames_ok, last_mean, last_std, last_edge);
    return 0;
}

static void
synth_face_patch(uint8_t out[64 * 64], int identity, int shift_x)
{
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            int sx = x - shift_x;
            double v = 128.0;
            if (identity == 0) {
                /* Subject A: distinct oval + eyes + nose bridge + mouth */
                double dx = (sx - 32.0) / 22.0, dy = (y - 32.0) / 26.0;
                if (dx * dx + dy * dy < 1.0) v += 42.0;
                if ((sx - 22) * (sx - 22) + (y - 24) * (y - 24) < 20) v -= 68.0;
                if ((sx - 42) * (sx - 42) + (y - 24) * (y - 24) < 20) v -= 68.0;
                if (abs(sx - 32) <= 3 && y >= 26 && y <= 40) v += 36.0;
                if (abs(y - 47) <= 2 && sx >= 22 && sx <= 42) v -= 55.0;
            } else {
                /* Subject B: markedly different geometry + frequency pattern */
                v = 110.0 + 55.0 * sin((double)sx * 0.42 + (double)y * 0.25)
                          + 35.0 * cos((double)y * 0.55 - (double)sx * 0.18);
            }
            if (v < 0.0) v = 0.0;
            if (v > 255.0) v = 255.0;
            out[y * 64 + x] = (uint8_t)v;
        }
    }
}

static int
cmd_faceid_selftest(const struct hakios_auth_paths *p)
{
    uint8_t pA[64 * 64], pA2[64 * 64], pB[64 * 64], pDark[64 * 64], pWall[64 * 64];
    synth_face_patch(pA, 0, 0);
    synth_face_patch(pA2, 0, 1);
    synth_face_patch(pB, 1, 0);
    memset(pDark, 5, sizeof(pDark));
    memset(pWall, 210, sizeof(pWall));

    struct hakios_face_template tA, tA2, tB, tDark, tWall;
    struct hakios_face_quality q;
    memset(&tA, 0, sizeof(tA));
    memset(&tA2, 0, sizeof(tA2));
    memset(&tB, 0, sizeof(tB));
    memset(&tDark, 0, sizeof(tDark));
    memset(&tWall, 0, sizeof(tWall));

    if (!hakios_face_extract_descriptor(pA, &tA, &q) ||
        !hakios_face_extract_descriptor(pA2, &tA2, &q) ||
        !hakios_face_extract_descriptor(pB, &tB, &q)) {
        printf("R959_FACEID_SELFTEST_FAIL extract\n");
        return 1;
    }
    bool dark_rej = !hakios_face_extract_descriptor(pDark, &tDark, &q);
    bool wall_rej = !hakios_face_extract_descriptor(pWall, &tWall, &q);

    struct hakios_faceid_vault v;
    memset(&v, 0, sizeof(v));
    v.unlock_enabled = 1u;
    v.template_count = 1u;
    v.templates[0] = tA;
    if (!hakios_faceid_vault_save(p, &v)) {
        printf("R959_FACEID_SELFTEST_FAIL save\n");
        return 2;
    }
    struct hakios_faceid_vault loaded;
    if (!hakios_faceid_vault_load(p, &loaded)) {
        (void)hakios_faceid_clear(p);
        printf("R959_FACEID_SELFTEST_FAIL load\n");
        return 3;
    }
    struct hakios_face_match_result r_pos, r_neg;
    hakios_face_match_vault(&loaded, &tA2, &r_pos);
    hakios_face_match_vault(&loaded, &tB, &r_neg);
    (void)hakios_faceid_clear(p);

    if (!dark_rej || !wall_rej || !r_pos.matched || r_neg.matched) {
        printf("R959_FACEID_SELFTEST_FAIL dark=%d wall=%d pos=%d(%.3f) neg=%d(%.3f)\n",
               dark_rej, wall_rej, r_pos.matched, r_pos.best_cosine,
               r_neg.matched, r_neg.best_cosine);
        return 4;
    }
    printf("R959_FACEID_SELFTEST_OK pos_cos=%.3f neg_cos=%.3f dark_rej=1 wall_rej=1 cleaned=1\n",
           r_pos.best_cosine, r_neg.best_cosine);
    return 0;
}

int
main(int argc, char **argv)
{
    struct hakios_auth_paths paths;
    hakios_auth_paths_init(&paths, NULL);
    (void)hakios_auth_ensure_dirs(&paths, (geteuid() == 0));

    if (argc < 2 || strcmp(argv[1], "--status") == 0) {
        return cmd_status(&paths);
    }
    if (strcmp(argv[1], "--set-passcode") == 0 && argc >= 3) {
        int rc = hakios_passcode_set_or_change(&paths, NULL, argv[2], HAKIOS_PBKDF2_DEFAULT_ITER, NULL);
        if (rc == HAKIOS_MKB_SUCCESS) {
            broadcast_change(true, false, true);
            printf("R959_PASSCODE_SET_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_SET_FAIL rc=%d\n", rc);
        return 1;
    }
    if (strcmp(argv[1], "--verify-passcode") == 0 && argc >= 3) {
        int rc = hakios_passcode_verify(&paths, argv[2], strlen(argv[2]));
        if (rc == HAKIOS_MKB_SUCCESS) {
            printf("R959_PASSCODE_VERIFY_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_VERIFY_REJECT rc=%d\n", rc);
        return 3;
    }
    if (strcmp(argv[1], "--change-passcode") == 0 && argc >= 4) {
        int rc = hakios_passcode_set_or_change(&paths, argv[2], argv[3], HAKIOS_PBKDF2_DEFAULT_ITER, NULL);
        if (rc == HAKIOS_MKB_SUCCESS) {
            broadcast_change(true, false, true);
            printf("R959_PASSCODE_CHANGE_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_CHANGE_FAIL rc=%d\n", rc);
        return 1;
    }
    if (strcmp(argv[1], "--clear-passcode") == 0 && argc >= 3) {
        int rc = hakios_passcode_set_or_change(&paths, argv[2], NULL, HAKIOS_PBKDF2_DEFAULT_ITER, NULL);
        if (rc == HAKIOS_MKB_SUCCESS) {
            broadcast_change(false, false, true);
            printf("R959_PASSCODE_CLEAR_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_CLEAR_FAIL rc=%d\n", rc);
        return 1;
    }
    if (strcmp(argv[1], "--lock") == 0) {
        bool ok = hakios_auth_request_lock(&paths, true, hakios_auth_monotonic_ms());
        if (ok) {
            broadcast_change(true, true, false);
            printf("R959_PASSCODE_LOCK_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_LOCK_FAIL\n");
        return 1;
    }
    if (strcmp(argv[1], "--unlock") == 0 && argc >= 3) {
        int rc = hakios_auth_unlock_with_passcode(&paths, argv[2], strlen(argv[2]));
        if (rc == HAKIOS_MKB_SUCCESS) {
            broadcast_change(hakios_passcode_is_set(&paths), false, false);
            printf("R959_PASSCODE_UNLOCK_OK\n");
            return 0;
        }
        printf("R959_PASSCODE_UNLOCK_REJECT rc=%d\n", rc);
        return 3;
    }
    if (strcmp(argv[1], "--force-clear") == 0) {
        bool ok1 = hakios_passcode_force_clear(&paths);
        bool ok2 = hakios_faceid_clear(&paths);
        broadcast_change(false, false, true);
        printf("R959_AUTH_FORCE_CLEAR_OK pc=%d fi=%d\n", ok1 ? 1 : 0, ok2 ? 1 : 0);
        return (ok1 && ok2) ? 0 : 1;
    }
    if (strcmp(argv[1], "--camera-front-probe") == 0) {
        return cmd_camera_front_probe();
    }
    if (strcmp(argv[1], "--faceid-selftest") == 0) {
        return cmd_faceid_selftest(&paths);
    }
    if (strcmp(argv[1], "--faceid-clear") == 0) {
        bool ok = hakios_faceid_clear(&paths);
        broadcast_change(hakios_passcode_is_set(&paths), false, false);
        printf("R959_FACEID_CLEAR_OK ok=%d\n", ok ? 1 : 0);
        return ok ? 0 : 1;
    }
    fprintf(stderr, "Usage: hakios_auth_probe [--status|--set-passcode <p>|--verify-passcode <p>|"
                    "--change-passcode <o> <n>|--clear-passcode <o>|--lock|--unlock <p>|"
                    "--force-clear|--camera-front-probe|--faceid-selftest|--faceid-clear]\n");
    return 2;
}
