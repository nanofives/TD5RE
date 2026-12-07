# Round G GE: free-roam replay camera + city time trial rules (TD5RE-only)

Mariano's decisions of 2026-12-06, plus the orchestrator's answers to the open choices (same day).

## What existed (master 2cb4d313, round F FB)
- Roam replay camera (`td5_replay.c` `td5_replay_roam_camera`): 6 s chase, then ONE side shot 4 m beside where the car
  will be 3 s later, 2.5 m up. No building, ground or line-of-sight test.
- Time trial: RACE TYPE row SPRINT / CIRCUIT / SPRINT TIME TRIAL / CIRCUIT TIME TRIAL / COP CHASE (`td5_fe_geo.c`).
  Also startable while roaming: R in the pause menu, R on the route map, R in the saved-route list
  (`td5_roam_race_start_prefs` read the frontend prefs, time trial included).
- Traffic and cops forced OFF in a time trial (`TD5RE_ROAM_TT_TRAFFIC=1` kept the rows).
- Best key: FNV(driven edge hash, type, laps, wet) -> `routes/tt/<id>.best/.ghost`.
- Ghost: render-only, half alpha, posed in the first parked traffic slot at GO; not shown in the replay.

## Design (as built)
1. **TV camera** (`td5_roam_tvcam.c`, `TD5RE_ROAM_REPLAY_CAM=2` default; 1 = round F FB, 0 = chase only).
   Shot search when the chase spell ends: CORNER candidates = junction nodes (3+ arms) of the planner graph within 40 m
   of where the car will be 2..5 s later; the eye sits on the bisector of two neighbouring arms, as far out (16 to 6.5 m)
   as the drivable surface goes, i.e. at the kerb of the corner, 5 m up. KERB candidates = 2 m in from the kerb beside
   the recorded path 2.5 and 4 s ahead, 3 m up (under the kerbside canopies; a kerb with a median past it scores lower).
   The car must be within 60 m at the cut. An eye must stand over the street (buildings never do), under no deck, on no
   tunnel / building-passage edge. Scoring: how long the line eye -> car stays over the streets (every 3 m a drivable
   test; a block breaks it), above the street and below any deck, within 90 m, sampled every 6 ticks; at least 2 s from
   the cut; corners preferred. Shot ends: car 90 m away, past and 35 m away, 0.3 s out of sight, or 12 s. Three shots,
   then 4 s of chase. Render only: reads the recorded frames and the resident road tiles.
2. **Menu only** (`TD5RE_ROAM_TT_MENU_ONLY=1`): `td5_roam_race_start_prefs` returns -1 when the prefs say TIME TRIAL;
   the map and saved-list toast TIME TRIALS START FROM THE MENU, the pause hint says it. Sprint / circuit / cop chase
   still start from R. RACE AGAIN and RESTART of a menu-started time trial are unaffected (they do not use the prefs).
3. **Traffic** (`TD5RE_ROAM_TT_TRAFFIC=1`): the TRAFFIC row steps OFF / LOW / HIGH for a time trial; cops stay off.
4. **Key** (`TD5RE_ROAM_TT_KEY=1`): FNV(version, START junction node key, FINISH junction node key, type, laps,
   traffic on/off, wet), plus the driven edge hash for a circuit (`TD5RE_ROAM_TT_CIRCUIT_STREETS=1`: a circuit starts and
   finishes at one point, so the loop is the track). Node = nearest graph node with 3+ arms to the pin's road point
   (any node when none within 150 m). Files in `routes/tt2/`; old `routes/tt/` records hold no start or finish, so they
   are dropped: left on disk unread, one log line counts them. A record set over other streets compares the total only
   (checkpoint splits differ).
5. **Ghost**: loaded only when the record exists (best_ticks > 0). With traffic on, the borrowed parked slot may be taken
   by traffic: the ghost re-borrows another parked slot (render-only choice). 50% alpha, not in the replay (unchanged).

## Data / save formats
New folder `routes/tt2/` (same .best text + .ghost binary as round F FB; .best gains key/start_node/finish_node/traffic
lines, read by people only). No wire or config change.

## Test rows
`g-ge-roam-tvcam` (replay field row + camera verdict, 5 frames), `g-ge-tt-menu-only`, `g-ge-tt-traffic`,
`g-ge-tt-traffic-again`, `g-ge-tt-via` (same points, detour round the block east), `g-ge-tt-reverse`.
Run the tt rows after `f-fb-tt-first,f-fb-tt-again`.

## Measured (dev TD5RE_ROAM_SPRINT_WP moves the row to another route)
| route | replay | street shots (corner/kerb) | searches with no eye | car in sight on street shots | eye off street |
|---|---|---|---|---|---|
| smoke sprint, Diagonal 74 | 30 s | 3 / 2 | 1 of 6 | 681 / 681 ticks | 0 |
| Calle 15, narrow one-way | 37 s | 1 / 5 | 0 of 6 | 829 / 829 | 0 |
| Avenida 7 through Plaza Italia | 88 s | 5 / 6 | 4 of 15 | 1964 / 1964 | 0 |

Known limit: no tree / pole positions at runtime, so a tree can stand at the frame edge of a kerb shot.

## Out of scope
Authored camera points, camera collision with props / trees, several ghosts, online records.
