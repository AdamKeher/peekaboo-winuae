/*
 * serial.cpp - the rest of od-unix/serial.cpp's functions on Windows (termios, POSIX sockets).
 *
 * The port itself (openser, writeser, readser, setbaud ...: TCP and COM ports) is
 * od-peekaboo/hostio.cpp, PuAE's backend. What is left here has no host end in this core: the
 * UART's host serial mapping, its hsync poll and the Ethernet serial bridge.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "serial.h"

void host_serial_hsync(void) {}
bool host_serial_map_available(void) { return false; }
void host_serial_map_send(uae_u32) {}
uae_u32 host_serial_map_receive(void) { return 0; }
void host_serial_map_deactivate(void) {}
void enet_writeser(uae_u16) {}
int enet_readseravail(void) { return 0; }
int enet_readser(uae_u16*) { return 0; }
int enet_open(TCHAR*) { return 0; }
void enet_close(void) {}
