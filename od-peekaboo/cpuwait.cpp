/*
 * cpuwait.cpp - PKC_STREAM_CPU_WAIT and PKC_SNAP_CPU_WAIT_FRAME (the second run's part E): which
 * DMA the cycle-exact CPU waited for, PuAE's adm_cw_frame_t (patch 1490) byte for byte.
 *
 * custom.cpp's dma_cycle() goes round its loop once for each colour clock the CPU waits for the
 * chip bus, while the slot's RGA buffer is allocated (read_rga_out()->alloc), its type the
 * CYCLE_* bits of whoever holds it. PEEKABOO_HOOK(cpu_wait, type) in that loop charges the clock
 * here, to the owner, the line and colour clock (PuAE's numbering, pkl_beam_line), the kind of
 * access (PEEKABOO_HOOK(cpu_wait_read, mode) / (cpu_wait_write) before each dma_cycle() call) and
 * the waiting instruction; PEEKABOO_HOOK(cpu_wait_done) after the loop counts the access. The
 * hooks are inline (peekaboo_hooks.h) and test peekaboo_cw_on first, so with the stream off they
 * cost a load and a branch. One frame accumulates while the one before is kept whole; they swap
 * at the frame start (pkl_cpu_wait_frame_start, from peekaboo_hook_frame_start).
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <cstring>

int peekaboo_cw_on = 0;
int peekaboo_cw_kind = 1;

namespace {

constexpr int kLines = 320;
constexpr int kHpos = 232;
constexpr int kPcs = 1024;
constexpr int kOwners = 16;

// PuAE's adm_cw_frame_t (1490), as the host's cpuwait::RawFrame reads it.
struct Frame
{
    uint32_t size;
    uint32_t frame;
    uint32_t complete;
    uint32_t lines;
    uint32_t accesses;
    uint32_t waited;
    uint32_t wait_cck;
    uint32_t kind_cck[4];
    uint32_t owner_cck[kOwners];
    uint32_t pc_used;
    uint32_t pc_other_cck;
    uint32_t pc[kPcs];
    uint32_t pc_cck[kPcs];
    uint16_t line_cck[kLines];
    uint8_t map[kLines * kHpos];
};
static_assert(sizeof(Frame) == 83188, "PuAE's adm_cw_frame_t");

Frame g_buf[2];
int g_live = 0;
bool g_have_done = false;
uint32_t g_pending = 0; // this access's waits so far

void begin(Frame& f)
{
    memset(&f, 0, sizeof(f));
    f.size = uint32_t(sizeof(f));
    f.frame = uint32_t(vsync_counter);
}

// PuAE's owner codes: 1 bitplane, 2 refresh, 3 strobe, 4 disk, 5 audio, 6 sprite, 7 Copper,
// 8 blitter, 9 blitter with BLTPRI set, 10 other DMA, 11 CPU, 15 unknown.
uint8_t owner(unsigned int type)
{
    if (type & (CYCLE_BITPLANE | CYCLE_UHRESBPL)) {
        return 1;
    }
    if (type & CYCLE_REFRESH) {
        return 2;
    }
    if (type & CYCLE_STROBE) {
        return 3;
    }
    if (type & CYCLE_DISK) {
        return 4;
    }
    if (type & CYCLE_AUDIO) {
        return 5;
    }
    if (type & (CYCLE_SPRITE | CYCLE_UHRESSPR)) {
        return 6;
    }
    if (type & CYCLE_COPPER) {
        return 7;
    }
    if (type & CYCLE_BLITTER) {
        return (dmacon & DMA_BLITPRI) ? 9 : 8;
    }
    if (type & CYCLE_CPU) {
        return 11;
    }
    return 15;
}

} // namespace

void peekaboo_cw_wait(unsigned int type)
{
    const uint8_t o = owner(type);
    if (peekaboo_ft_live && (o == 8 || o == 9)) {
        pkl_ft_bus_stall(regs.instruction_pc); // frame timing: kept off the bus by the blitter
    }
    if (!peekaboo_cw_on) {
        return;
    }
    Frame& f = g_buf[g_live];
    const uint32_t line = pkl_beam_line();
    const int hpos = current_hpos();
    f.wait_cck++;
    f.owner_cck[o]++;
    f.kind_cck[peekaboo_cw_kind & 3]++;
    g_pending++;
    if (line < uint32_t(kLines)) {
        f.line_cck[line]++;
        if (hpos >= 0 && hpos < kHpos) {
            f.map[line * kHpos + hpos] = o;
        }
    }
    const uint32_t key = uint32_t(regs.instruction_pc) + 1;
    uint32_t i = (uint32_t(regs.instruction_pc) * 2654435761u) >> 22; // 10 bits, as PuAE's
    for (int probe = 0; probe < 32; probe++, i = (i + 1) & (kPcs - 1)) {
        if (f.pc[i] == key) {
            f.pc_cck[i]++;
            return;
        }
        if (f.pc[i] == 0) {
            if (f.pc_used >= kPcs * 3 / 4) {
                break;
            }
            f.pc[i] = key;
            f.pc_cck[i] = 1;
            f.pc_used++;
            return;
        }
    }
    f.pc_other_cck++;
}

void peekaboo_cw_access(void)
{
    Frame& f = g_buf[g_live];
    f.accesses++;
    if (g_pending) {
        f.waited++;
        g_pending = 0;
    }
}

void pkl_cpu_wait_frame_start(void)
{
    if (!peekaboo_cw_on) {
        return;
    }
    Frame& f = g_buf[g_live];
    f.complete = 1;
    f.lines = uint32_t(current_maxvpos());
    g_live ^= 1;
    g_have_done = true;
    begin(g_buf[g_live]);
}

void pkl_cpu_wait_enable(bool on)
{
    if (on && !peekaboo_cw_on) {
        g_live = 0;
        g_have_done = false;
        g_pending = 0;
        begin(g_buf[0]);
    }
    peekaboo_cw_on = on ? 1 : 0;
}

// bit 0 collecting, bit 1 a whole frame is ready, bit 2 the CPU is cycle-exact (else dma_cycle()
// never waits and nothing is collected): PuAE's adm_get_cpu_wait_state.
uint32_t pkl_cpu_wait_state(void)
{
    return (peekaboo_cw_on ? 1u : 0u) | (g_have_done ? 2u : 0u) |
           (currprefs.cpu_memory_cycle_exact ? 4u : 0u);
}

PkcStatus pkl_cpu_wait_frame(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (index > 1) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: no such index");
    }
    if (needed) {
        *needed = sizeof(Frame);
    }
    if (!rec || cap < sizeof(Frame)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    if (!peekaboo_cw_on || (index == 0 && !g_have_done)) {
        return pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no CPU wait frame recorded");
    }
    const Frame& f = index == 1 ? g_buf[g_live] : g_buf[g_live ^ 1];
    memcpy(rec, &f, sizeof(f));
    if (index == 1) {
        Frame* o = static_cast<Frame*>(rec);
        o->complete = 0;
        o->lines = pkl_beam_line() + 1;
    }
    return PKC_OK;
}
