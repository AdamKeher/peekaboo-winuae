/*
 * palvis.cpp - Peekaboo's core: the palette chart, PKC_KNOB_PALETTE_VIS (phase 5 part J,
 * core-api.md F43; PuAE's adm_palette_vis.inc, from ENGINE9000's drawing_applyPaletteVisToScanline
 * by alpine9000, GPL-2).
 *
 * While it is on, each line's playfield is a left-to-right ramp through every pen its depth
 * addresses: x is the pen, y the line, so each copper colour change, fade or raster bar shows
 * as a change down the columns. Sprites still draw on top, and HAM still decodes, as on PuAE:
 * only the bitplane data is replaced, where Denise copies it to its shifters (drawing.cpp's
 * bpldat_docopy(), the bpl_copy hook) - after BPLxDAT, before the pixels. Each plane's bits are
 * placed by where its shifter loads them (the first colour clock on its BPLCON1 delay) so a
 * scrolled or odd/even-scrolled playfield is still one ramp.
 *
 * In dual playfield each pen is put in the playfield it belongs to (bit i of the pen at bit 2i
 * for playfield 1, 2i + 1 for playfield 2), so Denise's own lookup resolves it; pen 0, which is
 * clear in both, is one column.
 *
 * The fast line path (a machine that isn't cycle-exact, a line that repeats the field before)
 * doesn't run Denise's copy; while the chart is on there are no fast lines (api.cpp).
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "custom.h"
#include "debug.h"

#include "peekaboo_hooks.h"
#include "layer.h"

#include <algorithm>
#include <cstdint>

int peekaboo_palette_vis_on = 0;

namespace {

// Where the shifter's first pixel shows, after the colour clock it loads on: measured on
// Kickstart 1.3's picture (NativeCore.ThePaletteChartIsARampAcrossTheWindow).
constexpr int kLoadToPixel = 1; // lores pixels

uint8_t encode_dual(int pen, int playfield)
{
    uint8_t encoded = 0;
    for (int bit = 0, out = playfield; bit < 4 && out < 8; bit++, out += 2) {
        if (pen & (1 << bit)) {
            encoded = uint8_t(encoded | (1u << out));
        }
    }
    return encoded;
}

} // namespace

// The pen the chart has at x, in quarter lores pixels, for a window [start, start + width).
static uint8_t chart_pen(int x, int start, int width, int planes, bool dual)
{
    if (dual) {
        const int pf1 = 1 << ((planes + 1) / 2), pf2 = 1 << (planes / 2);
        const int columns = pf1 + pf2 - 1;
        const int c = std::clamp(int((int64_t(x - start) * columns) / width), 0, columns - 1);
        if (c == 0) {
            return 0;
        }
        return c < pf1 ? encode_dual(c, 0) : encode_dual(c - pf1 + 1, 1);
    }
    const int colours = 1 << planes;
    return uint8_t(std::clamp(int((int64_t(x - start) * colours) / width), 0, colours - 1));
}

void peekaboo_palette_vis_copy(unsigned int* dat, unsigned long long* dat64, int hcounter,
                               int hstrt, int hstop, int res, int planes, bool dual,
                               const int* shift, int shift_mask)
{
    const int width = hstop - hstrt; // quarter lores pixels
    planes = std::min(planes, aga_mode ? 8 : 6);
    if (width <= 0 || planes <= 0) {
        return;
    }
    const int step = 4 >> res; // quarter lores pixels a pixel
    const int bits = aga_mode ? 64 : 16;
    for (int p = 0; p < planes; p++) {
        // The shifter loads at the first colour clock whose low bits are the plane's delay.
        const int load = hcounter + ((shift[p & 1] - hcounter) & shift_mask);
        const int x0 = (load + kLoadToPixel) * 4;
        uint64_t word = 0;
        for (int b = 0; b < bits; b++) {
            if (chart_pen(x0 + b * step, hstrt, width, planes, dual) & (1 << p)) {
                word |= uint64_t(1) << (bits - 1 - b);
            }
        }
        if (aga_mode) {
            dat64[p] = word;
        } else {
            dat[p] = (unsigned int)word;
        }
    }
}

// A machine that isn't cycle-exact draws a line that repeats the field before by the fast line
// path (custom.cpp, display_optimizations full or partial): no bitplane fetches, no Denise. The
// index frame's fetches, the palette chart's copy and the bitplane mask's would miss it, so
// while one is on the optimisations are off (none), and back as they were after.
void pkl_full_lines_update(void)
{
    static int saved = -1; // what they were before, -1 while not overridden
    const bool need = peekaboo_index_on || peekaboo_palette_vis_on || debug_bpl_mask != 0xff;
    if (need && currprefs.cs_optimizations != DISPLAY_OPTIMIZATIONS_NONE) {
        saved = currprefs.cs_optimizations;
        currprefs.cs_optimizations = changed_prefs.cs_optimizations = DISPLAY_OPTIMIZATIONS_NONE;
    } else if (!need && saved >= 0) {
        if (currprefs.cs_optimizations == DISPLAY_OPTIMIZATIONS_NONE) {
            currprefs.cs_optimizations = changed_prefs.cs_optimizations = saved;
        }
        saved = -1;
    }
}

void pkl_palette_vis_set(bool on)
{
    peekaboo_palette_vis_on = on ? 1 : 0;
    pkl_full_lines_update();
}

bool pkl_palette_vis_get(void)
{
    return peekaboo_palette_vis_on != 0;
}
