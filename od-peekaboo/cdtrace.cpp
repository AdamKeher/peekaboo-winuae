/*
 * cdtrace.cpp - PKC_STREAM_CD, the CD32 drive's command trace (PuAE's 1690, adm_cdtrace.inc),
 * the finishing run's part D2.
 *
 * Every Akiko command, one record each, stamped at four points in its life: accepted (its last
 * byte and the checksum came in over TX DMA), executed (the drive ran it), replied (the whole
 * reply went out over RX DMA into the guest's ring) and, for a data read, the first unit (the
 * first sector DMA'd to the guest). The reply's first 16 bytes are kept, and the units a command
 * delivered are counted on it: sectors for a data read, TOC entries for a TOC read. A reply no
 * command asked for (the media status, a play notification) gets a record of its own, flagged
 * unsolicited, with only the reply stamp. Akiko's drive runs on the emulator thread once a line,
 * so the stamps are line-granular. The ring is diagnostics, not machine state: not in a state.
 * The record is PuAE's adm_cdtrace_t, 112 bytes; the host reads it as core::CdTraceRecord.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "custom.h"
#include "events.h"
// clang-format on

#include "layer.h"
#include "peekaboo_hooks.h"

#include <cstring>

namespace {

constexpr uint32_t kMax = 64;
constexpr uint8_t kChecksum = 1;    // the checksum did not add up
constexpr uint8_t kUnsolicited = 4; // a reply no command asked for
constexpr uint8_t kDataRead = 8;    // a data read: units are sectors, the first unit stamped
constexpr uint8_t kToc = 16;        // a TOC read: units are TOC entries

struct Stamp
{
    uint64_t cck; // colour clocks since power-on; 0: not yet
    uint32_t frame;
    uint16_t vpos, hpos;
};

struct Record
{
    uint32_t seq;
    uint8_t cmd, len, reply_len, flags;
    uint16_t units, pad;
    uint8_t bytes[16];
    uint8_t reply[16];
    uint32_t pad2;
    Stamp t[4]; // accepted, executed, replied, first unit
};
static_assert(sizeof(Record) == 112, "PuAE's adm_cdtrace_t");

Record g_ring[kMax];
uint32_t g_seq = 0;       // records made
uint32_t g_cmd_seq = 0;   // the command being accepted / run
uint32_t g_reply_seq = 0; // the record whose reply is going out
uint32_t g_read_seq = 0;  // the data read sectors are counted on
uint32_t g_toc_seq = 0;   // the TOC read entries are counted on
bool g_in_exec = false;
bool g_toc_reply = false; // the reply being queued is a TOC entry
uint32_t g_generation = 0;

Record* rec(uint32_t seq)
{
    if (!seq || g_seq - seq >= kMax) {
        return nullptr; // none, or overwritten since
    }
    Record* r = &g_ring[(seq - 1) % kMax];
    return r->seq == seq ? r : nullptr;
}

Record* fresh()
{
    g_seq++;
    Record* r = &g_ring[(g_seq - 1) % kMax];
    memset(r, 0, sizeof(*r));
    r->seq = g_seq;
    return r;
}

void stamp(Stamp& t)
{
    t.cck = uint64_t(get_cycles() / CYCLE_UNIT);
    if (!t.cck) {
        t.cck = 1; // 0 means "not yet"
    }
    t.frame = vsync_counter;
    t.vpos = uint16_t(pkl_beam_line());
    t.hpos = uint16_t(current_hpos());
}

} // namespace

void peekaboo_hook_cd_accepted(const unsigned char* buf, int len, int flags)
{
    Record* r = fresh();
    len = len > 16 ? 16 : len < 1 ? 1 : len;
    memcpy(r->bytes, buf, size_t(len));
    r->cmd = buf[0];
    r->len = uint8_t(len);
    r->flags = uint8_t(flags);
    stamp(r->t[0]);
    g_cmd_seq = r->seq;
}

PeekabooScope_cd_exec::PeekabooScope_cd_exec(const int* toc_counter) : toc(toc_counter)
{
    g_in_exec = true;
    Record* r = rec(g_cmd_seq);
    if (!r) {
        return;
    }
    stamp(r->t[1]);
    if ((r->cmd & 0x0f) == 4 && r->len > 8 && (r->bytes[7] & 0x80)) {
        r->flags |= kDataRead;
        g_read_seq = r->seq;
    }
}

PeekabooScope_cd_exec::~PeekabooScope_cd_exec()
{
    g_in_exec = false;
    Record* r = rec(g_cmd_seq);
    // A play from before the first track (a seek under 2 seconds) reads the TOC, an entry a
    // frame from akiko_handler().
    if (r && (r->cmd & 0x0f) == 4 && !(r->flags & kDataRead) && *toc == 0) {
        r->flags |= kToc;
        g_toc_seq = r->seq;
    }
}

void peekaboo_hook_cd_reply_queued(const unsigned char* buf, int len)
{
    Record* r = nullptr;
    if (g_toc_reply) {
        g_toc_reply = false;
        r = rec(g_toc_seq);
        if (r && r->units < 0xffff) {
            r->units++;
        }
        g_reply_seq = 0; // one a frame: counted, not traced one by one
        return;
    }
    if (g_in_exec) {
        r = rec(g_cmd_seq);
    } else {
        r = fresh();
        r->cmd = buf[0];
        r->flags = kUnsolicited;
    }
    if (!r) {
        g_reply_seq = 0;
        return;
    }
    len = len > 16 ? 16 : len < 0 ? 0 : len;
    memcpy(r->reply, buf, size_t(len));
    r->reply_len = uint8_t(len);
    g_reply_seq = r->seq;
}

void peekaboo_hook_cd_reply_done(void)
{
    Record* r = rec(g_reply_seq);
    g_reply_seq = 0;
    if (r && !r->t[2].cck) {
        stamp(r->t[2]);
    }
}

void peekaboo_hook_cd_unit(void)
{
    Record* r = rec(g_read_seq);
    if (!r) {
        return;
    }
    if (!r->t[3].cck) {
        stamp(r->t[3]);
    }
    if (r->units < 0xffff) {
        r->units++;
    }
}

void peekaboo_hook_cd_toc_entry(void) { g_toc_reply = true; }

// The table: the records not cleared, oldest first; the cursor skips those already read.
PkcStatus pkl_cdtrace_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    Record table[kMax];
    uint32_t used = 0;
    const uint32_t n_all = g_seq < kMax ? g_seq : kMax;
    const uint32_t first = g_seq - n_all + 1;
    for (uint32_t i = 0; i < n_all; i++) {
        const Record& r = g_ring[(first + i - 1) % kMax];
        if (r.seq == first + i) {
            table[used++] = r;
        }
    }
    const uint64_t skip = *cursor > used ? used : *cursor;
    size_t n = size_t(used - skip);
    if (n > cap) {
        n = cap;
    }
    if (n) {
        memcpy(records, table + skip, n * sizeof(Record));
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(Record);
        info->count = uint32_t(n);
        info->flags = 0;
        info->first = 0;
        info->next = *cursor;
        info->lost = 0;
        info->generation = g_generation;
        info->extra = 0;
    }
    return PKC_OK;
}

void pkl_cdtrace_clear(void)
{
    // The sequence goes on, so a reader's "seen up to" stays meaningful.
    memset(g_ring, 0, sizeof(g_ring));
    g_cmd_seq = g_reply_seq = g_read_seq = g_toc_seq = 0;
    g_seq += kMax; // nothing old reads back as current
    g_generation++;
}
