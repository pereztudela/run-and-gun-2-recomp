// SPDX-License-Identifier: GPL-3.0-only
// Run and Gun Recomp 1.2 - custom in-game menu (replaces cps2recomp generic menu for 1.2 builds).
// Tabbed, mouse/keyboard UI rendered over the game picture while paused.
#pragma once

#include "../recomp-common/menu.h" // for kMenu* bits compatibility

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace port {

class Menu {
public:
    enum class Action { None, Save, Load, SaveNew, Coin, Start2, Test, Reset, ResetOptions, Command, Quit, ToggleFullscreen };

    Menu();
    void Open(bool withStates);
    void Close();
    bool IsOpen() const { return m_open; }

    // Keyboard/menu-button input (recomp::kMenu* bits). Also handles focus navigation.
    Action Press(unsigned buttons);
    // Legacy game-button input path.
    Action Buttons(uint16_t pressed);

    // Mouse input (window pixel coordinates relative to game/menu picture buffer).
    void MouseMove(int x, int y);
    void MouseButton(bool down, bool leftButton = true);
    void MouseWheel(int delta); // positive = up

    // Draw menu into RGBA/XRGB buffer (same as before).
    void Draw(uint32_t *pixels, int width, int height);

    // State
    bool muted = false;
    int volume = 100; // 0-100 percent
    bool hosting = false;
    std::function<bool(size_t feature)> matchDecides;

    int Slot() const { return m_slot; }
    void SetSlot(int slot);
    size_t Command() const { return m_command; }

    struct Rate { int frames, ticks; };
    Rate GameRate() const;
    bool FullSpeed() const { const Rate r = GameRate(); return r.frames == r.ticks; }
    void Faster(int by);
    void SetFullSpeed();
    void Note(const std::string &text) { m_note = text; }

    // Savestates list for Estados tab (provided by Port/frontend context via callbacks or refreshed on open).
    struct SavestateItem { std::string name; std::string path; std::string date; };
    void SetSavestates(std::vector<SavestateItem> items);
    const std::string &SelectedSavestatePath() const { return m_selectedStatePath; }
    const std::string &SelectedSavestateName() const { return m_selectedStateName; }

    // Shader/status info for UI
    void SetShaderStatus(const std::string &status) { m_shaderStatus = status; }

    // EEPROM game options (Run and Gun 1.2): -1 = unavailable/unknown.
    void SetEepromGameOptions(int difficulty, int playTime) { m_eepDifficulty = difficulty; m_eepPlayTime = playTime; }
    int EepromDifficulty() const { return m_eepDifficulty; }
    int EepromPlayTime() const { return m_eepPlayTime; }
    bool EepromGameOptionsDirty() const { return m_eepDirty; }
    void ClearEepromGameOptionsDirty() { m_eepDirty = false; }

    // Fullscreen state hint for UI
    void SetFullscreen(bool on) { m_fullscreen = on; }

    // If true, frontend should show mouse cursor while menu open
    bool WantsCursor() const { return m_open; }

    // Mouse clicks that trigger actions (e.g. save/load/reset) are queued for the frontend.
    Action ConsumeMouseAction();

    // Keyboard helpers for frontend integration
    void FocusNext() { MoveFocus(+1); }
    void FocusPrev() { MoveFocus(-1); }
    void TabNext() { SelectTab(TabIndex(m_tab) + 1); }
    void TabPrev() { SelectTab(TabIndex(m_tab) - 1); }
    void RefreshControls() { RebuildAndClamp(); }

private:
    enum class Tab { Graficos, Juego, Controles, Estados };
    enum class ControlType { Header, Button, Toggle, Choice, SavestateList, Info };

    struct Control {
        ControlType type = ControlType::Button;
        std::string label;
        std::string detail;
        std::string key; // feature name or action key
        int value = 0;
        int minValue = 0;
        int maxValue = 0;
        std::vector<std::string> choices;
        std::string path; // for savestate rows
        bool enabled = true;
        bool selectable = true;
    };

    struct Hit { int tab = -1; int control = -1; bool leftArrow = false; bool rightArrow = false; };

    bool m_open = false;
    Tab m_tab = Tab::Graficos;
    int m_slot = 1;
    size_t m_command = 0;
    int m_speed = 6; // index into speeds

    std::vector<SavestateItem> m_savestates;
    int m_stateIndex = -1;
    std::string m_selectedStatePath;
    std::string m_selectedStateName;

    std::string m_note;
    std::string m_shaderStatus;
    bool m_fullscreen = false;

    // EEPROM game options (0x0B difficulty, 0x0C play time) - verified by ROM/RAM tracing.
    int m_eepDifficulty = -1;
    int m_eepPlayTime = -1;
    bool m_eepDirty = false;

    // UI state
    float m_panelX = 0, m_panelY = 0; // centered by default (computed on draw if 0/0 and not moved)
    float m_panelW = 720, m_panelH = 480;
    bool m_panelPosInit = false;
    bool m_dragging = false;
    float m_dragOffX = 0, m_dragOffY = 0;
    int m_mouseX = 0, m_mouseY = 0;
    bool m_mouseDown = false;
    int m_hoverControl = -1;
    int m_focusControl = -1;
    bool m_tabFocus = false; // focus is on the tab row
    int m_scroll = 0; // first visible control index
    int m_lastVisibleCount = 1;
    Hit m_lastHit;

    std::vector<Control> m_controls;
    int m_tabCount = 5;
    Action m_pendingAction = Action::None;

    void BuildControls();
    void RebuildAndClamp();
    void SelectTab(int idx);
    int TabIndex(Tab t) const;
    Tab TabFromIndex(int idx) const;
    const char *TabName(Tab t) const;

    Action ActivateControl(int idx, int dir /* -1 left, +1 right/activate */);
    Action HandleConfirm();
    void MoveFocus(int delta);
    void EnsureFocusVisible();
    int FirstSelectable() const;
    Hit HitTest(int x, int y) const;

    // helpers for features
    int FeatureValueSafe(const char *name) const;
    void SetFeatureSafe(const char *name, int value);
};

} // namespace port
