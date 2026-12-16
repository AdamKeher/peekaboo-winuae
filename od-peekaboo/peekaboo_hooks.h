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

#ifdef __cplusplus
/* The frame has been drawn and shown; Denise hasn't started on the next one. (custom.cpp,
 * vsync_display_render) */
void peekaboo_hook_frame_end(void);
/* Line 0 has begun: where WinUAE takes its own savestates, and where a restore lands. (custom.cpp,
 * vsync_do) */
void peekaboo_hook_frame_start(void);
/* A savestate has been restored and the CPU hasn't started on it. (newcpu.cpp, m68k_go) */
void peekaboo_hook_state_restored(void);
#endif

#define PEEKABOO_HOOK(name, ...) peekaboo_hook_##name(__VA_ARGS__)

#endif /* PEEKABOO_HOOKS_H */
