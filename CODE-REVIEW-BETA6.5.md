# Beta 6.5 review and release plan

Date: 2026-12-04. Branch `main` at `9a37763` plus the local Beta 6.5 prep changes. Nothing is pushed or tagged.

## Scope

Beta 6.5 is all unreleased work on top of `v0.9.2-beta.6.1` (`7c2090e`), folding in the untagged Beta 6.2 commits (`e599f66`, `e285398`, `9a37763`) plus the new Beta 6.5 fixes:

| Area | Files |
|---|---|
| Parked-car variety, vehicle LOD, 128 custom songs, HUD toggle, ultrawide radio text, reflection blur (from untagged Beta 6.2 commits) | `src/game/parked_cars.{cpp,h}`, `src/game/lod.cpp`, `src/game/extra_songs.cpp`, `src/game/reflection_alpha.cpp`, `launcher/launcher.cpp`, `sdk/runtime/core/input.{cpp,h}`, `src/common/graphics_options.cpp` |
| Building shadows behind camera, interior shadow flushes, streetlamp light-pool alpha clear (D3D12 & Vulkan) | `sdk/runtime/gpu/d3d12.cpp`, `sdk/runtime/gpu/vulkan.cpp`, `sdk/runtime/gpu/shaders.cpp`, `src/game/night_shadows.cpp`, `src/game/city_stream.cpp` |
| Smoke translucency / under-map bleed & 3D crosshair over smoke (D3D12 & Vulkan) | `sdk/runtime/gpu/ao.h`, `sdk/runtime/gpu/d3d12.cpp`, `sdk/runtime/gpu/vulkan.cpp`, `src/game/camera.cpp` |
| Shooting enemies inside vehicles | `src/game/vehicle_aim.cpp` |
| PAL / PAL-EU address parity | `src/game/pal_addresses.h`, `src/game/pal_eu_addresses.h` |
| Release metadata, notes & docs | `launcher/VERSION`, `launcher/version.rc`, `CHANGELOG.md`, `README.md`, `DEVELOPER.md`, `out/beta6.5-release-notes.md` |

## Key fixes verified

1. **Building shadows & streetlamp light pools (D3D12 and Vulkan):**
   - Expanded building stencil-shadow gather radius (`+90.0f` at `TC_ADDR(0x00149B20u)`) and kept shadow casters active when the camera faces away (`sub_001394D0` at `TC_ADDR(0x00149B80u)`).
   - Fixed shadow-target `blurred_` / `premul_overlays_` tracking, interior shadow depth light-change flushes (`int_sh_light_hash_`), D3D12 slot-1 point-clamp sampling, and zero-normal/light guard on `oB0.x`.
   - Fixed `256×256` shadow-map clear quads writing `alpha = 1.0` into the shadow mask target (`k.blend == 3` RGB blend with `ZERO/ZERO` alpha), eliminating streetlamp light-pool flickering on roads and sidewalks.
2. **Smoke translucency & 3D crosshair over smoke (D3D12 and Vulkan):**
   - Cleared alpha write mask (`k.wmask &= ~8u`) on 3D translucent scene-RT particle draws (`TCNYC_SMOKE_ALPHA_MASK=0` disables) and excluded translucent billboards (`prim == 8`) from GTAO in `AoRoles(...)`.
   - Deferred 3D crosshair bucket `0` in `sub_0021C800` until after the particle pass `sub_00139880` (`TCNYC_CROSSHAIR_OVER_SMOKE=0` disables).
3. **Shooting enemies inside vehicles (`src/game/vehicle_aim.cpp`):**
   - Bypassed the 2/tick bullet raycast cap (`[0x0037BD54]`) for local-player bullets (`sub_000E92B0`).
   - Temporarily unmasked seated occupant subtrees in `sub_002169E0` so direct bone hits report `char_obj` in `ray_result + 0xEC` (above `char_y - 0.12 m` or when shooting downward into the cabin).
   - Added a tight `0.22 m` window-height proximity fallback (`veh_hit_pos[1] >= char_y - 0.04 m`, relaxed to `char_y - 0.12 m` for downward shots into the cabin) plus a `World::Raycast` (`sub_001462B0`) retry, keeping lower door, hood, trunk, roof, and tire shots on the vehicle (`TCNYC_VEHICLE_AIM_FIX=0` restores original behaviour).
4. **PAL / PAL-EU parity & release metadata:**
   - Added verified PAL and PAL-EU aliases for all new hooks and patched addresses; `test_pal_mappings.py` passes (`216 hooks, 233 address cases`).
   - Bumped version to `0.9.2-beta.6.5` (`0.9.2.605`) across `launcher/VERSION`, `launcher/version.rc`, `README.md`, `CHANGELOG.md`, and `DEVELOPER.md`.

## Verification run

| Check | Result |
|---|---|
| `python scripts/run_checks.py` | 27/27 passed |
| `python scripts/test_pal_mappings.py` | 216 hooks, 233 address cases passed |
| `python scripts/test_version_consistency.py` | passed (`0.9.2-beta.6.5` / `0.9.2.6.5`) |
| `cmake --build out/build/dev` | clean |
| `cmake --build out/build/release` | clean |
| `cmake --build out/build/pal` | clean |
| `cmake --build out/build/pal-eu` | clean |
| `ctest --test-dir out/build/dev` | 12/12 passed |
| `ctest --test-dir out/build/release` | 12/12 passed |
| `ctest --test-dir out/build/pal` | 12/12 passed |
| `ctest --test-dir out/build/pal-eu` | 12/12 passed |
| Version resource (all three release executables) | `0.9.2.605` |

## Play-test checklist before tagging

- **Shadows & streetlights:** night free-roam with camera facing away from buildings, car explosions, and walking/driving past streetlamp pools on sidewalks and roads (D3D12 and Vulkan).
- **Smoke & crosshair:** burning cars/smoke grenades with 3D free-aim crosshair aimed through smoke; confirm background geometry stays opaque and crosshair draws on top of smoke (D3D12 and Vulkan).
- **Vehicle combat:** free-aim and lock-on shots at enemies in cars, trucks, and bikes — confirm window/windshield shots hit occupants while door/hood/trunk/tire shots hit the vehicle.
- **PAL / PAL-EU:** boot and quick gameplay check on both European discs.

## Release steps not performed

No commit, tag, package archive, GitHub release, or push has been made. Once ready:

1. Commit the Beta 6.5 changes and tag `v0.9.2-beta.6.5` on the release commit.
2. Run `release.bat` (or `scripts/package-release.ps1` with the tag present) to package the Windows release archive.
3. Build and package the Linux release from the regenerated NTSC/PAL/PAL-EU builds.
4. Publish only after explicit approval.
