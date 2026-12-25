/* On this port the 20F66 snapshot transfer can publish an empty 787x1705
 * surface. Fill the provider's normal cache before its native getter runs.
 * Only the measured opaque, unprotected, single-plane BGRA case qualifies. */
#include <objc/objc-sync.h>
#include "az_sb_bgra_resize.h"

static Ivar sb_snapshot_ivar, sb_scale_ivar, sb_processed_ivar;
static unsigned sb_scale_reports;
static struct sb_preview_coord sb_preview_x[SB_PREVIEW_W], sb_preview_y[SB_PREVIEW_H];
static struct sb_preview_quad sb_preview_groups[SB_PREVIEW_W/4];
static dispatch_once_t sb_preview_map_once;
struct sb_scale_times { uint64_t lock, create, resize, other; unsigned flat_pixels, reused_rows; };

static void sb_bind_preview_layout(Class cls)
{
    if (!cls) return;
    Ivar raw = class_getInstanceVariable(cls, "_snapshot");
    Ivar scale = class_getInstanceVariable(cls, "_scaleFactor");
    Ivar out = class_getInstanceVariable(cls, "_processedSurface");
    if (!raw || !scale || !out || ivar_getOffset(raw) != 8 || ivar_getOffset(scale) != 24 ||
        ivar_getOffset(out) != 48 || ivar_getTypeEncoding(raw)[0] != '@' ||
        strcmp(ivar_getTypeEncoding(scale), "d") || ivar_getTypeEncoding(out)[0] != '@') return;
    sb_snapshot_ivar = raw;
    sb_scale_ivar = scale;
    sb_processed_ivar = out;
}

static bool sb_preview_qq(id scene)
{
    BOOL (*equals)(id, SEL, id) = (void *)objc_msgSend;
    SEL eq = sel_registerName("isEqual:");
    return scene && (equals(scene, eq, (id)CFSTR("com.tencent.mqq-default")) ||
                     equals(scene, eq, (id)CFSTR("sceneID:com.tencent.mqq-default")));
}

static IOSurfaceRef sb_new_bgra_preview(int32_t width, int32_t height)
{
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
    int32_t values[] = {width, height, 4, 0x42475241};
    CFNumberRef numbers[4] = {NULL};
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!props) return NULL;
    IOSurfaceRef result = NULL;
    for (unsigned i = 0; i < 4; ++i) {
        numbers[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &values[i]);
        if (!numbers[i]) goto out;
        CFDictionarySetValue(props, keys[i], numbers[i]);
    }
    result = IOSurfaceCreate(props);
out:
    for (unsigned i = 0; i < 4; ++i) if (numbers[i]) CFRelease(numbers[i]);
    CFRelease(props);
    return result;
}

static bool sb_preview_bgra_layout(IOSurfaceRef s, size_t w, size_t h)
{
    if (!s || IOSurfaceGetWidth(s) != w || IOSurfaceGetHeight(s) != h ||
        IOSurfaceGetPlaneCount(s) || IOSurfaceGetPixelFormat(s) != 0x42475241 ||
        IOSurfaceGetBytesPerElement(s) != 4) return false;
    size_t row = IOSurfaceGetBytesPerRow(s);
    return row >= 4*w && row <= IOSurfaceGetAllocSize(s)/h;
}

static bool sb_preview_opaque_grid(const uint8_t *base, size_t width, size_t height, size_t row_bytes)
{
    bool color = false;
    if (!base) return false;
    for (unsigned iy = 0; iy < 16; ++iy) {
        const uint8_t *row = base + row_bytes*((2*iy+1)*height/32);
        for (unsigned ix = 0; ix < 12; ++ix) {
            const uint8_t *pixel = row + 4*((2*ix+1)*width/24);
            if (pixel[3] != 255) return false;
            color |= (pixel[0] | pixel[1] | pixel[2]) != 0;
        }
    }
    return color;
}

static IOSurfaceRef sb_scale_public_preview(IOSurfaceRef source, struct sb_scale_times *times)
{
    if (!source || CFGetTypeID(source) != IOSurfaceGetTypeID() ||
        !sb_preview_bgra_layout(source, 1125, 2436)) return NULL;
    uint64_t start = az_boot_us();
    if (IOSurfaceLock(source, kIOSurfaceLockReadOnly, NULL)) return NULL;
    times->lock = az_boot_us() - start;
    const uint8_t *src = IOSurfaceGetBaseAddress(source);
    size_t src_row = IOSurfaceGetBytesPerRow(source);
    IOSurfaceRef output = NULL;
    bool ok = false;
    if (src && !((uintptr_t)src % 4) && !(src_row % 4) && sb_preview_opaque_grid(src, 1125, 2436, src_row)) {
        uint64_t create = az_boot_us();
        output = sb_new_bgra_preview(SB_PREVIEW_W, SB_PREVIEW_H);
        if (sb_preview_bgra_layout(output, SB_PREVIEW_W, SB_PREVIEW_H) && !IOSurfaceLock(output, 0, NULL)) {
            uint8_t *dst = IOSurfaceGetBaseAddress(output);
            size_t dst_row = IOSurfaceGetBytesPerRow(output);
            times->create = az_boot_us() - create;
            if (dst && !((uintptr_t)dst % 4) && !(dst_row % 4)) {
                dispatch_once(&sb_preview_map_once, ^{
                    sb_preview_axis(sb_preview_x, 1125, SB_PREVIEW_W);
                    sb_preview_axis(sb_preview_y, 2436, SB_PREVIEW_H);
                    sb_preview_quads(sb_preview_groups, sb_preview_x);
                });
                uint64_t resize = az_boot_us();
                times->flat_pixels = sb_resize_preview_bgra(src, src_row, dst, dst_row,
                    sb_preview_x, sb_preview_y, sb_preview_groups, &times->reused_rows);
                times->resize = az_boot_us() - resize;
                ok = sb_preview_opaque_grid(dst, SB_PREVIEW_W, SB_PREVIEW_H, dst_row);
            }
            if (IOSurfaceUnlock(output, 0, NULL)) ok = false;
        }
    }
    if (IOSurfaceUnlock(source, kIOSurfaceLockReadOnly, NULL)) ok = false;
    if (!ok) {
        if (output) CFRelease(output);
        return NULL;
    }
    CFTypeRef color = IOSurfaceCopyValue(source, kIOSurfaceColorSpace);
    if (color) {
        IOSurfaceSetValue(output, kIOSurfaceColorSpace, color);
        CFRelease(color);
    }
    times->other = az_boot_us() - start - times->lock - times->create - times->resize;
    return output;
}

enum sb_preview_app { SB_PREVIEW_SETTINGS, SB_PREVIEW_QQ, SB_PREVIEW_WEATHER };
static unsigned sb_weather_scaled;

static void sb_fill_preview_if_needed(id provider, long fmt, enum sb_preview_app app, unsigned ticket)
{
    if (!sb_processed_ivar || (fmt != 3 && fmt != 0)) return;
    if (objc_sync_enter(provider) != OBJC_SYNC_SUCCESS) return;
    id snapshot = object_getIvar(provider, sb_snapshot_ivar);
    double scale = 0;
    memcpy(&scale, (uint8_t *)(void *)provider + ivar_getOffset(sb_scale_ivar), sizeof(scale));
    if (!object_getIvar(provider, sb_processed_ivar) && scale > 0 && scale < 1 &&
        (size_t)(1125*scale) == 787 && (size_t)(2436*scale) == 1705 &&
        sb_preview_unprotected(provider, 0x1c4a53338UL) && sb_preview_unprotected(snapshot, 0x1a25fa4f4UL)) {
        SEL getter = sel_registerName("IOSurface");
        id raw = sb_native_scene_surface(snapshot, getter);
        uint64_t begin = az_boot_us();
        struct sb_scale_times times = {0};
        IOSurfaceRef scaled = sb_scale_public_preview((IOSurfaceRef)raw, &times);
        if (scaled) {
            if (object_getIvar(provider, sb_snapshot_ivar) == snapshot &&
                sb_preview_unprotected(provider, 0x1c4a53338UL) && sb_preview_unprotected(snapshot, 0x1a25fa4f4UL)) {
                object_setIvarWithStrongDefault(provider, sb_processed_ivar, (id)scaled);
                if (app == SB_PREVIEW_WEATHER) {
                    unsigned seq = __atomic_add_fetch(&sb_weather_scaled, 1u, __ATOMIC_RELEASE);
                    if (seq <= 12)
                        say("az-weather-fresh-card: seq=%u ticket=%u fmt=%ld src=%u dst=%u us=%llu at=%llu\n",
                            seq, ticket, fmt, IOSurfaceGetID((IOSurfaceRef)raw), IOSurfaceGetID(scaled),
                            az_boot_us()-begin, az_boot_us());
                }
                unsigned n = __atomic_add_fetch(&sb_scale_reports, 1u, __ATOMIC_RELAXED);
                if (n <= 32) {
                    const char *name = app == SB_PREVIEW_SETTINGS ? "settings" : app == SB_PREVIEW_QQ ? "qq" : "weather";
                    say("az-preview-scale: seq=%u app=%s ticket=%u fmt=%ld us=%llu\n",
                        n, name, ticket, fmt, az_boot_us()-begin);
                    say("az-preview-cost: seq=%u lock=%llu create=%llu resize=%llu other=%llu main=%d\n",
                        n, times.lock, times.create, times.resize, times.other, pthread_main_np());
                    say("az-preview-fill: seq=%u app=%s flat=%u src=%u dst=%u start=%llu end=%llu\n",
                        n, name, times.flat_pixels, IOSurfaceGetID((IOSurfaceRef)raw),
                        IOSurfaceGetID(scaled), begin, az_boot_us());
                    say("az-preview-rows: seq=%u reused=%u height=%u\n", n, times.reused_rows, SB_PREVIEW_H);
                }
            }
            CFRelease(scaled);
        }
    }
    objc_sync_exit(provider);
}
