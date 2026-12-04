# Round F FD feature 3: true shortcuts

## Goal
A SHORTCUT is a side road across the chord of a big main-road bend: it leaves the main road at F and rejoins it at R
with FEWER spans than the main road between them, so a car that takes it gains ground. TD5RE-only (generator, AI).

## What exists
- Fork corridors: `s_forks[]` (td5_tg_branch.c) with F, L, R = F + 1 + L, corridor spans appended after the ring
  (`cbase`), corridor length `clen`. Today `clen = L` always: a corridor runs beside its window span for span.
- The network turns long forks into BYPASSES (`tg_net_bypass_plan`, td5_tg_network.c): a free polyline validated on
  the world occupancy raster and the street graph (planarity), bow limited by the world.
- The engine already copes with corridors whose length differs from their window: the TD6 tracks' variable-length
  branches (minimap `varlen` rows, td5_hud.c; the walker maps a corridor's raw spans back to main-ring progress).
- Fork windows are STRAIGHTENED by the walk (`tg_span_in_fork_run`), so a fork never sits on a big bend. A shortcut
  needs the opposite: the main road bends, the side road is straight.

## Census (40 seeds, the round F FD sweep tracks)
Main-ring windows of 30..160 spans, outside fork windows (+-12), whose straight chord is >= 25% shorter than the road
and whose end heights differ by < 12% of the chord: 244 candidates, every seed has 2..10 (99991: 924..1080 saves 33%).
They still have to pass the corridor checks (occupancy, streets, water, grade).

## Design (play choices are knobs; values pending Mariano)
- Placement AFTER the walk (not a planned fork window): scan the ring for windows like the census, best saving
  first, no overlap with forks / structures / the grid / the finish run-off.
  `TD5RE_TG_SHORTCUTS` (count: 0 = off), `TD5RE_TG_SHORTCUT_SAVE_MIN` / `_MAX` (% of the arc saved).
- Corridor: the chord polyline (gently rounded at both mouths), validated with the bypass planner's checks;
  `clen = chord / span length`, < L. Corridor spans appended after the ring like every corridor.
- Surface / width: `TD5RE_TG_SHORTCUT_SURFACE` (0 tarmac, 1 dirt), `TD5RE_TG_SHORTCUT_LANES`.
- Marking: `TD5RE_TG_SHORTCUT_MARK` (0 hidden, 1 rail gap + sign).
- AI: `TD5RE_AI_SHORTCUT` (0 never, 1 by skill via the fork-commit roll, 2 always).
- Progress: on the shortcut a car's accumulated span must jump from F to R at the rejoin exactly as on a varlen TD6
  branch; checkpoints between F and R are crossed when the car rejoins (basis = accumulated span).

## Tests
Seed 99991 bytes with the knobs at 0 = today's reference. 40-seed sweep: shortcuts built per seed, audits, timed-out
seeds 0, wet spans without a deck 0. Rows: an AI that takes a shortcut (gains spans, finishes) and one that does not.
Framedumps of a shortcut mouth and its length.
