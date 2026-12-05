// Read-only probe: logs which buffers the game hands to NVIDIA Streamline (slSetTag / slSetTagForFrame).
// DLSS Frame Generation asks games for a HUD-less colour buffer and a UI colour+alpha buffer; if RoadCraft
// provides them, the 3D scene and the UI can be separated exactly (scene in stereo, UI on a floating panel).
// Nothing is modified: the hooks log and forward every call unchanged.
#include "sl_probe.h"
#include "ui_sep.h"
#include "../common/log.h"
#include <MinHook.h>
#include <d3d12.h>
#include <atomic>
#include <cstdint>

using namespace rcvr;

namespace slprobe {

using PFN_SetTag = int(__cdecl*)(const void* viewport, const uint8_t* tags, uint32_t n, void* cmd);
using PFN_SetTagForFrame = int(__cdecl*)(const void* frame, const void* viewport, const uint8_t* tags, uint32_t n, void* cmd);
static PFN_SetTag o_SetTag = nullptr;
static PFN_SetTagForFrame o_SetTagForFrame = nullptr;

// sl::ResourceTag (SL 2.x): BaseStructure {next, 16-byte GUID, size_t version} = 32 bytes, then
// Resource* +32, BufferType +40, ResourceLifecycle +44, const Extent* +48; sizeof = 56.
// sl::Resource: BaseStructure (32), ResourceType +32, void* native +40.
static const size_t kTagSize = 56;

struct Seen { uint32_t type; void* native; };
static Seen g_seen[96];
static std::atomic<int> g_nSeen{0};
static std::atomic<uint64_t> g_calls{0};
static std::atomic<uint64_t> g_nullTags{0};
static std::atomic<uint32_t> g_typeMask{0};

static bool ReadTag(const uint8_t* t, uint32_t& type, uint32_t& life, void*& native, uint32_t& resType, uint64_t& ver, uint32_t& state) {
    __try {
        ver = *(const uint64_t*)(t + 24);
        const uint8_t* res = *(const uint8_t* const*)(t + 32);
        type = *(const uint32_t*)(t + 40);
        life = *(const uint32_t*)(t + 44);
        native = nullptr; resType = 0xFFFFFFFF; state = 0xFFFFFFFF;
        if (res) { resType = *(const uint32_t*)(res + 32); native = *(void* const*)(res + 40); state = *(const uint32_t*)(res + 64); }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool Desc(void* native, D3D12_RESOURCE_DESC& d) {
    __try { d = ((ID3D12Resource*)native)->GetDesc(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static std::atomic<uint64_t> g_typeCount[32];

static void Inspect(const char* fn, const uint8_t* tags, uint32_t n, void* cmd) {
    ++g_calls;
    if (!tags || n > 64) return;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t type, life, resType, state; void* native; uint64_t ver;
        if (!ReadTag(tags + i * kTagSize, type, life, native, resType, ver, state)) return;
        if (type < 32) { g_typeMask |= 1u << type; ++g_typeCount[type]; }
        if (!native) ++g_nullTags;
        uisep::OnTag(type, native, state, cmd);
        int k = g_nSeen.load();
        bool known = false;
        for (int j = 0; j < k && j < 96; ++j) if (g_seen[j].type == type && g_seen[j].native == native) { known = true; break; }
        if (known || k >= 96) continue;
        g_seen[k] = {type, native}; g_nSeen = k + 1;
        D3D12_RESOURCE_DESC d{};
        if (native && Desc(native, d))
            LOGI("SL tag via %s: buffer type %u, lifecycle %u, resource %p (%llux%u, DXGI format %d, dim %d, state 0x%X), struct ver %llu",
                 fn, type, life, native, (unsigned long long)d.Width, d.Height, (int)d.Format, (int)d.Dimension, state, (unsigned long long)ver);
        else
            LOGI("SL tag via %s: buffer type %u, lifecycle %u, resource %p (res type %u), struct ver %llu", fn, type, life, native, resType, (unsigned long long)ver);
    }
}

static int __cdecl Hook_SetTag(const void* vp, const uint8_t* tags, uint32_t n, void* cmd) {
    Inspect("slSetTag", tags, n, cmd);
    return o_SetTag(vp, tags, n, cmd);
}
static int __cdecl Hook_SetTagForFrame(const void* fr, const void* vp, const uint8_t* tags, uint32_t n, void* cmd) {
    Inspect("slSetTagForFrame", tags, n, cmd);
    return o_SetTagForFrame(fr, vp, tags, n, cmd);
}

// ---- DLSS Frame Generation: the game only provides its HUD-less / UI buffers while frame generation is
// enabled in its settings, but generated frames would mix the two eyes. The game's options call is wrapped so
// Streamline always receives mode eOff (0) while the game itself keeps FG "on" and keeps tagging the buffers.
// sl::DLSSGOptions: BaseStructure (32 bytes), then DLSSGMode mode (+32): eOff 0, eOn 1, eAuto 2.
using PFN_GetFeatureFunction = int(__cdecl*)(uint32_t feature, const char* name, void** fn);
using PFN_DLSSGSetOptions = int(__cdecl*)(const void* viewport, const uint8_t* options);
static PFN_DLSSGSetOptions o_DLSSGSetOptions = nullptr;
static bool g_forceFgOff = true;
static const uint32_t kFeatureDLSS_G = 1000;

static size_t CopyOpts(const uint8_t* src, uint8_t* dst) {
    for (size_t n : {1024u, 512u, 256u, 128u, 64u}) {
        __try { memcpy(dst, src, n); return n; } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return 0;
}
static int __cdecl Hook_DLSSGSetOptions(const void* vp, const uint8_t* opts) {
    alignas(16) uint8_t copy[1024];
    size_t n = opts ? CopyOpts(opts, copy) : 0;
    uint32_t mode = n >= 36 ? *(const uint32_t*)(copy + 32) : 0;
    static uint32_t lastMode = 0xFFFFFFFF;
    if (mode != lastMode) {
        lastMode = mode;
        LOGI("Game sets DLSS Frame Generation mode %u (%s)%s", mode, mode == 0 ? "off" : mode == 1 ? "on" : mode == 2 ? "auto" : "?",
             (g_forceFgOff && mode != 0) ? " - forwarded as OFF: no generated frames in VR, game keeps providing its UI buffers" : "");
    }
    if (g_forceFgOff && mode != 0 && n >= 36) {
        *(uint32_t*)(copy + 32) = 0;
        return o_DLSSGSetOptions(vp, copy);
    }
    return o_DLSSGSetOptions(vp, opts);
}
static void HookFrameGen(HMODULE sl) {
    auto get = (PFN_GetFeatureFunction)GetProcAddress(sl, "slGetFeatureFunction");
    if (!get) { LOGI("SL: slGetFeatureFunction not exported"); return; }
    for (int i = 0; i < 360; ++i) {  // up to 3 min: the feature only resolves once Streamline is initialised
        void* fn = nullptr;
        int r = -1;
        __try { r = get(kFeatureDLSS_G, "slDLSSGSetOptions", &fn); } __except (EXCEPTION_EXECUTE_HANDLER) { r = -2; }
        if (r == 0 && fn) {
            MH_STATUS s = MH_CreateHook(fn, (void*)&Hook_DLSSGSetOptions, (void**)&o_DLSSGSetOptions);
            if (s == MH_OK) s = MH_EnableHook(fn);
            LOGI("SL: frame generation options hook: %s (force off %d)", MH_StatusToString(s), g_forceFgOff ? 1 : 0);
            return;
        }
        Sleep(500);
    }
    LOGI("SL: DLSS Frame Generation feature not available (not supported or not loaded)");
}

static DWORD WINAPI Watch(void*) {
    HMODULE sl = nullptr;
    for (int i = 0; i < 1200 && !sl; ++i) { sl = GetModuleHandleW(L"sl.interposer.dll"); if (!sl) Sleep(100); }
    if (!sl) { LOGI("SL probe: sl.interposer.dll not loaded within 120 s (Streamline unused)"); return 0; }
    int hooked = 0;
    struct { const char* name; void* detour; void** orig; } h[] = {
        {"slSetTag", (void*)&Hook_SetTag, (void**)&o_SetTag},
        {"slSetTagForFrame", (void*)&Hook_SetTagForFrame, (void**)&o_SetTagForFrame}};
    for (auto& x : h) {
        void* p = (void*)GetProcAddress(sl, x.name);
        if (!p) { LOGI("SL probe: %s not exported", x.name); continue; }
        MH_STATUS s = MH_CreateHook(p, x.detour, x.orig);
        if (s == MH_OK) s = MH_EnableHook(p);
        LOGI("SL probe: hook %s: %s", x.name, MH_StatusToString(s));
        if (s == MH_OK) ++hooked;
    }
    HookFrameGen(sl);
    for (int i = 0; i < 30 && hooked; ++i) {  // periodic summary for the first 10 minutes
        Sleep(20000);
        LOGI("SL probe: %llu tag calls so far, buffer types seen mask 0x%08X, %d distinct resources; tags by type: 0:%llu 2:%llu 23:%llu; empty tags %llu",
             (unsigned long long)g_calls.load(), g_typeMask.load(), g_nSeen.load(), (unsigned long long)g_typeCount[0].load(),
             (unsigned long long)g_typeCount[2].load(), (unsigned long long)g_typeCount[23].load(), (unsigned long long)g_nullTags.load());
    }
    return 0;
}

void Start(bool forceFrameGenOff) {
    g_forceFgOff = forceFrameGenOff;
    HANDLE t = CreateThread(nullptr, 0, Watch, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

} // namespace slprobe
