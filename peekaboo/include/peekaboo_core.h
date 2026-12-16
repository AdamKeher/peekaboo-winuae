/*
 * peekaboo_core.h - the interface between Peekaboo and its emulator core.
 *
 * ABI major 0: may change in any way until 1.0. Design and rationale: private/docs/core-api.md,
 * which also maps every call of the PuAE interface (retro_*, adm_*) onto this one.
 *
 * Rules (see core-api.md for the reasons):
 *  - C ABI. Fixed-width integers; every struct passed on its own starts with uint32_t size, set by
 *    whoever fills it in, and only grows at the end. Arrays of records are read by the stride the
 *    call reports (PkcStreamInfo::record_size and friends), so a record can grow too.
 *  - The library has one export, peekaboo_core_get_api(). create() makes a PkcCore, the handle
 *    every other call takes first (services excepted). A core says in PkcCaps whether it allows
 *    more than one PkcCore per loaded library; WinUAE doesn't (its state is global), so a host that
 *    wants two machines loads two copies of the library.
 *  - The host calls from one thread. Every call needs the machine stopped (between run() calls)
 *    except request_stop() and push_input(), which any thread may use. The core may call
 *    PkcHost::log from any thread. Services need no PkcCore and are safe on any thread.
 *  - Emulated time advances only inside run(). A cold boot is the same every time.
 *  - The caller provides buffers. A call that fills a variable-sized buffer takes its capacity and
 *    a `needed` out-parameter, and returns PKC_E_BUFFER with `needed` set when it is too small.
 *  - Pointers the core returns stay valid until the next run(), configure() or destroy(), unless
 *    the call's comment says otherwise. The one standing exception is PKC_SNAP_MEMORY_MAP, whose
 *    pointers into emulated memory stay valid until the next configure() or destroy().
 *  - Unsupported is explicit: a core returns PKC_E_UNSUPPORTED for what it can't do, and
 *    get_caps() says so up front, so the host can grey the UI out.
 *
 * Configuration text is WinUAE's .uae format: key=value lines. Keys starting "peekaboo." are
 * defined by this interface for things .uae can't say (see core-api.md, "Configuration keys");
 * a core that doesn't know one returns PKC_E_CONFIG naming it.
 */
#ifndef PEEKABOO_CORE_H
#define PEEKABOO_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PKC_ABI_MAJOR 0
#define PKC_ABI_MINOR 7

#if defined(PKC_BUILDING_CORE)
#if defined(_WIN32)
#define PKC_EXPORT __declspec(dllexport)
#else
#define PKC_EXPORT __attribute__((visibility("default")))
#endif
#else
#define PKC_EXPORT
#endif

typedef struct PkcCore PkcCore; /* one emulated machine; opaque */

/* ---- Status ---------------------------------------------------------------------------------- */

typedef int32_t PkcStatus;
enum {
    PKC_OK = 0,
    PKC_E_UNSUPPORTED = 1, /* this core can't do it; get_caps() says so up front */
    PKC_E_STATE = 2,       /* not now: no machine yet, or the machine is running */
    PKC_E_ARGUMENT = 3,
    PKC_E_IO = 4,
    PKC_E_CONFIG = 5, /* configuration text rejected; last_error() says which line */
    PKC_E_INTERNAL = 6,
    PKC_E_BUFFER = 7,    /* the buffer is too small; `needed` says how big it must be */
    PKC_E_NOT_FOUND = 8, /* no such id, slot or record */
    PKC_E_PARSE = 9,     /* text that doesn't parse (assemble; ABI 0.5) */
};

/* ---- What the host gives the core ------------------------------------------------------------ */

enum { PKC_LOG_DEBUG = 0, PKC_LOG_INFO = 1, PKC_LOG_WARN = 2, PKC_LOG_ERROR = 3 };

typedef struct PkcHost
{
    uint32_t size;
    void* user;
    /* Log text from the core, any thread, not NUL-terminated. May be NULL. */
    void (*log)(void* user, uint32_t level, const char* text, size_t len);
    const char* system_dir; /* ROMs and other data the core looks for */
    const char* save_dir;   /* where the core may write (NVRAM, flash, temporary configuration) */
    uint32_t audio_rate;    /* Hz; 0 = the core's default */
} PkcHost;

/* ---- What a core can do ---------------------------------------------------------------------- */

enum {
    PKC_CAP_RECONFIGURE = 1u << 0,    /* configure() replaces a machine in place */
    PKC_CAP_MULTI_INSTANCE = 1u << 1, /* more than one PkcCore per loaded library */
    PKC_CAP_STATE = 1u << 2,          /* state_* */
    PKC_CAP_REDRAW = 1u << 3,         /* redraw() */
    PKC_CAP_REVERSE = 1u << 4,        /* rev_* */
    PKC_CAP_DEBUG_COMMAND = 1u << 5,  /* debug_command() */
    PKC_CAP_ASSEMBLE = 1u << 6,
    PKC_CAP_CLIPBOARD = 1u << 7,
    PKC_CAP_CPUTEST = 1u << 8,
    PKC_CAP_MEDIA_FLAGS = 1u << 9, /* media_set_flags on the floppies (ABI 0.4) */
    /* peekaboo.drive.<n>.type in apply_config: a running machine's drive type (ABI 0.4) */
    PKC_CAP_DRIVE_TYPES = 1u << 10,
    /* peekaboo.drive.<n>.bridge in apply_config: a live drive (FloppyBridge) (ABI 0.4) */
    PKC_CAP_DRIVE_BRIDGES = 1u << 11,
    /* stream_config(BLIT, PKC_STREAM_BLIT_DATA) and the BLIT payload (ABI 0.4) */
    PKC_CAP_BLIT_DATA = 1u << 12,
    /* peekaboo.serial.port and peekaboo.parallel.output in apply_config (ABI 0.4) */
    PKC_CAP_HOST_PORTS = 1u << 13,
    /* peekaboo.midi.out and peekaboo.midi.in in apply_config (ABI 0.4) */
    PKC_CAP_MIDI = 1u << 14,
    /* run's PKC_RUN_STEP_OVER resumes over the stop of the core's own debugger (ABI 0.5) */
    PKC_CAP_STEP_OVER = 1u << 15,
    /* The services this library has, said up front; a service needs no PkcCore to be called, and
     * one the library lacks answers PKC_E_UNSUPPORTED (ABI 0.5). */
    PKC_CAP_IDENTIFY_ROM = 1u << 16,
    PKC_CAP_EXTRACT_ARCHIVE = 1u << 17,
    PKC_CAP_WHDLOAD = 1u << 18,
    /* clipboard_put / clipboard_get take PKC_CLIP_IFF as well as text (ABI 0.5) */
    PKC_CAP_CLIPBOARD_IFF = 1u << 19,
};

/* Hardware the core can build, for options the host offers only when the core has them. */
enum {
    PKC_FEATURE_BSDSOCKET = 1u << 0,
    PKC_FEATURE_A2065 = 1u << 1,
    PKC_FEATURE_SOUND_BOARD = 1u << 2,
    PKC_FEATURE_CARTRIDGE = 1u << 3,
    PKC_FEATURE_FLOPPY_BRIDGE = 1u << 4,
    PKC_FEATURE_PCMCIA = 1u << 5,
    PKC_FEATURE_RTG_BOARD = 1u << 6,
    PKC_FEATURE_CD = 1u << 7,
};

/* Each mask has bit N set when kind N (PKC_UNTIL_*, PKC_COND_*, ...) is supported. */
typedef struct PkcCaps
{
    uint32_t size;
    uint32_t flags;    /* PKC_CAP_* */
    uint32_t features; /* PKC_FEATURE_* */
    uint32_t until_mask;
    uint32_t input_mask;
    uint32_t media_mask;
    uint32_t space_mask;
    uint32_t event_mask; /* bit n = PKC_EVENT_* n, for the kinds poll_events can give */
    uint64_t cond_mask;
    uint64_t snapshot_mask;
    uint64_t stream_mask;
    uint64_t knob_mask;
    uint64_t action_mask;
} PkcCaps;

/* ---- Lifecycle and configuration ------------------------------------------------------------- */

enum { PKC_RESET_HARD = 1, PKC_RESET_SOFT = 2, PKC_RESET_KEYBOARD = 3 };

enum {
    PKC_APPLY_NEEDS_RESET = 1u << 0, /* some lines take effect only after a reset */
    PKC_APPLY_REBUILT = 1u << 1,     /* the core rebuilt the machine to apply them */
};

typedef struct PkcApplyResult
{
    uint32_t size;
    uint32_t flags; /* PKC_APPLY_* */
} PkcApplyResult;

enum {
    PKC_CONFIG_EFFECTIVE = 1, /* the machine as built, as .uae text */
};

/* ---- Running --------------------------------------------------------------------------------- */

enum {
    PKC_UNTIL_FRAME_END = 1,    /* the end of the current frame */
    PKC_UNTIL_FRAMES = 2,       /* count frame ends */
    PKC_UNTIL_CYCLES = 3,       /* count colour clocks */
    PKC_UNTIL_INSTRUCTIONS = 4, /* count CPU instructions */
    PKC_UNTIL_BEAM = 5,         /* vpos, hpos */
    PKC_UNTIL_ICOUNT = 6,       /* absolute instruction count (reverse execution) */
    PKC_UNTIL_STOP_ONLY = 7,    /* only a stop condition or request_stop() ends the run */
};

enum {
    PKC_RUN_NO_RENDER = 1u << 0, /* catch-up frames: emulate, skip drawing */
    PKC_RUN_NO_AUDIO = 1u << 1,
    PKC_RUN_IGNORE_STOPS = 1u << 2,
    /* Resume from a debugger stop: the instruction at the stop PC runs without firing the
     * condition that stopped there again. */
    PKC_RUN_STEP_OVER = 1u << 3,
};

typedef struct PkcRunRequest
{
    uint32_t size;
    uint32_t until; /* PKC_UNTIL_* */
    uint64_t count; /* frames, colour clocks, instructions or icount, by `until` */
    uint32_t vpos, hpos;
    uint32_t flags; /* PKC_RUN_* */
} PkcRunRequest;

enum {
    PKC_STOP_UNTIL = 1,     /* the request's `until` was reached */
    PKC_STOP_CONDITION = 2, /* a stop condition fired; PkcStop::condition says which */
    PKC_STOP_REQUESTED = 3, /* request_stop() */
    PKC_STOP_DEBUGGER = 4,  /* the core's own debugger took the machine (debug_command, console) */
    PKC_STOP_QUIT = 5,      /* the emulated machine asked to quit */
    PKC_STOP_ERROR = 6,
};

typedef struct PkcStop
{
    uint32_t size;
    uint32_t reason;    /* PKC_STOP_* */
    uint32_t condition; /* id from stop_add() when reason is PKC_STOP_CONDITION */
    uint32_t vpos, hpos;
    uint32_t pc;
    uint64_t frame;       /* frames completed since the machine was built */
    uint64_t cycle;       /* colour clocks since the machine was built */
    uint64_t icount;      /* instructions since the machine was built */
    uint32_t cond_kind;   /* PKC_COND_* of `condition` */
    uint32_t frame_ended; /* 1 when a frame ended during this run */
    /* ABI 0.4: bit n set when a PKC_COND_ kind n condition fired in this run; `condition` names
     * one of them, PKC_SNAP_STOP_HIT has the details of all. */
    uint32_t fired;
    /* ABI 0.4: 1 when the core's debugger stopped the machine in this run - a breakpoint, a
     * watchpoint, a trace. PuAE also raises it for every condition but INSTRUCTIONS. */
    uint32_t debug_break;
} PkcStop;

/* ---- Output, read after run() ---------------------------------------------------------------- */

enum {
    PKC_PIXEL_XRGB8888 = 1, /* uint32_t 0x00RRGGBB per pixel (the high byte is undefined) */
    PKC_PIXEL_RGB565 = 2,
    PKC_PIXEL_0RGB1555 = 3,
};

enum {
    PKC_FRAME_INTERLACED = 1u << 0,
    PKC_FRAME_LONG_FIELD = 1u << 1,
    PKC_FRAME_RTG = 1u << 2,
    PKC_FRAME_NTSC = 1u << 3,
    /* No new picture since the last one: the core repeated its frame. `pixels` may be NULL. */
    PKC_FRAME_REPEAT = 1u << 4,
};

/* The picture the last run() or redraw() produced. The pixels are the core's, valid until the
 * next run(), redraw(), configure() or destroy(). */
typedef struct PkcFrame
{
    uint32_t size;
    const void* pixels;
    uint32_t width, height;
    uint32_t pitch;  /* bytes per row */
    uint32_t format; /* PKC_PIXEL_* */
    uint32_t flags;  /* PKC_FRAME_* */
    uint64_t frame;  /* PkcStop::frame of the run that drew it */
    float refresh_hz;
    /* ABI 0.7: the display window, where the picture sits on the beam. Pixel (0, 0) is
     * horizontal position window_x of line window_y, window_x in super-hires pixels (four a lores
     * pixel, eight a colour clock); a pixel is pixel_shres super-hires pixels wide (1 super-hires,
     * 2 hires, 4 lores) and a line is line_rows rows tall (2 line-doubled). pixel_shres 0: the
     * core doesn't say here (PKC_SNAP_DISPLAY_GEOMETRY may). */
    int32_t window_x, window_y;
    uint32_t pixel_shres, line_rows;
} PkcFrame;

/* The machine's timing and picture bounds; changes only with configure(). */
typedef struct PkcAvInfo
{
    uint32_t size;
    double fps;
    double sample_rate;
    uint32_t base_width, base_height;
    uint32_t max_width, max_height;
    float aspect; /* display aspect of the whole frame; 0 = width / height */
} PkcAvInfo;

/* Small events since the last poll_events(). Text is the core's, valid until the next run(). */
enum {
    PKC_EVENT_LED = 1, /* index = PKC_LED_*; value 0 = off, else on (PKC_LED_HD: 1 read, 2 write) */
    PKC_EVENT_DRIVE_TRACK = 2,   /* index = drive; value = track (cylinder * 2 + side) */
    PKC_EVENT_DRIVE_MOTOR = 3,   /* index = drive; value = 1 on, 0 off */
    PKC_EVENT_DRIVE_WRITE = 4,   /* index = drive; value = track written */
    PKC_EVENT_HD_ACTIVITY = 5,   /* index = unit; value = 1 read, 2 write; x = how many */
    PKC_EVENT_MESSAGE = 6,       /* text; value = how many frames to show it */
    PKC_EVENT_MEDIA_CHANGED = 7, /* index = PKC_MEDIA_* slot */
    PKC_EVENT_CONFIG_CHANGED = 8,
    PKC_EVENT_GEOMETRY = 9, /* the picture changed shape: x = width, y = height */
};

enum {
    PKC_LED_POWER = 0,
    PKC_LED_DF0 = 1, /* DF0-DF3 = 1-4 */
    PKC_LED_HD = 5,
    PKC_LED_CD = 6,
};

typedef struct PkcEvent
{
    uint32_t size;
    uint32_t kind; /* PKC_EVENT_* */
    uint32_t index;
    int32_t value;
    int32_t x, y;
    const char* text;
} PkcEvent;

/* ---- Input, pushed before run() -------------------------------------------------------------- */

/* Key events are edges, applied in push order; the rest is state that holds until pushed again.
 * `host_code` (ABI 0.3) carries the host's own code beside the Amiga one, for a core whose front
 * end is keyed on it (the PuAE adapter: libretro's RetroKey and RetroPad ids, so PuAE's hotkeys
 * and mapper see what they always saw). Other cores ignore it; 0 = none, and the core works from
 * the Amiga code. */
enum {
    /* code = Amiga raw keycode (PKC_KEY_NONE: the host key has none, F12 say); value = 1 down,
     * 0 up; host_code = the host's key */
    PKC_INPUT_KEY = 1,
    /* port; dx, dy = the motion not taken yet, replacing what an earlier push left (a core takes
     * it in the next run; PuAE only when it reads the mouse, so some can be left for later);
     * buttons PKC_MOUSE_* */
    PKC_INPUT_MOUSE = 2,
    /* port (Amiga numbering); buttons = PKC_JOY_* held; host_code = the host's pad buttons held
     * (RetroPad: bit n = id n) */
    PKC_INPUT_JOYSTICK = 3,
    PKC_INPUT_ANALOG = 4, /* port; code = axis (0 x, 1 y, 2 right x, 3 right y); value */
    /* port; code 1 = a pen is on the port, 0 = none (the port's mouse is its own again); x, y =
     * the pen in pixels of a dx x dy picture (the frame the host last showed); buttons bit 0 =
     * trigger; value 1 = on screen */
    PKC_INPUT_LIGHTPEN = 5,
    PKC_INPUT_PADDLE = 6, /* port; code = paddle 0/1; value 0-255 */
    /* PuAE only, ignored by other cores: the host's keys held for this run (what libretro's
     * input_state answers). The HOST_KEYS events of one push together are the whole set and
     * replace the last one; host_code = a key, or 0 in an event that only says "this set". */
    PKC_INPUT_HOST_KEYS = 7,
};

enum {
    PKC_KEY_NONE = 0xFF, /* no Amiga key: raw codes are 0x00-0x7F */
};

enum {
    PKC_MOUSE_LEFT = 1u << 0,
    PKC_MOUSE_RIGHT = 1u << 1,
    PKC_MOUSE_MIDDLE = 1u << 2,
};

enum {
    PKC_JOY_UP = 1u << 0,
    PKC_JOY_DOWN = 1u << 1,
    PKC_JOY_LEFT = 1u << 2,
    PKC_JOY_RIGHT = 1u << 3,
    PKC_JOY_FIRE1 = 1u << 4, /* red */
    PKC_JOY_FIRE2 = 1u << 5, /* blue */
    PKC_JOY_FIRE3 = 1u << 6, /* middle; CD32 green */
    PKC_JOY_YELLOW = 1u << 7,
    PKC_JOY_PLAY = 1u << 8,
    PKC_JOY_REWIND = 1u << 9,
    PKC_JOY_FORWARD = 1u << 10,
};

typedef struct PkcInput
{
    uint32_t size;
    uint32_t kind; /* PKC_INPUT_* */
    uint32_t port;
    uint32_t code;
    int32_t value;
    int32_t dx, dy;
    uint32_t buttons;
    int32_t x, y;
    uint32_t host_code; /* ABI 0.3 */
} PkcInput;

/* ---- Media ----------------------------------------------------------------------------------- */

enum {
    PKC_MEDIA_DF0 = 0, /* DF0-DF3 = 0-3 */
    PKC_MEDIA_CD0 = 8,
    PKC_MEDIA_PCMCIA = 12,
    PKC_MEDIA_CARTRIDGE = 13,
};

enum {
    PKC_MEDIA_WRITE_PROTECT = 1u << 0,
    PKC_MEDIA_READ_ONLY = 1u << 1, /* the image itself can't be written */
    /* media_insert, ABI 0.4: the disk that is in goes back in, unchanged - a disk change the guest
     * sees (after a write-protect change, say). PuAE doesn't grow its image list for it. */
    PKC_MEDIA_REINSERT = 1u << 2,
    /* media_get, ABI 0.4: the last insert into the slot failed. */
    PKC_MEDIA_INSERT_FAILED = 1u << 3,
    /* media_get, ABI 0.4, PCMCIA: the machine's memory map hides the card's memory (an SRAM card
     * where a Fast RAM board is mapped). */
    PKC_MEDIA_HIDDEN = 1u << 4,
    /* media_get, ABI 0.4, CD0: the drive's activity light is on. */
    PKC_MEDIA_ACTIVITY = 1u << 5,
};

enum {
    PKC_MEDIA_KIND_AUTO = 0,
    PKC_MEDIA_KIND_PCMCIA_SRAM = 1,
    PKC_MEDIA_KIND_PCMCIA_ATA = 2,
    PKC_MEDIA_KIND_PCMCIA_OTHER = 3, /* media_get: a card the core made itself */
};

/* media_get(PKC_MEDIA_CARTRIDGE)::kind (ABI 0.4); 0 = none. */
enum {
    PKC_CART_ACTION_REPLAY_1 = 1,
    PKC_CART_ACTION_REPLAY_2 = 2,
    PKC_CART_ACTION_REPLAY_3 = 3,
    PKC_CART_HRTMON = 4,
    PKC_CART_ACTION_REPLAY_1200 = 5,
    PKC_CART_SUPER_IV = 6,
};

typedef struct PkcMediaRequest
{
    uint32_t size;
    const char* path;
    uint32_t flags; /* PKC_MEDIA_WRITE_PROTECT, ... */
    uint32_t kind;  /* PKC_MEDIA_KIND_* */
} PkcMediaRequest;

typedef struct PkcMediaInfo
{
    uint32_t size;
    uint32_t present;    /* 1 when something is inserted */
    uint32_t flags;      /* PKC_MEDIA_* flags */
    uint32_t kind;       /* PKC_MEDIA_KIND_* */
    uint32_t drive_type; /* floppies: the drive as built (DRV_* of .uae floppyNtype) */
    uint32_t busy;       /* 1 an insert, 2 an eject still in progress */
    char path[1024];
    uint32_t slot_present; /* ABI 0.4: the machine has this slot (PCMCIA: the A600 and A1200) */
} PkcMediaInfo;

/* ---- Inspect --------------------------------------------------------------------------------- */

enum {
    PKC_SPACE_CPU = 0,    /* the 32-bit address space as the CPU sees it */
    PKC_SPACE_CUSTOM = 1, /* custom registers, offset 0x000-0x1FE */
    PKC_SPACE_CIA = 2,    /* offset = chip * 0x100 + register: CIA-A 0x000-0x00F, CIA-B 0x100- */
};

enum {
    PKC_MEM_PEEK =
        1u << 0, /* no side effects: never what a read-strobe or write-only register does */
    PKC_MEM_BUS = 1u << 1, /* read as the CPU would, side effects included */
};

enum { PKC_REG_CPU = 1, PKC_REG_CUSTOM = 2 };

/* CPU register numbers for set_register(PKC_REG_CPU): D0-D7 = 0-7, A0-A7 = 8-15. */
enum { PKC_CPU_PC = 16, PKC_CPU_SR = 17, PKC_CPU_USP = 18, PKC_CPU_ISP = 19, PKC_CPU_MSP = 20 };

typedef struct PkcDisasmLine
{
    uint32_t size;
    uint32_t addr;
    uint32_t length; /* bytes; 0 = it does not decode, and the run ends there */
    char hex[64];    /* the instruction words (ABI 0.4: 64, an 11-word 68020 one fits) */
    char text[128];  /* mnemonic and operands (ABI 0.4: 128) */
} PkcDisasmLine;

/* Snapshots: get_snapshot(kind, index, rec, cap, &needed). Fixed records start with size. */
enum {
    PKC_SNAP_CPU = 1,                 /* PkcCpuState */
    PKC_SNAP_CPU_EXT = 2,             /* PkcCpuExtState: control, FPU and MMU registers */
    PKC_SNAP_CIA = 3,                 /* PkcCiaState; index 0 = A, 1 = B */
    PKC_SNAP_CUSTOM = 4,              /* uint16_t[256]: every custom register as last written */
    PKC_SNAP_BEAM = 5,                /* PkcBeam */
    PKC_SNAP_FRAME_START = 6,         /* PkcFrameStart */
    PKC_SNAP_FRAME_START_STATE = 7,   /* bytes: a savestate taken at the frame start */
    PKC_SNAP_FRAME_START_CUSTOM = 8,  /* uint16_t[]: index = which register set */
    PKC_SNAP_DISPLAY_GEOMETRY = 9,    /* PkcDisplayGeometry */
    PKC_SNAP_RTG = 10,                /* PkcRtgState */
    PKC_SNAP_MACHINE = 11,            /* PkcMachine: the chipset and CPU as built */
    PKC_SNAP_DRIVE = 12,              /* PkcDriveState; index = drive */
    PKC_SNAP_DRIVE_BRIDGE = 13,       /* PkcDriveBridgeState; index = drive */
    PKC_SNAP_MEMORY_MAP = 14,         /* PkcMemRegion[]; pointers valid until configure/destroy */
    PKC_SNAP_DMA_RECORD = 15,         /* PkcDmaRecordRef; index 0 = last frame, 1 = live */
    PKC_SNAP_INDEX_FRAME = 16,        /* bytes: PkcIndexFrame header, line headers, pixels */
    PKC_SNAP_CPU_WAIT_FRAME = 17,     /* bytes, the core's layout; index 0 = last frame, 1 = live */
    PKC_SNAP_AUDIO_FILTER = 18,       /* PkcAudioFilter */
    PKC_SNAP_BLITTER_VIS_STATS = 19,  /* PkcBlitterVisStats */
    PKC_SNAP_COPPER = 20,             /* PkcCopperState: hold and the last step */
    PKC_SNAP_STOP_HIT = 21,           /* PkcStopHit: details of the last condition stop */
    PKC_SNAP_DEBUG_GATE = 22,         /* PkcDebugGate */
    PKC_SNAP_DEBUG_RESOURCES = 23,    /* PkcSnapHeader + PkcDebugResource[] */
    PKC_SNAP_FILESYSTEM_UNITS = 24,   /* int32_t[]: the units with an active filesystem */
    PKC_SNAP_HOSTIO = 25,             /* bytes, the core's layout: serial/parallel/MIDI status */
    PKC_SNAP_CLIPBOARD = 26,          /* PkcClipboardState */
    PKC_SNAP_FAULT_LAST = 27,         /* uint32_t[4]: last bus fault's address, PC, kind; count */
    PKC_SNAP_FRAME_TIMING_SITES = 28, /* PkcFrameTimingSite[] */
    PKC_SNAP_GUEST_DEBUG_NAME = 29,   /* char[]: index = slot, + 0x100 for a counter's name */
};

typedef struct PkcCpuState
{
    uint32_t size;
    uint32_t d[8], a[8];
    uint32_t pc;
    uint16_t sr;
    uint16_t pad;
} PkcCpuState;

/* movec[] in UAE's m2cregs order: SFC DFC CACR TC ITT0 ITT1 DTT0 DTT1 BUSC USP VBR CAAR MSP ISP
 * MMUS URP SRP PCR. */
typedef struct PkcCpuExtState
{
    uint32_t size;
    uint32_t cpu_model, fpu_model, mmu_model, mmu_ec;
    uint32_t s, m, intmask, stopped;
    uint32_t usp, isp, msp;
    uint32_t movec_valid;
    uint32_t movec[18];
    uint32_t fpu_present;
    uint32_t fp_ext[8][3];
    uint32_t fpcr, fpsr, fpiar;
    uint32_t mmu030_present;
    uint32_t crp_hi, crp_lo, srp_hi, srp_lo;
    uint32_t tc030, tt0030, tt1030, mmusr030;
    char fp_text[8][40];
} PkcCpuExtState;

typedef struct PkcCiaState
{
    uint32_t size;
    uint8_t pra, prb, dra, drb;
    uint8_t talo, tahi, tblo, tbhi;
    uint8_t todlo, todmid, todhi;
    uint8_t sdr, icr, imask, cra, crb;
} PkcCiaState;

typedef struct PkcBeam
{
    uint32_t size;
    uint32_t cycle; /* colour clocks, wrapping */
    int32_t vpos, hpos;
} PkcBeam;

typedef struct PkcFrameStart
{
    uint32_t size;
    uint32_t cycle;  /* colour clock of the current frame's vpos 0 */
    uint64_t icount; /* instruction count there (reverse execution) */
    uint64_t seq;    /* increments with each frame start the core records */
} PkcFrameStart;

typedef struct PkcDisplayGeometry
{
    uint32_t size;
    int32_t full_w, full_h; /* the whole frame */
    int32_t crop_x, crop_y; /* where the picture handed over starts in it */
    int32_t visible_left_border;
    int32_t frame_y_adjust;
} PkcDisplayGeometry;

typedef struct PkcRtgState
{
    uint32_t size;
    uint32_t board_size;
    uint32_t width, height, depth;
    uint32_t active;
} PkcRtgState;

typedef struct PkcMachine
{
    uint32_t size;
    int32_t chipset_mask; /* CSMASK_*: 1 ECS Agnus, 2 ECS Denise, 4 AGA */
    int32_t compatible, agnus_model, agnus_size, denise_model;
    int32_t cpu_model, fpu_model, mmu_model, mmu_ec;
    int32_t address_space_24;
} PkcMachine;

typedef struct PkcDriveState
{
    uint32_t size;
    uint32_t present; /* the drive is fitted in the running machine; 0 with no machine */
    uint32_t motor, track, side, writing; /* PuAE: one side for every drive, as int32_t */
    uint32_t disk_in;
    uint32_t write_protected; /* what the drive reports: 1 for an empty drive too */
    uint32_t type; /* with present: 0 3.5" DD, 1 3.5" HD, 2 5.25" SD, more a core's own */
} PkcDriveState;

typedef struct PkcDriveBridgeState
{
    uint32_t size;
    int32_t configured, opened, disk_in_drive, write_protected, cylinder;
    char driver_name[64];
    char last_error[256];
} PkcDriveBridgeState;

enum {
    PKC_REGION_WRITABLE = 1u << 0,
    PKC_REGION_CHIP = 1u << 1,
    PKC_REGION_ROM = 1u << 2,
    PKC_REGION_IO = 1u << 3, /* registers, not memory: no host pointer */
};

/* One mapped region of the Amiga's address space. `host` points at the core's copy of it,
 * readable and (when PKC_REGION_WRITABLE) writable while the machine is stopped, valid until the
 * next configure() or destroy(). NULL for I/O. */
typedef struct PkcMemRegion
{
    uint32_t size;
    uint32_t addr;
    uint32_t length;
    uint32_t flags; /* PKC_REGION_* */
    uint8_t* host;
    char name[32];
} PkcMemRegion;

/* The DMA slot table the core keeps for the debugger, in the core's own record layout (stride
 * record_size). Valid until the next run(). */
typedef struct PkcDmaRecordRef
{
    uint32_t size;
    const void* records;
    uint32_t record_size;
    int32_t hpos, vpos; /* the table's dimensions */
} PkcDmaRecordRef;

/* PKC_SNAP_INDEX_FRAME: this header, then `lines` line headers of `line_header_size` bytes (the
 * core's layout in ABI 0.x), then `lines` rows of `line_bytes` colour indices. */
typedef struct PkcIndexFrame
{
    uint32_t size;
    uint32_t lines;
    uint32_t line_header_size;
    uint32_t line_bytes;
    int32_t line_shift; /* a line index << line_shift is its scanline (1: lines doubled) */
    uint32_t reserved;
} PkcIndexFrame;

typedef struct PkcAudioFilter
{
    uint32_t size;
    uint32_t led_filter_on;
    uint32_t model; /* 0 none, 1 A500, 2 A1200, 3 A500 fixed only */
} PkcAudioFilter;

typedef struct PkcBlitterVisStats
{
    uint32_t size;
    int32_t enabled, writes, tags, spans;
} PkcBlitterVisStats;

typedef struct PkcCopperState
{
    uint32_t size;
    uint32_t held; /* a copper step stopped the copper, until the next run() */
    uint32_t step_hit;
    uint32_t ip;
    uint16_t ir0, ir1;
    uint16_t vpos, hpos;
} PkcCopperState;

/* What fired, for the last run in which a condition did (PkcStop::fired): each kind that fired
 * fills its own fields; id and kind name the one run() reported. */
typedef struct PkcStopHit
{
    uint32_t size;
    uint32_t id;
    uint32_t kind; /* PKC_COND_* */
    /* INSTRUCTIONS: pc = where it stopped (addr when the PC was reached; otherwise the budget ran
     * out), addr = the condition's, value = the instructions run. COPPER: copper_*, and vpos and
     * hpos where the copper was. */
    uint32_t pc;
    uint32_t addr, value;
    uint32_t access; /* PKC_ACCESS_* */
    uint32_t width;  /* bytes */
    uint32_t reg;    /* custom register offset for chipset accesses, else 0xFFFFFFFF */
    uint32_t vector; /* exceptions */
    uint32_t vpos, hpos;
    uint32_t copper_ip;
    uint16_t copper_ir0, copper_ir1;
    uint32_t entry;         /* boot block entry */
    uint8_t disk_event[64]; /* PKC_COND_DISK: the event record, the core's layout */
    /* ABI 0.5: a watchpoint of the core's own debugger (a watch slot debug_command set, not a
     * condition) that stopped the last run in which that debugger stopped (PkcStop::debug_break):
     * watch_valid 1 if one did. The access: the instruction's PC, the address, the value,
     * watch_access PKC_ACCESS_READ / WRITE / EXEC, the width in bytes, the custom register
     * (0xFFFFFFFF none), and who made it in the core's own terms, as PKC_STREAM_MEMWATCH's
     * records carry it (PuAE: MW_MASK_*). */
    uint32_t watch_valid;
    uint32_t watch_pc, watch_addr, watch_value;
    uint32_t watch_access, watch_width, watch_reg, watch_source;
} PkcStopHit;

typedef struct PkcDebugGate
{
    uint32_t size;
    uint32_t gate_addr, opcode;
    int32_t boot_rom_type, force;
} PkcDebugGate;

/* Header of array snapshots that carry a generation. Records past cap are left out: `count` says
 * how many came, and `needed` what all of them take; a buffer of the header alone reads the
 * generation. */
typedef struct PkcSnapHeader
{
    uint32_t size;
    uint32_t count;
    uint32_t record_size;
    uint32_t generation;
} PkcSnapHeader;

typedef struct PkcDebugResource
{
    uint32_t address;
    uint32_t length;
    char name[32];
    uint16_t type;
    uint16_t flags; /* bit 0 interleaved, 1 masked, 2 HAM */
    int16_t width, height, planes, entries;
    uint8_t active;
    uint8_t pad[3];
} PkcDebugResource;

typedef struct PkcClipboardState
{
    uint32_t size;
    int32_t status;
    uint32_t delivered_seq; /* the last host clipboard the guest took */
    uint32_t guest_seq;     /* changes when the guest's clipboard does */
    int32_t guest_kind;     /* PKC_CLIP_* */
} PkcClipboardState;

typedef struct PkcFrameTimingSite
{
    uint32_t pc, phase, count, pad;
    uint64_t cycles, longest;
} PkcFrameTimingSite;

/* ---- Stop conditions ------------------------------------------------------------------------- */

enum {
    PKC_COND_PC = 1,        /* addr; count = hit count before it fires; expr = condition */
    PKC_COND_MEMORY = 2,    /* addr..end; access; value/mask; width */
    PKC_COND_EXCEPTION = 3, /* vectors = bit mask of vector numbers 0-63 */
    PKC_COND_BEAM = 4,      /* vpos, hpos */
    PKC_COND_BOOTBLOCK = 5, /* the boot block's entry */
    PKC_COND_COPPER = 6,    /* the next copper instruction, or addr */
    PKC_COND_BLIT = 7,      /* event = PKC_BLIT_START / PKC_BLIT_END */
    PKC_COND_DISK = 8,      /* event = disk event kind; drive, track (vpos), side (hpos) */
    /* (PuAE's DISK: event = 0 any transfer, 1 read, 2 write; vpos = cylinder, hpos = side, value =
     * sector, each 0xFFFFFFFF for any; addr..end = the DMA window, end 0 = any.) */
    PKC_COND_REGISTER_WRITE = 9, /* addr = custom register offset */
    PKC_COND_ICOUNT = 10,        /* count = absolute instruction count */
    PKC_COND_GUEST_DEBUG = 11,   /* the guest's debug calls (uaelib, debug registers) */
    PKC_COND_INSTRUCTIONS = 12,  /* addr = PC to stop at, count = instruction budget (one-shot) */
    PKC_COND_STEP = 13,          /* the next instruction */
};

enum {
    PKC_COND_ONE_SHOT = 1u << 0, /* removed when it fires */
    PKC_COND_DISABLED = 1u << 1,
    /* ABI 0.6. stop_list: a PC or MEMORY condition made outside the API, by the core's own
     * debugger console. It has an id like any other, given when it is first listed, and
     * stop_remove takes it; stop_add refuses the flag. */
    PKC_COND_FOREIGN = 1u << 2,
    PKC_COND_LOG = 1u << 3, /* ABI 0.6, MEMORY: record each hit in PKC_STREAM_MEMWATCH, run on */
    PKC_COND_CHANGED = 1u << 4, /* ABI 0.6, MEMORY: only a write that changes the value */
};

/* ABI 0.6: PkcStopCond::slot and cond_slot when the core is to choose. */
#define PKC_SLOT_ANY 0xFFFFFFFFu
/* ABI 0.6: a PC condition's addr when it stops at any PC its compare holds at: a node of the
 * core's debugger that compares something else than the PC with ==, listed as it is (its own
 * compare in cond_*, cond_slot = slot). stop_list only; stop_add refuses it. */
#define PKC_PC_ANY 0xFFFFFFFFu

/* ABI 0.6: a PC condition's register compare, PkcStopCond::cond_oper. */
enum {
    PKC_OPER_NONE = 0,
    PKC_OPER_EQ = 1,
    PKC_OPER_NE = 2,
    PKC_OPER_LE = 3,
    PKC_OPER_GE = 4,
    PKC_OPER_LT = 5,
    PKC_OPER_GT = 6,
    PKC_OPER_RANGE = 7,  /* cond_value <= x <= cond_value2 */
    PKC_OPER_NRANGE = 8, /* outside it */
};

enum {
    PKC_ACCESS_READ = 1u << 0,
    PKC_ACCESS_WRITE = 1u << 1,
    PKC_ACCESS_EXEC = 1u << 2,
    PKC_ACCESS_CPU = 1u << 3, /* who: 0 in all four = anyone */
    PKC_ACCESS_BLITTER = 1u << 4,
    PKC_ACCESS_COPPER = 1u << 5,
    PKC_ACCESS_DMA = 1u << 6,
    PKC_ACCESS_VALUE = 1u << 7, /* only when (data & mask) == value */
    PKC_ACCESS_PC = 1u << 8,    /* ABI 0.6: only the instruction at PkcStopCond::pc */
};

enum { PKC_BLIT_START = 1, PKC_BLIT_END = 2 };

typedef struct PkcStopCond
{
    uint32_t size;
    uint32_t kind;  /* PKC_COND_* */
    uint32_t flags; /* PKC_COND_ONE_SHOT, ... */
    uint32_t addr, end;
    uint32_t access; /* PKC_ACCESS_* */
    uint32_t value, mask;
    uint32_t width; /* bytes; 0 = any */
    uint32_t vpos, hpos;
    uint32_t event;
    uint32_t drive;
    uint64_t count;
    uint64_t vectors;
    const char* expr; /* may be NULL */
    /* ABI 0.6. PC and MEMORY conditions are the core debugger's own breakpoint nodes and watch
     * slots, the ones its console sets too (core-api.md F19): the tables are the one truth, and
     * these calls a typed view of them. stop_list lists every node and slot in use, those the
     * console made with PKC_COND_FOREIGN; such a one gets its id when first listed, keeps it
     * while it stays as it is, and stop_remove takes it. A console command that removes or
     * replaces an API-made one takes it off the list. Their stops are the core debugger's:
     * run() reports PKC_STOP_DEBUGGER (debug_break), not the id.
     * PC: addr; count = the hits it has still to pass before it fires (the core counts it down).
     * MEMORY: addr..end inclusive; access = PKC_ACCESS_READ / WRITE / EXEC and who (or `source`);
     * PKC_ACCESS_VALUE compares value & mask, `width` bytes of it (1, 2 or 4; 0 = from the
     * range's length, 4 when that isn't 1, 2 or 4); PKC_ACCESS_PC; flags PKC_COND_LOG and
     * PKC_COND_CHANGED. stop_add takes a free node or slot (PKC_SLOT_ANY: PuAE gives PC nodes
     * from the top down and watch slots from the bottom up), or the one named if it is free;
     * PKC_E_STATE when there is none. */
    uint32_t slot;   /* the node (PC) or the watch slot (MEMORY); stop_add: PKC_SLOT_ANY or one */
    uint32_t source; /* MEMORY: who, in the core's own terms (PuAE: MW_MASK_*); 0 = the who bits */
    uint32_t pc;     /* MEMORY with PKC_ACCESS_PC: the one instruction whose accesses fire it */
    /* PC: a register condition in a node of its own, (operand & cond_mask) cond_oper cond_value.
     * PKC_OPER_NONE = no condition. cond_operand is the name the core's debugger gives it: "D0",
     * "A7", "SR"; memory as "M<8 hex digits>.<B|W|L>". */
    uint32_t cond_oper;
    uint32_t cond_value, cond_mask;
    uint32_t cond_slot; /* stop_add: PKC_SLOT_ANY or one */
    char cond_operand[16];
    uint32_t cond_value2; /* PKC_OPER_RANGE / NRANGE: the range's top */
} PkcStopCond;

/* ---- Event streams --------------------------------------------------------------------------- */

/* Each kind's records have the layout named here; stream_read reports the stride. Records whose
 * struct isn't spelled out below are, in ABI 0.x, the PuAE wire format named in core-api.md. */
enum {
    PKC_STREAM_CPU_TRACE = 1,     /* PkcCpuTraceRecord */
    PKC_STREAM_COPPER = 2,        /* PkcCopperRecord */
    PKC_STREAM_BLIT = 3,          /* PkcBlitRecord; payload = PkcBlitWord */
    PKC_STREAM_BLIT_VIS = 4,      /* PkcBlitVisSpan */
    PKC_STREAM_BPLPT = 5,         /* PkcBplptRecord */
    PKC_STREAM_SPRPT = 6,         /* PkcSprptRecord */
    PKC_STREAM_REG_WRITE = 7,     /* PkcRegWriteRecord */
    PKC_STREAM_IRQ = 8,           /* PkcIrqRecord */
    PKC_STREAM_DISK_DMA = 9,      /* PkcDiskDmaRecord; payload = the bytes */
    PKC_STREAM_DISK_WRITE = 10,   /* PkcDiskWriteRecord */
    PKC_STREAM_IDLE = 11,         /* PkcIdleRecord */
    PKC_STREAM_AUDIO = 12,        /* PkcAudioRecord; index = channel */
    PKC_STREAM_MEMWATCH = 13,     /* PkcMemwatchRecord; extra = the core's vsync count */
    PKC_STREAM_SERIAL_OUT = 14,   /* bytes */
    PKC_STREAM_FRAME_TIMING = 16, /* PkcFrameTimingRecord; extra = 4 capturing, 8 sites full */
    PKC_STREAM_CD = 17,           /* PuAE wire format (CD command trace) */
    PKC_STREAM_BUS = 18,          /* PuAE wire format (bus errors) */
    PKC_STREAM_CHIPCHECK = 19,    /* PuAE wire format */
    PKC_STREAM_SMC = 20,          /* PuAE wire format */
    PKC_STREAM_GUEST_DEBUG = 21,  /* PkcGuestDebugRecord */
    PKC_STREAM_DEBUG_DRAW = 22,   /* PuAE wire format (Bartman draw calls) */
    PKC_STREAM_REV_WRITES = 23,   /* PuAE wire format (reverse execution's write log) */
    PKC_STREAM_CPU_WAIT = 24,     /* switches capture only: read with PKC_SNAP_CPU_WAIT_FRAME */
};

enum {
    PKC_STREAM_ENABLE = 1u << 0,
    PKC_STREAM_BLIT_DATA = 1u << 1, /* BLIT: capture the words each blit writes */
};

typedef struct PkcStreamConfig
{
    uint32_t size;
    uint32_t flags;    /* PKC_STREAM_* */
    uint32_t mode;     /* kind-specific (FRAME_TIMING: the timing mode) */
    uint32_t capacity; /* records; 0 = the core's default */
} PkcStreamConfig;

enum {
    PKC_STREAM_OVERFLOW = 1u << 0,  /* the ring wrapped: records before `first` are gone */
    PKC_STREAM_CAPTURING = 1u << 1, /* the capture switch is on (CHIPCHECK, SMC, CPU_WAIT) */
};

typedef struct PkcStreamInfo
{
    uint32_t size;
    uint32_t record_size; /* the stride of the records written */
    uint32_t count;       /* records written */
    uint32_t flags;       /* PKC_STREAM_OVERFLOW */
    uint64_t first;       /* the oldest record still held */
    uint64_t next;        /* the cursor after the last record written */
    uint64_t lost;        /* records dropped since the cursor passed in */
    uint32_t generation;  /* changes when the stream restarts (a restore, a clear) */
    uint32_t extra;       /* kind-specific (SMC: code words; DEBUG_DRAW: calls) */
} PkcStreamInfo;

typedef struct PkcBplptRecord
{
    uint16_t vpos;
    uint8_t plane;
    uint8_t pad;
    uint32_t ptr;
    uint16_t bplcon0, ddfstrt, ddfstop, pad2;
    uint32_t cycle;
} PkcBplptRecord;

typedef struct PkcSprptRecord
{
    uint16_t vpos;
    uint8_t sprite;
    uint8_t pad;
    uint32_t ptr;
    uint32_t cycle;
    uint16_t colors[16]; /* COLOR16-31 when the pointer was written */
} PkcSprptRecord;

typedef struct PkcBlitRecord
{
    uint16_t vpos, hpos;
    uint32_t bltapt, bltbpt, bltcpt, bltdpt;
    uint16_t bltcon0, bltcon1;
    uint16_t bltsize;
    uint16_t vblitsize, hblitsize;
    uint16_t bltafwm, bltalwm;
    uint16_t bltamod, bltbmod, bltcmod, bltdmod;
    uint16_t bltadat, bltbdat, bltcdat;
    uint8_t from_copper;
    uint8_t pad[3];
    uint32_t start_cycle, end_cycle;
    uint32_t blit_id;
    uint32_t data_offset; /* first PkcBlitWord in the payload */
    uint32_t data_words;
} PkcBlitRecord;

typedef struct PkcBlitWord
{
    uint32_t addr;
    uint16_t value;
    uint16_t pad;
} PkcBlitWord;

typedef struct PkcBlitVisSpan
{
    uint16_t x, y, x_end, pad;
    uint32_t blit_id;
} PkcBlitVisSpan;

typedef struct PkcIdleRecord
{
    uint32_t cycle;
    uint16_t vpos, hpos;
    uint8_t start;
    uint8_t pad[3];
} PkcIdleRecord;

typedef struct PkcCopperRecord
{
    uint16_t vpos, hpos;
    uint32_t addr;
    uint16_t word1, word2;
    uint8_t list; /* 1 COP1, 2 COP2 */
    uint8_t pad[3];
    uint32_t cycle;
} PkcCopperRecord;

typedef struct PkcRegWriteRecord
{
    uint16_t vpos, hpos;
    uint16_t reg, value;
    uint32_t pc;
    uint8_t from_copper;
    uint8_t pad[3];
    uint32_t cycle;
} PkcRegWriteRecord;

typedef struct PkcIrqRecord
{
    uint8_t level;
    uint8_t pad;
    uint16_t vpos, hpos;
    uint16_t intreq, intena;
    uint16_t sr;
    uint32_t pc;
    uint32_t handler;
    uint32_t cycle;
} PkcIrqRecord;

typedef struct PkcCpuTraceRecord
{
    uint16_t vpos, hpos;
    uint32_t pc;
    uint8_t raw[10];
    uint8_t raw_len;
    uint8_t pad;
    uint32_t d[8], a[8];
    uint16_t sr;
    uint16_t pad2;
    uint32_t cycle;
} PkcCpuTraceRecord;

typedef struct PkcDiskWriteRecord
{
    uint8_t drive;
    uint8_t pad[3];
    int32_t track;
} PkcDiskWriteRecord;

typedef struct PkcDiskDmaRecord
{
    uint32_t seq;
    uint32_t start_cycle, end_cycle;
    uint32_t pc;
    uint8_t from_copper, direction; /* 2 read, 3 write */
    uint8_t drive, side;            /* drive 0xFF = none selected */
    uint8_t cyl, turbo, aborted, pad;
    uint32_t dskpt_start, dskpt_end;
    uint16_t dsklen, words, dsksync, adkcon;
    uint16_t mfmpos, pad2;
    uint32_t payload_offset, payload_length;
} PkcDiskDmaRecord;

typedef struct PkcAudioRecord
{
    int16_t sample; /* before the channel mask */
    uint8_t volume;
    uint8_t flags; /* bit 0 audible in the mask, bit 1 DMA on */
    uint16_t period;
    uint16_t vpos, hpos;
    uint32_t cycle;
} PkcAudioRecord;

typedef struct PkcMemwatchRecord
{
    uint32_t pc, addr, value, access, frame;
    uint16_t vpos, hpos;
    uint8_t slot, rwi, width, pad;
} PkcMemwatchRecord;

typedef struct PkcGuestDebugRecord
{
    uint32_t cycle_lo, cycle_hi, value, value2, pc, frame;
    uint16_t vpos, hpos;
    uint8_t type, index, flags, pad;
} PkcGuestDebugRecord;

typedef struct PkcFrameTimingRecord
{
    uint32_t frame, flags;
    uint16_t start_line, first_line, present_line;
    uint8_t phase, next_frame;
    uint32_t phase_cck, polls, poll_cck, blits, blit_cck, stall_cck, poll_stall_cck, nasty_cck,
        poll_nasty_cck, reserved;
} PkcFrameTimingRecord;

/* ---- Knobs ----------------------------------------------------------------------------------- */

enum {
    PKC_KNOB_BITPLANE_MASK = 1,      /* bit per plane shown */
    PKC_KNOB_SPRITE_MASK = 2,        /* bit per sprite shown */
    PKC_KNOB_AUDIO_CHANNEL_MASK = 3, /* bit per channel heard */
    PKC_KNOB_PALETTE_VIS = 4,
    PKC_KNOB_COPPER_BLOCK = 5, /* block: PkcLineRange (value = enable) */
    PKC_KNOB_BPLPTR_BLOCK = 6, /* block: PkcLineRange (value = plane mask) */
    PKC_KNOB_BPLCON1_SCROLL = 7,
    PKC_KNOB_BLITTER_WRITES = 8,
    PKC_KNOB_DEBUG_DMA = 10, /* DMA recording mode */
    PKC_KNOB_STATE_CAPTURE = 11,
    PKC_KNOB_INDEX_CAPTURE = 12,
    PKC_KNOB_FORCE_BOOT_ROM = 13,
    PKC_KNOB_RTC_FIXED = 14,       /* seconds since 1970; 0 = the host clock */
    PKC_KNOB_GUEST_DEBUG_ARG = 15, /* index = argument register */
    PKC_KNOB_PROTECT = 16,         /* block: PkcProtect[], empty = none; get = how many */
    /* block: the bus fault rules, the core's layout (F13); get_block = the rules with their hits */
    PKC_KNOB_FAULT_BUS = 17,
    /* block (ABI 0.5): a uint64_t seed, then the disk fault rules in the core's layout (F10,
     * F13); get_block = the seed last set and the rules with their hits */
    PKC_KNOB_FAULT_DISK = 18,
    PKC_KNOB_CLIPBOARD_SHARING = 19,
    PKC_KNOB_REV_RING = 20,  /* reverse execution: the PC ring on/off */
    PKC_KNOB_REV_QUIET = 21, /* reverse execution: no side effects while replaying */
    PKC_KNOB_REV_WLOG = 22,  /* block: PkcAddrRange, the write log's window */
    /* block (ABI 0.5): PkcWatchExt, index = a watch slot of the core's own debugger (made with
     * debug_command): what its commands can't express. Making the slot again clears it. */
    PKC_KNOB_WATCH_EXT = 23,
};

typedef struct PkcLineRange
{
    uint32_t size;
    int32_t value;
    int32_t first_line, last_line;
} PkcLineRange;

typedef struct PkcAddrRange
{
    uint32_t size;
    uint32_t lo, hi;
} PkcAddrRange;

/* PKC_KNOB_WATCH_EXT, judged against each access the watch slot catches (ABI 0.5). */
enum {
    PKC_WATCH_VALUE = 1u << 0,     /* (the access's value & value_mask) == (value & value_mask) */
    PKC_WATCH_OLD = 1u << 1,       /* the same of the value a write replaces, with old_value */
    PKC_WATCH_WIDTH = 1u << 2,     /* the access is `width` bytes: 1, 2 or 4 */
    PKC_WATCH_ADDR_MASK = 1u << 3, /* some byte: (a & addr_mask) == (addr_compare & addr_mask) */
};

typedef struct PkcWatchExt
{
    uint32_t size;
    uint32_t flags; /* PKC_WATCH_*; 0 = none */
    uint32_t value, old_value, value_mask;
    uint32_t addr_mask, addr_compare;
    uint32_t width;
} PkcWatchExt;

enum { PKC_PROTECT_IGNORE = 0, PKC_PROTECT_SET = 1 };

typedef struct PkcProtect
{
    uint32_t addr, length;
    uint8_t mode; /* PKC_PROTECT_* */
    uint8_t width;
    uint8_t pad[2];
    uint32_t value;
} PkcProtect;

/* ---- Actions --------------------------------------------------------------------------------- */

enum {
    PKC_ACTION_FREEZE = 1,                /* the cartridge's freeze button */
    PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN = 2, /* close every live drive now, not at destroy */
    PKC_ACTION_CLEAR_DEBUG_RESOURCES = 3,
    /* Drop a trace the core's debugger was given (a step's run to a target) and is no longer
     * wanted: only its stop ends one otherwise. Breakpoints stay (ABI 0.5). */
    PKC_ACTION_CANCEL_TRACE = 4,
};

/* ---- Clipboard ------------------------------------------------------------------------------- */

enum { PKC_CLIP_NONE = 0, PKC_CLIP_TEXT = 1, PKC_CLIP_IFF = 2 };

/* ---- Services: no PkcCore, any thread -------------------------------------------------------- */

typedef struct PkcRomInfo
{
    uint32_t size;
    char name[128];
    char model[64];
    int32_t version, revision, subversion, subrevision;
    uint32_t crc32;
    uint32_t length; /* bytes */
    uint32_t type;   /* ROMTYPE_* */
    int32_t cloanto; /* encrypted with a Cloanto key */
} PkcRomInfo;

typedef struct PkcWhdloadRequest
{
    uint32_t size;
    int32_t button_wait, no_write_cache, prefs_mode, theme;
} PkcWhdloadRequest;

/* Where whdload_prepare put things. */
typedef struct PkcWhdloadResult
{
    uint32_t size;
    char whdload_dir[1024];
    char saves_dir[1024];
} PkcWhdloadResult;

/* ---- The table ------------------------------------------------------------------------------- */

typedef struct PkcApi
{
    uint32_t size;
    uint32_t abi_major;
    uint32_t abi_minor;
    const char* version; /* e.g. "2.0.0+winuae-6.1.0-4e2a0ca"; a PuAE adapter: "1.139.0+puae-..." */

    /* Text for the last failed call on this thread. Never NULL. */
    const char* (*last_error)(void);

    /* ---- Instance and lifecycle */
    PkcStatus (*create)(const PkcHost* host, PkcCore** out);
    void (*destroy)(PkcCore* core);
    PkcStatus (*get_caps)(PkcCore* core, PkcCaps* caps);
    /* Builds the machine from a complete .uae, replacing any machine there is (when the core has
     * PKC_CAP_RECONFIGURE; otherwise PKC_E_STATE once a machine exists). No emulated time passes
     * until run(). uae_text NULL takes the machine down and builds none: the core is as create()
     * left it (a host that rewrites an image the machine has open does this first). */
    PkcStatus (*configure)(PkcCore* core, const char* uae_text);
    /* Live changes, as .uae lines. */
    PkcStatus (*apply_config)(PkcCore* core, const char* uae_lines, PkcApplyResult* result);
    PkcStatus (*get_config)(PkcCore* core, uint32_t what, char* buf, size_t cap, size_t* needed);
    PkcStatus (*reset)(PkcCore* core, uint32_t kind);

    /* ---- Running */
    PkcStatus (*run)(PkcCore* core, const PkcRunRequest* request, PkcStop* stop);
    PkcStatus (*request_stop)(PkcCore* core);

    /* ---- Output, read after run() */
    PkcStatus (*get_av_info)(PkcCore* core, PkcAvInfo* info);
    PkcStatus (*get_frame)(PkcCore* core, PkcFrame* frame);
    /* Draws the current frame again from the chipset state (after a mask changed). */
    PkcStatus (*redraw)(PkcCore* core);
    /* Interleaved stereo int16 at the configured rate; returns frames copied. buffer NULL:
     * returns the frames waiting, reading none. */
    size_t (*read_audio)(PkcCore* core, int16_t* buffer, size_t max_frames);
    size_t (*poll_events)(PkcCore* core, PkcEvent* events, size_t cap);

    /* ---- Input, applied at the start of the next run() */
    PkcStatus (*push_input)(PkcCore* core, const PkcInput* events, size_t count);

    /* ---- Media */
    PkcStatus (*media_insert)(PkcCore* core, uint32_t slot, const PkcMediaRequest* request);
    PkcStatus (*media_eject)(PkcCore* core, uint32_t slot);
    PkcStatus (*media_get)(PkcCore* core, uint32_t slot, PkcMediaInfo* info);
    PkcStatus (*media_set_flags)(PkcCore* core, uint32_t slot, uint32_t flags);
    /* One floppy track's sectors, decoded, as an ADF stores them (ABI 0.5): 512 x 11 bytes on a
     * DD disk, 512 x 22 on an HD one. track = cylinder * 2 + side. *needed is the track's size,
     * set with PKC_E_BUFFER too (buf may be NULL and cap 0 to ask for it). A drive with no image
     * (empty, or a live drive) or a track the image doesn't have: PKC_E_NOT_FOUND. */
    PkcStatus (*media_read_track)(PkcCore* core, uint32_t slot, uint32_t track, void* buf,
                                  size_t cap, size_t* needed);

    /* ---- Savestates. The size is fixed for a configuration; legal at any stop. */
    PkcStatus (*state_size)(PkcCore* core, size_t* size);
    PkcStatus (*state_save)(PkcCore* core, void* buffer, size_t size);
    PkcStatus (*state_load)(PkcCore* core, const void* buffer, size_t size);

    /* ---- Inspect */
    /* Bytes as the bus holds them (words big-endian). PKC_MEM_PEEK reads nothing a read would
       change; a register it can't read that way is PKC_E_NOT_FOUND. */
    PkcStatus (*read_memory)(PkcCore* core, uint32_t space, uint32_t addr, void* buf, size_t len,
                             uint32_t flags);
    /* Writes as the CPU would (custom registers: whole words, a register's write handler runs;
     * the CIAs: a byte per register). flags 0 or PKC_MEM_BUS. */
    PkcStatus (*write_memory)(PkcCore* core, uint32_t space, uint32_t addr, const void* buf,
                              size_t len, uint32_t flags);
    PkcStatus (*get_snapshot)(PkcCore* core, uint32_t kind, uint32_t index, void* rec, size_t cap,
                              size_t* needed);
    PkcStatus (*set_register)(PkcCore* core, uint32_t kind, uint32_t reg, uint32_t value);
    PkcStatus (*disassemble)(PkcCore* core, uint32_t addr, uint32_t count, PkcDisasmLine* lines,
                             uint32_t* written);
    /* One line of 68k source, assembled as at addr, into its opcode words (values, not bytes);
     * *count = how many (ABI 0.5). A line that doesn't parse: PKC_E_PARSE. One too long to take:
     * PKC_E_ARGUMENT. Words that don't fit cap: PKC_E_BUFFER, nothing written, and *count = how
     * many it takes. */
    PkcStatus (*assemble)(PkcCore* core, uint32_t addr, const char* text, uint16_t* words,
                          size_t cap, size_t* count);
    /* WinUAE's debugger console: one command, its output, cut to fit cap (a NUL included);
     *needed is the length written. */
    PkcStatus (*debug_command)(PkcCore* core, const char* command, char* out, size_t cap,
                               size_t* needed);

    /* ---- Stop conditions */
    PkcStatus (*stop_add)(PkcCore* core, const PkcStopCond* cond, uint32_t* id);
    PkcStatus (*stop_remove)(PkcCore* core, uint32_t id);
    /* The live conditions: *count = how many; up to cap of them into ids and conds (either may be
     * NULL). A one-shot condition goes when it fires. An INSTRUCTIONS condition's count is the
     * budget it has left. The core's breakpoint nodes and watch slots are listed too, those its
     * console made with PKC_COND_FOREIGN, a PC one's count the hits still to pass (ABI 0.6). */
    PkcStatus (*stop_list)(PkcCore* core, uint32_t* ids, PkcStopCond* conds, size_t cap,
                           size_t* count);

    /* ---- Event streams */
    PkcStatus (*stream_config)(PkcCore* core, uint32_t kind, uint32_t index,
                               const PkcStreamConfig* config);
    /* Records from *cursor on, up to cap; *cursor moves past them. Cursor 0 = the oldest held.
       SERIAL_OUT, MEMWATCH, GUEST_DEBUG and FRAME_TIMING are drained: each record is handed out
       once, whatever the cursor. cap 0 reads only the info.
       BPLPT, SPRPT, BLIT, IDLE and COPPER hold what came since their last stream_clear: the
       cursor counts from it, and each clear moves `generation`. CPU_TRACE (index 0 the ring, 1
       the last whole frame) and AUDIO (index = channel) read the same way; their stream_config
       switches capture, and a clear empties every index. BLIT's `extra` is 1 while its words are
       captured. BLIT_VIS is the last frame's spans; its stream_config switches the map, and a
       clear empties it. DISK_WRITE and DISK_DMA read the same way too; DISK_DMA's records point
       into stream_payload, which a clear rewinds. So do CD, CHIPCHECK, SMC and DEBUG_DRAW, whose
       `lost` is what found no room (SMC: `extra` = the code words seen; DEBUG_DRAW: `generation`
       is the core's, `extra` the calls). CHIPCHECK, SMC and CPU_WAIT set PKC_STREAM_CAPTURING
       while switched on. CPU_WAIT has no records: `extra` is 1 on, 2 a whole frame recorded, 4
       a cycle-exact CPU, and the data is PKC_SNAP_CPU_WAIT_FRAME.
       REG_WRITE, IRQ and BUS keep the newest: the cursor is the core's count of entries, a
       reader that keeps it takes each once, and past cap the newest come and `lost` counts the
       rest. */
    PkcStatus (*stream_read)(PkcCore* core, uint32_t kind, uint32_t index, uint64_t* cursor,
                             void* records, size_t cap, PkcStreamInfo* info);
    PkcStatus (*stream_clear)(PkcCore* core, uint32_t kind, uint32_t index);
    /* Bulk data a record points into (BLIT: PkcBlitWord units; DISK_DMA: bytes). */
    PkcStatus (*stream_payload)(PkcCore* core, uint32_t kind, uint64_t offset, void* buf,
                                size_t count, size_t* written);

    /* ---- Knobs */
    PkcStatus (*knob_set)(PkcCore* core, uint32_t kind, uint32_t index, int64_t value);
    PkcStatus (*knob_get)(PkcCore* core, uint32_t kind, uint32_t index, int64_t* value);
    PkcStatus (*knob_set_block)(PkcCore* core, uint32_t kind, uint32_t index, const void* data,
                                size_t len);
    PkcStatus (*knob_get_block)(PkcCore* core, uint32_t kind, uint32_t index, void* data,
                                size_t cap, size_t* needed);

    /* ---- Reverse execution. Stopping at an icount is PKC_COND_ICOUNT; the write log is
     * PKC_STREAM_REV_WRITES; the ring and quiet mode are knobs. A position is how many
     * instructions the CPU has run; a save state doesn't carry it (rev_set_icount puts it back).
     * rev_ring_pc: the PC the instruction at `position` started at, PKC_E_NOT_FOUND when the
     * ring no longer holds it. rev_ring_find: the newest position below `from`, down to `low`,
     * whose PC is one of pcs[]; PKC_E_NOT_FOUND when there is none, with *found the oldest
     * position the ring still covered (ABI 0.5). */
    PkcStatus (*rev_get_icount)(PkcCore* core, uint64_t* icount);
    PkcStatus (*rev_set_icount)(PkcCore* core, uint64_t icount);
    PkcStatus (*rev_ring_pc)(PkcCore* core, uint64_t position, uint32_t* pc);
    PkcStatus (*rev_ring_find)(PkcCore* core, uint64_t from, uint64_t low, const uint32_t* pcs,
                               size_t count, uint64_t* found);

    /* ---- Machine actions */
    PkcStatus (*action)(PkcCore* core, uint32_t kind, const void* arg, size_t len);

    /* ---- Clipboard: the host's clipboard offered to the guest, and the guest's read back
     * (PKC_CAP_CLIPBOARD; pictures PKC_CAP_CLIPBOARD_IFF). PKC_CLIP_TEXT is ISO-8859-1 with LF
     * or CRLF line ends, no NUL; PKC_CLIP_IFF a whole FORM. A put before the guest's half is up
     * waits for it; one while an earlier clip is still on its way is PKC_E_STATE (try again).
     * A FORM that isn't one is PKC_E_ARGUMENT. clipboard_get gives the guest's last clip of that
     * kind: PKC_E_NOT_FOUND when there is none or its last clip is the other kind. The counts
     * and the guest's kind are PKC_SNAP_CLIPBOARD. (ABI 0.5) */
    PkcStatus (*clipboard_put)(PkcCore* core, uint32_t kind, const void* data, size_t len);
    PkcStatus (*clipboard_get)(PkcCore* core, uint32_t kind, void* buf, size_t cap, size_t* needed);

    /* ---- CPU test mode: the host borrows the CPU and memory to run single instructions.
     * `state` is the core's layout (core-api.md); between begin and end no run() is allowed
     * (PKC_E_STATE). cputest_begin: PKC_E_UNSUPPORTED when this machine's CPU can't be tested
     * that way. cputest_run: PKC_E_STATE outside begin and end. (ABI 0.5) */
    PkcStatus (*cputest_begin)(PkcCore* core);
    PkcStatus (*cputest_run)(PkcCore* core, void* state, size_t state_size, const uint32_t* ram,
                             size_t ram_count, const uint32_t* read_addrs, uint8_t* read_out,
                             size_t read_count);
    PkcStatus (*cputest_end)(PkcCore* core);

    /* ---- Services. identify_rom: PKC_E_NOT_FOUND when the file isn't in the ROM database,
     * PKC_E_IO when it can't be read as a ROM; `info` is filled in as far as it got either way.
     * extract_archive (.zip, .7z) and whdload_prepare: PKC_E_IO when they fail; the result's
     * folders are filled in either way. (ABI 0.5) */
    PkcStatus (*identify_rom)(const char* path, const char* key_dir, PkcRomInfo* info);
    PkcStatus (*extract_archive)(const char* archive, const char* dest_dir);
    PkcStatus (*whdload_prepare)(const PkcWhdloadRequest* request, PkcWhdloadResult* result);
    /* NUL-separated lists, ending with an empty string. */
    PkcStatus (*drive_bridge_drivers)(char* buf, size_t cap, size_t* needed);
    PkcStatus (*drive_bridge_ports)(char* buf, size_t cap, size_t* needed);
} PkcApi;

/* The core library's only export. Returns NULL when abi_major isn't the core's. */
typedef const PkcApi* (*PkcGetApiFn)(uint32_t abi_major);
PKC_EXPORT const PkcApi* peekaboo_core_get_api(uint32_t abi_major);

#ifdef __cplusplus
}
#endif

#endif /* PEEKABOO_CORE_H */
