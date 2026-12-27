// resolver_test RULES TABLE EXE [REFERENCE]     resolve and compare; TABLE - for none
// resolver_test RULES TABLE EXE --dump          list every result, for version_table.py
// resolver_test RULES TABLE EXE --selftest      damage a copy of the image and check that nothing is guessed
#include "version/image_file.h"
#include "version/resolver.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
using namespace resolve;
static int g_fail = 0;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); g_fail += !ok; }

int main(int argc, char** argv) {
    if (argc < 4) { puts("usage: resolver_test RULES TABLE EXE [REFERENCE | --dump | --selftest]"); return 2; }
    std::string err, why;
    Resolver r;
    const std::string rules = Slurp(argv[1]);
    if (!r.LoadRules(rules, &err)) { printf("bad rules: %s\n", err.c_str()); return 2; }
    const std::string table = std::strcmp(argv[2], "-") ? Slurp(argv[2]) : "";
    if (!r.LoadTable(table, &err)) { printf("bad table: %s\n", err.c_str()); return 2; }
    auto image = MapExe(Slurp(argv[3]));
    const uint64_t base = 0x140000000;
    auto run = [&] { return r.Run({image.data(), image.size(), base}, &err); };
    auto t0 = std::chrono::steady_clock::now();
    if (!run()) { printf("cannot use image: %s\n", err.c_str()); return 2; }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (argc > 4 && !std::strcmp(argv[4], "--dump")) {
        for (auto& [id, x] : r.Addresses()) printf("0x%x\t%s\t%u\t%d\n", id, Name(x.status), x.value, x.total);
        for (auto& [id, x] : r.Positions()) printf("%s\t%s\t%u\t%d\n", id.c_str(), Name(x.status), x.value, x.total);
        return 0;
    }
    std::map<std::string, int> n; for (auto& [id, x] : r.Addresses()) ++n[Name(x.status)];
    printf("resolved in %lld ms; addresses:", static_cast<long long>(ms)); for (auto& [k, v] : n) printf(" %s %d", k.c_str(), v);
    puts("");
    if (argc > 4 && !std::strcmp(argv[4], "--selftest")) {
        const auto clean = image;
        auto put = [&](uint32_t at, uint32_t v) { std::memcpy(image.data() + at, &v, 4); };
        auto reset = [&] { image = clean; };
        const uint32_t kill = 0xD4BB40, checkpoint = 0x1200770, face = 0xC31230, stick = 0x158F710;
        // 1. A function moves elsewhere and only its registration follows: rules disagree.
        for (uint32_t i = 0x1000; i + 24 < 0x2A85000; ++i) if (image[i] == 0x48 && image[i + 1] == 0x8D && image[i + 2] == 0x15 && image[i + 7] == 0x48 && image[i + 14] == 0xE9) { int32_t d; std::memcpy(&d, &image[i + 3], 4); if (i + 7 + d == kill) { put(i + 3, d + 0x100); break; } }
        run(); Check(r.Address(kill).status == Status::Conflict, "rules that disagree give a conflict, not a guess"); reset();
        // 2. A pattern-only function changes.
        auto patternOnly = [&](Resolver& q) {   // the same rules, but only one pattern for this function
            std::istringstream in(rules); std::string l, out; bool here = false;
            while (std::getline(in, l)) { if (l[0] == 'A') here = std::stoul(l.substr(2), nullptr, 16) == face; if (!here || l[0] == 'A' || l[0] == 'P') out += l + "\n"; }
            return q.LoadRules(out, &err) && q.LoadTable(table, &err) && q.Run({image.data(), image.size(), base}, &err); };
        { Resolver q; Check(patternOnly(q) && q.Address(face).status == Status::Weak, "a single pattern counts as weak"); }
        image[face] ^= 0xFF;
        { Resolver q; Check(patternOnly(q) && q.Address(face).status == Status::Missing && !q.Feature("partner movement and aim", &why) && q.Feature("checkpoints and restart", &why), "changed pattern-only function is missing, only its features are off"); }
        run(); Check(r.Address(face).status == Status::Ok && r.Address(face).value == face, "with second rules the changed function is still found"); reset();
        // 3. A second copy of that function appears.
        std::memcpy(&image[0x2A80000], &image[face], 0xC0); { Resolver q; Check(patternOnly(q) && q.Address(face).status == Status::Missing, "two matches for one pattern count as no match"); } reset();
        // 3b. The controller copy has a second rule: the fields it uses.
        std::memset(&image[stick], 0x90, 24); run(); Check(r.Address(stick).status == Status::Weak && r.Address(stick).value == stick, "function with changed code is still found by the fields it uses"); reset();
        // 4. The start of a function found by text changes.
        std::memset(&image[checkpoint], 0x90, 32); run(); Check(r.Address(checkpoint).status == Status::Ok && r.Address(checkpoint).value == checkpoint, "function with changed code is still found by its text"); reset();
        // 5. Every use of a position moves by 8; then only some of them.
        auto shift = [&](uint32_t pos, int limit) { int c = 0; for (uint32_t i = 0x1000; i + 4 < 0x2A85000 && c < limit; ++i) { uint32_t v; std::memcpy(&v, &image[i], 4); if (v == pos) { put(i, pos + 8); ++c; i += 3; } } return c; };
        shift(20672, 1 << 30); run(); Check(r.Position("Player+20672").status == Status::Ok && r.Position("Player+20672").value == 20680, "a moved position is followed"); reset();
        { int all = shift(20672, 1 << 30); reset(); bool conflict = false, guessed = false;
          for (int part = 1; part < 8; ++part) { shift(20672, all * part / 8); run(); auto& x = r.Position("Player+20672"); conflict |= x.status == Status::Conflict; guessed |= x.status == Status::Ok && x.value != 20672 && x.value != 20680; reset(); }
          Check(conflict && !guessed, "a position moved in only some places gives a conflict"); }
        // 5b. An object inside an object: the sum follows its parts.
        { const uint32_t set = r.Address(0x1473BA0).value; bool done = false; for (uint32_t i = set; i < set + 0x200 && !done; ++i) if (!std::memcmp(&image[i], "\xC5\x7A\x11\x5B\x30", 5)) image[i + 4] = 0x34, done = true;
          run(); Check(done && r.Position("CameraManager+352").value == 356 && r.Position("CameraManager+352").status == Status::Weak && r.Position("CameraManager+320").value == 320, "a sum of two positions follows its parts"); reset();
          Resolver q; Check(!q.LoadRules("O\tX+1\nH\tY+1\n", &err) && q.LoadRules("O\tX+1\nH\tX+1\tX+1\n", &err) && q.Run({image.data(), image.size(), base}, &err) && !Usable(q.Position("X+1").status), "a broken or circular sum gives nothing"); }
        // 5c. One missing thing is enough to refuse the whole version.
        { run(); bool before = r.Supported(&why); Resolver q, none; image[face] ^= 0xFF; bool after = patternOnly(q) && !q.Supported(&why) && why.find("partner movement and aim") != why.npos;
          Check(before && after && !none.Supported(&why), "one missing address refuses the whole version"); reset(); }
        // 6. Broken images.
        { auto cut = clean; cut.resize(0x2000000); Resolver q; q.LoadRules(Slurp(argv[1]), &err); q.Run({cut.data(), cut.size(), base}, &err); Check(!q.Feature("second player", &why), "a cut-off image turns features off without a crash"); }
        { std::vector<uint8_t> junk(0x100000, 0x5A); Resolver q; q.LoadRules(Slurp(argv[1]), &err); Check(!q.Run({junk.data(), junk.size(), base}, &err), "junk is rejected"); }
        { unsigned s = 1; for (int i = 0; i < 20000; ++i) { s = s * 1103515245 + 12345; image[(uint64_t(s) * 7919) % image.size()] = uint8_t(s >> 16); } bool wrong = false; if (run()) for (auto& [id, x] : r.Addresses()) wrong |= Usable(x.status) && x.value != id; Check(!wrong, "20000 random byte changes give no wrong address"); reset(); }
        { Resolver q; Check(q.LoadRules("A\t0x1000\ta\nV\tA\t0x2000\t48 E8\nA\t0x2000\tb\nV\tA\t0x1000\t48 E8\n", &err) && q.Run({image.data(), image.size(), base}, &err) && q.Address(0x1000).status == Status::Missing && q.Addresses().size() == 2, "rules that only lead to each other end as missing"); }
        // 6b. The table fills gaps for its own version only and never overrules the code.
        { uint32_t pe; std::memcpy(&pe, &image[0x3C], 4); uint32_t stamp, size; std::memcpy(&stamp, &image[pe + 8], 4); std::memcpy(&size, &image[pe + 80], 4);
          std::string example;   // one place that nothing vouches for: too few sources
          { size_t o = rules.find("O\tPlayer+20672\n"), l = rules.find('\n', o) + 1; example = "O\tExample+20672\nF" + rules.substr(l + 1, rules.find('\n', l) - l); }
          auto with = [&](uint32_t s, const std::string& rows, Resolver& q) { return q.LoadRules(rules + example, &err) && q.LoadTable("V\tgame\t" + std::to_string(s) + "\t" + std::to_string(size) + "\n" + rows, &err) && q.Run({image.data(), image.size(), base}, &err); };
          const std::string gap = "MeshEntry+24", few = "Example+20672", sure = "Player+20672"; auto row = [](const std::string& id, const char* v) { return "T\t" + id + "\t" + v + "\n"; };
          { Resolver q; Check(with(stamp, row(gap, "24") + row(few, "20672"), q) && q.Position(gap).status == Status::Table && q.Position(gap).value == 24 && q.Position(few).status == Status::Table && q.Version() == "game", "a confirmed table value fills a gap"); }
          { Resolver q; Check(with(stamp, row(gap, "104?"), q) && q.Position(gap).status == Status::Proposed && !q.Feature("partner look", &why), "an unconfirmed table value is not used"); }
          { Resolver q; q.acceptProposals = true; Check(with(stamp, row(gap, "104?"), q) && q.Position(gap).status == Status::Table, "a test build can use unconfirmed values"); }
          { Resolver q; Check(with(stamp + 1, row(gap, "24"), q) && q.Position(gap).status == Status::Missing && q.Version().empty(), "values of another game version are not used"); }
          { Resolver q; Check(with(stamp, row(sure, "20680") + row(few, "48"), q) && q.Position(sure).status == Status::Conflict && q.Position(few).status == Status::Conflict, "a table value that contradicts the code gives a conflict"); }
          { std::string only = "A\t0x1000\ta\nV\tA\t0x2000\t48 E8\nA\t0x2000\tb\nV\tA\t0x1000\t48 E8\n"; Resolver q; Check(q.LoadRules(only, &err) && q.LoadTable("V\tgame\t" + std::to_string(stamp) + "\t" + std::to_string(size) + "\nT\t0x1000\t0x1230\nT\t0x3000\t0x1240\nT\t0x4000\t0xFFFFFFF0\n", &err) && q.Run({image.data(), image.size(), base}, &err) && q.Address(0x1000).value == 0x1230 && q.Address(0x3000).status == Status::Table && q.Address(0x4000).status == Status::Missing, "addresses can come from the table too, but only inside the game"); }
          bool bad = false; for (const char* t : {"T\tx\t1\n", "V\ta\t1\t1\nT\tx\n", "V\ta\t1\t1\nT\tx\t1x\n", "V\ta\t1\t1\nT\tx\t?\n", "V\ta\t1\t1\nT\tx\t1\nT\tx\t1\n", "V\ta\t1\t1\nV\tb\t1\t1\n", "V\ta\t1\t1\nT\t0x10\t1\nT\t16\t1\n"}) { Resolver q; bad |= q.LoadTable(t, &err); } Check(!bad, "damaged tables are rejected"); }
        // 7. As inside the game: loaded at another base, pointers relocated, script objects constructed.
        { const uint64_t moved = 0x7FF6A0000000; auto u = [&](uint32_t at) { uint32_t v; std::memcpy(&v, &clean[at], 4); return v; };
          uint32_t pe = u(0x3C), rel = u(pe + 24 + 112 + 40), size = u(pe + 24 + 112 + 44);
          for (uint32_t b = rel; b + 8 < rel + size && u(b + 4) >= 8; b += u(b + 4)) for (uint32_t e = b + 8; e + 2 <= b + u(b + 4); e += 2) {
              uint32_t x = u(e) & 0xFFFF; if (x >> 12 != 10) continue;
              uint64_t p; uint32_t at = u(b) + (x & 0xFFF); std::memcpy(&p, &image[at], 8); p += moved - base; std::memcpy(&image[at], &p, 8); }
          auto same = [&] { bool ok = r.Run({image.data(), image.size(), moved}, &err); for (auto& [id, x] : r.Addresses()) ok &= Usable(x.status) && x.value == id; return ok; };
          Check(same(), "all addresses right at a relocated base");
          int built = 0;
          for (uint32_t i = 0x1000; i + 24 < 0x2A85000; ++i) { const uint8_t* d = &clean[i]; if (d[0] != 0x48 || d[1] != 0x8D || d[2] != 0x15 || d[7] != 0x48 || d[8] != 0x8D || d[9] != 0x0D || d[14] != 0xE9) continue;
              uint32_t fn = i + 7 + u(i + 3), obj = i + 14 + u(i + 10), ctor = i + 19 + u(i + 15); if (ctor != 0x160F900 || obj + 16 > image.size()) continue;
              uint64_t vt = moved + ctor + 7 + u(ctor + 3), f = moved + fn; std::memcpy(&image[obj], &vt, 8); std::memcpy(&image[obj + 8], &f, 8); ++built; }
          Check(built > 5000 && same(), "still right once the script objects are constructed"); reset(); }
        printf("%s\n", g_fail ? "SELFTEST FAILED" : "selftest passed"); return g_fail != 0;
    }
    if (argc > 4) {
        std::istringstream f(Slurp(argv[4])); std::string a, b; int ok = 0, wrong = 0, none = 0;
        std::map<uint32_t, uint32_t> ref; while (f >> a >> b) ref[std::stoul(a, nullptr, 16)] = std::stoul(b, nullptr, 16);
        for (auto& [id, x] : r.Addresses()) {
            bool found = Usable(x.status);
            if (!found) { ++none; printf("  not usable 0x%X: %s\n", id, Name(x.status)); }
            else if (!ref.count(id)) printf("  no reference for 0x%X, found 0x%X by %s\n", id, x.value, x.kinds.c_str());
            else if (ref[id] == x.value) ++ok; else { ++wrong; printf("  WRONG 0x%X: 0x%X, expected 0x%X\n", id, x.value, ref[id]); }
        }
        printf("against reference: %d right, %d wrong, %d not usable\n", ok, wrong, none); g_fail += wrong;
    }
    printf("weak:"); for (auto& [id, x] : r.Addresses()) if (x.status == Status::Weak) printf(" 0x%X", id);
    printf("\npositions not ok:"); for (auto& [id, x] : r.Positions()) if (x.status != Status::Ok && x.status != Status::Table) printf(" %s=%u(%s,%d)", id.c_str(), x.value, Name(x.status), x.total);
    { int good = 0, moved = 0; std::map<Status, int> by; for (auto& [id, x] : r.Positions()) ++by[x.status]; for (auto& [id, x] : r.Positions()) if (Usable(x.status)) { ++good; if (std::to_string(x.value) != id.substr(id.rfind('+') + 1)) { ++moved; printf(" MOVED %s=%u", id.c_str(), x.value); } } printf("\nversion in the table: %s\npositions usable %d of %zu: %d by rule, %d from the table; %d wait for confirmation; moved %d", r.Version().empty() ? "none" : r.Version().c_str(), good, r.Positions().size(), by[Status::Ok] + by[Status::Weak], by[Status::Table], by[Status::Proposed], moved); }
    why.clear(); printf("\nthe mod would %s\n", r.Supported(&why) ? "start" : "REFUSE to start");
    puts("features:"); for (auto& f : r.Features()) { why.clear(); bool on = r.Feature(f, &why); printf("  %-20s %s %s\n", f.c_str(), on ? "on" : "OFF", why.c_str()); }
    return g_fail != 0;
}
