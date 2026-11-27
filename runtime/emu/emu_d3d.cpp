// Direct3D (DX5 immediate mode) emulation: IDirect3D/2, device, viewport, material, light.
#include "emu.h"
#include <algorithm>
#include <cstring>

namespace emu {

std::set<Material*> g_materials;
std::set<Device*> g_devices;

#define EMU_UNIMPL(name)                                     \
    do {                                                     \
        static int n_ = 0;                                   \
        if (n_++ < 3) Log("UNIMPLEMENTED %s", name);         \
    } while (0)

static const GUID kRampGuid = {0xF2086B20, 0x259F, 0x11CF, {0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56}};
static const GUID kRgbGuid = {0xA4665C60, 0x2673, 0x11CF, {0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56}};
static const GUID kHalGuid = {0x84E63DE0, 0x46AA, 0x11CF, {0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E}};

static void FillPrimCaps(D3DPRIMCAPS& p) {
    p.dwSize = sizeof p;
    p.dwMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW;
    p.dwRasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_FOGVERTEX |
                     D3DPRASTERCAPS_FOGTABLE;
    p.dwZCmpCaps = 0xFF;
    p.dwSrcBlendCaps = 0x1FFF;
    p.dwDestBlendCaps = 0x1FFF;
    p.dwAlphaCmpCaps = 0xFF;
    p.dwShadeCaps = D3DPSHADECAPS_COLORFLATRGB | D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARFLATRGB |
                    D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAFLATBLEND | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                    D3DPSHADECAPS_FOGFLAT | D3DPSHADECAPS_FOGGOURAUD;
    p.dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_POW2 | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TRANSPARENCY;
    p.dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_LINEAR | D3DPTFILTERCAPS_MIPNEAREST |
                            D3DPTFILTERCAPS_MIPLINEAR | D3DPTFILTERCAPS_LINEARMIPNEAREST | D3DPTFILTERCAPS_LINEARMIPLINEAR;
    p.dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE | D3DPTBLENDCAPS_DECALALPHA |
                           D3DPTBLENDCAPS_MODULATEALPHA | D3DPTBLENDCAPS_COPY | D3DPTBLENDCAPS_ADD;
    p.dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP;
}

// Fill a device description up to `size` bytes (DX3 = 172 bytes, DX5 = 204).
static void FillDesc(D3DDEVICEDESC& d, DWORD size, bool hw, D3DCOLORMODEL model) {
    D3DDEVICEDESC t;
    memset(&t, 0, sizeof t);
    t.dwSize = size;
    if (hw || model) {
        t.dwFlags = D3DDD_COLORMODEL | D3DDD_DEVCAPS | D3DDD_TRANSFORMCAPS | D3DDD_LIGHTINGCAPS | D3DDD_BCLIPPING |
                    D3DDD_LINECAPS | D3DDD_TRICAPS | D3DDD_DEVICERENDERBITDEPTH | D3DDD_DEVICEZBUFFERBITDEPTH |
                    D3DDD_MAXBUFFERSIZE | D3DDD_MAXVERTEXCOUNT;
        t.dcmColorModel = model;
        t.dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                      D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP |
                      D3DDEVCAPS_TEXTURENONLOCALVIDMEM | D3DDEVCAPS_DRAWPRIMITIVES2 | (hw ? D3DDEVCAPS_HWRASTERIZATION : 0);
        t.dtcTransformCaps.dwSize = sizeof t.dtcTransformCaps;
        t.dtcTransformCaps.dwCaps = D3DTRANSFORMCAPS_CLIP;
        t.bClipping = TRUE;
        t.dlcLightingCaps.dwSize = sizeof t.dlcLightingCaps;
        t.dlcLightingCaps.dwCaps = D3DLIGHTCAPS_POINT | D3DLIGHTCAPS_SPOT | D3DLIGHTCAPS_DIRECTIONAL | D3DLIGHTCAPS_PARALLELPOINT;
        t.dlcLightingCaps.dwLightingModel = model == D3DCOLOR_MONO ? D3DLIGHTINGMODEL_MONO : D3DLIGHTINGMODEL_RGB;
        t.dlcLightingCaps.dwNumLights = 8;
        FillPrimCaps(t.dpcLineCaps);
        FillPrimCaps(t.dpcTriCaps);
        t.dwDeviceRenderBitDepth = model == D3DCOLOR_MONO ? (DDBD_8 | DDBD_16) : (DDBD_16 | DDBD_24 | DDBD_32);
        t.dwDeviceZBufferBitDepth = DDBD_16 | DDBD_24;
        t.dwMaxBufferSize = 0;
        t.dwMaxVertexCount = 65535;
        t.dwMinTextureWidth = 1;
        t.dwMinTextureHeight = 1;
        t.dwMaxTextureWidth = 2048;
        t.dwMaxTextureHeight = 2048;
    }
    memcpy(&d, &t, std::min<size_t>(size, sizeof t));
}

// Same order and devices as the Windows runtime reported for this game: Ramp, RGB, HAL.
HRESULT DDraw::EnumDevicesImpl(LPD3DENUMDEVICESCALLBACK cb, void* ctx, DWORD size) {
    struct { const GUID* g; const char* desc; const char* name; bool hw; D3DCOLORMODEL model; } devs[] = {
        {&kRampGuid, "Microsoft Direct3D Mono(Ramp) Software Emulation", "Ramp Emulation", false, D3DCOLOR_MONO},
        {&kRgbGuid, "Microsoft Direct3D RGB Software Emulation", "RGB Emulation", false, D3DCOLOR_RGB},
        {&kHalGuid, "Microsoft Direct3D Hardware acceleration through Direct3D HAL", "Direct3D HAL", true, D3DCOLOR_RGB},
    };
    for (auto& dv : devs) {
        D3DDEVICEDESC hw, sw;
        FillDesc(hw, size, dv.hw, dv.hw ? dv.model : D3DCOLORMODEL(0));
        FillDesc(sw, size, false, dv.model);
        GUID g = *dv.g;
        if (cb(&g, const_cast<char*>(dv.desc), const_cast<char*>(dv.name), &hw, &sw, ctx) == D3DENUMRET_CANCEL) break;
    }
    return D3D_OK;
}

// ---------------------------------------------------------------- IDirect3D / IDirect3D2 faces
HRESULT D3D1Face::QueryInterface(REFIID r, void** p) { return o->QI(r, p); }
ULONG D3D1Face::AddRef() { return o->AddRef(); }
ULONG D3D1Face::Release() { return o->Release(); }
HRESULT D3D1Face::Initialize(REFIID) { return DDERR_ALREADYINITIALIZED; }
HRESULT D3D1Face::EnumDevices(LPD3DENUMDEVICESCALLBACK cb, void* ctx) { return o->EnumDevicesImpl(cb, ctx, 172); }
HRESULT D3D1Face::CreateLight(IDirect3DLight** out, IUnknown*) { *out = new Light(); return D3D_OK; }
HRESULT D3D1Face::CreateMaterial(IDirect3DMaterial**, IUnknown*) { EMU_UNIMPL("IDirect3D::CreateMaterial"); return DDERR_UNSUPPORTED; }
HRESULT D3D1Face::CreateViewport(IDirect3DViewport** out, IUnknown*) { *out = new Viewport(); return D3D_OK; }
HRESULT D3D1Face::FindDevice(D3DFINDDEVICESEARCH*, D3DFINDDEVICERESULT*) { EMU_UNIMPL("FindDevice"); return DDERR_UNSUPPORTED; }

HRESULT D3D2Face::QueryInterface(REFIID r, void** p) { return o->QI(r, p); }
ULONG D3D2Face::AddRef() { return o->AddRef(); }
ULONG D3D2Face::Release() { return o->Release(); }
HRESULT D3D2Face::EnumDevices(LPD3DENUMDEVICESCALLBACK cb, void* ctx) { return o->EnumDevicesImpl(cb, ctx, 204); }
HRESULT D3D2Face::CreateLight(IDirect3DLight** out, IUnknown*) { *out = new Light(); return D3D_OK; }
HRESULT D3D2Face::CreateMaterial(IDirect3DMaterial2** out, IUnknown*) {
    auto* m = new Material();
    g_materials.insert(m);
    *out = m;
    return D3D_OK;
}
HRESULT D3D2Face::CreateViewport(IDirect3DViewport2** out, IUnknown*) { *out = new Viewport(); return D3D_OK; }
HRESULT D3D2Face::FindDevice(D3DFINDDEVICESEARCH*, D3DFINDDEVICERESULT*) { EMU_UNIMPL("FindDevice"); return DDERR_UNSUPPORTED; }
HRESULT D3D2Face::CreateDevice(REFCLSID g, IDirectDrawSurface* surf, IDirect3DDevice2** out) {
    Surface* s = AsSurface(surf);
    if (!s || !out) return DDERR_INVALIDPARAMS;
    // Behave like the original runtime: the hardware device refuses 8-bit targets, so the game falls back
    // to the Ramp device for its 8-bit front end exactly as it did on real hardware.
    if (IsEqualGUID(g, kHalGuid) && s->fmt == Fmt::Pal8) return HRESULT(0x887602EB);
    auto* d = new Device();
    d->dd = o;
    d->rt = s;
    d->ramp = IsEqualGUID(g, kRampGuid);
    s->AddRef();
    r::LayerEnsure(s);
    if (s->zbuf) r::DepthEnsure(s->zbuf, s);
    d->rs[D3DRENDERSTATE_ZENABLE] = s->zbuf ? TRUE : FALSE;
    *out = d;
    Log("CreateDevice {%08lx} on %lux%lu %s target", (unsigned long)g.Data1, s->w, s->h, s->fmt == Fmt::Pal8 ? "8-bit" : "16-bit");
    return D3D_OK;
}

// ---------------------------------------------------------------- material
HRESULT Material::QueryInterface(REFIID, void** o) { *o = this; AddRef(); return S_OK; }
ULONG Material::AddRef() { return ++ref; }
ULONG Material::Release() { LONG n = --ref; if (n == 0) delete this; return n; }
HRESULT Material::SetMaterial(D3DMATERIAL* d) { if (d) memcpy(&m, d, std::min<size_t>(d->dwSize ? d->dwSize : sizeof m, sizeof m)); return D3D_OK; }
HRESULT Material::GetMaterial(D3DMATERIAL* d) {
    if (!d) return DDERR_INVALIDPARAMS;
    DWORD size = d->dwSize ? d->dwSize : sizeof m;
    memcpy(d, &m, std::min<size_t>(size, sizeof m));
    d->dwSize = size;
    return D3D_OK;
}
HRESULT Material::GetHandle(IDirect3DDevice2*, D3DMATERIALHANDLE* h) { if (h) *h = D3DMATERIALHANDLE(uintptr_t(this)); return D3D_OK; }
Material::~Material() { g_materials.erase(this); }
Material* AsMaterial(DWORD h) {
    auto* m = reinterpret_cast<Material*>(uintptr_t(h));
    return g_materials.count(m) ? m : nullptr;
}

// ---------------------------------------------------------------- light
HRESULT Light::QueryInterface(REFIID, void** o) { *o = this; AddRef(); return S_OK; }
ULONG Light::AddRef() { return ++ref; }
ULONG Light::Release() { LONG n = --ref; if (n == 0) delete this; return n; }
HRESULT Light::Initialize(IDirect3D*) { return D3D_OK; }
HRESULT Light::SetLight(D3DLIGHT* d) {
    if (!d) return DDERR_INVALIDPARAMS;
    memcpy(&l, d, std::min<size_t>(d->dwSize ? d->dwSize : sizeof(D3DLIGHT), sizeof l));
    active = (d->dwSize >= sizeof(D3DLIGHT2)) ? (l.dwFlags & D3DLIGHT_ACTIVE) != 0 : true;
    return D3D_OK;
}
HRESULT Light::GetLight(D3DLIGHT* d) { if (d) memcpy(d, &l, std::min<size_t>(d->dwSize ? d->dwSize : sizeof(D3DLIGHT), sizeof l)); return D3D_OK; }

// ---------------------------------------------------------------- viewport
HRESULT Viewport::QueryInterface(REFIID, void** o) { *o = this; AddRef(); return S_OK; }
ULONG Viewport::AddRef() { return ++ref; }
ULONG Viewport::Release() {
    LONG n = --ref;
    if (n == 0) {
        for (Light* l : lights) l->Release();
        delete this;
    }
    return n;
}
HRESULT Viewport::Initialize(IDirect3D*) { return D3D_OK; }
HRESULT Viewport::GetViewport(D3DVIEWPORT* d) { if (d) { DWORD s = d->dwSize; *d = vp; d->dwSize = s ? s : sizeof vp; } return D3D_OK; }
HRESULT Viewport::SetViewport(D3DVIEWPORT* d) { if (d) vp = *d; return D3D_OK; }
HRESULT Viewport::TransformVertices(DWORD, D3DTRANSFORMDATA*, DWORD, DWORD*) { EMU_UNIMPL("TransformVertices"); return DDERR_UNSUPPORTED; }
HRESULT Viewport::LightElements(DWORD, D3DLIGHTDATA*) { EMU_UNIMPL("LightElements"); return DDERR_UNSUPPORTED; }
HRESULT Viewport::SetBackground(D3DMATERIALHANDLE h) { background = h; return D3D_OK; }
HRESULT Viewport::GetBackground(D3DMATERIALHANDLE* h, WINBOOL* v) { if (h) *h = background; if (v) *v = background != 0; return D3D_OK; }
HRESULT Viewport::SetBackgroundDepth(IDirectDrawSurface*) { EMU_UNIMPL("SetBackgroundDepth"); return D3D_OK; }
HRESULT Viewport::GetBackgroundDepth(IDirectDrawSurface** s, WINBOOL* v) { if (s) *s = nullptr; if (v) *v = FALSE; return D3D_OK; }
HRESULT Viewport::Clear(DWORD count, D3DRECT* rects, DWORD flags) {
    if (!dev) return D3D_OK;
    uint32_t argb = 0xFF000000;
    if (Material* m = AsMaterial(background)) {
        auto c = [](float f) { return uint32_t(std::min(std::max(f, 0.f), 1.f) * 255.f + 0.5f); };
        argb = 0xFF000000u | (c(m->m.diffuse.r) << 16) | (c(m->m.diffuse.g) << 8) | c(m->m.diffuse.b);
    }
    if (!rects || !count) {
        RECT rc = {(LONG)vp.dwX, (LONG)vp.dwY, (LONG)(vp.dwX + vp.dwWidth), (LONG)(vp.dwY + vp.dwHeight)};
        r::Clear(dev, rc, flags, argb);
        return D3D_OK;
    }
    for (DWORD i = 0; i < count; ++i) {
        RECT rc = {rects[i].x1, rects[i].y1, rects[i].x2, rects[i].y2};
        r::Clear(dev, rc, flags, argb);
    }
    return D3D_OK;
}
HRESULT Viewport::AddLight(IDirect3DLight* p) {
    auto* l = static_cast<Light*>(p);
    if (!l) return DDERR_INVALIDPARAMS;
    l->AddRef();
    lights.push_back(l);
    return D3D_OK;
}
HRESULT Viewport::DeleteLight(IDirect3DLight* p) {
    auto it = std::find(lights.begin(), lights.end(), static_cast<Light*>(p));
    if (it != lights.end()) { (*it)->Release(); lights.erase(it); }
    return D3D_OK;
}
HRESULT Viewport::NextLight(IDirect3DLight*, IDirect3DLight**, DWORD) { EMU_UNIMPL("NextLight"); return DDERR_UNSUPPORTED; }
HRESULT Viewport::GetViewport2(D3DVIEWPORT2*) { EMU_UNIMPL("GetViewport2"); return DDERR_UNSUPPORTED; }
HRESULT Viewport::SetViewport2(D3DVIEWPORT2* d) {
    if (!d) return DDERR_INVALIDPARAMS;
    // Approximate: map the v2 clip volume onto the v1 viewport we render with.
    vp.dwX = d->dwX; vp.dwY = d->dwY; vp.dwWidth = d->dwWidth; vp.dwHeight = d->dwHeight;
    vp.dvScaleX = d->dwWidth / 2.0f; vp.dvScaleY = d->dwHeight / 2.0f;
    vp.dvMaxX = 1; vp.dvMaxY = 1; vp.dvMinZ = d->dvMinZ; vp.dvMaxZ = d->dvMaxZ;
    return D3D_OK;
}

// ---------------------------------------------------------------- device
static void Identity(D3DMATRIX& m) { memset(&m, 0, sizeof m); m._11 = m._22 = m._33 = m._44 = 1; }

Device::Device() {
    g_devices.insert(this);
    dev1.o = this;
    Identity(world);
    Identity(view);
    Identity(proj);
    rs[D3DRENDERSTATE_TEXTUREADDRESS] = D3DTADDRESS_WRAP;
    rs[D3DRENDERSTATE_ZWRITEENABLE] = TRUE;
    rs[D3DRENDERSTATE_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRENDERSTATE_CULLMODE] = D3DCULL_CCW;
    rs[D3DRENDERSTATE_SHADEMODE] = D3DSHADE_GOURAUD;
    rs[D3DRENDERSTATE_TEXTUREMAPBLEND] = D3DTBLEND_MODULATE;
    rs[D3DRENDERSTATE_TEXTUREMAG] = D3DFILTER_NEAREST;
    rs[D3DRENDERSTATE_TEXTUREMIN] = D3DFILTER_NEAREST;
    rs[D3DRENDERSTATE_SRCBLEND] = D3DBLEND_ONE;
    rs[D3DRENDERSTATE_DESTBLEND] = D3DBLEND_ZERO;
}

HRESULT Device::QueryInterface(REFIID r, void** o) {
    if (!o) return E_POINTER;
    if (r.Data1 == 0x64108800) { *o = &dev1; AddRef(); return S_OK; }  // IDirect3DDevice
    if (r.Data1 == 0x93281501 || r.Data1 == 0) { *o = static_cast<IDirect3DDevice2*>(this); AddRef(); return S_OK; }
    Log("Device::QueryInterface unsupported {%08lx}", (unsigned long)r.Data1);
    *o = nullptr;
    return E_NOINTERFACE;
}
ULONG Device::AddRef() { return ++ref; }
ULONG Device::Release() {
    LONG n = --ref;
    if (n == 0) {
        for (Viewport* v : viewports) { v->dev = nullptr; v->Release(); }
        if (rt) rt->Release();
        g_devices.erase(this);
        delete this;
    }
    return n;
}
HRESULT Device::GetCaps(D3DDEVICEDESC* hw, D3DDEVICEDESC* sw) {
    if (hw) FillDesc(*hw, hw->dwSize ? hw->dwSize : 204, true, D3DCOLOR_RGB);
    if (sw) FillDesc(*sw, sw->dwSize ? sw->dwSize : 204, false, D3DCOLOR_RGB);
    return D3D_OK;
}
HRESULT Device::SwapTextureHandles(IDirect3DTexture2*, IDirect3DTexture2*) { EMU_UNIMPL("SwapTextureHandles"); return DDERR_UNSUPPORTED; }
HRESULT Device::GetStats(D3DSTATS*) { return DDERR_UNSUPPORTED; }
HRESULT Device::AddViewport(IDirect3DViewport2* p) {
    auto* v = static_cast<Viewport*>(p);
    if (!v) return DDERR_INVALIDPARAMS;
    v->AddRef();
    v->dev = this;
    viewports.push_back(v);
    return D3D_OK;
}
HRESULT Device::DeleteViewport(IDirect3DViewport2* p) {
    auto it = std::find(viewports.begin(), viewports.end(), static_cast<Viewport*>(p));
    if (it != viewports.end()) {
        if (cur == *it) cur = nullptr;
        (*it)->dev = nullptr;
        (*it)->Release();
        viewports.erase(it);
    }
    return D3D_OK;
}
HRESULT Device::NextViewport(IDirect3DViewport2*, IDirect3DViewport2**, DWORD) { EMU_UNIMPL("NextViewport"); return DDERR_UNSUPPORTED; }
HRESULT Device::EnumTextureFormats(LPD3DENUMTEXTUREFORMATSCALLBACK cb, void* ctx) {
    for (Fmt f : {Fmt::R5G6B5, Fmt::X1R5G5B5, Fmt::A1R5G5B5, Fmt::A4R4G4B4, Fmt::Pal8}) {
        DDSURFACEDESC d = {};
        d.dwSize = sizeof d;
        d.dwFlags = DDSD_CAPS | DDSD_PIXELFORMAT;
        d.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
        PFFromFmt(f, d.ddpfPixelFormat);
        if (cb(&d, ctx) == DDENUMRET_CANCEL) break;
    }
    return D3D_OK;
}
HRESULT Device::BeginScene() { return D3D_OK; }
HRESULT Device::EndScene() { return D3D_OK; }
HRESULT Device::GetDirect3D(IDirect3D2** out) { if (!out) return DDERR_INVALIDPARAMS; dd->AddRef(); *out = &dd->d3d2; return D3D_OK; }
HRESULT Device::SetCurrentViewport(IDirect3DViewport2* p) { cur = static_cast<Viewport*>(p); return D3D_OK; }
HRESULT Device::GetCurrentViewport(IDirect3DViewport2** out) {
    if (!cur) return D3DERR_NOCURRENTVIEWPORT;
    cur->AddRef();
    *out = cur;
    return D3D_OK;
}
HRESULT Device::SetRenderTarget(IDirectDrawSurface* p, DWORD) {
    Surface* s = AsSurface(p);
    if (!s) return DDERR_INVALIDPARAMS;
    s->AddRef();
    if (rt) rt->Release();
    rt = s;
    r::LayerEnsure(s);
    if (s->zbuf) r::DepthEnsure(s->zbuf, s);
    return D3D_OK;
}
HRESULT Device::GetRenderTarget(IDirectDrawSurface** out) { if (!rt) return DDERR_INVALIDPARAMS; rt->AddRef(); *out = rt; return D3D_OK; }
HRESULT Device::Begin(D3DPRIMITIVETYPE, D3DVERTEXTYPE, DWORD) { EMU_UNIMPL("Begin"); return DDERR_UNSUPPORTED; }
HRESULT Device::BeginIndexed(D3DPRIMITIVETYPE, D3DVERTEXTYPE, void*, DWORD, DWORD) { EMU_UNIMPL("BeginIndexed"); return DDERR_UNSUPPORTED; }
HRESULT Device::Vertex(void*) { return DDERR_UNSUPPORTED; }
HRESULT Device::Index(WORD) { return DDERR_UNSUPPORTED; }
HRESULT Device::End(DWORD) { return DDERR_UNSUPPORTED; }
HRESULT Device::GetRenderState(D3DRENDERSTATETYPE s, LPDWORD v) { if (!v || DWORD(s) >= 256) return DDERR_INVALIDPARAMS; *v = rs[s]; return D3D_OK; }
HRESULT Device::SetRenderState(D3DRENDERSTATETYPE s, DWORD v) { if (DWORD(s) < 256) rs[s] = v; return D3D_OK; }
HRESULT Device::GetLightState(D3DLIGHTSTATETYPE s, LPDWORD v) { if (!v || DWORD(s) >= 16) return DDERR_INVALIDPARAMS; *v = ls[s]; return D3D_OK; }
HRESULT Device::SetLightState(D3DLIGHTSTATETYPE s, DWORD v) { if (DWORD(s) < 16) ls[s] = v; return D3D_OK; }
static D3DMATRIX* Slot(Device* d, D3DTRANSFORMSTATETYPE s) {
    switch (s) { case D3DTRANSFORMSTATE_WORLD: return &d->world; case D3DTRANSFORMSTATE_VIEW: return &d->view; case D3DTRANSFORMSTATE_PROJECTION: return &d->proj; default: return nullptr; }
}
HRESULT Device::SetTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) { D3DMATRIX* t = Slot(this, s); if (!t || !m) return DDERR_INVALIDPARAMS; *t = *m; return D3D_OK; }
HRESULT Device::GetTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) { D3DMATRIX* t = Slot(this, s); if (!t || !m) return DDERR_INVALIDPARAMS; *m = *t; return D3D_OK; }
HRESULT Device::MultiplyTransform(D3DTRANSFORMSTATETYPE s, D3DMATRIX* m) {
    D3DMATRIX* t = Slot(this, s);
    if (!t || !m) return DDERR_INVALIDPARAMS;
    D3DMATRIX r;
    const float* a = &t->_11; const float* b = &m->_11; float* o = &r._11;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            o[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
    *t = r;
    return D3D_OK;
}
HRESULT Device::DrawPrimitive(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, void* v, DWORD n, DWORD) {
    r::Draw(this, pt, vt, v, n, nullptr, 0);
    return D3D_OK;
}
HRESULT Device::DrawIndexedPrimitive(D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, void* v, DWORD nv, WORD* idx, DWORD ni, DWORD) {
    r::Draw(this, pt, vt, v, nv, idx, ni);
    return D3D_OK;
}
HRESULT Device::SetClipStatus(D3DCLIPSTATUS*) { return D3D_OK; }
HRESULT Device::GetClipStatus(D3DCLIPSTATUS* c) { if (c) memset(c, 0, sizeof *c); return D3D_OK; }

// ---------------------------------------------------------------- IDirect3DDevice (v1) face
HRESULT Dev1Face::QueryInterface(REFIID r, void** p) { return o->QueryInterface(r, p); }
ULONG Dev1Face::AddRef() { return o->AddRef(); }
ULONG Dev1Face::Release() { return o->Release(); }
HRESULT Dev1Face::Initialize(IDirect3D*, GUID*, D3DDEVICEDESC*) { return DDERR_ALREADYINITIALIZED; }
HRESULT Dev1Face::GetCaps(D3DDEVICEDESC* a, D3DDEVICEDESC* b) { return o->GetCaps(a, b); }
HRESULT Dev1Face::SwapTextureHandles(IDirect3DTexture*, IDirect3DTexture*) { EMU_UNIMPL("Dev1::SwapTextureHandles"); return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::CreateExecuteBuffer(D3DEXECUTEBUFFERDESC*, IDirect3DExecuteBuffer**, IUnknown*) { EMU_UNIMPL("CreateExecuteBuffer"); return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::GetStats(D3DSTATS*) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::Execute(IDirect3DExecuteBuffer*, IDirect3DViewport*, DWORD) { EMU_UNIMPL("Execute"); return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::AddViewport(IDirect3DViewport* v) { return o->AddViewport(static_cast<IDirect3DViewport2*>(v)); }
HRESULT Dev1Face::DeleteViewport(IDirect3DViewport* v) { return o->DeleteViewport(static_cast<IDirect3DViewport2*>(v)); }
HRESULT Dev1Face::NextViewport(IDirect3DViewport*, IDirect3DViewport**, DWORD) { EMU_UNIMPL("Dev1::NextViewport"); return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::Pick(IDirect3DExecuteBuffer*, IDirect3DViewport*, DWORD, D3DRECT*) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::GetPickRecords(DWORD*, D3DPICKRECORD*) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::EnumTextureFormats(LPD3DENUMTEXTUREFORMATSCALLBACK cb, void* c) { return o->EnumTextureFormats(cb, c); }
HRESULT Dev1Face::CreateMatrix(D3DMATRIXHANDLE*) { EMU_UNIMPL("CreateMatrix"); return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::SetMatrix(D3DMATRIXHANDLE, D3DMATRIX*) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::GetMatrix(D3DMATRIXHANDLE, D3DMATRIX*) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::DeleteMatrix(D3DMATRIXHANDLE) { return DDERR_UNSUPPORTED; }
HRESULT Dev1Face::BeginScene() { return D3D_OK; }
HRESULT Dev1Face::EndScene() { return D3D_OK; }
HRESULT Dev1Face::GetDirect3D(IDirect3D** out) { if (!out) return DDERR_INVALIDPARAMS; o->dd->AddRef(); *out = &o->dd->d3d1; return D3D_OK; }

}  // namespace emu

// ---------------------------------------------------------------- state save / restore (engine.cpp interpolation)
namespace emu::r {
namespace {
struct DevState {
    Device* d;
    Viewport* cur;
    DWORD rs[256];
    DWORD ls[16];
    D3DMATRIX world, view, proj;
};
std::vector<DevState> g_devSave;
std::vector<std::pair<Material*, D3DMATERIAL>> g_matSave;
}  // namespace

void SaveD3DState() {
    g_devSave.clear();
    for (Device* d : g_devices) {
        DevState s;
        s.d = d;
        s.cur = d->cur;
        memcpy(s.rs, d->rs, sizeof s.rs);
        memcpy(s.ls, d->ls, sizeof s.ls);
        s.world = d->world;
        s.view = d->view;
        s.proj = d->proj;
        g_devSave.push_back(s);
    }
    g_matSave.clear();
    for (Material* m : g_materials) g_matSave.push_back({m, m->m});
}

void RestoreD3DState() {
    for (const DevState& s : g_devSave) {
        if (!g_devices.count(s.d)) continue;
        s.d->cur = s.cur;
        memcpy(s.d->rs, s.rs, sizeof s.rs);
        memcpy(s.d->ls, s.ls, sizeof s.ls);
        s.d->world = s.world;
        s.d->view = s.view;
        s.d->proj = s.proj;
    }
    for (auto& [m, v] : g_matSave)
        if (g_materials.count(m)) m->m = v;
}
}  // namespace emu::r
