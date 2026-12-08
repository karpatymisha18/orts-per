# DTRE crossing update — verification record

## Passed in this preparation session

- ZIP source archive integrity: checked before extraction; no damaged entries.
- `openrts.ui_text`: compiled directly with GCC from the UI text sources and test, then executed successfully (`ui text: all checks passed`). This includes checks for Russian, Ukrainian and English crossing labels and verifies that every UI key found by the test has a Russian translation.
- Whitespace scan of modified C++/documentation files: no trailing whitespace found.

## Not verified here

- A complete OpenRTS CMake build, full CTest suite, Windows/MSVC build, and runtime test on a real route were not run in this preparation environment. Therefore this is a source-code ZIP, not a compiled or runtime-certified executable.
- The route-to-signal interlock and barrier animation need to be exercised in OpenRTS with routes containing crossings, including multiple crossings and both directions.

## Main changes

- Actual dispatcher route authority or a train entering the approach zone starts crossing protection; merely editing a route or throwing a junction does not.
- 10-second warning before automatic and manual barrier lowering.
- Protecting train signal is temporarily held at STOP until the barrier animation reports fully lowered; any previous signal override is restored afterward.
- Separate emergency opening command with confirmation. It may bypass route reservation only while no train is in the approach, signal-controlled section, or crossing, and only if a protecting signal can be identified and held at STOP. Automatic protection takes priority if a train approaches.
- Panel indication for alternating red lights, white-moon open indication, barrier position/movement, train state, emergency mode and event log.
- Crossing-related UI strings in Ukrainian and Russian; English uses the original English keys.
