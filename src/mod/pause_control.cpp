#include "mod/pause_control.h"
#include "mod/code_patch.h"
#include "mod/fiber_hook.h"
#include "mod/game_bridge.h"
#include "mod/log.h"
#include "mod/sigscan.h"
#include "hook/hook.h"
#include <windows.h>
#include <intrin.h>
#include <atomic>

namespace coop {
namespace {
using MenuOpen = bool (*)(void* menu, uint64_t a);
using SetClock = void (*)(uintptr_t frame, const void* handle, uint64_t command, uint8_t partial);
using ClearClock = void (*)(uintptr_t frame);
MenuOpen g_menuOpen = nullptr;
SetClock g_set = nullptr;
ClearClock g_clear = nullptr;
uintptr_t g_updateStart = 0, g_updateEnd = 0, g_background = 0;
uint32_t g_clockFlag = 0, g_focusSetting = 0x4574;
std::atomic<int> g_open{-1};
std::atomic<bool> g_run{false};
hook::Hook g_hook;
int g_state = 0;            // 1 found, -1 not found
int32_t g_ownFocus = -1;    // the player's own setting while ours is in place

// Two callers hear "no menu" while the game runs behind it: the clock that stops the world, and the main loop, which
// slows a game in the background down only while a menu is open. The menu itself and everything else get the truth.
bool HookedMenuOpen(void* menu, uint64_t a) {
    const auto from = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const bool open = g_menuOpen(menu, a);
    const bool clock = from >= g_updateStart && from < g_updateEnd;
    if (clock) g_open = open;
    return open && !(g_run && (clock || from == g_background));
}

RUNTIME_FUNCTION* Function(uintptr_t at) { DWORD64 base = 0; return RtlLookupFunctionEntry(at, &base, nullptr); }

bool Find() {
    const auto m = MainModule();
    const auto set = FindPattern(m, "C5 F8 10 02 41 80 F1 01 C6 81 ?? ?? 02 00 01");
    const auto clear = FindPattern(m, "48 83 EC 18 33 C0 66 C7 81 ?? ?? 02 00 00 00 48 89 04 24");
    const auto menu = FindPattern(m, "08 53 D7 40 2D 13 2D 1F");
    const auto background = FindPattern(m, "FF 92 38 02 00 00 84 C0 75 1E 33 D2 33 C9 E8 ?? ?? ?? ?? 48 8B C8 48 8B 10 FF 92 30 02 00 00");
    const auto update = FindFunctionByString(m, "FrameState::Update");
    Log("pause: set %d clear %d menu %d background %d update %d", !!set, !!clear, !!menu, !!background, !!update);
    if (!set || !clear || !menu || !background || !update) return false;
    auto* mf = Function(*menu); auto* uf = Function(*update);
    if (!mf || !uf) { Log("pause: no function table entry"); return false; }
    g_set = reinterpret_cast<SetClock>(*set); g_clear = reinterpret_cast<ClearClock>(*clear);
    g_clockFlag = *Read<uint32_t>(*set + 10);
    // The clock function can be split into several table entries; the call lies in the first 0x900 bytes after its start.
    g_updateStart = m.base + uf->BeginAddress; g_updateEnd = g_updateStart + 0x900; g_background = *background + 6;
    const uintptr_t target = m.base + mf->BeginAddress;
    uint8_t* slot = TrampolineSlot(target);
    if (!slot) return false;
    g_menuOpen = reinterpret_cast<MenuOpen>(slot + hook::kEntry);
    const auto st = hook::Install(reinterpret_cast<void*>(target), mf->EndAddress - mf->BeginAddress, reinterpret_cast<void*>(&HookedMenuOpen), slot,
                                  [](void* at, const void* b, size_t n) { return WriteCodeSafely(at, b, n); }, &g_hook);
    Log("pause: menu function %llx, hook %s", static_cast<unsigned long long>(target - m.base), hook::Name(st));
    return st == hook::Status::Ok;
}
} // namespace

bool PauseControlInit() { if (!g_state) g_state = Find() ? 1 : -1; return g_state == 1; }
int PauseMenuOpen() { return g_open; }

bool PauseWorldStopped(GameBridge& bridge) {
    const auto f = g_clockFlag ? bridge.Component(1) : 0;
    return f && Read<uint8_t>(f + g_clockFlag).value_or(0) != 0;
}

void PauseStopWorld(GameBridge& bridge, bool on) {
    const auto frame = bridge.Component(1);
    if (!frame || !PauseControlInit() || on == PauseWorldStopped(bridge)) return;
    if (!on) { g_clear(frame); Log("pause: the game goes on"); return; }
    const auto p = bridge.PlayerProcess(0);
    struct { uint64_t node; uint32_t id; uint32_t pad; } handle{};
    const auto node = p ? Read<uint64_t>(p + 0x80) : std::nullopt; const auto id = p ? Read<uint32_t>(p + 0x94) : std::nullopt;
    if (!node || !id) return;
    handle.node = *node; handle.id = *id;
    g_set(frame, &handle, 0, 0);
    Log("pause: the game stands still without a menu");
}

void PauseRunBehindMenu(bool on) { if (g_run.exchange(on) != on) Log("pause: behind our menu the game %s", on ? "goes on" : "stands still"); }

void PauseForceFocusSetting(GameBridge& bridge, bool on) {
    const auto info = bridge.Component(0);
    if (!info || on == (g_ownFocus >= 0)) return;
    const int32_t now = Read<int32_t>(info + g_focusSetting).value_or(-1);
    if (on) {
        if (now != 0 && now != 1) return;
        const int32_t off = 0;
        if (now && !SafeWrite(info + g_focusSetting, &off, 4)) return;
        g_ownFocus = now;
    } else {
        if (now == 0 && g_ownFocus) SafeWrite(info + g_focusSetting, &g_ownFocus, 4);
        g_ownFocus = -1;
    }
    Log("pause: 'pause on focus loss' %s (the player's own setting: %s)", on ? "off for this session" : "back", (on ? g_ownFocus : Read<int32_t>(info + g_focusSetting).value_or(-1)) ? "on" : "off");
}
void PauseControlShutdown(GameBridge& bridge) {
    if (g_state != 1) return;
    g_run = false;
    PauseStopWorld(bridge, false);
    PauseForceFocusSetting(bridge, false);
    WriteCodeSafely(g_hook.target, g_hook.original, hook::kPatch);
    g_state = 0; g_open = -1;
}
} // namespace coop
