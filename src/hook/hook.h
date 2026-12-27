// Hooks a function without knowing its first bytes: decodes them, moves them into a slot near the
// function and fixes everything that depends on its location. Refuses what cannot be moved safely.
// It does NOT check that the address is the right function; that is the resolver's job.
#pragma once
#include <cstddef>
#include <cstdint>

namespace hook {

enum class Status {
    Ok,
    BadCode,        // not decodable
    AlreadyHooked,  // starts with a jump: another hook, or only a forwarder
    TooShort,       // function ends before there is room for the jump
    Unmovable,      // an instruction that cannot be moved
    JumpsBack,      // the function jumps into the bytes that would be replaced
    TooFar,         // slot, function or data are more than 2 GB apart
    WriteFailed,
};
const char* Name(Status s);

constexpr size_t kPatch = 5;       // bytes changed in the function (one jump)
constexpr size_t kSlot = 96;       // bytes per hook, 8-aligned, within 2 GB of the function
constexpr size_t kEntry = 16;      // slot + kEntry runs the original function

struct Plan {
    Status status = Status::BadCode;
    size_t stolen = 0;             // whole instructions moved
    size_t slotSize = 0;
    uint8_t slot[kSlot] = {};      // hook address, jump to it, moved instructions, jump back
    uint8_t patch[kPatch] = {};
};
// Computes a hook without changing anything. code: the bytes; size: length of the function;
// the addresses are where things are when the game runs.
Plan Prepare(const uint8_t* code, size_t size, uint64_t codeAddress, uint64_t slotAddress, uint64_t hookAddress);

// Must replace running code safely, e.g. suspend the other threads and return false on failure.
using WriteCode = bool (*)(void* at, const void* bytes, size_t size);

// The hook is live before Install returns. A hook that runs the original must already know slot + kEntry at that moment.
struct Hook { uint8_t* target = nullptr; uint8_t original[kPatch] = {}; void* call = nullptr; };   // call: runs the original function
Status Install(void* target, size_t size, void* hook, void* slot, WriteCode write, Hook* out);
bool Remove(Hook& h, WriteCode write);   // the slot must stay: a thread may still be in it

}  // namespace hook
