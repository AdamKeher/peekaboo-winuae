/*
 * guestdbg.cpp - ENGINE9000's guest debug registers (PuAE's 1460) and frame timing with wait
 * accounting (PuAE's 1470), the second run's part G4.
 *
 * A program instrumented for ENGINE9000 talks to its debugger through writes to the ROM at
 * $FC0000 and reads from $B7E900. The fork answers them through two banks of its own, copies of
 * the ones they cover with only some handlers replaced, mapped over bank $FC (the puts: a write
 * the ROM would drop is a register write; the reads keep the ROM's direct pointer) and bank $B7
 * (the gets of the twelve register longs; everything else goes to the bank it covered, the CIA
 * mirror on most machines). They are put back at each frame start and state load if a reset or
 * a remap took them away. Text written at $FC0000 joins the serial output; every other register
 * write is an event in a 16,384-entry ring the host drains (PKC_STREAM_GUEST_DEBUG), stamped
 * with the colour clock, the beam and the frame. A 68000 makes a long write as two word writes:
 * a long register is assembled from its bytes, and a register that acts on every write
 * (checkpoint, start, present) takes such a pair as one write.
 *
 * Frame timing (PKC_STREAM_FRAME_TIMING): for each checkpoint phase of each frame the program
 * presents, the time spent in it, the part of that the CPU spent polling DMACONR for the
 * blitter (and from which instruction: PKC_SNAP_FRAME_TIMING_SITES), the blits started in it and
 * how long they ran, and the cycles the CPU lost to the blitter on the bus or to blitter-nasty.
 * Its hooks: DMACONR reads (custom.cpp, inline and flag-tested), the CPU-wait hook's blitter
 * slots (cpuwait.cpp), blitter-nasty (newcpu.cpp) and the blit log's start and end
 * (events.cpp). Times are colour clocks. PuAE's code, line for line, but for the beam line
 * (pkl_beam_line, F45).
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <algorithm>
#include <cstring>

extern void peekaboo_serial_out_push(int c); // hostio.cpp
int peekaboo_rom_drops_writes(void);         // memory.cpp's Peekaboo block

namespace {

// ---- Guest debug registers (PuAE's 1460) ---------------------------------------------------

constexpr uint32_t kBlock = 0x00FC0000u;
constexpr uint32_t kBlockSize = 0x400u;
constexpr uint32_t kArgs = 0x00B7E900u;
constexpr uint32_t kArgCount = 10u;
constexpr uint32_t kClock = 0x00B7E928u;
constexpr int kSlots = 64;
constexpr int kNameMax = 64;
enum {
    SET_BASE = 1,
    PUSH_BASE = 2,
    BREAKPOINT = 3,
    EXIT = 4,
    PRESENT = 5,
    START = 6,
    CHECKPOINT = 7,
    CHECKPOINT_NAME = 8,
    COUNTER = 9,
    COUNTER_NAME = 10
};
constexpr int kFlagNextFrame = 1;
constexpr uint32_t kRing = 16384;
static_assert(sizeof(PkcGuestDebugRecord) == 32, "PuAE's adm_guestdbg_event_t");

PkcGuestDebugRecord g_ring[kRing];
uint32_t g_ring_write = 0, g_ring_read = 0;
uint8_t g_bytes[kBlockSize];
uint8_t g_mask[kBlockSize / 4];
uint32_t g_push_base = 0, g_push_type = 0;
uint32_t g_args[kArgCount];
char g_names[2][kSlots][kNameMax];
uint32_t g_split_pc = 0xffffffffu, g_split_off = 0, g_split_hi = 0, g_split_slot = 0;

void ft_second_word(uint32_t merged);
void ft_flush(void);
void ft_register(int kind, uint32_t value, int size, int next);
void ft_exit(void);

void event(int type, int index, uint32_t value, uint32_t value2, int flags)
{
    PkcGuestDebugRecord* e = &g_ring[g_ring_write % kRing];
    const uint64_t cck = uint64_t(get_cycles() / CYCLE_UNIT);
    e->cycle_lo = uint32_t(cck);
    e->cycle_hi = uint32_t(cck >> 32);
    e->value = value;
    e->value2 = value2;
    e->pc = regs.instruction_pc;
    e->frame = vsync_counter; // the host stamps its own frame
    e->vpos = uint16_t(pkl_beam_line());
    e->hpos = uint16_t(current_hpos());
    e->type = uint8_t(type);
    e->index = uint8_t(index);
    e->flags = uint8_t(flags);
    e->pad = 0;
    g_ring_write++;
}

// A name is read when its pointer is written: it may be on the stack a moment later. Only from
// memory with no side effects to reading it (RAM, ROM), never the chipset.
void read_name(char* out, uint32_t ptr)
{
    int i = 0;
    for (; ptr && i < kNameMax - 1; i++, ptr++) {
        const addrbank& ab = get_mem_bank(ptr);
        if (!(ab.flags & (ABFLAG_RAM | ABFLAG_ROM)) || !ab.check(ptr, 1)) {
            break;
        }
        const uae_u8 c = *ab.xlateaddr(ptr);
        if (!c) {
            break;
        }
        out[i] = char(c);
    }
    out[i] = 0;
}

void commit(uint32_t reg)
{
    const uint8_t* p = &g_bytes[reg * 4];
    const uint32_t v =
        (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    switch (reg) {
        case 1:
        case 2:
        case 3:
            event(SET_BASE, int(reg) - 1, v & 0x00ffffffu, 0, 0);
            return;
        case 4:
            event(BREAKPOINT, 0, v & 0x00ffffffu, 0, 0);
            return;
        case 5:
            g_push_base = v;
            return;
        case 6:
            g_push_type = v;
            return;
        case 7:
            if (g_push_type <= 2) {
                event(PUSH_BASE, int(g_push_type), g_push_base & 0x00ffffffu, v, 0);
            }
            return;
        default:
            break;
    }
    if (reg >= 0x40 && reg < 0x80) {
        read_name(g_names[0][reg - 0x40], v);
        event(CHECKPOINT_NAME, int(reg - 0x40), v, 0, 0);
    } else if (reg >= 0x80 && reg < 0xc0) {
        read_name(g_names[1][reg - 0x80], v);
        event(COUNTER_NAME, int(reg - 0x80), v, 0, 0);
    } else if (reg >= 0xc0) {
        event(COUNTER, int(reg - 0xc0), v, 0, 0);
    }
}

void first_word(uint32_t off, uint32_t value, int size)
{
    if (size != 2) {
        return;
    }
    g_split_pc = regs.instruction_pc;
    g_split_off = off;
    g_split_hi = value & 0xffffu;
    g_split_slot = g_ring_write - 1;
}

// A write in the block at $FC0000 the ROM would drop.
void guest_write(uint32_t addr, uint32_t value, int size)
{
    const uint32_t off = (addr & 0x00ffffffu) - kBlock;
    if (size == 2 && g_split_pc == regs.instruction_pc && off == g_split_off + 2 &&
        g_split_slot + 1 == g_ring_write) {
        PkcGuestDebugRecord* e = &g_ring[g_split_slot % kRing];
        const uint32_t v = (g_split_hi << 16) | (value & 0xffffu);
        if (e->type == CHECKPOINT) {
            e->index = uint8_t(v & 0xffu);
            e->value = v & 0xffu;
        } else {
            e->value = v;
        }
        g_split_pc = 0xffffffffu;
        ft_second_word(v);
        return;
    }
    g_split_pc = 0xffffffffu;
    ft_flush();
    if (off == 0x00) {
        for (int i = size - 1; i >= 0; i--) {
            peekaboo_serial_out_push(int((value >> (i * 8)) & 0xffu));
        }
        return;
    }
    if (off == 0x20) {
        event(CHECKPOINT, int(value & 0xffu), value & 0xffu, 0, 0);
        first_word(off, value, size);
        ft_register(1, value, size, 0);
        return;
    }
    if (off >= 0x24 && off < 0x28) {
        const uint32_t word = size == 4 ? value >> 16 : value & 0xffffu;
        if (off == 0x24 && size >= 2 && word == 0xdeadu) {
            event(EXIT, 0, word, 0, 0);
            ft_exit();
        }
        return;
    }
    if (off >= 0x28 && off < 0x2c) {
        event(START, 0, value, 0, 0);
        first_word(off, value, size);
        ft_register(2, value, size, 0);
        return;
    }
    if (off == 0x2c) {
        // The picture is the next frame's when the beam is already showing the old one (PuAE's
        // rule).
        const int line = int(pkl_beam_line());
        const int next = line <= maxvpos_display_vsync + 1 || line >= minfirstline;
        event(PRESENT, 0, value, 0, next ? kFlagNextFrame : 0);
        first_word(off, value, size);
        ft_register(3, value, size, next);
        return;
    }
    for (int i = 0; i < size; i++) {
        const uint32_t o = off + uint32_t(i);
        if (o >= kBlockSize || o < 4 || (o >= 0x20 && o < 0x30)) {
            continue;
        }
        const uint32_t reg = o >> 2;
        g_bytes[o] = uint8_t(value >> ((size - 1 - i) * 8));
        g_mask[reg] |= uint8_t(1u << (o & 3u));
        if (g_mask[reg] == 0x0fu) {
            g_mask[reg] = 0;
            commit(reg);
        }
    }
}

// A read in bank $B7: false for any address that is not a register.
bool guest_read(uint32_t addr, int size, uae_u32* value)
{
    const uint32_t a = addr & 0x00ffffffu;
    if (a < kArgs || a + uint32_t(size) > kClock + 4) {
        return false;
    }
    uae_u32 v = 0;
    for (int i = 0; i < size; i++) {
        const uint32_t b = a + uint32_t(i);
        const uint32_t reg = b & ~3u;
        const uint32_t word = reg == kClock ? uint32_t(uint64_t(get_cycles() / CYCLE_UNIT) / 4u)
                                            : g_args[(reg - kArgs) >> 2];
        v = (v << 8) | ((word >> ((3u - (b & 3u)) * 8u)) & 0xffu);
    }
    *value = v;
    return true;
}

// ---- The two banks -------------------------------------------------------------------------

addrbank g_rom_bank;             // bank $FC with the puts replaced
addrbank* g_rom_under = nullptr; // the bank it covers
addrbank g_b7_bank;              // bank $B7 with the gets replaced
addrbank* g_b7_under = nullptr;

bool in_block(uaecptr addr)
{
    const uint32_t a = uint32_t(addr) & 0x00ffffffu;
    return a >= kBlock && a < kBlock + kBlockSize && peekaboo_rom_drops_writes();
}

void REGPARAM2 rom_lput(uaecptr addr, uae_u32 v)
{
    if (in_block(addr)) {
        guest_write(addr, v, 4);
    } else {
        g_rom_under->lput(addr, v);
    }
}
void REGPARAM2 rom_wput(uaecptr addr, uae_u32 v)
{
    if (in_block(addr)) {
        guest_write(addr, v & 0xffff, 2);
    } else {
        g_rom_under->wput(addr, v);
    }
}
void REGPARAM2 rom_bput(uaecptr addr, uae_u32 v)
{
    if (in_block(addr)) {
        guest_write(addr, v & 0xff, 1);
    } else {
        g_rom_under->bput(addr, v);
    }
}
uae_u32 REGPARAM2 b7_lget(uaecptr addr)
{
    uae_u32 v;
    return guest_read(addr, 4, &v) ? v : g_b7_under->lget(addr);
}
uae_u32 REGPARAM2 b7_wget(uaecptr addr)
{
    uae_u32 v;
    return guest_read(addr, 2, &v) ? v : g_b7_under->wget(addr);
}
uae_u32 REGPARAM2 b7_bget(uaecptr addr)
{
    uae_u32 v;
    return guest_read(addr, 1, &v) ? v : g_b7_under->bget(addr);
}

// ---- Frame timing (PuAE's 1470) ------------------------------------------------------------

constexpr int kPhases = 64;
constexpr uint32_t kSites = 128;
constexpr uint32_t kFtRing = 16384;
static_assert(sizeof(PkcFrameTimingRecord) == 56, "PuAE's adm_ft_record_t");
static_assert(sizeof(PkcFrameTimingSite) == 32, "PuAE's adm_ft_site_t");

struct Phase
{
    uint64_t phase, poll, blit, stall, poll_stall, nasty, poll_nasty; // get_cycles() units
    uint32_t polls, blits;
    uint16_t first_line;
    uint8_t seen;
};

int g_ft_mode = 0; // 0 off, 1 on, 2 while the program's start register is set
Phase g_phases[kPhases];
uint64_t g_site_cycles[kSites], g_site_longest[kSites];
uint32_t g_site_pc[kSites], g_site_phase[kSites], g_site_count_of[kSites];
uint32_t g_site_count = 0;
int g_site_overflow = 0;
int g_cur = -1;
uint32_t g_ft_frame = 0;
uint16_t g_start_line = 0;
uint64_t g_phase_start = 0, g_poll_start = 0, g_blit_start_at = 0;
uint32_t g_poll_pc = 0;
int g_poll_phase = 0, g_blit_phase = 0;
PkcFrameTimingRecord g_ft_ring[kFtRing];
uint32_t g_ft_write = 0, g_ft_read = 0;
int g_pending = 0; // 1 checkpoint, 2 start, 3 present
uint32_t g_pending_value = 0;
uint64_t g_pending_cycle = 0;
int g_pending_line = 0, g_pending_next = 0;
uint32_t g_pending_pc = 0;

uint64_t since(uint64_t start, uint64_t now) { return now >= start ? now - start : 0; }

uint32_t cck(uint64_t cycles)
{
    const uint64_t c = cycles / CYCLE_UNIT;
    return c > 0xffffffffu ? 0xffffffffu : uint32_t(c);
}

void set_capture(int on)
{
    on = on ? 1 : 0;
    if (on == peekaboo_ft_live) {
        return;
    }
    if (on) {
        // The poll sites belong to one capture; they stay readable after it ends.
        g_site_count = 0;
        g_site_overflow = 0;
        g_ft_frame = 0;
    }
    peekaboo_ft_live = on;
    g_cur = -1;
    g_poll_start = 0;
    g_blit_start_at = 0;
    g_pending = 0;
}

void checkpoint_at(uint32_t index, uint64_t now, int line)
{
    if (!peekaboo_ft_live || index >= uint32_t(kPhases)) {
        return;
    }
    if (index == 0) {
        memset(g_phases, 0, sizeof(g_phases));
        g_poll_start = 0;
        g_blit_start_at = 0;
        g_start_line = uint16_t(line);
    } else if (g_cur < 0) {
        return;
    } else {
        g_phases[g_cur].phase += since(g_phase_start, now);
    }
    Phase* p = &g_phases[index];
    if (!p->seen) {
        p->first_line = uint16_t(line);
        p->seen = 1;
    }
    g_cur = int(index);
    g_phase_start = now;
}

void present_at(uint32_t flags, int next, uint64_t now, int line)
{
    if (!peekaboo_ft_live || g_cur < 0) {
        return;
    }
    g_phases[g_cur].phase += since(g_phase_start, now);
    ++g_ft_frame;
    for (int i = 0; i < kPhases; i++) {
        const Phase* p = &g_phases[i];
        if (!p->seen) {
            continue;
        }
        PkcFrameTimingRecord* r = &g_ft_ring[g_ft_write % kFtRing];
        memset(r, 0, sizeof(*r));
        r->frame = g_ft_frame;
        r->flags = flags;
        r->start_line = g_start_line;
        r->first_line = p->first_line;
        r->present_line = uint16_t(line);
        r->phase = uint8_t(i);
        r->next_frame = next ? 1 : 0;
        r->phase_cck = cck(p->phase);
        r->polls = p->polls;
        r->poll_cck = cck(p->poll);
        r->blits = p->blits;
        r->blit_cck = cck(p->blit);
        r->stall_cck = cck(p->stall);
        r->poll_stall_cck = cck(p->poll_stall);
        r->nasty_cck = cck(p->nasty);
        r->poll_nasty_cck = cck(p->poll_nasty);
        g_ft_write++;
    }
    g_cur = -1;
}

void start_write(uint32_t value)
{
    if (g_ft_mode == 2) {
        set_capture(value != 0);
    }
}

// Apply a held word write as it was: it was not half of a long.
void ft_flush(void)
{
    const int kind = g_pending;
    if (!kind) {
        return;
    }
    g_pending = 0;
    if (kind == 1) {
        checkpoint_at(g_pending_value & 0xffu, g_pending_cycle, g_pending_line);
    } else if (kind == 2) {
        start_write(g_pending_value);
    } else {
        present_at(g_pending_value, g_pending_next, g_pending_cycle, g_pending_line);
    }
}

// From a hook: apply a held write only once the CPU has moved on. Between the two words of one
// long write the CPU can wait for the bus, and that wait must not apply the first word as if it
// were the whole write.
void flush_hook(void)
{
    if (g_pending && regs.instruction_pc != g_pending_pc) {
        ft_flush();
    }
}

// A write to the checkpoint (1), start (2) or present (3) register.
void ft_register(int kind, uint32_t value, int size, int next)
{
    if (!g_ft_mode) {
        return;
    }
    const uint64_t now = get_cycles();
    const int line = int(pkl_beam_line());
    if (size == 2) {
        g_pending = kind;
        g_pending_value = value;
        g_pending_cycle = now;
        g_pending_line = line;
        g_pending_next = next;
        g_pending_pc = regs.instruction_pc;
        return;
    }
    if (kind == 1) {
        checkpoint_at(value & 0xffu, now, line);
    } else if (kind == 2) {
        start_write(value);
    } else {
        present_at(value, next, now, line);
    }
}

// The second word of a long write whose first word was held: apply it as one long.
void ft_second_word(uint32_t merged)
{
    if (!g_pending) {
        return;
    }
    g_pending_value = merged;
    ft_flush();
}

void ft_exit(void)
{
    ft_flush();
    set_capture(0);
}

template <class R>
int drain(const R* ring, uint32_t cap, uint32_t& write, uint32_t& read, R* out, int max,
          uint32_t* dropped)
{
    uint32_t avail = write - read;
    uint32_t lost = 0;
    if (avail > cap) {
        lost = avail - cap;
        read += lost;
        avail = cap;
    }
    if (dropped) {
        *dropped = lost;
    }
    if (!out || max <= 0) {
        return int(avail);
    }
    const uint32_t n = uint32_t(max) < avail ? uint32_t(max) : avail;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = ring[(read + i) % cap];
    }
    read += n;
    return int(n);
}

} // namespace

int peekaboo_ft_live = 0;

// custom.cpp's DMACONR read, while a capture runs.
void peekaboo_ft_poll(uint32_t pc, uint32_t status)
{
    flush_hook();
    if (g_cur < 0) {
        return;
    }
    const uint64_t now = get_cycles();
    if (status & 0x4000) {
        if (g_poll_start == 0 || pc != g_poll_pc) {
            g_poll_start = now;
            g_poll_pc = pc;
            g_poll_phase = g_cur;
        }
        return;
    }
    if (g_poll_start == 0 || pc != g_poll_pc) {
        return;
    }
    const uint64_t duration = since(g_poll_start, now);
    g_poll_start = 0;
    const int phase = g_poll_phase;
    g_phases[phase].poll += duration;
    g_phases[phase].polls++;
    uint32_t i = 0;
    for (; i < g_site_count; i++) {
        if (g_site_pc[i] == pc && g_site_phase[i] == uint32_t(phase)) {
            break;
        }
    }
    if (i == g_site_count) {
        if (i >= kSites) {
            g_site_overflow = 1;
            return;
        }
        g_site_count++;
        g_site_pc[i] = pc;
        g_site_phase[i] = uint32_t(phase);
        g_site_cycles[i] = 0;
        g_site_longest[i] = 0;
        g_site_count_of[i] = 0;
    }
    g_site_cycles[i] += duration;
    g_site_count_of[i]++;
    if (duration > g_site_longest[i]) {
        g_site_longest[i] = duration;
    }
}

// cpuwait.cpp: a cycle the CPU waited for a slot the blitter had (PuAE's bus stall).
void pkl_ft_bus_stall(uint32_t pc)
{
    flush_hook();
    if (g_cur < 0) {
        return;
    }
    Phase* p = &g_phases[g_cur];
    p->stall += CYCLE_UNIT;
    if (g_poll_start && pc == g_poll_pc) {
        p->poll_stall += CYCLE_UNIT;
    }
}

// newcpu.cpp's blitter-nasty loop.
void peekaboo_ft_nasty(uint32_t cycles)
{
    flush_hook();
    if (g_cur < 0) {
        return;
    }
    Phase* p = &g_phases[g_cur];
    p->nasty += cycles;
    if (g_poll_start) {
        p->poll_nasty += cycles;
    }
}

// events.cpp's blit log: a blit starts, a blit ends.
void pkl_ft_blit_start(void)
{
    flush_hook();
    if (g_cur < 0) {
        return;
    }
    g_blit_start_at = get_cycles();
    g_blit_phase = g_cur;
    g_phases[g_cur].blits++;
}

void pkl_ft_blit_done(void)
{
    flush_hook();
    if (g_blit_start_at == 0) {
        return;
    }
    g_phases[g_blit_phase].blit += since(g_blit_start_at, get_cycles());
    g_blit_start_at = 0;
}

// Bank $FC and bank $B7 ours again, after a reset or a remap took them (frame start, state load).
// Not while a memwatch node holds the bank (its copy calls the bank it covered, ours or not): the
// node's release puts that bank back, and the next frame start takes it.
void pkl_guestdbg_install(void)
{
    addrbank* rom = mem_banks[kBlock >> 16];
    if (rom && rom != &g_rom_bank && get_mem_bank_real(kBlock) == rom) {
        g_rom_under = rom;
        g_rom_bank = *rom;
        g_rom_bank.lput = rom_lput;
        g_rom_bank.wput = rom_wput;
        g_rom_bank.bput = rom_bput;
        g_rom_bank.baseaddr_direct_w = nullptr;
        map_banks_quick(&g_rom_bank, kBlock >> 16, 1, 1);
    }
    addrbank* b7 = mem_banks[kArgs >> 16];
    if (b7 && b7 != &g_b7_bank && get_mem_bank_real(kArgs) == b7) {
        g_b7_under = b7;
        g_b7_bank = *b7;
        g_b7_bank.lget = b7_lget;
        g_b7_bank.wget = b7_wget;
        g_b7_bank.bget = b7_bget;
        g_b7_bank.baseaddr_direct_r = nullptr;
        map_banks_quick(&g_b7_bank, kArgs >> 16, 1, 1);
    }
}

PkcStatus pkl_guestdbg_set_arg(uint32_t index, uint32_t value)
{
    if (index >= kArgCount) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set: an argument register is 0-9");
    }
    g_args[index] = value;
    return PKC_OK;
}

PkcStatus pkl_guestdbg_get_arg(uint32_t index, int64_t* value)
{
    if (index >= kArgCount) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_get: an argument register is 0-9");
    }
    *value = g_args[index];
    return PKC_OK;
}

// PKC_SNAP_GUEST_DEBUG_NAME: index the slot, + 0x100 for a counter's name; no NUL, may be empty.
PkcStatus pkl_guestdbg_name(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (index > 0x1FF || (index & 0xFF) >= uint32_t(kSlots)) {
        if (index > 0x1FF) {
            return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: no such guest-debug slot");
        }
        if (needed) {
            *needed = 0;
        }
        return PKC_OK;
    }
    const char* name = g_names[index >= 0x100 ? 1 : 0][index & 0xFF];
    const size_t size = strnlen(name, kNameMax - 1);
    if (needed) {
        *needed = size;
    }
    if (cap < size) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    if (size) {
        memcpy(rec, name, size);
    }
    return PKC_OK;
}

// PKC_STREAM_GUEST_DEBUG (drained).
PkcStatus pkl_guestdbg_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    uint32_t dropped = 0;
    const int max = int(std::min<size_t>(cap, kRing));
    const int n = drain(g_ring, kRing, g_ring_write, g_ring_read,
                        static_cast<PkcGuestDebugRecord*>(records), max, &dropped);
    const int got = records && max > 0 ? n : 0;
    *cursor += uint64_t(got);
    if (info) {
        info->record_size = sizeof(PkcGuestDebugRecord);
        info->count = uint32_t(got);
        info->flags = dropped ? PKC_STREAM_OVERFLOW : 0u;
        info->first = *cursor - uint64_t(got);
        info->next = *cursor;
        info->lost = dropped;
        info->generation = 0;
        info->extra = 0;
    }
    return PKC_OK;
}

void pkl_guestdbg_clear(void) { g_ring_read = g_ring_write; }

// PKC_STREAM_FRAME_TIMING: config (the mode while enabled), the drained records, the state.
void pkl_ft_set_mode(int mode)
{
    g_ft_mode = (mode == 1 || mode == 2) ? mode : 0;
    set_capture(0);
    set_capture(g_ft_mode == 1);
}

// bit 0-1 the mode, bit 2 capturing now, bit 3 the poll-site table filled up.
uint32_t pkl_ft_state(void)
{
    return uint32_t(g_ft_mode | (peekaboo_ft_live ? 4 : 0) | (g_site_overflow ? 8 : 0));
}

PkcStatus pkl_ft_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    uint32_t dropped = 0;
    const int max = int(std::min<size_t>(cap, kFtRing));
    const int n = drain(g_ft_ring, kFtRing, g_ft_write, g_ft_read,
                        static_cast<PkcFrameTimingRecord*>(records), max, &dropped);
    const int got = records && max > 0 ? n : 0;
    *cursor += uint64_t(got);
    if (info) {
        info->record_size = sizeof(PkcFrameTimingRecord);
        info->count = uint32_t(got);
        info->flags = dropped ? PKC_STREAM_OVERFLOW : 0u;
        info->first = *cursor - uint64_t(got);
        info->next = *cursor;
        info->lost = dropped;
        info->generation = 0;
        info->extra = pkl_ft_state();
    }
    return PKC_OK;
}

void pkl_ft_clear(void) { g_ft_read = g_ft_write; }

// PKC_SNAP_FRAME_TIMING_SITES: the blitter-poll sites of the current (or last) capture.
PkcStatus pkl_ft_sites(void* rec, size_t cap, size_t* needed)
{
    const size_t size = size_t(g_site_count) * sizeof(PkcFrameTimingSite);
    if (needed) {
        *needed = size;
    }
    if (cap < size) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    PkcFrameTimingSite* out = static_cast<PkcFrameTimingSite*>(rec);
    for (uint32_t i = 0; i < g_site_count; i++) {
        out[i].pc = g_site_pc[i];
        out[i].phase = g_site_phase[i];
        out[i].count = g_site_count_of[i];
        out[i].pad = 0;
        out[i].cycles = g_site_cycles[i] / CYCLE_UNIT;
        out[i].longest = g_site_longest[i] / CYCLE_UNIT;
    }
    return PKC_OK;
}
