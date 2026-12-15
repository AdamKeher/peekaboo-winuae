/* od-peekaboo MinGW compat: the POSIX calls od-unix and od-generic use that MinGW lacks.
 *
 * Force-included into peekaboo_core's upstream objects on Windows (peekaboo/CMakeLists.txt) and
 * implemented in od-peekaboo/win32/posix.cpp. Declarations only: this is read before
 * sysconfig.h, which is where the Windows headers first come in. */
#ifndef PEEKABOO_POSIX_H
#define PEEKABOO_POSIX_H
#ifdef _WIN32

#include <stddef.h>
#include <sys/types.h>
#include <fcntl.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif
ssize_t pread(int fd, void* buf, size_t count, off_t offset);
ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset);
char* realpath(const char* path, char* resolved);
long sysconf(int name);
struct timeval;
int utimes(const char* path, const struct timeval* times);
int symlink(const char* target, const char* path);
#ifdef __cplusplus
}
#endif

#define _SC_PAGESIZE 30
#define _SC_PAGE_SIZE _SC_PAGESIZE
#define _SC_NPROCESSORS_ONLN 84
#define _SC_PHYS_PAGES 85

#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif

#define timegm _mkgmtime

#endif /* _WIN32 */
#endif /* PEEKABOO_POSIX_H */
