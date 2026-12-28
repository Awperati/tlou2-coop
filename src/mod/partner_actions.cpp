#include "mod/partner_actions.h"
#include "mod/code_patch.h"
#include "mod/fiber_hook.h"
#include "mod/game_bridge.h"
#include "mod/log.h"
#include "mod/sigscan.h"
#include <windows.h>
#include <atomic>

namespace coop {
namespace {
using Native = uint64_t* (*)(uint64_t* ret, int argc, uint64_t* argv, void* ctx);
struct Functions {
    uintptr_t crouch, stand, prone, jump;                   // script commands on the player's body
    uintptr_t queue;                                        // puts an entry into the melee command queue
    uintptr_t throwAsk, throwAnim, throwGo, held;           // throw of the thing in the hand
    uintptr_t sprintValues, lookup;                         // name of the sprint values, script value by name
    uintptr_t padUpdate, walkTable;                         // joypad update; walking direction per player
    bool ok = false;
};
const Functions& Find() {
    static const Functions f = [] {
        Functions r{}; bool all = true;
        auto at = [&](const char* name, const char* pattern) {
            const auto a = FindPattern(MainModule(), pattern).value_or(0);
            if (!a) { all = false; Log("partner actions: '%s' not found", name); }
            return a;
        };
        r.crouch = at("crouch", "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 48 85 C0 74 17 48 8B 88 ?? ?? ?? ??");
        r.jump = at("jump", "4C 8B DC 53 57 48 81 EC ?? ?? ?? ?? C4 C1 78 29 73 D8 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 ?? ?? ?? ?? 48 8B F9 C5 F9 EF C0 33 C0 C5 FC 11 44 24 60 C4 C1 78 11 43 B8");
        if (const auto v = at("sprint values", "83 F8 02 48 0F 43 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 4C 8B F0 E8 ?? ?? ?? ?? C5 78 28 C0 C6 87 F7 00 00 00 00")) { r.sprintValues = ResolveRip(v - 7, 3, 7); r.lookup = ResolveRip(v + 11, 1, 5); }
        r.stand = GameBridge::Address(0xC9AD10); r.prone = GameBridge::Address(0xC9AAD0);
        r.queue = at("melee queue", "80 7C 24 30 00 74 29 33 C0 4C 8B D1 0F 1F 40 00");
        r.throwAsk = at("throw question", "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 40 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 38 48 8B D9 48 8B 49 08");
        r.throwAnim = at("throw animation", "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B FA 49 8B C8");
        r.throwGo = at("throw", "48 89 5C 24 18 48 89 74 24 20 57 48 81 EC ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 ?? ?? ?? ?? 48 8B 41 08");
        r.held = at("thing in the hand", "48 83 EC 28 E8 ?? ?? ?? ?? 33 C9 48 85 C0 74 30");
        r.padUpdate = at("joypad update", "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 70 C5 F8 29 74 24 60 C5 F8 29 7C 24 50 C5 78 29 44 24 40 48 8B 05 ?? ?? ?? ??");
        if (const auto w = at("walking direction", "48 69 C8 F0 00 00 00 48 8D 05 ?? ?? ?? ?? 80 BC 01 C2 00 00 00 00")) r.walkTable = ResolveRip(w + 7, 3, 7) + 0xF0;   // entry of player 1
        r.ok = all && r.stand && r.prone;
        return r;
    }();
    return f;
}
bool Command(uintptr_t f) {
    uint64_t ret[4] = {}, argv[8] = {};
    __try { reinterpret_cast<Native>(f)(ret, 0, argv, nullptr); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
constexpr uint64_t kPunch = 0x1C2CD41B57D58A6Eull, kGrab = 0x1D2708BC24F5A960ull, kDodge = 0x4CF1E838768D1F03ull, kDodgeEnd = 0x379C7003C7A8C0D2ull;
bool Queue(uintptr_t player, uint64_t id) {   // what the game does when the button goes down
    const auto melee = Read<uintptr_t>(player + 0x3108).value_or(0), clock = Read<uintptr_t>(player + 0xD0).value_or(0);
    if (!melee || !clock || Read<uintptr_t>(melee + 0x118).value_or(0) != player) return false;
    const uintptr_t queue = melee + 0x1A0;
    if (id == kPunch) { const uint16_t v = 0x100; SafeWrite(queue + 0x408, &v, 2); }
    alignas(16) const float none[4] = {};
    const float t = static_cast<float>(Read<int64_t>(clock + 0x10).value_or(0)) * 7.7610216e-13f;
    __try { reinterpret_cast<void (*)(uintptr_t, uint64_t, const float*, const float*, float, char, uint8_t)>(Find().queue)(queue, id, none, none, t, 0, 0); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool Throw(uintptr_t player) {
    const auto& f = Find();
    uintptr_t c = 0;   // her throw controller: the one whose function table holds the throw question
    for (uint32_t o = 0x2E00; o < 0x3400 && !c; o += 8)
        if (const auto q = Read<uintptr_t>(player + o).value_or(0); q > 0x10000 && Read<uintptr_t>(q + 8).value_or(0) == player)
            if (const auto vt = Read<uintptr_t>(q).value_or(0); vt > 0x10000 && Read<uintptr_t>(vt + 0x30).value_or(0) == f.throwAsk) c = q;
    const auto inventory = Read<uintptr_t>(player + 0x2F60).value_or(0);
    if (!c || !inventory) return false;
    __try {
        const auto held = reinterpret_cast<uintptr_t (*)(uintptr_t)>(f.held)(inventory);
        if (!held) return false;
        uint64_t anim = 0; reinterpret_cast<void* (*)(uintptr_t, uint64_t*, uintptr_t)>(f.throwAnim)(c, &anim, held);
        return reinterpret_cast<uint8_t (*)(uintptr_t, uintptr_t, uint64_t)>(f.throwGo)(c, held, anim) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Her sprint controller keeps a sprint for 0.5 s without the button. So: start one as the game does (its values, "sprinting")
// and renew the time while the partner sprints. It ends by itself.
bool Sprint(uintptr_t player) {
    const auto& f = Find();
    const auto c = Read<uintptr_t>(player + 0x3268).value_or(0), clock = Read<uintptr_t>(player + 0xD0).value_or(0);
    if (!c || !clock || Read<uintptr_t>(c + 8).value_or(0) != player) return false;
    const auto now = Read<int64_t>(clock + 0x10);
    if (!now) return false;
    if (Read<uint8_t>(c + 0xF4).value_or(1) == 0) {
        uintptr_t values = 0;
        __try { values = reinterpret_cast<uintptr_t (*)(uint64_t)>(f.lookup)(*reinterpret_cast<uint64_t*>(f.sprintValues)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        uint8_t v[0x84];
        if (!values || !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(values + 0x14), v, sizeof v, nullptr)) return false;
        const float zero = 0; const uint8_t yes = 1;
        SafeWrite(c + 0xFC, v, sizeof v); SafeWrite(c + 0xE4, &zero, 4); SafeWrite(c + 0xF7, &yes, 1);
        SafeWrite(c + 0x188, &*now, 8); SafeWrite(c + 0xF4, &yes, 1);
        Log("partner actions: sprint: asked");
    } else SafeWrite(c + 0x188, &*now, 8);
    return true;
}
constexpr uint64_t kA = 0x20, kB = 0x80, kX = 0x40, kY = 0x10, kLB = 0x100, kLT = 0x200, kRT = 0x2000;
}

bool PartnerActionsInit() { return Find().ok; }

void PartnerActionsTick(GameBridge& bridge, bool background, const PartnerInput& in) {
    static bool on = false; static uint64_t before = 0; static ULONGLONG walkOffAt = 0, lbAt = 0;
    if (!background) {
        if (on) {
            on = false; SetPadAim(false); g_walkEntry = 0; walkOffAt = GetTickCount64();
            Log("partner actions: the game is in front again, her controller works");
        } else if (walkOffAt && GetTickCount64() - walkOffAt > 50) { const uint8_t no = 0; SafeWrite(Find().walkTable + 0xC2, &no, 1); walkOffAt = 0; }   // no thread writes the entry any more
        before = in.held; return;
    }
    const auto& f = Find();
    if (!f.ok || !PadUpdateHookInstall(f.padUpdate)) return;
    if (!on) { on = true; walkOffAt = 0; g_walkEntry = f.walkTable; Log("partner actions: the game is in the background, driving her by commands"); }
    SetPadAim((in.held & kLT) != 0);
    const uint64_t down = in.held & ~before; before = in.held;
    // A dodge and a punch both put the partner into the state Melee, which arrives here as X. LB just before it: a dodge.
    if (down & kLB) lbAt = GetTickCount64();
    const bool dodge = (down & kX) && lbAt && GetTickCount64() - lbAt < 500;
    const bool sprint = (in.held & kLB) && in.moving;
    if (!(down & (kA | kB | kX | kY | kRT)) && !sprint) return;
    RunInScriptContext([&bridge, &f, down, dodge, sprint, stance = in.stance] {
        const auto her = bridge.PlayerProcess(1);
        if (!her) return;
        SetPlayerOverride(her);
        auto say = [](const char* what, bool ok) { Log("partner actions: %s: %s", what, ok ? "asked" : "not possible"); };
        if (down & kB) say(stance == 2 ? "prone" : stance == 1 ? "crouch" : "stand", Command(stance == 2 ? f.prone : stance == 1 ? f.crouch : f.stand));
        if (down & kA) say("jump", Command(f.jump));
        if (dodge) say("dodge", Queue(her, kDodge) && Queue(her, kDodgeEnd));
        else if (down & kX) say("punch", Queue(her, kPunch));
        if (down & kY) say("grab", Queue(her, kGrab));
        if (sprint) Sprint(her);
        if (down & kRT) say("throw", Throw(her));   // shots in the background never use the trigger (padFire)
        SetPlayerOverride(0);
    });
}
void PartnerActionsShutdown() {
    SetPadAim(false);
    if (!g_walkEntry.exchange(0)) return;
    Sleep(50); const uint8_t no = 0; SafeWrite(Find().walkTable + 0xC2, &no, 1);   // else she keeps walking
}
}
