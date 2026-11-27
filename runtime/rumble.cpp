// Controller rumble driven by the game's own sound effects.
//
// Every race sound is one of 84 samples loaded from DATA\SOUND*.BFP, in the order of the name table at
// 0x4ae0e8; 0x562058[id] holds each sample's memory image, and 0x47953c hands it to Miles with
// AIL_set_sample_file. By watching the Miles calls we know which effects are playing and how loud:
//   contact:  COLLIS1-6 (25-30), SWIPE1-4 (33-36), CONE (45/65), SCRAPE1 (50), SIGN (66)  -> a jolt on both motors
//   kerbs:    RUMBLE1-8 (56-63)                                                     -> high-frequency motor
//   off-road: GRSKID1-2 (47-48), GRAVEL_S (49), ONGRASS (67), ONGRAVEL (68)          -> low-frequency motor
// Only our own car counts: contact comes from the game's collision-sound routine with the contact point checked
// against our car's position, and kerbs / off-road come from our car's own wheel surfaces (the kerb sound's
// loudness scales the kerb rumble).
#include "rumble.h"
#include <windows.h>
#include <xinput.h>
#include <cmath>
#include <map>
#include <vector>
#include <mutex>
#include "../common/shared.h"
#include "iat.h"
#include "log.h"
#include "patch.h"

namespace {

using XInputSetState_t = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
XInputSetState_t p_SetState;

using SetFile_t = int(WINAPI*)(void*, const void*, int);
using H1_t = void(WINAPI*)(void*);
using H2_t = void(WINAPI*)(void*, int);
SetFile_t o_SetFile;
H1_t o_Start, o_End;
H2_t o_Volume, o_Loop;

enum Kind { None, Contact, Kerb, Offroad };
Kind KindOf(int id) {
    if ((id >= 25 && id <= 30) || (id >= 33 && id <= 36) || id == 45 || id == 50 || id == 65 || id == 66) return Contact;
    if (id >= 56 && id <= 63) return Kerb;
    if ((id >= 47 && id <= 49) || id == 67 || id == 68) return Offroad;
    return None;
}

struct Smp {
    int id = -1;
    int vol = 127;
    int loops = 1;
    bool playing = false;
    DWORD started = 0;
};
std::mutex g_mx;
std::map<void*, Smp> g_smp;
float g_strength = 1.0f;
bool g_logged[3] = {};

int IdForImage(const void* p) {
    auto tbl = reinterpret_cast<const void* const*>(0x562058);
    for (int i = 0; i < 84; ++i)
        if (tbl[i] == p) return i;
    return -1;
}

int WINAPI h_SetFile(void* s, const void* img, int block) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        Smp& m = g_smp[s];
        m.id = IdForImage(img);
        m.playing = false;
        m.vol = 127;
        m.loops = 1;
    }
    return o_SetFile(s, img, block);
}
void WINAPI h_Start(void* s) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        Smp& m = g_smp[s];
        m.playing = true;
        m.started = GetTickCount();
    }
    o_Start(s);
}
void WINAPI h_End(void* s) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        g_smp[s].playing = false;
    }
    o_End(s);
}
void WINAPI h_Volume(void* s, int v) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        g_smp[s].vol = v;
    }
    o_Volume(s, v);
}
void WINAPI h_Loop(void* s, int n) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        g_smp[s].loops = n;
    }
    o_Loop(s, n);
}

bool InRace() { return *reinterpret_cast<volatile int*>(0x52c580) != 0; }

// ---- our own car
// Cars are 0x53c-byte records at 0x4cd4c0; the viewed/player car's index is the byte at 0x4d3500, and the car's
// world position (16.16) is at +0xbc/+0xc0/+0xc4. Wheel surfaces: 0x4d3838[car*4 + wheel] (0 tarmac, 2 grass,
// 3 gravel; kerbs are other values).
int PlayerCar() { return *reinterpret_cast<volatile signed char*>(0x4d3500); }
const volatile int32_t* CarPos(int car) { return reinterpret_cast<const volatile int32_t*>(0x4cd4c0 + car * 0x53c + 0xbc); }
uint8_t WheelSurface(int car, int w) { return *reinterpret_cast<volatile uint8_t*>(0x4d3838 + car * 4 + w); }
// Whether the player is driving the car: 0x124-byte driver records at 0x4cc278, +8 = 1 while a human drives
// (0 during the pre-race intro drive, when 0x402be0 has handed the car to the AI), and the session phase
// (cfg+0x5f8): 7 and up once the session is over (scoreboard, the AI driving the car home, then leaving).
bool PlayerInControl() {
    int car = PlayerCar();
    if (car < 0 || car >= 32 || *reinterpret_cast<volatile int*>(0x4cc280 + car * 0x124) == 0) return false;
    uint8_t* cfg = *reinterpret_cast<uint8_t**>(0x4b0670);
    return !cfg || *reinterpret_cast<volatile uint16_t*>(cfg + 0x5f8) < 7;
}

// Collisions: 0x424840(pos*, type, &strength16_16, flag) plays every impact/scrape sound, with the contact
// point in world coordinates. We take only those within kContactRadius of our car.
constexpr float kSlipFull = 1.5f;      // game slip value that gives full slip rumble
constexpr double kContactRadius = 3.5;  // metres (world units), about half a car length plus a bit
using CollideFn = int(__stdcall*)(const int32_t*, int, const int32_t*, int);
uint8_t* g_collideTramp = nullptr;
volatile float g_contactPulse = 0;
volatile LONG g_contactSeq = 0;
int g_contactLogged = 0;

int __stdcall Collide(const int32_t* pos, int type, const int32_t* strength, int flag) {
    int car = PlayerCar();
    if (pos && strength && car >= 0 && car < 32 && InRace() && PlayerInControl()) {
        const volatile int32_t* p = CarPos(car);
        double dx = (pos[0] - p[0]) / 65536.0, dy = (pos[1] - p[1]) / 65536.0, dz = (pos[2] - p[2]) / 65536.0;
        double d = std::sqrt(dx * dx + dy * dy + dz * dz);
        float st = std::min(1.0f, std::max(0.0f, float(*strength) / 65536.0f));
        if (g_contactLogged < 8) {
            ++g_contactLogged;
            TFLOG("rumble: collision type %d strength %.2f at %.1f m from our car%s", type, st, d, d <= kContactRadius ? " -> rumble" : "");
        }
        if (d <= kContactRadius) {
            g_contactPulse = std::max(float(g_contactPulse), 0.45f + 0.55f * st);
            InterlockedIncrement(&g_contactSeq);
        }
    }
    return reinterpret_cast<CollideFn>(g_collideTramp)(pos, type, strength, flag);
}

// Tyre slip: 0x424d30(pos*, type, ?, &slip16_16, car, wheel) drives each wheel's skid sound (type 9 = stopped).
// For our car we keep the strongest wheel's slip; it fades if the game stops reporting it.
using SkidFn = int(__stdcall*)(void*, int, int, const int32_t*, int, int);
uint8_t* g_skidTramp = nullptr;
volatile float g_slip[4] = {};
volatile DWORD g_slipAt[4] = {};
float g_slipMaxSeen = 0;

int __stdcall Skid(void* pos, int type, int c, const int32_t* slip, int car, int wheel) {
    if (car == PlayerCar() && wheel >= 0 && wheel < 4) {
        float v = type == 9 || !slip ? 0.0f : std::max(0.0f, float(*slip) / 65536.0f);
        g_slip[wheel] = v;
        g_slipAt[wheel] = GetTickCount();
        if (v > g_slipMaxSeen * 1.25f && v > 0.05f) {
            g_slipMaxSeen = v;
            TFLOG("rumble: our tyre slip reached %.2f (wheel %d)", v, wheel);
        }
    }
    return reinterpret_cast<SkidFn>(g_skidTramp)(pos, type, c, slip, car, wheel);
}

// Severity 0..1 from the game's slip value (a few tenths when sliding through a corner, a couple when spinning).
float SlipSeverity() {
    DWORD now = GetTickCount();
    float m = 0;
    for (int w = 0; w < 4; ++w)
        if (now - g_slipAt[w] < 150) m = std::max(m, float(g_slip[w]));
    return std::min(1.0f, m / kSlipFull);
}

DWORD WINAPI RumbleThread(void*) {
    float jolt = 0;
    LONG seenSeq = 0;
    WORD lastL = 0, lastR = 0;
    bool loggedSurf[256] = {};
    // Our car's speed from its position (m/s), so nothing surface-related rumbles while we're stopped.
    double lastX = 0, lastY = 0, lastZ = 0, speed = 0;
    DWORD lastPosT = 0;
    int lastCar = -1;
    for (;;) {
        Sleep(16);
        DWORD now = GetTickCount();
        bool race = InRace() && PlayerInControl();  // no rumble once the player has no control
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        bool focused = pid == GetCurrentProcessId();
        // Kerb sound loudness (the game plays it for whichever car is on a kerb near the camera).
        float kerbSound = 0;
        {
            std::lock_guard<std::mutex> l(g_mx);
            for (auto& [h, m] : g_smp) {
                if (!m.playing) continue;
                if (m.loops == 1 && now - m.started > 400u) { m.playing = false; continue; }
                if (KindOf(m.id) == Kerb) kerbSound = std::max(kerbSound, std::min(1.0f, m.vol / 127.0f));
            }
        }
        // Our own wheels decide whether it's us.
        int car = PlayerCar();
        int offWheels = 0, kerbWheels = 0;
        if (race && car >= 0 && car < 32)
            for (int w = 0; w < 4; ++w) {
                uint8_t sf = WheelSurface(car, w);
                if (sf == 2 || sf == 3) ++offWheels;
                else if (sf != 0 && sf != 1 && sf != 0x10) ++kerbWheels;
                if (sf != 0 && !loggedSurf[sf]) { loggedSurf[sf] = true; TFLOG("rumble: our wheel on surface %u (kerb sound %.2f)", sf, kerbSound); }
            }
        if (race && car >= 0 && car < 32 && now - lastPosT >= 100) {
            const volatile int32_t* p = CarPos(car);
            double x = p[0] / 65536.0, y = p[1] / 65536.0, z = p[2] / 65536.0;
            if (car == lastCar && lastPosT && now - lastPosT < 1000) {
                double dx = x - lastX, dy = y - lastY, dz = z - lastZ;
                double inst = std::sqrt(dx * dx + dy * dy + dz * dz) / ((now - lastPosT) / 1000.0);
                speed = speed * 0.5 + inst * 0.5;
                static double logged = 10;
                if (speed > logged && logged < 80) { TFLOG("rumble: our car speed %.0f m/s (%.0f mph)", speed, speed * 2.237); logged += 10; }
            } else {
                speed = 0;
            }
            lastX = x; lastY = y; lastZ = z; lastPosT = now; lastCar = car;
        }
        float moving = float(std::min(1.0, std::max(0.0, (speed - 1.0) / 9.0)));  // 0 below ~1 m/s, full from 10 m/s
        float kerb = kerbWheels ? std::max(0.35f, kerbSound) : 0.0f;
        float off = offWheels / 4.0f;
        float slip = race && speed > 1.5 ? SlipSeverity() : 0.0f;
        LONG seq = g_contactSeq;
        if (seq != seenSeq) {
            seenSeq = seq;
            jolt = std::max(jolt, float(g_contactPulse));
            g_contactPulse = 0;
        }
        float L = 0, R = 0;
        if (race && focused) {
            L = std::max(jolt, off > 0 ? (0.20f + 0.40f * off) * moving : 0.0f);
            R = std::max(jolt * 0.8f, kerb > 0 ? (0.30f + 0.45f * kerb) * moving : 0.0f);
            if (slip > 0.05f) {  // half a full-strength kerb when spinning, lighter for a slide
                R = std::max(R, 0.5f * (0.25f + 0.65f * slip));
                L = std::max(L, 0.5f * 0.35f * slip);
            }
        }
        jolt *= 0.80f;
        if (jolt < 0.02f) jolt = 0;
        WORD wl = WORD(std::min(1.0f, L * g_strength) * 65535), wr = WORD(std::min(1.0f, R * g_strength) * 65535);
        if (wl != lastL || wr != lastR) {
            XINPUT_VIBRATION vib = {wl, wr};
            p_SetState(0, &vib);
            lastL = wl;
            lastR = wr;
        }
    }
}

template <typename T>
void HookMss(HMODULE exe, const char* name, T hook, T& orig) {
    bool ok = HookIat(exe, "mss32.dll", name, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(&orig));
    TFLOG("hook mss32.dll!%s: %s", name, ok ? "ok" : "NOT FOUND");
}

}  // namespace

void RumbleInstall(HMODULE exe) {
    std::wstring ini = tf::IniPath();
    int pct = GetPrivateProfileIntW(L"input", L"rumble", 100, ini.c_str());
    if (pct <= 0) return;
    g_strength = pct / 100.0f;
    HMODULE xi = LoadLibraryW(L"xinput1_4.dll");
    if (!xi) xi = LoadLibraryW(L"xinput9_1_0.dll");
    if (xi) p_SetState = reinterpret_cast<XInputSetState_t>(GetProcAddress(xi, "XInputSetState"));
    if (!p_SetState) {
        TFLOG("rumble: XInput not available");
        return;
    }
    HookMss(exe, "_AIL_set_sample_file@12", h_SetFile, o_SetFile);
    HookMss(exe, "_AIL_start_sample@4", h_Start, o_Start);
    HookMss(exe, "_AIL_end_sample@4", h_End, o_End);
    HookMss(exe, "_AIL_set_sample_volume@8", h_Volume, o_Volume);
    HookMss(exe, "_AIL_set_sample_loop_count@8", h_Loop, o_Loop);
    static const uint8_t pro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14};  // 0x424840: push ebp / mov ebp,esp / sub esp,0x14
    if (!memcmp(reinterpret_cast<void*>(0x424840), pro, 6)) {
        g_collideTramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        memcpy(g_collideTramp, pro, 6);
        g_collideTramp[6] = 0xE9;
        int32_t rel = int32_t(0x424846 - (uintptr_t(g_collideTramp) + 11));
        memcpy(g_collideTramp + 7, &rel, 4);
        PatchJump(0x424840, reinterpret_cast<const void*>(&Collide));
    } else {
        TFLOG("rumble: unexpected code at 0x424840, no contact rumble");
    }
    static const uint8_t skidPro[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20};  // 0x424d30
    if (!memcmp(reinterpret_cast<void*>(0x424d30), skidPro, 6)) {
        g_skidTramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        memcpy(g_skidTramp, skidPro, 6);
        g_skidTramp[6] = 0xE9;
        int32_t rel = int32_t(0x424d36 - (uintptr_t(g_skidTramp) + 11));
        memcpy(g_skidTramp + 7, &rel, 4);
        PatchJump(0x424d30, reinterpret_cast<const void*>(&Skid));
    } else {
        TFLOG("rumble: unexpected code at 0x424d30, no slip rumble");
    }
    CloseHandle(CreateThread(nullptr, 0, RumbleThread, nullptr, 0, nullptr));
    TFLOG("rumble: on (strength %d%%)", pct);
}
