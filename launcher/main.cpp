// tocafix launcher: first run installs from the TOCA disc, then every run starts the game with the tocafix runtime\n// (tocafix.dll, placed in the game folder as ddraw.dll).
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <commdlg.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include "../common/shared.h"
#include "disc.h"
#include "convert.h"

namespace {

const wchar_t* kTitle = L"tocafix - TOCA Touring Car Championship";

void Fail(const std::wstring& msg) { MessageBoxW(nullptr, msg.c_str(), kTitle, MB_ICONERROR | MB_OK); }

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s = buf;
    return s.substr(0, s.find_last_of(L'\\'));
}

std::wstring IniGet(const wchar_t* sec, const wchar_t* key, const wchar_t* def = L"") {
    wchar_t buf[512];
    GetPrivateProfileStringW(sec, key, def, buf, 512, tf::IniPath().c_str());
    return buf;
}
void IniSet(const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(sec, key, v.c_str(), tf::IniPath().c_str());
}

bool Sha256File(const std::wstring& path, std::string& hex) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    std::vector<uint8_t> buf(1 << 16);
    DWORD got = 0;
    while (ok && ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr) && got) ok = BCryptHashData(h, buf.data(), got, 0) == 0;
    uint8_t dig[32];
    ok = ok && BCryptFinishHash(h, dig, 32, 0) == 0;
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    if (!ok) return false;
    static const char* hx = "0123456789abcdef";
    hex.clear();
    for (uint8_t b : dig) { hex += hx[b >> 4]; hex += hx[b & 15]; }
    return true;
}

bool ExeIsSupported(const std::wstring& exe) {
    std::string h;
    return Sha256File(exe, h) && h == tf::kTourcarsSha256;
}

// ---- progress window ----
struct ProgressUi {
    HWND wnd = nullptr, label = nullptr, bar = nullptr;
    std::atomic<bool> cancel{false};
};
ProgressUi* g_ui = nullptr;
const UINT WM_TF_PROGRESS = WM_APP + 1;  // wParam = permille, lParam = heap wstring*
const UINT WM_TF_DONE = WM_APP + 2;

LRESULT CALLBACK ProgressProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_TF_PROGRESS: {
        SendMessageW(g_ui->bar, PBM_SETPOS, wp, 0);
        auto* s = reinterpret_cast<std::wstring*>(lp);
        if (s) { SetWindowTextW(g_ui->label, s->c_str()); delete s; }
        return 0;
    }
    case WM_CLOSE:
        if (MessageBoxW(w, L"Cancel installation?", kTitle, MB_YESNO | MB_ICONQUESTION) == IDYES) g_ui->cancel = true;
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

void CreateProgressWindow(ProgressUi& ui) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = ProgressProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"tocafix_progress";
    RegisterClassW(&wc);
    RECT r = {0, 0, 460, 90};
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    ui.wnd = CreateWindowW(wc.lpszClassName, L"Installing TOCA from your disc", WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    ui.label = CreateWindowW(L"STATIC", L"Preparing...", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, 16, 14, 428, 20, ui.wnd, nullptr, wc.hInstance, nullptr);
    ui.bar = CreateWindowW(PROGRESS_CLASSW, nullptr, WS_CHILD | WS_VISIBLE, 16, 44, 428, 22, ui.wnd, nullptr, wc.hInstance, nullptr);
    SendMessageW(ui.bar, PBM_SETRANGE32, 0, 1000);
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    SendMessageW(ui.label, WM_SETFONT, (WPARAM)font, TRUE);
}

// Overall progress spans several stages; each stage maps its own 0..1 onto [lo, hi] of the bar.
disc::Progress Stage(ProgressUi& ui, const std::wstring& verb, double lo, double hi) {
    return [&ui, verb, lo, hi](uint64_t done, uint64_t total, const std::wstring& item) {
        double f = total ? double(done) / double(total) : 1.0;
        WPARAM pm = WPARAM((lo + (hi - lo) * f) * 1000.0);
        auto* s = item.empty() ? nullptr : new std::wstring(verb + L" " + item);
        PostMessageW(ui.wnd, WM_TF_PROGRESS, pm, (LPARAM)s);
        return !ui.cancel.load();
    };
}

// Copy the parts of the disc the game expects on the "hard drive" (exe, DLLs, DATA, FE, ...).
bool CopyHardDriveSet(const std::wstring& from, const std::wstring& to, std::wstring& err) {
    static const wchar_t* kSkip[] = {L"SPEECH", L"VIDEO", L"DIRECTX", L"DRIVERS", L"HELP"};
    CreateDirectoryW(to.c_str(), nullptr);
    std::vector<std::pair<std::wstring, std::wstring>> stack = {{from, to}};
    bool top = true;
    while (!stack.empty()) {
        auto [src, dst] = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((src + L"\\*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                bool skip = false;
                if (top) for (auto* s : kSkip) if (_wcsicmp(n.c_str(), s) == 0) skip = true;
                if (skip) continue;
                CreateDirectoryW((dst + L"\\" + n).c_str(), nullptr);
                stack.push_back({src + L"\\" + n, dst + L"\\" + n});
            } else if (!CopyFileW((src + L"\\" + n).c_str(), (dst + L"\\" + n).c_str(), FALSE)) {
                err = L"Cannot copy " + n;
                FindClose(f);
                return false;
            }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
        top = false;
    }
    return true;
}

enum class Source { None, Cue, Drive };

bool ChooseSource(Source& kind, std::wstring& path) {
    auto drives = disc::FindTocaDrives();
    if (!drives.empty()) {
        std::wstring q = L"Found the TOCA disc in drive " + drives[0] + L".\n\nInstall from it?\n\n(Choose No to pick a disc image .cue file instead.)";
        int r = MessageBoxW(nullptr, q.c_str(), kTitle, MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return false;
        if (r == IDYES) { kind = Source::Drive; path = drives[0]; return true; }
    } else {
        MessageBoxW(nullptr, L"First run: choose your TOCA Touring Car Championship disc image (.cue).\n\n"
                             L"To install from a physical disc instead, insert it and run tocafix again.",
                    kTitle, MB_OK | MB_ICONINFORMATION);
    }
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn = {sizeof(ofn)};
    ofn.lpstrFilter = L"Disc image (*.cue)\0*.cue\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Choose your TOCA disc image";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    kind = Source::Cue;
    path = file;
    return true;
}

bool Install() {
    Source kind = Source::None;
    std::wstring src;
    if (!ChooseSource(kind, src)) return false;

    std::vector<disc::Track> tracks;
    std::wstring err;
    if (kind == Source::Cue) {
        if (!disc::ParseCue(src, tracks, err)) { Fail(err); return false; }
        if (tracks.empty() || tracks[0].audio) { Fail(L"The first track of this image is not a data track."); return false; }
    }

    CreateDirectoryW(tf::RootDir().c_str(), nullptr);
    ProgressUi ui;
    g_ui = &ui;
    CreateProgressWindow(ui);

    bool ok = false;
    std::thread worker([&] {
        if (kind == Source::Cue) {
            ok = disc::ExtractDataTrack(tracks[0], tf::DiscDir(), Stage(ui, L"Extracting", 0.0, 0.6), err) &&
                 disc::RipAudioTracks(tracks, tf::MusicDir(), Stage(ui, L"Ripping", 0.6, 0.9), err);
        } else {
            ok = disc::CopyFromDrive(src, tf::DiscDir(), Stage(ui, L"Copying", 0.0, 0.9), err);
            // TODO: rip CD audio from the physical drive (later milestone).
        }
        if (ok) {
            PostMessageW(ui.wnd, WM_TF_PROGRESS, 920, (LPARAM)new std::wstring(L"Setting up game folder..."));
            ok = CopyHardDriveSet(tf::DiscDir(), tf::GameDir(), err);
        }
        PostMessageW(ui.wnd, WM_TF_DONE, 0, 0);
    });

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TF_DONE) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    DestroyWindow(ui.wnd);
    g_ui = nullptr;

    if (!ok) { Fail(L"Installation failed: " + err); return false; }
    std::wstring exe = tf::GameDir() + L"\\TOURCARS.EXE";
    if (!ExeIsSupported(exe)) {
        Fail(L"This copy of TOURCARS.EXE isn't a supported version.\n\ntocafix currently supports the original PC release (v1.0, Nov 1997).");
        return false;
    }
    IniSet(L"install", L"installed", L"1");
    IniSet(L"install", L"source", src);
    return true;
}

// The game's videos are Indeo 4.1, which current Windows can't decode. Convert them once to MJPEG AVIs
// (convert.cpp, built-in FFmpeg); the runtime plays those itself.
void ConvertVideos() {
    std::vector<std::wstring> todo;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((tf::DiscDir() + L"\\VIDEO\\*.AVI").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring out = tf::VideoDir() + L"\\" + fd.cFileName;
        if (GetFileAttributesW(out.c_str()) == INVALID_FILE_ATTRIBUTES) todo.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (todo.empty()) return;
    CreateDirectoryW(tf::VideoDir().c_str(), nullptr);

    ProgressUi ui;
    g_ui = &ui;
    CreateProgressWindow(ui);
    SetWindowTextW(ui.wnd, L"Converting TOCA's videos");
    std::thread worker([&] {
        auto prog = Stage(ui, L"Converting", 0.0, 1.0);
        for (size_t i = 0; i < todo.size() && !ui.cancel.load(); ++i) {
            std::wstring in = tf::DiscDir() + L"\\VIDEO\\" + todo[i], out = tf::VideoDir() + L"\\" + todo[i], tmp = out + L".tmp.avi";
            bool ok = ConvertVideo(in, tmp, [&](double f) { prog(size_t((i + f) * 1000), todo.size() * 1000, todo[i]); });
            if (ok) MoveFileExW(tmp.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING);
            else DeleteFileW(tmp.c_str());
        }
        PostMessageW(ui.wnd, WM_TF_DONE, 0, 0);
    });
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TF_DONE) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    DestroyWindow(ui.wnd);
    g_ui = nullptr;
}

// The game's path buffers are ANSI and some files go through OpenFile (128-char limit), so pass short 8.3 paths.
std::string AnsiShortPath(const std::wstring& p) {
    wchar_t s[MAX_PATH];
    DWORD n = GetShortPathNameW(p.c_str(), s, MAX_PATH);
    std::wstring use = (n && n < MAX_PATH) ? std::wstring(s) : p;
    int len = WideCharToMultiByte(CP_ACP, 0, use.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string a(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(CP_ACP, 0, use.c_str(), -1, &a[0], len, nullptr, nullptr);
    return a;
}

// The runtime goes into the game folder as ddraw.dll: the game loads it with its own imports (see
// runtime/dllmain.cpp), so the launcher never touches the game process. Copied when it differs.
bool InstallRuntime(const std::wstring& dll, const std::wstring& gameDir, std::wstring& err) {
    std::wstring dst = gameDir + L"\\ddraw.dll";
    WIN32_FILE_ATTRIBUTE_DATA a = {}, b = {};
    if (GetFileAttributesExW(dll.c_str(), GetFileExInfoStandard, &a) && GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &b) &&
        a.nFileSizeLow == b.nFileSizeLow && a.nFileSizeHigh == b.nFileSizeHigh &&
        CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0)
        return true;
    if (!CopyFileW(dll.c_str(), dst.c_str(), FALSE)) {
        err = L"Could not copy tocafix.dll into the game folder (error " + std::to_wstring(GetLastError()) + L"). Is the game still running?";
        return false;
    }
    return true;
}

bool Launch() {
    std::wstring game = tf::GameDir(), cd = tf::DiscDir();
    std::wstring exe = game + L"\\TOURCARS.EXE";
    std::wstring dll = ExeDir() + L"\\tocafix.dll";
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { Fail(L"tocafix.dll is missing next to the launcher."); return false; }
    {
        std::wstring err;
        if (!InstallRuntime(dll, game, err)) { Fail(err); return false; }
    }

    // Same shape SETUP.EXE uses: "<exe>" "<hd dir>" "<cd dir>" <CardHintIndex>
    // The game keeps its install and CD paths in small fixed buffers sized for "C:\TOCA\" and "D:\" (a long
    // path overflows the ones it builds speech file names in, crashing the championship intros). The game
    // runs in the game folder, so both are passed as short relative paths: "." and "..\disc" next to it.
    std::string cmd = "\"" + AnsiShortPath(exe) + "\" \".\" \"..\\disc\" 0";

    // Windows compatibility layer. Modern DirectDraw only enumerates 32-bit modes; the game needs 16-bit 640x480,
    // so until our own DDraw layer exists, ask Windows to emulate 8/16-bit modes. Set compat_layer=none to disable.
    bool winDDraw = _wcsicmp(IniGet(L"render", L"backend", L"d3d11").c_str(), L"ddraw") == 0;
    std::wstring compat = IniGet(L"launch", L"compat_layer", winDDraw ? L"DWM8And16BitMitigation" : L"");
    if (compat == L"none") compat.clear();
    if (!compat.empty()) SetEnvironmentVariableW(L"__COMPAT_LAYER", compat.c_str());

    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    std::string exeA = AnsiShortPath(exe), gameA = AnsiShortPath(game);
    if (!CreateProcessA(exeA.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, gameA.c_str(), &si, &pi)) {
        Fail(L"Could not start TOURCARS.EXE (error " + std::to_wstring(GetLastError()) + L").");
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmdLine, int) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    bool reinstall = cmdLine && wcsstr(cmdLine, L"--reinstall");
    std::wstring exe = tf::GameDir() + L"\\TOURCARS.EXE";
    bool installed = IniGet(L"install", L"installed") == L"1" && ExeIsSupported(exe);
    if (!installed || reinstall) {
        if (!Install()) return 1;
    }
    ConvertVideos();
    return Launch() ? 0 : 1;
}
