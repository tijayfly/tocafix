// Shared between launcher and runtime.
#pragma once
#include <windows.h>
#include <string>

namespace tf {

// SHA-256 of the supported TOURCARS.EXE (PC v1.0, PE timestamp 1997-11-26).
constexpr const char* kTourcarsSha256 =
    "785014f131fe23e6b880a70be6a9b0f955a84c314a56bfa1591e95968fd722bd";

// %LOCALAPPDATA%\tocafix
inline std::wstring RootDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring base = (n && n < MAX_PATH) ? std::wstring(buf) : std::wstring(L"C:");
    return base + L"\\tocafix";
}
inline std::wstring GameDir()  { return RootDir() + L"\\game"; }  // "hard drive" install
inline std::wstring DiscDir()  { return RootDir() + L"\\disc"; }  // virtual CD
inline std::wstring MusicDir() { return RootDir() + L"\\music"; } // ripped CD audio
inline std::wstring VideoDir() { return RootDir() + L"\\video"; } // videos converted from Indeo 4.1 to MJPEG
inline std::wstring LogPath()  { return RootDir() + L"\\tocafix.log"; }
inline std::wstring IniPath()  { return RootDir() + L"\\tocafix.ini"; }

} // namespace tf
