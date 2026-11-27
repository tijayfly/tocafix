#include "log.h"
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include "../common/shared.h"

namespace tflog {
namespace {
HANDLE g_file = INVALID_HANDLE_VALUE;
CRITICAL_SECTION g_cs;
bool g_init = false;
DWORD g_t0 = 0;
}

void Open() {
    InitializeCriticalSection(&g_cs);
    g_init = true;
    g_t0 = GetTickCount();
    g_file = CreateFileW(tf::LogPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
}

void Close() {
    if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
}

void Write(const char* fmt, ...) {
    if (!g_init || g_file == INVALID_HANDLE_VALUE) return;
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "[%8.3f] ", (GetTickCount() - g_t0) / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += (m < int(sizeof(buf)) - n - 2) ? m : int(sizeof(buf)) - n - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    EnterCriticalSection(&g_cs);
    DWORD w;
    WriteFile(g_file, buf, n, &w, nullptr);
    LeaveCriticalSection(&g_cs);
}
} // namespace tflog
