// Camera discovery tooling (Milestone 3 groundwork). Observation only, except the opt-in nudge test
// (F7), which offsets the main RenderView in the renderer's per-frame copy while toggled on.
#pragma once
#include <windows.h>

namespace camfind {

// Installs the optional SetFov observation hook (MinHook must already be initialised).
void Init(const wchar_t* iniPath);

// Called from the Present hook on the game's swap chain (render thread).
// Polls the scan hotkey (F9 by default) when the game window is in the foreground.
void OnFrame(HWND gameWindow, UINT backbufferWidth, UINT backbufferHeight);

// Stereo: raise every game camera FOV to at least `fovDeg` (0 = off, restores the game's values).
// Call on the game thread.
void SetFovOverride(float fovDeg, float mainFovDeg = 0.f);

// The camera objects (SetFov `this`) currently treated as the main view, most recently used first.
int MainCameraObjects(void** out, int max);

} // namespace camfind
