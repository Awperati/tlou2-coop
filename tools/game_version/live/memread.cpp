// Reads the memory of a running process. Read-only: it opens the process without any right to write, stop or debug it.
// memread MODULE [PID]    e.g. memread tlou-ii.exe. Without PID the only process with that module is used.
// First line: "ok PID BASE" or "error TEXT". Then for each input line "ADDR,SIZE ADDR,SIZE ..." (hex) one line of hex bytes; "-" means unreadable.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
static std::string Low(std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; }
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
static HANDLE g_process;
static uint64_t Base(uint32_t pid, const std::string& module) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    if (s == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32 m{}; m.dwSize = sizeof m; uint64_t base = 0;
    for (BOOL ok = Module32First(s, &m); ok && !base; ok = Module32Next(s, &m)) if (Low(m.szModule) == module) base = reinterpret_cast<uint64_t>(m.modBaseAddr);
    CloseHandle(s); return base;
}
static std::vector<uint32_t> Find(const std::string& module) {
    std::vector<uint32_t> v; HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return v;
    PROCESSENTRY32 p{}; p.dwSize = sizeof p;
    for (BOOL ok = Process32First(s, &p); ok; ok = Process32Next(s, &p)) if (Low(p.szExeFile) == module) v.push_back(p.th32ProcessID);
    CloseHandle(s); return v;
}
static bool Open(uint32_t pid) { return (g_process = OpenProcess(PROCESS_VM_READ, FALSE, pid)) != nullptr; }
static bool Read(uint64_t at, void* to, size_t n) { SIZE_T got = 0; return ReadProcessMemory(g_process, reinterpret_cast<const void*>(at), to, n, &got) && got == n; }
#else
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>
static int g_mem = -1;
static uint64_t Base(uint32_t pid, const std::string& module) {   // Proton maps the exe under its own name
    std::ifstream f("/proc/" + std::to_string(pid) + "/maps"); std::string l; uint64_t base = 0;
    while (std::getline(f, l)) if (l = Low(l); l.size() > module.size() && l.ends_with("/" + module)) { uint64_t b = std::stoull(l, nullptr, 16); if (!base || b < base) base = b; }
    return base;
}
static std::vector<uint32_t> Find(const std::string& module) {
    std::vector<uint32_t> v; DIR* d = opendir("/proc"); if (!d) return v;
    while (dirent* e = readdir(d)) if (isdigit(static_cast<unsigned char>(e->d_name[0])) && Base(static_cast<uint32_t>(std::stoul(e->d_name)), module)) v.push_back(static_cast<uint32_t>(std::stoul(e->d_name)));
    closedir(d); return v;
}
static bool Open(uint32_t pid) { return (g_mem = open(("/proc/" + std::to_string(pid) + "/mem").c_str(), O_RDONLY | O_CLOEXEC)) >= 0; }
static bool Read(uint64_t at, void* to, size_t n) { return pread(g_mem, to, n, static_cast<off_t>(at)) == static_cast<ssize_t>(n); }
#endif
int main(int argc, char** argv) {
    auto fail = [](const char* why) { printf("error %s\n", why); return 1; };
    if (argc < 2) return fail("usage: memread MODULE [PID]");
    const std::string module = Low(argv[1]); uint32_t pid = 0;
    if (argc > 2) pid = static_cast<uint32_t>(strtoul(argv[2], nullptr, 10));
    else { auto all = Find(module); if (all.size() != 1) return fail(all.empty() ? "no running process with this module" : "several processes with this module, give the PID"); pid = all[0]; }
    if (!pid || !Open(pid)) return fail("cannot open the process for reading");
    printf("ok %u %llx\n", pid, static_cast<unsigned long long>(Base(pid, module))); fflush(stdout);
    std::string line, out; std::vector<uint8_t> b;
    while (std::getline(std::cin, line)) {
        std::istringstream in(line); std::string item; out.clear();
        while (in >> item) {
            char* e = nullptr; const uint64_t at = strtoull(item.c_str(), &e, 16); const size_t n = *e == ',' ? strtoull(e + 1, nullptr, 16) : 0;
            if (!out.empty()) out += ' ';
            b.resize(n);
            if (!n || n > 1 << 20 || !Read(at, b.data(), n)) { out += '-'; continue; }
            for (uint8_t c : b) { out += "0123456789abcdef"[c >> 4]; out += "0123456789abcdef"[c & 15]; }
        }
        puts(out.c_str()); fflush(stdout);
    }
}
