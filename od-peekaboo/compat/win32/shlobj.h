/* od-peekaboo MinGW compat: <shlobj.h> for od-win32/caps/caps_win32.cpp (WITH_CAPS), which wants
 * only SHGetFolderPath, to find CAPSImg.dll under Common Files. The real header brings in the
 * COM and RPC headers, whose byte and boolean clash with UAE's under MinGW. shell32 is linked. */
#ifndef PEEKABOO_SHLOBJ_H
#define PEEKABOO_SHLOBJ_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef WIN32 /* minwindef.h's; see arpa/inet.h */

#ifndef CSIDL_PROGRAM_FILES_COMMON
#define CSIDL_PROGRAM_FILES_COMMON 0x002b
#endif

#ifdef __cplusplus
extern "C" {
#endif
__declspec(dllimport) HRESULT WINAPI SHGetFolderPathA(HWND hwnd, int csidl, HANDLE token,
                                                      DWORD flags, LPSTR path);
#ifdef __cplusplus
}
#endif
#define SHGetFolderPath SHGetFolderPathA

#endif
