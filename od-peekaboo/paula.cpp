/*
 * paula.cpp - Paula's channels for the host (PuAE's 0180/0190), the second run's group 7 stretch:
 * PKC_STREAM_AUDIO, each sample a channel takes (index = the channel; a ring of 2,048 each, read
 * like the frame rings), and PKC_SNAP_AUDIO_FILTER, the LED filter and the filter model.
 *
 * The samples come from audio.cpp's newsample() through an inline flag-tested hook, so with the
 * stream off it costs one test a sample. A record is the sample before the channel mask, the
 * volume and period in effect, whether the mask lets the channel be heard and whether its DMA is
 * on, and the beam (pkl_beam_line, F45) and colour clock.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
// clang-format on

#include "layer.h"
#include "peekaboo_core.h"
#include "peekaboo_hooks.h"

#include <algorithm>
#include <cstring>

extern int audio_channel_mask;         // audio.cpp: bit n, channel n heard
int peekaboo_audio_filter_state(void); // audio.cpp's Peekaboo block

namespace {

constexpr int kChannels = 4;
constexpr uint64_t kSamples = 2048; // PuAE's ring a channel
static_assert(sizeof(PkcAudioRecord) == 16, "PuAE's adm_audio_sample_t");

PkcAudioRecord g_ring[kChannels][kSamples];
uint64_t g_count[kChannels] = {};
uint32_t g_generation = 0;

} // namespace

int peekaboo_audio_trace_on = 0;

// audio.cpp's newsample(): channel nr takes a sample.
void peekaboo_audio_sample(int nr, int sample, int vol, int per, int dmaon)
{
    if (nr < 0 || nr >= kChannels) {
        return;
    }
    PkcAudioRecord& r = g_ring[nr][g_count[nr] % kSamples];
    r.sample = int16_t(sample);
    r.volume = uint8_t(std::clamp(vol, 0, 255));
    r.flags = uint8_t(((audio_channel_mask >> nr) & 1) | (dmaon ? 2 : 0));
    r.period = uint16_t(std::clamp(per, 0, 65535));
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.cycle = uint32_t(get_cycles() / CYCLE_UNIT);
    g_count[nr]++;
}

// Off empties the rings, so a window opened again never shows samples from before a reset.
void pkl_audio_trace_enable(bool on)
{
    if (!on) {
        for (int i = 0; i < kChannels; i++) {
            g_count[i] = 0;
        }
        g_generation++;
    }
    peekaboo_audio_trace_on = on ? 1 : 0;
}

// The channel's newest records past the cursor (a frame ring: the host reads from 0).
PkcStatus pkl_audio_trace_read(uint32_t channel, uint64_t* cursor, void* records, size_t cap,
                               PkcStreamInfo* info)
{
    if (channel >= uint32_t(kChannels)) {
        return pkl_fail(PKC_E_ARGUMENT, "stream_read: a channel is 0-3");
    }
    const uint64_t count = g_count[channel];
    const uint64_t first = count > kSamples ? count - kSamples : 0;
    uint64_t since = *cursor > count ? 0 : *cursor;
    uint64_t lost = since < first ? first - since : 0;
    since = std::max(since, first);
    uint64_t n = count - since;
    if (n > cap) {
        lost += n - cap;
        since = count - cap;
        n = cap;
    }
    PkcAudioRecord* out = static_cast<PkcAudioRecord*>(records);
    for (uint64_t i = 0; i < n; i++) {
        out[i] = g_ring[channel][(since + i) % kSamples];
    }
    *cursor = count;
    if (info) {
        info->record_size = sizeof(PkcAudioRecord);
        info->count = uint32_t(n);
        info->flags = lost ? PKC_STREAM_OVERFLOW : 0u;
        info->first = first;
        info->next = count;
        info->lost = lost;
        info->generation = g_generation;
        info->extra = 0;
    }
    return PKC_OK;
}

void pkl_audio_trace_clear(void)
{
    for (int i = 0; i < kChannels; i++) {
        g_count[i] = 0;
    }
    g_generation++;
}

// PKC_SNAP_AUDIO_FILTER: bit 0 of audio.cpp's state the LED filter, the rest the model.
PkcStatus pkl_audio_filter(void* rec, size_t cap, size_t* needed)
{
    const int raw = peekaboo_audio_filter_state();
    PkcAudioFilter f{};
    f.size = sizeof(PkcAudioFilter);
    f.led_filter_on = uint32_t(raw & 1);
    f.model = uint32_t(raw >> 1);
    if (needed) {
        *needed = sizeof(f);
    }
    if (!rec || cap < sizeof(f)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, &f, sizeof(f));
    return PKC_OK;
}
