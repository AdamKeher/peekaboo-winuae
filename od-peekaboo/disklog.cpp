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

} // namespace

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
    g_dma[g_dma_count % kDmaRing] = e;
    g_dma_count++;
}

void peekaboo_hook_disk_dma_word(unsigned int addr, unsigned int w)
{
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
