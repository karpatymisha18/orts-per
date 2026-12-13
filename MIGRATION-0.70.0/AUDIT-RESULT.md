# Migration audit result — 2026-12-13

## Source comparison completed

GitHub Actions workflow run:
- Run: https://github.com/karpatymisha18/OpenRTS-DTRE-Crossings/actions/runs/49076281773
- Result: success
- Artifact: `openrts-v070-migration-audit`
- Artifact ID: `16660356992`
- Saved source: `1137310bcebd733857bcd4b1829f646ab7159a69`
- Upstream v0.70.0 tag object: `5fe8094beb035a722cc206a0d3138a4156a560f3`

The tree comparison reports 527 changed paths. The candidate patch is about 2.5 MB and includes broad historical differences from the older OpenRTS base, not just DTRE changes. It must NOT be applied wholesale: doing so would reintroduce older files and remove or regress v0.70.0 functionality.

## Confirmed custom/feature paths to review and port

- `include/openrts/simulation/crossings.hpp`
- `simulation/src/crossings.cpp`
- `viewer/src/crossing_view.cpp`
- `viewer/src/crossing_view.hpp`
- `trackmap/src/track_map.cpp`
- `include/openrts/simulation/track_network.hpp`
- `game/src/launcher.cpp` (overlapping changes; port only needed UI integration)
- `ui/src/text.cpp` (port localization strings, not old translations wholesale)
- `ARM-Dispatcher-OpenRTS/**` (separate adapter/component)
- `docs/crossings-automation-uk.md`

## Critical CMake reconciliation

The saved source branch's CMake files differ broadly from v0.70.0:
- `CMakeLists.txt`
- `assets/CMakeLists.txt`
- `simulation/CMakeLists.txt`
- `viewer/CMakeLists.txt`
- `dllhost/CMakeLists.txt`
- `editor/CMakeLists.txt`
- `server/CMakeLists.txt`
- `tests/CMakeLists.txt`

Do not copy these CMake files from the saved branch. Edit the v0.70.0 versions minimally to add only required DTRE/ARM sources and dependencies while retaining v0.70.0 targets and dependencies.

## Next port order

1. Compare v0.70.0 crossing-related headers and simulation/viewer/trackmap files against the saved versions; port crossing logic in small, reviewable commits.
2. Add/adjust crossing tests using v0.70.0 test conventions.
3. Integrate the crossing control UI into the v0.70.0 launcher/viewer without replacing its current UI structure.
4. Port only the new localization keys and translations.
5. Port ARM dispatcher as an independent target and preserve independent RTS/OpenRTS connections.
6. Reconcile CMake last, preserving glTF, terrain, world-scene, 64-bit DLL-host, and v0.70 audio features.
7. Run Windows build and tests in Actions; then validate on route data.

## Safety status

No source files from the 0.65-based branch have been copied over the v0.70.0 base yet. The backup branch remains intact. The audit artifact is evidence for the next selective port, not a completed migration.
