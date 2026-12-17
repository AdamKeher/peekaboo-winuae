/*
 * bartman.cpp - Bartman's uaelib gateway (vscode-amiga-debug's debug_*() calls; PuAE's 0350-0370),
 * the second run's group 7 stretch.
 *
 * A Bartman program calls UaeLib(88, command, argument) at $F0FF60 when the word there is $4EB9 or
 * $A00E, which is WinUAE's own uaelib trap: so the fork needs no gate of its own (PuAE builds a JSR
 * one), only the boot ROM (PKC_KNOB_FORCE_BOOT_ROM, boot_rom_uae=full) and uaelib's case 88 (one
 * hook line in uaelib.cpp). Command 4 registers a bitmap, palette, copper list or the like (a
 * 50-byte struct on the guest's stack, so its fields are copied at the call), 6 unregisters one by
 * address, 5 marks the start or end of idle time (PKC_STREAM_IDLE, events.cpp; PuAE's 0480).
 *
 * The registry is PuAE's: 256 slots, a registration at an address already held overwrites it, and
 * a generation moves on every change. PKC_SNAP_DEBUG_RESOURCES serves it,
 * PKC_ACTION_CLEAR_DEBUG_RESOURCES empties it (the host does at each program load), and
 * PKC_SNAP_DEBUG_GATE says what is at $F0FF60.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "autoconf.h"
#include "traps.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <cstring>

namespace {

constexpr int kResources = 256; // PuAE's ADM_MAX_DEBUG_RESOURCES
static_assert(sizeof(PkcDebugResource) == 56, "PuAE's adm_debug_resource_t");

PkcDebugResource g_res[kResources];
uint32_t g_generation = 0;
bool g_force = false;

constexpr uae_u32 kRegister = 4;   // barto_cmd_register_resource
constexpr uae_u32 kSetIdle = 5;    // barto_cmd_set_idle
constexpr uae_u32 kUnregister = 6; // barto_cmd_unregister_resource

void register_resource(TrapContext* ctx, uaecptr arg)
{
    // vscode-amiga-debug's struct debug_resource: address, size, name[32], type, flags, then
    // width/height/planes for a bitmap or the entry count (at width) for a palette.
    PkcDebugResource r{};
    r.address = trap_get_long(ctx, arg + 0);
    r.length = trap_get_long(ctx, arg + 4);
    for (int i = 0; i < 31; i++) {
        r.name[i] = char(trap_get_byte(ctx, arg + 8 + i));
    }
    r.name[31] = 0;
    r.type = trap_get_word(ctx, arg + 40);
    r.flags = trap_get_word(ctx, arg + 42);
    r.width = int16_t(trap_get_word(ctx, arg + 44));
    r.height = int16_t(trap_get_word(ctx, arg + 46));
    r.planes = int16_t(trap_get_word(ctx, arg + 48));
    r.entries = r.width;
    r.active = 1;
    int slot = -1;
    for (int i = 0; i < kResources; i++) {
        if (g_res[i].active && g_res[i].address == r.address) {
            slot = i;
            break;
        }
        if (slot < 0 && !g_res[i].active) {
            slot = i;
        }
    }
    if (slot < 0) {
        return;
    }
    g_res[slot] = r;
    g_generation++;
}

void unregister_resource(uint32_t address)
{
    for (int i = 0; i < kResources; i++) {
        if (g_res[i].active && g_res[i].address == address) {
            g_res[i].active = 0;
            g_generation++;
        }
    }
}

} // namespace

// uaelib.cpp's uaelib_demux_common, case 88. A simple trap: ctx is null and the trap_get_*
// calls read the guest's memory directly.
uae_u32 peekaboo_hook_uaelib_barto(TrapContext* ctx, uae_u32 command, uae_u32 arg)
{
    if (command == kRegister) {
        register_resource(ctx, arg);
    } else if (command == kUnregister) {
        unregister_resource(arg);
    } else if (command == kSetIdle) {
        pkl_idle_record(arg != 0); // PKC_STREAM_IDLE (events.cpp)
    }
    return 0;
}

void pkl_bartman_clear(void)
{
    memset(g_res, 0, sizeof(g_res));
    g_generation++;
}

bool pkl_bartman_force_boot_rom(void) { return g_force; }

void pkl_bartman_set_force_boot_rom(bool on) { g_force = on; }

PkcStatus pkl_bartman_resources(void* rec, size_t cap, size_t* needed)
{
    int all = 0;
    for (const PkcDebugResource& r : g_res) {
        all += r.active ? 1 : 0;
    }
    if (needed) {
        *needed = sizeof(PkcSnapHeader) + size_t(all) * sizeof(PkcDebugResource);
    }
    if (!rec || cap < sizeof(PkcSnapHeader)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    uint8_t* out = static_cast<uint8_t*>(rec);
    const size_t room = (cap - sizeof(PkcSnapHeader)) / sizeof(PkcDebugResource);
    uint32_t n = 0;
    for (const PkcDebugResource& r : g_res) {
        if (r.active && n < room) {
            memcpy(out + sizeof(PkcSnapHeader) + n * sizeof(PkcDebugResource), &r, sizeof(r));
            n++;
        }
    }
    PkcSnapHeader head{};
    head.size = sizeof(PkcSnapHeader);
    head.count = n;
    head.record_size = sizeof(PkcDebugResource);
    head.generation = g_generation;
    memcpy(out, &head, sizeof(head));
    return PKC_OK;
}

// What is at $F0FF60 (the gate's word read from the machine), the boot ROM WinUAE chose, and the
// knob.
PkcStatus pkl_bartman_gate(void* rec, size_t cap, size_t* needed)
{
    PkcDebugGate g{};
    g.size = sizeof(PkcDebugGate);
    g.gate_addr = rtarea_base + 0xFF60;
    g.opcode = get_word(g.gate_addr);
    g.boot_rom_type = uae_boot_rom_type;
    g.force = g_force ? 1 : 0;
    if (needed) {
        *needed = sizeof(g);
    }
    if (!rec || cap < sizeof(g)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, &g, sizeof(g));
    return PKC_OK;
}
