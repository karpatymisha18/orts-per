# Signalling: RTS and openRTS compared (2026-11-28)

How the original RTS (rts1.exe single player, rts_server.exe and its
dispatcher's console) and openRTS do signalling, where they differ, and the
suspects for two testers' reports from the 2026-11-28 event. Sources: the
reverse notes (docs/reverse/signals.md, dispatcher.md, multiplayer-protocol.md,
multiplayer.md, train-dll.md, brakes-dll.md, traffic.md), docs/server.md,
docs/paths.md, RTSFileFormat.dat, the Kiev route's sigscr.dat / sigcfg.dat,
and openRTS's code as of this date. Tags: CONFIRMED / PROBABLE / UNKNOWN.
docs/signals.md keeps the step-by-step history; its "State (2026-10-31)",
"Not in this step" and multiplayer sections are out of date — this file is
the current picture.

## 1. RTS, single player

- **Objects and heads.** A world signal holds heads; each head links a TDB
  SignalItem and its junctions (TrSignalDirs). Head fields: state +84,
  draw_state +88, enabled +96, speed +100 (m/s, −1 none), signal_mode +104.
  Function numbers are RTS's own: NORMAL 1, SHUNTING 2, DISTANCE 3,
  REPEATER 4, INFO 5. Aspects 0 STOP, 1 STOP_AND_PROCEED, 2 RESTRICTING,
  3–5 APPROACH_1..3, 6–7 CLEAR_1/2, 8 BLOCK_OBSTRUCTED, 9 FAILED. CONFIRMED.
- **Scripts.** MSTS sigscr compiled to bytecode (`&&`/`||` equal precedence,
  no short circuit, `==#` integer compares, `/*RTS# */` blocks).
  `block_state()` walks to the next signal: 1 a train, 2 a trailing junction
  against (wins), 0 clear. `route_set()` counts the head's linked junctions
  in their set branch. `next_sig_lr/mr` read the train chain's aspects.
  CONFIRMED.
- **No stored next signal.** Each frame each train walks its path (0x508520)
  and collects up to 16 objects until it has seen the first NORMAL type's
  SignalNumClearAhead + 2 NORMAL ones; they run from the farthest to the
  nearest with `enabled` 2; 0 for the farthest when the count is reached,
  beyond the path's reservation (movement authority), past a facing junction
  against. Heads off every chain run free from the draw loop with `enabled` 0.
  Recomputed every frame, no events. The player's train runs both ends.
  CONFIRMED.
- **Automatic block vs station signals: no flag.** The script decides. Kiev:
  station signals `if (route_set()) … if (enabled && block_state() ==#
  BLOCK_CLEAR)` — open only with a train's reserved way through them; block
  signals `if ((enabled || !sig_feature(SIGFEAT_USER1)) && block_state() ==#
  BLOCK_CLEAR)` — open on free blocks alone unless the shape's USER1
  sub-object is on (then controlled). CONFIRMED for the content; USER1 as
  the intended switch PROBABLE.
- **Overrides.** Activity SignalOverride / SetSignalMode; FAILED/EXCL skip
  the script; SHUNT turns 3..7 into RESTRICTING unless RTS_ShuntingAutoMode.
  No manual open/close in single player. CONFIRMED.
- **Cab.** RTS codes nothing itself: Cabin::Signal (the next signal's
  distance, aspect — 8 when obstructed — and limit) is shown through the
  cab .sd's SignalAspects table, e.g. 1 → КЖ, 2 → Б, 3–5 → Ж, 6–7 → З,
  8 → К, 0 → КЖ+Б. The DLL's ALSN callback gets the signal stacks; codes'
  substitutions (К behind an obstruction, Б at 40 km/h, Б after КЖ as К)
  and the ALSN delay are the DLL's (Brakes.dll), not RTS's. No coded track
  circuits: the code is the next signal's aspect. CONFIRMED.
- **Paths.** Reservation queues on junctions with takeover by time-to-
  junction, opposing-move checks, block points; release to the next owner or
  the default branch. CONFIRMED.

## 2. RTS multiplayer (rts_server.exe, the ДСП console)

- **The server runs the signals; clients only show them** (0x460C per head
  on change, 0x4618 per unit to consoles). Units: one per place and
  direction on a vector node, aspect = the strongest head of the lowest
  function, next unit +48 along the junctions within 50 km. CONFIRMED.
- **Unit modes:** 0 manual (holds; scripts don't run), 1 open (scripts run;
  back to manual when a train's first car reaches it, or the route ends),
  2 automatic block (scripts always run). Defaults from the .rtsdb
  SignalUnit flags: bit 2 open, bit 4 automatic, else manual. A manual
  default shows its scripts' result with enabled 0 — red (STOP_AND_PROCEED)
  on Kuban; DefaultAspect is not applied at load. CONFIRMED.
- **Holding an aspect** makes the unit manual, pinned (+17); a route never
  opens a pinned unit. Closing gives manual at aspect 1. CONFIRMED.
- **Routes.** A hand route (0x4619: a length from the head along the
  junctions as they stand) and station routes from the .rtsdb (segments,
  states 0 waiting, 1 set, 2 part, 3 occupied, 4 left). Both only **open
  manual, unpinned units facing the train**; automatic units are never
  opened, closed or reset by a route. Before an exit onto a stretch the only
  checks are an oncoming route queued to the far end and a train on the
  stretch coming this way; no block-by-block check — the exit's script reads
  the blocks. CONFIRMED.
- **Precedence:** in RTS the automatic block signal always decides its own
  aspect; a route has no power over it. CONFIRMED.
- Junctions: players' 0x460A applied unchecked; on-foot 0x4642 refused when
  locked or reserved. TRAFFIC trains are driven by the server. CONFIRMED.

## 3. openRTS

### 3.1 Simulation (simulation/src/signals.cpp)

- Game mode (single player and MP clients) follows §1: chains of up to 16,
  `needed` = num_clear_ahead + 2, farthest-to-nearest, `enabled` 0 at the
  count's end and beyond the authority (cpp:894-899), EXCL dropped, the
  train's mode pushed onto its chain, a signal being passed this step not
  counted (cpp:867-873, the 2026-11-26 КЖ blip fix). The next signal
  (`ahead`) = the first chain object of an obeyed lowest function; aspect =
  its highest obeyed head; speed = the lowest positive. Both ends for the
  player's train.
- Dirty tracking (dep_nodes, dep_junctions) instead of RTS's every frame;
  free heads rerun when dirty, always-run or stale.
- Server ("dispatched") mode follows §2: units by place, chains within
  50 km, modes manual/open/automatic, `enabled` = the mode, open units close
  when any train's head reaches them, a thrown junction rebuilds every
  chain. `ahead()`/`positions()` are empty there (no ALSN on the server).
- Overrides (SignalOverride) replace a script's result — used by MP clients
  for the server's states.

### 3.2 Routes (server/src/game_server.cpp)

- `open_signals` (gs:164-183): opens only manual, unpinned units facing the
  route — **same as RTS: automatic units untouched**.
- Hand routes: `route <train> <signal…>` (shortest way through named
  heads, avoiding trains — openRTS's own), `lay_route` (along the junctions
  as they stand, as RTS), `lay_free_route_to`.
- Junctions released 30 m behind the trailing end; the route ends past its
  end; `0x4619` every 0.5 s.
- Station segments (`step_segments`, gs:3232): RTS's states and checks
  (oncoming segment at the stretch's far end, a train on the stretch facing
  against, a driven train before the start point, locked/held junctions,
  part-setting flag 8); then `lay_route_to` along the junctions as they
  stand.
- Stricter than RTS: players' 0x460A and on-foot requests refused for a
  locked, route-held or occupied junction.

### 3.3 Multiplayer

- The server runs the units (0.05 s step) with every placed train (player
  trains extrapolated up to 5 s between updates), sends 0x460C per head on
  change and 0x4618 to consoles.
- **Unlike RTS, the client still runs its own game-mode signals**: the
  server's states arrive as overrides by TDB item (net/src/world.cpp:150):
  aspect forced only for 0..7 (8, 9 left to the local script), draw_state
  and speed always, mode never. **The train chain — which signal is next,
  distances, which heads count — is computed on the client along its own
  junction states.**

### 3.4 Cab: ALSN, КЛУБ, САУТ, ЭК

- TrainView builds `alsn_ahead` from `positions()` (NORMAL in slot 0),
  `alsn_behind` from the rear, `signals_ahead` from `ahead()`
  (train_view.cpp:10443-10518); `OPENRTS_ALSN_TRACE=1` prints it.
- Our КЛУБ (simulation/src/klub.cpp) codes like Brakes.dll: first NORMAL
  aspect 1 → КЖ (speed 0, limit ≤ 63), 3–5 Ж, 6–7 З, 0/8 no codes → Б
  (or kept after КЖ); ALSN delay; Б right after КЖ → К. ЭК replaces only
  the distance by its target. MaDaDev DLL locos get the same arrays.

### 3.5 Dispatcher commands

`route`, `stations`, `next`, `routes`, `segments`, `segment`, `heads`,
`signals`, `junction <node> <branch> [lock|unlock]`, `signal <item|name>
open|auto|close|default|<aspect>`, `signal type <type> manual|close|open|
auto`, `signal type <type> normal on|off`, `signal defaults|set-defaults|
save`; the console panel's route, station routes, by-type modes and
defaults; right-click on the map: hold an aspect or automatic.

## 4. Differences

| | RTS | openRTS |
|---|---|---|
| Single player recompute | every frame | when dirty (dependencies), plus stale |
| MP client signals | shows the server's, runs no scripts | runs its own scripts; the server's aspects 0..9 forced as overrides (8/9 since 0.53.5) |
| MP client's next signal | (client computes Cabin::Signal from shown states, PROBABLE) | own chain along the client's junctions |
| Hand route | a length along the junctions as they stand | also through named signals by the shortest free way |
| Junction requests | 0x460A unchecked | refused if locked, held or occupied |
| Server-owned trains' switches | — | thrown if not locked, **route holds not checked** (gs:1375-1385) |
| Left segments | dropped by an unknown step | dropped the next step with 0x450D |
| Server TRAFFIC | driven by the server | traffic logic in simulation/, server-run (see traffic docs) |
| ALSN codes | the DLL's | our КЛУБ or the DLL's |

## 5. Suspects

### 5.1 "Set routes conflict with the autoblock"

In RTS too a route never touches an automatic unit, so "the autoblock is
stronger" is the reference behaviour for line signals. What can make
openRTS worse:

1. **Server-owned trains throw route-held junctions** — CONFIRMED in code
   (gs:1375-1385 checks `locked`, not `holder()`); every other path checks
   holds. A throw rebuilds every chain, the route's way changes, its
   segment falls back to waiting.
2. **A station signal marked automatic in the .rtsdb** (flags bit 4): the
   route cannot open or hold it — the dispatcher must switch it to manual.
   Check the route's database.
3. **Bulk mode commands** (`signal type … auto|open|manual`, `signal
   defaults`) change route-opened units; close_signals only resets units
   still open. PROBABLE.
4. **Segments re-laid along the junctions as they stand** after throwing:
   with #1 the held route follows another way. PROBABLE.
5. Scripts testing `enabled` 1 (open) vs 2 (automatic) differently.
   UNKNOWN; read the route's sigscr.

### 5.2 КЛУБ shows КЖ with a green signal ahead (MP)

КЖ = the first NORMAL object in `alsn_ahead` has aspect 1, or the delay /
after-КЖ logic keeps an earlier 1. On the server every manual unit no route
opened stands at aspect 1.

1. **The client's chain picks another signal** — a manual one at 1 — because
   its junction states differ from the server's for a moment (a refused or
   late 0x460A, the 40-per-tick resync) or because the next NORMAL object on
   the train's way is not the signal the driver looks at. PROBABLE.
2. **A green non-NORMAL head beside a NORMAL head at 1** (after a held
   aspect the other heads keep their script state but are drawn dark; types
   "shown as normal" count on the server, not in the client's ALSN slot).
   PROBABLE.
3. **The server's view of the train ahead of the real one** (extrapolated up
   to 5 s): the block signal goes to 1 early; fits flicker more than a
   steady КЖ. PROBABLE.
4. **Aspects 8/9 not forced on the client** — the local script, with
   enabled 0 at the chain's end, can give 1. PROBABLE. Fixed in 0.53.5:
   the client takes every aspect 0..9 of the server's heads
   (`net::SignalHeads::apply`, `net::apply_signals`).
5. **The КЛУБ holding an earlier КЖ** (ALSN delay, after_kzh) — stretches a
   transient from 1–4; the rising permitted speed fits the limit coming back.
6. Client and server content differ (a head with no server state). UNKNOWN.

To tell them apart: the client with `OPENRTS_ALSN_TRACE=1` (the first NORMAL
object's aspect and distance vs the green signal's), and the server's
`heads` / `signal <item>` at the same moment.

## 6. Open questions

- RTS: who sets the junction lock byte +56; what drops a state-4 segment;
  "open signals up to here"; why a hand route gives white and an assembled
  one green at the same exit; the ALSN callback's arrays A/B/C and x/y;
  train +4 bit 0x80; whether off-screen heads update.
- openRTS: failed heads' default speed (signals.cpp:436); train +164
  `needed` for players (PROBABLE, :803); the end a non-player train runs
  (:941).
