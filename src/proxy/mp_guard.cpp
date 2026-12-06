// Multiplayer guard. See mp_guard.h.
#include "mp_guard.h"
#include "../common/log.h"
#include <MinHook.h>
#include <atomic>

using namespace rcvr;

namespace mpguard {

static bool g_wanted = false, g_hooked = false, g_gaveUp = false;
static std::atomic<bool> g_blocked{false};
static DWORD g_nextTry = 0;

// EOS_Lobby_CreateLobby / JoinLobby / LeaveLobby: void (EOS_HLobby, const Options*, void* clientData, callback)
using PFN_LobbyCall = void(__cdecl*)(void*, const void*, void*, void*);
static PFN_LobbyCall o_Create = nullptr, o_Join = nullptr, o_Leave = nullptr;

static void Block(const char* why) {
    if (!g_blocked.exchange(true))
        LOGW("MULTIPLAYER GUARD: the game %s a multiplayer lobby - VR camera changes are OFF (flat game on the virtual screen) until it leaves", why);
}
static void __cdecl Hook_Create(void* h, const void* o, void* cd, void* cb) { Block("is creating"); o_Create(h, o, cd, cb); }
static void __cdecl Hook_Join(void* h, const void* o, void* cd, void* cb) { Block("is joining"); o_Join(h, o, cd, cb); }
static void __cdecl Hook_Leave(void* h, const void* o, void* cd, void* cb) {
    if (g_blocked.exchange(false)) LOGI("Multiplayer guard: the game is leaving its lobby - VR camera changes allowed again");
    o_Leave(h, o, cd, cb);
}

static bool HookOne(HMODULE m, const char* name, void* detour, void** orig) {
    void* f = (void*)GetProcAddress(m, name);
    MH_STATUS s = f ? MH_CreateHook(f, detour, orig) : MH_ERROR_FUNCTION_NOT_FOUND;
    if (s == MH_OK) s = MH_EnableHook(f);
    if (s != MH_OK) LOGW("Multiplayer guard: %s not hooked (%s)", name, MH_StatusToString(s));
    return s == MH_OK;
}

static void TryHook() {
    HMODULE m = GetModuleHandleW(L"EOSSDK-Win64-Shipping.dll");
    if (!m) return;
    bool ok = HookOne(m, "EOS_Lobby_CreateLobby", (void*)&Hook_Create, (void**)&o_Create);
    ok = HookOne(m, "EOS_Lobby_JoinLobby", (void*)&Hook_Join, (void**)&o_Join) && ok;
    ok = HookOne(m, "EOS_Lobby_LeaveLobby", (void*)&Hook_Leave, (void**)&o_Leave) && ok;
    g_hooked = true;
    if (ok) LOGI("[OK] Multiplayer guard active (watches EOS lobby create/join/leave; calls pass through unchanged)");
    else { g_blocked = true; LOGW("MULTIPLAYER GUARD: could not watch EOS lobbies - VR camera changes stay OFF to be safe (set MultiplayerGuard=0 to override)"); }
}

void Init(const wchar_t* ini) {
    g_wanted = GetPrivateProfileIntW(L"VR", L"MultiplayerGuard", 1, ini) != 0;
    if (!g_wanted) { LOGW("Multiplayer guard switched off in rcvr.ini (MultiplayerGuard=0) - VR stays on in multiplayer lobbies (untested, at your own risk)"); return; }
    TryHook();
}

void Poll() {
    if (!g_wanted || g_hooked || g_gaveUp) return;
    DWORD now = GetTickCount();
    if ((int)(now - g_nextTry) < 0) return;
    g_nextTry = now + 2000;
    TryHook();
    static DWORD first = now;
    if (!g_hooked && now - first > 120000) {  // EOS never loaded: nothing can start a lobby
        g_gaveUp = true;
        LOGI("Multiplayer guard: EOS not loaded after 2 minutes - no multiplayer possible in this session");
    }
}

bool Blocked() { return g_blocked.load(); }

}  // namespace mpguard
