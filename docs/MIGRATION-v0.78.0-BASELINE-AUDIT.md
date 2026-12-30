# v0.78.0 migration — baseline audit

Date: 2026-12-30

## Safety checkpoint

- Working branch: `feature/openrts-model-studio-glb-s-export`
- Working branch HEAD before migration: `b13a42eaa727f13f063d082e8d9b6e3cf2b9fe2c`
- Preservation branch: `backup/pre-v0.78.0-migration-2026-12-30`
- Preservation branch was created from that exact HEAD.
- Upstream target: `SmileDoge/openRTS` tag `v0.78.0`, commit `883f02d25d3c8d84fb6dc0c033f38d2e9d3b2d24`.
- Upstream comparison `v0.76.1...v0.78.0`: 9 commits.
- This audit changes documentation only. No simulator source files have been replaced or merged.

## High-risk overlapping files

The following paths exist in both repositories and differ. They must be merged selectively; do not copy upstream files over the fork versions.

| Path | Fork blob | Upstream blob | Fork / upstream size (bytes) | Risk |
|---|---|---|---:|---|
| `simulation/src/crossings.cpp` | `a29e8cfbf0acc23ad669cdf6e5581c8def406e3f` | `dbc0adb6af1d43314f41c904bdaf67ac80ef8bd1` | 83,765 / 17,816 | Critical: fork contains expanded crossing automation and signal/relay integration |
| `server/src/game_server.cpp` | `404259d777960c4f61fe2f2ec8827391c6841409` | `d8a9744e2f8dff817306eefc9cbaab2bfab2cc03` | 587,619 / 548,535 | Critical: fork contains crossing, NAB and maneuver-column logic |
| `diagram/src/build.cpp` | `50103ff95ecebdb95f2cea5c4a3bb0942f7d4b02` | `6154f13e4c36de794fc53e95dba8bde0e49252c7` | 41,823 / 75,172 | High: station diagram generation and platform placement |
| `include/openrts/diagram/builder.hpp` | `b6a7dac3278d37b03cffa2cadfdc49c2aaf318b9` | `5ccaadf1fb8b8296dba4f64c15b04b0ea6b81ad9` | 11,713 / 19,427 | High: diagram data model and pass interfaces |
| `diagram/src/builder_work.hpp` | `49ccf393ee4eea57e080b139bcdc95db75d701d3` | `835db1c742b8942357f8113eeb96f2df85bea932` | 10,416 / 16,229 | High: builder work structures |
| `diagram/src/columns.cpp` | `399bc03ca793d48f4d4a61f2b53d776555781377` | `f852b8c4d48cbd513aa7c85a26cf4d926fc71fe9` | 29,660 / 46,456 | High: station track layout |
| `diagram/src/rows.cpp` | `248779bb16e19fd94bcc8db71f8577a9f30c36eb` | `000053c62669524f695fcc21dbc9ea0d6242b6b4` | 66,024 / 106,154 | High: station track layout |
| `diagram/src/crossings.cpp` | `495a60e1e4b667424dc8a05ab67e8420325539e9` | `59f5dbcb82e06ab030fec045e3f47c4e10edd341` | 8,550 / 11,853 | High: geometric track intersections in station diagrams; distinct from level-crossing automation |
| `diagram/src/draw.cpp` | `969e4f40ccad9a1878c4d68a52d791d7c1422314` | `4300a8300c2bf5f740e9aece5f165197b899c7e1` | 55,524 / 55,552 | High: diagram rendering |
| `diagram/src/labels.cpp` | `6162b20bc1db5e32e4d5d4fe78bee209d6ed8942` | `e71fe86a7b03d5bac0d59fbd2819f7521886bceb` | 24,420 / 28,865 | High: station diagram labels |
| `diagram/src/slice.cpp` | `2c1672a0800e47dbaaab09cd213f375287cef291` | `4729b961d2885ebd6898b57d5c9cef518a20b2fc` | 38,666 / 41,438 | High: route/station slice construction |
| `server/src/server_window.cpp` | `910fcb6a8c978882e76d4469a24d5d1a9afade5b` | `dce787ca373301bf896b7f9969b6c02b89233a2c` | 259,219 / 216,715 | Critical: server UI and custom controls |
| `dispatch/src/workplace.cpp` | `cdccebae177c7fff942a0116abfde960fe0a1f6f` | `0f2f9d21f912a34325a6883c892dc77f5cfbc4ba` | 202,327 / 160,734 | Critical: dispatcher workplace / ARM |
| `viewer/src/track_control.cpp` | `44f9cc65634dd661f5c0d3d38c61c7f201ea2279` | `974f0a53389b789bc5e4e9a24909876c0ba21d4c` | 166,003 / 158,677 | Critical: Track Control and crossing controls |

## Fork-only implementation files

These exist in the fork tree but not in upstream v0.78.0 and must remain part of the migrated result:

- `include/openrts/net/crossings.hpp`
- `include/openrts/signalling/nab_arrival.hpp`
- `signalling/src/nab_arrival.cpp`
- `simulation/src/ponab.cpp`
- `tools/nab-editor/src/main.cpp`
- `tools/rtsdb-convert/src/editor.cpp`
- `tools/common/diagram_canvas.hpp`
- `viewer/src/crossing_view.cpp`, `viewer/src/crossing_view.hpp`
- `viewer/src/road_crossing.cpp`, `viewer/src/road_crossing.hpp`

The fork also contains the expanded crossing, NAB and diagram test files. Keep their test coverage and reconcile CMake/test registration with upstream.

## First integration order

1. Preserve the branch and record the baseline (completed).
2. Reconcile the station-diagram builder as a dependency group: builder interfaces, work structures, build, columns, rows, crossings, slice, labels, draw, layout and tests.
3. Integrate server changes without losing the fork's crossing/NAB/MK state, commands, permissions, persistence and network serialization.
4. Integrate Track Control, server window and dispatcher/ARM UI as coordinated groups.
5. Integrate the remaining upstream simulation, renderer, launcher, SAVPE, braking and build-system changes.
6. Build and run focused tests after each group, then full Windows CI and route-level manual validation.

## Explicit non-claims

- The backup branch is a Git reference to the recorded commit; it is not a downloadable archive of the developer's local uncommitted files.
- This audit does not establish whether the developer's local working tree has uncommitted changes.
- No source merge, build, test run, or CI run is claimed by this audit.
