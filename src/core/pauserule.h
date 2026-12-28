// What an open pause menu does to the two games. Each PC reports only its own menu; both decide from the same two facts.
//   any: one open menu stops both games. The other player sees a message, not the menu.
//   all: the game goes on behind an open menu and stops when both menus are open.
// Game-free so it can be unit-tested.
#pragma once
#include <cstdint>
#include <string>

namespace coop {

enum class PauseMode : uint8_t { Off = 0, Any = 1, All = 2 };

// [sync] Pause = any | all | off; true / false from older settings files mean any / off.
inline PauseMode ParsePauseMode(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    if (s == "all") return PauseMode::All;
    if (s == "off" || s == "false" || s == "0" || s == "no") return PauseMode::Off;
    return PauseMode::Any;
}

struct PauseState { bool linked = false, ownMenu = false, partnerMenu = false; };

struct PauseEffect {
    bool stopWorld = false;     // stop this game without its menu
    bool runBehindMenu = false; // this game goes on although its menu is open; its player's controls are off
    bool noFocusPause = false;  // losing the focus does not open the menu
    bool worldStopped = false;  // this game stands still, for whatever reason: no position corrections
    enum class Text : uint8_t { None, PartnerPaused, GameGoesOn } text = Text::None;
    bool operator==(const PauseEffect& o) const {
        return stopWorld == o.stopWorld && runBehindMenu == o.runBehindMenu && noFocusPause == o.noFocusPause && worldStopped == o.worldStopped && text == o.text;
    }
};

inline PauseEffect DecidePause(PauseMode mode, const PauseState& s) {
    PauseEffect e;
    if (s.linked && mode == PauseMode::Any && s.partnerMenu) {
        e.text = PauseEffect::Text::PartnerPaused;
        e.stopWorld = !s.ownMenu;   // the own menu stops this game by itself
    }
    if (s.linked && mode == PauseMode::All) {
        e.noFocusPause = true;
        e.runBehindMenu = s.ownMenu && !s.partnerMenu;
        if (e.runBehindMenu) e.text = PauseEffect::Text::GameGoesOn;
    }
    e.worldStopped = e.stopWorld || (s.ownMenu && !e.runBehindMenu);
    return e;
}

} // namespace coop
