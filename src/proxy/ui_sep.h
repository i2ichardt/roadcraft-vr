// UI separation: the 3D scene without UI goes to the eyes, the UI alone to a floating panel.
//
// RoadCraft hands NVIDIA Streamline a "HUD-less colour" buffer (sl buffer type 2) every frame: the final
// image just before the UI is drawn. At tag time (on the game's command list) it is copied into a private
// texture. At Present:
//   eyes  <- private HUD-less copy (no UI baked into the stereo image)
//   panel <- UI extracted by a compute shader: alpha from |final - HUD-less|, colour from the final image.
// Buffer type 23 (seen with frame generation; possibly UI colour+alpha) is captured too, for snapshots.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <cstdint>

namespace uisep {

// From the Streamline tag hook (game thread, while it records `cmd`). `state` = sl::Resource::state.
void OnTag(uint32_t type, void* native, uint32_t state, void* cmd);

// Private copy of the most recent HUD-less image (kept in D3D12_RESOURCE_STATE_COPY_SOURCE between command
// lists), or nullptr. `serial` increments with every captured frame.
ID3D12Resource* Scene(uint64_t* serial);

// Records into `cl`: extracts the UI from `backbuffer` (PRESENT state) and the HUD-less copy and writes it,
// with alpha, into `dst` (RENDER_TARGET state). Every resource is left in the state it came in.
bool RecordUi(ID3D12GraphicsCommandList* cl, ID3D12Resource* backbuffer, ID3D12Resource* dst);

// Writes PNGs of the backbuffer, HUD-less copy, type-23 copy and extracted UI into `dir` (blocks briefly).
void Snapshot(ID3D12CommandQueue* queue, ID3D12Resource* backbuffer, const wchar_t* dir);

// Writes PNGs of arbitrary 8-bit RGBA/BGRA textures (prefix_00.png ...), assumed in `state` (blocks briefly).
void SnapshotList(ID3D12CommandQueue* queue, ID3D12Resource* const* res, int n, D3D12_RESOURCE_STATES state, const wchar_t* dir, const wchar_t* prefix);

void SetThreshold(float t, float gain);

// Capture at tag time only while enabled (XR session running and UiSeparation=1).
void Enable(bool on);

} // namespace uisep
