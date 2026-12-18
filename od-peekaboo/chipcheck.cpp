/*
 * chipcheck.cpp - the chipset checks (PKC_STREAM_CHIPCHECK; PuAE's 1500), the second run's part E
 * leftover.
 *
 * WinUAE's access validator (debug_check_reg and debug_invalid_reg in debug.cpp, validate_cia and
 * the CIA word accesses in cia.cpp) knows a misused register when it sees one, but says so only
 * through write_log, under its console's validator switch. With the stream on, its gates open for
 * us too (peekaboo_cc_on) and a hook before each of its write_log lines notes the finding here;
 * the line itself is still written only when the console's switch is on. A finding is one entry
 * per (kind, register, instruction, CPU or copper, direction), counted, with the frames it was
 * first and last seen (WinUAE's vsync_counter): 256 entries, then a dropped count. The host's own
 * register reads and writes (debugger.cpp) are never noted.
 *
 * Kinds, PuAE's: 1 mirror address, 2 a register this chipset lacks, 3 write to a read-only
 * register, 4 read of a write-only one, 5 unused bits set, 6 DMA pointer beyond chip RAM, 7 byte
 * write, 8 byte read, 9 unaligned word access, 10 invalid CIA address, 11 word access to a CIA.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "newcpu.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <cstring>

int peekaboo_cc_on = 0;

namespace {

struct Entry // PuAE's adm_cc_entry_t
{
    uint32_t pc; // the CPU's instruction, or the copper's MOVE
    uint32_t addr;
    uint32_t count;
    uint32_t first_frame, last_frame;
    uint16_t reg;
    uint16_t value;
    uint8_t kind, source, size, write;
};
static_assert(sizeof(Entry) == 28, "PuAE's adm_cc_entry_t");

constexpr int kEntries = 256;
constexpr int kHash = 512;
Entry g_cc[kEntries];
int16_t g_index[kHash];
int g_used = 0;
uint32_t g_dropped = 0;
uint32_t g_generation = 0;
int g_host = 0; // the host's own accesses (debugger.cpp) under way

void reset_table()
{
    g_used = 0;
    g_dropped = 0;
    memset(g_index, 0xff, sizeof(g_index));
}

} // namespace

// The hook's work (peekaboo_hooks.h): kind 1-11, the register's offset (a CIA address's low 16
// bits), the address accessed (kind 6: the pointer), the value, the size in bytes, the direction.
void peekaboo_chipcheck_note(int kind, unsigned int reg, unsigned int addr, unsigned int value,
                             int size, int write)
{
    if (g_host || pkl_rev_quiet()) {
        return; // a replay of history (reverse execution's quiet mode) notes nothing twice
    }
    // A write's source is in WinUAE's write shadow: odd for the copper, its address past the
    // MOVE (events.cpp's REG_WRITE does the same). Everything else is the CPU's.
    int source = 0;
    uint32_t pc = uint32_t(regs.instruction_pc);
    if (write && kind <= 6) {
        const uint32_t shadow = custom_storage[(reg & 0x1FE) >> 1].pc;
        if (shadow & 1) {
            source = 1;
            pc = (shadow & ~1u) - 4;
        }
    }
    const uint32_t w = write ? 1 : 0;
    uint32_t h = (uint32_t(kind) * 0x9E3779B1u) ^ ((reg & 0xFFFF) * 0x85EBCA6Bu) ^
                 (pc * 0xC2B2AE35u) ^ uint32_t(source << 1 | w);
    h = (h >> 16) & (kHash - 1);
    for (int probe = 0; probe < kHash; probe++, h = (h + 1) & (kHash - 1)) {
        const int idx = g_index[h];
        if (idx < 0) {
            if (g_used >= kEntries) {
                g_dropped++;
                return;
            }
            Entry& e = g_cc[g_used];
            g_index[h] = int16_t(g_used++);
            e.pc = pc;
            e.addr = addr;
            e.count = 1;
            e.first_frame = e.last_frame = uint32_t(vsync_counter);
            e.reg = uint16_t(reg);
            e.value = uint16_t(value);
            e.kind = uint8_t(kind);
            e.source = uint8_t(source);
            e.size = uint8_t(size);
            e.write = uint8_t(w);
            return;
        }
        Entry& e = g_cc[idx];
        if (e.kind == kind && e.reg == uint16_t(reg) && e.pc == pc && e.source == source &&
            e.write == w) {
            e.count++;
            e.last_frame = uint32_t(vsync_counter);
            e.addr = addr;
            e.value = uint16_t(value);
            return;
        }
    }
    g_dropped++;
}

void pkl_chipcheck_host(bool begin) { g_host += begin ? 1 : -1; }

// PKC_STREAM_CHIPCHECK's config: on keeps what was found (PuAE: the table starts empty only when
// it is), off stops noting.
void pkl_chipcheck_enable(bool on)
{
    if (on && !peekaboo_cc_on && g_used == 0) {
        reset_table();
    }
    peekaboo_cc_on = on ? 1 : 0;
}

// PuAE's table read: the whole table from the cursor, as smc.cpp's.
PkcStatus pkl_chipcheck_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t skip = *cursor > uint64_t(g_used) ? uint64_t(g_used) : *cursor;
    size_t n = size_t(uint64_t(g_used) - skip);
    if (n > cap) {
        n = cap;
    }
    if (n) {
        memcpy(records, g_cc + skip, n * sizeof(Entry));
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(Entry);
        info->count = uint32_t(n);
        info->flags =
            (peekaboo_cc_on ? PKC_STREAM_CAPTURING : 0u) | (g_dropped ? PKC_STREAM_OVERFLOW : 0u);
        info->first = 0;
        info->next = *cursor;
        info->lost = g_dropped;
        info->generation = g_generation;
        info->extra = 0;
    }
    return PKC_OK;
}

void pkl_chipcheck_clear(void)
{
    reset_table();
    g_generation++;
}
