/*
 * screenshot.cpp - WinUAE's screenshots, for a core whose pictures go to the host.
 *
 * Replaces od-unix/screenshot.cpp. The host takes its pictures from get_frame(), so nothing here
 * writes a file or the clipboard. The one caller that matters is the savestate: save_state's
 * PIC0 chunk is a PNG of the screen for WinUAE's own GUI, which no restore reads, and encoding it
 * was most of a save's time (about 9 of 10 ms for an A500, a save each frame with the frame-start
 * capture armed). Without it a save is the machine alone.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"

int screenshotmode = 0;
int screenshot_originalsize = 0;
int screenshot_paletteindexed = 0;
int screenshot_clipmode = 0;
int screenshot_multi = 0;

void screenshot(int, int, int)
{
}

void screenshot_reset(void)
{
}

bool screenshot_save(int, const TCHAR*)
{
    return false;
}

uae_u8* save_screenshot(int, size_t* len)
{
    if (len) {
        *len = 0;
    }
    return NULL;
}
