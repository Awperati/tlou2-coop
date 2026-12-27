// Test target for trace: runs three small functions of the real 1.0 exe in a loop, on invented objects. The game itself is never started.
// fake_code EXE    Prints BASE and the addresses to watch. Answers every input line with its loop counter.
#include "version/image_file.h"
#include <atomic>
#include <cstdio>
#include <iostream>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <thread>
#include <unistd.h>
using Fn = __attribute__((ms_abi)) uint64_t (*)(void*, void*, int32_t, uint8_t);
static uint8_t* New(size_t n) { return static_cast<uint8_t*>(aligned_alloc(16, n)); }
template <class T> static void Put(uint8_t* p, uint64_t at, T v) { std::memcpy(p + at, &v, sizeof v); }
int main(int argc, char** argv) {
    auto image = argc > 1 ? MapExe(Slurp(argv[1])) : std::vector<uint8_t>(); if (image.empty()) return 2;
    auto base = static_cast<uint8_t*>(mmap(nullptr, image.size(), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)); if (base == MAP_FAILED) return 2;
    std::memcpy(base, image.data(), image.size());
    uint8_t *draw = New(64), *mesh = New(912 * 2), *player = New(0x200), *link = New(16), *machine = New(64), *info = New(64), *owner = New(64), *inner = New(64), *table = New(256), *block = New(256);
    for (auto [p, n] : {std::pair(draw, 64), {mesh, 1824}, {player, 512}, {link, 16}, {machine, 64}, {info, 64}, {owner, 64}, {inner, 64}, {table, 256}, {block, 256}}) std::memset(p, 0, size_t(n));
    Put(draw, 8, mesh); Put(draw, 20, 2);                                                                   // 0x14847d0 compares a number at mesh+40
    Put(player, 152, link); Put(link, 0, machine); Put(machine, 16, info);                                  // 0x133d6b0 reads machine+16 into its own address register
    Put(inner, 0, table); for (uint64_t i = 0; i < 32; ++i) Put(table, 8 * i, base + 0x134E740);             // 0x2a8fa0 calls table+32; the target only returns
    std::atomic<uint64_t> n{0};
    auto once = [&] {
        uint8_t mine[64], out[64], copy[256]; std::memcpy(mine, owner, 64); Put(mine, 0x38, inner);
        reinterpret_cast<Fn>(base + 0x14847D0)(draw, reinterpret_cast<void*>(5), -1, 0); reinterpret_cast<Fn>(base + 0x133D6B0)(player, out, 0, 0); reinterpret_cast<Fn>(base + 0x2A8FA0)(mine, nullptr, 0, 0);
        std::memcpy(copy, block, sizeof copy); asm volatile("" : : "r"(copy) : "memory"); ++n; usleep(500);
    };
    for (int i = 0; i < 3; ++i) std::thread([&] { for (;;) once(); }).detach();
    std::thread([&] { for (;;) { std::thread([&] { for (int k = 0; k < 4; ++k) once(); }).join(); } }).detach();   // threads that come and go
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);
    auto at = [](uint8_t* p) { return reinterpret_cast<unsigned long long>(p); };
    printf("%llx %llx %llx %llx %llx\n", at(base), at(mesh + 40), at(machine + 16), at(table + 32), at(block + 64)); fflush(stdout);
    for (std::string l; std::getline(std::cin, l);) { printf("%llu\n", static_cast<unsigned long long>(n.load())); fflush(stdout); }
    _exit(0);
}
