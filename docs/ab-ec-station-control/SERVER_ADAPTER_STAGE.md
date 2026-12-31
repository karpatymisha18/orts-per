# Simulator-backed EC adapter (experimental stage)

This change adds a concrete `StationControlPort` implementation for the EC route executor. It addresses the simulator's existing server objects directly:

- turnout feedback is read from `TrackNetwork::junction()`;
- turnout commands and route locks use `GameServer::set_junction()`;
- signal feedback is read from `SignalSystem::unit_of_item()` / `unit_aspect()`;
- signal commands use `GameServer::set_signal()`;
- track-circuit occupancy is derived from the server's authoritative `GameServer::train_places()` spans and explicit EC-to-TDB span bindings.

No route request is submitted to `signalling::World`. AB/NAB are not used to execute or unlock the station route.

## Required bindings

The integrator supplies explicit `ServerTurnoutBinding`, `ServerTrackCircuitBinding`, and `ServerSignalBinding` arrays. This is intentional: EC names must not be guessed from TDB numeric IDs. Each track circuit is represented by one or more vector-node intervals in metres. Every physical interval used by the route must be included.

The health probe is mandatory for a route to be accepted. It must report the real station interlocking and panel health. An absent probe reports unknown/unhealthy/fault and the route executor refuses to establish a route.

Signal aspect conversion currently maps STOP/STOP-AND-PROCEED/BLOCK-OBSTRUCTED/FAILED to red, approach aspects to yellow, clear aspects to green, and RESTRICTING to white. If a route uses a different signal script/lens convention, its binding must be reviewed before operating it.

## Safety behaviour and current boundary

- A silent train makes every configured track circuit unknown. This is deliberately conservative because its current extent is not reliable.
- Route locks are held for every mapped turnout, and circuit ownership is tracked by this adapter instance.
- A route can be unlocked only after every mapped circuit is confirmed free.
- This adapter cannot create a server-wide reservation for track-circuit spans: the existing GameServer public API exposes junction locks but no independent track-circuit lock primitive. Therefore this adapter is suitable only for an isolated experimental route until a server-wide EC route reservation boundary is added. It must not be run concurrently against another route executor controlling the same area.
- The adapter does not synthesize a healthy panel state or a free track when information is absent.

## AB and NAB read-only bridges

`server_block_permission_sources.hpp` adds fail-closed callback sources. Their callbacks must read the real AB or NAB state and return its current revision and permission. They are intentionally separate: the AB reader cannot answer NAB requests, and vice versa. An empty callback, exception, or wrong system type never grants permission.

The current `ExternalBlockRequest` contains stretch and track but not travel direction. Consequently, the NAB callback must resolve the requested route's A→B/B→A direction from the caller's route context; if it cannot, it must return unknown/denied. Do not infer direction from the current block direction alone.

## Not runtime-wired yet

This stage adds new files only. It does not modify `SignallingRouteHost`, `GameServer`, existing AB/NAB state machines, or any CMake file, and it has not been compiled or tested. The existing server continues to use its current route host. A later, separately approved wiring change is required to instantiate this adapter for one test route and provide live health/AB/NAB readers. Until then this is an implementation module, not an active server feature.
