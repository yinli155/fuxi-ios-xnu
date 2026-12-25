#ifndef HAKIOS_FRAME_PACING_H
#define HAKIOS_FRAME_PACING_H

#include <string.h>

typedef struct { float minimum, maximum, preferred; } hk_frame_range;
enum hk_link_role { HK_NATIVE, HK_INTERACTIVE, HK_VIDEO };

/* Keep transitions at 120 Hz without forcing long, looping, paused, or slowed animations there. */
static inline int hk_short_animation(double duration, float repeat_count,
    double repeat_duration, float speed)
{
    if (repeat_count != 0.0f || repeat_duration != 0.0 ||
        !(speed >= 0.99f && speed <= 1.01f)) return 0;
    return duration == 0.0 || (duration > 0.0 && duration <= 0.75);
}

/* A display link also drives clocks and low-rate housekeeping. Do not
 * change its default unless the target is known to render UI or video. */
static inline enum hk_link_role hk_frame_role(const char *name)
{
    if (!name) return HK_NATIVE;
    if (!strcmp(name, "UIViewInProcessAnimationManager") || strstr(name, "Scroll") ||
        strstr(name, "Gesture") || strstr(name, "Transition") || strstr(name, "Navigation") ||
        strstr(name, "UIViewPropertyAnimator") || strstr(name, "UIAnimation") ||
        strstr(name, "SBIconAnimator") || strstr(name, "SBFolderAnimation") ||
        strstr(name, "FlutterDisplayLink") || strstr(name, "FlutterVSync")) return HK_INTERACTIVE;
    if (strstr(name, "VideoOutput") || strstr(name, "media_kit") || strstr(name, "TextureSW") ||
        strstr(name, "MPV") || strstr(name, "TTVideo") || strstr(name, "BDVideo") ||
        strstr(name, "TTPlayer") || strstr(name, "AVPlayer") || strstr(name, "IESLive") ||
        strstr(name, "MetalVideo") || strstr(name, "BDRender")) return HK_VIDEO;
    return HK_NATIVE;
}

static inline long hk_link_fps(enum hk_link_role role, long requested)
{
    if (role == HK_INTERACTIVE) return 120;
    if (role == HK_VIDEO && (requested == 0 || requested > 60)) return 60;
    return requested;
}

static inline hk_frame_range hk_link_range(enum hk_link_role role, hk_frame_range requested)
{
    if (role == HK_INTERACTIVE) return (hk_frame_range){80, 120, 120};
    if (role != HK_VIDEO) return requested;
    if (requested.maximum == 0) return (hk_frame_range){24, 60, 0};
    if (requested.maximum <= 60) return requested;
    requested.maximum = 60;
    if (requested.minimum > 60) requested.minimum = 60;
    if (requested.preferred > 60) requested.preferred = 60;
    return requested;
}

#endif
