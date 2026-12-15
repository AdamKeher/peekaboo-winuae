/*
 * video.cpp - od-unix's video backend (video.h) for a core with no window.
 *
 * Replaces od-unix/video_null.cpp. od-unix/graphics.cpp does the rendering as it does for the
 * Unix application and hands each shown frame to unix_video_present(); this backend passes it
 * to the layer, which keeps a copy for PkcApi::get_frame(). There is no window, display mode,
 * title or mouse grab: Peekaboo owns all of those.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "video.h"

#include "layer.h"

bool unix_video_setup(void)
{
    return true;
}

bool unix_video_init(int, int, int)
{
    return true;
}

void unix_video_shutdown(void)
{
}

int unix_video_poll(bool* quit_requested)
{
    if (quit_requested) {
        *quit_requested = pkl_quit_requested();
    }
    return 0;
}

int unix_video_poll_window_events(bool* quit_requested)
{
    return unix_video_poll(quit_requested);
}

void unix_video_present(const struct unix_video_frame* frame)
{
    pkl_frame_present(frame);
}

bool unix_video_get_frame_area(int*, int*)
{
    return false;
}

void unix_video_set_title(const TCHAR*)
{
}

bool unix_video_set_window_mode(enum unix_video_window_mode, int, int, int, int)
{
    return false;
}

enum unix_video_window_mode unix_video_get_window_mode(void)
{
    return UNIX_VIDEO_WINDOWED;
}

float unix_video_get_display_refresh_rate(int)
{
    return 0.0f;
}

int unix_video_get_display_modes(int, struct unix_video_display_mode*, int)
{
    return 0;
}

void unix_video_get_desktop(int* dw, int* dh, int* x, int* y, int* w, int* h)
{
    if (dw) *dw = 1920;
    if (dh) *dh = 1080;
    if (x) *x = 0;
    if (y) *y = 0;
    if (w) *w = 1920;
    if (h) *h = 1080;
}

void unix_video_set_mouse_grab(bool)
{
}

bool unix_video_get_mouse_grab(void)
{
    return false;
}

void unix_video_toggle_mouse_grab(void)
{
}

int target_get_display(const TCHAR*)
{
    return -1;
}

const TCHAR* target_get_display_name(int, bool)
{
    return NULL;
}
