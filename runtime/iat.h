#pragma once
#include <windows.h>

// Replace an imported function in `mod`'s import table. Returns false if the import isn't found.
// `orig` receives the previous pointer.
bool HookIat(HMODULE mod, const char* dll, const char* func, void* hook, void** orig);
