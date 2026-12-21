/*
 * layer.h - what od-peekaboo's backends (video, sound, logging, support) and its API (api.cpp)
 * share. Internal to the core library.
 */
#ifndef OD_PEEKABOO_LAYER_H
#define OD_PEEKABOO_LAYER_H

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "peekaboo_core.h"

struct unix_video_frame;

/* To the host's log sink. Any thread. */
void pkl_log(int level, const char* text, size_t len);
/* The same, formatted, at PKC_LOG_* `level`. */
void pkl_logf(int level, const char* format, ...);

/* affinity.cpp: keeps the calling thread to one logical processor of each core in the L3 cache
 * the emulator thread started on, so it and the Denise thread, which both call it, run on two
 * cores of one L3 (F44). */
void pkl_affinity_this_thread(void);

/* events.cpp: the line now, as PuAE numbers it. WinUAE steps vpos at colour clock 1, so its
 * clock 0 still has the old line's number; PuAE's clock 0 is the new line's first (F45). Every
 * beam stamp the host gets goes through this. */
uint32_t pkl_beam_line(void);

/* events.cpp: the copper (PKC_STREAM_COPPER, PKC_COND_COPPER's step and hold, PKC_SNAP_COPPER).
 * The list starts each frame in COP1; a step is armed by stop_add and taken by the stop check;
 * the hold ends as the next run starts. */
void pkl_copper_frame_start(void);
void pkl_copper_step_arm(bool on);
bool pkl_copper_step_take(uint32_t* ip, uint16_t* ir0, uint16_t* ir1, uint32_t* vpos,
                          uint32_t* hpos);
void pkl_copper_release(void);
PkcStatus pkl_copper_state(void* rec, size_t cap, size_t* needed);

/* stops.cpp: memwatch off once no watch node is left; PKC_KNOB_PROTECT's table (frozen nodes). */
void pkl_memwatch_release(void);
PkcStatus pkl_protect_set(const void* data, size_t len);
uint32_t pkl_protect_count(void);
/* stops.cpp: the SMC detector's memwatch nodes over RAM; debug()'s per-instruction check
 * re-armed at the next run (need_check changed). */
PkcStatus pkl_smc_nodes(bool on);
void pkl_stops_rearm(void);
/* smc.cpp: PKC_STREAM_SMC, PuAE's 1510 self-modifying code detector. */
bool pkl_smc_on(void);
void pkl_smc_forget(void);
void pkl_smc_exec(uint32_t pc);
void pkl_smc_write(uint32_t addr, int size, uint32_t v, uint32_t source);
PkcStatus pkl_smc_enable(bool on);
PkcStatus pkl_smc_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_smc_clear(void);

/* guestdbg.cpp: ENGINE9000's guest debug registers (PKC_STREAM_GUEST_DEBUG, the names, the
 * argument registers; PuAE's 1460) and frame timing (PKC_STREAM_FRAME_TIMING and its poll sites;
 * PuAE's 1470). */
void pkl_guestdbg_install(void);
PkcStatus pkl_guestdbg_set_arg(uint32_t index, uint32_t value);
PkcStatus pkl_guestdbg_get_arg(uint32_t index, int64_t* value);
PkcStatus pkl_guestdbg_name(uint32_t index, void* rec, size_t cap, size_t* needed);
PkcStatus pkl_guestdbg_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_guestdbg_clear(void);
void pkl_ft_set_mode(int mode);
uint32_t pkl_ft_state(void);
PkcStatus pkl_ft_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_ft_clear(void);
PkcStatus pkl_ft_sites(void* rec, size_t cap, size_t* needed);
void pkl_ft_bus_stall(uint32_t pc);
void pkl_ft_blit_start(void);
void pkl_ft_blit_done(void);

/* fault.cpp: fault injection (PKC_KNOB_FAULT_BUS, PKC_KNOB_FAULT_DISK, PKC_SNAP_FAULT_LAST; PuAE's
 * 1680). stops.cpp holds the bus rules' memwatch nodes. */
PkcStatus pkl_fault_bus_set(const void* data, size_t len);
PkcStatus pkl_fault_bus_nodes(const uint32_t* starts, const uint32_t* ends, const uint32_t* kinds,
                              int count);
void pkl_fault_bus_hit(int rule, uint32_t addr, int size, int rwi, uint32_t value);
PkcStatus pkl_fault_last(void* rec, size_t cap, size_t* needed);
bool pkl_fault_injecting(void);

/* chipcheck.cpp: the chipset checks (PKC_STREAM_CHIPCHECK; PuAE's 1500). */
void pkl_chipcheck_host(bool begin);
void pkl_chipcheck_enable(bool on);
PkcStatus pkl_chipcheck_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_chipcheck_clear(void);

/* events.cpp: PKC_STREAM_IDLE, Bartman's idle marks (PuAE's 0480). */
void pkl_idle_record(bool start);

/* bartman.cpp: Bartman's uaelib gateway (PuAE's 0350-0370). */
void pkl_bartman_clear(void);
/* The write blocks (blocks.cpp): COPPER_BLOCK and BPLPTR_BLOCK's PkcLineRange. */
PkcStatus pkl_blocks_set(uint32_t kind, const PkcLineRange& range);
void pkl_blocks_get(uint32_t kind, PkcLineRange* range);
/* Bartman's drawing (PKC_STREAM_DEBUG_DRAW, PuAE's 1520). */
PkcStatus pkl_debug_draw_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_debug_draw_clear(void);
/* The fixed clock (fixedrtc.cpp): seconds since 1970, 0 the host's clock. */
void pkl_rtc_fixed_set(long long seconds);
/* The blitter visualisation (blitvis.cpp, part D2). */
void pkl_blitvis_enable(bool on);
void pkl_blitvis_clear(void);
void pkl_blitvis_restored(void);
void pkl_blitvis_frame_end(void);

/* index.cpp: PKC_SNAP_INDEX_FRAME (the last whole frame's colour indices, from the bitplane
 * fetches) and PKC_KNOB_INDEX_CAPTURE. */
void pkl_index_set(bool on);
bool pkl_index_get(void);
void pkl_index_frame_end(void);
PkcStatus pkl_index_frame(void* rec, size_t cap, size_t* needed);

/* palvis.cpp: PKC_KNOB_PALETTE_VIS. */
void pkl_palette_vis_set(bool on);
bool pkl_palette_vis_get(void);

/* api.cpp: no fast lines while the index frame, the palette chart or the bitplane mask needs
 * every line drawn (and the display optimisations back when none does). */
void pkl_full_lines_update(void);
PkcStatus pkl_blitvis_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_blitvis_stats(PkcBlitterVisStats* out);
uint32_t pkl_blit_current_id(void);   /* events.cpp: the blit whose words are being written */
void pkl_frame_window(PkcFrame* out); /* api.cpp: the last picture's window */
bool pkl_bartman_force_boot_rom(void);
void pkl_bartman_set_force_boot_rom(bool on);
PkcStatus pkl_bartman_resources(void* rec, size_t cap, size_t* needed);
PkcStatus pkl_bartman_gate(void* rec, size_t cap, size_t* needed);

/* paula.cpp: Paula's telemetry (PKC_STREAM_AUDIO; PuAE's 0180/0190) and PKC_SNAP_AUDIO_FILTER. */
void pkl_audio_trace_enable(bool on);
PkcStatus pkl_audio_trace_read(uint32_t channel, uint64_t* cursor, void* records, size_t cap,
                               PkcStreamInfo* info);
void pkl_audio_trace_clear(void);
PkcStatus pkl_audio_filter(void* rec, size_t cap, size_t* needed);
/* rtg.cpp: PKC_SNAP_RTG, the RTG board and its mode (PuAE's adm_get_rtg_state; F53). */
PkcStatus pkl_rtg_state(void* rec, size_t cap, size_t* needed);
/* disklog.cpp: the disk stop (PKC_COND_DISK, PuAE's 0690). access < 0 disarms; hi 0 = any. */
void pkl_disk_break_arm(int access, int cyl, int side, int sector, uint32_t lo, uint32_t hi);
bool pkl_disk_break_take(uint8_t* out, size_t cap); /* read and clear the hit's record */
/* media.cpp: PKC_SNAP_FILESYSTEM_UNITS, the units the guest has taken (PuAE's 32 at most). */
PkcStatus pkl_filesystem_units(void* rec, size_t cap, size_t* needed);
/* chipset.cpp: the Agnus/Denise model rows a configuration names (PuAE's 1190, part D1). */
void pkl_chipset_reset(void);
void pkl_chipset_note(const std::string& key, const std::string& value);
void pkl_chipset_note_line(const std::string& line);
/* cdtrace.cpp: PKC_STREAM_CD, the CD32 drive's commands (PuAE's 1690, part D2). */
PkcStatus pkl_cdtrace_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_cdtrace_clear(void);
/* cputest.cpp: the CPU test mode (PuAE's 1700, part D3). */
bool pkl_cputest_on(void);
PkcStatus pkl_cputest_begin(void);
PkcStatus pkl_cputest_run(void* state, size_t state_size, const uint32_t* ram, size_t ram_count,
                          const uint32_t* read_addrs, uint8_t* read_out, size_t read_count);
PkcStatus pkl_cputest_end(void);
PkcStatus pkl_fault_disk_set(const void* data, size_t len);
PkcStatus pkl_fault_get_block(bool disk, void* data, size_t cap, size_t* needed);
uint64_t pkl_fault_rng(void);
void pkl_fault_set_rng(uint64_t rng);

/* disklog.cpp: PKC_STREAM_DISK_DMA (payload: the bytes) and PKC_STREAM_DISK_WRITE; the DSKLEN
 * write's PC and source, from the reg_write hook. */
void pkl_disk_trigger(uint32_t pc, bool copper);
PkcStatus pkl_disklog_read(uint32_t kind, uint64_t* cursor, void* records, size_t cap,
                           PkcStreamInfo* info);
void pkl_disklog_clear(uint32_t kind);
size_t pkl_disklog_payload(uint64_t offset, void* buf, size_t count);

/* events.cpp: PKC_STREAM_BLIT's words (PKC_STREAM_BLIT_DATA) on or off, and read back. */
void pkl_blit_data_enable(bool on);
size_t pkl_blit_data(uint64_t offset, void* buf, size_t count);

/* cpuwait.cpp: PKC_STREAM_CPU_WAIT and PKC_SNAP_CPU_WAIT_FRAME, PuAE's adm_cw_frame_t. */
void pkl_cpu_wait_enable(bool on);
uint32_t pkl_cpu_wait_state(void);
void pkl_cpu_wait_frame_start(void);
PkcStatus pkl_cpu_wait_frame(uint32_t index, void* rec, size_t cap, size_t* needed);

/* dma.cpp: PKC_SNAP_DMA_RECORD (index 0 the last whole frame, 1 the one filling) and
 * PKC_KNOB_DEBUG_DMA, from WinUAE's DMA record. */
PkcStatus pkl_dma_record(uint32_t index, void* rec, size_t cap, size_t* needed);
void pkl_dma_set(int64_t mode);
int64_t pkl_dma_get(void);

/* api.cpp: sets last_error() and returns `status`. */
PkcStatus pkl_fail(PkcStatus status, const char* text);

/* video.cpp: a frame was shown (emulator thread). The layer copies it for get_frame(). */
void pkl_frame_present(const struct unix_video_frame* frame);

/* sound.cpp: interleaved int16 samples for the host (emulator thread). */
void pkl_audio_write(const int16_t* samples, size_t frames, int channels);
int pkl_audio_rate(void);
/* The samples Paula has put in the block not yet handed over (bytes; out NULL: how many), and
 * putting them back after a restore. The host owns the machine. */
size_t pkl_sound_pending(void* out, size_t cap);
void pkl_sound_set_pending(const void* data, size_t bytes);
size_t pkl_sound_pending_max(void);

/* support.cpp: the host has asked the machine to go away. */
bool pkl_quit_requested(void);

/* inspect.cpp: memory and the memory map. The refresh runs on the emulator thread at each stop;
 * the rest while the host owns the machine. */
void pkl_memory_map_refresh(void);
void pkl_memory_map_clear(void);
PkcStatus pkl_memory_map(void* rec, size_t cap, size_t* needed);
PkcStatus pkl_read_memory(uint32_t space, uint32_t addr, void* buf, size_t len, uint32_t flags);
PkcStatus pkl_write_memory(uint32_t space, uint32_t addr, const void* buf, size_t len,
                           uint32_t flags);

/* debugger.cpp: phase 2 group 1 (the host owns the machine). pkl_debug_snapshot answers false
 * for a kind that isn't its (CPU, CPU_EXT, CIA, CUSTOM, BEAM, MACHINE); the reads and writes
 * are the custom and CIA spaces. */
bool pkl_debug_snapshot(uint32_t kind, uint32_t index, void* rec, size_t cap, size_t* needed,
                        PkcStatus* status);
PkcStatus pkl_debug_read(uint32_t space, uint32_t addr, void* buf, size_t len, uint32_t flags);
PkcStatus pkl_debug_write(uint32_t space, uint32_t addr, const void* buf, size_t len);
PkcStatus pkl_set_register(uint32_t kind, uint32_t reg, uint32_t value);
PkcStatus pkl_disassemble(uint32_t addr, uint32_t count, PkcDisasmLine* lines, uint32_t* written);
PkcStatus pkl_assemble(uint32_t addr, const char* text, uint16_t* words, size_t cap,
                       size_t* count);
PkcStatus pkl_debug_command(const char* command, char* out, size_t cap, size_t* needed);

/* stops.cpp: phase 2 group 2, WinUAE's debugger run by the API (core-api.md F19). `machine`: the
 * machine has started (the tables can be written). */
uint64_t pkl_stop_cond_mask(void);
PkcStatus pkl_stop_add(const PkcStopCond* cond, uint32_t* id, bool machine);
PkcStatus pkl_stop_remove(uint32_t id, bool machine);
PkcStatus pkl_stop_list(uint32_t* ids, PkcStopCond* conds, size_t cap, size_t* count, bool machine);
void pkl_stops_before_run(void);
void pkl_stops_resumed(void);   // emulator thread: a park returned
void pkl_stops_frame_end(void); // emulator thread
bool pkl_stop_hit(void* rec, size_t cap, size_t* needed, PkcStatus* status);
void pkl_cancel_trace(void);
bool pkl_console_command(const char* command, std::string& out, bool machine);
PkcStatus pkl_trace_enable(bool on);
void pkl_trace_clear(void);
PkcStatus pkl_trace_read(uint32_t index, uint64_t* cursor, void* records, size_t cap,
                         PkcStreamInfo* info);
PkcStatus pkl_watch_log_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_watch_log_clear(void);
void pkl_stops_forget(void);
/* rev.cpp: reverse execution's positions (group 8). The emulator thread, or the host while it
 * owns the machine. */
uint64_t pkl_rev_icount(void);
void pkl_rev_set_icount(uint64_t icount);
void pkl_rev_frame_end(void);
bool pkl_rev_supported(void);
/* Why not, for a PKC_E_UNSUPPORTED: the CPU settings it read. */
std::string pkl_rev_refusal(const char* what);
void pkl_rev_set_ring(bool on);
bool pkl_rev_ring_on(void);
bool pkl_rev_ring_pc(uint64_t pos, uint32_t* pc);
bool pkl_rev_ring_find(uint64_t from, uint64_t lo, const uint32_t* pcs, size_t n, uint64_t* found);
void pkl_rev_set_quiet(bool on);
bool pkl_rev_quiet(void);
PkcStatus pkl_rev_set_wlog(uint32_t lo, uint32_t hi);
void pkl_rev_wlog_note(uint32_t addr, int size, uint32_t value, uint32_t source);
PkcStatus pkl_rev_wlog_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info);
void pkl_rev_forget(void);
/* stops.cpp: quiet mode's side (breakpoints and stopping watchpoints silent, saved and put back),
 * and the write log's memwatch node over [lo, hi) (on false: none). */
void pkl_stops_quiet(bool on);
/* PKC_KNOB_WATCH_EXT: a watch slot's conditions on each access (stops.cpp). */
PkcStatus pkl_watch_ext_set(uint32_t slot, const PkcWatchExt& ext);
PkcStatus pkl_wlog_node(bool on, uint32_t lo, uint32_t hi);
/* stops.cpp: run(UNTIL_ICOUNT)'s position (on false: none), for api_run. */
void pkl_stops_until_icount(bool on, uint64_t icount);
/* api.cpp, for stops.cpp (emulator thread): hand the machine to the host at a debugger stop. */
void pkl_park_stop(uint32_t reason, uint32_t condition, uint32_t cond_kind, uint32_t fired,
                   uint32_t debug_break);
bool pkl_restore_pending(void);

/* media.cpp: floppies with a machine (the host owns it), the drives' state and lamps. The
 * refresh runs on the emulator thread at each stop. */
void pkl_drive_refresh(void);
void pkl_drive_clear(void);
size_t pkl_poll_events(PkcEvent* out, size_t cap);
// Queues an event for poll_events (any thread).
void pkl_push_event(const PkcEvent& ev);
PkcStatus pkl_drive_snapshot(uint32_t index, void* rec, size_t cap, size_t* needed);
/* The live drives (FloppyBridge), as PuAE's adm_bridge_* (bridge.cpp, the finishing run's part
 * E4). apply: the host thread, the machine stopped; a machine not running yet gets the drive at
 * its first frame end. shutdown: every live drive closed, the machine stopped or ended. */
bool pkl_bridge_available(void);
bool pkl_bridge_config_fits(const std::string& config);
void pkl_bridge_apply(int n, const std::string& config, bool machine_running);
void pkl_bridge_frame_end(void);
PkcStatus pkl_bridge_snapshot(uint32_t index, void* rec, size_t cap, size_t* needed);
int pkl_bridge_shutdown(void);
PkcStatus pkl_bridge_list(bool ports, char* buf, size_t cap, size_t* needed);
PkcStatus pkl_media_insert(int drive, const char* path, uint32_t flags);
PkcStatus pkl_media_eject(int drive);
PkcStatus pkl_media_get(int drive, PkcMediaInfo* info);
PkcStatus pkl_media_set_flags(int drive, uint32_t flags);
/* The protection asked for (-1 none, 0 off, 1 on), held at each frame end: WinUAE's resets put
 * every disk back unprotected. Any thread; the hold runs on the emulator thread. */
void pkl_media_want_protection(int drive, int wanted);
void pkl_media_hold_protection(void);
/* A drive whose type changed at the vertical blank gets its disk back (emulator thread, at the
 * frame end). */
void pkl_media_keep_disks(void);
/* CD0, as PuAE's adm_cd_* (a machine running; the host owns it). */
PkcStatus pkl_cd_insert(const char* path);
PkcStatus pkl_cd_eject(void);
PkcStatus pkl_cd_get(PkcMediaInfo* info);
// Clipboard sharing (phase 2 part E, clipboard.cpp): the API's half of WinUAE's engine.
bool pkl_clipboard_sharing(void);
void pkl_clipboard_set_sharing(bool on);
PkcStatus pkl_clipboard_put(uint32_t kind, const void* data, size_t len);
PkcStatus pkl_clipboard_get(uint32_t kind, void* buf, size_t cap, size_t* needed);
void pkl_clipboard_state(PkcClipboardState* out);
// PCMCIA (phase 2 part E): gayle.cpp's accessor block, served at the frame end.
PkcStatus pkl_pcmcia_insert(const PkcMediaRequest* request, bool machine);
PkcStatus pkl_pcmcia_eject(bool machine);
PkcStatus pkl_pcmcia_get(PkcMediaInfo* info);
void pkl_pcmcia_frame_end(void);
// The serial and parallel ports (phase 2 part E, hostio.cpp): the host's requests, once a frame.
void pkl_hostio_frame_end(void);
// An IPF this core can't read (no CAPSImg): why, for media_insert; NULL otherwise (media.cpp).
const char* pkl_media_ipf_refusal(const char* path);
// The CAPSImg library the host names, loaded before WinUAE looks for its own (media.cpp).
void pkl_caps_preload(void);
// PKC_STREAM_REG_WRITE and PKC_STREAM_IRQ, position rings (events.cpp).
PkcStatus pkl_events_read(uint32_t kind, uint64_t* cursor, void* records, size_t cap,
                          PkcStreamInfo* info);
void pkl_events_clear(uint32_t kind);
// Whether the machine is parked inside debug() (a stop), at an instruction boundary.
bool pkl_parked_in_debugger(void);
// set_register(PC) at a frame end: written again at the next instruction boundary (stops.cpp).
void pkl_stops_pending_pc(uint32_t pc);
/* F27: forget what each drive was given (a restore brings the state's disks); the next stop
 * records them again. */
void pkl_media_forget(void);

/* services.cpp: identify_rom, extract_archive, and ABI 1.1's list_archive and
 * extract_archive_limit (no PkcCore; any thread, machine or not). */
PkcStatus pkl_identify_rom(const char* path, const char* key_dir, PkcRomInfo* info);
PkcStatus pkl_extract_archive(const char* archive, const char* dest_dir);
PkcStatus pkl_extract_archive_limit(const char* archive, const char* dest_dir, uint64_t max_bytes);
PkcStatus pkl_list_archive(const char* archive, char* buf, size_t cap, size_t* needed);

/* state.cpp: savestates (the host owns the machine). The bound is fixed for a configuration;
 * capture takes WinUAE's stream to memory, without PIC0 and what follows the first END, into
 * `out` (`cap` bytes of room); `length` is the stream's, also when it doesn't fit. */
size_t pkl_state_bound(void);
size_t pkl_state_header_size(void);
bool pkl_state_capture(uint8_t* out, size_t cap, size_t* length, std::string& error);
void pkl_state_write_header(void* buffer, size_t stream, uint64_t frames, size_t audio_bytes,
                            int start_hpos);
bool pkl_state_read_header(const void* buffer, size_t size, size_t* stream, uint64_t* frames,
                           size_t* audio_bytes, int* start_hpos, std::string& error);
/* What the state read last carries past WinUAE's (F50), put back once the restore has read the
   chipset (gdb_server_restore_complete, before custom_prepare). */
void pkl_state_restore_extras(void);
/* custom.cpp's accessors (PEEKABOO_CORE) for them. */
int* peekaboo_cia_hsync(void);
int peekaboo_custom_rga_bltadd(int slot);
void peekaboo_custom_beam_on(int n);              /* custom.cpp: F24, after a restore */
void peekaboo_cpu_hold_cycles(int cycles);        /* newcpu.cpp: F24, past the CPU tracer */
float peekaboo_audio_sample_phase(void);          /* audio.cpp: F24, the sampler's phase */
void peekaboo_audio_set_sample_phase(float phase);
void peekaboo_custom_rga_set_bltadd(int slot, int add);

/* picture.cpp: the picture as PuAE hands it over (crop, centring, the auto resolutions), from
 * the peekaboo.picture.* keys. pkl_picture_frame() runs once a frame, as the frame is shown, and
 * says which part of WinUAE's buffer is the picture: row r, pixel i of it is beam position
 * `left + i` (pixels of `width_multiplier` to a lores pixel, as PuAE counts them) on buffer row
 * `(top_line << vres) + top_row + r` counted from WinUAE's top edge. `repeat`: show the last
 * picture again (PuAE's old_frame, while a resolution change settles). */
struct PklPicture
{
    bool repeat = false;
    int left = 0, width_multiplier = 2;
    int top_line = 0, top_row = 0, rows_per_line = 1;
    int width = 0, height = 0;
    int full_w = 0, full_h = 0, crop_x = 0, crop_y = 0, vlb = 0, ya = 0;
};
// A peekaboo.picture.* key: false with `error` when it isn't one or its value is wrong; `apply`
// false only checks it.
bool pkl_picture_option(const std::string& key, const std::string& value, std::string& error,
                        bool apply = true);
// configure: the options back to PuAE's defaults, the canvas set up again at the first frame.
void pkl_picture_reset(void);
// get_av_info before the first frame: the canvas the options give, and its aspect.
void pkl_picture_canvas(bool ntsc, int& width, int& height, int& max_width, int& max_height,
                        float& aspect);
void pkl_picture_frame(PklPicture& out);

#endif /* OD_PEEKABOO_LAYER_H */
