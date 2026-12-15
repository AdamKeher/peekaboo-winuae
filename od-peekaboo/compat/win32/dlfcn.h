/* od-peekaboo MinGW compat: <dlfcn.h> over LoadLibrary (od-peekaboo/win32/posix.cpp).
 *
 * dlopen() returns HMODULE, not void*: on Windows od-unix's UAE_DLHANDLE is HINSTANCE (the same
 * type), and C++ won't convert void* to it. */
#ifndef PEEKABOO_DLFCN_H
#define PEEKABOO_DLFCN_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef WIN32 /* minwindef.h's; see arpa/inet.h */

#define RTLD_LAZY 0x1
#define RTLD_NOW 0x2
#define RTLD_GLOBAL 0x100
#define RTLD_LOCAL 0

#ifdef __cplusplus
extern "C" {
#endif
HMODULE dlopen(const char* file, int mode);
void* dlsym(void* handle, const char* name);
int dlclose(void* handle);
char* dlerror(void);
#ifdef __cplusplus
}
#endif

#endif /* PEEKABOO_DLFCN_H */
