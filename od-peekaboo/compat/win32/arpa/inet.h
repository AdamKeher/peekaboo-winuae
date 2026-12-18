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
/* iphlpapi.h too (SLIRP's DNS servers, bsdsocket's interfaces: the finishing run's part E3). It
 * brings ole2.h and rpcndr.h, whose "typedef unsigned char boolean" sysconfig.h's
 * "typedef int boolean" collides with, so it comes in here, first, with theirs renamed; slirp.h's
 * and bsdsock.cpp's own includes of it are then no-ops. */
#define boolean peekaboo_rpc_boolean
#include <iphlpapi.h>
#undef boolean
#undef WIN32

/* od-unix's sysconfig.h says HAVE_INET_ATON, so ethernet.cpp and SLIRP (the finishing run's part
 * E3) call the system's, which Winsock hasn't got. Dotted quads only, as SLIRP passes them. */
#ifndef PEEKABOO_INET_ATON
#define PEEKABOO_INET_ATON
static inline int inet_aton(const char* cp, struct in_addr* inp)
{
    return inet_pton(AF_INET, cp, inp) == 1;
}
#endif
