// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// The CPS-2 board as the game's code needs it: the 68000 and what it is wired to (ROM, RAM, the video
// chips' registers and memory, the object memory, inputs, the settings EEPROM), the Z80 with the QSound
// chip, and the timing that ties them: 262 raster lines a frame, an interrupt at the start of vertical
// blanking and the raster interrupts the game asks for. Or a CPS-1 with QSound (RomSet::board): a 12 MHz 68000,
// its objects in the video memory, inputs, settings memory and the sound CPU's memory where that board has them,
// no raster interrupts, and the Z80 running from the start with its program deciphered (Kabuki).
//
// It is not a model of the board's timing: a line is a fixed amount of CPU time, and the picture's lines
// are drawn as they pass. The hardware facts follow MAME's cps2 driver (BSD-3-Clause).
#pragma once

#include "../sound/driver.h"
#include "../sound/qsound.h"
#include "../sound/z80.h"
#include "../video/video.h"
#include "cps1_sound.h"
#include "eeprom.h"
#include "m68k.h"
#include "romset.h"
#include "rungun_fx.h"
#include "sound_board.h"
#include "soundtrack.h"
#include "tms57002.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace cps2recomp {

// A player's controls, as bits that are 1 while pressed
enum Button : uint16_t {
    kRight = 1 << 0,
    kLeft = 1 << 1,
    kDown = 1 << 2,
    kUp = 1 << 3,
    kPunch1 = 1 << 4, // light, medium, hard
    kPunch2 = 1 << 5,
    kPunch3 = 1 << 6,
    kKick1 = 1 << 7,
    kKick2 = 1 << 8,
    kKick3 = 1 << 9,
    kStart = 1 << 10,
    kCoin = 1 << 11,
    // Never on the board's lines: a gamepad's left trigger while the game runs (port/frontend_sdl.cpp), for a game's
    // sources' own use (the team battle's tag: fight/battle.h)
    kTag = 1 << 12,
};

class Machine final : public M68KBus, public Z80Bus, public Tms57002Bus {
public:
    static constexpr int kLines = 262, kBlankingLine = 240;
    static constexpr int kCpuCyclesPerLine = 1024; // 16 MHz, 512 pixel clocks of 8 MHz a line
    static constexpr int kCps1CpuCyclesPerLine = 768; // (a CPS-1 at 12 MHz; at 10 MHz, 640: Board::cpuClock)
    static constexpr int kSoundCyclesPerLine = 512; // 8 MHz
    // For tests: the 68000 this many times as fast as the board's, so that the game is never short of time in
    // a frame (runs whose code takes different amounts of time can then be compared picture by picture)
    int cpuSpeed = 1;
    // Off: the frame's lines are not drawn (the picture keeps what it had). For frames whose picture nobody sees: a
    // rollback's frames run again, but for the last (port/port.h). Drawing reads the video memory and changes nothing.
    bool drawing = true;
    // Shared options override the Run and Gun boot EEPROM lookup without modifying checksum-bearing NVRAM.
    int rungunDifficultyOverride = -1;
    int rungunPlayTimeOverride = -1;
    // GX505 (konamigx base y type4): 8 MHz / 512 px / 264 lineas = 59.185 Hz (MAME konamigx.cpp:
    // set_raw(8000000, 512, 0, 383, 224+16+8+16=264, 0, 223)). Antes 262 -> 59.633 Hz (+0.76 %).
    static constexpr double kFramesPerSecond = 8000000.0 / 512 / 264;

    explicit Machine(const RomSet &roms);

    // A second program, of another set (a game's game.cfg names it: extra_set), seen by the 68000 at `base` on: for
    // a game that runs code and reads tables of another made from the same program (the CPS-2 board leaves
    // A00000-EFFFFF unused). As data and as program (deciphered) both; reads only.
    void SetExtraProgram(const RomSet *extra, uint32_t base) {
        m_extra = extra;
        m_extraBase = base;
        if (extra && !extra->graphics.empty()) {
            video.SetExtraGraphics(extra->graphics.data(), extra->graphics.size());
            scrollFromExtra.assign(videoRam.size() / 4, 0);
            video.SetScrollFromExtra(scrollFromExtra.data());
            nativeVideo.SetExtraGraphics(extra->graphics.data(), extra->graphics.size());
            nativeVideo.objectsFromExtra = objectsFromExtra;
            nativeVideo.scrollFromExtra = scrollFromExtra.data();
        }
        // (its sound side too, where it has one: machine/sound_board.h)
        extraSound.reset();
        if (extra && !extra->soundProgram.empty() && !extra->samples.empty()) {
            extraSound = std::make_unique<SoundBoard>(*extra);
            extraSound->SetRunning(m_soundRunning);
        }
    }
    // The extra set's sound side (none: no extra set, or it has no sound), run beside this one and heard with it
    std::unique_ptr<SoundBoard> extraSound;
    // An object list entry is drawn from the extra set's graphics when the extra set's program was read (as data)
    // since the entry before was written, and just before (kExtraReadNear): what the game draws an object from (its
    // picture's tiles and places) is read just before the entry is written, so an object of the other set's is drawn
    // from its graphics; and one the game makes up itself (a shadow), written long after the other set's code last
    // read its tables, is not
    uint8_t objectsFromExtra[2][0x400] = {};
    // ... and a scroll screen's tile the same way: video RAM's tile word written just after the extra set's program
    // was read (a byte for each four bytes of video RAM; none without an extra set)
    std::vector<uint8_t> scrollFromExtra;

    void Reset();
    // Runs to the start of the next vertical blanking: one picture and its sound
    void RunFrame();

    const uint32_t *Picture() const {
        return m_picture.data();
    }
    // How many pixels a line of it has: Video::kWidth, or more when the game's sources asked for a wider
    // picture (Video::wide) before the frame
    int PictureWidth() const {
        return m_pictureWidth;
    }
    // For a game's own sources that put the picture together themselves (two stages side by side, say): the
    // picture the frame made, to change before it is shown
    uint32_t *Picture() {
        return m_picture.data();
    }
    // For the port's zoom that leaves the game's panel (its bars and clock) where it is (port/zoom.h): while `panel.object`
    // is given (the panel's objects, as Game::panel tells them; and `panel.layers`, its scroll screens), each line is
    // drawn a second time without the panel. Of the frame then, the picture without it, and which pixels of its own
    // picture are the panel's (1); nullptr when the frame was not drawn so (not asked, or the game's sources were putting
    // a picture together of their own with its marks: Video::markObjects). Not part of a save state.
    struct Panel {
        bool (*object)(uint32_t tile, uint16_t attributes) = nullptr;
        unsigned layers = 0;
    } panel;
    const uint32_t *Unpanelled() const {
        return m_panelDrawn ? m_unpanelled.data() : nullptr;
    }
    const uint8_t *PanelPixels() const {
        return m_panelDrawn ? m_panelPixels.data() : nullptr;
    }
    // Sound made and not yet taken: left and right samples at the board's rate (the K054539's 48 kHz on
    // Run&Gun's board, QSound's on the others)
    std::vector<int16_t> audio;
    int AudioRate() const {
        // (GX4/Rungun 2 is NOT m_rungun: its two K054539s also make 800 samples a frame at 60 fps, i.e.
        // 48 kHz. Telling SDL or the WAV header 24038 there played the live sound at twice its speed and
        // kept the stream drained — GxType4GenerateK054539Audio() makes the samples, at kCpuCyclesPerLine
        // timing, whatever board flag is set. MAME's k054539 device runs at 48000 Hz too.)
        return (m_rungun || m_gxtype4) ? 48000 : QSound::kSampleRate;
    }

    // How the 68000 is run: translated code, or the interpreter (machine/m68k.h)
    M68K::Mode cpuMode = M68K::Mode::Interpreter;
    Z80::Mode soundMode = Z80::Mode::Interpreter;
    // What works the QSound chip: the board's Z80 running the game's sound program; that program as
    // ordinary code (sound/driver.h), where the game has a version of it that is known; or the Z80 with the
    // other beside it, every write to the chip compared
    enum class SoundSide { Z80, Driver, Check };
    SoundSide soundSide = SoundSide::Z80;
    std::unique_ptr<SoundDriver> soundDriver; // (none: the sound program is not a known one)
    uint64_t soundWritesChecked = 0;
    void ReportSoundTimes() const;
    bool monoForTest = false; // (--sound-test) the Z80 reads the game's stereo setting as mono

    // The board's timing (the port's arcade_timing feature; docs/TIMING.md): the 68000 waits a clock for each bus
    // access outside 500000-7FFFFF (M68K::busWait), and the CPS-A's DMA takes the bus from it for the row scroll,
    // the scroll layers' tile rows and the palette. Off: the 68000 has every clock, as the port always gave it.
    // (A CPS-2's timing: a CPS-1's is not modelled, and stays off.)
    void SetBoardTiming(bool on) {
        on = on && !m_roms.board.cps1;
        boardTiming = on;
        cpu.busWait = on ? 1 : 0;
    }
    bool BoardTiming() const {
        return boardTiming;
    }
    uint64_t dmaCounted = 0; // (CPS2RECOMP_BUS_LOG: the DMA's clocks since the last frame)
    // The game's music from the player's files (machine/soundtrack.h): sees the game's sound requests
    Soundtrack soundtrack;
    // A request left for the sound side as the game leaves one (sixteen bytes, the last written last), not seen by
    // the soundtrack: for the music switched over by the player. Only when the last request has been taken (the
    // sixteenth byte back to FF); false when not yet, to be tried again
    bool LeaveSoundRequest(const uint8_t request[16]);

    // Each player's Button bits (a game has two, three or four: the board's three- and four-player wiring is
    // there for every game, and a two-player game never reads it)
    static constexpr int kMaxPlayers = 4;
    uint16_t players[kMaxPlayers] = {};
    bool serviceButton = false, testSwitch = false;
    // The DIP switches, banks A, B and C (a bit 1: the switch off), as the 68000 reads them: the board's (game.cfg's
    // dip, DipAsSet) unless the port sets them (the Board page's choices, before every frame; not in save states)
    uint8_t dip[3] = {0xFF, 0xFF, 0xFF};
    const uint8_t *DipAsSet() const {
        return m_roms.board.dip;
    }

    M68K cpu;
    Z80 soundCpu;
    QSound qsound;
    Video video;
    NativeVideo nativeVideo; // (the picture at the game's level: video/native.h; --video check compares it)
    // (the frame's picture was put together over a guest board's: fight/guest_stages.cpp; the GPU's picture follows it)
    bool guestBehind = false;
    // (... and the guest's picture moved down this many lines under it: its camera not as high as the game's, or lower;
    // its top or bottom line repeated where it moved off)
    int guestShift = 0;
    // Whether the machine draws its own picture's lines (false: only the native records are kept, a frame at a time, for
    // another machine to draw it from them, NativeVideo::LastFrame and DrawFrame: a guest board's stage, drawn by the
    // game showing it; still drawn while the records are checked against it)
    bool ownPicture = true;
    Eeprom eeprom;
    std::vector<uint8_t> &RungunWorkRam() { return m_rg.ram; }
    const std::vector<uint8_t> &RungunWorkRam() const { return m_rg.ram; }
    std::vector<uint8_t> &GxType4WorkRam() { return m_gx4.workRam; }
    const std::vector<uint8_t> &GxType4WorkRam() const { return m_gx4.workRam; }
    // 16:9: pixels of the HUD elements (anchored tile components) of the last picture drawn, in the
    // picture's own layout (ShownWidth x 224). Presentation uses it to keep RIFE from blurring the
    // HUD text when a sprite moves behind it. Empty before the first GX4 render.
    const std::vector<uint8_t> &Gx4HudMask() const { return m_gx4.hudMask; }
    const std::vector<uint8_t> &RungunLineRam() const { return m_rg.lineRam; } // (diagnostic dumps)
    const uint16_t *RungunRozCtrl() const { return m_rg.rozCtrl; }
    rungun_fx::Compositor rungunFx;
    rungun_fx::Layers rungunLayers;
    // (temporal smoothness F2: capture the separated layers and the ROZ parameters of the frame
    // being drawn, so a later presentation can re-render only the court at an interpolated
    // camera. Presentation only: nothing here is game state, and the picture is unchanged)
    bool wantRozLayers = false;
    bool wantReverb = true; // (audio phase: the K054539s' hardware reverb, as in MAME)
    bool gx4Wide169 = false; // (Run and Gun 2: 16:9 panoramic render, set from the options menu feature rng2_wide169)
    // The picture at fraction `t` (0..1) between the frame just drawn and the next: its court
    // (ROZ) re-rendered from the interpolated line table/camera, and its sprites re-rendered
    // from the interpolated sprite list (position and zoom; the pose is the nearer frame's).
    // False (nothing drawn) when that cannot be exact: an effect is on, the tilemap bank or the
    // ROZ mode changed between the frames, or the camera jumped. `dst` is resized to the picture
    bool SynthesizeRozFrame(double t, std::vector<uint32_t> &dst);
    bool RungunWideActive() const {
        return m_rungun && rungunFx.cfg.wide16_9 && ((m_rg.rozCtrl[7] & 0x0040) != 0);
    }

    // Memory, as bytes in the 68000's order
    std::vector<uint8_t> ram;       // FF0000-FFFFFF
    std::vector<uint8_t> videoRam;  // 900000-92FFFF
    std::vector<uint8_t> objectRam; // two banks of 0x2000
    // The object list the next frame's picture will be made from (the board takes it at the start of the
    // frame): 1024 entries of four big-endian words, as Video::LatchObjects reads them
    const uint8_t *ObjectsToCome() const {
        return &objectRam[m_objectBank ? 0x2000 : 0];
    }
    std::vector<uint8_t> extraRam;  // 660000-663FFF
    uint8_t soundRam[0x1000] = {};  // shared with the Z80 (its C000-CFFF)
    uint8_t soundRam2[0x1000] = {}; // the Z80's own (F000-FFFF)
    uint8_t rungunSoundRam[0x2000] = {}; // (Run&Gun's Z80: its C000-DFFF)
    uint16_t cpsA[32] = {}, cpsB[32] = {}, objectRegs[6] = {};

    uint64_t frame = 0;
    void Serialize(Archive &ar);

    // M68KBus
    uint8_t Read8(uint32_t address) override;
    uint16_t Read16(uint32_t address) override;
    void Write8(uint32_t address, uint8_t value) override;
    void Write16(uint32_t address, uint16_t value) override;
    uint16_t Fetch16(uint32_t address) override;
    void InterruptAck(unsigned level) override;
    void BeginCheck() override;
    void CheckWrite(uint32_t address, unsigned size, uint32_t value) override;
    void EndCheck() override;
    // Z80Bus
    uint8_t Read(uint16_t address) override;
    uint8_t ReadOpcode(uint16_t address) override {
        return address < 0x8000 && !m_roms.soundOpcodes.empty() ? m_roms.soundOpcodes[address] : Read(address);
    }
    void Write(uint16_t address, uint8_t value) override;
    bool ChangesMapping(uint16_t address) override {
        return address == (m_classic ? 0xF004 : m_rungun ? 0xF800 : 0xD003);
    }
    uint32_t Mapping() override {
        return m_soundBank;
    }
    void SetMapping(uint32_t mapping) override {
        m_soundBank = static_cast<uint8_t>(mapping);
    }

private:
    GfxTable m_gfxTable; // (Board::gfxMap as a table: MakeGfxTable)
    const RomSet &m_roms;
    const RomSet *m_extra = nullptr;
    uint32_t m_extraBase = 0;
    bool InExtra(uint32_t address) const {
        return m_extra && address >= m_extraBase && address - m_extraBase < m_extra->program.size();
    }
    bool m_readExtra = false; // (the extra program read as data since the last object entry was written)
    bool m_readExtraEver = false;
    uint64_t m_readExtraAt = 0; // (... the 68000's cycle count then)
    static constexpr uint64_t kExtraReadNear = 256;
    void ReadExtra() {
        m_readExtra = m_readExtraEver = true;
        m_readExtraAt = cpu.cycles;
    }
    void VideoWritten(uint32_t address) {
        if (!scrollFromExtra.empty() && (address & 2) == 0) { // (a map entry's tile word)
            scrollFromExtra[(address - 0x900000) / 4] = m_readExtraEver && cpu.cycles - m_readExtraAt < kExtraReadNear;
        }
        if (nativeVideo.Active()) {
            nativeVideo.VideoWritten(address); // (with the mark just made)
        }
    }
    void ObjectWritten(int bank, uint32_t address) {
        if (m_extra && (address & 6) == 0) { // (an entry's first word)
            objectsFromExtra[bank][(address & 0x1FFE) / 8] = m_readExtra && cpu.cycles - m_readExtraAt < kExtraReadNear;
            m_readExtra = false;
        }
    }
    std::vector<uint32_t> m_picture;
    std::vector<uint32_t> m_unpanelled; // (Unpanelled, PanelPixels)
    std::vector<uint8_t> m_panelPixels;
    bool m_panelDrawing = false, m_panelDrawn = false;
    bool (*m_panelMarks)(uint32_t, uint16_t) = nullptr; // (Video::panelObject as set for it)
    int m_pictureWidth = Video::kWidth;
    int m_line = 0;
    uint64_t m_lineStart = 0;  // the CPU's cycle count at which the next line starts
    bool m_blankInterrupt = false, m_rasterInterrupt = false;
    uint16_t m_rasterCounter[3] = {}, m_rasterReload[3] = {};
    uint8_t m_objectBank = 0;
    bool m_soundRunning = false;
    uint8_t m_soundBank = 0;
    uint64_t m_soundTime = 0;        // the Z80's cycle count at which the sound side has caught up
    uint64_t m_soundInterruptAt = 0; // ... of its next interrupt
    uint64_t m_sampleCount = 0;      // sound samples made
    uint64_t m_sampleAt = 0;         // the Z80's cycle count at which the next is due
    double m_rungunSampleCredit = 0; // K054539 output samples left over from a frame (48 kHz / ~59.6 Hz)
    // K054539 rendering cursor. MAME flushes its audio stream before every chip write; the port used to render a
    // whole frame at once, so key-on/off inside a frame was heard at the frame boundary. These track the sample
    // number reached so a write can render only the samples due up to that point in the frame.
    uint64_t m_rungunAudioSamples = 0;
    uint64_t m_rungunFrameStartSamples = 0;
    uint64_t m_rungunFrameStartCycles = 0;
    int m_rungunFrameSamples = 0;
    uint16_t m_checkFactors[2] = {}; // temporary block-check trial state, never game/save state
    // The classic CPS-1's sound side (none on other boards): its chips, the Z80's own memory, the two latches the
    // 68000 writes requests to, and what is left over in turning the 8 MHz of a line into the Z80's 3.579545 MHz
    std::unique_ptr<Cps1Sound> m_classic;
    uint8_t m_classicRam[0x800] = {};
    uint8_t m_latch[2] = {};
    uint64_t m_classicFraction = 0;
    bool m_logClassic = false; // (CPS2RECOMP_SOUND_COMMANDS: the latches and the OKI's commands)
    void RunClassicSound(int cycles);
    uint8_t ReadClassic(uint16_t address);
    void WriteClassic(uint16_t address, uint8_t value);

    // K054539 channel state, as MAME's k054539_device::channel (8 channels per chip, 2 chips)
    struct K54539Ch {
        uint32_t pos = 0xFFFFFFFF; // absolute 24-bit sample position; 0xFFFFFFFF forces a reset on next use
        uint32_t pfrac = 0;        // the chip's 16.16 playback fraction
        int32_t val = 0;           // current PCM/ADPCM value
        int32_t pval = 0;          // the value the ADPCM delta was added to
    };

    // Run&Gun's board (board = cps1-rungun): its own map and chips, in the registers' place
    struct Rungun {
        std::vector<uint8_t> palette;    // 0x300000-0x3007FF, two banks of 0x400 words (the video mux's)
        std::vector<uint8_t> displayPalette; // the first palette device's 1024 colours: what the screen shows.
                                            // MAME starts it to a 1-bit-per-channel rainbow and palette_w only
                                            // changes it while the mux bank is 0, independently of palette RAM.
        std::vector<uint8_t> ram;        // 0x380000-0x39FFFF work RAM
        uint16_t sysReg[0x10] = {};      // 0x480000-0x48001F: EEPROM, coin counters, sprite bank, IRQ5 enable
        uint16_t ccu[0x10] = {};         // 0x4C0000-0x4C001F: the K053252's (scanline and vblank polling)
        uint16_t k054321[0x10] = {};     // 0x580000-0x58001F: the sound interface (latches in the high bytes)
        uint8_t k054321Active = 0;       // K054321 offset 0: channel enables (bit 1 left, bit 0 right)
        uint8_t k054321Volume = 0;       // K054321's separate volume counter (reset by offset 2, raised by offset 3)
        uint16_t spriteCtrl[0x10] = {};    // 0x5C0010-0x5C001F and 0x640000-0x640007: the K055673's
        uint16_t rozCtrl[0x10] = {};       // 0x680000-0x68001F: the K053936's
        std::vector<uint8_t> spriteRam;    // 0x600000-0x601FFF, two banks (sysreg bit 7)
        std::vector<uint8_t> k055673Ram;   // K055673 internal sprite RAM (0x1000 bytes, filled by DMA)
        std::vector<uint8_t> psacRam;      // 0x6C0000-0x6CFFFF: the PSAC2's
        std::vector<uint8_t> lineRam;      // 0x700000-0x7007FF: the '936's line control
        std::vector<uint8_t> ttlRam;       // 0x740000-0x741FFF: the text plane's, two banks of 0x1000 words
        uint16_t soundIrq = 0;           // 0x540000: a write raises the Z80's interrupt 0
        uint8_t k539Regs[2][0x230] = {}; // the two K054539s' registers (at E000-E22F and E400-E62F)
        uint8_t k539LocalRam[2][0x1D0] = {}; // MAME maps E230-E3FF / E630-E7FF as RAM next to each chip
        uint8_t k539PosLatch[2][8][3] = {}; // start positions held until key-on when the chip is updating
        uint8_t k539Ram[2][0x8000] = {};  // the K054539's internal reverb RAM (32 KB per chip)
        uint64_t k539TimerAt[2] = {};    // when each K054539's timer next ticks (in Z80 cycles)
        uint64_t k539TimerPeriod[2] = {}; // ... and how often (0: not ticking)
        uint8_t k539TimerState[2] = {};  // ... its output, whose rising edges are the Z80's NMI
        uint16_t k539ReverbPos[2] = {};  // (audio phase: ring read position in k539Ram, not serialised:
                                         //  after a load it restarts at 0, ≤170 ms of tail phase only)
        uint8_t k539RomAddr[2] = {};     // reg 0x22e: the readback's bank (0x80 = the reverb RAM)
        uint32_t k539CurPtr[2] = {};     // reg 0x22d's advancing read/write pointer
        uint8_t soundCtrl = 0;           // 0xF800: the Z80 ROM bank and the K054539 NMI's enable
        bool int1Pending = false;         // K053252 INT1 pending
        bool int2Pending = false;         // K053252 INT2 pending
        uint8_t int1Line = 224;          // K053252 INT1 trigger scanline (from regs 0x0E/0x0F)
        uint8_t k053252RegA = 0;         // K053252 reg 0x0A (interrupt enable/control)
        K54539Ch k54539Ch[2][8];     // [chip][channel]
        std::vector<uint16_t> framebuffer;  // 512x264 pen indices (0-1023, or a palette group above) for TTL rendering
        std::vector<uint8_t> spritePri;     // 512x264, MAME's priority byte: low five bits 31 = a nearer sprite
                                            // took the pixel, bit 7 = a shadow is already on it
        std::vector<uint8_t> ttlRom;        // 247-a12 TTL tile ROM (0x20000 bytes)
        std::vector<uint8_t> rozGfx;        // 247a13 raw 4bpp tiles for the K053936 (0x200000 bytes)
        std::vector<uint8_t> spriteGfx;     // decoded K055673 tiles: 0x10000 tiles x 128 bytes (8 MB)
        bool clearTableNext = false;      // STUB: clear graphics command table next frame
        bool nmiClk = false;             // the K054539's timer output as last seen
        bool nmiLine = false;            // ... and the Z80's NMI line
        bool irq5Enable = false;         // (sysreg bit 10: the frame interrupt is IRQ5)
        bool singleScreen = false;       // (sysreg bit 12)
        int videoMuxBank = 0;            // (sysreg bit 7: which palette bank the picture reads)
        uint8_t rozRomBase = 0;          // (sysreg bits 7-4: the '936 ROM readback's base)
        // F2 presentation snapshots (not serialised): the ROZ line table, camera registers and
        // palette as the last drawn frame used them, and how that frame was composed
        std::vector<uint8_t> rozLineShown;
        uint16_t rozCtrlShown[0x10] = {};
        std::vector<uint8_t> rozPalShown;
        bool rozSnapValid = false;
        bool rozSnapSpritesFirst = false; // (title priority: court over sprites, not composited here)
        bool rozSnapComposite = false;    // (the drawn frame went through the FX compositor: wide 16:9)
        int rozSnapBank = 0;
        uint64_t rozSnapFrame = 0;
        std::vector<uint16_t> synthFb;     // scratch pen framebuffer for an interpolated court
        std::vector<uint16_t> synthRozSave; // the drawn frame's court pens, kept across a synthesis
        std::vector<uint8_t> rozPixShown;  // the drawn frame's court tilemap bank (the game rewrites
        std::vector<uint8_t> synthPixSave; // a strip of it during the frame, for the next one)
        // F3 presentation snapshots: the sprite list and control registers as drawn, and the
        // drawn frame's sprite layers kept across an interpolated re-render
        std::vector<uint8_t> sprShown;
        uint16_t sprCtrlShown[0x10] = {};
        std::vector<uint16_t> synthSprSavePens;
        std::vector<uint8_t> synthSprSaveZ, synthSprSaveShadow;
        std::vector<int16_t> synthSprSaveOwner; // (F4: which entry owns each drawn sprite pixel)
        std::vector<rungun_fx::SpriteBox> synthSprSaveBoxes;
        int ttlLeftTile[3] = {10, 2, 9};   // (F7: last valid wide-anchor band edges, in tiles)
        int ttlRightTile[3] = {42, 50, 42};
    } m_rg;

    // GX505 Type 4 (Run and Gun 2) board state
    struct GxType4 {
        // Main CPU (68EC020 @ 24 MHz) memory map
        std::vector<uint8_t> workRam;       // 0xC00000-0xC1FFFF (128 KB) + 0xF00000-0xF07FFF (32 KB)
        std::vector<uint8_t> spriteRam;     // 0xD20000-0xD23FFF (K053247)
        std::vector<uint8_t> tilemapRam;    // K056832 tile RAM: 17 pages of 0x1000 words (2 bytes each)
        unsigned k056832Page = 0;          // the page 0xDA0000-0xDA3FFF shows (register 0x19, MAME's change_rambank)
        std::vector<uint8_t> psacRam;       // 0xF00000-0xF07FFF (K053936 tilemap, 32 KB)
        std::vector<uint8_t> lineRam;       // 0xE60000 (K053936 line control, 4 KB)
        std::vector<uint8_t> d900Ram;       // 0xD90000-0xD97FFF (plain RAM on Type 4)
        std::vector<uint8_t> rozGfx;        // K053936 raw graphics (from ROM gfx3)

        // K056832 tilemap registers (0xD40000) and tile banks (0xD44000)
        uint16_t k056832Regs[0x20] = {};
        uint16_t k056832Banks[0x10] = {};

        // K053246/K055673 sprite registers (0xD48000) and sprite ROM readback (0xD4A000)
        uint16_t spriteCtrl[0x10] = {};
        uint16_t spriteRegs[0x10] = {};
        uint16_t spriteRegsDisplay[0x10] = {}; // latched at scanline 240 before IRQ1 overwrites for next frame
        // Snapshot de 12/13/14 de la linea 240 del periodo ANTERIOR (solo diagnostico SPRDBG; el render
        // ya no lo usa: ver spriteBankPendValid y ESTADO_ACTUAL.md, bloque lavanda 2026-12-21).
        uint16_t spriteRegsPrev[0x10] = {};
        // El juego aplica el banco de sprites con un frame de retraso: su rutina 0x203694 escribe
        // D4A018 <- C0377F y justo despues copia C0377E -> C0377F (contexto A, monitor izquierdo).
        // El listado ya subido a D20000 corresponde al banco pendiente (C0377E/C0377F), no al que
        // quedo aplicado un frame antes. Se marca valido en cuanto la CPU escribe esa palabra.
        bool spriteBankPendValid = false;

        // K053252 CCU (0xD4C000, 0xD4E000)
        uint16_t ccu[0x20] = {};
        bool int1Pending = false;
        bool int2Pending = false;
        uint8_t int1Line = 224;
        uint8_t ccuRegA = 0;

        // K055555 mixer (0xD50000) and K054338 alpha blender (0xD80000)
        uint16_t mixerRegs[0x80] = {}; // K055555 byte registers by word offset (0x00-0x2D used, up to D500FF)
        uint16_t alphaRegs[0x20] = {};

        // K056800 MIRAC (0xD52000 main, 0x400000 sound): the sound interface both CPUs talk through.
        // What the 68000 writes there is what the sound side reads (host_to_snd), and the other way round
        // (snd_to_host); register 7 of the host's page asks the sound CPU for an interrupt (IRQ1), which the
        // sound side takes or acknowledges through its own register 4.
        uint8_t miracHostToSnd[4] = {};
        uint8_t miracSndToHost[2] = {};
        bool miracIntEnabled = false;
        bool miracIntPending = false;

        // The sound 68000 (8 MHz, machine/gxsound): held in reset until the game lets it run (0xD58000)
        bool soundRunning = false;
        uint8_t soundCtrl = 0;              // 0xD58000: bit 6 lets the sound CPU run, bit 7 resets the chips
        uint64_t soundCycles = 0;           // where the sound CPU is in time (its own clock)
        uint64_t soundCyclesPerLine = 0;    // (8 MHz / the picture's lines a frame)

        // EEPROM 93C46 16-bit (0xD56000/0xD58000/0xD5A003)
        uint16_t eepromCtrl = 0;
        uint8_t wrport1_0 = 0;   // MAME's m_gx_wrport1_0 (0xD56000: EEPROM lines, coin counters)
        uint8_t wrport1_1 = 0;   // MAME's m_gx_wrport1_1 (0xD56002: the interrupt enables)
        uint8_t syncen = 0;     // MAME's m_gx_syncen (each IRQ asked for again after being enabled)
        uint16_t eepromData = 0;
        std::vector<uint8_t> eepromData93C46; // 128 x 16-bit = 256 bytes

        // DIP/Inputs (0xD5A000-0xD5E003)
        uint8_t dip[3] = {0xFF, 0xFF, 0xFF};
        uint16_t inputs[2] = {0xFFFF, 0xFF00}; // active-low inputs: idle = all ones; D5E000's bits 16-23
                                              // are not wired on this board (MAME's port returns them as 0)

        // Palettes (0xE80000 main, 0xEA0000 sub)
        std::vector<uint8_t> paletteMain;   // 0x2000 words
        std::vector<uint8_t> paletteSub;    // 0x2000 words

        // Frame flag (0xEC0000)
        uint16_t frameFlag = 0;

        // PSAC2 K053936 control (0xE00000, 0xE40000, 0xE60000)
        uint16_t rozCtrl[0x10] = {};
        uint8_t rozRomBase = 0;
        // E40000 byte: bit0 = sprite display bank, bit4 = PSAC2 tilemap bank (0x06/0x35 per frame).
        uint16_t psacBank = 0;
        // Bank select latched at line 240 before the CPU handler writes the next one (current monitor).
        uint16_t psacBankShown = 0;
        // Estado PSAC2 del periodo ANTERIOR (latch en el limite de frame, mismo patron que
        // spriteRegsPrev): el juego programa una config de K053936 distinta por monitor y
        // alterna cada frame; el render presentado ocurre un periodo despues de la
        // programacion de su monitor, cuando la viva ya es la del otro (medido en la demo:
        // impares ctrl 1718/C120 lr 699FEB66, pares 2198/D588 lr 4AEB9B3E; el render con la
        // viva saca el suelo girado 45 grados en la vista cercana de la demo).
        std::vector<uint8_t> lineRamShown;  // lineRam tal como estaba al terminar el periodo previo
        uint16_t rozCtrlShown[0x10] = {};
        // K055555 tal como estaba en la linea 240 del periodo visible; el handler VBlank escribe
        // los valores del monitor siguiente antes de que se llame al render de fin de frame.
        uint16_t mixerRegsShown[0x80] = {};
        std::vector<uint8_t> psacRamShown;  // tilemap F00000 del periodo previo (blindaje extra)
        std::vector<uint8_t> hudMask;       // (16:9 HUD pixels of the last picture, for the presentation; see Gx4HudMask)
        std::vector<int8_t> tilePenCache;   // (16:9 full-art screen test: per-tile "has any opaque pen" cache, lazily filled)

        // Sound CPU (68000 @ 8 MHz) - separate address space
        std::vector<uint8_t> soundRam;      // 0x100000-0x10FFFF (64 KB)
        std::vector<uint8_t> soundProgram;  // from ROM (0x000000-0x03FFFF)

        // 2x K054539 (0x200000, masks ff00/00ff)
        uint8_t k539Regs[2][0x230] = {};
        uint8_t k539LocalRam[2][0x1D0] = {};
        uint8_t k539PosLatch[2][8][3] = {};
        uint8_t k539Ram[2][0x8000] = {};
        uint64_t k539TimerAt[2] = {};
        uint64_t k539TimerPeriod[2] = {};
        uint8_t k539TimerState[2] = {};
        uint8_t k539RomAddr[2] = {};
        uint32_t k539CurPtr[2] = {};
        uint16_t k539ReverbPos[2] = {};
        K54539Ch k54539Ch[2][8];

        // K054539 chip 1's timer output asks for IRQ2 on the sound 68000 (MAME's k054539_irq_gen): the register
        // 0x22F bit 5 switches the square wave on, and the DASP control word's bit 0 gates the interrupt.
        bool k539TimerOutput = false;
        uint8_t k539IrqLevel = 0;      // last level handed to irq_gen (MAME's m_sound_intck)
        bool k539IntPending = false;

        // TMS57002 DASP (0x300001 data, 0x500000 status/control). The host side is MAME's
        // tms57002_device: a status word on read (dready bit 2, pc0 bit 1, empty bit 0) and a
        // control word on write (bit 2 pload, bit 3 cload, bit 4 reset release, bit 0 the
        // K054539 interrupt gate). The DSP core itself is Tms57002 (tms57002.cpp).
        uint8_t daspControl = 0;   // last control word written (0x500001)
        std::vector<uint8_t> daspRam;   // its 20-bit data space (0x40000 bytes of RAM)
        std::unique_ptr<Tms57002> dasp;
        uint64_t daspRanFor = 0;   // sound cycles already handed to the DSP (12 MHz against 8)

        // Protection FPGA K002204 (0xCC0000-0xCC0007)
        uint32_t protOpcode = 0xFFFFFFFF;
        uint16_t protParam = 0;
        uint16_t protClk = 0;
        bool irq4Pending = false;
        bool irq4Enabled = false;

        // Object DMA (MAME's dmastart_callback/dmaend_callback): at scanline 240 the board starts a transfer whose
        // end, some 288/384 us later, drops the busy flag and asks for IRQ3 (the "object DMA end" interrupt).
        bool int3Pending = false;   // IRQ3 asked for at the transfer's end (HOLD_LINE in MAME: one ack clears it)
        bool dmaActive = false;
        uint64_t dmaEndCycle = 0;   // when the transfer ends, in the main CPU's cycles
        uint8_t rdport1_3 = 0;      // MAME's m_gx_rdport1_3: the status byte read at 0xD5A003 (0xFC at reset)
        uint8_t wrport2 = 0;        // MAME's m_gx_wrport2 (0xD58001's write): bit 0 picks the DMA timing

        // Frame timing
        uint64_t frame = 0;
        int scanline = 0;

        // Debug framebuffer (minimal for F1)
        std::vector<uint32_t> framebuffer;
    } m_gx4;

    uint16_t ReadGxType4(uint32_t address);
    void WriteGxType4(uint32_t address, uint16_t value, uint16_t mask);
    void ResetGxType4();
    void SerializeGxType4(Archive &ar);

    void GxType4VBlank();
    void GxType4DrawPsacTo(uint32_t* dst, int dstW, int dx, const uint16_t* ctrl,
                           const uint8_t* lr, size_t lrSize, const uint8_t* psacRam,
                           size_t psacRamSize, bool logIt);
    void GxType4EndSpriteDma();
    void GxType4ScreenUpdate(); // left screen (presented) from the K056832 layers + main palette
    void GxType4RunSound(int cycles);
    void GxType4GenerateK054539Audio();
    uint8_t ReadK054539Reg(const uint8_t regs[0x230], const uint8_t ram[0x8000], uint8_t romAddr,
                           uint32_t &curPtr, unsigned off);
    void WriteK054539Reg(uint8_t regs[0x230], uint8_t posLatch[8][3], uint8_t ram[0x8000],
                         uint8_t &romAddr, uint32_t &curPtr, unsigned off, uint8_t value, bool &latchedPosition);
    void SynthesizeK054539(uint64_t targetSamples, uint8_t k539Regs[2][0x230], uint8_t k539Ram[2][0x8000],
                           uint16_t k539ReverbPos[2], K54539Ch chState[2][8], double chip1Gain,
                           double masterGain, bool leftEn, bool rightEn, Tms57002 *dasp = nullptr);

    uint16_t ReadRungun(uint32_t address);
    void WriteRungun(uint32_t address, uint16_t value, uint16_t mask);
    void ResetRungun();
    void SerializeRungun(Archive &ar);

    void RunLine();
    void RungunVBlank();
    void RenderTTL();
    void AnchorTtlWide(); // (16:9: TTL corner graphics and replay frame to the picture's edges)
    void RenderSprites();
    void RenderROZ();
    void ScreenUpdate();
    void GenerateK054539Audio();
    void GenerateK054539AudioTo(uint64_t targetSamples);
    uint64_t K054539SampleTarget() const;
    void DrawPanelApart(int row, uint32_t *out, const std::function<void(uint32_t *)> &draw);
    int LineCycles() const;
    const bool m_cps1;          // (RomSet::board)
    const bool m_rungun;        // (Run&Gun's board: its own map and chips below, in the CPS-B register page)
    const bool m_gxtype4;       // (GX505 Type 4: Run and Gun 2)
    const int m_cyclesPerLine;  // the 68000's
    uint16_t ReadCps1(uint32_t address);
    void WriteCps1(uint32_t address, uint16_t value, uint16_t mask);
    uint32_t LineDma();
    bool boardTiming = false;
    bool m_palettePending = false; // (the game has set the palette's base: the DMA copies it at the next line)
    void RunSound(int cycles);
    void RunK054539Timer(int chip);
    struct ChipWrite {
        uint8_t reg;
        uint16_t data;
        uint16_t pc;
        uint32_t gap; // Z80 cycles since the write before, or since the piece of work began
    };
    // (SoundSide::Driver) the driver's writes wait here for their time: each as long after the one before as
    // the Z80 would have been, and no more than one a sample
    std::vector<ChipWrite> m_chipQueue;
    uint64_t m_chipNext = 0, m_chipLast = 0; // when the first in the queue is due; when the last write was made
    uint64_t m_z80Mark = 0;                  // (SoundSide::Check) when the Z80 last wrote, or began a piece of work
    std::vector<ChipWrite> m_z80Writes, m_driverWrites; // (SoundSide::Check) not yet compared
    std::vector<ChipWrite> m_soundHistory;              // ... the last few that were
    uint16_t m_chipLatch = 0;
    bool m_driverInterrupt = false; // (SoundSide::Driver) raised and not yet taken
    void CompareSound();
    struct GapStat {
        uint64_t count = 0, z80 = 0, driver = 0;
    };
    std::unique_ptr<std::map<uint16_t, GapStat>> m_gapStats;
    void UpdateInterruptLevel();
    uint16_t ReadRegister(uint32_t address);
    void WriteRegister(uint32_t address, uint16_t value, uint16_t mask);
    uint16_t Input(int port) const;

public:
    // GX Type 4's sound side: what the 8 MHz 68000 (machine/m68k.h) is connected to, per MAME's gxsndmap
    // (konamigx.cpp): its program at 0, 64 KB of RAM at 0x100000, the two K054539s' register pages at
    // 0x200000 (one in each byte lane), the DASP at 0x300001 and 0x500000, the K056800's other side at
    // 0x400000, and 0x580000 written and never read ('NRES').
    class Sound68kBus final : public M68KBus {
    public:
        explicit Sound68kBus(Machine &m) : machine(m) {}
        uint8_t Read8(uint32_t address) override;
        uint16_t Read16(uint32_t address) override;
        void Write8(uint32_t address, uint8_t value) override;
        void Write16(uint32_t address, uint16_t value) override;
        uint16_t Fetch16(uint32_t address) override {
            return Read16(address); // (no cipher on this board)
        }

    private:
        Machine &machine;
        uint16_t Read(uint32_t address);
        void Write(uint32_t address, uint16_t value, uint16_t mask);
    };
    std::unique_ptr<Sound68kBus> sound68kBus;
    std::unique_ptr<M68K> sound68k;
    void ResetSound68k();
    void RunSound68k(uint64_t cycles);
    // K054539 register writes that have behaviour beyond storing the byte (the chip-1 timer, regs 0x227/0x22F)
    void GxType4K054539Write(unsigned chip, unsigned reg, uint8_t value);
    // The K054539 timer toggle and the IRQ2 gate it feeds (MAME's k054539_irq_gen)
    void GxType4K054539Timer();
    // Settles the sound 68000's interrupt input from the two sources that share it (MIRAC IRQ1, K054539 IRQ2)
    void UpdateSoundInterrupts();
    // The TMS57002's host interface, as MAME's tms57002_device exposes it (no DSP program is run)
    void DaspControlWrite(uint8_t value);
    void DaspDataWrite(uint8_t value);
    uint8_t DaspDataRead();
    uint8_t DaspStatusRead();
    // The K056832 tile RAM page the 0xDA0000 window shows (MAME's change_rambank)
    void UpdateK056832Page();
    // The main 68000's interrupt inputs, settled to the highest line pending (CCU INT1 is level 1,
    // CCU INT2 level 2, the K002204 level 4 - separate lines in MAME, one input here)
    void UpdateMainInterrupts();
    // The DSP's 20-bit data space (MAME's gxtmsmap: 0x00000-0x3ffff of RAM on this board)
    uint8_t DataRead(uint32_t address) override;
    void DataWrite(uint32_t address, uint8_t value) override;
    // The K056800 as the main CPU (host) sees it
    uint16_t MiracHostRead(uint32_t address);
    void MiracHostWrite(uint32_t address, uint16_t value);
    // ... and as the sound CPU sees it
    uint16_t MiracSoundRead(uint32_t address);
    void MiracSoundWrite(uint32_t address, uint16_t value);
};

} // namespace cps2recomp
