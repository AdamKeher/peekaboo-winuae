/*
 * affinity.cpp - the emulator thread and WinUAE's Denise thread on two cores of one L3 (F44).
 *
 * The emulator thread queues each line for the Denise thread, which draws it; the two hand lines
 * to each other all frame, both busy. Workbench 1.3 to frame 3000 (private/docs/core-api.md,
 * F44) on a Ryzen 9 5900X, by where Windows put the two:
 *  - two cores of one L3: 8.3-8.5 s;
 *  - one core's two SMT threads: 15.5 s (each gets half a core);
 *  - two cores of different L3s (CCDs): 12.8-13.3 s (every handover crosses dies).
 * Left to itself Windows picks any of these, run by run. So both threads keep to one logical
 * processor of each core of the L3 the emulator thread started on (of every core, with one L3):
 * two threads on that mask can't share a core. On a hybrid part, the fastest cores of that L3.
 * The emulator thread calls it as it starts (api.cpp's emulator_thread_main), the Denise thread
 * from its first line (PEEKABOO_HOOK(denise_thread) in drawing.cpp). With fewer than two such
 * cores nothing changes. Windows only; on the other platforms it does nothing.
 */
#include <mutex>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "layer.h"
#include "peekaboo_hooks.h"

namespace {
#ifdef _WIN32
std::once_flag g_once;
GROUP_AFFINITY g_mask{};
bool g_pin = false;

std::vector<unsigned char> processor_info(LOGICAL_PROCESSOR_RELATIONSHIP relation)
{
    DWORD len = 0;
    GetLogicalProcessorInformationEx(relation, nullptr, &len);
    std::vector<unsigned char> buf(len);
    if (len == 0 ||
        !GetLogicalProcessorInformationEx(
            relation, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data()), &len))
        return {};
    buf.resize(len);
    return buf;
}

template <class F> void each(const std::vector<unsigned char>& buf, F f)
{
    for (size_t off = 0; off + sizeof(DWORD) * 2 <= buf.size();) {
        const auto* e =
            reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Size == 0)
            break;
        f(*e);
        off += e->Size;
    }
}

int bits(KAFFINITY m)
{
    int n = 0;
    for (; m; m &= m - 1)
        n++;
    return n;
}

// One logical processor of each of the fastest cores in the L3 the calling thread is on.
void pick()
{
    PROCESSOR_NUMBER here{};
    GetCurrentProcessorNumberEx(&here);
    const KAFFINITY self = KAFFINITY(1) << here.Number;

    KAFFINITY l3 = 0;
    int l3s = 0;
    each(processor_info(RelationCache), [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& e) {
        if (e.Cache.Level != 3)
            return;
        l3s++;
        if (e.Cache.GroupMask.Group == here.Group && (e.Cache.GroupMask.Mask & self))
            l3 = e.Cache.GroupMask.Mask;
    });

    struct Core
    {
        KAFFINITY mask;
        BYTE efficiency;
    };
    std::vector<Core> cores;
    BYTE best = 0;
    each(processor_info(RelationProcessorCore),
         [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& e) {
             const GROUP_AFFINITY& g = e.Processor.GroupMask[0];
             if (g.Group != here.Group || (l3 && !(g.Mask & l3)))
                 return;
             cores.push_back({g.Mask, e.Processor.EfficiencyClass});
             best = e.Processor.EfficiencyClass > best ? e.Processor.EfficiencyClass : best;
         });

    KAFFINITY mask = 0;
    for (const Core& c : cores) {
        if (c.efficiency == best)
            mask |= c.mask & (~c.mask + 1); // the core's lowest logical processor
    }
    g_pin = bits(mask) >= 2;
    if (g_pin) {
        g_mask.Group = here.Group;
        g_mask.Mask = mask;
        pkl_logf(PKC_LOG_INFO,
                 "peekaboo_core: the emulator and Denise threads on %d cores of one of %d L3s "
                 "(group %u, mask %llx)\n",
                 bits(mask), l3s, unsigned(here.Group), static_cast<unsigned long long>(mask));
    }
}
#endif
} // namespace

void pkl_affinity_this_thread(void)
{
#ifdef _WIN32
    std::call_once(g_once, pick);
    if (g_pin) {
        GROUP_AFFINITY ga = g_mask;
        SetThreadGroupAffinity(GetCurrentThread(), &ga, nullptr);
    }
#endif
}

void peekaboo_hook_denise_thread(void) { pkl_affinity_this_thread(); }
