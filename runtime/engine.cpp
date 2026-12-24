// Race framerate and draw distance.
//
// Framerate / interpolation: the race simulation was only ever tuned at 30 Hz (0x412b00 measures the frame time
// into 0x4ad080; physics feel wrong when run faster), so the simulation keeps its 30 Hz cadence - set by the
// limiter 0x4662eb at the end of each race frame (0x44a4c6, period from 0x466260(2, 60)) - and we replace that
// limiter with a loop that redraws the scene at the display's refresh rate with every object's transform blended
// between the last two simulation frames. See "Interpolation" below.
//
// Draw distance: 0x48f069(?, near, fogStart, fogEnd, ?, ?) sets up the race projection; fogEnd (0x4f2638,
// 250 units at Very High detail, 100 in rain) is also the far clip. Geometry is transformed and drawn per
// object, so a longer far clip only means more objects - nothing has a fixed scene budget. We scale fog
// start/end by [render] draw_distance (default 2.5).
#include "engine.h"
#include <windows.h>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <initializer_list>
#include "../common/shared.h"
#include "log.h"
#include "patch.h"
#include "iat.h"
#include "txn.h"
#include "emu/emu.h"

namespace {

bool g_interpolate = true;   // keep the 30 Hz simulation, show interpolated frames in between
double g_simHz = 30.0;
float g_drawScale = 2.5f;
LARGE_INTEGER g_freq, g_last;
int g_frames = 0;
volatile LONG g_spinHeld = 0;  // rear sliding force raised (canned spins off)
LARGE_INTEGER g_statT;
int g_unsafeLogged = 0;
long g_restores = 0, g_unsafe = 0;
LONGLONG g_liveTicks = 0;
int g_liveCount = 0, g_pagesMax = 0;
long g_pagesSum = 0;

void Stats(LARGE_INTEGER now, int shown) {
    static int presented = 0;
    presented += shown;
    if (++g_frames == 1) { g_statT = now; presented = 0; }
    else if (now.QuadPart - g_statT.QuadPart > g_freq.QuadPart * 10) {
        double s = double(now.QuadPart - g_statT.QuadPart) / double(g_freq.QuadPart);
        TFLOG("engine: race simulation %.1f Hz, display %.1f fps (interpolated draws: %ld rolled back, %ld kept; %.2f ms each, "
              "%ld pages avg, %d max)", (g_frames - 1) / s, presented / s, g_restores, g_unsafe,
              g_liveCount ? 1000.0 * double(g_liveTicks) / double(g_freq.QuadPart) / g_liveCount : 0.0,
              g_liveCount ? g_pagesSum / g_liveCount : 0L, g_pagesMax);
        if (LONG held = InterlockedExchange(&g_spinHeld, 0)) TFLOG("engine: rear sliding grip raised %ld times", held);
        g_restores = g_unsafe = 0;
        g_liveTicks = 0;
        g_liveCount = 0;
        g_pagesSum = 0;
        g_pagesMax = 0;
        g_frames = 0;
    }
}

// ---------------------------------------------------------------- Interpolation
// The race scene is a tree of frame nodes (root [0x4c3344], created by 0x47ef60; children +4, next sibling +0,
// parent +8). Each node has a 4x4 float local matrix at +0x5c and a world matrix at +0x9c (= local x parent world,
// recomputed by 0x47f110 for nodes flagged dirty at +0x144). The simulation moves cars, wheels and the camera by
// writing these matrices; the 3D views are then drawn by 0x41fac0 (all views, called once per frame from
// 0x41f5a0 at 0x41fa65) from the node tree.
//
// After each real frame (state N, already drawn but not shown: emu holds the presentation while interpolating)
// we snapshot every node and the game's whole data section (0x4ad000-0x635b28), plus emu's device state. Until
// the next simulation step is due we then repeatedly:
//   - write each node's matrices blended between frames N-1 and N (rotation rows re-normalised; nodes that
//     jumped - camera cuts, resets, wheels spinning fast - just use N) and mark every node dirty,
//   - re-show frame N's recorded draws from before and after the 3D views (HUD, overlays) and call 0x41fac0 to
//     draw the 3D views live in between (emu::r::InterpRender),
//   - put back exactly the snapshot (nodes, data section, device state), so the simulation never sees the
//     extra draws.
// The picture runs one simulation frame (33 ms) behind, as with any interpolation.
constexpr uintptr_t kDataLo = 0x4ad000, kDataHi = 0x635b28;
constexpr int kNodeMats = 0x5c, kNodeMatsLen = 0x80, kNodeFlags = 0x138, kNodeFlagsLen = 0x10;
constexpr size_t kMaxNodes = 60000;

struct NodeSnap {
    uint8_t* node;
    float mats[32];          // local (16) + world (16)
    uint8_t flags[kNodeFlagsLen];
    int parent = -1;       // index in the same snapshot
    bool derived = false;  // world == local x parent world in this snapshot
};
std::vector<float> g_applied;  // world matrices written by ApplyBlend, per g_cur index
std::vector<NodeSnap> g_cur, g_prev;
std::unordered_map<uint8_t*, size_t> g_prevIdx;
std::vector<uint8_t> g_dataSave;
std::vector<uint8_t*> g_walk;
int g_nodeWarn = 0;

bool NodeReadable(const uint8_t* p) {
    uintptr_t v = uintptr_t(p);
    if (v < 0x10000 || v >= 0x7FFE0000 || (v & 3)) return false;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    return uintptr_t(mi.BaseAddress) + mi.RegionSize >= v + 0x148;
}

void AddLooseCamera(std::vector<NodeSnap>& out, uint8_t* n) {
    if (!n || !NodeReadable(n) || *reinterpret_cast<int*>(n + 0x18) != 0x3e7) return;
    for (const NodeSnap& s : out)
        if (s.node == n) return;
    NodeSnap s;
    s.node = n;
    memcpy(s.mats, n + kNodeMats, kNodeMatsLen);
    memcpy(s.flags, n + kNodeFlags, kNodeFlagsLen);
    out.push_back(s);
    static int logged = 0;
    if (logged++ < 3) TFLOG("engine: camera %p is outside the scene tree, interpolating it separately", (void*)n);
}

void SnapNodes(std::vector<NodeSnap>& out) {
    out.clear();
    uint8_t* root = *reinterpret_cast<uint8_t**>(0x4c3344);
    if (!root) return;
    g_walk.clear();
    g_walk.push_back(root);
    // Cache the last good region to keep VirtualQuery calls down.
    uintptr_t okLo = 0, okHi = 0;
    while (!g_walk.empty() && out.size() < kMaxNodes) {
        uint8_t* n = g_walk.back();
        g_walk.pop_back();
        uintptr_t v = uintptr_t(n);
        if (!(v >= okLo && v + 0x148 <= okHi)) {
            if (!NodeReadable(n)) {
                if (g_nodeWarn++ < 5) TFLOG("engine: skipping unreadable scene node %p", (void*)n);
                continue;
            }
            MEMORY_BASIC_INFORMATION mi;
            VirtualQuery(n, &mi, sizeof mi);
            okLo = uintptr_t(mi.BaseAddress);
            okHi = okLo + mi.RegionSize;
        }
        NodeSnap s;
        s.node = n;
        memcpy(s.mats, n + kNodeMats, kNodeMatsLen);
        memcpy(s.flags, n + kNodeFlags, kNodeFlagsLen);
        out.push_back(s);
        uint8_t* child = *reinterpret_cast<uint8_t**>(n + 4);
        uint8_t* next = *reinterpret_cast<uint8_t**>(n + 0);
        if (next) g_walk.push_back(next);
        if (child) g_walk.push_back(child);
    }
    // Cameras (type 0x3e7) normally hang off the tree too; make sure they're included even if one isn't.
    for (uintptr_t a = 0x4c31d8; a < 0x4c3258; a += 4) AddLooseCamera(out, *reinterpret_cast<uint8_t**>(a));
    for (uintptr_t a = 0x4c34f0; a < 0x4c3530; a += 4) AddLooseCamera(out, *reinterpret_cast<uint8_t**>(a));
}

void RestoreNodes(const std::vector<NodeSnap>& snap) {
    for (const NodeSnap& s : snap) {
        memcpy(s.node + kNodeMats, s.mats, kNodeMatsLen);
        memcpy(s.node + kNodeFlags, s.flags, kNodeFlagsLen);
    }
}

// Blend two affine row-vector matrices (rotation/scale rows 0-2, translation row 3). False if they're too far apart.
bool LerpMat(const float* A, const float* B, float t, float* out) {
    float dx = B[12] - A[12], dy = B[13] - A[13], dz = B[14] - A[14];
    if (dx * dx + dy * dy + dz * dz > 30.0f * 30.0f) return false;
    float la[3], lb[3];
    for (int r = 0; r < 3; ++r) {
        const float* a = A + r * 4;
        const float* b = B + r * 4;
        la[r] = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        lb[r] = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
        if (la[r] > 1e-6f && lb[r] > 1e-6f) {
            float dot = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (la[r] * lb[r]);
            if (dot < 0.6f) return false;  // turned more than ~53 degrees in one step: don't blend
        }
    }
    for (int i = 0; i < 16; ++i) out[i] = A[i] + (B[i] - A[i]) * t;
    for (int r = 0; r < 3; ++r) {
        float* o = out + r * 4;
        float l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        float want = la[r] + (lb[r] - la[r]) * t;
        if (l > 1e-6f) {
            float k = want / l;
            o[0] *= k; o[1] *= k; o[2] *= k;
        }
    }
    return true;
}

void MatMul(const float* a, const float* b, float* o) {  // o = a x b (row-major)
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            o[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
}

// Work out each node's parent and whether its world matrix is its local one placed in the parent's (true for
// most of the tree; checked rather than assumed). Those nodes get their world matrix rebuilt from the blended
// local and parent matrices, so children stay attached even when their own motion can't be blended (a fast
// spinning wheel just shows its latest angle on a smoothly moving car).
size_t LinkSnapshot(std::vector<NodeSnap>& v) {
    std::unordered_map<uint8_t*, int> idx;
    idx.reserve(v.size() * 2);
    for (size_t i = 0; i < v.size(); ++i) idx[v[i].node] = int(i);
    size_t derived = 0;
    for (NodeSnap& s : v) {
        s.parent = -1;
        s.derived = false;
        auto it = idx.find(*reinterpret_cast<uint8_t**>(s.node + 8));
        if (it == idx.end() || it->second >= int(&s - v.data())) continue;  // parents come first in walk order
        s.parent = it->second;
        float w[16];
        MatMul(s.mats, v[s.parent].mats + 16, w);
        float err = 0, mag = 1;
        for (int i = 0; i < 16; ++i) {
            err = std::max(err, std::fabs(w[i] - s.mats[16 + i]));
            mag = std::max(mag, std::fabs(s.mats[16 + i]));
        }
        if (err <= 1e-3f * mag) { s.derived = true; ++derived; }
    }
    return derived;
}

void ApplyBlend(float t) {
    g_applied.resize(g_cur.size() * 16);
    for (size_t i = 0; i < g_cur.size(); ++i) {
        const NodeSnap& c = g_cur[i];
        const NodeSnap* p = nullptr;
        auto it = g_prevIdx.find(c.node);
        if (it != g_prevIdx.end()) p = &g_prev[it->second];
        float local[16], world[16];
        memcpy(local, c.mats, 64);
        if (p && memcmp(p->mats, c.mats, 64)) LerpMat(p->mats, c.mats, t, local);
        if (c.derived) {
            MatMul(local, &g_applied[size_t(c.parent) * 16], world);
        } else {
            memcpy(world, c.mats + 16, 64);
            if (p && memcmp(p->mats + 16, c.mats + 16, 64)) LerpMat(p->mats + 16, c.mats + 16, t, world);
        }
        memcpy(&g_applied[i * 16], world, 64);
        memcpy(c.node + kNodeMats, local, 64);
        memcpy(c.node + kNodeMats + 64, world, 64);
    }
}

// The extra draws run inside a memory transaction (txn.cpp): every page of game memory they write is copied
// first and put back afterwards, heap and pool bookkeeping included. A few calls have effects outside memory;
// if the draw makes one, the rollback is abandoned for that draw (txn::Keep) and its writes stay.
volatile bool g_inLive = false;
#define TF_KEEP(name) do { if (txn::Active()) txn::Keep(name); } while (0)
using HeapFree_t = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
using HeapReAlloc_t = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
using HeapCreate_t = HANDLE(WINAPI*)(DWORD, SIZE_T, SIZE_T);
using VirtualAlloc_t = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using VirtualFree_t = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
using GlobalFree_t = HGLOBAL(WINAPI*)(HGLOBAL);
using ReadFile_t = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using WriteFile_t = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using OpenFile_t = HFILE(WINAPI*)(LPCSTR, LPOFSTRUCT, UINT);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
HeapFree_t o_HeapFree; HeapReAlloc_t o_HeapReAlloc; HeapCreate_t o_HeapCreate; VirtualAlloc_t o_VirtualAlloc;
VirtualFree_t o_VirtualFree; GlobalFree_t o_GlobalFree; ReadFile_t o_ReadFile; WriteFile_t o_WriteFile;
OpenFile_t o_OpenFile; CreateFileA_t o_CreateFileA;
// Calls the kernel answers by writing into the caller's buffer would fail on a read-only page instead of
// faulting, so during a transaction they write into a local first and the copy is made from user mode.
using QPC_t = BOOL(WINAPI*)(LARGE_INTEGER*);
using GetKeyboardState_t = BOOL(WINAPI*)(PBYTE);
using PeekMessageA_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
using GetMessageA_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
QPC_t o_QPC, o_QPF; GetKeyboardState_t o_GetKeyboardState; PeekMessageA_t o_PeekMessageA; GetMessageA_t o_GetMessageA;
BOOL WINAPI h_QPC(LARGE_INTEGER* p) { LARGE_INTEGER v; BOOL r = o_QPC(&v); if (p) *p = v; return r; }
BOOL WINAPI h_QPF(LARGE_INTEGER* p) { LARGE_INTEGER v; BOOL r = o_QPF(&v); if (p) *p = v; return r; }
BOOL WINAPI h_GetKeyboardState(PBYTE p) { BYTE k[256]; BOOL r = o_GetKeyboardState(k); if (p && r) memcpy(p, k, 256); return r; }
BOOL WINAPI h_PeekMessageA(LPMSG m, HWND h, UINT a, UINT b, UINT f) { MSG v; BOOL r = o_PeekMessageA(&v, h, a, b, f); if (m && r) *m = v; return r; }
BOOL WINAPI h_GetMessageA(LPMSG m, HWND h, UINT a, UINT b) { MSG v; BOOL r = o_GetMessageA(&v, h, a, b); if (m) *m = v; return r; }

BOOL WINAPI h_HeapFree(HANDLE h, DWORD f, LPVOID p) { TF_KEEP("freed heap memory"); return o_HeapFree(h, f, p); }
LPVOID WINAPI h_HeapReAlloc(HANDLE h, DWORD f, LPVOID p, SIZE_T n) { TF_KEEP("resized heap memory"); return o_HeapReAlloc(h, f, p, n); }
HANDLE WINAPI h_HeapCreate(DWORD f, SIZE_T a, SIZE_T b) {
    HANDLE h = o_HeapCreate(f, a, b);
    txn::NoteHeapCreate(h);
    return h;
}
LPVOID WINAPI h_VirtualAlloc(LPVOID p, SIZE_T n, DWORD t, DWORD pr) {
    LPVOID r = o_VirtualAlloc(p, n, t, pr);
    txn::NoteVirtualAlloc(r, n, t);
    return r;
}
BOOL WINAPI h_VirtualFree(LPVOID p, SIZE_T n, DWORD t) {
    TF_KEEP("freed virtual memory");
    txn::NoteVirtualFree(p, t);
    return o_VirtualFree(p, n, t);
}
HGLOBAL WINAPI h_GlobalFree(HGLOBAL h) { TF_KEEP("freed global memory"); return o_GlobalFree(h); }
BOOL WINAPI h_ReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD r, LPOVERLAPPED o) { TF_KEEP("read a file"); return o_ReadFile(h, b, n, r, o); }
BOOL WINAPI h_WriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD r, LPOVERLAPPED o) { TF_KEEP("wrote a file"); return o_WriteFile(h, b, n, r, o); }
HFILE WINAPI h_OpenFile(LPCSTR f, LPOFSTRUCT s, UINT m) { TF_KEEP("opened a file"); return o_OpenFile(f, s, m); }
HANDLE WINAPI h_CreateFileA(LPCSTR f, DWORD a, DWORD sh, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD fl, HANDLE t) {
    TF_KEEP("opened a file");
    return o_CreateFileA(f, a, sh, sa, c, fl, t);
}

long g_liveDraws = 0, g_realDraws = 0, g_frameDraws0 = 0;
int g_drawWarn = 0;
float g_alpha = 0;
txn::Result g_txn;
bool g_txnOk = false;

// Called by emu::r::InterpRender in place of replaying the recorded 3D views.
void FixCarBodies();
bool __cdecl Live3D() {
    if (!txn::HaveUndo()) return false;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    txn::ApplyUndo();  // back to the state just before the frame drew its 3D views
    if (!txn::Begin(0)) { txn::RevertUndo(); return false; }
    ApplyBlend(g_alpha);
    FixCarBodies();
    long tex = emu::r::g_offscreenWrites;
    long draws0 = emu::r::g_drawCount;
    g_inLive = true;
    reinterpret_cast<void(__cdecl*)()>(0x41fac0)();
    g_inLive = false;
    g_liveDraws = emu::r::g_drawCount - draws0;
    if (emu::r::g_offscreenWrites != tex) txn::Keep("uploaded textures");  // surfaces aren't game memory
    g_txn = txn::End();
    txn::RevertUndo();
    g_txnOk = true;
    RestoreNodes(g_cur);  // in case the rollback was abandoned
    emu::r::RestoreD3DState();
    QueryPerformanceCounter(&t1);
    g_liveTicks += t1.QuadPart - t0.QuadPart;
    ++g_liveCount;
    g_pagesSum += g_txn.pages;
    if (g_txn.pages > g_pagesMax) g_pagesMax = g_txn.pages;
    return true;
}

// Replaces the call to 0x41fac0 at 0x41fa65: marks where the 3D views start and end in emu's frame recording.
// The live redraws must start from the game's state as it was just before it drew its 3D views (it queues
// HUD sprites beforehand and empties the queue while drawing, among other things). So while interpolating,
// the rest of the frame from here on is recorded: every page it writes is copied before the write
// (txn record mode), and the live redraws temporarily put those copies back.
long g_recTex = 0;
bool g_recording = false;
int g_recFailLogged = 0;
// Car parts. Each car has a root node (0x4c36c8[car]) moved by the simulation with its parts under it: three
// bodies, high/mid/low detail (0x4c3730/0x4c3258/0x4c33b0[car], created by 0x44d3e0), of which one is switched on
// per view (+0x140), and others. The scene walk 0x47f050 only recomputes a part's world matrix (0x47f110) when it
// or its parent is flagged as just recomputed (+0x128), so a part can keep a stale world matrix - most visibly the
// -32000 "parked" position from before the session placed the car. The lights are drawn by 0x4367a0 from the world
// position of the part at [car record + 0], so they could hang over the track where the car had been, with no car
// under them: "ghost brake lights". Before each 3D draw, keep every part's world matrix equal to its local matrix
// placed in its parent's, as 0x47f110 would.
int g_bodyFixLogged = 0;
long g_bodyFixes = 0;
// World matrix as 0x47f110 builds it from the node's local matrix and its parent's world matrix.
void NodeWorld(uint8_t* n, uint8_t* parent, float* w) {
    const float* pw = reinterpret_cast<const float*>(parent + 0x9c);
    if (*reinterpret_cast<int*>(parent + 0x18) == 0x3e8) memcpy(w, n + 0x5c, 64);
    else if (*reinterpret_cast<int*>(n + 0x134)) memcpy(w, pw, 64);
    else MatMul(reinterpret_cast<const float*>(n + 0x5c), pw, w);
}
void FixSubtree(uint8_t* parent, int car, int depth) {
    if (depth > 8) return;
    for (uint8_t* n = *reinterpret_cast<uint8_t**>(parent + 4); n; n = *reinterpret_cast<uint8_t**>(n)) {
        int kind = *reinterpret_cast<int*>(n + 0x13c);
        if (kind >= 0 && kind <= 4 && *reinterpret_cast<uint8_t**>(n + 8) == parent) {
            float w[16];
            NodeWorld(n, parent, w);
            float* nw = reinterpret_cast<float*>(n + 0x9c);
            float dx = w[12] - nw[12], dy = w[13] - nw[13], dz = w[14] - nw[14];
            float d2 = dx * dx + dy * dy + dz * dz;
            if (memcmp(w, nw, 64)) {
                memcpy(nw, w, 64);
                ++g_bodyFixes;
                if (g_bodyFixLogged < 10 && d2 > 25.0f) {
                    ++g_bodyFixLogged;
                    TFLOG("engine: car %d part (depth %d) was %.0f units from the car - moved back onto it", car, depth, std::sqrt(d2));
                }
            }
        }
        FixSubtree(n, car, depth + 1);
    }
}
void FixCarBodies() {
    int n = *reinterpret_cast<volatile short*>(0x4c5ace);
    for (int c = 0; c < n && c < 32; ++c) {
        uint8_t* root = *reinterpret_cast<uint8_t**>(0x4c36c8 + c * 4);
        if (root) FixSubtree(root, c, 1);
    }
}

void __cdecl Views3DMarked() {
    FixCarBodies();
    emu::r::SetRecordSegment(1);
    if (g_recording) {  // a frame that never reached the limiter: drop it
        txn::Keep("frame not finished");
        txn::EndRecord(nullptr);
        txn::DropUndo();
        g_recording = false;
    }
    if (g_interpolate && emu::r::InterpActive() && !txn::Active()) {
        g_recTex = emu::r::g_offscreenWrites;
        g_recording = txn::Begin(1);
    }
    reinterpret_cast<void(__cdecl*)()>(0x41fac0)();
    emu::r::SetRecordSegment(2);
}

void FinishRecord() {
    if (!g_recording) { txn::DropUndo(); return; }
    g_recording = false;
    const char* why = nullptr;
    bool ok = txn::EndRecord(&why);
    if (ok && emu::r::g_offscreenWrites != g_recTex) { ok = false; why = "uploaded textures"; txn::DropUndo(); }
    if (!ok && g_recFailLogged < 10) {
        ++g_recFailLogged;
        TFLOG("engine: frame %s while drawing - showing it without live redraws", why ? why : "?");
    }
}

// Replaces the race frame limiter (0x4662eb).
void __cdecl RaceFrameEnd() {
    FinishRecord();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG period = LONGLONG(double(g_freq.QuadPart) / g_simHz);
    if (!g_last.QuadPart || now.QuadPart - g_last.QuadPart > period * 4) g_last = now;  // first frame / long stall
    LONGLONG start = g_last.QuadPart, end = start + period;
    bool interp = g_interpolate && emu::g_mode.bpp == 16 && emu::g_primary && emu::g_primary->back;
    bool wasInterp = emu::r::InterpActive();
    emu::r::g_interp = interp;
    emu::r::g_interpStamp = GetTickCount();
    int shown = 0;
    if (interp) {
        // State N. (If we weren't interpolating last frame, this frame was presented normally and has no
        // recording to blend from yet.)
        SnapNodes(g_cur);
        size_t derived = LinkSnapshot(g_cur);
        txn::Refresh();
        emu::r::SaveD3DState();
        g_realDraws = emu::r::g_drawCount - g_frameDraws0;
        bool blend = wasInterp && !g_prev.empty();
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= end && shown) break;
            float a = float(double(now.QuadPart - start) / double(period));
            if (a > 1) a = 1;
            bool ok;
            if (blend && a < 0.98f) {
                g_alpha = a;
                g_txnOk = false;
                ok = emu::r::InterpRender(emu::g_primary, &Live3D);
                if (g_txnOk) {
                    if (g_txn.rolledBack) ++g_restores;
                    else {
                        ++g_unsafe;
                        if (g_unsafeLogged < 10) {
                            ++g_unsafeLogged;
                            TFLOG("engine: interpolated draw %s - kept its changes", g_txn.keptWhy ? g_txn.keptWhy : "?");
                        }
                    }
                    static int detail = 0;
                    if (detail < 6) {
                        ++detail;
                        TFLOG("engine: interpolated draw at %.2f: %ld draw calls (real frame %ld), %d pages written (%d pre-copied), "
                              "%d pages put back to before the 3D views, %s",
                              g_alpha, g_liveDraws, g_realDraws, g_txn.pages, g_txn.hot, txn::UndoPages(),
                              g_txn.rolledBack ? "rolled back" : "kept");
                    }
                    if (g_liveDraws > g_realDraws * 3 + 500 && g_drawWarn < 5) {
                        ++g_drawWarn;
                        TFLOG("engine: interpolated draw issued %ld draw calls (the real frame %ld)", g_liveDraws, g_realDraws);
                    }
                }
            } else {
                ok = emu::r::InterpRender(emu::g_primary, nullptr);  // frame N exactly as drawn
            }
            emu::r::g_interpStamp = GetTickCount();
            if (ok) ++shown;
            else {
                // Nothing recorded to re-show (first frame after a mode change): show the real frame, which
                // the game's flip held back for us, rather than leaving the previous picture on screen.
                if (!shown) { emu::r::PresentDirect(emu::g_primary); ++shown; }
                Sleep(1);
            }
            if (!ok && now.QuadPart >= end) break;
        }
        MSG m;
        if (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        g_prev.swap(g_cur);
        g_prevIdx.clear();
        for (size_t i = 0; i < g_prev.size(); ++i) g_prevIdx[g_prev[i].node] = i;
        static bool logged = false;
        if (!logged && !g_prev.empty()) {
            logged = true;
            TFLOG("engine: interpolating %zu scene nodes (%zu follow their parent), %zu KB of game memory guarded", g_prev.size(),
                  derived, txn::ProtectedBytes() / 1024);
        }
    } else {
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= end) break;
            LONGLONG left = end - now.QuadPart;
            if (left * 1000 / g_freq.QuadPart > 2) Sleep(1);
            else YieldProcessor();
        }
        MSG m;
        if (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        g_prev.clear();
        g_prevIdx.clear();
    }
    emu::r::SetRecordSegment(0);
    g_frameDraws0 = emu::r::g_drawCount;
    g_last.QuadPart = end;
    Stats(now, interp ? shown : 1);
}

// Storm lightning: the game whites out the view with a screen-space grid of white, translucent, untextured
// vertices (96 of them, covering the 640x480 view; alpha carries the flash strength). With flashes off it is
// drawn with a colour that leaves the picture unchanged under its blend mode.
bool g_noFlash = true;
int g_flashLogged = 0;
D3DTLVERTEX g_flashCopy[256];
const void* DrawFilter(emu::Device* d, D3DVERTEXTYPE vt, const void* verts, DWORD nv) {
    bool widen = !g_noFlash && emu::g_wsActive && emu::g_wsK < 0.999f;
    if ((!g_noFlash && !widen) || vt != D3DVT_TLVERTEX || nv < 3 || nv > 256 || !d->rt) return verts;
    if (*reinterpret_cast<volatile int*>(0x52c580) == 0) return verts;  // races only
    if (!d->rs[D3DRENDERSTATE_ALPHABLENDENABLE] || d->rs[D3DRENDERSTATE_TEXTUREHANDLE]) return verts;
    const D3DTLVERTEX* v = static_cast<const D3DTLVERTEX*>(verts);
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (DWORD i = 0; i < nv; ++i) {
        if ((v[i].color & 0xffffff) != 0xffffff) return verts;  // white only
        x0 = std::min(x0, float(v[i].sx)); x1 = std::max(x1, float(v[i].sx));
        y0 = std::min(y0, float(v[i].sy)); y1 = std::max(y1, float(v[i].sy));
    }
    if (x0 > 2 || y0 > 2 || x1 < d->rt->w - 2.0f || y1 < d->rt->h - 2.0f) return verts;  // must cover the view
    if (widen) {
        // Flashes on: the grid covers the 4:3 screen; stretch it across the widescreen view.
        memcpy(g_flashCopy, v, nv * sizeof(D3DTLVERTEX));
        float cx = d->rt->w * 0.5f;
        for (DWORD i = 0; i < nv; ++i) g_flashCopy[i].sx = (float(v[i].sx) - cx) / emu::g_wsK + cx;
        return g_flashCopy;
    }
    DWORD src = d->rs[D3DRENDERSTATE_SRCBLEND], dst = d->rs[D3DRENDERSTATE_DESTBLEND];
    DWORD keep;  // vertex colour that leaves the destination as it is
    if (dst == D3DBLEND_INVSRCALPHA && (src == D3DBLEND_SRCALPHA || src == D3DBLEND_ONE)) keep = 0x00000000;
    else if (dst == D3DBLEND_ONE && (src == D3DBLEND_ONE || src == D3DBLEND_SRCALPHA)) keep = 0x00000000;
    else {
        if (g_flashLogged < 5) { ++g_flashLogged; TFLOG("engine: storm flash with blend %lu/%lu left alone", (unsigned long)src, (unsigned long)dst); }
        return verts;
    }
    memcpy(g_flashCopy, v, nv * sizeof(D3DTLVERTEX));
    for (DWORD i = 0; i < nv; ++i) g_flashCopy[i].color = keep;
    if (g_flashLogged < 3) {
        ++g_flashLogged;
        TFLOG("engine: storm flash removed (%lu vertices, colour %08lx)", (unsigned long)nv, (unsigned long)v[0].color);
    }
    return g_flashCopy;
}

using ProjFn = int(__stdcall*)(int, int, int, int, int, int);
uint8_t* g_tramp = nullptr;

int __stdcall Projection(int a, int nearZ, int fogStart, int fogEnd, int e, int f) {
    static int lastEnd = -1;
    int s0 = fogStart, s1 = fogEnd;
    fogStart = int(fogStart * double(g_drawScale));
    fogEnd = int(fogEnd * double(g_drawScale));
    if (s1 != lastEnd) {
        lastEnd = s1;
        TFLOG("engine: draw distance %.0f -> %.0f (fog start %.0f -> %.0f)", s1 / 65536.0, fogEnd / 65536.0, s0 / 65536.0,
              fogStart / 65536.0);
    }
    return reinterpret_cast<ProjFn>(g_tramp)(a, nearZ, fogStart, fogEnd, e, f);
}

}  // namespace

// Canned spins. The tyre model (0x40db60, per wheel: 0/1 front, 2/3 rear) works out the force each tyre is
// asked for; past its grip limit (esi at 0x40f3c4) the tyre slides and gives its sliding force (ecx) instead.
// On tarmac that's about 1.34x the limit at the front but only about 1.02x at the rear, so as soon as both ends
// slide the front out-grips the rear and the car snaps into a spin at a near-fixed rate. With canned spins OFF,
// the player's sliding rear tyres get the front's sliding/limit ratio, so a slide stays balanced and follows the
// rest of the physics (surface grip, load, tyres leaving the ground). AI cars are unchanged.
bool g_spinReduce = true;
int g_frontRatio = 0;  // the player's front tyres: sliding force / grip limit (16.16), last seen
extern "C" int __cdecl TfSpinSlide(int limit, int wheel, int demand, int slide) {
    int car = *reinterpret_cast<volatile signed char*>(0x4d3500);
    if (car < 0 || car >= 32 || *reinterpret_cast<volatile uintptr_t*>(0x4bde24) != uintptr_t(0x4cd4c0 + car * 0x53c)) return slide;
    if (*reinterpret_cast<volatile int*>(0x4cc280 + car * 0x124) == 0) return slide;  // the AI is driving it
    if (limit <= 0) return slide;
    if (wheel < 2) { g_frontRatio = int(int64_t(slide) * 65536 / limit); return slide; }
    if (!g_spinReduce || g_frontRatio <= 0 || demand <= limit) return slide;
    int matched = int(int64_t(limit) * g_frontRatio >> 16);
    if (matched <= slide) return slide;
    InterlockedIncrement(&g_spinHeld);
    return matched;
}

void InstallSpinPatch() {
    static const uint8_t orig[16] = {0x39, 0xB5, 0x50, 0xFF, 0xFF, 0xFF, 0x7E, 0x08, 0x89, 0x8D, 0x50, 0xFF, 0xFF, 0xFF, 0xEB, 0x1A};
    if (memcmp(reinterpret_cast<void*>(0x40f3c4), orig, 16)) { TFLOG("engine: unexpected code at 0x40f3c4, canned spin option unavailable"); return; }
    uint8_t* st = static_cast<uint8_t*>(VirtualAlloc(nullptr, 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!st) return;
    uint8_t* t = st;
    auto rel = [&](uintptr_t to) { int32_t r = int32_t(to - (uintptr_t(t) + 4)); memcpy(t, &r, 4); t += 4; };
    auto bytes = [&](std::initializer_list<uint8_t> l) { for (uint8_t c : l) *t++ = c; };
    bytes({0x51, 0x50, 0x51});                    // push ecx; push eax; push ecx (sliding force)
    bytes({0xFF, 0xB5, 0x50, 0xFF, 0xFF, 0xFF});  // push [ebp-0xb0] (demand)
    bytes({0x57, 0x56});                          // push edi (wheel); push esi (limit)
    *t++ = 0xE8; rel(uintptr_t(&TfSpinSlide));    // call TfSpinSlide -> sliding force to use
    bytes({0x83, 0xC4, 0x10, 0x89, 0xC2, 0x58, 0x59});  // add esp,16; mov edx,eax; pop eax; pop ecx
    bytes({0x39, 0xB5, 0x50, 0xFF, 0xFF, 0xFF});  // cmp [ebp-0xb0], esi
    bytes({0x7E}); uint8_t* jGrip = t++;          // jle grip
    bytes({0x89, 0x95, 0x50, 0xFF, 0xFF, 0xFF});  // mov [ebp-0xb0], edx (sliding force)
    *t++ = 0xE9; rel(0x40f3ee);
    *jGrip = uint8_t(t - (jGrip + 1));
    *t++ = 0xE9; rel(0x40f3d4);                   // grip: as the game
    uint8_t patch[16];
    memset(patch, 0x90, 16);
    patch[0] = 0xE9;
    int32_t r = int32_t(uintptr_t(st) - (0x40f3c4 + 5));
    memcpy(patch + 1, &r, 4);
    if (PatchBytes(0x40f3c4, patch, 16)) TFLOG("engine: canned spins %s", g_spinReduce ? "off" : "on");
}

void EngineInstall() {
    std::wstring ini = tf::IniPath();
    g_noFlash = GetPrivateProfileIntW(L"render", L"storm_flash", 0, ini.c_str()) == 0;
    g_spinReduce = GetPrivateProfileIntW(L"physics", L"reduce_canned_spins", 1, ini.c_str()) != 0;
    InstallSpinPatch();
    emu::r::g_drawFilter = &DrawFilter;
    QueryPerformanceFrequency(&g_freq);
    g_interpolate = GetPrivateProfileIntW(L"render", L"interpolate", 1, ini.c_str()) != 0;
    if (g_interpolate) {
        // call rel32 at 0x44a4c6 -> RaceFrameEnd
        uint8_t call[5] = {0xE8};
        int32_t rel = int32_t(uintptr_t(&RaceFrameEnd) - (0x44a4c6 + 5));
        memcpy(call + 1, &rel, 4);
        bool ok = PatchBytes(0x44a4c6, call, 5);
        uint8_t call2[5] = {0xE8};
        int32_t rel2 = int32_t(uintptr_t(&Views3DMarked) - (0x41fa65 + 5));
        memcpy(call2 + 1, &rel2, 4);
        static const uint8_t orig2[5] = {0xE8, 0x56, 0x00, 0x00, 0x00};  // call 0x41fac0
        bool ok2 = !memcmp(reinterpret_cast<void*>(0x41fa65), orig2, 5) && PatchBytes(0x41fa65, call2, 5);
        HMODULE exe = GetModuleHandleW(nullptr);
        txn::Install();
        HookIat(exe, "KERNEL32.dll", "QueryPerformanceCounter", reinterpret_cast<void*>(&h_QPC), reinterpret_cast<void**>(&o_QPC));
        HookIat(exe, "KERNEL32.dll", "QueryPerformanceFrequency", reinterpret_cast<void*>(&h_QPF), reinterpret_cast<void**>(&o_QPF));
        HookIat(exe, "USER32.dll", "GetKeyboardState", reinterpret_cast<void*>(&h_GetKeyboardState), reinterpret_cast<void**>(&o_GetKeyboardState));
        HookIat(exe, "USER32.dll", "PeekMessageA", reinterpret_cast<void*>(&h_PeekMessageA), reinterpret_cast<void**>(&o_PeekMessageA));
        HookIat(exe, "USER32.dll", "GetMessageA", reinterpret_cast<void*>(&h_GetMessageA), reinterpret_cast<void**>(&o_GetMessageA));
        HookIat(exe, "KERNEL32.dll", "HeapCreate", reinterpret_cast<void*>(&h_HeapCreate), reinterpret_cast<void**>(&o_HeapCreate));
        HookIat(exe, "KERNEL32.dll", "HeapFree", reinterpret_cast<void*>(&h_HeapFree), reinterpret_cast<void**>(&o_HeapFree));
        HookIat(exe, "KERNEL32.dll", "HeapReAlloc", reinterpret_cast<void*>(&h_HeapReAlloc), reinterpret_cast<void**>(&o_HeapReAlloc));
        HookIat(exe, "KERNEL32.dll", "VirtualAlloc", reinterpret_cast<void*>(&h_VirtualAlloc), reinterpret_cast<void**>(&o_VirtualAlloc));
        HookIat(exe, "KERNEL32.dll", "VirtualFree", reinterpret_cast<void*>(&h_VirtualFree), reinterpret_cast<void**>(&o_VirtualFree));
        HookIat(exe, "KERNEL32.dll", "GlobalFree", reinterpret_cast<void*>(&h_GlobalFree), reinterpret_cast<void**>(&o_GlobalFree));
        HookIat(exe, "KERNEL32.dll", "ReadFile", reinterpret_cast<void*>(&h_ReadFile), reinterpret_cast<void**>(&o_ReadFile));
        HookIat(exe, "KERNEL32.dll", "WriteFile", reinterpret_cast<void*>(&h_WriteFile), reinterpret_cast<void**>(&o_WriteFile));
        HookIat(exe, "KERNEL32.dll", "OpenFile", reinterpret_cast<void*>(&h_OpenFile), reinterpret_cast<void**>(&o_OpenFile));
        HookIat(exe, "KERNEL32.dll", "CreateFileA", reinterpret_cast<void*>(&h_CreateFileA), reinterpret_cast<void**>(&o_CreateFileA));
        TFLOG("engine: race limiter replaced (%s), 3D views marked (%s): 30 Hz simulation, interpolated display",
              ok ? "ok" : "FAILED", ok2 ? "ok" : "FAILED");
        if (!ok2) g_interpolate = false;
    }

    if (GetPrivateProfileIntW(L"render", L"car_lod_max", 1, ini.c_str())) {
        // Car LOD selection 0x427190: the player's car gets the high model only at High/Very High detail
        // (0x427620), other cars by squared distance (< 0x4f263c high, < 0x4f265c mid, else low), and the number of
        // high models is then capped at 0x4f267c (0x427769), demoting the farthest. Always pick the high model and
        // skip the cap.
        static const uint8_t nop2[2] = {0x90, 0x90};
        static const uint8_t skipCap[6] = {0xE9, 0xB8, 0x00, 0x00, 0x00, 0x90};  // jmp 0x427832
        bool ok = !memcmp(reinterpret_cast<void*>(0x427629), "\x74\x10", 2) && !memcmp(reinterpret_cast<void*>(0x42762d), "\x74\x0c", 2) &&
                  !memcmp(reinterpret_cast<void*>(0x42764d), "\x7d\x5a", 2) &&
                  !memcmp(reinterpret_cast<void*>(0x427775), "\x0f\x8e\xb7\x00\x00\x00", 6);
        if (ok) ok = PatchBytes(0x427629, nop2, 2) && PatchBytes(0x42762d, nop2, 2) && PatchBytes(0x42764d, nop2, 2) &&
                     PatchBytes(0x427775, skipCap, 6);
        TFLOG("engine: cars always at full detail (%s)", ok ? "ok" : "FAILED - unexpected code");
    }

    wchar_t v[32] = {};
    GetPrivateProfileStringW(L"render", L"draw_distance", L"2.5", v, 32, ini.c_str());
    g_drawScale = float(_wtof(v));
    if (g_drawScale < 0.5f) g_drawScale = 0.5f;
    if (g_drawScale > 8.0f) g_drawScale = 8.0f;
    if (g_drawScale != 1.0f) {
        // 0x48f069 starts: push ebp / mov ebp,esp / sub esp,0xa8 (9 bytes)
        static const uint8_t prologue[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00};
        if (!memcmp(reinterpret_cast<void*>(0x48f069), prologue, 9)) {
            g_tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            memcpy(g_tramp, prologue, 9);
            g_tramp[9] = 0xE9;
            int32_t rel = int32_t(0x48f069 + 9 - (uintptr_t(g_tramp) + 14));
            memcpy(g_tramp + 10, &rel, 4);
            bool ok = PatchJump(0x48f069, reinterpret_cast<const void*>(&Projection));
            TFLOG("engine: draw distance x%.2f (%s)", g_drawScale, ok ? "ok" : "FAILED");
        } else {
            TFLOG("engine: unexpected bytes at 0x48f069, draw distance left alone");
        }
    }
}

bool EngineStormFlash() { return !g_noFlash; }
void EngineSetStormFlash(bool on) {
    g_noFlash = !on;
    WritePrivateProfileStringW(L"render", L"storm_flash", on ? L"1" : L"0", tf::IniPath().c_str());
    TFLOG("engine: storm flashes %s", on ? "on" : "off");
}

bool EngineSpinReduce() { return g_spinReduce; }
void EngineSetSpinReduce(bool on) {
    g_spinReduce = on;
    WritePrivateProfileStringW(L"physics", L"reduce_canned_spins", on ? L"1" : L"0", tf::IniPath().c_str());
    TFLOG("engine: canned spins %s", on ? "off" : "on");
}

bool EngineTexFilter() { return emu::g_cfg.texFilter; }
void EngineSetTexFilter(bool on) {
    emu::g_cfg.texFilter = on;
    WritePrivateProfileStringW(L"render", L"texture_filter", on ? L"1" : L"0", tf::IniPath().c_str());
    TFLOG("engine: texture filtering %s", on ? "on" : "off");
}
