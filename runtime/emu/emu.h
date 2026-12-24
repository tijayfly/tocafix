// tocafix DirectDraw / Direct3D (DX5) emulation on top of Direct3D 11.
//
// Model: every "screen" surface (primary, back buffer, 3D render targets) has two layers:
//   - a CPU layer at the game's own resolution and pixel format (8-bit palettized or 565) that receives
//     everything the game draws with Blt / BltFast / Lock, exactly like the original;
//   - a GPU layer at display resolution with MSAA that receives Direct3D drawing.
// CPU writes "punch" the GPU layer (set coverage to 0) so later CPU content shows through; GPU draws add
// coverage. Presentation composites CPU (converted with the *current* palette, so palette fades work)
// under the GPU layer, letterboxed 4:3 into a borderless window at desktop resolution.
#pragma once
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>
#include <cstdint>
#include <set>
#include <vector>

namespace emu {

struct Config {
    int msaa = 4;     // [render] msaa
    int aniso = 16;   // [render] anisotropy
    bool vsync = true;  // [render] vsync
    bool fog = true;    // [render] fog
    bool texFilter = true;  // [render] texture_filter: smooth magnified textures in 3D (false: raw texels)
};
extern Config g_cfg;

enum class Fmt { Unknown, Pal8, R5G6B5, X1R5G5B5, A1R5G5B5, A4R4G4B4 };
int BytesPer(Fmt f);
Fmt FmtFromPF(const DDPIXELFORMAT& pf);
void PFFromFmt(Fmt f, DDPIXELFORMAT& pf);

struct GpuLayer;   // emu_render.cpp
struct GpuTex;
struct GpuDepth;

struct Palette;
struct Surface;
struct DDraw;
struct Device;
struct Viewport;
struct Material;
struct Light;

// ---------------------------------------------------------------- display state
struct Mode { DWORD w = 640, h = 480, bpp = 16; };
extern Mode g_mode;
extern HWND g_hwnd;
extern Surface* g_primary;        // the visible surface (front buffer)
extern bool g_primaryDirty;
extern bool g_wsActive;   // Hor+ widescreen active for the current 3D viewport (widescreen.cpp)
extern float g_wsK;

// Registry of live objects so handles / interface pointers from the game can be validated.
extern std::set<Surface*> g_surfaces;
extern std::set<Material*> g_materials;
extern std::set<Device*> g_devices;

// ---------------------------------------------------------------- palette
struct Palette : public IDirectDrawPalette {
    LONG ref = 1;
    DWORD caps = 0;
    PALETTEENTRY e[256] = {};
    uint32_t version = 1;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(GetCaps)(LPDWORD) override;
    STDMETHOD(GetEntries)(DWORD, DWORD, DWORD, LPPALETTEENTRY) override;
    STDMETHOD(Initialize)(LPDIRECTDRAW, DWORD, LPPALETTEENTRY) override;
    STDMETHOD(SetEntries)(DWORD, DWORD, DWORD, LPPALETTEENTRY) override;
};

struct Clipper : public IDirectDrawClipper {
    LONG ref = 1;
    HWND hwnd = nullptr;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(GetClipList)(LPRECT, LPRGNDATA, LPDWORD) override;
    STDMETHOD(GetHWnd)(HWND*) override;
    STDMETHOD(Initialize)(LPDIRECTDRAW, DWORD) override;
    STDMETHOD(IsClipListChanged)(WINBOOL*) override;
    STDMETHOD(SetClipList)(LPRGNDATA, DWORD) override;
    STDMETHOD(SetHWnd)(DWORD, HWND) override;
};

// ---------------------------------------------------------------- surface
struct Surface;
struct TexFace1 : public IDirect3DTexture {
    Surface* s;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Initialize)(IDirect3DDevice*, IDirectDrawSurface*) override;
    STDMETHOD(GetHandle)(IDirect3DDevice*, D3DTEXTUREHANDLE*) override;
    STDMETHOD(PaletteChanged)(DWORD, DWORD) override;
    STDMETHOD(Load)(IDirect3DTexture*) override;
    STDMETHOD(Unload)() override;
};
struct TexFace2 : public IDirect3DTexture2 {
    Surface* s;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(GetHandle)(IDirect3DDevice2*, D3DTEXTUREHANDLE*) override;
    STDMETHOD(PaletteChanged)(DWORD, DWORD) override;
    STDMETHOD(Load)(IDirect3DTexture2*) override;
};

struct Surface : public IDirectDrawSurface {
    LONG ref = 1;
    DDraw* dd = nullptr;
    DWORD caps = 0;
    DWORD w = 0, h = 0;
    int pitch = 0;
    Fmt fmt = Fmt::Unknown;
    DWORD zbits = 0;
    std::vector<uint8_t> mem;
    Palette* pal = nullptr;
    bool hasKey = false;
    DDCOLORKEY key = {};
    Surface* back = nullptr;    // flip chain: front -> back
    Surface* front = nullptr;   // flip chain: back -> front
    Surface* zbuf = nullptr;    // attached z-buffer
    uint32_t version = 1;       // CPU content version
    DWORD texHandle = 0;        // D3D texture handle (small, recycled; see TextureHandle)
    // lock
    bool locked = false;
    RECT lockRect = {};
    std::vector<uint8_t> snapshot;
    // punch mask for screen surfaces (1 = CPU wrote this pixel since last flush)
    std::vector<uint8_t> punch;
    bool punchDirty = false;
    // GPU side
    GpuLayer* layer = nullptr;
    GpuTex* tex = nullptr;
    GpuDepth* depth = nullptr;
    TexFace1 tex1;
    TexFace2 tex2;

    bool IsScreen() const;
    bool IsZ() const { return (caps & DDSCAPS_ZBUFFER) != 0; }
    uint8_t* Row(int y) { return mem.data() + size_t(y) * pitch; }
    void Touch() { ++version; }
    void MarkPunchRect(const RECT& r);
    void MarkPunchPixel(int x, int y) { punch[size_t(y) * w + x] = 1; punchDirty = true; }
    PALETTEENTRY* EffectivePalette();
    void FillDesc(DDSURFACEDESC& d);

    // IDirectDrawSurface
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(AddAttachedSurface)(LPDIRECTDRAWSURFACE) override;
    STDMETHOD(AddOverlayDirtyRect)(LPRECT) override;
    STDMETHOD(Blt)(LPRECT, LPDIRECTDRAWSURFACE, LPRECT, DWORD, LPDDBLTFX) override;
    STDMETHOD(BltBatch)(LPDDBLTBATCH, DWORD, DWORD) override;
    STDMETHOD(BltFast)(DWORD, DWORD, LPDIRECTDRAWSURFACE, LPRECT, DWORD) override;
    STDMETHOD(DeleteAttachedSurface)(DWORD, LPDIRECTDRAWSURFACE) override;
    STDMETHOD(EnumAttachedSurfaces)(LPVOID, LPDDENUMSURFACESCALLBACK) override;
    STDMETHOD(EnumOverlayZOrders)(DWORD, LPVOID, LPDDENUMSURFACESCALLBACK) override;
    STDMETHOD(Flip)(LPDIRECTDRAWSURFACE, DWORD) override;
    STDMETHOD(GetAttachedSurface)(LPDDSCAPS, LPDIRECTDRAWSURFACE*) override;
    STDMETHOD(GetBltStatus)(DWORD) override;
    STDMETHOD(GetCaps)(LPDDSCAPS) override;
    STDMETHOD(GetClipper)(LPDIRECTDRAWCLIPPER*) override;
    STDMETHOD(GetColorKey)(DWORD, LPDDCOLORKEY) override;
    STDMETHOD(GetDC)(HDC*) override;
    STDMETHOD(GetFlipStatus)(DWORD) override;
    STDMETHOD(GetOverlayPosition)(LPLONG, LPLONG) override;
    STDMETHOD(GetPalette)(LPDIRECTDRAWPALETTE*) override;
    STDMETHOD(GetPixelFormat)(LPDDPIXELFORMAT) override;
    STDMETHOD(GetSurfaceDesc)(LPDDSURFACEDESC) override;
    STDMETHOD(Initialize)(LPDIRECTDRAW, LPDDSURFACEDESC) override;
    STDMETHOD(IsLost)() override;
    STDMETHOD(Lock)(LPRECT, LPDDSURFACEDESC, DWORD, HANDLE) override;
    STDMETHOD(ReleaseDC)(HDC) override;
    STDMETHOD(Restore)() override;
    STDMETHOD(SetClipper)(LPDIRECTDRAWCLIPPER) override;
    STDMETHOD(SetColorKey)(DWORD, LPDDCOLORKEY) override;
    STDMETHOD(SetOverlayPosition)(LONG, LONG) override;
    STDMETHOD(SetPalette)(LPDIRECTDRAWPALETTE) override;
    STDMETHOD(Unlock)(LPVOID) override;
    STDMETHOD(UpdateOverlay)(LPRECT, LPDIRECTDRAWSURFACE, LPRECT, DWORD, LPDDOVERLAYFX) override;
    STDMETHOD(UpdateOverlayDisplay)(DWORD) override;
    STDMETHOD(UpdateOverlayZOrder)(DWORD, LPDIRECTDRAWSURFACE) override;

    ~Surface();
};
Surface* AsSurface(IUnknown* p);   // validates against the registry
// Texture handles are small numbers handed out lowest-free-first and recycled when a texture goes away, as
// the drivers of the day did. The game keeps some handles across a race reload and relies on the textures
// recreated in the same order getting the same numbers back.
DWORD TextureHandle(Surface* s);
Surface* SurfaceFromTextureHandle(DWORD h);

// ---------------------------------------------------------------- DirectDraw + Direct3D (one object, four faces)
struct DD2Face : public IDirectDraw2 {
    DDraw* o;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Compact)() override;
    STDMETHOD(CreateClipper)(DWORD, LPDIRECTDRAWCLIPPER*, IUnknown*) override;
    STDMETHOD(CreatePalette)(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*, IUnknown*) override;
    STDMETHOD(CreateSurface)(LPDDSURFACEDESC, LPDIRECTDRAWSURFACE*, IUnknown*) override;
    STDMETHOD(DuplicateSurface)(LPDIRECTDRAWSURFACE, LPDIRECTDRAWSURFACE*) override;
    STDMETHOD(EnumDisplayModes)(DWORD, LPDDSURFACEDESC, LPVOID, LPDDENUMMODESCALLBACK) override;
    STDMETHOD(EnumSurfaces)(DWORD, LPDDSURFACEDESC, LPVOID, LPDDENUMSURFACESCALLBACK) override;
    STDMETHOD(FlipToGDISurface)() override;
    STDMETHOD(GetCaps)(LPDDCAPS, LPDDCAPS) override;
    STDMETHOD(GetDisplayMode)(LPDDSURFACEDESC) override;
    STDMETHOD(GetFourCCCodes)(LPDWORD, LPDWORD) override;
    STDMETHOD(GetGDISurface)(LPDIRECTDRAWSURFACE*) override;
    STDMETHOD(GetMonitorFrequency)(LPDWORD) override;
    STDMETHOD(GetScanLine)(LPDWORD) override;
    STDMETHOD(GetVerticalBlankStatus)(WINBOOL*) override;
    STDMETHOD(Initialize)(GUID*) override;
    STDMETHOD(RestoreDisplayMode)() override;
    STDMETHOD(SetCooperativeLevel)(HWND, DWORD) override;
    STDMETHOD(SetDisplayMode)(DWORD, DWORD, DWORD, DWORD, DWORD) override;
    STDMETHOD(WaitForVerticalBlank)(DWORD, HANDLE) override;
    STDMETHOD(GetAvailableVidMem)(LPDDSCAPS, LPDWORD, LPDWORD) override;
};
struct D3D1Face : public IDirect3D {
    DDraw* o;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Initialize)(REFIID) override;
    STDMETHOD(EnumDevices)(LPD3DENUMDEVICESCALLBACK, void*) override;
    STDMETHOD(CreateLight)(IDirect3DLight**, IUnknown*) override;
    STDMETHOD(CreateMaterial)(IDirect3DMaterial**, IUnknown*) override;
    STDMETHOD(CreateViewport)(IDirect3DViewport**, IUnknown*) override;
    STDMETHOD(FindDevice)(D3DFINDDEVICESEARCH*, D3DFINDDEVICERESULT*) override;
};
struct D3D2Face : public IDirect3D2 {
    DDraw* o;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(EnumDevices)(LPD3DENUMDEVICESCALLBACK, void*) override;
    STDMETHOD(CreateLight)(IDirect3DLight**, IUnknown*) override;
    STDMETHOD(CreateMaterial)(IDirect3DMaterial2**, IUnknown*) override;
    STDMETHOD(CreateViewport)(IDirect3DViewport2**, IUnknown*) override;
    STDMETHOD(FindDevice)(D3DFINDDEVICESEARCH*, D3DFINDDEVICERESULT*) override;
    STDMETHOD(CreateDevice)(REFCLSID, IDirectDrawSurface*, IDirect3DDevice2**) override;
};

struct DDraw : public IDirectDraw {
    LONG ref = 1;
    DD2Face dd2;
    D3D1Face d3d1;
    D3D2Face d3d2;
    DDraw() { dd2.o = this; d3d1.o = this; d3d2.o = this; }
    HRESULT QI(REFIID, void**);
    HRESULT EnumDevicesImpl(LPD3DENUMDEVICESCALLBACK cb, void* ctx, DWORD descSize);

    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Compact)() override;
    STDMETHOD(CreateClipper)(DWORD, LPDIRECTDRAWCLIPPER*, IUnknown*) override;
    STDMETHOD(CreatePalette)(DWORD, LPPALETTEENTRY, LPDIRECTDRAWPALETTE*, IUnknown*) override;
    STDMETHOD(CreateSurface)(LPDDSURFACEDESC, LPDIRECTDRAWSURFACE*, IUnknown*) override;
    STDMETHOD(DuplicateSurface)(LPDIRECTDRAWSURFACE, LPDIRECTDRAWSURFACE*) override;
    STDMETHOD(EnumDisplayModes)(DWORD, LPDDSURFACEDESC, LPVOID, LPDDENUMMODESCALLBACK) override;
    STDMETHOD(EnumSurfaces)(DWORD, LPDDSURFACEDESC, LPVOID, LPDDENUMSURFACESCALLBACK) override;
    STDMETHOD(FlipToGDISurface)() override;
    STDMETHOD(GetCaps)(LPDDCAPS, LPDDCAPS) override;
    STDMETHOD(GetDisplayMode)(LPDDSURFACEDESC) override;
    STDMETHOD(GetFourCCCodes)(LPDWORD, LPDWORD) override;
    STDMETHOD(GetGDISurface)(LPDIRECTDRAWSURFACE*) override;
    STDMETHOD(GetMonitorFrequency)(LPDWORD) override;
    STDMETHOD(GetScanLine)(LPDWORD) override;
    STDMETHOD(GetVerticalBlankStatus)(WINBOOL*) override;
    STDMETHOD(Initialize)(GUID*) override;
    STDMETHOD(RestoreDisplayMode)() override;
    STDMETHOD(SetCooperativeLevel)(HWND, DWORD) override;
    STDMETHOD(SetDisplayMode)(DWORD, DWORD, DWORD) override;
    STDMETHOD(WaitForVerticalBlank)(DWORD, HANDLE) override;
};

// ---------------------------------------------------------------- Direct3D objects
struct Material : public IDirect3DMaterial2 {
    LONG ref = 1;
    D3DMATERIAL m = {};
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(SetMaterial)(D3DMATERIAL*) override;
    STDMETHOD(GetMaterial)(D3DMATERIAL*) override;
    STDMETHOD(GetHandle)(IDirect3DDevice2*, D3DMATERIALHANDLE*) override;
    ~Material();
};
Material* AsMaterial(DWORD handle);

struct Light : public IDirect3DLight {
    LONG ref = 1;
    D3DLIGHT2 l = {};
    bool active = true;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Initialize)(IDirect3D*) override;
    STDMETHOD(SetLight)(D3DLIGHT*) override;
    STDMETHOD(GetLight)(D3DLIGHT*) override;
};

struct Viewport : public IDirect3DViewport2 {
    LONG ref = 1;
    D3DVIEWPORT vp = {};
    D3DMATERIALHANDLE background = 0;
    std::vector<Light*> lights;
    Device* dev = nullptr;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Initialize)(IDirect3D*) override;
    STDMETHOD(GetViewport)(D3DVIEWPORT*) override;
    STDMETHOD(SetViewport)(D3DVIEWPORT*) override;
    STDMETHOD(TransformVertices)(DWORD, D3DTRANSFORMDATA*, DWORD, DWORD*) override;
    STDMETHOD(LightElements)(DWORD, D3DLIGHTDATA*) override;
    STDMETHOD(SetBackground)(D3DMATERIALHANDLE) override;
    STDMETHOD(GetBackground)(D3DMATERIALHANDLE*, WINBOOL*) override;
    STDMETHOD(SetBackgroundDepth)(IDirectDrawSurface*) override;
    STDMETHOD(GetBackgroundDepth)(IDirectDrawSurface**, WINBOOL*) override;
    STDMETHOD(Clear)(DWORD, D3DRECT*, DWORD) override;
    STDMETHOD(AddLight)(IDirect3DLight*) override;
    STDMETHOD(DeleteLight)(IDirect3DLight*) override;
    STDMETHOD(NextLight)(IDirect3DLight*, IDirect3DLight**, DWORD) override;
    STDMETHOD(GetViewport2)(D3DVIEWPORT2*) override;
    STDMETHOD(SetViewport2)(D3DVIEWPORT2*) override;
};

struct Dev1Face : public IDirect3DDevice {
    Device* o;
    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(Initialize)(IDirect3D*, GUID*, D3DDEVICEDESC*) override;
    STDMETHOD(GetCaps)(D3DDEVICEDESC*, D3DDEVICEDESC*) override;
    STDMETHOD(SwapTextureHandles)(IDirect3DTexture*, IDirect3DTexture*) override;
    STDMETHOD(CreateExecuteBuffer)(D3DEXECUTEBUFFERDESC*, IDirect3DExecuteBuffer**, IUnknown*) override;
    STDMETHOD(GetStats)(D3DSTATS*) override;
    STDMETHOD(Execute)(IDirect3DExecuteBuffer*, IDirect3DViewport*, DWORD) override;
    STDMETHOD(AddViewport)(IDirect3DViewport*) override;
    STDMETHOD(DeleteViewport)(IDirect3DViewport*) override;
    STDMETHOD(NextViewport)(IDirect3DViewport*, IDirect3DViewport**, DWORD) override;
    STDMETHOD(Pick)(IDirect3DExecuteBuffer*, IDirect3DViewport*, DWORD, D3DRECT*) override;
    STDMETHOD(GetPickRecords)(DWORD*, D3DPICKRECORD*) override;
    STDMETHOD(EnumTextureFormats)(LPD3DENUMTEXTUREFORMATSCALLBACK, void*) override;
    STDMETHOD(CreateMatrix)(D3DMATRIXHANDLE*) override;
    STDMETHOD(SetMatrix)(D3DMATRIXHANDLE, D3DMATRIX*) override;
    STDMETHOD(GetMatrix)(D3DMATRIXHANDLE, D3DMATRIX*) override;
    STDMETHOD(DeleteMatrix)(D3DMATRIXHANDLE) override;
    STDMETHOD(BeginScene)() override;
    STDMETHOD(EndScene)() override;
    STDMETHOD(GetDirect3D)(IDirect3D**) override;
};

struct Device : public IDirect3DDevice2 {
    LONG ref = 1;
    DDraw* dd = nullptr;
    Surface* rt = nullptr;
    Viewport* cur = nullptr;
    std::vector<Viewport*> viewports;
    DWORD rs[256] = {};
    DWORD ls[16] = {};
    D3DMATRIX world, view, proj;
    bool ramp = false;   // created as the Ramp (mono) software device
    Dev1Face dev1;
    Device();

    STDMETHOD(QueryInterface)(REFIID, void**) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(GetCaps)(D3DDEVICEDESC*, D3DDEVICEDESC*) override;
    STDMETHOD(SwapTextureHandles)(IDirect3DTexture2*, IDirect3DTexture2*) override;
    STDMETHOD(GetStats)(D3DSTATS*) override;
    STDMETHOD(AddViewport)(IDirect3DViewport2*) override;
    STDMETHOD(DeleteViewport)(IDirect3DViewport2*) override;
    STDMETHOD(NextViewport)(IDirect3DViewport2*, IDirect3DViewport2**, DWORD) override;
    STDMETHOD(EnumTextureFormats)(LPD3DENUMTEXTUREFORMATSCALLBACK, void*) override;
    STDMETHOD(BeginScene)() override;
    STDMETHOD(EndScene)() override;
    STDMETHOD(GetDirect3D)(IDirect3D2**) override;
    STDMETHOD(SetCurrentViewport)(IDirect3DViewport2*) override;
    STDMETHOD(GetCurrentViewport)(IDirect3DViewport2**) override;
    STDMETHOD(SetRenderTarget)(IDirectDrawSurface*, DWORD) override;
    STDMETHOD(GetRenderTarget)(IDirectDrawSurface**) override;
    STDMETHOD(Begin)(D3DPRIMITIVETYPE, D3DVERTEXTYPE, DWORD) override;
    STDMETHOD(BeginIndexed)(D3DPRIMITIVETYPE, D3DVERTEXTYPE, void*, DWORD, DWORD) override;
    STDMETHOD(Vertex)(void*) override;
    STDMETHOD(Index)(WORD) override;
    STDMETHOD(End)(DWORD) override;
    STDMETHOD(GetRenderState)(D3DRENDERSTATETYPE, LPDWORD) override;
    STDMETHOD(SetRenderState)(D3DRENDERSTATETYPE, DWORD) override;
    STDMETHOD(GetLightState)(D3DLIGHTSTATETYPE, LPDWORD) override;
    STDMETHOD(SetLightState)(D3DLIGHTSTATETYPE, DWORD) override;
    STDMETHOD(SetTransform)(D3DTRANSFORMSTATETYPE, D3DMATRIX*) override;
    STDMETHOD(GetTransform)(D3DTRANSFORMSTATETYPE, D3DMATRIX*) override;
    STDMETHOD(MultiplyTransform)(D3DTRANSFORMSTATETYPE, D3DMATRIX*) override;
    STDMETHOD(DrawPrimitive)(D3DPRIMITIVETYPE, D3DVERTEXTYPE, void*, DWORD, DWORD) override;
    STDMETHOD(DrawIndexedPrimitive)(D3DPRIMITIVETYPE, D3DVERTEXTYPE, void*, DWORD, WORD*, DWORD, DWORD) override;
    STDMETHOD(SetClipStatus)(D3DCLIPSTATUS*) override;
    STDMETHOD(GetClipStatus)(D3DCLIPSTATUS*) override;
};

// ---------------------------------------------------------------- renderer (emu_render.cpp)
namespace r {
bool Init(HWND hwnd);
bool Ready();
void LayerEnsure(Surface* s);           // GPU colour layer for a screen surface
void DepthEnsure(Surface* z, Surface* rt);
void FreeSurface(Surface* s);
void FlushPunch(Surface* s);
void Present(Surface* front);
void WaitVBlank();
void SwapLayers(Surface* a, Surface* b);
void CopyLayer(Surface* dst, Surface* src);  // full-surface, same size
void ClearLayer(Surface* s);                 // remove all GPU coverage
// Composite a screen surface (CPU + GPU) back into its own pixel format (out has s->pitch * s->h bytes).
void ReadComposite(Surface* s, std::vector<uint8_t>& out);
// Viewport clear: rect in surface pixels; flags D3DCLEAR_TARGET / D3DCLEAR_ZBUFFER.
void Clear(Device* d, const RECT& rc, DWORD flags, uint32_t argb);
void Draw(Device* d, D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, const void* verts, DWORD nv, const WORD* idx, DWORD ni);

// Frame interpolation (engine.cpp): while enabled, every Clear/Draw/punch of a race frame is recorded (tagged
// with the segment engine.cpp sets: 0 before the 3D views, 1 the 3D views, 2 after) and Flip does not present.
// InterpRender(front, live3D) re-shows the last frame: segments 0 and 2 replayed, segment 1 replayed too or, with
// live3D, redrawn live by the game.
extern bool g_interp;
extern volatile long g_offscreenWrites;  // counts game writes to non-screen surfaces (texture uploads)
extern volatile long g_drawCount;
// Optional filter (engine.cpp): returns the vertices to draw (the game's, or a modified copy), or null to drop
// the draw before it is recorded or rendered.
extern const void* (*g_drawFilter)(Device* d, D3DVERTEXTYPE vt, const void* verts, DWORD nv);
extern bool g_videoActive;   // video.cpp is presenting
void ShowVideoFrame(const uint32_t* bgra, UINT w, UINT h);
extern volatile DWORD g_interpStamp;  // GetTickCount() of the last race frame
bool InterpActive();
void InterpFrameDone();               // called by Flip
void SetRecordSegment(int seg);
void PresentDirect(Surface* front);
bool InterpRender(Surface* front, bool (*live3D)());  // live3D returns false to have segment 1 replayed instead
void InterpReset();
void SaveD3DState();     // device render/light states, transforms and materials
void RestoreD3DState();
}

// pixel helpers (emu_ddraw.cpp)
uint32_t ToARGB(Fmt f, uint32_t v, const PALETTEENTRY* pal);

void Log(const char* fmt, ...);
}  // namespace emu

// Entry point used by the DirectDrawCreate hook.
HRESULT EmuDirectDrawCreate(GUID* guid, IDirectDraw** out);
void EmuLoadConfig();
