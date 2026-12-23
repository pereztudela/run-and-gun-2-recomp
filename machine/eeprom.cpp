// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.

#include "eeprom.h"

#include "../runtime/state.h"

#include <cstdio>
#include <cstdlib>

namespace cps2recomp {

uint32_t g_eepromPc = 0;

static bool eepromDebug() {
    static const bool on = getenv("CPS2RECOMP_EEPROM_DEBUG") != nullptr;
    return on;
}

static bool eepromTrace() {
    static const bool on = getenv("CPS2RECOMP_RG_EEPROM_TRACE") != nullptr;
    return on;
}

uint32_t Eeprom::Get(int at) const {
    return eightBit ? reinterpret_cast<const uint8_t *>(words)[at & AddressMask()] : words[at & AddressMask()];
}
void Eeprom::Set(int at, uint32_t value) {
    if (eightBit) {
        reinterpret_cast<uint8_t *>(words)[at & AddressMask()] = static_cast<uint8_t>(value);
    } else {
        words[at & AddressMask()] = static_cast<uint16_t>(value);
    }
}

Eeprom::Eeprom() {
    for (auto &word : words) {
        word = 0xFFFF; // (erased)
    }
}

void Eeprom::SetLines(bool select, bool clock, bool dataIn) {
    const bool trace = eepromTrace();
    const bool dbg = eepromDebug();
    if (dbg) {
        fprintf(stderr, "EEPROM line @%06X: sel=%d clk=%d di=%d | started=%d count=%d shift=%03X reading=%d addr=%02X out=%d\n",
                g_eepromPc, select, clock, dataIn, m_started, m_count, m_shift, m_reading, m_address, m_out);
    }
    if (!select) {
        // Deselecting ends a command
        if (trace && m_select) {
            fprintf(stderr, "RG_EEPROM pc=%06X ev=CS_FALL prev_sel=%d clk=%d di=%d do=%d started=%d count=%d reading=%d addr=%02X\n",
                    g_eepromPc, m_select ? 1 : 0, clock ? 1 : 0, dataIn ? 1 : 0, m_out ? 1 : 0,
                    m_started ? 1 : 0, m_count, m_reading, m_address & 0xFF);
        }
        m_select = false;
        m_clock = clock;
        m_started = false;
        m_count = 0;
        m_shift = 0;
        m_reading = -1;
        m_writing = 0;
        m_out = true; // (ready)
        return;
    }
    const bool wasSelected = m_select;
    const bool rising = clock && !m_clock;
    if (trace && (!wasSelected || rising)) {
        // Log CS rise and clock rising edges; skip steady-state non-rising selected calls.
        fprintf(stderr, "RG_EEPROM pc=%06X ev=%s sel=%d clk=%d di=%d do=%d started=%d count=%d reading=%d addr=%02X shift=%03X\n",
                g_eepromPc,
                !wasSelected ? "CS_RISE" : "CLK_RISE",
                select ? 1 : 0, clock ? 1 : 0, dataIn ? 1 : 0, m_out ? 1 : 0,
                m_started ? 1 : 0, m_count, m_reading, m_address & 0xFF, m_shift & 0x7FFu);
    }
    m_select = true;
    m_clock = clock;
    if (!rising) {
        return;
    }
    if (m_reading >= 0) {
        // A read sends its sixteen bits (or eight), high bit first, and goes on to the next word
        if (m_reading == 0) {
            m_address = (m_address + 1) & AddressMask();
            m_sending = Get(m_address);
            m_reading = Bits();
            if (trace) {
                fprintf(stderr, "RG_EEPROM pc=%06X ev=READ_NEXT addr=%02X data=%02X\n",
                        g_eepromPc, m_address & 0xFF, m_sending & 0xFF);
            }
        }
        m_reading--;
        m_out = (m_sending >> m_reading) & 1;
        if (trace) {
            fprintf(stderr, "RG_EEPROM pc=%06X ev=READ_BIT addr=%02X bit=%d do=%d bits_left=%d data=%02X\n",
                    g_eepromPc, m_address & 0xFF, m_reading, m_out ? 1 : 0, m_reading, m_sending & 0xFF);
        }
        return;
    }
    if (!m_started) {
        m_started = dataIn;
        if (trace && dataIn) {
            fprintf(stderr, "RG_EEPROM pc=%06X ev=START_BIT\n", g_eepromPc);
        }
        return;
    }
    m_shift = (m_shift << 1) | (dataIn ? 1 : 0);
    m_count++;
    if (m_writing) {
        if (m_count == Bits()) {
            if (trace) {
                fprintf(stderr, "RG_EEPROM pc=%06X ev=WRITE_DATA addr=%02X data=%02X write_all=%d writable=%d\n",
                        g_eepromPc, m_address & 0xFF, m_shift & 0xFF, m_writing == 2 ? 1 : 0, m_writable ? 1 : 0);
            }
            if (m_writable) {
                if (m_writing == 2) {
                    for (int n = 0; n <= AddressMask(); n++) {
                        Set(n, m_shift);
                    }
                } else {
                    Set(m_address, m_shift);
                }
                changed = true;
            }
            m_writing = 0;
            m_started = false;
            m_count = 0;
            m_shift = 0;
        }
        return;
    }
    const int addressBits = CommandAddressBits();
    if (m_count < 2 + addressBits) {
        return;
    }
    // Two bits of command and the address bits (six or seven of a word, seven of bytes, nine on an ER5911)
    const unsigned command = (m_shift >> addressBits) & 3;
    m_address = static_cast<int>(m_shift) & ((1 << addressBits) - 1);
    if (dbg) {
        fprintf(stderr, "EEPROM CMD: command=%u addr=%02X shift=%03X writable=%d\n",
                command, m_address, m_shift, m_writable ? 1 : 0);
    }
    if (trace) {
        fprintf(stderr, "RG_EEPROM pc=%06X ev=CMD cmd=%u addr=%02X shift=%03X writable=%d\n",
                g_eepromPc, command, m_address & 0xFF, m_shift & 0x7FFu, m_writable ? 1 : 0);
    }
    m_count = 0;
    m_shift = 0;
    switch (command) {
    case 2: // read (a zero bit comes first)
        m_sending = Get(m_address);
        if (dbg) {
            fprintf(stderr, "EEPROM READ addr=%02X sending=%02X\n", m_address, m_sending & 0xFF);
        }
        if (trace) {
            fprintf(stderr, "RG_EEPROM pc=%06X ev=READ_START addr=%02X data=%02X bits=%d\n",
                    g_eepromPc, m_address & 0xFF, m_sending & 0xFF, Bits());
        }
        m_reading = Bits();
        m_out = false;
        break;
    case 1:
        m_writing = 1;
        if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=WRITE_START addr=%02X\n", g_eepromPc, m_address & 0xFF);
        break;
    case 3:
        if (er5911) {
            // (on an ER5911 opcode 3 is a write, not an erase)
            m_writing = 1;
            if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=WRITE_START_ER5911 addr=%02X\n", g_eepromPc, m_address & 0xFF);
        } else {
            // erase
            if (m_writable) {
                Set(m_address, 0xFFFF);
                changed = true;
            }
            if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=ERASE addr=%02X writable=%d\n", g_eepromPc, m_address & 0xFF, m_writable ? 1 : 0);
            m_started = false;
        }
        break;
    default:
        switch (m_address >> (addressBits - 2)) {
        case 0:
            m_writable = false;
            if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=EWDS\n", g_eepromPc);
            break;
        case 3:
            m_writable = true;
            if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=EWEN\n", g_eepromPc);
            break;
        case 1:
            // (write all: not present on an ER5911)
            if (!er5911) {
                m_writing = 2;
                if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=WRAL_START\n", g_eepromPc);
            } else if (trace) {
                fprintf(stderr, "RG_EEPROM pc=%06X ev=CMD_INVALID_ER5911 sub=%u\n", g_eepromPc, static_cast<unsigned>(m_address >> (addressBits - 2)));
            }
            break;
        default: // erase all
            if (m_writable) {
                for (auto &word : words) {
                    word = 0xFFFF;
                }
                changed = true;
            }
            if (trace) fprintf(stderr, "RG_EEPROM pc=%06X ev=ERAL writable=%d\n", g_eepromPc, m_writable ? 1 : 0);
            break;
        }
        if (!m_writing) {
            m_started = false;
        }
        break;
    }
}

void Eeprom::Serialize(Archive &ar) {
    ar.Mark(0x45455052);
    ar.Pod(words);
    ar.Pod(m_select);
    ar.Pod(m_clock);
    ar.Pod(m_out);
    ar.Pod(m_writable);
    ar.Pod(m_started);
    ar.Pod(m_shift);
    ar.Pod(m_count);
    ar.Pod(m_reading);
    ar.Pod(m_sending);
    ar.Pod(m_address);
    ar.Pod(m_writing);
}

} // namespace cps2recomp
