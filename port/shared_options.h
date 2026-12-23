// SPDX-License-Identifier: GPL-3.0-only
// Canonical shared options dialog API. The launcher, 1P and 4P builds compile the same port/shared_options.cpp.
// Win32 native dialog with tabs, controls, persistence and application logic.
#pragma once

#ifdef _WIN32

#include <windows.h>
#include <commctrl.h>
#include <string>
#include <vector>
#include <functional>
#include <cstdint>

namespace port {

// Context passed to the shared options dialog.
struct SharedOptionsContext {
    // Path to settings.ini (read/write). Empty = use defaults.
    std::string settingsPath;
    // Optional native window to center the modeless dialog over without making it an owned child window.
    HWND positionReference = nullptr;
    // Path to launcher.ini (for launcher-specific settings like window position, shader).
    std::string launcherConfigPath;
    // Whether this is invoked from the game (in-game) vs launcher.
    bool inGame = false;
    // Callback when settings change (apply immediately). Called with (name, value).
    std::function<void(const std::string &, int)> onSettingChanged;
    // Callback for game-specific actions (save state, load state, reset, etc.)
    std::function<void(const std::string &)> onAction;
    // Number of players (2 or 4).
    int players = 2;
    // Whether savestates are available (only in-game).
    bool hasSavestates = false;
    // List of savestate names (only in-game).
    std::vector<std::string> savestateNames;
    // Selected savestate index (only in-game).
    int selectedSavestate = -1;
    // Live values from Run and Gun's EEPROM and audio mixer.
    int difficulty = 3;
    int playTime = 7;
    int volume = 100;
    bool windowMaximized = false;
    // Game-only actions, EEPROM settings and per-player input device selection.
    std::function<bool(const std::string &, int)> onGameOptionChanged;
    std::function<bool(int, const std::string &)> onDeviceChanged;
    std::function<void(int, bool)> onDeviceDefaultChanged;
    std::function<void(int, bool, const std::string &, const std::string &)> onBindingChanged;
    // Shader status text.
    std::string shaderStatus;
    // Fullscreen state.
    bool fullscreen = false;
};

// Show the shared options dialog. Non-modal (modeless). Returns immediately.
// The dialog runs until closed by the user.
// hwndParent: parent window (or NULL for launcher).
// Call IsSharedOptionsDialogOpen() to check if still open.
void ShowSharedOptionsDialog(HWND hwndParent, SharedOptionsContext &ctx);

// Check if the shared options dialog is currently open.
bool IsSharedOptionsDialogOpen();

// Close the shared options dialog if open, reverting unapplied edits.
void CloseSharedOptionsDialog();

// Commit settings already written by live controls and close without rollback (launcher handoff).
void CommitAndCloseSharedOptionsDialog();

// Process modeless Win32 dialog keyboard navigation before ordinary message dispatch.
bool ProcessSharedOptionsDialogMessage(MSG *message);

// Navigate/activate the focused native control from a gamepad.
enum class SharedOptionsInput { Up, Down, Left, Right, Confirm, Back, PreviousTab, NextTab };
void HandleSharedOptionsInput(SharedOptionsInput input);
bool IsSharedOptionsCapturing();

// Feed SDL button events to capture before the game frontend discards dialog input.
bool HandleSharedOptionsGamepadButton(int64_t instanceId, int button, bool pressed);
// Poll keyboard/gamepad input while a control is in capture mode (state polling supplements events).
void PollGamepadForCapture();
void PollKeyboardForCapture();

} // namespace port

#endif // _WIN32