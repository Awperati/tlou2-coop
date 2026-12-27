// Where the game's functions and data are in the version that is running. Found by rules (rules.txt), not fixed numbers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace coop {

// Finds everything once, from the exe file on disk: hooks in the running game (also those of an earlier copy of the mod)
// cannot disturb it. False: something the mod needs is missing, `why` lists it. Then nothing in the game may be changed.
bool FindGameAddresses(std::string* why);
// `rva` is the address in game version 1.0.10402, the name of the thing. 0 if it is not known in this version.
uintptr_t GameAddress(uint32_t rva);
// Length of the function at this address, from the exe file. 0 if it is not one of the addresses above.
size_t GameFunctionSize(uintptr_t address);

} // namespace coop
