# OpenRTS v0.71.0 — DTRE crossings migration requirements

## Target and exclusions
- Base the migration on upstream OpenRTS tag `v0.71.0`.
- Port the DTRE crossing automation and its native OpenRTS UI only.
- Do not port, build, package, or add dependencies for `ARM-Dispatcher-OpenRTS/`.
- Preserve upstream v0.71.0 architecture, CMake configuration, workflows, and unrelated features. Do not replace whole upstream files where a minimal integration is possible.

## Crossing control and operating modes
- Support line, station, and shunting (МП) operating modes.
- In shunting mode, crossings must operate correctly without unnecessary checkboxes or manual flags. State must follow the actual shunting route/protecting logic, not a decorative UI toggle.
- A turnout change or route preparation alone must not close a station crossing unless the protecting route/signal logic actually requires it.
- Each crossing remains independently identifiable and controllable in the native OpenRTS crossing-control window.

## Safety and timing
- Station crossing closure is tied to protecting signals and established routes, not train occupancy alone.
- If a train occupies the dependent approach/signal zone, start a 10-second warning delay before closure.
- Warning lights flash during the pre-close/closing/closed transition; they do not flash while fully open.
- Keep the crossing model visible while open. Do not hide the model merely to switch off its light animation.
- Only support the intended `R-rrcros*` family:
  - `R-rrcros_1track_no_bar.s`
  - `R-rrcros_1track_with_bar.s`
  - `R-rrcros_2tracks_no_bar.s`
  - `R-rrcros_2tracks_with_bar.s`
- Exclude `tsrCr_Depo002` and `tsrCross_VorotaDG`.

## Server schematic indication
- Add crossing state indication directly to the `openrts-server` schematic, matching the existing `openrts_viewer` schematic behavior.
- Use a white `Х` for fully open and a red `Х` for closed; update it dynamically from the authoritative crossing state.
- The indication must be available on the server schematic independently of 3D model rendering.
- Do not substitute static checkboxes or stale labels for live crossing state.

## Route/station data
- Detect station names from route `.rtsdb` data, including `StationName ( "...")`.
- Determine station crossing orientation/approach using nearby signal coordinates and route relationships.
- Preserve existing signal-name direction recognition and case-insensitive matching where applicable.

## Acceptance checks
- Build and run upstream v0.71.0 CI tests with the ported changes.
- Add or update tests for line, station, and shunting modes; 10-second approach delay; warning-light transitions; open/closed server schematic colors; and route-preparation/turnout changes that must not cause false closure.
- Inspect the final changed-file list and fail the migration if any path under `ARM-Dispatcher-OpenRTS/` is included.
- Do not report migration complete until CI build/tests pass.
