#include "patch.h"
#include <cstring>

bool PatchBytes(uintptr_t addr, const void* bytes, size_t n) {
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    VirtualProtect(reinterpret_cast<void*>(addr), n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), n);
    return true;
}

bool PatchJump(uintptr_t addr, const void* target) {
    uint8_t jmp[5] = {0xE9};
    int32_t rel = int32_t(reinterpret_cast<uintptr_t>(target) - (addr + 5));
    memcpy(jmp + 1, &rel, 4);
    return PatchBytes(addr, jmp, 5);
}
