# ARM Dispatcher for OpenRTS

Standalone native Win32 dispatcher utility. It is not embedded in the simulator.

## Current included functions
- Native Windows desktop window with timetable, DU-61 warning register and train-sheet tabs.
- Add/delete records, CSV import/export, automatic local save and basic print output.
- Separate movable chat window; outgoing broadcast/private chat uses OpenRTS packet 0x45DF.
- TCP console login through RtsConnection.
- Read-only crossing status summary from server packet `0x45DC`; crossing controls remain in the simulator window, not in ARM.
- Local data directory: LOCALAPPDATA\ARM-Dispatcher-OpenRTS.

## Important scope notes
- The timetable currently stores manually entered rows; automatic extraction of station/platform topology from TDB is not implemented.
- The chat window currently sends messages; live incoming-message/user-list rendering is not yet wired.
- DU-61 and train-sheet fields are editable records; railway-form validation and route-specific business rules are not implemented.
- This target has no crossing-control buttons and does not modify crossing automation or signal-control packet `0x4618`.

## Build
Built by the repository Windows GitHub Actions workflow. Download artifact ARM-Dispatcher-Windows from the workflow run.