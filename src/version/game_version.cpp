#include "version/game_version.h"
#include "hook/hook.h"
#include "mod/log.h"
#include "version/image_file.h"
#include "version/resolver.h"
#include <windows.h>
#include <chrono>
#include <unordered_map>

extern const unsigned char kRulesText[], kTableText[];
extern const size_t kRulesSize, kTableSize;

namespace coop {
namespace {
constexpr uint32_t kStamp10 = 0x67ED75F7;   // 1.0.10402, the version the numbers in the source come from
// Every function the mod hooks with InstallHook (fiber_hook.cpp). Checked before the first hook: all of them or none.
constexpr uint32_t kHooked[] = {
    0x160F950, 0xB3C330, 0x316C50, 0x3172A0, 0x331A80, 0x1200770, 0x105F4E0, 0x105F8F0, 0x1D4A120, 0x1D51060, 0x133EC60, 0x8215E0,
    0xC5A3B0, 0x1A4D870, 0x1A4E210, 0xED9BF0, 0xEC4780, 0x1589350, 0xA83F30, 0x1B6F4D0, 0xAD61E0, 0x15B6C90, 0x15B6D70, 0x88FBF0,
    0xC6E800, 0xC6F020, 0x3921E0, 0x392070, 0xB7AF30, 0xB8D9A0, 0xD1E150, 0x156B280, 0x1240C70, 0x1B1A020, 0x158F710, 0xC31230,
    0x1B6FB00, 0xDBE900, 0xBC5160, 0xBC5F80, 0xBC67E0,
};
uintptr_t g_base = 0;
bool g_is10 = false;
std::unordered_map<uint32_t, uint32_t> g_found, g_size;   // 1.0 address -> address here; address here -> length

std::string ReadExe() {
    wchar_t path[MAX_PATH]; std::string s;
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return s;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return s;
    LARGE_INTEGER n{}; DWORD got = 0;
    if (GetFileSizeEx(f, &n) && n.QuadPart > 0 && n.QuadPart < (1ll << 30)) {
        s.resize(static_cast<size_t>(n.QuadPart));
        if (!ReadFile(f, s.data(), static_cast<DWORD>(s.size()), &got, nullptr) || got != s.size()) s.clear();
    }
    CloseHandle(f);
    return s;
}
} // namespace

bool FindGameAddresses(std::string* why) {
    auto t0 = std::chrono::steady_clock::now();
    g_found.clear(); g_size.clear();
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uint32_t stamp = nt->FileHeader.TimeDateStamp;
    auto image = MapExe(ReadExe());
    if (image.empty()) { *why = "the game's exe file cannot be read"; return false; }
    auto disk = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(image.data())->e_lfanew);
    if (disk->FileHeader.TimeDateStamp != stamp || image.size() != nt->OptionalHeader.SizeOfImage) { *why = "the exe file is not the running game"; return false; }
    resolve::Resolver r;
    if (!r.LoadRules({reinterpret_cast<const char*>(kRulesText), kRulesSize}, why) || !r.LoadTable({reinterpret_cast<const char*>(kTableText), kTableSize}, why) ||
        !r.Run({image.data(), image.size(), disk->OptionalHeader.ImageBase}, why)) return false;
    bool ok = r.Supported(why);
    // The source still uses the 1.0 positions inside game objects, so a position that moved is as bad as one not found.
    int positions = 0, differ = 0;
    for (auto& [id, x] : r.Positions()) {
        if (!resolve::Usable(x.status)) continue;
        ++positions;
        if (x.value != std::stoul(id.substr(id.rfind('+') + 1))) { ok = false; *why += (why->empty() ? "" : "; ") + id + ": moved to " + std::to_string(x.value); }
    }
    for (uint32_t id : kHooked) {
        const auto& x = r.Address(id);
        if (!resolve::Usable(x.status)) continue;   // already in the list above
        const uint64_t at = disk->OptionalHeader.ImageBase + x.value, slot = (disk->OptionalHeader.ImageBase + image.size() + 0xFFFF) & ~0xFFFFull;
        const auto st = hook::Prepare(image.data() + x.value, r.FunctionSize(x.value), at, slot, 0).status;
        if (st != hook::Status::Ok) { char b[64]; snprintf(b, sizeof(b), "no hook at 0x%X: %s", id, hook::Name(st)); ok = false; *why += (why->empty() ? "" : "; ") + std::string(b); }
    }
    std::string wrong;
    for (auto& [id, x] : r.Addresses()) {
        if (!resolve::Usable(x.status)) continue;
        if (x.status == resolve::Status::Weak) Log("version: 0x%X rests on one rule", id);
        if (x.value != id) { ++differ; if (stamp == kStamp10) wrong += " 0x" + [&] { char b[12]; snprintf(b, sizeof(b), "%X", id); return std::string(b); }(); }
        g_found[id] = x.value;
        if (uint32_t n = r.FunctionSize(x.value)) g_size[x.value] = n;
    }
    if (!wrong.empty()) { ok = false; *why += (why->empty() ? "" : "; ") + ("wrong in 1.0:" + wrong); }
    g_is10 = stamp == kStamp10;
    Log("version: %s (%08X), %zu addresses, %d not where 1.0 has them, %d positions, %lld ms: %s", r.Version().empty() ? "unknown" : r.Version().c_str(), stamp,
        g_found.size(), differ, positions, static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()),
        ok ? "supported" : "NOT supported");
    if (!ok) g_found.clear();
    return ok;
}

uintptr_t GameAddress(uint32_t rva) {
    if (auto f = g_found.find(rva); f != g_found.end()) return g_base + f->second;
    return g_is10 && !g_found.empty() ? g_base + rva : 0;   // addresses typed into a developer command
}

size_t GameFunctionSize(uintptr_t address) {
    auto f = g_size.find(static_cast<uint32_t>(address - g_base));
    return f == g_size.end() ? 0 : f->second;
}

} // namespace coop
