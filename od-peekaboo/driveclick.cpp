/*
 * driveclick.cpp - the drive sounds from the library itself (peekaboo_hook_driveclick_samples).
 *
 * Upstream's od-unix/driveclick.cpp reads WinUAE's A500 sample set from od-win32/resources/ by
 * path: the source tree the library was built from, an install's data folder, or the
 * executable's folder. A packaged Peekaboo has none of those, so its drives made no sound
 * whatever the volume. The five files are built into the library (peekaboo/CMakeLists.txt writes
 * them as arrays into peekaboo_drive_samples.inc) and decoded here as upstream decodes a file.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#ifdef DRIVESOUND

#include "driveclick.h"
#include "uae.h"

#include <cstddef>
#include <vector>

namespace {

#include "peekaboo_drive_samples.inc"

struct BuiltinSample
{
    const unsigned char* data;
    size_t size;
    int slot;
};

const BuiltinSample kSamples[] = {
    {k_drive_click, sizeof k_drive_click, DS_CLICK},
    {k_drive_spin, sizeof k_drive_spin, DS_SPIN},
    {k_drive_spinnd, sizeof k_drive_spinnd, DS_SPINND},
    {k_drive_startup, sizeof k_drive_startup, DS_START},
    {k_drive_snatch, sizeof k_drive_snatch, DS_SNATCH},
};

} // namespace

bool peekaboo_hook_driveclick_samples(struct drvsample* samples)
{
    for (const BuiltinSample& builtin : kSamples) {
        // decodewav() takes a writable buffer and allocates the samples with xmalloc, as
        // upstream's file loader has it, so driveclick_free() frees them the same way.
        std::vector<uae_u8> bytes(builtin.data, builtin.data + builtin.size);
        int length = int(builtin.size);
        struct drvsample* sample = samples + builtin.slot;
        sample->p = decodewav(bytes.data(), &length);
        sample->len = sample->p ? length : 0;
        if (!sample->p || sample->len <= 0) {
            write_log(
                _T("peekaboo_core: a built-in drive sound didn't decode; trying the files\n"));
            // Upstream's loader fills the same slots: the ones decoded so far go first.
            for (const BuiltinSample& decoded : kSamples) {
                xfree(samples[decoded.slot].p);
                samples[decoded.slot].p = nullptr;
                samples[decoded.slot].len = 0;
            }
            return false;
        }
    }
    return true;
}

#endif // DRIVESOUND
