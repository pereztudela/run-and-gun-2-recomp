// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// The game's ROM set: the files of an arcade ROM collection's set, read from a folder (or later a zip),
// checked against the checksums in game.cfg, and laid out the way the board's chips see them.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cps2recomp {

// Which board the game is on. A CPS-2 unless the game's game.cfg says `board = cps1` (with `pairs=N` after it when
// the program starts with N pairs of byte-wide files) (a CPS-1 with QSound, the
// "CPS-1.5": a 12 MHz 68000 with an unenciphered program, the objects in the video memory, the Z80's program
// enciphered with Kabuki). A CPS-1's CPS-B chip has its registers where the game's chip has them (game.cfg's
// `cps_b`, the byte offsets as MAME's table of the chips has them: layer control, the four priority masks, palette
// control, then the bits of the layer control that switch scroll screens 1-3 on; then, for a chip with one, its ID
// register's offset and value). The CPS-2's are the defaults.
// `board = cps1-classic` (`pairs=N` too) is a CPS-1 with no QSound (Street Fighter II's): its Z80's program is not enciphered, and
// its Z80 drives the YM2151 and OKI MSM6295 through machine/cps1_sound.cpp.
// A CPS-1's graphics mapper (the PAL that maps each kind of tile's numbers to the graphics ROMs: game.cfg's
// `gfx_map`, as MAME's tables have them): the banks' sizes, then ranges of a kind's tile numbers (in 64-byte units:
// an 8-pixel tile's number, a 16-pixel one's times 2, a 32-pixel one's times 8) and the bank they are in. With none,
// tile numbers are where the ROMs have them (Cadillacs and Dinosaurs).
struct GfxRange {
    enum : uint8_t { kObjects = 1, kScroll1 = 2, kScroll2 = 4, kScroll3 = 8 };
    uint8_t kinds = 0;
    uint32_t start = 0, end = 0;
    unsigned bank = 0;
};

struct Board {
    bool cps1 = false;
    // board = cps1-rungun: Konami's Run&Gun board (GX247): a 16 MHz 68000 plus a Z80, with K053936 rotate/zoom,
    // K055673 sprites, K053252 CRTC, a TTL text plane and two K054539 sound chips. Handled like a CPS-1 for the
    // CPU side (unenciphered program, no QSound) but with its own map and chips below the register page.
    bool rungun = false;
    // board = gxtype4: Konami GX505 Type 4 (Run and Gun 2): 24 MHz 68EC020 + 8 MHz 68000 sound,
    // K056832 tilemaps 8bpp, K055673 sprites GX6 5-8bpp, K055555/K054338 mixer/alpha, K053936 PSAC2,
    // K053252 CCU, K056800 MIRAC, TMS57002 DASP, 2x K054539, EEPROM 93C46 16-bit, FPGA K002204 protection.
    bool gxtype4 = false;
    bool qsound = true; // (false: classic CPS-1's YM2151/OKI sound)
    uint8_t layerControl = 0x26;
    uint8_t priority[4] = {0x28, 0x2A, 0x2C, 0x2E};
    uint8_t paletteControl = 0x30;
    uint8_t enable[3] = {0x02, 0x04, 0x08};
    // Pairs of files the program list starts with, each the even bytes then the odd ones of the same words (MAME's
    // ROM_LOAD16_BYTE: game.cfg's `board = cps1 pairs=N`); the rest of the list whole words as usual
    int programPairs = 0;
    // The chip's ID register, which some games check as they start (MAME's first two values for the chip: the
    // register's offset and what it reads; 0: none): two more values after cps_b's nine
    uint8_t idRegister = 0;
    uint16_t idValue = 0;
    // Where the chip's 16 x 16 multiplier has the two factors and the two halves of the product (byte offsets in its
    // registers, MAME's mult_factor1/2 and mult_result_lo/hi): game.cfg's `cps_b_multiply`, or the default chip's
    // (CPS_B_21_DEF: 00 02 04 06). The chip the "3-in-1" boards have (CPS_B_21_BT1) has them at 0E 0C 0A 08, and
    // Three Wonders checks the product as its games start, so a board with the default's offsets never gets past it.
    uint8_t multFactor[2] = {0x00, 0x02};
    uint8_t multResult[2] = {0x04, 0x06};
    uint32_t gfxBanks[4] = {};
    std::vector<GfxRange> gfxMap;
    // (a CPS-1) its 68000's clock in MHz, 10 or 12 (game.cfg's cpu_clock), and its three banks of DIP switches, A, B
    // and C (game.cfg's dip; a bit 1: the switch off)
    int cpuClock = 12;
    uint8_t dip[3] = {0xFF, 0xFF, 0xFF};
};
// The graphics mapper as a table, for drawing a tile at a time (the picture from the records, video/native_render.cpp,
// and the GPU's, video/shaders/layers.frag; video.cpp reads Board::gfxMap itself): for each kind (0 the objects, 1-3
// the scroll screens) and each kStep of its units, where the graphics have them: unit = base + (unit & mask), base -1
// not drawn. A map whose ranges are not whole steps makes none (`on` false; Gfx's ranges are 0x1000s and more).
struct GfxTable {
    static constexpr uint32_t kStep = 0x100, kEntries = 0x400; // (units 0-3FFFF)
    bool on = false;
    int32_t base[4][kEntries] = {};
    uint32_t mask[4][kEntries] = {};
    int64_t Map(int kind, uint32_t unit) const {
        const uint32_t entry = unit / kStep;
        if (entry >= kEntries || base[kind][entry] < 0) {
            return -1;
        }
        return static_cast<int64_t>(base[kind][entry]) + (unit & mask[kind][entry]);
    }
};
bool MakeGfxTable(const Board &board, GfxTable &table);

// game.cfg's `gfx_map`: the banks' sizes (hex, up to four), "|", then kind:start-end:bank for each range, the kind
// one of objects, scroll1, scroll2, scroll3 (hex). "": none. False if it cannot be read.
bool ParseGfxMap(const char *text, Board &board);

struct RomSet {
    // The 68000's ROM, as bytes in the order the CPU sees them: as it is on the chips (what a data read
    // gives), and deciphered (what a program read gives)
    std::vector<uint8_t> program;
    std::vector<uint8_t> opcodes;
    // Graphics: 16x16 tiles of 128 bytes each (see video/tiles.h for the layout)
    std::vector<uint8_t> graphics;
    // The Z80's ROM: the files one after the other. The first 0x8000 bytes are always mapped;
    // bank n is at 0x8000 + n * 0x4000.
    std::vector<uint8_t> soundProgram;
    // The QSound chip's samples: signed bytes
    std::vector<uint8_t> samples;

    // Run&Gun (Konami GX247) maps its text, zoom and sprite graphics outside the CPS-2 graphics space, so they are
    // kept here as raw ROM data rather than shuffled into `graphics`. Loaded with the set (folder or zip), like the
    // program and samples, so the board never depends on the process's working directory.
    std::vector<uint8_t> rungunTtl;    // 247-a12, the TTL text plane's tiles
    std::vector<uint8_t> rungunZoom;   // 247a13, the K053936's raw graphics
    std::vector<uint8_t> rungunSprites; // a11/a08/a09/a10 interleaved as the K055673 sees them

    // GX505 Type 4 (Run and Gun 2) graphics: K056832 tiles (8bpp, 48-word), K055673 sprites (GX6 5-8bpp, 48-word),
    // K053936 PSAC2 (gfx3). Loaded as raw ROM data.
    std::vector<uint8_t> gxtype4Tiles;    // K056832 tilemap graphics
    std::vector<uint8_t> gxtype4Sprites;  // K055673 sprite graphics
    std::vector<uint8_t> gxtype4Psac;     // K053936 PSAC2 graphics (gfx3)

    // Which set it is (RomList::set, or one of its others: its set, and the name ROM collections give it; "" for the
    // set's own)
    std::string set, name;

    uint32_t key[2] = {};     // the board's 64-bit key
    uint32_t encryptedEnd = 0; // program below this address is enciphered

    Board board;
    // (a CPS-1 with Kabuki: the sound program's first 0x8000 bytes as the Z80's opcode reads see them; soundProgram
    // has them as its other reads do. Empty: the program is not enciphered.)
    std::vector<uint8_t> soundOpcodes;
};

// One file of the set and its CRC32
struct RomFile {
    std::string name;
    uint32_t crc = 0;
    // (program) its 16-bit words are high byte first, as the 68000 reads them ("name:crc/be"; without it, low byte
    // first)
    bool highFirst = false;
    // Files whose bytes are interleaved, written "a:crc+b:crc...": in the program, a pair whose first gives the even
    // bytes and second the odd; in the graphics, eight files that each give one byte of the 64-bit words. Empty: one
    // file, this one.
    std::vector<RomFile> parts;
};
// The set's files by part, from game.cfg's lists ("name:crc name:crc ...")
struct RomList {
    std::vector<RomFile> program, graphics, soundProgram, samples, key;
    // The set's name in ROM collections, and its parent set's (collections often keep the files a set
    // shares with its parent only in the parent's zip)
    std::string set, parent;
    // Other sets of the same game the port plays as well (game.cfg's other_set: another region, whose program
    // is the same code, with the region in the header or in one instruction): their own program files and key,
    // the rest the set's. Read when the set's own program is not there.
    struct Other {
        std::string set, name;
        std::vector<RomFile> program, key;
    };
    std::vector<Other> others;
    // Where the first graphics file sits in the graphics space (a list that starts "@800000": boards with
    // few graphics ROMs have them in the last sockets, and the game's tile numbers count from the first)
    size_t graphicsBase = 0;
    Board board;
};
// (board, cpsB: game.cfg's `board` and `cps_b`, or ""; others: its other_set, "set | name | program | key" with
// " || " between two)
RomList ParseRomList(const char *program, const char *graphics, const char *soundProgram, const char *samples,
                     const char *key, const char *set = "", const char *parent = "", const char *board = "", const char *cpsB = "",
                     const char *others = "");

// Reads the set from `path`: a folder of its files, or a zip (<set>.zip; files not in it are looked for in
// the parent's and the set's zips beside it, and a folder's files can be in such zips inside it). Files in
// zips are found by checksum, whatever they are called. Nothing is written or changed. Where the set's own
// program is not there, each of its others' is tried (RomSet::set says which was read).
// False with a message if a file is missing or is not the one expected.
bool LoadRomSet(const std::string &path, const RomList &list, RomSet &set, std::string &error);

// Reads one named file (such as a set's factory NVRAM) from the same set path LoadRomSet takes: a folder or a zip.
// False if the path is not one of those or the file is not in it.
bool ReadSetFile(const std::string &path, const std::string &name, std::vector<uint8_t> &data);

} // namespace cps2recomp
