// Read-only Streamline tag probe (see sl_probe.cpp). MinHook must be initialised.
#pragma once
#include <windows.h>

namespace slprobe {
void Start(bool forceFrameGenOff);
}
