/*
 * posix.cpp - the POSIX calls od-unix and od-generic use that MinGW lacks, over the Windows API.
 * Declared in od-peekaboo/compat/win32 (peekaboo_posix.h, dlfcn.h, sys/statvfs.h).
 */
#ifdef _WIN32

#include <windows.h>
#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/utime.h>
#include <winsock2.h>

#include "peekaboo_posix.h"
#include "dlfcn.h"
#include "sys/statvfs.h"

namespace {

bool fill_overlapped(OVERLAPPED* ov, off_t offset)
{
    if (offset < 0) {
        errno = EINVAL;
        return false;
    }
    memset(ov, 0, sizeof *ov);
    const uint64_t at = uint64_t(offset);
    ov->Offset = DWORD(at & 0xffffffffu);
    ov->OffsetHigh = DWORD(at >> 32);
    return true;
}

HANDLE os_handle(int fd)
{
    const intptr_t h = _get_osfhandle(fd);
    if (h == -1) {
        errno = EBADF;
        return INVALID_HANDLE_VALUE;
    }
    return HANDLE(h);
}

thread_local char dl_error[256];
thread_local bool dl_error_set;

void set_dl_error(const char* what)
{
    const DWORD code = GetLastError();
    snprintf(dl_error, sizeof dl_error, "%s failed (Windows error %lu)", what, (unsigned long)code);
    dl_error_set = true;
}

} // namespace

extern "C" {

/* Positioned I/O. Unlike POSIX, this moves the descriptor's file position; od-unix's hardfile
 * code only does positioned I/O on its descriptors, so nothing relies on the position. */
ssize_t pread(int fd, void* buf, size_t count, off_t offset)
{
    OVERLAPPED ov;
    const HANDLE h = os_handle(fd);
    if (h == INVALID_HANDLE_VALUE || !fill_overlapped(&ov, offset)) {
        return -1;
    }
    DWORD got = 0;
    if (!ReadFile(h, buf, DWORD(count > 0x7fffffff ? 0x7fffffff : count), &got, &ov)) {
        if (GetLastError() == ERROR_HANDLE_EOF) {
            return 0;
        }
        errno = EIO;
        return -1;
    }
    return ssize_t(got);
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset)
{
    OVERLAPPED ov;
    const HANDLE h = os_handle(fd);
    if (h == INVALID_HANDLE_VALUE || !fill_overlapped(&ov, offset)) {
        return -1;
    }
    DWORD put = 0;
    if (!WriteFile(h, buf, DWORD(count > 0x7fffffff ? 0x7fffffff : count), &put, &ov)) {
        errno = GetLastError() == ERROR_DISK_FULL ? ENOSPC : EIO;
        return -1;
    }
    return ssize_t(put);
}

/* Like POSIX: fails when the path doesn't exist. Separators come back as '/', which is what
 * od-unix's path code expects and what Windows accepts. */
char* realpath(const char* path, char* resolved)
{
    if (!path) {
        errno = EINVAL;
        return nullptr;
    }
    char full[MAX_PATH * 4];
    if (!_fullpath(full, path, sizeof full)) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    if (GetFileAttributesA(full) == INVALID_FILE_ATTRIBUTES) {
        errno = ENOENT;
        return nullptr;
    }
    for (char* p = full; *p; p++) {
        if (*p == '\\') {
            *p = '/';
        }
    }
    if (!resolved) {
        return _strdup(full);
    }
    /* Callers pass PATH_MAX bytes, which is MinGW's 260 or od-unix's 1000 depending on which
     * header came first: assume the smaller. */
    if (strlen(full) >= 260) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    strcpy(resolved, full);
    return resolved;
}

/* Seconds only, like stat() on Windows. NULL means now. */
int utimes(const char* path, const struct timeval* times)
{
    if (!times) {
        return _utime64(path, nullptr);
    }
    struct __utimbuf64 t;
    t.actime = times[0].tv_sec;
    t.modtime = times[1].tv_sec;
    return _utime64(path, &t);
}

/* Windows symbolic links need a privilege most users don't have; Amiga soft links aren't
 * supported on a Windows host directory, as in WinUAE for Windows. */
int symlink(const char*, const char*)
{
    errno = EPERM;
    return -1;
}

long sysconf(int name)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    switch (name) {
    case _SC_PAGESIZE:
        return long(si.dwPageSize);
    case _SC_NPROCESSORS_ONLN:
        return long(si.dwNumberOfProcessors);
    case _SC_PHYS_PAGES: {
        MEMORYSTATUSEX ms;
        ms.dwLength = sizeof ms;
        if (!GlobalMemoryStatusEx(&ms) || si.dwPageSize == 0) {
            return -1;
        }
        const unsigned long long pages = ms.ullTotalPhys / si.dwPageSize;
        return pages > 0x7fffffffull ? 0x7fffffffL : long(pages);
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

int statvfs(const char* path, struct statvfs* buf)
{
    if (!path || !buf) {
        errno = EINVAL;
        return -1;
    }
    ULARGE_INTEGER avail, total, free_bytes;
    if (!GetDiskFreeSpaceExA(path, &avail, &total, &free_bytes)) {
        errno = ENOENT;
        return -1;
    }
    memset(buf, 0, sizeof *buf);
    buf->f_bsize = 512;
    buf->f_frsize = 512;
    buf->f_blocks = total.QuadPart / 512;
    buf->f_bfree = free_bytes.QuadPart / 512;
    buf->f_bavail = avail.QuadPart / 512;
    buf->f_namemax = 255;
    return 0;
}

HMODULE dlopen(const char* file, int)
{
    HMODULE module = file ? LoadLibraryA(file) : GetModuleHandleA(nullptr);
    if (!module) {
        set_dl_error("LoadLibrary");
    }
    return module;
}

void* dlsym(void* handle, const char* name)
{
    FARPROC proc = GetProcAddress(static_cast<HMODULE>(handle), name);
    if (!proc) {
        set_dl_error("GetProcAddress");
    }
    return reinterpret_cast<void*>(proc);
}

int dlclose(void* handle)
{
    if (!FreeLibrary(static_cast<HMODULE>(handle))) {
        set_dl_error("FreeLibrary");
        return -1;
    }
    return 0;
}

char* dlerror(void)
{
    if (!dl_error_set) {
        return nullptr;
    }
    dl_error_set = false;
    return dl_error;
}

} // extern "C"

#endif /* _WIN32 */
