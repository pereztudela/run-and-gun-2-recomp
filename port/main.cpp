// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// The port's entry point: reads the ROM set, runs the game, shows and plays what it makes.
#include "game_info.h"

#include "../runtime/game.h"
#include "../runtime/lift.h"
#include "../runtime/native.h"
#include "../runtime/native_z80.h"
#include "../runtime/state.h"
#include "hud.h"
#include "i18n.h"
#include "../runtime/board.h"
#include "../fight/battle.h"
#include "../fight/tag.h"
#include "../fight/guest_stages.h"
#include "png_write.h"
#include "present.h"
#include "gpu_picture.h"
#include "../runtime/spare.h"
#include "../runtime/guest.h"
#include "port.h"
#include "../recomp-common/folders.h"
#include "../recomp-common/menu.h"
#include "../recomp-common/proxy.h"
#include "../recomp-common/settings.h"
#include "../recomp-common/text.h"

#include <SDL3/SDL_main.h> // (on Windows the game is a windowed program: its main is called from WinMain)

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <random>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <set>
#include <thread>

using namespace cps2recomp;

namespace port {

namespace {
    // The modes played online (battle::StartOnline), by number, and their pages' names
    constexpr const char *kOnlineModes[] = {"Versus", "Ball battle", "Tag team battle"};
    const Feature *FindFeature(const std::string &name) {
        for (const Feature &feature : TheGame().features) {
            if (name == feature.name) {
                return &feature;
            }
        }
        return nullptr;
    }
    bool OnlineModeHere(int mode) {
        return mode == 0 || FindFeature(mode == 1 ? "court_points" : "team_size") != nullptr;
    }
    // A player's own fighters' rows on the modes' pages (player 1's the host's, player 2's the other side's)
    bool OwnRow(int player, const std::string &row) {
        return player == 0 ? row == "court_one" || row.rfind("team_1_", 0) == 0 : row == "court_two" || row.rfind("team_2_", 0) == 0;
    }
    constexpr int kRungunDefaultDifficulty = 3; // displayed as level 4
    constexpr int kRungunDefaultPlayTime = 7;
    bool RungunEepromChecksumOk(const uint8_t *b) {
        int sum09 = 0;
        int sumAll = 0;
        for (int i = 0; i < 128; ++i) { sumAll += b[i]; if (i < 9) sum09 += b[i]; }
        return sum09 == 0x039E && (sumAll & 0xFF) == b[1];
    }

    // Run and Gun 2's board settings (EEPROM 93C46, 64 words): the game's own GAME/COIN/SOUND OPTIONS. The values are
    // the bytes of the EEPROM file; the game copies the whole EEPROM into work RAM at C10300 (each word's bytes
    // swapped) and reads its options from there. Each option's feature value is its byte's value.
    struct Rng2Option { const char *feature; int offset; uint8_t most; };
    constexpr Rng2Option kRng2Options[] = {
        {"rng2_difficulty", 0x11, 7}, {"rng2_loop", 0x10, 2},
        {"rng2_play_time_cpu", 0x13, 15}, {"rng2_play_time_vs", 0x24, 15},
        {"rng2_continue_final", 0x27, 1}, {"rng2_free_continue", 0x12, 2},
        {"rng2_free_play", 0x17, 1}, {"rng2_coin_mechanism", 0x1D, 1},
        {"rng2_coin_slot1", 0x16, 15}, {"rng2_coin_slot2", 0x19, 15},
        {"rng2_coin_slots_ind", 0x18, 15}, {"rng2_premium_start", 0x1B, 4},
        {"rng2_continue_credits", 0x1A, 4}, {"rng2_sound_attract", 0x15, 2},
        {"rng2_sound_volume", 0x14, 30},
    };
    bool Rng2EepromChecksumOk(const uint8_t *b) {
        int sum = 0;
        for (int i = 0; i < 128; ++i) sum += b[i];
        return (sum & 0xFFFF) == (b[0] | (b[1] << 8));
    }
    // Writes the chosen bytes into the EEPROM, its checksum and the copy in work RAM. Only options whose feature value
    // changed since the last call are written (unless `all`): the game's own test menu may change the EEPROM too, and
    // that must not be put back.
    void ApplyRng2Options(Machine &machine, bool all) {
        static int applied[std::size(kRng2Options)] = {};
        static bool started = false;
        auto *const bytes = reinterpret_cast<uint8_t *>(machine.eeprom.words);
        bool changed = false;
        for (size_t i = 0; i < std::size(kRng2Options); ++i) {
            const int value = std::clamp(FeatureSetting(kRng2Options[i].feature), 0, static_cast<int>(kRng2Options[i].most));
            if (!all && started && value == applied[i]) continue;
            applied[i] = value;
            if (bytes[kRng2Options[i].offset] != value) {
                bytes[kRng2Options[i].offset] = static_cast<uint8_t>(value);
                changed = true;
            }
        }
        started = true;
        machine.gx4Wide169 = FeatureSetting("rng2_wide169") != 0;
        if (!changed) return;
        int sum = 0;
        for (int i = 4; i < 128; ++i) sum += bytes[i];
        const uint16_t check = static_cast<uint16_t>(sum + 0x1FE);
        bytes[0] = static_cast<uint8_t>(check);
        bytes[1] = static_cast<uint8_t>(check >> 8);
        bytes[2] = static_cast<uint8_t>(~check);
        bytes[3] = static_cast<uint8_t>(~check >> 8);
        auto &workRam = machine.GxType4WorkRam();
        if (workRam.size() >= 0x10380) {
            for (int word = 0; word < 64; ++word) {
                workRam[0x10300 + word * 2] = bytes[word * 2 + 1];
                workRam[0x10301 + word * 2] = bytes[word * 2];
            }
        }
        machine.eeprom.changed = true;
    }
    // On starting: features not yet in settings.ini take the EEPROM's values (the board's settings are the source);
    // features that are there (the launcher's choices) are written to the EEPROM.
    void StartRng2Options(const Options &opt, Machine &machine) {
        auto *const bytes = reinterpret_cast<const uint8_t *>(machine.eeprom.words);
        if (!Rng2EepromChecksumOk(bytes)) return;
        recomp::Ini ini(opt.settingsPath);
        if (!opt.settingsPath.empty()) ini.load();
        for (const Rng2Option &option : kRng2Options) {
            if (opt.settingsPath.empty() || ini.get("features", option.feature).empty()) {
                const int value = std::min<int>(bytes[option.offset], option.most);
                if (opt.settingsPath.empty()) SetFeatureForNow(option.feature, value);
                else SetFeatureValue(option.feature, value);
            }
        }
        ApplyRng2Options(machine, true);
    }
    // On leaving: the EEPROM is the source, so settings.ini follows changes made in the game's test menu too.
    void SaveRng2OptionsToSettings(const Options &opt, const Machine &machine) {
        if (opt.settingsPath.empty()) return;
        const auto *const bytes = reinterpret_cast<const uint8_t *>(machine.eeprom.words);
        if (!Rng2EepromChecksumOk(bytes)) return;
        for (const Rng2Option &option : kRng2Options) {
            const int value = std::min<int>(bytes[option.offset], option.most);
            if (FeatureSetting(option.feature) != value) SetFeatureValue(option.feature, value);
        }
    }
    std::vector<const char *> Rng2Choices(const char *const *begin, const char *const *end) {
        return {begin, end};
    }
    const char *const kRng2DifficultyChoices[] = {
        "1 EASIEST", "2 VERY EASY", "3 EASY", "4 MEDIUM", "5 MEDIUM HARD", "6 HARD", "7 VERY HARD", "8 HARDEST"};
    const char *const kRng2LoopChoices[] = {"1 ROUND", "2 ROUNDS", "ENDLESS"};
    // (raw EEPROM value 0-15; short on purpose: the menu's value column cuts long choices. Pos.1=EEPROM 0 ... Pos.16=EEPROM 15)
    const char *const kRng2PlayTimeChoices[] = {
        "Pos.1: 1m45s", "Pos.2: 2m", "Pos.3: 2m15s", "Pos.4: 2m30s", "Pos.5: 2m45s", "Pos.6: 3m",
        "Pos.7: 3m30s", "Pos.8: 4m", "Pos.9: 4m30s", "Pos.10: 5m", "Pos.11: 5m30s", "Pos.12: 6m",
        "Pos.13: 6m30s", "Pos.14: 7m", "Pos.15: 7m30s", "Pos.16: 8m"};
    const char *const kRng2YesNo[] = {"NO", "SÍ"};
    const char *const kRng2FreeContinueChoices[] = {"SÍ / SÍ", "SÍ / NO", "NO / NO"};
    const char *const kRng2FreePlayChoices[] = {"NO", "SÍ"};
    const char *const kRng2CoinMechanismChoices[] = {"COMÚN", "INDEPENDIENTE"};
    const char *const kRng2CoinChoices[] = {
        "1M = 1C", "1M = 2C", "1M = 3C", "1M = 4C", "1M = 5C", "1M = 6C", "1M = 7C",
        "2M = 1C (medio)", "2M = 3C", "2M = 5C", "3M = 1C", "3M = 2C", "3M = 4C",
        "4M = 1C", "4M = 3C", "4M = 5C"};
    const char *const kRng2PremiumChoices[] = {"NO", "SÍ1 (2 cr.)", "SÍ2 (3 cr.)", "SÍ3 (4 cr.)", "SÍ4 (5 cr.)"};
    const char *const kRng2ContinueCreditsChoices[] = {"1 crédito", "2 créditos", "3 créditos", "4 créditos", "5 créditos"};
    const char *const kRng2AttractChoices[] = {"SIEMPRE", "CADA 4 CICLOS", "APAGADO"};
    const char *const kRng2VolumeChoices[] = {
        "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15", "16", "17",
        "18 (fábrica)", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30"};
} // namespace

bool Movie::Load(const std::string &path) {
    FILE *f = fopen(path.c_str(), "r");
    if (!f) {
        return false;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long frame;
        unsigned p[4] = {};
        if (line[0] != '#' && sscanf(line, "%llu %x %x %x %x", &frame, &p[0], &p[1], &p[2], &p[3]) >= 3) {
            changes[frame] = {static_cast<uint16_t>(p[0]), static_cast<uint16_t>(p[1]), static_cast<uint16_t>(p[2]), static_cast<uint16_t>(p[3])};
        }
    }
    fclose(f);
    return true;
}

bool Movie::Save(const std::string &path) const {
    FILE *f = fopen(path.c_str(), "w");
    if (!f) {
        return false;
    }
    // (as many players as any line has a press for, and two at least: a two-player movie is as it always was)
    int players = 2;
    for (const auto &[frame, pads] : changes) {
        for (int n = 2; n < static_cast<int>(pads.size()); n++) {
            players = pads[n] ? std::max(players, n + 1) : players;
        }
    }
    fprintf(f, "# cps2recomp input movie: frame player1 player2%s%s (pressed bits, hex)\n", players > 2 ? " player3" : "", players > 3 ? " player4" : "");
    for (const auto &[frame, pads] : changes) {
        fprintf(f, "%llu", static_cast<unsigned long long>(frame));
        for (int n = 0; n < players; n++) {
            fprintf(f, " %04x", pads[n]);
        }
        fprintf(f, "\n");
    }
    fclose(f);
    return true;
}

namespace {
    port::GpuPicture *g_gpuPicture = nullptr; // (--video gpu-check)
} // namespace

namespace {
    constexpr uint32_t kStateVersion = 14; // (5: the 68000's wait kept; 6: the custom soundtrack's place; 7: the board timing's palette copy;
                                          // 8: widescreen's camera a frame ago; 9: a guest board's, runtime/guest.h;
                                          // 10: classic CPS-1 sound, machine/cps1_sound.h; 11: live tag swaps (upstream),
                                          // or MVC starting order/Cross Fever clock (the four-player preview);
                                          // 12: both branches combined; legacy MVC 11 parts are identified by their marks;
                                          // 13: Run&Gun's board RAM, chips, K054539 positions and render cursor;
                                          // 14: GX505 Type 4 board state, 68k sound CPU, K054539 and DASP)

    // (a path is UTF-8 text: by its wide name on Windows, where a folder with an accent is not in the system's code page)
    FILE *OpenFile(const std::string &path, const wchar_t *wideMode, const char *mode) {
#ifdef _WIN32
        (void)mode;
        return _wfopen(TextPath(path).wstring().c_str(), wideMode);
#else
        (void)wideMode;
        return fopen(path.c_str(), mode);
#endif
    }
    bool ReadFile(const std::string &path, std::vector<uint8_t> &data) {
        FILE *f = OpenFile(path, L"rb", "rb");
        if (!f) {
            return false;
        }
        fseek(f, 0, SEEK_END);
        data.resize(static_cast<size_t>(ftell(f)));
        fseek(f, 0, SEEK_SET);
        const bool ok = fread(data.data(), 1, data.size(), f) == data.size();
        fclose(f);
        return ok;
    }
    bool WriteFile(const std::string &path, const void *data, size_t size) {
        FILE *f = OpenFile(path, L"wb", "wb");
        if (!f) {
            return false;
        }
        const bool ok = fwrite(data, 1, size, f) == size;
        fclose(f);
        return ok;
    }
    std::string FolderOf(const std::string &path) {
        size_t end = path.size();
        while (end && (path[end - 1] == '/' || path[end - 1] == '\\')) {
            --end;
        }
        const size_t slash = path.find_last_of("/\\", end ? end - 1 : 0);
        return slash == std::string::npos ? "." : path.substr(0, slash);
    }
    // Run&Gun's board settings start from MAME's default EEPROM in the ROM set, not an erased one. The first path
    // covers --rom DIR/SET, the second --rom DIR/SET.zip (or DIR when the set is elsewhere).
    std::vector<std::string> EepromSeedPaths(const std::string &romPath) {
        const std::string set = GAME_ROM_SET;
        const std::string name = set + ".nv";
        std::string path = romPath;
        while (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
            path.pop_back();
        }
        const std::string parent = FolderOf(path);
        return {path + "/" + name, parent + "/" + set + "/" + name, parent + "/" + name};
    }
    // "FRAME:path"
    bool AtFrame(const std::string &spec, uint64_t frame, std::string &path) {
        const size_t colon = spec.find(':');
        if (spec.empty() || colon == std::string::npos || strtoull(spec.c_str(), nullptr, 10) != frame) {
            return false;
        }
        path = spec.substr(colon + 1);
        return true;
    }
    uint64_t Random(uint64_t &state) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
} // namespace

// The board's settings that game.cfg declares (board_option_1 to board_option_12): choices of the board's DIP switches,
// on a "Board" page of the menu and the launcher. Each line is
//   name | title | bank:low-high | description | choice=value | choice=value ...
// (the bank A, B or C, the bits low to high, each choice's value as the bits hold it). "As the board is set", the
// first choice, leaves the bits as game.cfg's dip has them.
namespace {
    struct BoardOption {
        std::string name, title, description;
        int bank = 0, low = 0, high = 0;
        std::vector<std::string> names;
        std::vector<uint8_t> values;
        std::vector<const char *> choices; // ("As the board is set", then the names)
    };
    // (a deque: Feature keeps pointers into these strings, which must not move)
    std::deque<BoardOption> g_boardOptions;

    std::string Trimmed(const std::string &s) {
        const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    bool ParseBoardOption(const char *text, BoardOption &option, std::string &error) {
        std::vector<std::string> fields;
        std::string line = text;
        for (size_t at = 0; at <= line.size();) {
            const size_t bar = std::min(line.find('|', at), line.size());
            fields.push_back(Trimmed(line.substr(at, bar - at)));
            at = bar + 1;
        }
        option.name = fields[0];
        const std::string what = "game.cfg's board option " + (option.name.empty() ? std::string("\"") + text + "\"" : option.name);
        if (fields.size() < 5 || option.name.empty()) {
            error = what + ": name | title | bank:low-high | description | at least one choice=value";
            return false;
        }
        option.title = fields[1];
        option.description = fields[3];
        char bank = 0;
        int consumed = 0;
        const int got = sscanf(fields[2].c_str(), "%c:%d-%d%n", &bank, &option.low, &option.high, &consumed);
        if (got != 3) {
            consumed = 0;
            if (sscanf(fields[2].c_str(), "%c:%d%n", &bank, &option.low, &consumed) != 2) consumed = 0;
            option.high = option.low;
        }
        if (consumed != static_cast<int>(fields[2].size()) || bank < 'A' || bank > 'C' ||
            option.low < 0 || option.high > 7 || option.low > option.high) {
            error = what + ": bits must be A:0-2 or A:6, with no trailing characters";
            return false;
        }
        option.bank = bank - 'A';
        const unsigned limit = 1u << (option.high - option.low + 1);
        for (size_t n = 4; n < fields.size(); n++) {
            const size_t eq = fields[n].rfind('=');
            char *end = nullptr;
            const unsigned long value = eq == std::string::npos ? 0 : strtoul(fields[n].c_str() + eq + 1, &end, 0);
            if (eq == std::string::npos || eq == 0 || end == fields[n].c_str() + eq + 1 || *end || value >= limit) {
                error = what + ": the choice \"" + fields[n] + "\" is not name=value, with a value its bits can hold";
                return false;
            }
            option.names.push_back(Trimmed(fields[n].substr(0, eq)));
            option.values.push_back(static_cast<uint8_t>(value));
        }
        return true;
    }
} // namespace

// Reads game.cfg's board options (none: no Board page); false, with what is wrong, if one cannot be read
bool ReadBoardOptions(std::string &error) {
    static const char *const kTexts[] = {
#ifdef GAME_BOARD_OPTION_1
        GAME_BOARD_OPTION_1,
#endif
#ifdef GAME_BOARD_OPTION_2
        GAME_BOARD_OPTION_2,
#endif
#ifdef GAME_BOARD_OPTION_3
        GAME_BOARD_OPTION_3,
#endif
#ifdef GAME_BOARD_OPTION_4
        GAME_BOARD_OPTION_4,
#endif
#ifdef GAME_BOARD_OPTION_5
        GAME_BOARD_OPTION_5,
#endif
#ifdef GAME_BOARD_OPTION_6
        GAME_BOARD_OPTION_6,
#endif
#ifdef GAME_BOARD_OPTION_7
        GAME_BOARD_OPTION_7,
#endif
#ifdef GAME_BOARD_OPTION_8
        GAME_BOARD_OPTION_8,
#endif
#ifdef GAME_BOARD_OPTION_9
        GAME_BOARD_OPTION_9,
#endif
#ifdef GAME_BOARD_OPTION_10
        GAME_BOARD_OPTION_10,
#endif
#ifdef GAME_BOARD_OPTION_11
        GAME_BOARD_OPTION_11,
#endif
#ifdef GAME_BOARD_OPTION_12
        GAME_BOARD_OPTION_12,
#endif
        nullptr};
    g_boardOptions.clear();
    for (const char *const *text = kTexts; *text; text++) {
        BoardOption &option = g_boardOptions.emplace_back();
        if (!ParseBoardOption(*text, option, error)) {
            g_boardOptions.clear();
            return false;
        }
        option.choices.push_back("As the board is set");
        for (const std::string &name : option.names) {
            option.choices.push_back(name.c_str());
        }
    }
    return true;
}

// The DIP switches as the Board page's choices have them: the board's, with each chosen option's bits put in
void ApplyBoardOptions(Machine &machine) {
    uint8_t dip[3];
    std::copy(machine.DipAsSet(), machine.DipAsSet() + 3, dip);
    for (const BoardOption &option : g_boardOptions) {
        const int choice = FeatureValue(option.name.c_str());
        if (choice <= 0 || choice > static_cast<int>(option.values.size())) {
            continue;
        }
        const uint8_t mask = static_cast<uint8_t>(((1u << (option.high - option.low + 1)) - 1) << option.low);
        dip[option.bank] = static_cast<uint8_t>((dip[option.bank] & ~mask) | ((option.values[choice - 1] << option.low) & mask));
    }
    std::copy(dip, dip + 3, machine.dip);
}

// The cheats that game.cfg declares (cheat_1 to cheat_16): writes to the work RAM, made before every frame while the
// cheat is on, on a "Cheats" page of the menu and the launcher. Each line is
//   name | title | description | [when ADDR.s=VAL | ] choice: ADDR.s=VAL ADDR.s=VAL ... | choice: ...
// (hex; s is b, w or l; "when ADDR.s!=VAL" too). A cheat with one choice (On) is switched on and off.
namespace {
    struct RamWrite {
        uint32_t address = 0;
        char size = 'b';
        uint32_t value = 0;
    };
    struct Cheat {
        std::string name, title, description;
        bool when = false, whenNot = false;
        RamWrite condition;
        std::vector<std::string> names;
        std::vector<std::vector<RamWrite>> writes;
        std::vector<const char *> choices; // ("Off", then the names)
    };
    std::deque<Cheat> g_cheats; // (a deque: Feature keeps pointers into these strings)

    // "ADDR.s=VAL" (or "!=" when `notEqual` may be given); false if it is not that, or not in the work RAM
    bool ParseRamWrite(const std::string &text, RamWrite &write, bool *notEqual = nullptr) {
        char *end;
        write.address = static_cast<uint32_t>(strtoul(text.c_str(), &end, 16));
        if (end == text.c_str() || end[0] != '.' || (end[1] != 'b' && end[1] != 'w' && end[1] != 'l')) {
            return false;
        }
        write.size = end[1];
        const char *rest = end + 2;
        if (notEqual) {
            *notEqual = rest[0] == '!';
            if (*notEqual) {
                rest++;
            }
        }
        if (rest[0] != '=' || !rest[1]) {
            return false;
        }
        const unsigned long long value = strtoull(rest + 1, &end, 16);
        const unsigned long long limit = write.size == 'b' ? 0xFF : write.size == 'w' ? 0xFFFF : 0xFFFFFFFFull;
        const int bytes = write.size == 'b' ? 1 : write.size == 'w' ? 2 : 4;
        if (*end || value > limit || write.address < 0xFF0000 || write.address + bytes - 1 > 0xFFFFFF ||
            (bytes > 1 && (write.address & 1))) {
            return false;
        }
        write.value = static_cast<uint32_t>(value);
        return true;
    }

    bool ParseCheat(const char *text, Cheat &cheat, std::string &error) {
        std::vector<std::string> fields;
        const std::string line = text;
        for (size_t at = 0; at <= line.size();) {
            const size_t bar = std::min(line.find('|', at), line.size());
            fields.push_back(Trimmed(line.substr(at, bar - at)));
            at = bar + 1;
        }
        cheat.name = fields[0];
        const std::string what = "game.cfg's cheat " + (cheat.name.empty() ? std::string("\"") + text + "\"" : cheat.name);
        if (fields.size() < 4 || cheat.name.empty()) {
            error = what + ": name | title | description | [when ADDR.s=VAL |] choice: ADDR.s=VAL ...";
            return false;
        }
        cheat.title = fields[1];
        cheat.description = fields[2];
        size_t n = 3;
        if (fields[n].rfind("when ", 0) == 0) {
            cheat.when = true;
            if (!ParseRamWrite(Trimmed(fields[n].substr(5)), cheat.condition, &cheat.whenNot)) {
                error = what + ": the condition \"" + fields[n] + "\" is not when ADDR.s=VAL (or !=) in the work RAM, FF0000-FFFFFF";
                return false;
            }
            n++;
        }
        if (n >= fields.size()) {
            error = what + ": it has no choice (choice: ADDR.s=VAL ...)";
            return false;
        }
        for (; n < fields.size(); n++) {
            const size_t colon = fields[n].find(':');
            std::vector<RamWrite> writes;
            std::istringstream words(colon == std::string::npos ? std::string() : fields[n].substr(colon + 1));
            std::string word;
            while (words >> word) {
                RamWrite write;
                if (!ParseRamWrite(word, write)) {
                    error = what + ": \"" + word + "\" is not ADDR.s=VAL (s: b, w or l; a word or long at an even address) in the work RAM, FF0000-FFFFFF";
                    return false;
                }
                writes.push_back(write);
            }
            if (colon == std::string::npos || colon == 0 || writes.empty()) {
                error = what + ": the choice \"" + fields[n] + "\" is not name: ADDR.s=VAL ...";
                return false;
            }
            cheat.names.push_back(Trimmed(fields[n].substr(0, colon)));
            cheat.writes.push_back(writes);
        }
        return true;
    }

    uint32_t RamValue(const RamWrite &at) {
        return at.size == 'b' ? Ram8(at.address) : at.size == 'w' ? Ram16(at.address) : Ram32(at.address);
    }
} // namespace

// Reads game.cfg's cheats (none: no Cheats page); false, with what is wrong, if one cannot be read
bool ReadCheats(std::string &error) {
    static const char *const kTexts[] = {
#ifdef GAME_CHEAT_1
        GAME_CHEAT_1,
#endif
#ifdef GAME_CHEAT_2
        GAME_CHEAT_2,
#endif
#ifdef GAME_CHEAT_3
        GAME_CHEAT_3,
#endif
#ifdef GAME_CHEAT_4
        GAME_CHEAT_4,
#endif
#ifdef GAME_CHEAT_5
        GAME_CHEAT_5,
#endif
#ifdef GAME_CHEAT_6
        GAME_CHEAT_6,
#endif
#ifdef GAME_CHEAT_7
        GAME_CHEAT_7,
#endif
#ifdef GAME_CHEAT_8
        GAME_CHEAT_8,
#endif
#ifdef GAME_CHEAT_9
        GAME_CHEAT_9,
#endif
#ifdef GAME_CHEAT_10
        GAME_CHEAT_10,
#endif
#ifdef GAME_CHEAT_11
        GAME_CHEAT_11,
#endif
#ifdef GAME_CHEAT_12
        GAME_CHEAT_12,
#endif
#ifdef GAME_CHEAT_13
        GAME_CHEAT_13,
#endif
#ifdef GAME_CHEAT_14
        GAME_CHEAT_14,
#endif
#ifdef GAME_CHEAT_15
        GAME_CHEAT_15,
#endif
#ifdef GAME_CHEAT_16
        GAME_CHEAT_16,
#endif
        nullptr};
    g_cheats.clear();
    for (const char *const *text = kTexts; *text; text++) {
        Cheat &cheat = g_cheats.emplace_back();
        if (!ParseCheat(*text, cheat, error)) {
            g_cheats.clear();
            return false;
        }
        cheat.choices.push_back("Off");
        for (const std::string &name : cheat.names) {
            cheat.choices.push_back(name.c_str());
        }
    }
    return true;
}

// The cheats that are on, their writes made (while their condition holds): before every frame the game runs, run-ahead's
// too
void ApplyCheats() {
    for (const Cheat &cheat : g_cheats) {
        const int choice = FeatureValue(cheat.name.c_str());
        if (choice <= 0 || choice > static_cast<int>(cheat.writes.size())) {
            continue;
        }
        if (cheat.when && (RamValue(cheat.condition) == cheat.condition.value) == cheat.whenNot) {
            continue;
        }
        for (const RamWrite &write : cheat.writes[choice - 1]) {
            if (write.size == 'b') {
                SetRam8(write.address, static_cast<uint8_t>(write.value));
            } else if (write.size == 'w') {
                SetRam16(write.address, static_cast<uint16_t>(write.value));
            } else {
                SetRam32(write.address, write.value);
            }
        }
    }
}

// Configuration declarations use the existing feature registry; duplicate names are errors, not a second mechanism.
bool ReadDeclaredFeatures(std::string& error) {
    if (!ReadBoardOptions(error) || !ReadCheats(error)) return false;
    std::set<std::string> names;
    for (const auto& feature : TheGame().features) names.insert(feature.name);
    for (const auto& option : g_boardOptions) {
        if (!names.insert(option.name).second) { error = "duplicate game.cfg feature: " + option.name; return false; }
    }
    for (const auto& cheat : g_cheats) {
        if (!names.insert(cheat.name).second) { error = "duplicate game.cfg feature: " + cheat.name; return false; }
    }
    return true;
}

// Every game's features that come from the port itself (after the game's own: RegisterGame), for the game and
// for the list the launcher asks for (--list-features)
// The board's timing: the port's arcade_timing feature, or what the game's sources say (Game::boardTiming)
bool BoardTimingWanted() {
    return TheGame().boardTiming ? TheGame().boardTiming() : FeatureOn("arcade_timing");
}

void RegisterPortFeatures() {
    // (the board's settings from game.cfg: ReadBoardOptions)
    if (!g_boardOptions.empty()) {
        if (std::none_of(TheGame().pages.begin(), TheGame().pages.end(), [](const Page &page) { return !strcmp(page.name, "Board"); })) {
            TheGame().pages.push_back({"Board", "", "The board's own settings, its DIP switches: each as the board is set unless chosen here."});
        }
        for (const BoardOption &option : g_boardOptions) {
            TheGame().features.push_back({option.name.c_str(), "Board", option.title.c_str(), option.description.c_str(), kFeatureOwn, option.choices});
        }
    }
    // (the cheats from game.cfg: ReadCheats; on the game's own Cheats page, if its sources have one)
    if (!g_cheats.empty()) {
        Game &game = TheGame();
        if (std::none_of(game.pages.begin(), game.pages.end(), [](const Page &page) { return !strcmp(page.name, "Cheats"); })) {
            game.pages.push_back({"Cheats", "", "Changes to the game's memory, for trying things out: each off unless chosen, and they can be switched any time."});
        }
        for (const Cheat &cheat : g_cheats) {
            game.features.push_back({cheat.name.c_str(), "Cheats", cheat.title.c_str(), cheat.description.c_str(), kFeatureOwn, cheat.choices});
        }
    }

    // Run and Gun 2's board settings (EEPROM): the game's GAME OPTIONS, COIN OPTIONS and SOUND OPTIONS, with each
    // option's value as the EEPROM byte holds it.
    if (std::string(GAME_ROM_SET) == "rungun2") {
        auto add = [](const char *name, const char *title, const char *description, std::vector<const char *> choices) {
            TheGame().features.push_back({name, "Juego", title, description, kFeatureOwn, std::move(choices)});
        };
        add("rng2_difficulty", "Dificultad (GAME OPTIONS)",
            "Dificultad del juego; valores 1-8 de la placa (4 MEDIUM es el de fábrica, valor EEPROM 3).",
            Rng2Choices(std::begin(kRng2DifficultyChoices), std::end(kRng2DifficultyChoices)));
        add("rng2_loop", "Rondas / bucle (LOOP SETTING)",
            "Cuántas rondas se juegan por partida (LOOP SETTING de la placa). De fábrica 1 ROUND (valor EEPROM 0).",
            Rng2Choices(std::begin(kRng2LoopChoices), std::end(kRng2LoopChoices)));
        add("rng2_play_time_cpu", "Tiempo de cuarto contra CPU (PLAY TIME CPU)",
            "Duración de cada cuarto contra la CPU (PLAY TIME (CPU), 16 posiciones: Pos.1 = EEPROM 0 ... Pos.16 = EEPROM 15). Formato Xm = minutos y XmYs = minutos/segundos: es el tiempo real con el que arranca el reloj de la placa (baja 1 s por segundo de juego). De fábrica Pos.6 (EEPROM 5) = 3m.",
            Rng2Choices(std::begin(kRng2PlayTimeChoices), std::end(kRng2PlayTimeChoices)));
        add("rng2_play_time_vs", "Tiempo de cuarto 2 jugadores (PLAY TIME VS)",
            "Duración de cada cuarto en partida de dos jugadores (PLAY TIME (VS), 16 posiciones: Pos.1 = EEPROM 0 ... Pos.16 = EEPROM 15). Formato Xm = minutos y XmYs = minutos/segundos: es el tiempo real con el que arranca el reloj de la placa. De fábrica Pos.6 (EEPROM 5) = 3m.",
            Rng2Choices(std::begin(kRng2PlayTimeChoices), std::end(kRng2PlayTimeChoices)));
        add("rng2_continue_final", "Continuar al final (CONTINUE PLAY FOR FINAL)",
            "Permite continuar la partida al terminar el último cuarto. De fábrica SÍ.",
            Rng2Choices(std::begin(kRng2YesNo), std::end(kRng2YesNo)));
        add("rng2_free_continue", "Continuar gratis al ganar (FREE CONTINUE)",
            "Continuación gratuita al ganar. Orden: CPU / VS. De fábrica SÍ / SÍ.",
            Rng2Choices(std::begin(kRng2FreeContinueChoices), std::end(kRng2FreeContinueChoices)));
        add("rng2_free_play", "Juego libre (FREE PLAY)",
            "FREE PLAY: jugar sin monedas. De fábrica NO.",
            Rng2Choices(std::begin(kRng2FreePlayChoices), std::end(kRng2FreePlayChoices)));
        add("rng2_coin_mechanism", "Mecanismo de monedas (COIN MECHANISM)",
            "COMÚN: dos ranuras configuradas por separado (COIN SLOT1/2). INDEPENDIENTE: ajuste COIN SLOTS. De fábrica COMÚN.",
            Rng2Choices(std::begin(kRng2CoinMechanismChoices), std::end(kRng2CoinMechanismChoices)));
        add("rng2_coin_slot1", "Monedas ranura 1 (COIN SLOT1)",
            "Conversión de monedas a créditos de la ranura 1. M = monedas, C = créditos. De fábrica '2M = 1C (medio)': cada moneda da medio crédito y hacen falta dos para jugar.",
            Rng2Choices(std::begin(kRng2CoinChoices), std::end(kRng2CoinChoices)));
        add("rng2_coin_slot2", "Monedas ranura 2 (COIN SLOT2)",
            "Conversión de monedas a créditos de la ranura 2. M = monedas, C = créditos. De fábrica '2M = 1C (medio)': cada moneda da medio crédito y hacen falta dos para jugar.",
            Rng2Choices(std::begin(kRng2CoinChoices), std::end(kRng2CoinChoices)));
        add("rng2_coin_slots_ind", "Monedas modo independiente (COIN SLOTS)",
            "Conversión de monedas de COIN SLOTS, usada cuando COIN MECHANISM está en INDEPENDIENTE. M = monedas, C = créditos. De fábrica '2M = 1C'.",
            Rng2Choices(std::begin(kRng2CoinChoices), std::end(kRng2CoinChoices)));
        add("rng2_premium_start", "Premium Start (PREMIUM START)",
            "Créditos extra para empezar (PREMIUM START de la placa). NO = 1 crédito (fábrica); SÍ1..SÍ4 = 2..5 créditos para empezar.",
            Rng2Choices(std::begin(kRng2PremiumChoices), std::end(kRng2PremiumChoices)));
        add("rng2_continue_credits", "Créditos para continuar (TO CONTINUE)",
            "Créditos necesarios para continuar (1-5; de fábrica 1). Los créditos para empezar que muestra la placa son 1 + este valor + Premium Start.",
            Rng2Choices(std::begin(kRng2ContinueCreditsChoices), std::end(kRng2ContinueCreditsChoices)));
        add("rng2_sound_attract", "Sonido en attract (SOUND IN ATTRACT MODE)",
            "Si suena el modo attract de la placa: siempre (fábrica), cada 4 ciclos o apagado.",
            Rng2Choices(std::begin(kRng2AttractChoices), std::end(kRng2AttractChoices)));
        add("rng2_sound_volume", "Volumen de la placa (SOUND VOLUME)",
            "Volumen interno del juego (SOUND VOLUME de la placa, 0-30; de fábrica 18).",
            Rng2Choices(std::begin(kRng2VolumeChoices), std::end(kRng2VolumeChoices)));
        TheGame().features.push_back({"rng2_wide169", "Gráficos", "Forma de imagen (16:9)",
            "4:3: pantalla arcade original (384x224). 16:9: render panorámico real (512x224).",
            0, {"4:3", "16:9"}});
        TheGame().features.push_back({"rng2_fast_boot", "Juego", "Arranque rápido (sin POST)",
            "Omite el autodiagnóstico inicial (POST) y entra directo al inicio del juego. Desactivado: ejecuta el POST completo para diagnóstico.",
            1, {"Desactivado", "Activado"}});
        TheGame().features.push_back({"rng2_present_fps", "Gráficos", "Frecuencia de presentación",
            "Cadencia de presentación desacoplada de la emulación (59,185 Hz). Nativa, 60, 90, 120 o 144 FPS sin acelerar el juego.",
            0, {"Nativa (59.2 Hz)", "60 FPS", "90 FPS", "120 FPS", "144 FPS"}});
        TheGame().features.push_back({"rng2_rife_interp", "Gráficos", "RIFE continuo (1 pantalla)",
            "Interpolación temporal RIFE en GPU (ncnn/Vulkan) para modo de una pantalla. No altera velocidad, audio ni controles.",
            0, {"Desactivada", "Activada"}});
    }

    // (run_ahead: Port::RunAhead)
    TheGame().features.push_back({"run_ahead", "Game", "Run-ahead",
                                  "Shows the game a frame or two further on than it is, so that what you press is seen sooner than "
                                  "on the board (input lag taken away). The game runs as it does without it; it takes two or three "
                                  "times the processor. Off by itself in the game's own modes beyond fights and training.",
                                  0, {"Off", "1 frame", "2 frames"}});
    // (arcade_timing: machine.h, SetBoardTiming; docs/TIMING.md. Not for a game whose sources decide it: Game::boardTiming)
    if (!TheGame().boardTiming) {
        TheGame().features.push_back({"arcade_timing", "Game", "Arcade timing",
                                      "The processor runs as on the arcade board, waiting for its memory and giving the bus to the "
                                      "video chip, so the game slows down where and as much as the board does (big supers, busy "
                                      "screens). Off: it has every clock, and the game seldom slows. Checked frame by frame against "
                                      "a cycle-exact model of the board. In training mode, the game's other modes, widescreen and "
                                      "with cheats on, the port's own code for some routines runs, and the timing there is close "
                                      "but not exact.",
                                      0});
    }
    // (rapid_fire: Port::RapidFire)
    TheGame().features.push_back({"rapid_fire", "Game", "Rapid fire",
                                  "A button held down is pressed again and again (fifteen times a second), for the first button or "
                                  "for all of them. The first press is seen at once, as without it.",
                                  0, {"Off", "First button", "Every button"}});
    // (display_*: how the picture is fitted to the window, present.h; the first of each is how it always was)
    TheGame().features.push_back({"display_scaling", "Display", "Scaling",
                                  "Sharp: as large as fits, each pixel a crisp block. Whole pixels: every pixel the same whole "
                                  "number of the screen's pixels tall (a border round it). Smooth: softened all over.",
                                  0, {"Sharp", "Whole pixels", "Smooth"}});
    TheGame().features.push_back({"display_shape", "Gráficos", "Forma de imagen",
                                  "4:3: como mostraba el monitor arcade. 16:9: panorámico real, sin estiramiento ni recorte.",
                                  0, {"4:3", "16:9"}});
    if (std::string(GAME_ROM_SET) == "rungun") {
        TheGame().features.push_back({"rg_fx_shadows", "Gráficos", "Sombras mejoradas",
                                      "Sombras suaves coloreadas y proyectadas según la perspectiva de la cancha.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_fx_reflections", "Gráficos", "Reflejos en parqué",
                                      "Reflejos sutiles de jugadores y balón enmascarados sobre la madera de la cancha.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_fx_lighting", "Gráficos", "Iluminación de pabellón",
                                      "Focos cenitales, viñeteado sutil, luz de borde (rim) y destellos en mates.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_fx_bloom", "Gráficos", "Bloom selectivo",
                                      "Resplandor suave sobre zonas brillantes sin afectar a la nitidez del HUD.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_fx_particles", "Gráficos", "Partículas ambientales",
                                      "Motas de polvo bajo focos, polvo al correr, flashes de público y chispas.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_fx_trails", "Gráficos", "Estelas de movimiento",
                                      "Estelas sutiles de movimiento rápido para una sensación más fluida.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_present_smooth", "Gráficos", "Suavizado de presentación",
                                      "Presenta a la cadencia de la pantalla (fase F1: sin sintetizar frames). La emulación, el audio y la imagen original no cambian; apagado, el comportamiento anterior.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_audio_reverb", "Sonido", "Reverb hardware (K054539)",
                                      "La reverberación de pabellón de los dos chips K054539, como en la placa y en MAME (volumen y retardo por canal). Apagado: mezcla seca como antes.", 1, {"Off", "On"}});
        TheGame().features.push_back({"rg_gpu_interp", "Gráficos", "Interpolación GPU (RIFE expr.)",
                                      "Experimental: poses intermedias por IA (RIFE/ncnn) en los huecos entre frames, con detección de cortes y vuelta a la interpolación CPU. Requiere el modelo en models/rife-v4.6. Apagado por defecto.", 0, {"Off", "On"}});
        TheGame().features.push_back({"rg_rife_mid", "Gráficos", "RIFE continuo (expr.)",
                                      "Con la interpolación GPU activada: un morph RIFE en casi cada frame (la inferencia corre en paralelo al siguiente Tick, sin frenar el juego), para que las poses intermedias se vean en monitores de 60 Hz. Añade ~1 frame de latencia de presentación.", 0, {"Off", "On"}});
    }
    // (display_turn: a vertical game only, Turned)
    if (TheGame().vertical) {
        TheGame().features.push_back({"display_turn", "Display", "Picture turned",
                                      "The game was made for a monitor stood on end. Upright: its picture stood up in the window, as "
                                      "the cabinet showed it. On its side: as the board draws it, for a screen turned on its side.",
                                      0, {"Upright", "On its side"}});
    }
    // (display_shader: Port::ShaderPreset, shading.h; the presets are in shaders/ beside the program, kShaderPresets.
    // librashader is in each release, tools/librashader.sh; on Android the presets are unpacked by GameActivity.java)
    TheGame().features.push_back({"display_shader", "Gráficos", "Filtro de imagen",
                                  "La imagen se dibuja a través de uno de los shaders de RetroArch.",
                                  kFeatureMenuChoices,
                                  {"Desactivado", "CRT", "CRT Lottes", "CRT Royale", "CRT Guest", "CRT Light", "Scanlines: suaves",
                                   "Scanlines: fuertes", "Scanlines: OSSC", "Scanlines: oscuras", "xBRZ", "ScaleFX", "Personalizado"}});
    // (zoom: the camera, port/zoom.h, from the menu as well as the zoom's buttons; for this run only, as they are)
    if (Zoom::Possible()) {
        TheGame().features.push_back({"zoom", "Gráficos", "Zoom",
                                      "La imagen se muestra ampliada sobre un luchador.",
                                      kFeatureSession, {"Desactivado", "Jugador 1", "Jugador 2", "Ambos luchadores", "Por distancia"}});
    }
    // (online play's readout, each player's own: Port::Shown)
    TheGame().features.push_back({"online_ping", "Online", "Ping",
                                  "During an online match, the time a packet takes to the other player and back (the farthest of "
                                  "them, with more than two machines), at the bottom of the picture (\"PING 42 ms\").",
                                  kFeatureEnhanced});
    TheGame().commands.push_back({"online_host", "Online", "Host a match",
                                  "Others can join you online while you play on as you like (modes, the menu, save states): "
                                  "the match's code is at the bottom of the screen to give them, and with your name from the "
                                  "launcher's Online page it's in the lobby too. When someone joins, the game starts over "
                                  "for the match. This row again stops hosting.",
                                  nullptr});
    // (names: shown unless hidden, whatever the preset, so a switch that hides them)
    TheGame().features.push_back({"online_hide_names", "Online", "Hide names",
                                  "During an online match, each player's name is under their life bar (the name each gave on "
                                  "the launcher's Online page): this hides them.",
                                  0});
    TheGame().features.push_back({"online_delay", "Online", "Input delay",
                                  "During an online match, how many frames each player's own controls are held back, at the bottom "
                                  "of the picture (\"DELAY 2\"): the host chooses it.",
                                  0});
    // (a match of four, tag team's 2 vs 2 on the host: the people at each machine, netplay.h)
    if (std::any_of(TheGame().features.begin(), TheGame().features.end(), [](const Feature &f) { return !strcmp(f.name, tag::kFeature); })) {
        TheGame().features.push_back({"online_people", "Online", "People at this machine",
                                      "In an online match of four (Tag team at 2 vs 2 on the host): 1, each of the four on their own "
                                      "machine, or 2, with this machine's player 1 and player 2 controls (two machines of two, or one "
                                      "of two with two of one). The match begins when all four are there. In a match of two, one at "
                                      "each machine.",
                                      0, {"1", "2"}});
    }
    // (display_picture: the GPU's picture, --video gpu, unless the CPU's is chosen, --video native; docs/NATIVE_VIDEO.md; read
    // as the game starts. It was display_gpu, off by default, while the GPU's was a test.)
    TheGame().features.push_back({"display_picture", "Gráficos", "Imagen dibujada por",
                                  "GPU: la imagen se dibuja en la tarjeta gráfica. CPU: cada frame se dibuja por el procesador. "
                                  "Tiene efecto al iniciar el juego.",
                                  0, {"GPU", "CPU"}});
    // (display_vsync: Presenter::SetVsync, issue #185)
    TheGame().features.push_back({"display_vsync", "Gráficos", "VSync",
                                  "Cada imagen se muestra al refrescar la pantalla, evitando tearing. El juego mantiene el ritmo "
                                  "de la placa (59.64 fps). Desactivado: cada imagen se muestra en cuanto se genera.",
                                  0});
    TheGame().features.push_back({"window_size", "Gráficos", "Tamaño de ventana",
                                  "Tamaño inicial de la ventana en modo ventana.",
                                  0, {"3x", "2x", "4x", "5x", "6x"}});
    // (custom_soundtrack: soundtrack.h; for a game whose sources say where its sound program's songs are)
    if (TheGame().songCount) {
        TheGame().features.push_back({"custom_soundtrack", "Sound", "Custom soundtrack",
                                      "Plays your own music files in place of the board's music; the sound effects and voices are "
                                      "the board's. Files named for the game's songs (songs.txt in the folder lists them) replace "
                                      "those songs; a folder of any other music plays as a playlist, one file after another. The "
                                      "folder is chosen on the launcher's game page. Shuffled: the playlist in a random order.",
                                      kFeatureEnhanced, {"Off", "On", "On, shuffled"}});
    }
}

Scaling DisplayScaling() {
    return static_cast<Scaling>(std::clamp(FeatureValue("display_scaling"), 0, 2));
}
Shape DisplayShape() {
    int v = FeatureValue("display_shape");
    if (v == 0) return Shape::Arcade;
    if (v == 1) return Shape::SixteenNine;
    return Shape::Arcade;
}
bool Turned() {
    return TheGame().vertical && FeatureValue("display_turn") == 0;
}
void TurnPicture(const uint32_t *pixels, int across, std::vector<uint32_t> &out) {
    // (a quarter to the left: the picture's right edge becomes its top)
    const int rows = Video::kHeight;
    out.resize(static_cast<size_t>(across) * rows);
    for (int y = 0; y < rows; y++) {
        const uint32_t *from = pixels + static_cast<size_t>(y) * across;
        for (int x = 0; x < across; x++) {
            out[static_cast<size_t>(across - 1 - x) * rows + y] = from[x];
        }
    }
}
int WindowSize() {
    static const int kTimes[] = {3, 2, 4, 5, 6};
    return kTimes[std::clamp(FeatureValue("window_size"), 0, 4)];
}

#ifdef GAME_REGION_AT
namespace {
    // Where the region is in the code, not the header (game.cfg's region_at: an instruction `move.w #region,d16(a5)`):
    // the translated code has the game's own set's region in it, so once the instruction is past, its variable is
    // given the one the program as it is now has there (another region's set, or online the host's: Netplay)
    uint32_t g_regionAt = 0;
    bool AfterRegion(M68K &c) {
        const uint8_t *op = ProgramOpcodes(g_regionAt);
        const int16_t variable = static_cast<int16_t>((op[4] << 8) | op[5]);
        SetRam16((c.a[5] + variable) & 0xFFFFFF, static_cast<uint16_t>((op[2] << 8) | op[3]));
        return false;
    }
    void RegisterRegion(uint32_t at) {
        const uint8_t *op = ProgramOpcodes(at);
        if (((op[0] << 8) | op[1]) != 0x3B7C) {
            fprintf(stderr, "region_at %06X: not move.w #region,d16(a5)\n", at);
            return;
        }
        g_regionAt = at;
        AddHook(at + 6, "Region", AfterRegion);
    }
} // namespace
#endif

bool Port::Init(std::string &error) {
#ifndef GAME_BOARD
#define GAME_BOARD ""
#endif
#ifndef GAME_CPS_B
#define GAME_CPS_B ""
#endif
#ifndef GAME_KEY
#define GAME_KEY ""
#endif
#ifndef GAME_OTHER_SET
#define GAME_OTHER_SET ""
#endif
#ifndef GAME_GFX_MAP
#define GAME_GFX_MAP ""
#endif
    RomList list = ParseRomList(GAME_PROGRAM, GAME_GRAPHICS, GAME_SOUND_PROGRAM, GAME_SAMPLES, GAME_KEY, GAME_ROM_SET, GAME_ROM_PARENT,
                                GAME_BOARD, GAME_CPS_B, GAME_OTHER_SET);
    if (!ParseGfxMap(GAME_GFX_MAP, list.board)) {
        error = "game.cfg's gfx_map cannot be read";
        return false;
    }
#ifdef GAME_CPS_B_MULTIPLY
    {
        // (the chip's multiplier, where it has it: two factors' offsets, then the product's low and high words')
        unsigned f1, f2, lo, hi;
        if (sscanf(GAME_CPS_B_MULTIPLY, "%x %x %x %x", &f1, &f2, &lo, &hi) != 4 || (f1 | f2 | lo | hi) > 0x3E ||
            ((f1 | f2 | lo | hi) & 1)) {
            error = "game.cfg's cps_b_multiply is four even hex byte offsets (the factors', then the product's low and high)";
            return false;
        }
        list.board.multFactor[0] = static_cast<uint8_t>(f1);
        list.board.multFactor[1] = static_cast<uint8_t>(f2);
        list.board.multResult[0] = static_cast<uint8_t>(lo);
        list.board.multResult[1] = static_cast<uint8_t>(hi);
    }
#endif
#ifdef GAME_CPU_CLOCK
    char* clockEnd = nullptr;
    list.board.cpuClock = static_cast<int>(strtol(GAME_CPU_CLOCK, &clockEnd, 10));
    // (a CPS-1's 68000 is a 10 or 12 MHz one; a Run&Gun board's is a 16 MHz one, 32 MHz XTAL / 2; GX Type 4 is 24 MHz)
    if (!*GAME_CPU_CLOCK || *clockEnd ||
        (list.board.cpuClock != 10 && list.board.cpuClock != 12 && 
         !(list.board.rungun && list.board.cpuClock == 16) &&
         !(list.board.gxtype4 && list.board.cpuClock == 24))) {
        error = "game.cfg's cpu_clock is 10 or 12 (MHz), or 16 for a Run&Gun board";
        return false;
    }
#endif
#ifdef GAME_DIP
    {
        unsigned a, b, c;
        if (sscanf(GAME_DIP, "%x %x %x", &a, &b, &c) != 3 || a > 0xFF || b > 0xFF || c > 0xFF) {
            error = "game.cfg's dip is three hex bytes (banks A, B and C)";
            return false;
        }
        list.board.dip[0] = static_cast<uint8_t>(a);
        list.board.dip[1] = static_cast<uint8_t>(b);
        list.board.dip[2] = static_cast<uint8_t>(c);
    }
#endif
    // Auto-detect ROM path when not given or default (rom) doesn't exist
    if (opt.romPath.empty() || opt.romPath == "rom") {
        std::error_code _ec;
        // Always try auto-detect for the default "rom" path
        bool needDetect = true;
        if (opt.romPath == "rom" && std::filesystem::exists(opt.romPath, _ec) && std::filesystem::is_directory(opt.romPath, _ec)) {
            // Check if ROM files are directly in "rom" or in "rom/rungun"
            std::error_code ec2;
            if (std::filesystem::exists("rom/247eaa03.bin", ec2)) {
                needDetect = false;
            }
        }
        if (needDetect) {
        const char *base = SDL_GetBasePath();
        // Candidates use the set's real name (gen/game_info.h): "rungun2" for this build, with
        // "rungun" kept for compatibility with an RnG1-style folder layout beside the EXE.
        static const char *const kSetNames[] = {GAME_ROM_SET, "rungun"};
        std::vector<std::string> candidates;
        if (base) {
            for (const char *set : kSetNames) {
                candidates.push_back(std::string(base) + "rom/" + set);
                candidates.push_back(std::string(base) + "roms/" + set);
                candidates.push_back(std::string(base) + set);
                candidates.push_back(std::string(base) + "../rom/" + set);
                candidates.push_back(std::string(base) + "../../rom/" + set);
                candidates.push_back(std::string(base) + "../../cps2recomp/rom/" + set);
            }
        }
        for (const char *set : kSetNames) {
            candidates.push_back(std::string("rom/") + set);
            candidates.push_back(std::string("roms/") + set);
            candidates.push_back(set);
        }
        bool found = false;
        for (const auto &c : candidates) {
            std::error_code ec;
            if (std::filesystem::exists(c, ec) && std::filesystem::is_directory(c, ec)) {
                opt.romPath = c;
                found = true;
                break;
            }
        }
        // Loose files beside the EXE, or in the double click's working directory, are supported too, but only when
        // the set is really there: do not claim an unrelated folder just because it has no rungun/ subdirectory.
        if (!found) {
            auto hasProgram = [&](const std::string &dir) {
                std::error_code ec;
                return std::filesystem::exists(dir, ec) && std::filesystem::is_directory(dir, ec) &&
                       (list.program.empty() ||
                        std::filesystem::exists(std::filesystem::path(dir) / list.program[0].name, ec));
            };
            if (base && hasProgram(base)) {
                opt.romPath = base;
                found = true;
            } else if (hasProgram(".")) {
                opt.romPath = ".";
                found = true;
            }
        }
        // A set kept as a single zip beside the EXE (a double click's working directory is the EXE's folder):
        // LoadRomSet takes a zip path directly and finds files in it by checksum. Try it after extracted folders.
        if (!found) {
            std::vector<std::string> zips;
            if (base) {
                zips.push_back(std::string(base) + GAME_ROM_SET ".zip");
                zips.push_back(std::string(base) + "rungun.zip");
                zips.push_back(std::string(base) + "../data/roms/" GAME_ROM_SET ".zip");
                zips.push_back(std::string(base) + "rom/" GAME_ROM_SET ".zip");
                zips.push_back(std::string(base) + "roms/" GAME_ROM_SET ".zip");
                zips.push_back(std::string(base) + GAME_ROM_SET "/" GAME_ROM_SET ".zip");
            }
            zips.push_back(GAME_ROM_SET ".zip");
            zips.push_back("rungun.zip");
            zips.push_back("rom/" GAME_ROM_SET ".zip");
            zips.push_back("roms/" GAME_ROM_SET ".zip");
            for (const auto &c : zips) {
                std::error_code ec;
                if (std::filesystem::exists(c, ec) && !std::filesystem::is_directory(c, ec)) {
                    opt.romPath = c;
                    break;
                }
            }
        }
        }
    }
    if (!LoadRomSet(opt.romPath, list, roms, error)) {
        return false;
    }
    if (!roms.name.empty()) {
        fprintf(stderr, "%s: the set %s (%s)\n", GAME_NAME, roms.set.c_str(), roms.name.c_str());
    }
#ifdef GAME_EXTRA_SET
    // Another set the game reads (another game made from the same program, say): from --rom2, or beside --rom
    {
        const RomList extra = ParseRomList(GAME_EXTRA_PROGRAM, GAME_EXTRA_GRAPHICS, GAME_EXTRA_SOUND_PROGRAM, GAME_EXTRA_SAMPLES,
                                           GAME_EXTRA_KEY, GAME_EXTRA_SET, GAME_EXTRA_SET);
        std::string path = opt.extraRomPath;
        if (path.empty()) {
            std::string folder = opt.romPath;
            while (!folder.empty() && folder.back() == '/') {
                folder.pop_back();
            }
            const size_t slash = folder.find_last_of('/');
            folder = slash == std::string::npos ? "." : folder.substr(0, slash);
            path = folder + "/" + GAME_EXTRA_SET;
        }
        std::string extraError;
        if (!LoadRomSet(path, extra, extraRoms, extraError) && !LoadRomSet(path + ".zip", extra, extraRoms, extraError)) {
            error = std::string("the ROM set ") + GAME_EXTRA_SET + " is needed too: " + extraError;
            return false;
        }
    }
#endif
#ifdef GAME_GUEST_TABLE
    // Boards of other games run beside this one (runtime/guest.h): each from --guest ID=PATH, or beside --rom (by the
    // game's id, or its set's name). None is needed: without one, the game's sources leave out what they would show of it.
    {
        std::string folder = opt.romPath;
        while (!folder.empty() && folder.back() == '/') {
            folder.pop_back();
        }
        const size_t slash = folder.find_last_of('/');
        folder = slash == std::string::npos ? "." : folder.substr(0, slash);
        static const GuestGame kGuests[] = GAME_GUEST_TABLE;
        for (const GuestGame &guest : kGuests) {
            const auto given = opt.guestRomPaths.find(guest.id);
            std::string guestError;
            const bool loaded = given != opt.guestRomPaths.end()
                                    ? LoadGuest(guest, given->second, guestError)
                                    : LoadGuest(guest, folder + "/" + guest.id, guestError) || LoadGuest(guest, folder + "/" + guest.set, guestError);
            if (loaded) {
                fprintf(stderr, "%s: the set %s too (%s)\n", GAME_NAME, guest.set, guest.name);
#ifdef GAME_GUEST_VIDEO
                // (its board's own records: its game's instructions that write the video's registers, watched)
                struct GuestVideo {
                    const char *id, *writes;
                };
                static const GuestVideo kVideo[] = GAME_GUEST_VIDEO;
                for (const GuestVideo &v : kVideo) {
                    Machine *board = cps2recomp::Guest(guest.id);
                    if (board && std::string(v.id) == guest.id) {
                        RegisterGuestVideoLifts(guest.id, v.writes, board->cpu.opcodes, board->cpu.romSize);
                        board->nativeVideo.checkName = std::string("video check, ") + guest.id;
                    }
                }
#endif
            } else {
                fprintf(stderr, "%s: without %s (%s): %s\n", GAME_NAME, guest.set, guest.name, guestError.c_str());
            }
        }
    }
#endif
    machine = std::make_unique<Machine>(roms);
    machine->cpuSpeed = opt.cpuSpeed > 0 ? opt.cpuSpeed : 1;
    SetRam(machine->ram.data(), machine->videoRam.data());
    SetProgram(roms.program.data(), static_cast<uint32_t>(roms.program.size()));
    SetProgramOpcodes(roms.opcodes.data());
#ifdef GAME_EXTRA_SET
    {
        const uint32_t base = static_cast<uint32_t>(strtoul(GAME_EXTRA_BASE, nullptr, 16));
        machine->SetExtraProgram(&extraRoms, base);
        SetExtraProgram(extraRoms.program.data(), extraRoms.opcodes.data(), static_cast<uint32_t>(extraRoms.program.size()), base);
        SetExtraSound(machine->extraSound.get());
    }
#endif
    SetEeprom(&machine->eeprom);
    RegisterGame();
#ifdef GAME_REGION_AT
    RegisterRegion(static_cast<uint32_t>(strtoul(GAME_REGION_AT, nullptr, 16)));
#endif
    machine->cpu.pointerFrom = PointerLoads(machine->cpu.extraLow, machine->cpu.extraHigh);
    machine->cpu.keepHistory = getenv("CPS2RECOMP_PC_HISTORY") != nullptr;
    std::string definitionError;
    if (!ReadDeclaredFeatures(definitionError)) {
        fprintf(stderr, "%s\n", definitionError.c_str());
        error = definitionError;
        return false;
    }
    RegisterPortFeatures();
    LoadFeatures(opt.settingsPath, opt.features);
    // Volume is stored as a precise 0-100 percentage; migrate the previous ten-step 0-10 format once.
    if (!opt.settingsPath.empty()) {
        recomp::Ini settings(opt.settingsPath);
        settings.load();
        bool changed = recomp::PruneExtraPlayers(settings, std::atoi(GAME_PLAYERS), 4);
        const std::string volume = settings.get("features", "volume");
        const bool percentUnits = settings.get("features", "volume_units") == "percent";
        const int parsed = volume.empty() ? 100 : std::atoi(volume.c_str());
        menu.volume = std::clamp(percentUnits ? parsed : parsed * 10, 0, 100);
        if (volume.empty() || !percentUnits || parsed != menu.volume) {
            settings.set("features", "volume", std::to_string(menu.volume));
            settings.set("features", "volume_units", "percent");
            changed = true;
        }
        if (changed) settings.save();
    }
    // (during an online match, the menu leaves alone what the match decides for both players: Netplay::MatchDecides)
    menu.matchDecides = [this](size_t feature) {
        return net && !connecting && feature < TheGame().features.size() && Netplay::MatchDecides(TheGame().features[feature]);
    };
    // The 68000 and the Z80 are run the same way; each falls back to its interpreter if the build has no
    // translated code for it
    if (opt.cpu.empty()) {
        opt.cpu = HasNativeCode() || HasZ80Code() ? "native" : "interp";
    }
    if (opt.cpu == "native") {
        machine->cpuMode = M68K::Mode::Native;
        machine->soundMode = Z80::Mode::Native;
    } else if (opt.cpu == "blocks") {
        machine->cpuMode = M68K::Mode::Blocks;
        machine->soundMode = Z80::Mode::Blocks;
    } else if (opt.cpu == "interp") {
        machine->cpuMode = M68K::Mode::Interpreter;
        machine->soundMode = Z80::Mode::Interpreter;
    } else if (opt.cpu == "check") {
        machine->cpuMode = M68K::Mode::Check;
        machine->soundMode = Z80::Mode::Check;
    } else {
        error = "--cpu: native, blocks, interp or check";
        return false;
    }
    // The sound program as ordinary code where there is one for it, unless the Z80's code is what is being
    // looked at
    if (opt.sound.empty()) {
        opt.sound = machine->soundDriver && opt.cpu == "native" && opt.recordEntries.empty() ? "driver" : "z80";
    }
    if (opt.sound == "z80") {
        machine->soundSide = Machine::SoundSide::Z80;
    } else if ((opt.sound == "driver" || opt.sound == "check") && machine->soundDriver) {
        machine->soundSide = opt.sound == "driver" ? Machine::SoundSide::Driver : Machine::SoundSide::Check;
    } else {
        error = machine->soundDriver ? "--sound: driver, z80 or check" : "--sound: this game's sound program is not one there is a driver for";
        return false;
    }
    machine->soundCpu.recording = !opt.recordEntries.empty();
    SetRewrites(opt.checkRewrites, opt.noRewrites);
    // The picture at the game's level (docs/NATIVE_VIDEO.md): the shared rewrites of Capcom's video library
    if (opt.video == "check" || opt.video == "gpu-check") {
        machine->nativeVideo.checking = true;
#ifdef GAME_GUEST_TABLE
        // (the guests' boards' records checked too)
        static const GuestGame kCheckedGuests[] = GAME_GUEST_TABLE;
        for (const GuestGame &guest : kCheckedGuests) {
            if (Machine *board = cps2recomp::Guest(guest.id)) {
                board->nativeVideo.checking = true;
            }
        }
#endif
    }
    // The machine's picture drawn from the game's side's records, a line at a time, not by video.cpp, unless the board's
    // is asked for (--video board) or the checks compare the two
    // (the GPU's picture unless the CPU's is asked for: --video native, cpu or board, or the Display page's choice)
    if (opt.video == "cpu") {
        opt.video = "native";
    }
    const bool gpu = opt.video == "gpu" || (opt.video.empty() && FeatureValue("display_picture") == 0);
    if (opt.video == "native" || gpu || opt.video.empty()) {
        machine->nativeVideo.recording = true;
        machine->nativeVideo.drawsPicture = true;
#ifdef GAME_GUEST_TABLE
        // (the guests' boards' pictures too, from their own records)
        static const GuestGame kNativeGuests[] = GAME_GUEST_TABLE;
        for (const GuestGame &guest : kNativeGuests) {
            if (Machine *board = cps2recomp::Guest(guest.id)) {
                board->nativeVideo.recording = true;
                board->nativeVideo.drawsPicture = true;
            }
        }
#endif
    }
    if (gpu) {
        // (the window's picture drawn on the GPU from the native records, the frames the GPU draws: frontend_sdl.cpp)
        machine->nativeVideo.recording = true;
        gpuWanted = true;
        machine->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
            static_cast<port::GpuPicture *>(user)->Keep(frame);
        };
        machine->nativeVideo.frameUser = &gpuPicture;
        gpuPicture.guestBehind = &machine->guestBehind;
        gpuPicture.guestShift = &machine->guestShift;
#ifdef GAME_GUEST_TABLE
        // (the guests' boards' frames too, for their stages drawn under the game's objects)
        static const GuestGame kDrawnGuests[] = GAME_GUEST_TABLE;
        for (const GuestGame &guest : kDrawnGuests) {
            if (Machine *board = cps2recomp::Guest(guest.id)) {
                GuestPicture g;
                g.picture = std::make_unique<GpuPicture>();
                g.roms = cps2recomp::GuestRoms(guest.id);
                g.id = guest.id;
                board->nativeVideo.recording = true;
                board->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
                    static_cast<port::GpuPicture *>(user)->Keep(frame);
                };
                board->nativeVideo.frameUser = g.picture.get();
                gpuPicture.AddGuest(g.picture.get());
                guestPictures.push_back(std::move(g));
            }
        }
#endif
    }
    if (!opt.video.empty() && opt.video != "board" && opt.video != "native" && opt.video != "gpu" && opt.video != "check" &&
        opt.video != "gpu-check") {
        error = "--video: gpu, native (or cpu), board, check or gpu-check";
        return false;
    }
    RegisterVideoLifts();
    if (opt.video == "gpu-check") {
        // (each frame drawn on the GPU as well, on a device of the check's own, no window: port/gpu_picture.h)
        static port::GpuPicture checkPicture;
        std::string gpuError;
        if (!checkPicture.Open(nullptr, roms.graphics.data(), roms.graphics.size(), gpuError) ||
            (!extraRoms.graphics.empty() && !checkPicture.SetExtraGraphics(extraRoms.graphics.data(), extraRoms.graphics.size(), gpuError))) {
            error = "--video gpu-check: " + gpuError;
            return false;
        }
        g_gpuPicture = &checkPicture;
        checkPicture.guestBehind = &machine->guestBehind;
        checkPicture.guestShift = &machine->guestShift;
#ifdef GAME_GUEST_TABLE
        static const GuestGame kCheckedGpuGuests[] = GAME_GUEST_TABLE;
        for (const GuestGame &guest : kCheckedGpuGuests) {
            Machine *board = cps2recomp::Guest(guest.id);
            const RomSet *guestRoms = cps2recomp::GuestRoms(guest.id);
            if (!board || !guestRoms) {
                continue;
            }
            GuestPicture g;
            g.picture = std::make_unique<GpuPicture>();
            g.roms = guestRoms;
            g.id = guest.id;
            if (!g.picture->Open(checkPicture.Device(), guestRoms->graphics.data(), guestRoms->graphics.size(), gpuError)) {
                error = std::string("--video gpu-check: ") + guest.id + ": " + gpuError;
                return false;
            }
            g.picture->checkName = std::string("video gpu-check, ") + guest.id;
            board->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
                static_cast<port::GpuPicture *>(user)->Check(frame);
                static_cast<port::GpuPicture *>(user)->Keep(frame);
            };
            board->nativeVideo.frameUser = g.picture.get();
            checkPicture.AddGuest(g.picture.get());
            guestPictures.push_back(std::move(g));
        }
#endif
        machine->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
            static_cast<port::GpuPicture *>(user)->Check(frame);
            static_cast<port::GpuPicture *>(user)->Keep(frame);
        };
        machine->nativeVideo.frameUser = &checkPicture;
    }
    machine->cpu.watchLow = opt.watchLow;
    machine->cpu.watchHigh = opt.watchHigh;
    machine->cpu.recording = !opt.recordEntries.empty();
    if (opt.eepromPath.empty() && std::string(GAME_ROM_SET) == "rungun") {
        std::filesystem::path eepromPath = "userdata/eeprom.bin";
        if (const char *base = SDL_GetBasePath()) {
            std::filesystem::path executableDir = TextPath(base).lexically_normal();
            if (executableDir.filename().empty()) executableDir = executableDir.parent_path();
            if (executableDir.filename() == "bin") {
                const std::filesystem::path install = executableDir.parent_path();
                std::error_code romCheck;
                if (std::filesystem::is_regular_file(install / "data" / "roms" / "rungun.zip", romCheck)) {
                    const char *playerFolder = std::atoi(GAME_PLAYERS) >= 4 ? "1-4-players" : "1-2-players";
                    eepromPath = install / "userdata" / playerFolder / "eeprom.bin";
                }
            }
        }
        opt.eepromPath = PathText(eepromPath);
        // Migrate legacy saves/eeprom.bin only when the selected data path does not yet exist.
        std::error_code mec;
        if (!std::filesystem::exists(eepromPath, mec)) {
            const std::filesystem::path oldPath = "saves/eeprom.bin";
            if (std::filesystem::exists(oldPath, mec)) {
                std::filesystem::create_directories(eepromPath.parent_path(), mec);
                std::filesystem::copy_file(oldPath, eepromPath, std::filesystem::copy_options::skip_existing, mec);
            }
        }
    }
    if (!opt.eepromPath.empty()) {
        std::vector<uint8_t> data;
        const bool isRungun = std::string(GAME_ROM_SET) == "rungun";
        bool loaded = ReadFile(opt.eepromPath, data) && data.size() == sizeof(machine->eeprom.words);
        bool repairEeprom = false;
        auto loadFactoryEeprom = [&]() {
            std::vector<uint8_t> factory;
            for (const std::string &seed : EepromSeedPaths(opt.romPath)) {
                if (ReadFile(seed, factory) && factory.size() == sizeof(machine->eeprom.words) && RungunEepromChecksumOk(factory.data())) {
                    data = std::move(factory);
                    return true;
                }
            }
            if (cps2recomp::ReadSetFile(opt.romPath, std::string(GAME_ROM_SET) + ".nv", factory) &&
                factory.size() == sizeof(machine->eeprom.words) && RungunEepromChecksumOk(factory.data())) {
                data = std::move(factory);
                return true;
            }
            return false;
        };
        if (!loaded && isRungun) {
            loaded = loadFactoryEeprom();
            repairEeprom = loaded;
        }
        if (isRungun && !loaded) {
            error = "No se encontró una EEPROM de Run and Gun válida ni una NVRAM de fábrica.";
            return false;
        }
        if (loaded && isRungun && !RungunEepromChecksumOk(data.data())) {
            loaded = loadFactoryEeprom();
            repairEeprom = loaded;
            if (!loaded) {
                error = "La EEPROM de Run and Gun no es válida y no se encontró una EEPROM de fábrica para repararla.";
                return false;
            }
        }
        if (loaded) {
            memcpy(machine->eeprom.words, data.data(), data.size());
            if (isRungun) {
                rungunDifficulty = std::clamp<int>(data[0x0B], 0, 7);
                rungunPlayTime = std::clamp<int>(data[0x0C], 0, 11);
                std::error_code cec;
                if (repairEeprom || !std::filesystem::exists(opt.eepromPath, cec)) {
                    std::filesystem::create_directories(std::filesystem::path(opt.eepromPath).parent_path(), cec);
                    SaveRungunEeprom();
                }
            }
        }
    }
    if (std::string(GAME_ROM_SET) == "rungun" && !opt.settingsPath.empty()) {
        recomp::Ini settings(opt.settingsPath);
        settings.load();
        bool changed = false;
        const std::string difficultyText = settings.get("features", "rungun_difficulty");
        const std::string playTimeText = settings.get("features", "rungun_play_time");
        const int desiredDifficulty = difficultyText.empty() ? kRungunDefaultDifficulty
            : std::clamp(std::atoi(difficultyText.c_str()), 0, 7);
        const int desiredPlayTime = playTimeText.empty() ? kRungunDefaultPlayTime
            : std::clamp(std::atoi(playTimeText.c_str()), 0, 11);
        if (difficultyText.empty() || desiredDifficulty != std::atoi(difficultyText.c_str())) {
            settings.set("features", "rungun_difficulty", std::to_string(desiredDifficulty));
            changed = true;
        }
        if (playTimeText.empty() || desiredPlayTime != std::atoi(playTimeText.c_str())) {
            settings.set("features", "rungun_play_time", std::to_string(desiredPlayTime));
            changed = true;
        }
        // Always write the lookup result to RAM at startup, even when the INI and EEPROM bytes match.
        SetEepromGameOptions(desiredDifficulty, desiredPlayTime);
        ApplyEepromGameOptionsToRuntime();
        if (settings.get("features", "rungun_options_pending") == "1") {
            settings.set("features", "rungun_options_pending", "0");
            changed = true;
        }
        if (changed) settings.save();
    } else if (std::string(GAME_ROM_SET) == "rungun") {
        ApplyEepromGameOptionsToRuntime();
    }
    if (std::string(GAME_ROM_SET) == "rungun2") {
        if (!opt.settingsPath.empty()) {
            recomp::Ini ini(opt.settingsPath);
            ini.load();
            if (ini.get("features", "gx4_dip_screens").empty()) {
                SetFeatureValue("gx4_dip_screens", 1);
            }
        } else {
            SetFeatureForNow("gx4_dip_screens", 1);
        }
        ApplyBoardOptions(*machine);
        if (!opt.eepromPath.empty()) {
            StartRng2Options(opt, *machine);
        }
    }
    if (!opt.moviePlay.empty() && !playMovie.Load(opt.moviePlay)) {
        error = "cannot read the movie " + opt.moviePlay;
        return false;
    }
    if (!opt.hashLog.empty()) {
        hashFile = fopen(opt.hashLog.c_str(), "w");
    }
    autoState = opt.autoSeed * 0x9E3779B97F4A7C15ull + 0x1234567ull;
    rollbackTest.random = opt.rollbackTest * 0x9E3779B97F4A7C15ull + 0x89ABCDEull;
    if (TheGame().songCount) {
        machine->soundtrack.FindMusic(roms.soundProgram, TheGame().songTable, TheGame().songCount, TheGame().musicBelow,
                                            TheGame().songAddresses, TheGame().songEntry);
    }
    SoundtrackFollow();
    machine->SetBoardTiming(BoardTimingWanted());
    // Skip arcade POST ("MEMORY CHECK" ROM/RAM/EEPROM test) when fast boot is active,
    // running the real board frames silently so all hardware and EEPROM initialization completes.
    if (opt.stateLoad.empty() && opt.moviePlay.empty() && opt.hashLog.empty() && !opt.hashPicture &&
        !opt.net.hosting && opt.net.address.empty() && !opt.net.watching) {
        const char *skipEnv = std::getenv("CPS2RECOMP_SKIP_BOOT");
        if (std::string(GAME_ROM_SET) == "rungun") {
            const bool skipBoot = skipEnv ? (std::strcmp(skipEnv, "0") != 0) : !opt.headless;
            if (skipBoot) {
                constexpr int kRungunPostFrames = 1105;
                const bool savedDraw = machine->drawing;
                machine->drawing = false;
                for (int i = 0; i < kRungunPostFrames; ++i) {
                    machine->RunFrame();
                    machine->audio.clear();
                }
                machine->drawing = savedDraw;
                machine->rungunFx.ResetTemporalState();
                fprintf(stderr, "rungun: skipped %d POST frames (banner + intro ready)\n", kRungunPostFrames);
            }
        } else if (std::string(GAME_ROM_SET) == "rungun2") {
            const bool skipBoot = skipEnv ? (std::strcmp(skipEnv, "0") != 0)
                                          : (!opt.headless && FeatureValue("rng2_fast_boot") != 0);
            if (skipBoot) {
                constexpr int kRng2PostFrames = 1560;
                const bool savedDraw = machine->drawing;
                machine->drawing = false;
                for (int i = 0; i < kRng2PostFrames; ++i) {
                    machine->RunFrame();
                    machine->audio.clear();
                }
                machine->drawing = savedDraw;
                fprintf(stderr, "rungun2: skipped %d POST frames (intro ready)\n", kRng2PostFrames);
            }
        }
    }
    return true;
}

// The custom soundtrack's folder: the one the launcher chose, or "soundtrack" beside settings.ini
// The Display page's Shader's presets, in the order of its choices after Off (the folders and files of RetroArch's
// slang-shaders, copied to shaders/ beside the program by tools/shaders.py), and before them what Your own is
namespace {
    const char *const kShaderPresets[] = {
        "crt/crt-geom-mini.slangp", "crt/crt-lottes.slangp", "crt/crt-royale.slangp", "crt/crt-guest-advanced-fast.slangp",
        "crt/zfast-crt.slangp", "scanlines/scanline-fract.slangp", "pixel-art-scaling/sharp-bilinear-scanlines.slangp",
        "scanlines/ossc.slangp", "scanlines/integer-scaling-scanlines.slangp",
        "edge-smoothing/xbrz/xbrz-freescale-multipass.slangp", "edge-smoothing/scalefx/scalefx.slangp",
    };
    constexpr int kYourOwnShader = 1 + static_cast<int>(std::size(kShaderPresets));
} // namespace

std::string Port::ShaderPreset() const {
    if (!opt.shader.empty()) {
        return opt.shader;
    }
    const int value = FeatureValue("display_shader");
    std::error_code error;
    if (value == kYourOwnShader) {
        // Shared settings may live one directory above a game's resources; search both locations.
        if (opt.settingsPath.empty()) {
            return "";
        }
        const char *base = SDL_GetBasePath();
        const std::filesystem::path program = base ? TextPath(base) : std::filesystem::path(".");
        const std::vector<std::filesystem::path> folders = {
            TextPath(opt.settingsPath).parent_path() / "shaders", program / "shaders"};
        std::vector<std::filesystem::path> found;
        for (const auto &folder : folders) {
            error.clear();
            if (!std::filesystem::is_directory(folder, error)) continue;
            for (const auto &entry : std::filesystem::directory_iterator(folder, error)) {
                if (entry.path().extension() == ".slangp") {
                    found.push_back(entry.path());
                }
            }
        }
        std::sort(found.begin(), found.end());
        found.erase(std::unique(found.begin(), found.end()), found.end());
        return found.empty() ? "" : PathText(found.front());
    }
    if (value < 1 || value >= kYourOwnShader) {
        return "";
    }
    // (beside the program, or in a macOS app its Resources; CPS2RECOMP_SHADERS for another folder)
    if (const char *folder = getenv("CPS2RECOMP_SHADERS")) {
        return PathText(TextPath(folder) / kShaderPresets[value - 1]);
    }
    const char *base = SDL_GetBasePath();
    const std::filesystem::path program = base ? TextPath(base) : std::filesystem::path(".");
    for (const std::filesystem::path &at : {program / "shaders", program / ".." / "Resources" / "shaders"}) {
        if (std::filesystem::exists(at / kShaderPresets[value - 1], error)) {
            return PathText(at / kShaderPresets[value - 1]);
        }
    }
    return PathText(program / "shaders" / kShaderPresets[value - 1]);
}

std::string Port::SoundtrackFolder() const {
    if (!opt.soundtrack.empty()) {
        return opt.soundtrack;
    }
    if (opt.settingsPath.empty()) {
        return "";
    }
    const std::filesystem::path sharedFolder = TextPath(opt.settingsPath).parent_path() / "soundtrack";
    std::error_code error;
    if (std::filesystem::is_directory(sharedFolder, error)) {
        return PathText(sharedFolder);
    }
    const char *base = SDL_GetBasePath();
    if (base) {
        const std::filesystem::path gameFolder = TextPath(base) / "soundtrack";
        error.clear();
        if (std::filesystem::is_directory(gameFolder, error)) {
            return PathText(gameFolder);
        }
    }
    return PathText(sharedFolder);
}

void Port::SoundtrackFollow() {
    const int value = TheGame().songCount ? FeatureValue("custom_soundtrack") : 0;
    const bool on = value > 0;
    if (value == soundtrackValue) {
        return;
    }
    soundtrackValue = value;
    soundtrackOn = on;
    if (!on) {
        machine->soundtrack.Replace({});
        machine->soundtrack.state.song = -1; // (the board's music again from the next piece the game asks for)
        return;
    }
    const std::string folder = SoundtrackFolder();
    if (folder.empty()) {
        return;
    }
    // (the folder that is the game's own is made, with the list of the songs' names in it)
    std::error_code error;
    const std::filesystem::path dir = TextPath(folder);
    if (opt.soundtrack.empty()) {
        std::filesystem::create_directories(dir, error);
    }
    if (std::filesystem::is_directory(dir, error)) {
        const std::string list = "The songs of " GAME_NAME " a custom soundtrack can play: name the file as the first column (or\n"
                                 "the number, the second), with .ogg, .flac, .mp3 or .wav; or name it in soundtrack.ini.\n"
                                 "(With no file named for a song, the folder's files play as a playlist instead.)\n\n" +
                                 SongList(machine->soundtrack);
        std::vector<uint8_t> have;
        if (!ReadFile(PathText(dir / "songs.txt"), have) || std::string(have.begin(), have.end()) != list) {
            WriteFile(PathText(dir / "songs.txt"), list.data(), list.size());
        }
    }
    const int found = soundtrack.Open(folder, machine->soundtrack, value == 2);
    if (opt.stats || getenv("CPS2RECOMP_SOUNDTRACK_LOG")) {
        fprintf(stderr, "soundtrack: %d %s from %s\n", found, soundtrack.IsPlaylist() ? "files as a playlist" : "songs", folder.c_str());
    }
}

// What the game's state comes to, for comparing runs: the CPU, its memory, the video and object memory, the
// registers and the picture
namespace {
    constexpr uint16_t kPlayTimeTable[12] = {0x0008,0x0009,0x000A,0x000B,0x000C,0x000D,0x000E,0x000F,0x0010,0x0012,0x0015,0x0018};

    // Gameplay options are copied into RAM; the factory EEPROM is not rewritten by the shared sliders.
}

int Port::EepromDifficulty() const {
    return machine ? std::clamp(rungunDifficulty, 0, 7) : -1;
}

int Port::EepromPlayTime() const {
    return machine ? std::clamp(rungunPlayTime, 0, 11) : -1;
}

bool Port::SetEepromGameOptionByte(int index, int value) {
    if (index == kEepDifficulty) return SetEepromGameOptions(value, rungunPlayTime);
    if (index == kEepPlayTime) return SetEepromGameOptions(rungunDifficulty, value);
    return false;
}

bool Port::SetEepromGameOptions(int difficulty, int playTime) {
    if (!machine || difficulty < 0 || difficulty > 7 || playTime < 0 || playTime > 11) return false;
    rungunDifficulty = difficulty;
    rungunPlayTime = playTime;
    ApplyEepromGameOptionsToRuntime();
    return true;
}

void Port::ApplyEepromGameOptionsToRuntime() {
    if (!machine) return;
    const int diff = std::clamp(rungunDifficulty, 0, 7);
    const int pt = std::clamp(rungunPlayTime, 0, 11);
    machine->rungunDifficultyOverride = diff;
    machine->rungunPlayTimeOverride = pt;
    auto &rg = machine->RungunWorkRam(); // offsets are relative to the board's $380000 base
    if (rg.size() >= 0x09C0) {
        rg[kEepDifficulty] = static_cast<uint8_t>(diff);
        rg[kEepPlayTime] = static_cast<uint8_t>(pt);
        rg[0x09B4] = static_cast<uint8_t>(diff + 1);
        rg[0x09B5] = 0x0F;
        const uint16_t ptw = kPlayTimeTable[pt];
        rg[0x09B2] = static_cast<uint8_t>((ptw >> 8) & 0xFF);
        rg[0x09B3] = static_cast<uint8_t>(ptw & 0xFF);
    }
}

void Port::SyncEepromGameOptionsToMenu() {
    menu.SetEepromGameOptions(EepromDifficulty(), EepromPlayTime());
}

void Port::ApplyEepromGameOptionsFromMenu() {
    if (!menu.EepromGameOptionsDirty()) return;
    const int diff = std::clamp(menu.EepromDifficulty(), 0, 7);
    const int pt = std::clamp(menu.EepromPlayTime(), 0, 11);
    const bool applied = SetEepromGameOptions(diff, pt);
    menu.ClearEepromGameOptionsDirty();
    SyncEepromGameOptionsToMenu();
    if (applied) menu.Note("Ajustes de juego aplicados a la partida.");
    else menu.Note("No se pudieron aplicar los ajustes del juego.");
}

void Port::SaveRungunEeprom() {
    if (!machine) return;
    if (std::string(GAME_ROM_SET) != "rungun") return;
    if (opt.eepromPath.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(opt.eepromPath).parent_path(), ec);
    WriteFile(opt.eepromPath, machine->eeprom.words, sizeof(machine->eeprom.words));
    machine->eeprom.changed = false;
}

void Port::SetDisplayPicture(bool gpu) {
    if (!machine) return;
    if (!opt.video.empty() && opt.video != "gpu" && opt.video != "native" && opt.video != "cpu") return;
    if (opt.video == "gpu") gpu = true;
    if (opt.video == "native" || opt.video == "cpu") gpu = false;
    gpuWanted = gpu;
    machine->nativeVideo.recording = true;
    machine->nativeVideo.drawsPicture = true;
    if (gpu) {
        machine->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
            static_cast<port::GpuPicture *>(user)->Keep(frame);
        };
        machine->nativeVideo.frameUser = &gpuPicture;
        gpuPicture.guestBehind = &machine->guestBehind;
        gpuPicture.guestShift = &machine->guestShift;
#ifdef GAME_GUEST_TABLE
        if (guestPictures.empty()) {
            static const GuestGame guests[] = GAME_GUEST_TABLE;
            for (const GuestGame &guest : guests) {
                Machine *board = cps2recomp::Guest(guest.id);
                const RomSet *guestRoms = cps2recomp::GuestRoms(guest.id);
                if (!board || !guestRoms) continue;
                GuestPicture picture;
                picture.picture = std::make_unique<GpuPicture>();
                picture.roms = guestRoms;
                picture.id = guest.id;
                board->nativeVideo.recording = true;
                board->nativeVideo.drawsPicture = true;
                board->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
                    static_cast<port::GpuPicture *>(user)->Keep(frame);
                };
                board->nativeVideo.frameUser = picture.picture.get();
                gpuPicture.AddGuest(picture.picture.get());
                guestPictures.push_back(std::move(picture));
            }
        }
        for (GuestPicture &picture : guestPictures) {
            if (Machine *board = cps2recomp::Guest(picture.roms->id.c_str())) {
                board->nativeVideo.frameDrawn = [](const NativeVideo::FrameData &frame, void *user) {
                    static_cast<port::GpuPicture *>(user)->Keep(frame);
                };
                board->nativeVideo.frameUser = picture.picture.get();
            }
        }
#endif
    } else {
        machine->nativeVideo.frameDrawn = nullptr;
        machine->nativeVideo.frameUser = nullptr;
        gpuPicture.Close();
        for (GuestPicture &picture : guestPictures) {
            picture.picture->Close();
            if (picture.roms) {
                if (Machine *board = cps2recomp::Guest(picture.id)) {
                    board->nativeVideo.frameDrawn = nullptr;
                    board->nativeVideo.frameUser = nullptr;
                }
            }
        }
    }
}

uint32_t Port::StateHash() const {
    const Machine &m = *machine;
    uLong h = crc32(0, nullptr, 0);
    auto add = [&](const void *p, size_t size) { h = crc32(h, static_cast<const Bytef *>(p), static_cast<uInt>(size)); };
    if (opt.hashPicture) {
        add(m.Picture(), sizeof(uint32_t) * m.PictureWidth() * Video::kHeight);
        return static_cast<uint32_t>(h);
    }
    add(m.cpu.d, sizeof(m.cpu.d));
    add(m.cpu.a, sizeof(m.cpu.a));
    add(&m.cpu.pc, sizeof(m.cpu.pc));
    const uint16_t sr = m.cpu.SR();
    add(&sr, sizeof(sr));
    add(&m.cpu.cycles, sizeof(m.cpu.cycles));
    add(m.ram.data(), m.ram.size());
    add(m.videoRam.data(), m.videoRam.size());
    add(m.objectRam.data(), m.objectRam.size());
    if (net || opt.hashNoSound) {
        // (online: the sound side left out, as each player's custom soundtrack changes what it is asked, and the game
        // never reads back what it does)
    } else if (!opt.hashGame) {
        add(m.soundRam, sizeof(m.soundRam));
    } else {
        // (byte 5 is the sound program's note of the last place it gave a sound, which it writes when it
        // comes to it; the game does not read it)
        add(m.soundRam, 5);
        add(m.soundRam + 6, sizeof(m.soundRam) - 6);
    }
    if (!opt.hashGame && !net && !opt.hashNoSound) {
        add(m.soundRam2, sizeof(m.soundRam2));
        add(m.soundCpu.r, sizeof(m.soundCpu.r));
        add(m.soundCpu.r2, sizeof(m.soundCpu.r2));
        const uint16_t sound[] = {m.soundCpu.pc, m.soundCpu.sp, m.soundCpu.ix, m.soundCpu.iy, m.soundCpu.f, m.soundCpu.f2,
                                  m.soundCpu.refresh};
        add(sound, sizeof(sound));
        add(&m.soundCpu.cycles, sizeof(m.soundCpu.cycles));
    }
    add(m.cpsA, sizeof(m.cpsA));
    add(m.cpsB, sizeof(m.cpsB));
    add(m.objectRegs, sizeof(m.objectRegs));
    if (!opt.hashNoPicture) {
        add(m.Picture(), sizeof(uint32_t) * m.PictureWidth() * Video::kHeight);
    }
    return static_cast<uint32_t>(h);
}

void Port::MenuAct(Menu::Action action) {
    std::string error;
    auto refreshStates = [&]() {
        std::vector<Menu::SavestateItem> items;
        for (const auto &s : ListSavestates()) items.push_back({s.name, s.path});
        menu.SetSavestates(std::move(items));
        menu.RefreshControls();
    };
    switch (action) {
    case Menu::Action::None:
        return;
    case Menu::Action::Coin:
        coinFrames = 6;
        menu.Close();
        return;
    case Menu::Action::Start2:
        start2Frames = 6;
        menu.Close();
        return;
    case Menu::Action::Test:
        testFrames = 6;
        menu.Close();
        return;
    case Menu::Action::ResetOptions:
        ResetFeatures();
        menu.SetFullSpeed();
        menu.Note("Opciones restablecidas.");
        menu.RefreshControls();
        return;
    case Menu::Action::Reset: {
        EndSessionFeatures();
        machine->Reset();
        if (std::string(GAME_ROM_SET) == "rungun2") {
            if (!opt.eepromPath.empty()) ApplyRng2Options(*machine, true);
            ApplyBoardOptions(*machine);
            const char *skipEnv = std::getenv("CPS2RECOMP_SKIP_BOOT");
            const bool skipBoot = skipEnv ? (std::strcmp(skipEnv, "0") != 0)
                                          : (!opt.headless && FeatureValue("rng2_fast_boot") != 0);
            if (skipBoot) {
                constexpr int kRng2PostFrames = 1560;
                const bool savedDraw = machine->drawing;
                machine->drawing = false;
                for (int i = 0; i < kRng2PostFrames; ++i) {
                    machine->RunFrame();
                    machine->audio.clear();
                }
                machine->drawing = savedDraw;
                fprintf(stderr, "rungun2: reset skipped %d POST frames (intro ready)\n", kRng2PostFrames);
            }
        }
        menu.Note("Juego reiniciado.");
        return;
    }
    case Menu::Action::Quit:
        quit = true;
        menu.Close();
        return;
    case Menu::Action::Command:
        RunCommand(menu.Command());
        menu.Close();
        return;
    case Menu::Action::ToggleFullscreen:
        // Handled by frontend (needs SDL window). Keep menu state as-is.
        return;
    case Menu::Action::SaveNew: {
        const std::string path = NextSavestatePath();
        if (SaveState(path, error)) {
            refreshStates();
            const auto u8name = std::filesystem::path(TextPath(path)).filename().u8string();
            const std::string name(reinterpret_cast<const char *>(u8name.c_str()), u8name.size());
            menu.Note(std::string("Estado guardado: ") + name);
            return;
        }
        break;
    }
    case Menu::Action::Save: {
        const std::string path = menu.SelectedSavestatePath().empty() ? StatePath(menu.Slot()) : menu.SelectedSavestatePath();
        if (SaveState(path, error)) {
            refreshStates();
            menu.Note("Estado guardado.");
            return;
        }
        break;
    }
    case Menu::Action::Load: {
        std::string path = menu.SelectedSavestatePath();
        if (path.empty()) path = StatePath(menu.Slot());
        if (LoadState(path, error)) {
            menu.Close();
            return;
        }
        if (menu.SelectedSavestatePath().empty()) {
            error = recomp::i18n::TrFormat("Nothing is kept in slot {}.", {std::to_string(menu.Slot())});
        }
        break;
    }
    }
    menu.Note(error);
}

void Port::RunCommand(size_t index) {
    const auto &commands = TheGame().commands;
    if (index < commands.size() && !strcmp(commands[index].name, "online_host")) {
        HostFromMenu();
        return;
    }
    if (index < commands.size() && commands[index].run) {
        commands[index].run(*machine);
    }
}

void Port::Key(char key, unsigned n) {
    if (net && key != 'z' && key != 'm' && key != 'l' && key != 'y') {
        return; // (online: only the leave question, and the zoom's, which does nothing: Zoom::Forbid)
    }
    switch (key) {
    case 'p':
        paused = !paused;
        steps = 0;
        break;
    case 'o': // (stops the game if it is running)
        if (paused) {
            steps++;
        }
        paused = true;
        break;
    case '-': menu.Faster(-1); break;
    case '=': menu.Faster(1); break;
    case 'h': hurry = !hurry; break; // (tests: the frontend sets it while F is held)
    case 'l': leaving = net && !leaving; break; // (tests: online, Esc's "Leave the match?")
    case 'y': // (tests: ... answered yes)
        if (leaving) {
            LeaveOnline();
        }
        break;
    case 'z': // (tests: the zoom pressed for player n + 1; 2: for both; 3: by distance, the menu's choice)
        if (n == Zoom::kDistance) {
            zoom.Choose(4);
        } else if (n == Zoom::kBoth) {
            zoom.Both();
        } else {
            zoom.Press(static_cast<int>(n));
        }
        break;
    case 'm': // (tests: the zoom's camera moved a step: 1 left, 2 right, 3 up, 4 down)
        zoom.Pan(n == 1 ? -1 : n == 2 ? 1 : 0, n == 3 ? -1 : n == 4 ? 1 : 0);
        break;
    case 'n':
        if (!MultiGame().empty() && NextGameAsked() < 0) {
            AskNextGame(static_cast<int64_t>(tick));
        }
        break;
    case 'k':
        for (size_t i = 0; i < TheGame().commands.size(); i++) {
            if (TheGame().commands[i].key == n && n != kKeyNone) {
                RunCommand(i);
            }
        }
        break;
    default: break;
    }
}

namespace {
constexpr uint64_t kNextGameWait = 150; // ticks (so stopped too)

// (hosting a player invited from the launcher's waiting room: whether they have been asked, or said no)
std::string InvitationLine(const Netplay &net) {
    return net.Invitation() == "declined" ? net.Invited() + " declined"
           : net.Invitation() == "away"   ? net.Invited() + " couldn't be invited"
                                          : "Invited " + net.Invited();
}

// (online) the side of the screen a board player (0-3) plays for, -1 for none: as tag team's mode has the people
// (fight/tag.h), or the board's own two
int ScreenSide(int player) {
    for (int side = 0; side < 2; side++) {
        for (int pick = 0; pick < 2; pick++) {
            if (tag::Person(side, pick) == player) {
                return side;
            }
        }
    }
    return -1;
}
} // namespace

bool Port::Tick() {
    if (ProgramEnded() >= 0) {
        quit = true; // (the game's sources are done: runtime/game.h, EndProgram)
        return false;
    }
    // (tests: --keys TICK:KEY,...: keys pressed at those ticks; a digit after 'k' is the command key's number)
    for (size_t at = 0; at < opt.keys.size();) {
        const size_t colon = opt.keys.find(':', at);
        if (colon == std::string::npos) {
            break;
        }
        if (strtoull(opt.keys.c_str() + at, nullptr, 10) == tick && colon + 1 < opt.keys.size()) {
            const char key = opt.keys[colon + 1];
            const size_t end = std::min(opt.keys.find(',', colon), opt.keys.size());
            if (key == 'c') { // (c and a command's name)
                const std::string name = opt.keys.substr(colon + 2, end - colon - 2);
                for (size_t i = 0; i < TheGame().commands.size(); i++) {
                    if (name == TheGame().commands[i].name) {
                        RunCommand(i);
                    }
                }
            } else if (key == 'f') { // (f and NAME=N: a feature set)
                const std::string what = opt.keys.substr(colon + 2, end - colon - 2);
                const size_t eq = what.find('=');
                if (eq != std::string::npos) {
                    SetFeatureValue(what.substr(0, eq).c_str(), atoi(what.c_str() + eq + 1));
                }
            } else {
                Key(key, key == 'k' || key == 'z' || key == 'm' ? static_cast<unsigned>(atoi(opt.keys.c_str() + colon + 2)) : 0);
            }
        }
        const size_t comma = opt.keys.find(',', colon);
        at = comma == std::string::npos ? opt.keys.size() : comma + 1;
    }
    tick++;
    if (opt.online && !net && !rejoin.empty()) {
        // (joining again: a moment between tries)
        SetHud({{0.5f, 0.36f, 0, recomp::Tr(rejoin)}, {0.5f, 0.48f, 0, "Joining again in a moment"}, {0.5f, 0.6f, 0, "Esc: quit"}});
        if (tick >= againAt) {
            Again(rejoin);
        }
        return false;
    }
    if (net && connecting) {
        // (the other player not here yet: said on the screen, as the readout, over the board's black picture)
        std::string error;
        const int state = net->Waiting(*this, error);
        if (state < 0) {
            if (!rejoin.empty()) {
                // (joining again: the host may not be back yet; tried every few seconds until Esc)
                fprintf(stderr, "online: %s\n", error.c_str());
                net.reset();
                againAt = tick + 180;
                return false;
            }
            if (hostedFromMenu) {
                SetHud({});
                BackToSolo(false);
                hostNote = recomp::i18n::TrFormat("Stopped hosting: {}", {recomp::Tr(error)});
                hostNoteUntil = tick + 300;
                return false;
            }
            net->ended = error;
            net->failed = true;
            quit = true;
            SetHud({});
            return false;
        }
        if (state == 0 && hostedFromMenu && !net->Found()) {
            // (the one who came went quiet before the match began: the player's own game again, still hosted)
            SetHud({});
            BackToSolo(true);
            return false;
        }
        if (state == 0 && net->Arcade()) {
            // (--net-arcade: the game played meanwhile, as offline but with the match's features, the wait said at
            // the bottom (Shown); until someone has come, who is then sent the game as it is, and it waits for them)
            SetHud({});
            if (net->Found() || leaving) {
                return false;
            }
            ArcadeFrame();
            return true;
        }
        if (state == 0) {
            // (short lines, each its own panel: one wider than the picture is not drawn; the dots padded so that the
            // line keeps its width; the code in green)
            static const char *const kDots[] = {"   ", ".  ", ".. ", "..."};
            std::vector<HudLine> lines;
            if (!rejoin.empty()) {
                lines.push_back({0.5f, 0, 0, recomp::Tr(rejoin)});
            }
            lines.push_back({0.5f, 0, 0, recomp::Tr(net->waiting) + kDots[(tick / 30) % 4]});
            if (!net->code.empty()) {
                lines.push_back({0.5f, 0, 0, recomp::i18n::TrFormat("Match code {}", {net->code}), 96, 230, 120});
                if (net->Listed()) {
                    lines.push_back({0.5f, 0, 0, "Listed in the lobby"});
                }
                if (!net->Invited().empty()) {
                    lines.push_back({0.5f, 0, 0, InvitationLine(*net)});
                }
            }
            lines.push_back({0.5f, 0, 0, rejoin.empty() ? "Esc: give up" : "Esc: quit"});
            for (size_t n = 0; n < lines.size(); n++) {
                lines[n].y = 0.5f + (static_cast<float>(n) - (lines.size() - 1) / 2.0f) * 0.1f;
            }
            SetHud(lines);
            return false;
        }
        SetHud({});
        Matched();
    }
    if (net) {
        // Online: a frame a tick when the other side's controls allow (and as fast as it goes while the game's
        // sources take it somewhere); no stopping, slowing or speeding up
        const bool ready = net->Ready(frame);
        HearChat();
        HearEvents();
        if (!opt.netTyping.empty()) {
            typing = true;
            typed = opt.netTyping;
        }
        for (auto it = opt.netCommands.begin(); it != opt.netCommands.end();) {
            if (frame >= it->first) {
                net->Command(it->second);
                it = opt.netCommands.erase(it);
            } else {
                ++it;
            }
        }
        if (!opt.netSay.empty() && frame >= opt.netSayAt) {
            typed = opt.netSay;
            opt.netSay.clear();
            Say();
        }
        if (!ready) {
            if (!net->ended.empty()) {
                // (the other side gone: a window waits for them again; the host's leaving ends the joining side's)
                const bool again = !opt.headless && !net->Watching() && (net->Hosting() ? net->left || net->lost : net->lost);
                if (net->SetFinished()) {
                    quit = true;
                } else if (hostedFromMenu) {
                    BackToSolo(again); // (the other side gone: still hosted, the player's own game again)
                } else if (again) {
                    Again(net->ended);
                } else {
                    quit = true;
                }
            }
            return false;
        }
        RunFrame();
        for (int n = 0; n < 120 && FastForward() && net->Ready(frame); n++) {
            machine->audio.clear();
            RunFrame();
        }
        return true;
    }
    // (the next game asked for: the game's sources have had their time to end it their own way)
    if (NextGameAsked() >= 0 && tick >= static_cast<uint64_t>(NextGameAsked()) + kNextGameWait) {
        EndProgram(kNextGame);
    }
    if (FastForward()) {
        // The game's sources are taking the game somewhere: as fast as it goes, a slice at a time
        // (no further than --frames asks)
        for (int n = 0; n < 120 && FastForward() && (opt.frames == 0 || frame < opt.frames); n++) {
            RunFrame();
            machine->audio.clear();
        }
        return true;
    }
    int frames = 1;
    if (paused) {
        if (steps == 0) {
            return false;
        }
        steps--;
    } else {
        const Menu::Rate rate = menu.GameRate();
        owed += rate.frames;
        frames = owed / rate.ticks;
        owed %= rate.ticks;
        if (frames == 0) {
            return false;
        }
    }
    if (hurry && !paused && !MultiGame().empty()) {
        // A Multi game run's fast forward: kHurry frames, unheard
        for (int n = 0; n < kHurry; n++) {
            RunFrame();
            machine->audio.clear();
        }
        return true;
    }
    // (faster than the board: those frames and all their sound, which the frontend plays faster by as much)
    for (int n = 0; n < frames; n++) {
        RunFrame();
    }
    return true;
}

void Port::Shown(std::vector<uint32_t> &pixels, std::vector<SDL_Rect> *panels, bool over, uint32_t base, bool boxes) const {
    const int across = ShownWidth();
    if (over) {
        pixels.assign(static_cast<size_t>(across) * Video::kHeight, base);
    } else {
        pixels.assign(machine->Picture(), machine->Picture() + across * Video::kHeight);
    }
    // (a vertical game's picture turned upright, port::Turned: its boxes drawn on the board's picture, as they belong to the
    // game's, and the text upright on the picture turned, which is turned back at the end, to be turned again as it is shown)
    const bool turned = port::Turned();
    std::vector<uint32_t> upright;
    const unsigned boxParts = boxes ? +port::kHudBoxes : 0u;
    if (turned) {
        DrawHud(pixels.data(), across, Video::kHeight, nullptr, boxParts);
        port::TurnPicture(pixels.data(), across, upright);
    }
    uint32_t *const px = turned ? upright.data() : pixels.data();
    const int W = turned ? +Video::kHeight : across, H = turned ? across : +Video::kHeight;
    DrawHud(px, W, H, panels, turned ? +port::kHudText : boxParts | port::kHudText);
    // A line at the bottom, in the middle (`up` lines higher)
    auto status = [&](const char *text, int up) {
        const recomp::text::Canvas canvas{px, W, H};
        const float width = recomp::text::TextWidth(text, 1);
        const float x = (W - width) / 2, y = static_cast<float>(H - 11 - up);
        canvas.Fill(x - 3, y - 2, width + 6, 12, {20, 22, 30, 220});
        canvas.Text(x, y, 1, 0, {255, 255, 255, 255}, text);
        if (panels) {
            panels->push_back({static_cast<int>(x) - 3, static_cast<int>(y) - 2, static_cast<int>(width) + 7, 12});
        }
    };
    // Stopped or fast-forwarded: said at the bottom all the while (stopped, with the frame's number, for counting
    // frames by stepping); slowed or sped up, for a few seconds after the speed changes (speedTicks)
    const bool hurried = hurry && !paused && !MultiGame().empty();
    const bool told = paused || hurried || (!menu.FullSpeed() && speedTicks > 0);
    if (told) {
        char text[64];
        if (paused) {
            snprintf(text, sizeof(text), "STOPPED  frame %llu", static_cast<unsigned long long>(frame));
        } else if (hurried) {
            snprintf(text, sizeof(text), "FAST FORWARD x%d", kHurry);
        } else {
            const Menu::Rate rate = menu.GameRate();
            if (rate.frames < rate.ticks) {
                snprintf(text, sizeof(text), "SPEED %d/%d", rate.frames, rate.ticks);
            } else {
                snprintf(text, sizeof(text), "SPEED x%g", static_cast<double>(rate.frames) / rate.ticks);
            }
        }
        status(text, 0);
    }
    // (online: the ping and the input delay, as the Display page has them, or that the other side has gone quiet; and
    // above, until this side's player has pressed Start, that it lets them in)
    int said = told ? 1 : 0;
    // (hosting from the in-game menu, the game the player's own meanwhile: the match's code; or why it stopped)
    if (waitingHost) {
        const std::string code = waitingHost->code;
        status(code.empty() ? "HOSTING" : ("HOSTING  CODE " + code + (waitingHost->Listed() ? "  IN THE LOBBY" : "")).c_str(), said++ * 14);
    } else if (tick < hostNoteUntil) {
        status(hostNote.c_str(), said++ * 14);
    }
    if (net && !connecting) {
        char text[64] = "";
        if (net->Silent() > 1000) {
            snprintf(text, sizeof(text), net->Machines() > 2 ? "WAITING FOR THE OTHER PLAYERS" : "WAITING FOR THE OTHER PLAYER");
        } else if (FeatureOn("online_ping") && FeatureOn("online_delay")) {
            snprintf(text, sizeof(text), "PING %d ms   DELAY %d", net->Ping(), net->Delay());
        } else if (FeatureOn("online_ping")) {
            snprintf(text, sizeof(text), "PING %d ms", net->Ping());
        } else if (FeatureOn("online_delay")) {
            snprintf(text, sizeof(text), "DELAY %d", net->Delay());
        }
        if (*text) {
            status(text, said++ * 14);
        }
        if (net->Watching()) status("SPECTATING", said++ * 14);
        if (!cameIn) {
            status("PRESS START TO JOIN", said++ * 14);
        }
        if (net->Set().Winner() >= 0) {
            const std::string result = std::string(tag::Chosen() == tag::kOff ? "PLAYER " : "TEAM ") + std::to_string(net->Set().Winner() + 1) + " WINS THE FT" +
                                       std::to_string(net->Set().Target()) + " SET";
            status(result.c_str(), said++ * 14);
        }
    }
    // (--net-arcade: the host playing while it waits; the wait, and the match's code to give, at the bottom)
    if (net && connecting && net->Arcade()) {
        if (net->Found()) {
            status("A CHALLENGER IS COMING", said++ * 14);
        } else {
            static const char *const kDots[] = {"   ", ".  ", ".. ", "..."};
            const std::string waiting = std::string("WAITING FOR A CHALLENGER") + kDots[(tick / 30) % 4];
            status(waiting.c_str(), said++ * 14);
            if (!net->code.empty()) {
                const std::string code = "MATCH CODE " + net->code + (net->Listed() ? "   IN THE LOBBY" : "");
                status(code.c_str(), said++ * 14);
                if (!net->Invited().empty()) {
                    std::string invited = InvitationLine(*net);
                    for (char &c : invited) {
                        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
                    }
                    status(invited.c_str(), said++ * 14);
                }
            }
        }
    }
    // (what the camera's zoom was set to, for a few seconds: above that if both are said)
    if (*zoom.Label()) {
        status(zoom.Label(), said++ * 14);
    }
    if (shotTicks > 0) {
        status(shotSaid.c_str(), said * 14);
    }
    // (online: each player's name under their side's life bar, and under it a win streak of two or more)
    if (net && !connecting) {
        const recomp::text::Canvas canvas{px, W, H};
        auto under = [&](int side, float y, const std::string &text, recomp::text::Color colour) {
            const float width = recomp::text::TextWidth(text.c_str(), 1);
            const float x = side == 0 ? 10.0f : W - 10.0f - width;
            canvas.Fill(x - 3, y - 2, width + 6, 12, {20, 22, 30, 220});
            canvas.Text(x, y, 1, 0, colour, text.c_str());
            if (panels) {
                panels->push_back({static_cast<int>(x) - 3, static_cast<int>(y) - 2, static_cast<int>(width) + 7, 12});
            }
        };
        // Each teammate keeps their player number; first-to scores remain team scores.
        const bool teams = tag::Chosen() != tag::kOff;
        if (net->Set().Target()) {
            // Keep the score centred even when the players' names have different lengths.
            constexpr float size = 1;
            // Whole font dots stay sharp; compact padding keeps the strip clear of the life bars.
            auto smallText = [&](float x, const std::string &text, recomp::text::Color colour) {
                canvas.Text(std::floor(x), 2, size, 0, colour, text.c_str());
            };
            const std::string left = std::to_string(net->Set().Score(0));
            const std::string format = "FT" + std::to_string(net->Set().Target());
            const std::string right = std::to_string(net->Set().Score(1));
            const float leftWidth = recomp::text::TextWidth(left.c_str(), size);
            const float formatWidth = recomp::text::TextWidth(format.c_str(), size);
            const float rightWidth = recomp::text::TextWidth(right.c_str(), size);
            const float centre = (across - formatWidth) / 2.0f;
            const float leftAt = centre - 6 - leftWidth;
            const float rightAt = centre + formatWidth + 6;
            canvas.Fill(0, 0, across, 11, {20, 22, 30, 220});
            smallText(leftAt, left, {0, 220, 220, 255});
            smallText(centre, format, {255, 210, 80, 255});
            smallText(rightAt, right, {0, 220, 220, 255});
            if (!teams && !FeatureOn("online_hide_names")) {
                for (int side = 0; side < 2; ++side) {
                    std::string name = net->Name(side);
                    if (name.empty()) {
                        name = "Player " + std::to_string(side + 1);
                    }
                    const float width = recomp::text::TextWidth(name.c_str(), size);
                    const float x = side == 0 ? leftAt - 9 - width : rightAt + rightWidth + 9;
                    smallText(x, name, {255, 255, 255, 255});
                }
            }
            if (panels) {
                panels->push_back({0, 0, across, 11});
            }
        }
        for (int side = 0; side < 2 && (!net->Set().Target() || teams); side++) {
            float y = 38.0f;
            std::vector<std::pair<std::string, bool>> lines; // (each line, and whether it is drawn bright)
            bool named = false;
            const int point = tag::OnPoint(side);
            for (int player = 0; player < Machine::kMaxPlayers; player++) {
                if (ScreenSide(player) != side || net->MachineOf(player) < 0) {
                    continue;
                }
                const std::string name = net->Name(player);
                named = named || !name.empty();
                if (teams) {
                    lines.push_back({"P" + std::to_string(player + 1) + (name.empty() ? "" : " " + name), point < 0 || point == player});
                } else if (!name.empty()) {
                    lines.push_back({name, true});
                }
            }
            for (size_t n = 0; named && n < lines.size() && !FeatureOn("online_hide_names"); n++) {
                under(side, y, lines[n].first, lines[n].second ? recomp::text::Color{255, 255, 255, 255} : recomp::text::Color{150, 150, 160, 255});
                y += 12;
            }
            if (streak[side] >= 2) {
                under(side, y, "STREAK " + std::to_string(streak[side]), {255, 210, 80, 255});
            }
        }
        // The chat: its lines at the left, above the super gauges, the newest lowest, and the line being typed under them
        float y = H - 44.0f;
        auto line = [&](const std::string &text, recomp::text::Color colour) {
            const float width = recomp::text::TextWidth(text.c_str(), 1);
            canvas.Fill(7, y - 2, width + 6, 12, {20, 22, 30, 200});
            canvas.Text(10, y, 1, 0, colour, text.c_str());
            if (panels) {
                panels->push_back({7, static_cast<int>(y) - 2, static_cast<int>(width) + 7, 12});
            }
            y -= 12;
        };
        // (and under them, what the keys and buttons are: while a line is typed, and for a while as a match begins)
#ifdef __ANDROID__
        const char *open = "Chat: tap CHAT (or a gamepad's right stick click)", *keys = "Enter: send   CHAT or Back: cancel";
#else
        const char *open = "Chat: T, or a gamepad's right stick click", *keys = "Enter: send   Esc or right stick click: cancel";
#endif
        if (typing) {
            line(keys, {170, 170, 170, 255});
            line("Say: " + typed + ((tick / 20) % 2 ? "_" : " "), {255, 210, 80, 255});
        } else if (tick < chatHintUntil) {
            line(open, {170, 170, 170, 255});
        }
        for (auto it = chat.rbegin(); it != chat.rend(); ++it) {
            line(it->text, it->own ? recomp::text::Color{170, 200, 255, 255} : recomp::text::Color{255, 255, 255, 255});
        }
    }
    // (online: Esc's question, in the middle, over the game, which goes on; the port's own, not the readout, which the
    // game's sources set every frame. --net-arcade's wait: whether to stop hosting, the game stopped meanwhile)
    if (net && leaving && !OnlineRows().empty()) {
        // (a match: the rows, the chosen one marked; Left and Right change it, Confirm starts the mode or leaves)
        const recomp::text::Canvas canvas{px, W, H};
        const std::vector<OnlineRow> rows = OnlineRows();
        std::vector<std::pair<std::string, recomp::text::Color>> lines;
        for (int n = 0; n < static_cast<int>(rows.size()); n++) {
            const OnlineRow &row = rows[n];
            std::string text;
            if (row.kind == 0) {
                text = std::string("Play: < ") + kOnlineModes[std::clamp(onlineMode, 0, 2)] + " >  (Confirm starts it)";
            } else if (row.kind == 1) {
                const Feature *feature = FindFeature(row.feature);
                const auto it = onlinePicks.find(row.feature);
                const int value = it != onlinePicks.end() ? it->second : FeatureValue(row.feature.c_str());
                const char *name = feature && value >= 0 && value < static_cast<int>(feature->choices.size()) ? feature->choices[value] : "?";
                text = row.title + ": < " + name + " >";
            } else {
                text = row.title;
            }
            const bool on = n == std::clamp(onlineRow, 0, static_cast<int>(rows.size()) - 1);
            lines.push_back({(on ? "> " : "  ") + text, on ? recomp::text::Color{255, 210, 80, 255} : recomp::text::Color{255, 255, 255, 255}});
        }
        lines.push_back({"Up/Down: row  Left/Right: change  Confirm  Back: close", {170, 170, 170, 255}});
        float width = 0;
        for (const auto &line : lines) {
            width = std::max(width, recomp::text::TextWidth(line.first.c_str(), 1));
        }
        const float x = (W - width) / 2;
        float y = H / 2.0f - 11.0f * static_cast<float>(lines.size());
        canvas.Fill(x - 8, y - 6, width + 16, 22.0f * static_cast<float>(lines.size()) + 4, {20, 22, 30, 235});
        if (panels) {
            panels->push_back({static_cast<int>(x) - 8, static_cast<int>(y) - 6, static_cast<int>(width) + 17, 22 * static_cast<int>(lines.size()) + 4});
        }
        for (const auto &line : lines) {
            canvas.Text(x, y, 1, 0, line.second, line.first.c_str());
            y += 22;
        }
    } else if (net && leaving) {
        const recomp::text::Canvas canvas{px, W, H};
        const bool hosting = connecting;
        const char *question = net->Watching() ? "Stop watching?" : hostedFromMenu ? "Leave the match?" : hosting ? "Stop hosting and quit?" : "Leave the match?";
        const char *confirm = hostedFromMenu ? "Confirm (A, Enter): play alone" : hosting ? "Confirm (A, Enter): quit" : "Confirm (A, Enter): leave";
        const struct {
            const char *text;
            recomp::text::Color colour;
        } lines[] = {{question, {255, 255, 255, 255}},
                     {confirm, {255, 130, 120, 255}},
                     {"Back (B, Backspace, Esc): stay", {255, 255, 255, 255}}};
        float y = H / 2.0f - 30;
        for (const auto &line : lines) {
            const float width = recomp::text::TextWidth(line.text, 1);
            const float x = (W - width) / 2;
            canvas.Fill(x - 6, y - 4, width + 12, 16, {20, 22, 30, 235});
            canvas.Text(x, y, 1, 0, line.colour, line.text);
            if (panels) {
                panels->push_back({static_cast<int>(x) - 6, static_cast<int>(y) - 4, static_cast<int>(width) + 13, 16});
            }
            y += 22;
        }
    }
    if (turned) {
        // (back as the board draws it: a quarter to the right)
        for (int y = 0; y < Video::kHeight; y++) {
            for (int x = 0; x < across; x++) {
                pixels[static_cast<size_t>(y) * across + x] = upright[static_cast<size_t>(across - 1 - x) * Video::kHeight + y];
            }
        }
    }
}

void Port::Readouts(std::vector<uint32_t> &rgba, std::vector<SDL_Rect> *panels) const {
    std::vector<uint32_t> white;
    Shown(rgba, panels, true, 0xFF000000u);
    Shown(white, nullptr, true, 0xFFFFFFFFu);
    for (size_t n = 0; n < rgba.size(); n++) {
        // (over black, what is left is the readouts' colour times its alpha; over white, that and what they leave)
        const uint32_t black = rgba[n], left = (white[n] & 0xFF) - (black & 0xFF);
        rgba[n] = (black & 0xFFFFFF) | ((255 - std::min<uint32_t>(left, 255)) << 24);
    }
}

int Port::FramedColumns() const {
    const int columns = TheGame().framedColumns && !port::Turned() ? TheGame().framedColumns() : 0;
    return columns > 0 && columns < ShownWidth() && machine->Unpanelled() ? columns : 0;
}

void Port::Framed(std::vector<uint32_t> &pixels, Zoomed &zoomed) {
    const int across = ShownWidth(), columns = FramedColumns();
    constexpr int kBy = 3, kLines = Video::kHeight;
    const int outWidth = columns * kBy, outHeight = kLines * kBy;
    zoomed.width = outWidth;
    zoomed.height = outHeight;
    zoomed.columns = columns;
    // The camera: as close as shows both fighters and what else is kept in (a ball), to kFramedMost of the shape; out to
    // all of the picture's width (above it then, black); eased
    constexpr float kFramedMost = 1.3f, kEase = 0.06f;
    constexpr float kRoomAcross = 0.62f, kRoomTop = 8.0f, kRoomFeet = 14.0f;
    const float least = static_cast<float>(columns) / static_cast<float>(across);
    Game &game = TheGame();
    float wantedSize = least, wantedX = across / 2.0f, wantedY = kLines / 2.0f;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (game.framedFollows && game.framedFollows() && game.focus && game.focus(0, x0, y0) && game.focus(1, x1, y1)) {
        const float roomAcross = game.focusTall * kRoomAcross;
        float left = std::min(x0, x1) - roomAcross, right = std::max(x0, x1) + roomAcross;
        float top = std::min(y0, y1) - (game.focusTall - game.focusLift) - kRoomTop, bottom = std::max(y0, y1) + game.focusLift + kRoomFeet;
        int ax = 0, ay = 0, reach = 0;
        if (game.focusAlso && game.focusAlso(ax, ay, reach)) {
            left = std::min(left, static_cast<float>(ax - reach));
            right = std::max(right, static_cast<float>(ax + reach));
            top = std::min(top, static_cast<float>(ay - reach));
            bottom = std::max(bottom, static_cast<float>(ay + reach));
        }
        wantedSize = std::clamp(std::min(columns / (right - left), kLines / (bottom - top)), least, kFramedMost);
        wantedX = (left + right) / 2;
        wantedY = (top + bottom) / 2;
    }
    FrameCamera &cam = frameCamera;
    if (!cam.settled) {
        cam = {wantedX, wantedY, wantedSize, true};
    }
    cam.size += (wantedSize - cam.size) * kEase;
    cam.x += (wantedX - cam.x) * kEase;
    cam.y += (wantedY - cam.y) * kEase;
    const float viewWidth = columns / cam.size, viewHeight = kLines / cam.size;
    float viewX = viewWidth >= across ? (across - viewWidth) / 2 : std::clamp(cam.x - viewWidth / 2, 0.0f, across - viewWidth);
    // (taller than the picture: the black above, where the panel goes, and as far as there is room the picture raised clear
    // of the panel's bottom lines (the gauges), which would else cover the fighters' feet)
    constexpr float kBelow = 26.0f;
    float viewY = viewHeight >= kLines ? kLines - viewHeight + std::min(kBelow * viewHeight / kLines, viewHeight - kLines)
                                       : std::clamp(cam.y - viewHeight / 2, 0.0f, kLines - viewHeight);

    // The game's picture without its panel, with the boxes the sources draw over the fight (the ball), through the view:
    // each pixel of the frame the nearest of the picture's (tables of which column and row, made once a frame: a frame
    // every sixtieth of a second on a handheld's processor too)
    std::vector<uint32_t> &fight = framedFight;
    fight.assign(machine->Unpanelled(), machine->Unpanelled() + static_cast<size_t>(across) * kLines);
    port::DrawHud(fight.data(), across, kLines, nullptr, port::kHudBoxes);
    pixels.resize(static_cast<size_t>(outWidth) * outHeight);
    std::vector<int> &columnOf = framedColumnOf;
    columnOf.resize(static_cast<size_t>(outWidth));
    for (int x = 0; x < outWidth; x++) {
        const int column = static_cast<int>(std::floor(viewX + (x + 0.5f) * viewWidth / outWidth));
        columnOf[static_cast<size_t>(x)] = column >= 0 && column < across ? column : -1;
    }
    for (int y = 0; y < outHeight; y++) {
        const int row = static_cast<int>(std::floor(viewY + (y + 0.5f) * viewHeight / outHeight));
        uint32_t *line = &pixels[static_cast<size_t>(y) * outWidth];
        if (row < 0 || row >= kLines) {
            std::fill(line, line + outWidth, 0xFF000000u);
            continue;
        }
        const uint32_t *from = &fight[static_cast<size_t>(row) * across];
        for (int x = 0; x < outWidth; x++) {
            const int column = columnOf[static_cast<size_t>(x)];
            line[x] = column < 0 ? 0xFF000000u : from[column] | 0xFF000000u;
        }
    }
    // Over it, as a picture of the shape's columns shows them: the game's panel (in the middle of the picture, as the
    // board's own), and the readout's text, each of their pixels kBy x kBy of the frame's
    std::vector<uint32_t> &laid = framedLaid;
    laid.assign(static_cast<size_t>(columns) * kLines, 0);
    const uint8_t *panel = machine->PanelPixels();
    const uint32_t *picture = machine->Picture();
    const int from = (across - columns) / 2;
    if (panel) {
        for (int y = 0; y < kLines; y++) {
            for (int x = 0; x < columns; x++) {
                const size_t n = static_cast<size_t>(y) * across + x + from;
                if (panel[n]) {
                    laid[static_cast<size_t>(y) * columns + x] = picture[n] | 0xFF000000u;
                }
            }
        }
    }
    port::DrawHud(laid.data(), columns, kLines, nullptr, port::kHudText);
    for (int y = 0; y < kLines; y++) {
        const uint32_t *row = &laid[static_cast<size_t>(y) * columns];
        for (int x = 0; x < columns; x++) {
            if (const uint32_t over = row[x]; over >> 24) {
                for (int dy = 0; dy < kBy; dy++) {
                    std::fill_n(&pixels[static_cast<size_t>(y * kBy + dy) * outWidth + static_cast<size_t>(x * kBy)], kBy, over);
                }
            }
        }
    }
}

bool Port::Windowed(std::vector<uint32_t> &pixels, Zoomed &zoomed, bool readouts) {
    // (a mode that frames a picture wider than it is shown: its own camera, not the zoom)
    if (FramedColumns() && !readouts) {
        zoomed.keep.clear();
        zoomed.panel = false;
        Framed(pixels, zoomed);
        return false;
    }
    frameCamera.settled = false;
    const int across = ShownWidth();
    // A mode that wants the zoom while it runs (Game::zoomWanted): its choice, and the player's put back after
    {
        static int wantedBefore = 0, choiceBefore = 0;
        const int wanted = TheGame().zoomWanted && Zoom::Possible() ? TheGame().zoomWanted() : 0;
        if (wanted != wantedBefore) {
            if (wantedBefore == 0) {
                choiceBefore = zoom.Choice();
            }
            zoom.Choose(wanted ? wanted : choiceBefore);
            wantedBefore = wanted;
        }
    }
    zoom.Follow(across, Video::kHeight);
    const Menu::Rate rate = menu.GameRate();
    if (rate.frames != saidRate.frames || rate.ticks != saidRate.ticks) {
        saidRate = rate;
        speedTicks = kSpeedTicks;
    } else if (speedTicks > 0) {
        speedTicks--;
    }
    if (shotTicks > 0) {
        shotTicks--;
    }
    zoomed.keep.clear();
    zoomed.panel = false;
    if (!zoom.View(across, Video::kHeight, zoomed.view)) {
        if (readouts) {
            Readouts(pixels);
        } else {
            Shown(pixels);
        }
        return false;
    }
    if (readouts) {
        Readouts(pixels, &zoomed.keep);
        return true;
    }
    // (the game's own picture above, the one with the readout below)
    // (not where the game's sources put the picture together from other frames: the last frame run is not the one shown)
    const bool apart = zoom.KeepsPanel() && machine->Unpanelled() && machine->PictureWidth() == across && !cps2recomp::PictureMade();
    Shown(pixels, &zoomed.keep, false, 0, !apart);
    const uint32_t *above = machine->Picture();
    static std::vector<uint32_t> unpanelled;
    if (apart) {
        // The panel left where it is (zoom.h, by distance): above, the game's picture without it, with the boxes the game's
        // sources draw over the fight (zoomed with it: hit boxes, a mode's ball); below, of the one with the readout,
        // only the panel's pixels and the readout's panels, the rest clear
        unpanelled.assign(machine->Unpanelled(), machine->Unpanelled() + across * Video::kHeight);
        DrawHud(unpanelled.data(), across, Video::kHeight, nullptr, port::kHudBoxes);
        above = unpanelled.data();
        const uint8_t *panel = machine->PanelPixels();
        std::vector<uint8_t> kept(pixels.size(), 0);
        for (const SDL_Rect &keep : zoomed.keep) {
            for (int y = std::max(keep.y, 0); y < std::min(keep.y + keep.h, +Video::kHeight); y++) {
                for (int x = std::max(keep.x, 0); x < std::min(keep.x + keep.w, across); x++) {
                    kept[static_cast<size_t>(y) * across + x] = 1;
                }
            }
        }
        for (size_t n = 0; n < pixels.size(); n++) {
            pixels[n] = panel[n] || kept[n] ? pixels[n] | 0xFF000000u : 0;
        }
        zoomed.panel = true;
    }
    pixels.insert(pixels.begin(), above, above + across * Video::kHeight);
    return true;
}

void Port::MenuPicture(std::vector<uint32_t> &pixels, uint32_t &width, uint32_t &height) const {
    std::vector<uint32_t> shown;
    Shown(shown);
    const uint32_t across = static_cast<uint32_t>(ShownWidth());
    height = Video::kHeight * 3;
    width = height * 4 / 3 * across / Video::kWidth;
    if (const int columns = FramedColumns()) {
        // (a framed picture, Port::Framed: the menu in the shape of its columns, over all of the picture at the bottom of it,
        // as wide as that shape and as much shorter, black above)
        width = height * 4 / 3 * static_cast<uint32_t>(columns) / Video::kWidth;
        pixels.assign(static_cast<size_t>(width) * height, 0xFF000000u);
        const uint32_t tall = height * static_cast<uint32_t>(columns) / across;
        for (uint32_t y = 0; y < tall; y++) {
            const uint32_t *from = &shown[static_cast<size_t>(y * Video::kHeight / tall) * across];
            uint32_t *to = &pixels[static_cast<size_t>(height - tall + y) * width];
            for (uint32_t x = 0; x < width; x++) {
                to[x] = from[x * across / width];
            }
        }
        return;
    }
    pixels.resize(static_cast<size_t>(width) * height);
    if (port::Turned()) {
        // (the menu stays as it is, over the picture stood up in its middle at its shape, black beside it)
        std::vector<uint32_t> turned;
        port::TurnPicture(shown.data(), static_cast<int>(across), turned);
        const uint32_t tall = height, wide = static_cast<uint32_t>(std::lround(tall * port::PictureShape(Video::kHeight, static_cast<int>(across), port::Shape::Arcade, 1.0f)));
        const uint32_t left = (width - std::min(wide, width)) / 2;
        std::fill(pixels.begin(), pixels.end(), 0xFF000000u);
        for (uint32_t y = 0; y < tall; y++) {
            const uint32_t *from = &turned[static_cast<size_t>(y * across / tall) * Video::kHeight];
            uint32_t *to = &pixels[static_cast<size_t>(y) * width + left];
            for (uint32_t x = 0; x < wide && left + x < width; x++) {
                to[x] = from[x * Video::kHeight / wide];
            }
        }
        return;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *from = &shown[static_cast<size_t>(y / 3) * across];
        uint32_t *to = &pixels[static_cast<size_t>(y) * width];
        for (uint32_t x = 0; x < width; x++) {
            to[x] = from[x * across / width];
        }
    }
}

std::string Port::PlayerFolder() const {
    // Saves live beside --eeprom even when that file is never created. Accept both separator styles because the
    // launcher builds the path with std::filesystem on Windows.
    const size_t slash = opt.eepromPath.find_last_of("/\\");
    return slash == std::string::npos ? "" : opt.eepromPath.substr(0, slash + 1);
}

std::string Port::StatePath(int slot) const {
    return PlayerFolder() + "state" + std::to_string(slot) + ".bin";
}

std::string Port::SavestateDir() const {
    return PlayerFolder() + "savestates/";
}

std::vector<Port::SavestateEntry> Port::ListSavestates() const {
    std::vector<SavestateEntry> out;
    const std::filesystem::path dir = TextPath(SavestateDir());
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return out;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto path = entry.path();
        const std::string ext = path.extension().string();
        if (ext == ".state" || ext == ".bin") {
            SavestateEntry e;
            e.name = PathText(path.filename());
            e.path = PathText(path);
            std::error_code ec;
            auto t = std::filesystem::last_write_time(path, ec);
            if (!ec) {
                auto sctp = std::chrono::file_clock::to_sys(t);
                std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
                char buf[64];
                if (std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", std::localtime(&tt))) {
                    e.date = buf;
                }
            }
            out.push_back(e);
        }
    }
    std::sort(out.begin(), out.end(), [](const SavestateEntry &a, const SavestateEntry &b) {
        // natural-ish: savestate2 before savestate10
        auto key = [](const std::string &s) {
            size_t i = 0; while (i < s.size() && !std::isdigit((unsigned char)s[i])) i++;
            long long n = -1; if (i < s.size()) { try { n = std::stoll(s.substr(i)); } catch (...) {} }
            return std::pair<std::string,long long>(s.substr(0,i), n);
        };
        return key(a.name) < key(b.name);
    });
    return out;
}

std::string Port::NextSavestatePath() const {
    const std::filesystem::path dir = TextPath(SavestateDir());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    int n = 1;
    for (;;) {
        const std::string name = "savestate" + std::to_string(n) + ".state";
        const std::filesystem::path path = dir / name;
        if (!std::filesystem::exists(path, ec)) {
            return PathText(path);
        }
        n++;
        if (n > 9999) {
            return PathText(dir / "savestate.state");
        }
    }
}

bool Port::Screenshot() {
    const std::string folder = PlayerFolder() + "screenshots/";
    SDL_CreateDirectory(folder.c_str());
    char stamp[32] = "";
    const std::time_t now = std::time(nullptr);
    if (const std::tm *local = std::localtime(&now)) {
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H.%M.%S", local);
    }
    // (another in the same second: a number after it)
    std::string name = std::string(GAME_ID " ") + stamp;
    for (int n = 2; std::filesystem::exists(std::filesystem::u8path(folder + name + ".png")); n++) {
        name = std::string(GAME_ID " ") + stamp + " " + std::to_string(n);
    }
    const int ticks = shotTicks;
    shotTicks = 0; // (not the last one's line in this one)
    std::vector<uint32_t> shown;
    Shown(shown);
    shotTicks = ticks;
    const std::string path = folder + name + ".png";
    if (!WritePng(path.c_str(), shown.data(), static_cast<uint32_t>(ShownWidth()), Video::kHeight)) {
        fprintf(stderr, "screenshot: could not write %s\n", path.c_str());
        shotSaid = "SCREENSHOT NOT SAVED";
        shotTicks = kSpeedTicks;
        return false;
    }
    fprintf(stderr, "screenshot: %s\n", path.c_str());
    shotSaid = "SCREENSHOT SAVED  screenshots/" + name + ".png";
    shotTicks = kSpeedTicks;
    return true;
}

bool Port::SaveState(const std::string &path, std::string &error) {
    std::vector<uint8_t> data;
    Archive ar(data, true);
    ar.Mark(0x43505332);
    uint32_t version = kStateVersion;
    ar.Pod(version);
    machine->Serialize(ar);
    if (TheGame().state) {
        TheGame().state(ar);
    }
    std::error_code dirError;
    std::filesystem::create_directories(TextPath(FolderOf(path)), dirError);
    if (!WriteFile(path, data.data(), data.size())) {
        error = "cannot write " + path;
        return false;
    }
    return true;
}

bool Port::LoadState(const std::string &path, std::string &error) {
    std::vector<uint8_t> data;
    if (!ReadFile(path, data)) {
        error = "cannot read " + path;
        return false;
    }
    Archive ar(data, false);
    ar.Mark(0x43505332);
    uint32_t version = 0;
    ar.Pod(version);
    const bool known = version >= 5 && version <= kStateVersion;
    ar.version = version;
    if (ar.Ok() && known) {
        machine->Serialize(ar);
        if (TheGame().state) {
            TheGame().state(ar);
        }
    }
    if (!ar.Ok() || !known) {
        error = path + " is not a state this build wrote";
        machine->Reset();
        return false;
    }
    return true;
}

// --music-test: each piece of the game's music (machine/soundtrack.h) on the board in turn, opt.musicTest frames each,
// and how long it made a sound for: a song that ends of itself is quiet well before the next (a fanfare, a game over)
void Port::MusicTest() {
    uint8_t *shared = machine->soundRam;
    const std::vector<uint16_t> &songs = machine->soundtrack.MusicSongs();
    // (the sound made since the last frame: when it was last heard)
    int64_t loudest = 0;
    for (size_t n = 0; n < machine->audio.size(); n++) {
        loudest = std::max<int64_t>(loudest, std::abs(static_cast<int>(machine->audio[n])));
    }
    if (loudest > 64 && musicTestAt) {
        musicTestHeard = machine->frame;
    }
    if (shared[0xFFD] != 0x88 || shared[0xFFF] != 0xFF || machine->frame < 600 || shared[0x00F] != 0xFF ||
        (musicTestAt && machine->frame - musicTestAt < opt.musicTest)) {
        return;
    }
    if (musicTestAt) {
        const uint16_t song = songs[musicTestIndex - 1];
        const uint64_t heard = musicTestHeard >= musicTestAt ? musicTestHeard - musicTestAt : 0;
        printf("music %02X: sound for %.1f s of %.1f%s\n", song, heard / Machine::kFramesPerSecond, opt.musicTest / Machine::kFramesPerSecond,
               heard + 120 < opt.musicTest ? " (ends)" : "");
        fflush(stdout);
    }
    if (musicTestIndex >= songs.size()) {
        quit = true;
        return;
    }
    const uint16_t song = songs[musicTestIndex++];
    uint8_t command[16] = {static_cast<uint8_t>(song >> 8), static_cast<uint8_t>(song), 0, 0, 0, 0, 0, 0x10};
    memcpy(shared, command, 15);
    shared[0x00F] = 0;
    musicTestAt = machine->frame;
    musicTestHeard = 0;
}

// --sound-test: once the game has the sound side going, a command every so many frames in place of whatever
// the game sends: each song in turn with made-up placing, and now and then one of the other commands with
// made-up numbers. For --sound check: far more of the driver than a game's play reaches.
void Port::SoundTest() {
    uint8_t *shared = machine->soundRam;
    machine->monoForTest = opt.soundTest % 4 == 0; // (every fourth seed)
    // (not at once: the sound program takes the game's stereo setting in its first interrupts)
    if (shared[0xFFD] != 0x88 || shared[0xFFF] != 0xFF || machine->frame < 400 || machine->frame % opt.soundTestEvery ||
        shared[0x00F] != 0xFF) {
        return;
    }
    auto random = [&]() {
        soundTestState = soundTestState * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(soundTestState >> 33);
    };
    if (!soundTestState) {
        soundTestState = opt.soundTest;
        // Songs of the kinds this game's sound ROM may have none of, made up and put in the ROM's empty end
        // under song numbers the game does not use: single samples, ADPCM samples, and sequences with the
        // commands sequences seldom have (the driver's layout: sound/driver.cpp)
        std::vector<uint8_t> &rom = roms.soundProgram;
        const uint32_t table = static_cast<uint32_t>(rom[0x3FE0] | (rom[0x3FE1] << 8));
        const unsigned songs = static_cast<unsigned>((rom[table] << 8) | rom[table + 1]);
        uint32_t at = 0x30000;
        unsigned slot = 0;
        auto add = [&](const std::vector<uint8_t> &song) {
            for (; slot < songs; slot++) {
                uint8_t *entry = &rom[table + 5 + slot * 4];
                if (!(entry[0] | entry[1] | entry[2]) && at + song.size() <= rom.size()) {
                    entry[0] = static_cast<uint8_t>(at >> 16), entry[1] = static_cast<uint8_t>(at >> 8), entry[2] = static_cast<uint8_t>(at);
                    memcpy(&rom[at], song.data(), song.size());
                    at += static_cast<uint32_t>(song.size());
                    slot++;
                    return;
                }
            }
        };
        auto byte = [&](uint32_t range) {
            return static_cast<uint8_t>(random() % range);
        };
        auto track = [&](bool music) {
            std::vector<uint8_t> t = {0xC1, 0x01, byte(256), 0xC2, 0x00, 0xC4, byte(60), 0xC6, static_cast<uint8_t>(0x40 + byte(0x40)),
                                      0xC8, static_cast<uint8_t>(0x40 + byte(0x40)), 0xDE, byte(256), 0xDF, byte(256), 0xDF, byte(256),
                                      0xDC, byte(256), 0xDD, byte(256), 0xDD, byte(256), 0xC3, byte(256), 0xE1, byte(128), 0xC5, byte(128),
                                      0xE2, byte(128), 0xE0, byte(2), 0xE3, byte(0x30), 0xC9, byte(128), 0xE6, byte(128)};
            if (music) {
                t.insert(t.end(), {0xC7, byte(128)});
            }
            auto note = [&](bool tied) {
                t.insert(t.end(), {static_cast<uint8_t>(0x80 + byte(0x40)), static_cast<uint8_t>(0x24 + byte(0x30) + (tied ? 0x80 : 0))});
                if (byte(4) == 0) {
                    t.push_back(static_cast<uint8_t>(0x81 + byte(3)));
                }
                t.push_back(byte(128));
                if (byte(5) == 0) {
                    t.push_back(1);
                }
                t.push_back(static_cast<uint8_t>(1 + byte(60)));
            };
            auto jumpTo = [&](size_t operand, size_t target) {
                const int offset = static_cast<int>(target) - static_cast<int>(operand + 2);
                t[operand] = static_cast<uint8_t>(offset >> 8), t[operand + 1] = static_cast<uint8_t>(offset);
            };
            t.insert(t.end(), {0xC0, 0xD3});
            note(false);
            const size_t out = t.size() + 1;
            t.insert(t.end(), {0xDB, 0, 0});
            note(true);
            note(false);
            t.insert(t.end(), {0xD7, static_cast<uint8_t>(byte(4))});
            if (t.back() == 0) {
                t.back() = 2;
            }
            jumpTo(out, t.size());
            const size_t second = t.size() + 1;
            t.insert(t.end(), {0xCD, 0, 0, 0xCB});
            note(false);
            t.push_back(0xCA);
            jumpTo(second, t.size());
            note(false);
            const size_t end = t.size() + 1;
            t.insert(t.end(), {0xCC, 0, 0});
            note(false);
            jumpTo(end, t.size());
            t.insert(t.end(), {0xCB, 0xFF});
            return t;
        };
        // (and of the first table's instruments, some whose notes start again after a sound effect and take
        // the game's pitch shift, and some that are silent once they have decayed)
        const uint32_t instruments = static_cast<uint32_t>(rom[0x3FE4] | (rom[0x3FE5] << 8));
        for (unsigned n = 40; n < 60; n++) {
            if (n < 50) {
                rom[instruments + n * 8 + 5] = 0;
            } else {
                rom[instruments + n * 8 + 1] |= 0x80;
            }
        }
        for (int n = 0; n < 150; n++) {
            const uint32_t kind = random() % 5;
            if (kind < 2) {
                const bool instrument = random() % 2;
                add({static_cast<uint8_t>(0x80 + byte(16)), static_cast<uint8_t>(byte(0x20) | (byte(6) ? 0 : 0x80)), 0,
                     static_cast<uint8_t>(1 + byte(120)), 0, byte(100), byte(128), static_cast<uint8_t>(instrument ? 0x80 + byte(2) : 0),
                     byte(60), static_cast<uint8_t>(0x30 + byte(0x30)), byte(256)});
            } else if (kind == 2) {
                add({static_cast<uint8_t>(0x90 + byte(3)), static_cast<uint8_t>(byte(0x20) | (byte(4) ? 0 : 0x80)), byte(128), 0, byte(60)});
            } else {
                const bool music = kind == 4 && random() % 3 == 0;
                std::vector<uint8_t> song(33, 0);
                song[0] = music ? 0 : static_cast<uint8_t>(1 + byte(0x30));
                for (unsigned voice = 0; voice < 16; voice++) {
                    if (random() % 4 == 0) {
                        song[1 + voice * 2] = static_cast<uint8_t>(song.size() >> 8), song[2 + voice * 2] = static_cast<uint8_t>(song.size());
                        const std::vector<uint8_t> t = track(music);
                        song.insert(song.end(), t.begin(), t.end());
                    }
                }
                add(song);
            }
        }
    }
    uint8_t command[16] = {};
    const uint32_t pick = random() % 16;
    if (pick < 11) {
        command[0] = static_cast<uint8_t>(soundTestSong >> 8);
        command[1] = static_cast<uint8_t>(soundTestSong);
        soundTestSong++;
        command[6] = static_cast<uint8_t>(random() % 3 ? random() % 8 : 0);
        command[7] = static_cast<uint8_t>(random() % 0x24);
        command[8] = static_cast<uint8_t>(random() % 0x24);
        command[9] = static_cast<uint8_t>(random() % 3);
        command[10] = static_cast<uint8_t>(random());
        command[11] = static_cast<uint8_t>(random() % 3);
        command[12] = static_cast<uint8_t>(random());
    } else {
        static const uint8_t others[] = {0, 1, 2, 2, 3, 4, 5, 6, 7, 6, 7, 8, 9, 12, 13, 12, 13, 8, 9};
        command[0] = 0xFF;
        command[1] = others[random() % sizeof(others)];
        command[2] = static_cast<uint8_t>(random());
        command[3] = static_cast<uint8_t>(random() % 2 ? 0xFF : random() % 4);
        command[4] = static_cast<uint8_t>(command[1] == 2 ? random() % 16 : command[1] == 4 ? random() % 3 : random());
    }
    memcpy(shared, command, 15);
    shared[0x00F] = 0;
}

void Port::KeepState(std::vector<uint8_t> &data) {
    data.clear();
    Archive ar(data, true);
    machine->Serialize(ar);
    if (TheGame().state) {
        TheGame().state(ar);
    }
}

void Port::PutBackState(const std::vector<uint8_t> &data) {
    std::vector<uint8_t> &from = const_cast<std::vector<uint8_t> &>(data); // (an Archive that reads does not change it)
    Archive ar(from, false);
    machine->Serialize(ar);
    if (TheGame().state) {
        TheGame().state(ar);
    }
}

void Port::Step(const uint16_t *players) {
    memcpy(machine->players, players, sizeof(machine->players));
    if (std::string(GAME_ROM_SET) == "rungun2") {
        ApplyRng2Options(*machine, false);
    }
    ApplyBoardOptions(*machine);
    ApplyCheats();
    if (TheGame().beforeFrame) {
        TheGame().beforeFrame(*machine);
    }
    // (the zoom by distance leaves the game's panel where it is: the frame drawn with it apart, zoom.h)
    machine->panel = zoom.KeepsPanel() || (TheGame().framedColumns && TheGame().framedColumns() > 0)
                         ? Machine::Panel{TheGame().panel, TheGame().panelLayers}
                         : Machine::Panel{};
    if (std::string(GAME_ROM_SET) == "rungun") {
        auto &fx = machine->rungunFx.cfg;
        if (!std::getenv("CPS2RECOMP_RG_FX")) {
            if (!std::getenv("CPS2RECOMP_RG_SHADOWS")) fx.shadows = FeatureValue("rg_fx_shadows") != 0;
            if (!std::getenv("CPS2RECOMP_RG_REFLECTIONS")) fx.reflections = FeatureValue("rg_fx_reflections") != 0;
            if (!std::getenv("CPS2RECOMP_RG_LIGHTING")) fx.lighting = FeatureValue("rg_fx_lighting") != 0;
            if (!std::getenv("CPS2RECOMP_RG_BLOOM")) fx.bloom = FeatureValue("rg_fx_bloom") != 0;
            if (!std::getenv("CPS2RECOMP_RG_PARTICLES")) fx.particles = FeatureValue("rg_fx_particles") != 0;
            if (!std::getenv("CPS2RECOMP_RG_TRAILS")) fx.trails = FeatureValue("rg_fx_trails") != 0;
        }
        if (!std::getenv("CPS2RECOMP_RG_WIDE")) {
            fx.wide16_9 = FeatureValue("display_shape") == 1;
        }
        if (const char *smooth = std::getenv("CPS2RECOMP_RG_SMOOTH_PRESENT")) {
            machine->wantRozLayers = strcmp(smooth, "0") != 0;
        } else {
            machine->wantRozLayers = FeatureValue("rg_present_smooth") != 0;
        }
        if (const char *reverb = std::getenv("CPS2RECOMP_RG_REVERB")) {
            machine->wantReverb = strcmp(reverb, "0") != 0;
        } else {
            machine->wantReverb = FeatureValue("rg_audio_reverb") != 0;
        }
    }
    machine->RunFrame();
    if (opt.musicTest) {
        MusicTest();
    }
    if (opt.soundTest) {
        SoundTest();
    }
    if (TheGame().frame) {
        TheGame().frame(*machine);
    }
}

// --rollback-test (port.h, RollbackTest): the frame run with the others' controls guessed where they have not
// come, then, as the others' controls come, the frames guessed wrong run again
void Port::RollbackFrame(const uint16_t *real) {
    RollbackTest &t = rollbackTest;
    using Clock = std::chrono::steady_clock;
    const auto seconds = [](Clock::time_point since) { return std::chrono::duration<double>(Clock::now() - since).count(); };
    const Clock::time_point began = Clock::now();
    const auto keep = [&](RollbackTest::Kept &k) {
        const Clock::time_point at = Clock::now();
        KeepState(k.state);
        k.sound = machine->audio.size();
        t.keepTime += seconds(at);
        t.keeps++;
        t.stateSize = k.state.size();
    };
    const auto step = [&](const Movie::Pads &used) {
        const Clock::time_point at = Clock::now();
        Step(used.data());
        t.stepTime += seconds(at);
        t.steps++;
    };
    const auto guessed = [&](const uint16_t *pads, uint64_t at) {
        Movie::Pads used;
        std::copy(pads, pads + Machine::kMaxPlayers, used.begin());
        if (at >= t.confirmed) {
            const Movie::Pads last = t.confirmed ? t.kept[(t.confirmed - 1) % RollbackTest::kKept].real : Movie::Pads{};
            std::copy(last.begin() + 1, last.end(), used.begin() + 1);
        }
        return used;
    };
    RollbackTest::Kept &now = t.kept[frame % RollbackTest::kKept];
    keep(now);
    std::copy(real, real + Machine::kMaxPlayers, now.real.begin());
    now.used = guessed(real, frame);
    step(now.used);
    now.hash = hashFile ? StateHash() : 0;
    // The others' controls come up to here (the lag changes now and then, and never takes back what has come)
    if (Random(t.random) % 20 == 0) {
        t.lag = static_cast<int>(Random(t.random) % (RollbackTest::kMostLag + 1));
    }
    if (opt.frames && frame + 1 >= opt.frames) {
        t.lag = 0; // (the run's last frame: everything has come, so that what it ends on can be compared)
    }
    const uint64_t upTo = std::max<uint64_t>(t.confirmed, frame + 1 >= static_cast<uint64_t>(t.lag) ? frame + 1 - t.lag : 0);
    uint64_t wrong = upTo;
    for (uint64_t at = t.confirmed; at < upTo; at++) {
        const RollbackTest::Kept &k = t.kept[at % RollbackTest::kKept];
        if (k.used != k.real) {
            wrong = at;
            break;
        }
    }
    // (the hash log has a frame once its controls are the real ones and it has been run with them)
    const auto logConfirmed = [&](uint64_t from) {
        for (uint64_t at = from; hashFile && at < upTo; at++) {
            fprintf(hashFile, "%llu %08x\n", static_cast<unsigned long long>(at + 1), t.kept[at % RollbackTest::kKept].hash);
        }
    };
    const uint64_t from = t.confirmed;
    t.confirmed = upTo;
    if (wrong == upTo) {
        logConfirmed(from);
        t.frameTimes.push_back(static_cast<float>(seconds(began)));
        return;
    }
    t.rollbacks++;
    t.rerun += frame + 1 - wrong;
    t.most = std::max<uint64_t>(t.most, frame + 1 - wrong);
    const Clock::time_point putting = Clock::now();
    PutBackState(t.kept[wrong % RollbackTest::kKept].state);
    t.putBackTime += seconds(putting);
    t.putBacks++;
    machine->audio.resize(t.kept[wrong % RollbackTest::kKept].sound);
    for (uint64_t at = wrong; at <= frame; at++) {
        RollbackTest::Kept &k = t.kept[at % RollbackTest::kKept];
        if (at != wrong) {
            keep(k);
        }
        k.used = guessed(k.real.data(), at);
        // (only the last frame's picture is seen; a hash log with the picture in it has them all drawn)
        machine->drawing = at == frame || (hashFile && !opt.hashNoPicture);
        step(k.used);
        k.hash = hashFile ? StateHash() : 0;
    }
    logConfirmed(from);
    t.frameTimes.push_back(static_cast<float>(seconds(began)));
}

// Run-ahead: after the frame, the frames after it are run with the controls as they are and the picture (and
// the readout) of the last is the one shown; then the machine and the game's sources are put back as they were
// after the frame, and its sound is the frame's own. So the game goes on exactly as without it, and the picture
// shows what a press does a frame or two sooner. Not done for a frame a spare machine ran in (runtime/spare.h).
void Port::RunAhead() {
    const int ahead = FeatureValue("run_ahead");
    // (nor while stopped, stepped a frame at a time or slowed: there the frame shown is the frame)
    if (ahead <= 0 || FastForward() || hurry || SpareRan() || paused || !menu.FullSpeed() ||
        (TheGame().noRunAhead && TheGame().noRunAhead())) {
        return;
    }
    static std::vector<uint8_t> kept;
    KeepState(kept);
    const size_t sound = machine->audio.size();
    uint16_t held[Machine::kMaxPlayers];
    memcpy(held, machine->players, sizeof(held));
    SetRunningAhead(true);
    for (int n = 0; n < ahead; n++) {
        memcpy(machine->players, held, sizeof(held));
        if (TheGame().beforeFrame) {
            TheGame().beforeFrame(*machine);
        }
        if (std::string(GAME_ROM_SET) == "rungun") {
        auto &fx = machine->rungunFx.cfg;
        if (!std::getenv("CPS2RECOMP_RG_FX")) {
            if (!std::getenv("CPS2RECOMP_RG_SHADOWS")) fx.shadows = FeatureValue("rg_fx_shadows") != 0;
            if (!std::getenv("CPS2RECOMP_RG_REFLECTIONS")) fx.reflections = FeatureValue("rg_fx_reflections") != 0;
            if (!std::getenv("CPS2RECOMP_RG_LIGHTING")) fx.lighting = FeatureValue("rg_fx_lighting") != 0;
            if (!std::getenv("CPS2RECOMP_RG_BLOOM")) fx.bloom = FeatureValue("rg_fx_bloom") != 0;
            if (!std::getenv("CPS2RECOMP_RG_PARTICLES")) fx.particles = FeatureValue("rg_fx_particles") != 0;
            if (!std::getenv("CPS2RECOMP_RG_TRAILS")) fx.trails = FeatureValue("rg_fx_trails") != 0;
        }
        if (!std::getenv("CPS2RECOMP_RG_WIDE")) {
            fx.wide16_9 = FeatureValue("display_shape") == 1;
        }
        if (const char *smooth = std::getenv("CPS2RECOMP_RG_SMOOTH_PRESENT")) {
            machine->wantRozLayers = strcmp(smooth, "0") != 0;
        } else {
            machine->wantRozLayers = FeatureValue("rg_present_smooth") != 0;
        }
        if (const char *reverb = std::getenv("CPS2RECOMP_RG_REVERB")) {
            machine->wantReverb = strcmp(reverb, "0") != 0;
        } else {
            machine->wantReverb = FeatureValue("rg_audio_reverb") != 0;
        }
    }
    machine->RunFrame();
        if (TheGame().frame) {
            TheGame().frame(*machine);
        }
    }
    PutBackState(kept);
    SetRunningAhead(false);
    machine->audio.resize(sound);
    memcpy(machine->players, held, sizeof(held));
}

// Online: a round's result, the frame it comes (once: a second's quiet after it before the next, so that a frame run
// again in a rollback is not counted twice), and a match won when a player has won its rounds
void Port::Streaks() {
    const int result = battle::RoundResultNow();
    if (result < 0) {
        return; // (not a fighting game)
    }
    if (result == 0) {
        if (++roundQuiet >= 60) {
            roundCounted = false;
        }
        return;
    }
    roundQuiet = 0;
    if (roundCounted) {
        return;
    }
    roundCounted = true;
    if (result == 3 || !cameIn || !otherIn) {
        return; // (a draw; or a fight against the computer, before both have come in)
    }
    const int winner = result - 1;
    if (++roundsWon[winner] >= battle::RoundsToWin()) {
        streak[winner]++;
        streak[1 - winner] = 0;
        roundsWon[0] = roundsWon[1] = 0;
        fprintf(stderr, "online: player %d won the match (%d in a row)\n", winner + 1, streak[winner]);
    }
}

// Online play (netplay.h): the other side found and agreed with before the first frame; with a window, a step a tick
// (Tick), the wait shown on the screen, and without, here
// The chat's lines, each said for eight seconds, five at most (the oldest go first)
namespace {
    constexpr uint64_t kChatTicks = 8 * 60;
    constexpr size_t kChatLines = 5;
}

void Port::Say() {
    std::string line = typed;
    typing = false;
    typed.clear();
    if (!net || connecting || net->Watching()) {
        return;
    }
    net->Say(line);
    const std::string name = net->MachineName(net->Local());
    if (line.find_first_not_of(' ') != std::string::npos) {
        chat.push_back({(name.empty() ? "You" : name) + ": " + line.substr(0, Netplay::kChatMost), tick + kChatTicks, true});
    }
}

void Port::HearChat() {
    for (const auto &[machine, line] : net->TakeHeard()) {
        const std::string name = net->MachineName(machine);
        fprintf(stderr, "online: chat: %s: %s\n", name.empty() ? "(no name)" : name.c_str(), line.c_str());
        chat.push_back({(name.empty() ? (net->Machines() > 2 ? "Player " + std::to_string(net->Player(machine, 0) + 1) : "Them") : name) + ": " + line,
                        tick + kChatTicks, false});
    }
    while (!chat.empty() && (chat.size() > kChatLines || chat.front().until <= tick)) {
        chat.pop_front();
    }
}

#ifdef _WIN32
static const char *const kExeSuffix = ".exe";
#else
static const char *const kExeSuffix = "";
#endif

// The launcher's player name ([online] name in its launcher.ini: the collection's, or the game's own launcher's),
// for a match hosted from the in-game menu
std::filesystem::path LauncherFolder() {
    const char *base = SDL_GetBasePath();
    if (!base) {
        return {};
    }
    std::error_code missing;
    const bool collection = !std::filesystem::exists(std::string(base) + GAME_ID "-launcher" + kExeSuffix, missing);
    const std::string name = recomp::FolderName(collection ? "CPS-2 Recomp" : GAME_NAME);  // (as the launcher names it)
    std::filesystem::path folder = recomp::PortableFolder(base);
    if (!folder.empty()) {
        folder /= std::filesystem::u8path(name);
    } else if (char *pref = SDL_GetPrefPath("", name.c_str())) {
        folder = pref;
        SDL_free(pref);
    }
    return folder;
}

namespace {
    std::string LauncherName() {
        const std::filesystem::path folder = LauncherFolder();
        if (folder.empty()) {
            return "";
        }
        recomp::Ini prefs(folder / "launcher.ini");
        prefs.load();
        return prefs.get("online", "name");
    }
}

void Port::HostFromMenu() {
    menu.Close();
    if (waitingHost) {
        StopHosting(); // (the row again: Stop hosting)
        return;
    }
    if (net || opt.headless) {
        return;
    }
    Netplay::Settings settings = opt.net;
    settings.hosting = true;
    settings.solo = true;
    settings.arcade = false;
    settings.port = Netplay::kDefaultPort;
    settings.name = LauncherName();
    settings.listed = !settings.name.empty();
    settings.renewCode.clear();
    settings.renewSecret.clear();
    waitingHost = std::make_unique<Netplay>(settings);
    std::string error;
    if (!waitingHost->Begin(*this, error)) {
        waitingHost.reset();
        fprintf(stderr, "online: %s\n", error.c_str());
        menu.Open(true);
        menu.Note(error);
        return;
    }
    opt.net = settings;
    hostedFromMenu = true;
    menu.hosting = true;
    fprintf(stderr, "online: hosting from the menu; playing alone until someone joins\n");
}

void Port::PumpHost() {
    menu.hosting = waitingHost != nullptr;
    if (!waitingHost) {
        return;
    }
    Netplay *host = waitingHost.get();
    std::string error;
    if (host->Waiting(*this, error) < 0 && waitingHost.get() == host) {
        fprintf(stderr, "online: stopped hosting: %s\n", error.c_str());
        hostNote = "Stopped hosting: " + error;
        hostNoteUntil = tick + 300;
        StopHosting();
    }
}

void Port::MatchComing() {
    fprintf(stderr, "online: someone joined: the match starts from the board's reset\n");
    ownFeatures.clear();
    for (const Feature &feature : TheGame().features) {
        ownFeatures[feature.name] = FeatureSetting(feature.name);
    }
    menu.Close();
    menu.SetFullSpeed();
    paused = false;
    steps = 0;
    typing = false;
    EndSessionFeatures();
    machine->Reset();
    machine->audio.clear();
    zoom.Forbid();
    net = std::move(waitingHost); // (Netplay::Waiting goes on, as the match's)
    menu.hosting = false;
    connecting = true;
    cameIn = false;
    frame = 0;
}

void Port::StopHosting() {
    waitingHost.reset();
    hostedFromMenu = false;
    menu.hosting = false;
    fprintf(stderr, "online: stopped hosting\n");
}

void Port::BackToSolo(bool stillHosting) {
    Netplay::Settings settings = opt.net;
    if (net) {
        if (!net->code.empty()) {
            settings.renewCode = net->code.substr(0, 3) + net->code.substr(4);
            settings.renewSecret = net->Secret();
        }
        if (!connecting) {
            net->Leave(stillHosting);
            net->Report(true);
        }
    }
    net.reset(); // (the socket closed: the port is free for hosting again)
    connecting = leaving = typing = false;
    rejoin.clear();
    chat.clear();
    for (const auto &[name, value] : ownFeatures) {
        SetFeatureForNow(name.c_str(), value);
    }
    ownFeatures.clear();
    zoom.Forbid(false);
    machine->SetBoardTiming(BoardTimingWanted());
    hostedFromMenu = false;
    if (!stillHosting) {
        fprintf(stderr, "online: playing alone again\n");
        return;
    }
    settings.invite.clear();
    settings.inviteName.clear();
    waitingHost = std::make_unique<Netplay>(settings);
    std::string error;
    if (!waitingHost->Begin(*this, error)) {
        waitingHost.reset();
        fprintf(stderr, "online: %s\n", error.c_str());
        return;
    }
    opt.net = settings;
    hostedFromMenu = true;
    fprintf(stderr, "online: playing alone again, still hosting\n");
}

void Port::LeaveOnline() {
    leaving = false;
    if (hostedFromMenu) {
        BackToSolo(false);
    } else {
        quit = true;
    }
}


void Port::OnlineEvent(int player, const std::string &text) {
    for (size_t at = 0; at < text.size();) {
        const size_t comma = std::min(text.find(',', at), text.size());
        const std::string item = text.substr(at, comma - at);
        at = comma + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string name = item.substr(0, eq);
        if (name == "mode" && player == 0) {
            const int mode = atoi(item.c_str() + eq + 1);
            const size_t colon = item.find(':', eq);
            const uint32_t seed = colon == std::string::npos ? 1 : static_cast<uint32_t>(strtoul(item.c_str() + colon + 1, nullptr, 10));
            battle::StartOnline(*machine, mode, seed);
        } else if (OwnRow(player, name)) {
            const Feature *feature = FindFeature(name);
            const int value = atoi(item.c_str() + eq + 1);
            if (feature && value >= 0 && value < static_cast<int>(std::max<size_t>(feature->choices.size(), 2))) {
                SetFeatureForNow(feature->name, value);
            }
        }
    }
}

std::vector<Port::OnlineRow> Port::OnlineRows() const {
    std::vector<OnlineRow> rows;
    if (!net || connecting || net->Watching()) {
        return rows;
    }
    const int me = net->Local();
    if (net->Players() == 2 && net->Hosting()) {
        rows.push_back({0, "", ""});
    }
    if (net->Players() == 2 && FindFeature(me == 0 ? "court_one" : "court_two")) {
        rows.push_back({1, me == 0 ? "court_one" : "court_two", "Ball battle: your fighter"});
    }
    if (net->Players() == 2 && FindFeature("team_size")) {
        const int size = FeatureValue("team_size") == 1 ? 3 : 2;
        static const char *const kOrder[3] = {"first", "second", "third"};
        for (int n = 0; n < size; n++) {
            rows.push_back({1, "team_" + std::to_string(me + 1) + "_" + std::to_string(n + 1), std::string("Tag team: your ") + kOrder[n]});
        }
    }
    rows.push_back({2, "", net->Hosting() && hostedFromMenu ? "Leave the match (play alone)" : "Leave the match"});
    return rows;
}

void Port::OnlineMenu(unsigned pressed) {
    const std::vector<OnlineRow> rows = OnlineRows();
    if (rows.empty()) {
        // (watching, or a host waiting: Confirm leaves, Back stays)
        if (pressed & recomp::kMenuConfirm) {
            LeaveOnline();
        } else if (pressed & recomp::kMenuBack) {
            leaving = false;
        }
        return;
    }
    const int count = static_cast<int>(rows.size());
    onlineRow = std::clamp(onlineRow, 0, count - 1);
    if (pressed & recomp::kMenuBack) {
        leaving = false;
        return;
    }
    if (pressed & recomp::kMenuUp) {
        onlineRow = (onlineRow + count - 1) % count;
    }
    if (pressed & recomp::kMenuDown) {
        onlineRow = (onlineRow + 1) % count;
    }
    const OnlineRow &row = rows[onlineRow];
    const int way = (pressed & recomp::kMenuRight) ? 1 : (pressed & recomp::kMenuLeft) ? -1 : 0;
    if (row.kind == 0) {
        for (int n = 0; way && n < 3; n++) { // (the next mode this game has)
            onlineMode = (onlineMode + way + 3) % 3;
            if (OnlineModeHere(onlineMode)) {
                break;
            }
        }
        if (pressed & recomp::kMenuConfirm) {
            const uint32_t seed = static_cast<uint32_t>(std::random_device()()) | 1;
            net->Command("mode=" + std::to_string(onlineMode) + ":" + std::to_string(seed));
            leaving = false;
        }
    } else if (row.kind == 1 && way) {
        const Feature *feature = FindFeature(row.feature);
        if (feature && !feature->choices.empty()) {
            const int choices = static_cast<int>(feature->choices.size());
            const auto it = onlinePicks.find(row.feature);
            const int now = it != onlinePicks.end() ? it->second : FeatureValue(feature->name);
            const int next = (now + way + choices) % choices;
            onlinePicks[row.feature] = next;
            net->Command(row.feature + "=" + std::to_string(next));
        }
    } else if (row.kind == 2 && (pressed & recomp::kMenuConfirm)) {
        LeaveOnline();
    }
}

// What the events that have come or been made say, on the screen as the chat's lines do: the host's mode, a player's
// fighters
void Port::HearEvents() {
    for (const auto &[player, text] : net->TakeEvents()) {
        if (text.rfind("hello,", 0) == 0) {
            continue; // (a player's own fighters as they came in with: not news)
        }
        const std::string name = net->MachineName(player);
        const std::string who = !net->Watching() && player == net->Local() ? "You"
                                : name.empty() ? (player == 0 ? "The host" : "Player " + std::to_string(player + 1)) : name;
        for (size_t at = 0; at < text.size();) {
            const size_t comma = std::min(text.find(',', at), text.size());
            const std::string item = text.substr(at, comma - at);
            at = comma + 1;
            const size_t eq = item.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            const std::string name = item.substr(0, eq);
            const int value = atoi(item.c_str() + eq + 1);
            std::string said;
            if (name == "mode" && player == 0 && value >= 0 && value < 3) {
                said = who + (value == 0 ? " went back to Versus" : std::string(" started ") + kOnlineModes[value]);
            } else if (const Feature *feature = FindFeature(name); feature && OwnRow(player, name) && value >= 0 &&
                                                                    value < static_cast<int>(feature->choices.size())) {
                said = who + (player == net->Local() ? " picked " : " picked ") + feature->choices[value] +
                       (name.rfind("court", 0) == 0 ? " (Ball battle)" : " (Tag team)");
            }
            if (!said.empty()) {
                fprintf(stderr, "online: %s\n", said.c_str());
                chat.push_back({said, tick + kChatTicks, !net->Watching() && player == net->Local()});
            }
        }
    }
}

bool Port::StartOnline(std::string &error) {
    if (opt.rollbackTest || !opt.moviePlay.empty() || !opt.stateLoad.empty()) {
        error = "online play: not with --rollback-test, --movie or --state-load";
        return false;
    }
    net = std::make_unique<Netplay>(opt.net);
    zoom.Forbid(); // (both players see the whole picture, as the board shows it)
    if (opt.headless && !net->Arcade()) {
        if (!net->Connect(*this, error)) {
            net.reset();
            return false;
        }
        Matched();
        return true;
    }
    if (!net->Begin(*this, error)) {
        net.reset();
        return false;
    }
    connecting = true;
    return true;
}

void Port::Again(const std::string &why) {
    Netplay::Settings settings = opt.net;
    if (net && net->Hosting()) {
        // (the same code for them to come back with; and the game from the board's reset, which the other side is sent)
        if (!net->code.empty()) {
            settings.renewCode = net->code.substr(0, 3) + net->code.substr(4);
            settings.renewSecret = net->Secret();
        }
        // (the invited player is not invited again: they had the match, and know its code)
        settings.invite.clear();
        settings.inviteName.clear();
        opt.net = settings;
        EndSessionFeatures();
        machine->Reset();
        machine->audio.clear();
    }
    fprintf(stderr, "online: %s Waiting for the match again.\n", why.c_str());
    rejoin = why;
    cameIn = false;
    frame = 0;
    net.reset(); // (the socket closed: the host's port is free for the new one)
    net = std::make_unique<Netplay>(settings);
    connecting = true;
    std::string error;
    if (!net->Begin(*this, error)) {
        fprintf(stderr, "online: %s\n", error.c_str());
        net.reset();
        againAt = tick + 180;
    }
}

// --net-arcade: a frame of the host's own play while it waits, player 1's controls only (the other players' are the
// one who comes's); counted as the match's are, from the first frame of the play
void Port::ArcadeFrame() {
    for (int player = 1; player < Machine::kMaxPlayers; player++) {
        pad[player] = 0;
    }
    RunFrame();
}

void Port::Matched() {
    connecting = false;
    net->BeginSet();
    chatHintUntil = net->Watching() ? 0 : tick + kChatTicks;
    // (the host's player, playing while it waited, is in already; the joining side is told so in the welcome)
    cameIn = net->Watching() || (net->Arcade() && cameIn);
    otherIn = net->Watching() || (!net->Hosting() && net->HostIn());
    std::string names;
    for (int player = 0; player < Machine::kMaxPlayers; player++) {
        if (net->MachineOf(player) >= 0) {
            const std::string name = net->Name(player);
            names += (names.empty() ? "" : ", ") + std::string("player ") + std::to_string(player + 1) + " " + (name.empty() ? "(no name)" : name);
        }
    }
    fprintf(stderr, "online: %s\n", names.c_str());
    if (net->Arcade()) {
        fprintf(stderr, "online: the match begins after %llu frames of the host's play\n", static_cast<unsigned long long>(frame));
    }
    streak[0] = streak[1] = roundsWon[0] = roundsWon[1] = 0;
    roundCounted = false;
    rejoin.clear();
    frame = net->Watching() ? net->WatchStart() : 0; // viewers begin at a confirmed snapshot
    // (the hashes compared leave out the picture: frames run again are not drawn)
    opt.hashNoPicture = true;
    if (net->Local() != 0) {
        opt.eepromPath.clear(); // (the board settings are the host's, for this match: the player's own are left as they are)
    }
    machine->SetBoardTiming(BoardTimingWanted());
    SoundtrackFollow();
}

// The port's rapid fire: a button the player holds is the game's pressed for two frames and let go for two, from
// the frame it goes down (so the first press is not held back). Movies keep what the player held.
void Port::RapidFire() {
    const int choice = FeatureValue("rapid_fire");
    const uint16_t buttons = choice == 1 ? kPunch1 : choice == 2 ? (kPunch1 | kPunch2 | kPunch3 | kKick1 | kKick2 | kKick3) : 0;
    for (int player = 0; player < Machine::kMaxPlayers; player++) {
        for (int bit = 0; bit < 16; bit++) {
            const uint16_t mask = static_cast<uint16_t>(1u << bit);
            if (!(buttons & mask) || !(machine->players[player] & mask)) {
                rapidHeld[player][bit] = 0;
                continue;
            }
            if ((rapidHeld[player][bit]++ / 2) % 2) {
                machine->players[player] &= static_cast<uint16_t>(~mask);
            }
        }
    }
}

// CPS2RECOMP_CALL_LOG=FROM:TO:FILE (with --cpu interp): every jsr and bsr the game's 68000 runs in frames FROM to TO,
// by where it goes: how often, and from where (for finding a game's routines a frame, docs/NATIVE_VIDEO.md)
namespace {
    std::map<uint32_t, std::map<uint32_t, uint64_t>> g_calls;
    uint64_t g_callFrom = 0, g_callTo = 0;
    std::string g_callFile;
    uint32_t g_callTask = 0; // (CPS2RECOMP_CALL_TASK=ADDR: a long of work RAM, the task record running: its number, 1 the first, kept with each)
    const uint8_t *g_callRam = nullptr;
    // (CPS2RECOMP_CALL_ORDER=FILE: each call too, in the order made, with its frame)
    FILE *g_callOrder = nullptr;
    uint64_t g_callFrame = 0;
    void LogCall(uint32_t from, uint32_t to) {
        if (g_callOrder) {
            fprintf(g_callOrder, "%llu %06X %06X\n", static_cast<unsigned long long>(g_callFrame), from & 0xFFFFFF, to & 0xFFFFFF);
        }
        uint32_t task = 0;
        if (g_callTask && g_callRam) {
            const uint8_t *p = &g_callRam[g_callTask & 0xFFFF];
            task = ((static_cast<uint32_t>(p[2] << 8 | p[3]) & 0x1FF) / 0x20 + 1) << 24; // (the record's number, 1 the first)
        }
        g_calls[to & 0xFFFFFF][(from & 0xFFFFFF) | task]++;
    }
    void WriteCalls() {
        FILE *out = g_callFile.empty() ? nullptr : fopen(g_callFile.c_str(), "w");
        if (!out) {
            return;
        }
        for (const auto &[to, froms] : g_calls) {
            uint64_t all = 0;
            for (const auto &[from, n] : froms) {
                all += n;
            }
            fprintf(out, "%06X %llu", to, static_cast<unsigned long long>(all));
            for (const auto &[from, n] : froms) {
                if (from >> 24) {
                    fprintf(out, " %06X(task %02X):%llu", from & 0xFFFFFF, from >> 24, static_cast<unsigned long long>(n));
                } else {
                    fprintf(out, " %06X:%llu", from, static_cast<unsigned long long>(n));
                }
            }
            fprintf(out, "\n");
        }
        fclose(out);
    }
}

void Port::RunFrame() {
    if (static const char *log = getenv("CPS2RECOMP_CALL_LOG"); log && g_callFile.empty()) {
        unsigned long long from = 0, to = 0;
        char file[1024] = {};
        if (sscanf(log, "%llu:%llu:%1023s", &from, &to, file) == 3) {
            g_callFrom = from;
            g_callTo = to;
            g_callFile = file;
        }
        if (const char *order = getenv("CPS2RECOMP_CALL_ORDER")) {
            g_callOrder = fopen(order, "w");
        }
        if (const char *task = getenv("CPS2RECOMP_CALL_TASK")) {
            g_callTask = static_cast<uint32_t>(strtoul(task, nullptr, 16));
            g_callRam = machine->ram.data();
        }
    }
    g_callFrame = frame;
    if (!g_callFile.empty()) {
        machine->cpu.callLog = frame >= g_callFrom && frame <= g_callTo ? LogCall : nullptr;
    }
    ClearSpareRan();
    SoundtrackFollow();
    machine->SetBoardTiming(BoardTimingWanted());
    if (!opt.moviePlay.empty()) {
        auto it = playMovie.changes.find(frame);
        if (it != playMovie.changes.end()) {
            std::copy(it->second.begin(), it->second.end(), pad);
        }
    } else if (opt.autoPlay) {
        // Made-up play, to reach as much of the game as it can: coins and start buttons now and then, sticks
        // and buttons at random, held for random lengths of time. The same seed gives the same run.
        if (frame >= opt.autoFrom) {
            for (int p = 0; p < opt.autoPlayers; p++) {
                if (Random(autoState) % 8 == 0) {
                    uint16_t held = 0;
                    const uint64_t r = Random(autoState);
                    static const uint16_t kSticks[] = {0, kLeft, kRight, kUp, kDown, kLeft | kDown, kRight | kDown,
                                                       kLeft | kUp, kRight | kUp, 0, kRight, kLeft};
                    held |= kSticks[r % 12];
                    held |= static_cast<uint16_t>((r >> 8) & (r >> 16) & 0x3F0); // punches and kicks
                    if ((r >> 32) % 24 == 0) {
                        held |= kStart;
                    }
                    if ((r >> 40) % 96 == 0) {
                        held |= kCoin;
                    }
                    autoPad[p] = held;
                }
            }
            std::copy(std::begin(autoPad), std::end(autoPad), pad);
        }
    }
    if (!opt.movieRecord.empty() && !net && memcmp(pad, lastRecorded, sizeof(pad)) != 0) { // (online: Netplay records both players)
        std::copy(std::begin(pad), std::end(pad), recMovie.changes[frame].begin());
        memcpy(lastRecorded, pad, sizeof(pad));
    }
    // (tests: --menu FRAME:KEYS[:shot.png]: the menu opened at that frame and those buttons pressed in it:
    // u d l r, a for a button)
    if (!opt.menuTest.empty() && strtoull(opt.menuTest.c_str(), nullptr, 10) == frame) {
        const size_t first = opt.menuTest.find(':'), second = opt.menuTest.find(':', first + 1);
        const std::string keys =
            opt.menuTest.substr(first + 1, second == std::string::npos ? std::string::npos : second - first - 1);
        menu.Open(true);
        for (const char key : keys) {
            MenuAct(menu.Buttons(key == 'u' ? kUp : key == 'd' ? kDown : key == 'l' ? kLeft : key == 'r' ? kRight : key == 'a' ? kPunch1 : 0));
        }
        if (second != std::string::npos && menu.IsOpen()) {
            std::vector<uint32_t> pixels;
            uint32_t width = 0, height = 0;
            MenuPicture(pixels, width, height);
            menu.Draw(pixels.data(), static_cast<int>(width), static_cast<int>(height));
            WritePng(opt.menuTest.substr(second + 1).c_str(), pixels.data(), width, height);
        }
        menu.Close();
    }
    memcpy(machine->players, pad, sizeof(pad));

    RapidFire();
    if (coinFrames > 0) {
        coinFrames--;
        machine->players[0] |= kCoin;
    }
    if (start2Frames > 0) {
        start2Frames--;
        machine->players[1] |= kStart;
    }
    machine->serviceButton = service && !net;
    machine->testSwitch = !net && (test || testFrames > 0 || (frame >= opt.testFrom && frame < opt.testTo));
    if (testFrames > 0) {
        testFrames--;
    }
    uint16_t pressed[Machine::kMaxPlayers]; // (for run-ahead's frames)
    memcpy(pressed, machine->players, sizeof(pressed));

    std::string path, error;
    if (!net && AtFrame(opt.stateLoad, frame, path) && !LoadState(path, error)) {
        fprintf(stderr, "%s\n", error.c_str());
    }
    if (net && connecting) {
        Step(pressed); // (--net-arcade: the host playing while it waits)
        cameIn = cameIn || (pressed[0] & kStart);
    } else if (net) {
        net->Frame(*this, pressed); // (this machine's player plays with player 1's controls; a second with player 2's)
        for (int person = 0; person < net->People(net->Local()); person++) {
            cameIn = cameIn || (pressed[person] & kStart);
        }
        // (the other side of the screen's panel, as the game had it: tag team's routing, fight/tag.h, done; and every
        // other machine's people as they held their controls before the routing, since a side's panel carries only the
        // Start of its person on point and its partner's then)
        const int side = ScreenSide(net->Player(net->Local(), 0));
        otherIn = otherIn || (side >= 0 && (machine->players[1 - side] & kStart));
        for (int player = 0; player < Machine::kMaxPlayers && !otherIn; player++) {
            const int at = net->MachineOf(player);
            otherIn = at >= 0 && at != net->Local() && (tag::Held(player) & kStart);
        }
        Streaks();
    } else if (opt.rollbackTest) {
        RollbackFrame(pressed);
    } else {
        Step(pressed);
    }
    frame++;
    if (!opt.layerLog.empty()) {
        // FROM:ADDR:FILE (ADDR in hex, a word of work RAM: the camera's place). For every frame from FROM on, the frame's
        // number (4 bytes), the word (2), the picture's width (2), then Video::LayerLine for each scroll screen's lines
        // (tools/stage_ends.py reads it). The probe is set from the start, so the frame just run filled it.
        static Video::LayerLine probe[3][Video::kHeight];
        static FILE *file = nullptr;
        static uint64_t from = 0;
        static uint32_t word = 0;
        if (!machine->video.layerProbe) {
            const size_t colon = opt.layerLog.find(':'), colon2 = opt.layerLog.find(':', colon + 1);
            from = strtoull(opt.layerLog.c_str(), nullptr, 10);
            word = static_cast<uint32_t>(strtoul(opt.layerLog.c_str() + colon + 1, nullptr, 16)) & 0xFFFF;
            file = fopen(opt.layerLog.c_str() + colon2 + 1, "wb");
            machine->video.layerProbe = probe;
        } else if (file && frame >= from) {
            const uint32_t number = static_cast<uint32_t>(frame);
            const uint16_t head[2] = {static_cast<uint16_t>(machine->ram[word] << 8 | machine->ram[word + 1]),
                                      static_cast<uint16_t>(machine->video.Width())};
            fwrite(&number, 4, 1, file);
            fwrite(head, 2, 2, file);
            fwrite(probe, sizeof(probe), 1, file);
            fflush(file);
        }
    }
    // (for finding things out: --poke ADDR=BYTE,... every frame; --dump-ram FRAME:file)
    if (!opt.poke.empty()) {
        const char *at = opt.poke.c_str();
        while (*at) {
            char *end;
            const uint32_t address = static_cast<uint32_t>(strtoul(at, &end, 16));
            if (*end != '=') {
                break;
            }
            SetRam8(address, static_cast<uint8_t>(strtoul(end + 1, &end, 16)));
            at = *end == ',' ? end + 1 : end;
        }
    }
    if (!opt.trace.empty()) {
        // LOW-HIGH:FILE (hex addresses): those bytes of work RAM (or of the video memory, 900000-92FFFF) after every
        // frame, one frame after another
        static FILE *file = nullptr;
        static uint32_t low = 0, high = 0;
        if (!file) {
            const size_t dash = opt.trace.find('-'), colon = opt.trace.find(':');
            low = static_cast<uint32_t>(strtoul(opt.trace.c_str(), nullptr, 16)) & 0xFFFFFF;
            high = static_cast<uint32_t>(strtoul(opt.trace.c_str() + dash + 1, nullptr, 16)) & 0xFFFFFF;
            if (low < kVideoRamLow || low >= kVideoRamHigh) {
                low &= 0xFFFF;
                high &= 0xFFFF;
            }
            file = fopen(opt.trace.c_str() + colon + 1, "wb");
        }
        if (file && high >= low) {
            fwrite(Ram(low), 1, high - low + 1, file);
            fflush(file);
        }
    }
    for (const std::string &dump : opt.dumpRam) {
        if (!AtFrame(dump, frame, path)) {
            continue;
        }
        WriteFile(path, machine->ram.data(), machine->ram.size());
        // (and beside it the video memory, and the video chips' and object registers as 16-bit words)
        WriteFile(path + ".video", machine->videoRam.data(), machine->videoRam.size());
        WriteFile(path + ".objects", machine->objectRam.data(), machine->objectRam.size());
        std::vector<uint16_t> regs(machine->cpsA, machine->cpsA + 32);
        regs.insert(regs.end(), machine->cpsB, machine->cpsB + 32);
        regs.insert(regs.end(), machine->objectRegs, machine->objectRegs + 6);
        WriteFile(path + ".regs", regs.data(), regs.size() * 2);
        auto &rgram = machine->RungunWorkRam();
        if (!rgram.empty()) WriteFile(path + ".rgram", rgram.data(), rgram.size());
    }
    if (AtFrame(opt.stateSave, frame, path) && !SaveState(path, error)) {
        fprintf(stderr, "%s\n", error.c_str());
    }
    if (hashFile && !opt.rollbackTest && !net) { // (RollbackFrame and online play log a frame when it is confirmed)
        fprintf(hashFile, "%llu %08x\n", static_cast<unsigned long long>(frame), StateHash());
    }
    if (!net) {
        memcpy(machine->players, pressed, sizeof(pressed));
        RunAhead();
    }
    guest_stages::LookFrame(*machine);
    // TEMPORARY DIAGNOSTIC (CPS2RECOMP_SHOTRANGE=a,b): restrict --shot-every to a frame range so
    // 1:1 parity captures do not pay the PNG cost during the whole run.
    static const std::pair<unsigned long long, unsigned long long> shotRange = [] {
        if (const char *e = getenv("CPS2RECOMP_SHOTRANGE")) {
            char *end = nullptr;
            unsigned long long a = strtoull(e, &end, 10);
            if (end && *end == ',') return std::make_pair(a, strtoull(end + 1, nullptr, 10));
        }
        return std::make_pair(0ull, ~0ull);
    }();
    if (opt.shotEvery && frame % opt.shotEvery == 0 && frame >= shotRange.first && frame <= shotRange.second) {
        char shot[512];
        snprintf(shot, sizeof(shot), "%s%06llu.png", opt.shotPrefix.c_str(), static_cast<unsigned long long>(frame));
        std::vector<uint32_t> shown;
        Shown(shown);
        WritePng(shot, shown.data(), ShownWidth(), Video::kHeight);
    }
    // (--video gpu-check: the frame the GPU kept, drawn with the readouts over it, as the window would show it, against
    // the CPU's picture with the readouts: gpu_picture.h)
    if (g_gpuPicture && g_gpuPicture->CanDrawKept() && !PictureMade()) {
        std::vector<uint32_t> readouts, shown;
        Readouts(readouts);
        Shown(shown);
        g_gpuPicture->CheckShown(readouts.data(), shown.data(), ShownWidth());
    }
}

void Port::Finish() {
    WriteCalls();
    guest_stages::Report(stderr);
    if (g_callOrder) {
        fclose(g_callOrder);
    }
    if (net && !connecting) {
        net->Leave();
        net->Report(true);
    }
    if (hashFile) {
        fclose(hashFile);
    }
    if (opt.rollbackTest) {
        const RollbackTest &t = rollbackTest;
        const auto ms = [](double total, uint64_t count) { return count ? 1000 * total / count : 0.0; };
        fprintf(stderr, "rollback test: %llu rollbacks, %llu frames run again, at most %llu at once\n",
                static_cast<unsigned long long>(t.rollbacks), static_cast<unsigned long long>(t.rerun),
                static_cast<unsigned long long>(t.most));
        std::vector<float> times = t.frameTimes;
        std::sort(times.begin(), times.end());
        const auto at = [&](double part) { return times.empty() ? 0.0 : 1000.0 * times[static_cast<size_t>(part * (times.size() - 1))]; };
        const size_t over = static_cast<size_t>(times.end() - std::upper_bound(times.begin(), times.end(), 1.0f / Machine::kFramesPerSecond));
        fprintf(stderr, "rollback test: a frame %.3f ms, keeping %.3f ms, putting back %.3f ms, state %zu bytes\n",
                ms(t.stepTime, t.steps), ms(t.keepTime, t.keeps), ms(t.putBackTime, t.putBacks), t.stateSize);
        fprintf(stderr, "rollback test: a frame with its rollback: half under %.2f ms, 99%% %.2f ms, 99.9%% %.2f ms, the worst %.2f ms; "
                        "%zu of %zu over a frame's time\n", at(0.5), at(0.99), at(0.999), at(1.0), over, times.size());
    }
    if (!opt.movieRecord.empty()) {
        recMovie.Save(opt.movieRecord);
    }
    if (const char *dump = getenv("CPS2RECOMP_EEPROM_DUMP")) {
        WriteFile(dump, machine->eeprom.words, sizeof(machine->eeprom.words));
    }
    if (const char *dump = getenv("CPS2RECOMP_RG_RAM_DUMP")) {
        auto &rg = machine->RungunWorkRam();
        if (!rg.empty()) {
            WriteFile(dump, rg.data(), rg.size());
        }
    }
    if (std::string(GAME_ROM_SET) == "rungun" && !opt.settingsPath.empty()) {
        recomp::Ini settings(opt.settingsPath);
        settings.load();
        const bool gameOptionsPending = settings.get("features", "rungun_options_pending") == "1";
        const uint8_t *eepromBytes = reinterpret_cast<const uint8_t *>(machine->eeprom.words);
        if (!gameOptionsPending && machine->eeprom.changed && RungunEepromChecksumOk(eepromBytes) &&
            eepromBytes[kEepDifficulty] <= 7 && eepromBytes[kEepPlayTime] <= 11) {
            rungunDifficulty = eepromBytes[kEepDifficulty];
            rungunPlayTime = eepromBytes[kEepPlayTime];
        }
        if (!gameOptionsPending) {
            settings.set("features", "rungun_difficulty", std::to_string(EepromDifficulty()));
            settings.set("features", "rungun_play_time", std::to_string(EepromPlayTime()));
        }
        settings.set("features", "volume", std::to_string(std::clamp(menu.volume, 0, 100)));
        settings.set("features", "volume_units", "percent");
        settings.save();
    }
    if (!opt.eepromPath.empty() && machine->eeprom.changed) {
        // 1.2: persist rungun EEPROM too (service menu / TAB game options).
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(opt.eepromPath).parent_path(), ec);
        WriteFile(opt.eepromPath, machine->eeprom.words, sizeof(machine->eeprom.words));
        machine->eeprom.changed = false;
    }
    if (std::string(GAME_ROM_SET) == "rungun2") {
        SaveRng2OptionsToSettings(opt, *machine);
        if (!opt.settingsPath.empty()) {
            recomp::Ini settings(opt.settingsPath);
            settings.load();
            settings.set("features", "volume", std::to_string(std::clamp(menu.volume, 0, 100)));
            settings.set("features", "volume_units", "percent");
            settings.save();
        }
    }
    if (!opt.recordEntries.empty()) {
        // The entries files: one address a line, kept sorted; ours added to what is there. The 68000's, and
        // beside it (.z80) the sound driver's.
        auto merge = [](const std::string &path, const std::vector<uint32_t> &found, const char *format) {
            std::set<uint32_t> entries;
            if (FILE *f = fopen(path.c_str(), "r")) {
                char line[64];
                while (fgets(line, sizeof(line), f)) {
                    if (line[0] != '#' && line[0] != '\n') {
                        entries.insert(static_cast<uint32_t>(strtoul(line, nullptr, 16)));
                    }
                }
                fclose(f);
            }
            const size_t before = entries.size();
            entries.insert(found.begin(), found.end());
            if (entries.size() == before && before != 0) {
                return; // (nothing new: the file is left alone)
            }
            if (FILE *f = fopen(path.c_str(), "w")) {
                fprintf(f, "# Places the game's code was seen to reach in ways the translator cannot follow\n");
                for (uint32_t e : entries) {
                    fprintf(f, format, e);
                }
                fclose(f);
            }
            fprintf(stderr, "entries: %zu new (%zu in %s)\n", entries.size() - before, entries.size(), path.c_str());
        };
        merge(opt.recordEntries, machine->cpu.newEntries, "%06X\n");
        merge(opt.recordEntries + ".z80",
              std::vector<uint32_t>(machine->soundCpu.newEntries.begin(), machine->soundCpu.newEntries.end()), "%04X\n");
    }
}

// The list --list-features writes (on Android the launcher asks the game's library for it: port/android.cpp)
// The language of the menu and the readouts (port/i18n.h): RECOMP_LANGUAGE, which the launcher sets to the one chosen
// there, else the system's
void UseLanguage() {
    AddTranslations();
    std::vector<std::string> preferred = recomp::i18n::FromEnvironment();
    int count = 0;
    if (SDL_Locale **locales = SDL_GetPreferredLocales(&count)) {
        for (int i = 0; i < count; i++) {
            preferred.push_back(std::string(locales[i]->language ? locales[i]->language : "") +
                                (locales[i]->country ? std::string("-") + locales[i]->country : std::string()));
        }
        SDL_free(locales);
    }
    recomp::i18n::SetLanguage(recomp::i18n::Resolve("", preferred));
}

// Every text the menu can show of this game (--list-text), a line each (a line break as \n): what a language's table is
// to have (port/i18n.h)
std::string MenuTextList() {
    RegisterGame();
    RegisterPortFeatures();
    std::vector<std::string> texts;
    auto add = [&](const char *text) {
        if (text && *text && std::find(texts.begin(), texts.end(), text) == texts.end()) {
            texts.push_back(text);
        }
    };
    const Game &game = TheGame();
    for (const Feature &f : game.features) {
        add(f.category);
        add(f.title);
        add(f.description);
        for (const char *choice : f.choices) {
            add(choice);
        }
    }
    for (const Command &c : game.commands) {
        add(c.category);
        add(c.title);
        add(c.description);
    }
    for (const Page &p : game.pages) {
        add(p.name);
        add(p.description);
    }
    std::string out;
    for (const std::string &text : texts) {
        for (const char c : text) {
            out += c == '\n' ? std::string("\\n") : std::string(1, c);
        }
        out += '\n';
    }
    return out;
}

std::string LauncherFeatureList() {
    RegisterGame();
    std::string definitionError;
    if (!ReadDeclaredFeatures(definitionError)) {
        fprintf(stderr, "%s\n", definitionError.c_str());
        std::exit(EXIT_FAILURE);
    }
    RegisterPortFeatures();
    std::vector<recomp::FeatureInfo> list = FeatureList();
    // (nor are the ones whose switch is on the launcher's first page: game.h, kFeatureFirstPage)
    list.erase(std::remove_if(list.begin(), list.end(), [](const recomp::FeatureInfo &f) { return f.flags & kFeatureFirstPage; }), list.end());
    return recomp::FeatureListText(list);
}

bool InCollection() {
#ifdef __ANDROID__
    return true; // (Android has only the collection's app)
#endif
    static const bool collection = [] {
        const char *base = SDL_GetBasePath();
        std::error_code missing;
        return base && !std::filesystem::exists(std::string(base) + GAME_ID "-launcher" + kExeSuffix, missing) &&
               std::filesystem::exists(std::string(base) + "cps2recomp-launcher" + kExeSuffix, missing);
    }();
    return collection;
}

} // namespace port

namespace {

void Usage() {
    fprintf(stderr,
            "%s\n"
            "  --rom PATH             the ROM set (%s): a folder with its files, or its zip\n"
            "  --rom2 PATH            (a game that reads another set too) that set: a folder or zip (else\n"
            "                         beside --rom, by the set's name)\n"
            "  --guest ID=PATH        (a game that runs other games' boards beside it) the set of game ID: the same\n"
            "  --eeprom FILE          where the board's settings memory is kept (seeded from the set's rungun.nv\n"
            "                         when missing)\n"
            "  --cpu MODE             native (translated code), blocks (the interpreter run the same way),\n"
            "                         interp (the interpreter, an instruction at a time), check\n"
            "  --sound SIDE           driver (the sound program as ordinary code), z80 (the program itself),\n"
            "                         check (both, every write to the chip compared)\n"
            "  --video SIDE           gpu (the window's picture drawn on the GPU from the records the game's video\n"
            "                         code hands over, where it can be: the default, unless the Display page's\n"
            "                         Picture drawn by says the CPU), native or cpu (drawn from those records on\n"
            "                         the CPU), board (the picture from the board's registers and memories, the\n"
            "                         reference), check (the native interface the game's video code hands over\n"
            "                         compared with the board's, every record: docs/NATIVE_VIDEO.md), gpu-check\n"
            "                         (that, and each frame drawn on the GPU from it too, read back and compared)\n"
            "  --sound-test SEED[:N]  every N frames (30) a command to the sound side: each song in turn, placed\n"
            "                         some made-up way, and the other commands (with --sound check)\n"
            "  --scale N              window size, times 224 lines (else the Display page's)\n"
            "  --zoom SIZE:PLAYER     the camera zoomed from the start: SIZE 1-4 (1.25x-2x), PLAYER 1 or 2 (3: both,\n"
            "                         4: both by their distance, the panel left as it is)\n"
            "  --fullscreen  --window (a window, after --fullscreen)  --mute  --unthrottled\n"
            "  --headless             no window, no sound, as fast as it goes\n"
            "  --frames N             stop after N frames\n"
            "  --shot-every N:PFX     write PFX<frame>.png every N frames\n"
            "  --hash-log FILE        a line per frame with a hash of the game's state\n"
            "  --hash-picture         ... of the picture only (to compare runs whose timing is not the same)\n"
            "  --hash-no-picture      ... of all but the picture (--rollback-test then draws only the frames shown)\n"
            "  --stage-check          other games' stages: their camera checked against where it is wanted, each frame\n"
            "                         they are shown, and their picture not blank (fight/guest_stages.h)\n"
            "  --stage-look FILE      the stage viewer's pictures of its stage, for tools/stage_look.py\n"
            "  --hash-no-sound        ... and without the sound side, as online play's (to compare a match's --record)\n"
            "  --hash-game            ... without the Z80 and its own memory (to compare --sound driver and z80)\n"
"  --renderer sdl|gpu     how the picture gets to the window: SDL's GPU API unless said (or not there)\n"
            "  --present-test F.png   (headless) the run's last picture drawn by the GPU path, no window, as the\n"
            "                         Display page has it (896x672 at 4:3)\n"
            "  --present-size WxH     ... in a window this big\n"
            "  --present-every N[:P]  (headless) every N frames the picture as the window draws it, zoom and all, to P000123.png\n"
                        "  --cpu-speed N          the 68000 N times as fast as the board's: the game is never short of time\n"
            "  --movie FILE           replay an input movie\n"
            "  --record FILE          record an input movie\n"
            "  --auto SEED[:FROM[:N]] made-up input (from frame FROM; for N players, 2 unless said)\n"
            "  --rollback-test SEED   each frame run as online play's rollback would: the other players' controls late\n"
            "                         and guessed, and the frames guessed wrong run again (--hash-log must not change)\n"
            "  --watch CODE          watch a running match without controlling any player\n"
            "  --net-spectators      hosting: allow spectators (off by default)\n"
            "  --host [PORT]          online play: wait for the other players (on UDP port PORT, 7845 unless said);\n"
            "                         the host is player 1, and its board settings and play features are the match's\n"
            "                         (with tag team's 2 vs 2, a match of four: up to three machines join)\n"
            "  --join ADDRESS[:PORT]  online play: go to the host at ADDRESS (player 2, or the next in a match of four),\n"
            "                         or CODE: the match the host's code names (the online service says where it is)\n"
            "  --net-people N         the people playing at this machine in a match of four, 1 or 2 (its player 1 and\n"
            "                         player 2 controls): the Online page's People at this machine unless said\n"
            "  --net-service URL      the online service that gives hosts codes (online/), or off\n"
            "  --net-list             (hosting) the match in the lobby, the Online card's list of open matches\n"
            "  --net-name NAME        ... under this name; and any machine's: shown to the other players\n"
            "  --net-say [FRAME:]TEXT (tests) TEXT said in the chat at FRAME of the match (120 unless said)\n"
            "  --net-typing TEXT      (pictures) TEXT shown as a chat line being typed, all through the match\n"
            "  --net-arcade           (hosting) the game played alone until the other player comes, who then challenges\n"
            "  --net-invite TO:FROM   (hosting) the player TO in the launcher's waiting room invited, from FROM (ids;\n"
            "                         --net-name the inviter's name)\n"
            "  --net-invite-name NAME ... TO's name, as the wait says it\n"
            "  --net-delay N          (hosting) frames each player's controls are held back, 2 unless said (0-8)\n"
            "  --net-fake MS[:JIT[:LOSS]]  (tests) each packet sent MS ms late, give or take JIT, LOSS in 100 lost\n"
            "  --test-switch FROM:TO  the operator's test switch held from frame FROM to TO\n"
            "  --music-test FRAMES    each piece of the game's music in turn on the board, FRAMES each (with the test\n"
            "                         switch held, say), and how long each made a sound for (to tell the ones that end)\n"
            "  --record-entries FILE  add the places reached by computed jumps to FILE (for tools/recomp.py)\n"
            "  --state-save F:FILE  --state-load F:FILE   at frame F\n"
            "  --features A,B         switch optional features on (--list-features lists them; -NAME: off; given\n"
            "                         more than once, all of them in order)\n"
            "  --settings FILE        settings.ini with the player's feature choices\n"
            "  --multi MODE:CHOICES   played as one of the launcher's Multi game page's games (endless:scroll:1,\n"
            "                         endless:shuffle:60); exit code 3 when it is the next game's turn\n"
            "  --shader FILE          draw through that RetroArch shader preset (.slangp), whatever the Display page says\n"
            "  --soundtrack DIR       the custom soundtrack's folder (its songs.txt names the files)\n"
            "  --list-songs           the songs the soundtrack's files are named for: name, number, what it is\n"
            "  --soundtrack-dump FILE (with --headless) write what the custom soundtrack plays to a WAV file\n"
            "  --poke A=B,...         write byte B at RAM (or video memory) address A after every frame (hex)\n"
            "  --dump-ram F:FILE      write work RAM after frame F (and FILE.video, .objects, .regs); more than once\n"
            "  --check-rewrites       run every rewritten routine and its original, and report differences\n"
            "  --no-rewrites          run the game's own routines where the sources have rewrites\n"
            "  --trace LOW-HIGH:FILE  those bytes of work RAM (or video memory) after every frame, appended to FILE\n"
            "  --layer-log F:ADDR:FILE from frame F on, what each scroll screen drew on each line, and the word at ADDR\n"
            "  --watch-writes LOW[-HIGH] report the 68000's writes to these addresses (hex), with who made them\n"
            "  --keys TICK:KEY,...    keys pressed at those ticks of the screen: p (stop/go), o (a frame on),\n"
            "                         - and = (speed), n and h (a Multi game run's next game, fast forward on/off),\n"
            "                         k1.. (the game's command keys), cNAME (a command),\n"
            "                         fNAME=N (a feature set)\n"
            "  --stats                speed, at the end\n"
            "  --audio-dump FILE      write the sound to a WAV file\n"
            "  --dump-program FILE    write the deciphered 68000 program and stop\n",
            GAME_NAME, GAME_ROM_SET);
}

bool ParseArgs(int argc, char **argv, port::Options &o) {
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> const char * { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--rom") {
            o.romPath = next();
        } else if (a == "--rom2") {
            o.extraRomPath = next();
        } else if (a == "--guest") {
            const std::string given = next();
            const size_t equals = given.find('=');
            if (equals != std::string::npos) {
                o.guestRomPaths[given.substr(0, equals)] = given.substr(equals + 1);
            }
        } else if (a == "--eeprom") {
            o.eepromPath = next();
        } else if (a == "--cpu") {
            o.cpu = next();
        } else if (a == "--music-test") {
            o.musicTest = std::max(1u, static_cast<unsigned>(strtoul(next(), nullptr, 10)));
        } else if (a == "--sound-test") {
            const std::string v = next();
            o.soundTest = strtoull(v.c_str(), nullptr, 10);
            if (const size_t colon = v.find(':'); colon != std::string::npos) {
                o.soundTestEvery = std::max(1u, static_cast<unsigned>(strtoul(v.c_str() + colon + 1, nullptr, 10)));
            }
        } else if (a == "--sound") {
            o.sound = next();
        } else if (a == "--video") {
            o.video = next();
        } else if (a == "--scale") {
            o.scale = atoi(next());
        } else if (a == "--zoom") {
            const char *spec = next();
            o.zoom = atoi(spec);
            const char *colon = strchr(spec, ':');
            o.zoomPlayer = colon ? atoi(colon + 1) - 1 : 0;
        } else if (a == "--fullscreen") {
            o.fullscreen = true;
        } else if (a == "--window") {
            o.fullscreen = false; // (the Multi game page's, after what the game's own Play says)
        } else if (a == "--mute") {
            o.mute = true;
        } else if (a == "--unthrottled") {
            o.unthrottled = true;
        } else if (a == "--headless") {
            o.headless = true;
        } else if (a == "--frames") {
            o.frames = strtoull(next(), nullptr, 10);
        } else if (a == "--present-every") {
            const std::string v = next();
            const size_t colon = v.find(':');
            o.presentEvery = strtoull(v.c_str(), nullptr, 10);
            o.presentPrefix = colon == std::string::npos ? "present_" : v.substr(colon + 1);
        } else if (a == "--shot-every") {
            const std::string v = next();
            const size_t colon = v.find(':');
            o.shotEvery = strtoull(v.c_str(), nullptr, 10);
            o.shotPrefix = colon == std::string::npos ? "shot_" : v.substr(colon + 1);
        } else if (a == "--hash-log") {
            o.hashLog = next();
        } else if (a == "--hash-no-sound") {
            o.hashNoSound = true;
        } else if (a == "--hash-no-picture") {
            o.hashNoPicture = true;
        } else if (a == "--stage-check") {
            guest_stages::Check(true);
        } else if (a == "--stage-look") {
            guest_stages::Look(next());
        } else if (a == "--hash-game") {
            o.hashGame = true;
        } else if (a == "--hash-picture") {
            o.hashPicture = true;
        } else if (a == "--renderer") {
            o.renderer = next();
        } else if (a == "--present-test") {
            o.presentTest = next();
        } else if (a == "--present-size") {
            const std::string v = next();
            o.presentWidth = atoi(v.c_str());
            o.presentHeight = v.find('x') == std::string::npos ? 0 : atoi(v.c_str() + v.find('x') + 1);
        } else if (a == "--cpu-speed") {
            o.cpuSpeed = atoi(next());
        } else if (a == "--movie") {
            o.moviePlay = next();
        } else if (a == "--record") {
            o.movieRecord = next();
        } else if (a == "--auto") {
            const std::string v = next();
            const size_t colon = v.find(':');
            o.autoPlay = true;
            o.autoSeed = strtoull(v.c_str(), nullptr, 10);
            o.autoFrom = colon == std::string::npos ? 0 : strtoull(v.c_str() + colon + 1, nullptr, 10);
            const size_t second = colon == std::string::npos ? colon : v.find(':', colon + 1);
            o.autoPlayers = second == std::string::npos ? 2 : atoi(v.c_str() + second + 1);
        } else if (a == "--rollback-test") {
            o.rollbackTest = strtoull(next(), nullptr, 10) | 1;
        } else if (a == "--host") {
            o.online = o.net.hosting = true;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                o.net.port = atoi(next());
            }
        } else if (a == "--watch") {
            o.online = o.net.watching = true;
            o.net.address = next();
        } else if (a == "--net-spectators") {
            o.net.spectators = true;
        } else if (a == "--join") {
            o.online = true;
            o.net.address = next();
        } else if (a == "--net-list") {
            o.net.listed = true;
        } else if (a == "--net-arcade") {
            o.net.arcade = true;
        } else if (a == "--net-name") {
            o.net.name = next();
        } else if (a == "--net-say") {
            o.netSay = next();
            const size_t colon = o.netSay.find(':');
            if (colon != std::string::npos && colon > 0 && o.netSay.find_first_not_of("0123456789") == colon) {
                o.netSayAt = strtoull(o.netSay.c_str(), nullptr, 10);
                o.netSay.erase(0, colon + 1);
            }
        } else if (a == "--net-command") {
            const std::string v = next();
            const size_t colon = v.find(':');
            if (colon != std::string::npos) {
                o.netCommands.push_back({strtoull(v.c_str(), nullptr, 10), v.substr(colon + 1)});
            }
        } else if (a == "--net-typing") {
            o.netTyping = next();
        } else if (a == "--net-invite") {
            // (two waiting room ids: 12 hex digits each)
            const std::string v = next();
            const size_t colon = v.find(':');
            const auto id = [](const std::string &t) { return t.size() == 12 && t.find_first_not_of("0123456789abcdef") == std::string::npos; };
            if (colon != std::string::npos && id(v.substr(0, colon)) && id(v.substr(colon + 1))) {
                o.net.invite = v.substr(0, colon);
                o.net.from = v.substr(colon + 1);
            }
        } else if (a == "--net-invite-name") {
            o.net.inviteName = next();
        } else if (a == "--net-service") {
            o.net.service = next();
        } else if (a == "--net-delay") {
            o.net.delay = atoi(next());
        } else if (a == "--net-people") {
            o.net.people = std::clamp(atoi(next()), 1, port::Netplay::kMostSeats);
        } else if (a == "--net-fake") {
            const std::string v = next();
            const size_t colon = v.find(':'), second = colon == std::string::npos ? colon : v.find(':', colon + 1);
            o.net.fakeLag = atoi(v.c_str());
            o.net.fakeJitter = colon == std::string::npos ? 0 : atoi(v.c_str() + colon + 1);
            o.net.fakeLoss = second == std::string::npos ? 0 : atoi(v.c_str() + second + 1);
        } else if (a == "--test-switch") {
            const std::string v = next();
            const size_t colon = v.find(':');
            o.testFrom = strtoull(v.c_str(), nullptr, 10);
            o.testTo = colon == std::string::npos ? ~0ull : strtoull(v.c_str() + colon + 1, nullptr, 10);
        } else if (a == "--record-entries") {
            o.recordEntries = next();
        } else if (a == "--state-save") {
            o.stateSave = next();
        } else if (a == "--state-load") {
            o.stateLoad = next();
        } else if (a == "--stats") {
            o.stats = true;
        } else if (a == "--list-features") {
            // For the launcher: one optional feature per line (recomp-common/settings.h; the ones that last a
            // session, switched in the game's menu only, are not in it)
            fputs(port::LauncherFeatureList().c_str(), stdout);
            exit(0);
        } else if (a == "--list-text") {
            // Every text of the menu's for this game (port/i18n.h): what a language's table is to have
            fputs(port::MenuTextList().c_str(), stdout);
            exit(0);
        } else if (a == "--list-songs") {
            // The songs a custom soundtrack's files are named for (the game's own names; no ROM wanted)
            RegisterGame();
            fputs(port::NamedSongs().c_str(), stdout);
            exit(0);
        } else if (a == "--settings") {
            o.settingsPath = next();
        } else if (a == "--shader") {
            o.shader = next();
        } else if (a == "--soundtrack") {
            o.soundtrack = next();
        } else if (a == "--soundtrack-dump") {
            o.soundtrackDump = next();
        } else if (a == "--multi") {
            SetMultiGame(next());
        } else if (a == "--features") {
            // (given more than once, all of them, in order: what the launcher says, then what follows it)
            const std::string more = next();
            o.features = o.features.empty() ? more : o.features + "," + more;
        } else if (a == "--watch-writes") {
            // LOW[-HIGH] (hex): who writes there; needs the interpreter, so the run is done block by block
            const std::string v = next();
            const size_t dash = v.find('-');
            o.watchLow = static_cast<uint32_t>(strtoul(v.c_str(), nullptr, 16));
            o.watchHigh = dash == std::string::npos ? o.watchLow : static_cast<uint32_t>(strtoul(v.c_str() + dash + 1, nullptr, 16));
            o.cpu = "blocks";
        } else if (a == "--check-rewrites") {
            o.checkRewrites = true;
        } else if (a == "--no-rewrites") {
            o.noRewrites = true;
        } else if (a == "--trace") {
            o.trace = next();
        } else if (a == "--layer-log") {
            o.layerLog = next();
        } else if (a == "--dump-ram") {
            o.dumpRam.push_back(next());
        } else if (a == "--poke") {
            o.poke = next();
        } else if (a == "--keys") {
            o.keys = next();
        } else if (a == "--menu") {
            o.menuTest = next();
        } else if (a == "--audio-dump") {
            o.audioDump = next();
        } else if (a == "--dump-program") {
            o.dumpProgram = next();
        } else {
            Usage();
            return false;
        }
    }
    return true;
}

// The game's program opened by itself, with nothing to say what to play (a double click on it rather than on
// the launcher): the launcher beside it is started instead, straight into the game if the player has chosen
// their ROM set in it before (its --play), or at its first page to choose one. The launcher is the game's own, or
// the collection's (cps2recomp-launcher: then at this game's page, or --play ID). True: it was started.
#ifndef __ANDROID__
bool StartLauncher() {
    const char *base = SDL_GetBasePath();
    if (!base) {
        return false;
    }
    const char *kExe = port::kExeSuffix;
    std::string launcher = std::string(base) + GAME_ID "-launcher" + kExe;
    std::error_code missing;
    bool collection = false;
    if (!std::filesystem::exists(launcher, missing)) {
        launcher = std::string(base) + "cps2recomp-launcher" + kExe;
        collection = true;
        if (!std::filesystem::exists(launcher, missing)) {
            return false;
        }
    }
    bool setUp = false;
    // (the launcher's own folder and file; the collection's keeps each game's file in a section of its own. In
    // portable mode the folder is in user/ beside the launcher, as the launcher has it: recomp-common/folders.h)
    const std::string name = recomp::FolderName(collection ? "CPS-2 Recomp" : GAME_NAME);  // (as the launcher names it)
    std::filesystem::path folder = recomp::PortableFolder(base);
    if (!folder.empty()) {
        folder /= std::filesystem::u8path(name);
    } else if (char *pref = SDL_GetPrefPath("", name.c_str())) {
        folder = pref;
        SDL_free(pref);
    }
    if (!folder.empty()) {
        recomp::Ini prefs(folder / "launcher.ini");
        prefs.load();
        setUp = !prefs.get(collection ? "game." GAME_ID : "game", "rom").empty();
    }
    const char *own[] = {launcher.c_str(), setUp ? "--play" : nullptr, nullptr};
    const char *theirs[] = {launcher.c_str(), setUp ? "--play" : "--page", GAME_ID, nullptr};
    SDL_Process *process = SDL_CreateProcess(collection ? theirs : own, false);
    if (!process) {
        return false;
    }
    SDL_DestroyProcess(process); // (only SDL's record of it: the launcher goes on)
    return true;
}
#endif

// A start that went wrong: said on the standard error, and, with a window wanted, in a message box too (a
// windowed program started by a double click has nowhere else to say it)
void SayFailed(const port::Options &opt, const std::string &error) {
    fprintf(stderr, "%s: %s\n", GAME_NAME, error.c_str());
    if (!opt.headless) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, GAME_NAME, error.c_str(), nullptr);
    }
}

} // namespace

int main(int argc, char **argv) {
    // freopen("CONOUT$", "w", stderr);
    // setvbuf(stderr, NULL, _IONBF, 0);
#ifdef _WIN32
    // Windowed GUI binary: never pop up or attach to a console window on normal startup.
    // If stderr is not already redirected by a caller/CLI tool, capture all startup checks,
    // ROM diagnostics, and errors into rungun.log beside the executable (or pref path).
    const HANDLE stdErrHandle = GetStdHandle(STD_ERROR_HANDLE);
    if (!stdErrHandle || stdErrHandle == INVALID_HANDLE_VALUE) {
        std::filesystem::path logPath;
        if (const char *base = SDL_GetBasePath()) {
            logPath = port::TextPath(base) / "rungun.log";
        }
        if (logPath.empty() || !std::freopen(logPath.string().c_str(), "w", stderr)) {
            if (char *pref = SDL_GetPrefPath("", GAME_NAME)) {
                logPath = port::TextPath(pref) / "rungun.log";
                SDL_free(pref);
                std::freopen(logPath.string().c_str(), "w", stderr);
            }
        }
        if (!logPath.empty()) {
            std::setvbuf(stderr, nullptr, _IONBF, 0);
            std::freopen(logPath.string().c_str(), "a", stdout);
        }
    }
    recomp::UseSystemProxy();  // (Windows' proxy, for the curl that asks the online service: recomp-common/proxy.h)
#endif
    port::UseLanguage();
#ifdef __ANDROID__
    port::StartOnAndroid();
#else
    if (argc == 1 && StartLauncher()) {
        return 0;
    }
#endif
    port::Port p;
    if (!ParseArgs(argc, argv, p.opt)) {
        return 2;
    }
    // A direct launch from the modern distribution discovers config/settings.ini beside bin/.
    // Keep the older games/1.0|1.1 layout readable for existing installations; explicit --settings wins.
    if (p.opt.settingsPath == "settings.ini") {
        const char *base = SDL_GetBasePath();
        if (base) {
            std::filesystem::path executableDir = port::TextPath(base).lexically_normal();
            if (executableDir.filename().empty()) executableDir = executableDir.parent_path();
            std::filesystem::path shared;
            std::vector<std::filesystem::path> legacyFiles;
            if (executableDir.filename() == "bin") {
                const std::filesystem::path install = executableDir.parent_path();
                shared = install / "config" / "settings.ini";
                legacyFiles = {install / "games" / "settings.ini", install / "games" / "1.0" / "settings.ini",
                               install / "games" / "1.1" / "settings.ini"};
            } else if (executableDir.parent_path().filename() == "games") {
                const std::filesystem::path gamesDir = executableDir.parent_path();
                shared = gamesDir / "settings.ini";
                legacyFiles = {gamesDir / "1.0" / "settings.ini", gamesDir / "1.1" / "settings.ini"};
            } else {
                // Flat layout (rungun2.exe beside settings.ini): use the one beside the exe whatever the
                // working directory is (a shortcut or another launcher may start it elsewhere, and then
                // the relative "settings.ini" would be read/written in the wrong folder).
                std::error_code flatError;
                const std::filesystem::path besideExe = executableDir / "settings.ini";
                if (std::filesystem::is_regular_file(besideExe, flatError)) shared = besideExe;
            }
            if (!shared.empty()) {
                std::error_code settingsError;
                if (!std::filesystem::exists(shared, settingsError)) {
                    std::filesystem::create_directories(shared.parent_path(), settingsError);
                    for (const auto &legacy : legacyFiles) {
                        settingsError.clear();
                        if (std::filesystem::is_regular_file(legacy, settingsError)) {
                            std::filesystem::copy_file(legacy, shared, std::filesystem::copy_options::skip_existing, settingsError);
                            if (!settingsError) break;
                        }
                    }
                }
                p.opt.settingsPath = port::PathText(shared);
            }
        }
    }
    std::string error;
    if (!p.Init(error)) {
        SayFailed(p.opt, argc == 1 ? error + "\n\nStart the game with its launcher (" GAME_ID "-launcher), which passes it your ROM set." : error);
        return 1;
    }
    if (!p.opt.dumpProgram.empty()) {
        FILE *f = fopen(p.opt.dumpProgram.c_str(), "wb");
        if (!f) {
            fprintf(stderr, "cannot write %s\n", p.opt.dumpProgram.c_str());
            return 1;
        }
        fwrite(p.roms.opcodes.data(), 1, p.roms.opcodes.size(), f);
        fclose(f);
        // (and beside it the sound driver's program: the fixed part of its ROM)
        if (FILE *sound = fopen((p.opt.dumpProgram + ".z80").c_str(), "wb")) {
            fwrite(p.roms.soundProgram.data(), 1, std::min<size_t>(p.roms.soundProgram.size(), 0x8000), sound);
            fclose(sound);
        }
        // (... and, where the Z80 deciphers its opcodes another way, the opcodes)
        if (!p.roms.soundOpcodes.empty()) {
            if (FILE *ops = fopen((p.opt.dumpProgram + ".z80ops").c_str(), "wb")) {
                fwrite(p.roms.soundOpcodes.data(), 1, p.roms.soundOpcodes.size(), ops);
                fclose(ops);
            }
        }
        // (and the program as data: what the game's tables are read from)
        if (FILE *data = fopen((p.opt.dumpProgram + ".data").c_str(), "wb")) {
            fwrite(p.roms.program.data(), 1, p.roms.program.size(), data);
            fclose(data);
        }
        // (and the extra set's, if the game reads one: FILE.extra, FILE.extra.data)
        if (!p.extraRoms.opcodes.empty()) {
            if (FILE *extra = fopen((p.opt.dumpProgram + ".extra").c_str(), "wb")) {
                fwrite(p.extraRoms.opcodes.data(), 1, p.extraRoms.opcodes.size(), extra);
                fclose(extra);
            }
            if (FILE *extra = fopen((p.opt.dumpProgram + ".extra.data").c_str(), "wb")) {
                fwrite(p.extraRoms.program.data(), 1, p.extraRoms.program.size(), extra);
                fclose(extra);
            }
        }
        return 0;
    }
    if (p.opt.online && !p.StartOnline(error)) {
        SayFailed(p.opt, error);
        return 1;
    }
    if (p.opt.zoom > 0) {
        p.zoom.Set(p.opt.zoom, std::clamp(p.opt.zoomPlayer, 0, +port::Zoom::kDistance));
    }
    int result = 0;
    const auto begin = std::chrono::steady_clock::now();
    if (p.opt.headless) {
        p.machine->Reset();
        std::vector<int16_t> sound;
        std::vector<float> music, musicMade;
        int musicRate = 0;
        // A picture as the window draws it (--present-test, --present-every): through the GPU path, read back, written
        // to `path`; in a window --present-size big, or one the picture's shape at 3 times its lines
        auto present = [&](const std::string &path, const std::vector<uint32_t> &board, const port::Zoomed *zoomed) {
            std::vector<uint32_t> drawn;
            std::string error;
            // (a vertical game's picture turned upright, as the window shows it: port::Turned)
            std::vector<uint32_t> upright;
            const bool turned = port::Turned();
            if (turned) {
                port::TurnPicture(board.data(), p.ShownWidth(), upright);
                zoomed = nullptr;
            }
            const std::vector<uint32_t> &shown = turned ? upright : board;
            int across = turned ? +Video::kHeight : p.ShownWidth();
            int lines = turned ? p.ShownWidth() : +Video::kHeight;
            // (a framed picture: its own size, in the shape of its columns)
            int shapeColumns = across, shapeLines = lines;
            if (zoomed && zoomed->columns) {
                across = zoomed->width;
                lines = zoomed->height;
                shapeColumns = zoomed->columns;
                shapeLines = Video::kHeight;
                zoomed = nullptr;
            }
            const int outHeight = p.opt.presentHeight > 0 ? p.opt.presentHeight : (turned ? 896 : 672);
            const int outWidth = p.opt.presentWidth > 0 ? p.opt.presentWidth
                                                        : static_cast<int>(std::lround(outHeight * port::PictureShape(shapeColumns, shapeLines, port::DisplayShape(), 4.0f / 3.0f)));
            const SDL_FRect where = port::FitPicture(outWidth, outHeight, shapeColumns, shapeLines, port::DisplayShape(), port::DisplayScaling());
            if (SDL_Init(SDL_INIT_VIDEO) &&
                port::Presenter::Render(shown.data(), across, lines, outWidth, outHeight, where, port::DisplayScaling(), drawn, error, zoomed)) {
                WritePng(path.c_str(), drawn.data(), outWidth, outHeight);
                return true;
            }
            fprintf(stderr, "--present-test: %s\n", error.empty() ? SDL_GetError() : error.c_str());
            return false;
        };
        // (online: at the board's pace, as a window would be, unless --unthrottled)
        auto paced = std::chrono::steady_clock::now();
        while (!p.quit && (p.opt.frames == 0 || p.frame < p.opt.frames)) {
            const bool ran = p.Tick();
            if (p.net && !p.opt.unthrottled) {
                paced += std::chrono::nanoseconds(static_cast<int64_t>(1e9 / Machine::kFramesPerSecond));
                std::this_thread::sleep_until(paced);
            }
            if (!ran) {
                continue;
            }
            if (p.opt.presentEvery) {
                // (the window's picture made every frame, as the window would, so that the zoom eases as it does there)
                std::vector<uint32_t> shown;
                port::Zoomed zoomed;
                const bool isZoomed = p.Windowed(shown, zoomed);
                if (p.frame % p.opt.presentEvery == 0) {
                    char path[512];
                    snprintf(path, sizeof(path), "%s%06llu.png", p.opt.presentPrefix.c_str(), static_cast<unsigned long long>(p.frame));
                    present(path, shown, isZoomed || zoomed.columns ? &zoomed : nullptr);
                }
            }
            if (!p.opt.audioDump.empty()) {
                sound.insert(sound.end(), p.machine->audio.begin(), p.machine->audio.end());
            }
            if (!p.opt.soundtrackDump.empty() && p.soundtrackOn) {
                // (silence where nothing plays, so that the file's time is the game's; at the first song's rate)
                p.soundtrack.Make(p.machine->soundtrack.state, !FastForward(), musicMade);
                musicRate = musicRate ? musicRate : (musicMade.empty() ? 0 : p.soundtrack.Rate());
                const size_t due = musicRate ? static_cast<size_t>(p.frame * (musicRate / Machine::kFramesPerSecond)) * 2 : 0;
                if (music.size() + musicMade.size() < due) {
                    music.resize(due - musicMade.size());
                }
                music.insert(music.end(), musicMade.begin(), musicMade.end());
            }
            p.machine->audio.clear();
        }
        if (!p.opt.presentTest.empty()) {
            // (the picture the run ended on, through the GPU path and read back: what a window would show)
            std::vector<uint32_t> shown;
            port::Zoomed zoomed;
            const bool isZoomed = p.Windowed(shown, zoomed);
            if (!present(p.opt.presentTest, shown, isZoomed || zoomed.columns ? &zoomed : nullptr)) {
                result = 1;
            }
        }
        if (!p.opt.soundtrackDump.empty() && musicRate) {
            if (FILE *f = fopen(p.opt.soundtrackDump.c_str(), "wb")) {
                const uint32_t bytes = static_cast<uint32_t>(music.size() * 4), rate = static_cast<uint32_t>(musicRate);
                const uint32_t header[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16,      0x00020003,
                                             rate,       rate * 8,   0x00200008, 0x61746164, bytes};
                fwrite(header, 4, 11, f);
                fwrite(music.data(), 4, music.size(), f);
                fclose(f);
            }
        }
        if (!p.opt.audioDump.empty()) {
            if (FILE *f = fopen(p.opt.audioDump.c_str(), "wb")) {
                const uint32_t bytes = static_cast<uint32_t>(sound.size() * 2), rate = p.machine->AudioRate();
                const uint32_t header[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16,      0x00020001,
                                             rate,       rate * 4,   0x00100004, 0x61746164, bytes};
                fwrite(header, 4, 11, f);
                fwrite(sound.data(), 2, sound.size(), f);
                fclose(f);
            }
        }
    } else {
        result = port::RunWindowed(p);
    }
    if (p.opt.stats) {
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        fprintf(stderr, "%llu frames in %.2f s: %.0f a second (cpu: %s)\n", static_cast<unsigned long long>(p.frame), seconds,
                p.frame / seconds, p.opt.cpu.c_str());
        if (p.tick != p.frame) { // (slowed, sped up or stopped: the screen's pictures, which were not the game's frames)
            fprintf(stderr, "in %llu ticks of the screen\n", static_cast<unsigned long long>(p.tick));
        }
        if (p.opt.cpu == "native") {
            fprintf(stderr, "sound driver: %llu instructions had no translation\n",
                    static_cast<unsigned long long>(p.machine->soundCpu.interpreted));
            // (about 12 cycles to an instruction)
            fprintf(stderr, "%llu instructions had no translation and ran in the interpreter (about %.3f%% of the run)\n",
                    static_cast<unsigned long long>(p.machine->cpu.interpreted),
                    100.0 * p.machine->cpu.interpreted * 12.0 / std::max<uint64_t>(1, p.machine->cpu.cycles));
            if (p.machine->cpu.interpretedRam) {
                fprintf(stderr, "%llu of them the game's own code in RAM (no translation can have it): %llu of the ROM's\n",
                        static_cast<unsigned long long>(p.machine->cpu.interpretedRam),
                        static_cast<unsigned long long>(p.machine->cpu.interpreted - p.machine->cpu.interpretedRam));
            }
        }
        if (p.machine->soundSide == Machine::SoundSide::Check) {
            fprintf(stderr, "%llu writes to the sound chip the same from the driver and the Z80\n",
                    static_cast<unsigned long long>(p.machine->soundWritesChecked));
            p.machine->ReportSoundTimes();
        }
#ifdef CPS2RECOMP_CHECK
        fprintf(stderr, "%llu translated blocks checked against the interpreter, and %llu of the sound driver's\n",
                static_cast<unsigned long long>(BlocksChecked()), static_cast<unsigned long long>(Z80BlocksChecked()));
#endif
    }
    p.Finish();
    if (p.net && !p.net->ended.empty()) {
        // (why the match ended, if it did before the player left it)
        if (p.net->failed) {
            SayFailed(p.opt, p.net->ended);
            return 5;
        }
        fprintf(stderr, "online: %s\n", p.net->ended.c_str());
        // (a finished set closes quietly: the launcher that started the game is still there, waiting for it)
        if (!p.opt.headless && !p.net->SetFinished()) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, GAME_NAME, p.net->ended.c_str(), nullptr);
        }
    }
    if (p.opt.checkRewrites && !ReportRewrites()) {
        return 4;
    }
    if (p.machine->nativeVideo.checking && !p.machine->nativeVideo.Report(stderr)) {
        return 6;
    }
#ifdef GAME_GUEST_TABLE
    {
        static const GuestGame kReported[] = GAME_GUEST_TABLE;
        bool same = true;
        for (const GuestGame &guest : kReported) {
            if (Machine *board = cps2recomp::Guest(guest.id); board && board->nativeVideo.checking) {
                same = board->nativeVideo.Report(stderr) && same;
            }
        }
        if (!same) {
            return 6;
        }
    }
#endif
    if (port::g_gpuPicture) {
        // (all reported, the game's and its guests', before any is said to have failed)
        bool same = port::g_gpuPicture->Report(stderr);
        for (const auto &g : p.guestPictures) {
            same = g.picture->Report(stderr) && same;
        }
        if (!same) {
            return 6;
        }
    }
    return ProgramEnded() >= 0 ? ProgramEnded() : result;
}
