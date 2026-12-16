/*
 * inspect.cpp - the machine's memory for the host: read_memory / write_memory on the CPU's
 * address space, and the memory map (PKC_SNAP_MEMORY_MAP).
 *
 * Only RAM and ROM, through WinUAE's own address banks (`check` before `xlateaddr`, as
 * memory.h says), so nothing a read strobe or a register's handler does ever happens. The custom
 * chips, the CIAs and everything else with no memory behind it answer PKC_E_NOT_FOUND: reading
 * them has side effects, and their snapshots are phase 2's.
 *
 * Threads. The host calls these while it owns the machine (between runs), except the memory
 * map, which the UI thread may ask for while a run is going on: so the map is built on the
 * emulator thread at each stop (pkl_memory_map_refresh, from park()) and handed out as a copy.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"

#include "peekaboo_core.h"

#include "layer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::mutex g_map_mutex;
std::vector<PkcMemRegion> g_map;   // guarded by g_map_mutex
uint64_t g_map_signature = 0;      // emulator thread
bool g_map_valid = false;          // guarded by g_map_mutex

// The bank under a CPU address, when it holds RAM or ROM that can be read without side effects;
// NULL otherwise. `ram_only` for writes.
uae_u8* host_byte(uaecptr addr, bool ram_only)
{
    addrbank* bank = mem_banks[bankindex(addr)];
    if (!bank || !bank->check || !bank->xlateaddr) {
        return nullptr;
    }
    const int want = ram_only ? ABFLAG_RAM : (ABFLAG_RAM | ABFLAG_ROM);
    if (!(bank->flags & want) || (bank->flags & (ABFLAG_IO | ABFLAG_CIA))) {
        return nullptr;
    }
    if (!bank->check(addr, 1)) {
        return nullptr;
    }
    return bank->xlateaddr(addr);
}

void push_region(std::vector<PkcMemRegion>& out, uint32_t addr, uint32_t length, uint8_t* host,
                 uint32_t flags, const char* name)
{
    PkcMemRegion r{};
    r.size = sizeof(PkcMemRegion);
    r.addr = addr;
    r.length = length;
    r.flags = flags;
    r.host = host;
    snprintf(r.name, sizeof(r.name), "%s", name);
    out.push_back(r);
}

// One bank, as the PuAE adapter lists it (PuaeCore.cpp, BuildMemoryMap): where its start
// translates to, and a Zorro II board stored rotated in its block (memory zorro2-fastram-rotated)
// as two regions.
void add_bank(std::vector<PkcMemRegion>& out, addrbank* bank, const char* name, uint32_t flags)
{
    if (!bank || bank->allocated_size <= 1 || !bank->baseaddr) {
        return;
    }
    uint8_t* host = bank->baseaddr;
    uint32_t lead = 0;
    bool drop_tail = false;
    if (bank->check && bank->xlateaddr && bank->check(bank->start, 1)) {
        if (uae_u8* p = bank->xlateaddr(bank->start)) {
            host = p;
        }
        const uint32_t l = uint32_t(host - bank->baseaddr);
        if (host > bank->baseaddr && l < bank->allocated_size) {
            const uint32_t tail = bank->start + (bank->allocated_size - l);
            drop_tail = !(bank->check(tail, 1) && bank->xlateaddr(tail) == bank->baseaddr);
            lead = l;
        }
    }
    uint32_t addr = bank->start;
    const uint32_t length = bank->allocated_size;
    // The Kickstart shows at $000000 under the boot overlay.
    if ((flags & PKC_REGION_ROM) && addr == 0 && !strcmp(name, "Kickstart ROM")) {
        addr = length == 256 * 1024 ? 0xFC0000 : 0xF80000;
    }
    if (lead) {
        push_region(out, addr, length - lead, host, flags, name);
        if (!drop_tail) {
            push_region(out, addr + (length - lead), lead, bank->baseaddr, flags, name);
        }
        return;
    }
    push_region(out, addr, length, host, flags, name);
}

std::vector<PkcMemRegion> build_map(void)
{
    std::vector<PkcMemRegion> out;
    const uint32_t ram = PKC_REGION_WRITABLE;
    add_bank(out, &chipmem_bank, "Chip RAM", ram | PKC_REGION_CHIP);
    add_bank(out, &bogomem_bank, "Slow RAM", ram);
    for (int i = 0; i < MAX_RAM_BOARDS; i++) {
        add_bank(out, &fastmem_bank[i], "Fast RAM", ram);
    }
    for (int i = 0; i < MAX_RAM_BOARDS; i++) {
        add_bank(out, &z3fastmem_bank[i], "Z3 Fast RAM", ram);
    }
    add_bank(out, &z3chipmem_bank, "Z3 Chip RAM", ram);
    add_bank(out, &a3000lmem_bank, "Motherboard RAM", ram);
    add_bank(out, &a3000hmem_bank, "Motherboard RAM", ram);
    add_bank(out, &kickmem_bank, "Kickstart ROM", PKC_REGION_ROM);
    add_bank(out, &extendedkickmem_bank, "Extended ROM", PKC_REGION_ROM);
    for (int i = 0; i < MAX_RTG_BOARDS; i++) {
        add_bank(out, gfxmem_banks[i], "RTG VRAM", ram);
    }
    std::sort(out.begin(), out.end(),
              [](const PkcMemRegion& a, const PkcMemRegion& b) { return a.addr < b.addr; });
    return out;
}

uint64_t map_signature(void)
{
    uint64_t sig = 1469598103934665603ull;
    const auto mix = [&](uint64_t v) { sig = (sig ^ (v + 0x9e3779b97f4a7c15ull)) * 1099511628211ull; };
    const auto bank = [&](const addrbank* b) {
        if (!b) {
            mix(0);
            return;
        }
        mix(uintptr_t(b->baseaddr));
        mix(b->start);
        mix(b->allocated_size);
    };
    bank(&chipmem_bank);
    bank(&bogomem_bank);
    for (int i = 0; i < MAX_RAM_BOARDS; i++) {
        bank(&fastmem_bank[i]);
        bank(&z3fastmem_bank[i]);
    }
    bank(&z3chipmem_bank);
    bank(&a3000lmem_bank);
    bank(&a3000hmem_bank);
    bank(&kickmem_bank);
    bank(&extendedkickmem_bank);
    for (int i = 0; i < MAX_RTG_BOARDS; i++) {
        bank(gfxmem_banks[i]);
    }
    return sig;
}

} // namespace

void pkl_memory_map_refresh(void)
{
    const uint64_t sig = map_signature();
    std::lock_guard<std::mutex> lock(g_map_mutex);
    if (g_map_valid && sig == g_map_signature) {
        return;
    }
    g_map = build_map();
    g_map_signature = sig;
    g_map_valid = true;
}

void pkl_memory_map_clear(void)
{
    std::lock_guard<std::mutex> lock(g_map_mutex);
    g_map.clear();
    g_map_valid = false;
}

PkcStatus pkl_memory_map(void* rec, size_t cap, size_t* needed)
{
    std::lock_guard<std::mutex> lock(g_map_mutex);
    if (!g_map_valid) {
        return pkl_fail(PKC_E_STATE, "get_snapshot: no machine has stopped yet");
    }
    const size_t size = g_map.size() * sizeof(PkcMemRegion);
    if (needed) {
        *needed = size;
    }
    if (cap < size) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    if (size) {
        memcpy(rec, g_map.data(), size);
    }
    return PKC_OK;
}

PkcStatus pkl_read_memory(uint32_t space, uint32_t addr, void* buf, size_t len, uint32_t flags)
{
    if (space != PKC_SPACE_CPU) {
        return pkl_fail(PKC_E_UNSUPPORTED, "read_memory: only the CPU's space so far");
    }
    if (flags & PKC_MEM_BUS) {
        return pkl_fail(PKC_E_UNSUPPORTED, "read_memory: bus reads are phase 2's");
    }
    uint8_t* out = static_cast<uint8_t*>(buf);
    for (size_t i = 0; i < len; i++) {
        const uaecptr a = uaecptr(addr + uint32_t(i));
        const uae_u8* p = host_byte(a, false);
        if (!p) {
            char text[96];
            snprintf(text, sizeof(text), "read_memory: no RAM or ROM at $%08X", unsigned(a));
            return pkl_fail(PKC_E_NOT_FOUND, text);
        }
        out[i] = *p;
    }
    return PKC_OK;
}

PkcStatus pkl_write_memory(uint32_t space, uint32_t addr, const void* buf, size_t len,
                           uint32_t flags)
{
    if (space != PKC_SPACE_CPU) {
        return pkl_fail(PKC_E_UNSUPPORTED, "write_memory: only the CPU's space so far");
    }
    if (flags & ~uint32_t(PKC_MEM_BUS)) {
        return pkl_fail(PKC_E_ARGUMENT, "write_memory: flags are 0 or PKC_MEM_BUS");
    }
    // Check the whole range first, so a refused write changes nothing.
    for (size_t i = 0; i < len; i++) {
        const uaecptr a = uaecptr(addr + uint32_t(i));
        if (!host_byte(a, true)) {
            char text[96];
            snprintf(text, sizeof(text), "write_memory: no RAM at $%08X", unsigned(a));
            return pkl_fail(PKC_E_NOT_FOUND, text);
        }
    }
    const uint8_t* in = static_cast<const uint8_t*>(buf);
    for (size_t i = 0; i < len; i++) {
        *host_byte(uaecptr(addr + uint32_t(i)), true) = in[i];
    }
    return PKC_OK;
}
