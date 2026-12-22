/*
 * state.cpp - the savestate behind state_size / state_save / state_load (api.cpp).
 *
 * A state is WinUAE's own savestate (savestate.cpp's chunks), taken to memory uncompressed at a
 * stop, behind a header of ours and padded to a size fixed for the configuration (Q5 of the
 * platform run): the RAM the configuration fits plus room for everything else. The stream stops
 * at its first END (what follows, the configuration and WinUAE's log, a restore never reads) and
 * goes without PIC0, a screenshot WinUAE keeps for its own GUI.
 *
 * A save is taken where the machine stops: the frame end (custom.cpp's vsync_handler_render),
 * the place WinUAE takes its own a few statements later (trigger_vsync_line's savestate_check).
 * A load goes through WinUAE's own restore, the reset path of m68k_go (newcpu.cpp), which
 * reads the stream from a file; api.cpp hands the machine over until PEEKABOO_HOOK(
 * state_restored) brings it back.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "zfile.h"
#include "zarchive.h" // struct zfile: the memory file's bytes, read where they are
#include "newcpu.h"
#include "custom.h"

#include "layer.h"
#include "peekaboo_hooks.h"
#include "peekaboo_threads.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// savestate.cpp's Peekaboo block: a state into the memory zfile `f` from its start, written over
// whatever the last one left there, its length the write position; false on failure.
bool peekaboo_savestate_save_into(struct zfile* f);

// F25: true while a state goes to memory, so the savers no restore reads skip their work (the
// returning hook, peekaboo_hooks.h). The saving thread's alone: get_crc32 asks too, and the
// host's threads identify ROMs and open archives while the emulator thread saves. Kept in the
// thread's PeekabooThreadValues (2.0.9: no thread_local, peekaboo_threads.h).
bool peekaboo_hook_lean_save(void)
{
    return peekaboo_thread_values()->lean_save != 0;
}

namespace {

constexpr char kMagic[4] = {'P', 'K', 'W', 'S'};
constexpr uint32_t kVersion = 6; // 3: the floppy fault generator; 4: cia_hsync; 5: F24's phase;
                                 // 6: the custom registers' write shadow
// Room past the RAM for every other chunk: the chipset, CPU, FPU and MMU, the floppies' tracks
// (DSD0-3, at most ~53 KB a drive with timing), the boards' own state, the file systems. An A500
// running a boot block saves 17 KB past its RAM.
constexpr size_t kHeadroom = 512u << 10;
constexpr size_t kRound = 64u << 10;

struct Header
{
    char magic[4];
    uint32_t version;
    uint64_t stream;      // bytes of WinUAE's stream after the header
    uint64_t frames;      // the layer's frame count at the save
    uint64_t audio_bytes; // Paula's block not yet handed over, after the stream
    int32_t start_hpos;   // taken at a frame start: the beam's hpos there (diagnostics); else -1
    // What WinUAE's state leaves out and its restore keeps from the machine before the load
    // (core-api.md F50), so two loads of one state could run on differently: custom.cpp's
    // countdown to the next CIA-A TOD tick, and below, the RGA slots' bltadd.
    int32_t cia_hsync;
    uint64_t fault_rng; // the floppy fault generator (fault.cpp; PuAE's ADFI chunk)
    int16_t rga_bltadd[4]; // the three RGA slots in pipeline order; [3] unused
    float sample_phase;    // audio.cpp's next_sample_evtime (F24)
    uint32_t pad;
    // custom.cpp's custom_storage: the registers as last written and who wrote them
    // (PKC_SNAP_CUSTOM, the chipset checks). Not in WinUAE's state, and custom_reset clears
    // it after restore_state has put the registers in (phase 4, E6).
    uint16_t custom_value[256];
    uint32_t custom_pc[256];
};

struct Extras
{
    bool pending = false;
    int32_t cia_hsync = 0;
    int16_t rga_bltadd[3] = {};
    float sample_phase = 0;
    uint16_t custom_value[256] = {};
    uint32_t custom_pc[256] = {};
};
Extras g_extras;

uint32_t be32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

size_t ram_bytes(void)
{
    size_t n = size_t(currprefs.chipmem.size) + currprefs.bogomem.size +
               currprefs.mbresmem_low.size + currprefs.mbresmem_high.size +
               currprefs.z3chipmem.size + currprefs.cpuboardmem1.size +
               currprefs.cpuboardmem2.size;
    for (int i = 0; i < MAX_RAM_BOARDS; i++) {
        n += size_t(currprefs.fastmem[i].size) + currprefs.z3fastmem[i].size;
    }
    for (int i = 0; i < MAX_RTG_BOARDS; i++) {
        n += currprefs.rtgboards[i].rtgmem_size;
    }
    return n;
}

}  // namespace

size_t pkl_state_bound(void)
{
    const size_t n = sizeof(Header) + ram_bytes() + pkl_sound_pending_max() + kHeadroom;
    return (n + kRound - 1) / kRound * kRound;
}

// WinUAE's chunks are walked the way restore_chunk reads them: a name, a size counting the name,
// the size and the flags; flags bit 0 (compressed) adds a length; data, padded with 1-4 bytes.
// END has a size of 8 and nothing after it.
bool pkl_state_capture(uint8_t* out, size_t cap, size_t* length, std::string& error)
{
    *length = 0;
    // One memory zfile for every save, kept with its buffer: a save each frame (the frame-start
    // capture) writes over the last one's bytes. A zfile of its own each time allocated, zeroed
    // and freed a buffer the size of the machine's RAM every frame, and its bytes were copied
    // twice more before they reached `out`: in turbo that was 11-14% of the emulator thread on
    // an A500 and 32% with 8 MB of Fast RAM (perf-pass-2026-12.md). zfile_exit() frees it only
    // as the machine ends, and a machine after that is a new image of the library (F23).
    static struct zfile* s_file = nullptr;
    if (!s_file) {
        s_file = zfile_fopen_empty(NULL, _T("peekaboo.uss"), 1u << 20);
        if (!s_file) {
            error = "WinUAE's save failed";
            return false;
        }
    }
    // F28: a save comes inside a bus cycle (the frame-start capture, and a state_save while the
    // machine is parked in the frame-end hook), where the CPU may be part-way through an
    // exception: Exception_ce000 takes the SR (MakeSR), sets S, and pushes regs.sr a few cycles
    // later. save_cpu's own MakeSR() rewrote regs.sr with S set by then, so the task returned
    // from the interrupt in supervisor mode on the wrong stack (Workbench 1.3: Guru 00000003).
    // The state takes the SR as MakeSR gives it; the running CPU keeps its own.
    const uae_u16 sr = regs.sr;
    peekaboo_thread_values()->lean_save = 1;
    const bool saved = peekaboo_savestate_save_into(s_file);
    peekaboo_thread_values()->lean_save = 0;
    regs.sr = sr;
    if (!saved) {
        error = "WinUAE's save failed";
        return false;
    }
    const uint8_t* raw = s_file->data;
    const size_t raw_size = size_t(zfile_ftell(s_file));
    // The chunks to the first END, less any PIC0, copied a run at a time.
    struct Span
    {
        size_t from, to;
    };
    static std::vector<Span> spans; // never two saves at once: the emulator thread or a stop's host
    spans.clear();
    size_t total = 0;
    size_t run = 0;
    size_t p = 0;
    bool ended = false;
    while (p + 8 <= raw_size) {
        const uint32_t size = be32(&raw[p + 4]);
        if (memcmp(&raw[p], "END ", 4) == 0) {
            spans.push_back({run, p + 8});
            total += p + 8 - run;
            ended = true;
            break;
        }
        size_t next = p + 8;
        if (size > 12) {
            if (p + 12 > raw_size) {
                break;
            }
            const bool packed = (be32(&raw[p + 8]) & 1) != 0;
            const size_t data = size - 12 - (packed ? 4 : 0);
            next = p + 12 + (packed ? 4 : 0) + data + (4 - (data & 3));
        }
        if (next > raw_size) {
            break;
        }
        if (memcmp(&raw[p], "PIC0", 4) == 0) {
            if (p > run) {
                spans.push_back({run, p});
                total += p - run;
            }
            run = next;
        }
        p = next;
    }
    if (!ended) {
        error = "WinUAE's save has no END chunk";
        return false;
    }
    *length = total;
    if (total > cap) {
        error = "the state is larger than its room";
        return false;
    }
    for (const Span& s : spans) {
        memcpy(out, raw + s.from, s.to - s.from);
        out += s.to - s.from;
    }
    return true;
}

size_t pkl_state_header_size(void)
{
    return sizeof(Header);
}

void pkl_state_write_header(void* buffer, size_t stream, uint64_t frames, size_t audio_bytes,
                            int start_hpos)
{
    Header h{};
    memcpy(h.magic, kMagic, sizeof(kMagic));
    h.version = kVersion;
    h.stream = stream;
    h.frames = frames;
    h.audio_bytes = audio_bytes;
    h.start_hpos = start_hpos;
    h.cia_hsync = *peekaboo_cia_hsync();
    for (int i = 0; i < 3; i++) {
        h.rga_bltadd[i] = int16_t(peekaboo_custom_rga_bltadd(i));
    }
    h.fault_rng = pkl_fault_rng();
    h.sample_phase = peekaboo_audio_sample_phase();
    for (int i = 0; i < 256; i++) {
        h.custom_value[i] = custom_storage[i].value;
        h.custom_pc[i] = custom_storage[i].pc;
    }
    memcpy(buffer, &h, sizeof(h));
}

bool pkl_state_read_header(const void* buffer, size_t size, size_t* stream, uint64_t* frames,
                           size_t* audio_bytes, int* start_hpos, std::string& error)
{
    if (size < sizeof(Header)) {
        error = "too short for a state";
        return false;
    }
    Header h;
    memcpy(&h, buffer, sizeof(h));
    if (memcmp(h.magic, kMagic, sizeof(kMagic)) != 0) {
        error = "not a state of this core";
        return false;
    }
    if (h.version != kVersion) {
        error = "a state of another version of this core";
        return false;
    }
    if (h.stream < 16 || h.stream > size - sizeof(Header) ||
        h.audio_bytes > size - sizeof(Header) - h.stream) {
        error = "the state's length is wrong";
        return false;
    }
    const uint8_t* s = static_cast<const uint8_t*>(buffer) + sizeof(Header);
    if (memcmp(s, "ASF ", 4) != 0 || memcmp(s + h.stream - 8, "END ", 4) != 0) {
        error = "the state's stream is damaged";
        return false;
    }
    *stream = size_t(h.stream);
    *frames = h.frames;
    *audio_bytes = size_t(h.audio_bytes);
    *start_hpos = h.start_hpos;
    g_extras.pending = true;
    g_extras.cia_hsync = h.cia_hsync;
    for (int i = 0; i < 3; i++) {
        g_extras.rga_bltadd[i] = h.rga_bltadd[i];
    }
    g_extras.sample_phase = h.sample_phase;
    memcpy(g_extras.custom_value, h.custom_value, sizeof(h.custom_value));
    memcpy(g_extras.custom_pc, h.custom_pc, sizeof(h.custom_pc));
    pkl_fault_set_rng(h.fault_rng);
    return true;
}

void pkl_state_restore_extras(void)
{
    if (!g_extras.pending) {
        return;
    }
    g_extras.pending = false;
    *peekaboo_cia_hsync() = g_extras.cia_hsync;
    for (int i = 0; i < 3; i++) {
        peekaboo_custom_rga_set_bltadd(i, g_extras.rga_bltadd[i]);
    }
    peekaboo_audio_set_sample_phase(g_extras.sample_phase); // after audio_reset (F24)
    for (int i = 0; i < 256; i++) { // after custom_reset cleared it (E6)
        custom_storage[i].value = g_extras.custom_value[i];
        custom_storage[i].pc = g_extras.custom_pc[i];
    }
}
