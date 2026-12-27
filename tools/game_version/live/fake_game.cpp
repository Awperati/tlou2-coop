// Test helper: a harmless process that holds the exe as data (never run) plus invented players, spawners and skeletons.
// fake_game EXE KEY=NUMBER...    Prints its base address and waits until its input is closed.
#include "version/image_file.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#ifdef __linux__
#include <sys/prctl.h>
#endif
static uint64_t Fnv(const std::string& s) { uint64_t h = 0xcbf29ce484222325; for (unsigned char c : s) h = (h ^ c) * 0x100000001b3; return h; }
static uint8_t* New(size_t n) { return static_cast<uint8_t*>(calloc(1, n)); }
template <class T> static void Put(uint8_t* p, uint64_t at, T v) { std::memcpy(p + at, &v, sizeof v); }
static uint64_t A(const void* p) { return reinterpret_cast<uint64_t>(p); }
static const char* Text(const std::string& s) { auto p = reinterpret_cast<char*>(New(s.size() + 1)); std::memcpy(p, s.c_str(), s.size()); return p; }
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::map<std::string, uint64_t> o;
    for (int i = 2; i < argc; ++i) { std::string s = argv[i]; auto e = s.find('='); o[s.substr(0, e)] = std::stoull(s.substr(e + 1), nullptr, 0); }
    auto image = MapExe(Slurp(argv[1])); uint8_t* base = image.data();
    if (image.empty()) return 2;
    auto table = [&](size_t slots, uint64_t at, uint64_t f) { auto v = New(slots * 8); for (size_t i = 0; i < slots; ++i) Put(v, i * 8, A(base + 0x1000 + 16 * i)); Put(v, at, A(base + f)); return v; };
    auto playerTable = table(1024, o["name"], o["nameFn"]), npcTable = table(1024, o["name"], o["nameFn"]); Put(playerTable, o["crouch"], A(base + o["crouchFn"])); auto jumpTable = table(256, o["jump"], o["jumpFn"]);
    const char* joints[] = {"root", "spined", "l_clavicle", "l_shoulder", "r_clavicle", "r_shoulder", "l_elbow", "r_elbow"}; const int parent[] = {-1, 0, 1, 2, 1, 4, 3, 5};
    auto skeleton = [&](int extra) {
        const int n = 8 + extra; auto s = New(0x200), names = New(16 * (n + 1)), h = New(0x4000);
        for (int i = 0; i < n; ++i) { std::string t = i < 8 ? joints[i] : "helper_" + std::to_string(i); Put(names, 16 * i, Fnv(t)); Put(names, 16 * i + 8, A(Text(t))); }
        Put(s, 68, uint32_t(n)); Put(s, 80, A(h)); Put(s, 104, A(names));
        Put(h, 16, uint16_t(n)); Put(h, 22, uint8_t(2)); Put(h, 44, uint32_t(0x100)); Put(h, o["parents"], uint32_t(0x400)); Put(h, 40, uint32_t(0x1000));
        Put(h, 0x110, uint16_t(5)); Put(h, 0x120, uint16_t(5)); Put(h, 0x130, uint16_t(n - 5));
        Put(h, 0x414, uint32_t(0x100)); for (int i = 0; i < n; ++i) Put(h, 0x500 + 16 * i + 4, int32_t(i < 8 ? parent[i] : i - 1));
        for (int i = 0; i < n; ++i) for (int k = 0; k < 3; ++k) { Put(h, 0x1000 + 48 * i + 16 * k + 4 * k, 1.f); Put(h, 0x1000 + 48 * i + 16 * k + 12, 7.f * i); }
        return s;
    };
    uint32_t next = 100;
    auto process = [&](int extra) {
        auto p = New(0x6000), node = New(64), fg = New(0x200), jump = New(64); Put(p, 0, A(extra ? npcTable : playerTable)); Put(p, o["id"], ++next); Put(node, 8, A(p));
        Put(p, 448, A(fg)); Put(fg, 40, A(skeleton(extra))); Put(jump, 0, A(jumpTable)); Put(p, 12224, A(jump)); return std::pair(node, next);
    };
    auto handle = [&](uint8_t* at, std::pair<uint8_t*, uint32_t> h) { Put(at, 0, A(h.first)); Put(at, o["handle"], h.second); };
    handle(base + o["players"], process(0));
    auto comps = base + o["components"], mgr = New(0x1000), levels = New(64), level = New(0x400), tab = New(64), list = New(8 * 20);
    Put(comps, 48, A(mgr)); Put(mgr, 424, uint32_t(1)); Put(mgr, 432, A(levels)); Put(levels, 0, A(level)); Put(level, 256, A(tab)); Put(tab, 8, A(list)); Put(tab, 16, int32_t(20));
    for (int i = 0; i < 20; ++i) {
        auto s = New(0x200); const std::string name = "npc-test-" + std::to_string(i), kind = "militia-" + std::to_string(i % 3);
        Put(list, 8 * i, A(s)); Put(s, o["spawner"], A(Text(name))); Put(s, 88, Fnv(name)); Put(s, 112, Fnv(kind)); Put(s, 120, A(Text(kind))); Put(s, 24, A(Text("some other text")));
        if (i < 6) handle(s + 96, process(i + 1));
    }
#ifdef __linux__
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);   // lets the test read this process
#endif
    printf("%llx\n", static_cast<unsigned long long>(A(base))); fflush(stdout);
    while (getchar() != EOF) {}
}
