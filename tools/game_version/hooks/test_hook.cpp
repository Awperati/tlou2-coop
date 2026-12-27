// test_hook                          run small functions with and without a hook (Linux x64)
// test_hook RULES EXE TARGETS OUT    prepare every hook target and every function; OUT is checked by verify_moves.py
#include "hook/hook.h"
#include "version/image_file.h"
#include "version/resolver.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <sys/mman.h>
using hook::Status;
static int g_fail = 0;
static void Check(bool ok, const std::string& what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what.c_str()); g_fail += !ok; }
using Fn = long (*)(long, long);
static hook::Hook g_h; static int g_calls;
static long Detour(long a, long b) { ++g_calls; return reinterpret_cast<Fn>(g_h.call)(a, b) + 1000; }
static bool Plain(void* at, const void* b, size_t n) { std::memcpy(at, b, n); return true; }
static bool Never(void*, const void*, size_t) { return false; }

static int Run() {
    auto* m = static_cast<uint8_t*>(mmap(nullptr, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    uint8_t *code = m + 0x100, *helper = m + 0x1000, *slot = m + 0x2000; long data = 77; std::memcpy(m + 0x1800, &data, 8);
    const uint8_t h[] = {0x48, 0x8D, 0x04, 0x7F, 0xC3}; std::memcpy(helper, h, 5);            // rax = rdi*3
    auto rel = [&](std::vector<uint8_t> v, size_t at, const uint8_t* to) { int32_t d = static_cast<int32_t>(to - (code + at + 4)); std::memcpy(&v[at], &d, 4); return v; };
    struct Case { const char* name; std::vector<uint8_t> code; };
    std::vector<Case> good = {
        {"plain start (push, sub, add)", {0x53, 0x48, 0x83, 0xEC, 0x10, 0x48, 0x8D, 0x04, 0x37, 0x48, 0x83, 0xC4, 0x10, 0x5B, 0xC3}},
        {"load relative to the code", rel({0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x01, 0xF8, 0xC3}, 3, m + 0x1800)},
        {"compare relative to the code, with a constant", rel({0x48, 0x83, 0x3D, 0, 0, 0, 0, 0x4D, 0x0F, 0x94, 0xC0, 0x0F, 0xB6, 0xC0, 0x48, 0x01, 0xF8, 0xC3}, 3, m + 0x1800)},
        {"short conditional jump", {0x48, 0x85, 0xFF, 0x74, 0x05, 0x48, 0x8D, 0x47, 0x05, 0xC3, 0x48, 0x8D, 0x46, 0x09, 0xC3}},
        {"long conditional jump", {0x48, 0x85, 0xFF, 0x0F, 0x84, 0x05, 0, 0, 0, 0x48, 0x8D, 0x47, 0x05, 0xC3, 0x48, 0x8D, 0x46, 0x09, 0xC3}},
        {"call at the start", rel({0xE8, 0, 0, 0, 0, 0x48, 0x01, 0xF0, 0xC3}, 1, helper)},
        {"jump out after one instruction", rel({0x48, 0xFF, 0xC7, 0xE9, 0, 0, 0, 0}, 4, helper)},
        {"function shorter than the jump, padded", {0x89, 0xF8, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC}},
        {"loop further inside", {0x31, 0xC0, 0x83, 0xE7, 0x0F, 0xFF, 0xC0, 0xFF, 0xCF, 0x7F, 0xFA, 0xC3}},
    };
    for (auto& c : good) {
        std::memset(code, 0xCC, 64); std::memcpy(code, c.code.data(), c.code.size());
        std::vector<uint8_t> before(code, code + 64); std::vector<long> want;
        auto f = reinterpret_cast<Fn>(code); const long in[][2] = {{0, 3}, {1, 2}, {77, -5}, {123456, 7}};
        for (auto& a : in) want.push_back(f(a[0], a[1]));
        g_calls = 0; Status s = hook::Install(code, c.code.size(), reinterpret_cast<void*>(&Detour), slot, Plain, &g_h); bool ok = s == Status::Ok;
        for (int i = 0; ok && i < 4; ++i) ok = f(in[i][0], in[i][1]) == want[i] + 1000 && reinterpret_cast<Fn>(g_h.call)(in[i][0], in[i][1]) == want[i];
        ok = ok && g_calls == 4 && hook::Remove(g_h, Plain) && !std::memcmp(code, before.data(), 64);
        for (int i = 0; ok && i < 4; ++i) ok = f(in[i][0], in[i][1]) == want[i];
        Check(ok && g_calls == 4, std::string("runs: ") + c.name);
    }
    struct Bad { const char* name; std::vector<uint8_t> code; Status want; uint64_t slotAt = 0; };
    const uint64_t far = reinterpret_cast<uint64_t>(code) + 0x100000000ull;
    std::vector<Bad> bad = {
        {"too short, other code follows", {0x89, 0xF8, 0xC3, 0x53, 0x53, 0x53}, Status::TooShort},
        {"too short, size known", {0x89, 0xF8, 0xC3}, Status::TooShort},
        {"later jump into the replaced bytes", {0x31, 0xC0, 0xFF, 0xC0, 0xFF, 0xCF, 0x7F, 0xFA, 0xC3}, Status::JumpsBack},
        {"early jump into the replaced bytes", {0x90, 0x90, 0xEB, 0xFD, 0xC3, 0xCC}, Status::JumpsBack},
        {"loop instruction", {0x90, 0xE2, 0x10, 0x90, 0x90, 0x90, 0xC3}, Status::Unmovable},
        {"indirect call that returns into the replaced bytes", {0xFF, 0xD0, 0x90, 0x90, 0x90, 0xC3}, Status::Unmovable},
        {"already hooked (near jump)", {0xE9, 1, 0, 0, 0, 0xC3}, Status::AlreadyHooked},
        {"already hooked by the mod's current code", {0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8, 0xFF, 0xE0}, Status::AlreadyHooked},
        {"slot too far away", {0x53, 0x48, 0x83, 0xEC, 0x10, 0x5B, 0xC3}, Status::TooFar, far},
        {"invalid instruction", {0x06, 0x06, 0x06, 0x06, 0x06, 0x06}, Status::BadCode},
        {"no size", {}, Status::TooShort},
    };
    for (auto& b : bad) { auto p = hook::Prepare(b.code.data(), b.code.size(), reinterpret_cast<uint64_t>(code), b.slotAt ? b.slotAt : reinterpret_cast<uint64_t>(slot), 1); Check(p.status == b.want, std::string("refuses: ") + b.name + " (" + hook::Name(p.status) + ")"); }
    std::memcpy(code, good[0].code.data(), good[0].code.size()); std::vector<uint8_t> keep(code, code + 64); hook::Hook u;
    Check(hook::Install(code, good[0].code.size(), reinterpret_cast<void*>(&Detour), slot, Never, &u) == Status::WriteFailed && !u.target && !std::memcmp(code, keep.data(), 64) && !hook::Remove(u, Plain), "failed write leaves the function alone");
    unsigned s = 7; size_t okays = 0;
    for (int n = 0; n < 300000; ++n) { uint8_t r[40]; for (auto& x : r) { s = s * 1103515245 + 12345; x = static_cast<uint8_t>(s >> 16); } auto p = hook::Prepare(r, n % 41, 0x140001000, 0x150000000, 1); okays += p.status == Status::Ok; if (p.status == Status::Ok && (p.slotSize > hook::kSlot || p.stolen < 5 || p.stolen > 19)) { Check(false, "random bytes"); break; } }
    Check(okays > 1000, "300000 random inputs handled, " + std::to_string(okays) + " movable");
    printf("%s\n", g_fail ? "HOOK TEST FAILED" : "hook test passed");
    return g_fail != 0;
}

int main(int argc, char** argv) {
    if (argc < 5) return Run();
    std::string err; resolve::Resolver r; auto image = MapExe(Slurp(argv[2]));
    if (!r.LoadRules(Slurp(argv[1]), &err) || !r.Run({image.data(), image.size(), 0x140000000}, &err)) { printf("%s\n", err.c_str()); return 2; }
    FILE* out = fopen(argv[4], "w"); if (!out) return 2;
    const uint64_t base = 0x140000000, slots = base + ((image.size() + 0xFFFF) & ~0xFFFFull);
    auto one = [&](uint32_t rva, uint64_t slot, const char* tag) {
        uint32_t size = r.FunctionSize(rva); auto p = hook::Prepare(image.data() + rva, size, base + rva, slot, 0x7FF012345678);
        fprintf(out, "%s %x %x %llx %s %zu ", tag, rva, size, static_cast<unsigned long long>(slot), p.status == Status::Ok ? "ok" : "no", p.stolen);
        for (size_t i = 0; i < p.slotSize; ++i) fprintf(out, "%02x", p.slot[i]);
        fputc(' ', out); for (uint8_t b : p.patch) fprintf(out, "%02x", b);
        fputc('\n', out); return p;
    };
    int ok = 0, all = 0; std::istringstream t(Slurp(argv[3])); std::string line;
    while (std::getline(t, line)) {
        auto tab = line.find('\t'); if (tab == line.npos) continue;
        auto id = static_cast<uint32_t>(std::stoul(line, nullptr, 16)); auto& a = r.Address(id); std::string name = line.substr(tab + 1); ++all;
        bool found = a.status == resolve::Status::Ok || a.status == resolve::Status::Weak;
        if (!found) { printf("  NOT FOUND %s 0x%X\n", name.c_str(), id); continue; }
        auto p = one(a.value, slots + 128 * all, "T"); ok += p.status == Status::Ok;
        if (p.status != Status::Ok) printf("  REFUSED %s 0x%X: %s\n", name.c_str(), a.value, hook::Name(p.status));
    }
    printf("hook targets: %d of %d can be hooked\n", ok, all);
    std::map<std::string, int> n; for (uint32_t f : r.Functions()) ++n[hook::Name(one(f, slots + 0x10000, "F").status)];
    printf("all functions:"); for (auto& [k, v] : n) printf(" %s %d", k.c_str(), v); puts("");
    fclose(out); return ok != all;
}
