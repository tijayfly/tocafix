// DirectDraw emulation: DirectDraw object, surfaces (CPU side), palettes, clipper.
#include "emu.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include "../log.h"
#include "../../common/shared.h"

namespace emu {

Config g_cfg;
Mode g_mode;
HWND g_hwnd = nullptr;
Surface* g_primary = nullptr;
bool g_primaryDirty = false;
std::set<Surface*> g_surfaces;

void Log(const char* fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    TFLOG("emu: %s", buf);
}

// Log the first few calls of something we don't implement.
#define EMU_UNIMPL(name)                                                    \
    do {                                                                    \
        static int n_ = 0;                                                  \
        if (n_++ < 3) Log("UNIMPLEMENTED %s", name);                        \
    } while (0)

static bool IidIs(REFIID r, DWORD d1) { return r.Data1 == d1; }

// ---------------------------------------------------------------- pixel formats
int BytesPer(Fmt f) { return f == Fmt::Pal8 ? 1 : (f == Fmt::Unknown ? 0 : 2); }

Fmt FmtFromPF(const DDPIXELFORMAT& pf) {
    if (pf.dwFlags & DDPF_PALETTEINDEXED8) return Fmt::Pal8;
    if (pf.dwRGBBitCount == 8) return Fmt::Pal8;
    if (pf.dwRGBBitCount == 16) {
        if (pf.dwRBitMask == 0xF800) return Fmt::R5G6B5;
        if (pf.dwRBitMask == 0x0F00) return Fmt::A4R4G4B4;
        if (pf.dwRBitMask == 0x7C00) return (pf.dwFlags & DDPF_ALPHAPIXELS) ? Fmt::A1R5G5B5 : Fmt::X1R5G5B5;
        return Fmt::R5G6B5;
    }
    return Fmt::Unknown;
}

void PFFromFmt(Fmt f, DDPIXELFORMAT& pf) {
    memset(&pf, 0, sizeof pf);
    pf.dwSize = sizeof pf;
    switch (f) {
    case Fmt::Pal8: pf.dwFlags = DDPF_RGB | DDPF_PALETTEINDEXED8; pf.dwRGBBitCount = 8; break;
    case Fmt::R5G6B5: pf.dwFlags = DDPF_RGB; pf.dwRGBBitCount = 16; pf.dwRBitMask = 0xF800; pf.dwGBitMask = 0x07E0; pf.dwBBitMask = 0x001F; break;
    case Fmt::X1R5G5B5: pf.dwFlags = DDPF_RGB; pf.dwRGBBitCount = 16; pf.dwRBitMask = 0x7C00; pf.dwGBitMask = 0x03E0; pf.dwBBitMask = 0x001F; break;
    case Fmt::A1R5G5B5: pf.dwFlags = DDPF_RGB | DDPF_ALPHAPIXELS; pf.dwRGBBitCount = 16; pf.dwRBitMask = 0x7C00; pf.dwGBitMask = 0x03E0; pf.dwBBitMask = 0x001F; pf.dwRGBAlphaBitMask = 0x8000; break;
    case Fmt::A4R4G4B4: pf.dwFlags = DDPF_RGB | DDPF_ALPHAPIXELS; pf.dwRGBBitCount = 16; pf.dwRBitMask = 0x0F00; pf.dwGBitMask = 0x00F0; pf.dwBBitMask = 0x000F; pf.dwRGBAlphaBitMask = 0xF000; break;
    default: break;
    }
}

static inline uint32_t Expand5(uint32_t v) { return (v << 3) | (v >> 2); }
static inline uint32_t Expand6(uint32_t v) { return (v << 2) | (v >> 4); }
static inline uint32_t Expand4(uint32_t v) { return (v << 4) | v; }

uint32_t ToARGB(Fmt f, uint32_t v, const PALETTEENTRY* pal) {
    switch (f) {
    case Fmt::Pal8: {
        const PALETTEENTRY& e = pal[v & 255];
        return 0xFF000000u | (uint32_t(e.peRed) << 16) | (uint32_t(e.peGreen) << 8) | e.peBlue;
    }
    case Fmt::R5G6B5:
        return 0xFF000000u | (Expand5((v >> 11) & 31) << 16) | (Expand6((v >> 5) & 63) << 8) | Expand5(v & 31);
    case Fmt::X1R5G5B5:
        return 0xFF000000u | (Expand5((v >> 10) & 31) << 16) | (Expand5((v >> 5) & 31) << 8) | Expand5(v & 31);
    case Fmt::A1R5G5B5:
        return ((v & 0x8000) ? 0xFF000000u : 0) | (Expand5((v >> 10) & 31) << 16) | (Expand5((v >> 5) & 31) << 8) | Expand5(v & 31);
    case Fmt::A4R4G4B4:
        return (Expand4((v >> 12) & 15) << 24) | (Expand4((v >> 8) & 15) << 16) | (Expand4((v >> 4) & 15) << 8) | Expand4(v & 15);
    default: return 0xFFFF00FF;
    }
}

static uint32_t FromARGB(Fmt f, uint32_t c) {
    uint32_t a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    switch (f) {
    case Fmt::R5G6B5: return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    case Fmt::X1R5G5B5: return ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    case Fmt::A1R5G5B5: return ((a >= 128) ? 0x8000 : 0) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    case Fmt::A4R4G4B4: return ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
    default: return 0;
    }
}

// ---------------------------------------------------------------- palette
HRESULT Palette::QueryInterface(REFIID r, void** o) {
    if (IidIs(r, 0x6C14DB84) || IidIs(r, 0)) { *o = this; AddRef(); return S_OK; }
    *o = nullptr;
    return E_NOINTERFACE;
}
ULONG Palette::AddRef() { return ++ref; }
ULONG Palette::Release() { LONG n = --ref; if (n == 0) delete this; return n; }
HRESULT Palette::GetCaps(LPDWORD c) { if (c) *c = caps; return DD_OK; }
HRESULT Palette::GetEntries(DWORD, DWORD base, DWORD n, LPPALETTEENTRY out) {
    if (!out || base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(out, e + base, n * sizeof(PALETTEENTRY));
    return DD_OK;
}
HRESULT Palette::Initialize(LPDIRECTDRAW, DWORD, LPPALETTEENTRY) { return DDERR_ALREADYINITIALIZED; }
HRESULT Palette::SetEntries(DWORD, DWORD base, DWORD n, LPPALETTEENTRY in) {
    if (!in || base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(e + base, in, n * sizeof(PALETTEENTRY));
    ++version;
    // Palette animation (fades) on the visible palette: show it now.
    if (g_primary && g_primary->pal == this) {
        g_primaryDirty = true;
        r::Present(g_primary);
    }
    return DD_OK;
}

// ---------------------------------------------------------------- clipper
HRESULT Clipper::QueryInterface(REFIID, void** o) { *o = this; AddRef(); return S_OK; }
ULONG Clipper::AddRef() { return ++ref; }
ULONG Clipper::Release() { LONG n = --ref; if (n == 0) delete this; return n; }
HRESULT Clipper::GetClipList(LPRECT, LPRGNDATA, LPDWORD) { EMU_UNIMPL("Clipper::GetClipList"); return DDERR_UNSUPPORTED; }
HRESULT Clipper::GetHWnd(HWND* w) { if (w) *w = hwnd; return DD_OK; }
HRESULT Clipper::Initialize(LPDIRECTDRAW, DWORD) { return DD_OK; }
HRESULT Clipper::IsClipListChanged(WINBOOL* b) { if (b) *b = FALSE; return DD_OK; }
HRESULT Clipper::SetClipList(LPRGNDATA, DWORD) { return DD_OK; }
HRESULT Clipper::SetHWnd(DWORD, HWND w) { hwnd = w; return DD_OK; }

// ---------------------------------------------------------------- surface helpers
Surface* AsSurface(IUnknown* p) {
    if (!p) return nullptr;
    Surface* s = static_cast<Surface*>(reinterpret_cast<IDirectDrawSurface*>(p));
    if (g_surfaces.count(s)) return s;
    // A texture face?
    for (Surface* t : g_surfaces)
        if ((void*)&t->tex1 == (void*)p || (void*)&t->tex2 == (void*)p) return t;
    return nullptr;
}

bool Surface::IsScreen() const {
    return (caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_BACKBUFFER | DDSCAPS_FRONTBUFFER | DDSCAPS_FLIP | DDSCAPS_3DDEVICE)) != 0 &&
           !(caps & DDSCAPS_ZBUFFER) && !(caps & DDSCAPS_TEXTURE);
}

void Surface::MarkPunchRect(const RECT& rc) {
    if (!IsScreen()) return;
    if (punch.size() != size_t(w) * h) punch.assign(size_t(w) * h, 0);
    for (LONG y = std::max<LONG>(rc.top, 0); y < std::min<LONG>(rc.bottom, h); ++y)
        memset(&punch[size_t(y) * w + std::max<LONG>(rc.left, 0)], 1, std::max<LONG>(0, std::min<LONG>(rc.right, w) - std::max<LONG>(rc.left, 0)));
    punchDirty = true;
}

PALETTEENTRY* Surface::EffectivePalette() {
    if (pal) return pal->e;
    if (g_primary && g_primary->pal) return g_primary->pal->e;
    static PALETTEENTRY grey[256];
    static bool init = false;
    if (!init) { for (int i = 0; i < 256; ++i) grey[i] = {BYTE(i), BYTE(i), BYTE(i), 0}; init = true; }
    return grey;
}

void Surface::FillDesc(DDSURFACEDESC& d) {
    DWORD size = d.dwSize ? d.dwSize : sizeof(DDSURFACEDESC);
    memset(&d, 0, std::min<DWORD>(size, sizeof(DDSURFACEDESC)));
    d.dwSize = size;
    d.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT;
    d.dwWidth = w;
    d.dwHeight = h;
    d.lPitch = pitch;
    d.ddsCaps.dwCaps = caps;
    if (IsZ()) { d.dwFlags |= DDSD_ZBUFFERBITDEPTH; d.dwZBufferBitDepth = zbits; }
    else PFFromFmt(fmt, d.ddpfPixelFormat);
    if (back) { d.dwFlags |= DDSD_BACKBUFFERCOUNT; d.dwBackBufferCount = 1; }
    if (hasKey) { d.dwFlags |= DDSD_CKSRCBLT; d.ddckCKSrcBlt = key; }
}

static std::vector<Surface*> g_texHandles;  // handle - 1 -> surface
DWORD TextureHandle(Surface* s) {
    if (!s) return 0;
    if (!s->texHandle) {
        size_t i = 0;
        while (i < g_texHandles.size() && g_texHandles[i]) ++i;
        if (i == g_texHandles.size()) g_texHandles.push_back(nullptr);
        g_texHandles[i] = s;
        s->texHandle = DWORD(i + 1);
    }
    return s->texHandle;
}
Surface* SurfaceFromTextureHandle(DWORD h) {
    return h && h <= g_texHandles.size() ? g_texHandles[h - 1] : nullptr;
}

Surface::~Surface() {
    if (texHandle && texHandle <= g_texHandles.size()) g_texHandles[texHandle - 1] = nullptr;
    r::FreeSurface(this);
    g_surfaces.erase(this);
    if (g_primary == this) g_primary = nullptr;
    if (pal) pal->Release();
    if (zbuf) zbuf->Release();
    if (back) { back->front = nullptr; back->Release(); }
}

// ---------------------------------------------------------------- CPU blitting
static inline uint32_t Px(Surface* s, int x, int y) {
    const uint8_t* p = s->Row(y) + x * BytesPer(s->fmt);
    return BytesPer(s->fmt) == 1 ? *p : *reinterpret_cast<const uint16_t*>(p);
}
static inline void SetPx(Surface* s, int x, int y, uint32_t v) {
    uint8_t* p = s->Row(y) + x * BytesPer(s->fmt);
    if (BytesPer(s->fmt) == 1) *p = uint8_t(v); else *reinterpret_cast<uint16_t*>(p) = uint16_t(v);
}

static void FillRect(Surface* d, RECT rc, uint32_t color) {
    rc.left = std::max<LONG>(rc.left, 0); rc.top = std::max<LONG>(rc.top, 0);
    rc.right = std::min<LONG>(rc.right, d->w); rc.bottom = std::min<LONG>(rc.bottom, d->h);
    if (rc.right <= rc.left || rc.bottom <= rc.top || d->mem.empty()) return;
    for (LONG y = rc.top; y < rc.bottom; ++y) {
        if (BytesPer(d->fmt) == 1) memset(d->Row(y) + rc.left, int(color & 255), rc.right - rc.left);
        else { auto* p = reinterpret_cast<uint16_t*>(d->Row(y)) + rc.left; std::fill(p, p + (rc.right - rc.left), uint16_t(color)); }
    }
    d->MarkPunchRect(rc);
    d->Touch();
}

// Copy src rect to dst rect (stretching with nearest sampling); optional source colour key.
// srcMem lets the caller supply a composited copy of a screen surface instead of src->mem.
static void CopyRect(Surface* d, RECT dr, Surface* s, RECT sr, bool useKey, const std::vector<uint8_t>* srcMem = nullptr) {
    if (d->mem.empty()) return;
    const uint8_t* sbase = srcMem ? srcMem->data() : s->mem.data();
    if (!sbase) return;
    LONG dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    int sb = BytesPer(s->fmt), db = BytesPer(d->fmt);
    bool same = s->fmt == d->fmt;
    uint32_t klo = s->key.dwColorSpaceLowValue, khi = s->key.dwColorSpaceHighValue;
    if (khi < klo) khi = klo;
    bool screen = d->IsScreen();
    if (screen && d->punch.size() != size_t(d->w) * d->h) d->punch.assign(size_t(d->w) * d->h, 0);
    for (LONG y = 0; y < dh; ++y) {
        LONG dy = dr.top + y;
        if (dy < 0 || dy >= (LONG)d->h) continue;
        LONG sy = sr.top + (sh == dh ? y : y * sh / dh);
        if (sy < 0 || sy >= (LONG)s->h) continue;
        const uint8_t* srow = sbase + size_t(sy) * s->pitch;
        uint8_t* drow = d->Row(dy);
        for (LONG x = 0; x < dw; ++x) {
            LONG dx = dr.left + x;
            if (dx < 0 || dx >= (LONG)d->w) continue;
            LONG sx = sr.left + (sw == dw ? x : x * sw / dw);
            if (sx < 0 || sx >= (LONG)s->w) continue;
            uint32_t v = sb == 1 ? srow[sx] : reinterpret_cast<const uint16_t*>(srow)[sx];
            if (useKey && v >= klo && v <= khi) continue;
            if (!same) v = (db == 1) ? 0 : FromARGB(d->fmt, ToARGB(s->fmt, v, s->EffectivePalette()));
            if (db == 1) drow[dx] = uint8_t(v); else reinterpret_cast<uint16_t*>(drow)[dx] = uint16_t(v);
            if (screen) d->punch[size_t(dy) * d->w + dx] = 1;
        }
    }
    if (screen) d->punchDirty = true;
    d->Touch();
}

static void AfterScreenWrite(Surface* d) {
    if (d == g_primary) {
        g_primaryDirty = true;
        r::Present(g_primary);
    }
}

// Same-size copy between two screen surfaces keeps the high-resolution GPU layer.
static bool ScreenToScreen(Surface* d, Surface* s, const RECT& dr, const RECT& sr) {
    if (!d->IsScreen() || !s->IsScreen()) return false;
    if (d->w != s->w || d->h != s->h || d->fmt != s->fmt) return false;
    if (dr.left != 0 || dr.top != 0 || dr.right != (LONG)d->w || dr.bottom != (LONG)d->h) return false;
    if (sr.left != 0 || sr.top != 0 || sr.right != (LONG)s->w || sr.bottom != (LONG)s->h) return false;
    r::FlushPunch(s);
    r::FlushPunch(d);
    d->mem = s->mem;
    d->Touch();
    r::CopyLayer(d, s);
    return true;
}

// ---------------------------------------------------------------- IDirectDrawSurface
HRESULT Surface::QueryInterface(REFIID r, void** o) {
    if (!o) return E_POINTER;
    if (IidIs(r, 0x6C14DB81) || IidIs(r, 0)) { *o = static_cast<IDirectDrawSurface*>(this); AddRef(); return S_OK; }
    if (IidIs(r, 0x2CDCD9E0)) { *o = &tex1; AddRef(); return S_OK; }  // IDirect3DTexture
    if (IidIs(r, 0x93281502)) { *o = &tex2; AddRef(); return S_OK; }  // IDirect3DTexture2
    Log("Surface::QueryInterface unsupported {%08lx}", (unsigned long)r.Data1);
    *o = nullptr;
    return E_NOINTERFACE;
}
ULONG Surface::AddRef() { return ++ref; }
ULONG Surface::Release() { LONG n = --ref; if (n == 0) delete this; return n; }

HRESULT Surface::AddAttachedSurface(LPDIRECTDRAWSURFACE p) {
    Surface* z = AsSurface(p);
    if (!z) return DDERR_INVALIDPARAMS;
    if (z->IsZ()) {
        if (zbuf) zbuf->Release();
        zbuf = z;
        z->AddRef();
        return DD_OK;
    }
    EMU_UNIMPL("AddAttachedSurface(non-z)");
    return DDERR_CANNOTATTACHSURFACE;
}
HRESULT Surface::AddOverlayDirtyRect(LPRECT) { return DDERR_UNSUPPORTED; }

HRESULT Surface::Blt(LPRECT dr, LPDIRECTDRAWSURFACE srcp, LPRECT sr, DWORD flags, LPDDBLTFX fx) {
    if (!IsScreen() && !(flags & DDBLT_DEPTHFILL)) ++r::g_offscreenWrites;
    RECT d = dr ? *dr : RECT{0, 0, (LONG)w, (LONG)h};
    if (flags & DDBLT_COLORFILL) {
        FillRect(this, d, fx ? fx->dwFillColor : 0);
        AfterScreenWrite(this);
        return DD_OK;
    }
    if (flags & DDBLT_DEPTHFILL) return DD_OK;  // z handled on the GPU
    Surface* s = AsSurface(srcp);
    if (!s) { EMU_UNIMPL("Blt without source"); return DD_OK; }
    RECT srr = sr ? *sr : RECT{0, 0, (LONG)s->w, (LONG)s->h};
    bool key = (flags & DDBLT_KEYSRC) && s->hasKey;
    if (!key && ScreenToScreen(this, s, d, srr)) { AfterScreenWrite(this); return DD_OK; }
    if (s->IsScreen()) {
        std::vector<uint8_t> comp;
        r::ReadComposite(s, comp);
        CopyRect(this, d, s, srr, key, &comp);
    } else {
        CopyRect(this, d, s, srr, key);
    }
    AfterScreenWrite(this);
    return DD_OK;
}
HRESULT Surface::BltBatch(LPDDBLTBATCH, DWORD, DWORD) { EMU_UNIMPL("BltBatch"); return DDERR_UNSUPPORTED; }
HRESULT Surface::BltFast(DWORD x, DWORD y, LPDIRECTDRAWSURFACE srcp, LPRECT sr, DWORD trans) {
    if (!IsScreen()) ++r::g_offscreenWrites;
    Surface* s = AsSurface(srcp);
    if (!s) return DDERR_INVALIDPARAMS;
    RECT srr = sr ? *sr : RECT{0, 0, (LONG)s->w, (LONG)s->h};
    RECT d = {(LONG)x, (LONG)y, (LONG)x + (srr.right - srr.left), (LONG)y + (srr.bottom - srr.top)};
    bool key = (trans & DDBLTFAST_SRCCOLORKEY) && s->hasKey;
    if (!key && ScreenToScreen(this, s, d, srr)) { AfterScreenWrite(this); return DD_OK; }
    if (s->IsScreen()) {
        std::vector<uint8_t> comp;
        r::ReadComposite(s, comp);
        CopyRect(this, d, s, srr, key, &comp);
    } else {
        CopyRect(this, d, s, srr, key);
    }
    AfterScreenWrite(this);
    return DD_OK;
}
HRESULT Surface::DeleteAttachedSurface(DWORD, LPDIRECTDRAWSURFACE p) {
    Surface* z = AsSurface(p);
    if (z && z == zbuf) { zbuf->Release(); zbuf = nullptr; }
    return DD_OK;
}
HRESULT Surface::EnumAttachedSurfaces(LPVOID ctx, LPDDENUMSURFACESCALLBACK cb) {
    for (Surface* a : {back, zbuf}) {
        if (!a) continue;
        DDSURFACEDESC d = {};
        d.dwSize = sizeof d;
        a->FillDesc(d);
        a->AddRef();
        if (cb(a, &d, ctx) == DDENUMRET_CANCEL) break;
    }
    return DD_OK;
}
HRESULT Surface::EnumOverlayZOrders(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK) { return DDERR_UNSUPPORTED; }

HRESULT Surface::Flip(LPDIRECTDRAWSURFACE, DWORD) {
    if (!back) return DDERR_NOTFLIPPABLE;
    r::FlushPunch(this);
    r::FlushPunch(back);
    std::swap(mem, back->mem);
    std::swap(punch, back->punch);
    Touch();
    back->Touch();
    r::SwapLayers(this, back);
    g_primaryDirty = true;
    if (r::InterpActive()) {
        r::InterpFrameDone();  // engine.cpp presents interpolated frames until the next one
        return DD_OK;
    }
    r::Present(this);
    return DD_OK;
}

HRESULT Surface::GetAttachedSurface(LPDDSCAPS c, LPDIRECTDRAWSURFACE* out) {
    if (!out) return DDERR_INVALIDPARAMS;
    DWORD want = c ? c->dwCaps : 0;
    if ((want & DDSCAPS_ZBUFFER) && zbuf) { zbuf->AddRef(); *out = zbuf; return DD_OK; }
    if ((want & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP)) && back) { back->AddRef(); *out = back; return DD_OK; }
    *out = nullptr;
    return DDERR_NOTFOUND;
}
HRESULT Surface::GetBltStatus(DWORD) { return DD_OK; }
HRESULT Surface::GetCaps(LPDDSCAPS c) { if (c) c->dwCaps = caps; return DD_OK; }
HRESULT Surface::GetClipper(LPDIRECTDRAWCLIPPER*) { return DDERR_NOCLIPPERATTACHED; }
HRESULT Surface::GetColorKey(DWORD, LPDDCOLORKEY k) {
    if (!hasKey) return DDERR_NOCOLORKEY;
    if (k) *k = key;
    return DD_OK;
}
HRESULT Surface::GetDC(HDC*) { EMU_UNIMPL("Surface::GetDC"); return DDERR_UNSUPPORTED; }
HRESULT Surface::GetFlipStatus(DWORD) { return DD_OK; }
HRESULT Surface::GetOverlayPosition(LPLONG, LPLONG) { return DDERR_UNSUPPORTED; }
HRESULT Surface::GetPalette(LPDIRECTDRAWPALETTE* p) {
    if (!pal) return DDERR_NOPALETTEATTACHED;
    pal->AddRef();
    *p = pal;
    return DD_OK;
}
HRESULT Surface::GetPixelFormat(LPDDPIXELFORMAT pf) { if (pf) PFFromFmt(fmt, *pf); return DD_OK; }
HRESULT Surface::GetSurfaceDesc(LPDDSURFACEDESC d) { if (!d) return DDERR_INVALIDPARAMS; FillDesc(*d); return DD_OK; }
HRESULT Surface::Initialize(LPDIRECTDRAW, LPDDSURFACEDESC) { return DDERR_ALREADYINITIALIZED; }
HRESULT Surface::IsLost() { return DD_OK; }

HRESULT Surface::Lock(LPRECT rc, LPDDSURFACEDESC d, DWORD, HANDLE) {
    if (mem.empty() || !d) return DDERR_INVALIDPARAMS;
    RECT r = rc ? *rc : RECT{0, 0, (LONG)w, (LONG)h};
    FillDesc(*d);
    d->dwFlags |= DDSD_LPSURFACE;
    d->lpSurface = Row(r.top) + r.left * BytesPer(fmt);
    locked = true;
    lockRect = r;
    if (IsScreen()) snapshot = mem;  // diff on Unlock to find what the game wrote
    else if (!(caps & DDSCAPS_ZBUFFER)) ++r::g_offscreenWrites;
    return DD_OK;
}
HRESULT Surface::ReleaseDC(HDC) { return DDERR_UNSUPPORTED; }
HRESULT Surface::Restore() { return DD_OK; }
HRESULT Surface::SetClipper(LPDIRECTDRAWCLIPPER) { return DD_OK; }
HRESULT Surface::SetColorKey(DWORD flags, LPDDCOLORKEY k) {
    if (!(flags & DDCKEY_SRCBLT)) return DD_OK;
    hasKey = k != nullptr;
    if (k) key = *k;
    Touch();
    return DD_OK;
}
HRESULT Surface::SetOverlayPosition(LONG, LONG) { return DDERR_UNSUPPORTED; }
HRESULT Surface::SetPalette(LPDIRECTDRAWPALETTE p) {
    Palette* np = static_cast<Palette*>(p);
    if (np) np->AddRef();
    if (pal) pal->Release();
    pal = np;
    Touch();
    if (this == g_primary) g_primaryDirty = true;
    return DD_OK;
}
HRESULT Surface::Unlock(LPVOID) {
    if (!locked) return DD_OK;
    locked = false;
    Touch();
    if (IsScreen() && snapshot.size() == mem.size()) {
        if (punch.size() != size_t(w) * h) punch.assign(size_t(w) * h, 0);
        int bpp = BytesPer(fmt);
        for (LONG y = std::max<LONG>(lockRect.top, 0); y < std::min<LONG>(lockRect.bottom, h); ++y) {
            const uint8_t* a = &snapshot[size_t(y) * pitch];
            const uint8_t* b = Row(y);
            for (LONG x = std::max<LONG>(lockRect.left, 0); x < std::min<LONG>(lockRect.right, w); ++x)
                if (memcmp(a + x * bpp, b + x * bpp, bpp) != 0) { punch[size_t(y) * w + x] = 1; punchDirty = true; }
        }
        snapshot.clear();
        AfterScreenWrite(this);
    }
    return DD_OK;
}
HRESULT Surface::UpdateOverlay(LPRECT, LPDIRECTDRAWSURFACE, LPRECT, DWORD, LPDDOVERLAYFX) { return DDERR_UNSUPPORTED; }
HRESULT Surface::UpdateOverlayDisplay(DWORD) { return DDERR_UNSUPPORTED; }
HRESULT Surface::UpdateOverlayZOrder(DWORD, LPDIRECTDRAWSURFACE) { return DDERR_UNSUPPORTED; }

// ---------------------------------------------------------------- texture faces
HRESULT TexFace1::QueryInterface(REFIID r, void** o) { return s->QueryInterface(r, o); }
ULONG TexFace1::AddRef() { return s->AddRef(); }
ULONG TexFace1::Release() { return s->Release(); }
HRESULT TexFace1::Initialize(IDirect3DDevice*, IDirectDrawSurface*) { return DDERR_ALREADYINITIALIZED; }
HRESULT TexFace1::GetHandle(IDirect3DDevice*, D3DTEXTUREHANDLE* h) { if (h) *h = TextureHandle(s); return D3D_OK; }
HRESULT TexFace1::PaletteChanged(DWORD, DWORD) { s->Touch(); return D3D_OK; }
static void LoadTexture(Surface* dst, Surface* src) {
    if (!src || !dst) return;
    if (src->w == dst->w && src->h == dst->h && src->fmt == dst->fmt) {
        dst->mem = src->mem;
        dst->pitch = src->pitch;
    } else {
        CopyRect(dst, RECT{0, 0, (LONG)dst->w, (LONG)dst->h}, src, RECT{0, 0, (LONG)src->w, (LONG)src->h}, false);
    }
    if (src->pal && src->pal != dst->pal) { src->pal->AddRef(); if (dst->pal) dst->pal->Release(); dst->pal = src->pal; }
    if (!dst->hasKey && src->hasKey) { dst->hasKey = true; dst->key = src->key; }
    dst->Touch();
}
HRESULT TexFace1::Load(IDirect3DTexture* t) {
    ++r::g_offscreenWrites; LoadTexture(s, AsSurface(t)); return D3D_OK; }
HRESULT TexFace1::Unload() { return D3D_OK; }

HRESULT TexFace2::QueryInterface(REFIID r, void** o) { return s->QueryInterface(r, o); }
ULONG TexFace2::AddRef() { return s->AddRef(); }
ULONG TexFace2::Release() { return s->Release(); }
HRESULT TexFace2::GetHandle(IDirect3DDevice2*, D3DTEXTUREHANDLE* h) { if (h) *h = TextureHandle(s); return D3D_OK; }
HRESULT TexFace2::PaletteChanged(DWORD, DWORD) { s->Touch(); return D3D_OK; }
HRESULT TexFace2::Load(IDirect3DTexture2* t) {
    ++r::g_offscreenWrites; LoadTexture(s, AsSurface(t)); return D3D_OK; }

// ---------------------------------------------------------------- DirectDraw
static Surface* NewSurface(DDraw* dd, DWORD caps, DWORD w, DWORD h, Fmt fmt) {
    auto* s = new Surface();
    s->dd = dd;
    s->caps = caps;
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->tex1.s = s;
    s->tex2.s = s;
    int bpp = BytesPer(fmt);
    s->pitch = int((w * bpp + 7) & ~7u);
    if (!(caps & DDSCAPS_ZBUFFER) && bpp) s->mem.assign(size_t(s->pitch) * h, 0);
    g_surfaces.insert(s);
    return s;
}

static Fmt ModeFmt() { return g_mode.bpp == 8 ? Fmt::Pal8 : Fmt::R5G6B5; }

HRESULT DDraw::QI(REFIID r, void** o) {
    if (!o) return E_POINTER;
    switch (r.Data1) {
    case 0x00000000: case 0x6C14DB80: *o = static_cast<IDirectDraw*>(this); break;
    case 0xB3A6F3E0: *o = &dd2; break;
    case 0x3BBA0080: *o = &d3d1; break;
    case 0x6AAE1EC1: *o = &d3d2; break;
    default:
        Log("DirectDraw::QueryInterface unsupported {%08lx}", (unsigned long)r.Data1);
        *o = nullptr;
        return E_NOINTERFACE;
    }
    ++ref;
    return S_OK;
}
HRESULT DDraw::QueryInterface(REFIID r, void** o) { return QI(r, o); }
ULONG DDraw::AddRef() { return ++ref; }
ULONG DDraw::Release() { LONG n = --ref; if (n == 0) delete this; return n; }
HRESULT DDraw::Compact() { return DD_OK; }
HRESULT DDraw::CreateClipper(DWORD, LPDIRECTDRAWCLIPPER* out, IUnknown*) { *out = new Clipper(); return DD_OK; }
HRESULT DDraw::CreatePalette(DWORD flags, LPPALETTEENTRY e, LPDIRECTDRAWPALETTE* out, IUnknown*) {
    auto* p = new Palette();
    p->caps = flags;
    if (e) memcpy(p->e, e, sizeof p->e);
    *out = p;
    return DD_OK;
}

HRESULT DDraw::CreateSurface(LPDDSURFACEDESC d, LPDIRECTDRAWSURFACE* out, IUnknown*) {
    if (!d || !out) return DDERR_INVALIDPARAMS;
    DWORD caps = (d->dwFlags & DDSD_CAPS) ? d->ddsCaps.dwCaps : 0;
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        DWORD fcaps = caps | DDSCAPS_VIDEOMEMORY | DDSCAPS_VISIBLE | DDSCAPS_LOCALVIDMEM;
        Surface* front = NewSurface(this, fcaps, g_mode.w, g_mode.h, ModeFmt());
        if ((d->dwFlags & DDSD_BACKBUFFERCOUNT) && d->dwBackBufferCount >= 1) {
            front->caps |= DDSCAPS_FRONTBUFFER;
            DWORD bcaps = (caps & ~(DDSCAPS_PRIMARYSURFACE)) | DDSCAPS_BACKBUFFER | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
            Surface* back = NewSurface(this, bcaps, g_mode.w, g_mode.h, ModeFmt());
            front->back = back;
            back->front = front;
        }
        g_primary = front;
        r::LayerEnsure(front);
        if (front->back) r::LayerEnsure(front->back);
        *out = front;
        Log("CreateSurface primary %lux%lu %lubpp%s", g_mode.w, g_mode.h, g_mode.bpp, front->back ? " + back buffer" : "");
        r::InterpReset();  // recorded frames belong to the old screen surfaces
        return DD_OK;
    }
    DWORD w = (d->dwFlags & DDSD_WIDTH) ? d->dwWidth : g_mode.w;
    DWORD h = (d->dwFlags & DDSD_HEIGHT) ? d->dwHeight : g_mode.h;
    if (caps & DDSCAPS_ZBUFFER) {
        Surface* z = NewSurface(this, caps | ((caps & DDSCAPS_SYSTEMMEMORY) ? 0 : DDSCAPS_VIDEOMEMORY), w, h, Fmt::Unknown);
        z->zbits = (d->dwFlags & DDSD_ZBUFFERBITDEPTH) ? d->dwZBufferBitDepth : 16;
        *out = z;
        return DD_OK;
    }
    Fmt fmt = (d->dwFlags & DDSD_PIXELFORMAT) ? FmtFromPF(d->ddpfPixelFormat) : ModeFmt();
    if (fmt == Fmt::Unknown) {
        Log("CreateSurface: unsupported pixel format bpp=%lu flags=%lx", (unsigned long)d->ddpfPixelFormat.dwRGBBitCount,
            (unsigned long)d->ddpfPixelFormat.dwFlags);
        return DDERR_INVALIDPIXELFORMAT;
    }
    if (!(caps & DDSCAPS_SYSTEMMEMORY)) caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    Surface* s = NewSurface(this, caps, w, h, fmt);
    if (d->dwFlags & DDSD_CKSRCBLT) { s->hasKey = true; s->key = d->ddckCKSrcBlt; }
    if (s->IsScreen()) r::LayerEnsure(s);
    *out = s;
    return DD_OK;
}
HRESULT DDraw::DuplicateSurface(LPDIRECTDRAWSURFACE, LPDIRECTDRAWSURFACE*) { EMU_UNIMPL("DuplicateSurface"); return DDERR_UNSUPPORTED; }

HRESULT DDraw::EnumDisplayModes(DWORD, LPDDSURFACEDESC, LPVOID ctx, LPDDENUMMODESCALLBACK cb) {
    static const DWORD sizes[][2] = {{320, 240}, {512, 384}, {640, 480}};
    for (DWORD bpp : {8u, 16u})
        for (auto& sz : sizes) {
            DDSURFACEDESC d = {};
            d.dwSize = sizeof d;
            d.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
            d.dwWidth = sz[0];
            d.dwHeight = sz[1];
            d.lPitch = LONG(sz[0] * bpp / 8);
            d.dwRefreshRate = 60;
            PFFromFmt(bpp == 8 ? Fmt::Pal8 : Fmt::R5G6B5, d.ddpfPixelFormat);
            if (cb(&d, ctx) == DDENUMRET_CANCEL) return DD_OK;
        }
    return DD_OK;
}
HRESULT DDraw::EnumSurfaces(DWORD, LPDDSURFACEDESC, LPVOID, LPDDENUMSURFACESCALLBACK) { EMU_UNIMPL("EnumSurfaces"); return DDERR_UNSUPPORTED; }
HRESULT DDraw::FlipToGDISurface() { return DD_OK; }

HRESULT DDraw::GetCaps(LPDDCAPS hw, LPDDCAPS hel) {
    DDCAPS c = {};
    c.dwCaps = DDCAPS_3D | DDCAPS_BLT | DDCAPS_BLTCOLORFILL | DDCAPS_BLTSTRETCH | DDCAPS_COLORKEY | DDCAPS_PALETTE |
               DDCAPS_CANBLTSYSMEM | DDCAPS_BLTDEPTHFILL;
    c.dwCaps2 = DDCAPS2_WIDESURFACES;
    c.dwCKeyCaps = DDCKEYCAPS_SRCBLT;
    c.dwFXCaps = DDFXCAPS_BLTSTRETCHX | DDFXCAPS_BLTSTRETCHY | DDFXCAPS_BLTSHRINKX | DDFXCAPS_BLTSHRINKY;
    c.dwPalCaps = DDPCAPS_8BIT | DDPCAPS_PRIMARYSURFACE;
    c.dwZBufferBitDepths = DDBD_16 | DDBD_24;
    c.dwVidMemTotal = 64u << 20;
    c.dwVidMemFree = 48u << 20;
    c.ddsCaps.dwCaps = DDSCAPS_3DDEVICE | DDSCAPS_TEXTURE | DDSCAPS_ZBUFFER | DDSCAPS_FLIP | DDSCAPS_PRIMARYSURFACE |
                       DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY | DDSCAPS_SYSTEMMEMORY | DDSCAPS_BACKBUFFER |
                       DDSCAPS_COMPLEX | DDSCAPS_PALETTE | DDSCAPS_MIPMAP;
    for (LPDDCAPS out : {hw, hel}) {
        if (!out) continue;
        DWORD size = out->dwSize ? out->dwSize : sizeof(DDCAPS);
        DDCAPS tmp = c;
        tmp.dwSize = size;
        memcpy(out, &tmp, std::min<size_t>(size, sizeof tmp));
    }
    return DD_OK;
}
HRESULT DDraw::GetDisplayMode(LPDDSURFACEDESC d) {
    if (!d) return DDERR_INVALIDPARAMS;
    DWORD size = d->dwSize ? d->dwSize : sizeof *d;
    memset(d, 0, std::min<size_t>(size, sizeof *d));
    d->dwSize = size;
    d->dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
    d->dwWidth = g_mode.w;
    d->dwHeight = g_mode.h;
    d->lPitch = LONG(g_mode.w * g_mode.bpp / 8);
    d->dwRefreshRate = 60;
    PFFromFmt(ModeFmt(), d->ddpfPixelFormat);
    return DD_OK;
}
HRESULT DDraw::GetFourCCCodes(LPDWORD n, LPDWORD) { if (n) *n = 0; return DD_OK; }
HRESULT DDraw::GetGDISurface(LPDIRECTDRAWSURFACE* o) {
    if (!g_primary) return DDERR_NOTFOUND;
    g_primary->AddRef();
    *o = g_primary;
    return DD_OK;
}
HRESULT DDraw::GetMonitorFrequency(LPDWORD f) { if (f) *f = 60; return DD_OK; }
HRESULT DDraw::GetScanLine(LPDWORD l) { if (l) *l = 0; return DD_OK; }
HRESULT DDraw::GetVerticalBlankStatus(WINBOOL* b) { if (b) *b = TRUE; return DD_OK; }
HRESULT DDraw::Initialize(GUID*) { return DDERR_ALREADYINITIALIZED; }
HRESULT DDraw::RestoreDisplayMode() { return DD_OK; }
HRESULT DDraw::SetCooperativeLevel(HWND hwnd, DWORD flags) {
    if (hwnd && !r::Ready()) {
        g_hwnd = hwnd;
        if (!r::Init(hwnd)) Log("renderer init FAILED");
    }
    (void)flags;
    return DD_OK;
}
HRESULT DDraw::SetDisplayMode(DWORD w, DWORD h, DWORD bpp) {
    Log("SetDisplayMode %lux%lux%lu", (unsigned long)w, (unsigned long)h, (unsigned long)bpp);
    if (bpp != 8 && bpp != 16) return DDERR_INVALIDMODE;
    g_mode = {w, h, bpp};
    return DD_OK;
}
HRESULT DDraw::WaitForVerticalBlank(DWORD, HANDLE) {
    if (g_primary && g_primaryDirty) r::Present(g_primary);
    r::WaitVBlank();
    return DD_OK;
}

// DD2 face forwards to the DirectDraw object
HRESULT DD2Face::QueryInterface(REFIID r, void** p) { return o->QI(r, p); }
ULONG DD2Face::AddRef() { return o->AddRef(); }
ULONG DD2Face::Release() { return o->Release(); }
HRESULT DD2Face::Compact() { return o->Compact(); }
HRESULT DD2Face::CreateClipper(DWORD f, LPDIRECTDRAWCLIPPER* c, IUnknown* u) { return o->CreateClipper(f, c, u); }
HRESULT DD2Face::CreatePalette(DWORD f, LPPALETTEENTRY e, LPDIRECTDRAWPALETTE* p, IUnknown* u) { return o->CreatePalette(f, e, p, u); }
HRESULT DD2Face::CreateSurface(LPDDSURFACEDESC d, LPDIRECTDRAWSURFACE* s, IUnknown* u) { return o->CreateSurface(d, s, u); }
HRESULT DD2Face::DuplicateSurface(LPDIRECTDRAWSURFACE a, LPDIRECTDRAWSURFACE* b) { return o->DuplicateSurface(a, b); }
HRESULT DD2Face::EnumDisplayModes(DWORD f, LPDDSURFACEDESC d, LPVOID c, LPDDENUMMODESCALLBACK cb) { return o->EnumDisplayModes(f, d, c, cb); }
HRESULT DD2Face::EnumSurfaces(DWORD f, LPDDSURFACEDESC d, LPVOID c, LPDDENUMSURFACESCALLBACK cb) { return o->EnumSurfaces(f, d, c, cb); }
HRESULT DD2Face::FlipToGDISurface() { return o->FlipToGDISurface(); }
HRESULT DD2Face::GetCaps(LPDDCAPS a, LPDDCAPS b) { return o->GetCaps(a, b); }
HRESULT DD2Face::GetDisplayMode(LPDDSURFACEDESC d) { return o->GetDisplayMode(d); }
HRESULT DD2Face::GetFourCCCodes(LPDWORD a, LPDWORD b) { return o->GetFourCCCodes(a, b); }
HRESULT DD2Face::GetGDISurface(LPDIRECTDRAWSURFACE* s) { return o->GetGDISurface(s); }
HRESULT DD2Face::GetMonitorFrequency(LPDWORD f) { return o->GetMonitorFrequency(f); }
HRESULT DD2Face::GetScanLine(LPDWORD l) { return o->GetScanLine(l); }
HRESULT DD2Face::GetVerticalBlankStatus(WINBOOL* b) { return o->GetVerticalBlankStatus(b); }
HRESULT DD2Face::Initialize(GUID* g) { return o->Initialize(g); }
HRESULT DD2Face::RestoreDisplayMode() { return o->RestoreDisplayMode(); }
HRESULT DD2Face::SetCooperativeLevel(HWND w, DWORD f) { return o->SetCooperativeLevel(w, f); }
HRESULT DD2Face::SetDisplayMode(DWORD w, DWORD h, DWORD b, DWORD, DWORD) { return o->SetDisplayMode(w, h, b); }
HRESULT DD2Face::WaitForVerticalBlank(DWORD f, HANDLE e) { return o->WaitForVerticalBlank(f, e); }
HRESULT DD2Face::GetAvailableVidMem(LPDDSCAPS, LPDWORD total, LPDWORD free) {
    if (total) *total = 64u << 20;
    if (free) *free = 48u << 20;
    return DD_OK;
}

}  // namespace emu

void EmuLoadConfig() {
    std::wstring ini = tf::IniPath();
    emu::g_cfg.msaa = GetPrivateProfileIntW(L"render", L"msaa", 4, ini.c_str());
    emu::g_cfg.aniso = GetPrivateProfileIntW(L"render", L"anisotropy", 16, ini.c_str());
    emu::g_cfg.vsync = GetPrivateProfileIntW(L"render", L"vsync", 1, ini.c_str()) != 0;
    emu::g_cfg.fog = GetPrivateProfileIntW(L"render", L"fog", 1, ini.c_str()) != 0;
    emu::g_cfg.texFilter = GetPrivateProfileIntW(L"render", L"texture_filter", 1, ini.c_str()) != 0;
    if (emu::g_cfg.msaa < 1) emu::g_cfg.msaa = 1;
    if (emu::g_cfg.aniso < 1) emu::g_cfg.aniso = 1;
    if (emu::g_cfg.aniso > 16) emu::g_cfg.aniso = 16;
    emu::Log("config: msaa=%d anisotropy=%d vsync=%d texture filtering=%d", emu::g_cfg.msaa, emu::g_cfg.aniso, emu::g_cfg.vsync ? 1 : 0,
             emu::g_cfg.texFilter ? 1 : 0);
}

HRESULT EmuDirectDrawCreate(GUID*, IDirectDraw** out) {
    if (!out) return DDERR_INVALIDPARAMS;
    *out = new emu::DDraw();
    emu::Log("DirectDrawCreate -> emulated DirectDraw %p", (void*)*out);
    return DD_OK;
}
