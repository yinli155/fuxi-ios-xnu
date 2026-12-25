// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * inject_auth_r959.m — r959 libhakios.auth.dylib (/redwood/k -> SpringBoard, Preferences)
 *
 * 1) SpringBoard:
 *    - Real PBKDF2-HMAC-SHA256 Passcode via shared MobileKeyBag/ManagedConfiguration hooks
 *    - Boot/Respring lock initialization when passcode is set; safe anti-wipe & anti-permanent-lock
 *    - Real Xiaomi 13 front OV32C 2D visual Face ID on Lock Screen (Vision CPU face/landmarks
 *      quality gate + 256-dim HOG+LBP descriptor, 2 consecutive strict matches)
 *    - STRICT 0mW dark-screen / unlocked power discipline: camera NEVER runs when screen is off,
 *      unlocked, or unenrolled; 0ms synchronous stop on screen-off / unlock / passcode entry / 3s timeout
 * 2) Preferences:
 *    - Native "Face ID & Passcode" ("面容 ID 与密码") entry restoration
 *    - Full Passcode enable / change / disable (4-digit, 6-digit, custom numeric, alphanumeric)
 *    - Anti-wipe lock ("Erase Data" switch permanently disabled)
 *    - Native-style modal live front-camera circular Face ID enrollment UI (HakiosFaceIDEnrollViewController)
 *      with honest 2D RGB visual disclosure
 * 3) Zero Respring regression:
 *    - Constructor performs ZERO dlopen(), ZERO Vision/AVFoundation init, ZERO PBKDF2.
 *    - Links ONLY public Apple frameworks (0 PrivateFrameworks, 0 dyld interposition, 0 private retain-count APIs).
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <Vision/Vision.h>

#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hakios_auth_core.h"
#include "hakios_auth_mkb_mc.h"
#include "hakios_face_algo.h"

const char kHakiosAuthR959Marker[] =
    "hakios-auth: r959 passcode+ov32c-2d-faceid armed (0-private-fw, 0ms-cam-stop)";

static int g_auth_console_fd = -1;
static unsigned g_auth_log_cnt = 0u;
static const char *g_auth_prog = "unknown";

static void __attribute__((format(printf, 1, 2)))
auth_log(const char *fmt, ...)
{
    unsigned idx = __atomic_fetch_add(&g_auth_log_cnt, 1u, __ATOMIC_RELAXED);
    if (idx >= 120u) {
        return;
    }
    int fd = __atomic_load_n(&g_auth_console_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        return;
    }
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    char line[320];
    int len = snprintf(line, sizeof(line), "hakios-auth[%s]: %.*s\n",
                       g_auth_prog, n < (int)sizeof(msg) ? n : (int)sizeof(msg) - 1, msg);
    if (len > 0) {
        if ((size_t)len > sizeof(line)) len = (int)sizeof(line);
        (void)write(fd, line, (size_t)len);
    }
}

/* ========================================================================= */
/* 1. Shared Vision CPU Face Detector + 256-dim HOG+LBP Extractor            */
/* ========================================================================= */

static bool
landmark_region_centroid(VNFaceLandmarkRegion2D *reg, CGPoint *out_pt)
{
    if (reg == nil || reg.pointCount == 0 || out_pt == NULL) {
        return false;
    }
    const CGPoint *pts = reg.normalizedPoints;
    if (pts == NULL) {
        return false;
    }
    double sx = 0.0, sy = 0.0;
    NSUInteger cnt = reg.pointCount;
    for (NSUInteger i = 0; i < cnt; ++i) {
        sx += pts[i].x;
        sy += pts[i].y;
    }
    out_pt->x = (CGFloat)(sx / (double)cnt);
    out_pt->y = (CGFloat)(sy / (double)cnt);
    return true;
}

static bool
extract_face_template_from_pixel_buffer(CVPixelBufferRef pb,
                                        struct hakios_face_template *out_tpl,
                                        struct hakios_face_quality *out_q,
                                        bool *out_face_found)
{
    if (out_face_found != NULL) *out_face_found = false;
    if (pb == NULL || out_tpl == NULL) {
        return false;
    }
    memset(out_tpl, 0, sizeof(*out_tpl));

    @autoreleasepool {
        VNDetectFaceLandmarksRequest *req = [[VNDetectFaceLandmarksRequest alloc] init];
        /* CRITICAL: fuxi (SM8550) has no Apple Neural Engine -> always run Vision on CPU */
        req.usesCPUOnly = YES;

        size_t pw = CVPixelBufferGetWidth(pb);
        size_t ph = CVPixelBufferGetHeight(pb);
        /* Try primary orientation first, fall back to secondary, and record exact used_orient */
        CGImagePropertyOrientation used_orient = (pw > ph) ? kCGImagePropertyOrientationLeftMirrored
                                                           : kCGImagePropertyOrientationUpMirrored;
        VNImageRequestHandler *handler =
            [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb
                                                     orientation:used_orient
                                                         options:@{}];
        NSError *err = nil;
        BOOL ok = [handler performRequests:@[req] error:&err];
        NSArray<VNFaceObservation *> *results = ok ? req.results : nil;
        if (results.count == 0) {
            CGImagePropertyOrientation alt_orient = (pw > ph) ? kCGImagePropertyOrientationRight
                                                              : kCGImagePropertyOrientationUp;
            VNImageRequestHandler *h2 =
                [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb
                                                         orientation:alt_orient
                                                             options:@{}];
            err = nil;
            if ([h2 performRequests:@[req] error:&err] && req.results.count > 0) {
                results = req.results;
                used_orient = alt_orient;
            }
        }
        if (results.count == 0 && pw > ph) {
            VNImageRequestHandler *h3 =
                [[VNImageRequestHandler alloc] initWithCVPixelBuffer:pb
                                                         orientation:kCGImagePropertyOrientationUp
                                                             options:@{}];
            err = nil;
            if ([h3 performRequests:@[req] error:&err] && req.results.count > 0) {
                results = req.results;
                used_orient = kCGImagePropertyOrientationUp;
            }
        }
        if (results.count == 0) {
            return false;
        }

        /* Pick largest valid face observation */
        VNFaceObservation *best = nil;
        double best_area = 0.0;
        for (VNFaceObservation *obs in results) {
            CGRect bb = obs.boundingBox;
            double area = bb.size.width * bb.size.height;
            if (bb.size.width >= 0.14 && bb.size.height >= 0.14 && area > best_area) {
                best_area = area;
                best = obs;
            }
        }
        if (best == nil) {
            return false;
        }
        if (out_face_found != NULL) {
            *out_face_found = true;
        }

        /* Extract 5 canonical landmark points if available */
        VNFaceLandmarks2D *lm = best.landmarks;
        CGPoint le = CGPointZero, re = CGPointZero, ns = CGPointZero;
        bool has_le = landmark_region_centroid(lm.leftEye, &le);
        bool has_re = landmark_region_centroid(lm.rightEye, &re);
        bool has_ns = landmark_region_centroid(lm.nose, &ns);
        bool has_mo = false;
        CGPoint ml = CGPointZero, mr = CGPointZero;
        if (lm.outerLips != nil && lm.outerLips.pointCount >= 4 && lm.outerLips.normalizedPoints != NULL) {
            const CGPoint *mp = lm.outerLips.normalizedPoints;
            NSUInteger mc = lm.outerLips.pointCount;
            ml = mp[0];
            mr = mp[0];
            for (NSUInteger i = 1; i < mc; ++i) {
                if (mp[i].x < ml.x) ml = mp[i];
                if (mp[i].x > mr.x) mr = mp[i];
            }
            has_mo = true;
        }
        if (has_le && has_re && has_ns && has_mo) {
            float aspect = (best.boundingBox.size.height > 1e-4)
                ? (float)(best.boundingBox.size.width / best.boundingBox.size.height) : 1.0f;
            if (hakios_face_build_geom((float)le.x, (float)le.y,
                                       (float)re.x, (float)re.y,
                                       (float)ns.x, (float)ns.y,
                                       (float)ml.x, (float)ml.y,
                                       (float)mr.x, (float)mr.y,
                                       aspect, out_tpl->geom)) {
                out_tpl->has_geom = 1u;
            }
        }

        /* Crop Y-luma plane of the face bounding box into 64x64 */
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            return false;
        }
        const uint8_t *luma = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t lw = CVPixelBufferGetWidthOfPlane(pb, 0);
        size_t lh = CVPixelBufferGetHeightOfPlane(pb, 0);
        size_t lstride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        if (luma == NULL || lw == 0 || lh == 0) {
            /* Non-planar fallback */
            luma = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
            lw = pw;
            lh = ph;
            lstride = CVPixelBufferGetBytesPerRow(pb);
        }

        CGRect bb = best.boundingBox;
        /* Use EXIF-inverse oriented crop matching exact used_orient so patch is 100% upright & aligned */
        uint8_t patch[HAKIOS_FACE_ROI_SIZE * HAKIOS_FACE_ROI_SIZE];
        bool cropped = (luma != NULL) &&
                       hakios_face_crop_luma_oriented_64x64(
                           luma, (uint32_t)lw, (uint32_t)lh, (uint32_t)lstride,
                           (float)bb.origin.x, (float)bb.origin.y,
                           (float)bb.size.width, (float)bb.size.height,
                           (uint32_t)used_orient, patch);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

        if (!cropped) {
            return false;
        }
        return hakios_face_extract_descriptor(patch, out_tpl, out_q);
    }
}

static AVCaptureDevice *
find_front_camera_device(void)
{
    AVCaptureDeviceDiscoverySession *disc = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionFront];
    if (disc.devices.count > 0) {
        return disc.devices.firstObject;
    }
    return [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
                                              mediaType:AVMediaTypeVideo
                                               position:AVCaptureDevicePositionFront];
}

static void
configure_front_video_connection(AVCaptureVideoDataOutput *output)
{
    AVCaptureConnection *conn = [output connectionWithMediaType:AVMediaTypeVideo];
    if (conn == nil) {
        return;
    }
    if (conn.isVideoOrientationSupported) {
        conn.videoOrientation = AVCaptureVideoOrientationPortrait;
    }
    if (conn.isVideoMirroringSupported) {
        conn.automaticallyAdjustsVideoMirroring = NO;
        conn.videoMirrored = YES;
    }
}

/* ========================================================================= */
/* 2. SpringBoard: Passcode + OV32C LockScreen 2D Visual Face ID Scanner     */
/* ========================================================================= */

static volatile int g_sb_screen_on = 1;
static volatile uint64_t g_sb_scan_cancel_gen = 0ULL;
static volatile int g_sb_hooks_armed = 0;
static volatile int g_sb_mc_armed = 0;

static void sb_notify_keybag_refresh(void);
static void sb_trigger_unlock_ui(void);
static void sb_trigger_biometric_fail_feedback(void);

@interface HakiosSBFaceScanner : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
+ (instancetype)sharedScanner;
- (void)tryStartScan;
- (void)forceStopImmediate:(const char *)reason;
@end

@implementation HakiosSBFaceScanner {
    dispatch_queue_t _camQueue;
    AVCaptureSession *_session;
    struct hakios_face_scan_fsm _fsm;
    struct hakios_faceid_vault _vault;
    BOOL _hasVault;
    uint64_t _sessionToken;
}

+ (instancetype)sharedScanner
{
    static HakiosSBFaceScanner *inst = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        inst = [[HakiosSBFaceScanner alloc] init];
    });
    return inst;
}

- (instancetype)init
{
    self = [super init];
    if (self) {
        _camQueue = dispatch_queue_create("com.hakios.r959.faceid.sb.cam", DISPATCH_QUEUE_SERIAL);
        hakios_face_scan_fsm_init(&_fsm);
        _hasVault = NO;
        _sessionToken = 0ULL;
    }
    return self;
}

- (void)_teardownSessionLocked:(const char *)reason
{
    hakios_face_scan_fsm_force_stop(&_fsm);
    _sessionToken += 1ULL;
    if (_session != nil) {
        AVCaptureSession *s = _session;
        _session = nil;
        if (s.isRunning) {
            [s stopRunning];
        }
        for (AVCaptureInput *inp in [s.inputs copy]) {
            [s removeInput:inp];
        }
        for (AVCaptureOutput *out in [s.outputs copy]) {
            [s removeOutput:out];
        }
        auth_log("faceid-sb: camera stopped 0ms (%s)", reason ? reason : "stop");
    }
    hakios_secure_zero(&_vault, sizeof(_vault));
    _hasVault = NO;
}

- (void)forceStopImmediate:(const char *)reason
{
    const char *r = reason ? reason : "force";
    /* Bump atomic cancel generation immediately (visible mid-Vision on camQueue!) */
    (void)__atomic_fetch_add(&g_sb_scan_cancel_gen, 1ULL, __ATOMIC_SEQ_CST);
    dispatch_async(_camQueue, ^{
        [self _teardownSessionLocked:r];
    });
}

- (void)tryStartScan
{
    dispatch_async(_camQueue, ^{
        const struct hakios_auth_paths *p = hakios_auth_default_paths();
        uint64_t now = hakios_auth_monotonic_ms();
        bool screen_on = (__atomic_load_n(&g_sb_screen_on, __ATOMIC_ACQUIRE) != 0);
        bool has_pc = hakios_passcode_is_set(p);
        int mkb_st = hakios_auth_get_mkb_lock_state(p, now, NULL);
        bool is_locked = (mkb_st == HAKIOS_MKB_STATE_LOCKED);
        bool escaped = hakios_auth_faceid_escaped(p);
        bool enrolled = (!escaped) && hakios_faceid_vault_load(p, &self->_vault);
        bool unlock_en = enrolled && (self->_vault.unlock_enabled != 0u);
        self->_hasVault = enrolled ? YES : NO;

        if (!hakios_face_scan_fsm_try_start(&self->_fsm, screen_on, is_locked, has_pc,
                                            enrolled, unlock_en, escaped, now)) {
            if (self->_session != nil) {
                [self _teardownSessionLocked:"precondition-not-met"];
            }
            return;
        }

        AVCaptureDevice *dev = find_front_camera_device();
        if (dev == nil) {
            [self _teardownSessionLocked:"no-front-camera"];
            return;
        }
        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
        if (input == nil) {
            [self _teardownSessionLocked:"input-open-failed"];
            return;
        }

        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        if ([session canSetSessionPreset:AVCaptureSessionPreset640x480]) {
            session.sessionPreset = AVCaptureSessionPreset640x480;
        } else if ([session canSetSessionPreset:AVCaptureSessionPresetMedium]) {
            session.sessionPreset = AVCaptureSessionPresetMedium;
        }
        if (![session canAddInput:input]) {
            [self _teardownSessionLocked:"cannot-add-input"];
            return;
        }
        [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        output.alwaysDiscardsLateVideoFrames = YES;
        output.videoSettings = @{
            (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        };
        [output setSampleBufferDelegate:self queue:self->_camQueue];
        if (![session canAddOutput:output]) {
            [self _teardownSessionLocked:"cannot-add-output"];
            return;
        }
        [session addOutput:output];
        configure_front_video_connection(output);

        self->_session = session;
        self->_sessionToken += 1ULL;
        uint64_t myTok = self->_sessionToken;
        [session startRunning];
        auth_log("faceid-sb: OV32C 2D scan started (max=%llums, max_frames=%u)",
                 (unsigned long long)HAKIOS_FACE_MAX_SCAN_MS, HAKIOS_FACE_MAX_SCAN_FRAMES);

        /* Strict bounded timeout timer -> guarantees 0mW standby even if 0 frames arrive */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(HAKIOS_FACE_MAX_SCAN_MS + 200ULL) * NSEC_PER_MSEC),
                       self->_camQueue, ^{
            if (self->_sessionToken == myTok && self->_session != nil) {
                [self _teardownSessionLocked:"timeout"];
                dispatch_async(dispatch_get_main_queue(), ^{
                    sb_trigger_biometric_fail_feedback();
                });
            }
        });
    });
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection
{
    (void)output;
    (void)connection;
    if (_session == nil || !_hasVault || _fsm.state != HAKIOS_SCAN_ACTIVE) {
        return;
    }
    if (__atomic_load_n(&g_sb_screen_on, __ATOMIC_ACQUIRE) == 0) {
        [self _teardownSessionLocked:"screen-off-in-frame"];
        return;
    }
    uint64_t startTok = _sessionToken;
    uint64_t startCancelGen = __atomic_load_n(&g_sb_scan_cancel_gen, __ATOMIC_ACQUIRE);

    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (pb == NULL) {
        return;
    }

    struct hakios_face_template cand;
    struct hakios_face_quality q;
    bool face_found = false;
    bool extracted = extract_face_template_from_pixel_buffer(pb, &cand, &q, &face_found);

    /* P0-2 post-Vision re-check: if user pressed power button / unlocked / entered passcode
     * during CPU Vision inference, abort immediately and NEVER unlock behind screen-off! */
    if (__atomic_load_n(&g_sb_screen_on, __ATOMIC_ACQUIRE) == 0 ||
        __atomic_load_n(&g_sb_scan_cancel_gen, __ATOMIC_ACQUIRE) != startCancelGen ||
        _session == nil || _sessionToken != startTok ||
        _fsm.state != HAKIOS_SCAN_ACTIVE) {
        [self _teardownSessionLocked:"screen-off-post-vision"];
        return;
    }

    struct hakios_face_match_result res;
    memset(&res, 0, sizeof(res));
    if (extracted && face_found) {
        hakios_face_match_vault(&_vault, &cand, &res);
    }

    bool should_stop = false;
    uint64_t now = hakios_auth_monotonic_ms();
    bool unlocked = hakios_face_scan_fsm_on_frame(&_fsm, (extracted && face_found), &res, now, &should_stop);

    if (unlocked) {
        /* Final atomic guard right before biometric unlock mutation */
        if (__atomic_load_n(&g_sb_screen_on, __ATOMIC_ACQUIRE) == 0 ||
            __atomic_load_n(&g_sb_scan_cancel_gen, __ATOMIC_ACQUIRE) != startCancelGen) {
            [self _teardownSessionLocked:"screen-off-pre-unlock"];
            return;
        }
        auth_log("faceid-sb: MATCHED cos=%.3f geom=%.3f frames=%u -> unlocking",
                 res.best_cosine, res.best_geom_dist, _fsm.frames_seen);
        [self _teardownSessionLocked:"matched-unlock"];
        const struct hakios_auth_paths *p = hakios_auth_default_paths();
        if (hakios_auth_unlock_via_biometric(p)) {
            hakios_auth_broadcast_state(true, false, false);
            dispatch_async(dispatch_get_main_queue(), ^{
                sb_notify_keybag_refresh();
            });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                sb_notify_keybag_refresh();
                sb_trigger_unlock_ui();
            });
        }
    } else if (should_stop) {
        auth_log("faceid-sb: REJECTED cos=%.3f geom=%.3f frames=%u -> passcode fallback",
                 res.best_cosine, res.best_geom_dist, _fsm.frames_seen);
        [self _teardownSessionLocked:"rejected-limit"];
        dispatch_async(dispatch_get_main_queue(), ^{
            sb_trigger_biometric_fail_feedback();
        });
    }
}

@end

static void
sb_notify_keybag_refresh(void)
{
    Class kbCls = objc_getClass("SBFMobileKeyBag");
    if (kbCls == Nil) return;
    SEL sharedSel = sel_registerName("sharedInstance");
    if (![kbCls respondsToSelector:sharedSel]) return;
    id kb = ((id (*)(Class, SEL))objc_msgSend)(kbCls, sharedSel);
    if (kb == nil) return;
    SEL stateSel = sel_registerName("extendedState");
    if ([kb respondsToSelector:stateSel]) {
        (void)((id (*)(id, SEL))objc_msgSend)(kb, stateSel);
    }
}

static void
sb_trigger_unlock_ui(void)
{
    Class mgrCls = objc_getClass("SBLockScreenManager");
    if (mgrCls == Nil) return;
    id mgr = [mgrCls respondsToSelector:sel_registerName("sharedInstanceIfExists")]
        ? ((id (*)(Class, SEL))objc_msgSend)(mgrCls, sel_registerName("sharedInstanceIfExists"))
        : nil;
    if (mgr == nil) return;
    SEL isLockedSel = sel_registerName("isUILocked");
    if ([mgr respondsToSelector:isLockedSel] &&
        !((BOOL (*)(id, SEL))objc_msgSend)(mgr, isLockedSel)) {
        return;
    }
    SEL unlockSel = sel_registerName("unlockUIFromSource:withOptions:");
    if ([mgr respondsToSelector:unlockSel]) {
        NSDictionary *opts = @{@"SBUIUnlockOptionsBypassPasscode": @YES};
        (void)((BOOL (*)(id, SEL, long, id))objc_msgSend)(mgr, unlockSel, 24L, opts);
    }
}

static void
sb_trigger_biometric_fail_feedback(void)
{
    UINotificationFeedbackGenerator *gen = [[UINotificationFeedbackGenerator alloc] init];
    [gen notificationOccurred:UINotificationFeedbackTypeError];
}

/* --- SpringBoard ObjC Method Hooks --- */
static void (*g_orig_sb_wipe)(id, SEL, id) = NULL;
static void (*g_orig_sb_note_pc_began)(id, SEL) = NULL;
static BOOL (*g_orig_sb_unlock_ui)(id, SEL, long, id) = NULL;
static void (*g_orig_bio_screen_on)(id, SEL) = NULL;
static void (*g_orig_bio_screen_will_off)(id, SEL) = NULL;
static void (*g_orig_bio_screen_did_off)(id, SEL) = NULL;
static void (*g_orig_bio_set_auth)(id, SEL, BOOL) = NULL;

static void
hook_sb_device_wipe_noop(id self, SEL _cmd, id model)
{
    (void)self; (void)_cmd; (void)model;
    /* Safety Iron Law: NEVER trigger device wipe! */
    auth_log("sb: blocked deviceLockModelRequestsDeviceWipe (safety invariant)");
}

static void
hook_sb_note_pc_began(id self, SEL _cmd)
{
    [[HakiosSBFaceScanner sharedScanner] forceStopImmediate:"passcode-entry-began"];
    if (g_orig_sb_note_pc_began != NULL) {
        g_orig_sb_note_pc_began(self, _cmd);
    }
}

static BOOL
hook_sb_unlock_ui(id self, SEL _cmd, long source, id options)
{
    /* Block inject_sb.c's 10s automatic boot unlock(source=24, options=NULL) ONLY when
     * a passcode is actively set & device is locked so user sees clean Lock Screen. */
    if (source == 24L && options == nil) {
        const struct hakios_auth_paths *p = hakios_auth_default_paths();
        if (hakios_passcode_is_set(p) &&
            hakios_auth_get_mkb_lock_state(p, hakios_auth_monotonic_ms(), NULL) == HAKIOS_MKB_STATE_LOCKED) {
            return NO;
        }
    }
    if (g_orig_sb_unlock_ui != NULL) {
        return g_orig_sb_unlock_ui(self, _cmd, source, options);
    }
    return NO;
}

static BOOL
hook_bio_has_pearl_support(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_auth_faceid_escaped(hakios_auth_default_paths()) ? NO : YES;
}

static BOOL
hook_bio_has_enrolled(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_faceid_is_enrolled(hakios_auth_default_paths()) ? YES : NO;
}

static BOOL
hook_bio_cap_enabled(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    return (hakios_faceid_is_enrolled(p) && hakios_faceid_is_unlock_enabled(p)) ? YES : NO;
}

static unsigned long long
hook_bio_lockout_zero(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return 0ULL;
}

static void
hook_bio_screen_on(id self, SEL _cmd)
{
    __atomic_store_n(&g_sb_screen_on, 1, __ATOMIC_RELEASE);
    if (g_orig_bio_screen_on != NULL) {
        g_orig_bio_screen_on(self, _cmd);
    }
    [[HakiosSBFaceScanner sharedScanner] tryStartScan];
}

static void
hook_bio_screen_will_off(id self, SEL _cmd)
{
    __atomic_store_n(&g_sb_screen_on, 0, __ATOMIC_RELEASE);
    [[HakiosSBFaceScanner sharedScanner] forceStopImmediate:"screen-will-turn-off"];
    if (g_orig_bio_screen_will_off != NULL) {
        g_orig_bio_screen_will_off(self, _cmd);
    }
}

static void
hook_bio_screen_did_off(id self, SEL _cmd)
{
    __atomic_store_n(&g_sb_screen_on, 0, __ATOMIC_RELEASE);
    [[HakiosSBFaceScanner sharedScanner] forceStopImmediate:"screen-did-turn-off"];
    if (g_orig_bio_screen_did_off != NULL) {
        g_orig_bio_screen_did_off(self, _cmd);
    }
}

static void
hook_bio_set_auth(id self, SEL _cmd, BOOL authed)
{
    if (authed) {
        [[HakiosSBFaceScanner sharedScanner] forceStopImmediate:"authenticated"];
    }
    if (g_orig_bio_set_auth != NULL) {
        g_orig_bio_set_auth(self, _cmd, authed);
    }
}

static void
arm_springboard_mc_late(void)
{
    if (__atomic_load_n(&g_sb_mc_armed, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(false, true, false, false);
    if (s.mc_conn_hooks > 0 || s.mc_mgr_hooks > 0) {
        __atomic_store_n(&g_sb_mc_armed, 1, __ATOMIC_RELEASE);
        auth_log("sb: late-armed mc=%d/%d", s.mc_conn_hooks, s.mc_mgr_hooks);
    }
}

static void
arm_springboard_ui_hooks(void)
{
    if (__atomic_exchange_n(&g_sb_hooks_armed, 1, __ATOMIC_SEQ_CST) != 0) {
        return;
    }
    /* On main queue after ctor: allow_dlopen=true for ManagedConfiguration so SpringBoard
     * immediately hooks MCProfileConnection + MCPasscodeManager (mc=9/8) without slowing ctor. */
    struct hakios_auth_mkb_mc_stats s = hakios_auth_arm_mkb_and_mc(true, true, false, true);
    if (s.mc_conn_hooks > 0 || s.mc_mgr_hooks > 0) {
        __atomic_store_n(&g_sb_mc_armed, 1, __ATOMIC_RELEASE);
    }

    Class authCls = objc_getClass("SBFUserAuthenticationController");
    if (authCls != Nil) {
        Method mw = class_getInstanceMethod(authCls, sel_registerName("deviceLockModelRequestsDeviceWipe:"));
        if (mw != NULL) {
            g_orig_sb_wipe = (void (*)(id, SEL, id))method_setImplementation(mw, (IMP)hook_sb_device_wipe_noop);
        }
        Method mb = class_getInstanceMethod(authCls, sel_registerName("notePasscodeEntryBegan"));
        if (mb != NULL) {
            g_orig_sb_note_pc_began = (void (*)(id, SEL))method_setImplementation(mb, (IMP)hook_sb_note_pc_began);
        }
    }

    Class lsmCls = objc_getClass("SBLockScreenManager");
    if (lsmCls != Nil) {
        Method mu = class_getInstanceMethod(lsmCls, sel_registerName("unlockUIFromSource:withOptions:"));
        if (mu != NULL) {
            g_orig_sb_unlock_ui = (BOOL (*)(id, SEL, long, id))method_setImplementation(mu, (IMP)hook_sb_unlock_ui);
        }
    }

    Class bioCls = objc_getClass("SBUIBiometricResource");
    if (bioCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("hasPearlSupport"))))
            method_setImplementation(m, (IMP)hook_bio_has_pearl_support);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("hasEnrolledIdentities"))))
            method_setImplementation(m, (IMP)hook_bio_has_enrolled);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("hasBiometricAuthenticationCapabilityEnabled"))))
            method_setImplementation(m, (IMP)hook_bio_cap_enabled);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("biometricLockoutState"))))
            method_setImplementation(m, (IMP)hook_bio_lockout_zero);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("noteScreenWillTurnOn"))))
            g_orig_bio_screen_on = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_bio_screen_on);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("noteScreenWillTurnOff"))))
            g_orig_bio_screen_will_off = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_bio_screen_will_off);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("noteScreenDidTurnOff"))))
            g_orig_bio_screen_did_off = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_bio_screen_did_off);
        if ((m = class_getInstanceMethod(bioCls, sel_registerName("_setAuthenticated:"))))
            g_orig_bio_set_auth = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)hook_bio_set_auth);
    }

    Class bkiCls = objc_getClass("_SBUIBiometricKitInterface");
    if (bkiCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(bkiCls, sel_registerName("isPearlIDCapable"))))
            method_setImplementation(m, (IMP)hook_bio_has_pearl_support);
        if ((m = class_getInstanceMethod(bkiCls, sel_registerName("hasEnrolledIdentities"))))
            method_setImplementation(m, (IMP)hook_bio_has_enrolled);
        if ((m = class_getInstanceMethod(bkiCls, sel_registerName("lockoutState"))))
            method_setImplementation(m, (IMP)hook_bio_lockout_zero);
    }

    /* Subscribe to cross-process auth changes from Preferences / probe */
    int tok = NOTIFY_TOKEN_INVALID;
    notify_register_dispatch(HAKIOS_AUTH_NOTIFY_CHANGED, &tok, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        sb_notify_keybag_refresh();
    });

    auth_log("sb: armed mkb=%d mc=%d/%d bio=%d",
             s.mkb_hooks, s.mc_conn_hooks, s.mc_mgr_hooks, (bioCls != Nil) ? 1 : 0);
}

/* ========================================================================= */
/* 3. Preferences: Native "Face ID & Passcode" + Live Circular Enrollment UI */
/* ========================================================================= */

@interface HakiosVirtualBKIdentity : NSObject
@property (nonatomic, strong) NSUUID *uuid;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, assign) int type;
@property (nonatomic, assign) uint32_t userID;
@end

@implementation HakiosVirtualBKIdentity
@end

@interface HakiosVirtualPearlDevice : NSObject
@end

@implementation HakiosVirtualPearlDevice
- (NSArray *)identitiesForUser:(uint32_t)user error:(NSError **)err
{
    (void)user;
    if (err) *err = nil;
    struct hakios_faceid_vault v;
    if (!hakios_faceid_vault_load(hakios_auth_default_paths(), &v)) {
        return @[];
    }
    HakiosVirtualBKIdentity *ident = [[HakiosVirtualBKIdentity alloc] init];
    ident.uuid = [[NSUUID alloc] initWithUUIDBytes:v.uuid];
    ident.name = @"Face ID (OV32C 2D)";
    ident.type = 2;
    ident.userID = 501u;
    hakios_secure_zero(&v, sizeof(v));
    return @[ident];
}
- (NSArray *)identitiesWithError:(NSError **)err { return [self identitiesForUser:501u error:err]; }
- (NSNumber *)maxIdentityCountWithError:(NSError **)err { if (err) *err = nil; return @(1); }
- (NSNumber *)freeIdentityCountForUser:(uint32_t)user error:(NSError **)err
{
    (void)user;
    if (err) *err = nil;
    return hakios_faceid_is_enrolled(hakios_auth_default_paths()) ? @(0) : @(1);
}
- (BOOL)removeAllIdentitiesForUser:(uint32_t)user error:(NSError **)err
{
    (void)user;
    if (err) *err = nil;
    bool ok = hakios_faceid_clear(hakios_auth_default_paths());
    hakios_auth_broadcast_state(hakios_passcode_is_set(hakios_auth_default_paths()), false, false);
    return ok ? YES : NO;
}
- (id)protectedConfigurationForUser:(uint32_t)user error:(NSError **)err
{
    (void)user;
    if (err) *err = nil;
    return nil;
}
- (void)setProtectedConfiguration:(id)cfg
                          forUser:(uint32_t)user
                    credentialSet:(id)cred
                            reply:(void (^)(BOOL, NSError *))reply
{
    (void)cfg; (void)user; (void)cred;
    if (reply) reply(YES, nil);
}
@end

@interface HakiosFaceIDEnrollViewController : UIViewController <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, copy) void (^onCompleted)(BOOL enrolled);
@end

@implementation HakiosFaceIDEnrollViewController {
    dispatch_queue_t _camQueue;
    AVCaptureSession *_session;
    AVCaptureVideoPreviewLayer *_previewLayer;
    CAShapeLayer *_ringLayer;
    UILabel *_titleLabel;
    UILabel *_statusLabel;
    UILabel *_disclosureLabel;
    UIButton *_cancelBtn;
    struct hakios_faceid_vault _buildingVault;
    uint64_t _lastSampleMs;
    BOOL _finished;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor blackColor];
    _camQueue = dispatch_queue_create("com.hakios.r959.faceid.enroll.cam", DISPATCH_QUEUE_SERIAL);
    memset(&_buildingVault, 0, sizeof(_buildingVault));
    _buildingVault.unlock_enabled = 1u;
    _lastSampleMs = 0ULL;
    _finished = NO;

    CGFloat w = self.view.bounds.size.width;
    CGFloat ringSize = 240.0;
    CGRect circleRect = CGRectMake((w - ringSize) * 0.5, 140.0, ringSize, ringSize);

    _titleLabel = [[UILabel alloc] initWithFrame:CGRectMake(24.0, 64.0, w - 48.0, 36.0)];
    _titleLabel.text = @"设置面容 ID";
    _titleLabel.textColor = [UIColor whiteColor];
    _titleLabel.font = [UIFont systemFontOfSize:28.0 weight:UIFontWeightBold];
    _titleLabel.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:_titleLabel];

    UIView *previewHost = [[UIView alloc] initWithFrame:circleRect];
    previewHost.backgroundColor = [UIColor colorWithWhite:0.12 alpha:1.0];
    previewHost.layer.cornerRadius = ringSize * 0.5;
    previewHost.clipsToBounds = YES;
    [self.view addSubview:previewHost];

    _previewLayer = [[AVCaptureVideoPreviewLayer alloc] init];
    _previewLayer.frame = previewHost.bounds;
    _previewLayer.videoGravity = AVLayerVideoGravityResizeAspectFill;
    [previewHost.layer addSublayer:_previewLayer];

    UIBezierPath *ringPath = [UIBezierPath bezierPathWithArcCenter:CGPointMake(CGRectGetMidX(circleRect), CGRectGetMidY(circleRect))
                                                            radius:(ringSize * 0.5 + 10.0)
                                                        startAngle:(CGFloat)(-M_PI_2)
                                                          endAngle:(CGFloat)(3.0 * M_PI_2)
                                                         clockwise:YES];
    CAShapeLayer *bgRing = [CAShapeLayer layer];
    bgRing.path = ringPath.CGPath;
    bgRing.strokeColor = [UIColor colorWithWhite:0.25 alpha:1.0].CGColor;
    bgRing.fillColor = [UIColor clearColor].CGColor;
    bgRing.lineWidth = 6.0;
    [self.view.layer addSublayer:bgRing];

    _ringLayer = [CAShapeLayer layer];
    _ringLayer.path = ringPath.CGPath;
    _ringLayer.strokeColor = [UIColor systemGreenColor].CGColor;
    _ringLayer.fillColor = [UIColor clearColor].CGColor;
    _ringLayer.lineWidth = 6.0;
    _ringLayer.lineCap = kCALineCapRound;
    _ringLayer.strokeEnd = 0.0;
    [self.view.layer addSublayer:_ringLayer];

    _statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(24.0, CGRectGetMaxY(circleRect) + 34.0, w - 48.0, 54.0)];
    _statusLabel.text = @"请正视前置摄像头，正在启动相机...";
    _statusLabel.textColor = [UIColor whiteColor];
    _statusLabel.font = [UIFont systemFontOfSize:17.0 weight:UIFontWeightMedium];
    _statusLabel.textAlignment = NSTextAlignmentCenter;
    _statusLabel.numberOfLines = 2;
    [self.view addSubview:_statusLabel];

    _disclosureLabel = [[UILabel alloc] initWithFrame:CGRectMake(28.0, CGRectGetMaxY(_statusLabel.frame) + 12.0, w - 56.0, 48.0)];
    _disclosureLabel.text = @"基于小米 13 前置 RGB 摄像头的 2D 视觉人脸识别（非苹果 TrueDepth 3D 红外硬件）";
    _disclosureLabel.textColor = [UIColor colorWithWhite:0.65 alpha:1.0];
    _disclosureLabel.font = [UIFont systemFontOfSize:12.5];
    _disclosureLabel.textAlignment = NSTextAlignmentCenter;
    _disclosureLabel.numberOfLines = 3;
    [self.view addSubview:_disclosureLabel];

    _cancelBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    _cancelBtn.frame = CGRectMake((w - 160.0) * 0.5, self.view.bounds.size.height - 96.0, 160.0, 44.0);
    [_cancelBtn setTitle:@"取消" forState:UIControlStateNormal];
    [_cancelBtn setTitleColor:[UIColor systemBlueColor] forState:UIControlStateNormal];
    _cancelBtn.titleLabel.font = [UIFont systemFontOfSize:18.0 weight:UIFontWeightMedium];
    [_cancelBtn addTarget:self action:@selector(_cancelTapped) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:_cancelBtn];
}

- (void)viewDidAppear:(BOOL)animated
{
    [super viewDidAppear:animated];
    [self _startCamera];
}

- (void)viewWillDisappear:(BOOL)animated
{
    [super viewWillDisappear:animated];
    [self _stopCamera];
}

- (void)_cancelTapped
{
    [self _stopCamera];
    void (^cb)(BOOL) = self.onCompleted;
    self.onCompleted = nil;
    [self dismissViewControllerAnimated:YES completion:^{
        if (cb) cb(NO);
    }];
}

- (void)_startCamera
{
    dispatch_async(_camQueue, ^{
        if (self->_session != nil || self->_finished) {
            return;
        }
        AVCaptureDevice *dev = find_front_camera_device();
        if (dev == nil) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_statusLabel.text = @"前置摄像头暂不可用，请稍后重试";
            });
            return;
        }
        NSError *err = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
        if (input == nil) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_statusLabel.text = @"无法打开前置摄像头";
            });
            return;
        }
        AVCaptureSession *session = [[AVCaptureSession alloc] init];
        if ([session canSetSessionPreset:AVCaptureSessionPreset640x480]) {
            session.sessionPreset = AVCaptureSessionPreset640x480;
        }
        if ([session canAddInput:input]) [session addInput:input];

        AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
        output.alwaysDiscardsLateVideoFrames = YES;
        output.videoSettings = @{
            (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        };
        [output setSampleBufferDelegate:self queue:self->_camQueue];
        if ([session canAddOutput:output]) {
            [session addOutput:output];
            configure_front_video_connection(output);
        }

        self->_session = session;
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_previewLayer.session = session;
            self->_statusLabel.text = @"请将面部置于圆框内，缓慢微调角度";
        });
        [session startRunning];
    });
}

- (void)_stopCamera
{
    dispatch_async(_camQueue, ^{
        if (self->_session != nil) {
            AVCaptureSession *s = self->_session;
            self->_session = nil;
            if (s.isRunning) [s stopRunning];
            for (AVCaptureInput *inp in [s.inputs copy]) [s removeInput:inp];
            for (AVCaptureOutput *out in [s.outputs copy]) [s removeOutput:out];
        }
    });
}

- (void)captureOutput:(AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection *)connection
{
    (void)output; (void)connection;
    if (_finished || _session == nil) {
        return;
    }
    uint64_t now = hakios_auth_monotonic_ms();
    if (_lastSampleMs != 0ULL && (now - _lastSampleMs) < 350ULL) {
        return;
    }
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (pb == NULL) {
        return;
    }

    struct hakios_face_template tpl;
    struct hakios_face_quality q;
    bool face_found = false;
    bool ok = extract_face_template_from_pixel_buffer(pb, &tpl, &q, &face_found);

    if (!face_found) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_statusLabel.text = @"未检测到人脸，请正视前置摄像头";
        });
        return;
    }
    if (!ok) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_statusLabel.text = @"光线不足或镜头模糊/遮挡，请调整光线";
        });
        return;
    }

    _lastSampleMs = now;
    const uint32_t kTargetSamples = 5u;
    if (_buildingVault.template_count < kTargetSamples) {
        _buildingVault.templates[_buildingVault.template_count] = tpl;
        _buildingVault.template_count += 1u;
        uint32_t cur = _buildingVault.template_count;
        CGFloat frac = (CGFloat)cur / (CGFloat)kTargetSamples;
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_ringLayer.strokeEnd = frac;
            self->_statusLabel.text = [NSString stringWithFormat:@"正在录入面部特征 (%u/%u)...", cur, kTargetSamples];
        });
    }

    if (_buildingVault.template_count >= kTargetSamples) {
        _finished = YES;
        [self _stopCamera];
        const struct hakios_auth_paths *p = hakios_auth_default_paths();
        bool saved = hakios_faceid_vault_save(p, &_buildingVault);
        hakios_secure_zero(&_buildingVault, sizeof(_buildingVault));
        bool pc_set = hakios_passcode_is_set(p);
        if (saved) {
            hakios_auth_broadcast_state(pc_set, false, false);
        }
        NSString *doneMsg = !saved ? @"保存面容模板失败"
                          : (pc_set ? @"面容 ID 已设置完成"
                                    : @"面容 ID 已录入（打开锁屏密码后可用于解锁）");
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_ringLayer.strokeEnd = 1.0;
            self->_statusLabel.text = doneMsg;
            UINotificationFeedbackGenerator *gen = [[UINotificationFeedbackGenerator alloc] init];
            [gen notificationOccurred:saved ? UINotificationFeedbackTypeSuccess : UINotificationFeedbackTypeError];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 700 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                void (^cb)(BOOL) = self.onCompleted;
                self.onCompleted = nil;
                [self dismissViewControllerAnimated:YES completion:^{
                    if (cb) cb(saved ? YES : NO);
                }];
            });
        });
    }
}

@end

/* --- Preferences ObjC & C Hooks --- */
static volatile int g_prefs_hooks_armed = 0;
static id (*g_orig_pc_specifiers)(id, SEL) = NULL;
static void (*g_orig_pin_set_pane)(id, SEL, id) = NULL;

static void present_faceid_enroll_from_controller(id vc);

static void
reload_specifier_safely(id ctrl, id spec)
{
    if (ctrl == nil) {
        return;
    }
    SEL relOne = sel_registerName("reloadSpecifier:animated:");
    if (spec != nil && [ctrl respondsToSelector:relOne]) {
        ((void (*)(id, SEL, id, BOOL))objc_msgSend)(ctrl, relOne, spec, YES);
        return;
    }
    SEL relAll = sel_registerName("reloadSpecifiers");
    if ([ctrl respondsToSelector:relAll]) {
        ((void (*)(id, SEL))objc_msgSend)(ctrl, relAll);
    }
}

/* BUG 2 fix: Bypass PSKeychainSyncManager CDP/iCloud/securityd old-passcode hijack
 * invoked inside -[DevicePINController setPIN:completion:] right after changePasscodeFrom:to:. */
static void
hook_keychain_sync_prompt_passcode_change(id self, SEL _cmd, id new_pc, id over_vc,
                                          void (^completion)(BOOL, NSError *))
{
    (void)self; (void)_cmd; (void)new_pc; (void)over_vc;
    auth_log("prefs: bypassed PSKeychainSyncManager passcode-change prompt");
    if (completion != nil) {
        completion(YES, nil);
    }
}

/* BUG 1 fix: PSUIPearlAttentionGroupController switches must NEVER pop DevicePINController(mode=3)
 * ("Enter Passcode" / bogus default passcode) or touch missing IR attention hardware. */
static id
hook_attention_get_no(id self, SEL _cmd, id spec)
{
    (void)self; (void)_cmd; (void)spec;
    return @NO;
}

static void
hook_attention_set_noop(id self, SEL _cmd, id val, id spec)
{
    (void)_cmd; (void)val;
    SEL listSel = sel_registerName("listController");
    id lc = [self respondsToSelector:listSel]
        ? ((id (*)(id, SEL))objc_msgSend)(self, listSel)
        : nil;
    reload_specifier_safely(lc, spec);
}

/* Safe no-op for non-unlock biometric switches (App Store / AutoFill / Apple Pay) so they
 * never invoke broken Apple LAContext / BiometricKit / PIN modal flows. */
static void
hook_bio_other_switch_noop(id self, SEL _cmd, id val, id spec)
{
    (void)_cmd; (void)val;
    reload_specifier_safely(self, spec);
}

static void
hook_bio_add_enroll_or_pc(id self, SEL _cmd, void (^completion)(BOOL))
{
    (void)_cmd;
    if (completion != nil) {
        completion(NO);
    }
    present_faceid_enroll_from_controller(self);
}

/* PSUIPasscodeLockController: direct togglePasscode / AppleID bypass / KeychainAlert bypass */
static void
hook_pc_toggle_passcode(id self, SEL _cmd, id spec)
{
    (void)_cmd;
    if (spec == nil) {
        return;
    }
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    BOOL pc_set = hakios_passcode_is_set(p) ? YES : NO;
    /* Explicitly synchronize mode: 0 = Set (打开密码), 1 = Remove (关闭密码).
     * Bypasses stale mode=1 plist value, _showDeleteSavedFingerprintsAlert when Face ID
     * was enrolled before passcode, and Find My / Apple Pay / Apple ID cloud checks. */
    SEL setPropSel = sel_registerName("setProperty:forKey:");
    if ([spec respondsToSelector:setPropSel]) {
        ((void (*)(id, SEL, id, id))objc_msgSend)(spec, setPropSel, @(pc_set ? 1 : 0), @"mode");
    }
    auth_log("prefs: togglePasscode pc_set=%d -> showPINSheet(mode=%d)",
             pc_set ? 1 : 0, pc_set ? 1 : 0);
    SEL showSel = sel_registerName("showPINSheet:");
    if ([self respondsToSelector:showSel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(self, showSel, spec);
    }
}

static void
hook_pc_present_appleid_auth(id self, SEL _cmd)
{
    (void)_cmd;
    auth_log("prefs: bypassed presentAppleIDAuthenticationController -> PASSCODE_OFF");
    SEL specForId = sel_registerName("specifierForID:");
    SEL showSel = sel_registerName("showPINSheet:");
    if ([self respondsToSelector:specForId] && [self respondsToSelector:showSel]) {
        id spec = ((id (*)(id, SEL, id))objc_msgSend)(self, specForId, @"PASSCODE_OFF");
        if (spec != nil) {
            ((void (*)(id, SEL, id))objc_msgSend)(self, showSel, spec);
        }
    }
}

static void
hook_pc_show_keychain_alert_noop(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
}

/* DevicePINController safety net & observability (ZERO plaintext logging!) */
static void
hook_pin_set_pane(id self, SEL _cmd, id pane)
{
    if (g_orig_pin_set_pane != NULL) {
        g_orig_pin_set_pane(self, _cmd, pane);
    }
    int mode = -1;
    SEL modeSel = sel_registerName("mode");
    if ([self respondsToSelector:modeSel]) {
        mode = ((int (*)(id, SEL))objc_msgSend)(self, modeSel);
    }
    bool pc_set = hakios_passcode_is_set(hakios_auth_default_paths());
    auth_log("prefs: DevicePINController setPane mode=%d pc_set=%d cls=%s",
             mode, pc_set ? 1 : 0, object_getClassName(self));
}

static BOOL
hook_pin_validate(id self, SEL _cmd, id pin)
{
    (void)self; (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (!hakios_passcode_is_set(p)) {
        auth_log("prefs: DevicePINController validatePIN while pc_set=0 -> YES");
        return YES;
    }
    if (![pin isKindOfClass:[NSString class]]) {
        return NO;
    }
    const char *utf8 = [(NSString *)pin UTF8String];
    if (utf8 == NULL || utf8[0] == '\0') {
        return NO;
    }
    int rc = hakios_passcode_verify(p, utf8, strlen(utf8));
    auth_log("prefs: DevicePINController validatePIN rc=%d", rc);
    return (rc == HAKIOS_MKB_SUCCESS) ? YES : NO;
}

static void
hook_pin_set_pin_compat(id self, SEL _cmd, id pin)
{
    (void)_cmd;
    /* Apple's -[DevicePINController setPIN:] is a bare `ret` no-op, which breaks
     * subclasses (PSPearlPINController / PSBiometricPINController) on Change/Remove. */
    SEL asyncSel = sel_registerName("setPIN:completion:");
    if ([self respondsToSelector:asyncSel]) {
        void (^noop)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
            (void)ok; (void)err;
        };
        ((void (*)(id, SEL, id, id))objc_msgSend)(self, asyncSel, pin, noop);
    }
}

static HakiosVirtualPearlDevice *
shared_virtual_pearl_device(void)
{
    static HakiosVirtualPearlDevice *s_dev = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ s_dev = [[HakiosVirtualPearlDevice alloc] init]; });
    return s_dev;
}

static BOOL
hook_ps_is_pearl_available(void)
{
    return hakios_auth_faceid_escaped(hakios_auth_default_paths()) ? NO : YES;
}

static BOOL
hook_ps_is_pearl_interlocked(void)
{
    return NO;
}

static BOOL
hook_prefs_should_show_faceid(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_auth_faceid_escaped(hakios_auth_default_paths()) ? NO : YES;
}

static BOOL
hook_bio_editing_allowed(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_auth_faceid_escaped(hakios_auth_default_paths()) ? NO : YES;
}

static BOOL
hook_return_no_obj(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return NO;
}

static id
hook_pkbio_pearl_device(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_auth_faceid_escaped(hakios_auth_default_paths()) ? nil : shared_virtual_pearl_device();
}

static id
hook_pkbio_device_for_type(id self, SEL _cmd, long dtype)
{
    (void)self; (void)_cmd;
    if (dtype == 2L && !hakios_auth_faceid_escaped(hakios_auth_default_paths())) {
        return shared_virtual_pearl_device();
    }
    return nil;
}

static id
hook_bk_device_with_desc(id self, SEL _cmd, id desc, NSError **out_err)
{
    (void)self; (void)_cmd;
    if (hakios_auth_faceid_escaped(hakios_auth_default_paths())) {
        return nil;
    }
    long dtype = 0;
    if (desc != nil && [desc respondsToSelector:sel_registerName("type")]) {
        dtype = ((long (*)(id, SEL))objc_msgSend)(desc, sel_registerName("type"));
    }
    if (dtype == 2L) {
        if (out_err != NULL) *out_err = nil;
        return shared_virtual_pearl_device();
    }
    return nil;
}

static id
hook_bk_identities_for_type(id self, SEL _cmd, int idType)
{
    (void)self; (void)_cmd;
    if (idType != 2 || hakios_auth_faceid_escaped(hakios_auth_default_paths())) {
        return @[];
    }
    HakiosVirtualPearlDevice *dev = [[HakiosVirtualPearlDevice alloc] init];
    return [dev identitiesForUser:501u error:NULL];
}

static long
hook_bk_max_identities_for_type(id self, SEL _cmd, int idType)
{
    (void)self; (void)_cmd;
    if (idType == 2 && !hakios_auth_faceid_escaped(hakios_auth_default_paths())) {
        return 1L;
    }
    return 0L;
}

static int
hook_bk_remove_identity(id self, SEL _cmd, id ident)
{
    (void)self; (void)_cmd; (void)ident;
    (void)hakios_faceid_clear(hakios_auth_default_paths());
    hakios_auth_broadcast_state(hakios_passcode_is_set(hakios_auth_default_paths()), false, false);
    return 0;
}

static BOOL
hook_pearl_is_enrolled(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_faceid_is_enrolled(hakios_auth_default_paths()) ? YES : NO;
}

static BOOL
hook_pearl_is_enroll_avail(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    return (!hakios_auth_faceid_escaped(p) && !hakios_faceid_is_enrolled(p)) ? YES : NO;
}

static id
hook_bio_is_unlock_enabled(id self, SEL _cmd, id spec)
{
    (void)self; (void)_cmd; (void)spec;
    return @(hakios_faceid_is_unlock_enabled(hakios_auth_default_paths()));
}

static BOOL
hook_bio_is_phone_unlock_enabled(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return hakios_faceid_is_unlock_enabled(hakios_auth_default_paths()) ? YES : NO;
}

static void
hook_pearl_set_unlock_enabled(id self, SEL _cmd, id val, id spec)
{
    (void)_cmd;
    BOOL en = [val respondsToSelector:@selector(boolValue)] ? [val boolValue] : NO;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (en && !hakios_faceid_is_enrolled(p)) {
        /* If user toggles iPhone Unlock ON before enrolling, open our 2D Face ID enrollment UI */
        reload_specifier_safely(self, spec);
        present_faceid_enroll_from_controller(self);
        return;
    }
    (void)hakios_faceid_set_unlock_enabled(p, en ? true : false);
    hakios_auth_broadcast_state(hakios_passcode_is_set(p), false, false);
}

static void
hook_pearl_delete_all(id self, SEL _cmd)
{
    (void)_cmd;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    (void)hakios_faceid_clear(p);
    hakios_auth_broadcast_state(hakios_passcode_is_set(p), false, false);
    if ([self respondsToSelector:sel_registerName("reloadSpecifiers")]) {
        ((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("reloadSpecifiers"));
    }
}

static void
hook_pearl_delete_check_spec(id self, SEL _cmd, id spec)
{
    (void)_cmd; (void)spec;
    auth_log("prefs: resetFaceID tapped -> clearing templates");
    hook_pearl_delete_all(self, _cmd);
}

static void
present_faceid_enroll_from_controller(id vc)
{
    if (![vc isKindOfClass:[UIViewController class]]) {
        return;
    }
    UIViewController *host = (UIViewController *)vc;
    /* Allow Face ID enrollment in BOTH passcode-unset and passcode-set states. */
    auth_log("prefs: presenting HakiosFaceIDEnrollViewController (pc_set=%d)",
             hakios_passcode_is_set(hakios_auth_default_paths()) ? 1 : 0);
    HakiosFaceIDEnrollViewController *enrollVC = [[HakiosFaceIDEnrollViewController alloc] init];
    enrollVC.modalPresentationStyle = UIModalPresentationFullScreen;
    __weak UIViewController *weakHost = host;
    enrollVC.onCompleted = ^(BOOL enrolled) {
        (void)enrolled;
        UIViewController *strongHost = weakHost;
        if (strongHost != nil && [strongHost respondsToSelector:sel_registerName("reloadSpecifiers")]) {
            ((void (*)(id, SEL))objc_msgSend)(strongHost, sel_registerName("reloadSpecifiers"));
        }
    };
    [host presentViewController:enrollVC animated:YES completion:nil];
}

static void
hook_pearl_enroll_spec(id self, SEL _cmd, id spec)
{
    (void)_cmd; (void)spec;
    present_faceid_enroll_from_controller(self);
}

static void
hook_pearl_enroll_noarg(id self, SEL _cmd)
{
    (void)_cmd;
    present_faceid_enroll_from_controller(self);
}

/* Anti-wipe lock inside PSUIPasscodeLockController */
static id
hook_pc_wipe_enabled_no(id self, SEL _cmd, id spec)
{
    (void)self; (void)_cmd; (void)spec;
    return @NO;
}

static void
hook_pc_set_wipe_noop(id self, SEL _cmd, id val, id spec)
{
    (void)self; (void)_cmd; (void)val; (void)spec;
    auth_log("prefs: blocked setWipeEnabled (safety invariant)");
}

/* Fallback Face ID button inside plain PSUIPasscodeLockController (double insurance) */
static void
hook_pc_fallback_enroll(id self, SEL _cmd, id spec)
{
    (void)_cmd; (void)spec;
    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    if (hakios_faceid_is_enrolled(p)) {
        (void)hakios_faceid_clear(p);
        hakios_auth_broadcast_state(hakios_passcode_is_set(p), false, false);
        if ([self respondsToSelector:sel_registerName("reloadSpecifiers")]) {
            ((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("reloadSpecifiers"));
        }
        return;
    }
    present_faceid_enroll_from_controller(self);
}

static id
hook_pc_specifiers_fallback(id self, SEL _cmd)
{
    id specs = (g_orig_pc_specifiers != NULL) ? g_orig_pc_specifiers(self, _cmd) : nil;
    if (![specs isKindOfClass:[NSArray class]] ||
        hakios_auth_faceid_escaped(hakios_auth_default_paths())) {
        return specs;
    }
    /* Do NOT duplicate on PSUIPearlPasscodeController subclass (it already has native Face ID rows) */
    Class pearlCls = objc_getClass("PSUIPearlPasscodeController");
    if (pearlCls != Nil && [self isKindOfClass:pearlCls]) {
        return specs;
    }
    Class specCls = objc_getClass("PSSpecifier");
    if (specCls == Nil) {
        return specs;
    }

    BOOL enrolled = hakios_faceid_is_enrolled(hakios_auth_default_paths()) ? YES : NO;
    NSString *title = enrolled ? @"重设面容 ID（2D 前置视觉）" : @"设置面容 ID（2D 前置视觉）";
    SEL idSel = sel_registerName("identifier");
    SEL setIdSel = sel_registerName("setIdentifier:");
    SEL setNameSel = sel_registerName("setName:");

    /* Deduplicate: if already inserted in cached _specifiers, just refresh its label */
    for (id item in (NSArray *)specs) {
        if ([item respondsToSelector:idSel]) {
            id ident = ((id (*)(id, SEL))objc_msgSend)(item, idSel);
            if ([ident isKindOfClass:[NSString class]] &&
                [(NSString *)ident isEqualToString:@"HAKIOS_FALLBACK_FACEID"]) {
                if ([item respondsToSelector:setNameSel]) {
                    ((void (*)(id, SEL, id))objc_msgSend)(item, setNameSel, title);
                }
                return specs;
            }
        }
    }

    SEL emptyGrpSel = sel_registerName("emptyGroupSpecifier");
    SEL btnSel = sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
    if (![specCls respondsToSelector:emptyGrpSel] || ![specCls respondsToSelector:btnSel]) {
        return specs;
    }

    id grp = ((id (*)(Class, SEL))objc_msgSend)(specCls, emptyGrpSel);
    /* PSButtonCell = 13 */
    id btn = ((id (*)(Class, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(
        specCls, btnSel, title, self, NULL, NULL, Nil, 13L, Nil);
    if (btn == nil) {
        return specs;
    }
    if ([btn respondsToSelector:setIdSel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(btn, setIdSel, @"HAKIOS_FALLBACK_FACEID");
    }
    SEL setBtnAct = sel_registerName("setButtonAction:");
    if ([btn respondsToSelector:setBtnAct]) {
        ((void (*)(id, SEL, SEL))objc_msgSend)(btn, setBtnAct, sel_registerName("hakiosFallbackFaceIDTapped:"));
    }

    /* Mutate cached _specifiers in-place when mutable so PSListController ivar stays consistent */
    if ([specs isKindOfClass:[NSMutableArray class]]) {
        NSMutableArray *marr = (NSMutableArray *)specs;
        if (grp != nil) {
            [marr insertObject:grp atIndex:0];
            [marr insertObject:btn atIndex:1];
        } else {
            [marr insertObject:btn atIndex:0];
        }
        return marr;
    }
    NSMutableArray *arr = [(NSArray *)specs mutableCopy];
    if (grp != nil) {
        [arr insertObject:grp atIndex:0];
        [arr insertObject:btn atIndex:1];
    } else {
        [arr insertObject:btn atIndex:0];
    }
    SEL setSpecsSel = sel_registerName("setSpecifiers:");
    if ([self respondsToSelector:setSpecsSel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(self, setSpecsSel, arr);
    }
    return arr;
}

static void
arm_preferences_ui_hooks(void)
{
    /* Idempotent & ZERO dlopen: safe to call synchronously in Preferences ctor BEFORE
     * PSUIPrefsListController builds root specifiers, and again on main queue / add_image. */
    (void)hakios_auth_arm_mkb_and_mc(true, true, false, false);
    int ps_avail = hakios_auth_redirect_c_symbol(
        "PSIsPearlAvailable", NULL, "Preferences", NULL,
        (const void *)&hook_ps_is_pearl_available, false);
    int ps_inter = hakios_auth_redirect_c_symbol(
        "PSIsPearlInterlocked", NULL, "Preferences", NULL,
        (const void *)&hook_ps_is_pearl_interlocked, false);

    Class rootCls = objc_getClass("PSUIPrefsListController");
    if (rootCls != Nil) {
        Method m = class_getInstanceMethod(rootCls, sel_registerName("shouldShowFaceID"));
        if (m != NULL && method_getImplementation(m) != (IMP)hook_prefs_should_show_faceid) {
            method_setImplementation(m, (IMP)hook_prefs_should_show_faceid);
        }
    }

    Class bkDevCls = objc_getClass("BKDevice");
    if (bkDevCls != Nil) {
        Method m = class_getClassMethod(bkDevCls, sel_registerName("deviceWithDescriptor:error:"));
        if (m != NULL && method_getImplementation(m) != (IMP)hook_bk_device_with_desc) {
            method_setImplementation(m, (IMP)hook_bk_device_with_desc);
        }
    }

    /* Hook PKBiometrics (Preferences.framework) — used directly by PSUIPearlPasscodeController! */
    Class pkBioCls = objc_getClass("PKBiometrics");
    if (pkBioCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("identitiesForIdentityType:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_identities_for_type)
            method_setImplementation(m, (IMP)hook_bk_identities_for_type);
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("maximumIdentityCountForIdentityType:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_max_identities_for_type)
            method_setImplementation(m, (IMP)hook_bk_max_identities_for_type);
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("removeIdentity:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_remove_identity)
            method_setImplementation(m, (IMP)hook_bk_remove_identity);
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("isPeriocularEnrollmentSupported"))) &&
            method_getImplementation(m) != (IMP)hook_return_no_obj)
            method_setImplementation(m, (IMP)hook_return_no_obj);
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("pearlDevice"))) &&
            method_getImplementation(m) != (IMP)hook_pkbio_pearl_device)
            method_setImplementation(m, (IMP)hook_pkbio_pearl_device);
        if ((m = class_getInstanceMethod(pkBioCls, sel_registerName("deviceForType:"))) &&
            method_getImplementation(m) != (IMP)hook_pkbio_device_for_type)
            method_setImplementation(m, (IMP)hook_pkbio_device_for_type);
    }

    Class bkCls = objc_getClass("BiometricKit");
    if (bkCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(bkCls, sel_registerName("identitiesForIdentityType:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_identities_for_type)
            method_setImplementation(m, (IMP)hook_bk_identities_for_type);
        if ((m = class_getInstanceMethod(bkCls, sel_registerName("maximumIdentityCountForIdentityType:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_max_identities_for_type)
            method_setImplementation(m, (IMP)hook_bk_max_identities_for_type);
        if ((m = class_getInstanceMethod(bkCls, sel_registerName("removeIdentity:"))) &&
            method_getImplementation(m) != (IMP)hook_bk_remove_identity)
            method_setImplementation(m, (IMP)hook_bk_remove_identity);
    }

    /* Hook PSKeychainSyncManager (Preferences.framework) — prevent post-changePasscode
     * CDP / iCloud Keychain / securityd old-passcode hijack or hang! */
    Class kcSyncCls = objc_getClass("PSKeychainSyncManager");
    if (kcSyncCls != Nil) {
        Method m = class_getInstanceMethod(
            kcSyncCls, sel_registerName("promptForDevicePasscodeChangeToPasscode:overController:completion:"));
        if (m != NULL && method_getImplementation(m) != (IMP)hook_keychain_sync_prompt_passcode_change) {
            method_setImplementation(m, (IMP)hook_keychain_sync_prompt_passcode_change);
        }
    }

    /* Hook DevicePINController (Preferences.framework) — safe validatePIN + subclass setPIN */
    Class pinCls = objc_getClass("DevicePINController");
    if (pinCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(pinCls, sel_registerName("setPane:"))) &&
            method_getImplementation(m) != (IMP)hook_pin_set_pane) {
            g_orig_pin_set_pane = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_pin_set_pane);
        }
        if ((m = class_getInstanceMethod(pinCls, sel_registerName("validatePIN:"))) &&
            method_getImplementation(m) != (IMP)hook_pin_validate) {
            method_setImplementation(m, (IMP)hook_pin_validate);
        }
        if ((m = class_getInstanceMethod(pinCls, sel_registerName("setPIN:"))) &&
            method_getImplementation(m) != (IMP)hook_pin_set_pin_compat) {
            method_setImplementation(m, (IMP)hook_pin_set_pin_compat);
        }
    }

    Class pcCls = objc_getClass("PSUIPasscodeLockController");
    if (pcCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("togglePasscode:"))) &&
            method_getImplementation(m) != (IMP)hook_pc_toggle_passcode)
            method_setImplementation(m, (IMP)hook_pc_toggle_passcode);
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("presentAppleIDAuthenticationController"))) &&
            method_getImplementation(m) != (IMP)hook_pc_present_appleid_auth)
            method_setImplementation(m, (IMP)hook_pc_present_appleid_auth);
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("showKeychainAlert"))) &&
            method_getImplementation(m) != (IMP)hook_pc_show_keychain_alert_noop)
            method_setImplementation(m, (IMP)hook_pc_show_keychain_alert_noop);
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("wipeEnabled:"))) &&
            method_getImplementation(m) != (IMP)hook_pc_wipe_enabled_no)
            method_setImplementation(m, (IMP)hook_pc_wipe_enabled_no);
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("setWipeEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_pc_set_wipe_noop)
            method_setImplementation(m, (IMP)hook_pc_set_wipe_noop);
        (void)class_addMethod(pcCls, sel_registerName("hakiosFallbackFaceIDTapped:"),
                              (IMP)hook_pc_fallback_enroll, "v@:@");
        if ((m = class_getInstanceMethod(pcCls, sel_registerName("specifiers"))) &&
            method_getImplementation(m) != (IMP)hook_pc_specifiers_fallback) {
            g_orig_pc_specifiers = (id (*)(id, SEL))method_setImplementation(m, (IMP)hook_pc_specifiers_fallback);
        }
    }

    /* Hook PSUIPearlAttentionGroupController — eliminate bogus mode=3 Enter Passcode sheet */
    Class attnCls = objc_getClass("PSUIPearlAttentionGroupController");
    if (attnCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(attnCls, sel_registerName("pearlUnlock:"))) &&
            method_getImplementation(m) != (IMP)hook_attention_get_no)
            method_setImplementation(m, (IMP)hook_attention_get_no);
        if ((m = class_getInstanceMethod(attnCls, sel_registerName("setPearlUnlock:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_attention_set_noop)
            method_setImplementation(m, (IMP)hook_attention_set_noop);
        if ((m = class_getInstanceMethod(attnCls, sel_registerName("attentionAware:"))) &&
            method_getImplementation(m) != (IMP)hook_attention_get_no)
            method_setImplementation(m, (IMP)hook_attention_get_no);
        if ((m = class_getInstanceMethod(attnCls, sel_registerName("setAttentionAware:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_attention_set_noop)
            method_setImplementation(m, (IMP)hook_attention_set_noop);
    }

    Class bioCtrl = objc_getClass("PSUIBiometricController");
    if (bioCtrl != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("isTouchIDUnlockEnabled:"))) &&
            method_getImplementation(m) != (IMP)hook_bio_is_unlock_enabled)
            method_setImplementation(m, (IMP)hook_bio_is_unlock_enabled);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("isPhoneUnlockEnabled"))) &&
            method_getImplementation(m) != (IMP)hook_bio_is_phone_unlock_enabled)
            method_setImplementation(m, (IMP)hook_bio_is_phone_unlock_enabled);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("isBiometricEditingAllowed"))) &&
            method_getImplementation(m) != (IMP)hook_bio_editing_allowed)
            method_setImplementation(m, (IMP)hook_bio_editing_allowed);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("isTouchIDUnlockRestricted"))) &&
            method_getImplementation(m) != (IMP)hook_return_no_obj)
            method_setImplementation(m, (IMP)hook_return_no_obj);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("setBiometricUnlockEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_set_unlock_enabled)
            method_setImplementation(m, (IMP)hook_pearl_set_unlock_enabled);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("setTouchIDForPurchasesEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_bio_other_switch_noop)
            method_setImplementation(m, (IMP)hook_bio_other_switch_noop);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("setSafariAutoFillEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_bio_other_switch_noop)
            method_setImplementation(m, (IMP)hook_bio_other_switch_noop);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("setTouchIDForStockholmEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_bio_other_switch_noop)
            method_setImplementation(m, (IMP)hook_bio_other_switch_noop);
        if ((m = class_getInstanceMethod(bioCtrl, sel_registerName("addEnrollmentOrCreatePasscodeIfNecessaryWithCompletion:"))) &&
            method_getImplementation(m) != (IMP)hook_bio_add_enroll_or_pc)
            method_setImplementation(m, (IMP)hook_bio_add_enroll_or_pc);
    }

    Class pearlCls = objc_getClass("PSUIPearlPasscodeController");
    if (pearlCls != Nil) {
        Method m;
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("isEnrolled"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_is_enrolled)
            method_setImplementation(m, (IMP)hook_pearl_is_enrolled);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("isEnrollmentAvailable"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_is_enroll_avail)
            method_setImplementation(m, (IMP)hook_pearl_is_enroll_avail);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("isPeriocularEnabled"))) &&
            method_getImplementation(m) != (IMP)hook_return_no_obj)
            method_setImplementation(m, (IMP)hook_return_no_obj);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("setBiometricUnlockEnabled:specifier:"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_set_unlock_enabled)
            method_setImplementation(m, (IMP)hook_pearl_set_unlock_enabled);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("deleteAllIdentities"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_delete_all)
            method_setImplementation(m, (IMP)hook_pearl_delete_all);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("deleteFaceIDIdentitiesCheckWithSpecifier:"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_delete_check_spec)
            method_setImplementation(m, (IMP)hook_pearl_delete_check_spec);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("presentAlertForDeletingPearlIdentities"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_delete_all)
            method_setImplementation(m, (IMP)hook_pearl_delete_all);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("enroll:"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_enroll_spec)
            method_setImplementation(m, (IMP)hook_pearl_enroll_spec);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("validateBiometricTemplateUUIDAndEnroll:"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_enroll_spec)
            method_setImplementation(m, (IMP)hook_pearl_enroll_spec);
        if ((m = class_getInstanceMethod(pearlCls, sel_registerName("enrollBiometric"))) &&
            method_getImplementation(m) != (IMP)hook_pearl_enroll_noarg)
            method_setImplementation(m, (IMP)hook_pearl_enroll_noarg);
        if (__atomic_exchange_n(&g_prefs_hooks_armed, 1, __ATOMIC_SEQ_CST) == 0) {
            auth_log("prefs: armed Pearl+PKBiometrics+PIN+KeychainBypass (ps=%d/%d pkbio=%d pin=%d kc=%d attn=%d)",
                     ps_avail, ps_inter, (pkBioCls != Nil) ? 1 : 0,
                     (pinCls != Nil) ? 1 : 0, (kcSyncCls != Nil) ? 1 : 0, (attnCls != Nil) ? 1 : 0);
        }
    }
}

static void
on_dyld_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
    (void)vmaddr_slide;
    if (mh == NULL) return;
    Dl_info info;
    if (dladdr(mh, &info) == 0 || info.dli_fname == NULL) return;
    /* Strict dyld callback hygiene: ZERO dlopen, ZERO mutexes — only dispatch_async to main queue */
    if (strcmp(g_auth_prog, "SpringBoard") == 0) {
        if (strstr(info.dli_fname, "ManagedConfiguration") != NULL) {
            dispatch_async(dispatch_get_main_queue(), ^{
                arm_springboard_mc_late();
            });
        }
        return;
    }
    if (strcmp(g_auth_prog, "Preferences") == 0 &&
        (strstr(info.dli_fname, "PreferencesUI") != NULL ||
         strstr(info.dli_fname, "BiometricKit") != NULL ||
         strstr(info.dli_fname, "ManagedConfiguration") != NULL)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            arm_preferences_ui_hooks();
        });
    }
}

/* ========================================================================= */
/* 4. Ultra-Light Constructor (0 dlopen, <0.5ms, 0 Respring Regression)      */
/* ========================================================================= */

__attribute__((constructor))
static void
hakios_auth_init(void)
{
    const char *prog = getprogname();
    if (prog == NULL) {
        return;
    }
    const char *base = strrchr(prog, '/');
    base = (base != NULL) ? (base + 1) : prog;
    bool is_sb = (strcmp(base, "SpringBoard") == 0);
    bool is_prefs = (strcmp(base, "Preferences") == 0);
    if (!is_sb && !is_prefs) {
        return;
    }
    g_auth_prog = is_sb ? "SpringBoard" : "Preferences";

    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        __atomic_store_n(&g_auth_console_fd, fd, __ATOMIC_RELEASE);
    }

    const struct hakios_auth_paths *p = hakios_auth_default_paths();
    /* Fast O(1) hook of already-loaded MKB/MC symbols ONLY (allow_dlopen=false!) */
    (void)hakios_auth_arm_mkb_and_mc(true, true, false, false);

    if (is_sb) {
        if (hakios_passcode_is_set(p)) {
            (void)hakios_auth_init_boot_lockstate(p, hakios_auth_monotonic_ms());
            hakios_auth_broadcast_state(true, true, false);
        }
        _dyld_register_func_for_add_image(on_dyld_image_added);
        dispatch_async(dispatch_get_main_queue(), ^{
            arm_springboard_ui_hooks();
        });
    } else if (is_prefs) {
        /* Arm PreferencesUI / PSIsPearlAvailable / PKBiometrics SYNCHRONOUSLY before main()
         * so PSUIPrefsListController builds "面容 ID 与密码" on its very first specifier pass! */
        arm_preferences_ui_hooks();
        _dyld_register_func_for_add_image(on_dyld_image_added);
        dispatch_async(dispatch_get_main_queue(), ^{
            arm_preferences_ui_hooks();
        });
    }
}
