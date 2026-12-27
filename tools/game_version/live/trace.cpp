// Finds the game code that uses a memory address: a debugger with up to 4 hardware watchpoints. It never writes game memory.
// trace PID BASE EXE SECONDS ADDR,SIZE [ADDR,SIZE ...]     PID and SECONDS decimal, the rest hex; SIZE 1, 2, 4 or 8, ADDR a multiple of it.
// The processor stops the thread after the instruction, so Zydis decodes the function from its start to find the one before. The code
// comes from the exe file, because a mod may have changed it in memory. EXE must be the running version.
// Output, tab-separated:  ok THREADS
//   hit WATCH COUNT INSTRUCTION(rva) DISPLACEMENT sure|likely read|write TEXT      likely: the instruction overwrote its own address register
//   done HITS NOT_ASSIGNED OUTSIDE_THE_EXE REASON
// Do not kill this program: it removes the watchpoints at the end, and the game crashes if they stay. Ctrl+C is fine.
#include "version/image_file.h"
#include <Zydis.h>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <tuple>
struct Watch { uint64_t at; uint32_t size; };
struct Cpu { uint64_t rip, r[16]; };   // r: rax rcx rdx rbx rsp rbp rsi rdi r8..r15
static std::vector<Watch> g_watch;
static volatile std::sig_atomic_t g_stop = 0;
static constexpr uint64_t kMaxHits = 20000;   // every hit pauses a thread for a moment
static uint64_t Dr7() { uint64_t v = 0; for (size_t i = 0; i < g_watch.size(); ++i) v |= 1ull << (2 * i) | (3ull | uint64_t(g_watch[i].size == 8 ? 2 : g_watch[i].size - 1) << 2) << (16 + 4 * i); return v; }

class Code {
public:
    bool Load(const char* path) {
        img_ = MapExe(Slurp(path)); if (img_.size() < 0x1000) return false;
        uint32_t pe = U32(0x3C); if (pe + 0xA8 > img_.size()) return false;
        for (uint32_t at = U32(pe + 0xA0), end = at + U32(pe + 0xA4); at && at + 12 <= end && end <= img_.size(); at += 12) if (U32(at)) functions_.emplace_back(U32(at), U32(at + 4));
        std::sort(functions_.begin(), functions_.end());
        return !functions_.empty() && ZYAN_SUCCESS(ZydisDecoderInit(&decoder_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)) && ZYAN_SUCCESS(ZydisFormatterInit(&format_, ZYDIS_FORMATTER_STYLE_INTEL));
    }
    size_t Size() const { return img_.size(); }
    // The instruction that ends exactly at `end`; 0 if there is none.
    uint32_t Before(uint32_t end) const {
        auto f = std::upper_bound(functions_.begin(), functions_.end(), std::pair(end - 1, UINT32_MAX));
        uint32_t from = 0;
        if (f != functions_.begin() && end <= std::prev(f)->second) from = std::prev(f)->first;
        else for (uint32_t at = (end - 1) & ~15u, n = 0; at > 16 && n < 64 && !from; at -= 16, ++n) if (img_[at - 1] == 0xCC || img_[at - 1] == 0xC3) from = at;   // small function without table entry
        ZydisDecodedInstruction i;
        for (uint32_t at = from; at && at < end; at += i.length) {
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&decoder_, nullptr, &img_[at], std::min<size_t>(15, img_.size() - at), &i))) return 0;
            if (at + i.length == end) return at;
        }
        return 0;
    }
    struct Use { int64_t disp = 0; bool sure = false, write = false, call = false; std::string text; };
    bool Uses(uint32_t at, uint64_t base, const Cpu& c, const Watch& w, Use& out) const {
        ZydisDecodedInstruction i; ZydisDecodedOperand o[ZYDIS_MAX_OPERAND_COUNT];
        if (!at || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder_, &img_[at], std::min<size_t>(15, img_.size() - at), &i, o)) || i.meta.category == ZYDIS_CATEGORY_STRINGOP) return false;   // block copies say nothing about a field
        auto full = [](ZydisRegister r) { return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r); };
        for (int k = 0; k < i.operand_count; ++k) {
            auto& m = o[k].mem;
            if (o[k].type != ZYDIS_OPERAND_TYPE_MEMORY || o[k].visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN || m.type != ZYDIS_MEMOP_TYPE_MEM || m.base == ZYDIS_REGISTER_RIP || m.segment == ZYDIS_REGISTER_GS || m.segment == ZYDIS_REGISTER_FS) continue;
            uint64_t ea = m.disp.value; bool lost = false;
            for (auto [r, scale] : {std::pair(m.base, 1), std::pair(m.index, int(m.scale))}) if (r != ZYDIS_REGISTER_NONE) {
                if (full(r) < ZYDIS_REGISTER_RAX || full(r) > ZYDIS_REGISTER_R15) return false;   // vector gather
                ea += c.r[ZydisRegisterGetId(r)] * uint64_t(scale);
                for (int j = 0; j < i.operand_count; ++j) lost |= o[j].type == ZYDIS_OPERAND_TYPE_REGISTER && (o[j].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && full(o[j].reg.value) == full(r);
            }
            if (!lost && ea != w.at) continue;   // also skips a wide access that only covers the watched bytes
            char text[128] = ""; ZydisFormatterFormatInstruction(&format_, &i, o, i.operand_count_visible, text, sizeof text, base + at, nullptr);
            out = {m.disp.value, !lost, (o[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0, i.meta.category == ZYDIS_CATEGORY_CALL, text};
            return true;
        }
        return false;
    }
private:
    uint32_t U32(size_t at) const { uint32_t v = 0; if (at + 4 <= img_.size()) std::memcpy(&v, &img_[at], 4); return v; }
    std::vector<uint8_t> img_; std::vector<std::pair<uint32_t, uint32_t>> functions_; ZydisDecoder decoder_{}; ZydisFormatter format_{};
};
static Code g_code;
static uint64_t g_base, g_hits, g_unknown, g_outside;
static std::map<std::tuple<size_t, uint32_t, bool>, std::pair<uint64_t, Code::Use>> g_found;
static bool ReadGame(uint64_t at, void* to, size_t n);
static void OnHit(const Cpu& c, uint64_t dr6) {
    auto in = [](uint64_t p) { return p > g_base && p - g_base < g_code.Size(); };
    for (size_t k = 0; k < g_watch.size(); ++k) if (dr6 >> k & 1) {
        ++g_hits; Code::Use use; uint32_t at = 0; uint64_t back = 0;
        if (in(c.rip) && (at = g_code.Before(uint32_t(c.rip - g_base))) && g_code.Uses(at, g_base, c, g_watch[k], use) && !use.call) {}
        else if (Cpu b = c; ReadGame(c.r[4], &back, 8) && in(back) && (at = g_code.Before(uint32_t(back - g_base))) && (b.r[4] += 8, g_code.Uses(at, g_base, b, g_watch[k], use)) && use.call) {}   // call [table+n]: the thread already stands in the called function
        else { ++(in(c.rip) ? g_unknown : g_outside); continue; }
        auto& f = g_found[{k, at, use.sure}]; ++f.first; f.second = use;
    }
}

#ifdef _WIN32
#include <windows.h>
static HANDLE g_process; static std::map<DWORD, HANDLE> g_threads;
static bool ReadGame(uint64_t at, void* to, size_t n) { SIZE_T got = 0; return ReadProcessMemory(g_process, reinterpret_cast<const void*>(at), to, n, &got) && got == n; }
static void Set(HANDLE t, bool on) {
    alignas(16) CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS; DWORD64* d[] = {&c.Dr0, &c.Dr1, &c.Dr2, &c.Dr3};
    if (on) for (size_t i = 0; i < g_watch.size(); ++i) *d[i] = g_watch[i].at;
    c.Dr7 = on ? Dr7() : 0; SetThreadContext(t, &c);
}
static BOOL WINAPI OnClose(DWORD) { g_stop = 1; Sleep(5000); return TRUE; }
static bool g_armed = true, g_first = true;
static bool Step(DWORD wait) {   // one debug event; the whole game stands still while it is handled
    DEBUG_EVENT e; if (!WaitForDebugEvent(&e, wait)) return false;
    DWORD go = DBG_CONTINUE;
    switch (e.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT: g_threads[e.dwThreadId] = e.u.CreateProcessInfo.hThread; if (e.u.CreateProcessInfo.hFile) CloseHandle(e.u.CreateProcessInfo.hFile); if (g_armed) Set(g_threads[e.dwThreadId], true); break;
        case CREATE_THREAD_DEBUG_EVENT: g_threads[e.dwThreadId] = e.u.CreateThread.hThread; if (g_armed) Set(e.u.CreateThread.hThread, true); break;
        case EXIT_THREAD_DEBUG_EVENT: g_threads.erase(e.dwThreadId); break;
        case EXIT_PROCESS_DEBUG_EVENT: g_threads.clear(); g_stop = 2; break;
        case LOAD_DLL_DEBUG_EVENT: if (e.u.LoadDll.hFile) CloseHandle(e.u.LoadDll.hFile); break;
        case EXCEPTION_DEBUG_EVENT: {
            auto code = e.u.Exception.ExceptionRecord.ExceptionCode; auto t = g_threads.find(e.dwThreadId);
            alignas(16) CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_DEBUG_REGISTERS;
            if (code == EXCEPTION_BREAKPOINT && g_first) g_first = false;   // Windows reports the attach itself this way
            else if (code == EXCEPTION_SINGLE_STEP && t != g_threads.end() && GetThreadContext(t->second, &c) && ((c.Dr6 & 0xF) || !g_armed)) {   // while detaching, Set has already cleared Dr6 of a stop that was still waiting: it is ours all the same
                if (g_armed) OnHit({c.Rip, {c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi, c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15}}, c.Dr6);
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS; c.Dr6 = 0; if (!g_armed) c.Dr7 = 0;
                SetThreadContext(t->second, &c);
            } else go = DBG_EXCEPTION_NOT_HANDLED;   // the game's own exceptions
        }
    }
    ContinueDebugEvent(e.dwProcessId, e.dwThreadId, go); return true;
}
static const char* Attach(uint32_t pid) {
    SetConsoleCtrlHandler(OnClose, TRUE);
    if (!(g_process = OpenProcess(PROCESS_VM_READ, FALSE, pid)) || !DebugActiveProcess(pid)) return "no access to the process, or it already has a debugger";
    DebugSetProcessKillOnExit(FALSE);
    while (g_first && Step(2000)) {}
    return nullptr;
}
static size_t Threads() { return g_threads.size(); }
static bool Wait() { return Step(50); }
static void Detach(uint32_t pid) {
    g_armed = false;
    for (auto& [id, t] : g_threads) if (SuspendThread(t) != DWORD(-1)) { Set(t, false); ResumeThread(t); }
    while (Step(250)) {}   // stops that were already reported
    if (g_stop != 2) DebugActiveProcessStop(pid);
}
#else
#include <cerrno>
#include <cstddef>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
static std::set<pid_t> g_threads; static int g_mem = -1;
static bool ReadGame(uint64_t at, void* to, size_t n) { return pread(g_mem, to, n, static_cast<off_t>(at)) == static_cast<ssize_t>(n); }
static void Reg(pid_t t, int n, uint64_t v) { ptrace(PTRACE_POKEUSER, t, offsetof(user, u_debugreg) + 8 * static_cast<size_t>(n), v); }
static void Set(pid_t t, bool on) { Reg(t, 7, 0); for (size_t i = 0; i < g_watch.size(); ++i) Reg(t, int(i), on ? g_watch[i].at : 0); if (on) Reg(t, 7, Dr7()); }
// Handles one stop. Returns the signal that belongs to the game.
static int OnStop(pid_t t, int st, bool count) {
    const int sig = WSTOPSIG(st); siginfo_t si{};
    if (st >> 16) return 0;   // new thread, or stopped by us
    if (sig == SIGTRAP && !ptrace(PTRACE_GETSIGINFO, t, 0, &si) && si.si_code == 4 /* TRAP_HWBKPT */) {
        user_regs_struct r{}; uint64_t dr6 = static_cast<uint64_t>(ptrace(PTRACE_PEEKUSER, t, offsetof(user, u_debugreg) + 48, 0)); ptrace(PTRACE_GETREGS, t, 0, &r); Reg(t, 6, 0);
        if (count) OnHit({r.rip, {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15}}, dr6);
        return 0;
    }
    return sig;
}
static const char* Attach(uint32_t pid) {
    for (int s : {SIGINT, SIGTERM, SIGHUP}) std::signal(s, [](int) { g_stop = 1; });
    const std::string dir = "/proc/" + std::to_string(pid); g_mem = open((dir + "/mem").c_str(), O_RDONLY);
    for (bool more = true; more;) {   // until no unknown thread is left
        more = false; DIR* d = opendir((dir + "/task").c_str()); if (!d) return "no such process";
        while (dirent* e = readdir(d)) if (pid_t t = std::atoi(e->d_name); t && !g_threads.count(t)) {
            if (!ptrace(PTRACE_SEIZE, t, 0, PTRACE_O_TRACECLONE)) { g_threads.insert(t); ptrace(PTRACE_INTERRUPT, t, 0, 0); more = true; }
            else if (errno == EPERM && g_threads.empty()) { closedir(d); return "no access to the process, or it already has a debugger"; }
        }
        closedir(d);
    }
    return g_threads.empty() || g_mem < 0 ? "no access to the process" : nullptr;
}
static size_t Threads() { return g_threads.size(); }
static bool Wait() {
    int st = 0; pid_t t = waitpid(-1, &st, __WALL | WNOHANG);
    if (t < 0) { g_stop = 2; return false; }
    if (!t) { usleep(300); return false; }
    if (!WIFSTOPPED(st)) { g_threads.erase(t); if (g_threads.empty()) g_stop = 2; return true; }
    g_threads.insert(t);
    if (st >> 16 == PTRACE_EVENT_STOP) { if (WSTOPSIG(st) != SIGTRAP) { ptrace(PTRACE_LISTEN, t, 0, 0); return true; } Set(t, true); }
    int sig = OnStop(t, st, true); ptrace(PTRACE_CONT, t, 0, sig); return true;
}
// A watchpoint signal that waits behind another stop. Without a debugger it would end the game.
static bool Pending(pid_t t) {
    __ptrace_peeksiginfo_args a{0, 0, 32}; siginfo_t s[32]; long n = ptrace(PTRACE_PEEKSIGINFO, t, &a, s);
    return std::any_of(s, s + std::max(n, 0l), [](auto& x) { return x.si_signo == SIGTRAP && x.si_code == 4; });
}
static void Detach(uint32_t) {
    for (pid_t t : g_threads) ptrace(PTRACE_INTERRUPT, t, 0, 0);
    while (!g_threads.empty()) {   // each thread stops once more: by the request, or because it hit something just before
        int st = 0; pid_t t = waitpid(-1, &st, __WALL); if (t < 0) { if (errno == EINTR) continue; break; }
        if (!WIFSTOPPED(st)) { g_threads.erase(t); continue; }
        if (st >> 16 == PTRACE_EVENT_CLONE) { unsigned long child = 0; if (!ptrace(PTRACE_GETEVENTMSG, t, 0, &child)) g_threads.insert(static_cast<pid_t>(child)); }
        Set(t, false); int sig = OnStop(t, st, false);
        if (st >> 16 && Pending(t)) { g_threads.insert(t); ptrace(PTRACE_CONT, t, 0, 0); continue; }   // comes back with that signal
        ptrace(PTRACE_DETACH, t, 0, sig); g_threads.erase(t);
    }
}
#endif

int main(int argc, char** argv) {
    auto fail = [](const char* why) { printf("error\t%s\n", why); return 1; };
    if (argc < 6 || argc > 9) return fail("usage: trace PID BASE EXE SECONDS ADDR,SIZE (1 to 4 times)");
    const uint32_t pid = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10)); g_base = std::strtoull(argv[2], nullptr, 16); const int seconds = std::atoi(argv[4]);
    for (int i = 5; i < argc; ++i) {
        char* e = nullptr; Watch w{std::strtoull(argv[i], &e, 16), 0}; if (*e == ',') w.size = static_cast<uint32_t>(std::strtoul(e + 1, nullptr, 16));
        if ((w.size != 1 && w.size != 2 && w.size != 4 && w.size != 8) || w.at % w.size || w.at < 0x10000 || w.at >> 47) return fail("bad address or size");
        g_watch.push_back(w);
    }
    if (!pid || !g_base || seconds < 1 || seconds > 120) return fail("bad PID, BASE or SECONDS (1 to 120)");
    if (!g_code.Load(argv[3])) return fail("cannot read the exe");
    if (const char* why = Attach(pid)) { if (Threads()) Detach(pid); return fail(why); }
    printf("ok\t%zu\n", Threads()); fflush(stdout);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!g_stop && g_hits < kMaxHits && std::chrono::steady_clock::now() < end) Wait();
    Detach(pid);
    for (auto& [k, f] : g_found) printf("hit\t%zu\t%llu\t0x%x\t%lld\t%s\t%s\t%s\n", std::get<0>(k), static_cast<unsigned long long>(f.first), std::get<1>(k), static_cast<long long>(f.second.disp), f.second.sure ? "sure" : "likely", f.second.write ? "write" : "read", f.second.text.c_str());
    printf("done\t%llu\t%llu\t%llu\t%s\n", static_cast<unsigned long long>(g_hits), static_cast<unsigned long long>(g_unknown), static_cast<unsigned long long>(g_outside), g_stop == 2 ? "the game ended" : g_stop ? "stopped" : g_hits >= kMaxHits ? "enough hits" : "time is up");
    return 0;
}
