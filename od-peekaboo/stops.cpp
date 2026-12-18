/*
 * stops.cpp - phase 2 group 2: WinUAE's debugger, run by the API.
 *
 * debug() stops through the remote debugger's seam: with gdb_server_connected() true it calls
 * gdb_target_stopped() and gdb_server_stop() and returns without its console loop. The five
 * gdb_* files are left out of the library (peekaboo/CMakeLists.txt) and this file is that seam:
 * gdb_server_stop() hands the machine to the host, PKC_STOP_DEBUGGER, or PKC_STOP_CONDITION for
 * a stop condition of the API's own. debug() calls gdb_target_check_stop() before each
 * instruction while it checks (trace_mode set), which is where the API's per-instruction stops
 * live (INSTRUCTIONS, BOOTBLOCK, and PuAE's console commands fx and fu) and the CPU trace is
 * recorded; gdb_target_exception() is every exception's way in (EXCEPTION). A beam stop is
 * WinUAE's own (fs v h, through an accessor).
 *
 * PC and MEMORY conditions are WinUAE's own breakpoint nodes and watch slots (bpnodes, mwnodes,
 * debug.h): F19's typed view of them, written and read here directly. Their stops are the
 * debugger's (PKC_STOP_DEBUGGER), as PuAE's are.
 *
 * Threads: the gdb_* calls come on the emulator thread while it owns the machine; the pkl_*
 * calls on the host thread while it does, but pkl_stops_resumed and pkl_stops_frame_end, which
 * the emulator thread makes.
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "debug.h"
#include "disasm.h"
#include "gdb_server.h"

#include "peekaboo_core.h"

#include "layer.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

// The accessor blocks (debug.cpp, newcpu.cpp).
int peekaboo_debug_trace_mode(void);
void peekaboo_debug_resume(int check);
void peekaboo_debug_cancel_trace(void);
void peekaboo_debug_set_nextpc(uaecptr pc);
int peekaboo_debug_beam(int set, int v, int h);
const struct memwatch_node* peekaboo_debug_watch_hit(void);
int peekaboo_cpu_opcode_words(uae_u16 opcode);

namespace {

// ---- The conditions ----------------------------------------------------------------------------

// The API's own kinds: one of each, as PuAE holds them.
struct Own
{
    uint32_t id = 0; // 0: none
    PkcStopCond c{};
};
Own g_instructions, g_bootblock, g_exception, g_beam, g_copper;
// DISK (disklog.cpp judges each transfer): stays armed, as PuAE's and EXCEPTION.
Own g_disk;
// ICOUNT (group 8): stop before the instruction at position c.count (rev.cpp), one-shot.
Own g_icount;
// run(UNTIL_ICOUNT): the same, as the run's own end (PKC_STOP_UNTIL).
bool g_until_on = false, g_until_hit = false;
uint64_t g_until_icount = 0;
uint32_t g_next_id = 1;

uint32_t g_insn_executed = 0;  // INSTRUCTIONS: checked so far
uaecptr g_prev_pc = 0xffffffff; // BOOTBLOCK: the instruction before
int g_exception_pending = -1;   // EXCEPTION: the vector that came in

// PuAE's console commands WinUAE 6.1 lacks (1540, 1550), kept here.
bool g_fx = false; // run until the PC leaves [lo, hi)
uaecptr g_fx_lo = 0, g_fx_hi = 0;
int g_fu = 0; // step out: 1 waiting for the return, 2 running to the address it returns to
uaecptr g_fu_sp = 0, g_fu_ret = 0;
int g_fu_s = 0;

// PC and MEMORY: the tables' view.
struct Debug
{
    uint32_t id;
    PkcStopCond c;
    bool api;
    std::string sig;
    bool mem = false; // PuAE's 1550: the condition compares memory (cond_operand M<addr>.<size>)
    uaecptr mem_addr = 0;
    int mem_size = 0;
};
std::vector<Debug> g_debug;

// ---- What stopped the machine ------------------------------------------------------------------

uint32_t g_fired = 0;     // PKC_COND_* bits, this run
uint32_t g_condition = 0; // the one run() reports
uint32_t g_cond_kind = 0;
bool g_console_stop = false; // fx / fu
PkcStopHit g_hit{};
bool g_have_hit = false;
PkcStopHit g_watch{};
bool g_have_watch_run = false;
bool g_rearm = true;

// ---- Streams -----------------------------------------------------------------------------------

constexpr uint64_t kTraceRing = 50000; // PuAE's ADM_MAX_CPU_TRACE_ENTRIES
std::vector<PkcCpuTraceRecord> g_trace;
uint64_t g_trace_pos = 0, g_trace_frame_begin = 0, g_trace_frame_end = 0;
bool g_trace_on = false;

constexpr size_t kWatchLog = 65536; // PuAE's 1420 ring
// PKC_KNOB_PROTECT's locks: the memwatch slots they hold (frozen nodes), and the table's size.
bool g_protect_slot[MEMWATCH_TOTAL] = {};
uint32_t g_protect_count = 0;
// PKC_STREAM_SMC's memwatch nodes over the machine's RAM (smc.cpp).
bool g_smc_slot[MEMWATCH_TOTAL] = {};
// PKC_KNOB_FAULT_BUS's rules (fault.cpp): the rule + 1 a memwatch slot holds, 0 none.
int g_fault_rule1[MEMWATCH_TOTAL] = {};
// PKC_KNOB_REV_WLOG's node (rev.cpp), -1 none.
int g_wlog_slot = -1;
// PKC_KNOB_REV_QUIET: what quiet mode took from the breakpoints and the stopping watchpoints, put
// back when it ends.
bool g_quiet = false;
int g_quiet_bp[BREAKPOINT_TOTAL] = {};
bool g_quiet_watch[MEMWATCH_TOTAL] = {}; // made log-only for quiet mode
bool g_quiet_nobreak[MEMWATCH_TOTAL] = {};
int g_quiet_remote[MEMWATCH_TOTAL] = {};
std::deque<PkcMemwatchRecord> g_watch_log;
uint64_t g_watch_next = 0; // records drained so far
uint32_t g_watch_dropped = 0;
uint32_t g_frames = 0;

constexpr uint64_t bit(uint32_t kind)
{
    return uint64_t(1) << kind;
}

// set_register(PC) at a frame end (pkl_stops_pending_pc): the PC to write at the next boundary.
int64_t g_pending_pc = -1;
bool g_pending_pc_trace = false; // no trace was on when it was asked for
bool g_pending_pc_done = false;  // written: the next frame end drops the check it needed

bool need_check(void)
{
    return g_trace_on || g_instructions.id || g_bootblock.id || g_fx || g_fu || g_pending_pc >= 0 ||
           pkl_smc_on() || g_icount.id || g_until_on;
}

void fire(Own& own, uint32_t kind)
{
    g_fired |= 1u << kind;
    if (!g_condition) {
        g_condition = own.id;
        g_cond_kind = kind;
        g_hit.id = own.id;
        g_hit.kind = kind;
    }
    g_have_hit = true;
    if (own.c.flags & PKC_COND_ONE_SHOT) {
        own.id = 0;
    }
}

// PuAE's 0580: the ROM's jump to a boot block, by the DOS signature and the boot checksum 12
// bytes behind the PC (Kickstart calls bootblock+12).
bool bootblock_entered(uaecptr pc)
{
    const uaecptr prev = g_prev_pc;
    g_prev_pc = pc;
    if (pc < 12 || pc >= chipmem_bank.allocated_size || prev < 0x00e00000) {
        return false;
    }
    if ((get_long_debug(pc - 12) & 0xffffff00) != 0x444f5300) {
        return false;
    }
    uae_u32 sum = 0;
    for (uae_u32 i = 0; i < 256; i++) {
        const uae_u32 old = sum;
        sum += get_long_debug(pc - 12 + i * 4);
        if (sum < old) {
            sum++;
        }
    }
    return sum == 0xffffffff;
}

void trace_record(uaecptr pc)
{
    if (g_trace.size() != kTraceRing) {
        g_trace.assign(kTraceRing, PkcCpuTraceRecord{});
    }
    PkcCpuTraceRecord& r = g_trace[size_t(g_trace_pos % kTraceRing)];
    memset(&r, 0, sizeof(r));
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.pc = pc;
    const uae_u16 opcode = get_word_debug(pc);
    int words = std::clamp(peekaboo_cpu_opcode_words(opcode), 1, 5);
    for (int i = 0; i < words; i++) {
        const uae_u16 w = i == 0 ? opcode : get_word_debug(pc + uaecptr(i * 2));
        r.raw[i * 2] = uint8_t(w >> 8);
        r.raw[i * 2 + 1] = uint8_t(w);
    }
    r.raw_len = uint8_t(words * 2);
    for (int i = 0; i < 8; i++) {
        r.d[i] = m68k_dreg(regs, i);
        r.a[i] = m68k_areg(regs, i);
    }
    MakeSR();
    r.sr = regs.sr;
    r.cycle = uint32_t(get_cycles() / CYCLE_UNIT);
    g_trace_pos++;
}

// Register names as WinUAE's debugger has them (debug.cpp's debugregs), its breakpoint types.
const char* const kRegs[] = {"D0",   "D1",   "D2",   "D3",   "D4",   "D5",    "D6",   "D7",   "A0",
                             "A1",   "A2",   "A3",   "A4",   "A5",   "A6",    "A7",   "PC",   "USP",
                             "MSP",  "ISP",  "VBR",  "SR",   "CCR",  "CACR",  "CAAR", "SFC",  "DFC",
                             "TC",   "ITT0", "ITT1", "DTT0", "DTT1", "BUSC",  "PCR",  "FPIAR", "FPCR",
                             "FPSR", "FP0",  "FP1",  "FP2",  "FP3",  "FP4",   "FP5",  "FP6",  "FP7"};
constexpr int kRegCount = int(sizeof(kRegs) / sizeof(kRegs[0]));

int reg_index(const char* name)
{
    for (int i = 0; i < kRegCount; i++) {
        const char* a = name;
        const char* b = kRegs[i];
        while (*a && toupper((unsigned char)*a) == *b) {
            a++;
            b++;
        }
        if (!*a && !*b) {
            return i;
        }
    }
    return -1;
}

// PuAE's 1550 memory operand: M<hex>, M$<hex>, [<hex>] or [$<hex>], with .B, .W or .L (a word
// when unsized), as the host's NormalizeConditionOperand takes it.
struct MemOperand
{
    bool is = false; // it is meant as memory
    bool ok = false; // and it parses
    uaecptr addr = 0;
    int size = 2;
};

MemOperand parse_mem(const char* text)
{
    std::string t;
    for (const char* p = text; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            t.push_back(char(toupper((unsigned char)*p)));
        }
    }
    MemOperand m;
    const bool bracket = !t.empty() && t[0] == '[';
    m.is = bracket || (t.size() > 1 && t[0] == 'M' && (t[1] == '$' || isxdigit((unsigned char)t[1])));
    if (!m.is) {
        return m;
    }
    size_t i = 1, digits = 0;
    if (i < t.size() && t[i] == '$') {
        i++;
    }
    while (i < t.size() && isxdigit((unsigned char)t[i])) {
        if (++digits > 8) {
            return m;
        }
        const char c = t[i++];
        m.addr = (m.addr << 4) | uaecptr(c >= 'A' ? c - 'A' + 10 : c - '0');
    }
    if (!digits) {
        return m;
    }
    if (bracket) {
        if (i >= t.size() || t[i] != ']') {
            return m;
        }
        i++;
    }
    if (i < t.size()) {
        if (t[i] != '.' || i + 2 != t.size()) {
            return m;
        }
        m.size = t[i + 1] == 'B' ? 1 : t[i + 1] == 'W' ? 2 : t[i + 1] == 'L' ? 4 : 0;
        if (!m.size) {
            return m;
        }
    }
    m.ok = true;
    return m;
}

// check_breakpoint's unsigned compare.
bool compare(uae_u32 cval, uint32_t oper, uae_u32 v1, uae_u32 v2, uae_u32 mask)
{
    cval &= mask;
    v1 &= mask;
    v2 &= mask;
    switch (oper) {
    case PKC_OPER_EQ: return cval == v1;
    case PKC_OPER_NE: return cval != v1;
    case PKC_OPER_LE: return cval <= v1;
    case PKC_OPER_GE: return cval >= v1;
    case PKC_OPER_LT: return cval < v1;
    case PKC_OPER_GT: return cval > v1;
    case PKC_OPER_RANGE: return cval >= v1 && cval <= v2;
    case PKC_OPER_NRANGE: return cval <= v1 || cval >= v2;
    default: return false;
    }
}

std::string node_sig(int i)
{
    const breakpoint_node& n = bpnodes[i];
    char s[96];
    snprintf(s, sizeof(s), "%d %d %x %x %x %d", n.type, n.oper, n.value1, n.value2, n.mask,
             n.chain);
    return s;
}

std::string watch_sig(int i)
{
    const memwatch_node& m = mwnodes[i];
    char s[128];
    snprintf(s, sizeof(s), "%x %d %d %x %d %x %x %d %d", m.addr, m.size, m.rwi, m.access_mask,
             m.val_enabled, m.val, m.pc, m.mustchange, m.nobreak ? 1 : 0);
    return s;
}

bool is_pc_node(int i)
{
    const breakpoint_node& n = bpnodes[i];
    return n.type == BREAKPOINT_REG_PC && n.oper == BREAKPOINT_CMP_EQUAL;
}

void compare_of(int i, PkcStopCond& c)
{
    const breakpoint_node& n = bpnodes[i];
    c.cond_oper = uint32_t(n.oper + 1);
    c.cond_value = n.value1;
    c.cond_mask = n.mask;
    c.cond_value2 = n.value2;
    c.cond_slot = uint32_t(i);
    snprintf(c.cond_operand, sizeof(c.cond_operand), "%s",
             n.type >= 0 && n.type < kRegCount ? kRegs[n.type] : "?");
}

PkcStopCond foreign_node(int i)
{
    PkcStopCond c{};
    c.size = sizeof(PkcStopCond);
    c.kind = PKC_COND_PC;
    c.flags = PKC_COND_FOREIGN | (bpnodes[i].enabled < 0 ? uint32_t(PKC_COND_DISABLED) : 0u);
    c.slot = uint32_t(i);
    c.cond_slot = PKC_SLOT_ANY;
    const int chain = bpnodes[i].chain;
    if (is_pc_node(i)) {
        c.addr = bpnodes[i].value1;
        c.count = uint64_t(std::max(bpnodes[i].cnt - 1, 0));
        if (chain >= 0 && chain != i && chain < BREAKPOINT_TOTAL && bpnodes[chain].enabled) {
            compare_of(chain, c);
        }
    } else {
        c.addr = PKC_PC_ANY; // the node is its own compare
        compare_of(i, c);
    }
    return c;
}

PkcStopCond foreign_watch(int i)
{
    const memwatch_node& m = mwnodes[i];
    PkcStopCond c{};
    c.size = sizeof(PkcStopCond);
    c.kind = PKC_COND_MEMORY;
    c.flags = PKC_COND_FOREIGN | (m.nobreak ? uint32_t(PKC_COND_LOG) : 0u) |
              (m.mustchange ? uint32_t(PKC_COND_CHANGED) : 0u);
    c.slot = uint32_t(i);
    c.cond_slot = PKC_SLOT_ANY;
    c.addr = m.addr;
    c.end = m.addr + uae_u32(m.size) - 1;
    c.access = ((m.rwi & 1) ? PKC_ACCESS_READ : 0u) | ((m.rwi & 2) ? PKC_ACCESS_WRITE : 0u) |
               ((m.rwi & 4) ? PKC_ACCESS_EXEC : 0u);
    c.source = m.access_mask;
    if (m.val_enabled) {
        c.access |= PKC_ACCESS_VALUE;
        c.value = m.val;
        c.width = uint32_t(m.val_size);
        c.mask = m.val_size >= 4 ? 0xffffffffu : (1u << (m.val_size * 8)) - 1u;
    }
    if (m.pc != 0xffffffff) {
        c.access |= PKC_ACCESS_PC;
        c.pc = m.pc;
    }
    return c;
}

// PKC_KNOB_WATCH_EXT (third run part C, PuAE's 1440): a watch slot's conditions on each access
// it catches, judged in gdb_target_watch_hit(). WinUAE's node fields don't fit them: its value
// compare masks by the range's length, mustchange is "changed", not "was this", and an exact
// match (MW_REMOTE_EXACT) is the address and the size, not the width alone. Making the slot
// again, removing it or a new machine clears it.
struct WatchExt
{
    uint32_t flags = 0;
    uint32_t value = 0, old_value = 0, value_mask = 0;
    uint32_t addr_mask = 0, addr_compare = 0;
    int width = 0;
    bool stops = false; // a watch that stops (else it logs)
};
WatchExt g_ext[MEMWATCH_TOTAL];

bool ext_match(const WatchExt& x, uaecptr addr, int size, uint32_t val, uint32_t oldval,
               bool isoldval)
{
    const uint32_t width = size == 4 ? 0xffffffffu : (size == 2 ? 0xffffu : 0xffu);
    if ((x.flags & PKC_WATCH_WIDTH) && size != x.width) {
        return false;
    }
    if (x.flags & PKC_WATCH_ADDR_MASK) {
        bool hit = false;
        for (int b = 0; b < size && !hit; b++) {
            hit = ((uint32_t(addr) + uint32_t(b)) & x.addr_mask) == (x.addr_compare & x.addr_mask);
        }
        if (!hit) {
            return false;
        }
    }
    if ((x.flags & PKC_WATCH_VALUE) &&
        (val & width & x.value_mask) != (x.value & width & x.value_mask)) {
        return false;
    }
    if (x.flags & PKC_WATCH_OLD) {
        // Only memory that reads back has an old value: a write to a custom register or to
        // unmapped space never matches one (PuAE's rule).
        if (!isoldval || (oldval & width & x.value_mask) != (x.old_value & width & x.value_mask)) {
            return false;
        }
    }
    return true;
}

// Re-reads the tables. An API-made condition whose node or slot the console has removed or
// replaced goes (with a register node it chained, if that is still the one it wrote); a node or
// slot the console made gets an id, the one it had while it stays as it is.
void sync(void)
{
    std::vector<Debug> kept, foreign;
    for (Debug& d : g_debug) {
        if (!d.api) {
            foreign.push_back(std::move(d));
            continue;
        }
        const PkcStopCond& c = d.c;
        if (c.kind == PKC_COND_PC) {
            const int s = int(c.slot);
            if (bpnodes[s].enabled && is_pc_node(s) && bpnodes[s].value1 == c.addr) {
                kept.push_back(std::move(d));
                continue;
            }
            if (c.cond_oper != PKC_OPER_NONE && c.cond_slot < BREAKPOINT_TOTAL &&
                d.sig == node_sig(int(c.cond_slot))) {
                bpnodes[c.cond_slot].enabled = 0;
            }
        } else {
            const memwatch_node& m = mwnodes[c.slot];
            if (m.size > 0 && m.addr == c.addr && uae_u32(m.size) == c.end - c.addr + 1) {
                kept.push_back(std::move(d));
                continue;
            }
            g_ext[c.slot] = WatchExt{};
        }
    }
    bool node_owned[BREAKPOINT_TOTAL] = {}, watch_owned[MEMWATCH_TOTAL] = {};
    for (const Debug& d : kept) {
        if (d.c.kind == PKC_COND_PC) {
            node_owned[d.c.slot] = true;
            if (d.c.cond_oper != PKC_OPER_NONE && d.c.cond_slot < BREAKPOINT_TOTAL) {
                node_owned[d.c.cond_slot] = true;
            }
        } else {
            watch_owned[d.c.slot] = true;
        }
    }
    // A node another listed node chains to is that one's condition, not one of its own.
    bool chain_target[BREAKPOINT_TOTAL] = {};
    for (int i = 0; i < BREAKPOINT_TOTAL; i++) {
        const int chain = bpnodes[i].chain;
        if (bpnodes[i].enabled && !node_owned[i] && chain >= 0 && chain != i &&
            chain < BREAKPOINT_TOTAL && bpnodes[chain].enabled) {
            chain_target[chain] = true;
        }
    }
    const auto foreign_id = [&](uint32_t kind, uint32_t slot, const std::string& sig) {
        for (const Debug& f : foreign) {
            if (f.c.kind == kind && f.c.slot == slot && f.sig == sig) {
                return f.id;
            }
        }
        return g_next_id++;
    };
    for (int i = 0; i < BREAKPOINT_TOTAL; i++) {
        if (!bpnodes[i].enabled || node_owned[i] || chain_target[i]) {
            continue;
        }
        const int chain = bpnodes[i].chain;
        std::string sig = node_sig(i);
        if (chain >= 0 && chain != i && chain < BREAKPOINT_TOTAL && bpnodes[chain].enabled) {
            sig += " / " + node_sig(chain);
        }
        kept.push_back({foreign_id(PKC_COND_PC, uint32_t(i), sig), foreign_node(i), false, sig});
    }
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        if (mwnodes[i].size <= 0 || watch_owned[i] || g_protect_slot[i] || g_smc_slot[i] ||
            g_fault_rule1[i]) {
            continue;
        }
        const std::string sig = watch_sig(i);
        kept.push_back(
            {foreign_id(PKC_COND_MEMORY, uint32_t(i), sig), foreign_watch(i), false, sig});
    }
    std::stable_sort(kept.begin(), kept.end(), [](const Debug& a, const Debug& b) {
        return a.c.kind != b.c.kind ? a.c.kind < b.c.kind : a.c.slot < b.c.slot;
    });
    g_debug = std::move(kept);
    for (Debug& d : g_debug) {
        if (d.api && d.c.kind == PKC_COND_PC) {
            d.c.count = uint64_t(std::max(bpnodes[d.c.slot].cnt - 1, 0));
        }
    }
}

// A free node (from the top down, as the Breakpoints window always took them) or watch slot
// (from the bottom up), or the one asked for if it is free.
uint32_t take_slot(std::vector<bool>& used, uint32_t wanted, bool top_down)
{
    const uint32_t total = uint32_t(used.size());
    if (wanted != PKC_SLOT_ANY) {
        return wanted < total && !used[wanted] ? wanted : PKC_SLOT_ANY;
    }
    for (uint32_t i = 0; i < total; i++) {
        const uint32_t slot = top_down ? total - 1 - i : i;
        if (!used[slot]) {
            return slot;
        }
    }
    return PKC_SLOT_ANY;
}

PkcStatus add_pc(PkcStopCond c, uint32_t* id)
{
    if (c.flags != 0) {
        return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: a PC condition takes no flags");
    }
    if (c.addr == PKC_PC_ANY) {
        return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: a node with no PC is listed only");
    }
    if (c.count > 0x7fffffff) {
        return pkl_fail(PKC_E_ARGUMENT, "stop_add: the hit count is too large");
    }
    const bool has_cond = c.cond_oper != PKC_OPER_NONE;
    int reg = -1;
    MemOperand mem;
    if (has_cond) {
        c.cond_operand[sizeof(c.cond_operand) - 1] = 0;
        mem = parse_mem(c.cond_operand);
        if (mem.is) {
            if (!mem.ok || c.cond_oper > PKC_OPER_NRANGE) {
                return pkl_fail(PKC_E_ARGUMENT, "stop_add: the memory condition does not parse");
            }
            snprintf(c.cond_operand, sizeof(c.cond_operand), "M%08X.%c", mem.addr,
                     mem.size == 1 ? 'B' : mem.size == 2 ? 'W' : 'L');
            const uint32_t width = mem.size == 1 ? 0xffu : mem.size == 2 ? 0xffffu : 0xffffffffu;
            if (c.cond_mask == 0 || c.cond_mask == 0xffffffffu) {
                c.cond_mask = width; // a memory operand with no mask compares its own width
            }
        } else {
            reg = reg_index(c.cond_operand);
            if (reg < 0 || c.cond_oper > PKC_OPER_NRANGE) {
                return pkl_fail(PKC_E_ARGUMENT, "stop_add: the register condition does not parse");
            }
            snprintf(c.cond_operand, sizeof(c.cond_operand), "%s", kRegs[reg]);
        }
    } else {
        c.cond_slot = PKC_SLOT_ANY;
        memset(c.cond_operand, 0, sizeof(c.cond_operand));
    }
    sync();
    std::vector<bool> used(BREAKPOINT_TOTAL, false);
    for (int i = 0; i < BREAKPOINT_TOTAL; i++) {
        used[i] = bpnodes[i].enabled != 0;
    }
    c.slot = take_slot(used, c.slot, true);
    if (c.slot == PKC_SLOT_ANY) {
        return pkl_fail(PKC_E_STATE, "stop_add: no free breakpoint node (WinUAE has 20), or that "
                                     "one is in use");
    }
    if (has_cond) {
        used[c.slot] = true;
        c.cond_slot = take_slot(used, c.cond_slot, true);
        if (c.cond_slot == PKC_SLOT_ANY) {
            return pkl_fail(PKC_E_STATE, "stop_add: no free node for the register condition");
        }
        if (c.cond_mask == 0) {
            c.cond_mask = 0xffffffff;
        }
        breakpoint_node& n = bpnodes[c.cond_slot];
        n.type = reg;
        n.oper = int(c.cond_oper) - 1; // BREAKPOINT_CMP_* in PKC_OPER_* order
        n.opersigned = false;
        n.value1 = c.cond_value;
        n.value2 = c.cond_value2;
        n.mask = c.cond_mask;
        if (mem.is) {
            // WinUAE's nodes compare registers: this one never holds, so the PC node never
            // stops by itself, and gdb_target_check_stop makes the compare.
            n.type = BREAKPOINT_REG_PC;
            n.oper = BREAKPOINT_CMP_RANGE;
            n.value1 = 1;
            n.value2 = 0;
            n.mask = 0xffffffff;
        }
        n.cnt = 0;
        n.chain = -1;
        n.enabled = 1;
    }
    breakpoint_node& head = bpnodes[c.slot];
    head.type = BREAKPOINT_REG_PC;
    head.oper = BREAKPOINT_CMP_EQUAL;
    head.opersigned = false;
    head.value1 = c.addr;
    head.value2 = 0;
    head.mask = 0xffffffff;
    head.cnt = c.count ? int(c.count) + 1 : 0; // passes `count` hits, as PuAE's does
    head.chain = has_cond ? int(c.cond_slot) : -1;
    head.enabled = 1;
    c.size = sizeof(PkcStopCond);
    c.expr = nullptr;
    const std::string sig = has_cond ? node_sig(int(c.cond_slot)) : std::string();
    g_debug.push_back({g_next_id++, c, true, sig, mem.is, mem.addr, mem.size});
    *id = g_debug.back().id;
    return PKC_OK;
}

uint32_t source_mask(const PkcStopCond& c)
{
    if (c.source != 0) {
        return c.source;
    }
    uint32_t mask = 0;
    if (c.access & PKC_ACCESS_CPU) {
        mask |= MW_MASK_CPU_I | MW_MASK_CPU_D_R | MW_MASK_CPU_D_W;
    }
    if (c.access & PKC_ACCESS_BLITTER) {
        mask |= 0x000001f8u;
    }
    if (c.access & PKC_ACCESS_COPPER) {
        mask |= MW_MASK_COPPER;
    }
    if (c.access & PKC_ACCESS_DMA) {
        mask |= 0x7ffffff8u;
    }
    return mask != 0 ? mask : uint32_t(MW_MASK_ALL);
}

PkcStatus add_memory(PkcStopCond c, uint32_t* id)
{
    if (c.flags & ~uint32_t(PKC_COND_LOG | PKC_COND_CHANGED)) {
        return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: a watch takes PKC_COND_LOG and _CHANGED only");
    }
    if (c.end < c.addr) {
        return pkl_fail(PKC_E_ARGUMENT, "stop_add: the range ends before it starts");
    }
    if (c.width != 0 && c.width != 1 && c.width != 2 && c.width != 4) {
        return pkl_fail(PKC_E_ARGUMENT, "stop_add: a width is 1, 2 or 4");
    }
    sync();
    std::vector<bool> used(MEMWATCH_TOTAL, false);
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        used[i] = mwnodes[i].size > 0;
    }
    c.slot = take_slot(used, c.slot, false);
    if (c.slot == PKC_SLOT_ANY) {
        return pkl_fail(PKC_E_STATE, "stop_add: no free watch slot (WinUAE has 20), or that one "
                                     "is in use");
    }
    if (!memwatch_enabled) {
        initialize_memwatch(0);
    }
    const uint32_t length = c.end - c.addr + 1;
    g_ext[c.slot] = WatchExt{};
    memwatch_node& m = mwnodes[c.slot];
    m.addr = c.addr;
    m.size = int(length);
    m.rwi = ((c.access & PKC_ACCESS_READ) ? 1 : 0) | ((c.access & PKC_ACCESS_WRITE) ? 2 : 0) |
            ((c.access & PKC_ACCESS_EXEC) ? 4 : 0);
    if (!m.rwi) {
        m.rwi = 3;
    }
    m.val_enabled = 0;
    m.val = 0;
    m.val_mask = 0xffffffff;
    m.val_size = 0;
    if (c.access & PKC_ACCESS_VALUE) {
        // PuAE takes the value's width from its digits; this is that width.
        const uint32_t bytes =
            c.width != 0 ? c.width : (length == 1 || length == 2 || length == 4 ? length : 4);
        const uint32_t mask = bytes == 4 ? 0xffffffffu : (1u << (bytes * 8)) - 1u;
        m.val_enabled = 1;
        m.val = c.value & mask;
        m.val_size = int(bytes);
    }
    m.access_mask = source_mask(c);
    m.reg = 0xffffffff;
    m.pc = (c.access & PKC_ACCESS_PC) ? c.pc : 0xffffffff;
    m.mustchange = (c.flags & PKC_COND_CHANGED) ? 1 : 0;
    m.modval = 0;
    m.modval_written = 0;
    m.frozen = 0;
    m.nobreak = (c.flags & PKC_COND_LOG) != 0;
    m.reportonly = false;
    m.bus_error = 0;
    m.remote = MW_REMOTE_LOG; // gdb_target_watch_hit sees each access: the log
    memwatch_setup();
    c.size = sizeof(PkcStopCond);
    c.expr = nullptr;
    c.cond_slot = PKC_SLOT_ANY;
    g_debug.push_back({g_next_id++, c, true, {}});
    *id = g_debug.back().id;
    return PKC_OK;
}

uaecptr next_pc(uaecptr pc)
{
    TCHAR buf[256];
    uaecptr next = pc;
    m68k_disasm_2(buf, sizeof(buf) / sizeof(TCHAR), pc, NULL, 0, &next, 1, NULL, NULL,
                  0xffffffff, 0);
    return next;
}

} // namespace

// ---- The remote debugger's seam (gdb_server.h), on the emulator thread -------------------------

bool gdb_server_connected()
{
    return true; // the API is always the debugger's client: debug() never opens its console
}
bool gdb_server_halted()
{
    return false;
}
void gdb_server_poll() {}
void gdb_server_input_frame() {}
// uaelib 86 (KPrintF through the UAE trap): the guest's text joins its serial output, as PuAE's
// 0260 puts it there (hostio.cpp).
extern void peekaboo_serial_out_push(int c);
void gdb_server_guest_output(const char* text, bool)
{
    for (const char* p = text; p && *p; ++p) {
        peekaboo_serial_out_push((unsigned char)*p);
    }
}
void gdb_server_close() {}
void gdb_server_reset() {}
void gdb_server_begin_restore() {}
// After restore_state() and custom_reset(), before custom_prepare() runs the line from them.
void gdb_server_restore_complete(bool restored)
{
    if (restored) {
        pkl_state_restore_extras();
        pkl_blitvis_restored(); // the stamps describe the memory before the load
    }
}
void gdb_server_monitor_complete(bool) {}

bool gdb_target_check_stop(uaecptr pc, char* reason, size_t size)
{
    bool stop = false;
    if (g_pending_pc >= 0) {
        // debug() runs in do_specialties, after an instruction and before the next opcode is
        // taken from the prefetch: the PC written here, with its prefetch, is the next one run.
        pc = uaecptr(g_pending_pc);
        m68k_setpc(pc);
        fill_prefetch();
        g_pending_pc = -1;
        g_pending_pc_done = g_pending_pc_trace;
    }
    // Quiet mode (a replay of history): only the position stops, and nothing is recorded twice.
    const bool q = g_quiet;
    if (g_trace_on && !q) {
        trace_record(pc);
    }
    if (pkl_smc_on() && !q) {
        pkl_smc_exec(pc);
    }
    if (q) {
        g_exception_pending = -1;
    }
    if (g_exception_pending >= 0 && g_exception.id) {
        g_hit.vector = uint32_t(g_exception_pending);
        fire(g_exception, PKC_COND_EXCEPTION);
        stop = true;
    }
    g_exception_pending = -1;
    if (g_beam.id && !q && !peekaboo_debug_beam(0, 0, 0)) {
        g_hit.vpos = pkl_beam_line();
        g_hit.hpos = uint32_t(current_hpos());
        fire(g_beam, PKC_COND_BEAM);
        stop = true;
    }
    if (g_copper.id && !q) {
        uint32_t ip = 0, v = 0, h = 0;
        uint16_t ir0 = 0, ir1 = 0;
        if (pkl_copper_step_take(&ip, &ir0, &ir1, &v, &h)) {
            // Where the copper's instruction ran, not where the CPU stopped (PuAE's 1480).
            g_hit.copper_ip = ip;
            g_hit.copper_ir0 = ir0;
            g_hit.copper_ir1 = ir1;
            g_hit.vpos = v;
            g_hit.hpos = h;
            fire(g_copper, PKC_COND_COPPER);
            stop = true;
        }
    }
    if (g_disk.id && !q && pkl_disk_break_take(g_hit.disk_event, sizeof(g_hit.disk_event))) {
        fire(g_disk, PKC_COND_DISK); // the transfer's record, PuAE's adm_get_disk_break_hit
        stop = true;
    }
    if (g_instructions.id && !q) {
        g_insn_executed++;
        const bool at = pc == g_instructions.c.addr;
        if (at || g_insn_executed >= g_instructions.c.count) {
            g_hit.pc = pc;
            g_hit.addr = g_instructions.c.addr;
            g_hit.value = g_insn_executed;
            fire(g_instructions, PKC_COND_INSTRUCTIONS);
            stop = true;
        }
    }
    if ((g_icount.id || g_until_on) && !regs.stopped) {
        // Before the instruction at the position: debug() checks after one instruction is done
        // and counted, before the next is taken (PuAE's 1530 checks at the same point). A CPU
        // waiting in STOP stays at its position; the handler that ends the wait is the next.
        const uint64_t now = pkl_rev_icount();
        if (g_icount.id && now == g_icount.c.count) {
            g_hit.pc = pc;
            g_hit.value = uint32_t(g_icount.c.count);
            fire(g_icount, PKC_COND_ICOUNT);
            stop = true;
        }
        if (g_until_on && now == g_until_icount) {
            g_until_on = false;
            g_until_hit = true;
            stop = true;
        }
    }
    if (g_bootblock.id && !q && bootblock_entered(pc)) {
        g_hit.entry = pc;
        fire(g_bootblock, PKC_COND_BOOTBLOCK);
        stop = true;
    }
    for (const Debug& d : g_debug) {
        if (d.mem && !q && pc == d.c.addr && bpnodes[d.c.slot].enabled > 0 &&
            bpnodes[d.c.slot].cnt <= 0) {
            const uae_u32 v = d.mem_size == 1   ? get_byte_debug(d.mem_addr)
                              : d.mem_size == 2 ? get_word_debug(d.mem_addr)
                                                : get_long_debug(d.mem_addr);
            if (compare(v, d.c.cond_oper, d.c.cond_value, d.c.cond_value2, d.c.cond_mask)) {
                stop = true;
            }
        }
    }
    if (g_fx && !q && (pc < g_fx_lo || pc >= g_fx_hi)) {
        g_console_stop = true;
        stop = true;
    }
    if (q) {
        // fu waits through a replay.
    } else if (g_fu == 1) {
        const uae_u16 op = get_word_debug(pc);
        if ((op == 0x4e75 || op == 0x4e74 || op == 0x4e77 || op == 0x4e73) &&
            (regs.s ? 1 : 0) == g_fu_s && m68k_areg(regs, 7) >= g_fu_sp) {
            // RTS, RTD: the PC is on top; RTR (CCR) and RTE (SR) push a word first.
            const uaecptr sp = m68k_areg(regs, 7);
            g_fu_ret = munge24(get_long_debug(op == 0x4e75 || op == 0x4e74 ? sp : sp + 2));
            g_fu = 2;
        }
    } else if (g_fu == 2 && pc == g_fu_ret) {
        g_console_stop = true;
        stop = true;
    }
    if (stop && reason && size) {
        snprintf(reason, size, "S05");
    }
    return stop;
}

void gdb_target_stopped(char* reason, size_t)
{
    // Every stop ends a console trace, as debug() ends its own (trace_mode = 0).
    g_fx = false;
    g_fu = 0;
    g_console_stop = false;
    g_have_watch_run = true;
    memset(&g_watch, 0, sizeof(g_watch));
    if (reason && !strncmp(reason, "T05", 3) && strstr(reason, "watch:")) {
        const memwatch_node* w = peekaboo_debug_watch_hit();
        g_watch.watch_valid = 1;
        g_watch.watch_pc = w->pc;
        g_watch.watch_addr = w->addr;
        g_watch.watch_value = w->val;
        g_watch.watch_access = (w->rwi & 2)   ? PKC_ACCESS_WRITE
                               : (w->rwi & 4) ? PKC_ACCESS_EXEC
                                              : PKC_ACCESS_READ;
        g_watch.watch_width = uint32_t(w->size);
        g_watch.watch_reg = w->reg;
        g_watch.watch_source = w->access_mask;
    }
    if (g_have_hit) {
        g_hit.size = sizeof(PkcStopHit);
    }
}

bool gdb_server_stop(const char*)
{
    if (pkl_quit_requested() || pkl_restore_pending()) {
        return false;
    }
    if (g_until_hit && !g_fired) {
        // run(UNTIL_ICOUNT) reached its position: the run's end, not a debugger stop.
        g_until_hit = false;
        pkl_park_stop(PKC_STOP_UNTIL, 0, 0, 0, 0);
        return true;
    }
    g_until_hit = false;
    // INSTRUCTIONS alone is the API's; anything else stopped the core's debugger (PuAE's rule).
    const bool debug_break = (g_fired & ~(1u << PKC_COND_INSTRUCTIONS)) != 0 || g_fired == 0;
    pkl_park_stop(g_fired ? PKC_STOP_CONDITION : PKC_STOP_DEBUGGER, g_condition, g_cond_kind,
                  g_fired, debug_break ? 1 : 0);
    return true;
}

void gdb_target_exception(int nr)
{
    if (g_quiet || pkl_cputest_on()) {
        return; // a replay of history, or the CPU test mode's instruction (cputest.cpp)
    }
    if (g_exception.id && nr >= 0 && nr < 64 && (g_exception.c.vectors >> nr) & 1) {
        // Stop before the handler's first instruction, as WinUAE's own exception break does.
        g_exception_pending = nr;
        debug_remote_interrupt();
    }
}

// PKC_KNOB_PROTECT: the whole table replaced; an empty one disarms it. Each lock is a frozen
// memwatch node over its range for CPU data writes and the copper's: memwatch_func() drops a
// write to a BLOCK range (returns 0) and splices a SET's value into one (val_enabled). The nodes
// are remote, so savestates leave them out, as the host's locks live outside the machine.
// Against PuAE's table: they share WinUAE's 20 watch slots with the watchpoints; where two locks
// overlap the lower slot decides (PuAE: a BLOCK wins); the copper's write to a BLOCK register
// still lands (custom_wput_copper keeps its value), a SET one is forced.
PkcStatus pkl_protect_set(const void* data, size_t len)
{
    if (len % sizeof(PkcProtect) != 0) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set_block: PkcProtect records");
    }
    const size_t n = len / sizeof(PkcProtect);
    std::vector<PkcProtect> table(n);
    if (n) {
        memcpy(table.data(), data, len);
    }
    sync();
    int free_slots = 0;
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        free_slots += (mwnodes[i].size <= 0 || g_protect_slot[i]) ? 1 : 0;
    }
    size_t need = 0;
    for (const PkcProtect& p : table) {
        need += p.length != 0 ? 1 : 0;
    }
    if (need > size_t(free_slots)) {
        return pkl_fail(PKC_E_STATE, "knob_set_block: more locks than free watch slots (WinUAE "
                                     "has 20, shared with the watchpoints)");
    }
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        if (g_protect_slot[i]) {
            mwnodes[i].size = 0;
            mwnodes[i].frozen = 0;
            g_protect_slot[i] = false;
        }
    }
    if (need && !memwatch_enabled) {
        initialize_memwatch(0);
    }
    // BLOCKs first, so that where a BLOCK and a SET overlap the BLOCK has the lower slot.
    int slot = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (const PkcProtect& p : table) {
            if (p.length == 0 || (pass == 0) != (p.mode != PKC_PROTECT_SET)) {
                continue;
            }
            while (mwnodes[slot].size > 0) {
                slot++;
            }
            memwatch_node& m = mwnodes[slot];
            memset(&m, 0, sizeof(m));
            m.addr = p.addr;
            m.size = int(p.length);
            m.rwi = 2;
            m.access_mask = MW_MASK_CPU_D_W | MW_MASK_COPPER;
            m.reg = 0xffffffff;
            m.pc = 0xffffffff;
            m.frozen = 1;
            if (p.mode == PKC_PROTECT_SET) {
                const uint32_t width = p.width == 1 || p.width == 2 || p.width == 4 ? p.width : 4;
                m.val_enabled = 1;
                m.val = width == 4 ? p.value : p.value & ((1u << (width * 8)) - 1u);
                m.val_mask = 0xffffffff;
                m.val_size = int(width);
            }
            m.remote = MW_REMOTE_LOG; // not saved in states (debug.cpp's state save skips them)
            g_protect_slot[slot] = true;
        }
    }
    g_protect_count = uint32_t(n);
    memwatch_setup();
    pkl_memwatch_release();
    return PKC_OK;
}

uint32_t pkl_protect_count(void)
{
    return g_protect_count;
}

// PKC_KNOB_FAULT_BUS: a remote, log-only memwatch node a rule over [start, end), for the CPU's
// accesses its kinds name (1 read, 2 write, 4 fetch: memwatch's own rwi bits).
PkcStatus pkl_fault_bus_nodes(const uint32_t* starts, const uint32_t* ends, const uint32_t* kinds,
                              int count)
{
    sync();
    int free_slots = 0;
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        free_slots += (mwnodes[i].size <= 0 || g_fault_rule1[i]) ? 1 : 0;
    }
    if (count > free_slots) {
        return pkl_fail(PKC_E_STATE, "knob_set_block: more bus fault rules than free watch slots "
                                     "(WinUAE has 20, shared with the watchpoints)");
    }
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        if (g_fault_rule1[i]) {
            mwnodes[i].size = 0;
            g_fault_rule1[i] = 0;
        }
    }
    if (count && !memwatch_enabled) {
        initialize_memwatch(0);
    }
    int slot = 0;
    for (int r = 0; r < count; r++) {
        while (mwnodes[slot].size > 0) {
            slot++;
        }
        memwatch_node& m = mwnodes[slot];
        memset(&m, 0, sizeof(m));
        m.addr = starts[r];
        m.size = int(ends[r] - starts[r]);
        m.rwi = int(kinds[r] & 7);
        m.access_mask = ((kinds[r] & 1) ? MW_MASK_CPU_D_R : 0) |
                        ((kinds[r] & 2) ? MW_MASK_CPU_D_W : 0) | ((kinds[r] & 4) ? MW_MASK_CPU_I : 0);
        m.reg = 0xffffffff;
        m.pc = 0xffffffff;
        m.nobreak = 1;
        m.remote = MW_REMOTE_LOG; // not saved in states
        g_fault_rule1[slot] = r + 1;
    }
    memwatch_setup();
    pkl_memwatch_release();
    return PKC_OK;
}

// PKC_STREAM_SMC: remote, log-only memwatch nodes over each run of RAM banks (chip, slow, fast)
// for the CPU's data writes, the blitter's D channel and disk DMA; gdb_target_watch_hit hands
// their writes to smc.cpp. Off gives the slots back.
PkcStatus pkl_smc_nodes(bool on)
{
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        if (g_smc_slot[i]) {
            mwnodes[i].size = 0;
            g_smc_slot[i] = false;
        }
    }
    if (!on) {
        memwatch_setup();
        pkl_memwatch_release();
        return PKC_OK;
    }
    std::vector<std::pair<uint32_t, uint32_t>> runs; // [start, end)
    const uint32_t banks = currprefs.address_space_24 ? 256u : 65536u;
    for (uint32_t b = 0; b < banks; b++) {
        const addrbank& ab = get_mem_bank(b << 16);
        if (!(ab.flags & ABFLAG_RAM) || (ab.flags & ABFLAG_ROM)) {
            continue;
        }
        if (!runs.empty() && runs.back().second == (b << 16)) {
            runs.back().second = (b + 1) << 16;
        } else {
            runs.push_back({b << 16, (b + 1) << 16});
        }
    }
    int free_slots = 0;
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        free_slots += mwnodes[i].size <= 0 ? 1 : 0;
    }
    if (runs.empty() || runs.size() > size_t(free_slots)) {
        memwatch_setup();
        pkl_memwatch_release();
        return pkl_fail(PKC_E_STATE, "stream_config: the SMC detector needs a free watch slot a "
                                     "run of RAM (WinUAE has 20, shared with the watchpoints)");
    }
    if (!memwatch_enabled) {
        initialize_memwatch(0);
    }
    int slot = 0;
    for (const auto& run : runs) {
        while (mwnodes[slot].size > 0) {
            slot++;
        }
        memwatch_node& m = mwnodes[slot];
        memset(&m, 0, sizeof(m));
        m.addr = run.first;
        m.size = int(run.second - run.first);
        m.rwi = 2;
        m.access_mask = MW_MASK_CPU_D_W | MW_MASK_BLITTER_D_N | MW_MASK_BLITTER_D_L |
                        MW_MASK_BLITTER_D_F | MW_MASK_DISK;
        m.reg = 0xffffffff;
        m.pc = 0xffffffff;
        m.nobreak = 1;
        m.remote = MW_REMOTE_LOG;
        g_smc_slot[slot] = true;
    }
    memwatch_setup();
    return PKC_OK;
}

void pkl_stops_rearm(void)
{
    g_rearm = true;
}

// Quiet mode, on: every breakpoint node off, and every watch node that would stop made log-only
// (memwatch_func then calls gdb_target_watch_hit, which drops it), each put back as it was when
// quiet mode ends. Protection's frozen nodes and the fault rules' keep working: they change what
// the machine does, so a replay needs them as the run it replays had them.
void pkl_stops_quiet(bool on)
{
    if (on == g_quiet) {
        return;
    }
    g_quiet = on;
    for (int i = 0; i < BREAKPOINT_TOTAL; i++) {
        if (on) {
            g_quiet_bp[i] = bpnodes[i].enabled;
            bpnodes[i].enabled = 0;
        } else {
            bpnodes[i].enabled = g_quiet_bp[i];
        }
    }
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        memwatch_node& m = mwnodes[i];
        if (on) {
            g_quiet_watch[i] = m.size > 0 && !m.frozen && !m.nobreak;
            if (g_quiet_watch[i]) {
                g_quiet_nobreak[i] = m.nobreak;
                g_quiet_remote[i] = m.remote;
                m.nobreak = 1;
                m.remote |= MW_REMOTE_LOG;
            }
        } else if (g_quiet_watch[i]) {
            m.nobreak = g_quiet_nobreak[i];
            m.remote = g_quiet_remote[i];
            g_quiet_watch[i] = false;
        }
    }
    g_exception_pending = -1;
}

// The write log's window (rev.cpp): a remote log-only memwatch node over [lo, hi), the writes of
// the CPU, the blitter and disk DMA, as the SMC detector's nodes.
PkcStatus pkl_wlog_node(bool on, uint32_t lo, uint32_t hi)
{
    if (g_wlog_slot >= 0) {
        mwnodes[g_wlog_slot].size = 0;
        g_wlog_slot = -1;
        if (!on) {
            memwatch_setup();
            pkl_memwatch_release();
            return PKC_OK;
        }
    }
    if (!on) {
        return PKC_OK;
    }
    int slot = -1;
    for (int i = MEMWATCH_TOTAL - 1; i >= 0; i--) {
        if (mwnodes[i].size <= 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        memwatch_setup();
        return pkl_fail(PKC_E_STATE, "knob_set_block: the write log needs a free watch slot "
                                     "(WinUAE has 20, shared with the watchpoints)");
    }
    if (!memwatch_enabled) {
        initialize_memwatch(0);
    }
    memwatch_node& m = mwnodes[slot];
    memset(&m, 0, sizeof(m));
    m.addr = lo;
    m.size = int(hi - lo);
    m.rwi = 2;
    m.access_mask = MW_MASK_CPU_D_W | MW_MASK_BLITTER_D_N | MW_MASK_BLITTER_D_L |
                    MW_MASK_BLITTER_D_F | MW_MASK_DISK;
    m.reg = 0xffffffff;
    m.pc = 0xffffffff;
    m.nobreak = 1;
    m.remote = MW_REMOTE_LOG;
    g_wlog_slot = slot;
    memwatch_setup();
    return PKC_OK;
}

// Memwatch off once no watch node is left (the console's, the API's or the layer's own): while
// it is on, every DMA word and copper MOVE calls into it, watched or not.
void pkl_memwatch_release(void)
{
    if (!memwatch_enabled || mmu_enabled) {
        return;
    }
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        if (mwnodes[i].size > 0) {
            return;
        }
    }
    deinitialize_memwatch();
}

void gdb_target_watch_hit(int slot, uaecptr addr, int size, int rwi, uae_u32 source, uae_u32,
                          uae_u32 value, uae_u32 oldval, bool isoldval)
{
    if (slot >= 0 && slot < MEMWATCH_TOTAL && g_ext[slot].flags && !g_quiet) {
        const WatchExt& x = g_ext[slot];
        const bool match = ext_match(x, addr, size, value, oldval, isoldval);
        if (x.stops) {
            // WinUAE reads the node's nobreak right after this call (`if (m->nobreak)
            // continue;`): an access that doesn't match passes the watch by, and the next
            // nodes are still looked at, as PuAE's `continue` does.
            mwnodes[slot].nobreak = match ? 0 : 1;
        }
        if (!match) {
            return;
        }
    }
    if (slot < 0 || slot >= MEMWATCH_TOTAL || !mwnodes[slot].nobreak) {
        return; // a watch that stops: gdb_target_stopped reads it
    }
    if (g_fault_rule1[slot]) {
        pkl_fault_bus_hit(g_fault_rule1[slot] - 1, addr, size, rwi, value); // fault.cpp
        return;
    }
    if (slot == g_wlog_slot) {
        pkl_rev_wlog_note(addr, size, value, source); // the write log records through quiet mode
        return;
    }
    if (g_quiet) {
        return; // the SMC detector and the watch log are silent while history replays
    }
    // F46: the cycle-exact blitter reports each D write twice, from record_dma_blit() and again
    // from blit_chipmem_agnus_wput(), on the same cycle; the first (with the fill and line masks)
    // is the record, as PuAE's 1750 makes it one.
    static evt_t d_cycle = ~evt_t(0);
    static uaecptr d_addr = 0;
    static int d_slot = -1;
    if (source & (MW_MASK_BLITTER_D_N | MW_MASK_BLITTER_D_L | MW_MASK_BLITTER_D_F)) {
        const evt_t now = get_cycles();
        if (now == d_cycle && addr == d_addr && slot == d_slot) {
            return;
        }
        d_cycle = now;
        d_addr = addr;
        d_slot = slot;
    }
    if (g_smc_slot[slot]) {
        pkl_smc_write(addr, size, value, source); // a write onto RAM, for the SMC detector
        return;
    }
    if (g_watch_log.size() >= kWatchLog) {
        g_watch_log.pop_front();
        g_watch_dropped++;
    }
    PkcMemwatchRecord r{};
    r.pc = regs.instruction_pc;
    r.addr = addr;
    r.value = value;
    r.access = source;
    r.frame = g_frames;
    r.vpos = uint16_t(pkl_beam_line());
    r.hpos = uint16_t(current_hpos());
    r.slot = uint8_t(slot);
    r.rwi = uint8_t(rwi);
    r.width = uint8_t(size);
    g_watch_log.push_back(r);
}

// ---- The layer's side ----------------------------------------------------------------------------

uint64_t pkl_stop_cond_mask(void)
{
    return bit(PKC_COND_PC) | bit(PKC_COND_MEMORY) | bit(PKC_COND_INSTRUCTIONS) |
           bit(PKC_COND_BOOTBLOCK) | bit(PKC_COND_EXCEPTION) | bit(PKC_COND_BEAM) |
           bit(PKC_COND_COPPER) | bit(PKC_COND_ICOUNT) | bit(PKC_COND_DISK);
}

PkcStatus pkl_stop_add(const PkcStopCond* cond, uint32_t* id, bool machine)
{
    PkcStopCond c{};
    memcpy(&c, cond, std::min<size_t>(cond->size, sizeof(PkcStopCond)));
    if (cond->size < offsetof(PkcStopCond, slot) + sizeof(uint32_t)) {
        c.slot = PKC_SLOT_ANY; // an ABI 0.5 caller: the core chooses
    }
    if (cond->size < offsetof(PkcStopCond, cond_slot) + sizeof(uint32_t)) {
        c.cond_slot = PKC_SLOT_ANY;
    }
    c.size = sizeof(PkcStopCond);
    const bool has_expr = c.expr != nullptr && c.expr[0] != 0;
    c.expr = nullptr;
    if (c.kind >= 64 || !(pkl_stop_cond_mask() & bit(c.kind))) {
        return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: no stop of this kind");
    }
    if (c.kind == PKC_COND_PC || c.kind == PKC_COND_MEMORY) {
        if (has_expr) {
            return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: no condition expressions");
        }
        if (!machine) {
            return pkl_fail(PKC_E_STATE, "stop_add: no machine");
        }
        return c.kind == PKC_COND_PC ? add_pc(c, id) : add_memory(c, id);
    }
    if (c.flags & ~uint32_t(PKC_COND_ONE_SHOT)) {
        return pkl_fail(PKC_E_UNSUPPORTED, "stop_add: unsupported flags");
    }
    const bool one_shot = c.kind != PKC_COND_EXCEPTION && c.kind != PKC_COND_DISK;
    if (((c.flags & PKC_COND_ONE_SHOT) != 0) != one_shot) {
        return pkl_fail(PKC_E_UNSUPPORTED, one_shot ? "stop_add: a stop of this kind is one-shot"
                                                    : "stop_add: a stop of this kind stays armed");
    }
    Own* own = c.kind == PKC_COND_INSTRUCTIONS ? &g_instructions
               : c.kind == PKC_COND_BOOTBLOCK  ? &g_bootblock
               : c.kind == PKC_COND_EXCEPTION  ? &g_exception
               : c.kind == PKC_COND_COPPER     ? &g_copper
               : c.kind == PKC_COND_ICOUNT     ? &g_icount
               : c.kind == PKC_COND_DISK       ? &g_disk
                                               : &g_beam;
    if (own->id) {
        return pkl_fail(PKC_E_STATE, "stop_add: one condition of each kind");
    }
    switch (c.kind) {
    case PKC_COND_INSTRUCTIONS:
        if (c.count == 0 || c.count > UINT32_MAX) {
            return pkl_fail(PKC_E_ARGUMENT, "stop_add: an instruction budget is 1 to 2^32-1");
        }
        g_insn_executed = 0;
        break;
    case PKC_COND_BOOTBLOCK:
        g_prev_pc = 0xffffffff;
        break;
    case PKC_COND_EXCEPTION:
        if (c.vectors == 0) {
            return pkl_fail(PKC_E_ARGUMENT, "stop_add: no vectors");
        }
        g_exception_pending = -1;
        break;
    case PKC_COND_COPPER:
        if (!machine) {
            return pkl_fail(PKC_E_STATE, "stop_add: no machine");
        }
        pkl_copper_step_arm(true); // the next instruction the copper completes
        break;
    case PKC_COND_DISK:
        // PuAE's: event the access (0 any, 1 read, 2 write), vpos the cylinder, hpos the side,
        // value the sector (each 0xFFFFFFFF any), addr..end the DMA window (end 0 any).
        if (int32_t(c.event) < 0) {
            return pkl_fail(PKC_E_ARGUMENT, "stop_add: no disk access");
        }
        pkl_disk_break_arm(int32_t(c.event), int32_t(c.vpos), int32_t(c.hpos), int32_t(c.value),
                           c.addr, c.end);
        break;
    case PKC_COND_ICOUNT:
        // A position already passed stays armed, as PuAE's; the host disarms it as it fires.
        if (machine && !pkl_rev_supported()) {
            return pkl_fail(PKC_E_UNSUPPORTED, pkl_rev_refusal("stop_add").c_str());
        }
        break;
    default: // PKC_COND_BEAM
        if (int32_t(c.vpos) < 0) {
            return pkl_fail(PKC_E_ARGUMENT, "stop_add: no line");
        }
        if (!machine) {
            return pkl_fail(PKC_E_STATE, "stop_add: no machine");
        }
        // WinUAE breaks at (line, 0) as its line starts (debug_hsync): PuAE's (line, 0) too.
        peekaboo_debug_beam(1, int(c.vpos), int(c.hpos));
        break;
    }
    own->id = g_next_id++;
    own->c = c;
    *id = own->id;
    g_rearm = true;
    return PKC_OK;
}

PkcStatus pkl_stop_remove(uint32_t id, bool machine)
{
    for (Own* own :
         {&g_instructions, &g_bootblock, &g_exception, &g_beam, &g_copper, &g_icount, &g_disk}) {
        if (own->id == id && id) {
            if (own == &g_beam && machine) {
                peekaboo_debug_beam(1, -1, -1);
            }
            if (own == &g_copper) {
                pkl_copper_step_arm(false);
            }
            if (own == &g_disk) {
                pkl_disk_break_arm(-1, -1, -1, -1, 0, 0);
            }
            own->id = 0;
            return PKC_OK;
        }
    }
    if (machine) {
        sync();
    }
    const auto it = std::find_if(g_debug.begin(), g_debug.end(),
                                 [id](const Debug& d) { return d.id == id; });
    if (it == g_debug.end()) {
        return pkl_fail(PKC_E_NOT_FOUND, "stop_remove: no such condition");
    }
    const PkcStopCond c = it->c;
    const bool api = it->api;
    const std::string sig = it->sig;
    g_debug.erase(it);
    if (c.kind == PKC_COND_MEMORY) {
        g_ext[c.slot] = WatchExt{};
        mwnodes[c.slot].size = 0;
        memwatch_setup();
        pkl_memwatch_release();
        return PKC_OK;
    }
    bpnodes[c.slot].enabled = 0;
    if (c.cond_oper != PKC_OPER_NONE && c.cond_slot < BREAKPOINT_TOTAL && c.cond_slot != c.slot &&
        (!api || sig == node_sig(int(c.cond_slot)))) {
        bpnodes[c.cond_slot].enabled = 0;
    }
    return PKC_OK;
}

PkcStatus pkl_stop_list(uint32_t* ids, PkcStopCond* conds, size_t cap, size_t* count, bool machine)
{
    if (machine) {
        sync();
    }
    std::vector<std::pair<uint32_t, PkcStopCond>> all;
    for (Own* own :
         {&g_instructions, &g_bootblock, &g_exception, &g_beam, &g_copper, &g_icount, &g_disk}) {
        if (own->id) {
            PkcStopCond c = own->c;
            if (own == &g_instructions) {
                c.count = g_insn_executed < c.count ? c.count - g_insn_executed : 0;
            }
            all.push_back({own->id, c});
        }
    }
    std::sort(all.begin(), all.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const Debug& d : g_debug) {
        all.push_back({d.id, d.c});
    }
    *count = all.size();
    for (size_t i = 0; i < std::min(cap, all.size()); i++) {
        if (ids) {
            ids[i] = all[i].first;
        }
        if (conds) {
            conds[i] = all[i].second;
        }
    }
    return PKC_OK;
}

// run(), before the machine is handed over: this run's stop record starts empty, and the
// debugger checks each instruction while anything needs it (re-armed after the park returns).
void pkl_stops_before_run(void)
{
    pkl_copper_release(); // a copper step's hold lasts until the next run
    g_fired = 0;
    g_condition = 0;
    g_cond_kind = 0;
    g_rearm = true;
}

// The emulator thread, as a park returns and at each frame end.
void pkl_stops_resumed(void)
{
    if (g_rearm) {
        g_rearm = false;
        peekaboo_debug_resume(need_check() ? 1 : 0);
    }
}

void pkl_stops_until_icount(bool on, uint64_t icount)
{
    g_until_on = on;
    g_until_hit = false;
    g_until_icount = icount;
    g_rearm = true;
}

static void run_deferred(void);

// A frame end parks a cycle-exact CPU mid-instruction (custom.cpp's vsync, inside the cycles of
// an instruction): the rest of it would move a PC written now on from there, and refill the
// prefetch from the old instruction stream. WinUAE's own debugger writes the PC only inside
// debug(), at a boundary; PuAE's frame ends are at one. So it is written now, for the snapshots,
// and again at the next boundary, through debug()'s check of each instruction (F40).
void pkl_stops_pending_pc(uint32_t pc)
{
    if (g_pending_pc < 0) {
        g_pending_pc_trace = peekaboo_debug_trace_mode() == 0;
    }
    g_pending_pc = pc;
    g_rearm = true;
}

void pkl_stops_frame_end(void)
{
    if (g_pending_pc_done) {
        // The check the PC needed is over: off again, unless something else needs it.
        g_pending_pc_done = false;
        if (!need_check()) {
            peekaboo_debug_cancel_trace();
            g_rearm = true;
        }
    }
    g_frames++;
    g_trace_frame_begin = g_trace_frame_end;
    g_trace_frame_end = g_trace_pos;
    run_deferred();
    pkl_stops_resumed();
}

bool pkl_stop_hit(void* rec, size_t cap, size_t* needed, PkcStatus* status)
{
    if (needed) {
        *needed = sizeof(PkcStopHit);
    }
    if (!g_have_hit && !g_have_watch_run) {
        *status = pkl_fail(PKC_E_NOT_FOUND, "get_snapshot: no condition or debugger stop yet");
        return true;
    }
    if (!rec || cap < sizeof(PkcStopHit)) {
        *status = pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
        return true;
    }
    PkcStopHit out = g_hit;
    out.size = sizeof(PkcStopHit);
    out.watch_valid = g_watch.watch_valid;
    out.watch_pc = g_watch.watch_pc;
    out.watch_addr = g_watch.watch_addr;
    out.watch_value = g_watch.watch_value;
    out.watch_access = g_watch.watch_access;
    out.watch_width = g_watch.watch_width;
    out.watch_reg = g_watch.watch_reg;
    out.watch_source = g_watch.watch_source;
    memcpy(rec, &out, sizeof(out));
    *status = PKC_OK;
    return true;
}

// PuAE's 1450: a trace the host set (t, z, fi, f <lo> <hi>, fx, fu) and no longer wants.
// Breakpoints and the API's conditions stay.
void pkl_cancel_trace(void)
{
    peekaboo_debug_cancel_trace();
    g_fx = false;
    g_fu = 0;
    g_rearm = true;
}

// F36: console commands that arm a trace, made before the first run built the machine (PuAE's
// exists from load: run_until's `f <pc> <pc+1>` at boot). WinUAE's console takes them at the
// first frame end, as the API's own kinds are armed then.
static std::vector<std::string> g_deferred;

static bool arms_a_trace(const char* c)
{
    return c[0] == 't' || c[0] == 'z' ||
           (c[0] == 'f' && (c[1] == ' ' || c[1] == 'i' || c[1] == 'x' || c[1] == 'u'));
}

// The console, with PuAE's fx and fu (1540, 1550), which WinUAE 6.1 lacks: true when the
// command was one of them (`out` its answer), or one held for the machine (F36). Every other
// command first gets the address of the instruction after the PC, which the console's z steps to
// (the console's own register dump would set it, and its loop never runs here).

bool pkl_console_command(const char* command, std::string& out, bool machine)
{
    while (*command == ' ') {
        command++;
    }
    if (!machine) {
        if (!arms_a_trace(command)) {
            return false;
        }
        if (!(command[0] == 'f' && (command[1] == 'x' || command[1] == 'u'))) {
            g_deferred.push_back(command);
            out.clear();
            return true;
        }
    }
    if (command[0] == 'f' && (command[1] == 'x' || command[1] == 'u') &&
        (command[2] == ' ' || command[2] == 0)) {
        char* p = nullptr;
        const unsigned long a = strtoul(command + 2, &p, 16);
        const char* q = p;
        while (*q == ' ') {
            q++;
        }
        if (p == command + 2 || !*q) {
            out = command[1] == 'x' ? "fx <start> <end>: run until the PC leaves [start, end)\n"
                                    : "fu <sp> <s>: run until a return pops the frame at sp\n";
            return true;
        }
        const unsigned long b = strtoul(q, nullptr, 16);
        if (command[1] == 'x') {
            g_fx = true;
            g_fx_lo = uaecptr(a);
            g_fx_hi = uaecptr(b);
        } else {
            g_fu = 1;
            g_fu_sp = uaecptr(a);
            g_fu_s = b ? 1 : 0;
        }
        g_rearm = true;
        out.clear();
        return true;
    }
    peekaboo_debug_set_nextpc(next_pc(m68k_getpc()));
    g_rearm = true; // a console trace (t, z, fi, f <lo> <hi>) runs from the next run
    return false;
}

static void run_deferred(void)
{
    if (g_deferred.empty()) {
        return;
    }
    for (const std::string& c : g_deferred) {
        char sink[512];
        size_t n = 0;
        if (c[0] == 'z') {
            peekaboo_debug_set_nextpc(next_pc(m68k_getpc()));
        }
        pkl_debug_command(c.c_str(), sink, sizeof(sink), &n);
    }
    g_deferred.clear();
    g_rearm = true;
}

// ---- Streams -----------------------------------------------------------------------------------

PkcStatus pkl_trace_enable(bool on)
{
    g_trace_on = on;
    g_rearm = true;
    return PKC_OK;
}

void pkl_trace_clear(void)
{
    g_trace_pos = g_trace_frame_begin = g_trace_frame_end = 0;
}

// PuAE's 0510: index 0 the ring (the newest 50000), 1 the last whole frame. The cursor counts
// the records already read of that snapshot.
PkcStatus pkl_trace_read(uint32_t index, uint64_t* cursor, void* records, size_t cap,
                         PkcStreamInfo* info)
{
    uint64_t begin, end;
    if (index == 0) {
        end = g_trace_pos;
        begin = end > kTraceRing ? end - kTraceRing : 0;
    } else {
        begin = g_trace_frame_begin;
        end = g_trace_frame_end;
        if (end - begin > kTraceRing) {
            begin = end - kTraceRing;
        }
    }
    const bool overflow = index == 0 ? g_trace_pos > kTraceRing
                                     : g_trace_frame_end - g_trace_frame_begin > kTraceRing;
    const uint64_t total = end - begin;
    const uint64_t skip = std::min<uint64_t>(*cursor, total);
    const uint64_t n = std::min<uint64_t>(total - skip, cap);
    auto* out = static_cast<PkcCpuTraceRecord*>(records);
    for (uint64_t i = 0; i < n; i++) {
        out[i] = g_trace[size_t((begin + skip + i) % kTraceRing)];
    }
    *cursor = skip + n;
    if (info) {
        info->record_size = sizeof(PkcCpuTraceRecord);
        info->count = uint32_t(n);
        info->flags = overflow ? PKC_STREAM_OVERFLOW : 0u;
        info->first = 0;
        info->next = *cursor;
        info->lost = 0;
        info->generation = 0;
        info->extra = 0;
    }
    return PKC_OK;
}

// Drained: each record comes once.
PkcStatus pkl_watch_log_read(uint64_t* cursor, void* records, size_t cap, PkcStreamInfo* info)
{
    const size_t n = std::min(cap, g_watch_log.size());
    auto* out = static_cast<PkcMemwatchRecord*>(records);
    for (size_t i = 0; i < n; i++) {
        out[i] = g_watch_log.front();
        g_watch_log.pop_front();
    }
    const uint64_t first = g_watch_next;
    g_watch_next += n;
    *cursor = g_watch_next;
    if (info) {
        info->record_size = sizeof(PkcMemwatchRecord);
        info->count = uint32_t(n);
        info->flags = g_watch_dropped ? PKC_STREAM_OVERFLOW : 0u;
        info->first = first;
        info->next = g_watch_next;
        info->lost = g_watch_dropped;
        info->generation = 0;
        info->extra = g_frames;
    }
    g_watch_dropped = 0;
    return PKC_OK;
}

void pkl_watch_log_clear(void)
{
    g_watch_log.clear();
    g_watch_dropped = 0;
}

// A new machine: nothing of the old one's stops is left.
PkcStatus pkl_watch_ext_set(uint32_t slot, const PkcWatchExt& in)
{
    if (slot >= MEMWATCH_TOTAL) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set_block: no such watch slot");
    }
    if ((in.flags & PKC_WATCH_WIDTH) && in.width != 1 && in.width != 2 && in.width != 4) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set_block: a width is 1, 2 or 4");
    }
    if (in.flags & ~uint32_t(PKC_WATCH_VALUE | PKC_WATCH_OLD | PKC_WATCH_WIDTH |
                             PKC_WATCH_ADDR_MASK)) {
        return pkl_fail(PKC_E_UNSUPPORTED, "knob_set_block: an unknown PKC_WATCH_ flag");
    }
    sync();
    // The watch a stop_add made in that slot: its node calls the hook (MW_REMOTE_LOG), and its
    // flags say whether it stops. A console-made watch has no remote flag, so nothing here
    // could judge it.
    const auto it = std::find_if(g_debug.begin(), g_debug.end(), [slot](const Debug& d) {
        return d.api && d.c.kind == PKC_COND_MEMORY && d.c.slot == slot;
    });
    if (it == g_debug.end()) {
        return pkl_fail(PKC_E_ARGUMENT, "knob_set_block: no watch made by stop_add in that slot");
    }
    WatchExt& x = g_ext[slot];
    x.flags = in.flags;
    x.value = in.value;
    x.old_value = in.old_value;
    x.value_mask = in.value_mask;
    x.addr_mask = in.addr_mask;
    x.addr_compare = in.addr_compare;
    x.width = int(in.width);
    x.stops = !(it->c.flags & PKC_COND_LOG);
    if (x.stops && !g_quiet) {
        mwnodes[slot].nobreak = 0; // the watch stops until an access says otherwise
    }
    return PKC_OK;
}

void pkl_stops_forget(void)
{
    g_pending_pc = -1;
    g_pending_pc_done = false;
    g_debug.clear();
    g_deferred.clear();
    for (Own* own :
         {&g_instructions, &g_bootblock, &g_exception, &g_beam, &g_copper, &g_icount, &g_disk}) {
        own->id = 0;
    }
    pkl_disk_break_arm(-1, -1, -1, -1, 0, 0);
    g_until_on = g_until_hit = false;
    // A new machine's nodes are its own: quiet mode and the write log's node go with the old.
    g_quiet = false;
    for (int i = 0; i < MEMWATCH_TOTAL; i++) {
        g_quiet_watch[i] = false;
    }
    g_wlog_slot = -1;
    for (WatchExt& x : g_ext) {
        x = WatchExt{};
    }
    pkl_rev_forget();
    pkl_copper_step_arm(false);
    pkl_copper_release();
    g_fx = false;
    g_fu = 0;
    g_have_hit = g_have_watch_run = false;
    memset(&g_hit, 0, sizeof(g_hit));
    memset(&g_watch, 0, sizeof(g_watch));
    pkl_trace_clear();
    pkl_watch_log_clear();
}
