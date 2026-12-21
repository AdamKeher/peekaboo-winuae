/*
 * dma.cpp - PKC_SNAP_DMA_RECORD and PKC_KNOB_DEBUG_DMA (the second run's part E): PuAE's table of
 * DMA slots, made from WinUAE's own DMA record.
 *
 * WinUAE records a slot a colour clock while debug_dma is on (custom.cpp's inc_cck ->
 * debug.cpp's record_dma_next_cycle), into one ring of 300,000 records, about four PAL frames,
 * each with its line and colour clock. The host wants PuAE's: per frame a table of
 * [line][colour clock] records in PuAE's struct dma_rec layout (80 bytes), index 0 the last
 * whole frame, 1 the one filling, valid until the next run. So at the first ask after a run the
 * ring is walked back from the newest record, a frame ending where the line number goes up
 * (going back over a frame start), and each record is put in its place in PuAE's terms: the
 * type codes WinUAE added (UHRES bitplane and sprite, CONFLICT moved to 11, DIW, DDF), the event
 * bits PuAE keeps elsewhere (LOL, LOF; IPL, IPL sample and copper use in evt2), and the edges of
 * horizontal sync, blanking and the display window, which WinUAE keeps as levels.
 *
 * debug_dma is 1 here, never more: 2 and up also draw WinUAE's DMA overlay into the picture.
 * The Denise thread writes its events into the records, so its queue is flushed first.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "custom.h"
#include "debug.h"

#include "layer.h"
#include "peekaboo_core.h"

#include <algorithm>
#include <cstring>
#include <vector>

extern void draw_denise_line_queue_flush(void);
// debug.cpp's Peekaboo block: the ring, its length, and the record it fills next.
struct dma_rec* peekaboo_dma_record(int* count, int* next);

namespace {

// PuAE's struct dma_rec (sources/src/include/debug.h), as the host's DmaSlotRecord reads it.
struct PuaeDmaRec
{
    int hpos, vpos;
    int dhpos;
    uint16_t reg;
    uint64_t dat;
    uint16_t size;
    uint32_t addr;
    uint32_t evt, evt2;
    uint32_t evtdata;
    bool evtdataset;
    int16_t type;
    uint16_t extra;
    int8_t intlev, ipl, ipl2;
    uint16_t cf_reg, cf_dat, cf_addr;
    int ciareg;
    int ciamask;
    bool ciarw;
    int ciaphase;
    uint16_t ciavalue;
    bool end;
};
static_assert(sizeof(PuaeDmaRec) == 80, "PuAE's struct dma_rec");

constexpr int kCols = 288;   // PuAE's NR_DMA_REC_HPOS
constexpr int kLines = 1000; // PuAE's NR_DMA_REC_VPOS

// PuAE's DMA_EVENT_* that WinUAE numbers differently or keeps elsewhere.
constexpr uint32_t kPuaeLof = 0x00040000;
constexpr uint32_t kPuaeLol = 0x00080000;
constexpr uint32_t kPuaeHbs = 0x00100000;
constexpr uint32_t kPuaeHbe = 0x00200000;
constexpr uint32_t kPuaeHdiws = 0x00400000;
constexpr uint32_t kPuaeHdiwe = 0x00800000;
constexpr uint32_t kPuaeHss = 0x02000000;
constexpr uint32_t kPuaeHse = 0x04000000;
constexpr uint32_t kPuaeEvt2Ipl = 1, kPuaeEvt2IplSample = 2, kPuaeEvt2CopperUse = 4;
// Bits both number alike: 1-128, 512-32768 (256 is WinUAE's COPPERWAKE2, PuAE's NOONEGETS);
// the CIAs' interrupts, the CPU's STOP, STOP with IPL, and instruction start.
constexpr uint32_t kSameBits = 0x0000FEFFu | 0x08000000u | 0x10000000u | 0x20000000u |
                               0x40000000u | 0x80000000u;

struct Table
{
    std::vector<PuaeDmaRec> recs;
    int next = -1;           // the ring's position it was made at
    uint32_t vsync = 0;      // and the frame
    bool whole = false;
    int lo = 0, hi = -1;     // the lines records were written to since the table was cleared
};
Table g_table[2];

int16_t puae_type(int type)
{
    switch (type) {
    case DMARECORD_REFRESH:
    case DMARECORD_CPU:
    case DMARECORD_COPPER:
    case DMARECORD_AUDIO:
    case DMARECORD_BLITTER:
    case DMARECORD_BITPLANE:
    case DMARECORD_SPRITE:
    case DMARECORD_DISK:
        return int16_t(type);
    case DMARECORD_UHRESBPL:
        return DMARECORD_BITPLANE;
    case DMARECORD_UHRESSPR:
        return DMARECORD_SPRITE;
    case DMARECORD_CONFLICT:
        return 9; // PuAE's DMARECORD_CONFLICT
    default:
        return 0; // nothing, or WinUAE's DIW and DDF markers
    }
}

bool denise(const dma_rec& r, uint32_t bit)
{
    const uint32_t e = r.denise_evt[0];
    return !(e & DENISE_EVENT_UNKNOWN) && (e & bit);
}

// A table with nothing in it. Only the lines written since the last clear are cleared again,
// each from a cleared line: the whole table, 288 x 1000 records of 80 bytes, cleared twice a
// build, was 35% of the host's thread at 1x with the Debugger's windows open (a PAL frame
// writes 313 lines of each; perf-pass-2026-12.md).
void clear(Table& t)
{
    static const std::vector<PuaeDmaRec> s_blank_line = [] {
        std::vector<PuaeDmaRec> line(kCols);
        for (PuaeDmaRec& d : line) {
            memset(&d, 0, sizeof(d));
            d.reg = 0xFFFF;
            d.hpos = -1;
            d.cf_reg = 0xFFFF;
            d.addr = 0xFFFFFFFF;
        }
        return line;
    }();
    if (t.recs.size() != size_t(kCols) * kLines) {
        t.recs.resize(size_t(kCols) * kLines);
        t.lo = 0;
        t.hi = kLines - 1;
    }
    for (int line = t.lo; line <= t.hi; line++) {
        memcpy(t.recs.data() + size_t(line) * kCols, s_blank_line.data(),
               sizeof(PuaeDmaRec) * kCols);
    }
    t.lo = kLines;
    t.hi = -1;
}

// `older` is the record a colour clock before `s`, or null: the edges PuAE marks. `line` is the
// line PuAE numbers it by (build()).
void convert(const dma_rec& s, const dma_rec* older, int line, PuaeDmaRec& d)
{
    d.hpos = s.hpos;
    d.vpos = line;
    d.dhpos = s.dhpos[0];
    d.reg = s.reg;
    d.dat = s.dat;
    d.size = s.size;
    d.addr = s.addr;
    d.evt = s.evt & kSameBits;
    if (s.evt & DMA_EVENT_LOL) {
        d.evt |= kPuaeLol;
    }
    if (s.evt & DMA_EVENT_LOF) {
        d.evt |= kPuaeLof;
    }
    if (older) {
        if (s.hs && !older->hs) {
            d.evt |= kPuaeHss;
        } else if (!s.hs && older->hs) {
            d.evt |= kPuaeHse;
        }
        const bool hb = denise(s, DENISE_EVENT_HB), hb0 = denise(*older, DENISE_EVENT_HB);
        if (hb && !hb0) {
            d.evt |= kPuaeHbs;
        } else if (!hb && hb0) {
            d.evt |= kPuaeHbe;
        }
        const bool diw = denise(s, DENISE_EVENT_HDIW), diw0 = denise(*older, DENISE_EVENT_HDIW);
        if (diw && !diw0) {
            d.evt |= kPuaeHdiws;
        } else if (!diw && diw0) {
            d.evt |= kPuaeHdiwe;
        }
    }
    d.evt2 = ((s.evt & DMA_EVENT_IPL) ? kPuaeEvt2Ipl : 0) |
             ((s.evt & DMA_EVENT_IPLSAMPLE) ? kPuaeEvt2IplSample : 0) |
             ((s.evt & DMA_EVENT_COPPERUSE) ? kPuaeEvt2CopperUse : 0);
    d.evtdata = s.evtdata;
    d.evtdataset = s.evtdataset;
    d.type = puae_type(s.type);
    d.extra = s.extra;
    d.intlev = s.intlev;
    d.ipl = s.ipl;
    d.ipl2 = s.ipl2;
    d.cf_reg = s.cf_reg;
    d.cf_dat = s.cf_dat;
    d.cf_addr = s.cf_addr;
    d.ciareg = s.ciareg;
    d.ciamask = s.ciamask;
    d.ciarw = s.ciarw;
    d.ciaphase = s.ciaphase;
    d.ciavalue = s.ciavalue;
    d.end = s.end;
}

// Both tables from the ring, newest record back: frame 0 (index 1, filling) until the line
// number goes up, then frame 1 (index 0, the last whole one) until it goes up again. WinUAE
// steps vpos at colour clock 1, so a clock 0 record has the line before's number; PuAE's clock
// 0 starts the new line, so it takes the line of the record after it (pkl_beam_line, F45).
void build(const dma_rec* ring, int count, int next)
{
    clear(g_table[0]);
    clear(g_table[1]);
    g_table[0].whole = false;
    int frame = 0;
    int i = (next + count - 1) % count;
    const dma_rec* newer = nullptr;
    int newer_line = -1;
    PuaeDmaRec* newer_dst = nullptr;
    const int top = ring[i].frame;
    for (int n = 0; n < count - 1; n++, i = (i + count - 1) % count) {
        const dma_rec& r = ring[i];
        if (r.hpos < 0 || r.frame > top || top - r.frame > 3) {
            break; // never filled, or left from an earlier time debug_dma was on
        }
        if (newer && r.tick >= newer->tick) {
            break;
        }
        int line = r.vpos[0];
        if (r.hpos == 0) {
            line = newer ? newer_line : int(pkl_beam_line());
        }
        if (newer && line > newer_line && ++frame == 2) {
            g_table[0].whole = true;
        }
        if (newer_dst) {
            convert(*newer, &r, newer_line, *newer_dst); // its edges, now the one before is known
        }
        if (frame >= 2) {
            break;
        }
        newer = &r;
        newer_line = line;
        newer_dst = nullptr;
        if (line >= 0 && line < kLines && r.hpos >= 0 && r.hpos < kCols) {
            Table& t = g_table[frame == 0 ? 1 : 0];
            t.lo = std::min(t.lo, line);
            t.hi = std::max(t.hi, line);
            newer_dst = &t.recs[size_t(line) * kCols + r.hpos];
            convert(r, nullptr, line, *newer_dst);
        }
    }
}

} // namespace

PkcStatus pkl_dma_record(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (index > 1) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: no such index");
    }
    if (needed) {
        *needed = sizeof(PkcDmaRecordRef);
    }
    if (!rec || cap < sizeof(PkcDmaRecordRef)) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: the record is too small");
    }
    int count = 0, next = 0;
    const dma_rec* ring = peekaboo_dma_record(&count, &next);
    if (!debug_dma || !ring || count < 2) {
        return pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no DMA record (debug_dma is off)");
    }
    if (g_table[1].next != next || g_table[1].vsync != vsync_counter) {
        draw_denise_line_queue_flush(); // the Denise thread writes its events into the records
        build(ring, count, next);
        g_table[0].next = g_table[1].next = next;
        g_table[0].vsync = g_table[1].vsync = vsync_counter;
    }
    if (index == 0 && !g_table[0].whole) {
        return pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no whole frame in the DMA record yet");
    }
    PkcDmaRecordRef ref{};
    ref.size = sizeof(PkcDmaRecordRef);
    ref.records = g_table[index].recs.data();
    ref.record_size = sizeof(PuaeDmaRec);
    ref.hpos = kCols;
    ref.vpos = kLines;
    ref.lines = g_table[index].hi + 1; // the host's walks stop there (clear() keeps the rest empty)
    memcpy(rec, &ref, sizeof(ref));
    return PKC_OK;
}

// PKC_KNOB_DEBUG_DMA: on makes the ring (record_dma_reset) and records, at 1 only.
void pkl_dma_set(int64_t mode)
{
    if (mode) {
        record_dma_reset(1);
        debug_dma = 1;
    } else {
        debug_dma = 0;
    }
}

int64_t pkl_dma_get(void)
{
    return debug_dma ? 1 : 0;
}
