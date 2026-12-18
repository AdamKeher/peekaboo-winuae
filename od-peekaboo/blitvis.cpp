/*
 * blitvis.cpp - the blitter visualisation, PKC_STREAM_BLIT_VIS and PKC_SNAP_BLITTER_VIS_STATS
 * (PuAE's adm_blitvis.c and 0970-0990, from alpine9000's engine9000), the third run's part D2.
 *
 * PuAE's rule, kept: each word the blitter writes stamps its chip RAM word with the blit's id
 * (PKC_STREAM_BLIT's blit_id); the first bitplane fetch of a stamped word takes the stamp, so a
 * word is shown once per write, and tags the word's 16 pixels where the fetch puts them. At the
 * frame end the picture's tagged pixels become spans {x, y, x_end (inclusive), blit_id}, a row's
 * runs of one blit, in picture coordinates (PkcFrame's window).
 *
 * Where a word's pixels go: PuAE tags in its fetch and projects in its line-to-screen decode.
 * WinUAE 6's Denise draws by more than one path (per cycle, a fast line path, a queue), so the
 * fork works the place out at the fetch instead, from the slot the DMA took: the fetch unit
 * starts at the slot less the plane's place in it (lores 8 colour clocks, BPL1 last; hires 4;
 * superhires 2), the unit's word shows a unit later, one lores pixel on (lores pixel = 2 * cck +
 * 2 * unit + 1: DDFSTRT $38 shows at DIWSTRT $81; the slot is 4 colour clocks before the one the
 * hook is given, kRgaLag, measured against PuAE), plus the plane's BPLCON1 delay (odd planes
 * PF1, even PF2, in lores pixels), cut to the display window (DIWSTRT/DIWSTOP's low bytes, OCS).
 * AGA's fetch modes and its finer scroll are not modelled: there the spans can be off by a word.
 *
 * The hooks: custom.cpp's bitplane fetch (one line, inline and flag-tested in peekaboo_hooks.h),
 * blit_chipmem_agnus_wput()'s blit_write (the stamp, beside the blit stream's words), the frame
 * end (api.cpp) and a restore (state.cpp drops the stamps, as PuAE).
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <algorithm>
#include <cstring>
#include <vector>

int peekaboo_blitvis_on = 0;

namespace {

constexpr int kGridW = 2048; // the widest picture: superhires 1440
constexpr int kGridH = 640;  // the tallest: interlaced PAL 574
constexpr size_t kMaxSpans = 65536;
constexpr int kRgaLag = 4; // colour clocks from a fetch's slot to handle_rga_out()

std::vector<uint32_t> g_word_blit;   // per chip RAM word: the blit that last wrote it
std::vector<uint8_t> g_word_taken;   // its stamp was shown
std::vector<uint32_t> g_grid;        // this frame's picture: a blit id a pixel
std::vector<int> g_minx, g_maxx;     // per row, what was marked
std::vector<PkcBlitVisSpan> g_spans; // the last frame's
uint32_t g_writes = 0, g_tags = 0;   // this frame's
uint32_t g_writes_last = 0, g_tags_last = 0;
uint32_t g_generation = 0;

uint16_t custom_reg(int reg) { return custom_storage[(reg & 0x1fe) >> 1].value; }

size_t chip_words() { return size_t(chipmem_bank.mask) / 2 + 1; }

void reset_map()
{
    std::fill(g_word_blit.begin(), g_word_blit.end(), 0u);
    std::fill(g_word_taken.begin(), g_word_taken.end(), uint8_t(0));
    std::fill(g_grid.begin(), g_grid.end(), 0u);
    std::fill(g_minx.begin(), g_minx.end(), -1);
    std::fill(g_maxx.begin(), g_maxx.end(), -1);
    g_spans.clear();
    g_writes = g_tags = 0;
}

void free_map()
{
    std::vector<uint32_t>().swap(g_word_blit);
    std::vector<uint8_t>().swap(g_word_taken);
    std::vector<uint32_t>().swap(g_grid);
    std::vector<int>().swap(g_minx);
    std::vector<int>().swap(g_maxx);
    std::vector<PkcBlitVisSpan>().swap(g_spans);
}

// The stamp's slot for a chip RAM address, or -1.
long word_index(uaecptr addr)
{
    const size_t i = size_t((addr & chipmem_bank.mask) >> 1);
    return i < g_word_blit.size() ? long(i) : -1;
}

void mark(int y, int x0, int x1, uint32_t id)
{
    if (y < 0 || y >= kGridH) {
        return;
    }
    x0 = std::max(x0, 0);
    x1 = std::min(x1, kGridW);
    if (x1 <= x0) {
        return;
    }
    uint32_t* row = g_grid.data() + size_t(y) * kGridW;
    for (int x = x0; x < x1; x++) {
        row[x] = id;
    }
    if (g_minx[y] < 0 || x0 < g_minx[y]) {
        g_minx[y] = x0;
    }
    if (x1 - 1 > g_maxx[y]) {
        g_maxx[y] = x1 - 1;
    }
}

} // namespace

void peekaboo_blitvis_stamp(unsigned int addr)
{
    const long i = word_index(addr);
    if (i < 0) {
        return;
    }
    g_word_blit[size_t(i)] = pkl_blit_current_id();
    g_word_taken[size_t(i)] = 0;
    g_writes++;
}

void peekaboo_blitvis_fetch(int plane, unsigned int pt, int hpos, int bytes)
{
    if (g_grid.empty() || plane < 0 || plane > 7) {
        return;
    }
    const int words = std::max(1, bytes / 2);
    if (bytes > 2) {
        pt &= ~unsigned(bytes - 1); // as the fetch: fetch32 and fetch64 align the address
    }
    bool placed = false;
    PkcFrame frame{};
    int start = 0, word_shres = 0, win0 = 0, win1 = 0, y = 0, rows = 1;
    for (int i = 0; i < words; i++) {
        const long w = word_index(pt + unsigned(i) * 2);
        if (w < 0 || !g_word_blit[size_t(w)] || g_word_taken[size_t(w)]) {
            continue;
        }
        g_word_taken[size_t(w)] = 1;
        g_tags++;
        if (!placed) {
            // Where this fetch's words show: worked out at the first stamped word.
            placed = true;
            pkl_frame_window(&frame);
            const uint16_t bplcon0 = custom_reg(0x100);
            const int res = (bplcon0 & 0x8000) ? 1 : (bplcon0 & 0x0040) ? 2 : 0;
            static const int kSlotLores[8] = {7, 3, 5, 1, 6, 2, 4, 0};
            static const int kSlotHires[8] = {3, 1, 2, 0, 3, 1, 2, 0};
            static const int kSlotShres[8] = {1, 0, 1, 0, 1, 0, 1, 0};
            const int unit = res == 0 ? 8 : res == 1 ? 4 : 2;
            const int slot = res == 0   ? kSlotLores[plane]
                             : res == 1 ? kSlotHires[plane]
                                        : kSlotShres[plane];
            const uint16_t bplcon1 = custom_reg(0x102);
            const int delay = (plane & 1) ? (bplcon1 >> 4) & 15 : bplcon1 & 15;
            // Superhires pixels (4 to a lores pixel) from here on. The colour clock
            // handle_rga_out() gives is kRgaLag after the slot's: measured against PuAE's spans,
            // the same in lores, hires and scrolled.
            start = 4 * (2 * (hpos - kRgaLag - slot) + 2 * unit + 1 + delay);
            word_shres = 16 << (2 - res);
            const uint16_t diwstrt = custom_reg(0x08e), diwstop = custom_reg(0x090);
            win0 = 4 * (diwstrt & 0xff);
            win1 = 4 * ((diwstop & 0xff) | 0x100);
            rows = std::max(1, int(frame.line_rows));
            y = (int(pkl_beam_line()) - int(frame.window_y)) * rows;
        }
        if (frame.width == 0 || frame.pixel_shres == 0 || y < 0 || y >= int(frame.height)) {
            continue; // no picture yet, or a line outside it
        }
        const int ps = int(frame.pixel_shres), wx = int(frame.window_x);
        int s0 = start + i * word_shres, s1 = s0 + word_shres;
        s0 = std::max(s0, win0);
        s1 = std::min(s1, win1);
        if (s1 <= s0) {
            continue;
        }
        const int x0 = (s0 - wx) / ps;
        const int x1 = std::min((s1 - wx + ps - 1) / ps, int(frame.width));
        for (int r = 0; r < rows && y + r < int(frame.height); r++) {
            mark(y + r, x0, x1, g_word_blit[size_t(w)]);
        }
    }
}

// The frame's pixels become its spans, each row's runs of one blit; the counts move on.
void pkl_blitvis_frame_end(void)
{
    if (g_grid.empty()) {
        return;
    }
    if (g_word_blit.size() != chip_words()) {
        g_word_blit.assign(chip_words(), 0u); // the machine's chip RAM changed
        g_word_taken.assign(chip_words(), uint8_t(0));
    }
    g_spans.clear();
    for (int y = 0; y < kGridH; y++) {
        const int start = g_minx[y], end = g_maxx[y];
        if (start < 0 || end < start) {
            continue;
        }
        uint32_t* row = g_grid.data() + size_t(y) * kGridW;
        for (int x = start; x <= end; x++) {
            const uint32_t id = row[x];
            if (!id) {
                continue;
            }
            int span_end = x;
            while (span_end + 1 <= end && row[span_end + 1] == id) {
                span_end++;
            }
            if (g_spans.size() < kMaxSpans) {
                PkcBlitVisSpan s{};
                s.x = uint16_t(x);
                s.y = uint16_t(y);
                s.x_end = uint16_t(span_end);
                s.blit_id = id;
                g_spans.push_back(s);
            }
            x = span_end;
        }
        memset(row + start, 0, size_t(end - start + 1) * sizeof(uint32_t));
        g_minx[y] = g_maxx[y] = -1;
    }
    g_writes_last = g_writes;
    g_tags_last = g_tags;
    g_writes = g_tags = 0;
}

void pkl_blitvis_enable(bool on)
{
    if (on) {
        g_word_blit.assign(chip_words(), 0u);
        g_word_taken.assign(chip_words(), uint8_t(0));
        g_grid.assign(size_t(kGridW) * kGridH, 0u);
        g_minx.assign(kGridH, -1);
        g_maxx.assign(kGridH, -1);
        reset_map();
        peekaboo_blitvis_on = 1;
    } else {
        peekaboo_blitvis_on = 0;
        free_map();
    }
}

// A restore replaces memory wholesale: its stamps describe nothing (PuAE's).
void pkl_blitvis_restored(void)
{
    if (peekaboo_blitvis_on) {
        reset_map();
    }
}

// As PuAE's: the map is emptied when on (its stream_config again), and the generation moves.
void pkl_blitvis_clear(void)
{
    if (peekaboo_blitvis_on) {
        reset_map();
    }
    g_generation++;
}

PkcStatus pkl_blitvis_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t count = g_spans.size();
    const uint64_t skip = *cursor;
    const uint64_t n = count > skip ? std::min<uint64_t>(count - skip, cap) : 0;
    if (n) {
        memcpy(records, g_spans.data() + skip, size_t(n) * sizeof(PkcBlitVisSpan));
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(PkcBlitVisSpan);
        info->count = uint32_t(n);
        info->flags = 0;
        info->first = 0;
        info->next = *cursor;
        info->lost = 0;
        info->generation = g_generation;
        info->extra = 0;
    }
    return PKC_OK;
}

void pkl_blitvis_stats(PkcBlitterVisStats* out)
{
    out->enabled = peekaboo_blitvis_on;
    out->writes = int32_t(g_writes_last);
    out->tags = int32_t(g_tags_last);
    out->spans = int32_t(g_spans.size());
}
