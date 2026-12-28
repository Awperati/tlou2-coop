// Pause menus in co-op, game side (rules: core/pauserule.h). Everything is found by pattern or function name.
#pragma once
#include <cstdint>

namespace coop {
class GameBridge;

bool PauseControlInit();                                      // false: not found in this game version, nothing is changed
int PauseMenuOpen();                                          // our own pause menu: 1 open, 0 closed, -1 not known yet
void PauseStopWorld(GameBridge& bridge, bool on);             // stop or continue the game without a menu
bool PauseWorldStopped(GameBridge& bridge);                   // it is stopped that way
void PauseRunBehindMenu(bool on);                             // the game goes on although our menu is open, call QueueBlockOwnControls every tick then
void PauseForceFocusSetting(GameBridge& bridge, bool on);     // "pause on focus loss" off while on; afterwards the player's own value again
void PauseControlShutdown(GameBridge& bridge);                 // everything back as it was
} // namespace coop
