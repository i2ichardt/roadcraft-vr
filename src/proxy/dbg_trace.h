// Diagnostic: which game code reads the main camera object between the main derive and CopyFrameViews.
// Hardware data breakpoints (debug registers) are armed on all game threads for a few seconds on a hotkey;
// a vectored exception handler records each access (RIP, thread, frame phase, return addresses) and the
// summary goes to rcvr.log plus a CSV. Read-only: nothing in the game is modified.
#pragma once
#include <windows.h>

namespace dbgtrace {
// Arms breakpoints on cd+0x40 (view row 0), cd+0x70 (view translation), cd+0x00 (world row 0), cd+0x2D0 (FOV).
void Start(const char* cd, DWORD ms, const wchar_t* dir);
// Same, on up to 4 arbitrary 8-byte aligned addresses with short names (unused slots: 0).
void StartAddrs(const uintptr_t addr[4], const char* const names[4], DWORD ms, const wchar_t* dir);
bool Active();
// Frame phase markers (cheap; only counted while a trace is running).
void OnDeriveEnter();
void OnDeriveExit();
void OnFrameCopy();
}
