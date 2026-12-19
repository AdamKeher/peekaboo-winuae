/*
 * media.cpp - floppies after configure, the drives' state and their lamps.
 *
 * media_insert / media_eject / media_get / media_set_flags on DF0-DF3 go through WinUAE's own
 * disk code (disk_insert, disk_eject) while the host owns the machine (the emulator thread is
 * parked at a frame end). A swap is WinUAE's: the old disk out at the next vertical blank, the
 * new one in about two seconds later (a first insert into an empty drive: one frame), with the
 * disk-change line as the drive gives it. Before the first run there is no machine yet: the
 * layer edits the configuration's floppy<n>= lines instead (api.cpp).
 *
 * Write protection (core-api.md, Media): media_set_flags is cheap and silent - it sets the
 * drive's forced protection and nothing else, as the PuAE adapter does; the disk change a
 * protection change needs is the host's own re-insert (PKC_MEDIA_REINSERT). Never
 * disk_setwriteprotect, which changes the host file's permissions.
 *
 * The drives' state (PKC_SNAP_DRIVE) and the lamps (PKC_EVENT_LED, _DRIVE_TRACK, _MOTOR,
 * _WRITE) come from WinUAE's gui_data (memory puae-drive-state-gui-data), read on the emulator
 * thread at each stop: od-unix/gui.cpp keeps it up to date with no GUI built.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "disk.h"
#include "gui.h"

#include "peekaboo_core.h"

#include "layer.h"
#ifdef CAPS
#include "uae/caps.h"
#include "uae/dlopen.h"
#endif

#include <cstdlib>

#include <cstdio>
#include <cstring>
#include <atomic>
#include <climits>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

// disk.cpp's accessor block (PEEKABOO_CORE).
bool peekaboo_disk_write_protected(int num);
void peekaboo_disk_force_write_protect(int num, bool wp);
int peekaboo_disk_busy(int num);
int peekaboo_disk_cylinder(int num);
bool peekaboo_disk_forced_write_protect(int num);

namespace {

constexpr int kDrives = 4;

std::mutex g_state_mutex;
PkcDriveState g_drive[kDrives];  // guarded by g_state_mutex
std::deque<PkcEvent> g_events;   // guarded by g_state_mutex
constexpr size_t kEventLimit = 1024;

// What the last stop reported, so events are edges (emulator thread).
struct Seen
{
    bool valid = false;
    int led[7] = {};
    int track[kDrives] = {};
    int motor[kDrives] = {};
    bool writing[kDrives] = {};
};
Seen g_seen;

// Each filesystem unit's reads and writes since the last stop (PKC_EVENT_HD_ACTIVITY, PuAE's
// adm_drain_hd_activity): counted where filesys.cpp and hardfile.cpp flicker the HD lamp
// (peekaboo_hook_hd_activity), which a directory unit's worker thread does too.
constexpr int kHdUnits = 32;
std::atomic<uint32_t> g_hd_reads[kHdUnits];
std::atomic<uint32_t> g_hd_writes[kHdUnits];

void push_event(uint32_t kind, uint32_t index, int32_t value, int32_t x = 0)
{
    PkcEvent ev{};
    ev.size = sizeof(PkcEvent);
    ev.kind = kind;
    ev.index = index;
    ev.value = value;
    ev.x = x;
    g_events.push_back(ev);
    while (g_events.size() > kEventLimit) {
        g_events.pop_front();
    }
}

std::string generic(const char* path)
{
    std::string out = path ? path : "";
    for (char& c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
    return out;
}

bool fitted(int n)
{
    return currprefs.floppyslots[n].dfxtype >= 0;
}

// F27: what each drive was given, by path and by content. The host writes every disk for a drive
// to one temp file, so the path alone can't tell the document it booted (mounted again after
// configure: protection only) from a new disk written over it (a disk change). Recorded at the
// first stop for the configuration's disks, and at each insert, eject and re-insert; forgotten
// at a restore (the state's disks) and at destroy. Host thread at inserts, emulator thread at
// stops: the handover orders them.
struct Mounted
{
    bool known = false;
    std::string path;
    uint64_t hash = 0;
};
Mounted g_mounted[kDrives];

// Each drive's type at the last frame end (INT_MIN: not seen yet). WinUAE takes a new type at
// the vertical blank (DISK_check_change), whose reset_drive() frees the drive's image: the
// frame end puts that disk back in.
int g_type_seen[kDrives] = {INT_MIN, INT_MIN, INT_MIN, INT_MIN};

// FNV-1a over the file; 0 for a file that can't be read.
// An IPF (SPS's "CAPS" container) needs CAPSImg, the Software Preservation Society's library,
// which WinUAE loads when the first one goes in (caps_win32.cpp: the plugin path, then Common
// Files\Software Preservation Society on Windows; libcapsimage or CAPSImage.framework elsewhere).
// Without it WinUAE leaves the drive empty and says so only in its log: media_insert refuses the
// disk instead, naming the library (Q8 #6). An IPF inside an archive isn't seen here.
const char* ipf_refusal(const std::string& path)
{
    pkl_caps_preload();
    char magic[4] = {};
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return nullptr;
    }
    const size_t got = fread(magic, 1, sizeof(magic), f);
    fclose(f);
    if (got != sizeof(magic) || memcmp(magic, "CAPS", 4) != 0) {
        return nullptr;
    }
#ifdef CAPS
    if (caps_init()) {
        return nullptr;
    }
#endif
    return "media_insert: an IPF image needs CAPSImg, the Software Preservation Society's IPF "
           "library (CAPSImg.dll; libcapsimage on Linux, CAPSImage.framework on macOS), which "
           "this core could not load";
}

uint64_t file_hash(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return 0;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    std::vector<unsigned char> buf(65536);
    for (size_t got; (got = fread(buf.data(), 1, buf.size(), f)) > 0;) {
        for (size_t i = 0; i < got; i++) {
            h = (h ^ buf[i]) * 0x100000001b3ull;
        }
    }
    fclose(f);
    return h;
}

void remember(int n, const std::string& path)
{
    g_mounted[n].known = true;
    g_mounted[n].path = path;
    g_mounted[n].hash = path.empty() ? 0 : file_hash(path);
}

} // namespace

// The library the host names (AmigaEmulator::SetCapsImgEnv: ADM_CAPSIMG_PATH, which PuAE's caps.c
// reads too) is loaded before caps_win32.cpp's own search, which then finds it: a library already
// in the process answers its base name on Windows (capsimg.dll is CAPSImg.dll) and its soname on
// Linux. Once a path; a path that fails is logged and WinUAE's search goes on as it would.
void pkl_caps_preload(void)
{
#ifdef CAPS
    static std::string tried;
    const char* path = getenv("ADM_CAPSIMG_PATH");
    if (!path || !*path || tried == path) {
        return;
    }
    tried = path;
    if (uae_dlopen(path)) {
        write_log("CAPS: %s, which the host names\n", path);
    } else {
        write_log("CAPS: the host names %s, which doesn't load\n", path);
    }
#endif
}

// api.cpp's media_insert before the first run: the same refusal, for the configuration's disk.
const char* pkl_media_ipf_refusal(const char* path)
{
    return path ? ipf_refusal(generic(path)) : nullptr;
}

void peekaboo_hook_hd_activity(int led, int unit, int status)
{
    if (led != LED_HD || unit < 0 || unit >= kHdUnits) {
        return;
    }
    if (status == 1) {
        g_hd_reads[unit].fetch_add(1, std::memory_order_relaxed);
    } else if (status == 2) {
        g_hd_writes[unit].fetch_add(1, std::memory_order_relaxed);
    }
}

void pkl_media_forget(void)
{
    for (int u = 0; u < kHdUnits; u++) {
        g_hd_reads[u].store(0, std::memory_order_relaxed);
        g_hd_writes[u].store(0, std::memory_order_relaxed);
    }
    for (Mounted& m : g_mounted) {
        m = Mounted{};
    }
    for (int& t : g_type_seen) {
        t = INT_MIN;
    }
}

void pkl_drive_refresh(void)
{
    int led[7] = {};
    led[PKC_LED_POWER] = gui_data.powerled ? 1 : 0;
    for (int n = 0; n < kDrives; n++) {
        led[PKC_LED_DF0 + n] = gui_data.drives[n].drive_motor ? 1 : 0;
    }
    led[PKC_LED_HD] = gui_data.hd > 0 ? gui_data.hd : 0;
    led[PKC_LED_CD] = gui_data.cd > 0 ? 1 : 0;

    // F27: the configuration's disks, as the machine first had them.
    for (int n = 0; n < kDrives; n++) {
        if (!g_mounted[n].known && fitted(n)) {
            remember(n, currprefs.floppyslots[n].df);
        }
    }

    std::lock_guard<std::mutex> lock(g_state_mutex);
    for (int i = 0; i < 7; i++) {
        if (!g_seen.valid || led[i] != g_seen.led[i]) {
            push_event(PKC_EVENT_LED, uint32_t(i), led[i]);
            g_seen.led[i] = led[i];
        }
    }
    for (int u = 0; u < kHdUnits; u++) {
        const uint32_t reads = g_hd_reads[u].exchange(0, std::memory_order_acq_rel);
        const uint32_t writes = g_hd_writes[u].exchange(0, std::memory_order_acq_rel);
        if (reads) {
            push_event(PKC_EVENT_HD_ACTIVITY, uint32_t(u), 1, int32_t(reads));
        }
        if (writes) {
            push_event(PKC_EVENT_HD_ACTIVITY, uint32_t(u), 2, int32_t(writes));
        }
    }
    for (int n = 0; n < kDrives; n++) {
        PkcDriveState s{};
        s.size = sizeof(PkcDriveState);
        s.present = fitted(n) ? 1 : 0;
        s.motor = gui_data.drives[n].drive_motor ? 1 : 0;
        s.track = uint32_t(peekaboo_disk_cylinder(n));
        s.side = uint32_t(gui_data.drive_side < 0 ? 0 : gui_data.drive_side);
        s.writing = gui_data.drives[n].drive_writing ? 1 : 0;
        s.disk_in = s.present && !disk_empty(n) ? 1 : 0;
        s.write_protected = peekaboo_disk_write_protected(n) ? 1 : 0;
        s.type = s.present ? uint32_t(currprefs.floppyslots[n].dfxtype) : 0;
        g_drive[n] = s;
        if (!s.present) {
            continue;
        }
        const int track = int(s.track * 2 + s.side);
        if (!g_seen.valid || track != g_seen.track[n]) {
            push_event(PKC_EVENT_DRIVE_TRACK, uint32_t(n), track);
            g_seen.track[n] = track;
        }
        if (!g_seen.valid || int(s.motor) != g_seen.motor[n]) {
            push_event(PKC_EVENT_DRIVE_MOTOR, uint32_t(n), int32_t(s.motor));
            g_seen.motor[n] = int(s.motor);
        }
        if (s.writing) {
            push_event(PKC_EVENT_DRIVE_WRITE, uint32_t(n), track);
        }
        g_seen.writing[n] = s.writing != 0;
    }
    g_seen.valid = true;
}

void pkl_drive_clear(void)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    for (PkcDriveState& s : g_drive) {
        s = PkcDriveState{};
        s.size = sizeof(PkcDriveState);
    }
    g_events.clear();
    g_seen = Seen{};
    pkl_media_forget();
}

void pkl_push_event(const PkcEvent& ev)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_events.push_back(ev);
    while (g_events.size() > kEventLimit) {
        g_events.pop_front();
    }
}

size_t pkl_poll_events(PkcEvent* out, size_t cap)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    size_t n = 0;
    while (n < cap && !g_events.empty()) {
        out[n++] = g_events.front();
        g_events.pop_front();
    }
    return n;
}

PkcStatus pkl_drive_snapshot(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (index >= uint32_t(kDrives)) {
        return pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no such drive");
    }
    if (needed) {
        *needed = sizeof(PkcDriveState);
    }
    if (cap < sizeof(PkcDriveState)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    PkcDriveState s = g_drive[index];
    s.size = sizeof(PkcDriveState);
    memcpy(rec, &s, sizeof(s));
    return PKC_OK;
}

// ---- With a machine (the host owns it; the emulator thread is parked) ---------------------------

PkcStatus pkl_media_insert(int n, const char* path, uint32_t flags)
{
    if (!fitted(n)) {
        return pkl_fail(PKC_E_STATE, "media_insert: the drive isn't fitted");
    }
    const bool wp = (flags & PKC_MEDIA_WRITE_PROTECT) != 0;
    if (flags & PKC_MEDIA_REINSERT) {
        // The disk that is in goes back in: a disk change the guest sees. An empty drive stays
        // empty.
        const std::string current = currprefs.floppyslots[n].df;
        if (current.empty()) {
            return PKC_OK;
        }
        disk_eject(n);
        disk_insert(n, current.c_str(), wp);
        remember(n, current); // the file as it goes back in, the guest's writes with it
        return PKC_OK;
    }
    const std::string p = generic(path);
    if (p.empty()) {
        return pkl_fail(PKC_E_ARGUMENT, "media_insert: no path");
    }
    if (const char* why = ipf_refusal(p)) {
        return pkl_fail(PKC_E_UNSUPPORTED, why);
    }
    pkl_media_want_protection(n, wp ? 1 : 0);
    if (p == currprefs.floppyslots[n].df) {
        // The same file. The same bytes as the drive was given (the host mounts the document it
        // booted) change only the protection; other bytes are another disk written over the
        // file (F27): out, then in, as a re-insert, so the guest sees the disk change.
        const Mounted& was = g_mounted[n];
        if (!was.known || (was.path == p && was.hash == file_hash(p))) {
            peekaboo_disk_force_write_protect(n, wp);
            return PKC_OK;
        }
        disk_eject(n);
    }
    disk_insert(n, p.c_str(), wp);
    remember(n, p);
    return PKC_OK;
}

PkcStatus pkl_media_eject(int n)
{
    if (!fitted(n)) {
        return pkl_fail(PKC_E_STATE, "media_eject: the drive isn't fitted");
    }
    disk_eject(n);
    remember(n, std::string{});
    return PKC_OK;
}

PkcStatus pkl_media_get(int n, PkcMediaInfo* info)
{
    info->slot_present = fitted(n) ? 1 : 0;
    info->drive_type = info->slot_present ? uint32_t(currprefs.floppyslots[n].dfxtype) : 0;
    snprintf(info->path, sizeof(info->path), "%s", currprefs.floppyslots[n].df);
    info->present = info->path[0] ? 1 : 0;
    info->busy = uint32_t(peekaboo_disk_busy(n));
    // What the drive reports: an empty drive is protected too.
    if (peekaboo_disk_write_protected(n)) {
        info->flags |= PKC_MEDIA_WRITE_PROTECT;
    }
    return PKC_OK;
}

PkcStatus pkl_media_set_flags(int n, uint32_t flags)
{
    if (!fitted(n)) {
        return pkl_fail(PKC_E_STATE, "media_set_flags: the drive isn't fitted");
    }
    const bool wp = (flags & PKC_MEDIA_WRITE_PROTECT) != 0;
    pkl_media_want_protection(n, wp ? 1 : 0);
    peekaboo_disk_force_write_protect(n, wp);
    return PKC_OK;
}

// ---- CD0 (the CD32's and CDTV's drive, or a SCSI CD unit 0) -------------------------------------
//
// As PuAE's adm_cd_insert / adm_cd_eject / adm_cd_get_image: the request goes to changed_prefs'
// slot 0, and WinUAE's blkdev_vsync takes it (the old disc out at once, the new one in three
// seconds later). media_get reports what the running machine has, so a disc just put in shows
// once it is in.

PkcStatus pkl_cd_insert(const char* path)
{
    const std::string p = generic(path);
    if (p.empty() || p.size() >= sizeof(changed_prefs.cdslots[0].name)) {
        return pkl_fail(PKC_E_ARGUMENT, "media_insert: the core refused the image path");
    }
    snprintf(changed_prefs.cdslots[0].name, sizeof(changed_prefs.cdslots[0].name), "%s",
             p.c_str());
    changed_prefs.cdslots[0].inuse = true;
    set_config_changed();
    return PKC_OK;
}

PkcStatus pkl_cd_eject(void)
{
    changed_prefs.cdslots[0].name[0] = 0;
    changed_prefs.cdslots[0].inuse = false;
    set_config_changed();
    return PKC_OK;
}

extern void peekaboo_pcmcia_frame_end(void);
extern int peekaboo_pcmcia_insert(int kind, const TCHAR* path, int readonly);
extern int peekaboo_pcmcia_eject(void);
extern int peekaboo_pcmcia_state(int* kind, int* readonly, int* pending, int* flags, TCHAR* path,
                                 int pathsize);

// PCMCIA, PuAE's adm_pcmcia_* (1720): queued here, served at the frame end, in the emulation.
// Before the first run there is no machine to ask for a slot: the card waits for it.
static struct
{
    bool set = false;
    int kind = 0;
    int readonly = 0;
    std::string path;
} g_pcmcia_before;

PkcStatus pkl_pcmcia_insert(const PkcMediaRequest* request, bool machine)
{
    if (!request || !request->path) {
        return pkl_fail(PKC_E_ARGUMENT, "media_insert: no request or path");
    }
    if (request->kind != PKC_MEDIA_KIND_PCMCIA_SRAM && request->kind != PKC_MEDIA_KIND_PCMCIA_ATA) {
        return pkl_fail(PKC_E_ARGUMENT, "media_insert: a card is SRAM or ATA (CompactFlash)");
    }
    const std::string p = generic(request->path);
    if (!machine) {
        g_pcmcia_before.set = true;
        g_pcmcia_before.kind = int(request->kind);
        g_pcmcia_before.readonly = (request->flags & PKC_MEDIA_WRITE_PROTECT) ? 1 : 0;
        g_pcmcia_before.path = p;
        return PKC_OK;
    }
    const int rc = peekaboo_pcmcia_insert(int(request->kind), p.c_str(),
                                          (request->flags & PKC_MEDIA_WRITE_PROTECT) ? 1 : 0);
    if (rc == -1) {
        return pkl_fail(PKC_E_NOT_FOUND, "media_insert: this machine has no PCMCIA slot");
    }
    if (rc != 0) {
        return pkl_fail(PKC_E_ARGUMENT, "media_insert: the core refused the card");
    }
    return PKC_OK;
}

PkcStatus pkl_pcmcia_eject(bool machine)
{
    if (!machine) {
        g_pcmcia_before = {};
        return PKC_OK;
    }
    if (peekaboo_pcmcia_eject() != 0) {
        return pkl_fail(PKC_E_NOT_FOUND, "media_eject: this machine has no PCMCIA slot");
    }
    return PKC_OK;
}

PkcStatus pkl_pcmcia_get(PkcMediaInfo* info)
{
    int kind = 0, readOnly = 0, pending = 0, flags = 0;
    const int state = peekaboo_pcmcia_state(&kind, &readOnly, &pending, &flags, info->path,
                                            int(sizeof(info->path)));
    info->slot_present = state >= 0 ? 1 : 0;
    info->present = state > 0 ? 1 : 0;
    info->kind = state > 0 && kind >= 1 && kind <= 3 ? uint32_t(kind) : 0;
    if (state > 0 && readOnly != 0) {
        info->flags |= PKC_MEDIA_WRITE_PROTECT;
    }
    if (flags & 1) {
        info->flags |= PKC_MEDIA_INSERT_FAILED;
    }
    if (state > 0 && (flags & 2)) {
        info->flags |= PKC_MEDIA_HIDDEN;
    }
    info->busy = pending == 1 || pending == 2 ? uint32_t(pending) : 0;
    return PKC_OK;
}

extern int peekaboo_hostio_take_serial_request(char* out, int len);
extern const char* peekaboo_hostio_wanted_serial_port(void);
extern int peekaboo_hostio_take_midi_request(int* out_device, int* in_device);
extern int peekaboo_hostio_midi_request_seen(void);
extern void peekaboo_hostio_apply_midi(int out_device, int in_device);
extern void peekaboo_hostio_poll(void);
extern void serial_open(void);
extern void serial_close(void);

// The host's serial port, applied on the emulation thread (PuAE's adm_serial_service):
// serial_close() also clears the UART's loopback state and serial_open() picks it again from
// sername. The port the host asked for goes back in when a machine's prefs lost it.
void pkl_hostio_frame_end(void)
{
    char wanted[256];
    const char* keep = peekaboo_hostio_wanted_serial_port();
    bool apply = peekaboo_hostio_take_serial_request(wanted, sizeof(wanted)) != 0;
    if (!apply && keep && strcmp(currprefs.sername, keep) != 0) {
        snprintf(wanted, sizeof(wanted), "%s", keep);
        apply = true;
    }
    // The MIDI devices (PuAE's 1220, the finishing run's part E2): serial_open() reads
    // host_midioutdev/indev to decide whether an empty port is really empty, so they change
    // through the same close and re-open. With no MIDI they go back to the target's defaults
    // (-2, -1), what every machine has without it.
    int midi_out = -2;
    int midi_in = -1;
    bool midi_apply = peekaboo_hostio_take_midi_request(&midi_out, &midi_in) != 0;
    const bool midi_seen = peekaboo_hostio_midi_request_seen() != 0;
    const bool midi = midi_out >= -1 || midi_in >= 0;
    const int want_out = midi ? (midi_out < -1 ? -1 : midi_out) : -2;
    const int want_in = midi ? midi_in : -1;
    if (!midi_apply && midi_seen &&
        (currprefs.host_midioutdev != want_out || currprefs.host_midiindev != want_in)) {
        midi_apply = true; // a reload rebuilt the prefs without them
    }
    if (apply || midi_apply) {
        if (!apply) {
            snprintf(wanted, sizeof(wanted), "%s", currprefs.sername);
        }
        serial_close();
        snprintf(currprefs.sername, sizeof(currprefs.sername), "%s", wanted);
        snprintf(changed_prefs.sername, sizeof(changed_prefs.sername), "%s", wanted);
        currprefs.use_serial = changed_prefs.use_serial = true;
        if (midi_seen) {
            currprefs.host_midioutdev = changed_prefs.host_midioutdev = want_out;
            currprefs.host_midiindev = changed_prefs.host_midiindev = want_in;
        }
        serial_open();
        if (midi_seen) {
            peekaboo_hostio_apply_midi(midi_out, midi_in);
        }
    }
    peekaboo_hostio_poll();
}

int peekaboo_hostio_prefs_hwctsrts(void)
{
    return currprefs.serial_hwctsrts ? 1 : 0;
}

int peekaboo_hostio_prefs_stopbits(void)
{
    return currprefs.serial_stopbits;
}

void pkl_pcmcia_frame_end(void)
{
    if (g_pcmcia_before.set) {
        (void)peekaboo_pcmcia_insert(g_pcmcia_before.kind, g_pcmcia_before.path.c_str(),
                                     g_pcmcia_before.readonly);
        g_pcmcia_before = {};
    }
    peekaboo_pcmcia_frame_end();
}

PkcStatus pkl_cd_get(PkcMediaInfo* info)
{
    info->slot_present = 1;
    snprintf(info->path, sizeof(info->path), "%s", currprefs.cdslots[0].name);
    info->present = info->path[0] ? 1 : 0;
    if (gui_data.cd > 0) {
        info->flags |= PKC_MEDIA_ACTIVITY;
    }
    return PKC_OK;
}

// The protection the host asked for, drive by drive (-1: none asked, the disk's own). WinUAE's
// reset puts every disk back unprotected (disk.cpp, reset_drive), the power-on reset included,
// so a floppy<n>wp= line alone is gone before the first frame ends: the frame-end hook holds it.
std::atomic<int> g_wp_wanted[4] = {-1, -1, -1, -1};

void pkl_media_want_protection(int n, int wanted)
{
    if (n >= 0 && n < 4) {
        g_wp_wanted[n].store(wanted);
    }
}

// filesys.cpp's Peekaboo block.
int peekaboo_filesys_active_units(int* out, int max);

// PKC_SNAP_FILESYSTEM_UNITS: the units the guest has taken, as int32_t, PuAE's 32 at most (the
// host's buffer); none is a size of 0. The host's mount service confirms its mounts by them.
PkcStatus pkl_filesystem_units(void* rec, size_t cap, size_t* needed)
{
    int units[32] = {};
    int count = peekaboo_filesys_active_units(units, 32);
    count = count < 0 ? 0 : count > 32 ? 32 : count;
    const size_t size = size_t(count) * sizeof(int32_t);
    if (needed) {
        *needed = size;
    }
    if (cap < size || (size && !rec)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    int32_t* out = static_cast<int32_t*>(rec);
    for (int i = 0; i < count; i++) {
        out[i] = int32_t(units[i]);
    }
    return PKC_OK;
}

// A drive whose type changed at this frame's vertical blank, DD, HD or 5.25" both before and
// after, gets the disk it had back: an Automatic drive (the host's) turns HD for an HD image as
// the image goes in, and a fixed type can change under a disk; PuAE kept the disk in both.
// WinUAE's own settings window empties the drive. Forced, as WinUAE's reset puts a disk back: in
// at once, no disk change.
void pkl_media_keep_disks(void)
{
    for (int n = 0; n < kDrives; n++) {
        const int type = currprefs.floppyslots[n].dfxtype;
        const int was = g_type_seen[n];
        g_type_seen[n] = type;
        const auto plain = [](int t) { return t >= DRV_35_DD && t <= DRV_525_SD; };
        if (was == INT_MIN || was == type || !plain(was) || !plain(type) ||
            !g_mounted[n].known || g_mounted[n].path.empty()) {
            continue;
        }
        disk_insert_force(n, g_mounted[n].path.c_str(), g_wp_wanted[n].load() > 0);
    }
}

void pkl_media_hold_protection(void)
{
    for (int n = 0; n < 4; n++) {
        const int wanted = g_wp_wanted[n].load();
        if (wanted >= 0 && peekaboo_disk_forced_write_protect(n) != (wanted != 0)) {
            peekaboo_disk_force_write_protect(n, wanted != 0);
        }
    }
}
