// Corrected PC monitor view. See mirror.h.
#include "mirror.h"
#include "../common/log.h"
#include <d3dcompiler.h>
#include <cmath>
#include <cstring>

using namespace rcvr;

namespace mirror {

static const char* kShader = R"(
cbuffer C : register(b0) { float4 uv; };
struct V { float4 p : SV_Position; float2 t : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o; float2 q = float2((id << 1) & 2, id & 2);
    o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);
    o.t = lerp(uv.xy, uv.zw, q);
    return o;
}
Texture2D T : register(t0);
SamplerState S : register(s0);
float4 ps(V i) : SV_Target { return float4(T.SampleLevel(S, i.t, 0).rgb, 1); }
)";

static DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    if (a == b) return;
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a; x.Transition.StateAfter = b;
    cl->ResourceBarrier(1, &x);
}

static struct M {
    bool tried = false, ok = false;
    ID3D12Device* dev = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3DBlob *vs = nullptr, *ps = nullptr;
    ID3D12PipelineState* pso = nullptr; DXGI_FORMAT psoFmt = DXGI_FORMAT_UNKNOWN;
    ID3D12DescriptorHeap *srv = nullptr, *rtv = nullptr;
    ID3D12Resource* img = nullptr;  // kept left-eye image, PIXEL_SHADER_RESOURCE between lists
    UINT64 w = 0; UINT h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool haveImg = false; Fov fov{};
} G;

static bool Init(ID3D12Device* dev) {
    G.tried = true; G.dev = dev; dev->AddRef();
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (pD3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) { LOGE("Monitor view: d3dcompiler_47.dll unavailable"); return false; }
    ID3DBlob* err = nullptr;
    if (FAILED(compile(kShader, strlen(kShader), "rcvr_mirror", nullptr, nullptr, "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &G.vs, &err)) ||
        FAILED(compile(kShader, strlen(kShader), "rcvr_mirror", nullptr, nullptr, "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &G.ps, &err))) {
        LOGE("Monitor view: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE rg{}; rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 4;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &rg; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rsb = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)) ||
        FAILED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&G.rs)))) {
        LOGE("Monitor view: root signature failed"); return false;
    }
    rsb->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&G.srv))) || FAILED(dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&G.rtv)))) {
        LOGE("Monitor view: descriptor heaps failed"); return false;
    }
    LOGI("[OK] Monitor view pipeline ready (undistorted left-eye view on the PC monitor)");
    return G.ok = true;
}

static bool EnsurePso(DXGI_FORMAT f) {
    if (G.pso && G.psoFmt == f) return true;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = G.rs;
    pd.VS = {G.vs->GetBufferPointer(), G.vs->GetBufferSize()};
    pd.PS = {G.ps->GetBufferPointer(), G.ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = f; pd.SampleDesc.Count = 1;
    ID3D12PipelineState* p = nullptr;
    if (FAILED(G.dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p)))) { LOGE("Monitor view: PSO for format %d failed", (int)f); return false; }
    G.pso = p; G.psoFmt = f;  // an older PSO is kept alive (may still be in flight)
    return true;
}

static bool Prepare(ID3D12Resource* bb, D3D12_RESOURCE_DESC& bd, DXGI_FORMAT& tf);
static void Draw(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, DXGI_FORMAT tf, const D3D12_RECT& dst, const float uv[4]);

bool RecordFull(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, const D3D12_RECT& dst) {
    D3D12_RESOURCE_DESC bd; DXGI_FORMAT tf;
    if (!Prepare(bb, bd, tf) || dst.right <= dst.left || dst.bottom <= dst.top) return false;
    const auto PR = D3D12_RESOURCE_STATE_PRESENT, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST,
               SRV = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Barrier(cl, bb, PR, CS); Barrier(cl, G.img, SRV, CD);
    cl->CopyResource(G.img, bb);
    Barrier(cl, G.img, CD, SRV); Barrier(cl, bb, CS, PR);
    G.haveImg = false;  // not a left-eye image: stereo waits for a fresh one
    const float uv[4] = {0.f, 0.f, 1.f, 1.f};
    Draw(cl, bb, tf, dst, uv);
    static bool logged = false;
    if (!logged) { logged = true; LOGI("Monitor view: whole %llux%u image into %ld,%ld %ldx%ld (window larger than the monitor)", (unsigned long long)bd.Width, bd.Height, dst.left, dst.top, dst.right - dst.left, dst.bottom - dst.top); }
    return true;
}

static bool Prepare(ID3D12Resource* bb, D3D12_RESOURCE_DESC& bd, DXGI_FORMAT& tf) {
    if (!G.tried) { ID3D12Device* dev = nullptr; if (SUCCEEDED(bb->GetDevice(IID_PPV_ARGS(&dev)))) { Init(dev); dev->Release(); } }
    if (!G.ok) return false;
    bd = bb->GetDesc();
    if (!(bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) { static bool once = false; if (!once) { once = true; LOGW("Monitor view: backbuffer is not a render target - left as is"); } return false; }
    tf = Typed(bd.Format);
    if (!EnsurePso(tf)) return false;
    const auto SRV = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (!G.img || G.w != bd.Width || G.h != bd.Height || G.fmt != bd.Format) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = bd.Width; d.Height = bd.Height; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = bd.Format; d.SampleDesc.Count = 1;
        ID3D12Resource* n = nullptr;
        if (FAILED(G.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, SRV, nullptr, IID_PPV_ARGS(&n)))) { LOGE("Monitor view: texture failed"); G.ok = false; return false; }
        G.img = n; G.w = bd.Width; G.h = bd.Height; G.fmt = bd.Format; G.haveImg = false;  // old one deliberately kept alive
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1; sv.Format = tf;
        G.dev->CreateShaderResourceView(G.img, &sv, G.srv->GetCPUDescriptorHandleForHeapStart());
        LOGI("Monitor view: %llux%u image", (unsigned long long)bd.Width, bd.Height);
    }
    return true;
}

bool Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, bool keepEye, const Fov& fov, const D3D12_RECT& dst, float dstAspect) {
    D3D12_RESOURCE_DESC bd; DXGI_FORMAT tf;
    if (!Prepare(bb, bd, tf)) return false;
    const auto PR = D3D12_RESOURCE_STATE_PRESENT, CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST,
               SRV = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (keepEye) {
        Barrier(cl, bb, PR, CS); Barrier(cl, G.img, SRV, CD);
        cl->CopyResource(G.img, bb);
        Barrier(cl, G.img, CD, SRV); Barrier(cl, bb, CS, PR);
        G.haveImg = true; G.fov = fov;
    }
    if (!G.haveImg || dst.right <= dst.left || dst.bottom <= dst.top || dstAspect <= 0.f) return false;

    // Undistorted crop: the largest rectangle of the eye frustum with the monitor area's aspect, centred on
    // the eye's straight-ahead direction (tan 0,0) where it fits.
    const Fov& f = G.fov;
    float tw = f.r - f.l, th = f.u - f.d;
    if (tw <= 0.f || th <= 0.f) return false;
    float cw = fminf(tw, th * dstAspect), ch = cw / dstAspect;
    float cx = fminf(fmaxf(0.f, f.l + 0.5f * cw), f.r - 0.5f * cw);
    float cy = fminf(fmaxf(0.f, f.d + 0.5f * ch), f.u - 0.5f * ch);
    float uv[4] = {(cx - 0.5f * cw - f.l) / tw, (f.u - (cy + 0.5f * ch)) / th, (cx + 0.5f * cw - f.l) / tw, (f.u - (cy - 0.5f * ch)) / th};
    Draw(cl, bb, tf, dst, uv);
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOGI("Monitor view: drawing %.0fx%.0f deg of the left eye into %ld,%ld %ldx%ld of the %llux%u backbuffer", 2.f * 57.2958f * atanf(0.5f * cw),
             2.f * 57.2958f * atanf(0.5f * ch), dst.left, dst.top, dst.right - dst.left, dst.bottom - dst.top, (unsigned long long)bd.Width, bd.Height);
    }
    return true;
}

static void Draw(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, DXGI_FORMAT tf, const D3D12_RECT& dst, const float uv[4]) {
    const auto PR = D3D12_RESOURCE_STATE_PRESENT, RT = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RENDER_TARGET_VIEW_DESC rv{}; rv.Format = tf; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE rh = G.rtv->GetCPUDescriptorHandleForHeapStart();
    G.dev->CreateRenderTargetView(bb, &rv, rh);
    Barrier(cl, bb, PR, RT);
    const float black[4] = {0, 0, 0, 1};
    cl->ClearRenderTargetView(rh, black, 0, nullptr);
    cl->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{(float)dst.left, (float)dst.top, (float)(dst.right - dst.left), (float)(dst.bottom - dst.top), 0.f, 1.f};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &dst);
    cl->SetGraphicsRootSignature(G.rs);
    cl->SetDescriptorHeaps(1, &G.srv);
    cl->SetPipelineState(G.pso);
    cl->SetGraphicsRoot32BitConstants(0, 4, uv, 0);
    cl->SetGraphicsRootDescriptorTable(1, G.srv->GetGPUDescriptorHandleForHeapStart());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
    Barrier(cl, bb, RT, PR);
}

}  // namespace mirror
