// Stand-in for the game used to test the dxgi.dll proxy without touching RoadCraft:
// creates a D3D12 device + flip-model swap chain, clears and presents for N seconds.
// Build output is renamed "Roadcraft - Retail.exe" inside a scratch folder by test_proxy.ps1.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <utility>
#include <cmath>
#include <cstring>
#include <malloc.h>
#include <MinHook.h>
#pragma comment(lib, "d3d12.lib")

// ---- Fake overlay: emulates the Steam overlay seen in RoadCraft's log. It inline-hooks
// DXGI's Present AFTER our proxy has hooked, and its detour re-dispatches through the vtable
// once (guarded), the call pattern that looped forever with v1/v2's vtable patching.
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
static PFN_Present g_overlayTrampoline = nullptr;
static thread_local bool t_inOverlay = false;
static int g_overlayCalls = 0;
static HRESULT STDMETHODCALLTYPE Overlay_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    ++g_overlayCalls;
    if (!t_inOverlay) {
        t_inOverlay = true;
        HRESULT hr = sc->Present(sync, flags);  // re-dispatch via vtable
        t_inOverlay = false;
        return hr;
    }
    return g_overlayTrampoline(sc, sync, flags);
}
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

// Fake engine camera for the camera-finder bench test: row-major D3D projection (reversed-Z,
// 90 deg hfov, 640x360 aspect) followed by a view matrix whose yaw rotates over time.
// Layout mirrors what RoadCraft showed: 3x4 view (translation in column 3) 112 bytes before a
// column-major, jittered, reversed-Z projection.
struct alignas(16) FakeCamera {
    float pad[24];
    float view[12];   // offset 96
    float gap[16];    // view ends at 144; proj at 208 = view + 112
    float proj[16];
};
static FakeCamera* g_fakeCam = nullptr;
static volatile float g_sink;
__declspec(noinline) static void WriteView(const float* v) { for (int i = 0; i < 12; ++i) g_fakeCam->view[i] = v[i]; g_sink = v[0]; }
static void UpdateFakeCamera(float t) {
    float yaw = t * 0.5f, c = cosf(yaw), s = sinf(yaw);
    float v[12] = {c, 0, -s, 10.f + t, 0, 1, 0, 2.f, s, 0, c, -5.f};
    WriteView(v);
    float a = 1.f, b = 640.f / 360.f, jx = (fmodf(t * 60.f, 2.f) < 1.f) ? 0.0004f : -0.0004f;
    float p[16] = {a, 0, jx, 0, 0, b, 0.0001f, 0, 0, 0, -4e-7f, 0.1f, 0, 0, -1, 0};
    memcpy(g_fakeCam->proj, p, sizeof(p));
}

int wmain(int argc, wchar_t** argv) {
    g_fakeCam = (FakeCamera*)_aligned_malloc(sizeof(FakeCamera), 16);
    memset(g_fakeCam, 0, sizeof(FakeCamera));
    int seconds = argc > 1 ? _wtoi(argv[1]) : 6;
    WNDCLASSEXW wc{sizeof(wc)}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"rcvr_testhost";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"rcvr testhost", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);

    IDXGIFactory4* f = nullptr; CreateDXGIFactory1(IID_PPV_ARGS(&f));
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) { puts("no d3d12"); return 1; }
    D3D12_COMMAND_QUEUE_DESC qd{}; ID3D12CommandQueue* q = nullptr; dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    DXGI_SWAP_CHAIN_DESC1 d{}; d.Width = 640; d.Height = 360; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 3; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(f->CreateSwapChainForHwnd(q, hwnd, &d, nullptr, nullptr, &sc1))) { puts("no swapchain"); return 2; }
    IDXGISwapChain3* sc = nullptr; sc1->QueryInterface(IID_PPV_ARGS(&sc));
    // Mirror RoadCraft: resize right after creation (game logged 4 buffers, 1920x1080, R8G8B8A8).
    HRESULT rh = sc->ResizeBuffers(3, 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    printf("ResizeBuffers hr=0x%08X\n", (unsigned)rh);
    IDXGISwapChain1* sc1b = nullptr; sc->QueryInterface(IID_PPV_ARGS(&sc1b));
    rh = sc->ResizeBuffers1(3, 640, 360, DXGI_FORMAT_R8G8B8A8_UNORM, 0, nullptr, nullptr);
    printf("ResizeBuffers1 hr=0x%08X\n", (unsigned)rh);
    if (sc1b) sc1b->Release();

    bool overlay = argc > 2 && !wcscmp(argv[2], L"--overlay");
    if (overlay) {
        Sleep(300);  // make sure the proxy's init thread has hooked first (Steam hooks later too)
        void* target = (*(void***)sc)[8];
        MH_Initialize();
        MH_STATUS s = MH_CreateHook(target, (void*)&Overlay_Present, (void**)&g_overlayTrampoline);
        if (s == MH_OK) s = MH_EnableHook(target);
        printf("fake overlay hook on Present: %s\n", MH_StatusToString(s));
    }

    ID3D12DescriptorHeap* heap = nullptr; D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3}; dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ID3D12Resource* bufs[3];
    for (UINT i = 0; i < 3; ++i) { sc->GetBuffer(i, IID_PPV_ARGS(&bufs[i])); auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += i * inc; dev->CreateRenderTargetView(bufs[i], nullptr, h); }
    ID3D12CommandAllocator* a = nullptr; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    ID3D12GraphicsCommandList* l = nullptr; dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&l)); l->Close();
    ID3D12Fence* fence = nullptr; dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)); UINT64 fv = 0; HANDLE ev = CreateEventW(nullptr, 0, 0, nullptr);

    DWORD end = GetTickCount() + seconds * 1000; int frames = 0;
    while (GetTickCount() < end) {
        MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        UpdateFakeCamera(frames / 60.f);
        UINT bi = sc->GetCurrentBackBufferIndex();
        a->Reset(); l->Reset(a, nullptr);
        D3D12_RESOURCE_BARRIER b{}; b.Transition.pResource = bufs[bi]; b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        l->ResourceBarrier(1, &b);
        auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += bi * inc;
        float c[4] = {0.1f, (frames % 60) / 60.f, 0.3f, 1}; l->ClearRenderTargetView(h, c, 0, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); l->ResourceBarrier(1, &b); l->Close();
        ID3D12CommandList* ls[] = {l}; q->ExecuteCommandLists(1, ls);
        sc->Present(1, 0);
        q->Signal(fence, ++fv); fence->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, 1000);
        ++frames;
    }
    printf("testhost presented %d frames (overlay detour calls: %d)\n", frames, g_overlayCalls);
    DestroyWindow(hwnd);  // like the game: the window goes away before process exit
    Sleep(500);
    return 0;
}
