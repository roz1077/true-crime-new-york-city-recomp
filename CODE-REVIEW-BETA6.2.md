# Beta 6.2 review and release plan

Date: 2026-12-02. Branch `main` at `e599f66` plus the local Beta 6.2 prep changes. Nothing is pushed.

## Scope

Beta 6.2 is the unreleased work on top of Beta 6.1 (`7c2090e`, tag `v0.9.2-beta.6.1`):

| Area | Files |
|---|---|
| Parked-car variety, pool budget and wake-up parts | `src/game/parked_cars.{cpp,h}`, `src/game/lod.cpp`, `src/game/traffic_trace.cpp` |
| Object detail: finite 6x Maximum, parked cars follow it | `src/game/lod.cpp`, `src/common/graphics_choices.h`, `src/common/graphics_options.cpp` |
| Up to 128 custom songs | `src/game/extra_songs.cpp` |
| HUD toggle keybind | `launcher/launcher.cpp`, `sdk/runtime/core/input.{cpp,h}`, `src/common/graphics_options.cpp`, stubs |
| Ultrawide top-band text | `sdk/runtime/gpu/d3d12.cpp`, `sdk/runtime/gpu/vulkan.cpp` |
| Wet-road / blurred reflection flicker and stronger dry sheen | `src/game/reflection_alpha.cpp`, `src/game/city_stream.cpp` |
| PAL mappings and tests | `src/game/pal_addresses.h`, `src/game/pal_eu_addresses.h`, `tests/traffic_models.cpp` |

## Findings fixed during review

1. **PAL mapping check failed.** `test_pal_mappings.py` requires every `sub_XXXXXXXX` named in game sources to have a PAL and
   PAL-EU alias and a generated function. Comments in `parked_cars.cpp` and `lod.cpp` referenced
   `sub_00016DD0`, `sub_0007E9A0`, `sub_001C73F0` and `sub_001D0020` without aliases. The four functions were located in
   the generated PAL/EU images and aliases added (`00016DA0`/`00016DF0`, `0007EB00`/`0007EAC0`, `001C7C50`/`001C7AF0`,
   `001D0880`/`001D0720`).
2. **`XBE_VANILLA_PARKED_CARS` did not restore all original behaviour.** The parked-car child-part hook
   (`sub_0021E7D0`) and the parked-LOD restore (`sub_001D0AC0`) ignored the switch. Both now consult
   `parked_cars::Vanilla()`, so the developer A/B switch really gives the Crownwig-only, original-budget, original-LOD
   baseline.
3. **Stale Beta 6.1 song slots could break the radio.** Beta 6.1 wrote up to 35 extra songs into player+0x1058 slots
   93..127. Beta 6.2 keeps the manager at 93 songs, but the car-radio selector still scans all 128 slots. On an upgraded
   save with the custom files removed, it could choose an index the manager no longer has. `MigrateLegacyExtraSlots()`
   copies the old ratings into the host-side list and clears the unused slots when the Music Player list is built and
   before the radio picks a song.
4. **Dry-road sheen path.** The initial 6.2 change raised the dry-road sheen floor from `0.28` to `0.70`. The 6.2
   captures show that value selecting the wet-road reflection path: dry asphalt goes dark and loses the streetlight
   sheen. The default is restored to `0.28`; `TCNYC_ROAD_SHEEN` still accepts up to `6.0` for testing.
5. **Unused base pointer in `ScopedTrafficUsedAdjust`** was removed from the destructor path (the guest-memory macro
   needs the member, so `base_` itself stays).
6. **Release metadata and docs** updated: `0.9.2-beta.6.2` / `0.9.2.602`, README badge and download links, Object detail
   wording (6x, parked cars), 128 custom songs, HUD toggle row, and developer switches.

## Verification run

| Check | Result |
|---|---|
| `python scripts/run_checks.py` | 27/27 passed |
| `ctest --test-dir out/build/tests` | 12/12 passed |
| `ctest --test-dir out/build/pal` | 12/12 passed |
| `ctest --test-dir out/build/pal-eu` | 12/12 passed |
| `ctest --test-dir out/build/release` | 12/12 passed |
| `ctest --test-dir out/build/dev` | 12/12 passed |
| `cmake --build out/build/release` | clean |
| `cmake --build out/build/pal` | clean |
| `cmake --build out/build/pal-eu` | clean |
| `cmake --build out/build/dev` | clean |
| Version resource (all three executables) | `0.9.2.602` |
| `test_pal_mappings.py` | 207 hooks, 225 address cases |
| `test_version_consistency.py` | passed |
| Package dry run (`TCNYC_ALLOW_UNTAGGED=1`, temp output) | 54 entries; `BUILD.txt` and `UPDATE-PROTOCOL` say `0.9.2-beta.6.2`; all three executables present |

No project-code warnings were introduced; the remaining warnings are the existing third-party toml++/SDL3 ones.

## Play-test checklist before tagging

- **Parked cars:** long free-roam at high Traffic density, several neighborhoods; check for missing/black cars, parked
  rows filling the vehicle pool, moving traffic still spawning, mission/scripted cars, and entering cars with
  SelectionID parts (Blitzer roof/rear deck).
- **Object detail:** Original, High, Very high and Maximum in the same area; confirm Maximum is a finite 6x range and
  parked cars do not draw incomplete LOD 0 bodies.
- **128 songs:** more than 35 files in `music/`, CUSTOM MUSIC tab, rating changes, title/band/now-playing text, radio
  next with all original songs muted, and a Beta 6.1 save upgraded with fewer files present.
- **HUD toggle:** bind from the launcher and F10, hide/show during play, confirm pause/F10 menus stay visible and the
  binding round-trips through `settings.toml`.
- **Ultrawide:** 21:9 and 32:9, sliding radio track/station popups at both edges, plus the existing HUD-at-edges cases.
- **Wet roads:** dry and rain, camera rotation and position changes, blurred planar reflections no longer flicker; check
  the stronger default dry-road sheen is not excessive.
- **PAL / PAL EU:** boot and attract sequence on both discs, then the parked-car and custom-song paths.

## Release steps not performed

No tag, repository package, GitHub release or push. The package dry run above wrote only a temporary zip outside the
repository. Once the play test passes, the local release sequence is:

1. Commit the prep changes and tag `v0.9.2-beta.6.2` on the release commit.
2. `release.bat` (or `scripts/package-release.ps1` with the tag present) to build and package the Windows archive.
3. Build the Linux package from the regenerated NTSC/PAL/PAL-EU builds.
4. Publish only after explicit approval.
