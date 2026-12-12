# OpenRTS DTRE Crossings — migration baseline

Date: 2026-12-12

## Purpose

This file records the custom work that must be preserved while rebuilding the project on the clean upstream OpenRTS v0.70.0 source. Do not use the older 0.65.0 build configuration as the migration base.

## Immutable source snapshot

- Repository: https://github.com/karpatymisha18/OpenRTS-DTRE-Crossings
- Source branch: `sync-openrts-v0.70.0`
- Source commit: `1137310bcebd733857bcd4b1829f646ab7159a69`
- Backup branch: `backup/dtre-crossings-before-v070-migration`
- Upstream: https://github.com/SmileDoge/openRTS
- Upstream tag: `v0.70.0`
- Upstream tag object: `5fe8094beb035a722cc206a0d3138a4156a560f3`
- Upstream commit (peeled): `cca3d0058b05bbb00915cfecfb02c90b687e0bd8`

## Custom work to preserve and port

1. DTRE railway crossing implementation in the OpenRTS simulation/viewer/trackmap layers.
2. Crossing models and supported shape set:
   - `R-rrcros_1track_no_bar.s`
   - `R-rrcros_1track_with_bar.s`
   - `R-rrcros_2tracks_no_bar.s`
   - `R-rrcros_2tracks_with_bar.s`
   Exclude `tsrCr_Depo002` and `tsrCross_VorotaDG`.
3. Crossing control window integrated into OpenRTS, with individual crossing controls and server connection handling.
4. Crossing state/lighting semantics:
   - `R-rrcros_lighters` off = fully open / no train;
   - flashing = warning and closing/closed transition;
   - stop indication only after fully closed;
   - model remains visible while open;
   - lamps do not blink while fully open.
5. Automatic crossing logic: use protecting signals/routes rather than train occupancy alone; turnout switching or route preparation alone must not close a station crossing. If a train is in the dependent signal zone, apply the configured 10-second warning delay before closing.
6. Directional approach detection from protecting signal names, including Ukrainian/Russian letter variants and lowercase variants. The recent commits include:
   - `8915bc8b7c1516e3eeb273354ec2d93168b1552b` — lowercase route signal letters;
   - `89dded79091d5450d19843db9cf7920852854009` — approach letters matched to protecting signal heads;
   - `1137310bcebd733857bcd4b1829f646ab7159a69` — translations for directional crossing indicators.
7. ARM dispatcher integration and telemetry decoding. Keep RTS and OpenRTS adapters independent; do not mix crossing control commands into signal telemetry packet `0x4618`.
8. Ukrainian default UI/localization and Russian/English translation coverage.

## Migration rules

- Start from the exact upstream `SmileDoge/openRTS@v0.70.0` source.
- Port custom features as focused changes; do not replace upstream files wholesale when they have evolved.
- Preserve all upstream v0.70.0 subsystems, including glTF import, height fields, route content, terrain tiles, world scene, 64-bit DLL host support, and v0.70 sound components.
- Reconcile overlapping files individually (especially top-level CMake, assets CMake, viewer CMake, launcher, UI text, networking, simulation, trackmap, and viewer).
- Keep ARM dispatcher as a separate component with independent RTS/OpenRTS connections.
- Build and test through GitHub Actions; do not mark a feature complete until the workflow succeeds. Route-level crossing behavior still requires runtime validation.

## Historical artifact note

A prior working session recorded these artifacts:
- `OpenRTS-DTRE-Crossings-FIXED-2026-12-10.zip`
- `OpenRTS-DTRE-Crossings-FIX-2026-12-10.patch`

They were generated in an earlier session and are not assumed to be present in the current working container. The Git branch and commit above are the reproducible source snapshot for this migration.
