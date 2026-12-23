// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// The window: SDL3 picture, sound and controls around Port::RunFrame().
#include "game_info.h"

#include "bindings.h"
#include "device_owner.h"
#include "port.h"
#include "shared_options.h"
#include "png_write.h"
#include "present.h"
#ifdef RG_RIFE_ENABLED
#include "rife_interp.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#endif
#include "touch.h"

#include "../runtime/game.h"
#include "../runtime/spare.h"
#include "../recomp-common/gamepads.h"
#include "../recomp-common/settings.h"
#include "../recomp-common/settings.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

using namespace cps2recomp;

namespace port {

#ifdef __APPLE__
void HandFrontToLauncher(); // (front_macos.mm)
#endif

namespace {

    // What each player's keys and gamepad buttons do: the player's choices (bindings.h; the launcher's
    // Controllers page), or the usual layout. A game started from the collection's launcher has the table every
    // game there shares; one with a launcher of its own, its own table.
    const BoundTable &Table() {
        static const BoundTable &table = MakeBoundTable(GamePlayers(), GameButtons(), InCollection());
        return table;
    }
    Bindings g_bindings = recomp::DefaultBindings(Table().table);
    int Players() {
        return Table().table.players;
    }

    static_assert(kBoundActions[0].bit == kUp && kBoundActions[1].bit == kDown && kBoundActions[2].bit == kLeft &&
                  kBoundActions[3].bit == kRight && kBoundActions[4].bit == kPunch1 && kBoundActions[9].bit == kKick3 &&
                  kBoundActions[10].bit == kStart && kBoundActions[11].bit == kCoin &&
                  kBoundActions[12].bit == (kPunch1 | kPunch2 | kPunch3) && kBoundActions[13].bit == (kKick1 | kKick2 | kKick3));

    constexpr int kDead = 16000; // how far a stick or a trigger must go to count

    bool KeyBound(SDL_Scancode key) {
        for (int player = 0; player < Players(); player++) {
            for (int action = 0; action < Table().table.count; action++) {
                if (g_bindings.key[player][action] == key) {
                    return true;
                }
            }
        }
        return false;
    }
    bool ButtonBound(SDL_GamepadButton button) {
        return PadInputBound(g_bindings, Table(), {button, -1});
    }

    int StartActionIndex() {
        for (int action = 0; action < Table().table.count; action++) {
            if (Table().bits[action] & kStart) {
                return action;
            }
        }
        return -1;
    }

    // Which player's START this key is. On one keyboard, 1 and 2 are independent: the player can choose
    // P1 or P2 with them instead of the keyboard being claimed wholesale by whichever pressed first.
    bool StartKeyPlayer(SDL_Scancode key, int &player) {
        const int action = StartActionIndex();
        if (action >= 0) {
            for (int p = 0; p < Players(); p++) {
                if (g_bindings.key[p][action] == key) {
                    player = p;
                    return true;
                }
            }
        }
        if (key == SDL_SCANCODE_RETURN && !KeyBound(SDL_SCANCODE_RETURN)) {
            player = 0; // Return is P1's fallback, as in ReadKeyboard
            return true;
        }
        return false;
    }

    bool IsStartButton(SDL_GamepadButton button) {
        const int action = StartActionIndex();
        if (action < 0) {
            return false;
        }
        for (int player = 0; player < Players(); player++) {
            if (g_bindings.pad[player][action].button == static_cast<int>(button)) {
                return true;
            }
        }
        return false;
    }

    DeviceOwner::Id GamepadId(SDL_Gamepad *gp) {
        return static_cast<DeviceOwner::Id>(SDL_GetGamepadID(gp));
    }

    std::string GamepadGuid(SDL_Gamepad *gp) {
        char text[64] = {};
        if (gp) SDL_GUIDToString(SDL_GetGamepadGUIDForID(SDL_GetGamepadID(gp)), text, sizeof(text));
        return text;
    }

    // The camera's zoom (zoom.h) is the left stick's click held and a shoulder pressed: left for player 1, right for
    // player 2, the right stick's click for both fighters at once; the d-pad (or the stick) moves the camera. While the
    // click is held (and is not the game's), the shoulders and the directions are not the game's. On the keyboard,
    // Left Shift held, Q, E and W, and the arrows.
    bool ZoomHeld(SDL_Gamepad *gp) {
        return Zoom::Possible() && gp && !ButtonBound(SDL_GAMEPAD_BUTTON_LEFT_STICK) && SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    }
    bool Shoulder(int button) {
        return button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    }
    bool DPad(int button) {
        return button == SDL_GAMEPAD_BUTTON_DPAD_UP || button == SDL_GAMEPAD_BUTTON_DPAD_DOWN || button == SDL_GAMEPAD_BUTTON_DPAD_LEFT ||
               button == SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
    }
    bool KeyZoomHeld(const bool *keys) {
        return Zoom::Possible() && keys[SDL_SCANCODE_LSHIFT] && !KeyBound(SDL_SCANCODE_LSHIFT);
    }
    bool KeyZoom(SDL_Scancode key) {
        return key == SDL_SCANCODE_Q || key == SDL_SCANCODE_E || key == SDL_SCANCODE_W || key == SDL_SCANCODE_UP || key == SDL_SCANCODE_DOWN ||
               key == SDL_SCANCODE_LEFT || key == SDL_SCANCODE_RIGHT;
    }

    uint16_t ReadKeyboard(const bool *keys, int player) {
        uint16_t pad = 0;
        const bool zoomHeld = KeyZoomHeld(keys);
        for (int action = 0; action < Table().table.count; action++) {
            const SDL_Scancode key = g_bindings.key[player][action];
            if (zoomHeld && KeyZoom(key)) {
                continue;
            }
            if (key != SDL_SCANCODE_UNKNOWN && keys[key]) {
                pad |= Table().bits[action];
            }
        }
        // (Return starts player 1's game too, unless it has been given something to do)
        if (player == 0 && keys[SDL_SCANCODE_RETURN] && !KeyBound(SDL_SCANCODE_RETURN)) {
            pad |= kStart;
        }
        return pad;
    }

    uint16_t ReadGamepad(SDL_Gamepad *gp, int player) {
        uint16_t pad = 0;
        const bool zoomHeld = ZoomHeld(gp);
        for (int action = 0; action < Table().table.count; action++) {
            const PadInput input = g_bindings.pad[player][action];
            if (zoomHeld && (Shoulder(input.button) || DPad(input.button))) {
                continue;
            }
            if ((input.button >= 0 && SDL_GetGamepadButton(gp, static_cast<SDL_GamepadButton>(input.button))) ||
                (input.axis >= 0 && SDL_GetGamepadAxis(gp, static_cast<SDL_GamepadAxis>(input.axis)) > kDead)) {
                pad |= Table().bits[action];
            }
        }
        const int x = zoomHeld ? 0 : SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
        const int y = zoomHeld ? 0 : SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
        if (x < -kDead) pad |= kLeft;
        if (x > kDead) pad |= kRight;
        if (y < -kDead) pad |= kUp;
        if (y > kDead) pad |= kDown;
        return pad;
    }

    // A Multi game run's window: where the game before left it (each game is a program of its own, and its window
    // would open where the system puts a new one). The game ending for the next writes it down; the next game reads
    // it, if it was written moments ago (not a run before), and opens its window there, as tall.
    struct Placement {
        int x = 0, y = 0, height = 0;
        bool maximized = false;
    };
    std::filesystem::path PlacementFile() {
        std::error_code error;
        const std::filesystem::path folder = std::filesystem::temp_directory_path(error);
        return error ? std::filesystem::path() : folder / "cps2recomp-multi-window.txt";
    }
    void KeepPlacement(SDL_Window *window) {
        const std::filesystem::path file = PlacementFile();
        if (file.empty() || (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) {
            return;
        }
        Placement at;
        int width = 0;
        SDL_GetWindowPosition(window, &at.x, &at.y);
        SDL_GetWindowSize(window, &width, &at.height);
        at.maximized = SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED;
        std::ofstream(file) << at.x << ' ' << at.y << ' ' << at.height << ' ' << at.maximized << '\n';
    }
    bool TakePlacement(Placement &at) {
        const std::filesystem::path file = PlacementFile();
        std::error_code error;
        if (file.empty() || !std::filesystem::exists(file, error)) {
            return false;
        }
        const auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(file, error);
        bool fresh = !error && age < std::chrono::minutes(1);
        {
            std::ifstream in(file);
            fresh = fresh && (in >> at.x >> at.y >> at.height >> at.maximized) && at.height > 0;
        }
        std::filesystem::remove(file, error);
        return fresh;
    }

} // namespace

int RunWindowed(Port &port) {
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");
    if (!port.opt.settingsPath.empty()) {
        g_bindings = LoadBindings(port.opt.settingsPath, Table());
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    // (controllers SDL doesn't know, issue #213: gamecontrollerdb.txt beside the program, in the launcher's folder or in
    // the game's own; recomp-common/gamepads.h)
    {
        const char *base = SDL_GetBasePath();
        const std::string mine = port.PlayerFolder();
        recomp::AddGamepadMappings({base ? std::filesystem::u8path(base) : std::filesystem::path(), LauncherFolder(),
                                    mine.empty() ? std::filesystem::path() : std::filesystem::u8path(mine)});
    }
    // (the window: so many times the board's 224 lines, --scale's or the Display page's)
    const int scale = port.opt.scale > 0 ? port.opt.scale : WindowSize();
    // (the window's name: game.cfg's "title" where a game has one, else its name)
#ifdef GAME_TITLE
    const char *title = GAME_TITLE;
#else
    const char *title = GAME_NAME;
#endif
    // (the picture's shape: the board's 384 x 224 shown 4:3 unless the Display page says otherwise, and as
    // much wider as the widest picture the game's sources may ask for; 4:3 for a picture that fills it)
    const int columns = TheGame().widestPicture ? std::clamp(TheGame().widestPicture(), +Video::kWidth, +Video::kMaxWidth) : Video::kWidth;
    auto windowShape = [](int across) {
        const Shape shape = DisplayShape();
        if (shape == Shape::SixteenNine) return Turned() ? 9.0f / 16.0f : 16.0f / 9.0f;
        return Turned() ? PictureShape(Video::kHeight, across, shape, 3.0f / 4.0f * Video::kWidth / across)
                        : PictureShape(across, Video::kHeight, shape, 4.0f / 3.0f * across / Video::kWidth);
    };
    // (the window's height for so many times the board's lines: a third more for a picture stood upright, its rows the
    // board's columns)
    auto windowTall = [](int times) { return Turned() ? Video::kHeight * times * 4 / 3 : Video::kHeight * times; };
    // (in a Multi game run, a window where the game before's was: a full screen one is full screen as asked)
    Placement placed;
    const bool carried = !MultiGame().empty() && TakePlacement(placed) && !port.opt.fullscreen;
    const int windowHeight = carried ? placed.height : windowTall(scale);
    // The window, as an OpenGL window for a shader (shading.h: nothing else draws to it), `at` a place for it (`width`
    // 0: as wide as the picture's shape makes it)
    auto makeWindow = [&](bool opengl, const Placement *at, int width, int height, bool fullscreen) {
        const SDL_PropertiesID properties = SDL_CreateProperties();
        SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width > 0 ? width : std::lround(height * windowShape(columns)));
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
        if (at) {
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, at->x);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, at->y);
        }
#ifdef __ANDROID__
        fullscreen = true; // (a phone's whole screen, its bars hidden)
#endif
        SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER,
                              SDL_WINDOW_RESIZABLE | (fullscreen ? SDL_WINDOW_FULLSCREEN : 0) | (at && at->maximized ? SDL_WINDOW_MAXIMIZED : 0) |
                                  (opengl ? SDL_WINDOW_OPENGL : 0) | (getenv("CPS2RECOMP_HIDDEN_WINDOW") ? SDL_WINDOW_HIDDEN : 0)); // (hidden: for tests)
        SDL_Window *made = SDL_CreateWindowWithProperties(properties);
        SDL_DestroyProperties(properties);
        // (in front: on macOS a program started by one that is not, as the launcher is behind a Multi game run's
        // last game, opens behind the other windows)
        if (made && !getenv("CPS2RECOMP_HIDDEN_WINDOW")) {
            SDL_RaiseWindow(made);
        }
        return made;
    };
    // The picture goes to the window through SDL's GPU API, or through SDL's renderer where there is no
    // device for that (and the dummy video driver of the tests has none) or when asked: --renderer sdl. With a
    // shader preset chosen (the Display page's Shader, or --shader) it goes through the preset with OpenGL instead,
    // where librashader is beside the game and makes the preset; else as without one.
    Presenter presenter;
    std::string presentError;
    const bool wantGpu = port.opt.renderer != "sdl" && strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;
    const bool canShade = strcmp(SDL_GetCurrentVideoDriver(), "dummy") != 0;
    std::string preset = canShade ? port.ShaderPreset() : "";
    int shaderValue = FeatureValue("display_shader");
    std::string shaderError;
    if (!canShade) {
        port.shaderStatus = "Filtros no disponibles en este contexto de vídeo.";
    } else if (preset.empty()) {
        port.shaderStatus = shaderValue == 0 ? "Filtro desactivado." : "Preset no encontrado para la opción seleccionada.";
    } else if (!Shading::Available(shaderError)) {
        port.shaderStatus = "librashader no disponible: " + shaderError;
        fprintf(stderr, "shader: %s; the picture is drawn without it\n", shaderError.c_str());
        preset.clear();
    } else {
        port.shaderStatus = "Cargando filtro: " + preset;
    }
    SDL_Window *window = makeWindow(!preset.empty(), carried ? &placed : nullptr, 0, windowHeight, port.opt.fullscreen);
    // (opened as the preset says, or as without one when that fails)
    auto openPresenter = [&]() {
        if (!preset.empty()) {
            if (presenter.OpenShaded(window, preset, shaderError)) {
                port.shaderStatus = "Filtro activo: " + preset;
                return true;
            }
            port.shaderStatus = "No se pudo cargar el filtro: " + shaderError;
            fprintf(stderr, "shader %s: %s; the picture is drawn without it\n", preset.c_str(), shaderError.c_str());
            preset.clear();
            // (an OpenGL window is drawn to by nothing else: one that is not, where this one is)
            Placement at;
            int width = 0;
            SDL_GetWindowPosition(window, &at.x, &at.y);
            SDL_GetWindowSize(window, &width, &at.height);
            at.maximized = SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED;
            const bool fullscreen = SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN;
            SDL_DestroyWindow(window);
            window = makeWindow(false, &at, width, at.height, fullscreen);
            if (!window) {
                presentError = SDL_GetError();
                return false;
            }
        }
        const bool ok = presenter.Open(window, wantGpu, presentError);
        if (ok && preset.empty() && canShade) {
            const int value = FeatureValue("display_shader");
            if (value == 0) port.shaderStatus = "Filtro desactivado.";
            else if (port.shaderStatus.empty() || port.shaderStatus.find("Cargando") == 0) port.shaderStatus = "Filtro desactivado o no aplicado.";
        }
        return ok;
    };
    presenter.SetVsync(FeatureOn("display_vsync")); // (kept when it is opened again)
    if (!window || !openPresenter()) {
        fprintf(stderr, "SDL window: %s\n", window ? presentError.c_str() : SDL_GetError());
        return 1;
    }
    if (wantGpu && !presenter.UsesGpu() && !presenter.Shaded()) {
        fprintf(stderr, "no GPU device (%s): the picture goes through SDL's renderer\n", presentError.c_str());
    }
    auto sayPresenter = [&]() {
        if (presenter.Shaded() && getenv("CPS2RECOMP_SHADER_SHOT")) {
            presenter.Shader()->keepLast = true;
        }
        if (port.opt.stats) {
            fprintf(stderr, "picture: %s\n", presenter.Shaded()  ? ("OpenGL, shader " + preset).c_str()
                                             : presenter.UsesGpu() ? SDL_GetGPUDeviceDriver(presenter.Device())
                                                                   : SDL_GetRendererName(presenter.Renderer()));
        }
    };
    sayPresenter();
    // The Display page's Shader changed in the menu: another preset in the same window, or the window made again
    // for or without OpenGL, where it is and as large
    auto followShader = [&]() {
        const int value = FeatureValue("display_shader");
        if (value == shaderValue || !port.opt.shader.empty() || !canShade) {
            return;
        }
        shaderValue = value;
        std::string next = port.ShaderPreset();
        if (value == 0) {
            port.shaderStatus = "Filtro desactivado.";
        } else if (next.empty()) {
            port.shaderStatus = "Preset no encontrado para la opción seleccionada.";
        } else if (!Shading::Available(shaderError)) {
            port.shaderStatus = "librashader no disponible: " + shaderError;
            fprintf(stderr, "shader: %s; the picture is drawn without it\n", shaderError.c_str());
            next.clear();
        } else {
            port.shaderStatus = "Cargando filtro: " + next;
        }
        if (next == preset) {
            if (value == 0) port.shaderStatus = "Filtro desactivado.";
            return;
        }
        if (!next.empty() && presenter.Shaded()) {
            if (presenter.SetPreset(next, shaderError)) {
                preset = next;
                port.shaderStatus = "Filtro activo: " + preset;
                sayPresenter();
            } else {
                port.shaderStatus = "No se pudo cambiar el filtro: " + shaderError;
                fprintf(stderr, "shader %s: %s; the one before is kept\n", next.c_str(), shaderError.c_str());
            }
            return;
        }
        Placement at;
        int width = 0;
        SDL_GetWindowPosition(window, &at.x, &at.y);
        SDL_GetWindowSize(window, &width, &at.height);
        at.maximized = SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED;
        const bool fullscreen = SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN;
        port.gpuPicture.Close(); // (its resources are the presenter's device's)
        for (auto &g : port.guestPictures) {
            g.picture->Close();
        }
        presenter.Close();
        SDL_DestroyWindow(window);
        preset = next;
        window = makeWindow(!preset.empty(), &at, width, at.height, fullscreen);
        if (!window || !openPresenter()) {
            fprintf(stderr, "SDL window: %s\n", window ? presentError.c_str() : SDL_GetError());
            port.quit = true;
            return;
        }
        if (!port.shaderStatus.empty() && port.shaderStatus.find("Cargando filtro") == 0 && presenter.Shaded()) {
            port.shaderStatus = "Filtro activo: " + preset;
        } else if (preset.empty() && value == 0) {
            port.shaderStatus = "Filtro desactivado.";
        }
        sayPresenter();
    };

    // Sound: how much is kept waiting to be played (seconds), and how much is too much. The device is asked
    // for small buffers, so that little waits there either. (CPS2RECOMP_AUDIO_LOG: what is waiting, printed
    // once a second, and nothing heard.)
    constexpr double kAudioWaiting = 0.028, kAudioMost = 0.11;
    const bool audioLog = getenv("CPS2RECOMP_AUDIO_LOG") != nullptr;
    double audioLeast = 1;
    int audioDropped = 0;
    // (--mute starts with no sound; the menu's Sound row switches it on, so the device is opened all the same)
    SDL_AudioStream *audio = nullptr;
    port.menu.muted = port.opt.mute;
    bool silent = false;
    // The samples put into the stream are made at the board's rate: 48 kHz for the K054539s on Run&Gun,
    // QSound's 24038 Hz on the CPS boards. Declaring the wrong input rate makes SDL play them at the wrong
    // speed and makes the queue accounting below flush the stream over and over.
    const int audioRate = port.machine ? port.machine->AudioRate() : QSound::kSampleRate;
    {
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, audioRate};
        audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (audio) {
            SDL_ResumeAudioStreamDevice(audio);
            if (audioLog) {
                SDL_AudioSpec device{};
                int frames = 0;
                SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(audio), &device, &frames);
                fprintf(stderr, "audio: game %d Hz, device %d Hz, %d channels, %d frames a buffer (%s)\n", audioRate, device.freq, device.channels, frames, SDL_GetCurrentAudioDriver());
            }
        } else {
            fprintf(stderr, "Audio: %s\n", SDL_GetError());
        }
    }
    // The custom soundtrack (soundtrack.h): a stream of its own, at its files' rate, opened when it first plays
    SDL_AudioStream *music = nullptr;
    SDL_AudioSpec musicSpec{SDL_AUDIO_F32, 2, 0};
    std::vector<float> musicMade;
    bool musicSilent = false;

    std::vector<SDL_Gamepad *> gamepads;
    auto openGamepad = [&](SDL_JoystickID id) {
        if (std::any_of(gamepads.begin(), gamepads.end(), [id](SDL_Gamepad *pad) { return SDL_GetGamepadID(pad) == id; })) return;
        if (SDL_Gamepad *pad = SDL_OpenGamepad(id)) gamepads.push_back(pad);
    };
    int initialGamepadCount = 0;
    if (SDL_JoystickID *initialGamepads = SDL_GetGamepads(&initialGamepadCount)) {
        for (int i = 0; i < initialGamepadCount; ++i) openGamepad(initialGamepads[i]);
        SDL_free(initialGamepads);
    }
    DeviceOwner deviceOwner;
    std::vector<std::string> inputDevices(Players(), "keyboard");
    std::vector<bool> inputDeviceDefaults(Players(), true);
    if (!port.opt.settingsPath.empty()) {
        recomp::Ini settings(port.opt.settingsPath);
        settings.load();
        const bool initializeDefaults = settings.get("devices", "defaults_initialized") != "1";
        bool changed = false;
        // Run and Gun 2 is a 2-player game: remove leftover P3/P4 device choices and bindings.
        if (recomp::PruneExtraPlayers(settings, Players(), Machine::kMaxPlayers)) changed = true;
        for (int player = 0; player < Players(); ++player) {
            const std::string key = "player" + std::to_string(player + 1);
            const std::string defaultKey = key + "_default";
            std::string choice = settings.get("devices", key);
            const std::string defaultText = settings.get("devices", defaultKey);
            bool isDefault = defaultText == "1" || (initializeDefaults && (choice.empty() || choice == "auto"));
            const bool connected = choice == "keyboard" || std::any_of(gamepads.begin(), gamepads.end(), [&](SDL_Gamepad *pad) {
                return GamepadGuid(pad) == choice;
            });
            if (!connected) isDefault = true;
            if (isDefault) {
                const std::string wanted = player == 0 && !gamepads.empty() ? GamepadGuid(gamepads.front()) : "keyboard";
                if (choice != wanted) { choice = wanted; settings.set("devices", key, choice); changed = true; }
            } else if (choice.empty() || choice == "auto") {
                choice = "keyboard";
                settings.set("devices", key, choice);
                changed = true;
            }
            if (defaultText != (isDefault ? "1" : "0")) {
                settings.set("devices", defaultKey, isDefault ? "1" : "0");
                changed = true;
            }
            inputDevices[player] = choice;
            inputDeviceDefaults[player] = isDefault;
        }
        if (initializeDefaults || settings.get("devices", "defaults_initialized") != "1") {
            settings.set("devices", "defaults_initialized", "1");
            changed = true;
        }
        if (changed) settings.save();
    }
    auto configureDeviceOwner = [&]() {
        deviceOwner.Clear();
        for (int player = 0; player < Players(); ++player) {
            if (inputDevices[player] == "keyboard") deviceOwner.AssignKeyboard(player);
            else if (inputDevices[player] != "auto") deviceOwner.ReservePlayer(player);
        }
        for (SDL_Gamepad *gp : gamepads) {
            const std::string guid = GamepadGuid(gp);
            for (int player = 0; player < Players(); ++player) {
                if (inputDevices[player] == guid) {
                    deviceOwner.AssignGamepad(GamepadId(gp), player);
                    break;
                }
            }
        }
    };
    configureDeviceOwner();
    auto persistDeviceChoice = [&](int player, const std::string &choice, bool isDefault) {
        if (player < 0 || player >= Players()) return;
        inputDevices[player] = choice;
        inputDeviceDefaults[player] = isDefault;
        if (!port.opt.settingsPath.empty()) {
            recomp::Ini settings(port.opt.settingsPath);
            settings.load();
            const std::string key = "player" + std::to_string(player + 1);
            settings.set("devices", key, choice);
            settings.set("devices", key + "_default", isDefault ? "1" : "0");
            settings.set("devices", "defaults_initialized", "1");
            settings.save();
        }
        configureDeviceOwner();
    };
    // The in-game menu: opened and closed by Esc, F1, a gamepad stick's click or its Start and Select
    // together (the game is left from its "Quit game"). While it is open the game stands still and the
    // controls work the menu; buttons held as it closes do not reach the game until let go.
    std::vector<uint32_t> menuBase, menuPicture, shown, upright, synthPicture;
    uint32_t menuWidth = 0, menuHeight = 0;
    bool menuDirty = false;
    uint16_t previousPad = 0, heldAtClose = 0;
    recomp::MenuRepeat menuRepeat; // (the arrows held go on through the rows and the choices)
    int triggerHeld = 0;
    bool bothHeld = false; // a gamepad's Start and Select (Back) together: the menu
    // (with a zoom to work, the left stick's click opens the menu when it is let go, unless a shoulder was pressed
    // while it was held: then it was the zoom's)
    bool stickWaiting = false;
    SDL_FRect currentMenuWhere{};
    auto setMenuCursor = [&](bool show) {
        if (show) SDL_ShowCursor(); else SDL_HideCursor();
    };
    auto showSharedOptions = [&]() {
        if (port.net) return;
        if (IsSharedOptionsDialogOpen()) {
            CloseSharedOptionsDialog();
            heldAtClose = previousPad;
            return;
        }
        static SharedOptionsContext ctx;
        ctx = SharedOptionsContext();
        ctx.settingsPath = port.opt.settingsPath.empty() ? "settings.ini" : port.opt.settingsPath;
#ifdef _WIN32
        const SDL_PropertiesID windowProperties = SDL_GetWindowProperties(window);
        ctx.positionReference = static_cast<HWND>(SDL_GetPointerProperty(windowProperties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
#endif
        ctx.inGame = true;
        ctx.players = Players();
        ctx.hasSavestates = true;
        const Uint32 windowFlags = SDL_GetWindowFlags(window);
        ctx.fullscreen = (windowFlags & SDL_WINDOW_FULLSCREEN) != 0;
        ctx.windowMaximized = (windowFlags & SDL_WINDOW_MAXIMIZED) != 0;
        ctx.difficulty = std::max(0, port.EepromDifficulty());
        ctx.playTime = std::max(0, port.EepromPlayTime());
        ctx.volume = std::clamp(port.menu.volume, 0, 100);
        ctx.shaderStatus = port.shaderStatus;
        ctx.onSettingChanged = [&port, &window](const std::string &name, int value) {
            if (name == "fullscreen") {
                ctx.fullscreen = value != 0;
                SDL_SetWindowFullscreen(window, ctx.fullscreen);
                return;
            }
            if (name == "display_picture") {
                cps2recomp::SetFeatureValue(name.c_str(), value);
                port.SetDisplayPicture(value == 0);
                return;
            }
            if (name == "volume") {
                port.menu.volume = std::clamp(value, 0, 100);
                return;
            }
            if (name == "rungun_difficulty" || name == "rungun_play_time" || name == "rungun_options_pending") return;
            cps2recomp::SetFeatureValue(name.c_str(), value);
        };
        ctx.onGameOptionChanged = [&port](const std::string &name, int value) {
            if (name == "difficulty") return port.SetEepromGameOptionByte(Port::kEepDifficulty, value);
            if (name == "play_time") return port.SetEepromGameOptionByte(Port::kEepPlayTime, value);
            return false;
        };
        ctx.onAction = [&port, &window](const std::string &action) {
            if (action == "reset") {
                if (!port.opt.settingsPath.empty()) {
                    recomp::Ini settings(port.opt.settingsPath);
                    settings.load();
                    if (settings.get("features", "rungun_options_pending") == "1") {
                        const int difficulty = std::clamp(std::atoi(settings.get("features", "rungun_difficulty").c_str()), 0, 7);
                        const int playTime = std::clamp(std::atoi(settings.get("features", "rungun_play_time").c_str()), 0, 11);
                        if (!port.SetEepromGameOptions(difficulty, playTime)) {
                            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Reiniciar juego",
                                "No se pudieron aplicar los ajustes del juego; se mantienen los valores anteriores.", window);
                            return;
                        }
                        settings.set("features", "rungun_options_pending", "0");
                        settings.save();
                    }
                }
                port.MenuAct(Menu::Action::Reset);
                port.ApplyEepromGameOptionsToRuntime();
            } else if (action == "save_state") {
                std::string error;
                const std::string path = port.NextSavestatePath();
                if (!port.SaveState(path, error)) {
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Guardar estado", error.c_str(), window);
                    return;
                }
                ctx.savestateNames.clear();
                for (const auto &state : port.ListSavestates()) ctx.savestateNames.push_back(state.name);
                ctx.selectedSavestate = -1;
            } else if (action == "load_state") {
                const auto states = port.ListSavestates();
                if (ctx.selectedSavestate < 0 || ctx.selectedSavestate >= static_cast<int>(states.size())) return;
                std::string error;
                if (port.LoadState(states[ctx.selectedSavestate].path, error)) {
                    CloseSharedOptionsDialog();
                } else {
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Cargar estado", error.c_str(), window);
                }
            }
        };
        ctx.onDeviceChanged = [&](int player, const std::string &choice) {
            if (player < 0 || player >= Players()) return false;
            inputDevices[player] = choice;
            configureDeviceOwner();
            return true;
        };
        ctx.onDeviceDefaultChanged = [&](int player, bool isDefault) {
            if (player >= 0 && player < Players()) inputDeviceDefaults[player] = isDefault;
        };
        ctx.onBindingChanged = [](int player, bool gamepad, const std::string &action, const std::string &value) {
            const BoundTable &table = Table();
            if (player < 0 || player >= Players()) return;
            for (int i = 0; i < table.table.count; ++i) {
                if (action != table.actions[i].name) continue;
                if (gamepad) g_bindings.pad[player][i] = recomp::PadFromText(value);
                else g_bindings.key[player][i] = recomp::KeyFromText(value);
                break;
            }
        };
        const auto states = port.ListSavestates();
        for (const auto &state : states) ctx.savestateNames.push_back(state.name);
        ShowSharedOptionsDialog(nullptr, ctx);
        menuDirty = true;
    };

    auto toggleMenu = [&]() {
        if (port.net) {
            // (online: no menu, the game goes on for both players; Esc gives up a wait, and in a match asks whether to
            // leave it: Port::leaving)
            if (port.connecting && !port.net->Arcade()) {
                port.LeaveOnline();
            } else {
                port.leaving = !port.leaving;
            }
            return;
        }
        showSharedOptions();
    };
    // Online, the chat (Port::typing): T on the keyboard, the right stick's click or the touch screen's Chat button
    // opens a line to type, and the system's text input with it (on a Steam Deck or a phone, its own on-screen
    // keyboard); Enter sends it, Esc (or the click again) puts it away. Meanwhile the keyboard is the chat's, and after
    // it, not the game's until every key is let go (the Enter that sent it is not the game's Start).
    uint64_t openedByT = 0; // (when T opened it: its own letter, if the system sends it as text too, is not the line's)
    bool keysAfterChat = false;
    auto chatOpen = [&](bool open) {
        if (open == port.typing || (open && (!port.net || port.connecting || port.leaving))) {
            return;
        }
        port.typing = open;
        port.typed.clear();
        if (open) {
            int w = 0, h = 0;
            SDL_GetWindowSize(window, &w, &h);
            const SDL_Rect area{0, h * 3 / 4, w / 2, h / 12};
            SDL_SetTextInputArea(window, &area, 0);
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
            keysAfterChat = true;
        }
    };
    auto quickState = [&](bool save) {
        if (port.net) {
            return; // (online: no save states)
        }
        std::string error;
        const std::string path = port.StatePath(port.menu.Slot());
        if (!(save ? port.SaveState(path, error) : port.LoadState(path, error))) {
            fprintf(stderr, "state %d: %s\n", port.menu.Slot(), error.c_str());
        }
    };
    // A Multi game run (the launcher's Multi game page): N or a gamepad's left shoulder for the next game, F or
    // the left trigger held to fast-forward (each when the player has not given it to the game)
    const bool multi = !MultiGame().empty();
    // (a touch screen's controls: touch.h)
    TouchControls touch;
    std::vector<uint32_t> touchPicture;
    // (the menu's Zoom row, as last seen: a change there is the camera's, and a zoom's press is the row's)
    int zoomRow = port.zoom.Choice();
    const double kFrameNs = 1e9 / Machine::kFramesPerSecond;
    uint64_t nextFrame = SDL_GetTicksNS();
    // F1 (temporal smoothness, presentation only): the emulation keeps its own deadline
    // (`nextFrame`, one board frame per tick, audio untouched); when the feature is on, the
    // picture just made is also presented on the display's own cadence until that deadline.
    // No frame is synthesised yet (F2/F3): the same real picture is shown again, and `t` (the
    // phase inside the board frame) is measured for them. Off: the loop below is the old one.
    const bool presentLog = getenv("CPS2RECOMP_RG_PRESENT_LOG") != nullptr;
    auto smoothPresentWanted = [&]() {
        if (const char *env = getenv("CPS2RECOMP_RG_SMOOTH_PRESENT")) {
            return strcmp(env, "0") != 0;
        }
        if (std::string(GAME_ROM_SET) == "rungun2") {
            return FeatureValue("rng2_present_fps") != 0 ||
                   (FeatureValue("rng2_rife_interp") != 0 && FeatureValue("gx4_dip_screens") == 1);
        }
        return std::string(GAME_ROM_SET) == "rungun" && FeatureValue("rg_present_smooth") != 0;
    };
    uint64_t nextPresent = SDL_GetTicksNS();
    uint64_t presentsSeen = 0, presentsRepeated = 0, framesPresented = 0, phaseSamples = 0;
    uint64_t logWindowStartNs = nextPresent, logWindowFrames = 0, logWindowPresentsBase = 0, logWindowRifeBase = 0;
    double phaseSum = 0.0;
    // F2: courts synthesised between frames, and (only under RG_ROZ_SYNTH_CHECK) how many
    // pixels the t=0 synthesis differed from the picture just drawn by: it must be none
    const bool synthCheck = getenv("CPS2RECOMP_RG_ROZ_SYNTH_CHECK") != nullptr;
    uint64_t synthDone = 0, synth0Checks = 0, synth0Diff = 0, rifeDone = 0;
    uint64_t rifeReq = 0, rifeGpu = 0, rifeCpu = 0, rifeCut = 0, rifeFail = 0, rifePresented = 0, rifeMidPresented = 0, rifeLateSkip = 0;
    // (F8 async continuous mode: inference on a worker thread, overlapped with the next Tick)
    std::vector<double> rifeTimesMs; // (F8 audit: pure inference times, kept for the whole session)
    double synthEstMs = 2.0; // (running estimate, to start a synthesis before its display beat)
#ifdef RG_RIFE_ENABLED
    // F8 experimental: RIFE instead of the CPU synthesis on repeat beats (lazy model load,
    // CPU fallback on any failure or detected scene cut)
    std::unique_ptr<RifeInterp> rifeInterp;
    bool rifeTried = false, rifeReady = false;
    std::vector<uint32_t> synthNextPicture;
    std::vector<uint32_t> prevRealPicture; // (F8 continuous mode: last real frame, for the prev->curr morph)
    std::vector<uint32_t> rng2HeldCurr;    // (RnG2 30Hz chronological order: holds B while A->M(A,B)->B plays)
    std::vector<uint32_t> rng2LastRealShown; // (keeps the displayed frame alive for repeatPixels after move)
    std::vector<uint8_t> rng2HeldMask, rng2LastRealMask; // (HUD mask that belongs to each held/shown real frame)
    // (async job: single slot, posted after a Tick, consumed at the next first presentation;
    // the worker is the only Infer caller while continuous mode is on)
    std::thread rifeWorker;
    std::mutex rifeJobMutex;
    std::condition_variable rifeJobCv;
    bool rifeWorkerStarted = false, rifeJobStop = false, rifeJobBusy = false, rifeJobIsReady = false,
         rifeJobDiscard = false, rifeJobOk = false;
    double rifeJobMs = 0.0;
    std::vector<uint32_t> rifeJobIn0, rifeJobIn1, rifeMorphPicture;
    std::vector<uint8_t> rifeJobMask; // (HUD pixels to keep from in0 in the morph: no RIFE blur on HUD text)
    int rifeJobW = 0, rifeJobH = 0;
    auto rifeWanted = [&]() {
        if (const char *env = getenv("CPS2RECOMP_RG_RIFE")) {
            return strcmp(env, "0") != 0;
        }
        if (std::string(GAME_ROM_SET) == "rungun2") {
            return FeatureValue("rng2_rife_interp") != 0 && FeatureValue("gx4_dip_screens") == 1;
        }
        // (the rg_* features are only registered for the rungun romset: a settings.ini carried
        // over from that game must not turn the experimental morph on for any other one)
        return std::string(GAME_ROM_SET) == "rungun" && FeatureValue("rg_gpu_interp") != 0;
    };
#endif
    std::vector<uint32_t> synthCheckPicture;
    // F4 (measurement, only gathered under RG_PRESENT_LOG): one board tick and one court+sprite
    // synthesis each, reported as avg/p95/max in the RG_PRESENT line every 600 frames
    std::vector<double> tickTimesMs, synthTimesMs;
    auto statLine = [](const std::vector<double> &times, char *buf, size_t bufSize) {
        if (times.empty()) {
            snprintf(buf, bufSize, "n/a");
            return;
        }
        double sum = 0.0;
        for (double v : times) sum += v;
        std::vector<double> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        snprintf(buf, bufSize, "%.2f/%.2f/%.2f/%.2fms(n=%zu)", sorted.front(), sum / times.size(),
                 sorted[static_cast<size_t>(0.95 * (sorted.size() - 1))], sorted.back(), times.size());
    };
    auto phaseOf = [&](uint64_t now) {
        // (where `now` falls inside the board frame that ends at nextFrame + kFrameNs: 0 there, 1 at the next)
        const double at = (static_cast<double>(now) - static_cast<double>(nextFrame)) / kFrameNs;
        return std::clamp(at, 0.0, 2.0);
    };
    bool running = true;
    while (running && !port.quit && (port.opt.frames == 0 || port.frame < port.opt.frames)) {
        // Process Windows messages for shared options dialog
        MSG wmsg;
        while (PeekMessage(&wmsg, nullptr, 0, 0, PM_REMOVE)) {
            if (port::ProcessSharedOptionsDialogMessage(&wmsg)) continue;
            TranslateMessage(&wmsg);
            DispatchMessage(&wmsg);
        }
        const bool sharedCaptureWasActive = port::IsSharedOptionsCapturing();
        port::PollGamepadForCapture();
        port::PollKeyboardForCapture();
        // If shared dialog is open, pause game logic but keep rendering
        static bool dialogPausedGame = false;
        if (IsSharedOptionsDialogOpen()) {
            if (!port.paused) {
                port.paused = true;
                dialogPausedGame = true;
            }
        } else if (dialogPausedGame) {
            port.paused = false;
            dialogPausedGame = false;
            heldAtClose = previousPad;
        }
        SDL_Event ev;
        if (port.typing && (!port.net || port.connecting)) {
            chatOpen(false); // (the match over, or waited for again)
        }
        while (SDL_PollEvent(&ev)) {
            if (touch.Event(ev)) {
                continue;
            }
            if (IsSharedOptionsDialogOpen() &&
                (ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP)) {
                continue; // Win32 IsDialogMessage handles Tab traversal; never send dialog keys into gameplay.
            }
            if (IsSharedOptionsDialogOpen() &&
                (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || ev.type == SDL_EVENT_GAMEPAD_BUTTON_UP)) {
                const bool captured = port::HandleSharedOptionsGamepadButton(ev.gbutton.which, ev.gbutton.button,
                                                                              ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
                if (captured || sharedCaptureWasActive) continue;
            }
            if (port.menu.IsOpen() && !port.typing) {
                if (ev.type == SDL_EVENT_MOUSE_MOTION) {
                    const float mx = ev.motion.x, my = ev.motion.y;
                    const int bx = currentMenuWhere.w > 0 ? static_cast<int>((mx - currentMenuWhere.x) * menuWidth / currentMenuWhere.w) : (int)mx;
                    const int by = currentMenuWhere.h > 0 ? static_cast<int>((my - currentMenuWhere.y) * menuHeight / currentMenuWhere.h) : (int)my;
                    port.menu.MouseMove(bx, by);
                    menuDirty = true;
                } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_LEFT) {
                    const float mx = ev.button.x, my = ev.button.y;
                    const int bx = currentMenuWhere.w > 0 ? static_cast<int>((mx - currentMenuWhere.x) * menuWidth / currentMenuWhere.w) : (int)mx;
                    const int by = currentMenuWhere.h > 0 ? static_cast<int>((my - currentMenuWhere.y) * menuHeight / currentMenuWhere.h) : (int)my;
                    port.menu.MouseMove(bx, by);
                    port.menu.MouseButton(true, true);
                    menuDirty = true;
                } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_LEFT) {
                    const float mx = ev.button.x, my = ev.button.y;
                    const int bx = currentMenuWhere.w > 0 ? static_cast<int>((mx - currentMenuWhere.x) * menuWidth / currentMenuWhere.w) : (int)mx;
                    const int by = currentMenuWhere.h > 0 ? static_cast<int>((my - currentMenuWhere.y) * menuHeight / currentMenuWhere.h) : (int)my;
                    port.menu.MouseMove(bx, by);
                    port.menu.MouseButton(false, true);
                    menuDirty = true;
                } else if (ev.type == SDL_EVENT_MOUSE_WHEEL) {
                    port.menu.MouseWheel(ev.wheel.y);
                    menuDirty = true;
                }
            }
            if (port.typing && ev.type == SDL_EVENT_TEXT_INPUT) {
                if (openedByT && SDL_GetTicks() - openedByT < 250 && (!strcmp(ev.text.text, "t") || !strcmp(ev.text.text, "T"))) {
                    openedByT = 0;
                    continue;
                }
                openedByT = 0;
                for (const char *c = ev.text.text; *c; c++) {
                    if (*c >= 32 && *c < 127 && port.typed.size() < Netplay::kChatMost) {
                        port.typed += *c;
                    }
                }
                continue;
            }
            if (port.typing && ev.type == SDL_EVENT_KEY_DOWN) {
                if (ev.key.scancode == SDL_SCANCODE_RETURN || ev.key.scancode == SDL_SCANCODE_KP_ENTER) {
                    port.Say();
                    chatOpen(false);
                } else if (ev.key.scancode == SDL_SCANCODE_ESCAPE || ev.key.scancode == SDL_SCANCODE_AC_BACK) {
                    chatOpen(false);
                } else if (ev.key.scancode == SDL_SCANCODE_BACKSPACE && !port.typed.empty()) {
                    port.typed.pop_back();
                }
                continue; // (every other key the line's, as text)
            }
            switch (ev.type) {
            case SDL_EVENT_QUIT: running = false; break;
            case SDL_EVENT_KEY_DOWN: {
                int startPlayer = -1;
                if (!ev.key.repeat && StartKeyPlayer(ev.key.scancode, startPlayer)) {
                    deviceOwner.PressKeyboardStart(startPlayer, Players());
                }
                if (!port.menu.IsOpen() && !ev.key.repeat &&
                    (ev.key.scancode == SDL_SCANCODE_Q || ev.key.scancode == SDL_SCANCODE_E || ev.key.scancode == SDL_SCANCODE_W) &&
                    KeyZoomHeld(SDL_GetKeyboardState(nullptr))) {
                    if (ev.key.scancode == SDL_SCANCODE_W) {
                        port.zoom.Both();
                    } else {
                        port.zoom.Press(ev.key.scancode == SDL_SCANCODE_E ? 1 : 0);
                    }
                } else if (ev.key.scancode == SDL_SCANCODE_ESCAPE || ev.key.scancode == SDL_SCANCODE_AC_BACK) {
                    // (AC_BACK: a phone's Back)
                    toggleMenu();
                } else if (ev.key.scancode == SDL_SCANCODE_F1 && !ev.key.repeat) {
                    toggleMenu();
                } else if (ev.key.scancode == SDL_SCANCODE_TAB && !ev.key.repeat) {
                    toggleMenu();
                } else if (KeyBound(ev.key.scancode) && !port.menu.IsOpen()) {
                    // (a key the player has given to the game does only that)
                } else if (port.net && ev.key.scancode == SDL_SCANCODE_T && !ev.key.repeat) {
                    chatOpen(true);
                    openedByT = port.typing ? SDL_GetTicks() : 0;
                } else if (multi && !port.menu.IsOpen() && ev.key.scancode == SDL_SCANCODE_N && !ev.key.repeat) {
                    port.Key('n');
                } else if (ev.key.scancode == SDL_SCANCODE_F5 || ev.key.scancode == SDL_SCANCODE_F9) {
                    // F5 keeps the game in the slot, F9 goes back to it; F6 / F7: the slot before, the next
                    if (!port.menu.IsOpen()) {
                        quickState(ev.key.scancode == SDL_SCANCODE_F5);
                    }
                } else if (ev.key.scancode == SDL_SCANCODE_F6 || ev.key.scancode == SDL_SCANCODE_F7) {
                    port.menu.SetSlot(port.menu.Slot() + (ev.key.scancode == SDL_SCANCODE_F7 ? 1 : -1));
                } else if (!port.menu.IsOpen() && ev.key.scancode == SDL_SCANCODE_P && !ev.key.repeat) {
                    port.Key('p'); // stops the game, and starts it again
                } else if (!port.menu.IsOpen() && ev.key.scancode == SDL_SCANCODE_O) {
                    port.Key('o'); // on by one frame (held: frame after frame)
                } else if (ev.key.scancode == SDL_SCANCODE_MINUS || ev.key.scancode == SDL_SCANCODE_EQUALS) {
                    port.Key(ev.key.scancode == SDL_SCANCODE_MINUS ? '-' : '='); // slower, faster
                } else if (!port.menu.IsOpen() && ev.key.scancode == SDL_SCANCODE_BACKSPACE && !ev.key.repeat) {
                    port.Key('k', kKeyRestart);
                } else if (!port.menu.IsOpen() && ev.key.scancode == SDL_SCANCODE_BACKSLASH && !ev.key.repeat) {
                    port.Key('k', kKeyExtra);
                } else if (ev.key.scancode == SDL_SCANCODE_F12 && !ev.key.repeat) {
                    port.Screenshot();
                } else if (ev.key.scancode == SDL_SCANCODE_F2) {
                    port.test = !port.test; // the operator's test switch
                } else if (ev.key.scancode == SDL_SCANCODE_F11 ||
                           (ev.key.scancode == SDL_SCANCODE_RETURN && (ev.key.mod & SDL_KMOD_ALT))) {
                    SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
                }
                }
                break;
            case SDL_EVENT_KEY_UP:
                break; // (the keyboard's 1/2 claims last until the game restarts, like MAME)
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                if (IsSharedOptionsDialogOpen()) {
                    port::HandleSharedOptionsGamepadButton(ev.gbutton.which, ev.gbutton.button, true);
                    if (sharedCaptureWasActive || IsSharedOptionsCapturing()) break;
                    if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK ||
                        ev.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK)
                        port::HandleSharedOptionsInput(SharedOptionsInput::Confirm);
                    else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_EAST || ev.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)
                        port::HandleSharedOptionsInput(SharedOptionsInput::Back);
                    break; // d-pad and shoulders are routed by the common repeat/navigation path below.
                }
                if (IsStartButton(static_cast<SDL_GamepadButton>(ev.gbutton.button))) {
                    deviceOwner.PressGamepadStart(static_cast<DeviceOwner::Id>(ev.gbutton.which), Players());
                }
                if (!port.menu.IsOpen() && Shoulder(ev.gbutton.button) && ZoomHeld(SDL_GetGamepadFromID(ev.gbutton.which))) {
                    port.zoom.Press(ev.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER ? 1 : 0);
                    stickWaiting = false;
                } else if (!port.menu.IsOpen() && ev.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK &&
                           !ButtonBound(SDL_GAMEPAD_BUTTON_RIGHT_STICK) && ZoomHeld(SDL_GetGamepadFromID(ev.gbutton.which))) {
                    port.zoom.Both(); // (not the right stick's own pause)
                    stickWaiting = false;
                } else if (ButtonBound(static_cast<SDL_GamepadButton>(ev.gbutton.button))) {
                    // (a button the player has given to the game does only that)
                } else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK && Zoom::Possible() && !port.menu.IsOpen()) {
                    stickWaiting = true;
                } else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK && !ButtonBound(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) {
                    toggleMenu();
                } else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
                    toggleMenu();
                } else if (port.menu.IsOpen()) {
                    break;
                } else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
                    if (port.net) {
                        chatOpen(!port.typing);
                    } else {
                        port.Key('p');
                    }
                } else if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) {
                    port.Key(multi ? 'n' : 'k', kKeyRestart);
                }
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                if (IsSharedOptionsDialogOpen()) {
                    port::HandleSharedOptionsGamepadButton(ev.gbutton.which, ev.gbutton.button, false);
                    break;
                }
                if (IsStartButton(static_cast<SDL_GamepadButton>(ev.gbutton.button))) {
                    deviceOwner.ReleaseStart(static_cast<DeviceOwner::Id>(ev.gbutton.which));
                }
                if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK && stickWaiting) {
                    stickWaiting = false;
                    if (!port.menu.IsOpen()) {
                        toggleMenu();
                    }
                }
                break;
            case SDL_EVENT_GAMEPAD_ADDED: {
                openGamepad(ev.gdevice.which);
                auto added = std::find_if(gamepads.begin(), gamepads.end(), [&](SDL_Gamepad *pad) {
                    return SDL_GetGamepadID(pad) == ev.gdevice.which;
                });
                if (added != gamepads.end() && !inputDevices.empty() && inputDeviceDefaults[0] && inputDevices[0] == "keyboard") {
                    persistDeviceChoice(0, GamepadGuid(gamepads.front()), true);
                } else {
                    configureDeviceOwner();
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_REMOVED: {
                deviceOwner.Forget(static_cast<DeviceOwner::Id>(ev.gdevice.which));
                std::string removedGuid;
                for (auto it = gamepads.begin(); it != gamepads.end(); ++it) {
                    if (SDL_GetGamepadID(*it) == ev.gdevice.which) {
                        removedGuid = GamepadGuid(*it);
                        SDL_CloseGamepad(*it);
                        gamepads.erase(it);
                        break;
                    }
                }
                bool reassigned = false;
                for (int player = 0; player < Players(); ++player) {
                    if (!removedGuid.empty() && inputDevices[player] == removedGuid) {
                        persistDeviceChoice(player, "keyboard", true);
                        reassigned = true;
                    }
                }
                if (!gamepads.empty() && inputDeviceDefaults[0] && inputDevices[0] == "keyboard") {
                    persistDeviceChoice(0, GamepadGuid(gamepads.front()), true);
                    reassigned = true;
                }
                if (!reassigned) configureDeviceOwner();
                break;
            }
            default: break;
            }
        }

        if (touch.TakeMenuPress()) {
            toggleMenu();
        }
        port.PumpHost(); // (a match hosted from the menu, listened for, the menu open or not)
        touch.Chat(port.net != nullptr); // (online, from the start or a match hosted from the menu)
        if (touch.TakeZoomPress()) {
            if (port.net) {
                chatOpen(!port.typing);
            } else {
                port.zoom.Both();
            }
        }
        if (Zoom::Possible()) {
            const int asked = FeatureValue("zoom");
            if (asked != zoomRow) {
                port.zoom.Choose(asked);
            }
            zoomRow = port.zoom.Choice();
            if (asked != zoomRow) {
                SetFeatureForNow("zoom", zoomRow);
                menuDirty = true;
            }
        }
        if (port.opt.moviePlay.empty() && !port.opt.autoPlay) {
            // MAME-like player entry, no INI: 1/2 on the keyboard choose P1/P2 independently; a gamepad's START
            // takes the first free player (P1, then P2) and can never choose. COIN works on both devices from
            // the first frame, before any START: 5/6 on the keyboard, BACK on a pad (P1 while it is free, else P2).
            std::vector<DeviceOwner::Id> live;
            for (SDL_Gamepad *gp : gamepads) {
                live.push_back(GamepadId(gp));
            }
            deviceOwner.KeepOnly(live);

            uint16_t pads[Machine::kMaxPlayers] = {};
            int keyCount = 0;
            const bool *keys = SDL_GetKeyboardState(&keyCount);
            if (keysAfterChat) {
                keysAfterChat = std::any_of(keys, keys + keyCount, [](bool down) { return down; });
            }
            // Left Alt is a game button here, so it must not suppress the rest of the keyboard. Alt+Enter is handled
            // as a fullscreen event above, and Alt+Space as a menu confirm below; gameplay reads every bound key.
            if (!port.typing && !keysAfterChat) {
                for (int player = 0; player < Players(); player++) {
                    if (deviceOwner.KeyboardControls(player)) {
                        pads[player] |= ReadKeyboard(keys, player);
                    } else if (inputDevices[player] == "auto") {
                        // In automatic mode an unclaimed keyboard may still coin in (MAME behavior). Explicitly
                        // selected gamepad players never receive keyboard inputs.
                        pads[player] |= ReadKeyboard(keys, player) & kCoin;
                    }
                }
                port.service = keys[SDL_SCANCODE_9] && !KeyBound(SDL_SCANCODE_9);
            }
            bool hurry = multi && keys[SDL_SCANCODE_F] && !KeyBound(SDL_SCANCODE_F);
            // (the camera moved by the arrows with Left Shift held, and by each gamepad's d-pad or stick with its click held)
            if (!port.menu.IsOpen()) {
                int across = 0, down = 0;
                if (KeyZoomHeld(keys) && !(SDL_GetModState() & SDL_KMOD_ALT)) {
                    across += keys[SDL_SCANCODE_RIGHT] - keys[SDL_SCANCODE_LEFT];
                    down += keys[SDL_SCANCODE_DOWN] - keys[SDL_SCANCODE_UP];
                }
                for (SDL_Gamepad *gp : gamepads) {
                    if (ZoomHeld(gp)) {
                        const int x = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
                        const int right = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > kDead;
                        const int left = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -kDead;
                        const int lower = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > kDead;
                        const int higher = SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -kDead;
                        across += right - left;
                        down += lower - higher;
                        // (the click was the camera's, not the menu's, once it has been moved with it)
                        if (right || left || lower || higher) {
                            stickWaiting = false;
                        }
                    }
                }
                port.zoom.Pan(std::clamp(across, -1, 1), std::clamp(down, -1, 1));
            }
            pads[0] |= touch.Read(port.menu.IsOpen());
            bool trigger = false, both = false;
            const bool stepOnTrigger = !PadInputBound(g_bindings, Table(), {-1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER});
            for (SDL_Gamepad *gp : gamepads) {
                const int player = deviceOwner.PlayerOf(GamepadId(gp));
                if (player >= 0) {
                    pads[player] |= ReadGamepad(gp, player);
                    const bool left = stepOnTrigger && SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > kDead;
                    trigger = trigger || left;
                    hurry = hurry || (multi && left);
                    // (while the game runs, the left trigger is its player's Tag: kTag; in a Multi game run, fast forward)
                    if (left && !port.paused && !multi) {
                        pads[player] |= kTag;
                    }
                } else {
                    // An unclaimed pad can still insert a coin before anyone presses START. BACK is COIN1 while
                    // P1 is free, COIN2 once it is taken; the pad does not get to choose which player it joins.
                    const int coinPlayer = deviceOwner.CoinPlayer(GamepadId(gp), Players());
                    if (coinPlayer >= 0) {
                        pads[coinPlayer] |= ReadGamepad(gp, coinPlayer) & kCoin;
                    }
                }
                // The menu works from any pad, assigned or not.
                both = both || (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START) &&
                                SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK));
            }
            // The left trigger goes on by one frame (held: frame after frame, after a moment), once the game
            // has been stopped: it does not stop it, so a touch of it while playing does nothing
            port.hurry = hurry && !port.menu.IsOpen();
            triggerHeld = trigger && port.paused ? triggerHeld + 1 : 0;
            if (!port.menu.IsOpen() && (triggerHeld == 1 || (triggerHeld > 24 && triggerHeld % 4 == 0))) {
                port.Key('o');
            }
            uint16_t all = 0;
            for (const uint16_t one : pads) {
                all |= one;
            }
            uint16_t pressed = all & ~previousPad;
            previousPad = all;
            // Start and Select held together open and close the menu, whatever they are bound to (the second
            // of them to go down is not also a press in the menu; neither reaches the game until let go)
            if (both && !bothHeld) {
                toggleMenu();
                pressed = 0;
                heldAtClose = previousPad;
            }
            bothHeld = both;
            // The menu's buttons are the same whatever the game's are set to: the arrows, the d-pad and the
            // left stick (and the game's own directions); Space, Enter and A choose; Backspace and B go back
            unsigned menuNow = 0;
            const bool sharedDialogOpen = IsSharedOptionsDialogOpen();
            menuNow |= (previousPad & kUp) || (!sharedDialogOpen && keys[SDL_SCANCODE_UP]) ? recomp::kMenuUp : 0;
            menuNow |= (previousPad & kDown) || (!sharedDialogOpen && keys[SDL_SCANCODE_DOWN]) ? recomp::kMenuDown : 0;
            menuNow |= (previousPad & kLeft) || (!sharedDialogOpen && keys[SDL_SCANCODE_LEFT]) ? recomp::kMenuLeft : 0;
            menuNow |= (previousPad & kRight) || (!sharedDialogOpen && keys[SDL_SCANCODE_RIGHT]) ? recomp::kMenuRight : 0;
            menuNow |= !sharedDialogOpen && (keys[SDL_SCANCODE_SPACE] ||
                          (keys[SDL_SCANCODE_RETURN] && !(SDL_GetModState() & SDL_KMOD_ALT))) ? recomp::kMenuConfirm : 0;
            menuNow |= !sharedDialogOpen && keys[SDL_SCANCODE_BACKSPACE] ? recomp::kMenuBack : 0;
            for (SDL_Gamepad *gp : gamepads) {
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_UP) ? recomp::kMenuUp : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_DOWN) ? recomp::kMenuDown : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_LEFT) ? recomp::kMenuLeft : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) ? recomp::kMenuRight : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_SOUTH) ? recomp::kMenuConfirm : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_EAST) ? recomp::kMenuBack : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) ? (1u << 10) : 0;
                menuNow |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) ? (1u << 11) : 0;
            }
            menuNow |= touch.Menu();
            unsigned menuPressed = menuRepeat.Step(menuNow);
            if (both) {
                menuPressed = 0;
            }
            if (IsSharedOptionsDialogOpen()) {
                if (!sharedCaptureWasActive && !port::IsSharedOptionsCapturing()) {
                    if (menuPressed & recomp::kMenuUp) port::HandleSharedOptionsInput(SharedOptionsInput::Up);
                    if (menuPressed & recomp::kMenuDown) port::HandleSharedOptionsInput(SharedOptionsInput::Down);
                    if (menuPressed & recomp::kMenuLeft) port::HandleSharedOptionsInput(SharedOptionsInput::Left);
                    if (menuPressed & recomp::kMenuRight) port::HandleSharedOptionsInput(SharedOptionsInput::Right);
                    if (menuPressed & recomp::kMenuConfirm) port::HandleSharedOptionsInput(SharedOptionsInput::Confirm);
                    if (menuPressed & recomp::kMenuBack) port::HandleSharedOptionsInput(SharedOptionsInput::Back);
                    if (menuPressed & (1u << 10)) port::HandleSharedOptionsInput(SharedOptionsInput::PreviousTab);
                    if (menuPressed & (1u << 11)) port::HandleSharedOptionsInput(SharedOptionsInput::NextTab);
                }
            } else if (port.menu.IsOpen()) {
                auto handleMenuAction = [&](Menu::Action action) {
                    if (action == Menu::Action::ToggleFullscreen) {
                        SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
                        port.menu.SetFullscreen((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0);
                        port.menu.RefreshControls();
                        menuDirty = true;
                        return;
                    }
                    if (action != Menu::Action::None) {
                        port.MenuAct(action);
                        menuDirty = true;
                    }
                };
                if (menuPressed) {
                    handleMenuAction(port.menu.Press(menuPressed));
                }
                handleMenuAction(port.menu.ConsumeMouseAction());
                if (port.menu.EepromGameOptionsDirty()) {
                    port.ApplyEepromGameOptionsFromMenu();
                    menuDirty = true;
                }
                if (pressed || menuPressed) {
                    menuDirty = true;
                }
                // keep status/savestates info reasonably fresh while open
                port.menu.SetFullscreen((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0);
                port.menu.SetShaderStatus(port.ShaderStatus().empty() ? port.shaderStatus : port.ShaderStatus());
                if (!port.menu.IsOpen()) {
                    heldAtClose = previousPad;
                    setMenuCursor(false);
                }
            } else if (port.leaving) {
                // (online, Esc's overlay: the host's mode, this player's fighters, leaving: Port::OnlineMenu; this side's
                // player stands still meanwhile)
                if (menuPressed) {
                    port.OnlineMenu(menuPressed);
                }
                heldAtClose = previousPad;
            }
            heldAtClose &= previousPad;
            for (int player = 0; player < Machine::kMaxPlayers; player++) {
                port.pad[player] = pads[player] & ~heldAtClose;
            }
        }

        // The window takes the picture's shape again when that changes (widescreen, or the Display page's
        // shape), and its size when the Display page's size does: a window only, not full screen or maximized
        {
            static int shownColumns = columns, shownSize = scale;
            static Shape shownShape = DisplayShape();
            static bool shownTurned = Turned();
            const int now = port.FramedColumns() ? port.FramedColumns()
                            : TheGame().widestPicture ? std::clamp(TheGame().widestPicture(), +Video::kWidth, +Video::kMaxWidth)
                            : std::max(columns, std::clamp(port.ShownWidth(), +Video::kWidth, +Video::kMaxWidth));
            const int size = port.opt.scale > 0 ? port.opt.scale : WindowSize();
            if (now != shownColumns || DisplayShape() != shownShape || size != shownSize || Turned() != shownTurned) {
                if (!(SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) {
                    int windowWidth = 0, windowHeight = 0;
                    SDL_GetWindowSize(window, &windowWidth, &windowHeight);
                    if (size != shownSize || Turned() != shownTurned) {
                        windowHeight = windowTall(size);
                    }
                    SDL_SetWindowSize(window, static_cast<int>(std::lround(windowHeight * windowShape(now))), windowHeight);
                }
                shownColumns = now;
                shownShape = DisplayShape();
                shownSize = size;
                shownTurned = Turned();
            }
        }
        followShader();
        const bool decoupledPresent = (std::string(GAME_ROM_SET) == "rungun2") &&
                                      (FeatureValue("rng2_present_fps") != 0 ||
                                       (FeatureValue("rng2_rife_interp") != 0 && FeatureValue("gx4_dip_screens") == 1));
        presenter.SetVsync(FeatureOn("display_vsync") && !decoupledPresent); // (decoupled 60/90/120/144 FPS paces via displayPeriod without blocking Tick)
        if (port.quit) {
            break;
        }
        // The picture in the window as the Display page says (present.h)
        int width = 0, height = 0;
        presenter.Size(width, height);
        presenter.SetScaling(DisplayScaling());
        // (a vertical game's picture turned upright: as many columns as the board's lines, as many rows as its columns;
        // the menu stays as it is, over the turned picture in its middle: Port::MenuPicture)
        const bool turned = Turned();
        // (a framed picture, Port::Framed: in the shape of its columns)
        const int shapeColumns = port.FramedColumns() ? port.FramedColumns() : port.ShownWidth();
        const SDL_FRect where = turned ? FitPicture(width, height, Video::kHeight, port.ShownWidth(), DisplayShape(), DisplayScaling())
                                       : FitPicture(width, height, shapeColumns, Video::kHeight, DisplayShape(), DisplayScaling());
        const SDL_FRect menuWhere = turned ? FitPicture(width, height, port.ShownWidth(), Video::kHeight, DisplayShape(), DisplayScaling()) : where;
        currentMenuWhere = menuWhere;
        touch.Layout(width, height, where);
        int touchWidth = 0, touchHeight = 0;
        if (touch.TakePicture(touchPicture, touchWidth, touchHeight)) {
            presenter.SetOverlay(touchPicture.empty() ? nullptr : touchPicture.data(), touchWidth, touchHeight);
        }

        if (port.menu.IsOpen()) {
            // The game's picture as it was, with the menu over it (always redraw for hover/focus/mouse updates).
            menuPicture = menuBase;
            port.menu.SetFullscreen((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0);
            port.menu.SetShaderStatus(port.ShaderStatus().empty() ? port.shaderStatus : port.ShaderStatus());
            port.menu.Draw(menuPicture.data(), static_cast<int>(menuWidth), static_cast<int>(menuHeight));
            menuDirty = false;
            // (not through a shader: the menu is drawn three times the board's size, and is not the game's picture)
            presenter.Show(menuPicture.data(), static_cast<int>(menuWidth), static_cast<int>(menuHeight), menuWhere, nullptr, false);
            SDL_Delay(8);
            nextFrame = SDL_GetTicksNS();
            nextPresent = nextFrame;
            continue;
        }

        // (the game's time to the screen's: under 1 slowed, over 1 faster than the board)
        const auto rate = port.menu.GameRate();
        const double pace = port.paused ? 1.0 : static_cast<double>(rate.frames) / rate.ticks;
        const uint64_t frameStartNs = SDL_GetTicksNS();
        const auto tickT0 = std::chrono::steady_clock::now();
        const bool ran = port.Tick();
        if (presentLog) {
            tickTimesMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tickT0).count());
        }

        if (audio) {
            const float vol = port.menu.muted ? 0.0f : (port.menu.volume / 100.0f);
            SDL_SetAudioStreamGain(audio, audioLog ? 0.0f : vol);
        }
        std::vector<int16_t> &made = port.machine->audio;
        if (audio && ran && !made.empty()) {
            // The game makes sound at its own pace and the sound device takes it at its own, and the two
            // clocks never quite agree. So the sound is played a touch faster when it is piling up and a
            // touch slower when it is running out (a fraction of a percent, far too little to hear), which
            // keeps a frame or two of it waiting: no gaps, no growing delay.
            // (Slowed, the sound is played slower by as much; faster, faster.)
            double waiting = SDL_GetAudioStreamQueued(audio) / (4.0 * audioRate) / pace;
            // (When much more than that is waiting (the game caught up after being held up, say) what waits
            // is thrown away: a click once, rather than sound that stays late for the seconds it would take
            // to play it off.)
            if (waiting > kAudioMost) {
                SDL_ClearAudioStream(audio);
                waiting = 0;
                audioDropped++;
            }
            const double ratio = (1.0 + std::clamp((waiting - kAudioWaiting) * 0.5, -0.02, 0.02)) * pace;
            SDL_SetAudioStreamFrequencyRatio(audio, static_cast<float>(ratio));
            audioLeast = std::min(audioLeast, waiting);
            if (audioLog && port.frame % 60 == 0) {
                fprintf(stderr, "audio: frame %llu, %.0f ms waiting (least %.0f), ratio %.4f, thrown away %d times\n",
                        static_cast<unsigned long long>(port.frame), waiting * 1000, audioLeast * 1000, ratio, audioDropped);
                audioLeast = 1;
            }
            SDL_PutAudioStreamData(audio, made.data(), static_cast<int>(made.size() * sizeof(int16_t)));
        }
        made.clear();
        if (ran && port.soundtrackOn && port.soundtrack.Any()) {
            // (fed as the game's sound is: the game's time's worth each frame, kept a frame or two ahead of the device)
            port.soundtrack.Make(port.machine->soundtrack.state, !FastForward() && !port.hurry, musicMade);
            if (!musicMade.empty()) {
                const int rate = port.soundtrack.Rate();
                if (!music) {
                    musicSpec.freq = rate;
                    music = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &musicSpec, nullptr, nullptr);
                    if (music) {
                        SDL_ResumeAudioStreamDevice(music);
                    } else {
                        fprintf(stderr, "Audio (soundtrack): %s\n", SDL_GetError());
                    }
                } else if (rate != musicSpec.freq) {
                    musicSpec.freq = rate;
                    SDL_SetAudioStreamFormat(music, &musicSpec, nullptr);
                }
            }
            if (music && !musicMade.empty()) {
                const float musicVol = port.menu.muted ? 0.0f : (port.menu.volume / 100.0f);
                SDL_SetAudioStreamGain(music, audioLog ? 0.0f : musicVol);
                double waiting = SDL_GetAudioStreamQueued(music) / (8.0 * musicSpec.freq) / pace;
                if (waiting > kAudioMost) {
                    SDL_ClearAudioStream(music);
                    waiting = 0;
                }
                const double ratio = (1.0 + std::clamp((waiting - kAudioWaiting) * 0.5, -0.02, 0.02)) * pace;
                SDL_SetAudioStreamFrequencyRatio(music, static_cast<float>(ratio));
                SDL_PutAudioStreamData(music, musicMade.data(), static_cast<int>(musicMade.size() * sizeof(float)));
            }
        }

        // F1 (see `smoothPresentWanted`): present on the display's cadence inside this board
        // frame, on the emulation's own deadline. Only at the board's own pace, never while
        // fast-forwarding or unthrottled (there the old pacing below is the whole story)
        const bool smooth = smoothPresentWanted() && ran && pace == 1.0 && !port.opt.unthrottled && !FastForward();
#ifdef RG_RIFE_ENABLED
        const bool rifeMidWanted = [&]() {
            if (const char *env = getenv("CPS2RECOMP_RG_RIFE_MID")) {
                return strcmp(env, "0") != 0;
            }
            if (std::string(GAME_ROM_SET) == "rungun2") {
                return FeatureValue("rng2_rife_interp") != 0 && FeatureValue("gx4_dip_screens") == 1;
            }
            return std::string(GAME_ROM_SET) == "rungun" && FeatureValue("rg_rife_mid") != 0;
        }();
        if (rifeMidWanted && rifeWanted() && !rifeTried) {
            // (log the effective configuration once, so a session shows exactly what was on)
            fprintf(stderr, "RG_RIFE config gpu_interp=1 smooth=%d mid=1 vsync=%d\n", smooth ? 1 : 0, presenter.Vsync() ? 1 : 0);
        }
#else
        const bool rifeMidWanted = false;
#endif
        auto targetDisplayPeriodNs = [&]() -> uint64_t {
            if (std::string(GAME_ROM_SET) == "rungun2") {
                static const double kFpsTargets[] = {0.0, 60.0, 90.0, 120.0, 144.0};
                const int sel = std::clamp(FeatureValue("rng2_present_fps"), 0, 4);
                if (sel > 0) return static_cast<uint64_t>(std::llround(1e9 / kFpsTargets[sel]));
            }
            return DisplayPeriodNs(window);
        };
        const uint64_t displayPeriod = smooth ? targetDisplayPeriodNs() : 0;
        const uint64_t frameDeadline = nextFrame + static_cast<uint64_t>(kFrameNs);
        if (smooth && displayPeriod && !presenter.Vsync() && !decoupledPresent) {
            // (with vsync off, shown as soon as made: held to the next display beat instead, so
            // successive pictures are not submitted at a phase that drifts against the panel's)
            const uint64_t now = SDL_GetTicksNS();
            if (nextPresent > now && nextPresent < frameDeadline) {
                SDL_DelayPrecise(nextPresent - now);
            }
        }
        // (what a repeat presentation further down would show: the picture just made, as it is)
        const uint32_t *repeatPixels = nullptr;
        int repeatWidth = 0, repeatHeight = 0;
        bool repeatZoomed = false;
        bool repeatCanSynth = false; // (F2: only the plain picture, court swapped between frames)
        Zoomed repeatZoom;

        // (zoomed: the part of the picture the camera looks at, the readout's panels as they are)
        Zoomed zoomed;
        // (--video gpu: the game's picture drawn on the GPU from the native records, with the readouts over it, when the
        // presenter draws with SDL_GPU and the GPU can draw the frame: gpu_picture.h; else the CPU's picture)
        bool drawn = false;
        if (port.gpuWanted && presenter.UsesGpu() && !presenter.Shaded() && !turned && !port.FramedColumns()) {
            if (port.gpuPicture.Device() != presenter.Device()) {
                port.gpuPicture.Close();
                for (auto &g : port.guestPictures) {
                    g.picture->Close();
                }
                std::string gpuError;
                bool guestsOpen = true;
                for (auto &g : port.guestPictures) {
                    guestsOpen = guestsOpen && g.picture->Open(presenter.Device(), g.roms->graphics.data(), g.roms->graphics.size(), gpuError);
                }
                if (!guestsOpen ||
                    !port.gpuPicture.Open(presenter.Device(), port.roms.graphics.data(), port.roms.graphics.size(), gpuError) ||
                    (!port.extraRoms.graphics.empty() &&
                     !port.gpuPicture.SetExtraGraphics(port.extraRoms.graphics.data(), port.extraRoms.graphics.size(), gpuError))) {
                    fprintf(stderr, "--video gpu: %s; the CPU's picture is shown\n", gpuError.c_str());
                    port.gpuWanted = false;
                }
            }
            // (not with the panel drawn apart, which the GPU's picture does not do: zoom.h, by distance)
            if (port.gpuWanted && port.gpuPicture.CanDrawKept() && port.gpuPicture.KeptWidth() == port.ShownWidth() &&
                !cps2recomp::PictureMade() && !port.zoom.KeepsPanel()) {
                static std::vector<uint32_t> readouts;
                const bool isZoomed = port.Windowed(readouts, zoomed, true);
                drawn = presenter.ShowDrawn(
                    [&](SDL_GPUCommandBuffer *commands) { return port.gpuPicture.DrawKept(commands, readouts.data(), isZoomed); },
                    port.ShownWidth(), Video::kHeight, where, isZoomed ? &zoomed : nullptr);
            }
        }
        if (!drawn && turned) {
            // (the camera's zoom is a fighting game's: not with the picture turned)
            port.Windowed(shown, zoomed);
            TurnPicture(shown.data(), port.ShownWidth(), upright);
            presenter.Show(upright.data(), Video::kHeight, port.ShownWidth(), where, nullptr);
            repeatPixels = upright.data();
            repeatWidth = Video::kHeight;
            repeatHeight = port.ShownWidth();
        } else if (!drawn) {
            const bool isZoomed = port.Windowed(shown, zoomed);
            if (zoomed.columns) {
                presenter.Show(shown.data(), zoomed.width, zoomed.height, where, nullptr); // (framed: Port::Framed)
                repeatPixels = shown.data();
                repeatWidth = zoomed.width;
                repeatHeight = zoomed.height;
            } else {
                bool morphShown = false;
                const uint32_t *presentedPixels = nullptr;
#ifdef RG_RIFE_ENABLED
                if (rifeMidWanted && rifeWanted() && !isZoomed && !port.paused && smooth) {
                    // (continuous mode, async pipeline: at this first presentation, show the morph
                    // of the previous pair (prevprev->prev) whose inference the worker ran overlapped
                    // with this frame's Tick, then post the new pair (prev->curr) for the next beam.
                    // Uniform morphs at full speed even with every FX on; the price is one extra
                    // frame of presentation latency (the morph shown is centred 1.5 frames back))
                    if (!rifeTried) {
                        rifeTried = true;
                        rifeInterp = std::make_unique<RifeInterp>();
                        const std::string modelDir = RifeModelDir();
                        rifeReady = rifeInterp->Init(modelDir);
                        fprintf(stderr, "RG_RIFE %s (%s)\n", rifeReady ? "model loaded" : "model load failed, CPU fallback",
                                modelDir.c_str());
                        if (rifeReady) {
                            rifeWorker = std::thread([&]() {
                                for (;;) {
                                    {
                                        std::unique_lock<std::mutex> lk(rifeJobMutex);
                                        rifeJobCv.wait(lk, [&]() { return rifeJobStop || rifeJobBusy; });
                                        if (rifeJobStop) {
                                            return;
                                        }
                                    }
                                    const auto jobT0 = std::chrono::steady_clock::now();
                                    const bool ok = rifeInterp->Infer(rifeJobIn0.data(), rifeJobIn1.data(), 0.5f,
                                                                      rifeJobW, rifeJobH, rifeMorphPicture.data());
                                    if (ok && !rifeJobMask.empty() &&
                                        rifeJobMask.size() == static_cast<size_t>(rifeJobW) * rifeJobH) {
                                        // (HUD text stays crisp: RIFE blurs/ghosts the 1UP>/2UP>/CPU/ROUND text when a
                                        // sprite moves near it or the indicator changes; take those pixels from the
                                        // real frame A instead of the interpolated one)
                                        const size_t n = rifeJobMask.size();
                                        for (size_t i = 0; i < n; ++i)
                                            if (rifeJobMask[i]) rifeMorphPicture[i] = rifeJobIn0[i] | 0xFF000000u;
                                    }
                                    const double tookMs = std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - jobT0).count();
                                    {
                                        std::lock_guard<std::mutex> lk(rifeJobMutex);
                                        rifeJobMs = tookMs;
                                        rifeJobOk = ok;
                                        rifeJobBusy = false;
                                        if (rifeJobDiscard) {
                                            rifeJobDiscard = false;
                                            rifeJobIsReady = false;
                                        } else {
                                            rifeJobIsReady = true;
                                        }
                                    }
                                    rifeJobCv.notify_all();
                                }
                            });
                            rifeWorkerStarted = true;
                        }
                    }
                    const size_t picCount = static_cast<size_t>(port.ShownWidth()) * Video::kHeight;
                    const bool isRng2 = std::string(GAME_ROM_SET) == "rungun2";
                    if (isRng2 && rifeReady && rifeWorkerStarted && shown.size() == picCount) {
                        auto frameMad = [&](const std::vector<uint32_t> &aVec, const std::vector<uint32_t> &bVec) -> double {
                            double mad = 0.0;
                            for (size_t i = 0; i < picCount; ++i) {
                                const uint32_t a = aVec[i], b = bVec[i];
                                mad += std::abs(static_cast<int>(a & 0xFF) - static_cast<int>(b & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF));
                            }
                            return mad / (static_cast<double>(picCount) * 3.0);
                        };
                        auto currHudMask = [&]() -> std::vector<uint8_t> {
                            if (port.machine && port.machine->Gx4HudMask().size() == picCount) {
                                const std::vector<uint8_t> &hm = port.machine->Gx4HudMask();
                                return std::vector<uint8_t>(hm.begin(), hm.end());
                            }
                            return {};
                        };
                        if (rng2HeldCurr.size() != picCount) {
                            rng2HeldCurr.assign(shown.begin(), shown.end());
                            rng2HeldMask = currHudMask();
                        } else {
                            const double mad = frameMad(rng2HeldCurr, shown);
                            if (mad >= 0.25) {
                                // New real frame B arrived: show held A first, and launch RIFE(A, B) for the next tick.
                                rng2LastRealShown = std::move(rng2HeldCurr);
                                rng2LastRealMask = std::move(rng2HeldMask);
                                rng2HeldCurr.assign(shown.begin(), shown.end());
                                rng2HeldMask = currHudMask();
                                presenter.Show(rng2LastRealShown.data(), port.ShownWidth(), Video::kHeight, where, nullptr);
                                presentedPixels = rng2LastRealShown.data();
                                morphShown = true;
                                bool canPost = false;
                                {
                                    std::lock_guard<std::mutex> lk(rifeJobMutex);
                                    if (rifeJobIsReady) {
                                        rifeJobIsReady = false;
                                    } else if (rifeJobBusy) {
                                        rifeJobDiscard = true;
                                        rifeLateSkip++;
                                    }
                                    canPost = !rifeJobBusy;
                                }
                                if (mad > 55.0) {
                                    rifeCut++;
                                } else if (canPost) {
                                    std::lock_guard<std::mutex> lk(rifeJobMutex);
                                    if (!rifeJobBusy && !rifeJobIsReady) {
                                        rifeJobIn0 = rng2LastRealShown;
                                        rifeJobIn1 = rng2HeldCurr;
                                        rifeMorphPicture.assign(picCount, 0xFF000000u);
                                        rifeJobW = port.ShownWidth();
                                        rifeJobH = Video::kHeight;
                                        // (HUD mask of frame A (rifeJobIn0), dilated 1 px so glyph edges stay crisp;
                                        // A's own mask, so the pixels copied are the HUD at their own positions)
                                        rifeJobMask.clear();
                                        if (rng2LastRealMask.size() == picCount) {
                                            const std::vector<uint8_t> &hm = rng2LastRealMask;
                                            rifeJobMask.assign(hm.begin(), hm.end());
                                            for (int yy = 0; yy < Video::kHeight; ++yy) {
                                                for (int xx = 0; xx < rifeJobW; ++xx) {
                                                    if (!hm[static_cast<size_t>(yy) * rifeJobW + xx]) continue;
                                                    for (int dy = -1; dy <= 1; ++dy) {
                                                        const int ny = yy + dy;
                                                        if (ny < 0 || ny >= Video::kHeight) continue;
                                                        for (int dx = -1; dx <= 1; ++dx) {
                                                            const int nx = xx + dx;
                                                            if (nx < 0 || nx >= rifeJobW) continue;
                                                            rifeJobMask[static_cast<size_t>(ny) * rifeJobW + nx] = 1;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                        rifeJobDiscard = false;
                                        rifeJobOk = false;
                                        rifeJobIsReady = false;
                                        rifeJobBusy = true;
                                        rifeReq++;
                                        rifeJobCv.notify_one();
                                    }
                                }
                            } else {
                                // Duplicate vblank (B'): wait briefly if RIFE(A, B) is almost done (~7 ms vs 16.9 ms budget),
                                // then show M(A, B) in strict chronological order A -> M(A,B) -> B.
                                bool haveMorph = false;
                                {
                                    std::unique_lock<std::mutex> lk(rifeJobMutex);
                                    if (rifeJobBusy) {
                                        rifeJobCv.wait_for(lk, std::chrono::milliseconds(10), [&]() { return !rifeJobBusy; });
                                    }
                                    if (rifeJobIsReady) {
                                        rifeJobIsReady = false;
                                        rifeTimesMs.push_back(rifeJobMs);
                                        if (rifeJobOk) haveMorph = true;
                                        else rifeFail++;
                                    } else if (rifeJobBusy) {
                                        rifeLateSkip++;
                                    }
                                }
                                if (haveMorph) {
                                    presenter.Show(rifeMorphPicture.data(), port.ShownWidth(), Video::kHeight, where, nullptr);
                                    presentedPixels = rifeMorphPicture.data();
                                    morphShown = true;
                                    rifeDone++;
                                    if (rifeInterp->UsingVulkan()) rifeGpu++;
                                    else rifeCpu++;
                                    rifePresented++;
                                    rifeMidPresented++;
                                }
                            }
                        }
                    } else if (rifeReady && rifeWorkerStarted && shown.size() == picCount) {
                        bool haveMorph = false;
                        bool canPost = false;
                        {
                            std::lock_guard<std::mutex> lk(rifeJobMutex);
                            if (rifeJobIsReady) {
                                rifeJobIsReady = false;
                                rifeTimesMs.push_back(rifeJobMs);
                                if (rifeJobOk) {
                                    haveMorph = true;
                                } else {
                                    rifeFail++;
                                }
                            } else if (rifeJobBusy) {
                                // In RnG2, Tick() takes ~3 ms while Vulkan RIFE takes ~6.8 ms:
                                // let the in-flight job finish instead of discarding it, unless a
                                // non-rungun2 path relies on single-frame discard.
                                if (std::string(GAME_ROM_SET) != "rungun2") {
                                    rifeJobDiscard = true;
                                    rifeLateSkip++;
                                }
                            }
                            canPost = !rifeJobBusy;
                        }
                        if (haveMorph) {
                            presenter.Show(rifeMorphPicture.data(), port.ShownWidth(), Video::kHeight, where, nullptr);
                            presentedPixels = rifeMorphPicture.data();
                            morphShown = true;
                            rifeDone++;
                            if (rifeInterp->UsingVulkan()) {
                                rifeGpu++;
                            } else {
                                rifeCpu++;
                            }
                            rifePresented++;
                            rifeMidPresented++;
                        }
                        if (canPost && prevRealPicture.size() == picCount) {
                            double mad = 0.0;
                            for (size_t i = 0; i < picCount; ++i) {
                                const uint32_t a = prevRealPicture[i], b = shown[i];
                                mad += std::abs(static_cast<int>(a & 0xFF) - static_cast<int>(b & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF));
                            }
                            mad /= static_cast<double>(picCount) * 3.0;
                            if (mad > 55.0) {
                                rifeCut++;
                            } else if (std::string(GAME_ROM_SET) == "rungun2" && mad < 0.25) {
                                // Duplicate vblank (30 Hz game update inside 59.185 Hz): skip redundant inference.
                            } else {
                                std::lock_guard<std::mutex> lk(rifeJobMutex);
                                if (!rifeJobBusy && !rifeJobIsReady) {
                                    rifeJobIn0 = prevRealPicture;
                                    rifeJobIn1.assign(shown.begin(), shown.end());
                                    rifeMorphPicture.assign(picCount, 0xFF000000u);
                                    rifeJobMask.clear();
                                    rifeJobW = port.ShownWidth();
                                    rifeJobH = Video::kHeight;
                                    rifeJobDiscard = false;
                                    rifeJobOk = false;
                                    rifeJobIsReady = false;
                                    rifeJobBusy = true;
                                    rifeReq++;
                                    rifeJobCv.notify_one();
                                }
                            }
                        }
                    } else if (!rifeReady && shown.size() == picCount) {
                        rifeReq++;
                        rifeFail++;
                    }
                    prevRealPicture.assign(shown.begin(), shown.end());
                }
#endif
                if (!morphShown) {
                    presenter.Show(shown.data(), port.ShownWidth(), Video::kHeight, where, isZoomed ? &zoomed : nullptr);
                    presentedPixels = shown.data();
                }
                repeatPixels = presentedPixels ? presentedPixels : shown.data();
                repeatWidth = port.ShownWidth();
                repeatHeight = Video::kHeight;
                repeatZoomed = isZoomed;
                repeatZoom = zoomed;
                repeatCanSynth = !isZoomed && !port.paused;
            }
        }
        // (drawn on the GPU above: no repeat in F1, its kept frame is drawn again by a later phase)
        presentsSeen++;
        {
            static bool layersDumped = false;
            const char *dumpAt = getenv("CPS2RECOMP_RG_DUMP_LAYERS");
            if (!layersDumped && dumpAt && repeatCanSynth && port.frame == static_cast<uint64_t>(atoll(dumpAt))) {
                layersDumped = true;
                const auto &lay = port.machine->rungunLayers;
                if (FILE *raw = fopen("rg_ttl_pens.raw", "wb")) {
                    fwrite(lay.ttlPens.data(), 2, lay.ttlPens.size(), raw);
                    fclose(raw);
                }
                if (FILE *raw = fopen("rg_spr_pens.raw", "wb")) {
                    fwrite(lay.spritePens.data(), 2, lay.spritePens.size(), raw);
                    fclose(raw);
                }
                if (FILE *raw = fopen("rg_roz_pens.raw", "wb")) {
                    fwrite(lay.rozPens.data(), 2, lay.rozPens.size(), raw);
                    fclose(raw);
                }
                if (FILE *raw = fopen("rg_line_ram.raw", "wb")) {
                    const auto &lineRam = port.machine->RungunLineRam();
                    fwrite(lineRam.data(), 1, lineRam.size(), raw);
                    fclose(raw);
                }
                if (FILE *raw = fopen("rg_roz_ctrl.raw", "wb")) {
                    fwrite(port.machine->RungunRozCtrl(), 2, 16, raw);
                    fclose(raw);
                }
                fprintf(stderr, "RG_DUMP_LAYERS width=%d height=%d\n", lay.width, lay.height);
            }
        }
        bool synth0Ok = false;
        if (synthCheck && repeatCanSynth) {
            const auto synthT0 = std::chrono::steady_clock::now();
            synth0Ok = port.machine->SynthesizeRozFrame(0.0, synthCheckPicture);
            if (presentLog) {
                synthTimesMs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - synthT0).count());
            }
        }
        if (synthCheck && repeatCanSynth && !synth0Ok) {
            static bool synth0Declined = false;
            if (!synth0Declined) {
                synth0Declined = true;
                fprintf(stderr, "RG_SYNTH0 declined at width %d (fx effects %d)\n", repeatWidth,
                        port.machine->rungunFx.cfg.AnyEffect() ? 1 : 0);
            }
        } else if (synthCheck && repeatCanSynth) {
            // (F2 check: the synthesis at the drawn frame's own instant is that picture)
            synth0Checks++;
            const uint32_t *drawnPicture = port.machine->Picture();
            const size_t count = std::min(synthCheckPicture.size(),
                                          static_cast<size_t>(repeatWidth) * static_cast<size_t>(repeatHeight));
            uint64_t diffHere = 0;
            for (size_t i = 0; i < count; ++i) {
                if (synthCheckPicture[i] != drawnPicture[i]) {
                    diffHere++;
                }
            }
            synth0Diff += diffHere;
            if (diffHere && synth0Diff == diffHere) {
                // (once: the first differing pair, as raw pixels, to see where they are)
                for (const char *which : {"rg_synth0.raw", "rg_drawn0.raw"}) {
                    if (FILE *raw = fopen(which, "wb")) {
                        const uint32_t *from = which[3] == 's' ? synthCheckPicture.data() : drawnPicture;
                        fwrite(from, 4, count, raw);
                        fclose(raw);
                    }
                }
                fprintf(stderr, "RG_SYNTH0 first diff: %llu pixels of %zu (width %d)\n",
                        static_cast<unsigned long long>(diffHere), count, repeatWidth);
            }
            if (synth0Checks == 1 && port.machine->SynthesizeRozFrame(0.5, synthCheckPicture)) {
                // (once: the mid-interval synthesis against the drawn picture, for continuity checks)
                if (FILE *raw = fopen("rg_synth05.raw", "wb")) {
                    fwrite(synthCheckPicture.data(), 4, count, raw);
                    fclose(raw);
                }
                if (FILE *raw = fopen("rg_drawnN.raw", "wb")) {
                    fwrite(drawnPicture, 4, count, raw);
                    fclose(raw);
                }
                // (and the whole transition as a picture sequence, for visual audit)
                for (double at : {0.0, 0.25, 0.5, 0.75, 1.0}) {
                    if (port.machine->SynthesizeRozFrame(at, synthCheckPicture)) {
                        char name[32];
                        snprintf(name, sizeof(name), "rg_seq_t%03d.png", static_cast<int>(at * 100));
                        WritePng(name, synthCheckPicture.data(), repeatWidth, repeatHeight);
                    }
                }
            }
        }
        if (smooth && displayPeriod && repeatPixels) {
            uint64_t now = SDL_GetTicksNS();
            phaseSum += phaseOf(now);
            phaseSamples++;
            if (nextPresent <= now) {
                // (the display beat kept, ahead of now: no burst of pictures to catch up with)
                nextPresent += ((now - nextPresent) / displayPeriod + 1) * displayPeriod;
            }
#ifdef RG_RIFE_ENABLED
            // (F8 experiment, feature rg_rife_mid or CPS2RECOMP_RG_RIFE_MID=1: one RIFE morph at this frame interval's
            // midpoint on every frame — not only on repeat beats — using the wait the pacing
            // already has; cut-detected intervals fall through to the normal repeat loop)
            if (repeatCanSynth && rifeWanted() && rifeMidWanted && getenv("CPS2RECOMP_RG_RIFE_MID_WAIT")) {
                if (!rifeTried) {
                    rifeTried = true;
                    rifeInterp = std::make_unique<RifeInterp>();
                    const std::string modelDir = RifeModelDir();
                    rifeReady = rifeInterp->Init(modelDir);
                    fprintf(stderr, "RG_RIFE %s (%s)\n", rifeReady ? "model loaded" : "model load failed, CPU fallback",
                            modelDir.c_str());
                }
                const uint64_t midTarget = frameDeadline - static_cast<uint64_t>(kFrameNs / 2);
                const uint64_t estNs = static_cast<uint64_t>(synthEstMs * 1e6);
                const uint64_t wake = midTarget > estNs ? midTarget - estNs : now;
                if (wake > now) {
                    SDL_DelayPrecise(wake - now);
                }
                now = SDL_GetTicksNS();
                if (now < frameDeadline) {
                    rifeReq++;
                    if (!rifeReady) {
                        rifeFail++;
                    } else if (!port.machine->SynthesizeRozFrame(1.0, synthNextPicture) ||
                               synthNextPicture.size() != static_cast<size_t>(repeatWidth) * static_cast<size_t>(repeatHeight)) {
                        rifeFail++;
                    } else {
                        const uint32_t *prevPic = port.machine->Picture();
                        double mad = 0.0;
                        const size_t picCount = synthNextPicture.size();
                        for (size_t i = 0; i < picCount; ++i) {
                            const uint32_t a = prevPic[i], b = synthNextPicture[i];
                            mad += std::abs(static_cast<int>(a & 0xFF) - static_cast<int>(b & 0xFF)) +
                                   std::abs(static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF)) +
                                   std::abs(static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF));
                        }
                        mad /= static_cast<double>(picCount) * 3.0;
                        if (mad > 55.0) {
                            rifeCut++;
                        } else {
                            synthPicture.assign(picCount, 0xFF000000u);
                            const auto inferT0 = std::chrono::steady_clock::now();
                            const bool ok = rifeInterp->Infer(prevPic, synthNextPicture.data(), 0.5f,
                                                              repeatWidth, repeatHeight, synthPicture.data());
                            const double tookMs = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - inferT0).count();
                            rifeTimesMs.push_back(tookMs);
                            synthEstMs = synthEstMs * 0.8 + tookMs * 0.2;
                            if (ok) {
                                rifeDone++;
                                if (rifeInterp->UsingVulkan()) {
                                    rifeGpu++;
                                } else {
                                    rifeCpu++;
                                }
                                presenter.Show(synthPicture.data(), repeatWidth, repeatHeight, where, nullptr);
                                rifePresented++;
                                presentsSeen++;
                                if (rifePresented == 1) {
                                    if (const char *dumpPath = getenv("CPS2RECOMP_RG_RIFE_DUMP")) {
                                        if (FILE *raw = fopen(dumpPath, "wb")) {
                                            fwrite(synthPicture.data(), sizeof(uint32_t), picCount, raw);
                                            fclose(raw);
                                        }
                                    }
                                }
                            } else {
                                rifeFail++;
                            }
                        }
                    }
                    now = SDL_GetTicksNS();
                }
            }
#endif
            const bool skip60FpsRepeats = (std::string(GAME_ROM_SET) == "rungun2") &&
                                          (FeatureValue("rng2_present_fps") == 1 ||
                                           (FeatureValue("rng2_present_fps") == 0 && rifeMidWanted));
            const uint64_t loopLimit = decoupledPresent && frameDeadline > 1500000ull ? frameDeadline - 1500000ull : frameDeadline;
            while (!skip60FpsRepeats && nextPresent < loopLimit) {
                // (start the synthesis one estimated duration before the beat, for the beat's
                // own phase, so the picture is shown on the beat and not after it)
                const uint64_t estNs = static_cast<uint64_t>(synthEstMs * 1e6);
                const uint64_t wake = nextPresent > estNs ? nextPresent - estNs : now;
                if (wake > now) {
                    SDL_DelayPrecise(wake - now);
                }
                now = SDL_GetTicksNS();
                if (now >= frameDeadline) {
                    break;
                }
                const double at = phaseOf(nextPresent);
                const uint32_t *showPixels = repeatPixels;
                bool synthOk = false;
                bool fromRife = false;
                if (repeatCanSynth && at > 0.02 && at < 0.999) {
                    const auto synthT0 = std::chrono::steady_clock::now();
#ifdef RG_RIFE_ENABLED
                    if (rifeWanted() && !rifeMidWanted) { // (in continuous mode the worker is the only Infer caller; repeat beats use the CPU synthesis)
                        rifeReq++;
                        if (!rifeTried) {
                            rifeTried = true;
                            rifeInterp = std::make_unique<RifeInterp>();
                            const std::string modelDir = RifeModelDir();
                            rifeReady = rifeInterp->Init(modelDir);
                            fprintf(stderr, "RG_RIFE %s (%s)\n", rifeReady ? "model loaded" : "model load failed, CPU fallback",
                                    modelDir.c_str());
                        }
                        if (!rifeReady) {
                            rifeFail++;
                        } else if (port.machine->SynthesizeRozFrame(1.0, synthNextPicture) &&
                            synthNextPicture.size() == static_cast<size_t>(repeatWidth) * static_cast<size_t>(repeatHeight)) {
                            // (scene-cut check: mean channel difference to the next frame; on a
                            // cut, the CPU synthesis (or the plain repeat) is the honest picture)
                            const uint32_t *prevPic = port.machine->Picture();
                            double mad = 0.0;
                            const size_t picCount = synthNextPicture.size();
                            for (size_t i = 0; i < picCount; ++i) {
                                const uint32_t a = prevPic[i], b = synthNextPicture[i];
                                mad += std::abs(static_cast<int>(a & 0xFF) - static_cast<int>(b & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF)) +
                                       std::abs(static_cast<int>((a >> 16) & 0xFF) - static_cast<int>((b >> 16) & 0xFF));
                            }
                            mad /= static_cast<double>(picCount) * 3.0;
                            if (mad > 55.0) {
                                rifeCut++;
                            } else {
                                synthPicture.assign(picCount, 0xFF000000u);
                                const auto inferT0 = std::chrono::steady_clock::now();
                                synthOk = rifeInterp->Infer(prevPic, synthNextPicture.data(), static_cast<float>(at),
                                                            repeatWidth, repeatHeight, synthPicture.data());
                                rifeTimesMs.push_back(std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - inferT0).count());
                                if (synthOk) {
                                    fromRife = true;
                                    rifeDone++;
                                    if (rifeInterp->UsingVulkan()) {
                                        rifeGpu++;
                                    } else {
                                        rifeCpu++;
                                    }
                                    if (rifeDone == 1) {
                                        if (const char *dumpPath = getenv("CPS2RECOMP_RG_RIFE_DUMP")) {
                                            if (FILE *raw = fopen(dumpPath, "wb")) {
                                                fwrite(synthPicture.data(), sizeof(uint32_t), picCount, raw);
                                                fclose(raw);
                                            }
                                        }
                                    }
                                } else {
                                    rifeFail++;
                                }
                            }
                        } else {
                            rifeFail++;
                        }
                    }
#endif
                    if (!synthOk) {
                        synthOk = port.machine->SynthesizeRozFrame(at, synthPicture) &&
                                  synthPicture.size() == static_cast<size_t>(repeatWidth) * static_cast<size_t>(repeatHeight);
                    }
                    const double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - synthT0).count();
                    synthEstMs = synthEstMs * 0.8 + tookMs * 0.2;
                    if (presentLog) {
                        synthTimesMs.push_back(tookMs);
                    }
                }
                if (synthOk) {
                    showPixels = synthPicture.data(); // (F2/F3: court and sprites moved, text as drawn)
                    synthDone++;
                }
                now = SDL_GetTicksNS();
                if (now < nextPresent && now < frameDeadline) {
                    SDL_DelayPrecise(nextPresent - now);
                    now = SDL_GetTicksNS();
                }
                presenter.Show(showPixels, repeatWidth, repeatHeight, where, repeatZoomed ? &repeatZoom : nullptr);
                if (fromRife) {
                    rifePresented++;
                }
                presentsSeen++;
                presentsRepeated++;
                phaseSum += phaseOf(now);
                phaseSamples++;
                nextPresent += displayPeriod;
                if (nextPresent <= now) {
                    nextPresent = now + displayPeriod;
                }
            }
        }
        if (ran) {
            framesPresented++;
            logWindowFrames++;
            if (presentLog && framesPresented % 300 == 0) {
                const uint64_t nowNs = SDL_GetTicksNS();
                const double elapsedS = std::max(0.001, (nowNs - logWindowStartNs) / 1e9);
                const double emulFps = logWindowFrames / elapsedS;
                const double presFps = (presentsSeen - logWindowPresentsBase) / elapsedS;
                const double rifeFps = (rifePresented - logWindowRifeBase) / elapsedS;
                logWindowStartNs = nowNs;
                logWindowFrames = 0;
                logWindowPresentsBase = presentsSeen;
                logWindowRifeBase = rifePresented;
                char tickStat[64], synthStat[64], rifeStat[64];
                statLine(tickTimesMs, tickStat, sizeof(tickStat));
                statLine(synthTimesMs, synthStat, sizeof(synthStat));
                statLine(rifeTimesMs, rifeStat, sizeof(rifeStat));
                fprintf(stderr, "RG_PRESENT emul_fps=%.2f present_fps=%.2f rife_fps=%.2f frames=%llu presents=%llu repeats=%llu avg_t=%.3f display_ms=%.3f synth=%llu synth0diff=%llu/%llu tick=%s synthms=%s rife=%llu rife_req=%llu rife_gpu=%llu rife_cpu=%llu rife_cut=%llu rife_fail=%llu rife_presented=%llu rife_mid=%llu rife_late=%llu rife_ms=%s\n",
                        emulFps, presFps, rifeFps,
                        static_cast<unsigned long long>(framesPresented), static_cast<unsigned long long>(presentsSeen),
                        static_cast<unsigned long long>(presentsRepeated), phaseSamples ? phaseSum / phaseSamples : 0.0,
                        displayPeriod ? displayPeriod / 1e6 : 0.0, static_cast<unsigned long long>(synthDone),
                        static_cast<unsigned long long>(synth0Diff), static_cast<unsigned long long>(synth0Checks),
                        tickStat, synthStat, static_cast<unsigned long long>(rifeDone),
                        static_cast<unsigned long long>(rifeReq), static_cast<unsigned long long>(rifeGpu),
                        static_cast<unsigned long long>(rifeCpu), static_cast<unsigned long long>(rifeCut),
                        static_cast<unsigned long long>(rifeFail), static_cast<unsigned long long>(rifePresented),
                        static_cast<unsigned long long>(rifeMidPresented), static_cast<unsigned long long>(rifeLateSkip), rifeStat);
                tickTimesMs.clear();
                synthTimesMs.clear();
            }
        }

        if (!port.opt.unthrottled && !FastForward()) {
            nextFrame += static_cast<uint64_t>(kFrameNs);
            const uint64_t now = SDL_GetTicksNS();
            if (nextFrame > now) {
                SDL_DelayPrecise(nextFrame - now);
            } else if (now - nextFrame > 100000000ull) {
                nextFrame = now; // (fell far behind: start counting again)
            }
        }
    }
#ifdef RG_RIFE_ENABLED
    if (rifeWorkerStarted) {
        {
            std::lock_guard<std::mutex> lk(rifeJobMutex);
            rifeJobStop = true;
        }
        rifeJobCv.notify_all();
        if (rifeWorker.joinable()) {
            rifeWorker.join();
        }
        rifeWorkerStarted = false;
    }
    if (rifeTried) {
        char rifeStat[64];
        statLine(rifeTimesMs, rifeStat, sizeof(rifeStat));
        fprintf(stderr, "RG_RIFE_SUMMARY backend=%s frames=%llu req=%llu gpu=%llu cpu=%llu cut=%llu fail=%llu presented=%llu mid=%llu late_skip=%llu infer_ms=%s\n",
                !rifeReady ? "FAILED" : rifeInterp && rifeInterp->UsingVulkan() ? "VULKAN" : "CPU",
                static_cast<unsigned long long>(framesPresented),
                static_cast<unsigned long long>(rifeReq), static_cast<unsigned long long>(rifeGpu),
                static_cast<unsigned long long>(rifeCpu), static_cast<unsigned long long>(rifeCut),
                static_cast<unsigned long long>(rifeFail), static_cast<unsigned long long>(rifePresented),
                static_cast<unsigned long long>(rifeMidPresented), static_cast<unsigned long long>(rifeLateSkip), rifeStat);
    }
#endif
    // (for the checks: what a shaded window showed last, CPS2RECOMP_SHADER_SHOT=FILE.png)
    if (const char *shot = getenv("CPS2RECOMP_SHADER_SHOT"); shot && presenter.Shaded()) {
        std::vector<uint32_t> pixels;
        int width = 0, height = 0;
        if (presenter.Shader()->ReadBack(pixels, width, height)) {
            WritePng(shot, pixels.data(), static_cast<uint32_t>(width), static_cast<uint32_t>(height));
        }
    }
    for (SDL_Gamepad *gp : gamepads) {
        SDL_CloseGamepad(gp);
    }
    if (audio) {
        SDL_DestroyAudioStream(audio);
    }
    if (music) {
        SDL_DestroyAudioStream(music);
    }
    // (on to a Multi game run's next game: its window where this one is; on macOS the launcher starts it, and must
    // be in front for it to come forward)
    if (ProgramEnded() == kNextGame && !MultiGame().empty()) {
        KeepPlacement(window);
#ifdef __APPLE__
        HandFrontToLauncher();
#endif
    }
    port.gpuPicture.Close();
    for (auto &g : port.guestPictures) {
        g.picture->Close();
    }
    presenter.Close();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

} // namespace port
