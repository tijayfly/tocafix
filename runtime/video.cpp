// Intro / cutscene videos.
//
// The game plays VIDEO\CODIES.AVI and VIDEO\PC1-NKF.AVI through MCI "avivideo": OPEN element (flags 0x30200 =
// element | parent | style), MCI_WINDOW, MCI_PUT destination, MCI_PLAY with MCI_NOTIFY, then waits in its message
// loop for MM_MCINOTIFY and CLOSEs. The originals are Indeo 4.1, which current Windows can't decode, so the
// launcher converts them to MJPEG AVIs in %LOCALAPPDATA%\tocafix\video. When a converted file exists we take
// over the whole MCI device: frames are decoded with WIC (each MJPEG frame is a plain JPEG), drawn through the
// D3D11 renderer fitted to the window, the 8-bit PCM soundtrack goes to waveOut, and MM_MCINOTIFY is posted when
// it ends or the player presses Enter / Esc / Space (Start and Back on the pad).
#include "video.h"
#include <windows.h>
#include <mmsystem.h>
#include <wincodec.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include "../common/shared.h"
#include "emu/emu.h"
#include "log.h"

namespace {

constexpr MCIDEVICEID kDev = 0x7E01;

struct Clip {
    std::vector<uint8_t> file;
    std::vector<std::pair<size_t, size_t>> frames;  // offset, size of each JPEG
    std::vector<uint8_t> audio;
    WAVEFORMATEX wf = {};
    double fps = 15;
};

Clip g_clip;
bool g_open = false;
HWND g_notify = nullptr;
HWND g_window = nullptr;  // from MCI_WINDOW
HANDLE g_thread = nullptr;
std::atomic<bool> g_stop{false};

bool LoadAvi(const std::wstring& path, Clip& c) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(h, nullptr), got = 0;
    c.file.resize(size);
    ReadFile(h, c.file.data(), size, &got, nullptr);
    CloseHandle(h);
    if (got != size || size < 64) return false;
    const uint8_t* f = c.file.data();
    auto u32 = [&](size_t o) { return o + 4 <= size ? *reinterpret_cast<const uint32_t*>(f + o) : 0u; };
    // Walk the RIFF tree: headers (avih, strh/strf) then the movi chunks.
    int stream = -1;
    std::vector<char> types;
    std::vector<size_t> stack;
    size_t i = 12;
    while (i + 8 <= size) {
        uint32_t tag = u32(i), len = u32(i + 4);
        if (tag == 'TSIL' || tag == 'FFIR') { i += 12; continue; }  // LIST / RIFF: descend
        size_t body = i + 8;
        if (tag == 'hiva' && len >= 4) {
            uint32_t us = u32(body);
            if (us) c.fps = 1e6 / us;
        } else if (tag == 'hrts' && len >= 4) {
            ++stream;
            types.push_back(u32(body) == 'sdua' ? 'a' : 'v');
        } else if (tag == 'frts' && stream >= 0 && types[stream] == 'a' && len >= 16) {
            memcpy(&c.wf, f + body, 16);
            c.wf.cbSize = 0;
        } else if (tag == '1xdi') {
            break;
        } else if (len && (tag >> 16) == 'cd') {  // ##dc: compressed video frame
            c.frames.push_back({body, len});
        } else if (len && (tag >> 16) == 'bw') {  // ##wb: audio
            c.audio.insert(c.audio.end(), f + body, f + body + len);
        }
        i = body + len + (len & 1);
    }
    return !c.frames.empty();
}

// Before DirectDraw is set up (the intro videos play first) there is no D3D11 swapchain yet: draw with GDI.
void GdiFrame(HWND w, const uint32_t* px, UINT fw, UINT fh) {
    RECT c;
    if (!w || !GetClientRect(w, &c) || c.right <= 0 || c.bottom <= 0) return;
    LONG W = c.right, H = c.bottom, vw = W, vh = W * 3 / 4;
    if (vh > H) { vh = H; vw = H * 4 / 3; }
    HDC dc = GetDC(w);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = LONG(fw);
    bi.bmiHeader.biHeight = -LONG(fh);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, (W - vw) / 2, (H - vh) / 2, vw, vh, 0, 0, fw, fh, px, &bi, DIB_RGB_COLORS, SRCCOPY);
    static bool cleared = false;
    if (!cleared) {  // black bars once
        cleared = true;
        HBRUSH b = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        RECT l = {0, 0, (W - vw) / 2, H}, r = {(W + vw) / 2, 0, W, H}, t = {0, 0, W, (H - vh) / 2}, bo = {0, (H + vh) / 2, W, H};
        FillRect(dc, &l, b); FillRect(dc, &r, b); FillRect(dc, &t, b); FillRect(dc, &bo, b);
    }
    ReleaseDC(w, dc);
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

DWORD WINAPI PlayThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* wic = nullptr;
    HRESULT hrWic = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hrWic)) TFLOG("video: WIC unavailable (0x%08lx)", (unsigned long)hrWic);

    HWAVEOUT wo = nullptr;
    WAVEHDR hdr = {};
    if (!g_clip.audio.empty() && g_clip.wf.wFormatTag == WAVE_FORMAT_PCM &&
        waveOutOpen(&wo, WAVE_MAPPER, &g_clip.wf, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
        hdr.lpData = reinterpret_cast<LPSTR>(g_clip.audio.data());
        hdr.dwBufferLength = DWORD(g_clip.audio.size());
        waveOutPrepareHeader(wo, &hdr, sizeof hdr);
        waveOutWrite(wo, &hdr, sizeof hdr);
    }
    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    // Ignore keys already held when the video started (e.g. the Enter that started the game).
    bool armed = false;
    std::vector<uint32_t> px;
    int shown = -1;
    bool skipped = false;
    emu::r::g_videoActive = true;
    while (!g_stop.load()) {
        QueryPerformanceCounter(&now);
        double t = double(now.QuadPart - t0.QuadPart) / double(freq.QuadPart);
        int n = int(t * g_clip.fps);
        if (n >= int(g_clip.frames.size())) break;
        bool keys = KeyDown(VK_RETURN) || KeyDown(VK_ESCAPE) || KeyDown(VK_SPACE);
        if (!keys) armed = true;
        else if (armed) { skipped = true; break; }
        if (n != shown && wic) {
            shown = n;
            IWICStream* st = nullptr;
            IWICBitmapDecoder* dec = nullptr;
            IWICBitmapFrameDecode* fr = nullptr;
            IWICFormatConverter* cv = nullptr;
            auto& f = g_clip.frames[n];
            if (SUCCEEDED(wic->CreateStream(&st)) &&
                SUCCEEDED(st->InitializeFromMemory(g_clip.file.data() + f.first, DWORD(f.second))) &&
                SUCCEEDED(wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) &&
                SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
                SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                         WICBitmapPaletteTypeCustom))) {
                UINT w = 0, h = 0;
                cv->GetSize(&w, &h);
                px.resize(size_t(w) * h);
                if (SUCCEEDED(cv->CopyPixels(nullptr, w * 4, UINT(px.size() * 4), reinterpret_cast<BYTE*>(px.data())))) {
                    if (emu::r::Ready()) emu::r::ShowVideoFrame(px.data(), w, h);
                    else GdiFrame(g_window ? g_window : g_notify, px.data(), w, h);
                    if (n == 0 || shown == 1) TFLOG("video: frame %d decoded %ux%u, centre pixel %08x", n, w, h, px[px.size() / 2 + w / 2]);
                }
            } else if (n < 3) {
                TFLOG("video: frame %d failed to decode", n);
            }
            if (cv) cv->Release();
            if (fr) fr->Release();
            if (dec) dec->Release();
            if (st) st->Release();
        } else {
            Sleep(2);
        }
    }
    if (wo) {
        waveOutReset(wo);
        waveOutUnprepareHeader(wo, &hdr, sizeof hdr);
        waveOutClose(wo);
    }
    if (wic) wic->Release();
    emu::r::g_videoActive = false;
    emu::g_primaryDirty = true;
    TFLOG("video: %s after %d frames", skipped ? "skipped" : (g_stop.load() ? "stopped" : "finished"), shown + 1);
    if (!g_stop.load() && g_notify) PostMessageA(g_notify, MM_MCINOTIFY, MCI_NOTIFY_SUCCESSFUL, kDev);
    CoUninitialize();
    return 0;
}

void StopPlayback() {
    if (!g_thread) return;
    g_stop = true;
    WaitForSingleObject(g_thread, 5000);
    CloseHandle(g_thread);
    g_thread = nullptr;
    g_stop = false;
}

std::wstring ConvertedPath(const char* element) {
    const char* name = element;
    for (const char* c = element; *c; ++c)
        if (*c == '\\' || *c == '/' || *c == ':') name = c + 1;
    return tf::VideoDir() + L"\\" + std::wstring(name, name + strlen(name));
}

}  // namespace

bool VideoMci(MCIDEVICEID id, UINT msg, DWORD_PTR flags, DWORD_PTR param, MCIERROR& result) {
    if (msg == MCI_OPEN && param && (flags & MCI_OPEN_ELEMENT) && !(flags & MCI_OPEN_ELEMENT_ID)) {
        auto* p = reinterpret_cast<MCI_OPEN_PARMSA*>(param);
        if (!p->lpstrElementName) return false;
        std::string el = p->lpstrElementName;
        if (el.size() < 4 || _stricmp(el.c_str() + el.size() - 4, ".avi") != 0) return false;
        std::wstring conv = ConvertedPath(el.c_str());
        StopPlayback();
        g_clip = Clip();
        if (!LoadAvi(conv, g_clip)) {
            TFLOG("video: no playable conversion for %s (%ls)", el.c_str(), conv.c_str());
            return false;  // let MCI try the original
        }
        TFLOG("video: %s -> %ls (%zu frames at %.1f fps, %zu audio bytes)", el.c_str(), conv.c_str(), g_clip.frames.size(),
              g_clip.fps, g_clip.audio.size());
        g_open = true;
        p->wDeviceID = kDev;
        result = 0;
        return true;
    }
    if (id != kDev || !g_open) return false;
    result = 0;
    {
        static int n = 0;
        if (n++ < 60)
            TFLOG("video: mci msg=0x%x flags=0x%lx item=%lu", msg, (unsigned long)flags,
                  msg == MCI_STATUS && param ? (unsigned long)reinterpret_cast<MCI_STATUS_PARMS*>(param)->dwItem : 0ul);
    }
    switch (msg) {
    case MCI_PLAY: {
        StopPlayback();
        auto* p = reinterpret_cast<MCI_PLAY_PARMS*>(param);
        g_notify = (flags & MCI_NOTIFY) && p ? reinterpret_cast<HWND>(p->dwCallback) : nullptr;
        g_thread = CreateThread(nullptr, 0, PlayThread, nullptr, 0, nullptr);
        if (flags & MCI_WAIT) {
            WaitForSingleObject(g_thread, INFINITE);
        }
        break;
    }
    case MCI_STOP:
    case MCI_PAUSE:
        StopPlayback();
        break;
    case MCI_CLOSE:
        StopPlayback();
        g_open = false;
        g_clip = Clip();
        break;
    case MCI_STATUS:
        if (param && (flags & MCI_STATUS_ITEM)) {
            auto* p = reinterpret_cast<MCI_STATUS_PARMS*>(param);
            if (p->dwItem == MCI_STATUS_MODE) p->dwReturn = g_thread && WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT ? MCI_MODE_PLAY : MCI_MODE_STOP;
            else if (p->dwItem == MCI_STATUS_LENGTH) p->dwReturn = DWORD(g_clip.frames.size());
            else p->dwReturn = 0;
        }
        break;
    case MCI_WINDOW:
        if (param && (flags & 0x10000 /*MCI_DGV_WINDOW_HWND*/)) g_window = reinterpret_cast<HWND>(reinterpret_cast<DWORD_PTR*>(param)[1]);
        break;
    default:
        break;  // put / where / set: nothing to do, we always fit the window
    }
    return true;
}
