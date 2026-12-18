/*
 * fixedrtc.cpp - the battery-backed clock fixed at a time, PKC_KNOB_RTC_FIXED (PuAE's 1610), the
 * third run's stretch (group 9).
 *
 * WinUAE 6.1 has only chipset_rtc_adjust, an offset on the host's clock read in its time zone. A
 * run that must read the same date every time sets the clock to seconds since 1970, the Amiga's
 * wall time read as UTC, and from then on it moves with emulated time (vsyncs at the frame rate),
 * never the host's; 0 gives the host's clock back. The hooks (peekaboo_hooks.h, rtc_time) follow
 * each read of the clock: rtc.cpp's MSM6242B and RP5C01A, cia.cpp's clock_bget(), as PuAE's three
 * uae_rtc_now() sites; the RTC file save keeps the host's time.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "custom.h"
// clang-format on

#include "layer.h"
#include "peekaboo_hooks.h"

#include <ctime>

long long peekaboo_rtc_fixed_base = 0;

namespace {

uae_u32 g_rtc_vsync = 0; // vsync_counter when the time was set

} // namespace

struct tm* peekaboo_rtc_now(void)
{
    const float hz = vblank_hz > 1.0f ? vblank_hz : 50.0f;
    if (vsync_counter < g_rtc_vsync) {
        g_rtc_vsync = vsync_counter; // the machine started again
    }
    const time_t t =
        time_t(peekaboo_rtc_fixed_base) + time_t(float(vsync_counter - g_rtc_vsync) / hz);
    return gmtime(&t);
}

void pkl_rtc_fixed_set(long long seconds)
{
    peekaboo_rtc_fixed_base = seconds < 0 ? 0 : seconds;
    g_rtc_vsync = vsync_counter;
}
