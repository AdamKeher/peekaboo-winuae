/*
 * layer.h - what od-peekaboo's backends (video, sound, logging, support) and its API (api.cpp)
 * share. Internal to the core library.
 */
#ifndef OD_PEEKABOO_LAYER_H
#define OD_PEEKABOO_LAYER_H

#include <stddef.h>
#include <stdint.h>

struct unix_video_frame;

/* To the host's log sink. Any thread. */
void pkl_log(int level, const char* text, size_t len);

/* video.cpp: a frame was shown (emulator thread). The layer copies it for get_frame(). */
void pkl_frame_present(const struct unix_video_frame* frame);

/* sound.cpp: interleaved int16 samples for the host (emulator thread). */
void pkl_audio_write(const int16_t* samples, size_t frames, int channels);
int pkl_audio_rate(void);

/* support.cpp: the host has asked the machine to go away. */
bool pkl_quit_requested(void);

#endif /* OD_PEEKABOO_LAYER_H */
