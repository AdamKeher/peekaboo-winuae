/*
 * fault.cpp - fault injection (PuAE's 1680), the second run's part G5: PKC_KNOB_FAULT_BUS,
 * PKC_KNOB_FAULT_DISK and PKC_SNAP_FAULT_LAST.
 *
 * Bus errors on an address range, for the CPU's data reads, data writes and instruction fetches,
 * each chosen per rule. A rule is a remote, log-only memwatch node over its range (stops.cpp:
 * pkl_fault_bus_nodes), for the CPU's accesses alone, so DMA never faults and the host's reads
 * (by the memory map, or the banks direct) never come this way. gdb_target_watch_hit hands a hit
 * here, which raises the bus error as WinUAE raises any other: hardware_exception2(), which on a
 * cycle-exact or prefetch-exact 68000/010 sets hardware_bus_error for the generated code to take
 * after the access, and elsewhere throws to the CPU loop. Not while an exception is being taken
 * (its vector fetch and the frame it pushes). WinUAE's own memwatch bus error (`w ... BUSERROR`)
 * is not used: it passes a write as the read flag. Where PuAE's differs: the slots are WinUAE's
 * 20 memwatch nodes, shared with the watchpoints, protection and the SMC detector; a write that
 * faults on a cycle-exact 68000 still lands (memwatch can't both drop an access and report it);
 * fetches fault where the CPU fetches through the banks (68000/010 cycle- or prefetch-exact).
 *
 * Seeded floppy faults on the DMA read and write (disk.cpp's hooks): a word disk DMA delivers to
 * memory gets one bit flipped (corrupt); a sync mark is lost (nosync: its last bit is read wrong,
 * so neither the word sync nor a reader looking for the mark in unsynced data finds it; a mark
 * is the DSKSYNC value or AmigaDOS's $4489); a DMA write does not land (dropwrite: the track
 * reads back as it was). One xorshift generator, seeded by the host, decides every event a rule
 * covers; its state rides in the state header (state.cpp), so a rewind draws the same faults.
 * PuAE's code, line for line. Not on the turbo floppy's whole-track read.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "newcpu.h"
#include "debug.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kRead = 1, kWrite = 2, kFetch = 4;
constexpr int kBusMax = 32;
constexpr int kDiskMax = 16;
constexpr uint32_t kCorrupt = 1, kNoSync = 2, kDropWrite = 3;
constexpr uint64_t kSeed0 = 0x9e3779b97f4a7c15ULL;

struct BusRule // the host's AdmBusFault: 16 bytes
{
    uint32_t start, end, kinds, hits;
};
struct DiskRule // the host's AdmDiskFault: 28 bytes
{
    int32_t drive;
    uint32_t kind, rate;
    int32_t cyl_lo, cyl_hi, side;
    uint32_t hits;
};
static_assert(sizeof(BusRule) == 16 && sizeof(DiskRule) == 28, "PuAE's fault tables");

BusRule g_bus[kBusMax];
int g_bus_count = 0;
uint32_t g_last_addr = 0, g_last_pc = 0, g_last_kind = 0, g_bus_total = 0;
bool g_injecting = false; // the next bus error is one of ours (PKC_STREAM_BUS marks it)

DiskRule g_disk[kDiskMax];
int g_disk_count = 0;
uint64_t g_seed = 0; // as last set, for get_block
uint64_t g_rng = kSeed0;
int g_read_drive = -1, g_read_cyl = 0, g_read_side = 0; // disk_doupdate_read's scope

uint64_t next_draw(void)
{
    // xorshift64*
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    return g_rng * 0x2545f4914f6cdd1dULL;
}

// Every event a rule covers draws from the generator, faulting or not, so the faults a seed gives
// do not depend on the rates of the other rules. The draw + 1 on a fault, else 0.
uint64_t disk_event(int drive, int cyl, int side, uint32_t kind)
{
    for (int i = 0; i < g_disk_count; i++) {
        DiskRule& e = g_disk[i];
        if (e.kind != kind || (e.drive >= 0 && e.drive != drive) ||
            (e.cyl_lo >= 0 && cyl < e.cyl_lo) || (e.cyl_hi >= 0 && cyl > e.cyl_hi) ||
            (e.side >= 0 && e.side != side)) {
            continue;
        }
        const uint64_t r = next_draw();
        if (e.rate >= 1000000 || (r >> 11) % 1000000 < e.rate) {
            e.hits++;
            return r | 1;
        }
        return 0;
    }
    return 0;
}

} // namespace

int peekaboo_fault_disk_on = 0;

// ---- Bus -------------------------------------------------------------------------------------

PkcStatus pkl_fault_bus_set(const void* data, size_t len)
{
    if (len % sizeof(BusRule) != 0) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set_block: bus fault rules of 16 bytes");
    }
    const size_t count = len / sizeof(BusRule) < size_t(kBusMax) ? len / sizeof(BusRule) : kBusMax;
    std::vector<BusRule> rules;
    for (size_t i = 0; i < count; i++) {
        BusRule r;
        memcpy(&r, static_cast<const uint8_t*>(data) + i * sizeof(BusRule), sizeof(r));
        if (r.end <= r.start || !(r.kinds & 7)) {
            continue;
        }
        r.kinds &= 7;
        r.hits = 0;
        rules.push_back(r);
    }
    std::vector<uint32_t> starts, ends, kinds;
    for (const BusRule& r : rules) {
        starts.push_back(r.start);
        ends.push_back(r.end);
        kinds.push_back(r.kinds);
    }
    if (PkcStatus s =
            pkl_fault_bus_nodes(starts.data(), ends.data(), kinds.data(), int(rules.size()));
        s != PKC_OK) {
        return s;
    }
    for (size_t i = 0; i < rules.size(); i++) {
        g_bus[i] = rules[i];
    }
    g_bus_count = int(rules.size());
    g_bus_total = 0;
    return PKC_OK;
}

// gdb_target_watch_hit: a CPU access in rule `rule`'s range.
void pkl_fault_bus_hit(int rule, uint32_t addr, int size, int rwi, uint32_t value)
{
    if (rule < 0 || rule >= g_bus_count || regs.exception) {
        return;
    }
    const uint32_t kind = (rwi & 4) ? kFetch : (rwi & 2) ? kWrite : kRead;
    BusRule& r = g_bus[rule];
    if (!(r.kinds & kind)) {
        return;
    }
    r.hits++;
    g_bus_total++;
    g_last_addr = addr;
    g_last_pc = uint32_t(regs.instruction_pc);
    g_last_kind = kind;
    g_injecting = true;
    hardware_exception2(addr, value, kind != kWrite, kind == kFetch,
                        size == 4   ? sz_long
                        : size == 2 ? sz_word
                                    : sz_byte);
}

// events.cpp's bus error record: one of ours? Asking ends it.
bool pkl_fault_injecting(void)
{
    const bool was = g_injecting;
    g_injecting = false;
    return was;
}

// PKC_SNAP_FAULT_LAST: the last bus error raised (address, PC, kind) and how many since the rules.
PkcStatus pkl_fault_last(void* rec, size_t cap, size_t* needed)
{
    const uint32_t last[4] = {g_last_addr, g_last_pc, g_last_kind, g_bus_total};
    if (needed) {
        *needed = sizeof(last);
    }
    if (!rec || cap < sizeof(last)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, last, sizeof(last));
    return PKC_OK;
}

// ---- Floppy ----------------------------------------------------------------------------------

PkcStatus pkl_fault_disk_set(const void* data, size_t len)
{
    if (len < sizeof(uint64_t) || (len - sizeof(uint64_t)) % sizeof(DiskRule) != 0) {
        return pkl_fail(PKC_E_ARGUMENT,
                        "knob_set_block: a uint64_t seed, then disk fault rules of 28 bytes");
    }
    memcpy(&g_seed, data, sizeof(g_seed));
    g_rng = g_seed ? g_seed : kSeed0;
    size_t count = (len - sizeof(uint64_t)) / sizeof(DiskRule);
    if (count > size_t(kDiskMax)) {
        count = kDiskMax;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data) + sizeof(uint64_t);
    for (size_t i = 0; i < count; i++) {
        memcpy(&g_disk[i], p + i * sizeof(DiskRule), sizeof(DiskRule));
        g_disk[i].hits = 0;
    }
    g_disk_count = int(count);
    g_read_drive = -1;
    peekaboo_fault_disk_on = g_disk_count > 0;
    return PKC_OK;
}

// disk.cpp's disk_doupdate_read: the drive a DMA read runs on, -1 as it ends.
void peekaboo_fault_disk_read(int drive, int cyl, int side)
{
    g_read_drive = drive;
    g_read_cyl = cyl;
    g_read_side = side;
}

// disk.cpp's DSKDAT: a word the read DMA is about to deliver (not the CPU's writes to DSKDAT).
void peekaboo_fault_disk_word(unsigned short* w)
{
    if (g_read_drive < 0) {
        return;
    }
    if (const uint64_t r = disk_event(g_read_drive, g_read_cyl, g_read_side, kCorrupt)) {
        *w ^= uint16_t(1u << ((r >> 40) & 15));
    }
}

// disk.cpp's disk_doupdate_read: a bit has come in. A sync mark gone by may be lost.
void peekaboo_fault_disk_sync(unsigned short* w, unsigned short sync)
{
    if (g_read_drive < 0 || (*w != sync && *w != 0x4489)) {
        return;
    }
    if (disk_event(g_read_drive, g_read_cyl, g_read_side, kNoSync)) {
        *w ^= 1;
    }
}

// disk.cpp's drive_write_data: true when the write does not land.
bool peekaboo_fault_disk_dropwrite(int drive, int cyl, int side)
{
    return disk_event(drive, cyl, side, kDropWrite) != 0;
}

// ---- The tables, the generator ---------------------------------------------------------------

// knob_get_block: the bus table as armed, each rule with its hits; the disk table after its seed.
PkcStatus pkl_fault_get_block(bool disk, void* data, size_t cap, size_t* needed)
{
    const size_t size = disk ? sizeof(uint64_t) + size_t(g_disk_count) * sizeof(DiskRule)
                             : size_t(g_bus_count) * sizeof(BusRule);
    *needed = size;
    if (cap < size) {
        return pkl_fail(PKC_E_BUFFER, "knob_get_block: buffer too small");
    }
    uint8_t* out = static_cast<uint8_t*>(data);
    if (disk) {
        memcpy(out, &g_seed, sizeof(g_seed));
        if (g_disk_count) {
            memcpy(out + sizeof(g_seed), g_disk, size_t(g_disk_count) * sizeof(DiskRule));
        }
    } else if (g_bus_count) {
        memcpy(out, g_bus, size);
    }
    return PKC_OK;
}

// The generator is machine state (state.cpp's header); the rules are not.
uint64_t pkl_fault_rng(void) { return g_rng; }

void pkl_fault_set_rng(uint64_t rng) { g_rng = rng ? rng : kSeed0; }
