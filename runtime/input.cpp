#include "input.h"
#include <mmsystem.h>
#include <xinput.h>
#include "../common/shared.h"
#include "iat.h"
#include "log.h"

namespace {

using joyGetPosEx_t = MMRESULT(WINAPI*)(UINT, LPJOYINFOEX);
using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

joyGetPosEx_t o_joyGetPosEx;
XInputGetState_t p_XInputGetState;
bool g_triggers = true;
bool g_logged = false;

// Map triggers onto the Y axis: centre 32767, RT pushes towards 0 (throttle, same as stick up),
// LT pushes towards 65535 (brake, same as stick down). Both pressed = they cancel, like the stick would.
DWORD TriggersToY(BYTE lt, BYTE rt) {
    auto norm = [](BYTE v) {
        int t = XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
        return v <= t ? 0.0 : double(v - t) / double(255 - t);
    };
    double y = 32767.5 + 32767.5 * (norm(lt) - norm(rt));
    if (y < 0) y = 0;
    if (y > 65535) y = 65535;
    return DWORD(y);
}

// Press/release a key the way the game reads it (DirectInput keyboard + GetAsyncKeyState).
void SendKey(WORD scan, WORD vk, bool down) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = scan;
    in.ki.wVk = vk;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof in);
}

bool g_startDown = false, g_backDown = false;
WORD g_startScan = 0;  // key currently held on behalf of Start

// 0x52c580 is set while a race (or its pause screen) is running; everything else is the frontend.
bool InRace() { return *reinterpret_cast<volatile int*>(0x52c580) != 0; }
// The in-race menu (Esc / Start): 0x4416c0 sets the word at 0x4dca9e when it opens, 0x441a21 clears it.
bool RaceMenu() { return *reinterpret_cast<volatile short*>(0x4dca9e) != 0; }


// Start/Back are turned into key presses on a thread of their own, so they also work while the game isn't
// polling the joystick (videos, title screens).
DWORD WINAPI ButtonThread(void*) {
    for (;;) {
        Sleep(16);
        XINPUT_STATE st;
        if (!p_XInputGetState || p_XInputGetState(0, &st) != ERROR_SUCCESS) { Sleep(500); continue; }
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        WORD b = pid == GetCurrentProcessId() ? st.Gamepad.wButtons : 0;
        bool race = InRace();
        bool start = (b & XINPUT_GAMEPAD_START) != 0;
        if (start != g_startDown) {
            g_startDown = start;
            if (start) {
                g_startScan = race ? 0x01 : 0x1C;
                SendKey(g_startScan, race ? VK_ESCAPE : VK_RETURN, true);
            } else if (g_startScan) {
                SendKey(g_startScan, g_startScan == 0x01 ? VK_ESCAPE : VK_RETURN, false);
                g_startScan = 0;
            }
        }
        bool back = (b & XINPUT_GAMEPAD_BACK) != 0;
        if (back != g_backDown) {
            g_backDown = back;
            SendKey(0x01, VK_ESCAPE, back);
        }
    }
}

MMRESULT WINAPI h_joyGetPosEx(UINT id, LPJOYINFOEX ji) {
    MMRESULT r = o_joyGetPosEx(id, ji);
    if (r != JOYERR_NOERROR || !ji || !p_XInputGetState) return r;
    XINPUT_STATE st;
    // Joystick 0 = first XInput pad. Good enough for a single pad; multiple pads can come later.
    if (id > 3 || p_XInputGetState(id, &st) != ERROR_SUCCESS) return r;
    WORD b = st.Gamepad.wButtons;

    bool race = InRace();
    // D-pad left/right overrides steering (menus).
    if (ji->dwFlags & JOY_RETURNX) {
        if (b & XINPUT_GAMEPAD_DPAD_LEFT) ji->dwXpos = 0;
        else if (b & XINPUT_GAMEPAD_DPAD_RIGHT) ji->dwXpos = 65535;
    }
    if (!(ji->dwFlags & JOY_RETURNY)) return r;
    if (!g_triggers || !race || RaceMenu()) {  // menus: the D-pad, never the triggers
        if (b & XINPUT_GAMEPAD_DPAD_UP) ji->dwYpos = 0;
        else if (b & XINPUT_GAMEPAD_DPAD_DOWN) ji->dwYpos = 65535;
        return r;
    }
    // Y: triggers when either is pressed (throttle / brake), otherwise the D-pad (menus), otherwise centred.
    const BYTE t = XINPUT_GAMEPAD_TRIGGER_THRESHOLD;
    if (st.Gamepad.bLeftTrigger > t || st.Gamepad.bRightTrigger > t)
        ji->dwYpos = TriggersToY(st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger);
    else if (b & XINPUT_GAMEPAD_DPAD_UP) ji->dwYpos = 0;
    else if (b & XINPUT_GAMEPAD_DPAD_DOWN) ji->dwYpos = 65535;
    else ji->dwYpos = 32767;
    if (!g_logged) {
        g_logged = true;
        TFLOG("input: joystick %u Y axis now driven by triggers (XInput pad %u)", id, id);
    }
    return r;
}

} // namespace

void InputInstall(HMODULE exe) {
    wchar_t v[16];
    GetPrivateProfileStringW(L"input", L"triggers", L"1", v, 16, tf::IniPath().c_str());
    g_triggers = v[0] != L'0';
    HMODULE xi = LoadLibraryW(L"xinput1_4.dll");
    if (!xi) xi = LoadLibraryW(L"xinput9_1_0.dll");
    if (xi) p_XInputGetState = reinterpret_cast<XInputGetState_t>(GetProcAddress(xi, "XInputGetState"));
    TFLOG("input: XInput %s, triggers for throttle/brake %s", p_XInputGetState ? "available" : "NOT available",
          g_triggers ? "on" : "off");
    bool ok = HookIat(exe, "WINMM.dll", "joyGetPosEx", reinterpret_cast<void*>(h_joyGetPosEx),
                      reinterpret_cast<void**>(&o_joyGetPosEx));
    TFLOG("hook WINMM.dll!joyGetPosEx: %s", ok ? "ok" : "NOT FOUND");
    if (p_XInputGetState) CloseHandle(CreateThread(nullptr, 0, ButtonThread, nullptr, 0, nullptr));
}

bool InputPadConnected() {
    XINPUT_STATE st;
    return p_XInputGetState && p_XInputGetState(0, &st) == ERROR_SUCCESS;
}
