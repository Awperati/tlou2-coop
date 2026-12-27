// Finds free address space for the slots within 2 GB of the game exe. Pass the result as the wanted
// address to MapViewOfFileEx (a pool that survives a hot reload) or VirtualAlloc. Null: none found.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>

namespace hook {
inline void* FindNear(uintptr_t imageBase, size_t imageSize, size_t bytes) {
    constexpr uintptr_t kStep = 0x10000;   // allocation granularity
    const uintptr_t end = imageBase + 0x7FF00000;   // reachable from the first byte of the exe
    MEMORY_BASIC_INFORMATION m{};
    for (uintptr_t a = (imageBase + imageSize + kStep - 1) & ~(kStep - 1); a + bytes < end;) {
        if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) != sizeof(m)) return nullptr;
        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
        if (m.State == MEM_FREE && a + bytes <= regionEnd) return reinterpret_cast<void*>(a);
        a = (regionEnd + kStep - 1) & ~(kStep - 1);
    }
    return nullptr;
}
}  // namespace hook
