#include "comtrace.h"
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "log.h"

#ifdef _MSC_VER
#include <intrin.h>
#define CT_RET() ((uintptr_t)_ReturnAddress())
#else
#define CT_RET() ((uintptr_t)__builtin_return_address(0))
#endif

namespace {

// ---------------------------------------------------------------- interface tables
enum Kind { DD1, DD2, SURF1, SURF2, SURF3, D3D1, D3D2, DEV2, VP2, TEX1, TEX2, MAT1, MAT2, LIGHT, PAL, CLIP, KIND_COUNT };

const char* const kDD[] = {"QueryInterface", "AddRef", "Release", "Compact", "CreateClipper", "CreatePalette", "CreateSurface",
    "DuplicateSurface", "EnumDisplayModes", "EnumSurfaces", "FlipToGDISurface", "GetCaps", "GetDisplayMode", "GetFourCCCodes",
    "GetGDISurface", "GetMonitorFrequency", "GetScanLine", "GetVerticalBlankStatus", "Initialize", "RestoreDisplayMode",
    "SetCooperativeLevel", "SetDisplayMode", "WaitForVerticalBlank", "GetAvailableVidMem"};
const char* const kSurf[] = {"QueryInterface", "AddRef", "Release", "AddAttachedSurface", "AddOverlayDirtyRect", "Blt", "BltBatch",
    "BltFast", "DeleteAttachedSurface", "EnumAttachedSurfaces", "EnumOverlayZOrders", "Flip", "GetAttachedSurface", "GetBltStatus",
    "GetCaps", "GetClipper", "GetColorKey", "GetDC", "GetFlipStatus", "GetOverlayPosition", "GetPalette", "GetPixelFormat",
    "GetSurfaceDesc", "Initialize", "IsLost", "Lock", "ReleaseDC", "Restore", "SetClipper", "SetColorKey", "SetOverlayPosition",
    "SetPalette", "Unlock", "UpdateOverlay", "UpdateOverlayDisplay", "UpdateOverlayZOrder", "GetDDInterface", "PageLock",
    "PageUnlock", "SetSurfaceDesc"};
const char* const kD3D1[] = {"QueryInterface", "AddRef", "Release", "Initialize", "EnumDevices", "CreateLight", "CreateMaterial",
    "CreateViewport", "FindDevice"};
const char* const kD3D2[] = {"QueryInterface", "AddRef", "Release", "EnumDevices", "CreateLight", "CreateMaterial", "CreateViewport",
    "FindDevice", "CreateDevice"};
const char* const kDev2[] = {"QueryInterface", "AddRef", "Release", "GetCaps", "SwapTextureHandles", "GetStats", "AddViewport",
    "DeleteViewport", "NextViewport", "EnumTextureFormats", "BeginScene", "EndScene", "GetDirect3D", "SetCurrentViewport",
    "GetCurrentViewport", "SetRenderTarget", "GetRenderTarget", "Begin", "BeginIndexed", "Vertex", "Index", "End", "GetRenderState",
    "SetRenderState", "GetLightState", "SetLightState", "SetTransform", "GetTransform", "MultiplyTransform", "DrawPrimitive",
    "DrawIndexedPrimitive", "SetClipStatus", "GetClipStatus"};
const char* const kVp[] = {"QueryInterface", "AddRef", "Release", "Initialize", "GetViewport", "SetViewport", "TransformVertices",
    "LightElements", "SetBackground", "GetBackground", "SetBackgroundDepth", "GetBackgroundDepth", "Clear", "AddLight", "DeleteLight",
    "NextLight", "GetViewport2", "SetViewport2"};
const char* const kTex1[] = {"QueryInterface", "AddRef", "Release", "Initialize", "GetHandle", "PaletteChanged", "Load", "Unload"};
const char* const kTex2[] = {"QueryInterface", "AddRef", "Release", "GetHandle", "PaletteChanged", "Load"};
const char* const kMat1[] = {"QueryInterface", "AddRef", "Release", "Initialize", "SetMaterial", "GetMaterial", "GetHandle", "Reserve",
    "Unreserve"};
const char* const kMat2[] = {"QueryInterface", "AddRef", "Release", "SetMaterial", "GetMaterial", "GetHandle"};
const char* const kLight[] = {"QueryInterface", "AddRef", "Release", "Initialize", "SetLight", "GetLight"};
const char* const kPal[] = {"QueryInterface", "AddRef", "Release", "GetCaps", "GetEntries", "Initialize", "SetEntries"};
const char* const kClip[] = {"QueryInterface", "AddRef", "Release", "GetClipList", "GetHWnd", "Initialize", "IsClipListChanged",
    "SetClipList", "SetHWnd"};

struct KindInfo { const char* name; const char* const* methods; int count; };
const KindInfo kKinds[KIND_COUNT] = {
    {"DD", kDD, 23}, {"DD2", kDD, 24}, {"Surf", kSurf, 36}, {"Surf2", kSurf, 39}, {"Surf3", kSurf, 40},
    {"D3D", kD3D1, 9}, {"D3D2", kD3D2, 9}, {"Dev2", kDev2, 33}, {"Vp2", kVp, 18}, {"Tex", kTex1, 8}, {"Tex2", kTex2, 6},
    {"Mat", kMat1, 9}, {"Mat2", kMat2, 6}, {"Light", kLight, 6}, {"Pal", kPal, 7}, {"Clip", kClip, 9},
};

// ---------------------------------------------------------------- proxies
struct Proxy { void** vtbl; void* real; Kind kind; };

CRITICAL_SECTION g_cs;
bool g_init = false;
struct Lock_ { Lock_() { EnterCriticalSection(&g_cs); } ~Lock_() { LeaveCriticalSection(&g_cs); } };

std::map<std::pair<void*, int>, Proxy*> g_byReal;
std::set<void*> g_proxies;
void** g_vt[KIND_COUNT];
std::map<void*, std::string> g_tags;
int g_n = 0;

bool IsProxy(void* p) { Lock_ l; return p && g_proxies.count(p) != 0; }
void* Real(void* self) { return static_cast<Proxy*>(self)->real; }
Kind KindOf(void* self) { return static_cast<Proxy*>(self)->kind; }
template <typename F> F RealFn(void* self, int slot) { return reinterpret_cast<F>((*reinterpret_cast<void***>(Real(self)))[slot]); }
void* Unwrap(void* p) { return IsProxy(p) ? Real(p) : p; }

void** VtFor(Kind k);

void* Wrap(void* real, Kind k, const std::string& tag = "") {
    if (!real) return nullptr;
    if (IsProxy(real)) return real;
    void** vt = VtFor(k);
    Lock_ l;
    auto key = std::make_pair(real, (int)k);
    auto it = g_byReal.find(key);
    if (it != g_byReal.end()) return it->second;
    auto* p = new Proxy{vt, real, k};
    g_byReal[key] = p;
    g_proxies.insert(p);
    char b[32];
    snprintf(b, sizeof b, "%s#%d", kKinds[k].name, ++g_n);
    g_tags[p] = tag.empty() ? std::string(b) : tag + "=" + b;
    return p;
}

std::string Tag(void* p) {
    if (!p) return "null";
    Lock_ l;
    auto it = g_tags.find(p);
    if (it != g_tags.end()) return it->second;
    char b[24];
    snprintf(b, sizeof b, "%p", p);
    return b;
}

std::string RectStr(const RECT* r) {
    if (!r) return "";
    return "[" + std::to_string(r->left) + "," + std::to_string(r->top) + "," + std::to_string(r->right) + "," + std::to_string(r->bottom) + "]";
}

std::string DescStr(const DDSURFACEDESC* d) {
    char b[256];
    const DDPIXELFORMAT& pf = d->ddpfPixelFormat;
    snprintf(b, sizeof b, "flags=%lx caps=%lx %lux%lu pitch=%ld back=%lu zbits=%lu ck=%lx pf{flags=%lx bpp=%lu r=%lx g=%lx b=%lx a=%lx}",
             (unsigned long)d->dwFlags, (unsigned long)d->ddsCaps.dwCaps, (unsigned long)d->dwWidth, (unsigned long)d->dwHeight,
             (long)d->lPitch, (unsigned long)d->dwBackBufferCount, (unsigned long)d->dwZBufferBitDepth,
             (unsigned long)d->ddckCKSrcBlt.dwColorSpaceLowValue, (unsigned long)pf.dwFlags, (unsigned long)pf.dwRGBBitCount,
             (unsigned long)pf.dwRBitMask, (unsigned long)pf.dwGBitMask, (unsigned long)pf.dwBBitMask, (unsigned long)pf.dwRGBAlphaBitMask);
    return b;
}

std::string GuidStr(const GUID& g) {
    char b[48];
    snprintf(b, sizeof b, "%08lx-%04x-%04x", (unsigned long)g.Data1, g.Data2, g.Data3);
    return b;
}

std::string Hex(DWORD v) { char b[16]; snprintf(b, sizeof b, "%lx", (unsigned long)v); return b; }

std::set<std::string> g_seen;
bool Once(const std::string& key) { Lock_ l; return g_seen.insert(key).second; }

bool KindForIid(const GUID& g, Kind& k) {
    switch (g.Data1) {
    case 0x6C14DB80: k = DD1; return true;
    case 0xB3A6F3E0: k = DD2; return true;
    case 0x6C14DB81: k = SURF1; return true;
    case 0x57805885: k = SURF2; return true;
    case 0xDA044E00: k = SURF3; return true;
    case 0x3BBA0080: k = D3D1; return true;
    case 0x6AAE1EC1: k = D3D2; return true;
    case 0x2CDCD9E0: k = TEX1; return true;
    case 0x93281502: k = TEX2; return true;
    case 0x93281501: k = DEV2; return true;
    case 0x93281500: case 0x4417C146: k = VP2; return true;
    case 0x93281503: k = MAT2; return true;
    case 0x4417C144: k = MAT1; return true;
    case 0x4417C142: k = LIGHT; return true;
    }
    return false;
}

volatile LONG g_typedCalls[KIND_COUNT][48];
void Count(void* self, int slot) { InterlockedIncrement(&g_typedCalls[KindOf(self)][slot]); }
std::string Key(void* self, int s) { return std::to_string(KindOf(self)) + "/" + std::to_string(s); }

// ---------------------------------------------------------------- typed methods
using HR = HRESULT;

HR WINAPI t_QI(void* self, REFIID riid, void** out) {
    Count(self, 0);
    HR hr = RealFn<HR(WINAPI*)(void*, REFIID, void**)>(self, 0)(Real(self), riid, out);
    Kind k = DD1;
    bool known = KindForIid(riid, k);
    if (SUCCEEDED(hr) && out && *out && known) *out = Wrap(*out, k, Tag(self) + "/" + kKinds[k].name);
    if (Once("QI" + Tag(self) + GuidStr(riid)))
        TFLOG("QI %s {%s} %s hr=%08lx -> %s (from %08lx)", Tag(self).c_str(), GuidStr(riid).c_str(), known ? kKinds[k].name : "UNKNOWN",
              (unsigned long)hr, (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-", (unsigned long)CT_RET());
    return hr;
}

HR WINAPI t_CreateSurface(void* self, DDSURFACEDESC* d, void** out, IUnknown* outer) {
    Count(self, 6);
    HR hr = RealFn<HR(WINAPI*)(void*, DDSURFACEDESC*, void**, IUnknown*)>(self, 6)(Real(self), d, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        char b[48];
        snprintf(b, sizeof b, "S(%lx,%lux%lu)", d ? (unsigned long)d->ddsCaps.dwCaps : 0ul, d ? (unsigned long)d->dwWidth : 0ul,
                 d ? (unsigned long)d->dwHeight : 0ul);
        *out = Wrap(*out, SURF1, b);
    }
    TFLOG("CreateSurface %s hr=%08lx -> %s (from %08lx)", d ? DescStr(d).c_str() : "-", (unsigned long)hr,
          (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-", (unsigned long)CT_RET());
    return hr;
}

HR WINAPI t_CreatePalette(void* self, DWORD f, PALETTEENTRY* e, void** out, IUnknown* outer) {
    Count(self, 5);
    HR hr = RealFn<HR(WINAPI*)(void*, DWORD, PALETTEENTRY*, void**, IUnknown*)>(self, 5)(Real(self), f, e, out, outer);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, PAL);
    if (Once("CP" + Hex(f))) TFLOG("CreatePalette flags=%lx hr=%08lx (from %08lx)", (unsigned long)f, (unsigned long)hr, (unsigned long)CT_RET());
    return hr;
}

HR WINAPI t_CreateClipper(void* self, DWORD f, void** out, IUnknown* outer) {
    Count(self, 4);
    HR hr = RealFn<HR(WINAPI*)(void*, DWORD, void**, IUnknown*)>(self, 4)(Real(self), f, out, outer);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, CLIP);
    TFLOG("CreateClipper hr=%08lx -> %s", (unsigned long)hr, (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-");
    return hr;
}

template <int S> HR WINAPI t_In(void* self, void* a) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void*)>(self, S)(Real(self), Unwrap(a));
    if (Once("T" + Key(self, S) + Tag(a)))
        TFLOG("%s::%s(%s) hr=%08lx (from %08lx)", Tag(self).c_str(), kKinds[KindOf(self)].methods[S], Tag(a).c_str(), (unsigned long)hr,
              (unsigned long)CT_RET());
    return hr;
}
template <int S> HR WINAPI t_InD(void* self, void* a, DWORD d) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void*, DWORD)>(self, S)(Real(self), Unwrap(a), d);
    if (Once("T" + Key(self, S) + Tag(a) + Hex(d)))
        TFLOG("%s::%s(%s, %lx) hr=%08lx (from %08lx)", Tag(self).c_str(), kKinds[KindOf(self)].methods[S], Tag(a).c_str(), (unsigned long)d,
              (unsigned long)hr, (unsigned long)CT_RET());
    return hr;
}
template <int S> HR WINAPI t_DIn(void* self, DWORD d, void* a) {
    Count(self, S);
    return RealFn<HR(WINAPI*)(void*, DWORD, void*)>(self, S)(Real(self), d, Unwrap(a));
}
template <int S> HR WINAPI t_InIn(void* self, void* a, void* b) {
    Count(self, S);
    return RealFn<HR(WINAPI*)(void*, void*, void*)>(self, S)(Real(self), Unwrap(a), Unwrap(b));
}
template <int S, Kind K> HR WINAPI t_Out(void* self, void** out) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void**)>(self, S)(Real(self), out);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, K);
    if (Once("O" + Key(self, S)))
        TFLOG("%s::%s hr=%08lx -> %s", Tag(self).c_str(), kKinds[KindOf(self)].methods[S], (unsigned long)hr,
              (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-");
    return hr;
}
template <int S, Kind K> HR WINAPI t_OutOuter(void* self, void** out, IUnknown* outer) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void**, IUnknown*)>(self, S)(Real(self), out, outer);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, K);
    if (Once("O" + Key(self, S)))
        TFLOG("%s::%s hr=%08lx -> %s", Tag(self).c_str(), kKinds[KindOf(self)].methods[S], (unsigned long)hr,
              (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-");
    return hr;
}
template <int S, Kind K> HR WINAPI t_OutP(void* self, void** out, void* p) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void**, void*)>(self, S)(Real(self), out, p);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, K);
    return hr;
}
template <int S, Kind K> HR WINAPI t_InOut(void* self, void* a, void** out) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void*, void**)>(self, S)(Real(self), Unwrap(a), out);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, K);
    return hr;
}
template <int S, Kind K> HR WINAPI t_InOutD(void* self, void* a, void** out, DWORD d) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void*, void**, DWORD)>(self, S)(Real(self), Unwrap(a), out, d);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, K);
    return hr;
}
template <int S> HR WINAPI t_GetHandle(void* self, void* dev, DWORD* h) {
    Count(self, S);
    HR hr = RealFn<HR(WINAPI*)(void*, void*, DWORD*)>(self, S)(Real(self), Unwrap(dev), h);
    if (Once("GH" + Key(self, S)))
        TFLOG("%s::GetHandle hr=%08lx -> %lx (from %08lx)", Tag(self).c_str(), (unsigned long)hr, h ? (unsigned long)*h : 0ul, (unsigned long)CT_RET());
    return hr;
}

HR WINAPI t_Blt(void* self, RECT* dr, void* src, RECT* sr, DWORD flags, DDBLTFX* fx) {
    Count(self, 5);
    HR hr = RealFn<HR(WINAPI*)(void*, RECT*, void*, RECT*, DWORD, DDBLTFX*)>(self, 5)(Real(self), dr, Unwrap(src), sr, flags, fx);
    uintptr_t ret = CT_RET();
    if (Once("BLT" + Tag(self) + Tag(src) + Hex(flags) + Hex(ret)))
        TFLOG("Blt %s%s <- %s%s flags=%lx fill=%lx hr=%08lx (from %08lx)", Tag(self).c_str(), RectStr(dr).c_str(), Tag(src).c_str(),
              RectStr(sr).c_str(), (unsigned long)flags, fx ? (unsigned long)fx->dwFillColor : 0ul, (unsigned long)hr, (unsigned long)ret);
    return hr;
}
HR WINAPI t_BltFast(void* self, DWORD x, DWORD y, void* src, RECT* r, DWORD trans) {
    Count(self, 7);
    HR hr = RealFn<HR(WINAPI*)(void*, DWORD, DWORD, void*, RECT*, DWORD)>(self, 7)(Real(self), x, y, Unwrap(src), r, trans);
    uintptr_t ret = CT_RET();
    if (Once("BF" + Tag(self) + Tag(src) + Hex(trans) + Hex(ret)))
        TFLOG("BltFast %s @%lu,%lu <- %s%s trans=%lx hr=%08lx (from %08lx)", Tag(self).c_str(), (unsigned long)x, (unsigned long)y,
              Tag(src).c_str(), RectStr(r).c_str(), (unsigned long)trans, (unsigned long)hr, (unsigned long)ret);
    return hr;
}
HR WINAPI t_Flip(void* self, void* target, DWORD flags) {
    Count(self, 11);
    HR hr = RealFn<HR(WINAPI*)(void*, void*, DWORD)>(self, 11)(Real(self), Unwrap(target), flags);
    if (Once("FLIP" + Tag(self) + Hex(flags)))
        TFLOG("Flip %s target=%s flags=%lx hr=%08lx (from %08lx)", Tag(self).c_str(), Tag(target).c_str(), (unsigned long)flags,
              (unsigned long)hr, (unsigned long)CT_RET());
    return hr;
}
HR WINAPI t_GetAttached(void* self, DDSCAPS* caps, void** out) {
    Count(self, 12);
    HR hr = RealFn<HR(WINAPI*)(void*, DDSCAPS*, void**)>(self, 12)(Real(self), caps, out);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, KindOf(self), Tag(self) + ".attached(" + Hex(caps ? caps->dwCaps : 0) + ")");
    TFLOG("GetAttachedSurface %s caps=%lx hr=%08lx -> %s (from %08lx)", Tag(self).c_str(), caps ? (unsigned long)caps->dwCaps : 0ul,
          (unsigned long)hr, (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-", (unsigned long)CT_RET());
    return hr;
}
struct EnumAttCtx { LPDDENUMSURFACESCALLBACK cb; void* user; Kind k; };
HR WINAPI EnumAttThunk(IDirectDrawSurface* s, DDSURFACEDESC* d, void* ctx) {
    auto* c = static_cast<EnumAttCtx*>(ctx);
    return c->cb(static_cast<IDirectDrawSurface*>(Wrap(s, c->k)), d, c->user);
}
HR WINAPI t_EnumAttached(void* self, void* user, LPDDENUMSURFACESCALLBACK cb) {
    Count(self, 9);
    EnumAttCtx c = {cb, user, KindOf(self)};
    TFLOG("EnumAttachedSurfaces %s (from %08lx)", Tag(self).c_str(), (unsigned long)CT_RET());
    return RealFn<HR(WINAPI*)(void*, void*, LPDDENUMSURFACESCALLBACK)>(self, 9)(Real(self), &c, EnumAttThunk);
}
HR WINAPI t_GetSurfaceDesc(void* self, DDSURFACEDESC* d) {
    Count(self, 22);
    HR hr = RealFn<HR(WINAPI*)(void*, DDSURFACEDESC*)>(self, 22)(Real(self), d);
    uintptr_t ret = CT_RET();
    if (SUCCEEDED(hr) && d && Once("GSD" + Tag(self) + Hex(ret)))
        TFLOG("GetSurfaceDesc %s -> %s (from %08lx)", Tag(self).c_str(), DescStr(d).c_str(), (unsigned long)ret);
    return hr;
}
HR WINAPI t_Lock(void* self, RECT* r, DDSURFACEDESC* d, DWORD flags, HANDLE ev) {
    Count(self, 25);
    HR hr = RealFn<HR(WINAPI*)(void*, RECT*, DDSURFACEDESC*, DWORD, HANDLE)>(self, 25)(Real(self), r, d, flags, ev);
    uintptr_t ret = CT_RET();
    if (Once("LOCK" + Tag(self) + Hex(flags) + Hex(ret) + (r ? "r" : "")))
        TFLOG("Lock %s rect=%s flags=%lx hr=%08lx %s (from %08lx)", Tag(self).c_str(), r ? RectStr(r).c_str() : "all", (unsigned long)flags,
              (unsigned long)hr, (SUCCEEDED(hr) && d) ? DescStr(d).c_str() : "", (unsigned long)ret);
    return hr;
}

struct EnumDevCtx { LPD3DENUMDEVICESCALLBACK cb; void* user; };
HR WINAPI EnumDevThunk(GUID* g, LPSTR desc, LPSTR name, D3DDEVICEDESC* hw, D3DDEVICEDESC* sw, void* ctx) {
    auto* c = static_cast<EnumDevCtx*>(ctx);
    HR r = c->cb(g, desc, name, hw, sw, c->user);
    if (Once("ED" + std::string(name ? name : "")))
        TFLOG("  EnumDevices: {%s} \"%s\" hw.colormodel=%lx hw.flags=%lx hw.devcaps=%lx hw.zdepth=%lx hw.renderdepth=%lx size=%lu -> %s",
              g ? GuidStr(*g).c_str() : "-", name ? name : "", hw ? (unsigned long)hw->dcmColorModel : 0ul, hw ? (unsigned long)hw->dwFlags : 0ul,
              hw ? (unsigned long)hw->dwDevCaps : 0ul, hw ? (unsigned long)hw->dwDeviceZBufferBitDepth : 0ul,
              hw ? (unsigned long)hw->dwDeviceRenderBitDepth : 0ul, hw ? (unsigned long)hw->dwSize : 0ul, r == D3DENUMRET_OK ? "continue" : "stop");
    return r;
}
template <int S> HR WINAPI t_EnumDevices(void* self, LPD3DENUMDEVICESCALLBACK cb, void* user) {
    Count(self, S);
    EnumDevCtx c = {cb, user};
    return RealFn<HR(WINAPI*)(void*, LPD3DENUMDEVICESCALLBACK, void*)>(self, S)(Real(self), EnumDevThunk, &c);
}
HR WINAPI t_CreateDevice(void* self, REFCLSID g, void* surf, void** out) {
    Count(self, 8);
    HR hr = RealFn<HR(WINAPI*)(void*, REFCLSID, void*, void**)>(self, 8)(Real(self), g, Unwrap(surf), out);
    if (SUCCEEDED(hr) && out) *out = Wrap(*out, DEV2, "DEV");
    TFLOG("D3D2::CreateDevice {%s} target=%s hr=%08lx -> %s (from %08lx)", GuidStr(g).c_str(), Tag(surf).c_str(), (unsigned long)hr,
          (SUCCEEDED(hr) && out) ? Tag(*out).c_str() : "-", (unsigned long)CT_RET());
    return hr;
}
struct EnumTexCtx { LPD3DENUMTEXTUREFORMATSCALLBACK cb; void* user; };
HR WINAPI EnumTexThunk(DDSURFACEDESC* d, void* ctx) {
    auto* c = static_cast<EnumTexCtx*>(ctx);
    HR r = c->cb(d, c->user);
    TFLOG("  EnumTextureFormats: %s -> %s", DescStr(d).c_str(), r == DDENUMRET_OK ? "continue" : "stop");
    return r;
}
HR WINAPI t_EnumTexFormats(void* self, LPD3DENUMTEXTUREFORMATSCALLBACK cb, void* user) {
    Count(self, 9);
    EnumTexCtx c = {cb, user};
    HR hr = RealFn<HR(WINAPI*)(void*, LPD3DENUMTEXTUREFORMATSCALLBACK, void*)>(self, 9)(Real(self), EnumTexThunk, &c);
    TFLOG("Dev2::EnumTextureFormats hr=%08lx (from %08lx)", (unsigned long)hr, (unsigned long)CT_RET());
    return hr;
}

void* Typed(Kind k, int s) {
    switch (k) {
    case DD1: case DD2:
        switch (s) {
        case 0: return (void*)t_QI;
        case 4: return (void*)t_CreateClipper;
        case 5: return (void*)t_CreatePalette;
        case 6: return (void*)t_CreateSurface;
        case 7: return (void*)t_InOut<7, SURF1>;     // DuplicateSurface
        case 14: return (void*)t_Out<14, SURF1>;     // GetGDISurface
        }
        break;
    case SURF1: case SURF2: case SURF3:
        switch (s) {
        case 0: return (void*)t_QI;
        case 3: return (void*)t_In<3>;               // AddAttachedSurface
        case 5: return (void*)t_Blt;
        case 7: return (void*)t_BltFast;
        case 8: return (void*)t_DIn<8>;              // DeleteAttachedSurface
        case 9: return (void*)t_EnumAttached;
        case 11: return (void*)t_Flip;
        case 12: return (void*)t_GetAttached;
        case 15: return (void*)t_Out<15, CLIP>;      // GetClipper
        case 20: return (void*)t_Out<20, PAL>;       // GetPalette
        case 22: return (void*)t_GetSurfaceDesc;
        case 25: return (void*)t_Lock;
        case 28: return (void*)t_In<28>;             // SetClipper
        case 31: return (void*)t_In<31>;             // SetPalette
        case 36: return (void*)t_Out<36, DD1>;       // GetDDInterface
        }
        break;
    case D3D1:
        switch (s) {
        case 0: return (void*)t_QI;
        case 4: return (void*)t_EnumDevices<4>;
        case 5: return (void*)t_OutOuter<5, LIGHT>;
        case 6: return (void*)t_OutOuter<6, MAT1>;
        case 7: return (void*)t_OutOuter<7, VP2>;
        }
        break;
    case D3D2:
        switch (s) {
        case 0: return (void*)t_QI;
        case 3: return (void*)t_EnumDevices<3>;
        case 4: return (void*)t_OutOuter<4, LIGHT>;
        case 5: return (void*)t_OutOuter<5, MAT2>;
        case 6: return (void*)t_OutOuter<6, VP2>;
        case 8: return (void*)t_CreateDevice;
        }
        break;
    case DEV2:
        switch (s) {
        case 0: return (void*)t_QI;
        case 6: return (void*)t_In<6>;               // AddViewport
        case 7: return (void*)t_In<7>;               // DeleteViewport
        case 8: return (void*)t_InOutD<8, VP2>;      // NextViewport
        case 9: return (void*)t_EnumTexFormats;
        case 12: return (void*)t_Out<12, D3D2>;      // GetDirect3D
        case 13: return (void*)t_In<13>;             // SetCurrentViewport
        case 14: return (void*)t_Out<14, VP2>;       // GetCurrentViewport
        case 15: return (void*)t_InD<15>;            // SetRenderTarget
        case 16: return (void*)t_Out<16, SURF1>;     // GetRenderTarget
        }
        break;
    case VP2:
        switch (s) {
        case 0: return (void*)t_QI;
        case 3: return (void*)t_In<3>;               // Initialize(d3d)
        case 10: return (void*)t_In<10>;             // SetBackgroundDepth(surf)
        case 11: return (void*)t_OutP<11, SURF1>;    // GetBackgroundDepth(out, BOOL*)
        case 13: return (void*)t_In<13>;             // AddLight
        case 14: return (void*)t_In<14>;             // DeleteLight
        case 15: return (void*)t_InOutD<15, LIGHT>;  // NextLight
        }
        break;
    case TEX1:
        switch (s) {
        case 0: return (void*)t_QI;
        case 3: return (void*)t_InIn<3>;             // Initialize(dev, surf)
        case 4: return (void*)t_GetHandle<4>;
        case 6: return (void*)t_In<6>;               // Load
        }
        break;
    case TEX2:
        switch (s) {
        case 0: return (void*)t_QI;
        case 3: return (void*)t_GetHandle<3>;
        case 5: return (void*)t_In<5>;               // Load
        }
        break;
    case MAT1:
        switch (s) { case 0: return (void*)t_QI; case 3: return (void*)t_In<3>; case 6: return (void*)t_GetHandle<6>; }
        break;
    case MAT2:
        switch (s) { case 0: return (void*)t_QI; case 5: return (void*)t_GetHandle<5>; }
        break;
    case LIGHT:
        switch (s) { case 0: return (void*)t_QI; case 3: return (void*)t_In<3>; }
        break;
    case PAL: case CLIP:
        if (s == 0) return (void*)t_QI;
        break;
    default: break;
    }
    return nullptr;
}

// ---------------------------------------------------------------- generic forwarding thunks
struct IdInfo { Kind kind; int slot; volatile LONG calls; };
const int kMaxIds = 512;
IdInfo g_ids[kMaxIds];
int g_idCount = 0;
uint8_t* g_thunkMem = nullptr;
const int kThunkSize = 48;

extern "C" void __cdecl ComTraceEntry(int id, DWORD* saved) {
    IdInfo& info = g_ids[id];
    LONG n = InterlockedIncrement(&info.calls);
    uintptr_t ret = saved[9];
    void* self = reinterpret_cast<void*>(saved[10]);
    DWORD* a = &saved[11];
    Kind k = info.kind;
    int s = info.slot;
    const char* iname = kKinds[k].name;
    const char* mname = kKinds[k].methods[s];
    bool surf = (k == SURF1 || k == SURF2 || k == SURF3);

    if (k == DEV2 && (s == 23 || s == 25)) {  // SetRenderState / SetLightState
        if (Once(std::string(mname) + Hex(a[0]) + "=" + Hex(a[1])))
            TFLOG("%s(%lu, 0x%lx) (from %08lx)", mname, (unsigned long)a[0], (unsigned long)a[1], (unsigned long)ret);
        return;
    }
    if (k == DEV2 && s == 26) {  // SetTransform
        auto* m = reinterpret_cast<const float*>(a[1]);
        if (m && Once("ST" + Hex(a[0]) + Hex(ret)))
            TFLOG("SetTransform(%lu) [%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] (from %08lx)", (unsigned long)a[0], m[0], m[1], m[2],
                  m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], (unsigned long)ret);
        return;
    }
    if (k == DEV2 && s == 29) {
        if (Once("DP" + Hex(a[0]) + Hex(a[1]) + Hex(a[4]) + Hex(ret)))
            TFLOG("DrawPrimitive(pt=%lu vt=%lu n=%lu flags=%lx) (from %08lx)", (unsigned long)a[0], (unsigned long)a[1], (unsigned long)a[3],
                  (unsigned long)a[4], (unsigned long)ret);
        return;
    }
    if (k == DEV2 && s == 30) {
        if (Once("DIP" + Hex(a[0]) + Hex(a[1]) + Hex(a[6]) + Hex(ret)))
            TFLOG("DrawIndexedPrimitive(pt=%lu vt=%lu nv=%lu ni=%lu flags=%lx) (from %08lx)", (unsigned long)a[0], (unsigned long)a[1],
                  (unsigned long)a[3], (unsigned long)a[5], (unsigned long)a[6], (unsigned long)ret);
        return;
    }
    if (surf && s == 29) {  // SetColorKey
        auto* ck = reinterpret_cast<DDCOLORKEY*>(a[1]);
        if (Once("CK" + Hex(a[0]) + (ck ? Hex(ck->dwColorSpaceLowValue) : "") + Hex(ret)))
            TFLOG("SetColorKey %s flags=%lx key=%lx..%lx (from %08lx)", Tag(self).c_str(), (unsigned long)a[0],
                  ck ? (unsigned long)ck->dwColorSpaceLowValue : 0ul, ck ? (unsigned long)ck->dwColorSpaceHighValue : 0ul, (unsigned long)ret);
        return;
    }
    if (surf && (s == 32 || s == 1 || s == 2 || s == 24)) return;  // Unlock / AddRef / Release / IsLost: counted only
    if (k == VP2 && (s == 5 || s == 17)) {
        auto* v = reinterpret_cast<const DWORD*>(a[0]);
        if (v && Once("VP" + Hex(v[1]) + Hex(v[2]) + Hex(v[3]) + Hex(v[4]) + Hex(ret))) {
            const float* f = reinterpret_cast<const float*>(v + 5);
            TFLOG("%s(x=%lu y=%lu w=%lu h=%lu | %g %g %g %g %g %g) (from %08lx)", mname, (unsigned long)v[1], (unsigned long)v[2], (unsigned long)v[3],
                  (unsigned long)v[4], f[0], f[1], f[2], f[3], f[4], f[5], (unsigned long)ret);
        }
        return;
    }
    if (k == VP2 && s == 12) {
        if (Once("CLR" + Hex(a[2]) + Hex(ret)))
            TFLOG("Viewport Clear(count=%lu flags=%lx) (from %08lx)", (unsigned long)a[0], (unsigned long)a[2], (unsigned long)ret);
        return;
    }
    if (n <= 3)
        TFLOG("%s::%s(this=%s, %lx, %lx, %lx, %lx) (from %08lx)", iname, mname, Tag(self).c_str(), (unsigned long)a[0], (unsigned long)a[1],
              (unsigned long)a[2], (unsigned long)a[3], (unsigned long)ret);
}

// thunk: pushad; pushfd; push esp; push id; call ComTraceEntry; add esp,8; popfd; popad;
//        mov eax,[esp+4] (proxy); mov eax,[eax+4] (real); mov [esp+4],eax; mov eax,[eax] (real vtbl); jmp [eax+slot*4]
void* MakeThunk(Kind k, int slot) {
    if (g_idCount >= kMaxIds) return nullptr;
    if (!g_thunkMem)
        g_thunkMem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxIds * kThunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_thunkMem) return nullptr;
    int id = g_idCount++;
    g_ids[id].kind = k;
    g_ids[id].slot = slot;
    g_ids[id].calls = 0;
    uint8_t* p = g_thunkMem + id * kThunkSize;
    uint8_t* t = p;
    *t++ = 0x60; *t++ = 0x9C; *t++ = 0x54;
    *t++ = 0x68; memcpy(t, &id, 4); t += 4;
    *t++ = 0xE8;
    int32_t rel = int32_t(reinterpret_cast<uintptr_t>(&ComTraceEntry) - (reinterpret_cast<uintptr_t>(t) + 4));
    memcpy(t, &rel, 4); t += 4;
    *t++ = 0x83; *t++ = 0xC4; *t++ = 0x08;
    *t++ = 0x9D; *t++ = 0x61;
    *t++ = 0x8B; *t++ = 0x44; *t++ = 0x24; *t++ = 0x04;   // mov eax,[esp+4]
    *t++ = 0x8B; *t++ = 0x40; *t++ = 0x04;                // mov eax,[eax+4]
    *t++ = 0x89; *t++ = 0x44; *t++ = 0x24; *t++ = 0x04;   // mov [esp+4],eax
    *t++ = 0x8B; *t++ = 0x00;                             // mov eax,[eax]
    *t++ = 0xFF; *t++ = 0xA0;                             // jmp [eax+disp32]
    int32_t disp = slot * 4;
    memcpy(t, &disp, 4);
    return p;
}

void** VtFor(Kind k) {
    {
        Lock_ l;
        if (g_vt[k]) return g_vt[k];
    }
    const KindInfo& ki = kKinds[k];
    void** vt = new void*[ki.count];
    Lock_ l;
    if (g_vt[k]) { delete[] vt; return g_vt[k]; }
    for (int s = 0; s < ki.count; ++s) {
        void* typed = Typed(k, s);
        vt[s] = typed ? typed : MakeThunk(k, s);
    }
    g_vt[k] = vt;
    return vt;
}

} // namespace

void* ComTraceWrapDD(void* realDD) {
    if (!g_init) { InitializeCriticalSection(&g_cs); g_init = true; }
    void* p = Wrap(realDD, DD1, "DD");
    TFLOG("comtrace: DirectDraw %p handed to the game as proxy %s", realDD, Tag(p).c_str());
    return p;
}

void ComTraceSummary() {
    if (!g_init) return;
    TFLOG("---- comtrace call counts ----");
    for (int i = 0; i < g_idCount; ++i)
        if (g_ids[i].calls) TFLOG("  %s::%s x%ld", kKinds[g_ids[i].kind].name, kKinds[g_ids[i].kind].methods[g_ids[i].slot], (long)g_ids[i].calls);
    for (int k = 0; k < KIND_COUNT; ++k)
        for (int s = 0; s < 48; ++s)
            if (g_typedCalls[k][s]) TFLOG("  %s::%s x%ld", kKinds[k].name, kKinds[k].methods[s], (long)g_typedCalls[k][s]);
}
