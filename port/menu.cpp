// SPDX-License-Identifier: GPL-3.0-only
// Run and Gun Recomp 1.2 - custom in-game menu implementation.
#include "menu.h"

#include "../machine/machine.h"
#include "../runtime/game.h"
#include "../recomp-common/text.h"
#include "../recomp-common/settings.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace port {
using namespace recomp::text;

namespace {
    struct Speed { const char *name; int frames, ticks; };
    const Speed kSpeeds[] = {{"1/8",1,8},{"1/6",1,6},{"1/4",1,4},{"1/3",1,3},{"1/2",1,2},{"3/4",3,4},{"Full",1,1},{"1.5x",3,2},{"2x",2,1},{"3x",3,1},{"4x",4,1},{"6x",6,1},{"8x",8,1}};
    constexpr int kFullSpeed = 6;
}

Menu::Menu() { m_speed = kFullSpeed; }

void Menu::Open(bool /*withStates*/) {
    m_open = true;
    m_note.clear();
    m_tab = Tab::Graficos;
    m_scroll = 0;
    m_focusControl = -1;
    m_tabFocus = false;
    RebuildAndClamp();
}
void Menu::Close() { m_open = false; m_dragging = false; m_mouseDown = false; m_pendingAction = Action::None; }

Menu::Action Menu::ConsumeMouseAction() {
    const Action a = m_pendingAction;
    m_pendingAction = Action::None;
    return a;
}

void Menu::SetSlot(int slot) {
    while (slot < 1) slot += 9;
    while (slot > 9) slot -= 9;
    m_slot = slot;
}

Menu::Rate Menu::GameRate() const {
    const Speed &s = kSpeeds[std::clamp(m_speed, 0, (int)std::size(kSpeeds)-1)];
    const int slowBy = cps2recomp::SlowMotion();
    if (slowBy > 1 && s.frames * slowBy > s.ticks) return {1, slowBy};
    const int fastBy = cps2recomp::FastMotion();
    if (fastBy > 1 && s.frames == s.ticks) return {fastBy, 1};
    return {s.frames, s.ticks};
}
void Menu::SetFullSpeed() { m_speed = kFullSpeed; }
void Menu::Faster(int by) { m_speed = std::clamp(m_speed + by, 0, (int)std::size(kSpeeds)-1); }

int Menu::FeatureValueSafe(const char *name) const {
    if (!name || !*name) return 0;
    return cps2recomp::FeatureSetting(name);
}
void Menu::SetFeatureSafe(const char *name, int value) {
    if (!name || !*name) return;
    // respect match-decided features if applicable
    if (matchDecides) {
        const auto &feats = cps2recomp::TheGame().features;
        for (size_t i = 0; i < feats.size(); ++i) {
            if (std::strcmp(feats[i].name, name) == 0) {
                if (matchDecides(i)) return;
                break;
            }
        }
    }
    cps2recomp::SetFeatureValue(name, value);
}

void Menu::SetSavestates(std::vector<SavestateItem> items) {
    m_savestates = std::move(items);
    if (m_savestates.empty()) { m_stateIndex = -1; m_selectedStatePath.clear(); m_selectedStateName.clear(); }
    else {
        if (m_stateIndex < 0 || m_stateIndex >= (int)m_savestates.size()) m_stateIndex = 0;
        m_selectedStatePath = m_savestates[m_stateIndex].path;
        m_selectedStateName = m_savestates[m_stateIndex].name;
    }
}

int Menu::TabIndex(Tab t) const { return (int)t; }
Menu::Tab Menu::TabFromIndex(int idx) const { if (idx<0) idx=0; if (idx>3) idx=3; return (Tab)idx; }
const char *Menu::TabName(Tab t) const {
    switch(t){case Tab::Graficos: return "Gráficos"; case Tab::Juego: return "Juego"; case Tab::Controles: return "Controles"; case Tab::Estados: return "Estados";}
    return "";
}
void Menu::SelectTab(int idx){ m_tab = TabFromIndex(idx); m_scroll = 0; m_focusControl = -1; m_tabFocus = false; RebuildAndClamp(); }

void Menu::RebuildAndClamp() { BuildControls(); if (m_controls.empty()) { m_focusControl = -1; m_scroll = 0; } else { if (m_focusControl >= (int)m_controls.size()) m_focusControl = (int)m_controls.size()-1; if (m_scroll < 0) m_scroll = 0; } }

void Menu::BuildControls() {
    m_controls.clear();
    const auto &feats = cps2recomp::TheGame().features;
    auto addFeature = [&](const char *name, const char *labelOverride=nullptr) {
        for (const auto &f : feats) {
            if (std::strcmp(f.name, name) == 0) {
                Control c; c.type = f.choices.empty()?ControlType::Toggle:ControlType::Choice; c.key = f.name;
                c.label = labelOverride?labelOverride:f.title; c.detail = f.description?f.description:"";
                c.value = cps2recomp::FeatureSetting(f.name);
                if (!f.choices.empty()) { c.minValue=0; c.maxValue=(int)f.choices.size()-1; for(auto &ch:f.choices) c.choices.emplace_back(ch?ch:""); }
                else { c.minValue=0; c.maxValue=1; c.choices={"No","Sí"}; }
                m_controls.push_back(std::move(c));
                return true;
            }
        }
        return false;
    };
    auto addInfo = [&](const std::string &label, const std::string &detail){ Control c; c.type=ControlType::Info; c.label=label; c.detail=detail; c.selectable=false; m_controls.push_back(std::move(c)); };
    auto addButton = [&](const std::string &label, const std::string &detail, const std::string &key){ Control c; c.type=ControlType::Button; c.label=label; c.detail=detail; c.key=key; m_controls.push_back(std::move(c)); };

    switch (m_tab) {
    case Tab::Graficos: {
        // Fullscreen (UI action)
        { Control c; c.type=ControlType::Toggle; c.label="Pantalla completa"; c.detail="Alterna pantalla completa/ventana."; c.key="__fullscreen"; c.value=m_fullscreen?1:0; c.minValue=0; c.maxValue=1; c.choices={"No","Sí"}; m_controls.push_back(std::move(c)); }
        // Forma de imagen: solo 4:3 y 16:9 (Fill no es opción separada)
        { Control c; c.type=ControlType::Choice; c.label="Forma de imagen"; c.detail="4:3: monitor arcade original. 16:9: panorámico real."; c.key="display_shape"; c.value=FeatureValueSafe("display_shape"); c.minValue=0; c.maxValue=1; c.choices={"4:3","16:9"}; m_controls.push_back(std::move(c)); }
        // Tamaño de ventana: 2x,3x,4x (default 3x)
        { Control c; c.type=ControlType::Choice; c.label="Tamaño de ventana"; c.detail="Tamaño inicial de la ventana en modo ventana."; c.key="window_size"; c.value=FeatureValueSafe("window_size"); c.minValue=0; c.maxValue=2; c.choices={"2x","3x","4x"}; m_controls.push_back(std::move(c)); }
        addFeature("display_vsync", "VSync");
        addFeature("display_picture", "Imagen dibujada por");
        // Shader with status
        if (!addFeature("display_shader", "Filtro de imagen")) {
            addInfo("Filtro de imagen", "No disponible en esta compilación.");
        }
        if (!m_shaderStatus.empty()) addInfo("Estado de filtros", m_shaderStatus);
        break;
    }
    case Tab::Juego: {
        // Run and Gun 2's GX Type 4 SW1 DIPs come from game.cfg. These four are the
        // only switch functions declared by MAME's `type3` input definition.
        addFeature("gx4_dip_sound");
        addFeature("gx4_dip_flip_left");
        addFeature("gx4_dip_flip_right");
        addFeature("gx4_dip_screens");
        // Run and Gun 2's EEPROM board settings (GAME OPTIONS, COIN OPTIONS, SOUND OPTIONS).
        addFeature("rng2_difficulty");
        addFeature("rng2_loop");
        addFeature("rng2_play_time_cpu");
        addFeature("rng2_play_time_vs");
        addFeature("rng2_continue_final");
        addFeature("rng2_free_continue");
        addFeature("rng2_free_play");
        addFeature("rng2_coin_mechanism");
        addFeature("rng2_coin_slot1");
        addFeature("rng2_coin_slot2");
        addFeature("rng2_coin_slots_ind");
        addFeature("rng2_premium_start");
        addFeature("rng2_continue_credits");
        addFeature("rng2_sound_attract");
        addFeature("rng2_sound_volume");
        if (m_eepDifficulty >= 0) {
            Control c; c.type=ControlType::Choice; c.label="Dificultad"; c.detail="Dificultad del juego (EEPROM)."; c.key="__eep_difficulty"; c.value=std::clamp(m_eepDifficulty,0,7); c.minValue=0; c.maxValue=7;
            c.choices={"1 (muy fácil)","2","3","4 (fábrica)","5","6","7","8 (muy difícil)"};
            m_controls.push_back(std::move(c));
        }
        if (m_eepPlayTime >= 0) {
            Control c; c.type=ControlType::Choice; c.label="Tiempo de partida"; c.detail="Tiempo límite por partida (EEPROM)."; c.key="__eep_playtime"; c.value=std::clamp(m_eepPlayTime,0,11); c.minValue=0; c.maxValue=11;
            c.choices={"Muy corto","Corto","Normal","Largo (fábrica)","Más largo","Muy largo","Extendido","Máximo"};
            m_controls.push_back(std::move(c));
        }
        // Volume control
        { Control c; c.type=ControlType::Choice; c.label="Volumen"; c.detail="Volumen del sonido del juego."; c.key="__volume"; c.value=volume; c.minValue=0; c.maxValue=100; for (int percent = 0; percent <= 100; ++percent) c.choices.push_back(std::to_string(percent) + "%"); m_controls.push_back(std::move(c)); }
        addButton("Reiniciar juego", "Reinicia la placa como si se apagase y encendiese.", "__reset");
        break;
    }
    case Tab::Controles: {
        addInfo("Controles", "La configuración de controles se realiza desde el launcher. Durante el juego, los controles son fijos.");
        addInfo("Jugador 1", "Teclado: flechas, Ctrl/Alt/Espacio, Z/X/C. Mando: cruceta, X/A/B, gatillos.");
        addInfo("Jugador 2", "Teclado: R/F/D/G, A/S/Q. Mando: cruceta, X/A/B, gatillos.");
        addInfo("Jugador 3-4", "Solo en variante 4P. Dispositivos asignados desde el launcher.");
        break;
    }
    case Tab::Estados: {
        addButton("Guardar estado nuevo", "Guarda el estado actual con nombre automático (savestateN.state).", "__save_new");
        addButton("Cargar estado seleccionado", "Carga el estado seleccionado de la lista.", "__load_selected");
        { Control c; c.type=ControlType::SavestateList; c.label="Estados guardados"; c.detail="Seleccione un estado de la lista para cargarlo."; c.key="__states"; c.selectable=true; m_controls.push_back(std::move(c)); }
        if (m_savestates.empty()) addInfo("Lista", "No hay estados guardados todavía.");
        else {
            for (size_t i=0;i<m_savestates.size();++i) {
                std::string label = m_savestates[i].name;
                if (!m_savestates[i].date.empty()) label += "  (" + m_savestates[i].date + ")";
                if (i==(size_t)m_stateIndex) label = "> " + label;
                Control c; c.type=ControlType::Info; c.label = label; c.detail = m_savestates[i].path; c.selectable=false; m_controls.push_back(std::move(c));
            }
        }
        addInfo("Formato", "Los estados se guardan en la carpeta savestates/ junto a la configuración/partidas.");
        break;
    }
    }
}

int Menu::FirstSelectable() const {
    for (int i = 0; i < (int)m_controls.size(); ++i) {
        if (m_controls[i].selectable && m_controls[i].enabled) return i;
    }
    return -1;
}

void Menu::MoveFocus(int delta) {
    if (m_controls.empty()) { m_focusControl = -1; return; }
    int idx = m_focusControl;
    for (int tries=0; tries<(int)m_controls.size()*2; ++tries) {
        idx += delta;
        if (idx < 0) idx = (int)m_controls.size()-1;
        if (idx >= (int)m_controls.size()) idx = 0;
        if (m_controls[idx].selectable && m_controls[idx].enabled) { m_focusControl = idx; EnsureFocusVisible(); return; }
    }
}
void Menu::EnsureFocusVisible() {
    if (m_focusControl < 0) return;
    if (m_focusControl < m_scroll) m_scroll = m_focusControl;
    if (m_focusControl >= m_scroll + m_lastVisibleCount) m_scroll = m_focusControl - m_lastVisibleCount + 1;
    if (m_scroll < 0) m_scroll = 0;
}

Menu::Action Menu::HandleConfirm() {
    if (m_focusControl < 0 || m_focusControl >= (int)m_controls.size()) return Action::None;
    return ActivateControl(m_focusControl, +1);
}

Menu::Action Menu::ActivateControl(int idx, int dir) {
    if (idx < 0 || idx >= (int)m_controls.size()) return Action::None;
    Control &c = m_controls[idx];
    if (!c.enabled) return Action::None;
    if (c.type == ControlType::SavestateList) {
        // dir +1/-1 moves selection
        if (!m_savestates.empty()) {
            if (m_stateIndex < 0) m_stateIndex = 0;
            m_stateIndex = std::clamp(m_stateIndex + (dir==0?1:dir), 0, (int)m_savestates.size()-1);
            m_selectedStatePath = m_savestates[m_stateIndex].path;
            m_selectedStateName = m_savestates[m_stateIndex].name;
            m_note = "Seleccionado: " + m_selectedStateName;
        }
        return Action::None;
    }
    if (c.type == ControlType::Button) {
        if (c.key == "__save_new") return Action::SaveNew;
        if (c.key == "__load_selected") return Action::Load;
        if (c.key == "__reset") return Action::Reset;
        if (c.key == "__reset_options") return Action::ResetOptions;
        if (c.key == "__coin") return Action::Coin;
        if (c.key == "__test") return Action::Test;
        if (c.key == "__toggle_fullscreen") return Action::ToggleFullscreen;
        // command buttons not used here currently
        return Action::None;
    }
    if (c.type == ControlType::Toggle || c.type == ControlType::Choice) {
        int step = dir==0?1:dir;
        if (c.type == ControlType::Toggle) c.value = c.value ? 0 : 1;
        else c.value = std::clamp(c.value + step, c.minValue, c.maxValue);
        if (c.key == "__mute") { muted = c.value != 0; }
        else if (c.key == "__fullscreen") { m_fullscreen = c.value != 0; return Action::ToggleFullscreen; }
        else if (c.key == "__speed") { m_speed = c.value; }
        else if (c.key == "__eep_difficulty") { m_eepDifficulty = std::clamp(c.value, 0, 7); m_eepDirty = true; m_note = "Dificultad actualizada (EEPROM 0x0B). Se aplicará al guardar/persistir."; }
        else if (c.key == "__eep_playtime") { m_eepPlayTime = std::clamp(c.value, 0, 11); m_eepDirty = true; m_note = "Tiempo de partida actualizado (EEPROM 0x0C). Se aplicará al guardar/persistir."; }
        else if (c.key == "__volume") { volume = std::clamp(c.value, 0, 100); m_note = "Volumen actualizado."; }
        else { SetFeatureSafe(c.key.c_str(), c.value); }
        // reflect shader status hint if changed
        if (c.key == "display_shader") {
            m_note = "Filtro cambiado. Si no se ve efecto, revise librashader/presets.";
        }
        RebuildAndClamp();
        return Action::None;
    }
    return Action::None;
}

Menu::Action Menu::Press(unsigned buttons) {
    if (!m_open) return Action::None;
    m_note.clear();
    // Tab focus navigation: use kMenu* bits mapped by frontend specially? we'll accept kMenuUp/Down/Left/Right/Confirm/Back
    // and repurpose: when a custom flag bit 0x100 is set, treat as Tab forward (frontend can send). For now handle arrows/confirm/back.
    if (buttons & (1u<<8)) { // Tab forward
        MoveFocus(+1);
        return Action::None;
    }
    if (buttons & (1u<<9)) { // Shift+Tab
        MoveFocus(-1);
        return Action::None;
    }
    if (buttons & recomp::kMenuBack) {
        Close();
        return Action::None;
    }
    // Tabs: L1/R1 (or Left/Right on the tab row) move between them; Up at the first control focuses the tab row;
    // Down on the tab row enters the first control of the tab.
    if (buttons & (1u << 10)) { SelectTab(TabIndex(m_tab) - 1); return Action::None; }
    if (buttons & (1u << 11)) { SelectTab(TabIndex(m_tab) + 1); return Action::None; }
    if (m_tabFocus) {
        if (buttons & recomp::kMenuDown) {
            m_tabFocus = false;
            if (!m_controls.empty()) {
                for (int i = 0; i < (int)m_controls.size(); ++i) {
                    if (m_controls[i].selectable && m_controls[i].enabled) { m_focusControl = i; EnsureFocusVisible(); break; }
                }
            }
            return Action::None;
        }
        if (buttons & recomp::kMenuLeft) { SelectTab(TabIndex(m_tab) - 1); return Action::None; }
        if (buttons & recomp::kMenuRight) { SelectTab(TabIndex(m_tab) + 1); return Action::None; }
        return Action::None;
    }
    if (m_controls.empty()) { m_tabFocus = true; return Action::None; }
    if (m_focusControl < 0) {
        for (int i=0;i<(int)m_controls.size();++i) if (m_controls[i].selectable && m_controls[i].enabled) { m_focusControl=i; break; }
    }
    if (m_focusControl < 0) return Action::None;
    if (buttons & recomp::kMenuUp) {
        if (m_focusControl <= 0 || m_focusControl == FirstSelectable()) {
            m_tabFocus = true; m_focusControl = -1; return Action::None;
        }
        MoveFocus(-1); return Action::None;
    }
    if (buttons & recomp::kMenuDown) { MoveFocus(+1); return Action::None; }
    if (buttons & recomp::kMenuLeft) { return ActivateControl(m_focusControl, -1); }
    if (buttons & recomp::kMenuRight) { return ActivateControl(m_focusControl, +1); }
    if (buttons & recomp::kMenuConfirm) { return HandleConfirm(); }
    return Action::None;
}

Menu::Action Menu::Buttons(uint16_t pressed) {
    unsigned b = 0;
    b |= (pressed & cps2recomp::kUp) ? recomp::kMenuUp : 0;
    b |= (pressed & cps2recomp::kDown) ? recomp::kMenuDown : 0;
    b |= (pressed & cps2recomp::kLeft) ? recomp::kMenuLeft : 0;
    b |= (pressed & cps2recomp::kRight) ? recomp::kMenuRight : 0;
    if (pressed & (cps2recomp::kPunch1|cps2recomp::kPunch2|cps2recomp::kPunch3|cps2recomp::kKick1|cps2recomp::kKick2|cps2recomp::kKick3|cps2recomp::kStart)) b |= recomp::kMenuConfirm;
    return Press(b);
}

void Menu::MouseMove(int x, int y) {
    m_mouseX = x; m_mouseY = y;
    if (m_dragging) {
        m_panelX = x - m_dragOffX;
        m_panelY = y - m_dragOffY;
        return;
    }
    m_lastHit = HitTest(x,y);
}
void Menu::MouseButton(bool down, bool /*leftButton*/) {
    if (!m_open) return;
    if (down) {
        m_mouseDown = true;
        Hit h = HitTest(m_mouseX, m_mouseY);
        m_lastHit = h;
        if (h.tab >= 0) { SelectTab(h.tab); m_tabFocus = false; return; }
        // drag area: top title bar
        if (m_panelPosInit) {
            const float x = (float)m_mouseX, y = (float)m_mouseY;
            if (x >= m_panelX && x <= m_panelX + m_panelW && y >= m_panelY && y <= m_panelY + 28) {
                m_dragging = true; m_dragOffX = x - m_panelX; m_dragOffY = y - m_panelY; return;
            }
        }
        if (h.control >= 0) {
            m_focusControl = h.control;
            m_tabFocus = false;
            EnsureFocusVisible();
            m_lastHit = h;
        }
    } else {
        if (m_dragging) { m_dragging = false; m_mouseDown = false; return; }
        if (m_mouseDown) {
            Hit h = HitTest(m_mouseX, m_mouseY);
            if (h.tab >= 0) {
                SelectTab(h.tab);
            } else if (h.control >= 0) {
                m_focusControl = h.control; EnsureFocusVisible();
                if (h.leftArrow) {
                    const Action a = ActivateControl(h.control, -1);
                    if (a != Action::None) m_pendingAction = a;
                } else if (h.rightArrow) {
                    const Action a = ActivateControl(h.control, +1);
                    if (a != Action::None) m_pendingAction = a;
                } else {
                    const Action a = ActivateControl(h.control, +1);
                    if (a != Action::None) m_pendingAction = a;
                }
            }
        }
        m_mouseDown = false;
    }
}
void Menu::MouseWheel(int delta) {
    if (!m_open) return;
    // scroll controls
    m_scroll = std::max(0, m_scroll - delta);
    if (m_scroll > (int)m_controls.size()-1) m_scroll = std::max(0,(int)m_controls.size()-1);
}


Menu::Hit Menu::HitTest(int x, int y) const {
    Hit h; h.tab = -1; h.control = -1;
    if (!m_panelPosInit) return h;
    const float px = m_panelX, py = m_panelY, pw = m_panelW, ph = m_panelH;
    const float fx = (float)x, fy = (float)y;
    // tabs
    const float tabY = py + 30, tabH = 26;
    float tx = px + 10;
    for (int i=0;i<4;++i){
        const float tw = 120.0f;
        if (fx>=tx && fx<=tx+tw && fy>=tabY && fy<=tabY+tabH) { h.tab=i; return h; }
        tx += tw + 6;
    }
    // content area controls
    const float cx = px + 12, cy = py + 64;
    const float cw = pw - 24;
    const float rowH = 28.0f;
    int visible = (int)((ph - 100) / rowH); if (visible < 1) visible = 1;
    for (int i=0; i<visible && (m_scroll+i) < (int)m_controls.size(); ++i) {
        const int ci = m_scroll + i;
        const float ry = cy + i*rowH;
        if (fx>=cx && fx<=cx+cw && fy>=ry && fy<=ry+rowH-2) {
            h.control = ci;
            // detect arrows area for choice/toggle on right side
            const Control &c = m_controls[ci];
            if (c.type==ControlType::Choice || c.type==ControlType::Toggle) {
                const float ax1 = cx + cw - 160, ax2 = cx + cw - 130;
                const float bx1 = cx + cw - 30, bx2 = cx + cw - 0;
                if (fx>=ax1 && fx<=ax2) h.leftArrow = true;
                if (fx>=bx1 && fx<=bx2) h.rightArrow = true;
            }
            return h;
        }
    }
    return h;
}

void Menu::Draw(uint32_t *pixels, int width, int height) {
    if (!m_open) return;
    RebuildAndClamp();
    const Canvas canvas{pixels, width, height};
    const Color bg{0,0,0,120}, panel{240,240,240,255}, panel2{225,225,225,255}, border{172,172,172,255};
    const Color text{0,0,0,255}, dim{100,100,100,255}, accent{0,120,215,255}, hi{229,243,255,255}, focus{0,120,215,255};

    // dim background
    canvas.Fill(0,0,(float)width,(float)height,{0,0,0,120});

    // panel position
    if (!m_panelPosInit) {
        m_panelW = std::min(860.0f, width * 0.92f);
        m_panelH = std::min(620.0f, height * 0.88f);
        m_panelX = (width - m_panelW) * 0.5f;
        m_panelY = (height - m_panelH) * 0.5f;
        m_panelPosInit = true;
    }
    // clamp on-screen
    m_panelX = std::clamp(m_panelX, 0.0f, std::max(0.0f, width - m_panelW));
    m_panelY = std::clamp(m_panelY, 0.0f, std::max(0.0f, height - m_panelH));
    const float px=m_panelX, py=m_panelY, pw=m_panelW, ph=m_panelH;

    // window/panel (Windows 10/11 style)
    canvas.Fill(px, py, pw, ph, panel);
    canvas.Fill(px, py, pw, 32, {255,255,255,255}); // title bar (white)
    canvas.Text(px + 12, py + 8, 2.0f, 0, text, "Menú");
    // close button X
    canvas.Fill(px + pw - 36, py + 4, 28, 24, {255,255,255,255});
    canvas.Text(px + pw - 28, py + 8, 1.5f, 0, text, "X");
    // border
    canvas.Fill(px, py, pw, 1, border);
    canvas.Fill(px, py + ph - 1, pw, 1, border);
    canvas.Fill(px, py, 1, ph, border);
    canvas.Fill(px + pw - 1, py, 1, ph, border);

    // tabs (Windows style)
    float tx = px + 10; const float tabY = py + 36, tabH = 28;
    for (int i=0;i<4;++i) {
        const bool sel = (i == TabIndex(m_tab));
        const bool focused = m_tabFocus && sel;
        const float tw = 120.0f;
        if (sel) {
            canvas.Fill(tx, tabY, tw, tabH + 2, {255,255,255,255});
        } else {
            canvas.Fill(tx, tabY, tw, tabH, panel2);
        }
        canvas.Text(tx + 8, tabY + 6, 1.5f, 0, (sel || focused) ? text : dim, TabName(TabFromIndex(i)));
        tx += tw + 2;
    }
    // content area
    canvas.Fill(px + 4, py + 64, pw - 8, ph - 96, {255,255,255,255});
    // close button X in title bar
    canvas.Text(px + pw - 28, py + 6, 2.0f, 0, dim, "X");
    // content border
    canvas.Fill(px + 8, py + 60, pw - 16, ph - 92, {22,25,34,255});

    // controls
    const float cx = px + 16, cy = py + 68;
    const float cw = pw - 32;
    const float rowH = 28.0f;
    int visible = (int)((ph - 110) / rowH); if (visible < 1) visible = 1;
    m_lastVisibleCount = visible;
    if (m_scroll > std::max(0,(int)m_controls.size()-visible)) m_scroll = std::max(0,(int)m_controls.size()-visible);
    for (int i=0; i<visible && (m_scroll+i) < (int)m_controls.size(); ++i) {
        const int ci = m_scroll + i;
        const Control &c = m_controls[ci];
        const float ry = cy + i*rowH;
        const bool hovered = (m_lastHit.control == ci);
        const bool focused = (m_focusControl == ci);
        if (focused) canvas.Fill(cx-4, ry-2, cw+8, rowH-2, hi);
        Color lc = c.enabled ? text : dim;
        canvas.Text(cx, ry+4, 1.5f, cw*0.5f, lc, c.label.c_str());
        // value / widgets
        if (c.type == ControlType::Choice || c.type == ControlType::Toggle) {
            std::string val = (c.value>=0 && c.value < (int)c.choices.size()) ? c.choices[c.value] : std::to_string(c.value);
            canvas.Fill(cx + cw - 160, ry+2, 150, rowH-6, {255,255,255,255});
            canvas.Text(cx + cw - 155, ry+4, 1.5f, 140.0f, text, val.c_str());
            canvas.Text(cx + cw - 12, ry+4, 1.5f, 0, dim, "v");
        } else if (c.type == ControlType::Button) {
            canvas.Fill(cx + cw - 120, ry+2, 110, rowH-6, accent);
            canvas.Text(cx + cw - 115, ry+4, 1.5f, 0, {255,255,255,255}, "Activar");
        } else if (c.type == ControlType::SavestateList) {
            std::string sel = m_selectedStateName.empty()?"(ninguno)":m_selectedStateName;
            canvas.Text(cx + cw - 260, ry+4, 1.5f, 240.0f, accent, sel.c_str());
        }
    }

    // details/status area
    std::string detail;
    int di = m_focusControl>=0?m_focusControl:(m_lastHit.control>=0?m_lastHit.control:-1);
    if (di>=0 && di<(int)m_controls.size()) detail = m_controls[di].detail;
    if (!m_note.empty()) { if (!detail.empty()) detail += "  |  "; detail += m_note; }
    canvas.Fill(px + 4, py + ph - 52, pw - 8, 48, {240,240,240,255});
    canvas.Text(px + 12, py + ph - 46, 1.0f, pw - 24, dim, detail.c_str());
    // (no permanent instruction line; description of selected option shown above)
}
} // namespace port
