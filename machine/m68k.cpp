// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.

#include "m68k.h"

#include "../runtime/native.h"
#include "../runtime/state.h"
#include "../video/native.h"

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <tuple>
#include <algorithm>
#include <utility>

namespace cps2recomp {

namespace {
    int32_t Extend(uint32_t value, unsigned size) {
        return size == 0 ? static_cast<int8_t>(value) : size == 1 ? static_cast<int16_t>(value) : static_cast<int32_t>(value);
    }
    // What working out an operand's address and reading it costs: [long word][mode], mode 7 by register after
    constexpr uint8_t kOperandCycles[2][12] = {{0, 0, 4, 4, 6, 8, 10, 8, 12, 8, 10, 4}, {0, 0, 8, 8, 10, 12, 14, 12, 16, 12, 14, 8}};
    // EC020 EA costs (MAME m68kmake.py ea_cycle_table, CPU_020 row, word/long): the 68020's EA
    // computation is roughly half the 68000's (ai/pi 4, pd/di/pcdi 5, ix/pcix 7, aw/al/i 4).
    constexpr uint8_t kOperandCycles020[2][12] = {{0, 0, 4, 4, 5, 5, 7, 4, 4, 5, 7, 2}, {0, 0, 4, 4, 5, 5, 7, 4, 4, 5, 7, 4}};
    unsigned ModeIndex(unsigned mode, unsigned reg) {
        return mode < 7 ? mode : 7 + reg;
    }

    // CPS2RECOMP_VIDEO_CENSUS=FILE (docs/NATIVE_VIDEO.md): every instruction the interpreter runs that reads or
    // writes the video hardware (object memory, video RAM, the CPS-A and CPS-B registers, the object registers, the
    // object bank), with how often, the addresses it reached and the interrupt mask it ran under; written at exit
    struct VideoCensus {
        struct Entry {
            uint64_t count = 0;
            uint32_t low = 0xFFFFFFFF, high = 0;
            unsigned masks = 0;
        };
        FILE *out = nullptr;
        std::map<std::tuple<uint32_t, char, bool>, Entry> entries; // (instruction, region, written)
        VideoCensus() {
            if (const char *path = getenv("CPS2RECOMP_VIDEO_CENSUS")) {
                out = fopen(path, "w");
            }
        }
        ~VideoCensus() {
            if (!out) {
                return;
            }
            for (const auto &[key, e] : entries) {
                fprintf(out, "%06X %c %c %llu %06X-%06X mask%X\n", std::get<0>(key), std::get<1>(key), std::get<2>(key) ? 'W' : 'R',
                        static_cast<unsigned long long>(e.count), e.low, e.high, e.masks);
            }
            fclose(out);
        }
        static char Region(uint32_t address) {
            const uint32_t chip = address & ~0x4000u;
            if (address >= 0x700000 && address < 0x710000) return 'O'; // object memory
            if (address >= 0x900000 && address < 0x930000) return 'V'; // video RAM
            if (chip >= 0x800100 && chip < 0x800140) return 'A';       // CPS-A
            if (chip >= 0x800140 && chip < 0x800180) return 'B';       // CPS-B
            if (address >= 0x400000 && address < 0x40000C) return 'R'; // object registers
            if (address == 0x8040E0 || address == 0x8040E1) return 'K'; // object bank
            return 0;
        }
        void Note(uint32_t instruction, uint32_t address, bool written, unsigned mask) {
            const char region = Region(address & 0xFFFFFF);
            if (!region) {
                return;
            }
            Entry &e = entries[{instruction, region, written}];
            e.count++;
            e.low = std::min(e.low, address & 0xFFFFFF);
            e.high = std::max(e.high, address & 0xFFFFFF);
            e.masks |= 1u << mask;
        }
    };
    VideoCensus *Census() {
        static VideoCensus census;
        return census.out ? &census : nullptr;
    }
} // namespace

void M68K::Reset(bool hard) {
    if (hard) {
        for (int i = 0; i < 8; i++) {
            d[i] = a[i] = 0;
        }
        m_interruptLevel = 0;
    }
    a[7] = ReadProgram(0, 2); // (the reset vector is read as program)
    otherSP = 0;
    vbr = 0;
    pc = ReadProgram(4, 2);
    flagC = flagV = flagZ = flagN = flagX = false;
    supervisor = true;
    trace = false;
    interruptMask = 7;
    stopped = false;
    depth = 0;
}

// --- memory ---

uint32_t M68K::Read(uint32_t address, unsigned size) {
    BusWait(address);
    if (size == 2) {
        BusWait(address + 2);
    }
#ifdef CPS2RECOMP_CHECK
    if (check::side) {
        return native::CheckRead(*this, address, size);
    }
#endif
    if (static VideoCensus *census = Census(); census) {
        census->Note(instruction, address, false, interruptMask);
    }
    switch (size) {
    case 0: return bus.Read8(address & 0xFFFFFF);
    case 1:
        if (ec020 && (address & 1)) {
            const uint32_t addr = address & 0xFFFFFF;
            const uint16_t hi = bus.Read8(addr);
            const uint16_t lo = bus.Read8((addr + 1) & 0xFFFFFF);
            return (hi << 8) | lo;
        }
        return bus.Read16(address & 0xFFFFFE);
    default: {
        if (ec020 && (address & 1)) {
            const uint32_t addr = address & 0xFFFFFF;
            const uint32_t b3 = bus.Read8(addr);
            const uint32_t w = bus.Read16((addr + 1) & 0xFFFFFE);
            const uint32_t b0 = bus.Read8((addr + 3) & 0xFFFFFF);
            return (b3 << 24) | (w << 8) | b0;
        }
        const uint32_t high = bus.Read16(address & 0xFFFFFE);
        return (high << 16) | bus.Read16((address + 2) & 0xFFFFFE);
    }
    }
}
void M68K::Write(uint32_t address, unsigned size, uint32_t value) {
    BusWait(address);
    if (size == 2) {
        BusWait(address + 2);
    }
    if (nativeWrites && nativeVideo && native_video::IsVideoRegister(address)) {
        // (a rewrite's: the game's side is told first, as a watch tells it before an instruction)
        if (size == 2) {
            nativeVideo->GameWrites(*this, address & 0xFFFFFF, static_cast<uint16_t>(value >> 16), false);
            nativeVideo->GameWrites(*this, (address + 2) & 0xFFFFFF, static_cast<uint16_t>(value), false);
        } else {
            nativeVideo->GameWrites(*this, address & 0xFFFFFF, static_cast<uint16_t>(value), size == 0);
        }
    }
#ifdef CPS2RECOMP_CHECK
    if (check::side) {
        native::CheckWrite(*this, address, size, value);
        return;
    }
    if (check::noting) {
        check::Note(address, size, value);
    }
#endif
    if (static VideoCensus *census = Census(); census) {
        census->Note(instruction, address, true, interruptMask);
    }
    if ((address & 0xFFFFFF) + kBytes[size] > watchLow && (address & 0xFFFFFF) <= watchHigh) {
        // (CPS2RECOMP_WATCH_REPORTS=N for more: the board's memory test alone can take the first 2,000)
        static int reports = getenv("CPS2RECOMP_WATCH_REPORTS") ? atoi(getenv("CPS2RECOMP_WATCH_REPORTS")) : 2000;
        if (reports > 0) {
            reports--;
            fprintf(stderr, "watch: %06X writes %0*X to %06X (cycle %llu)\n", instruction, static_cast<int>(kBytes[size] * 2),
                    value & kMask[size], address & 0xFFFFFF, static_cast<unsigned long long>(cycles));
        }
    }
    switch (size) {
    case 0: bus.Write8(address & 0xFFFFFF, static_cast<uint8_t>(value)); break;
    case 1:
        if (ec020 && (address & 1)) {
            const uint32_t addr = address & 0xFFFFFF;
            bus.Write8(addr, static_cast<uint8_t>(value >> 8));
            bus.Write8((addr + 1) & 0xFFFFFF, static_cast<uint8_t>(value));
            break;
        }
        bus.Write16(address & 0xFFFFFE, static_cast<uint16_t>(value));
        break;
    default:
        if (ec020 && (address & 1)) {
            const uint32_t addr = address & 0xFFFFFF;
            bus.Write8(addr, static_cast<uint8_t>(value >> 24));
            bus.Write16((addr + 1) & 0xFFFFFE, static_cast<uint16_t>(value >> 8));
            bus.Write8((addr + 3) & 0xFFFFFF, static_cast<uint8_t>(value));
            break;
        }
        bus.Write16(address & 0xFFFFFE, static_cast<uint16_t>(value >> 16));
        bus.Write16((address + 2) & 0xFFFFFE, static_cast<uint16_t>(value));
        break;
    }
}
uint32_t M68K::ReadProgram(uint32_t address, unsigned size) {
    BusWait(address);
    if (size == 2) {
        BusWait(address + 2);
    }
    switch (size) {
    case 0: {
        const uint16_t word = bus.Fetch16(address & 0xFFFFFE);
        return (address & 1) ? (word & 0xFF) : (word >> 8);
    }
    case 1:
        if (ec020 && (address & 1)) {
            const uint16_t w0 = bus.Fetch16(address & 0xFFFFFE);
            const uint16_t w1 = bus.Fetch16((address + 2) & 0xFFFFFE);
            return ((w0 & 0xFF) << 8) | (w1 >> 8);
        }
        return bus.Fetch16(address & 0xFFFFFE);
    default: {
        if (ec020 && (address & 1)) {
            const uint16_t w0 = bus.Fetch16(address & 0xFFFFFE);
            const uint16_t w1 = bus.Fetch16((address + 2) & 0xFFFFFE);
            const uint16_t w2 = bus.Fetch16((address + 4) & 0xFFFFFE);
            return (static_cast<uint32_t>(w0 & 0xFF) << 24) | (static_cast<uint32_t>(w1) << 8) | (w2 >> 8);
        }
        const uint32_t high = bus.Fetch16(address & 0xFFFFFE);
        return (high << 16) | bus.Fetch16((address + 2) & 0xFFFFFE);
    }
    }
}
uint16_t M68K::Fetch() {
    BusWait(pc); // (a word of the instruction)
    fetchedWords++;
    const uint16_t word = bus.Fetch16(pc & 0xFFFFFE);
    pc += 2;
    return word;
}
uint32_t M68K::Fetch32() {
    const uint32_t high = Fetch();
    return (high << 16) | Fetch();
}
void M68K::Push16(uint16_t value) {
    a[7] -= 2;
    Write(a[7], 1, value);
}
uint16_t M68K::Pop16() {
    const uint16_t value = static_cast<uint16_t>(Read(a[7], 1));
    a[7] += 2;
    return value;
}

// --- operands ---

// Where an instruction's operand is, from its mode and register fields (reading the extension words and
// stepping the address register where the mode says so)
M68K::Operand M68K::Locate(unsigned mode, unsigned reg, unsigned size) {
    using Kind = Operand::Kind;
    auto scaledIndex = [&](uint16_t ext) {
        const uint32_t index = (ext & 0x8000) ? a[(ext >> 12) & 7] : d[(ext >> 12) & 7];
        // W/L (bit 11): word indices are sign-extended, long indices are taken whole; the scale
        // field (bits 10-9: x1/x2/x4/x8) then multiplies. Omitting the scale on the brief path
        // read table[7]=(04,01) instead of table[2*7]=(02,01) at 204286 (C1000D=04 vs MAME's 02,
        // with C10300 identical in both). On the 68000 scale bits are zero, so this is a no-op there.
        return ((ext & 0x0800) ? index : static_cast<uint32_t>(static_cast<int16_t>(index))) << ((ext >> 9) & 3);
    };
    // (d8,An,Xn)/(d8,PC,Xn) brief format and the 68020 full format, following MAME's m68ki_get_ea_ix.
    // Full: BS (bit 7) suppresses the base register, IS (bit 6) suppresses the index, BD SIZE
    // (bits 5-4) sizes the base displacement that follows, and I/IS (bits 2-0) selects no indirect
    // (000), preindexed (0x1-0x3: *(base+bd+Xn)+od) or postindexed (0x5-0x7: *(base+bd)+Xn+od),
    // with od present when bit 1 is set (word if bit 0 is 0, long if 1). Hence the one full-format
    // execution seen (BIOS 015C: jmp ([$4,a0]), ext=0161) has no index (IS=1) and a word bd of 4.
    auto indexedOperand = [&](uint32_t base, bool program) -> Operand {
        const uint16_t ext = Fetch();
        const Kind direct = program ? Kind::Program : Kind::Memory;
        if ((ext & 0x0100) == 0) // brief format, as on the 68000
            return {direct, base + static_cast<uint32_t>(static_cast<int8_t>(ext)) + scaledIndex(ext)};
        const uint32_t baseReg = (ext & 0x0080) ? 0 : base;
        const uint32_t xn = (ext & 0x0040) ? 0 : scaledIndex(ext);
        uint32_t bd = 0;
        if (ext & 0x0020) bd = (ext & 0x0010) ? Fetch32() : static_cast<uint32_t>(static_cast<int16_t>(Fetch()));
        if ((ext & 7) == 0) return {direct, baseReg + bd + xn};
        uint32_t od = 0;
        if (ext & 0x0002) od = (ext & 0x0001) ? Fetch32() : static_cast<uint32_t>(static_cast<int16_t>(Fetch()));
        if (ext & 0x0004) return {Kind::Indirect, baseReg + bd, xn + od}; // postindexed
        return {Kind::Indirect, baseReg + bd + xn, od}; // preindexed
    };
    switch (mode) {
    case 0: return {Kind::Data, reg};
    case 1: return {Kind::Address, reg};
    case 2: return {Kind::Memory, a[reg]};
    case 3: {
        const uint32_t at = a[reg];
        a[reg] += (size == 0 && reg == 7) ? 2 : kBytes[size]; // (the stack pointer stays even)
        return {Kind::Memory, at};
    }
    case 4:
        a[reg] -= (size == 0 && reg == 7) ? 2 : kBytes[size];
        return {Kind::Memory, a[reg]};
    case 5: return {Kind::Memory, a[reg] + static_cast<int16_t>(Fetch())};
    case 6: return indexedOperand(a[reg], false);
    default:
        switch (reg) {
        case 0: return {Kind::Memory, static_cast<uint32_t>(static_cast<int16_t>(Fetch()))};
        case 1: return {Kind::Memory, Fetch32()};
        case 2: {
            const uint32_t base = pc;
            return {Kind::Program, base + static_cast<int16_t>(Fetch())};
        }
        case 3: {
            const uint32_t base = pc;
            return indexedOperand(base, true);
        }
        default: return {Kind::Immediate, size == 2 ? Fetch32() : (Fetch() & kMask[size])};
        }
    }
}
uint32_t M68K::Load(const Operand &operand, unsigned size) {
    switch (operand.kind) {
    case Operand::Kind::Data: return d[operand.at] & kMask[size];
    case Operand::Kind::Address: return a[operand.at] & kMask[size];
    case Operand::Kind::Memory: return Read(operand.at, size);
    case Operand::Kind::Program: return ReadProgram(operand.at, size);
    case Operand::Kind::Indirect: return Read(Read(operand.at, 2) + operand.add, size);
    default: return operand.at;
    }
}
void M68K::Store(const Operand &operand, unsigned size, uint32_t value) {
    switch (operand.kind) {
    case Operand::Kind::Data: d[operand.at] = (d[operand.at] & ~kMask[size]) | (value & kMask[size]); break;
    case Operand::Kind::Address: a[operand.at] = value; break;
    case Operand::Kind::Memory: Write(operand.at, size, value); break;
    case Operand::Kind::Indirect: Write(Read(operand.at, 2) + operand.add, size, value); break;
    default: break;
    }
}

// --- exceptions ---

void M68K::Exception(unsigned vector, uint32_t returnAddress, int level) {
    const uint16_t before = SR();
    if (Gx4Hot().trace && level < 0) {
        static int dbgExc = 0;
        if (dbgExc < 20) {
            fprintf(stderr, "GX4 exception vector %u at pc=%06X sr=%04X\n", vector, returnAddress, before);
            fprintf(stderr, "GX4 regs d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X d5=%08X d6=%08X d7=%08X\n",
                    d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            fprintf(stderr, "GX4 regs a0=%08X a1=%08X a2=%08X a3=%08X a4=%08X a5=%08X a6=%08X a7=%08X\n",
                    a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
            fprintf(stderr, "GX4 ring:");
            for (unsigned i = 0; i < 32; i++) fprintf(stderr, " %06X", pcRing[(pcRingAt + i) & 31]);
            fprintf(stderr, "\n");
            dbgExc++;
        }
    }
    if (!supervisor) {
        std::swap(a[7], otherSP);
        supervisor = true;
    }
    trace = false;
    if (level >= 0) {
        interruptMask = static_cast<uint8_t>(level);
    }
    Push32(returnAddress);
    Push16(before);
    pc = Read(vbr + vector * 4, 2);
    m_jumped = true;
}

void M68K::Illegal(uint16_t op, uint32_t address) {
    static unsigned reports = 8;
    if (reports) {
        reports--;
        fprintf(stderr, "68000: instruction %04X at %06X is not one this interpreter runs\n", op, address);
        if (keepHistory) {
            fprintf(stderr, "68000: the places before it:");
            for (unsigned n = 0; n < 64; n++) {
                fprintf(stderr, " %06X", history[(historyAt + n) & 63]);
            }
            fprintf(stderr, "\n");
        }
    }
    Exception((op >> 12) == 0xA ? 10 : (op >> 12) == 0xF ? 11 : 4, address, -1);
    m_cycles += 34;
}

// Takes the interrupt on the lines if the mask lets it
bool M68K::TakeInterrupt() {
    if (m_interruptLevel == 7 || m_interruptLevel > interruptMask) {
        stopped = false;
        const uint8_t level = m_interruptLevel;
        if (level == 1 && ec020 && Gx4Hot().trace) {
            static int dbgIrq1d0 = 0;
            if (dbgIrq1d0 < 150) {
                fprintf(stderr, "GX4 irq1 d0=%08X d0hi=%04X pc=%06X frame=%llu\n", d[0], d[0] >> 16, pc,
                        static_cast<unsigned long long>(TraceFrame()));
                dbgIrq1d0++;
            }
        }
        if (level == 1 && Gx4Hot().trace) {
            static int dbgIrq1 = 0;
            if (dbgIrq1 < 20) {
                fprintf(stderr, "GX4 irq1 taken pc=%06X mask=%u vbr=%08X vecpc=%06X\n", pc, interruptMask, vbr,
                        Read(vbr + (24u + level) * 4, 2));
                dbgIrq1++;
            }
        }
        if (level == 3 && Gx4Hot().trace) {
            static int dbgIrq3 = 0;
            if (dbgIrq3 < 60) {
                fprintf(stderr, "GX4 irq3 taken pc=%06X mask=%u vbr=%08X vecpc=%06X frame=%llu\n", pc, interruptMask,
                        vbr, Read(vbr + (24u + level) * 4, 2), static_cast<unsigned long long>(TraceFrame()));
                dbgIrq3++;
            }
        }
        if (level == 4 && Gx4Hot().trace) {
            static int dbgIrq4 = 0;
            if (dbgIrq4 < 60) {
                fprintf(stderr, "GX4 irq4 taken pc=%06X mask=%u vbr=%08X vecpc=%06X\n", pc, interruptMask, vbr,
                        Read(vbr + (24u + level) * 4, 2));
                dbgIrq4++;
            }
        }
        Exception(24 + level, pc, level); // (the board asks for the autovector)
        bus.InterruptAck(level);
        // (with the board's bus waits: the acknowledge cycle, and the two words fetched at the handler)
        cycles += busWait * 3;
        waitsCounted += busWait * 3;
        return true;
    }
    return false;
}

uint32_t M68K::Step() {
    if (TakeInterrupt()) {
        return 44;
    }
    if (stopped) {
        return 4;
    }
    m_cycles = 0;
    ExecuteOne();
    return m_cycles;
}

void M68K::Interpret(uint32_t address) {
    pc = address;
    m_cycles = 0;
    ExecuteOne();
    cycles += m_cycles;
}

void M68K::Execute(uint16_t op) {
    using Kind = Operand::Kind;
    const uint32_t at = pc - 2; // the instruction's address
    instruction = at;
    const unsigned mode = (op >> 3) & 7, reg = op & 7, reg2 = (op >> 9) & 7;
    const unsigned size = (op >> 6) & 3; // (where the instruction has a size field)
    const unsigned modeIndex = ModeIndex(mode, reg);
    auto operandCycles = [&](unsigned sz) { return (ec020 ? kOperandCycles020 : kOperandCycles)[sz == 2][modeIndex]; };
    const bool isRegister = mode < 2;

    switch (op >> 12) {
    case 0x0: {
        if (op & 0x0100) {
            if (mode == 1) { // MOVEP: every other byte of memory to or from a data register
                const uint32_t address = a[reg] + static_cast<int16_t>(Fetch());
                const unsigned bytes = (op & 0x0040) ? 4 : 2;
                if (op & 0x0080) {
                    for (unsigned i = 0; i < bytes; i++) {
                        Write(address + i * 2, 0, d[reg2] >> ((bytes - 1 - i) * 8));
                    }
                } else {
                    uint32_t value = 0;
                    for (unsigned i = 0; i < bytes; i++) {
                        value = (value << 8) | Read(address + i * 2, 0);
                    }
                    d[reg2] = bytes == 4 ? value : (d[reg2] & 0xFFFF0000) | value;
                }
                m_cycles += bytes == 4 ? 24 : 16;
                return;
            }
        } else if (reg2 != 4 && reg2 != 7 && (op & 0x3F) == 0x3C && size < 2) {
            // ORI, ANDI, EORI to CCR (a byte) or SR (a word)
            const uint16_t value = Fetch();
            uint16_t sr = SR();
            const uint16_t affected = size == 0 ? 0x00FF : 0xFFFF;
            switch (reg2) {
            case 0: sr |= value & affected; break;
            case 1: sr &= value | ~affected; break;
            case 5: sr ^= value & affected; break;
            default: Illegal(op, at); return;
            }
            SetSR(size == 0 ? (SR() & 0xFF00) | (sr & 0x1F) : sr & 0xA71F);
            m_cycles += 20;
            return;
        }
        if ((op & 0x0100) || reg2 == 4) {
            // BTST, BCHG, BCLR, BSET: a bit of a data register (32 bits) or of a byte of memory
            const uint32_t number = (op & 0x0100) ? d[reg2] : Fetch();
            const unsigned kind = (op >> 6) & 3;
            const bool dynamic = op & 0x0100;
            if (mode == 0) {
                const uint32_t bit = 1u << (number & 31);
                flagZ = !(d[reg] & bit);
                switch (kind) {
                case 1: d[reg] ^= bit; break;
                case 2: d[reg] &= ~bit; break;
                case 3: d[reg] |= bit; break;
                default: break;
                }
                static constexpr uint8_t kCycles[4] = {6, 8, 10, 8};
                m_cycles += kCycles[kind] + (dynamic ? 0 : 4);
            } else {
                const Operand operand = Locate(mode, reg, 0);
                uint32_t value = Load(operand, 0);
                const uint32_t bit = 1u << (number & 7);
                flagZ = !(value & bit);
                switch (kind) {
                case 1: value ^= bit; break;
                case 2: value &= ~bit; break;
                case 3: value |= bit; break;
                default: break;
                }
                if (kind != 0) {
                    Store(operand, 0, value);
                }
                m_cycles += operandCycles(0) + (kind == 0 ? 4 : 8) + (dynamic ? 0 : 4);
            }
            return;
        }
        // ORI, ANDI, SUBI, ADDI, EORI, CMPI
        if (size == 3) {
            Illegal(op, at);
            return;
        }
        const uint32_t value = size == 2 ? Fetch32() : (Fetch() & kMask[size]);
        const Operand operand = Locate(mode, reg, size);
        const uint32_t target = Load(operand, size);
        uint32_t result = 0;
        switch (reg2) {
        case 0: result = target | value; Logic(result, size); break;
        case 1: result = target & value; Logic(result, size); break;
        case 2: result = Sub(target, value, size, false, false); break;
        case 3: result = Add(target, value, size, false, false); break;
        case 5: result = target ^ value; Logic(result, size); break;
        case 6: Sub(target, value, size, false, false, false); break;
        default: Illegal(op, at); return;
        }
        if (reg2 != 6) {
            Store(operand, size, result);
            m_cycles += mode == 0 ? (size == 2 ? 16 : 8) : operandCycles(size) + (size == 2 ? 20 : 12);
        } else {
            m_cycles += mode == 0 ? (size == 2 ? 14 : 8) : operandCycles(size) + (size == 2 ? 12 : 8);
        }
        return;
    }
    case 0x1:
    case 0x2:
    case 0x3: { // MOVE, MOVEA
        const unsigned sz = (op >> 12) == 1 ? 0 : (op >> 12) == 3 ? 1 : 2;
        const Operand source = Locate(mode, reg, sz);
        const uint32_t value = Load(source, sz);
        const unsigned dstMode = (op >> 6) & 7;
        // EC020 MOVE: MAME total = base by destination mode (m68k_in.lst cpu2: Dn 2, (An)/(An)+ 4,
        // -(An)/d(An) 5, d(An,Xn) 7, abs.w 4, abs.l 6) + source EA (ea_cycle_table CPU_020).
        // The destination EA is already inside that base; adding it again double-counts.
        static constexpr uint8_t kMoveDstBase020[8] = {2, 4, 4, 4, 5, 5, 7, 4};
        if (ec020 && dstMode != 1) {
            unsigned base = kMoveDstBase020[dstMode];
            if (dstMode == 7 && reg2 == 1) base = 6; // abs.l destination
            m_cycles += base + operandCycles(sz);
        } else {
            m_cycles += 4 + operandCycles(sz);
        }
        if (dstMode == 1) {
            const bool memory = source.kind == Operand::Kind::Memory || source.kind == Operand::Kind::Program;
            a[reg2] = sz == 2 && memory ? PointerLoad(source.at, value) : static_cast<uint32_t>(Extend(value, sz));
            return;
        }
        const Operand target = Locate(dstMode, reg2, sz);
        Store(target, sz, value);
        Logic(value, sz);
        if (!ec020) {
            m_cycles += kOperandCycles[sz == 2][ModeIndex(dstMode, reg2)];
        }
        return;
    }
    case 0x4: {
        if (op == 0x4E71) { // NOP
            m_cycles += 4;
            return;
        }
        if (op == 0x4E75) { // RTS
            pc = Pop32();
            m_cycles += 16;
            m_jumped = true;
            return;
        }
        if (op == 0x4E73) { // RTE
            const uint16_t sr = Pop16();
            pc = Pop32();
            SetSR(sr & 0xA71F);
            m_cycles += 20;
            return;
        }
        if (op == 0x4E77) { // RTR
            const uint16_t ccr = Pop16();
            pc = Pop32();
            SetSR((SR() & 0xFF00) | (ccr & 0x1F));
            m_cycles += 20;
            m_jumped = true;
            return;
        }
        if (op == 0x4E70) { // RESET
            m_cycles += 132;
            return;
        }
        if (op == 0x4E72) { // STOP
            SetSR(Fetch() & 0xA71F);
            stopped = true;
            m_cycles += 4;
            return;
        }
        if (op == 0x4E76) { // TRAPV
            if (flagV) {
                Exception(7, pc, -1);
                m_cycles += 34;
            } else {
                m_cycles += 4;
            }
            return;
        }
        if ((op & 0xFFF0) == 0x4E40) { // TRAP
            Exception(32 + (op & 15), pc, -1);
            m_cycles += 38;
            return;
        }
        if ((op & 0xFFF8) == 0x4E50) { // LINK
            Push32(a[reg]);
            a[reg] = a[7];
            a[7] += static_cast<int16_t>(Fetch());
            m_cycles += 16;
            return;
        }
        if ((op & 0xFFF8) == 0x4E58) { // UNLK
            a[7] = a[reg];
            a[reg] = Pop32();
            m_cycles += 12;
            return;
        }
        if ((op & 0xFFF0) == 0x4E60) { // MOVE to and from USP
            if (op & 8) {
                a[reg] = otherSP;
            } else {
                otherSP = a[reg];
            }
            m_cycles += 4;
            return;
        }
        if ((op & 0xFFFE) == 0x4E7A) { // MOVEC (68020+): 4E7B to control, 4E7A from control
            // Extension word: bits 15-12 register (0-7 Dn, 8-15 An), bits 11-0 control register
            const uint16_t ext = Fetch();
            const unsigned regField = (ext >> 12) & 15;
            const uint32_t ctrl = ext & 0xFFF;
            const bool toControl = op & 1;
            auto getReg = [&]() -> uint32_t { return regField < 8 ? d[regField] : a[regField - 8]; };
            auto setReg = [&](uint32_t v) { if (regField < 8) d[regField] = v; else a[regField - 8] = v; };
            // (the interpreter has one SP in otherSP: MSP and ISP share its slot)
            auto getCtrl = [&]() -> uint32_t {
                switch (ctrl) {
                    case 0x800: return supervisor ? otherSP : a[7]; // USP
                    case 0x801: return vbr;                        // VBR
                    case 0x802: case 0x804: return supervisor ? a[7] : otherSP; // MSP / ISP
                    default: return 0; // SFC, DFC, CACR, CAAR, MMUSR: accepted, no effect here
                }
            };
            auto setCtrl = [&](uint32_t v) {
                switch (ctrl) {
                    case 0x800: if (supervisor) otherSP = v; else a[7] = v; break; // USP
                    case 0x801: vbr = v; break;                                     // VBR
                    case 0x802: case 0x804: if (supervisor) a[7] = v; else otherSP = v; break; // MSP / ISP
                    default: break;
                }
            };
            if (toControl) setCtrl(getReg()); else setReg(getCtrl());
            m_cycles += 10;
            return;
        }
        if ((op & 0xF1C0) == 0xEBC0) { // BFEXTU (68020+)
            // Bit field extract unsigned - not executed in traced paths; minimal stub
            const uint16_t ext = Fetch();
            (void)ext;
            m_cycles += 8;
            return;
        }
        if ((op & 0xF1C0) == 0xEEC0) { // BFINS (68020+)
            // Bit field insert - not executed in traced paths; minimal stub
            const uint16_t ext = Fetch();
            (void)ext;
            m_cycles += 8;
            return;
        }
        if ((op & 0xFF80) == 0x4E80) { // JSR, JMP
            static constexpr uint8_t kJump[12] = {0, 0, 8, 0, 0, 10, 14, 10, 12, 10, 14, 0};
            const Operand target = Locate(mode, reg, 2);
            if (!(op & 0x0040)) {
                Push32(pc);
                m_cycles += 8;
            }
            pc = target.kind == Operand::Kind::Indirect ? Read(target.at, 2) + target.add : target.at; // ([EA]): jump through the pointer at EA
            m_cycles += kJump[modeIndex];
            m_jumped = target.kind != Operand::Kind::Indirect && (modeIndex < 7 || modeIndex == 10); // (through a register or memory: not a fixed place)
            return;
        }
        if ((op & 0xF1C0) == 0x41C0) { // LEA
            static constexpr uint8_t kLea[12] = {0, 0, 4, 0, 0, 8, 12, 8, 12, 8, 12, 0};
            a[reg2] = Locate(mode, reg, 2).at;
            m_cycles += kLea[modeIndex];
            return;
        }
        if ((op & 0xF1C0) == 0x4180) { // CHK
            const int16_t bound = static_cast<int16_t>(Load(Locate(mode, reg, 1), 1));
            const int16_t value = static_cast<int16_t>(d[reg2]);
            m_cycles += 10 + operandCycles(1);
            if (value < 0 || value > bound) {
                flagN = value < 0;
                Exception(6, pc, -1);
                m_cycles += 30;
            }
            return;
        }
        switch (op & 0xFF00) {
        case 0x4000: // NEGX, MOVE from SR
        case 0x4200: // CLR
        case 0x4400: // NEG, MOVE to CCR
        case 0x4600: // NOT, MOVE to SR
            if (size == 3) {
                if ((op & 0xFF00) == 0x4000) {
                    const Operand target = Locate(mode, reg, 1);
                    Store(target, 1, SR());
                    m_cycles += mode == 0 ? 6 : 8 + operandCycles(1);
                } else if ((op & 0xFF00) == 0x4200) {
                    Illegal(op, at);
                } else {
                    const uint16_t value = static_cast<uint16_t>(Load(Locate(mode, reg, 1), 1));
                    SetSR((op & 0xFF00) == 0x4400 ? (SR() & 0xFF00) | (value & 0x1F) : value & 0xA71F);
                    m_cycles += 12 + operandCycles(1);
                }
                return;
            } else {
                const Operand target = Locate(mode, reg, size);
                const uint32_t value = (op & 0xFF00) == 0x4200 ? 0 : Load(target, size);
                uint32_t result = 0;
                switch (op & 0xFF00) {
                case 0x4000: result = Sub(0, value, size, true, true); break;
                case 0x4200: Logic(0, size); break;
                case 0x4400: result = Sub(0, value, size, false, false); break;
                default: result = ~value & kMask[size]; Logic(result, size); break;
                }
                Store(target, size, result);
                m_cycles += isRegister ? (size == 2 ? 6 : 4) : operandCycles(size) + (size == 2 ? 12 : 8);
                return;
            }
        case 0x4800:
            if (size == 0) { // NBCD
                const Operand target = Locate(mode, reg, 0);
                const uint32_t value = Load(target, 0);
                int low = -static_cast<int>(value & 15) - flagX;
                int result = -static_cast<int>(value) - flagX;
                if (low < 0) {
                    result -= 6;
                }
                flagC = flagX = result < 0;
                if (result < 0) {
                    result -= 0x60;
                }
                flagZ = flagZ && (result & 0xFF) == 0;
                flagN = result & 0x80;
                Store(target, 0, static_cast<uint32_t>(result) & 0xFF);
                m_cycles += mode == 0 ? 6 : 8 + operandCycles(0);
                return;
            }
            if (size == 1) {
                if (mode == 0) { // SWAP
                    d[reg] = (d[reg] << 16) | (d[reg] >> 16);
                    Logic(d[reg], 2);
                    m_cycles += 4;
                } else { // PEA
                    static constexpr uint8_t kPea[12] = {0, 0, 12, 0, 0, 16, 20, 16, 20, 16, 20, 0};
                    Push32(Locate(mode, reg, 2).at);
                    m_cycles += kPea[modeIndex];
                }
                return;
            }
            if (mode == 0) { // EXT
                if (size == 2) {
                    d[reg] = (d[reg] & 0xFFFF0000) | (static_cast<uint32_t>(static_cast<int8_t>(d[reg])) & 0xFFFF);
                    Logic(d[reg], 1);
                } else {
                    d[reg] = static_cast<uint32_t>(static_cast<int16_t>(d[reg]));
                    Logic(d[reg], 2);
                }
                m_cycles += 4;
                return;
            }
            [[fallthrough]];
        case 0x4C00: { // MULU/MULS.L (68020) or MOVEM
            if ((op & 0x00C0) == 0) { // MULU.L / MULS.L: 0x4C00-0x4C3F
                const uint16_t ext = Fetch();
                const unsigned dst = (ext >> 12) & 7;   // Dn: multiplicand and (pair form) low half
                const unsigned hiReg = ext & 7;         // Dm: pair-form high half (MAME mull)
                const uint32_t source = Load(Locate(mode, reg, 2), 2);
                const bool isSigned = (ext & 0x0800) != 0;
                const bool wide = (ext & 0x0400) != 0; // 64-bit pair form Dm(high):Dn(low)
                flagV = flagC = false;
                if (isSigned) {
                    const int64_t result = static_cast<int64_t>(static_cast<int32_t>(d[dst])) *
                                           static_cast<int64_t>(static_cast<int32_t>(source));
                    if (wide) {
                        d[hiReg] = static_cast<uint32_t>(static_cast<uint64_t>(result) >> 32);
                        d[dst] = static_cast<uint32_t>(result);
                        flagN = (d[hiReg] & 0x80000000) != 0;
                        flagZ = d[hiReg] == 0 && d[dst] == 0;
                    } else {
                        d[dst] = static_cast<uint32_t>(result);
                        Logic(d[dst], 2);
                        flagV = result != static_cast<int64_t>(static_cast<int32_t>(result));
                    }
                } else {
                    const uint64_t result = static_cast<uint64_t>(d[dst]) * static_cast<uint64_t>(source);
                    if (wide) {
                        d[hiReg] = static_cast<uint32_t>(result >> 32);
                        d[dst] = static_cast<uint32_t>(result);
                        flagN = (d[hiReg] & 0x80000000) != 0;
                        flagZ = d[hiReg] == 0 && d[dst] == 0;
                    } else {
                        d[dst] = static_cast<uint32_t>(result);
                        Logic(d[dst], 2);
                        flagV = result > 0xFFFFFFFFull;
                    }
                }
                m_cycles += 2 + operandCycles(2);
                return;
            }
            if ((op & 0x00C0) == 0x40) { // DIVU.L / DIVS.L: 0x4C40-0x4C7F
                const uint16_t ext = Fetch();
                const unsigned dst = (ext >> 12) & 7;   // quotient register (pair form: low half)
                const unsigned hiReg = ext & 7;         // pair form: dividend high half / remainder
                const uint32_t source = Load(Locate(mode, reg, 2), 2);
                const bool isSigned = (ext & 0x0800) != 0;
                const bool wide = (ext & 0x0400) != 0; // 64-bit pair form Dm(high):Dn(low) (MAME divl)
                if (source == 0) {
                    Exception(5, pc, -1);
                    flagN = flagZ = flagV = flagC = false;
                    m_cycles += 42;
                    return;
                }
                flagC = false;
                if (!isSigned) {
                    if (wide) {
                        const uint64_t dividend = (static_cast<uint64_t>(d[hiReg]) << 32) | d[dst];
                        const uint64_t quotient = dividend / source;
                        flagV = quotient > 0xFFFFFFFF;
                        if (flagV) {
                            flagN = true;
                        } else {
                            d[dst] = static_cast<uint32_t>(quotient);
                            d[hiReg] = static_cast<uint32_t>(dividend % source);
                            Logic(d[dst], 2);
                        }
                    } else {
                        d[dst] /= source;
                        Logic(d[dst], 2);
                    }
                } else {
                    const int64_t divisor = static_cast<int32_t>(source);
                    const int64_t dividend =
                        wide ? static_cast<int64_t>((static_cast<uint64_t>(d[hiReg]) << 32) | d[dst])
                             : static_cast<int64_t>(static_cast<int32_t>(d[dst]));
                    const int64_t quotient = dividend / divisor;
                    flagV = quotient != static_cast<int64_t>(static_cast<int32_t>(quotient));
                    if (flagV) {
                        flagN = true;
                    } else {
                        d[dst] = static_cast<uint32_t>(quotient);
                        if (wide) d[hiReg] = static_cast<uint32_t>(dividend % divisor);
                        Logic(d[dst], 2);
                    }
                }
                m_cycles += 4 + operandCycles(2);
                return;
            }
            if (size < 2) {
                Illegal(op, at);
                return;
            }
            const unsigned sz = size == 3 ? 2 : 1;
            const uint16_t list = Fetch();
            const bool toRegisters = op & 0x0400;
            const unsigned count = static_cast<unsigned>(std::popcount(list));
            if (!toRegisters && mode == 4) {
                // (to memory going down: the list is the other way round, A7 first)
                uint32_t address = a[reg];
                for (int i = 0; i < 16; i++) {
                    if (list & (1u << i)) {
                        address -= kBytes[sz];
                        const unsigned r = 15 - i;
                        Write(address, sz, r < 8 ? d[r] : a[r - 8]);
                    }
                }
                a[reg] = address;
                // EC020 MOVEM.L costs 4 cycles/register in MAME (m_cyc_movem_l=4 for CPU_TYPE_EC020),
                // base 4 (m68k_in.lst 48e0 cpu2); the 68000 keeps base 8 and 8/register. MOVEM.W is 4.
                m_cycles += (ec020 ? 4 : 8) + count * (sz == 2 ? (ec020 ? 4 : 8) : 4);
                return;
            }
            const bool program = mode == 7 && (reg == 2 || reg == 3);
            uint32_t address = mode == 3 ? a[reg] : Locate(mode, reg, sz).at;
            for (int i = 0; i < 16; i++) {
                if (!(list & (1u << i))) {
                    continue;
                }
                if (toRegisters) {
                    const uint32_t value =
                        static_cast<uint32_t>(Extend(program ? ReadProgram(address, sz) : Read(address, sz), sz));
                    (i < 8 ? d[i] : a[i - 8]) = value;
                } else {
                    Write(address, sz, i < 8 ? d[i] : a[i - 8]);
                }
                address += kBytes[sz];
            }
            if (mode == 3) {
                a[reg] = address;
            }
            static constexpr uint8_t kToMemory[12] = {0, 0, 8, 0, 8, 12, 14, 12, 16, 0, 0, 0};
            static constexpr uint8_t kToRegisters[12] = {0, 0, 16, 12, 0, 20, 22, 20, 24, 20, 22, 0};
            // EC020 bases from m68k_in.lst (cpu2: to-memory 4, to-registers 8) + movem_cycle_table EA.
            static constexpr uint8_t kToMemory020[12] = {0, 0, 4, 4, 4, 8, 10, 8, 12, 0, 0, 0};
            static constexpr uint8_t kToRegisters020[12] = {0, 0, 8, 8, 8, 12, 14, 12, 16, 9, 11, 0};
            m_cycles += (ec020 ? (toRegisters ? kToRegisters020 : kToMemory020)[modeIndex]
                               : (toRegisters ? kToRegisters : kToMemory)[modeIndex]) +
                        count * (sz == 2 ? (ec020 ? 4 : 8) : 4);
            return;
        }
        case 0x4A00:
            if (size == 3) { // TAS
                const Operand target = Locate(mode, reg, 0);
                const uint32_t value = Load(target, 0);
                Logic(value, 0);
                Store(target, 0, value | 0x80);
                m_cycles += mode == 0 ? 4 : 10 + operandCycles(0);
            } else { // TST
                Logic(Load(Locate(mode, reg, size), size), size);
                m_cycles += 4 + operandCycles(size);
            }
            return;
        default: break;
        }
        Illegal(op, at);
        return;
    }
    case 0x5: {
        if (size == 3) {
            const unsigned cc = (op >> 8) & 15;
        if (mode == 1) { // DBcc: count down and branch until the condition holds or the count runs out
            const uint32_t base = pc;
            const int16_t displacement = static_cast<int16_t>(Fetch());
            // MAME's M68000 core cycle table (m68k_in.lst): DBcc costs 10 taken and 14 expired on a
            // 68000, 6 taken and 12 expired on a 68020 (its base is 6, plus m_cyc_dbcc_f_exp of 6).
            const unsigned takenCost = ec020 ? 6 : 10;
            const unsigned expiredCost = ec020 ? 12 : 14;
            if (Condition(cc)) {
                m_cycles += 12;
            } else {
                // Optimization: detect tight self-loop DBcc (displacement == -2, condition always false)
                // DBRA (cc=0xF) and DBF (cc=1) with displacement -2 are classic delay loop patterns
                // Fast-forward: remaining iterations = (current_count + 1)
                const bool constantFalseCondition = (cc == 0xF) || (cc == 1); // DBRA (never) or DBF (false)
                if (displacement == -2 && constantFalseCondition && (d[reg] & 0xFFFF) != 0xFFFF &&
                    !Gx4Hot().noDbraFast) {
                    uint32_t iterations = static_cast<uint16_t>(d[reg] & 0xFFFF) + 1;
                    // A real 68020 takes an interrupt between iterations: never run past this slice's end,
                    // so that the rest of the board (sound, DSP, timers) is seen in between.
                    if (budget > cycles + m_cycles) {
                        const uint32_t room = static_cast<uint32_t>((budget - cycles - m_cycles) / takenCost);
                        if (room < iterations) iterations = room ? room : 1;
                    }
                    const uint32_t left = (static_cast<uint16_t>(d[reg]) + 1) - iterations;
                    if (left == 0) {
                        m_cycles += (iterations - 1) * takenCost + expiredCost;
                        d[reg] = (d[reg] & 0xFFFF0000) | 0xFFFF;
                    } else {
                        m_cycles += iterations * takenCost;
                        d[reg] = (d[reg] & 0xFFFF0000) | static_cast<uint16_t>(left - 1);
                        pc = base + displacement;
                    }
                } else {
                    const uint16_t count = static_cast<uint16_t>(d[reg] - 1);
                    d[reg] = (d[reg] & 0xFFFF0000) | count;
                    if (count != 0xFFFF) {
                        pc = base + displacement;
                        m_cycles += takenCost;
                    } else {
                        m_cycles += expiredCost;
                    }
                }
            }
        } else { // Scc
                const bool set = Condition(cc);
                Store(Locate(mode, reg, 0), 0, set ? 0xFF : 0);
                m_cycles += mode == 0 ? (set ? 6 : 4) : 8 + operandCycles(0);
            }
            return;
        }
        // ADDQ, SUBQ
        const uint32_t value = reg2 ? reg2 : 8;
        if (mode == 1) {
            a[reg] += (op & 0x0100) ? 0u - value : value;
            m_cycles += 8;
            return;
        }
        const Operand target = Locate(mode, reg, size);
        const uint32_t before = Load(target, size);
        Store(target, size, (op & 0x0100) ? Sub(before, value, size, false, false) : Add(before, value, size, false, false));
        m_cycles += mode == 0 ? (size == 2 ? 8 : 4) : operandCycles(size) + (size == 2 || !(op & 0x0100) ? 12 : 8);
        return;
    }
    case 0x6: { // Bcc, BRA, BSR
        const uint32_t base = pc;
        const unsigned cc = (op >> 8) & 15;
        int32_t displacement = static_cast<int8_t>(op);
        bool wide = displacement == 0;
        if (wide) {
            displacement = static_cast<int16_t>(Fetch());
        } else if (displacement == -1) { // 68020 long form: 32-bit displacement follows
            displacement = static_cast<int32_t>(Fetch32());
            wide = true;
        }
        if (cc == 1) {
            Push32(pc);
            pc = base + displacement;
            m_cycles += 18;
        } else if (Condition(cc)) {
            pc = base + displacement;
            m_cycles += 10;
        } else {
            m_cycles += wide ? 12 : 8;
        }
        return;
    }
    case 0x7: // MOVEQ
        d[reg2] = static_cast<uint32_t>(static_cast<int8_t>(op));
        Logic(d[reg2], 2);
        m_cycles += 4;
        return;
    case 0x8:
    case 0xC: {
        const bool isAnd = (op >> 12) == 0xC;
        if (size == 3) { // DIVU, DIVS / MULU, MULS
            const uint32_t source = Load(Locate(mode, reg, 1), 1);
            const bool isSigned = op & 0x0100;
            if (isAnd) {
                if (isSigned) {
                    d[reg2] = static_cast<uint32_t>(static_cast<int16_t>(d[reg2]) * static_cast<int16_t>(source));
                    m_cycles += 38 + 2 * std::popcount(static_cast<uint16_t>(source ^ (source << 1)));
                } else {
                    d[reg2] = (d[reg2] & 0xFFFF) * source;
                    m_cycles += 38 + 2 * std::popcount(source);
                }
                Logic(d[reg2], 2);
                m_cycles += operandCycles(1);
                return;
            }
            if (source == 0) {
                Exception(5, pc, -1);
                flagN = flagZ = flagV = flagC = false;
                m_cycles += 42;
                return;
            }
            flagZ = flagC = false;
            if (isSigned) {
                const int32_t dividend = static_cast<int32_t>(d[reg2]);
                const int16_t divisor = static_cast<int16_t>(source);
                const int64_t quotient = static_cast<int64_t>(dividend) / divisor;
                const int64_t remainder = static_cast<int64_t>(dividend) % divisor;
                const uint32_t magnitude = static_cast<uint32_t>(dividend < 0 ? -static_cast<int64_t>(dividend) : dividend);
                const uint32_t limit = static_cast<uint32_t>(std::abs(static_cast<int32_t>(divisor))) << 16;
                if (magnitude >= limit && divisor != -0x8000) {
                    flagN = flagV = true;
                } else {
                    flagZ = quotient == 0;
                    flagV = quotient != static_cast<int16_t>(quotient);
                    if (flagV) {
                        flagN = true;
                    } else {
                        d[reg2] = static_cast<uint16_t>(quotient) | (static_cast<uint32_t>(static_cast<uint16_t>(remainder)) << 16);
                        flagN = quotient & 0x8000;
                    }
                }
                m_cycles += 158;
            } else {
                const uint32_t quotient = d[reg2] / source, remainder = d[reg2] % source;
                flagZ = quotient == 0;
                flagV = quotient > 0xFFFF;
                if (flagV) {
                    flagN = true;
                } else {
                    d[reg2] = quotient | (remainder << 16);
                    flagN = quotient & 0x8000;
                }
                m_cycles += 140;
            }
            m_cycles += operandCycles(1);
            return;
        }
        if ((op & 0x01F0) == 0x0100) { // SBCD / ABCD
            const bool memory = op & 8;
            Operand source{Kind::Data, reg}, target{Kind::Data, reg2};
            if (memory) {
                source = Locate(4, reg, 0);
                target = Locate(4, reg2, 0);
            }
            const uint32_t x = Load(source, 0), y = Load(target, 0);
            Store(target, 0, Bcd(isAnd, x, y));
            m_cycles += memory ? 18 : 6;
            return;
        }
        if (isAnd && (op & 0x0100) && (mode < 2) && size != 0) { // EXG
            if (size == 1) {
                uint32_t &x = mode == 0 ? d[reg2] : a[reg2], &y = mode == 0 ? d[reg] : a[reg];
                std::swap(x, y);
            } else {
                std::swap(d[reg2], a[reg]);
            }
            m_cycles += 6;
            return;
        }
        // OR, AND: into the data register, or from it into memory
        const Operand operand = Locate(mode, reg, size);
        const uint32_t value = Load(operand, size);
        const uint32_t result = isAnd ? (value & d[reg2]) : (value | d[reg2]);
        Logic(result, size);
        if (op & 0x0100) {
            Store(operand, size, result);
            m_cycles += operandCycles(size) + (size == 2 ? 12 : 8);
        } else {
            d[reg2] = (d[reg2] & ~kMask[size]) | (result & kMask[size]);
            m_cycles += operandCycles(size) + (size == 2 ? 6 : 4);
        }
        return;
    }
    case 0x9:
    case 0xD: {
        const bool isAdd = (op >> 12) == 0xD;
        if (size == 3) { // SUBA, ADDA
            const unsigned sz = (op & 0x0100) ? 2 : 1;
            const uint32_t value = static_cast<uint32_t>(Extend(Load(Locate(mode, reg, sz), sz), sz));
            a[reg2] = isAdd ? a[reg2] + value : a[reg2] - value;
            m_cycles += operandCycles(sz) + (sz == 2 ? 6 : 8);
            return;
        }
        if ((op & 0x0130) == 0x0100) { // SUBX, ADDX
            const bool memory = op & 8;
            Operand source{Kind::Data, reg}, target{Kind::Data, reg2};
            if (memory) {
                source = Locate(4, reg, size);
                target = Locate(4, reg2, size);
            }
            const uint32_t x = Load(source, size), y = Load(target, size);
            Store(target, size, isAdd ? Add(y, x, size, true, true) : Sub(y, x, size, true, true));
            m_cycles += memory ? (size == 2 ? 30 : 18) : (size == 2 ? 8 : isAdd ? 4 : 6);
            return;
        }
        const Operand operand = Locate(mode, reg, size);
        const uint32_t value = Load(operand, size);
        if (op & 0x0100) {
            Store(operand, size, isAdd ? Add(value, d[reg2], size, false, false) : Sub(value, d[reg2], size, false, false));
            m_cycles += operandCycles(size) + (size == 2 ? 12 : 8);
        } else {
            const uint32_t result = isAdd ? Add(d[reg2], value, size, false, false) : Sub(d[reg2], value, size, false, false);
            d[reg2] = (d[reg2] & ~kMask[size]) | result;
            m_cycles += operandCycles(size) + (size == 2 ? 6 : 4);
        }
        return;
    }
    case 0xB: {
        if (size == 3) { // CMPA
            const unsigned sz = (op & 0x0100) ? 2 : 1;
            const uint32_t value = static_cast<uint32_t>(Extend(Load(Locate(mode, reg, sz), sz), sz));
            Sub(a[reg2], value, 2, false, false, false);
            m_cycles += 6 + operandCycles(sz);
            return;
        }
        if (!(op & 0x0100)) { // CMP
            const uint32_t value = Load(Locate(mode, reg, size), size);
            Sub(d[reg2], value, size, false, false, false);
            m_cycles += operandCycles(size) + (size == 2 ? 6 : 4);
            return;
        }
        if (mode == 1) { // CMPM
            const uint32_t x = Load(Locate(3, reg, size), size);
            const uint32_t y = Load(Locate(3, reg2, size), size);
            Sub(y, x, size, false, false, false);
            m_cycles += size == 2 ? 20 : 12;
            return;
        }
        // EOR
        const Operand operand = Locate(mode, reg, size);
        const uint32_t result = Load(operand, size) ^ (d[reg2] & kMask[size]);
        Logic(result, size);
        Store(operand, size, result);
        m_cycles += operandCycles(size) + (size == 2 ? 12 : 8);
        return;
    }
    case 0xE: { // shifts and rotates
        const bool left = op & 0x0100;
        if (size == 3) { // of a word of memory, by one
            const Operand target = Locate(mode, reg, 1);
            Store(target, 1, Shift(reg2 & 3, left, Load(target, 1), 1, 1));
            m_cycles += 8 + operandCycles(1);
            return;
        }
        const unsigned count = (op & 0x0020) ? (d[reg2] & 63) : (reg2 ? reg2 : 8);
        const uint32_t result = Shift((op >> 3) & 3, left, d[reg], count, size);
        d[reg] = (d[reg] & ~kMask[size]) | result;
        m_cycles += (size == 2 ? 8 : 6) + 2 * count;
        return;
    }
    default: break;
    }
    Illegal(op, at);
}

void M68K::Serialize(Archive &ar) {
    // (a wait is kept as it is, so that keeping a state changes nothing: run-ahead keeps one every frame)
    ar.Mark(0x4D36384B);
    ar.Pod(d);
    ar.Pod(a);
    ar.Pod(otherSP);
    ar.Pod(vbr);
    ar.Pod(pc);
    ar.Pod(flagC);
    ar.Pod(flagV);
    ar.Pod(flagZ);
    ar.Pod(flagN);
    ar.Pod(flagX);
    ar.Pod(supervisor);
    ar.Pod(trace);
    ar.Pod(interruptMask);
    ar.Pod(stopped);
    ar.Pod(m_interruptLevel);
    ar.Pod(cycles);
    ar.Pod(waitCycles);
    ar.Pod(waitResume);
    ar.Pod(waitStack);
    ar.Pod(waitClears);
    ar.Pod(waitArmed);
}

} // namespace cps2recomp
