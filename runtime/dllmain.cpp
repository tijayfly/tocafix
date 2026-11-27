// tocafix runtime, milestone 1: identify the game build and log the key API calls.
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <cstdio>
#include <string>
#include <mmsystem.h>
#include <unknwn.h>
#ifdef _MSC_VER
#include <intrin.h>
#define RET_ADDR() _ReturnAddress()
#else
#define RET_ADDR() __builtin_return_address(0)
#endif
#include "../common/shared.h"
#include "iat.h"
#include "patch.h"
#include "comtrace.h"
#include "emu/emu.h"
#include "input.h"
#include "widescreen.h"
#include "extras.h"
#include "music.h"
#include "engine.h"
#include "rumble.h"
#include "video.h"

extern "C" volatile DWORD tfHeartbeat;
#include "log.h"

namespace {

constexpr DWORD kTimestamp = 0x347c3ca4;   // TOURCARS.EXE v1.0, 1997-11-26 15:13:40 UTC
constexpr DWORD kSizeOfImage = 0x238000;

using DirectDrawCreate_t = HRESULT(WINAPI*)(GUID*, void**, IUnknown*);
using DirectInputCreateA_t = HRESULT(WINAPI*)(HINSTANCE, DWORD, void**, IUnknown*);
using GetDriveTypeA_t = UINT(WINAPI*)(LPCSTR);
using mciSendCommandA_t = MCIERROR(WINAPI*)(MCIDEVICEID, UINT, DWORD_PTR, DWORD_PTR);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using OpenFile_t = HFILE(WINAPI*)(LPCSTR, LPOFSTRUCT, UINT);

DirectDrawCreate_t   o_DirectDrawCreate;
bool g_comtrace = false;  // [debug] comtrace=1 in tocafix.ini: wrap DirectDraw in logging proxies
DirectInputCreateA_t o_DirectInputCreateA;
GetDriveTypeA_t      o_GetDriveTypeA;
mciSendCommandA_t    o_mciSendCommandA;
CreateFileA_t        o_CreateFileA;
OpenFile_t           o_OpenFile;

bool g_emu = true;  // [render] backend=d3d11 (default) / ddraw

HRESULT WINAPI h_DirectDrawCreate(GUID* guid, void** out, IUnknown* outer) {
    if (g_emu) return EmuDirectDrawCreate(guid, reinterpret_cast<IDirectDraw**>(out));
    HRESULT hr = o_DirectDrawCreate(guid, out, outer);
    TFLOG("DirectDrawCreate(guid=%p) -> 0x%08lx dd=%p", (void*)guid, (unsigned long)hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out && g_comtrace) *out = ComTraceWrapDD(*out);
    return hr;
}

HRESULT WINAPI h_DirectInputCreateA(HINSTANCE inst, DWORD ver, void** out, IUnknown* outer) {
    HRESULT hr = o_DirectInputCreateA(inst, ver, out, outer);
    TFLOG("DirectInputCreateA(ver=0x%lx) -> 0x%08lx", (unsigned long)ver, (unsigned long)hr);
    return hr;
}

// The game's only GetDriveTypeA call (0x468171) checks that its CD path is a CD-ROM drive. If not, it locks
// single-player and only offers "Linkup" (network play for a second PC). Our virtual CD folder lives on a
// fixed disk, so report the CD path's drive as DRIVE_CDROM.
// It builds the root from the path's first character ("%c:\\"); with the launcher's relative CD path
// ("..\\disc") that is ".:\\", which g_cdDrive ('.') matches too.
char g_cdDrive = 0;

UINT WINAPI h_GetDriveTypeA(LPCSTR root) {
    UINT r = o_GetDriveTypeA(root);
    if (root && g_cdDrive && toupper((unsigned char)root[0]) == g_cdDrive && root[1] == ':') {
        TFLOG("GetDriveTypeA(\"%s\") -> %u, reporting DRIVE_CDROM (virtual CD)", root, r);
        return DRIVE_CDROM;
    }
    TFLOG("GetDriveTypeA(\"%s\") -> %u", root ? root : "(null)", r);
    return r;
}

MCIERROR WINAPI h_mciSendCommandA(MCIDEVICEID id, UINT msg, DWORD_PTR flags, DWORD_PTR param) {
    MCIERROR r = 0;
    if (VideoMci(id, msg, flags, param, r)) return r;
    r = o_mciSendCommandA(id, msg, flags, param);
    if (msg == MCI_OPEN && param && (flags & MCI_OPEN_TYPE) && !(flags & MCI_OPEN_TYPE_ID)) {
        auto* p = reinterpret_cast<MCI_OPEN_PARMSA*>(param);
        TFLOG("mciSendCommandA(OPEN type=\"%s\" flags=0x%lx) -> %lu", p->lpstrDeviceType ? p->lpstrDeviceType : "",
              (unsigned long)flags, (unsigned long)r);
    } else {
        TFLOG("mciSendCommandA(dev=%u msg=0x%x flags=0x%lx) -> %lu", id, msg, (unsigned long)flags, (unsigned long)r);
    }
    return r;
}

HANDLE WINAPI h_CreateFileA(LPCSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD fl, HANDLE tmpl) {
    HANDLE h = o_CreateFileA(name, acc, share, sa, disp, fl, tmpl);
    TFLOG("CreateFileA(\"%s\", %s) -> %s", name ? name : "", (acc & GENERIC_WRITE) ? "w" : "r",
          h == INVALID_HANDLE_VALUE ? "FAILED" : "ok");
    return h;
}

HFILE WINAPI h_OpenFile(LPCSTR name, LPOFSTRUCT of, UINT style) {
    HFILE h = o_OpenFile(name, of, style);
    TFLOG("OpenFile(\"%s\", 0x%x) -> %s", name ? name : "", style, h == HFILE_ERROR ? "FAILED" : "ok");
    return h;
}

using ExitProcess_t = void(WINAPI*)(UINT);
using MessageBoxA_t = int(WINAPI*)(HWND, LPCSTR, LPCSTR, UINT);
using CreateWindowExA_t = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using FindWindowA_t = HWND(WINAPI*)(LPCSTR, LPCSTR);
ExitProcess_t o_ExitProcess;
MessageBoxA_t o_MessageBoxA;
CreateWindowExA_t o_CreateWindowExA;
FindWindowA_t o_FindWindowA;

void WINAPI h_ExitProcess(UINT code) {
    TFLOG("ExitProcess(0x%08x) called from %p", code, RET_ADDR());
    ComTraceSummary();
    o_ExitProcess(code);
}

int WINAPI h_MessageBoxA(HWND w, LPCSTR text, LPCSTR cap, UINT type) {
    TFLOG("MessageBoxA(\"%s\", \"%s\")", cap ? cap : "", text ? text : "");
    return o_MessageBoxA(w, text, cap, type);
}

HANDLE g_mainThread = nullptr;  // the game thread (first to create a window)

HWND WINAPI h_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h, HWND parent,
                              HMENU menu, HINSTANCE inst, LPVOID param) {
    HWND r = o_CreateWindowExA(ex, cls, name, style, x, y, w, h, parent, menu, inst, param);
    if (!g_mainThread)
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_mainThread, 0, FALSE, DUPLICATE_SAME_ACCESS);
    TFLOG("CreateWindowExA(\"%s\", %dx%d, style=0x%lx) -> %p (err %lu)", name ? name : "", w, h, (unsigned long)style,
          (void*)r, r ? 0ul : (unsigned long)GetLastError());
    return r;
}

HWND WINAPI h_FindWindowA(LPCSTR cls, LPCSTR name) {
    HWND r = o_FindWindowA(cls, name);
    TFLOG("FindWindowA(\"%s\") -> %p", name ? name : "", (void*)r);
    return r;
}

LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* ep) {
    TFLOG("UNHANDLED exception 0x%08lx at %p", (unsigned long)ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK OnException(EXCEPTION_POINTERS* ep) {
    auto* er = ep->ExceptionRecord;
    // Ignore debugger/C++/thread-naming noise; log real faults.
    DWORD c = er->ExceptionCode;
    if (c == 0x406D1388 || c == 0xE06D7363 || c == DBG_PRINTEXCEPTION_C || c == 0x4001000A) return EXCEPTION_CONTINUE_SEARCH;
    auto* ctx = ep->ContextRecord;
    TFLOG("EXCEPTION 0x%08lx at %p  eax=%08lx ebx=%08lx ecx=%08lx edx=%08lx esi=%08lx edi=%08lx ebp=%08lx esp=%08lx",
          (unsigned long)c, er->ExceptionAddress, ctx->Eax, ctx->Ebx, ctx->Ecx, ctx->Edx, ctx->Esi, ctx->Edi, ctx->Ebp, ctx->Esp);
    if (c == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        TFLOG("  access violation: %s address %p", er->ExceptionInformation[0] ? "write" : "read", (void*)er->ExceptionInformation[1]);
    auto* sp = reinterpret_cast<DWORD*>(ctx->Esp);
    if (!IsBadReadPtr(sp, 16 * 4))
        TFLOG("  stack: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx", sp[0], sp[1], sp[2], sp[3], sp[4], sp[5], sp[6], sp[7]);
    // Game code is MSVC with frame pointers: walk the ebp chain for a call stack.
    auto* fp = reinterpret_cast<DWORD*>(ctx->Ebp);
    for (int i = 0; i < 10 && fp && !IsBadReadPtr(fp, 8); ++i) {
        TFLOG("  frame %d: return to %08lx", i, fp[1]);
        fp = reinterpret_cast<DWORD*>(fp[0]);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- code patches ----
// 0x49f3ba / 0x49f3e1 read/write the VGA DAC palette with port I/O (0x3c7-0x3c9). Allowed on Win9x,
// a privileged-instruction fault on NT. Read -> zeroes, write -> no-op.
void __stdcall VgaPaletteRead(uint8_t* out) { memset(out, 0, 0x300); }
void __stdcall VgaPaletteWrite(const uint8_t*) {}
void __stdcall VgaSetColor(uint32_t, uint32_t, uint32_t, uint32_t) {}  // 0x49f36d(index, r, g, b)
void VgaClearPalette() {}                                              // 0x49f395, no args, plain ret
void VgaWaitVblank() {}                                                // 0x4827a0, polls port 0x3da

void ApplyPatches() {
    struct P { uintptr_t addr; const void* fn; const char* what; } ps[] = {
        {0x49f3ba, (const void*)&VgaPaletteRead, "VGA palette read (port I/O)"},
        {0x49f3e1, (const void*)&VgaPaletteWrite, "VGA palette write (port I/O)"},
        {0x49f36d, (const void*)&VgaSetColor, "VGA set colour (port I/O)"},
        {0x49f395, (const void*)&VgaClearPalette, "VGA clear palette (port I/O)"},
        {0x4827a0, (const void*)&VgaWaitVblank, "VGA vblank wait (port I/O)"},
    };
    for (auto& p : ps) TFLOG("patch %08lx %s: %s", (unsigned long)p.addr, p.what, PatchJump(p.addr, p.fn) ? "ok" : "FAILED");
    // 0x49ce47: if IDirectDraw::WaitForVerticalBlank returns E_NOTIMPL it falls back to polling port 0x3da at
    // 0x49cea3. Jump straight past that block to 0x49cede instead.
    uint8_t skip[5] = {0xE9};
    int32_t rel = int32_t(0x49cede - (0x49cea3 + 5));
    memcpy(skip + 1, &rel, 4);
    TFLOG("patch 0049cea3 vblank port-poll fallback: %s", PatchBytes(0x49cea3, skip, 5) ? "ok" : "FAILED");
}

template <typename T>
void Hook(HMODULE exe, const char* dll, const char* fn, T hook, T& orig) {
    bool ok = HookIat(exe, dll, fn, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(&orig));
    TFLOG("hook %s!%s: %s", dll, fn, ok ? "ok" : "NOT FOUND");
}

bool IsSupportedBuild(HMODULE exe) {
    auto base = reinterpret_cast<BYTE*>(exe);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    TFLOG("exe timestamp=0x%08lx sizeOfImage=0x%lx", (unsigned long)nt->FileHeader.TimeDateStamp,
          (unsigned long)nt->OptionalHeader.SizeOfImage);
    return nt->FileHeader.TimeDateStamp == kTimestamp && nt->OptionalHeader.SizeOfImage == kSizeOfImage;
}


// Hang watchdog: the game thread calls Present at least 30 times a second once it has a window. If it stops for
// 5 s while the game is in front, log where it is (EIP and the ebp return-address chain) so a freeze can be found.
std::string ModuleOf(DWORD addr) {
    HMODULE m = nullptr;
    char name[MAX_PATH] = {};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(uintptr_t(addr)), &m) || !GetModuleFileNameA(m, name, MAX_PATH))
        return "";
    const char* b = strrchr(name, '\\');
    char out[MAX_PATH + 16];
    snprintf(out, sizeof out, "(%s+0x%lx)", b ? b + 1 : name, (unsigned long)(addr - DWORD(uintptr_t(m))));
    return out;
}

DWORD WINAPI Watchdog(void*) {
    DWORD reported = 0;
    for (;;) {
        Sleep(1000);
        DWORD beat = tfHeartbeat;
        if (!beat || !g_mainThread) continue;
        DWORD now = GetTickCount();
        if (now - beat < 5000 || beat == reported) continue;
        reported = beat;
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (SuspendThread(g_mainThread) == DWORD(-1)) continue;
        if (GetThreadContext(g_mainThread, &c)) {
            TFLOG("WATCHDOG: game thread stuck for %lu ms at eip=%08lx %s esp=%08lx ebp=%08lx", now - beat, c.Eip,
                  ModuleOf(c.Eip).c_str(), c.Esp, c.Ebp);
            DWORD bp = c.Ebp;
            for (int i = 0; i < 16 && bp; ++i) {
                DWORD frame[2];
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(bp), frame, 8, &got) || got != 8) break;
                TFLOG("  frame %d: return to %08lx %s", i, frame[1], ModuleOf(frame[1]).c_str());
                if (frame[0] <= bp) break;
                bp = frame[0];
            }
            DWORD st[16];
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Esp), st, sizeof st, &got))
                TFLOG("  stack: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx", st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7]);
            // Game code often runs without frame pointers: list likely return addresses into the game from the stack.
            static DWORD big[2048];
            got = 0;
            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Esp), big, sizeof big, &got);
            char line[512];
            int len = 0, found = 0;
            for (size_t i = 0; i < got / 4 && found < 24; ++i) {
                DWORD v = big[i];
                if (v < 0x401005 || v >= 0x4ad000) continue;
                const uint8_t* q = reinterpret_cast<const uint8_t*>(v);
                bool call = q[-5] == 0xE8 || (q[-6] == 0xFF && (q[-5] & 0x38) == 0x10) || (q[-2] == 0xFF && (q[-1] & 0x38) == 0x10) ||
                            (q[-3] == 0xFF && (q[-2] & 0x38) == 0x10);
                if (!call) continue;
                len += snprintf(line + len, sizeof line - len, " %08lx@+%x", v, unsigned(i * 4));
                ++found;
                if (found % 8 == 0) { TFLOG("  game returns:%s", line); len = 0; }
            }
            if (len) TFLOG("  game returns:%s", line);
        }
        ResumeThread(g_mainThread);
        // A few more samples: a loop shows different addresses, a blocked call the same one.
        for (int k = 0; k < 3; ++k) {
            Sleep(150);
            CONTEXT c2 = {};
            c2.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(g_mainThread) == DWORD(-1)) break;
            if (GetThreadContext(g_mainThread, &c2)) TFLOG("  sample: eip=%08lx %s esp=%08lx", c2.Eip, ModuleOf(c2.Eip).c_str(), c2.Esp);
            ResumeThread(g_mainThread);
        }
    }
}

void Init() {
    tflog::Open();
    TFLOG("tocafix runtime loaded (milestone 1)");
    TFLOG("command line: %s", GetCommandLineA());
    {
        const char* c = GetCommandLineA();
        int quotes = 0;
        for (; *c; ++c) if (*c == '"' && ++quotes == 5) { g_cdDrive = (char)toupper((unsigned char)c[1]); break; }
        TFLOG("virtual CD drive letter: %c", g_cdDrive ? g_cdDrive : '?');
    }
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!IsSupportedBuild(exe)) {
        TFLOG("unsupported TOURCARS.EXE build - leaving the game untouched");
        return;
    }
    {
        wchar_t backend[32];
        GetPrivateProfileStringW(L"render", L"backend", L"d3d11", backend, 32, tf::IniPath().c_str());
        g_emu = _wcsicmp(backend, L"ddraw") != 0;
        TFLOG("render backend: %s", g_emu ? "d3d11 (tocafix)" : "ddraw (Windows)");
        if (g_emu) {
            // The game sizes its window from GetSystemMetrics; make that the real desktop size.
            SetProcessDPIAware();
            EmuLoadConfig();
        }
    }
    g_comtrace = GetPrivateProfileIntW(L"debug", L"comtrace", 0, tf::IniPath().c_str()) != 0;
    TFLOG("comtrace: %s", g_comtrace ? "ON" : "off");
    Hook(exe, "DDRAW.dll", "DirectDrawCreate", h_DirectDrawCreate, o_DirectDrawCreate);
    Hook(exe, "DINPUT.dll", "DirectInputCreateA", h_DirectInputCreateA, o_DirectInputCreateA);
    Hook(exe, "KERNEL32.dll", "GetDriveTypeA", h_GetDriveTypeA, o_GetDriveTypeA);
    Hook(exe, "KERNEL32.dll", "CreateFileA", h_CreateFileA, o_CreateFileA);
    Hook(exe, "KERNEL32.dll", "OpenFile", h_OpenFile, o_OpenFile);
    Hook(exe, "WINMM.dll", "mciSendCommandA", h_mciSendCommandA, o_mciSendCommandA);
    Hook(exe, "KERNEL32.dll", "ExitProcess", h_ExitProcess, o_ExitProcess);
    Hook(exe, "USER32.dll", "MessageBoxA", h_MessageBoxA, o_MessageBoxA);
    Hook(exe, "USER32.dll", "CreateWindowExA", h_CreateWindowExA, o_CreateWindowExA);
    Hook(exe, "USER32.dll", "FindWindowA", h_FindWindowA, o_FindWindowA);
    AddVectoredExceptionHandler(1, OnException);
    SetUnhandledExceptionFilter(OnUnhandled);
    ApplyPatches();
    CloseHandle(CreateThread(nullptr, 0, Watchdog, nullptr, 0, nullptr));
    InputInstall(exe);
    if (g_emu) WidescreenInstall();
    ExtrasInstall();
    MusicInstall(exe);
    EngineInstall();
    RumbleInstall(exe);
}

} // namespace

// ---------------------------------------------------------------- loading as ddraw.dll
// The launcher installs this DLL into the game folder as ddraw.dll, so Windows loads it with the game's own
// imports (no code is injected into the game). The game's DirectDraw imports land on these exports, which pass
// through to the system ddraw.dll; Init() then redirects them like every other hook. Init() can't run inside
// DllMain at import time (the loader lock is held and the game's other imports may not be bound yet), so the
// game's entry point is patched to run it first.
namespace {
HMODULE g_sysDdraw = nullptr;
FARPROC SysDdraw(const char* name) {
    if (!g_sysDdraw) {
        wchar_t path[MAX_PATH];
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n && n < MAX_PATH - 12) {
            wcscat(path, L"\\ddraw.dll");
            g_sysDdraw = LoadLibraryW(path);
        }
    }
    return g_sysDdraw ? GetProcAddress(g_sysDdraw, name) : nullptr;
}

uint8_t g_entryOrig[5];
}  // namespace
extern "C" uintptr_t g_tfEntry = 0;
extern "C" void __cdecl TfEntryHook() {
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(g_tfEntry), 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy(reinterpret_cast<void*>(g_tfEntry), g_entryOrig, 5);
    VirtualProtect(reinterpret_cast<void*>(g_tfEntry), 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(g_tfEntry), 5);
    Init();
}
extern "C" void TfEntryStub();
#ifdef _MSC_VER
extern "C" __declspec(naked) void TfEntryStub() {
    __asm {
        call TfEntryHook
        jmp dword ptr [g_tfEntry]
    }
}
#else
asm(".globl _TfEntryStub\n"
    "_TfEntryStub:\n"
    "    call _TfEntryHook\n"
    "    jmp *_g_tfEntry\n");
#endif
namespace {
bool HookEntryPoint() {
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    g_tfEntry = uintptr_t(base) + nt->OptionalHeader.AddressOfEntryPoint;
    memcpy(g_entryOrig, reinterpret_cast<void*>(g_tfEntry), 5);
    uint8_t jmp[5] = {0xE9};
    int32_t rel = int32_t(uintptr_t(&TfEntryStub) - (g_tfEntry + 5));
    memcpy(jmp + 1, &rel, 4);
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(g_tfEntry), 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(reinterpret_cast<void*>(g_tfEntry), jmp, 5);
    VirtualProtect(reinterpret_cast<void*>(g_tfEntry), 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(g_tfEntry), 5);
    return true;
}
}  // namespace

extern "C" HRESULT WINAPI TfDirectDrawCreate(GUID* guid, void** out, IUnknown* outer) {
    auto f = reinterpret_cast<HRESULT(WINAPI*)(GUID*, void**, IUnknown*)>(SysDdraw("DirectDrawCreate"));
    return f ? f(guid, out, outer) : E_FAIL;
}
extern "C" HRESULT WINAPI TfDirectDrawEnumerateA(void* cb, void* ctx) {
    auto f = reinterpret_cast<HRESULT(WINAPI*)(void*, void*)>(SysDdraw("DirectDrawEnumerateA"));
    return f ? f(cb, ctx) : E_FAIL;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // Loaded by the game's import table (as ddraw.dll): run Init when the game starts. Loaded any other
        // way (LoadLibrary into a suspended game): run it now.
        HMODULE exe = GetModuleHandleW(nullptr);
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
        wchar_t me[MAX_PATH] = {};
        GetModuleFileNameW(inst, me, MAX_PATH);
        const wchar_t* name = wcsrchr(me, L'\\');
        name = name ? name + 1 : me;
        (void)nt;
        if (_wcsicmp(name, L"ddraw.dll") == 0 && HookEntryPoint()) return TRUE;
        Init();
    } else if (reason == DLL_PROCESS_DETACH) {
        TFLOG("process exiting");
        tflog::Close();
    }
    return TRUE;
}
