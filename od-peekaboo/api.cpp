/*
 * api.cpp - PkcApi (peekaboo_core.h) on top of WinUAE.
 *
 * Threads. WinUAE runs as it always does: real_main() on a thread of its own, with m68k_go()
 * never returning until the machine quits. The host's thread and the emulator thread hand the
 * machine to each other; exactly one of them owns it at a time.
 *  - run() gives the machine to the emulator thread and waits.
 *  - At each stop point the emulator thread checks the run's `until`. When it is reached it gives
 *    the machine back and waits for the next run(). The stop points so far: the end of every
 *    frame (PEEKABOO_HOOK(frame_end) in custom.cpp).
 *  - The emulator thread is first started by the first run(), so no emulated time passes before
 *    it, and configure() only stores the configuration.
 *
 * Time. The configuration gets warp=true appended: WinUAE then never waits for real time, and
 * the host paces the machine by when it calls run(). Warp's frame skipping is undone at each
 * frame end.
 *
 * Phase 0 subset: configure, run (FRAME_END, FRAMES), request_stop, get_frame, read_audio,
 * push_input (keys), shutdown. The rest returns PKC_E_UNSUPPORTED.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "uae.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "inputdevice.h"
#include "fsdb.h"
#include "registry.h"
#include "video.h"


#include "peekaboo_core.h"

#include "layer.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef PEEKABOO_CORE_VERSION
#define PEEKABOO_CORE_VERSION "2.0.0-dev"
#endif
#ifndef PEEKABOO_WINUAE_VERSION
#define PEEKABOO_WINUAE_VERSION "unknown"
#endif

namespace {

PkcHost g_host{};
std::string g_system_dir;
std::string g_save_dir;
thread_local std::string t_error;

PkcStatus fail(PkcStatus status, const std::string& text)
{
    t_error = text;
    return status;
}

// ---- The machine and who owns it ----------------------------------------------------------------

enum class Owner { Host, Emulator };

std::mutex g_mutex;
std::condition_variable g_cv;
Owner g_owner = Owner::Host;   // guarded by g_mutex
bool g_configured = false;     // host thread only
bool g_started = false;        // host thread only
bool g_exited = false;         // guarded by g_mutex
std::thread g_thread;
std::atomic<bool> g_quit{false};
std::atomic<bool> g_stop_requested{false};

std::string g_config_path;
std::vector<std::string> g_args;

// The run in progress. Written by the host before it hands the machine over, read by the
// emulator thread while it owns the machine.
uint32_t g_until = 0;
uint64_t g_target_frame = 0;
uint64_t g_frames = 0;   // frame ends since the machine was built (emulator thread)
PkcStop g_stop{};

// ---- Output -------------------------------------------------------------------------------------

std::vector<uint8_t> g_pixels;   // written by the emulator thread, read while the host owns
PkcFrame g_frame{};

std::mutex g_audio_mutex;
std::deque<int16_t> g_audio;     // interleaved stereo
constexpr size_t kAudioLimitFrames = 48000 * 4;
int g_audio_rate = 44100;

// ---- Input --------------------------------------------------------------------------------------

std::mutex g_input_mutex;
std::vector<PkcInput> g_input;

void apply_input(void)
{
    std::vector<PkcInput> events;
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        events.swap(g_input);
    }
    for (const PkcInput& ev : events) {
        if (ev.kind == PKC_INPUT_KEY) {
            inputdevice_do_keyboard(int(ev.code), ev.value ? 1 : 0);
        }
    }
}

// ---- The emulator thread ------------------------------------------------------------------------

void emulator_thread_main(void)
{
    std::vector<char*> argv;
    for (std::string& arg : g_args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    real_main(int(argv.size() - 1), argv.data());

    std::lock_guard<std::mutex> lock(g_mutex);
    g_exited = true;
    g_stop.reason = PKC_STOP_QUIT;
    g_owner = Owner::Host;
    g_cv.notify_all();
}

// Give the machine back to the host and wait until it is handed over again. Emulator thread.
void park(uint32_t reason)
{
    g_stop.size = sizeof(PkcStop);
    g_stop.reason = reason;
    g_stop.condition = 0;
    g_stop.frame = g_frames;
    g_stop.vpos = uint32_t(vpos);
    g_stop.hpos = current_hpos();
    g_stop.pc = m68k_getpc();
    g_stop.cycle = uint64_t(get_cycles() / CYCLE_UNIT);
    g_stop.icount = 0;

    std::unique_lock<std::mutex> lock(g_mutex);
    g_owner = Owner::Host;
    g_cv.notify_all();
    g_cv.wait(lock, [] { return g_owner == Owner::Emulator; });
    lock.unlock();

    if (!g_quit.load()) {
        apply_input();
    }
}

void ensure_dir(const std::string& dir)
{
    if (!dir.empty()) {
        my_mkdir(dir.c_str());
    }
}

std::string join(const std::string& dir, const char* name)
{
    if (dir.empty()) {
        return name;
    }
    const char last = dir.back();
    return (last == '/' || last == '\\') ? dir + name : dir + "/" + name;
}

bool write_text(const std::string& path, const std::string& text)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        return false;
    }
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    return fclose(f) == 0 && ok;
}

// ---- The table ----------------------------------------------------------------------------------

const char* api_last_error(void)
{
    return t_error.c_str();
}

PkcStatus api_configure(const char* uae_text)
{
    if (!uae_text) {
        return fail(PKC_E_ARGUMENT, "configure: no configuration");
    }
    if (g_started) {
        return fail(PKC_E_STATE, "configure: a machine already exists; shut down and reload the "
                                 "library to build another");
    }
    ensure_dir(g_save_dir);

    // WinUAE's host settings (winuae.ini) live in the host's directory, never the user's own
    // WinUAE settings. The paths in it are where WinUAE looks for and writes files.
    const std::string ini = join(g_save_dir, "peekaboo_core.ini");
    std::string ini_text = "[WinUAE]\n";
    ini_text += "ConfigurationPath=" + g_save_dir + "\n";
    ini_text += "NVRAMPath=" + g_save_dir + "\n";
    ini_text += "SaveimagePath=" + g_save_dir + "\n";
    ini_text += "StatefilePath=" + g_save_dir + "\n";
    ini_text += "ScreenshotPath=" + g_save_dir + "\n";
    ini_text += "RipperPath=" + g_save_dir + "\n";
    ini_text += "VideoPath=" + g_save_dir + "\n";
    ini_text += "KickstartPath=" + g_system_dir + "\n";
    ini_text += "DataPath=" + g_system_dir + "\n";
    if (!write_text(ini, ini_text)) {
        return fail(PKC_E_IO, "configure: can't write " + ini);
    }
    registry_set_ini_path(ini.c_str());

    // Defaults go before the host's text, so the host's own lines win; what the core needs goes
    // after it.
    std::string text;
    text += "; Peekaboo's core: defaults\n";
    // WinUAE seeds its random numbers from the clock when rndseed is 0, and uses them for the
    // power-up delay before the CPU starts, disk timing and power-up memory. A fixed seed makes
    // a cold boot the same every time.
    text += "rndseed=1\n";
    text += uae_text;
    if (!text.empty() && text.back() != '\n') {
        text += '\n';
    }
    text += "; Peekaboo's core: the host paces the machine\n";
    text += "warp=true\n";
    g_config_path = join(g_save_dir, "peekaboo_core.uae");
    if (!write_text(g_config_path, text)) {
        return fail(PKC_E_IO, "configure: can't write " + g_config_path);
    }
    g_args = {"peekaboo_core", "-f", g_config_path};
    // Diagnostics: WinUAE's own command-line switches (e.g. -nomt, -log), space-separated.
    if (const char* extra = getenv("PKC_CORE_ARGS")) {
        std::string arg;
        for (const char* p = extra;; p++) {
            if (*p == ' ' || *p == 0) {
                if (!arg.empty()) {
                    g_args.push_back(arg);
                    arg.clear();
                }
                if (*p == 0) {
                    break;
                }
            } else {
                arg += *p;
            }
        }
    }
    g_configured = true;
    return PKC_OK;
}

PkcStatus api_run(const PkcRunRequest* request, PkcStop* stop)
{
    if (!request || !stop) {
        return fail(PKC_E_ARGUMENT, "run: no request or stop");
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "run: not configured");
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_exited) {
            return fail(PKC_E_STATE, "run: the machine has quit");
        }
    }
    switch (request->until) {
    case PKC_UNTIL_FRAME_END:
        g_target_frame = g_frames + 1;
        break;
    case PKC_UNTIL_FRAMES:
        if (request->count == 0) {
            return fail(PKC_E_ARGUMENT, "run: FRAMES needs a count");
        }
        g_target_frame = g_frames + request->count;
        break;
    case PKC_UNTIL_STOP_ONLY:
        g_target_frame = UINT64_MAX;
        break;
    default:
        return fail(PKC_E_UNSUPPORTED, "run: this `until` isn't implemented yet");
    }
    g_until = request->until;

    std::unique_lock<std::mutex> lock(g_mutex);
    g_owner = Owner::Emulator;
    if (!g_started) {
        g_started = true;
        g_thread = std::thread(emulator_thread_main);
    } else {
        g_cv.notify_all();
    }
    g_cv.wait(lock, [] { return g_owner == Owner::Host; });
    *stop = g_stop;
    return PKC_OK;
}

PkcStatus api_request_stop(void)
{
    g_stop_requested.store(true);
    return PKC_OK;
}

PkcStatus api_reset(uint32_t kind)
{
    if (!g_started) {
        return fail(PKC_E_STATE, "reset: no machine");
    }
    switch (kind) {
    case PKC_RESET_HARD:
        uae_reset(1, 0);
        return PKC_OK;
    case PKC_RESET_SOFT:
        uae_reset(0, 0);
        return PKC_OK;
    case PKC_RESET_KEYBOARD:
        uae_reset(0, 1);
        return PKC_OK;
    default:
        return fail(PKC_E_ARGUMENT, "reset: unknown kind");
    }
}

PkcStatus api_shutdown(void)
{
    if (g_started) {
        g_quit.store(true);
        std::unique_lock<std::mutex> lock(g_mutex);
        // Hand the machine over until it has quit; each frame end on the way hands it back.
        while (!g_exited) {
            g_owner = Owner::Emulator;
            g_cv.notify_all();
            g_cv.wait(lock, [] { return g_owner == Owner::Host; });
        }
        lock.unlock();
        if (g_thread.joinable()) {
            g_thread.join();
        }
    }
    g_configured = false;
    return PKC_OK;
}

PkcStatus api_get_frame(PkcFrame* frame)
{
    if (!frame) {
        return fail(PKC_E_ARGUMENT, "get_frame: no frame");
    }
    if (g_pixels.empty()) {
        return fail(PKC_E_STATE, "get_frame: no frame shown yet");
    }
    *frame = g_frame;
    frame->size = sizeof(PkcFrame);
    frame->pixels = g_pixels.data();
    return PKC_OK;
}

size_t api_read_audio(int16_t* buffer, size_t max_frames)
{
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    const size_t frames = std::min(max_frames, g_audio.size() / 2);
    if (buffer) {
        std::copy(g_audio.begin(), g_audio.begin() + ptrdiff_t(frames * 2), buffer);
    }
    g_audio.erase(g_audio.begin(), g_audio.begin() + ptrdiff_t(frames * 2));
    return frames;
}

PkcStatus api_push_input(const PkcInput* events, size_t count)
{
    if (!events && count) {
        return fail(PKC_E_ARGUMENT, "push_input: no events");
    }
    std::lock_guard<std::mutex> lock(g_input_mutex);
    for (size_t i = 0; i < count; i++) {
        if (events[i].kind != PKC_INPUT_KEY) {
            return fail(PKC_E_UNSUPPORTED, "push_input: only keys so far");
        }
        g_input.push_back(events[i]);
    }
    return PKC_OK;
}

size_t api_state_size(void)
{
    return 0;
}

PkcStatus api_state_save(void*, size_t)
{
    return fail(PKC_E_UNSUPPORTED, "state_save: not in phase 0");
}

PkcStatus api_state_load(const void*, size_t)
{
    return fail(PKC_E_UNSUPPORTED, "state_load: not in phase 0");
}

// od-unix splits paths on '/', and Windows takes '/' everywhere.
std::string generic_path(const char* path)
{
    std::string out = path ? path : "";
#ifdef _WIN32
    for (char& c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
#endif
    return out;
}

const PkcApi g_api = {
    sizeof(PkcApi),
    PKC_ABI_MAJOR,
    PKC_ABI_MINOR,
    PEEKABOO_CORE_VERSION "+winuae-" PEEKABOO_WINUAE_VERSION,
    api_last_error,
    api_configure,
    api_reset,
    api_shutdown,
    api_run,
    api_request_stop,
    api_get_frame,
    api_read_audio,
    api_push_input,
    api_state_size,
    api_state_save,
    api_state_load,
};

} // namespace

// ---- Called by od-peekaboo and the hooks --------------------------------------------------------

void pkl_log(int level, const char* text, size_t len)
{
    if (g_host.log) {
        g_host.log(g_host.user, uint32_t(level), text, len);
    }
}

void pkl_frame_present(const struct unix_video_frame* frame)
{
    if (!frame || !frame->pixels || frame->width <= 0 || frame->height <= 0 || frame->pixbytes != 4) {
        return;
    }
    const size_t row = size_t(frame->width) * 4;
    g_pixels.resize(row * size_t(frame->height));
    for (int y = 0; y < frame->height; y++) {
        memcpy(g_pixels.data() + size_t(y) * row, frame->pixels + size_t(y) * size_t(frame->rowbytes), row);
    }
    g_frame.width = uint32_t(frame->width);
    g_frame.height = uint32_t(frame->height);
    g_frame.pitch = uint32_t(row);
    g_frame.format = PKC_PIXEL_XRGB8888;
    g_frame.flags = 0;
    g_frame.frame = g_frames + 1;   // the frame that is ending
    g_frame.refresh_hz = float(vblank_hz);
}

void pkl_audio_write(const int16_t* samples, size_t frames, int channels)
{
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    for (size_t i = 0; i < frames; i++) {
        const int16_t left = samples[i * size_t(channels)];
        const int16_t right = channels > 1 ? samples[i * size_t(channels) + 1] : left;
        g_audio.push_back(left);
        g_audio.push_back(right);
    }
    while (g_audio.size() > kAudioLimitFrames * 2) {
        g_audio.pop_front();
        g_audio.pop_front();
    }
}

int pkl_audio_rate(void)
{
    return g_audio_rate;
}

bool pkl_quit_requested(void)
{
    return g_quit.load();
}

void peekaboo_hook_frame_end(void)
{
    g_frames++;
    // Warp mode draws one frame in ten when the machine isn't cycle-exact (warpmode() in
    // inputdevice.cpp). The host needs every frame: the core is in warp only so that WinUAE
    // doesn't wait for real time.
    if (currprefs.gfx_framerate != 1) {
        changed_prefs.gfx_framerate = currprefs.gfx_framerate = 1;
    }
    if (g_quit.load()) {
        park(PKC_STOP_QUIT);
        return;
    }
    if (g_stop_requested.exchange(false)) {
        park(PKC_STOP_REQUESTED);
        return;
    }
    if (g_frames >= g_target_frame) {
        park(PKC_STOP_UNTIL);
    }
}

extern "C" PKC_EXPORT const PkcApi* peekaboo_core_get_api(uint32_t abi_major, const PkcHost* host)
{
    if (abi_major != PKC_ABI_MAJOR) {
        return nullptr;
    }
    if (host) {
        const size_t n = std::min<size_t>(host->size, sizeof(PkcHost));
        memcpy(&g_host, host, n);
        g_system_dir = generic_path(host->system_dir);
        g_save_dir = generic_path(host->save_dir);
        if (n >= offsetof(PkcHost, audio_rate) + sizeof(uint32_t) && host->audio_rate) {
            g_audio_rate = int(host->audio_rate);
        }
    }
    return &g_api;
}
