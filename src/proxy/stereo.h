// Milestone 3+: in-process OpenXR + alternate-eye stereo (AER) for RoadCraft.
//
// Each game frame renders ONE eye. The eye pose is injected at the source of the engine's
// camera (RenderView derive, exe+0x1FA8060) so every derived matrix, TAA history and jitter stay
// consistent; the per-eye asymmetric frustum is written into the projection builder
// (exe+0x23BDD10). At Present the backbuffer is copied into that eye's OpenXR swapchain and both
// eyes are submitted, each with the exact pose it was rendered with (the runtime reprojects the
// older eye).
#pragma once
#include <windows.h>
#include <dxgi1_4.h>
#include <d3d12.h>

namespace stereo {

// Reads [VR] settings, loads rcvr\openxr_loader.dll and installs the camera hooks.
// MinHook must be initialised. Returns false (and leaves the game untouched) on any mismatch.
bool Init(const wchar_t* iniPath, const wchar_t* rcvrDir);

// Called from the Present hook (before the real Present) for the game's main swap chain.
void OnPresent(IDXGISwapChain* sc, ID3D12CommandQueue* queue, HWND hwnd);

// Called by the UploadView observation hook (render thread) for every RenderView upload.
void OnUploadView(void* rv);

// Called by the frame-views copy hook (exe+0x1FA9B50) once the frame's views are assembled.
void OnFrameViewsCopied();

} // namespace stereo
