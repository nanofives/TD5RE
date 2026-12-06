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

## Design as built (Mariano 2026-12-06: "Deliberate detours", save at least 15%, recommended defaults, ship ON)
Natural bends gave too little: against the inside line a racer drives, the 40-seed census's windows saved 1..10%.
So the walk makes the bend on purpose and the shortcut is its chord.

- **Detour plan** (`tg_detour_plan`, td5_tg_road.c, before the walk): `TD5RE_TG_SHORTCUTS` windows per track (-1 =
  rolled 0..2 per seed, default; 0 = off; N = exactly N). Each window: 4 straight spans, a tight turn out by A
  (`TD5RE_TG_DETOUR_ANGLE_MIN/_MAX`, 60..75 degrees, radius `TD5RE_TG_DETOUR_TIGHT_R` 9000), one long arc back
  across by 2A, a tight turn back to the entry heading, 4 straight spans. The profile is antisymmetric, so the road
  leaves the window on its entry line and heading. The arc is the longest whose shortcut keeps under the lateral cap
  (`TD5RE_TG_DETOUR_DEPTH`, 19500 before the mouth offset). Windows sit in their share of the lap, clear of the fork
  runs (+-30) and of each other.
- **Walk** (`tg_walk_push_section`): inside a window the heading follows the profile, whatever the section rolled.
  At the window's first span the gate (`tg_detour_gate`) looks at the ground ahead. If there is water on the chord,
  more than `TD5RE_TG_SHORTCUT_STEEP_PCT` (20) % steep ground on it, or water under the bulge, the window slides 10
  spans on, past fork runs, up to 30 times. After that it is dropped. A window the walk cannot follow (boxed in after
  10 rejected attempts) is dropped too. Lane changes keep off a window, and a structure in one costs extra.
- **Shortcut** (`tg_shortcut_place` + `tg_shortcut_eval_chord`, td5_tg_branch.c): a `TG_FORK_SHORTCUT` fork over
  the window. Its corridor is a STRAIGHT road on the chord, with rows evenly spaced along it, carried by the
  corridor's own frame (`s_ra_frame`, as a roundabout's or a divided stretch's). Laterals on the main nodes' normals
  folded at the apex: the arc's normals converge on its centre, a few thousand units past the chord (seed 99991,
  rows ~240 units apart). Checks: one lane count and no structure from the widening to R + 2, clear of forks
  (+-12), the road runs along the chord at both mouths, lateral cap, water, steep share, streets, the main road
  elsewhere, and saving `TD5RE_TG_SHORTCUT_SAVE_MIN` .. `_MAX` (15 .. 60 %) against the main road's INSIDE line
  (`TD5RE_TG_SHORTCUT_MEASURE`, 1). Windows that fail are logged (`[SHORTCUT] detour d ... has no shortcut: why`).
  The natural-bend search (old method, laterals) then fills any count left over.
- **Surface / width**: `TD5RE_TG_SHORTCUT_SURFACE` 1 = dirt (default), 0 = the main road's.
  `TD5RE_TG_SHORTCUT_LANES` 1.
- **Marking** (`TD5RE_TG_SHORTCUT_MARK` 1, default): no guardrail on the shortcut's side from the widening before F
  to F + 10, and from R - 10 to R + 2. A direction sign stands on that kerb 5 spans before the widening, with its
  arrow toward the shortcut (the R11 sign pages). 0 = neither.
- **AI** (`TD5RE_AI_SHORTCUT` 1, default): the strip carries an `SCUT` trailer (F, R, corridor first, last).
  `td5_ai_smart_branch` uses it at a shortcut's fork: 0 = the AI never takes it, 1 = the ordinary fork roll
  (about 55 % take), 2 = every AI car takes it. It is the same RNG step in every mode.
- **Scenery and ground**: every flank emitter measures a setback along a MAIN node's normal against
  `tg_carriageway_reach`, and the chord crosses those normals at an angle, so "past the corridor" could stand on the
  dirt (seed 99991: a tree line across corridor span 2200). Three rules: the corridor's own flank set (branch flora,
  R22 tree line, corridor buildings) is not emitted for a shortcut; the on-road guard drops any scenery or furniture
  mesh within the chord's carriageway + 1200 of the real chord line (`tg_shortcut_chord_touch`,
  `TD5RE_TG_SHORTCUT_GUARD`, the build log prints the count); the fork gore runs to the corridor's OUTER edge (where
  the ground skirt starts) and is marked as ground, which closed two corridor-wide crescents of no ground along the
  old bow line. A 36000-high top view still shows a pale crescent near the rejoin; from the ground the same area is
  grass (render-walk cull of a far span at that height, not a hole).
- **Traffic** (`TD5RE_TRAFFIC_SHORTCUT` 0, default): no traffic car is placed on a shortcut corridor. With traffic
  on it (the first fd3 run, seed 99991) a slow car sat in the one dirt lane: two racers hit it at corridor span
  2210 and stalled for hundreds of ticks, the rest queued behind it, and the takers averaged 1837 ticks to the
  rejoin against 278 for the cars on the main road. Without it: 195 against 258.
- **Progress**: unchanged. The corridor has the window's span count (clen = L), so checkpoints and the walker work
  as on any corridor. The corridor's spans are shorter, and that is where the time is gained.

## Tests
Seed 99991 bytes with the knobs at 0 = today's reference. 40-seed sweep: shortcuts built per seed, audits, timed-out
seeds 0, wet spans without a deck 0. Rows: an AI that takes a shortcut (gains spans, finishes) and one that does not.
Framedumps of a shortcut mouth and its length.
