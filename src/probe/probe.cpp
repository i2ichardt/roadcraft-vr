// rcvr_probe — Milestone 1: verify the Quest 3 through the Meta Quest Link OpenXR runtime.
//
// What it does:
//   1. Reports the active OpenXR runtime, API layers and extensions.
//   2. Creates an instance and waits for the headset (HMD form factor) to appear.
//   3. Reports system properties, per-eye recommended resolution, refresh rates.
//   4. Creates a D3D12 session on the adapter the runtime requires.
//   5. Runs a real frame loop (xrWaitFrame/BeginFrame/EndFrame) submitting a stereo
//      projection layer: LEFT eye is cleared RED, RIGHT eye is cleared BLUE, with a
//      brightness pulse. If you see red in the left eye only and blue in the right
//      eye only, per-eye submission is working end to end.
//   6. Logs head pose, per-eye asymmetric FOV and measured IPD once per second.
//   7. Handles headset removal (session state changes / loss pending) and reconnects.
//
// Usage: rcvr_probe.exe [--detect-only] [--seconds N]
// Log:   rcvr_probe.log next to the executable.

#include "../common/xr_util.h"
#include "../common/log.h"
#include <vector>
#include <atomic>
#include <chrono>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "openxr_loader.lib")
#pragma comment(lib, "advapi32.lib")

using namespace rcvr;

static std::atomic<bool> g_quit{false};
static BOOL WINAPI CtrlHandler(DWORD) { g_quit = true; return TRUE; }

#define XR_CHECK(call)                                                        \
    do {                                                                      \
        XrResult _r = (call);                                                 \
        if (XR_FAILED(_r)) {                                                  \
            LOGE("%s failed: %s (%d)", #call, XrResultStr(_r), (int)_r);      \
            return _r;                                                        \
        }                                                                     \
    } while (0)

struct EyeSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0, height = 0;
    std::vector<XrSwapchainImageD3D12KHR> images;
};

struct Probe {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrSpace viewSpace = XR_NULL_HANDLE;
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    bool running = false;
    bool hasRefreshExt = false;

    std::vector<XrViewConfigurationView> configViews;
    EyeSwapchain eyes[2];
    DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;

    // D3D12
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    UINT rtvSize = 0;
    ID3D12Fence* fence = nullptr;
    UINT64 fenceValue = 0;
    HANDLE fenceEvent = nullptr;

    PFN_xrEnumerateDisplayRefreshRatesFB xrEnumerateDisplayRefreshRatesFB = nullptr;
    PFN_xrGetDisplayRefreshRateFB xrGetDisplayRefreshRateFB = nullptr;

    uint64_t framesSubmitted = 0;
    uint64_t framesRendered = 0;
};

// ---------------------------------------------------------------------------------------------
static void ReportRuntimeRegistry() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t buf[MAX_PATH]; DWORD sz = sizeof(buf);
        if (RegQueryValueExW(key, L"ActiveRuntime", nullptr, nullptr, (LPBYTE)buf, &sz) == ERROR_SUCCESS)
            LOGI("Registry ActiveRuntime: %ls", buf);
        else
            LOGW("Registry: no ActiveRuntime value. Set Meta Horizon Link as the active OpenXR runtime.");
        RegCloseKey(key);
    } else {
        LOGW("Registry: HKLM\\SOFTWARE\\Khronos\\OpenXR\\1 not found - no OpenXR runtime installed?");
    }
}

static XrResult CreateInstance(Probe& p) {
    uint32_t n = 0;
    xrEnumerateApiLayerProperties(0, &n, nullptr);
    std::vector<XrApiLayerProperties> layers(n, {XR_TYPE_API_LAYER_PROPERTIES});
    if (n) xrEnumerateApiLayerProperties(n, &n, layers.data());
    LOGI("API layers installed: %u", n);
    for (auto& l : layers) LOGI("  layer: %s", l.layerName);

    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr));
    std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data()));
    bool hasD3D12 = false;
    for (auto& e : exts) {
        if (!strcmp(e.extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME)) hasD3D12 = true;
        if (!strcmp(e.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) p.hasRefreshExt = true;
    }
    LOGI("Runtime extensions: %u (XR_KHR_D3D12_enable=%s, XR_FB_display_refresh_rate=%s)",
         n, hasD3D12 ? "yes" : "NO", p.hasRefreshExt ? "yes" : "no");
    if (!hasD3D12) { LOGE("Runtime does not support D3D12 - cannot continue."); return XR_ERROR_EXTENSION_NOT_PRESENT; }

    std::vector<const char*> enable = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
    if (p.hasRefreshExt) enable.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);

    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "RoadCraftVR Probe");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "RoadCraftVR");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;  // widest runtime compatibility
    ci.enabledExtensionCount = (uint32_t)enable.size();
    ci.enabledExtensionNames = enable.data();
    XR_CHECK(xrCreateInstance(&ci, &p.instance));

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    XR_CHECK(xrGetInstanceProperties(p.instance, &ip));
    LOGI("[OK] OpenXR instance created. Runtime: %s %u.%u.%u", ip.runtimeName,
         XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));

    if (p.hasRefreshExt) {
        xrGetInstanceProcAddr(p.instance, "xrEnumerateDisplayRefreshRatesFB", (PFN_xrVoidFunction*)&p.xrEnumerateDisplayRefreshRatesFB);
        xrGetInstanceProcAddr(p.instance, "xrGetDisplayRefreshRateFB", (PFN_xrVoidFunction*)&p.xrGetDisplayRefreshRateFB);
    }
    return XR_SUCCESS;
}

// Waits for the headset to be connected (Link / Air Link active).
static XrResult WaitForSystem(Probe& p, int timeoutSec) {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    auto start = std::chrono::steady_clock::now();
    bool warned = false;
    for (;;) {
        XrResult r = xrGetSystem(p.instance, &gi, &p.systemId);
        if (XR_SUCCEEDED(r)) break;
        if (r != XR_ERROR_FORM_FACTOR_UNAVAILABLE) { LOGE("xrGetSystem: %s", XrResultStr(r)); return r; }
        if (!warned) { LOGW("Headset not available (XR_ERROR_FORM_FACTOR_UNAVAILABLE). Connect Quest 3 via Link/Air Link... waiting"); warned = true; }
        if (g_quit || std::chrono::steady_clock::now() - start > std::chrono::seconds(timeoutSec)) return r;
        Sleep(1000);
    }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XR_CHECK(xrGetSystemProperties(p.instance, p.systemId, &sp));
    LOGI("[OK] Headset detected: \"%s\" vendor=0x%X maxLayers=%u orientationTracking=%d positionTracking=%d",
         sp.systemName, sp.vendorId, sp.graphicsProperties.maxLayerCount,
         sp.trackingProperties.orientationTracking, sp.trackingProperties.positionTracking);

    uint32_t n = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(p.instance, p.systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &n, nullptr));
    p.configViews.assign(n, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(p.instance, p.systemId, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, p.configViews.data()));
    for (uint32_t i = 0; i < n; ++i) {
        auto& v = p.configViews[i];
        LOGI("  Eye %u (%s): recommended %ux%u (max %ux%u), samples %u",
             i, i == 0 ? "left" : "right", v.recommendedImageRectWidth, v.recommendedImageRectHeight,
             v.maxImageRectWidth, v.maxImageRectHeight, v.recommendedSwapchainSampleCount);
    }
    return XR_SUCCESS;
}

static bool CreateD3D12(Probe& p) {
    PFN_xrGetD3D12GraphicsRequirementsKHR getReq = nullptr;
    xrGetInstanceProcAddr(p.instance, "xrGetD3D12GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getReq);
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    if (!getReq || XR_FAILED(getReq(p.instance, p.systemId, &req))) { LOGE("xrGetD3D12GraphicsRequirementsKHR failed"); return false; }

    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d; adapter->GetDesc1(&d);
        if (!memcmp(&d.AdapterLuid, &req.adapterLuid, sizeof(LUID))) {
            LOGI("  Runtime GPU: %ls (%llu MB VRAM), min feature level 0x%X", d.Description,
                 (unsigned long long)(d.DedicatedVideoMemory >> 20), req.minFeatureLevel);
            break;
        }
        adapter->Release(); adapter = nullptr;
    }
    factory->Release();
    if (!adapter) { LOGE("Adapter required by runtime not found"); return false; }

    HRESULT hr = D3D12CreateDevice(adapter, req.minFeatureLevel, IID_PPV_ARGS(&p.device));
    adapter->Release();
    if (FAILED(hr)) { LOGE("D3D12CreateDevice failed 0x%08X", hr); return false; }

    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(p.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&p.queue)))) return false;
    if (FAILED(p.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.alloc)))) return false;
    if (FAILED(p.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.alloc, nullptr, IID_PPV_ARGS(&p.list)))) return false;
    p.list->Close();
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    if (FAILED(p.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.rtvHeap)))) return false;
    p.rtvSize = p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (FAILED(p.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.fence)))) return false;
    p.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    LOGI("[OK] D3D12 device created for OpenXR");
    return true;
}

static XrResult CreateSession(Probe& p) {
    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = p.device;
    binding.queue = p.queue;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = p.systemId;
    XR_CHECK(xrCreateSession(p.instance, &sci, &p.session));
    LOGI("[OK] OpenXR session created");

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1.f;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;  // seated: origin = recenter point
    XR_CHECK(xrCreateReferenceSpace(p.session, &rs, &p.localSpace));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(p.session, &rs, &p.viewSpace));

    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(p.session, 0, &n, nullptr));
    std::vector<int64_t> formats(n);
    XR_CHECK(xrEnumerateSwapchainFormats(p.session, n, &n, formats.data()));
    for (int64_t pref : {(int64_t)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                         (int64_t)DXGI_FORMAT_R8G8B8A8_UNORM}) {
        for (int64_t f : formats) if (f == pref) { p.colorFormat = (DXGI_FORMAT)f; break; }
        if (p.colorFormat != DXGI_FORMAT_UNKNOWN) break;
    }
    if (p.colorFormat == DXGI_FORMAT_UNKNOWN) p.colorFormat = (DXGI_FORMAT)formats[0];
    LOGI("  Swapchain format: DXGI %d (%u formats offered)", (int)p.colorFormat, n);

    for (int e = 0; e < 2; ++e) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = p.colorFormat;
        ci.sampleCount = 1;
        ci.width = p.configViews[e].recommendedImageRectWidth;
        ci.height = p.configViews[e].recommendedImageRectHeight;
        ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        XR_CHECK(xrCreateSwapchain(p.session, &ci, &p.eyes[e].handle));
        p.eyes[e].width = ci.width; p.eyes[e].height = ci.height;
        uint32_t ic = 0;
        XR_CHECK(xrEnumerateSwapchainImages(p.eyes[e].handle, 0, &ic, nullptr));
        p.eyes[e].images.assign(ic, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        XR_CHECK(xrEnumerateSwapchainImages(p.eyes[e].handle, ic, &ic, (XrSwapchainImageBaseHeader*)p.eyes[e].images.data()));
        LOGI("  Eye %d swapchain %dx%d, %u images", e, ci.width, ci.height, ic);
    }

    if (p.xrEnumerateDisplayRefreshRatesFB) {
        uint32_t rc = 0;
        p.xrEnumerateDisplayRefreshRatesFB(p.session, 0, &rc, nullptr);
        std::vector<float> rates(rc);
        p.xrEnumerateDisplayRefreshRatesFB(p.session, rc, &rc, rates.data());
        std::string s; for (float r : rates) { char b[16]; snprintf(b, sizeof(b), "%.0f ", r); s += b; }
        float cur = 0; p.xrGetDisplayRefreshRateFB(p.session, &cur);
        LOGI("  Refresh rates supported: %s(current %.0f Hz)", s.c_str(), cur);
    }
    return XR_SUCCESS;
}

static void DestroySession(Probe& p) {
    for (auto& e : p.eyes) { if (e.handle) xrDestroySwapchain(e.handle); e = EyeSwapchain{}; }
    if (p.localSpace) xrDestroySpace(p.localSpace);
    if (p.viewSpace) xrDestroySpace(p.viewSpace);
    if (p.session) xrDestroySession(p.session);
    p.localSpace = p.viewSpace = XR_NULL_HANDLE;
    p.session = XR_NULL_HANDLE;
    p.running = false;
    p.state = XR_SESSION_STATE_UNKNOWN;
}

static void WaitGpu(Probe& p) {
    ++p.fenceValue;
    p.queue->Signal(p.fence, p.fenceValue);
    if (p.fence->GetCompletedValue() < p.fenceValue) {
        p.fence->SetEventOnCompletion(p.fenceValue, p.fenceEvent);
        WaitForSingleObject(p.fenceEvent, 1000);
    }
}

static void ClearEye(Probe& p, int eye, uint32_t imageIndex, const float color[4]) {
    ID3D12Resource* tex = p.eyes[eye].images[imageIndex].texture;
    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = p.colorFormat;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE h = p.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    p.device->CreateRenderTargetView(tex, &rtv, h);
    p.alloc->Reset();
    p.list->Reset(p.alloc, nullptr);
    // OpenXR D3D12 swapchain images are handed to the app in RENDER_TARGET state for color.
    p.list->ClearRenderTargetView(h, color, 0, nullptr);
    p.list->Close();
    ID3D12CommandList* lists[] = {p.list};
    p.queue->ExecuteCommandLists(1, lists);
    WaitGpu(p);  // simple & safe for a probe: reuse one allocator + one RTV slot
}

// Returns false when the session should be torn down (exit / loss).
static bool PollEvents(Probe& p, bool& exitRequested, bool& lossPending) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(p.instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto* sc = (XrEventDataSessionStateChanged*)&ev;
            LOGI("Session state: %s -> %s", XrSessionStateStr(p.state), XrSessionStateStr(sc->state));
            p.state = sc->state;
            if (p.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult r = xrBeginSession(p.session, &bi);
                LOGI("xrBeginSession: %s", XrResultStr(r));
                p.running = XR_SUCCEEDED(r);
            } else if (p.state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(p.session);
                p.running = false;
                LOGI("Session stopped (headset removed / Link app paused?)");
            } else if (p.state == XR_SESSION_STATE_EXITING) {
                exitRequested = true;
            } else if (p.state == XR_SESSION_STATE_LOSS_PENDING) {
                lossPending = true;
            } else if (p.state == XR_SESSION_STATE_FOCUSED) {
                LOGI("[OK] Session FOCUSED - frames should be visible in the headset now");
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            LOGW("Instance loss pending (runtime shutting down / Link disconnected)");
            lossPending = true;
            break;
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
            LOGI("Reference space change pending (user recentered)");
            break;
        case XR_TYPE_EVENT_DATA_EVENTS_LOST:
            LOGW("OpenXR events lost");
            break;
        default: break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return !(exitRequested || lossPending);
}

static void RenderFrame(Probe& p, double tSec, bool logNow) {
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(p.session, nullptr, &fs))) return;
    if (XR_FAILED(xrBeginFrame(p.session, nullptr))) return;

    XrCompositionLayerProjectionView projViews[2]{};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[1] = {(XrCompositionLayerBaseHeader*)&layer};
    uint32_t layerCount = 0;

    if (fs.shouldRender) {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = fs.predictedDisplayTime;
        li.space = p.localSpace;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t vc = 0;
        if (XR_SUCCEEDED(xrLocateViews(p.session, &li, &vs, 2, &vc, views)) &&
            (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
            float pulse = 0.55f + 0.45f * (float)std::sin(tSec * 2.0);
            for (int e = 0; e < 2; ++e) {
                uint32_t idx = 0;
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(p.eyes[e].handle, &ai, &idx);
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = XR_INFINITE_DURATION;
                xrWaitSwapchainImage(p.eyes[e].handle, &wi);
                float color[4] = {e == 0 ? pulse : 0.f, 0.f, e == 1 ? pulse : 0.f, 1.f};
                ClearEye(p, e, idx, color);
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(p.eyes[e].handle, &ri);

                projViews[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                projViews[e].pose = views[e].pose;
                projViews[e].fov = views[e].fov;
                projViews[e].subImage.swapchain = p.eyes[e].handle;
                projViews[e].subImage.imageRect = {{0, 0}, {p.eyes[e].width, p.eyes[e].height}};
            }
            layer.space = p.localSpace;
            layer.viewCount = 2;
            layer.views = projViews;
            layerCount = 1;
            ++p.framesRendered;

            if (logNow) {
                XrSpaceLocation hl{XR_TYPE_SPACE_LOCATION};
                xrLocateSpace(p.viewSpace, p.localSpace, fs.predictedDisplayTime, &hl);
                float y, pi, r; QuatToYPR(hl.pose.orientation, y, pi, r);
                LOGI("Head pos(m) %+.3f %+.3f %+.3f  yaw %+.1f pitch %+.1f roll %+.1f  posValid=%d | IPD %.1f mm",
                     hl.pose.position.x, hl.pose.position.y, hl.pose.position.z, y, pi, r,
                     (hl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ? 1 : 0,
                     Distance(views[0].pose.position, views[1].pose.position) * 1000.f);
                for (int e = 0; e < 2; ++e)
                    LOGI("  %s FOV L%.1f R%.1f U%.1f D%.1f deg (asymmetric)", e ? "Right" : "Left ",
                         RadToDeg(views[e].fov.angleLeft), RadToDeg(views[e].fov.angleRight),
                         RadToDeg(views[e].fov.angleUp), RadToDeg(views[e].fov.angleDown));
                LOGI("  predictedDisplayPeriod %.2f ms (%.1f Hz), frames submitted %llu, rendered %llu",
                     fs.predictedDisplayPeriod / 1e6, 1e9 / (double)fs.predictedDisplayPeriod,
                     (unsigned long long)p.framesSubmitted, (unsigned long long)p.framesRendered);
            }
        }
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    XrResult r = xrEndFrame(p.session, &ei);
    if (XR_FAILED(r)) LOGE("xrEndFrame: %s", XrResultStr(r));
    else ++p.framesSubmitted;
}

int wmain(int argc, wchar_t** argv) {
    bool detectOnly = false;
    int seconds = 60;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--detect-only")) detectOnly = true;
        else if (!wcscmp(argv[i], L"--seconds") && i + 1 < argc) seconds = _wtoi(argv[++i]);
    }
    wchar_t logPath[MAX_PATH];
    GetModuleFileNameW(nullptr, logPath, MAX_PATH);
    wcscpy_s(wcsrchr(logPath, L'\\') + 1, MAX_PATH - (wcsrchr(logPath, L'\\') + 1 - logPath), L"rcvr_probe.log");
    Log::Get().Open(logPath, true);
    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    LOGI("RoadCraft VR probe - Milestone 1 (OpenXR / Quest 3 detection)");
    ReportRuntimeRegistry();

    Probe p;
    if (XR_FAILED(CreateInstance(p))) { LOGE("RESULT: OpenXR runtime NOT usable."); return 2; }
    if (XR_FAILED(WaitForSystem(p, detectOnly ? 3 : 120))) {
        LOGE("RESULT: OpenXR OK, but headset NOT detected. Is Quest Link / Air Link active?");
        xrDestroyInstance(p.instance);
        return 3;
    }
    if (detectOnly) { LOGI("RESULT: OpenXR runtime OK, headset detected."); xrDestroyInstance(p.instance); return 0; }
    if (!CreateD3D12(p)) { LOGE("RESULT: D3D12 init failed"); return 4; }

    auto start = std::chrono::steady_clock::now();
    auto lastLog = start;
    int sessions = 0;
    while (!g_quit) {
        if (!p.session) {
            if (XR_FAILED(CreateSession(p))) { LOGE("Session creation failed; retrying in 2s"); DestroySession(p); Sleep(2000); continue; }
            ++sessions;
        }
        bool exitReq = false, loss = false;
        PollEvents(p, exitReq, loss);
        if (exitReq || loss) {
            LOGW("Tearing down session (%s)", exitReq ? "exiting" : "loss pending");
            WaitGpu(p);
            DestroySession(p);
            if (loss) {
                // Instance loss: recreate everything once the runtime is back.
                xrDestroyInstance(p.instance); p.instance = XR_NULL_HANDLE;
                while (!g_quit) {
                    Sleep(2000);
                    if (XR_SUCCEEDED(CreateInstance(p)) && XR_SUCCEEDED(WaitForSystem(p, 5))) break;
                    if (p.instance) { xrDestroyInstance(p.instance); p.instance = XR_NULL_HANDLE; }
                }
                continue;
            }
            if (exitReq) break;
        }
        auto now = std::chrono::steady_clock::now();
        if (now - start > std::chrono::seconds(seconds)) { LOGI("Time limit reached (%d s)", seconds); break; }
        if (p.running) {
            bool logNow = now - lastLog > std::chrono::seconds(1);
            if (logNow) lastLog = now;
            RenderFrame(p, std::chrono::duration<double>(now - start).count(), logNow);
        } else {
            Sleep(50);  // idle / headset off; keep polling events
        }
    }

    if (p.session) {
        if (p.running) xrRequestExitSession(p.session);
        WaitGpu(p);
        DestroySession(p);
    }
    if (p.instance) xrDestroyInstance(p.instance);
    LOGI("RESULT: sessions=%d framesSubmitted=%llu framesRendered=%llu - %s", sessions,
         (unsigned long long)p.framesSubmitted, (unsigned long long)p.framesRendered,
         p.framesRendered > 0 ? "stereo submission WORKING" : "no frames rendered (headset never focused)");
    return 0;
}
