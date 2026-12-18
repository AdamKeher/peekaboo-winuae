/*
 * bridge.cpp - the live drives (FloppyBridge), as PuAE's adm_bridge_* (Peekaboo's patch 0830):
 * peekaboo.drive.<n>.bridge in apply_config, PKC_SNAP_DRIVE_BRIDGE,
 * PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN and the drive_bridge_drivers / drive_bridge_ports services. The
 * finishing run's part E4.
 *
 * The drivers are compiled in (od-peekaboo/deps/floppybridge, PuAE's set), and
 * floppybridge_lib.cpp is PuAE's static factory over them; upstream's floppybridge_lib.cpp loads
 * FloppyBridge.dll and isn't built. disk.cpp then does what it always does: a slot whose
 * dfxprofile is "FloppyBridge:<config>" is a live drive. DISK_check_change, at a vertical blank,
 * opens it when the slot's prefs change, and closes it when they change back. So attaching is
 * only changed_prefs, as WinUAE's settings window does it: the drive opens at the machine's next
 * vertical blank, and a drive that won't open says why in the snapshot.
 *
 * Given before the machine's first run, a drive waits here: WinUAE reads its configuration when
 * its thread starts, and only a change at a vertical blank opens one. The first frame end gives it
 * to changed_prefs.
 *
 * A live drive is a thread that holds a serial port (floppy.md section 15 in Peekaboo's tree).
 * Nothing in WinUAE's teardown closes one, so api.cpp closes them all when the machine ends.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "disk.h"
#ifdef FLOPPYBRIDGE
#include "floppybridge/floppybridge_abstract.h"
#include "floppybridge/floppybridge_lib.h"
#endif
// clang-format on

#include "layer.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef FLOPPYBRIDGE
FloppyBridgeAPI* peekaboo_disk_bridge(int num, const char** driver); // disk.cpp
int peekaboo_disk_bridge_shutdown(void);                             // disk.cpp
int peekaboo_disk_cylinder(int num);                                 // disk.cpp
#endif

namespace {

const char kPrefix[] = "FloppyBridge:";

// A drive given before the first run: its configuration, empty to take it out.
std::mutex g_pending_mutex;
bool g_pending[4] = {};
std::string g_pending_config[4];
std::atomic<bool> g_any_pending{false}; // read at every frame end

// The factory's port names live until its next enumCOMPorts; the services may be called from any
// thread.
std::mutex g_list_mutex;

void set_slot(int n, const std::string& config)
{
#ifdef FLOPPYBRIDGE
    struct floppyslot* slot = &changed_prefs.floppyslots[n];
    if (config.empty()) {
        // PuAE's adm_bridge_clear_config: an ordinary 3.5" DD drive again, empty.
        if (slot->dfxtype != DRV_FB && slot->dfxprofile[0] == 0) {
            return;
        }
        slot->dfxprofile[0] = 0;
        slot->dfxtype = DRV_35_DD;
        slot->dfxsubtype = 0;
        slot->dfxsubtypeid[0] = 0;
        slot->df[0] = 0;
        return;
    }
    // PuAE's adm_bridge_set_config. The profile ID is the factory's stub, so disk.cpp takes the
    // createDriverFromString path. One drive can't be a live drive and an image too: df goes.
    snprintf(slot->dfxprofile, sizeof(slot->dfxprofile), "%s%s", kPrefix, config.c_str());
    slot->dfxtype = DRV_FB;
    slot->dfxsubtype = 0;
    slot->dfxsubtypeid[0] = 0;
    slot->df[0] = 0;
    // A re-attach that only changes the port or the mode would otherwise be ignored: the type is
    // DRV_FB either way.
    floppybridge_modified(n);
#else
    (void)n;
    (void)config;
#endif
}

void copy_name(char* dst, size_t size, const char* src)
{
    if (src) {
        strncpy(dst, src, size - 1);
        dst[size - 1] = 0;
    }
}

} // namespace

bool pkl_bridge_available(void)
{
#ifdef FLOPPYBRIDGE
    return true;
#else
    return false;
#endif
}

bool pkl_bridge_config_fits(const std::string& config)
{
    // dfxprofile is TCHAR[32]: "FloppyBridge:" leaves 18 characters. PuAE refuses to cut one.
    return sizeof(kPrefix) - 1 + config.size() + 1 <=
           sizeof(changed_prefs.floppyslots[0].dfxprofile);
}

void pkl_bridge_apply(int n, const std::string& config, bool machine_running)
{
    if (n < 0 || n >= 4) {
        return;
    }
    if (machine_running) {
        set_slot(n, config);
        return;
    }
    std::lock_guard<std::mutex> lock(g_pending_mutex);
    g_pending[n] = true;
    g_pending_config[n] = config;
    g_any_pending = true;
}

void pkl_bridge_frame_end(void)
{
    if (!g_any_pending) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_pending_mutex);
    for (int n = 0; n < 4; n++) {
        if (g_pending[n]) {
            set_slot(n, g_pending_config[n]);
            g_pending[n] = false;
            g_pending_config[n].clear();
        }
    }
    g_any_pending = false;
}

PkcStatus pkl_bridge_snapshot(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (needed) {
        *needed = sizeof(PkcDriveBridgeState);
    }
    if (index > 3) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: no such drive");
    }
    if (!rec || cap < sizeof(PkcDriveBridgeState)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    PkcDriveBridgeState s{};
    s.size = sizeof(PkcDriveBridgeState);
#ifdef FLOPPYBRIDGE
    // PuAE's adm_bridge_get_status: configured is the slot's type, opened is a driver that came
    // up (disk.cpp keeps the bridge of one that didn't, to say why).
    const int n = int(index);
    const char* driver = nullptr;
    FloppyBridgeAPI* bridge = peekaboo_disk_bridge(n, &driver);
    s.configured = currprefs.floppyslots[n].dfxtype == DRV_FB ? 1 : 0;
    s.opened = driver ? 1 : 0;
    copy_name(s.driver_name, sizeof(s.driver_name), driver);
    if (bridge) {
        s.disk_in_drive = bridge->isDiskInDrive() ? 1 : 0;
        s.write_protected = bridge->isWriteProtected() ? 1 : 0;
        copy_name(s.last_error, sizeof(s.last_error), bridge->getLastErrorMessage());
    }
    s.cylinder = peekaboo_disk_cylinder(n);
#endif
    memcpy(rec, &s, sizeof(s));
    return PKC_OK;
}

int pkl_bridge_shutdown(void)
{
    {
        std::lock_guard<std::mutex> lock(g_pending_mutex);
        for (int n = 0; n < 4; n++) {
            g_pending[n] = false;
            g_pending_config[n].clear();
        }
        g_any_pending = false;
    }
#ifdef FLOPPYBRIDGE
    return peekaboo_disk_bridge_shutdown();
#else
    return 0;
#endif
}

PkcStatus pkl_bridge_list(bool ports, char* buf, size_t cap, size_t* needed)
{
    if (!needed || (!buf && cap != 0)) {
        return pkl_fail(PKC_E_ARGUMENT, "drive_bridge list: no buffer or needed");
    }
#ifdef FLOPPYBRIDGE
    // NUL-separated, an empty string at the end; empty names dropped, as PuAE's list is read.
    std::string out;
    {
        std::lock_guard<std::mutex> lock(g_list_mutex);
        if (ports) {
            std::vector<const TCHAR*> names;
            FloppyBridgeAPI::enumCOMPorts(names);
            for (const TCHAR* name : names) {
                if (name && name[0]) {
                    out.append(name);
                    out.push_back('\0');
                }
            }
        } else {
            std::vector<FloppyBridgeAPI::DriverInformation> drivers;
            FloppyBridgeAPI::getDriverList(drivers);
            for (const FloppyBridgeAPI::DriverInformation& d : drivers) {
                if (d.name[0]) {
                    out.append(d.name);
                    out.push_back('\0');
                }
            }
        }
    }
    out.push_back('\0');
    *needed = out.size();
    if (cap < out.size()) {
        return pkl_fail(PKC_E_BUFFER, "drive_bridge list: buffer too small");
    }
    memcpy(buf, out.data(), out.size());
    return PKC_OK;
#else
    (void)ports;
    return pkl_fail(PKC_E_UNSUPPORTED, "drive_bridge list: this build has no live drives");
#endif
}
