/*
 * index.cpp - Peekaboo's core: the index frame, PKC_SNAP_INDEX_FRAME and PKC_KNOB_INDEX_CAPTURE
 * (phase 5 part J, core-api.md F37; PuAE's adm_index_frame).
 *
 * The colour index each playfield pixel had: the bitplane bits after the scroll, the display
 * window and the bitplane mask, before HAM, the dual playfield's split, the sprites and the
 * palette. PuAE copied them out of pfield_doline(). WinUAE draws a line in two ways (the fast
 * line path when the machine isn't cycle-exact and the line repeats, Denise's own otherwise),
 * so the frame is made here from what the bitplane DMA fetched instead: custom.cpp's bitplane
 * fetch hook (bpl_fetch, the one blitvis.cpp takes) gives the plane, the address, the slot's
 * colour clock and the fetch's width, and the words are read from Chip RAM before the fetch
 * reads them. Each word is put where it shows by blitvis.cpp's rule (the slot's colour clock
 * back to its fetch unit, the unit's length, the plane's BPLCON1 delay), measured against
 * PuAE's spans; the window is Denise's calchdiw() from the registers as Agnus has them.
 *
 * What it doesn't model: a mid-line change of BPLCON0 or the window (a line takes the values at
 * its first fetch), AGA's wide fetch of an odd word (fetch32_bpl repeats it), and the EHB, HAM
 * and dual playfield decode (the raw bits, as PuAE's were).
 *
 * The frame being fetched fills one buffer; the frame end makes it the last whole frame, which
 * the snapshot gives. Only while the capture is on: the hook is flag-tested inline.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "debug.h"

#include "peekaboo_core.h"
#include "peekaboo_hooks.h"
#include "layer.h"

#include <algorithm>
#include <cstring>
#include <vector>

// custom.cpp's Peekaboo block.
void peekaboo_custom_diw(uae_u16* strt, uae_u16* stop, int* high);

int peekaboo_index_on = 0;

namespace {

constexpr int kLines = 1024;     // the host's kIndexMaxLines
constexpr int kLineBytes = 2304; // the host's kIndexLineBytes
constexpr uint8_t kNoPlayfield = 0xFF;
constexpr int kRgaLag = 4; // blitvis.cpp's: colour clocks from a fetch's slot to the hook

// PuAE's adm_idx_line_t, the host's IndexLineHeader.
struct LineHeader
{
    int16_t x0_shres; // DIW x of the first pixel, in quarter lores pixels
    uint16_t count;   // pixels; 0 for a line with no window
    uint8_t px_shres; // quarter lores pixels a pixel: 4 lores, 2 hires, 1 superhires
    uint8_t flags;    // 1 playfield, 2 HAM, 4 dual playfield, 8 drawn
    int16_t gfx_y;
    uint16_t planes;
    uint16_t bplcon0;
};
static_assert(sizeof(LineHeader) == 12, "the host's IndexLineHeader");

struct Fetch
{
    uint16_t line, hpos;
    uint8_t plane, bytes;
    uint16_t bplcon0, bplcon1;
    uint16_t words[4];
};

struct Line
{
    bool fetched = false;
    uint16_t bplcon0 = 0, diwstrt = 0, diwstop = 0;
    int diwhigh = -1;
};

struct Frame
{
    std::vector<Fetch> fetches;
    std::vector<Line> lines;
    int line_count = 0; // lines in the frame
    bool whole = false; // a frame end closed it
    void clear()
    {
        fetches.clear();
        lines.assign(kLines, Line{});
        line_count = 0;
        whole = false;
    }
};
Frame g_frame[2]; // [0] filling, [1] the last whole frame

// The slot of each plane in its fetch unit (blitvis.cpp's tables), by resolution.
const int kSlotLores[8] = {7, 3, 5, 1, 6, 2, 4, 0};
const int kSlotHires[8] = {3, 1, 2, 0, 3, 1, 2, 0};
const int kSlotShres[8] = {1, 0, 1, 0, 1, 0, 1, 0};

int resolution(uint16_t bplcon0)
{
    return (bplcon0 & 0x0040) ? 2 : (bplcon0 & 0x8000) ? 1 : 0;
}

// Quarter lores pixels: BPLCON1's delay for the plane (odd planes PF1, even PF2; AGA's high
// bits add 16 lores pixels a step and its low ones a quarter).
int delay_shres(int plane, uint16_t bplcon1)
{
    const bool pf2 = (plane & 1) != 0;
    int lores = pf2 ? (bplcon1 >> 4) & 15 : bplcon1 & 15;
    int quarter = 0;
    if (aga_mode) {
        lores |= (pf2 ? (bplcon1 >> 14) & 3 : (bplcon1 >> 10) & 3) << 4;
        quarter = pf2 ? (bplcon1 >> 12) & 3 : (bplcon1 >> 8) & 3;
    }
    return lores * 4 + quarter;
}

// calchdiw() in drawing.cpp: the window's edges in quarter lores pixels.
void window(const Line& l, int res, int* start, int* stop)
{
    int hstrt = (l.diwstrt & 0xFF) << 2;
    int hstop = (l.diwstop & 0xFF) << 2;
    if (l.diwhigh >= 0 && ecs_denise) {
        hstrt |= ((l.diwhigh >> 5) & 1) << 10;
        hstop |= ((l.diwhigh >> 13) & 1) << 10;
    } else {
        hstop |= 0x100 << 2;
    }
    if (l.diwhigh >= 0 && aga_mode) {
        hstrt |= (l.diwhigh >> 3) & 3;
        hstop |= (l.diwhigh >> 11) & 3;
    }
    const int mask = (1 << (2 - res)) - 1;
    *start = hstrt & ~mask;
    *stop = hstop & ~mask;
}

} // namespace

void peekaboo_index_fetch(int plane, unsigned int pt, int hpos, int bytes)
{
    Frame& f = g_frame[0];
    const int line = int(pkl_beam_line());
    if (line < 0 || line >= kLines || plane < 0 || plane > 7) {
        return;
    }
    Fetch r{};
    r.line = uint16_t(line);
    r.hpos = uint16_t(hpos);
    r.plane = uint8_t(plane);
    r.bytes = uint8_t(std::clamp(bytes, 2, 8));
    r.bplcon0 = custom_storage[0x100 >> 1].value;
    r.bplcon1 = custom_storage[0x102 >> 1].value;
    const int words = r.bytes / 2;
    if (words > 1) {
        pt &= ~unsigned(r.bytes - 1); // as the fetch: fetch32 and fetch64 align the address
    }
    // The mask as bpldat_docopy() applies it: a plane switched off shows nothing.
    const bool shown = (debug_bpl_mask & (1 << plane)) != 0;
    for (int i = 0; i < words; i++) {
        r.words[i] = shown ? uint16_t(chipmem_wget_indirect(pt + unsigned(i) * 2)) : 0;
    }
    f.fetches.push_back(r);
    Line& l = f.lines[size_t(line)];
    if (!l.fetched) {
        l.fetched = true;
        l.bplcon0 = r.bplcon0;
        peekaboo_custom_diw(&l.diwstrt, &l.diwstop, &l.diwhigh);
    }
}

// The frame end: the frame fetched becomes the last whole one.
void pkl_index_frame_end(void)
{
    g_frame[0].line_count = std::clamp(maxvpos, 1, kLines);
    g_frame[0].whole = true;
    std::swap(g_frame[0], g_frame[1]);
    g_frame[0].clear();
}

void pkl_index_set(bool on)
{
    if (on == (peekaboo_index_on != 0)) {
        return;
    }
    if (on) {
        g_frame[0].clear();
        g_frame[1].clear();
        g_frame[0].fetches.reserve(65536);
        g_frame[1].fetches.reserve(65536);
    } else {
        g_frame[0] = Frame{};
        g_frame[1] = Frame{};
    }
    peekaboo_index_on = on ? 1 : 0;
    pkl_full_lines_update();
}

bool pkl_index_get(void)
{
    return peekaboo_index_on != 0;
}

// PKC_SNAP_INDEX_FRAME: the header, kLines line headers, kLines rows of colour indices.
PkcStatus pkl_index_frame(void* rec, size_t cap, size_t* needed)
{
    const size_t size = sizeof(PkcIndexFrame) + size_t(kLines) * sizeof(LineHeader) +
                        size_t(kLines) * kLineBytes;
    if (needed) {
        *needed = size;
    }
    if (!peekaboo_index_on) {
        return pkl_fail(PKC_E_STATE, "get_snapshot: the index capture is off");
    }
    const Frame& f = g_frame[1];
    if (!f.whole) {
        return pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no frame captured yet - run a frame");
    }
    if (!rec || cap < size) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    auto* out = static_cast<uint8_t*>(rec);
    PkcIndexFrame head{};
    head.size = sizeof(head);
    head.lines = kLines;
    head.line_header_size = sizeof(LineHeader);
    head.line_bytes = kLineBytes;
    head.line_shift = 0;
    memcpy(out, &head, sizeof(head));
    auto* headers = reinterpret_cast<LineHeader*>(out + sizeof(head));
    uint8_t* rows = out + sizeof(head) + size_t(kLines) * sizeof(LineHeader);
    memset(headers, 0, size_t(kLines) * sizeof(LineHeader));
    memset(rows, kNoPlayfield, size_t(kLines) * kLineBytes);

    std::vector<int> start(kLines, 0), px(kLines, 4);
    for (int y = 0; y < kLines; y++) {
        const Line& l = f.lines[size_t(y)];
        LineHeader& h = headers[y];
        h.gfx_y = int16_t(y);
        if (y < f.line_count) {
            h.flags = 8; // drawn
        }
        if (!l.fetched) {
            continue;
        }
        const int res = resolution(l.bplcon0);
        int win0 = 0, win1 = 0;
        window(l, res, &win0, &win1);
        px[size_t(y)] = 4 >> res;
        const int count = std::clamp((win1 - win0) / px[size_t(y)], 0, kLineBytes);
        h.flags = uint8_t(8 | (count > 0 ? 1 : 0) | ((l.bplcon0 & 0x0800) ? 2 : 0) |
                          ((l.bplcon0 & 0x0400) ? 4 : 0));
        h.x0_shres = int16_t(win0);
        h.count = uint16_t(count);
        h.px_shres = uint8_t(px[size_t(y)]);
        h.planes = uint16_t(((l.bplcon0 >> 12) & 7) | ((aga_mode && (l.bplcon0 & 0x10)) ? 8 : 0));
        h.bplcon0 = l.bplcon0;
        start[size_t(y)] = win0;
        memset(rows + size_t(y) * kLineBytes, 0, size_t(count)); // the window, before the planes
    }
    for (const Fetch& r : f.fetches) {
        const LineHeader& h = headers[r.line];
        if (!h.count) {
            continue;
        }
        const int res = resolution(r.bplcon0);
        const int unit = res == 0 ? 8 : res == 1 ? 4 : 2;
        const int slot = res == 0 ? kSlotLores[r.plane] : res == 1 ? kSlotHires[r.plane]
                                                                   : kSlotShres[r.plane];
        // blitvis.cpp's rule: the word shows 2 * unit + 1 lores pixels after its unit began.
        const int first =
            4 * (2 * (int(r.hpos) - kRgaLag - slot) + 2 * unit + 1) + delay_shres(r.plane, r.bplcon1);
        const int step = h.px_shres;
        const int win0 = start[r.line];
        uint8_t* row = rows + size_t(r.line) * kLineBytes;
        const uint8_t bit = uint8_t(1u << r.plane);
        for (int w = 0; w < r.bytes / 2; w++) {
            const uint16_t word = r.words[w];
            if (!word) {
                continue;
            }
            for (int b = 0; b < 16; b++) {
                if (!(word & (0x8000u >> b))) {
                    continue;
                }
                const int x = first + (w * 16 + b) * step;
                if (x < win0) {
                    continue;
                }
                const int i = (x - win0) / step;
                if (i < h.count) {
                    row[i] |= bit;
                }
            }
        }
    }
    return PKC_OK;
}
