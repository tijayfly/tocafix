#pragma once
#include <windows.h>

// Gamepad support via XInput. The game reads the joystick through winmm joyGetPosEx (X = steering,
// Y = throttle/brake). We keep X from the pad and rebuild Y from the triggers.
void InputInstall(HMODULE exe);

// True if an XInput pad is connected (pad 0).
bool InputPadConnected();
