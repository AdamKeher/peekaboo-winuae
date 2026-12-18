# od-peekaboo: WinUAE as Peekaboo's emulator core

This branch (`peekaboo`) is upstream WinUAE (tonioni/WinUAE) at a release tag, plus:

- `peekaboo/CMakeLists.txt`: builds `peekaboo_core` (a shared library) from upstream's own
  CMake targets, and `pkc_run`, a driver that runs the library from the command line;
- `od-peekaboo/`: the host layer of a core that lives inside Peekaboo's process: the API
  (`api.cpp`, implementing `PkcApi` from Peekaboo's `src/core/coreapi/peekaboo_core.h`) and the
  od-unix backends that a library must not use as they are (window, audio device, signals,
  console);
- a few small changes to upstream files, listed below. Keep them few and small: each one is a
  possible conflict at every merge of a new release.

Updating to a new WinUAE release: `git fetch upstream --tags`, `git merge <tag>`, rebuild,
run `pkc_run` (below), and compare the hashes with the previous release's.

## Building

```
cmake -S peekaboo -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DPEEKABOO_CORE_API_DIR=<peekaboo>/src/core/coreapi
cmake --build <build> --target peekaboo_core pkc_run
```

On Windows the compiler is MinGW GCC (mingw-w64, posix threads), with zlib and libpng from
Peekaboo's vcpkg tree (`-DCMAKE_PREFIX_PATH=<vcpkg_installed>/x64-mingw-static`, and
`-DZLIB_LIBRARY=.../libzs.a -DPNG_LIBRARY=.../libpng16.a`).

## Running

```
pkc_run --core peekaboo_core.dll --kick kick34005.A500 --frames 1000 --hash-every 50
pkc_run --core peekaboo_core.dll --kick kick34005.A500 --df0 disk.adf --frames 2000 --png out.png
```

Two runs with the same arguments print the same hashes, frame for frame, and the same audio
hash. `PKC_CORE_ARGS` passes WinUAE command-line switches to the core (e.g. `-nomt`).

## What od-peekaboo replaces

On every platform, files of upstream's `winuae_core` target that are left out of the library:

| Upstream file | Replaced by | Why |
| --- | --- | --- |
| `od-unix/video_null.cpp` | `od-peekaboo/video.cpp` | frames go to `get_frame()` |
| `od-unix/sound.cpp` | `od-peekaboo/sound.cpp` | samples go to `read_audio()`; kept in warp mode; no rate adjustment |
| `od-unix/logging.cpp` | `od-peekaboo/logging.cpp` | the log goes to `PkcHost::log`; no stdin console |
| `od-unix/support.cpp` | `od-peekaboo/support.cpp` | no signal handlers or alarm in a library; quitting comes from the host |
| `gdb_monitor.cpp`, `gdb_protocol.cpp`, `gdb_server.cpp`, `gdb_target.cpp`, `od-generic/gdb_transport.cpp` | `od-peekaboo/stops.cpp` | the remote debugger's seam (`gdb_server.h`): the API is the debugger's one client, so `debug()` stops through `gdb_server_stop()` and never opens its console (phase 2 group 2) |
| `od-unix/clipboard.cpp` | `od-peekaboo/clipboard.cpp` | the host's clipboard is the API (`clipboard_put` / `get`, `PKC_SNAP_CLIPBOARD`), not the desktop's: no SDL, `wl-paste` or `xclip`. WinUAE's portable engine (`od-generic/clipboard.cpp`, `clipboard_common.h`) does the Amiga side (phase 2 part E) |
| `od-unix/parallel.cpp` | `od-peekaboo/hostio.cpp` | the printer is a file the host names (`peekaboo.parallel.output`), appended to; never a command (`lpr`, `gs`, `\|cmd`) or a device (phase 2 part E) |
| `od-unix/screenshot.cpp` | `od-peekaboo/screenshot.cpp` | the host's pictures come from `get_frame()`; no files, no clipboard. A savestate gets no PIC0 (a PNG for WinUAE's GUI that no restore reads, and about 9 of a save's 10 ms) |

On Windows only (MinGW), POSIX-only files:

| Upstream file | Replaced by | Why |
| --- | --- | --- |
| `od-unix/path_expand.cpp` | `od-peekaboo/win32/path_expand.cpp` | drive letters and UNC paths are absolute |
| `od-unix/serial.cpp`, `serial_helpers.cpp` | `od-peekaboo/hostio.cpp`, `od-peekaboo/win32/serial.cpp` | termios. `hostio.cpp` is PuAE's host port (its 1210/1270): TCP (listen or connect, WinUAE's `TCP://host:port[/connect]`) and COM ports, from `peekaboo.serial.port`; `win32/serial.cpp` stubs the rest (the serial map, the Ethernet bridge). Other platforms keep od-unix's port |

And on Windows, POSIX calls MinGW lacks, in `od-peekaboo/win32/posix.cpp`, declared by the
headers in `od-peekaboo/compat/win32` (on the include path ahead of the system's, and
`peekaboo_posix.h` force-included): `pread`, `pwrite`, `realpath`, `sysconf`, `statvfs`,
`utimes`, `symlink` (always fails, as in WinUAE for Windows), `dlopen`/`dlsym`/`dlclose`/
`dlerror`, `timegm` (`_mkgmtime`), `O_CLOEXEC`; `<arpa/inet.h>` is Winsock and
`<sys/ioctl.h>` is empty.

`od-peekaboo/upstream_gaps.cpp` defines two variables upstream's shared code uses even with the
feature that defines them switched off (`avioutput_requested`, `log_a2065`).

## Changes to upstream files

| File | Change |
| --- | --- |
| `custom.cpp` | `PEEKABOO_HOOK(frame_end)` at the end of `vsync_handler_render()`, and `PEEKABOO_HOOK(frame_start)` in `vsync_do()` before `savestate_check()` (line 0, where WinUAE takes its own savestates), each inside `#ifdef PEEKABOO_CORE`; `PEEKABOO_HOOK(reg_write, ...)` in `custom_wput_1()` after its write shadow and in `custom_wput_copper()` (phase 2 part G: every custom register write, the CPU's and the copper's; `custom_wput_1` skips the copper's, which the copper's own hook has with its address); `PEEKABOO_HOOK(bplcon1_line, &l->bplcon1);` after each of the two places a line's state records BPLCON1 (`draw_line_fast()`, `storelinestate()`), for the fast line drawing (phase 2 part F, `PKC_KNOB_BPLCON1_SCROLL`); an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_custom_bplcon0()` (`od-peekaboo/picture.cpp`: PuAE's auto resolution ignores a frame by a BPLCON0 bit) and `peekaboo_custom_peek(offset, &value)` (`od-peekaboo/debugger.cpp`, phase 2 group 1: the registers only hardware writes, as `custom_wget_1` reads them but without its side effects); `peekaboo_cia_hsync()`, `peekaboo_custom_rga_bltadd(slot)` and `peekaboo_custom_rga_set_bltadd(slot, add)` (`od-peekaboo/state.cpp`, core-api.md F50: what a restore keeps from the machine before the load because WinUAE's state leaves it out); in `custom_wput_copper()`, `if (PEEKABOO_HOOK(copper_blocked)) return;` at the top and `PEEKABOO_HOOK(copper_reg_chip, reg, &c);` after `get_reg_chip()`, each inside `#ifdef PEEKABOO_CORE` (third run part D4, `od-peekaboo/blocks.cpp`, PuAE's 1040: the copper block drops a write before anything sees it, the BPL1PT-BPL6PT block clears the write's chips after the DMA record and the register-write stream have it); in `handle_rga_out()`'s bitplane fetch `PEEKABOO_HOOK(bpl_fetch, num, pt, hp, fetchmode_bytes);` inside `#ifdef PEEKABOO_CORE` (third run part D2, `od-peekaboo/blitvis.cpp`, PuAE's 0970-0990: a word the blitter stamped is tagged where it shows) |
| `blitter.cpp` | `PEEKABOO_HOOK(blit_start)` at the top of `do_blitter()`, `PEEKABOO_HOOK(blit_end)` at the top of `blitter_done_all()`, and in `blit_chipmem_agnus_wput()` `if (PEEKABOO_HOOK(blit_write_dropped, w)) return;` (third run part D3, `od-peekaboo/blocks.cpp`, PuAE's 1050: `PKC_KNOB_BLITTER_WRITES` off drops the word and its record, keeping the bus latch) then `PEEKABOO_HOOK(blit_write, addr, w)` (the blit stream's words, and the blitter visualisation's stamp, `blitvis.cpp`), each inside `#ifdef PEEKABOO_CORE` (`od-peekaboo/events.cpp`, `PKC_STREAM_BLIT`) |
| `newcpu.cpp` | `PEEKABOO_HOOK(state_restored)` in `m68k_go()` after `savestate_restore_final()`, before the CPU runs, inside `#ifdef PEEKABOO_CORE`; `PEEKABOO_HOOK(cpu_stop, regs.stopped)` in `m68k_setstopped()` and `PEEKABOO_HOOK(cpu_insn, r->instruction_pc, r->stopped)` in `m68k_run_1()` and `m68k_run_1_ce()` after `instruction_pc` is set, each inside `#ifdef PEEKABOO_CORE` (third run part B, reverse execution: inline flag tests in `peekaboo_hooks.h`; the STOP spins 6.1's `instruction_cnt` counts, and the PC ring, a call only while it is on); `PEEKABOO_HOOK_SCOPE(irq, nr)` at the top of `do_interrupt()`'s loop, around each `Exception(nr + 24)`: the PC and SR the interrupt finds, and the handler's first instruction as the scope ends (phase 2 part G, PuAE's 1590: nested levels each a record); an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_cpu_fake030(...)` (`od-peekaboo/debugger.cpp`: a 68030 without its MMU keeps PMOVE's registers in file-static shadows), and one with `peekaboo_cpu_opcode_words(opcode)` (`od-peekaboo/stops.cpp`, the CPU trace: the CPU table's length, which PuAE's trace reads as words though it is bytes) |
| `debug.cpp` | an accessor block at the end, inside `#ifdef PEEKABOO_CORE` (`od-peekaboo/stops.cpp`, phase 2 group 2): `peekaboo_debug_trace_mode()`, `peekaboo_debug_resume(check)` (what `debug()`'s tail does when its console returns: check each instruction while anything needs it), `peekaboo_debug_cancel_trace()` (PuAE's 1450), `peekaboo_debug_set_nextpc(pc)` (the console's `z`; its register dump would set it), `peekaboo_debug_beam(set, v, h)` (`fs v h`) and `peekaboo_debug_watch_hit()` (`mwhit`): file-static state |
| `drawing.cpp` | `PEEKABOO_HOOK(denise_thread);` at the top of `denise_thread()`, inside `#ifdef PEEKABOO_CORE`: the Denise thread keeps to one logical processor of each core in the emulator thread's L3 cache, so the two never share a core or cross dies (`affinity.cpp`, F44; the emulator thread keeps to it from `emulator_thread_main`); `PEEKABOO_HOOK_SCOPE(bplcon1_scroll, &bplcon1_denise);` at the top of `update_bplcon1()`, inside `#ifdef PEEKABOO_CORE`: with `PKC_KNOB_BPLCON1_SCROLL` off the shifter's delays are worked out from no scroll, and the register keeps its value (phase 2 part F, PuAE's 1020); an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_drawing_bplcon1_update()` (Denise's queue flushed, then `update_bplcon1()`: a change of the knob shows from the next line, at the next frame end) |
| `cia.cpp` | an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_cia_peek(num, r)` (`od-peekaboo/debugger.cpp`, phase 2 group 1: a CIA as `dumpcia` shows it, the ports as read, the timers counting, the ICR not cleared); in `clock_bget()` `PEEKABOO_HOOK(rtc_time, &ct);` after its `localtime()`, inside `#ifdef PEEKABOO_CORE` (the third run's stretch, `od-peekaboo/fixedrtc.cpp`, PuAE's 1610: the fixed clock) |
| `rtc.cpp` | `PEEKABOO_HOOK(rtc_time, &ct);` after the `localtime()` in `get_clock_msm()` and `get_clock_ricoh()`, each inside `#ifdef PEEKABOO_CORE` (the third run's stretch, `od-peekaboo/fixedrtc.cpp`, `PKC_KNOB_RTC_FIXED`: while a time is set, the clock reads it, moving with emulated time) |
| `ar.cpp` | an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_cartridge_kind()` (`od-peekaboo/api.cpp`, phase 2 part E: `media_get(PKC_MEDIA_CARTRIDGE)`'s kind, PuAE's `adm_get_cartridge` numbering: 1-3 an Action Replay of that model, 4 HRTMon, 5 the A1200's, 6 Super IV). The freeze itself is upstream's `action_replay_freeze()` |
| `gayle.cpp` | an accessor block at the end, inside `#ifdef PEEKABOO_CORE` (`od-peekaboo/media.cpp`, phase 2 part E): `peekaboo_pcmcia_insert(kind, path, readonly)`, `peekaboo_pcmcia_eject()`, `peekaboo_pcmcia_state(...)` and `peekaboo_pcmcia_frame_end()`, PuAE's `adm_pcmcia_*` (its patch 1720) on upstream's own `initpcmcia()` / `freepcmcia()`: a card put in or taken out while the machine runs, served at a frame end inside the emulation; a swap leaves the slot empty for 50 frames; a reset's `gayle_free_units()` frees the card and it goes back in, as a real card stays in its slot; an eject closes the image |
| `serial.cpp` | `PEEKABOO_HOOK(serial_out, serdatshift_masked);` in `serdatcopy()` after the word is masked, inside `#ifdef PEEKABOO_CORE`: each word the Amiga sends, for `PKC_STREAM_SERIAL_OUT` (PuAE's 0250; phase 2 part E) |
| `inputdevice.cpp` | `PEEKABOO_HOOK(pot_pullup, joy, i, &charge);` in `cap_check()` after the CD32 pad's pull-up, and `PEEKABOO_HOOK(input_rescanned);` at the end of `inputdevice_updateconfig_internal()`, each inside `#ifdef PEEKABOO_CORE` (night run part E: PuAE's pin 9 pull-up, and the port lines said again after WinUAE rescans its mappings); an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_inputdevice_set_cd32_pad(port, on)` (WinUAE's `cd32_pad_enabled`, which its first CD32 button event turns on and only a rescan of its mappings turns off), `peekaboo_inputdevice_set_analog(port, on)` (`analog_port`: the pots count to the stick; no digital lines, no mouse) and `peekaboo_inputdevice_set_lines(port, button9, pen)` (`digital_port`: pin 9 a button line, pin 5 never; `lightpen_port`: a pen's pull-ups) - what WinUAE works out from its own mappings, which the core hasn't |
| `savestate.cpp` | an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_savestate_save(hint)`, `save_state()`'s save to a memory zfile (uncompressed, no dialogs); and `if (PEEKABOO_HOOK(lean_save)) return 1;` in `save_state_internal()` after the first END marker (F25: no CONF or LOG chunk in a save to memory) |
| `custom.cpp`, F24 | an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_custom_beam_on(n)`, the beam's counters (`agnus_hpos`, `hhpos`, `linear_hpos`, `currcycle_cck`, the Denise RGA cycle) n colour clocks on as `inc_cck()` moves them, no DMA slot and no event (`od-peekaboo/api.cpp`, after a restore; the finishing run's part B4) |
| `audio.cpp` | in the accessor block at the end (`peekaboo_audio_filter_state`'s): `peekaboo_audio_sample_phase()` and `peekaboo_audio_set_sample_phase()`, `next_sample_evtime`, which the savestate leaves out and `audio_reset()` sets afresh (`od-peekaboo/state.cpp`'s header, F24) |
| `memory.cpp` | `if (PEEKABOO_HOOK(lean_save)) return NULL;` at the top of `save_rom()`, inside `#ifdef PEEKABOO_CORE` (F25: no ROM chunk in a save to memory) |
| `zfile.cpp` | `PEEKABOO_HOOK_SCOPE(zfile_list)` at the top of `zfile_create()` and `zfile_fclose()`, inside `#ifdef PEEKABOO_CORE`: a recursive lock (`od-peekaboo/services.cpp`) on zfile's list of open files, which upstream changes unlocked; the services open archives on the host's threads while the emulator thread opens its own (savestates, disk images) |
| `od-unix/sysconfig.h` | Win64 (LLP64) sizes; the Windows type and call names od-unix defines for itself are left to the real Windows headers under `_WIN32`; `_istalnum` |
| `od-generic/fsdb_posix.cpp` | `raw_time()`: no `tm_gmtoff` or `st_mtim` under `_WIN32` |
| `od-unix/filesys_host.cpp` | `unix_local_offset()` and `my_stat()`: the same |
| `disk.cpp`, `media_read_track` | in the accessor block at the end (`od-peekaboo/media.cpp`'s): `peekaboo_disk_read_track(num, track, buf, len)`, PuAE's `adm_read_disk_track_raw`, one track's sectors from the image file (phase 2 part E, Q8 #7; F17 (a)) |
| `disk.cpp` | `if (PEEKABOO_HOOK(lean_save)) return 0;` at the top of `getadfcrc()`, inside `#ifdef PEEKABOO_CORE` (F25: no image re-read and CRC in a save to memory); an accessor block at the end, inside `#ifdef PEEKABOO_CORE`: `peekaboo_disk_write_protected`, `peekaboo_disk_force_write_protect` (the drive's forced protection and the slot's, never the host file's mode, which `disk_setwriteprotect` would change), `peekaboo_disk_busy` (an insert or eject still in its delay), `peekaboo_disk_cylinder`, `peekaboo_disk_forced_write_protect` |
| `uaelib.cpp` | `case 88: return PEEKABOO_HOOK(uaelib_barto, ctx, ARG1, ARG2, ARG3, ARG4);` in `uaelib_demux_common()`, inside `#ifdef PEEKABOO_CORE`: Bartman's debug_*() calls (`od-peekaboo/bartman.cpp`): commands 0-3 the drawing (`PKC_STREAM_DEBUG_DRAW`, PuAE's 1520, third run part D), 4 and 6 the resources, 5 the idle marks (second run, group 7; ARG3 and ARG4 since the drawing) |
| `.github/workflows/peekaboo-core.yml` | a new file beside upstream's workflows: builds the library and `pkc_run` on macOS and Linux, checks the one export, and boots the built-in AROS ROM twice (the same picture every frame, the same audio). Started by hand (`workflow_dispatch`); upstream's `build-winuae-binary.yml` is unchanged |

Hooks are declared in `od-peekaboo/peekaboo_hooks.h`, which is force-included into upstream's
targets, so a hook is one line in an upstream file and needs no `#include`.

Three hook shapes are allowed in an upstream file, each on one line inside `#ifdef PEEKABOO_CORE`:
a call (`PEEKABOO_HOOK(name);`), a scope (`PEEKABOO_HOOK_SCOPE(name);`), and, since the night run
of 16-17 Dec (Q4), a return on a flag the layer keeps: `if (PEEKABOO_HOOK(name)) return <value>;`.
Anything more is an accessor block at the end of the file. The one returning hook is
`lean_save` (`od-peekaboo/state.cpp`, F25). A call may pass arguments:
`PEEKABOO_HOOK(pot_pullup, joy, i, &charge);` (`od-peekaboo/api.cpp`, night run part E).

## Behaviour the core imposes on the configuration

`configure()` puts `rndseed=1` before the host's configuration (the host can override it) and
`warp=true` after it:

- WinUAE seeds its random numbers from the clock when `rndseed` is 0 and uses them for a random
  delay of up to 32767 cycles before the CPU starts, disk timing and power-up memory contents.
  A fixed seed makes a cold boot the same every time.
- In warp mode WinUAE never waits for real time; the host paces the machine by calling `run()`.
  Warp mode also draws one frame in ten on a machine that isn't cycle-exact; the frame-end hook
  sets `gfx_framerate` back to 1.

WinUAE's host settings (`winuae.ini`) are written to the host's save directory, with every
path in them pointing at the host's directories, never the user's own WinUAE settings.

The configuration and the settings file are named for the loaded image,
`peekaboo_core_<pid>_<address>.uae` / `.ini` (F23): two images in one process (the host's boot
block preview loads a second copy) or two processes sharing a save directory never share them.
`destroy()` deletes both.

The host's text is read line by line (F21):

- Plain `.uae` lines go to WinUAE's own parser as they are. A key it doesn't take is logged once,
  by name, at the first stop (`PKC_LOG_WARN`), and not refused: WinUAE's key set changes between
  releases.
- `peekaboo.*` lines are the core API's own. `peekaboo.drive.<n>.enabled` and `.type` become
  `floppy<n>type=` and `nr_floppies=` lines after the host's. Any other `peekaboo.*` key
  (`peekaboo.drive.<n>.bridge` included: a live drive is `apply_config`'s) is refused with
  `PKC_E_CONFIG`, naming the line.

`apply_config()` takes the same text (phase 1 part G). Every line is checked before any is
applied, so a refused line changes nothing:

- `peekaboo.port.<n>.device` (ports 0 and 1): `none`, `joystick`, `cd32`, `analog`, and in port 1
  `lightpen` or `lightgun`, at any time, the machine or not, kept across `configure` (the host
  says it once, when it loads the core). It decides what `push_input`'s port state reaches
  WinUAE: `none` takes no joystick state (in the mouse port, the mouse alone: the default), and
  only a `cd32` port is sent the CD32 buttons and has WinUAE's pad on. Each port's lines are said
  as PuAE's mappings have them, every run and after each rescan of WinUAE's own
  (`say_port_lines`, `PEEKABOO_HOOK(input_rescanned)`), since the core has no mappings of its own.
  Night run part E (Q6), all checked against PuAE with `tests/native/input_probe.s` (the words it
  stores are PuAE's for the same input, `NativeCoreInput.*`):
  - `analog`: the left stick (`PKC_INPUT_ANALOG` codes 0 and 1, the host having applied PuAE's
    deadzone, and only what PuAE would send) charges the pots through `JOY<n>_HORIZ_POT` /
    `VERT_POT` at PuAE's scale (`input.analog_joystick_multiplier=100`, `_offset=0` in the
    configure text; WinUAE's defaults are 18 and -5). Fire 1, 2, yellow and fire 3 are the left,
    right, up and down lines, as PuAE maps the pad's B, A, Y and X; no mouse. The right stick
    (codes 2, 3) isn't taken: PuAE's analog stick mouse is the host's (motion on `PKC_INPUT_MOUSE`).
  - `lightpen` / `lightgun`: `PKC_INPUT_LIGHTPEN` (port 1) points at a pixel of the picture last
    handed over; the core works out where PuAE latches it (its `lightpen_update` from the place in
    its buffer: `((x + border) >> shift >> 1) + 29`, the line below the pixel's own, none past its
    buffer's right edge) and sets WinUAE's `lightpen_cx` / `_cy` (with `lightpen_x` / `_y`
    negative, so WinUAE's own conversion leaves them). The pen's switch is the third button
    (POTGOR bit 12), the gun's trigger the left line; `lightpen_crosshair=false`.
  - Every port's pin 9 is pulled up as PuAE has it (`#ifdef __LIBRETRO__` in its `cap_check`): a
    second button not held reads released. WinUAE pulls it up only for a port its own mappings
    call a gamepad, so before this an idle joystick's second button read pressed.
  - Two directions at once go up / down first, as PuAE sends them: the order moves JOYxDAT's
    counter bits (`joymousecounter`).
  - Not copied from PuAE: its pen is driven by the mouse, so its activation nudge steps port 0's
    counter once, and the first trigger makes port 1 a mouse port (POT1DAT 0A0A from then on; a
    released gun reads left, 8700). The beam read just before VERTB differs by a few cycles
    (WinUAE 6's chipset raises it later).
- `peekaboo.drive.<n>.type` and `.enabled` (`PKC_CAP_DRIVE_TYPES`): on a running machine
  `changed_prefs.floppyslots[n].dfxtype`, which WinUAE takes at the next frame end
  (`DISK_vsync`); before the first run, `floppy<n>type=` and `nr_floppies=` lines.
- Plain `.uae` lines: on a running machine `cfgfile_parse_option` on `changed_prefs` and
  `set_config_changed()`, as WinUAE's settings window does (WinUAE takes what it can live at the
  next frame end); a key it doesn't take is logged once, by name. `PKC_APPLY_NEEDS_RESET` when
  the memory, the ROMs or the chipset changed (WinUAE builds those at a hard reset). Before the
  first run, lines after the host's.
- Any other `peekaboo.*` key is refused with `PKC_E_CONFIG`; a machine's line with no machine
  is `PKC_E_STATE`.

## The version string

`2.0.0-dev+winuae-<UAEMAJOR.UAEMINOR.UAESUBREV>-<commit>`, e.g.
`2.0.0-dev+winuae-6.1.0-8dd617c`: the fork's commit (seven hex digits, `-dirty` when a tracked
file differs from it), written to `peekaboo_version.h` by `peekaboo/version.cmake` at every
build (the header changes, and `api.cpp` recompiles, only when the text does).

## What the layer implements

| File | Calls |
| --- | --- |
| `api.cpp` | the table: lifecycle, configuration, run and stop, output, input. Input: keys as edges; the mouse (relative motion, taken whole, through `INPUTEVENT_MOUSE<n>_HORIZ/VERT` with no maximum) and the joysticks (`INPUTEVENT_JOY<n>_*`, the CD32 pad's buttons too) as held state, Amiga numbering, sent to WinUAE only when they change: a joystick axis event marks its port's mouse motion as held (`mouse_deltanoreset`), so an idle stick sent each frame would stall a mouse on the same port. Up / down go before left / right, as PuAE sends them. The analog stick (`PKC_INPUT_ANALOG` codes 0, 1) and the light pen (`PKC_INPUT_LIGHTPEN`, port 1) are held state too (night run part E, under `peekaboo.port.<n>.device` below). Everything is sent again after `configure` and `reset`. What each port holds comes from `peekaboo.port.<n>.device` (`apply_config`, below): before it, the stray CD32 button releases each resend made turned WinUAE's CD32 pad on in both ports, which floated the mouse's middle button line |
| `api.cpp`, `picture.cpp`, the picture | `get_frame` hands over the picture PuAE would (night run part D, Q5): `picture.cpp` is PuAE's crop and centring (`update_audiovideo`, `retro_update_av_info`, `update_video_center_*`, `update_vresolution`, with PuAE's names), fed once a frame, as the frame is shown, from WinUAE's per-frame totals (`plffirstline_total`, `plflastline_total`, `diwfirstword_total`, `diwlastword_total`: calibrated against PuAE, lines 4 apart and the DIW words 36 lores pixels, with `tests/native/picture_probe.s`) instead of PuAE's `unlockscr()`. The options are `peekaboo.picture.*` (`resolution`, `vresolution`, `crop`, `crop_mode`, `crop_delay`, `horizontal_pos`, `vertical_pos`: PuAE's values), at `configure` and live through `apply_config`; an auto resolution or line mode changes WinUAE's `gfx_resolution` / `gfx_vresolution` as PuAE changes its own, and the last picture is shown again while that settles (PuAE's `old_frame`). `api.cpp` cuts the picture from WinUAE's buffer (`get_custom_topedge` is its origin, less the row it takes off a laced frame for WinUAE's filters), black past the buffer, and reports it in PuAE's terms: `PkcFrame`'s `window_x`, `window_y`, `pixel_shres`, `line_rows` (ABI 0.7) and `PKC_SNAP_DISPLAY_GEOMETRY` (`full_w`/`full_h` PuAE's canvas, `crop_x`/`crop_y`, `visible_left_border`, `frame_y_adjust`); `PKC_EVENT_GEOMETRY` when the picture changes shape. An RTG screen is handed over whole. Left out: the productivity modes, a PAL machine's fake NTSC, `puae_video_aspect`, the statusbar, PuAE's game hacks, auto-lores and auto-superhires. Known differences, all at the blanking edges: an uncropped hires window's last two columns (WinUAE's buffer stops two hires pixels short of PuAE's border), line 25 when the picture is moved above line 26, and a laced frame's last row. `get_av_info` gives PuAE's canvas for the options (720x287 hires, 360 lores, 1440 super-hires, twice the lines doubled) and 720/574 (NTSC 720/484). Its `fps` is WinUAE's `vblank_hz` once the machine runs (it follows the LOF bit: a long PAL field 49.92 Hz, a short one 50.08), and before that the long field's rate from the configuration (`ntsc=`: 59.83 Hz), which is what the host paces the machine by: Kickstart runs on long fields, and the core's sound is made at their rate (883 frames a PAL field at 44.1 kHz). `get_frame` copies only what the caller's `PkcFrame::size` has room for. `redraw` (phase 2 group 3, `PKC_CAP_REDRAW`) shows WinUAE's buffer again with the last frame's window, after `draw_denise_line_queue_flush()` (a stop through the gdb seam skips `debug_1`'s): Denise draws each line as the beam passes, so at a stop inside a frame it is that frame down to the beam and the last one below |
| `media.cpp` | CD0 (`PKC_MEDIA_CD0`): `media_insert` / `eject` / `get` as PuAE's `adm_cd_*`, through `changed_prefs.cdslots[0]` and `set_config_changed()`; WinUAE's `blkdev_vsync` takes the old disc out at once and puts the new one in three seconds later, and `media_get` reports what the machine has (`currprefs`), with `PKC_MEDIA_ACTIVITY` from the CD LED. Before the first run `api.cpp` writes a `cdimage0=` line. `media_insert` / `eject` / `get` / `set_flags` on DF0-DF3 once the machine runs (`disk_insert`, `disk_eject`; a second insert of the same file with the same bytes only changes its protection, with other bytes it is a disk change (F27: the path and an FNV-1a hash of what each drive was given, recorded at the first stop and at each insert, eject and re-insert, forgotten at a restore); `PKC_MEDIA_REINSERT` takes the disk out and puts it back); `poll_events` (`PKC_EVENT_LED` for power, DF0-DF3 and the hard drive; `DRIVE_TRACK`, `DRIVE_MOTOR`, `DRIVE_WRITE`) and `PKC_SNAP_DRIVE`, from `gui_data` and the drives at each stop. Before the first run `api.cpp` writes `floppy<n>=` / `floppy<n>wp=` lines into the configuration instead (WinUAE reads it when the thread starts). The protection asked for is held at every frame end (`pkl_media_hold_protection`, four compares), because WinUAE's resets, the power-on one included, put each disk back unprotected: a `floppy<n>wp=` line alone is gone before the boot block is read |
| `services.cpp` | `identify_rom` and `extract_archive` (`PKC_CAP_IDENTIFY_ROM`, `PKC_CAP_EXTRACT_ARCHIVE`), any thread, machine or not, one at a time. `identify_rom` hashes the file with rommgr's `getromdatabydata` after `addkeyfile(<key dir>/rom.key)`, as PuAE's `adm_identify_rom` does: 1 KB to 4 MB or `PKC_E_IO`, `PKC_E_NOT_FOUND` when the database doesn't know it, the machine list joined with `/`. `extract_archive` takes a `.zip` or `.7z` (anything else is refused, as PuAE's export refuses it), lists it with zfile's archivers (`archive_directory_zip` / `_7z`) and writes each file below the folder, leaving a file that is already there. The archivers are on (`WINUAE_UNIX_WITH_ARCHIVES`, upstream's LZMA SDK 16.04 fetch); with them zfile also opens zipped, 7z, LhA, LZX and DMS disk images |
| `state.cpp`, `api.cpp` | `state_size` / `state_save` / `state_load` (`PKC_CAP_STATE`). A state is a header of ours (magic `PKWS`, version 5: the frame count, where it was taken, and what WinUAE's state leaves out but a restore would keep from the machine before it, or reset: `cia_hsync` and the RGA slots' `bltadd` (F50), and Paula's sampler phase, `audio.cpp`'s `next_sample_evtime` (F24), put back in `gdb_server_restore_complete()` before `custom_prepare()`), WinUAE's own savestate stream up to its first `END` (the configuration and log after it aren't read by a restore), and the samples Paula has put in the block not yet handed over (not in WinUAE's state, and the next samples follow them), zero-padded to `state_size`: the RAM the configuration fits plus 512 KB and Paula's buffer, fixed once the machine has started (1,769,472 bytes for an A500 with 512+512 KB). A load writes the stream to the image's `.uss`, sets `STATE_DORESTORE`, resets, and hands the machine over until `PEEKABOO_HOOK(state_restored)`; three frame ends without it and the load fails (`restore_state` refused the stream). `PKC_KNOB_STATE_CAPTURE` takes a state at each frame start (`PEEKABOO_HOOK(frame_start)`), served as `PKC_SNAP_FRAME_START_STATE` with `PKC_SNAP_FRAME_START`'s `seq`: the host's `save_state`, frame history and scenarios use it. On a cycle-exact CPU the frame start is mid-instruction, so the capture runs WinUAE's CPU tracer (`set_cpu_tracer`): the state carries the instruction (CPUT) and the restore replays it. Two loads of one state run on the same (F50), and on a cycle-exact 68000 or 68010 a load is the live run (core-api.md F24, the finishing run's part B4): the restore lands the beam two colour clocks behind the CPU and one behind the events (`custom_reset` presets the last line's hpos 0 and runs line 0's start again), so `peekaboo_hook_state_restored` moves the beam on one colour clock alone (`custom.cpp`'s `peekaboo_custom_beam_on`) and then runs one with the CPU held (`x_do_cycles(CYCLE_UNIT)`): a beam-racing boot block draws and sounds the run's 50 frames after a load. The 68020 and later are not measured and get no correction. A capture costs about 5 ms a frame (the save) plus the tracer. A save comes inside a bus cycle, where the CPU may be part-way through an exception, so it keeps the running CPU's `regs.sr` across WinUAE's save (F28: `save_cpu`'s `MakeSR()` set S in the SR an exception was about to push) |
| `rev.cpp`, `stops.cpp`, `api.cpp` | Reverse execution (`PKC_CAP_REVERSE`, phase 2 group 8, the third run's part B; core-api.md's "As built"): the position is 6.1's `regs.instruction_cnt` less the STOP spins (`cpu_stop`), widened to 64 bits at each frame end; `rev_get_icount` / `rev_set_icount`; `PKC_COND_ICOUNT` and `PKC_UNTIL_ICOUNT` on the per-instruction check while armed (before instruction N, as PuAE); the PC ring (`PKC_KNOB_REV_RING`, `cpu_insn`, 2^21 slots); quiet (`PKC_KNOB_REV_QUIET`: breakpoint nodes set aside, stopping watch nodes log-only, the conditions and chipset checks silent); the write log (`PKC_KNOB_REV_WLOG`, `PKC_STREAM_REV_WRITES`: a remote log-only memwatch node, PuAE's 24-byte records, 4096 kept). The two 68000 loops only: on a 68020 or later the calls and the stop are `PKC_E_UNSUPPORTED` |
| `inspect.cpp` | `read_memory` / `write_memory` on the CPU's space (RAM and ROM only, through the banks' `check` and `xlateaddr`: never a side effect; custom chips, CIAs and nothing answer `PKC_E_NOT_FOUND`; writes to RAM only), the other spaces through `debugger.cpp`; `PKC_SNAP_MEMORY_MAP`, built on the emulator thread at each stop |
| `api.cpp`, `media.cpp`, PCMCIA | phase 2 part E (Q8 #3): `PKC_MEDIA_PCMCIA` (`PKC_FEATURE_PCMCIA`), SRAM and ATA (CompactFlash) cards, through `gayle.cpp`'s accessor block. A card asked for before the first run goes in at its first frame end. Upstream fits a card from the configuration only (`pcmciasram` / `pcmciaide` boards with a mount item); the host's cards come and go at any time, as PuAE's do |
| `media.cpp`, IPF | phase 2 part E (Q8 #6): WITH_CAPS is on; `od-win32/caps/caps_win32.cpp` loads SPS's CAPSImg when the first IPF goes in (the plugin path, then Common Files\Software Preservation Society). `media_insert` reads a file's magic: an IPF the core can't read (no CAPSImg) is `PKC_E_UNSUPPORTED`, naming the library, before the first run and after; WinUAE alone would leave the drive empty and say so only in its log. `compat/win32/shlobj.h` gives `caps_win32.cpp` the one call it wants, `SHGetFolderPath` (the real header's COM and RPC headers clash with UAE's `byte` and `boolean` under MinGW); `shell32` is linked. The host names the library in `ADM_CAPSIMG_PATH` (`AmigaEmulator::SetCapsImgEnv`, as PuAE reads it); `pkl_caps_preload()` loads it before `caps_win32.cpp` searches, at `configure` and before an IPF goes in, so its search finds it already in the process |
| `events.cpp` | phase 2 part G: `PKC_STREAM_REG_WRITE` and `PKC_STREAM_IRQ`, PuAE's records (`adm_reg_write_event_t`, 20 bytes; `adm_irq_event_t`, 24) in its ring sizes (16384, 4096), from `custom.cpp`'s and `newcpu.cpp`'s hooks. Position rings as PuAE's 1590 reads them: each counts every record since its last `stream_clear`, a read takes the records past the cursor (the newest when the reader has room for fewer; the rest `lost`), and a cursor past the count, a clear since, reads from the start. Always recorded, as PuAE's are: the host reads them without switching them on. The cycle is PuAE's absolute colour clock (`get_cycles() / CYCLE_UNIT`), as `PKC_SNAP_FRAME_START` and `BEAM` give it. A load of a frame-start capture sets `PKC_SNAP_FRAME_START` to the capture's line 0 before it runs on to the stop (F31), so the host's first window after a seek starts at the frame's start and holds the run-on's records |
| `api.cpp`, the display and sound masks | phase 2 part F (group 5): `PKC_KNOB_BITPLANE_MASK`, `SPRITE_MASK` and `AUDIO_CHANNEL_MASK` are WinUAE's own `debug_bpl_mask`, `debug_sprite_mask` (a sprite's two bits; never the ECS superhires override above them) and `audio_channel_mask`, which its debugger's `vm` and `vs` commands set; any time, machine or not (the host sets them as it loads a core). No upstream change. Unlike PuAE's, a mask set while the machine stands still shows from the next frame: `redraw` shows the buffer again, and WinUAE's Denise keeps nothing to draw a frame twice from (F41). `PKC_KNOB_BPLCON1_SCROLL` (PuAE's 1020, from ENGINE9000): off, the bitplanes are drawn with no BPLCON1 scroll, through `drawing.cpp`'s and `custom.cpp`'s hooks; applied at the next frame end. `PALETTE_VIS` isn't on the fork (F43) |
| `hostio.cpp`, `api.cpp`, `media.cpp`, the ports | phase 2 part E (Q8 #5): `PKC_CAP_HOST_PORTS`. `apply_config` takes `peekaboo.serial.port` and `peekaboo.parallel.output` with or without a machine; each frame end (`pkl_hostio_frame_end`) opens the serial port asked for (`serial_close()`, `sername`, `serial_open()`, as PuAE's `adm_serial_service`), re-opens it on a machine that lost it, and polls TCP. `PKC_SNAP_HOSTIO` is PuAE's `adm_hostio_status` byte for byte (1368 bytes; its MIDI fields stay at their defaults: no `PKC_CAP_MIDI`). `PKC_STREAM_SERIAL_OUT` (bytes, drained, a 64 KB ring): `serial.cpp`'s hook and uaelib 86's KPrintF (`gdb_server_guest_output`, `stops.cpp`) |
| `clipboard.cpp`, `api.cpp`, the clipboard | phase 2 part E (Q8 #4): `PKC_KNOB_CLIPBOARD_SHARING` (`clipboard_sharing=true` and `boot_rom_uae=full` before the first run; `changed_prefs` after), `clipboard_put` / `get` (TEXT and IFF: `PKC_CAP_CLIPBOARD`, `PKC_CAP_CLIPBOARD_IFF`) and `PKC_SNAP_CLIPBOARD`, on WinUAE's `clipboard_transfer`. Kickstart 2.04 and later only: WinUAE's boot ROM starts the clipboard process after DOS, which 1.x has no phase for (F39) |
| `api.cpp`, the freezer | phase 2 part E (Q8 #1): `PKC_MEDIA_CARTRIDGE` (the slot is always there; its kind from `ar.cpp`'s accessor), `PKC_ACTION_FREEZE` through `action_replay_freeze()` (`PKC_E_STATE` with no cartridge, or with its monitor already running), `PKC_FEATURE_CARTRIDGE`. The host asks for the cartridge with `cart_internal=hrtmon` or `cart_file=<rom>` (its Action Replay 5, `assets/cartridges/action-replay-5.rom`, as PuAE's 1600) |
| `api.cpp`, frame starts | phase 2 group 3: `PEEKABOO_HOOK(frame_start)` (line 0, before the copper restarts) records line 0's colour clock every frame (`PKC_SNAP_FRAME_START`, PuAE's 0440; the capture's `seq` names a capture alone) and the custom registers as last written, DMACON, INTENA, INTREQ and ADKCON as they stand, at this frame start and the one before (`PKC_SNAP_FRAME_START_CUSTOM`, PuAE's 1410, from `custom_storage`) |
| `stops.cpp`, `debugger.cpp`, the PC at a frame end | `set_register(PC)` while parked at a frame end (mid-instruction, cycle-exact) is written again at the next instruction boundary, in `gdb_target_check_stop()`, with its prefetch: the rest of the instruction in flight would otherwise move it on and refill the prefetch from the old stream (F40; phase 2 part E) |
| `stops.cpp` | phase 2 group 2, WinUAE's debugger run by the API. `debug()` stops through the remote debugger's seam: `gdb_server_connected()` is true, so it calls `gdb_target_stopped()` and `gdb_server_stop()`, which parks the emulator thread inside `debug()` (`PKC_STOP_DEBUGGER`, or `PKC_STOP_CONDITION` for the API's own kinds) until the next run, when the instruction it stopped at runs (`PKC_CAP_STEP_OVER` is how it is anyway). `gdb_target_check_stop()`, which `debug()` calls before each instruction while it checks, holds the per-instruction stops (INSTRUCTIONS, BOOTBLOCK as PuAE's 0580, a PC node with a memory compare, PuAE's console commands `fx` and `fu`) and records the CPU trace (`PKC_STREAM_CPU_TRACE`: index 0 the newest 50000, 1 the last whole frame, PuAE's records); `gdb_target_exception()` is every exception's way in (EXCEPTION stops before the handler's first instruction); BEAM is WinUAE's own `fs v h`. PC and MEMORY conditions are WinUAE's breakpoint nodes and watch slots (`bpnodes`, `mwnodes`), written and read directly (F19): nodes from the top, slots from the bottom, the 21st refused, console-made ones listed `PKC_COND_FOREIGN`; a hit count passes that many hits as PuAE's does (a node's `cnt` is one more). A register condition is a chained node; a memory one (`M<addr>.<size>`, PuAE's 1550, which 6.1's nodes can't compare) is a chained node that never holds, and `gdb_target_check_stop()` makes the compare. API watches are `MW_REMOTE_LOG`, so `gdb_target_watch_hit()` sees each access: a `PKC_COND_LOG` watch's hits go to `PKC_STREAM_MEMWATCH`. `PKC_KNOB_WATCH_EXT` (the third run's part C, PuAE's 1440) is judged there too, for a slot a `stop_add` made: an access that doesn't meet its value, old value, width or address mask sets the stopping node's `nobreak` for that access, before WinUAE reads it (`if (m->nobreak) continue;`), or skips a log watch's record; making the slot again, removing it or a new machine clears it. `PKC_SNAP_STOP_HIT`, `PKC_ACTION_CANCEL_TRACE`. Every run re-arms the checks as its park returns (and at a frame end), so a console trace (`t`, `z`, `fi`, `f <lo> <hi>`) set while the machine stood still runs from the next run. Before the first run there is no machine (PuAE's exists from load): those console commands wait for the first frame end, every other one answers `PKC_E_STATE` (F36) |
| `debugger.cpp` | phase 2 group 1, the machine as a debugger sees it, each record PuAE's `adm_*` export's field for field: `PKC_SNAP_CPU`, `CPU_EXT` (PuAE's 1380: the 68020+ control registers, the FPU, a 68030's MMU or its PMOVE shadows), `CIA` (index 0 = A, 1 = B), `CUSTOM` (WinUAE's write shadow, `custom_storage`), `BEAM` and `MACHINE`; `read_memory` on `PKC_SPACE_CUSTOM` (whole words; `PKC_READ_PEEK` through `peekaboo_custom_peek`, otherwise the bank's read with its side effects) and `write_memory` on the custom and CIA spaces; `set_register` (the CPU's registers, `PC` with a prefetch refill, `SR`, the stack pointers; a custom register through the bank's write); `disassemble` (`m68k_disasm_2`, with WinUAE 6.1's text); `assemble` (`m68k_asm`, F18); `debug_command` (WinUAE's console, `debug_parser`, its own words: Q6) |
| `disklog.cpp`, `stops.cpp`, the disk stop | the finishing run's part C1: `PKC_COND_DISK`, PuAE's `adm_set_disk_break`, armed until removed (not one-shot). `event` the access (0 any, 1 read, 2 write), `vpos` the cylinder, `hpos` the side, `value` the sector (each `0xFFFFFFFF` any), `addr`..`end` the DMA window (`end` 0 any). With no sector it stops as a transfer starts (`PEEKABOO_HOOK(disk_dma_start)`, the record without its bytes); with one, as a transfer ends whose bytes hold that sector's header: two `$4489` syncs and the info long, looked for at any of the 16 bit shifts, since a read without WORDSYNC (Kickstart 1.3's trackdisk) starts wherever the head is (core-api.md F57; PuAE's looks at shift 0 only). The hit raises `debug_remote_interrupt()`; `gdb_target_check_stop()` takes it into `PKC_SNAP_STOP_HIT`'s `disk_event`. A replay of history doesn't stop. A read the DMA slots carry ends inside its last word's slot (`DSKDATR`), before DSKPT moves past that word and before it is stored: its record is the whole transfer, `dskpt_end` and the payload included, the word put in by `PEEKABOO_HOOK(disk_dma_word)` (F58) |
| `api.cpp`, `rtg.cpp`, the natmem reservation | the finishing run's part B2 (core-api.md F53): `emulator_thread_main` calls `od-generic/mman.cpp`'s `preinit_shm()` before `real_main()`, as WinUAE's own `main()` does, and frees the reservation after it. Without it `max_z3fastmem` stayed 0 and `fixup_prefs()` cut every Zorro III board (the RTG board, Zorro III Fast RAM) to nothing. Every machine's memory now sits in the reservation (the native gate and the speed A/B on every model unchanged). `PKC_SNAP_RTG` (`rtg.cpp`): PuAE's `adm_get_rtg_state`, the board's size and, while the RTG screen is on (`adisplays[].picasso_on`), its mode from `picasso96_state` |
