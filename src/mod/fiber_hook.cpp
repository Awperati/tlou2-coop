#include <intrin.h>
#include "mod/fiber_hook.h"
#include "mod/log.h"
#include "mod/code_patch.h"
#include "core/clonedrive.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <mutex>

namespace coop {

namespace {
using IsDebugFn = bool (*)();
using SlotHasFn = bool (*)(int);
using SlotGetFn = void (*)(int, uint64_t*);

uintptr_t g_target = 0, g_handle = 0;
IsDebugFn g_isDebug = nullptr;
SlotHasFn g_slotHas = nullptr;
SlotGetFn g_slotGet = nullptr;
uint8_t g_saved[14];
std::atomic<bool> g_installed{false};
std::atomic<int> g_inside{0};

std::mutex g_mu;
// where: 0 any GetPlayer() caller, 1 task-update phase, 2 inside a script native call
struct Task { std::function<void()> fn; bool heavy; int where; };
std::deque<Task> g_queue;
std::atomic<bool> g_pending{false};
std::atomic<bool> g_scriptPending{false};
std::atomic<bool> g_draining{false};

uintptr_t CallTarget(uintptr_t call) {   // E8 rel32
    int32_t rel; std::memcpy(&rel, reinterpret_cast<void*>(call + 1), 4);
    return call + 5 + rel;
}

bool OnGameFiber() {
    auto fd = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->FiberData);
    return fd > 0x10000;
}

// Stack headroom of the calling fiber: rsp minus the reserved stack bottom
// (TEB DeallocationStack, offset 0x1478 on x64, swapped per fiber by Windows).
size_t StackHeadroom() {
    volatile char marker = 0;
    auto bottom = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uint8_t*>(NtCurrentTeb()) + 0x1478);
    auto here = reinterpret_cast<uintptr_t>(&marker);
    return (bottom && here > bottom) ? here - bottom : 0;
}

// Heavy calls (spawning) need a deep stack. Running them on a private stack hung the
// job system (2026-10-11), so instead wait for a GetPlayer() caller that has room.
constexpr size_t kHeavyHeadroom = 480u << 10;   // fiber stacks are ~512 KB; max seen 508 KB
constexpr size_t kLightHeadroom = 64u << 10;
std::atomic<size_t> g_maxRoom{0}, g_minRoom{~size_t(0)};
std::atomic<unsigned> g_drains{0}, g_ran{0};

void Drain(int site) {   // site: 0 GetPlayer, 1 task update, 2 script native
    bool expected = false;
    if (!g_draining.compare_exchange_strong(expected, true)) return;
    const size_t room = StackHeadroom();
    ++g_drains;
    if (room > g_maxRoom) g_maxRoom = room;
    if (room < g_minRoom) g_minRoom = room;
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard lk(g_mu);
            if (g_queue.empty()) { g_pending = false; g_scriptPending = false; break; }
            const Task& t = g_queue.front();
            // Heavy tasks (spawns, script natives) only run in the task-graph update phase,
            // where scripts normally call them: from arbitrary jobs, spawning tripped an
            // engine assert in a hash table another job was changing (crash 5).
            if (t.where == 2 && site != 2) break;                 // needs a live script context
            if (t.where == 1 && site == 0) break;
            if (t.heavy && room < kHeavyHeadroom) break;
            if (!t.heavy && room < kLightHeadroom) break;
            fn = std::move(g_queue.front().fn);
            g_queue.pop_front();
        }
        fn();
        ++g_ran;
    }
    g_draining = false;
}

// GetPlayer() override for this thread: script natives that act on "the player" (give-player-weapon
// and friends) call GetPlayer(); pointing it at player 1 for one call makes them act on the clone.
thread_local uintptr_t t_playerOverride = 0;
// Same behaviour as the game's GetPlayer() at rva 0xDA8A80.
extern "C" uintptr_t HookedGetPlayer() {
    if (t_playerOverride) return t_playerOverride;
    ++g_inside;
    if (g_pending && OnGameFiber()) Drain(0);
    uintptr_t result = 0;
    uint64_t v = 0;
    if (g_isDebug() && g_slotHas(14) && (g_slotGet(14, &v), v)) {
        result = v;
    } else {
        uintptr_t h = *reinterpret_cast<uintptr_t*>(g_handle);
        uint32_t id = *reinterpret_cast<uint32_t*>(g_handle + 8);
        if (h && id) {
            uintptr_t p = *reinterpret_cast<uintptr_t*>(h + 8);
            if (p && *reinterpret_cast<uint32_t*>(p + 0x94) == id) {
                *reinterpret_cast<uint8_t*>(p + 0x32) = 1;
                result = p;
            }
        }
    }
    --g_inside;
    return result;
}
// GameTaskGraphMgr::Update (rva 0x1B6FB00): runs once per frame in game-logic order.
// Its first 15 bytes are position-independent (mov rax,rsp; 3x mov [rax+x],reg).
constexpr size_t kPhaseStolen = 15;
uintptr_t g_phaseTarget = 0;
uint8_t g_phaseSaved[kPhaseStolen];
uint8_t* g_phaseTramp = nullptr;
std::atomic<bool> g_phaseInstalled{false};
using PhaseFn = bool (*)(void*);

extern "C" bool HookedTaskUpdate(void* self) {
    ++g_inside;
    if (g_pending && OnGameFiber()) Drain(1);
    bool r = reinterpret_cast<PhaseFn>(g_phaseTramp)(self);
    --g_inside;
    return r;
}
// NativeObject::Invoke (rva 0x160F950): the script VM calls every native through it, with the
// calling state script on the SsContext stack. Prologue: 7 pushes + sub rsp,40h = 15 bytes.
uintptr_t g_nativeTarget = 0;
uint8_t g_nativeSaved[15];
uint8_t* g_nativeTramp = nullptr;
std::atomic<bool> g_nativeInstalled{false};
using InvokeFn = char (*)(void*, void*, unsigned, void*, void*);
using SsContextFn = uintptr_t (*)();
SsContextFn g_ssContext = nullptr;   // rva 0x1D91F80
// A state script is running when the SsContext stack index (+896) is >= 0.
bool InStateScript() {
    if (!g_ssContext) return false;
    uintptr_t ctx = g_ssContext();
    return ctx && *reinterpret_cast<int32_t*>(ctx + 896) >= 0;
}

// Companion trace (2026-10-18): which script natives the level scripts call on one object
// (first argument == g_traceSid, e.g. 'dina'), so the companion's plot-area assistance can be
// mapped. Lock-free table of native objects with call counts; dumped by NativeTraceDump.
namespace {
std::atomic<uint64_t> g_traceSid{0};
constexpr int kTraceSlots = 256;
std::atomic<uintptr_t> g_traceObj[kTraceSlots];
std::atomic<uint32_t> g_traceCount[kTraceSlots];
void TraceNative(void* self, void* argv, unsigned argc) {
    uint64_t sid = g_traceSid.load(std::memory_order_relaxed);
    if (!sid || argc == 0 || !argv) return;
    uint64_t a0 = 0;
    __try { a0 = *reinterpret_cast<uint64_t*>(argv); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (a0 != sid) return;
    uintptr_t obj = reinterpret_cast<uintptr_t>(self);
    for (int i = 0; i < kTraceSlots; ++i) {
        uintptr_t cur = g_traceObj[i].load(std::memory_order_relaxed);
        if (cur == obj) { ++g_traceCount[i]; return; }
        if (cur == 0) {
            uintptr_t z = 0;
            if (g_traceObj[i].compare_exchange_strong(z, obj) || g_traceObj[i].load() == obj) { ++g_traceCount[i]; return; }
        }
    }
}
} // namespace
} // namespace (anonymous): the two below are public
void NativeTraceStart(uint64_t sid) { for (int i = 0; i < kTraceSlots; ++i) { g_traceObj[i] = 0; g_traceCount[i] = 0; } g_traceSid = sid; }
std::vector<std::pair<uintptr_t, uint32_t>> NativeTraceDump() {
    std::vector<std::pair<uintptr_t, uint32_t>> out;
    for (int i = 0; i < kTraceSlots; ++i) if (uintptr_t o = g_traceObj[i].load()) out.push_back({o, g_traceCount[i].load()});
    return out;
}
namespace {

extern "C" char HookedNativeInvoke(void* self, void* argv, unsigned argc, void* out, void* ctx) {
    ++g_inside;
    TraceNative(self, argv, argc);
    if (g_scriptPending && OnGameFiber() && InStateScript()) Drain(2);
    char r = reinterpret_cast<InvokeFn>(g_nativeTramp)(self, argv, argc, out, ctx);
    --g_inside;
    return r;
}

} // namespace
// Trampolines live in one executable pool per process that outlives a DLL instance (a named file
// mapping), one 128-byte slot per hooked address. A hot reload re-hooks the same addresses and gets
// the same slots back, so trampolines no longer pile up (one 64 KB VirtualAlloc reservation per hook
// per reload before, 2026-10-19 leak audit). Rewriting a slot writes the same bytes, which is safe
// even if a game thread is still inside it.
namespace {
constexpr size_t kTrampSlot = 128, kTrampPool = 64 * 1024;
uint8_t* g_trampPool = nullptr;
} // namespace
uint8_t* TrampolineSlot(uintptr_t target) {
    if (!g_trampPool) {
        // One view for the whole process: its address is kept in a process environment variable,
        // so a reloaded instance reuses the view instead of mapping another (and leaving a handle).
        wchar_t env[32] = {};
        if (GetEnvironmentVariableW(L"TLOU2COOP_TRAMP", env, 32)) {
            auto a = static_cast<uintptr_t>(wcstoull(env, nullptr, 16));
            MEMORY_BASIC_INFORMATION mb{};
            if (a && VirtualQuery(reinterpret_cast<void*>(a), &mb, sizeof(mb)) == sizeof(mb) && mb.State == MEM_COMMIT && mb.Type == MEM_MAPPED)
                g_trampPool = reinterpret_cast<uint8_t*>(a);
        }
    }
    if (!g_trampPool) {
        wchar_t name[64]; swprintf(name, 64, L"Local\\TLOU2Coop.Tramp.%lu", GetCurrentProcessId());
        HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, 0, static_cast<DWORD>(kTrampPool), name);
        if (!m) return nullptr;
        g_trampPool = static_cast<uint8_t*>(MapViewOfFile(m, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, kTrampPool));
        CloseHandle(m);   // the view keeps the mapping alive; never unmapped (game threads may run in it)
        if (!g_trampPool) return nullptr;
        wchar_t v[32]; swprintf(v, 32, L"%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_trampPool)));
        SetEnvironmentVariableW(L"TLOU2COOP_TRAMP", v);
    }
    for (size_t off = 0; off + kTrampSlot <= kTrampPool; off += kTrampSlot) {
        auto* slotTarget = reinterpret_cast<uintptr_t*>(g_trampPool + off);
        if (*slotTarget == target) return g_trampPool + off + 8;
        if (*slotTarget == 0) { *slotTarget = target; return g_trampPool + off + 8; }
    }
    return nullptr;
}
size_t TrampolineSlotsUsed() {
    if (!g_trampPool) return 0;
    size_t n = 0;
    for (size_t off = 0; off + kTrampSlot <= kTrampPool; off += kTrampSlot) if (*reinterpret_cast<uintptr_t*>(g_trampPool + off)) ++n;
    return n;
}
namespace {
bool InstallTrampoline(uintptr_t target, const uint8_t* expect, size_t stolen, void* hook, uint8_t* saved, uint8_t*& tramp) {
    if (std::memcmp(reinterpret_cast<void*>(target), expect, stolen) != 0) return false;
    tramp = TrampolineSlot(target);
    if (!tramp) return false;
    std::memcpy(tramp, reinterpret_cast<void*>(target), stolen);
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0};
    uintptr_t ret = target + stolen;
    std::memcpy(back + 6, &ret, 8);
    std::memcpy(tramp + stolen, back, sizeof(back));
    uint8_t jmp[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    auto h = reinterpret_cast<uintptr_t>(hook);
    std::memcpy(jmp + 2, &h, 8);
    std::memcpy(saved, reinterpret_cast<void*>(target), stolen);
    return WriteCodeSafely(reinterpret_cast<void*>(target), jmp, sizeof(jmp));   // threads may be running these bytes (code_patch.h)
}

void RemoveTrampoline(uintptr_t target, const uint8_t* saved, size_t stolen) {
    WriteCodeSafely(reinterpret_cast<void*>(target), saved, stolen);   // threads may be running these bytes (code_patch.h)
}
} // namespace

bool ScriptHookInstall(uintptr_t nativeInvoke, uintptr_t ssContextGetter) {
    g_ssContext = reinterpret_cast<SsContextFn>(ssContextGetter);
    if (g_nativeInstalled || !nativeInvoke) return g_nativeInstalled;
    static const uint8_t expect[] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40};
    if (!InstallTrampoline(nativeInvoke, expect, sizeof(expect), reinterpret_cast<void*>(&HookedNativeInvoke), g_nativeSaved, g_nativeTramp)) {
        Log("script hook: NativeObject::Invoke prologue changed, not hooking");
        return false;
    }
    g_nativeTarget = nativeInvoke;
    g_nativeInstalled = true;
    Log("script hook: NativeObject::Invoke hooked");
    return true;
}

// Player bump sender (rva 0xB3C330): (ctrl, npc, a3, a4, a5); returns 1 when nothing
// is bumped. It sends the "bump" event that makes the NPC step out of the player's way.
namespace {
using BumpFn = char (*)(void*, uintptr_t, void*, void*, void*);
uint8_t g_bumpSaved[13];
uint8_t* g_bumpTramp = nullptr;
uintptr_t g_bumpTarget = 0;
bool g_bumpInstalled = false;
std::atomic<uint32_t> g_noBumpId{0};
std::atomic<uint64_t> g_bumpsSkipped{0};
char HookedBump(void* ctrl, uintptr_t npc, void* a3, void* a4, void* a5) {
    uint32_t id = g_noBumpId.load();
    if (id && npc && *reinterpret_cast<const uint32_t*>(npc + 0x94) == id) { ++g_bumpsSkipped; return 1; }
    return reinterpret_cast<BumpFn>(g_bumpTramp)(ctrl, npc, a3, a4, a5);
}
} // namespace

// Engine print functions (variadic, args spilled to home space):
//   rva 0x156B280  script/error print ("Request queue is full. Can't load '%s'.")
//   rva 0x1240C70  debug TTY print
// The hook formats the message into the mod log when enabled, then calls the original.
// MSVC x64 va_list is a char* to 8-byte slots, so the 7 register/stack args are copied
// into an array and handed to vsnprintf (floats are duplicated in GPRs for varargs).
namespace {
using PrintFn = void (*)(const char*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
struct PrintHook { uintptr_t target = 0; uint8_t saved[15] = {}; uint8_t* tramp = nullptr; bool on = false; const char* tag = ""; };
PrintHook g_print[2];
std::atomic<int> g_printMode{0};   // 0 off, 1 filtered, 2 all
std::string g_printFilter;
std::mutex g_printMu;
thread_local bool t_inPrint = false;
void FormatSafe(char* buf, size_t n, const char* fmt, const uint64_t* args) {
    __try { _vsnprintf_s(buf, n, _TRUNCATE, fmt, reinterpret_cast<va_list>(const_cast<uint64_t*>(args))); }
    __except (EXCEPTION_EXECUTE_HANDLER) { strncpy_s(buf, n, fmt, _TRUNCATE); }
}
void EmitPrint(int which, const char* fmt, const uint64_t* args) {
    if (!g_printMode.load() || t_inPrint || !fmt) return;
    t_inPrint = true;
    char buf[1024];
    FormatSafe(buf, sizeof(buf), fmt, args);
    bool show = g_printMode.load() == 2;
    if (!show) { std::lock_guard lk(g_printMu); show = g_printFilter.empty() || std::strstr(buf, g_printFilter.c_str()); }
    if (show) {
        size_t n = std::strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        if (n) Log("engine[%s]: %s", g_print[which].tag, buf);
    }
    t_inPrint = false;
}
void HookedPrint0(const char* fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g) {
    uint64_t args[7] = {a, b, c, d, e, f, g};
    EmitPrint(0, fmt, args);
    reinterpret_cast<PrintFn>(g_print[0].tramp)(fmt, a, b, c, d, e, f, g);
}
void HookedPrint1(const char* fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g) {
    uint64_t args[7] = {a, b, c, d, e, f, g};
    EmitPrint(1, fmt, args);
    reinterpret_cast<PrintFn>(g_print[1].tramp)(fmt, a, b, c, d, e, f, g);
}
} // namespace

bool PrintHookInstall(uintptr_t scriptPrint, uintptr_t ttyPrint) {
    // mov r11,rsp; mov [r11+8],rcx; mov [r11+10h],rdx; mov [r11+18h],r8
    static const uint8_t e0[15] = {0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x4B, 0x08, 0x49, 0x89, 0x53, 0x10, 0x4D, 0x89, 0x43, 0x18};
    // mov [rsp+8],rcx; mov [rsp+10h],rdx; mov [rsp+18h],r8
    static const uint8_t e1[15] = {0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10, 0x4C, 0x89, 0x44, 0x24, 0x18};
    const uint8_t* ex[2] = {e0, e1};
    uintptr_t tg[2] = {scriptPrint, ttyPrint};
    void* hk[2] = {reinterpret_cast<void*>(&HookedPrint0), reinterpret_cast<void*>(&HookedPrint1)};
    const char* tags[2] = {"script", "tty"};
    int ok = 0;
    for (int i = 0; i < 2; ++i) {
        if (g_print[i].on || !tg[i]) continue;
        g_print[i].tag = tags[i];
        if (InstallTrampoline(tg[i], ex[i], 15, hk[i], g_print[i].saved, g_print[i].tramp)) {
            g_print[i].target = tg[i]; g_print[i].on = true; ++ok;
        } else {
            Log("print hook: %s prologue changed, not hooking", tags[i]);
        }
    }
    Log("print hook: %d of 2 engine print functions hooked", ok);
    return ok > 0;
}
void SetEngineLog(int mode, const std::string& filter) {
    { std::lock_guard lk(g_printMu); g_printFilter = filter; }
    g_printMode = mode;
}

// DialogManager::RequestDialog (rva 0x316C50):
//   (mgr, StringId64 dialog, int count, const StringId64 speakers[], FactDictionary*, ConversationHandle*, ctx, u8)
// Speakers are process names (e.g. "dina"); they become facts and pick the actor each
// line plays from. The hook logs requests and rewrites speakers through a remap table, so
// on the partner's PC "dina" can be voiced by their own player and the host's character
// by the body that represents the host.
namespace {
using DialogFn = uint64_t (*)(void*, uint64_t, int, const uint64_t*, void*, void*, void*, uint8_t);
uint8_t g_dlgSaved[15];
uint8_t* g_dlgTramp = nullptr;
uintptr_t g_dlgTarget = 0;
bool g_dlgInstalled = false;
std::mutex g_dlgMu;
std::vector<std::pair<uint64_t, uint64_t>> g_speakerMap;   // from -> to
std::atomic<bool> g_dlgLog{true};
std::string SidName(uint64_t sid) {
    static const char* known[] = {"player", "ellie", "dina", "jesse", "joel", "tommy", "lev", "yara", "abby", "manny",
                                  "mel", "owen", "nora", "jordan", "isaac", "maria", "jj", "dina-npc", "ellie-npc", "buddy"};
    for (const char* k : known) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (const char* c = k; *c; ++c) { h ^= static_cast<uint8_t>(*c); h *= 0x100000001b3ull; }
        if (h == sid) return k;
    }
    char b[24]; snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(sid)); return b;
}
uint64_t HookedRequestDialog(void* mgr, uint64_t dialog, int count, const uint64_t* speakers, void* facts, void* conv, void* ctx, uint8_t flag) {
    uint64_t local[8] = {};
    int n = count < 0 ? 0 : count > 7 ? 7 : count;
    std::string before, after;
    {
        std::lock_guard lk(g_dlgMu);
        for (int i = 0; i < n; ++i) {
            uint64_t s = speakers ? speakers[i] : 0;
            uint64_t t = s;
            for (auto& [from, to] : g_speakerMap) if (from == s) { t = to; break; }
            local[i] = t;
            before += " " + SidName(s);
            after += " " + SidName(t);
        }
    }
    if (g_dlgLog) Log("dialog: %s speakers%s%s%s", SidName(dialog).c_str(), before.c_str(), before == after ? "" : " ->", before == after ? "" : after.c_str());
    return reinterpret_cast<DialogFn>(g_dlgTramp)(mgr, dialog, count, n ? local : speakers, facts, conv, ctx, flag);
}
} // namespace

bool DialogHookInstall(uintptr_t target) {
    if (g_dlgInstalled || !target) return g_dlgInstalled;
    // mov [rsp+10h],rbx; mov [rsp+18h],rsi; mov [rsp+20h],rdi
    static const uint8_t expect[15] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedRequestDialog), g_dlgSaved, g_dlgTramp)) {
        Log("dialog hook: prologue changed, not hooking");
        return false;
    }
    g_dlgTarget = target;
    g_dlgInstalled = true;
    Log("dialog hook: DialogManager::RequestDialog hooked");
    return true;
}
// Every RequestDialog overload (the speaker-array ones, the FactDictionary one used by
// scripted conversations, the speaker-selector one) ends in sub_1403172A0(mgr, dialog,
// FactDictionary* facts, ...), which picks the speaking actors from the facts whose keys
// are the 7 speaker slots (qword_142B049E0). FactDictionary: +0 entries (24 bytes each:
// u64 key, 16-byte BoxedValue with the u64 value first), +16 count, +32 lock (sub_1412432F0
// lock / sub_141243A50 unlock, as overload 0x316C50 uses). Remapping the speaker values
// here covers every path; the 0x316C50 hook only saw one of them.
namespace {
using FactsFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint8_t);
using LockFn = void (*)(void*);
uint8_t g_factsSaved[14];
uint8_t* g_factsTramp = nullptr;
uintptr_t g_factsTarget = 0, g_factsLock = 0, g_factsUnlock = 0;
bool g_factsInstalled = false;
uint64_t g_speakerKeys[7] = {};
// Raw walk of the entries; no C++ objects here so __try is allowed.
int RemapSpeakerFacts(uint64_t facts, const std::pair<uint64_t, uint64_t>* map, size_t nmap, uint64_t* seen, uint64_t* now) {
    int n = 0;
    __try {
        uint8_t* e = *reinterpret_cast<uint8_t**>(facts);
        uint64_t cnt = *reinterpret_cast<uint64_t*>(facts + 16);
        for (uint64_t i = 0; e && i < cnt && i < 64; ++i, e += 24) {
            uint64_t key = *reinterpret_cast<uint64_t*>(e);
            int slot = -1;
            for (int k = 0; k < 7; ++k) if (g_speakerKeys[k] == key) slot = k;
            if (slot < 0) continue;
            uint64_t& v = *reinterpret_cast<uint64_t*>(e + 8);
            seen[slot] = v;
            for (size_t m = 0; m < nmap; ++m) if (map[m].first == v) { v = map[m].second; break; }
            now[slot] = v;
            ++n;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return n;
}
uintptr_t g_factsSpeaker = 0;   // sub_140313FB0(int slot, FactDictionary*) -> Process*
using SpeakerFn = uintptr_t (*)(int, uint64_t);
using ProcNameFn = const char* (*)(uintptr_t);
// Process name via vtable +40 (Process::GetName); raw calls only, so __try is allowed.
bool SpeakerActorRaw(uint64_t facts, uintptr_t* proc, char* name, size_t cap) {
    __try {
        *proc = reinterpret_cast<SpeakerFn>(g_factsSpeaker)(0, facts);
        if (*proc) {
            const char* n = (*reinterpret_cast<ProcNameFn**>(*proc))[5](*proc);
            for (size_t i = 0; n && i + 1 < cap && n[i]; ++i) { name[i] = n[i]; name[i + 1] = 0; }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
std::string SpeakerActorName(uint64_t facts) {
    uintptr_t proc = 0; char name[64] = {};
    if (!SpeakerActorRaw(facts, &proc, name, sizeof(name))) return "(fault)";
    if (!proc) return "(none)";
    char b[112]; snprintf(b, sizeof(b), "'%s' %p", name, reinterpret_cast<void*>(proc));
    return b;
}
uint64_t HookedDialogFacts(uint64_t mgr, uint64_t dialog, uint64_t facts, uint64_t a4, uint64_t a5, uint8_t a6) {
    if (facts) {
        std::vector<std::pair<uint64_t, uint64_t>> map;
        { std::lock_guard lk(g_dlgMu); map = g_speakerMap; }
        uint64_t seen[7] = {}, now[7] = {};
        reinterpret_cast<LockFn>(g_factsLock)(reinterpret_cast<void*>(facts + 32));
        int n = RemapSpeakerFacts(facts, map.data(), map.size(), seen, now);
        reinterpret_cast<LockFn>(g_factsUnlock)(reinterpret_cast<void*>(facts + 32));
        if (g_dlgLog) {
            std::string s;
            for (int k = 0; k < 7; ++k) if (seen[k]) s += " " + std::to_string(k) + "=" + SidName(seen[k]) + (now[k] != seen[k] ? "->" + SidName(now[k]) : "");
            // The actor the line plays from: sub_140313FB0(slot, facts) reads the slot's fact
            // and looks the name up with sub_141B05470 (process by name), as sub_1403172A0
            // and the vox request do. Logged as proof the remap reaches the actor.
            std::string actor = g_factsSpeaker ? SpeakerActorName(facts) : std::string();
            Log("dialog: %s speakers%s%s%s%s", SidName(dialog).c_str(), s.c_str(), n < 0 ? " (fault)" : "",
                actor.empty() ? "" : ", plays from ", actor.c_str());
        }
    }
    return reinterpret_cast<FactsFn>(g_factsTramp)(mgr, dialog, facts, a4, a5, a6);
}
} // namespace

// Barks and callouts don't go through DialogManager: an actor's own VoxController queues a
// RequestedVox in sub_140331A80(VoxController*, VoxParams*), and the line plays on the
// controller's owner (handle at +80 node / +88 id, process at node+8, id at process+148).
// So the facts remap misses them. This hook remembers each owner's controller by name and,
// when the speaker map sends that owner elsewhere (dina -> player), queues the request on
// the target's controller instead (once the target has been seen speaking).
namespace {
using VoxReqFn = uint64_t (*)(uint64_t, uint64_t);
uint8_t g_voxSaved[14];
uint8_t* g_voxTramp = nullptr;
uintptr_t g_voxTarget = 0;
bool g_voxInstalled = false;
std::map<uint64_t, uint64_t> g_voxCtrl;   // fnv(lower(owner name)) -> VoxController*
bool VoxOwnerRaw(uint64_t ctrl, char* name, size_t cap) {
    __try {
        uint64_t node = *reinterpret_cast<uint64_t*>(ctrl + 80);
        uint32_t id = *reinterpret_cast<uint32_t*>(ctrl + 88);
        if (!node || !id) return false;
        uint64_t proc = *reinterpret_cast<uint64_t*>(node + 8);
        if (!proc || *reinterpret_cast<uint32_t*>(proc + 148) != id) return false;
        const char* n = (*reinterpret_cast<ProcNameFn**>(proc))[5](proc);
        name[0] = 0;
        for (size_t i = 0; n && i + 1 < cap && n[i]; ++i) { name[i] = static_cast<char>(tolower(static_cast<unsigned char>(n[i]))); name[i + 1] = 0; }
        return name[0] != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint64_t Fnv(const char* s) { uint64_t h = 0xcbf29ce484222325ull; for (; *s; ++s) { h ^= static_cast<uint8_t>(*s); h *= 0x100000001b3ull; } return h; }
uint64_t HookedVoxRequest(uint64_t ctrl, uint64_t params) {
    char owner[64];
    uint64_t use = ctrl;
    if (ctrl && VoxOwnerRaw(ctrl, owner, sizeof(owner))) {
        uint64_t sid = Fnv(owner);
        uint64_t to = 0;
        {
            std::lock_guard lk(g_dlgMu);
            bool fresh = g_voxCtrl.find(sid) == g_voxCtrl.end() || g_voxCtrl[sid] != ctrl;
            g_voxCtrl[sid] = ctrl;
            if (fresh && g_dlgLog) Log("vox: '%s' controller %p", owner, reinterpret_cast<void*>(ctrl));
            for (auto& [from, dst] : g_speakerMap) if (from == sid) { to = dst; break; }
            if (to) {
                auto it = g_voxCtrl.find(to);
                if (it != g_voxCtrl.end()) use = it->second;
            }
        }
        if (to) {
            char tname[64];
            // The cached controller must still belong to the target (processes relocate).
            if (use == ctrl || !VoxOwnerRaw(use, tname, sizeof(tname)) || Fnv(tname) != to) {
                if (g_dlgLog) Log("vox: '%s' bark kept (target %s has no live controller yet)", owner, SidName(to).c_str());
                use = ctrl;
            } else if (g_dlgLog) {
                Log("vox: '%s' bark -> '%s'", owner, tname);
            }
        }
    }
    return reinterpret_cast<VoxReqFn>(g_voxTramp)(use, params);
}
} // namespace

// M7 (static RE 2026-10-15): GameSave::RememberCheckpoint (sub_141200770) writes every
// checkpoint; GameRestartCheckpoint(bool, bool) (sub_14105F4E0) restarts from one (pause
// menu, death, task-restart-from-continue). Log-only for now: they count calls, which the
// main loop turns into CheckpointWritten / CheckpointRestart messages.
namespace {
// Forward 12 integer args: the callers of RememberCheckpoint also pass arguments on the
// stack ([rsp+20h] and up, seen at 0x1410427F7), and a 4-arg hook dropped them. The 19:15
// crash (null+0x224 in the job system) followed a checkpoint with the 4-arg version.
// Integer/pointer args only: none of the first four is a float.
using Fwd12 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint8_t g_cpSaved[14], g_rsSaved[15];
uint8_t* g_cpTramp = nullptr;
uint8_t* g_rsTramp = nullptr;
uintptr_t g_cpTarget = 0, g_rsTarget = 0;
bool g_cpInstalled = false, g_rsInstalled = false;
std::atomic<uint32_t> g_cpCount{0}, g_rsCount{0};
uint64_t HookedRememberCheckpoint(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                                  uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12) {
    uint64_t r = reinterpret_cast<Fwd12>(g_cpTramp)(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
    ++g_cpCount;   // logged from the main loop, not here: keep the save path untouched
    return r;
}
// GameRestartEncounter(bool, bool) (sub_14105F8F0): the second restart path (pause menu "Restart
// Encounter", native task-restart-encounter 0x4274D0). Static RE 2026-10-19: GameRestartCheckpoint's
// only callers are the menu message-box handlers, the save-slot load (sub_1403678F0) and the native
// task-restart-from-continue; the encounter restart did not reach our hook, so it counts here too.
uint8_t* g_reTramp = nullptr;
uint8_t g_reSaved[16];
uintptr_t g_reTarget = 0;
uint64_t HookedRestartEncounter(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                                uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12) {
    ++g_rsCount;
    return reinterpret_cast<Fwd12>(g_reTramp)(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}
uint64_t HookedRestartCheckpoint(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                                 uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12) {
    ++g_rsCount;
    return reinterpret_cast<Fwd12>(g_rsTramp)(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}
} // namespace

bool CheckpointHooksInstall(uintptr_t remember, uintptr_t restart) {
    // mov [rsp+10h],rbx; push rbp; push rsi; push rdi; push r12; push r13; push r14
    static const uint8_t cpExpect[14] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56};
    // mov [rsp+18h],rdi; push rbp; push r14; push r15; lea rbp,[rsp-47h]
    static const uint8_t rsExpect[15] = {0x48, 0x89, 0x7C, 0x24, 0x18, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xB9};
    if (!g_cpInstalled && remember) {
        if (InstallTrampoline(remember, cpExpect, sizeof(cpExpect), reinterpret_cast<void*>(&HookedRememberCheckpoint), g_cpSaved, g_cpTramp)) {
            g_cpTarget = remember; g_cpInstalled = true; Log("checkpoint hook: GameSave::RememberCheckpoint hooked");
        } else Log("checkpoint hook: RememberCheckpoint prologue changed, not hooking");
    }
    if (!g_rsInstalled && restart) {
        if (InstallTrampoline(restart, rsExpect, sizeof(rsExpect), reinterpret_cast<void*>(&HookedRestartCheckpoint), g_rsSaved, g_rsTramp)) {
            g_rsTarget = restart; g_rsInstalled = true; Log("checkpoint hook: GameRestartCheckpoint hooked");
        } else Log("checkpoint hook: GameRestartCheckpoint prologue changed, not hooking");
    }
    return g_cpInstalled && g_rsInstalled;
}
bool RestartEncounterHookInstall(uintptr_t target) {
    if (g_reTarget) return true;
    // mov [rsp+10h],rbx; push rbp; push rdi; push r14; sub rsp,90h
    static const uint8_t expect[16] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedRestartEncounter), g_reSaved, g_reTramp)) {
        Log("checkpoint hook: GameRestartEncounter prologue changed, not hooking"); return false;
    }
    g_reTarget = target;
    Log("checkpoint hook: GameRestartEncounter hooked (counts as a restart)");
    return true;
}
uint32_t CheckpointWrites() { return g_cpCount.load(); }
uint32_t CheckpointRestarts() { return g_rsCount.load(); }

// Demeanor override (2026-10-17): in the infected tunnels a level script kept the puppet
// companion crouched; npc-set-demeanor read back 3 half a second after setting 0. Both engine
// setters (forced sub_141D4A120, normal sub_141D51060; Npc*, demeanor, blend) are hooked: for
// the puppet NPC the demeanor the partner's stance asks for wins. Their prologue ends in a
// RIP-relative load (mov rax,[rip+d], the stack cookie), so the trampoline rebuilds it.
namespace {
using DemFn = uint64_t (*)(uint64_t npc, int dem, uint32_t blend);
uint8_t* g_demTramp[2] = {};
uint8_t g_demSaved[2][15];
uintptr_t g_demTarget[2] = {};
std::atomic<uintptr_t> g_demNpc{0};
std::atomic<int> g_demWant{-1};
std::atomic<uint32_t> g_demOverrides{0};
std::atomic<uintptr_t> g_demLastCaller{0};
std::atomic<int> g_demGameAsked{-1};   // what the game last asked for on the puppet NPC
uint64_t DemCommon(int i, uint64_t npc, int dem, uint32_t blend, uintptr_t caller) {
    int want = g_demWant.load();
    if (npc && npc == g_demNpc.load()) g_demGameAsked = dem;
    if (want >= 0 && npc && npc == g_demNpc.load() && dem != want) {
        ++g_demOverrides;
        g_demLastCaller = caller;
        dem = want;
    }
    return reinterpret_cast<DemFn>(g_demTramp[i])(npc, dem, blend);
}
uint64_t HookedDemForce(uint64_t npc, int dem, uint32_t blend) { return DemCommon(0, npc, dem, blend, reinterpret_cast<uintptr_t>(_ReturnAddress())); }
uint64_t HookedDemNormal(uint64_t npc, int dem, uint32_t blend) { return DemCommon(1, npc, dem, blend, reinterpret_cast<uintptr_t>(_ReturnAddress())); }

// Steals `prefixLen` plain bytes plus the mov rax,[rip+disp32] after them, and rebuilds that
// load from the absolute address. Fills tramp/saved; returns the stolen length (0 = mismatch).
size_t InstallRipMovTrampolineEx(uintptr_t target, const uint8_t* prefix, size_t prefixLen, void* hook, uint8_t*& tramp, uint8_t* saved) {
    auto* t = reinterpret_cast<uint8_t*>(target);
    static const uint8_t movRip[3] = {0x48, 0x8B, 0x05};
    if (std::memcmp(t, prefix, prefixLen) != 0 || std::memcmp(t + prefixLen, movRip, 3) != 0) return 0;
    size_t stolen = prefixLen + 7;
    int32_t disp; std::memcpy(&disp, t + prefixLen + 3, 4);
    uintptr_t abs = target + stolen + disp;
    uint8_t* tr = TrampolineSlot(target);
    if (!tr) return 0;
    size_t k = 0;
    std::memcpy(tr, t, prefixLen); k = prefixLen;
    tr[k++] = 0x48; tr[k++] = 0xB8; std::memcpy(tr + k, &abs, 8); k += 8;   // mov rax, abs
    tr[k++] = 0x48; tr[k++] = 0x8B; tr[k++] = 0x00;                   // mov rax, [rax]
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0};
    uintptr_t ret = target + stolen;
    std::memcpy(back + 6, &ret, 8);
    std::memcpy(tr + k, back, sizeof(back));
    std::memcpy(saved, t, stolen);
    uint8_t jmp[24];
    std::memset(jmp, 0x90, sizeof(jmp));
    jmp[0] = 0x48; jmp[1] = 0xB8;
    auto h = reinterpret_cast<uintptr_t>(hook);
    std::memcpy(jmp + 2, &h, 8);
    jmp[10] = 0xFF; jmp[11] = 0xE0;
    tramp = tr;
    WriteCodeSafely(t, jmp, stolen);   // threads may be running these bytes (code_patch.h)
    return stolen;
}

bool InstallRipMovTrampoline(int i, uintptr_t target, uint8_t subImm, void* hook) {
    const uint8_t prefix[8] = {0x40, 0x53, 0x55, 0x57, 0x48, 0x83, 0xEC, subImm};   // push rbx/rbp/rdi; sub rsp,imm8
    if (!InstallRipMovTrampolineEx(target, prefix, sizeof(prefix), hook, g_demTramp[i], g_demSaved[i])) return false;
    g_demTarget[i] = target;
    return true;
}

// Process::SetUserId (sub_14133EC60; process, id, ?, id). Player::Init gives a player with
// index > 0 the id 0 (only index 0 has an entry, 'player'), which asserts "Invalid user id"
// (crash 2026-10-17 18:06). While g_userIdFix is set, an id of 0 becomes that id instead.
using SetUidFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
uint8_t* g_uidTramp = nullptr;
uint8_t g_uidSaved[17];
uintptr_t g_uidTarget = 0;
std::atomic<uint64_t> g_userIdFix{0};
uint64_t HookedSetUserId(uint64_t proc, uint64_t id, uint64_t a3, uint64_t id2) {
    uint64_t fix = g_userIdFix.load();
    if (fix && id == 0) { id = fix; id2 = fix; }
    return reinterpret_cast<SetUidFn>(g_uidTramp)(proc, id, a3, id2);
}
} // namespace

bool DemeanorHooksInstall(uintptr_t forced, uintptr_t normal) {
    bool a = g_demTarget[0] || InstallRipMovTrampoline(0, forced, 0x40, reinterpret_cast<void*>(&HookedDemForce));
    bool b = g_demTarget[1] || InstallRipMovTrampoline(1, normal, 0x30, reinterpret_cast<void*>(&HookedDemNormal));
    Log("demeanor hooks: forced %s, normal %s", a ? "hooked" : "prologue changed", b ? "hooked" : "prologue changed");
    return a && b;
}
void DemeanorHooksRemove() {
    for (int i = 0; i < 2; ++i) if (g_demTarget[i]) { RemoveTrampoline(g_demTarget[i], g_demSaved[i], 15); g_demTarget[i] = 0; }
}
// Player::Active::Update (0xAD61E0, this = state, player = *(this+8)): counts calls per player,
// to see whether a spawned second player is updated at all (2026-10-18).
namespace {
using ActFn = uint64_t (*)(uint64_t);
uint8_t* g_actTramp = nullptr;
uint8_t g_actSaved[15];
uintptr_t g_actTarget = 0;
std::atomic<uintptr_t> g_actPlayer[4];
std::atomic<uint32_t> g_actCount[4];
std::atomic<bool> g_cloneStickOn{false};
std::atomic<float> g_cloneStickX{0}, g_cloneStickZ{0};
std::atomic<bool> g_cloneAimHeld{false};   // combat sync: her NdPlayerJoypad aim bytes (SetCloneAimHeld)
} // namespace
// The player whose Player::Active::Update is running on this thread (-1 outside one).
thread_local int t_updatingPlayer = -1;
namespace {
// Clone facing, written right after player 1's own update every frame (2026-10-19): writes from
// our tick landed between frames and the engine turned her back each frame (jitter, user 09:22).
std::atomic<bool> g_faceOn{false};
std::atomic<float> g_faceYaw{0};
std::atomic<uint32_t> g_faceRotOff{0};
void WriteCloneFacing(uintptr_t pl) {
    uint32_t off = g_faceRotOff.load();
    if (!off) return;
    float y = g_faceYaw.load();
    Quat q = {0.f, std::sin(y * 0.5f), 0.f, std::cos(y * 0.5f)};
    __try {
        // Her rotation is relative to the object she stands on (WorldRot in game_bridge.cpp).
        Quat base = *reinterpret_cast<Quat*>(pl + off - 32);
        if (IsRotation(base)) q = Mul({-base.x, -base.y, -base.z, base.w}, q);
        std::memcpy(reinterpret_cast<void*>(pl + off), &q, sizeof(q));
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
uint64_t HookedActiveUpdate(uint64_t self) {
    uintptr_t pl = 0;
    __try { pl = *reinterpret_cast<uintptr_t*>(self + 8); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    // Clone drive: the other player's world stick goes straight into player 1's NdPlayerJoypad
    // world stick (Player+19632 +0xD0, x y z) right before its update reads it.
    if (pl && g_cloneStickOn.load()) {
        __try {
            if (*reinterpret_cast<int*>(pl + 21800) == 1) {
                float* w = reinterpret_cast<float*>(pl + 19632 + 0xD0);
                w[0] = g_cloneStickX.load(); w[1] = 0.f; w[2] = g_cloneStickZ.load();
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    // Combat sync: her aim as the joypad update leaves it (sub_140BE59F0: +662 aim wanted from the "aim" action,
    // +660 aim held, +661 last frame's), written like the world stick. Her LT never reached them while the game
    // was behind other windows (10-21 08:15, aim byte 0); the action query sub_141D96F20 bails on a global input
    // check (component 2 vfunc +24), likely that.
    if (pl && g_cloneAimHeld.load()) {
        __try {
            if (*reinterpret_cast<int*>(pl + 21800) == 1) {
                uint8_t* j = reinterpret_cast<uint8_t*>(pl + 19632);
                j[661] = j[660]; j[662] = 1; j[660] = 1;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    for (int i = 0; i < 4; ++i) {
        uintptr_t cur = g_actPlayer[i].load();
        if (cur == pl) { ++g_actCount[i]; break; }
        if (cur == 0) { uintptr_t z = 0; if (g_actPlayer[i].compare_exchange_strong(z, pl) || g_actPlayer[i].load() == pl) { ++g_actCount[i]; break; } }
    }
    int idx = -1;
    if (pl) { __try { idx = *reinterpret_cast<int*>(pl + 21800); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    int prev = t_updatingPlayer;
    t_updatingPlayer = idx;
    // Only after her update: writing before it too stopped her stick input (engine world 0, 09:36).
    uint64_t r = reinterpret_cast<ActFn>(g_actTramp)(self);
    if (idx == 1 && g_faceOn.load()) WriteCloneFacing(pl);   // after: what is drawn this frame
    t_updatingPlayer = prev;
    return r;
}
} // namespace

bool ActiveUpdateHookInstall(uintptr_t target) {
    if (g_actTarget) return true;
    // mov [rsp+10h],rbx; mov [rsp+18h],rsi; mov [rsp+20h],rdi
    static const uint8_t expect[15] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedActiveUpdate), g_actSaved, g_actTramp)) {
        Log("active hook: prologue changed, not hooking");
        return false;
    }
    g_actTarget = target;
    Log("active hook: Player::Active::Update hooked");
    return true;
}
void SetCloneWorldStick(bool on, float x, float z) { g_cloneStickX = x; g_cloneStickZ = z; g_cloneStickOn = on; }
void SetCloneAimHeld(bool on) { g_cloneAimHeld = on; }

std::string ActiveUpdateCounts() {
    std::string out;
    for (int i = 0; i < 4; ++i) {
        uintptr_t p = g_actPlayer[i].exchange(0);
        uint32_t n = g_actCount[i].exchange(0);
        if (!p) continue;
        char b[64]; snprintf(b, sizeof(b), " %p:%u", reinterpret_cast<void*>(p), n);
        out += b;
    }
    return out.empty() ? std::string(" none") : out;
}

// CameraControlStrafe::UpdateCameraAssist (0x8215E0; const Player*, ...): with a pad driving
// it, the second player ran it and crashed on null+0x80 (pad-mirror test, 2026-10-18 07:39).
// That camera belongs to player 0; skip it for any player whose index (+21800) is not 0.
namespace {
uint8_t* g_camTramp = nullptr;
uint8_t g_camSaved[18];
uintptr_t g_camTarget = 0;
std::atomic<uint32_t> g_camSkips{0};
std::atomic<uint32_t> g_camFaults{0};
uint64_t HookedCamAssist(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                         uint64_t a7, uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12) {
    int idx = 0;
    __try { idx = a1 ? *reinterpret_cast<int*>(a1 + 21800) : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (idx != 0) { ++g_camSkips; return 0; }
    // PC B 10-20 07:20:35: after the game removed a clone that fell out of the world, player 0's camera assist
    // still followed her and read a null player (AV in sub_14133D450 via the locator, stack through 0x821A57).
    // Skip this frame's assist instead of taking the game down; the clone is respawned right after.
    __try {
        return reinterpret_cast<Fwd12>(g_camTramp)(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        ++g_camFaults;
        return 0;
    }
}
} // namespace

bool CamAssistHookInstall(uintptr_t target) {
    if (g_camTarget) return true;
    // mov rax,rsp; mov [rax+20h],rbx; push rbp/rsi/rdi/r12/r13/r14/r15
    static const uint8_t expect[18] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedCamAssist), g_camSaved, g_camTramp)) {
        Log("camassist hook: prologue changed, not hooking");
        return false;
    }
    g_camTarget = target;
    Log("camassist hook: CameraControlStrafe::UpdateCameraAssist hooked (player 0 only)");
    return true;
}
uint32_t CamAssistSkips() { return g_camSkips.load(); }
uint32_t CamAssistFaults() { return g_camFaults.load(); }

// Melee with a second player. Three places in the game know only one:
// - The melee camera asks where its player is in the move (sub_140ED9BF0) for the active player, not for the one who is
//   in the move. An enemy who grabbed player 1 crashed the game there on a null read (0xED9C9F).
// - The job that kicks the players' melee probes (sub_140EC4E50; controller Player+0x3108, vfuncs +0x168 and +0x178)
//   and lists them for its later wait goes up to the player count, which is 1 in the story. Player 1's entry stayed
//   empty and the first enemy looking for a melee move near her read through it (0xE4EBE0).
// - "Which buttons are taken away from this command" (sub_141589350) asks the one command manager, which follows
//   player 0: while player 0 aimed, player 1 could not punch.
namespace {
using MovePoseFn = float* (*)(uintptr_t move, float* out, uintptr_t player, float t);
using MeleeKickFn = void (*)(uintptr_t controller);
using TakenFn = uint64_t (*)(uintptr_t slot, uint64_t* out, uint64_t command, const uint8_t* binding);
uint8_t *g_poseTramp = nullptr, *g_kickTramp = nullptr, *g_takenTramp = nullptr;
uint8_t g_poseSaved[19], g_kickSaved[15], g_takenSaved[14];
MeleeAddresses g_melee{};
int PlayerIndexOfProc(uintptr_t p, uint64_t* typeOut);   // below
float* HookedMovePose(uintptr_t move, float* out, uintptr_t player, float t) {
    if (!reinterpret_cast<uintptr_t (*)(uintptr_t, uintptr_t)>(g_melee.findInMove)(move, player)) {
        player = reinterpret_cast<uintptr_t (*)(uintptr_t)>(g_melee.playerInMove)(move);
        if (!player) { static const float none[8] = {0, 0, 0, 0, 0, 0, 0, 1}; std::memcpy(out, none, sizeof(none)); return out; }   // the game's own "not found"
    }
    return reinterpret_cast<MovePoseFn>(g_poseTramp)(move, out, player, t);
}
void HookedMeleeKick(uintptr_t controller) {
    reinterpret_cast<MeleeKickFn>(g_kickTramp)(controller);
    if (PlayerIndexOfProc(*reinterpret_cast<uintptr_t*>(controller + 0x118), nullptr) != 0) return;
    uintptr_t p1 = reinterpret_cast<uintptr_t (*)(int)>(g_melee.playerAt)(1);
    uintptr_t her = p1 ? *reinterpret_cast<uintptr_t*>(p1 + 0x3108) : 0;
    if (!her || !*reinterpret_cast<uintptr_t*>(her + 0x150)) return;
    reinterpret_cast<MeleeKickFn>(*reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(her) + 0x168))(her);
    reinterpret_cast<MeleeKickFn>(g_kickTramp)(her);
    // The loop reads the count again after this call and appends player 0 behind her.
    int n = (*reinterpret_cast<int*>(g_melee.kickedCount))++;
    *reinterpret_cast<uint64_t*>(g_melee.kicked + n * 16) = *reinterpret_cast<uint64_t*>(p1 + 0x80);
    *reinterpret_cast<uint32_t*>(g_melee.kicked + n * 16 + 8) = *reinterpret_cast<uint32_t*>(p1 + 0x94);
}
// For player 1's pad the binding goes in without its input list (+0x30): the manager then takes nothing away, and the
// masks of her own slot still count.
uint64_t HookedTaken(uintptr_t slot, uint64_t* out, uint64_t command, const uint8_t* binding) {
    if (!binding || slot != reinterpret_cast<uintptr_t (*)(int, int)>(g_melee.component)(1, 0) + 0x520 + 3 * 0x2570)
        return reinterpret_cast<TakenFn>(g_takenTramp)(slot, out, command, binding);
    alignas(16) uint8_t copy[0x90];
    std::memcpy(copy, binding, sizeof(copy)); std::memset(copy + 0x30, 0, 8);
    return reinterpret_cast<TakenFn>(g_takenTramp)(slot, out, command, copy);
}
} // namespace

bool MeleeHooksInstall(const MeleeAddresses& a) {
    // push rbx/rsi/rdi/r14; sub rsp,98h; vmovaps [rsp+70h],xmm7
    static const uint8_t exP[19] = {0x40, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00, 0xC5, 0xF8, 0x29, 0x7C, 0x24, 0x70};
    // mov rcx,[rcx+150h]; mov rax,[rcx]; jmp [rax+10h]; int3
    static const uint8_t exK[15] = {0x48, 0x8B, 0x89, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x01, 0x48, 0xFF, 0x60, 0x10, 0xCC};
    // push rbx/rsi/rdi/r14/r15; sub rsp,40h; xor esi,esi
    static const uint8_t exT[14] = {0x40, 0x53, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x33, 0xF6};
    g_melee = a;
    bool pose = g_poseTramp || InstallTrampoline(a.movePose, exP, sizeof(exP), reinterpret_cast<void*>(&HookedMovePose), g_poseSaved, g_poseTramp);
    bool kick = g_kickTramp || InstallTrampoline(a.meleeKick, exK, sizeof(exK), reinterpret_cast<void*>(&HookedMeleeKick), g_kickSaved, g_kickTramp);
    bool taken = g_takenTramp || InstallTrampoline(a.takenAway, exT, sizeof(exT), reinterpret_cast<void*>(&HookedTaken), g_takenSaved, g_takenTramp);
    Log("melee hooks: grab camera %s, probes %s, buttons %s", pose ? "hooked" : "NOT hooked", kick ? "hooked" : "NOT hooked", taken ? "hooked" : "NOT hooked");
    return pose && kick && taken;
}

// Player state camera pick (sub_140C5A3B0, vtable method; this = state, out = camera id hash). It
// reads a camera controller at this+224 that player 1 does not have: the clone going prone
// crashed on a null read there (12:06, crawl on PC A). A zero id is a normal answer of this
// function (it returns 0 itself when the controller says so), so give 0 when there is none.
namespace {
using CamPickFn = uint64_t* (*)(uint64_t self, uint64_t* out);
uint8_t* g_pickTramp = nullptr;
uint8_t g_pickSaved[12];
uintptr_t g_pickTarget = 0;
std::atomic<uint32_t> g_pickSkips{0};
uint64_t* HookedCamPick(uint64_t self, uint64_t* out) {
    uint64_t ctl = 1;
    __try { ctl = self ? *reinterpret_cast<uint64_t*>(self + 224) : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { ctl = 0; }
    if (!ctl) { ++g_pickSkips; if (out) *out = 0; return out; }
    return reinterpret_cast<CamPickFn>(g_pickTramp)(self, out);
}
} // namespace

bool CamPickHookInstall(uintptr_t target) {
    if (g_pickTarget) return true;
    // mov [rsp+20h],rbx; push rbp/rsi/rdi; sub rsp,60h
    static const uint8_t expect[12] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedCamPick), g_pickSaved, g_pickTramp)) {
        Log("campick hook: prologue changed, not hooking");
        return false;
    }
    g_pickTarget = target;
    Log("campick hook: player state camera pick guarded (no controller -> no camera)");
    return true;
}
uint32_t CamPickSkips() { return g_pickSkips.load(); }

// LevelMgr level-loaded listeners: an intrusive list (node +8 next, +16 prev; sentinel at
// LevelMgr+0x481568). sub_141A4D870 links a node at the head, sub_141A4E210 unlinks it and zeroes
// next/prev. A singleton process links one static node (0x1437FF478) in its Init; spawning player 1
// ran that Init a second time, the node got linked twice (next = itself) and the next level load
// spun forever in LevelMgr::OnLoadLevel (hang 12:42:55, live dump; then "device removed" crash).
// Guards: do not link a node that is already in the list; do not unlink a node that is not linked.
namespace {
using ListenFn = uint64_t (*)(uint64_t mgr, uint64_t node);
uint8_t* g_addTramp = nullptr; uint8_t* g_remTramp = nullptr;
uint8_t g_addSaved[13], g_remSaved[12];
uintptr_t g_addTarget = 0, g_remTarget = 0;
std::atomic<uint32_t> g_addSkips{0}, g_remSkips{0};
uint64_t HookedListenAdd(uint64_t mgr, uint64_t node) {
    bool linked = false;
    __try {
        uint64_t sent = mgr + 0x481568, n = *reinterpret_cast<uint64_t*>(sent + 8);
        for (int i = 0; n && n != sent && i < 100000; ++i, n = *reinterpret_cast<uint64_t*>(n + 8))
            if (n == node) { linked = true; break; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (linked) { if (++g_addSkips <= 5) Log("level listener: node %016llx already linked, not linking again", static_cast<unsigned long long>(node)); return 0; }
    return reinterpret_cast<ListenFn>(g_addTramp)(mgr, node);
}
uint64_t HookedListenRemove(uint64_t mgr, uint64_t node) {
    uint64_t next = 0, prev = 0;
    __try { next = *reinterpret_cast<uint64_t*>(node + 8); prev = *reinterpret_cast<uint64_t*>(node + 16); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (!next || !prev) { if (++g_remSkips <= 5) Log("level listener: node %016llx not linked, not unlinking", static_cast<unsigned long long>(node)); return 0; }
    return reinterpret_cast<ListenFn>(g_remTramp)(mgr, node);
}
} // namespace

bool LevelListenerHooksInstall(uintptr_t add, uintptr_t remove) {
    if (g_addTarget) return true;
    // lea r8,[rdx+8]; xor eax,eax; test r8,r8; cmovz rdx,rax
    static const uint8_t addExpect[13] = {0x4C, 0x8D, 0x42, 0x08, 0x33, 0xC0, 0x4D, 0x85, 0xC0, 0x48, 0x0F, 0x44, 0xD0};
    // mov rcx,[rdx+8]; mov rax,[rdx+10h]; mov [rcx+10h],rax
    static const uint8_t remExpect[12] = {0x48, 0x8B, 0x4A, 0x08, 0x48, 0x8B, 0x42, 0x10, 0x48, 0x89, 0x41, 0x10};
    if (!InstallTrampoline(add, addExpect, sizeof(addExpect), reinterpret_cast<void*>(&HookedListenAdd), g_addSaved, g_addTramp)) {
        Log("level listener hooks: add prologue changed, not hooking"); return false;
    }
    g_addTarget = add;
    if (InstallTrampoline(remove, remExpect, sizeof(remExpect), reinterpret_cast<void*>(&HookedListenRemove), g_remSaved, g_remTramp)) g_remTarget = remove;
    Log("level listener hooks: double link / unlink guarded (add %d, remove %d)", 1, g_remTarget ? 1 : 0);
    return true;
}
// NearbyEdgeMgr (character subsystem, nearby-edge-mgr.cpp): each frame it gathers the traversal edges near its
// character into a list in short-lived frame memory (allocator 20, SubsystemPreProcessUpdate rva 0xA84010) and
// swaps it in at +0xF0 (SubsystemUpdate rva 0xA842A0). PC A crashed 10-21 07:47 in NotifyFeatureDbLogout
// (rva 0xA83F30) while a pause-menu load unloaded the level with the clone alive: a manager's +0xF0 list held
// reused frame memory (items pointer 0xc1400000c2c00000, two floats). Loads that removed the clone first never
// crashed. Before the logout walks a list it is checked; one that cannot be a list is dropped (the next update
// swaps a fresh one in) and logged with the manager's owner process (sub_141C129D0).
namespace {
using EdgeLogoutFn = void (*)(uint64_t mgr, uint64_t db);
using EdgeOwnerFn = uint64_t (*)(uint64_t mgr);
uint8_t* g_edgeTramp = nullptr;
uint8_t g_edgeSaved[15];
uintptr_t g_edgeTarget = 0;
EdgeOwnerFn g_edgeOwner = nullptr;
std::atomic<uint32_t> g_edgeDrops{0};
// List: +0 count (u32), +8 items (64 bytes each).
bool EdgeListReadable(uint64_t list) {
    __try {
        uint32_t n = *reinterpret_cast<volatile uint32_t*>(list);
        if (n == 0) return true;
        uint64_t items = *reinterpret_cast<volatile uint64_t*>(list + 8);
        if (n > 65536 || !items) return false;
        volatile uint64_t first = *reinterpret_cast<volatile uint64_t*>(items);
        volatile uint64_t last = *reinterpret_cast<volatile uint64_t*>(items + (static_cast<uint64_t>(n) - 1) * 64 + 56);
        (void)first; (void)last;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint64_t EdgeOwner(uint64_t mgr) {
    __try { return g_edgeOwner ? g_edgeOwner(mgr) : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
void HookedEdgeLogout(uint64_t mgr, uint64_t db) {
    uint64_t list = 0;
    __try { list = *reinterpret_cast<volatile uint64_t*>(mgr + 0xF0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (list && !EdgeListReadable(list)) {
        *reinterpret_cast<uint64_t*>(mgr + 0xF0) = 0;
        if (++g_edgeDrops <= 10) Log("edge logout: dropped a broken nearby-edge list %016llx (manager %016llx, owner process %016llx)",
            static_cast<unsigned long long>(list), static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(EdgeOwner(mgr)));
    }
    reinterpret_cast<EdgeLogoutFn>(g_edgeTramp)(mgr, db);
}
} // namespace

// Game load requests (sub_141B6F4D0 on the game-flow object 0x149334570, a2 = mode; called by task play,
// checkpoint and encounter restarts, menu loads). A load respawns player 0, and the game asserts when that
// happens with a player 1 alive (rva 0x12541C4: PC B 10-21 07:14:55, PC A 07:53:39 after a pause-menu load).
// Our own section jump removed the clone first; a menu load did not. The callback removes her at the request.
namespace {
using LoadRequestFn = uint64_t (*)(uint64_t flow, uint64_t mode, uint64_t a3, uint64_t a4);
uint8_t* g_lrTramp = nullptr;
uint8_t g_lrSaved[15];
uintptr_t g_lrTarget = 0;
std::atomic<void (*)(unsigned)> g_lrCallback{nullptr};
uint64_t HookedLoadRequest(uint64_t flow, uint64_t mode, uint64_t a3, uint64_t a4) {
    if (auto cb = g_lrCallback.load()) cb(static_cast<unsigned>(mode));
    return reinterpret_cast<LoadRequestFn>(g_lrTramp)(flow, mode, a3, a4);
}
} // namespace

bool LoadRequestHookInstall(uintptr_t target, void (*onRequest)(unsigned mode)) {
    g_lrCallback = onRequest;
    if (g_lrTarget) return true;
    // mov rax,rsp; mov [rax+10h],rbx; mov [rax+18h],rbp; mov [rax+20h],rsi
    static const uint8_t expect[15] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x68, 0x18, 0x48, 0x89, 0x70, 0x20};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedLoadRequest), g_lrSaved, g_lrTramp)) {
        Log("load request hook: prologue changed, not hooking"); return false;
    }
    g_lrTarget = target;
    Log("load request hook: the clone is removed when the game starts a load");
    return true;
}

bool EdgeLogoutHookInstall(uintptr_t target, uintptr_t ownerOf) {
    if (g_edgeTarget) return true;
    // mov [rsp+8],rbx; mov [rsp+10h],rsi; push rdi; sub rsp,30h
    static const uint8_t expect[15] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30};
    g_edgeOwner = reinterpret_cast<EdgeOwnerFn>(ownerOf);
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedEdgeLogout), g_edgeSaved, g_edgeTramp)) {
        Log("edge logout hook: prologue changed, not hooking"); return false;
    }
    g_edgeTarget = target;
    Log("edge logout hook: nearby-edge lists checked before a level logout walks them");
    return true;
}
// ActionCommandManager command groups (the global manager, sub_1415B6F10): every player's state
// update pushes (sub_1415B6C90) or pops (sub_1415B6D70) groups on it each frame, refcounted. A
// second player's pops drove a count below zero and the game asserted in GroupStack::Pop (Y
// button crash, 2026-10-18 07:50). The groups drive player 0's button prompts, so player 1's
// pushes and pops are skipped. Player 1 is told by t_updatingPlayer (Player::Active::Update hook).
namespace {
using GroupFn = uint64_t (*)(uint64_t mgr, uint64_t group, uint64_t a3, uint64_t a4);
uint8_t* g_pushTramp = nullptr; uint8_t* g_popTramp = nullptr;
uint8_t g_pushSaved[14], g_popSaved[12];
uintptr_t g_pushTarget = 0, g_popTarget = 0;
std::atomic<uint32_t> g_groupSkips{0};
uintptr_t g_popJump = 0;   // GroupStack::Pop, the pop wrapper's jump target
uint64_t HookedGroupPush(uint64_t mgr, uint64_t group, uint64_t a3, uint64_t a4) {
    if (t_updatingPlayer > 0) { ++g_groupSkips; return 0; }
    return reinterpret_cast<GroupFn>(g_pushTramp)(mgr, group, a3, a4);
}
uint64_t HookedGroupPop(uint64_t mgr, uint64_t group, uint64_t a3, uint64_t a4) {
    if (t_updatingPlayer > 0) { ++g_groupSkips; return 0; }
    // The original is `add rcx,88h; jmp GroupStack::Pop` (a relative jump, not copyable): call Pop directly.
    return reinterpret_cast<GroupFn>(g_popJump)(mgr + 0x88, group, a3, a4);
}
} // namespace

bool CommandGroupHooksInstall(uintptr_t push, uintptr_t pop) {
    if (g_pushTarget) return true;
    // movsxd r10,[rcx+4888h]; lea r11,[rcx+88h]
    static const uint8_t pushExpect[14] = {0x4C, 0x63, 0x91, 0x88, 0x48, 0x00, 0x00, 0x4C, 0x8D, 0x99, 0x88, 0x00, 0x00, 0x00};
    // add rcx,88h; jmp rel32 (only the first 7 bytes are fixed)
    static const uint8_t popHead[7] = {0x48, 0x81, 0xC1, 0x88, 0x00, 0x00, 0x00};
    if (std::memcmp(reinterpret_cast<void*>(pop), popHead, sizeof(popHead)) != 0 || reinterpret_cast<uint8_t*>(pop)[7] != 0xE9) {
        Log("command group hooks: pop prologue changed, not hooking"); return false;
    }
    if (!InstallTrampoline(push, pushExpect, sizeof(pushExpect), reinterpret_cast<void*>(&HookedGroupPush), g_pushSaved, g_pushTramp)) {
        Log("command group hooks: push prologue changed, not hooking"); return false;
    }
    g_pushTarget = push;
    int32_t rel; std::memcpy(&rel, reinterpret_cast<void*>(pop + 8), 4);
    g_popJump = pop + 12 + rel;
    uint8_t popExpect[12]; std::memcpy(popExpect, reinterpret_cast<void*>(pop), 12);
    if (InstallTrampoline(pop, popExpect, sizeof(popExpect), reinterpret_cast<void*>(&HookedGroupPop), g_popSaved, g_popTramp)) g_popTarget = pop;
    Log("command group hooks: player 1's command group push/pop skipped (pop %s)", g_popTarget ? "hooked" : "NOT hooked");
    return true;
}
uint32_t CommandGroupSkips() { return g_groupSkips.load(); }

// ProcessPickup::PickedUp::Enter (sub_14088FBF0; state, pickup process at state+8): an item
// pickup was taken here. Log-only sync for now (M6 pickups): the process goes to the main loop,
// which names it and tells the other PC; the other PC reports whether it has that pickup too.
namespace {
using PickedFn = uint64_t (*)(uint64_t state, uint64_t a2);
uint8_t* g_pickTramp2 = nullptr;
uint8_t g_pickSaved2[14];
uintptr_t g_pickTarget2 = 0;
std::mutex g_pickMu;
std::vector<uintptr_t> g_picked;
uintptr_t ReadStateProcess(uint64_t state) {
    __try { return *reinterpret_cast<uintptr_t*>(state + 8); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
uint64_t HookedPickedUp(uint64_t state, uint64_t a2) {
    uintptr_t proc = ReadStateProcess(state);
    if (proc) { std::lock_guard lk(g_pickMu); if (g_picked.size() < 64) g_picked.push_back(proc); }
    return reinterpret_cast<PickedFn>(g_pickTramp2)(state, a2);
}
} // namespace
bool PickupHookInstall(uintptr_t target) {
    if (g_pickTarget2) return true;
    // mov [rsp+8],rbx; push rdi; sub rsp,60h; mov rbx,[rcx+8]
    static const uint8_t expect[14] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8B, 0x59, 0x08};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedPickedUp), g_pickSaved2, g_pickTramp2)) {
        Log("pickup hook: prologue changed, not hooking"); return false;
    }
    g_pickTarget2 = target;
    Log("pickup hook: ProcessPickup::PickedUp::Enter hooked (log-only sync)");
    return true;
}
std::vector<uintptr_t> TakePickedUp() { std::lock_guard lk(g_pickMu); return std::exchange(g_picked, {}); }

// Friendly fire and the clone's hits (core/combat.h). Every attack is an "attack" event with an
// AttackInfo: SendAttack (sub_1403921E0) and PostAttack (sub_140392070) take (AttackInfo*, target
// Process*); Player::HandleAttackEvent (sub_140B7AF30; player, event, AttackInfo*) receives them for
// players. The attacker is the AttackInfo's handle at +8 {node, id} (node+8 = process, valid while
// process+148 == id), else the process sending it (sub_14133D360), as both senders resolve it.
// A process is a Player when its type id (+72) is 0x333DC56DDFFD8EA0; its index is at +21800.
namespace {
using SendAttackFn = uint64_t (*)(uint64_t info, uint64_t target);
using HandleAttackFn = void (*)(uint64_t player, uint64_t event, uint64_t info);
using CurProcFn = uintptr_t (*)();
constexpr uint64_t kPlayerTypeId = 0x333DC56DDFFD8EA0ull;
uint8_t* g_atkTramp[3] = {};
uint8_t g_atkSaved0[15], g_atkSaved1[15], g_atkSaved2[16];
uintptr_t g_atkTarget[3] = {};
CurProcFn g_curProc = nullptr;
std::atomic<bool> g_atkOn{false};
std::atomic<bool> g_atkLogAll{false};
std::atomic<bool> g_ruleFriendly{false}, g_ruleCloneTakes{false}, g_ruleCloneDeals{false};
std::atomic<uint32_t> g_atkCounts[4] = {};   // by AttackVerdict
std::mutex g_atkMu;
AttackRing<64> g_atkRing;

uintptr_t AttackerOf(uint64_t info) {
    __try {
        uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 8);
        uint32_t id = *reinterpret_cast<uint32_t*>(info + 16);
        if (node && id) {
            uintptr_t p = *reinterpret_cast<uintptr_t*>(node + 8);
            if (p && *reinterpret_cast<uint32_t*>(p + 148) == id) return p;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 0;
}
int PlayerIndexOfProc(uintptr_t p, uint64_t* typeOut) {
    if (!p) return -1;
    __try {
        uint64_t type = *reinterpret_cast<uint64_t*>(p + 72);
        if (typeOut) *typeOut = type;
        if (type != kPlayerTypeId) return -1;
        int i = *reinterpret_cast<int*>(p + 21800);
        return i >= 0 && i < 4 ? i : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
uint32_t AttackTypeOf(uint64_t info) {
    __try { return *reinterpret_cast<uint32_t*>(info + 24); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0xFFFFFFFF; }
}
// True: let the attack through.
bool JudgeHere(int hook, uint64_t info, uintptr_t victimProc, bool senderFallback) {
    if (!g_atkOn.load() || !info) return true;
    uintptr_t atk = AttackerOf(info);
    if (!atk && senderFallback && g_curProc) atk = g_curProc();
    AttackRecord a;
    a.hook = static_cast<uint8_t>(hook);
    a.attackerProc = atk; a.victimProc = victimProc;
    a.attacker = static_cast<int8_t>(PlayerIndexOfProc(atk, &a.attackerType));
    a.victim = static_cast<int8_t>(PlayerIndexOfProc(victimProc, nullptr));
    a.type = AttackTypeOf(info);
    CombatRules r{g_ruleFriendly.load(), g_ruleCloneTakes.load(), g_ruleCloneDeals.load()};
    a.verdict = JudgeAttack(r, a.victim, a.attacker);
    ++g_atkCounts[static_cast<int>(a.verdict)];
    if (g_atkLogAll.load() ? true : AttackWorthLogging(a)) { std::lock_guard lk(g_atkMu); g_atkRing.Push(a); }
    return a.verdict == AttackVerdict::Allow;
}
uint64_t HookedSendAttack(uint64_t info, uint64_t target) {
    if (!JudgeHere(0, info, target, true)) return 0;   // "not handled", as Event::Send says for no target
    return reinterpret_cast<SendAttackFn>(g_atkTramp[0])(info, target);
}
uint64_t HookedPostAttack(uint64_t info, uint64_t target) {
    if (!JudgeHere(1, info, target, true)) return 0;
    return reinterpret_cast<SendAttackFn>(g_atkTramp[1])(info, target);
}
void HookedHandleAttack(uint64_t player, uint64_t event, uint64_t info) {
    // The receiver: the attack already left its sender (the attacker fallback would be wrong here).
    if (!JudgeHere(2, info, player, false)) return;
    reinterpret_cast<HandleAttackFn>(g_atkTramp[2])(player, event, info);
}
} // namespace
bool AttackHooksInstall(uintptr_t sendAttack, uintptr_t postAttack, uintptr_t handleAttack, uintptr_t curProc) {
    g_curProc = reinterpret_cast<CurProcFn>(curProc);
    // mov [rsp+18h],rbx; push rbp; push rsi; push rdi; sub rsp,180h
    static const uint8_t ex0[15] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x01, 0x00, 0x00};
    // mov [rsp+10h],rbx; mov [rsp+18h],rbp; mov [rsp+20h],rsi
    static const uint8_t ex1[15] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20};
    // mov [rsp+20h],rbx; push rbp; push rsi; push rdi; push r12; push r13; push r14; push r15
    static const uint8_t ex2[16] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57};
    const uintptr_t tg[3] = {sendAttack, postAttack, handleAttack};
    const uint8_t* ex[3] = {ex0, ex1, ex2};
    const size_t n[3] = {sizeof(ex0), sizeof(ex1), sizeof(ex2)};
    uint8_t* sv[3] = {g_atkSaved0, g_atkSaved1, g_atkSaved2};
    void* hk[3] = {reinterpret_cast<void*>(&HookedSendAttack), reinterpret_cast<void*>(&HookedPostAttack), reinterpret_cast<void*>(&HookedHandleAttack)};
    const char* names[3] = {"SendAttack", "PostAttack", "Player::HandleAttackEvent"};
    int ok = 0;
    for (int i = 0; i < 3; ++i) {
        if (g_atkTarget[i]) { ++ok; continue; }
        if (!tg[i]) continue;
        if (InstallTrampoline(tg[i], ex[i], n[i], hk[i], sv[i], g_atkTramp[i])) { g_atkTarget[i] = tg[i]; ++ok; }
        else Log("attack hook: %s prologue changed, not hooking", names[i]);
    }
    g_atkOn = ok > 0;
    Log("attack hooks: %d of 3 hooked (friendly fire and the clone's hits judged per attack)", ok);
    return ok == 3;
}
void SetCombatRules(const CombatRules& r) { g_ruleFriendly = r.friendlyFire; g_ruleCloneTakes = r.cloneTakesDamage; g_ruleCloneDeals = r.cloneDealsDamage; }
void SetAttackLogAll(bool on) { g_atkLogAll = on; }
std::vector<AttackRecord> TakeAttackRecords(uint32_t* droppedOut) {
    std::vector<AttackRecord> out;
    std::lock_guard lk(g_atkMu);
    AttackRecord a;
    while (g_atkRing.Pop(a)) out.push_back(a);
    if (droppedOut) { *droppedOut = g_atkRing.dropped; g_atkRing.dropped = 0; }
    return out;
}
void AttackCounts(uint32_t out[4]) { for (int i = 0; i < 4; ++i) out[i] = g_atkCounts[i].load(); }

// Own throws (core/weaponsync.h): FastGrenadeController::Release (sub_140B8D9A0; ctl+280 = the player; it sends
// grenade-player-aim/arc/blindfire-thrown) and the throw-object launch (sub_140D1E150, called from
// PlayerThrowObjectController::ThrowAction; it emits the thrown ProjectileProcess). Each counts a throw for the
// player whose update runs it (t_updatingPlayer), or else the controller's player: objects are launched after that update
// (PostCharacterBucket). One throw that passes through both within 300 ms counts once.
namespace {
using ReleaseFn = uint64_t (*)(uint64_t ctl, float a2);   // its second argument comes in xmm1
using LaunchFn = uint64_t (*)(uint64_t self, uint64_t a2);
uint8_t* g_relTramp = nullptr; uint8_t* g_lchTramp = nullptr;
uint8_t g_relSaved[12], g_lchSaved[12];
uintptr_t g_relTarget = 0, g_lchTarget = 0;
std::atomic<uint32_t> g_throws[2] = {};
std::atomic<unsigned long long> g_lastThrowAt[2] = {};
std::atomic<uint32_t> g_throwHits[2] = {};   // per hook, research
void CountThrow(int idx, int hook) {
    ++g_throwHits[hook];
    if (idx < 0 || idx > 1) return;
    unsigned long long now = GetTickCount64();
    if (now - g_lastThrowAt[idx].load() < 300) return;
    g_lastThrowAt[idx] = now;
    ++g_throws[idx];
}
int PlayerIndexAt(uint64_t at) {
    uintptr_t pl = 0;
    __try { pl = *reinterpret_cast<uintptr_t*>(at); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return PlayerIndexOfProc(pl, nullptr);
}
uint64_t HookedRelease(uint64_t ctl, float a2) {
    int idx = t_updatingPlayer;
    if (idx < 0) idx = PlayerIndexAt(ctl + 280);
    CountThrow(idx, 0);
    return reinterpret_cast<ReleaseFn>(g_relTramp)(ctl, a2);
}
uint64_t HookedLaunch(uint64_t self, uint64_t a2) {
    CountThrow(t_updatingPlayer >= 0 ? t_updatingPlayer : PlayerIndexAt(a2 + 8), 1);   // a2 = the controller, +8 its player
    return reinterpret_cast<LaunchFn>(g_lchTramp)(self, a2);
}
} // namespace
bool ThrowHooksInstall(uintptr_t release, uintptr_t launch) {
    // mov rax,rsp; mov [rax+10h],rbx; mov [rax+18h],rsi; push rdi
    static const uint8_t exR[12] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x57};
    // mov rax,rsp; mov [rax+18h],rbx; push rbp; push rsi; push rdi; push r12
    static const uint8_t exL[12] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54};
    if (!g_relTarget && release) {
        if (InstallTrampoline(release, exR, sizeof(exR), reinterpret_cast<void*>(&HookedRelease), g_relSaved, g_relTramp)) g_relTarget = release;
        else Log("throw hook: FastGrenadeController::Release prologue changed, not hooking");
    }
    if (!g_lchTarget && launch) {
        if (InstallTrampoline(launch, exL, sizeof(exL), reinterpret_cast<void*>(&HookedLaunch), g_lchSaved, g_lchTramp)) g_lchTarget = launch;
        else Log("throw hook: throw-object launch prologue changed, not hooking");
    }
    Log("throw hooks: grenade release %s, thrown-object launch %s", g_relTarget ? "hooked" : "NOT hooked", g_lchTarget ? "hooked" : "NOT hooked");
    return g_relTarget && g_lchTarget;
}
uint32_t PlayerThrows(int index) { return index >= 0 && index < 2 ? g_throws[index].load() : 0; }
void ThrowHookHits(uint32_t& release, uint32_t& launch) { release = g_throwHits[0].load(); launch = g_throwHits[1].load(); }

// Clone aim without a camera (2026-10-19). Player aim rays come from the player's camera manager
// (index Player+21800 / +21796) through sub_141B1AFB0 + unprojection; camera manager 1 has no live
// camera, so player 1's aim read back a constant direction and the aim override did nothing. Two
// aim queries are answered for player 1 from the other player's aim instead:
//   sub_140C6E800(aimComp, out): aim direction through the reticle (camera-get-dir-through-reticle)
//   sub_140C6F020(aimComp, out): aim ray, out+0 u16 0x101, out+0x10 origin, out+0x20 direction
// aimComp+0 is the player. Other players go to the game's own code.
namespace {
using AimFn = uint64_t (*)(uint64_t comp, uint64_t out);
uint8_t* g_aimDirTramp = nullptr; uint8_t* g_aimRayTramp = nullptr;
uint8_t g_aimDirSaved[13], g_aimRaySaved[13];
uintptr_t g_aimDirTarget = 0, g_aimRayTarget = 0;
std::atomic<bool> g_cloneAimOn{false};
std::atomic<float> g_aimDx{0}, g_aimDy{0}, g_aimDz{1}, g_eyeX{0}, g_eyeY{0}, g_eyeZ{0};
std::atomic<uint32_t> g_aimHits{0};
int AimCompPlayerIndex(uint64_t comp) {
    __try { uintptr_t pl = *reinterpret_cast<uintptr_t*>(comp); return pl ? *reinterpret_cast<int*>(pl + 21800) : -1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
uint64_t HookedAimDir(uint64_t comp, uint64_t out) {
    if (g_cloneAimOn.load() && out && AimCompPlayerIndex(comp) == 1) {
        float* o = reinterpret_cast<float*>(out);
        o[0] = g_aimDx.load(); o[1] = g_aimDy.load(); o[2] = g_aimDz.load(); o[3] = 0.f;
        ++g_aimHits;
        return out;
    }
    return reinterpret_cast<AimFn>(g_aimDirTramp)(comp, out);
}
uint64_t HookedAimRay(uint64_t comp, uint64_t out) {
    if (g_cloneAimOn.load() && out && AimCompPlayerIndex(comp) == 1) {
        *reinterpret_cast<uint16_t*>(out) = 0x101;
        float* org = reinterpret_cast<float*>(out + 0x10);
        float* dir = reinterpret_cast<float*>(out + 0x20);
        org[0] = g_eyeX.load(); org[1] = g_eyeY.load(); org[2] = g_eyeZ.load(); org[3] = 1.f;
        dir[0] = g_aimDx.load(); dir[1] = g_aimDy.load(); dir[2] = g_aimDz.load(); dir[3] = 0.f;
        ++g_aimHits;
        return out;
    }
    return reinterpret_cast<AimFn>(g_aimRayTramp)(comp, out);
}
} // namespace
bool CloneAimHooksInstall(uintptr_t dirFn, uintptr_t rayFn) {
    if (g_aimDirTarget) return true;
    // mov [rsp+18h],rbx; push rdi; sub rsp,440h (both functions)
    static const uint8_t expect[13] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x57, 0x48, 0x81, 0xEC, 0x40, 0x04, 0x00, 0x00};
    if (!InstallTrampoline(dirFn, expect, sizeof(expect), reinterpret_cast<void*>(&HookedAimDir), g_aimDirSaved, g_aimDirTramp)) {
        Log("clone aim hooks: prologue changed, not hooking"); return false;
    }
    g_aimDirTarget = dirFn;
    if (InstallTrampoline(rayFn, expect, sizeof(expect), reinterpret_cast<void*>(&HookedAimRay), g_aimRaySaved, g_aimRayTramp)) g_aimRayTarget = rayFn;
    Log("clone aim hooks: player 1's aim direction%s answered from the other player's aim", g_aimRayTarget ? " and aim ray" : "");
    return true;
}
void SetCloneAim(bool on, float dx, float dy, float dz, float ex, float ey, float ez) {
    g_aimDx = dx; g_aimDy = dy; g_aimDz = dz; g_eyeX = ex; g_eyeY = ey; g_eyeZ = ez; g_cloneAimOn = on;
}
uint32_t CloneAimHits() { return g_aimHits.load(); }

std::string LevelListenerSkips() { return "add " + std::to_string(g_addSkips.load()) + ", remove " + std::to_string(g_remSkips.load()); }

// Raw pad -> joypad slot copy (sub_14158F710; slot, raw pad, slot index), run every frame for
// every slot by the slot filler (sub_141397A40). For slot 3 (player 1) the clone drive swaps in
// the other player's stick on a copy of the raw pad; its buttons are cleared (they drive shared
// action groups and crashed the game with two players, 07:50). Writes made from outside the
// frame were overwritten before the copy (10:21).
namespace {
using RawCopyFn = uint64_t (*)(uint64_t slot, uint64_t raw, uint64_t idx);
uint8_t* g_rawTramp = nullptr;
uint8_t g_rawSaved[18];
uintptr_t g_rawTarget = 0;
std::atomic<bool> g_rawOn{false};
std::atomic<float> g_rawX{0}, g_rawY{0}, g_rawRX{0}, g_rawRY{0};
std::atomic<uint64_t> g_rawHeld{0};
std::atomic<uint32_t> g_rawHits{0};
uint64_t HookedRawCopy(uint64_t slot, uint64_t raw, uint64_t idx) {
    // Slot 3 is the clone's: she never gets this PC's own raw pad. With the drive off (partner in another section,
    // link down) the copy is a neutral pad; it used to fall through to raw pad 0, so the hidden clone aimed, swung
    // and dodged with the host's own LT / X / LB (PC A 10-21 10:18, crash in FindMeleeMove at rva 0xE3E817 seconds after).
    if (static_cast<uint32_t>(idx) == 3 && raw && g_rawTarget) {
        bool on = g_rawOn.load();
        alignas(16) static thread_local uint8_t buf[0x540];
        bool ok = false;
        __try { std::memcpy(buf, reinterpret_cast<void*>(raw), sizeof(buf)); ok = true; } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (ok) {
            float x = on ? g_rawX.load() : 0.f, y = on ? g_rawY.load() : 0.f;
            for (int off : {0x00, 0x10}) { std::memcpy(buf + off, &x, 4); std::memcpy(buf + off + 4, &y, 4); }
            float rx = on ? g_rawRX.load() : 0.f, ry = on ? g_rawRY.load() : 0.f;   // right stick: the clone's camera (aim turn)
            for (int off : {0x08, 0x18}) std::memcpy(buf + off, &rx, 4);
            for (int off : {0x0C, 0x1C}) std::memcpy(buf + off, &ry, 4);
            // Button masks: +0x518 pressed this frame, +0x520 released, +0x528 held (sub_140399320).
            // Only the allowlisted bits the other PC holds (SetCloneRawButtons); edges from the last copy.
            static thread_local uint64_t prevHeld = 0;
            // Bit 63 is set on every live pad (padbits log, 10:52); keep the base pad's value.
            uint64_t base = 0; std::memcpy(&base, buf + 0x528, 8);
            uint64_t held = (on ? g_rawHeld.load() : 0) | (base & 0x8000000000000000ull);
            uint64_t pressed = held & ~prevHeld, released = prevHeld & ~held;
            std::memset(buf + 0x518, 0, 0x20);
            std::memcpy(buf + 0x518, &pressed, 8); std::memcpy(buf + 0x520, &released, 8); std::memcpy(buf + 0x528, &held, 8);
            // Triggers: analog at +0x4F0 (LT) / +0x4F4 (RT), digital bits 0x200 / 0x2000 in the masks
            // (measured with the virtual pad, 2026-10-19). The copy is raw pad 0, the host's own pad:
            // without this the host's triggers reached the clone.
            float lt = (held & 0x200) ? 1.f : 0.f, rt = (held & 0x2000) ? 1.f : 0.f;
            std::memcpy(buf + 0x4F0, &lt, 4); std::memcpy(buf + 0x4F4, &rt, 4);
            prevHeld = held;
            ++g_rawHits;
            return reinterpret_cast<RawCopyFn>(g_rawTramp)(slot, reinterpret_cast<uint64_t>(buf), idx);
        }
    }
    return reinterpret_cast<RawCopyFn>(g_rawTramp)(slot, raw, idx);
}
} // namespace

bool RawCopyHookInstall(uintptr_t target) {
    if (g_rawTarget) return true;
    // push rbx; push r13; sub rsp,178h; then mov rax,[rip+d] (stack cookie)
    static const uint8_t prefix[11] = {0x40, 0x53, 0x41, 0x55, 0x48, 0x81, 0xEC, 0x78, 0x01, 0x00, 0x00};
    if (InstallRipMovTrampolineEx(target, prefix, sizeof(prefix), reinterpret_cast<void*>(&HookedRawCopy), g_rawTramp, g_rawSaved) != 18) {
        Log("rawcopy hook: prologue changed, not hooking");
        return false;
    }
    g_rawTarget = target;
    Log("rawcopy hook: raw pad -> slot copy hooked (slot 3 = clone)");
    return true;
}
void SetCloneRawStick(bool on, float x, float y) { g_rawX = x; g_rawY = y; g_rawOn = on; }
void SetCloneRawRightStick(float x, float y) { g_rawRX = x; g_rawRY = y; }
void SetCloneRawButtons(uint64_t held) { g_rawHeld = held; }
void SetPlayerOverride(uintptr_t player) { t_playerOverride = player; }
void SetCloneFacing(bool on, float yaw, uint32_t rotOffset) { g_faceYaw = yaw; g_faceRotOff = rotOffset; g_faceOn = on; }
uint32_t CloneRawHits() { return g_rawHits.load(); }

bool UserIdHookInstall(uintptr_t setUserId) {
    if (g_uidTarget) return true;
    static const uint8_t prefix[10] = {0x40, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x48};
    if (InstallRipMovTrampolineEx(setUserId, prefix, sizeof(prefix), reinterpret_cast<void*>(&HookedSetUserId), g_uidTramp, g_uidSaved) != 17) {
        Log("userid hook: prologue changed, not hooking");
        return false;
    }
    g_uidTarget = setUserId;
    Log("userid hook: Process::SetUserId hooked");
    return true;
}
void SetUserIdFix(uint64_t id) { g_userIdFix = id; }

void SetDemeanorOverride(uintptr_t npc, int demeanor) { if (npc != g_demNpc.load()) g_demGameAsked = -1; g_demNpc = npc; g_demWant = demeanor; }
int DemeanorGameAsked() { return g_demGameAsked.load(); }
uint32_t DemeanorOverrides(uintptr_t* lastCaller) { if (lastCaller) *lastCaller = g_demLastCaller.load(); return g_demOverrides.load(); }

bool VoxRequestHookInstall(uintptr_t target) {
    if (g_voxInstalled || !target) return g_voxInstalled;
    // mov [rsp+18h],rbx; push rbp; push rsi; push rdi; push r12; push r13; push r14
    static const uint8_t expect[14] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedVoxRequest), g_voxSaved, g_voxTramp)) {
        Log("vox hook: prologue changed, not hooking");
        return false;
    }
    g_voxTarget = target;
    g_voxInstalled = true;
    Log("vox hook: VoxController request (sub_140331A80) hooked");
    return true;
}

bool DialogFactsHookInstall(uintptr_t target, uintptr_t lockFn, uintptr_t unlockFn, uintptr_t keys, uintptr_t speakerFn) {
    g_factsSpeaker = speakerFn;
    if (g_factsInstalled || !target || !lockFn || !unlockFn || !keys) return g_factsInstalled;
    std::memcpy(g_speakerKeys, reinterpret_cast<void*>(keys), sizeof(g_speakerKeys));
    g_factsLock = lockFn; g_factsUnlock = unlockFn;
    // mov [rsp+10h],rbx; push rbp; push rsi; push rdi; push r12; push r13; push r14
    static const uint8_t expect[14] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedDialogFacts), g_factsSaved, g_factsTramp)) {
        Log("dialog facts hook: prologue changed, not hooking");
        return false;
    }
    g_factsTarget = target;
    g_factsInstalled = true;
    Log("dialog facts hook: sub_1403172A0 hooked (speaker keys %016llx..)", static_cast<unsigned long long>(g_speakerKeys[0]));
    return true;
}

void SetSpeakerMap(uint64_t from, uint64_t to) {
    std::lock_guard lk(g_dlgMu);
    for (auto& e : g_speakerMap) if (e.first == from) { e.second = to; return; }
    g_speakerMap.push_back({from, to});
}
void ClearSpeakerMap() { std::lock_guard lk(g_dlgMu); g_speakerMap.clear(); }
void SetDialogLog(bool on) { g_dlgLog = on; }

bool BumpHookInstall(uintptr_t target) {
    if (g_bumpInstalled || !target) return g_bumpInstalled;
    // mov r11,rsp; push rbp; push rdi; push r14; push r15; lea rbp,[r11-57h]
    static const uint8_t expect[] = {0x4C, 0x8B, 0xDC, 0x55, 0x57, 0x41, 0x56, 0x41, 0x57, 0x49, 0x8D, 0x6B, 0xA9};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedBump), g_bumpSaved, g_bumpTramp)) {
        Log("bump hook: prologue changed, not hooking");
        return false;
    }
    g_bumpTarget = target;
    g_bumpInstalled = true;
    Log("bump hook: player bump sender hooked");
    return true;
}
void SetNoBumpProcessId(uint32_t id) { g_noBumpId = id; }
uint64_t BumpsSkipped() { return g_bumpsSkipped.load(); }

void RunInScriptContext(std::function<void()> fn) {
    std::lock_guard lk(g_mu);
    g_queue.push_back({std::move(fn), true, 2});
    g_pending = true;
    g_scriptPending = true;
}

bool PhaseHookInstall(uintptr_t taskUpdate) {
    if (g_phaseInstalled || !taskUpdate) return g_phaseInstalled;
    static const uint8_t expect[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x68, 0x18, 0x48, 0x89, 0x70, 0x20};
    if (std::memcmp(reinterpret_cast<void*>(taskUpdate), expect, sizeof(expect)) != 0) {
        Log("phase hook: GameTaskGraphMgr::Update prologue changed, not hooking");
        return false;
    }
    g_phaseTramp = TrampolineSlot(taskUpdate);
    if (!g_phaseTramp) return false;
    std::memcpy(g_phaseTramp, reinterpret_cast<void*>(taskUpdate), kPhaseStolen);
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0};
    uintptr_t ret = taskUpdate + kPhaseStolen;
    std::memcpy(back + 6, &ret, 8);
    std::memcpy(g_phaseTramp + kPhaseStolen, back, sizeof(back));
    uint8_t jmp[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    auto h = reinterpret_cast<uintptr_t>(&HookedTaskUpdate);
    std::memcpy(jmp + 2, &h, 8);
    std::memcpy(g_phaseSaved, reinterpret_cast<void*>(taskUpdate), kPhaseStolen);
    WriteCodeSafely(reinterpret_cast<void*>(taskUpdate), jmp, sizeof(jmp));   // threads may be running these bytes (code_patch.h)
    g_phaseTarget = taskUpdate;
    g_phaseInstalled = true;
    Log("phase hook: GameTaskGraphMgr::Update hooked");
    return true;
}

bool FiberHookInstall(uintptr_t getPlayer, uintptr_t playerHandle) {
    if (g_installed || !getPlayer || !playerHandle) return g_installed;
    // Calls inside GetPlayer: +0x13 IsDebug, +0x21 SlotHas(14), +0x34 SlotGet(14, &v).
    const uint8_t* p = reinterpret_cast<const uint8_t*>(getPlayer);
    if (p[0x13] != 0xE8 || p[0x21] != 0xE8 || p[0x34] != 0xE8) { Log("fiber hook: GetPlayer layout changed"); return false; }
    g_isDebug = reinterpret_cast<IsDebugFn>(CallTarget(getPlayer + 0x13));
    g_slotHas = reinterpret_cast<SlotHasFn>(CallTarget(getPlayer + 0x21));
    g_slotGet = reinterpret_cast<SlotGetFn>(CallTarget(getPlayer + 0x34));
    g_target = getPlayer;
    g_handle = playerHandle;

    uint8_t jmp[14] = {0xFF, 0x25, 0, 0, 0, 0};           // jmp [rip+0]; dq target
    auto dst = reinterpret_cast<uintptr_t>(&HookedGetPlayer);
    std::memcpy(jmp + 6, &dst, 8);
    std::memcpy(g_saved, reinterpret_cast<void*>(getPlayer), sizeof(g_saved));
    // Job threads call GetPlayer all the time: a plain memcpy here tore the instruction under one of
    // them on a hot reload (PC A, 10-20 05:26, crash at GetPlayer+0).
    if (!WriteCodeSafely(reinterpret_cast<void*>(getPlayer), jmp, sizeof(jmp))) { Log("fiber hook: GetPlayer patch not written (threads stayed inside)"); return false; }
    g_installed = true;
    Log("fiber hook: GetPlayer redirected");
    return true;
}

// Facing through the game's own turn (2026-10-19). player-force-facing/f (native 0xC8CF20 ->
// sub_140DB63B0) sets a global flag (0x40FC87E, through the setting system) and a direction
// (0x40FC880). The movement controller update sub_140C31230(ctl, request) -> sub_140C31340 reads
// them and uses that direction as its desired facing ([ctl+0x1B0]); ctl+280 is the player. So for
// player 1 only, set both around her controller's update: the game turns her with its own animations
// (a raw rotation write put her in an A-pose, owner 12:10).
namespace {
uint8_t* g_faceTramp = nullptr;
uint8_t g_faceSaved[12];
uintptr_t g_faceTarget = 0, g_faceFlag = 0, g_faceDir = 0, g_faceStore = 0;
std::atomic<bool> g_faceStoredMode{false};
std::atomic<uintptr_t> g_facePlayer{0};
std::atomic<bool> g_faceForceOn{false};
std::atomic<float> g_faceX{0}, g_faceZ{1};
std::atomic<uint32_t> g_faceCalls1{0}, g_faceCallsOther{0};
std::pair<std::atomic<uintptr_t>, std::atomic<uintptr_t>> g_faceSeen[4];
std::atomic<uint32_t> g_faceNested{0};
thread_local bool t_faceForcing = false;
// Player updates run on parallel job threads: while her update has the global set, player 0's
// controller on another thread read it too and turned toward her target (13:36, PC B: its own body
// went -3.10 -> -0.18 with the force on). So the two updates take turns. Bounded spin (2 ms) so a
// fiber switch inside an update can never freeze the game; g_faceSpinMiss counts give-ups.
std::atomic<bool> g_faceLock{false};
// facediff: one forced update, diffing player 0 and its controller around it (what leaks).
std::atomic<uintptr_t> g_otherCtl{0}, g_otherPl{0}, g_herCtl{0}, g_herPl{0};
std::atomic<int> g_faceDiffReq{0};
constexpr size_t kDiffPl = 0x5800, kDiffCtl = 0x800;
void DiffLog(const char* what, const uint8_t* a, const uint8_t* b, size_t n) {
    std::string out; int cnt = 0;
    for (size_t o = 0; o + 4 <= n; o += 4) if (std::memcmp(a + o, b + o, 4) != 0) {
        if (++cnt <= 48) { float fa, fb; std::memcpy(&fa, a + o, 4); std::memcpy(&fb, b + o, 4); char t[64]; snprintf(t, sizeof(t), " +%zx(%.3g->%.3g)", o, fa, fb); out += t; }
    }
    Log("facediff: %s %d dwords changed:%s", what, cnt, out.c_str());
}
std::atomic<uint32_t> g_faceSpinMiss{0};
uintptr_t SafeQword(uintptr_t a) { __try { return *reinterpret_cast<uintptr_t*>(a); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; } }
bool FaceLockAcquire() {
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    for (;;) {
        bool exp = false;
        if (g_faceLock.compare_exchange_weak(exp, true, std::memory_order_acquire)) return true;
        YieldProcessor();
        QueryPerformanceCounter(&t);
        if ((t.QuadPart - t0.QuadPart) * 1000 > f.QuadPart * 2) { ++g_faceSpinMiss; return false; }
    }
}
thread_local uint8_t t_faceOldFlag = 0;
thread_local float t_faceOldDir[4] = {};
using Fwd2 = uint64_t (*)(uint64_t, uint64_t);
uint64_t HookedFaceCtl(uint64_t ctl, uint64_t req) {
    uintptr_t pl = 0;
    __try { pl = ctl ? *reinterpret_cast<uintptr_t*>(ctl + 280) : 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    for (auto& s : g_faceSeen) { uintptr_t z = 0; if (s.first.load() == ctl) break; if (s.first.compare_exchange_strong(z, ctl)) { s.second = pl; break; } }
    uintptr_t want = g_facePlayer.load();
    if (!want || pl != want) {
        ++g_faceCallsOther;
        // Another player's controller running while hers has the force set (nested): give it the
        // game's own values (12:5x: PC B's own player stopped turning with the force on).
        if (t_faceForcing) {
            ++g_faceNested;
            auto* flag = reinterpret_cast<uint8_t*>(g_faceFlag); auto* dir = reinterpret_cast<float*>(g_faceDir);
            uint8_t mine = *flag; float myDir[4]; std::memcpy(myDir, dir, sizeof(myDir));
            *flag = t_faceOldFlag; std::memcpy(dir, t_faceOldDir, sizeof(t_faceOldDir));
            t_faceForcing = false;
            uint64_t r = reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
            t_faceForcing = true;
            *flag = mine; std::memcpy(dir, myDir, sizeof(myDir));
            return r;
        }
        g_otherCtl = ctl; g_otherPl = pl;
        // Stored mode sets no global, so other controllers need not wait for hers.
        if (!g_faceForceOn.load() || g_faceStoredMode.load()) return reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
        bool locked = FaceLockAcquire();
        uint64_t r = reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
        if (locked) g_faceLock.store(false, std::memory_order_release);
        return r;
    }
    ++g_faceCalls1;
    g_herCtl = ctl; g_herPl = pl;
    if (!g_faceForceOn.load()) return reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
    // Stored mode (A/B for the leak): no global at all. sub_140C34C80(ctl, dir) is how the
    // controller keeps its last desired facing ([ctl+0x890] bound frame, [ctl+0x8E0] = 1); standing
    // without a move request, sub_140C31340 faces that stored direction.
    if (g_faceStoredMode.load() && g_faceStore) {
        alignas(16) float d[4] = {g_faceX.load(), 0.f, g_faceZ.load(), 0.f};
        reinterpret_cast<void (*)(uint64_t, const float*)>(g_faceStore)(ctl, d);
        return reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
    }
    auto* flag = reinterpret_cast<uint8_t*>(g_faceFlag);
    auto* dir = reinterpret_cast<float*>(g_faceDir);
    bool locked = FaceLockAcquire();
    uint8_t oldFlag = *flag; float oldDir[4]; std::memcpy(oldDir, dir, sizeof(oldDir));
    t_faceOldFlag = oldFlag; std::memcpy(t_faceOldDir, oldDir, sizeof(oldDir));
    float d[4] = {g_faceX.load(), 0.f, g_faceZ.load(), 0.f};
    std::memcpy(dir, d, sizeof(d)); *flag = 1;
    t_faceForcing = true;
    static uint8_t s_pl[kDiffPl], s_ctl[kDiffCtl], s_pl2[kDiffPl], s_ctl2[kDiffCtl];
    uintptr_t dPl = g_otherPl.load(), dCtl = g_otherCtl.load();
    bool diff = g_faceDiffReq.load() > 0 && dPl && dCtl;
    if (diff) { __try { std::memcpy(s_pl, reinterpret_cast<void*>(dPl), kDiffPl); std::memcpy(s_ctl, reinterpret_cast<void*>(dCtl), kDiffCtl); } __except (EXCEPTION_EXECUTE_HANDLER) { diff = false; } }
    uint64_t r = reinterpret_cast<Fwd2>(g_faceTramp)(ctl, req);
    if (diff) {
        __try { std::memcpy(s_pl2, reinterpret_cast<void*>(dPl), kDiffPl); std::memcpy(s_ctl2, reinterpret_cast<void*>(dCtl), kDiffCtl); } __except (EXCEPTION_EXECUTE_HANDLER) { diff = false; }
        if (diff) { --g_faceDiffReq; DiffLog("player 0", s_pl, s_pl2, kDiffPl); DiffLog("player 0 controller", s_ctl, s_ctl2, kDiffCtl); }
    }
    t_faceForcing = false;
    *flag = oldFlag; std::memcpy(dir, oldDir, sizeof(oldDir));
    if (locked) g_faceLock.store(false, std::memory_order_release);
    return r;
}
} // namespace

bool FaceCtlHookInstall(uintptr_t target, uintptr_t flag, uintptr_t dir, uintptr_t storeFacing) {
    if (g_faceTarget) return true;
    // mov [rsp+18h],rbx; push rbp; push rsi; push rdi; sub rsp,60h
    static const uint8_t expect[12] = {0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x60};
    g_faceFlag = flag; g_faceDir = dir; g_faceStore = storeFacing;
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedFaceCtl), g_faceSaved, g_faceTramp)) {
        Log("face hook: prologue changed, not hooking"); return false;
    }
    g_faceTarget = target;
    Log("face hook: movement controller update hooked (player 1 desired facing)");
    return true;
}
void RequestFaceDiff(int n) { g_faceDiffReq = n; }
void SetFaceForceStored(bool on) { g_faceStoredMode = on; }
void FaceCtlHookRemove() { if (g_faceTarget) { RemoveTrampoline(g_faceTarget, g_faceSaved, sizeof(g_faceSaved)); g_faceTarget = 0; Log("face hook: removed"); } }
void SetCloneFaceDir(uintptr_t player, bool on, float x, float z) { g_facePlayer = player; g_faceX = x; g_faceZ = z; g_faceForceOn = on; }
void TakeFaceCtlCounts(uint32_t& clone, uint32_t& other) { clone = g_faceCalls1.exchange(0); other = g_faceCallsOther.exchange(0); }
std::string FaceCtlSeen() {
    std::string out; char b[64];
    snprintf(b, sizeof(b), " nested %u spin give-ups %u", g_faceNested.exchange(0), g_faceSpinMiss.exchange(0)); out += b;
    for (auto& s : g_faceSeen) if (uintptr_t c = s.first.exchange(0)) { snprintf(b, sizeof(b), " ctl %p -> %p", reinterpret_cast<void*>(c), reinterpret_cast<void*>(s.second.load())); out += b; }
    return out;
}

// facewatch: what reads the clone's forced facing. Her controller's desired facing [ctl+0x1B0]
// and stored-facing flag [ctl+0x8E0] (sub_140C34C80), and the force globals (only C31340 reads
// them in the static code, rva 0xC31A36/0xC31A44).
std::vector<HwWatchSlot> FaceWatchSlots(bool ctl, bool glob) {
    std::vector<HwWatchSlot> v;
    uintptr_t c = g_herCtl.load();
    if (ctl && c) { v.push_back({c + 0x1B0, 8, false, "clone ctl+1B0"}); v.push_back({c + 0x8E0, 1, false, "clone ctl+8E0"}); }
    if (glob && g_faceFlag) { v.push_back({g_faceFlag, 1, false, "force flag"}); v.push_back({g_faceDir, 8, false, "force dir"}); }
    return v;
}

// faceptrs: per-player pointers that could be shared between the two players (single-player
// engine): the key/value store (+0x50B8, desired facing key 0xF8EDCB8F4C46F387), the objects at
// +0x2E98 / +0x2F88 / +0x2FC0 / +0x2FC8 (virtual +0x150 callers), the move setting (+0x52C8).
std::string FacePtrs() {
    static const uint32_t offs[] = {0x50B8, 0x2E98, 0x2F88, 0x2FC0, 0x2FC8, 0x52C8};
    std::string out; char b[96];
    auto line = [&](const char* who, uintptr_t pl, uintptr_t ctl) {
        snprintf(b, sizeof(b), " %s pl %p ctl %p vt %p:", who, reinterpret_cast<void*>(pl), reinterpret_cast<void*>(ctl), reinterpret_cast<void*>(ctl ? SafeQword(ctl) : 0)); out += b;
        for (uint32_t o : offs) { snprintf(b, sizeof(b), " +%X=%p", o, reinterpret_cast<void*>(pl ? SafeQword(pl + o) : 0)); out += b; }
    };
    line("player 0", g_otherPl.load(), g_otherCtl.load());
    line("clone", g_herPl.load(), g_herCtl.load());
    return out;
}

// Player 1's camera locator (see CameraLocatorFor in clonedrive.h): sub_141B1A020(out, managerIndex) copies
// 0x50 bytes of the manager's current camera locator, or an identity locator when the manager has none (manager 1
// always). For index 1, overwrite the first 32 bytes (position + rotation) with a camera behind the clone looking
// along the partner's camera yaw. [clone] CameraAnswer (default off), `camanswer on|off`.
namespace {
uint8_t* g_cam1Tramp = nullptr;
uint8_t g_cam1Saved[13];
uintptr_t g_cam1Target = 0;
std::atomic<bool> g_cam1On{false};
std::atomic<float> g_cam1Loc[8];
std::atomic<uint32_t> g_cam1Answers{0};
using CamLocFn = uint64_t (*)(uint64_t, uint64_t);
uint64_t HookedCamLocator(uint64_t out, uint64_t index) {
    uint64_t r = reinterpret_cast<CamLocFn>(g_cam1Tramp)(out, index);
    if (static_cast<uint32_t>(index) == 1 && g_cam1On.load() && out) {
        __try {
            float* o = reinterpret_cast<float*>(out);
            for (int i = 0; i < 8; ++i) o[i] = g_cam1Loc[i].load();
            ++g_cam1Answers;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return r;
}
} // namespace

bool CamLocatorHookInstall(uintptr_t target) {
    if (g_cam1Target) return true;
    // mov [rsp+8],rbx; push rdi; sub rsp,30h; mov rbx,rcx
    static const uint8_t expect[13] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9};
    if (!InstallTrampoline(target, expect, sizeof(expect), reinterpret_cast<void*>(&HookedCamLocator), g_cam1Saved, g_cam1Tramp)) {
        Log("camlocator hook: prologue changed, not hooking"); return false;
    }
    g_cam1Target = target;
    Log("camlocator hook: camera locator getter hooked (player 1's camera answered when on)");
    return true;
}
void SetCloneCameraLocator(bool on, const float loc[8]) { for (int i = 0; i < 8; ++i) g_cam1Loc[i] = loc[i]; g_cam1On = on; }
uint32_t CloneCameraAnswers() { return g_cam1Answers.load(); }

void FiberHookRemove() {
    if (g_bumpInstalled) { RemoveTrampoline(g_bumpTarget, g_bumpSaved, sizeof(g_bumpSaved)); g_bumpInstalled = false; Log("bump hook: removed"); }
    if (g_dlgInstalled) { RemoveTrampoline(g_dlgTarget, g_dlgSaved, sizeof(g_dlgSaved)); g_dlgInstalled = false; Log("dialog hook: removed"); }
    if (g_factsInstalled) { RemoveTrampoline(g_factsTarget, g_factsSaved, sizeof(g_factsSaved)); g_factsInstalled = false; Log("dialog facts hook: removed"); }
    if (g_voxInstalled) { RemoveTrampoline(g_voxTarget, g_voxSaved, sizeof(g_voxSaved)); g_voxInstalled = false; Log("vox hook: removed"); }
    SetDemeanorOverride(0, -1);
    DemeanorHooksRemove();
    if (g_uidTarget) { RemoveTrampoline(g_uidTarget, g_uidSaved, sizeof(g_uidSaved)); g_uidTarget = 0; }
    if (g_actTarget) { RemoveTrampoline(g_actTarget, g_actSaved, sizeof(g_actSaved)); g_actTarget = 0; }
    if (g_faceTarget) { RemoveTrampoline(g_faceTarget, g_faceSaved, sizeof(g_faceSaved)); g_faceTarget = 0; }
    if (g_poseTramp) { RemoveTrampoline(g_melee.movePose, g_poseSaved, sizeof(g_poseSaved)); g_poseTramp = nullptr; }
    if (g_kickTramp) { RemoveTrampoline(g_melee.meleeKick, g_kickSaved, sizeof(g_kickSaved)); g_kickTramp = nullptr; }
    if (g_takenTramp) { RemoveTrampoline(g_melee.takenAway, g_takenSaved, sizeof(g_takenSaved)); g_takenTramp = nullptr; }
    if (g_camTarget) { RemoveTrampoline(g_camTarget, g_camSaved, sizeof(g_camSaved)); g_camTarget = 0; }
    g_cam1On = false;
    if (g_cam1Target) { RemoveTrampoline(g_cam1Target, g_cam1Saved, sizeof(g_cam1Saved)); g_cam1Target = 0; }
    if (g_pickTarget) { RemoveTrampoline(g_pickTarget, g_pickSaved, sizeof(g_pickSaved)); g_pickTarget = 0; }
    if (g_pushTarget) { RemoveTrampoline(g_pushTarget, g_pushSaved, sizeof(g_pushSaved)); g_pushTarget = 0; }
    if (g_popTarget) { RemoveTrampoline(g_popTarget, g_popSaved, sizeof(g_popSaved)); g_popTarget = 0; }
    if (g_pickTarget2) { RemoveTrampoline(g_pickTarget2, g_pickSaved2, sizeof(g_pickSaved2)); g_pickTarget2 = 0; }
    g_atkOn = false;
    {
        uint8_t* sv[3] = {g_atkSaved0, g_atkSaved1, g_atkSaved2};
        const size_t n[3] = {sizeof(g_atkSaved0), sizeof(g_atkSaved1), sizeof(g_atkSaved2)};
        for (int i = 0; i < 3; ++i) if (g_atkTarget[i]) { RemoveTrampoline(g_atkTarget[i], sv[i], n[i]); g_atkTarget[i] = 0; }
    }
    if (g_relTarget) { RemoveTrampoline(g_relTarget, g_relSaved, sizeof(g_relSaved)); g_relTarget = 0; }
    if (g_lchTarget) { RemoveTrampoline(g_lchTarget, g_lchSaved, sizeof(g_lchSaved)); g_lchTarget = 0; }
    if (g_aimDirTarget) { RemoveTrampoline(g_aimDirTarget, g_aimDirSaved, sizeof(g_aimDirSaved)); g_aimDirTarget = 0; }
    if (g_aimRayTarget) { RemoveTrampoline(g_aimRayTarget, g_aimRaySaved, sizeof(g_aimRaySaved)); g_aimRayTarget = 0; }
    if (g_addTarget) { RemoveTrampoline(g_addTarget, g_addSaved, sizeof(g_addSaved)); g_addTarget = 0; }
    if (g_remTarget) { RemoveTrampoline(g_remTarget, g_remSaved, sizeof(g_remSaved)); g_remTarget = 0; }
    if (g_edgeTarget) { RemoveTrampoline(g_edgeTarget, g_edgeSaved, sizeof(g_edgeSaved)); g_edgeTarget = 0; }
    g_lrCallback = nullptr;
    if (g_lrTarget) { RemoveTrampoline(g_lrTarget, g_lrSaved, sizeof(g_lrSaved)); g_lrTarget = 0; }
    g_rawOn = false;
    if (g_rawTarget) { RemoveTrampoline(g_rawTarget, g_rawSaved, sizeof(g_rawSaved)); g_rawTarget = 0; }
    if (g_cpInstalled) { RemoveTrampoline(g_cpTarget, g_cpSaved, sizeof(g_cpSaved)); g_cpInstalled = false; Log("checkpoint hook: RememberCheckpoint removed"); }
    if (g_rsInstalled) { RemoveTrampoline(g_rsTarget, g_rsSaved, sizeof(g_rsSaved)); g_rsInstalled = false; Log("checkpoint hook: GameRestartCheckpoint removed"); }
    if (g_reTarget) { RemoveTrampoline(g_reTarget, g_reSaved, sizeof(g_reSaved)); g_reTarget = 0; }
    g_printMode = 0;
    for (auto& p : g_print) if (p.on) { RemoveTrampoline(p.target, p.saved, sizeof(p.saved)); p.on = false; }
    if (g_nativeInstalled) { RemoveTrampoline(g_nativeTarget, g_nativeSaved, sizeof(g_nativeSaved)); g_nativeInstalled = false; Log("script hook: removed"); }
    if (g_phaseInstalled) {
        WriteCodeSafely(reinterpret_cast<void*>(g_phaseTarget), g_phaseSaved, kPhaseStolen);   // threads may be running these bytes (code_patch.h)
        g_phaseInstalled = false;   // trampoline is leaked on purpose (a caller may be in it)
        Log("phase hook: removed");
    }
    if (!g_installed) return;
    WriteCodeSafely(reinterpret_cast<void*>(g_target), g_saved, sizeof(g_saved));   // threads may be running these bytes (code_patch.h)
    g_installed = false;
    // Let any thread still inside HookedGetPlayer leave before the DLL unloads.
    for (int i = 0; i < 100 && g_inside > 0; ++i) Sleep(10);
    Sleep(100);
    Log("fiber hook: removed");
}

bool FiberHookActive() { return g_installed; }

void FiberLogStats() {
    std::lock_guard lk(g_mu);
    Log("fiber: %u drains, %u tasks ran, draining=%d, headroom min %zu KB max %zu KB, %zu queued (front heavy=%d)",
        g_drains.load(), g_ran.load(), (int)g_draining.load(), g_minRoom == ~size_t(0) ? 0 : g_minRoom.load() >> 10,
        g_maxRoom.load() >> 10, g_queue.size(), g_queue.empty() ? -1 : (int)g_queue.front().heavy);
}

void RunOnGameFiber(std::function<void()> fn, bool heavy) {
    std::lock_guard lk(g_mu);
    g_queue.push_back({std::move(fn), heavy, heavy ? 1 : 0});
    g_pending = true;
}

} // namespace coop
