// Hor+ widescreen for TOCA's own software 3D pipeline.
//
// The game transforms and clips most race geometry itself:
//   - 0x47a3d0 copies the camera clip matrix to 0x4b9640 and builds the combined matrix 0x5622a8 from it;
//     every per-object combine (0x488b39 etc.) re-reads 0x4b9640. Clip-space x is column 0 of that matrix,
//     and the clip test is |x| <= w.
//   - 0x48f4e3 (from the viewport setup) derives the screen projection: half width 0x5ba9b0, half height
//     0x5ba9b4, x/y offsets 0x5b655c / 0x5b6560. Screen x = x/w * halfW + halfW + xoff.
// For Hor+ we scale column 0 by k = (4/3) / aspect so more of the world fits inside |x| <= w, and divide halfW
// by k (keeping the centre) so the pixel scale is unchanged. The renderer maps the resulting virtual x range
// (wider than 640) onto the full-width GPU layer.
#include "widescreen.h"
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "../common/shared.h"
#include "emu/emu.h"
#include "log.h"
#include "patch.h"

namespace emu {
bool g_wsActive = false;
float g_wsK = 1.0f;
}

namespace {

bool g_enabled = true;
float g_k = 1.0f;  // (4/3) / display aspect

float& F(uintptr_t a) { return *reinterpret_cast<float*>(a); }

// Whether the projection currently in 0x4b9640 has been widened. 0x47a3d0 copies a fresh one in whenever the
// camera's projection changes (ScaleCamera then widens it if widescreen is on). When widescreen switches on or
// off between two copies (at race load the viewport is set after the projection, and the pre-race camera
// never sets the projection again) the copy in place is widened or narrowed here.
bool g_camWide = false;
void FixCameraCopy() {
    if (emu::g_wsActive == g_camWide) return;
    float f = emu::g_wsActive ? g_k : 1.0f / g_k;
    for (int r = 0; r < 4; ++r) F(0x4b9640 + r * 16) *= f;
    g_camWide = emu::g_wsActive;
}

// Replacement for 0x48f4e3(short* vp): vp = {x, y, w, h}.
void __stdcall SetProjection(const short* vp) {
    float halfW = vp[2] / 2.0f, halfH = vp[3] / 2.0f;
    float x = vp[0], y = vp[1];
    bool ws = g_enabled && g_k < 0.999f && emu::g_mode.bpp == 16 && DWORD(vp[2]) == emu::g_mode.w;
    if (ws) {
        float wideHalf = halfW / g_k;
        x += halfW - wideHalf;  // keep the centre where it was
        halfW = wideHalf;
    }
    bool changed = ws != emu::g_wsActive;
    if (changed) TFLOG("widescreen: %s (viewport %dx%d)", ws ? "ON" : "off", vp[2], vp[3]);
    emu::g_wsActive = ws;
    // The camera projection may have been copied before this switch (at race load the game sets the
    // projection, then the viewport, and the pre-race camera never sets it again): redo the copy now, or
    // the scene is stretched until the next projection change.
    if (changed) FixCameraCopy();
    F(0x5ba9b0) = halfW;
    F(0x5ba9b4) = halfH;
    F(0x5b655c) = x;
    F(0x5b6560) = y;
}

// Called from 0x47a3e5, right after the camera matrix has been copied to 0x4b9640.
extern "C" void __cdecl ScaleCamera(const uint8_t*) {
    g_camWide = emu::g_wsActive;
    if (!emu::g_wsActive) return;
    for (int r = 0; r < 4; ++r) F(0x4b9640 + r * 16) *= g_k;
}

}  // namespace

void WidescreenInstall() {
    g_enabled = GetPrivateProfileIntW(L"render", L"widescreen", 1, tf::IniPath().c_str()) != 0;
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    float aspect = (sw > 0 && sh > 0) ? float(sw) / float(sh) : 4.0f / 3.0f;
    g_k = aspect > 4.0f / 3.0f ? (4.0f / 3.0f) / aspect : 1.0f;
    emu::g_wsK = g_k;
    TFLOG("widescreen: %s, display %dx%d, k=%.4f", g_enabled ? "enabled" : "disabled", sw, sh, g_k);

    PatchJump(0x48f4e3, reinterpret_cast<const void*>(&SetProjection));

    // Stub: pushad; pushfd; push esi; call ScaleCamera; add esp, 4; popfd; popad; mov esi, 0x5622a8; ret
    static uint8_t* stub = nullptr;
    if (!stub) stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return;
    uint8_t* t = stub;
    *t++ = 0x60;
    *t++ = 0x9C;
    *t++ = 0x56;
    *t++ = 0xE8;
    int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&ScaleCamera) - (reinterpret_cast<uintptr_t>(t) + 4));
    memcpy(t, &rel, 4);
    t += 4;
    *t++ = 0x83; *t++ = 0xC4; *t++ = 0x04;
    *t++ = 0x9D;
    *t++ = 0x61;
    *t++ = 0xBE;
    uint32_t imm = 0x5622a8;
    memcpy(t, &imm, 4);
    t += 4;
    *t++ = 0xC3;
    // At 0x47a3e5: "mov esi, 0x5622a8" (5 bytes) -> "call stub"
    uint8_t call[5] = {0xE8};
    int32_t r2 = int32_t(reinterpret_cast<uintptr_t>(stub) - (0x47a3e5 + 5));
    memcpy(call + 1, &r2, 4);
    const uint8_t expect[5] = {0xBE, 0xA8, 0x22, 0x56, 0x00};
    if (memcmp(reinterpret_cast<void*>(0x47a3e5), expect, 5) == 0) {
        PatchBytes(0x47a3e5, call, 5);
        TFLOG("widescreen: camera hook installed");
    } else {
        TFLOG("widescreen: unexpected bytes at 0x47a3e5, camera hook skipped");
    }
}
