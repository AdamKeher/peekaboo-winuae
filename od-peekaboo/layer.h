/*
 * layer.h - what od-peekaboo's backends (video, sound, logging, support) and its API (api.cpp)
 * share. Internal to the core library.
 */
#ifndef OD_PEEKABOO_LAYER_H
#define OD_PEEKABOO_LAYER_H

#include <stddef.h>
#include <stdint.h>

#include "peekaboo_core.h"

struct unix_video_frame;

/* To the host's log sink. Any thread. */
void pkl_log(int level, const char* text, size_t len);
/* The same, formatted, at PKC_LOG_* `level`. */
void pkl_logf(int level, const char* format, ...);

/* api.cpp: sets last_error() and returns `status`. */
PkcStatus pkl_fail(PkcStatus status, const char* text);

/* video.cpp: a frame was shown (emulator thread). The layer copies it for get_frame(). */
void pkl_frame_present(const struct unix_video_frame* frame);

/* sound.cpp: interleaved int16 samples for the host (emulator thread). */
void pkl_audio_write(const int16_t* samples, size_t frames, int channels);
int pkl_audio_rate(void);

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

/* media.cpp: floppies with a machine (the host owns it), the drives' state and lamps. The
 * refresh runs on the emulator thread at each stop. */
void pkl_drive_refresh(void);
void pkl_drive_clear(void);
size_t pkl_poll_events(PkcEvent* out, size_t cap);
PkcStatus pkl_drive_snapshot(uint32_t index, void* rec, size_t cap, size_t* needed);
PkcStatus pkl_media_insert(int drive, const char* path, uint32_t flags);
PkcStatus pkl_media_eject(int drive);
PkcStatus pkl_media_get(int drive, PkcMediaInfo* info);
PkcStatus pkl_media_set_flags(int drive, uint32_t flags);
/* The protection asked for (-1 none, 0 off, 1 on), held at each frame end: WinUAE's resets put
 * every disk back unprotected. Any thread; the hold runs on the emulator thread. */
void pkl_media_want_protection(int drive, int wanted);
void pkl_media_hold_protection(void);

#endif /* OD_PEEKABOO_LAYER_H */
