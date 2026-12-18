/*
 * disklog.cpp - PKC_STREAM_DISK_DMA (with its payload) and PKC_STREAM_DISK_WRITE (the second
 * run's part E): PuAE's disk DMA transfer log and its log of tracks written to an image.
 *
 * disk.cpp's DSKLEN_2() calls PEEKABOO_HOOK(disk_dma_start, dr) once the drive is chosen (the
 * moment PuAE's adm_disk_dma_begin is called), disk_dmafinished() and DSKLEN's abort call
 * PEEKABOO_HOOK(disk_dma_end, dskpt, aborted), and custom.cpp's dmal_emu_disk() calls
 * PEEKABOO_HOOK(disk_dma_word, pt, dat) after each word a read stores: Paula can end the
 * transfer before the slot stores its last word, so that word is put in the payload late, as
 * PuAE's 1800 does. The DSKLEN write's PC and source come from the reg_write hook
 * (pkl_disk_trigger). drive_write_adf_amigados() calls PEEKABOO_HOOK(disk_write, drive, track).
 *
 * The disk stop, PKC_COND_DISK (the finishing run's part C1), is PuAE's 0690 on the same hooks:
 * the access, cylinder, side and DMA window are judged as the transfer starts, so the stop lands
 * after the instruction that wrote DSKLEN; a sector is judged as it ends, from the MFM headers in
 * the payload. The hit is the transfer's record, raised through debug_remote_interrupt() and
 * taken by stops.cpp at the next instruction boundary, as the copper step's is.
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
#include "peekaboo_hooks.h"

#include <algorithm>
#include <cstring>

// disk.cpp's Peekaboo block: the transfer's registers and drive dr's head, as DSKLEN_2 starts it.
void peekaboo_disk_dma_info(int dr, int* direction, uae_u32* pt, int* dsklen, int* cyl, int* side,
                            int* mfmpos, int* dsksync, int* turbo);

namespace {

constexpr uint64_t kDmaRing = 256;         // PuAE's ADM_MAX_DISK_DMA_EVENTS
constexpr uint32_t kArenaBytes = 1u << 20; // ADM_DISK_ARENA_BYTES
constexpr uint32_t kPayloadMax = 16384;    // ADM_DISK_PAYLOAD_MAX
constexpr uint64_t kWriteRing = 64;
static_assert(sizeof(PkcDiskDmaRecord) == 52, "PuAE's adm_disk_dma_event_t");
static_assert(sizeof(PkcDiskWriteRecord) == 8, "PuAE's adm_disk_write_ev_t");

PkcDiskDmaRecord g_dma[kDmaRing];
uint64_t g_dma_count = 0;
uint32_t g_dma_generation = 0;
uint32_t g_dma_seq = 0;
PkcDiskDmaRecord g_pending{};
bool g_pending_valid = false;
bool g_late = false; // a read just ended: its last word may still be stored (F58)
uint8_t g_arena[kArenaBytes];
uint32_t g_arena_pos = 0;
uint32_t g_trigger_pc = 0;
uint8_t g_trigger_copper = 0;

PkcDiskWriteRecord g_write[kWriteRing];
uint64_t g_write_count = 0;
uint32_t g_write_generation = 0;

uint32_t cck_now() { return uint32_t(get_cycles() / CYCLE_UNIT); }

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

// ---- The disk stop (PKC_COND_DISK, PuAE's 0690) ----

struct DiskBreak
{
    bool armed = false;
    int access = 0; // 0 any, 1 read, 2 write
    int cyl = -1, side = -1, sector = -1;
    uint32_t lo = 0, hi = 0xFFFFFFFFu;
};
DiskBreak g_bp;
bool g_bp_hit = false;
PkcDiskDmaRecord g_bp_event{};

// What is known as the transfer starts (PuAE's adm_disk_bp_match_arm).
bool bp_match_arm(const PkcDiskDmaRecord& e)
{
    if (!g_bp.armed) {
        return false;
    }
    if ((g_bp.access == 1 && e.direction != 2) || (g_bp.access == 2 && e.direction != 3)) {
        return false;
    }
    if ((g_bp.cyl >= 0 && e.cyl != uint8_t(g_bp.cyl)) ||
        (g_bp.side >= 0 && e.side != uint8_t(g_bp.side))) {
        return false;
    }
    const uint32_t lo = e.dskpt_start;
    const uint32_t hi = lo + uint32_t(e.words) * 2u;
    return !(hi <= g_bp.lo || lo > g_bp.hi);
}

// Two $4489 syncs, then the odd/even info long whose second byte is the sector (PuAE's
// adm_disk_payload_has_sector), at any of the 16 bit shifts: a read without WORDSYNC (Kickstart
// 1.3's trackdisk) starts wherever the head is, so its syncs need not sit on a word (core-api.md
// F57). PuAE's looks only at shift 0, where its unsynced reads happen to land.
uint32_t word_at(const uint8_t* p, uint32_t bit)
{
    const uint32_t i = bit >> 3, s = bit & 7;
    const uint32_t v = (uint32_t(p[i]) << 16) | (uint32_t(p[i + 1]) << 8) | uint32_t(p[i + 2]);
    return (v >> (8 - s)) & 0xFFFFu;
}

bool payload_has_sector(const uint8_t* p, uint32_t len, int sector)
{
    // Six words from a sync (two syncs, the info long's two halves twice), plus a byte to shift in.
    for (uint32_t shift = 0; shift < 16; shift++) {
        for (uint32_t bit = shift; (bit >> 3) + 13 <= len; bit += 16) {
            if (word_at(p, bit) != 0x4489 || word_at(p, bit + 16) != 0x4489) {
                continue;
            }
            const uint32_t odd = (word_at(p, bit + 32) << 16) | word_at(p, bit + 48);
            const uint32_t even = (word_at(p, bit + 64) << 16) | word_at(p, bit + 80);
            const uint32_t info = ((odd & 0x55555555u) << 1) | (even & 0x55555555u);
            if (int((info >> 8) & 0xFFu) == sector) {
                return true;
            }
        }
    }
    return false;
}

void bp_hit(const PkcDiskDmaRecord& e)
{
    if (pkl_rev_quiet()) {
        return; // a replay of history stops only at its position
    }
    g_bp_hit = true;
    g_bp_event = e;
    debug_remote_interrupt(); // the stop check, at the next instruction boundary
}

} // namespace

void pkl_disk_break_arm(int access, int cyl, int side, int sector, uint32_t lo, uint32_t hi)
{
    g_bp.access = access;
    g_bp.cyl = cyl;
    g_bp.side = side;
    g_bp.sector = sector;
    g_bp.lo = lo;
    g_bp.hi = hi ? hi : 0xFFFFFFFFu;
    g_bp.armed = access >= 0;
    g_bp_hit = false;
}

bool pkl_disk_break_take(uint8_t* out, size_t cap)
{
    if (!g_bp_hit) {
        return false;
    }
    g_bp_hit = false;
    memset(out, 0, cap);
    memcpy(out, &g_bp_event, std::min(cap, sizeof(g_bp_event)));
    return true;
}

void pkl_disk_trigger(uint32_t pc, bool copper)
{
    g_trigger_pc = pc;
    g_trigger_copper = copper ? 1 : 0;
}

void peekaboo_hook_disk_dma_start(int dr)
{
    int direction = 0, dsklen = 0, cyl = 0, side = 0, mfmpos = 0, dsksync = 0, turbo = 0;
    uae_u32 pt = 0;
    const bool drive = dr >= 0 && dr < 4;
    peekaboo_disk_dma_info(drive ? dr : -1, &direction, &pt, &dsklen, &cyl, &side, &mfmpos,
                           &dsksync, &turbo);
    PkcDiskDmaRecord& e = g_pending;
    memset(&e, 0, sizeof(e));
    g_late = false;
    e.seq = g_dma_seq++;
    e.start_cycle = cck_now();
    e.pc = g_trigger_pc;
    e.from_copper = g_trigger_copper;
    e.direction = uint8_t(direction);
    e.drive = drive ? uint8_t(dr) : 0xFF;
    e.side = uint8_t(side);
    e.cyl = uint8_t(cyl);
    e.turbo = uint8_t(turbo ? 1 : 0);
    e.dskpt_start = pt;
    e.dskpt_end = pt;
    e.dsklen = uint16_t(dsklen);
    e.words = uint16_t(dsklen & 0x3FFF);
    e.dsksync = uint16_t(dsksync);
    e.adkcon = adkcon;
    e.mfmpos = uint16_t(mfmpos);
    g_pending_valid = true;
    if (g_bp.sector < 0 && bp_match_arm(e)) {
        bp_hit(e);
    }
}

void peekaboo_hook_disk_dma_end(unsigned int dskpt, int aborted)
{
    if (!g_pending_valid) {
        return;
    }
    g_pending_valid = false;
    PkcDiskDmaRecord& e = g_pending;
    e.end_cycle = cck_now();
    e.dskpt_end = dskpt;
    e.aborted = uint8_t(aborted ? 1 : 0);
    // A turbo write reads through DSKPT without moving it: the programmed length then.
    uint32_t bytes = dskpt > e.dskpt_start ? dskpt - e.dskpt_start : uint32_t(e.words) * 2u;
    bytes = std::min(bytes, kPayloadMax) & ~1u;
    if (bytes > 0) {
        uint32_t off = g_arena_pos; // each payload whole, so the host gets a flat window
        if (off + bytes > kArenaBytes) {
            off = 0;
        }
        for (uint32_t i = 0; i < bytes; i += 2) {
            const uae_u16 w = uae_u16(chipmem_wget_indirect(e.dskpt_start + i));
            g_arena[off + i] = uint8_t(w >> 8);
            g_arena[off + i + 1] = uint8_t(w & 0xFF);
        }
        e.payload_offset = off;
        e.payload_length = bytes;
        g_arena_pos = off + bytes;
    }
    if (g_bp.sector >= 0 && bp_match_arm(e) &&
        payload_has_sector(g_arena + e.payload_offset, e.payload_length, g_bp.sector)) {
        bp_hit(e);
    }
    g_dma[g_dma_count % kDmaRing] = e;
    g_dma_count++;
    // A read the DMA slots carry can end inside its last word's slot (DSKDATR), before the slot
    // stores that word and before DSKPT moves past it: peekaboo_hook_disk_dma_word then adds it.
    // A read Paula ends a word early ("Paula bug" in disk.cpp's doreaddma) stores no more, and
    // its record stays as it is (core-api.md F58).
    g_late = !aborted && e.direction == 2;
}

namespace {

// The word a slot stored at a just-ended read's end: the record and its payload take it.
void take_late_word(PkcDiskDmaRecord& r, unsigned int w)
{
    r.dskpt_end += 2;
    const uint32_t len = r.payload_length;
    uint32_t off = len ? r.payload_offset : g_arena_pos;
    if (!len && off + 2 > kArenaBytes) {
        off = 0;
    }
    if (len + 2 <= kPayloadMax && off + len + 2 <= kArenaBytes &&
        (!len || g_arena_pos == off + len)) {
        g_arena[off + len] = uint8_t(w >> 8);
        g_arena[off + len + 1] = uint8_t(w & 0xFF);
        r.payload_offset = off;
        r.payload_length = len + 2;
        g_arena_pos = off + len + 2;
    }
    g_pending = r;
    if (g_bp_hit && g_bp_event.seq == r.seq) {
        g_bp_event = r; // the stop is taken at the next instruction, after this slot
    } else if (!g_bp_hit && g_bp.sector >= 0 && bp_match_arm(r) &&
               payload_has_sector(g_arena + r.payload_offset, r.payload_length, g_bp.sector)) {
        bp_hit(r);
    }
}

} // namespace

void peekaboo_hook_disk_dma_word(unsigned int addr, unsigned int w)
{
    if (g_late && !g_pending_valid && g_dma_count) {
        g_late = false;
        PkcDiskDmaRecord& r = g_dma[(g_dma_count - 1) % kDmaRing];
        if (addr == r.dskpt_end) {
            take_late_word(r, w);
            return;
        }
    }
    // A word stored after its transfer was committed (PuAE's 1800): the payload gets it too.
    const PkcDiskDmaRecord& e = g_pending;
    if (g_pending_valid || !e.payload_length || addr < e.dskpt_start ||
        addr - e.dskpt_start + 2 > e.payload_length) {
        return;
    }
    const uint32_t o = e.payload_offset + (addr - e.dskpt_start); // the ring's copy points here
    g_arena[o] = uint8_t(w >> 8);
    g_arena[o + 1] = uint8_t(w & 0xFF);
}

void peekaboo_hook_disk_write(int drive, int track)
{
    PkcDiskWriteRecord& r = g_write[g_write_count % kWriteRing];
    r.drive = uint8_t(drive);
    r.pad[0] = r.pad[1] = r.pad[2] = 0;
    r.track = track;
    g_write_count++;
}

PkcStatus pkl_disklog_read(uint32_t kind, uint64_t* cursor, void* records, size_t cap,
                           PkcStreamInfo* info)
{
    if (kind == PKC_STREAM_DISK_WRITE) {
        return read_ring(g_write, kWriteRing, g_write_count, g_write_generation, cursor, records,
                         cap, info);
    }
    return read_ring(g_dma, kDmaRing, g_dma_count, g_dma_generation, cursor, records, cap, info);
}

void pkl_disklog_clear(uint32_t kind)
{
    if (kind == PKC_STREAM_DISK_WRITE) {
        g_write_count = 0;
        g_write_generation++;
        return;
    }
    g_dma_count = 0;
    g_dma_generation++;
    g_dma_seq = 0;
    g_arena_pos = 0;
    g_pending_valid = false;
}

size_t pkl_disklog_payload(uint64_t offset, void* buf, size_t count)
{
    if (!buf || offset >= kArenaBytes) {
        return 0;
    }
    const size_t n = std::min<size_t>(count, kArenaBytes - size_t(offset));
    memcpy(buf, g_arena + offset, n);
    return n;
}
