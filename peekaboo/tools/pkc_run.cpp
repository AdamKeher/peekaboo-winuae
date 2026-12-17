/*
 * pkc_run - drives a Peekaboo core library through PkcApi, with no Peekaboo around it.
 *
 * Phase 0's measuring stick: boots a machine, runs it for N frames, and prints the hash of the
 * picture every K frames, the sound, and how fast it ran. Two runs with the same arguments must
 * print the same hashes.
 *
 *   pkc_run --core peekaboo_core.dll --kick kick34005.A500 --frames 600 --png out.png
 *
 * Options:
 *   --core <lib>        the core library (required)
 *   --kick <rom>        Kickstart ROM for the built-in A500 configuration (without it, the
 *                       core's built-in AROS ROM: what CI runs, having no Kickstart)
 *   --config <file>     a .uae configuration instead of the built-in one
 *   --df0 <adf>         a disk in DF0: (built-in configuration)
 *   --frames <n>        frames to run (default 300)
 *   --hash-every <k>    print the picture's hash every k frames (default 50; 0 = only the last)
 *   --batch             one run(FRAMES, n) instead of n run(FRAME_END): measures the handover
 *   --png <file>        write the last frame
 *   --save-dir <dir>    the core's save directory (default ./pkc_run_save)
 *   --verbose           print the core's log (otherwise it goes to <save-dir>/pkc_run.log)
 */
#include "peekaboo_core.h"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

// ---- Arguments ---------------------------------------------------------------------------------

struct Options {
    std::string core;
    std::string kick;
    std::string config;
    std::string df0;
    std::string png;
    std::string save_dir = "pkc_run_save";
    uint32_t frames = 300;
    uint32_t hash_every = 50;
    bool batch = false;
    bool verbose = false;
};

[[noreturn]] void usage(const char* why)
{
    fprintf(stderr, "pkc_run: %s\n", why);
    fprintf(stderr, "usage: pkc_run --core <lib> ([--kick <rom>] [--df0 <adf>] | --config <uae>)\n"
                    "               [--frames n] [--hash-every k] [--batch] [--png file]\n"
                    "               [--save-dir dir] [--verbose]\n");
    exit(2);
}

Options parse(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage(("missing value for " + a).c_str());
            }
            return argv[++i];
        };
        if (a == "--core") o.core = value();
        else if (a == "--kick") o.kick = value();
        else if (a == "--config") o.config = value();
        else if (a == "--df0") o.df0 = value();
        else if (a == "--png") o.png = value();
        else if (a == "--save-dir") o.save_dir = value();
        else if (a == "--frames") o.frames = uint32_t(strtoul(value().c_str(), nullptr, 10));
        else if (a == "--hash-every") o.hash_every = uint32_t(strtoul(value().c_str(), nullptr, 10));
        else if (a == "--batch") o.batch = true;
        else if (a == "--verbose") o.verbose = true;
        else usage(("unknown argument " + a).c_str());
    }
    if (o.core.empty()) usage("--core is required");
    if (!o.config.empty() && (!o.kick.empty() || !o.df0.empty()))
        usage("--config can't go with --kick or --df0");
    if (o.frames == 0) usage("--frames must be at least 1");
    return o;
}

// ---- Files -------------------------------------------------------------------------------------

bool read_file(const std::string& path, std::string* out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out->append(buf, n);
    fclose(f);
    return true;
}

std::string absolute(const std::string& path)
{
#ifdef _WIN32
    char full[4096];
    return _fullpath(full, path.c_str(), sizeof full) ? std::string(full) : path;
#else
    char full[4096];
    return realpath(path.c_str(), full) ? std::string(full) : path;
#endif
}

void make_dir(const std::string& dir)
{
#ifdef _WIN32
    CreateDirectoryA(dir.c_str(), nullptr);
#else
    std::string cmd = "mkdir -p '" + dir + "'";
    if (system(cmd.c_str()) != 0) {
        fprintf(stderr, "pkc_run: can't make %s\n", dir.c_str());
    }
#endif
}

// ---- Hashes and PNG ----------------------------------------------------------------------------

uint64_t fnv1a(const void* data, size_t len, uint64_t h = 1469598103934665603ull)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

uint64_t frame_hash(const PkcFrame& f)
{
    uint64_t h = fnv1a(&f.width, sizeof f.width);
    h = fnv1a(&f.height, sizeof f.height, h);
    const uint8_t* row = static_cast<const uint8_t*>(f.pixels);
    for (uint32_t y = 0; y < f.height; y++, row += f.pitch) {
        h = fnv1a(row, size_t(f.width) * 4, h);
    }
    return h;
}

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0)
{
    crc = ~crc;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void put_be32(std::vector<uint8_t>& v, uint32_t x)
{
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

void png_chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data)
{
    put_be32(out, uint32_t(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32(out.data() + start, out.size() - start));
}

// An RGB PNG with stored (uncompressed) deflate blocks: no zlib needed.
bool write_png(const std::string& path, const PkcFrame& f)
{
    std::vector<uint8_t> raw;
    raw.reserve(size_t(f.height) * (size_t(f.width) * 3 + 1));
    const uint8_t* row = static_cast<const uint8_t*>(f.pixels);
    for (uint32_t y = 0; y < f.height; y++, row += f.pitch) {
        raw.push_back(0);
        const uint32_t* px = reinterpret_cast<const uint32_t*>(row);
        for (uint32_t x = 0; x < f.width; x++) {
            raw.push_back(uint8_t(px[x] >> 16));
            raw.push_back(uint8_t(px[x] >> 8));
            raw.push_back(uint8_t(px[x]));
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    for (size_t at = 0; at < raw.size() || at == 0;) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        const bool last = at + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(uint8_t(n));
        z.push_back(uint8_t(n >> 8));
        z.push_back(uint8_t(~n));
        z.push_back(uint8_t(~n >> 8));
        z.insert(z.end(), raw.begin() + ptrdiff_t(at), raw.begin() + ptrdiff_t(at + n));
        at += n;
        if (last) break;
    }
    put_be32(z, (b << 16) | a);

    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, f.width);
    put_be32(ihdr, f.height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;
    const bool ok = fwrite(out.data(), 1, out.size(), file) == out.size();
    return fclose(file) == 0 && ok;
}

// ---- The core's log ----------------------------------------------------------------------------

FILE* g_log_file;
bool g_verbose;

void host_log(void*, uint32_t, const char* text, size_t len)
{
    if (g_verbose) fwrite(text, 1, len, stderr);
    if (g_log_file) fwrite(text, 1, len, g_log_file);
}

std::string builtin_config(const Options& o)
{
    std::string c;
    c += "use_gui=no\n";
    if (!o.kick.empty()) {
        c += "config_description=pkc_run A500, Kickstart from --kick\n";
        c += "kickstart_rom_file=" + absolute(o.kick) + "\n";
    } else {
        c += "config_description=pkc_run A500, the core's built-in AROS ROM\n";
        c += "kickstart_rom_file=:AROS\n";
    }
    c += "chipset=ocs\nchipset_compatible=A500\nntsc=false\n";
    c += "cpu_type=68000\ncpu_model=68000\ncpu_speed=real\ncpu_compatible=true\n";
    c += "cpu_cycle_exact=true\ncpu_memory_cycle_exact=true\nblitter_cycle_exact=true\n";
    c += "chipmem_size=1\nbogomem_size=2\nfastmem_size=0\n";
    c += "nr_floppies=1\nfloppy0type=0\nfloppy_speed=100\n";
    if (!o.df0.empty()) c += "floppy0=" + absolute(o.df0) + "\n";
    c += "sound_output=exact\nsound_channels=stereo\nsound_frequency=44100\n";
    return c;
}

} // namespace


// Before configure(), each call must say why it can't answer: PKC_E_UNSUPPORTED for what this
// core doesn't implement yet, PKC_E_STATE for what needs a machine; never crash or pretend. And a
// library makes one machine at a time.
static bool check_table(const PkcApi* api, PkcCore* core, const PkcHost* host)
{
    int unsupported = 0;
    int need_machine = 0;
    bool ok = true;
    auto expect = [&](const char* name, PkcStatus got) {
        if (got == PKC_E_UNSUPPORTED) {
            unsupported++;
        } else if (got == PKC_E_STATE) {
            need_machine++;
        } else {
            fprintf(stderr, "pkc_run: %s returned %d before configure, not PKC_E_UNSUPPORTED or "
                            "PKC_E_STATE\n", name, int(got));
            ok = false;
        }
    };
    char buf[64];
    size_t needed = 0;
    int64_t knob = 0;
    uint64_t icount = 0;
    uint32_t id = 0;
    PkcApplyResult applied{};
    applied.size = sizeof applied;
    PkcMediaInfo media{};
    media.size = sizeof media;
    // A machine's line (an empty text applies nothing, so it is PKC_OK at any time).
    expect("apply_config", api->apply_config(core, "cpu_speed=max\n", &applied));
    expect("get_config", api->get_config(core, PKC_CONFIG_EFFECTIVE, buf, sizeof buf, &needed));
    expect("redraw", api->redraw(core));
    expect("media_eject", api->media_eject(core, PKC_MEDIA_DF0));
    expect("media_get", api->media_get(core, PKC_MEDIA_DF0, &media));
    expect("state_size", api->state_size(core, &needed));
    expect("read_memory", api->read_memory(core, PKC_SPACE_CPU, 0, buf, 4, PKC_MEM_PEEK));
    expect("get_snapshot", api->get_snapshot(core, PKC_SNAP_CPU, 0, buf, sizeof buf, &needed));
    expect("stop_remove", api->stop_remove(core, 1));
    expect("stream_clear", api->stream_clear(core, PKC_STREAM_COPPER, 0));
    expect("knob_get", api->knob_get(core, PKC_KNOB_PROTECT, 0, &knob));
    // The display and sound masks need no machine: the host sets them as it loads a core, before
    // configure (AmigaEmulator::PushDisplayMasks), as PuAE's adm_set_* take them at any time.
    if (api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0x05) != PKC_OK ||
        api->knob_get(core, PKC_KNOB_BITPLANE_MASK, 0, &knob) != PKC_OK || knob != 0x05 ||
        api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0xFF) != PKC_OK ||
        api->knob_set(core, PKC_KNOB_SPRITE_MASK, 0, 0x81) != PKC_OK ||
        api->knob_get(core, PKC_KNOB_SPRITE_MASK, 0, &knob) != PKC_OK || knob != 0x81 ||
        api->knob_set(core, PKC_KNOB_SPRITE_MASK, 0, 0xFF) != PKC_OK ||
        api->knob_get(core, PKC_KNOB_AUDIO_CHANNEL_MASK, 0, &knob) != PKC_OK || knob != 0x0F) {
        fprintf(stderr, "pkc_run: the display and sound masks before configure\n");
        ok = false;
    }
    expect("rev_get_icount", api->rev_get_icount(core, &icount));
    expect("action", api->action(core, PKC_ACTION_FREEZE, nullptr, 0));
    expect("clipboard_get", api->clipboard_get(core, PKC_CLIP_TEXT, buf, sizeof buf, &needed));
    expect("cputest_end", api->cputest_end(core));
    (void)id;
    // The services need no machine (services.cpp): a file that isn't there is PKC_E_IO.
    PkcRomInfo rom{};
    rom.size = sizeof rom;
    const PkcStatus identified = api->identify_rom("", nullptr, &rom);
    const PkcStatus extracted = api->extract_archive("", "");
    if (identified != PKC_E_IO || extracted != PKC_E_IO) {
        fprintf(stderr, "pkc_run: identify_rom returned %d and extract_archive %d for no file, "
                        "not PKC_E_IO\n", int(identified), int(extracted));
        ok = false;
    }

    PkcCore* second = nullptr;
    const PkcStatus again = api->create(host, &second);
    if (again != PKC_E_STATE) {
        fprintf(stderr, "pkc_run: a second create returned %d, not PKC_E_STATE\n", int(again));
        ok = false;
    }
    PkcCaps caps{};
    caps.size = sizeof caps;
    if (api->get_caps(core, &caps) != PKC_OK) {
        fprintf(stderr, "pkc_run: get_caps: %s\n", api->last_error());
        ok = false;
    }
    printf("table  %d calls PKC_E_UNSUPPORTED, %d PKC_E_STATE, second create PKC_E_STATE, "
           "caps until 0x%x, services %s\n",
           unsupported, need_machine, unsigned(caps.until_mask),
           (caps.flags & (PKC_CAP_IDENTIFY_ROM | PKC_CAP_EXTRACT_ARCHIVE)) ==
                   (PKC_CAP_IDENTIFY_ROM | PKC_CAP_EXTRACT_ARCHIVE)
               ? "identify_rom, extract_archive"
               : "none");
    return ok;
}

int main(int argc, char** argv)
{
    const Options o = parse(argc, argv);
    g_verbose = o.verbose;

#ifdef _WIN32
    HMODULE lib = LoadLibraryA(o.core.c_str());
    if (!lib) {
        fprintf(stderr, "pkc_run: can't load %s (error %lu)\n", o.core.c_str(), GetLastError());
        return 1;
    }
    auto get_api = reinterpret_cast<PkcGetApiFn>(GetProcAddress(lib, "peekaboo_core_get_api"));
#else
    void* lib = dlopen(o.core.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "pkc_run: can't load %s: %s\n", o.core.c_str(), dlerror());
        return 1;
    }
    auto get_api = reinterpret_cast<PkcGetApiFn>(dlsym(lib, "peekaboo_core_get_api"));
#endif
    if (!get_api) {
        fprintf(stderr, "pkc_run: %s has no peekaboo_core_get_api\n", o.core.c_str());
        return 1;
    }

    const std::string save_dir = absolute(o.save_dir);
    make_dir(save_dir);
    g_log_file = fopen((save_dir + "/pkc_run.log").c_str(), "wb");

    PkcHost host{};
    host.size = sizeof host;
    host.log = host_log;
    host.system_dir = save_dir.c_str();
    host.save_dir = save_dir.c_str();
    host.audio_rate = 44100;
    const PkcApi* api = get_api(PKC_ABI_MAJOR);
    if (!api) {
        fprintf(stderr, "pkc_run: the core doesn't speak ABI %u\n", unsigned(PKC_ABI_MAJOR));
        return 1;
    }
    printf("core %s, ABI %u.%u\n", api->version, unsigned(api->abi_major), unsigned(api->abi_minor));
    if (api->size < sizeof(PkcApi)) {
        fprintf(stderr, "pkc_run: the core's table is %u bytes, this header's %u\n",
                unsigned(api->size), unsigned(sizeof(PkcApi)));
        return 1;
    }
    PkcCore* core = nullptr;
    if (api->create(&host, &core) != PKC_OK || !core) {
        fprintf(stderr, "pkc_run: create: %s\n", api->last_error());
        return 1;
    }
    if (!check_table(api, core, &host)) {
        return 1;
    }

    std::string config;
    if (!o.config.empty()) {
        if (!read_file(o.config, &config)) {
            fprintf(stderr, "pkc_run: can't read %s\n", o.config.c_str());
            return 1;
        }
    } else {
        config = builtin_config(o);
    }
    if (api->configure(core, config.c_str()) != PKC_OK) {
        fprintf(stderr, "pkc_run: configure: %s\n", api->last_error());
        return 1;
    }

    std::vector<int16_t> audio(4096 * 2);
    uint64_t audio_frames = 0;
    uint64_t audio_hash = 1469598103934665603ull;
    auto drain_audio = [&]() {
        size_t n;
        while ((n = api->read_audio(core, audio.data(), audio.size() / 2)) > 0) {
            audio_frames += n;
            audio_hash = fnv1a(audio.data(), n * 4, audio_hash);
        }
    };
    auto print_hash = [&](uint32_t frame) {
        PkcFrame f{};
        if (api->get_frame(core, &f) != PKC_OK) {
            printf("frame %5u  (no picture: %s)\n", frame, api->last_error());
            return;
        }
        uint64_t lit = 0;
        uint32_t sample = 0;
        const uint8_t* row = static_cast<const uint8_t*>(f.pixels);
        for (uint32_t y = 0; y < f.height; y++, row += f.pitch) {
            const uint32_t* px = reinterpret_cast<const uint32_t*>(row);
            for (uint32_t x = 0; x < f.width; x++) {
                if (px[x] & 0xffffff) {
                    if (!lit) sample = px[x];
                    lit++;
                }
            }
        }
        printf("frame %5u  %ux%u  %016" PRIx64 "  lit %" PRIu64 " (first %08x)\n", frame, f.width,
               f.height, frame_hash(f), lit, sample);
    };

    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    double first_frame_ms = 0;
    PkcStop stop{};
    stop.size = sizeof stop;
    uint32_t done = 0;

    if (o.batch) {
        PkcRunRequest req{};
        req.size = sizeof req;
        req.until = PKC_UNTIL_FRAMES;
        req.count = o.frames;
        if (api->run(core, &req, &stop) != PKC_OK) {
            fprintf(stderr, "pkc_run: run: %s\n", api->last_error());
            return 1;
        }
        done = uint32_t(stop.frame);
        drain_audio();
    } else {
        PkcRunRequest req{};
        req.size = sizeof req;
        req.until = PKC_UNTIL_FRAME_END;
        while (done < o.frames) {
            if (api->run(core, &req, &stop) != PKC_OK) {
                fprintf(stderr, "pkc_run: run: %s\n", api->last_error());
                return 1;
            }
            if (stop.reason == PKC_STOP_QUIT) {
                printf("the machine quit after %u frames\n", done);
                break;
            }
            done++;
            if (done == 1) {
                first_frame_ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
            }
            drain_audio();
            if (o.hash_every && done % o.hash_every == 0) print_hash(done);
        }
    }
    const double seconds = std::chrono::duration<double>(clock::now() - t0).count();

    print_hash(done);
    printf("audio  %" PRIu64 " sample frames  %016" PRIx64 "\n", audio_frames, audio_hash);
    printf("stop   reason %u  frame %" PRIu64 "  vpos %u  hpos %u  pc %08x\n", unsigned(stop.reason),
           stop.frame, unsigned(stop.vpos), unsigned(stop.hpos), unsigned(stop.pc));
    const double fps = done / seconds;
    printf("speed  %u frames in %.3f s = %.1f frames/s (%.2fx a 50 Hz machine)", done, seconds, fps,
           fps / 50.0);
    if (!o.batch) printf(", first frame %.1f ms (boot)", first_frame_ms);
    printf("\n");

    if (!o.png.empty()) {
        PkcFrame f{};
        if (api->get_frame(core, &f) == PKC_OK && write_png(o.png, f)) {
            printf("wrote  %s\n", o.png.c_str());
        } else {
            fprintf(stderr, "pkc_run: can't write %s\n", o.png.c_str());
        }
    }

    const auto t1 = clock::now();
    api->destroy(core);
    printf("shutdown %.1f ms\n", std::chrono::duration<double, std::milli>(clock::now() - t1).count());
    if (g_log_file) fclose(g_log_file);
    return 0;
}
