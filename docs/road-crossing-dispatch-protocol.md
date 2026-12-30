# Level-crossing dispatcher control protocol

This document specifies how the native dispatcher desk and the server exchange
level-crossing commands and authoritative state. The server is authoritative:
clients never decide that a crossing may be opened.

## Existing wire packages

The project-specific package IDs are already reserved in
`include/openrts/net/packages.hpp`:

| Package | Direction | Body |
|---|---|---|
| `0x45D6 crossing_command` | client -> server | `u32 uid, u8 command` |
| `0x45D5 crossing_state` | server -> clients | `CrossingStatePacket` |
| `0x45D4 maneuver_column` | server -> assigned player | maneuver-column assignment, including allowed crossing UIDs |

Do not reuse `0x4618 signal_control` for crossing controls. It is signal
telemetry/control and does not represent dispatcher crossing directives.

## Command body

The current command body is exactly five bytes, little-endian:

- `uid: u32`: stable infrastructure crossing UID. UID zero is reserved for
  global mode commands only.
- `command: u8`: `CrossingCommandKind` from
  `include/openrts/net/crossings.hpp`.

Existing values:

| Value | Command | Meaning |
|---:|---|---|
| 0 | automatic | Return to automatic operation |
| 1 | manual_close | ЗП — close / hold closed |
| 2 | manual_open | ОП — request opening |
| 3 | emergency_open | Emergency opening request; subject to physical-occupancy protection |
| 4 | reset_emergency | Reset emergency mode |
| 5 | zg_enable | Enable ЗГ |
| 6 | zg_disable | Disable ЗГ |
| 7 | protect_signals | Apply protecting-signal blocking |
| 8 | manual_enable | Enable manual mode |
| 9 | mode_approach | Set global approach mode (UID must be zero) |
| 10 | mode_rts | Set global RTS mode (UID must be zero) |

Unknown command values, trailing bytes, truncated bodies, and invalid UID /
command combinations are rejected.

## Authoritative state body

The current state body is 20 bytes (protocol extension; 19-byte legacy bodies remain accepted):

- `uid: u32`
- `state: u8`: 0 open, 1 warning/closing, 2 closed
- `flags: u8`: occupancy, approaching train, signal-zone train, ЗГ,
  protecting-signal block, emergency, manual mode, route reserved
- `directions: u8`: even, odd, station crossing
- `barrier_position: f32`: 0.0 open .. 1.0 closed
- `close_remaining: f32`: seconds remaining until closed
- `approach_distance: f32`: metres; -1.0 when unavailable
- `glyph: u8`: `1` = shared railway-crossing diagram symbol (`CrossingGlyphKind::railway_crossing`)

All floats must be finite. The receiver rejects unknown state values, UID zero,
barrier positions outside [0, 1], negative close timers, and approach
distances below -1.0, or an unsupported glyph identifier.

The server broadcasts state after an accepted command and whenever the
authoritative crossing state changes. A client must not optimistically change
the displayed state after sending a command.

## Native dispatcher desk semantics

The dispatcher UI uses the same command package, with the server enforcing
interlocking rules:

1. Selecting a crossing displays its name, current state, active directive,
   controlling station / automatic control, closing countdown, and routes
   which hold it closed.
2. ЗП (`manual_close`) is an immediate command. Repeating it does not create
   another state transition.
3. ОП (`manual_open`) is a two-step UI action: first select the command,
   then confirm by pressing it again or using the diagram's confirm action.
   The confirmation is a UI safeguard; the server still validates the command.
4. ОП is refused while a train occupies the crossing, is approaching in its
   protected zone, or a route over the crossing still requires it closed.
   The server returns/records the reason; the client keeps showing the
   server's last state.
5. Stretch crossings remain automatic and cannot be manually opened or closed
   by a station that does not own them. Station crossings are controlled by
   their assigned station.
6. The emergency-open path never lifts barriers under a train physically on
   the crossing. Emergency mode and its reset are separately journalled.
7. A local maneuver-column user may command only UIDs assigned to that column
   and only the allowed automatic / manual close / manual open operations.
   Dispatcher-only controls remain unavailable to the local operator.

## Compatibility and implementation notes

- Keep the existing `0x45D4`–`0x45D6` IDs and the current five-byte command
  and the extended 20-byte state layout (legacy 19-byte state bodies decode with the default railway-crossing glyph). Do not silently change field order or widths.
- The dispatcher desk's native signalling command path should use the same
  server-side crossing interlocks as the simulation crossing system. Avoid a
  second client-side crossing state machine.
- A command rejection must be visible to the operator with a reason. Until a
  dedicated reply packet is introduced, the server journal / console message
  is the compatibility-safe rejection channel; do not treat packet receipt as
  command success.
- The client must resynchronise from the next `crossing_state` broadcast
  after reconnect or snapshot restoration.
- The `0x45D6` command is not a substitute for the native signalling
  command/reply API when a crossing is represented as an interlocking object.
  The integration layer must map the dispatcher action to the authoritative
  interlocking operation and preserve route, occupancy, and approach locking.
