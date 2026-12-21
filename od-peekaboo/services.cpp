/*
 * services.cpp - the services that take no PkcCore (core-api.md, Services): identify_rom from
 * WinUAE's ROM database (rommgr), extract_archive through zfile's archivers, and (ABI 1.1)
 * list_archive and extract_archive_limit, which say what an archive unpacks to before it does.
 *
 * Their answers are the PuAE adapter's for the same files (adm_identify_rom, adm_extract_archive
 * in libretro-uae's libretro-core.c): the same size limits, the same key file, the same fields;
 * the same two archive kinds (.zip, .7z), an existing file left as it is. The ROM database is
 * WinUAE 6.1's, which knows a few ROMs 5.3.1 didn't (Kickstart 3.2.3, keyboard MCUs) and types
 * the CD32's combined ROM with its KICKCD32/EXTCD32 bits.
 *
 * Any thread, any time after peekaboo_core_get_api, machine or not. One service runs at a time
 * (the key ring and the archivers' state are WinUAE's globals); zfile's list of open files is
 * shared with the emulator thread, so its changes take the lock below (PEEKABOO_HOOK_SCOPE in
 * zfile.cpp).
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "rommgr.h"
#include "zfile.h"
#include "zarchive.h"

#include "peekaboo_core.h"

#include "layer.h"
#include "peekaboo_hooks.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::mutex g_service_mutex;

std::recursive_mutex& zfile_list_mutex()
{
    static std::recursive_mutex m;
    return m;
}

bool ends_with(const std::string& s, const char* tail)
{
    const size_t n = strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

fs::path utf8_path(const std::string& s)
{
    return fs::u8path(s);
}

// What PuAE's adm_identify_rom answers: -1 unreadable (or not 1 KB to 4 MB), 0 not in the
// database, 1 found. `out` is filled as far as it got.
int identify(const char* path, const char* key_dir, PkcRomInfo& out)
{
    if (!path || !*path) {
        return -1;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    const long len = ftell(f);
    // A Kickstart is 256 KB to 2 MB; the cap keeps a mistaken pick (an ADF) from being hashed.
    if (len < 1024 || len > 4 * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    std::vector<uae_u8> buf(static_cast<size_t>(len));
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        fclose(f);
        return -1;
    }
    fclose(f);
    out.length = uint32_t(len);

    // An encrypted ROM (Amiga Forever's AMIROMTYPE1) needs the key before its hash means
    // anything; addkeyfile ignores a missing file and never adds a key twice.
    if (key_dir && *key_dir) {
        std::string key = key_dir;
        if (!ends_with(key, "/") && !ends_with(key, "\\")) {
            key += "/";
        }
        key += "rom.key";
        addkeyfile(key.c_str());
    }
    const struct romdata* rd = getromdatabydata(buf.data(), int(len));
    if (!rd) {
        return 0;
    }
    if (rd->name) {
        snprintf(out.name, sizeof(out.name), "%s", rd->name);
    }
    // rd->model is a double-NUL-terminated list ("A500\0A1000\0A2000\0"): joined with '/', as
    // PuAE's export does, so the host shows every machine.
    if (rd->model) {
        size_t used = 0;
        for (const TCHAR* m = rd->model; *m && used < sizeof(out.model) - 1; m += strlen(m) + 1) {
            if (used > 0) {
                out.model[used++] = '/';
            }
            size_t n = strlen(m);
            if (used + n > sizeof(out.model) - 1) {
                n = sizeof(out.model) - 1 - used;
            }
            memcpy(out.model + used, m, n);
            used += n;
        }
        out.model[used] = 0;
    }
    out.version = rd->ver;
    out.revision = rd->rev;
    out.subversion = rd->subver;
    out.subrevision = rd->subrev;
    out.crc32 = rd->crc32;
    out.type = rd->type;
    out.cloanto = rd->cloanto;
    return 1;
}

// The path of a node below the archive's root, '/'-separated.
std::string relative(const struct znode* zn, const struct zvolume* zv)
{
    std::string out;
    for (const struct znode* n = zn; n && n != &zv->root; n = n->parent) {
        out = out.empty() ? std::string(n->name) : std::string(n->name) + "/" + out;
    }
    return out;
}

bool write_file(const fs::path& to, struct zfile* z)
{
#ifdef _WIN32
    FILE* out = _wfopen(to.wstring().c_str(), L"wb");
#else
    FILE* out = fopen(to.c_str(), "wb");
#endif
    if (!out) {
        return false;
    }
    std::vector<uae_u8> buf(1 << 20);
    bool ok = true;
    for (size_t got; (got = zfile_fread(buf.data(), 1, buf.size(), z)) > 0;) {
        if (fwrite(buf.data(), 1, got, out) != got) {
            ok = false;
            break;
        }
    }
    return fclose(out) == 0 && ok;
}

// Where a member goes: `dest` / its path in the archive. False, with `error`, when that path
// would not stay below `dest` (empty, rooted, a drive, climbing out with "..") or isn't UTF-8:
// an archive is outside data, and a member "../x" or "C:/x" must not write anywhere else
// (Peekaboo's December 2026 review, EMU-01).
bool member_path(const struct znode* zn, const struct zvolume* zv, const fs::path& dest,
                 fs::path& to, std::string& error)
{
    const std::string name = relative(zn, zv);
    fs::path rel;
    try {
        rel = utf8_path(name).lexically_normal();
    } catch (const std::exception&) {
        error = "extract_archive: a member's name isn't UTF-8";
        return false;
    }
    const fs::path dotdot("..");
    bool inside = !rel.empty() && !rel.has_root_name() && !rel.has_root_directory() &&
                  *rel.begin() != dotdot;
    if (inside) {
        to = dest / rel;
        const fs::path back = to.lexically_relative(dest);
        inside = !back.empty() && *back.begin() != dotdot;
    }
    if (!inside) {
        error = "extract_archive: '" + name + "' is outside the folder";
    }
    return inside;
}

// A file of the archive: its place below the folder ('/'-separated UTF-8) and its bytes. The bytes
// are zfile's size for it, what the archive says the file holds: archive_getzfile unpacks it into
// a buffer of that size and write_file writes that buffer. (A .7z unpacks a whole folder at once;
// the 7z reader makes the sizes of a folder's files add up to the folder's, so the files' bytes
// bound that too.)
struct listed_file
{
    std::string path;
    uint64_t bytes;
};

// Every file and folder below `first` has a place below `dest` (member_path): an archive with
// one that hasn't is refused before anything is written. Each file goes into `files`.
bool check_tree(struct zvolume* zv, struct znode* first, const fs::path& dest,
                std::vector<listed_file>& files, std::string& error)
{
    for (struct znode* zn = first; zn; zn = zn->sibling) {
        if (zn->type != ZNODE_DIR && zn->type != ZNODE_FILE) {
            continue;
        }
        fs::path to;
        if (!member_path(zn, zv, dest, to, error)) {
            return false;
        }
        if (zn->type == ZNODE_DIR) {
            if (!check_tree(zv, zn->child, dest, files, error)) {
                return false;
            }
            continue;
        }
        // A size zfile holds as negative (a .7z's 64-bit size past 2^63) is the most there is.
        files.push_back({to.lexically_relative(dest).generic_u8string(),
                         zn->size < 0 ? UINT64_MAX : uint64_t(zn->size)});
    }
    return true;
}

// What the files come to, stopping at UINT64_MAX rather than wrapping.
uint64_t total_bytes(const std::vector<listed_file>& files)
{
    uint64_t total = 0;
    for (const listed_file& f : files) {
        total = f.bytes > UINT64_MAX - total ? UINT64_MAX : total + f.bytes;
    }
    return total;
}

// Every file and folder below `zn` into `dest`, after check_tree. A file already there is left
// as it is, as PuAE's extractors do.
bool extract_tree(struct zvolume* zv, struct znode* first, const fs::path& dest, std::string& error)
{
    for (struct znode* zn = first; zn; zn = zn->sibling) {
        if (zn->type != ZNODE_DIR && zn->type != ZNODE_FILE) {
            continue;
        }
        fs::path to;
        if (!member_path(zn, zv, dest, to, error)) {
            return false;
        }
        std::error_code ec;
        if (zn->type == ZNODE_DIR) {
            fs::create_directories(to, ec);
            if (!extract_tree(zv, zn->child, dest, error)) {
                return false;
            }
            continue;
        }
        fs::create_directories(to.parent_path(), ec);
        if (fs::exists(to, ec)) {
            continue;
        }
        struct zfile* z = archive_getzfile(zn, zv->id, 0);
        if (!z) {
            error = "extract_archive: can't unpack '" + relative(zn, zv) + "'";
            return false;
        }
        zfile_fseek(z, 0, SEEK_SET);
        const bool ok = write_file(to, z);
        zfile_fclose(z);
        if (!ok) {
            error = "extract_archive: can't write '" + to.u8string() + "'";
            return false;
        }
    }
    return true;
}

} // namespace

PeekabooScope_zfile_list::PeekabooScope_zfile_list()
{
    zfile_list_mutex().lock();
}

PeekabooScope_zfile_list::~PeekabooScope_zfile_list()
{
    zfile_list_mutex().unlock();
}

PkcStatus pkl_identify_rom(const char* path, const char* key_dir, PkcRomInfo* info)
{
    if (!path || !info || info->size < sizeof(PkcRomInfo)) {
        return pkl_fail(PKC_E_ARGUMENT, "identify_rom: no path or info");
    }
    PkcRomInfo out{};
    out.size = sizeof(out);
    int r;
    {
        std::lock_guard<std::mutex> lock(g_service_mutex);
        r = identify(path, key_dir, out);
    }
    memcpy(info, &out, sizeof(out));
    if (r < 0) {
        return pkl_fail(PKC_E_IO, "identify_rom: can't read that file as a ROM (1 KB to 4 MB)");
    }
    if (r == 0) {
        return pkl_fail(PKC_E_NOT_FOUND, "identify_rom: not in the ROM database");
    }
    return PKC_OK;
}

namespace {

// A .zip or .7z open with zfile's archivers, under g_service_mutex; closed as it goes.
struct open_archive
{
    struct zfile* zf = nullptr;
    struct zvolume* zv = nullptr;

    // False when `name` isn't a .zip or .7z file (by its name, as PuAE's export goes) or zfile
    // can't read it as one.
    bool open(const std::string& name)
    {
        std::error_code ec;
        if (!fs::is_regular_file(utf8_path(name), ec)) {
            return false;
        }
        const bool zip = ends_with(name, ".zip") || ends_with(name, ".ZIP");
        const bool sevenzip = ends_with(name, ".7z") || ends_with(name, ".7Z");
        if (!zip && !sevenzip) {
            return false;
        }
        // ZFD_NONE: the archive's own bytes, not what zfile would unpack it to.
        std::string forward = name;
        for (char& c : forward) {
            if (c == '\\') {
                c = '/';
            }
        }
        zf = zfile_fopen(forward.c_str(), _T("rb"), ZFD_NONE);
        if (!zf) {
            return false;
        }
        zv = zip ? archive_directory_zip(zf) : archive_directory_7z(zf);
        return zv != nullptr;
    }

    ~open_archive()
    {
        if (zv) {
            zfile_fclose_archive(zv);
        }
        if (zf) {
            zfile_fclose(zf);
        }
    }
};

// extract_archive, with nothing written when the files come to more than `max_bytes`
// (Peekaboo's December 2026 review, EMU-05: a small .7z of zeros unpacked to tens of GB).
PkcStatus extract(const char* archive, const char* dest_dir, uint64_t max_bytes)
{
    if (!archive || !dest_dir) {
        return pkl_fail(PKC_E_ARGUMENT, "extract_archive: no archive or folder");
    }
    const char* refused = "extract_archive: not a .zip or .7z, or it couldn't be extracted";
    const std::string name = archive;
    const fs::path dest = utf8_path(dest_dir);
    std::error_code ec;
    if (!fs::is_regular_file(utf8_path(name), ec)) {
        return pkl_fail(PKC_E_IO, refused);
    }
    if (!fs::is_directory(dest, ec)) {
        fs::create_directories(dest, ec);
    }
    if (!fs::is_directory(dest, ec)) {
        return pkl_fail(PKC_E_IO, refused);
    }

    std::lock_guard<std::mutex> lock(g_service_mutex);
    open_archive a;
    if (!a.open(name)) {
        return pkl_fail(PKC_E_IO, refused);
    }
    std::string error;
    std::vector<listed_file> files;
    if (!check_tree(a.zv, a.zv->root.child, dest, files, error)) {
        return pkl_fail(PKC_E_IO, error.c_str());
    }
    if (const uint64_t total = total_bytes(files); total > max_bytes) {
        error = "extract_archive: its files come to " + std::to_string(total) +
                " bytes, more than the " + std::to_string(max_bytes) + " allowed";
        return pkl_fail(PKC_E_IO, error.c_str());
    }
    if (!extract_tree(a.zv, a.zv->root.child, dest, error)) {
        return pkl_fail(PKC_E_IO, error.c_str());
    }
    return PKC_OK;
}

} // namespace

PkcStatus pkl_extract_archive(const char* archive, const char* dest_dir)
{
    return extract(archive, dest_dir, UINT64_MAX);
}

PkcStatus pkl_extract_archive_limit(const char* archive, const char* dest_dir, uint64_t max_bytes)
{
    return extract(archive, dest_dir, max_bytes);
}

PkcStatus pkl_list_archive(const char* archive, char* buf, size_t cap, size_t* needed)
{
    if (!archive || !needed || (!buf && cap != 0)) {
        return pkl_fail(PKC_E_ARGUMENT, "list_archive: no archive, buffer or needed");
    }
    *needed = 0;
    std::string error;
    std::vector<listed_file> files;
    {
        std::lock_guard<std::mutex> lock(g_service_mutex);
        open_archive a;
        if (!a.open(archive)) {
            return pkl_fail(PKC_E_IO, "list_archive: not a .zip or .7z, or it couldn't be read");
        }
        // The places below whatever folder extract_archive is given; an archive it would
        // refuse before writing anything is refused here too.
        if (!check_tree(a.zv, a.zv->root.child, fs::path("folder"), files, error)) {
            error.replace(0, error.find(':'), "list_archive");
            return pkl_fail(PKC_E_IO, error.c_str());
        }
    }
    // "<bytes> <path>" each, NUL-separated, an empty string at the end.
    std::string out;
    for (const listed_file& f : files) {
        out += std::to_string(f.bytes);
        out += ' ';
        out += f.path;
        out.push_back('\0');
    }
    out.push_back('\0');
    *needed = out.size();
    if (cap < out.size()) {
        return pkl_fail(PKC_E_BUFFER, "list_archive: buffer too small");
    }
    memcpy(buf, out.data(), out.size());
    return PKC_OK;
}
