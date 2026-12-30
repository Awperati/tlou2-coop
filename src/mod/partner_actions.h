// The partner's actions while this game's window is in the background. The game then gives no controller input to
// anyone, so the copied stick and buttons do nothing. Her body gets the game's own commands instead: the walking
// direction, aim, stance, jump, dodge, sprint, punch and throw. Shots, reloads and weapons are commands anyway.
#pragma once
#include <cstdint>

namespace coop {
class GameBridge;
struct PartnerInput {
    uint64_t held = 0;      // the buttons her controller would get (pad bits)
    int stance = -1;        // the partner's: 0 stand, 1 crouch, 2 prone
    bool moving = false;
};
bool PartnerActionsInit();   // finds the functions once, outside a frame
void PartnerActionsShutdown();
// Every frame from the partner's drive. background false: hands her back to the controller.
void PartnerActionsTick(GameBridge& bridge, bool background, const PartnerInput& in);
}
