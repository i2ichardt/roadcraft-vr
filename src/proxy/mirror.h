// Corrected PC monitor view. While stereo runs, the game renders each frame with the headset eye's
// frustum (about 108 x 110 degrees) into its window, which looks stretched on the monitor and alternates
// between the eyes. After the eye image has been copied to the headset, this redraws the backbuffer with
// an undistorted crop of the left eye only (kept between frames), fitted to the part of the window that is
// visible on the monitor. The headset never sees this image.
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>

namespace mirror {
struct Fov { float l, r, u, d; };  // tangents: left (<0), right, up, down (<0)
// keepEye: copy this backbuffer as the new monitor image (left-eye frame); fov is that frame's frustum.
// dst: the rectangle of the backbuffer (pixels) to draw into; dstAspect: its width/height on the monitor.
// Records into cl; the backbuffer is in PRESENT state before and after. Returns false if nothing was drawn.
bool Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, bool keepEye, const Fov& fov,
            const D3D12_RECT& dst, float dstAspect);
// The whole current image scaled into dst (black around it). For menus when the window is larger than
// the monitor, so the PC view matches the remapped mouse.
bool RecordFull(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, const D3D12_RECT& dst);
}
