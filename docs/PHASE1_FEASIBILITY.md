# RoadCraft VR: Phase 1 feasibility report

Date: 2026-12-03. Every finding below comes from inspecting the installed game at
`C:\Program Files (x86)\Steam\steamapps\common\RoadCraft` unless marked as an outside source.
The tools that produced them are in `tools/`.

## 1. What is actually installed

| Item | Finding |
|---|---|
| Launch chain | Steam starts `root\bin\pc\Roadcraft.exe`, a 1.3 MB launcher. `Roadcraft.ini` points it at **`Roadcraft - Retail.exe`** (91 MB), which is the real game. |
| Graphics API | **Direct3D 12, confirmed.** The exe statically imports only `dxgi.dll!CreateDXGIFactory1`. It loads `d3d12.dll` at runtime and calls `D3D12CreateDevice` (code at RVA `0x2240f55` and `0x2b5f292`). The D3D12 Agility SDK ships with the game (`bin\pc\D3D12\D3D12Core.dll`). The game also links D3D12MA, AMD's D3D12 memory allocator (found through its type information). |
| Upscalers / Streamline | NVIDIA Streamline (`sl.interposer.dll`, DLSS, DLSS-G frame generation, Reflex), AMD FidelityFX/FSR (`amd_fidelityfx_dx12.dll`), Intel XeSS (`libxess.dll`). The game loads `sl.interposer.dll` itself, and the interposer wraps DXGI and D3D12. |
| Other modules | Havok physics, Bink video, EOS SDK (crossplay / co-op), Steam API, NVIDIA Aftermath, `NGFX_Injection.dll` (Nsight). |
| Mod Editor | `Roadcraft ModEditor.exe` and `tools\bin\ModEditor\IntegrationStudio.exe` handle maps and assets. They give no access to the render pipeline or the camera code. |
| User config | `%LOCALAPPDATA%\Saber\RoadCraftGame\storage\...\*.cfg` files are `SSF1` containers: an MD5 header plus a zlib payload. They can't be hand-edited safely, and the mod does not touch them. |

## 2. Protections (question 7)

| Check | Result |
|---|---|
| Steam DRM | **Yes: SteamStub.** The exe has a `.bind` section holding its entry point. It unwraps itself in memory at startup. |
| Code encryption on disk | **No.** `.text` entropy is 6.64, which is normal for compiled x64 code (encrypted code sits near 8.0). Code-to-string references resolve cleanly, so static analysis of the shipping exe works. |
| Denuvo / VMProtect | No sign of either: no oversized high-entropy sections, no known section names. |
| Anti-cheat | **None found.** No EasyAntiCheat, BattlEye or similar files or strings. |
| Anti-debug | A plain `IsDebuggerPresent` import and TLS callbacks, both ordinary. |
| Multiplayer | Co-op runs through EOS. The mod must be used only in single-player/offline sessions. See section 8. |

**Conclusion:** nothing here blocks an in-process mod. The mod never patches the exe on disk. Everything happens in memory after SteamStub has unwrapped it.

## 3. Answers to the seven questions

**Q1. Can the game be intercepted with a D3D12 rendering hook? Yes, and it's bench-proven.**
`build\dxgi.dll` is a proxy that `Roadcraft - Retail.exe` will load from its own folder (`dxgi.dll` is an ordinary import, not on the Windows KnownDLLs list). It patches the function tables that DXGI shares across every swap chain. That catches every Present, including when Streamline loads the System32 DXGI by full path. I tested it against a stand-in D3D12 app (`tools\test_proxy.ps1`): the hooks installed, the D3D12 swap chain was seen at creation, and Present was intercepted with the image untouched. It has **not yet run inside RoadCraft.** That is the next test (Milestone 2).

**Q2. Can the camera matrices be found and modified? Very likely: the code is there and readable.**
The exe contains the engine's own camera system names and their code references:
- `gsCOCKPIT_CAMERA_CONTROLLER`, `RbCockpitCameraController`, `RbCockpitCameraParams`, `RbCockpitCameraFollowParams`, `RbCockpitCameraFollowTurnParams`, `RbCockpitCameraRearViewParams`. Error string referenced at RVA `0x9f1a96`.
- `gsVEHICLE_CAMERA_CONTROLLER`, `gsTPS_CAMERA_CONTROLLER` (third person), `gs/camera_controller`.
- The camera FOV setter: `"Invalid fov passed to camera: %.4f"` is referenced from 4 places in 2 functions (RVA `0x1307a63`, `0x1307aee`, `0x1309074`, `0x13090ff`).
- `Video.CamBaseFovHorizontalDeg` (console variable, RVA `0x188304` and `0x21fa8d3`), `GAME_CONFIG.fov` (`0x1004417`), `COMMON_CAMERA_NEAR_FAR_Z` (`0x2324eef`).
- Camera shake components (`ecgsCOMPONENT_CAMERA_SHAKE_*`). These must be suppressed in VR.

Saber's own classes ship without C++ type information (only Havok and D3D12MA have it), so camera objects can't be found by type name. They are found instead by (a) static analysis from the code references above, and (b) a runtime memory scan that correlates camera movement with in-memory position/rotation values.

**Q3. Can the existing pipeline produce separate eye views? Not natively.** No engine stereo path was found. The "stereo" strings belong to audio (`Auro_222_Stereo`, `Video.Stereo3D` belongs to the Bink/video subsystem). Stereo has to come from driving the camera.

**Q4. Can the engine be made to render twice with different cameras?** Possible but the hardest option. It needs the frame/render-submit function located and called twice per simulation tick, with all per-frame state (GPU fences, temporal history, CPU-side buffers) duplicated. Feasibility gets decided after the camera hook works.

**Q5. Alternative stereo techniques**, best first:

| Technique | True stereo? | Cost | Main limitation |
|---|---|---|---|
| **A. Alternate Eye Rendering (AER):** each game frame renders one eye; the camera alternates left/right with full HMD pose and per-eye asymmetric projection. | **Yes.** Real geometry from each eye position. | 1× render per frame; each eye updates at half rate. | Needs game FPS of about 2× the per-eye rate (90 FPS → 45 Hz per eye, with Meta ASW/reprojection filling in). Temporal effects (TAA, DLSS, FSR, motion blur) mix the eyes' histories and must be turned off or kept per eye. This is the approach used by the well-known "R.E.A.L." DX12 VR mods. |
| B. Synchronized sequential (Q4): both eyes rendered in the same sim tick. | Yes | 2× GPU per tick | Needs deep engine hooks. |
| C. Single-pass stereo (D3D12 ViewInstancing). | Yes | Most efficient | Would mean rewriting the game's shaders. Not practical for a closed engine. |
| D. Depth-buffer reprojection (one view plus depth warped to a second eye). | **No.** Synthetic, with disocclusion holes. | Cheap | You've ruled this out as the final product. Kept only as a diagnostic or fallback. |

**Recommended path:** A first. It is the fastest way to genuine stereo and needs only the camera hook. B follows if the engine cooperates.

**Q6. OpenXR API layer, graphics hook, or game DLL?** A **game-specific DLL with a graphics hook** (`dxgi.dll` proxy), running OpenXR **in-process** on the game's own D3D12 device and queue (`XR_KHR_D3D12_enable`). An OpenXR API layer doesn't fit, because the game never calls OpenXR. An out-of-process compositor would add latency and a cross-process texture copy.

**Q7. Protections:** see section 2. None block the work.

## 4. Outside research

- No existing RoadCraft or SnowRunner VR mod or reverse-engineering work turned up. Players have asked Saber for PCVR. Sources: [Steam discussion](https://steamcommunity.com/app/2104890/discussions/0/600771833432663208), [SnowRunner thread](https://steamcommunity.com/app/1465360/discussions/0/4297067919520608551).
- RoadCraft runs on a customised Swarm engine (Saber devblog, [Focus community](https://community.focus-entmt.com/focus-entertainment/roadcraft/blogs/195-roadcraft-devblog-building-the-engine?page=1)).
- Reference implementations for the techniques: [praydog/UEVR](https://github.com/praydog/UEVR) (Unreal only, but its AFR and synchronized-sequential modes are the model for A and B), [elliotttate/vrframework](https://awesome.ecosyste.ms/projects/github.com%2Felliotttate%2Fvrframework) (D3D11/12 hook plus OpenXR, derived from REFramework), [VRto3D](https://github.com/oneup03/VRto3D).

## 5. Environment verified on this PC

- OpenXR active runtime: `C:\Program Files\Meta Horizon\Support\oculus-runtime\oculus_openxr_64.json`. **Runtime "Oculus 1.208.0"** creates an instance and supports `XR_KHR_D3D12_enable` and `XR_FB_display_refresh_rate` (36 extensions, no API layers installed).
- The headset was **not connected** during the test (`XR_ERROR_FORM_FACTOR_UNAVAILABLE`). Run `build\rcvr_probe.exe` with Link active to finish Milestone 1.
- Toolchain: Visual Studio 2026 / MSVC 14.51, Python 3.15. OpenXR headers 1.1.54 and the loader come from local copies (Rust crate cache and UE 5.8). Nothing was downloaded.

## 6. Architecture

```
Roadcraft - Retail.exe
 ├─ dxgi.dll (ours, proxy → System32\dxgi.dll)
 │   ├─ DXGI vtable hooks: CreateSwapChain*, Present/Present1, ResizeBuffers*
 │   ├─ [next] camera hook: per-frame override of view position/orientation and projection
 │   │        view = vehicle/world camera × calibrated seat offset × HMD pose × eye offset
 │   ├─ [next] OpenXR session on the game's D3D12 device/queue
 │   │        AER: frame N → left-eye swapchain, frame N+1 → right; xrEndFrame each pair
 │   └─ [later] HUD capture → quad layer; vehicle profiles; settings
 └─ rcvr\rcvr.ini, rcvr\logs\rcvr.log
```

Coordinate conversion: OpenXR is right-handed, +Y up, −Z forward, in metres. The game's convention gets measured once the camera is found, and the mapping lives in one function. Head pose is always applied as an *absolute* offset from the recentred origin (`XR_REFERENCE_SPACE_TYPE_LOCAL`) every frame, never added up over time, so drift can't build up.

## 7. Risks and honest limits

1. **Frame rate.** AER at 90 Hz needs about 90 game FPS at per-eye resolution. Quest 3 per-eye resolution is high, so expect render scale below 100% and Quest refresh at 72 or 80 Hz. Nothing gets promised until it's measured.
2. **Temporal effects.** TAA, DLSS, FSR, XeSS and motion blur will ghost or shimmer between eyes under AER. DLSS frame generation must be off. Plan: force a non-temporal AA path, or give each eye its own history.
3. **HUD.** The HUD is probably drawn straight into the back buffer after the 3D scene. Splitting it out means finding the UI pass. Until then it shows up in both eyes at screen depth.
4. **Engine updates.** RVAs change with each patch. The mod will locate functions by byte-pattern scanning, not fixed addresses, and will turn itself off (passthrough) if patterns aren't found.
5. **Camera ownership.** Cockpit, third-person and free cameras are separate controllers, so each needs its own override rule (Phases 5 and 6).

## 8. Safety rules built into the mod

- It never modifies or overwrites any game file. Install only *adds* `bin\pc\dxgi.dll` and `bin\pc\rcvr\`. An existing third-party `dxgi.dll` is backed up first. `uninstall.ps1` restores the stock state.
- It activates only inside `Roadcraft - Retail.exe` (the Mod Editor shares the folder), and only if `rcvr\rcvr.ini` has `Enabled=1`.
- It does not read or alter network traffic, EOS data or anti-cheat (the game has none). Single-player only.
- **Multiplayer guard** (`mp_guard.cpp`, `MultiplayerGuard=1`): it notes when the game calls EOS_Lobby_CreateLobby, JoinLobby or LeaveLobby and passes each call through unchanged. While a lobby is active, the mod makes no camera writes and no culling change, shows the flat game on the virtual screen, and ignores F5. If the EOS lobby functions cannot be watched, VR camera changes stay off.
- `install.ps1` and `uninstall.ps1` refuse to run while the game is running. Reinstalling backs up `rcvr.ini` and keeps the user's values. Uninstall removes only what install added and restores a backed-up third-party `dxgi.dll` (verified on a scratch game folder).

## 9. Milestone status

| # | Milestone | Status |
|---|---|---|
| 1 | OpenXR detects Quest 3 | **DONE (2026-12-03).** User confirmed red in the left eye only and blue in the right eye only. Log: 6DOF pose valid, IPD 61.7 mm, per-eye asymmetric FOV L−54/R40, U44/D−55 degrees (mirrored for the right eye), 72 Hz, about 4000 frames submitted. |
| 2 | Game intercepted without crashing | **DONE (2026-12-03), with hook v3.** About 8,900 frames intercepted over a 3.5-minute session that loaded a save; the game ran normally. See "Milestone 2 log" below. |
| 3 | Genuine stereo image | **DONE (2026-12-03).** Alternate-eye stereo in the cockpit and third person (section 12). |
| 4 | Rotation and 6DOF head tracking | **DONE (2026-12-03).** |
| 4b | VR menus/HUD | **DONE (2026-12-04).** Floating UI panel from the Streamline UI buffers, virtual screen for loading, waypoints projected with the seat view, tilt/side culling fixed across inside/outside view switches (sections 13–13.17). |
| 4c | Image sharpness | **DONE (2026-12-05).** Square VR resolutions, undistorted monitor view, mouse remap (13.19–13.21). |
| 4d | Cleanup and safety | **DONE (2026-12-05).** Multiplayer guard, test keys off, quieter logs, tidy ini, verified install/uninstall, user guide (13.22). |
| 5–8 | Vehicle profiles, external cams, performance, packaging | Not started. Parked: side-tree detail crossfade (13.18). |

## 10. Milestone 2 log (in-game, 2026-12-03)

### How the hook evolved
| Version | Method | Result in RoadCraft |
|---|---|---|
| v1 | Patched entries in DXGI's shared function tables (Present, ResizeBuffers) | **Froze** while loading: an endless `ResizeBuffers` loop (about 9 million calls). |
| v2 | Function-table patching of Present only, with a re-entry guard | **Crashed** at a black screen: a stack overflow in `ntdll`. |
| v3 | **MinHook inline hooks** on DXGI's function entry points | **Works.** |

Root cause: the **Steam overlay** (`gameoverlayrenderer64.dll`) inline-hooks the same DXGI functions and then calls back through the function table. Function-table patching plus that inline patch forms a cycle. Inline hooks chain correctly instead. The bench test (`tools\test_proxy.ps1 -Overlay`) reproduces that call pattern with a fake overlay.

### What the game does (observed)
- **The swap chain is created by `sl.dlss_g.dll`** (NVIDIA Streamline frame-generation plugin), and **presented by `sl.common.dll`**. Streamline owns presentation, so VR presentation must coexist with it. DLSS frame generation should be off in VR, because generated frames would blend the two eyes.
- The swap chain is 1920×1080 `R8G8B8A8_UNORM` (SDR), 4 buffers, flip-discard, flags `0x840` (ALLOW_TEARING plus FRAME_LATENCY_WAITABLE_OBJECT), windowed or borderless.
- The Epic overlay (`EOSOVH-Win64-Shipping.dll`) creates its own non-D3D12 swap chain. The hook ignores it.
- **ViewInstancingTier = 3** on this GPU. Single-pass stereo is supported by the hardware (it would still need shader work).
- Frame rate at 1080p desktop: about 60–87 FPS in gameplay, typically 75–85, about 20–37 FPS while loading. A stretch at about 3 FPS (19:32:37–19:33:40) matches the game throttling while in the background. **Unknown yet:** whether these counts include DLSS-generated frames.

### Implication for alternate-eye rendering
At about 80 FPS at 1080p, alternate-eye rendering at Quest per-eye resolution would land well under 45 Hz per eye without lowering render scale. Plan: start at Quest 72 Hz (36 Hz per eye, with reprojection) and a reduced render scale, measure, then tune.

## 11. Camera map (Milestone 3 groundwork, 2026-12-03)

Found with the in-game camera finder: projection scan, watch phase, then hardware write-watch. Logs are in `docs/logs_scan*_rcvr.log`.

| Item | Location (exe RVA / object offset) | Evidence |
|---|---|---|
| Camera FOV setter | `0x1307A10`, vtable slot 21 of the class at `0x396D518`; stores FOV at `this+0x6C` | Called every frame on the active camera with 59° (third person) |
| Main render projection | Column-major in GPU constants, **jittered** (TAA/DLSS), reversed-Z infinite, near 0.1. Horizontal FOV 59° in third person, 80° in cockpit. | Scan and watch |
| View-constant fill | `0x226EDB0(ctx, camPos*, prevViewProj*, view*, proj*, viewProj*, camPosRel*, m8*)` writes a constant block: view at `+0x110`, projection at `+0x180`, view-projection at `+0x80`, reprojection at `+0x140` | Write-watch found writers inside it; matched against the disassembly |
| Per-view upload | **`0x1FA8FA0(RenderView* rv, dst, flag)`** | Write-watch call stacks; disassembly |
| RenderView layout | `+0x3EC` view matrix · `+0x46C`[2] projection (selected by flag) · `+0x62C`[2] previous view-projection · `+0x744`[2×128] view-projection (plus inverse?) · `+0x7C4`[2] · `+0x6AC` camera world position · `+0xA88` world origin offset | Argument mapping of the call into `0x226EDB0` |

Several render views (main camera, shadows, reflections) go through the same upload path and share constant slots.

**Next step:** the view probe (F9). It hooks `0x1FA8FA0`, identifies the main RenderView (jittered, matching FOV), dumps its fields while the player moves, then write-watches `rv+0x3EC` to find where the view is built from the game camera. That point is where the VR head pose goes; overriding there keeps culling consistent with the new view.

### 11.1 View probe results (2026-12-03, `docs/logs_viewprobe1_rcvr.log`)

- There is a single main RenderView in both cockpit (hfov 80°) and third person (59°). It is located inside the renderer's per-frame view block.
- **View matrix:** row-vector convention, rows 0–2 rotation, row 3 translation. Camera right = column 0. The projection is left-handed with w = z_view.
- **Cockpit camera:** the position stays fixed while looking around, so the head rotates about the eye point. Good for VR.
- **Two kinds of view-projection:**
  - world-space (translation included), at `rv+0x580/0x5C0/0x640/0x680`
  - camera-relative (no translation), at `rv+0x744…`; the GPU works camera-relative using `rv+0x6AC − rv+0xA88`
- **Single writer:** every write to the view, projection and position comes from one function, **`0x1FA9B50` `CopyFrameViews(dst, src)`** = `memcpy(…, 0x2AF20)`. It runs once per frame from `0x1A78326`, with `dst = [exe+0x5867A00]+0x170`. The game builds all views in a staging block, then copies them to the renderer.

**Next build (installed):**
- hooks `CopyFrameViews`
- **F9:** traces the staging block back to the code that builds the camera
- **F7:** nudge test that shifts the main view 0.5 m to the right after the copy; position, view and world view-projection copies are kept consistent

### 11.2 Override proven; camera source decoded (2026-12-03, `docs/logs_nudge_staging_rcvr.log`)

**Nudge test (F7):** a 0.5 m eye shift was applied for 2,818 frames. The user saw no visible artefacts: no ghosting, culling pops or HUD mismatch.

The staging block is a static global (`exe+0x5B68BE0`). It is filled by `0x1FA93E0` `AddView(viewSet, camDesc, flags, …)`, which builds the RenderView on its stack via **`0x1FA8060` `DeriveRenderView(rv, camDesc)`**.

| CamDesc field | Meaning |
|---|---|
| `+0x00` | camera-to-world 4×4 (row-vector; row 3 = position → `rv+0x6AC`) |
| `+0x40` | world-to-view (→ `rv+0x3EC`) |
| `+0x80` / `+0x84` | near / far |
| `+0x2D0` / `+0x2D4` | horizontal / vertical FOV in degrees |

`0x23BDD10` `BuildProjection(cd, out, near, far)` sets `P00 = 1/tan(fovX/2)` and `P11 = 1/tan(fovY/2)` plus z terms. Jitter is added later, in `0x1FA8590`. `0x1FA8590` derives the view-projection (`+0x56C`), camera-relative view (`+0x42C`), previous matrices and so on.

## 12. Milestone 3 implementation: in-process OpenXR, alternate-eye stereo (installed, awaiting headset test)

`src/proxy/stereo.cpp`:
- **OpenXR:** `rcvr\openxr_loader.dll` is loaded at runtime. The session uses the game's own D3D12 device and present queue; reference space is LOCAL.
- **`DeriveRenderView` hook:** for the main camera (learned as the camDesc whose RenderView is jittered), a copy of camDesc gets the eye's world pose: `world = eyeRel × gameCam`, with eyeRel relative to the recentred seat reference (position plus yaw). The real camDesc is never modified. The FOV fields are widened to cover the eye frustum.
- **`BuildProjection` hook:** writes the per-eye asymmetric frustum (OpenXR angles) into P00/P11/P20/P21 and keeps the engine's reversed-Z terms. Jitter is still applied by the engine afterwards.
- **Eye selection:** eyes alternate per game frame. Each render is recorded as {seq, eye, XR pose, fov, view translation}. The render thread's UploadView hook matches the uploaded view against these records, so the eye shown at Present is known exactly.
- **Present:**
  1. `xrWaitFrame`/`xrBeginFrame`
  2. copy the backbuffer into that eye's swapchain: an sRGB view of the same format family, on the game queue, with PRESENT↔COPY_SOURCE barriers
  3. `xrEndFrame` with a projection layer: each eye's last image plus the exact pose and FOV it was rendered with, so the runtime reprojects the older eye
- **Fallback:** the game stays flat whenever the session isn't visible or focused; it reconnects after headset or Link loss.
- **Settings:** `[VR] Stereo, PositionalTracking, SwapEyes, WorldScale, IPDScale, PredictFrames, ToggleKey (F5), RecenterKey (F6)`.
- **Bench (`tools/test_proxy.ps1 -XrBench`):** the in-process instance was created on Oculus 1.208.0. Retry without a headset works with no frame stall. The session and copy path still need testing with a headset.

**Known limits of this first version:**
- Each eye updates at half the game frame rate (AER).
- The HUD is drawn into each eye at screen depth (VR UI comes in a later phase).
- The eye image is the 16:9 backbuffer stretched over the eye FOV. A squarer game resolution gives better use of pixels.

### 12.1 Headset test log (2026-12-03)

| Test | Result | Fix |
|---|---|---|
| 1 | Black screen with hourglass: no main camera recognised, so no eye images | Detect by projection aspect |
| 2 | Frozen loading screen, broken world: mirror and secondary cameras overridden | Main camera = slot 0 of the static staging view set (AddView hook `0x1FA93E0`) |
| 3 | Cockpit correct; geometry popped with head pitch; edges unrendered | Eye pose written into the game camera object as well (absolute from a saved base, so nothing accumulates; restored when stereo stops) |
| 4 | Culling followed the head but its FOV was too narrow (game 59°/80°) | While stereo is active, the game's SetFov values are raised to `CullFov` (130°) |
| 5 | **Culling correct everywhere, cockpit and third person correct.** The skybox swims with head motion | Inverse-matrix repair: matrix pairs that are inverses of each other are discovered once from a scratch derive with the game camera; each frame, inverses that disagree with the eye projection are recomputed (the sky likely rebuilds view rays from the inverse projection) |

Milestone 3 (true stereo cockpit) and Milestone 4 (6DOF head tracking) are working in the headset. The only open artefact is the skybox.
| 6 | Sky unchanged ("smeary, pixelated"). Inverse pairs were already consistent, so that hypothesis was rejected | Symmetric shared frustum, so consecutive AER frames differ only by pose (temporal sky/cloud/TAA history) |
| 7 | Stereo looked "flipped" | The compositor evidently maps the image onto the native eye frustum. Fix: submit the native per-eye FOV with the image cropped to that sub-rect of the symmetric render |
| 8 | **Correct stereo, sky much better.** Median FPS fell from 72 to 53 | Decoupled frame loop: the OpenXR wait/begin/end loop runs on its own thread at headset rate and submits the newest eye images; the game's Present only copies (bench: host ran at 111 FPS while the XR loop stayed at headset rate). The session is shut down cleanly when the game window closes (bench exit code 0 with a live session) |
| 9 | Runs better; occasional hitches | Timing instrumentation: the mod costs 0.09 ms per frame on average and the eye copy at most 1.2 ms. Gameplay averages 67–86 FPS (headset 72 Hz) with 0–3 frames over 25 ms per 10 s, plus occasional 60–165 ms game-side spikes (streaming). The mod's own hitches were the seat-offset ini save (8–19 ms, now on a worker thread) and OpenXR connect (0.75 s, now on a worker thread). Numpad seat offset added, saved to the ini with a one-time backup (`docs/logs_timing1_rcvr.log`) |

## 13. Virtual screen for menus, map, pause and loading

In screen mode the mod stops overriding the camera, so the game renders its normal flat image. That image is copied each Present into a third OpenXR swapchain and submitted as an `XrCompositionLayerQuad` in LOCAL space:
- Position: the recentred head position plus `ScreenDistance` along the reference yaw.
- Width: `ScreenWidth`; height follows the aspect ratio.

**When screen mode is chosen** (`DecideScreen`, debounced 150 ms on / 300 ms off):
- `ScreenMode=1`, or `ScreenKey` (Insert) cycling the mode to "screen".
- Stereo switched off with F5.
- Auto: the OS mouse cursor is visible inside the focused game window (menus, map), or no main view has been built for 500 ms (loading).

Each switch is logged as `View mode -> VIRTUAL SCREEN|STEREO: <reason>`. When returning to stereo, the screen stays up until both eyes have been rendered after the switch (`resumeSeq`), so stale eye images are never shown. Bench (`-XrBench`) alternates the two modes every 2 s; see `docs/logs_screen_bench`.

**Limit:** if the game draws its own cursor and hides the OS cursor in some menus, auto mode won't detect them. Use Insert to force the screen.

### 13.1 Headset test 10 (docs/logs_screen1)
- **Auto detection never fired.** RoadCraft hides the OS cursor in menus and the map-selection screen and draws its own. F5 or Insert gave a good flat screen at a comfortable distance.
- **Splash and main-menu scene:**
  - Culling popped on pitch and the view edge was visible. The splash camera calls SetFov once, about 2 s before stereo starts, so the 2 s re-apply window missed it.
  - Fixes: the override now applies to every live camera object (vtable-checked), and the cull FOV is also written in place into the CamDesc FOV fields. The game's value is restored when stereo stops.
- **2D UI (title, "press any key", crossplay prompt, HUD) is baked into the eye images.** It is head-locked, judders with AER, and its depth is wrong.
  - Plan: separate the UI from the scene. First probe whether the game tags HUD-less colour / UI colour+alpha buffers to Streamline (DLSS-G inputs); see `sl_probe.cpp`, read-only.
  - Cursor-state diagnostics are logged to find a usable menu signal.

### 13.2 Streamline probe (docs/logs_probe2) and UI separation
**What the game tags to Streamline** (`slSetTag`):
- Every frame, in menus and in-game, with frame generation off: buffer type 2 (HUD-less colour), 1920x1080, DXGI 27, lifecycle "only valid now".
- Later, apparently with frame generation on: type 0 (depth, 960x540) and type 23 (1920x1080, DXGI 27, possibly UI colour+alpha).

**Implementation (`ui_sep.cpp`):**
- At tag time, the HUD-less buffer is copied into a private texture on the game's own command list. The resource state comes from `sl::Resource::state` at +64.
- At Present:
  - The eyes get that copy.
  - A compute shader writes the UI panel: alpha = max |final − HUD-less| over a 3x3 neighbourhood, with threshold `UiThreshold` and gain `UiGain`; colour = the final image.
  - The panel is an unpremultiplied alpha quad at `HudDistance`/`HudWidth`, over the projection layer.
- F8 (`SnapshotKey`) writes PNGs of the final, HUD-less, type-23 and UI images to `rcvr\logs`.
- Bench: tag emulation with the testhost backbuffer verifies capture, compute, layer and PNG output.

**Splash culling root cause:** SetFov's `this` is a sub-object, so the class-vtable check never matched. The re-apply now fingerprints each object's first 8 bytes.

### 13.3 Headset test 11 (docs/logs_uisep1)
- **No separation:** with frame generation off, every type-2 tag (about 2400) carried a null resource. HUD-less images appeared in probe 2 only after FG was enabled. Fix: `ForceFrameGenOff=1` wraps `slDLSSGSetOptions`, which is resolved through `slGetFeatureFunction(kFeatureDLSS_G=1000)` and MinHooked. The game keeps FG "on" and keeps tagging, while Streamline receives mode eOff.
- **"Graphics looked worse":** the fingerprint re-apply widened 15 camera objects to 130°, most of them 35° auxiliary cameras (shadows/effects). Now only camera objects whose game FOV equals the main view's FOV are widened, in both the re-apply and the SetFov hook.
- F8 snapshots cost about 70 ms each (synchronous readback); diagnostic only.

### 13.4 Headset test 12 (docs/logs_uisep2): UI floats; exact extraction
- **What happened:** with FG on in the game's settings (forwarded to Streamline as off), the game tags type 2 (HUD-less) and type 23 every frame, and the UI panel worked.
  - FG needed a game restart before the game started tagging.
  - Menus and pop-ups showed the darkened world on the panel. The difference method treats the menu's full-screen dimming as UI.
- **Type 23 is the game's UI composited over black.** Its colour is effectively premultiplied, and its alpha channel is constant 1. With final F, HUD-less S and UI U: F = U + (1−a)·S, so a = 1 − (F−U)/S on S's brightest channel, with U's coverage used where S < 0.04. Colour = U/a, unpremultiplied.
- **Verified offline** on the snapshots by a C# re-implementation:
  - Crossplay pop-up: UI plus a translucent dark backing, no world.
  - In-game: HUD only (mean alpha 0.03).
  - The difference method remains the fallback when type 23 isn't tagged.

### 13.5 Headset test 13 (docs/logs_uisep3): exact UI good; waypoints swim
- **Result:** everything looked right except world-anchored waypoint markers, which moved with the head on the fixed panel. The game projects them from the camera object, which holds the eye pose (in-place write).
- **`UiCameraMode`** (Home cycles it):
  - 1 (default): the game's pose and FOV are restored at `CopyFrameViews` (exe+0x1FA9B50, after the frame's views are assembled), so game logic and UI see the seat camera.
  - 0: the old behaviour.
  - 2: no in-place write.
- **`HudWidth=0`:** the panel spans the main camera's own horizontal FOV, so seat-projected markers line up with their world direction.
- **Open question:** whether culling still covers the head view in mode 1 (it does if culling runs before `CopyFrameViews`).

### 13.6 Headset test 14 (docs/logs_waypoint1)
- **Mode 1** (seat pose restored at `CopyFrameViews`) brought back pitch culling and did not stop the waypoint swim. Culling therefore runs after `CopyFrameViews`, and the UI does not read the camera object at frame end.
- **"World in the UI" on the main menu** is genuine UI content: the save thumbnail and the Message of the Day picture. The auto `HudWidth` made the menu panel 4 m wide.
- **Defaults reverted** to the previous good build (`UiCameraMode=0`, `HudWidth=3.0`).
- **Next diagnostic:** mode 2 (no in-place write) tells whether the UI projects from the camera object at all (markers stop swimming) or from the RenderView (they still swim).
- Static RE: `exe+0x5867A00` is a TLS index (323 references), so the frame-view block is thread-local. No usable world-to-screen symbol strings were found; the UI is Scaleform (GFx).

### 13.7 Headset test 15 (docs/logs_waypoint2): frame order established
- **Mode 2** (no camera write) fixed the waypoints. Together with test 14 this gives the per-frame order: main derive → UI reads the camera object (waypoints) → `CopyFrameViews` → culling reads it.
- **New default `UiCameraMode=1`:** the eye pose is prepared at derive and written at `CopyFrameViews` (`WritePendingEye`, under `g_ipLock`), and only if the camera still holds the base or our last write.
- **World showing in the Esc menu / dialogue in the cab:** where the HUD-less scene is near-black (cockpit interior), alpha is undeterminable, and the coverage fallback made cockpit-shaped holes.
  - Unreliable pixels now take the mean exact alpha of reliable neighbours (3 rings × 8 directions at radii 6/16/40 px), never below UI coverage.
  - Verified offline (`uisim2.py`): Esc menu alpha 1.0 with no holes; dialogue clean.

### 13.8 Headset test 16 (docs/logs_waypoint3): mask gating and split-field modes
- **Waypoints stayed correct in mode 1**, but in-vehicle pitch culling came back and one tree outside stayed low-LOD unless looked at directly. So some culling/LOD readers also run between derive and `CopyFrameViews`, like the UI marker reader.
- **The type-23 alpha channel is a binary UI coverage mask, not constant 1.** Section 13.4 was wrong: full-screen menus (dimming over everything) give 100% coverage, the in-game HUD about 4–11%, the start menu 25%. Every pixel with UI colour lies inside the mask, and so do translucent dark backings (the logo's brush stroke, the hatch on the selected menu item).
- **Shader fix:** outside the mask, alpha is 0. Exact alpha and neighbour borrowing use in-mask pixels only. This removes the tree branches leaking into the start-menu panel on the shaded scene (verified offline with `uisim3.py` on snapshot 172254). The hatch stripes over dark trees stay faint: their alpha can't be recovered there, but the stereo scene behind them is the same dark tree.
- **Split-field modes** (`kUiCamImm`: bit 1 world +0x00, bit 2 view +0x40, bit 4 culling FOV are written at derive; the rest at `CopyFrameViews`):
  - Mode 3: FOV at derive.
  - Mode 4: FOV + view.
  - Mode 5: FOV + world.
  - Home cycles 1 → 3 → 4 → 5 → 0 → 2 → 1 and beeps once per press from the default; a long low tone means it is back at mode 1.
  - Aim: find a mode where the waypoints stay put and in-vehicle culling is gone, meaning the UI and the culler read different fields. If none works, the next step is a hardware data-breakpoint tracer to find the UI's reader.

### 13.9 Headset test 17 (docs/logs_splitmode1): waypoints read the view matrix
- **Waypoints broke only in modes 4 and 0**, the two that write view +0x40 at derive. Modes 3, 5, 1 and 2 kept them still, so the UI marker projection reads only the view matrix. World +0x00 and the FOV can be written early.
- **In-vehicle pitch culling stayed in every mode, mode 0 included**, so it doesn't come from the camera object's pose or FOV fields. Candidates:
  - the SetFov culling angle (130° horizontal is about 100° vertical, measured around the seat direction rather than the head);
  - occlusion culling against the cab, using a pose we don't control.
- **Log fix:** the base-FOV tracker could capture the widened SetFov value ("game's 130x101" on the cab camera). Values equal to the culling FOV are now ignored.
- **Next test:** End cycles the culling FOV 130 → 150 → 170 (1, 2 beeps; a long tone is 130 again). F8 snapshots while looking up in the cab show what is missing.

### 13.10 Headset test 18 (docs/logs_cullfov1): culling angle was the cause
- **The in-vehicle tilt culling disappeared at a 150° culling FOV**, with waypoints still correct in mode 1. The culler uses the SetFov angle centred on the seat direction, and 130° (about 100° vertical in the cab) was too narrow once the head tilts.
- **New default `CullFov=150`** (code, dist ini and installed ini; backup `rcvr.ini.pre-cull150.bak`). End now cycles 150 (long tone) → 170 → 130.
- **Still open:** whether the outside tree LOD issue persists at 150°, and the frame-rate cost of the wider culling.

### 13.11 Side culling and the camera-read tracer
- **User report:** objects 90° to the left or right of the vehicle's forward camera stay low-detail or missing until looked at directly. Mode 5 (world + FOV written at derive) made no difference.
- **History:** headset tests 3–5 had culling following the head while the eye pose was written at derive. So the culler reads the view matrix +0x40 between derive and `CopyFrameViews`, the same field and window as the waypoint UI (13.9). Widening the culling FOV can't cover a full head turn.
- **Tracer (`dbg_trace.cpp`, Page Down = `TraceKey`):**
  - For 4 s, hardware data breakpoints watch cd+0x40, +0x70, +0x00 and +0x2D0 on every game thread.
  - A VEH records RIP, thread, frame phase (in derive / before `CopyFrameViews` / after) and up to 5 return addresses from the stack.
  - Output: `logs\trace_camera.csv` plus a summary in `rcvr.log`.
- **Standalone check:** found a VEH recursion (reading the watched address inside the handler overflowed the stack), now removed. The test then recorded the reader and the writer correctly.
- **Goal:** separate the UI marker reader from the culler, then hook one of them so the culler sees the head pose and the UI the seat pose.

### 13.12 Trace result (docs/logs_trace1) and the UI projection hook
- **Trace:** 24,455 accesses over 341 frames, no crash; analysed with `trace_an.py` (capstone decodes the instruction ending at each trapped RIP).
- **Per frame:**
  1. After `CopyFrameViews`, the game's camera update rewrites the camera object (writers at `0x23C0628`/`0x244BB76` for view, `0x23BD6BE` for FOV, `0x23BD163`/`0x298D966` for world). Job threads then read it (`0x2996xxx`, `0x23C065E`…).
  2. Main derive.
  3. Readers before `CopyFrameViews`: `0x23C0E3E` and `0x1A7C625` (world, job threads), plus the UI thread.
- **The UI thread calls `exe+0x23BF410`**, a 0x90-byte leaf routine: `out = p * view` (rows +0x40/+0x50/+0x60, translation +0x70). About 4 calls per frame via `0xB4E860`, the waypoint/marker projection. It runs alongside derive, which is why mode 1 (write at `CopyFrameViews`) kept markers still.
- **Hook (`Hook_UiProj`):** while the camera object's view still equals our last write, it projects with the game's seat view instead (seqlock snapshot `g_uv`, published in `WritePendingEye` and cleared in `RestoreInPlace`). Otherwise the original runs.
- **New default `UiCameraMode=0`:** everything is written at derive again, as in headset test 5 where culling followed the head. If the hook's signature doesn't match, the mod falls back to mode 1. Home cycles 0 → 1 → 3 → 4 → 5 → 2.
- **Still open:** whether the side culling is done by a before-`CopyFrameViews` reader (fixed by this build) or by the job-thread readers after the game's camera update. The latter always see the seat pose and would need the eye pose written right after the game's camera update.

### 13.13 Headset test 20 (docs/logs_uiproj1): UI hook works, early eye pose
- **Waypoints stayed fixed in mode 0** with the UI projection hook.
- **Up/down culling came back** because the cab camera's base FOV was captured as 141° (the widened SetFov value echoing back converted). `g_mainFov` = 141 then stopped SetFov widening the real 59° camera. Values above 120° are now ignored while culling is widened.
- **Trees stay low-detail while the game camera faces forward.** The trace's frame order shows why:
  1. the game camera update (`0x23BD6B0` FOV, world writes, copy to +0x40, in-place inverse by `0x244BA40`);
  2. job reads by `0x2996B90` (via `0x2993CF0` from `0x1A7BCB0`, twice per frame) — detail/culling, which always saw the seat pose;
  3. the UI;
  4. derive.
- **Fix: `Hook_CamView`**, a post-call hook on `0x244BA40` (a single pointer argument, void return). When the inverted matrix is the main camera's view, `EarlyEye` writes the eye pose for the coming derive (eye = parity of `g_seq + 1`) and publishes the seat view for the UI hook. Derive then sees our write and uses the saved base. `EarlyEyePose=1`; it runs only in mode 0 with the UI hook installed.

### 13.14 Headset test 21 (docs/logs_early1): early eye pose didn't help
- **The early write ran** ("Early eye pose" logged, base FOV now correctly 59x35), yet the trees stayed low-detail and in-vehicle tilt culling was present. So the `0x2996B90` job readers aren't the detail system, and seeing the eye pose earlier makes vertical culling worse, not better.
- **Tilt culling has only been good with 150° in mode 1** (test 18). In every mode-0 session it came back. Hypothesis: some culler combines the camera object with the RenderView's eye rotation, so head rotation is applied twice when the object already holds the eye pose.
- **Default back to `UiCameraMode=1`.** Home goes 1 → 0 → 3 → 4 → 5 → 2. The UI hook stays installed, and the early write is active only in mode 0.
- **The trees' detail level probably comes from the game's camera component, not the camera object.** Page Down now scans the main SetFov camera objects (−0x1000..+0x2000) for the seat pose's rotation rows, logs every match, and traces reads of up to 3 copies plus cd+0x40 for reference.

### 13.15 Headset test 22 (docs/logs_copyscan1): culling depends on inside/outside view switches
- **Tilt culling came and went.** The user linked it to switching between outside and inside view. The log confirms the main camera object alternating between the cab camera (59°) and the outside camera (80°).
- **Bug:** on a switch, the camera left behind kept our eye pose and widened FOV, and a single `g_ip.baseFov` was shared by both cameras ("game's 80x51" logged for the cab camera, "59x35" for the outside one). So the main-view FOV fed to the SetFov marking depended on the switching history.
- **Fix:**
  - On a switch, the old camera is restored (`RestoreInPlace`).
  - Each camera's own FOV is remembered (`RememberFov`/`RecallFov`).
  - When the main-view FOV changes, SetFov marks are re-checked, so only cameras with the new FOV stay widened.
  - Marks and switches are logged.
- **The component scan inspected the wrong object:** a 35° helper camera was marked as main view. The new logging shows how that happens. Page Down now searches all writable, non-GPU-mapped memory for exact copies of the seat position and forward vector (background thread, SEH-guarded), logs them, and traces reads of up to 3 transform-like copies plus cd+0x40.

### 13.16 Headset test 23 (docs/logs_switch1): inside view camera not widened
- **Correction:** the inside (first-person cab) view uses the 80° camera; the 59° camera is the outside chase camera (its world position is the orbit target, which is why it differs from the view position).
- **Culling inside the vehicle, plus flicker on building edges and the wipers:** after switching to the inside view, the re-check dropped the old camera's widening (as intended), but the inside camera was never re-marked. It calls SetFov rarely, so marking at its next SetFov call never happened. With the game's narrow 80° culling, the alternating eyes cull edge objects differently, hence the flicker.
- **Fix:** when the main-view FOV changes, matching cameras are widened at once with `o_SetFov` (after the object fingerprint check), and the others get their own FOV back.
- **Memory search:** 8.4 GB in 2.4 s, 60 position copies but only 1 forward copy (the other copies probably store view-style or quaternion rotations). Two of the three traced copies were on thread stacks, so that trace is noise. The search now prefers clusters of 3+ copies within 4 KB (arrays of transforms on the heap), at least 64 KB apart.

### 13.17 Headset test 24 (docs/logs_switch2): culling, waypoints and flicker all fixed
- **No culling in either view, waypoints fixed, no flicker.** The log shows clean inside/outside switches, each re-widening the right camera objects ("main view FOV now 80.0 (2 widened, 1 back)").
- **Working configuration:**
  - `UiCameraMode=1` (eye pose written at `CopyFrameViews`) plus the UI projection hook;
  - `CullFov=150` on the SetFov objects of the current main view;
  - old camera restored on view switch, with a per-camera FOV memory.
- **Memory-search trace of three clustered position copies:**
  - Copy 3, at object+0xBD8, is a camera position written once per frame by `0x45C6FF`. About 365 times per frame, worker threads compute per-object distance from it in `0x3E2A54..` (via `0x28E2419`): position only, no direction. Head offset barely changes it, so this isn't the cause of the side-tree detail.
  - Copies 1 and 2 are transform copies in the `0x1DDD…`/`0x1DF7…` code (via `0x12F0DAD`).
- **Open:** whether side trees still render low-detail with the culling fixed. If they do, the detail source is direction-based (a streaming/priority frustum) and needs another search, for the forward vector in view-style layout or as a quaternion.

### 13.18 Parked: tree detail in VR
- **Symptom:** some trees show part of a fuller model and part of a smeared, see-through lower-detail one at once. The boundary moves as the head turns. Neighbouring trees are unaffected.
- **Not affected by** the culling FOV (End) or the camera write mode (Home). The `+0xBD8` distance copy is position-only.
- **Likely cause:** a dithered LOD crossfade under temporal AA, broken by alternating-eye frames, with lower LOD picked overall because a wider view is drawn at 1080p (DLSS Quality renders 1280x720). The user sees much higher detail in flat mode.
- **Fix candidates:**
  - Synchronized two-eye rendering (each eye keeps its own history).
  - A higher game resolution (Fullscreen, Native render).
  - An LOD bias.
- **Parked at the user's request (2026-12-04).**

### 13.19 Image sharpness: square VR resolutions and an undistorted monitor view (installed, awaiting test)
- **Why:** the Quest 3 eye is nearly square (about 108 x 110 degrees). A 16:9 game image keeps about native horizontal detail but only about half the vertical.
- **Square resolutions** (`display_modes.cpp`):
  - The user32 `EnumDisplaySettingsW` hook appends 1440x1440, 1600x1600, 1920x1920 and 2160x2160 to the real mode list, at the monitor's current refresh (120 Hz).
  - The game should then offer them in Display Resolution when Display Mode is Windowed.
  - `ChangeDisplaySettingsExW` refuses them (the real monitor never changes). The game window may grow beyond the monitor (WM_GETMINMAXINFO).
  - Standalone test: offered as modes 383-386 at 120 Hz; CDS_TEST returns BADMODE.
  - ini: `ExtraResolutions`, `ExtraResolutionList`. The game's encrypted video.cfg is not touched.
- **Monitor view** (`mirror.cpp`):
  - After the eye/UI copies at Present, the backbuffer is redrawn with an undistorted crop of the last left-eye image. The crop matches the aspect of the visible part of the window and is centred on straight ahead.
  - The monitor no longer alternates eyes and is no longer stretched. The headset is unaffected (it already has its copy).
  - ini: `MonitorView=1` (0 = raw image).
- **To check in the headset:**
  - The game lists and uses the square modes.
  - Frame rate at 1920x1920.
  - UI panel size (with a square image the panel is as tall as it is wide; `HudWidth` shrinks it).
- Bench: XrBench and Overlay pass ("drawing 96x59 deg of the left eye into 0,0 640x360"). ini backup `rcvr.ini.pre-sharp.bak`.

### 13.20 Headset test 25 (docs/logs_sharp1): square modes work; mouse, menus, trees
- **Result:** the game lists the square modes and renders 2160x2160 (about 50 FPS in stereo). More detail is visible.
- **Mouse:** only 1912x1049 of the 2160x2160 window is on the monitor, so the cursor could not reach the rest.
  - The game reads the cursor with GetCursorPos + ScreenToClient (exe+0x236b960, clamped to the client rect) and sets it with ClientToScreen + SetCursorPos.
  - **Fix:** `ScreenToClient`/`ClientToScreen` are remapped for the game window only. The whole client area maps uniformly (centred) onto its visible part. Mouse messages are remapped too.
  - In menus the PC monitor shows the whole image fitted the same way (`mirror::RecordFull`).
  - ini `MouseRemap=1`. The mod's own conversions use the real functions.
  - Standalone test: centre maps to centre, monitor corners to the image edges.
- **Squished menus:** the game's square image itself is undistorted (round compass, normal text in F8 snapshots), so the cause is in the headset display.
  - Page Up switches the virtual screen between the image's own shape and 16:9 (`ScreenShape`, `ScreenShapeKey`), to find out which looks right.
- **Trees lower detail in square modes:** the End (culling FOV) and Home tests changed only shadows, so the LOD is not chosen from the widened FOV. Cause unknown; joins 13.18.
  - **Checks:** the Render Resolution setting at square modes, and 1440x1440 vs 2160x2160.

### 13.21 Headset test 26 (docs/logs_mouse1): mouse fixed, trees fixed by game settings, menus not deformed
- **Mouse:** reaches all four corners at square resolutions.
  - At 1920x1080 Windowed the title bar also pushes the client off the monitor, so the remap applies there too (1865x1049).
- **Trees:** the low-poly trees at 1920x1920/2160x2160 went away after the user changed game video settings (the game lowered detail at the larger size).
- **Menus:** the in-game UI (pause menu, HUD) is undistorted; the panel is simply square, so it is taller than a 16:9 one.
  - Page Up only changes the virtual screen (loading, cursor menus), which was not on show: the pause menu appears on the stereo UI panel.
  - `HudWidth` sets the panel size.
- Page Down (camera trace, a diagnostic) was pressed by accident next to Page Up. This is harmless, but test hotkeys should be off by default in the cleanup phase.

### 13.22 Cleanup and safety phase (installed 2026-12-05, awaiting test)
- **Multiplayer guard:** see section 8.
  - Standalone test with a stand-in EOS DLL: join or create blocks, leave unblocks, and every call reaches the real function.
  - **To confirm in game:** that single-player does not create a lobby. If it does, VR goes flat with "MULTIPLAYER GUARD" in the log.
- **Test keys off by default** (`DiagnosticKeys=0`): Home, End, Page Up, Page Down, F7, F9, and the F8 projection scan. F8 snapshots stay on.
- **Quieter logs:** frame counter every 60 s, timing every 30 s, cursor-state diagnostics removed.
- **Settings:** `rcvr.ini` rewritten into plain sections (keys, seat, menus/UI, picture, advanced). The installer merges the user's values into the new layout.
- **Install/uninstall:** game-running check; verified on a scratch folder (third-party dxgi.dll backed up and restored; folder back to its original state).
- **Guide:** `README.md` (beginner guide). The user found that the game's **Details** setting fixes low-poly trees at square resolutions.
- **Headset test 27 (docs/logs_cleanup1):** no issues. Guard active, no lobby created when loading a single-player save, diagnostic keys off, stereo normal. Short session (about 1 minute in game).
