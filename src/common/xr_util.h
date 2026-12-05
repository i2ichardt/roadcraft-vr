// Shared OpenXR helpers for the RoadCraft VR probe and the in-game module.
#pragma once
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include <windows.h>
#include <unknwn.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_reflection.h>
#include <cmath>
#include <cstdio>
#include <string>

namespace rcvr {

inline const char* XrResultStr(XrResult r) {
    switch (r) {
#define RCVR_RESULT_CASE(name, val) case name: return #name;
        XR_LIST_ENUM_XrResult(RCVR_RESULT_CASE)
#undef RCVR_RESULT_CASE
    default: return "XR_UNKNOWN_RESULT";
    }
}

inline const char* XrSessionStateStr(XrSessionState s) {
    switch (s) {
#define RCVR_STATE_CASE(name, val) case name: return #name;
        XR_LIST_ENUM_XrSessionState(RCVR_STATE_CASE)
#undef RCVR_STATE_CASE
    default: return "XR_SESSION_STATE_UNKNOWN";
    }
}

inline float RadToDeg(float r) { return r * 57.29577951308232f; }

// Distance between two XrVector3f (used for IPD diagnostics).
inline float Distance(const XrVector3f& a, const XrVector3f& b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Quaternion -> yaw/pitch/roll in degrees, OpenXR convention
// (right-handed, +Y up, -Z forward). Yaw about Y, pitch about X, roll about Z.
inline void QuatToYPR(const XrQuaternionf& q, float& yaw, float& pitch, float& roll) {
    float sinp = 2.f * (q.w * q.x - q.y * q.z);
    sinp = sinp > 1.f ? 1.f : (sinp < -1.f ? -1.f : sinp);
    pitch = RadToDeg(std::asin(sinp));
    yaw = RadToDeg(std::atan2(2.f * (q.w * q.y + q.x * q.z), 1.f - 2.f * (q.x * q.x + q.y * q.y)));
    roll = RadToDeg(std::atan2(2.f * (q.w * q.z + q.x * q.y), 1.f - 2.f * (q.x * q.x + q.z * q.z)));
}

} // namespace rcvr
