/*
 * rev.cpp - phase 2 group 8: reverse execution's positions (PuAE's 1530).
 *
 * A position is how many instructions the CPU has run. WinUAE 6.1 counts them already:
 * regs.instruction_cnt goes up once an instruction is done, in both 68000 loops (m68k_run_1,
 * m68k_run_1_ce) and the 020+ ones but m68k_run_2 and the JIT. It also counts STOP's idle: a CPU
 * in STOP re-dispatches the STOP opcode, four cycles at a time, until an interrupt ends the wait
 * (op_4e72 -> do_cycles_stop(4) -> m68k_setstopped). PuAE's count leaves that out, so this one
 * does too: m68k_setstopped's inline hook counts the re-dispatches (the CPU was in STOP before
 * it), and a position is the instructions less those. Nothing runs per instruction for it.
 *
 * regs.instruction_cnt is a 32-bit int: the 64-bit position is a base plus what both counters
 * moved since it was taken, and the base moves up at every frame end, so neither wraps between.
 *
 * A save state doesn't carry the position: the host puts it back after each load
 * (rev_set_icount). A frame-start capture's position is the count at the frame end that follows
 * it (PkcFrameStart::icount, api.cpp), where the capture's load lands (F31).
 */
#include "sysconfig.h"
#include "sysdeps.h"

// clang-format off
#include "options.h"
#include "memory.h"
#include "custom.h"
#include "newcpu.h"
#include "debug.h"
// clang-format on

#include "peekaboo_core.h"

#include "layer.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

unsigned int peekaboo_rev_spins = 0; // STOP's re-dispatches (peekaboo_hooks.h)
int peekaboo_rev_ring_on = 0;        // PKC_KNOB_REV_RING (peekaboo_hooks.h)
int peekaboo_rev_quiet = 0;          // PKC_KNOB_REV_QUIET

namespace {

uint64_t g_base = 0;
uint32_t g_last_cnt = 0;
uint32_t g_last_spins = 0;

// The PC ring: PuAE's 2M entries (16 MB), off until the host turns it on. A slot keeps the low
// 32 bits of its position, so a stale one is told apart; a fresh slot i holds i + 1, which no
// position of that slot has (they are i plus multiples of 2^21).
struct RingSlot
{
    uint32_t pc;
    uint32_t lo;
};
constexpr uint64_t kRingSize = uint64_t(1) << 21;
constexpr uint64_t kRingMask = kRingSize - 1;
std::vector<RingSlot> g_ring;

// The write log: PuAE's adm_wlog_entry_t, 24 bytes, the newest 4096 kept.
struct WlogEntry
{
    uint64_t pos;
    uint32_t pc;
    uint32_t addr;
    uint32_t value;
    uint8_t size;
    uint8_t source; // 0 the CPU, 1 the blitter, 2 disk DMA (3, exception entry: not told apart)
    uint8_t pad[2];
};
static_assert(sizeof(WlogEntry) == 24, "PuAE's write record");
constexpr uint32_t kWlogKept = 4096;
WlogEntry g_wlog[kWlogKept];
uint64_t g_wlog_total = 0;
uint32_t g_wlog_lo = 0, g_wlog_hi = 0;
uint32_t g_wlog_generation = 0;

} // namespace

uint64_t pkl_rev_icount(void)
{
    const uint32_t ran = uint32_t(regs.instruction_cnt) - g_last_cnt;
    const uint32_t idle = peekaboo_rev_spins - g_last_spins;
    return g_base + uint64_t(ran) - uint64_t(idle);
}

void pkl_rev_set_icount(uint64_t icount)
{
    g_base = icount;
    g_last_cnt = uint32_t(regs.instruction_cnt);
    g_last_spins = peekaboo_rev_spins;
}

void pkl_rev_frame_end(void) { pkl_rev_set_icount(pkl_rev_icount()); }

// The instruction about to run, while the ring is on (m68k_run_1 and m68k_run_1_ce's inline hook):
// its position is the count before it, as the count goes up once it is done.
void peekaboo_rev_ring_put(unsigned int pc)
{
    const uint64_t pos = pkl_rev_icount();
    RingSlot& s = g_ring[size_t(pos & kRingMask)];
    s.pc = pc;
    s.lo = uint32_t(pos);
}

void pkl_rev_set_ring(bool on)
{
    if (on && g_ring.empty()) {
        g_ring.resize(size_t(kRingSize));
        for (uint64_t i = 0; i < kRingSize; i++) {
            g_ring[size_t(i)] = RingSlot{0, uint32_t(i + 1)};
        }
    }
    if (!on) {
        std::vector<RingSlot>().swap(g_ring);
    }
    peekaboo_rev_ring_on = on ? 1 : 0;
}

bool pkl_rev_ring_on(void) { return peekaboo_rev_ring_on != 0; }

bool pkl_rev_ring_pc(uint64_t pos, uint32_t* pc)
{
    if (g_ring.empty()) {
        return false;
    }
    const RingSlot& s = g_ring[size_t(pos & kRingMask)];
    if (s.lo != uint32_t(pos)) {
        return false;
    }
    if (pc) {
        *pc = s.pc;
    }
    return true;
}

// The newest position below `from`, down to `lo`, whose PC is one of pcs[] (PuAE's
// adm_rev_ring_find); a miss leaves *found the oldest position the ring still covered.
bool pkl_rev_ring_find(uint64_t from, uint64_t lo, const uint32_t* pcs, size_t n, uint64_t* found)
{
    uint64_t pos = from, oldest = from;
    if (g_ring.empty()) {
        *found = from;
        return false;
    }
    while (pos > lo) {
        pos--;
        const RingSlot& s = g_ring[size_t(pos & kRingMask)];
        if (s.lo != uint32_t(pos) || from - pos > kRingSize) {
            break;
        }
        oldest = pos;
        for (size_t i = 0; i < n; i++) {
            if (s.pc == pcs[i]) {
                *found = pos;
                return true;
            }
        }
    }
    *found = oldest;
    return false;
}

void pkl_rev_set_quiet(bool on)
{
    peekaboo_rev_quiet = on ? 1 : 0;
    pkl_stops_quiet(on);
}

bool pkl_rev_quiet(void) { return peekaboo_rev_quiet != 0; }

// The write log's window: [lo, hi), a new one empty; hi <= lo turns it off. Its memwatch node is
// stops.cpp's (pkl_wlog_node).
PkcStatus pkl_rev_set_wlog(uint32_t lo, uint32_t hi)
{
    const bool on = hi > lo;
    if (PkcStatus s = pkl_wlog_node(on, lo, hi); s != PKC_OK) {
        return s;
    }
    g_wlog_total = 0;
    g_wlog_lo = on ? lo : 0;
    g_wlog_hi = on ? hi : 0;
    g_wlog_generation++;
    return PKC_OK;
}

// A write the window's memwatch node saw: `source` is memwatch's access mask. The position is the
// instruction it happened during: the count before it, as the count goes up once it is done.
void pkl_rev_wlog_note(uint32_t addr, int size, uint32_t value, uint32_t source)
{
    if (addr >= g_wlog_hi || addr + uint32_t(size) <= g_wlog_lo) {
        return;
    }
    WlogEntry& e = g_wlog[g_wlog_total % kWlogKept];
    memset(&e, 0, sizeof(e));
    e.pos = pkl_rev_icount();
    const bool dma = (source & (MW_MASK_BLITTER_D_N | MW_MASK_BLITTER_D_L | MW_MASK_BLITTER_D_F |
                                MW_MASK_DISK)) != 0;
    e.source = !dma ? 0 : (source & MW_MASK_DISK) ? 2 : 1;
    e.pc = dma ? 0 : uint32_t(regs.instruction_pc);
    e.addr = addr;
    e.value = value;
    e.size = uint8_t(size);
    g_wlog_total++;
}

// PKC_STREAM_REV_WRITES, as the PuAE adapter reads adm_rev_get_wlog: the cursor counts writes
// since the window was set; the newest 4096 are kept, so an older cursor loses the rest.
PkcStatus pkl_rev_wlog_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t total = g_wlog_total;
    const uint64_t first = total > kWlogKept ? total - kWlogKept : 0;
    const uint64_t from = *cursor > first ? *cursor : first;
    const uint64_t lost = *cursor < first ? first - *cursor : 0;
    uint64_t want = from < total ? total - from : 0;
    if (want > cap) {
        want = cap;
    }
    auto* out = static_cast<uint8_t*>(records);
    for (uint64_t i = 0; i < want; i++) {
        memcpy(out + size_t(i) * sizeof(WlogEntry), &g_wlog[(from + i) % kWlogKept],
               sizeof(WlogEntry));
    }
    *cursor = from + want;
    if (info) {
        info->record_size = uint32_t(sizeof(WlogEntry));
        info->count = uint32_t(want);
        info->flags = lost ? PKC_STREAM_OVERFLOW : 0u;
        info->first = first;
        info->next = total;
        info->lost = lost;
        info->generation = g_wlog_generation;
        info->extra = 0;
    }
    return PKC_OK;
}

// A new machine: no window, no quiet, the ring empty (positions start again).
void pkl_rev_forget(void)
{
    g_wlog_total = 0;
    g_wlog_lo = g_wlog_hi = 0;
    peekaboo_rev_quiet = 0;
}

// Reverse execution needs the frame-start capture on an instruction stream it can replay to the
// same instruction, and the count. Step B's first stage: the cycle-exact 68000 (PuAE's 1530 had
// the compatible one too, but on WinUAE its replays part from the live run, and across frames
// from each other: core-api.md F69, phase 5; refused until that is found); not the JIT, and not
// m68k_run_2, which doesn't count.
// The cycle-exact 68020 (m68k_run_2ce: the A1200, the CD32) since phase 5's B1 (core-api.md F51):
// its replays of a frame-start state part no more, once the state carries do_cycles_ce020()'s
// leftover and a restore keeps the prefetch pipeline. Still refused: the 68020 not cycle-exact
// (m68k_run_2p), the A4030 (m68k_run_2ce on a 68030, no CPU tracer) and the A4040
// (m68k_run_3ce, which counts after do_specialties()).
bool pkl_rev_supported(void)
{
    if (currprefs.cachesize || currprefs.mmu_model) {
        return false;
    }
    if (currprefs.cpu_model == 68020) {
        return currprefs.cpu_cycle_exact;
    }
    return currprefs.cpu_model <= 68010 && currprefs.cpu_cycle_exact;
}

std::string pkl_rev_refusal(const char* what)
{
    char text[200];
    snprintf(text, sizeof(text),
             "%s: reverse execution on this CPU (a %d, cycle-exact %d, compatible %d, JIT %d, "
             "MMU %d; it counts on a cycle-exact 68000, 68010 or 68020)",
             what, currprefs.cpu_model, currprefs.cpu_cycle_exact ? 1 : 0,
             currprefs.cpu_compatible ? 1 : 0, currprefs.cachesize ? 1 : 0, currprefs.mmu_model);
    return text;
}
