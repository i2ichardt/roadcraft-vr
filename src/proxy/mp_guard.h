// Multiplayer guard. RoadCraft's multiplayer runs through Epic Online Services lobbies (EOS_Lobby_*); the game
// has no anti-cheat. The guard watches only whether the game creates, joins or leaves a lobby: it notes the call
// and passes it on unchanged (no arguments, results or network data are read or altered). While a lobby is
// active the mod stops changing the game: no camera writes, no culling change, flat game on the headset's
// virtual screen, and the stereo toggle key is ignored. It lifts when the game leaves the lobby.
#pragma once
#include <windows.h>

namespace mpguard {
void Init(const wchar_t* iniPath);  // MinHook must be initialised; reads [VR] MultiplayerGuard (default 1)
void Poll();                         // from Present: hooks EOS once its DLL is loaded
bool Blocked();                      // true while a multiplayer lobby is active
}
