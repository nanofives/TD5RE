# Round F FB feature 4: 32 PINS and 9 OPPONENTS in the city (TD5RE-only)

## Goal
The city route planner takes 32 pins (the strip geo map's own limit) and a city race takes up to 9 AI opponents
(a 10-car field with one human), with every array, menu row, HUD panel, results table and grid that assumed 24 / 5
checked, and the frame time measured with 9 AI + traffic HIGH + police on.

## What exists today (master + FB features 1-3)
- Pins: `TD5_ROUTE_MAX_WP 24` (td5_roam_route.h:33; 25 users), `TD5_RRACE_MAX_CP 24` checkpoints = via points +
  finish (td5_roam_race.h:47), the geo map's RACE ROUTE refuses more than 24 ("AT MOST 24 POINTS IN THE CITY",
  F11_PARITY.md), `GEO_MAX_PTS 32` on the map itself (td5_fe_geo.c:131).
- Opponents: `TD5_ROAM_AI_MAX 5` (td5_roam_ai.h:49; 22 users); the roam field is the legacy 6-slot grid everywhere:
  td5_roam_ai.c:611 (cars loaded), :695 ("the grid arrays hold 6 spots"), :1321, :1620, td5_roam_mode.c:563-568
  (opponents + their car indices), td5_roam_race_drive.c:905 / :1416, the prefs clamp 0..5 (td5_roam_handoff.c
  prefs_set), the OPPONENTS row `% 6` (td5_fe_geo.c geo_rr_step), Quick Race's city entry clamp 5
  (td5_fe_race.c frontend_geo_entry_launch_roam).
- Fixed [6] arrays: TD5_RoamRaceResult field_slot / field_ticks / field_along_m / field_laps (td5_roam_race.h:77-90),
  TD5_RoamStanding st[6] (td5_roam_race.c:397, :458, :1414), A.st[TD5_LEGACY_RACE_SLOTS] (td5_roam_ai.c:120), the
  cop chase's cc_state / cc_far (td5_roam_race.c:139-140).
- Slot layout: a field over 6 racers moves `g_traffic_slot_base` from 6 to TD5_TRAFFIC_SLOT_BASE (16)
  (td5_game.c:3676). The roam traffic pool (24) and cops (8) start there, but the roam per-slot tables hold 40
  (`ROAM_MAX_SLOTS`, td5_roam_mode.c:55; td5_roam_cops.c:382) and roam traffic caps base + pool at 32 (td5_roam_
  traffic.c session init); the replay recorder holds 40 (`RR_MAX_SLOTS`, td5_replay.c).

## Design
1. **Pins.** `TD5_ROUTE_MAX_WP` 24 -> 32 and `TD5_RRACE_MAX_CP` 24 -> 32; every array sized by them follows; the
   RACE ROUTE refusal text and its count say 32; saved routes keep loading (a count, not a format change).
2. **Field size.** `TD5_ROAM_AI_MAX` 5 -> 9 and a new `TD5_ROAM_FIELD_MAX 10` (humans + opponents) replacing every
   roam use of `TD5_LEGACY_RACE_SLOTS` as a field cap; the [6] arrays above become [TD5_ROAM_FIELD_MAX]. Split screen
   keeps humans + opponents <= 10.
3. **Slot layout over 6 racers.** Keep the game's rule (traffic base 16). Roam tables: `ROAM_MAX_SLOTS` 40 -> 48
   (16 + 24 traffic + 8 cops), the roam traffic cap 32 -> 48, `RR_MAX_SLOTS` 48. Racer slots 10..15 stay empty.
4. **Grid.** The roam AI grid grows from 6 to 10 spots (2 per row, 5 rows; the start point moved back by the extra
   rows, so START stays the line), the cop chase's cops behind it as now.
5. **Menus.** OPPONENTS 0..9 on the SPRINT / CIRCUIT screen and in Quick Race's city entry; session preload
   `TD5RE_ROAM_AI_PRELOAD` up to 9 (car indices for the extra slots from the same fallback set).
6. **HUD / results.** The race positions panel (rr_draw_positions) and the minimap legend sized for 10 entries; the
   normal results table already lists up to 16 racers (to check by frame).
7. **Frame time.** A row with 9 AI + traffic HIGH + cops on the 3 km casco sprint: avg / p95 / max frame ms and the
   sim tick cost against the same row with 5 AI; knob `TD5RE_ROAM_AI_PRELOAD` keeps 5 as the default load if the
   cost is too high (Mariano decides).

## Knobs
`TD5RE_ROAM_AI_MAX` (5..9, default 9: the OPPONENTS row's top value; 5 = old) and `TD5RE_ROUTE_MAX_PINS` (24..32,
default 32).

## What could break
Every 6-slot assumption in roam code that the survey above missed (the grep of `TD5_LEGACY_RACE_SLOTS`, `[6]`,
`< 6` in td5_roam_*.c is the checklist); traffic / cops slot ranges once the base moves to 16 (their rows rerun);
replays with 10 racers (the recorder's slot cap); determinism (rows 3x with tick hashes); save files (none change).

## Test rows
`f-fb-32pins` (plan and race a 32-pin route: 31 checkpoints, GO, finish), `f-fb-9ai` (3 km sprint, 9 AI: all finish,
no long stall), `f-fb-9ai-load` (9 AI + traffic HIGH + cops: frame times, PASS = no stall / leak), `f-fb-9ai-replay`
(VIEW REPLAY of a 10-car race: every frame posed). Plus the v12, replay, tt, cc and roam smoke rows once.

## Out of scope
More than 10 racers in the city; netplay; the strip races' grid.

## As built (2026-12-03)
- Caps: `TD5_ROUTE_MAX_WP` / `TD5_RRACE_MAX_CP` 32, `TD5_ROAM_AI_MAX` 9, new `TD5_ROAM_FIELD_MAX` 10 and
  `TD5_ROAM_MAX_SLOTS` 48 (td5_roam_mode.h) used by roam mode, physics, stream, cops, traffic and the replay
  recorder. Roam traffic now caps at 48 - the cops pool (8): base 6 keeps 24 cars at 6..29, base 16 gets 16..39.
- The field: every roam `TD5_LEGACY_RACE_SLOTS` field cap (session load, race start, standings, cop chase arrays,
  cop target scan, `td5_game_roam_set_racer_field`, the sprint test) is `TD5_ROAM_FIELD_MAX`. Traffic anchors
  (rt_anchors) cover the 10 racer slots. The free-roam drive's "skip a parked racer" test uses `g_traffic_slot_base`.
- Cars for slots 6..9 (the menus fill 1..5): the first car of a fallback set no earlier slot drives.
- Grid: still one spot per 7.5 m row (the 5 m spacing rule never fits two abreast on Diagonal 74). Rows 8 -> 14,
  and the driver path behind START grows with the field past 8 spots (`7.5 x spots + 22.5` m, 90 m for 9); up to
  8 spots it stays 60 m, so a 6-car field drives the exact path it did.
- Menus: OPPONENTS 0..`td5_roam_ai_max()` on the SPRINT / CIRCUIT screen, the prefs clamp and Quick Race's city
  entry. The map's refusal says AT MOST 32 (or 24 with the knob) POINTS IN THE CITY (es_AR added).
- HUD: the positions panel uses 16 px rows for a field over 6 (same height or less than 6 rows did).
- Results: the normal results table takes the roam field through `td5_roam_race_final_field(fe, 16)`: no change.
- Knobs: `TD5RE_ROAM_AI_MAX` (5..9, 9), `TD5RE_ROUTE_MAX_PINS` (24..32, 32). The session preload follows
  `TD5RE_ROAM_AI_MAX`, so every session now loads 10 racers and runs the big-field slot layout (traffic base 16);
  `TD5RE_ROAM_AI_MAX=5` gives back the 6-car field and layout.
- Rows: roam 28 `f-fb-9ai`, 29 `f-fb-9ai-load`, 30 `f-fb-32pins`, 31 `f-fb-9ai-replay`; `TD5RE_SELFTEST_FB_OPP`
  (DEV) sets the opponents of 28/29/31 for the control run. The 32-pin route is the 3 km AI route re-planned
  through START, FINISH and 30 pins placed mid-piece on the route between them (pins near a junction or on the
  pieces START / FINISH snapped to sent the re-plan round a block: 3.19 -> 3.96 km); it re-plans to the same
  3185.7 m / 40 edges.
