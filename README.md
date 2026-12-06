# RoadCraft VR

**Play RoadCraft in VR: sit in the cab, look around with your head, and see the world in true 3D.**

An unofficial, free mod for the Steam version of RoadCraft, for Meta Quest headsets on a Windows PC (tested on a Quest 3 over Quest Link).

> **Beta, single-player only.** It works well enough to play, but it is a work in progress (see [Known issues](#known-issues)). It is not made or supported by Saber Interactive or Focus Entertainment.

---

## Contents
1. [What you need](#1-what-you-need)
2. [Set up your headset for PC VR](#2-set-up-your-headset-for-pc-vr-one-time)
3. [Download the mod](#3-download-the-mod)
4. [Install the mod](#4-install-the-mod)
5. [First time in VR](#5-first-time-in-vr)
6. [Best game settings for VR](#6-best-game-settings-for-vr)
7. [Controls](#7-controls)
8. [Changing mod settings](#8-changing-mod-settings)
9. [Uninstall](#9-uninstall-put-the-game-back-to-normal)
10. [Troubleshooting](#10-troubleshooting)
11. [Known issues](#known-issues)
12. [FAQ](#faq)
13. [For developers](#for-developers)

---

## 1. What you need

| | |
|---|---|
| **Game** | RoadCraft on **Steam** (Windows) |
| **Headset** | Meta Quest 3. Quest 2, 3S and Pro should also work, but are untested. |
| **Connection** | A Link cable (USB-C) or **Air Link** (Wi-Fi) |
| **PC** | Windows 10 or 11 and a graphics card that runs RoadCraft well. VR needs more power than a flat screen. |
| **Graphics card** | **NVIDIA RTX 40 or 50 series recommended.** The floating menu/HUD panel uses the game's DLSS Frame Generation option, which only these cards have. On other cards the mod still works, but the HUD is drawn inside the 3D view instead of on its own panel. Tested on an RTX 5060. |
| **App** | **Meta Horizon Link** on the PC (free, from meta.com) |

---

## 2. Set up your headset for PC VR (one time)

If you already play PC VR games on your Quest, skip to step 3.

1. Install **Meta Horizon Link** on your PC from Meta's website, and sign in.
2. Connect the headset:
   - **Cable:** plug the Link cable into the PC and the headset. In the headset, accept the "Enable Link" prompt.
   - **Air Link:** in the headset, open Quick Settings > **Link**, then pick your PC.
3. In the **Meta Horizon Link app on the PC**, go to **Settings > General** and set **OpenXR Runtime** to **Meta Horizon Link** (click "Set Meta Horizon Link as active").
   *This tells VR games to use your Quest. Without it, the mod can't find the headset.*
4. Test it: you should see the Link "home" environment in the headset.

---

## 3. Download the mod

1. Go to the **[Releases page](../../releases/latest)**.
2. Under **Assets**, click **`RoadCraftVR-v0.5.0.zip`** to download it.
3. Open your Downloads folder. **Right-click the zip > Extract All... > Extract.**
   *Important: do not run the installer from inside the zip. Extract it first.*

You now have a folder called `RoadCraftVR-v0.5.0` with `Install.bat`, `Uninstall.bat`, and a copy of this guide inside.

---

## 4. Install the mod

1. **Close RoadCraft** if it is running.
2. In the extracted folder, **double-click `Install.bat`**.
3. Windows may show a blue box: **"Windows protected your PC"**. This happens with any small program that isn't signed by a company. Click **More info**, then **Run anyway**.
4. A black window appears and finds your RoadCraft folder by itself. When it says **"RoadCraft VR is installed"** in green, press any key to close it.

**If it can't find the game:** it asks for the folder. In Steam, right-click **RoadCraft > Manage > Browse local files**. Click the address bar of the window that opens, copy the path, paste it into the black window (right-click pastes), and press Enter.

**If it says "access denied":** right-click `Install.bat` and choose **Run as administrator**.

**What the installer changes:** it only **adds** two things to the game folder (`root\bin\pc\dxgi.dll` and the `root\bin\pc\rcvr` folder). It does not change or replace any of the game's own files. If another mod already uses `dxgi.dll` (for example ReShade), it is backed up and put back when you uninstall.

---

## 5. First time in VR

1. Connect the headset with Link (step 2) and put it on. You should be in the Link home.
2. Start **RoadCraft from Steam on your PC** as usual (from the desktop, not inside the headset's library).
3. Menus and loading screens appear on a **big floating screen** in front of you. Use your mouse/keyboard or gamepad as normal.
4. Load a **single-player** save. Once you are driving, the view switches to **full 3D**: look around, lean, and look out of the windows.
5. Sit comfortably, look straight ahead, and press **F6** to centre yourself in the seat.
6. Seat too high, too low, or too far forward? Use the **numpad** keys to move it (see [Controls](#7-controls)). The mod remembers the position.

The game's menus and HUD (map, objectives, compass) float on a panel in front of you while you drive.

---

## 6. Best game settings for VR

In RoadCraft, open **Settings > Video**:

| Setting | Set to | Why |
|---|---|---|
| **Display Mode** | **Windowed** | Needed to choose the square VR resolutions below |
| **Display Resolution** | **1920 x 1920** (try **1440 x 1440** if it stutters) | A square picture matches the headset's lenses, so it's much sharper. The mod adds these sizes to the list. |
| **Details** | High enough that trees look full | At big resolutions the game can lower detail by itself; turning **Details** up fixes blocky, low-detail trees |
| **Frame Generation** | **ON (X2)** | Needed for the floating menu/HUD panel (RTX 40/50 only). The mod stops it from adding extra frames, which would look wrong in VR. |
| **Render Resolution** | Native or Quality | Sharpness vs. speed |
| **Motion blur** | **OFF** | Comfort |

**Notes:**
- With a square resolution, the game window is taller than most monitors. That's expected: the mouse still reaches everywhere, and the PC monitor shows a corrected view.
- Smoothness: the mod draws the left and right eyes on alternate frames, so each eye gets half the game's frame rate. Aim for at least 60 FPS in-game; lower the resolution or detail if it feels choppy.

---

## 7. Controls

The game's own controls work as normal. The mod adds these keyboard keys:

| Key | What it does |
|---|---|
| **F5** | 3D on/off. Off shows the normal flat game on the floating screen; handy for a break or a tricky menu. |
| **F6** | Recentre: look straight ahead and press it to put yourself back in the seat |
| **Insert** | Floating screen mode: automatic (default) > always on > always off |
| **Numpad 8 / 2** | Move the seat forward / back (1 cm per press; hold to repeat) |
| **Numpad 4 / 6** | Move the seat left / right |
| **Numpad 9 / 3** | Move the seat up / down |
| **Numpad 5** | Reset the seat position |
| **F8** | Save troubleshooting screenshots (large files, in `rcvr\logs`; delete them afterwards) |

Num Lock must be **on** for the numpad keys.

---

## 8. Changing mod settings

All settings are in one text file:

`...\steamapps\common\RoadCraft\root\bin\pc\rcvr\rcvr.ini`

1. **Close the game.**
2. Open the file with Notepad: right-click it > Open with > Notepad.
3. Change a number, save, and start the game again. Every setting has a short explanation above it.

Settings you might want:

| Setting | What it does |
|---|---|
| `HudWidth=3.0` | Size of the floating menu/HUD panel, in metres. Try 2.2 for smaller. |
| `HudDistance=2.5` | How far away the panel floats, in metres |
| `ScreenWidth=3.2`, `ScreenDistance=2.5` | Size and distance of the floating screen for menus and loading |
| `WorldScale=1.0` | If the world feels too big or too small (e.g. 0.9 or 1.1) |
| `PositionalTracking=1` | 0 = turning your head only, no leaning |
| `SwapEyes=0` | Set to 1 if the 3D looks "inside out" |
| `Enabled=1` | 0 = the mod switches itself off completely, without uninstalling |

If you break the file, run `Install.bat` again: it repairs the layout and keeps your values. To start fresh, uninstall and reinstall.

---

## 9. Uninstall (put the game back to normal)

1. **Close RoadCraft.**
2. In the extracted mod folder, **double-click `Uninstall.bat`**.
3. When it says **"RoadCraft VR removed"**, press any key.

This removes everything the mod added, and the game is back to exactly how it was. Optionally, in Steam: right-click **RoadCraft > Properties > Installed Files > Verify integrity of game files**.

Lost the mod folder? Download the zip again and run its `Uninstall.bat`, or delete `dxgi.dll` and the `rcvr` folder from `...\RoadCraft\root\bin\pc` yourself.

---

## 10. Troubleshooting

| Problem | Try this |
|---|---|
| **The headset shows only the Link home / black while the game runs** | Make sure Link is connected **before** starting the game. Check step 2.3 (OpenXR Runtime). Look at the log (below). |
| **The game looks flat on a floating screen while driving** | Press **F5** (3D may be switched off). Press **Insert** to cycle the screen mode back to automatic. |
| **I'm in the wrong place / the world is tilted** | Look straight ahead and press **F6**. |
| **Menus/HUD are inside the 3D view, not on their own panel** | Turn **Frame Generation ON** in the game's video settings (RTX 40/50 cards). |
| **Trees look blocky or low-detail** | Turn up the game's **Details** setting, or use 1440 x 1440. |
| **It stutters or feels laggy** | Use a smaller square resolution, lower Details or Render Resolution, and close other programs. For Air Link, use a 5 GHz/6 GHz router close to you, or a cable. |
| **The square resolutions are not in the list** | Set **Display Mode** to **Windowed** first. |
| **The game won't start / crashes** | Set `Enabled=0` in `rcvr.ini` to check whether it's the mod; uninstall if needed. |

**The log file:** `...\RoadCraft\root\bin\pc\rcvr\logs\rcvr.log` records what the mod did. If you report a problem, attach this file. It may contain your Windows user name in folder paths, so check it before sharing.

**Report a problem:** open an [issue](../../issues) with what you did, what happened, your headset and graphics card, and the log.

---

## Known issues

- **Shimmer in fast motion:** the eyes are drawn on alternate frames, so fast movement can look slightly shimmery. Drawing both eyes every frame is planned.
- **Some trees show a "wipe"** between low and high detail as you turn your head.
- **The menu/HUD panel is square** at square resolutions (taller than wide). That's how the game lays out its UI at that size; use `HudWidth` to make it smaller.
- **No motion controllers.** Use a gamepad, wheel, or keyboard and mouse.
- **Single-player only** (see FAQ).
- Only the Steam version is supported. A game update can break the mod until it is updated: if 3D stops working after a patch, check for a new release.

---

## FAQ

**Is it safe for my game and saves?**
The mod doesn't change any game file or touch your saves. Uninstalling puts the folder back exactly as it was.

**Can I use it in multiplayer?**
Not by default. It's made for single-player. If the game starts or joins a multiplayer session (lobby), the mod switches its VR changes off by itself, and the headset shows the normal flat game on the floating screen. It turns back on when you leave the session. It doesn't read or change any online or network data.

If you want VR in multiplayer anyway, set `MultiplayerGuard=0` in `rcvr.ini`. That is at your own risk: it hasn't been tested with other players, and VR shows a wider view than players on a flat screen get.

**Does it work with gamepads and steering wheels?**
Yes. Use whatever you normally play with.

**Can I turn it off without uninstalling?**
Press **F5** in-game for flat mode, or set `Enabled=0` in `rcvr.ini` to switch the mod off completely.

**Why does Windows warn about the installer?**
The scripts and DLL aren't signed with a paid certificate. The full source code is in this repository, and the release is built from it.

---

## For developers

- **Build:** clone with `git clone --recursive` (MinHook is a submodule). Install Visual Studio 2022 (C++ workload), then run `powershell -ExecutionPolicy Bypass -File build.ps1`. The output goes to `build\`. Package a release with `tools\make_release.ps1 -Version vX.Y.Z`.
- **How it works:**
  - A `dxgi.dll` proxy loads in the game and hooks DXGI Present and a few game functions (MinHook).
  - It runs an OpenXR session on the game's own D3D12 device.
  - Each frame it renders the game's camera for one eye, alternating eyes, with the eye's head pose and frustum.
  - The HUD comes from the game's Streamline HUD-less buffers.
- **Technical notes:** `docs/PHASE1_FEASIBILITY.md`, in detail.
- **Bench tests without the game:** `tools\test_proxy.ps1 -XrBench` and `-Overlay`.
- **Third-party:** [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-Clause) and the [OpenXR loader](https://github.com/KhronosGroup/OpenXR-SDK) (Apache 2.0). Their licences are in `third_party/` and in the release's `licenses` folder.

## Licence

MIT (see `LICENSE`). RoadCraft is a trademark of its owners; this project is not affiliated with or endorsed by them.
