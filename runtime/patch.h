#pragma once
#include <windows.h>
#include <cstdint>

// Overwrite code at `addr` with a 5-byte `jmp target`. The patched function must be at least 5 bytes long.
bool PatchJump(uintptr_t addr, const void* target);

// Overwrite `n` bytes at `addr`.
bool PatchBytes(uintptr_t addr, const void* bytes, size_t n);
