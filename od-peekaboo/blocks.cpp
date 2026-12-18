/*
 * blocks.cpp - the chipset write blocks and the blitter's kill switch (PuAE's 1040 and 1050), the
 * third run's part D3 and D4.
 *
 * PKC_KNOB_COPPER_BLOCK drops every copper write on the lines it names, before WinUAE's DMA
 * record, the memory watches or the register-write stream see it: the copper still runs.
 * PKC_KNOB_BPLPTR_BLOCK drops the copper's writes to BPL1PT-BPL6PT (a plane mask) on the lines it
 * names, after those have seen them; a CPU write still lands. Both take a PkcLineRange through
 * knob_set_block (value: on, or the plane mask), any time, machine or not; a range given high to
 * low is the same range, and lines are clamped to 0..2047.
 * PKC_KNOB_BLITTER_WRITES (on by default) at 0 drops each word the blitter writes, with its
 * record in the blit stream, and leaves the rest of the blit alone: cycles, BLTSIZE, BBUSY, the
 * interrupt and the chipset bus latch.
 *
 * The hooks are inline and flag-tested in peekaboo_hooks.h: custom.cpp's custom_wput_copper() and
 * blitter.cpp's blit_chipmem_agnus_wput().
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

int peekaboo_copper_block_on = 0;
int peekaboo_bplptr_block_on = 0;
int peekaboo_blitter_writes_off = 0;

namespace {

// PuAE's defaults (adm_chipset_blocks.inc); the host sends its own with each change.
int g_copper_start = 52;
int g_copper_end = 308;
int g_bplptr_mask = 0;
int g_bplptr_start = 52;
int g_bplptr_end = 308;

int clamp_line(int line)
{
    if (line < 0) {
        return 0;
    }
    if (line >= MAXVPOS_LINES_ECS) {
        return MAXVPOS_LINES_ECS - 1;
    }
    return line;
}

bool in_range(int line, int first, int last)
{
    if (first > last) {
        const int t = first;
        first = last;
        last = t;
    }
    return line >= first && line <= last;
}

} // namespace

bool peekaboo_copper_line_blocked(void) { return in_range(vpos, g_copper_start, g_copper_end); }

void peekaboo_copper_bplptr_block(int reg, int* chips)
{
    reg &= 0x1fe;
    if (reg < 0x0e0 || reg > 0x0f6) {
        return; // BPL1PT-BPL6PT only: BPL7PT and BPL8PT are AGA's, as PuAE's hook
    }
    if (!(g_bplptr_mask & (1 << ((reg - 0x0e0) >> 2)))) {
        return;
    }
    if (in_range(vpos, g_bplptr_start, g_bplptr_end)) {
        *chips = 0;
    }
}

void peekaboo_blit_write_dropped(unsigned int w) { regs.chipset_latch_rw = w; }

PkcStatus pkl_blocks_set(uint32_t kind, const PkcLineRange& range)
{
    if (kind == PKC_KNOB_COPPER_BLOCK) {
        g_copper_start = clamp_line(range.first_line);
        g_copper_end = clamp_line(range.last_line);
        peekaboo_copper_block_on = range.value != 0;
    } else {
        g_bplptr_start = clamp_line(range.first_line);
        g_bplptr_end = clamp_line(range.last_line);
        g_bplptr_mask = range.value & 0x3f;
        peekaboo_bplptr_block_on = g_bplptr_mask != 0;
    }
    return PKC_OK;
}

void pkl_blocks_get(uint32_t kind, PkcLineRange* range)
{
    if (kind == PKC_KNOB_COPPER_BLOCK) {
        range->value = peekaboo_copper_block_on;
        range->first_line = g_copper_start;
        range->last_line = g_copper_end;
    } else {
        range->value = g_bplptr_mask;
        range->first_line = g_bplptr_start;
        range->last_line = g_bplptr_end;
    }
}
