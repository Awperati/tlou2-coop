// Test program for trace on Windows: 8 threads read one value all the time. busy SECONDS prints PID, BASE and the address of the value.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
struct T { int a[12]; volatile int v; };
static T t; static T* volatile p = &t; static volatile bool stop;
__declspec(noinline) static int First(int a) { return a * p->a[1] + 7; }   // so that Use is not the first function
__declspec(noinline) static int Use(T* q) { return q->v + 1; }
static DWORD WINAPI Work(void*) { int s = 0; while (!stop) { s += Use(p) + First(s); if (!(s & 63)) SwitchToThread(); } return static_cast<DWORD>(s | 1); }
int main(int argc, char** argv) {
    HANDLE h[8]; for (auto& x : h) x = CreateThread(nullptr, 0, Work, nullptr, 0, nullptr);
    printf("%lu %llx %llx\n", GetCurrentProcessId(), reinterpret_cast<unsigned long long>(GetModuleHandleW(nullptr)), reinterpret_cast<unsigned long long>(&t.v)); fflush(stdout);
    Sleep(1000 * (argc > 1 ? atoi(argv[1]) : 10)); stop = true; WaitForMultipleObjects(8, h, TRUE, 5000); puts("alive at the end");
}
