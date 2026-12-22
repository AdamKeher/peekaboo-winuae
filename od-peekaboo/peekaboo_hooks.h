/*
 * peekaboo_hooks.h - the hooks Peekaboo adds to upstream WinUAE files.
 *
 * Force-included into every upstream translation unit of peekaboo_core (see
 * peekaboo/CMakeLists.txt), so a hook in an upstream file is one line and needs no #include:
 *
 *     PEEKABOO_HOOK(frame_end);
 *
 * Each hook is listed in od-peekaboo/README.md with the file and function it sits in. Keep the
 * declarations free of upstream types: this header is read before sysconfig.h.
 */
#ifndef PEEKABOO_HOOKS_H
#define PEEKABOO_HOOKS_H

/* The core's per-thread values, which upstream files with a thread-local use instead under
 * PEEKABOO_CORE (2.0.9): 86box_video.cpp's chip_thread. */
#include "peekaboo_threads.h"

#ifdef __cplusplus
/* The frame has been drawn and shown; Denise hasn't started on the next one. (custom.cpp,
 * vsync_display_render) */
void peekaboo_hook_frame_end(void);
/* Line 0 has begun: where WinUAE takes its own savestates, and where a restore lands. (custom.cpp,
 * vsync_do) */
void peekaboo_hook_frame_start(void);
/* A savestate has been restored and the CPU hasn't started on it. (newcpu.cpp, m68k_go) */
void peekaboo_hook_state_restored(void);
/* A returning hook, the one shape besides calls and scopes: on one line inside
 * #ifdef PEEKABOO_CORE,
 *
 *     if (PEEKABOO_HOOK(lean_save)) return <value>;
 *
 * True while od-peekaboo takes a state to memory (od-peekaboo/state.cpp), so the savers whose
 * output no restore reads skip their work (F25): getadfcrc (disk.cpp: re-reads and CRCs the
 * image; restore_disk discards the CRC), save_rom (memory.cpp: compares and CRCs the ROM; one
 * machine per image, so it is always the configuration's ROM), the CONF and LOG chunks after
 * the END marker (savestate.cpp, save_state_internal) and get_crc32 (crc32.cpp), 0 on the
 * saving thread: the one CRC a save to memory still took, save_action_replay's of the
 * cartridge's ROM (ar.cpp, 64-256 KB a save), restore_action_replay discards. */
bool peekaboo_hook_lean_save(void);
/* The second returning hook, at the top of uae_restart() (main.cpp): WinUAE restarts into its
 * GUI when a Kickstart needs another CPU (memory.cpp's memory_reset, newcpu.cpp's MOVEC in ROM).
 * The core has no GUI, so real_main() met the same ROM again and looped forever, and run()
 * never returned (phase 3 B1, PuAE's 1260). od-peekaboo/support.cpp refuses every restart and
 * says why; the machine carries on with the ROM, which fails as it would on the real CPU. */
bool peekaboo_hook_restart(void);
/* A returning hook at the top of driveclick_loadresource() (od-unix/driveclick.cpp), 2.0.8:
 * upstream loads WinUAE's A500 drive sounds from od-win32/resources/ by path (the source tree
 * built from, an install's data folder, the executable's), and none of those is beside a
 * packaged Peekaboo, so every drive was silent. od-peekaboo/driveclick.cpp decodes the same five
 * files, built into the library, into `samples` (indexed by DS_*) and returns true; false leaves
 * upstream's search to run. */
struct drvsample;
bool peekaboo_hook_driveclick_samples(struct drvsample* samples);
/* A filesystem unit's lamp flickers (od-unix/gui.cpp, gui_flicker_led): `unit` the unit, `status`
 * 1 a read, 2 a write. od-peekaboo/media.cpp counts each LED_HD unit's reads and writes for
 * PKC_EVENT_HD_ACTIVITY (PuAE's adm_drain_hd_activity). A directory unit's worker thread calls
 * it too. */
void peekaboo_hook_hd_activity(int led, int unit, int status);
/* A pot line in input mode with nothing charging it (inputdevice.cpp, cap_check): PuAE pulls
 * every port's pin 9 (line 1) up (its `#ifdef __LIBRETRO__` there), so a second button that
 * isn't held reads as released; WinUAE only for a port its own mappings call a gamepad. */
void peekaboo_hook_pot_pullup(int port, int line, int* charge);
/* WinUAE has rescanned its input mappings (inputdevice.cpp, inputdevice_updateconfig_internal:
 * a reset, or an input setting changed at a vertical blank), which sets each port's lines from
 * mappings the core hasn't: od-peekaboo says them again for what is in the ports. */
void peekaboo_hook_input_rescanned(void);
void peekaboo_hook_serial_out(int c);
/* uaelib.cpp, uaelib_demux_common: UaeLib(88, command, a2, a3, a4), Bartman's debug_*() calls
 * (od-peekaboo/bartman.cpp, PuAE's 0360 and 1520). */
struct TrapContext;
unsigned int peekaboo_hook_uaelib_barto(struct TrapContext *ctx, unsigned int command,
                                        unsigned int arg, unsigned int arg3, unsigned int arg4);
/* cfgfile.cpp, the end of built_in_chipset_prefs(): the chipset bundle's defaults are set; the
 * Agnus and Denise models and the Agnus size a configuration named, which the bundle resets, go
 * back (od-peekaboo/chipset.cpp, PuAE's 1190). */
struct uae_prefs;
void peekaboo_hook_chipset_prefs(struct uae_prefs *p);
/* akiko.cpp: the CD32 drive's commands, PKC_STREAM_CD (od-peekaboo/cdtrace.cpp, PuAE's 1690, the
 * finishing run's part D2). cd_accepted: a command's last byte came in (flags 1 a checksum error,
 * 2 an unknown command); cd_reply_queued: a reply of len bytes, the checksum included, waits for
 * RX DMA; cd_reply_done: the whole reply went out; cd_unit: a sector went to the guest;
 * cd_toc_entry: the next reply queued is a TOC entry, one a frame. The cd_exec scope is the drive
 * running a command; it reads the TOC counter as it ends. */
void peekaboo_hook_cd_accepted(const unsigned char *buf, int len, int flags);
void peekaboo_hook_cd_reply_queued(const unsigned char *buf, int len);
void peekaboo_hook_cd_reply_done(void);
void peekaboo_hook_cd_unit(void);
void peekaboo_hook_cd_toc_entry(void);
/* newcpu.cpp: cpu_halt() (a double bus fault) and cpureset() (the RESET instruction) while the CPU
 * test mode is on (od-peekaboo/cputest.cpp, PuAE's 1700, the finishing run's part D3): noted, and
 * true, so neither halts nor resets the machine. False while the mode is off. */
bool peekaboo_hook_cputest_halt(void);
bool peekaboo_hook_cputest_reset(void);
/* custom.cpp: a custom register written. custom_wput_1 passes copper_access (1: the copper's,
 * which its own hook in custom_wput_copper has, with 2 and the copper's address). */
void peekaboo_hook_reg_write(unsigned int addr, unsigned int value, unsigned int pc, int copper);
/* custom.cpp: a line's BPLCON1 as its line state records it, for WinUAE's fast line drawing; with
 * PKC_KNOB_BPLCON1_SCROLL off, no scroll (od-peekaboo/api.cpp). */
void peekaboo_hook_bplcon1_line(unsigned short *bplcon1);
/* drawing.cpp, denise_thread(): the Denise thread's first line. It keeps to a core of its own in
 * the emulator thread's L3 cache (od-peekaboo/affinity.cpp, F44). */
void peekaboo_hook_denise_thread(void);
/* custom.cpp, dma_cycle(): cpu_wait in the loop, once for each colour clock the cycle-exact CPU
 * waits for the chip bus (type: the slot's CYCLE_* owners); cpu_wait_done after it, once an
 * access; cpu_wait_read (the access's mode) and cpu_wait_write before each dma_cycle() call.
 * Inline and flag-tested: od-peekaboo/cpuwait.cpp (PKC_STREAM_CPU_WAIT) does the work. */
/* blitter.cpp: blit_start at the top of do_blitter() (the BLTSIZE write's blit; a restart from a
 * state isn't one), blit_end at the top of blitter_done_all() (BBUSY clears), blit_write in
 * blit_chipmem_agnus_wput() (each word the blitter writes; inline, flag-tested). od-peekaboo/
 * events.cpp, PKC_STREAM_BLIT, PuAE's adm_record_blit / _end / _write. */
void peekaboo_hook_blit_start(void);
void peekaboo_hook_blit_end(void);
extern int peekaboo_blit_data_on;
void peekaboo_blit_word(unsigned int addr, unsigned int w);
/* The blitter visualisation (od-peekaboo/blitvis.cpp, PKC_STREAM_BLIT_VIS, PuAE's 0970-0990):
 * blit_write stamps the word, and custom.cpp's bitplane fetch (bpl_fetch, after the fetch's
 * pointer is known: the plane, the address, the slot's colour clock, the fetch's bytes) takes a
 * stamp and tags where the word shows. Inline and flag-tested. */
extern int peekaboo_blitvis_on;
void peekaboo_blitvis_stamp(unsigned int addr);
void peekaboo_blitvis_fetch(int plane, unsigned int pt, int hpos, int bytes);
/* The index frame (od-peekaboo/index.cpp, PKC_SNAP_INDEX_FRAME, PuAE's adm_index_frame): the
 * same fetch, its words kept while the capture is on. Inline and flag-tested. */
extern int peekaboo_index_on;
void peekaboo_index_fetch(int plane, unsigned int pt, int hpos, int bytes);
/* drawing.cpp, bpldat_docopy(): Denise copies BPL1DAT-BPL8DAT to its shifters (dat, AGA's dat64),
 * at horizontal counter hcounter (lores pixels), in the window hstrt-hstop (quarter lores
 * pixels), at resolution res with planes planes, dual playfield or not, the shifters loading
 * where the counter's bits in shift_mask are shift[0] (odd planes) or shift[1] (even ones).
 * The palette chart (od-peekaboo/palvis.cpp, PKC_KNOB_PALETTE_VIS, PuAE's adm_palette_vis)
 * replaces the data. Inline and flag-tested. */
extern int peekaboo_palette_vis_on;
void peekaboo_palette_vis_copy(unsigned int* dat, unsigned long long* dat64, int hcounter,
                               int hstrt, int hstop, int res, int planes, bool dual,
                               const int* shift, int shift_mask);
static inline void peekaboo_hook_bpl_copy(unsigned int* dat, unsigned long long* dat64,
                                          int hcounter, int hstrt, int hstop, int res,
                                          int planes, bool dual, const int* shift,
                                          int shift_mask)
{
    if (peekaboo_palette_vis_on) {
        peekaboo_palette_vis_copy(dat, dat64, hcounter, hstrt, hstop, res, planes, dual, shift,
                                  shift_mask);
    }
}
static inline void peekaboo_hook_blit_write(unsigned int addr, unsigned int w)
{
    if (peekaboo_blit_data_on) {
        peekaboo_blit_word(addr, w);
    }
    if (peekaboo_blitvis_on) {
        peekaboo_blitvis_stamp(addr);
    }
}
static inline void peekaboo_hook_bpl_fetch(int plane, unsigned int pt, int hpos, int bytes)
{
    if (peekaboo_blitvis_on) {
        peekaboo_blitvis_fetch(plane, pt, hpos, bytes);
    }
    if (peekaboo_index_on) {
        peekaboo_index_fetch(plane, pt, hpos, bytes);
    }
}
/* The fixed clock (od-peekaboo/fixedrtc.cpp, PKC_KNOB_RTC_FIXED, PuAE's 1610): rtc_time after
 * each localtime() of the battery-backed clock (rtc.cpp's two chips, cia.cpp's clock_bget) gives
 * the fixed time instead while one is set. Inline and flag-tested. */
struct tm;
extern long long peekaboo_rtc_fixed_base;
struct tm* peekaboo_rtc_now(void);
static inline void peekaboo_hook_rtc_time(struct tm** ct)
{
    if (peekaboo_rtc_fixed_base) {
        *ct = peekaboo_rtc_now();
    }
}
/* The write blocks and the blitter's kill switch (od-peekaboo/blocks.cpp, PuAE's 1040 and 1050).
 * custom.cpp, custom_wput_copper(): copper_blocked at the top drops a copper write on a blocked
 * line before anything sees it (PKC_KNOB_COPPER_BLOCK); copper_reg_chip after get_reg_chip()
 * clears the write's chips for a blocked BPL1PT-BPL6PT (PKC_KNOB_BPLPTR_BLOCK), after the DMA
 * record and the register-write stream have seen it. blitter.cpp, blit_chipmem_agnus_wput():
 * blit_write_dropped drops a word the blitter writes while PKC_KNOB_BLITTER_WRITES is off, and
 * keeps the bus latch. Inline and flag-tested. */
extern int peekaboo_copper_block_on, peekaboo_bplptr_block_on, peekaboo_blitter_writes_off;
bool peekaboo_copper_line_blocked(void);
void peekaboo_copper_bplptr_block(int reg, int* chips);
void peekaboo_blit_write_dropped(unsigned int w);
static inline bool peekaboo_hook_copper_blocked(void)
{
    return peekaboo_copper_block_on && peekaboo_copper_line_blocked();
}
static inline void peekaboo_hook_copper_reg_chip(int reg, int* chips)
{
    if (peekaboo_bplptr_block_on) {
        peekaboo_copper_bplptr_block(reg, chips);
    }
}
static inline bool peekaboo_hook_blit_write_dropped(unsigned int w)
{
    if (!peekaboo_blitter_writes_off) {
        return false;
    }
    peekaboo_blit_write_dropped(w);
    return true;
}
/* custom.cpp, process_copper(): copper_insn as an instruction's second word is in (a MOVE has
 * written), ip past it; generate_copper() returns at once while copper_held: a copper step has
 * stopped the copper until the next run (od-peekaboo/events.cpp, PKC_STREAM_COPPER and
 * PKC_COND_COPPER, PuAE's 1480). */
void peekaboo_hook_copper_insn(unsigned int ip, unsigned int ir0, unsigned int ir1);
extern int peekaboo_copper_held;
static inline bool peekaboo_hook_copper_held(void)
{
    return peekaboo_copper_held != 0;
}
/* disk.cpp: disk_dma_start in DSKLEN_2() once the drive is chosen (dr 4: none), disk_dma_end in
 * disk_dmafinished() and as DSKLEN aborts a transfer, disk_write as drive_write_adf_amigados()
 * has written a track to the image; custom.cpp's dmal_emu_disk(): disk_dma_word after each word
 * a read stores (od-peekaboo/disklog.cpp, PKC_STREAM_DISK_DMA and _DISK_WRITE). */
void peekaboo_hook_disk_dma_start(int dr);
void peekaboo_hook_disk_dma_end(unsigned int dskpt, int aborted);
void peekaboo_hook_disk_dma_word(unsigned int addr, unsigned int w);
void peekaboo_hook_disk_write(int drive, int track);
extern int peekaboo_cw_on, peekaboo_cw_kind;
/* Frame timing (guestdbg.cpp) while a capture runs: the CPU-wait hook's blitter slots, DMACONR
 * reads (custom.cpp, custom_wget_1) and blitter-nasty (newcpu.cpp, do_specialties). */
extern int peekaboo_ft_live;
void peekaboo_ft_poll(unsigned int pc, unsigned int status);
void peekaboo_ft_nasty(unsigned int cycles);
void peekaboo_cw_wait(unsigned int type);
void peekaboo_cw_access(void);
static inline void peekaboo_hook_cpu_wait(unsigned int type)
{
    if (peekaboo_cw_on | peekaboo_ft_live) {
        peekaboo_cw_wait(type);
    }
}
static inline void peekaboo_hook_dmaconr(unsigned int pc, unsigned int status)
{
    if (peekaboo_ft_live) {
        peekaboo_ft_poll(pc, status);
    }
}
static inline void peekaboo_hook_blit_nasty(unsigned int cycles)
{
    if (peekaboo_ft_live) {
        peekaboo_ft_nasty(cycles);
    }
}
/* Paula's telemetry (paula.cpp, PKC_STREAM_AUDIO; PuAE's 0190), flag-tested: audio.cpp's
 * newsample(), each sample a channel takes. */
extern int peekaboo_audio_trace_on;
void peekaboo_audio_sample(int nr, int sample, int vol, int per, int dmaon);
static inline void peekaboo_hook_audio_sample(int nr, int sample, int vol, int per, bool dmaon)
{
    if (peekaboo_audio_trace_on) {
        peekaboo_audio_sample(nr, sample, vol, per, dmaon ? 1 : 0);
    }
}
/* The chipset checks (chipcheck.cpp, PKC_STREAM_CHIPCHECK; PuAE's 1500). WinUAE's access
 * validator (debug.cpp's debug_check_reg and debug_invalid_reg, cia.cpp's validate_cia and CIA
 * word accesses) runs while peekaboo_cc_on too; a returning hook before each of its write_log
 * lines notes the finding and says whether the console's own validator wants the line. */
extern int peekaboo_cc_on;
extern int memwatch_access_validator;
void peekaboo_chipcheck_note(int kind, unsigned int reg, unsigned int addr, unsigned int value,
                             int size, int write);
static inline bool peekaboo_hook_chipcheck(int kind, unsigned int reg, unsigned int addr,
                                           unsigned int value, int size, int write)
{
    if (peekaboo_cc_on) {
        peekaboo_chipcheck_note(kind, reg, addr, value, size, write);
    }
    return memwatch_access_validator != 0;
}
/* Every bus error the CPU is given, ours (fault.cpp) or the machine's own: newcpu.cpp's
 * hardware_exception2, UAE's common entry for them (events.cpp, PKC_STREAM_BUS; PuAE's 1690). */
void peekaboo_hook_bus_error(unsigned int addr, bool read, bool ins, int size);
/* Floppy fault injection (fault.cpp, PuAE's 1680), flag-tested: disk.cpp's DMA read (the drive,
 * as a scope around disk_doupdate_read; each bit in; each word for DSKDAT) and drive_write_data
 * (true: the write does not land). */
extern int peekaboo_fault_disk_on;
void peekaboo_fault_disk_read(int drive, int cyl, int side);
void peekaboo_fault_disk_word(unsigned short* w);
void peekaboo_fault_disk_sync(unsigned short* w, unsigned short sync);
bool peekaboo_fault_disk_dropwrite(int drive, int cyl, int side);
static inline void peekaboo_hook_disk_word(unsigned short* w)
{
    if (peekaboo_fault_disk_on) {
        peekaboo_fault_disk_word(w);
    }
}
static inline void peekaboo_hook_disk_sync_bit(unsigned short* w, unsigned short sync)
{
    if (peekaboo_fault_disk_on) {
        peekaboo_fault_disk_sync(w, sync);
    }
}
static inline bool peekaboo_hook_disk_dropwrite(int drive, int cyl, int side)
{
    return peekaboo_fault_disk_on && peekaboo_fault_disk_dropwrite(drive, cyl, side);
}
static inline void peekaboo_hook_cpu_wait_done(void)
{
    if (peekaboo_cw_on) {
        peekaboo_cw_access();
    }
}
static inline void peekaboo_hook_cpu_wait_read(int mode)
{
    peekaboo_cw_kind = (mode == 2 || mode == -2) ? 2 : 1; /* 2: an instruction fetch */
}
static inline void peekaboo_hook_cpu_wait_write(void)
{
    peekaboo_cw_kind = 3;
}
/* newcpu.cpp, m68k_setstopped(): a STOP or LPSTOP has run; `stopped` is regs.stopped before it,
 * set when the CPU was waiting already, so this was one of STOP's idle re-dispatches, which
 * reverse execution's positions leave out (od-peekaboo/rev.cpp). Inline, no test. */
extern unsigned int peekaboo_rev_spins;
static inline void peekaboo_hook_cpu_stop(int stopped)
{
    peekaboo_rev_spins += stopped != 0;
}
/* newcpu.cpp, m68k_run_1 and m68k_run_1_ce: an instruction is about to run at `pc` (not one of
 * STOP's re-dispatches): with PKC_KNOB_REV_RING on, the PC goes in the ring at its position
 * (od-peekaboo/rev.cpp, PuAE's 1530). Inline, flag-tested. */
extern int peekaboo_rev_ring_on;
void peekaboo_rev_ring_put(unsigned int pc);
/* F56: set around the cycles a CPU loop spends between two instructions with no boundary check
 * before the next one (m68k_run_3ce's cycle for all-cached accesses, the MMU 040/060 loops'
 * cycles at the loop top): a PC set_register writes at a frame end parked there is the next
 * instruction's, and isn't written again at the boundary (od-peekaboo/debugger.cpp). */
extern int peekaboo_cpu_between;
static inline void peekaboo_hook_cpu_between(int on)
{
    peekaboo_cpu_between = on;
}
static inline void peekaboo_hook_cpu_insn(unsigned int pc, int stopped)
{
    if (peekaboo_rev_ring_on && !stopped) {
        peekaboo_rev_ring_put(pc);
    }
}
#endif

#define PEEKABOO_HOOK(name, ...) peekaboo_hook_##name(__VA_ARGS__)

#ifdef __cplusplus
/* A scope hook: one line that holds a lock (or anything else) until the end of the block it is
 * in. zfile_list: zfile.cpp keeps its open files in one unlocked list (zlist); the services
 * (od-peekaboo/services.cpp) open files on the host's threads while the emulator thread opens its
 * own, so the list's changes take this lock (zfile_create, zfile_fclose; recursive). */
struct PeekabooScope_zfile_list
{
    PeekabooScope_zfile_list();
    ~PeekabooScope_zfile_list();
    PeekabooScope_zfile_list(const PeekabooScope_zfile_list&) = delete;
    PeekabooScope_zfile_list& operator=(const PeekabooScope_zfile_list&) = delete;
};
/* irq: newcpu.cpp's do_interrupt, around each Exception(nr + 24): made with the level, the PC
 * and SR the interrupt finds, and at the end the handler's first instruction (od-peekaboo/
 * events.cpp, PKC_STREAM_IRQ; PuAE's 1590). */
/* bplcon1_scroll: drawing.cpp's update_bplcon1(), which works out the shifter's delays from
 * Denise's BPLCON1: with PKC_KNOB_BPLCON1_SCROLL off it sees no scroll, and the register keeps
 * its value when the scope ends (PuAE's adm_set_bplcon1_scroll, from ENGINE9000). */
struct PeekabooScope_bplcon1_scroll
{
    explicit PeekabooScope_bplcon1_scroll(unsigned short* bplcon1);
    ~PeekabooScope_bplcon1_scroll();
    PeekabooScope_bplcon1_scroll(const PeekabooScope_bplcon1_scroll&) = delete;
    PeekabooScope_bplcon1_scroll& operator=(const PeekabooScope_bplcon1_scroll&) = delete;
    unsigned short* reg;
    unsigned short kept;
};
/* cd_exec: akiko.cpp's cdrom_run_command_run(), the drive running the command it was given (od-
 * peekaboo/cdtrace.cpp): its end reads cdrom_toc_counter, set when a play starts with a TOC read. */
struct PeekabooScope_cd_exec
{
    explicit PeekabooScope_cd_exec(const int* toc_counter);
    ~PeekabooScope_cd_exec();
    PeekabooScope_cd_exec(const PeekabooScope_cd_exec&) = delete;
    PeekabooScope_cd_exec& operator=(const PeekabooScope_cd_exec&) = delete;
    const int* toc;
};
/* disk_read: disk.cpp's disk_doupdate_read, the drive a DMA read runs on (fault.cpp). */
struct PeekabooScope_disk_read
{
    PeekabooScope_disk_read(int drive, int cyl, int side)
    {
        if (peekaboo_fault_disk_on) {
            peekaboo_fault_disk_read(drive, cyl, side);
        }
    }
    ~PeekabooScope_disk_read()
    {
        if (peekaboo_fault_disk_on) {
            peekaboo_fault_disk_read(-1, 0, 0);
        }
    }
    PeekabooScope_disk_read(const PeekabooScope_disk_read&) = delete;
    PeekabooScope_disk_read& operator=(const PeekabooScope_disk_read&) = delete;
};
struct PeekabooScope_irq
{
    explicit PeekabooScope_irq(int level);
    ~PeekabooScope_irq();
    PeekabooScope_irq(const PeekabooScope_irq&) = delete;
    PeekabooScope_irq& operator=(const PeekabooScope_irq&) = delete;
    int level;
    unsigned int from;
    unsigned short sr;
};
#endif

#define PEEKABOO_HOOK_SCOPE(name, ...) PeekabooScope_##name peekaboo_scope_##name{__VA_ARGS__}

#endif /* PEEKABOO_HOOKS_H */
