# Changelog

## 1.0.7 (2026-12-31)

### Gameplay & Precision Aim (All Regions)

- **Restored original Xbox vehicle, tire, and occupant hit detection.** Removed the Beta 6.5 through-hull occupant raycast overrides (`sub_001547D0`, `sub_002169E0`, `sub_001462B0`) that could redirect Precision Aim tire shots onto seated suspects inside multi-passenger vehicles and cause neutralized passengers to float away downed. Kept only the local-player 2-raycasts-per-tick unthrottle (`sub_000E92B0`) across US NTSC, PAL, PAL-EU, and PAL-DE.

### Input & Controls (Windows & Linux, All Regions)

- **Fixed Compstat map mouse navigation below 100% mouse sensitivity.** Applied the mouse sensitivity multiplier before the fallback stick deadzone floor (`0.45`) in `ReadKeyboardMouse()`, keeping the pause map cursor responsive across the full `10%–400%` sensitivity range.
- **Added rebindable keyboard keys for weapon group and weapon cycling.** Added `1` (`Weapon group up / camera`), `2` (`Weapon group down`), `3` (`Previous weapon`), and `4` (`Next weapon`) to both the Launcher and F10 Controls menus, while keeping Mouse Wheel and Arrow keys working as before.

## 1.0.6 (2026-12-31)

### Input & Controllers (Windows & Linux, All Regions)

- **Fixed controllers stopping after the title screen with virtual drivers (e.g., Sunshine / ViGEmBus) installed.**
  - Automatically promotes a controller on ports 2–4 into port 1 on a fresh digital button press edge when port 1 has no button pressed (e.g. empty or occupied by an idle virtual gamepad), ignoring analog axes so resting pedals, throttles, or drifting secondary devices cannot steal port 1, and refreshes controller prompt glyphs immediately.
  - Ignores zero-delta raw mouse packets (`dx == 0 && dy == 0 && wheel == 0`) in `ApplyMouseDelta()` so virtual mouse keepalives do not suppress gamepad input.

### Gameplay & Precision Aim (All Regions)

- **Fixed Precision Aim tire shots hitting passengers instead of tires.** Updated the vehicle-occupant raycast hook (`sub_002169E0` / `sub_001462B0` across US NTSC, PAL, PAL-EU, and PAL-DE) to test the vehicle first, enforce the cabin window-sill height floor even when aiming downward, compute true world-space matrices for child occupants, and gate retries on the vehicle entry height so shots into tires, bumpers, or lower doors never steal hits onto seated passengers.
- **Improved Precision Aim blue-reticle tire hit registration.** Tracked non-character vehicle sub-parts (such as tires) targeted by the Precision Aim camera raycast (`sub_001547D0`) so weapon-muzzle bullets aimed at a blue-reticle tire are not truncated by the surrounding wheel arch / fender hull before reaching the tire.

## 1.0.5 (2026-12-20)

### Graphics & Rendering (All Regions, Direct3D 12 & Vulkan)

- **Root fix for flickering sky/cloud layers.** The original Xbox cloud renderer (`sub_0014FF10`, called immediately after translucent bucket `0xFF`) emitted 3D world-space spherical cloud normals and marked its material lit (`mat.flags |= 0x80`), yet only uploaded the WVP matrix without uploading world-space directional lights or ambient (`c[180..186]`). As a result, the clouds inherited stale pedestrian head-space light directions (`L0/L1/L2`) and either lit or zeroed intensities (`i0/i1/i2`) from preceding translucent draws (and layer 2 inherited `ambient = 1` from layer 1's material reset), causing the cloud layer to flicker bright and dark as pedestrians or unlit sprites rotated or entered/left view. Fixed at the guest cloud renderer by uploading the renderer's world-space directional lights and ambient (`sub_00245E10` with `flags = 0x40` to keep fog off) before each cloud layer across US NTSC, PAL, PAL-EU, and PAL-DE, and removed the superseded partial GPU-side workaround from the Direct3D 12 and Vulkan backends.

### Gameplay & 60 FPS Timing (All Regions)

- **Fixed Taxi Driver (`CabbieTaxiDriver`) fare pickup lockups.** Each fare's one-shot `"hailCab"` query (200 m radius) could fire while the controller was still in `start`, `DriveFare`, or `DropoffFare` — dropping the query permanently — and `DropoffFare` never cleared `currFare` after a drop-off, leaving later fares impossible to pick up. Kept `currFare` synchronized to the closest valid unpicked-up fare while `CabbieTaxiDriverCtrl` is in `pickupFare`.
- **60 FPS on-foot camera & jump/vault timing fixes (including *Sour Candy*).** Fixed eight remaining tick-rate-dependent routines so rooftop platforming, hurdles, and chase cameras behave identically to 30 FPS across US NTSC, PAL, PAL-EU, and PAL-DE:
  - Paced `JumpAction::Update` (`sub_000E03A0`) and `DiveAction::Update` (`sub_000E37C0`) jump-cooldown decrements to 30 Hz.
  - Scaled pre-takeoff hurdle/vault alignment pull (`sub_000DCC00`) by `world_step` so total XZ convergence matches 30 FPS instead of over-pulling at 60 FPS.
  - Scaled on-foot camera auto-align / yaw smoothing (`sub_00022E90`), obstruction hold timer (`sub_00028C50`), distance spring (`sub_00022970`, fixing 2× double-scaling), pitch-recenter movement threshold (`sub_000214B0`), and target-transition ramp step (`sub_000201C0`) to match 30 FPS behavior.

## 1.0.4 (2026-12-19)

### Stability & Memory Lifetime (All Regions)

- **Fixed long-session 12-byte slab pool (`0x41DC90`) double-free crash.** Fixed four original Xbox engine bugs that could decrement a 12-byte slab's `used_count` an extra time and prematurely `RtlFreeHeap` a slab still holding live entity/inventory list nodes (manifesting hours into a session as a corrupted `Comp8F0` weapon inventory node during world teardown):
  - **Animation blend layer aliasing (`sub_002101D0` / `sub_00210330`):** Swap `TrackState` payloads (preserving `next` links) when removing a middle blend layer instead of shallow-copying the next layer onto it while leaving both layers linked with the same owned tracks pointer.
  - **Dangling `TrackState` buffer pointer (`sub_0020CCF0`):** Clear the freed tracks pointer (`+0x04`) and capacity (`+0x09`) after freeing the sub-track array.
  - **LOD chain self-loop double-free (`sub_0021C920`):** Skip freeing self-loop sentinels (`old_next == cur`) on subsequent LOD levels and stop advancing when `new_next == 0`.
  - **Stale list iterators & unlink-after-callback (`sub_0023C310`, `sub_001DCFA0`, `sub_0023C150`, `sub_0021FCC0`, `sub_0021FD20`):** Advance active list iterators whenever a node is unlinked mid-traversal (such as cutscene/interior pedestrian removal, hazard triggers, camera reordering, or child destruction) and unlink nodes before invoking callbacks or destructors.
- **Improved Windows crash dump diagnostics.** Capture guest inventory, list-node, and `0x41DC90` pool pages on `0x1A0150` indirect-call breakpoint traps in `WriteGuestCrashPages`.

### Gameplay

- **Fixed Taxi Driver fare pickup detection.** Poll `CICabbieCtrl`'s `pickupFare` rule every script tick instead of every 20 ticks so cabs moving at normal street speed do not pass through the 4 m pickup radius between checks.

## 1.0.3 (2026-12-15)

### Graphics & HUD Fixes (Direct3D 12 & Vulkan)

- **Fixed flickering skybox/cloud layer.** Restored the frame's world directional light intensities (`c[181/183/185]`) on the alpha-blended cloud draw when a preceding unlit prop clobbered them to zero (an original Xbox engine state-leak bug that caused the sky to snap dark and bright as unlit props entered and left the view).
- **Fixed ultrawide elevator floor-select panel alignment.** Added a tall side-panel check (`w >= 15%`, `h > 35%`, `y_hi > 45%`) to `menu_frame_` so the elevator floor-select panel keeps its arrows, floor box, and button aligned with the panel instead of shifting individual elements onto the ultrawide edge.

## 1.0.2 (2026-12-13)

### HUD & Subtitle Alignment (Direct3D 12 & Vulkan)

- **Dual-wield weapon HUD alignment.** Extended the top-right `top_band` anchor cutoff from `72%` to `64%` width so both dual-wield weapon icons and both ammo arcs shift to the top-right edge together instead of separating the left weapon from its ammo arc.
- **Subtitle separation fix.** Lowered `bottom_glyph`'s vertical threshold from `80%` to `72%` height and gated its left-edge minimap exclusion on an active minimap (`minimap_active`) so cutscene and gameplay subtitles stay intact and centered without splitting on the left.
- **Top-left hint boxes & `OBJECTIVE` overlap fix.** Raised `hint_box`'s width cap to `72%` so wide `HINT:` banners anchor cleanly to the top-left corner, and cleared the hint-box latch immediately after its enclosed glyphs finish so later centered `OBJECTIVE` banners and street signs never get swallowed into the top-left HUD.
- **Top-left phone & lower-right car damage bar alignment.** Extended the top-left corner-icon band to `45%` height so tall icons like the Motorola flip phone anchor to the top-left corner, and kept `bottom_glyph` capped at `72%` width so the `1×28` red left-side car damage bar shifts right with the car icon.
- **Interrogation overlay alignment.** Lowered the tall vertical-overlay `lo` bound from `12%` to `4%` width so the interrogation meter latches `menu_frame_` and keeps its `NEGOTIATE` / `ABUSE` prompt boxes and endcaps aligned.

## 1.0.1 (2026-12-12)

### Regional Support

- **German PAL (`TrueCrimeNYCPALDE`) support.** Added full support for the German PAL Xbox release alongside US NTSC, European PAL (Fr/Es/It), and European PAL (other) across Windows (Direct3D 12 & Vulkan), Linux/SteamOS, the launcher, built-in updater, and RecompLauncher (`assets-pal-de/`, `settings-pal-de.toml`, `hdd-pal-de/`).

### Graphics, HUD & Rendering (Direct3D 12 & Vulkan)

- **Unstretched HUD & circular radar by default.** Gameplay HUD and menus now keep their native 1:1 proportions (`17:12` aspect) on 16:9 and ultrawide displays by default so the minimap radar is a true circle, with depth-mask shift tracking keeping minimap road lines aligned and corner HUD elements anchored cleanly.
- **Prevented long centered text from splitting.** Added per-frame centered text-run tracking in `UiSqueeze()` on both Direct3D 12 and Vulkan so long centered objective banners and subtitles (such as German translations split across glyph draws or font atlas pages) stay centered together instead of snapping their trailing letters to the right-edge HUD band.
- **Stronger, cleaner road reflections.** Raised the dry-road planar reflection floor (`1.0`, tunable via `TCNYC_ROAD_REFLECTION` in dev builds) and added reversed-Z oblique near-plane clipping (`sub_0022C1D0` / `sub_00244A90`) across all 4 game builds so below-road geometry no longer occludes or flickers in the reflected view (`TCNYC_ROAD_REFLECTION_CLIP=0` disables in dev builds).

## 1.0.0 (2026-12-06)

**NYC REEDux 1.0.0** graduates out of beta as a full native Windows (Direct3D 12 & Vulkan) and Linux/SteamOS (Vulkan) port of *True Crime: New York City* supporting US NTSC and both European PAL releases.

### Branding, Launcher & RecompLauncher

- **Rebranded to NYC REEDux.** Updated the banner artwork, application icon, window titles, package metadata, and documentation to **NYC REEDux**.
- **RecompLauncher integration & `DataDir` support.** Added `recomplauncher.json` for US NTSC, European PAL, and European PAL (Fr/Es/It), headless `--prepare` and `--game-source` support, unified `DataDir` redirection for saves, settings, logs, crash dumps, custom music, textures, and shader caches across Windows and Linux, and automatic disabling of the built-in updater when managed by RecompLauncher.
- **PAL / PAL-EU RecompLauncher & multi-instance parity.** Unified `settings.toml` loading for NTSC, PAL, and PAL-EU under `RECOMPLAUNCHER_DATA`, fixed the 21:9 aspect ratio preset (`2370`) and `Clear Shader Cache` action to clear both Direct3D 12 and Vulkan caches, checked `--prepare` marker writes on Windows, included `TrueCrimeNYCPALEU.exe` in shared-compiler checks, and forwarded `--instance` to PAL builds.
- **UI & documentation polish.** Aligned Graphics menu/launcher labels (removing stale "experimental" tags on TAA and FSR 3.1/4.1, matching shadow resolution labels), updated `README.md`, `README-LINUX.md`, and `DEVELOPER.md` for 1.0.0, and added DLSS SDK parity checks across NTSC, PAL, and PAL-EU release packaging.

### Graphics & Rendering

- **Fixed axis-aligned particle depth (original Xbox bug).** Mode-0 axis-aligned particle quads (such as blinking subway light coronas) omitted reversed-Z inversion (`1.0 - ndc_z`) in the original Xbox release, pushing distant particles to the near plane and drawing them straight through walls and characters. Fixed across NTSC, PAL, and PAL-EU (`XBE_PARTICLE_DEPTH_FIX=0` restores original behaviour in developer builds).
- **Cutout-before-glass translucent sorting.** Split translucent scene rendering so depth-writing 2-pass opaque-alpha cutouts draw and write depth before semi-transparent glass (such as display cabinets), additive, multiplicative, and fading objects across NTSC, PAL, and PAL-EU (`TCNYC_CUTOUT_BEFORE_GLASS=0` restores original ordering in developer builds).
- **Deferred interior shadows (Direct3D 12 & Vulkan).** Interior projective shadow passes now queue in-order into the deferred scene with a per-frame silhouette texture snapshot on both Direct3D 12 and Vulkan, preventing light switches in multi-light interiors from splitting the deferred scene and re-running full-screen GTAO multiple times per frame.
- **Reversed-Z & near/far depth-edge clamping.** Clamped tiny floating-point overshoots at the depth clip boundary (`q.z` in `[1.0, 1.0001]` and reversed-Z `rz` in `[-1e-4 * w, 0]`) and matched D3D12 `DepthClipEnable` to depth-test state so geometry at the far/near clip edge does not drop out.
- **Windows Vulkan live HDR toggle parity.** Vulkan now handles `WM_DISPLAYCHANGE` (`g_display_changed`) when toggling Windows HDR without requiring a restart, matching Direct3D 12.

### Gameplay, Audio & Stability

- **60 FPS fixed-angle & scripted camera timing.** Recognized fixed-angle gameplay and in-engine scripted cameras (such as the subway train and climbing wall cameras where look input is disabled while tracking a live pawn) so 60 FPS timing stays active across NTSC, PAL, and PAL-EU.
- **60 FPS scripted NPC rule scheduler cadence.** Scaled the script rule clock (`sub_000FC910`) by `world_step / 2` so scripted NPC rule periods run at 30 Hz cadence instead of 2x speed at 60 FPS, fixing shortened catch-up taunt windows and doubled hurdle-jump polling (such as *Sour Candy*).
- **60 FPS NPC jump cooldown.** Held the 40-tick NPC jump cooldown (`sub_00195400`) on odd simulation ticks at 60 FPS so it completes in the original `1.33 s` instead of `0.67 s` across NTSC, PAL, and PAL-EU.
- **DirectSound DSP locking, headroom & status fixes.** Held the mixer lock across DSP execution and headroom reads during audio mix render to prevent races/glitches; kept intermediate DSP summing linear (`[-8, 8]` with `std::isfinite` NaN/runaway guard) so multi-voice interiors don't hard-clip before the output soft limiter; cleared stale voice ear delay history and paused state on `Play`; and reported accurate `DSBSTATUS_PAUSED`, `DSSTREAMSTATUS_PLAYING`, and `DSSTREAMSTATUS_PAUSED` flags in `GetStatus`.
- **Linux thread-safety & Windows crash-handler hardening.** Aligned Linux `Settings` snapshot and save reads with Windows `std::atomic_ref` loads, pre-created `CrashDumps/` at startup to avoid heap allocations inside the Windows SEH exception filter, and gated Linux F3 frame-trace logging on active tracing.

## 0.9.2.6.5 - Beta 6.5 (2026-12-04)

### Streets, Vehicles & Gameplay

- **Neighborhood-varied curb-parked cars.** Parked cars now pick from the civilian cars resident in the current
  neighborhood instead of always spawning the same Crownwig sedan (with lower weights for Crownwigs, delivery vans and
  utility pickups, and excluding motorcycles, taxis, police/emergency vehicles, buses, limos and large trucks).
- **Parked-car pool budget headroom.** The vehicle pool can hold up to 8 rotating models while reserving 3 of its 16
  slots so moving traffic keeps spawning.
- **Complete parked-car body parts.** Cars with SelectionID body parts (such as the Blitzer's roof and rear deck) now
  spawn complete while parked and keep those parts when you get in.
- **Object detail reaches parked cars.** High, Very high and Maximum object detail now keep parked cars at full detail
  as far as moving traffic.
- **Finite `6x` Maximum object detail.** Maximum now uses a finite `6x` range instead of drawing every object at full
  detail at any distance, fixing incomplete LOD 0 parked-car bodies. (`XBE_VANILLA_PARKED_CARS=1` restores original
  parked-car selection, pool budget and LOD behaviour in developer builds.)
- **Improved shooting enemies inside vehicles.** Local-player bullets now bypass the 2-per-tick global bullet raycast
  cap, unmask seated occupant subtrees in `sub_002169E0` so direct bone hits report the occupant rather than the parent
  vehicle, and use a tight `0.22 m` window-height fallback (with downward-shot cabin support) plus a `World::Raycast`
  retry so shots through windshields and windows connect reliably while door, hood, trunk, roof and tire shots stay on
  the vehicle.

### Audio & Controls

- **Up to 128 custom songs in the Music Player.** The sixth **CUSTOM MUSIC** tab now holds 128 songs instead of 35,
  with host-side ratings, car-radio shuffle across both the original 93 songs and all custom songs, and proper band and
  title display in the player and now-playing popup.
- **Legacy custom-song save migration.** Leftover 35-slot custom song entries from older saves are automatically
  migrated and cleared so the car radio only selects valid tracks.
- **Optional HUD toggle for screenshots.** Bind **Toggle HUD (screenshots)** on the launcher's Controls tab or in the
  F10 Controls page to hide the gameplay HUD while leaving pause, frontend and F10 menus visible (`toggle_hud`).

### Shadows & Lighting (D3D12 & Vulkan)

- **Building shadows stay visible behind the camera.** Expanded the building stencil-shadow gather radius (`+90 m`) and
  kept shadow casters active when the camera faces away from a building (`sub_001394D0`).
- **Streetlamp light-pool flicker fix.** Fixed `256×256` shadow-map clear quads writing `alpha = 1.0` into the shadow
  mask target, which previously caused road and sidewalk streetlamp light pools to flicker on and off.
- **Interior & dynamic shadow stability fixes.** Fixed shadow-target `blurred_` / `premul_overlays_` tracking, interior
  shadow depth light-change flushes, D3D12 slot-1 point-clamp sampling, and zero-normal/light guards on shadow
  projection.

### Reflections, Smoke & UI (D3D12 & Vulkan)

- **Wet-road & blurred planar reflection flicker fix.** Suspended stale 3D reflection depth buffer re-attachment during
  the 2D reflection blur pass (`sub_0005E4C0`) so blurred reflections no longer clip out or flicker by camera angle
  and position. Dry-road sheen stays at `0.28` (`TCNYC_ROAD_SHEEN` supports up to `6.0`).
- **Smoke translucency / under-map bleed fix.** Cleared the alpha write mask on 3D translucent scene-RT particle draws
  and excluded translucent billboards from GTAO so smoke no longer makes background geometry translucent.
- **3D crosshair renders over smoke and fire.** Deferred the 3D crosshair render bucket (`0`) until after the particle
  pass (`sub_00139880`) so the aiming reticle always draws cleanly on top of smoke and flames.
- **Ultrawide radio text fix.** Sliding car-radio track and station popups and other free-floating top-band text no
  longer split at the ultrawide left cutoff.

### Region Support

- **NTSC, PAL & PAL-EU parity.** All fixes and features apply to the US NTSC disc and both European PAL discs.

## 0.9.2.6.1 - Beta 6.1 (2026-12-02)

### New in Beta 6.1

- **GTAO vertical stripes fixed & full wall/sign AO restored (D3D12 and Vulkan).** Small `j = 0` GTAO steps that
  landed on the center pixel's own depth texel could pass the `1e-6` distance guard via a 1-ULP float32 rounding
  residual and normalize into a spurious `(±1, 0, 0)` occluder, drawing vertical dark lines toward the left and right
  edges of ultrawide screens. Self-samples are now skipped by depth-texel index, the distance guard scales with depth,
  `FastAcos` clamps its input, full AO is restored on vertical walls/signs (`AoWallKeep = 1.0`), and the legacy SSAO
  choice has been removed from the menus (leaving **Off / GTAO**).
- **Car explosion black-plane shadow fix.** Ground-level point lights spawned by exploding cars could blow up the
  shadow projector basis (`~84`, vs `1–25` for clean overhead lights) and fill the entire 256×256 shadow map with
  solid black across roads and sidewalks. Lowered `kMaxFitBasis` to `50.0`, enforced the degenerate-fit guard even
  when **Stabilize night shadows** is off, and prevented rejected explosion lights from being held.
- **60 FPS *Enforcer Duties* taxi spawn fix.** Gated 60 FPS stepping on `CameraActive` so `active == 0` mission-load
  and district-teleport transitions step at native 30 Hz and no longer outrun async street-collision streaming (which
  previously caused rival taxis to spawn unsnapped and fall through the world).
- **Traffic road-node crash fix.** Handled a null road-node pointer in `sub_00072660` (NTSC, PAL, and PAL-EU) when
  a city cell has no road nodes during traffic pathing.
- **Ultrawide HUD at edges polish (D3D12 and Vulkan).** Fixed pause menus splitting, interrogation meter alignment,
  sun/streetlight lens flares snapping the HUD to center, car radio / street-sign text splitting, top-right phone icon
  clipping, bottom-half minimap icons, stencil-clipped minimap road markings, multi-part hint boxes, and the HUD
  starting at 16:9 during transitions before snapping to ultrawide.

## 0.9.2.6 - Beta 6 (2026-12-01)

- **PS2-style car-body and dry-road reflections (enabled by default).** Opaque car paint now reflects the live city
  environment (billboards, neon signs, streetlights) continuously across the roof, hood, trunk, and doors at a
  subtle PS2-matched clearcoat level, and dry asphalt now carries a subtle reflective streetlight sheen.
- **Road markings and decals fixed.** Crosswalks, lane lines, and potholes no longer flicker, overlap inconsistently
  when turning the camera, or break after mission restarts and rain transitions.
- **Dojo mirror fixed.** Lifted the original 4-reflection-per-frame limit for vertical mirrors so all dojo mirror
  panels render at full distance instead of dropping the leftmost panel to a flat quad.
- **Shadow fixes and launcher toggle:**
  - Fixed outdoor NPC shadows back-projecting high up onto shadowed walls facing away from the sun.
  - Added a host-side light-space wall depth pass (D3D12 and Vulkan) for interior projective shadows so dynamic
    character and prop shadows no longer bleed through partition walls onto adjacent rooms and corridors.
  - Fixed stale interior point lights carrying outdoors across door/scene transitions and causing stretched radial
    shadows, and added a **Stabilize night shadows** toggle in the launcher (**Lighting & Effects**) so you can switch
    between smoothed night shadow light transitions and original Xbox behaviour.
- **Keyboard & mouse prompt fixes:**
  - Separated stick-click tutorial prompts (`$INPUT_CROUCH$` -> `C`, `$INPUT_PRECISION_AIM$` -> `SHF`, or the user's
    bound keys) from stick movement (`WASD` / mouse) across NTSC, PAL, and PAL-EU.
  - Fixed driving tutorial prompts showing on-foot keys when in non-chase cameras or tutorial popups, improved keycap
    labels for numpad/navigation/punctuation keys, cleaned up the mouse glyph border, and fixed launcher Controls slot
    editing.
- **Ultrawide improvements:**
  - Added **Keep FMV aspect ratio** and **Ultrawide HUD at edges** toggles in the launcher (**Display**). Edge-anchored
    HUD keeps menus, CompStat, save/load screens, subtitles, and cutscenes centered while moving the gameplay HUD,
    tutorial/hint boxes, and dual-wield weapon icons cleanly to the screen edges.
  - Widened the crowd manager's horizontal visibility/spawn cone (`sub_001B4F20`) on ultrawide displays so pedestrians
    spawn, stay loaded, and upgrade to full models all the way to the ultrawide screen edges instead of culling outside
    a +/-45 degree cone.
- **Ambient occlusion & performance:**
  - Added **Quarter resolution** to **Occlusion quality** (alongside Half and Full) for significantly lighter AO on
    older GPUs, and fixed the F10 / in-game menu stepping order (`Quarter -> Half -> Full`).
  - Capped **Traffic distance** to `1.5x` (removing `2x`, which spawned vehicles too far away).
- **Launcher layout cleanup.** Aligned dropdowns and checkboxes into clean rows across Display, Image Quality,
  Lighting & Effects, Colour, Textures, and Audio.
- Fixed a crash during the **Vertigo** mission opening cutscene caused by a wild read in the light/flare pass when
  the camera was outside the world. The cell bitmap computed its 16x16 index with a signed remainder; a large negative
  camera coordinate produced `0x1FFFFFFF` after the shift and the byte read left guest memory. The remainder is now
  kept in 0..15, the same wrap the bitmap uses.

## 0.9.2.5.21 - Beta 5.21 (2026-11-30)

- Fixed a crash during long free-roam sessions at high **Pedestrian limit** and **Traffic density**. The shared
  character-model pools could fill, causing a scripted vehicle request to dereference a missing body or head.
  The game now reclaims unused models when possible and retries queued requests when a model cannot be loaded.
- Fixed a world-reset crash when a scene node straddled a page boundary and part of it had already been freed.

## 0.9.2.5.2 - Beta 5.2 (2026-11-29)

- Fixed a crash during the Chelsea street race caused by a scene node referencing a freed object.
- Fixed HUD icons that could disappear or display placeholders.
- Fixed bright skyline silhouettes during district transitions and over-bright reflections on interior glass.
- Corrected the direction pedestrians dodge when a vehicle approaches a curb.
- Added Linux crash reports with build IDs and thread backtraces, plus automatic hang reports.
  You can also request a hang report with `SIGQUIT`.
- Added street race selection to the **F9** menu in developer builds.

## 0.9.2.5.1 - Beta 5.1 (2026-11-23)

- **Audio is louder in game: turn your volume down once after updating.** Cutscenes and the intro video no longer
  play far louder than the game and no longer clip. The output now makes up the level the Xbox sound processor
  leaves out, and streamed music and cutscenes play 6 dB higher than before, so gameplay is about 12 dB louder
  than Beta 5 while cutscene dialogue now sits close to gameplay dialogue. Peaks are softly limited instead of
  hard clipped.
- Locker-room and other vertical mirrors show a sharp reflection, with Marcus in it, as on PS2.
- The police garage floor reflections are no longer over-bright and no longer flicker: the game's alpha clear before
  each floor section did nothing when the reflection left alpha blending on (an original Xbox bug), and a nested
  pass dropped the reflection's depth buffer for the rest of the reflection.
- Reflections keep their depth with **Shadow quality** on (Direct3D 12 and Vulkan); before, Marcus and other
  objects vanished from mirrors.
- Wet-road reflections are smoother: the game's strongest blur steps no longer alias.
- Car windows reflect the scene again.
- Police sirens no longer show solid red squares when they flash off.
- Beater Blitzer headlight beams point forward instead of up.
- The fixes apply to the US disc and both European PAL discs.

## 0.9.2.5 - Beta 5 (2026-11-22)

- **Windows Vulkan renderer (experimental).** The Linux Vulkan backend now builds and runs on Windows from the
  same executable. Choose **Vulkan** under **Graphics > Renderer** in the launcher (or set `TCNYC_RENDERER=vulkan`)
  to use it instead of Direct3D 12. It brings the per-draw, streaming and FSR work already measured on Linux, with
  SMAA, TAA, bloom, depth of field, HDR output, MSAA and the ImGui overlay. Vulkan is loaded at run time (no Vulkan
  SDK needed to play), shaderc builds the same HLSL shaders at build time, and FSR 4.1/3.1 use AMD's signed Vulkan
  DLLs.
- FSR 4.1 is now available on Windows Vulkan as well as Direct3D 12 (AMD FSR SDK 2.4; supported AMD GPUs only,
  falling back to FSR 3.1 elsewhere).
- Vulkan parity fixes: the legal page no longer keeps a strip of the previous movie frame in its bottom rows on
  Windows, and it is centred at 4:3 by the renderer rather than by the operating system. Shaders are compiled with
  optimisation enabled (the counterpart of Direct3D 12's `D3DCOMPILE_OPTIMIZATION_LEVEL3`; caches rebuild once), and
  per-texture/target dirty checks skip the dirty-map lock when nothing has changed, as Direct3D 12 already did.
- Vulkan now applies the title's viewport and scissor rectangles to every draw exactly as Direct3D 12 does: the host
  viewport covers the target (the guest viewport transform is already in the shader constants), an explicit scissor
  replaces the viewport clip, an empty scissor clips the draw completely, and both follow the ultrawide HUD squeeze.
  This restores HUD elements the title hides by clipping (the phone icon when there is no call) and keeps the
  ultrawide HUD centred instead of stretched. A clear with no rectangles also clears only the current viewport.
- **Vulkan performance (Windows and Linux/Steam Deck).** Vulkan now keeps two frames in flight, as Direct3D 12
  does: the CPU records the next frame while the GPU draws the previous one, instead of waiting for the GPU at the
  end of every frame. On Windows (RX 7900 XTX, 3440x1440) that wait was 9-14 ms a frame and held Vulkan at about
  44 FPS where Direct3D 12 reached the 60 FPS cap; Vulkan now reaches the cap with no wait. The per-frame upload
  ring, descriptor sets, draw batches, occlusion queries and released resources exist once per frame in flight.
  `TCNYC_VK_FRAMES=1` (developer builds) restores one frame in flight for comparison.
- **Windows Vulkan with FSR 4.1 no longer hangs the GPU.** After 1.5-6 minutes the GPU stopped responding
  (device lost, and Windows reset the display driver). AMD's FSR 4.1 Vulkan upscaler chooses its ML shaders by what
  the GPU supports, not by what the game's Vulkan device enabled, so on an RX 7900 XTX it ran cooperative-matrix and
  8-bit integer shaders on a device without those features. With AMD's upscaler DLL present the device now enables
  every feature it uses that the GPU has (cooperative matrix, 8-bit integers and storage, 16-bit storage, integer dot
  product, synchronization2, descriptor indexing, the Vulkan memory model and subgroup extended types). Direct3D 12
  was not affected.
- **Low latency** now works on Vulkan (Windows and Linux/Steam Deck), not only Direct3D 12: at most one finished
  frame waits for the display. It uses `VK_KHR_present_wait` where the driver has it, otherwise a two-image
  swapchain. The option is shown in the F10 menu and Options > Display on Linux too.
- Windows Vulkan DLSS can be built with `TCNYC_DLSS_VK_SDK` pointed at NVIDIA's NGX SDK (Vulkan headers and
  `nvsdk_ngx.lib`); it is optional exactly like the Direct3D 12 DLSS build.
- **Ambient occlusion remains experimental and off by default.** A captured frame showed the game's own render
  target is clean, so the hard dark line where a contact band crossed a flat wall, sign or billboard came from the
  host AO pass, not game geometry or a shadow. Blur width/depth, radius, strength, MSAA, normal reconstruction and
  R16 precision did not remove it. GTAO and SSAO now keep only half the AO on vertical surfaces (walls, signs and
  billboards), where a band edge has no shape under it and reads as a moving line, so its contrast is halved
  without losing the shading; floors, roads, props and characters keep their full contact shadows.
  `TCNYC_AO_WALL` sets the fraction kept (0 hides walls entirely, 1 is the old behaviour), and
  `TCNYC_AO_FLATS=0` turns the whole test off.

- New **Gamma**, **Brightness**, **Contrast** and **Saturation** display adjustments in the launcher,
  the F10 Graphics menu and Options > Display. All four default to 100%, which leaves the picture
  unchanged; they work in SDR and HDR, and Brightness is a gain so black bars and fades stay black.
- New **Remove cutscene bars** option (F10 and Options > Display, plus the launcher): hides the
  black bars above and below cutscenes and the title screen and shows the whole 3D picture. Off by
  default keeps the game's cinematic framing.
- The launcher starts the game as soon as **HIT THE STREETS** is pressed, before it shuts its own
  window down (a child process on Windows, execv on Linux). A fault while the launcher closes can
  no longer leave the game unstarted. The handoff steps are recorded in `logs/launcher.log`. On
  Windows the launcher then waits for the game to exit, so Steam keeps tracking it: the overlay,
  the Steam Input layout and play time follow the game as before.
- The game code compiled on first launch is built for the PC's own processor, and it is now rebuilt
  when the install moves to a PC with a different processor (an external drive, a new PC or a
  virtual machine) instead of failing to start there.
- Linux and Steam Deck: **Remove cutscene bars** and the city detail settings are saved in
  `settings.toml` again; before, they went back to their defaults on every launch.

## 0.9.2.4.3 - Beta 4.3 (2026-11-19)

- Club Tadow no longer crashes when Hamilton's head is drawn. His head mesh is a single skinned
  record whose skin buffer the game leaves uninitialised, so the four bone indices were garbage
  and the skin pass read far outside the 23-bone palette. The port now gives an invalid head
  record its declared bone before the pass. The head still falls off at the start of the mission,
  as scripted.
- A new Audio tab in the launcher chooses the output mix (Mono, Stereo or Dolby Pro Logic II) and
  can force a stereo 48 kHz output for TVs and soundbars that cut out or play quietly (Windows).
  It can also force a master, music, SFX, ambient, voice and cinema volume mix in place of the
  game's Audio menu levels; music ducking and fades still work. The mix applies to the US and both
  European PAL discs, on Windows and Linux.

## 0.9.2.4.2 - Beta 4.2 (2026-11-18)

- Escape Crazy now keeps its 60 FPS gameplay: Zeke walks to his waiting spot instead of going out
  through the window, the four shower doors unlock reliably once the last shower enemy is defeated,
  and the lower-corridor patrol reaches its waypoint instead of turning on the spot.
- The fixes apply to the US disc and both European PAL discs.

## 0.9.2.4.1 - Beta 4.1 (2026-11-17)

- The European French/Spanish/Italian disc can show its text and subtitles in French, Spanish or Italian:
  choose under Language in the launcher, or set `language` (`english`, `french`, `spanish` or `italian`) in
  `settings-pal.toml`. Voices stay in English. English is the default; the US and other European PAL discs
  have English text only, so the choice is not offered for them.

## 0.9.2.4 - Beta 4 (2026-11-16)

- One launcher detects the supported US NTSC and both European PAL disc builds. Each has its own saves and settings.
  Both European PAL versions are experimental in this release.
- Start `TrueCrimeNYC` (`TrueCrimeNYC.exe` on Windows) for every disc. The two PAL game executables are in the
  `regions` folder; the launcher starts the one that matches your disc, and they share the main folder's game
  files, music, logs and shader cache.
- Release builds ignore the developer diagnostic, trace and tuning environment switches. The player and
  troubleshooting switches in README.md and README-LINUX.md still work; the rest need a developer build.

### Controls
- Rebind the keyboard, mouse and controller from a new Controls tab in the launcher or the Controls page
  of the in-game menu (F10). Keyboard actions take up to four keys, with separate on-foot and driving
  layouts; controller buttons swap with each other. Enter, the arrows and Escape always work in menus.
- Button prompts follow the bindings: keyboard prompts show the bound key, and a remapped controller
  shows the physical button now doing the job, in every prompt style.
- Bindings are saved in `settings.toml` under `[controls]`. The older `reload_key`, `heavy_attack_key`,
  `use_key` and `climb_key` settings are carried over and then replaced.
- Controller aiming uses one radial dead zone across the whole right stick, then a quadratic curve on the
  stick's magnitude, so a diagonal push turns the camera as far as a straight push at the same deflection.
  The original per-axis dead zone made the centre feel uneven; full-stick speed is unchanged. The same curve
  applies while looking around with L2. An `Original` response keeps the Xbox behaviour, and Controller aim
  sensitivity (100-400%) can raise full-stick turn speed.
- Controller aim response and sensitivity, mouse sensitivity and mouse vertical sensitivity are now on the
  launcher's Controls tab, in the F10 menu, and in the game's own Options > Controller tab.
- The camera no longer sticks after looking hard up or down with the controller.

### Audio
- Custom music: songs in a folder you choose replace the Music Player's, by song number
  (`6000.mp3`, `6001.ogg`, `6002.flac`, ...). MP3, OGG Vorbis, FLAC and WAV are decoded by the port, so no
  conversion is needed. Songs go in the new `music` folder beside the game; another folder can be chosen on
  the launcher's Music tab or as `music_folder` in `settings.toml`. Updates never touch the music folder.
- Other songs in that folder are added to the Music Player as new, already-owned songs (up to 35),
  named from the file (`Band - Title.mp3`).

### Launcher
- A Music tab: explains custom songs, opens the music folder, and can point the game at another one.
- Redesigned in the game's night-city look, with every graphics option grouped into sections.
- The launcher recognises both PAL discs from an ISO or extracted folder even in a build made without the PAL game images present. A source build still needs the matching PAL executable to play them.
- Checks GitHub for a newer release and can download, verify (SHA-256) and install it, then restart.
  Settings, game files and textures are never touched. Turn it off on the Play tab.

### Performance
- Windows (D3D12) and Linux (Vulkan): a draw's vertex streams and its index list now go into the upload
  ring as one block instead of one allocation per stream.
- Vulkan: vertex and draw constants are uploaded only when they change, saving about 5 KB of host writes
  per draw; blend factor and stencil reference are set only when they differ.
- Vulkan: targets are found through an address index instead of walking every target up to three times
  per sampled texture; sampler lookups and scene deferral bookkeeping are cheaper per draw.
- Vulkan: CPU-written surfaces upload with a straight row copy when the sizes match (no per-texel
  division, no full-size intermediate), and a read-back takes one submission instead of two.
- Vulkan: scene deferral now runs only with Ambient occlusion on, or when `TCNYC_DEFER_SCENE=1` asks for
  it; with AO off it was pure record/replay overhead.
- Vulkan: creating or reading the pipeline cache is serialised, as the API requires now that the
  ambient-occlusion variant workers also build pipelines.
- Windows (D3D12): each target remembers its sample count and whether it was ever drawn with depth, so a
  draw no longer queries the resource for both or hashes a target address; `Clear` keeps its rect storage
  between calls, and the scene-depth map is written once per target rather than once per draw.
- Both: ambient-occlusion variant readiness is read from a per-frame snapshot instead of taking a worker
  mutex on every scene draw, and scheduling a variant no longer copies its shader source.
- Both: the background shader/module handoff caches are capped, so an AO-heavy session cannot grow them
  without bound.

### World
- Pedestrian detail (F10): distant pedestrians become full models up to 2x, 4x or the whole stand-in range
  (~47 units) away instead of ~8, with nearer stand-ins served first. Very high and Maximum also let spawn
  points fill the street 2x or 3x farther out. Maximum loads characters from their single full-detail files.
  Full pedestrians made far away no longer delete themselves within a second (the per-character despawn
  check now matches the setting), which removed the stand-in/full flicker.
- Pedestrian limit (F10, experimental above 30): 15 to 75 full pedestrians at once. The per-frame character
  cache moved from the game's fixed 32 slots to 128. From 20 up, more pedestrian types load at once (up to 9,
  capped by the game's asset table) without the type loader rotating them out, and type quotas are evened so
  one type no longer fills the street.
- Crowd density (F10): 1.5x, 2x or 3x pedestrians per spawn point; 3x raises the crowd budget to 350.
- Traffic density (F10): 1.5x to 5x the ambient car budget and each road spawn point's cap.
- Traffic distance (F10 and launcher): Original (default), 1.5x or 2x spawn range for ambient cars. It spreads the cars Traffic density allows over a wider area, so raise density with it.
- Object detail now applies to moving cars as well; parked cars that have not been touched keep the game's
  own detail (they only carry low-detail textures until woken).

### Fixes
- City detail High no longer crashes the game after a while of driving: the visible-instance list's count
  is now read from its moved location by every function that uses it.
- Options > Display offers the rest of the F10 graphics settings (pedestrian, traffic and city detail, texture
  replacement and dumping) and Restore Defaults.
- Updates are validated before extraction: symbolic links, special files and traversal names are refused, and
  tar runs with `--no-same-owner --no-same-permissions`. A failed install no longer leaves a pending update
  that every launch retries, and an active journal without its staged installer rolls back in-process.
- The updater reads up to five release pages, reports a failed check instead of "up to date", resumes large
  downloads, and makes an already-staged release visible when update checks are off. Files removed from a
  newer package are deleted; they are backed up first, so an interrupted or failed install restores them.
  Directories created by a failed install are removed.
- D3D12 ambient occlusion uses the scene's depth clear value. This restores visible occlusion on both PAL disc builds.
- Vulkan: MSAA scene attachments keep their contents across pass reopens, borrowed depth uses its depth view,
  and a multisampled target's feedback copy resolves into a separate image instead of reading its own resolve
  target.
- Moving car lamps stay steady through dusk and dawn in both the body and distant instance draws.
  Full-opacity car paint keeps its depth writes.
- Input: Return, Backspace and the arrow keys can no longer be bound (they always drive menus). Duplicate
  controller sources are repaired, sources without a glyph clear their prompt, and the launcher promotes a
  new key to the prompt slot. The in-game editor accepts every key the launcher does.
- Settings: a legacy `msaa = true` still means 4x, saves publish on a worker instead of holding the UI lock
  (a save that fails is retried with every unsaved change), settings are saved when the game exits,
  the launcher keeps unknown keys, and Linux reads the field of view and city detail settings and remaps
  DLSS to FSR 3.1 when DLSS is not built in.
- Files: renames share delete, `ReplaceIfExists` and directory/file mismatches are honored, missing CD-ROM
  files report not-found, and volume queries stay inside the caller's buffer.
- Kernel: timer DPCs set `Inserted`, wait-all no longer spends a pulse, huge timeouts are clamped, and
  `MEM_RELEASE` validates its base. Crash dumps avoid logger deadlocks and recursion, and a crash on one
  thread waits briefly for another thread's log line so its own lines still reach `tcnyc.log`.
- `DbgPrint`/`RtlSprintf` handle `*` widths and precisions and 64-bit arguments, a Linux thread exit no longer
  frees its start closure twice, and 16-bit `rep stos` fills only the requested length.
- Larger character caches and the city grid store allocate from the top of user space, away from the game's
  heap. The last-vertex diagnostic clamps its index and checks the stream bound.
- Non-ASCII install paths work for config parsing, logs, crash dumps and the splash screen.
- Recompiler: `FNSAVE`/`FRSTOR` keep the x87 register stack at the right offset, `push`/`pop` with a 16-bit
  operand size move the stack by two bytes, and `cvtss2si` follows MXCSR rounding.

## 0.9.2.0 — Beta 3 (2026-11-12)

### Graphics
- Linux / Steam Deck: TAA (with the same per-object motion and road handling as Windows) and experimental
  AMD FSR 3.1 (Performance, Balanced, Quality, Native AA), built from AMD's open FidelityFX SDK 1.1.4 Vulkan
  backend. FSR 3.1 protects marked HUD pixels and supplies a reactive mask for effects. It uses FP16 and
  wave64 shaders where supported. The Vulkan bloom chain now runs after fixing a shader cache key collision.
- Experimental Vulkan DLSS in optional SDK builds, with the same four presets and clean fallback
  on unsupported hardware. Native RTX rendering still needs validation.
- Linux Vulkan records large deferred scene batches on two threads by default.
  Set `TCNYC_DRAW_WORKER=0` to disable parallel recording.
- FP16 scene colour on D3D12 and Vulkan, on by default where supported. Set `TCNYC_SCENE_FP16=0` to turn it off.
- Pipelines are kept between runs: the driver's compiled pipelines are saved beside the
  shader cache (`shader-cache/.../pipelines.bin` on Windows, `~/.cache/TrueCrimeNYC/pipelines.bin`
  on Linux) a few seconds after the last new one, so effects and areas seen before no longer
  stall a frame the first time they appear in a later run. A cache from another GPU or driver
  is discarded. `TCNYC_PIPELINE_CACHE=0` turns it off.
- Low latency (F10 and the Display tab, Windows): one frame waits for the display instead of
  three, so the controls respond sooner. Off by default.
- Bloom is built from a chain of half- to 1/16-size images instead of 36 full-size reads per
  pixel: cheaper at high resolutions and smoother, without the faint eight-way star. Same
  threshold and overall brightness; the glow spreads somewhat wider than before. A new Bloom
  strength setting (50% to 400%, F10 and the Display tab) makes it brighter; 100% is the original look.
- Shadow quality (Original, High 2x, Ultra 4x): the game's 256x256 shadow image (silhouettes the
  game blurs and projects onto the world) is drawn at a fixed 1024 or 2048 pixels a side, without
  MSAA, instead of at the render scale. Shadow softness (Off, Soft, Softer) reads it through a 4x4 grid of taps for wider, smoother
  edges. Both off by default.
- With MSAA on, alpha-tested cut-outs (fences, leaves, wires) get alpha to coverage, so their edges
  are smoothed like geometry edges. This applies only to the main picture.
- Texture packs: generated mipmaps average in linear light (distant bright detail no longer
  darkens) and keep the coverage of cut-out textures, so fences and leaves do not thin out.
- Depth of field no longer smears sharp nearer objects into the blurred background behind them.
- AMD FSR 1 upscaling (Upscaler: Bilinear or AMD FSR 1) when Render scale is below 100%, and
  RCAS sharpening (Sharpening: Off to 100%) of the 3D frame at any render scale. The HUD,
  movies and still pictures are not sharpened. Windows and Linux.
- TAA (F10 and the Display tab): temporal anti-aliasing in place of SMAA, using the game camera and per-object motion
  for cars, people and the road. Needs no extra DLLs. Off by default.
- FSR 3.1, FSR 4.1 and DLSS offer Performance (50%) and Balanced (58%) presets beside Quality and
  Native AA; the jitter pattern lengthens at lower scales. The F10 Upscaler row says when AMD's DLLs
  are missing or only FSR 3.1 is offered. Sharpening now also applies to DLSS output. Brief far-plane
  changes around camera cuts no longer restart FSR's history.
- Experimental FSR 4.1 upscaling on Windows through AMD's FidelityFX SDK 2.4 loader/upscaler DLLs,
  using the same temporal inputs as FSR 3.1. Performance (50%), Balanced (58%), Quality (67%) and Native AA (100%) are available;
  it falls back to FSR 3.1 when the FSR 4 provider is unavailable. Dispatches logged successfully
  with provider 4.1.2 on the RX 7900 XTX and checked in game at every preset.
- Experimental DLSS Super Resolution on Windows when the optional NVIDIA DLSS SDK is configured
  (`TCNYC_DLSS_SDK`) and NVIDIA's `nvngx_dlss.dll` sits beside the executable. It reuses the
  temporal colour, reversed depth, motion and jitter inputs, and keeps the HUD preserved. RTX
  native validation is still pending; the AMD/OptiScaler path is a developer test only.
- F10: the Depth of field help no longer says it needs MSAA.

### Performance
- The renderers do less CPU work per draw on both backends. Vulkan resolves each texture and
  target once a frame, reuses draw descriptor sets and records large deferred scene batches on
  two threads (above); D3D12 repacks unaligned vertex streams instead of converting every
  element, tracks vertex-constant changes on the render thread instead of comparing 3 KB per
  draw, and caches guest allocation sizes per thread until the memory layout changes. Linux and
  Windows.
- Fewer first-time stutters: the draw pipelines a run uses are listed beside the pipeline cache,
  and the next start builds them on background threads before the game needs them. The list
  survives a driver update that empties the driver's own cache, and both are now saved when the
  game exits. `TCNYC_PIPELINE_WARM=0` turns the pre-build off. Linux and Windows.
- The startup build now covers the whole saved list, including points and lines, and finishes
  before the game runs, so a state seen in an earlier run cannot compile in a draw. A shader or
  pipeline state first seen during play is compiled/built on a worker instead; that one draw waits
  a frame instead of hitching. `TCNYC_PIPELINE_ASYNC=0` restores the old in-draw build. Linux and
  Windows.

### Menus
- A native Exit Game row in the main menu and the pause menu, with a confirmation step. It
  saves the Display tab's settings, then closes the window (an SDL quit event on Linux). An exit
  chosen while a display mode change is still being applied waits for it to finish.

## 0.9.1.0 — Beta 2 (2026-11-11)

### Gameplay
- A voice volume of 0 no longer blocks gameplay phone calls: the mix-bin
  volume getter reports an exact 0 as a tiny positive value (the saved volume
  is unchanged), so calls still start (silently) and their completion
  advances informant and precinct missions.
- Car-scrape damage is capped: impact (collision) damage to the player, most
  visibly from a passing car while entering or exiting a vehicle, is limited
  to 15% of max health per second of game time instead of the car's full
  velocity-derived damage. The cap counts the health actually lost, so hits the
  game ignores do not use it up, and it restarts on a level load. Other damage
  types are unchanged.
- Direct mouse pitch is held against the on-foot controller's rest-pitch reset and
  the profile's camera auto-center, so vertical aim accumulates instead of snapping
  back every frame. The hold starts when the mouse moves, so keyboard-only play keeps
  the game's auto-center, and ends on a level load or when a pad takes over.
- Mouse pitch now follows the stock (non-inverted) vertical direction; the game's
  invert-Y setting still flips it.
- Direct mouse aim now also drives the precision-aim camera. Its own look step
  receives the mouse, and an active lock-on target snaps the crosshair onto it
  while the game's aim assist runs.
- Human Cargo: the push-off window on the cargo container fight with Tommy lasts
  about 250 ms instead of 166 ms, so the B press is no longer frame-perfect.
- Keyboard driving keeps full steering while W (accelerate) is held.

### Controls and prompts
- Button prompts follow the active device on Linux as well as Windows, including
  PlayStation pads behind Steam Input.
- The Steam Deck's built-in controller gets its own glyphs (lettered face buttons,
  View and Menu); PlayStation prompts show Share and Options. Other handhelds' built-in
  controllers under Steam Input (ROG Ally, Legion Go) get Xbox prompts, and prompts
  follow a controller swapped in through Steam Input while it is in use.
- `prompt_style` in `settings.toml` overrides the automatic prompt choice: 0 automatic,
  1 original, 2 Xbox, 3 PlayStation, 4 Steam Deck.
- Keyboard prompts switch to the pedal keys (W, S, Space) in a vehicle and show the
  configured heavy-attack key.

### Graphics
- MSAA is off by default (it is the most demanding option); existing settings files keep
  their choice. Depth of field no longer needs MSAA: distance blur reads the scene depth
  with MSAA off too, on Windows and Linux.
- The intro movies (Activision, Luxoflux, Exakt) fill wide screens: their 4:3
  picture is stretched across the whole frame at every aspect setting instead of
  sitting squeezed in the middle. The legal page keeps its 4:3 shape, centred. On
  Linux the movies are no longer shifted 21 pixels to the right.
- Ambient occlusion (F10: Off / Half / Full, off by default) on Windows (D3D12) and Linux
  (Vulkan). It uses GTAO from a depth prepass of world geometry only, and is applied inside
  the world draws before fog, so light shafts, fog and other effects are not darkened and no
  longer show as white bands.
- Fixed an offset copy of the scene that showed along the right and bottom edges of the
  frame and moved with the camera, caused by the game's glow pass reading past its own
  region of a shared render target.
- The game's glow no longer fades to a dark band at the right and bottom edges. This
  deliberately differs from the console, where the glow texture's black border shows there.
- Fixed the FS placeholder replacing the top-right HUD slot icon after weapon swaps:
  small cached HUD render targets are kept across idle frames instead of being swept.
- Vulkan now binds swizzled render targets and leaves target UV clamps open, so projected
  light textures such as the garage floor pools are drawn on Linux.
- HDR output on Windows (scRGB or HDR10) and Linux (HDR10 or extended sRGB) with paper
  white, peak brightness and highlight strength settings. Off by default; it follows a
  Windows HDR toggle without a restart.
- Object detail (F10 and the Display tab): Original, High, Very high or Maximum, for how
  far buildings and props keep their detailed models. Vehicles keep the game's own
  detail level, so distant parked cars are never drawn untextured.
- Building windows blend their lit interiors as on the console: a fixed-function stage
  that writes a temporary register now leaves texture 0's alpha as the current alpha.
- Fixed an occasional white flash in the intro cutscene: a cutscene frame that comes
  early now waits for the audio clock instead of drawing a frame in which nothing moved.
- Linux: fixed a band of the last intro movie frame that sometimes showed under the legal
  page; a front-buffer clear between pictures now reaches the buffer's memory too.

### Menus
- The native Options > Display tab has the remaining Graphics options: display mode,
  object detail, bloom, depth of field, ambient occlusion, seam fix, PC contrast, and an
  HDR SETTINGS page. A display change there is saved only once it has been applied, and
  a refused change is rolled back.
- Display changes from either menu are applied with their own values and reported per
  request on Windows and Linux; a refused or failed change (including a failed window
  move) puts the previous mode back, and Back during an apply restores the entry mode
  without saving the cancelled one.
- The F10 Graphics menu scrolls when it is taller than the screen, and keeps the row
  highlighted by the keyboard or a pad in view.

### Developer
- A `dev` CMake preset builds a debug menu (F9: mission and stage jumps, player cheats,
  game speed, time of day, log, script trace). Release packaging refuses dev builds.

## 0.9.0.0 — beta hardening (2026-11-07)

### Stability
- Save data is flushed and committed at shutdown; file flush/truncate/rename errors are
  reported instead of acknowledged.
- D3D12 uses one command list per frame slot, fenced before reset, with bounded fence
  waits and device-removal detection.
- Vulkan target rebuilds retire framebuffers/views instead of destroying them in flight;
  framebuffers are destroyed before their views; sampled depth uses its real layout;
  submit/acquire failures stop cleanly.
- Texture, vertex, index, shader and push-buffer access from guest data is bounded.
- CDROM0 is read-only even when the game runs from extracted assets.

### Correctness / gameplay
- Ambient occlusion is present as an experimental D3D12 path, off and disabled in normal play
  while bright effect-layer artifacts are resolved; Vulkan remains in progress.
- `PulseEvent` releases waiters correctly.
- Thread/stack creation failures propagate; memory commits report failure; timer
  reinitialisation cancels the old timer.
- Direct mouse pitch defaults follow the documented on-foot/vehicle conventions.
- DirectSound release runs completion callbacks before freeing the stream.
- F10 settings save on window close; display changes apply before saving and roll back
  on failure.
- Keyboard menu navigation is delivered once; unfocused controllers are ignored.
- XInput capability layout, settings defaults, FOV clamping and the 60 FPS timing path
  were corrected.

### Platform / release
- Unicode host paths and long-path-aware Windows manifest.
- Native Linux target rebuilds are lazy: a sampled HUD target keeps its contents
  across MSAA/render-scale changes and is rebuilt only when next bound as a render
  target, matching the Windows fix for the static FS placeholder.
- Native Linux target uploads are batched into the current command buffer; staging
  buffers are retired at the frame fence instead of submitting and waiting twice per
  CPU-written surface.
- Native Linux audio pre-renders through a small jitter buffer; a 60-second Xbox Ally X
  (SteamOS) run reported zero underruns and zero starvation events.
- Native Linux suspend/resume audio pause and device-change handling.
- Windows exe version 0.9.0.0 and product metadata.
- Both packages include the SDK licence, project MIT licence, Zydis/SDL/ImGui/toml++/SMAA
  notices, build metadata and deterministic archives.
- Original application icon and Windows version metadata.
- CI workflows for Windows checks and Linux packaging; SDK fallback pinned.
