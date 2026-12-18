/*
 * support.cpp - machine-dependent bits for a core that lives inside the host's process.
 *
 * Replaces od-unix/support.cpp. od-unix installs SIGINT/SIGTERM/SIGHUP handlers and an alarm
 * that kills the process two seconds after a signal; a library must never do either to the
 * process that loaded it. Quitting comes from the host instead (PkcApi::shutdown sets
 * pkl_quit_requested, which unix_host_check_quit turns into uae_quit). Sleeping uses the
 * standard library, which works on every platform.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "uae.h"
#include "uae/time.h"
#include "memory.h"
#include "newcpu.h"
#include "host.h"
#include "rommgr.h"

#include "layer.h"

#include <chrono>
#include <thread>
#include <time.h>

static bool quit_dispatched;

bool unix_host_quit_requested(void)
{
    return pkl_quit_requested();
}

void unix_host_check_quit(void)
{
    if (pkl_quit_requested() && !quit_dispatched) {
        quit_dispatched = true;
        uae_quit();
        set_special(SPCFLAG_BRK | SPCFLAG_MODE_CHANGE);
    }
}

void setup_brkhandler(void)
{
}

int machdep_init(void)
{
    quit_dispatched = false;
    uae_time_init();
    return 1;
}

int sleep_resolution;

int sleep_millis(int ms)
{
    if (ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    unix_host_check_quit();
    return 0;
}

int sleep_millis_main(int ms)
{
    return sleep_millis(ms);
}

int sleep_millis_amiga(int ms)
{
    return sleep_millis(ms);
}

void sleep_cpu_wakeup(void)
{
}

int target_sleep_nanos(int ns)
{
    if (ns > 0) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
    }
    unix_host_check_quit();
    return 0;
}

/* Seconds since 1970 in local time, like the Windows host. */
uae_u32 getlocaltime(void)
{
    const time_t t = time(NULL);
    struct tm local_tm;
    struct tm utc_tm;
#ifdef _WIN32
    if (localtime_s(&local_tm, &t) != 0 || gmtime_s(&utc_tm, &t) != 0) {
        return (uae_u32)t;
    }
#else
    if (!localtime_r(&t, &local_tm) || !gmtime_r(&t, &utc_tm)) {
        return (uae_u32)t;
    }
#endif
    /* The difference between reading the same instant as local time and as UTC. */
    utc_tm.tm_isdst = local_tm.tm_isdst;
    const time_t as_local = mktime(&local_tm);
    const time_t as_utc = mktime(&utc_tm);
    return (uae_u32)(t + (as_local - as_utc));
}

// WinUAE asks to restart into its GUI (uae_restart, peekaboo_hooks.h): refused, because there is
// none, and logged in PuAE's words (its 1260) when it is the Kickstart's CPU check.
bool peekaboo_hook_restart(void)
{
    const struct romdata* rd =
        kickmem_bank.baseaddr
            ? getromdatabydata(kickmem_bank.baseaddr, int(kickmem_bank.reserved_size))
            : nullptr;
    const char* needs = nullptr;
    if (rd && (rd->cpu & 8) && changed_prefs.cpu_model < 68030) {
        needs = "a 68030 or later";
    } else if (rd && (rd->cpu & 3) == 3 && changed_prefs.cpu_model != 68030) {
        needs = "a 68030";
    } else if (rd && (rd->cpu & 3) == 1 && changed_prefs.cpu_model < 68020) {
        needs = "a 68EC020 or later";
    } else if (rd && (rd->cpu & 3) == 2 &&
               (changed_prefs.cpu_model < 68020 || changed_prefs.address_space_24)) {
        needs = "a 68020 or later with 32-bit addressing";
    }
    if (needs) {
        pkl_logf(PKC_LOG_ERROR,
                 "Kickstart '%s' needs %s CPU, but this machine has a %d%s; it is not expected to "
                 "boot.\n",
                 rd->name, needs, changed_prefs.cpu_model,
                 changed_prefs.address_space_24 ? " with 24-bit addressing" : "");
    } else {
        pkl_logf(PKC_LOG_ERROR,
                 "peekaboo_core: WinUAE asked to restart into its GUI, which the core hasn't; the "
                 "machine carries on (a Kickstart its CPU can't run?)\n");
    }
    return true;
}

void target_run(void) {}
void target_quit(void) {}
void target_cpu_speed(void) {}
void target_addtorecent(const TCHAR*, int) {}
void target_setdefaultstatefilename(const TCHAR*) {}
bool target_osd_keyboard(int) { return false; }
void target_osk_control(int, int, int, int) {}
void fpux_save(int*) {}
void fpux_restore(int*) {}
