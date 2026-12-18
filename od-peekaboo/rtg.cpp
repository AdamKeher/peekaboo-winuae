/*
 * rtg.cpp - PKC_SNAP_RTG, the RTG board and the mode on its screen (PuAE's 1730 and
 * adm_get_rtg_state), the finishing run's part B2 (core-api.md F53).
 *
 * The board is WinUAE's own (gfxcard_size= / gfxcard_type=, the first of rtgboards[]); it fits
 * since api.cpp makes the natmem reservation before the configuration is read. The mode is
 * Picasso96's state for the board's monitor, as PuAE reads it: a width, height and the guest's
 * depth only while the display shows the board, zeros while it shows the chipset.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "xwin.h"
#include "picasso96.h"
// clang-format on

#include "layer.h"

#include <cstring>

PkcStatus pkl_rtg_state(void* rec, size_t cap, size_t* needed)
{
    PkcRtgState s{};
    s.size = sizeof(PkcRtgState);
#ifdef PICASSO96
    const struct rtgboardconfig& board = currprefs.rtgboards[0];
    s.board_size = uint32_t(board.rtgmem_size);
    const int monid =
        board.monitor_id >= 0 && board.monitor_id < MAX_AMIGAMONITORS ? board.monitor_id : 0;
    const struct picasso96_state_struct& state = picasso96_state[monid];
    const bool on =
        board.rtgmem_size > 0 && adisplays[monid].picasso_on && state.Width > 0 && state.Height > 0;
    if (on) {
        s.width = state.Width;
        s.height = state.Height;
        s.depth = uint32_t(state.BytesPerPixel) * 8; // the guest's depth, not the host's pixels
        s.active = 1;
    }
#endif
    if (needed) {
        *needed = sizeof(s);
    }
    if (!rec || cap < sizeof(s)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, &s, sizeof(s));
    return PKC_OK;
}
