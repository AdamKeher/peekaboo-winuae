/*
 * peekaboo_threads.h - what the core keeps per thread, without the compiler's thread-locals
 * (2.0.9).
 *
 * The host builds each machine in a fresh image of the library: it closes the library and opens
 * it again (WinUAE's state is global, and this core builds one machine per image). macOS's dyld
 * never unloads an image that has thread-local variables, and glibc keeps one loaded while a
 * thread still has a thread_local destructor to run (api.cpp's last error was a std::string).
 * Either way the reopen handed back the image of the last machine, which refused the next one
 * ("a machine already exists"). These are the values the core and WinUAE's 86Box glue kept per
 * thread; od-peekaboo/threads.cpp keeps them in one pthread key's block per thread, released by
 * libc's free() as the thread ends, so nothing of the library is called after it has gone. On
 * Windows, which unloads a DLL with thread-locals, the block is a thread_local.
 */
#ifndef PEEKABOO_THREADS_H
#define PEEKABOO_THREADS_H

#ifdef __cplusplus
extern "C" {
#endif

struct gfxchip;

struct PeekabooThreadValues
{
    struct gfxchip* gfx_chip; /* 86box/winuae/86box_video.cpp: the board a card thread works for */
    int codegen_overflow;     /* 86box/include/86box/vid_voodoo_codegen_arm64.h: code emission
                                 ran past its block */
    int lean_save;            /* od-peekaboo/state.cpp, F25: a state going to memory */
    char error[2048];         /* od-peekaboo/api.cpp: the thread's last_error() */
};

/* The calling thread's values, zeroed when the thread first asks. */
struct PeekabooThreadValues* peekaboo_thread_values(void);

#ifdef __cplusplus
}
#endif

#endif
