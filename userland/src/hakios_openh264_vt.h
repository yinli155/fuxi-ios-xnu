/*
 * hakios_openh264_vt.h — 使用 Cisco OpenH264 (ARM64 NEON) 驱动原生 VideoToolbox 'avc1' 编码器插件
 * 零改动原版 iOS 录屏配置（886x1920 @60fps, avc1），通过官方 VTEncoderSessionEmitEncodedFrame 同步发射 H.264 帧。
 */
#ifndef HAKIOS_OPENH264_VT_H
#define HAKIOS_OPENH264_VT_H

#include <stdint.h>
#include <CoreFoundation/CoreFoundation.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*hakios_oh264_log_fn)(const char *fmt, ...);

void hakios_oh264_set_logger(hakios_oh264_log_fn fn, const char *tag);
void hakios_oh264_on_create(void *cm_obj);
void hakios_oh264_on_set_property(void *cm_obj, CFStringRef key, CFTypeRef val);
int32_t hakios_oh264_encode_frame(
    void *cm_obj,
    void *vt_session,
    void *source_frame_refcon,
    void *image_buffer,
    const void *pts_ptr,
    const void *dur_ptr,
    CFDictionaryRef frame_props,
    uint32_t *info_flags_out);
int32_t hakios_oh264_complete_frames(void *cm_obj);
void hakios_oh264_on_finalize(void *cm_obj);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_OPENH264_VT_H */
