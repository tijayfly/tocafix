// CD music from the WAVs the launcher ripped (music\trackNN.wav).
//
// The game drives Red Book audio through Miles (mss32 AIL_redbook_*), see 0x479e17..0x47a040:
//   open(0) -> handle; track_info(h, track, &startMs, &endMs); set_volume(h, 0..127); play(h, startMs, endMs);
//   status(h) is polled once (end-start)+2s have elapsed, and 3 (stopped) restarts the track (looping).
// We replace those imports and stream the WAVs to waveOut ourselves.
// Each track gets a synthetic position of track * 10,000,000 ms so play() can tell which one is meant.
#include "music.h"
#include <windows.h>
#include <mmsystem.h>
#include <cstdio>
#include <algorithm>
#include <string>
#include <vector>
#include "../common/shared.h"
#include "iat.h"
#include "log.h"

namespace {

constexpr DWORD kSpan = 10000000;
int g_track = 0;
int g_volume = 127;

std::wstring TrackPath(int t) {
    wchar_t n[32];
    swprintf(n, 32, L"\\track%02d.wav", t);
    return tf::MusicDir() + n;
}

// Duration of a PCM WAV in ms, 0 if missing.
DWORD WavMs(int t) {
    FILE* f = _wfopen(TrackPath(t).c_str(), L"rb");
    if (!f) return 0;
    unsigned char h[12];
    DWORD ms = 0, byteRate = 0;
    if (fread(h, 1, 12, f) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVE", 4)) {
        for (;;) {
            unsigned char c[8];
            if (fread(c, 1, 8, f) != 8) break;
            DWORD len = c[4] | c[5] << 8 | c[6] << 16 | DWORD(c[7]) << 24;
            if (!memcmp(c, "fmt ", 4)) {
                unsigned char fm[16];
                if (fread(fm, 1, 16, f) != 16) break;
                byteRate = fm[8] | fm[9] << 8 | fm[10] << 16 | DWORD(fm[11]) << 24;
                fseek(f, long(len) - 16, SEEK_CUR);
            } else if (!memcmp(c, "data", 4)) {
                if (byteRate) ms = DWORD(double(len) * 1000.0 / byteRate);
                break;
            } else {
                fseek(f, long(len + (len & 1)), SEEK_CUR);
            }
        }
    }
    fclose(f);
    return ms;
}

// Playback: a small waveOut streamer on its own thread (MCI's DirectShow-based players occasionally hung the
// game when a track was opened).
struct Player {
    HANDLE thread = nullptr;
    HANDLE stop = nullptr;
    volatile bool playing = false;
    HWAVEOUT wo = nullptr;
    std::wstring path;
};
Player g_p;
CRITICAL_SECTION g_lock;

DWORD WINAPI StreamThread(void*) {
    HANDLE f = CreateFileW(g_p.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) { g_p.playing = false; return 0; }
    // Find fmt and data.
    WAVEFORMATEX wf = {};
    DWORD dataLeft = 0, got = 0;
    unsigned char h[12];
    ReadFile(f, h, 12, &got, nullptr);
    for (;;) {
        unsigned char c[8];
        if (!ReadFile(f, c, 8, &got, nullptr) || got != 8) break;
        DWORD len = c[4] | c[5] << 8 | c[6] << 16 | DWORD(c[7]) << 24;
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char fm[16];
            ReadFile(f, fm, 16, &got, nullptr);
            memcpy(&wf, fm, 16);
            wf.cbSize = 0;
            SetFilePointer(f, LONG(len) - 16 + LONG(len & 1), nullptr, FILE_CURRENT);
        } else if (!memcmp(c, "data", 4)) {
            dataLeft = len;
            break;
        } else {
            SetFilePointer(f, LONG(len + (len & 1)), nullptr, FILE_CURRENT);
        }
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!dataLeft || wf.wFormatTag != WAVE_FORMAT_PCM ||
        waveOutOpen(&g_p.wo, WAVE_MAPPER, &wf, DWORD_PTR(ev), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(ev);
        CloseHandle(f);
        g_p.playing = false;
        return 0;
    }
    DWORD v = DWORD(g_volume) * 0xFFFF / 127;
    waveOutSetVolume(g_p.wo, v | (v << 16));
    constexpr int kBufs = 4;
    const DWORD kSize = wf.nAvgBytesPerSec / 4 / wf.nBlockAlign * wf.nBlockAlign;  // 250 ms each
    std::vector<char> mem(size_t(kSize) * kBufs);
    WAVEHDR hdr[kBufs] = {};
    for (int i = 0; i < kBufs; ++i) {
        hdr[i].lpData = mem.data() + size_t(i) * kSize;
        hdr[i].dwFlags = WHDR_DONE;
    }
    bool eof = false;
    HANDLE waits[2] = {g_p.stop, ev};
    for (;;) {
        int busy = 0;
        for (int i = 0; i < kBufs; ++i) {
            if (!(hdr[i].dwFlags & WHDR_DONE)) { ++busy; continue; }
            if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_p.wo, &hdr[i], sizeof hdr[i]);
            if (eof) continue;
            DWORD want = std::min(kSize, dataLeft), n = 0;
            if (!want || !ReadFile(f, hdr[i].lpData, want, &n, nullptr) || !n) { eof = true; continue; }
            dataLeft -= n;
            hdr[i].dwBufferLength = n;
            hdr[i].dwFlags = 0;
            waveOutPrepareHeader(g_p.wo, &hdr[i], sizeof hdr[i]);
            waveOutWrite(g_p.wo, &hdr[i], sizeof hdr[i]);
            ++busy;
        }
        if (eof && !busy) break;
        if (WaitForMultipleObjects(2, waits, FALSE, 500) == WAIT_OBJECT_0) break;  // stop requested
    }
    waveOutReset(g_p.wo);
    for (int i = 0; i < kBufs; ++i)
        if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_p.wo, &hdr[i], sizeof hdr[i]);
    EnterCriticalSection(&g_lock);
    waveOutClose(g_p.wo);
    g_p.wo = nullptr;
    LeaveCriticalSection(&g_lock);
    CloseHandle(ev);
    CloseHandle(f);
    g_p.playing = false;
    return 0;
}

void Close() {
    if (g_p.thread) {
        SetEvent(g_p.stop);
        WaitForSingleObject(g_p.thread, 3000);
        CloseHandle(g_p.thread);
        g_p.thread = nullptr;
    }
    g_p.playing = false;
}

void ApplyVolume() {
    EnterCriticalSection(&g_lock);
    if (g_p.wo) {
        DWORD v = DWORD(g_volume) * 0xFFFF / 127;
        waveOutSetVolume(g_p.wo, v | (v << 16));
    }
    LeaveCriticalSection(&g_lock);
}

using H = void*;
H __stdcall Open(DWORD drive) {
    TFLOG("music: redbook_open(%lu) -> virtual CD (%ls)", (unsigned long)drive, tf::MusicDir().c_str());
    return reinterpret_cast<H>(1);
}
void __stdcall CloseH(H) { Close(); }
DWORD __stdcall TrackInfo(H, DWORD track, DWORD* start, DWORD* end) {
    DWORD ms = WavMs(int(track));
    if (start) *start = track * kSpan;
    if (end) *end = track * kSpan + ms;
    return ms ? 1 : 0;
}
DWORD __stdcall Play(H, DWORD start, DWORD end) {
    int t = int(start / kSpan);
    Close();
    g_track = t;
    g_p.path = TrackPath(t);
    ResetEvent(g_p.stop);
    g_p.playing = true;
    g_p.thread = CreateThread(nullptr, 0, StreamThread, nullptr, 0, nullptr);
    TFLOG("music: play track %d (%lu ms)", t, (unsigned long)(end - start));
    return g_p.thread ? 1 : 0;
}
DWORD __stdcall Stop(H) {
    Close();
    return 1;
}
DWORD __stdcall Status(H) { return g_p.playing ? 1 : 3; }
void __stdcall Volume(H, DWORD v) {
    g_volume = int(v > 127 ? 127 : v);
    ApplyVolume();
}

void HookOne(HMODULE exe, const char* name, void* fn) {
    void* orig = nullptr;
    bool ok = HookIat(exe, "mss32.dll", name, fn, &orig);
    TFLOG("hook mss32.dll!%s: %s", name, ok ? "ok" : "NOT FOUND");
}

}  // namespace

void MusicInstall(HMODULE exe) {
    if (!GetPrivateProfileIntW(L"audio", L"music", 1, tf::IniPath().c_str())) return;
    InitializeCriticalSection(&g_lock);
    g_p.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!WavMs(2)) {
        TFLOG("music: no ripped tracks in %ls, leaving CD audio alone", tf::MusicDir().c_str());
        return;
    }
    HookOne(exe, "_AIL_redbook_open@4", reinterpret_cast<void*>(&Open));
    HookOne(exe, "_AIL_redbook_close@4", reinterpret_cast<void*>(&CloseH));
    HookOne(exe, "_AIL_redbook_track_info@16", reinterpret_cast<void*>(&TrackInfo));
    HookOne(exe, "_AIL_redbook_play@12", reinterpret_cast<void*>(&Play));
    HookOne(exe, "_AIL_redbook_stop@4", reinterpret_cast<void*>(&Stop));
    HookOne(exe, "_AIL_redbook_status@4", reinterpret_cast<void*>(&Status));
    HookOne(exe, "_AIL_redbook_set_volume@8", reinterpret_cast<void*>(&Volume));
}
