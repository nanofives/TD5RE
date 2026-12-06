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
  No pavement and no paved verge on either side (2026-12-06): the corridor's verge band (`tg_emit_branch_verge`,
  sidewalk page) read as a paved strip down the outer side of the dirt. Grass both sides, from the gore and the
  underlays. `TD5RE_TG_SHORTCUT_PAVED=1` puts the pavement and verge back.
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
  old bow line.
- **The pale crescent (fixed 2026-12-06).** A 36000-high top view still showed a pale crescent inside the bow, about
  one lane wide, over corridor rows ~2190..2201 of seed 99991. It held the same world position from 12000 and 24000
  high, so it was missing ground, not a render cull. Three causes, three fixes, all under
  `TD5RE_TG_SHORTCUT_GORE_CHORD` (1, default; 0 = the bytes before):
  1. The gore's sub-quads ran row k of the main road to row k of the corridor. Near the rejoin those rows cross the
     last tight turn, folded past the arc's centre, and the on-road guard dropped spans 1410..1418. Now each
     sub-quad's branch-side corners are the chord edge point square to the chord from its road-side corners
     (`tg_shortcut_edge_toward`), so no quad folds, and the gore is marked ISLAND (exempt everywhere, like a
     roundabout's island) instead of TERRAIN, which had overridden the road exemption.
  2. Past the chord, the main road's ground skirt starts at `tg_carriageway_reach`, which on fork spans is the
     corridor's lateral, not where the chord is. A pale band ran between them near the fork. A ground UNDERLAY
     (`tg_emit_shortcut_underlay`, ground page, 12 units under the skirt) now runs from the chord's far edge to the
     reach + 1500.
  3. At the two mouths (spans F-1, F, R, R+1) slivers of no ground showed between the road edge and the skirt:
     `tg_emit_shortcut_mouth_underlay` lays the same underlay there.
  Frames over the spot from 2000 (straight down), 6000, 12000, 24000 and 36000: grass everywhere, no mesh of either
  kind rejected by the guard.
- **Seed 2007 grade (fixed 2026-12-06).** The 80-seed sweep (1..40, 2001..2040) failed the network audit's 0.20 grade
  cap on seed 2007 only: span 489 rose 304 units for 300. The detour changes the walk, and the walk put a 36-span bridge
  (489..524) there. The bridge's clearance hump (`tg_apply_elevation`, td5_tg_road.c) is sampled at span midpoints, so
  the deck's first and last nodes carry a little of it that the spans onto and off the deck never budgeted for. The hump
  is now bounded so both stay within the hard cap (minus one unit for NETWORK.JSON's rounding). No knob: only a seed that
  broke the cap changes; 99991 keeps its bytes.
- **Set pieces (round F FD feature 6, fixed 2026-12-06).** Seed 36's petrol station stood on the roundabout corridor of
  F=1214, its kerb inside the piece. The footprint test asked `tg_world_occ_near` with a 150-unit radius, which reads only
  cells whose centres lie that close, and on 1500-unit cells most samples read none. It now also reads the cell each
  sample lies in. Seed 36 leaves the petrol out (no clean site); 99991's L23.lm03, lm01 and lm10 stood on street cells
  and now stand elsewhere. No knob.
- **Nothing above the dirt (2026-12-06, round-FD-greenline).** From the driver's seat, green ground and kerbs stood
  over the dirt on seeds 38, 3, 36 and 2007. The chord's rows took their height from the corridor nodes, but every
  ground emitter (terrain, skirt, gore, underlays, city blocks) knows only the main road and the world heightfield, so
  near the mouths, where the dirt meets the main road's height, the ground stood up to 559 units above it.
  `verify/sc_dirt_audit.py <levelDir> [--tol 8]` measures it: it samples each shortcut's dirt triangles on a grid and
  FAILs per (fork, mesh kind) when any other triangle covers a sample more than 8 units above it. A TUNNEL, GANTRY or
  DECK part 1200 or more above the dirt (`--clear`) is a roof a car drives under: a NOTE line, not a FAIL (seed 24's
  STAGE gantry at its rejoin spans the dirt 2598 up, its leg stands 37 units beside the dirt). `verify/fd_sweep.py`
  runs it on every seed (`dirt=` column, a seed with a FAIL fails). Before the fix every seed with a shortcut but
  99991 failed it. Four fixes:
  1. **Mouth heights** (`tg_shortcut_mouth_heights`, td5_tg_branch.c): each row of the chord within the main road's
     half-width + the dirt's half-width of the nearest main segment takes that segment's height, then blends back to
     its own over `TD5RE_TG_SHORTCUT_MOUTH_BLEND` (4000 units, 0 = off). The rows' heights (`ry`) and the dirt's
     half-width (`half`) live in the fork's frame, and the corridor conform (td5_tg_network.c) follows them.
  2. **Ground clip** (`tg_sc_clip_quads`, td5_tg_branch.c, `TD5RE_TG_SHORTCUT_GROUND_CLIP` 1, 0 = off): every quad
     the terrain, skirt, gore, mouth and chord underlays and city emitters write goes through `tg_write_quad_mesh`,
     which now cuts it against each shortcut's band. Inside the inner half of the dirt the ground is dropped; across
     the outer half and a bank of `TD5RE_TG_SHORTCUT_BANK` (1500) past the edge it is sliced at every chord row and
     pressed to the row's height less 12 (under the dirt) or 3 (on the bank). Steep faces are pressed only over the
     dirt itself (a skirt falling from a main road 479 above the dirt hung over it, seed 2017); on the bank they are
     only cut. The
     gore's and the ground quads' own serializers now use the same writer.
  3. **No divider on a shortcut** (`TD5RE_TG_SHORTCUT_DIVIDER` 0): the avenue divider box (ROAD kind, kerbed, 230 high)
     was built at seed 2007's mouths across the dirt. 1 puts it back.
  4. **Bridge rails at a mouth** (td5_tg_bridge.c): on the shortcut's side of a deck inside a shortcut's fork, the
     parapet and kerb stand at the main road's own edge (shift + scaled width), not at the corridor's reach, which
     put them over the dirt (seed 36, span 1324, +422).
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
