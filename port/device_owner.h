// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.
//
// MAME-like player entry, no INI and no fixed device -> player table:
//   - Keyboard: key 1 claims P1, key 2 claims P2 (both may be active at once, like MAME on one keyboard).
//   - Gamepad: START claims P1 if it is free, otherwise P2. A pad can never choose which one.
//   - COIN works from the first frame on either device, before any START has been pressed.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace port {

class DeviceOwner {
public:
    using Id = int64_t;
    static constexpr int kMaxPlayers = 4;

    // A gamepad's START. It may only take the first free player: P1 first, then P2. If it already owns
    // a player, its START simply belongs to that player again. Returns its player or -1 if none is free.
    int PressGamepadStart(Id id, int players) {
        Slot &slot = Find(id);
        if (slot.player >= 0) {
            return slot.player;
        }
        for (int player = 0; player < players; player++) {
            if (!Taken(player)) {
                slot.player = player;
                return player;
            }
        }
        return -1;
    }

    // The keyboard is special: its P1 keys are claimed with `1` and its P2 keys with `2`, independently.
    // It can drive both players at once; it never steals a player another device already owns.
    bool PressKeyboardStart(int player, int players) {
        if (player < 0 || player >= players || player >= kMaxPlayers) {
            return false;
        }
        if (keyboard_[player]) {
            return true;
        }
        if (Taken(player)) {
            return false;
        }
        keyboard_[player] = true;
        return true;
    }

    bool KeyboardControls(int player) const {
        return player >= 0 && player < kMaxPlayers && keyboard_[player];
    }

    // Explicit device selection from the shared Controls page reserves the player slot even while a pad is unplugged.
    void ReservePlayer(int player) {
        if (player >= 0 && player < kMaxPlayers) reserved_[player] = true;
    }

    void AssignKeyboard(int player) {
        if (player >= 0 && player < kMaxPlayers) {
            reserved_[player] = true;
            keyboard_[player] = true;
        }
    }

    bool AssignGamepad(Id id, int player) {
        if (player < 0 || player >= kMaxPlayers) return false;
        for (const Slot &slot : slots_) {
            if ((slot.id == id && slot.player >= 0 && slot.player != player) || (slot.id != id && slot.player == player)) return false;
        }
        Slot &slot = Find(id);
        slot.player = player;
        reserved_[player] = true;
        return true;
    }

    int PlayerOf(Id id) const {
        for (const Slot &slot : slots_) {
            if (slot.id == id) {
                return slot.player;
            }
        }
        return -1;
    }

    // The player an unassigned gamepad's coin belongs to: the first free one (P1, then P2). A gamepad
    // that already owns a player always coins for that player.
    int CoinPlayer(Id id, int players) const {
        const int owned = PlayerOf(id);
        if (owned >= 0) {
            return owned;
        }
        for (int player = 0; player < players; player++) {
            if (!Taken(player)) {
                return player;
            }
        }
        return -1;
    }

    void ReleaseStart(Id id) {
        for (Slot &slot : slots_) {
            if (slot.id == id) {
                slot.startHeld = false;
            }
        }
    }

    bool StartHeld(Id id) const {
        for (const Slot &slot : slots_) {
            if (slot.id == id) {
                return slot.startHeld;
            }
        }
        return false;
    }

    // Forgetting an unplugged gamepad frees its player; keyboard claims stay until the game restarts.
    void Forget(Id id) {
        slots_.erase(std::remove_if(slots_.begin(), slots_.end(), [&](const Slot &slot) {
            return slot.id == id;
        }), slots_.end());
    }

    void KeepOnly(const std::vector<Id> &live) {
        slots_.erase(std::remove_if(slots_.begin(), slots_.end(), [&](const Slot &slot) {
            return std::find(live.begin(), live.end(), slot.id) == live.end();
        }), slots_.end());
    }

    void Clear() {
        slots_.clear();
        keyboard_.fill(false);
        reserved_.fill(false);
    }

private:
    struct Slot {
        Id id;
        int player = -1;
        bool startHeld = false;
    };

    bool Taken(int player) const {
        if (reserved_[player] || keyboard_[player]) {
            return true;
        }
        for (const Slot &slot : slots_) {
            if (slot.player == player) {
                return true;
            }
        }
        return false;
    }

    Slot &Find(Id id) {
        for (Slot &slot : slots_) {
            if (slot.id == id) {
                return slot;
            }
        }
        slots_.push_back({id, -1, false});
        return slots_.back();
    }

    std::vector<Slot> slots_;
    std::array<bool, kMaxPlayers> keyboard_{};
    std::array<bool, kMaxPlayers> reserved_{};
};

} // namespace port
