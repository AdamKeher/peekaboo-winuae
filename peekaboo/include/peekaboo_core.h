/*
 * peekaboo_core.h - the interface between Peekaboo and its emulator core.
 *
 * DRAFT, ABI major 0: may change in any way until phase A ships it on main. Design and rationale:
 * private/docs/core-api.md. This draft holds phase 0's subset (lifecycle, run, frame, audio,
 * input); the debugger mechanisms (stop conditions, streams, snapshots, knobs), media and
 * services are added as phase A and the WinUAE core need them.
 *
 * Rules (see core-api.md for the reasons):
 *  - C ABI. Fixed-width integers; every struct starts with uint32_t size, set by whoever fills it
 *    in. Append only within a major version.
 *  - One machine per process. The host calls from one thread; every call needs the machine
 *    stopped (between run() calls) except request_stop() and push_input(), which any thread may
 *    use, and PkcHost::log, which the core may call from any thread.
 *  - Emulated time advances only inside run().
 *  - Pointers the core returns stay valid until the next run(), configure() or shutdown().
 */
#ifndef PEEKABOO_CORE_H
#define PEEKABOO_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PKC_ABI_MAJOR 0
#define PKC_ABI_MINOR 1

#if defined(PKC_BUILDING_CORE)
#if defined(_WIN32)
#define PKC_EXPORT __declspec(dllexport)
#else
#define PKC_EXPORT __attribute__((visibility("default")))
#endif
#else
#define PKC_EXPORT
#endif

/* ---- Status ---------------------------------------------------------------------------------- */

typedef int32_t PkcStatus;
enum {
    PKC_OK = 0,
    PKC_E_UNSUPPORTED = 1, /* this core can't do it; get_caps() says so up front */
    PKC_E_STATE = 2,       /* not now: no machine yet, or the machine is running */
    PKC_E_ARGUMENT = 3,
    PKC_E_IO = 4,
    PKC_E_CONFIG = 5, /* the .uae text was rejected; last_error() says which line */
    PKC_E_INTERNAL = 6,
};

/* ---- What the host gives the core ------------------------------------------------------------ */

enum { PKC_LOG_DEBUG = 0, PKC_LOG_INFO = 1, PKC_LOG_WARN = 2, PKC_LOG_ERROR = 3 };

typedef struct PkcHost {
    uint32_t size;
    void* user;
    /* Log text from the core, any thread, not NUL-terminated. May be NULL. */
    void (*log)(void* user, uint32_t level, const char* text, size_t len);
    const char* system_dir; /* ROMs and other data the core looks for */
    const char* save_dir;   /* where the core may write (NVRAM, flash, temporary configuration) */
    uint32_t audio_rate;    /* Hz; 0 = the core's default */
} PkcHost;

/* ---- Running ---------------------------------------------------------------------------------- */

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
};

typedef struct PkcRunRequest {
    uint32_t size;
    uint32_t until;
    uint64_t count;
    uint32_t vpos, hpos;
    uint32_t flags;
} PkcRunRequest;

enum {
    PKC_STOP_UNTIL = 1,     /* the request's `until` was reached */
    PKC_STOP_CONDITION = 2, /* a stop condition fired; PkcStop::condition says which */
    PKC_STOP_REQUESTED = 3, /* request_stop() */
    PKC_STOP_DEBUGGER = 4,  /* the core's own debugger took the machine */
    PKC_STOP_QUIT = 5,      /* the emulated machine asked to quit */
    PKC_STOP_ERROR = 6,
};

typedef struct PkcStop {
    uint32_t size;
    uint32_t reason;
    uint32_t condition;
    uint32_t vpos, hpos;
    uint32_t pc;
    uint64_t frame;  /* frames completed since the machine was built */
    uint64_t cycle;  /* colour clocks since the machine was built */
    uint64_t icount; /* instructions since the machine was built */
} PkcStop;

enum { PKC_RESET_HARD = 1, PKC_RESET_SOFT = 2, PKC_RESET_KEYBOARD = 3 };

/* ---- Output ----------------------------------------------------------------------------------- */

enum { PKC_PIXEL_XRGB8888 = 1 }; /* uint32_t 0x00RRGGBB per pixel (the high byte is undefined) */

enum {
    PKC_FRAME_INTERLACED = 1u << 0,
    PKC_FRAME_LONG_FIELD = 1u << 1,
    PKC_FRAME_RTG = 1u << 2,
    PKC_FRAME_NTSC = 1u << 3,
};

typedef struct PkcFrame {
    uint32_t size;
    const void* pixels;
    uint32_t width, height;
    uint32_t pitch; /* bytes per row */
    uint32_t format;
    uint32_t flags;
    uint64_t frame; /* PkcStop::frame of the run that drew it */
    float refresh_hz;
} PkcFrame;

/* ---- Input ------------------------------------------------------------------------------------ */

enum {
    PKC_INPUT_KEY = 1,      /* code = Amiga raw keycode, value = 1 down / 0 up */
    PKC_INPUT_MOUSE = 2,    /* port; dx, dy; buttons (bit 0 left, 1 right, 2 middle) */
    PKC_INPUT_JOYSTICK = 3, /* port (Amiga numbering); buttons = PKC_JOY_* bits */
};

enum {
    PKC_JOY_UP = 1u << 0,
    PKC_JOY_DOWN = 1u << 1,
    PKC_JOY_LEFT = 1u << 2,
    PKC_JOY_RIGHT = 1u << 3,
    PKC_JOY_FIRE1 = 1u << 4,
    PKC_JOY_FIRE2 = 1u << 5,
    PKC_JOY_FIRE3 = 1u << 6,
};

typedef struct PkcInput {
    uint32_t size;
    uint32_t kind;
    uint32_t port;
    uint32_t code;
    int32_t value;
    int32_t dx, dy;
    uint32_t buttons;
} PkcInput;

/* ---- The table -------------------------------------------------------------------------------- */

typedef struct PkcApi {
    uint32_t size;
    uint32_t abi_major;
    uint32_t abi_minor;
    const char* version; /* e.g. "2.0.0+winuae-6.1.0-4e2a0ca" */

    /* Text for the last failed call on this thread. Never NULL. */
    const char* (*last_error)(void);

    /* Lifecycle. configure() takes a complete .uae; no emulated time passes until run(). */
    PkcStatus (*configure)(const char* uae_text);
    PkcStatus (*reset)(uint32_t kind);
    PkcStatus (*shutdown)(void);

    /* Running. */
    PkcStatus (*run)(const PkcRunRequest* request, PkcStop* stop);
    PkcStatus (*request_stop)(void);

    /* Output, read after run(). read_audio returns stereo frames copied (interleaved int16). */
    PkcStatus (*get_frame)(PkcFrame* frame);
    size_t (*read_audio)(int16_t* buffer, size_t max_frames);

    /* Input, applied at the start of the next run(). */
    PkcStatus (*push_input)(const PkcInput* events, size_t count);

    /* Savestates. The size is fixed for a configuration. */
    size_t (*state_size)(void);
    PkcStatus (*state_save)(void* buffer, size_t size);
    PkcStatus (*state_load)(const void* buffer, size_t size);
} PkcApi;

/* The core library's only export. Returns NULL when abi_major isn't the core's. The host
 * structure is copied; its strings must stay valid until shutdown(). */
typedef const PkcApi* (*PkcGetApiFn)(uint32_t abi_major, const PkcHost* host);
PKC_EXPORT const PkcApi* peekaboo_core_get_api(uint32_t abi_major, const PkcHost* host);

#ifdef __cplusplus
}
#endif

#endif /* PEEKABOO_CORE_H */
