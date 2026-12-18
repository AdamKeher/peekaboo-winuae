/*
 * events.cpp - Peekaboo's core: the custom register writes and the interrupts the CPU takes,
 * PKC_STREAM_REG_WRITE and PKC_STREAM_IRQ (phase 2 part G; PuAE's 0500, 1590), and the bitplane
 * and sprite pointer writes, PKC_STREAM_BPLPT and SPRPT (the second run's part E).
 *
 * Position rings, PuAE's sizes: each counts every record since its last clear and keeps the
 * newest (16384 writes, 4096 interrupts, 512 bitplane and 256 sprite pointers), so a reader
 * that remembers where it stopped takes
 * each record once, across frames and across a frame cut short by a stop. Recorded always, as
 * PuAE records them: the host reads them without switching them on. All of it on the emulation
 * thread; the API reads while that thread is parked.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "blitter.h"
#include "debug.h"

#include "peekaboo_core.h"
#include "peekaboo_hooks.h"
#include "layer.h"

#include <algorithm>
#include <cstring>
#include <vector>

// custom.cpp's Peekaboo block.
uae_u16 peekaboo_custom_bplcon0(void);
uae_u32 peekaboo_custom_bplpt(int num);
uae_u32 peekaboo_custom_sprpt(int num);
void peekaboo_custom_ddf(uae_u16* strt, uae_u16* stop);

namespace {

constexpr uint64_t kRegRing = 16384;
constexpr uint64_t kIrqRing = 4096;
static_assert(sizeof(PkcRegWriteRecord) == 20, "PuAE's adm_reg_write_event_t");
static_assert(sizeof(PkcIrqRecord) == 24, "PuAE's adm_irq_event_t");

PkcRegWriteRecord g_reg[kRegRing];
uint64_t g_reg_count = 0;
uint32_t g_reg_generation = 0;
PkcIrqRecord g_irq[kIrqRing];
uint64_t g_irq_count = 0;
uint32_t g_irq_generation = 0;

// PKC_STREAM_BUS: PuAE's adm_bus_event_t (1690), 24 bytes, its ring of 256.
struct BusRecord
{
    uint32_t addr, pc;
    uint8_t access; // 1 read, 2 write, 4 fetch
    uint8_t size;   // bytes: 1, 2 or 4 (0 another)
    uint8_t injected, pad;
    uint16_t vpos, hpos;
    uint32_t frame, cycle;
};
static_assert(sizeof(BusRecord) == 24, "PuAE's adm_bus_event_t");
constexpr uint64_t kBusRing = 256;
BusRecord g_bus[kBusRing];
uint64_t g_bus_count = 0;
uint32_t g_bus_generation = 0;

// PKC_STREAM_IDLE: Bartman's idle marks (bartman.cpp), PuAE's 0480 ring.
constexpr uint64_t kIdleRing = 256;
PkcIdleRecord g_idle[kIdleRing];
uint64_t g_idle_count = 0;
uint32_t g_idle_generation = 0;

constexpr uint64_t kBplptRing = 512;
constexpr uint64_t kSprptRing = 256;
PkcBplptRecord g_bplpt[kBplptRing];
uint64_t g_bplpt_count = 0;
uint32_t g_bplpt_generation = 0;
PkcSprptRecord g_sprpt[kSprptRing];
uint64_t g_sprpt_count = 0;
uint32_t g_sprpt_generation = 0;

// Blits, as PuAE's adm_record_blit / _end: the BLTSIZE write's line, clock, cycle and source
// (the reg_write hook), the registers as do_blitter() starts it, the end when BBUSY clears.
constexpr uint64_t kBlitRing = 512;
static_assert(sizeof(PkcBlitRecord) == 72, "PuAE's adm_blit_event_t");
PkcBlitRecord g_blit[kBlitRing];
uint64_t g_blit_count = 0;
uint32_t g_blit_generation = 0;
PkcBlitRecord g_blit_pending{};
bool g_blit_open = false; // started and not ended
struct
{
    bool set;
    uint16_t vpos, hpos;
    uint32_t cycle;
    uint8_t copper;
} g_bltsize{};
uint32_t g_blit_id = 0;
// Each word the blitter writes, with its address (PKC_STREAM_BLIT_DATA): 512K slots, 4 MB, only
// while captured; one blit takes at most 128K of them.
constexpr uint32_t kBlitDataSlots = 1u << 19;
constexpr uint32_t kBlitDataMaxPerBlit = 131072;
std::vector<PkcBlitWord> g_blit_data;
uint32_t g_blit_data_pos = 0;

// The copper's instructions, as PuAE's adm_record_copper_exec: word 1's address, both words,
// the list (1 COP1, 2 COP2: a MOVE to COPJMPx changes it; the frame starts in COP1).
constexpr uint64_t kCopperRing = 16384;
static_assert(sizeof(PkcCopperRecord) == 20, "PuAE's adm_copper_exec_event_t");
PkcCopperRecord g_cop[kCopperRing];
uint64_t g_cop_count = 0;
uint32_t g_cop_generation = 0;
uint8_t g_cop_list = 1;
// A copper step (PuAE's 1480): armed, then the instruction that completes stops the machine and
// holds the copper until the next run.
bool g_cop_step_armed = false;
bool g_cop_step_pending = false; // hit, not yet seen by the stop check
PkcCopperState g_cop_state{};

uint32_t cck_now()
{
    return uint32_t(get_cycles() / CYCLE_UNIT);
}

// The records past the cursor; more than cap: the newest cap, and the rest are lost. A cursor
// past the count means the ring was cleared since: it reads from the start.
template <class R>
PkcStatus read_ring(const R* ring, uint64_t size, uint64_t count, uint32_t generation,
                    uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const uint64_t first = count > size ? count - size : 0;
    uint64_t since = *cursor > count ? 0 : *cursor;
    uint64_t lost = since < first ? first - since : 0;
    since = std::max(since, first);
    uint64_t n = count - since;
    if (n > cap) {
        lost += n - cap;
        since = count - cap;
        n = cap;
    }
    R* out = static_cast<R*>(records);
    for (uint64_t i = 0; i < n; i++) {
        out[i] = ring[(since + i) % size];
    }
    *cursor = count;
    if (info) {
        info->record_size = sizeof(R);
        info->count = uint32_t(n);
        info->flags = lost ? PKC_STREAM_OVERFLOW : 0u;
        info->first = first;
        info->next = count;
        info->lost = lost;
        info->generation = generation;
        info->extra = 0;
    }
    return PKC_OK;
}

} // namespace

uint32_t pkl_beam_line(void)
{
    int line = vpos;
    if (current_hpos() == 0 && ++line >= current_maxvpos()) {
        line = 0;
    }
    return uint32_t(line);
}

namespace {

// A BPLxPTL write, as PuAE's custom.c records it: the pointer it makes (the hook comes before
// the write), with the display registers Agnus fetches by.
void record_bplpt(int plane, unsigned int value)
{
    PkcBplptRecord& r = g_bplpt[g_bplpt_count % kBplptRing];
    r.vpos = uint16_t(pkl_beam_line());
    r.plane = uint8_t(plane);
    r.pad = 0;
    r.ptr = (peekaboo_custom_bplpt(plane) & 0xFFFF0000u) | (value & 0xFFFEu);
    r.bplcon0 = peekaboo_custom_bplcon0();
    peekaboo_custom_ddf(&r.ddfstrt, &r.ddfstop);
    r.pad2 = 0;
    r.cycle = cck_now();
    g_bplpt_count++;
}

// A SPRxPTL write, with COLOR16-31 as last written (PuAE's adm_record_sprpt).
void record_sprpt(int sprite, unsigned int value)
{
    PkcSprptRecord& r = g_sprpt[g_sprpt_count % kSprptRing];
    r.vpos = uint16_t(pkl_beam_line());
    r.sprite = uint8_t(sprite);
    r.pad = 0;
    r.ptr = (peekaboo_custom_sprpt(sprite) & 0xFFFF0000u) | (value & 0xFFFEu);
    r.cycle = cck_now();
    for (int i = 0; i < 16; i++) {
        r.colors[i] = custom_storage[(0x1A0 >> 1) + i].value;
    }
    g_sprpt_count++;
}

} // namespace

void peekaboo_hook_reg_write(unsigned int addr, unsigned int value, unsigned int pc, int copper)
{
    if (copper == 1) {
        return; // the copper's write: custom_wput_copper's hook has it, with its address
    }
    const unsigned int reg = addr & 0x1FE;
    if (reg >= 0x0E0 && reg < 0x100 && (reg & 2)) {
        record_bplpt(int(reg - 0x0E0) >> 2, value);
    } else if (reg >= 0x120 && reg < 0x140 && (reg & 2)) {
        record_sprpt(int(reg - 0x120) >> 2, value);
    }
    if (reg == 0x024) { // DSKLEN: the transfer's PC and source, as PuAE's adm_disk_set_trigger
        pkl_disk_trigger(copper ? (pc & ~1u) : uint32_t(regs.instruction_pc), copper != 0);
    }
    if (reg == 0x058 || reg == 0x05E) { // BLTSIZE, BLTSIZH: where the blit starts, as PuAE's
        g_bltsize = {true, uint16_t(pkl_beam_line()), uint16_t(current_hpos()), cck_now(),
                     uint8_t(copper ? 1 : 0)};
    }
    PkcRegWriteRecord& r = g_reg[g_reg_count % kRegRing];
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.reg = uint16_t(addr & 0x1FE);
    r.value = uint16_t(value);
    // The copper's: custom_wput_copper() is given the copper's address past the MOVE (both its
    // words fetched), as WinUAE's own write shadow keeps it; PuAE's record has the MOVE's.
    r.pc = copper ? pc - 4 : pc;
    r.from_copper = copper ? 1 : 0;
    r.pad[0] = r.pad[1] = r.pad[2] = 0;
    r.cycle = cck_now();
    g_reg_count++;
}

PeekabooScope_irq::PeekabooScope_irq(int nr) : level(nr), from(m68k_getpc()), sr(0)
{
    MakeSR();
    sr = regs.sr;
}

PeekabooScope_irq::~PeekabooScope_irq()
{
    PkcIrqRecord& r = g_irq[g_irq_count % kIrqRing];
    r.level = uint8_t(level);
    r.pad = 0;
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.intreq = intreq;
    r.intena = intena;
    r.sr = sr;
    r.pc = from;
    r.handler = m68k_getpc();
    r.cycle = cck_now();
    g_irq_count++;
}

int peekaboo_blit_data_on = 0;
int peekaboo_copper_held = 0;

void peekaboo_hook_bus_error(unsigned int addr, bool read, bool ins, int size)
{
    BusRecord& r = g_bus[g_bus_count % kBusRing];
    r.addr = addr;
    r.pc = uint32_t(regs.instruction_pc);
    r.access = uint8_t(ins ? 4 : read ? 1 : 2);
    r.size = uint8_t(size == sz_byte ? 1 : size == sz_word ? 2 : size == sz_long ? 4 : 0);
    r.injected = uint8_t(pkl_fault_injecting() ? 1 : 0);
    r.pad = 0;
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.frame = vsync_counter;
    r.cycle = cck_now();
    g_bus_count++;
}

// UaeLib(88, 5, start): debug_start_idle (1) or debug_stop_idle (0), at the beam (bartman.cpp).
void pkl_idle_record(bool start)
{
    PkcIdleRecord& r = g_idle[g_idle_count % kIdleRing];
    r.cycle = cck_now();
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.start = start ? 1 : 0;
    r.pad[0] = r.pad[1] = r.pad[2] = 0;
    g_idle_count++;
}

void peekaboo_hook_copper_insn(unsigned int ip, unsigned int ir0, unsigned int ir1)
{
    PkcCopperRecord& r = g_cop[g_cop_count % kCopperRing];
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.addr = uint32_t(ip - 4);
    r.word1 = uint16_t(ir0);
    r.word2 = uint16_t(ir1);
    r.list = g_cop_list;
    r.pad[0] = r.pad[1] = r.pad[2] = 0;
    r.cycle = cck_now();
    g_cop_count++;
    if (!(ir0 & 1)) {
        const unsigned int reg = ir0 & 0x1FE;
        if (reg == 0x088) {
            g_cop_list = 1;
        } else if (reg == 0x08A) {
            g_cop_list = 2;
        }
    }
    if (g_cop_step_armed) {
        g_cop_step_armed = false;
        g_cop_step_pending = true;
        peekaboo_copper_held = 1;
        g_cop_state.held = 1;
        g_cop_state.step_hit = 1;
        g_cop_state.ip = r.addr;
        g_cop_state.ir0 = r.word1;
        g_cop_state.ir1 = r.word2;
        g_cop_state.vpos = r.vpos;
        g_cop_state.hpos = r.hpos;
        debug_remote_interrupt(); // the stop check, at the next instruction boundary
    }
}

void pkl_copper_frame_start(void)
{
    g_cop_list = 1;
}

void pkl_copper_step_arm(bool on)
{
    g_cop_step_armed = on;
    g_cop_step_pending = false;
    if (on) {
        g_cop_state.step_hit = 0;
    }
}

bool pkl_copper_step_take(uint32_t* ip, uint16_t* ir0, uint16_t* ir1, uint32_t* vpos,
                          uint32_t* hpos)
{
    if (!g_cop_step_pending) {
        return false;
    }
    g_cop_step_pending = false;
    *ip = g_cop_state.ip;
    *ir0 = g_cop_state.ir0;
    *ir1 = g_cop_state.ir1;
    *vpos = g_cop_state.vpos;
    *hpos = g_cop_state.hpos;
    return true;
}

void pkl_copper_release(void)
{
    peekaboo_copper_held = 0;
    g_cop_state.held = 0;
}

PkcStatus pkl_copper_state(void* rec, size_t cap, size_t* needed)
{
    if (needed) {
        *needed = sizeof(PkcCopperState);
    }
    if (!rec || cap < sizeof(PkcCopperState)) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: the record is too small");
    }
    g_cop_state.size = sizeof(PkcCopperState);
    memcpy(rec, &g_cop_state, sizeof(PkcCopperState));
    return PKC_OK;
}

uint32_t pkl_blit_current_id(void)
{
    return g_blit_pending.blit_id; // the last D write can come after BBUSY clears: still its
}

void peekaboo_hook_blit_start(void)
{
    if (!g_bltsize.set) {
        return; // a restore's restart, not a BLTSIZE write
    }
    g_bltsize.set = false;
    PkcBlitRecord& e = g_blit_pending;
    memset(&e, 0, sizeof(e));
    e.vpos = g_bltsize.vpos;
    e.hpos = g_bltsize.hpos;
    e.bltapt = blt_info.bltapt;
    e.bltbpt = blt_info.bltbpt;
    e.bltcpt = blt_info.bltcpt;
    e.bltdpt = blt_info.bltdpt;
    e.bltcon0 = blt_info.bltcon0;
    e.bltcon1 = blt_info.bltcon1;
    e.bltsize = 0; // as PuAE's: the sizes are below
    e.vblitsize = uint16_t(blt_info.vblitsize);
    e.hblitsize = uint16_t(blt_info.hblitsize);
    e.bltafwm = blt_info.bltafwm;
    e.bltalwm = blt_info.bltalwm;
    e.bltamod = uint16_t(blt_info.bltamod);
    e.bltbmod = uint16_t(blt_info.bltbmod);
    e.bltcmod = uint16_t(blt_info.bltcmod);
    e.bltdmod = uint16_t(blt_info.bltdmod);
    e.bltadat = blt_info.bltadat;
    e.bltbdat = blt_info.bltbdat;
    e.bltcdat = blt_info.bltcdat;
    e.from_copper = g_bltsize.copper;
    e.start_cycle = g_bltsize.cycle;
    e.blit_id = ++g_blit_id;
    e.data_offset = g_blit_data_pos;
    g_blit_open = true;
    if (peekaboo_ft_live) {
        pkl_ft_blit_start(); // frame timing (guestdbg.cpp)
    }
}

void peekaboo_hook_blit_end(void)
{
    if (peekaboo_ft_live) {
        pkl_ft_blit_done(); // frame timing (guestdbg.cpp)
    }
    if (!g_blit_open) {
        return;
    }
    g_blit_open = false;
    g_blit_pending.end_cycle = cck_now();
    g_blit[g_blit_count % kBlitRing] = g_blit_pending;
    g_blit_count++;
}

void peekaboo_blit_word(unsigned int addr, unsigned int w)
{
    if (g_blit_data.empty() || g_blit_pending.data_words >= kBlitDataMaxPerBlit) {
        return;
    }
    g_blit_data[g_blit_data_pos & (kBlitDataSlots - 1)] = {uint32_t(addr), uint16_t(w), 0};
    g_blit_data_pos++;
    g_blit_pending.data_words++;
    // The last D write can come after BBUSY clears: the blit's record has it too.
    if (!g_blit_open && g_blit_count > 0) {
        PkcBlitRecord& last = g_blit[(g_blit_count - 1) % kBlitRing];
        if (last.blit_id == g_blit_pending.blit_id) {
            last.data_words = g_blit_pending.data_words;
        }
    }
}

void pkl_blit_data_enable(bool on)
{
    if (on) {
        if (g_blit_data.empty()) {
            g_blit_data.assign(kBlitDataSlots, PkcBlitWord{});
        }
        peekaboo_blit_data_on = 1;
    } else {
        peekaboo_blit_data_on = 0;
        std::vector<PkcBlitWord>().swap(g_blit_data);
        g_blit_data_pos = 0;
    }
}

// One blit's words back, oldest first; none when the ring has gone past them.
size_t pkl_blit_data(uint64_t offset, void* buf, size_t count)
{
    if (g_blit_data.empty() || !buf || count == 0 || offset > 0xFFFFFFFFu) {
        return 0;
    }
    const uint32_t off = uint32_t(offset);
    const uint32_t behind = g_blit_data_pos - off;
    if (behind > kBlitDataSlots) {
        return 0;
    }
    count = std::min<size_t>(count, behind);
    PkcBlitWord* out = static_cast<PkcBlitWord*>(buf);
    for (size_t i = 0; i < count; i++) {
        out[i] = g_blit_data[(off + uint32_t(i)) & (kBlitDataSlots - 1)];
    }
    return count;
}

PkcStatus pkl_events_read(uint32_t kind, uint64_t* cursor, void* records, size_t cap,
                          PkcStreamInfo* info)
{
    switch (kind) {
    case PKC_STREAM_COPPER:
        return read_ring(g_cop, kCopperRing, g_cop_count, g_cop_generation, cursor, records, cap,
                         info);
    case PKC_STREAM_BLIT: {
        const PkcStatus s = read_ring(g_blit, kBlitRing, g_blit_count, g_blit_generation, cursor,
                                      records, cap, info);
        if (info) {
            info->extra = uint32_t(peekaboo_blit_data_on); // 1 while the words are captured
        }
        return s;
    }
    case PKC_STREAM_REG_WRITE:
        return read_ring(g_reg, kRegRing, g_reg_count, g_reg_generation, cursor, records, cap,
                         info);
    case PKC_STREAM_BPLPT:
        return read_ring(g_bplpt, kBplptRing, g_bplpt_count, g_bplpt_generation, cursor, records,
                         cap, info);
    case PKC_STREAM_SPRPT:
        return read_ring(g_sprpt, kSprptRing, g_sprpt_count, g_sprpt_generation, cursor, records,
                         cap, info);
    case PKC_STREAM_BUS:
        return read_ring(g_bus, kBusRing, g_bus_count, g_bus_generation, cursor, records, cap,
                         info);
    case PKC_STREAM_IDLE:
        return read_ring(g_idle, kIdleRing, g_idle_count, g_idle_generation, cursor, records, cap,
                         info);
    default:
        return read_ring(g_irq, kIrqRing, g_irq_count, g_irq_generation, cursor, records, cap,
                         info);
    }
}

void pkl_events_clear(uint32_t kind)
{
    switch (kind) {
    case PKC_STREAM_COPPER:
        g_cop_count = 0;
        g_cop_generation++;
        g_cop_list = 1;
        break;
    case PKC_STREAM_BLIT:
        g_blit_count = 0;
        g_blit_generation++;
        g_blit_data_pos = 0;
        break;
    case PKC_STREAM_REG_WRITE:
        g_reg_count = 0;
        g_reg_generation++;
        break;
    case PKC_STREAM_BPLPT:
        g_bplpt_count = 0;
        g_bplpt_generation++;
        break;
    case PKC_STREAM_SPRPT:
        g_sprpt_count = 0;
        g_sprpt_generation++;
        break;
    case PKC_STREAM_BUS:
        g_bus_count = 0;
        g_bus_generation++;
        break;
    case PKC_STREAM_IDLE:
        g_idle_count = 0;
        g_idle_generation++;
        break;
    default:
        g_irq_count = 0;
        g_irq_generation++;
    }
}
