// SPDX-License-Identifier: GPL-3.0-only
// Shared options dialog implementation (Win32 native, dynamic controls).
#ifdef _WIN32

#include "shared_options.h"
#include "../recomp-common/settings.h"
#include "../gen/game_info.h"

#include <commctrl.h>
#include <SDL3/SDL.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <map>
#include <set>

#pragma comment(lib, "comctl32.lib")

// Explicit ANSI message IDs (MinGW doesn't define *A aliases; -municode maps the names to W)
#define RG_CB_ADDSTRING 0x0143
#define RG_LB_ADDSTRING 0x0180
#define RG_LB_GETTEXT   0x0189


namespace port {

// The difficulty/play-time sliders and the optional-graphics checkboxes are features of the
// rungun (Run and Gun 1) romset only: they are registered in main.cpp under GAME_ROM_SET ==
// "rungun" and have no implementation behind them in any other game. Hiding them here keeps
// the dialog from offering controls that would do nothing.
static const bool kHasRungunFeatures = std::string(GAME_ROM_SET) == "rungun";

// Run and Gun 2's board settings: the DIP switches (game.cfg's gx4_dip_*) and the EEPROM GAME/COIN/SOUND
// OPTIONS (rng2_*, registered in main.cpp). Each feature's value is its index in the choices list (the launcher's
// convention): 0 is how the board is set (DIP) or the option's EEPROM value (rng2_*).
static const bool kHasRng2Features = std::string(GAME_ROM_SET) == "rungun2";

namespace {
const char *const kDipSoundChoices[] = {"Como placa (Est.)", "Estéreo", "Mono"};
const char *const kDipFlipChoices[] = {"Como placa (Nor.)", "Normal", "Volteada"};
const char *const kDipScreensChoices[] = {"Como placa (Dos)", "Una pantalla", "Dos pantallas"};
const char *const kRng2DifficultyChoices[] = {
    "1 EASIEST", "2 VERY EASY", "3 EASY", "4 MEDIUM", "5 MEDIUM HARD", "6 HARD", "7 VERY HARD", "8 HARDEST"};
const char *const kRng2LoopChoices[] = {"1 ROUND", "2 ROUNDS", "ENDLESS"};
const char *const kRng2PlayTimeChoices[] = {
    "Pos.1: 1m45s", "Pos.2: 2m", "Pos.3: 2m15s", "Pos.4: 2m30s", "Pos.5: 2m45s", "Pos.6: 3m",
    "Pos.7: 3m30s", "Pos.8: 4m", "Pos.9: 4m30s", "Pos.10: 5m", "Pos.11: 5m30s", "Pos.12: 6m",
    "Pos.13: 6m30s", "Pos.14: 7m", "Pos.15: 7m30s", "Pos.16: 8m"};
const char *const kRng2YesNoChoices[] = {"NO", "SÍ"};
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
const char *const kRng2FastBootChoices[] = {"Desactivado", "Activado"};
struct Rng2Row { const char *feature; const char *label; const char *const *choices; int count; bool advanced; };
const Rng2Row kRng2Rows[] = {
    {"gx4_dip_sound", "DIP1 Sonido", kDipSoundChoices, 3, false},
    {"gx4_dip_flip_left", "DIP2 Volteo izq.", kDipFlipChoices, 3, true},
    {"gx4_dip_flip_right", "DIP3 Volteo der.", kDipFlipChoices, 3, true},
    {"gx4_dip_screens", "DIP4 Pantallas", kDipScreensChoices, 3, false},
    {"rng2_difficulty", "Dificultad", kRng2DifficultyChoices, 8, false},
    {"rng2_loop", "Rondas (LOOP)", kRng2LoopChoices, 3, false},
    {"rng2_play_time_cpu", "Tiempo CPU", kRng2PlayTimeChoices, 16, false},
    {"rng2_play_time_vs", "Tiempo VS", kRng2PlayTimeChoices, 16, false},
    {"rng2_continue_final", "Continuar final", kRng2YesNoChoices, 2, false},
    {"rng2_free_continue", "Continuar gratis", kRng2FreeContinueChoices, 3, false},
    {"rng2_free_play", "Free Play", kRng2FreePlayChoices, 2, false},
    {"rng2_coin_mechanism", "Mecanismo", kRng2CoinMechanismChoices, 2, true},
    {"rng2_coin_slot1", "Monedas ranura 1", kRng2CoinChoices, 16, true},
    {"rng2_coin_slot2", "Monedas ranura 2", kRng2CoinChoices, 16, true},
    {"rng2_coin_slots_ind", "Monedas indep.", kRng2CoinChoices, 16, true},
    {"rng2_premium_start", "Premium Start", kRng2PremiumChoices, 5, true},
    {"rng2_continue_credits", "Créditos cont.", kRng2ContinueCreditsChoices, 5, true},
    {"rng2_sound_attract", "Sonido attract", kRng2AttractChoices, 3, false},
    {"rng2_sound_volume", "Volumen placa", kRng2VolumeChoices, 31, true},
    {"rng2_fast_boot", "Arranque rápido", kRng2FastBootChoices, 2, false},
};
constexpr int kRng2RowCount = static_cast<int>(sizeof(kRng2Rows) / sizeof(kRng2Rows[0]));
static bool g_rng2ShowAdvanced = false;
// Factory values for "Restaurar valores predeterminados": DIP switches as the board is set (0, except
// DIP4 screens = 1 single-screen default), factory EEPROM bytes (difficulty 3, play time CPU/VS 5,
// continue final 1, coins 7, board volume 18; the rest 0), plus fast boot enabled (1).
const int kRng2ResetValues[kRng2RowCount] = {0, 0, 0, 1, 3, 0, 5, 5, 1, 0, 0, 0, 7, 7, 7, 0, 0, 0, 18, 1};
} // namespace

static constexpr int kDefaultDifficulty = 3; // Factory EEPROM raw value 0x03; UI displays level 4.
static constexpr int kDefaultPlayTime = 7; // Factory EEPROM raw value 0x07; UI displays 8 minutes.
static constexpr int kDefaultVolume = 100;
static SharedOptionsContext *g_ctx = nullptr;
static HWND g_hwnd = nullptr;
static bool g_dialogOpen = false;
static HWND g_tab = nullptr;
static int g_currentTab = 0;
static std::vector<HWND> g_controls;
static std::map<std::string, std::string> g_pendingFeatures;
static std::map<int, std::string> g_pendingDevices;
static std::map<int, std::string> g_pendingDeviceDefaults;
struct BindingSnapshot { int player; bool gamepad; std::string action; std::string value; };
static std::vector<BindingSnapshot> g_pendingBindings;
static int g_originalVolume = 100;
static int g_originalDifficulty = 3;
static int g_originalPlayTime = 7;
static bool g_originalFullscreen = false;

// Input capture state: exactly one row may be armed at a time.
enum class CaptureKind { None, Keyboard, Gamepad, Any };
static CaptureKind g_captureKind = CaptureKind::None;
static int g_captureCtrlId = 0;
static int g_capturePlayer = 0;
static std::string g_captureGuid;
static SDL_JoystickID g_captureDeviceId = 0;
static std::string g_captureOriginal;
static uint64_t g_captureStarted = 0;
static bool g_captureWaitingForRelease = false;

// Live gamepad list, including persistent SDL handles so capture works in the launcher too.
struct GamepadDevice {
    SDL_JoystickID id = 0;
    std::string guid;
    std::string name;
    SDL_GamepadType type = SDL_GAMEPAD_TYPE_STANDARD;
    SDL_Gamepad *handle = nullptr;
    std::array<bool, 32> previousButtons{};
    bool previousLeftTrigger = false;
    bool previousRightTrigger = false;
};
static std::vector<GamepadDevice> g_gamepads;
struct DeviceChoice { std::string value; std::string label; SDL_GamepadType type; SDL_JoystickID id = 0; bool connected = false; };
static std::vector<DeviceChoice> g_deviceChoices;
static uint64_t g_lastDevicePoll = 0;

// States
static int g_selectedState = -1;

static int GetFeature(const std::string &name) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return 0;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string v = ini.get("features", name);
    if (v.empty()) return 0;
    return std::atoi(v.c_str());
}

static int GetFeatureOr(const std::string &name, int fallback) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return fallback;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string v = ini.get("features", name);
    return v.empty() ? fallback : std::atoi(v.c_str());
}

static int DefaultFeatureValue(const std::string &name) {
    if (name == "fullscreen") return g_originalFullscreen ? 1 : 0;
    if (name == "display_vsync") return 1;
    if (name == "window_size") return 1; // feature value for 3x
    if (name == "volume") return g_originalVolume;
    if (name == "rungun_difficulty") return g_originalDifficulty;
    if (name == "rungun_play_time") return g_originalPlayTime;
    return 0;
}

static void RememberFeature(const std::string &name, const recomp::Ini &ini) {
    if (!g_pendingFeatures.count(name)) g_pendingFeatures[name] = ini.get("features", name);
}

static int GetVolumePercent(int fallback) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return fallback;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string value = ini.get("features", "volume");
    if (value.empty()) return fallback;
    const int parsed = std::atoi(value.c_str());
    const std::string units = ini.get("features", "volume_units");
    return std::clamp(units == "percent" ? parsed : parsed * 10, 0, 100);
}

static void SetFeature(const std::string &name, int value) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    RememberFeature(name, ini);
    if (name == "volume") {
        RememberFeature("volume_units", ini);
        ini.set("features", "volume_units", "percent");
    }
    if (g_ctx->inGame && (name == "rungun_difficulty" || name == "rungun_play_time")) {
        RememberFeature("rungun_options_pending", ini);
        ini.set("features", "rungun_options_pending", "1");
    }
    ini.set("features", name, std::to_string(value));
    ini.save();
    if (name == "fullscreen") g_ctx->fullscreen = value != 0;
    if (g_ctx->onSettingChanged) {
        g_ctx->onSettingChanged(name, value);
    }
}

static void ShowTab(int tabIndex);
// Convert UTF-8 source strings to the Windows ANSI code page for Win32 controls.
static std::string A(const char *utf8) {
    if (!utf8) return "";
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (wlen <= 0) return utf8;
    std::vector<wchar_t> w(wlen);
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), wlen);
    int alen = WideCharToMultiByte(CP_ACP, 0, w.data(), -1, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return utf8;
    std::string out(alen - 1, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), -1, &out[0], alen - 1, nullptr, nullptr);
    return out;
}

static std::string LoadBinding(int player, bool gamepad, const char *action, const char *def) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return def;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    char section[32];
    snprintf(section, sizeof(section), "%s%d", gamepad ? "gamepad" : "keyboard", player + 1);
    std::string v = ini.get(section, action);
    if (v.empty()) return def;
    if (!gamepad) {
        if (v=="Up") return "Arriba"; if (v=="Down") return "Abajo";
        if (v=="Left") return "Izquierda"; if (v=="Right") return "Derecha";
        if (v=="Space") return "Espacio"; if (v=="Left Ctrl") return "Ctrl"; if (v=="Left Alt") return "Alt";
        if (v=="LeftCtrl") return "Ctrl"; if (v=="LeftAlt") return "Alt"; // (values written by older builds)
        if (v=="Return") return "Enter";
    }
    return v;
}

static std::string PlayerKey(int player) {
    return "player" + std::to_string(player + 1);
}

static std::string LoadDeviceChoice(int player) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return "keyboard";
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string value = ini.get("devices", PlayerKey(player));
    return value.empty() || value == "auto" ? "keyboard" : value;
}

static bool IsLiveGamepad(const std::string &guid) {
    return std::any_of(g_gamepads.begin(), g_gamepads.end(), [&](const GamepadDevice &pad) { return pad.guid == guid; });
}

static void EnsureDefaultDevices() {
    if (!g_ctx || g_ctx->settingsPath.empty()) return;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const bool initialize = ini.get("devices", "defaults_initialized") != "1";
    const int players = std::clamp(g_ctx->players, 1, 2);
    std::vector<std::string> choices(players);
    std::vector<bool> defaults(players, false);
    std::vector<std::string> oldChoices(players);
    std::vector<std::string> oldDefaults(players);
    bool changed = false;

    // Keep explicit, connected choices first. If an old settings file contains duplicates, retain
    // the first explicit owner and move the others to the reusable keyboard.
    std::set<std::string> claimedPads;
    for (int player = 0; player < players; ++player) {
        const std::string key = PlayerKey(player);
        oldChoices[player] = choices[player] = ini.get("devices", key);
        oldDefaults[player] = ini.get("devices", key + "_default");
        defaults[player] = oldDefaults[player] == "1" ||
            (initialize && (choices[player].empty() || choices[player] == "auto"));
        if (choices[player].empty() || choices[player] == "auto" ||
            (choices[player] != "keyboard" && !IsLiveGamepad(choices[player]))) {
            defaults[player] = true;
        }
        if (!defaults[player] && choices[player] != "keyboard" && !claimedPads.insert(choices[player]).second) {
            choices[player] = "keyboard";
            defaults[player] = true;
        }
    }

    // Default assignments are resolved after explicit ones so a default P1 cannot steal a pad
    // that the user deliberately assigned to another player. Only the keyboard may be shared.
    for (int player = 0; player < players; ++player) {
        if (!defaults[player]) continue;
        std::string wanted = "keyboard";
        if (player == 0) {
            for (const GamepadDevice &pad : g_gamepads) {
                if (!claimedPads.count(pad.guid)) {
                    wanted = pad.guid;
                    claimedPads.insert(wanted);
                    break;
                }
            }
        }
        choices[player] = wanted;
    }

    for (int player = 0; player < players; ++player) {
        const std::string key = PlayerKey(player);
        const std::string defaultKey = key + "_default";
        if (choices[player] != oldChoices[player]) {
            ini.set("devices", key, choices[player]);
            if (g_ctx->onDeviceChanged) g_ctx->onDeviceChanged(player, choices[player]);
            changed = true;
        }
        const std::string defaultValue = defaults[player] ? "1" : "0";
        if (defaultValue != oldDefaults[player]) {
            ini.set("devices", defaultKey, defaultValue);
            if (g_ctx->onDeviceDefaultChanged) g_ctx->onDeviceDefaultChanged(player, defaults[player]);
            changed = true;
        }
    }
    if (initialize || ini.get("devices", "defaults_initialized") != "1") {
        ini.set("devices", "defaults_initialized", "1");
        changed = true;
    }
    if (recomp::PruneExtraPlayers(ini, players, 4)) changed = true;
    if (changed) ini.save();
}

static void EnsureSafeGamePreferences() {
    if (!g_ctx || g_ctx->settingsPath.empty()) return;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string difficultyText = ini.get("features", "rungun_difficulty");
    const std::string playTimeText = ini.get("features", "rungun_play_time");
    const int difficulty = difficultyText.empty() ? kDefaultDifficulty : std::clamp(std::atoi(difficultyText.c_str()), 0, 7);
    const int playTime = playTimeText.empty() ? kDefaultPlayTime : std::clamp(std::atoi(playTimeText.c_str()), 0, 11);
    bool changed = false;
    if (difficultyText.empty() || difficulty != std::atoi(difficultyText.c_str())) {
        ini.set("features", "rungun_difficulty", std::to_string(difficulty));
        changed = true;
    }
    if (playTimeText.empty() || playTime != std::atoi(playTimeText.c_str())) {
        ini.set("features", "rungun_play_time", std::to_string(playTime));
        changed = true;
    }
    if (changed) ini.save();
}

static bool SaveDeviceChoice(int player, const std::string &requested, bool defaultAssignment = false) {
    if (!g_ctx || g_ctx->settingsPath.empty() || player < 0 || player >= 2) return false;
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    std::string value = requested;
    if (value.empty() || value == "auto") {
        defaultAssignment = true;
        value = player == 0 && !g_gamepads.empty() ? g_gamepads.front().guid : "keyboard";
    }
    if (value != "keyboard" && !IsLiveGamepad(value)) return false;

    struct DeviceChange { int player; std::string oldDevice; std::string oldDefault; std::string newDevice; bool newDefault; };
    std::vector<DeviceChange> changes;
    auto remember = [&](int p, const std::string &newDevice, bool newDefault) {
        const std::string key = PlayerKey(p);
        const std::string oldDevice = ini.get("devices", key);
        const std::string oldDefault = ini.get("devices", key + "_default");
        if (!defaultAssignment && !g_pendingDevices.count(p)) {
            g_pendingDevices[p] = oldDevice.empty() ? "keyboard" : oldDevice;
            g_pendingDeviceDefaults[p] = oldDefault;
        }
        changes.push_back({p, oldDevice.empty() ? "keyboard" : oldDevice, oldDefault, newDevice, newDefault});
        ini.set("devices", key, newDevice);
        ini.set("devices", key + "_default", newDefault ? "1" : "0");
    };

    // Transfer a pad atomically: any former owner becomes keyboard-only before the new owner is
    // committed. This rule is symmetric for P1↔P2 and also covers P3/P4 in the dual-screen build.
    if (value != "keyboard") {
        for (int other = 0; other < 2; ++other) {
            if (other != player && ini.get("devices", PlayerKey(other)) == value) {
                remember(other, "keyboard", true);
            }
        }
    }
    remember(player, value, defaultAssignment);
    ini.set("devices", "defaults_initialized", "1");
    if (!ini.save()) return false;

    for (const DeviceChange &change : changes) {
        if (g_ctx->onDeviceChanged && !g_ctx->onDeviceChanged(change.player, change.newDevice)) {
            for (const DeviceChange &rollback : changes) {
                if (g_ctx->onDeviceChanged) g_ctx->onDeviceChanged(rollback.player, rollback.oldDevice);
            }
            recomp::Ini restore(g_ctx->settingsPath);
            restore.load();
            for (const DeviceChange &rollback : changes) {
                const std::string key = PlayerKey(rollback.player);
                restore.set("devices", key, rollback.oldDevice);
                restore.set("devices", key + "_default", rollback.oldDefault);
            }
            restore.save();
            return false;
        }
        if (g_ctx->onDeviceDefaultChanged) g_ctx->onDeviceDefaultChanged(change.player, change.newDefault);
    }
    return true;
}

static std::string GamepadGuid(SDL_JoystickID id) {
    char text[64] = {};
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), text, sizeof(text));
    return text;
}

static bool RefreshGamepads() {
    SDL_PumpEvents();
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    std::vector<GamepadDevice> updated;
    std::vector<bool> kept(g_gamepads.size(), false);
    if (ids) {
        for (int i = 0; i < count; ++i) {
            const SDL_JoystickID id = ids[i];
            auto old = std::find_if(g_gamepads.begin(), g_gamepads.end(), [id](const GamepadDevice &d) { return d.id == id; });
            GamepadDevice device;
            if (old != g_gamepads.end()) {
                const size_t oldIndex = static_cast<size_t>(old - g_gamepads.begin());
                kept[oldIndex] = true;
                device = *old;
            } else {
                device.id = id;
                device.handle = SDL_OpenGamepad(id);
            }
            device.id = id;
            device.guid = GamepadGuid(id);
            const char *name = SDL_GetGamepadNameForID(id);
            device.name = name ? name : "Mando";
            device.type = SDL_GetGamepadTypeForID(id);
            updated.push_back(std::move(device));
        }
        SDL_free(ids);
    }
    bool changed = updated.size() != g_gamepads.size();
    for (size_t i = 0; !changed && i < updated.size(); ++i) {
        changed = updated[i].id != g_gamepads[i].id || updated[i].guid != g_gamepads[i].guid ||
                  updated[i].name != g_gamepads[i].name;
    }
    for (size_t i = 0; i < g_gamepads.size(); ++i) {
        if (!kept[i] && g_gamepads[i].handle) SDL_CloseGamepad(g_gamepads[i].handle);
    }
    g_gamepads = std::move(updated);
    return changed;
}

static std::string GamepadButtonLabel(SDL_GamepadButton button, SDL_GamepadType type) {
    if (type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE) {
        switch (button) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return "A";
        case SDL_GAMEPAD_BUTTON_EAST: return "B";
        case SDL_GAMEPAD_BUTTON_WEST: return "X";
        case SDL_GAMEPAD_BUTTON_NORTH: return "Y";
        default: break;
        }
    }
    if (type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5) {
        switch (button) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return "Equis";
        case SDL_GAMEPAD_BUTTON_EAST: return "Círculo";
        case SDL_GAMEPAD_BUTTON_WEST: return "Cuadrado";
        case SDL_GAMEPAD_BUTTON_NORTH: return "Triángulo";
        default: break;
        }
    }
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return "Sur";
    case SDL_GAMEPAD_BUTTON_EAST: return "Este";
    case SDL_GAMEPAD_BUTTON_WEST: return "Oeste";
    case SDL_GAMEPAD_BUTTON_NORTH: return "Norte";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "Arriba";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "Abajo";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "Izquierda";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "Derecha";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "L1";
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "R1";
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "L3";
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "R3";
    case SDL_GAMEPAD_BUTTON_START: return "Start";
    case SDL_GAMEPAD_BUTTON_BACK: return "Select";
    default: {
        const char *name = SDL_GetGamepadStringForButton(button);
        return name ? name : "Botón";
    }
    }
}

static std::string GamepadValueLabel(const std::string &value, SDL_GamepadType type) {
    const SDL_GamepadButton button = SDL_GetGamepadButtonFromString(value.c_str());
    if (button >= 0) return GamepadButtonLabel(button, type);
    const SDL_GamepadAxis axis = SDL_GetGamepadAxisFromString(value.c_str());
    if (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) return "Gatillo L2/LT";
    if (axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) return "Gatillo R2/RT";
    return value.empty() || value == "none" ? "Sin asignar" : value;
}

static std::string DeviceNameForPlayer(int player) {
    const std::string selected = LoadDeviceChoice(player);
    if (selected == "keyboard") return "keyboard";
    return IsLiveGamepad(selected) ? "gamepad" : "keyboard";
}

static std::string DefaultBinding(int player, int action, bool gamepad) {
    // Run and Gun 2 is a 2-player game: players 3 and 4 have no controls and no credit keys (7/8).
    static const char *keyboard[2][9] = {
        {"5", "1", "Arriba", "Abajo", "Izquierda", "Derecha", "Ctrl", "Alt", "Espacio"},
        {"6", "2", "R", "F", "D", "G", "A", "S", "Q"},
    };
    // The UI stores Xbox-style names but SDL maps them to the same standardized X/A/B buttons.
    static const char *pad[] = {"back", "start", "dpup", "dpdown", "dpleft", "dpright", "x", "a", "b"};
    if (gamepad) return pad[action];
    return player >= 0 && player < 2 ? keyboard[player][action] : "none";
}

static void SaveBinding(int controlId, bool gamepad, const char *value) {
    if (!g_ctx || g_ctx->settingsPath.empty()) return;
    const int action = (controlId - 410) / 4;
    const int player = (controlId - 410) % 4;
    if (action < 0 || action > 8 || player < 0 || player >= 2) return;
    static const char *names[] = {"coin", "start", "up", "down", "left", "right", "lp", "mp", "hp"};
    std::string sdlName = value ? value : "none";
    if (!gamepad) {
        // (SDL's own names for the keys: "Left Ctrl", "Left Alt", "Up", "Space"... A wrong name is ignored
        // when the bindings are read, which left the key on its default before.)
        if (sdlName == "Arriba") sdlName = "Up";
        else if (sdlName == "Abajo") sdlName = "Down";
        else if (sdlName == "Izquierda") sdlName = "Left";
        else if (sdlName == "Derecha") sdlName = "Right";
        else if (sdlName == "Espacio") sdlName = "Space";
        else if (sdlName == "Ctrl") sdlName = "Left Ctrl";
        else if (sdlName == "Alt") sdlName = "Left Alt";
        else if (sdlName == "Enter") sdlName = "Return";
        else if (sdlName == "LeftCtrl") sdlName = "Left Ctrl";
        else if (sdlName == "LeftAlt") sdlName = "Left Alt";
    }
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    const std::string section = (gamepad ? "gamepad" : "keyboard") + std::to_string(player + 1);
    const std::string oldValue = ini.get(section, names[action]);
    const auto alreadyRemembered = std::find_if(g_pendingBindings.begin(), g_pendingBindings.end(), [&](const BindingSnapshot &entry) {
        return entry.player == player && entry.gamepad == gamepad && entry.action == names[action];
    });
    if (alreadyRemembered == g_pendingBindings.end()) {
        g_pendingBindings.push_back({player, gamepad, names[action], oldValue.empty() ? DefaultBinding(player, action, gamepad) : oldValue});
    }
    ini.set(section, names[action], sdlName);
    ini.save();
    if (g_ctx->onBindingChanged) g_ctx->onBindingChanged(player, gamepad, names[action], sdlName);
}

static void ClearPendingChanges() {
    g_pendingFeatures.clear();
    g_pendingDevices.clear();
    g_pendingDeviceDefaults.clear();
    g_pendingBindings.clear();
}

static bool HasPendingGameOptions() {
    return g_ctx && g_ctx->inGame &&
        (g_pendingFeatures.count("rungun_difficulty") || g_pendingFeatures.count("rungun_play_time"));
}

static void ApplyPendingChanges() {
    ClearPendingChanges();
}

static bool ApplyPendingChangesAndAskRestart() {
    const bool gameOptions = HasPendingGameOptions();
    ApplyPendingChanges();
    if (!gameOptions || !g_ctx || !g_hwnd || !g_ctx->onAction) return false;
    if (MessageBoxA(g_hwnd, A("Se requiere reiniciar el juego para aplicar los ajustes. ¿Desea reiniciar ahora?").c_str(),
                    A("Reiniciar juego").c_str(), MB_YESNO | MB_ICONQUESTION) != IDYES) return false;
    recomp::Ini settings(g_ctx->settingsPath);
    settings.load();
    g_ctx->difficulty = std::clamp(std::atoi(settings.get("features", "rungun_difficulty").c_str()), 0, 7);
    g_ctx->playTime = std::clamp(std::atoi(settings.get("features", "rungun_play_time").c_str()), 0, 11);
    g_ctx->onAction("reset");
    return true;
}

static void CancelPendingChanges() {
    if (!g_ctx || g_ctx->settingsPath.empty() ||
        (g_pendingFeatures.empty() && g_pendingDevices.empty() && g_pendingBindings.empty())) {
        ClearPendingChanges();
        return;
    }
    recomp::Ini ini(g_ctx->settingsPath);
    ini.load();
    for (const auto &[name, value] : g_pendingFeatures) {
        ini.set("features", name, value);
        if (name == "fullscreen") g_ctx->fullscreen = value.empty() ? g_originalFullscreen : std::atoi(value.c_str()) != 0;
        if (name == "volume") {
            int oldVolume = value.empty() ? g_originalVolume : std::atoi(value.c_str());
            const auto units = g_pendingFeatures.find("volume_units");
            if (!value.empty() && (units == g_pendingFeatures.end() || units->second != "percent")) oldVolume *= 10;
            g_ctx->volume = std::clamp(oldVolume, 0, 100);
        }
        if (name == "rungun_difficulty") g_ctx->difficulty = value.empty() ? g_originalDifficulty : std::clamp(std::atoi(value.c_str()), 0, 7);
        if (name == "rungun_play_time") g_ctx->playTime = value.empty() ? g_originalPlayTime : std::clamp(std::atoi(value.c_str()), 0, 11);
        if (name != "volume_units" && name != "rungun_options_pending" && g_ctx->onSettingChanged) {
            const int fallback = DefaultFeatureValue(name);
            int rollbackValue = value.empty() ? fallback : std::atoi(value.c_str());
            if (name == "volume") rollbackValue = g_ctx->volume;
            if (name == "fullscreen") rollbackValue = g_ctx->fullscreen ? 1 : 0;
            g_ctx->onSettingChanged(name, rollbackValue);
        }
    }
    for (const auto &[player, value] : g_pendingDevices) {
        const std::string key = PlayerKey(player);
        ini.set("devices", key, value);
        const std::string defaultValue = g_pendingDeviceDefaults.count(player) ? g_pendingDeviceDefaults[player] : "0";
        ini.set("devices", key + "_default", defaultValue);
        if (g_ctx->onDeviceChanged) g_ctx->onDeviceChanged(player, value);
        if (g_ctx->onDeviceDefaultChanged) g_ctx->onDeviceDefaultChanged(player, defaultValue == "1");
    }
    for (const BindingSnapshot &entry : g_pendingBindings) {
        const std::string section = (entry.gamepad ? "gamepad" : "keyboard") + std::to_string(entry.player + 1);
        ini.set(section, entry.action, entry.value);
        if (g_ctx->onBindingChanged) g_ctx->onBindingChanged(entry.player, entry.gamepad, entry.action, entry.value);
    }
    ini.save();
    ClearPendingChanges();
}

static void CancelCapture(bool restoreText) {
    if (g_captureKind == CaptureKind::None) return;
    if (restoreText && g_hwnd) {
        HWND button = GetDlgItem(g_hwnd, g_captureCtrlId);
        if (button) SetWindowTextA(button, g_captureOriginal.c_str());
    }
    g_captureKind = CaptureKind::None;
    g_captureGuid.clear();
    g_captureDeviceId = 0;
    g_captureWaitingForRelease = false;
}

static void ClearControls() {
    for (HWND h : g_controls) DestroyWindow(h);
    g_controls.clear();
}

static HWND MakeLabel(HWND parent, const char *text, int x, int y, int w, int h) {
    std::string a = A(text);
    HWND ctrl = CreateWindowExA(0, "STATIC", a.c_str(), WS_CHILD | WS_VISIBLE, x, y, w, h, parent, nullptr, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static HWND MakeCombo(HWND parent, int id, int x, int y, int w, int h) {
    HWND ctrl = CreateWindowExA(0, "COMBOBOX", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static HWND MakeCheckbox(HWND parent, int id, const char *text, int x, int y, int w, int h) {
    std::string a = A(text);
    HWND ctrl = CreateWindowExA(0, "BUTTON", a.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static HWND MakeButton(HWND parent, int id, const char *text, int x, int y, int w, int h) {
    std::string a = A(text);
    HWND ctrl = CreateWindowExA(0, "BUTTON", a.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static HWND MakeListbox(HWND parent, int id, int x, int y, int w, int h) {
    HWND ctrl = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_NOTIFY | WS_VSCROLL,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static HWND MakeTrackbar(HWND parent, int id, int x, int y, int w, int h, int minValue, int maxValue, int value) {
    HWND ctrl = CreateWindowExA(0, TRACKBAR_CLASSA, "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_AUTOTICKS,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    if (ctrl) {
        SendMessageA(ctrl, TBM_SETRANGE, TRUE, MAKELONG(minValue, maxValue));
        SendMessageA(ctrl, TBM_SETPAGESIZE, 0, 1);
        SendMessageA(ctrl, TBM_SETPOS, TRUE, std::clamp(value, minValue, maxValue));
        g_controls.push_back(ctrl);
        InvalidateRect(ctrl, nullptr, TRUE);
        UpdateWindow(ctrl);
    }
    return ctrl;
}

static void MakeSliderTickLabels(HWND parent, HWND trackbar, int y, int count) {
    constexpr int labelWidth = 24;
    if (!parent || !trackbar || count <= 0) return;

    const int original = static_cast<int>(SendMessageA(trackbar, TBM_GETPOS, 0, 0));
    const int minValue = static_cast<int>(SendMessageA(trackbar, TBM_GETRANGEMIN, 0, 0));
    const int maxValue = static_cast<int>(SendMessageA(trackbar, TBM_GETRANGEMAX, 0, 0));
    RECT firstThumb{}, lastThumb{};
    SendMessageA(trackbar, TBM_SETPOS, TRUE, minValue);
    SendMessageA(trackbar, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&firstThumb));
    SendMessageA(trackbar, TBM_SETPOS, TRUE, maxValue);
    SendMessageA(trackbar, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&lastThumb));
    SendMessageA(trackbar, TBM_SETPOS, TRUE, original);

    POINT origin{0, 0};
    MapWindowPoints(trackbar, parent, &origin, 1);
    int firstCenter = origin.x + (firstThumb.left + firstThumb.right) / 2;
    int lastCenter = origin.x + (lastThumb.left + lastThumb.right) / 2;
    if (lastCenter <= firstCenter) {
        RECT trackRect{};
        GetWindowRect(trackbar, &trackRect);
        POINT topLeft{trackRect.left, trackRect.top};
        MapWindowPoints(nullptr, parent, &topLeft, 1);
        firstCenter = topLeft.x + 10;
        lastCenter = topLeft.x + std::max(10, static_cast<int>(trackRect.right - trackRect.left - 10));
    }

    for (int i = 0; i < count; ++i) {
        char text[8];
        snprintf(text, sizeof(text), "%d", i + 1);
        const int center = firstCenter + (count > 1 ? (lastCenter - firstCenter) * i / (count - 1) : 0);
        HWND label = CreateWindowExA(0, "STATIC", text, WS_CHILD | WS_VISIBLE | SS_CENTER,
                                     center - labelWidth / 2, y, labelWidth, 16, parent, nullptr, nullptr, nullptr);
        g_controls.push_back(label);
    }
}

static HWND MakeValueLabel(HWND parent, int id, const char *text, int x, int y, int w, int h) {
    std::string a = A(text);
    HWND ctrl = CreateWindowExA(0, "STATIC", a.c_str(), WS_CHILD | WS_VISIBLE | SS_CENTER,
        x, y, w, h, parent, (HMENU)(INT_PTR)id, nullptr, nullptr);
    g_controls.push_back(ctrl);
    return ctrl;
}

static void BuildDeviceChoices() {
    g_deviceChoices.clear();
    g_deviceChoices.push_back({"keyboard", "Teclado", SDL_GAMEPAD_TYPE_UNKNOWN, 0, false});
    for (size_t i = 0; i < g_gamepads.size(); ++i) {
        const GamepadDevice &device = g_gamepads[i];
        char label[180];
        snprintf(label, sizeof(label), "Mando %d: %s", static_cast<int>(i + 1), device.name.c_str());
        g_deviceChoices.push_back({device.guid, label, device.type, device.id, true});
    }
}

static int DeviceChoiceIndex(const std::string &value) {
    for (size_t i = 0; i < g_deviceChoices.size(); ++i) {
        if (g_deviceChoices[i].value == value) return static_cast<int>(i);
    }
    return 0;
}

static void PopulateDeviceCombo(HWND combo, int player) {
    SendMessage(combo, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_deviceChoices.size(); ++i) {
        const std::string label = A(g_deviceChoices[i].label.c_str());
        const LRESULT item = SendMessage(combo, RG_CB_ADDSTRING, 0, (LPARAM)label.c_str());
        SendMessage(combo, CB_SETITEMDATA, item, static_cast<LPARAM>(i));
    }
    SendMessage(combo, CB_SETCURSEL, DeviceChoiceIndex(LoadDeviceChoice(player)), 0);
}

static DeviceChoice SelectedDevice(int player) {
    const HWND combo = g_hwnd ? GetDlgItem(g_hwnd, 400 + player) : nullptr;
    const LRESULT selected = combo ? SendMessage(combo, CB_GETCURSEL, 0, 0) : CB_ERR;
    const LRESULT index = selected == CB_ERR ? DeviceChoiceIndex(LoadDeviceChoice(player))
                                              : SendMessage(combo, CB_GETITEMDATA, selected, 0);
    return index >= 0 && static_cast<size_t>(index) < g_deviceChoices.size()
               ? g_deviceChoices[static_cast<size_t>(index)]
               : g_deviceChoices.front();
}

static std::string BindingLabel(int player, int action, bool gamepad) {
    const char *names[] = {"coin", "start", "up", "down", "left", "right", "lp", "mp", "hp"};
    std::string value = LoadBinding(player, gamepad, names[action], DefaultBinding(player, action, gamepad).c_str());
    if (!gamepad) return value;
    const DeviceChoice device = SelectedDevice(player);
    return GamepadValueLabel(value, device.type);
}

static void UpdateBindingButton(int controlId) {
    if (!g_hwnd || controlId < 410 || controlId >= 500) return;
    const int action = (controlId - 410) / 4;
    const int player = (controlId - 410) % 4;
    if (action > 8 || !g_ctx || player >= 2 || player >= g_ctx->players) return;
    const std::string device = DeviceNameForPlayer(player);
    HWND button = GetDlgItem(g_hwnd, controlId);
    const std::string label = BindingLabel(player, action, device == "gamepad");
    if (button) SetWindowTextA(button, A(label.c_str()).c_str());
}

static void RefreshDeviceControls() {
    if (!g_hwnd || g_currentTab != 2 || !g_ctx) return;
    if (g_captureKind == CaptureKind::Gamepad) {
        const bool stillConnected = std::any_of(g_gamepads.begin(), g_gamepads.end(), [](const GamepadDevice &device) {
            return device.id == g_captureDeviceId;
        });
        if (!stillConnected) CancelCapture(true);
    }
    EnsureDefaultDevices();
    BuildDeviceChoices();
    for (int player = 0; player < std::min(g_ctx->players, 2); ++player) {
        HWND combo = GetDlgItem(g_hwnd, 400 + player);
        if (combo) PopulateDeviceCombo(combo, player);
    }
    for (int action = 0; action < 9; ++action) {
        for (int player = 0; player < std::min(g_ctx->players, 2); ++player) UpdateBindingButton(410 + action * 4 + player);
    }
}

static bool RefreshDevicesAndControls() {
    if (SDL_GetTicks() - g_lastDevicePoll < 300) return false;
    g_lastDevicePoll = SDL_GetTicks();
    const bool changed = RefreshGamepads();
    if (changed) RefreshDeviceControls();
    return changed;
}

static void ArmCapture(int controlId) {
    CancelCapture(true);
    g_captureCtrlId = controlId;
    g_capturePlayer = (controlId - 410) % 4;
    HWND button = GetDlgItem(g_hwnd, controlId);
    char text[128] = {};
    if (button) {
        GetWindowTextA(button, text, sizeof(text));
        g_captureOriginal = text;
    }
    const DeviceChoice device = SelectedDevice(g_capturePlayer);
    if (device.value == "keyboard") {
        g_captureKind = CaptureKind::Keyboard;
    } else {
        g_captureKind = CaptureKind::Gamepad;
        g_captureGuid = device.value;
        g_captureDeviceId = device.id;
        if (!device.connected) {
            MessageBoxA(g_hwnd, A("El mando seleccionado no está conectado.").c_str(), A("Controles").c_str(), MB_OK | MB_ICONINFORMATION);
            CancelCapture(true);
            return;
        }
    }
    g_captureStarted = SDL_GetTicks();
    g_captureWaitingForRelease = true;
    for (GamepadDevice &pad : g_gamepads) {
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
            pad.previousButtons[b] = pad.handle && SDL_GetGamepadButton(pad.handle, static_cast<SDL_GamepadButton>(b));
        }
        pad.previousLeftTrigger = pad.handle && SDL_GetGamepadAxis(pad.handle, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
        pad.previousRightTrigger = pad.handle && SDL_GetGamepadAxis(pad.handle, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
    }
    if (button) SetWindowTextA(button, A("Pulsa una entrada del dispositivo seleccionado...").c_str());
}

static void ShowTab(int tabIndex) {
    CancelCapture(true);
    ClearControls();
    if (!g_hwnd) return;

    int y = 40;
    const int labelW = 180, ctrlW = 220, x = 20;

    switch (tabIndex) {
    case 0: { // Gráficos
        MakeLabel(g_hwnd, "Pantalla completa:", x, y, labelW, 20);
        MakeCheckbox(g_hwnd, 200, "", x + labelW, y, 30, 20);
        if (g_ctx && g_ctx->fullscreen) CheckDlgButton(g_hwnd, 200, BST_CHECKED);
        y += 30;
        MakeLabel(g_hwnd, "VSync:", x, y, labelW, 20);
        MakeCheckbox(g_hwnd, 203, "", x + labelW, y, 30, 20);
        if (GetFeature("display_vsync")) CheckDlgButton(g_hwnd, 203, BST_CHECKED);
        y += 30;

        if (kHasRng2Features) {
        MakeLabel(g_hwnd, "Forma de imagen:", x, y, labelW, 20);
        HWND shapeCombo = MakeCombo(g_hwnd, 232, x + labelW, y, ctrlW, 100);
        const char *shapeChoices[] = {"4:3 (original)", "16:9 (panorámico)"};
        for (const char *sc : shapeChoices) { std::string as = A(sc); SendMessage(shapeCombo, RG_CB_ADDSTRING, 0, (LPARAM)as.c_str()); }
        SendMessage(shapeCombo, CB_SETCURSEL, GetFeature("rng2_wide169") ? 1 : 0, 0);
        y += 32;
        } else {
        MakeLabel(g_hwnd, "Forma de imagen:", x, y, labelW, 20);
        MakeButton(g_hwnd, 201, "<", x + labelW, y, 32, 24);
        char shapeText[48];
        snprintf(shapeText, sizeof(shapeText), "%s", GetFeature("display_shape") == 1 ? "16:9 Real" : "4:3");
        MakeValueLabel(g_hwnd, 210, shapeText, x + labelW + 38, y + 2, 145, 20);
        MakeButton(g_hwnd, 208, ">", x + labelW + 190, y, 32, 24);
        y += 32;
        }

        MakeLabel(g_hwnd, "Tamaño de ventana:", x, y, labelW, 20);
        HWND c = MakeCombo(g_hwnd, 202, x + labelW, y, ctrlW, 120);
        const char *sizes[] = {"2x", "3x", "4x", "5x", "6x"};
        for (const char *size : sizes) { std::string item = A(size); SendMessage(c, RG_CB_ADDSTRING, 0, (LPARAM)item.c_str()); }
        const int featureSize = GetFeature("window_size");
        const int sizeSelection[] = {1, 0, 2, 3, 4}; // UI order 2x,3x,4x,5x,6x; feature default is 3x.
        int sizeIndex = 1;
        for (int i = 0; i < 5; ++i) if (sizeSelection[i] == featureSize) sizeIndex = i;
        SendMessage(c, CB_SETCURSEL, sizeIndex, 0);
        EnableWindow(c, !(g_ctx && (g_ctx->fullscreen || g_ctx->windowMaximized)));
        y += 32;

        if (!kHasRng2Features) {
        MakeLabel(g_hwnd, "Imagen dibujada por:", x, y, labelW, 20);
        MakeButton(g_hwnd, 204, "<", x + labelW, y, 32, 24);
        MakeValueLabel(g_hwnd, 211, GetFeature("display_picture") == 0 ? "GPU" : "CPU",
                       x + labelW + 38, y + 2, 145, 20);
        MakeButton(g_hwnd, 209, ">", x + labelW + 190, y, 32, 24);
        y += 32;
        }

        MakeLabel(g_hwnd, "Filtro de imagen:", x, y, labelW, 20);
        c = MakeCombo(g_hwnd, 205, x + labelW, y, ctrlW, 300);
        const char *shaders[] = {"Desactivado", "CRT", "CRT Lottes", "CRT Royale", "CRT Guest", "CRT Light",
            "Scanlines: suaves", "Scanlines: fuertes", "Scanlines: OSSC", "Scanlines: oscuras", "xBRZ", "ScaleFX", "Personalizado"};
        const int shaderCount = kHasRng2Features ? 12 : 13;
        for (int i = 0; i < shaderCount; i++) { std::string ai = A(shaders[i]); SendMessage(c, RG_CB_ADDSTRING, 0, (LPARAM)ai.c_str()); }
        int shaderSel = GetFeature("display_shader");
        if (kHasRng2Features && shaderSel >= shaderCount) shaderSel = 0;
        SendMessage(c, CB_SETCURSEL, std::clamp(shaderSel, 0, shaderCount - 1), 0);
        y += 38;
        if (kHasRng2Features) {
            MakeLabel(g_hwnd, "Frecuencia de presentación:", x, y, labelW, 20);
            HWND fpsCombo = MakeCombo(g_hwnd, 230, x + labelW, y, ctrlW, 140);
            const char *fpsChoices[] = {"Nativa (59.2 Hz)", "60 FPS", "90 FPS", "120 FPS", "144 FPS"};
            for (const char *fc : fpsChoices) { std::string af = A(fc); SendMessage(fpsCombo, RG_CB_ADDSTRING, 0, (LPARAM)af.c_str()); }
            SendMessage(fpsCombo, CB_SETCURSEL, std::clamp(GetFeature("rng2_present_fps"), 0, 4), 0);
            y += 32;
            MakeLabel(g_hwnd, "RIFE continuo (1 pantalla):", x, y, labelW, 20);
            MakeCheckbox(g_hwnd, 231, "", x + labelW, y, 30, 20);
            if (GetFeature("rng2_rife_interp")) CheckDlgButton(g_hwnd, 231, BST_CHECKED);
            y += 30;
        }
        if (kHasRungunFeatures) {
        MakeLabel(g_hwnd, "Mejoras gráficas (opcionales):", x, y, 280, 20);
        y += 24;
        const struct { int id; const char *feat; const char *label; } fxBoxes[] = {
            {220, "rg_fx_shadows",     "Sombras mejoradas"},
            {221, "rg_fx_reflections", "Reflejos en parqué"},
            {222, "rg_fx_lighting",    "Iluminación pabellón"},
            {223, "rg_fx_bloom",       "Bloom selectivo"},
            {224, "rg_fx_particles",   "Partículas ambientales"},
            {225, "rg_fx_trails",      "Estelas de movimiento"},
            {226, "rg_present_smooth", "Suavizado presentación"},
            {227, "rg_gpu_interp",     "Interp. GPU RIFE (expr.)"},
            {228, "rg_rife_mid",       "RIFE continuo (expr.)"},
        };
        for (int i = 0; i < 9; ++i) {
            const int colX = (i % 2 == 0) ? x : x + 230;
            const int rowY = y + (i / 2) * 24;
            MakeLabel(g_hwnd, fxBoxes[i].label, colX + 22, rowY, 195, 20);
            MakeCheckbox(g_hwnd, fxBoxes[i].id, "", colX, rowY, 20, 20);
            if (GetFeature(fxBoxes[i].feat)) CheckDlgButton(g_hwnd, fxBoxes[i].id, BST_CHECKED);
        }
        }
        break;
    }
    case 1: { // Juego
        char value[64];
        if (kHasRungunFeatures) {
        const int difficulty = g_ctx && g_ctx->inGame ? std::clamp(g_ctx->difficulty, 0, 7)
                                                       : std::clamp(GetFeatureOr("rungun_difficulty", kDefaultDifficulty), 0, 7);
        const int playTime = g_ctx && g_ctx->inGame ? std::clamp(g_ctx->playTime, 0, 11)
                                                     : std::clamp(GetFeatureOr("rungun_play_time", kDefaultPlayTime), 0, 11);
        MakeLabel(g_hwnd, "Dificultad (1-8):", x, y, labelW, 20);
        snprintf(value, sizeof(value), difficulty == kDefaultDifficulty ? "%d (por defecto)" : "%d", difficulty + 1);
        MakeValueLabel(g_hwnd, 310, value, x + labelW, y, ctrlW, 20);
        MakeTrackbar(g_hwnd, 300, x, y + 22, 510, 36, 0, 7, difficulty);
        MakeSliderTickLabels(g_hwnd, GetDlgItem(g_hwnd, 300), y + 57, 8);
        y += 88;

        MakeLabel(g_hwnd, "Tiempo de partida (min):", x, y, labelW, 20);
        snprintf(value, sizeof(value), playTime == kDefaultPlayTime ? "%d min (por defecto)" : "%d min", playTime + 1);
        MakeValueLabel(g_hwnd, 311, value, x + labelW, y, ctrlW, 20);
        MakeTrackbar(g_hwnd, 301, x, y + 22, 510, 36, 0, 11, playTime);
        MakeSliderTickLabels(g_hwnd, GetDlgItem(g_hwnd, 301), y + 57, 12);
        y += 88;
        }

        if (kHasRng2Features) {
            // Simple view: 10 essential DIP/EEPROM options in two columns of 5 rows;
            // Advanced view: all 19 options (adding flip, coin-slot, and board volume).
            const int rowH = g_rng2ShowAdvanced ? 21 : 26;
            const int colLabelX[2] = {14, 324};
            const int colComboX[2] = {148, 458};
            const int colLabelW[2] = {132, 130};
            const int colComboW[2] = {158, 166};
            int visibleCount = 0;
            for (int i = 0; i < kRng2RowCount; ++i) {
                if (!g_rng2ShowAdvanced && kRng2Rows[i].advanced) continue;
                ++visibleCount;
            }
            const int rowsPerCol = (visibleCount + 1) / 2;
            const int gridTop = y;
            int visIdx = 0;
            for (int i = 0; i < kRng2RowCount; ++i) {
                if (!g_rng2ShowAdvanced && kRng2Rows[i].advanced) continue;
                const int col = visIdx < rowsPerCol ? 0 : 1;
                const int row = visIdx < rowsPerCol ? visIdx : visIdx - rowsPerCol;
                const int rowY = gridTop + row * rowH;
                MakeLabel(g_hwnd, kRng2Rows[i].label, colLabelX[col], rowY, colLabelW[col], 18);
                HWND combo = MakeCombo(g_hwnd, 320 + i, colComboX[col], rowY - 2, colComboW[col], 220);
                for (int c = 0; c < kRng2Rows[i].count; ++c) {
                    const std::string item = A(kRng2Rows[i].choices[c]);
                    SendMessage(combo, RG_CB_ADDSTRING, 0, (LPARAM)item.c_str());
                }
                SendMessage(combo, CB_SETCURSEL,
                            std::clamp(GetFeature(kRng2Rows[i].feature), 0, kRng2Rows[i].count - 1), 0);
                ++visIdx;
            }
            y = gridTop + rowsPerCol * rowH + 8;
        }
        const int volume = g_ctx && g_ctx->inGame ? std::clamp(g_ctx->volume, 0, 100)
                                                  : GetVolumePercent(kDefaultVolume);
        MakeLabel(g_hwnd, "Volumen:", x, y, labelW, 20);
        snprintf(value, sizeof(value), volume == kDefaultVolume ? "%d%% (por defecto)" : "%d%%", volume);
        MakeValueLabel(g_hwnd, 312, value, x + labelW, y, ctrlW, 20);
        MakeTrackbar(g_hwnd, 302, x, y + 22, 510, 36, 0, 100, volume);
        y += 76;
        MakeButton(g_hwnd, 313, "Restaurar valores predeterminados", x, y, 250, 28);
        if (kHasRng2Features) {
            MakeCheckbox(g_hwnd, 340, "Ajustes avanzados (monedero / volteo)", x + 270, y + 4, 280, 20);
            if (g_rng2ShowAdvanced) CheckDlgButton(g_hwnd, 340, BST_CHECKED);
        }
        break;
    }
    case 2: { // Controles
        RefreshGamepads();
        EnsureDefaultDevices();
        BuildDeviceChoices();
        const int numPlayers = g_ctx ? std::clamp(g_ctx->players, 1, 2) : 2;
        const int firstPlayer = 0;
        const int visiblePlayers = numPlayers;
        const int colW = 180;
        const int startX = x;
        MakeLabel(g_hwnd, "Acción", x, y, 120, 20);
        for (int slot = 0; slot < visiblePlayers; ++slot) {
            const int player = firstPlayer + slot;
            char buf[32]; snprintf(buf, sizeof(buf), "Jugador %d", player + 1);
            MakeLabel(g_hwnd, buf, startX + 130 + slot * (colW + 10), y, colW, 20);
        }
        y += 25;
        MakeLabel(g_hwnd, "Dispositivo:", x, y, 120, 20);
        for (int slot = 0; slot < visiblePlayers; ++slot) {
            const int player = firstPlayer + slot;
            HWND combo = MakeCombo(g_hwnd, 400 + player, startX + 130 + slot * (colW + 10), y, colW, 140);
            PopulateDeviceCombo(combo, player);
        }
        y += 30;
        const char *actions[] = {"Crédito", "Start", "Arriba", "Abajo", "Izquierda", "Derecha", "Acción 1 (saltar)", "Acción 2 (pasar)", "Acción 3 (cambiar)"};
        for (int action = 0; action < 9; ++action) {
            MakeLabel(g_hwnd, actions[action], x, y, 120, 20);
            for (int slot = 0; slot < visiblePlayers; ++slot) {
                const int player = firstPlayer + slot;
                const int id = 410 + action * 4 + player;
                const std::string text = BindingLabel(player, action, DeviceNameForPlayer(player) == "gamepad");
                MakeButton(g_hwnd, id, text.c_str(), startX + 130 + slot * (colW + 10), y, colW, 20);
            }
            y += 24;
        }
        y += 8;
        MakeButton(g_hwnd, 490, "Restaurar controles predeterminados", x, y, 250, 28);
        break;
    }
    case 3: { // Estados
        if (g_ctx && g_ctx->inGame) {
            MakeLabel(g_hwnd, "Estados guardados:", x, y, labelW, 20);
            y += 25;
            HWND lb = MakeListbox(g_hwnd, 500, x, y, 420, 160);
            for (const auto &name : g_ctx->savestateNames) {
                const std::string label = A(name.c_str());
                SendMessage(lb, RG_LB_ADDSTRING, 0, (LPARAM)label.c_str());
            }
            if (g_ctx->selectedSavestate >= 0 && g_ctx->selectedSavestate < static_cast<int>(g_ctx->savestateNames.size())) {
                g_selectedState = g_ctx->selectedSavestate;
                SendMessage(lb, LB_SETCURSEL, g_selectedState, 0);
            } else {
                g_selectedState = -1;
            }
            y += 170;
            MakeButton(g_hwnd, 501, "Guardar estado", x, y, 140, 28);
            MakeButton(g_hwnd, 502, "Cargar estado", x + 150, y, 140, 28);
            MakeLabel(g_hwnd, "La previsualización en miniatura queda pendiente.", x, y + 38, 420, 20);
        } else {
            MakeLabel(g_hwnd, "Los estados solo están disponibles durante una partida.", x, y, 420, 20);
        }
        break;
    }
    }
    if (g_hwnd) RedrawWindow(g_hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
}

static void FocusFirstControl(int tabIndex) {
    if (!g_hwnd) return;
    int id = tabIndex == 0 ? 200 : tabIndex == 1 ? (kHasRng2Features ? 320 : 300) : tabIndex == 2 ? 400 : 500;
    if (HWND control = GetDlgItem(g_hwnd, id)) SetFocus(control);
}

static void ReloadStatesList(HWND hwnd) {
    HWND list = GetDlgItem(hwnd, 500);
    if (!list || !g_ctx) return;
    SendMessage(list, LB_RESETCONTENT, 0, 0);
    for (const std::string &name : g_ctx->savestateNames) {
        const std::string label = A(name.c_str());
        SendMessage(list, RG_LB_ADDSTRING, 0, (LPARAM)label.c_str());
    }
    if (g_ctx->selectedSavestate >= 0 && g_ctx->selectedSavestate < static_cast<int>(g_ctx->savestateNames.size())) {
        g_selectedState = g_ctx->selectedSavestate;
        SendMessage(list, LB_SETCURSEL, g_selectedState, 0);
    } else {
        g_selectedState = -1;
    }
}

static void UpdateSliderLabel(int id, int value) {
    char text[64];
    if (id == 300) snprintf(text, sizeof(text), value == kDefaultDifficulty ? "%d (por defecto)" : "%d", value + 1);
    else if (id == 301) snprintf(text, sizeof(text), value == kDefaultPlayTime ? "%d min (por defecto)" : "%d min", value + 1);
    else snprintf(text, sizeof(text), value == kDefaultVolume ? "%d%% (por defecto)" : "%d%%", value);
    HWND label = GetDlgItem(g_hwnd, id + 10);
    if (label) SetWindowTextA(label, text);
}

static int FeatureSizeFromSelection(int selection) {
    static const int values[] = {1, 0, 2, 3, 4};
    return values[std::clamp(selection, 0, 4)];
}

static void ApplyGameSlider(int id, int value) {
    if (!g_ctx) return;
    if (id == 300 || id == 301) {
        value = std::clamp(value, 0, id == 300 ? 7 : 11);
        if (id == 300) g_ctx->difficulty = value;
        else g_ctx->playTime = value;
        SetFeature(id == 300 ? "rungun_difficulty" : "rungun_play_time", value);
    } else {
        value = std::clamp(value, 0, 100);
        g_ctx->volume = value;
        SetFeature("volume", value);
    }
    if (HWND slider = GetDlgItem(g_hwnd, id)) SendMessageA(slider, TBM_SETPOS, TRUE, value);
    UpdateSliderLabel(id, value);
}

static void SetShape() {
    const int value = GetFeature("display_shape") == 0 ? 1 : 0;
    SetFeature("display_shape", value);
    if (HWND label = GetDlgItem(g_hwnd, 210)) SetWindowTextA(label, value ? "16:9 Real" : "4:3");
}

static void SetPictureRenderer() {
    const int value = GetFeature("display_picture") == 0 ? 1 : 0;
    SetFeature("display_picture", value);
    if (HWND label = GetDlgItem(g_hwnd, 211)) SetWindowTextA(label, value ? "CPU" : "GPU");
}

static void BeginStateLoad(HWND hwnd) {
    if (HWND list = GetDlgItem(hwnd, 500)) {
        const int selected = static_cast<int>(SendMessage(list, LB_GETCURSEL, 0, 0));
        if (selected != LB_ERR) g_selectedState = selected;
    }
    if (g_ctx) g_ctx->selectedSavestate = g_selectedState;
    if (!g_ctx || g_selectedState < 0 || g_selectedState >= static_cast<int>(g_ctx->savestateNames.size())) {
        MessageBoxA(hwnd, A("Selecciona un estado de la lista primero.").c_str(), A("Cargar estado").c_str(), MB_OK | MB_ICONINFORMATION);
        return;
    }
    const std::string name = g_ctx->savestateNames[g_selectedState];
    char message[512];
    const std::string display = A(name.c_str());
    snprintf(message, sizeof(message), "¿Cargar el estado '%s'?", display.c_str());
    if (MessageBoxA(hwnd, message, A("Confirmar carga").c_str(), MB_YESNO | MB_ICONQUESTION) == IDYES && g_ctx->onAction) {
        g_ctx->selectedSavestate = g_selectedState;
        g_ctx->onAction("load_state");
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        g_tab = CreateWindowExA(0, "SysTabControl32", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TCS_TABS,
                                10, 10, 630, 400, hwnd, (HMENU)100, nullptr, nullptr);
        TCITEMA tci = {};
        tci.mask = TCIF_TEXT;
        const char *tabs[] = {"Gráficos", "Juego", "Controles", "Estados"};
        const int numTabs = g_ctx && g_ctx->inGame ? 4 : 3;
        for (int i = 0; i < numTabs; ++i) {
            const std::string text = A(tabs[i]);
            tci.pszText = const_cast<char *>(text.c_str());
            SendMessageA(g_tab, TCM_INSERTITEMA, i, (LPARAM)&tci);
        }
        ShowTab(0);
        auto fixedButton = [&](int id, const char *text, int x, int y, int w, int h) {
            return CreateWindowExA(0, "BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                   x, y, w, h, hwnd, (HMENU)(INT_PTR)id, nullptr, nullptr);
        };
        HWND restart = fixedButton(303, "Reiniciar juego", 20, 430, 150, 28);
        if (restart) EnableWindow(restart, g_ctx && g_ctx->inGame);
        fixedButton(604, "Aceptar", 370, 430, 82, 28);
        fixedButton(605, "Cancelar", 458, 430, 82, 28);
        fixedButton(606, "Aplicar", 546, 430, 82, 28);
        FocusFirstControl(0);
        SetTimer(hwnd, 1, 350, nullptr);
        return 0;
    }
    case WM_TIMER:
        if (wParam == 1) {
            RefreshDevicesAndControls();
            if (g_captureKind != CaptureKind::None && SDL_GetTicks() - g_captureStarted > 15000) CancelCapture(true);
        }
        return 0;
    case WM_NOTIFY: {
        const LPNMHDR header = (LPNMHDR)lParam;
        if (header->idFrom == 100 && header->code == TCN_SELCHANGE) {
            g_currentTab = TabCtrl_GetCurSel(g_tab);
            ShowTab(g_currentTab);
            FocusFirstControl(g_currentTab);
        }
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam), code = HIWORD(wParam);
        if (id == 604 && code == BN_CLICKED) {
            ApplyPendingChangesAndAskRestart();
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == 605 && code == BN_CLICKED) {
            CancelPendingChanges();
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == 606 && code == BN_CLICKED) {
            if (ApplyPendingChangesAndAskRestart()) {
                ShowTab(g_currentTab);
                FocusFirstControl(g_currentTab);
            }
            return 0;
        }
        if (id == 200 && code == BN_CLICKED) {
            if (g_ctx) g_ctx->fullscreen = IsDlgButtonChecked(hwnd, id) == BST_CHECKED;
            SetFeature("fullscreen", g_ctx && g_ctx->fullscreen ? 1 : 0);
            if (HWND size = GetDlgItem(hwnd, 202)) EnableWindow(size, !(g_ctx && (g_ctx->fullscreen || g_ctx->windowMaximized)));
            return 0;
        }
        if ((id == 201 || id == 208) && code == BN_CLICKED) { SetShape(); return 0; }
        if ((id == 204 || id == 209) && code == BN_CLICKED) { SetPictureRenderer(); return 0; }
        if (id == 202 && code == CBN_SELCHANGE) {
            if (!(g_ctx && (g_ctx->fullscreen || g_ctx->windowMaximized))) {
                const int selection = static_cast<int>(SendMessage(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0));
                SetFeature("window_size", FeatureSizeFromSelection(selection));
            }
            return 0;
        }
        if (id == 203 && code == BN_CLICKED) {
            SetFeature("display_vsync", IsDlgButtonChecked(hwnd, id) == BST_CHECKED ? 1 : 0);
            return 0;
        }
        if (id == 205 && code == CBN_SELCHANGE) {
            const int selection = static_cast<int>(SendMessage(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0));
            SetFeature("display_shader", selection);
            return 0;
        }
        if (kHasRng2Features && id == 232 && code == CBN_SELCHANGE) {
            const int selection = static_cast<int>(SendMessage(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0));
            SetFeature("rng2_wide169", selection == 1 ? 1 : 0);
            return 0;
        }
        if (kHasRng2Features && id == 230 && code == CBN_SELCHANGE) {
            const int selection = static_cast<int>(SendMessage(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0));
            SetFeature("rng2_present_fps", std::clamp(selection, 0, 4));
            return 0;
        }
        if (kHasRng2Features && id == 231 && code == BN_CLICKED) {
            SetFeature("rng2_rife_interp", IsDlgButtonChecked(hwnd, id) == BST_CHECKED ? 1 : 0);
            return 0;
        }
        if (kHasRungunFeatures && id >= 220 && id <= 228 && code == BN_CLICKED) {
            const char *fxNames[] = {"rg_fx_shadows", "rg_fx_reflections", "rg_fx_lighting",
                                     "rg_fx_bloom", "rg_fx_particles", "rg_fx_trails", "rg_present_smooth",
                                     "rg_gpu_interp", "rg_rife_mid"};
            SetFeature(fxNames[id - 220], IsDlgButtonChecked(hwnd, id) == BST_CHECKED ? 1 : 0);
            return 0;
        }
        if (id >= 300 && id <= 302 && code == BN_CLICKED) {
            ApplyGameSlider(id, static_cast<int>(SendMessage(GetDlgItem(hwnd, id), TBM_GETPOS, 0, 0)));
            return 0;
        }
        if (id == 303 && code == BN_CLICKED) {
            ApplyPendingChanges();
            if (g_ctx && g_ctx->onAction) {
                g_ctx->onAction("reset");
                CloseSharedOptionsDialog();
            } else {
                MessageBoxA(hwnd, A("Reiniciar juego solo está disponible durante una partida.").c_str(), A("Juego").c_str(), MB_OK | MB_ICONINFORMATION);
            }
            return 0;
        }
        if (id == 313 && code == BN_CLICKED) {
            if (kHasRng2Features) {
                for (int i = 0; i < kRng2RowCount; ++i) SetFeature(kRng2Rows[i].feature, kRng2ResetValues[i]);
                SetFeature("rng2_wide169", 0);
                ApplyGameSlider(302, kDefaultVolume);
                ShowTab(1);
                FocusFirstControl(1);
                return 0;
            }
            ApplyGameSlider(300, kDefaultDifficulty);
            ApplyGameSlider(301, kDefaultPlayTime);
            ApplyGameSlider(302, kDefaultVolume);
            return 0;
        }
        if (kHasRng2Features && id == 340 && code == BN_CLICKED) {
            g_rng2ShowAdvanced = IsDlgButtonChecked(hwnd, 340) == BST_CHECKED;
            ShowTab(1);
            return 0;
        }
        if (kHasRng2Features && id >= 320 && id < 320 + kRng2RowCount && code == CBN_SELCHANGE) {
            const int row = id - 320;
            const int selection = static_cast<int>(SendMessage(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0));
            if (selection != CB_ERR) {
                SetFeature(kRng2Rows[row].feature, std::clamp(selection, 0, kRng2Rows[row].count - 1));
            }
            return 0;
        }
        if (id >= 400 && id < 402 && code == CBN_SELCHANGE) {
            const int player = id - 400;
            const DeviceChoice choice = SelectedDevice(player);
            if (!SaveDeviceChoice(player, choice.value)) {
                MessageBoxA(hwnd, A("Ese dispositivo ya está asignado a otro jugador o no se pudo guardar.").c_str(),
                            A("Controles").c_str(), MB_OK | MB_ICONWARNING);
            }
            ShowTab(2);
            return 0;
        }
        if (id >= 410 && id < 446 && code == BN_CLICKED) {
            ArmCapture(id);
            return 0;
        }
        if (id == 490 && code == BN_CLICKED) {
            if (g_ctx) {
                for (int player = 0; player < std::clamp(g_ctx->players, 1, 2); ++player) {
                    for (int action = 0; action < 9; ++action) {
                        SaveBinding(410 + action * 4 + player, false, DefaultBinding(player, action, false).c_str());
                        SaveBinding(410 + action * 4 + player, true, DefaultBinding(player, action, true).c_str());
                    }
                }
                ShowTab(2);
            }
            return 0;
        }
        if (id == 500) {
            if (code == LBN_SELCHANGE) {
                g_selectedState = static_cast<int>(SendMessage(GetDlgItem(hwnd, 500), LB_GETCURSEL, 0, 0));
                if (g_ctx) g_ctx->selectedSavestate = g_selectedState;
            } else if (code == LBN_DBLCLK) {
                BeginStateLoad(hwnd);
            }
            return 0;
        }
        if (id == 501 && code == BN_CLICKED) {
            if (g_ctx && g_ctx->onAction) {
                g_ctx->onAction("save_state");
                ReloadStatesList(hwnd);
            } else {
                MessageBoxA(hwnd, A("Guardar estados solo está disponible durante una partida.").c_str(), A("Estados").c_str(), MB_OK | MB_ICONINFORMATION);
            }
            return 0;
        }
        if (id == 502 && code == BN_CLICKED) { BeginStateLoad(hwnd); return 0; }
        if (id == IDCLOSE || id == 101) CloseSharedOptionsDialog();
        return 0;
    }
    case WM_HSCROLL: {
        HWND control = (HWND)lParam;
        const int id = control ? GetDlgCtrlID(control) : 0;
        if (id >= 300 && id <= 302) {
            int value = static_cast<int>(SendMessage(control, TBM_GETPOS, 0, 0));
            value = std::clamp(value, 0, id == 300 ? 7 : id == 301 ? 11 : 100);
            if (value != SendMessage(control, TBM_GETPOS, 0, 0)) SendMessageA(control, TBM_SETPOS, TRUE, value);
            UpdateSliderLabel(id, value);
            if (LOWORD(wParam) == TB_THUMBTRACK) {
                if (id == 302 && g_ctx) {
                    recomp::Ini ini(g_ctx->settingsPath);
                    ini.load();
                    RememberFeature("volume", ini);
                    RememberFeature("volume_units", ini);
                    g_ctx->volume = value;
                    if (g_ctx->onSettingChanged) g_ctx->onSettingChanged("volume", value);
                }
                return 0;
            }
            ApplyGameSlider(id, value);
            return 0;
        }
        break;
    }
    case WM_KEYDOWN:
        if (g_captureKind != CaptureKind::None && wParam == VK_ESCAPE) {
            CancelCapture(true);
            return 0;
        }
        if (wParam == VK_ESCAPE || wParam == VK_F1) {
            CloseSharedOptionsDialog();
            return 0;
        }
        break;
    case WM_CLOSE:
        CloseSharedOptionsDialog();
        return 0;
    case WM_DESTROY:
        CancelPendingChanges();
        KillTimer(hwnd, 1);
        CancelCapture(false);
        for (GamepadDevice &device : g_gamepads) if (device.handle) SDL_CloseGamepad(device.handle);
        g_gamepads.clear();
        g_deviceChoices.clear();
        g_hwnd = nullptr;
        g_tab = nullptr;
        g_dialogOpen = false;
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static bool CommitAutomaticCaptureDevice(const std::string &device) {
    if (g_captureKind != CaptureKind::Any) return true;
    if (!SaveDeviceChoice(g_capturePlayer, device)) return false;
    if (HWND combo = GetDlgItem(g_hwnd, 400 + g_capturePlayer)) PopulateDeviceCombo(combo, g_capturePlayer);
    return true;
}

bool HandleSharedOptionsGamepadButton(int64_t instanceId, int button, bool pressed) {
    if (!g_hwnd || (g_captureKind != CaptureKind::Gamepad && g_captureKind != CaptureKind::Any)) return false;
    auto pad = std::find_if(g_gamepads.begin(), g_gamepads.end(), [&](const GamepadDevice &device) {
        return device.id == static_cast<SDL_JoystickID>(instanceId);
    });
    if (pad == g_gamepads.end()) return true;
    const bool selected = g_captureKind == CaptureKind::Any || pad->id == g_captureDeviceId;
    if (!selected) return true;
    if (button < 0 || button >= SDL_GAMEPAD_BUTTON_COUNT) return true;
    pad->previousButtons[button] = pressed;
    if (!pressed) {
        if (g_captureWaitingForRelease) {
            bool held = false;
            for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; ++i) {
                held = held || (pad->handle && SDL_GetGamepadButton(pad->handle, static_cast<SDL_GamepadButton>(i)));
            }
            held = held || (pad->handle && SDL_GetGamepadAxis(pad->handle, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) ||
                           (pad->handle && SDL_GetGamepadAxis(pad->handle, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000);
            if (!held) g_captureWaitingForRelease = false;
        }
        return true;
    }
    if (g_captureWaitingForRelease) return true;
    const char *name = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(button));
    if (!name || !*name) return true;
    if (!CommitAutomaticCaptureDevice(pad->guid)) {
        MessageBoxA(g_hwnd, A("Ese mando ya está asignado a otro jugador.").c_str(), A("Controles").c_str(), MB_OK | MB_ICONWARNING);
        CancelCapture(true);
        return true;
    }
    SaveBinding(g_captureCtrlId, true, name);
    UpdateBindingButton(g_captureCtrlId);
    CancelCapture(false);
    return true;
}

void PollKeyboardForCapture() {
    if (g_captureKind != CaptureKind::Keyboard && g_captureKind != CaptureKind::Any) return;
    if (!g_hwnd) return;
    struct Key { int vk; const char *name; };
    static const Key keys[] = {
        {'0',"0"},{'1',"1"},{'2',"2"},{'3',"3"},{'4',"4"},{'5',"5"},{'6',"6"},{'7',"7"},{'8',"8"},{'9',"9"},
        {'A',"A"},{'B',"B"},{'C',"C"},{'D',"D"},{'E',"E"},{'F',"F"},{'G',"G"},{'H',"H"},{'I',"I"},{'J',"J"},{'K',"K"},{'L',"L"},{'M',"M"},
        {'N',"N"},{'O',"O"},{'P',"P"},{'Q',"Q"},{'R',"R"},{'S',"S"},{'T',"T"},{'U',"U"},{'V',"V"},{'W',"W"},{'X',"X"},{'Y',"Y"},{'Z',"Z"},
        {VK_UP,"Arriba"},{VK_DOWN,"Abajo"},{VK_LEFT,"Izquierda"},{VK_RIGHT,"Derecha"},{VK_SPACE,"Espacio"},
        {VK_RCONTROL,"Right Ctrl"},{VK_RSHIFT,"Right Shift"},{VK_LCONTROL,"Ctrl"},{VK_LMENU,"Alt"},
        {VK_RMENU,"Right Alt"},{VK_LSHIFT,"Left Shift"},{VK_RETURN,"Enter"},
        {VK_NUMPAD8,"Keypad 8"},{VK_NUMPAD2,"Keypad 2"},{VK_NUMPAD4,"Keypad 4"},{VK_NUMPAD6,"Keypad 6"},
        {VK_NUMPAD0,"Keypad 0"},{VK_DECIMAL,"Keypad ."}
    };
    // Una lectura por tecla y por vuelta: el bit 0 de GetAsyncKeyState ("pulsada desde la lectura
    // anterior") se consume en la primera lectura, asi que hay que usarlo en esa misma vuelta.
    // Una pulsacion rapida (down+up entre dos vueltas del bucle) se ve por ese bit 0.
    bool down[sizeof(keys) / sizeof(keys[0])];
    bool pressed[sizeof(keys) / sizeof(keys[0])];
    bool anyDown = false;
    const size_t keyCount = sizeof(keys) / sizeof(keys[0]);
    for (size_t i = 0; i < keyCount; ++i) {
        const SHORT state = GetAsyncKeyState(keys[i].vk);
        down[i] = (state & 0x8000) != 0;
        pressed[i] = (state & 0x8001) != 0;
        anyDown = anyDown || down[i];
    }
    if (g_captureWaitingForRelease) {
        if (anyDown) return;
        g_captureWaitingForRelease = false;
    }
    for (size_t i = 0; i < keyCount; ++i) {
        if (pressed[i]) {
            if (!CommitAutomaticCaptureDevice("keyboard")) {
                CancelCapture(true);
                return;
            }
            SaveBinding(g_captureCtrlId, false, keys[i].name);
            UpdateBindingButton(g_captureCtrlId);
            CancelCapture(false);
            return;
        }
    }
}

void PollGamepadForCapture() {
    if ((g_captureKind != CaptureKind::Gamepad && g_captureKind != CaptureKind::Any) || !g_hwnd) return;
    SDL_PumpEvents();
    SDL_Event events[64];
    const int eventCount = SDL_PeepEvents(events, 64, SDL_GETEVENT, SDL_EVENT_GAMEPAD_BUTTON_DOWN, SDL_EVENT_GAMEPAD_BUTTON_UP);
    for (int i = 0; i < eventCount && g_captureKind != CaptureKind::None; ++i) {
        HandleSharedOptionsGamepadButton(events[i].gbutton.which, events[i].gbutton.button,
                                         events[i].type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
    }
    if (g_captureKind == CaptureKind::None) return;
    bool selectedDown = false;
    for (GamepadDevice &pad : g_gamepads) {
        const bool selected = g_captureKind == CaptureKind::Any || pad.id == g_captureDeviceId;
        if (!pad.handle) continue;
        bool padDown = false;
        for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; ++button) {
            const bool down = SDL_GetGamepadButton(pad.handle, static_cast<SDL_GamepadButton>(button));
            padDown = padDown || down;
            if (selected && down && !pad.previousButtons[button] && !g_captureWaitingForRelease) {
                const char *name = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(button));
                if (name && *name) {
                    if (!CommitAutomaticCaptureDevice(pad.guid)) {
                        MessageBoxA(g_hwnd, A("Ese mando ya está asignado a otro jugador.").c_str(), A("Controles").c_str(), MB_OK | MB_ICONWARNING);
                        CancelCapture(true);
                        return;
                    }
                    SaveBinding(g_captureCtrlId, true, name);
                    UpdateBindingButton(g_captureCtrlId);
                    CancelCapture(false);
                    return;
                }
            }
            pad.previousButtons[button] = down;
        }
        const bool left = SDL_GetGamepadAxis(pad.handle, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
        const bool right = SDL_GetGamepadAxis(pad.handle, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
        padDown = padDown || left || right;
        if (selected && left && !pad.previousLeftTrigger && !g_captureWaitingForRelease) {
            if (!CommitAutomaticCaptureDevice(pad.guid)) {
                MessageBoxA(g_hwnd, A("Ese mando ya está asignado a otro jugador.").c_str(), A("Controles").c_str(), MB_OK | MB_ICONWARNING);
                CancelCapture(true);
                return;
            }
            SaveBinding(g_captureCtrlId, true, SDL_GetGamepadStringForAxis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
            UpdateBindingButton(g_captureCtrlId);
            CancelCapture(false);
            return;
        }
        if (selected && right && !pad.previousRightTrigger && !g_captureWaitingForRelease) {
            if (!CommitAutomaticCaptureDevice(pad.guid)) {
                MessageBoxA(g_hwnd, A("Ese mando ya está asignado a otro jugador.").c_str(), A("Controles").c_str(), MB_OK | MB_ICONWARNING);
                CancelCapture(true);
                return;
            }
            SaveBinding(g_captureCtrlId, true, SDL_GetGamepadStringForAxis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
            UpdateBindingButton(g_captureCtrlId);
            CancelCapture(false);
            return;
        }
        pad.previousLeftTrigger = left;
        pad.previousRightTrigger = right;
        if (selected) selectedDown = selectedDown || padDown;
    }
    if (g_captureWaitingForRelease && !selectedDown) g_captureWaitingForRelease = false;
}

void ShowSharedOptionsDialog(HWND hwndParent, SharedOptionsContext &ctx) {
    if (g_dialogOpen && g_hwnd) {
        SetForegroundWindow(g_hwnd);
        return;
    }
    g_ctx = &ctx;
    g_currentTab = 0;
    g_selectedState = ctx.selectedSavestate;
    ClearPendingChanges();
    INITCOMMONCONTROLSEX icce = {sizeof(icce), ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icce);

    SDL_Init(SDL_INIT_GAMEPAD);
    RefreshGamepads();
    EnsureDefaultDevices();
    EnsureSafeGamePreferences();
    BuildDeviceChoices();
    if (!ctx.inGame) {
        ctx.difficulty = GetFeatureOr("rungun_difficulty", kDefaultDifficulty);
        ctx.playTime = GetFeatureOr("rungun_play_time", kDefaultPlayTime);
        ctx.volume = GetVolumePercent(100);
    }
    g_originalFullscreen = ctx.fullscreen;
    g_originalDifficulty = std::clamp(ctx.difficulty, 0, 7);
    g_originalPlayTime = std::clamp(ctx.playTime, 0, 11);
    g_originalVolume = std::clamp(ctx.volume, 0, 100);

    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = "SharedOptionsDialog";
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    constexpr int dialogWidth = 670, dialogHeight = 540;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    HWND reference = hwndParent ? hwndParent : ctx.positionReference;
    RECT referenceRect{};
    if (reference && GetWindowRect(reference, &referenceRect)) {
        x = referenceRect.left + ((referenceRect.right - referenceRect.left) - dialogWidth) / 2;
        y = referenceRect.top + ((referenceRect.bottom - referenceRect.top) - dialogHeight) / 2;
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoA(MonitorFromRect(&referenceRect, MONITOR_DEFAULTTONEAREST), &monitor)) {
            const int workLeft = static_cast<int>(monitor.rcWork.left);
            const int workTop = static_cast<int>(monitor.rcWork.top);
            const int workRight = static_cast<int>(monitor.rcWork.right);
            const int workBottom = static_cast<int>(monitor.rcWork.bottom);
            x = std::clamp(x, workLeft, std::max(workLeft, workRight - dialogWidth));
            y = std::clamp(y, workTop, std::max(workTop, workBottom - dialogHeight));
        }
    }
    HWND hwnd = CreateWindowExA(
        WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        "SharedOptionsDialog", "Opciones - Run and Gun Recomp",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        x, y, dialogWidth, dialogHeight,
        hwndParent, nullptr, GetModuleHandle(nullptr), nullptr);

    if (!hwnd) return;

    g_dialogOpen = true;
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
}

bool ProcessSharedOptionsDialogMessage(MSG *message) {
    if (!g_dialogOpen || !g_hwnd || !message) return false;
    if (message->message == WM_KEYDOWN && message->wParam == VK_F1) {
        CloseSharedOptionsDialog();
        return true;
    }
    if (message->message == WM_KEYDOWN && message->wParam == VK_ESCAPE) {
        if (g_captureKind != CaptureKind::None) CancelCapture(true);
        else CloseSharedOptionsDialog();
        return true;
    }
    return IsDialogMessageA(g_hwnd, message) != FALSE;
}

static void ChangeTab(int delta) {
    if (!g_tab) return;
    const int count = static_cast<int>(SendMessage(g_tab, TCM_GETITEMCOUNT, 0, 0));
    if (count <= 0) return;
    const int current = TabCtrl_GetCurSel(g_tab);
    const int next = (current + delta + count) % count;
    TabCtrl_SetCurSel(g_tab, next);
    g_currentTab = next;
    ShowTab(next);
    FocusFirstControl(next);
}

static void NotifyComboChanged(HWND control) {
    if (!control) return;
    const int id = GetDlgCtrlID(control);
    SendMessageA(g_hwnd, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE), (LPARAM)control);
}

static void ChangeFocusedValue(int delta) {
    HWND control = GetFocus();
    if (!control) return;
    const int id = GetDlgCtrlID(control);
    char name[32] = {};
    GetClassNameA(control, name, sizeof(name));
    if (_stricmp(name, "ComboBox") == 0) {
        const int count = static_cast<int>(SendMessageA(control, CB_GETCOUNT, 0, 0));
        if (count <= 0) return;
        int sel = static_cast<int>(SendMessageA(control, CB_GETCURSEL, 0, 0));
        sel = (sel + delta + count) % count;
        SendMessageA(control, CB_SETCURSEL, sel, 0);
        NotifyComboChanged(control);
    } else if (_stricmp(name, TRACKBAR_CLASSA) == 0) {
        const int value = static_cast<int>(SendMessageA(control, TBM_GETPOS, 0, 0));
        const int minValue = static_cast<int>(SendMessageA(control, TBM_GETRANGEMIN, 0, 0));
        const int maxValue = static_cast<int>(SendMessageA(control, TBM_GETRANGEMAX, 0, 0));
        const int next = std::clamp(value + delta, minValue, maxValue);
        SendMessageA(control, TBM_SETPOS, TRUE, next);
        SendMessageA(g_hwnd, WM_HSCROLL, MAKEWPARAM(TB_ENDTRACK, 0), (LPARAM)control);
    } else if (id == 201 || id == 208 || id == 204 || id == 209) {
        SendMessageA(control, BM_CLICK, 0, 0);
    } else if (name[0] == 'B' && id == 200) {
        SendMessageA(control, BM_CLICK, 0, 0);
    } else if (_stricmp(name, "ListBox") == 0) {
        const int count = static_cast<int>(SendMessageA(control, LB_GETCOUNT, 0, 0));
        if (count > 0) {
            int sel = static_cast<int>(SendMessageA(control, LB_GETCURSEL, 0, 0));
            sel = std::clamp(sel == LB_ERR ? 0 : sel + delta, 0, count - 1);
            SendMessageA(control, LB_SETCURSEL, sel, 0);
            SendMessageA(g_hwnd, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(control), LBN_SELCHANGE), (LPARAM)control);
        }
    }
}

void HandleSharedOptionsInput(SharedOptionsInput input) {
    if (!g_dialogOpen || !g_hwnd) return;
    switch (input) {
    case SharedOptionsInput::PreviousTab: ChangeTab(-1); return;
    case SharedOptionsInput::NextTab: ChangeTab(+1); return;
    case SharedOptionsInput::Back: CloseSharedOptionsDialog(); return;
    case SharedOptionsInput::Up: {
        HWND next = GetNextDlgTabItem(g_hwnd, GetFocus(), TRUE);
        if (next) SetFocus(next);
        return;
    }
    case SharedOptionsInput::Down: {
        HWND next = GetNextDlgTabItem(g_hwnd, GetFocus(), FALSE);
        if (next) SetFocus(next);
        return;
    }
    case SharedOptionsInput::Left: ChangeFocusedValue(-1); return;
    case SharedOptionsInput::Right: ChangeFocusedValue(+1); return;
    case SharedOptionsInput::Confirm: {
        HWND control = GetFocus();
        if (!control) return;
        const int id = GetDlgCtrlID(control);
        char name[32] = {};
        GetClassNameA(control, name, sizeof(name));
        if (_stricmp(name, "ComboBox") == 0) ChangeFocusedValue(+1);
        else if (_stricmp(name, TRACKBAR_CLASSA) == 0) ChangeFocusedValue(+1);
        else if (_stricmp(name, "ListBox") == 0) BeginStateLoad(g_hwnd);
        else if (id == 100) ChangeTab(+1);
        else SendMessageA(control, BM_CLICK, 0, 0);
        return;
    }
    }
}

bool IsSharedOptionsCapturing() {
    return g_captureKind != CaptureKind::None;
}

bool IsSharedOptionsDialogOpen() {
    return g_dialogOpen;
}

void CloseSharedOptionsDialog() {
    if (g_hwnd) {
        CancelPendingChanges();
        DestroyWindow(g_hwnd);
    }
    g_dialogOpen = false;
}

void CommitAndCloseSharedOptionsDialog() {
    if (g_hwnd) {
        ApplyPendingChanges();
        DestroyWindow(g_hwnd);
    }
    g_dialogOpen = false;
}

} // namespace port

#endif // _WIN32
