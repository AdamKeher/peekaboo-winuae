/*
 * Peekaboo's core: clipboard sharing with the host through the API (phase 2 part E, Q8 #4), in
 * place of od-unix/clipboard.cpp, which reads and writes the desktop's clipboard (SDL, or
 * wl-paste/xclip/pbpaste run as commands).
 *
 * The Amiga half is in the boot ROM (filesys.asm's run_afterdos: once DOS is up it asks trap
 * mode 17 whether sharing is on and, if so, starts "UAE clipboard sharing", which hooks
 * clipboard.device unit 0). WinUAE's engine (od-generic/clipboard.cpp: clipboard_transfer, IFF
 * FTXT and ILBM) does the guest-facing half here as it does in od-unix. The host's side is the
 * API, as PuAE's adm_clipboard_* (its 1620 and 1710): clipboard_put offers the host's clip, kept
 * until the Amiga half is up; clipboard_get gives the guest's last one; PKC_SNAP_CLIPBOARD counts
 * both ways. The host owns the desktop's clipboard and converts.
 *
 * The emulator thread runs the trap callbacks; the API's calls come while it is parked.
 */

#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "traps.h"
#include "clipboard.h"
#include "clipboard_common.h"

#include "peekaboo_core.h"

#include "layer.h"

#include <cstring>
#include <string>
#include <vector>

extern bool filesys_heartbeat(void);

namespace {

clipboard_transfer transfer;
bool clip_disabled;
bool g_sharing;                       // PKC_KNOB_CLIPBOARD_SHARING
std::vector<uae_u8> g_host_waiting;   // a host clip offered before the Amiga half was up
uint32_t g_delivered;                 // host clips the guest took
uint32_t g_guest_seq;                 // the guest's clipboard writes
int g_guest_kind = PKC_CLIP_NONE;     // its last one's
std::vector<uae_u8> g_guest_clip;     // as the guest wrote it: a whole FORM

uint32_t be32(const uae_u8* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

bool ready(void)
{
    return transfer.initialized && transfer.guest_data != 0;
}

// The waiting clip goes to the guest once its half is up and nothing else is on its way.
void offer_waiting(void)
{
    if (g_host_waiting.empty() || !ready() || transfer.phase != 0 || !transfer.pending.empty()) {
        return;
    }
    transfer.pending.swap(g_host_waiting);
    g_host_waiting.clear();
    transfer.start();
}

} // namespace

/* ---- The engine's host adapter (clipboard.h) */

void clipboard_vsync(void)
{
    if (!filesys_heartbeat() || !transfer.guest_data) {
        return;
    }
    // The guest waits for this signal before opening clipboard.device.
    transfer.vsync(false);
    offer_waiting();
}

void clipboard_host_changed(void)
{
}

void clipboard_unsafeperiod(void)
{
    transfer.unsafe_period();
}

void clipboard_disable(bool disabled)
{
    clip_disabled = disabled;
}

uaecptr amiga_clipboard_proc_start(TrapContext*)
{
    transfer.signaling = 1;
    transfer.start();
    return transfer.guest_data;
}

void amiga_clipboard_task_start(TrapContext*, uaecptr data)
{
    transfer.guest_data = data;
    transfer.signaling = 1;
    write_log(_T("clipboard task init: %08x\n"), transfer.guest_data);
    transfer.start();
}

int amiga_clipboard_want_data(TrapContext* ctx)
{
    const int took = transfer.want_data(ctx);
    if (took) {
        g_delivered++;
    }
    return took;
}

void amiga_clipboard_got_data(TrapContext* ctx, uaecptr data, uae_u32, uae_u32 actual)
{
    if (!transfer.initialized || clip_disabled || actual < 12 ||
        !trap_valid_address(ctx, data, actual)) {
        return;
    }
    std::vector<uae_u8> buffer(actual);
    trap_get_bytes(ctx, buffer.data(), data, actual);
    if (memcmp(buffer.data(), "FORM", 4) != 0) {
        return;
    }
    if (!memcmp(buffer.data() + 8, "FTXT", 4)) {
        g_guest_kind = PKC_CLIP_TEXT;
    } else if (!memcmp(buffer.data() + 8, "ILBM", 4)) {
        g_guest_kind = PKC_CLIP_IFF;
    } else {
        return;
    }
    g_guest_clip.swap(buffer);
    g_guest_seq++;
}

void amiga_clipboard_die(TrapContext*)
{
    transfer.signaling = 0;
    write_log(_T("clipboard not initialized\n"));
}

void amiga_clipboard_init(TrapContext*)
{
    transfer.signaling = 0;
    transfer.initialized = 1;
    write_log(_T("clipboard initialized\n"));
    offer_waiting();
}

// inputdevice.cpp's paste: the host types its clipboard itself.
void target_paste_to_keyboard(void)
{
}

/* ---- The API's half (layer.h) */

bool pkl_clipboard_sharing(void)
{
    return g_sharing;
}

void pkl_clipboard_set_sharing(bool on)
{
    g_sharing = on;
}

PkcStatus pkl_clipboard_put(uint32_t kind, const void* data, size_t len)
{
    if (!data && len) {
        return pkl_fail(PKC_E_ARGUMENT, "clipboard_put: no data");
    }
    std::vector<uae_u8> clip;
    const uae_u8* bytes = static_cast<const uae_u8*>(data);
    if (kind == PKC_CLIP_TEXT) {
        if (len > CLIP_SIZE_LIMIT || memchr(bytes, 0, len)) {
            return pkl_fail(PKC_E_ARGUMENT, "clipboard_put: text with a NUL, or too long");
        }
        clip = clipboard_encode_text(std::string(reinterpret_cast<const char*>(bytes), len));
    } else if (kind == PKC_CLIP_IFF) {
        if (len < 12 || memcmp(bytes, "FORM", 4) != 0 || be32(bytes + 4) < 4 ||
            size_t(be32(bytes + 4)) + 8 > len) {
            return pkl_fail(PKC_E_ARGUMENT, "clipboard_put: not an IFF FORM");
        }
        clip.assign(bytes, bytes + be32(bytes + 4) + 8);
    } else {
        return pkl_fail(PKC_E_ARGUMENT, "clipboard_put: no such kind");
    }
    if (clip.empty()) {
        return pkl_fail(PKC_E_ARGUMENT, "clipboard_put: nothing to put");
    }
    if (transfer.phase != 0 || !transfer.pending.empty()) {
        return pkl_fail(PKC_E_STATE, "clipboard_put: the last clip is still on its way");
    }
    g_host_waiting.swap(clip);
    offer_waiting();
    return PKC_OK;
}

PkcStatus pkl_clipboard_get(uint32_t kind, void* buf, size_t cap, size_t* needed)
{
    if (kind != PKC_CLIP_TEXT && kind != PKC_CLIP_IFF) {
        return pkl_fail(PKC_E_ARGUMENT, "clipboard_get: no such kind");
    }
    if (g_guest_kind != int(kind) || g_guest_clip.empty()) {
        return pkl_fail(PKC_E_NOT_FOUND, "clipboard_get: the guest's last clip isn't that kind");
    }
    std::vector<uae_u8> out;
    if (kind == PKC_CLIP_TEXT) {
        std::string text;
        if (!clipboard_decode_text(g_guest_clip.data(), uae_u32(g_guest_clip.size()), &text,
                                   false)) {
            return pkl_fail(PKC_E_NOT_FOUND, "clipboard_get: the guest's text didn't decode");
        }
        out.assign(text.begin(), text.end());
    } else {
        out = g_guest_clip;
    }
    if (needed) {
        *needed = out.size();
    }
    if (!buf || cap < out.size()) {
        return pkl_fail(PKC_E_BUFFER, "clipboard_get: the buffer is too small");
    }
    if (!out.empty()) {
        memcpy(buf, out.data(), out.size());
    }
    return PKC_OK;
}

void pkl_clipboard_state(PkcClipboardState* out)
{
    out->status = (g_sharing ? 1 : 0) | (ready() ? 2 : 0) |
                  (!g_host_waiting.empty() || !transfer.pending.empty() ? 4 : 0);
    out->delivered_seq = g_delivered;
    out->guest_seq = g_guest_seq;
    out->guest_kind = g_guest_kind;
}
