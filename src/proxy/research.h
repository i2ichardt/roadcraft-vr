// Read-only research logger: writes the game's per-frame view list, PIP cameras and a few settings to
// rcvr\logs\research.log. Changes nothing in the game. Enabled with [Research] Enabled=1.
#pragma once
#include <windows.h>
#include <d3d12.h>

namespace research {
void Init(const wchar_t* iniPath, const wchar_t* logPath);
// Game thread, right before the game copies its view list to the renderer (src = the list).
void OnFrameViews(const void* list);
// Present thread: key polling.
void OnFrame();
bool Enabled();
// PIP experiment: present thread, installs the render-target-view hook once (only with PipTestKey set).
void OnQueue(ID3D12CommandQueue* q);
// Render targets created in the seconds after the PIP was switched on (8-bit colour formats only).
// The pointers stay valid until the PIP is switched off; no extra reference for the caller.
int PipCandidates(void** out, int max);
// True while the PIP experiment switch is on (and its render target was found), for PIP stereo.
bool PipOn();
ID3D12Resource* PipTarget();
}
