/* od-peekaboo MinGW compat: <arpa/inet.h> is Winsock on Windows.
 *
 * od-unix's sysconfig.h includes this first thing, so it is where the Windows headers first come
 * in. mingw-w64's minwindef.h then defines WIN32, which upstream's shared headers read as "the
 * od-win32 application" (include/picasso96.h picks picasso96_win.h on it). We are od-unix on the
 * Windows API, so take it back out. minwindef.h has an include guard and won't define it again. */
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#undef WIN32
