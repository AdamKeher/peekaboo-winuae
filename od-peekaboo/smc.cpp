/*
 * smc.cpp - PKC_STREAM_SMC (the second run's part G3): PuAE's self-modifying code detector
 * (1510), on WinUAE's own debugger.
 *
 * While it is on, each instruction the CPU runs marks its words in an executed bitmap (stops.cpp
 * calls pkl_smc_exec from debug()'s check of each instruction, as the CPU trace's records are
 * made), and each write tests and clears the bits it lands on: the CPU's data writes, the
 * blitter's D channel and disk DMA, seen through memwatch nodes over the machine's RAM that
 * stops.cpp keeps for it (remote and log-only: gdb_target_watch_hit hands each write to
 * pkl_smc_write). A write onto a word that ran since it was last written is a finding; so is a
 * CPU write onto the word just after the instruction making it, which the 68000 has prefetched
 * and so runs unchanged. Kinds: 1 overwrote code that ran, 2 patched the prefetched next
 * instruction. Sources: 0 CPU, 1 blitter, 2 disk DMA. One entry per (kind, source, writing PC),
 * for DMA per 64 KB of address, counted in words, with the range and the frames it was first and
 * last seen; 256 entries, then a dropped count. The bitmap is a bit per word in 1 MB pages, one
 * per 16 MB of address space, allocated on first use, freed when switched off, and forgotten at
 * a reset or a state load (memory starts over). The host's own pokes go straight to RAM, so
 * they are never noted, as PuAE leaves out writes outside m68k_go.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "debug.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"

#include <cstdlib>
#include <cstring>

int peekaboo_cpu_opcode_words(uae_u16 opcode); // newcpu.cpp: the CPU table's length, in bytes

namespace {

constexpr int kMax = 256;
constexpr int kHash = 512;

struct Entry
{
    uint32_t pc;          // the writing instruction (CPU); 0 for DMA
    uint32_t first_addr;  // the first word overwritten
    uint32_t lo, hi;      // lowest and highest word overwritten
    uint32_t count;       // words overwritten
    uint32_t first_frame; // vsync_counter
    uint32_t last_frame;
    uint16_t value; // the first value written there
    uint8_t kind;
    uint8_t source;
};
static_assert(sizeof(Entry) == 32, "PuAE's adm_smc_entry_t");

Entry g_smc[kMax];
int16_t g_index[kHash];
int g_used = 0;
uint32_t g_dropped = 0;
uint8_t* g_page[256] = {};
uint32_t g_code_words = 0;
uint32_t g_cur_pc = 0, g_cur_end = 0; // the instruction running
bool g_on = false;
uint32_t g_generation = 0;

void reset_table()
{
    g_used = 0;
    g_dropped = 0;
    memset(g_index, 0xff, sizeof(g_index));
}

bool test_clear(uint32_t a)
{
    uint8_t* pg = g_page[a >> 24];
    if (!pg) {
        return false;
    }
    const uint32_t w = (a & 0xffffff) >> 1;
    const uint8_t m = uint8_t(1 << (w & 7));
    if (!(pg[w >> 3] & m)) {
        return false;
    }
    pg[w >> 3] &= uint8_t(~m);
    g_code_words--;
    return true;
}

void note(int kind, int source, uint32_t pc, uint32_t a, uint16_t value)
{
    const uint32_t key = source ? (a >> 16) : pc;
    uint32_t h =
        (uint32_t(kind) * 0x9E3779B1u) ^ (uint32_t(source) * 0x85EBCA6Bu) ^ (key * 0xC2B2AE35u);
    h = (h >> 16) & (kHash - 1);
    for (int probe = 0; probe < kHash; probe++, h = (h + 1) & (kHash - 1)) {
        const int idx = g_index[h];
        if (idx < 0) {
            if (g_used >= kMax) {
                g_dropped++;
                return;
            }
            Entry& e = g_smc[g_used];
            g_index[h] = int16_t(g_used++);
            e.pc = pc;
            e.first_addr = e.lo = e.hi = a;
            e.count = 1;
            e.first_frame = e.last_frame = uint32_t(vsync_counter);
            e.value = value;
            e.kind = uint8_t(kind);
            e.source = uint8_t(source);
            return;
        }
        Entry& e = g_smc[idx];
        if (e.kind == kind && e.source == source &&
            (source ? (e.first_addr >> 16) == key : e.pc == pc)) {
            e.count++;
            e.last_frame = uint32_t(vsync_counter);
            if (a < e.lo) {
                e.lo = a;
            }
            if (a > e.hi) {
                e.hi = a;
            }
            return;
        }
    }
    g_dropped++;
}

void free_pages()
{
    for (uint8_t*& pg : g_page) {
        free(pg);
        pg = nullptr;
    }
    g_code_words = 0;
}

} // namespace

bool pkl_smc_on(void) { return g_on; }

// Memory starts over: nothing has run yet.
void pkl_smc_forget(void)
{
    for (uint8_t* pg : g_page) {
        if (pg) {
            memset(pg, 0, 1 << 20);
        }
    }
    g_code_words = 0;
    g_cur_pc = g_cur_end = 0;
}

// debug()'s check of each instruction (stops.cpp), before it runs: a CPU in STOP runs nothing.
void pkl_smc_exec(uint32_t pc)
{
    if (regs.stopped) {
        return;
    }
    const int len = peekaboo_cpu_opcode_words(get_word_debug(pc)); // bytes, PuAE's adm_len
    const int words = len < 2 ? 1 : len > 22 ? 11 : len / 2;
    g_cur_pc = pc;
    g_cur_end = pc + uint32_t(words) * 2;
    uint8_t* pg = g_page[pc >> 24];
    if (!pg) {
        pg = static_cast<uint8_t*>(calloc(1, 1 << 20));
        if (!pg) {
            return;
        }
        g_page[pc >> 24] = pg;
    }
    for (int i = 0; i < words; i++) {
        const uint32_t w = ((pc + uint32_t(i) * 2) & 0xffffff) >> 1;
        const uint8_t m = uint8_t(1 << (w & 7));
        if (!(pg[w >> 3] & m)) {
            pg[w >> 3] |= m;
            g_code_words++;
        }
    }
}

// A write the SMC nodes saw (gdb_target_watch_hit): `source` is memwatch's access mask.
void pkl_smc_write(uint32_t addr, int size, uint32_t v, uint32_t source)
{
    if (source & (MW_MASK_BLITTER_D_N | MW_MASK_BLITTER_D_L | MW_MASK_BLITTER_D_F | MW_MASK_DISK)) {
        const int from = (source & MW_MASK_DISK) ? 2 : 1;
        if (test_clear(addr & ~1u)) {
            note(1, from, 0, addr & ~1u, uint16_t(v));
        }
        return;
    }
    if (!(source & MW_MASK_CPU_D_W)) {
        return;
    }
    const uint32_t pc = uint32_t(regs.instruction_pc);
    const bool hooked = pc == g_cur_pc; // debug()'s check marked this instruction
    for (uint32_t a = addr & ~1u; a < addr + uint32_t(size); a += 2) {
        uint16_t w;
        if (size == 4) {
            w = uint16_t(a == addr ? v >> 16 : v);
        } else if (size == 1) {
            w = uint16_t(v & 0xff);
        } else {
            w = uint16_t(v);
        }
        const bool ran = test_clear(a);
        if (hooked && a == g_cur_end) {
            note(2, 0, pc, a, w);
        } else if (ran) {
            note(1, 0, pc, a, w);
        }
    }
}

// PKC_STREAM_SMC's config: on takes the memwatch nodes (stops.cpp), off frees what ran.
PkcStatus pkl_smc_enable(bool on)
{
    if (on && !g_on) {
        if (PkcStatus s = pkl_smc_nodes(true); s != PKC_OK) {
            return s;
        }
        pkl_smc_forget();
        if (g_used == 0) {
            reset_table();
        }
    }
    if (!on && g_on) {
        pkl_smc_nodes(false);
        free_pages();
    }
    g_on = on;
    pkl_stops_rearm();
    return PKC_OK;
}

// PuAE's table read: the whole table each time from the cursor; `extra` the words marked as run.
PkcStatus pkl_smc_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t skip = *cursor > uint64_t(g_used) ? uint64_t(g_used) : *cursor;
    size_t n = size_t(uint64_t(g_used) - skip);
    if (n > cap) {
        n = cap;
    }
    if (n) {
        memcpy(records, g_smc + skip, n * sizeof(Entry));
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(Entry);
        info->count = uint32_t(n);
        info->flags = (g_on ? PKC_STREAM_CAPTURING : 0u) | (g_dropped ? PKC_STREAM_OVERFLOW : 0u);
        info->first = 0;
        info->next = *cursor;
        info->lost = g_dropped;
        info->generation = g_generation;
        info->extra = g_code_words;
    }
    return PKC_OK;
}

// The findings; what ran is kept (PuAE's adm_clear_smc).
void pkl_smc_clear(void)
{
    reset_table();
    g_generation++;
}
