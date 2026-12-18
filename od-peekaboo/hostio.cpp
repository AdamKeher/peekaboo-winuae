/*
 * Peekaboo's core: the host ends of the Amiga's serial and parallel ports, and the serial output
 * the API streams (phase 2 part E, Q8 #5).
 *
 * PuAE's retrodep/adm_hostio.c (its patches 1210 and 1270), taken as it is but for the names:
 *
 *   serial   TCP://host:port          listen for one client (WinUAE's syntax)
 *            TCP://host:port/connect  connect out, and keep reconnecting
 *            COM3, \\.\COM10 ...       a host serial device
 *   parallel a file every byte the Amiga strobes out is appended to
 *
 * The serial half replaces od-peekaboo/win32/serial.cpp's stubs on Windows (WinUAE's UART,
 * serial.cpp, calls openser, writeser, readser, setbaud ...); other platforms keep
 * od-unix/serial.cpp. The printer replaces od-unix/parallel.cpp on every platform, which can
 * pipe to commands (lpr, gs, "|cmd"): here the parallel port only ever appends to the file the
 * host names. PuAE's MIDI (winmm, its 1220) is in on Windows (the finishing run's part E2): at
 * 31400 baud the UART's bytes go to the host's MIDI devices.
 *
 * It includes no UAE header (PuAE's reason: its parser.h typedefs SOCKET and the Win32 comm
 * structures, which collide with the real ones); the two prefs it needs come from api.cpp.
 * Everything runs on the emulation thread except the setters and the status, which the API
 * calls while that thread is parked; a setter only leaves a request for the next frame end.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
typedef SOCKET adm_sock_t;
#define ADM_BAD_SOCKET INVALID_SOCKET
#define adm_closesocket closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>
typedef int adm_sock_t;
#define ADM_BAD_SOCKET (-1)
#define adm_closesocket close
#endif

/* parser.h's modem-status bits, which serial_host.c tests. Not the system's TIOCM_*. */
#define ADM_TIOCM_CAR 1
#define ADM_TIOCM_DSR 2
#define ADM_TIOCM_RI 4
#define ADM_TIOCM_DTR 8
#define ADM_TIOCM_RTS 16
#define ADM_TIOCM_CTS 32

extern void write_log(const char *format, ...);
extern int peekaboo_hostio_prefs_hwctsrts(void);
extern int peekaboo_hostio_prefs_stopbits(void);

/* ------------------------------------------------------------------------------------- */
/* Status shared with the host                                                            */
/* ------------------------------------------------------------------------------------- */

enum
{
   ADM_SER_NONE = 0,
   ADM_SER_TCP_LISTEN = 1,
   ADM_SER_TCP_CONNECT = 2,
   ADM_SER_DEVICE = 3
};

/* The layout peekaboo_hostio_get_status() copies out. Append only. */
struct peekaboo_hostio_status
{
   int32_t serial_mode;    /* ADM_SER_* */
   int32_t serial_open;    /* listening, connecting or the device is open */
   int32_t serial_connected;
   uint32_t serial_tx;
   uint32_t serial_rx;
   uint32_t serial_dropped; /* bytes sent with nobody to receive them */
   int32_t serial_baud;
   char serial_name[256];
   char serial_peer[64];
   char serial_error[160];
   int32_t parallel_open;
   uint32_t parallel_bytes;
   char parallel_path[512];
   char parallel_error[160];
   int32_t midi_out_device;  /* -2 none, -1 the system mapper, 0.. a device */
   int32_t midi_in_device;   /* -1 none, 0.. a device */
   int32_t midi_active;      /* the UART is at 31250 baud and a device is open */
   uint32_t midi_out_messages;
   uint32_t midi_in_bytes;
   char midi_error[160];
};

static struct peekaboo_hostio_status st = {.midi_out_device = -2, .midi_in_device = -1};

#ifdef _WIN32

static void set_serial_error(const char *text)
{
   snprintf(st.serial_error, sizeof(st.serial_error), "%s", text ? text : "");
   if (text && text[0])
      write_log("SERIAL: %s\n", text);
}

static int sock_error(void)
{
#ifdef _WIN32
   return WSAGetLastError();
#else
   return errno;
#endif
}

static bool sock_would_block(void)
{
#ifdef _WIN32
   int e = WSAGetLastError();
   return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY;
#else
   return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS;
#endif
}

static uint64_t now_ms(void)
{
#ifdef _WIN32
   return GetTickCount64();
#else
   struct timeval tv;
   gettimeofday(&tv, NULL);
   return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
#endif
}

/* ------------------------------------------------------------------------------------- */
/* Serial state                                                                           */
/* ------------------------------------------------------------------------------------- */

static bool wsa_started;
static adm_sock_t listen_sock = ADM_BAD_SOCKET;
static adm_sock_t conn_sock = ADM_BAD_SOCKET;
static bool connect_pending;
static struct sockaddr_storage tcp_addr;
static int tcp_addrlen;
static uint64_t next_connect_ms;

#ifdef _WIN32
static HANDLE com_handle = INVALID_HANDLE_VALUE;
#else
static int com_fd = -1;
#endif
static bool com_break_seen;

static unsigned char rx_buf[4096];
static int rx_len, rx_pos;
static unsigned char tx_buf[16384];
static int tx_len;

/* The UART asks readseravail()/readser() once per byte period whether anything has arrived -
 * every scanline at the fast rates, ~15 kHz. Each empty answer used to be an accept(), recv()
 * or ReadFile() for nothing, on the emulation thread. An empty rx_buf is now refilled once
 * every RX_IDLE_POLL_EVERY asks; a burst then lands in one read and is served out of the
 * buffer, and peekaboo_hostio_poll() reads ahead once per frame besides. */
#define RX_IDLE_POLL_EVERY 16
static int rx_idle_polls;

/* Bytes tx_buf holds before the UART's own per-byte flush sends them. Anything less waits for
 * peekaboo_hostio_poll() at the end of the frame, so a stream goes out in frame-sized writes (one
 * TCP segment) rather than one send() per byte. */
#define TX_FLUSH_AT 256

static void set_nonblocking(adm_sock_t s)
{
#ifdef _WIN32
   u_long one = 1;
   ioctlsocket(s, FIONBIO, &one);
#else
   int flags = fcntl(s, F_GETFL, 0);
   fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
}

static void tcp_drop_client(const char *why)
{
   if (conn_sock == ADM_BAD_SOCKET)
      return;
   adm_closesocket(conn_sock);
   conn_sock = ADM_BAD_SOCKET;
   connect_pending = false;
   st.serial_connected = 0;
   st.serial_peer[0] = 0;
   rx_len = rx_pos = 0;
   tx_len = 0;
   write_log("SERIAL: %s disconnected (%s)\n",
             st.serial_mode == ADM_SER_TCP_LISTEN ? "client" : "server", why);
   if (st.serial_mode == ADM_SER_TCP_CONNECT)
      next_connect_ms = now_ms() + 1000;
}

static void describe_peer(const struct sockaddr *sa)
{
   char host[48] = "?";
   int port = 0;
   if (sa->sa_family == AF_INET)
   {
      const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
      inet_ntop(AF_INET, (void *)&in->sin_addr, host, sizeof(host));
      port = ntohs(in->sin_port);
   }
   else if (sa->sa_family == AF_INET6)
   {
      const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
      inet_ntop(AF_INET6, (void *)&in6->sin6_addr, host, sizeof(host));
      port = ntohs(in6->sin6_port);
   }
   snprintf(st.serial_peer, sizeof(st.serial_peer), "%s:%d", host, port);
}

static void tcp_accept_or_connect(void)
{
   if (st.serial_mode == ADM_SER_TCP_LISTEN)
   {
      if (conn_sock != ADM_BAD_SOCKET || listen_sock == ADM_BAD_SOCKET)
         return;
      struct sockaddr_storage peer;
#ifdef _WIN32
      int len = sizeof(peer);
#else
      socklen_t len = sizeof(peer);
#endif
      adm_sock_t s = accept(listen_sock, (struct sockaddr *)&peer, &len);
      if (s == ADM_BAD_SOCKET)
         return;
      set_nonblocking(s);
      conn_sock = s;
      st.serial_connected = 1;
      describe_peer((struct sockaddr *)&peer);
      write_log("SERIAL: client %s connected\n", st.serial_peer);
      return;
   }

   if (st.serial_mode != ADM_SER_TCP_CONNECT)
      return;

   if (conn_sock != ADM_BAD_SOCKET && connect_pending)
   {
      /* A non-blocking connect is done when the socket turns writable. */
      fd_set wfds, efds;
      struct timeval tv = {0, 0};
      FD_ZERO(&wfds);
      FD_ZERO(&efds);
      FD_SET(conn_sock, &wfds);
      FD_SET(conn_sock, &efds);
      int n = select((int)conn_sock + 1, NULL, &wfds, &efds, &tv);
      if (n <= 0)
         return;
      int err = 0;
#ifdef _WIN32
      int errlen = sizeof(err);
#else
      socklen_t errlen = sizeof(err);
#endif
      getsockopt(conn_sock, SOL_SOCKET, SO_ERROR, (char *)&err, &errlen);
      if (err != 0 || FD_ISSET(conn_sock, &efds))
      {
         adm_closesocket(conn_sock);
         conn_sock = ADM_BAD_SOCKET;
         connect_pending = false;
         next_connect_ms = now_ms() + 1000;
         char text[96];
         snprintf(text, sizeof(text), "connect to %s failed (%d), retrying", st.serial_name, err);
         snprintf(st.serial_error, sizeof(st.serial_error), "%s", text);
         return;
      }
      connect_pending = false;
      st.serial_connected = 1;
      st.serial_error[0] = 0;
      describe_peer((struct sockaddr *)&tcp_addr);
      write_log("SERIAL: connected to %s\n", st.serial_peer);
      return;
   }

   if (conn_sock != ADM_BAD_SOCKET || now_ms() < next_connect_ms)
      return;

   adm_sock_t s = socket(tcp_addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
   if (s == ADM_BAD_SOCKET)
   {
      next_connect_ms = now_ms() + 1000;
      return;
   }
   set_nonblocking(s);
   int one = 1;
   setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof(one));
   if (connect(s, (struct sockaddr *)&tcp_addr, tcp_addrlen) == 0)
   {
      conn_sock = s;
      st.serial_connected = 1;
      describe_peer((struct sockaddr *)&tcp_addr);
      return;
   }
   if (!sock_would_block())
   {
      adm_closesocket(s);
      next_connect_ms = now_ms() + 1000;
      return;
   }
   conn_sock = s;
   connect_pending = true;
}

static bool tcp_connected(void)
{
   tcp_accept_or_connect();
   return conn_sock != ADM_BAD_SOCKET && !connect_pending;
}

static int tcp_open(const char *spec)
{
   char host[256];
   char port[16] = "1234";
   bool connect_mode = false;

#ifdef _WIN32
   if (!wsa_started)
   {
      WSADATA wsa;
      if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
      {
         set_serial_error("WSAStartup failed");
         return 0;
      }
      wsa_started = true;
   }
#endif

   snprintf(host, sizeof(host), "%s", spec);
   char *slash = strchr(host, '/');
   if (slash)
   {
      *slash = 0;
      if (!strcmp(slash + 1, "connect"))
         connect_mode = true;
      else if (!strcmp(slash + 1, "wait"))
         write_log("SERIAL: '/wait' would stop the emulation until a client connects; listening "
                   "without it\n");
   }
   /* The last colon splits host from port, so [::1]:1234 and ::1:1234 both work. */
   char *colon = strrchr(host, ':');
   if (colon)
   {
      *colon = 0;
      if (colon[1])
         snprintf(port, sizeof(port), "%s", colon + 1);
   }
   char *name = host;
   size_t name_len = strlen(name);
   if (name_len >= 2 && name[0] == '[' && name[name_len - 1] == ']')
   {
      name[name_len - 1] = 0;
      name++;
   }
   if (!name[0])
      name = (char *)(connect_mode ? "127.0.0.1" : "0.0.0.0"); /* only read from here on */

   struct addrinfo hints, *res = NULL;
   memset(&hints, 0, sizeof(hints));
   hints.ai_family = AF_UNSPEC;
   hints.ai_socktype = SOCK_STREAM;
   hints.ai_flags = connect_mode ? 0 : AI_PASSIVE;
   int err = getaddrinfo(name, port, &hints, &res);
   if (err != 0 || !res)
   {
      char text[160];
      snprintf(text, sizeof(text), "cannot resolve %s:%s (%d)", name, port, err);
      set_serial_error(text);
      return 0;
   }
   memcpy(&tcp_addr, res->ai_addr, res->ai_addrlen);
   tcp_addrlen = (int)res->ai_addrlen;
   freeaddrinfo(res);

   if (connect_mode)
   {
      st.serial_mode = ADM_SER_TCP_CONNECT;
      next_connect_ms = 0;
      st.serial_open = 1;
      tcp_accept_or_connect();
      write_log("SERIAL: connecting to %s:%s\n", name, port);
      return 1;
   }

   adm_sock_t s = socket(tcp_addr.ss_family, SOCK_STREAM, IPPROTO_TCP);
   if (s == ADM_BAD_SOCKET)
   {
      set_serial_error("socket() failed");
      return 0;
   }
   int one = 1;
#ifdef _WIN32
   /* SO_REUSEADDR on Windows lets a second listener steal the port; exclusive is the safe
    * equivalent of the POSIX behaviour. */
   setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&one, sizeof(one));
#else
   setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof(one));
#endif
   if (bind(s, (struct sockaddr *)&tcp_addr, tcp_addrlen) != 0 || listen(s, 1) != 0)
   {
      char text[160];
      snprintf(text, sizeof(text), "cannot listen on %s:%s (%d)", name, port, sock_error());
      set_serial_error(text);
      adm_closesocket(s);
      return 0;
   }
   set_nonblocking(s);
   listen_sock = s;
   st.serial_mode = ADM_SER_TCP_LISTEN;
   st.serial_open = 1;
   write_log("SERIAL: listening on %s:%s\n", name, port);
   return 1;
}

static bool device_is_open(void)
{
#ifdef _WIN32
   return com_handle != INVALID_HANDLE_VALUE;
#else
   return com_fd >= 0;
#endif
}

#ifndef _WIN32
static speed_t posix_speed(long baud)
{
   static const struct
   {
      long baud;
      speed_t speed;
   } table[] = {{300, B300},       {600, B600},     {1200, B1200},   {2400, B2400},
                {4800, B4800},     {9600, B9600},   {19200, B19200}, {38400, B38400},
                {57600, B57600},   {115200, B115200}};
   speed_t best = B9600;
   for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
      if (table[i].baud <= baud)
         best = table[i].speed;
   return best;
}
#endif

static int device_open(const char *name)
{
#ifdef _WIN32
   char path[300];
   /* COM10 and up only open through the device namespace; it works for COM1-9 too. */
   if (!strncmp(name, "\\\\.\\", 4))
      snprintf(path, sizeof(path), "%s", name);
   else
      snprintf(path, sizeof(path), "\\\\.\\%s", name);
   HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
   if (h == INVALID_HANDLE_VALUE)
   {
      char text[160];
      snprintf(text, sizeof(text), "cannot open %s (error %lu)", name, (unsigned long)GetLastError());
      set_serial_error(text);
      return 0;
   }
   SetupComm(h, 65536, 65536);
   PurgeComm(h, PURGE_TXABORT | PURGE_RXABORT | PURGE_TXCLEAR | PURGE_RXCLEAR);
   COMMTIMEOUTS timeouts;
   memset(&timeouts, 0, sizeof(timeouts));
   /* MAXDWORD with zero totals: ReadFile returns at once with whatever has arrived. */
   timeouts.ReadIntervalTimeout = MAXDWORD;
   timeouts.WriteTotalTimeoutConstant = 50;
   SetCommTimeouts(h, &timeouts);
   DCB dcb;
   memset(&dcb, 0, sizeof(dcb));
   dcb.DCBlength = sizeof(dcb);
   GetCommState(h, &dcb);
   dcb.fBinary = TRUE;
   dcb.BaudRate = st.serial_baud > 0 ? (DWORD)st.serial_baud : 9600;
   dcb.ByteSize = 8;
   dcb.Parity = NOPARITY;
   dcb.fParity = FALSE;
   dcb.StopBits = peekaboo_hostio_prefs_stopbits() ? TWOSTOPBITS : ONESTOPBIT;
   dcb.fOutX = dcb.fInX = FALSE;
   dcb.fDsrSensitivity = FALSE;
   dcb.fOutxDsrFlow = FALSE;
   dcb.fDtrControl = DTR_CONTROL_ENABLE;
   if (peekaboo_hostio_prefs_hwctsrts())
   {
      dcb.fOutxCtsFlow = TRUE;
      dcb.fRtsControl = RTS_CONTROL_HANDSHAKE;
   }
   else
   {
      dcb.fOutxCtsFlow = FALSE;
      dcb.fRtsControl = RTS_CONTROL_ENABLE;
   }
   dcb.fAbortOnError = FALSE;
   if (!SetCommState(h, &dcb))
   {
      char text[160];
      snprintf(text, sizeof(text), "%s refused the line settings (error %lu)", name,
               (unsigned long)GetLastError());
      set_serial_error(text);
      CloseHandle(h);
      return 0;
   }
   com_handle = h;
#else
   int fd = open(name, O_RDWR | O_NOCTTY | O_NONBLOCK);
   if (fd < 0)
   {
      char text[160];
      snprintf(text, sizeof(text), "cannot open %s (%s)", name, strerror(errno));
      set_serial_error(text);
      return 0;
   }
   struct termios tio;
   if (tcgetattr(fd, &tio) == 0)
   {
      cfmakeraw(&tio);
      cfsetispeed(&tio, posix_speed(st.serial_baud > 0 ? st.serial_baud : 9600));
      cfsetospeed(&tio, posix_speed(st.serial_baud > 0 ? st.serial_baud : 9600));
      tio.c_cflag |= CLOCAL | CREAD;
      if (peekaboo_hostio_prefs_stopbits())
         tio.c_cflag |= CSTOPB;
      else
         tio.c_cflag &= ~CSTOPB;
#ifdef CRTSCTS
      if (peekaboo_hostio_prefs_hwctsrts())
         tio.c_cflag |= CRTSCTS;
      else
         tio.c_cflag &= ~CRTSCTS;
#endif
      tcsetattr(fd, TCSANOW, &tio);
   }
   com_fd = fd;
#endif
   st.serial_mode = ADM_SER_DEVICE;
   st.serial_open = 1;
   st.serial_connected = 1;
   write_log("SERIAL: opened %s\n", name);
   return 1;
}

static void device_close(void)
{
#ifdef _WIN32
   if (com_handle != INVALID_HANDLE_VALUE)
      CloseHandle(com_handle);
   com_handle = INVALID_HANDLE_VALUE;
#else
   if (com_fd >= 0)
      close(com_fd);
   com_fd = -1;
#endif
}

/* Move whatever has arrived into rx_buf. */
static void fill_rx(void)
{
   if (rx_pos >= rx_len)
      rx_pos = rx_len = 0;
   int space = (int)sizeof(rx_buf) - rx_len;
   if (space <= 0)
      return;

   if (st.serial_mode == ADM_SER_DEVICE)
   {
#ifdef _WIN32
      DWORD errors = 0;
      COMSTAT stat;
      if (ClearCommError(com_handle, &errors, &stat) && (errors & CE_BREAK))
         com_break_seen = true;
      DWORD got = 0;
      if (ReadFile(com_handle, rx_buf + rx_len, (DWORD)space, &got, NULL) && got > 0)
      {
         rx_len += (int)got;
         st.serial_rx += got;
      }
#else
      ssize_t got = read(com_fd, rx_buf + rx_len, (size_t)space);
      if (got > 0)
      {
         rx_len += (int)got;
         st.serial_rx += (uint32_t)got;
      }
#endif
      return;
   }

   if (!tcp_connected())
      return;
   int got = recv(conn_sock, (char *)rx_buf + rx_len, space, 0);
   if (got > 0)
   {
      rx_len += got;
      st.serial_rx += (uint32_t)got;
   }
   else if (got == 0)
      tcp_drop_client("closed by peer");
   else if (!sock_would_block())
      tcp_drop_client("receive error");
}

/* fill_rx() for the UART's per-byte poll: skipped while the last few came back empty. After a
 * read that found data the very next empty poll goes straight to the source again, so a
 * stream longer than rx_buf keeps flowing at full rate. */
static void fill_rx_for_uart(void)
{
   if (rx_pos < rx_len)
      return;
   if (++rx_idle_polls < RX_IDLE_POLL_EVERY)
      return;
   rx_idle_polls = 0;
   fill_rx();
   if (rx_pos < rx_len)
      rx_idle_polls = RX_IDLE_POLL_EVERY;
}

static void flush_tx(void)
{
   if (tx_len <= 0)
      return;
   int sent = 0;
   if (st.serial_mode == ADM_SER_DEVICE)
   {
#ifdef _WIN32
      DWORD wrote = 0;
      if (WriteFile(com_handle, tx_buf, (DWORD)tx_len, &wrote, NULL))
         sent = (int)wrote;
#else
      ssize_t wrote = write(com_fd, tx_buf, (size_t)tx_len);
      if (wrote > 0)
         sent = (int)wrote;
#endif
   }
   else if (tcp_connected())
   {
      int n = send(conn_sock, (const char *)tx_buf, tx_len, 0);
      if (n > 0)
         sent = n;
      else if (n < 0 && !sock_would_block())
      {
         tcp_drop_client("send error");
         return;
      }
   }
   else
   {
      st.serial_dropped += (uint32_t)tx_len;
      tx_len = 0;
      return;
   }
   if (sent > 0)
   {
      st.serial_tx += (uint32_t)sent;
      memmove(tx_buf, tx_buf + sent, (size_t)(tx_len - sent));
      tx_len -= sent;
   }
}

/* ------------------------------------------------------------------------------------- */
/* MIDI                                                                                   */
/* ------------------------------------------------------------------------------------- */

/* The Amiga has no MIDI port: MIDI interfaces hang off the serial port, and software sets
 * the UART to 31250 baud (SERPER's table rounds it to 31400). At that rate the byte stream
 * goes to the host MIDI devices instead of the serial target, as WinUAE does. */

static bool midi_ready;

#ifdef _WIN32 /* PuAE's winmm MIDI (1220; the finishing run's part E2) */
static HMIDIOUT midi_out;
static HMIDIIN midi_in;

/* Outgoing parser: running status, channel and system common lengths, SysEx buffered. */
static unsigned char midi_msg[3];
static int midi_msg_len, midi_msg_need;
static unsigned char midi_running_status;
static unsigned char midi_sysex[65536];
static int midi_sysex_len;
static bool midi_in_sysex;

/* Outgoing SysEx goes to the driver from one of these; midiOutLongMsg() keeps the buffer until
 * it has played it, which can be a long time for a dump. Waiting for that here (the first
 * version slept in a loop, on the emulation thread) stalled the machine for frames, so the
 * buffers are handed back lazily instead: whenever the next message needs one, and at close. */
#define MIDI_SYSEX_SLOTS 4
static MIDIHDR midi_sysex_hdr[MIDI_SYSEX_SLOTS];
static unsigned char midi_sysex_slot[MIDI_SYSEX_SLOTS][sizeof(midi_sysex)];
static bool midi_sysex_busy[MIDI_SYSEX_SLOTS];

/* Incoming bytes, filled by the winmm callback thread, drained by the UART. Single writer,
 * single reader. */
static unsigned char midi_in_ring[8192];
static volatile unsigned midi_in_head, midi_in_tail;

static void midi_in_push(unsigned char b)
{
   unsigned next = (midi_in_head + 1) & (sizeof(midi_in_ring) - 1);
   if (next == midi_in_tail)
      return; /* full: drop */
   midi_in_ring[midi_in_head] = b;
   midi_in_head = next;
   st.midi_in_bytes++;
}

static MIDIHDR midi_in_header;
static char midi_in_buffer[4096];

static void CALLBACK midi_in_callback(HMIDIIN h, UINT msg, DWORD_PTR instance, DWORD_PTR p1,
                                      DWORD_PTR p2)
{
   (void)h;
   (void)instance;
   (void)p2;
   if (msg == MIM_DATA)
   {
      unsigned char status = (unsigned char)(p1 & 0xff);
      int len = 3;
      if (status >= 0xf8 || status == 0xf6)
         len = 1;
      else if ((status & 0xf0) == 0xc0 || (status & 0xf0) == 0xd0 || status == 0xf1 ||
               status == 0xf3)
         len = 2;
      for (int i = 0; i < len; i++)
         midi_in_push((unsigned char)((p1 >> (8 * i)) & 0xff));
   }
   else if (msg == MIM_LONGDATA)
   {
      MIDIHDR *hdr = (MIDIHDR *)p1;
      for (DWORD i = 0; i < hdr->dwBytesRecorded; i++)
         midi_in_push((unsigned char)hdr->lpData[i]);
      /* Hand the buffer back for the next SysEx, unless the device is closing. */
      if (midi_in && hdr->dwBytesRecorded)
         midiInAddBuffer(midi_in, hdr, sizeof(*hdr));
   }
}

static void midi_send_short(void)
{
   DWORD packed = midi_msg[0] | ((DWORD)midi_msg[1] << 8) | ((DWORD)midi_msg[2] << 16);
   if (midi_out && midiOutShortMsg(midi_out, packed) == MMSYSERR_NOERROR)
      st.midi_out_messages++;
}

/* Give back every SysEx buffer the driver has finished with. Never waits: a buffer still
 * playing stays busy until a later call finds it done. With `force`, after midiOutReset() has
 * returned them all, the done flag is not consulted. */
static void midi_sysex_reclaim(bool force)
{
   for (int i = 0; i < MIDI_SYSEX_SLOTS; i++)
   {
      if (!midi_sysex_busy[i])
         continue;
      if (!force && !(midi_sysex_hdr[i].dwFlags & MHDR_DONE))
         continue;
      if (midi_out &&
          midiOutUnprepareHeader(midi_out, &midi_sysex_hdr[i], sizeof(MIDIHDR)) == MIDIERR_STILLPLAYING)
         continue;
      midi_sysex_busy[i] = false;
   }
}

static void midi_send_sysex(void)
{
   if (!midi_out || midi_sysex_len <= 0)
      return;
   midi_sysex_reclaim(false);
   int slot = -1;
   for (int i = 0; i < MIDI_SYSEX_SLOTS && slot < 0; i++)
      if (!midi_sysex_busy[i])
         slot = i;
   if (slot < 0)
   {
      /* Every buffer is still with the driver. Waiting for one would stall the emulation,
       * which is the one thing this path must never do; the message is dropped instead. */
      static bool reported;
      if (!reported)
      {
         reported = true;
         write_log("MIDI: %d SysEx messages in flight, dropping one\n", MIDI_SYSEX_SLOTS);
      }
      return;
   }
   MIDIHDR *hdr = &midi_sysex_hdr[slot];
   memset(hdr, 0, sizeof(*hdr));
   memcpy(midi_sysex_slot[slot], midi_sysex, (size_t)midi_sysex_len);
   hdr->lpData = (LPSTR)midi_sysex_slot[slot];
   hdr->dwBufferLength = (DWORD)midi_sysex_len;
   hdr->dwBytesRecorded = (DWORD)midi_sysex_len;
   if (midiOutPrepareHeader(midi_out, hdr, sizeof(*hdr)) != MMSYSERR_NOERROR)
      return;
   midi_sysex_busy[slot] = true;
   if (midiOutLongMsg(midi_out, hdr, sizeof(*hdr)) == MMSYSERR_NOERROR)
   {
      st.midi_out_messages++;
      return;
   }
   /* Refused outright: the driver never took it, so it can be unprepared at once. */
   midiOutUnprepareHeader(midi_out, hdr, sizeof(*hdr));
   midi_sysex_busy[slot] = false;
}

static void midi_write(unsigned char b)
{
   if (b >= 0xf8)
   {
      /* Real-time bytes may appear anywhere, even inside SysEx, and stand alone. */
      if (midi_out && midiOutShortMsg(midi_out, b) == MMSYSERR_NOERROR)
         st.midi_out_messages++;
      return;
   }
   if (midi_in_sysex)
   {
      if (midi_sysex_len < (int)sizeof(midi_sysex))
         midi_sysex[midi_sysex_len++] = b;
      if (b == 0xf7)
      {
         midi_send_sysex();
         midi_in_sysex = false;
         midi_sysex_len = 0;
      }
      return;
   }
   if (b == 0xf0)
   {
      midi_in_sysex = true;
      midi_sysex_len = 0;
      midi_sysex[midi_sysex_len++] = b;
      midi_running_status = 0;
      return;
   }
   if (b & 0x80)
   {
      midi_msg[0] = b;
      midi_msg[1] = midi_msg[2] = 0;
      midi_msg_len = 1;
      if (b >= 0xf0)
      {
         midi_running_status = 0;
         midi_msg_need = (b == 0xf2) ? 3 : (b == 0xf1 || b == 0xf3) ? 2 : 1;
      }
      else
      {
         midi_running_status = b;
         midi_msg_need = ((b & 0xf0) == 0xc0 || (b & 0xf0) == 0xd0) ? 2 : 3;
      }
   }
   else
   {
      if (midi_msg_len == 0)
      {
         if (!midi_running_status)
            return; /* a data byte with no status: nothing to attach it to */
         midi_msg[0] = midi_running_status;
         midi_msg_len = 1;
         midi_msg_need = ((midi_running_status & 0xf0) == 0xc0 ||
                          (midi_running_status & 0xf0) == 0xd0) ? 2 : 3;
      }
      if (midi_msg_len < 3)
         midi_msg[midi_msg_len++] = b;
   }
   if (midi_msg_len >= midi_msg_need)
   {
      midi_send_short();
      midi_msg_len = 0;
   }
}

static void midi_close(void)
{
   if (midi_in)
   {
      HMIDIIN h = midi_in;
      midiInStop(h);
      midiInReset(h);
      midi_in = NULL;
      midiInUnprepareHeader(h, &midi_in_header, sizeof(midi_in_header));
      midiInClose(h);
   }
   if (midi_out)
   {
      /* Reset returns every pending SysEx buffer, so all of them can be unprepared now. */
      midiOutReset(midi_out);
      midi_sysex_reclaim(true);
      midiOutClose(midi_out);
      midi_out = NULL;
   }
   if (midi_ready)
      write_log("MIDI: closed\n");
   midi_ready = false;
   midi_msg_len = 0;
   midi_running_status = 0;
   midi_in_sysex = false;
   midi_in_head = midi_in_tail = 0;
   st.midi_active = 0;
}

static void midi_open(void)
{
   midi_close();
   st.midi_error[0] = 0;
   if (st.midi_out_device >= -1)
   {
      UINT id = st.midi_out_device == -1 ? MIDI_MAPPER : (UINT)st.midi_out_device;
      MMRESULT r = midiOutOpen(&midi_out, id, 0, 0, CALLBACK_NULL);
      if (r != MMSYSERR_NOERROR)
      {
         midi_out = NULL;
         snprintf(st.midi_error, sizeof(st.midi_error), "cannot open MIDI out %d (error %u)",
                  (int)st.midi_out_device, (unsigned)r);
      }
   }
   if (st.midi_in_device >= 0)
   {
      MMRESULT r = midiInOpen(&midi_in, (UINT)st.midi_in_device, (DWORD_PTR)midi_in_callback, 0,
                              CALLBACK_FUNCTION);
      if (r == MMSYSERR_NOERROR)
      {
         memset(&midi_in_header, 0, sizeof(midi_in_header));
         midi_in_header.lpData = midi_in_buffer;
         midi_in_header.dwBufferLength = sizeof(midi_in_buffer);
         midiInPrepareHeader(midi_in, &midi_in_header, sizeof(midi_in_header));
         midiInAddBuffer(midi_in, &midi_in_header, sizeof(midi_in_header));
         midiInStart(midi_in);
      }
      else
      {
         midi_in = NULL;
         snprintf(st.midi_error, sizeof(st.midi_error), "cannot open MIDI in %d (error %u)",
                  (int)st.midi_in_device, (unsigned)r);
      }
   }
   midi_ready = midi_out != NULL || midi_in != NULL;
   st.midi_active = midi_ready ? 1 : 0;
   if (midi_ready)
      write_log("MIDI: open (out %d, in %d)\n", (int)st.midi_out_device, (int)st.midi_in_device);
}

static int midi_read_avail(void)
{
   return (int)((midi_in_head - midi_in_tail) & (sizeof(midi_in_ring) - 1));
}

static int midi_read(void)
{
   if (midi_in_head == midi_in_tail)
      return -1;
   int b = midi_in_ring[midi_in_tail];
   midi_in_tail = (midi_in_tail + 1) & (sizeof(midi_in_ring) - 1);
   return b;
}
#else
/* MIDI needs CoreMIDI or ALSA here, neither of which this build links. */
static void midi_close(void)
{
   midi_ready = false;
   st.midi_active = 0;
}

static void midi_open(void)
{
   snprintf(st.midi_error, sizeof(st.midi_error), "MIDI over the serial port is not built into this core");
}

static void midi_write(unsigned char b)
{
   (void)b;
}

static int midi_read_avail(void)
{
   return 0;
}

static int midi_read(void)
{
   return -1;
}
#endif

static bool midi_wanted(void)
{
   return st.midi_out_device >= -1 || st.midi_in_device >= 0;
}

/* ------------------------------------------------------------------------------------- */
/* The functions serial_host.c calls (declared in parser.h)                               */
/* ------------------------------------------------------------------------------------- */

void closeser(void)
{
   /* Bytes batched since the last frame boundary would otherwise go with the connection. */
   flush_tx();
   if (conn_sock != ADM_BAD_SOCKET)
      adm_closesocket(conn_sock);
   conn_sock = ADM_BAD_SOCKET;
   if (listen_sock != ADM_BAD_SOCKET)
      adm_closesocket(listen_sock);
   listen_sock = ADM_BAD_SOCKET;
   connect_pending = false;
   device_close();
   midi_close();
   if (st.serial_open)
      write_log("SERIAL: closed %s\n", st.serial_name);
   st.serial_mode = ADM_SER_NONE;
   st.serial_open = 0;
   st.serial_connected = 0;
   st.serial_peer[0] = 0;
   rx_len = rx_pos = 0;
   tx_len = 0;
   com_break_seen = false;
}

int openser(const char *sername)
{
   closeser();
   st.serial_error[0] = 0;
   st.serial_tx = st.serial_rx = st.serial_dropped = 0;
   snprintf(st.serial_name, sizeof(st.serial_name), "%s", sername ? sername : "");
   if (!sername || !sername[0])
      return 0;
   if (!strncmp(sername, "TCP://", 6) || !strncmp(sername, "tcp://", 6))
      return tcp_open(sername + 6);
   if (!strncmp(sername, "TCP:", 4) || !strncmp(sername, "tcp:", 4))
      return tcp_open(sername + 4);
   return device_open(sername);
}

/* Called by the UART once per byte period while it has something to shift out. Only a
 * buffer worth sending goes now; the tail of a burst waits for peekaboo_hostio_poll(). */
void writeser_flush(void)
{
   if (tx_len >= TX_FLUSH_AT)
      flush_tx();
}

void writeser(int c)
{
   if (midi_ready)
   {
      midi_write((unsigned char)c);
      return;
   }
   if (st.serial_mode == ADM_SER_NONE)
      return;
   if (tx_len >= (int)sizeof(tx_buf))
   {
      flush_tx();
      if (tx_len >= (int)sizeof(tx_buf))
      {
         st.serial_dropped++;
         return;
      }
   }
   tx_buf[tx_len++] = (unsigned char)c;
   /* Not flushed here: writeser_flush() and peekaboo_hostio_poll() batch it with its neighbours. */
}

int checkserwrite(int spaceneeded)
{
   if (midi_ready || st.serial_mode == ADM_SER_NONE)
      return 1;
   if (tx_len + spaceneeded > (int)sizeof(tx_buf))
      flush_tx();
   return tx_len + spaceneeded <= (int)sizeof(tx_buf);
}

void flushser(void)
{
   fill_rx();
   rx_len = rx_pos = 0;
}

int readseravail(bool *breakcond)
{
   if (breakcond)
      *breakcond = false;
   if (midi_ready)
      return midi_read_avail();
   if (st.serial_mode == ADM_SER_NONE)
      return 0;
   fill_rx_for_uart();
   if (breakcond && com_break_seen)
   {
      *breakcond = true;
      com_break_seen = false;
   }
   return rx_len - rx_pos;
}

int readser(unsigned char *buffer)
{
   if (midi_ready)
   {
      int b = midi_read();
      if (b < 0)
         return 0;
      *buffer = b;
      return 1;
   }
   if (st.serial_mode == ADM_SER_NONE)
      return 0;
   fill_rx_for_uart();
   if (rx_pos >= rx_len)
      return 0;
   *buffer = rx_buf[rx_pos++];
   return 1;
}

void serialuartbreak(int v)
{
   if (st.serial_mode != ADM_SER_DEVICE)
      return;
#ifdef _WIN32
   if (v)
      SetCommBreak(com_handle);
   else
      ClearCommBreak(com_handle);
#else
   ioctl(com_fd, v ? TIOCSBRK : TIOCCBRK);
#endif
}

void getserstat(int *pstatus)
{
   int status = 0;
   if (st.serial_mode == ADM_SER_DEVICE)
   {
#ifdef _WIN32
      DWORD lines = 0;
      if (GetCommModemStatus(com_handle, &lines))
      {
         if (lines & MS_CTS_ON)
            status |= ADM_TIOCM_CTS;
         if (lines & MS_DSR_ON)
            status |= ADM_TIOCM_DSR;
         if (lines & MS_RING_ON)
            status |= ADM_TIOCM_RI;
         if (lines & MS_RLSD_ON)
            status |= ADM_TIOCM_CAR;
      }
#else
      int lines = 0;
      if (ioctl(com_fd, TIOCMGET, &lines) == 0)
      {
         if (lines & TIOCM_CTS)
            status |= ADM_TIOCM_CTS;
         if (lines & TIOCM_DSR)
            status |= ADM_TIOCM_DSR;
         if (lines & TIOCM_RI)
            status |= ADM_TIOCM_RI;
         if (lines & TIOCM_CAR)
            status |= ADM_TIOCM_CAR;
      }
#endif
   }
   else if (st.serial_mode != ADM_SER_NONE)
   {
      /* A socket has no modem lines. Clear to send always, carrier while a peer is there:
       * what a null-modem cable to a live machine looks like. */
      status = ADM_TIOCM_CTS | ADM_TIOCM_DSR;
      if (tcp_connected())
         status |= ADM_TIOCM_CAR;
   }
   *pstatus = status;
}

void setserstat(int mask, int onoff)
{
   if (st.serial_mode != ADM_SER_DEVICE)
      return;
#ifdef _WIN32
   if (mask & ADM_TIOCM_DTR)
      EscapeCommFunction(com_handle, onoff ? SETDTR : CLRDTR);
   if ((mask & ADM_TIOCM_RTS) && !peekaboo_hostio_prefs_hwctsrts())
      EscapeCommFunction(com_handle, onoff ? SETRTS : CLRRTS);
#else
   int bits = 0;
   if (mask & ADM_TIOCM_DTR)
      bits |= TIOCM_DTR;
   if ((mask & ADM_TIOCM_RTS) && !peekaboo_hostio_prefs_hwctsrts())
      bits |= TIOCM_RTS;
   if (bits)
      ioctl(com_fd, onoff ? TIOCMBIS : TIOCMBIC, &bits);
#endif
}

int setbaud(int baud, int origbaud)
{
   (void)origbaud;
   st.serial_baud = (int32_t)baud;
   if (baud == 31400 && midi_wanted())
   {
      if (!midi_ready)
         midi_open();
      return 1;
   }
   if (midi_ready)
      midi_close();
   if (st.serial_mode != ADM_SER_DEVICE)
      return 1;
#ifdef _WIN32
   DCB dcb;
   memset(&dcb, 0, sizeof(dcb));
   dcb.DCBlength = sizeof(dcb);
   if (!GetCommState(com_handle, &dcb))
      return 0;
   dcb.BaudRate = (DWORD)baud;
   if (!SetCommState(com_handle, &dcb))
   {
      write_log("SERIAL: %s refused %d baud\n", st.serial_name, baud);
      return 0;
   }
#else
   struct termios tio;
   if (tcgetattr(com_fd, &tio) != 0)
      return 0;
   cfsetispeed(&tio, posix_speed(baud));
   cfsetospeed(&tio, posix_speed(baud));
   tcsetattr(com_fd, TCSANOW, &tio);
#endif
   return 1;
}
#endif /* _WIN32 */

/* ------------------------------------------------------------------------------------- */
/* Parallel port: a capture file                                                          */
/* ------------------------------------------------------------------------------------- */

static FILE *prt_file;
static bool prt_dirty;

int isprinter(void)
{
   return st.parallel_path[0] ? 1 : 0;
}

int isprinteropen(void)
{
   return prt_file != NULL;
}

static void printer_close(void)
{
   if (prt_file)
      fclose(prt_file);
   prt_file = NULL;
   prt_dirty = false;
   st.parallel_open = 0;
}

void doprinter(unsigned char val)
{
   if (!st.parallel_path[0])
      return;
   if (!prt_file)
   {
      prt_file = fopen(st.parallel_path, "ab");
      if (!prt_file)
      {
         snprintf(st.parallel_error, sizeof(st.parallel_error), "cannot open %s for writing",
                  st.parallel_path);
         return;
      }
      st.parallel_error[0] = 0;
      st.parallel_open = 1;
   }
   fputc(val, prt_file);
   st.parallel_bytes++;
   prt_dirty = true;
}

void flushprinter(void)
{
   if (prt_file)
      fflush(prt_file);
   prt_dirty = false;
}

void closeprinter(void)
{
   printer_close();
}

/* ------------------------------------------------------------------------------------- */
/* Host control                                                                           */
/* ------------------------------------------------------------------------------------- */

static char serial_request[256];
static volatile int serial_request_pending;
static bool serial_request_seen; /* the host has ever set a port */
static char parallel_request[512];
static volatile int parallel_request_pending;
static int midi_request_out = -2, midi_request_in = -1;
static volatile int midi_request_pending;
static bool midi_request_seen;

/* The serial device for the next frame end: a name openser() takes, or "" for none. */
int peekaboo_serial_set_port(const char *name)
{
   snprintf(serial_request, sizeof(serial_request), "%s", name ? name : "");
   serial_request_seen = true;
   serial_request_pending = 1;
   return 1;
}

/* The file the parallel port appends to, or "" to disconnect it. */
int peekaboo_parallel_set_output(const char *path)
{
   snprintf(parallel_request, sizeof(parallel_request), "%s", path ? path : "");
   parallel_request_pending = 1;
   return 1;
}

/* The host's MIDI devices (peekaboo.midi.out / .in): out -2 none, -1 the system mapper, 0.. a
 * device; in -1 none, 0.. a device. Taken up at the next frame end. */
int peekaboo_midi_set_devices(int out_device, int in_device)
{
   midi_request_out = out_device < -2 ? -2 : out_device;
   midi_request_in = in_device < -1 ? -1 : in_device;
   midi_request_seen = true;
   midi_request_pending = 1;
   return 1;
}

/* For the layer (media.cpp), which mirrors them into the prefs' host_midi*dev so serial_open()
 * knows an empty serial port still has somewhere to send bytes. Returns 1 when a request was
 * waiting. */
int peekaboo_hostio_take_midi_request(int *out_device, int *in_device)
{
   *out_device = midi_request_out;
   *in_device = midi_request_in;
   if (!midi_request_pending)
      return 0;
   midi_request_pending = 0;
   return 1;
}

int peekaboo_hostio_midi_request_seen(void)
{
   return midi_request_seen ? 1 : 0;
}

/* After the layer re-opened the port for new MIDI devices: take them, and if the UART is already
 * at MIDI speed open them now rather than waiting for the next SERPER write. */
void peekaboo_hostio_apply_midi(int out_device, int in_device)
{
   st.midi_out_device = out_device;
   st.midi_in_device = in_device;
#ifdef _WIN32 /* the serial half and its MIDI are Windows-only; elsewhere od-unix/serial.cpp */
   midi_close();
   if (st.serial_baud == 31400 && midi_wanted())
      midi_open();
#endif
}

/* Copies up to `size` bytes of the status struct; returns the struct's full size. */
int peekaboo_hostio_get_status(void *out, int size)
{
   int full = (int)sizeof(st);
   if (out && size > 0)
      memcpy(out, &st, (size_t)(size < full ? size : full));
   return full;
}

/* For the layer (api.cpp): whether a port request is waiting (copied to `out`), and the port the
 * host last asked for, so a machine reload can re-open it. */
int peekaboo_hostio_take_serial_request(char *out, int len)
{
   if (!serial_request_pending)
      return 0;
   serial_request_pending = 0;
   snprintf(out, (size_t)len, "%s", serial_request);
   return 1;
}

const char *peekaboo_hostio_wanted_serial_port(void)
{
   return serial_request_seen ? serial_request : NULL;
}

/* Once a frame, at its end, on the emulation thread. */
void peekaboo_hostio_poll(void)
{
   if (parallel_request_pending)
   {
      parallel_request_pending = 0;
      printer_close();
      snprintf(st.parallel_path, sizeof(st.parallel_path), "%s", parallel_request);
      st.parallel_error[0] = 0;
      if (st.parallel_path[0])
         write_log("PARALLEL: output to %s\n", st.parallel_path);
   }
   if (prt_dirty)
      flushprinter();

#ifdef _WIN32
   if (st.serial_mode == ADM_SER_TCP_LISTEN || st.serial_mode == ADM_SER_TCP_CONNECT)
   {
      tcp_accept_or_connect();
      flush_tx();
      /* The UART only reads while it can take a byte, so a peer that hung up would look
       * connected until the guest next listened. Reading ahead into rx_buf notices it. */
      if (conn_sock != ADM_BAD_SOCKET && !connect_pending)
         fill_rx();
   }
   else if (st.serial_mode == ADM_SER_DEVICE)
   {
      /* The frame's batched output, and a read ahead so the UART's throttled poll finds the
       * bytes already waiting. */
      flush_tx();
      fill_rx();
   }
#endif
}

/* ------------------------------------------------------------------------------------- */
/* Peekaboo: the parallel port's other upstream entry points (od-unix/parallel.cpp's)     */
/* ------------------------------------------------------------------------------------- */

void initparallel(void)
{
   printer_close();
}

int parallel_direct_write_data(unsigned char v, unsigned char dir)
{
   (void)v;
   (void)dir;
   return 0;
}

int parallel_direct_read_data(unsigned char *v)
{
   (void)v;
   return 0;
}

int parallel_direct_write_status(unsigned char v, unsigned char dir)
{
   (void)v;
   (void)dir;
   return 0;
}

int parallel_direct_read_status(unsigned char *v)
{
   (void)v;
   return 0;
}

/* ------------------------------------------------------------------------------------- */
/* Peekaboo: what the Amiga sends out of its serial port, and its KPrintF (uaelib 86), for  */
/* PKC_STREAM_SERIAL_OUT, as PuAE's 0250/0260/0270 capture it                             */
/* ------------------------------------------------------------------------------------- */

#define SERIAL_OUT_CAPACITY 65536u
static unsigned char serial_out[SERIAL_OUT_CAPACITY];
static unsigned int serial_out_read, serial_out_write, serial_out_count;
static uint64_t serial_out_lost, serial_out_next;

void peekaboo_serial_out_push(int c)
{
   if (serial_out_count == SERIAL_OUT_CAPACITY)
   {
      serial_out_read = (serial_out_read + 1u) % SERIAL_OUT_CAPACITY;
      serial_out_count--;
      serial_out_lost++;
   }
   serial_out[serial_out_write] = (unsigned char)c;
   serial_out_write = (serial_out_write + 1u) % SERIAL_OUT_CAPACITY;
   serial_out_count++;
}

/* Hands out (and forgets) up to max bytes; *lost: bytes dropped since the last drain. */
int peekaboo_serial_out_drain(char *out, int max, uint64_t *first, uint64_t *lost)
{
   int count = 0;
   *first = serial_out_next;
   *lost = serial_out_lost;
   serial_out_lost = 0;
   if (out && max > 0)
   {
      count = max < (int)serial_out_count ? max : (int)serial_out_count;
      for (int i = 0; i < count; i++)
      {
         out[i] = (char)serial_out[serial_out_read];
         serial_out_read = (serial_out_read + 1u) % SERIAL_OUT_CAPACITY;
      }
      serial_out_count -= (unsigned int)count;
   }
   serial_out_next += (uint64_t)count;
   return count;
}

void peekaboo_serial_out_clear(void)
{
   serial_out_read = serial_out_write = serial_out_count = 0;
   serial_out_lost = 0;
}
