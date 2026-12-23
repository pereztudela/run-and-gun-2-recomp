// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.

#include "romset.h"

#include "kabuki.h"

#include "cps2crypt.h"

#include <zlib.h>

#include <algorithm>
#include <filesystem>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace cps2recomp {

namespace {
    // A path given as UTF-8 text, as every path here is (the launcher's, and the game's from its command line). Windows
    // reads a narrow path in the system's code page instead, so a folder named with an accent (é, ã, ç) is opened by
    // its wide name there (#223).
    std::filesystem::path PathOf(const std::string &text) {
#ifdef __cpp_char8_t
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
#else
        return std::filesystem::u8path(text);
#endif
    }
    FILE *OpenRead(const std::string &path) {
#ifdef _WIN32
        return _wfopen(PathOf(path).wstring().c_str(), L"rb");
#else
        return fopen(path.c_str(), "rb");
#endif
    }

    RomFile ParseFile(const std::string &item) {
        const size_t colon = item.find(':');
        RomFile file;
        file.name = item.substr(0, colon);
        if (colon != std::string::npos) {
            char *end;
            file.crc = static_cast<uint32_t>(strtoul(item.c_str() + colon + 1, &end, 16));
            file.highFirst = strcmp(end, "/be") == 0;
        }
        return file;
    }

    // "name:crc name:crc ...", where a word may join several files with '+' (RomFile::parts)
    std::vector<RomFile> ParseFiles(const char *text) {
        std::vector<RomFile> files;
        std::istringstream in(text);
        std::string item;
        while (in >> item) {
            if (item.find('+') == std::string::npos) {
                files.push_back(ParseFile(item));
                continue;
            }
            RomFile joined;
            for (size_t at = 0; at <= item.size();) {
                const size_t plus = std::min(item.find('+', at), item.size());
                joined.parts.push_back(ParseFile(item.substr(at, plus - at)));
                at = plus + 1;
            }
            joined.name = joined.parts[0].name;
            files.push_back(joined);
        }
        return files;
    }

    bool ReadWhole(const std::string &path, std::vector<uint8_t> &data) {
        FILE *f = OpenRead(path);
        if (!f) {
            return false;
        }
        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        data.resize(size > 0 ? static_cast<size_t>(size) : 0);
        const size_t got = fread(data.data(), 1, data.size(), f);
        fclose(f);
        return got == data.size();
    }

    // A zip file: its list of files, and one of them unpacked
    struct Zip {
        struct Entry {
            std::string name;
            uint32_t crc = 0, packed = 0, size = 0, offset = 0;
            uint16_t method = 0;
        };
        std::string path;
        std::vector<Entry> entries;

        static uint32_t Le32(const uint8_t *p) {
            return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }
        static uint16_t Le16(const uint8_t *p) {
            return static_cast<uint16_t>(p[0] | (p[1] << 8));
        }
        bool Open(const std::string &file) {
            path = file;
            FILE *f = OpenRead(file);
            if (!f) {
                return false;
            }
            // The directory is at the end, after a record that says where
            fseek(f, 0, SEEK_END);
            const long size = ftell(f);
            const long tailSize = std::min<long>(size, 65536 + 22);
            std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
            fseek(f, size - tailSize, SEEK_SET);
            bool ok = fread(tail.data(), 1, tail.size(), f) == tail.size();
            long end = -1;
            for (long at = tailSize - 22; ok && at >= 0; at--) {
                if (Le32(&tail[at]) == 0x06054B50) {
                    end = at;
                    break;
                }
            }
            if (end < 0) {
                fclose(f);
                return false;
            }
            const uint32_t count = Le16(&tail[end + 10]), dirSize = Le32(&tail[end + 12]), dirAt = Le32(&tail[end + 16]);
            std::vector<uint8_t> dir(dirSize);
            fseek(f, dirAt, SEEK_SET);
            ok = fread(dir.data(), 1, dir.size(), f) == dir.size();
            fclose(f);
            size_t at = 0;
            for (uint32_t n = 0; ok && n < count && at + 46 <= dir.size() && Le32(&dir[at]) == 0x02014B50; n++) {
                Entry e;
                e.method = Le16(&dir[at + 10]);
                e.crc = Le32(&dir[at + 16]);
                e.packed = Le32(&dir[at + 20]);
                e.size = Le32(&dir[at + 24]);
                e.offset = Le32(&dir[at + 42]);
                const size_t nameLen = Le16(&dir[at + 28]);
                if (at + 46 + nameLen > dir.size()) {
                    break;
                }
                e.name.assign(reinterpret_cast<const char *>(&dir[at + 46]), nameLen);
                entries.push_back(e);
                at += 46 + nameLen + Le16(&dir[at + 30]) + Le16(&dir[at + 32]);
            }
            return ok;
        }
        bool Read(const Entry &e, std::vector<uint8_t> &data) const {
            FILE *f = OpenRead(path);
            if (!f) {
                return false;
            }
            uint8_t local[30];
            fseek(f, e.offset, SEEK_SET);
            bool ok = fread(local, 1, 30, f) == 30 && Le32(local) == 0x04034B50;
            std::vector<uint8_t> packed(e.packed);
            if (ok) {
                fseek(f, e.offset + 30 + Le16(&local[26]) + Le16(&local[28]), SEEK_SET);
                ok = fread(packed.data(), 1, packed.size(), f) == packed.size();
            }
            fclose(f);
            if (!ok) {
                return false;
            }
            if (e.method == 0) {
                data = std::move(packed);
                return data.size() == e.size;
            }
            if (e.method != 8) {
                return false;
            }
            data.resize(e.size);
            z_stream z = {};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
                return false;
            }
            z.next_in = packed.data();
            z.avail_in = static_cast<uInt>(packed.size());
            z.next_out = data.data();
            z.avail_out = static_cast<uInt>(data.size());
            const int result = inflate(&z, Z_FINISH);
            inflateEnd(&z);
            return result == Z_STREAM_END && z.total_out == e.size;
        }
    };

    // Reads one named file from a set path (a folder of loose files, or a zip). Zip entries are matched by their
    // file name, since the port already found the set itself by its program's checksum.
    bool ReadSetFileImpl(const std::string &path, const std::string &name, std::vector<uint8_t> &data) {
        std::error_code ec;
        const std::filesystem::file_status info = std::filesystem::status(PathOf(path), ec);
        if (!ec && std::filesystem::exists(info) && std::filesystem::is_directory(info)) {
            return ReadWhole(path + "/" + name, data);
        }
        Zip zip;
        if (!zip.Open(path)) {
            return false;
        }
        for (const Zip::Entry &e : zip.entries) {
            const size_t slash = e.name.find_last_of('/');
            const std::string base = slash == std::string::npos ? e.name : e.name.substr(slash + 1);
            if (base == name) {
                return zip.Read(e, data);
            }
        }
        return false;
    }

    // Where the set's files are looked for: zips first (by checksum), then loose files in a folder (by name)
    struct Places {
        std::vector<Zip> zips;
        std::string folder;
    };

    bool ReadFile(const Places &places, const RomFile &file, std::vector<uint8_t> &data, std::string &error) {
        for (const Zip &zip : places.zips) {
            for (const Zip::Entry &e : zip.entries) {
                const size_t slash = e.name.find_last_of('/');
                const std::string base = slash == std::string::npos ? e.name : e.name.substr(slash + 1);
                if (file.crc ? e.crc == file.crc : base == file.name) {
                    if (zip.Read(e, data) &&
                        (!file.crc || static_cast<uint32_t>(crc32(0, data.data(), static_cast<uInt>(data.size()))) == file.crc)) {
                        return true;
                    }
                    error = "could not unpack " + e.name + " from " + zip.path;
                    return false;
                }
            }
        }
        if (places.folder.empty()) {
            char crc[16];
            snprintf(crc, sizeof(crc), "%08x", file.crc);
            error = "the set has no " + file.name + (file.crc ? std::string(" (CRC32 ") + crc + ")" : std::string()) +
                    " (it may be in the parent set's zip, which should be beside this one)";
            return false;
        }
        const std::string path = places.folder + "/" + file.name;
        if (!ReadWhole(path, data)) {
            error = "missing file: " + path;
            return false;
        }
        const uint32_t crc = static_cast<uint32_t>(crc32(0, data.data(), static_cast<uInt>(data.size())));
        if (file.crc && crc != file.crc) {
            char text[160];
            snprintf(text, sizeof(text), "%s is not the file this port is made from (CRC32 %08x, expected %08x)",
                     file.name.c_str(), crc, file.crc);
            error = text;
            return false;
        }
        return true;
    }

    // The graphics ROMs' address lines are wired in a shuffled order; this undoes it for one bank
    // (the same recursive swap as MAME's cps2 driver)
    void Unshuffle(uint64_t *buf, size_t len) {
        if (len == 2) {
            return;
        }
        len /= 2;
        Unshuffle(buf, len);
        Unshuffle(buf + len, len);
        for (size_t i = 0; i < len / 2; i++) {
            const uint64_t t = buf[len / 2 + i];
            buf[len / 2 + i] = buf[len + i];
            buf[len + i] = t;
        }
    }

    // The key file: ten 16-bit words, bit-reversed and rotated (as MAME reads it)
    bool DecodeKey(const std::vector<uint8_t> &file, RomSet &set) {
        if (file.size() < 20) {
            return false;
        }
        uint16_t decoded[10] = {};
        for (int b = 0; b < 10 * 16; b++) {
            const int bit = (317 - b) % 160;
            if ((file[bit / 8] >> ((bit ^ 7) % 8)) & 1) {
                decoded[b / 16] |= (0x8000 >> (b % 16));
            }
        }
        set.key[0] = (static_cast<uint32_t>(decoded[0]) << 16) | decoded[1];
        set.key[1] = (static_cast<uint32_t>(decoded[2]) << 16) | decoded[3];
        set.encryptedEnd = (((~decoded[9] & 0x3FFu) << 14) | 0x3FFF) + 1;
        return true;
    }
} // namespace

bool MakeGfxTable(const Board &board, GfxTable &table) {
    table.on = false;
    if (board.gfxMap.empty()) {
        return true;
    }
    for (const GfxRange &range : board.gfxMap) {
        if (range.start % GfxTable::kStep || (range.end + 1) % GfxTable::kStep || range.end / GfxTable::kStep >= GfxTable::kEntries) {
            return false;
        }
    }
    static const uint8_t kKinds[4] = {GfxRange::kObjects, GfxRange::kScroll1, GfxRange::kScroll2, GfxRange::kScroll3};
    for (int kind = 0; kind < 4; kind++) {
        for (uint32_t entry = 0; entry < GfxTable::kEntries; entry++) {
            table.base[kind][entry] = -1;
            table.mask[kind][entry] = 0;
            const uint32_t unit = entry * GfxTable::kStep;
            // (the first range that has it, as the board model's MapTile takes it)
            for (const GfxRange &range : board.gfxMap) {
                if ((range.kinds & kKinds[kind]) && unit >= range.start && unit <= range.end) {
                    uint32_t base = 0;
                    for (unsigned b = 0; b < range.bank; b++) {
                        base += board.gfxBanks[b];
                    }
                    table.base[kind][entry] = static_cast<int32_t>(base);
                    table.mask[kind][entry] = board.gfxBanks[range.bank] - 1;
                    break;
                }
            }
        }
    }
    table.on = true;
    return true;
}

bool ParseGfxMap(const char *text, Board &board) {
    board.gfxMap.clear();
    std::fill(std::begin(board.gfxBanks), std::end(board.gfxBanks), 0u);
    std::istringstream words(text);
    std::string word;
    unsigned banks = 0;
    while (words >> word && word != "|") {
        if (banks == 4) {
            return false;
        }
        board.gfxBanks[banks++] = static_cast<uint32_t>(strtoul(word.c_str(), nullptr, 16));
    }
    while (words >> word) {
        GfxRange range;
        unsigned long start, end, bank;
        char kind[16];
        if (sscanf(word.c_str(), "%15[a-z0-9]:%lx-%lx:%lu", kind, &start, &end, &bank) != 4 || bank >= banks || end < start) {
            return false;
        }
        const std::string name = kind;
        range.kinds = name == "objects" ? GfxRange::kObjects
                      : name == "scroll1" ? GfxRange::kScroll1
                      : name == "scroll2" ? GfxRange::kScroll2
                      : name == "scroll3" ? GfxRange::kScroll3
                                          : 0;
        if (!range.kinds) {
            return false;
        }
        range.start = static_cast<uint32_t>(start);
        range.end = static_cast<uint32_t>(end);
        range.bank = static_cast<unsigned>(bank);
        board.gfxMap.push_back(range);
    }
    return true;
}

RomList ParseRomList(const char *program, const char *graphics, const char *soundProgram, const char *samples,
                     const char *key, const char *set, const char *parent, const char *board, const char *cpsB, const char *others) {
    RomList list;
    {
        // ("cps1", or "cps1-classic": a CPS-1 with no QSound; and "pairs=N" after it: Board::programPairs)
        // "gxtype4": Konami GX505 Type 4 (Run and Gun 2)
        std::istringstream words(board);
        std::string word;
        words >> word;
        list.board.rungun = word == "cps1-rungun";
        list.board.gxtype4 = word == "gxtype4";
        list.board.cps1 = word == "cps1" || word == "cps1-classic";
        list.board.qsound = word != "cps1-classic";
        while (words >> word) {
            if (word.rfind("pairs=", 0) == 0) {
                list.board.programPairs = atoi(word.c_str() + 6);
            }
        }
    }
    if (list.board.cps1 || list.board.rungun) {
        // (cps_b: layer control, four priority masks, palette control, three enable bits; hex bytes; and, for a chip
        // with an ID register, its offset and value)
        unsigned values[11];
        int count = 0;
        for (const char *at = cpsB; *at && count < 11;) {
            char *end;
            const unsigned long value = strtoul(at, &end, 16);
            if (end == at) {
                break;
            }
            values[count++] = static_cast<unsigned>(value);
            at = end;
        }
        if (count == 11) {
            list.board.idRegister = static_cast<uint8_t>(values[9]);
            list.board.idValue = static_cast<uint16_t>(values[10]);
        }
        if (count >= 9) {
            list.board.layerControl = static_cast<uint8_t>(values[0]);
            for (int n = 0; n < 4; n++) {
                list.board.priority[n] = static_cast<uint8_t>(values[1 + n]);
            }
            list.board.paletteControl = static_cast<uint8_t>(values[5]);
            for (int n = 0; n < 3; n++) {
                list.board.enable[n] = static_cast<uint8_t>(values[6 + n]);
            }
        }
    }
    list.set = set;
    list.parent = parent;
    list.program = ParseFiles(program);
    if (graphics[0] == '@') {
        char *end;
        list.graphicsBase = strtoul(graphics + 1, &end, 16);
        graphics = end;
    }
    list.graphics = ParseFiles(graphics);
    list.soundProgram = ParseFiles(soundProgram);
    list.samples = ParseFiles(samples);
    list.key = ParseFiles(key);
    // (others: "set | name | program | key", " || " between two)
    const std::string all = others ? others : "";
    for (size_t at = 0; at < all.size();) {
        const size_t end = std::min(all.find(" || ", at), all.size());
        std::vector<std::string> parts;
        for (size_t from = at; from <= end;) {
            const size_t bar = std::min(all.find('|', from), end);
            std::string part = all.substr(from, bar - from);
            part.erase(0, part.find_first_not_of(' '));
            part.erase(part.find_last_not_of(' ') + 1);
            parts.push_back(part);
            from = bar + 1;
        }
        if (parts.size() == 4 && !parts[0].empty()) {
            list.others.push_back({parts[0], parts[1], ParseFiles(parts[2].c_str()), ParseFiles(parts[3].c_str())});
        }
        at = end + 4;
    }
    return list;
}

bool LoadRomSet(const std::string &path, const RomList &list, RomSet &set, std::string &error) {
    std::vector<uint8_t> data;
    Places folder;
    {
        std::error_code missing;
        const std::filesystem::file_status info = std::filesystem::status(PathOf(path), missing);
        if (missing || !std::filesystem::exists(info)) {
            error = "there is no " + path;
            return false;
        }
        std::vector<std::string> zips;
        std::string beside;
        if (std::filesystem::is_directory(info)) {
            folder.folder = path;
            beside = path;
        } else {
            zips.push_back(path);
            const size_t slash = path.find_last_of("/\\");
            beside = slash == std::string::npos ? "." : path.substr(0, slash);
        }
        std::vector<std::string> names = {list.set, list.parent};
        for (const RomList::Other &other : list.others) {
            names.push_back(other.set);
        }
        for (const std::string &name : names) {
            if (!name.empty() && beside + "/" + name + ".zip" != path) {
                zips.push_back(beside + "/" + name + ".zip");
            }
        }
        for (size_t n = 0; n < zips.size(); n++) {
            Zip zip;
            if (zip.Open(zips[n])) {
                folder.zips.push_back(std::move(zip));
            } else if (n == 0 && folder.folder.empty()) {
                error = path + " is not a zip file";
                return false;
            }
        }
    }

    // Program: the files hold each 16-bit word low byte first; the set's own, else one of its others' (the first
    // whose files are all there), with its key
    auto readProgram = [&](const std::vector<RomFile> &program, const std::vector<RomFile> &key, std::string &why) {
        set.program.clear();
        if (list.board.rungun) {
            // (Run&Gun's board: the 68000's ROMs are two pairs of byte-wide files, even then odd. The data pair's
            // halves are the other way round: MAME loads its first half at 0x200000 and its second at 0x100000
            // (ROM_LOAD16_BYTE then ROM_CONTINUE), so the code's tables land where the game expects them)
            if (program.size() != 4) {
                why = "Run&Gun's program is four byte-wide files (the program's pair, then the data's)";
                return false;
            }
            std::vector<uint8_t> f[4];
            for (int i = 0; i < 4; i++) {
                if (!ReadFile(folder, program[i], f[i], why)) {
                    return false;
                }
            }
            auto pair = [&](const std::vector<uint8_t> &even, const std::vector<uint8_t> &odd) {
                const size_t n = std::min(even.size(), odd.size());
                for (size_t i = 0; i < n; i++) {
                    set.program.push_back(even[i]);
                    set.program.push_back(odd[i]);
                }
            };
            const size_t half = std::min(f[2].size(), f[3].size()) / 2;
            pair(f[0], f[1]); // 0x000000-0x0FFFFF: the program
            pair(std::vector<uint8_t>(f[2].begin() + half, f[2].end()),
                 std::vector<uint8_t>(f[3].begin() + half, f[3].end())); // 0x100000-0x1FFFFF: the data's second half
            pair(std::vector<uint8_t>(f[2].begin(), f[2].begin() + half),
                 std::vector<uint8_t>(f[3].begin(), f[3].begin() + half)); // 0x200000-0x2FFFFF: the data's first half
            return true;
        }
        if (list.board.gxtype4) {
            // GX505 Type 4 (Run and Gun 2):
            // program[0] = BIOS (300a01.34k) at 0x000000, 128 KB
            // program[1] = Program pair (505uaa03+505uaa02) word-swap 32-bit at 0x200000, 1 MB
            // program[2] = Data pair (505a04+505a05) word-swap 32-bit at 0x400000, 2 MB
            // Total 8 MB (0x000000-0x7FFFFF)
            if (program.size() < 3) {
                why = "GX Type 4 program needs BIOS + program pair + data pair";
                return false;
            }
            // Resize to 8 MB
            set.program.resize(0x800000, 0);
            // BIOS at 0x000000
            std::vector<uint8_t> bios;
            if (!ReadFile(folder, program[0], bios, why)) return false;
            if (bios.size() != 0x20000) {
                why = "BIOS must be 128 KB";
                return false;
            }
            memcpy(set.program.data(), bios.data(), 0x20000);
            // Program pair at 0x200000 (word-swap 32-bit: even file = high word, odd file = low word)
            std::vector<uint8_t> prog_even, prog_odd;
            if (program[1].parts.size() != 2) {
                why = "Program pair must be two files joined with '+'";
                return false;
            }
            if (!ReadFile(folder, program[1].parts[0], prog_even, why) ||
                !ReadFile(folder, program[1].parts[1], prog_odd, why)) return false;
            const size_t prog_words = std::min(prog_even.size(), prog_odd.size()) / 2;
            for (size_t i = 0; i < prog_words; i++) {
                const size_t dst = 0x200000 + i * 4;
                if (dst + 3 >= set.program.size()) break;
                // WORD_SWAP: each file word's bytes are exchanged (as MAME loads it;
                // verified byte-for-byte against MAME dumps in F0)
                set.program[dst] = prog_even[i * 2 + 1];
                set.program[dst + 1] = prog_even[i * 2];
                set.program[dst + 2] = prog_odd[i * 2 + 1];
                set.program[dst + 3] = prog_odd[i * 2];
            }
            // Data pair at 0x400000 (word-swap 32-bit)
            std::vector<uint8_t> data_even, data_odd;
            if (program[2].parts.size() != 2) {
                why = "Data pair must be two files joined with '+'";
                return false;
            }
            if (!ReadFile(folder, program[2].parts[0], data_even, why) ||
                !ReadFile(folder, program[2].parts[1], data_odd, why)) return false;
            if (getenv("CPS2RECOMP_GX4_TRACE")) {
                for (size_t k = 0; k < program[2].parts.size(); k++) {
                    fprintf(stderr, "GX4 datapair part %u = %s crc %08X\n", static_cast<unsigned>(k),
                            program[2].parts[k].name.c_str(), program[2].parts[k].crc);
                }
                fprintf(stderr, "GX4 datapair %s (%u bytes, %02X %02X) %s (%u bytes, %02X %02X)\n",
                        program[2].parts[0].name.c_str(), static_cast<unsigned>(data_even.size()),
                        data_even[0], data_even[1], program[2].parts[1].name.c_str(),
                        static_cast<unsigned>(data_odd.size()), data_odd[0], data_odd[1]);
            }
            const size_t data_words = std::min(data_even.size(), data_odd.size()) / 2;
            for (size_t i = 0; i < data_words; i++) {
                const size_t dst = 0x400000 + i * 4;
                if (dst + 3 >= set.program.size()) break;
                set.program[dst] = data_even[i * 2 + 1];
                set.program[dst + 1] = data_even[i * 2];
                set.program[dst + 2] = data_odd[i * 2 + 1];
                set.program[dst + 3] = data_odd[i * 2];
            }
            return true;
        }
        for (size_t n = 0; n < program.size(); n++) {
            if (!program[n].parts.empty()) {
                why = "game.cfg: the program's files are not joined with '+' (a pair of byte-wide files: board's pairs=N)";
                return false;
            }
            if (!ReadFile(folder, program[n], data, why)) {
                return false;
            }
            if (static_cast<int>(n) < 2 * list.board.programPairs) {
                // (a pair: this file's bytes are the words' even ones, the next file's the odd ones)
                std::vector<uint8_t> odd;
                if (n + 1 >= program.size() || !ReadFile(folder, program[n + 1], odd, why)) {
                    return false;
                }
                for (size_t i = 0; i < data.size() && i < odd.size(); i++) {
                    set.program.push_back(data[i]);
                    set.program.push_back(odd[i]);
                }
                n++;
                continue;
            }
            for (size_t i = 0; i + 1 < data.size(); i += 2) {
                set.program.push_back(data[program[n].highFirst ? i : i + 1]);
                set.program.push_back(data[program[n].highFirst ? i + 1 : i]);
            }
        }

        if (list.board.cps1 || list.board.rungun) {
            return true;
        }
        if (key.empty() || !ReadFile(folder, key[0], data, why) || !DecodeKey(data, set)) {
            if (why.empty()) {
                why = "the key file is not a CPS-2 key";
            }
            return false;
        }
        return true;
    };
    // (the set the zip or folder chosen is named for comes first: mvscj.zip is that set, even with the set's own zip
    // beside it, which a collection of split sets keeps the files they share in)
    std::string chosen = path;
    while (!chosen.empty() && (chosen.back() == '/' || chosen.back() == '\\')) {
        chosen.pop_back();
    }
    chosen = chosen.substr(chosen.find_last_of("/\\") + 1);
    if (chosen.size() > 4 && chosen.compare(chosen.size() - 4, 4, ".zip") == 0) {
        chosen.resize(chosen.size() - 4);
    }
    std::vector<const RomList::Other *> order;
    for (const RomList::Other &other : list.others) {
        if (other.set == chosen) {
            order.insert(order.begin(), &other);
        } else {
            order.push_back(&other);
        }
    }
    auto take = [&](const RomList::Other &other) {
        std::string why;
        if (!readProgram(other.program, other.key, why)) {
            return false;
        }
        set.set = other.set;
        set.name = other.name;
        return true;
    };
    set.set = list.set;
    if (order.empty() || order[0]->set != chosen || !take(*order[0])) {
        if (!readProgram(list.program, list.key, error)) {
            if (std::none_of(order.begin(), order.end(), [&](const RomList::Other *other) { return take(*other); })) {
                return false; // (what was missing of the set's own)
            }
            error.clear();
        }
    }

    set.board = list.board;
    if (list.board.cps1 || list.board.gxtype4) {
        set.opcodes = set.program; // (a CPS-1's program is not enciphered; GX boards also have unenciphered programs)
    }
    if (!list.board.cps1 && !list.board.gxtype4) {
        const size_t words = set.program.size() / 2;
        std::vector<uint16_t> in(words), out(words);
        for (size_t i = 0; i < words; i++) {
            in[i] = static_cast<uint16_t>((set.program[i * 2] << 8) | set.program[i * 2 + 1]);
        }
        DecryptProgram(in.data(), out.data(), words, set.key, 0, set.encryptedEnd / 2);
        set.opcodes.resize(set.program.size());
        for (size_t i = 0; i < words; i++) {
            set.opcodes[i * 2] = static_cast<uint8_t>(out[i] >> 8);
            set.opcodes[i * 2 + 1] = static_cast<uint8_t>(out[i]);
        }
    }

    // Graphics: four files side by side make 64-bit words, two bytes from each; or eight joined files, one byte from
    // each
    // GX505 Type 4 has its own graphics format (K056832 tiles 8bpp 48-word, K055673 sprites GX6 48-word, K053936 PSAC2)
    if (list.board.gxtype4) {
        // GX505 Type 4 graphics loading is handled separately below
    } else {
        set.graphics.assign(list.graphicsBase, 0);
        for (size_t group = 0; group < list.graphics.size();) {
        if (!list.graphics[group].parts.empty()) {
            const std::vector<RomFile> &parts = list.graphics[group].parts;
            if (parts.size() != 8) {
                error = "game.cfg: the graphics join files only in eights";
                return false;
            }
            std::vector<uint8_t> files[8];
            for (int n = 0; n < 8; n++) {
                if (!ReadFile(folder, parts[n], files[n], error)) {
                    return false;
                }
                if (files[n].size() != files[0].size()) {
                    error = "graphics files of different sizes";
                    return false;
                }
            }
            const size_t base = set.graphics.size();
            set.graphics.resize(base + files[0].size() * 8);
            for (size_t i = 0; i < files[0].size(); i++) {
                for (int n = 0; n < 8; n++) {
                    set.graphics[base + i * 8 + n] = files[n][i];
                }
            }
            group++;
            continue;
        }
        if (group + 3 >= list.graphics.size()) {
            break; // (as before: a group of four not finished is left out)
        }
        for (size_t n = 1; n < 4; n++) {
            if (!list.graphics[group + n].parts.empty()) {
                error = "game.cfg: eight joined graphics files in the middle of a group of four";
                return false;
            }
        }
        std::vector<uint8_t> files[4];
        for (int n = 0; n < 4; n++) {
            if (!ReadFile(folder, list.graphics[group + n], files[n], error)) {
                return false;
            }
            if (files[n].size() != files[0].size()) {
                error = "graphics files of different sizes";
                return false;
            }
        }
        const size_t base = set.graphics.size();
        set.graphics.resize(base + files[0].size() * 4);
        for (size_t i = 0; i + 1 < files[0].size(); i += 2) {
            for (int n = 0; n < 4; n++) {
                set.graphics[base + i * 4 + n * 2] = files[n][i];
                set.graphics[base + i * 4 + n * 2 + 1] = files[n][i + 1];
            }
        }
        group += 4;
    }
    }
    if (!list.board.cps1 && !list.board.gxtype4) { // (a CPS-2's graphics ROMs have their tiles in another order)
        const size_t bank = 0x200000;
        std::vector<uint64_t> words(bank / 8);
        for (size_t at = 0; at + bank <= set.graphics.size(); at += bank) {
            memcpy(words.data(), &set.graphics[at], bank);
            Unshuffle(words.data(), bank / 8);
            memcpy(&set.graphics[at], words.data(), bank);
        }
    }

    // Run&Gun's text, zoom and sprite ROMs are mapped outside the CPS-2 graphics space, so `graphics` above cannot
    // hold them. Read them here, from the same folder/zip as the rest of the set, so the board never opens a file
    // relative to the working directory (a double click, or a ROM set in a zip, used to leave them black).
    set.rungunTtl.clear();
    set.rungunZoom.clear();
    set.rungunSprites.clear();
    if (list.board.rungun) {
        auto loadRaw = [&](const char *name, uint32_t crc, size_t size, std::vector<uint8_t> &dst) {
            if (!ReadFile(folder, RomFile{name, crc}, dst, error)) {
                return false;
            }
            if (dst.size() != size) {
                error = std::string(name) + " has " + std::to_string(dst.size()) + " bytes, expected " + std::to_string(size);
                return false;
            }
            return true;
        };
        std::vector<uint8_t> s11, s08, s09, s10;
        if (!loadRaw("247-a12", 0x57a8d26e, 0x20000, set.rungunTtl) ||
            !loadRaw("247a13", 0xc5a8ef29, 0x200000, set.rungunZoom) ||
            !loadRaw("247-a11", 0xc3f60854, 0x200000, s11) ||
            !loadRaw("247-a08", 0x3e315eef, 0x200000, s08) ||
            !loadRaw("247-a09", 0x5ca7bc06, 0x200000, s09) ||
            !loadRaw("247-a10", 0xa5ccd243, 0x200000, s10)) {
            return false;
        }
        // MAME's ROM_LOAD64_WORD: a11,a08,a09,a10 at byte offsets 0,2,4,6 of every 8-byte group.
        set.rungunSprites.assign(0x800000, 0);
        for (size_t k = 0; k < 0x100000; ++k) {
            const size_t out = k * 8, in = k * 2;
            set.rungunSprites[out + 0] = s11[in + 0];
            set.rungunSprites[out + 1] = s11[in + 1];
            set.rungunSprites[out + 2] = s08[in + 0];
            set.rungunSprites[out + 3] = s08[in + 1];
            set.rungunSprites[out + 4] = s09[in + 0];
            set.rungunSprites[out + 5] = s09[in + 1];
            set.rungunSprites[out + 6] = s10[in + 0];
            set.rungunSprites[out + 7] = s10[in + 1];
        }
    }

    // GX505 Type 4 graphics: K056832 tiles (8bpp, 48-word layout), K055673 sprites (GX6 5-8bpp, 48-word layout),
    // K053936 PSAC2 (gfx3). The graphics list in game.cfg contains all files grouped by type.
    set.gxtype4Tiles.clear();
    set.gxtype4Sprites.clear();
    set.gxtype4Psac.clear();
    if (list.board.gxtype4) {
        // The graphics list has 4 groups:
        // Group 0: 12 files (sprites K055673, 48-word, 24MB) - 505a08-505a19
        // Group 1: 2 files (tiles K056832, 48-word, 2MB) - 505a20-505a21
        // Group 2: 2 files (PSAC2 K053936 gfx3, 4MB) - 505a22-505a23
        // Group 3: 1 file (more tiles K056832, 2MB) - 505a24
        // We load them as raw ROM data for the respective chips to decode.
        auto loadRaw = [&](const std::vector<RomFile> &files, std::vector<uint8_t> &dst) {
            for (const RomFile &file : files) {
                std::vector<uint8_t> data;
                if (!ReadFile(folder, file, data, error)) return false;
                dst.insert(dst.end(), data.begin(), data.end());
            }
            return true;
        };

        // Group 0: Sprites (12 files, each 2MB = 24MB total for K055673 48-word). MAME loads them
        // with _48_WORD_ROM_LOAD (ROM_GROUPWORD | ROM_SKIP(4)): in each 6 MB bank, three files fill
        // word lanes 0,1,2 of every 6-byte group. Bank/lane assignment from konamigx.cpp rungun2:
        // bank0: 19,15,11; bank1: 17,13,09; bank2: 18,14,10; bank3: 16,12,08.
        if (list.graphics.size() >= 1) {
            static const int kSpriteBankFiles[4][3] = {{19, 15, 11}, {17, 13, 9}, {18, 14, 10}, {16, 12, 8}};
            set.gxtype4Sprites.assign(0x1800000, 0);
            for (int bank = 0; bank < 4; bank++) {
                for (int lane = 0; lane < 3; lane++) {
                    const int num = kSpriteBankFiles[bank][lane];
                    // Los ficheros van con numeracion de dos digitos (505a08..505a19);
                    // to_string(num) produce "505a8."/"505a9." para 8 y 9 y el find falla,
                    // cayendo al fallback por indice y cargando la ROM equivocada en el
                    // lane 2 de los bancos 1 y 3 (jugadores moteados; sesion Vibe V).
                    char namePat[16];
                    snprintf(namePat, sizeof(namePat), "505a%02d.", num);
                    const RomFile *src = nullptr;
                    for (const RomFile &part : list.graphics[0].parts) {
                        if (part.name.find(namePat) != std::string::npos) { src = &part; break; }
                    }
                    if (!src) { src = &list.graphics[0].parts[static_cast<size_t>(19 - num)]; }
                    std::vector<uint8_t> data;
                    if (!ReadFile(folder, *src, data, error)) return false;
                    const size_t base = static_cast<size_t>(bank) * 0x600000 + static_cast<size_t>(lane) * 2;
                    const size_t words = std::min<size_t>(data.size() / 2, 0x100000);
                    for (size_t i = 0; i < words; i++) {
                        set.gxtype4Sprites[base + i * 6] = data[i * 2];
                        set.gxtype4Sprites[base + i * 6 + 1] = data[i * 2 + 1];
                    }
                }
            }
        }

        // Group 1: Tiles K056832 (MAME region "k056832": ROM_LOAD16_BYTE 505a21 at even, 505a20 at odd)
        if (list.graphics.size() >= 2) {
            std::vector<uint8_t> evenBytes, oddBytes;
            if (list.graphics[1].parts.size() == 2) {
                // cfg order is 505a20+505a21; MAME loads 505a21 at 0x0 (even) and 505a20 at 0x1 (odd)
                if (!ReadFile(folder, list.graphics[1].parts[1], evenBytes, error)) return false;
                if (!ReadFile(folder, list.graphics[1].parts[0], oddBytes, error)) return false;
            } else if (!loadRaw(list.graphics[1].parts, set.gxtype4Tiles)) {
                return false;
            }
            if (!evenBytes.empty()) {
                const size_t n = std::min(evenBytes.size(), oddBytes.size());
                set.gxtype4Tiles.resize(n * 2);
                for (size_t i = 0; i < n; i++) {
                    set.gxtype4Tiles[i * 2] = evenBytes[i];
                    set.gxtype4Tiles[i * 2 + 1] = oddBytes[i];
                }
            }
        }

        // Group 2 is the sound samples in MAME's map (505a22/505a23, region "k054539"): not PSAC.
        // Group 3: PSAC2 gfx3 (505a24 single file, MAME region "gfx3"). A lone file without '+'
        // parses to a RomFile with empty parts (ParseFiles), so load it directly in that case.
        if (list.graphics.size() >= 4) {
            const RomFile &psacGroup = list.graphics[3];
            if (!psacGroup.parts.empty()) {
                if (!loadRaw(psacGroup.parts, set.gxtype4Psac)) return false;
            } else if (!ReadFile(folder, psacGroup, set.gxtype4Psac, error)) {
                return false;
            }
        }
    }

    set.soundProgram.clear();
    if (list.board.gxtype4) {
        // GX Type 4's sound 68000: two byte-wide ROMs interleaved into one image (MAME's ROM_LOAD16_BYTE: the
        // first at the even addresses, the second at the odd ones), which is what the 68000 reads as its
        // program from 0. game.cfg gives them as one pair ("a+crc+b+crc").
        const std::vector<RomFile> *pair = nullptr;
        if (list.soundProgram.size() == 1 && list.soundProgram[0].parts.size() == 2) {
            pair = &list.soundProgram[0].parts;
        }
        if (!pair && list.soundProgram.size() == 2) {
            pair = &list.soundProgram;
        }
        if (!pair) {
            error = "GX Type 4's sound program is two byte-wide ROMs (sound_program = even:CRC+odd:CRC)";
            return false;
        }
        std::vector<uint8_t> even, odd;
        if (!ReadFile(folder, (*pair)[0], even, error) || !ReadFile(folder, (*pair)[1], odd, error)) {
            return false;
        }
        if (even.size() != odd.size()) {
            error = "GX Type 4's sound program ROMs are of different sizes";
            return false;
        }
        set.soundProgram.resize(even.size() * 2);
        for (size_t i = 0; i < even.size(); i++) {
            set.soundProgram[i * 2] = even[i];
            set.soundProgram[i * 2 + 1] = odd[i];
        }
    } else {
        for (const RomFile &file : list.soundProgram) {
            if (!ReadFile(folder, file, data, error)) {
                return false;
            }
            set.soundProgram.insert(set.soundProgram.end(), data.begin(), data.end());
        }
    }

    // A CPS-1's sound program is enciphered (Kabuki): its key is worked out from the program itself (kabuki.h). The
    // classic CPS-1's is not
    set.soundOpcodes.clear();
    if (list.board.cps1 && list.board.qsound) {
        KabukiKey kabuki;
        if (set.soundProgram.size() < 0x8000 || !FindKabukiKey(set.soundProgram.data(), set.soundProgram.size(), kabuki)) {
            error = "the sound program's cipher could not be worked out (is it the right ROM set?)";
            return false;
        }
        set.soundOpcodes.resize(0x8000);
        std::vector<uint8_t> plain(0x8000);
        KabukiDecode(set.soundProgram.data(), 0x8000, kabuki, set.soundOpcodes.data(), plain.data());
        std::copy(plain.begin(), plain.end(), set.soundProgram.begin());
    }

    // Samples: on a CPS-2, 16-bit words low byte first, like the program; on a CPS-1 and on the K054539 boards
    // (Run&Gun, GX Type 4), bytes as they are. A samples entry joined with '+' (GX Type 4: 505a23 then 505a22) is
    // several ROMs: each part sits after the previous one, as MAME's ROM_LOAD order.
    set.samples.clear();
    for (const RomFile &file : list.samples) {
        const std::vector<RomFile> parts = file.parts.empty() ? std::vector<RomFile>{file} : file.parts;
        for (const RomFile &part : parts) {
            if (!ReadFile(folder, part, data, error)) {
                return false;
            }
            if (list.board.cps1 || list.board.rungun || list.board.gxtype4) {
                // K054539 sample ROMs are raw byte streams, not 16-bit words: no byte swap.
                set.samples.insert(set.samples.end(), data.begin(), data.end());
            } else {
                for (size_t i = 0; i + 1 < data.size(); i += 2) {
                    set.samples.push_back(data[i + 1]);
                    set.samples.push_back(data[i]);
                }
            }
        }
    }
    return true;
}

bool ReadSetFile(const std::string &path, const std::string &name, std::vector<uint8_t> &data) {
    return ReadSetFileImpl(path, name, data);
}

} // namespace cps2recomp
