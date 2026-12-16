/*
 * sound.cpp - the sound backend for a core with no audio device.
 *
 * Replaces od-unix/sound.cpp (whose output is SDL3). Paula's buffer is set up the way od-unix
 * does it; finish_sound_buffer() hands each full buffer to the layer, where PkcApi::read_audio()
 * collects it. Differences from od-unix, all because the host, not an audio device, consumes
 * the samples:
 *  - samples are kept in turbo mode (the core always runs in turbo; the host paces);
 *  - no rate adjustment from buffer fill (sound_setadjust stays 0), so samples follow emulated
 *    time exactly and a run is deterministic;
 *  - no gain: volume and mute are the host's.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "audio.h"
#include "gui.h"
#include "custom.h"
#include "events.h"
#include "sounddep/sound.h"
#include "gensound.h"
#include "sound_unix.h"
#include "od-generic/sound_common.h"
#ifdef DRIVESOUND
#include "driveclick.h"
#endif

#include "layer.h"

#include <string.h>

#define PEEKABOO_SOUND_MAX_BUFFER_BYTES (65536 * 2 + 1024)
#define PEEKABOO_SOUND_MIN_FRAMES 128

int active_sound_stereo;
uae_u16 paula_sndbuffer[PEEKABOO_SOUND_MAX_BUFFER_BYTES / sizeof(uae_u16)];
uae_u16* paula_sndbufpt = paula_sndbuffer;
int paula_sndbufsize = DEFAULT_SOUND_MAXB;

static int have_sound;
static int sound_muted;

static void clearbuffer(void)
{
    sound_setadjust(0);
    memset(paula_sndbuffer, 0, sizeof paula_sndbuffer);
    paula_sndbufpt = paula_sndbuffer;
}

static int get_sound_channels(void)
{
    int channels = get_audio_nativechannels(active_sound_stereo);
    return channels < 1 ? 2 : channels;
}

/* Small buffers: they are handed over as they fill, and a run ends on a frame, so a big one
 * would hold back up to a frame of samples. */
static int get_sound_buffer_frames(int channels)
{
    int frames = 256;
    while (frames * channels * (int)sizeof(uae_s16) > PEEKABOO_SOUND_MAX_BUFFER_BYTES) {
        frames >>= 1;
    }
    return frames < PEEKABOO_SOUND_MIN_FRAMES ? PEEKABOO_SOUND_MIN_FRAMES : frames;
}

int setup_sound(void)
{
    sound_available = 1;
    return 1;
}

void update_sound(float clk)
{
    if (!have_sound) {
        return;
    }
    host_sound_update_clock(clk, pkl_audio_rate(), 1.0f);
}

int init_sound(void)
{
    gui_data.sndbuf = 0;
    gui_data.sndbuf_status = 3;
    gui_data.sndbuf_avail = false;
    if (!sound_available || currprefs.produce_sound <= 1) {
        return 0;
    }
    if (have_sound) {
        return 1;
    }
    const int channels = get_sound_channels();
    currprefs.sound_freq = changed_prefs.sound_freq = pkl_audio_rate();
    paula_sndbufsize = get_sound_buffer_frames(channels) * channels * (int)sizeof(uae_s16);
    paula_sndbufpt = paula_sndbuffer;
    if (get_audio_amigachannels(active_sound_stereo) == 4) {
        sample_handler = sample16ss_handler;
    } else {
        sample_handler = get_audio_ismono(active_sound_stereo) ? sample16_handler : sample16s_handler;
    }
    clearbuffer();
    gui_data.sndbuf_avail = true;
    have_sound = 1;
#ifdef DRIVESOUND
    driveclick_init();
#endif
    write_log(_T("Peekaboo: audio %d Hz, %d channels, %d byte buffer\n"), currprefs.sound_freq,
        channels, paula_sndbufsize);
    return 1;
}

void close_sound(void)
{
    gui_data.sndbuf = 0;
    gui_data.sndbuf_status = 3;
    gui_data.sndbuf_avail = false;
    if (!have_sound) {
        return;
    }
    have_sound = 0;
#ifdef DRIVESOUND
    driveclick_reset();
#endif
    clearbuffer();
}

void finish_sound_buffer(void)
{
    const int bytes = (int)((uae_u8*)paula_sndbufpt - (uae_u8*)paula_sndbuffer);
    paula_sndbufpt = paula_sndbuffer;
    const int channels = get_audio_nativechannels(active_sound_stereo);
    if (bytes <= 0 || channels <= 0 || sound_muted) {
        return;
    }
    const int prepared = host_sound_prepare((uae_s16*)paula_sndbuffer, bytes, channels,
        currprefs.sound_stereo_swap_paula, false);
    if (prepared <= 0) {
        return;
    }
    pkl_audio_write((const int16_t*)paula_sndbuffer,
        (size_t)prepared / (sizeof(uae_s16) * (size_t)channels), channels);
}

// The block Paula is filling isn't in WinUAE's savestate (it is the host side's, here ours): a
// state carries it, so that the samples after a load are the ones after the save.
size_t pkl_sound_pending(void* out, size_t cap)
{
    const size_t bytes = (size_t)((uae_u8*)paula_sndbufpt - (uae_u8*)paula_sndbuffer);
    if (!out) {
        return bytes;
    }
    const size_t n = bytes < cap ? bytes : cap;
    memcpy(out, paula_sndbuffer, n);
    return n;
}

void pkl_sound_set_pending(const void* data, size_t bytes)
{
    if (bytes > sizeof paula_sndbuffer) {
        bytes = sizeof paula_sndbuffer;
    }
    bytes &= ~(size_t)1;
    if (bytes) {
        memcpy(paula_sndbuffer, data, bytes);
    }
    paula_sndbufpt = paula_sndbuffer + bytes / sizeof(uae_u16);
}

size_t pkl_sound_pending_max(void)
{
    return sizeof paula_sndbuffer;
}

void restart_sound_buffer(void)
{
    clearbuffer();
}

void pause_sound_buffer(void)
{
    reset_sound();
}

void resume_sound(void)
{
}

void pause_sound(void)
{
}

void reset_sound(void)
{
    clearbuffer();
}

bool sound_paused(void)
{
    return !have_sound;
}

int enumerate_sound_devices(void)
{
    return 0;
}

int unix_sound_device_count(void)
{
    return 0;
}

const TCHAR* unix_sound_device_name(int)
{
    return _T("");
}

const TCHAR* unix_sound_device_config_name(int)
{
    return _T("");
}

int unix_sound_device_index_from_config_name(const TCHAR*)
{
    return -1;
}

void sound_mute(int newmute)
{
    sound_muted = newmute < 0 ? !sound_muted : newmute != 0;
}

void sound_volume(int)
{
}

void set_volume(int, int mute)
{
    sound_muted = mute != 0;
}

void master_sound_volume(int dir)
{
    if (dir == 0) {
        sound_mute(-1);
    }
}
