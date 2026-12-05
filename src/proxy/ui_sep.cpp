// UI separation. See ui_sep.h.
#include "ui_sep.h"
#include "../common/log.h"
#include <d3dcompiler.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")

using namespace rcvr;

namespace uisep {

#define LIMITED(n, ...) do { static std::atomic<int> _c{0}; if (_c++ < (n)) LOGI(__VA_ARGS__); } while (0)

static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return f;
    }
}
static bool IsBgra(DXGI_FORMAT f) { return Typed(f) == DXGI_FORMAT_B8G8R8A8_UNORM; }

static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &x);
}

static ID3D12Resource* MakeTex(ID3D12Device* dev, UINT64 w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = f; d.SampleDesc.Count = 1; d.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}

// ------------------------------------------------------------------ capture at tag time
// Private copies stay in COPY_SOURCE between command lists. A texture is only ever replaced (on a size
// change), never freed, so a pointer read on another thread stays valid.
struct Cap {
    std::atomic<ID3D12Resource*> tex{nullptr};
    UINT64 w = 0; UINT h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    std::atomic<uint64_t> serial{0};
    SRWLOCK lock = SRWLOCK_INIT;
};
static Cap g_scene, g_t23;
static std::atomic<uint64_t> g_badState{0};
static std::atomic<bool> g_on{false};
void Enable(bool on) { g_on = on; }

static bool GetDesc(void* native, D3D12_RESOURCE_DESC& d) {
    __try { d = ((ID3D12Resource*)native)->GetDesc(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static ID3D12GraphicsCommandList* AsList(void* cmd) {
    ID3D12GraphicsCommandList* cl = nullptr;
    __try { if (FAILED(((IUnknown*)cmd)->QueryInterface(IID_PPV_ARGS(&cl)))) cl = nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { cl = nullptr; }
    return cl;
}
static bool PlausibleState(uint32_t s) {
    const uint32_t known = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x400000 | 0x800000;
    return s != 0xFFFFFFFFu && (s & ~known) == 0;
}

void OnTag(uint32_t type, void* native, uint32_t state, void* cmd) {
    Cap* c = type == 2 ? &g_scene : type == 23 ? &g_t23 : nullptr;
    if (!c || !native || !cmd || !g_on) return;
    if (!PlausibleState(state)) { if (g_badState++ < 5) LOGW("UI separation: tag type %u has no usable resource state (0x%X)", type, state); return; }
    D3D12_RESOURCE_DESC d{};
    if (!GetDesc(native, d) || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1) return;
    ID3D12GraphicsCommandList* cl = AsList(cmd);
    if (!cl) { LIMITED(5, "UI separation: tag command buffer is not a D3D12 graphics command list"); return; }
    ID3D12Resource* src = (ID3D12Resource*)native;
    AcquireSRWLockExclusive(&c->lock);
    ID3D12Resource* t = c->tex.load();
    if (!t || c->w != d.Width || c->h != d.Height || c->fmt != d.Format) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(src->GetDevice(IID_PPV_ARGS(&dev)))) {
            ID3D12Resource* n = MakeTex(dev, d.Width, d.Height, d.Format, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            dev->Release();
            if (n) {
                c->w = d.Width; c->h = d.Height; c->fmt = d.Format; c->tex = n; t = n;  // old one deliberately kept alive
                LOGI("UI separation: capturing SL buffer type %u (%llux%u, DXGI format %d, state 0x%X)", type,
                     (unsigned long long)d.Width, d.Height, (int)d.Format, state);
            }
        }
    }
    if (t) {
        D3D12_RESOURCE_STATES s = (D3D12_RESOURCE_STATES)state;
        Barrier(cl, src, s, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cl, t, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(t, src);
        Barrier(cl, t, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, s);
        ++c->serial;
    }
    ReleaseSRWLockExclusive(&c->lock);
    cl->Release();
}

ID3D12Resource* Scene(uint64_t* serial) {
    if (serial) *serial = g_scene.serial.load();
    return g_scene.tex.load();
}

// ------------------------------------------------------------------ UI extraction (compute)
static const char* kCs = R"(
Texture2D<float4> Final : register(t0);
Texture2D<float4> Scene : register(t1);
Texture2D<float4> Ui    : register(t2);   // game's UI drawn over black (SL buffer type 23), if available
RWTexture2D<float4> Out : register(u0);
cbuffer C : register(b0) { float thresh; float gain; float hasUi; };
// final = ui + (1 - a) * scene  ->  a = 1 - (final - ui) / scene, from the scene's brightest channel.
// Only determinable where the scene isn't black (returns false there).
bool ExactAlpha(int2 p, out float a) {
    float4 u4 = Ui[p];
    float3 f = Final[p].rgb, s = Scene[p].rgb, u = u4.rgb;
    float sc = max(s.r, max(s.g, s.b));
    float fc = sc == s.r ? f.r : (sc == s.g ? f.g : f.b);
    float uc = sc == s.r ? u.r : (sc == s.g ? u.g : u.b);
    a = saturate(1.0 - (fc - uc) / max(sc, 1e-4));
    return sc > 0.04 && u4.a > 0.5;  // the type-23 alpha is the game's own UI coverage mask
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    float3 f = Final[id.xy].rgb, s = Scene[id.xy].rgb;
    if (hasUi > 0.5) {
        float4 u4 = Ui[id.xy];
        float3 u = u4.rgb;
        float a;
        if (u4.a < 0.5) { Out[id.xy] = float4(0, 0, 0, 0); return; }  // outside the game's UI mask: pure scene
        if (!ExactAlpha(int2(id.xy), a)) {
            // Dark scene (e.g. cockpit interior behind a menu): borrow the alpha of reliable pixels nearby
            // (menu backings are smooth), never less than the UI's own coverage (text over black).
            float acc = 0, cnt = 0;
            const float radii[3] = {6, 16, 40};
            [unroll] for (int r = 0; r < 3; ++r)
            [unroll] for (int k = 0; k < 8; ++k) {
                float ang = k * 0.785398;
                int2 q = int2(id.xy) + int2(round(cos(ang) * radii[r]), round(sin(ang) * radii[r]));
                float qa;
                if (ExactAlpha(q, qa)) { acc += qa; cnt += 1; }
            }
            float cov = saturate(max(u.r, max(u.g, u.b)) * 8.0);
            a = max(cnt > 0 ? acc / cnt : cov, cov);
        }
        if (a < thresh) a = 0;
        float3 c = a > 0.004 ? saturate(u / a) : float3(0, 0, 0);
        Out[id.xy] = float4(c, a);
        return;
    }
    float m = 0;
    // max difference over a 3x3 neighbourhood keeps anti-aliased text edges opaque enough to read
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
        int2 p = int2(id.xy) + int2(x, y);
        float3 d = abs(Final[p].rgb - Scene[p].rgb);
        float w = (x == 0 && y == 0) ? 1.0 : 0.6;
        m = max(m, w * max(d.r, max(d.g, d.b)));
    }
    float a = saturate((m - thresh) * gain);
    Out[id.xy] = float4(f, a);
}
)";

static struct Pipe {
    bool tried = false, ok = false;
    ID3D12Device* dev = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    UINT inc = 0;
    ID3D12Resource* bbCopy = nullptr;  // COPY_SOURCE between lists
    ID3D12Resource* ui = nullptr;      // COPY_SOURCE between lists
    UINT64 w = 0; UINT h = 0; DXGI_FORMAT bbFmt = DXGI_FORMAT_UNKNOWN;
    ID3D12Resource* descScene = nullptr;  // scene texture the descriptors point at
    ID3D12Resource* descUi = nullptr;     // type-23 texture the descriptors point at (or the scene as a stand-in)
    float thresh = 0.02f, gain = 25.f;
} P;

void SetThreshold(float t, float g) { P.thresh = t; P.gain = g; }

static bool InitPipe(ID3D12Device* dev) {
    P.tried = true; P.dev = dev; dev->AddRef();
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) { LOGE("UI separation: d3dcompiler_47.dll unavailable"); return false; }
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(compile(kCs, strlen(kCs), "rcvr_ui", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
        LOGE("UI separation: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE rg[2] = {};
    rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 3; rg[0].OffsetInDescriptorsFromTableStart = 0;
    rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1; rg[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 3;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 2;
    rp[1].DescriptorTable.pDescriptorRanges = rg; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rsb = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)) ||
        FAILED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&P.rs)))) {
        LOGE("UI separation: root signature failed"); return false;
    }
    rsb->Release();
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = P.rs; pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&P.pso)))) { LOGE("UI separation: compute PSO failed"); return false; }
    code->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&P.heap)))) { LOGE("UI separation: descriptor heap failed"); return false; }
    P.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    LOGI("[OK] UI separation pipeline ready");
    return P.ok = true;
}

static void WriteDescriptors(ID3D12Resource* scene, DXGI_FORMAT sceneFmt, ID3D12Resource* ui, DXGI_FORMAT uiFmt) {
    auto h = P.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = Typed(P.bbFmt); P.dev->CreateShaderResourceView(P.bbCopy, &sv, h); h.ptr += P.inc;
    sv.Format = Typed(sceneFmt); P.dev->CreateShaderResourceView(scene, &sv, h); h.ptr += P.inc;
    sv.Format = Typed(uiFmt); P.dev->CreateShaderResourceView(ui, &sv, h); h.ptr += P.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    P.dev->CreateUnorderedAccessView(P.ui, nullptr, &uv, h);
    P.descScene = scene; P.descUi = ui;
}

bool RecordUi(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, ID3D12Resource* dst) {
    ID3D12Resource* scene = g_scene.tex.load();
    if (!scene) return false;
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    if (bd.Width != g_scene.w || bd.Height != g_scene.h) { LIMITED(3, "UI separation: HUD-less %llux%u differs from backbuffer %llux%u", (unsigned long long)g_scene.w, g_scene.h, (unsigned long long)bd.Width, bd.Height); return false; }
    if (!P.tried) { ID3D12Device* dev = nullptr; if (SUCCEEDED(bb->GetDevice(IID_PPV_ARGS(&dev)))) { InitPipe(dev); dev->Release(); } }
    if (!P.ok) return false;
    if (!P.bbCopy || P.w != bd.Width || P.h != bd.Height || P.bbFmt != bd.Format) {
        P.bbCopy = MakeTex(P.dev, bd.Width, bd.Height, bd.Format, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        P.ui = MakeTex(P.dev, bd.Width, bd.Height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (!P.bbCopy || !P.ui) { LOGE("UI separation: texture creation failed"); P.ok = false; return false; }
        P.w = bd.Width; P.h = bd.Height; P.bbFmt = bd.Format; P.descScene = nullptr;
    }
    // Type 23 (UI over black) gives exact UI alpha; use it while the game keeps tagging it every frame.
    static uint64_t lastUiSer = 0; static int uiStale = 1000;
    uint64_t us = g_t23.serial.load();
    if (us != lastUiSer) { lastUiSer = us; uiStale = 0; } else if (uiStale < 1000) ++uiStale;
    ID3D12Resource* ui = g_t23.tex.load();
    bool hasUi = ui && uiStale < 3 && g_t23.w == bd.Width && g_t23.h == bd.Height;
    static int lastHas = -1;
    if ((int)hasUi != lastHas) { lastHas = (int)hasUi; LOGI("UI extraction: %s", hasUi ? "exact (game UI buffer, SL type 23)" : "difference method (no UI buffer from the game)"); }
    ID3D12Resource* uiSrv = hasUi ? ui : scene;
    if (P.descScene != scene || P.descUi != uiSrv) WriteDescriptors(scene, g_scene.fmt, uiSrv, hasUi ? g_t23.fmt : g_scene.fmt);

    const auto CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST, SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
               UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, PR = D3D12_RESOURCE_STATE_PRESENT, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
    Barrier(cl, bb, PR, CS); Barrier(cl, P.bbCopy, CS, CD);
    cl->CopyResource(P.bbCopy, bb);
    Barrier(cl, bb, CS, PR); Barrier(cl, P.bbCopy, CD, SRV); Barrier(cl, scene, CS, SRV); Barrier(cl, P.ui, CS, UAV);
    if (hasUi) Barrier(cl, ui, CS, SRV);
    cl->SetComputeRootSignature(P.rs);
    cl->SetDescriptorHeaps(1, &P.heap);
    cl->SetPipelineState(P.pso);
    float k[3] = {hasUi ? 0.01f : P.thresh, P.gain, hasUi ? 1.f : 0.f};
    cl->SetComputeRoot32BitConstants(0, 3, k, 0);
    cl->SetComputeRootDescriptorTable(1, P.heap->GetGPUDescriptorHandleForHeapStart());
    cl->Dispatch((UINT)((bd.Width + 7) / 8), (bd.Height + 7) / 8, 1);
    Barrier(cl, P.ui, UAV, CS); Barrier(cl, scene, SRV, CS); Barrier(cl, P.bbCopy, SRV, CS);
    if (hasUi) Barrier(cl, ui, SRV, CS);
    Barrier(cl, dst, RT, CD);
    cl->CopyResource(dst, P.ui);
    Barrier(cl, dst, CD, RT);
    return true;
}

// ------------------------------------------------------------------ snapshot (PNG)
static uint32_t Crc(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    static uint32_t t[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; ++i) { uint32_t v = i; for (int k = 0; k < 8; ++k) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1; t[i] = v; } init = true; }
    for (size_t i = 0; i < n; ++i) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
static void Be32(std::vector<uint8_t>& v, uint32_t x) { v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back(x); }
static void Chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    Be32(out, (uint32_t)data.size());
    std::vector<uint8_t> td(type, type + 4); td.insert(td.end(), data.begin(), data.end());
    out.insert(out.end(), td.begin(), td.end());
    Be32(out, Crc(td.data(), td.size()) ^ 0xFFFFFFFFu);
}
// rgba: tightly packed RGBA8 rows. Stored (uncompressed) deflate blocks: simple and fast enough for a debug dump.
static bool WritePng(const std::wstring& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw; raw.reserve((size_t)(w * 4 + 1) * h);
    for (uint32_t y = 0; y < h; ++y) { raw.push_back(0); raw.insert(raw.end(), rgba + (size_t)y * w * 4, rgba + (size_t)(y + 1) * w * 4); }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t x : raw) { a = (a + x) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < raw.size();) {
        size_t n = raw.size() - off; if (n > 65535) n = 65535;
        bool last = off + n == raw.size();
        uint16_t n16 = (uint16_t)n; z.push_back(last ? 1 : 0); z.push_back(n16 & 0xFF); z.push_back(n16 >> 8); z.push_back((uint8_t)~n16); z.push_back((uint8_t)(~n16 >> 8));
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        off += n;
    }
    Be32(z, (b << 16) | a);
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ih; Be32(ih, w); Be32(ih, h); ih.push_back(8); ih.push_back(6); ih.push_back(0); ih.push_back(0); ih.push_back(0);
    Chunk(png, "IHDR", ih); Chunk(png, "IDAT", z); Chunk(png, "IEND", {});
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) return false;
    fwrite(png.data(), 1, png.size(), f); fclose(f);
    return true;
}

static bool Readback(ID3D12CommandQueue* q, ID3D12Resource* r, D3D12_RESOURCE_STATES state, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h, DXGI_FORMAT& fmt) {
    ID3D12Device* dev = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&dev)))) return false;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows = 0; UINT64 rowBytes = 0, total = 0;
    dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr; ID3D12CommandAllocator* al = nullptr; ID3D12GraphicsCommandList* cl = nullptr; ID3D12Fence* fe = nullptr;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf))) &&
              SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) &&
              SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))) &&
              SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fe)));
    if (ok) {
        Barrier(cl, r, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dl{buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}; dl.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION sl{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}; sl.SubresourceIndex = 0;
        cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        Barrier(cl, r, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        cl->Close();
        ID3D12CommandList* ls[] = {cl};
        q->ExecuteCommandLists(1, ls);
        q->Signal(fe, 1);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fe->SetEventOnCompletion(1, ev); WaitForSingleObject(ev, 2000); CloseHandle(ev);
        uint8_t* p = nullptr;
        ok = fe->GetCompletedValue() >= 1 && SUCCEEDED(buf->Map(0, nullptr, (void**)&p));
        if (ok) {
            w = (uint32_t)d.Width; h = d.Height; fmt = d.Format;
            rgba.resize((size_t)w * h * 4);
            for (uint32_t y = 0; y < h; ++y) memcpy(&rgba[(size_t)y * w * 4], p + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)w * 4);
            buf->Unmap(0, nullptr);
        }
    }
    if (fe) fe->Release(); if (cl) cl->Release(); if (al) al->Release(); if (buf) buf->Release();
    dev->Release();
    return ok;
}

void Snapshot(ID3D12CommandQueue* q, ID3D12Resource* bb, const wchar_t* dir) {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t stamp[32]; swprintf_s(stamp, L"%02d%02d%02d", st.wHour, st.wMinute, st.wSecond);
    struct Item { const wchar_t* name; ID3D12Resource* r; D3D12_RESOURCE_STATES s; bool keepAlpha; } items[] = {
        {L"final", bb, D3D12_RESOURCE_STATE_PRESENT, false},
        {L"hudless", g_scene.tex.load(), D3D12_RESOURCE_STATE_COPY_SOURCE, false},
        {L"sltype23", g_t23.tex.load(), D3D12_RESOURCE_STATE_COPY_SOURCE, true},
        {L"ui", P.ui, D3D12_RESOURCE_STATE_COPY_SOURCE, true}};
    for (auto& it : items) {
        if (!it.r) { LOGI("Snapshot: %ls not available", it.name); continue; }
        std::vector<uint8_t> px; uint32_t w = 0, h = 0; DXGI_FORMAT f{};
        if (!Readback(q, it.r, it.s, px, w, h, f)) { LOGW("Snapshot: readback of %ls failed", it.name); continue; }
        bool bgra = IsBgra(f);
        std::vector<uint8_t> alpha;
        if (it.keepAlpha) alpha.resize(px.size());
        for (size_t i = 0; i < px.size(); i += 4) {
            if (bgra) std::swap(px[i], px[i + 2]);
            if (it.keepAlpha) { alpha[i] = alpha[i + 1] = alpha[i + 2] = px[i + 3]; alpha[i + 3] = 255; }
            else px[i + 3] = 255;
        }
        std::wstring base = std::wstring(dir) + L"\\snap_" + stamp + L"_" + it.name;
        bool ok = WritePng(base + L".png", px.data(), w, h);
        if (it.keepAlpha) ok = WritePng(base + L"_alpha.png", alpha.data(), w, h) && ok;
        LOGI("Snapshot: %ls %ux%u (DXGI format %d) -> %ls.png%s", it.name, w, h, (int)f, base.c_str(), ok ? "" : " (write failed)");
    }
}

void SnapshotList(ID3D12CommandQueue* q, ID3D12Resource* const* res, int n, D3D12_RESOURCE_STATES state, const wchar_t* dir, const wchar_t* prefix) {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t stamp[32]; swprintf_s(stamp, L"%02d%02d%02d", st.wHour, st.wMinute, st.wSecond);
    for (int i = 0; i < n; ++i) {
        if (!res[i]) continue;
        std::vector<uint8_t> px; uint32_t w = 0, h = 0; DXGI_FORMAT f{};
        if (!Readback(q, res[i], state, px, w, h, f)) { LOGW("Snapshot: readback of %ls %d failed", prefix, i); continue; }
        bool bgra = IsBgra(f);
        for (size_t k = 0; k < px.size(); k += 4) { if (bgra) std::swap(px[k], px[k + 2]); px[k + 3] = 255; }
        wchar_t name[64]; swprintf_s(name, L"_%s_%02d", prefix, i);
        std::wstring base = std::wstring(dir) + L"\\snap_" + stamp + name;
        bool ok = WritePng(base + L".png", px.data(), w, h);
        LOGI("Snapshot: %ls %d (%p) %ux%u (DXGI format %d) -> %ls.png%s", prefix, i, (void*)res[i], w, h, (int)f, base.c_str(), ok ? "" : " (write failed)");
    }
}

} // namespace uisep
