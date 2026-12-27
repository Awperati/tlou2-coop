// Test helper: loads an exe file the way Windows lays it out in memory.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
inline std::string Slurp(const char* p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
inline std::vector<uint8_t> MapExe(const std::string& f) {
    auto u = [&](size_t o) { uint32_t v = 0; if (o + 4 <= f.size()) std::memcpy(&v, f.data() + o, 4); return v; };
    uint32_t pe = u(0x3C), size = u(pe + 80), head = u(pe + 84), n = u(pe + 4) >> 16, t = pe + 24 + (u(pe + 20) & 0xFFFF);
    if (size < 0x1000 || size > (1u << 30) || head > f.size() || head > size) return {};
    std::vector<uint8_t> m(size);
    std::memcpy(m.data(), f.data(), head);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t s = t + 40 * i, vs = u(s + 8), va = u(s + 12), rs = std::min(u(s + 16), vs), ra = u(s + 20);
        if (uint64_t(ra) + rs <= f.size() && uint64_t(va) + rs <= size) std::memcpy(m.data() + va, f.data() + ra, rs);
    }
    return m;
}
