# Round F FB feature 2: TIME TRIAL on a planned city route (TD5RE-only)

## Goal
A solo run against the clock on a route planned in the city (sprint A to B, or a circuit of N laps), with a
best time kept per route: shown before the start, BEATEN / NOT BEATEN (and by how much) at the end, plus a
ghost car of the best run.

## What exists today (master 485b8f04 + feature 1)
- Route identity: the planner hashes the driven edge sequence, FNV-1a over (edge key, direction)
  (`td5_roam_route.c:2369-2374`, `TD5_RouteResult.hash`). Type and laps are not in it.
- Best times: `routes/<name>.best` in the place dir (`td5_roam_race.c:186-256`), keyed by route NAME, the hash
  is written but never compared on load. Every handed-over route is saved as `geo_map`
  (`TD5_HANDOFF_ROUTE_NAME`), so two different routes raced from the map share and overwrite one best.
- The race HUD already shows checkpoint splits against the best and a circuit's LAST / BEST lap
  (`td5_roam_race.c:1190-1230`); the results are the normal results screen (round VE).
- Entry: the SPRINT / CIRCUIT screen (`td5_fe_geo.c`), RACE TYPE row = SPRINT / CIRCUIT (`geo_rr_step`,
  `TD5_RoamRacePrefs.circuit`), then OPPONENTS / TRAFFIC / COPS rows; RACE ROUTE hands the route over with
  AUTOSTART (`td5_roam_handoff.c`).
- Feature 1's roam recorder already captures slot 0's full pose per race tick in a rebase-safe frame.

## Design
1. **Entry.** RACE TYPE cycles SPRINT / CIRCUIT / TIME TRIAL. TIME TRIAL keeps the route's own shape: a sprint
   route is timed A to B, a circuit route over LAPS. New field `TD5_RoamRacePrefs.time_trial`; the race setup
   gets `TD5_RoamRaceSetup.time_trial`. OPPONENTS shows 0 and is greyed; TRAFFIC and COPS are OFF and greyed
   (conservative default, like the stock Time Trial; knob `TD5RE_ROAM_TT_TRAFFIC=1` lets the rows work).
   Same option in the route map's race key (R) when the prefs say TIME TRIAL. Split screen: refused (1 human).
2. **Route identity.** `id = FNV-1a(edge hash, type, laps)`; the file is
   `routes/tt/<id 8 hex>.best` in the place dir, so the best follows the driven streets, not the name or the
   pins (moving a pin that does not change the streets keeps the best; an OSM update that changes an edge
   starts a new best). The file keeps name, waypoints (lat/lon), length, edge hash, type, laps, best ticks,
   splits (sprint) or lap times (circuit), date, car index.
3. **Before the start.** During the 3-2-1 a panel: TIME TRIAL, the route length, BEST m:ss.hh (car) or
   NO TIME SET.
4. **During.** The existing split / lap lines compare with the TT best (+/- per checkpoint and per lap).
5. **At the end.** On the line: NEW BEST -x.xx s or +x.xx s OFF THE BEST (or FIRST TIME SET) for 4 s, then the
   normal race end and results screen, which gets one extra line with the same verdict. A new best writes the
   file atomically (temp file + rename).
6. **Ghost (cheap: yes).** At a new best the player's frames of feature 1's recorder are saved as
   `routes/tt/<id>.ghost` (slot 0 only, place frame: about 4.4 KB a second, ~270 KB a minute). Next run the
   ghost is posed each race tick into one spare racer slot (slot 1: a time trial has no opponents) with
   collisions, AI, traffic awareness and race position off for that slot, drawn at half alpha, no sound, no
   minimap dot. Knob `TD5RE_ROAM_TT_GHOST` (default 1). Render / sim separation: the ghost slot is posed, never
   simulated, and every sim reader that could see it (V2V, roam AI, traffic and cop sight, barriers) skips it.

## Data / save formats
New files only: `routes/tt/*.best` (text, key=value) and `routes/tt/*.ghost` (binary, header with magic, version,
id, frame count; frames of pose + origin). Nothing changes in `routes/<name>.best` or the route JSON.

## What could break
Race results flow (a TT is a race with 0 opponents: the round VE end path is reused); V2V and AI if the ghost slot
is not excluded everywhere (tick-hash A/B with and without a ghost proves the sim does not see it); the RACE TYPE
row order (Mariano's menus); selftest determinism if a row reads a best left by an earlier run (rows delete their
own `routes/tt/<id>.*` at start).

## Test rows
- `f-fb-tt-first`: smoke sprint as TIME TRIAL, no file: NO TIME SET shown, finish, FIRST TIME SET, file written
  with the expected id, results line.
- `f-fb-tt-again`: same row then RACE AGAIN: the best is shown, the same scripted drive gives NOT BEATEN (+0.00),
  the ghost is posed every tick with the place-frame hash of the saved frames, and the race's tick hash equals a
  run with `TD5RE_ROAM_TT_GHOST=0` (the ghost does not touch the sim).
- `f-fb-tt-circuit`: 2-lap circuit TT: per-lap compare, lap times in the file.
3 runs each, identical verdicts and tick hashes.

## Out of scope
Online leaderboards; several ghosts; ghosts in a race with opponents; migrating old `routes/<name>.best` files.

## Questions for Mariano (defaults taken)
1. RACE TYPE: a third value TIME TRIAL (default) or a separate TIME TRIAL entry next to SPRINT / CIRCUIT.
2. Traffic and cops in a time trial: OFF and greyed (default) or allowed.
3. Best keyed by the driven streets (default) or by the pins.
4. Ghost look: half alpha (default) or a solid, colour-shifted car.

## As built (2026-12-03)
- RACE TYPE has four values, not three: SPRINT, CIRCUIT, SPRINT TIME TRIAL, CIRCUIT TIME TRIAL (one TIME TRIAL value
  could not say which shape to time).
- The ghost is never written into an actor during the sim ticks: the borrowed parked traffic slot gets the ghost
  pose only inside td5_render_actors_for_view and is restored after it. The first build posed it at the tick and
  two sim passes that do not ask "parked" saw it (the anti-tunnel depenetration and the slipstream: the player was
  pushed or drafted); render-only posing closes the whole class instead of patching readers one by one.
- The ghost picks the first parked slot of the traffic pool at GO (a car from before the race may still be fading).
- Rows: f-fb-tt-first, f-fb-tt-again, f-fb-tt-circuit, run together in that order (-again reads -first's files).
- Also in this feature, own commit: the rebase-neutral roam physics (TD5RE_ROAM_REL_BODY).
