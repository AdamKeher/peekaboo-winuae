/*
 * logging.cpp - WinUAE's log and console, for a core inside the host's process.
 *
 * Replaces od-unix/logging.cpp, which writes to stderr and reads the debugger console from a
 * terminal (select() on stdin) or the Qt debugger window. Here the log goes to the host's sink
 * (PkcHost::log) and to the in-memory capture save_log() reads. There is no console yet: the
 * debugger's command line becomes PkcApi::debug_command in phase 2, which will feed
 * console_get() and collect target_console_out().
 */
#include "sysconfig.h"
#include "sysdeps.h"
#include "od-generic/console.h"

#include "debug.h"
#include "uae.h"

#include "layer.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <mutex>
#include <string>
#include <vector>

int console_logging;
int always_flush_log;
TCHAR* conlogfile;
FILE* debugfile;
int consoleopen;

static constexpr size_t LOG_CAPTURE_LIMIT = 256 * 1024;

static std::mutex log_mutex;
static std::string log_capture;
static bool log_line_start = true;

static void capture_log_bytes(const char* text, size_t len)
{
    if (len >= LOG_CAPTURE_LIMIT) {
        log_capture.assign(text + len - LOG_CAPTURE_LIMIT, LOG_CAPTURE_LIMIT);
        return;
    }
    if (log_capture.size() + len > LOG_CAPTURE_LIMIT) {
        log_capture.erase(0, log_capture.size() + len - LOG_CAPTURE_LIMIT);
    }
    log_capture.append(text, len);
}

static void log_write_locked(const char* text, size_t len)
{
    if (!text || len == 0) {
        return;
    }
    pkl_log(1, text, len);
    if (debugfile) {
        fwrite(text, 1, len, debugfile);
        if (always_flush_log) {
            fflush(debugfile);
        }
    }
    capture_log_bytes(text, len);
}

static void vlog_write(const char* format, va_list ap, bool timestamp)
{
    va_list size_args;
    va_copy(size_args, ap);
    const int needed = vsnprintf(NULL, 0, format, size_args);
    va_end(size_args);
    if (needed <= 0) {
        return;
    }
    std::vector<char> buffer(size_t(needed) + 1);
    vsnprintf(buffer.data(), buffer.size(), format, ap);

    std::lock_guard<std::mutex> lock(log_mutex);
    /* Like Windows, each new line starts with the host time and beam position. */
    if (timestamp && log_line_start) {
        const TCHAR* ts = write_log_get_ts();
        if (ts) {
            log_write_locked(ts, strlen(ts));
        }
    }
    log_write_locked(buffer.data(), size_t(needed));
    log_line_start = buffer[size_t(needed) - 1] == '\n';
}

void target_console_out(const TCHAR* text, bool buffered)
{
    if (buffered || !text) {
        return;
    }
    std::lock_guard<std::mutex> lock(log_mutex);
    log_write_locked(text, strlen(text));
}

void write_log(const char* format, ...)
{
    va_list ap;
    va_start(ap, format);
    vlog_write(format, ap, true);
    va_end(ap);
}

void write_logx(const TCHAR* format, ...)
{
    va_list ap;
    va_start(ap, format);
    vlog_write(format, ap, false);
    va_end(ap);
}

void write_dlog(const TCHAR* format, ...)
{
    va_list ap;
    va_start(ap, format);
    vlog_write(format, ap, false);
    va_end(ap);
}

int read_log(void)
{
    return 0;
}

void flush_log(void)
{
    if (debugfile) {
        fflush(debugfile);
    }
}

void logging_init(void)
{
}

uae_u8* save_log(int, size_t* len)
{
    if (!len) {
        return NULL;
    }
    std::lock_guard<std::mutex> lock(log_mutex);
    size_t size = log_capture.size();
    size_t offset = 0;
    if (*len > 0 && size > *len) {
        offset = size - *len;
        size = *len;
    }
    if (size == 0) {
        *len = 0;
        return NULL;
    }
    uae_u8* dst = xmalloc(uae_u8, size + 1);
    if (!dst) {
        *len = 0;
        return NULL;
    }
    memcpy(dst, log_capture.data() + offset, size);
    dst[size] = 0;
    *len = size + 1;
    return dst;
}

FILE* log_open(const TCHAR* name, int append, int, TCHAR*)
{
    return fopen(name, append ? "ab" : "wb");
}

void log_close(FILE* f)
{
    if (f) {
        if (f == debugfile) {
            debugfile = NULL;
        }
        fclose(f);
    }
}

/* No console until phase 2 (PkcApi::debug_command). */
void close_console(void) { consoleopen = 0; }
void open_console(void) {}
bool is_interactive_console(void) { return false; }
void reopen_console(void) {}
void activate_console(void) {}
void deactivate_console(void) {}
void set_console_input_mode(int) {}
bool is_console_open(void) { return false; }
void console_flush(void) {}
int console_get(TCHAR* out, int maxlen)
{
    if (out && maxlen > 0) {
        out[0] = 0;
    }
    return -1;
}
bool console_isch(void) { return false; }
TCHAR console_getch(void) { return 0; }
void debugger_change(int) {}

void jit_abort(const char* format, ...)
{
    char buffer[4096];
    va_list ap;
    va_start(ap, format);
    vsnprintf(buffer, sizeof(buffer), format, ap);
    va_end(ap);
    write_log("JIT: Serious error: %s\n", buffer);
    uae_reset(1, 0);
}

void f_out(void*, const TCHAR* format, ...)
{
    va_list ap;
    va_start(ap, format);
    vlog_write(format, ap, false);
    va_end(ap);
}

TCHAR* buf_out(TCHAR* buffer, int* bufsize, const TCHAR* format, ...)
{
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(buffer, *bufsize, format, ap);
    va_end(ap);
    if (n >= 0 && n < *bufsize) {
        *bufsize -= n;
        return buffer + n;
    }
    return buffer;
}
