// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.

#include "machine.h"

#include "../runtime/state.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cps2recomp {

namespace {
    constexpr uint64_t kSoundInterruptPeriod = 32000; // Z80 cycles: 250 a second
    constexpr uint64_t kSoundClock = 8000000;

    // Diagnostico PSAC2 GX4 (CPS2RECOMP_GX4_PSAC_LAG / _FORCE): anillo de los ultimos 4 estados
    // vivos de lineRam/rozCtrl, escrito por GxType4LatchPsacShown y leido por GxType4ScreenUpdate.
    std::vector<uint8_t> g_gx4PsacRingLr[4];
    uint16_t g_gx4PsacRingCtrl[4][0x10];
    unsigned g_gx4PsacRingIdx = 0;

    inline uint16_t Word(const uint8_t *p) {
        return static_cast<uint16_t>((p[0] << 8) | p[1]);
    }
    // Diagnostico CPS2RECOMP_GX4_PSACWRITE=a,b: traza las escrituras de la CPU a la tabla de
    // lineas K053936 (E60000) y a sus registros de control (E00000) entre los fotogramas a y b.
    // Entorno leido una sola vez (regla: nada de getenv en ruta caliente).
    struct Gx4PsacWriteTraceCfg {
        bool on;
        unsigned long long first, last;
    };
    bool Gx4PsacWriteWanted(unsigned long long frame) {
        static const Gx4PsacWriteTraceCfg t = [] {
            Gx4PsacWriteTraceCfg r{false, 0, 0};
            if (const char *e = getenv("CPS2RECOMP_GX4_PSACWRITE")) {
                r.on = true;
                r.first = strtoull(e, nullptr, 10);
                const char *c = strchr(e, ',');
                r.last = c ? strtoull(c + 1, nullptr, 10) : r.first;
            }
            return r;
        }();
        return t.on && frame >= t.first && frame <= t.last;
    }
    inline void SetWord(uint8_t *p, uint16_t value) {
        p[0] = static_cast<uint8_t>(value >> 8);
        p[1] = static_cast<uint8_t>(value);
    }
    // One byte of the K054539s' sample ROM (the 247-a06/a07 files concatenated)
    inline uint8_t RomSample(const std::vector<uint8_t> &rom, uint32_t index) {
        return index < rom.size() ? rom[index] : 0;
    }
    struct K539Tables {
        double volume[256];
        double pan[15];
        K539Tables() {
            // 0 is full volume, 0x40 is -36 dB; the quarter keeps eight channels from clipping by default.
            for (int i = 0; i < 256; i++) {
                volume[i] = std::pow(10.0, (-36.0 * static_cast<double>(i) / 0x40) / 20.0) / 4.0;
            }
            for (int i = 0; i < 15; i++) {
                pan[i] = std::sqrt(static_cast<double>(i) / 14.0);
            }
        }
    };
    const K539Tables &K539VolumePan() {
        static const K539Tables tables;
        return tables;
    }
    void Unmapped(const char *what, uint32_t address, uint32_t pc) {
        static int reports = getenv("CPS2RECOMP_UNMAPPED") ? 200 : 0;
        if (reports > 0) {
            reports--;
            fprintf(stderr, "%s of %06X (pc %06X): nothing there\n", what, address, pc);
        }
    }
} // namespace

Machine::Machine(const RomSet &roms)
    : cpu(*this)
    , soundCpu(*this)
    , qsound(roms.samples.data(), roms.samples.size())
    , video(Video::Sources{})
    , ram(0x10000)
    , videoRam(0x30000)
    , objectRam(0x4000)
    , extraRam(0x4000)
    , m_roms(roms)
    , m_picture(static_cast<size_t>(Video::kMaxWidth) * Video::kHeight)
    , m_cps1(roms.board.cps1)
    , m_rungun(roms.board.rungun)
    , m_gxtype4(roms.board.gxtype4)
    , m_cyclesPerLine(roms.board.rungun ? kCpuCyclesPerLine
                        // (kCpuCyclesPerLine is at 16 MHz: GX Type 4's 68020 is at 24 MHz, so 1536 a line)
                        : roms.board.gxtype4 ? kCpuCyclesPerLine * roms.board.cpuClock / 16
                        : roms.board.cps1 ? kCps1CpuCyclesPerLine * roms.board.cpuClock / 12 : kCpuCyclesPerLine) {
    Video::Sources sources;
    sources.graphics = roms.graphics.data();
    sources.graphicsSize = roms.graphics.size();
    sources.videoRam = videoRam.data();
    sources.cpsA = cpsA;
    sources.cpsB = cpsB;
    sources.objectRegs = objectRegs;
    sources.board = roms.board;
    video = Video(sources);
    eeprom.eightBit = m_cps1 || m_rungun;
    eeprom.er5911 = m_rungun;
    if (m_gxtype4) {
        // Una 93C46 borrada lee todo a 1 (MAME: eepromser arranca igual); el juego escribe luego sus ajustes.
        for (uint16_t &w : eeprom.words) w = 0xFFFF;
    }
    std::copy(std::begin(roms.board.dip), std::end(roms.board.dip), dip);
    if (m_cps1 && !roms.board.qsound) {
        m_classic = std::make_unique<Cps1Sound>(roms.samples.data(), roms.samples.size());
        m_logClassic = getenv("CPS2RECOMP_SOUND_COMMANDS") != nullptr;
    }
    if (m_rungun) {
        // rng_interrupt (MAME): sprite_dma_trigger + IRQ5 (IRQ5 already handled below)
        // (Run&Gun's board: its own memory, all of it word-wide, each plane with the two banks the video mux
        // switches between: sysreg bit 7)
        m_rg.ram.resize(0x20000);       // 0x380000-0x39FFFF work RAM
        m_rg.palette.resize(0x1000);    // 0x300000-0x3007FF palette, two banks of 0x400 words
        m_rg.displayPalette.resize(0x800); // the first palette device, which the single screen always shows
        m_rg.spriteRam.resize(0x4000);  // 0x600000-0x601FFF object RAM, two banks
        m_rg.k055673Ram.resize(0x1000); // K055673 internal sprite RAM (filled by DMA)
        m_rg.psacRam.resize(0x200000);  // 0x6C0000-0x6CFFFF the PSAC2's, two banks of 0x80000 words
        m_rg.lineRam.resize(0x800);     // 0x700000-0x7007FF the '936's line control
        m_rg.ttlRam.resize(0x4000);     // 0x740000-0x741FFF the text plane's, two banks of 0x1000 words
        m_rg.framebuffer.resize(512 * 264, 0);
        m_rg.spritePri.resize(512 * 264, 0);
        // LoadRomSet reads these with the rest of the set (folder or zip), so the picture does not depend on the
        // process's working directory (which a double click sets to the EXE's folder).
        m_rg.ttlRom = roms.rungunTtl;
        m_rg.rozGfx = roms.rungunZoom;
        m_rg.spriteGfx = roms.rungunSprites;
        rungunFx.LoadFromEnv();
    }
    if (m_gxtype4) {
        // GX505 Type 4 (Run and Gun 2): 68EC020 @ 24 MHz main + 68000 @ 8 MHz sound
        // Work RAM: 0xC00000-0xC1FFFF (128 KB) + 0xF00000-0xF07FFF (32 KB) = 160 KB
        m_gx4.workRam.resize(0x28000);
        // Sprite RAM: 0xD20000-0xD23FFF (16 KB for K053247, 256 sprites x 4 words x 2 banks)
        m_gx4.spriteRam.resize(0x4000);
        // Tilemap RAM window: 0xDA0000-0xDA3FFF (8 KB, banked by D40033)
        m_gx4.tilemapRam.resize(0x22000);
        // PSAC2 tilemap RAM: 0xF00000-0xF07FFF (32 KB), two banks of 32 KB selected by E40000 bit 4
        m_gx4.psacRam.resize(0x10000);
        // Line RAM: 0xE60000
        m_gx4.lineRam.resize(0x1000);
        m_gx4.d900Ram.resize(0x8000);
        // Palettes: 0xE80000 (main), 0xEA0000 (sub) - 8 KB each (1024 entries x 2 words)
        m_gx4.paletteMain.resize(0x8000);
        m_gx4.paletteSub.resize(0x8000);
        // EEPROM 93C46: 128 x 16-bit = 256 bytes
        m_gx4.eepromData93C46.resize(256, 0);
        // Sound CPU RAM: 0x100000 (64 KB)
        m_gx4.soundRam.resize(0x10000);
        // Sound program (from ROM)
        m_gx4.soundProgram = roms.soundProgram;
        // K053936 graphics (from gxtype4Psac ROM)
        m_gx4.rozGfx = roms.gxtype4Psac;
        // Debug framebuffer (288x224 for single screen)
        m_gx4.framebuffer.resize(288 * 224, 0xFF000000);
        // Initialize palette to rainbow (like MAME)
        for (unsigned i = 0; i < 1024; ++i) {
            const uint16_t w = static_cast<uint16_t>(((i & 1) ? 0x001F : 0) |
                                                     ((i & 2) ? 0x03E0 : 0) |
                                                     ((i & 4) ? 0x7C00 : 0));
            SetWord(&m_gx4.paletteMain[i * 2], w);
            SetWord(&m_gx4.paletteSub[i * 2], w);
        }
        // Copy DIP switches from board config
        std::copy(std::begin(roms.board.dip), std::end(roms.board.dip), m_gx4.dip);
        // The sound 68000: its program (0x40000 bytes, the two byte-wide ROMs interleaved) and 64 KB of RAM
        if (m_gx4.soundProgram.size() < 0x40000) {
            fprintf(stderr, "rungun2: the sound program is %u bytes, not the 0x40000 the sound CPU reads\n",
                    static_cast<unsigned>(m_gx4.soundProgram.size()));
        }
        sound68kBus = std::make_unique<Sound68kBus>(*this);
        sound68k = std::make_unique<M68K>(*sound68kBus);
        m_gx4.soundCyclesPerLine = kSoundCyclesPerLine; // 8 MHz against the same 262 lines: 512 a line
        // The TMS57002 DASP: 12 MHz host side (MAME: MASTER_CLOCK/2) with 256 KB of data RAM
        m_gx4.daspRam.assign(0x40000, 0);
        m_gx4.dasp = std::make_unique<Tms57002>(*this);
    }
    if (const char *layers = getenv("CPS2RECOMP_LAYERS")) {
        video.layerMask = static_cast<unsigned>(strtoul(layers, nullptr, 0)); // (bit 0 objects, 1-3 scroll screens)
    }
    cpu.ram = ram.data();
    cpu.video = videoRam.data();
    cpu.videoSize = static_cast<uint32_t>(videoRam.size());
    nativeVideo.videoRam = videoRam.data();
    nativeVideo.paletteControl = roms.board.paletteControl;
    nativeVideo.layerControl = roms.board.layerControl;
    nativeVideo.cps1Masks = m_cps1 ? m_roms.board.priority : nullptr;
    if (m_cps1) {
        nativeVideo.SetCps1(m_roms.board.enable);
        // (its graphics mapper as a table, for the picture from the records and the GPU's)
        if (!MakeGfxTable(m_roms.board, m_gfxTable)) {
            fprintf(stderr, "game.cfg's gfx_map: a range that is not whole steps of %X: the picture from the records has no map\n",
                    GfxTable::kStep);
        }
        nativeVideo.SetGfx(&m_gfxTable);
    }
    nativeVideo.SetGraphics(roms.graphics.data(), roms.graphics.size());
    cpu.nativeVideo = &nativeVideo;
    cpu.rom = roms.program.data();
    cpu.ec020 = m_gxtype4; // the GX505's main CPU is a 68EC020 (the sound one stays a plain 68000)
    cpu.opcodes = roms.opcodes.data();
    cpu.romSize = static_cast<uint32_t>(roms.program.size());
    if (SoundDriver::Knows(roms.soundProgram)) {
        soundDriver = std::make_unique<SoundDriver>(roms.soundProgram, soundRam, [this](uint8_t reg, uint16_t data, uint32_t gap) {
            if (soundSide == SoundSide::Check) {
                m_driverWrites.push_back({reg, data, 0, gap});
                return;
            }
            if (m_chipQueue.empty()) {
                m_chipNext = std::max(soundCpu.cycles, m_chipLast) + gap;
            }
            m_chipQueue.push_back({reg, data, 0, gap});
        });
    }
    if (getenv("CPS2RECOMP_SOUND_GAPS")) {
        m_gapStats = std::make_unique<std::map<uint16_t, GapStat>>();
    }
    Reset();
}

// Run&Gun's board state: everything the 68000/Z80 can reach that is not in the generic CPS-2 RAM, plus the
// K054539 rendering cursor. Extracted from Reset() so an old save state (which has none of it) can start clean
// without rewinding the CPUs that the state did restore.
void Machine::ResetRungun() {
    if (!m_rungun) {
        return;
    }
    std::fill(m_rg.ram.begin(), m_rg.ram.end(), 0);
    std::fill(m_rg.palette.begin(), m_rg.palette.end(), 0);
    // MAME's palette_device::allocate_palette() starts every pen at rgbexpand<1,1,1>(index,0,1,2):
    // one bit per channel, so the self-test's VRAM pattern shows the classic 8-colour rainbow until the
    // game writes the palette. This is the palette device, not the (zeroed) palette RAM the CPU reads back.
    for (unsigned i = 0; i < 1024; ++i) {
        const uint16_t w = static_cast<uint16_t>(((i & 1) ? 0x001F : 0) |
                                                 ((i & 2) ? 0x03E0 : 0) |
                                                 ((i & 4) ? 0x7C00 : 0));
        SetWord(&m_rg.displayPalette[i * 2], w);
    }
    std::fill(m_rg.spriteRam.begin(), m_rg.spriteRam.end(), 0);
    std::fill(m_rg.psacRam.begin(), m_rg.psacRam.end(), 0);
    std::fill(m_rg.lineRam.begin(), m_rg.lineRam.end(), 0);
    std::fill(m_rg.ttlRam.begin(), m_rg.ttlRam.end(), 0);
    memset(m_rg.sysReg, 0, sizeof(m_rg.sysReg));
    memset(m_rg.ccu, 0, sizeof(m_rg.ccu));
    memset(m_rg.k054321, 0, sizeof(m_rg.k054321));
    m_rg.k054321Active = 0;
    m_rg.k054321Volume = 0;
    memset(m_rg.spriteCtrl, 0, sizeof(m_rg.spriteCtrl));
    memset(m_rg.rozCtrl, 0, sizeof(m_rg.rozCtrl));
    memset(m_rg.k539Regs, 0, sizeof(m_rg.k539Regs));
    memset(m_rg.k539LocalRam, 0, sizeof(m_rg.k539LocalRam));
    memset(m_rg.k539PosLatch, 0, sizeof(m_rg.k539PosLatch));
    memset(m_rg.k539Ram, 0, sizeof(m_rg.k539Ram));
    m_rg.k539ReverbPos[0] = m_rg.k539ReverbPos[1] = 0;
    memset(m_rg.k539TimerAt, 0, sizeof(m_rg.k539TimerAt));
    memset(m_rg.k539TimerPeriod, 0, sizeof(m_rg.k539TimerPeriod));
    memset(m_rg.k539TimerState, 0, sizeof(m_rg.k539TimerState));
    memset(m_rg.k539RomAddr, 0, sizeof(m_rg.k539RomAddr));
    memset(m_rg.k539CurPtr, 0, sizeof(m_rg.k539CurPtr));
    m_rg.soundCtrl = 0;
    m_rg.nmiClk = false;
    m_rg.nmiLine = false;
    m_rg.soundIrq = 0;
    m_rg.irq5Enable = false; // (the game enables sysreg bit 10 once its self-test is done)
    m_rg.singleScreen = false;
    m_rg.videoMuxBank = 0;
    m_rg.rozRomBase = 0;
    m_rg.int1Pending = false;
    m_rg.int2Pending = false;
    m_rg.int1Line = 224;
    m_rg.k053252RegA = 0;
    m_rg.clearTableNext = false;
    for (int chip = 0; chip < 2; ++chip) {
        for (int ch = 0; ch < 8; ++ch) {
            m_rg.k54539Ch[chip][ch].pos = 0xFFFFFFFF;
            m_rg.k54539Ch[chip][ch].pfrac = 0;
            m_rg.k54539Ch[chip][ch].val = 0;
            m_rg.k54539Ch[chip][ch].pval = 0;
        }
    }
    std::fill(m_rg.framebuffer.begin(), m_rg.framebuffer.end(), 0);
    std::fill(m_rg.spritePri.begin(), m_rg.spritePri.end(), 0);
    memset(rungunSoundRam, 0, sizeof(rungunSoundRam));
    m_rungunSampleCredit = 0;
    m_rungunAudioSamples = 0;
    m_rungunFrameStartSamples = 0;
    m_rungunFrameStartCycles = 0;
    m_rungunFrameSamples = 0;
    audio.clear();
}

void Machine::ResetGxType4() {
    if (!m_gxtype4) return;
    std::fill(m_gx4.workRam.begin(), m_gx4.workRam.end(), 0);
    std::fill(m_gx4.spriteRam.begin(), m_gx4.spriteRam.end(), 0);
    std::fill(m_gx4.tilemapRam.begin(), m_gx4.tilemapRam.end(), 0);
    m_gx4.k056832Page = 0;
    std::fill(m_gx4.psacRam.begin(), m_gx4.psacRam.end(), 0);
    std::fill(m_gx4.lineRam.begin(), m_gx4.lineRam.end(), 0);
    std::fill(m_gx4.paletteMain.begin(), m_gx4.paletteMain.end(), 0);
    std::fill(m_gx4.paletteSub.begin(), m_gx4.paletteSub.end(), 0);
    // Re-init palette to rainbow
    for (unsigned i = 0; i < 1024; ++i) {
        const uint16_t w = static_cast<uint16_t>(((i & 1) ? 0x001F : 0) |
                                                 ((i & 2) ? 0x03E0 : 0) |
                                                 ((i & 4) ? 0x7C00 : 0));
        SetWord(&m_gx4.paletteMain[i * 2], w);
        SetWord(&m_gx4.paletteSub[i * 2], w);
    }
    memset(m_gx4.k056832Regs, 0, sizeof(m_gx4.k056832Regs));
    memset(m_gx4.k056832Banks, 0, sizeof(m_gx4.k056832Banks));
    memset(m_gx4.spriteCtrl, 0, sizeof(m_gx4.spriteCtrl));
    memset(m_gx4.spriteRegs, 0, sizeof(m_gx4.spriteRegs));
    memset(m_gx4.spriteRegsDisplay, 0, sizeof(m_gx4.spriteRegsDisplay));
    memset(m_gx4.spriteRegsPrev, 0, sizeof(m_gx4.spriteRegsPrev));
    m_gx4.spriteBankPendValid = false;
    memset(m_gx4.ccu, 0, sizeof(m_gx4.ccu));
    m_gx4.int1Pending = false;
    m_gx4.int2Pending = false;
    m_gx4.int1Line = 224;
    m_gx4.ccuRegA = 0;
    memset(m_gx4.mixerRegs, 0, sizeof(m_gx4.mixerRegs));
    memset(m_gx4.mixerRegsShown, 0, sizeof(m_gx4.mixerRegsShown));
    memset(m_gx4.alphaRegs, 0, sizeof(m_gx4.alphaRegs));
    memset(m_gx4.miracHostToSnd, 0, sizeof(m_gx4.miracHostToSnd));
    memset(m_gx4.miracSndToHost, 0, sizeof(m_gx4.miracSndToHost));
    m_gx4.miracIntEnabled = false;
    m_gx4.miracIntPending = false;
    m_gx4.eepromCtrl = 0;
    m_gx4.wrport1_0 = 0;
    m_gx4.wrport1_1 = 0;
    m_gx4.syncen = 0;
    // MAME's m_gx_rdport1_3 starts at 0xFC (konamigx reset): the status byte read at 0xD5A003, where bit 1 is the
    // object DMA busy flag and bit 7 the OBJINT-REQ flag.
    m_gx4.rdport1_3 = 0xFC;
    m_gx4.wrport2 = 0;
    m_gx4.int3Pending = false;
    m_gx4.dmaActive = false;
    m_gx4.dmaEndCycle = 0;
    m_gx4.eepromData = 0;
    // (la EEPROM conserva sus ajustes entre resets, como en la placa: no se limpia aqui)
    // DIP switches preserved from board config (not cleared on reset)
    m_gx4.inputs[0] = 0xFFFF;                          // active-low: nothing pressed
    m_gx4.inputs[1] = 0xFF00;                          // (its bits 16-23 are not wired: MAME reads them 0)
    m_gx4.frameFlag = 0;
    memset(m_gx4.rozCtrl, 0, sizeof(m_gx4.rozCtrl));
    m_gx4.rozRomBase = 0;
    m_gx4.psacBank = 0;
    m_gx4.psacBankShown = 0;
    std::fill(m_gx4.soundRam.begin(), m_gx4.soundRam.end(), 0);
    m_gx4.soundCtrl = 0;
    m_gx4.soundRunning = false;
    m_gx4.soundCycles = 0;
    memset(m_gx4.k539Regs, 0, sizeof(m_gx4.k539Regs));
    memset(m_gx4.k539LocalRam, 0, sizeof(m_gx4.k539LocalRam));
    memset(m_gx4.k539PosLatch, 0, sizeof(m_gx4.k539PosLatch));
    memset(m_gx4.k539Ram, 0, sizeof(m_gx4.k539Ram));
    m_gx4.k539ReverbPos[0] = m_gx4.k539ReverbPos[1] = 0;
    for (int c = 0; c < 2; c++) {
        for (int ch = 0; ch < 8; ch++) m_gx4.k54539Ch[c][ch] = K54539Ch{};
    }
    m_rungunAudioSamples = 0;
    m_rungunSampleCredit = 0.0;
    memset(m_gx4.k539TimerAt, 0, sizeof(m_gx4.k539TimerAt));
    memset(m_gx4.k539TimerPeriod, 0, sizeof(m_gx4.k539TimerPeriod));
    memset(m_gx4.k539TimerState, 0, sizeof(m_gx4.k539TimerState));
    memset(m_gx4.k539RomAddr, 0, sizeof(m_gx4.k539RomAddr));
    memset(m_gx4.k539CurPtr, 0, sizeof(m_gx4.k539CurPtr));
    m_gx4.daspControl = 0;
    m_gx4.daspRanFor = 0;
    if (m_gx4.dasp) m_gx4.dasp->Reset();
    m_gx4.protOpcode = 0xFFFFFFFF;
    m_gx4.protParam = 0;
    m_gx4.protClk = 0;
    m_gx4.irq4Pending = false;
    m_gx4.irq4Enabled = false;
    m_gx4.frame = 0;
    m_gx4.scanline = 0;
    std::fill(m_gx4.framebuffer.begin(), m_gx4.framebuffer.end(), 0xFF000000);
}

void Machine::Reset() {
    std::fill(ram.begin(), ram.end(), 0);
    std::fill(videoRam.begin(), videoRam.end(), 0);
    std::fill(objectRam.begin(), objectRam.end(), 0);
    std::fill(extraRam.begin(), extraRam.end(), 0);
    std::fill(scrollFromExtra.begin(), scrollFromExtra.end(), 0);
    memset(soundRam, 0, sizeof(soundRam));
    memset(soundRam2, 0, sizeof(soundRam2));
    soundtrack.Reset();
    memset(cpsA, 0, sizeof(cpsA));
    memset(cpsB, 0, sizeof(cpsB));
    memset(objectRegs, 0, sizeof(objectRegs));
    ResetRungun();
    ResetGxType4();
    ResetSound68k();
    // (where the video chip's memory areas are until the game says)
    cpsA[0] = 0x9200;
    cpsA[1] = 0x9000;
    cpsA[2] = 0x9040;
    cpsA[3] = 0x9080;
    cpsA[4] = 0x9100;
    nativeVideo.Reset(cpsA, cpsB, objectRegs); // (the game's side starts where the board does)
    m_line = 0;
    m_lineStart = 0;
    cpu.cycles = 0;
    m_blankInterrupt = m_rasterInterrupt = false;
    m_rasterCounter[0] = m_rasterCounter[1] = m_rasterCounter[2] = 0;
    m_rasterReload[0] = m_rasterReload[1] = 0x1FF;
    m_rasterReload[2] = 0;
    m_objectBank = 0;
    m_soundRunning = false;
    m_soundBank = 0;
    m_soundTime = 0;
    m_soundInterruptAt = kSoundInterruptPeriod;
    m_sampleCount = 0;
    m_sampleAt = kSoundClock / QSound::kSampleRate;
    m_rungunSampleCredit = 0;
    m_rungunAudioSamples = 0;
    m_rungunFrameStartSamples = 0;
    m_rungunFrameStartCycles = 0;
    m_rungunFrameSamples = 0;
    soundCpu.cycles = 0;
    frame = 0;
    audio.clear();
    video.Reset();
    qsound.Reset();
    soundCpu.Reset();
    if (extraSound) {
        extraSound->Reset();
    }
    cpu.Reset(true);
    if (m_cps1) {
        // (a CPS-1's Z80 is never held: it runs from the start, the classic CPS-1's on its own chips)
        m_soundRunning = true;
        if (m_classic) {
            m_classic->Reset();
            memset(m_classicRam, 0, sizeof(m_classicRam));
            memset(m_latch, 0, sizeof(m_latch));
            m_classicFraction = 0;
            soundCpu.SetInterruptLine(false);
        }
        if (m_roms.board.qsound && soundDriver && soundSide != SoundSide::Z80) {
            soundDriver->shadow = soundSide == SoundSide::Check;
            soundDriver->Reset();
        }
    }
}

// --- time ---

void Machine::UpdateInterruptLevel() {
    // The two interrupt sources drive two of the CPU's three level lines: together they read as level 6
    cpu.SetInterruptLevel(static_cast<uint8_t>((m_blankInterrupt ? 2 : 0) | (m_rasterInterrupt ? 4 : 0)));
}

void Machine::InterruptAck(unsigned level) {
    if (m_rungun) {
        cpu.SetInterruptLevel(0);
        return;
    }
    if (m_gxtype4) {
        // The 68020's acknowledge clears the asserted line (MAME's HOLD_LINE): drop only the level taken, and
        // let the other pending GX sources (they can nest) keep their levels. The handlers themselves then
        // acknowledge in the board's own way (CCU writes for IRQ1/2, wrport1_1 bits for IRQ3/4).
        if (level == 1) m_gx4.int1Pending = false;
        else if (level == 2) m_gx4.int2Pending = false;
        else if (level == 3) m_gx4.int3Pending = false;
        else if (level == 4) m_gx4.irq4Pending = false;
        UpdateMainInterrupts();
        return;
    }
    m_blankInterrupt = m_rasterInterrupt = false;
    UpdateInterruptLevel();
}

void Machine::RunFrame() {
    // (the picture's width is the frame's: what is asked for while it runs is for the next)
    // (for tools: CPS2RECOMP_WIDE=n draws n more columns on each side whatever the game's sources ask, to see
    // what a game has beyond its picture's edges)
    static const char *const forced = getenv("CPS2RECOMP_WIDE");
    if (forced) {
        video.wide.side = atoi(forced);
    }
    video.wide.side = std::clamp(video.wide.side, 0, static_cast<int>(Video::kMaxSide));
    // Run&Gun's screen shows 416 columns (or 512 in real 16:9 line mode: 64+384+64 = exact 16:9 PAR), not the 384 of a CPS-2's.
    const bool rgWideNow = RungunWideActive();
    m_pictureWidth = m_rungun ? (rgWideNow ? rungun_fx::kWideWidth : 416) : m_gxtype4 ? (gx4Wide169 ? 512 : 384) : video.Width();
    if (m_rungun) {
        const size_t needed = static_cast<size_t>(m_pictureWidth) * Video::kHeight;
        if (m_picture.size() < needed) {
            m_picture.resize(needed, 0xFF000000u);
        }
        if (rungun_fx::g_wideCulling != rgWideNow) {
            rungun_fx::g_wideCulling = rgWideNow;
            // Keep interpreter ROM bytes in sync with native_002.cpp for 68000 side-crowd culling.
            const uint16_t negLim = rgWideNow ? 0xFEE0u : 0xFF41u;
            const uint16_t posLim = rgWideNow ? 0x0120u : 0x00BFu;
            static constexpr uint32_t kNegOffs[] = {0xD774u, 0xD908u, 0xDA46u};
            static constexpr uint32_t kPosOffs[] = {0xD784u, 0xD918u, 0xDA56u};
            for (uint32_t off : kNegOffs) {
                if (off + 1 < m_roms.program.size()) SetWord(const_cast<uint8_t *>(&m_roms.program[off]), negLim);
            }
            for (uint32_t off : kPosOffs) {
                if (off + 1 < m_roms.program.size()) SetWord(const_cast<uint8_t *>(&m_roms.program[off]), posLim);
            }
        }
    }
    // (the panel drawn apart for the zoom: Unpanelled; not over a picture the game's sources put together with marks of
    // their own, nor while the records are checked against the board's lines)
    // (the panel's objects told from the rest when the object list is taken, at the end of the frame before, which is when
    // the records' renderer notes each object's marks: native_render.h; unless the game's sources tell them themselves)
    if (panel.object && !video.panelObject) {
        video.panelObject = m_panelMarks = panel.object;
    } else if (!panel.object && m_panelMarks) {
        if (video.panelObject == m_panelMarks) {
            video.panelObject = nullptr;
        }
        m_panelMarks = nullptr;
    }
    m_panelDrawing = panel.object && drawing && !video.markObjects && !video.markLayers && !video.markFront && !video.layerProbe &&
                     !nativeVideo.checking;
    if (m_panelDrawing && m_unpanelled.size() != m_picture.size()) {
        m_unpanelled.assign(m_picture.size(), 0);
        m_panelPixels.assign(m_picture.size(), 0);
    }
    if (m_rungun) {
        // Decide the frame's audio length here, before any Z80 write can flush part of it. Writes use the same
        // frame start to place themselves at the right sample; GenerateK054539Audio() finishes the remainder.
        m_rungunSampleCredit += 48000.0 / kFramesPerSecond;
        m_rungunFrameSamples = static_cast<int>(m_rungunSampleCredit);
        m_rungunSampleCredit -= m_rungunFrameSamples;
        m_rungunFrameStartSamples = m_rungunAudioSamples;
        m_rungunFrameStartCycles = soundCpu.cycles;
    }
    if (m_gxtype4) {
        // GX Type 4: 2x K054539 @ 48 kHz
        m_rungunSampleCredit += 48000.0 / kFramesPerSecond;
        m_rungunFrameSamples = static_cast<int>(m_rungunSampleCredit);
        m_rungunSampleCredit -= m_rungunFrameSamples;
        m_rungunFrameStartSamples = m_rungunAudioSamples;
        m_rungunFrameStartCycles = sound68k ? sound68k->cycles : 0;
    }
    
    if (m_gxtype4 && Gx4Hot().trace) {
        const std::vector<uint8_t> &sram = m_gx4.soundRam;
        uint32_t sptr = 0, s3c00 = 0;
        uint8_t s230a = 0, s238c = 0, s2340 = 0, s2342 = 0;
        if (sram.size() > 0x4000) {
            sptr = (uint32_t(sram[0x233C]) << 24) | (uint32_t(sram[0x233D]) << 16) |
                   (uint32_t(sram[0x233E]) << 8) | sram[0x233F];
            s3c00 = (uint32_t(sram[0x3C00]) << 24) | (uint32_t(sram[0x3C01]) << 16) |
                    (uint32_t(sram[0x3C02]) << 8) | sram[0x3C03];
            s230a = sram[0x230A];
            s238c = sram[0x238C];
            s2340 = sram[0x2340];
            s2342 = sram[0x2342];
        }
        fprintf(stderr, "GX4 frame=%llu pc=%06X a0=%08X a1=%08X d7=%08X scanline=%d irq4=%d sndrun=%d sndpc=%06X sndcyc=%llu mirac=%02X/%02X ctrl=%02X sptr=%08X s3c00=%08X s30a=%02X s38c=%02X s340=%02X s342=%02X ssr=%04X dsp=%02X/%03X t27=%02X obj=%02X/%02X base=%08X\n",
                frame, cpu.pc, cpu.a[0], cpu.a[1], cpu.d[7], m_gx4.scanline, m_gx4.irq4Pending ? 1 : 0,
                m_gx4.soundRunning ? 1 : 0, sound68k ? sound68k->pc : 0,
                static_cast<unsigned long long>(m_gx4.soundCycles),
                m_gx4.miracSndToHost[0], m_gx4.miracSndToHost[1], m_gx4.soundCtrl,
                sptr, s3c00, s230a, s238c, s2340, s2342, sound68k ? sound68k->SR() : 0,
                m_gx4.dasp ? m_gx4.dasp->Pc() : 0, m_gx4.dasp ? m_gx4.dasp->Sti() : 0,
                m_gx4.workRam.size() > 0x137A8
                    ? [&]() -> unsigned {
                          uint32_t a0 = (uint32_t(m_gx4.workRam[0x12F60]) << 24) | (uint32_t(m_gx4.workRam[0x12F61]) << 16) |
                                        (uint32_t(m_gx4.workRam[0x12F62]) << 8) | m_gx4.workRam[0x12F63];
                          const uint32_t at = a0 + 0x27A8;
                          if (at < 0xC00000 || at >= 0xC20000) return 0xFF;
                          return m_gx4.workRam[at - 0xC00000];
                      }()
                    : 0,
                m_gx4.workRam.size() > 0x3001 ? m_gx4.workRam[0x2000] : 0,
                m_gx4.workRam.size() > 0x3001 ? m_gx4.workRam[0x3001] : 0,
                m_gx4.workRam.size() > 0x12F53
                    ? (uint32_t(m_gx4.workRam[0x12F50]) << 24) | (uint32_t(m_gx4.workRam[0x12F51]) << 16) |
                          (uint32_t(m_gx4.workRam[0x12F52]) << 8) | m_gx4.workRam[0x12F53]
                    : 0);
        if (m_gx4.workRam.size() > 0x12F63) {
            const uint32_t a0 = (uint32_t(m_gx4.workRam[0x12F60]) << 24) | (uint32_t(m_gx4.workRam[0x12F61]) << 16) |
                                (uint32_t(m_gx4.workRam[0x12F62]) << 8) | m_gx4.workRam[0x12F63];
            auto rb = [&](uint32_t at) -> unsigned {
                if (at < 0xC00000 || at >= 0xC20000) return 0xEE;
                return m_gx4.workRam[at - 0xC00000];
            };
            fprintf(stderr, "GX4 task a0=%08X st=%02X/%02X/%02X/%02X w22=%02X%02X w24=%02X%02X c3a=%02X c316=%02X in=%04X %04X %04X %04X %04X %04X port=%04X %04X %04X in1=%08X in2=%08X b17=%02X b18=%02X b1a=%02X b1b=%02X s37=%02X/%02X s137=%02X/%02X hdr=%02X hdr2=%02X\n",
                    a0, rb(a0 + 0x2700), rb(a0 + 0x2701), rb(a0 + 0x2702), rb(a0 + 0x2703), rb(a0 + 0x2722), rb(a0 + 0x2723), rb(a0 + 0x2724),
                    rb(a0 + 0x2725), rb(0xC1003A), rb(0xC10316),
                    (rb(0xC1000C) << 8) | rb(0xC1000D), (rb(0xC1000E) << 8) | rb(0xC1000F),
                    (rb(0xC10010) << 8) | rb(0xC10011), (rb(0xC10012) << 8) | rb(0xC10013),
                    (rb(0xC10014) << 8) | rb(0xC10015), (rb(0xC10018) << 8) | rb(0xC10019),
                    Read16(0xD5C000), Read16(0xD5E000), Read16(0xD5A000),
                    (rb(0xC12F90) << 24) | (rb(0xC12F91) << 16) | (rb(0xC12F92) << 8) | rb(0xC12F93),
                    (rb(0xC12F94) << 24) | (rb(0xC12F95) << 16) | (rb(0xC12F96) << 8) | rb(0xC12F97),
                    rb(((rb(0xC12F90) << 24) | (rb(0xC12F91) << 16) | (rb(0xC12F92) << 8) | rb(0xC12F93)) + 0x17),
                    rb(((rb(0xC12F90) << 24) | (rb(0xC12F91) << 16) | (rb(0xC12F92) << 8) | rb(0xC12F93)) + 0x18),
                    rb(((rb(0xC12F90) << 24) | (rb(0xC12F91) << 16) | (rb(0xC12F92) << 8) | rb(0xC12F93)) + 0x1A),
                    rb(((rb(0xC12F90) << 24) | (rb(0xC12F91) << 16) | (rb(0xC12F92) << 8) | rb(0xC12F93)) + 0x1B),
                    rb(0xC03700), rb(0xC03701), rb(0xC13700), rb(0xC13701), rb(0xC01000), rb(0xC01002));
        }
        if (frame % 200 == 0) cpu.DumpPcRing();
        if (getenv("CPS2RECOMP_GX4_ROMDUMP") && frame == 200) {
            // Lecturas por el camino real de la CPU (M68K::Read -> M68KBus) frente a la ROM.
            const uint32_t base = 0x4CCAEE, end = 0x4CCB40;
            for (uint32_t a = base; a < end; a++)
                fprintf(stderr, "GX4 romdump B %06X=%02X\n", a, cpu.Read(a, 0));
            for (uint32_t a = base; a < end; a += 2)
                fprintf(stderr, "GX4 romdump W %06X=%04X\n", a, cpu.Read(a, 1));
            for (uint32_t a = base; a < end; a += 4)
                fprintf(stderr, "GX4 romdump L %06X=%08X\n", a, cpu.Read(a, 2));
            // Un resumen por bloque de 64 KB de toda la ROM de programa, para ver que zonas difieren.
            for (uint32_t blk = 0; blk < 0x800000; blk += 0x10000) {
                uint32_t h = 2166136261u;
                for (uint32_t a = blk; a < blk + 0x10000; a += 2) {
                    h = (h ^ cpu.Read(a, 1)) * 16777619u;
                }
                fprintf(stderr, "GX4 romhash %06X=%08X\n", blk, h);
            }
        }
        if (const char *want = getenv("CPS2RECOMP_GX4_WORKRAM")) {
            // Single frame ("1284") keeps the historical gx4_workram.bin name; a comma list
            // ("1280,1281,...") dumps gx4_workram_<frame>.bin per frame for sequence captures.
            bool wanted = false;
            for (const char *p = want; *p && !wanted;) {
                wanted = (frame == strtoull(p, const_cast<char **>(&p), 0));
                if (*p == ',') p++;
            }
            if (wanted) {
                char name[64];
                snprintf(name, sizeof(name), "gx4_workram_%llu.bin", frame);
                const char *path = strchr(want, ',') ? name : "gx4_workram.bin";
                if (FILE *f = fopen(path, "wb")) {
                    fwrite(m_gx4.workRam.data(), 1, m_gx4.workRam.size(), f);
                    fclose(f);
                    fprintf(stderr, "GX4 workram dumped at frame %llu (%u bytes) pc=%06X sp=%08X\n", frame,
                            static_cast<unsigned>(m_gx4.workRam.size()), cpu.pc, cpu.a[7]);
                }
            }
        }
    }
    
    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_FRAMEPROFILE=1): CPU time per frame section (main loop,
    // audio, screen update), printed every 300 frames. Proportions, not absolutes.
    static const bool frameProfile = getenv("CPS2RECOMP_FRAMEPROFILE") != nullptr;
    static double profMainUs = 0, profAudioUs = 0, profScreenUs = 0;
    static long long profFrames = 0;
    const auto profNow = [&] { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    const double profT0 = frameProfile ? profNow() : 0;

    do {
        RunLine();
    } while (m_line != kBlankingLine);
    if (m_rungun) {
        // RunLine() leaves m_line at kBlankingLine, so the blanking line's own body never executes. On the real
        // board this is the edge on which rng_interrupt runs: the sprite DMA and the frame interrupt (IRQ5).
        RungunVBlank();
    }
    if (m_gxtype4) {
        GxType4VBlank();
    }
    if (frameProfile) profMainUs += profNow() - profT0;
    const double profT1 = frameProfile ? profNow() : 0;
    m_panelDrawn = m_panelDrawing;
    if (m_rungun) {
        GenerateK054539Audio();
        // TEMPORARY DIAGNOSTIC (CPS2RECOMP_RAMHASH=1): Z80-RAM checksum per frame, like MAME's Lua tracer.
        if (getenv("CPS2RECOMP_RAMHASH")) {
            static FILE *rf = fopen("port_ram_hash.txt", "w");
            if (rf) {
                uint32_t h = 0;
                for (uint8_t v : rungunSoundRam) h = h * 31u + v;
                for (int c = 0; c < 2; ++c) for (uint8_t v : m_rg.k539LocalRam[c]) h = h * 31u + v;
                fprintf(rf, "%u %08X\n", frame, h);
                if (frame % 200 == 0) fflush(rf);
            }
        }
        // TEMPORARY DIAGNOSTIC (CPS2RECOMP_RAMDUMP=1239,1364): dump the Z80 RAM banks at chosen frames, in the
        // same layout as MAME's mame_z80ram_<frame>.bin, so the two can be compared byte by byte.
        if (const char *frames = getenv("CPS2RECOMP_RAMDUMP")) {
            const unsigned long long at = static_cast<unsigned long long>(frame);
            bool wanted = false;
            const char *p = frames;
            while (*p) {
                char *end = nullptr;
                unsigned long long v = strtoull(p, &end, 10);
                if (end != p && v == at) { wanted = true; break; }
                p = (*end == ',') ? end + 1 : end;
                if (*p == 0) break;
            }
            if (wanted) {
                char name[256];
                snprintf(name, sizeof(name), "port_z80ram_%llu.bin", at);
                if (FILE *f = fopen(name, "wb")) {
                    fwrite(rungunSoundRam, 1, sizeof(rungunSoundRam), f);
                    fwrite(m_rg.k539LocalRam[0], 1, sizeof(m_rg.k539LocalRam[0]), f);
                    fwrite(m_rg.k539LocalRam[1], 1, sizeof(m_rg.k539LocalRam[1]), f);
                    fclose(f);
                }
            }
        }
    }
    if (m_gxtype4) {
        GxType4GenerateK054539Audio();
    }
    soundtrack.Frame();
    if (frameProfile) profAudioUs += profNow() - profT1;
    const double profT2 = frameProfile ? profNow() : 0;
    if (m_gxtype4 && drawing) {
        GxType4ScreenUpdate();
    }
    if (frameProfile) {
        profScreenUs += profNow() - profT2;
        if (++profFrames % 300 == 0) {
            fprintf(stderr, "FRAMEPROFILE f%lld: main=%.1fms audio=%.1fms screen=%.1fms (per frame, medios)\n",
                    profFrames, profMainUs / profFrames / 1000.0, profAudioUs / profFrames / 1000.0,
                    profScreenUs / profFrames / 1000.0);
        }
    }
    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_GX4_WORKRAM_END=1280,1281,...): second capture point at the
    // real end of this RunFrame — after the last RunLine, the GX4 VBlank edge and audio generation,
    // and before frame++ starts the next frame. This is the closest point to MAME's frame_done
    // moment available in this loop (no further CPU instructions run between here and frame++).
    if (const char *wantEnd = getenv("CPS2RECOMP_GX4_WORKRAM_END")) {
        bool wanted = false;
        for (const char *p = wantEnd; *p && !wanted;) {
            wanted = (frame == strtoull(p, const_cast<char **>(&p), 0));
            if (*p == ',') p++;
        }
        if (wanted) {
            char name[64];
            snprintf(name, sizeof(name), "gx4_workram_end_%llu.bin", frame);
            if (FILE *f = fopen(name, "wb")) {
                fwrite(m_gx4.workRam.data(), 1, m_gx4.workRam.size(), f);
                fclose(f);
                // Liveness probe: same instant, byte via the CPU bus vs the dumped buffer.
                const uint32_t probes[3] = {0xC14041, 0xC18421, 0xC1A3E1};
                fprintf(stderr, "GX4 workram-end dumped at frame %llu (%u bytes) pc=%06X sp=%08X cycles=%llu",
                        frame, static_cast<unsigned>(m_gx4.workRam.size()), cpu.pc, cpu.a[7],
                        static_cast<unsigned long long>(cpu.cycles));
                for (uint32_t at : probes) {
                    fprintf(stderr, " probe%06X cpu=%02X buf=%02X", at, cpu.Read(at, 0),
                            m_gx4.workRam[at - 0xC00000]);
                }
                fprintf(stderr, "\n");
            }
        }
    }
    frame++;
    // (CPS2RECOMP_PC_AT=FRAME: the places the 68000 last came to at that frame, with CPS2RECOMP_PC_HISTORY=1: what a
    // game stuck on a check of its board's chip looks like, the same five places over and over)
    if (const char *pcAt = getenv("CPS2RECOMP_PC_AT")) {
        static const unsigned long long wanted = strtoull(pcAt, nullptr, 10);
        if (frame >= wanted && frame <= wanted + 1) {
            fprintf(stderr, "pc-history frame %llu:", static_cast<unsigned long long>(frame));
            for (unsigned n = 0; n < 64; n++) {
                fprintf(stderr, " %06X", cpu.history[(cpu.historyAt + n) & 63]);
            }
            fprintf(stderr, "\n");
        }
    }
    // (CPS2RECOMP_BUS_LOG=FILE: each frame's bus waits and DMA clocks, with the board's timing; docs/TIMING.md)
    static FILE *busLog = getenv("CPS2RECOMP_BUS_LOG") ? fopen(getenv("CPS2RECOMP_BUS_LOG"), "w") : nullptr;
    if (busLog) {
        fprintf(busLog, "%llu %llu %llu\n", static_cast<unsigned long long>(frame), static_cast<unsigned long long>(cpu.waitsCounted),
                static_cast<unsigned long long>(dmaCounted));
        cpu.waitsCounted = 0;
        dmaCounted = 0;
    }
}

// A Run&Gun palette entry: xBGR_555, low five bits red, then green and blue (MAME's rungun.cpp palette_w).
// The hardware's 5-bit channels map with bit replication (MAME's palette_device::pal5bit()), not v*255/31.
// MAME's screen bitmap is IND16 and its palette has two extra colour groups for the K053247's shadows and
// highlights, so a pen is 2 bits of group and 10 bits of entry: 1024-2047 is the shadow group (contrast
// PALETTE_DEFAULT_SHADOW_FACTOR = 0.6) and 2048-3071 the highlight group (1/0.6). palette_t::adjust_palette_entry()
// multiplies the 8-bit channel by the group's contrast and truncates.
constexpr uint32_t kRgPaletteEntries = 1024;
constexpr uint32_t kRgPaletteGroups = 3;
constexpr uint32_t kRgBlackPen = kRgPaletteEntries * kRgPaletteGroups;     // palette_t::black_entry()
constexpr uint32_t kRgWhitePen = kRgBlackPen + 1;                          // palette_t::white_entry()
constexpr float kRgShadowFactor = 0.6f;                                    // PALETTE_DEFAULT_SHADOW_FACTOR
constexpr float kRgHighlightFactor = 1.0f / kRgShadowFactor;

static uint32_t RungunColour(uint16_t entry, float contrast) {
    const uint32_t r = (entry >> 0) & 0x1F, g = (entry >> 5) & 0x1F, b = (entry >> 10) & 0x1F;
    const auto pal5 = [](uint32_t v) { return (v << 3) | (v >> 2); };
    const auto adjust = [contrast](uint32_t v) {
        const int level = static_cast<int>(static_cast<float>(v) * contrast);
        return static_cast<uint32_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
    };
    return 0xFF000000u | adjust(pal5(r)) | (adjust(pal5(g)) << 8) | (adjust(pal5(b)) << 16);
}

// The visible window in the 512x264 framebuffer. The driver's set_raw(..., 88, 88+416, ...) is only the value
// before the game programs the CCU: MAME's k053252_device::res_change() reconfigures the screen with
// m_offsx/m_offsy, and rungun calls set_offsets(9*8, 24), so the visible area the layers are clipped to is
// 416x224 at (72,24).
constexpr int kRgVisX = 72;
constexpr int kRgVisY = 24;
constexpr int kRgVisWidth = 416;
constexpr int kRgVisHeight = 224;

void Machine::RenderTTL() {
    if (m_rg.ttlRom.empty() || m_rg.framebuffer.empty()) return;
    // The tilemaps the screen draws alternate with the frame (MAME's m_current_display_bank); the video mux's bank
    // selects what the 68000 sees and which palette the picture uses, which is a different thing.
    const int bank = m_rg.singleScreen ? 0 : ((frame & 1) ^ 1); // MAME increments its frame_number at vblank_end,
                                                              // so the bank it displays has the opposite parity
                                                              // to ours while the self-test alternates banks
    const unsigned vramBase = bank * 0x1000;
    // Draw 64x32 tilemap. MAME's charlayout offsets are BIT offsets: plane p at p, column x at 4*x and
    // row y at 32*y from the code's 256-bit start, so one 8x8 tile is 32 bytes. Its VRAM is read as
    // little-endian bytes; ours is stored big-endian, so the first word's low byte is at +1 and the
    // second word's low byte is at +3.
    for (int ty = 0; ty < 32; ++ty) {
        for (int tx = 0; tx < 64; ++tx) {
            const unsigned base = vramBase * 2 + (ty * 64 + tx) * 4;
            if (base + 3 >= m_rg.ttlRam.size()) continue;
            const int attr = m_rg.ttlRam[base + 1] >> 4;
            const int code = ((m_rg.ttlRam[base + 1] & 0x0F) << 8) | m_rg.ttlRam[base + 3];
            if (code >= 4096) continue;
            for (int py = 0; py < 8; ++py) {
                for (int px = 0; px < 8; ++px) {
                    int color = 0;
                    for (int plane = 0; plane < 4; ++plane) {
                        const unsigned bitnum = static_cast<unsigned>(code) * 256u +
                                                static_cast<unsigned>(py) * 32u +
                                                static_cast<unsigned>(px) * 4u +
                                                static_cast<unsigned>(plane);
                        if (bitnum / 8 >= m_rg.ttlRom.size()) continue;
                        const int bit = (m_rg.ttlRom[bitnum / 8] >> (7 - (bitnum % 8))) & 1;
                        color |= bit << (3 - plane);
                    }
                    if (color == 0) continue;
                    // MAME's gfx granularity is 16 pens, and tileinfo.color is the VRAM attribute.
                    const int palIdx = attr * 16 + color;
                    const uint16_t rgb = static_cast<uint16_t>(palIdx & 0x7FFF);
                    const int fbX = tx * 8 + px;
                    const int fbY = ty * 8 + py;
                    if (fbX < 512 && fbY < 264) {
                        m_rg.framebuffer[fbY * 512 + fbX] = rgb;
                    }
                    if (!rungunLayers.ttlPens.empty()) {
                        const int extraX = (rungunLayers.width - kRgVisWidth) / 2;
                        // (tiles of the visible window; the added sides' curtain tiles outside it stay out.
                        // The corners are anchored to the picture's edges in AnchorTtlWide below)
                        const bool outsideVisible = fbX < kRgVisX || fbX >= kRgVisX + kRgVisWidth;
                        if (!(extraX > 0 && outsideVisible)) {
                            const int lx = fbX - kRgVisX + extraX;
                            const int ly = fbY - kRgVisY;
                            if (lx >= 0 && lx < rungunLayers.width && ly >= 0 && ly < rungunLayers.height) {
                                rungunLayers.ttlPens[static_cast<size_t>(ly) * rungunLayers.width + lx] = rgb;
                            }
                        }
                    }
                }
            }
        }
    }
}



// 16:9 only: the text plane's corner graphics (score boxes, shot clock, shot box) and the
// replay frame were drawn for the 4:3 window's edges; on the wider picture they sat inset
// (and clipped by the side-curtain exclusion). Anchor them per horizontal band: in each band
// (top / middle / bottom), tile columns left of the band's widest empty run move to the left
// edge and those right of its widest empty run to the right edge, the centre stays. Boundaries
// sit in empty tile columns (at least two wide, so never between digits), so no graphic is
// ever cut in two; rows near a band edge take the next band's boundaries, so a glyph crossing
// the edge moves as one. Bar rows are excluded from the boundary search and their joins
// filled from the neighbouring column; their edge pens extend the bar to both edges.
// Presentation only: the framebuffer and game state are untouched, and 4:3 never reaches here
void Machine::AnchorTtlWide() {
    if (getenv("CPS2RECOMP_RG_NO_ANCHOR")) {
        return; // (diagnostic: wide TTL exactly as captured)
    }
    auto &ttl = rungunLayers.ttlPens;
    const int W = rungunLayers.width;
    const int H = rungunLayers.height;
    const int ex = (W - kRgVisWidth) / 2;
    if (ex <= 0 || ttl.empty()) {
        return;
    }
    const int bandTop = H - 56;
    // (rows of the full-width bottom bar: nearly every direct column has a pen in the row, in a
    // run reaching the picture's bottom. Its graphics stay whole and unshifted; only their
    // edge columns are extended below)
    std::vector<char> barRow(H, 0);
    bool forceBar = false;
    if (const char *force = getenv("CPS2RECOMP_RG_FORCE_BAR")) {
        forceBar = *force && strcmp(force, "0") != 0; // (diagnostic: force the bar rows)
    }
    int barStart = H;
    if (forceBar) {
        barStart = bandTop;
    } else {
        int y = H - 1;
        while (y >= bandTop) {
            int covered = 0;
            for (int xd = 0; xd < kRgVisWidth; ++xd) {
                if (ttl[static_cast<size_t>(y) * W + ex + xd] != rungun_fx::kEmptyPen) {
                    ++covered;
                }
            }
            if (covered <= kRgVisWidth * 9 / 10) {
                break;
            }
            --y;
        }
        if (H - (y + 1) >= 8) {
            barStart = y + 1;
        }
    }
    for (int y = barStart; y < H; ++y) {
        barRow[y] = 1;
    }
    const std::vector<uint16_t> src = ttl;
    std::fill(ttl.begin(), ttl.end(), rungun_fx::kEmptyPen);
    // (per-band tile boundaries: widest empty tile-column run over each band's non-bar rows;
    // kept between frames when a band has none. Rows near a band edge take the next band's
    // boundaries, so a glyph crossing the edge is never split by disagreeing bands)
    constexpr int kTiles = kRgVisWidth / 8; // (52)
    const int bandLo[3] = {0, 56, bandTop};
    const int bandHi[3] = {56, bandTop, H};
    int leftTile[3], rightTile[3];
    for (int band = 0; band < 3; ++band) {
        leftTile[band] = m_rg.ttlLeftTile[band];
        rightTile[band] = m_rg.ttlRightTile[band];
        char tileHas[kTiles] = {};
        for (int y = bandLo[band]; y < bandHi[band]; ++y) {
            if (barRow[y]) {
                continue; // (the bar fills its rows: boundaries come from the rows above it)
            }
            for (int xd = 0; xd < kRgVisWidth; ++xd) {
                if (src[static_cast<size_t>(y) * W + ex + xd] != rungun_fx::kEmptyPen) {
                    tileHas[xd / 8] = 1;
                }
            }
        }
        auto widestRun = [&](int lo, int hi, int &runLo, int &runHi) {
            int best = 0, bestDist = 1 << 30, cur = 0, start = lo;
            runLo = runHi = -1;
            for (int t = lo; t < hi; ++t) {
                if (!tileHas[t]) {
                    if (!cur) start = t;
                    ++cur;
                    const int dist = std::abs((start + t) / 2 - kTiles / 2);
                    if (cur > best || (cur == best && dist < bestDist)) {
                        best = cur;
                        bestDist = dist;
                        runLo = start;
                        runHi = t;
                    }
                } else {
                    cur = 0;
                }
            }
        };
        int l0 = 0, l1 = 0, r0 = 0, r1 = 0;
        widestRun(0, kTiles / 2, l0, l1);
        widestRun(kTiles / 2, kTiles, r0, r1);
        // (at least two empty tiles: a one-tile gap is between digits, never a segment edge)
        if (l0 >= 1 && l1 - l0 + 1 >= 2 && l0 <= kTiles / 2 - 2) {
            leftTile[band] = l0;
            m_rg.ttlLeftTile[band] = l0;
        }
        if (r1 + 1 >= kTiles / 2 + 2 && r1 + 1 < kTiles && r1 - r0 + 1 >= 2) {
            rightTile[band] = r1 + 1;
            m_rg.ttlRightTile[band] = r1 + 1;
        }
    }
    for (int y = 0; y < H; ++y) {
        const int look = std::min(y + 16, H - 1);
        const int useBand = look < 56 ? 0 : (look < bandTop ? 1 : 2);
        for (int xw = ex; xw < ex + kRgVisWidth; ++xw) {
            const uint16_t pen = src[static_cast<size_t>(y) * W + xw];
            if (pen == rungun_fx::kEmptyPen) {
                continue;
            }
            const int xd = xw - ex;
            const int tile = xd / 8;
            const int dest = tile < leftTile[useBand] ? xd : (tile >= rightTile[useBand] ? xd + 2 * ex : xw);
            if (dest >= 0 && dest < W) {
                ttl[static_cast<size_t>(y) * W + dest] = pen;
            }
        }
        if (barRow[y]) {
            // (fill the two joins the shifted bar segments leave, from the neighbouring column)
            const int leftEdge = leftTile[2] * 8 - 1;
            for (int x = leftTile[2] * 8; x < ex + leftTile[2] * 8; ++x) {
                uint16_t &d = ttl[static_cast<size_t>(y) * W + x];
                if (d == rungun_fx::kEmptyPen) {
                    d = ttl[static_cast<size_t>(y) * W + leftEdge];
                }
            }
            const int rightEdge = ex + rightTile[2] * 8 - 1;
            for (int x = ex + rightTile[2] * 8; x < rightTile[2] * 8 + 2 * ex && x < W; ++x) {
                uint16_t &d = ttl[static_cast<size_t>(y) * W + x];
                if (d == rungun_fx::kEmptyPen) {
                    d = ttl[static_cast<size_t>(y) * W + rightEdge];
                }
            }
        }
    }
    // (extend the bar's own rows to the picture's edges with their edge pens: the bar then
    // covers the full width as drawn, its lettering and logos unshifted and unstretched)
    for (int y = bandTop; y < H; ++y) {
        if (!barRow[y]) {
            continue;
        }
        const uint16_t leftPen = src[static_cast<size_t>(y) * W + ex];
        for (int x = 0; x < ex; ++x) {
            uint16_t &dest = ttl[static_cast<size_t>(y) * W + x];
            if (dest == rungun_fx::kEmptyPen) {
                dest = leftPen;
            }
        }
        const uint16_t rightPen = src[static_cast<size_t>(y) * W + ex + kRgVisWidth - 1];
        for (int x = ex + kRgVisWidth; x < W; ++x) {
            uint16_t &dest = ttl[static_cast<size_t>(y) * W + x];
            if (dest == rungun_fx::kEmptyPen) {
                dest = rightPen;
            }
        }
    }
}

void Machine::RenderSprites() {
    if (m_rg.k055673Ram.empty() || m_rg.spriteGfx.empty() || m_rg.framebuffer.empty()) return;
    std::fill(m_rg.spritePri.begin(), m_rg.spritePri.end(), 0);
    const uint8_t *const ram = m_rg.k055673Ram.data();
    struct Entry { int offs; uint16_t z; };
    Entry sorted[256];
    int count = 0;
    for (int offs = 0; offs < 0x800; offs += 8) {
        const uint16_t w0 = Word(&ram[offs * 2]);
        if (w0 & 0x8000) {
            sorted[count].offs = offs;
            sorted[count].z = static_cast<uint16_t>(w0 & 0xFF);
            ++count;
        }
    }
    // MAME's exact selection sort: OPSET PRI clear gives smaller z closer, set gives bigger z closer.
    const bool ascending = (m_rg.spriteCtrl[14] & 0x10) != 0;
    for (int y = 0; y < count - 1; ++y) {
        int cur = sorted[y].offs;
        uint16_t z = sorted[y].z;
        for (int x = y + 1; x < count; ++x) {
            const int cand = sorted[x].offs;
            const uint16_t cz = sorted[x].z;
            if ((!ascending && z <= cz) || (ascending && z >= cz)) {
                sorted[x].offs = cur;
                sorted[x].z = z;
                sorted[y].offs = cand;
                sorted[y].z = cz;
                cur = cand;
                z = cz;
            }
        }
    }
    // spritelayout2 (K055673_LAYOUT_RNG): 4bpp, plane bits 8,4,2,1 and bit offsets 24,16,8,0.
    static const int kPlaneOffsets[4] = {24, 16, 8, 0};
    auto tilePen = [&](int code, int srcX, int srcY) -> int {
        const size_t base = static_cast<size_t>(code) * 128;
        if (base + 128 > m_rg.spriteGfx.size()) return 0;
        const int xo = (srcX < 8) ? srcX : (32 + (srcX - 8));
        const int yo = srcY * 64;
        int pen = 0;
        for (int plane = 0; plane < 4; ++plane) {
            const int bitPos = kPlaneOffsets[plane] + yo + xo;
            const size_t at = base + static_cast<size_t>(bitPos / 8);
            if (at >= m_rg.spriteGfx.size()) continue;
            const int bit = (m_rg.spriteGfx[at] >> (7 - (bitPos & 7))) & 1;
            pen |= bit << (3 - plane);
        }
        return pen;
    };
    const bool captureLayers = !rungunLayers.spritePens.empty();
    const int extraX = captureLayers ? (rungunLayers.width - kRgVisWidth) / 2 : 0;
    const int clipX0 = kRgVisX - extraX;
    const int clipX1 = kRgVisX + kRgVisWidth + extraX - 1;
    // gfx_element::drawgfxzoom_core() with transtable pen 0 removed: 16.16 source stepping, exact clipping.
    // MAME's drawmode table for the K053247 is all DRAWMODE_SOURCE except pen 0 (transparent) and the last pen
    // (15), which is DRAWMODE_SHADOW when the sprite's colour word sets shadow bits 10-11. The pixel test is
    // PIXEL_OP_REBASE_TRANSTABLE16_PRIORITY with pmask = bit 31: a source pixel is skipped where the priority
    // byte's low five bits are already 31, and a shadow is skipped where bit 7 is set or a nearer sprite wrote.
    auto drawTile = [&](int code, int color, bool flipx, bool flipy, int sx, int sy, int zw, int zh,
                        bool nozoom, bool shadowPen, uint8_t zOrder, int entryIdx, rungun_fx::SpriteBox *boxOut) {
        if (nozoom) { zw = 16; zh = 16; }
        if (zw <= 0 || zh <= 0) return;
        const uint32_t dstw = (static_cast<uint32_t>(zw) << 12) * 16u + 0x8000u >> 16;
        const uint32_t dsth = (static_cast<uint32_t>(zh) << 12) * 16u + 0x8000u >> 16;
        if (dstw < 1 || dsth < 1) return;
        int dx = static_cast<int>((16u << 16) / dstw);
        int dy = static_cast<int>((16u << 16) / dsth);
        int endX = sx + static_cast<int>(dstw) - 1, endY = sy + static_cast<int>(dsth) - 1;
        // Clip against the visible window in the absolute framebuffer, as drawgfxzoom_core() does with cliprect.
        if (sx > clipX1 || endX < clipX0 ||
            sy > kRgVisY + kRgVisHeight - 1 || endY < kRgVisY) return;
        int srcx = 0, srcy = 0;
        if (sx < clipX0) { srcx = (clipX0 - sx) * dx; sx = clipX0; }
        if (endX > clipX1) endX = clipX1;
        if (sy < kRgVisY) { srcy = (kRgVisY - sy) * dy; sy = kRgVisY; }
        if (endY > kRgVisY + kRgVisHeight - 1) endY = kRgVisY + kRgVisHeight - 1;
        if (flipx) { srcx = (static_cast<int>(dstw) - 1) * dx - srcx; dx = -dx; }
        if (flipy) { srcy = (static_cast<int>(dsth) - 1) * dy - srcy; dy = -dy; }
        for (int cy = sy; cy <= endY; ++cy) {
            int cursrcx = srcx;
            for (int cx = sx; cx <= endX; ++cx) {
                const int pen = tilePen(code, (cursrcx >> 16) & 15, (srcy >> 16) & 15);
                if (pen != 0) {
                    const size_t at = static_cast<size_t>(cy) * 512 + std::clamp(cx, 0, 511);
                    uint8_t &pri = m_rg.spritePri[at];
                    const int lx = cx - clipX0;
                    const int ly = cy - kRgVisY;
                    const bool inLayer = captureLayers && lx >= 0 && lx < rungunLayers.width && ly >= 0 && ly < rungunLayers.height;
                    if (shadowPen && pen == 15) {
                        // drawmode_table's last pen: darken what is underneath, which is MAME's pen remap into
                        // the palette's shadow group (its screen bitmap is IND16, so shdmask is 0 and the mode is
                        // the shadow table, never the highlight one). Black, the clear pen, and pens already in a
                        // group stay as they are (the shadow table is the identity for them).
                        if (inLayer) {
                            const size_t li = static_cast<size_t>(ly) * rungunLayers.width + lx;
                            rungunLayers.shadowMask[li] = 255;
                            if (li < rungunLayers.spriteOwner.size() && rungunLayers.spriteOwner[li] < 0) {
                                rungunLayers.spriteOwner[li] = static_cast<int16_t>(entryIdx);
                            }
                            if (boxOut) boxOut->hasShadow = true;
                        }
                        if (cx >= 0 && cx < 512 && (pri & 0x80) == 0 && (pri & 0x1F) != 0x1F) {
                            uint16_t &dest = m_rg.framebuffer[at];
                            if (dest < kRgPaletteEntries) {
                                dest = static_cast<uint16_t>(dest + kRgPaletteEntries);
                            }
                            pri = static_cast<uint8_t>(pri | 0x80);
                        }
                    } else {
                        if (inLayer) {
                            const size_t li = static_cast<size_t>(ly) * rungunLayers.width + lx;
                            if (rungunLayers.spritePens[li] == rungun_fx::kEmptyPen) {
                                rungunLayers.spritePens[li] = static_cast<uint16_t>(color * 16 + pen);
                                rungunLayers.spriteZ[li] = zOrder;
                                if (li < rungunLayers.spriteOwner.size()) {
                                    rungunLayers.spriteOwner[li] = static_cast<int16_t>(entryIdx);
                                }
                                if (boxOut) {
                                    boxOut->isShadowOnly = false;
                                    if (lx < boxOut->minX) boxOut->minX = lx;
                                    if (lx > boxOut->maxX) boxOut->maxX = lx;
                                    if (ly < boxOut->minY) boxOut->minY = ly;
                                    if (ly > boxOut->maxY) boxOut->maxY = ly;
                                }
                            }
                        }
                        if (cx >= 0 && cx < 512 && (pri & 0x1F) != 0x1F) {
                            m_rg.framebuffer[at] = static_cast<uint16_t>(color * 16 + pen);
                            pri = 31;
                        }
                    }
                }
                cursrcx += dx;
            }
            srcy += dy;
        }
    };
    static const int kXOffset[8] = {0, 1, 4, 5, 16, 17, 20, 21};
    static const int kYOffset[8] = {0, 2, 8, 10, 32, 34, 40, 42};

    for (int i = count - 1; i >= 0; --i) {
        const int offs = sorted[i].offs;
        const uint16_t w0 = Word(&ram[offs * 2]);
        uint16_t code = Word(&ram[offs * 2 + 2]);
        const uint16_t w2 = Word(&ram[offs * 2 + 4]);
        const uint16_t w3 = Word(&ram[offs * 2 + 6]);
        const uint16_t w4 = Word(&ram[offs * 2 + 8]);
        const uint16_t w5 = Word(&ram[offs * 2 + 10]);
        const uint16_t w6 = Word(&ram[offs * 2 + 12]);
        int xa = 0, ya = 0;
        if (code & 0x01) xa += 1;
        if (code & 0x02) ya += 1;
        if (code & 0x04) xa += 2;
        if (code & 0x08) ya += 2;
        if (code & 0x10) xa += 4;
        if (code & 0x20) ya += 4;
        code &= static_cast<uint16_t>(~0x3F);
        const int color = 0x20 | (w6 & 0x1F);
        const int zoomYRaw = w4 & 0x3FF;
        const int zoomY = zoomYRaw ? (0x400000 + (zoomYRaw >> 1)) / zoomYRaw : 0x800000;
        int zoomXRaw = w5 & 0x3FF;
        int zoomX;
        if (w0 & 0x4000) { zoomXRaw = zoomYRaw; zoomX = zoomY; }
        else zoomX = zoomXRaw ? (0x400000 + (zoomXRaw >> 1)) / zoomXRaw : 0x800000;
        const bool nozoom = (zoomXRaw == 0x40 && zoomYRaw == 0x40);
        bool flipx = (w0 & 0x1000) != 0, flipy = (w0 & 0x2000) != 0;
        const bool mirrorx = (w6 & 0x4000) != 0, mirrory = (w6 & 0x8000) != 0;
        if (mirrorx) flipx = false;
        // The K053247's shadow code: bits 10-11 of the colour word (K053247_CUSTOMSHADOW can never be left in
        // `color` after rungun's callback masks it to 0x20|0x1f).
        const bool shadowPen = ((w6 >> 10) & 3) != 0;
        const int opset = m_rg.spriteCtrl[14];
        const int wrapsize = (opset & 0x40) ? 512 : 1024;
        const int xwraplim = (opset & 0x40) ? 512 - 64 : 1024 - 384;
        const int ywraplim = (opset & 0x40) ? 512 - 128 : 1024 - 512;
        // MAME builds these from the K053246's byte registers at 0x640000/0x640002; our handler already stores
        // them as big-endian words, so word[0] is offx and word[1] is offy (the next two words are unrelated).
        const int offx = static_cast<int16_t>(m_rg.spriteCtrl[0]);
        const int offy = static_cast<int16_t>(m_rg.spriteCtrl[1]);
        int ox = w3 & 0x3FF, oy = w2 & 0x3FF;
        const int mask = wrapsize - 1;
        ox = (ox - offx) & mask;
        oy = (-oy - offy) & mask;
        if (ox >= xwraplim) ox -= wrapsize;
        if (oy >= ywraplim) oy -= wrapsize;
        ox += -8;
        oy -= 15;
        const int sizeCode = (w0 >> 8) & 0x0F;
        const int width = 1 << (sizeCode & 3), height = 1 << ((sizeCode >> 2) & 3);
        ox -= (zoomX * width) >> 13;
        oy -= (zoomY * height) >> 13;

        rungun_fx::SpriteBox box;
        box.minX = 9999; box.minY = 9999;
        box.maxX = -9999; box.maxY = -9999;
        box.color = color;
        box.code = code;
        box.z = static_cast<uint8_t>(sorted[i].z & 0xFF);
        box.isShadowOnly = true;

        for (int ty = 0; ty < height; ++ty) {
            const int sy = oy + ((zoomY * ty + (1 << 11)) >> 12);
            const int zh = (oy + ((zoomY * (ty + 1) + (1 << 11)) >> 12)) - sy;
            for (int tx = 0; tx < width; ++tx) {
                const int sx = ox + ((zoomX * tx + (1 << 11)) >> 12);
                const int zw = (ox + ((zoomX * (tx + 1) + (1 << 11)) >> 12)) - sx;
                int tempcode = code;
                bool fx = flipx, fy = flipy;
                if (mirrorx) {
                    if ((!flipx) ^ ((tx << 1) < width)) {
                        tempcode += kXOffset[(width - 1 - tx + xa) & 7];
                        fx = true;
                    } else {
                        tempcode += kXOffset[(tx + xa) & 7];
                        fx = false;
                    }
                } else {
                    tempcode += kXOffset[(flipx ? width - 1 - tx + xa : tx + xa) & 7];
                }
                if (mirrory) {
                    if ((!flipy) ^ ((ty << 1) >= height)) {
                        tempcode += kYOffset[(height - 1 - ty + ya) & 7];
                        fy = true;
                    } else {
                        tempcode += kYOffset[(ty + ya) & 7];
                        fy = false;
                    }
                } else {
                    tempcode += kYOffset[(flipy ? height - 1 - ty + ya : ty + ya) & 7];
                }
                drawTile(tempcode, color, fx, fy, sx, sy, zw, zh, nozoom, shadowPen, box.z, offs / 8, captureLayers ? &box : nullptr);
            }
        }
        if (captureLayers && !box.isShadowOnly && box.minX <= box.maxX && box.minY <= box.maxY) {
            box.footY = box.maxY;
            box.entry = offs / 8;
            rungunLayers.sprites.push_back(box);
        }
    }
}

void Machine::RenderROZ() {
    if (m_rg.psacRam.empty() || m_rg.rozGfx.empty() || m_rg.framebuffer.empty()) return;
    // Exact K053936 zoom_draw_common() semantics from MAME 0.289, followed by tilemap_t::draw_roz_core().
    // The tilemap pixmap is 128x128 16x16 tiles; its 16.16 coordinate space is 2048x2048 pixels. The destination
    // is the absolute framebuffer and the clip rectangle is the visible window, so both the pre-advance of
    // draw_roz_core() and the row range use the window's absolute coordinates.
    constexpr int kXOff = 34, kYOff = 9;
    constexpr uint32_t kPixmapEnd = 2048u << 16;
    const int bank = m_rg.singleScreen ? 0 : ((frame & 1) ^ 1); // MAME increments its frame_number at vblank_end,
                                                              // so the bank it displays has the opposite parity
                                                              // to ours while the self-test alternates banks
    const uint16_t *const ctrl = m_rg.rozCtrl;
    const uint16_t c6 = ctrl[6], c7 = ctrl[7];

    const bool captureLayers = !rungunLayers.rozPens.empty();
    const int extraX = captureLayers ? (rungunLayers.width - kRgVisWidth) / 2 : 0;
    const int visX = kRgVisX - extraX;
    const int visW = kRgVisWidth + 2 * extraX;

    auto drawRow = [&](int y, uint32_t sx, uint32_t sy, uint32_t stepX, uint32_t stepY) {
        const int ly = y - kRgVisY;
        for (int lx = 0; lx < visW; ++lx) {
            const int x = visX + lx;
            if (sx < kPixmapEnd && sy < kPixmapEnd) {
                const int px = static_cast<int>(sx >> 16), py = static_cast<int>(sy >> 16);
                const int tileX = px >> 4, tileY = py >> 4;
                int subX = px & 15, subY = py & 15;
                const size_t wordIndex = static_cast<size_t>(bank) * 0x80000 +
                                         static_cast<size_t>(tileY * 128 + tileX) * 2;
                if ((wordIndex + 1) * 2 + 1 < m_rg.psacRam.size()) {
                    const uint16_t w0 = Word(&m_rg.psacRam[wordIndex * 2]);
                    const uint16_t w1 = Word(&m_rg.psacRam[(wordIndex + 1) * 2]);
                    const int flips = (w1 >> 14) & 3; // TILE_FLIPYX: bit14=X, bit15=Y
                    if (flips & 1) subX = 15 - subX;
                    if (flips & 2) subY = 15 - subY;
                    const size_t gfxOff = static_cast<size_t>(w1 & 0x3FFF) * 128 +
                                          static_cast<size_t>(subY) * 8 + static_cast<size_t>(subX / 2);
                    if (gfxOff < m_rg.rozGfx.size()) {
                        const uint8_t packed = m_rg.rozGfx[gfxOff];
                        const int penNibble = (subX & 1) ? (packed & 0x0F) : (packed >> 4);
                        if (penNibble != 0) {
                            const uint16_t pen = static_cast<uint16_t>((0x10 + (w0 & 0x0F)) * 16 + penNibble);
                            if (x >= 0 && x < 512) {
                                m_rg.framebuffer[static_cast<size_t>(y) * 512 + x] = pen;
                            }
                            if (captureLayers && ly >= 0 && ly < rungunLayers.height) {
                                rungunLayers.rozPens[static_cast<size_t>(ly) * rungunLayers.width + lx] = pen;
                            }
                        }
                    }
                }
            }
            sx += stepX;
            sy += stepY;
        }
    };

    if (c7 & 0x0040) {
        // Line mode: one full raster row per 16.16 pass, with its own start and per-pixel increments.
        for (int y = kRgVisY; y < kRgVisY + kRgVisHeight; ++y) {
            const size_t lineIndex = 4 * static_cast<size_t>((y - kYOff) & 0x1ff);
            if ((lineIndex + 3) * 2 + 1 >= m_rg.lineRam.size()) continue;
            const uint16_t l0 = Word(&m_rg.lineRam[lineIndex * 2]);
            const uint16_t l1 = Word(&m_rg.lineRam[(lineIndex + 1) * 2]);
            const uint16_t l2 = Word(&m_rg.lineRam[(lineIndex + 2) * 2]);
            const uint16_t l3 = Word(&m_rg.lineRam[(lineIndex + 3) * 2]);
            uint32_t startX = 256u * static_cast<uint32_t>(static_cast<int16_t>(static_cast<uint16_t>(l0 + ctrl[0])));
            uint32_t startY = 256u * static_cast<uint32_t>(static_cast<int16_t>(static_cast<uint16_t>(l1 + ctrl[1])));
            int incXX = static_cast<int16_t>(l2);
            int incXY = static_cast<int16_t>(l3);
            if (c6 & 0x8000) incXX *= 256;
            if (c6 & 0x0080) incXY *= 256;
            startX -= static_cast<uint32_t>(kXOff * incXX);
            startY -= static_cast<uint32_t>(kXOff * incXY);
            // draw_roz_core()'s pre-advance for the cliprect (incyx/incyy are zero in line mode).
            startX += static_cast<uint32_t>(static_cast<int64_t>(visX) * incXX);
            startY += static_cast<uint32_t>(static_cast<int64_t>(visX) * incXY);
            drawRow(y, startX << 5, startY << 5, static_cast<uint32_t>(incXX) << 5,
                    static_cast<uint32_t>(incXY) << 5);
        }
        return;
    }

    // Simple mode: incYX/incYY are per-line, incXX/incXY are per-pixel.
    int incYX = static_cast<int16_t>(ctrl[2]);
    int incYY = static_cast<int16_t>(ctrl[3]);
    int incXX = static_cast<int16_t>(ctrl[4]);
    int incXY = static_cast<int16_t>(ctrl[5]);
    if (c6 & 0x4000) { incYX *= 256; incYY *= 256; }
    if (c6 & 0x0040) { incXX *= 256; incXY *= 256; }
    uint32_t startX = 256u * static_cast<uint32_t>(static_cast<int16_t>(ctrl[0]));
    uint32_t startY = 256u * static_cast<uint32_t>(static_cast<int16_t>(ctrl[1]));
    startX -= static_cast<uint32_t>(kYOff * incYX);
    startY -= static_cast<uint32_t>(kYOff * incYY);
    startX -= static_cast<uint32_t>(kXOff * incXX);
    startY -= static_cast<uint32_t>(kXOff * incXY);
    // draw_roz_core()'s pre-advance: the cliprect's top-left corner in the source plane.
    startX += static_cast<uint32_t>(static_cast<int64_t>(visX) * incXX +
                                     static_cast<int64_t>(kRgVisY) * incYX);
    startY += static_cast<uint32_t>(static_cast<int64_t>(visX) * incXY +
                                     static_cast<int64_t>(kRgVisY) * incYY);
    const uint32_t stepX = static_cast<uint32_t>(incXX) << 5;
    const uint32_t stepY = static_cast<uint32_t>(incXY) << 5;
    for (int y = kRgVisY; y < kRgVisY + kRgVisHeight; ++y) {
        drawRow(y, startX << 5, startY << 5, stepX, stepY);
        startX += static_cast<uint32_t>(incYX);
        startY += static_cast<uint32_t>(incYY);
    }
}





unsigned g_rgKeyonWrites = 0, g_rgKeyoffWrites = 0, g_rgNmiRises = 0; // TEMPORARY DIAGNOSTIC counters (CPS2RECOMP_AUDIO_TRACE)

// K054539's 4-bit ADPCM step table, scaled as MAME does (the first entry of the second half is zero).
static const int16_t k54539_dpcm[16] = {
     0 * 0x100,  1 * 0x100,  2 * 0x100,  4 * 0x100,
     8 * 0x100, 16 * 0x100, 32 * 0x100, 64 * 0x100,
     0 * 0x100, -64 * 0x100, -32 * 0x100, -16 * 0x100,
    -8 * 0x100,  -4 * 0x100,  -2 * 0x100,  -1 * 0x100,
};

uint64_t Machine::K054539SampleTarget() const {
    if (!m_rungun || m_rungunFrameSamples <= 0) return m_rungunAudioSamples;
    // The Z80 only runs the visible 240 lines, while the audio dump still has 804/805 samples per frame. Place
    // its writes by their fraction of that frame, and clamp for the few cycles an instruction can overshoot.
    const uint64_t frameCycles = static_cast<uint64_t>(kBlankingLine) * kSoundCyclesPerLine;
    const uint64_t elapsed = soundCpu.cycles > m_rungunFrameStartCycles ? soundCpu.cycles - m_rungunFrameStartCycles : 0;
    if (elapsed >= frameCycles) return m_rungunFrameStartSamples + static_cast<uint64_t>(m_rungunFrameSamples);
    return m_rungunFrameStartSamples + elapsed * static_cast<uint64_t>(m_rungunFrameSamples) / frameCycles;
}

void Machine::GenerateK054539AudioTo(uint64_t targetSamples) {
    if (!m_rungun) return;
    // K054321's master volume and per-channel enables (MAME's propagate_volume: 40 is the normal setting).
    const double gain = std::pow(2.0, static_cast<double>(static_cast<int>(m_rg.k054321Volume) - 40) / 10.0);
    SynthesizeK054539(targetSamples, m_rg.k539Regs, m_rg.k539Ram, m_rg.k539ReverbPos, m_rg.k54539Ch,
                      0.6, gain, (m_rg.k054321Active & 2) != 0, (m_rg.k054321Active & 1) != 0);
}

void Machine::SynthesizeK054539(uint64_t targetSamples, uint8_t k539Regs[2][0x230], uint8_t k539Ram[2][0x8000],
                                uint16_t k539ReverbPos[2], K54539Ch chState[2][8], double chip1Gain,
                                double masterGain, bool leftEn, bool rightEn, Tms57002 *dasp) {
    const size_t dumpFrom = audio.size(); // (diagnostic range below)
    // (CPS2RECOMP_VOICESTATS, solo lectura): por voz activa, pan/vol/mode/delta y energia L/R del periodo.
    static const bool wantVoiceStats = getenv("CPS2RECOMP_VOICESTATS") != nullptr;
    struct VStat { uint64_t n = 0; double al = 0, ar = 0; uint8_t pan = 0, vol = 0, mode = 0, flag = 0; uint32_t delta = 0; };
    static VStat vstat[2][8];
    static uint64_t vstatWin = 0;
    const K539Tables &tables = K539VolumePan();
    // The playback address is the chip's absolute 24-bit position. Register 0x22e only banks the 0x22d readback
    // window; MAME's read_byte(cur_pos) never adds m_rom_addr to the stream's sample address.
    auto sampleByte = [&](int32_t address) -> uint8_t {
        return address >= 0 ? RomSample(m_roms.samples, static_cast<uint32_t>(address)) : 0;
    };

    while (m_rungunAudioSamples < targetSamples) {
        double leftSum = 0.0, rightSum = 0.0;
        double chipL[2] = {0.0, 0.0}, chipR[2] = {0.0, 0.0};
        for (int chip = 0; chip < 2; ++chip) {
            uint8_t *regs = k539Regs[chip];
            if (!(regs[0x22F] & 0x01)) continue; // global PCM enable
            const double chipGain = chip == 0 ? 1.0 : chip1Gain;
            if (wantReverb) {
                // (the chip's reverb ring: read and clear this sample's slot, as MAME does)
                uint16_t &rpos = k539ReverbPos[chip];
                int16_t rev = 0;
                std::memcpy(&rev, &k539Ram[chip][rpos * 2], sizeof(rev));
                const int16_t zero = 0;
                std::memcpy(&k539Ram[chip][rpos * 2], &zero, sizeof(zero));
                leftSum += rev * chipGain;
                rightSum += rev * chipGain;
            }
            const bool regupdate = !(regs[0x22F] & 0x80);
            const uint8_t active = regs[0x22C];  // the key-on register, set by writes to 0x214
            auto keyoff = [&](int ch) {
                if (Gx4Hot().audioTrace && chip == 1 && ch == 0) {
                    const uint8_t *const b1 = &regs[0x00], *const b2 = &regs[0x200];
                    fprintf(stderr, "ENDKEY frame=%u pos=%02X%02X%02X loop=%02X%02X%02X b2=%02X%02X delta=%02X%02X%02X vol=%02X rev=%02X update=%d\n",
                            frame, b1[0x0C], b1[0x0D], b1[0x0E], b1[0x08], b1[0x09], b1[0x0A],
                            b2[0], b2[1], b1[0], b1[1], b1[2], b1[0x03], b1[0x04], regupdate ? 1 : 0);
                }
                if (regupdate) regs[0x22C] &= static_cast<uint8_t>(~(1u << ch));
            };
            for (int ch = 0; ch < 8; ++ch) {
                if (!(active & (1u << ch))) continue;
                uint8_t *const base1 = &regs[ch * 0x20];
                const uint8_t *const base2 = &regs[0x200 + ch * 2];
                auto &state = chState[chip][ch];

                int32_t delta = base1[0x00] | (base1[0x01] << 8) | (base1[0x02] << 16);
                int32_t fdelta = -0x10000;
                int32_t pdelta = 1;
                if (base2[0] & 0x20) {
                    delta = -delta;
                    fdelta = 0x10000;
                    pdelta = -1;
                }
                const bool loopEnd = (base2[1] & 1) != 0;
                const uint32_t loop = base1[0x08] | (base1[0x09] << 8) | (base1[0x0A] << 16);
                int32_t curPos = base1[0x0C] | (base1[0x0D] << 8) | (base1[0x0E] << 16);
                if (static_cast<uint32_t>(curPos) != state.pos) {
                    state.pos = static_cast<uint32_t>(curPos);
                    state.pfrac = 0;
                    state.val = 0;
                    state.pval = 0;
                }

                switch (base2[0] & 0x0C) {
                case 0x00: { // 8-bit PCM, sign extended by the chip
                    state.pfrac += delta;
                    while (state.pfrac & ~0xFFFF) {
                        state.pfrac += fdelta;
                        curPos += pdelta;
                        state.pval = state.val;
                        state.val = static_cast<int16_t>(sampleByte(curPos) << 8);
                        if (state.val == static_cast<int16_t>(0x8000) && loopEnd) {
                            curPos = static_cast<int32_t>(loop);
                            state.val = static_cast<int16_t>(sampleByte(curPos) << 8);
                        }
                        if (state.val == static_cast<int16_t>(0x8000)) {
                            keyoff(ch);
                            state.val = 0;
                            break;
                        }
                    }
                    break;
                }
                case 0x04: { // 16-bit PCM, little endian
                    pdelta <<= 1;
                    state.pfrac += delta;
                    while (state.pfrac & ~0xFFFF) {
                        state.pfrac += fdelta;
                        curPos += pdelta;
                        state.pval = state.val;
                        state.val = static_cast<int16_t>(static_cast<uint16_t>(sampleByte(curPos)) |
                                                         (static_cast<uint16_t>(sampleByte(curPos + 1)) << 8));
                        if (state.val == static_cast<int16_t>(0x8000) && loopEnd) {
                            curPos = static_cast<int32_t>(loop);
                            state.val = static_cast<int16_t>(static_cast<uint16_t>(sampleByte(curPos)) |
                                                             (static_cast<uint16_t>(sampleByte(curPos + 1)) << 8));
                        }
                        if (state.val == static_cast<int16_t>(0x8000)) {
                            keyoff(ch);
                            state.val = 0;
                            break;
                        }
                    }
                    break;
                }
                case 0x08: { // 4-bit ADPCM; the position is a nibble index while this plays
                    curPos <<= 1;
                    state.pfrac <<= 1;
                    if (state.pfrac & 0x10000) {
                        state.pfrac &= 0xFFFF;
                        curPos |= 1;
                    }
                    state.pfrac += delta;
                    while (state.pfrac & ~0xFFFF) {
                        state.pfrac += fdelta;
                        curPos += pdelta;
                        state.pval = state.val;
                        state.val = sampleByte(curPos >> 1);
                        if (state.val == 0x88 && loopEnd) {
                            curPos = static_cast<int32_t>(loop) << 1;
                            state.val = sampleByte(curPos >> 1);
                        }
                        if (state.val == 0x88) {
                            // TEMPORARY DIAGNOSTIC (CPS2RECOMP_ENDTRACE): read-only, where the end marker fired.
                            if (getenv("CPS2RECOMP_ENDTRACE") && chip == 1 && ch == 0) {
                                fprintf(stderr, "ENDTRACE frame=%u addr=%06X pfrac=%08X loop=%06X\n",
                                        frame, static_cast<unsigned>(curPos >> 1), state.pfrac,
                                        static_cast<unsigned>(loop));
                            }
                            keyoff(ch);
                            state.val = 0;
                            break;
                        }
                        const int nibble = (curPos & 1) ? (state.val >> 4) : (state.val & 0x0F);
                        state.val = static_cast<int16_t>(std::clamp(state.pval + k54539_dpcm[nibble], -32768, 32767));
                    }
                    state.pfrac >>= 1;
                    if (curPos & 1) state.pfrac |= 0x8000;
                    curPos >>= 1;
                    break;
                }
                default:
                    state.val = 0;
                    break;
                }

                int pan = base1[0x05];
                if (pan >= 0x11 && pan <= 0x1F) pan -= 0x11;
                else if (pan >= 0x81 && pan <= 0x8F) pan -= 0x81;
                else pan = 0x18 - 0x11;
                const double lvol = std::min(1.8, tables.volume[base1[0x03]] * tables.pan[pan]);
                const double rvol = std::min(1.8, tables.volume[base1[0x03]] * tables.pan[14 - pan]);
                // MAME routes the SFX chip (0) at full gain and the music chip (1) at 0.6 in this game.
                const double gain = chip == 0 ? 1.0 : chip1Gain;
                const double sL = state.val * lvol * gain;
                const double sR = state.val * rvol * gain;
                if (wantVoiceStats) {
                    VStat &v = vstat[chip][ch];
                    v.n++; v.al += std::fabs(sL); v.ar += std::fabs(sR);
                    v.pan = base1[0x05]; v.vol = base1[0x03]; v.mode = base2[0]; v.flag = base2[1];
                    v.delta = static_cast<uint32_t>(base1[0x00] | (base1[0x01] << 8) | (base1[0x02] << 16));
                    vstatWin++;
                }
                chipL[chip] += sL;
                chipR[chip] += sR;
                leftSum += sL;
                rightSum += sR;
                if (wantReverb) {
                    // (this channel's send into the ring, at its own delay, as MAME does)
                    const int bval = std::min(255, base1[0x03] + base1[0x04]);
                    const double rbvol = std::min(1.8, tables.volume[bval] * chipGain / 2);
                    const int rdelta = ((base1[6] | (base1[7] << 8)) >> 3);
                    const int wpos = (rdelta + k539ReverbPos[chip]) & 0x1FFF;
                    int16_t cur = 0;
                    std::memcpy(&cur, &k539Ram[chip][wpos * 2], sizeof(cur));
                    const int32_t summed = std::clamp(static_cast<int32_t>(cur) +
                        static_cast<int32_t>(std::lround(state.val * rbvol)), -32768, 32767);
                    const int16_t summed16 = static_cast<int16_t>(summed);
                    std::memcpy(&k539Ram[chip][wpos * 2], &summed16, sizeof(summed16));
                }
                state.pos = static_cast<uint32_t>(curPos);
                if (regupdate) {
                    base1[0x0C] = static_cast<uint8_t>(curPos);
                    base1[0x0D] = static_cast<uint8_t>(curPos >> 8);
                    base1[0x0E] = static_cast<uint8_t>(curPos >> 16);
                }
            }
            if (wantReverb) {
                k539ReverbPos[chip] = static_cast<uint16_t>((k539ReverbPos[chip] + 1) & 0x1FFF);
            }
        }
        if (dasp) {
            // Entrada en escala s16 x ganancia 0.5 (ruta MAME: k054539 -> dasp a 0.5); el <<8
            // condicional a ST0_SIM lo hace SetSi dentro del nucleo, como el in_scale de MAME.
            auto toSi = [](double s) -> int32_t {
                return static_cast<int32_t>(std::clamp(std::lround(s * 0.5), -32768L, 32767L));
            };
            dasp->SetSi(0, toSi(chipL[0]));
            dasp->SetSi(1, toSi(chipR[0]));
            dasp->SetSi(2, toSi(chipL[1]));
            dasp->SetSi(3, toSi(chipR[1]));
            dasp->Run(250);
            // Diagnostico temporal (CPS2RECOMP_AUDIO_TRACE): actividad y estado del DSP.
            {
                static uint64_t daspNonZeroSo = 0, daspSamples = 0;
                // (CPS2RECOMP_DASPSTATS): contribucion DASP a la mezcla: magnitud y correlacion L/R por ventana.
                static double sDaspL = 0, sDaspR = 0, sDaspLL = 0, sDaspRR = 0, sDaspLR = 0;
                static uint64_t sDaspWin = 0;
                static double sChipL = 0, sChipR = 0;
                const double dL = (static_cast<double>(dasp->So(0)) + static_cast<double>(dasp->So(2))) / 256.0;
                const double dR = (static_cast<double>(dasp->So(1)) + static_cast<double>(dasp->So(3))) / 256.0;
                sDaspL += dL; sDaspR += dR; sDaspLL += dL * dL; sDaspRR += dR * dR; sDaspLR += dL * dR;
                sChipL += chipL[0] + chipL[1]; sChipR += chipR[0] + chipR[1];
                sDaspWin++;
                if (++daspSamples % 480000 == 0) {
                    // (CPS2RECOMP_VOICESTATS): tabla de voces activas del periodo antes de resetear.
                    if (wantVoiceStats) {
                        for (int vc = 0; vc < 2; ++vc)
                            for (int vch = 0; vch < 8; ++vch) {
                                VStat &v = vstat[vc][vch];
                                if (v.n < 4800) continue; // <10% del periodo: intermitente
                                fprintf(stderr, "VSTAT chip=%d voz=%d n=%llu pan=%02X vol=%02X mode=%02X flag=%02X delta=%06X |sL|=%.0f |sR|=%.0f\n",
                                        vc, vch, static_cast<unsigned long long>(v.n), v.pan, v.vol, v.mode, v.flag,
                                        v.delta, v.al / v.n, v.ar / v.n);
                                v = VStat{};
                            }
                    }
                    if (Gx4Hot().audioTrace) {
                        const double n = static_cast<double>(sDaspWin);
                        const double mL = sDaspL / n, mR = sDaspR / n;
                        const double vL = sDaspLL / n - mL * mL, vR = sDaspRR / n - mR * mR;
                        const double cov = sDaspLR / n - mL * mR;
                        const double corr = (vL > 1e-9 && vR > 1e-9) ? cov / std::sqrt(vL * vR) : 0.0;
                        fprintf(stderr, "ATRACE dasp st0=%06X sti=%04X pc=%04X soNZ=%llu/%llu "
                                        "dLrms=%.1f dRrms=%.1f dcorr=%.3f chipLrms=%.1f chipRrms=%.1f\n",
                                dasp->St0(), dasp->Sti(), dasp->Pc(),
                                static_cast<unsigned long long>(daspNonZeroSo),
                                static_cast<unsigned long long>(daspSamples),
                                std::sqrt(sDaspLL / n), std::sqrt(sDaspRR / n), corr,
                                std::sqrt(sChipL * sChipL / n), std::sqrt(sChipR * sChipR / n));
                    }
                    sDaspL = sDaspR = sDaspLL = sDaspRR = sDaspLR = sChipL = sChipR = 0;
                    sDaspWin = 0;
                }
                leftSum += dL * 0.3;
                rightSum += dR * 0.3;
            }
        }
        const int32_t left = leftEn ? static_cast<int32_t>(std::lround(leftSum * masterGain)) : 0;
        const int32_t mixedRight = rightEn ? static_cast<int32_t>(std::lround(rightSum * masterGain)) : 0;
        // Con 2 pantallas (DIP SW1:4 = Dos) la placa separa el sonido por monitor: el chip 0 (pan 1F, todo
        // izquierda) lleva el audio del monitor A y el chip 1 (pan 11, todo derecha) el del monitor B. La
        // ventana presenta solo el monitor A, asi que su audio (canal izquierdo de la mezcla) sale por los dos
        // altavoces. El segundo contexto y el chip 1 siguen ejecutandose igual (no se toca su sintesis).
        const bool twoScreens = m_gxtype4 && (dip[0] & 0x08) == 0;
        const int32_t right = twoScreens ? left : mixedRight;
        audio.push_back(static_cast<int16_t>(std::clamp(left, -32768, 32767)));
        audio.push_back(static_cast<int16_t>(std::clamp(right, -32768, 32767)));
        ++m_rungunAudioSamples;
    }
    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_AUDIO_DUMP=path.pcm): samples just generated, raw s16le stereo @48k
    if (Gx4Hot().audioDump) {
        if (const char *dumpPath = getenv("CPS2RECOMP_AUDIO_DUMP")) {
            static FILE *dump = fopen(dumpPath, "wb");
            if (dump && dumpFrom < audio.size()) {
                fwrite(audio.data() + dumpFrom, sizeof(int16_t), audio.size() - dumpFrom, dump);
            }
        }
    }
}

void Machine::GenerateK054539Audio() {
    if (!m_rungun) return;
    GenerateK054539AudioTo(m_rungunFrameStartSamples + static_cast<uint64_t>(m_rungunFrameSamples));
    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_AUDIO_TRACE=1): one line per frame with the gates that can mute the mix.
    if (Gx4Hot().audioTrace) {
        extern unsigned g_rgKeyonWrites, g_rgKeyoffWrites, g_rgNmiRises;
        const uint8_t *const r0 = m_rg.k539Regs[0], *const r1 = m_rg.k539Regs[1];
        fprintf(stderr, "ATRACE frame=%u vol=%u act=%02X g0=%02X g1=%02X kon0=%02X kon1=%02X smp=%d "
                        "sc=%02X tp0=%u nmiline=%u nmiclk=%u scyc=%llu konw=%u koffw=%u nmiw=%u zpc=%04X\n",
                frame, m_rg.k054321Volume, m_rg.k054321Active, r0[0x22F], r1[0x22F], r0[0x22C], r1[0x22C], m_rungunFrameSamples,
                m_rg.soundCtrl, m_rg.k539TimerPeriod[0], m_rg.nmiLine, m_rg.nmiClk,
                static_cast<unsigned long long>(soundCpu.cycles), g_rgKeyonWrites, g_rgKeyoffWrites, g_rgNmiRises, soundCpu.pc);
        g_rgKeyonWrites = g_rgKeyoffWrites = g_rgNmiRises = 0;
    }
}

void Machine::ScreenUpdate() {
    // MAME's screen_update: clear, ROZ + sprites (sprites + ROZ when sysreg bit 14 sets the title's priority),
    // then the TTL fix layer on top. The layers all draw pen indices into one framebuffer; only here is it
    // turned into the picture the port shows, through the palette the video mux selects.
    // MAME clears with m_palette->black_pen(), which is the index after every colour group (3072 here), not 0.
    std::fill(m_rg.framebuffer.begin(), m_rg.framebuffer.end(), static_cast<uint16_t>(kRgBlackPen));
    const bool spritesFirst = (m_rg.sysReg[0x08 / 2] & 0x4000) != 0;
    const bool wide = RungunWideActive();
    const bool fxActive = rungunFx.cfg.AnyEffect() || wide;
    const int targetW = wide ? rungun_fx::kWideWidth : kRgVisWidth;
    if (m_pictureWidth != targetW) {
        m_pictureWidth = targetW;
        const size_t needed = static_cast<size_t>(m_pictureWidth) * Video::kHeight;
        if (m_picture.size() < needed) {
            m_picture.resize(needed, 0xFF000000u);
        }
    }

    // (F2: the layers are also captured when a smooth presentation will re-render the court
    // between frames; capturing changes nothing in the picture drawn here)
    const bool captureLayers = fxActive || wantRozLayers;
    if (captureLayers) {
        rungunLayers.Reset(targetW, Video::kHeight);
        rungunLayers.lineMode = (m_rg.rozCtrl[7] & 0x0040) != 0;
        rungunLayers.spritesFirst = spritesFirst;
        // (what this frame's court was drawn from, kept for the interpolated re-render)
        m_rg.rozLineShown = m_rg.lineRam;
        std::copy(std::begin(m_rg.rozCtrl), std::end(m_rg.rozCtrl), std::begin(m_rg.rozCtrlShown));
        m_rg.rozPalShown = m_rg.displayPalette;
        m_rg.rozSnapSpritesFirst = spritesFirst;
        m_rg.rozSnapComposite = fxActive;
        m_rg.rozSnapBank = m_rg.singleScreen ? 0 : static_cast<int>((frame & 1) ^ 1);
        m_rg.rozSnapFrame = frame;
        m_rg.rozSnapValid = m_rg.lineRam.size() >= 8 && m_rg.displayPalette.size() >= 2048 &&
                            m_rg.k055673Ram.size() == 0x1000;
        // (F3: the sprite list and control registers as drawn, for the interpolated list)
        m_rg.sprShown = m_rg.k055673Ram;
        std::copy(std::begin(m_rg.spriteCtrl), std::end(m_rg.spriteCtrl), std::begin(m_rg.sprCtrlShown));
        // (the court tilemap bank this frame is drawn from: a strip of it is rewritten during
        // the frame for the next, so a re-render must use it as drawn, as with the line table)
        const size_t pixOff = static_cast<size_t>(m_rg.rozSnapBank) * 0x100000;
        const size_t pixBytes = std::min<size_t>(0x10000, m_rg.psacRam.size() > pixOff ? m_rg.psacRam.size() - pixOff : 0);
        m_rg.rozPixShown.assign(m_rg.psacRam.begin() + pixOff, m_rg.psacRam.begin() + pixOff + pixBytes);
    } else {
        rungunLayers.rozPens.clear();
        rungunLayers.spritePens.clear();
        rungunLayers.spriteOwner.clear();
        rungunLayers.ttlPens.clear();
        m_rg.rozSnapValid = false;
    }

    if (spritesFirst) {
        RenderSprites();
        RenderROZ();
    } else {
        RenderROZ();
        RenderSprites();
    }
    RenderTTL();
    if (captureLayers) {
        AnchorTtlWide();
    }

    const uint8_t *const pal = m_rg.displayPalette.data();
    if (fxActive) {
        // (F5: the state before this composite, for a synthesized picture's own composite)
        if (captureLayers && rungunFx.cfg.AnyEffect()) {
            rungunFx.SaveBaseline();
        }
        rungunFx.Composite(rungunLayers, pal, m_picture.data(), m_pictureWidth, frame);
        return;
    }

    // The visible window is 416x224 at (72,24) in the 512x264 framebuffer (the CCU's offsets, see kRgVisX/Y).
    const int rx = kRgVisX;
    const int ry = kRgVisY;
    // Not the video mux bank: MAME gives rungun two palette devices and only the mux bank's one receives writes
    // (palette_w), but the screen is always set_palette(m_palette), so the picture shown keeps showing the first
    // palette device's contents - the bank the writes land in only matters for the second, dual-screen output.
    // (Visible whenever the game writes a palette while the mux bank is 1, e.g. the attract fade at frame 1099.)
    for (int y = 0; y < Video::kHeight; ++y) {
        const uint16_t *const src = &m_rg.framebuffer[static_cast<size_t>(y + ry) * 512 + rx];
        uint32_t *const dst = &m_picture[static_cast<size_t>(y) * m_pictureWidth];
        for (int x = 0; x < 416 && x < m_pictureWidth; ++x) {
            const uint16_t pen = src[x];
            if (pen == kRgBlackPen) {
                dst[x] = 0xFF000000u;
            } else if (pen == kRgWhitePen) {
                dst[x] = 0xFFFFFFFFu;
            } else {
                const uint32_t group = pen / kRgPaletteEntries;
                const uint32_t index = pen % kRgPaletteEntries;
                const float contrast = group == 1 ? kRgShadowFactor
                                     : group == 2 ? kRgHighlightFactor : 1.0f;
                dst[x] = RungunColour(Word(&pal[index * 2]), contrast);
            }
        }
    }
}

// F3 (temporal smoothness, presentation only): the picture at fraction `t` between the frame
// just drawn and the one the board will draw next. The next frame's parameters are already
// in lineRam/rozCtrl and its sprite list already DMA'd into k055673Ram (the 68000 wrote them
// during the frame just run), so the court between them is exact geometry, interpolated line
// by line, and so are the sprites' positions and zooms; a sprite's pose is always the nearer
// frame's own. At t=0 this reproduces the drawn picture; anything that could make it differ
// (a tilemap bank or ROZ mode change, a camera jump, a sprite-control change, or no saved
// pre-frame FX state) declines. With effects on, F5: the composite runs from that saved
// state and the live one is put back, so a synthesis advances no particle or trail
bool Machine::SynthesizeRozFrame(double t, std::vector<uint32_t> &dst) {
    if (!m_rungun || !m_rg.rozSnapValid || m_rg.rozSnapSpritesFirst) {
        return false;
    }
    if (rungunFx.cfg.AnyEffect() && !rungunFx.HasBaseline()) {
        return false; // (no pre-frame temporal state saved: effects would not reproduce)
    }
    if (m_rg.rozSnapFrame + 1 != frame) {
        return false; // (not the frame just finished: its layers were replaced since)
    }
    const int bankNow = m_rg.singleScreen ? 0 : static_cast<int>((frame & 1) ^ 1);
    if (bankNow != m_rg.rozSnapBank) {
        return false;
    }
    const rungun_fx::Layers &layers = rungunLayers;
    const size_t pixels = static_cast<size_t>(m_pictureWidth) * Video::kHeight;
    if (layers.width != m_pictureWidth || layers.rozPens.size() != pixels || layers.spritePens.size() != pixels ||
        layers.ttlPens.size() != pixels || layers.shadowMask.size() != pixels) {
        return false;
    }
    const bool lineMode = (m_rg.rozCtrlShown[7] & 0x0040) != 0;
    if (m_rg.rozCtrl[6] != m_rg.rozCtrlShown[6] || (((m_rg.rozCtrl[7] & 0x0040) != 0) != lineMode)) {
        return false; // (the court is drawn a different way in the next frame)
    }
    if (m_rg.sprShown.size() != m_rg.k055673Ram.size() || m_rg.sprShown.empty() ||
        m_rg.spriteCtrl[0] != m_rg.sprCtrlShown[0] || m_rg.spriteCtrl[1] != m_rg.sprCtrlShown[1] ||
        m_rg.spriteCtrl[14] != m_rg.sprCtrlShown[14]) {
        return false; // (the sprite coordinate space changed between the frames)
    }
    t = std::clamp(t, 0.0, 1.0);
    auto lerp16 = [](int32_t from, int32_t to, double at) {
        return static_cast<int16_t>(std::lround(from + (to - from) * at));
    };

    std::vector<uint8_t> lineInterp;
    uint16_t ctrlInterp[0x10] = {};
    bool courtUnchanged = true; // (F4: table and camera identical in both frames, tilemap checked below)
    std::copy(std::begin(m_rg.rozCtrlShown), std::end(m_rg.rozCtrlShown), std::begin(ctrlInterp));
    if (lineMode) {
        if (m_rg.lineRam.size() != m_rg.rozLineShown.size() || m_rg.rozLineShown.size() < 8) {
            return false;
        }
        lineInterp = m_rg.rozLineShown;
        ctrlInterp[0] = ctrlInterp[1] = 0; // (the camera registers are folded into the starts below)
        const size_t words = m_rg.rozLineShown.size() / 2;
        for (size_t w = 0; w < words; ++w) {
            const size_t slot = w / 4; // (lineRam slots the visible rows read: (24..247) - 9, in RenderROZ)
            const bool guard = slot >= 15 && slot <= 238;
            int32_t from = 0, to = 0;
            if (w % 4 < 2) {
                const int reg = static_cast<int>(w % 4);
                from = static_cast<int16_t>(static_cast<uint16_t>(Word(&m_rg.rozLineShown[w * 2]) + m_rg.rozCtrlShown[reg]));
                to = static_cast<int16_t>(static_cast<uint16_t>(Word(&m_rg.lineRam[w * 2]) + m_rg.rozCtrl[reg]));
            } else {
                from = static_cast<int16_t>(Word(&m_rg.rozLineShown[w * 2]));
                to = static_cast<int16_t>(Word(&m_rg.lineRam[w * 2]));
            }
            if (guard && std::abs(to - from) > 8192) {
                return false; // (the camera cut or wrapped: no honest in-between)
            }
            if (from != to) {
                courtUnchanged = false;
            }
            SetWord(&lineInterp[w * 2], static_cast<uint16_t>(lerp16(from, to, t)));
        }
    } else {
        for (int reg = 0; reg < 6; ++reg) {
            const int32_t from = static_cast<int16_t>(m_rg.rozCtrlShown[reg]);
            const int32_t to = static_cast<int16_t>(m_rg.rozCtrl[reg]);
            if (std::abs(to - from) > 8192) {
                return false;
            }
            if (from != to) {
                courtUnchanged = false;
            }
            ctrlInterp[reg] = static_cast<uint16_t>(lerp16(from, to, t));
        }
    }

    // (F3: the sprite list between the drawn frame's and the next frame's. A matched sprite --
    // same slot first, else the nearest unmatched of the same colour within 8 px, same pose
    // preferred -- moves and zooms from one to the other, its pose always the nearer frame's;
    // a sprite with no match appears or disappears at the midpoint, never smeared between.
    // At t=0 this list is the drawn frame's, entry for entry)
    struct SprEnt {
        bool on = false;
        uint16_t w[8] = {};
        int x = 0, y = 0, color = 0;
        uint16_t code = 0;
    };
    auto decodeList = [](const std::vector<uint8_t> &ram) {
        std::vector<SprEnt> ents(256);
        for (size_t i = 0; i < ents.size() && (i + 1) * 16 <= ram.size(); ++i) {
            SprEnt &e = ents[i];
            for (int k = 0; k < 8; ++k) {
                e.w[k] = Word(&ram[i * 16 + k * 2]);
            }
            e.on = (e.w[0] & 0x8000) != 0;
            e.code = static_cast<uint16_t>(e.w[1] & 0xFFC0);
            e.y = e.w[2] & 0x3FF;
            e.x = e.w[3] & 0x3FF;
            e.color = e.w[6] & 0x1F;
        }
        return ents;
    };
    auto circDelta = [](int to, int from) {
        const int d = ((to - from) % 1024 + 1024) % 1024;
        return d >= 512 ? d - 1024 : d;
    };
    const std::vector<SprEnt> prevSpr = decodeList(m_rg.sprShown);
    const std::vector<SprEnt> nextSpr = decodeList(m_rg.k055673Ram);
    auto sprDist = [&](const SprEnt &a, const SprEnt &b) {
        return std::abs(circDelta(b.x, a.x)) + std::abs(circDelta(b.y, a.y));
    };
    std::vector<int> matchPrev(256, -1), matchNext(256, -1);
    for (int i = 0; i < 256; ++i) {
        if (prevSpr[i].on && nextSpr[i].on && prevSpr[i].color == nextSpr[i].color && sprDist(prevSpr[i], nextSpr[i]) <= 8) {
            matchPrev[i] = matchNext[i] = i;
        }
    }
    {
        struct Cand { int codeDiff, dist, i, j; };
        std::vector<Cand> cands;
        for (int i = 0; i < 256; ++i) {
            if (!prevSpr[i].on || matchPrev[i] >= 0) continue;
            for (int j = 0; j < 256; ++j) {
                if (!nextSpr[j].on || matchNext[j] >= 0 || prevSpr[i].color != nextSpr[j].color) continue;
                const int d = sprDist(prevSpr[i], nextSpr[j]);
                if (d <= 8) {
                    cands.push_back({prevSpr[i].code != nextSpr[j].code ? 1 : 0, d, i, j});
                }
            }
        }
        std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
            return a.codeDiff != b.codeDiff ? a.codeDiff < b.codeDiff
                   : a.dist != b.dist ? a.dist < b.dist
                   : a.i != b.i ? a.i < b.i : a.j < b.j;
        });
        for (const Cand &c : cands) {
            if (matchPrev[c.i] < 0 && matchNext[c.j] < 0) {
                matchPrev[c.i] = c.j;
                matchNext[c.j] = c.i;
            }
        }
    }
    std::vector<SprEnt> sprOut(256);
    std::vector<char> sprUsed(256, 0);
    // (F4: a sprite identical in both frames is not re-rendered below; its drawn pixels are
    // restored by owner after the moving ones are drawn)
    const bool ownerOk = layers.spriteOwner.size() == pixels && !rungunFx.cfg.AnyEffect(); // (with effects on, every sprite is re-rendered: their boxes drive shadows/particles in draw order)
    std::vector<char> sprStatic(256, 0);
    auto putSpr = [&](int slot, const SprEnt &e) {
        if (slot < 0 || slot >= 256 || sprUsed[slot]) {
            return false;
        }
        sprOut[slot] = e;
        sprUsed[slot] = 1;
        return true;
    };
    auto wrapAt = [](int from, int delta, double at) {
        const int v = from + static_cast<int>(std::lround(delta * at));
        return ((v % 1024) + 1024) % 1024;
    };
    for (int i = 0; i < 256; ++i) {
        if (matchPrev[i] >= 0) {
            const SprEnt &pn = prevSpr[i];
            const SprEnt &nn = nextSpr[matchPrev[i]];
            if (ownerOk && std::equal(std::begin(pn.w), std::end(pn.w), std::begin(nn.w))) {
                sprStatic[i] = 1;
                continue;
            }
            SprEnt e = t >= 0.5 ? nn : pn; // (the pose is the nearer frame's own)
            e.x = wrapAt(pn.x, circDelta(nn.x, pn.x), t);
            e.y = wrapAt(pn.y, circDelta(nn.y, pn.y), t);
            e.w[2] = static_cast<uint16_t>((e.w[2] & ~0x3FF) | e.y);
            e.w[3] = static_cast<uint16_t>((e.w[3] & ~0x3FF) | e.x);
            for (int wk = 4; wk < 6; ++wk) {
                if (pn.w[wk] && nn.w[wk]) {
                    const long v = std::lround(pn.w[wk] + (static_cast<int>(nn.w[wk]) - pn.w[wk]) * t);
                    e.w[wk] = static_cast<uint16_t>(std::clamp<long>(v, 1, 0x3FF));
                }
            }
            putSpr(i, e);
        } else if (prevSpr[i].on && t < 0.5) {
            putSpr(i, prevSpr[i]);
        }
    }
    for (int j = 0; j < 256; ++j) {
        if (nextSpr[j].on && matchNext[j] < 0 && t >= 0.5 && !putSpr(j, nextSpr[j])) {
            for (int slot = 0; slot < 256; ++slot) {
                if (putSpr(slot, nextSpr[j])) {
                    break;
                }
            }
        }
    }
    std::vector<uint8_t> sprInterp(m_rg.sprShown.size(), 0);
    for (int i = 0; i < 256; ++i) {
        if (!sprUsed[i]) continue;
        for (int k = 0; k < 8; ++k) {
            SetWord(&sprInterp[i * 16 + k * 2], sprOut[i].w[k]);
        }
    }

    // (the interpolated court, rendered with the board's own renderer into a scratch
    // framebuffer; the live line table, camera and framebuffer are put back below. F4: when
    // neither the table/camera nor the tilemap changed, the drawn court pens already are the
    // interpolated ones and the re-render is skipped)
    m_rg.synthRozSave = layers.rozPens;
    const size_t pixOff = static_cast<size_t>(m_rg.rozSnapBank) * 0x100000;
    const bool pixSwapped = m_rg.rozPixShown.size() == 0x10000 && pixOff + 0x10000 <= m_rg.psacRam.size();
    const bool pixSame = pixSwapped && std::memcmp(m_rg.rozPixShown.data(), &m_rg.psacRam[pixOff], 0x10000) == 0;
    if (!(courtUnchanged && pixSame)) {
        std::vector<uint8_t> lineLive = std::move(m_rg.lineRam);
        uint16_t ctrlLive[0x10] = {};
        std::copy(std::begin(m_rg.rozCtrl), std::end(m_rg.rozCtrl), std::begin(ctrlLive));
        if (lineMode) {
            m_rg.lineRam = lineInterp;
        }
        std::copy(std::begin(ctrlInterp), std::end(ctrlInterp), std::begin(m_rg.rozCtrl));
        if (m_rg.synthFb.size() != m_rg.framebuffer.size()) {
            m_rg.synthFb.assign(m_rg.framebuffer.size(), static_cast<uint16_t>(kRgBlackPen));
        } else {
            std::fill(m_rg.synthFb.begin(), m_rg.synthFb.end(), static_cast<uint16_t>(kRgBlackPen));
        }
        std::swap(m_rg.synthFb, m_rg.framebuffer);
        // (the court tilemap as drawn, in place of the strip the game has since rewritten)
        if (pixSwapped) {
            m_rg.synthPixSave.assign(m_rg.psacRam.begin() + pixOff, m_rg.psacRam.begin() + pixOff + 0x10000);
            std::copy(m_rg.rozPixShown.begin(), m_rg.rozPixShown.end(), m_rg.psacRam.begin() + pixOff);
        }
        RenderROZ();
        if (pixSwapped) {
            std::copy(m_rg.synthPixSave.begin(), m_rg.synthPixSave.end(), m_rg.psacRam.begin() + pixOff);
        }
        std::swap(m_rg.synthFb, m_rg.framebuffer);
        m_rg.lineRam = std::move(lineLive);
        std::copy(std::begin(ctrlLive), std::end(ctrlLive), std::begin(m_rg.rozCtrl));
    }

    // (the sprites, re-rendered from the interpolated list with the board's own renderer;
    // the drawn frame's sprite layers and the live list are put back below)
    m_rg.synthSprSavePens = rungunLayers.spritePens;
    m_rg.synthSprSaveZ = rungunLayers.spriteZ;
    m_rg.synthSprSaveShadow = rungunLayers.shadowMask;
    m_rg.synthSprSaveOwner = rungunLayers.spriteOwner;
    m_rg.synthSprSaveBoxes = rungunLayers.sprites;
    std::vector<uint8_t> sprLive = std::move(m_rg.k055673Ram);
    m_rg.k055673Ram = sprInterp;
    std::fill(rungunLayers.spritePens.begin(), rungunLayers.spritePens.end(), rungun_fx::kEmptyPen);
    std::fill(rungunLayers.spriteZ.begin(), rungunLayers.spriteZ.end(), uint8_t{0});
    std::fill(rungunLayers.shadowMask.begin(), rungunLayers.shadowMask.end(), uint8_t{0});
    if (ownerOk) {
        std::fill(rungunLayers.spriteOwner.begin(), rungunLayers.spriteOwner.end(), int16_t{-1});
    }
    rungunLayers.sprites.clear();
    if (m_rg.synthFb.size() != m_rg.framebuffer.size()) {
        m_rg.synthFb.assign(m_rg.framebuffer.size(), static_cast<uint16_t>(kRgBlackPen));
    }
    std::swap(m_rg.synthFb, m_rg.framebuffer);
    RenderSprites();
    std::swap(m_rg.synthFb, m_rg.framebuffer);
    m_rg.k055673Ram = std::move(sprLive);
    if (ownerOk) {
        // (F4: the sprites that did not change keep their drawn pixels, restored by owner
        // where no nearer interpolated sprite covers them)
        for (size_t i = 0; i < pixels; ++i) {
            const int16_t ow = m_rg.synthSprSaveOwner[i];
            if (ow < 0 || !sprStatic[ow]) {
                continue;
            }
            if (m_rg.synthSprSavePens[i] != rungun_fx::kEmptyPen &&
                (rungunLayers.spritePens[i] == rungun_fx::kEmptyPen || m_rg.synthSprSaveZ[i] > rungunLayers.spriteZ[i])) {
                rungunLayers.spritePens[i] = m_rg.synthSprSavePens[i];
                rungunLayers.spriteZ[i] = m_rg.synthSprSaveZ[i];
                rungunLayers.spriteOwner[i] = ow;
            }
            if (m_rg.synthSprSaveShadow[i] && !rungunLayers.shadowMask[i]) {
                rungunLayers.shadowMask[i] = m_rg.synthSprSaveShadow[i];
                if (rungunLayers.spriteOwner[i] < 0 && m_rg.synthSprSavePens[i] == rungun_fx::kEmptyPen) {
                    rungunLayers.spriteOwner[i] = ow;
                }
            }
        }
        // (and their boxes, in the drawn frame's original order: the effects read them in
        // that order, and a synthesis must reproduce it at t=0)
        if (!m_rg.synthSprSaveBoxes.empty() || !rungunLayers.sprites.empty()) {
            std::vector<int> byEntry(256, -1);
            for (size_t i = 0; i < rungunLayers.sprites.size(); ++i) {
                const int e = rungunLayers.sprites[i].entry;
                if (e >= 0 && e < 256 && byEntry[e] < 0) {
                    byEntry[e] = static_cast<int>(i);
                }
            }
            std::vector<char> usedBox(rungunLayers.sprites.size(), 0);
            std::vector<rungun_fx::SpriteBox> merged;
            merged.reserve(m_rg.synthSprSaveBoxes.size() + rungunLayers.sprites.size());
            for (const rungun_fx::SpriteBox &box : m_rg.synthSprSaveBoxes) {
                const int e = box.entry;
                if (e >= 0 && e < 256 && sprStatic[e]) {
                    merged.push_back(box);
                } else if (e >= 0 && e < 256 && byEntry[e] >= 0) {
                    merged.push_back(rungunLayers.sprites[byEntry[e]]);
                    usedBox[byEntry[e]] = 1;
                }
                // (a drawn box with no interpolated counterpart has left the picture)
            }
            for (size_t i = 0; i < rungunLayers.sprites.size(); ++i) {
                if (!usedBox[i]) {
                    merged.push_back(rungunLayers.sprites[i]);
                }
            }
            rungunLayers.sprites = std::move(merged);
        }
    }

    dst.assign(pixels, 0xFF000000u);
    if (m_rg.rozSnapComposite) {
        // (the compositor over the layers, court and sprites replaced; with effects on, from
        // the drawn frame's own temporal state, put back after: a synthesis advances nothing)
        if (rungunFx.cfg.AnyEffect()) {
            rungunFx.PushState();
            rungunFx.RestoreBaseline();
            rungunFx.Composite(layers, m_rg.rozPalShown.data(), dst.data(), m_pictureWidth, m_rg.rozSnapFrame);
            rungunFx.PopState();
        } else {
            rungunFx.Composite(layers, m_rg.rozPalShown.data(), dst.data(), m_pictureWidth, m_rg.rozSnapFrame);
        }
    } else {
        // (the drawn frame's own conversion, with the interpolated court where nothing of
        // the drawn frame is over it: a sprite, then the text, then the court's shadow)
        const uint8_t *const pal = m_rg.rozPalShown.data();
        for (size_t i = 0; i < pixels; ++i) {
            uint32_t pen = kRgBlackPen;
            if (layers.ttlPens[i] != rungun_fx::kEmptyPen) {
                pen = layers.ttlPens[i];
            } else if (layers.spritePens[i] != rungun_fx::kEmptyPen) {
                pen = layers.spritePens[i];
            } else if (layers.rozPens[i] != rungun_fx::kEmptyPen) {
                pen = layers.rozPens[i];
                if (layers.shadowMask[i] && pen < kRgPaletteEntries) {
                    pen += kRgPaletteEntries;
                }
            }
            if (pen == kRgBlackPen) {
                dst[i] = 0xFF000000u;
            } else if (pen == kRgWhitePen) {
                dst[i] = 0xFFFFFFFFu;
            } else {
                const uint32_t group = pen / kRgPaletteEntries;
                const uint32_t index = pen % kRgPaletteEntries;
                const float contrast = group == 1 ? kRgShadowFactor
                                       : group == 2 ? kRgHighlightFactor : 1.0f;
                dst[i] = RungunColour(Word(&pal[index * 2]), contrast);
            }
        }
    }
    rungunLayers.rozPens = std::move(m_rg.synthRozSave);
    rungunLayers.spritePens = std::move(m_rg.synthSprSavePens);
    rungunLayers.spriteZ = std::move(m_rg.synthSprSaveZ);
    rungunLayers.shadowMask = std::move(m_rg.synthSprSaveShadow);
    rungunLayers.spriteOwner = std::move(m_rg.synthSprSaveOwner);
    rungunLayers.sprites = std::move(m_rg.synthSprSaveBoxes);
    return true;
}

void Machine::RungunVBlank() {
    // MAME's rng_interrupt(): dma the sprites and ask for IRQ5 at the start of vertical blanking. The source is
    // the bank the display is showing, not the bank sysreg bit 7 gives the 68000 for its own object-RAM window.
    const int bank = m_rg.singleScreen ? 1 : static_cast<int>((frame & 1) ^ 1); // the DMA source follows the
                                                                                // displayed bank, same parity
    const uint8_t *const src = &m_rg.spriteRam[bank * 0x2000];
    std::copy(src, src + m_rg.k055673Ram.size(), m_rg.k055673Ram.begin());
    if (m_rg.irq5Enable) {
        cpu.SetInterruptLevel(5);
    }
}

void Machine::GxType4VBlank() {
    // Frame boundary at the blanking line: frame flag toggle (the EC0002 parity the handlers read).
    // IRQ1 is NOT raised here: MAME raises it from the scanline-240 timer callback, together with the
    // sprite DMA start (see RunLine), gated by (wrport1_1 & 0x81) == 0x81 || syncen & 1. Raising it
    // here as well took the handler twice per frame and ran every task at double speed; raising it
    // only here read the parity after this toggle, where MAME's line-240 handler reads the parity
    // toggled at the previous frame boundary. The toggle itself stays here (the EC0002 behaviour
    // validated with it); only the raise moves to RunLine.
    TraceFrame() = frame;
    m_gx4.frame++;
    m_gx4.frameFlag ^= 1;

    // The object DMA start belongs to scanline 240 (MAME's konamigx_type4_scanline calls
    // dmastart_callback there, beside IRQ1), so it is started in RunLine at that line, not here at the
    // frame's end. The transfer itself is not a copy MAME performs for this board
    // (konamigx_mixer_init(*m_screen, 0): the sprite RAM the game writes is the one that is rendered),
    // but its end still drops the busy flag and asks for IRQ3, which is what the game's sprite-list
    // work (the handler at 20358C, autovector 27) hangs off.
}

// GX505 Type 4 left (presented) screen update, first slice: the four K056832 tilemap layers over
// the main palette. Both contexts run internally (the demux in MAME also updates the right screen
// on alternate frames from the sub palette); presentation shows the left screen only.
// Layer association/rects/scroll follow k056832_device (update_page_layout, get_tile_info);
// tile code transform follows konamigx type2_tile_callback (tilebanks + mixer colorbase <<6).
// PSAC2 (K053936GP) renderer into an arbitrary buffer, with an optional horizontal
// camera shift in pixels (dx). Extracted from GxType4ScreenUpdate so the 16:9 path can
// render the same PSAC at 512 with the 384 view centred. The caller must already have
// swapped m_gx4.psacRam to the bank/state being drawn (or pass that pointer explicitly).
void Machine::GxType4DrawPsacTo(uint32_t* dst, int dstW, int dx,
                               const uint16_t* ctrl, const uint8_t* lr, size_t lrSize,
                               const uint8_t* psacRam, size_t psacRamSize, bool logIt) {
    if (dst == nullptr || dstW <= 0) return;
    if (m_gx4.rozGfx.empty() || psacRam == nullptr ||
        !((ctrl[6] & 0x0040) || ctrl[2] || ctrl[3] || ctrl[4] || ctrl[5]))
        return;
    auto palRGB = [&](unsigned pen) -> uint32_t {
        pen &= 8191;
        const uint8_t *p = &m_gx4.paletteMain[pen * 4];
        return 0xFF000000u | (static_cast<uint32_t>(p[3]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[1];
    };
    auto mixReg = [&](unsigned r) -> unsigned {
        return (m_gx4.mixerRegsShown[r] >> 8) & 0xFF;
    };
    const uint16_t c6 = ctrl[7], c7 = ctrl[6];
    const int psacColourBase = static_cast<int>(mixReg(29)) << 4; // K55_PALBASE_SUB2
    auto psacPixel = [&](uint32_t ux, uint32_t uy, uint32_t &out) {
        const int sx = static_cast<int>((ux >> 16) & 0x1FFF);
        const int sy = static_cast<int>((uy >> 16) & 0x1FFF);
        const int offs = sy * 2048 + sx;
        if (offs >= 2048 * 2048) return;
        const int rowp = offs >> 11, colp = offs & 2047;
        const int tx = colp >> 4, ty = rowp >> 4;
        const int tidx = tx * 128 + ty; // TILEMAP_SCAN_COLS
        const size_t base = static_cast<size_t>(tidx / 2) * 4;
        if (base + 3 >= psacRamSize) return;
        const uint32_t word = (static_cast<uint32_t>(Word(&psacRam[base])) << 16) | Word(&psacRam[base + 2]);
        unsigned tileno, col;
        bool flipX, flipY;
        if (tidx & 1) {
            tileno = word & 0x1FFF; col = (word >> 13) & 1; flipX = (word >> 14) & 1; flipY = (word >> 15) & 1;
        } else {
            tileno = (word >> 16) & 0x1FFF; col = (word >> 29) & 1; flipX = (word >> 30) & 1; flipY = (word >> 31) & 1;
        }
        int subX = colp & 15, subY = rowp & 15;
        if (flipX) subX = 15 - subX;
        if (flipY) subY = 15 - subY;
        const size_t gfxOff = static_cast<size_t>(tileno) * 256 + static_cast<size_t>(subX) * 16 + static_cast<size_t>(subY);
        if (gfxOff >= m_gx4.rozGfx.size()) return;
        const unsigned pen = m_gx4.rozGfx[gfxOff];
        if (!pen) return;
        const int colour = psacColourBase + static_cast<int>(col);
        out = palRGB((0x1800 + colour * 256 + static_cast<int>(pen)) & 8191);
    };
    constexpr int kPsacOffX = -36, kPsacOffY = -1; // konamigx_type4_sd2 K053936GP_set_offset
    unsigned psacDrawn = 0;
    auto drawPsacRow = [&](int row, uint32_t ucx, uint32_t ucy, uint32_t stepX, uint32_t stepY) {
        uint32_t *dstRow = &dst[static_cast<size_t>(row) * dstW];
        for (int lx = 0; lx < dstW; lx++) {
            uint32_t col = 0;
            psacPixel(ucx, ucy, col);
            if (col) { dstRow[lx] = col; psacDrawn++; }
            ucx += stepX;
            ucy += stepY;
        }
    };
    if (c7 & 0x0040) {
        // Line ("super") mode: per-scanline start/increments from line RAM.
        for (int row = 0; row < Video::kHeight; row++) {
            const int y = row + 16;
            const size_t li = static_cast<size_t>(y & 0x1FF) * 4;
            if ((li + 3) * 2 + 1 >= lrSize) continue;
            const uint16_t l0 = Word(&lr[(li + 1) * 2]);
            const uint16_t l1 = Word(&lr[li * 2]);
            int incXX = static_cast<int16_t>(Word(&lr[(li + 3) * 2]));
            int incXY = static_cast<int16_t>(Word(&lr[(li + 2) * 2]));
            if (c6 & 0x8000) incXX <<= 8;
            if (c6 & 0x0080) incXY <<= 8;
            uint32_t startX = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(static_cast<uint16_t>(l0 + ctrl[1]))) << 8);
            uint32_t startY = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(static_cast<uint16_t>(l1 + ctrl[0]))) << 8);
            startX -= static_cast<uint32_t>(kPsacOffX * incXX);
            startY -= static_cast<uint32_t>(kPsacOffX * incXY);
            // (horizontal camera shift dx in destination pixels: source moves dx steps along the row vector)
            startX -= static_cast<uint32_t>(dx * incXX);
            startY -= static_cast<uint32_t>(dx * incXY);
            drawPsacRow(row, startX << 5, startY << 5, static_cast<uint32_t>(incXX) << 5, static_cast<uint32_t>(incXY) << 5);
        }
    } else {
        // Simple mode: per-line increments from the control registers (mismo swap de pares).
        int incYX = static_cast<int16_t>(ctrl[3]);
        int incYY = static_cast<int16_t>(ctrl[2]);
        int incXX = static_cast<int16_t>(ctrl[5]);
        int incXY = static_cast<int16_t>(ctrl[4]);
        if (c6 & 0x4000) { incYX <<= 8; incYY <<= 8; }
        if (c6 & 0x0040) { incXX <<= 8; incXY <<= 8; }
        uint32_t startX = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(ctrl[1])) << 8);
        uint32_t startY = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(ctrl[0])) << 8);
        startX -= static_cast<uint32_t>(kPsacOffY * incYX);
        startY -= static_cast<uint32_t>(kPsacOffY * incYY);
        startX -= static_cast<uint32_t>(kPsacOffX * incXX);
        startY -= static_cast<uint32_t>(kPsacOffX * incXY);
        // (horizontal camera shift dx in destination pixels: source moves dx steps along the X vector)
        startX -= static_cast<uint32_t>(dx * incXX);
        startY -= static_cast<uint32_t>(dx * incXY);
        for (int row = 0; row < Video::kHeight; row++) {
            const int y = row + 16;
            const uint32_t ucx = (startX + static_cast<uint32_t>(y * incYX)) << 5;
            const uint32_t ucy = (startY + static_cast<uint32_t>(y * incYY)) << 5;
            drawPsacRow(row, ucx, ucy, static_cast<uint32_t>(incXX) << 5, static_cast<uint32_t>(incXY) << 5);
        }
    }
    if (logIt && Gx4Hot().vtrace)
        fprintf(stderr, "GX4 PSAC frame=%llu drawn=%u rozGfx=%zu psacRam=%zu c6=%04X c7=%04X\n",
                static_cast<unsigned long long>(frame), psacDrawn, m_gx4.rozGfx.size(), psacRamSize, c6, c7);
}

void Machine::GxType4ScreenUpdate() {
    // Native left screen is 384x224. 16:9 (rng2_wide169) renders the SAME big picture at 512 wide
    // with the 384 view centred (xshift=64): the K056832 layers are 512-px pages whose off-screen
    // 64 columns left/right hold real tiles, the PSAC is a 2048x2048 map (camera shifted dx=64)
    // and the sprites keep their world coordinates (+64). So the side margins show the real scene
    // (crowd/stands, court, sprites), not a paste; the 384 centre (x=64..447) is identical to 4:3.
    const bool wide16 = gx4Wide169;
    const int H = 224;
    const int W = wide16 ? 512 : 384;
    const int xshift = wide16 ? 64 : 0;
    if (m_pictureWidth != W) m_pictureWidth = W;
    if (m_picture.size() < static_cast<size_t>(W) * H) m_picture.resize(static_cast<size_t>(W) * H, 0xFF000000u);
    auto palRGB = [&](unsigned pen) -> uint32_t {
        pen &= 8191;
        const uint8_t *p = &m_gx4.paletteMain[pen * 4];
        // Paleta almacenada [0,R,G,B] (verificado contra MAME, ESTADO_ACTUAL.md).
        // Formato interno de la codebase: 0xAABBGGRR (byte bajo = R), el que esperan
        // la textura SDL (XBGR8888), el escritor PNG, RIFE y el HUD. Antes se
        // empaquetaba con R/B intercambiados (sprites azulados).
        return 0xFF000000u | (static_cast<uint32_t>(p[3]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[1];
    };
    // K055555 registers are byte registers addressed by word offset on the 16-bit bus
    // (MAME K055555_word_w: regnum = word offset, value = high byte): reg r is the high
    // byte of mixerRegs[r] in our word storage.
    auto mixReg = [&](unsigned r) -> unsigned {
        return (m_gx4.mixerRegsShown[r] >> 8) & 0xFF;
    };
    static const std::vector<uint64_t> dumpFrames = [] {
        std::vector<uint64_t> v{2000};
        if (const char *e = getenv("CPS2RECOMP_GX4_DUMPFRAMES")) {
            for (const char *p = e; *p;) {
                char *end = nullptr;
                unsigned long long f = strtoull(p, &end, 10);
                if (end != p) v.push_back(f);
                p = end && (*end == ',' || *end == ' ') ? end + 1 : end;
                if (!end || !*end) break;
            }
        }
        return v;
    }();
    if (Gx4Hot().vtrace && std::find(dumpFrames.begin(), dumpFrames.end(), frame) != dumpFrames.end()) {
        fprintf(stderr,
                "GX4 SPRSTATE frame=%llu flag=%u psacBank=%02X live=%04X/%04X/%04X shown=%04X/%04X/%04X prev=%04X/%04X/%04X\n",
                static_cast<unsigned long long>(frame), m_gx4.frameFlag, m_gx4.psacBank,
                m_gx4.spriteRegs[12], m_gx4.spriteRegs[13], m_gx4.spriteRegs[14],
                m_gx4.spriteRegsDisplay[12], m_gx4.spriteRegsDisplay[13], m_gx4.spriteRegsDisplay[14],
                m_gx4.spriteRegsPrev[12], m_gx4.spriteRegsPrev[13], m_gx4.spriteRegsPrev[14]);
        fprintf(stderr, "GX4 VTRACE regs:");
        for (unsigned i = 0; i < 0x20; i++) fprintf(stderr, " %04X", m_gx4.k056832Regs[i]);
        fprintf(stderr, "\nGX4 VTRACE banks:");
        for (unsigned i = 0; i < 0x10; i++) fprintf(stderr, " %04X", m_gx4.k056832Banks[i]);
        fprintf(stderr, "\nGX4 VTRACE mixer:");
        for (unsigned i = 0; i < 0x20; i++) fprintf(stderr, " %04X", m_gx4.mixerRegs[i]);
        fprintf(stderr, "\nGX4 VTRACE shown disp=%02X shownRoz6=%04X shownRoz7=%04X shownBank=%04X\n",
                (m_gx4.mixerRegsShown[45] >> 8) & 0xFF, m_gx4.rozCtrlShown[6], m_gx4.rozCtrlShown[7], m_gx4.psacBankShown);
        fprintf(stderr, "GX4 VTRACE tilemap nonzero words per page:");
        for (int pg = 0; pg < 17; pg++) {
            unsigned nz = 0;
            for (unsigned wi = 0; wi < 0x1000; wi++) if (Word(&m_gx4.tilemapRam[(pg * 0x1000 + wi) * 2])) nz++;
            fprintf(stderr, " %u", nz);
        }
        fprintf(stderr, "\n");
        char dumpName[64];
        snprintf(dumpName, sizeof(dumpName), frame == 2000 ? "gx4_chipram_dump.bin" : "gx4_chipram_dump_%llu.bin",
                 static_cast<unsigned long long>(frame));
        if (FILE *df = fopen(dumpName, "wb")) {
            fwrite(m_gx4.tilemapRam.data(), 1, m_gx4.tilemapRam.size(), df);
            fwrite(m_gx4.paletteMain.data(), 1, m_gx4.paletteMain.size(), df);
            fwrite(m_gx4.k056832Regs, 2, 0x20, df);
            fwrite(m_gx4.k056832Banks, 2, 0x10, df);
            fwrite(m_gx4.mixerRegs, 2, 0x80, df);
            fwrite(m_gx4.psacRam.data() + ((m_gx4.psacBank & 0x10) ? 0x8000 : 0), 1, 0x8000, df);
            fwrite(m_gx4.lineRam.data(), 1, m_gx4.lineRam.size(), df);
            fwrite(m_gx4.rozCtrl, 2, 0x10, df);
            fwrite(m_gx4.spriteRam.data(), 1, m_gx4.spriteRam.size(), df);
            fwrite(m_gx4.spriteCtrl, 2, 0x10, df);
            fwrite(&m_gx4.psacBank, 2, 1, df);
            fwrite(m_gx4.spriteRegs, 2, 0x10, df);
            fwrite(m_gx4.alphaRegs, 2, 0x20, df);
            // paletteSub appended at the end (0x8000 bytes) so every existing
            // offset in the dump format stays valid; new size = 258562 bytes.
            fwrite(m_gx4.paletteSub.data(), 1, m_gx4.paletteSub.size(), df);
            // 16:9 diagnostic suffix (appended, existing offsets untouched):
            // psacBankShown (2 B) + psacRamShown (0x8000 B) = 0x8002 bytes.
            fwrite(&m_gx4.psacBankShown, 2, 1, df);
            fwrite(m_gx4.psacRamShown.data(), 1, m_gx4.psacRamShown.size(), df);
            fclose(df);
        }
    }

    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_GX4_PSACPAR=1): per-frame PSAC2 state at the render point,
    // to pin down which parity the game programs for which monitor during the demo (the presented
    // single-monitor render must use the state of ITS period, not the live one). Logs one line per
    // frame and dumps lineRam+rozCtrl+psacBank per parity into psacpar/ for the frames asked in
    // CPS2RECOMP_GX4_PSACPARFRAMES=2300,2600.
    static const bool psacParLog = getenv("CPS2RECOMP_GX4_PSACPAR") != nullptr;
    if (psacParLog) {
        static unsigned long long lastFrameLogged = 0;
        if (frame != lastFrameLogged) {
            lastFrameLogged = frame;
            static FILE *pf = nullptr;
            if (!pf) pf = fopen("gx4_psacpar.log", "w");
            unsigned h = 0;
            for (uint8_t v : m_gx4.lineRam) h = h * 31u + v;
            fprintf(pf, "%llu flag=%u bank=%02X ctrl=%04X %04X %04X %04X %04X %04X %04X %04X lr=%08X\n",
                    frame, m_gx4.frameFlag, m_gx4.psacBank,
                    m_gx4.rozCtrl[0], m_gx4.rozCtrl[1], m_gx4.rozCtrl[2], m_gx4.rozCtrl[3],
                    m_gx4.rozCtrl[4], m_gx4.rozCtrl[5], m_gx4.rozCtrl[6], m_gx4.rozCtrl[7], h);
            if (frame % 200 == 0) fflush(pf);
            static unsigned long long parFrom = 0, parTo = 0;
            static bool parRangeRead = false;
            if (!parRangeRead) {
                parRangeRead = true;
                if (const char *r = getenv("CPS2RECOMP_GX4_PSACPARFRAMES")) {
                    parFrom = strtoull(r, nullptr, 10);
                    if (const char *c = strchr(r, ',')) parTo = strtoull(c + 1, nullptr, 10);
                    else parTo = parFrom + 400;
                }
            }
            if (frame >= parFrom && frame < parTo) {
                static bool dirMade = false;
                if (!dirMade) { dirMade = true; }
                char name[64];
                snprintf(name, sizeof(name), "psacpar/gx4_%06llu_f%u.bin", frame, m_gx4.frameFlag);
                if (FILE *df = fopen(name, "wb")) {
                    fwrite(m_gx4.lineRam.data(), 1, m_gx4.lineRam.size(), df);
                    fwrite(m_gx4.rozCtrl, 2, 0x10, df);
                    fwrite(&m_gx4.psacBank, 2, 1, df);
                    fwrite(m_gx4.psacRam.data() + ((m_gx4.psacBank & 0x10) ? 0x8000 : 0), 1, 0x8000, df);
                    fclose(df);
                }
            }
        }
    }

    // Presentacion de un solo monitor (fix "mezcla de los dos monitores"): el juego alterna los
    // datos de los dos monitores cada frame (los HUD lo delatan: par = ORLANDO a la izquierda =
    // monitor A; impar = PHOENIX a la izquierda = monitor B; medido en corrida 1:1 pcbpar,
    // frames 2150-2600) y MAME los separa por paridad en screen_update_konamigx_left/right
    // (konamigx_v.cpp), presentando cada monitor fisico solo su paridad (tempbitmap persistente).
    // Nuestro exe presentaba las dos paridades alternas en una sola imagen (parpadeo A/B en
    // vivo; invisible en capturas de paso 10, siempre pares). Presentamos solo el monitor A
    // (la paridad validada contra MAME desde siempre). OJO: el frame interno aqui lleva la
    // paridad OPUESTA al numero de captura --shot-every (con RunAhead la captura N muestra el
    // render interno N+1; verificado con las corridas pcbfix), asi que el monitor A son los
    // frames internos IMPARES. CPS2RECOMP_GX4_PRESENT_BOTH=1 restaura el comportamiento antiguo
    // para diagnostico. El bloque de dumps VTRACE de arriba ya se ejecuto, asi que los volcados
    // siguen funcionando. El gate va ANTES del fill de fondo: si se saltase solo el render, el
    // fill dejaria la imagen en el color de fondo en los frames retenidos.
    static const bool presentBoth = getenv("CPS2RECOMP_GX4_PRESENT_BOTH") != nullptr;
    if (!presentBoth && (frame & 1) == 0) {
        // (held frame: keep the previous 512-wide composite instead of exposing its bytes as 384 wide)
        if (gx4Wide169) m_pictureWidth = 512;
        return;
    }
    // TEMPORARY DIAGNOSTIC: retirado el rastreo por sprite (SPRTRACE/SREGTRACE/SPRROLL) del diagnostico
    // del bloque lavanda 2026-12-21.
    const uint32_t bg = palRGB((mixReg(0) << 6) & 8191);
    std::fill(m_picture.begin(), m_picture.begin() + static_cast<size_t>(W) * H, bg);
    m_gx4.hudMask.assign(static_cast<size_t>(W) * H, 0);
    // Mixer INPUT_ENABLES (reg 45): bits 5/6 enable the PSAC SUB1/SUB2 layers. Gameplay and the
    // PSAC-driven attract screens run with SUB2 on (0x5F/0x57); the full-screen 4:3 art screens
    // (title, logos, TOP RANKING, FBI, team select, stats) run with 0x0F/0x13/0x1C/0x1F, where
    // the K053936 still holds the camera of the previous scene. In 16:9 the PSAC is drawn only
    // when the mixer enables it, and on those 4:3-art screens the tile layers are clipped to
    // their authored 384-column window, so the menu shows as a clean centred 4:3 picture instead
    // of a cut-out with the arena leaking into the margins.
    static constexpr int kOffX[4] = {-29, -27, -26, -24}; // konamigx_type4_sd2 set_layer_offs x
    static constexpr int kOffY[4] = {-1, -1, -1, -1};
    static constexpr int kPlaneOff[8] = {56, 24, 40, 8, 48, 16, 32, 0}; // charlayout8
    static constexpr int kShiftMasks[4][4] = {{6, 0x3F, 0, 0x00}, {4, 0x0F, 2, 0x30}, {2, 0x03, 2, 0x3C}, {0, 0x00, 2, 0x3F}};
    const int fbits = (m_gx4.k056832Regs[3] >> 6) & 3;

    // Page -> layer association (update_page_layout): default on, unless a layer spans the full map.
    int assoc[16];
    for (int i = 0; i < 16; i++) assoc[i] = 0;
    bool associate = true;
    int lx[4], ly[4], lw[4], lh[4];
    for (int layer = 0; layer < 4; layer++) {
        ly[layer] = (m_gx4.k056832Regs[8 + layer] & 0x18) >> 3;
        lh[layer] = m_gx4.k056832Regs[8 + layer] & 3;
        lx[layer] = (m_gx4.k056832Regs[12 + layer] & 0x18) >> 3;
        lw[layer] = m_gx4.k056832Regs[12 + layer] & 3;
        if (!lx[layer] && !ly[layer] && lw[layer] == 3 && lh[layer] == 3) associate = false;
    }
    if (associate) {
        for (int layer = 0; layer < 4; layer++) {
            for (int r = 0; r <= lh[layer]; r++) {
                for (int c = 0; c <= lw[layer]; c++) {
                    assoc[(((ly[layer] + r) & 3) << 2) | ((lx[layer] + c) & 3)] = layer;
                }
            }
        }
    }

    // PSAC2 (K053936GP zoom_draw, sd2 offsets -36,-1): the SUB1 layer. In the mixer it is drawn
    // before the K056832 layers (PRIINP_9), which then paint over it. Tile info is MAME's
    // get_gx_psac_tile_info on the u32 words at F00000; graphics are bglayout_8bpp (pen = the
    // byte at tileno*256 + subx*16 + suby). The palette index carries the gfx_type4 decode
    // colour base 0x1800 (validated against the MAME 1787 gameplay frame). Source coordinates
    // wrap modulo the 2048x2048 pixmap, as the validated offline render of that frame shows.
    // Enable: MAME's rushingheroes_hack draws this layer regardless of K55_INPUT_ENABLES, and
    // the game indeed never sets the SUB1 bit (0x20) in any dumped frame, while SUB2 (0x40) is
    // set during the demo. The real enable path is unresolved (pending PCB contrast; see
    // MAME_KLUDGES.md), so the layer is drawn whenever the K053936 controls are non-degenerate.
    // Known MAME defect candidate (same document): K053936GP_copyroz32clip draws one line low;
    // kept MAME-matching for now, not yet contrasted with hardware.
    // Seleccion de estado K053936 para este render (diagnostico temporal):
    //   por defecto: latch del periodo previo (rozCtrlShown/lineRamShown).
    //   CPS2RECOMP_GX4_PSAC_LAG=N: estado vivo de hace N periodos (anillo de 4).
    //   CPS2RECOMP_GX4_PSAC_FORCE=fichero: estado inyectado de fuera. Formato por tamano:
    //     0x9022 = nuestro psacpar (lineRam 0x1000 + ctrl 0x20 + bank 2 + psacRam 0x8000)
    //     0x9021 = MAME psacpar.lua (ctrl 0x20 + lineRam 0x1000 + bank 1 + psacRam 0x8000)
    //   FORCE ademas sustituye psacRam durante el bloque (el tilemap tambien es estado de escena).
    static const int psacLag = [] {
        int v = 0;
        if (const char *e = getenv("CPS2RECOMP_GX4_PSAC_LAG")) v = atoi(e);
        return v < 0 ? 0 : v > 3 ? 3 : v;
    }();
    static const char *psacForcePath = [] {
        return getenv("CPS2RECOMP_GX4_PSAC_FORCE");
    }();
    static std::vector<uint8_t> psacForceData;
    static bool psacForceTried = false;
    static std::vector<uint8_t> psacForcePram; // psacRam sustituto (FORCE)
    const uint16_t *ctrl = m_gx4.rozCtrlShown;
    const uint8_t *lr = nullptr;
    size_t lrSize = 0;
    std::vector<uint8_t> lineRamTmp;
    bool forceActive = false;
    if (psacForcePath && !psacForceTried) {
        psacForceTried = true;
        if (FILE *ff = fopen(psacForcePath, "rb")) {
            fseek(ff, 0, SEEK_END);
            long sz = ftell(ff);
            fseek(ff, 0, SEEK_SET);
            psacForceData.resize(static_cast<size_t>(sz));
            size_t got = fread(psacForceData.data(), 1, psacForceData.size(), ff);
            fclose(ff);
            if (got == psacForceData.size() && (sz == 0x9022 || sz == 0x9021)) {
                if (sz == 0x9022) {
                    lineRamTmp.assign(psacForceData.begin(), psacForceData.begin() + 0x1000);
                    psacForcePram.assign(psacForceData.begin() + 0x1022, psacForceData.end());
                } else {
                    lineRamTmp.assign(psacForceData.begin() + 0x20, psacForceData.begin() + 0x20 + 0x1000);
                    psacForcePram.assign(psacForceData.begin() + 0x1021, psacForceData.end());
                }
                fprintf(stderr, "GX4 PSAC FORCE loaded %s (%ld bytes)\n", psacForcePath, sz);
            } else {
                fprintf(stderr, "GX4 PSAC FORCE BAD %s (%ld bytes)\n", psacForcePath, sz);
                psacForceData.clear();
            }
        } else {
            fprintf(stderr, "GX4 PSAC FORCE OPEN FAILED %s\n", psacForcePath);
        }
    }
    if (psacForcePath && !psacForceData.empty()) {
        static uint16_t forceCtrl[0x10];
        // ctrl del fichero: nuestro formato lo tiene en 0x1000..0x1020; el de MAME en 0..0x20
        const bool mameFmt = psacForceData.size() == 0x9021;
        const uint8_t *csrc = mameFmt ? &psacForceData[0] : &psacForceData[0x1000];
        for (unsigned i = 0; i < 0x10; i++) forceCtrl[i] = Word(&csrc[i * 2]);
        ctrl = forceCtrl;
        // lineRamTmp es local: rellenarlo CADA frame desde el fichero (el primer frame no basta)
        lineRamTmp.assign(psacForceData.begin() + (mameFmt ? 0x20 : 0),
                          psacForceData.begin() + (mameFmt ? 0x20 : 0) + 0x1000);
        lr = lineRamTmp.data();
        lrSize = lineRamTmp.size();
        forceActive = true;
    } else if (psacLag > 0) {
        const unsigned slot = (g_gx4PsacRingIdx + 4 - static_cast<unsigned>(psacLag)) & 3;
        static uint16_t lagCtrl[0x10];
        std::memcpy(lagCtrl, g_gx4PsacRingCtrl[slot], sizeof(lagCtrl));
        ctrl = lagCtrl;
        lineRamTmp = g_gx4PsacRingLr[slot];
        lr = lineRamTmp.data();
        lrSize = lineRamTmp.size();
    } else {
        // Estado PSAC COHERENTE del periodo en curso: snapshot de la linea 240 (rozCtrlShown /
        // lineRamShown / psacRamShown), tomado ANTES de ejecutar la CPU de la linea 240.
        // Causa raiz demostrada (2026-12-19, Temp/vibe/psacwrite/trace.log con
        // CPS2RECOMP_GX4_PSACWRITE=2096,2100): el juego programa la tabla K053936 en dos pasadas
        // que cruzan el limite de fotograma de nuestro bucle: el cuerpo (entradas 19..239) se
        // escribe en las lineas 241-244 al principio del fotograma N y las 3 primeras entradas
        // (16..18) + rozCtrl al final de la linea 240 del fotograma N (pasada que pertenece ya a
        // la camara siguiente). El estado VIVO en el punto de render (tras GxType4VBlank) mezcla
        // dos camaras (ctrl de una + cuerpo de la otra -> suelo de madera en la mitad superior
        // del GAME OVER). La linea 240 es el unico instante con la tabla completa de la camara
        // que el monitor esta mostrando (mismo estado que el frame_done de MAME: ctrl y tabla
        // coherentes). El snapshot Shown del periodo anterior fallaba antes solo porque se leia
        // con el ctrl vivo; con ctrl+lineRam+psacRam del mismo instante es coherente.
        if (m_gx4.lineRamShown.size() == m_gx4.lineRam.size()) {
            ctrl = m_gx4.rozCtrlShown;
            lineRamTmp = m_gx4.lineRamShown;
            lr = lineRamTmp.data();
            lrSize = lineRamTmp.size();
        } else {
            ctrl = m_gx4.rozCtrl;
            lineRamTmp = m_gx4.lineRam;
            lr = lineRamTmp.data();
            lrSize = lineRamTmp.size();
        }
    }
    // Diagnostico: volcar rozGfx una vez (CPS2RECOMP_GX4_DUMP_ROZ=<fichero>) para analisis offline.
    static const char *rozDumpPath = getenv("CPS2RECOMP_GX4_DUMP_ROZ");
    if (rozDumpPath && !m_gx4.rozGfx.empty()) {
        static bool rozDumped = false;
        if (!rozDumped) {
            rozDumped = true;
            if (FILE *rf = fopen(rozDumpPath, "wb")) {
                fwrite(m_gx4.rozGfx.data(), 1, m_gx4.rozGfx.size(), rf);
                fclose(rf);
                fprintf(stderr, "GX4 rozGfx dumped %zu bytes -> %s\n", m_gx4.rozGfx.size(), rozDumpPath);
            }
        }
    }
    std::vector<uint8_t> psacRamSaved;
    if (forceActive && !psacForcePram.empty()) {
        psacRamSaved = std::move(m_gx4.psacRam);
        m_gx4.psacRam = psacForcePram;
    } else if (psacLag == 0 && m_gx4.psacRamShown.size() == 0x8000) {
        // Mismo instante (linea 240) para el tilemap F00000 que para ctrl/line: coherencia total.
        psacRamSaved = std::move(m_gx4.psacRam);
        m_gx4.psacRam = m_gx4.psacRamShown;
    }
    // A frame is a PSAC scene in 16:9 when the mixer enables the K055555 SUB2 input (bit 0x40 of
    // INPUT_ENABLES; the 4:3 art screens run with 0x0F/0x12/0x13/0x1C/0x1F, without it) AND the
    // K053936 controls programmed for it are non-degenerate (MAME's konamigx type4 gate, same
    // test GxType4DrawPsacTo uses). The K053936 keeps the camera of the previous scene across
    // the menus, so the mixer bit is what tells an attract 4:3 screen from a real PSAC scene
    // (gameplay 0x5F/0x57, matchup, SLAM DUNK). Extra guard: a screen whose enabled tile layers
    // paint (opaque tiles) the whole authored 384x224 view is a full-screen 4:3 art screen even
    // if both bits say PSAC (title, logos, TOP RANKING, FBI, team select, stats, SHOW TIME).
    // Those screens become a clean centred 4:3 picture with black side bars in 16:9; the
    // PSAC-driven scenes keep the full 512 render. 4:3 is untouched.
    bool fullArt384 = false;
    bool replay384 = false;
    if (wide16) {
        if (m_gx4.tilePenCache.size() != 49152) m_gx4.tilePenCache.assign(49152, -1);
        auto tileHasPen = [&](uint32_t code) -> bool {
            int8_t &tv = m_gx4.tilePenCache[code];
            if (tv < 0) {
                tv = 0;
                for (int p = 0; p < 8 && !tv; p++) {
                    for (int y = 0; y < 8 && !tv; y++) {
                        for (int x = 0; x < 8; x++) {
                            const size_t bitnum = static_cast<size_t>(code) * 512 + kPlaneOff[p] + y * 64 + x;
                            const size_t off = bitnum >> 3;
                            if (off < m_roms.gxtype4Tiles.size() && ((m_roms.gxtype4Tiles[off] >> (7 - (bitnum & 7))) & 1)) { tv = 1; break; }
                        }
                    }
                }
            }
            return tv != 0;
        };
        uint8_t cov[28][48] = {};
        const unsigned dispNow = mixReg(45);
        int layTiles[4] = {}, layRows[4] = {}, layLeft[4] = {}, layRight[4] = {};
        uint8_t layRowMask[4][32] = {};
        for (int layer = 0; layer < 4; layer++) {
            if (!((dispNow >> layer) & 1)) continue;
            const int rowspan = lh[layer] + 1, colspan = lw[layer] + 1;
            const int dxl = static_cast<int16_t>(m_gx4.k056832Regs[20 + layer]);
            const int dyl = static_cast<int16_t>(m_gx4.k056832Regs[16 + layer]);
            const int height = rowspan * 256, width = colspan * 512;
            const int ay = ((dyl - kOffY[layer]) % height + height) % height;
            const int ax = ((dxl - kOffX[layer]) % width + width) % width;
            for (int r = 0; r < rowspan; r++) {
                int pageYc;
                if (rowspan == 1) pageYc = -ay;
                else { int syRow = ay; if (r == 0 && syRow > height - 256) syRow -= height; pageYc = r * 256 - syRow; }
                for (int c = 0; c < colspan; c++) {
                    int pageXc;
                    if (colspan == 1) pageXc = -ax;
                    else { int sxCol = ax; if (c == 0 && sxCol > width - 512) sxCol -= width; pageXc = c * 512 - sxCol; }
                    if (pageYc + 256 <= 0 || pageYc >= H || pageXc + 512 <= 0 || pageXc >= 384) continue;
                    const int page = (((ly[layer] + r) & 3) << 2) | ((lx[layer] + c) & 3);
                    if (associate && assoc[page] != layer) continue;
                    for (int ty = 0; ty < 32; ty++) {
                        const int sy0 = pageYc + ty * 8 - 16;
                        if (sy0 < 0 || sy0 >= H) continue;
                        for (int tx = 0; tx < 64; tx++) {
                            const int sx0 = pageXc + tx * 8;
                            const uint8_t *cell = &m_gx4.tilemapRam[page * 0x2000 + (ty * 64 + tx) * 4];
                            const uint16_t attr = Word(cell), stored = Word(cell + 2);
                            if (!attr && !stored) continue;
                            if (attr == 0x00C0 && stored == 0x0001) continue;
                            if (sx0 < -64 || sx0 >= 384 + 64) continue;
                            if (sx0 < 0) { layLeft[layer]++; continue; }
                            if (sx0 >= 384) { layRight[layer]++; continue; }
                            uint32_t code = stored;
                            const unsigned bankIdx = (code >> 13) & 7;
                            const unsigned bankByte = (m_gx4.k056832Banks[bankIdx / 2] >> ((bankIdx & 1) ? 0 : 8)) & 0xFF;
                            code = ((bankByte << 13) | (code & 0x1FFF)) % 49152;
                            if (tileHasPen(code)) cov[sy0 >> 3][sx0 >> 3] = 1;
                            layTiles[layer]++;
                            layRowMask[layer][(sy0 + 16) >> 3] = 1;
                        }
                    }
                }
            }
        }
        for (int layer = 0; layer < 4; layer++) for (int r = 0; r < 32; r++) layRows[layer] += layRowMask[layer][r] ? 1 : 0;
        int covered = 0;
        for (int y = 0; y < 28; y++) for (int x = 0; x < 48; x++) covered += cov[y][x];
        fullArt384 = covered * 10 >= 48 * 28 * 9;
        // Replay: the game overlays its 4:3-only frame (REPLAY banner, bottom bar, black border) in a
        // dense tile layer that also holds a full 64-px column block just left of the authored 384
        // window (never drawn in 4:3, where it is off-screen). In 16:9 that block showed as a black
        // line and the frame only covered the centre while the arena leaked at the sides. Present
        // the replay as a clean centred 4:3 picture with black side bars, like the other 4:3-art
        // screens. (SHOT TIME VIOLATION uses a similar overlay but has no tiles outside the window.)
        if ((dispNow & 0x40) != 0 && !fullArt384) {
            for (int layer = 0; layer < 4; layer++) {
                if (((dispNow >> layer) & 1) && layTiles[layer] >= 48 * 24 && layRows[layer] >= 28 &&
                    layLeft[layer] >= 8 * 24) {
                    replay384 = true;
                }
            }
        }
        if (Gx4Hot().vtrace && std::find(dumpFrames.begin(), dumpFrames.end(), frame) != dumpFrames.end())
            fprintf(stderr, "GX4 LAYSTAT frame=%llu disp=%02X fullArt=%d cov=%d L0=%d/%d/%d/%d L1=%d/%d/%d/%d L2=%d/%d/%d/%d L3=%d/%d/%d/%d\n",
                    static_cast<unsigned long long>(frame), dispNow, fullArt384 ? 1 : 0, covered,
                    layTiles[0], layRows[0], layLeft[0], layRight[0], layTiles[1], layRows[1], layLeft[1], layRight[1],
                    layTiles[2], layRows[2], layLeft[2], layRight[2], layTiles[3], layRows[3], layLeft[3], layRight[3]);
    }
    const bool psacCtrlFramed = ((ctrl[6] & 0x0040) || ctrl[2] || ctrl[3] || ctrl[4] || ctrl[5]) != 0;
    const bool psacScene = psacCtrlFramed && ((mixReg(45) & 0x40) != 0) && !fullArt384;
    const bool clipMenu384 = wide16 && (!psacScene || replay384);
    if ((wide16 ? psacScene : psacCtrlFramed) && !m_gx4.rozGfx.empty() && !m_gx4.psacRam.empty()) {
        GxType4DrawPsacTo(m_picture.data(), W, wide16 ? 64 : 0, ctrl, lr, lrSize,
                          m_gx4.psacRam.data(), m_gx4.psacRam.size(), true);
        if (wide16 && replay384) {
            // (replay: keep only the centred 4:3 picture; the side bars are flat black)
            for (int y = 0; y < H; y++) {
                std::fill(&m_picture[static_cast<size_t>(y) * W], &m_picture[static_cast<size_t>(y) * W + xshift], bg);
                std::fill(&m_picture[static_cast<size_t>(y) * W + xshift + 384], &m_picture[static_cast<size_t>(y) * W + W], bg);
            }
        }
    } else if (Gx4Hot().vtrace && std::find(dumpFrames.begin(), dumpFrames.end(), frame) != dumpFrames.end()) {
        fprintf(stderr, "GX4 PSAC SKIP frame=%llu rozGfx=%zu psacRam=%zu c7=%04X ctrl2-5=%04X %04X %04X %04X\n",
                static_cast<unsigned long long>(frame), m_gx4.rozGfx.size(), m_gx4.psacRam.size(), m_gx4.rozCtrl[6],
                m_gx4.rozCtrl[2], m_gx4.rozCtrl[3], m_gx4.rozCtrl[4], m_gx4.rozCtrl[5]);
    }
    // Cierre del periodo presentado: restaurar el psacRam vivo y devolver el snapshot a su miembro.
    if (!psacRamSaved.empty()) {
        if (forceActive) psacForcePram = std::move(m_gx4.psacRam);
        else m_gx4.psacRamShown = std::move(m_gx4.psacRam);
        m_gx4.psacRam = std::move(psacRamSaved);
    }

    auto drawLayer = [&](int layer) {
        const int dx = static_cast<int16_t>(m_gx4.k056832Regs[20 + layer]);
        const int dy = static_cast<int16_t>(m_gx4.k056832Regs[16 + layer]);
        const int colorbase = static_cast<int>(mixReg(23 + layer)) << 6;
        const int flipOverride = (m_gx4.k056832Regs[1] >> (layer << 1)) & 3;
        const int rowspan = lh[layer] + 1, colspan = lw[layer] + 1;
        const int height = rowspan * 256, width = colspan * 512;
        const int ay = ((dy - kOffY[layer]) % height + height) % height;
        const int ax = ((dx - kOffX[layer]) % width + width) % width;
        // 16:9: the K056832 pages are 512 columns wide. The game authors its scene in the central
        // 384 columns and fills the two outer 64-px columns with a solid black filler tile
        // (stored attr 0x00C0, code 0x0001) as a 4:3 matte. In 16:9 the whole 512 page is drawn
        // with its real scroll/offset/fold, the black filler outside the authored window is
        // skipped (so the real scene behind, PSAC or another layer, shows there) and the real
        // content the pages hold outside 384 (wide team-select bracket, scrolling text, ...)
        // is drawn. 4:3 is untouched.
        //
        // HUD anchoring (layers C/D): connected tile elements resting against the 4:3 side
        // edges are moved to the panoramic edges (left group at x=7, right group ending at
        // x=505, the same 7 px border the 4:3 layout leaves); elements that cross or sit in
        // the centre keep their place (centred in the 512 picture). Wide elements (banners,
        // scrolling layers) and scenes laid out for the full screen (team select, title)
        // do not touch the edges and are left alone.
        std::vector<int> hudDelta;
        auto layerPageY = [&](int r) -> int {
            if (rowspan == 1) return -ay;
            int syRow = ay;
            if (r == 0 && syRow > height - 256) syRow -= height;
            return r * 256 - syRow;
        };
        auto layerPageX = [&](int c) -> int {
            if (colspan == 1) return -ax;
            int sxCol = ax;
            if (c == 0 && sxCol > width - 512) sxCol -= width;
            return c * 512 - sxCol;
        };
        if (wide16 && !clipMenu384) {
            struct HudCell { int page, tile, sx, sy, comp; };
            std::vector<HudCell> cells;
            for (int r = 0; r <= lh[layer]; r++) {
                const int pageYc = layerPageY(r);
                for (int c = 0; c <= lw[layer]; c++) {
                    const int page = (((ly[layer] + r) & 3) << 2) | ((lx[layer] + c) & 3);
                    if (associate && assoc[page] != layer) continue;
                    const int pageXc = layerPageX(c);
                    for (int ty = 0; ty < 32; ty++) {
                        const int sy = pageYc + ty * 8 - 16;
                        if (sy + 8 <= 0 || sy >= H) continue;
                        for (int tx = 0; tx < 64; tx++) {
                            const int tile = ty * 64 + tx;
                            const uint8_t *cell = &m_gx4.tilemapRam[(page * 0x1000 + tile * 2) * 2];
                            const uint16_t attr = Word(cell);
                            const uint16_t stored = Word(cell + 2);
                            if (!attr && !stored) continue;
                            if (attr == 0x00C0 && stored == 0x0001) continue; // 4:3 matte filler
                            const int sx = pageXc + tx * 8;
                            if (sx + 8 <= 0 || sx >= 384) continue;
                            cells.push_back({page, tile, sx, sy, -1});
                        }
                    }
                }
            }
            std::map<std::pair<int, int>, int> byPos;
            for (int i = 0; i < static_cast<int>(cells.size()); i++) byPos[{cells[i].sx, cells[i].sy}] = i;
            int ncomp = 0;
            std::vector<int> compX0, compX1;
            for (int i = 0; i < static_cast<int>(cells.size()); i++) {
                if (cells[i].comp >= 0) continue;
                const int id = ncomp++;
                int x0 = cells[i].sx, x1 = cells[i].sx + 8;
                std::vector<int> st{i};
                cells[i].comp = id;
                while (!st.empty()) {
                    const int k = st.back(); st.pop_back();
                    x0 = std::min(x0, cells[k].sx);
                    x1 = std::max(x1, cells[k].sx + 8);
                    for (int ddy = -8; ddy <= 8; ddy += 8) {
                        for (int ddx = -8; ddx <= 8; ddx += 8) {
                            if (!ddx && !ddy) continue;
                            auto it = byPos.find({cells[k].sx + ddx, cells[k].sy + ddy});
                            if (it == byPos.end()) continue;
                            const int j = it->second;
                            if (cells[j].comp < 0) { cells[j].comp = id; st.push_back(j); }
                        }
                    }
                }
                compX0.push_back(x0);
                compX1.push_back(x1);
            }
            int leftMin = 1 << 20, rightMax = -(1 << 20);
            for (int i = 0; i < ncomp; i++) {
                if (compX1[i] - compX0[i] > 160) continue;
                if (compX0[i] <= 12 && compX1[i] <= 192) leftMin = std::min(leftMin, compX0[i]);
                else if (compX1[i] >= 368 && compX0[i] >= 192) rightMax = std::max(rightMax, compX1[i]);
            }
            hudDelta.assign(17 * 2048, 0);
            for (const HudCell &cl : cells) {
                if (compX1[cl.comp] - compX0[cl.comp] > 160) continue;
                if (compX0[cl.comp] <= 12 && compX1[cl.comp] <= 192 && leftMin < (1 << 20))
                    hudDelta[cl.page * 2048 + cl.tile] = (7 - leftMin) - xshift;
                else if (compX1[cl.comp] >= 368 && compX0[cl.comp] >= 192 && rightMax > -(1 << 20))
                    hudDelta[cl.page * 2048 + cl.tile] = (505 - rightMax) - xshift;
            }
        }
        for (int r = 0; r <= lh[layer]; r++) {
            // Plegado de paginas y scroll como k056832_device::tilemap_draw_common (MAME):
            // el scroll vertical se reduce modulo la altura de la capa y la pagina 0 de una
            // capa de 2 filas se desplaza una altura completa cuando ay > height-256. Sin
            // esto, p. ej. la capa B de la transicion (dy=511, offY=-1, altura 512) quedaba
            // en y=-528.. y el mapa rojo TIME de la pagina 1 no se dibujaba.
            int pageY;
            if (rowspan == 1) pageY = -ay;
            else {
                int syRow = ay;
                if (r == 0 && syRow > height - 256) syRow -= height;
                pageY = r * 256 - syRow;
            }
            for (int c = 0; c <= lw[layer]; c++) {
                int pageX;
                if (colspan == 1) pageX = -ax;
                else {
                    int sxCol = ax;
                    if (c == 0 && sxCol > width - 512) sxCol -= width;
                    pageX = c * 512 - sxCol;
                }
                const int page = (((ly[layer] + r) & 3) << 2) | ((lx[layer] + c) & 3);
                if (associate && assoc[page] != layer) continue;
                for (int ty = 0; ty < 32; ty++) {
                    for (int tx = 0; tx < 64; tx++) {
                        const int tile = ty * 64 + tx;
                        const uint8_t *cell = &m_gx4.tilemapRam[(page * 0x1000 + tile * 2) * 2];
                        const uint16_t attr = Word(cell);
                        const uint16_t storedCode = Word(cell + 2);
                        uint32_t code = storedCode;
                        // 16:9: skip the black 4:3 matte filler the game writes in the outer columns
                        // outside the authored 384 window (it never appears inside that window).
                        if (wide16) {
                            const int sxTile = pageX + tx * 8;
                            // (tile wholly outside the authored window; a tile that straddles its edge is
                            // kept and clipped per pixel below, as the 4:3 view shows its inside part)
                            if (clipMenu384 && (sxTile + 8 <= 0 || sxTile >= 384)) continue;
                            if (!clipMenu384 && attr == 0x00C0 && storedCode == 0x0001 && (sxTile < 0 || sxTile >= 384)) continue;
                        }
                        const int hudDx = hudDelta.empty() ? 0 : hudDelta[page * 2048 + tile];
                        const bool hudMark = wide16 ? (clipMenu384 ? (layer == 2 || layer == 3) : (hudDx != 0))
                                                    : (layer == 2 || layer == 3);
                        const auto &sm = kShiftMasks[fbits];
                        const int color = (attr & sm[1]) | ((attr >> sm[2]) & sm[3]);
                        const int flip = flipOverride & ((attr >> sm[0]) & 3);
                        // K056832: bit 0 = flip X, bit 1 = flip Y (TILE_FLIPYX en MAME).
                        const bool flipX = flip & 1, flipY = flip & 2;
                        const unsigned bankIdx = (code >> 13) & 7;
                        const unsigned bankByte = (m_gx4.k056832Banks[bankIdx / 2] >> ((bankIdx & 1) ? 0 : 8)) & 0xFF;
                        code = ((bankByte << 13) | (code & 0x1FFF)) % 49152;
                        const int sx0 = pageX + tx * 8;
                        const int sy0 = pageY + ty * 8 - 16; // visarea: MAME muestra las lineas internas 16..239 (konamigx.cpp:1752/1977); el PSAC ya recorta (y=row+16)
                        for (int y = 0; y < 8; y++) {
                            const int sy = sy0 + y;
                            if (sy < 0 || sy >= H) continue;
                            const int srcY = flipY ? 7 - y : y;
                            uint32_t *dst = &m_picture[static_cast<size_t>(sy) * W];
                            for (int x = 0; x < 8; x++) {
                                // 16:9: full 512-page render (centred 384 view at +64, HUD elements anchored
                                // to the panoramic edges by hudDx). On 4:3-art screens (no PSAC in the
                                // mixer) the clip is exact per pixel, so no tile edge leaks into the bars.
                                const int sxOrig = sx0 + x;
                                if (clipMenu384 && (sxOrig < 0 || sxOrig >= 384)) continue;
                                const int sx = sxOrig + xshift + hudDx;
                                if (sx < 0 || sx >= W) continue;
                                const int srcX = flipX ? 7 - x : x;
                                unsigned pen = 0;
                                for (int p = 0; p < 8; p++) {
                                    const size_t bitnum = static_cast<size_t>(code) * 512 + kPlaneOff[p] + srcY * 64 + srcX;
                                    const size_t off = bitnum >> 3;
                                    if (off < m_roms.gxtype4Tiles.size() && ((m_roms.gxtype4Tiles[off] >> (7 - (bitnum & 7))) & 1)) {
                                        pen |= 1u << (7 - p);
                                    }
                                }
                                if (pen) {
                                    // K055555GX_decode_vmixcolor: pal = vcblk<<6 | (color&0xF) | (((color>>4)&3 & von)<<4)
                                    const int von = (mixReg(34) >> (layer << 1)) & 3;
                                    const int pal = colorbase | (color & 0xF) | ((((color >> 4) & 3) & von) << 4);
                                    dst[sx] = palRGB((pal * 16 + pen) & 8191);
                                    if (hudMark) m_gx4.hudMask[static_cast<size_t>(sy) * W + sx] = 1;
                                }
                            }
                        }
                    }
                }
            }
        }
    };

    // K055673 GX6 sprites, stage 1: solid pass with z-buffer (pen 63 is the shadow pen, excluded
    // on sprites that cast shadows). The shadow-only pass, alpha blending and pri interleaving
    // with the tile layers follow in the mixer stage. Entry/code/colour transforms are MAME's
    // type2_sprite_callback + gxcore (k053246_k053247_k055673.h), layout spritelayout4 (6bpp).
    if (!m_roms.gxtype4Sprites.empty() && !m_gx4.spriteRam.empty()) {
        // Diagnostico (solo con VTRACE+DUMPFRAMES): mascara de la pasada de sombras.
        // shdMask[py*W+px] = shadowIdx+1 del sprite que oscurecio el pixel, 0 si ninguna.
        std::vector<uint8_t> shdMask(static_cast<size_t>(W) * H, 0);
        const bool shdMaskOn = Gx4Hot().vtrace &&
                               std::find(dumpFrames.begin(), dumpFrames.end(), frame) != dumpFrames.end();
        const uint8_t *sram = m_gx4.spriteRam.data();
        const int bankOff = (m_gx4.psacBankShown & 1) ? 0x1000 : 0; // type3_bank_w bit0: sprite display bank
        // Bancos del render: snapshot de la linea 240 (spriteRegsDisplay, antes de la rebanada de CPU
        // de la linea 240) y, para reg4 (banco de codigo), el banco PENDIENTE del contexto A
        // (C0377F): el juego aplica su cambio de banco a D4A018 un frame despues de subir el listado
        // (rutina 0x203694: D4A018 <- C0377F; C0377F <- C0377E), de modo que el registro aplicado
        // pertenece al listado anterior y el bloque salia con tiles de otro banco (bloque lavanda al
        // pasar de dribling a tiro). Si el juego no ha escrito nunca C0377E/F se usa el registro tal
        // cual. Mismo criterio que el resto de snapshots del roll. Ver ESTADO_ACTUAL.md.
        uint16_t reg4 = m_gx4.spriteRegsDisplay[12], reg5 = m_gx4.spriteRegsDisplay[13], opset = m_gx4.spriteRegsDisplay[14];
        if (m_gx4.spriteBankPendValid) {
            const uint8_t pend = m_gx4.workRam[0x0377F];
            reg4 = static_cast<uint16_t>((static_cast<uint16_t>(pend) << 8) | (reg4 & 0x00FF));
        }
        if (Gx4Hot().sprDbg && frame >= 3796 && frame <= 3804) {
            // Escanea ambas mitades del doble buffer buscando la palabra de codigo 0x40A0.
            int foundA = -1, foundB = -1;
            for (int entry = 0; entry < 256; ++entry) {
                const uint16_t codeA = sram[entry * 8 * 2 + 2] | (sram[entry * 8 * 2 + 3] << 8);
                const uint16_t codeB = sram[entry * 8 * 2 + 2 + 0x1000] | (sram[entry * 8 * 2 + 3 + 0x1000] << 8);
                if (codeA == 0x40A0 && foundA < 0) foundA = entry;
                if (codeB == 0x40A0 && foundB < 0) foundB = entry;
            }
            fprintf(stderr,
                    "SPRDBG ScreenUpdate frame=%llu scan=%d psacBank=%02X bankOff=%d frameFlag=%02X "
                    "liveReg12=%04X prevReg12=%04X code40a0: A@%d B@%d usingHalf=%s\n",
                    static_cast<unsigned long long>(frame), m_gx4.scanline, m_gx4.psacBank, bankOff,
                    m_gx4.frameFlag, m_gx4.spriteRegs[12], reg4, foundA, foundB,
                    (bankOff ? "B" : "A"));
            int actCount = 0;
            for (int entry = 0; entry < 256; ++entry) {
                const uint16_t w0 = sram[bankOff + entry * 16] | (sram[bankOff + entry * 16 + 1] << 8);
                if (w0 & 0x8000) {
                    if (actCount < 6) {
                        fprintf(stderr, "SPRDBG   active[%d] entry=%d w0=%04X w1=%04X\n", actCount, entry,
                                w0, sram[bankOff + entry * 16 + 2] | (sram[bankOff + entry * 16 + 3] << 8));
                    }
                    actCount++;
                }
            }
            fprintf(stderr, "SPRDBG   activas=%d\n", actCount);
        }
        const int vrcbk[4] = {(reg4 & 0xF) << 14, (reg4 & 0xF00) << 6, (reg5 & 0xF) << 14, (reg5 & 0xF00) << 6};
        static const int kCoregMasks[5] = {0xF, 0xE, 0xC, 0x8, 0};
        static const int kCoregShifts[5] = {4, 5, 6, 7, 8};
        int ci = opset & 7;
        if (ci > 4) ci = 4;
        const int coreg = static_cast<int>(((opset >> 8) & 0xF) & kCoregMasks[ci]) << 12;
        const int coregshift = kCoregShifts[ci];
        const int oinprion = static_cast<int>(mixReg(19));
        const int opon = (oinprion << 8) | 0xFF;
        const int ocb = (static_cast<int>(mixReg(27)) & 7) << 10;
        const int opri = static_cast<int>(mixReg(15));
        const int sprOffX = static_cast<int16_t>(m_gx4.spriteCtrl[0]);
        const int sprOffY = static_cast<int16_t>(m_gx4.spriteCtrl[1]);
        const int objset1 = m_gx4.spriteCtrl[2] & 0xFF; // K053246 byte reg 5 (low byte of word 2)
        const bool flipscreenx = objset1 & 0x01, flipscreeny = objset1 & 0x02;
        const int wrapsize = (opset & 0x40) ? 512 : 1024;
        const int xwraplim = wrapsize == 512 ? 448 : 640;
        const int ywraplim = wrapsize == 512 ? 384 : 512;
        struct SprEntry {
            uint32_t order;
            int offsWord;
            int code;
            int color;
            int pri;
            int zcode;
            int drawmode; // solid: bit0 = skip shadow pen (63); shadow entry: 4 (pens>=63) or 5 (pens>=1)
            int shadowIdx = 0;
            int spri = 0;
        };
        // K054338 shadow offsets (game-written values, NOT MAME's fixed -80 hack for type4:
        // see update_all_shadows in k054338.cpp; hardware contrast pending, MAME_KLUDGES.md).
        int shdRgb[3][3];
        bool shadowOn[3];
        for (int s = 0; s < 3; s++) {
            shadowOn[s] = false;
            for (int c = 0; c < 3; c++) {
                int d = m_gx4.alphaRegs[2 + s * 3 + c] & 0x1FF;
                if (d >= 0x100) d -= 0x200;
                shdRgb[s][c] = d;
                if (d < -7 || d > 7) shadowOn[s] = true;
            }
        }
        const int shdpri[3] = {static_cast<int>(mixReg(37)), static_cast<int>(mixReg(38)), static_cast<int>(mixReg(39))};
        // K338_CTL_CLIPSL (alphaRegs[15] bit5) is set by the game, but MAME's wraparound
        // interpretation paints magenta shadows; saturating subtraction matches the hardware
        // behaviour seen in captures. Kept clamped pending PCB contrast (MAME_KLUDGES.md).
        const bool shdNoclip = false;
        std::vector<SprEntry> pool;
        std::vector<SprEntry> shadowPool;
        for (int x = 0; x < 256; x++) {
            const int offsWord = bankOff / 2 + x * 8;
            const uint16_t w0 = Word(&sram[offsWord * 2]);
            if (!(w0 & 0x8000)) continue;
            const int rawColor = Word(&sram[(offsWord + 6) * 2]);
            int code = vrcbk[Word(&sram[(offsWord + 1) * 2]) >> 14] | (Word(&sram[(offsWord + 1) * 2]) & 0x3FFF);
            int c18 = ((rawColor & 0xFF) << coregshift) | coreg;
            if (m_gx4.wrport2 & 4) c18 &= 0x3FFF;
            else if (!(m_gx4.wrport2 & 8)) c18 = (c18 & 0x3FFF) | ((rawColor << 6) & 0xC000);
            const int color = ((c18 & opon) | (ocb & ~opon)) >> coregshift;
            const int pri = ((c18 >> 8) & ~oinprion) | (opri & oinprion);
            int zcode = w0 & 0xFF;
            if (opset & 0x10) zcode = 0xFF - zcode;
            const int shadowCode = (rawColor >> 10) & 3;
            bool addSolid = true;
            int drawmode = 0;
            int shadowMode = 0, shadowIdx = 0, spri = 0;
            if (shadowCode) {
                if (shadowCode != 1 || (objset1 & 0x20)) {
                    shadowIdx = shadowCode - 1;
                    drawmode = 1; // solid pens only (shadow pen excluded)
                    if (shadowOn[shadowIdx]) shadowMode = 4;
                } else {
                    addSolid = false; // SD0EN off: whole sprite becomes shadow
                    shadowIdx = 0;
                    if (!shadowOn[0]) continue;
                    shadowMode = 5;
                }
                if (shadowMode) spri = (opset & 0x20) ? pri : shdpri[shadowIdx];
            }
            if (addSolid) {
                const uint32_t order = (static_cast<uint32_t>(pri) << 24) | (static_cast<uint32_t>(zcode) << 16) |
                                       (static_cast<uint32_t>(offsWord) << 5) | (static_cast<uint32_t>(drawmode) << 4);
                pool.push_back({order, offsWord, code, color, pri, zcode, drawmode, 0, 0});
            }
            if (shadowMode) {
                const uint32_t sorder = (static_cast<uint32_t>(spri) << 24) | (static_cast<uint32_t>(zcode) << 16) |
                                        (static_cast<uint32_t>(offsWord) << 5) | (static_cast<uint32_t>(shadowMode) << 4) |
                                        static_cast<uint32_t>(shadowIdx);
                shadowPool.push_back({sorder, offsWord, code, color, pri, zcode, shadowMode, shadowIdx, spri});
            }

        }
        std::vector<uint8_t> zbuf(static_cast<size_t>(W) * H, 0xFF);
        std::vector<uint8_t> szbuf(static_cast<size_t>(W) * H * 2, 0xFF);
        static const int kXOffT[8] = {0, 1, 4, 5, 16, 17, 20, 21};
        static const int kYOffT[8] = {0, 2, 8, 10, 32, 34, 40, 42};
        static const int kSprPlaneOff[6] = {40, 32, 24, 16, 8, 0};
        static const int kSprXOff[16] = {0, 1, 2, 3, 4, 5, 6, 7, 48, 49, 50, 51, 52, 53, 54, 55};
        const size_t sprElems = m_roms.gxtype4Sprites.size() / 192;
        auto sprPen = [&](int code, int px, int py) -> int {
            const size_t base = static_cast<size_t>(code) * 1536;
            int pen = 0;
            for (int p = 0; p < 6; p++) {
                const size_t bitnum = base + static_cast<size_t>(kSprPlaneOff[p] + kSprXOff[px] + py * 96);
                const size_t at = bitnum >> 3;
                if (at < m_roms.gxtype4Sprites.size() && ((m_roms.gxtype4Sprites[at] >> (7 - (bitnum & 7))) & 1))
                    pen |= 1 << (5 - p);
            }
            return pen;
        };
        auto drawSprite = [&](const SprEntry &spr, bool shadowPass) {
            const uint16_t w0 = Word(&sram[spr.offsWord * 2]);
            const uint16_t w2 = Word(&sram[(spr.offsWord + 2) * 2]);
            const uint16_t w3 = Word(&sram[(spr.offsWord + 3) * 2]);
            const uint16_t w4 = Word(&sram[(spr.offsWord + 4) * 2]);
            const uint16_t w5 = Word(&sram[(spr.offsWord + 5) * 2]);
            const uint16_t w6 = Word(&sram[(spr.offsWord + 6) * 2]);
            int code = spr.code;
            int xa = 0, ya = 0;
            if (code & 0x01) xa += 1;
            if (code & 0x02) ya += 1;
            if (code & 0x04) xa += 2;
            if (code & 0x08) ya += 2;
            if (code & 0x10) xa += 4;
            if (code & 0x20) ya += 4;
            code &= ~0x3F;
            int oy = w2 & 0x3FF, ox = w3 & 0x3FF;
            int scaley = w4 & 0x3FF;
            int zoomy = scaley ? (0x400000 + (scaley >> 1)) / scaley : 0x800000;
            int scalex, zoomx;
            if (!(w0 & 0x4000)) {
                scalex = w5 & 0x3FF;
                zoomx = scalex ? (0x400000 + (scalex >> 1)) / scalex : 0x800000;
            } else {
                zoomx = zoomy;
                scalex = scaley;
            }
            const bool nozoom = (scalex == 0x40 && scaley == 0x40);
            bool flipx = (w0 & 0x1000) != 0, flipy = (w0 & 0x2000) != 0;
            const bool mirrorx = (w6 & 0x4000) != 0;
            if (mirrorx) flipx = false;
            const bool mirrory = (w6 & 0x8000) != 0;
            if (flipscreenx) { ox = -ox; if (!mirrorx) flipx = !flipx; }
            if (flipscreeny) { oy = -oy; if (!mirrory) flipy = !flipy; }
            ox += -81; // GX6 sd2 m_dx
            oy -= -23; // GX6 sd2 m_dy
            const int wmask = wrapsize - 1;
            ox = (ox - sprOffX) & wmask;
            oy = (-oy - sprOffY) & wmask;
            if (ox >= xwraplim) ox -= wrapsize;
            if (oy >= ywraplim) oy -= wrapsize;
            oy -= 16; // visarea: misma convencion que el PSAC (y=row+16) y el clip de MAME (16..239)
            const int sz = (w0 >> 8) & 0xF;
            const int width = 1 << (sz & 3);
            const int height = 1 << ((sz >> 2) & 3);
            ox -= (zoomx * width) >> 13;
            oy -= (zoomy * height) >> 13;
            const int palBase = (spr.color % 128) * 64;
            for (int ty = 0; ty < height; ty++) {
                const int sy = oy + ((zoomy * ty + (1 << 11)) >> 12);
                int zh = (oy + ((zoomy * (ty + 1) + (1 << 11)) >> 12)) - sy;
                for (int tx = 0; tx < width; tx++) {
                    const int sx = ox + ((zoomx * tx + (1 << 11)) >> 12) + xshift;
                    int zw = (ox + ((zoomx * (tx + 1) + (1 << 11)) >> 12) + xshift) - sx;
                    int tempcode;
                    bool fx, fy;
                    if (mirrorx) {
                        if ((!flipx) ^ ((tx << 1) < width)) { tempcode = code + kXOffT[(width - 1 - tx + xa) & 7]; fx = true; }
                        else { tempcode = code + kXOffT[(tx + xa) & 7]; fx = false; }
                    } else {
                        tempcode = code + kXOffT[(flipx ? (width - 1 - tx + xa) : (tx + xa)) & 7];
                        fx = flipx;
                    }
                    if (mirrory) {
                        if ((!flipy) ^ ((ty << 1) >= height)) { tempcode += kYOffT[(height - 1 - ty + ya) & 7]; fy = true; }
                        else { tempcode += kYOffT[(ty + ya) & 7]; fy = false; }
                    } else {
                        tempcode += kYOffT[(flipy ? (height - 1 - ty + ya) : (ty + ya)) & 7];
                        fy = flipy;
                    }
                    if (nozoom) { zw = zh = 16; }
                    if (zw <= 0 || zh <= 0) continue;
                    if (sx >= W || sy >= H || sx + zw <= 0 || sy + zh <= 0) continue;
                    const int dstw = zw, dsth = zh;
                    const int strideX = (16 << 19) / dstw;
                    const int strideY = (16 << 19) / dsth;
                    const int offX = std::max(-sx, 0), offY = std::max(-sy, 0);
                    const int flipMask = (fx ? 15 : 0) | (fy ? (15 << 4) : 0);
                    const int elem = sprElems ? (tempcode % static_cast<int>(sprElems)) : 0;
                    for (int dy = offY; dy < dsth; dy++) {
                        const int py = sy + dy;
                        if (py < 0 || py >= H) continue;
                        const int srcY = (dy * strideY) >> 19;
                        uint32_t *dst = &m_picture[static_cast<size_t>(py) * W];
                        uint8_t *zb = &zbuf[static_cast<size_t>(py) * W];
                        for (int dx = offX; dx < dstw; dx++) {
                            const int px = sx + dx;
                            if (px < 0 || px >= W) continue;
                            // (4:3-art screens with no PSAC in the mixer: sprites stay inside the 384 centre too)
                            if (clipMenu384 && (px < xshift || px >= xshift + 384)) continue;
                            const int srcX = (dx * strideX) >> 19;
                            const int idx = (srcX + srcY * 16) ^ flipMask;
                            if (idx < 0 || idx > 255) continue;
                            const int pen = sprPen(elem, idx & 15, (idx >> 4) & 15);
                            if (!pen) continue;
                            if (!shadowPass) {
                                if ((spr.drawmode & 1) && pen >= 63) continue;
                                if (zb[px] < spr.zcode) continue;
                                zb[px] = static_cast<uint8_t>(spr.zcode);
                                dst[px] = palRGB(static_cast<unsigned>(palBase + pen));
                            } else {
                                if (spr.drawmode == 4 && pen < 63) continue;
                                if (spr.drawmode == 5 && pen < 1) continue;
                                uint8_t *sz = &szbuf[(static_cast<size_t>(py) * W + px) * 2];
                                if (sz[0] < spr.zcode || sz[1] <= static_cast<uint8_t>(spr.spri)) continue;
                                sz[0] = static_cast<uint8_t>(spr.zcode);
                                sz[1] = static_cast<uint8_t>(spr.spri);
                                const uint32_t cur = dst[px];
                                int r = static_cast<int>((cur >> 16) & 0xFF) + shdRgb[spr.shadowIdx][0];
                                int g = static_cast<int>((cur >> 8) & 0xFF) + shdRgb[spr.shadowIdx][1];
                                int b = static_cast<int>(cur & 0xFF) + shdRgb[spr.shadowIdx][2];
                                if (shdNoclip) { r &= 0xFF; g &= 0xFF; b &= 0xFF; }
                                else {
                                    r = std::clamp(r, 0, 255);
                                    g = std::clamp(g, 0, 255);
                                    b = std::clamp(b, 0, 255);
                                }
                                dst[px] = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                                          (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
                                if (shdMaskOn) shdMask[static_cast<size_t>(py) * W + px] = static_cast<uint8_t>(spr.shadowIdx + 1);
                            }
                        }
                    }
                }
            }
        };
        // Mixer order: PSAC (drawn above, PRIINP_9) first, then one unified objpool of tile layers,
        // solid sprites and shadow sprites sorted by descending order key (MAME konamigx_mixer).
        // Layer priorities are PRIINP_0/3/6/7 for A/B/C/D; a layer's order key is pri<<24 only.
        {
            const int lpri[4] = {static_cast<int>(mixReg(7)), static_cast<int>(mixReg(10)),
                                 static_cast<int>(mixReg(13)), static_cast<int>(mixReg(14))};
            struct Action { uint32_t order; int kind; int idx; }; // 0 layer, 1 solid sprite, 2 shadow sprite
            std::vector<Action> actions;
            for (int layer = 0; layer < 4; layer++)
                actions.push_back({static_cast<uint32_t>(lpri[layer]) << 24, 0, layer});
            for (size_t i = 0; i < pool.size(); i++) actions.push_back({pool[i].order, 1, static_cast<int>(i)});
            for (size_t i = 0; i < shadowPool.size(); i++) actions.push_back({shadowPool[i].order, 2, static_cast<int>(i)});
            std::reverse(actions.begin(), actions.end());
            std::stable_sort(actions.begin(), actions.end(),
                             [](const Action &a, const Action &b) { return a.order > b.order; });
            // DIAGNOSTICO TEMPORAL (aislacion de capas, defecto entrada de titulo):
            // CPS2RECOMP_GX4_LAYER_MASK=b bits 0..3 habilitan capas tilemap A..D (def 0xF);
            // CPS2RECOMP_GX4_NO_SPRITES=1 salta sprites solidos y sombras.
            static const int diagLayerMask = [] {
                int v = 0xF;
                if (const char *e = getenv("CPS2RECOMP_GX4_LAYER_MASK")) v = atoi(e) & 0xF;
                return v;
            }();
            static const bool diagNoSprites = getenv("CPS2RECOMP_GX4_NO_SPRITES") != nullptr;
            // K055555 INPUT_ENABLES (reg 45, MAME konamigx_mixer_draw/gx_draw_basic_tilemaps):
            // bits 0..3 habilitan las capas K056832 A..D, bit 4 (0x10) los sprites (OBJ) y
            // bits 5/6 (0x20/0x40) SUB1/SUB2. En la entrada del titulo el juego pone 0x0F
            // (sprites apagados): sin este gate el "2" blanco de SHOW2TIME, que sigue en
            // sprite RAM, se dibujaba congelado encima del logo (MAME no lo dibuja).
            const unsigned disp = mixReg(45);
            const bool objOn = (disp & 0x10) != 0;
            for (const Action &a : actions) {
                if (a.kind == 0) { if ((diagLayerMask >> a.idx & 1) && ((disp >> a.idx) & 1)) drawLayer(a.idx); }
                else if (a.kind == 1) { if (!diagNoSprites && objOn) drawSprite(pool[static_cast<size_t>(a.idx)], false); }
                else if (!diagNoSprites && objOn) drawSprite(shadowPool[static_cast<size_t>(a.idx)], true);
            }
        }
        if (Gx4Hot().vtrace && std::find(dumpFrames.begin(), dumpFrames.end(), frame) != dumpFrames.end())
            fprintf(stderr, "GX4 SPR frame=%llu pool=%zu opset=%04X coregshift=%d wrport2=%02X\n",
                    static_cast<unsigned long long>(frame), pool.size(), opset, coregshift, m_gx4.wrport2);
        if (shdMaskOn) {
            char maskName[64];
            snprintf(maskName, sizeof(maskName),
                     frame == 2000 ? "gx4_shadow_mask.bin" : "gx4_shadow_mask_%llu.bin",
                     static_cast<unsigned long long>(frame));
            if (FILE *mf = fopen(maskName, "wb")) {
                fwrite(shdMask.data(), 1, shdMask.size(), mf);
                fclose(mf);
            }
        }
    } else {
        const unsigned disp = mixReg(45);
        for (int layer = 3; layer >= 0; --layer)
            if ((disp >> layer) & 1) drawLayer(layer);
    }
}

void Machine::GxType4EndSpriteDma() {
    m_gx4.dmaActive = false;
    // DMA busy flag must be cleared before triggering IRQ 3 (MAME's dmaend_callback)
    m_gx4.rdport1_3 &= static_cast<uint8_t>(~2);
    if ((m_gx4.wrport1_1 & 0x84) == 0x84 || (m_gx4.syncen & 0x04)) {
        m_gx4.syncen &= static_cast<uint8_t>(~0x04);
        // lower OBJINT-REQ flag and trigger interrupt
        m_gx4.rdport1_3 &= static_cast<uint8_t>(~0x80);
        m_gx4.int3Pending = true;
        UpdateMainInterrupts();
    }
    if (Gx4Hot().trace && frame < 1200) {
        fprintf(stderr, "GX4 dmaend frame=%llu irq3=%d wrport1_1=%02X syncen=%02X cycles=%llu\n",
                static_cast<unsigned long long>(frame), m_gx4.int3Pending ? 1 : 0, m_gx4.wrport1_1, m_gx4.syncen,
                static_cast<unsigned long long>(cpu.cycles));
    }
}

void Machine::GxType4RunSound(int cycles) {
    // GX Type 4's sound side is a 68000 of its own (RunSound68k below): the CPS-2's Z80 does not exist here.
    (void)cycles;
}

void Machine::ResetSound68k() {
    if (!m_gxtype4 || !sound68k) return;
    m_gx4.soundRunning = false; // (held in reset until the game lets it run, 0xD58000 bit 6)
    m_gx4.soundCtrl = 0;
    m_gx4.soundCycles = 0;
    m_gx4.miracIntEnabled = false;
    m_gx4.miracIntPending = false;
    m_gx4.daspControl = 0;
    m_gx4.daspRanFor = 0;
    if (m_gx4.dasp) m_gx4.dasp->Reset();
    m_gx4.k539TimerOutput = false;
    m_gx4.k539TimerPeriod[0] = 0;
    m_gx4.k539TimerState[0] = 0;
    m_gx4.k539IrqLevel = 0;
    m_gx4.k539IntPending = false;
    sound68k->Reset(true);
    sound68k->SetInterruptLevel(0);
}

void Machine::RunSound68k(uint64_t cycles) {
    if (!m_gxtype4 || !sound68k || !m_gx4.soundRunning) return;
    sound68k->Run(cycles, M68K::Mode::Interpreter);
    GxType4K054539Timer();
}

// Register writes of the two K054539s that do more than hold a byte. MAME's k054539.cpp: 0x227 programs the
// interrupt timer's period, 0x22F bit 5 switches its output on, and konamigx wires the first chip's timer to the
// sound 68000's IRQ2 (k054539_irq_gen, gated by the DASP control word's bit 0).
void Machine::GxType4K054539Write(unsigned chip, unsigned reg, uint8_t value) {
    if (chip != 0 || !sound68k) return;
    if (reg == 0x227) {
        // period = 1 / ((38 + value) * (18432000 / 384 / 14400)) / 2 s, at the sound CPU's 8 MHz.
        // (18.432 MHz / 384 = 48 kHz; /14400 = 10/3 Hz per step; /2 because the level toggles.)
        m_gx4.k539TimerPeriod[0] = 1200000u / (38u + value);
        m_gx4.k539TimerAt[0] = sound68k->cycles + m_gx4.k539TimerPeriod[0];
        m_gx4.k539TimerState[0] = 0;
        m_gx4.k539IrqLevel = 0;
    } else if (reg == 0x22F) {
        m_gx4.k539TimerOutput = (value & 0x20) != 0;
        if (!m_gx4.k539TimerOutput) { // (MAME: switching the output off forces the level low)
            m_gx4.k539TimerState[0] = 0;
            m_gx4.k539IrqLevel = 0;
        }
    }
}

void Machine::GxType4K054539Timer() {
    if (!sound68k || m_gx4.k539TimerPeriod[0] == 0) return;
    while (sound68k->cycles >= m_gx4.k539TimerAt[0]) {
        m_gx4.k539TimerAt[0] += m_gx4.k539TimerPeriod[0];
        if (!m_gx4.k539TimerOutput) continue;
        const uint8_t state = static_cast<uint8_t>(m_gx4.k539TimerState[0] ^ 1);
        m_gx4.k539TimerState[0] = state;
        if (state && !m_gx4.k539IrqLevel && (m_gx4.daspControl & 1)) {
            m_gx4.k539IntPending = true;
        }
        m_gx4.k539IrqLevel = state;
    }
    UpdateSoundInterrupts();
}

void Machine::UpdateSoundInterrupts() {
    if (!sound68k) return;
    if (m_gx4.k539IntPending) sound68k->SetInterruptLevel(2);
    else if (m_gx4.miracIntPending) sound68k->SetInterruptLevel(1);
    else sound68k->SetInterruptLevel(0);
}

// The TMS57002's host port, as MAME's tms57002_device exposes it (tms57002.cpp, VERIFIED against the source).
// The control word is written to 0x500001: bit 2 drives pload, bit 3 cload, bit 4 releases the DSP from
// reset (konamigx's tms57002_control_word_w). The data port 0x300001 shifts bytes into the host registers
// while pload is low; the DSP core (Tms57002) is what answers on the read side.
void Machine::DaspControlWrite(uint8_t value) {
    if (Gx4Hot().trace) {
        static int dbgDaspCtl = 0;
        if (dbgDaspCtl < 120) {
            fprintf(stderr, "GX4 dasp ctl=%02X pc=%06X\n", value, sound68k ? sound68k->pc : 0);
            dbgDaspCtl++;
        }
    }
    const uint8_t prev = m_gx4.daspControl;
    m_gx4.daspControl = value;
    if (m_gx4.dasp) {
        m_gx4.dasp->ControlWrite(value);
        // Bit 4 is the reset line: asserted while it is clear (konamigx), so the DSP resets on its
        // falling edge (at boot the line starts asserted, with the control word at 0).
        if ((prev & 0x10) && !(value & 0x10)) m_gx4.dasp->Reset();
    }
    if (!(value & 1)) m_gx4.k539IntPending = false; // bit 0 clear acknowledges the K054539 interrupt
    UpdateSoundInterrupts();
}

void Machine::DaspDataWrite(uint8_t value) {
    if (Gx4Hot().trace) {
        static int dbgDaspData = 0;
        if (dbgDaspData < 80) {
            fprintf(stderr, "GX4 dasp data=%02X pc=%06X\n", value, sound68k ? sound68k->pc : 0);
            dbgDaspData++;
        }
    }
    if (m_gx4.dasp) m_gx4.dasp->DataWrite(value);
}

uint8_t Machine::DaspDataRead() {
    const uint8_t v = m_gx4.dasp ? m_gx4.dasp->DataRead() : 0xFF;
    if (Gx4Hot().trace) {
        static int dbgDaspR = 0;
        if (dbgDaspR < 60) {
            fprintf(stderr, "GX4 dasp R=%02X pc=%06X\n", v, sound68k ? sound68k->pc : 0);
            dbgDaspR++;
        }
    }
    return v;
}

uint8_t Machine::DaspStatusRead() {
    if (!m_gx4.dasp) return 0x05;
    return static_cast<uint8_t>((m_gx4.dasp->dready_r() << 2) | (m_gx4.dasp->pc0_r() << 1) |
                                m_gx4.dasp->empty_r());
}

// The DSP's data space (MAME's gxtmsmap: plain RAM on this board, 0x00000-0x3ffff)
uint8_t Machine::DataRead(uint32_t address) {
    return address < m_gx4.daspRam.size() ? m_gx4.daspRam[address] : 0xFF;
}

void Machine::DataWrite(uint32_t address, uint8_t value) {
    if (address < m_gx4.daspRam.size()) m_gx4.daspRam[address] = value;
}

// MAME's k056832 change_rambank(): the 0xDA0000 window shows one of 16 pages of 0x1000 words,
// chosen by register 0x19 (0xD40032); register 0 bit 1 switches to the external linescroll page.
void Machine::UpdateK056832Page() {
    const uint16_t bank = m_gx4.k056832Regs[0x19];
    m_gx4.k056832Page = (m_gx4.k056832Regs[0] & 0x02) ? 16u : static_cast<unsigned>(((bank >> 1) & 0xC) | (bank & 3));
}

void Machine::UpdateMainInterrupts() {
    uint8_t level = 0;
    if (m_gx4.int1Pending) level = 1;
    if (m_gx4.int2Pending) level = 2;
    if (m_gx4.int3Pending) level = 3;
    if (m_gx4.irq4Pending) level = 4;
    cpu.SetInterruptLevel(level);
}

// The K056800 MIRAC: sixteen word addresses on each side, of which the low three bits name the register (MAME's
// k056800 host_r/host_w and sound_r/sound_w, which index with offset & 7; konamigx maps both pages so that the
// address's word index is the offset). Registers 0-3 are the main CPU's to the sound CPU, 0-1 the sound CPU's to
// the main one; 4-7 are control: volume, mute, and the sound interrupt.
uint16_t Machine::MiracHostRead(uint32_t address) {
    const unsigned index = (address - 0xD52000) / 2;
    const unsigned r = index & 7;
    uint8_t v = 0;
    if (r < 2) {
        v = m_gx4.miracSndToHost[r];
    } // (r == 2: the volume-busy bits, which this board never sets)
    if (Gx4Hot().trace && r < 2) {
        static int dbgHostR = 0;
        if (dbgHostR < 300) {
            fprintf(stderr, "GX4 main R mirac[%u]=%02X pc=%06X frame=%llu\n", r, v, cpu.pc, frame);
            dbgHostR++;
        }
    }
    return static_cast<uint16_t>((v << 8) | v); // (a byte read takes the upper half: Machine::Read8)
}

void Machine::MiracHostWrite(uint32_t address, uint16_t value) {
    const unsigned index = (address - 0xD52000) / 2;
    const unsigned r = index & 7;
    const uint8_t v = static_cast<uint8_t>(value >> 8); // (a byte write puts its byte in the upper half)
    if (Gx4Hot().trace) {
        fprintf(stderr, "GX4 main->mirac[%u]=%02X pc=%06X frame=%llu\n", r, v, cpu.pc, frame);
    }
    switch (r) {
    case 0:
    case 1:
    case 2:
    case 3:
        m_gx4.miracHostToSnd[r] = v;
        break;
    case 7: // Sound interrupt: asked for while the sound side has interrupts enabled
        if (Gx4Hot().trace) {
            fprintf(stderr, "GX4 main reg7=%02X enabled=%d\n", v, m_gx4.miracIntEnabled ? 1 : 0);
        }
        if (m_gx4.miracIntEnabled && sound68k) {
            m_gx4.miracIntPending = true;
            UpdateSoundInterrupts();
        }
        break;
    default: // 4-6: K056800 front/rear volume counter (CAh up, 35h down) and mute, not modeled in MAME
        break;
    }
}

uint16_t Machine::MiracSoundRead(uint32_t address) {
    const unsigned index = (address - 0x400000) / 2;
    const unsigned r = index & 7;
    const uint8_t v = r < 4 ? m_gx4.miracHostToSnd[r] : 0;
    if (Gx4Hot().trace && r < 4) {
        static int dbgSndR = 0;
        if (dbgSndR < 300) {
            fprintf(stderr, "GX4 snd R mirac[%u]=%02X pc=%06X\n", r, v, sound68k ? sound68k->pc : 0);
            dbgSndR++;
        }
    }
    return static_cast<uint16_t>((v << 8) | v);
}

void Machine::MiracSoundWrite(uint32_t address, uint16_t value) {
    const unsigned index = (address - 0x400000) / 2;
    const unsigned r = index & 7;
    const uint8_t v = static_cast<uint8_t>(value); // (this page is wired to the lower half: umask16(0x00ff))
    switch (r) {
    case 0:
    case 1:
        m_gx4.miracSndToHost[r] = v;
        if (Gx4Hot().trace) {
            static int dbgSnd[2] = {0, 0};
            const int cap = r == 0 ? 60 : 400;
            if (dbgSnd[r] < cap) {
                fprintf(stderr, "GX4 snd mirac[%u]=%02X pc=%06X\n", r, v, sound68k ? sound68k->pc : 0);
                dbgSnd[r]++;
            }
        }
        break;
    case 4: // Sound CPU interrupt control: bit 0 enables, clearing acknowledges
        if (Gx4Hot().trace) {
            const std::vector<uint8_t> &sr = m_gx4.soundRam;
            uint32_t ptr = 0;
            if (sr.size() > 0x4000) {
                ptr = (uint32_t(sr[0x233C]) << 24) | (uint32_t(sr[0x233D]) << 16) |
                      (uint32_t(sr[0x233E]) << 8) | sr[0x233F];
            }
            fprintf(stderr, "GX4 snd reg4=%02X sptr=%08X irqc=%u\n", v, ptr,
                    static_cast<unsigned>(sound68k ? sound68k->cycles : 0));
        }
        m_gx4.miracIntEnabled = (v & 1) != 0;
        if (!m_gx4.miracIntEnabled) m_gx4.miracIntPending = false;
        UpdateSoundInterrupts();
        break;
    default: // 2-3: unknown; 5: unknown (MAME ignores both)
        break;
    }
}

uint8_t Machine::ReadK054539Reg(const uint8_t regs[0x230], const uint8_t ram[0x8000], uint8_t romAddr,
                                uint32_t &curPtr, unsigned off) {
    if (off == 0x22D) {
        if (regs[0x22F] & 0x10) {
            const uint32_t ptr = curPtr;
            const unsigned addr = static_cast<unsigned>((ptr & 0x3FFF) | ((ptr & 0x10000) >> 2));
            const uint8_t res = romAddr == 0x80
                ? ram[addr]
                : RomSample(m_roms.samples, romAddr * 0x20000u + ptr);
            curPtr = (ptr + 1) & 0x1FFFF;
            return res;
        }
        return 0;
    }
    return regs[off];
}

void Machine::WriteK054539Reg(uint8_t regs[0x230], uint8_t posLatch[8][3], uint8_t ram[0x8000],
                              uint8_t &romAddr, uint32_t &curPtr, unsigned off, uint8_t value,
                              bool &latchedPosition) {
    latchedPosition = false;
    if (off == 0x214) {
        const bool regupdate = !(regs[0x22F] & 0x80);
        const bool latched = (regs[0x22F] & 0x01) != 0;
        for (int ch = 0; ch < 8; ++ch) {
            if (!(value & (1u << ch))) continue;
            if (latched) {
                for (int b = 0; b < 3; b++) {
                    regs[ch * 0x20 + 0x0C + b] = posLatch[ch][b];
                }
            }
            if (regupdate) regs[0x22C] |= static_cast<uint8_t>(1u << ch);
        }
    } else if (off == 0x215) {
        const bool regupdate = !(regs[0x22F] & 0x80);
        for (int ch = 0; ch < 8; ++ch) {
            if (!(value & (1u << ch))) continue;
            if (regupdate) regs[0x22C] &= static_cast<uint8_t>(~(1u << ch));
        }
    } else if (off < 0x100 && (off & 0x1F) >= 0x0C && (off & 0x1F) <= 0x0E) {
        if (regs[0x22F] & 0x01) {
            posLatch[off >> 5][(off & 0x1F) - 0x0C] = value;
            latchedPosition = true;
        }
    } else if (off == 0x22D) {
        if (romAddr == 0x80) {
            const uint32_t ptr = curPtr;
            const unsigned addr = static_cast<unsigned>((ptr & 0x3FFF) | ((ptr & 0x10000) >> 2));
            ram[addr] = value;
        }
        curPtr = (curPtr + 1) & 0x1FFFF;
    } else if (off == 0x22E) {
        romAddr = value;
        curPtr = 0;
    }
    if (!latchedPosition) {
        regs[off] = value;
    }
}

uint16_t Machine::Sound68kBus::Read(uint32_t address) {
    Machine &m = machine;
    address &= ~1u;
    if (address < 0x40000) { // program ROM (all 256 KB of it mapped)
        const std::vector<uint8_t> &rom = m.m_gx4.soundProgram;
        if (address + 1 < rom.size()) return static_cast<uint16_t>((rom[address] << 8) | rom[address + 1]);
        return 0;
    }
    if (address >= 0x100000 && address < 0x110000) { // 64 KB of work RAM
        const std::vector<uint8_t> &r = m.m_gx4.soundRam;
        const size_t at = address - 0x100000;
        return static_cast<uint16_t>((r[at] << 8) | r[at + 1]);
    }
    if (address >= 0x200000 && address < 0x200500) {
        // The two K054539s share a page: the first in the upper byte, the second in the lower (MAME's
        // umask16(0xff00) and umask16(0x00ff)).
        const unsigned reg = ((address - 0x200000) / 2) % 0x230;
        const uint8_t hi = m.ReadK054539Reg(m.m_gx4.k539Regs[0], m.m_gx4.k539Ram[0], m.m_gx4.k539RomAddr[0],
                                            m.m_gx4.k539CurPtr[0], reg);
        const uint8_t lo = m.ReadK054539Reg(m.m_gx4.k539Regs[1], m.m_gx4.k539Ram[1], m.m_gx4.k539RomAddr[1],
                                            m.m_gx4.k539CurPtr[1], reg);
        return static_cast<uint16_t>((hi << 8) | lo);
    }
    if (address >= 0x400000 && address < 0x400020) return m.MiracSoundRead(address);
    if (address >= 0x300000 && address <= 0x300001) return m.DaspDataRead();
    if (address >= 0x500000 && address <= 0x500001) return m.DaspStatusRead();
    if (address >= 0x580000 && address <= 0x580001) return 0xFFFF; // 'NRES': MAME leaves it undriven
    return 0;
}

void Machine::Sound68kBus::Write(uint32_t address, uint16_t value, uint16_t mask) {
    Machine &m = machine;
    address &= ~1u;
    if (address >= 0x100000 && address < 0x110000) {
        std::vector<uint8_t> &r = m.m_gx4.soundRam;
        const size_t at = address - 0x100000;
        const uint16_t prev = static_cast<uint16_t>((r[at] << 8) | r[at + 1]);
        const uint16_t next = static_cast<uint16_t>((prev & ~mask) | (value & mask));
        r[at] = static_cast<uint8_t>(next >> 8);
        r[at + 1] = static_cast<uint8_t>(next);
        return;
    }
    if (address >= 0x200000 && address < 0x200500) {
        const unsigned reg = ((address - 0x200000) / 2) % 0x230;
        // (CPS2RECOMP_GX4K539W, solo lectura): escrituras 68k a la pagina de los K054539 en una ventana de frames.
        if (getenv("CPS2RECOMP_GX4K539W") && m.frame >= 3200 && m.frame <= 3260) {
            fprintf(stderr, "K539W frame=%u addr=%06X val=%04X mask=%04X reg=%03X pc=%06X\n",
                    m.frame, address, value, mask, reg, m.sound68k ? m.sound68k->pc : 0);
        }
        bool latched = false;
        if (mask & 0xFF00) {
            const uint8_t v = static_cast<uint8_t>(value >> 8);
            m.WriteK054539Reg(m.m_gx4.k539Regs[0], m.m_gx4.k539PosLatch[0], m.m_gx4.k539Ram[0],
                              m.m_gx4.k539RomAddr[0], m.m_gx4.k539CurPtr[0], reg, v, latched);
            m.GxType4K054539Write(0, reg, v);
        }
        if (mask & 0x00FF) {
            const uint8_t v = static_cast<uint8_t>(value);
            m.WriteK054539Reg(m.m_gx4.k539Regs[1], m.m_gx4.k539PosLatch[1], m.m_gx4.k539Ram[1],
                              m.m_gx4.k539RomAddr[1], m.m_gx4.k539CurPtr[1], reg, v, latched);
            m.GxType4K054539Write(1, reg, v);
        }
        return;
    }
    if (address >= 0x400000 && address < 0x400020) {
        if (Gx4Hot().trace) {
            static int dbgW = 0;
            if (dbgW < 30) {
                fprintf(stderr, "GX4 snd WR %06X=%04X mask=%04X pc=%06X\n", address, value, mask,
                        m.sound68k ? m.sound68k->pc : 0);
                dbgW++;
            }
        }
        m.MiracSoundWrite(address, value);
        return;
    }
    if (address >= 0x300000 && address <= 0x300001) {
        m.DaspDataWrite(static_cast<uint8_t>(value & 0xFF));
        return;
    }
    if (address >= 0x500000 && address <= 0x500001) { // DASP control word (and the K054539 IRQ gate)
        m.DaspControlWrite(static_cast<uint8_t>(value & 0xFF));
        return;
    }
    // (0x580000 'NRES' and the rest: nothing)
}

uint8_t Machine::Sound68kBus::Read8(uint32_t address) {
    const uint16_t w = Read(address & ~1u);
    return static_cast<uint8_t>((address & 1) ? w : w >> 8);
}

uint16_t Machine::Sound68kBus::Read16(uint32_t address) {
    return Read(address);
}

void Machine::Sound68kBus::Write8(uint32_t address, uint8_t value) {
    Write(address & ~1u, static_cast<uint16_t>((address & 1) ? value : (value << 8)),
          static_cast<uint16_t>((address & 1) ? 0x00FF : 0xFF00));
}

void Machine::Sound68kBus::Write16(uint32_t address, uint16_t value) {
    Write(address, value, 0xFFFF);
}

void Machine::GxType4GenerateK054539Audio() {
    if (!m_gxtype4 || !m_gx4.soundRunning) return;
    // (CPS2RECOMP_K539REGS=fr1,fr2,...): vuelca los regs de voz de ambos chips en esos frames,
    // en el mismo formato que Temp/vibe/mame/dumpk539.lua, para comparar estado del driver.
    if (const char *wantFrames = getenv("CPS2RECOMP_K539REGS")) {
        const char *p = wantFrames;
        bool wanted = false;
        while (*p) {
            char *end = nullptr;
            const unsigned long long v = strtoull(p, &end, 10);
            if (end != p && v == frame) { wanted = true; break; }
            p = (*end == ',') ? end + 1 : end;
            if (*p == 0) break;
        }
        if (wanted) {
            fprintf(stderr, "OURMBX frame=%u mbox=%02X.%02X.%02X.%02X sndack=%02X.%02X\n",
                    frame, m_gx4.miracHostToSnd[0], m_gx4.miracHostToSnd[1],
                    m_gx4.miracHostToSnd[2], m_gx4.miracHostToSnd[3],
                    m_gx4.miracSndToHost[0], m_gx4.miracSndToHost[1]);
            for (int chip = 0; chip < 2; ++chip) {
                const uint8_t *regs = m_gx4.k539Regs[chip];
                fprintf(stderr, "=== K539 regs @ frame %u (nuestro) ===\nchip%d keyon=%02X ctrl22f=%02X spc=%06X\n",
                        frame, chip, regs[0x22C], regs[0x22F], sound68k ? sound68k->pc : 0);
                for (int vch = 0; vch < 8; ++vch) {
                    const uint8_t *b1 = regs + 0x20 * vch;
                    const uint8_t *b2 = regs + 0x200 + vch * 2;
                    fprintf(stderr, "  v%d pan=%02X vol=%02X bval=%02X delta=%02X%02X%02X pos=%02X%02X%02X mode=%02X\n",
                            vch, b1[0x05], b1[0x03], b1[0x04], b1[0x02], b1[0x01], b1[0x00],
                            b1[0x0E], b1[0x0D], b1[0x0C], b2[0]);
                }
            }
        }
    }
    // Diagnostico temporal (CPS2RECOMP_AUDIO_TRACE): PC del 68k de sonido y estado DASP.
    if (Gx4Hot().audioTrace && sound68k && (frame % 300) == 0) {
        fprintf(stderr, "ATRACE4 frame=%u spc=%06X daspCtl=%02X daspRanFor=%llu\n", frame, sound68k->pc,
                m_gx4.daspControl, static_cast<unsigned long long>(m_gx4.daspRanFor));
    }
    SynthesizeK054539(m_rungunFrameStartSamples + static_cast<uint64_t>(m_rungunFrameSamples),
                      m_gx4.k539Regs, m_gx4.k539Ram, m_gx4.k539ReverbPos, m_gx4.k54539Ch,
                      1.0, 1.0, true, true, m_gx4.dasp.get());
}


void Machine::RunLine() {
    if (m_gxtype4) {
        // GX505 Type 4: 264 lines (MAME konamigx.cpp: set_raw(8000000,512,0,383, 224+16+8+16=264,0,223) -> 59.185 Hz), IRQ1 at scanline 240 (vblank), IRQ2 programmable hblank
        if (m_gx4.scanline == 0) {
            // Screen update at frame start (placeholder for F1)
        }
        m_gx4.scanline = (m_gx4.scanline + 1) % 264;
        m_line = m_gx4.scanline;
        
        // The K053252 interrupts, as konamigx raises them: INT1 (vblank, IRQ1) at scanline 240 and
        // INT2 (hblank, IRQ2) any line before it, each once per line while asked for, gated by the
        // enables written to 0xD56001 (wrport1_1) or by the "ask again" bits the acks set.
        if (m_gx4.scanline == 240) {
            // Snapshot K055673 OBJSET2 bank/opset registers at end of active display (before the
            // line-240 CPU slice / IRQ1 handler touches them). El render presentado usa este mismo
            // snapshot (spriteRegsDisplay): es el banco que estuvo vivo durante las lineas visibles
            // del frame que acaba de terminar. Ver ESTADO_ACTUAL.md (bloque lavanda 2026-12-21).
            // MISMO patron para la PSAC2 (K053936): el juego programa la config de lineRam/rozCtrl
            // del monitor de ESTE periodo durante las lineas visibles; el estado de entrada del
            // periodo siguiente ya es la config del OTRO monitor (demo: pares 2198/D588, impares
            // 1718/C120; MAME programa exactamente los mismos valores en la misma paridad). Inyectar
            // el estado de MAME de la misma escena en nuestro renderizador reproduce la vista ancha
            // correcta (fA_002300.png), asi que el renderer esta bien y el fallo era rendir con la
            // config del otro monitor o con una mezcla a mitad de escritura.
            if (m_gx4.lineRamShown.size() != m_gx4.lineRam.size())
                m_gx4.lineRamShown.resize(m_gx4.lineRam.size());
            std::copy(m_gx4.lineRam.begin(), m_gx4.lineRam.end(), m_gx4.lineRamShown.begin());
            std::memcpy(m_gx4.rozCtrlShown, m_gx4.rozCtrl, sizeof(m_gx4.rozCtrlShown));
            std::memcpy(m_gx4.mixerRegsShown, m_gx4.mixerRegs, sizeof(m_gx4.mixerRegsShown));
            m_gx4.psacBankShown = m_gx4.psacBank;
            {
                const size_t psacBankOff = (m_gx4.psacBank & 0x10) ? 0x8000 : 0;
                m_gx4.psacRamShown.assign(m_gx4.psacRam.begin() + psacBankOff, m_gx4.psacRam.begin() + psacBankOff + 0x8000);
            }
            // Anillo diagnostico (CPS2RECOMP_GX4_PSAC_LAG): estados de linea 240 de los ultimos periodos.
            if (g_gx4PsacRingLr[0].size() != m_gx4.lineRam.size())
                for (unsigned i = 0; i < 4; i++) g_gx4PsacRingLr[i].resize(m_gx4.lineRam.size());
            std::copy(m_gx4.lineRam.begin(), m_gx4.lineRam.end(), g_gx4PsacRingLr[g_gx4PsacRingIdx].begin());
            std::memcpy(g_gx4PsacRingCtrl[g_gx4PsacRingIdx], m_gx4.rozCtrl, sizeof(g_gx4PsacRingCtrl[0]));
            g_gx4PsacRingIdx = (g_gx4PsacRingIdx + 1) & 3;
            uint16_t preRollDisplay12 = m_gx4.spriteRegsDisplay[12];
            std::copy(std::begin(m_gx4.spriteRegsDisplay), std::end(m_gx4.spriteRegsDisplay), std::begin(m_gx4.spriteRegsPrev));
            std::copy(std::begin(m_gx4.spriteRegs), std::end(m_gx4.spriteRegs), std::begin(m_gx4.spriteRegsDisplay));
            (void)preRollDisplay12;
            if (Gx4Hot().sprDbg && m_gx4.frame >= 3794 && m_gx4.frame <= 3806) {
                fprintf(stderr, "SPRDBG latch frame=%llu scan=%d live12=%04X live13=%04X live14=%04X prev12=%04X\n",
                        static_cast<unsigned long long>(m_gx4.frame), m_gx4.scanline,
                        m_gx4.spriteRegs[12], m_gx4.spriteRegs[13], m_gx4.spriteRegs[14],
                        m_gx4.spriteRegsPrev[12]);
            }
            // MAME's konamigx_type4_scanline at 240, verbatim order: IRQ1 first (the syncen&0x20 outer
            // test is commented out there for type 3/4, so 0x20 is simply cleared), asked once if the
            // enable (wrport1_1 bits 7+0) is set or bit 0x01 was latched by a write with bit 7 set;
            // with wrport1_1=0/syncen=0 (POST before the game init writes 0x85) no IRQ1 is asked,
            // exactly as in MAME. Then dmastart_callback from the same callback.
            m_gx4.syncen &= static_cast<uint8_t>(~0x20);
            if ((m_gx4.wrport1_1 & 0x81) == 0x81 || (m_gx4.syncen & 0x01)) {
                m_gx4.syncen &= static_cast<uint8_t>(~0x01);
                m_gx4.int1Pending = true;
                if (Gx4Hot().htrace) {
                    fprintf(stderr, "GX4 HTRACE irq1-raise frame=%llu cycles=%llu sr=%04X level=%u pc=%06X\n",
                            static_cast<unsigned long long>(frame),
                            static_cast<unsigned long long>(cpu.cycles), cpu.SR(), cpu.InterruptLevel(), cpu.pc);
                }
                UpdateMainInterrupts();
            }
            // MAME's dmastart_callback, called from the same scanline-240 callback: raise the object DMA
            // busy flag (rdport1_3 bit 1, read back at 0xD5A003 bit 1) and schedule the transfer's end,
            // 288 us with DOTSEL1 (wrport2 bit 0) set, 384 us otherwise, on the 24 MHz main clock. No
            // z-buffer copy: konamigx_objdma is disabled for this board (see GxType4VBlank).
            m_gx4.rdport1_3 |= 2;
            m_gx4.dmaActive = true;
            const uint32_t usec = (m_gx4.wrport2 & 1) ? 288u : 384u;
            m_gx4.dmaEndCycle = cpu.cycles + static_cast<uint64_t>(usec) * 24u;
            if (Gx4Hot().trace && m_gx4.frame < 1200) {
                fprintf(stderr, "GX4 dmastart frame=%llu end=%llu usec=%u wrport2=%02X wrport1_1=%02X syncen=%02X\n",
                        static_cast<unsigned long long>(m_gx4.frame),
                        static_cast<unsigned long long>(m_gx4.dmaEndCycle),
                        usec, m_gx4.wrport2, m_gx4.wrport1_1, m_gx4.syncen);
            }
        } else if (m_gx4.scanline < 240) {
            if (m_gx4.syncen & 0x40) {
                m_gx4.syncen &= ~0x40;
                if ((m_gx4.wrport1_1 & 0x82) == 0x82 || (m_gx4.syncen & 0x02)) {
                    m_gx4.syncen &= ~0x02;
                    m_gx4.int2Pending = true;
                    if (Gx4Hot().trace && frame >= 2130 && frame <= 2170) {
                        fprintf(stderr, "GX4 irq2 raise line=%d frame=%llu\n", m_gx4.scanline, frame);
                    }
                    UpdateMainInterrupts();
                }
            }
        }
        
        // Run main CPU for one line
        m_lineStart += static_cast<uint64_t>(m_cyclesPerLine * cpuSpeed);
        const unsigned traceFrame = Gx4Hot().traceFrame ? Gx4Hot().traceFrame : 2000u;
        cpu.traceAll = Gx4Hot().trace && m_gx4.frame >= traceFrame && m_gx4.frame < traceFrame + 3;
        // TEMPORARY DIAGNOSTIC (CPS2RECOMP_FRAMEPROFILE=1): split main 68k vs sound side per line.
        static const bool lineProfile = getenv("CPS2RECOMP_FRAMEPROFILE") != nullptr; // (una vez: static)
        static double prof68kUs = 0, profSoundUs = 0;
        static long long profLines = 0;
        const double lpT0 = lineProfile ? std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count() : 0;
        cpu.Run(m_lineStart, cpuMode);
        cpu.traceAll = false;
        if (lineProfile) {
            const double lpT1 = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
            prof68kUs += lpT1 - lpT0;
            m_gx4.soundCycles += m_gx4.soundCyclesPerLine;
            RunSound68k(m_gx4.soundCycles);
            const double lpT2 = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
            profSoundUs += lpT2 - lpT1;
            if (++profLines % 26400 == 0) {
                fprintf(stderr, "FRAMEPROFILE f%lld: main68k=%.1fms sound68k+dsp=%.1fms (per frame, medios)\n",
                        profLines / 264, prof68kUs / (profLines / 264) / 1000.0,
                        profSoundUs / (profLines / 264) / 1000.0);
            }
            return;
        }
        // The object DMA's end (MAME's dmaend_callback timer): checked between lines, so it lands at the
        // first line boundary at or after the scheduled cycle (288/384 us is 4.5/6 lines from 240).
        if (m_gx4.dmaActive && cpu.cycles >= m_gx4.dmaEndCycle) {
            GxType4EndSpriteDma();
        }
        if (Gx4Hot().trace && m_gx4.frame == 2000 && (m_gx4.scanline % 32) == 0) {
            fprintf(stderr, "GX4 line=%d pc=%06X\\n", m_gx4.scanline, cpu.pc);
            cpu.DumpPcRing();
        }

        // Run the sound 68000 for one line (8 MHz against the main CPU's 24 MHz)
        m_gx4.soundCycles += m_gx4.soundCyclesPerLine;
        RunSound68k(m_gx4.soundCycles);
        return;
    }
    if (m_rungun) {
        if (m_line == 0) ScreenUpdate();
        // (Run&Gun's board: its own timing — RungunVBlank() is called by RunFrame() at the blanking edge,
        // which this loop exits before ever executing line kBlankingLine)

        m_lineStart += static_cast<uint64_t>(m_cyclesPerLine * cpuSpeed);
        cpu.Run(m_lineStart, cpuMode);
        RunSound(kSoundCyclesPerLine);
        m_line = (m_line + 1) % kLines;
        return;
    }
    // The video chip's two line counters count down each line (and start again at the top of the frame);
    // one reaching zero asks for a raster interrupt, which comes as far into the line as the third says
    bool raster = false;
    for (int n = 0; n < 2 && !m_cps1; n++) {
        if (m_line == 0) {
            m_rasterCounter[n] = m_rasterReload[n];
        } else {
            m_rasterCounter[n] = (m_rasterCounter[n] - 1) & 0x1FF;
        }
        raster = raster || m_rasterCounter[n] == 0;
    }
    m_rasterCounter[2] = m_rasterReload[2];

    if (m_line == kBlankingLine) {
        m_blankInterrupt = true;
        UpdateInterruptLevel();
        if (m_cps1) {
            video.LatchObjectsCps1();
            if (nativeVideo.Active()) {
                nativeVideo.frame = frame;
                nativeVideo.BoardObjectsCps1(native_video::DecodeObjectsCps1(videoRam.data(), cpsA), video.Options());
            }
        } else {
            video.LatchObjects(&objectRam[m_objectBank ? 0x2000 : 0], m_extra ? objectsFromExtra[m_objectBank ? 1 : 0] : nullptr);
            if (nativeVideo.Active()) {
                nativeVideo.frame = frame;
                nativeVideo.BoardObjects(native_video::DecodeObjects(&objectRam[m_objectBank ? 0x2000 : 0], objectRegs,
                                                                  m_extra ? objectsFromExtra[m_objectBank ? 1 : 0] : nullptr),
                                         video.Options());
            }
        }
    }

    // (the board's timing: the video chip's DMA holds the 68000's bus at the start of the line)
    if (boardTiming) {
        const uint32_t dma = LineDma();
        cpu.cycles += dma;
        dmaCounted += dma;
    }

    // (the CPU stops a little after the time it is given, and the next line is that much shorter for it)
    const uint64_t start = m_lineStart;
    m_lineStart += static_cast<uint64_t>(m_cyclesPerLine * cpuSpeed);
    if (raster) {
        cpu.Run(start + static_cast<uint64_t>(m_rasterCounter[2]) * 4, cpuMode);
        m_rasterInterrupt = true;
        UpdateInterruptLevel();
    }
    cpu.Run(m_lineStart, cpuMode);

    RunSound(kSoundCyclesPerLine);

    if (nativeVideo.checking && m_line >= Video::kFirstLine && m_line < Video::kFirstLine + Video::kHeight) {
        // (the registers the line is drawn with, as the game's side has them: --video check)
        nativeVideo.frame = frame;
        nativeVideo.BoardLayers(native_video::DecodeLayers(cpsA, cpsB, objectRegs, m_roms.board.layerControl, nativeVideo.cps1Masks),
                                m_line - Video::kFirstLine);
    }
    if (drawing && m_line >= Video::kFirstLine && m_line < Video::kFirstLine + Video::kHeight) {
        const int row = m_line - Video::kFirstLine;
        uint32_t *out = &m_picture[static_cast<size_t>(row) * m_pictureWidth];
        // (--video native: the line drawn from the game's side's records, with no model of the board's video chips; but
        // before the game's first object list, and for a tool that probes the layers: video.cpp)
        auto draw = [&](uint32_t *to) {
            if (!(nativeVideo.drawsPicture && !video.layerProbe && nativeVideo.DrawLine(row, to, video.Options()))) {
                video.RenderLine(row, to);
            }
        };
        // (a machine whose picture another draws from its records keeps only them, but for a check: ownPicture)
        if (!ownPicture && !nativeVideo.checking) {
        } else if (m_panelDrawing) {
            DrawPanelApart(row, out, draw);
        } else {
            draw(out);
        }
        if (nativeVideo.Active()) {
            nativeVideo.BoardLine(row, &m_picture[static_cast<size_t>(row) * m_pictureWidth], video.Options(), video.ComparablePicture());
        }
    }
    m_line = (m_line + 1) % kLines;
}

// A line for the zoom that leaves the panel where it is (Unpanelled): drawn with the panel's pixels marked, which are
// noted and the marks taken off (the line as it would have been); and drawn again without the panel's objects and
// scroll screens
void Machine::DrawPanelApart(int row, uint32_t *out, const std::function<void(uint32_t *)> &draw) {
    const size_t at = static_cast<size_t>(row) * m_pictureWidth;
    video.markObjects = true;
    video.markLayers = panel.layers;
    draw(out);
    video.markObjects = false;
    video.markLayers = 0;
    for (int x = 0; x < m_pictureWidth; x++) {
        m_panelPixels[at + x] = (out[x] & 0x40000000u) ? 1 : 0;
        out[x] &= 0x00FFFFFFu;
    }
    // (the game's own objects hidden stay hidden: theirs or the panel's)
    static thread_local bool (*gameHides)(uint32_t, uint16_t) = nullptr;
    static thread_local bool (*panelObject)(uint32_t, uint16_t) = nullptr;
    gameHides = video.hideObject;
    panelObject = panel.object;
    const unsigned layers = video.layerMask;
    video.hideObject = [](uint32_t tile, uint16_t attributes) {
        return (gameHides && gameHides(tile, attributes)) || panelObject(tile, attributes);
    };
    video.layerMask = layers & ~panel.layers;
    draw(&m_unpanelled[at]);
    video.hideObject = gameHides;
    video.layerMask = layers;
}

// The Z80 and the QSound chip for a stretch of time. The Z80's cycle count is the sound side's clock: it
// runs to the next thing due (its interrupt, 250 times a second; the chip's next sample; the end of the
// stretch), a little past it, and then what has come due happens.
void Machine::RunSound(int cycles) {
    if (m_rungun) {
        // (Run&Gun's board: the Z80 runs, and its two K054539's timers run: the first one's output paces the sound
        // program's main loop through the Z80's NMI (its rising edge, when sound control bit 4 arms it))
        m_soundTime += static_cast<uint64_t>(cycles);
        while (soundCpu.cycles < m_soundTime) {
            uint64_t next = m_soundTime;
            for (int chip = 0; chip < 2; chip++) {
                if (m_rg.k539TimerPeriod[chip] && m_rg.k539TimerAt[chip] < next && m_rg.k539TimerAt[chip] > soundCpu.cycles) {
                    next = m_rg.k539TimerAt[chip];
                }
            }
            if (m_rg.nmiLine) {
                extern unsigned g_rgNmiRises; ++g_rgNmiRises;
                soundCpu.RaiseNmi();
            }
            soundCpu.Run(next, soundMode);
            for (int chip = 0; chip < 2; chip++) {
                while (m_rg.k539TimerPeriod[chip] && m_rg.k539TimerAt[chip] <= soundCpu.cycles) {
                    RunK054539Timer(chip);
                    m_rg.k539TimerAt[chip] += m_rg.k539TimerPeriod[chip];
                }
            }
        }
        return;
    }
    if (m_classic) {
        RunClassicSound(cycles);
        return;
    }
    m_soundTime += static_cast<uint64_t>(cycles);
    while (soundCpu.cycles < m_soundTime) {
        const uint64_t next = std::min({m_soundTime, m_soundInterruptAt, m_sampleAt});
        if (m_soundRunning && soundSide != SoundSide::Driver) {
            soundCpu.Run(next, soundMode);
        } else if (m_driverInterrupt) {
            // (where the Z80 would take it: as it next runs)
            m_driverInterrupt = false;
            soundDriver->Interrupt();
        }
        soundCpu.cycles = std::max(soundCpu.cycles, next); // (held in reset or halted: time passes all the same)
        while (m_soundInterruptAt <= soundCpu.cycles) {
            m_soundInterruptAt += kSoundInterruptPeriod;
            if (m_soundRunning) {
                if (soundSide != SoundSide::Driver) {
                    soundCpu.RaiseInterrupt();
                }
                if (soundSide == SoundSide::Check) {
                    soundDriver->Interrupt();
                } else if (soundSide == SoundSide::Driver) {
                    m_driverInterrupt = true;
                }
            }
        }
        while (m_sampleAt <= soundCpu.cycles) {
            if (!m_chipQueue.empty() && m_chipNext <= m_sampleAt) {
                const ChipWrite write = m_chipQueue.front();
                m_chipQueue.erase(m_chipQueue.begin());
                qsound.Write(0, static_cast<uint8_t>(write.data >> 8));
                qsound.Write(1, static_cast<uint8_t>(write.data));
                qsound.Write(2, write.reg);
                m_chipLast = m_sampleAt;
                if (!m_chipQueue.empty()) {
                    m_chipNext = m_chipLast + m_chipQueue.front().gap;
                }
            }
            int16_t sample[2];
            qsound.Step(sample);
            if (extraSound) {
                extraSound->RunTo(m_sampleAt);
                int16_t extra[2];
                extraSound->Step(extra);
                for (int n = 0; n < 2; n++) {
                    sample[n] = static_cast<int16_t>(std::clamp(sample[n] + extra[n], -32768, 32767));
                }
            }
            audio.push_back(sample[0]);
            audio.push_back(sample[1]);
            m_sampleCount++;
            m_sampleAt = (m_sampleCount + 1) * kSoundClock / QSound::kSampleRate;
        }
    }
    if (soundSide == SoundSide::Check) {
        CompareSound();
    }
}

// (Run&Gun's K054539 timer tick: its output toggles, and on the rising edge, when sound control bit 4 arms it, it
// raises the Z80's NMI — the same as MAME's k054539_nmi_gen)
void Machine::RunK054539Timer(int chip) {
    if (!(m_rg.k539Regs[chip][0x22F] & 0x20)) {
        return;
    }
    const bool state = !static_cast<bool>(m_rg.k539TimerState[chip]);
    m_rg.k539TimerState[chip] = static_cast<uint8_t>(state);
    if (chip == 0 && (m_rg.soundCtrl & 0x10) && !m_rg.nmiClk && state) {
        extern unsigned g_rgNmiRises; ++g_rgNmiRises;
        soundCpu.RaiseNmi();
    }
    m_rg.nmiClk = state;
}

// The classic CPS-1's Z80 and its chips for a stretch of time (`cycles` of 8 MHz). Its cycle count is the clock
// here: it runs to the next thing its chips have due (a timer, a sample) and then that happens. Its interrupt is
// the YM2151's line, up for as long as a timer that interrupts has run out and the program has not cleared it.
void Machine::RunClassicSound(int cycles) {
    m_classicFraction += static_cast<uint64_t>(cycles) * Cps1Sound::kClock;
    m_soundTime += m_classicFraction / kSoundClock;
    m_classicFraction %= kSoundClock;
    while (soundCpu.cycles < m_soundTime) {
        const uint64_t next = std::min(m_soundTime, m_classic->NextEvent());
        soundCpu.SetInterruptLine(m_classic->Interrupt());
        soundCpu.Run(next, soundMode);
        soundCpu.cycles = std::max(soundCpu.cycles, next);
        m_classic->RunTo(soundCpu.cycles, audio);
    }
}

// The Z80's writes to the chip and the driver's must be the same, in the same order (they need not come at
// the same moment: the Z80 takes time over its work)
void Machine::CompareSound() {
    const size_t count = std::min(m_z80Writes.size(), m_driverWrites.size());
    for (size_t n = 0; n < count; n++) {
        const ChipWrite &z80 = m_z80Writes[n], &driver = m_driverWrites[n];
        if (z80.reg == driver.reg && z80.data == driver.data) {
            if (m_gapStats) {
                GapStat &stat = (*m_gapStats)[z80.pc];
                stat.count++, stat.z80 += z80.gap, stat.driver += driver.gap;
            }
            continue;
        }
        m_soundHistory.insert(m_soundHistory.end(), m_z80Writes.begin(), m_z80Writes.begin() + static_cast<ptrdiff_t>(n));
        fprintf(stderr, "sound driver differs from the Z80 at chip write %llu (frame %llu)\n",
                static_cast<unsigned long long>(soundWritesChecked + n), static_cast<unsigned long long>(frame));
        fprintf(stderr, "  before:");
        for (const ChipWrite &w : m_soundHistory) {
            fprintf(stderr, " %02X=%04X@%04X", w.reg, w.data, w.pc);
        }
        fprintf(stderr, "\n");
        auto list = [&](const char *name, const std::vector<ChipWrite> &writes, bool pcs) {
            fprintf(stderr, "  %-7s", name);
            for (size_t k = n > 6 ? n - 6 : 0; k < writes.size() && k < n + 10; k++) {
                fprintf(stderr, "%s%02X=%04X", k == n ? " >" : " ", writes[k].reg, writes[k].data);
                if (pcs) {
                    fprintf(stderr, "@%04X", writes[k].pc);
                }
            }
            fprintf(stderr, "\n");
        };
        list("Z80:", m_z80Writes, true);
        list("driver:", m_driverWrites, false);
        // (what each has for the voice: the Z80's memory for its two tracks, in the sound program's layout)
        const unsigned voice = z80.reg >= 0x80 ? z80.reg & 15 : z80.reg >> 3;
        soundDriver->Describe(voice);
        for (int which = 0; which < 2; which++) {
            fprintf(stderr, "  Z80 %s %u:", which ? "music" : "effect", voice);
            for (unsigned at = 0; at < 0x68; at++) {
                fprintf(stderr, "%s%02X", at % 8 ? " " : "  ", soundRam2[0x200 + which * 0x680 + voice * 0x68 + at]);
            }
            fprintf(stderr, "\n");
        }
        for (unsigned n = 0; n < 3; n++) {
            fprintf(stderr, "  Z80 ADPCM %u:", n);
            for (unsigned at = 0; at < 0x18; at++) {
                fprintf(stderr, "%s%02X", at % 8 ? " " : "  ", soundRam2[0xF00 + n * 0x18 + at]);
            }
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "  Z80 stereo %02X\n", soundRam2[8]);
        exit(3);
    }
    m_soundHistory.insert(m_soundHistory.end(), m_z80Writes.begin(), m_z80Writes.begin() + static_cast<ptrdiff_t>(count));
    if (m_soundHistory.size() > 24) {
        m_soundHistory.erase(m_soundHistory.begin(), m_soundHistory.end() - 24);
    }
    soundWritesChecked += count;
    m_z80Writes.erase(m_z80Writes.begin(), m_z80Writes.begin() + static_cast<ptrdiff_t>(count));
    m_driverWrites.erase(m_driverWrites.begin(), m_driverWrites.begin() + static_cast<ptrdiff_t>(count));
}

// --- the 68000's bus ---

uint16_t Machine::Fetch16(uint32_t address) {
    if (address < m_roms.opcodes.size()) {
        return Word(&m_roms.opcodes[address]);
    }
    if (InExtra(address)) {
        return Word(&m_extra->opcodes[address - m_extraBase]);
    }
    return Read16(address); // (code in RAM is not enciphered)
}

// The 68000's clocks the CPS-A's DMA holds the bus for at the start of this line (docs/TIMING.md), as jtcps2 has the
// chip (jtcps1_dma.v, after jotego's measurements of a board): a word every 4 clocks, of the row scroll's table (one
// a line), a scroll layer's next row of tiles (100, 98 and 30 words) when the line with its vertical scroll reaches
// one, and every enabled palette page (512 words) at the line after the game sets the palette's base. Lines are
// counted as the chip's DMA counts them, two ahead of the picture's; none in vertical blanking but the palette's.
uint32_t Machine::LineDma() {
    const int v = (m_line + 2) % kLines;
    const bool rows = v < 240 || v > 257;
    const uint16_t control = cpsA[0x22 / 2];
    const int next = v + 1;
    uint32_t words = 0;
    if ((control & 1) && rows) {
        words += 1;
    }
    if ((control & 2) && rows && ((next + cpsA[0x0E / 2]) & 7) == 0) {
        words += 100;
    }
    if ((control & 4) && rows && ((next + cpsA[0x12 / 2]) & 15) == 0) {
        words += 98;
    }
    if ((control & 8) && ((rows && ((next + cpsA[0x16 / 2]) & 15) == 0) || v == 0)) {
        words += 30;
    }
    if (m_palettePending) {
        m_palettePending = false;
        unsigned pages = 0;
        for (uint16_t enabled = cpsB[0x30 / 2] & 0x3F; enabled; enabled &= enabled - 1) {
            pages++;
        }
        words += pages * 512;
    }
    return words ? words * 4 + 2 : 0; // (and its start)
}

// 68000 cycles into the line
int Machine::LineCycles() const {
    return static_cast<int>(static_cast<int64_t>(cpu.cycles) - static_cast<int64_t>(m_lineStart - static_cast<uint64_t>(m_cyclesPerLine * cpuSpeed)));
}

uint16_t Machine::Read16(uint32_t address) {
    if (m_gxtype4) {
        return ReadGxType4(address);
    }
    if (m_rungun) {
        return ReadRungun(address);
    }
    if (address >= 0xFF0000) {
        return Word(&ram[address & 0xFFFE]);
    }
    if (address < m_roms.program.size()) {
        return Word(&m_roms.program[address]);
    }
    if (address >= 0x900000 && address < 0x930000) {
        return Word(&videoRam[address - 0x900000]);
    }
    if (InExtra(address)) {
        ReadExtra();
        return Word(&m_extra->program[address - m_extraBase]);
    }
    return ReadRegister(address);
}

uint8_t Machine::Read8(uint32_t address) {
    if (m_gxtype4) {
        const uint16_t word = ReadGxType4(address & ~1u);
        return static_cast<uint8_t>((address & 1) ? word : word >> 8);
    }
    if (m_rungun) {
        const uint16_t word = ReadRungun(address & ~1u);
        return static_cast<uint8_t>((address & 1) ? word : word >> 8);
    }
    if (address >= 0xFF0000) {
        return ram[address & 0xFFFF];
    }
    if (address < m_roms.program.size()) {
        return m_roms.program[address];
    }
    if (address >= 0x900000 && address < 0x930000) {
        return videoRam[address - 0x900000];
    }
    if (InExtra(address)) {
        ReadExtra();
        return m_extra->program[address - m_extraBase];
    }
    const uint16_t word = ReadRegister(address & ~1u);
    return static_cast<uint8_t>((address & 1) ? word : word >> 8);
}

void Machine::Write16(uint32_t address, uint16_t value) {
    if (m_gxtype4) {
        WriteGxType4(address, value, 0xFFFF);
        return;
    }
    if (m_rungun) {
        WriteRungun(address, value, 0xFFFF);
        return;
    }
    if (address >= 0xFF0000) {
        SetWord(&ram[address & 0xFFFE], value);
        return;
    }
    if (address >= 0x900000 && address < 0x930000) {
        SetWord(&videoRam[address - 0x900000], value);
        VideoWritten(address);
        return;
    }
    WriteRegister(address, value, 0xFFFF);
}

void Machine::Write8(uint32_t address, uint8_t value) {
    if (m_gxtype4) {
        if (address & 1) {
            WriteGxType4(address & ~1u, value, 0x00FF);
        } else {
            WriteGxType4(address, static_cast<uint16_t>(value << 8), 0xFF00);
        }
        return;
    }
    if (m_rungun) {
        // The K054321 is on the upper half of the 16-bit bus (MAME's umask16(0xff00)): a byte write to either
        // half of one of its words reaches the chip's 8-bit handler in the upper byte.
        if (address >= 0x580000 && address < 0x580020) {
            WriteRungun(address & ~1u, static_cast<uint16_t>(value << 8), 0xFF00);
            return;
        }
        if (address & 1) {
            WriteRungun(address & ~1u, value, 0x00FF);
        } else {
            WriteRungun(address, static_cast<uint16_t>(value << 8), 0xFF00);
        }
        return;
    }
    if (address >= 0xFF0000) {
        ram[address & 0xFFFF] = value;
        return;
    }
    if (address >= 0x900000 && address < 0x930000) {
        videoRam[address - 0x900000] = value;
        VideoWritten(address);
        return;
    }
    if (address & 1) {
        WriteRegister(address & ~1u, value, 0x00FF);
    } else {
        WriteRegister(address, static_cast<uint16_t>(value << 8), 0xFF00);
    }
}

// The inputs are wired so that a line reads 0 while pressed
uint16_t Machine::Input(int port) const {
    const uint16_t p1 = players[0], p2 = players[1], p3 = players[2], p4 = players[3];
    uint16_t pressed = 0;
    switch (port) {
    case 0: // sticks and punches
        pressed = static_cast<uint16_t>((p1 & 0x7F) | ((p2 & 0x7F) << 8));
        break;
    case 1:
        // A six-button game's kicks (player 2's hard kick is on the next port); a game of three or four players has
        // players 3 and 4 here (stick and three buttons each), the same lines
        pressed = static_cast<uint16_t>(((p1 >> 7) & 7) | (((p2 >> 7) & 3) << 4) | (p3 & 0x7F) | ((p4 & 0x7F) << 8));
        break;
    default:
        pressed = static_cast<uint16_t>((testSwitch ? 0x0002 : 0) | (serviceButton ? 0x0004 : 0) | ((p1 & kStart) ? 0x0100 : 0) |
                                        ((p2 & kStart) ? 0x0200 : 0) | ((p3 & kStart) ? 0x0400 : 0) | ((p4 & kStart) ? 0x0800 : 0) |
                                        ((p1 & kCoin) ? 0x1000 : 0) | ((p2 & kCoin) ? 0x2000 : 0) | ((p3 & kCoin) ? 0x4000 : 0) |
                                        ((p4 & kCoin) ? 0x8000 : 0) | ((p2 & kKick3) ? 0x4000 : 0));
        return static_cast<uint16_t>((~pressed & 0xFFFE) | (eeprom.DataOut() ? 1 : 0));
    }
    return static_cast<uint16_t>(~pressed);
}

uint16_t Machine::ReadRegister(uint32_t address) {
    if (m_gxtype4) {
        return ReadGxType4(address);
    }
    if (m_cps1) {
        return ReadCps1(address);
    }
    if (address >= 0x400000 && address < 0x40000C) {
        return objectRegs[(address - 0x400000) / 2];
    }
    if (address >= 0x618000 && address < 0x61A000) {
        return static_cast<uint16_t>(0xFF00 | soundRam[(address - 0x618000) / 2]);
    }
    if (address >= 0x660000 && address < 0x664000) {
        return Word(&extraRam[address - 0x660000]);
    }
    if (address >= 0x708000 && address < 0x710000) {
        return Word(&objectRam[(m_objectBank ^ 1) * 0x2000 + (address & 0x1FFE)]);
    }
    if ((address & ~0x4000u) >= 0x800140 && (address & ~0x4000u) < 0x800180) {
        // The CPS-B chip: a 16 x 16 multiplier, and the raster counters
        const unsigned index = (address & 0x3E) / 2;
        switch (index) {
        case 0x04 / 2: return static_cast<uint16_t>(cpsB[0] * cpsB[1]);
        case 0x06 / 2: return static_cast<uint16_t>((static_cast<uint32_t>(cpsB[0]) * cpsB[1]) >> 16);
        case 0x0E / 2:
            // (how far along the line, counted from the third counter in steps of two pixels)
            return static_cast<uint16_t>((((m_rasterCounter[2] - LineCycles() / 4) << 1) & 0x1FE) | (cpsB[0x0E / 2] & 1));
        case 0x10 / 2: return m_rasterCounter[0] & 0x1FF;
        case 0x12 / 2: return m_rasterCounter[1] & 0x1FF;
        default: return 0xFFFF;
        }
    }
    switch (address) {
    case 0x804000: return Input(0);
    case 0x804010: return Input(1);
    case 0x804020: return Input(2);
    case 0x804030: return 0xE021; // the volume setting (full); no extra memory or network board
    case 0x8040B0:
    case 0x8040B2: return 0xFFFF; // (switches only development boards have)
    default: break;
    }
    Unmapped("read", address, cpu.pc);
    return 0xFFFF;
}

void Machine::WriteRegister(uint32_t address, uint16_t value, uint16_t mask) {
    if (m_gxtype4) {
        WriteGxType4(address, value, mask);
        return;
    }
    if (m_cps1) {
        WriteCps1(address, value, mask);
        return;
    }
    auto combine = [&](uint16_t &reg) {
        reg = static_cast<uint16_t>((reg & ~mask) | (value & mask));
        return reg;
    };
    auto combineBytes = [&](uint8_t *p) {
        if (mask & 0xFF00) {
            p[0] = static_cast<uint8_t>(value >> 8);
        }
        if (mask & 0x00FF) {
            p[1] = static_cast<uint8_t>(value);
        }
    };
    if (address >= 0x400000 && address < 0x40000C) {
        combine(objectRegs[(address - 0x400000) / 2]);
        return;
    }
    if (address >= 0x618000 && address < 0x61A000) {
        if (mask & 0x00FF) {
            const uint32_t at = (address - 0x618000) / 2;
            soundRam[at] = static_cast<uint8_t>(value);
            if (extraSound && at >= 0x010) { // (the game's settings and its greeting: the other side's too; not requests)
                extraSound->Shared(at, static_cast<uint8_t>(value));
            }
            if (at == 0x00F && soundRam[0x00F] != 0xFF) { // (a request is there: soundtrack.h)
                soundtrack.Request(soundRam, frame);
            }
        }
        return;
    }
    if (address >= 0x660000 && address < 0x664000) {
        combineBytes(&extraRam[address - 0x660000]);
        return;
    }
    if (address >= 0x700000 && address < 0x702000) {
        combineBytes(&objectRam[m_objectBank * 0x2000 + (address & 0x1FFE)]);
        ObjectWritten(m_objectBank, address);
        return;
    }
    if (address >= 0x708000 && address < 0x710000) {
        combineBytes(&objectRam[(m_objectBank ^ 1) * 0x2000 + (address & 0x1FFE)]);
        ObjectWritten(m_objectBank ^ 1, address);
        return;
    }
    const uint32_t chip = address & ~0x4000u; // (the video chips answer at 8001xx as well as 8041xx)
    if (chip >= 0x800100 && chip < 0x800140) {
        const unsigned index = (address & 0x3E) / 2;
        combine(cpsA[index]);
        if (index == 0x0A / 2) {
            video.CopyPalette(); // (writing the palette's address makes the chip take the palette)
            if (nativeVideo.checking) {
                nativeVideo.frame = frame;
                nativeVideo.BoardPalette(video.DecodePalette());
            }
            m_palettePending = boardTiming; // (... by DMA, at the next line: LineDma)
        }
        return;
    }
    if (chip >= 0x800140 && chip < 0x800180) {
        const unsigned index = (address & 0x3E) / 2;
        const uint16_t now = combine(cpsB[index]);
        if (index == 0x0E / 2) {
            m_rasterReload[2] = (now >> 1) & 0xFF;
        } else if (index == 0x10 / 2 || index == 0x12 / 2) {
            const int n = index & 1;
            m_rasterReload[n] = now & 0x1FF;
            if (now & 0x8000) {
                m_rasterCounter[n] = m_rasterReload[n];
            }
        }
        return;
    }
    switch (address) {
    case 0x804040:
        if (mask & 0xFF00) {
            eeprom.SetLines(value & 0x4000, value & 0x2000, value & 0x1000);
        }
        if (mask & 0x00FF) {
            // Bit 3 lets the Z80 run; the rest are coin counters and lock-outs
            const bool run = value & 0x0008;
            if (run && !m_soundRunning) {
                soundCpu.Reset();
                if (soundDriver && soundSide != SoundSide::Z80) {
                    soundDriver->shadow = soundSide == SoundSide::Check;
                    soundDriver->Reset();
                }
            }
            m_soundRunning = run;
            if (extraSound) {
                extraSound->SetRunning(run);
            }
        }
        return;
    case 0x8040A0: return; // (written once at start-up)
    case 0x8040E0:
        if (mask & 0x00FF) {
            m_objectBank = value & 1;
        }
        return;
    case 0x664000: return;
    default: break;
    }
    Unmapped("write", address, cpu.pc);
}

// --- Konami's Run&Gun board (board = cps1-rungun; MAME's rungun.cpp has the map) ---

// 0x000000-0x2FFFFF: the program and its data. 0x300000-0x3007FF: the palette, two banks of 0x400 words (the video
// mux's). 0x380000-0x39FFFF: work RAM. 0x400000-0x43FFFF: the '936's ROM readback. 0x480000-0x48001F: the system's
// registers (inputs, DIP, EEPROM, coin counters, sprite bank, IRQ5 enable). 0x4C0000-0x4C001F: the K053252's (scanline
// and vblank polling). 0x540000: a write raises the Z80's interrupt 0. 0x580000-0x58001F: the K054321's. 0x5C0000-
// 0x5C001F: the K055673's ROM readback and registers. 0x600000-0x601FFF: object RAM, two banks. 0x640000-0x640007: the
// K053246's. 0x680000-0x68001F: the K053936's. 0x6C0000-0x6CFFFF: the PSAC2's RAM. 0x700000-0x7007FF: the PSAC's line
// control. 0x740000-0x741FFF: the text plane's RAM. 0x7C0000: the watchdog.
uint16_t Machine::ReadRungun(uint32_t address) {
    if (address < m_roms.program.size()) {
        return Word(&m_roms.program[address]);
    }
    if (address >= 0x300000 && address < 0x300800) {
        return Word(&m_rg.palette[(address - 0x300000) + m_rg.videoMuxBank * 0x800]);
    }
    if (address >= 0x380000 && address < 0x3A0000) {
        return Word(&m_rg.ram[address - 0x380000]);
    }
    if (address >= 0x400000 && address < 0x440000) {
        // (the '936's ROM readback window, a byte a read: the game's ROM test reads it back; the high byte of the
        // word is open bus)
        const uint32_t at = m_rg.rozRomBase * 0x20000 + (address - 0x400000);
        return static_cast<uint16_t>(at < m_rg.rozGfx.size() ? (m_rg.rozGfx[at] | 0xFF00) : 0xFFFF);
    }
    if (address >= 0x480000 && address < 0x480020) {
        const unsigned index = (address - 0x480000) / 2;
        switch (index) {
        case 0x00 / 2: {
            // players 1 (low) and 3 (high): KONAMI8_B123_START, all lines 0 while pressed (MAME's konamipt.h):
            // bit 0 left, 1 right, 2 up, 3 down, 4 button 1, 5 button 2, 6 button 3, 7 START.
            uint16_t p1 = 0, p3 = 0;
            if (players[0] & kLeft) p1 |= 0x01;
            if (players[0] & kRight) p1 |= 0x02;
            if (players[0] & kUp) p1 |= 0x04;
            if (players[0] & kDown) p1 |= 0x08;
            if (players[0] & kPunch1) p1 |= 0x10;
            if (players[0] & kPunch2) p1 |= 0x20;
            if (players[0] & kPunch3) p1 |= 0x40;
            if (players[0] & kStart) p1 |= 0x80;
            if (players[2] & kLeft) p3 |= 0x01;
            if (players[2] & kRight) p3 |= 0x02;
            if (players[2] & kUp) p3 |= 0x04;
            if (players[2] & kDown) p3 |= 0x08;
            if (players[2] & kPunch1) p3 |= 0x10;
            if (players[2] & kPunch2) p3 |= 0x20;
            if (players[2] & kPunch3) p3 |= 0x40;
            if (players[2] & kStart) p3 |= 0x80;
            return static_cast<uint16_t>(~p1 | (~p3 << 8));
        }
        case 0x02 / 2: {
            // players 2 (low) and 4 (high): the same KONAMI8_B123_START lines as port 0
            uint16_t p2 = 0, p4 = 0;
            if (players[1] & kLeft) p2 |= 0x01;
            if (players[1] & kRight) p2 |= 0x02;
            if (players[1] & kUp) p2 |= 0x04;
            if (players[1] & kDown) p2 |= 0x08;
            if (players[1] & kPunch1) p2 |= 0x10;
            if (players[1] & kPunch2) p2 |= 0x20;
            if (players[1] & kPunch3) p2 |= 0x40;
            if (players[1] & kStart) p2 |= 0x80;
            if (players[3] & kLeft) p4 |= 0x01;
            if (players[3] & kRight) p4 |= 0x02;
            if (players[3] & kUp) p4 |= 0x04;
            if (players[3] & kDown) p4 |= 0x08;
            if (players[3] & kPunch1) p4 |= 0x10;
            if (players[3] & kPunch2) p4 |= 0x20;
            if (players[3] & kPunch3) p4 |= 0x40;
            if (players[3] & kStart) p4 |= 0x80;
            return static_cast<uint16_t>(~p2 | (~p4 << 8));
        }
        case 0x04 / 2: {
            // the system's switches: coins 1 and 2 and the service button (all 0 while pressed), the field bit
            const uint16_t pressed = static_cast<uint16_t>((players[0] & kCoin ? 0x01 : 0) |
                                                            (players[1] & kCoin ? 0x02 : 0) |
                                                            (serviceButton ? 0x04 : 0));
            const uint16_t field = m_rg.singleScreen ? 1 : (~frame & 1);
            return static_cast<uint16_t>((~pressed & 0xFF) | (field << 9));
        }
        case 0x06 / 2: {
            // the DIP switches, with the settings memory's data out and ready on its two low bits (the DSW port's
            // first two lines are the EEPROM's)
            const uint8_t doBit = eeprom.DataOut() ? 1 : 0;
            const uint8_t readyBit = eeprom.Ready() ? 1 : 0;
            const uint8_t dsw = static_cast<uint8_t>((dip[0] & 0xFC) | doBit | (readyBit << 1));
            static const bool eepDbg = getenv("CPS2RECOMP_EEPROM_DEBUG") != nullptr;
            if (eepDbg && cpu.pc >= 0x25540 && cpu.pc <= 0x255A0) {

            }
            if (static const bool eepTrace = getenv("CPS2RECOMP_RG_EEPROM_TRACE") != nullptr; eepTrace) {
                if (eeprom.Active()) {
                    fprintf(stderr, "RG_EEPROM pc=%06X ev=SYS_READ addr=480006 port=%04X do=%u ready=%u frame=%llu\n",
                            static_cast<unsigned>(cpu.pc),
                            static_cast<unsigned>((m_rg.sysReg[0x06 / 2] & 0xFF00) | dsw),
                            static_cast<unsigned>(doBit),
                            static_cast<unsigned>(readyBit),
                            static_cast<unsigned long long>(frame));
                }
            }
            return static_cast<uint16_t>((m_rg.sysReg[0x06 / 2] & 0xFF00) | dsw);
        }
        default: return m_rg.sysReg[index];
        }
    }
    if (address >= 0x4C0000 && address < 0x4C0020) {
        const unsigned index = (address - 0x4C0000) / 2;
        // K053252 (MAME): read 0x0E/0x0F return VCT (vertical count), others return stored reg.
        if (index == 0x0E / 2) return static_cast<uint16_t>((m_line >> 8) & 1);
        if (index == 0x0F / 2) return static_cast<uint16_t>(m_line & 0xFF);
        return m_rg.ccu[index];
    }
    if (address >= 0x580000 && address < 0x580020) {
        return m_rg.k054321[(address - 0x580000) / 2];
    }
    if (address >= 0x5C0000 && address < 0x5C0010) {
        return 0; // (the K055673's ROM readback window, its sprites' ROM: not modelled)
    }
    if (address >= 0x5C0010 && address < 0x5C0020) {
        return m_rg.spriteCtrl[(address - 0x5C0000) / 2];
    }
    if (address >= 0x600000 && address < 0x602000) {
        const unsigned bank = (m_rg.sysReg[0x08 / 2] >> 7) & 1;
        return Word(&m_rg.spriteRam[(address - 0x600000) + bank * 0x2000]);
    }
    if (address >= 0x6C0000 && address < 0x6D0000) {
        return Word(&m_rg.psacRam[(address - 0x6C0000) + m_rg.videoMuxBank * 0x100000]);
    }
    if (address >= 0x700000 && address < 0x700800) {
        return Word(&m_rg.lineRam[address - 0x700000]);
    }
    if (address >= 0x740000 && address < 0x742000) {
        return Word(&m_rg.ttlRam[(address - 0x740000) + m_rg.videoMuxBank * 0x2000]);
    }
    Unmapped("read", address, cpu.pc);
    return 0xFFFF;
}

void Machine::WriteRungun(uint32_t address, uint16_t value, uint16_t mask) {
    auto combine = [&](uint16_t &reg) {
        reg = static_cast<uint16_t>((reg & ~mask) | (value & mask));
    };
    if (address >= 0x300000 && address < 0x300800) {
        // (the palette, kept big-endian like every other word here: the read side uses Word(), so the write must
        // store the same way, or the game's data-bus test reads back swapped words and never lets the boot finish)
        uint8_t *p = &m_rg.palette[(address - 0x300000) + m_rg.videoMuxBank * 0x800];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        if (m_rg.videoMuxBank == 0) {
            // MAME routes palette_w's pen colour to the palette device the screen uses only when the mux bank is
            // 0; bank 1's writes go to the other (dual screen only) device, which the single screen never shows.
            SetWord(&m_rg.displayPalette[address - 0x300000], Word(p));
        }
        return;
    }
    if (address >= 0x380000 && address < 0x3A0000) {
        uint8_t *const p = &m_rg.ram[address - 0x380000];
        const uint16_t prev = Word(p);
        uint16_t next = static_cast<uint16_t>((prev & ~mask) | (value & mask));
        // The game loads these two EEPROM lookup results in one boot routine. Replace only those init writes;
        // later timer updates and service-menu EEPROM operations keep their native behavior.
        if (m_rungun && cpu.pc == 0x001534) {
            if (address == 0x3809B2 && rungunPlayTimeOverride >= 0 && rungunPlayTimeOverride <= 11) {
                static constexpr uint16_t playTimeWords[12] = {0x0008,0x0009,0x000A,0x000B,0x000C,0x000D,
                    0x000E,0x000F,0x0010,0x0012,0x0015,0x0018};
                next = playTimeWords[rungunPlayTimeOverride];
            } else if (address == 0x3809B4 && (mask & 0xFF00) && rungunDifficultyOverride >= 0 && rungunDifficultyOverride <= 7) {
                next = static_cast<uint16_t>((next & 0x00FF) | ((rungunDifficultyOverride + 1) << 8));
            }
        }
        if (static const bool trace = getenv("CPS2RECOMP_RG_TRACE") != nullptr; trace) {
            if ((address >= 0x380000 && address < 0x380090) || (address >= 0x3809B0 && address < 0x3809C0)) {
                fprintf(stderr, "RG_TRACE pc=%06X addr=%06X prev=%04X val=%04X mask=%04X next=%04X\n",
                        static_cast<unsigned>(cpu.pc), address, prev, value, mask, next);
            }
        }
        SetWord(p, next);
        return;
    }
    if (address >= 0x400000 && address < 0x440000) {
        return; // (the '936's ROM readback window: read only)
    }
    if (address >= 0x480000 && address < 0x480020) {
        const unsigned index = (address - 0x480000) / 2;
        // (MAME's sprite DMA is on the vblank edge, in RungunVBlank(); sysreg bit 5 was an early guess at a
        // trigger and is not part of the board's documented register map)
        const uint16_t oldSys = m_rg.sysReg[index];
        combine(m_rg.sysReg[index]);
        if (index == 0x08 / 2) {
            // bit0: eeprom_di_write, bit1: eeprom_cs_write, bit2: eeprom_clk_write, bit3-4: coin counters,
            // bit7: sprite bank, bit10: IRQ5 enable, bit12: one monitor, bit14: sprite priority
            if (mask & 0x00FF) {
                g_eepromPc = static_cast<uint32_t>(cpu.pc);
                if (static const bool eepTrace = getenv("CPS2RECOMP_RG_EEPROM_TRACE") != nullptr; eepTrace) {
                    const uint16_t oldLow = static_cast<uint16_t>(oldSys & 0x00FF);
                    const uint16_t newLow = static_cast<uint16_t>(value & 0x00FF);
                    const bool oldCS = (oldLow & 2) != 0, newCS = (newLow & 2) != 0;
                    const bool oldCLK = (oldLow & 4) != 0, newCLK = (newLow & 4) != 0;
                    fprintf(stderr, "RG_EEPROM pc=%06X ev=SYS_WRITE addr=480008 old=%04X new=%04X mask=%04X di=%u cs=%u clk=%u cs_edge=%c clk_edge=%c frame=%llu\n",
                            static_cast<unsigned>(cpu.pc),
                            static_cast<unsigned>(oldSys),
                            static_cast<unsigned>(m_rg.sysReg[index]),
                            static_cast<unsigned>(mask),
                            static_cast<unsigned>(newLow & 1),
                            static_cast<unsigned>(newCS ? 1 : 0),
                            static_cast<unsigned>(newCLK ? 1 : 0),
                            (oldCS == newCS) ? '-' : (newCS ? 'R' : 'F'),
                            (oldCLK == newCLK) ? '-' : (newCLK ? 'R' : 'F'),
                            static_cast<unsigned long long>(frame));
                }
                eeprom.SetLines(value & 2, value & 4, value & 1);
                m_rg.videoMuxBank = (value & 0x80) ? 0 : 1;
            }
            if (mask & 0xFF00) {
                m_rg.irq5Enable = (value & 0x0400) != 0;
                m_rg.singleScreen = (value & 0x1000) != 0;
                if (!m_rg.irq5Enable) {
                    cpu.SetInterruptLevel(0);
                }
            }
        } else if (index == 0x0C / 2) {
            // bit0: field select, bit1: field mode, bit2: OBJCHA, bit3: mute, bits 7-4: the '936 ROM readback's base
            m_rg.rozRomBase = static_cast<uint8_t>((value & 0xF0) >> 4);
        }
        return;
    }
    if (address >= 0x4C0000 && address < 0x4C0020) {
        combine(m_rg.ccu[(address - 0x4C0000) / 2]);
        return;
    }
    if (address >= 0x540000 && address < 0x540002) {
        m_rg.soundIrq = value;
        if (mask & 0xFF00) { // (only a write to the high byte asks for the interrupt)
            // MAME uses HOLD_LINE here: the line is cleared when the Z80 takes it, not left level-high forever.
            soundCpu.RaiseInterrupt();
        }
        return;
    }
    if (address >= 0x580000 && address < 0x580020) {
        // The chip's map is word-spaced, with the data in the upper byte (MAME's main_map and umask16(0xff00)).
        // Offset 0 is the channel enable, 2 resets the volume, 3 increments it, 6/7 are the two sound CPU latches,
        // 8 is a busy bit (always clear) and 10 is the latch the sound CPU writes back.
        const unsigned index = (address - 0x580000) / 2;
        const uint8_t data = static_cast<uint8_t>(value >> 8);
        if (mask & 0xFF00) {
            switch (index) {
            case 0:
                m_rg.k054321Active = data;
                m_rg.k054321[index] = static_cast<uint16_t>(data << 8);
                break;
            case 2:
                m_rg.k054321Volume = 0;
                m_rg.k054321[index] = 0;
                break;
            case 3:
                if (data && m_rg.k054321Volume < 64) {
                    ++m_rg.k054321Volume;
                }
                m_rg.k054321[index] = static_cast<uint16_t>(data << 8);
                break;
            case 6:
            case 7:
                if (getenv("CPS2RECOMP_CMDTRACE")) {
                    fprintf(stderr, "CMD frame=%u idx=%u data=%02X\n", frame, index, data);
                }
                m_rg.k054321[index] = static_cast<uint16_t>(data << 8);
                break;
            default: break; // (1, 4, 5, 8, 9 and 10 are not written by the main CPU's map)
            }
        }
        return;
    }
    if (address >= 0x5C0000 && address < 0x5C0010) {
        return; // (the K055673's ROM readback window: read only)
    }
    if (address >= 0x5C0010 && address < 0x5C0020) {
        // MAME's k055673_reg_word_w() only stores the register. The old "busy table" stub here wrote into work
        // RAM at 0x380100+, destroying the game's queue; remove it (the registers are write-only anyway).
        combine(m_rg.spriteCtrl[(address - 0x5C0000) / 2]);
        return;
    }
    if (address >= 0x600000 && address < 0x602000) {
        const unsigned bank = (m_rg.sysReg[0x08 / 2] >> 7) & 1;
        const unsigned off = (address - 0x600000) + bank * 0x2000;
        uint16_t prev = Word(&m_rg.spriteRam[off]);
        uint16_t v = prev;
        if (mask & 0xFF00) v = (v & 0x00FF) | (value & 0xFF00);
        if (mask & 0x00FF) v = (v & 0xFF00) | (value & 0x00FF);
        if (static const bool trace = getenv("CPS2RECOMP_RG_TRACE") != nullptr; trace) {
            if (address == 0x60112E) {
                fprintf(stderr, "RG_TRACE pc=%06X addr=%06X prev=%04X val=%04X mask=%04X next=%04X bank=%u\n",
                        static_cast<unsigned>(cpu.pc), address, prev, value, mask, v, bank);
            }
        }
        SetWord(&m_rg.spriteRam[off], v);
        return;
    }
    if (address >= 0x640000 && address < 0x640008) {
        combine(m_rg.spriteCtrl[(address - 0x640000) / 2]);
        return;
    }
    if (address >= 0x680000 && address < 0x680020) {
        combine(m_rg.rozCtrl[(address - 0x680000) / 2]);
        return;
    }
    if (address >= 0x6C0000 && address < 0x6D0000) {
        const unsigned off = (address - 0x6C0000) + m_rg.videoMuxBank * 0x100000;
        uint16_t v = Word(&m_rg.psacRam[off]);
        if (mask & 0xFF00) v = (v & 0x00FF) | (value & 0xFF00);
        if (mask & 0x00FF) v = (v & 0xFF00) | (value & 0x00FF);
        SetWord(&m_rg.psacRam[off], v);
        return;
    }
    if (address >= 0x700000 && address < 0x700800) {
        const unsigned off = address - 0x700000;
        uint16_t v = Word(&m_rg.lineRam[off]);
        if (mask & 0xFF00) v = (v & 0x00FF) | (value & 0xFF00);
        if (mask & 0x00FF) v = (v & 0xFF00) | (value & 0x00FF);
        SetWord(&m_rg.lineRam[off], v);
        return;
    }
    if (address >= 0x740000 && address < 0x742000) {
        const unsigned off = (address - 0x740000) + m_rg.videoMuxBank * 0x2000;
        uint16_t v = Word(&m_rg.ttlRam[off]);
        if (mask & 0xFF00) v = (v & 0x00FF) | (value & 0xFF00);
        if (mask & 0x00FF) v = (v & 0xFF00) | (value & 0x00FF);
        SetWord(&m_rg.ttlRam[off], v);
        return;
    }
    if (address >= 0x7C0000 && address < 0x7C0002) {
        return; // the watchdog
    }
    Unmapped("write", address, cpu.pc);
}

// --- a CPS-1 with QSound (MAME's cps1.cpp has the map, jtcps1_main.v the inputs' wiring) ---

// 800000: players 1 (low byte) and 2 (high): the stick and three buttons each. 800018: the system's switches in the
// high byte (coins 1 and 2, the service button, Start 1 and 2, the test switch). F1C000, F1C002: players 3 and 4,
// with their coin and Start (in both bytes). F1C006: the settings memory's data out. All 0 while pressed.
uint16_t Machine::ReadCps1(uint32_t address) {
    const uint16_t p1 = players[0], p2 = players[1];
    auto stick = [](uint16_t p) { return static_cast<uint16_t>(p & 0x7F); };
    if (address >= 0x800000 && address < 0x800008) {
        return static_cast<uint16_t>(~(stick(p1) | (stick(p2) << 8)));
    }
    if (address == 0x800018) {
        const unsigned pressed = ((p1 & kCoin) ? 0x01 : 0) | ((p2 & kCoin) ? 0x02 : 0) | (serviceButton ? 0x04 : 0) | ((p1 & kStart) ? 0x10 : 0) |
                                 ((p2 & kStart) ? 0x20 : 0) | (testSwitch ? 0x40 : 0);
        return static_cast<uint16_t>(((~pressed & 0xFF) << 8) | 0xFF);
    }
    if (address >= 0x80001A && address < 0x800020) {
        // The DIP switches, banks A, B and C in the high byte (game.cfg's dip; without it, all off: a CPS-1 with QSound
        // keeps its settings in the settings memory)
        const int bank = static_cast<int>(address - 0x80001A) / 2;
        // (CPS2RECOMP_DIP_LOG: each bank's value as the game reads it, when it changes; =all: the first read of each
        // frame too, to see when the game looks)
        static const char *const log = getenv("CPS2RECOMP_DIP_LOG");
        static int logged[3] = {-1, -1, -1};
        static uint64_t loggedFrame[3] = {~0ull, ~0ull, ~0ull};
        if (log && (logged[bank] != dip[bank] || (!strcmp(log, "all") && loggedFrame[bank] != frame))) {
            logged[bank] = dip[bank];
            loggedFrame[bank] = frame;
            fprintf(stderr, "dip %c read %02X (frame %llu)\n", 'A' + bank, dip[bank], static_cast<unsigned long long>(frame));
        }
        return static_cast<uint16_t>((dip[bank] << 8) | 0xFF);
    }
    if (address == 0xF1C000 || address == 0xF1C002) {
        const uint16_t p = players[address == 0xF1C000 ? 2 : 3];
        const unsigned pressed = (p & 0x3F) | ((p & kCoin) ? 0x40 : 0) | ((p & kStart) ? 0x80 : 0);
        const uint16_t byte = static_cast<uint16_t>(~pressed & 0xFF);
        return static_cast<uint16_t>((byte << 8) | byte);
    }
    if (address == 0xF1C006) {
        return static_cast<uint16_t>(0xFFFE | (eeprom.DataOut() ? 1 : 0));
    }
    if (address >= 0xF18000 && address < 0xF1A000) {
        return static_cast<uint16_t>(0xFF00 | soundRam[(address - 0xF18000) / 2]);
    }
    if (address >= 0xF1E000 && address < 0xF20000) {
        return static_cast<uint16_t>(0xFF00 | soundRam2[(address - 0xF1E000) / 2]);
    }
    if (address >= 0xF00000 && address < 0xF10000) {
        const size_t at = (address - 0xF00000) / 2;
        return static_cast<uint16_t>(0xFF00 | (at < m_roms.soundProgram.size() ? m_roms.soundProgram[at] : 0xFF));
    }
    if (address == 0x800176 && !m_roms.board.qsound) {
        // The classic CPS-1's kicks (Street Fighter II's three more buttons): player 1's in bits 0-2, player 2's in
        // bits 4-6, light to hard, pressed as 0
        auto kicks = [](uint16_t p) { return static_cast<unsigned>((p >> 7) & 7); };
        return static_cast<uint16_t>(~(kicks(p1) | (kicks(p2) << 4)));
    }
    if (address >= 0x800140 && address < 0x800180) {
        // The classic CPS-1's CPS-B-21 multiplies the words written at its factor registers, which the game's chip
        // says where it has them (Street Fighter II looks its jump tables up with it, Three Wonders checks it as its
        // games start): the product's low word, then its high one
        const unsigned offset = address & 0x3E;
        if (!m_roms.board.qsound && (offset == m_roms.board.multResult[0] || offset == m_roms.board.multResult[1])) {
            const uint32_t product = static_cast<uint32_t>(cpsB[m_roms.board.multFactor[0] / 2]) * cpsB[m_roms.board.multFactor[1] / 2];
            return static_cast<uint16_t>(offset == m_roms.board.multResult[0] ? product : product >> 16);
        }
        // (a chip with an ID gives it at its register, which some games check as they start: romset.h's Board)
        if (m_roms.board.idRegister && offset == m_roms.board.idRegister) {
            return m_roms.board.idValue;
        }
        return 0xFFFF;
    }
    Unmapped("read", address, cpu.pc);
    return 0xFFFF;
}

// --- GX505 Type 4 (Run and Gun 2) bus handlers ---

uint16_t Machine::ReadGxType4(uint32_t address) {
    address &= 0xFFFFFF;
    // Main program ROM (0x000000-0x7FFFFF)
    if (address < m_roms.program.size()) {
        return Word(&m_roms.program[address]);
    }
    // Work RAM (0xC00000-0xC1FFFF)
    if (address >= 0xC00000 && address < 0xC20000) {
        return Word(&m_gx4.workRam[address - 0xC00000]);
    }
    // Sprite RAM (0xD20000-0xD23FFF)
    if (address >= 0xD20000 && address < 0xD24000) {
        return Word(&m_gx4.spriteRam[address - 0xD20000]);
    }
    // Tilemap RAM window (0xDA0000-0xDA3FFF, the K056832's banked page; both halves alias, as in MAME)
    if (address >= 0xDA0000 && address < 0xDA4000) {
        const unsigned word = m_gx4.k056832Page * 0x1000 + ((address & 0x1FFF) / 2);
        return Word(&m_gx4.tilemapRam[word * 2]);
    }
    // PSAC2 tilemap RAM (0xF00000-0xF07FFF); MAME gx_type4_map: .ram().w(konamigx_t4_psacmap_w).share("psacram")
    if (address >= 0xF00000 && address < 0xF08000) {
        return Word(&m_gx4.psacRam[((m_gx4.psacBank & 0x10) ? 0x8000 : 0) + (address - 0xF00000)]);
    }
    // Line RAM (0xE60000-0xE60FFF, 4 KB)
    if (address >= 0xE60000 && address < 0xE61000) {
        return Word(&m_gx4.lineRam[address - 0xE60000]);
    }
    // Plain RAM at 0xD90000 (the Type 2 palette range is plain RAM on Type 4)
    if (address >= 0xD90000 && address < 0xD98000) {
        return Word(&m_gx4.d900Ram[address - 0xD90000]);
    }
    // K056832 registers (0xD40000-0xD4003F)
    if (address >= 0xD40000 && address < 0xD40040) {
        return m_gx4.k056832Regs[(address - 0xD40000) / 2];
    }
    // K056832 tile banks (0xD44000-0xD4401F)
    if (address >= 0xD44000 && address < 0xD44020) {
        return m_gx4.k056832Banks[(address - 0xD44000) / 2];
    }
    // Sprite registers K053246/K055673 (0xD48000-0xD4801F, 0xD4A000-0xD4A01F)
    if (address >= 0xD48000 && address < 0xD48020) {
        return m_gx4.spriteCtrl[(address - 0xD48000) / 2];
    }
    if (address >= 0xD4A000 && address < 0xD4A020) {
        // Diagnostico temporal (CPS2RECOMP_GX4_SPRDBG): MAME mapea 0xD4A000-0F a k055673_rom_word_r
        // (readback de ROM de sprites), no a registros. Contamos lecturas reales de esa ventana.
        if (Gx4Hot().sprDbg && address < 0xD4A010) {
            static unsigned long long romWinReads = 0;
            if (++romWinReads <= 20 || (romWinReads & (romWinReads - 1)) == 0)
                fprintf(stderr, "GX4 D4A000 romwin read @%06X pc=%06X n=%llu\n", address, cpu.pc,
                        static_cast<unsigned long long>(romWinReads));
        }
        return m_gx4.spriteRegs[(address - 0xD4A000) / 2];
    }
    // CCU K053252 (0xD4C000-0xD4C01F, 0xD4E000-0xD4E01F)
    if (address >= 0xD4C000 && address < 0xD4C020) {
        const unsigned index = (address - 0xD4C000) / 2;
        // 0x0E/0x0F are the vertical count (VCT), as in MAME's k053252 (the vc register is not modelled: 0)
        if (index == 0x0E / 2) return static_cast<uint16_t>((m_gx4.scanline >> 8) & 1);
        if (index == 0x0F / 2) return static_cast<uint16_t>(m_gx4.scanline & 0xFF);
        return m_gx4.ccu[index];
    }
    if (address >= 0xD4E000 && address < 0xD4E020) {
        return m_gx4.ccu[0x10 + (address - 0xD4E000) / 2];
    }
    // K055555 mixer (0xD50000-0xD5003F)
    if (address >= 0xD50000 && address < 0xD50100) {
        return m_gx4.mixerRegs[(address - 0xD50000) / 2];
    }
    // K056800 MIRAC main (0xD52000-0xD5201F)
    if (address >= 0xD52000 && address < 0xD52020) {
        return MiracHostRead(address);
    }
    // EEPROM 93C46 (0xD56000 control/IRQ, 0xD5A003 data)
    if (address == 0xD56000) return m_gx4.eepromCtrl;
    if (address == 0xD58000) return 0; // (write-only: the sound and graphics control)
    if (address == 0xD5A000) {
        // DIP switches #1 (0xD5A000) and #2 (0xD5A001): the port's settings (ApplyBoardOptions before every frame),
        // which start as the board's (game.cfg's dip).
        return static_cast<uint16_t>((dip[0] << 8) | dip[1]);
    }
    if (address == 0xD5A002) {
        // High byte (0xD5A002): COIN1..4 (bits 0..3) & SERVICE1..4 (bits 4..7), active-low (MAME SYSTEM_DSW bits 8..15).
        // Low byte (0xD5A003): gx_rdport1_3_r bits 1..7 + EEPROM data out on bit 0.
        const uint8_t coinSvc = static_cast<uint8_t>(
            (players[0] & kCoin ? 0x01 : 0) | (players[1] & kCoin ? 0x02 : 0) |
            (players[2] & kCoin ? 0x04 : 0) | (players[3] & kCoin ? 0x08 : 0) |
            (serviceButton ? 0x10 : 0));
        const uint8_t low = static_cast<uint8_t>((m_gx4.rdport1_3 & 0xFE) | (eeprom.DataOut() ? 1 : 0));
        return static_cast<uint16_t>((static_cast<uint8_t>(~coinSvc) << 8) | low);
    }
    // Inputs (0xD5C000: P1 high / P2 low; 0xD5C002: P3 high / P4 low; 0xD5E000: Service/Test, active-low)
    auto packPlayer = [](uint16_t p) -> uint8_t {
        uint8_t v = 0;
        if (p & kLeft) v |= 0x01;
        if (p & kRight) v |= 0x02;
        if (p & kUp) v |= 0x04;
        if (p & kDown) v |= 0x08;
        if (p & kPunch1) v |= 0x10;
        if (p & kPunch2) v |= 0x20;
        if (p & kPunch3) v |= 0x40;
        if (p & kStart) v |= 0x80;
        return static_cast<uint8_t>(~v);
    };
    if (address == 0xD5C000) {
        const uint16_t w = static_cast<uint16_t>((packPlayer(players[0]) << 8) | packPlayer(players[1]));
        if (Gx4Hot().inputTrace) fprintf(stderr, "GX4 INPUT rd %06X = %04X frame %llu raw %04X %04X %04X %04X\n", address, w, (unsigned long long)frame, players[0], players[1], players[2], players[3]);
        return w;
    }
    if (address == 0xD5C002) {
        const uint16_t w = static_cast<uint16_t>((packPlayer(players[2]) << 8) | packPlayer(players[3]));
        if (Gx4Hot().inputTrace) fprintf(stderr, "GX4 INPUT rd %06X = %04X frame %llu raw %04X %04X %04X %04X\n", address, w, (unsigned long long)frame, players[0], players[1], players[2], players[3]);
        return w;
    }
    if (address == 0xD5E000) {
        const uint16_t w = static_cast<uint16_t>(testSwitch ? (m_gx4.inputs[1] & ~0x0800u) : m_gx4.inputs[1]);
        if (Gx4Hot().inputTrace) fprintf(stderr, "GX4 INPUT rd %06X = %04X frame %llu\n", address, w, (unsigned long long)frame);
        return w;
    }
    // MAME's SERVICE port defines only bits 24-31 (bit 27 = test switch, active-low); the
    // undefined bits read 0. The game word-reads both service words at 0x24E5B6/0x24E5BC
    // (routine 0x24E582) and NOTs them into its per-context input structs, so 0x0000 here.
    if (address == 0xD5E002) return 0x0000;
    // K054338 alpha blender (0xD80000-0xD8003F)
    if (address >= 0xD80000 && address < 0xD80040) {
        return m_gx4.alphaRegs[(address - 0xD80000) / 2];
    }
    // Palette main (0xE80000-0xE87FFF, 32 KB xRGB888 on Type 4)
    if (address >= 0xE80000 && address < 0xE88000) {
        return Word(&m_gx4.paletteMain[address - 0xE80000]);
    }
    // Palette sub (0xEA0000-0xEA7FFF)
    if (address >= 0xEA0000 && address < 0xEA8000) {
        return Word(&m_gx4.paletteSub[address - 0xEA0000]);
    }
    // Frame parity register (0xEC0000-0xEC0003): MAME's type3_sync_r returns FFFFFFFF on one frame
    // and 00000000 on the next (the display demux's frame). The game reads a byte at EC0002 to
    // choose which screen's context block (C10001) it is updating.
    if (address >= 0xEC0000 && address < 0xEC0004) {
        return m_gx4.frameFlag ? 0x0000 : 0xFFFF;
    }
    // PSAC2 K053936 control (0xE00000-0xE0001F, 0xE40000, 0xE60000)
    if (address >= 0xE00000 && address < 0xE00020) {
        return m_gx4.rozCtrl[(address - 0xE00000) / 2];
    }
    if (address == 0xE40000) return m_gx4.psacBank;
    if (address == 0xE60000) return Word(&m_gx4.lineRam[0]); // line control mirror

    Unmapped("read", address, cpu.pc);
    return 0xFFFF;
}

void Machine::WriteGxType4(uint32_t address, uint16_t value, uint16_t mask) {
    address &= 0xFFFFFF;
    auto combine = [&](uint16_t &reg) {
        reg = static_cast<uint16_t>((reg & ~mask) | (value & mask));
    };
    // Work RAM (0xC00000-0xC1FFFF, 0xF00000-0xF07FFF)
    if (address >= 0xC00000 && address < 0xC20000) {
        uint8_t *p = &m_gx4.workRam[address - 0xC00000];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        // Banco de sprites pendiente del contexto A (C0377E/C0377F, rutina 0x203694): habilita el uso
        // de C0377F como banco del listado ya subido (ver GxType4ScreenUpdate).
        if (address >= 0xC0377E && address < 0xC03780) m_gx4.spriteBankPendValid = true;
        // Diagnostic write trace (GX4_TRACE): hardcoded watch list plus an optional env list
        // CPS2RECOMP_GX4_WTRACE=C14041,C18421,... (byte addresses; a word write touching a listed
        // byte counts). Purely observational: it never alters value/mask or execution.
        {
            static const std::vector<uint32_t> extraTrace = [] {
                std::vector<uint32_t> v;
                if (const char *e = getenv("CPS2RECOMP_GX4_WTRACE")) {
                    for (const char *p = e; *p;) {
                        char *end = nullptr;
                        const unsigned long a = strtoul(p, &end, 0);
                        if (end != p) v.push_back(static_cast<uint32_t>(a));
                        p = end && (*end == ',' || *end == ' ') ? end + 1 : end;
                        if (!end || !*end) break;
                    }
                }
                return v;
            }();
            bool extraHit = false;
            for (uint32_t t : extraTrace) {
                if (t >= address && t <= address + 1) { extraHit = true; break; }
            }
            const bool watched = extraHit || ((address >= 0xC12F50 && address < 0xC12FA0) || address == 0xC137A8 || address == 0xC03002 ||
             address == 0xC13002 || address == 0xC1000C || address == 0xC1000E || address == 0xC03144 ||
             address == 0xC10001 || address == 0xC10003 || address == 0xC10000 || address == 0xC10002 ||
             address == 0xC01000 || address == 0xC01002);
            if (Gx4Hot().trace && watched) {
            static std::map<uint32_t, int> dbgCount;
            int &n = dbgCount[address];
            const int limit = extraHit ? 1000000 : ((address == 0xC01000 || address == 0xC01002) ? 200 : 40);
            if (n < limit) {
                fprintf(stderr, "GX4 W %06X = %04X (mask %04X) pc=%06X frame=%llu\n", address, Word(p), mask, cpu.pc,
                        frame);
                n++;
            }
            }
        }
        return;
    }
    // Sprite RAM (0xD20000-0xD23FFF)
    if (address >= 0xD20000 && address < 0xD24000) {
        uint8_t *p = &m_gx4.spriteRam[address - 0xD20000];
        const uint16_t prev = Word(p);
        uint16_t next = prev;
        if (mask & 0xFF00) next = (next & 0x00FF) | (value & 0xFF00);
        if (mask & 0x00FF) next = (next & 0xFF00) | (value & 0x00FF);
        SetWord(p, next);
        if (Gx4Hot().sprDbg && (address & 0xF) == 2 && next == 0x40A0) {
            fprintf(stderr, "SPRDBG code40a0 @%06X half=%s frame=%llu scan=%d pc=%06X\n", address,
                    (address & 0x1000) ? "B" : "A", static_cast<unsigned long long>(frame),
                    m_gx4.scanline, cpu.pc);
        }
        return;
    }
    // Tilemap RAM window (0xDA0000-0xDA3FFF)
    if (address >= 0xDA0000 && address < 0xDA4000) {
        const unsigned word = m_gx4.k056832Page * 0x1000 + ((address & 0x1FFF) / 2);
        uint8_t *p = &m_gx4.tilemapRam[word * 2];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        return;
    }
    // PSAC2 tilemap RAM (0xF00000-0xF07FFF)
    if (address >= 0xF00000 && address < 0xF08000) {
        uint8_t *p = &m_gx4.psacRam[((m_gx4.psacBank & 0x10) ? 0x8000 : 0) + (address - 0xF00000)];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        return;
    }
    // Line RAM (0xE60000-0xE60FFF, 4 KB)
    if (address >= 0xE60000 && address < 0xE61000) {
        uint8_t *p = &m_gx4.lineRam[address - 0xE60000];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        if (Gx4PsacWriteWanted(frame))
            fprintf(stderr, "GX4 PSACWRITE line f=%llu scan=%d a=%06X v=%04X m=%04X pc=%06X\n",
                    static_cast<unsigned long long>(frame), m_gx4.scanline, address, value, mask, cpu.pc);
        return;
    }
    // Plain RAM at 0xD90000 (0x8000 bytes)
    if (address >= 0xD90000 && address < 0xD98000) {
        uint8_t *p = &m_gx4.d900Ram[address - 0xD90000];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        return;
    }
    // K056832 registers (0xD40000-0xD4003F)
    if (address >= 0xD40000 && address < 0xD40040) {
        const unsigned index = (address - 0xD40000) / 2;
        combine(m_gx4.k056832Regs[index]);
        if (getenv("CPS2RECOMP_GX4_TILE_REGTRACE") && frame >= 1720 && frame <= 1760 &&
            index >= 16 && index <= 23) {
            static unsigned traceCount = 0;
            if (traceCount++ < 512)
                fprintf(stderr, "GX4 TILE W %06X idx=%u value=%04X mask=%04X pc=%06X frame=%llu\n",
                        address, index, m_gx4.k056832Regs[index], mask, cpu.pc,
                        static_cast<unsigned long long>(frame));
        }
        if (index == 0 || index == 0x19) UpdateK056832Page();
        return;
    }
    // K056832 tile banks (0xD44000-0xD4401F)
    if (address >= 0xD44000 && address < 0xD44020) {
        combine(m_gx4.k056832Banks[(address - 0xD44000) / 2]);
        return;
    }
    // Sprite registers K053246/K055673 (0xD48000-0xD4801F)
    if (address >= 0xD48000 && address < 0xD48020) {
        combine(m_gx4.spriteCtrl[(address - 0xD48000) / 2]);
        return;
    }
    if (address >= 0xD4A010 && address < 0xD4A020) {
        // OBJSET2 is exposed as ordinary 16-bit registers on the emulated bus.
        // Preserve the byte lane selected by the 68020: the game's startup
        // sequence writes D4A018 low/high and D4A01A low/high separately, and
        // the working build observes 0100/0302 rather than 0101/0303.
        const unsigned index = (address - 0xD4A000) / 2;
        combine(m_gx4.spriteRegs[index]);
        if (Gx4Hot().sprDbg && index >= 12 && index <= 14) {
            fprintf(stderr, "SPRDBG reg[%u] <- %04X mask=%04X frame=%llu scan=%d pc=%06X\n",
                    index, m_gx4.spriteRegs[index], mask,
                    static_cast<unsigned long long>(frame), m_gx4.scanline, cpu.pc);
        }
        return;
    }
    // CCU K053252 (0xD4C000-0xD4C01F, 0xD4E000-0xD4E01F)
    if (address >= 0xD4C000 && address < 0xD4C020) {
        const unsigned index = (address - 0xD4C000) / 2;
        combine(m_gx4.ccu[index]);
        if (index == 0x0E / 2) { // INT1ACK (MAME: a write here acknowledges the vblank interrupt)
            m_gx4.int1Pending = false;
            m_gx4.syncen |= 0x20;
            UpdateMainInterrupts();
        } else if (index == 0x0F / 2) { // INT2ACK
            m_gx4.int2Pending = false;
            m_gx4.syncen |= 0x40;
            if (Gx4Hot().trace && frame >= 2130 && frame <= 2170) {
                fprintf(stderr, "GX4 irq2 ack line=%d frame=%llu pc=%06X\n", m_gx4.scanline, frame, cpu.pc);
            }
            UpdateMainInterrupts();
        }
        return;
    }
    if (address >= 0xD4E000 && address < 0xD4E020) {
        combine(m_gx4.ccu[0x10 + (address - 0xD4E000) / 2]);
        return;
    }
    // K055555 mixer (0xD50000-0xD5003F)
    if (address >= 0xD50000 && address < 0xD50100) {
        if (Gx4Hot().mixerTrace && (value & mask))
            fprintf(stderr, "GX4 K055555 w %06X = %04X/%04X frame %llu pc=%06X\n", address, value, mask, (unsigned long long)frame, cpu.pc);
        combine(m_gx4.mixerRegs[(address - 0xD50000) / 2]);
        return;
    }
    // K056800 MIRAC main (0xD52000-0xD5201F)
    if (address >= 0xD52000 && address < 0xD52020) {
        MiracHostWrite(address, value & mask);
        return;
    }
    // EEPROM 93C46 and the board's interrupt enables (0xD56000-0xD56003, MAME's eeprom_w)
    if (address >= 0xD56000 && address < 0xD56004) {
        // MAME's handler is 32-bit: bits 24-31 (the byte at 0xD56000) are wrport1_0 (EEPROM
        // clock/select/data, coin counters) and bits 16-23 (the byte at 0xD56001) are wrport1_1 (the IRQ
        // enables: bit 4 ESC IRQ, bit 3 its ack, bit 2 OBJ IRQ, bits 1-0 the CCU's INT2/INT1, bit 7 "mask
        // all" which re-asks for each enabled IRQ); bits 8-15/0-7 (0xD56002/3) do nothing. On this 16-bit
        // bus the byte at 0xD56000 is the word's high lane and the one at 0xD56001 its low lane, so the
        // lane (mask) decides, not the (always even) word address; a word write carries both bytes at
        // once. In particular a write to 0xD56001 must not drive the EEPROM lines, which only 0xD56000 does.
        if (address < 0xD56002) {
            if (mask & 0xFF00) {
                m_gx4.wrport1_0 = static_cast<uint8_t>((value & 0xFF00) >> 8);
                // wrport1_0 bit 5 (MAME eeprom_w comment): background color select, 0 = K054338
                // solid BGC, 1 = K055555 gradient/solid at palette pens + (reg0<<9). RnG2 never
                // writes K055555 regs 0/1 nor K054338 BGC (mixer trace), so the two modes reduce
                // to palette pen 0 vs black. Log every bit-5 transition under MIXERTRACE.
                if (Gx4Hot().mixerTrace) {
                    static int lastBgSel = -1;
                    const int bgSel = (m_gx4.wrport1_0 >> 5) & 1;
                    if (bgSel != lastBgSel) {
                        fprintf(stderr, "GX4 wrport1_0=%02X bgSel=%d frame=%llu pc=%06X\n",
                                m_gx4.wrport1_0, bgSel, frame, cpu.pc);
                        lastBgSel = bgSel;
                    }
                }
                eeprom.SetLines((m_gx4.wrport1_0 & 0x02) != 0, (m_gx4.wrport1_0 & 0x04) != 0,
                                (m_gx4.wrport1_0 & 0x01) != 0);
                if (Gx4Hot().trace && (m_gx4.wrport1_0 & 0x02)) {
                    static int dbgN = 0;
                    if (dbgN < 40) {
                        fprintf(stderr, "GX4 D56000 ctrl=%02X sel=%d clk=%d din=%d dout=%d pc=%06X\n", m_gx4.wrport1_0,
                                (m_gx4.wrport1_0 & 2) != 0, (m_gx4.wrport1_0 & 4) != 0, m_gx4.wrport1_0 & 1,
                                eeprom.DataOut() ? 1 : 0, cpu.pc);
                        dbgN++;
                    }
                }
            }
            if (mask & 0x00FF) {
                m_gx4.wrport1_1 = static_cast<uint8_t>(value & 0x00FF);
                if (m_gx4.wrport1_1 & 0x80) m_gx4.syncen |= m_gx4.wrport1_1 & 0x1F;
                m_gx4.irq4Enabled = (m_gx4.wrport1_1 & 0x10) != 0;
                if (m_gx4.wrport1_1 & 0x08) { // IRQ4 acknowledge
                    m_gx4.irq4Pending = false;
                    UpdateMainInterrupts();
                }
            }
            m_gx4.eepromCtrl = static_cast<uint16_t>((m_gx4.wrport1_0 << 8) | m_gx4.wrport1_1);
        }
        return;
    }
    // Control (0xD58000-0xD58003, write-only): bit 6 lets the sound 68000 run (0 holds it in reset), bit 7
    // resets the graphics chips, bits 1-0 choose the pixel clock (MAME's control_w, acting on 0xD58001)
    if (address >= 0xD58000 && address < 0xD58004) {
        // (MAME reads this register from bits 23:16 of the 32-bit write, i.e. the byte at 0xD58001, which
        // on this 16-bit bus is the word's lower byte; a write to the upper byte lane (0xD58000) or to
        // 0xD58002/3 does not touch it. That byte is also MAME's m_gx_wrport2: bit 0 (DOTSEL1) picks the
        // object DMA timing at the next dmastart.)
        if (address >= 0xD58002) return;
        if ((mask & 0x00FF) == 0) return;
        const uint8_t v = static_cast<uint8_t>(value & 0xFF);
        m_gx4.wrport2 = v;
        if (Gx4Hot().trace) {
            fprintf(stderr, "GX4 ctrl=%02X mask=%04X pc=%06X frame=%llu\n", v, mask, cpu.pc, frame);
        }
        m_gx4.soundCtrl = v;
        const bool run = (v & 0x40) != 0;
        if (run && !m_gx4.soundRunning) {
            m_gx4.soundRunning = true;
            m_gx4.soundCycles = 0;
            m_gx4.miracIntPending = false;
            m_gx4.k539IntPending = false;
            m_gx4.k539TimerOutput = false;
            m_gx4.k539TimerPeriod[0] = 0;
            m_gx4.k539TimerState[0] = 0;
            m_gx4.k539IrqLevel = 0;
            m_gx4.daspControl = 0;
            m_gx4.daspRanFor = 0;
            if (m_gx4.dasp) m_gx4.dasp->Reset();
            if (sound68k) {
                sound68k->Reset(true); // (released from reset: it starts from its vectors)
                sound68k->cycles = 0;  // (its own clock again, against the sound side's time below)
                sound68k->SetInterruptLevel(0);
            }
        } else if (!run && m_gx4.soundRunning) {
            m_gx4.soundRunning = false;
            if (sound68k) sound68k->Reset(true); // (reset asserted: held, and its RAM stays as it is)
        }
        return;
    }
    // Inputs (0xD5C000/0xD5E000) - read only
    // K054338 alpha blender (0xD80000-0xD8003F)
    if (address >= 0xD80000 && address < 0xD80040) {
        if (Gx4Hot().mixerTrace && (value & mask))
            fprintf(stderr, "GX4 K054338 w %06X = %04X/%04X frame %llu\n", address, value, mask, (unsigned long long)frame);
        combine(m_gx4.alphaRegs[(address - 0xD80000) / 2]);
        return;
    }
    // Palette main (0xE80000-0xE87FFF, 32 KB xRGB888 on Type 4)
    if (address >= 0xE80000 && address < 0xE88000) {
        uint8_t *p = &m_gx4.paletteMain[address - 0xE80000];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        return;
    }
    // Palette sub (0xEA0000-0xEA7FFF)
    if (address >= 0xEA0000 && address < 0xEA8000) {
        uint8_t *p = &m_gx4.paletteSub[address - 0xEA0000];
        const uint16_t prev = Word(p);
        SetWord(p, static_cast<uint16_t>((prev & ~mask) | (value & mask)));
        return;
    }
    // Frame flag (0xEC0000) - read only
    // PSAC2 K053936 control (0xE00000-0xE0001F)
    if (address >= 0xE00000 && address < 0xE00020) {
        combine(m_gx4.rozCtrl[(address - 0xE00000) / 2]);
        if (Gx4PsacWriteWanted(frame))
            fprintf(stderr, "GX4 PSACWRITE ctrl f=%llu scan=%d a=%06X v=%04X m=%04X pc=%06X\n",
                    static_cast<unsigned long long>(frame), m_gx4.scanline, address, value, mask, cpu.pc);
        return;
    }
    if (address == 0xE40000) {
        // type3_bank_w byte: bit0 = sprite display bank, bit4 = PSAC2 tilemap bank (two 32 KB maps).
        if (mask & 0xFF00) m_gx4.psacBank = static_cast<uint16_t>((value >> 8) & 0xFF);
        else m_gx4.psacBank = static_cast<uint16_t>(value & 0xFF);
        if (Gx4Hot().sprDbg) {
            fprintf(stderr, "SPRDBG psacBank <- %04X frame=%llu scan=%d pc=%06X\n",
                    m_gx4.psacBank, static_cast<unsigned long long>(frame), m_gx4.scanline, cpu.pc);
        }
        return;
    }
    // K002204 Protection FPGA (0xCC0000-0xCC0007), MAME type4_prot_w semantics:
    // opcode is a word write to CC0004; param latches from the low word at CC0002
    // when its high byte is zero; CC0000 strobe longs carry the clock in bit 9 of
    // the high word and the command fires on the falling edge.
    if (address >= 0xCC0000 && address < 0xCC0008) {
        if (address == 0xCC0004) {
            m_gx4.protOpcode = value;
        } else if (address == 0xCC0002) {
            if ((value & 0xFF00) == 0) {
                m_gx4.protParam = value;
            }
        } else if (address == 0xCC0000) {
            const uint16_t newClk = value & 0x0200;
            if (m_gx4.protClk != 0 && newClk == 0 && m_gx4.protOpcode != 0xFFFFFFFF) {
                const uint32_t opcode = m_gx4.protOpcode;
                if (Gx4Hot().trace) {
                    fprintf(stderr, "GX4 K002204 cmd %04X param=%04X frame=%llu\n", opcode, m_gx4.protParam, frame);
                }
                if (opcode == 0x0A56) {
                    // memcpy C01000 -> C01400 (0x400 bytes = 0x200 words)
                    for (int i = 0; i < 0x200; i++) {
                        uint16_t w = Word(&m_gx4.workRam[0x1000 + i * 2]);
                        SetWord(&m_gx4.workRam[0x1400 + i * 2], w);
                    }
                } else if (opcode == 0x0B16) {
                    // Generate sprite list: copy high word of each dword from C01000 to D20000
                    for (int i = 0; i < 256; i++) {
                        uint16_t w = Word(&m_gx4.workRam[0x1000 + i * 4]);
                        SetWord(&m_gx4.spriteRam[i * 2], w);
                    }
                } else if (opcode == 0x3A4F) {
                    // Right screen: copy C18400 -> D21000 (0x400 entries, as MAME)
                    for (int i = 0; i < 0x400; i++) {
                        uint16_t w = Word(&m_gx4.workRam[0x18400 + i * 4]);
                        SetWord(&m_gx4.spriteRam[0x1000 + i * 2], w);
                    }
                }
                // (the other seven opcodes are no-ops in MAME and stay so here: INV_K002204)
                m_gx4.protOpcode = 0xFFFFFFFF;
                // Completion signalling (MAME type4_prot_w, after every command): if the ESC IRQ enable
                // (wrport1_1 bit 4) is set, drop the ESC flag (rdport1_3 bit 3, read at 0xD5A003 bit 3)
                // and ask for IRQ4. There is no status bit in cc0000/cc0004 to poll instead.
                if (m_gx4.wrport1_1 & 0x10) {
                    m_gx4.rdport1_3 &= static_cast<uint8_t>(~8);
                    m_gx4.irq4Pending = true;
                    UpdateMainInterrupts();
                }
            }
            m_gx4.protClk = newClk;
        }
        return;
    }

    Unmapped("write", address, cpu.pc);
}

void Machine::WriteCps1(uint32_t address, uint16_t value, uint16_t mask) {
    auto combine = [&](uint16_t &reg) {
        reg = static_cast<uint16_t>((reg & ~mask) | (value & mask));
    };
    if (address >= 0x800100 && address < 0x800140) {
        const unsigned index = (address & 0x3E) / 2;
        combine(cpsA[index]);
        if (index == 0x0A / 2) {
            video.CopyPalette(); // (writing the palette's address makes the chip take the palette)
            if (nativeVideo.checking) {
                nativeVideo.frame = frame;
                nativeVideo.BoardPalette(video.DecodePalette());
            }
        }
        return;
    }
    if (address >= 0x800140 && address < 0x800180) {
        combine(cpsB[(address & 0x3E) / 2]);
        return;
    }
    if (address >= 0xF18000 && address < 0xF1A000) {
        if (mask & 0x00FF) {
            const uint32_t at = (address - 0xF18000) / 2;
            soundRam[at] = static_cast<uint8_t>(value);
            if (at == 0x00F && soundRam[0x00F] != 0xFF) { // (a request is there: soundtrack.h)
                soundtrack.Request(soundRam, frame);
            }
        }
        return;
    }
    if (address >= 0xF1E000 && address < 0xF20000) {
        if (mask & 0x00FF) {
            soundRam2[(address - 0xF1E000) / 2] = static_cast<uint8_t>(value);
        }
        return;
    }
    if (address == 0xF1C006) {
        if (mask & 0x00FF) {
            eeprom.SetLines(value & 0x80, value & 0x40, value & 0x01); // (select, clock, data in)
        }
        return;
    }
    if (m_classic && address >= 0x800180 && address < 0x800190) {
        // The classic CPS-1's sound latches: a request (0x800180-0x800187) and the music's volume (0x800188-0x80018F),
        // which its Z80 reads at F008 and F00A
        if (mask & 0x00FF) {
            // (a request: a custom soundtrack may take it, machine/soundtrack.h)
            m_latch[address >= 0x800188] = address >= 0x800188 ? static_cast<uint8_t>(value) : soundtrack.RequestClassic(static_cast<uint8_t>(value), frame);
            if (m_logClassic) {
                fprintf(stderr, "68000 latch %d = %02X (frame %llu)\n", address >= 0x800188 ? 2 : 1, value & 0xFF, static_cast<unsigned long long>(frame));
            }
        }
        return;
    }
    if ((address >= 0x800030 && address < 0x800038) || address == 0xF1C004 || (address >= 0x800180 && address < 0x800190)) {
        return; // (coin counters and lock-outs; the CPS-1's sound latches, which a QSound board does not use)
    }
    Unmapped("write", address, cpu.pc);
}

// --- the Z80's bus ---

uint8_t Machine::Read(uint16_t address) {
    if (m_classic) {
        return ReadClassic(address);
    }
    if (m_rungun) {
        // (Run&Gun's board: the Z80's own map — its ROM, banked 16 KB at 8000-BFFF by its sound control, its RAM
        // at C000-DFFF, the two K054539s and the K054321's latches at F000-F003)
        if (address < 0x8000) {
            return m_roms.soundProgram[address];
        }
        if (address < 0xC000) {
            const size_t at = static_cast<size_t>(m_soundBank) * 0x4000 + (address - 0x8000);
            return at < m_roms.soundProgram.size() ? m_roms.soundProgram[at] : 0xFF;
        }
        if (address < 0xE000) {
            return rungunSoundRam[address - 0xC000];
        }
        // (the two K054539's: chip 0 at E000-E22F, its RAM at E230-E3FF, chip 1 at E400-E62F, its RAM at E630-E7FF.
        // Register 0x22d is the ROM readback (a pointer that advances); everything else is the stored register)
        if (address >= 0xE000 && address < 0xE800) {
            const int chip = (address >= 0xE400) ? 1 : 0;
            const unsigned off = static_cast<unsigned>(address - 0xE000 - chip * 0x400);
            // MAME maps only E000-E22F / E400-E62F to the K054539s; E230-E3FF / E630-E7FF is plain RAM that
            // the sound program uses as working storage. Treating it as registers overflowed k539Regs[].
            if (off >= 0x230) return m_rg.k539LocalRam[chip][off - 0x230];
            if (off == 0x22D) {
                // (the readback port: with reg 0x22f's bit 4 set it returns one byte of the selected bank, and its
                // pointer advances. Bank 0x80 is the reverb RAM, whose address folds the pointer's bits 14-16)
                if (m_rg.k539Regs[chip][0x22F] & 0x10) {
                    const uint32_t ptr = m_rg.k539CurPtr[chip];
                    const unsigned addr = static_cast<unsigned>((ptr & 0x3FFF) | ((ptr & 0x10000) >> 2));
                    const uint8_t res = m_rg.k539RomAddr[chip] == 0x80
                        ? m_rg.k539Ram[chip][addr]
                        : RomSample(m_roms.samples, m_rg.k539RomAddr[chip] * 0x20000u + ptr);
                    m_rg.k539CurPtr[chip] = (ptr + 1) & 0x1FFFF;
                    return res;
                }
                return 0;
            }
            return m_rg.k539Regs[chip][off];
        }
        // (the K054321's two commands the sound CPU reads back: soundlatch[0] at F002, soundlatch[1] at F003. The
        // 68000 writes them at 58000C/58000E, i.e. device offsets 6/7; the chip's latch data is in the high byte)
        if (address == 0xF002) {
            return static_cast<uint8_t>(m_rg.k054321[6] >> 8);
        }
        if (address == 0xF003) {
            return static_cast<uint8_t>(m_rg.k054321[7] >> 8);
        }
        return 0;
    }
    if (address < 0x8000) {
        return m_roms.soundProgram[address];
    }
    if (address < 0xC000) {
        const size_t at = static_cast<size_t>(m_soundBank) * 0x4000 + (address - 0x8000);
        return at < m_roms.soundProgram.size() ? m_roms.soundProgram[at] : 0xFF;
    }
    if (address < 0xD000) {
        if (address == 0xCFFE && monoForTest) {
            return 0;
        }
        return soundRam[address - 0xC000];
    }
    if (address == 0xD007) {
        return qsound.Read();
    }
    if (address >= 0xF000) {
        return soundRam2[address - 0xF000];
    }
    return 0xFF;
}

void Machine::Write(uint16_t address, uint8_t value) {
    if (m_classic) {
        WriteClassic(address, value);
        return;
    }
    if (m_rungun) {
        // (Run&Gun's board: the Z80's own map — its RAM at C000-DFFF, the two K054539s at E000-E7FF, the K054321's
        // latches at F000-F003 and its sound control at F800)
        if (address >= 0xC000 && address < 0xE000) {
            // TEMPORARY DIAGNOSTIC (CPS2RECOMP_DFBBTRACE): who writes DFBB/DFBC at frame 864?
            if (getenv("CPS2RECOMP_DFBBTRACE") && address >= 0xDFB8 && address <= 0xDFC0) {
                fprintf(stderr, "DFBBW frame=%u pc=%04X addr=%04X val=%02X\n", frame, soundCpu.pc, address, value);
            }
            rungunSoundRam[address - 0xC000] = value;
        } else if (address >= 0xE000 && address < 0xE800) {
            // MAME calls m_stream->update() on entry to every K054539 register write, so the samples before the
            // write are rendered with the old register state. Do the same here; the write below then takes effect
            // from this point in the frame instead of only at the next frame boundary.
            GenerateK054539AudioTo(K054539SampleTarget());
            const int chip = (address >= 0xE400) ? 1 : 0;
            const unsigned off = static_cast<unsigned>(address - 0xE000 - chip * 0x400);
            if (off >= 0x230) { // E230-E3FF / E630-E7FF are RAM in MAME, not chip registers
                m_rg.k539LocalRam[chip][off - 0x230] = value;
                return;
            }
            // TEMPORARY DIAGNOSTIC (CPS2RECOMP_K539W): read-only log of K054539 register writes.
            if (getenv("CPS2RECOMP_K539W") && chip == 1 &&
                ((off >= 0x200 && off <= 0x20F) || off == 0x214 || off == 0x215 || off == 0x22F || (off < 0x100 && (off & 0x1F) >= 0x00 && (off & 0x1F) <= 0x0E))) {
                fprintf(stderr, "K539W frame=%u zpc=%04X off=%03X val=%02X ctl=%02X kon=%02X\n",
                        frame, soundCpu.pc, off, value, m_rg.k539Regs[chip][0x22F], m_rg.k539Regs[chip][0x22C]);
            }
            // (K054539 register writes: 0x227 sets the timer period, 0x22d is the readback port (its pointer
            // always advances; with bank 0x80 it writes the reverb RAM), 0x22e picks the readback's bank, and
            // 0x22f's bit 5 runs the timer output whose rising edges are the Z80's NMI)
            bool latchedPosition = false;
            if (off == 0x227) {
                // MAME: one unit is (18.432 MHz / 384 / 14400) Hz, and the timer's output divides it by two.
                // In this board's 8 MHz Z80 cycles that is 4,800,000 / (38 + the written byte).
                m_rg.k539TimerPeriod[chip] = 1200000 / (38 + value); // EXPERIMENTAL: MAME's /13824000 formula
                m_rg.k539TimerAt[chip] = soundCpu.cycles + m_rg.k539TimerPeriod[chip];
                m_rg.k539TimerState[chip] = 0;
            } else if (off == 0x214) {
                extern unsigned g_rgKeyonWrites;
                ++g_rgKeyonWrites;
                if (getenv("CPS2RECOMP_KEYTRACE"))
                    fprintf(stderr, "KEYON frame=%u chip=%d val=%02X upd=%d latch=%d\n", frame, chip, value,
                            !(m_rg.k539Regs[chip][0x22F] & 0x80) ? 1 : 0,
                            (m_rg.k539Regs[chip][0x22F] & 0x01) ? 1 : 0);
                // Key on: the position registers written while the chip was updating take effect here. As in MAME,
                // the key-on register only changes when register RAM updates are enabled (0x22f bit 7 clear).
                const bool regupdate = !(m_rg.k539Regs[chip][0x22F] & 0x80);
                const bool latched = (m_rg.k539Regs[chip][0x22F] & 0x01) != 0;
                for (int ch = 0; ch < 8; ++ch) {
                    if (!(value & (1u << ch))) continue;
                    if (latched) {
                        for (int b = 0; b < 3; b++) {
                            m_rg.k539Regs[chip][ch * 0x20 + 0x0C + b] = m_rg.k539PosLatch[chip][ch][b];
                        }
                    }
                    if (regupdate) m_rg.k539Regs[chip][0x22C] |= static_cast<uint8_t>(1u << ch);
                }
            } else if (off == 0x215) {
                extern unsigned g_rgKeyoffWrites;
                ++g_rgKeyoffWrites;
                if (getenv("CPS2RECOMP_KEYTRACE"))
                    fprintf(stderr, "KEYOFF frame=%u chip=%d val=%02X\n", frame, chip, value);
                const bool regupdate = !(m_rg.k539Regs[chip][0x22F] & 0x80);
                for (int ch = 0; ch < 8; ++ch) {
                    if (!(value & (1u << ch))) continue;
                    if (regupdate) m_rg.k539Regs[chip][0x22C] &= static_cast<uint8_t>(~(1u << ch));
                }
            } else if (off < 0x100 && (off & 0x1F) >= 0x0C && (off & 0x1F) <= 0x0E) {
                // With PCM enabled the chip holds writes to a playing channel's current position until key-on.
                if (m_rg.k539Regs[chip][0x22F] & 0x01) {
                    m_rg.k539PosLatch[chip][off >> 5][(off & 0x1F) - 0x0C] = value;
                    latchedPosition = true;
                }
            } else if (off == 0x22D) {
                if (m_rg.k539RomAddr[chip] == 0x80) {
                    const uint32_t ptr = m_rg.k539CurPtr[chip];
                    const unsigned addr = static_cast<unsigned>((ptr & 0x3FFF) | ((ptr & 0x10000) >> 2));
                    m_rg.k539Ram[chip][addr] = value;
                }
                m_rg.k539CurPtr[chip] = (m_rg.k539CurPtr[chip] + 1) & 0x1FFFF;
            } else if (off == 0x22E) {
                m_rg.k539RomAddr[chip] = value;
                m_rg.k539CurPtr[chip] = 0;
            } else if (off == 0x22F) {
                if (!(value & 0x20)) {
                    m_rg.k539TimerState[chip] = 0;
                    if (chip == 0) m_rg.nmiLine = false;
                }
            }
            if (!latchedPosition) {
                m_rg.k539Regs[chip][off] = value;
            }
        } else if (address == 0xF000) {
            // The sound CPU's write to K054321 offset 0: the latch the 68000 reads back at 580014.
            m_rg.k054321[10] = static_cast<uint16_t>(value << 8);
        } else if (address == 0xF800) {
            // (its Z80 ROM bank's number; the NMI's acknowledge: bit 4 clear clears the Z80's NMI line, bit 4 set
            // re-arms it, and the K054539's timer pulses it on its rising edge)
            m_soundBank = value & 7;
            m_rg.soundCtrl = value;
            if (!(value & 0x10)) {
                m_rg.nmiLine = false;
            }
        }
        return;
    }
    if (address >= 0xC000 && address < 0xD000) {
        if (soundSide == SoundSide::Check && address == 0xC00F && value == 0xFF) {
            soundDriver->TakeCommand(); // (the sound program's interrupt has taken a command)
        }
        soundRam[address - 0xC000] = value;
    } else if (address >= 0xD000 && address <= 0xD002) {
        qsound.Write(address - 0xD000, value);
        if (soundSide == SoundSide::Check) {
            if (address == 0xD000) {
                m_chipLatch = static_cast<uint16_t>((m_chipLatch & 0x00FF) | (value << 8));
            } else if (address == 0xD001) {
                m_chipLatch = static_cast<uint16_t>((m_chipLatch & 0xFF00) | value);
            } else {
                m_z80Writes.push_back({value, m_chipLatch, soundCpu.pc, static_cast<uint32_t>(soundCpu.cycles - m_z80Mark)});
                m_z80Mark = soundCpu.cycles;
            }
        }
    } else if (address == 0xD003) {
        m_soundBank = value & 0x0F;
    } else if (address >= 0xF000) {
        if (soundSide == SoundSide::Check) {
            // The sound program counts down what its interrupt counted up as it starts on each piece of work;
            // for commands, what tells is its taking one from its queue (an interrupt can add one between
            // the count and the look at the queue)
            if ((address == 0xF002 || address == 0xF003) && value == static_cast<uint8_t>(soundRam2[address - 0xF000] - 1)) {
                m_z80Mark = soundCpu.cycles;
                soundDriver->Do(static_cast<SoundDriver::Work>(address - 0xF000));
            } else if (address == 0xF016) {
                m_z80Mark = soundCpu.cycles;
                soundDriver->Do(SoundDriver::Work::Commands);
            }
        }
        if (soundSide == SoundSide::Check && address == 0xF008) {
            soundDriver->SetStereo(value);
        }
        if (address == 0xF016 && getenv("CPS2RECOMP_SOUND_COMMANDS")) {
            fprintf(stderr, "z80   command");
            for (int n = 0; n < 13; n++) {
                fprintf(stderr, " %02X", soundRam2[0x100 + soundRam2[0x16] + n]);
            }
            fprintf(stderr, " (frame %llu)\n", static_cast<unsigned long long>(frame));
        }
        soundRam2[address - 0xF000] = value;
    }
}

bool Machine::LeaveSoundRequest(const uint8_t request[16]) {
    if (soundRam[0x00F] != 0xFF) {
        return false;
    }
    memcpy(soundRam, request, 15);
    soundRam[0x00F] = request[15];
    return true;
}

// The classic CPS-1's Z80 map (as MAME's CPS-1 driver records it): ROM, a bank of it, its RAM, the YM2151, the OKI
// and the 68000's two latches
// Only the multiplier operands need trial side effects. RAM writes stay in the checker's overlay;
// sound requests, video writes and other I/O are applied once by the reference interpreter.
void Machine::BeginCheck() {
    std::copy(cpsB, cpsB + 2, m_checkFactors);
}
void Machine::CheckWrite(uint32_t address, unsigned size, uint32_t value) {
    if (!m_cps1) return;
    const unsigned bytes = 1u << size;
    for (unsigned i = 0; i < bytes; ++i) {
        const uint32_t at = ((address + i) & 0xFFFFFF) & ~0x4000u;
        if (at < 0x800140 || at >= 0x800144) continue;
        const unsigned shift = (at & 1) ? 0 : 8;
        auto &word = cpsB[(at - 0x800140) / 2];
        const uint16_t byte = static_cast<uint8_t>(value >> (8 * (bytes - 1 - i)));
        word = static_cast<uint16_t>((word & ~(0xFFu << shift)) | (byte << shift));
    }
}
void Machine::EndCheck() {
    std::copy(m_checkFactors, m_checkFactors + 2, cpsB);
}

uint8_t Machine::ReadClassic(uint16_t address) {
    if (address < 0x8000) {
        return m_roms.soundProgram[address];
    }
    if (address < 0xC000) {
        const size_t at = static_cast<size_t>(m_soundBank) * 0x4000 + (address - 0x8000);
        return at < m_roms.soundProgram.size() ? m_roms.soundProgram[at] : 0xFF;
    }
    if (address >= 0xD000 && address < 0xD800) {
        return m_classicRam[address - 0xD000];
    }
    switch (address) {
    case 0xF000:
    case 0xF001:
        return m_classic->ReadYm(soundCpu.cycles);
    case 0xF002:
        return m_classic->ReadOki();
    case 0xF008:
        return m_latch[0];
    case 0xF00A:
        return m_latch[1];
    }
    return 0xFF;
}

void Machine::WriteClassic(uint16_t address, uint8_t value) {
    if (address >= 0xD000 && address < 0xD800) {
        m_classicRam[address - 0xD000] = value;
        return;
    }
    switch (address) {
    case 0xF000:
    case 0xF001:
        m_classic->WriteYm(address - 0xF000, value, soundCpu.cycles);
        soundCpu.SetInterruptLine(m_classic->Interrupt()); // (writing the timers' register clears it)
        break;
    case 0xF002:
        m_classic->WriteOki(value);
        if (m_logClassic) {
            fprintf(stderr, "z80   oki %02X (frame %llu, timers run out so far %llu)\n", value, static_cast<unsigned long long>(frame), static_cast<unsigned long long>(m_classic->TimersRunOut()));
        }
        break;
    case 0xF004:
        m_soundBank = value & 0x01;
        break;
    case 0xF006:
        m_classic->SetPin7(value & 0x01);
        break;
    }
}

// The Run&Gun board's own state. Marked so a reader can tell a state that has it from one that does not.
// The tile/sprite graphics and the sample ROM come from the game set and are deliberately not saved.
void Machine::SerializeRungun(Archive &ar) {
    ar.Mark(0x52554E31); // RUN1
    ar.Vec(m_rg.palette);
    ar.Vec(m_rg.displayPalette);
    ar.Vec(m_rg.ram);
    ar.Pod(m_rg.sysReg);
    ar.Pod(m_rg.ccu);
    ar.Pod(m_rg.k054321);
    ar.Pod(m_rg.k054321Active);
    ar.Pod(m_rg.k054321Volume);
    ar.Pod(m_rg.spriteCtrl);
    ar.Pod(m_rg.rozCtrl);
    ar.Vec(m_rg.spriteRam);
    ar.Vec(m_rg.k055673Ram);
    ar.Vec(m_rg.psacRam);
    ar.Vec(m_rg.lineRam);
    ar.Vec(m_rg.ttlRam);
    ar.Pod(m_rg.soundIrq);
    ar.Pod(m_rg.k539Regs);
    ar.Pod(m_rg.k539LocalRam);
    ar.Pod(m_rg.k539PosLatch);
    ar.Pod(m_rg.k539Ram);
    ar.Pod(m_rg.k539TimerAt);
    ar.Pod(m_rg.k539TimerPeriod);
    ar.Pod(m_rg.k539TimerState);
    ar.Pod(m_rg.k539RomAddr);
    ar.Pod(m_rg.k539CurPtr);
    ar.Pod(m_rg.soundCtrl);
    ar.Pod(m_rg.int1Pending);
    ar.Pod(m_rg.int2Pending);
    ar.Pod(m_rg.int1Line);
    ar.Pod(m_rg.k053252RegA);
    ar.Pod(m_rg.k54539Ch);
    ar.Vec(m_rg.framebuffer);
    ar.Vec(m_rg.spritePri);
    ar.Pod(m_rg.clearTableNext);
    ar.Pod(m_rg.nmiClk);
    ar.Pod(m_rg.nmiLine);
    ar.Pod(m_rg.irq5Enable);
    ar.Pod(m_rg.singleScreen);
    ar.Pod(m_rg.videoMuxBank);
    ar.Pod(m_rg.rozRomBase);
    ar.Pod(rungunSoundRam);
    ar.Pod(m_rungunSampleCredit);
    ar.Pod(m_rungunAudioSamples);
    ar.Pod(m_rungunFrameStartSamples);
    ar.Pod(m_rungunFrameStartCycles);
    ar.Pod(m_rungunFrameSamples);
}

// GX505 Type 4's own state (Run and Gun 2): board RAM and chip registers, the presented-frame latches, the
// 2x K054539, the DASP, the sound 68000 and the audio cursor. ROM data (sound program, PSAC graphics) is not saved.
void Machine::SerializeGxType4(Archive &ar) {
    ar.Mark(0x47583431); // GX41
    ar.Vec(m_gx4.workRam);
    ar.Vec(m_gx4.spriteRam);
    ar.Vec(m_gx4.tilemapRam);
    ar.Pod(m_gx4.k056832Page);
    ar.Vec(m_gx4.psacRam);
    ar.Vec(m_gx4.lineRam);
    ar.Vec(m_gx4.d900Ram);
    ar.Pod(m_gx4.k056832Regs);
    ar.Pod(m_gx4.k056832Banks);
    ar.Pod(m_gx4.spriteCtrl);
    ar.Pod(m_gx4.spriteRegs);
    ar.Pod(m_gx4.spriteRegsDisplay);
    ar.Pod(m_gx4.spriteRegsPrev);
    ar.Pod(m_gx4.spriteBankPendValid);
    ar.Pod(m_gx4.ccu);
    ar.Pod(m_gx4.int1Pending);
    ar.Pod(m_gx4.int2Pending);
    ar.Pod(m_gx4.int1Line);
    ar.Pod(m_gx4.ccuRegA);
    ar.Pod(m_gx4.mixerRegs);
    ar.Pod(m_gx4.alphaRegs);
    ar.Pod(m_gx4.miracHostToSnd);
    ar.Pod(m_gx4.miracSndToHost);
    ar.Pod(m_gx4.miracIntEnabled);
    ar.Pod(m_gx4.miracIntPending);
    ar.Pod(m_gx4.soundRunning);
    ar.Pod(m_gx4.soundCtrl);
    ar.Pod(m_gx4.soundCycles);
    ar.Pod(m_gx4.soundCyclesPerLine);
    ar.Pod(m_gx4.eepromCtrl);
    ar.Pod(m_gx4.wrport1_0);
    ar.Pod(m_gx4.wrport1_1);
    ar.Pod(m_gx4.syncen);
    ar.Pod(m_gx4.eepromData);
    ar.Vec(m_gx4.eepromData93C46);
    ar.Pod(m_gx4.dip);
    ar.Pod(m_gx4.inputs);
    ar.Vec(m_gx4.paletteMain);
    ar.Vec(m_gx4.paletteSub);
    ar.Pod(m_gx4.frameFlag);
    ar.Pod(m_gx4.rozCtrl);
    ar.Pod(m_gx4.rozRomBase);
    ar.Pod(m_gx4.psacBank);
    ar.Pod(m_gx4.psacBankShown);
    ar.Vec(m_gx4.lineRamShown);
    ar.Pod(m_gx4.rozCtrlShown);
    ar.Pod(m_gx4.mixerRegsShown);
    ar.Vec(m_gx4.psacRamShown);
    ar.Vec(m_gx4.soundRam);
    ar.Pod(m_gx4.k539Regs);
    ar.Pod(m_gx4.k539LocalRam);
    ar.Pod(m_gx4.k539PosLatch);
    ar.Pod(m_gx4.k539Ram);
    ar.Pod(m_gx4.k539TimerAt);
    ar.Pod(m_gx4.k539TimerPeriod);
    ar.Pod(m_gx4.k539TimerState);
    ar.Pod(m_gx4.k539RomAddr);
    ar.Pod(m_gx4.k539CurPtr);
    ar.Pod(m_gx4.k539ReverbPos);
    ar.Pod(m_gx4.k54539Ch);
    ar.Pod(m_gx4.k539TimerOutput);
    ar.Pod(m_gx4.k539IrqLevel);
    ar.Pod(m_gx4.k539IntPending);
    ar.Pod(m_gx4.daspControl);
    ar.Vec(m_gx4.daspRam);
    if (m_gx4.dasp) m_gx4.dasp->Serialize(ar);
    ar.Pod(m_gx4.daspRanFor);
    ar.Pod(m_gx4.protOpcode);
    ar.Pod(m_gx4.protParam);
    ar.Pod(m_gx4.protClk);
    ar.Pod(m_gx4.irq4Pending);
    ar.Pod(m_gx4.irq4Enabled);
    ar.Pod(m_gx4.int3Pending);
    ar.Pod(m_gx4.dmaActive);
    ar.Pod(m_gx4.dmaEndCycle);
    ar.Pod(m_gx4.rdport1_3);
    ar.Pod(m_gx4.wrport2);
    ar.Pod(m_gx4.frame);
    ar.Pod(m_gx4.scanline);
    if (sound68k) sound68k->Serialize(ar);
    // K054539 rendering cursor shared with the frame's audio generation
    ar.Pod(m_rungunSampleCredit);
    ar.Pod(m_rungunAudioSamples);
    ar.Pod(m_rungunFrameStartSamples);
    ar.Pod(m_rungunFrameStartCycles);
    ar.Pod(m_rungunFrameSamples);
}

void Machine::Serialize(Archive &ar) {
    ar.Mark(0x4D414348);
    cpu.Serialize(ar);
    soundCpu.Serialize(ar);
    if (soundDriver) {
        soundDriver->Serialize(ar);
    }
    qsound.Serialize(ar);
    video.Serialize(ar);
    nativeVideo.Serialize(ar);
    eeprom.Serialize(ar);
    ar.Vec(ram);
    ar.Vec(videoRam);
    ar.Vec(objectRam);
    if (m_extra) {
        ar.Pod(objectsFromExtra);
        ar.Vec(scrollFromExtra);
    }
    ar.Vec(extraRam);
    ar.Pod(soundRam);
    ar.Pod(soundRam2);
    ar.Pod(cpsA);
    ar.Pod(cpsB);
    ar.Pod(objectRegs);
    ar.Pod(frame);
    ar.Pod(m_line);
    ar.Pod(m_lineStart);
    ar.Pod(m_blankInterrupt);
    ar.Pod(m_rasterInterrupt);
    ar.Pod(m_rasterCounter);
    ar.Pod(m_rasterReload);
    ar.Pod(m_objectBank);
    ar.Pod(m_soundRunning);
    ar.Pod(m_soundBank);
    ar.Pod(m_soundTime);
    ar.Pod(m_soundInterruptAt);
    ar.Pod(m_sampleCount);
    ar.Pod(m_sampleAt);
    ar.Pod(m_driverInterrupt);
    ar.Vec(m_chipQueue);
    ar.Pod(m_chipNext);
    ar.Pod(m_chipLast);
    if (m_rungun) {
        if (ar.version == 0 || ar.version >= 13) {
            SerializeRungun(ar);
        } else if (!ar.Saving()) {
            // A state from before the Run&Gun board was saved has none of this; start the board clean instead
            // of silently inheriting whatever the current session left in it.
            ResetRungun();
        }
    }
    if (m_gxtype4) {
        if (ar.version == 0 || ar.version >= 14) {
            SerializeGxType4(ar);
        } else if (!ar.Saving()) {
            // A state from before the GX4 board was saved has none of this; leave the board clean instead of
            // inheriting whatever the session left in it.
            ResetGxType4();
            ResetSound68k();
        }
    }
    if (extraSound) {
        extraSound->Serialize(ar);
    }
    if (ar.version == 0 || ar.version >= 6) { // (a save state from before soundtracks has none)
        soundtrack.Serialize(ar);
    } else if (!ar.Saving()) {
        soundtrack.Reset();
    }
    if (ar.version == 0 || ar.version >= 7) { // (the board's timing: a palette the DMA is yet to copy)
        ar.Pod(m_palettePending);
    } else if (!ar.Saving()) {
        m_palettePending = false;
    }
    if (m_classic) {
        if (ar.version == 0 || ar.version >= 10) { // (the classic CPS-1's sound: from version 10)
            m_classic->Serialize(ar);
            ar.Pod(m_classicRam);
            ar.Pod(m_latch);
            ar.Pod(m_classicFraction);
        } else if (!ar.Saving()) {
            // (a save state older than the classic CPS-1's sound in it: its sound side starts afresh, counted from here)
            m_classic->Reset();
            memset(m_classicRam, 0, sizeof(m_classicRam));
            memset(m_latch, 0, sizeof(m_latch));
            m_classicFraction = 0;
            m_soundRunning = true;
            m_soundBank = 0;
            m_soundTime = 0;
            soundCpu.Reset();
            soundCpu.cycles = 0;
            soundCpu.SetInterruptLine(false);
        }
    }
}

// (CPS2RECOMP_SOUND_GAPS, with --sound check) how long the Z80 took to come to each of its writes and how
// long the driver reckons, by the place in the sound program that writes
void Machine::ReportSoundTimes() const {
    if (!m_gapStats) {
        return;
    }
    uint64_t z80 = 0, driver = 0;
    for (const auto &[pc, stat] : *m_gapStats) {
        fprintf(stderr, "  write at %04X: %8llu times, Z80 %6llu cycles on average, driver %6llu\n", pc,
                static_cast<unsigned long long>(stat.count), static_cast<unsigned long long>(stat.z80 / stat.count),
                static_cast<unsigned long long>(stat.driver / stat.count));
        z80 += stat.z80, driver += stat.driver;
    }
    fprintf(stderr, "  in all: Z80 %llu cycles, driver %llu (%.1f%%)\n", static_cast<unsigned long long>(z80),
            static_cast<unsigned long long>(driver), 100.0 * static_cast<double>(driver) / static_cast<double>(std::max<uint64_t>(z80, 1)));
}

} // namespace cps2recomp
