// Direct3D 11 backend for the DirectDraw / Direct3D 5 emulation.
#include "emu.h"
// d3dtypes.h (DX5) already defined D3DCOLORVALUE; stop dxgitype.h redefining it.
#ifndef D3DCOLORVALUE_DEFINED
#define D3DCOLORVALUE_DEFINED
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <unordered_map>
#include <cstring>
#include <map>
#include <vector>

extern "C" volatile DWORD tfHeartbeat = 0;  // last Present (dllmain's hang watchdog)
namespace emu {

struct GpuLayer {
    ID3D11Texture2D* color = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Texture2D* resolved = nullptr;
    ID3D11ShaderResourceView* resolvedSrv = nullptr;
    ID3D11Texture2D* cpu = nullptr;
    ID3D11ShaderResourceView* cpuSrv = nullptr;
    ID3D11Texture2D* mask = nullptr;
    ID3D11ShaderResourceView* maskSrv = nullptr;
    uint32_t cpuVersion = 0;
};
struct GpuDepth {
    ID3D11Texture2D* tex = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
};
struct GpuTex {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    uint32_t version = 0;
    const void* palPtr = nullptr;
    uint32_t palVersion = 0;
    bool hasAlpha = false;
    bool keyed = false;
};

namespace r {

template <typename T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static ID3D11Device* g_dev = nullptr;
static ID3D11DeviceContext* g_ctx = nullptr;
static IDXGISwapChain* g_sc = nullptr;
static ID3D11RenderTargetView* g_scRtv = nullptr;
static IDXGIOutput* g_output = nullptr;
static UINT g_winW = 0, g_winH = 0, g_rtW = 0, g_rtH = 0, g_samples = 1;
static bool g_ready = false;

static ID3D11VertexShader* g_vsMain = nullptr;
static ID3D11VertexShader* g_vsFull = nullptr;
static ID3D11PixelShader* g_psMain = nullptr;
static ID3D11PixelShader* g_psComp = nullptr;
static ID3D11PixelShader* g_psPunch = nullptr;
static ID3D11PixelShader* g_psSolid = nullptr;
static ID3D11PixelShader* g_psVideo = nullptr;
static ID3D11Texture2D* g_vidTex = nullptr;
static ID3D11ShaderResourceView* g_vidSrv = nullptr;
static UINT g_vidW = 0, g_vidH = 0;
static CRITICAL_SECTION g_presentLock;
bool g_videoActive = false;
static ID3D11InputLayout* g_il = nullptr;
static ID3D11Buffer* g_cbMain = nullptr;
static ID3D11Buffer* g_cbComp = nullptr;
static ID3D11Buffer* g_vb = nullptr;
static ID3D11Buffer* g_ib = nullptr;
static UINT g_vbPos = 0, g_ibPos = 0;
static const UINT kVbSize = 8u << 20, kIbSize = 2u << 20;
static ID3D11Texture2D* g_pal = nullptr;
static ID3D11ShaderResourceView* g_palSrv = nullptr;
static ID3D11SamplerState* g_smpLin = nullptr;
static ID3D11SamplerState* g_smpPoint = nullptr;
static ID3D11BlendState* g_blendNone = nullptr;
static ID3D11BlendState* g_blendNoColor = nullptr;
static ID3D11DepthStencilState* g_depthOff = nullptr;
static ID3D11DepthStencilState* g_depthAlwaysWrite = nullptr;
static ID3D11RasterizerState* g_rasterFull = nullptr;
static std::map<uint32_t, ID3D11BlendState*> g_blends;
static std::map<uint32_t, ID3D11DepthStencilState*> g_depths;
static std::map<uint32_t, ID3D11RasterizerState*> g_rasters;
static std::map<uint32_t, ID3D11SamplerState*> g_samplers;

// readback (ReadComposite)
static ID3D11Texture2D* g_rbTex = nullptr;
static ID3D11RenderTargetView* g_rbRtv = nullptr;
static ID3D11Texture2D* g_rbStage = nullptr;
static UINT g_rbW = 0, g_rbH = 0;
static std::vector<uint8_t> g_lut;
static const void* g_lutPal = nullptr;
static uint32_t g_lutVersion = 0;

struct CBMain {
    float wvp[16];
    float world[16];
    float vpC[4];
    float scr[4];
    uint32_t mode[4];
    float ambient[4];
    float matDiffuse[4];
    float matAmbient[4];
    float matEmissive[4];
    float lightCol[8][4];
    float lightPos[8][4];
    float lightDir[8][4];
    float lightAtt[8][4];
    uint32_t lightInfo[4];
    float fogColor[4];
};
struct CBComp {
    float size[4];   // w, h, -, z
    uint32_t fmt[4];
    float solid[4];
    float map[4];    // origin x, origin y, scale, -
    float rt[4];     // layer w, layer h, mode (0 present / 1 readback), -
};

// Virtual surface pixels -> layer pixels: uniform scale, centred.
struct Mapping { float s, ox, oy; };
static Mapping MapFor(const Surface* s) {
    Mapping m;
    m.s = std::min(float(g_rtW) / s->w, float(g_rtH) / s->h);
    m.ox = (g_rtW - s->w * m.s) / 2;
    m.oy = (g_rtH - s->h * m.s) / 2;
    return m;
}

static const char* kShaders = R"HLSL(
cbuffer CB : register(b0) {
    row_major float4x4 wvp;
    row_major float4x4 world;
    float4 vpC;
    float4 scr;
    uint4 mode;
    float4 ambient;
    float4 matDiffuse;
    float4 matAmbient;
    float4 matEmissive;
    float4 lightCol[8];
    float4 lightPos[8];
    float4 lightDir[8];
    float4 lightAtt[8];
    uint4 lightInfo;   // x = light count, y = vertex fog on
    float4 fogColor;
};
cbuffer CC : register(b1) { float4 csize; uint4 cfmt; float4 csolid; float4 cmap; float4 crt; };
Texture2D tex0 : register(t0);
SamplerState smp0 : register(s0);
Texture2D<uint> cpuT : register(t1);
Texture2D palT : register(t2);
Texture2D gpuT : register(t3);
Texture2D<float> maskT : register(t4);
SamplerState smpLin : register(s1);

struct VSIn { uint4 a : A; uint4 b : B; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; float2 uv : TEXCOORD0; float fog : TEXCOORD1; };
struct FOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };

float4 Unpack(uint c) { return float4((c >> 16) & 255, (c >> 8) & 255, c & 255, c >> 24) / 255.0; }

VSOut VSMain(VSIn i) {
    VSOut o;
    float3 p = asfloat(i.a.xyz);
    o.uv = asfloat(i.b.zw);
    o.fog = 1;
    if (mode.x == 3) {
        float rhw = asfloat(i.a.w);
        float w = (rhw > 0) ? 1.0 / rhw : 1.0;
        float nx = (p.x + 0.5) * scr.x + scr.z;
        float ny = scr.w - (p.y + 0.5) * scr.y;
        o.pos = float4(nx * w, ny * w, saturate(p.z) * w, w);
        o.col = Unpack(i.b.x);
        o.fog = Unpack(i.b.y).a;  // D3D vertex fog: specular alpha
    } else {
        float4 c = mul(float4(p, 1), wvp);
        o.pos = float4(vpC.x * c.w + vpC.z * c.x, vpC.y * c.w + vpC.w * c.y, c.z, c.w);
        if (mode.x == 2) {
            o.col = Unpack(i.b.x);
            o.fog = Unpack(i.b.y).a;
        } else {
            float3 n = float3(asfloat(i.a.w), asfloat(i.b.x), asfloat(i.b.y));
            float3 wn = mul(n, (float3x3)world);
            wn = wn / max(length(wn), 1e-6);
            float3 wp = mul(float4(p, 1), world).xyz;
            bool ramp = (mode.w & 16) != 0;
            float3 md = ramp ? float3(1, 1, 1) : matDiffuse.rgb;
            // Ramp (menu 3D): the game's "point" lights only make sense as directional ones (one sits 500k units
            // away with a 5000 range); lit that way, with a little ambient, the track maps match the original.
            float3 col = ramp ? float3(0.06, 0.06, 0.06) : ambient.rgb * matAmbient.rgb + matEmissive.rgb;
            for (uint k = 0; k < lightInfo.x; ++k) {
                float3 L;
                float att = 1;
                if (lightPos[k].w < 2.5 && !ramp) {
                    // D3D3/5 point light: zero beyond dvRange, attenuation a0 + a1*f + a2*f^2 with f = (R-d)/R.
                    L = lightPos[k].xyz - wp;
                    float dist = length(L);
                    L = L / max(dist, 1e-6);
                    float R = lightAtt[k].w;
                    if (R > 0) {
                        float f = saturate((R - dist) / R);
                        att = dist > R ? 0 : lightAtt[k].x + lightAtt[k].y * f + lightAtt[k].z * f * f;
                    }
                } else { L = -lightDir[k].xyz; L = L / max(length(L), 1e-6); }
                col += lightCol[k].rgb * max(0, dot(wn, L)) * att * md * (ramp ? 0.3 : 1.0);
            }
            o.col = float4(saturate(col), matDiffuse.a);
        }
    }
    return o;
}

// Texture lookup. With texture filtering off (flag 32, 3D only) each texel shows as a solid block: the lookup
// snaps to the texel's centre. Where a texel is smaller than a pixel the mipmaps still average it, from the
// unsnapped gradients, so the distance doesn't shimmer.
float4 Tex(float2 uv) {
    if ((mode.w & 32) == 0) return tex0.Sample(smp0, uv);
    float2 size;
    tex0.GetDimensions(size.x, size.y);
    float2 gx = ddx(uv), gy = ddy(uv);
    float2 px = gx * size, py = gy * size;
    if (max(dot(px, px), dot(py, py)) <= 1) { gx = 0; gy = 0; }  // magnified: exactly one texel
    return tex0.SampleGrad(smp0, (floor(uv * size) + 0.5) / size, gx, gy);
}

float4 PSCore(VSOut i) {
    float4 c = i.col;
    if ((mode.w & 16) != 0) {
        // Ramp (mono) device: vertex colour is an intensity (blue channel for unlit vertices); the colour
        // comes from the texture, or from the current material when untextured.
        float3 I = (mode.x == 1) ? c.rgb : c.bbb;
        float4 base = matDiffuse;
        if (mode.y != 0) {
            float4 t = Tex(i.uv);
            if ((mode.w & 9) != 0 && (mode.w & 2) == 0 && t.a < 0.5) discard;  // ramp: a keyed texture is always transparent (DX3 rule)
            base = float4(t.rgb, ((mode.w & 2) != 0) ? t.a : 1);
        }
        c = float4(base.rgb * I, base.a);
        if ((mode.w & 4) != 0) c.a = 1;
        return c;
    }
    if (mode.y != 0) {
        float4 t = Tex(i.uv);
        uint f = mode.w;
        bool hasAlpha = (f & 2) != 0;
        bool ck = (f & 1) != 0;
        if (!hasAlpha) { if (ck && t.a < 0.5) discard; t.a = 1; }
        else if (ck && (f & 8) != 0 && t.a < 0.004) discard;
        uint b = mode.z;
        if (b == 1 || b == 7) c = t;
        else if (b == 3) c = float4(lerp(c.rgb, t.rgb, t.a), c.a);
        else if (b == 4) c = t * c;
        else if (b == 8) c = float4(saturate(t.rgb + c.rgb), c.a);
        else c = float4(t.rgb * c.rgb, hasAlpha ? t.a : c.a);
    }
    if ((mode.w & 4) != 0) c.a = 1;
    return c;
}

float4 PSMain(VSOut i) : SV_Target {
    float4 c = PSCore(i);
    if (lightInfo.y != 0) c.rgb = lerp(fogColor.rgb, c.rgb, saturate(i.fog));
    return c;
}

FOut VSFull(uint id : SV_VertexID) {
    FOut o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.uv = t;
    o.pos = float4(t * float2(2, -2) + float2(-1, 1), csize.w, 1);
    return o;
}

float3 Decode(uint v) {
    if (cfmt.x == 8) return palT.Load(int3(v & 255, 0, 0)).rgb;
    return float3(((v >> 11) & 31) / 31.0, ((v >> 5) & 63) / 63.0, (v & 31) / 31.0);
}

float4 PSComp(FOut i) : SV_Target {
    float2 P = i.pos.xy;
    float2 C;
    float4 g;
    if (crt.z < 0.5) { C = (P - cmap.xy) / cmap.z; g = gpuT.Load(int3(int2(P), 0)); }
    else { C = P; g = gpuT.Sample(smpLin, (cmap.xy + P * cmap.z) / crt.xy); }
    float3 cpu = float3(0, 0, 0);
    if (C.x >= 0 && C.y >= 0 && C.x < csize.x && C.y < csize.y) cpu = Decode(cpuT.Load(int3(int2(C), 0)));
    return float4(cpu * (1 - g.a) + g.rgb, 1);
}

float4 PSPunch(FOut i) : SV_Target {
    int2 ip = int2(min(i.uv * csize.xy, csize.xy - 1));
    if (maskT.Load(int3(ip, 0)) < 0.5) discard;
    return float4(0, 0, 0, 0);
}

float4 PSSolid(FOut i) : SV_Target { return csolid; }
float4 PSVideo(FOut i) : SV_Target { return float4(tex0.Sample(smpLin, i.uv).rgb, 1); }
)HLSL";

using D3DCompile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                      ID3DBlob**, ID3DBlob**);
static D3DCompile_t g_compile = nullptr;

static ID3DBlob* Compile(const char* entry, const char* target) {
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = g_compile(kShaders, strlen(kShaders), "tocafix", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                           &code, &err);
    if (FAILED(hr)) {
        Log("shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        SafeRelease(err);
        return nullptr;
    }
    SafeRelease(err);
    return code;
}

bool Ready() { return g_ready; }

static ID3D11Buffer* MakeBuffer(UINT size, UINT bind) {
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = size;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = bind;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* b = nullptr;
    g_dev->CreateBuffer(&d, nullptr, &b);
    return b;
}

bool Init(HWND hwnd) {
    if (g_ready) return true;
    RECT rc;
    GetClientRect(hwnd, &rc);
    g_winW = rc.right - rc.left;
    g_winH = rc.bottom - rc.top;
    if (!g_winW || !g_winH) { g_winW = GetSystemMetrics(SM_CXSCREEN); g_winH = GetSystemMetrics(SM_CYSCREEN); }
    // GPU layers cover the whole window; 4:3 content is mapped to the centre at the same scale and Hor+
    // widescreen geometry fills the sides.
    g_rtW = g_winW;
    g_rtH = g_winH;

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!dc) dc = LoadLibraryW(L"d3dcompiler_43.dll");
    if (dc) g_compile = reinterpret_cast<D3DCompile_t>(GetProcAddress(dc, "D3DCompile"));
    if (!g_compile) { Log("d3dcompiler not available"); return false; }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = g_winW;
    sd.BufferDesc.Height = g_winH;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT(4);  // FLIP_DISCARD (Windows 10+)
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &sd, &g_sc,
                                               &g_dev, nullptr, &g_ctx);
    if (FAILED(hr)) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        sd.BufferCount = 1;
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &sd, &g_sc, &g_dev,
                                           nullptr, &g_ctx);
    }
    if (FAILED(hr)) { Log("D3D11CreateDeviceAndSwapChain failed %08lx", (unsigned long)hr); return false; }

    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(g_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev))) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&ad))) {
            IDXGIFactory* f = nullptr;
            if (SUCCEEDED(ad->GetParent(__uuidof(IDXGIFactory), (void**)&f))) { f->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER); f->Release(); }
            DXGI_ADAPTER_DESC ad_desc;
            if (SUCCEEDED(ad->GetDesc(&ad_desc))) {
                char name[128];
                WideCharToMultiByte(CP_UTF8, 0, ad_desc.Description, -1, name, sizeof name, nullptr, nullptr);
                Log("GPU: %s", name);
            }
            ad->Release();
        }
        dxgiDev->Release();
    }
    g_sc->GetContainingOutput(&g_output);

    ID3D11Texture2D* bb = nullptr;
    g_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    g_dev->CreateRenderTargetView(bb, nullptr, &g_scRtv);
    SafeRelease(bb);

    g_samples = 1;
    for (UINT s = (UINT)std::max(1, g_cfg.msaa); s > 1; s /= 2) {
        UINT q = 0;
        if (SUCCEEDED(g_dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, s, &q)) && q > 0) { g_samples = s; break; }
    }

    ID3DBlob* vs = Compile("VSMain", "vs_4_0");
    ID3DBlob* vsf = Compile("VSFull", "vs_4_0");
    ID3DBlob* ps = Compile("PSMain", "ps_4_0");
    ID3DBlob* psc = Compile("PSComp", "ps_4_0");
    ID3DBlob* psp = Compile("PSPunch", "ps_4_0");
    ID3DBlob* pss = Compile("PSSolid", "ps_4_0");
    ID3DBlob* psv = Compile("PSVideo", "ps_4_0");
    if (psv) { g_dev->CreatePixelShader(psv->GetBufferPointer(), psv->GetBufferSize(), nullptr, &g_psVideo); psv->Release(); }
    InitializeCriticalSection(&g_presentLock);
    if (!vs || !vsf || !ps || !psc || !psp || !pss) return false;
    g_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vsMain);
    g_dev->CreateVertexShader(vsf->GetBufferPointer(), vsf->GetBufferSize(), nullptr, &g_vsFull);
    g_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_psMain);
    g_dev->CreatePixelShader(psc->GetBufferPointer(), psc->GetBufferSize(), nullptr, &g_psComp);
    g_dev->CreatePixelShader(psp->GetBufferPointer(), psp->GetBufferSize(), nullptr, &g_psPunch);
    g_dev->CreatePixelShader(pss->GetBufferPointer(), pss->GetBufferSize(), nullptr, &g_psSolid);
    D3D11_INPUT_ELEMENT_DESC il[] = {
        {"A", 0, DXGI_FORMAT_R32G32B32A32_UINT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"B", 0, DXGI_FORMAT_R32G32B32A32_UINT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    g_dev->CreateInputLayout(il, 2, vs->GetBufferPointer(), vs->GetBufferSize(), &g_il);
    for (ID3DBlob* b : {vs, vsf, ps, psc, psp, pss}) b->Release();

    g_cbMain = MakeBuffer(sizeof(CBMain), D3D11_BIND_CONSTANT_BUFFER);
    g_cbComp = MakeBuffer(sizeof(CBComp), D3D11_BIND_CONSTANT_BUFFER);
    g_vb = MakeBuffer(kVbSize, D3D11_BIND_VERTEX_BUFFER);
    g_ib = MakeBuffer(kIbSize, D3D11_BIND_INDEX_BUFFER);

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 256; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_dev->CreateTexture2D(&td, nullptr, &g_pal);
    g_dev->CreateShaderResourceView(g_pal, nullptr, &g_palSrv);

    D3D11_SAMPLER_DESC smp = {};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&smp, &g_smpLin);
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    g_dev->CreateSamplerState(&smp, &g_smpPoint);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dev->CreateBlendState(&bd, &g_blendNone);
    bd.RenderTarget[0].RenderTargetWriteMask = 0;
    g_dev->CreateBlendState(&bd, &g_blendNoColor);
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dsd.DepthEnable = FALSE;
    g_dev->CreateDepthStencilState(&dsd, &g_depthOff);
    dsd.DepthEnable = TRUE;
    dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    g_dev->CreateDepthStencilState(&dsd, &g_depthAlwaysWrite);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    g_dev->CreateRasterizerState(&rd, &g_rasterFull);

    g_ready = true;
    Log("renderer ready: window %ux%u, 3D layer %ux%u, MSAA %ux, anisotropic %dx", g_winW, g_winH, g_rtW, g_rtH, g_samples, g_cfg.aniso);
    return true;
}

// ---------------------------------------------------------------- layers
void LayerEnsure(Surface* s) {
    if (!g_ready || !s || s->layer || !s->IsScreen()) return;
    auto* L = new GpuLayer();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = g_rtW; td.Height = g_rtH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = g_samples;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    g_dev->CreateTexture2D(&td, nullptr, &L->color);
    g_dev->CreateRenderTargetView(L->color, nullptr, &L->rtv);
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    g_dev->CreateTexture2D(&td, nullptr, &L->resolved);
    g_dev->CreateShaderResourceView(L->resolved, nullptr, &L->resolvedSrv);
    td.Width = s->w; td.Height = s->h;
    td.Format = BytesPer(s->fmt) == 1 ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R16_UINT;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_dev->CreateTexture2D(&td, nullptr, &L->cpu);
    g_dev->CreateShaderResourceView(L->cpu, nullptr, &L->cpuSrv);
    td.Format = DXGI_FORMAT_R8_UNORM;
    g_dev->CreateTexture2D(&td, nullptr, &L->mask);
    g_dev->CreateShaderResourceView(L->mask, nullptr, &L->maskSrv);
    float zero[4] = {0, 0, 0, 0};
    g_ctx->ClearRenderTargetView(L->rtv, zero);
    s->layer = L;
}

void DepthEnsure(Surface* z, Surface*) {
    if (!g_ready || !z || z->depth) return;
    auto* D = new GpuDepth();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = g_rtW; td.Height = g_rtH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.SampleDesc.Count = g_samples;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    g_dev->CreateTexture2D(&td, nullptr, &D->tex);
    g_dev->CreateDepthStencilView(D->tex, nullptr, &D->dsv);
    g_ctx->ClearDepthStencilView(D->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    z->depth = D;
}

void FreeSurface(Surface* s) {
    if (s->layer) {
        GpuLayer* L = s->layer;
        SafeRelease(L->color); SafeRelease(L->rtv); SafeRelease(L->resolved); SafeRelease(L->resolvedSrv);
        SafeRelease(L->cpu); SafeRelease(L->cpuSrv); SafeRelease(L->mask); SafeRelease(L->maskSrv);
        delete L;
        s->layer = nullptr;
    }
    if (s->depth) { SafeRelease(s->depth->tex); SafeRelease(s->depth->dsv); delete s->depth; s->depth = nullptr; }
    if (s->tex) { SafeRelease(s->tex->tex); SafeRelease(s->tex->srv); delete s->tex; s->tex = nullptr; }
}

static void SetViewportPx(float x, float y, float w, float h) {
    D3D11_VIEWPORT v = {x, y, w, h, 0.0f, 1.0f};
    g_ctx->RSSetViewports(1, &v);
}

static void SetComp(float w, float h, uint32_t fmt, const float* solid = nullptr, float z = 0, const Mapping* map = nullptr,
                    float mode = 0) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_cbComp, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    CBComp c = {};
    c.size[0] = w; c.size[1] = h; c.size[3] = z;
    c.fmt[0] = fmt;
    if (solid) memcpy(c.solid, solid, sizeof c.solid);
    if (map) { c.map[0] = map->ox; c.map[1] = map->oy; c.map[2] = map->s; }
    c.rt[0] = float(g_rtW); c.rt[1] = float(g_rtH); c.rt[2] = mode;
    memcpy(m.pData, &c, sizeof c);
    g_ctx->Unmap(g_cbComp, 0);
}

static void FullscreenPass() {
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_vsFull, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_cbComp);
    g_ctx->PSSetConstantBuffers(1, 1, &g_cbComp);
    g_ctx->RSSetState(g_rasterFull);
    g_ctx->Draw(3, 0);
}

static void UnbindSrvs() {
    ID3D11ShaderResourceView* none[5] = {};
    g_ctx->PSSetShaderResources(0, 5, none);
}

void RecPunch(Surface* s);
void FlushPunch(Surface* s) {
    if (!s || !s->punchDirty) return;
    RecPunch(s);
    s->punchDirty = false;
    if (!g_ready) { std::fill(s->punch.begin(), s->punch.end(), 0); return; }
    LayerEnsure(s);
    GpuLayer* L = s->layer;
    if (!L || s->punch.size() != size_t(s->w) * s->h) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_ctx->Map(L->mask, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (DWORD y = 0; y < s->h; ++y) {
            uint8_t* d = static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
            const uint8_t* p = &s->punch[size_t(y) * s->w];
            for (DWORD x = 0; x < s->w; ++x) d[x] = p[x] ? 255 : 0;
        }
        g_ctx->Unmap(L->mask, 0);
    }
    std::fill(s->punch.begin(), s->punch.end(), 0);
    UnbindSrvs();
    g_ctx->OMSetRenderTargets(1, &L->rtv, nullptr);
    g_ctx->OMSetBlendState(g_blendNone, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depthOff, 0);
    Mapping mp = MapFor(s);
    SetViewportPx(mp.ox, mp.oy, s->w * mp.s, s->h * mp.s);
    SetComp(float(s->w), float(s->h), 0);
    g_ctx->PSSetShader(g_psPunch, nullptr, 0);
    g_ctx->PSSetShaderResources(4, 1, &L->maskSrv);
    FullscreenPass();
    UnbindSrvs();
}

static void UploadCpu(Surface* s) {
    GpuLayer* L = s->layer;
    if (!L || L->cpuVersion == s->version || s->mem.empty()) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(L->cpu, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    size_t rowBytes = size_t(s->w) * BytesPer(s->fmt);
    for (DWORD y = 0; y < s->h; ++y) memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch, s->Row(y), rowBytes);
    g_ctx->Unmap(L->cpu, 0);
    L->cpuVersion = s->version;
}

static void UploadPalette(Surface* s) {
    if (s->fmt != Fmt::Pal8) return;
    const PALETTEENTRY* p = s->EffectivePalette();
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_pal, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    uint8_t* d = static_cast<uint8_t*>(m.pData);
    for (int i = 0; i < 256; ++i) { d[i * 4] = p[i].peRed; d[i * 4 + 1] = p[i].peGreen; d[i * 4 + 2] = p[i].peBlue; d[i * 4 + 3] = 255; }
    g_ctx->Unmap(g_pal, 0);
}

// Draw CPU layer + resolved GPU layer of `s` into the currently bound render target / viewport.
static void Composite(Surface* s, float mode) {
    GpuLayer* L = s->layer;
    Mapping mp = MapFor(s);
    UploadCpu(s);
    UploadPalette(s);
    g_ctx->ResolveSubresource(L->resolved, 0, L->color, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    g_ctx->OMSetBlendState(g_blendNone, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(g_depthOff, 0);
    SetComp(float(s->w), float(s->h), s->fmt == Fmt::Pal8 ? 8 : 16, nullptr, 0, &mp, mode);
    g_ctx->PSSetShader(g_psComp, nullptr, 0);
    ID3D11ShaderResourceView* srvs[3] = {L->cpuSrv, g_palSrv, L->resolvedSrv};
    g_ctx->PSSetShaderResources(1, 3, srvs);
    g_ctx->PSSetSamplers(1, 1, &g_smpLin);
    FullscreenPass();
    UnbindSrvs();
}

static bool g_interpPresenting = false;
volatile long g_offscreenWrites = 0;
bool g_interp = false;
volatile DWORD g_interpStamp = 0;
bool InterpActive() { return g_interp && GetTickCount() - g_interpStamp < 250; }
void Present(Surface* front) {
    if (!g_ready || !front) return;
    if (g_videoActive) { g_primaryDirty = true; return; }  // video.cpp owns the screen
    if (InterpActive() && !g_interpPresenting) { g_primaryDirty = true; return; }  // engine.cpp presents
    LayerEnsure(front);
    if (!front->layer) return;
    FlushPunch(front);
    UnbindSrvs();
    g_ctx->OMSetRenderTargets(1, &g_scRtv, nullptr);
    float black[4] = {0, 0, 0, 1};
    g_ctx->ClearRenderTargetView(g_scRtv, black);
    SetViewportPx(0, 0, float(g_winW), float(g_winH));
    Composite(front, 0);
    g_sc->Present(g_cfg.vsync ? 1 : 0, 0);
    tfHeartbeat = GetTickCount();
    g_primaryDirty = false;
}

// Show one decoded video frame (BGRA) fitted 4:3 into the window. Called from the video thread while the game
// sits in its message loop waiting for MCI to finish.
void ShowVideoFrame(const uint32_t* px, UINT w, UINT h) {
    if (!g_ready || !g_psVideo) return;
    EnterCriticalSection(&g_presentLock);
    if (!g_vidTex || g_vidW != w || g_vidH != h) {
        SafeRelease(g_vidSrv);
        SafeRelease(g_vidTex);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        g_dev->CreateTexture2D(&td, nullptr, &g_vidTex);
        if (g_vidTex) g_dev->CreateShaderResourceView(g_vidTex, nullptr, &g_vidSrv);
        g_vidW = w; g_vidH = h;
    }
    if (g_vidTex && px) {
        g_ctx->UpdateSubresource(g_vidTex, 0, nullptr, px, w * 4, 0);
        UnbindSrvs();
        g_ctx->OMSetRenderTargets(1, &g_scRtv, nullptr);
        float black[4] = {0, 0, 0, 1};
        g_ctx->ClearRenderTargetView(g_scRtv, black);
        float W = float(g_winW), H = float(g_winH), vw = W, vh = W * 3 / 4;
        if (vh > H) { vh = H; vw = H * 4 / 3; }
        SetViewportPx((W - vw) / 2, (H - vh) / 2, vw, vh);
        g_ctx->OMSetBlendState(g_blendNone, nullptr, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(g_depthOff, 0);
        SetComp(float(w), float(h), 0);
        g_ctx->PSSetShader(g_psVideo, nullptr, 0);
        g_ctx->PSSetShaderResources(0, 1, &g_vidSrv);
        g_ctx->PSSetSamplers(1, 1, &g_smpLin);
        FullscreenPass();
        UnbindSrvs();
        HRESULT hr = g_sc->Present(1, 0);
        static int logged = 0;
        if (logged++ < 2) Log("video frame presented %ux%u into %ux%u: hr=0x%08lx", w, h, g_winW, g_winH, (unsigned long)hr);
    }
    LeaveCriticalSection(&g_presentLock);
}

void WaitVBlank() {
    if (g_output) g_output->WaitForVBlank();
    else Sleep(16);
}

void SwapLayers(Surface* a, Surface* b) {
    LayerEnsure(a);
    LayerEnsure(b);
    std::swap(a->layer, b->layer);
}

void CopyLayer(Surface* dst, Surface* src) {
    LayerEnsure(dst);
    LayerEnsure(src);
    if (!dst->layer || !src->layer) return;
    g_ctx->CopyResource(dst->layer->color, src->layer->color);
}

void ClearLayer(Surface* s) {
    if (!s->layer) return;
    float zero[4] = {0, 0, 0, 0};
    g_ctx->ClearRenderTargetView(s->layer->rtv, zero);
}

static uint8_t NearestIndex(const PALETTEENTRY* p, int r, int g, int b) {
    int best = 0, bd = INT32_MAX;
    for (int i = 0; i < 256; ++i) {
        int dr = r - p[i].peRed, dg = g - p[i].peGreen, db = b - p[i].peBlue;
        int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (d < bd) { bd = d; best = i; }
    }
    return uint8_t(best);
}

void ReadComposite(Surface* s, std::vector<uint8_t>& out) {
    out = s->mem;
    if (!g_ready) return;
    LayerEnsure(s);
    if (!s->layer) return;
    FlushPunch(s);
    if (g_rbW != s->w || g_rbH != s->h) {
        SafeRelease(g_rbTex); SafeRelease(g_rbRtv); SafeRelease(g_rbStage);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = s->w; td.Height = s->h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        g_dev->CreateTexture2D(&td, nullptr, &g_rbTex);
        g_dev->CreateRenderTargetView(g_rbTex, nullptr, &g_rbRtv);
        td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        g_dev->CreateTexture2D(&td, nullptr, &g_rbStage);
        g_rbW = s->w; g_rbH = s->h;
    }
    UnbindSrvs();
    g_ctx->OMSetRenderTargets(1, &g_rbRtv, nullptr);
    SetViewportPx(0, 0, float(s->w), float(s->h));
    Composite(s, 1);
    g_ctx->CopyResource(g_rbStage, g_rbTex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_rbStage, 0, D3D11_MAP_READ, 0, &m))) return;
    const PALETTEENTRY* pal = s->EffectivePalette();
    if (s->fmt == Fmt::Pal8) {
        uint32_t pv = (s->pal ? s->pal->version : 0) ^ (g_primary && g_primary->pal ? g_primary->pal->version * 7919u : 0);
        if (g_lut.size() != 32768 || g_lutPal != pal || g_lutVersion != pv) {
            g_lut.resize(32768);
            for (int i = 0; i < 32768; ++i) g_lut[i] = NearestIndex(pal, ((i >> 10) & 31) << 3, ((i >> 5) & 31) << 3, (i & 31) << 3);
            g_lutPal = pal;
            g_lutVersion = pv;
        }
    }
    for (DWORD y = 0; y < s->h; ++y) {
        const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* dst = out.data() + size_t(y) * s->pitch;
        for (DWORD x = 0; x < s->w; ++x) {
            int r = src[x * 4], g = src[x * 4 + 1], b = src[x * 4 + 2];
            if (s->fmt == Fmt::Pal8) dst[x] = g_lut[((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)];
            else reinterpret_cast<uint16_t*>(dst)[x] = uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
    g_ctx->Unmap(g_rbStage, 0);
}

// ---------------------------------------------------------------- textures
static GpuTex* TexFor(Surface* t) {
    if (!t || t->mem.empty()) return nullptr;
    const PALETTEENTRY* pal = t->EffectivePalette();
    uint32_t palVer = t->fmt == Fmt::Pal8 ? (t->pal ? t->pal->version : (g_primary && g_primary->pal ? g_primary->pal->version : 0)) : 0;
    GpuTex* G = t->tex;
    if (G && G->version == t->version && G->palPtr == (t->fmt == Fmt::Pal8 ? (const void*)pal : nullptr) && G->palVersion == palVer) return G;
    if (!G) { G = new GpuTex(); t->tex = G; }
    if (!G->tex || G->w != t->w || G->h != t->h) {
        SafeRelease(G->tex);
        SafeRelease(G->srv);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = t->w; td.Height = t->h; td.MipLevels = 0; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &G->tex))) return nullptr;
        g_dev->CreateShaderResourceView(G->tex, nullptr, &G->srv);
        G->w = t->w;
        G->h = t->h;
    }
    std::vector<uint32_t> px(size_t(t->w) * t->h);
    uint32_t klo = t->key.dwColorSpaceLowValue, khi = std::max(t->key.dwColorSpaceHighValue, t->key.dwColorSpaceLowValue);
    bool keyed = false;
    int bpp = BytesPer(t->fmt);
    for (DWORD y = 0; y < t->h; ++y) {
        const uint8_t* row = t->Row(y);
        for (DWORD x = 0; x < t->w; ++x) {
            uint32_t v = bpp == 1 ? row[x] : reinterpret_cast<const uint16_t*>(row)[x];
            uint32_t c = ToARGB(t->fmt, v, pal);
            if (t->hasKey && v >= klo && v <= khi) { c &= 0x00FFFFFF; keyed = true; }
            px[size_t(y) * t->w + x] = c;
        }
    }
    g_ctx->UpdateSubresource(G->tex, 0, nullptr, px.data(), t->w * 4, 0);
    g_ctx->GenerateMips(G->srv);
    G->version = t->version;
    G->palPtr = t->fmt == Fmt::Pal8 ? (const void*)pal : nullptr;
    G->palVersion = palVer;
    G->hasAlpha = t->fmt == Fmt::A4R4G4B4 || t->fmt == Fmt::A1R5G5B5;
    G->keyed = keyed;
    return G;
}

// ---------------------------------------------------------------- state objects
static D3D11_BLEND MapBlend(DWORD b) {
    switch (b) {
    case D3DBLEND_ZERO: return D3D11_BLEND_ZERO;
    case D3DBLEND_ONE: return D3D11_BLEND_ONE;
    case D3DBLEND_SRCCOLOR: return D3D11_BLEND_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR: return D3D11_BLEND_INV_SRC_COLOR;
    case D3DBLEND_SRCALPHA: return D3D11_BLEND_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3DBLEND_DESTALPHA: return D3D11_BLEND_DEST_ALPHA;
    case D3DBLEND_INVDESTALPHA: return D3D11_BLEND_INV_DEST_ALPHA;
    case D3DBLEND_DESTCOLOR: return D3D11_BLEND_DEST_COLOR;
    case D3DBLEND_INVDESTCOLOR: return D3D11_BLEND_INV_DEST_COLOR;
    case D3DBLEND_SRCALPHASAT: return D3D11_BLEND_SRC_ALPHA_SAT;
    default: return D3D11_BLEND_ONE;
    }
}

static ID3D11BlendState* BlendFor(bool enable, DWORD src, DWORD dst) {
    if (src == D3DBLEND_BOTHSRCALPHA) { src = D3DBLEND_SRCALPHA; dst = D3DBLEND_INVSRCALPHA; }
    if (src == D3DBLEND_BOTHINVSRCALPHA) { src = D3DBLEND_INVSRCALPHA; dst = D3DBLEND_SRCALPHA; }
    uint32_t key = (enable ? 1u : 0u) | (src << 1) | (dst << 9);
    auto it = g_blends.find(key);
    if (it != g_blends.end()) return it->second;
    D3D11_BLEND_DESC bd = {};
    auto& t = bd.RenderTarget[0];
    t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (enable) {
        t.BlendEnable = TRUE;
        t.SrcBlend = MapBlend(src);
        t.DestBlend = MapBlend(dst);
        t.BlendOp = D3D11_BLEND_OP_ADD;
        // Alpha channel accumulates GPU-layer coverage.
        t.SrcBlendAlpha = D3D11_BLEND_ONE;
        t.DestBlendAlpha = D3D11_BLEND_ONE;
        t.BlendOpAlpha = D3D11_BLEND_OP_MAX;
    }
    ID3D11BlendState* s = nullptr;
    g_dev->CreateBlendState(&bd, &s);
    g_blends[key] = s;
    return s;
}

static ID3D11DepthStencilState* DepthFor(bool enable, bool write, DWORD func) {
    uint32_t key = (enable ? 1u : 0u) | (write ? 2u : 0u) | (func << 2);
    auto it = g_depths.find(key);
    if (it != g_depths.end()) return it->second;
    D3D11_DEPTH_STENCIL_DESC d = {};
    d.DepthEnable = enable;
    d.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = (func >= 1 && func <= 8) ? D3D11_COMPARISON_FUNC(func) : D3D11_COMPARISON_LESS_EQUAL;
    ID3D11DepthStencilState* s = nullptr;
    g_dev->CreateDepthStencilState(&d, &s);
    g_depths[key] = s;
    return s;
}

static ID3D11RasterizerState* RasterFor(DWORD cull, DWORD fill) {
    uint32_t key = cull | (fill << 4);
    auto it = g_rasters.find(key);
    if (it != g_rasters.end()) return it->second;
    D3D11_RASTERIZER_DESC d = {};
    d.FillMode = fill == D3DFILL_WIREFRAME ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    d.CullMode = cull == D3DCULL_CW ? D3D11_CULL_FRONT : (cull == D3DCULL_CCW ? D3D11_CULL_BACK : D3D11_CULL_NONE);
    d.DepthClipEnable = TRUE;
    d.ScissorEnable = TRUE;
    d.MultisampleEnable = g_samples > 1;
    d.AntialiasedLineEnable = FALSE;
    ID3D11RasterizerState* s = nullptr;
    g_dev->CreateRasterizerState(&d, &s);
    g_rasters[key] = s;
    return s;
}

static ID3D11SamplerState* SamplerFor(bool threeD, DWORD mag, DWORD address) {
    bool linear = mag != D3DFILTER_NEAREST;
    uint32_t key = (threeD ? 1u : 0u) | (linear ? 2u : 0u) | (address << 2);
    auto it = g_samplers.find(key);
    if (it != g_samplers.end()) return it->second;
    D3D11_SAMPLER_DESC d = {};
    if (threeD) {
        // 3D geometry: always trilinear/anisotropic with mipmaps.
        d.Filter = g_cfg.aniso > 1 ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        d.MaxAnisotropy = g_cfg.aniso;
        d.MaxLOD = D3D11_FLOAT32_MAX;
    } else {
        // Pre-transformed (2D / HUD): keep the game's filter, no mipmaps.
        d.Filter = linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        d.MaxLOD = 0;
    }
    D3D11_TEXTURE_ADDRESS_MODE am = address == D3DTADDRESS_CLAMP ? D3D11_TEXTURE_ADDRESS_CLAMP
                                  : address == D3DTADDRESS_MIRROR ? D3D11_TEXTURE_ADDRESS_MIRROR
                                                                 : D3D11_TEXTURE_ADDRESS_WRAP;
    d.AddressU = d.AddressV = d.AddressW = am;
    ID3D11SamplerState* s = nullptr;
    g_dev->CreateSamplerState(&d, &s);
    g_samplers[key] = s;
    return s;
}

static void MatMul(const D3DMATRIX& a, const D3DMATRIX& b, float* o) {
    const float* A = &a._11; const float* B = &b._11;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            o[i * 4 + j] = A[i * 4] * B[j] + A[i * 4 + 1] * B[4 + j] + A[i * 4 + 2] * B[8 + j] + A[i * 4 + 3] * B[12 + j];
}

static void ColorF(DWORD argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.f; o[1] = ((argb >> 8) & 255) / 255.f; o[2] = (argb & 255) / 255.f; o[3] = (argb >> 24) / 255.f;
}

static RECT ScaledRect(Surface* rt, const RECT& r) {
    Mapping mp = MapFor(rt);
    RECT o;
    o.left = LONG(std::floor(mp.ox + std::max<LONG>(r.left, 0) * mp.s));
    o.top = LONG(std::floor(mp.oy + std::max<LONG>(r.top, 0) * mp.s));
    o.right = LONG(std::ceil(mp.ox + std::min<LONG>(r.right, rt->w) * mp.s));
    o.bottom = LONG(std::ceil(mp.oy + std::min<LONG>(r.bottom, rt->h) * mp.s));
    return o;
}

void RecClear(Device* d, const RECT& rc, DWORD flags, uint32_t argb);
void Clear(Device* d, const RECT& rc, DWORD flags, uint32_t argb) {
    if (!g_ready || !d->rt) return;
    RecClear(d, rc, flags, argb);
    Surface* rt = d->rt;
    LayerEnsure(rt);
    if (!rt->layer) return;
    FlushPunch(rt);
    GpuDepth* D = rt->zbuf ? rt->zbuf->depth : nullptr;
    if (rt->zbuf && !D) { DepthEnsure(rt->zbuf, rt); D = rt->zbuf->depth; }
    bool full = rc.left <= 0 && rc.top <= 0 && rc.right >= (LONG)rt->w && rc.bottom >= (LONG)rt->h;
    float col[4];
    ColorF(argb, col);
    col[3] = 1;
    if (full) {
        if (flags & D3DCLEAR_TARGET) g_ctx->ClearRenderTargetView(rt->layer->rtv, col);
        if ((flags & D3DCLEAR_ZBUFFER) && D) g_ctx->ClearDepthStencilView(D->dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        return;
    }
    RECT s = ScaledRect(rt, rc);
    if (s.right <= s.left || s.bottom <= s.top) return;
    UnbindSrvs();
    g_ctx->OMSetRenderTargets(1, &rt->layer->rtv, D ? D->dsv : nullptr);
    SetViewportPx(float(s.left), float(s.top), float(s.right - s.left), float(s.bottom - s.top));
    g_ctx->PSSetShader(g_psSolid, nullptr, 0);
    bool target = (flags & D3DCLEAR_TARGET) != 0, z = (flags & D3DCLEAR_ZBUFFER) && D;
    g_ctx->OMSetBlendState(target ? g_blendNone : g_blendNoColor, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(z ? g_depthAlwaysWrite : g_depthOff, 0);
    SetComp(1, 1, 0, col, 1.0f);
    FullscreenPass();
}


// ---------------------------------------------------------------- frame recording / interpolation
namespace {
struct Op {
    int kind = 0;  // 0 clear, 1 draw, 2 punch
    std::vector<uint8_t> dev;  // raw copy of the Device state
    Surface* rt = nullptr;
    RECT rc = {};
    DWORD flags = 0;
    uint32_t argb = 0;
    D3DPRIMITIVETYPE pt = D3DPT_TRIANGLELIST;
    D3DVERTEXTYPE vt = D3DVT_TLVERTEX;
    std::vector<uint32_t> verts;  // 8 dwords per vertex
    std::vector<WORD> idx;
    std::vector<uint8_t> punch;
    uint64_t key = 0;
    bool textured = false;
    int seg = 0;
};
std::vector<Op> g_opsCur, g_opsLast, g_opsPrev;
int g_seg = 0;
bool g_replaying = false;
std::vector<uint32_t> g_tmpVerts;

bool Recording() { return InterpActive() && !g_replaying; }
void RecDevice(Op& o, Device* d) {
    o.dev.assign(reinterpret_cast<uint8_t*>(d), reinterpret_cast<uint8_t*>(d) + sizeof(Device));
    o.rt = d->rt;
}
Device* DevOf(Op& o) { return reinterpret_cast<Device*>(o.dev.data()); }
}  // namespace

void RecClear(Device* d, const RECT& rc, DWORD flags, uint32_t argb) {
    if (!Recording()) return;
    Op o;
    o.kind = 0;
    RecDevice(o, d);
    o.seg = g_seg;
    o.rc = rc;
    o.flags = flags;
    o.argb = argb;
    g_opsCur.push_back(std::move(o));
}
void RecDraw(Device* d, D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, const void* verts, DWORD nv, const WORD* idx, DWORD ni) {
    if (!Recording()) return;
    Op o;
    o.kind = 1;
    RecDevice(o, d);
    o.seg = g_seg;
    o.pt = pt;
    o.vt = vt;
    o.verts.assign(static_cast<const uint32_t*>(verts), static_cast<const uint32_t*>(verts) + size_t(nv) * 8);
    if (idx && ni) o.idx.assign(idx, idx + ni);
    o.textured = d->rs[D3DRENDERSTATE_TEXTUREHANDLE] != 0;
    o.key = uint64_t(vt) | uint64_t(pt) << 4 | uint64_t(nv) << 8 | uint64_t(ni) << 24 | uint64_t(d->rs[D3DRENDERSTATE_TEXTUREHANDLE]) << 40;
    g_opsCur.push_back(std::move(o));
}
void RecPunch(Surface* s) {
    if (!Recording() || !s->punchDirty) return;
    Op o;
    o.kind = 2;
    o.rt = s;
    o.seg = g_seg;
    o.punch = s->punch;
    g_opsCur.push_back(std::move(o));
}

void SetRecordSegment(int seg) {
    // Pending CPU writes belong to the segment they were made in, not to whichever draw flushes them next.
    if (g_primary) {
        FlushPunch(g_primary);
        FlushPunch(g_primary->back);
    }
    g_seg = seg;
}

void InterpFrameDone() {
    g_opsPrev.swap(g_opsLast);
    g_opsLast.swap(g_opsCur);
    g_opsCur.clear();
    g_seg = 0;
}

// Re-show the last game frame, optionally with its 3D part drawn live (engine.cpp): the frame's recorded
// draws are replayed in three segments - before the game's 3D views (0), the 3D views (1), after them (2: HUD,
// overlays). With live3D, segment 1 is skipped and live3D() is called in its place, so the game redraws its
// scene (with interpolated object transforms) straight into the back buffer.
void ReplayOp(Op& o, Surface* front, Surface* back) {
    if (o.kind == 2) {
        if (o.rt == back || o.rt == front) {
            back->punch = o.punch;
            back->punchDirty = true;
            FlushPunch(back);
        }
        return;
    }
    Device* d = DevOf(o);
    Surface* keep = d->rt;
    d->rt = back;
    if (o.kind == 0) Clear(d, o.rc, o.flags, o.argb);
    else Draw(d, o.pt, o.vt, o.verts.data(), DWORD(o.verts.size() / 8), o.idx.empty() ? nullptr : o.idx.data(), DWORD(o.idx.size()));
    d->rt = keep;
}

// New screen surfaces (a mode change): drop frames recorded on the old ones, so they are never replayed.
void InterpReset() {
    g_opsCur.clear();
    g_opsLast.clear();
    g_opsPrev.clear();
    g_seg = 0;
    g_replaying = false;
    g_interpStamp = 0;
}
// Show the current front buffer as drawn (when there is no recorded frame to re-show).
void PresentDirect(Surface* front) {
    g_interpPresenting = true;
    Present(front);
    g_interpPresenting = false;
}
bool InterpRender(Surface* front, bool (*live3D)()) {
    if (!g_ready || !front || !front->back || g_opsLast.empty()) return false;
    Surface* back = front->back;
    g_replaying = true;
    for (Op& o : g_opsLast)
        if (o.seg == 0) ReplayOp(o, front, back);
    if (!live3D || !live3D())
        for (Op& o : g_opsLast)
            if (o.seg == 1) ReplayOp(o, front, back);
    FlushPunch(back);
    for (Op& o : g_opsLast)
        if (o.seg == 2) ReplayOp(o, front, back);
    g_replaying = false;
    // The re-rendered frame is in back's layer; show it with front's CPU pixels.
    std::swap(front->layer, back->layer);
    g_interpPresenting = true;
    Present(front);
    g_interpPresenting = false;
    std::swap(front->layer, back->layer);
    return true;
}

// ---------------------------------------------------------------- draw
volatile long g_drawCount = 0;
const void* (*g_drawFilter)(Device* d, D3DVERTEXTYPE vt, const void* verts, DWORD nv) = nullptr;
void Draw(Device* d, D3DPRIMITIVETYPE pt, D3DVERTEXTYPE vt, const void* verts, DWORD nv, const WORD* idx, DWORD ni) {
    ++g_drawCount;
    if (!g_ready || !d->rt || !verts || !nv) return;
    if (g_drawFilter && !(verts = g_drawFilter(d, vt, verts, nv))) return;
    RecDraw(d, pt, vt, verts, nv, idx, ni);
    Surface* rt = d->rt;
    LayerEnsure(rt);
    if (!rt->layer) return;
    FlushPunch(rt);
    GpuDepth* D = rt->zbuf ? rt->zbuf->depth : nullptr;
    if (rt->zbuf && !D) { DepthEnsure(rt->zbuf, rt); D = rt->zbuf->depth; }
    bool z = d->rs[D3DRENDERSTATE_ZENABLE] && D;

    // Topology, converting fans to lists.
    D3D11_PRIMITIVE_TOPOLOGY topo;
    std::vector<WORD> fan;
    switch (pt) {
    case D3DPT_POINTLIST: topo = D3D11_PRIMITIVE_TOPOLOGY_POINTLIST; break;
    case D3DPT_LINELIST: topo = D3D11_PRIMITIVE_TOPOLOGY_LINELIST; break;
    case D3DPT_LINESTRIP: topo = D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
    case D3DPT_TRIANGLESTRIP: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
    case D3DPT_TRIANGLEFAN: {
        topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        DWORD n = idx ? ni : nv;
        for (DWORD i = 1; i + 1 < n; ++i) {
            fan.push_back(idx ? idx[0] : 0);
            fan.push_back(idx ? idx[i] : WORD(i));
            fan.push_back(idx ? idx[i + 1] : WORD(i + 1));
        }
        idx = fan.data();
        ni = DWORD(fan.size());
        if (!ni) return;
        break;
    }
    default: topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
    }

    // Vertices (all DX5 vertex types are 32 bytes).
    UINT vbytes = nv * 32;
    if (vbytes > kVbSize) return;
    D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vbPos + vbytes > kVbSize) { g_vbPos = 0; mapType = D3D11_MAP_WRITE_DISCARD; }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_ctx->Map(g_vb, 0, mapType, 0, &m))) return;
    memcpy(static_cast<uint8_t*>(m.pData) + g_vbPos, verts, vbytes);
    g_ctx->Unmap(g_vb, 0);
    UINT stride = 32, offset = g_vbPos;
    g_vbPos += vbytes;
    g_ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &offset);
    UINT ibOffset = 0;
    if (idx) {
        UINT ibytes = ni * 2;
        if (ibytes > kIbSize) return;
        mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
        if (g_ibPos + ibytes > kIbSize) { g_ibPos = 0; mapType = D3D11_MAP_WRITE_DISCARD; }
        if (FAILED(g_ctx->Map(g_ib, 0, mapType, 0, &m))) return;
        memcpy(static_cast<uint8_t*>(m.pData) + g_ibPos, idx, ibytes);
        g_ctx->Unmap(g_ib, 0);
        ibOffset = g_ibPos;
        g_ibPos += (ibytes + 3) & ~3u;
        g_ctx->IASetIndexBuffer(g_ib, DXGI_FORMAT_R16_UINT, ibOffset);
    }

    // Constants.
    CBMain cb = {};
    D3DMATRIX wv;
    float tmp[16];
    MatMul(d->world, d->view, tmp);
    memcpy(&wv, tmp, sizeof tmp);
    MatMul(wv, d->proj, cb.wvp);
    memcpy(cb.world, &d->world, sizeof cb.world);
    D3DVIEWPORT vp = {};
    if (d->cur) vp = d->cur->vp;
    if (!vp.dwWidth || !vp.dwHeight) { vp.dwX = 0; vp.dwY = 0; vp.dwWidth = rt->w; vp.dwHeight = rt->h; vp.dvScaleX = rt->w / 2.f; vp.dvScaleY = rt->h / 2.f; }
    Mapping mp = MapFor(rt);
    cb.scr[0] = 2 * mp.s / g_rtW;
    cb.scr[1] = 2 * mp.s / g_rtH;
    cb.scr[2] = 2 * mp.ox / g_rtW - 1;
    cb.scr[3] = 1 - 2 * mp.oy / g_rtH;
    cb.vpC[0] = (vp.dwX + vp.dwWidth / 2.f + 0.5f) * cb.scr[0] + cb.scr[2];
    cb.vpC[1] = cb.scr[3] - (vp.dwY + vp.dwHeight / 2.f + 0.5f) * cb.scr[1];
    cb.vpC[2] = vp.dvScaleX * cb.scr[0];
    cb.vpC[3] = vp.dvScaleY * cb.scr[1];

    Surface* tex = nullptr;
    if (DWORD h = d->rs[D3DRENDERSTATE_TEXTUREHANDLE]) {
        tex = SurfaceFromTextureHandle(h);
    }
    GpuTex* G = tex ? TexFor(tex) : nullptr;
    bool blend = d->rs[D3DRENDERSTATE_ALPHABLENDENABLE] != 0;
    cb.mode[0] = vt;
    cb.mode[1] = G ? 1 : 0;
    cb.mode[2] = d->rs[D3DRENDERSTATE_TEXTUREMAPBLEND];
    cb.mode[3] = (d->rs[D3DRENDERSTATE_COLORKEYENABLE] ? 1u : 0u) | (G && G->hasAlpha ? 2u : 0u) | (blend ? 0u : 4u) |
                 (G && G->keyed ? 8u : 0u) | (d->ramp ? 16u : 0u);
    // Pre-transformed geometry with depth testing is the game's own software-transformed 3D (cars,
    // track): give it the same mipmapped anisotropic filtering as everything else. Depthless TL is 2D/HUD.
    bool threeD = vt != D3DVT_TLVERTEX || z;
    if (G && !threeD) {
        // Depthless TL that still carries perspective (varying z / rhw) is 3D drawn without a z-buffer:
        // the cockpit, wheel and hands, the sky. Flat 2D sprites have constant z and rhw.
        const float* f = static_cast<const float*>(verts);
        for (DWORD i = 1; i < nv && !threeD; ++i)
            threeD = f[i * 8 + 2] != f[2] || f[i * 8 + 3] != f[3];
    }
    if (G && threeD && !g_cfg.texFilter) cb.mode[3] |= 32u;

    if (vt == D3DVT_VERTEX || d->ramp) {
        ColorF(d->ls[D3DLIGHTSTATE_AMBIENT], cb.ambient);
        if (Material* mat = AsMaterial(d->ls[D3DLIGHTSTATE_MATERIAL])) {
            auto cv = [](const D3DCOLORVALUE& c, float* o) { o[0] = c.r; o[1] = c.g; o[2] = c.b; o[3] = c.a; };
            cv(mat->m.diffuse, cb.matDiffuse);
            cv(mat->m.ambient, cb.matAmbient);
            cv(mat->m.emissive, cb.matEmissive);
        } else {
            cb.matDiffuse[0] = cb.matDiffuse[1] = cb.matDiffuse[2] = cb.matDiffuse[3] = 1;
        }
        UINT n = 0;
        if (d->cur)
            for (Light* l : d->cur->lights) {
                if (!l->active || n >= 8) continue;
                cb.lightCol[n][0] = l->l.dcvColor.r; cb.lightCol[n][1] = l->l.dcvColor.g; cb.lightCol[n][2] = l->l.dcvColor.b;
                cb.lightPos[n][0] = l->l.dvPosition.x; cb.lightPos[n][1] = l->l.dvPosition.y; cb.lightPos[n][2] = l->l.dvPosition.z;
                cb.lightPos[n][3] = float(l->l.dltType);
                cb.lightDir[n][0] = l->l.dvDirection.x; cb.lightDir[n][1] = l->l.dvDirection.y; cb.lightDir[n][2] = l->l.dvDirection.z;
                cb.lightAtt[n][0] = l->l.dvAttenuation0; cb.lightAtt[n][1] = l->l.dvAttenuation1;
                cb.lightAtt[n][2] = l->l.dvAttenuation2; cb.lightAtt[n][3] = l->l.dvRange;
                ++n;
            }
        cb.lightInfo[0] = n;
    }
    if (d->rs[D3DRENDERSTATE_FOGENABLE] && g_cfg.fog) {
        cb.lightInfo[1] = 1;
        ColorF(d->rs[D3DRENDERSTATE_FOGCOLOR], cb.fogColor);
    }
    {
        // One-off diagnostics per kind of draw.
        static std::map<uint32_t, int> seen;
        uint32_t key = vt | (pt << 4) | (G ? 0x100u : 0) | (d->ramp ? 0x200u : 0) | (rt->fmt == Fmt::Pal8 ? 0x400u : 0) |
                       (d->rs[D3DRENDERSTATE_TEXTUREMAPBLEND] << 12) | (blend ? 0x10000u : 0) | (z ? 0x20000u : 0);
        if (seen[key]++ < 2) {
            const DWORD* v = static_cast<const DWORD*>(verts);
            Log("draw vt=%d pt=%d nv=%lu ni=%lu tex=%s%s ramp=%d rt=%s blend=%d map=%lu z=%d mat=%.2f,%.2f,%.2f amb=%08lx lights=%u "
                "v0=[%08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx]",
                vt, pt, nv, ni, G ? "yes" : "no", (G && tex->fmt == Fmt::Pal8) ? "(pal8)" : "", d->ramp ? 1 : 0,
                rt->fmt == Fmt::Pal8 ? "8bit" : "16bit", blend ? 1 : 0, (unsigned long)d->rs[D3DRENDERSTATE_TEXTUREMAPBLEND], z ? 1 : 0,
                cb.matDiffuse[0], cb.matDiffuse[1], cb.matDiffuse[2], (unsigned long)d->ls[D3DLIGHTSTATE_AMBIENT], cb.lightInfo[0],
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
            if (vt == D3DVT_VERTEX) {
                const float* f = static_cast<const float*>(verts);
                const float* W = &d->world._11;
                for (int vi = 0; vi < 3 && vi < int(nv); ++vi) {
                    const float* q = f + vi * 8;
                    float wp[3], wn[3];
                    for (int c = 0; c < 3; ++c) {
                        wp[c] = q[0] * W[c] + q[1] * W[4 + c] + q[2] * W[8 + c] + W[12 + c];
                        wn[c] = q[3] * W[c] + q[4] * W[4 + c] + q[5] * W[8 + c];
                    }
                    float nl = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                    if (nl > 0) for (float& c : wn) c /= nl;
                    Log("  v%d obj=%.2f,%.2f,%.2f n=%.2f,%.2f,%.2f -> wp=%.2f,%.2f,%.2f wn=%.2f,%.2f,%.2f", vi, q[0], q[1], q[2], q[3], q[4],
                        q[5], wp[0], wp[1], wp[2], wn[0], wn[1], wn[2]);
                    for (UINT k = 0; k < cb.lightInfo[0]; ++k) {
                        float L[3] = {cb.lightPos[k][0] - wp[0], cb.lightPos[k][1] - wp[1], cb.lightPos[k][2] - wp[2]};
                        float dl = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
                        float dp = (wn[0] * L[0] + wn[1] * L[1] + wn[2] * L[2]) / (dl > 0 ? dl : 1);
                        float dd = -(wn[0] * cb.lightDir[k][0] + wn[1] * cb.lightDir[k][1] + wn[2] * cb.lightDir[k][2]);
                        Log("    light%u dist=%.1f dotPoint=%.2f dotDir=%.2f", k, dl, dp, dd);
                    }
                }
                Log("  world=[%.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f]", W[0], W[1], W[2], W[3], W[4],
                    W[5], W[6], W[7], W[8], W[9], W[10], W[11], W[12], W[13], W[14], W[15]);
            }
            for (UINT k = 0; k < cb.lightInfo[0]; ++k)
                Log("  light%u type=%.0f att=%.3f,%.3f,%.3f range=%.1f col=%.2f,%.2f,%.2f pos=%.2f,%.2f,%.2f dir=%.2f,%.2f,%.2f", k, cb.lightPos[k][3],
                    cb.lightAtt[k][0], cb.lightAtt[k][1], cb.lightAtt[k][2], cb.lightAtt[k][3],
                    cb.lightCol[k][0], cb.lightCol[k][1], cb.lightCol[k][2], cb.lightPos[k][0], cb.lightPos[k][1], cb.lightPos[k][2],
                    cb.lightDir[k][0], cb.lightDir[k][1], cb.lightDir[k][2]);
            if (G && !tex->mem.empty()) {
                const PALETTEENTRY* pal = tex->EffectivePalette();
                unsigned long sr = 0, sg = 0, sb = 0, n = 0;
                for (DWORD y = 0; y < tex->h; y += 4)
                    for (DWORD x = 0; x < tex->w; x += 4) {
                        const uint8_t* row = tex->Row(y);
                        uint32_t v = BytesPer(tex->fmt) == 1 ? row[x] : reinterpret_cast<const uint16_t*>(row)[x];
                        uint32_t c = ToARGB(tex->fmt, v, pal);
                        sr += (c >> 16) & 255; sg += (c >> 8) & 255; sb += c & 255; ++n;
                    }
                if (d->ramp && tex->fmt == Fmt::Pal8) {
                    unsigned hist[256] = {};
                    for (DWORD y = 0; y < tex->h; ++y)
                        for (DWORD x = 0; x < tex->w; ++x) ++hist[tex->Row(y)[x]];
                    const PALETTEENTRY* pp = g_primary && g_primary->pal ? g_primary->pal->e : nullptr;
                    for (int k = 0; k < 256; ++k)
                        if (hist[k] * 50 >= tex->w * tex->h)
                            Log("    idx %3d x%-5u own=%02x%02x%02x/%02x prim=%02x%02x%02x/%02x", k, hist[k], pal[k].peRed, pal[k].peGreen,
                                pal[k].peBlue, pal[k].peFlags, pp ? pp[k].peRed : 0, pp ? pp[k].peGreen : 0, pp ? pp[k].peBlue : 0,
                                pp ? pp[k].peFlags : 0);
                    Log("    key %lu-%lu", tex->key.dwColorSpaceLowValue, tex->key.dwColorSpaceHighValue);
                }
                if (n) Log("  tex %lux%lu avg=%lu,%lu,%lu ownpal=%d key=%d keyed=%d", tex->w, tex->h, sr / n, sg / n, sb / n, tex->pal ? 1 : 0, tex->hasKey ? 1 : 0, G->keyed ? 1 : 0);
            }
        }
    }
    if (FAILED(g_ctx->Map(g_cbMain, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    memcpy(m.pData, &cb, sizeof cb);
    g_ctx->Unmap(g_cbMain, 0);

    // Pipeline.
    UnbindSrvs();
    g_ctx->OMSetRenderTargets(1, &rt->layer->rtv, D ? D->dsv : nullptr);
    g_ctx->OMSetBlendState(BlendFor(blend, d->rs[D3DRENDERSTATE_SRCBLEND], d->rs[D3DRENDERSTATE_DESTBLEND]), nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(DepthFor(z, z && d->rs[D3DRENDERSTATE_ZWRITEENABLE], d->rs[D3DRENDERSTATE_ZFUNC]), 0);
    g_ctx->RSSetState(RasterFor(d->rs[D3DRENDERSTATE_CULLMODE], d->rs[D3DRENDERSTATE_FILLMODE]));
    SetViewportPx(0, 0, float(g_rtW), float(g_rtH));
    RECT vr = {(LONG)vp.dwX, (LONG)vp.dwY, (LONG)(vp.dwX + vp.dwWidth), (LONG)(vp.dwY + vp.dwHeight)};
    RECT sc = ScaledRect(rt, vr);
    if (g_wsActive && vp.dwX == 0 && vp.dwWidth >= rt->w) { sc.left = 0; sc.right = LONG(g_rtW); }
    D3D11_RECT scissor = {sc.left, sc.top, sc.right, sc.bottom};
    g_ctx->RSSetScissorRects(1, &scissor);
    g_ctx->IASetInputLayout(g_il);
    g_ctx->IASetPrimitiveTopology(topo);
    g_ctx->VSSetShader(g_vsMain, nullptr, 0);
    g_ctx->VSSetConstantBuffers(0, 1, &g_cbMain);
    g_ctx->PSSetShader(g_psMain, nullptr, 0);
    g_ctx->PSSetConstantBuffers(0, 1, &g_cbMain);
    if (G) {
        DWORD addr = d->rs[D3DRENDERSTATE_TEXTUREADDRESS];
        ID3D11SamplerState* smp = SamplerFor(threeD, d->rs[D3DRENDERSTATE_TEXTUREMAG], addr ? addr : D3DTADDRESS_WRAP);
        g_ctx->PSSetSamplers(0, 1, &smp);
        g_ctx->PSSetShaderResources(0, 1, &G->srv);
    }
    if (idx) g_ctx->DrawIndexed(ni, 0, 0);
    else g_ctx->Draw(nv, 0);
}

}  // namespace r
}  // namespace emu
