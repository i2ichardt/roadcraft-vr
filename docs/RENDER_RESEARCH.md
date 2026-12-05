# Camera and rendering research (Ghidra, December 2026)

Game build studied: `Roadcraft - Retail.exe` as installed on 2026-12-05 (image base 0x140000000).
Tools: Ghidra 12.2 headless decompiler (`C:\tools\ghwork`, script `DecompileList.java`), capstone
helper scripts (callers, signature maker). All addresses below are RVAs (offsets from the exe base).

## Summary in plain words

- The game builds a **list of "views"** every frame (up to 64). One is the main camera; the others are
  shadow maps, reflections and off-screen cameras. The list is copied to the renderer once per frame.
- The mod currently finds the game's functions by **fixed addresses**. A game patch that moves code
  makes the mod switch itself off safely, but VR then stops working until the mod is updated.
  Every function we use can also be found by a **byte pattern**, so the mod can find them again after most
  patches without needing an update.
- The game has **two built-in "plug-in" lists**: one runs on the camera just before the main view is built,
  and one runs on the finished view list just before it goes to the renderer. These are cleaner places for
  the head pose than the current workarounds.
- **Both eyes in the same frame** (no more alternating eyes) looks possible but is a real experiment: the
  engine can draw several full views per frame, but the main image path (DLSS, the HUD) was built for one.

## The frame, step by step

| Step | Function (RVA) | What it does |
|---|---|---|
| 1 | `FrameSetup` 0x1A7BCB0 | Gets the active camera (`GetCamera(slot 0)` 0x12F8200), updates it, runs the **camera callback list** (`[0x5459A90]`, count `[0x5459A98]`), sets the aspect ratio (0x23BD730), then calls AddView for the main view with flags `0x3F7C013`. |
| 2 | `AddView` 0x1FA93E0 | Builds one RenderView (0xAB0 bytes) on the stack with `DeriveRenderView`, then appends it to the view list: `views = list + 8`, count at list dword 0xAB02 (byte 0x2AC08), maximum 64. Returns the view index. |
| 3 | `DeriveRenderView` 0x1FA8060 | Copies the camera (0x380 bytes) into the view at +0x44, builds the projection, then the matrices (0x1FA8590). Sets a **detail (LOD) scale** at view+0x28 = tan(camera FOV / 2) / tan(setting FOV / 2) when the flag byte `[0x50D7899]` is set, otherwise 1.0. |
| 4 | `BuildProjection` 0x23BDD10 | Projection from the camera's FOV fields (+0x2D0 horizontal, +0x2D4 vertical, degrees), near/far, plus an **optional horizontal lens shift** from camera +0x12C/+0x134. |
| 5 | (still in FrameSetup) | Stores last frame's matrices for motion vectors and TAA. Resets the history when the camera jumps more than 2 m or turns more than ~60°. Picks the upscaler jitter phase (view+0x6C8). |
| 6 | (still in FrameSetup) | **Off-screen camera registry** (`[0x5409688]`, list from 0x1754E70, entries 0x50 bytes): each one becomes an extra view through 0x17540A0, which calls AddView with flags 0x43 (plus options). |
| 7 | `SubmitFrame` 0x1A780C0 | Runs the **view-list callback list** (`[0x545AA38]`, count `[0x545AA40]`) on the finished list, then `CopyFrameViews` 0x1FA9B50 (memcpy of 0x2AF20 bytes into `[0x5867A00]+0x170`), then hands the list to the shadow, terrain, water and other systems. |
| 8 | `UploadViewConstants` 0x1FA8FA0 | Called from ~25 places in the renderer: writes one view's matrices into a GPU constant buffer. |

Other places that add views (all call AddView):

- 0x20A08B0, 0x20A1424, 0x20A19FD, 0x20A2860, 0x20A4DD0: shadow and light views (per-cascade loops).
- 0x20CA0F0: three special views (flags 0xD480003404, 0x5400002404, 0x5400000284).
- 0x2285E10 (flags 0x80000080000), 0x1F58F50, 0x1F593D4: probe and capture views.

`SetFov` 0x1307A10 clamps the camera FOV to 1 to 141 degrees. `GetCamera(slot)` 0x12F8200: slot 0 is
the main game camera; slots 1 and up are the PIP cameras (see "Mapping pass 2"). `SubmitFrame` updates
slot 0 and the first PIP camera.

## What this means for the mod

### 1. Finding functions after game updates

Signatures made with `mksig.py` (rip-relative and call targets wildcarded). Each one matches exactly once
in the current exe:

| Function | RVA | Signature |
|---|---|---|
| DeriveRenderView | 0x1FA8060 | `48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC C0 00 00 00 0F 10 02` |
| BuildProjection | 0x23BDD10 | `48 89 5C 24 08 57 48 81 EC 80 00 00 00 F3 0F 10 81 D0` |
| AddView | 0x1FA93E0 | `48 89 5C 24 08 48 89 74 24 18 48 89 7C 24 20 48 89 54 24 10 55 41 54 41 55 41 56 41 57 48 8D AC 24 70` |
| CopyFrameViews | 0x1FA9B50 | `41 B8 20 AF 02 00 E9 ?? ?? ?? ?? CC` |
| UploadViewConstants | 0x1FA8FA0 | `48 89 5C 24 08 57 48 83 EC 50 45 0F` |
| UI projection | 0x23BF410 | `F3 0F 10 51 50 F3 0F 59 52 04 F3 0F` |
| Camera view inverse | 0x244BA40 | `48 8B C4 48 89 58 08 48 89 70 10 57 48 81 EC 00 01 00 00 0F 29 70 E8 4C` |
| SetFov | 0x1307A10 | `48 8B C4 55 53 48 8D 68 A1 48 81 EC F8 00 00 00 0F 29 70 D8 48 8B` |
| FrameSetup | 0x1A7BCB0 | `48 8B C4 48 89 58 10 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 08` |
| SubmitFrame | 0x1A780C0 | `40 53 41 54 41 55 48 83 EC 40 4C 8B` |

Short prologue patterns are unique today partly by luck. The robust design uses layers:

1. **Known build:** a table keyed by the exe's PE timestamp and size gives exact addresses (instant, certain).
2. **Strong anchors:** patterns built on things a patch rarely changes: the 0x2AF20 copy size
   (CopyFrameViews), the 0xAB0 view size and 64-view limit (AddView), the 141.0 clamp (SetFov), the camera
   FOV offsets +0x2D0/+0x2D4 (BuildProjection).
3. **Follow the calls:** from one anchor, find the rest by structure. AddView makes exactly one call to
   DeriveRenderView, which calls BuildProjection. SubmitFrame calls CopyFrameViews. Each step is checked
   against the function boundaries in the exe's own unwind table (.pdata).
4. **Check before hooking:** each found function must pass a shape test (size range, expected callees),
   or it is not hooked.
5. **Safe off:** if anything is missing, VR camera changes stay off (as now) and the log names the
   function that was not found.

### 2. Cleaner places for the head pose

- **Camera callback list** (`[0x5459A90]`): the game calls each entry with the camera just before the
  main view is built, after its own camera update. Writing the eye pose here replaces the current
  "after 0x244BA40 returns" timing trick (EarlyEyePose) with a point where the engine expects changes.
  Detail, culling and the view all see the same pose.
- **View-list callback list** (`[0x545AA38]`): runs on the finished frame list before the renderer copy.
  This replaces the CopyFrameViews hook for any final per-frame fix-up.
- Both are plain arrays of function pointers with a count. Adding an entry is a data change in memory
  (no code patching). It must be added and removed on the game thread to avoid racing the loop.

### 3. Built-in asymmetric projection

BuildProjection already supports a horizontal lens shift (camera +0x12C/+0x134). Each eye of the Quest
has an off-centre field of view. The game's own shift could replace the projection overwrite in the
BuildProjection hook. The exact formula of the shift needs a test with known values.

### 4. Detail level and the wide culling angle

DeriveRenderView scales the detail level by tan(camera FOV / 2) / tan(setting FOV / 2), but only when the
flag byte `[0x50D7899]` is set. If the flag is set, the 150° culling angle makes every object look about
5 times smaller to the detail system, so it picks low-detail models. The End-key test changed only the
shadows, which suggests the flag is off. A one-line log of the flag and view+0x28 settles it. If it is on,
writing the real eye-FOV ratio into view+0x28 after DeriveRenderView fixes the detail without
touching culling. This may also be behind the trees that "wipe" between detail levels.

### 5. Both eyes in one frame (true synchronized stereo)

What the engine allows:

- The view list holds up to 64 views, and many systems already loop over all views.
- Off-screen cameras (step 6) render full scenes into textures every frame.

Candidate approaches, best first:

| Approach | Idea | Risk |
|---|---|---|
| A. Second main view | Call AddView a second time in FrameSetup with the right-eye camera and the main flags 0x3F7C013. | Unknown how the renderer picks "the" main image. DLSS, Streamline HUD buffers and TAA history are per main view. It may draw only one, or crash. |
| B. PIP eye camera | Register the right eye as a PIP camera and copy its texture to the headset. | Updated after mapping pass 2: PIP views have a full parallel pipeline with their own TAA and DLSS (section E). Now the most promising route; texture size and HUD handling still to check. |
| C. Keep alternating eyes, improve them | Use the cleaner hook points, game-side projection and reset the TAA history per eye. | Low risk. Motion stays at half rate per eye. |

Experiment plan for A: behind a diagnostic switch, add the duplicate view, log the view count and flags
the renderer sees, and capture which render targets are written (F8 snapshots). If the second view
renders anywhere, find where the main output is chosen (UploadViewConstants callers pass a view index).

## Mapping pass 2: what is now known for certain

Everything in this section was read in the decompiled code (`out2.c` to `out4.c`) or in the exe's string
and data tables. Items marked **runtime** can only be confirmed with a logging build.

### A. The camera record (0x380 bytes)

The camera object (`cd`) is copied whole into each view at view+0x44. Fields found:

| Offset | Meaning | Source |
|---|---|---|
| +0x00 | World matrix 4x4 (position at +0x30/+0x34/+0x38) | DeriveRenderView, AddView |
| +0x40 | View matrix 4x4 (inverse of world, built by 0x244BA40) | CamView |
| +0x80 / +0x84 | Near / far plane | 0x23BD730 writes +0x80; projection reads both |
| +0x88 | Frustum point count (set to 4) | 0x23BD730 |
| +0x8C..+0xA8 | 4 corners of the near-plane window (x, y pairs) | 0x23BD730 |
| +0x12C / +0x130 | Near-plane window left / bottom | 0x23BD730 |
| +0x134 / +0x138 | Near-plane window width / height | 0x23BD730 |
| +0x144 / +0x148 | Screen size used for pixel scale (+0x2DC / +0x2E0 = size / window) | 0x23BD730 |
| +0x2CC | Camera id (-1 = none), copied into the view | AddView |
| +0x2D0 / +0x2D4 | Horizontal / vertical FOV in degrees | BuildProjection |

`SetAspect` 0x23BD730 (camera, near) rebuilds the near-plane window as a centred rectangle from the two
FOVs. BuildProjection then adds a horizontal shift of (2 x left + width) / width. So **an off-centre
(asymmetric) frustum is built in**: write left (+0x12C) and width (+0x134) after SetAspect. It only shifts
sideways; there is no vertical shift. The Quest's lenses are also slightly off-centre up and down, so
vertical asymmetry still needs our projection override (or a small symmetric widening).

### B. The view record (0xAB0 bytes) and the view list

The view list: 64 views at list+0x08. Count at list+0x2AC08. Then an array of 64 camera positions (12 bytes
each) used to share work between views at the same spot, with its count at list+0x2AF10. The main view's
detail scale is saved at list+0x2AF14. A second count at list+0x2AF18 is read by the visibility system.

| Offset | Meaning |
|---|---|
| +0x00 | 64-bit view flags (see C) |
| +0x08 | View kind, 3 by default (set from the last AddView argument when flag 0x80000 is set) |
| +0x0C | Camera id byte (camera +0x2CC) |
| +0x10 | Unique view id (new id for flags 0x10/0x20), then two 16-bit target slots |
| +0x14 | Option bits: 2 and 4 come from the PIP camera entry |
| +0x18 | Flags as passed to AddView |
| +0x20 | Maximum distance, 2,000,000 by default |
| +0x28 | Detail (LOD) scale (see D) |
| +0x3C / +0x3D | Shared-position index / view index |
| +0x44..+0x3C3 | Camera copy (section A) |
| +0x3C8..+0x3D8 | Optional clip plane and its on/off byte |
| +0x3EC | View matrix |
| +0x42C | View matrix with the position removed (camera-relative rendering) |
| +0x46C | Projection |
| +0x4AC | Projection copy |
| +0x4EC | Inverse projection |
| +0x56C / +0x5AC | View x projection (and copy) |
| +0x62C / +0x66C | Camera-relative view x projection: this frame / last frame (picked by UploadViewConstants) |
| +0x6AC | Camera position |
| +0x6C0 | Upscaler jitter phase (main view) |
| +0x744 / +0x7C4 | Two pairs of 4x4 matrices, also picked by the this-frame/last-frame flag |
| +0x844..+0xA04 | Last frame's matrices for motion vectors (copied in FrameSetup) |
| +0xA84 | "Moved more than 2 m" byte |
| +0xA85 | **History reset** byte (TAA/motion-vector history is thrown away) |
| +0xA88 | Camera movement since last frame |
| +0xA94 | Camera angles in radians |
| +0xAA8 | PIP camera index (for PIP views) |

The matrix builder 0x1FA8590 sets flag 0x4000000 when the matrices are valid.

### C. View flags (what is certain)

| Bit | Value | Meaning, from the code that sets or tests it |
|---|---|---|
| 2 | 0x4 | Shadow or depth-only view. The list keeps these after all the others (0x1FA9B70). |
| 4 / 5 | 0x10 / 0x20 | Gives the view a new unique id each frame (main view has 0x10). |
| 6 | 0x40 | PIP view with full post-processing (PIP entry bit 0x40). |
| 11 | 0x800 | Set by AddView when a global render mode is on. The list then gets bit 4. |
| 12 | 0x1000 | Skip the frustum-plane rebuild (0x23BF880). |
| 16 | 0x10000 | PIP view without PIP option bit 2. |
| 19 | 0x80000 | The caller sets the view kind (+0x08). |
| 21 | 0x200000 | PIP view using the global far distance (entry bit 0x10). |
| 22, 23, 18 | 0xC40000 | PIP "full quality" set (entry bit 0x40, or a global debug byte). |
| 26 | 0x4000000 | Matrices built (set internally). |
| 31 | 0x80000000 | The list gets bit 8. |
| 33 | 0x200000000 | PIP view with a 2500 m far plane (entry bit 0x20). |
| 40 | 0x10000000000 | PIP entry bit 8 (meaning unknown). |

Flag sets in use: main **0x3F7C013**; PIP base **0x43**; shadow/light views include 0x4; special views
0xD480003404, 0x5400002404, 0x5400000284; probe view 0x80000080000. The main-only bits (14, 15, 17, 20, 24,
25) switch on main-view features. Which feature each one switches on is not named anywhere in the exe (the
game has no flag-name strings). **Runtime:** a logging build can list every view with its flags each
frame, and toggling one bit at a time shows what it does.

### D. Detail level and field of view

- DeriveRenderView: view+0x28 = tan(camera FOV / 2) / tan(base FOV / 2) when flag byte `[0x50D7899]` is set,
  else 1.0. The base FOV is the settings object field +0x3E0 (the `Video.CamBaseFovHorizontalDeg` setting).
- The GPU visibility pass has its own constant **`VIS_MAIN_CAM_FOV_DISTANCE_SCALE`**: distances for
  culling/detail are scaled by the main camera's FOV. This is probably what lowers tree detail when the FOV is
  wide (our 150° cull FOV, square resolutions). **Runtime:** the value and the flag byte.
- `useFovCorrection` and `fov_compensation` are per-object options in model data (0x1F4A75F, 0x1DF6AA2).

### E. PIP cameras: the engine's built-in second render

- "PIP" (picture-in-picture) cameras are extra cameras rendered into textures every frame, for example
  mirror screens and screenshot cameras (`GsPipCameraRenderer`, `ScreenshotPipCameraRenderer`,
  `render/pip_camera`, shader `shader_pip_mirror`).
- The registry is at `[0x5409688]`. Entries are 0x50 bytes: option bits (+0x00), camera pointer (+0x08),
  near/far overrides (+0x14/+0x18), texture index (+0x4C). `RegisterPip` 0x1754CA0 adds or removes one.
  `AddPipView` 0x17540A0 turns an entry into a view.
- To the engine, every view is a "camera". AddView's list-full error says "PIP camera cannot be created,
  because camList is full", so the main view is simply camera 0 of the same list.
- The renderer has a **complete parallel pass family for PIP views**. Each main pass has a `PIP_` twin:
  `PIP_RENDER_VIEW`, `PIP_TAA`, `PIP_DLSS_UPSCALE`, `PIP_FSR2/3_UPSCALE`, `PIP_XESS_UPSCALE`,
  `PIP_SSAO_UPSCALE`, `PIP_SSR_*`, `PIP_FOG_VOLUMES_*`, `PIP_CLOUDS_*`, `PIP_AERIALS_UPSCALE`,
  `PIP_LIGHTSHAFTS_TAA` and more. So a PIP view gets the full pipeline with its own TAA and upscaler history.
  It is not a cheap mirror render.
- FrameSetup always registers two internal PIP entries from the main camera (option bits 0x40 and 2),
  then loops over all active entries.

**What this means for both eyes per frame:** the right eye can be a PIP camera that follows the main
camera with an eye offset. The engine then renders it in the same frame with its own TAA and DLSS, into a
texture we copy to the headset. This is the most promising route, because it uses a path the engine already
runs every frame. Open questions (**runtime**): the PIP texture size and format, whether HUD-less buffers
and frame generation ignore PIP views, and how much a full-size PIP costs.

### F. Renderer facts

- DLSS is used through NGX directly (`NVSDK_NGX_Parameter_SetUI`). The wrapper object (vtable 0x3A28988,
  create 0x2060610) owns its own feature handle, so the code allows more than one DLSS instance. Frame
  generation (DLSS-G) goes through Streamline (`slSetTag`, `slSetConstants`, `slEvaluateFeature`, loaded at
  0x22355E8 into a wrapper object at +0x48/+0x50/+0x58).
- Main TAA uses ping-pong history textures (`TAA_PREV_FRAME_0/1`). History is thrown away when view+0xA85
  is set (camera cut). With alternating eyes, the history of one eye is blended into the other. This is part
  of the shimmer, and the PIP route avoids it.
- 0x1E82AD0 is not a renderer: it is a camera path recorder and player (debug tool).
- The visibility and streaming system (0x1FC86A0) loops over all views generically, so extra views get
  objects streamed and culled for them.
- 44 functions index the view list by its 0xAB0 size and 59 read its count (lists in the scan output).
  They are generic loops; none treats view 0 specially in the parts read so far.
- `Video.Stereo3D` exists as a setting (registered at 0x18B2E0, copied into the video settings struct at
  +0x3D by 0x21F7E20). It looks like a leftover from older console 3D support; no stereo render code was found
  behind it. **Runtime:** check what changes if it is switched on.

### G. Camera logic

The game's script reflection gives the names (field offsets are set in data files, not code):

- Camera controllers: `RbCockpitCameraController` (cab), `RbVehicleCameraController` (chase),
  `RbVehicleCinematicCameraController`, `TpsCameraController` (on foot/free), `gsSIMPLE_CAMERA`,
  `UI_3D_CAMERA_BASE` / `UI_3D_CAMERA_HUSKY` (menu 3D scenes), `CameraCrane`, `PropCamera`.
- Cab camera settings (`RbCockpitCameraParams`): `angleLerpFactor`, **`eyeOffset`**, `rotationLimitsX/Y`,
  `forwardLeanDistance`, `forwardAngleOffset`, `leftSideRearView`, `rightSideRearView`, **`elasticParams`**
  (bounce on bumps), **`stabilizedRotationParams`** (horizon smoothing), `followParams`, `collisionRefine`.
  Script methods: `Rotate`, `SetRotation`, `SetForwardLean`, `IsRearViewActive`, `UpdateTransform`,
  `SmoothUpdateTransform`, `ForceUpdateTransform`, `GetTargetRotation`.
- Camera shake is a separate system (`EcsSystemCameraShakesAccumulator`, procedural shakes, `fovShake`).
  For VR comfort it can be muted at the source instead of being filtered afterwards.
- The camera class with `SetFov` (vtable 0x396D518, 40+ methods) is the game camera itself. RTTI class names
  are stripped from the exe, so the classes are identified through these reflection names.

### H. Still unknown after this pass

1. What each main-only view flag switches on (needs the per-bit test).
2. The PIP texture size/format, and whether a PIP can render at headset resolution.
3. How HUD-less buffers and frame generation treat PIP views.
4. The runtime values: flag byte `[0x50D7899]`, `VIS_MAIN_CAM_FOV_DISTANCE_SCALE`, `Video.Stereo3D`.
5. The field offsets of the cab camera settings (they come from data files).

All five need the logging build (it only reads values and changes nothing), not more code reading.

### I. Logging test results (session 2026-12-05 10:05, logs in docs/logs_research1)

Read-only logger `src/proxy/research.cpp` ([Research] Enabled=1, F10 = snapshot). Played: cab, chase camera,
F5 off/on, map, pause menu; 4 snapshots taken. The game ran normally (46 FPS, logger cost about 0.1 ms).

| Question | Answer |
|---|---|
| FOV detail-scale flag `[0x50D7899]` | **On (1)**. Base FOV setting = 75°. |
| Detail scale (view+0x28) | **VR: 1.79** (main camera FOV 108° x 110°). **Flat (F5 off): 0.74** (FOV 59°). In VR the detail system treats every object as about **2.4 times farther away** than in normal play, so it picks lower-detail models. This confirms the low-detail tree cause; the "Details" setting only made up for it. |
| `Video.Stereo3D` | 0 (off). Not used. |
| PIP cameras in normal play | **None.** The PIP list and its texture slot table were empty the whole session, and the two internal PIP entries in FrameSetup were not active. PIP is a dormant system here (truck without screens, no photo mode used), so its texture size could not be read. |
| Views per frame | Always 1 main view + 3 or 4 shadow cascades + 1 distant shadow view (4 to 6 in total). No other views appeared in the cab, chase camera, map or pause menu. |
| Main view | flags 0x7F7C013 (0x3F7C013 passed + 0x4000000 "matrices built"), kind 3, near 0.1, far 250000, max distance 2,000,000, symmetric window, screen 2160x2160 (headset resolution as set in the game). |
| Shadow cascades | flags 0x424001004 (passed 0x420001004): shadow bit 0x4, bits 12, 29, 34; orthographic; centred on the main camera; 0.1 to 10000 m. |
| Distant shadow view | flags 0xE0424001404 (bit 9, 0x200, switches on and off = refresh frame); fixed position far along the sun direction. |
| History reset (view+0xA85) | 0 in every sample, also during alternating-eye VR: the TAA history is never thrown away, so each eye blends with the other eye's last frame. |
| view+0x14 | Not a PIP-only field: 0xFF on the main view, 0x29/0x5B on shadow views. |
| view+0xAA8 | Only meaningful for PIP views (garbage otherwise). |

**What this changes in the plan:**

1. **Tree detail fix (new, simple):** after DeriveRenderView, write the main view's detail scale back to
   what normal play uses (0.74 at the game's FOV, or tan(eye FOV / 2) / tan(75° / 2) for the real eye),
   instead of the 1.79 the wide culling FOV produces. Culling stays wide; only the detail choice changes.
   Make it a setting (`DetailScale`) so it can be tuned.
2. **PIP route for both eyes:** still possible, but the system has to be started by us (register an
   entry and texture slot), since the game does not use it in normal play. That is more work and more risk
   than first thought. The first step would be a test that registers one PIP camera and only logs what the
   engine does with it.
3. **Alternating-eye shimmer:** confirmed that history is never reset between eyes. Setting view+0xA85 on
   the eye frames is a cheap experiment (sharper motion but the TAA restarts every frame, so the image may
   alias). Better: give each eye its own history, which the PIP route would do.

### J. Detail fix and A/B test (docs/logs_detail1, docs/logs_abtest1)
- **Detail fix (`DetailFix`, F9):** after derive, view+0x28 is multiplied by tan(gameFov/2)/tan(eyeFov/2), so the 108-degree eye FOV no longer lowers model detail (1.79 -> 1.30 at game FOV 90; about 1.0 at FOV 59). The user confirmed a clear difference.
- **Trees F9 doesn't change:** most likely they have no lower-detail model (the user sees them look the same at every distance).
- **A/B test:**
  - End cycled the culling widening 150/170/130/off. Only edge culling changed, not detail, so the GPU VIS pass (`CB_PASS_VIS`, `VIS_MAIN_CAM_FOV_DISTANCE_SCALE`) isn't driven by the widened camera-object FOV in a visible way.
  - Home cycled all camera-write modes, including mode 2 (no camera-object write). No visible detail change, so model detail comes from the per-eye RenderView (view+0x28 and position), not the camera object.
  - The earlier impression that detail follows the mouse camera came from the unchanged trees. Resolved: the user confirmed it looks fine.
- **Side findings:** `0x2996B90` is only a matrix validity check (NaN/affine), not a detail system. `0x23C0D50` builds the camera's frustum corners and planes (callers 0x1300C20, 0x130131C, 0x1309D40, 0x23BF880). Imposter and density LOD distances (`imposterLodDistance`, `densityLodDistance`, `maxLodDist`) are per-asset settings.

### K. PIP experiment 1 (docs/logs_pip1)
- **Switch:** byte exe+0x5452B58, read only by FrameSetup (0x1A7D25E) and passed to `RegisterPip` as "add" every frame. Setting it to 1 makes the engine register PIP entry flags 0x40, camera = GetCamera(0), render target `pip_rt_%dx%d_%d` sized from `[0x5909248]+0x3C` (the game resolution, rounded up to 8), format field 0x1B. Setting it to 0 unregisters it.
- **Result with the switch on:**
  - A PIP view appeared right after the main view: flags 0x4C50043 (full post-processing set), 2160x2160, FOV 141 (the camera object's widened culling FOV, since PIP copies the camera object).
  - It came with its own 4 extra shadow cascades (id 1). Their position and projection were still zero/inf when the dump was taken.
  - One texture slot: 0x870 x 0x870 = 2160x2160.
  - The D3D12 resource was not found within 2 pointer levels of the engine texture object, so the layout needs a deeper search.
- **Cost:**
  - FPS went from about 35 to 30-33, but every frame took over 25 ms, and the user reported it getting very choppy after a while.
  - After switching off, FPS dropped to 7-9 and stayed there. This is most likely GPU memory overflow from a second full render-target pipeline at 2160x2160 (the engine itself logs a GPU-memory warning when it creates one). The memory is apparently not given back on unregister.
- **Conclusion:** the engine renders a second full view in the same frame, so the route is real. Memory is the limit at 2160x2160.
- **Next steps:**
  - Test at a smaller game resolution.
  - Make the PIP carry the other eye (hook `AddPipView`, override in `Hook_Derive`).
  - Find its D3D12 texture to show it in the headset.

### L. PIP experiment 2 at 1600x1600 (docs/logs_pip2, research.log only; rcvr.log was locked by the running game)
- **Card:** 7895 MB dedicated, but the OS budget for the game was only about 4.9 to 7.1 GB (Quest Link and others share it).
- **Memory use:**
  - Before the PIP: about 4.08 GB of a 5.2 GB budget, with about 0.94 GB already in system memory.
  - PIP on: +0.11 GB (to about 4.2 GB), slowly rising to 4.36 GB over 2 minutes. Never over budget.
  - PIP off: back down to 4.25 GB, so the memory is released.
- **Frame rate** (from the frame counter in the 15 s summaries):
  - Before: about 63 FPS.
  - PIP on: about 39 FPS, slowly falling to about 32.
  - PIP off: about 60 FPS again (recovered, unlike at 2160).
- **Conclusion:**
  - The 2160 choppiness was the size, most likely memory pressure. At 1600 the PIP is stable and cleans up.
  - A second view costs about as much as the main view. Both eyes per frame at about 38 FPS beats today's alternating 63 FPS, which is only about 31 full stereo pairs, and has no alternating shimmer.

### M. Finding the PIP picture (tests pip3/pip4)
- **Finder:** a `CreateRenderTargetView` hook (device vtable slot 20), armed for 6 s after the switch goes on, recorded 14 new 1600x1600 8-bit render targets: formats 28 and 29, many with flags 0x21 (simultaneous access, i.e. aliased transient pipeline targets).
- **pip3:** F8 read them back and the GPU device was removed on the first one (Present returned 0x887A0005). The logs of that session were later overwritten by mistake. The result is recorded here.
- **pip4:** only the resource with format 27 (R8G8B8A8_TYPELESS, created by the engine texture manager, flags 0x1) was kept, which matches the PIP entry's format field 0x1B.
  - Read back assuming RENDER_TARGET state: no problem. Saved as docs/logs_pip4/snap_113211_pip_00.png.
  - The picture is a full tonemapped scene with no HUD, from the seat camera at the widened 141-degree FOV.
- **Next (PIP stereo build):**
  - In PIP stereo mode the main view is always the left eye.
  - `Hook_AddPipView` (0x17540A0) marks the PIP's derive, and `PipDerive` gives it the right eye's camera and the same symmetric frustum, with its record in `g_ringR`.
  - At present the PIP render target is copied to the right eye swapchain with the same seq.

### N. PIP stereo headset tests (docs/logs_pip5, docs/logs_pip6)
- **It works end to end:** every frame the PIP view got the right eye (same projection as the main view, position offset by the IPD), and its render target was copied to the right eye swapchain with the same seq.
- **Frame rate:** about 37-45 FPS, against about 48-60 alternating. Mod present cost rose to 3-7 ms (two swapchain waits/copies per frame).
- **Image differences reported by the user:**
  - The right (PIP) eye is darker, so the main view looks overexposed next to it.
  - The right eye looks "a tad lower", although the view numbers (projection, window, height) are identical.
  - Foliage shimmers in the PIP eye.
- **Main-only view bits** (14, 15, 17, 20, 21, 24, 25, one at a time and all together) added to the PIP view's flags: no visible brightness change, only glitches. So the difference lives in the PIP pass family itself (its own exposure/TAA settings), not in the view flags.
- **User verdict:** looks better with F11 off (alternating eyes).
- **Status:** route proven but not better yet. Matching would need the PIP pass family's exposure and TAA settings (`PIP_TAA`, eye adaptation) found and aligned with the main view. Kept behind the test keys (`[Research] PipTestKey`/`PipFlagKey`, off by default).

## Files

- Decompiled output: `C:\tools\ghwork\out1.c` (hooked functions), `out2.c` (FrameSetup, SubmitFrame,
  AddView callers).
- Ghidra headless needs these Java options in this sandboxed app (the settings and cache folders moved out
  of AppData):
  `-Duser.home=C:\tools\ghwork\home -Djava.io.tmpdir=C:\tools\ghwork\tmp -Dapplication.settingsdir=C:\tools\ghwork\config -Dapplication.cachedir=C:\tools\ghwork\cache`.
  Import once with `-import rc.exe -noanalysis`, then later runs use `-process rc.exe -noanalysis -readOnly`.
