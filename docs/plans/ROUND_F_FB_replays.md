# Round F FB feature 1: VIEW REPLAY after a free-roam race (TD5RE-only)

## Goal
VIEW REPLAY works after a city sprint or circuit (single player and split screen): the race as it was
driven, every racer, traffic car and cop where it was, cop light bars and sirens, streamed tiles along
the path, street-style replay cameras. The real results come back after it.

## What exists today (master 485b8f04)
- Ghost recorder `td5_replay.c`: per tick, every actor's pose into a fixed-stride buffer, posed back on
  View Replay with the sim skipped (`td5_game.c` sub-tick loop ~:8665). Index = `simulation_tick_counter`.
  Caps the actor count at `TD5_MAX_TOTAL_ACTORS` (32): roam uses up to 38 (6 racers + 24 traffic + 8 cops).
- Roam discards it: `td5_game.c:5221` (`td5_replay_discard`, F8b, 135 MB at 9 min); the post-race menus grey
  VIEW REPLAY (`td5_fe_race.c:5535`, `:12007`).
- Rebase: `td5_replay_world_shift` shifts every stored frame into the newest origin. A replay session
  starts at the spawn origin again, so a buffer in the final frame is wrong for playback.
- Roam traffic / cop visibility comes from their own state machines (`td5_roam_traffic_alpha`,
  `td5_roam_cops_alpha/_glow/_siren_slot(s)`), which do not tick during a ghost replay.
- Replay camera: authored span-keyed trackside profiles, never ready in roam (`td5_camera.c:4421`), so a
  roam replay would fall back to the chase camera.

## Design
1. **Recording window = the race, not the session.** In roam the recorder arms at session start but only
   writes frames while the race is RACING or FINISHED (after `td5_roam_race_tick`). Frame index = ticks since
   GO (a counter, not the sim tick), so wandering before the race, pause, and a re-armed 3-2-1 cost nothing
   and the index lines up across sessions. A new GO (restart, a second race in the session) starts a new
   recording. Free roam with no race records nothing.
2. **Rebase-safe frame.** Each frame stores the world origin it was taken in (2 x int32 per frame);
   posing adds `(rec_origin - cur_origin)` world units (24.8: x256). The roam path no longer shifts the buffer.
3. **Compact frames.** Per frame only the slots that are on the road are stored (racers always; traffic /
   cops with alpha > 0) with a slot id, alpha, glow and siren byte. Storage is a chain of 1 MB chunks (no
   doubling realloc). Absent slots are parked on playback.
4. **Playback = the same race again, posed.** VIEW REPLAY re-arms the session with the remembered route
   (`td5_roam_handoff_rearm`, AUTOSTART, the RACE AGAIN path) and sets the replay flags. The city race flow
   runs as normal (route, barriers, gantries, grid, 3-2-1), the sim is skipped, and from the GO tick every
   actor is posed from frame k (k = ticks since GO). Roam traffic / cops answer alpha / parked / glow / siren
   from the posed frame. The race flow saves no best time and the race end (results tables, fade) is not
   run in a replay; the replay ends when the frames run out (the existing end-of-recording fade) or on ESC,
   and the frontend goes back to the city race's results screen and post-race menu with the real results.
5. **Tiles.** Streaming already follows the humans' cars; posed cars are the recorded cars, so the same
   tiles are requested at the same race ticks. Measured: posed ticks with the followed car over no resident
   road tile.
6. **Cameras.** Roam replay camera (`td5_replay_roam_camera`): alternates the chase camera (6 s) with street
   "trackside" shots: an eye placed at the car's recorded position 3 s ahead, 5 m to the side (alternating
   sides) and 2.5 m up, looking at the car until it is 2 s past, then the next shot. Uses only recorded data
   and the play index (tick-deterministic). The CHANGE VIEW top-down toggle still works.

## Data / wire / save formats
None on disk (memory only, as the strip replay). No netplay (roam has none).

## Knobs
`TD5RE_ROAM_REPLAY` (default 1): 0 = the old behaviour (recorder off in roam, VIEW REPLAY greyed).
`TD5RE_ROAM_REPLAY_CAM` (default 1): 0 = chase camera only.

## What could break
Strip replays (the strip path stays as it is; roam code is a separate branch in `td5_replay.c`); roam race
end flow (completion skipped only while replaying); the v12 rows, which expect VIEW REPLAY greyed (updated).
Determinism: playback skips the sim; recording only copies state, so recorded races hash the same as before.

## Test rows
`f-fb-roam-replay` (smoke sprint, solo) and `f-fb-roam-replay-field` (smoke sprint, 5 AI, traffic + cops):
race, results, VIEW REPLAY, replay to the end, back on results. PASS when: frames played = frames recorded,
the place-frame position hash of every racer at every posed tick equals the recorded one, 0 posed ticks over
no resident tile for the followed car, the results table after the replay equals the race's, VIEW REPLAY is
enabled in the menu. Reports bytes per minute.

## Out of scope
Saving replays to disk; replay of FREE ROAM wandering; Time Trial ghosts (feature 2 decides).
