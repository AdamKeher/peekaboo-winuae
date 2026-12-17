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

#include "peekaboo_core.h"
#include "peekaboo_hooks.h"
#include "layer.h"

#include <algorithm>
#include <cstring>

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

constexpr uint64_t kBplptRing = 512;
constexpr uint64_t kSprptRing = 256;
PkcBplptRecord g_bplpt[kBplptRing];
uint64_t g_bplpt_count = 0;
uint32_t g_bplpt_generation = 0;
PkcSprptRecord g_sprpt[kSprptRing];
uint64_t g_sprpt_count = 0;
uint32_t g_sprpt_generation = 0;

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

int pkl_winuae_vpos(int line, int hpos)
{
    if (hpos != 0) {
        return line;
    }
    return line > 0 ? line - 1 : current_maxvpos() - 1;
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

PkcStatus pkl_events_read(uint32_t kind, uint64_t* cursor, void* records, size_t cap,
                          PkcStreamInfo* info)
{
    switch (kind) {
    case PKC_STREAM_REG_WRITE:
        return read_ring(g_reg, kRegRing, g_reg_count, g_reg_generation, cursor, records, cap,
                         info);
    case PKC_STREAM_BPLPT:
        return read_ring(g_bplpt, kBplptRing, g_bplpt_count, g_bplpt_generation, cursor, records,
                         cap, info);
    case PKC_STREAM_SPRPT:
        return read_ring(g_sprpt, kSprptRing, g_sprpt_count, g_sprpt_generation, cursor, records,
                         cap, info);
    default:
        return read_ring(g_irq, kIrqRing, g_irq_count, g_irq_generation, cursor, records, cap,
                         info);
    }
}

void pkl_events_clear(uint32_t kind)
{
    switch (kind) {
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
    default:
        g_irq_count = 0;
        g_irq_generation++;
    }
}
