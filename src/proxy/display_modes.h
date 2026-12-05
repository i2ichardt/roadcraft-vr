// Extra (square) game resolutions for VR. The headset eye is nearly square (about 108 x 110 degrees), so a
// 16:9 game image keeps only about half the vertical detail. This adds square modes to the display-mode list
// the game enumerates (EnumDisplaySettingsW), so its own Display Resolution menu offers them in Windowed mode
// and it renders at that size. Nothing changes on the real monitor: switching the display into one of these
// modes is refused, and the game window may grow taller than the monitor.
#pragma once
#include <windows.h>

namespace dispmodes {
// Installs the user32 hooks (MinHook must be initialised). Reads [VR] ExtraResolutions (default 1).
void Init(const wchar_t* iniPath);
// The game's window (from its swap chain): lets it be sized beyond the monitor.
void OnGameWindow(HWND hwnd);
// When the game window is larger than the monitor: the whole client area is shown (and the mouse mapped)
// uniformly scaled by s with its top-left at (left, top) in screen pixels. False when the window fits.
struct Fit { float s, left, top; long originX, originY, clientW, clientH; };  // origin: real screen pos of client (0,0)
bool GetFit(HWND hwnd, Fit& f);
// The unremapped conversions (for the mod's own use).
BOOL RealClientToScreen(HWND h, POINT* p);
BOOL RealScreenToClient(HWND h, POINT* p);
}
