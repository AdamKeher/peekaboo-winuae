/*
 * debugger.cpp - phase 2 group 1: the machine as a debugger sees it.
 *
 * get_snapshot's CPU, CPU_EXT, CIA, CUSTOM, BEAM and MACHINE records; read_memory and
 * write_memory on the custom and CIA spaces; set_register, disassemble, assemble and WinUAE's
 * console (debug_command). Each record is PuAE's adm_* export's, field for field, read from
 * WinUAE's own state: the CIAs and the custom registers' peek through accessor blocks at the end
 * of cia.cpp and custom.cpp (their state is file-static), a 68030's PMOVE shadows through one at
 * the end of newcpu.cpp.
 *
 * Threads: the host calls all of these while it owns the machine (between runs).
 */
#include "sysconfig.h"
#include "sysdeps.h"

#include "options.h"
#include "memory.h"
#include "custom.h"
#include "events.h"
#include "newcpu.h"
#include "cpummu030.h"
#include "fpp.h"
#include "debug.h"
#include "disasm.h"

#include "peekaboo_core.h"

#include "layer.h"

#include <cstdio>
#include <cstring>
#include <string>

// The accessor blocks (custom.cpp, cia.cpp, newcpu.cpp).
int peekaboo_custom_peek(uae_u32 offset, uae_u16* out);
void peekaboo_cia_peek(int num, uae_u8* r);
void peekaboo_cpu_fake030(uae_u64* crp, uae_u64* srp, uae_u32* tc, uae_u32* tt0, uae_u32* tt1,
                          uae_u16* mmusr);

namespace {

template <typename T>
PkcStatus put(const T& value, void* rec, size_t cap, size_t* needed)
{
    if (needed) {
        *needed = sizeof(T);
    }
    if (!rec || cap < sizeof(T)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, &value, sizeof(T));
    return PKC_OK;
}

PkcStatus cpu_state(void* rec, size_t cap, size_t* needed)
{
    PkcCpuState cpu{};
    cpu.size = sizeof(cpu);
    MakeSR();
    for (int i = 0; i < 8; i++) {
        cpu.d[i] = m68k_dreg(regs, i);
        cpu.a[i] = m68k_areg(regs, i);
    }
    cpu.pc = m68k_getpc();
    cpu.sr = regs.sr;
    return put(cpu, rec, cap, needed);
}

// PuAE's adm_get_cpu_ext_state (patch 1380), from the same fields.
PkcStatus cpu_ext_state(void* rec, size_t cap, size_t* needed)
{
    PkcCpuExtState out{};
    out.size = sizeof(out);
    out.cpu_model = currprefs.cpu_model;
    out.fpu_model = currprefs.fpu_model;
    out.mmu_model = currprefs.mmu_model;
    out.mmu_ec = currprefs.mmu_ec ? 1 : 0;
    MakeSR();
    out.s = regs.s ? 1 : 0;
    out.m = regs.m ? 1 : 0;
    out.intmask = regs.intmask;
    out.stopped = regs.stopped ? 1 : 0;
    // A7 is whichever stack is active; the others sit in their shadows.
    const uae_u32 a7 = m68k_areg(regs, 7);
    out.usp = regs.s ? regs.usp : a7;
    out.isp = (regs.s && !regs.m) ? a7 : regs.isp;
    out.msp = (regs.s && regs.m) ? a7 : regs.msp;
    for (int i = 0; i < 18 && m2cregs[i].regno >= 0; i++) {
        const int regno = m2cregs[i].regno;
        uae_u32 v = 0;
        if (regno == 0x800) {
            v = out.usp;
        } else if (regno == 0x803) {
            v = out.msp;
        } else if (regno == 0x804) {
            v = out.isp;
        } else if (currprefs.cpu_model > 68000 && !movec_illg(regno)) {
            v = val_move2c(regno);
        }
        out.movec[i] = v;
        if (currprefs.cpu_model > 68000 && !movec_illg(regno)) {
            out.movec_valid |= 1u << i;
        }
    }
#ifdef FPUEMU
    if (currprefs.fpu_model && fpp_from_exten_fmovem && fpp_print) {
        out.fpu_present = 1;
        for (int i = 0; i < 8; i++) {
            fpp_from_exten_fmovem(&regs.fp[i], &out.fp_ext[i][0], &out.fp_ext[i][1],
                                  &out.fp_ext[i][2]);
            strncpy(out.fp_text[i], fpp_print(&regs.fp[i], 0), sizeof(out.fp_text[i]) - 1);
        }
        out.fpcr = regs.fpcr;
        out.fpsr = fpp_get_fpsr();
        out.fpiar = regs.fpiar;
    }
#endif
    if (currprefs.cpu_model == 68030) {
        const bool real = currprefs.mmu_model == 68030;
        uae_u64 crp = crp_030, srp = srp_030;
        uae_u32 tc = tc_030, tt0 = tt0_030, tt1 = tt1_030;
        uae_u16 mmusr = mmusr_030;
        if (!real) {
            peekaboo_cpu_fake030(&crp, &srp, &tc, &tt0, &tt1, &mmusr);
        }
        out.mmu030_present = 1;
        out.crp_hi = uae_u32(crp >> 32);
        out.crp_lo = uae_u32(crp);
        out.srp_hi = uae_u32(srp >> 32);
        out.srp_lo = uae_u32(srp);
        out.tc030 = tc;
        out.tt0030 = tt0;
        out.tt1030 = tt1;
        out.mmusr030 = mmusr;
    }
    return put(out, rec, cap, needed);
}

PkcStatus cia_state(uint32_t index, void* rec, size_t cap, size_t* needed)
{
    if (index > 1) {
        return pkl_fail(PKC_E_ARGUMENT, "get_snapshot: CIA 0 (A) or 1 (B)");
    }
    uae_u8 r[16];
    peekaboo_cia_peek(int(index), r);
    PkcCiaState cia{};
    cia.size = sizeof(cia);
    memcpy(&cia.pra, r, 16); // pra .. crb: sixteen bytes, in the accessor's order
    return put(cia, rec, cap, needed);
}

// The registers as last written: WinUAE's own write shadow. custom_reset clears it in a restore;
// state.cpp's header carries it and puts it back (phase 4, E6).
PkcStatus custom_shadow(void* rec, size_t cap, size_t* needed)
{
    uint16_t regs16[256];
    for (int i = 0; i < 256; i++) {
        regs16[i] = custom_storage[i].value;
    }
    if (needed) {
        *needed = sizeof(regs16);
    }
    if (!rec || cap < sizeof(regs16)) {
        return pkl_fail(PKC_E_BUFFER, "get_snapshot: buffer too small");
    }
    memcpy(rec, regs16, sizeof(regs16));
    return PKC_OK;
}

PkcStatus beam(void* rec, size_t cap, size_t* needed)
{
    PkcBeam out{};
    out.size = sizeof(out);
    out.cycle = uint32_t(get_cycles() / CYCLE_UNIT); // PuAE's adm_get_beampos: 32 bits of colour clocks
    out.vpos = pkl_beam_line();
    out.hpos = current_hpos();
    return put(out, rec, cap, needed);
}

PkcStatus machine(void* rec, size_t cap, size_t* needed)
{
    PkcMachine out{};
    out.size = sizeof(out);
    out.chipset_mask = currprefs.chipset_mask;
    out.compatible = currprefs.cs_compatible;
    out.agnus_model = currprefs.cs_agnusmodel;
    out.agnus_size = currprefs.cs_agnussize;
    out.denise_model = currprefs.cs_denisemodel;
    out.cpu_model = currprefs.cpu_model;
    out.fpu_model = currprefs.fpu_model;
    out.mmu_model = currprefs.mmu_model;
    out.mmu_ec = currprefs.mmu_ec ? 1 : 0;
    out.address_space_24 = currprefs.address_space_24 ? 1 : 0;
    return put(out, rec, cap, needed);
}

uaecptr cia_address(uint32_t chip, uint32_t reg)
{
    return chip ? 0xBFD000u + (reg << 8) : 0xBFE001u + (reg << 8);
}

} // namespace

bool pkl_debug_snapshot(uint32_t kind, uint32_t index, void* rec, size_t cap, size_t* needed,
                        PkcStatus* status)
{
    if (index != 0 && kind != PKC_SNAP_CIA &&
        (kind == PKC_SNAP_CPU || kind == PKC_SNAP_CPU_EXT || kind == PKC_SNAP_CUSTOM ||
         kind == PKC_SNAP_BEAM || kind == PKC_SNAP_MACHINE)) {
        *status = pkl_fail(PKC_E_ARGUMENT, "get_snapshot: no such index");
        return true;
    }
    switch (kind) {
    case PKC_SNAP_CPU:
        *status = cpu_state(rec, cap, needed);
        return true;
    case PKC_SNAP_CPU_EXT:
        *status = cpu_ext_state(rec, cap, needed);
        return true;
    case PKC_SNAP_CIA:
        *status = cia_state(index, rec, cap, needed);
        return true;
    case PKC_SNAP_CUSTOM:
        *status = custom_shadow(rec, cap, needed);
        return true;
    case PKC_SNAP_BEAM:
        *status = beam(rec, cap, needed);
        return true;
    case PKC_SNAP_MACHINE:
        *status = machine(rec, cap, needed);
        return true;
    default:
        return false;
    }
}

// Custom: whole words in 0x000-0x1FE; PKC_MEM_PEEK the registers only hardware writes (the
// accessor), otherwise as the CPU reads them, through custom_bank. CIA: PuAE reads them through
// PKC_SNAP_CIA only, and so does this core (a CPU read clears ICR and latches TOD).
PkcStatus pkl_debug_read(uint32_t space, uint32_t addr, void* buf, size_t len, uint32_t flags)
{
    if (space != PKC_SPACE_CUSTOM) {
        return pkl_fail(PKC_E_UNSUPPORTED, "read_memory: the CIAs are read through PKC_SNAP_CIA");
    }
    if ((addr & 1) || (len & 1) || addr > 0x200 || len > 0x200 - addr) {
        return pkl_fail(PKC_E_ARGUMENT, "read_memory: custom reads are whole words in 0x000-0x1FE");
    }
    uint8_t* out = static_cast<uint8_t*>(buf);
    for (size_t i = 0; i < len; i += 2) {
        uae_u16 v = 0;
        if (flags & PKC_MEM_PEEK) {
            if (!peekaboo_custom_peek(uae_u32(addr + i), &v)) {
                return pkl_fail(PKC_E_NOT_FOUND, "read_memory: a register with no peek");
            }
        } else {
            pkl_chipcheck_host(true); // not the program's: no chipset check
            v = uae_u16(custom_bank.wget(0xDFF000u + uae_u32(addr + i)));
            pkl_chipcheck_host(false);
        }
        out[i] = uint8_t(v >> 8);
        out[i + 1] = uint8_t(v);
    }
    return PKC_OK;
}

// Written as the CPU writes them: the custom registers whole words through custom_bank, the CIAs
// a byte a register through cia_bank.
//
// F72: on a cycle-exact machine the CPU's write to a Denise register (a colour, BPLCONx, the
// window, a sprite) goes into the current cycle's slot of Denise's ring. Stopped at a frame
// end the cycle doesn't move, so each host write replaced the one before in that slot and only
// the last reached Denise: Agnus's copies changed, the picture kept the others' old values. A
// host write there takes WinUAE's fast CPU path instead (custom_fastmode > 0: Denise's queue,
// every write kept, applied as Denise starts the next line). Parked in the debugger the CPU
// is between two of its own accesses, and the write goes where the CPU's would.
PkcStatus pkl_debug_write(uint32_t space, uint32_t addr, const void* buf, size_t len)
{
    const uint8_t* in = static_cast<const uint8_t*>(buf);
    if (space == PKC_SPACE_CUSTOM) {
        if ((addr & 1) || (len & 1) || addr > 0x200 || len > 0x200 - addr) {
            return pkl_fail(PKC_E_ARGUMENT,
                            "write_memory: custom writes are whole words in 0x000-0x1FE");
        }
        const int fastmode = custom_fastmode;
        if (!pkl_parked_in_debugger()) {
            custom_fastmode = 1;
        }
        pkl_chipcheck_host(true);
        for (size_t i = 0; i < len; i += 2) {
            custom_bank.wput(0xDFF000u + uae_u32(addr + i), uae_u32(in[i]) << 8 | in[i + 1]);
        }
        pkl_chipcheck_host(false);
        custom_fastmode = fastmode;
        return PKC_OK;
    }
    if (space == PKC_SPACE_CIA) {
        for (size_t i = 0; i < len; i++) {
            const uint32_t at = uint32_t(addr + i);
            if ((at & 0xFFu) > 0x0F || at > 0x10F) {
                return pkl_fail(PKC_E_ARGUMENT, "write_memory: no such CIA register");
            }
        }
        for (size_t i = 0; i < len; i++) {
            const uint32_t at = uint32_t(addr + i);
            pkl_chipcheck_host(true);
            cia_bank.bput(cia_address(at >> 8, at & 0x0F), in[i]);
            pkl_chipcheck_host(false);
        }
        return PKC_OK;
    }
    return pkl_fail(PKC_E_UNSUPPORTED, "write_memory: no such space");
}

int peekaboo_cpu_between = 0;

// A PC the host wrote (set_register, a console command) while the machine stood still. Parked in
// WinUAE's debugger, the CPU is at a boundary and takes it as it is. Parked at a frame end:
// - between two instructions with no boundary check before the next (peekaboo_cpu_between: the
//   68040 loops, F56), the next instruction is the new PC's, and it is written no more: the
//   boundary's write would send the CPU back once that instruction had run;
// - otherwise mid-instruction, or before the check: written again at the next boundary (F40).
static void pkl_pc_written(uint32_t pc)
{
    if (pkl_parked_in_debugger()) {
        return;
    }
    if (peekaboo_cpu_between) {
        regs.instruction_pc = pc;
        return;
    }
    pkl_stops_pending_pc(pc);
}

PkcStatus pkl_set_register(uint32_t kind, uint32_t reg, uint32_t value)
{
    if (kind == PKC_REG_CUSTOM) {
        if ((reg & 1) || reg > 0x1FE) {
            return pkl_fail(PKC_E_ARGUMENT, "set_register: a custom register is 0x000-0x1FE");
        }
        pkl_chipcheck_host(true);
        custom_bank.wput(0xDFF000u + reg, value & 0xFFFF);
        pkl_chipcheck_host(false);
        return PKC_OK;
    }
    if (kind != PKC_REG_CPU) {
        return pkl_fail(PKC_E_ARGUMENT, "set_register: PKC_REG_CPU or PKC_REG_CUSTOM");
    }
    MakeSR();
    if (reg < 16) {
        regs.regs[reg] = value;
        return PKC_OK;
    }
    switch (reg) {
    case PKC_CPU_PC:
        m68k_setpc(value);
        fill_prefetch();
        pkl_pc_written(value);
        return PKC_OK;
    case PKC_CPU_SR:
        regs.sr = uae_u16(value);
        MakeFromSR();
        return PKC_OK;
    // A stack register that is A7 now is written there; the others in their shadows.
    case PKC_CPU_USP:
        (regs.s ? regs.usp : m68k_areg(regs, 7)) = value;
        return PKC_OK;
    case PKC_CPU_ISP:
        ((regs.s && !regs.m) ? m68k_areg(regs, 7) : regs.isp) = value;
        return PKC_OK;
    case PKC_CPU_MSP:
        ((regs.s && regs.m) ? m68k_areg(regs, 7) : regs.msp) = value;
        return PKC_OK;
    default:
        return pkl_fail(PKC_E_ARGUMENT, "set_register: no such CPU register");
    }
}

// WinUAE's own disassembler (the console's `d`), a line at a time, its text without the address,
// the words, the effective addresses and the condition: upper case, as PuAE's (the host's
// mnemonic tests are). A line that does not decode can't happen (an unknown word is ILLEGAL).
PkcStatus pkl_disassemble(uint32_t addr, uint32_t count, PkcDisasmLine* lines, uint32_t* written)
{
    const int saved = disasm_flags;
    disasm_flags &= ~(DISASM_FLAG_LC_MNEMO | DISASM_FLAG_LC_REG | DISASM_FLAG_LC_SIZE |
                      DISASM_FLAG_LC_HEX | DISASM_FLAG_CC | DISASM_FLAG_EA | DISASM_FLAG_VAL |
                      DISASM_FLAG_WORDS);
    for (uint32_t i = 0; i < count; i++) {
        PkcDisasmLine& line = lines[i];
        memset(&line, 0, sizeof(line));
        line.size = sizeof(line);
        line.addr = addr;
        TCHAR buf[256] = {};
        uaecptr next = addr;
        m68k_disasm_2(buf, sizeof(buf) / sizeof(TCHAR), addr, NULL, 0, &next, 1, NULL, NULL,
                      0xffffffff, 0);
        // "%08X <text>\n", perhaps after a segment's name line.
        std::string text(buf);
        const size_t nl = text.find_last_of('\n', text.size() >= 2 ? text.size() - 2 : 0);
        if (nl != std::string::npos && nl + 1 < text.size()) {
            text = text.substr(nl + 1);
        }
        if (text.size() > 9) {
            text = text.substr(9);
        }
        while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) {
            text.pop_back();
        }
        snprintf(line.text, sizeof(line.text), "%s", text.c_str());
        std::string hex;
        for (uaecptr p = addr; p < next && hex.size() + 5 < sizeof(line.hex); p += 2) {
            char word[8];
            snprintf(word, sizeof(word), "%04x ", unsigned(get_word_debug(p)));
            hex += word;
        }
        snprintf(line.hex, sizeof(line.hex), "%s", hex.c_str());
        line.length = next - addr;
        if (written) {
            *written = i + 1;
        }
        if (next == addr) {
            break;
        }
        addr = next;
    }
    disasm_flags = saved;
    return PKC_OK;
}

// F18 (a), as the PuAE adapter: m68k_asm answers the word count, 0 for a line that doesn't
// parse, -1 for one too long; its own buffer is 16 words.
PkcStatus pkl_assemble(uint32_t addr, const char* text, uint16_t* words, size_t cap, size_t* count)
{
    TCHAR line[256];
    snprintf(line, sizeof(line), "%s", text);
    uae_u16 local[16] = {};
    const int n = m68k_asm(line, local, addr);
    if (n == -1) {
        return pkl_fail(PKC_E_ARGUMENT, "assemble: the line is too long");
    }
    if (n <= 0) {
        return pkl_fail(PKC_E_PARSE, "assemble: the line does not parse");
    }
    if (n > 16) {
        return pkl_fail(PKC_E_INTERNAL, "assemble: more words than the assembler's buffer");
    }
    *count = size_t(n);
    if (cap < size_t(n)) {
        return pkl_fail(PKC_E_BUFFER, "assemble: the words don't fit");
    }
    memcpy(words, local, size_t(n) * sizeof(uint16_t));
    return PKC_OK;
}

// WinUAE's console, its text as it is (Q6): debug_parser with the output captured.
PkcStatus pkl_debug_command(const char* command, char* out, size_t cap, size_t* needed)
{
    std::string text;
    const uaecptr pc_before = m68k_getpc();
    {
        std::string buf(cap > 1 ? cap : 1 << 16, '\0');
        debug_parser(command, buf.data(), uae_u32(buf.size()));
        text.assign(buf.c_str());
    }
    // F47: a PC the command wrote (`r PC`, `g addr`) at a frame end, where a cycle-exact CPU is
    // mid-instruction, is written again at the next boundary, as set_register's is (F40): the rest
    // of the instruction in flight would otherwise refill the prefetch from the new address.
    if (m68k_getpc() != pc_before) {
        pkl_pc_written(uint32_t(m68k_getpc()));
    }
    if (cap) {
        const size_t n = std::min(text.size(), cap - 1);
        memcpy(out, text.data(), n);
        out[n] = 0;
        if (needed) {
            *needed = n;
        }
    } else if (needed) {
        *needed = 0;
    }
    return PKC_OK;
}
