#include "resolver.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

namespace resolve {
namespace {
const Result kMissing{};
std::vector<std::string_view> Split(std::string_view s, char c) {
    std::vector<std::string_view> out;
    for (size_t i = 0;;) {
        size_t j = s.find(c, i);
        out.push_back(s.substr(i, j == s.npos ? s.npos : j - i));
        if (j == s.npos) return out;
        i = j + 1;
    }
}
template <class T> bool Number(std::string_view s, T& out, int radix = 10) {
    if (s.size() > 2 && s[0] == '0' && s[1] == 'x') { s.remove_prefix(2); radix = 16; }
    auto r = std::from_chars(s.data(), s.data() + s.size(), out, radix);
    return !s.empty() && r.ec == std::errc() && r.ptr == s.data() + s.size();
}
// Adds a value to a "must be the only one" slot.
template <class M, class K> void Only(M& m, const K& key, uint32_t value, uint32_t ambiguous) {
    auto [it, fresh] = m.try_emplace(key, value);
    if (!fresh && it->second != value) it->second = ambiguous;
}
}  // namespace

const char* Name(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Weak: return "weak";
        case Status::Proposed: return "in the table, not confirmed";
        case Status::Table: return "table";
        case Status::Conflict: return "conflict";
        case Status::TooFewSources: return "too few sources";
        default: return "missing";
    }
}

bool Resolver::ParsePattern(std::string_view s, Pattern& out) {
    for (auto t : Split(s, ' ')) {
        uint8_t b = 0;
        if (t == "??") out.bytes.push_back(-1);
        else if (t.size() == 2 && Number(t, b, 16)) out.bytes.push_back(b);
        else return false;
    }
    // Four fixed bytes in a row to look the pattern up by; prefer ones that are not mostly zeros.
    int best = -1;
    for (size_t i = 0; i + 4 <= out.bytes.size(); ++i) {
        int score = 0; bool fixed = true;
        for (size_t j = i; j < i + 4; ++j) { fixed &= out.bytes[j] >= 0; score += out.bytes[j] != 0 && out.bytes[j] != 0x48 && out.bytes[j] != 0xCC; }
        if (fixed && score > best) { best = score; out.at = static_cast<int>(i); }
    }
    return true;
}

bool Resolver::LoadRules(std::string_view text, std::string* error) {
    std::vector<Rule>* into = nullptr;
    int line = 0;
    for (auto l : Split(text, '\n')) {
        ++line;
        if (l.empty()) continue;
        auto f = Split(l, '\t');
        auto fail = [&] { if (error) *error = "rules line " + std::to_string(line); return false; };
        if (f[0].size() != 1 || f.size() < 2) return fail();
        Rule r{}; r.type = f[0][0];
        uint32_t id = 0;
        auto anchor = [&](size_t i) {
            r.anchorKind = f[i].size() == 1 ? f[i][0] : 0;
            r.text = f[i + 1];
            if (r.anchorKind == 'S') for (size_t p; (p = r.text.find("\\n")) != r.text.npos;) r.text.replace(p, 2, "\n");
            if (r.anchorKind == 'A') return Number(f[i + 1], r.hash);
            return r.anchorKind == 'S' || (r.anchorKind == 'N' && Number(f[i + 1], r.hash, 16));
        };
        bool ok = false;
        switch (r.type) {
            case 'A': if (!Number(f[1], id)) return fail(); into = &addressRules_[id]; continue;
            case 'O': into = &positionRules_[std::string(f[1])]; continue;
            case 'R': for (size_t i = 2; i < f.size(); ++i) features_[std::string(f[1])].emplace_back(f[i]); continue;
            case 'N': r.anchorKind = 'N'; ok = Number(f[1], r.hash, 16); break;
            case 'S': r.anchorKind = 'S'; r.text = f[1]; ok = true; break;
            case 'V': ok = f.size() == 4 && anchor(1) && ParsePattern(f[3], r.a); break;
            case 'C': ok = f.size() == 5 && anchor(1) && ParsePattern(f[3], r.a) && ParsePattern(f[4], r.b); break;
            case 'D': r.anchorKind = 'N'; ok = f.size() == 3 && Number(f[1], r.hash, 16) && ParsePattern(f[2], r.a); if (ok) twins_[r.hash]; break;
            case 'T': ok = f.size() == 4 && anchor(1) && Number(f[3], r.number); break;
            case 'M': ok = f.size() == 6 && anchor(1) && (f[3] == "-" || ParsePattern(f[3], r.a)) && ParsePattern(f[4], r.b) && Number(f[5], r.number); break;
            case 'P': ok = ParsePattern(f[1], r.a); break;
            case 'U': ok = f.size() == 3 && ParsePattern(f[1], r.a) && Number(f[2], r.number); break;
            case 'I': r.anchorKind = 'N'; ok = f.size() == 3 && Number(f[1], r.hash, 16) && Number(f[2], r.number); break;
            case 'K': for (size_t i = 1; i < f.size(); ++i) { uint32_t v = 0; if (!Number(f[i], v) || v < 0x100) return fail(); r.fields.push_back(v); } ok = r.fields.size() >= 3 && r.fields.size() <= 32; break;
            case 'H': r.text = f[1]; ok = f.size() == 3; if (ok) r.other = f[2]; break;
            case 'F': case 'G': ok = f.size() == 6 && anchor(1) && ParsePattern(f[3], r.a) && Number(f[4], r.number) && Number(f[5], r.width) && r.number >= 0 && (r.width == 1 || r.width == 4); break;
        }
        if (!ok || !into) return fail();
        into->push_back(std::move(r));
    }
    return true;
}

std::string Resolver::AddressKey(uint32_t id) { char b[16]; std::snprintf(b, sizeof b, "0x%x", id); return b; }

bool Resolver::LoadTable(std::string_view text, std::string* error) {
    versions_.clear(); table_.clear();
    int line = 0;
    for (auto l : Split(text, '\n')) {
        ++line;
        auto fail = [&](const char* why) { versions_.clear(); table_.clear(); if (error) *error = "table line " + std::to_string(line) + ": " + why; return false; };
        if (l.empty() || l[0] == '#') continue;
        auto f = Split(l, '\t');
        if (f[0] == "E") continue;   // how a value was found or checked, for people and the script
        if (f[0] == "V") {
            Version_ v;
            if (!table_.empty()) return fail("versions must come first");
            if (f.size() != 4 || f[1].empty() || !Number(f[2], v.stamp) || !Number(f[3], v.size)) return fail("bad version");
            v.name = f[1];
            for (auto& o : versions_) if (o.name == v.name || (o.stamp == v.stamp && o.size == v.size)) return fail("version listed twice");
            versions_.push_back(v);
            continue;
        }
        if (f[0] != "T" || f.size() != versions_.size() + 2 || f[1].empty()) return fail("bad row");
        uint32_t id = 0;
        std::vector<Cell> cells;
        for (size_t i = 2; i < f.size(); ++i) {   // 48 confirmed, 48? proposed, "rule" found by rules, "-" unknown
            Cell c; auto t = f[i];
            if (t != "-" && t != "rule") {
                c.known = true; c.confirmed = !t.ends_with('?');
                if (!c.confirmed) t.remove_suffix(1);
                if (!Number(t, c.value)) return fail("bad value");
            }
            cells.push_back(c);
        }
        if (!table_.emplace(Number(f[1], id) ? AddressKey(id) : std::string(f[1]), std::move(cells)).second) return fail("listed twice");
    }
    return true;
}
const Resolver::Cell* Resolver::TableCell(const std::string& id) const {
    auto it = column_ < 0 ? table_.end() : table_.find(id);
    return it != table_.end() && it->second[column_].known ? &it->second[column_] : nullptr;
}
// Rules come first. The table fills gaps; if it contradicts what the rules read, nothing is used.
void Resolver::FromTable(const std::string& id, Result& out) const {
    const Cell* c = TableCell(id);
    if (!c) return;
    const bool confirmed = c->confirmed || acceptProposals, one = out.status == Status::Ok || out.status == Status::Weak || out.status == Status::TooFewSources;
    if (one && out.value != c->value) { if (confirmed) out.status = Status::Conflict; return; }
    if (Usable(out.status) || (!confirmed && out.status == Status::Conflict)) return;
    out.value = c->value; out.status = confirmed ? Status::Table : Status::Proposed;
}

uint32_t Resolver::U32(uint64_t rva) const { uint32_t v = 0; if (rva + 4 <= img_.size) std::memcpy(&v, img_.data + rva, 4); return v; }
uint64_t Resolver::U64(uint64_t rva) const { uint64_t v = 0; if (rva + 8 <= img_.size) std::memcpy(&v, img_.data + rva, 8); return v; }
uint32_t Resolver::Rip(uint64_t dispAt) const {
    int64_t t = static_cast<int64_t>(dispAt) + 4 + static_cast<int32_t>(U32(dispAt));
    return dispAt + 4 <= img_.size && t > 0 && t < static_cast<int64_t>(img_.size) ? static_cast<uint32_t>(t) : kNone;
}

bool Resolver::ParseImage(std::string* error) {
    auto fail = [&](const char* why) { if (error) *error = why; return false; };
    text_ = rdata_ = pdata_ = {};
    uint32_t pe = U32(0x3C);
    if (img_.size < 0x1000 || img_.data[0] != 'M' || img_.data[1] != 'Z' || pe > img_.size - 0x200 || U32(pe) != 0x4550) return fail("not a PE image");
    uint32_t count = U32(pe + 4) >> 16, table = pe + 24 + (U32(pe + 20) & 0xFFFF);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t s = table + 40ull * i;
        if (s + 40 > img_.size) return fail("bad section table");
        Section sec{U32(s + 12), U32(s + 8)};
        if (sec.rva >= img_.size) continue;
        sec.size = std::min<uint64_t>(sec.size, img_.size - sec.rva);
        std::string_view name(reinterpret_cast<const char*>(img_.data + s), 8);
        name = name.substr(0, name.find('\0'));
        if (name == ".text") text_ = sec; else if (name == ".rdata") rdata_ = sec; else if (name == ".pdata") pdata_ = sec;
    }
    if (text_.size < 64 || rdata_.size < 64 || pdata_.size < 12) return fail("sections missing");
    // Function table. Large functions are split; each part leads back to the first one.
    spans_.clear();
    for (uint64_t at = pdata_.rva; at + 12 <= uint64_t(pdata_.rva) + pdata_.size; at += 12) {
        Span s{U32(at), U32(at + 4), U32(at)};
        if (!s.begin || s.end <= s.begin || s.begin < text_.rva || s.end > text_.rva + text_.size) continue;
        uint64_t info = U32(at + 8);
        for (int i = 0; i < 8 && info + 4 <= img_.size && (img_.data[info] >> 3 & 4); ++i) {
            uint64_t parent = info + 4 + ((img_.data[info + 2] + 1) & ~1) * 2;
            s.primary = U32(parent); info = U32(parent + 8);
        }
        spans_.push_back(s);
    }
    std::sort(spans_.begin(), spans_.end(), [](const Span& a, const Span& b) { return a.begin < b.begin; });
    return spans_.empty() ? fail("no function table") : true;
}
uint32_t Resolver::Primary(uint32_t rva) const {
    auto it = std::upper_bound(spans_.begin(), spans_.end(), rva, [](uint32_t v, const Span& s) { return v < s.begin; });
    return it != spans_.begin() && rva < (--it)->end ? it->primary : kNone;
}
uint32_t Resolver::End(uint32_t f) const {
    auto it = std::lower_bound(spans_.begin(), spans_.end(), f, [](const Span& s, uint32_t v) { return s.begin < v; });
    return it != spans_.end() && it->begin == f && it->primary == f ? it->end : 0;
}

uint32_t Resolver::WholeEnd(uint32_t f) const {
    uint32_t end = End(f);
    for (auto it = std::lower_bound(spans_.begin(), spans_.end(), end, [](const Span& s, uint32_t v) { return s.begin < v; }); end && it != spans_.end() && it->begin == end && it->primary == f; ++it) end = it->end;
    return end;
}

bool Resolver::Match(uint64_t at, const Pattern& p) const {
    if (at + p.bytes.size() > img_.size) return false;
    for (size_t i = 0; i < p.bytes.size(); ++i) if (p.bytes[i] >= 0 && img_.data[at + i] != p.bytes[i]) return false;
    return true;
}
// The only function that contains all these numbers, e.g. the fields of the object it works on.
uint32_t Resolver::ByFields(const std::vector<uint32_t>& fields) const {
    std::unordered_map<uint32_t, uint32_t> seen;
    uint32_t hit = kNone;
    const uint32_t lo = *std::min_element(fields.begin(), fields.end()), hi = *std::max_element(fields.begin(), fields.end());
    for (uint32_t i = text_.rva; i + 4 <= text_.rva + text_.size; ++i) {
        const uint32_t v = U32(i);
        if (v < lo || v > hi) continue;
        for (size_t k = 0; k < fields.size(); ++k) if (fields[k] == v) if (uint32_t f = Primary(i)) seen[f] |= 1u << k;
    }
    const uint32_t all = fields.size() == 32 ? 0xFFFFFFFF : (1u << fields.size()) - 1;
    for (auto& [f, mask] : seen) if (mask == all) { if (hit) return kAmbiguous; hit = f; }
    return hit;
}
uint32_t Resolver::FunctionSize(uint32_t rva) const {
    if (uint32_t end = End(rva)) return end - rva;
    if (rva < text_.rva || rva >= text_.rva + text_.size || Primary(rva)) return 0;   // inside another function
    auto next = std::lower_bound(spans_.begin(), spans_.end(), rva, [](const Span& s, uint32_t v) { return s.begin < v; });
    const uint32_t limit = next != spans_.end() ? next->begin : text_.rva + text_.size;
    // Functions start at multiples of 16; take the one that ends with padding up to such an address.
    for (uint32_t e = (rva + 16) & ~15u; e <= limit; e += 16) if (img_.data[e - 1] == 0xCC) return e - rva;
    return limit - rva;
}
std::vector<uint32_t> Resolver::Functions() const {
    std::vector<uint32_t> v;
    for (auto& s : spans_) if (s.begin == s.primary) v.push_back(s.begin);
    return v;
}
uint32_t Resolver::FindIn(uint32_t begin, uint32_t end, const Pattern& p) const {
    uint32_t hit = kNone;
    for (uint64_t i = begin; i + p.bytes.size() <= end; ++i) if (Match(i, p)) { if (hit) return kAmbiguous; hit = static_cast<uint32_t>(i); }
    return hit;
}

// One pass over the code collects script functions, users of the wanted texts and all whole-exe patterns.
void Resolver::Index() {
    for (auto& [hash, functions] : twins_) functions.clear();
    natives_.clear(); objects_.clear(); strings_.clear(); hits_.clear();
    std::unordered_map<std::string_view, int> wantedText;
    std::unordered_map<uint32_t, std::vector<const Pattern*>> byWord;
    std::vector<bool> maybe(65536);
    auto want = [&](const std::vector<Rule>& rules) { for (auto& r : rules) {
        if (r.anchorKind == 'S') wantedText[r.text] = 1;
        if ((r.type == 'P' || r.type == 'U') && r.a.at >= 0) {
            uint32_t w = 0;
            for (int i = 3; i >= 0; --i) w = w << 8 | static_cast<uint8_t>(r.a.bytes[r.a.at + i]);
            byWord[w].push_back(&r.a); maybe[w & 0xFFFF] = true;
        }
    } };
    for (auto& [id, rules] : addressRules_) want(rules);
    for (auto& [id, rules] : positionRules_) want(rules);
    std::unordered_map<uint32_t, std::string_view> textAt;
    const char* rd = reinterpret_cast<const char*>(img_.data + rdata_.rva);
    for (uint32_t i = 1; i < rdata_.size;) {
        size_t n = strnlen(rd + i, rdata_.size - i);
        if (auto it = wantedText.find({rd + i, n}); n && it != wantedText.end()) textAt[rdata_.rva + i] = it->first;
        i += static_cast<uint32_t>(n) + 1;
    }
    std::unordered_map<uint32_t, uint32_t> functionOf;                       // script object -> function
    std::vector<std::pair<uint64_t, uint32_t>> registered;                   // name hash, object
    const uint8_t* d = img_.data;
    const uint32_t end = text_.rva + text_.size - 24;
    for (uint32_t i = text_.rva; i < end; ++i) {
        uint32_t w = U32(i);
        if (maybe[w & 0xFFFF]) if (auto it = byWord.find(w); it != byWord.end())
            for (auto* p : it->second) if (i >= text_.rva + uint32_t(p->at) && Match(i - p->at, *p)) Only(hits_, p, i - p->at, kAmbiguous);
        if ((d[i] == 0x48 || d[i] == 0x4C) && d[i + 1] == 0x8D && (d[i + 2] & 0xC7) == 5) {
            uint32_t target = Rip(i + 3);
            if (auto it = textAt.find(target); it != textAt.end()) { uint32_t f = Primary(i); Only(strings_, std::string(it->second), f ? f : kAmbiguous, kAmbiguous); }
            // lea rdx,[function]; lea rcx,[object]; jmp constructor
            if (d[i] == 0x48 && d[i + 2] == 0x15 && d[i + 7] == 0x48 && d[i + 8] == 0x8D && d[i + 9] == 0x0D && d[i + 14] == 0xE9) Only(functionOf, Rip(i + 10), target, kAmbiguous);
        }
        if (d[i] == 0x49 && d[i + 1] == 0xB8)                                // mov r8, name hash, after lea rax,[object]
            for (uint32_t j = i; j > text_.rva && j + 16 > i; --j)
                if (d[j - 1] == 0x48 && d[j] == 0x8D && d[j + 1] == 0x05) { registered.push_back({U64(i + 2), Rip(j + 2)}); break; }
    }
    for (auto& [hash, object] : registered) if (auto it = functionOf.find(object); it != functionOf.end()) {
        if (auto t = twins_.find(hash); t != twins_.end() && it->second != kAmbiguous) t->second.push_back(it->second);
        Only(natives_, hash, it->second, kAmbiguous); Only(objects_, hash, object, kAmbiguous); }
}

uint32_t Resolver::Anchor(const Rule& r) const {
    uint32_t f = kNone;
    if (r.anchorKind == 'A') { const Result& a = Address(static_cast<uint32_t>(r.hash)); return Usable(a.status) ? a.value : kNone; }
    if (r.anchorKind == 'N') { if (auto it = natives_.find(r.hash); it != natives_.end()) f = it->second; }
    else if (auto it = strings_.find(r.text); it != strings_.end()) f = it->second;
    return f == kAmbiguous ? kNone : f;
}
uint32_t Resolver::Follow(uint32_t f, const Pattern& p) const {
    uint32_t end = f ? End(f) : 0, at = end ? FindIn(f, end, p) : kNone;
    return at && at != kAmbiguous && at + p.bytes.size() + 4 <= end ? Rip(at + p.bytes.size()) : kNone;
}

// The function some entries away from `function` in the only table that lists it.
uint32_t Resolver::TableNeighbor(uint32_t f, int distance) const {
    uint32_t at = kNone;
    if (f) for (uint32_t i = (rdata_.rva + 7) & ~7u; i + 8 <= rdata_.rva + rdata_.size; i += 8) if (U64(i) == img_.base + f) { if (at) return kNone; at = i; }
    const uint64_t p = at ? U64(at + 8ll * distance) : 0;
    return p > img_.base && p - img_.base < img_.size ? static_cast<uint32_t>(p - img_.base) : kNone;
}

bool Resolver::Run(const Image& image, std::string* error) {
    addresses_.clear(); positions_.clear();
    img_ = image;
    if (!img_.data || !ParseImage(error)) return false;
    Index();
    column_ = -1; version_.clear();
    const uint32_t pe = U32(0x3C), stamp = U32(pe + 8), size = U32(pe + 80);
    for (size_t i = 0; i < versions_.size(); ++i) if (versions_[i].stamp == stamp && versions_[i].size == size) { column_ = static_cast<int>(i); version_ = versions_[i].name; }
    auto inImage = [&](uint32_t v) { return v >= text_.rva && v < img_.size; };
    // Rules can start from another address of this list, so take the addresses in rounds. A circle is left unresolved.
    auto ready = [&](const std::vector<Rule>& rules) { return std::all_of(rules.begin(), rules.end(), [&](const Rule& r) { return r.anchorKind != 'A' || addresses_.count(static_cast<uint32_t>(r.hash)) || !addressRules_.count(static_cast<uint32_t>(r.hash)); }); };
    auto tableAddress = [&](uint32_t id) { const Cell* c = TableCell(AddressKey(id)); if (c && inImage(c->value)) FromTable(AddressKey(id), addresses_[id]); };
    for (auto& [key, cells] : table_) if (uint32_t id = 0; Number(key, id) && !addressRules_.count(id)) { addresses_[id]; tableAddress(id); }
    for (bool more = true; more;) { more = false;
    for (size_t before = 1, done = 0; done != before;) { before = done; for (auto& [id, rules] : addressRules_) {
        if (addresses_.count(id) || !ready(rules)) continue;
        ++done;
        Result& out = addresses_[id];
        std::map<uint32_t, int> votes; int patterns = 0;
        for (auto& r : rules) {
            uint32_t v = kNone; char kind = r.type;
            switch (r.type) {
                case 'N': case 'S': v = Anchor(r); break;
                case 'V': v = Follow(Anchor(r), r.a); break;
                case 'C': v = Follow(Follow(Anchor(r), r.a), r.b); break;
                case 'K': v = ByFields(r.fields); break;
                case 'T': v = TableNeighbor(Anchor(r), r.number); break;
                case 'D': if (auto t = twins_.find(r.hash); t != twins_.end()) for (uint32_t f : t->second) if (Match(f, r.a) && f != v) v = v ? kAmbiguous : f; break;
                case 'M': {   // entry of a class table, which the constructor writes into the object
                    uint32_t table = Follow(r.a.bytes.empty() ? Anchor(r) : Follow(Anchor(r), r.a), r.b);
                    uint64_t p = table ? U64(table + 8ull * r.number) : 0;
                    if (p > img_.base && p - img_.base < img_.size) v = static_cast<uint32_t>(p - img_.base);
                    break;
                }
                case 'P': case 'U': {
                    auto it = hits_.find(&r.a);
                    uint32_t at = it != hits_.end() ? it->second : r.a.at < 0 ? FindIn(text_.rva, text_.rva + text_.size, r.a) : kNone;
                    if (at && at != kAmbiguous) v = r.type == 'P' ? at : Rip(uint64_t(at) + r.number);
                    kind = 'P'; break;
                }
                case 'I': {   // slot of the script object class: constructor writes the table
                    auto it = objects_.find(r.hash);
                    if (it == objects_.end() || it->second == kAmbiguous) break;
                    uint64_t table = U64(it->second);
                    if (!table) {   // not constructed yet (exe file): read it from the constructor instead
                        for (uint32_t i = text_.rva; i + 24 < text_.rva + text_.size; ++i) {
                            const uint8_t* d = img_.data + i;
                            if (d[0] == 0x48 && d[1] == 0x8D && d[2] == 0x15 && d[7] == 0x48 && d[8] == 0x8D && d[9] == 0x0D && d[14] == 0xE9 && Rip(i + 10) == it->second) {
                                uint32_t c = Rip(i + 15);
                                if (c && U32(c) << 8 == 0x058D4800) table = img_.base + Rip(c + 3);
                                break;
                            }
                        }
                    }
                    uint64_t p = table > img_.base ? U64(table - img_.base + 8ull * r.number) : 0;
                    if (p > img_.base && p - img_.base < img_.size) v = static_cast<uint32_t>(p - img_.base);
                    break;
                }
            }
            if (!v || v == kAmbiguous || !inImage(v)) continue;
            ++votes[v]; ++out.total; patterns += kind == 'P' || kind == 'K';
            if (out.kinds.find(kind) == out.kinds.npos) out.kinds += kind;
        }
        if (votes.size() == 1) { out.value = votes.begin()->first; out.agree = out.total; out.status = patterns == out.total && patterns < 2 ? Status::Weak : Status::Ok; }
        else if (votes.size() > 1) out.status = Status::Conflict;   // never guess between answers
        tableAddress(id);
    } }
    for (auto& [id, rules] : addressRules_) if (!addresses_.count(id) && TableCell(AddressKey(id))) { addresses_[id]; tableAddress(id); more = true; break; }   // breaks a circle
    }
    for (auto& [id, rules] : addressRules_) addresses_[id];   // left over: missing
    for (auto& [id, rules] : positionRules_) {
        Result& out = positions_[id];
        std::map<uint32_t, int> votes; bool own = false;
        for (auto& r : rules) {
            uint32_t f = Anchor(r), size = f ? FunctionSize(f) : 0, end = f + size, at = size ? FindIn(f, end, r.a) : kNone;
            if (size && !at) if (uint32_t whole = WholeEnd(f); whole > end) at = FindIn(f, whole, r.a);
            if (at && at != kAmbiguous) { uint32_t v = U32(uint64_t(at) + r.number); ++votes[r.width == 1 ? v & 0xFF : v]; ++out.total; own |= r.type == 'G'; }
        }
        if (rules.size() == 1 && rules[0].type == 'H') continue;
        out.kinds = "F";
        if (votes.size() > 1) out.status = Status::Conflict;
        else if (votes.size() == 1) { out.value = votes.begin()->first; out.agree = out.total; out.status = out.total >= kMinPositionSources ? Status::Ok : own ? Status::Weak : Status::TooFewSources; }
        FromTable(id, out);
    }
    for (auto& [id, rules] : positionRules_) if (rules.size() == 1 && rules[0].type == 'H') {   // after all others: the sum of two
        Result& out = positions_[id]; const Result &a = Position(rules[0].text), &b = Position(rules[0].other);
        out.kinds = "H";
        if (a.status == Status::Conflict || b.status == Status::Conflict) out.status = Status::Conflict;
        else if (Usable(a.status) && Usable(b.status)) { out.value = a.value + b.value; out.agree = out.total = 1; out.status = Status::Weak; }
        FromTable(id, out);
    }
    for (auto& [key, cells] : table_) if (uint32_t id = 0; !Number(key, id) && !positionRules_.count(key)) FromTable(key, positions_[key]);
    return true;
}

const Result& Resolver::Address(uint32_t id) const { auto it = addresses_.find(id); return it != addresses_.end() ? it->second : kMissing; }
const Result& Resolver::Position(const std::string& id) const { auto it = positions_.find(id); return it != positions_.end() ? it->second : kMissing; }
bool Resolver::Supported(std::string* why) const {
    bool ok = !features_.empty(); std::string all = ok ? "" : "no rules";
    for (auto& [name, needs] : features_) if (std::string one; !Feature(name, &one)) { ok = false; all += (all.empty() ? "" : "; ") + name + ": " + one; }
    if (why) *why = all;
    return ok;
}
std::vector<std::string> Resolver::Features() const { std::vector<std::string> v; for (auto& f : features_) v.push_back(f.first); return v; }
bool Resolver::Feature(const std::string& name, std::string* why) const {
    auto f = features_.find(name);
    if (f == features_.end()) { if (why) *why = "unknown feature"; return false; }
    for (auto& id : f->second) {
        uint32_t address = 0;
        const Result& r = Number(id, address) ? Address(address) : Position(id);
        if (Usable(r.status)) continue;
        if (why) *why = id + ": " + Name(r.status);
        return false;
    }
    return true;
}
}  // namespace resolve
