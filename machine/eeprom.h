// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// The board's settings memory: a 93C46 serial EEPROM, 64 words of 16 bits (a CPS-2's; a CPS-1 with QSound wires
// it as 128 bytes: eightBit), which the game talks to one bit at a time over three lines (select, clock, data in)
// and one back (data out).
#pragma once

#include <cstdint>

namespace cps2recomp {

class Archive;

extern uint32_t g_eepromPc;

class Eeprom {
public:
    uint16_t words[64];   // (with eightBit, byte n is the nth byte of this as it is in memory)
    bool changed = false; // (something was written since this was last cleared)
    bool eightBit = false; // (set by the machine for its board: not part of a save state)
    bool er5911 = false;   // (an 8-bit ER5911, whose command frame has two more address bits than the memory,
                           //  and whose opcode 3 is a write rather than an erase: not part of a save state)

    Eeprom();
    void SetLines(bool select, bool clock, bool dataIn);
    bool DataOut() const {
        return m_out;
    }
    bool Ready() const {
        return true; // ER5911 busy not emulated; sysreg bit 1 hardwired high in machine.cpp
    }
    bool Active() const {
        return m_select || m_reading >= 0 || m_writing != 0;
    }
    bool Selected() const { return m_select; }
    bool Reading() const { return m_reading >= 0; }
    int ReadingBitsLeft() const { return m_reading; }
    int DebugAddress() const { return m_address; }
    void Serialize(Archive &ar);

private:
    int Bits() const {
        return eightBit ? 8 : 16;
    }
    int AddressMask() const {
        return eightBit ? 127 : 63;
    }
    int CommandAddressBits() const {
        // (an ER5911's 8-bit command frame carries nine address bits, two more than the cell array needs)
        return er5911 ? 9 : (eightBit ? 7 : 6);
    }
    uint32_t Get(int at) const;
    void Set(int at, uint32_t value);
    bool m_select = false, m_clock = false;
    bool m_out = true;
    bool m_writable = false;
    bool m_started = false;   // the start bit has come
    uint32_t m_shift = 0;     // bits received since the start bit
    int m_count = 0;
    int m_reading = -1;       // bits left to send, or -1
    uint32_t m_sending = 0;
    int m_address = 0;
    int m_writing = 0; // 0: no; 1: one word; 2: every word
};

} // namespace cps2recomp
