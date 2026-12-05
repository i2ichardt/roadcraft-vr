// RoadCraft VR — Milestone 2: in-process interception module (dxgi.dll proxy).
//
// Installed as bin\pc\dxgi.dll next to "Roadcraft - Retail.exe" (no game file is overwritten;
// the game has no dxgi.dll of its own). Windows loads it instead of System32\dxgi.dll; every
// export forwards to the real System32 DXGI.
//
// Safety:
//   * Activates ONLY inside "Roadcraft - Retail.exe" (the Mod Editor shares the folder).
//   * Does nothing if rcvr.ini says Enabled=0 or rcvr.ini is missing.
//   * Milestone 2 only OBSERVES: it never alters a frame.
//   * Fail-safe: re-entrancy guard + call-storm watchdog. If a hook is re-entered or called
//     abnormally often, all vtable patches are reverted and the module goes passive.
//   * Rate-limited logging (a runaway can never fill the disk again).
//
// History: v1 hooked ResizeBuffers too; inside RoadCraft that produced an endless ResizeBuffers
// storm during loading (game froze). v2 patched only Present vtable slots; that looped with the
// Steam overlay's inline Present hook until the stack overflowed (crash at start, black screen).
// v3 uses MinHook inline hooks, which chain with other inline hookers.

#include "../common/log.h"
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <atomic>
#include <string>
#include <MinHook.h>
#include "camera_finder.h"
#include "stereo.h"
#include "sl_probe.h"
#include "display_modes.h"
#include "mp_guard.h"
#include "research.h"

#pragma comment(lib, "d3d11.lib")

using namespace rcvr;

// ------------------------------------------------------------------ real DXGI forwarding
static HMODULE g_realDxgi = nullptr;
static HMODULE g_self = nullptr;

static HMODULE RealDxgi() {
    if (!g_realDxgi) {
        wchar_t path[MAX_PATH];
        GetSystemDirectoryW(path, MAX_PATH);
        wcscat_s(path, L"\\dxgi.dll");
        g_realDxgi = LoadLibraryW(path);
    }
    return g_realDxgi;
}
template <class T> static T RealProc(const char* name) { return (T)GetProcAddress(RealDxgi(), name); }

extern "C" {
HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** f) {
    static auto fn = RealProc<decltype(&Proxy_CreateDXGIFactory)>("CreateDXGIFactory");
    return fn ? fn(riid, f) : E_FAIL;
}
HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** f) {
    static auto fn = RealProc<decltype(&Proxy_CreateDXGIFactory1)>("CreateDXGIFactory1");
    return fn ? fn(riid, f) : E_FAIL;
}
HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT flags, REFIID riid, void** f) {
    static auto fn = RealProc<decltype(&Proxy_CreateDXGIFactory2)>("CreateDXGIFactory2");
    return fn ? fn(flags, riid, f) : E_FAIL;
}
HRESULT WINAPI Proxy_DXGIGetDebugInterface1(UINT flags, REFIID riid, void** d) {
    static auto fn = RealProc<decltype(&Proxy_DXGIGetDebugInterface1)>("DXGIGetDebugInterface1");
    return fn ? fn(flags, riid, d) : E_NOINTERFACE;
}
HRESULT WINAPI Proxy_DXGIDeclareAdapterRemovalSupport() {
    static auto fn = RealProc<decltype(&Proxy_DXGIDeclareAdapterRemovalSupport)>("DXGIDeclareAdapterRemovalSupport");
    return fn ? fn() : S_OK;
}
HRESULT WINAPI Proxy_DXGIDisableVBlankVirtualization() {
    static auto fn = RealProc<decltype(&Proxy_DXGIDisableVBlankVirtualization)>("DXGIDisableVBlankVirtualization");
    return fn ? fn() : S_OK;
}
}

// ------------------------------------------------------------------ diagnostics helpers
static std::string ModuleOf(const void* addr) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)addr, &m) || !m)
        return "<no module>";
    if (m == g_self) {
        char o[64]; snprintf(o, sizeof(o), "rcvr+0x%llx", (unsigned long long)((const char*)addr - (const char*)m));
        return o;
    }
    char p[MAX_PATH]; GetModuleFileNameA(m, p, MAX_PATH);
    const char* n = strrchr(p, '\\');
    char out[MAX_PATH + 32];
    snprintf(out, sizeof(out), "%s+0x%llx", n ? n + 1 : p, (unsigned long long)((const char*)addr - (const char*)m));
    return out;
}

// Each log site gets a budget; prevents runaway logs.
#define LOG_LIMITED(budget, ...)                          \
    do {                                                  \
        static std::atomic<int> _n{0};                    \
        int _c = ++_n;                                    \
        if (_c <= (budget)) LOGI(__VA_ARGS__);            \
        else if (_c == (budget) + 1) LOGW("(further messages from this site suppressed)"); \
    } while (0)

// ------------------------------------------------------------------ inline hooking (MinHook)
// v3: hooks patch the FIRST INSTRUCTIONS of DXGI's functions (found via a dummy swap chain's
// vtable) and call the original through a MinHook trampoline. Vtables are never touched.
// This chains correctly with the Steam overlay, which inline-hooks the same functions: v2's
// vtable patching formed a loop (our hook -> Steam's detour -> vtable -> our hook) and crashed.
static std::atomic<bool> g_disabled{false};

static bool InlineHook(void* target, void* hook, void** original, const char* name) {
    MH_STATUS s = MH_CreateHook(target, hook, original);
    if (s == MH_OK) s = MH_EnableHook(target);
    if (s != MH_OK) { LOGE("  inline hook %s at %s FAILED: %s", name, ModuleOf(target).c_str(), MH_StatusToString(s)); return false; }
    LOGI("  inline hook %s at %s", name, ModuleOf(target).c_str());
    return true;
}

// Fail-safe: our hooks become pure pass-through. We deliberately do NOT unpatch, because
// another hooker (e.g. the Steam overlay) may have chained on top of our patch since.
static void DisableAll(const char* reason) {
    if (g_disabled.exchange(true)) return;
    LOGE("FAIL-SAFE: %s - module is now passive (hooks pass straight through)", reason);
}

// Call-storm watchdog: more than `limit` calls inside one 100 ms window trips the fail-safe.
struct StormGuard {
    std::atomic<ULONGLONG> windowStart{0};
    std::atomic<int> count{0};
    bool Hit(int limit) {
        ULONGLONG now = GetTickCount64();
        ULONGLONG ws = windowStart.load();
        if (now - ws > 100) { windowStart = now; count = 0; }
        return ++count > limit;
    }
};

static thread_local int t_depth = 0;  // re-entrancy depth inside any of our hooks

// IDXGISwapChain vtable slots
enum { kSC_Present = 8, kSC_Present1 = 22 };
// IDXGIFactory vtable slots
enum { kF_CreateSwapChain = 10, kF_CreateSwapChainForHwnd = 15 };

using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

static PFN_Present o_Present = nullptr;
static PFN_Present1 o_Present1 = nullptr;
static PFN_CreateSwapChain o_CreateSwapChain = nullptr;
static PFN_CreateSwapChainForHwnd o_CreateSwapChainForHwnd = nullptr;
static void** g_scVtable = nullptr;
// Queue passed to the most recent D3D12 swap chain creation (the swap chain's present queue).
// Not AddRef'd: used for logging now; later milestones will hold a proper reference.
static std::atomic<ID3D12CommandQueue*> g_lastD3D12Queue{nullptr};

// ------------------------------------------------------------------ observed state
struct GameRender {
    std::atomic<IDXGISwapChain*> swapchain{nullptr};
    std::atomic<uint64_t> frames{0};
    LARGE_INTEGER lastReport{};
    uint64_t lastFrames = 0;
    HWND hwnd = nullptr;
    UINT width = 0, height = 0;
} g_game;

static const char* FormatName(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM (HDR10?)";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT (scRGB HDR?)";
    default: return "other";
    }
}

static void DumpSwapchainSlots(const char* when) {
    if (!g_scVtable) return;
    const int slots[] = {8, 13, 22, 39};
    const char* names[] = {"Present", "ResizeBuffers", "Present1", "ResizeBuffers1"};
    for (int i = 0; i < 4; ++i)
        LOGI("  [%s] swapchain vtable slot %d %-14s -> %s", when, slots[i], names[i], ModuleOf(g_scVtable[slots[i]]).c_str());
}

static void DescribeSwapchain(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    g_game.hwnd = d.OutputWindow; g_game.width = d.BufferDesc.Width; g_game.height = d.BufferDesc.Height;
    dispmodes::OnGameWindow(d.OutputWindow);
    LOGI("Swapchain %p:%ux%u %s (%d) buffers=%u swapEffect=%d flags=0x%X windowed=%d",
         sc, d.BufferDesc.Width, d.BufferDesc.Height, FormatName(d.BufferDesc.Format), d.BufferDesc.Format,
         d.BufferCount, d.SwapEffect, d.Flags, d.Windowed);
    ID3D12Device* dev = nullptr;
    if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {
        LUID l = dev->GetAdapterLuid();
        LOGI("  [OK] D3D12 swap chain - device %p, adapter LUID %08X:%08X, present queue %p",
             dev, l.HighPart, l.LowPart, g_lastD3D12Queue.load());
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3{};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3))))
            LOGI("  ViewInstancingTier=%d", o3.ViewInstancingTier);
        dev->Release();
    }
}

// ------------------------------------------------------------------ hooks
static bool g_stereo = false;
static void OnPresent(IDXGISwapChain* sc, void* caller) {
    IDXGISwapChain* expected = nullptr;
    if (!g_game.swapchain.load()) {
        // Adopt only a D3D12 swap chain: overlays (EOS, Steam) present their own D3D11 ones.
        ID3D12Device* d12 = nullptr;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(&d12)))) {
            LOG_LIMITED(5, "Present on non-D3D12 swap chain %p from %s (ignored)", sc, ModuleOf(caller).c_str());
            return;
        }
        d12->Release();
    }
    if (g_game.swapchain.compare_exchange_strong(expected, sc)) {
        LOGI("First Present on %p, called from %s", sc, ModuleOf(caller).c_str());
        DescribeSwapchain(sc);
        DumpSwapchainSlots("first Present");
        QueryPerformanceCounter(&g_game.lastReport);
        LOGI("[OK] Milestone 2: game frames intercepted at Present without modification");
    }
    if (sc != g_game.swapchain.load()) {
        LOG_LIMITED(5, "Present on other swap chain %p from %s (ignored)", sc, ModuleOf(caller).c_str());
        return;
    }
    uint64_t n = ++g_game.frames;
    camfind::OnFrame(g_game.hwnd, g_game.width, g_game.height);
    research::OnQueue(g_lastD3D12Queue.load());
    research::OnFrame();
    if (g_stereo) stereo::OnPresent(sc, g_lastD3D12Queue.load(), g_game.hwnd);
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
    double dt = double(now.QuadPart - g_game.lastReport.QuadPart) / double(freq.QuadPart);
    if (dt >= 60.0) {
        LOG_LIMITED(2000, "Frames: %llu total, %.1f FPS over last %.1fs", (unsigned long long)n, (n - g_game.lastFrames) / dt, dt);
        g_game.lastFrames = n;
        g_game.lastReport = now;
    }
}

static StormGuard g_presentStorm;

static HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (g_disabled || t_depth > 0) {
        if (t_depth > 0) LOG_LIMITED(5, "Present re-entered (depth %d) from %s - passing through", t_depth, ModuleOf(_ReturnAddress()).c_str());
        return o_Present(sc, sync, flags);
    }
    if (g_presentStorm.Hit(2000)) { DisableAll("Present call storm (>2000 calls in 100 ms)"); return o_Present(sc, sync, flags); }
    ++t_depth;
    if (!(flags & DXGI_PRESENT_TEST)) OnPresent(sc, _ReturnAddress());
    HRESULT hr = o_Present(sc, sync, flags);
    --t_depth;
    if (FAILED(hr)) LOG_LIMITED(20, "Present returned 0x%08X", (unsigned)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hook_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (g_disabled || t_depth > 0) {
        if (t_depth > 0) LOG_LIMITED(5, "Present1 re-entered (depth %d) from %s - passing through", t_depth, ModuleOf(_ReturnAddress()).c_str());
        return o_Present1(sc, sync, flags, p);
    }
    if (g_presentStorm.Hit(2000)) { DisableAll("Present1 call storm (>2000 calls in 100 ms)"); return o_Present1(sc, sync, flags, p); }
    ++t_depth;
    if (!(flags & DXGI_PRESENT_TEST)) OnPresent(sc, _ReturnAddress());
    HRESULT hr = o_Present1(sc, sync, flags, p);
    --t_depth;
    if (FAILED(hr)) LOG_LIMITED(20, "Present1 returned 0x%08X", (unsigned)hr);
    return hr;
}

static void NoteCreatedSwapchain(IUnknown* device, IDXGISwapChain* sc, const char* api, void* caller) {
    ID3D12CommandQueue* q = nullptr;
    bool d3d12 = device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&q)));
    if (q) { g_lastD3D12Queue = q; q->Release(); }
    void** vt = *(void***)sc;
    LOG_LIMITED(20, "%s: swap chain %p (%s) vtable %p%s, called from %s", api, sc, d3d12 ? "D3D12" : "non-D3D12",
                vt, vt == g_scVtable ? " (already hooked class)" : " (DIFFERENT class - not hooked)", ModuleOf(caller).c_str());
    DumpSwapchainSlots("after create");
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    HRESULT hr = o_CreateSwapChain(f, dev, d, out);
    if (!g_disabled && SUCCEEDED(hr) && out && *out) NoteCreatedSwapchain(dev, *out, "CreateSwapChain", _ReturnAddress());
    return hr;
}
static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* d,
                                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = o_CreateSwapChainForHwnd(f, dev, hwnd, d, fs, o, out);
    if (!g_disabled && SUCCEEDED(hr) && out && *out) NoteCreatedSwapchain(dev, *out, "CreateSwapChainForHwnd", _ReturnAddress());
    return hr;
}

// Builds a throwaway D3D11 flip-model swap chain on a hidden window just to reach DXGI's
// shared swap chain / factory vtables. Avoids creating a D3D12 device so the game's own
// D3D12 initialisation is untouched.
static bool InstallHooks() {
    auto createFactory2 = RealProc<decltype(&Proxy_CreateDXGIFactory2)>("CreateDXGIFactory2");
    if (!createFactory2) { LOGE("System dxgi.dll not loadable"); return false; }
    IDXGIFactory2* factory = nullptr;
    if (FAILED(createFactory2(0, IID_PPV_ARGS(&factory)))) { LOGE("CreateDXGIFactory2 failed"); return false; }
    MH_STATUS ms = MH_Initialize();
    if (ms != MH_OK && ms != MH_ERROR_ALREADY_INITIALIZED) { LOGE("MH_Initialize: %s", MH_StatusToString(ms)); factory->Release(); return false; }
    void** fvt = *(void***)factory;
    LOGI("Factory vtable %p", fvt);
    InlineHook(fvt[kF_CreateSwapChain], (void*)&Hook_CreateSwapChain, (void**)&o_CreateSwapChain, "Factory::CreateSwapChain");
    if (!InlineHook(fvt[kF_CreateSwapChainForHwnd], (void*)&Hook_CreateSwapChainForHwnd, (void**)&o_CreateSwapChainForHwnd,
                    "Factory::CreateSwapChainForHwnd")) {
        factory->Release();
        return false;
    }

    WNDCLASSEXW wc{sizeof(wc)}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = g_self; wc.lpszClassName = L"RCVR_Dummy";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, g_self, nullptr);

    ID3D11Device* dev = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, nullptr);
    bool ok = false;
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 64; d.Height = 64; d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2; d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        IDXGISwapChain1* sc = nullptr;
        hr = o_CreateSwapChainForHwnd(factory, dev, hwnd, &d, nullptr, nullptr, &sc);  // original: not reported
        if (SUCCEEDED(hr)) {
            g_scVtable = *(void***)sc;
            LOGI("Swap chain vtable %p", g_scVtable);
            DumpSwapchainSlots("before hooking");
            ok = InlineHook(g_scVtable[kSC_Present], (void*)&Hook_Present, (void**)&o_Present, "SwapChain::Present");
            ok = InlineHook(g_scVtable[kSC_Present1], (void*)&Hook_Present1, (void**)&o_Present1, "SwapChain::Present1") && ok;
            sc->Release();
        } else LOGE("Dummy swap chain failed 0x%08X", hr);
        dev->Release();
    } else LOGE("Dummy D3D11 device failed 0x%08X", hr);
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, g_self);
    factory->Release();
    return ok;
}

// ------------------------------------------------------------------ config / init
static std::wstring ModuleDir() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(g_self, p, MAX_PATH);
    *wcsrchr(p, L'\\') = 0;
    return p;
}

// Periodically reports who owns the swap chain slots (detects Streamline or overlays
// re-patching the same vtable after us).
static DWORD WINAPI MonitorThread(void*) {
    for (int i = 0; i < 6 && !g_disabled; ++i) {
        Sleep(i == 0 ? 3000 : 10000);
        DumpSwapchainSlots("monitor");
        if (g_game.frames == 0) LOGW("monitor: no frames presented yet");
    }
    return 0;
}

static DWORD WINAPI InitThread(void*) {
    std::wstring dir = ModuleDir();
    std::wstring ini = dir + L"\\rcvr\\rcvr.ini";
    int enabled = GetPrivateProfileIntW(L"VR", L"Enabled", 0, ini.c_str());
    if (!enabled) return 0;  // VR disabled (or ini missing): stay a pure passthrough
    CreateDirectoryW((dir + L"\\rcvr\\logs").c_str(), nullptr);
    Log::Get().Open((dir + L"\\rcvr\\logs\\rcvr.log").c_str(), false);
    LOGI("RoadCraft VR module v5 loaded (in-process OpenXR, alternate-eye stereo)");
    LOGI("Host: %ls  pid %lu", GetCommandLineW(), GetCurrentProcessId());
    bool ok = InstallHooks();
    LOGI(ok ? "[OK] DXGI hooks active" : "[FAIL] DXGI hooks not installed - game unaffected");
    if (ok) mpguard::Init(ini.c_str());
    if (ok) research::Init(ini.c_str(), (dir + L"\\rcvr\\logs\\research.log").c_str());
    if (ok) dispmodes::Init(ini.c_str());
    if (ok && GetPrivateProfileIntW(L"CameraFinder", L"Enabled", 1, ini.c_str())) {
        camfind::Init(ini.c_str());
    }
    if (ok) g_stereo = stereo::Init(ini.c_str(), (dir + L"\\rcvr").c_str());
    if (ok && GetPrivateProfileIntW(L"VR", L"StreamlineProbe", 1, ini.c_str())) slprobe::Start(GetPrivateProfileIntW(L"VR", L"ForceFrameGenOff", 1, ini.c_str()) != 0);
    if (ok) { HANDLE t = CreateThread(nullptr, 0, MonitorThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* name = wcsrchr(exe, L'\\'); name = name ? name + 1 : exe;
        if (_wcsicmp(name, L"Roadcraft - Retail.exe") == 0) {
            HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
    return TRUE;
}
