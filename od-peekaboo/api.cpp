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
 * One machine per loaded library: create() hands out the one PkcCore, and a second create() is
 * PKC_E_STATE until destroy(). destroy() quits the machine.
 *
 * Phase 0 subset: create, destroy, get_caps, configure, reset, run (FRAME_END, FRAMES,
 * STOP_ONLY), request_stop, get_av_info, get_frame, read_audio, push_input (keys). Every other
 * call returns PKC_E_UNSUPPORTED.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "uae.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "savestate.h"
#include "inputdevice.h"
#include "fsdb.h"
#include "registry.h"
#include "video.h"
#include "xwin.h"
#include "winuae_version.h"
#include "uae/vm.h"

#include "peekaboo_core.h"

#include "layer.h"
#include "peekaboo_hooks.h"
#include "peekaboo_threads.h"
#include "peekaboo_version.h"

extern void draw_denise_line_queue_flush(void);
// WinUAE's own display and sound masks (drawing.cpp, debug.cpp, audio.cpp), which its debugger's
// vm and vs commands set: phase 2 group 5's knobs.
extern int debug_bpl_mask, debug_bpl_mask_one;
extern uae_u32 debug_sprite_mask;
extern int audio_channel_mask;
extern void peekaboo_drawing_bplcon1_update(void);
// disk.cpp's accessor block: a track's sectors from the image (media_read_track).
extern int peekaboo_disk_read_track(int num, int track, uae_u8* buf, int buflen);
// hostio.cpp (no UAE headers): the ports, their status and the serial output.
extern int peekaboo_hostio_get_status(void* out, int size);
extern int peekaboo_serial_set_port(const char* name);
extern int peekaboo_parallel_set_output(const char* path);
extern int peekaboo_midi_set_devices(int out_device, int in_device);
#if defined(BSDSOCKET) && defined(_WIN32)
extern void deinit_socket_layer(void); // win32/bsdsock.cpp
#endif
extern void peekaboo_serial_out_push(int c);
extern int peekaboo_serial_out_drain(char* out, int max, uint64_t* first, uint64_t* lost);
extern void peekaboo_serial_out_clear(void); // drawing.cpp
extern int peekaboo_cartridge_kind(void);        // ar.cpp's accessor block
extern int action_replay_freeze(void);           // ar.cpp
extern void exit_table68k(void);                 // readcpu.cpp

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef PEEKABOO_CORE_VERSION
#define PEEKABOO_CORE_VERSION "2.0.9"
#endif
// The version string: ours (bumped with every change to the core: 2.0.1, 2.0.2, ...), then the
// WinUAE release, then the fork's commit from git when the core was built (peekaboo_version.h,
// made by peekaboo/version.cmake), "-dirty" if the tree was.
#define PKC_STR2(x) #x
#define PKC_STR(x) PKC_STR2(x)
#define PEEKABOO_WINUAE_VERSION PKC_STR(UAEMAJOR) "." PKC_STR(UAEMINOR) "." PKC_STR(UAESUBREV)
#ifndef PEEKABOO_CORE_GIT
#define PEEKABOO_CORE_GIT "unknown"
#endif

// The one machine's handle.
struct PkcCore
{
    int unused;
};

// drawing.cpp (drawing.h needs the renderer's types): the buffer's origin on the beam, in the
// units the manual crop's position is given in.
void get_custom_topedge(int* x, int* y, bool max);

namespace {

PkcCore g_core{};
PkcHost g_host{};
bool g_created = false;        // host thread only
std::string g_system_dir;
std::string g_save_dir;
// The thread's last error (last_error()) is in its PeekabooThreadValues, not a thread_local
// std::string: glibc kept the library loaded while a thread had that string's destructor to run,
// and macOS keeps any library with a thread-local (2.0.9, peekaboo_threads.h).
PkcStatus fail(PkcStatus status, const std::string& text)
{
    snprintf(peekaboo_thread_values()->error, sizeof(PeekabooThreadValues::error), "%s",
             text.c_str());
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
std::string g_ini_path;
std::vector<std::string> g_args;
bool g_unknown_logged = false;  // emulator thread

// Savestates (state.cpp). A load goes through WinUAE's restore on the emulator thread: the host
// writes the stream to this image's .uss, asks for the restore and a reset, and hands the machine
// over until PEEKABOO_HOOK(state_restored) brings it back.
std::string g_state_path;                   // this image's .uss: written for a load, then removed
size_t g_state_bound = 0;                   // state_size: fixed once the machine has started
std::atomic<bool> g_restore_pending{false};
bool g_restore_failed = false;              // emulator thread, before it parks
int g_restore_waited = 0;                   // emulator thread: frame ends with a restore pending
uint64_t g_restore_frames = 0;              // the frame count the state was saved at
std::vector<uint8_t> g_restore_audio;       // Paula's block at the save

// PKC_KNOB_STATE_CAPTURE: a savestate at each frame start (line 0, where WinUAE takes its own and
// where a restore lands), so that a load resumes where the machine was. A cycle-exact CPU is in
// the middle of an instruction there: WinUAE's CPU tracer records it (CPUT) and the restore
// replays it, so the tracer runs while the capture is armed.
std::atomic<bool> g_capture_armed{false};
std::vector<uint8_t> g_capture;             // the newest capture, padded to state_size
size_t g_capture_zeros_from = 0;            // where its padding's zeros begin (state_write)
PkcFrameStart g_frame_start{};              // line 0's cycle; the capture's seq (0: none yet)
// Group 8: a capture was taken at this frame start, and its position (the count where its load
// lands, the frame end that follows it) is taken at that frame end.
bool g_frame_start_icount_pending = false;
uint16_t g_fs_custom[2][256] = {};          // the custom registers at the newest frame start, [1]
int g_fs_custom_seen = 0;                   // the one before; how many of the two exist
uint64_t g_capture_seq = 0;
bool g_capture_traced = false;              // emulator thread: the capture turned the tracer on

// The configuration, kept in parts so that a floppy inserted or ejected before the first run (no
// machine yet: WinUAE reads the file when the emulator thread starts) rewrites its lines.
std::string g_config_head;  // defaults, the host's text, the drive lines
struct FloppyLine
{
    bool set = false;  // an override of the host's floppy<n>= line
    std::string path;  // empty: no disk
    bool wp = false;
};
FloppyLine g_floppy[4];
// CD0 before the first run: media_insert/eject while pending, as a cdimage0= line.
struct CdLine
{
    bool set = false;
    std::string path;
} g_cd;
std::string g_host_floppy[4];  // the host's own floppy<n>= lines, for media_get before a run
int g_drive_fitted[4] = {1, -1, -1, -1};  // 1 fitted, 0 not, -1 the host didn't say

// The run in progress. Written by the host before it hands the machine over, read by the
// emulator thread while it owns the machine.
uint32_t g_until = 0;
uint64_t g_target_frame = 0;
uint64_t g_frames = 0;   // frame ends since the machine was built (emulator thread)
PkcStop g_stop{};

// ---- Output -------------------------------------------------------------------------------------

bool g_redraw = false;          // pkl_frame_present() is redraw()'s, not a frame end's
std::vector<uint8_t> g_pixels;   // written by the emulator thread, read while the host owns
PkcFrame g_frame{};
PkcDisplayGeometry g_geometry{}; // what pkl_frame_present handed over, from the buffer

std::mutex g_audio_mutex;
std::deque<int16_t> g_audio;     // interleaved stereo
constexpr size_t kAudioLimitFrames = 48000 * 4;
int g_audio_rate = 44100;

// ---- Input --------------------------------------------------------------------------------------

std::mutex g_input_mutex;
std::vector<PkcInput> g_input;

// Amiga ports 0 and 1 as the host holds them (PKC_INPUT_MOUSE and PKC_INPUT_JOYSTICK are state:
// they hold until pushed again). Under g_input_mutex.
struct PortHeld
{
    int32_t dx = 0, dy = 0;     // mouse motion not taken yet: replaced by each push
    uint32_t mouse_buttons = 0; // PKC_MOUSE_*
    uint32_t joy = 0;           // PKC_JOY_*
    // The left stick (PKC_INPUT_ANALOG codes 0, 1) as last pushed: what the pots count to, PuAE's
    // deadzone already applied by the host. An axis not pushed keeps its value (PuAE sends
    // nothing for a centred stick, and the counters keep theirs).
    int32_t axis[2] = {0, 0};
    bool axis_pushed[2] = {false, false};
    // The light pen (PKC_INPUT_LIGHTPEN, port 1): plugged (code 1), the pixel of the picture it
    // points at (x, y of a dx by dy picture) and its trigger (buttons bit 0).
    bool pen = false;
    int32_t pen_x = 0, pen_y = 0, pen_dx = 0, pen_dy = 0;
    bool pen_trigger = false;
};
PortHeld g_port[2];
bool g_input_resend = true; // send every port's state at the next run (a new machine, a reset)

// What is in Amiga ports 0 and 1 (peekaboo.port.<n>.device), under g_input_mutex. `None` in the
// mouse port is the mouse alone; a joystick there is an injected one. Kept across configure:
// the host says it once, when it loads the core.
enum class PortDevice { None, Joystick, Cd32, Analog, LightPen, LightGun };
PortDevice g_port_device[2] = {PortDevice::None, PortDevice::Joystick};

// What WinUAE was last told, port by port (emulator thread). Only changes are sent: a joystick
// axis event marks the port's mouse motion as "held" in WinUAE (mouse_deltanoreset), so sending
// an idle stick each frame would keep a mouse on the same port from settling.
struct PortSent
{
    uint32_t dirs = 0;    // PKC_JOY_UP | DOWN | LEFT | RIGHT
    uint32_t buttons = 0; // the WinUAE buttons below, as bits
    int32_t pot[2] = {INT32_MIN, INT32_MIN}; // an analog port's axes, as last sent
    bool trigger = false;                    // a light pen's or lightgun's trigger
};
PortSent g_sent[2];

// The picture last handed over and where WinUAE's buffer starts (pkl_frame_present, emulator
// thread), for the light pen: the host points at a pixel of that picture.
struct PenFrame
{
    bool valid = false;
    PklPicture pic;
    int ox = 0, oy = 0, res = 1, vres = 0;
};
PenFrame g_pen_frame;

struct ButtonEvent
{
    int ev[2]; // Amiga port 0, port 1
};
// The WinUAE button events of a port, in the bit order of PortSent::buttons.
const ButtonEvent kButtons[] = {
    {{INPUTEVENT_JOY1_FIRE_BUTTON, INPUTEVENT_JOY2_FIRE_BUTTON}}, // fire, left mouse button
    {{INPUTEVENT_JOY1_2ND_BUTTON, INPUTEVENT_JOY2_2ND_BUTTON}},   // 2nd, right mouse button
    {{INPUTEVENT_JOY1_3RD_BUTTON, INPUTEVENT_JOY2_3RD_BUTTON}},   // 3rd, middle mouse button
    {{INPUTEVENT_JOY1_CD32_RED, INPUTEVENT_JOY2_CD32_RED}},
    {{INPUTEVENT_JOY1_CD32_BLUE, INPUTEVENT_JOY2_CD32_BLUE}},
    {{INPUTEVENT_JOY1_CD32_GREEN, INPUTEVENT_JOY2_CD32_GREEN}},
    {{INPUTEVENT_JOY1_CD32_YELLOW, INPUTEVENT_JOY2_CD32_YELLOW}},
    {{INPUTEVENT_JOY1_CD32_PLAY, INPUTEVENT_JOY2_CD32_PLAY}},
    {{INPUTEVENT_JOY1_CD32_RWD, INPUTEVENT_JOY2_CD32_RWD}},
    {{INPUTEVENT_JOY1_CD32_FFW, INPUTEVENT_JOY2_CD32_FFW}},
};

// A port's PKC_JOY_* and PKC_MOUSE_* as WinUAE's buttons. The CD32 pad reads red and blue from
// the first two buttons as well as its own (inputdevice.cpp), so both are sent.
} // namespace

void peekaboo_inputdevice_set_cd32_pad(int port, int on); // inputdevice.cpp's accessor block
void peekaboo_inputdevice_set_analog(int port, int on);
void peekaboo_inputdevice_set_lines(int port, int button9, int pen);

// PuAE's pin 9 pull-up (peekaboo_hooks.h): every port, any device.
void peekaboo_hook_pot_pullup(int /*port*/, int line, int* charge)
{
    if (line == 1 && *charge == 0) {
        *charge = 2;
    }
}

void say_port_lines(void);

// WinUAE's rescan reset the ports' lines (peekaboo_hooks.h). Emulator thread.
void peekaboo_hook_input_rescanned(void)
{
    say_port_lines();
}

namespace {

uint32_t port_buttons(const PortHeld& held)
{
    const uint32_t j = held.joy;
    const uint32_t m = held.mouse_buttons;
    uint32_t b = 0;
    if ((j & PKC_JOY_FIRE1) || (m & PKC_MOUSE_LEFT)) {
        b |= 1u << 0;
    }
    if ((j & PKC_JOY_FIRE2) || (m & PKC_MOUSE_RIGHT)) {
        b |= 1u << 1;
    }
    if ((j & PKC_JOY_FIRE3) || (m & PKC_MOUSE_MIDDLE)) {
        b |= 1u << 2;
    }
    if (j & PKC_JOY_FIRE1) {
        b |= 1u << 3;
    }
    if (j & PKC_JOY_FIRE2) {
        b |= 1u << 4;
    }
    if (j & PKC_JOY_FIRE3) {
        b |= 1u << 5;
    }
    if (j & PKC_JOY_YELLOW) {
        b |= 1u << 6;
    }
    if (j & PKC_JOY_PLAY) {
        b |= 1u << 7;
    }
    if (j & PKC_JOY_REWIND) {
        b |= 1u << 8;
    }
    if (j & PKC_JOY_FORWARD) {
        b |= 1u << 9;
    }
    return b;
}

// An analog joystick (PuAE's RETRO_DEVICE_PUAE_ANALOG, night run part E): the left stick charges
// the port's pots through WinUAE's JOYn_HORIZ_POT / VERT_POT with PuAE's multiplier 100 and
// offset 0 (configure's lines), x on pin 9 and y on pin 5; the fire buttons read as directions,
// as PuAE maps RetroPad B, A, Y, X to UAE buttons 0-3 (fire 1 left, fire 2 right, yellow up,
// fire 3 down). No mouse, no digital stick, no fire buttons.
void apply_analog(int p, const PortHeld& held, PortSent& sent, bool resend)
{
    static const int kPots[2][2] = {{INPUTEVENT_JOY1_HORIZ_POT, INPUTEVENT_JOY1_VERT_POT},
                                    {INPUTEVENT_JOY2_HORIZ_POT, INPUTEVENT_JOY2_VERT_POT}};
    for (int a = 0; a < 2; a++) {
        if (held.axis_pushed[a] && (resend || held.axis[a] != sent.pot[a])) {
            send_input_event(kPots[p][a], held.axis[a], 32768, 0);
            sent.pot[a] = held.axis[a];
        }
    }
    static const int kDirs[2][4] = {
        {INPUTEVENT_JOY1_LEFT, INPUTEVENT_JOY1_RIGHT, INPUTEVENT_JOY1_UP, INPUTEVENT_JOY1_DOWN},
        {INPUTEVENT_JOY2_LEFT, INPUTEVENT_JOY2_RIGHT, INPUTEVENT_JOY2_UP, INPUTEVENT_JOY2_DOWN}};
    static const uint32_t kBits[4] = {PKC_JOY_LEFT, PKC_JOY_RIGHT, PKC_JOY_UP, PKC_JOY_DOWN};
    uint32_t dirs = 0;
    if (held.joy & PKC_JOY_FIRE1) {
        dirs |= PKC_JOY_LEFT;
    }
    if (held.joy & PKC_JOY_FIRE2) {
        dirs |= PKC_JOY_RIGHT;
    }
    if (held.joy & PKC_JOY_YELLOW) {
        dirs |= PKC_JOY_UP;
    }
    if (held.joy & PKC_JOY_FIRE3) {
        dirs |= PKC_JOY_DOWN;
    }
    for (int i = 0; i < 4; i++) {
        if ((resend && (dirs & kBits[i])) || ((dirs ^ sent.dirs) & kBits[i])) {
            send_input_event(kDirs[p][i], (dirs & kBits[i]) ? 1 : 0, 1, 0);
        }
    }
    sent.dirs = dirs;
    for (size_t b = 0; b < sizeof kButtons / sizeof kButtons[0]; b++) {
        if (sent.buttons & (1u << b)) {
            send_input_event(kButtons[b].ev[p], 0, 1, 0);
        }
    }
    sent.buttons = 0;
}

constexpr int kPenNudge = 2; // the host's kPenNudgeLead (core/PortDeviceInput.h)

// The light pen or lightgun in port 1 (night run part E): pointed at a pixel of the picture last
// handed over, which is a place in WinUAE's buffer (lightpen_x / lightpen_y, as WinUAE's own
// window sets them from its mouse), latched by the chipset as the beam passes it. The pen's
// switch is port 1's third button (POTGOR bit 12), the gun's trigger its left direction. WinUAE
// turns the pen off at a reset and when it rescans its mappings, so it is said every run.
void apply_pen(PortDevice device, const PortHeld& held, PortSent& sent, bool resend)
{
    const bool pen = device == PortDevice::LightPen || device == PortDevice::LightGun;
    const PenFrame& f = g_pen_frame;
    if (pen && held.pen && held.pen_dx > 0 && held.pen_dy > 0 && f.valid && f.pic.width > 0 &&
        f.pic.height > 0) {
        const int x = int(int64_t(held.pen_x) * f.pic.width / held.pen_dx);
        const int y = int(int64_t(held.pen_y) * f.pic.height / held.pen_dy);
        const int wm = std::max(1, f.pic.width_multiplier);
        const int rpl = std::max(1, f.pic.rows_per_line);
        // Where PuAE latches a pen on that pixel, worked out as its lightpen_update does from
        // the place in its buffer (`bx`: the crop's left edge plus the pixel; the host's
        // kPenNudgeLead and PuAE's activation nudge leave the first two pixels on the third):
        // ((bx + visible_left_border) >> lores_shift >> 1) + 29, the line below the pixel's own;
        // and nowhere if the place is off its buffer's right edge, or the beam position is off
        // the left of the line or past the frame.
        const int bx = f.pic.left - f.pic.vlb + std::max(x, kPenNudge);
        const int hpos = (f.pic.left + std::max(x, kPenNudge)) / (2 * wm) + 29;
        const int line = f.pic.top_line + (f.pic.top_row + y) / rpl + 1;
        const bool out = bx >= f.pic.full_w || hpos <= 0x18 - 1 || line >= maxvpos;
        // WinUAE latches where lightpen_cx / _cy say; with lightpen_x / _y negative its
        // lightpen_update (drawing.cpp) leaves them alone.
        lightpen_x[0] = lightpen_y[0] = -1;
        lightpen_cx[0] = out ? -1 : hpos;
        lightpen_cy[0] = out ? -1 : line;
        lightpen_active |= 1;
        lightpen_enabled = 1;
    } else {
        lightpen_cx[0] = lightpen_cy[0] = -1;
        lightpen_active &= ~1;
        lightpen_enabled = 0;
    }
    const bool trigger = pen && held.pen && held.pen_trigger;
    const int ev = device == PortDevice::LightGun ? INPUTEVENT_JOY2_LEFT : INPUTEVENT_JOY2_3RD_BUTTON;
    if ((resend && trigger) || trigger != sent.trigger) {
        send_input_event(ev, trigger ? 1 : 0, 1, 0);
        sent.trigger = trigger;
    }
}

} // namespace

// What is in each port as apply_input last said it. Emulator thread.
static PortDevice g_lines_device[2] = {PortDevice::Joystick, PortDevice::Joystick};

// Each port's lines as PuAE's mappings have them for what is in it (inputdevice.cpp's
// accessors): a CD32 pad's, an analog stick's pots, the button lines and a pen's pull-ups. Said
// each run, and again when WinUAE rescans its own mappings mid-run (peekaboo_hook_input_rescanned).
// Emulator thread.
void say_port_lines(void)
{
    for (int p = 0; p < 2; p++) {
        const PortDevice d = g_lines_device[p];
        const bool pen = d == PortDevice::LightPen || d == PortDevice::LightGun;
        peekaboo_inputdevice_set_cd32_pad(p, d == PortDevice::Cd32 ? 1 : 0);
        peekaboo_inputdevice_set_analog(p, d == PortDevice::Analog ? 1 : 0);
        if (d != PortDevice::Analog) {
            peekaboo_inputdevice_set_lines(p, d != PortDevice::None ? 1 : 0, pen ? 1 : 0);
        }
    }
}

namespace {

void apply_input(void)
{
    std::vector<PkcInput> events;
    PortHeld port[2];
    PortDevice device[2];
    bool resend;
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        events.swap(g_input);
        for (int p = 0; p < 2; p++) {
            port[p] = g_port[p];
            device[p] = g_port_device[p];
            // The core takes all the motion it is given (the host keeps none back).
            g_port[p].dx = g_port[p].dy = 0;
        }
        resend = g_input_resend;
        g_input_resend = false;
    }
    for (const PkcInput& ev : events) {
        if (ev.kind == PKC_INPUT_KEY) {
            inputdevice_do_keyboard(int(ev.code), ev.value ? 1 : 0);
        }
    }
    for (int p = 0; p < 2; p++) {
        PortHeld& held = port[p];
        g_lines_device[p] = device[p];
        if (device[p] == PortDevice::Analog) {
            apply_analog(p, held, g_sent[p], resend);
            continue;
        }
        // A light pen or lightgun in port 1 is all there is in it: no stick, no mouse.
        if (p == 1) {
            apply_pen(device[1], held, g_sent[1], resend);
            if (device[1] == PortDevice::LightPen || device[1] == PortDevice::LightGun) {
                held.joy = 0;
                held.mouse_buttons = 0;
                held.dx = held.dy = 0;
            }
        }
        // A port with no joystick in it takes none of the joystick's state (the mouse's buttons
        // still), and only a CD32 pad is sent the CD32 buttons: one CD32 event turns WinUAE's pad
        // on for the port, which floats the third button line (no middle mouse button).
        if (device[p] == PortDevice::None) {
            held.joy = 0;
        }
        const uint32_t mask = device[p] == PortDevice::Cd32 ? 0x3FFu : 0x7u;
        // Mouse motion, relative (max 0: added to what WinUAE has not moved yet).
        if (held.dx) {
            send_input_event(p ? INPUTEVENT_MOUSE2_HORIZ : INPUTEVENT_MOUSE1_HORIZ, held.dx, 0, 0);
        }
        if (held.dy) {
            send_input_event(p ? INPUTEVENT_MOUSE2_VERT : INPUTEVENT_MOUSE1_VERT, held.dy, 0, 0);
        }
        const uint32_t dirs = held.joy & (PKC_JOY_UP | PKC_JOY_DOWN | PKC_JOY_LEFT | PKC_JOY_RIGHT);
        PortSent& sent = g_sent[p];
        if (resend || dirs != sent.dirs) {
            const int h = (dirs & PKC_JOY_LEFT) ? -1 : (dirs & PKC_JOY_RIGHT) ? 1 : 0;
            const int v = (dirs & PKC_JOY_UP) ? -1 : (dirs & PKC_JOY_DOWN) ? 1 : 0;
            const bool sent_h = (sent.dirs & (PKC_JOY_LEFT | PKC_JOY_RIGHT)) != 0;
            const bool sent_v = (sent.dirs & (PKC_JOY_UP | PKC_JOY_DOWN)) != 0;
            // Up / down before left / right, as PuAE sends them (libretro-mapper.c): the order
            // two directions arrive in moves JOYxDAT's counter bits (joymousecounter).
            if (v || sent_v || (resend && dirs)) {
                send_input_event(p ? INPUTEVENT_JOY2_VERT : INPUTEVENT_JOY1_VERT, v, 1, 0);
            }
            if (h || sent_h || (resend && dirs)) {
                send_input_event(p ? INPUTEVENT_JOY2_HORIZ : INPUTEVENT_JOY1_HORIZ, h, 1, 0);
            }
            sent.dirs = dirs;
        }
        const uint32_t buttons = port_buttons(held) & mask;
        const uint32_t changed = (resend ? mask : 0u) | (buttons ^ sent.buttons);
        for (size_t b = 0; b < sizeof kButtons / sizeof kButtons[0]; b++) {
            if (changed & (1u << b)) {
                send_input_event(kButtons[b].ev[p], (buttons >> b) & 1u, 1, 0);
            }
        }
        sent.buttons = buttons;
    }
    // Releasing a CD32 button (a pad taken out) turned the pad on again: the lines are said after
    // the events.
    say_port_lines();
}

// ---- The emulator thread ------------------------------------------------------------------------

void emulator_thread_main(void)
{
    pkl_affinity_this_thread(); // with the Denise thread: two cores of one L3 (affinity.cpp, F44)
    std::vector<char*> argv;
    for (std::string& arg : g_args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    // The natmem reservation, before any configuration is read, as main() makes it through
    // target_main_handle_early(): it sets max_z3fastmem, which fixup_prefs() cuts a Zorro III
    // RTG board or Z3 chip RAM down to (core-api.md F53). Without it an RTG board came out at 0.
    if (!preinit_shm()) {
        write_log(_T("PEEKABOO: no natmem reservation; Zorro III boards will not fit\n"));
    }
    real_main(int(argv.size() - 1), argv.data());
    // The live drives: each is a thread holding a serial port, and WinUAE's teardown leaves them
    // (bridge.cpp). Running on after the image is unloaded, one would wake inside the next.
    pkl_bridge_shutdown();
#if defined(BSDSOCKET) && defined(_WIN32)
    // bsdsocket's socket thread, its window and its get threads (win32/bsdsock.cpp, the finishing
    // run's part E3): WinUAE takes them down as the application exits. The CRT holds this image
    // while they run, so without this it could never be unloaded (F23: one machine an image).
    deinit_socket_layer();
#endif
    // The image is unloaded after this thread (one machine an image, F23): give the address
    // space back rather than leave gigabytes reserved in the host for every machine it made.
    if (natmem_reserved) {
        free_shm();
        uae_vm_free(natmem_reserved, natmem_reserved_size);
        natmem_reserved = nullptr;
        natmem_offset = nullptr;
    }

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
    g_stop.frame = g_frames;
    g_stop.vpos = pkl_beam_line();
    g_stop.hpos = current_hpos();
    g_stop.pc = m68k_getpc();
    g_stop.cycle = uint64_t(get_cycles() / CYCLE_UNIT);
    g_stop.icount = pkl_rev_icount();

    // F21: a plain .uae line WinUAE didn't take is logged once, by name (WinUAE's own key set
    // changes between releases, so it isn't refused).
    if (!g_unknown_logged) {
        g_unknown_logged = true;
        for (const struct strlist* sl = currprefs.all_lines; sl; sl = sl->next) {
            if (sl->unknown && sl->option) {
                pkl_logf(PKC_LOG_WARN, "peekaboo_core: WinUAE doesn't take '%s' (ignored)\n",
                         sl->option);
            }
        }
    }
    pkl_memory_map_refresh();
    pkl_drive_refresh();

    std::unique_lock<std::mutex> lock(g_mutex);
    g_owner = Owner::Host;
    g_cv.notify_all();
    g_cv.wait(lock, [] { return g_owner == Owner::Emulator; });
    lock.unlock();

    if (!g_quit.load()) {
        apply_input();
        pkl_stops_resumed();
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
    return peekaboo_thread_values()->error;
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

PkcStatus check(PkcCore* core, const char* what)
{
    if (!core || !g_created) {
        return fail(PKC_E_ARGUMENT, std::string(what) + ": no core");
    }
    return PKC_OK;
}

PkcStatus api_create(const PkcHost* host, PkcCore** out)
{
    if (!out) {
        return fail(PKC_E_ARGUMENT, "create: no out");
    }
    if (g_created) {
        return fail(PKC_E_STATE, "create: this library has a machine already");
    }
    g_host = PkcHost{};
    g_audio_rate = 44100;
    if (host) {
        const size_t n = std::min<size_t>(host->size, sizeof(PkcHost));
        memcpy(&g_host, host, n);
        g_system_dir = generic_path(host->system_dir);
        g_save_dir = generic_path(host->save_dir);
        if (n >= offsetof(PkcHost, audio_rate) + sizeof(uint32_t) && host->audio_rate) {
            g_audio_rate = int(host->audio_rate);
        }
    }
    g_created = true;
    *out = &g_core;
    return PKC_OK;
}

void api_destroy(PkcCore* core)
{
    if (core != &g_core || !g_created) {
        return;
    }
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
        // The CPU's decoding table (3 MB): WinUAE allocates it once a process and leaves it to the
        // process's end; only its JIT frees it. The image is unloaded after this, and each
        // machine's table was left on the heap (2.0.9).
        exit_table68k();
    }
    pkl_memory_map_clear();
    pkl_drive_clear();
    // F23: this image's configuration files go with it.
    if (!g_config_path.empty()) {
        remove(g_config_path.c_str());
        g_config_path.clear();
    }
    if (!g_ini_path.empty()) {
        remove(g_ini_path.c_str());
        g_ini_path.clear();
    }
    if (!g_state_path.empty()) {
        remove(g_state_path.c_str());
        g_state_path.clear();
    }
    g_configured = false;
    g_created = false;
}

PkcStatus api_get_caps(PkcCore* core, PkcCaps* caps)
{
    if (PkcStatus s = check(core, "get_caps"); s != PKC_OK) {
        return s;
    }
    if (!caps) {
        return fail(PKC_E_ARGUMENT, "get_caps: no caps");
    }
    PkcCaps out{};
    out.size = sizeof(PkcCaps);
    out.until_mask = (1u << PKC_UNTIL_FRAME_END) | (1u << PKC_UNTIL_FRAMES) |
                     (1u << PKC_UNTIL_STOP_ONLY) | (1u << PKC_UNTIL_ICOUNT);
    out.input_mask = (1u << PKC_INPUT_KEY) | (1u << PKC_INPUT_MOUSE) | (1u << PKC_INPUT_JOYSTICK) |
                     (1u << PKC_INPUT_ANALOG) | (1u << PKC_INPUT_LIGHTPEN);
    // The custom registers (read and written) and the CIAs (written; read through PKC_SNAP_CIA).
    out.space_mask = (1u << PKC_SPACE_CPU) | (1u << PKC_SPACE_CUSTOM) | (1u << PKC_SPACE_CIA);
    const auto bit = [](uint32_t kind) { return uint64_t(1) << kind; };
    out.snapshot_mask = bit(PKC_SNAP_MEMORY_MAP) | bit(PKC_SNAP_DRIVE) |
                        bit(PKC_SNAP_DISPLAY_GEOMETRY) | bit(PKC_SNAP_FRAME_START) |
                        bit(PKC_SNAP_FRAME_START_STATE);
    // Phase 2 group 3: the frame-start registers, and the picture shown again (redraw).
    out.snapshot_mask |= bit(PKC_SNAP_FRAME_START_CUSTOM);
    out.flags |= PKC_CAP_REDRAW;
    // Phase 2 group 1 (debugger.cpp).
    out.snapshot_mask |= bit(PKC_SNAP_CPU) | bit(PKC_SNAP_CPU_EXT) | bit(PKC_SNAP_CIA) |
                         bit(PKC_SNAP_CUSTOM) | bit(PKC_SNAP_BEAM) | bit(PKC_SNAP_MACHINE);
    out.flags |= PKC_CAP_DEBUG_COMMAND | PKC_CAP_ASSEMBLE;
    // Phase 2 group 2 (stops.cpp): a stop in WinUAE's debugger parks inside it, so the next run
    // always goes on over the instruction it stopped at (PKC_RUN_STEP_OVER is how it is anyway).
    out.cond_mask = pkl_stop_cond_mask();
    out.flags |= PKC_CAP_STEP_OVER;
    // Group 8 (rev.cpp): the four rev_* calls, the ICOUNT stop, the ring, quiet mode and the write
    // log. On a machine whose CPU loop doesn't count (68020 and later, for now) each refuses.
    out.flags |= PKC_CAP_REVERSE;
    out.flags |= PKC_CAP_CPUTEST; // the CPU test mode (cputest.cpp, the finishing run's part D3)
    out.snapshot_mask |= bit(PKC_SNAP_STOP_HIT);
    out.stream_mask |= bit(PKC_STREAM_CPU_TRACE) | bit(PKC_STREAM_MEMWATCH);
    out.action_mask |= bit(PKC_ACTION_CANCEL_TRACE);
    // DF0-DF3; floppy write protection through media_set_flags. CD0, as PuAE's adm_cd_*.
    out.media_mask = 0xFu | (1u << PKC_MEDIA_CD0);
    // Phase 2 part E: the freezer cartridge (cart_file / cart_internal in the configuration),
    // its kind in the slot and its button an action, as PuAE's 1600.
    out.media_mask |= 1u << PKC_MEDIA_CARTRIDGE;
    out.action_mask |= bit(PKC_ACTION_FREEZE);
    out.features |= PKC_FEATURE_CARTRIDGE;
#ifdef WITH_TOCCATA
    // The sound cards, <board>_rom_file=:ENABLED: Toccata, Prelude, Prelude 1200 and UAESND
    // (2.0.8; sndboard.cpp mixes them into Paula's output, which sound.cpp hands over).
    out.features |= PKC_FEATURE_SOUND_BOARD;
#endif
#ifdef BSDSOCKET
    out.features |= PKC_FEATURE_BSDSOCKET; // bsdsocket_emu= (the finishing run's part E3)
#endif
#ifdef A2065
    out.features |= PKC_FEATURE_A2065; // the A2065 on SLIRP's NAT, and uaenet.device (part E3)
#endif
    out.media_mask |= 1u << PKC_MEDIA_PCMCIA;
    out.features |= PKC_FEATURE_PCMCIA;
    out.flags |= PKC_CAP_MEDIA_FLAGS;
    out.flags |= PKC_CAP_STATE;
    out.flags |= PKC_CAP_DRIVE_TYPES; // peekaboo.drive.<n>.type in apply_config
    if (pkl_bridge_available()) {
        // The live drives: peekaboo.drive.<n>.bridge, their state, closing them all, the driver
        // and port lists (bridge.cpp, the finishing run's part E4).
        out.flags |= PKC_CAP_DRIVE_BRIDGES;
        out.snapshot_mask |= bit(PKC_SNAP_DRIVE_BRIDGE);
        out.action_mask |= bit(PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN);
        out.features |= PKC_FEATURE_FLOPPY_BRIDGE;
    }
    out.flags |= PKC_CAP_IDENTIFY_ROM | PKC_CAP_EXTRACT_ARCHIVE; // services.cpp
    out.knob_mask = uint64_t(1) << PKC_KNOB_STATE_CAPTURE;
    out.knob_mask |= uint64_t(1) << PKC_KNOB_CLIPBOARD_SHARING;
    out.knob_mask |= (uint64_t(1) << PKC_KNOB_BITPLANE_MASK) | (uint64_t(1) << PKC_KNOB_SPRITE_MASK) |
                     (uint64_t(1) << PKC_KNOB_AUDIO_CHANNEL_MASK) |
                     (uint64_t(1) << PKC_KNOB_BPLCON1_SCROLL);
    // Part D3 and D4 (blocks.cpp): the write blocks and the blitter's kill switch.
    out.knob_mask |= uint64_t(1) << PKC_KNOB_RTC_FIXED; // the stretch (fixedrtc.cpp)
    out.knob_mask |= (uint64_t(1) << PKC_KNOB_COPPER_BLOCK) |
                     (uint64_t(1) << PKC_KNOB_BPLPTR_BLOCK) |
                     (uint64_t(1) << PKC_KNOB_BLITTER_WRITES);
    out.flags |= PKC_CAP_HOST_PORTS;
#ifdef _WIN32
    out.flags |= PKC_CAP_MIDI; // peekaboo.midi.out / .in: winmm (hostio.cpp, the finishing run E2)
#endif
    out.snapshot_mask |= bit(PKC_SNAP_HOSTIO);
    out.stream_mask |= bit(PKC_STREAM_SERIAL_OUT);
    out.stream_mask |= bit(PKC_STREAM_REG_WRITE) | bit(PKC_STREAM_IRQ);
    out.stream_mask |= bit(PKC_STREAM_BUS); // every bus error (events.cpp)
    out.stream_mask |= bit(PKC_STREAM_AUDIO);      // Paula's channels (paula.cpp)
    out.stream_mask |= bit(PKC_STREAM_IDLE);       // Bartman's idle marks (events.cpp)
    out.stream_mask |= bit(PKC_STREAM_CHIPCHECK);  // the chipset checks (chipcheck.cpp)
    out.stream_mask |= bit(PKC_STREAM_CD);         // the CD32 drive's commands (cdtrace.cpp)
    out.snapshot_mask |= bit(PKC_SNAP_AUDIO_FILTER);
    out.snapshot_mask |= bit(PKC_SNAP_RTG); // the RTG board and its mode (rtg.cpp, F53)
    out.snapshot_mask |= bit(PKC_SNAP_FILESYSTEM_UNITS); // the units the guest took (media.cpp)
    // Bartman's uaelib gateway (bartman.cpp)
    out.snapshot_mask |= bit(PKC_SNAP_DEBUG_GATE) | bit(PKC_SNAP_DEBUG_RESOURCES);
    out.action_mask |= bit(PKC_ACTION_CLEAR_DEBUG_RESOURCES);
    out.knob_mask |= uint64_t(1) << PKC_KNOB_FORCE_BOOT_ROM;
    out.stream_mask |= bit(PKC_STREAM_DEBUG_DRAW); // part D (bartman.cpp)
    out.stream_mask |= bit(PKC_STREAM_BLIT_VIS);   // part D2 (blitvis.cpp)
    out.snapshot_mask |= bit(PKC_SNAP_BLITTER_VIS_STATS);
    out.stream_mask |= bit(PKC_STREAM_BPLPT) | bit(PKC_STREAM_SPRPT); // part E (events.cpp)
    out.snapshot_mask |= bit(PKC_SNAP_DMA_RECORD);                     // part E (dma.cpp)
    out.stream_mask |= bit(PKC_STREAM_CPU_WAIT);                       // part E (cpuwait.cpp)
    out.stream_mask |= bit(PKC_STREAM_BLIT);                           // part E (events.cpp)
    out.stream_mask |= bit(PKC_STREAM_COPPER);
    out.stream_mask |= bit(PKC_STREAM_DISK_DMA) | bit(PKC_STREAM_DISK_WRITE); // (disklog.cpp)
    out.stream_mask |= bit(PKC_STREAM_SMC);                                   // (smc.cpp)
    out.stream_mask |= bit(PKC_STREAM_GUEST_DEBUG) | bit(PKC_STREAM_FRAME_TIMING); // guestdbg.cpp
    out.snapshot_mask |= bit(PKC_SNAP_GUEST_DEBUG_NAME) | bit(PKC_SNAP_FRAME_TIMING_SITES);
    out.knob_mask |= uint64_t(1) << PKC_KNOB_GUEST_DEBUG_ARG;
    out.knob_mask |= (uint64_t(1) << PKC_KNOB_FAULT_BUS) | (uint64_t(1) << PKC_KNOB_FAULT_DISK);
    // Group 8 (rev.cpp): the ring, quiet mode, the write log and its stream.
    out.knob_mask |= (uint64_t(1) << PKC_KNOB_REV_RING) | (uint64_t(1) << PKC_KNOB_REV_QUIET) |
                     (uint64_t(1) << PKC_KNOB_REV_WLOG);
    out.knob_mask |= uint64_t(1) << PKC_KNOB_WATCH_EXT; // part C (stops.cpp)
    out.stream_mask |= bit(PKC_STREAM_REV_WRITES);
    out.snapshot_mask |= bit(PKC_SNAP_FAULT_LAST); // fault.cpp
    out.snapshot_mask |= bit(PKC_SNAP_COPPER);
    out.flags |= PKC_CAP_BLIT_DATA;
    out.snapshot_mask |= bit(PKC_SNAP_CPU_WAIT_FRAME);
    out.knob_mask |= uint64_t(1) << PKC_KNOB_DEBUG_DMA;
    out.knob_mask |= uint64_t(1) << PKC_KNOB_INDEX_CAPTURE; // phase 5 part J (index.cpp)
    out.knob_mask |= uint64_t(1) << PKC_KNOB_PALETTE_VIS;   // and palvis.cpp
    out.snapshot_mask |= bit(PKC_SNAP_INDEX_FRAME);
    out.knob_mask |= uint64_t(1) << PKC_KNOB_PROTECT; // (frozen memwatch nodes, stops.cpp)
    out.flags |= PKC_CAP_CLIPBOARD | PKC_CAP_CLIPBOARD_IFF;
    out.snapshot_mask |= bit(PKC_SNAP_CLIPBOARD);
    out.event_mask = (1u << PKC_EVENT_LED) | (1u << PKC_EVENT_DRIVE_TRACK) |
                     (1u << PKC_EVENT_DRIVE_MOTOR) | (1u << PKC_EVENT_DRIVE_WRITE) |
                     (1u << PKC_EVENT_GEOMETRY) | (1u << PKC_EVENT_HD_ACTIVITY);
    const size_t n = std::min<size_t>(caps->size ? caps->size : sizeof(PkcCaps), sizeof(PkcCaps));
    memcpy(caps, &out, n);
    caps->size = uint32_t(n);
    return PKC_OK;
}

// F21: the host's text, line by line. Plain .uae lines go to WinUAE as they are (each one it
// doesn't take is logged once, at the first stop). `peekaboo.*` lines are this interface's own:
// the ones the core knows become .uae lines (`drive_text`, after the host's), and any other is
// refused with PKC_E_CONFIG naming it.
PkcStatus translate_config(const char* uae_text, std::string& host_text, std::string& drive_text)
{
    int enabled[4] = {-1, -1, -1, -1};
    int type[4] = {-1, -1, -1, -1};
    int line_no = 0;
    const char* p = uae_text;
    while (*p) {
        const char* end = strchr(p, '\n');
        std::string line = end ? std::string(p, size_t(end - p)) : std::string(p);
        p = end ? end + 1 : p + line.size();
        line_no++;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        size_t k = 0;
        while (k < line.size() && isspace((unsigned char)line[k])) {
            k++;
        }
        if (line.compare(k, 9, "peekaboo.") != 0) {
            int fn = -1;
            char rest = 0;
            // floppy<n>=<path>: remembered for media_get before the first run.
            if (sscanf(line.c_str() + k, "floppy%1d%c", &fn, &rest) == 2 && rest == '=' &&
                fn >= 0 && fn < 4) {
                g_host_floppy[fn] = line.substr(line.find('=', k) + 1);
            }
            pkl_chipset_note_line(line.substr(k)); // agnusmodel= and the like (chipset.cpp)
            host_text += line;
            host_text += '\n';
            continue;
        }
        const size_t eq = line.find('=', k);
        std::string key = line.substr(k, eq == std::string::npos ? std::string::npos : eq - k);
        while (!key.empty() && isspace((unsigned char)key.back())) {
            key.pop_back();
        }
        const std::string value = eq == std::string::npos ? std::string() : line.substr(eq + 1);
        if (key.compare(0, 17, "peekaboo.picture.") == 0) {
            std::string error;
            if (!pkl_picture_option(key, value, error)) {
                return fail(PKC_E_CONFIG, "configure: line " + std::to_string(line_no) + " '" +
                                              line + "': " + error);
            }
            continue;
        }
        int n = -1;
        char field[32] = {};
        if (sscanf(key.c_str(), "peekaboo.drive.%d.%31s", &n, field) == 2 && n >= 0 && n < 4) {
            const std::string f = field;
            if (f == "enabled" && (value == "0" || value == "1")) {
                enabled[n] = value == "1";
                continue;
            }
            if (f == "type") {
                char* tail = nullptr;
                const long t = strtol(value.c_str(), &tail, 10);
                if (tail && *tail == 0 && t >= -1 && t <= 2) {
                    type[n] = int(t);
                    continue;
                }
            }
        }
        return fail(PKC_E_CONFIG, "configure: line " + std::to_string(line_no) + " '" + line +
                                      "': not a key this core takes");
    }
    // A drive's type, or none when it isn't fitted. The host's kFloppyType* are WinUAE's
    // floppy<n>type numbers (0 3.5" DD, 1 3.5" HD, 2 5.25" SD).
    int drives = 0;
    bool any = false;
    for (int n = 0; n < 4; n++) {
        if (enabled[n] < 0 && type[n] < 0) {
            continue;
        }
        any = true;
        const int t = enabled[n] == 0 ? -1 : (type[n] < 0 ? 0 : type[n]);
        g_drive_fitted[n] = t >= 0 ? 1 : 0;
        drive_text += "floppy" + std::to_string(n) + "type=" + std::to_string(t) + "\n";
        if (t >= 0) {
            drives = n + 1;
        }
    }
    if (any) {
        drive_text = "; Peekaboo's core: the drives (peekaboo.drive.*)\n" + drive_text +
                     "nr_floppies=" + std::to_string(drives) + "\n";
    }
    return PKC_OK;
}

// The configuration file: the head, the floppies inserted or ejected since configure (before the
// first run), and what the core needs last.
// The machine's field rate before WinUAE has worked it out (vblank_hz, when its thread starts):
// a non-interlaced field, PAL 313 lines of 227 colour clocks, NTSC 263 of 227.5. The host paces
// the machine by the rate it reads before the first frame, and the core's sound is made at this
// rate (883 frames a PAL field at 44.1 kHz): 50 would run the machine 0.16% fast.
const double kPalFps = double(CHIPSET_CLOCK_PAL) / (313.0 * 227.0);
const double kNtscFps = double(CHIPSET_CLOCK_NTSC) / (263.0 * 227.5);
double g_nominal_fps = kPalFps;

double nominal_fps(const std::string& text)
{
    bool ntsc = false;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(at, end - at);
        at = end + 1;
        size_t k = 0;
        while (k < line.size() && isspace((unsigned char)line[k])) {
            k++;
        }
        if (line.compare(k, 5, "ntsc=") == 0) {
            const std::string v = line.substr(k + 5);
            ntsc = v.compare(0, 4, "true") == 0 || v.compare(0, 3, "yes") == 0 || v == "1";
        }
    }
    return ntsc ? kNtscFps : kPalFps;
}

PkcStatus write_config(void)
{
    std::string text = g_config_head;
    bool any = false;
    for (int n = 0; n < 4; n++) {
        if (!g_floppy[n].set) {
            continue;
        }
        if (!any) {
            text += "; Peekaboo's core: media_* before the first run\n";
            any = true;
        }
        text += "floppy" + std::to_string(n) + "=" + g_floppy[n].path + "\n";
        text += "floppy" + std::to_string(n) + "wp=" + (g_floppy[n].wp ? "true" : "false") + "\n";
    }
    if (g_cd.set) {
        text += "; Peekaboo's core: CD0 before the first run\n";
        text += "cdimage0=" + (g_cd.path.empty() ? std::string() : "\"" + g_cd.path + "\",") + "\n";
    }
    if (pkl_clipboard_sharing()) {
        text += "; Peekaboo's core: clipboard sharing, run by the boot ROM\n";
        text += "clipboard_sharing=true\nboot_rom_uae=full\n";
    } else if (pkl_bartman_force_boot_rom()) {
        text += "; Peekaboo's core: the boot ROM, for Bartman's uaelib calls\n";
        text += "boot_rom_uae=full\n";
    }
    text += "; Peekaboo's core: the host paces the machine\n";
    text += "warp=true\n";
    if (!write_text(g_config_path, text)) {
        return fail(PKC_E_IO, "configure: can't write " + g_config_path);
    }
    return PKC_OK;
}

PkcStatus api_configure(PkcCore* core, const char* uae_text)
{
    if (PkcStatus s = check(core, "configure"); s != PKC_OK) {
        return s;
    }
    if (!uae_text) {
        // No machine. Once one has run, only destroy() takes it down.
        if (g_started) {
            return fail(PKC_E_STATE, "configure: a machine has run; destroy the core to take it "
                                     "down");
        }
        g_configured = false;
        return PKC_OK;
    }
    // A floppy line may be an IPF, which WinUAE opens as the machine starts.
    pkl_caps_preload();
    if (g_started) {
        return fail(PKC_E_STATE, "configure: a machine already exists; destroy the core and "
                                 "reload the library to build another");
    }
    std::string host_text;
    std::string drive_text;
    for (int n = 0; n < 4; n++) {
        g_floppy[n] = FloppyLine{};
        g_host_floppy[n].clear();
        g_drive_fitted[n] = n == 0 ? 1 : -1;
        pkl_media_want_protection(n, -1);
    }
    g_cd = CdLine{};
    pkl_picture_reset();
    pkl_chipset_reset();
    if (PkcStatus s = translate_config(uae_text, host_text, drive_text); s != PKC_OK) {
        return s;
    }
    ensure_dir(g_save_dir);

    // F23: the files are named for this loaded image (the process and the image's own address),
    // so two images in one process, or two processes sharing a save directory, never share them.
    // destroy() removes them.
    char stem[64];
    snprintf(stem, sizeof(stem), "peekaboo_core_%ld_%llx", long(getpid()),
             (unsigned long long)uintptr_t(&g_core));

    // WinUAE's host settings (winuae.ini) live in the host's directory, never the user's own
    // WinUAE settings. The paths in it are where WinUAE looks for and writes files.
    const std::string ini = join(g_save_dir, (std::string(stem) + ".ini").c_str());
    g_ini_path = ini;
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
    // PuAE's analog joystick scale (its input_get_default_joystick: multiplier 100, offset 0;
    // WinUAE's defaults are 18 and -5) and no crosshair over the light pen's place (PuAE draws
    // none). The host's lines come after and win.
    text += "input.analog_joystick_multiplier=100\ninput.analog_joystick_offset=0\n";
    text += "lightpen_crosshair=false\n";
    text += host_text;
    text += drive_text;
    g_config_head = text;
    g_nominal_fps = nominal_fps(text);
    g_config_path = join(g_save_dir, (std::string(stem) + ".uae").c_str());
    g_state_path = join(g_save_dir, (std::string(stem) + ".uss").c_str());
    if (PkcStatus s = write_config(); s != PKC_OK) {
        return s;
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
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        for (PortHeld& held : g_port) {
            held = PortHeld{};
        }
        g_input_resend = true;
    }
    return PKC_OK;
}

PkcStatus api_run(PkcCore* core, const PkcRunRequest* request, PkcStop* stop)
{
    if (PkcStatus s = check(core, "run"); s != PKC_OK) {
        return s;
    }
    if (!request || !stop) {
        return fail(PKC_E_ARGUMENT, "run: no request or stop");
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "run: not configured");
    }
    if (pkl_cputest_on()) {
        return fail(PKC_E_STATE, "run: the CPU test mode is on (cputest_end first)");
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
    case PKC_UNTIL_ICOUNT:
        // Before the instruction at that position (rev.cpp); the run checks each instruction.
        if (request->count <= pkl_rev_icount()) {
            return fail(PKC_E_ARGUMENT, "run: ICOUNT is a position ahead of the machine");
        }
        g_target_frame = UINT64_MAX;
        break;
    default:
        return fail(PKC_E_UNSUPPORTED, "run: this `until` isn't implemented yet");
    }
    pkl_stops_until_icount(request->until == PKC_UNTIL_ICOUNT, request->count);
    g_until = request->until;
    // This run's stop record starts empty (PKC_RUN_STEP_OVER needs nothing: a debugger stop
    // parks inside debug(), and the instruction it stopped at runs when the machine goes on).
    g_stop.condition = 0;
    g_stop.cond_kind = 0;
    g_stop.fired = 0;
    g_stop.debug_break = 0;
    g_stop.frame_ended = 0;
    pkl_stops_before_run();

    std::unique_lock<std::mutex> lock(g_mutex);
    g_owner = Owner::Emulator;
    if (!g_started) {
        g_started = true;
        g_thread = std::thread(emulator_thread_main);
    } else {
        g_cv.notify_all();
    }
    g_cv.wait(lock, [] { return g_owner == Owner::Host; });
    const size_t n = std::min<size_t>(stop->size ? stop->size : sizeof(PkcStop), sizeof(PkcStop));
    memcpy(stop, &g_stop, n);
    stop->size = uint32_t(n);
    return PKC_OK;
}

PkcStatus api_request_stop(PkcCore* core)
{
    if (PkcStatus s = check(core, "request_stop"); s != PKC_OK) {
        return s;
    }
    g_stop_requested.store(true);
    return PKC_OK;
}

PkcStatus api_reset(PkcCore* core, uint32_t kind)
{
    if (PkcStatus s = check(core, "reset"); s != PKC_OK) {
        return s;
    }
    if (!g_started) {
        return fail(PKC_E_STATE, "reset: no machine");
    }
    {
        // What the host holds goes back in after the reset (WinUAE's reset clears the ports).
        std::lock_guard<std::mutex> lock(g_input_mutex);
        g_input_resend = true;
    }
    pkl_smc_forget(); // memory starts over: nothing has run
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

PkcStatus api_get_av_info(PkcCore* core, PkcAvInfo* info)
{
    if (PkcStatus s = check(core, "get_av_info"); s != PKC_OK) {
        return s;
    }
    if (!info) {
        return fail(PKC_E_ARGUMENT, "get_av_info: no info");
    }
    PkcAvInfo out{};
    out.size = sizeof(PkcAvInfo);
    out.fps = (g_started && vblank_hz > 0) ? double(vblank_hz) : g_nominal_fps;
    out.sample_rate = double(g_audio_rate);
    // PuAE's: the whole canvas (crop comes later, with PKC_EVENT_GEOMETRY) and a lores pixel as
    // wide as a line is tall, whatever the resolution (720/574 PAL, 720/484 NTSC).
    int w = 0, h = 0, max_w = 0, max_h = 0;
    pkl_picture_canvas(g_nominal_fps == kNtscFps, w, h, max_w, max_h, out.aspect);
    out.base_width = uint32_t(w);
    out.base_height = uint32_t(h);
    out.max_width = uint32_t(max_w);
    out.max_height = uint32_t(max_h);
    *info = out;
    return PKC_OK;
}

PkcStatus api_get_frame(PkcCore* core, PkcFrame* frame)
{
    if (PkcStatus s = check(core, "get_frame"); s != PKC_OK) {
        return s;
    }
    if (!frame) {
        return fail(PKC_E_ARGUMENT, "get_frame: no frame");
    }
    if (g_pixels.empty()) {
        return fail(PKC_E_STATE, "get_frame: no frame shown yet");
    }
    // Size-versioned: an older host's smaller PkcFrame gets what it has room for.
    PkcFrame out = g_frame;
    out.size = std::min<uint32_t>(frame->size ? frame->size : uint32_t(sizeof(PkcFrame)),
                                  uint32_t(sizeof(PkcFrame)));
    out.pixels = g_pixels.data();
    memcpy(frame, &out, out.size);
    return PKC_OK;
}

size_t api_read_audio(PkcCore* core, int16_t* buffer, size_t max_frames)
{
    if (check(core, "read_audio") != PKC_OK) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    if (!buffer) {
        return g_audio.size() / 2; // the frames waiting; none read
    }
    const size_t frames = std::min(max_frames, g_audio.size() / 2);
    std::copy(g_audio.begin(), g_audio.begin() + ptrdiff_t(frames * 2), buffer);
    g_audio.erase(g_audio.begin(), g_audio.begin() + ptrdiff_t(frames * 2));
    return frames;
}

size_t api_poll_events(PkcCore* core, PkcEvent* events, size_t cap)
{
    if (check(core, "poll_events") != PKC_OK || !events) {
        return 0;
    }
    return pkl_poll_events(events, cap);
}

PkcStatus api_push_input(PkcCore* core, const PkcInput* events, size_t count)
{
    if (PkcStatus s = check(core, "push_input"); s != PKC_OK) {
        return s;
    }
    if (!events && count) {
        return fail(PKC_E_ARGUMENT, "push_input: no events");
    }
    std::lock_guard<std::mutex> lock(g_input_mutex);
    // F22: a kind this core doesn't take is ignored, not refused, so the rest of the push still
    // arrives.
    for (size_t i = 0; i < count; i++) {
        const PkcInput& ev = events[i];
        switch (ev.kind) {
        case PKC_INPUT_KEY:
            g_input.push_back(ev);
            break;
        case PKC_INPUT_MOUSE:
            if (ev.port < 2) {
                g_port[ev.port].dx = ev.dx;
                g_port[ev.port].dy = ev.dy;
                g_port[ev.port].mouse_buttons = ev.buttons;
            }
            break;
        case PKC_INPUT_JOYSTICK:
            if (ev.port < 2) {
                g_port[ev.port].joy = ev.buttons;
            }
            break;
        case PKC_INPUT_ANALOG:
            // The left stick; the right one is PuAE's analog mouse, which this core hasn't.
            if (ev.port < 2 && ev.code < 2) {
                g_port[ev.port].axis[ev.code] = ev.value;
                g_port[ev.port].axis_pushed[ev.code] = true;
            }
            break;
        case PKC_INPUT_LIGHTPEN:
            if (ev.port == 1) {
                PortHeld& held = g_port[1];
                held.pen = ev.code == 1;
                held.pen_x = ev.x;
                held.pen_y = ev.y;
                held.pen_dx = ev.dx;
                held.pen_dy = ev.dy;
                held.pen_trigger = (ev.buttons & 1u) != 0;
            }
            break;
        default:
            break;
        }
    }
    return PKC_OK;
}

// ---- Not implemented yet: PKC_E_UNSUPPORTED -----------------------------------------------------

PkcStatus unsupported(const char* what)
{
    return fail(PKC_E_UNSUPPORTED, std::string(what) + ": not implemented yet");
}

PkcStatus api_get_config(PkcCore*, uint32_t, char*, size_t, size_t*) { return unsupported("get_config"); }
bool machine_built(void);

PkcStatus api_redraw(PkcCore* core)
{
    if (PkcStatus s = check(core, "redraw"); s != PKC_OK) {
        return s;
    }
    if (!machine_built() || g_pixels.empty()) {
        return fail(PKC_E_STATE, "redraw: no frame shown yet");
    }
    draw_denise_line_queue_flush(); // a stop through gdb_server_stop() skips debug_1's flush
    g_redraw = true;
    show_screen(0, 0);
    g_redraw = false;
    return PKC_OK;
}
// The machine as the host owns it: none yet (configured, not run: the file is still to be read),
// one (parked), or none at all.
enum class Machine { None, Pending, Running };
Machine machine_kind(void)
{
    if (!g_configured) {
        return Machine::None;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_exited) {
        return Machine::None;
    }
    return g_started ? Machine::Running : Machine::Pending;
}

// ---- apply_config -------------------------------------------------------------------------------

// One line of apply_config's text, checked before any is applied.
struct ApplyLine
{
    enum Kind { Plain, Port, DriveType, Picture, HostPort, Midi, Bridge } kind = Plain;
    std::string line;  // as given, for messages and the configuration
    std::string key;   // Plain: WinUAE's key; Picture: the peekaboo.picture.* key
    std::string value; // Plain, Picture: its value; Bridge: the drive's configuration
    int n = 0;         // Port, DriveType, Bridge: the port or the drive; Midi: the device
    PortDevice device = PortDevice::None;
    int type = 0; // DriveType: -1 none, 0-2 floppy<n>type
};

std::vector<std::string> g_apply_unknown; // plain keys WinUAE didn't take, logged once each

PkcStatus parse_apply_line(const std::string& raw, int line_no, ApplyLine& out)
{
    std::string line = raw;
    while (!line.empty() && isspace((unsigned char)line.back())) {
        line.pop_back();
    }
    size_t k = 0;
    while (k < line.size() && isspace((unsigned char)line[k])) {
        k++;
    }
    line = line.substr(k);
    out.line = line;
    const size_t eq = line.find('=');
    std::string key = line.substr(0, eq);
    while (!key.empty() && isspace((unsigned char)key.back())) {
        key.pop_back();
    }
    std::string value = eq == std::string::npos ? std::string() : line.substr(eq + 1);
    while (!value.empty() && isspace((unsigned char)value.front())) {
        value.erase(value.begin());
    }
    const std::string where = "apply_config: line " + std::to_string(line_no) + " '" + line + "'";
    if (key.compare(0, 17, "peekaboo.picture.") == 0) {
        std::string error;
        if (!pkl_picture_option(key, value, error, false)) {
            return fail(PKC_E_CONFIG, where + ": " + error);
        }
        out.kind = ApplyLine::Picture;
        out.key = key;
        out.value = value;
        return PKC_OK;
    }
    if (key.compare(0, 9, "peekaboo.") != 0) {
        if (key.empty() || eq == std::string::npos) {
            return fail(PKC_E_CONFIG, where + ": not a key=value line");
        }
        out.kind = ApplyLine::Plain;
        out.key = key;
        out.value = value;
        pkl_chipset_note(key, value); // agnusmodel= and the like (chipset.cpp)
        return PKC_OK;
    }
    if (key == "peekaboo.serial.port" || key == "peekaboo.parallel.output") {
        // The host's ends of the ports (PKC_CAP_HOST_PORTS): taken up at the next frame end.
        out.kind = ApplyLine::HostPort;
        out.key = key;
        out.value = value;
        return PKC_OK;
    }
#ifdef _WIN32
    if (key == "peekaboo.midi.out" || key == "peekaboo.midi.in") {
        // The host's MIDI devices by index (PKC_CAP_MIDI): out -2 none, -1 the system mapper;
        // in -1 none. PuAE's checks (PuaeCore.cpp).
        const bool is_out = key == "peekaboo.midi.out";
        char* end = nullptr;
        const long device = strtol(value.c_str(), &end, 10);
        if (value.empty() || *end != '\0' || device < (is_out ? -2 : -1) || device > 0xFFFF) {
            return fail(PKC_E_CONFIG, where + ": not a MIDI device");
        }
        out.kind = ApplyLine::Midi;
        out.key = key;
        out.n = int(device);
        return PKC_OK;
    }
#endif
    int n = -1;
    char field[32] = {};
    if (sscanf(key.c_str(), "peekaboo.port.%d.%31s", &n, field) == 2 && n >= 0 && n < 2 &&
        std::string(field) == "device") {
        out.kind = ApplyLine::Port;
        out.n = n;
        if (value == "none") {
            out.device = PortDevice::None;
        } else if (value == "joystick") {
            out.device = PortDevice::Joystick;
        } else if (value == "cd32") {
            out.device = PortDevice::Cd32;
        } else if (value == "analog") {
            out.device = PortDevice::Analog;
        } else if ((value == "lightpen" || value == "lightgun") && n == 1) {
            // The Amiga's light pen input is port 1's (PuAE's too).
            out.device = value == "lightpen" ? PortDevice::LightPen : PortDevice::LightGun;
        } else if (value == "lightpen" || value == "lightgun") {
            return fail(PKC_E_CONFIG, where + ": a light pen goes in port 1");
        } else {
            return fail(PKC_E_CONFIG, where + ": not a port device");
        }
        return PKC_OK;
    }
    if (sscanf(key.c_str(), "peekaboo.drive.%d.%31s", &n, field) == 2 && n >= 0 && n < 4) {
        const std::string f = field;
        char* tail = nullptr;
        const long t = strtol(value.c_str(), &tail, 10);
        if (f == "type" && !value.empty() && tail && *tail == 0 && t >= -1 && t <= 2) {
            out.kind = ApplyLine::DriveType;
            out.n = n;
            out.type = int(t);
            return PKC_OK;
        }
        if (f == "bridge") {
            // A live drive (FloppyBridge) in the drive: its configuration, empty for none. Taken
            // with no machine, as PuAE takes it (bridge.cpp).
            if (!pkl_bridge_available()) {
                return fail(PKC_E_UNSUPPORTED, where + ": this build has no live drives");
            }
            if (!pkl_bridge_config_fits(value)) {
                return fail(PKC_E_CONFIG, where + ": the core refused drive " + std::to_string(n) +
                                              "'s live-drive configuration (too long)");
            }
            out.kind = ApplyLine::Bridge;
            out.n = n;
            out.value = value;
            return PKC_OK;
        }
        if (f == "enabled" && (value == "0" || value == "1")) {
            out.kind = ApplyLine::DriveType;
            out.n = n;
            // Enabled without a type is a 3.5" DD drive, as configure has it.
            out.type = value == "1" ? std::max(0, int(currprefs.floppyslots[n].dfxtype)) : -1;
            return PKC_OK;
        }
    }
    return fail(PKC_E_CONFIG, where + ": not a key this core takes");
}

// The memory, the ROM and the chipset: WinUAE builds them at a hard reset, not live.
bool needs_reset(void)
{
    const uae_prefs& c = currprefs;
    const uae_prefs& n = changed_prefs;
    if (c.chipmem.size != n.chipmem.size || c.bogomem.size != n.bogomem.size ||
        c.mbresmem_low.size != n.mbresmem_low.size ||
        c.mbresmem_high.size != n.mbresmem_high.size || c.chipset_mask != n.chipset_mask ||
        strcmp(c.romfile, n.romfile) != 0 || strcmp(c.romextfile, n.romextfile) != 0) {
        return true;
    }
    for (int i = 0; i < MAX_RAM_BOARDS; i++) {
        if (c.fastmem[i].size != n.fastmem[i].size || c.z3fastmem[i].size != n.z3fastmem[i].size) {
            return true;
        }
    }
    return false;
}

PkcStatus api_apply_config(PkcCore* core, const char* uae_lines, PkcApplyResult* result)
{
    if (PkcStatus s = check(core, "apply_config"); s != PKC_OK) {
        return s;
    }
    if (!uae_lines) {
        return fail(PKC_E_ARGUMENT, "apply_config: no text");
    }
    if (result && result->size >= sizeof(PkcApplyResult)) {
        result->flags = 0;
    }
    // Every line is checked before any is applied: a refused line changes nothing.
    std::vector<ApplyLine> lines;
    int line_no = 0;
    for (const char* p = uae_lines; *p;) {
        const char* end = strchr(p, '\n');
        const std::string raw = end ? std::string(p, size_t(end - p)) : std::string(p);
        p = end ? end + 1 : p + raw.size();
        line_no++;
        size_t k = 0;
        while (k < raw.size() && isspace((unsigned char)raw[k])) {
            k++;
        }
        if (k == raw.size() || raw[k] == ';' || raw[k] == '#') {
            continue;
        }
        ApplyLine line;
        if (PkcStatus s = parse_apply_line(raw, line_no, line); s != PKC_OK) {
            return s;
        }
        lines.push_back(std::move(line));
    }
    bool plain = false;
    bool drives = false;
    for (const ApplyLine& line : lines) {
        if (line.kind != ApplyLine::Port && line.kind != ApplyLine::Picture &&
            line.kind != ApplyLine::HostPort && line.kind != ApplyLine::Midi &&
            line.kind != ApplyLine::Bridge) {
            if (line.kind == ApplyLine::Plain) {
                plain = true;
            } else {
                drives = true;
            }
        }
    }
    // The port devices are the host's, whatever the machine; the rest needs one.
    const Machine machine = machine_kind();
    if ((plain || drives) && machine == Machine::None) {
        return fail(PKC_E_STATE, "apply_config: no machine; configure one first");
    }
    {
        std::lock_guard<std::mutex> lock(g_input_mutex);
        for (const ApplyLine& line : lines) {
            if (line.kind == ApplyLine::Port) {
                g_port_device[line.n] = line.device;
            }
        }
    }
    // The host's port ends are kept across machines, as PuAE keeps them while it is loaded.
    for (const ApplyLine& line : lines) {
        if (line.kind == ApplyLine::HostPort) {
            if (line.key == "peekaboo.serial.port") {
                peekaboo_serial_set_port(line.value.c_str());
            } else {
                peekaboo_parallel_set_output(line.value.c_str());
            }
        }
    }
    // The MIDI devices: PuAE takes both at once, a key not given keeping its last value.
    {
        static int midi_out = -2;
        static int midi_in = -1;
        bool midi = false;
        for (const ApplyLine& line : lines) {
            if (line.kind == ApplyLine::Midi) {
                (line.key == "peekaboo.midi.out" ? midi_out : midi_in) = line.n;
                midi = true;
            }
        }
        if (midi) {
            peekaboo_midi_set_devices(midi_out, midi_in);
        }
    }
    // A live drive opens or closes at the machine's next vertical blank (bridge.cpp).
    for (const ApplyLine& line : lines) {
        if (line.kind == ApplyLine::Bridge) {
            pkl_bridge_apply(line.n, line.value, machine == Machine::Running);
        }
    }
    // The picture (peekaboo.picture.*) is the core's own, read as each frame is shown.
    for (const ApplyLine& line : lines) {
        if (line.kind == ApplyLine::Picture) {
            std::string error;
            pkl_picture_option(line.key, line.value, error);
        }
    }
    if (!plain && !drives) {
        return PKC_OK;
    }
    if (machine == Machine::Pending) {
        // WinUAE reads the configuration when its thread starts: the lines go after the
        // host's, so they win.
        g_config_head += "; Peekaboo's core: apply_config before the first run\n";
        int fitted = -1;
        for (const ApplyLine& line : lines) {
            if (line.kind == ApplyLine::Plain) {
                g_config_head += line.key + "=" + line.value + "\n";
            } else if (line.kind == ApplyLine::DriveType) {
                g_config_head += "floppy" + std::to_string(line.n) + "type=" +
                                 std::to_string(line.type) + "\n";
                g_drive_fitted[line.n] = line.type >= 0 ? 1 : 0;
                fitted = 0;
            }
        }
        if (fitted == 0) {
            for (int n = 0; n < 4; n++) {
                if (g_drive_fitted[n] > 0) {
                    fitted = n + 1;
                }
            }
            g_config_head += "nr_floppies=" + std::to_string(std::max(fitted, 1)) + "\n";
        }
        return write_config();
    }
    // A running machine, stopped: WinUAE takes changed_prefs at the next frame end, as its own
    // settings window does (check_prefs_changed_*, DISK_vsync for the drives).
    for (const ApplyLine& line : lines) {
        if (line.kind == ApplyLine::DriveType) {
            changed_prefs.floppyslots[line.n].dfxtype = line.type;
            continue;
        }
        if (line.kind != ApplyLine::Plain) {
            continue;
        }
        TCHAR key[CONFIG_BLEN];
        TCHAR value[CONFIG_BLEN];
        snprintf(key, sizeof(key), "%s", line.key.c_str());
        snprintf(value, sizeof(value), "%s", line.value.c_str());
        if (!cfgfile_parse_option(&changed_prefs, key, value, 0)) {
            // F21: logged once by name, never refused (WinUAE's keys change between releases).
            if (std::find(g_apply_unknown.begin(), g_apply_unknown.end(), line.key) ==
                g_apply_unknown.end()) {
                g_apply_unknown.push_back(line.key);
                pkl_logf(PKC_LOG_WARN, "peekaboo_core: WinUAE doesn't take '%s' (ignored)\n",
                         line.key.c_str());
            }
        }
    }
    set_config_changed();
    if (result && result->size >= sizeof(PkcApplyResult) && needs_reset()) {
        result->flags |= PKC_APPLY_NEEDS_RESET;
    }
    return PKC_OK;
}

PkcStatus floppy_slot(PkcCore* core, uint32_t slot, const char* what)
{
    if (PkcStatus s = check(core, what); s != PKC_OK) {
        return s;
    }
    if (slot > PKC_MEDIA_DF0 + 3) {
        return fail(PKC_E_UNSUPPORTED, std::string(what) + ": only DF0-DF3 so far");
    }
    return PKC_OK;
}

std::string forward_slashes(const char* path)
{
    std::string out = path ? path : "";
    for (char& c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
    return out;
}

// CD0: the disc goes in at the machine's next vsync (WinUAE's blkdev_vsync, three seconds after
// the old one comes out), as PuAE's adm_cd_insert puts it in at its next configuration check.
PkcStatus cd_insert(const PkcMediaRequest* request)
{
    if (!request || !request->path) {
        return fail(PKC_E_ARGUMENT, "media_insert: no request or path");
    }
    switch (machine_kind()) {
    case Machine::Running:
        return pkl_cd_insert(request->path);
    case Machine::Pending:
        g_cd.set = true;
        g_cd.path = forward_slashes(request->path);
        return write_config();
    default:
        return fail(PKC_E_STATE, "media_insert: no machine");
    }
}

// PCMCIA: only a built machine has a slot or not (currprefs.cs_pcmcia). A card asked for
// before the first run goes in at its first frame end (a machine with no slot drops it).
PkcStatus pcmcia_slot(PkcCore* core, const char* what)
{
    if (PkcStatus s = check(core, what); s != PKC_OK) {
        return s;
    }
    if (machine_kind() == Machine::None) {
        return fail(PKC_E_STATE, std::string(what) + ": no machine");
    }
    return PKC_OK;
}

PkcStatus api_media_insert(PkcCore* core, uint32_t slot, const PkcMediaRequest* request)
{
    if (slot == PKC_MEDIA_PCMCIA) {
        if (PkcStatus s = pcmcia_slot(core, "media_insert"); s != PKC_OK) {
            return s;
        }
        return pkl_pcmcia_insert(request, machine_kind() == Machine::Running);
    }
    if (slot == PKC_MEDIA_CD0) {
        if (PkcStatus s = check(core, "media_insert"); s != PKC_OK) {
            return s;
        }
        return cd_insert(request);
    }
    if (PkcStatus s = floppy_slot(core, slot, "media_insert"); s != PKC_OK) {
        return s;
    }
    if (!request) {
        return fail(PKC_E_ARGUMENT, "media_insert: no request");
    }
    const int n = int(slot - PKC_MEDIA_DF0);
    switch (machine_kind()) {
    case Machine::Running:
        return pkl_media_insert(n, request->path, request->flags);
    case Machine::Pending: {
        if (g_drive_fitted[n] == 0) {
            return fail(PKC_E_STATE, "media_insert: the drive isn't fitted");
        }
        if (!(request->flags & PKC_MEDIA_REINSERT)) {
            if (const char* why = pkl_media_ipf_refusal(request->path)) {
                return fail(PKC_E_UNSUPPORTED, why);
            }
        }
        FloppyLine& f = g_floppy[n];
        if (!(request->flags & PKC_MEDIA_REINSERT)) {
            f.path = forward_slashes(request->path);
        } else if (!f.set) {
            f.path = g_host_floppy[n];
        }
        f.set = true;
        f.wp = (request->flags & PKC_MEDIA_WRITE_PROTECT) != 0;
        pkl_media_want_protection(n, f.wp ? 1 : 0);
        return write_config();
    }
    default:
        return fail(PKC_E_STATE, "media_insert: no machine");
    }
}

PkcStatus api_media_eject(PkcCore* core, uint32_t slot)
{
    if (slot == PKC_MEDIA_PCMCIA) {
        if (PkcStatus s = pcmcia_slot(core, "media_eject"); s != PKC_OK) {
            return s;
        }
        return pkl_pcmcia_eject(machine_kind() == Machine::Running);
    }
    if (slot == PKC_MEDIA_CD0) {
        if (PkcStatus s = check(core, "media_eject"); s != PKC_OK) {
            return s;
        }
        switch (machine_kind()) {
        case Machine::Running:
            return pkl_cd_eject();
        case Machine::Pending:
            g_cd.set = true;
            g_cd.path.clear();
            return write_config();
        default:
            return fail(PKC_E_STATE, "media_eject: no machine");
        }
    }
    if (PkcStatus s = floppy_slot(core, slot, "media_eject"); s != PKC_OK) {
        return s;
    }
    const int n = int(slot - PKC_MEDIA_DF0);
    switch (machine_kind()) {
    case Machine::Running:
        return pkl_media_eject(n);
    case Machine::Pending:
        g_floppy[n].set = true;
        g_floppy[n].path.clear();
        return write_config();
    default:
        return fail(PKC_E_STATE, "media_eject: no machine");
    }
}

PkcStatus api_media_get(PkcCore* core, uint32_t slot, PkcMediaInfo* info)
{
    if (PkcStatus s = slot == PKC_MEDIA_CD0 || slot == PKC_MEDIA_CARTRIDGE ||
                              slot == PKC_MEDIA_PCMCIA
                          ? check(core, "media_get")
                          : floppy_slot(core, slot, "media_get");
        s != PKC_OK) {
        return s;
    }
    if (!info) {
        return fail(PKC_E_ARGUMENT, "media_get: no info");
    }
    const uint32_t size = info->size ? info->size : uint32_t(sizeof(PkcMediaInfo));
    PkcMediaInfo out{};
    out.size = std::min<uint32_t>(size, uint32_t(sizeof(PkcMediaInfo)));
    const int n = int(slot - PKC_MEDIA_DF0);
    PkcStatus status = PKC_OK;
    const Machine kind = machine_kind();
    if (kind == Machine::None) {
        return fail(PKC_E_STATE, "media_get: no machine");
    }
    if (slot == PKC_MEDIA_PCMCIA) {
        // Before the first run: no machine, so no slot to report yet.
        if (kind == Machine::Running) {
            status = pkl_pcmcia_get(&out);
        }
    } else if (slot == PKC_MEDIA_CARTRIDGE) {
        // Mapped at power-on (memory_reset): none until the machine is built.
        out.slot_present = 1;
        out.kind = kind == Machine::Running ? uint32_t(peekaboo_cartridge_kind()) : 0;
        out.present = out.kind != 0 ? 1 : 0;
    } else if (slot == PKC_MEDIA_CD0) {
        if (kind == Machine::Running) {
            status = pkl_cd_get(&out);
        } else {
            // Pending: what media_insert asked for; the launch's own cdimage0 line isn't read.
            out.slot_present = 1;
            out.present = g_cd.set && !g_cd.path.empty() ? 1 : 0;
            snprintf(out.path, sizeof(out.path), "%s", g_cd.set ? g_cd.path.c_str() : "");
        }
    } else if (kind == Machine::Running) {
        status = pkl_media_get(n, &out);
    } else {
        // No machine yet: what the configuration will build.
        const std::string path = g_floppy[n].set ? g_floppy[n].path : g_host_floppy[n];
        out.slot_present = g_drive_fitted[n] > 0 ? 1 : 0;
        out.present = path.empty() ? 0 : 1;
        snprintf(out.path, sizeof(out.path), "%s", path.c_str());
        if (path.empty() || (g_floppy[n].set && g_floppy[n].wp)) {
            out.flags |= PKC_MEDIA_WRITE_PROTECT;
        }
    }
    memcpy(info, &out, out.size);
    return status;
}

PkcStatus api_media_set_flags(PkcCore* core, uint32_t slot, uint32_t flags)
{
    if (PkcStatus s = floppy_slot(core, slot, "media_set_flags"); s != PKC_OK) {
        return s;
    }
    const int n = int(slot - PKC_MEDIA_DF0);
    switch (machine_kind()) {
    case Machine::Running:
        return pkl_media_set_flags(n, flags);
    case Machine::Pending: {
        FloppyLine& f = g_floppy[n];
        if (!f.set) {
            f.set = true;
            f.path = g_host_floppy[n];
        }
        f.wp = (flags & PKC_MEDIA_WRITE_PROTECT) != 0;
        pkl_media_want_protection(n, f.wp ? 1 : 0);
        return write_config();
    }
    default:
        return fail(PKC_E_STATE, "media_set_flags: no machine");
    }
}

// A floppy track's sectors as the image stores them (F17 (a)), as PuAE's adm_read_disk_track and
// its adapter: read into a buffer of the largest track (22 sectors, HD) and report what came. It
// reads the image file of the drive the running machine has; the emulator thread is parked.
PkcStatus api_media_read_track(PkcCore* core, uint32_t slot, uint32_t track, void* buf, size_t cap,
                               size_t* needed)
{
    if (needed) {
        *needed = 0;
    }
    if (PkcStatus s = check(core, "media_read_track"); s != PKC_OK) {
        return s;
    }
    if (!buf && cap != 0) {
        return fail(PKC_E_ARGUMENT, "media_read_track: no buffer");
    }
    if (slot > PKC_MEDIA_DF0 + 3) {
        return fail(PKC_E_ARGUMENT, "media_read_track: floppies only");
    }
    if (machine_kind() != Machine::Running) {
        return fail(PKC_E_NOT_FOUND, "media_read_track: no machine, so no image in the drive");
    }
    constexpr int kLargestTrack = 22 * 512;
    uae_u8 whole[kLargestTrack];
    const int got = track > 0x7FFFFFFFu ? -1
                                        : peekaboo_disk_read_track(int(slot - PKC_MEDIA_DF0),
                                                                   int(track), whole, kLargestTrack);
    if (got < 0) {
        return fail(PKC_E_NOT_FOUND, "media_read_track: no image in the drive, or no such track");
    }
    if (needed) {
        *needed = size_t(got);
    }
    if (cap < size_t(got)) {
        return fail(PKC_E_BUFFER, "media_read_track: the buffer is smaller than the track");
    }
    if (got > 0) {
        memcpy(buf, whole, size_t(got));
    }
    return PKC_OK;
}
PkcStatus machine_stopped(PkcCore* core, const char* what)
{
    if (PkcStatus s = check(core, what); s != PKC_OK) {
        return s;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_started || g_exited) {
        return fail(PKC_E_STATE, std::string(what) + ": no machine");
    }
    return PKC_OK;
}

// Q5: the size is fixed for the configuration (WinUAE reads it when the machine starts): the RAM
// it fits plus room for the rest, saved uncompressed; a save is padded to it.
size_t state_bound()
{
    if (g_state_bound == 0) {
        g_state_bound = pkl_state_bound();
    }
    return g_state_bound;
}

PkcStatus api_state_size(PkcCore* core, size_t* size)
{
    if (PkcStatus s = machine_stopped(core, "state_size"); s != PKC_OK) {
        return s;
    }
    if (!size) {
        return fail(PKC_E_ARGUMENT, "state_size: no size");
    }
    *size = state_bound();
    return PKC_OK;
}

// A state into `out` (at least state_bound() bytes): the header, WinUAE's stream, Paula's block,
// zeros to the end. Emulator thread at a frame start, or the host at a stop. The stream goes
// straight into place. `zeros_from`, for a buffer written again and again (the frame-start
// capture), says where the last state written there ended, all zeros after it: only what of the
// last one this one doesn't cover is cleared, not the whole tail. It is moved to this one's end.
PkcStatus state_write(uint8_t* out, size_t size, const char* what, int start_hpos,
                      size_t* zeros_from = nullptr)
{
    std::string error;
    const size_t head = pkl_state_header_size();
    const size_t audio = pkl_sound_pending(nullptr, 0);
    size_t stream = 0;
    const size_t room = size > head + audio ? size - head - audio : 0;
    if (!pkl_state_capture(out + head, room, &stream, error)) {
        if (stream > room) {
            return fail(PKC_E_INTERNAL, std::string(what) + ": the state (" +
                                            std::to_string(head + stream + audio) +
                                            " bytes) is larger than state_size (" +
                                            std::to_string(size) + ")");
        }
        return fail(PKC_E_INTERNAL, std::string(what) + ": " + error);
    }
    const size_t used = head + stream + audio;
    pkl_state_write_header(out, stream, g_frames, audio, start_hpos);
    pkl_sound_pending(out + head + stream, audio);
    const size_t zero_end = zeros_from ? std::min(size, std::max(used, *zeros_from)) : size;
    if (zero_end > used) {
        memset(out + used, 0, zero_end - used);
    }
    if (zeros_from) {
        *zeros_from = used;
    }
    return PKC_OK;
}

PkcStatus api_state_save(PkcCore* core, void* buffer, size_t size)
{
    if (PkcStatus s = machine_stopped(core, "state_save"); s != PKC_OK) {
        return s;
    }
    if (!buffer) {
        return fail(PKC_E_ARGUMENT, "state_save: no buffer");
    }
    const size_t bound = state_bound();
    if (size < bound) {
        return fail(PKC_E_ARGUMENT, "state_save: the buffer is smaller than state_size");
    }
    if (PkcStatus s = state_write(static_cast<uint8_t*>(buffer), bound, "state_save", -1);
        s != PKC_OK) {
        return s;
    }
    memset(static_cast<uint8_t*>(buffer) + bound, 0, size - bound);
    return PKC_OK;
}

PkcStatus api_state_load(PkcCore* core, const void* buffer, size_t size)
{
    if (PkcStatus s = machine_stopped(core, "state_load"); s != PKC_OK) {
        return s;
    }
    if (!buffer) {
        return fail(PKC_E_ARGUMENT, "state_load: no state");
    }
    size_t stream = 0;
    size_t audio = 0;
    uint64_t frames = 0;
    int start_hpos = -1; // diagnostics only
    const uint8_t* bytes = static_cast<const uint8_t*>(buffer);
    if (size >= 16 && memcmp(buffer, "ASF ", 4) == 0) {
        // F76: a bare WinUAE stream, what a .uss holds (WinUAE's own, or another UAE's), is
        // restored as WinUAE restores it: no Paula block, no frame-start position and none of
        // this core's extras, so the write shadow starts empty, as after a reset. The frame
        // count goes on from this machine's: the stream has none.
        stream = size;
        frames = g_frames;
    } else {
        std::string error;
        if (!pkl_state_read_header(buffer, size, &stream, &frames, &audio, &start_hpos, error)) {
            return fail(PKC_E_ARGUMENT, "state_load: " + error);
        }
        bytes += pkl_state_header_size();
    }
    // WinUAE's restore reads a file.
    FILE* f = fopen(g_state_path.c_str(), "wb");
    if (!f) {
        return fail(PKC_E_IO, "state_load: can't write " + g_state_path);
    }
    const bool written = fwrite(bytes, 1, stream, f) == stream;
    if (fclose(f) != 0 || !written) {
        remove(g_state_path.c_str());
        return fail(PKC_E_IO, "state_load: can't write " + g_state_path);
    }
    g_restore_audio.assign(bytes + stream, bytes + stream + audio);
    g_restore_frames = frames;
    g_restore_failed = false;
    g_restore_waited = 0;
    {
        // The restore is a reset: WinUAE clears the ports.
        std::lock_guard<std::mutex> lock(g_input_mutex);
        g_input_resend = true;
    }
    savestate_initsave(g_state_path.c_str(), 2, 1, false);
    savestate_state = STATE_DORESTORE;
    g_restore_pending.store(true);
    uae_reset(0, 0);
    {
        std::unique_lock<std::mutex> lock(g_mutex);
        g_owner = Owner::Emulator;
        g_cv.notify_all();
        g_cv.wait(lock, [] { return g_owner == Owner::Host; });
    }
    remove(g_state_path.c_str());
    g_restore_audio.clear();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_exited) {
            return fail(PKC_E_STATE, "state_load: the machine has quit");
        }
    }
    if (g_restore_failed) {
        return fail(PKC_E_INTERNAL, "state_load: WinUAE didn't restore the state (the machine "
                                    "has been reset)");
    }
    if (start_hpos >= 0) {
        // F31: a frame-start capture is line 0 of the field after frame N, a few lines before the
        // stop that ended frame N (the frame end comes at the vertical sync). The host takes a
        // state as PuAE's is, the machine after frame N: run on to that stop, so that the next
        // run draws frame N + 1 whole. Its sound was handed over before the capture's stop, so
        // it goes, and frame N's picture can't be drawn again (WinUAE's drawing buffers aren't in
        // a state), so the one shown before the load stays.
        const std::vector<uint8_t> pixels = g_pixels;
        const PkcFrame frame = g_frame;
        const PkcDisplayGeometry geometry = g_geometry;
        // Frame N + 1 began at the capture, where the frame-start hook stamped it (it doesn't
        // run again for a frame begun before the restore): PKC_SNAP_FRAME_START says so, and
        // the host's first window after the load starts there, the run-on's records in it.
        {
            uint32_t now = uint32_t(get_cycles() / CYCLE_UNIT);
            const int past = vpos == 0 ? int(current_hpos()) - start_hpos : 0;
            g_frame_start.size = sizeof(PkcFrameStart);
            g_frame_start.cycle = past > 0 ? now - uint32_t(past) : now;
        }
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAME_END;
        PkcStop stop{};
        stop.size = sizeof(stop);
        const PkcStatus ran = api_run(core, &request, &stop);
        {
            std::lock_guard<std::mutex> lock(g_audio_mutex);
            g_audio.clear();
        }
        g_pixels = pixels;
        g_frame = frame;
        g_geometry = geometry;
        if (ran != PKC_OK) {
            return ran;
        }
    }
    // F31: the frame-start capture needs WinUAE's CPU tracer on at a frame start, and the
    // restore's replay of the CPU's instruction turned it off. Left to the frame-start hook, it
    // would come on at the next frame start and capture at the one after, so the frame after a
    // load would have no capture (the host falls back to a save at the stop, which lands on a
    // short run). On again here, at an instruction boundary, once the replay is done.
    if (g_capture_armed.load() && can_cpu_tracer() && !is_cpu_tracer()) {
        g_capture_traced = set_cpu_tracer(true) || g_capture_traced;
    }
    return PKC_OK;
}

PkcStatus api_read_memory(PkcCore* core, uint32_t space, uint32_t addr, void* buf, size_t len,
                          uint32_t flags)
{
    if (PkcStatus s = machine_stopped(core, "read_memory"); s != PKC_OK) {
        return s;
    }
    if (!buf && len) {
        return fail(PKC_E_ARGUMENT, "read_memory: no buffer");
    }
    return pkl_read_memory(space, addr, buf, len, flags);
}

PkcStatus api_write_memory(PkcCore* core, uint32_t space, uint32_t addr, const void* buf,
                           size_t len, uint32_t flags)
{
    if (PkcStatus s = machine_stopped(core, "write_memory"); s != PKC_OK) {
        return s;
    }
    if (!buf && len) {
        return fail(PKC_E_ARGUMENT, "write_memory: no buffer");
    }
    return pkl_write_memory(space, addr, buf, len, flags);
}

PkcStatus api_get_snapshot(PkcCore* core, uint32_t kind, uint32_t index, void* rec, size_t cap,
                           size_t* needed)
{
    if (PkcStatus s = check(core, "get_snapshot"); s != PKC_OK) {
        return s;
    }
    if (!rec && cap) {
        return fail(PKC_E_ARGUMENT, "get_snapshot: no buffer");
    }
    switch (kind) {
    case PKC_SNAP_MEMORY_MAP:
        (void)index;
        return pkl_memory_map(rec, cap, needed);
    case PKC_SNAP_COPPER:
        return pkl_copper_state(rec, cap, needed);
    case PKC_SNAP_CPU_WAIT_FRAME:
        // Index 0 the last whole frame, 1 the frame so far (cpuwait.cpp).
        return pkl_cpu_wait_frame(index, rec, cap, needed);
    case PKC_SNAP_DEBUG_GATE: // the word at $F0FF60 is read from the machine (bartman.cpp)
        if (!machine_built()) {
            return fail(PKC_E_STATE, "get_snapshot: no machine");
        }
        return pkl_bartman_gate(rec, cap, needed);
    case PKC_SNAP_DEBUG_RESOURCES: // Bartman's registry (bartman.cpp)
        return pkl_bartman_resources(rec, cap, needed);
    case PKC_SNAP_AUDIO_FILTER: // the LED filter and the model (paula.cpp)
        if (!machine_built()) {
            return fail(PKC_E_STATE, "get_snapshot: no machine");
        }
        return pkl_audio_filter(rec, cap, needed);
    case PKC_SNAP_FILESYSTEM_UNITS: // the units whose filesystem is up (media.cpp)
        if (!machine_built()) {
            return fail(PKC_E_STATE, "get_snapshot: no machine");
        }
        return pkl_filesystem_units(rec, cap, needed);
    case PKC_SNAP_RTG: // the RTG board and the mode on its screen (rtg.cpp, F53)
        if (!machine_built()) {
            return fail(PKC_E_STATE, "get_snapshot: no machine");
        }
        return pkl_rtg_state(rec, cap, needed);
    case PKC_SNAP_FAULT_LAST: // the last bus fault: address, PC, kind; the count (fault.cpp)
        return pkl_fault_last(rec, cap, needed);
    case PKC_SNAP_GUEST_DEBUG_NAME: // index the slot, + 0x100 for a counter's (guestdbg.cpp)
        return pkl_guestdbg_name(index, rec, cap, needed);
    case PKC_SNAP_FRAME_TIMING_SITES:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "get_snapshot: no such index");
        }
        return pkl_ft_sites(rec, cap, needed);
    case PKC_SNAP_INDEX_FRAME: // the last whole frame's colour indices (index.cpp)
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "get_snapshot: no such index");
        }
        if (PkcStatus s = machine_stopped(core, "get_snapshot"); s != PKC_OK) {
            return s;
        }
        return pkl_index_frame(rec, cap, needed);
    case PKC_SNAP_DMA_RECORD:
        // By pointer, valid until the next run, as PuAE's (dma.cpp).
        if (PkcStatus s = machine_stopped(core, "get_snapshot"); s != PKC_OK) {
            return s;
        }
        return pkl_dma_record(index, rec, cap, needed);
    case PKC_SNAP_DRIVE:
        return pkl_drive_snapshot(index, rec, cap, needed);
    case PKC_SNAP_DRIVE_BRIDGE: // a live drive's state, machine or not, as PuAE's (bridge.cpp)
        if (!pkl_bridge_available()) {
            return fail(PKC_E_UNSUPPORTED, "get_snapshot: this build has no live drives");
        }
        return pkl_bridge_snapshot(index, rec, cap, needed);
    case PKC_SNAP_DISPLAY_GEOMETRY: {
        if (g_pixels.empty()) {
            return fail(PKC_E_STATE, "get_snapshot: no frame shown yet");
        }
        if (needed) {
            *needed = sizeof(PkcDisplayGeometry);
        }
        if (!rec || cap < sizeof(PkcDisplayGeometry)) {
            return fail(PKC_E_ARGUMENT, "get_snapshot: the record is too small");
        }
        memcpy(rec, &g_geometry, sizeof(PkcDisplayGeometry));
        return PKC_OK;
    }
    case PKC_SNAP_HOSTIO: {
        // PuAE's struct adm_hostio_status, byte for byte (F13): hostio.cpp is its code.
        const int full = peekaboo_hostio_get_status(nullptr, 0);
        if (needed) {
            *needed = size_t(full);
        }
        if (!rec || cap < size_t(full)) {
            return fail(PKC_E_BUFFER, "get_snapshot: the record is too small");
        }
        peekaboo_hostio_get_status(rec, full);
        return PKC_OK;
    }
    case PKC_SNAP_BLITTER_VIS_STATS: {
        if (needed) {
            *needed = sizeof(PkcBlitterVisStats);
        }
        if (!rec || cap < sizeof(PkcBlitterVisStats)) {
            return fail(PKC_E_BUFFER, "get_snapshot: the record is too small");
        }
        PkcBlitterVisStats out{};
        out.size = sizeof(out);
        pkl_blitvis_stats(&out);
        memcpy(rec, &out, sizeof(out));
        return PKC_OK;
    }
    case PKC_SNAP_CLIPBOARD: {
        if (needed) {
            *needed = sizeof(PkcClipboardState);
        }
        if (!rec || cap < sizeof(PkcClipboardState)) {
            return fail(PKC_E_BUFFER, "get_snapshot: the record is too small");
        }
        PkcClipboardState out{};
        out.size = sizeof(PkcClipboardState);
        pkl_clipboard_state(&out);
        memcpy(rec, &out, sizeof(out));
        return PKC_OK;
    }
    case PKC_SNAP_FRAME_START: {
        if (needed) {
            *needed = sizeof(PkcFrameStart);
        }
        if (!rec || cap < sizeof(PkcFrameStart)) {
            return fail(PKC_E_BUFFER, "get_snapshot: the record is too small");
        }
        PkcFrameStart out = g_frame_start;
        out.size = sizeof(PkcFrameStart);
        memcpy(rec, &out, sizeof(out));
        return PKC_OK;
    }
    case PKC_SNAP_FRAME_START_CUSTOM: {
        // uint16_t[256]: index 0 the newest frame start, 1 the one before.
        if (index > 1) {
            return fail(PKC_E_ARGUMENT, "get_snapshot: frame start 0 or 1");
        }
        if (needed) {
            *needed = sizeof(g_fs_custom[0]);
        }
        if (!rec || cap < sizeof(g_fs_custom[0])) {
            return fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
        }
        if (int(index) >= g_fs_custom_seen) {
            return fail(PKC_E_NOT_FOUND, "get_snapshot: no such frame start yet");
        }
        memcpy(rec, g_fs_custom[index], sizeof(g_fs_custom[0]));
        return PKC_OK;
    }
    case PKC_SNAP_STOP_HIT: {
        PkcStatus status = PKC_OK;
        pkl_stop_hit(rec, cap, needed, &status);
        return status;
    }
    case PKC_SNAP_FRAME_START_STATE:
        // The savestate taken at the newest frame start (PKC_KNOB_STATE_CAPTURE arms it); its
        // PkcFrameStart::seq names it. Asked with cap 0 for the size.
        if (needed) {
            *needed = g_capture.size();
        }
        if (g_capture.empty()) {
            return fail(PKC_E_NOT_FOUND, "get_snapshot: no frame-start state captured");
        }
        if (!rec || cap < g_capture.size()) {
            return fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
        }
        memcpy(rec, g_capture.data(), g_capture.size());
        return PKC_OK;
    default:
        break;
    }
    // Group 1's records read the machine: only while the host owns it.
    PkcStatus status = PKC_OK;
    switch (kind) {
    case PKC_SNAP_CPU:
    case PKC_SNAP_CPU_EXT:
    case PKC_SNAP_CIA:
    case PKC_SNAP_CUSTOM:
    case PKC_SNAP_BEAM:
    case PKC_SNAP_MACHINE:
        if (PkcStatus s = machine_stopped(core, "get_snapshot"); s != PKC_OK) {
            return s;
        }
        pkl_debug_snapshot(kind, index, rec, cap, needed, &status);
        return status;
    default:
        return unsupported("get_snapshot (this kind)");
    }
}
PkcStatus api_set_register(PkcCore* core, uint32_t kind, uint32_t reg, uint32_t value)
{
    if (PkcStatus s = machine_stopped(core, "set_register"); s != PKC_OK) {
        return s;
    }
    return pkl_set_register(kind, reg, value);
}

PkcStatus api_disassemble(PkcCore* core, uint32_t addr, uint32_t count, PkcDisasmLine* lines,
                          uint32_t* written)
{
    if (written) {
        *written = 0;
    }
    if (PkcStatus s = machine_stopped(core, "disassemble"); s != PKC_OK) {
        return s;
    }
    if (!lines && count) {
        return fail(PKC_E_ARGUMENT, "disassemble: no lines");
    }
    return pkl_disassemble(addr, count, lines, written);
}

PkcStatus api_assemble(PkcCore* core, uint32_t addr, const char* text, uint16_t* words,
                       size_t cap, size_t* count)
{
    if (count) {
        *count = 0;
    }
    if (!text || !count || (!words && cap)) {
        return fail(PKC_E_ARGUMENT, "assemble: no text, count or words");
    }
    if (PkcStatus s = machine_stopped(core, "assemble"); s != PKC_OK) {
        return s;
    }
    return pkl_assemble(addr, text, words, cap, count);
}

PkcStatus api_debug_command(PkcCore* core, const char* command, char* out, size_t cap,
                            size_t* needed)
{
    if (needed) {
        *needed = 0;
    }
    if (!command || (!out && cap)) {
        return fail(PKC_E_ARGUMENT, "debug_command: no command or buffer");
    }
    if (PkcStatus s = check(core, "debug_command"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "debug_command: not configured");
    }
    const bool machine = machine_built();
    std::string own;
    if (pkl_console_command(command, own, machine)) {
        if (cap) {
            const size_t n = std::min(own.size(), cap - 1);
            memcpy(out, own.data(), n);
            out[n] = 0;
            if (needed) {
                *needed = n;
            }
        }
        return PKC_OK;
    }
    if (!machine) {
        return fail(PKC_E_STATE, "debug_command: the machine is built by the first run (until "
                                 "then only t, z, f, fi, fx and fu, which wait for it)");
    }
    return pkl_debug_command(command, out, cap, needed);
}

// Phase 2 group 2 (stops.cpp). The tables are written while the host owns the machine.
bool machine_built(void)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_started && !g_exited;
}

PkcStatus api_stop_add(PkcCore* core, const PkcStopCond* cond, uint32_t* id)
{
    if (PkcStatus s = check(core, "stop_add"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stop_add: not configured");
    }
    if (!cond || !id || cond->size < offsetof(PkcStopCond, expr)) {
        return fail(PKC_E_ARGUMENT, "stop_add: no condition or id");
    }
    return pkl_stop_add(cond, id, machine_built());
}

PkcStatus api_stop_remove(PkcCore* core, uint32_t id)
{
    if (PkcStatus s = check(core, "stop_remove"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stop_remove: not configured");
    }
    return pkl_stop_remove(id, machine_built());
}

PkcStatus api_stop_list(PkcCore* core, uint32_t* ids, PkcStopCond* conds, size_t cap,
                        size_t* count)
{
    if (PkcStatus s = check(core, "stop_list"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stop_list: not configured");
    }
    if (!count) {
        return fail(PKC_E_ARGUMENT, "stop_list: no count");
    }
    return pkl_stop_list(ids, conds, cap, count, machine_built());
}

PkcStatus api_stream_config(PkcCore* core, uint32_t kind, uint32_t index,
                            const PkcStreamConfig* config)
{
    if (PkcStatus s = check(core, "stream_config"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stream_config: not configured");
    }
    if (!config || config->size < sizeof(PkcStreamConfig)) {
        return fail(PKC_E_ARGUMENT, "stream_config: no config");
    }
    if (index != 0) {
        return fail(PKC_E_ARGUMENT, "stream_config: no such index");
    }
    switch (kind) {
    case PKC_STREAM_CPU_TRACE:
        return pkl_trace_enable((config->flags & PKC_STREAM_ENABLE) != 0);
    case PKC_STREAM_AUDIO: // every channel; off empties the rings
        pkl_audio_trace_enable((config->flags & PKC_STREAM_ENABLE) != 0);
        return PKC_OK;
    case PKC_STREAM_CHIPCHECK: // any time, as PuAE's adm_set_chipcheck
        pkl_chipcheck_enable((config->flags & PKC_STREAM_ENABLE) != 0);
        return PKC_OK;
    case PKC_STREAM_SMC: // off forgets what ran
        if (!machine_built()) {
            return fail(PKC_E_STATE, "stream_config: no machine");
        }
        return pkl_smc_enable((config->flags & PKC_STREAM_ENABLE) != 0);
    case PKC_STREAM_MEMWATCH:
        return PKC_OK; // a LOG watch records as it is added
    case PKC_STREAM_GUEST_DEBUG:
    case PKC_STREAM_BUS:
    case PKC_STREAM_CD:
        return PKC_OK; // always recorded, as PuAE records them
    case PKC_STREAM_FRAME_TIMING: // the timing mode while enabled; disabled is mode 0
        pkl_ft_set_mode((config->flags & PKC_STREAM_ENABLE) != 0 ? int(config->mode) : 0);
        return PKC_OK;
    case PKC_STREAM_CPU_WAIT:
        pkl_cpu_wait_enable((config->flags & PKC_STREAM_ENABLE) != 0);
        return PKC_OK;
    case PKC_STREAM_BLIT_VIS: // on again empties the map, as PuAE's
        pkl_blitvis_enable((config->flags & PKC_STREAM_ENABLE) != 0);
        return PKC_OK;
    case PKC_STREAM_BLIT:
        // The blits are always logged; PKC_STREAM_BLIT_DATA captures the words each writes.
        pkl_blit_data_enable((config->flags & PKC_STREAM_BLIT_DATA) != 0);
        return PKC_OK;
    case PKC_STREAM_REG_WRITE:
    case PKC_STREAM_IRQ:
    case PKC_STREAM_BPLPT:
    case PKC_STREAM_SPRPT:
    case PKC_STREAM_COPPER:
    case PKC_STREAM_IDLE:
    case PKC_STREAM_DISK_DMA:
    case PKC_STREAM_DISK_WRITE:
        return PKC_OK; // always recorded, as PuAE records them
    default:
        return unsupported("stream_config (this kind)");
    }
}

PkcStatus api_stream_read(PkcCore* core, uint32_t kind, uint32_t index, uint64_t* cursor,
                          void* records, size_t cap, PkcStreamInfo* info)
{
    if (PkcStatus s = check(core, "stream_read"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stream_read: not configured");
    }
    if (!cursor || (!records && cap)) {
        return fail(PKC_E_ARGUMENT, "stream_read: no cursor or records");
    }
    if (info && info->size < sizeof(PkcStreamInfo)) {
        return fail(PKC_E_ARGUMENT, "stream_read: info too small");
    }
    switch (kind) {
    case PKC_STREAM_CPU_TRACE:
        if (index > 1) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_trace_read(index, cursor, records, cap, info);
    case PKC_STREAM_AUDIO: // index = the channel
        return pkl_audio_trace_read(index, cursor, records, cap, info);
    case PKC_STREAM_SMC:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_smc_read(cursor, records, cap, info);
    case PKC_STREAM_CHIPCHECK:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_chipcheck_read(cursor, records, cap, info);
    case PKC_STREAM_CD:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_cdtrace_read(cursor, records, cap, info);
    case PKC_STREAM_DEBUG_DRAW:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_debug_draw_read(cursor, records, cap, info);
    case PKC_STREAM_BLIT_VIS:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_blitvis_read(cursor, records, cap, info);
    case PKC_STREAM_GUEST_DEBUG:
    case PKC_STREAM_FRAME_TIMING:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return kind == PKC_STREAM_GUEST_DEBUG ? pkl_guestdbg_read(cursor, records, cap, info)
                                              : pkl_ft_read(cursor, records, cap, info);
    case PKC_STREAM_MEMWATCH:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_watch_log_read(cursor, records, cap, info);
    case PKC_STREAM_REV_WRITES:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_rev_wlog_read(cursor, records, cap, info);
    case PKC_STREAM_CPU_WAIT:
        // No records: the data is PKC_SNAP_CPU_WAIT_FRAME, and `extra` the state.
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        if (info) {
            const uint32_t state = pkl_cpu_wait_state();
            info->record_size = 0;
            info->count = 0;
            info->flags = (state & 1) != 0 ? PKC_STREAM_CAPTURING : 0u;
            info->first = *cursor;
            info->next = *cursor;
            info->lost = 0;
            info->generation = 0;
            info->extra = state;
        }
        return PKC_OK;
    case PKC_STREAM_REG_WRITE:
    case PKC_STREAM_IRQ:
    case PKC_STREAM_BUS:
    case PKC_STREAM_BPLPT:
    case PKC_STREAM_SPRPT:
    case PKC_STREAM_BLIT:
    case PKC_STREAM_COPPER:
    case PKC_STREAM_IDLE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_events_read(kind, cursor, records, cap, info);
    case PKC_STREAM_DISK_DMA:
    case PKC_STREAM_DISK_WRITE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        return pkl_disklog_read(kind, cursor, records, cap, info);
    case PKC_STREAM_SERIAL_OUT: {
        // Bytes, drained: each is handed out once.
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "stream_read: no such index");
        }
        uint64_t first = 0, lost = 0;
        const int max = cap > 0x7FFFFFFF ? 0x7FFFFFFF : int(cap);
        const int n = peekaboo_serial_out_drain(static_cast<char*>(records), max, &first, &lost);
        *cursor = first + uint64_t(n);
        if (info) {
            info->record_size = 1;
            info->count = uint32_t(n);
            info->flags = lost ? PKC_STREAM_OVERFLOW : 0u;
            info->first = first;
            info->next = first + uint64_t(n);
            info->lost = lost;
            info->generation = 0;
            info->extra = 0;
        }
        return PKC_OK;
    }
    default:
        return unsupported("stream_read (this kind)");
    }
}

PkcStatus api_stream_clear(PkcCore* core, uint32_t kind, uint32_t index)
{
    if (PkcStatus s = check(core, "stream_clear"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "stream_clear: not configured");
    }
    if (index != 0) {
        return fail(PKC_E_ARGUMENT, "stream_clear: no such index");
    }
    switch (kind) {
    case PKC_STREAM_CPU_TRACE:
        pkl_trace_clear();
        return PKC_OK;
    case PKC_STREAM_AUDIO: // every channel
        pkl_audio_trace_clear();
        return PKC_OK;
    case PKC_STREAM_SMC: // the findings; what ran is kept
        pkl_smc_clear();
        return PKC_OK;
    case PKC_STREAM_CHIPCHECK:
        pkl_chipcheck_clear();
        return PKC_OK;
    case PKC_STREAM_CD:
        pkl_cdtrace_clear();
        return PKC_OK;
    case PKC_STREAM_DEBUG_DRAW:
        pkl_debug_draw_clear();
        return PKC_OK;
    case PKC_STREAM_BLIT_VIS:
        pkl_blitvis_clear();
        return PKC_OK;
    case PKC_STREAM_GUEST_DEBUG:
        pkl_guestdbg_clear();
        return PKC_OK;
    case PKC_STREAM_FRAME_TIMING:
        pkl_ft_clear();
        return PKC_OK;
    case PKC_STREAM_MEMWATCH:
        pkl_watch_log_clear();
        return PKC_OK;
    case PKC_STREAM_SERIAL_OUT:
        peekaboo_serial_out_clear();
        return PKC_OK;
    case PKC_STREAM_REG_WRITE:
    case PKC_STREAM_IRQ:
    case PKC_STREAM_BUS:
    case PKC_STREAM_BPLPT:
    case PKC_STREAM_SPRPT:
    case PKC_STREAM_BLIT:
    case PKC_STREAM_COPPER:
    case PKC_STREAM_IDLE:
        pkl_events_clear(kind);
        return PKC_OK;
    case PKC_STREAM_DISK_DMA: // the payload arena too
    case PKC_STREAM_DISK_WRITE:
        pkl_disklog_clear(kind);
        return PKC_OK;
    default:
        return unsupported("stream_clear (this kind)");
    }
}
PkcStatus api_stream_payload(PkcCore* core, uint32_t kind, uint64_t offset, void* buf,
                             size_t count, size_t* written)
{
    if (PkcStatus s = check(core, "stream_payload"); s != PKC_OK) {
        return s;
    }
    if (kind != PKC_STREAM_BLIT && kind != PKC_STREAM_DISK_DMA) {
        return unsupported("stream_payload (this kind)");
    }
    if (!buf && count) {
        return fail(PKC_E_ARGUMENT, "stream_payload: no buffer");
    }
    if (kind == PKC_STREAM_DISK_DMA) {
        const size_t n = pkl_disklog_payload(offset, buf, count); // bytes
        if (written) {
            *written = n;
        }
        return PKC_OK;
    }
    const size_t n = pkl_blit_data(offset, buf, count); // PkcBlitWord units
    if (written) {
        *written = n;
    }
    return PKC_OK;
}
// The sprite mask as debug_sprite_mask holds it: a sprite's two bits (its pair of planes in the
// collision and priority words). Bits 16 and up are the vs command's override of ECS Denise's
// superhires sprites 4 to 7, a hardware quirk, not a mask: they stay clear, so every sprite
// shown is upstream's default, 0xffff.
// PKC_KNOB_BPLCON1_SCROLL: BPLCON1's scroll used (the default) or seen as none, by both of
// WinUAE's ways to draw a line (drawing.cpp's and custom.cpp's hooks). A change is applied at the
// next frame end, on the emulator thread (g_bplcon1_dirty).
static bool g_bplcon1_scroll = true;
static std::atomic<bool> g_bplcon1_dirty{false};

} // namespace

// The hooks themselves are the upstream files' to call: outside the anonymous namespace.
PeekabooScope_bplcon1_scroll::PeekabooScope_bplcon1_scroll(unsigned short* bplcon1)
    : reg(bplcon1), kept(*bplcon1)
{
    if (!g_bplcon1_scroll) {
        *reg = 0;
    }
}

PeekabooScope_bplcon1_scroll::~PeekabooScope_bplcon1_scroll()
{
    *reg = kept;
}

void peekaboo_hook_bplcon1_line(unsigned short* bplcon1)
{
    if (!g_bplcon1_scroll) {
        *bplcon1 = 0;
    }
}

namespace {

static void bplcon1_frame_end(void)
{
    if (g_bplcon1_dirty.exchange(false)) {
        peekaboo_drawing_bplcon1_update();
    }
}

static uint32_t sprite_mask_bits(uint32_t mask)
{
    uint32_t bits = 0;
    for (int i = 0; i < 8; i++) {
        if (mask & (1u << i)) {
            bits |= 3u << (i * 2);
        }
    }
    return bits;
}

PkcStatus api_knob_set(PkcCore* core, uint32_t kind, uint32_t index, int64_t value)
{
    if (PkcStatus s = check(core, "knob_set"); s != PKC_OK) {
        return s;
    }
    switch (kind) {
    // Group 5: WinUAE's own masks, read as each line is drawn and each sample mixed; any thread,
    // machine or not, as PuAE's adm_set_* (which a new machine doesn't reset either).
    case PKC_KNOB_BITPLANE_MASK:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        debug_bpl_mask = int(value & 0xFF);
        debug_bpl_mask_one = 0;
        pkl_full_lines_update();
        return PKC_OK;
    case PKC_KNOB_SPRITE_MASK:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        debug_sprite_mask = sprite_mask_bits(uint32_t(value & 0xFF));
        return PKC_OK;
    case PKC_KNOB_AUDIO_CHANNEL_MASK:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        audio_channel_mask = int(value & 0x0F);
        return PKC_OK;
    case PKC_KNOB_BPLCON1_SCROLL:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        if (g_bplcon1_scroll != (value != 0)) {
            g_bplcon1_scroll = value != 0;
            g_bplcon1_dirty.store(true);
        }
        return PKC_OK;
    case PKC_KNOB_BLITTER_WRITES:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        peekaboo_blitter_writes_off = value == 0;
        return PKC_OK;
    case PKC_KNOB_RTC_FIXED: // any time: the host sets it at a machine's load
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_rtc_fixed_set(value);
        return PKC_OK;
    case PKC_KNOB_STATE_CAPTURE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        // Takes effect at the next frame start; off drops the capture held.
        g_capture_armed.store(value != 0);
        if (!value) {
            g_capture.clear();
            g_frame_start.icount = 0;
            g_frame_start.seq = 0;
        }
        return PKC_OK;
    case PKC_KNOB_DEBUG_DMA:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_dma_set(value);
        return PKC_OK;
    case PKC_KNOB_INDEX_CAPTURE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_index_set(value != 0);
        return PKC_OK;
    case PKC_KNOB_PALETTE_VIS:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_palette_vis_set(value != 0);
        return PKC_OK;
    case PKC_KNOB_REV_RING: // group 8 (rev.cpp): the PC ring, 2M positions, off by default
    case PKC_KNOB_REV_QUIET: // while the host replays history: no stops but the position's
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        if (kind == PKC_KNOB_REV_RING) {
            pkl_rev_set_ring(value != 0);
        } else {
            pkl_rev_set_quiet(value != 0);
        }
        return PKC_OK;
    case PKC_KNOB_GUEST_DEBUG_ARG: // index = the argument register (guestdbg.cpp)
        return pkl_guestdbg_set_arg(index, uint32_t(value));
    case PKC_KNOB_FORCE_BOOT_ROM:
        // The boot ROM, and with it uaelib at $F0FF60, in every machine from the next one built
        // (PuAE: from the next reset). A running machine takes it at its next hard reset.
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_bartman_set_force_boot_rom(value != 0);
        switch (machine_kind()) {
        case Machine::Pending:
            return write_config();
        case Machine::Running:
            if (value != 0) {
                changed_prefs.boot_rom = 3; // boot_rom_uae=full
            }
            return PKC_OK;
        default:
            return PKC_OK;
        }
    case PKC_KNOB_CLIPBOARD_SHARING:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set: no such index");
        }
        pkl_clipboard_set_sharing(value != 0);
        switch (machine_kind()) {
        case Machine::Pending:
            return write_config();
        case Machine::Running:
            changed_prefs.clipboard_sharing = value != 0;
            set_config_changed();
            return PKC_OK;
        default:
            return PKC_OK;
        }
    default:
        return unsupported("knob_set (this kind)");
    }
}

PkcStatus api_knob_get(PkcCore* core, uint32_t kind, uint32_t index, int64_t* value)
{
    if (PkcStatus s = check(core, "knob_get"); s != PKC_OK) {
        return s;
    }
    if (!value) {
        return fail(PKC_E_ARGUMENT, "knob_get: no value");
    }
    switch (kind) {
    case PKC_KNOB_BITPLANE_MASK:
    case PKC_KNOB_SPRITE_MASK:
    case PKC_KNOB_AUDIO_CHANNEL_MASK:
    case PKC_KNOB_BPLCON1_SCROLL:
    case PKC_KNOB_BLITTER_WRITES:
    case PKC_KNOB_RTC_FIXED:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        if (kind == PKC_KNOB_RTC_FIXED) {
            *value = peekaboo_rtc_fixed_base;
        } else if (kind == PKC_KNOB_BLITTER_WRITES) {
            *value = peekaboo_blitter_writes_off ? 0 : 1;
        } else if (kind == PKC_KNOB_BPLCON1_SCROLL) {
            *value = g_bplcon1_scroll ? 1 : 0;
        } else if (kind == PKC_KNOB_BITPLANE_MASK) {
            *value = debug_bpl_mask & 0xFF;
        } else if (kind == PKC_KNOB_AUDIO_CHANNEL_MASK) {
            *value = audio_channel_mask & 0x0F;
        } else {
            int64_t mask = 0;
            for (int i = 0; i < 8; i++) {
                if (debug_sprite_mask & (3u << (i * 2))) {
                    mask |= int64_t(1) << i;
                }
            }
            *value = mask;
        }
        return PKC_OK;
    case PKC_KNOB_STATE_CAPTURE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = g_capture_armed.load() ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_CLIPBOARD_SHARING:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = pkl_clipboard_sharing() ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_FORCE_BOOT_ROM:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = pkl_bartman_force_boot_rom() ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_DEBUG_DMA:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = pkl_dma_get();
        return PKC_OK;
    case PKC_KNOB_INDEX_CAPTURE:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = pkl_index_get() ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_PALETTE_VIS:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = pkl_palette_vis_get() ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_REV_RING:
    case PKC_KNOB_REV_QUIET:
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        *value = (kind == PKC_KNOB_REV_RING ? pkl_rev_ring_on() : pkl_rev_quiet()) ? 1 : 0;
        return PKC_OK;
    case PKC_KNOB_GUEST_DEBUG_ARG:
        return pkl_guestdbg_get_arg(index, value);
    case PKC_KNOB_PROTECT: // how many locks the table holds
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_get: no such index");
        }
        if (!machine_built()) {
            return fail(PKC_E_STATE, "knob_get: no machine");
        }
        *value = int64_t(pkl_protect_count());
        return PKC_OK;
    default:
        return unsupported("knob_get (this kind)");
    }
}
PkcStatus api_knob_set_block(PkcCore*, uint32_t kind, uint32_t index, const void* data, size_t len)
{
    if (kind != PKC_KNOB_PROTECT && kind != PKC_KNOB_FAULT_BUS && kind != PKC_KNOB_FAULT_DISK &&
        kind != PKC_KNOB_REV_WLOG && kind != PKC_KNOB_WATCH_EXT && kind != PKC_KNOB_COPPER_BLOCK &&
        kind != PKC_KNOB_BPLPTR_BLOCK) {
        return unsupported("knob_set_block (this kind)");
    }
    if (kind == PKC_KNOB_COPPER_BLOCK || kind == PKC_KNOB_BPLPTR_BLOCK) {
        // Any time, machine or not, as the masks (blocks.cpp).
        if (index != 0) {
            return fail(PKC_E_ARGUMENT, "knob_set_block: no such index");
        }
        if (!data || len < sizeof(PkcLineRange)) {
            return fail(PKC_E_ARGUMENT, "knob_set_block: a PkcLineRange");
        }
        PkcLineRange range{};
        memcpy(&range, data, sizeof(range));
        return pkl_blocks_set(kind, range);
    }
    if (kind == PKC_KNOB_WATCH_EXT) {
        // index = the watch slot; a PkcWatchExt (flags 0 clears it).
        if (!data || len < sizeof(PkcWatchExt)) {
            return fail(PKC_E_ARGUMENT, "knob_set_block: WATCH_EXT takes a PkcWatchExt");
        }
        if (!machine_built()) {
            return fail(PKC_E_STATE, "knob_set_block: no machine");
        }
        PkcWatchExt x{};
        memcpy(&x, data, sizeof(x));
        return pkl_watch_ext_set(index, x);
    }
    if (index != 0) {
        return fail(PKC_E_ARGUMENT, "knob_set_block: no such index");
    }
    if (len && !data) {
        return fail(PKC_E_ARGUMENT, "knob_set_block: no data");
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "knob_set_block: no machine");
    }
    if (kind == PKC_KNOB_FAULT_BUS) {
        return pkl_fault_bus_set(data, len);
    }
    if (kind == PKC_KNOB_FAULT_DISK) {
        return pkl_fault_disk_set(data, len);
    }
    if (kind == PKC_KNOB_REV_WLOG) {
        // A PkcAddrRange: a new window starts the log empty; hi <= lo turns it off.
        PkcAddrRange range{};
        if (len < offsetof(PkcAddrRange, hi) + sizeof(uint32_t)) {
            return fail(PKC_E_ARGUMENT, "knob_set_block: REV_WLOG takes a PkcAddrRange");
        }
        memcpy(&range, data, std::min(len, sizeof(range)));
        return pkl_rev_set_wlog(range.lo, range.hi);
    }
    return pkl_protect_set(data, len);
}
// The fault tables as armed, each rule with its hits; the disk table after its seed (fault.cpp).
PkcStatus api_knob_get_block(PkcCore*, uint32_t kind, uint32_t index, void* data, size_t cap,
                             size_t* needed)
{
    if (needed) {
        *needed = 0;
    }
    if (!needed || (!data && cap)) {
        return fail(PKC_E_ARGUMENT, "knob_get_block: no needed or data");
    }
    if (kind != PKC_KNOB_FAULT_BUS && kind != PKC_KNOB_FAULT_DISK && kind != PKC_KNOB_COPPER_BLOCK &&
        kind != PKC_KNOB_BPLPTR_BLOCK) {
        return unsupported("knob_get_block (this kind)");
    }
    if (index != 0) {
        return fail(PKC_E_ARGUMENT, "knob_get_block: no such index");
    }
    if (kind == PKC_KNOB_COPPER_BLOCK || kind == PKC_KNOB_BPLPTR_BLOCK) {
        *needed = sizeof(PkcLineRange);
        if (cap < sizeof(PkcLineRange)) {
            return fail(PKC_E_BUFFER, "knob_get_block: a PkcLineRange");
        }
        PkcLineRange range{};
        range.size = sizeof(range);
        pkl_blocks_get(kind, &range);
        memcpy(data, &range, sizeof(range));
        return PKC_OK;
    }
    return pkl_fault_get_block(kind == PKC_KNOB_FAULT_DISK, data, cap, needed);
}
// Group 8: a position is the instructions the CPU has run (rev.cpp). The host's thread, while it
// owns the machine.
PkcStatus api_rev_get_icount(PkcCore* core, uint64_t* icount)
{
    if (PkcStatus s = check(core, "rev_get_icount"); s != PKC_OK) {
        return s;
    }
    if (!icount) {
        return fail(PKC_E_ARGUMENT, "rev_get_icount: no icount");
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "rev_get_icount: no machine");
    }
    if (!pkl_rev_supported()) {
        return fail(PKC_E_UNSUPPORTED, pkl_rev_refusal("rev_get_icount"));
    }
    *icount = pkl_rev_icount();
    return PKC_OK;
}

PkcStatus api_rev_set_icount(PkcCore* core, uint64_t icount)
{
    if (PkcStatus s = check(core, "rev_set_icount"); s != PKC_OK) {
        return s;
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "rev_set_icount: no machine");
    }
    if (!pkl_rev_supported()) {
        return fail(PKC_E_UNSUPPORTED, pkl_rev_refusal("rev_set_icount"));
    }
    pkl_rev_set_icount(icount);
    return PKC_OK;
}

PkcStatus api_rev_ring_pc(PkcCore* core, uint64_t position, uint32_t* pc)
{
    if (PkcStatus s = check(core, "rev_ring_pc"); s != PKC_OK) {
        return s;
    }
    if (!pc) {
        return fail(PKC_E_ARGUMENT, "rev_ring_pc: no pc");
    }
    if (!pkl_rev_ring_pc(position, pc)) {
        return fail(PKC_E_NOT_FOUND, "rev_ring_pc: the ring doesn't hold that position");
    }
    return PKC_OK;
}

PkcStatus api_rev_ring_find(PkcCore* core, uint64_t from, uint64_t low, const uint32_t* pcs,
                            size_t count, uint64_t* found)
{
    if (PkcStatus s = check(core, "rev_ring_find"); s != PKC_OK) {
        return s;
    }
    if (!found || (count && !pcs)) {
        return fail(PKC_E_ARGUMENT, "rev_ring_find: no found or pcs");
    }
    if (!pkl_rev_ring_find(from, low, pcs, count, found)) {
        return fail(PKC_E_NOT_FOUND, "rev_ring_find: none of those PCs in the ring");
    }
    return PKC_OK;
}
PkcStatus api_action(PkcCore* core, uint32_t kind, const void*, size_t)
{
    if (PkcStatus s = check(core, "action"); s != PKC_OK) {
        return s;
    }
    if (kind == PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN && pkl_bridge_available()) {
        // Every live drive closed now, machine or not: a FloppyBridge worker thread holds its
        // serial port, and nothing in WinUAE's teardown stops it (bridge.cpp).
        pkl_bridge_shutdown();
        return PKC_OK;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "action: not configured");
    }
    switch (kind) {
    case PKC_ACTION_CANCEL_TRACE:
        pkl_cancel_trace();
        return PKC_OK;
    case PKC_ACTION_CLEAR_DEBUG_RESOURCES: // Bartman's registry emptied (bartman.cpp)
        pkl_bartman_clear();
        return PKC_OK;
    case PKC_ACTION_FREEZE:
        // The freeze button (WinUAE's AKS_FREEZEBUTTON): the cartridge takes the machine at the
        // next instruction boundary. Refused with none, or one already active.
        if (!machine_built()) {
            return fail(PKC_E_STATE, "action: no machine");
        }
        if (!action_replay_freeze()) {
            return fail(PKC_E_STATE, "action: no cartridge, or it is already active");
        }
        return PKC_OK;
    default:
        return unsupported("action (this kind)");
    }
}
// The host's clip waits for the Amiga half (the boot ROM's, once DOS is up) however early it
// comes; the guest's last one is kept until the next.
PkcStatus api_clipboard_put(PkcCore* core, uint32_t kind, const void* data, size_t len)
{
    if (PkcStatus s = check(core, "clipboard_put"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "clipboard_put: not configured");
    }
    return pkl_clipboard_put(kind, data, len);
}

PkcStatus api_clipboard_get(PkcCore* core, uint32_t kind, void* buf, size_t cap, size_t* needed)
{
    if (PkcStatus s = check(core, "clipboard_get"); s != PKC_OK) {
        return s;
    }
    if (!g_configured) {
        return fail(PKC_E_STATE, "clipboard_get: not configured");
    }
    return pkl_clipboard_get(kind, buf, cap, needed);
}
// The CPU test mode (cputest.cpp, PuAE's 1700, the finishing run's part D3): the machine parked.
PkcStatus api_cputest_begin(PkcCore* core)
{
    if (PkcStatus s = check(core, "cputest_begin"); s != PKC_OK) {
        return s;
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "cputest_begin: no machine");
    }
    return pkl_cputest_begin();
}
PkcStatus api_cputest_run(PkcCore* core, void* state, size_t state_size, const uint32_t* ram,
                          size_t ram_count, const uint32_t* read_addrs, uint8_t* read_out,
                          size_t read_count)
{
    if (PkcStatus s = check(core, "cputest_run"); s != PKC_OK) {
        return s;
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "cputest_run: no machine");
    }
    return pkl_cputest_run(state, state_size, ram, ram_count, read_addrs, read_out, read_count);
}
PkcStatus api_cputest_end(PkcCore* core)
{
    if (PkcStatus s = check(core, "cputest_end"); s != PKC_OK) {
        return s;
    }
    if (!machine_built()) {
        return fail(PKC_E_STATE, "cputest_end: no machine");
    }
    return pkl_cputest_end();
}
PkcStatus api_identify_rom(const char* path, const char* key_dir, PkcRomInfo* info)
{
    return pkl_identify_rom(path, key_dir, info);
}
PkcStatus api_extract_archive(const char* archive, const char* dest_dir)
{
    return pkl_extract_archive(archive, dest_dir);
}
PkcStatus api_drive_bridge_drivers(char* buf, size_t cap, size_t* needed)
{
    return pkl_bridge_list(false, buf, cap, needed);
}
PkcStatus api_drive_bridge_ports(char* buf, size_t cap, size_t* needed)
{
    return pkl_bridge_list(true, buf, cap, needed);
}
PkcStatus api_list_archive(const char* archive, char* buf, size_t cap, size_t* needed)
{
    return pkl_list_archive(archive, buf, cap, needed);
}
PkcStatus api_extract_archive_limit(const char* archive, const char* dest_dir, uint64_t max_bytes)
{
    return pkl_extract_archive_limit(archive, dest_dir, max_bytes);
}

const PkcApi g_api = {
    sizeof(PkcApi),
    PKC_ABI_MAJOR,
    PKC_ABI_MINOR,
    PEEKABOO_CORE_VERSION "+winuae-" PEEKABOO_WINUAE_VERSION "-" PEEKABOO_CORE_GIT,
    api_last_error,
    api_create,
    api_destroy,
    api_get_caps,
    api_configure,
    api_apply_config,
    api_get_config,
    api_reset,
    api_run,
    api_request_stop,
    api_get_av_info,
    api_get_frame,
    api_redraw,
    api_read_audio,
    api_poll_events,
    api_push_input,
    api_media_insert,
    api_media_eject,
    api_media_get,
    api_media_set_flags,
    api_media_read_track,
    api_state_size,
    api_state_save,
    api_state_load,
    api_read_memory,
    api_write_memory,
    api_get_snapshot,
    api_set_register,
    api_disassemble,
    api_assemble,
    api_debug_command,
    api_stop_add,
    api_stop_remove,
    api_stop_list,
    api_stream_config,
    api_stream_read,
    api_stream_clear,
    api_stream_payload,
    api_knob_set,
    api_knob_get,
    api_knob_set_block,
    api_knob_get_block,
    api_rev_get_icount,
    api_rev_set_icount,
    api_rev_ring_pc,
    api_rev_ring_find,
    api_action,
    api_clipboard_put,
    api_clipboard_get,
    api_cputest_begin,
    api_cputest_run,
    api_cputest_end,
    api_identify_rom,
    api_extract_archive,
    api_drive_bridge_drivers,
    api_drive_bridge_ports,
    api_list_archive,
    api_extract_archive_limit,
};

} // namespace

// ---- Called by od-peekaboo and the hooks --------------------------------------------------------

void pkl_log(int level, const char* text, size_t len)
{
    if (g_host.log) {
        g_host.log(g_host.user, uint32_t(level), text, len);
    }
}

void pkl_logf(int level, const char* format, ...)
{
    char text[1024];
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(text, sizeof(text), format, ap);
    va_end(ap);
    if (n > 0) {
        pkl_log(level, text, std::min(size_t(n), sizeof(text) - 1));
    }
}

PkcStatus pkl_fail(PkcStatus status, const char* text)
{
    return fail(status, text ? text : "");
}

extern int interlace_seen; // drawing.cpp

void pkl_frame_present(const struct unix_video_frame* frame)
{
    if (!frame || !frame->pixels || frame->width <= 0 || frame->height <= 0 || frame->pixbytes != 4) {
        return;
    }
    int ox = 0, oy = 0;
    get_custom_topedge(&ox, &oy, false);
    // get_custom_topedge() takes a row off a laced frame's edge for WinUAE's filters
    // (get_filter_compatibility_offset); the buffer's lines don't move.
    if (interlace_seen > 0) {
        oy++;
    }
    const int res = currprefs.gfx_resolution;
    const int vres = currprefs.gfx_vresolution;
    if (!g_redraw) {
        g_frame.frame = g_frames + 1; // the frame that is ending
    }
    g_frame.refresh_hz = float(vblank_hz);
    g_frame.format = PKC_PIXEL_XRGB8888;
    g_frame.flags = 0;
    g_geometry.size = sizeof(PkcDisplayGeometry);
    if (adisplays[0].picasso_on) {
        // An RTG screen: all of it, as the board shows it.
        const size_t row = size_t(frame->width) * 4;
        g_pixels.resize(row * size_t(frame->height));
        for (int y = 0; y < frame->height; y++) {
            memcpy(g_pixels.data() + size_t(y) * row,
                   frame->pixels + size_t(y) * size_t(frame->rowbytes), row);
        }
        g_geometry.full_w = frame->width;
        g_geometry.full_h = frame->height;
        g_geometry.crop_x = g_geometry.crop_y = 0;
        g_geometry.visible_left_border = g_geometry.frame_y_adjust = 0;
        g_frame.window_x = g_frame.window_y = 0;
        g_frame.pixel_shres = g_frame.line_rows = 1;
        g_frame.width = uint32_t(frame->width);
        g_frame.height = uint32_t(frame->height);
        g_frame.pitch = uint32_t(row);
        return;
    }
    // The picture PuAE would hand over (picture.cpp), cut from WinUAE's buffer: its first pixel
    // is beam position `ox` (pixels of 1 << res to a lores pixel) on row `oy` (rows of 1 << vres
    // to a line), and what lies outside it is black.
    static PklPicture last;
    PklPicture pic;
    if (g_redraw) {
        pic = last; // redraw: the window worked out when the last frame was shown
    } else {
        pkl_picture_frame(pic);
        if (pic.repeat && !g_pixels.empty()) {
            return; // PuAE's old_frame: the last picture again while a resolution change settles
        }
        last = pic;
    }
    const int wm = pic.width_multiplier;
    const int wmu = 1 << res;
    const int rpl = pic.rows_per_line;
    const int rows = 1 << vres;
    const int cw = pic.width, ch = pic.height;
    const size_t row = size_t(cw) * 4;
    // Each pixel written once, the black outside WinUAE's buffer with the rest: the whole
    // picture zeroed and then copied over was two passes a frame.
    g_pixels.resize(row * size_t(ch));
    const bool same = wm == wmu && rpl == rows;
    for (int y = 0; y < ch; y++) {
        const int sy = ((pic.top_line * rpl + pic.top_row + y) * rows) / rpl - oy;
        uint8_t* dst = g_pixels.data() + size_t(y) * row;
        if (sy < 0 || sy >= frame->height) {
            memset(dst, 0, row);
            continue;
        }
        const uint8_t* src = frame->pixels + size_t(sy) * size_t(frame->rowbytes);
        if (same) {
            const int sx = pic.left - ox;
            const int x0 = std::clamp(-sx, 0, cw);
            const int x1 = std::clamp(frame->width - sx, x0, cw);
            memset(dst, 0, size_t(x0) * 4);
            if (x1 > x0) {
                memcpy(dst + size_t(x0) * 4, src + size_t(sx + x0) * 4, size_t(x1 - x0) * 4);
            }
            memset(dst + size_t(x1) * 4, 0, size_t(cw - x1) * 4);
            continue;
        }
        // WinUAE's buffer is still at the old resolution (the change lands at its next frame).
        for (int x = 0; x < cw; x++) {
            const int sx = ((pic.left + x) * wmu) / wm - ox;
            if (sx >= 0 && sx < frame->width) {
                memcpy(dst + size_t(x) * 4, src + size_t(sx) * 4, 4);
            } else {
                memset(dst + size_t(x) * 4, 0, 4);
            }
        }
    }
    // The host maps the picture with PuAE's geometry (AmigaScreenMap: origin = (crop_x +
    // visible_left_border) / pixels a lores pixel, line = frame_y_adjust + crop_y / rows a line).
    g_geometry.full_w = pic.full_w;
    g_geometry.full_h = pic.full_h;
    g_geometry.crop_x = pic.crop_x;
    g_geometry.crop_y = pic.crop_y;
    g_geometry.visible_left_border = pic.vlb;
    g_geometry.frame_y_adjust = pic.ya;
    g_pen_frame.valid = true;
    g_pen_frame.pic = pic;
    g_pen_frame.ox = ox;
    g_pen_frame.oy = oy;
    g_pen_frame.res = res;
    g_pen_frame.vres = vres;
    g_frame.window_x = uint32_t((pic.left << RES_MAX) / wm);
    g_frame.window_y = uint32_t(pic.top_line + pic.top_row / rpl);
    g_frame.pixel_shres = uint32_t((1 << RES_MAX) / wm);
    g_frame.line_rows = uint32_t(rpl);
    g_frame.width = uint32_t(cw);
    g_frame.height = uint32_t(ch);
    g_frame.pitch = uint32_t(row);
}

void pkl_frame_window(PkcFrame* out)
{
    *out = g_frame;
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

// Parked inside debug(), at an instruction boundary; otherwise at a frame end, where a cycle-exact
// CPU is mid-instruction.
static bool g_parked_in_debugger = false;

bool pkl_quit_requested(void)
{
    return g_quit.load();
}

bool pkl_restore_pending(void)
{
    return g_restore_pending.load();
}

// stops.cpp, inside debug(): WinUAE's debugger stopped the machine. It waits here, inside
// debug(), until the next run.
void pkl_park_stop(uint32_t reason, uint32_t condition, uint32_t cond_kind, uint32_t fired,
                   uint32_t debug_break)
{
    g_stop.condition = condition;
    g_stop.cond_kind = cond_kind;
    g_stop.fired = fired;
    g_stop.debug_break = debug_break;
    g_parked_in_debugger = true;
    park(reason);
    g_parked_in_debugger = false;
}

bool pkl_parked_in_debugger(void)
{
    return g_parked_in_debugger;
}

// serial.cpp's serdatcopy: each word the Amiga sends (PKC_STREAM_SERIAL_OUT).
void peekaboo_hook_serial_out(int c)
{
    peekaboo_serial_out_push(c);
}

void peekaboo_hook_frame_end(void)
{
    pkl_rev_frame_end(); // the position's base moves up, so the 32-bit counters never wrap
    if (g_frame_start_icount_pending) {
        // The capture at this frame's start loads to here (F31): its position.
        g_frame_start_icount_pending = false;
        g_frame_start.icount = pkl_rev_icount();
    }
    g_frames++;
    g_stop.frame_ended = 1;
    pkl_stops_frame_end();
    pkl_media_keep_disks();
    pkl_media_hold_protection();
    pkl_bridge_frame_end(); // a live drive given before the first run (bridge.cpp)
    pkl_pcmcia_frame_end();
    pkl_hostio_frame_end();
    bplcon1_frame_end();
    if (peekaboo_blitvis_on) {
        pkl_blitvis_frame_end(); // the frame's tagged pixels become its spans
    }
    if (peekaboo_index_on) {
        pkl_index_frame_end(); // the frame fetched is the index frame's last whole one
    }
    pkl_full_lines_update(); // a configure may have put the display optimisations back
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
    if (g_restore_pending.load()) {
        // A load waits for WinUAE's restore, at the reset that follows this frame end. Three
        // frame ends without it: WinUAE didn't take the state (restore_state() logs why).
        if (++g_restore_waited < 3) {
            return;
        }
        g_restore_pending.store(false);
        g_restore_failed = true;
        park(PKC_STOP_REQUESTED);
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

// Line 0 has begun (custom.cpp's vsync_do, WinUAE's own save point; a cycle-exact CPU is mid-
// instruction). With the capture armed, a state is taken here each frame. The CPU tracer is
// switched on first and the capture starts a frame later: the instruction in flight when it went
// on wasn't recorded.
void peekaboo_hook_frame_start(void)
{
    pkl_cpu_wait_frame_start(); // the frame's CPU waits kept whole (cpuwait.cpp)
    pkl_guestdbg_install();     // the guest debug banks, if a reset or a remap took them
    pkl_copper_frame_start();   // the copper starts the frame in COP1
    // PuAE's 0440: line 0's colour clock, every frame (the capture's seq names a capture alone).
    g_frame_start.size = sizeof(PkcFrameStart);
    g_frame_start.cycle = uint32_t(get_cycles() / CYCLE_UNIT);
    // PuAE's 1410: the custom registers as last written, the set/clear ones as they stand, at
    // this frame start and the one before (get_register_state replays a frame's writes on it).
    memcpy(g_fs_custom[1], g_fs_custom[0], sizeof(g_fs_custom[0]));
    for (int i = 0; i < 256; i++) {
        g_fs_custom[0][i] = custom_storage[i].value;
    }
    g_fs_custom[0][0x096 >> 1] = dmacon;
    g_fs_custom[0][0x09a >> 1] = intena;
    g_fs_custom[0][0x09c >> 1] = intreq;
    g_fs_custom[0][0x09e >> 1] = adkcon;
    if (g_fs_custom_seen < 2) {
        g_fs_custom_seen++;
    }
    if (!g_capture_armed.load()) {
        if (g_capture_traced) {
            set_cpu_tracer(false);
            g_capture_traced = false;
        }
        return;
    }
    if (can_cpu_tracer() && !is_cpu_tracer()) {
        // Off: armed just now, or a restore's replay has finished with it (while the replay runs
        // it refuses, cpu_tracer -1). The capture starts at the next frame start.
        g_capture_traced = set_cpu_tracer(true);
        return;
    }
    if (const size_t bound = state_bound(); g_capture.size() != bound) {
        g_capture.assign(bound, 0);
        g_capture_zeros_from = 0;
    }
    if (state_write(g_capture.data(), g_capture.size(), "frame-start capture", int(current_hpos()),
                    &g_capture_zeros_from) != PKC_OK) {
        g_capture.clear();
        return;
    }
    g_frame_start.icount = 0;
    g_frame_start.seq = ++g_capture_seq;
    g_frame_start_icount_pending = true;
}

// A savestate is in and the CPU hasn't started on it (m68k_go's reset path). A load hands the
// machine back here: the frame count is the save's, Paula's block the save's, and what was queued
// for read_audio belongs to the timeline left behind.
void peekaboo_hook_state_restored(void)
{
    pkl_guestdbg_install(); // the restore mapped the memory again
    if (!g_restore_pending.exchange(false)) {
        return;
    }
    pkl_smc_forget(); // another memory: nothing of it has run
    g_frames = g_restore_frames;
    // F24: WinUAE's restore (custom_reset) puts the beam at the end of the last line, hpos 0, and
    // runs line 0's start again; a frame-start state was taken inside line 0's hsync handler. On
    // a cycle-exact 68000 the CPU then comes out two colour clocks ahead of the beam and one of
    // the events. Measured (the finishing run's part B4): the beam one colour clock on alone,
    // then one with the CPU held, and a beam-racing boot block draws the run's 50 frames after a
    // load (0 of 50 with neither, 36 with the beam alone). The cycle-exact 68020 the same (phase
    // 5's B1, once a restore keeps its prefetch pipeline): its A1200 replays of a frame-start
    // state are the live run at frames 120 and 150, where before 2 and 0 of 4 were. The CPU's
    // colour clock is spent past the CPU tracer's playback, which would count it against the
    // instruction it replays. The 68030 and later are not measured (WinUAE has no tracer there).
    if (currprefs.cpu_model <= 68020 && currprefs.cpu_cycle_exact) {
        peekaboo_custom_beam_on(1);
        peekaboo_cpu_hold_cycles(CYCLE_UNIT);
    }
    pkl_sound_set_pending(g_restore_audio.data(), g_restore_audio.size());
    // The capture held is of the timeline left behind; the next is taken once the tracer is back.
    g_capture.clear();
    g_frame_start.icount = 0;
    g_frame_start.seq = 0;
    g_frame_start_icount_pending = false;
    pkl_media_forget();
    {
        std::lock_guard<std::mutex> lock(g_audio_mutex);
        g_audio.clear();
    }
    park(PKC_STOP_REQUESTED);
}

extern "C" PKC_EXPORT const PkcApi* peekaboo_core_get_api(uint32_t abi_major)
{
    if (abi_major != PKC_ABI_MAJOR) {
        return nullptr;
    }
    return &g_api;
}
