// The mod relies on __try catching a bad memory access made directly inside it. clang only does that with /EHa.
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#define GUARDED(name, ret, body) __declspec(noinline) ret name(uintptr_t p) { __try { body } __except (EXCEPTION_EXECUTE_HANDLER) { return ret(-7); } }
GUARDED(ReadAt, int, return *reinterpret_cast<int*>(p);)
GUARDED(WriteAt, int, *reinterpret_cast<int*>(p) = 5; return 1;)
GUARDED(CopyFrom, int, char b[64]; std::memcpy(b, reinterpret_cast<void*>(p), sizeof b); return b[3];)
GUARDED(Sum, int, int s = 0; for (int i = 0; i < 4; ++i) s += reinterpret_cast<int*>(p)[i]; return s;)
GUARDED(CallAt, int, return reinterpret_cast<int (*)()>(*reinterpret_cast<uintptr_t*>(p))();)
__declspec(noinline) int Changed(uintptr_t p) { int k = 1; __try { k = 2; k += *reinterpret_cast<int*>(p); } __except (EXCEPTION_EXECUTE_HANDLER) { return k; } return -1; }
__declspec(noinline) int Objects(int n) {   // ordinary C++ exceptions still work, and clean up
    std::string a(n, 'x');
    try { std::string b = a + "y"; if (n > 2) throw std::runtime_error(b); return static_cast<int>(b.size()); }
    catch (const std::exception& e) { return -static_cast<int>(std::strlen(e.what())); }
}
int main(int argc, char**) {
    const uintptr_t bad = 0x1230 + argc - 1;
    int good[16] = {1, 2, 3, 4}, failed = 0;
    auto check = [&](const char* what, bool ok) { std::printf("%s %s\n", ok ? "ok    " : "FAILED", what); failed += !ok; };
    auto caught = [&](int (*f)(uintptr_t)) { __try { return f(bad) == -7; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } };
    auto kept = [&] { __try { return Changed(bad) == 2; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } };
    check("read", caught(ReadAt)); check("write", caught(WriteAt)); check("copy", caught(CopyFrom)); check("loop", caught(Sum)); check("call through a bad pointer", caught(CallAt));
    check("a value changed before the fault is kept", kept());
    check("good memory", ReadAt(reinterpret_cast<uintptr_t>(good)) == 1 && Sum(reinterpret_cast<uintptr_t>(good)) == 10);
    check("C++ exceptions", Objects(1) == 2 && Objects(5) == -6);
    return failed != 0;
}
