# DTRE crossing correction — verification record

## Implemented in this source update

- The in-simulator crossing panel sends `auto`, `manual`, `close`, `open`, `avo`, `reset`, `zg-on` and `zg-off` to the authoritative OpenRTS server when connected as its dispatcher console. In offline/local simulation it calls the local crossing system.
- Manual mode now suppresses automatic barrier closure and holds the operator's last explicit open/closed state. Physical occupancy still has priority and keeps barriers closed.
- АВО is available while the crossing is closed. It requests road release even when a train has route authority or is approaching; a train physically occupying the crossing keeps the barriers down, and detected protecting train signals remain at STOP until emergency reset.
- The panel's former `Signal Z2` indicator is now `Signal ZG` and reports the ZG enable state. The STOP-locked indicator reflects actual signal interlocking.
- Normal train signals are linked by track path to the next crossing ahead, before the next signal, limited by that crossing's approach distance. Their TDB item IDs are shown in the crossing panel and server status report.
- Route authority is included in the server snapshot (flag bit 7), so clients also block ordinary opening while a dispatcher route is reserved through the crossing.
- Ukrainian is the default language on a fresh installation. The old Russian default is migrated to Ukrainian once; a later explicit language choice is preserved. Crossing-panel controls and crossing server status have Ukrainian and Russian translations.
- ARM no longer has crossing-control buttons or sends crossing commands. It retains only read-only crossing-state telemetry; control remains in the simulator's crossing window.

## Checks that passed in this preparation environment

- `openrts.ui_text`: compiled directly with GCC 14 and executed successfully (`ui text: all checks passed`), including the Ukrainian-default, ZG label, signal-link labels and dispatcher-console explanation.
- `openrts_crossings` wire round-trip: verified that snapshot flag bit 7 survives encode/decode.
- ARM source scan: no crossing-control IDs, UID command helper or console command sender remain.
- Source ZIP integrity was checked before extraction.

## Not verified here

- A complete OpenRTS CMake build, full CTest suite, Windows/MSVC build, and runtime test on a real route were not run. CMake configuration could not fetch GLM because network access to GitHub was unavailable.
- The new route-to-signal association and server-authoritative control path still require runtime testing in OpenRTS on a route with crossings and normal train signals in both directions. This ZIP contains source changes, not a compiled or runtime-certified executable.
