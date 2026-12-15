/*
 * serial.cpp - the host side of the Amiga serial port on Windows. PHASE 0 STUB.
 *
 * Stands in for od-unix/serial.cpp (termios, POSIX sockets) on Windows: the port is always
 * closed. Phase 1 replaces it with a real backend (COM ports and TCP, and Peekaboo's own serial
 * capture), from od-win32/serial_win32.cpp where that file stands alone.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "serial.h"

int openser(const TCHAR*) { return 0; }
void closeser(void) {}
int readser(uae_u8*) { return 0; }
int readseravail(bool* breakcond)
{
    if (breakcond) {
        *breakcond = false;
    }
    return 0;
}
void host_serial_hsync(void) {}
void writeser_flush(void) {}
void writeser(int) {}
void flushser(void) {}
void getserstat(int* pstatus)
{
    if (pstatus) {
        *pstatus = 0;
    }
}
void setserstat(int, int) {}
int setbaud(int, int org_baud) { return org_baud; }
int checkserwrite(int) { return 1; }
void serialuartbreak(int) {}
bool host_serial_map_available(void) { return false; }
void host_serial_map_send(uae_u32) {}
uae_u32 host_serial_map_receive(void) { return 0; }
void host_serial_map_deactivate(void) {}
void enet_writeser(uae_u16) {}
int enet_readseravail(void) { return 0; }
int enet_readser(uae_u16*) { return 0; }
int enet_open(TCHAR*) { return 0; }
void enet_close(void) {}
