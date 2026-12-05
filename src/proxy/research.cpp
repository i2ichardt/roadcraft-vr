// Read-only research logger (see research.h). Layouts are from docs/RENDER_RESEARCH.md ("Mapping pass 2").
// Every read goes through SafeRead. The one write is the PIP experiment switch (PipTestKey, off unless set).
// The only game function called is the PIP list getter (exe+0x1754E70), a plain getter that FrameSetup itself calls every frame on this thread.
#include "research.h"
#include "../common/log.h"
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <cwchar>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <MinHook.h>
extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** f);  // proxy.cpp: the real CreateDXGIFactory1

namespace research {

static uintptr_t ExeBase() { return (uintptr_t)GetModuleHandleW(nullptr); }
static bool SafeRead(const void* src, void* dst, size_t n) {
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template <class T> static T Rd(const void* base, size_t off, T def = T()) {
    T v; return SafeRead((const char*)base + off, &v, sizeof(T)) ? v : def;
}

// ---- game layout (this build)
static const size_t kViewStride = 0xAB0, kViewsOff = 0x08, kCountOff = 0x2AC08;
static const uint32_t kFlagLodRva = 0x50D7899;     // byte: FOV-based detail scale on/off
static const uint32_t kSettingsRva = 0x53791E0;    // ptr: settings object (+0x3E0 base FOV)
static const uint32_t kStereo3DRva = 0x5912FD8;    // byte: Video.Stereo3D value
static const uint32_t kNearRva = 0x50D7734, kFarRva = 0x50D7738;  // main camera near/far
static const uint32_t kPipRegRva = 0x5409688;      // ptr: PIP registry object
static const uint32_t kPipListRva = 0x1754E70;     // PIP list getter
static const uint8_t kPipListSig[] = {0x48, 0x83, 0xEC, 0x28, 0xE8};
static const uint8_t kPipListSig2[] = {0x3B, 0x88, 0x28, 0x07, 0x00, 0x00, 0x7C, 0x0B, 0x33, 0xC9};

// PIP experiment (PipTestKey): FrameSetup reads this byte every frame and passes it to RegisterPip as
// "add": 1 registers a full-quality PIP of the main camera (entry flags 0x40, render target at the game's
// resolution), 0 unregisters it and frees its render target. The game itself never sets it.
static const uint32_t kPipSwitchRva = 0x5452B58;
static const uint32_t kPipSwitchReadRva = 0x1A7D25E;   // movzx edi, byte ptr [rip+rel32] in FrameSetup
static int g_pipKey = 0;
static bool g_pipKeyWas = false;
static std::atomic<int> g_dumpIn{0};   // frames until a requested dump (after the switch changes)

static bool g_on = false;
static void LogMemory(const char* why);
static void ClearCandidates();
static std::atomic<DWORD> g_armUntil{0};
static DWORD g_lastMem = 0;
static FILE* g_f = nullptr;
static int g_key = VK_F10;
static bool g_keyWas = false;
static std::atomic<bool> g_dumpReq{false};
static std::atomic<bool> g_pipOk{false};
static uint64_t g_lastSig = 0;
static DWORD g_lastSummary = 0, g_start = 0;
static int g_fullDumps = 0, g_frames = 0;
static const int kMaxAutoDumps = 120;

static void W(const char* fmt, ...) {
    if (!g_f) return;
    char b[1024];
    va_list a; va_start(a, fmt); vsnprintf(b, sizeof(b), fmt, a); va_end(a);
    fprintf(g_f, "[%7.1fs] %s\n", (GetTickCount() - g_start) / 1000.0, b);
}

bool Enabled() { return g_on; }

void Init(const wchar_t* ini, const wchar_t* logPath) {
    g_on = GetPrivateProfileIntW(L"Research", L"Enabled", 0, ini) != 0;
    if (!g_on) return;
    g_key = GetPrivateProfileIntW(L"Research", L"DumpKey", VK_F10, ini);
    g_pipKey = GetPrivateProfileIntW(L"Research", L"PipTestKey", 0, ini);
    g_start = GetTickCount();
    g_f = _wfopen(logPath, L"w");
    if (!g_f) { LOGW("Research log could not be opened - research logging off"); g_on = false; return; }
    setvbuf(g_f, nullptr, _IOFBF, 1 << 16);
    uint8_t a[sizeof(kPipListSig)], b[sizeof(kPipListSig2)];
    const uint8_t* fn = (const uint8_t*)ExeBase() + kPipListRva;
    g_pipOk = SafeRead(fn, a, sizeof(a)) && !memcmp(a, kPipListSig, sizeof(a)) &&
              SafeRead(fn + 16, b, sizeof(b)) && !memcmp(b, kPipListSig2, sizeof(b));
    W("RoadCraft VR research log (read-only). Dump key %d. PIP list getter %s.", g_key, g_pipOk ? "found" : "NOT found (PIP list skipped)");
    LOGI("Research logging ON -> research.log (dump key %d)", g_key);
    fflush(g_f);
}

void OnFrame() {
    if (!g_on) return;
    bool down = g_key && (GetAsyncKeyState(g_key) & 0x8000) != 0;
    if (down && !g_keyWas) g_dumpReq = true;
    g_keyWas = down;
    bool pd = g_pipKey && (GetAsyncKeyState(g_pipKey) & 0x8000) != 0;
    if (pd && !g_pipKeyWas) {
        // Only if FrameSetup's read of the switch is where this build has it (movzx edi, byte [rip+rel32]).
        uint8_t code[7] = {};
        const uint8_t* at = (const uint8_t*)ExeBase() + kPipSwitchReadRva;
        bool ok = SafeRead(at, code, 7) && code[0] == 0x0F && code[1] == 0xB6 && code[2] == 0x3D;
        if (ok) { int32_t rel; memcpy(&rel, code + 3, 4); ok = (uint32_t)(kPipSwitchReadRva + 7 + rel) == kPipSwitchRva; }
        if (!ok) {
            LOGW("PIP test: switch not found in this game build - key ignored");
            W("PIP test: switch read not found - key ignored");
        } else {
            volatile uint8_t* sw = (volatile uint8_t*)(ExeBase() + kPipSwitchRva);
            uint8_t v = 0;
            if (SafeRead((const void*)sw, &v, 1)) {
                v = v ? 0 : 1;
                if (v) { ClearCandidates(); g_armUntil = (GetTickCount() + 6000) | 1; }
                else { g_armUntil = 0; ClearCandidates(); }
                *sw = v;
                LOGI("PIP test: game's main-camera PIP %s (PIP test key)", v ? "ON" : "OFF");
                W("==== PIP test switch -> %u", v);
                g_dumpIn = 10;
                LogMemory(v ? "PIP switched on" : "PIP switched off");
            }
        }
    }
    g_pipKeyWas = pd;
    DWORD now = GetTickCount();
    if (now - g_lastMem > 10000) { g_lastMem = now; LogMemory("every 10 s"); }
}

// ---- PIP picture finder: render target views created right after the PIP is switched on
using PFN_CreateRTV = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
static PFN_CreateRTV o_CreateRTV = nullptr;
static std::atomic<bool> g_rtvHookTried{false};
static SRWLOCK g_candLock = SRWLOCK_INIT;
static ID3D12Resource* g_cand[24] = {};
static int g_candN = 0;
static std::atomic<int> g_rtvSeen{0};
static bool Is8BitColour(DXGI_FORMAT f) {
    return (f >= DXGI_FORMAT_R8G8B8A8_TYPELESS && f <= DXGI_FORMAT_R8G8B8A8_SINT) ||
           (f >= DXGI_FORMAT_B8G8R8A8_UNORM && f <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM;
}
static void STDMETHODCALLTYPE Hook_CreateRTV(ID3D12Device* dev, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* vd, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_CreateRTV(dev, r, vd, h);
    DWORD until = g_armUntil.load();
    if (!r || !until || (int)(GetTickCount() - until) > 0) return;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    ++g_rtvSeen;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width < 512 || !Is8BitColour(d.Format)) return;
    // Test 3 lost the GPU reading the others (transient, aliased pipeline targets). The PIP's own render target
    // is created by the engine's texture manager with format 0x1B (R8G8B8A8_TYPELESS) and no simultaneous access.
    if (d.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) {
        static std::atomic<int> skipped{0};
        if (skipped++ < 40) W("PIP finder: skipped %p %llux%u fmt %d flags %X", (void*)r, (unsigned long long)d.Width, d.Height, (int)d.Format, (unsigned)d.Flags);
        return;
    }
    AcquireSRWLockExclusive(&g_candLock);
    bool have = false;
    for (int i = 0; i < g_candN; ++i) if (g_cand[i] == r) have = true;
    if (!have && g_candN < 24) {
        r->AddRef();
        g_cand[g_candN] = r;
        W("PIP finder: candidate %d = render target %p  %llux%u fmt %d (view fmt %d) flags %X", g_candN, (void*)r,
          (unsigned long long)d.Width, d.Height, (int)d.Format, vd ? (int)vd->Format : -1, (unsigned)d.Flags);
        ++g_candN;
    }
    ReleaseSRWLockExclusive(&g_candLock);
}
static void ClearCandidates() {
    AcquireSRWLockExclusive(&g_candLock);
    for (int i = 0; i < g_candN; ++i) g_cand[i]->Release();
    g_candN = 0;
    ReleaseSRWLockExclusive(&g_candLock);
}
void OnQueue(ID3D12CommandQueue* q) {
    if (!g_on || !g_pipKey || !q || g_rtvHookTried.exchange(true)) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) { g_rtvHookTried = false; return; }
    void* target = (*(void***)dev)[20];   // ID3D12Device::CreateRenderTargetView
    MH_STATUS s = MH_CreateHook(target, (void*)&Hook_CreateRTV, (void**)&o_CreateRTV);
    if (s == MH_OK) s = MH_EnableHook(target);
    W("PIP finder: render target view hook: %s", MH_StatusToString(s));
    LOGI("PIP finder: render target view hook: %s", MH_StatusToString(s));
    dev->Release();
}
bool PipOn() {
    if (!g_on || !g_pipKey) return false;
    uint8_t v = 0;
    return SafeRead((const void*)(ExeBase() + kPipSwitchRva), &v, 1) && v;
}
ID3D12Resource* PipTarget() {
    AcquireSRWLockShared(&g_candLock);
    ID3D12Resource* r = g_candN ? g_cand[0] : nullptr;
    ReleaseSRWLockShared(&g_candLock);
    return r;
}
int PipCandidates(void** out, int max) {
    AcquireSRWLockShared(&g_candLock);
    int n = g_candN < max ? g_candN : max;
    for (int i = 0; i < n; ++i) out[i] = g_cand[i];
    ReleaseSRWLockShared(&g_candLock);
    return n;
}

// ---- graphics memory (video memory budget of the GPU with the most dedicated memory)
static IDXGIAdapter3* g_adapter = nullptr;
static bool g_adapterTried = false;

static void LogMemory(const char* why) {
    if (!g_adapterTried) {
        g_adapterTried = true;
        IDXGIFactory1* f = nullptr;
        if (SUCCEEDED(Proxy_CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f)) && f) {
            SIZE_T best = 0;
            IDXGIAdapter1* a = nullptr;
            for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_ADAPTER_DESC1 d{};
                a->GetDesc1(&d);
                IDXGIAdapter3* a3 = nullptr;
                if (d.DedicatedVideoMemory > best && SUCCEEDED(a->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&a3))) {
                    if (g_adapter) g_adapter->Release();
                    g_adapter = a3; best = d.DedicatedVideoMemory;
                }
                a->Release();
            }
            f->Release();
            if (g_adapter) W("GPU memory: card has %llu MB dedicated", (unsigned long long)(best >> 20));
        }
    }
    if (!g_adapter) return;
    DXGI_QUERY_VIDEO_MEMORY_INFO l{}, n{};
    g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &l);
    g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &n);
    W("GPU memory (%s): game uses %llu of %llu MB on the card, %llu MB spilled to system memory", why,
      (unsigned long long)(l.CurrentUsage >> 20), (unsigned long long)(l.Budget >> 20), (unsigned long long)(n.CurrentUsage >> 20));
    LOGI("GPU memory (%s): %llu of %llu MB on the card, %llu MB in system memory", why,
         (unsigned long long)(l.CurrentUsage >> 20), (unsigned long long)(l.Budget >> 20), (unsigned long long)(n.CurrentUsage >> 20));
    fflush(g_f);
}

// ---- find the D3D12 resource behind an engine texture object (read-only, plus QueryInterface/GetDesc)
static bool InD3D12Module(uintptr_t a) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) || !m) return false;
    wchar_t n[MAX_PATH] = {};
    GetModuleFileNameW(m, n, MAX_PATH);
    for (wchar_t* p = n; *p; ++p) *p = towlower(*p);
    return wcsstr(n, L"d3d12") != nullptr;
}
static bool ResDesc(void* p, D3D12_RESOURCE_DESC* d) {
    __try {
        ID3D12Resource* r = nullptr;
        if (FAILED(((IUnknown*)p)->QueryInterface(__uuidof(ID3D12Resource), (void**)&r)) || !r) return false;
        *d = r->GetDesc();
        r->Release();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void FindResource(uintptr_t obj, int slot) {
    int found = 0;
    for (int i = 0; i < 0x40 && found < 4; ++i) {
        uintptr_t p = Rd<uintptr_t>((void*)obj, i * 8);
        if (p < 0x10000 || (p & 7)) continue;
        for (int j = -1; j < 0x20 && found < 4; ++j) {   // j = -1: p itself; else one level deeper
            uintptr_t q = j < 0 ? p : Rd<uintptr_t>((void*)p, j * 8);
            if (q < 0x10000 || (q & 7)) continue;
            uintptr_t vt = Rd<uintptr_t>((void*)q, 0);
            if (!vt || !InD3D12Module(vt)) continue;
            D3D12_RESOURCE_DESC d{};
            if (ResDesc((void*)q, &d)) {
                W("    T%02d D3D12 resource at obj+0x%X%s: %p  %llux%u fmt %d dim %d mips %u flags %X", slot, i * 8,
                  j < 0 ? "" : " (deeper)", (void*)q, (unsigned long long)d.Width, d.Height, (int)d.Format, (int)d.Dimension,
                  d.MipLevels, (unsigned)d.Flags);
                ++found;
            }
        }
    }
    if (!found) W("    T%02d no D3D12 resource found within 2 levels", slot);
}

static void Globals() {
    uint8_t lodFlag = Rd<uint8_t>((void*)(ExeBase() + kFlagLodRva), 0, 0xEE);
    uint8_t st3d = Rd<uint8_t>((void*)(ExeBase() + kStereo3DRva), 0, 0xEE);
    float nearZ = Rd<float>((void*)(ExeBase() + kNearRva), 0), farZ = Rd<float>((void*)(ExeBase() + kFarRva), 0);
    uintptr_t set = Rd<uintptr_t>((void*)(ExeBase() + kSettingsRva), 0);
    float baseFov = set ? Rd<float>((void*)set, 0x3E0, -1.f) : -1.f;
    W("GLOBALS lodFovFlag=%u baseFov=%.2f stereo3D=%u mainNear=%.3f mainFar=%.1f", lodFlag, baseFov, st3d, nearZ, farZ);
}

static void DumpView(const char* v, int i) {
    uint64_t fl = Rd<uint64_t>(v, 0x00);
    const char* cam = v + 0x44;
    float pos[3] = {Rd<float>(v, 0x6AC), Rd<float>(v, 0x6B0), Rd<float>(v, 0x6B4)};
    W("  V%02d flags=%011llX passed=%011llX kind=%u camId=%u id=%u opt=%02X maxDist=%.0f lod=%.4f",
      i, (unsigned long long)fl, (unsigned long long)Rd<uint64_t>(v, 0x18), Rd<uint32_t>(v, 0x08), Rd<uint8_t>(v, 0x0C),
      Rd<uint32_t>(v, 0x10), Rd<uint8_t>(v, 0x14), Rd<float>(v, 0x20), Rd<float>(v, 0x28));
    W("      fov %.2f x %.2f  near %.3f far %.1f  window L%.4f B%.4f W%.4f H%.4f  scr %.0fx%.0f",
      Rd<float>(cam, 0x2D0), Rd<float>(cam, 0x2D4), Rd<float>(cam, 0x80), Rd<float>(cam, 0x84),
      Rd<float>(cam, 0x12C), Rd<float>(cam, 0x130), Rd<float>(cam, 0x134), Rd<float>(cam, 0x138),
      Rd<float>(cam, 0x144), Rd<float>(cam, 0x148));
    W("      pos %.2f %.2f %.2f  moved %u reset %u  pipIdx %d  idx3C %u idx3D %u  proj00 %.4f proj11 %.4f proj20 %.4f",
      pos[0], pos[1], pos[2], Rd<uint8_t>(v, 0xA84), Rd<uint8_t>(v, 0xA85), Rd<int32_t>(v, 0xAA8),
      Rd<uint8_t>(v, 0x3C), Rd<uint8_t>(v, 0x3D), Rd<float>(v, 0x46C), Rd<float>(v, 0x46C + 20), Rd<float>(v, 0x46C + 32));
}

static void DumpPip() {
    if (!g_pipOk) return;
    using Fn = void* (*)();
    void* lst = ((Fn)(ExeBase() + kPipListRva))();
    if (!lst) { W("PIP list: none"); return; }
    uintptr_t ents = Rd<uintptr_t>(lst, 0);
    int n = Rd<int32_t>(lst, 8, -1);
    W("PIP list %p: %d entries", lst, n);
    for (int i = 0; i < n && i < 32 && ents; ++i) {
        const char* e = (const char*)ents + i * 0x50;
        uintptr_t cam = Rd<uintptr_t>(e, 0x08);
        if (!cam) { W("  P%02d (empty) flags=%02X tex=%d", i, Rd<uint8_t>(e, 0), Rd<int32_t>(e, 0x4C)); continue; }
        W("  P%02d flags=%02X cam=%p near=%.3f far=%.1f tex=%d cnt38=%d  cam: fov %.2f x %.2f scr %.0fx%.0f c154=%d c2CC=%d pos %.2f %.2f %.2f",
          i, Rd<uint8_t>(e, 0), (void*)cam, Rd<float>(e, 0x14), Rd<float>(e, 0x18), Rd<int32_t>(e, 0x4C), Rd<int32_t>(e, 0x38),
          Rd<float>((void*)cam, 0x2D0), Rd<float>((void*)cam, 0x2D4), Rd<float>((void*)cam, 0x144), Rd<float>((void*)cam, 0x148),
          Rd<int32_t>((void*)cam, 0x154), Rd<int32_t>((void*)cam, 0x2CC),
          Rd<float>((void*)cam, 0x30), Rd<float>((void*)cam, 0x34), Rd<float>((void*)cam, 0x38));
    }
    // Texture slot table of the registry: [reg+0x30] -> {data, count}, 0x18-byte slots, byte +0x10 = free.
    uintptr_t reg = Rd<uintptr_t>((void*)(ExeBase() + kPipRegRva), 0);
    uintptr_t tbl = reg ? Rd<uintptr_t>((void*)reg, 0x30) : 0;
    uintptr_t data = tbl ? Rd<uintptr_t>((void*)tbl, 0) : 0;
    int cnt = tbl ? Rd<int32_t>((void*)tbl, 8, -1) : -1;
    W("PIP texture slots: reg=%p table=%p count=%d", (void*)reg, (void*)tbl, cnt);
    for (int i = 0; i < cnt && i < 16 && data; ++i) {
        uint32_t s[6] = {};
        SafeRead((const char*)data + i * 0x18, s, sizeof(s));
        W("  T%02d %08X %08X %08X %08X %08X %08X", i, s[0], s[1], s[2], s[3], s[4], s[5]);
        uintptr_t obj = Rd<uintptr_t>((const char*)data + i * 0x18, 0);
        if (obj) FindResource(obj, i);
    }
}

void OnFrameViews(const void* list) {
    if (!g_on || !g_f || !list) return;
    ++g_frames;
    const char* L = (const char*)list;
    int n = Rd<int32_t>(L, kCountOff, -1);
    if (n < 0 || n > 64) { static int bad = 0; if (bad++ < 5) W("view count %d out of range - skipped", n); return; }
    // Signature: count plus every view's flags, so a new kind of view (cab, mirror, menu) triggers a dump.
    uint64_t sig = 1469598103934665603ull ^ (uint64_t)n;
    for (int i = 0; i < n; ++i) { sig ^= Rd<uint64_t>(L + kViewsOff + i * kViewStride, 0); sig *= 1099511628211ull; }
    DWORD now = GetTickCount();
    bool req = g_dumpReq.exchange(false);
    if (int d = g_dumpIn.load(); d > 0 && g_dumpIn.exchange(d - 1) == 1) req = true;
    bool changed = sig != g_lastSig && g_fullDumps < kMaxAutoDumps;
    if (req || changed) {
        g_lastSig = sig; ++g_fullDumps;
        W("==== %s dump (frame %d): %d views, posCount=%d mainLod=%.4f count2AF18=%d",
          req ? "KEY" : "CHANGE", g_frames, n, Rd<int32_t>(L, 0x2AF10), Rd<float>(L, 0x2AF14), Rd<int32_t>(L, 0x2AF18));
        Globals();
        for (int i = 0; i < n; ++i) DumpView(L + kViewsOff + i * kViewStride, i);
        DumpPip();
        fflush(g_f);
        g_lastSummary = now;
    } else if (now - g_lastSummary > 15000) {
        g_lastSummary = now;
        char b[600]; int k = 0;
        for (int i = 0; i < n && k < 560; ++i) k += snprintf(b + k, sizeof(b) - k, "%llX ", (unsigned long long)Rd<uint64_t>(L + kViewsOff + i * kViewStride, 0));
        const char* v0 = L + kViewsOff;
        W("summary frame %d: %d views [%s] V0 fov %.2f lod %.4f reset %u", g_frames, n, b,
          Rd<float>(v0 + 0x44, 0x2D0), Rd<float>(v0, 0x28), Rd<uint8_t>(v0, 0xA85));
        fflush(g_f);
    }
}

}  // namespace research
