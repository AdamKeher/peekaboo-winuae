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
 * Commands 0 to 3 are the drawing (PuAE's 1520, the third run's part D): debug_clear(),
 * debug_rect(), debug_filled_rect() and debug_text(), with a2 = left << 16 | top, a3 = right << 16
 * | bottom (text: the string's address) and a4 = 0x00RRGGBB. The list is what the program has
 * drawn since its last clear, 1024 entries then a dropped count, coordinates as the program gave
 * them (hires pixels by interlaced lines), text copied at the call (it may sit on the guest's
 * stack), up to 63 characters. PKC_STREAM_DEBUG_DRAW serves it in PuAE's adm_dd_entry_t; the
 * generation moves on every call and clear, `extra` counts the calls.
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

constexpr uae_u32 kText = 3;       // barto_cmd_text (0 clear, 1 rect, 2 filled rect)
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

// PuAE's adm_dd_entry_t.
struct DrawEntry
{
    int16_t x0, y0, x1, y1; // text: x1/y1 = x0/y0
    uint32_t rgb;           // 0x00RRGGBB
    uint8_t cmd;            // 1 rect, 2 filled rect, 3 text
    uint8_t pad[3];
    char text[64];
};
static_assert(sizeof(DrawEntry) == 80, "PuAE's adm_dd_entry_t");

constexpr int kDrawMax = 1024; // PuAE's ADM_DD_MAX
DrawEntry g_draw[kDrawMax];
int g_draw_used = 0;
uint32_t g_draw_generation = 0;
uint32_t g_draw_dropped = 0;
uint32_t g_draw_calls = 0;

void draw(TrapContext* ctx, uae_u32 cmd, uae_u32 a, uae_u32 b, uae_u32 rgb)
{
    g_draw_calls++;
    g_draw_generation++;
    if (cmd == 0) {
        g_draw_used = 0;
        g_draw_dropped = 0;
        return;
    }
    if (g_draw_used >= kDrawMax) {
        g_draw_dropped++;
        return;
    }
    DrawEntry& e = g_draw[g_draw_used++];
    e = DrawEntry{};
    e.x0 = int16_t(a >> 16);
    e.y0 = int16_t(a & 0xffff);
    if (cmd == kText) {
        e.x1 = e.x0;
        e.y1 = e.y0;
        for (int i = 0; b && i < 63; i++) {
            e.text[i] = char(trap_get_byte(ctx, b + i));
            if (!e.text[i]) {
                break;
            }
        }
    } else {
        e.x1 = int16_t(b >> 16);
        e.y1 = int16_t(b & 0xffff);
    }
    e.rgb = rgb & 0xffffff;
    e.cmd = uint8_t(cmd);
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
uae_u32 peekaboo_hook_uaelib_barto(TrapContext* ctx, uae_u32 command, uae_u32 arg, uae_u32 arg3,
                                   uae_u32 arg4)
{
    if (command <= kText) {
        draw(ctx, command, arg, arg3, arg4);
    } else if (command == kRegister) {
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

// As PuAE's adm_get_debug_draw: the list in drawing order from the cursor; `lost` the dropped
// count, `generation` the core's, `extra` every call made.
PkcStatus pkl_debug_draw_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t skip = *cursor > uint64_t(g_draw_used) ? uint64_t(g_draw_used) : *cursor;
    size_t n = size_t(uint64_t(g_draw_used) - skip);
    if (n > cap) {
        n = cap;
    }
    if (n) {
        memcpy(records, g_draw + skip, n * sizeof(DrawEntry));
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(DrawEntry);
        info->count = uint32_t(n);
        info->flags = g_draw_dropped ? PKC_STREAM_OVERFLOW : 0u;
        info->first = 0;
        info->next = *cursor;
        info->lost = g_draw_dropped;
        info->generation = g_draw_generation;
        info->extra = g_draw_calls;
    }
    return PKC_OK;
}

// As PuAE's adm_clear_debug_draw: the host's at a reset or a program's load.
void pkl_debug_draw_clear(void)
{
    g_draw_used = 0;
    g_draw_dropped = 0;
    g_draw_generation++;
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
