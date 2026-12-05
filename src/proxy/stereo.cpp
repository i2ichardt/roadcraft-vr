// In-process OpenXR + alternate-eye stereo. See stereo.h for the design.
#define XR_NO_PROTOTYPES
#include "../common/xr_util.h"
#include "../common/log.h"
#include "stereo.h"
#include "camera_finder.h"
#include "ui_sep.h"
#include "mirror.h"
#include "display_modes.h"
#include "mp_guard.h"
#include "research.h"
#include "sig_scan.h"
#include "dbg_trace.h"
#include <MinHook.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>

#pragma comment(lib, "d3d12.lib")

using namespace rcvr;

namespace stereo {

// ------------------------------------------------------------------ OpenXR function table
static PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr_ = nullptr;
#define RCVR_XR_FUNCS(X)                                                                                  \
    X(xrEnumerateInstanceExtensionProperties) X(xrCreateInstance) X(xrDestroyInstance)                   \
    X(xrGetInstanceProperties) X(xrGetSystem) X(xrEnumerateViewConfigurationViews) X(xrCreateSession)    \
    X(xrDestroySession) X(xrCreateReferenceSpace) X(xrDestroySpace) X(xrEnumerateSwapchainFormats)       \
    X(xrCreateSwapchain) X(xrDestroySwapchain) X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage)  \
    X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) X(xrPollEvent) X(xrBeginSession) X(xrEndSession)  \
    X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrLocateSpace)                       \
    X(xrGetD3D12GraphicsRequirementsKHR)
#define RCVR_DECL(f) static PFN_##f f##_ = nullptr;
RCVR_XR_FUNCS(RCVR_DECL)
#undef RCVR_DECL
static PFN_xrGetDisplayRefreshRateFB xrGetDisplayRefreshRateFB_ = nullptr;

static bool LoadXrFuncs(XrInstance inst) {
    if (inst == XR_NULL_HANDLE) {  // only the pre-instance entry points may be queried without an instance
        xrGetInstanceProcAddr_(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&xrEnumerateInstanceExtensionProperties_);
        xrGetInstanceProcAddr_(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&xrCreateInstance_);
        return xrEnumerateInstanceExtensionProperties_ && xrCreateInstance_;
    }
    bool ok = true;
#define RCVR_LOAD(f)     if (XR_FAILED(xrGetInstanceProcAddr_(inst, #f, (PFN_xrVoidFunction*)&f##_)) || !f##_) { ok = false; LOGW("OpenXR: %s unavailable", #f); }
    RCVR_XR_FUNCS(RCVR_LOAD)
#undef RCVR_LOAD
    return ok;
}

#define LIMITED(n, ...) do { static std::atomic<int> _c{0}; if (_c++ < (n)) LOGI(__VA_ARGS__); } while (0)

// ------------------------------------------------------------------ settings
struct Settings {
    bool stereo = true;
    bool positional = true;
    bool swapEyes = false;
    float worldScale = 1.f;
    float ipdScale = 1.f;
    float predictFrames = 2.f;
    int recenterKey = VK_F6;
    int toggleKey = VK_F5;
    bool inPlace = true;
    bool earlyEye = true;        // also write the eye pose right after the game's camera update (detail/culling jobs)
    float cullFov = 150.f;
    bool detailFix = true;       // detail level as in normal play (the eye FOV would make it pick coarser models)
    float detailScale = 1.f;     // multiplier on that (lower = more detail)
    int detailKey = VK_F9;       // detail fix on/off (for comparing)
    bool symmetric = true;
    int screenMode = 0;          // 0 auto (menus/loading on a virtual screen), 1 always screen, 2 always stereo
    int screenKey = VK_INSERT;   // cycles auto -> screen -> stereo
    float screenDist = 2.5f, screenWidth = 3.2f;  // metres
    bool uiSep = true;           // eyes get the HUD-less image, UI goes to a floating panel
    float hudDist = 2.5f, hudWidth = 3.0f;
    float uiThreshold = 0.02f, uiGain = 25.f;
    int snapshotKey = VK_F8;
    int cullKey = VK_END;
    int traceKey = VK_NEXT;      // Page Down: 4 s camera-read trace (diagnostic)        // cycles the culling FOV 150 / 170 / 130 (diagnostic)
    int uiCamKey = VK_HOME;      // cycles the camera-pose mode used for waypoint markers (diagnostic)
    bool monitorFix = true;      // undistorted left-eye view on the PC monitor while stereo runs
    int screenShapeKey = VK_PRIOR;  // Page Up: virtual screen shape = image shape / 16:9 (for non-16:9 game resolutions)
} g_cfg;

// ------------------------------------------------------------------ game hooks (exe RVAs)
static const uint32_t kDeriveRva = 0x1FA8060;       // DeriveRenderView(RenderView* rv, const CamDesc* cd)
static const uint8_t kDeriveSig[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10, 0x57,
                                     0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00, 0x0F, 0x10, 0x02};
static const uint32_t kProjRva = 0x23BDD10;         // BuildProjection(const CamDesc* cd, float* out, near, far)
static const uint8_t kProjSig[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,
                                   0xF3, 0x0F, 0x10, 0x81, 0xD0, 0x02, 0x00, 0x00};
// CamDesc layout (verified by disassembly of the derive function):
//   +0x00 camera-to-world 4x4 (row-vector; row 3 = eye position)   +0x40 world-to-view 4x4 (inverse)
//   +0x80 near  +0x84 far   +0x2D0 horizontal FOV (deg)  +0x2D4 vertical FOV (deg)
// RenderView: +0x3EC view matrix, +0x46C projection (jittered after derive).
static const int kCdWorld = 0x00, kCdView = 0x40, kCdNear = 0x80, kCdFovX = 0x2D0, kCdFovY = 0x2D4;
static const size_t kCdCopy = 0x1000;

using PFN_Derive = void*(__fastcall*)(void* rv, const void* cd);
using PFN_Proj = void*(__fastcall*)(const void* cd, float* out, float n, float f);
static PFN_Derive o_Derive = nullptr;
static PFN_Proj o_Proj = nullptr;

static bool SafeRead(const void* src, void* dst, size_t n) {
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ------------------------------------------------------------------ shared state
static std::atomic<bool> g_active{false};       // session visible + swapchains ready: override cameras
static std::atomic<bool> g_enabled{true};       // user toggle
// Stereo and camera changes allowed: the user toggle, and no multiplayer lobby (mp_guard.h).
static bool On() { return g_enabled.load() && !mpguard::Blocked(); }
static std::atomic<bool> g_detailOn{true};
static std::atomic<bool> g_recenter{true};      // recenter on next pose
static std::atomic<int64_t> g_predTime{0}, g_period{11111111};
static std::atomic<uint32_t> g_seq{0};
static std::atomic<uint32_t> g_lastUploadedSeq{0};
static std::atomic<bool> g_uploadMatching{false};
static std::atomic<float> g_bbAspect{16.f / 9.f};
static std::atomic<uint64_t> g_addViews{0}, g_mainViews{0};
static std::atomic<DWORD> g_lastMainTick{0};    // last time the game's main 3D view was built
static std::atomic<bool> g_screenShow{false};   // virtual screen (quad layer) instead of stereo
static std::atomic<int> g_screenModeRt{0};      // runtime copy of ScreenMode (ScreenKey cycles it)
static std::atomic<bool> g_hudShow{false};      // UI panel layer over the stereo scene
// When the eye pose is written into the game's camera object. Measured order within a frame (tests 14/15):
// main-view derive -> UI places waypoint markers from the camera object -> CopyFrameViews -> culling reads it.
// 0: write at derive (culling OK, waypoints follow the head). 1 (default): write at CopyFrameViews, after the
// UI has used the seat pose and before culling. 2: never write (diagnostic; culling pops).
static std::atomic<int> g_uiCamMode{1};
static std::atomic<float> g_gameFovX{0.f};     // the main camera's own horizontal FOV (deg)
// Which camera-object fields (bit 1 world +0x00, 2 view +0x40, 4 culling FOV) are written right at derive;
// the rest wait for CopyFrameViews (after the UI has placed its world markers). Mode 2 writes nothing.
static const int kUiCamModes = 6;
static const int kUiCamImm[kUiCamModes] = {7, 0, 0, 4, 6, 5};
static const char* kUiCamName[kUiCamModes] = {"all written at derive (markers use the seat view via the UI hook)", "all written after UI, before culling",
    "no camera write", "FOV at derive, pose after UI", "FOV+view at derive, world after UI", "FOV+world at derive, view after UI"};
static const int kUiCamCycle[kUiCamModes] = {1, 0, 3, 4, 5, 2};  // Home key order, starting from the default
// Audible cue in the headset for diagnostic keys: n short beeps, or one long low tone for n = 0 (the default).
static char* MainCamObject();  // the main camera object (defined with the in-place state)
static void TraceCameraCopies();
static void BeepCount(int n) {
    CloseHandle(CreateThread(nullptr, 0, [](void* p) -> DWORD {
        int k = (int)(intptr_t)p;
        if (k == 0) Beep(330, 600);
        else for (int i = 0; i < k; ++i) { Beep(880, 120); Sleep(120); }
        return 0; }, (void*)(intptr_t)n, 0, nullptr));
}

struct EyeRecord { uint32_t seq; int eye; XrPosef pose; XrFovf fov; XrFovf eyeFov; float viewT[3]; };  // fov = rendered, eyeFov = headset native
static const int kRing = 32;
static EyeRecord g_ring[kRing];
static SRWLOCK g_ringLock = SRWLOCK_INIT;
// PIP stereo (experiment): the main view renders one eye every frame and the game's PIP view renders the
// other eye in the same frame. g_ringR holds the PIP eye's records (same seq as the main record); the
// main derive leaves the other eye's camera in g_pipPend for the PIP derive that follows on the same thread.
static EyeRecord g_ringR[kRing];
struct PipPend { bool valid = false; uint32_t seq = 0; int eye = 1; float NW[16], NV[16]; XrFovf fv{}, eyeFov{}; XrPosef pose{}; float fx = 0, fy = 0; };
static PipPend g_pipPend;
static thread_local bool t_pipView = false;
static std::atomic<uint64_t> g_pipDerives{0}, g_pipCopies{0};
static bool PipStereo() { return research::PipOn(); }
// F7 (PipFlagKey, test): adds the main view's own feature bits to the PIP view one at a time, to find the one
// behind the brightness difference between the eyes. Main 0x7F7C013 vs PIP 0x4C50043: main-only bits below.
static const uint64_t kPipExtraBits[] = {0, 1ull << 14, 1ull << 15, 1ull << 17, 1ull << 20, 1ull << 21, 1ull << 24, 1ull << 25,
                                         (1ull << 14) | (1ull << 15) | (1ull << 17) | (1ull << 20) | (1ull << 21) | (1ull << 24) | (1ull << 25)};
static const int kPipExtraN = sizeof(kPipExtraBits) / sizeof(kPipExtraBits[0]);
static std::atomic<int> g_pipExtra{0};
static int g_pipFlagKey = 0;

struct MainCam { const void* desc = nullptr; float fov = 0, nearZ = 0, pos[3] = {}; };
static MainCam g_main;
static SRWLOCK g_mainLock = SRWLOCK_INIT;

// calibration (game-space, LH): reference head position and yaw
static float g_refPos[3] = {}, g_refYaw = 0.f;
static XrPosef g_refXr{{0, 0, 0, 1}, {0, 0, 0}};  // same reference, raw OpenXR LOCAL pose (virtual screen placement)
static bool g_haveRef = false;
static SRWLOCK g_refLock = SRWLOCK_INIT;

static thread_local const XrFovf* t_eyeFov = nullptr;
// Seat offset (metres, camera-local: x right, y up, z forward), adjustable with the numpad, saved to rcvr.ini.
static std::atomic<float> g_seat[3] = {0.f, 0.f, 0.f};
static std::wstring g_iniPath;
static bool g_bench = false;

// ------------------------------------------------------------------ math (row-vector, row-major)
static void QuatToMat(const XrQuaternionf& q, float R[3][3]) {  // column-vector rotation, OpenXR RH
    float x = q.x, y = q.y, z = q.z, w = q.w;
    R[0][0] = 1 - 2 * (y * y + z * z); R[0][1] = 2 * (x * y - z * w);     R[0][2] = 2 * (x * z + y * w);
    R[1][0] = 2 * (x * y + z * w);     R[1][1] = 1 - 2 * (x * x + z * z); R[1][2] = 2 * (y * z - x * w);
    R[2][0] = 2 * (x * z - y * w);     R[2][1] = 2 * (y * z + x * w);     R[2][2] = 1 - 2 * (x * x + y * y);
}
// OpenXR (RH, -Z forward) -> game (LH, +Z forward): mirror Z.
static void ToGame(const XrPosef& p, float R[3][3], float t[3]) {
    float r[3][3]; QuatToMat(p.orientation, r);
    const float s[3] = {1, 1, -1};
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) R[i][j] = s[i] * s[j] * r[i][j];
    t[0] = p.position.x; t[1] = p.position.y; t[2] = -p.position.z;
}
static void RotY(float a, float R[3][3]) {  // column-vector, maps +Z to (sin a, 0, cos a)
    float c = cosf(a), s = sinf(a);
    float m[3][3] = {{c, 0, s}, {0, 1, 0}, {-s, 0, c}};
    memcpy(R, m, sizeof(m));
}
static void Mul3(const float A[3][3], const float B[3][3], float C[3][3]) {
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) C[i][j] = A[i][0] * B[0][j] + A[i][1] * B[1][j] + A[i][2] * B[2][j];
}
static void Mul3v(const float A[3][3], const float v[3], float o[3]) {
    for (int i = 0; i < 3; ++i) o[i] = A[i][0] * v[0] + A[i][1] * v[1] + A[i][2] * v[2];
}

static void SetReference(const XrPosef& head) {
    float R[3][3], t[3]; ToGame(head, R, t);
    AcquireSRWLockExclusive(&g_refLock);
    memcpy(g_refPos, t, sizeof(t));
    g_refYaw = atan2f(R[0][2], R[2][2]);  // forward = column 2
    g_refXr = head;
    g_haveRef = true;
    ReleaseSRWLockExclusive(&g_refLock);
    LOGI("Recentered: head at (%.3f %.3f %.3f) m, yaw %.1f deg", t[0], t[1], t[2], g_refYaw * 57.2958f);
}

// Eye pose relative to the calibrated seat reference, game space: rotation (column-vector) + offset.
static void EyeRelative(const XrPosef& eye, const XrPosef& other, float Rrel[3][3], float prel[3]) {
    float R[3][3], t[3], to[3], Ro[3][3];
    ToGame(eye, R, t); ToGame(other, Ro, to);
    if (g_cfg.ipdScale != 1.f) {
        for (int i = 0; i < 3; ++i) { float mid = 0.5f * (t[i] + to[i]); t[i] = mid + (t[i] - mid) * g_cfg.ipdScale; }
    }
    float refPos[3], refYaw;
    AcquireSRWLockShared(&g_refLock); memcpy(refPos, g_refPos, sizeof(refPos)); refYaw = g_refYaw; ReleaseSRWLockShared(&g_refLock);
    float Yi[3][3]; RotY(-refYaw, Yi);
    Mul3(Yi, R, Rrel);
    float d[3];
    if (g_cfg.positional) { for (int i = 0; i < 3; ++i) d[i] = t[i] - refPos[i]; }
    else {  // rotation only: keep the eye's offset from the head centre (IPD), drop translation
        for (int i = 0; i < 3; ++i) d[i] = 0.5f * (t[i] - to[i]);
        float Yr[3][3]; RotY(refYaw, Yr); float dd[3]; Mul3v(Yr, d, dd); memcpy(d, dd, sizeof(d));
    }
    Mul3v(Yi, d, prel);
    for (int i = 0; i < 3; ++i) prel[i] = prel[i] * g_cfg.worldScale + g_seat[i].load();
}

// ------------------------------------------------------------------ OpenXR session state (present thread)
struct EyeChain {
    XrSwapchain handle = XR_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    std::vector<ID3D12Resource*> images;
    bool hasImage = false;
    uint32_t seq = 0;  // eye record copied last
    XrPosef pose{}; XrFovf fov{}; XrFovf eyeFov{};
};
static struct XrState {
    HMODULE dll = nullptr;
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    bool hasRefresh = false;
    DWORD nextTry = 0;
    std::vector<int64_t> formats;
    EyeChain eyes[2];
    EyeChain screen;             // flat game image for the virtual screen (menus, map, loading)
    EyeChain hud;                // UI alone (with alpha), floating over the stereo scene
    uint32_t resumeSeq = 0;      // stereo is shown again only with both eyes rendered after this seq
    // copy resources
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc[3] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceVal = 0, slotFence[3] = {};
    int slot = 0;
    uint32_t lastSubmittedSeq = 0;
    uint64_t frames = 0, copies = 0;
} X;
static std::wstring g_rcvrDir;

static void DestroySwapchains() {
    for (EyeChain* e : {&X.eyes[0], &X.eyes[1], &X.screen, &X.hud}) {
        if (e->handle) xrDestroySwapchain_(e->handle);
        *e = EyeChain{};
    }
}

static void DestroySession() {
    g_active = false;
    DestroySwapchains();
    if (X.local) xrDestroySpace_(X.local);
    if (X.view) xrDestroySpace_(X.view);
    if (X.session) xrDestroySession_(X.session);
    X.local = X.view = XR_NULL_HANDLE; X.session = XR_NULL_HANDLE;
    X.running = false; X.state = XR_SESSION_STATE_UNKNOWN;
}

static void DestroyInstance() {
    DestroySession();
    if (X.instance) xrDestroyInstance_(X.instance);
    X.instance = XR_NULL_HANDLE; X.system = XR_NULL_SYSTEM_ID;
}

static bool TryCreateInstance() {
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties_(nullptr, 0, &n, nullptr))) return false;
    std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties_(nullptr, n, &n, exts.data());
    bool d3d12 = false;
    for (auto& e : exts) {
        if (!strcmp(e.extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME)) d3d12 = true;
        if (!strcmp(e.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) X.hasRefresh = true;
    }
    if (!d3d12) { LIMITED(3, "OpenXR runtime lacks XR_KHR_D3D12_enable"); return false; }
    std::vector<const char*> en = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
    if (X.hasRefresh) en.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "RoadCraft VR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "RoadCraftVR");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = (uint32_t)en.size();
    ci.enabledExtensionNames = en.data();
    XrResult r = xrCreateInstance_(&ci, &X.instance);
    if (XR_FAILED(r)) { LIMITED(5, "xrCreateInstance: %s (is the Quest Link runtime active?)", XrResultStr(r)); return false; }
    if (!LoadXrFuncs(X.instance)) { LOGE("OpenXR runtime is missing required functions"); xrDestroyInstance_ ? (void)xrDestroyInstance_(X.instance) : (void)0; X.instance = XR_NULL_HANDLE; return false; }
    if (X.hasRefresh) xrGetInstanceProcAddr_(X.instance, "xrGetDisplayRefreshRateFB", (PFN_xrVoidFunction*)&xrGetDisplayRefreshRateFB_);
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties_(X.instance, &ip);
    LOGI("[OK] OpenXR instance in-game. Runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
         XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    return true;
}

static bool TryCreateSession(ID3D12CommandQueue* queue) {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult r = xrGetSystem_(X.instance, &gi, &X.system);
    if (XR_FAILED(r)) { LIMITED(5, "xrGetSystem: %s (headset not connected yet - retrying)", XrResultStr(r)); return false; }

    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    if (XR_FAILED(xrGetD3D12GraphicsRequirementsKHR_(X.instance, X.system, &req))) { LOGE("xrGetD3D12GraphicsRequirementsKHR failed"); return false; }
    ID3D12Device* dev = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) { LOGE("Present queue has no device"); return false; }
    LUID l = dev->GetAdapterLuid();
    if (memcmp(&l, &req.adapterLuid, sizeof(LUID)) != 0)
        LOGW("Game GPU LUID %08X:%08X differs from the runtime's %08X:%08X - session may fail",
             l.HighPart, l.LowPart, req.adapterLuid.HighPart, req.adapterLuid.LowPart);

    XrGraphicsBindingD3D12KHR b{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    b.device = dev; b.queue = queue;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &b; sci.systemId = X.system;
    r = xrCreateSession_(X.instance, &sci, &X.session);
    if (XR_FAILED(r)) { dev->Release(); LOGE("xrCreateSession: %s", XrResultStr(r)); return false; }
    X.device = dev; X.queue = queue;  // device ref kept for the session's lifetime

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1.f;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    xrCreateReferenceSpace_(X.session, &rs, &X.local);
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    xrCreateReferenceSpace_(X.session, &rs, &X.view);

    uint32_t n = 0;
    xrEnumerateSwapchainFormats_(X.session, 0, &n, nullptr);
    X.formats.resize(n);
    xrEnumerateSwapchainFormats_(X.session, n, &n, X.formats.data());

    if (!X.list) {
        for (auto& a : X.alloc) dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, X.alloc[0], nullptr, IID_PPV_ARGS(&X.list));
        if (X.list) X.list->Close();
        dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&X.fence));
        X.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    LOGI("[OK] OpenXR session created on the game's D3D12 device/queue (%u swapchain formats)", n);
    return X.list && X.fence;
}

static DXGI_FORMAT PickFormat(DXGI_FORMAT bb) {
    DXGI_FORMAT want[2] = {bb, bb};
    switch (bb) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_TYPELESS: want[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; want[1] = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_TYPELESS: want[0] = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; want[1] = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    default: break;
    }
    for (DXGI_FORMAT w : want) for (int64_t f : X.formats) if (f == (int64_t)w) return w;
    return DXGI_FORMAT_UNKNOWN;
}

static bool EnsureSwapchains(const D3D12_RESOURCE_DESC& bb) {
    if (X.eyes[0].handle && X.hud.handle && X.eyes[0].w == bb.Width && X.eyes[0].h == bb.Height) return true;
    DestroySwapchains();
    DXGI_FORMAT fmt = PickFormat(bb.Format);
    if (fmt == DXGI_FORMAT_UNKNOWN) { LIMITED(3, "No OpenXR swapchain format compatible with backbuffer format %d", (int)bb.Format); return false; }
    EyeChain* chains[4] = {&X.eyes[0], &X.eyes[1], &X.screen, &X.hud};
    for (EyeChain* ch : chains) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = fmt; ci.sampleCount = 1;
        ci.width = (uint32_t)bb.Width; ci.height = bb.Height;
        ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        XrResult r = xrCreateSwapchain_(X.session, &ci, &ch->handle);
        if (XR_FAILED(r)) { LOGE("xrCreateSwapchain: %s", XrResultStr(r)); DestroySwapchains(); return false; }
        uint32_t ic = 0;
        xrEnumerateSwapchainImages_(ch->handle, 0, &ic, nullptr);
        std::vector<XrSwapchainImageD3D12KHR> imgs(ic, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        xrEnumerateSwapchainImages_(ch->handle, ic, &ic, (XrSwapchainImageBaseHeader*)imgs.data());
        for (auto& i : imgs) ch->images.push_back(i.texture);
        ch->w = (uint32_t)bb.Width; ch->h = bb.Height;
    }
    LOGI("[OK] Eye + screen + UI swapchains %llux%u, DXGI format %d (backbuffer %d)", (unsigned long long)bb.Width, bb.Height, (int)fmt, (int)bb.Format);
    return true;
}

static void PollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent_(X.instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* sc = (XrEventDataSessionStateChanged*)&ev;
            LOGI("XR session state: %s -> %s", XrSessionStateStr(X.state), XrSessionStateStr(sc->state));
            X.state = sc->state;
            if (X.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult r = xrBeginSession_(X.session, &bi);
                X.running = XR_SUCCEEDED(r);
                LOGI("xrBeginSession: %s", XrResultStr(r));
                g_recenter = true;
            } else if (X.state == XR_SESSION_STATE_STOPPING) {
                g_active = false;
                xrEndSession_(X.session);
                X.running = false;
            } else if (X.state == XR_SESSION_STATE_EXITING || X.state == XR_SESSION_STATE_LOSS_PENDING) {
                LOGW("XR session ending (%s) - game returns to flat; will reconnect", XrSessionStateStr(X.state));
                DestroySession();
                X.nextTry = GetTickCount() + 3000;
                return;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            LOGW("XR instance loss pending - game returns to flat; will reconnect");
            DestroyInstance();
            X.nextTry = GetTickCount() + 5000;
            return;
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            g_recenter = true;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

static bool FindRecordR(uint32_t seq, EyeRecord& out) {  // PIP stereo: the PIP eye of frame `seq`
    bool ok = false;
    AcquireSRWLockShared(&g_ringLock);
    const EyeRecord& r = g_ringR[seq % kRing];
    if (r.seq == seq && seq != 0) { out = r; ok = true; }
    ReleaseSRWLockShared(&g_ringLock);
    return ok;
}
static bool FindRecord(uint32_t seq, EyeRecord& out) {
    bool ok = false;
    AcquireSRWLockShared(&g_ringLock);
    const EyeRecord& r = g_ring[seq % kRing];
    if (r.seq == seq && seq != 0) { out = r; ok = true; }
    ReleaseSRWLockShared(&g_ringLock);
    return ok;
}

// Fills the next image of an OpenXR swapchain: the current backbuffer, the HUD-less scene, or the extracted UI.
enum CopyKind { kCopyBackbuffer, kCopyScene, kCopyUi, kCopyExternal };
static bool CopyToChain(IDXGISwapChain3* sc3, EyeChain& ec, CopyKind kind = kCopyBackbuffer, ID3D12Resource* ext = nullptr) {
    bool done = false;
    UINT bi = sc3->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc3->GetBuffer(bi, IID_PPV_ARGS(&bb)))) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage_(ec.handle, &ai, &idx))) { bb->Release(); return false; }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000;  // 100 ms
    XrResult wr = xrWaitSwapchainImage_(ec.handle, &wi);
    if (XR_SUCCEEDED(wr) && wr != XR_TIMEOUT_EXPIRED) {
        int s = X.slot; X.slot = (X.slot + 1) % 3;
        if (X.fence->GetCompletedValue() < X.slotFence[s]) {
            X.fence->SetEventOnCompletion(X.slotFence[s], X.fenceEvent);
            WaitForSingleObject(X.fenceEvent, 500);
        }
        X.alloc[s]->Reset();
        X.list->Reset(X.alloc[s], nullptr);
        ID3D12Resource* img = ec.images[idx];
        bool recorded = true;
        if (kind == kCopyUi) {
            recorded = uisep::RecordUi(X.list, bb, img);
        } else {
            ID3D12Resource* src = bb;
            D3D12_RESOURCE_STATES ss = D3D12_RESOURCE_STATE_PRESENT;
            if (kind == kCopyScene) { if (ID3D12Resource* sc = uisep::Scene(nullptr)) { src = sc; ss = D3D12_RESOURCE_STATE_COPY_SOURCE; } }
            if (kind == kCopyExternal) { src = ext; ss = D3D12_RESOURCE_STATE_RENDER_TARGET; }  // PIP render target (left as a render target)
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition.pResource = src; b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[0].Transition.StateBefore = ss; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b[1].Transition.pResource = img; b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            bool srcBarrier = ss != D3D12_RESOURCE_STATE_COPY_SOURCE;
            X.list->ResourceBarrier(srcBarrier ? 2 : 1, srcBarrier ? b : b + 1);
            X.list->CopyResource(img, src);
            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            X.list->ResourceBarrier(srcBarrier ? 2 : 1, srcBarrier ? b : b + 1);
        }
        X.list->Close();
        ID3D12CommandList* ls[] = {X.list};
        X.queue->ExecuteCommandLists(1, ls);
        X.queue->Signal(X.fence, ++X.fenceVal);
        X.slotFence[s] = X.fenceVal;
        if (recorded) { ec.hasImage = true; done = true; }
        ++X.copies;
    } else {
        LIMITED(10, "xrWaitSwapchainImage: %s", XrResultStr(wr));
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage_(ec.handle, &ri);
    bb->Release();
    return done;
}
// Bench only: emulate the game's Streamline HUD-less tag with the testhost backbuffer.
static void BenchTag(IDXGISwapChain3* sc3) {
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return;
    int s = X.slot; X.slot = (X.slot + 1) % 3;
    if (X.fence->GetCompletedValue() < X.slotFence[s]) { X.fence->SetEventOnCompletion(X.slotFence[s], X.fenceEvent); WaitForSingleObject(X.fenceEvent, 500); }
    X.alloc[s]->Reset(); X.list->Reset(X.alloc[s], nullptr);
    uisep::OnTag(2, bb, D3D12_RESOURCE_STATE_PRESENT, X.list);
    X.list->Close();
    ID3D12CommandList* ls[] = {X.list};
    X.queue->ExecuteCommandLists(1, ls);
    X.queue->Signal(X.fence, ++X.fenceVal); X.slotFence[s] = X.fenceVal;
    bb->Release();
}

static void CopyToEye(IDXGISwapChain3* sc3, int eye, const EyeRecord& rec, bool scene) {
    EyeChain& ec = X.eyes[eye];
    if (CopyToChain(sc3, ec, scene ? kCopyScene : kCopyBackbuffer)) { ec.seq = rec.seq; ec.pose = rec.pose; ec.fov = rec.fov; ec.eyeFov = rec.eyeFov; }
}

static bool g_toggleWasDown = false, g_recenterWasDown = false;

// ---- Decoupled frame loop. The OpenXR frame loop (xrWaitFrame/BeginFrame/EndFrame) runs on its own
// thread at headset rate and submits the newest image of each eye. The game's Present only copies a
// finished eye into its swapchain and never waits for the headset, so the game renders at its own rate.
// g_xrLock: exclusive = frame submit / swapchain (re)creation / session teardown; shared = eye copy.
static SRWLOCK g_xrLock = SRWLOCK_INIT;
static std::atomic<bool> g_xrThreadRunning{false};
static std::atomic<bool> g_xrVisible{false}, g_xrShouldRender{false};
static std::atomic<bool> g_swapchainsReady{false};
static std::atomic<HWND> g_gameHwnd{nullptr};
static std::atomic<bool> g_connecting{false};
static std::atomic<ID3D12CommandQueue*> g_connectQueue{nullptr};

// Virtual screen: a flat quad at the recentred head height, ScreenDistance in front along the reference yaw.
static std::atomic<int> g_screenShape{0};  // virtual screen: 0 = the image's own shape, 1 = 16:9
static bool BuildScreenQuad(XrCompositionLayerQuad& q, const EyeChain& sc, float dist, float width, bool shaped = false) {
    if (!sc.handle || !sc.hasImage || !sc.w || !sc.h) return false;
    XrPosef ref;
    AcquireSRWLockShared(&g_refLock); ref = g_refXr; ReleaseSRWLockShared(&g_refLock);
    float R[3][3]; QuatToMat(ref.orientation, R);
    float fx = -R[0][2], fz = -R[2][2];  // head forward (-Z) flattened onto the floor plane
    float len = sqrtf(fx * fx + fz * fz);
    if (len < 1e-3f) { fx = 0.f; fz = -1.f; } else { fx /= len; fz /= len; }
    float th = atan2f(-fx, -fz);         // quad +Z faces back toward the viewer
    q.layerFlags = 0;
    q.space = X.local;
    q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q.subImage.swapchain = sc.handle;
    q.subImage.imageRect.offset = {0, 0};
    q.subImage.imageRect.extent = {(int32_t)sc.w, (int32_t)sc.h};
    q.subImage.imageArrayIndex = 0;
    q.pose.orientation = {0.f, sinf(0.5f * th), 0.f, cosf(0.5f * th)};
    q.pose.position = {ref.position.x + fx * dist, ref.position.y, ref.position.z + fz * dist};
    q.size = {width, width * (float)sc.h / (float)sc.w};
    if (shaped && g_screenShape.load() == 1) q.size.height = width * 9.f / 16.f;
    return true;
}

static void SubmitFrame(const XrFrameState& fs) {
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD}, hud{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[2] = {(XrCompositionLayerBaseHeader*)&layer, nullptr};
    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
    fei.displayTime = fs.predictedDisplayTime;
    fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    // Stereo resumes only once both eyes were rendered after the last switch back from the screen.
    bool stereoOk = X.eyes[0].hasImage && X.eyes[1].hasImage && X.eyes[0].seq > X.resumeSeq && X.eyes[1].seq > X.resumeSeq;
    bool screen = g_screenShow.load() || !stereoOk;
    static int lastKind = -1;
    if (fs.shouldRender && g_swapchainsReady && screen) {
        if (BuildScreenQuad(quad, X.screen, g_cfg.screenDist, g_cfg.screenWidth, true)) {
            layers[0] = (XrCompositionLayerBaseHeader*)&quad;
            fei.layerCount = 1;
            fei.layers = layers;
            if (lastKind != 1) { lastKind = 1; LOGI("XR frame %llu: showing the virtual screen (%.1f x %.1f m at %.1f m)", (unsigned long long)X.frames, quad.size.width, quad.size.height, g_cfg.screenDist); }
        }
    } else if (fs.shouldRender && g_swapchainsReady && stereoOk) {
        if (lastKind != 2) { lastKind = 2; LOGI("XR frame %llu: showing stereo", (unsigned long long)X.frames); }
        for (int e = 0; e < 2; ++e) {
            const EyeChain& ec = X.eyes[e];
            pv[e].pose = ec.pose;
            pv[e].subImage.swapchain = ec.handle;
            // Submit the headset's native eye frustum; when the render used a wider (symmetric) frustum,
            // crop the image to exactly that native frustum.
            const XrFovf& R = ec.fov; const XrFovf& N = ec.eyeFov;
            float rl = tanf(R.angleLeft), rr = tanf(R.angleRight), ru = tanf(R.angleUp), rd = tanf(R.angleDown);
            float x0 = (tanf(N.angleLeft) - rl) / (rr - rl), x1 = (tanf(N.angleRight) - rl) / (rr - rl);
            float y0 = (ru - tanf(N.angleUp)) / (ru - rd), y1 = (ru - tanf(N.angleDown)) / (ru - rd);
            x0 = fmaxf(0.f, x0); y0 = fmaxf(0.f, y0); x1 = fminf(1.f, x1); y1 = fminf(1.f, y1);
            int32_t ix = (int32_t)lroundf(x0 * ec.w), iy = (int32_t)lroundf(y0 * ec.h);
            int32_t iw = (int32_t)lroundf(x1 * ec.w) - ix, ih = (int32_t)lroundf(y1 * ec.h) - iy;
            pv[e].subImage.imageRect.offset = {ix, iy};
            pv[e].subImage.imageRect.extent = {iw, ih};
            pv[e].fov.angleLeft = atanf(rl + (rr - rl) * (float)ix / ec.w);
            pv[e].fov.angleRight = atanf(rl + (rr - rl) * (float)(ix + iw) / ec.w);
            pv[e].fov.angleUp = atanf(ru - (ru - rd) * (float)iy / ec.h);
            pv[e].fov.angleDown = atanf(ru - (ru - rd) * (float)(iy + ih) / ec.h);
            static std::atomic<int> cropLog{0};
            if (cropLog++ < 2) LOGI("Eye %d layer crop %d,%d %dx%d of %ux%u, fov L%.1f R%.1f U%.1f D%.1f", e, ix, iy, iw, ih, ec.w, ec.h,
                                    pv[e].fov.angleLeft * 57.3f, pv[e].fov.angleRight * 57.3f, pv[e].fov.angleUp * 57.3f, pv[e].fov.angleDown * 57.3f);
        }
        layer.space = X.local;
        layer.viewCount = 2;
        layer.views = pv;
        fei.layerCount = 1;
        fei.layers = layers;
        // HudWidth=0: the panel spans exactly the game camera's horizontal FOV, so waypoint markers projected
        // from the seat camera sit over their real world direction.
        float hw = g_cfg.hudWidth;
        if (hw <= 0.f) { float gf = g_gameFovX.load(); hw = gf > 10.f ? 2.f * g_cfg.hudDist * tanf(0.5f * gf * 0.01745329f) : 3.f; hw = fminf(4.f, fmaxf(1.5f, hw)); }
        if (g_hudShow && X.hud.hasImage && BuildScreenQuad(hud, X.hud, g_cfg.hudDist, hw)) {
            hud.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            layers[1] = (XrCompositionLayerBaseHeader*)&hud;
            fei.layerCount = 2;
            static bool once = false;
            if (!once) { once = true; LOGI("XR frame %llu: UI panel layer over the stereo scene (%.1f m wide at %.1f m)", (unsigned long long)X.frames, hud.size.width, g_cfg.hudDist); }
        }
        if (X.frames % 900 == 1) {
            LIMITED(40, "  views added %llu, main views %llu, eye renders %u", (unsigned long long)g_addViews.load(),
                    (unsigned long long)g_mainViews.load(), g_seq.load());
            LIMITED(40, "XR frame %llu: submitted stereo layer (eye copies %llu, last seq %u)", (unsigned long long)X.frames,
                    (unsigned long long)X.copies, X.lastSubmittedSeq);
        }
    }
    XrResult r = xrEndFrame_(X.session, &fei);
    if (XR_FAILED(r)) LIMITED(10, "xrEndFrame: %s", XrResultStr(r));
}

static DWORD WINAPI XrFrameThread(void*) {
    LOGI("XR frame thread started (headset-paced; the game no longer waits for the headset)");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        AcquireSRWLockExclusive(&g_xrLock);
        HWND gw = g_gameHwnd.load();
        if (gw && !IsWindow(gw) && X.instance) {  // game is quitting: close OpenXR cleanly before process exit
            LOGI("Game window closed - shutting down the OpenXR session");
            DestroyInstance();
            X.nextTry = 0xFFFFFFFF;  // never reconnect
        }
        if (X.session) PollEvents();
        bool alive = X.session != XR_NULL_HANDLE, running = alive && X.running;
        g_xrVisible = running && (X.state == XR_SESSION_STATE_VISIBLE || X.state == XR_SESSION_STATE_FOCUSED);
        XrSession session = X.session;
        ReleaseSRWLockExclusive(&g_xrLock);
        if (!alive) break;
        if (!running) { g_xrShouldRender = false; Sleep(10); continue; }

        XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        XrResult r = xrWaitFrame_(session, &fwi, &fs);  // blocks to headset rate (this thread only)
        if (XR_FAILED(r)) { LIMITED(10, "xrWaitFrame: %s", XrResultStr(r)); Sleep(5); continue; }
        g_predTime = fs.predictedDisplayTime;
        if (fs.predictedDisplayPeriod > 0) g_period = fs.predictedDisplayPeriod;
        g_xrShouldRender = fs.shouldRender != XR_FALSE;

        AcquireSRWLockExclusive(&g_xrLock);
        if (X.session == session && X.running) {
            XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
            r = xrBeginFrame_(X.session, &fbi);
            if (XR_SUCCEEDED(r)) { ++X.frames; SubmitFrame(fs); }
            else LIMITED(10, "xrBeginFrame: %s", XrResultStr(r));
        }
        ReleaseSRWLockExclusive(&g_xrLock);
    }
    g_xrVisible = false; g_xrShouldRender = false; g_active = false;
    g_xrThreadRunning = false;
    LOGI("XR frame thread stopped (session ended)");
    return 0;
}

// ---- seat adjustment (numpad 8/2 forward/back, 4/6 left/right, 9/3 up/down, 5 reset; 1 cm steps)
static void SaveSeat() {
    static bool backedUp = false;
    if (!backedUp) {  // automatic backup before the first change to the config file this session
        std::wstring bak = g_iniPath + L".seat-backup";
        CopyFileW(g_iniPath.c_str(), bak.c_str(), FALSE);
        backedUp = true;
    }
    const wchar_t* keys[3] = {L"SeatOffsetX", L"SeatOffsetY", L"SeatOffsetZ"};
    for (int i = 0; i < 3; ++i) {
        wchar_t b[32]; swprintf_s(b, L"%.3f", g_seat[i].load());
        WritePrivateProfileStringW(L"VR", keys[i], b, g_iniPath.c_str());
    }
    LOGI("Seat offset saved: right %.3f m, up %.3f m, forward %.3f m", g_seat[0].load(), g_seat[1].load(), g_seat[2].load());
}
static void SeatKeys(bool focused) {
    static DWORD nextRepeat = 0, saveAt = 0;
    static const struct { int vk, axis; float step; } map[] = {
        {VK_NUMPAD6, 0, 0.01f}, {VK_NUMPAD4, 0, -0.01f}, {VK_NUMPAD9, 1, 0.01f},
        {VK_NUMPAD3, 1, -0.01f}, {VK_NUMPAD8, 2, 0.01f}, {VK_NUMPAD2, 2, -0.01f}};
    DWORD now = GetTickCount();
    bool any = false;
    if (focused) {
        for (auto& m : map)
            if (GetAsyncKeyState(m.vk) & 0x8000) {
                any = true;
                if ((int)(now - nextRepeat) >= 0) {
                    float v = g_seat[m.axis].load() + m.step;
                    g_seat[m.axis] = fmaxf(-1.f, fminf(1.f, v));
                    saveAt = now + 1500;
                }
            }
        if (GetAsyncKeyState(VK_NUMPAD5) & 0x8000) {
            if (g_seat[0] != 0.f || g_seat[1] != 0.f || g_seat[2] != 0.f) { for (auto& a : g_seat) a = 0.f; saveAt = now + 300; LOGI("Seat offset reset"); }
        }
    }
    if (any && (int)(now - nextRepeat) >= 0) nextRepeat = now + 80;
    if (saveAt && (int)(now - saveAt) >= 0) {  // file I/O off the render thread (it cost 8-19 ms per save)
        saveAt = 0;
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD { SaveSeat(); return 0; }, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
}

// ---- frame timing: separates game-side hitches from the mod's own per-frame cost
static struct Timing {
    LARGE_INTEGER freq{}, last{}, windowStart{};
    uint32_t frames = 0, hitches = 0;
    double maxInterval = 0, maxCost = 0, sumCost = 0, maxCopy = 0;
} g_tm;
static double Ms(LONGLONG d) { return 1000.0 * (double)d / (double)g_tm.freq.QuadPart; }

// ---- virtual-screen decision. Auto mode: the game shows the mouse cursor over its window in menus, the
// map and pause screens and hides it while driving; loading screens build no main 3D view at all.
static const char* kModeName[3] = {"auto", "screen", "stereo"};
static bool DecideScreen(HWND hwnd, bool focused, const char** reason) {
    int mode = g_screenModeRt.load();
    if (mode == 1) { *reason = "forced (ScreenMode/ScreenKey)"; return true; }
    if (mpguard::Blocked()) { *reason = "multiplayer lobby active (multiplayer guard)"; return true; }
    if (!On()) { *reason = "stereo switched off (toggle key)"; return true; }
    if (mode == 2) { *reason = "forced stereo (ScreenMode/ScreenKey)"; return false; }
    DWORD now = GetTickCount();
    if (g_bench) { bool s = (now / 2000) & 1; *reason = s ? "bench: alternating" : "bench: alternating"; return s; }
    static bool cursor = false;
    if (focused) {
        cursor = false;
        CURSORINFO ci{sizeof(ci)};
        bool gotCi = GetCursorInfo(&ci) != 0;
        if (gotCi && (ci.flags & CURSOR_SHOWING) && ci.hCursor && hwnd) {
            RECT rc; POINT p = ci.ptScreenPos;
            if (GetClientRect(hwnd, &rc) && dispmodes::RealScreenToClient(hwnd, &p) && PtInRect(&rc, p)) cursor = true;
        }
    }  // unfocused: keep the last focused state (the cursor is then over another window)
    bool loading = now - g_lastMainTick.load() > 500;
    bool raw = cursor || loading;
    static bool state = false; static DWORD since = 0; static bool pending = false;
    if (raw != state) {
        if (!pending) { pending = true; since = now; }
        if (now - since >= (raw ? 150u : 300u)) { state = raw; pending = false; }  // debounce
    } else pending = false;
    *reason = state ? (cursor ? "mouse cursor visible (menu/map)" : "no 3D view for 500 ms (loading)") : "game view (cursor hidden)";
    return state;
}

// The part of the backbuffer that is visible on the monitor (the window may be larger than the screen),
// and its width/height there in screen pixels.
static bool MonitorRect(HWND hwnd, UINT64 bw, UINT bh, D3D12_RECT& out, float& aspect) {
    out = {0, 0, (LONG)bw, (LONG)bh}; aspect = bh ? float(bw) / float(bh) : 1.f;
    RECT cr{};
    if (!hwnd || !GetClientRect(hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0) return true;
    POINT o{0, 0}; dispmodes::RealClientToScreen(hwnd, &o);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return true;
    RECT cs{o.x, o.y, o.x + cr.right, o.y + cr.bottom}, vis{};
    if (!IntersectRect(&vis, &cs, &mi.rcMonitor)) return true;
    float sx = float(bw) / cr.right, sy = float(bh) / cr.bottom;  // backbuffer stretched to the client area
    out.left = (LONG)lroundf((vis.left - cs.left) * sx); out.right = (LONG)lroundf((vis.right - cs.left) * sx);
    out.top = (LONG)lroundf((vis.top - cs.top) * sy); out.bottom = (LONG)lroundf((vis.bottom - cs.top) * sy);
    aspect = float(vis.right - vis.left) / float(vis.bottom - vis.top);
    return out.right > out.left && out.bottom > out.top;
}

// Redraws the backbuffer as an undistorted left-eye view for the PC monitor (after the headset copies).
static void MonitorPass(IDXGISwapChain3* sc3, HWND hwnd, bool keepEye, const XrFovf& fv) {
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return;
    D3D12_RESOURCE_DESC d = bb->GetDesc();
    D3D12_RECT dst; float aspect;
    MonitorRect(hwnd, d.Width, d.Height, dst, aspect);
    mirror::Fov f{tanf(fv.angleLeft), tanf(fv.angleRight), tanf(fv.angleUp), tanf(fv.angleDown)};
    int s = X.slot; X.slot = (X.slot + 1) % 3;
    if (X.fence->GetCompletedValue() < X.slotFence[s]) { X.fence->SetEventOnCompletion(X.slotFence[s], X.fenceEvent); WaitForSingleObject(X.fenceEvent, 500); }
    X.alloc[s]->Reset(); X.list->Reset(X.alloc[s], nullptr);
    mirror::Record(X.list, bb, keepEye, f, dst, aspect);
    X.list->Close();
    ID3D12CommandList* ls[] = {X.list};
    X.queue->ExecuteCommandLists(1, ls);
    X.queue->Signal(X.fence, ++X.fenceVal); X.slotFence[s] = X.fenceVal;
    bb->Release();
}

// Menus while the window is larger than the monitor: the whole image fitted into the visible part.
static void MonitorFullPass(IDXGISwapChain3* sc3, HWND hwnd) {
    dispmodes::Fit f;
    if (!dispmodes::GetFit(hwnd, f)) return;
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) return;
    D3D12_RESOURCE_DESC d = bb->GetDesc();
    float sx = float(d.Width) / f.clientW, sy = float(d.Height) / f.clientH;
    D3D12_RECT dst{(LONG)lroundf((f.left - f.originX) * sx), (LONG)lroundf((f.top - f.originY) * sy), 0, 0};
    dst.right = dst.left + (LONG)lroundf(f.clientW * f.s * sx); dst.bottom = dst.top + (LONG)lroundf(f.clientH * f.s * sy);
    int s = X.slot; X.slot = (X.slot + 1) % 3;
    if (X.fence->GetCompletedValue() < X.slotFence[s]) { X.fence->SetEventOnCompletion(X.slotFence[s], X.fenceEvent); WaitForSingleObject(X.fenceEvent, 500); }
    X.alloc[s]->Reset(); X.list->Reset(X.alloc[s], nullptr);
    mirror::RecordFull(X.list, bb, dst);
    X.list->Close();
    ID3D12CommandList* ls[] = {X.list};
    X.queue->ExecuteCommandLists(1, ls);
    X.queue->Signal(X.fence, ++X.fenceVal); X.slotFence[s] = X.fenceVal;
    bb->Release();
}

void OnPresent(IDXGISwapChain* sc, ID3D12CommandQueue* queue, HWND hwnd) {
    if (!xrGetInstanceProcAddr_ || !queue) return;
    mpguard::Poll();
    if (hwnd) g_gameHwnd = hwnd;
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    if (!g_tm.freq.QuadPart) { QueryPerformanceFrequency(&g_tm.freq); g_tm.last = g_tm.windowStart = t0; }
    double interval = Ms(t0.QuadPart - g_tm.last.QuadPart);
    g_tm.last = t0;
    struct CostScope {  // measures this call's cost on every return path
        LARGE_INTEGER s; ~CostScope() {
            LARGE_INTEGER e; QueryPerformanceCounter(&e);
            double c = Ms(e.QuadPart - s.QuadPart);
            g_tm.sumCost += c; if (c > g_tm.maxCost) g_tm.maxCost = c;
            if (c > 8.0) LIMITED(30, "Slow mod frame: %.1f ms spent in the stereo present path", c);
        }
    } costScope{t0};
    if (g_active || g_screenShow) {
        ++g_tm.frames;
        if (interval > g_tm.maxInterval) g_tm.maxInterval = interval;
        if (interval > 25.0) ++g_tm.hitches;
        double win = Ms(t0.QuadPart - g_tm.windowStart.QuadPart);
        if (win >= 30000.0) {
            LOGI("Timing (30 s): %u frames, avg %.1f FPS, worst frame %.1f ms, hitches >25 ms: %u; mod cost avg %.2f ms, max %.2f ms (eye copy max %.2f ms)",
                 g_tm.frames, g_tm.frames * 1000.0 / win, g_tm.maxInterval, g_tm.hitches, g_tm.sumCost / (g_tm.frames ? g_tm.frames : 1),
                 g_tm.maxCost, g_tm.maxCopy);
            g_tm.frames = g_tm.hitches = 0; g_tm.maxInterval = g_tm.maxCost = g_tm.sumCost = g_tm.maxCopy = 0;
            g_tm.windowStart = t0;
        }
    }
    // hotkeys (only while the game window is focused)
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid == GetCurrentProcessId()) {
        bool t = (GetAsyncKeyState(g_cfg.toggleKey) & 0x8000) != 0;
        if (t && !g_toggleWasDown) {
            if (mpguard::Blocked()) LOGW("Toggle key ignored: multiplayer lobby active (multiplayer guard)");
            else { g_enabled = !g_enabled; LOGI("Stereo %s (toggle key)", g_enabled ? "ON" : "OFF - flat game shown on the virtual screen"); }
        }
        g_toggleWasDown = t;
        static bool screenWasDown = false;
        bool sk = g_cfg.screenKey && (GetAsyncKeyState(g_cfg.screenKey) & 0x8000) != 0;
        if (sk && !screenWasDown) {
            int m = (g_screenModeRt.load() + 1) % 3;
            g_screenModeRt = m;
            LOGI("Screen mode: %s (screen key)", kModeName[m]);
        }
        screenWasDown = sk;
        static bool snapWasDown = false;
        bool sn = g_cfg.snapshotKey && (GetAsyncKeyState(g_cfg.snapshotKey) & 0x8000) != 0;
        if (sn && !snapWasDown && X.queue) {
            IDXGISwapChain3* s3 = nullptr; ID3D12Resource* bb = nullptr;
            if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&s3))) && SUCCEEDED(s3->GetBuffer(s3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) {
                LOGI("Snapshot key: writing images to rcvr\\logs");
                uisep::Snapshot(X.queue, bb, (g_rcvrDir + L"\\logs").c_str());
                void* pc[24]; int n = research::PipCandidates(pc, 24);
                if (n) uisep::SnapshotList(X.queue, (ID3D12Resource* const*)pc, n, D3D12_RESOURCE_STATE_RENDER_TARGET, (g_rcvrDir + L"\\logs").c_str(), L"pip");
            }
            if (bb) bb->Release();
            if (s3) s3->Release();
        }
        snapWasDown = sn;
        static bool ucWasDown = false;
        bool uc = g_cfg.uiCamKey && (GetAsyncKeyState(g_cfg.uiCamKey) & 0x8000) != 0;
        if (uc && !ucWasDown) {
            int cur = g_uiCamMode.load(), idx = 0;
            for (int i = 0; i < kUiCamModes; ++i) if (kUiCamCycle[i] == cur) idx = i;
            idx = (idx + 1) % kUiCamModes;
            int m = kUiCamCycle[idx]; g_uiCamMode = m;
            LOGI("Camera pose mode %d: %s (Home key, press %d of the cycle)", m, kUiCamName[m], idx);
            BeepCount(idx);
        }
        static bool shWasDown = false;
        bool sh = g_cfg.screenShapeKey && (GetAsyncKeyState(g_cfg.screenShapeKey) & 0x8000) != 0;
        if (sh && !shWasDown) {
            int m = g_screenShape.load() ^ 1; g_screenShape = m;
            LOGI("Virtual screen shape: %s (Page Up)", m ? "16:9" : "the game image's own shape");
            BeepCount(m);
        }
        shWasDown = sh;
        static bool ckWasDown = false;
        bool ck = g_cfg.cullKey && (GetAsyncKeyState(g_cfg.cullKey) & 0x8000) != 0;
        if (ck && !ckWasDown) {
            static const float kCull[4] = {150.f, 170.f, 130.f, 0.f};  // default first (long tone); 0 = game's own angle
            int idx = 0;
            for (int i = 0; i < 4; ++i) if (g_cfg.cullFov == kCull[i]) idx = i;
            idx = (idx + 1) % 4;
            g_cfg.cullFov = kCull[idx];
            if (g_cfg.cullFov > 0.f) LOGI("Culling FOV set to %.0f deg (End key)", g_cfg.cullFov);
            else LOGI("Culling FOV widening OFF: the game's own angle (End key)");
            BeepCount(idx);
        }
        ckWasDown = ck;
        static bool pfWasDown = false;
        bool pf = g_pipFlagKey && (GetAsyncKeyState(g_pipFlagKey) & 0x8000) != 0;
        if (pf && !pfWasDown) {
            int i = (g_pipExtra.load() + 1) % kPipExtraN;
            g_pipExtra = i;
            LOGI("PIP flag test %d of %d: extra PIP view bits %llX (PIP flag key)", i, kPipExtraN - 1, (unsigned long long)kPipExtraBits[i]);
            BeepCount(i);
        }
        pfWasDown = pf;
        static bool dkWasDown = false;
        bool dk = g_cfg.detailFix && g_cfg.detailKey && (GetAsyncKeyState(g_cfg.detailKey) & 0x8000) != 0;
        if (dk && !dkWasDown) {
            bool on = !g_detailOn.load(); g_detailOn = on;
            LOGI("Detail fix %s (detail key)", on ? "ON" : "OFF");
            BeepCount(on ? 0 : 1);
        }
        dkWasDown = dk;
        static bool tkWasDown = false;
        bool tk = g_cfg.traceKey && (GetAsyncKeyState(g_cfg.traceKey) & 0x8000) != 0;
        if (tk && !tkWasDown && !dbgtrace::Active()) {
            if (MainCamObject()) { TraceCameraCopies(); BeepCount(1); }
            else LOGW("Camera read trace: no main camera object yet");
        }
        tkWasDown = tk;
        ucWasDown = uc;
        bool rc = (GetAsyncKeyState(g_cfg.recenterKey) & 0x8000) != 0;
        if (rc && !g_recenterWasDown) g_recenter = true;
        g_recenterWasDown = rc;
    }
    SeatKeys(pid == GetCurrentProcessId());

    if (!g_xrThreadRunning) {
        g_active = false;
        g_swapchainsReady = false;
        if (X.nextTry == 0xFFFFFFFF || GetTickCount() < X.nextTry || g_connecting) return;
        X.nextTry = GetTickCount() + 3000;
        // Instance/session creation can take ~0.75 s: do it on a worker so the game never stalls.
        g_connectQueue = queue;
        g_connecting = true;
        HANDLE t = CreateThread(nullptr, 0, [](void*) -> DWORD {
            AcquireSRWLockExclusive(&g_xrLock);
            bool ok = X.instance || TryCreateInstance();
            if (ok && !X.session) ok = TryCreateSession(g_connectQueue.load());
            bool start = ok && X.session;
            ReleaseSRWLockExclusive(&g_xrLock);
            if (start) {
                g_xrThreadRunning = true;
                XrFrameThread(nullptr);  // this worker becomes the frame thread
            }
            g_connecting = false;
            return 0;
        }, nullptr, 0, nullptr);
        if (t) CloseHandle(t); else g_connecting = false;
        return;
    }
    if (queue != X.queue) { LIMITED(3, "Present queue changed (%p -> %p); keeping the session queue", X.queue, queue); }

    bool visible = g_xrVisible && g_xrShouldRender;
    IDXGISwapChain3* sc3 = nullptr;
    bool ready = false;
    if (visible && SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
        ID3D12Resource* bb = nullptr;
        if (SUCCEEDED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) {
            D3D12_RESOURCE_DESC d = bb->GetDesc(); bb->Release();
            if (d.Height) g_bbAspect = float(d.Width) / float(d.Height);
            if (X.eyes[0].handle && X.eyes[0].w == d.Width && X.eyes[0].h == d.Height) ready = true;
            else {
                AcquireSRWLockExclusive(&g_xrLock);
                ready = X.session && EnsureSwapchains(d);
                ReleaseSRWLockExclusive(&g_xrLock);
            }
        }
    }
    g_swapchainsReady = ready;
    const char* why = "";
    bool screen = DecideScreen(hwnd, pid == GetCurrentProcessId(), &why);
    static int lastScreen = -1;
    if ((int)screen != lastScreen) {
        LOGI("View mode -> %s: %s", screen ? "VIRTUAL SCREEN" : "STEREO", why);
        if (!screen && ready) {  // back to stereo: wait for two fresh eyes before leaving the screen
            AcquireSRWLockShared(&g_xrLock); X.resumeSeq = g_seq.load(); ReleaseSRWLockShared(&g_xrLock);
        }
        lastScreen = (int)screen;
    }
    g_screenShow = ready && screen;
    g_active = ready && g_cfg.stereo && visible && !screen;
    uisep::Enable(g_cfg.uiSep && g_xrThreadRunning);
    if (g_bench && ready && !screen && sc3) {
        AcquireSRWLockShared(&g_xrLock); if (X.session) BenchTag(sc3); ReleaseSRWLockShared(&g_xrLock);
        static DWORD snapAt = GetTickCount() + 3000; static bool snapped = false;
        if (!snapped && GetTickCount() > snapAt) {
            snapped = true;
            ID3D12Resource* bb = nullptr;
            if (SUCCEEDED(sc3->GetBuffer(sc3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb)))) { uisep::Snapshot(X.queue, bb, (g_rcvrDir + L"\\logs").c_str()); bb->Release(); }
        }
    }
    // HUD-less scene for the eyes when the game tagged one this frame (or very recently)
    bool sceneOk = false;
    {
        static uint64_t lastSer = 0; static int stale = 1000;
        uint64_t ser = 0; ID3D12Resource* scn = uisep::Scene(&ser);
        if (ser != lastSer) { lastSer = ser; stale = 0; } else if (stale < 1000) ++stale;
        sceneOk = g_cfg.uiSep && scn && stale < 3;
        static int lastOk = -1;
        if ((int)sceneOk != lastOk && g_active) { lastOk = (int)sceneOk; LOGI("UI separation %s", sceneOk ? "ON: eyes get the HUD-less scene, UI on its own panel" : "OFF: no HUD-less image from the game, UI stays in the eye images"); }
    }
    if (ready && g_active && sceneOk && On()) {
        AcquireSRWLockShared(&g_xrLock);
        bool ok = X.session && g_swapchainsReady && CopyToChain(sc3, X.hud, kCopyUi);
        ReleaseSRWLockShared(&g_xrLock);
        g_hudShow = ok || (g_hudShow && X.hud.hasImage);
    } else g_hudShow = false;

    if (ready && screen) {  // flat game image onto the virtual screen; the game renders its own camera
        AcquireSRWLockShared(&g_xrLock);
        if (X.session && g_swapchainsReady) {
            int64_t pt = g_predTime.load();
            if (pt && (g_recenter.load() || !g_haveRef)) {  // camera hooks are idle: recenter here
                XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
                if (XR_SUCCEEDED(xrLocateSpace_(X.view, X.local, pt, &hl)) && (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                    g_recenter = false;
                    SetReference(hl.pose);
                }
            }
            LARGE_INTEGER c0, c1; QueryPerformanceCounter(&c0);
            CopyToChain(sc3, X.screen);
            QueryPerformanceCounter(&c1);
            double cm = Ms(c1.QuadPart - c0.QuadPart); if (cm > g_tm.maxCopy) g_tm.maxCopy = cm;
            if (g_cfg.monitorFix && sc3) MonitorFullPass(sc3, hwnd);  // after the copy: the headset gets the game's image
        }
        ReleaseSRWLockShared(&g_xrLock);
    }

    if (ready && g_bench && !screen) {  // synthetic: alternate eyes each frame with the current predicted views
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = g_predTime.load(); li.space = X.local;
        XrViewState vs{XR_TYPE_VIEW_STATE}; XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t vc = 0;
        if (li.displayTime && XR_SUCCEEDED(xrLocateViews_(X.session, &li, &vs, 2, &vc, v)) && vc == 2) {
            uint32_t seq = ++g_seq; int eye = seq & 1;
            EyeRecord rec{seq, eye, v[eye].pose, v[eye].fov, v[eye].fov, {}};
            AcquireSRWLockExclusive(&g_ringLock); g_ring[seq % kRing] = rec; ReleaseSRWLockExclusive(&g_ringLock);
        }
    }
    bool keepLeft = false; XrFovf keepFov{};
    if (ready && On() && !screen) {
        static uint32_t lastUp = 0, stall = 0;
        uint32_t up = g_lastUploadedSeq.load();
        if (up != lastUp) { lastUp = up; stall = 0; } else if (g_seq.load() > up + 4) ++stall;
        bool useMatch = g_uploadMatching && stall < 60;
        if (g_uploadMatching && stall == 60) LOGW("Eye upload matching stalled (uploaded %u, rendered %u) - using newest eye record", up, g_seq.load());
        uint32_t seq = useMatch ? up : g_seq.load();
        EyeRecord rec;
        if (seq != X.lastSubmittedSeq && FindRecord(seq, rec)) {
            AcquireSRWLockShared(&g_xrLock);   // excludes frame submit / teardown, not other copies
            LARGE_INTEGER c0, c1; QueryPerformanceCounter(&c0);
            if (X.session && g_swapchainsReady) {
                CopyToEye(sc3, rec.eye, rec, sceneOk);
                EyeRecord rr;
                if (PipStereo() && FindRecordR(seq, rr) && rr.eye != rec.eye) {  // the same frame's other eye from the PIP view
                    ID3D12Resource* pt = research::PipTarget();
                    EyeChain& ec = X.eyes[rr.eye];
                    D3D12_RESOURCE_DESC pd{};
                    if (pt) pd = pt->GetDesc();
                    if (pt && pd.Width == ec.w && pd.Height == ec.h) {
                        if (CopyToChain(sc3, ec, kCopyExternal, pt)) {
                            ec.seq = rr.seq; ec.pose = rr.pose; ec.fov = rr.fov; ec.eyeFov = rr.eyeFov;
                            uint64_t n = ++g_pipCopies;
                            if (n <= 3 || n % 5000 == 0) LOGI("PIP stereo: copied PIP image %llu to the %s eye (seq %u)", (unsigned long long)n, rr.eye ? "right" : "left", rr.seq);
                        }
                    } else LIMITED(5, "PIP stereo: PIP image %p (%llux%u) doesn't match the eye image (%ux%u) - not used", (void*)pt, (unsigned long long)pd.Width, pd.Height, ec.w, ec.h);
                }
            }
            QueryPerformanceCounter(&c1);
            double cm = Ms(c1.QuadPart - c0.QuadPart); if (cm > g_tm.maxCopy) g_tm.maxCopy = cm;
            ReleaseSRWLockShared(&g_xrLock);
            X.lastSubmittedSeq = seq;
            keepLeft = rec.eye == 0; keepFov = rec.fov;
        }
    }
    if (ready && g_active && g_cfg.monitorFix && sc3) {  // last: the eye and UI copies above read the game's image
        AcquireSRWLockShared(&g_xrLock);
        if (X.session && g_swapchainsReady) MonitorPass(sc3, hwnd, keepLeft, keepFov);
        ReleaseSRWLockShared(&g_xrLock);
    }
    if (sc3) sc3->Release();
    static uint64_t presents = 0;
    if (g_active && ++presents % 450 == 0 && !(X.eyes[0].hasImage && X.eyes[1].hasImage))
        LIMITED(20, "Stereo active but no eye images yet (eye renders %u, uploaded seq %u, main desc %p) - headset shows the loading screen",
                g_seq.load(), g_lastUploadedSeq.load(), g_main.desc);
}

void OnUploadView(void* rv) {
    if (!g_active) return;
    float t[3];
    if (!SafeRead((const char*)rv + 0x3EC + 48, t, 12)) return;
    g_uploadMatching = true;
    uint32_t newest = 0;
    AcquireSRWLockShared(&g_ringLock);
    for (auto& r : g_ring)
        if (r.seq > newest && r.viewT[0] == t[0] && r.viewT[1] == t[1] && r.viewT[2] == t[2]) newest = r.seq;
    ReleaseSRWLockShared(&g_ringLock);
    if (newest && newest != g_lastUploadedSeq.load()) g_lastUploadedSeq = newest;
}

// ------------------------------------------------------------------ camera hooks (game threads)
// Main game camera: perspective projection whose aspect matches the backbuffer (shadow views are
// orthographic, probes/reflections are square). Jitter is applied later by the engine, so it can't be used here.
static bool IsMainProj(const void* rv, const char* cd) {
    float P[16], n = 0;
    if (!SafeRead((const char*)rv + 0x46C, P, 64) || !SafeRead(cd + kCdNear, &n, 4)) return false;
    float aspect = g_bbAspect.load();
    bool persp = fabsf(P[11] - 1.f) < 1e-3f && P[0] > 0.2f && P[5] > 0.2f && fabsf(P[15]) < 1e-4f;
    return persp && fabsf(P[5] / P[0] - aspect) < 0.03f * aspect && n > 0.f && n < 1.f;
}

// Diagnostics: log the distinct camera descriptions derived while the session is active.
static void LogDerive(const void* rv, const char* cd) {
    static std::atomic<int> logged{0};
    static const void* seen[48]; static std::atomic<int> nseen{0};
    if (logged.load() >= 48) return;
    for (int i = 0; i < nseen.load() && i < 48; ++i) if (seen[i] == cd) return;
    int k = nseen++; if (k < 48) seen[k] = cd;
    float P[16] = {}, fov[2] = {}, n = 0, pos[3] = {};
    SafeRead((const char*)rv + 0x46C, P, 64); SafeRead(cd + kCdFovX, fov, 8); SafeRead(cd + kCdNear, &n, 4); SafeRead(cd + kCdWorld + 48, pos, 12);
    ++logged;
    LOGI("  derive cd=%p fov(%.1f %.1f) near=%.3f P00=%.4f P11=%.4f P8=%.5f P9=%.5f P11w=%.3f P15=%.3f pos(%.1f %.1f %.1f)%s",
         cd, fov[0], fov[1], n, P[0], P[5], P[8], P[9], P[11], P[15], pos[0], pos[1], pos[2], IsMainProj(rv, cd) ? "  <- MAIN candidate" : "");
}

static bool LooksLikeMain(const char* cd) {
    float fov, n, pos[3];
    if (!SafeRead(cd + kCdFovX, &fov, 4) || !SafeRead(cd + kCdNear, &n, 4) || !SafeRead(cd + kCdWorld + 48, pos, 12)) return false;
    AcquireSRWLockShared(&g_mainLock);
    MainCam m = g_main;
    ReleaseSRWLockShared(&g_mainLock);
    if (!m.desc) return false;
    if (cd == (const char*)m.desc) return true;
    float d2 = 0; for (int i = 0; i < 3; ++i) d2 += (pos[i] - m.pos[i]) * (pos[i] - m.pos[i]);
    return fabsf(fov - m.fov) < 0.01f && fabsf(n - m.nearZ) < 1e-5f && d2 < 4.f;
}

static void RememberMain(const char* cd) {
    MainCam m; m.desc = cd;
    SafeRead(cd + kCdFovX, &m.fov, 4); SafeRead(cd + kCdNear, &m.nearZ, 4); SafeRead(cd + kCdWorld + 48, m.pos, 12);
    AcquireSRWLockExclusive(&g_mainLock);
    bool changed = g_main.desc != m.desc || fabsf(g_main.fov - m.fov) > 0.01f;
    g_main = m;
    ReleaseSRWLockExclusive(&g_mainLock);
    if (changed) LIMITED(40, "Main camera desc %p (fov %.1f deg, near %.3f)", cd, m.fov, m.nearZ);
}

static void* __fastcall Hook_Proj(const void* cd, float* out, float n, float f) {
    void* r = o_Proj(cd, out, n, f);
    if (const XrFovf* fv = t_eyeFov) {
        float l = tanf(fv->angleLeft), rt = tanf(fv->angleRight), u = tanf(fv->angleUp), d = tanf(fv->angleDown);
        out[0] = 2.f / (rt - l); out[1] = 0.f;
        out[4] = 0.f;            out[5] = 2.f / (u - d);
        out[8] = -(rt + l) / (rt - l);
        out[9] = -(u + d) / (u - d);
    }
    return r;
}

// exe+0x1FA93E0 AddView(viewSet, ...): builds one RenderView via DeriveRenderView and appends it to
// viewSet (slot count at +0x2AC08, stride 0xAB0). The game's main camera is always slot 0 of the static
// staging set in the exe image (verified in cockpit and third person; secondary cameras such as mirrors
// come later or live in other sets).
static const uint32_t kAddViewRva = 0x1FA93E0;
static const uint8_t kAddViewSig[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89,
                                      0x7C, 0x24, 0x20, 0x48, 0x89, 0x54, 0x24, 0x10, 0x55, 0x41, 0x54};
using PFN_AddView = uint64_t(__fastcall*)(void*, void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                          uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static PFN_AddView o_AddView = nullptr;
static uintptr_t g_exeLo = 0, g_exeHi = 0;
static thread_local bool t_mainView = false;

// Forwards 12 stack arguments verbatim (AddView reads stack args up to [rsp+0x60]).
static uint64_t __fastcall Hook_AddView(void* set, void* a2, uint64_t a3, uint64_t a4, uint64_t s5, uint64_t s6,
                                        uint64_t s7, uint64_t s8, uint64_t s9, uint64_t s10, uint64_t s11, uint64_t s12,
                                        uint64_t s13, uint64_t s14, uint64_t s15, uint64_t s16) {
    ++g_addViews;
    bool mainv = false;
    uintptr_t a = (uintptr_t)set;
    int count = -1;
    if (a >= g_exeLo && a < g_exeHi && SafeRead((char*)set + 0x2AC08, &count, 4) && count == 0) mainv = true;
    bool prev = t_mainView;
    t_mainView = mainv;
    if (mainv) {
        ++g_mainViews;
        g_lastMainTick = GetTickCount();
        if (!(g_active && On() && g_cfg.cullFov > 0.f)) camfind::SetFovOverride(0.f);  // switched on in Hook_Derive (needs the camera's FOV)
    }
    uint64_t r = o_AddView(set, a2, a3, a4, s5, s6, s7, s8, s9, s10, s11, s12, s13, s14, s15, s16);
    t_mainView = prev;
    return r;
}

// In-place camera write: culling/streaming read the game's camera object directly, so the eye pose is
// also written into it. Every write is absolute (eye pose x saved BASE pose). If the game has not refreshed
// the camera since our last write, the saved base is reused, so offsets can never accumulate.
static const size_t kSave = 0x80;            // +0x00 world, +0x40 view
struct InPlace { char* cd = nullptr; unsigned char base[kSave]; float baseFov[2]; unsigned char written[kSave]; float writtenFov[2]; bool dirty = false;
                 bool fovDirty = false;
                 int pendMask = 0; float pendW[16], pendV[16], pendFov[2]; };
static InPlace g_ip;                          // touched only on the thread running the main AddView
static char* MainCamObject() { return g_ip.cd; }
// The game's own FOV per camera object (main-view thread only).
struct FovMem { const char* cd; float fov[2]; };
static FovMem g_fovMem[8];
static int g_fovMemNext = 0;
static void RememberFov(const char* cd, const float f[2]) {
    if (!cd || !(f[0] > 1.f)) return;
    for (auto& m : g_fovMem) if (m.cd == cd) { m.fov[0] = f[0]; m.fov[1] = f[1]; return; }
    FovMem& m = g_fovMem[g_fovMemNext++ % 8]; m.cd = cd; m.fov[0] = f[0]; m.fov[1] = f[1];
}
static bool RecallFov(const char* cd, float f[2]) {
    for (auto& m : g_fovMem) if (m.cd == cd) { f[0] = m.fov[0]; f[1] = m.fov[1]; return true; }
    return false;
}

// ---- UI marker projection. The UI thread projects world markers (waypoints, distance labels) with
// exe+0x23BF410, a leaf routine: out = p * view(cd+0x40), rows at +0x40/+0x50/+0x60, translation +0x70.
// While the camera object holds our eye pose, the markers are projected with the game's own seat view
// instead, so they stay on their world spot on the seat-fixed UI panel, and culling can see the eye pose.
static const uint32_t kUiProjRva = 0x23BF410;
static const uint8_t kUiProjSig[] = {0xF3, 0x0F, 0x10, 0x51, 0x50, 0xF3, 0x0F, 0x59, 0x52, 0x04, 0xF3, 0x0F, 0x10, 0x02, 0xF3, 0x0F};
using PFN_UiProj = void(__fastcall*)(const char* cd, const float* p, float* out);
static PFN_UiProj o_UiProj = nullptr;
static bool g_uiProjHooked = false;
struct UiView { const char* cd; float base[16]; float written[16]; bool valid; };
static UiView g_uv{};                        // guarded by g_uvSeq (seqlock: odd while being written)
static std::atomic<uint32_t> g_uvSeq{0};
static std::atomic<uint64_t> g_uiProjSwaps{0};
static void PublishUiView(bool valid) {      // caller holds g_ipLock
    g_uvSeq.fetch_add(1, std::memory_order_acq_rel);
    g_uv.valid = valid && g_ip.cd;
    if (g_uv.valid) {
        g_uv.cd = g_ip.cd;
        memcpy(g_uv.base, g_ip.base + kCdView, 64);
        memcpy(g_uv.written, g_ip.written + kCdView, 64);
    }
    g_uvSeq.fetch_add(1, std::memory_order_acq_rel);
}
static void __fastcall Hook_UiProj(const char* cd, const float* p, float* out) {
    float base[16], written[16]; bool valid = false;
    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s1 = g_uvSeq.load(std::memory_order_acquire);
        if (s1 & 1) continue;
        valid = g_uv.valid && g_uv.cd == cd;
        if (valid) { memcpy(base, g_uv.base, 64); memcpy(written, g_uv.written, 64); }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_uvSeq.load(std::memory_order_relaxed) == s1) break;
        valid = false;
    }
    float cur[16];
    // only while the camera still holds our write; once the game has put its own camera back, use that
    if (valid && SafeRead(cd + kCdView, cur, 64) && !memcmp(cur, written, 64)) {
        const float* V = base;
        float x = p[0], y = p[1], z = p[2];
        out[0] = x * V[0] + y * V[4] + z * V[8] + V[12];
        out[1] = x * V[1] + y * V[5] + z * V[9] + V[13];
        out[2] = x * V[2] + y * V[6] + z * V[10] + V[14];
        if (g_uiProjSwaps.fetch_add(1, std::memory_order_relaxed) == 0) LOGI("UI marker projection: using the seat view while the camera holds the eye pose");
        return;
    }
    o_UiProj(cd, p, out);
}

static SRWLOCK g_ipLock = SRWLOCK_INIT;   // g_ip: main-view derive vs. frame-end restore
static void RestoreInPlace(bool quiet = false) {
    if (!g_ip.dirty || !g_ip.cd) return;
    unsigned char cur[kSave];
    if (SafeRead(g_ip.cd, cur, kSave) && !memcmp(cur, g_ip.written, kSave)) {  // still ours: put the game's back
        memcpy(g_ip.cd, g_ip.base, kSave);
    }
    float f[2];
    if (g_ip.fovDirty && SafeRead(g_ip.cd + kCdFovX, f, 8) && f[0] == g_ip.writtenFov[0])
        memcpy(g_ip.cd + kCdFovX, g_ip.baseFov, 8);
    g_ip.dirty = false; g_ip.fovDirty = false; g_ip.pendMask = 0;
    PublishUiView(false);
    if (!quiet) LOGI("Camera object restored to the game's own pose");
}

// Writes the eye pose prepared by the last main-view derive into the camera object (caller holds g_ipLock).
static void WritePendingEye(int bits) {
    bits &= g_ip.pendMask;
    if (!bits || !g_ip.cd) return;
    g_ip.pendMask &= ~bits;
    char* w = g_ip.cd;
    unsigned char cur[kSave];
    if (!SafeRead(w, cur, kSave)) { g_ip.pendMask = 0; return; }
    if (memcmp(cur, g_ip.base, kSave) != 0 && !(g_ip.dirty && !memcmp(cur, g_ip.written, kSave))) { g_ip.pendMask = 0; return; }  // game moved the camera meanwhile
    if (bits & 1) memcpy(w + kCdWorld, g_ip.pendW, 64);
    if (bits & 2) memcpy(w + kCdView, g_ip.pendV, 64);
    memcpy(g_ip.written, w, kSave);
    g_ip.dirty = true;
    if (bits & 2) PublishUiView(true);
    if (bits & 4) {
        memcpy(w + kCdFovX, g_ip.pendFov, 8);
        if (!g_ip.fovDirty) LIMITED(20, "Camera %p culling FOV %.0fx%.0f deg (game's %.0fx%.0f)", w, g_ip.pendFov[0], g_ip.pendFov[1], g_ip.baseFov[0], g_ip.baseFov[1]);
        g_ip.writtenFov[0] = g_ip.pendFov[0]; g_ip.writtenFov[1] = g_ip.pendFov[1];
        g_ip.fovDirty = true;
    }
}

// ---- Inverse-matrix repair. Some RenderView matrices are inverses of others (e.g. inverse projection,
// used by the sky to rebuild view rays). The engine may build those from the FOV fields rather than by
// inverting, so after the per-eye override they can disagree. The pairs are discovered once by running
// the engine's own derive on a scratch RenderView, then every frame each inverse is recomputed from its
// forward matrix whenever they no longer multiply to identity.
static const int kRvSize = 0xAB0, kScanLo = 0x3C0, kScanHi = 0xAB0 - 64;
struct InvPair { int fwd, inv; };
static InvPair g_pairs[32];
static int g_pairCount = -1;  // -1 = not discovered yet

static void Mul4(const float* A, const float* B, float* C) {
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
        float a = 0; for (int k = 0; k < 4; ++k) a += A[r * 4 + k] * B[k * 4 + c]; C[r * 4 + c] = a;
    }
}
static bool Invert4(const float* m, float* out) {
    double inv[16], det;
    const float* a = m;
    inv[0] = a[5]*a[10]*a[15] - a[5]*a[11]*a[14] - a[9]*a[6]*a[15] + a[9]*a[7]*a[14] + a[13]*a[6]*a[11] - a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15] + a[4]*a[11]*a[14] + a[8]*a[6]*a[15] - a[8]*a[7]*a[14] - a[12]*a[6]*a[11] + a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15] - a[4]*a[11]*a[13] - a[8]*a[5]*a[15] + a[8]*a[7]*a[13] + a[12]*a[5]*a[11] - a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14] + a[4]*a[10]*a[13] + a[8]*a[5]*a[14] - a[8]*a[6]*a[13] - a[12]*a[5]*a[10] + a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15] + a[1]*a[11]*a[14] + a[9]*a[2]*a[15] - a[9]*a[3]*a[14] - a[13]*a[2]*a[11] + a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15] - a[0]*a[11]*a[14] - a[8]*a[2]*a[15] + a[8]*a[3]*a[14] + a[12]*a[2]*a[11] - a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15] + a[0]*a[11]*a[13] + a[8]*a[1]*a[15] - a[8]*a[3]*a[13] - a[12]*a[1]*a[11] + a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14] - a[0]*a[10]*a[13] - a[8]*a[1]*a[14] + a[8]*a[2]*a[13] + a[12]*a[1]*a[10] - a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15] - a[1]*a[7]*a[14] - a[5]*a[2]*a[15] + a[5]*a[3]*a[14] + a[13]*a[2]*a[7] - a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15] + a[0]*a[7]*a[14] + a[4]*a[2]*a[15] - a[4]*a[3]*a[14] - a[12]*a[2]*a[7] + a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15] - a[0]*a[7]*a[13] - a[4]*a[1]*a[15] + a[4]*a[3]*a[13] + a[12]*a[1]*a[7] - a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14] + a[0]*a[6]*a[13] + a[4]*a[1]*a[14] - a[4]*a[2]*a[13] - a[12]*a[1]*a[6] + a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11] + a[1]*a[7]*a[10] + a[5]*a[2]*a[11] - a[5]*a[3]*a[10] - a[9]*a[2]*a[7] + a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11] - a[0]*a[7]*a[10] - a[4]*a[2]*a[11] + a[4]*a[3]*a[10] + a[8]*a[2]*a[7] - a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11] + a[0]*a[7]*a[9] + a[4]*a[1]*a[11] - a[4]*a[3]*a[9] - a[8]*a[1]*a[7] + a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10] - a[0]*a[6]*a[9] - a[4]*a[1]*a[10] + a[4]*a[2]*a[9] + a[8]*a[1]*a[6] - a[8]*a[2]*a[5];
    det = a[0]*inv[0] + a[1]*inv[4] + a[2]*inv[8] + a[3]*inv[12];
    if (!(fabs(det) > 1e-12)) return false;
    for (int i = 0; i < 16; ++i) out[i] = (float)(inv[i] / det);
    return true;
}
static float IdentityError(const float* A, const float* B) {  // max |A*B - I|
    float C[16]; Mul4(A, B, C);
    float e = 0; for (int i = 0; i < 16; ++i) e = fmaxf(e, fabsf(C[i] - ((i % 5 == 0) ? 1.f : 0.f)));
    return e;
}
static bool Interesting(const float* M) {  // non-trivial, finite matrix (not identity / zero / garbage)
    float idErr = 0, mx = 0;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(M[i]) || fabsf(M[i]) > 1e7f) return false;
        mx = fmaxf(mx, fabsf(M[i])); idErr = fmaxf(idErr, fabsf(M[i] - ((i % 5 == 0) ? 1.f : 0.f)));
    }
    return mx > 1e-3f && idErr > 1e-3f;
}
static bool KnownForward(int off) {  // matrices the derive builds by multiplication from view/projection
    static const int good[] = {0x3EC, 0x42C, 0x46C, 0x4AC, 0x56C, 0x5AC, 0x62C};
    for (int g : good) if (g == off) return true;
    return false;
}
static void DiscoverInversePairs(const char* scratch) {
    g_pairCount = 0;
    for (int a = kScanLo; a <= kScanHi && g_pairCount < 32; a += 4) {
        const float* A = (const float*)(scratch + a);
        if (!Interesting(A)) continue;
        for (int b = a + 64; b <= kScanHi && g_pairCount < 32; b += 4) {
            const float* B = (const float*)(scratch + b);
            if (!Interesting(B) || IdentityError(A, B) > 2e-3f || IdentityError(B, A) > 2e-3f) continue;
            bool aFwd = KnownForward(a) || !KnownForward(b);  // known-good block is the forward one; else lower offset
            g_pairs[g_pairCount++] = aFwd ? InvPair{a, b} : InvPair{b, a};
            LOGI("  inverse pair: rv+0x%03X = inverse(rv+0x%03X)", aFwd ? b : a, aFwd ? a : b);
        }
    }
    LOGI("RenderView inverse pairs discovered: %d", g_pairCount);
}
static int RepairInverses(char* rv) {
    int fixed = 0;
    for (int i = 0; i < g_pairCount; ++i) {
        float F[16], I[16], N[16];
        memcpy(F, rv + g_pairs[i].fwd, 64); memcpy(I, rv + g_pairs[i].inv, 64);
        if (IdentityError(F, I) <= 2e-3f) continue;
        if (Invert4(F, N)) { memcpy(rv + g_pairs[i].inv, N, 64); ++fixed; }
    }
    return fixed;
}

// PIP stereo: the PIP view (built by AddPipView from a stack copy of the main camera) gets the other eye's
// camera that the main derive of this frame left in g_pipPend. Same frustum as the main view.
static void* PipDerive(void* rv, const char* cd) {
    PipPend pp = g_pipPend;
    g_pipPend.valid = false;
    alignas(16) static thread_local unsigned char local[kCdCopy];
    if (!SafeRead(cd, local, kCdCopy) && !SafeRead(cd, local, 0x400)) return o_Derive(rv, cd);
    memcpy(local + kCdWorld, pp.NW, 64);
    memcpy(local + kCdView, pp.NV, 64);
    memcpy(local + kCdFovX, &pp.fx, 4);
    memcpy(local + kCdFovY, &pp.fy, 4);
    t_eyeFov = &pp.fv;
    void* r = o_Derive(rv, local);
    t_eyeFov = nullptr;
    if (g_cfg.detailFix && g_detailOn.load()) {  // same detail level as the main view
        float cur = 0.f;
        const float d2r = 0.01745329f;
        float tEye = tanf(0.5f * pp.fx * d2r), tGame = tanf(0.5f * g_ip.baseFov[0] * d2r);
        if (SafeRead((const char*)rv + 0x28, &cur, 4) && cur != 1.f && cur > 0.01f && cur < 50.f &&
            tEye > 0.01f && g_ip.baseFov[0] > 1.f && g_ip.baseFov[0] <= 120.f)
            *(float*)((char*)rv + 0x28) = cur * (tGame / tEye) * g_cfg.detailScale;
    }
    RepairInverses((char*)rv);
    EyeRecord rec{pp.seq, pp.eye, pp.pose, pp.fv, pp.eyeFov, {}};
    SafeRead((const char*)rv + 0x3EC + 48, rec.viewT, 12);
    AcquireSRWLockExclusive(&g_ringLock);
    g_ringR[pp.seq % kRing] = rec;
    ReleaseSRWLockExclusive(&g_ringLock);
    uint64_t n = ++g_pipDerives;
    if (n <= 3 || n % 5000 == 0) LOGI("PIP stereo: PIP view %llu got the %s eye (seq %u, FOV %.0fx%.0f)", (unsigned long long)n, pp.eye ? "right" : "left", pp.seq, pp.fx, pp.fy);
    return r;
}

// exe+0x17540A0 AddPipView(registry, viewSet, camDesc copy, pipIndex, flags): AddView for one PIP camera.
static const uint32_t kAddPipViewRva = 0x17540A0;
static const uint8_t kAddPipViewSig[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x55, 0x56, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xD0,
                                         0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, 0x41, 0x8B, 0xF1};
using PFN_AddPipView = uint64_t(__fastcall*)(void*, void*, void*, uint32_t, uint64_t);
static PFN_AddPipView o_AddPipView = nullptr;
static uint64_t __fastcall Hook_AddPipView(void* reg, void* set, void* cd, uint32_t idx, uint64_t flags) {
    flags |= kPipExtraBits[g_pipExtra.load()];
    bool prev = t_pipView;
    t_pipView = cd != nullptr;   // in this experiment the only PIP is the game's main-camera PIP (flags 0x40)
    uint64_t r = o_AddPipView(reg, set, cd, idx, flags);
    t_pipView = prev;
    return r;
}

static void* __fastcall Hook_Derive(void* rv, const void* cdv) {
    const char* cd = (const char*)cdv;
    if (!t_mainView) {
        if (t_pipView) {  // only the PIP view's own derive (AddView inside AddPipView)
            t_pipView = false;
            if (g_pipPend.valid && g_active && On() && PipStereo()) return PipDerive(rv, cd);
        }
        return o_Derive(rv, cd);
    }
    t_mainView = false;  // exactly one derive per main AddView
    dbgtrace::OnDeriveEnter();
    struct TraceExit { ~TraceExit() { dbgtrace::OnDeriveExit(); } } traceExit;
    if (!g_active || !On()) { AcquireSRWLockExclusive(&g_ipLock); RestoreInPlace(); ReleaseSRWLockExclusive(&g_ipLock); return o_Derive(rv, cd); }
    struct IpLock { IpLock() { AcquireSRWLockExclusive(&g_ipLock); } ~IpLock() { ReleaseSRWLockExclusive(&g_ipLock); } } ipLock;
    RememberMain(cd);

    alignas(16) static thread_local unsigned char local[kCdCopy];
    if (!SafeRead(cd, local, kCdCopy) && !SafeRead(cd, local, 0x400)) return o_Derive(rv, cd);
    // Base pose: the game's own camera, unless what's there is still our previous write.
    if (g_ip.dirty && g_ip.cd == cd && !memcmp(local, g_ip.written, kSave)) {
        memcpy(local, g_ip.base, kSave);
    } else {
        if (g_ip.cd && g_ip.cd != cd) {  // camera switched (inside <-> outside view, cutscene...)
            // Put the camera we leave back to the game's own pose and FOV, so nothing of ours lingers in it
            // (a stale widened FOV there was later taken as that camera's own, and the culling widening
            // followed the wrong camera depending on the switching history). Each camera keeps its own FOV.
            RememberFov(g_ip.cd, g_ip.baseFov);
            char* old = g_ip.cd;
            RestoreInPlace(true);
            g_ip.dirty = false; g_ip.fovDirty = false;
            float f[2];
            if (RecallFov(cd, f)) memcpy(g_ip.baseFov, f, 8);
            else { float cf[2]; memcpy(cf, local + kCdFovX, 8); if (cf[0] > 1.f && cf[0] <= 120.f) memcpy(g_ip.baseFov, cf, 8); }
            LIMITED(40, "Main camera switched %p -> %p (its FOV %.0fx%.0f)", old, cd, g_ip.baseFov[0], g_ip.baseFov[1]);
        }
        g_ip.cd = (char*)cd;
        memcpy(g_ip.base, local, kSave);
    }
    {   // FOV fields are tracked on their own: some cameras (splash/menu) never rewrite them
        float cf[2]; memcpy(cf, local + kCdFovX, 8);
        // horizontal only: the widened SetFov value propagates back into the desc with its own vertical FOV
        // nor the culling FOV itself (SetFov's widened value can land here before our own write)
        // nor anything above 120 deg while culling is widened: the widened SetFov value echoes back converted
        // (seen as 141x116 on the cab camera), and taking it as the game's FOV stops the widening altogether
        if (!(g_ip.fovDirty && cf[0] == g_ip.writtenFov[0]) && !(g_cfg.cullFov > 0.f && (cf[0] == g_cfg.cullFov || cf[0] > 120.f)))
            memcpy(g_ip.baseFov, cf, 8);
    }
    g_gameFovX = g_ip.baseFov[0];
    RememberFov(cd, g_ip.baseFov);
    if (g_cfg.cullFov > 0.f) camfind::SetFovOverride(g_cfg.cullFov, g_ip.baseFov[0]);
    // Camera basis from the VIEW matrix (+0x40), which is what the engine renders with; position from
    // +0x30 (= rv+0x6AC). +0x00's rotation is not always the inverse view (third-person camera).
    float V0[16], W[16];
    memcpy(V0, local + kCdView, 64);
    memcpy(W, local + kCdWorld, 64);
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) W[i * 4 + j] = V0[j * 4 + i];
    for (int i = 0; i < 3; ++i) {
        float len = W[i * 4] * W[i * 4] + W[i * 4 + 1] * W[i * 4 + 1] + W[i * 4 + 2] * W[i * 4 + 2];
        if (fabsf(len - 1.f) > 0.02f) { LIMITED(5, "Camera view matrix not orthonormal - skipping eye override"); return o_Derive(rv, cd); }
    }
    {   // diagnostics: how +0x00 relates to inverse(+0x40), once per camera object
        static const void* lastDiag = nullptr;
        if (lastDiag != cd) {
            lastDiag = cd;
            const float* A = (const float*)(local + kCdWorld);
            float dot[3]; for (int i = 0; i < 3; ++i) dot[i] = A[i * 4] * W[i * 4] + A[i * 4 + 1] * W[i * 4 + 1] + A[i * 4 + 2] * W[i * 4 + 2];
            float pv[3]; for (int c = 0; c < 3; ++c) pv[c] = -(V0[12] * V0[c] + V0[13] * V0[4 + c] + V0[14] * V0[8 + c]);
            LIMITED(20, "Camera %p: world-vs-inverse(view) row dots (%.3f %.3f %.3f); pos +0x30 (%.2f %.2f %.2f) vs from view (%.2f %.2f %.2f)",
                    cd, dot[0], dot[1], dot[2], A[12], A[13], A[14], pv[0], pv[1], pv[2]);
        }
    }

    int64_t pt = g_predTime.load();
    if (!pt) return o_Derive(rv, cd);
    XrTime when = pt + (XrTime)(g_cfg.predictFrames * (float)g_period.load());
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = when; li.space = X.local;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t vc = 0;
    if (XR_FAILED(xrLocateViews_(X.session, &li, &vs, 2, &vc, views)) || vc != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return o_Derive(rv, cd);

    if (g_recenter.exchange(false) || !g_haveRef) {
        XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
        if (XR_SUCCEEDED(xrLocateSpace_(X.view, X.local, when, &hl)) && (hl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
            SetReference(hl.pose);
        else g_recenter = true;
    }

    uint32_t seq = ++g_seq;
    int eye = (int)(seq & 1u) ^ (g_cfg.swapEyes ? 1 : 0);
    const bool pipSt = PipStereo();
    if (pipSt) eye = g_cfg.swapEyes ? 1 : 0;   // main view = left eye every frame, the PIP view the right eye
    float Rrel[3][3], prel[3];
    EyeRelative(views[eye].pose, views[eye ^ 1].pose, Rrel, prel);

    // world = Rrel^T (row-vector) * Wg3 ; pos = pg + prel * Wg3
    float M[3][3], pos[3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) M[i][j] = Rrel[0][i] * W[0 * 4 + j] + Rrel[1][i] * W[1 * 4 + j] + Rrel[2][i] * W[2 * 4 + j];
    for (int j = 0; j < 3; ++j) pos[j] = W[12 + j] + prel[0] * W[0 * 4 + j] + prel[1] * W[1 * 4 + j] + prel[2] * W[2 * 4 + j];
    float NW[16] = {M[0][0], M[0][1], M[0][2], 0, M[1][0], M[1][1], M[1][2], 0, M[2][0], M[2][1], M[2][2], 0, pos[0], pos[1], pos[2], 1};
    float NV[16] = {M[0][0], M[1][0], M[2][0], 0, M[0][1], M[1][1], M[2][1], 0, M[0][2], M[1][2], M[2][2], 0, 0, 0, 0, 1};
    for (int c = 0; c < 3; ++c) NV[12 + c] = -(pos[0] * M[c][0] + pos[1] * M[c][1] + pos[2] * M[c][2]);
    memcpy(local + kCdWorld, NW, 64);
    memcpy(local + kCdView, NV, 64);
    // Eye frustum. Symmetric mode (default) renders both eyes with one identical symmetric frustum that
    // covers both eyes: consecutive AER frames then differ only by pose, which temporal effects (sky,
    // clouds, TAA history) reproject correctly. The compositor gets the frustum actually rendered.
    XrFovf fvUsed = views[eye].fov;
    if (g_cfg.symmetric) {
        float h = 0, v = 0;
        for (auto& vw : views) {
            h = fmaxf(h, fmaxf(-vw.fov.angleLeft, vw.fov.angleRight));
            v = fmaxf(v, fmaxf(vw.fov.angleUp, -vw.fov.angleDown));
        }
        fvUsed = {-h, h, v, -v};
    }
    const XrFovf& fv = fvUsed;
    float fx = 2.f * atanf(fmaxf(tanf(-fv.angleLeft), tanf(fv.angleRight))) * 57.29578f;
    float fy = 2.f * atanf(fmaxf(tanf(fv.angleUp), tanf(-fv.angleDown))) * 57.29578f;
    memcpy(local + kCdFovX, &fx, 4);
    memcpy(local + kCdFovY, &fy, 4);
    g_pipPend.valid = false;
    if (pipSt) {  // the other eye's camera for the PIP view built later in this FrameSetup
        int e2 = eye ^ 1;
        float R2[3][3], p2[3], M2[3][3], q[3];
        EyeRelative(views[e2].pose, views[e2 ^ 1].pose, R2, p2);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) M2[i][j] = R2[0][i] * W[0 * 4 + j] + R2[1][i] * W[1 * 4 + j] + R2[2][i] * W[2 * 4 + j];
        for (int j = 0; j < 3; ++j) q[j] = W[12 + j] + p2[0] * W[0 * 4 + j] + p2[1] * W[1 * 4 + j] + p2[2] * W[2 * 4 + j];
        PipPend& pp = g_pipPend;
        float w2[16] = {M2[0][0], M2[0][1], M2[0][2], 0, M2[1][0], M2[1][1], M2[1][2], 0, M2[2][0], M2[2][1], M2[2][2], 0, q[0], q[1], q[2], 1};
        float v2[16] = {M2[0][0], M2[1][0], M2[2][0], 0, M2[0][1], M2[1][1], M2[2][1], 0, M2[0][2], M2[1][2], M2[2][2], 0, 0, 0, 0, 1};
        for (int c = 0; c < 3; ++c) v2[12 + c] = -(q[0] * M2[c][0] + q[1] * M2[c][1] + q[2] * M2[c][2]);
        memcpy(pp.NW, w2, 64); memcpy(pp.NV, v2, 64);
        pp.fv = g_cfg.symmetric ? fvUsed : views[e2].fov;
        pp.eyeFov = views[e2].fov; pp.pose = views[e2].pose;
        pp.fx = 2.f * atanf(fmaxf(tanf(-pp.fv.angleLeft), tanf(pp.fv.angleRight))) * 57.29578f;
        pp.fy = 2.f * atanf(fmaxf(tanf(pp.fv.angleUp), tanf(-pp.fv.angleDown))) * 57.29578f;
        pp.seq = seq; pp.eye = e2; pp.valid = true;
    }

    if (g_pairCount < 0) {  // one-time layout discovery with the game's own camera
        alignas(16) static unsigned char scratch[kRvSize];
        if (SafeRead(rv, scratch, kRvSize)) {
            o_Derive(scratch, cd);
            DiscoverInversePairs((const char*)scratch);
        } else g_pairCount = 0;
    }
    t_eyeFov = &fv;
    void* r = o_Derive(rv, local);
    t_eyeFov = nullptr;
    // Detail level: DeriveRenderView set rv+0x28 = tan(FOV/2) / tan(base FOV/2) with the eye FOV (about 108 deg),
    // so the game picks models as if everything were ~2.4x farther away than in normal play. Put back the value
    // the game's own camera FOV gives (what normal play uses), times DetailScale. Left alone when the game's
    // FOV detail scaling is off (value exactly 1).
    if (g_cfg.detailFix && g_detailOn.load()) {
        float cur = 0.f;
        const float d2r = 0.01745329f;
        float tEye = tanf(0.5f * fx * d2r), tGame = tanf(0.5f * g_ip.baseFov[0] * d2r);
        if (SafeRead((const char*)rv + 0x28, &cur, 4) && cur != 1.f && cur > 0.01f && cur < 50.f &&
            tEye > 0.01f && g_ip.baseFov[0] > 1.f && g_ip.baseFov[0] <= 120.f) {
            float v = cur * (tGame / tEye) * g_cfg.detailScale;
            *(float*)((char*)rv + 0x28) = v;
            static std::atomic<int> rep{0};
            if (rep++ < 3 || rep % 20000 == 0) LOGI("Detail fix: detail scale %.3f -> %.3f (eye FOV %.0f, game FOV %.0f)", cur, v, fx, g_ip.baseFov[0]);
        }
    }
    {
        int fixed = RepairInverses((char*)rv);
        static std::atomic<int> reports{0};
        if (fixed && reports++ < 5) LOGI("Eye override: recomputed %d inverse matri%s that disagreed with the eye projection", fixed, fixed == 1 ? "x" : "ces");
    }
    int camMode = g_uiCamMode.load();
    if (g_cfg.inPlace && camMode != 2) {  // let culling / streaming / LOD that read the camera object see this eye too
        memcpy(g_ip.pendW, NW, 64); memcpy(g_ip.pendV, NV, 64);
        int mask = 3;
        if (g_cfg.cullFov > 0.f) {  // culling frustum wide enough for the whole headset view
            const float d2r = 0.01745329f;
            float cx = fmaxf(g_ip.baseFov[0], g_cfg.cullFov);
            float cy = fmaxf(fmaxf(g_ip.baseFov[1], fy), 2.f * atanf(tanf(0.5f * cx * d2r) / g_bbAspect.load()) / d2r);
            g_ip.pendFov[0] = cx; g_ip.pendFov[1] = fminf(cy, 170.f); mask |= 4;
        }
        g_ip.pendMask = mask;
        WritePendingEye(kUiCamImm[camMode]);
    } else g_ip.pendMask = 0;

    EyeRecord rec{seq, eye, views[eye].pose, fv, views[eye].fov, {}};
    SafeRead((const char*)rv + 0x3EC + 48, rec.viewT, 12);
    AcquireSRWLockExclusive(&g_ringLock);
    g_ring[seq % kRing] = rec;
    ReleaseSRWLockExclusive(&g_ringLock);
    if (seq <= 4 || seq % 2000 == 0)
        LOGI("Eye %s seq %u: pos(%.3f %.3f %.3f) rel(%.3f %.3f %.3f) fov L%.1f R%.1f U%.1f D%.1f", eye ? "R" : "L", seq,
             pos[0], pos[1], pos[2], prel[0], prel[1], prel[2], fv.angleLeft * 57.3f, fv.angleRight * 57.3f,
             fv.angleUp * 57.3f, fv.angleDown * 57.3f);
    return r;
}

// ---- Early eye pose. Per frame the game updates its camera (world +0x00 written, copied to +0x40 and
// inverted in place by exe+0x244BA40), then job threads read it for detail/culling (exe+0x2996B90 via
// 0x1A7BCB0), the UI places markers, and only then the main derive runs. Writing the eye pose right after
// 0x244BA40 returns lets those jobs see where the head looks; the UI projection hook keeps markers on the seat
// view. Derive then finds our write and takes the saved base as usual.
static const uint32_t kCamViewRva = 0x244BA40;
static const uint8_t kCamViewSig[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10, 0x57, 0x48, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00};
using PFN_CamView = void(__fastcall*)(char* view);
static PFN_CamView o_CamView = nullptr;
static std::atomic<uint64_t> g_earlyWrites{0};
static void EarlyEye(char* cd) {  // caller holds g_ipLock
    if (g_ip.cd != cd || !g_haveRef) return;
    unsigned char cur[kSave];
    if (!SafeRead(cd, cur, kSave)) return;
    if (g_ip.dirty && !memcmp(cur, g_ip.written, kSave)) return;  // still our write: the game didn't move its camera
    float V0[16], W[16];
    memcpy(V0, cur + kCdView, 64);
    memcpy(W, cur + kCdWorld, 64);
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) W[i * 4 + j] = V0[j * 4 + i];
    for (int i = 0; i < 3; ++i) {
        float len = W[i * 4] * W[i * 4] + W[i * 4 + 1] * W[i * 4 + 1] + W[i * 4 + 2] * W[i * 4 + 2];
        if (fabsf(len - 1.f) > 0.02f) return;
    }
    int64_t pt = g_predTime.load();
    if (!pt) return;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = pt + (XrTime)(g_cfg.predictFrames * (float)g_period.load());
    li.space = X.local;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t vc = 0;
    if (XR_FAILED(xrLocateViews_(X.session, &li, &vs, 2, &vc, views)) || vc != 2 || !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return;
    int eye = (int)((g_seq.load() + 1) & 1u) ^ (g_cfg.swapEyes ? 1 : 0);  // the eye the coming derive renders
    float Rrel[3][3], prel[3];
    EyeRelative(views[eye].pose, views[eye ^ 1].pose, Rrel, prel);
    float M[3][3], pos[3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) M[i][j] = Rrel[0][i] * W[0 * 4 + j] + Rrel[1][i] * W[1 * 4 + j] + Rrel[2][i] * W[2 * 4 + j];
    for (int j = 0; j < 3; ++j) pos[j] = W[12 + j] + prel[0] * W[0 * 4 + j] + prel[1] * W[1 * 4 + j] + prel[2] * W[2 * 4 + j];
    float NW[16] = {M[0][0], M[0][1], M[0][2], 0, M[1][0], M[1][1], M[1][2], 0, M[2][0], M[2][1], M[2][2], 0, pos[0], pos[1], pos[2], 1};
    float NV[16] = {M[0][0], M[1][0], M[2][0], 0, M[0][1], M[1][1], M[2][1], 0, M[0][2], M[1][2], M[2][2], 0, 0, 0, 0, 1};
    for (int c = 0; c < 3; ++c) NV[12 + c] = -(pos[0] * M[c][0] + pos[1] * M[c][1] + pos[2] * M[c][2]);
    memcpy(g_ip.base, cur, kSave);
    memcpy(cd + kCdWorld, NW, 64);
    memcpy(cd + kCdView, NV, 64);
    memcpy(g_ip.written, cd, kSave);
    g_ip.dirty = true;
    g_ip.pendMask = 0;
    PublishUiView(true);
    if (g_earlyWrites.fetch_add(1) == 0) LOGI("Early eye pose: written right after the game's camera update (thread %lu)", GetCurrentThreadId());
}
static void __fastcall Hook_CamView(char* view) {
    o_CamView(view);
    if (!g_active || !On() || !g_cfg.inPlace || !g_cfg.earlyEye || !g_uiProjHooked || g_uiCamMode.load() != 0) return;
    char* cd = view - kCdView;
    if (cd != MainCamObject()) return;
    AcquireSRWLockExclusive(&g_ipLock);
    EarlyEye(cd);
    ReleaseSRWLockExclusive(&g_ipLock);
}

// Page Down: the game keeps the camera transform in its camera component too (the SetFov object), and some
// systems (detail/streaming) may read that copy. Scan the main camera objects for the seat pose's rotation
// rows, log every match, then trace reads of up to 3 copies plus the camera object's view as a reference.
// Exact 12-byte matches of `pos` / `fwd` in one memory region; no C++ objects here (SEH).
static int ScanRegionForCopies(const uint32_t* p, size_t n, const uint32_t pos[3], const uint32_t fwd[3], uintptr_t* out, uint8_t* isPos, int room) {
    int k = 0;
    __try {
        for (size_t i = 0; i + 2 < n && k < room; ++i) {
            uint32_t v = p[i];
            if (v == pos[0] && p[i + 1] == pos[1] && p[i + 2] == pos[2]) { out[k] = (uintptr_t)(p + i); isPos[k++] = 1; }
            else if (v == fwd[0] && p[i + 1] == fwd[1] && p[i + 2] == fwd[2]) { out[k] = (uintptr_t)(p + i); isPos[k++] = 0; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return k;
}

static void TraceCameraCopies() {
    struct Job { char* cd; float base[32]; };
    Job* job = new Job;
    AcquireSRWLockShared(&g_ipLock);
    job->cd = g_ip.cd;
    memcpy(job->base, g_ip.base, sizeof(job->base));  // world +0x00 (16 floats), view +0x40 (16 floats)
    ReleaseSRWLockShared(&g_ipLock);
    if (!job->cd) { delete job; return; }
    HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        Job* j = (Job*)p;
        const float* w = j->base;
        LOGI("Camera copy scan: seat pos (%.3f %.3f %.3f) fwd (%.3f %.3f %.3f); searching all writable memory for exact copies",
             w[12], w[13], w[14], w[8], w[9], w[10]);
        uint32_t pos[3], fwd[3];
        memcpy(pos, w + 12, 12); memcpy(fwd, w + 8, 12);
        uintptr_t cdLo = (uintptr_t)j->cd, cdHi = cdLo + 0x400;
        uintptr_t selfLo = (uintptr_t)&g_ip, selfHi = selfLo + sizeof(g_ip);
        uintptr_t jobLo = (uintptr_t)j, jobHi = jobLo + sizeof(Job);
        uintptr_t modLo = 0, modHi = 0;
        {
            HMODULE me = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&g_ip, &me);
            if (me) { auto* nt = (const IMAGE_NT_HEADERS*)((const char*)me + ((const IMAGE_DOS_HEADER*)me)->e_lfanew); modLo = (uintptr_t)me; modHi = modLo + nt->OptionalHeader.SizeOfImage; }
        }
        struct M { uintptr_t a; bool isPos; };
        std::vector<M> found;
        uint64_t scanned = 0;
        DWORD t0 = GetTickCount();
        MEMORY_BASIC_INFORMATION mbi;
        for (uintptr_t a = 0x10000; VirtualQuery((void*)a, &mbi, sizeof(mbi)) == sizeof(mbi); a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS | PAGE_WRITECOMBINE | PAGE_NOCACHE)) ||  // GPU-mapped memory reads are very slow
                !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE))) continue;
            const uint32_t* p = (const uint32_t*)mbi.BaseAddress;
            size_t n = mbi.RegionSize / 4;
            if (n < 3) continue;
            static uintptr_t hitA[1024]; static uint8_t hitP[1024];
            int room = 4096 - (int)found.size(); if (room > 1024) room = 1024;
            int k = room > 0 ? ScanRegionForCopies(p, n, pos, fwd, hitA, hitP, room) : 0;
            for (int i = 0; i < k; ++i) {
                uintptr_t a = hitA[i];
                if ((a >= jobLo && a < jobHi) || (a >= modLo && a < modHi)) continue;  // our own copies
                found.push_back({a, hitP[i] != 0});
            }
            scanned += mbi.RegionSize;
        }
        size_t nPos = 0;
        for (auto& m : found) nPos += m.isPos;
        LOGI("Camera copy scan: %.1f GB in %u ms, %zu position and %zu forward matches", scanned / 1073741824.0, GetTickCount() - t0, nPos, found.size() - nPos);
        // Transform copies: a position match with a forward match 0x10/0x0C bytes before it (matrix rows) or
        // anywhere within 0x100 (pose structs). Outside the camera object itself and our own state.
        uintptr_t picks[4] = {}; const char* names[4] = {"copy1", "copy2", "copy3", "cdview"}; int np = 0, logged = 0;
        for (auto& m : found) {
            if (!m.isPos || (m.a >= cdLo && m.a < cdHi) || (m.a >= selfLo && m.a < selfHi)) continue;
            long fwdGap = 0;
            for (auto& f : found) if (!f.isPos && f.a < m.a && m.a - f.a <= 0x100) { fwdGap = (long)(m.a - f.a); break; }
            MEMORY_BASIC_INFORMATION r{};
            VirtualQuery((void*)m.a, &r, sizeof(r));
            if (logged++ < 60)
                LOGI("  pos copy %p (region %p +0x%llx, type %s)%s", (void*)m.a, r.AllocationBase, (unsigned long long)(m.a - (uintptr_t)r.AllocationBase),
                     r.Type == MEM_IMAGE ? "image" : r.Type == MEM_MAPPED ? "mapped" : "private",
                     fwdGap ? (" forward " + std::to_string(fwdGap) + " bytes before").c_str() : "");
            uintptr_t aligned = m.a & ~(uintptr_t)7;
            bool dup = false;
            for (int k = 0; k < np; ++k) if ((aligned > picks[k] ? aligned - picks[k] : picks[k] - aligned) < 0x400) dup = true;
            if (fwdGap && !dup && np < 3) picks[np++] = aligned;
        }
        // Fill remaining slots with the densest clusters of position copies (arrays of camera transforms on
        // the heap); single copies are mostly scratch copies on thread stacks.
        for (int pass = 0; pass < 2 && np < 3; ++pass) {
            for (auto& m : found) {
                if (np >= 3) break;
                if (!m.isPos || (m.a >= cdLo && m.a < cdHi) || (m.a >= selfLo && m.a < selfHi)) continue;
                int cluster = 0;
                for (auto& o : found) if (o.isPos && (o.a > m.a ? o.a - m.a : m.a - o.a) < 0x1000) ++cluster;
                if (pass == 0 && cluster < 3) continue;
                uintptr_t aligned = m.a & ~(uintptr_t)7;
                bool dup = false;
                for (int k = 0; k < np; ++k) if ((aligned > picks[k] ? aligned - picks[k] : picks[k] - aligned) < 0x10000) dup = true;
                if (!dup) { picks[np++] = aligned; LOGI("  traced copy %d: %p (cluster of %d)", np, (void*)aligned, cluster); }
            }
        }
        picks[3] = (uintptr_t)j->cd + kCdView;
        dbgtrace::StartAddrs(picks, names, 4000, (g_rcvrDir + L"\\logs").c_str());
        delete j;
        return 0;
    }, job, 0, nullptr);
    if (t) CloseHandle(t); else delete job;
}

void OnFrameViewsCopied() {
    dbgtrace::OnFrameCopy();
    AcquireSRWLockExclusive(&g_ipLock);
    WritePendingEye(7);  // the UI has placed its markers from the seat pose; culling (next) sees the eye
    ReleaseSRWLockExclusive(&g_ipLock);
}

// ------------------------------------------------------------------ init
// Update-proof lookup (sig_scan.h): known address, then start pattern, then body anchor, then shape check.
static const sigscan::Func kFDerive{"DeriveRenderView", kDeriveRva, kDeriveSig, sizeof(kDeriveSig),
    "48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC C0 00 00 00 0F 10 02", "0F 11 41 44 0F 10 4A 10 0F 29 78 D8", -1, 0x3CF};
static const sigscan::Func kFProj{"BuildProjection", kProjRva, kProjSig, sizeof(kProjSig),
    "48 89 5C 24 08 57 48 81 EC 80 00 00 00 F3 0F 10 81 D0 02 00 00", "F3 0F 10 81 D0 02 00 00 48 8B FA", -1, 0x163};
static const sigscan::Func kFAddView{"AddView", kAddViewRva, kAddViewSig, sizeof(kAddViewSig),
    "48 89 5C 24 08 48 89 74 24 18 48 89 7C 24 20 48 89 54 24 10 55 41 54 41 55 41 56 41 57 48 8D AC 24 70",
    "83 BB 08 AC 02 00 40 7D ?? 48 63 83 08 AC 02 00", -1, 0x6BB};   // view count +0x2AC08 vs the 64-view limit
static const sigscan::Func kFUiProj{"UI marker projection", kUiProjRva, kUiProjSig, sizeof(kUiProjSig),
    "F3 0F 10 51 50 F3 0F 59 52 04 F3 0F 10 02 F3 0F", "F3 0F 59 4A 08 F3 0F 58 D0 F3 0F 58 49 70 F3 0F 58 D1", 0x18, 0};
static const sigscan::Func kFCamView{"game camera view update", kCamViewRva, kCamViewSig, sizeof(kCamViewSig),
    "48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC 00 01 00 00 0F 29 70 E8 4C", "0F 29 78 D8 48 8D 51 20 44 0F 29 40 C8 4C 8D 44 24 74", -1, 0x1D8};
static const sigscan::Func kFAddPipView{"PIP view (stereo experiment)", kAddPipViewRva, kAddPipViewSig, sizeof(kAddPipViewSig),
    "48 89 5C 24 10 55 56 57 48 8D 6C 24 D0 48 81 EC 30 01 00 00 41 8B F1",
    "48 8B FA 4D 85 C0 0F 85 ?? ?? ?? ?? E8 ?? ?? ?? ?? BB FF FF FF FF", -1, 0x82};

static bool HookChecked(const sigscan::Func& f, void* detour, void** orig) {
    uint8_t* t = (uint8_t*)sigscan::Find(f);
    if (!t) { LOGW("%s not found in this game build - stereo disabled", f.name); return false; }
    MH_STATUS s = MH_CreateHook(t, detour, orig);
    if (s == MH_OK) s = MH_EnableHook(t);
    LOGI("%s hook at exe+0x%X: %s", f.name, (unsigned)(t - (uint8_t*)GetModuleHandleW(nullptr)), MH_StatusToString(s));
    return s == MH_OK;
}

bool Init(const wchar_t* ini, const wchar_t* rcvrDir) {
    g_cfg.stereo = GetPrivateProfileIntW(L"VR", L"Stereo", 1, ini) != 0;
    if (!g_cfg.stereo) { LOGI("Stereo disabled in rcvr.ini ([VR] Stereo=0)"); return false; }
    g_cfg.positional = GetPrivateProfileIntW(L"VR", L"PositionalTracking", 1, ini) != 0;
    g_cfg.swapEyes = GetPrivateProfileIntW(L"VR", L"SwapEyes", 0, ini) != 0;
    g_cfg.inPlace = GetPrivateProfileIntW(L"VR", L"InPlaceCamera", 1, ini) != 0;
    g_cfg.earlyEye = GetPrivateProfileIntW(L"VR", L"EarlyEyePose", 1, ini) != 0;
    g_cfg.symmetric = GetPrivateProfileIntW(L"VR", L"SymmetricProjection", 1, ini) != 0;
    g_cfg.recenterKey = GetPrivateProfileIntW(L"VR", L"RecenterKey", VK_F6, ini);
    g_cfg.toggleKey = GetPrivateProfileIntW(L"VR", L"ToggleKey", VK_F5, ini);
    auto getf = [&](const wchar_t* k, float def, float lo, float hi) {
        wchar_t b[32]; GetPrivateProfileStringW(L"VR", k, L"", b, 32, ini);
        float v = b[0] ? (float)_wtof(b) : def;
        return (v >= lo && v <= hi) ? v : def;
    };
    g_cfg.worldScale = getf(L"WorldScale", 1.f, 0.1f, 10.f);
    g_cfg.ipdScale = getf(L"IPDScale", 1.f, 0.f, 5.f);
    g_cfg.predictFrames = getf(L"PredictFrames", 2.f, 0.f, 6.f);
    g_cfg.cullFov = getf(L"CullFov", 150.f, 0.f, 170.f);
    g_cfg.detailFix = GetPrivateProfileIntW(L"VR", L"DetailFix", 1, ini) != 0;
    g_cfg.detailScale = getf(L"DetailScale", 1.f, 0.25f, 4.f);
    g_cfg.detailKey = GetPrivateProfileIntW(L"VR", L"DetailKey", VK_F9, ini);
    g_cfg.screenMode = GetPrivateProfileIntW(L"VR", L"ScreenMode", 0, ini);
    if (g_cfg.screenMode < 0 || g_cfg.screenMode > 2) g_cfg.screenMode = 0;
    g_screenModeRt = g_cfg.screenMode;
    g_cfg.screenKey = GetPrivateProfileIntW(L"VR", L"ScreenKey", VK_INSERT, ini);
    g_cfg.screenDist = getf(L"ScreenDistance", 2.5f, 0.5f, 20.f);
    g_cfg.screenWidth = getf(L"ScreenWidth", 3.2f, 0.3f, 30.f);
    g_cfg.uiSep = GetPrivateProfileIntW(L"VR", L"UiSeparation", 1, ini) != 0;
    g_cfg.hudDist = getf(L"HudDistance", 2.5f, 0.5f, 20.f);
    g_cfg.hudWidth = getf(L"HudWidth", 3.0f, 0.f, 30.f);
    g_cfg.uiCamKey = GetPrivateProfileIntW(L"VR", L"UiCameraKey", VK_HOME, ini);
    g_cfg.cullKey = GetPrivateProfileIntW(L"VR", L"CullFovKey", VK_END, ini);
    g_cfg.traceKey = GetPrivateProfileIntW(L"VR", L"TraceKey", VK_NEXT, ini);
    g_cfg.screenShapeKey = GetPrivateProfileIntW(L"VR", L"ScreenShapeKey", VK_PRIOR, ini);
    if (!GetPrivateProfileIntW(L"VR", L"DiagnosticKeys", 0, ini)) {  // test keys (Home/End/Page Up/Page Down) off
        g_cfg.uiCamKey = g_cfg.cullKey = g_cfg.traceKey = g_cfg.screenShapeKey = 0;
        LOGI("Diagnostic keys off (DiagnosticKeys=0)");
    }
    { int m = GetPrivateProfileIntW(L"VR", L"UiCameraMode", 1, ini); g_uiCamMode = (m >= 0 && m < kUiCamModes) ? m : 1; }
    LOGI("Camera pose mode %d: %s (Home cycles)", g_uiCamMode.load(), kUiCamName[g_uiCamMode.load()]);
    g_cfg.uiThreshold = getf(L"UiThreshold", 0.02f, 0.f, 1.f);
    g_cfg.uiGain = getf(L"UiGain", 25.f, 1.f, 1000.f);
    g_cfg.snapshotKey = GetPrivateProfileIntW(L"VR", L"SnapshotKey", VK_F8, ini);
    g_cfg.monitorFix = GetPrivateProfileIntW(L"VR", L"MonitorView", 1, ini) != 0;
    { int m = GetPrivateProfileIntW(L"VR", L"ScreenShape", 0, ini); g_screenShape = m == 1 ? 1 : 0; }
    LOGI("Monitor view: %s", g_cfg.monitorFix ? "undistorted left eye (MonitorView=1)" : "raw game image (MonitorView=0)");
    uisep::SetThreshold(g_cfg.uiThreshold, g_cfg.uiGain);
    LOGI("UI separation: %s, panel %.1f m wide at %.1f m, threshold %.3f gain %.0f, snapshot key %d", g_cfg.uiSep ? "on" : "off",
         g_cfg.hudWidth, g_cfg.hudDist, g_cfg.uiThreshold, g_cfg.uiGain, g_cfg.snapshotKey);
    LOGI("Virtual screen: mode %s, %.1f m wide at %.1f m, screen key %d (cycles auto/screen/stereo)", kModeName[g_cfg.screenMode],
         g_cfg.screenWidth, g_cfg.screenDist, g_cfg.screenKey);
    g_iniPath = ini;
    g_seat[0] = getf(L"SeatOffsetX", 0.f, -1.f, 1.f);
    g_seat[1] = getf(L"SeatOffsetY", 0.f, -1.f, 1.f);
    g_seat[2] = getf(L"SeatOffsetZ", 0.f, -1.f, 1.f);
    LOGI("Seat offset: right %.3f, up %.3f, forward %.3f m (numpad 8/2 4/6 9/3 adjust, 5 reset)", g_seat[0].load(), g_seat[1].load(), g_seat[2].load());
    LOGI("Stereo settings: symmetric=%d cullFov=%.0f inPlaceCamera=%d positional=%d swapEyes=%d worldScale=%.2f ipdScale=%.2f predictFrames=%.1f recenterKey=%d toggleKey=%d",
         g_cfg.symmetric, g_cfg.cullFov, g_cfg.inPlace, g_cfg.positional, g_cfg.swapEyes, g_cfg.worldScale, g_cfg.ipdScale, g_cfg.predictFrames, g_cfg.recenterKey, g_cfg.toggleKey);

    g_rcvrDir = rcvrDir;
    std::wstring dll = g_rcvrDir + L"\\openxr_loader.dll";
    X.dll = LoadLibraryW(dll.c_str());
    if (!X.dll) { LOGE("Cannot load %ls (error %lu) - stereo disabled", dll.c_str(), GetLastError()); return false; }
    xrGetInstanceProcAddr_ = (PFN_xrGetInstanceProcAddr)GetProcAddress(X.dll, "xrGetInstanceProcAddr");
    if (!xrGetInstanceProcAddr_ || !LoadXrFuncs(XR_NULL_HANDLE)) { LOGE("openxr_loader.dll exports missing - stereo disabled"); xrGetInstanceProcAddr_ = nullptr; return false; }

    {
        auto* base = (const uint8_t*)GetModuleHandleW(nullptr);
        auto* nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
        g_exeLo = (uintptr_t)base; g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
    }
    if (!HookChecked(kFProj, (void*)&Hook_Proj, (void**)&o_Proj) ||
        !HookChecked(kFDerive, (void*)&Hook_Derive, (void**)&o_Derive) ||
        !HookChecked(kFAddView, (void*)&Hook_AddView, (void**)&o_AddView)) {
        if (GetEnvironmentVariableW(L"RCVR_XRBENCH", nullptr, 0)) {  // bench only: test the XR present path on testhost
            g_bench = true;
            LOGW("RCVR_XRBENCH: camera hooks unavailable, running the XR present path with synthetic eye records");
            return true;
        }
        xrGetInstanceProcAddr_ = nullptr;  // no camera control: never start an XR session
        return false;
    }
    g_uiProjHooked = HookChecked(kFUiProj, (void*)&Hook_UiProj, (void**)&o_UiProj);
    if (g_uiProjHooked && g_cfg.earlyEye)
        HookChecked(kFCamView, (void*)&Hook_CamView, (void**)&o_CamView);
    if (GetPrivateProfileIntW(L"Research", L"Enabled", 0, ini) && GetPrivateProfileIntW(L"Research", L"PipTestKey", 0, ini))  // PIP stereo experiment
    {
        HookChecked(kFAddPipView, (void*)&Hook_AddPipView, (void**)&o_AddPipView);
        g_pipFlagKey = GetPrivateProfileIntW(L"Research", L"PipFlagKey", 0, ini);
    }
    if (!g_uiProjHooked && kUiCamImm[g_uiCamMode.load()] & 2) {
        g_uiCamMode = 1;
        LOGW("UI marker projection hook unavailable: camera pose mode 1 (%s) so waypoints stay put", kUiCamName[1]);
    }
    LOGI("[OK] Stereo module ready: waiting for the Quest Link OpenXR runtime (F5 toggle, F6 recenter)");
    return true;
}

} // namespace stereo
