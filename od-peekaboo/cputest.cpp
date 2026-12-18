/*
 * cputest.cpp - the CPU test mode (PuAE's 1700, adm_cputest.inc), the finishing run's part D3:
 * PKC_CAP_CPUTEST, cputest_begin / cputest_run / cputest_end.
 *
 * Single 68000 instructions against a flat 16 MB address space, for a conformance corpus
 * (registers, the prefetch queue and RAM bytes in; one instruction; registers, prefetch and RAM
 * out). begin swaps every memory bank for a test bank over a 16 MB buffer and saves the CPU's
 * registers; run sets the registers and the bytes, calls the opcode's handler from the CPU table
 * in use and reads everything back; end puts the banks and the registers back.
 *
 * Only the 68000 prefetch table (cpuemu_11: a 68000, "compatible", not cycle-exact) can be
 * tested so: the cycle-exact table waits for the chip bus, which runs the chipset. Cycle counts
 * are the handler's return value, which leaves out exception processing. The machine is parked
 * at a frame end and the host's thread runs the handlers, so while the mode is on the CPU's
 * x_do_cycles* run nothing (an exception's cycles would run the chipset's events), cpu_halt()
 * and cpureset() only note that they were reached, an exception raises no EXCEPTION stop
 * (stops.cpp) and run() is refused (api.cpp). A read of guest memory meanwhile sees the test
 * memory, as on PuAE.
 */
// clang-format off: WinUAE's headers need this order.
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "newcpu.h"
#include "mmu_common.h"
// clang-format on

#include "layer.h"
#include "peekaboo_hooks.h"

#include <cstdlib>
#include <cstring>

namespace {

constexpr uint32_t kSize = 0x1000000u;
constexpr uint32_t kMask = 0x00ffffffu;
constexpr int kDirtyMax = 65536;
constexpr uint32_t kHalted = 1; // the CPU halted (a double bus fault)
constexpr uint32_t kReset = 2;  // the RESET instruction ran (the machine was not reset)
constexpr uint32_t kThrown = 4; // the handler threw a bus or address error to the run loop

struct State // PuAE's adm_cputest_state_t: the host's core::CpuTestState
{
    uint32_t d[8];
    uint32_t a[7];
    uint32_t usp, ssp;
    uint32_t pc; // the instruction's address (in) / the next one's (out)
    uint16_t sr;
    uint16_t pad;
    uint16_t prefetch[2]; // IR and IRC
    uint32_t cycles;      // out: 68000 clocks the handler reports
    uint32_t flags;       // out: kHalted, kReset, kThrown
};
static_assert(sizeof(State) == 88, "PuAE's adm_cputest_state_t");

bool g_on = false;
uint32_t g_events = 0;
uint8_t* g_mem = nullptr;
addrbank* g_saved_banks[MEMORY_BANKS];
struct regstruct g_saved_regs;
int g_saved_bus_error = 0;
void (*g_saved_do_cycles)(int) = nullptr;
void (*g_saved_do_cycles_pre)(int) = nullptr;
void (*g_saved_do_cycles_post)(int, uae_u32) = nullptr;
uint32_t g_dirty[kDirtyMax];
int g_ndirty = 0;
bool g_overflow = false;
addrbank g_bank;

void touch(uint32_t a)
{
    if (g_ndirty < kDirtyMax) {
        g_dirty[g_ndirty++] = a;
    } else {
        g_overflow = true;
    }
}

uae_u32 b(uaecptr a) { return g_mem[a & kMask]; }

void pb(uaecptr a, uae_u32 v)
{
    a &= kMask;
    g_mem[a] = uae_u8(v);
    touch(a);
}

uae_u32 REGPARAM2 lget(uaecptr a)
{
    return (b(a) << 24) | (b(a + 1) << 16) | (b(a + 2) << 8) | b(a + 3);
}
uae_u32 REGPARAM2 wget(uaecptr a) { return (b(a) << 8) | b(a + 1); }
uae_u32 REGPARAM2 bget(uaecptr a) { return b(a); }
void REGPARAM2 lput(uaecptr a, uae_u32 v)
{
    pb(a, v >> 24);
    pb(a + 1, v >> 16);
    pb(a + 2, v >> 8);
    pb(a + 3, v);
}
void REGPARAM2 wput(uaecptr a, uae_u32 v)
{
    pb(a, v >> 8);
    pb(a + 1, v);
}
void REGPARAM2 bput(uaecptr a, uae_u32 v) { pb(a, v); }
uae_u8* REGPARAM2 xlate(uaecptr a) { return g_mem + (a & kMask); }
int REGPARAM2 check(uaecptr a, uae_u32 size) { return ((a & kMask) + size) <= kSize; }

void no_cycles(int) {}
void no_cycles_post(int, uae_u32) {}

void clear_dirty()
{
    if (g_overflow) {
        memset(g_mem, 0, kSize + 16);
    } else {
        for (int i = 0; i < g_ndirty; i++) {
            g_mem[g_dirty[i]] = 0;
        }
    }
    g_ndirty = 0;
    g_overflow = false;
}

} // namespace

bool pkl_cputest_on(void) { return g_on; }

bool peekaboo_hook_cputest_halt(void)
{
    if (!g_on) {
        return false;
    }
    g_events |= kHalted;
    return true;
}

bool peekaboo_hook_cputest_reset(void)
{
    if (!g_on) {
        return false;
    }
    g_events |= kReset;
    return true;
}

PkcStatus pkl_cputest_begin(void)
{
    if (g_on) {
        return PKC_OK;
    }
    if (currprefs.cpu_model != 68000 || !currprefs.cpu_compatible || currprefs.cpu_cycle_exact ||
        currprefs.cpu_memory_cycle_exact) {
        return pkl_fail(PKC_E_UNSUPPORTED, "cputest_begin: only a 68000 with the prefetch table "
                                           "(compatible, not cycle-exact) can be tested");
    }
    g_mem = static_cast<uint8_t*>(calloc(1, kSize + 16));
    if (!g_mem) {
        return pkl_fail(PKC_E_INTERNAL, "cputest_begin: no memory for the test bank");
    }
    memset(&g_bank, 0, sizeof(g_bank));
    g_bank.lget = lget;
    g_bank.wget = wget;
    g_bank.bget = bget;
    g_bank.lput = lput;
    g_bank.wput = wput;
    g_bank.bput = bput;
    g_bank.xlateaddr = xlate;
    g_bank.check = check;
    g_bank.label = _T("cputest");
    g_bank.name = _T("CPU test memory");
    g_bank.lgeti = lget;
    g_bank.wgeti = wget;
    g_bank.flags = ABFLAG_RAM;
    memcpy(g_saved_banks, mem_banks, sizeof(g_saved_banks));
    g_saved_regs = regs;
    g_saved_bus_error = hardware_bus_error;
    g_saved_do_cycles = x_do_cycles;
    g_saved_do_cycles_pre = x_do_cycles_pre;
    g_saved_do_cycles_post = x_do_cycles_post;
    for (int i = 0; i < MEMORY_BANKS; i++) {
        mem_banks[i] = &g_bank;
    }
    x_do_cycles = no_cycles;
    x_do_cycles_pre = no_cycles;
    x_do_cycles_post = no_cycles_post;
    g_ndirty = 0;
    g_overflow = false;
    g_on = true;
    return PKC_OK;
}

PkcStatus pkl_cputest_end(void)
{
    if (!g_on) {
        return PKC_OK;
    }
    memcpy(mem_banks, g_saved_banks, sizeof(g_saved_banks));
    regs = g_saved_regs;
    hardware_bus_error = g_saved_bus_error;
    x_do_cycles = g_saved_do_cycles;
    x_do_cycles_pre = g_saved_do_cycles_pre;
    x_do_cycles_post = g_saved_do_cycles_post;
    free(g_mem);
    g_mem = nullptr;
    g_on = false;
    return PKC_OK;
}

PkcStatus pkl_cputest_run(void* state, size_t state_size, const uint32_t* ram, size_t ram_count,
                          const uint32_t* read_addrs, uint8_t* read_out, size_t read_count)
{
    if (!state || (!ram && ram_count) || (read_count && (!read_addrs || !read_out))) {
        return pkl_fail(PKC_E_ARGUMENT, "cputest_run: no state, RAM or reads");
    }
    if (state_size != sizeof(State)) {
        return pkl_fail(PKC_E_ARGUMENT, "cputest_run: the state is PuAE's 88-byte layout");
    }
    if (!g_on) {
        return pkl_fail(PKC_E_STATE, "cputest_run: not in the CPU test mode (cputest_begin first)");
    }
    State* st = static_cast<State*>(state);
    clear_dirty();
    for (size_t i = 0; i < ram_count; i++) {
        pb(ram[2 * i], ram[2 * i + 1]);
    }
    for (int i = 0; i < 8; i++) {
        m68k_dreg(regs, i) = st->d[i];
    }
    for (int i = 0; i < 7; i++) {
        m68k_areg(regs, i) = st->a[i];
    }
    // The status register field by field: MakeFromSR() would swap the stacks and raise trace and
    // interrupt work for the run loop.
    regs.sr = st->sr;
    regs.t1 = (st->sr >> 15) & 1;
    regs.t0 = (st->sr >> 14) & 1;
    regs.s = (st->sr >> 13) & 1;
    regs.m = 0;
    regs.intmask = (st->sr >> 8) & 7;
    SET_XFLG((st->sr >> 4) & 1);
    SET_NFLG((st->sr >> 3) & 1);
    SET_ZFLG((st->sr >> 2) & 1);
    SET_VFLG((st->sr >> 1) & 1);
    SET_CFLG(st->sr & 1);
    regs.usp = st->usp;
    regs.isp = st->ssp;
    m68k_areg(regs, 7) = regs.s ? st->ssp : st->usp;
    regs.spcflags = 0;
    regs.stopped = 0;
    regs.halted = 0;
    regs.loop_mode = 0;
    // 6.x's bus state, which 5.3.1 didn't have: nothing left from the test before.
    regs.db = 0;
    regs.read_buffer = 0;
    regs.write_buffer = 0;
    regs.ipl[0] = regs.ipl[1] = 0;
    regs.ipl_pin = 0;
    hardware_bus_error = 0;

    m68k_setpc(st->pc);
    regs.ir = st->prefetch[0];
    regs.irc = st->prefetch[1];
    regs.opcode = regs.ir;
    regs.ird = regs.ir;
    regs.instruction_pc = st->pc;
    g_events = 0;
    st->flags = 0;
    uae_u32 cycles = 0;
    try {
        cycles = (*cpufunctbl[regs.opcode])(regs.opcode) & 0xffff;
    } catch (m68k_exception&) {
        st->flags |= kThrown;
    }
    st->flags |= g_events;
    st->cycles = cycles / (CYCLE_UNIT / 2);

    MakeSR();
    st->sr = regs.sr;
    for (int i = 0; i < 8; i++) {
        st->d[i] = m68k_dreg(regs, i);
    }
    for (int i = 0; i < 7; i++) {
        st->a[i] = m68k_areg(regs, i);
    }
    if (regs.s) {
        st->ssp = m68k_areg(regs, 7);
        st->usp = regs.usp;
    } else {
        st->usp = m68k_areg(regs, 7);
        st->ssp = regs.isp;
    }
    st->pc = m68k_getpc();
    st->prefetch[0] = regs.ir;
    st->prefetch[1] = regs.irc;
    for (size_t i = 0; i < read_count; i++) {
        read_out[i] = uae_u8(b(read_addrs[i]));
    }
    regs.spcflags = 0;
    return PKC_OK;
}
