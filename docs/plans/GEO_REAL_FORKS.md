# GEO REAL FORKS (round 1013 F2 + F2b)

> Status (2026-12-01): **dead**. The strip geo BUILD this describes was deleted in round S
> (`docs/plans/geo_free_roam/S_STRIP_DELETED.md`). Kept as history only.

Driveable forks built from the real map on a GEO track. Module: `td5_tg_realfork.c`.

> "when there's avenues by default those should be driveable as forks, with the
> plazas as well, by default every road that is too close to the main road should
> be treated a driveable fork" -- Mariano, after testing master bc143d22

## Why round 1009 was wrong and this is not it

Round 1009 made a divided avenue an ISLAND fork: the race road was widened
symmetrically to lanes(A)+lanes(B) and split in two, and the far half was a **bowed
copy** of the race road (`sep` 0.16 is `TD5_TG_BRANCH_SEP_MIN`, a bow scale, not a
width). Round 1010 removed it ("you created branches instead of using the actual
map"). This keeps the engine's fork machinery and changes what feeds it.

| | round 1009 | now |
|---|---|---|
| corridor lateral | half-sine bow x `sep` | **measured gap between the two carriageway edges** (AVENUES.JSON `off`, or the matched OSM way) |
| corridor lanes | half of a widened road | the **real** lane count of the way it follows |
| race carriageway | displaced by half the other road (symmetric widening) | **stays where the map has it** (one-sided widening, see below) |
| mouths | wherever the detector put them | **real median openings / run ends / OSM way boundaries with a cross street** |

## How real geometry becomes a fork

1. **Candidates.** `rf_gen_avenue` reads `td5_geo_avenue_at` per span (AVENUES.JSON,
   F1's detector output, untouched): gates are the two run ends and each opening run
   (`open`); a candidate is the block between a gate and the next one far enough
   away (>= 24 spans, merged with the following block when shorter).
   `rf_gen_parallel` finds, per route node, the nearest OSM way within 25 m
   (`TD5RE_GEO_FORK_PAR_MAX_M`) and within 20 deg (`..._ANG_DEG`) of parallel or
   anti-parallel, with at least 0.5 m between the two carriageway edges; its gates
   are run ends and matched-way changes, each kept only if a real cross street cuts
   between the route and that road there (`rf_cross_cut_at`), or a way sharing an
   OSM vertex reaches the route, or the road merges into the route.
2. **Validation.** Not in the start grid, 24-span tail margin kept, route lane count
   constant over the whole window, lanes(A)+lanes(B) <= 8, bend <= 0.045 rad/span
   (`TD5_TG_FORK_MAX_TURN`), corridor on the -t side only (left corridors are parked
   in the engine, see `TD5RE_TG_NET_LEFT`). Every rejection is logged under
   `TD5RE_GEO_FORK_DIAG=1`. **Every fork window, taper tail included, ends
   `TG_RF_FINISH_GAP` (8) spans before the FINISH line**, so nothing is built in the
   run-off past it: `tg_realfork_finish_span()` is the one place that says where the
   finish is (pure `route spans - TD5RE_AUTOTRACK_RUNOFF` arithmetic, because
   `tg_finish_span()` reads fork and tunnel tables that do not exist yet when the forks
   are chosen). A finish the route itself fixes (round 1013 F3: ROUTE.JSON
   `finish_span`, `td5_geo_route_finish_span()`) replaces that function's body and
   nothing else. Checked with a simulated 100-span run-off: the fork at 820..857 is
   refused as past the finish (finish 851) and the selector re-packs the rest.
3. **Selection.** Weighted interval scheduling over the windows (weight = min(len,90),
   avenue x1.05, parallel x0.9): the FULL-width windows `F-8 .. R+2` of two forks stay
   `TG_RF_MIN_GAP` (6) nodes apart; their tapers may overlap and share nodes (the node
   takes the larger width). Parallel candidates that overlap an avenue candidate are
   dropped (the avenue source wins), so a detector that learns a new avenue (F1 adds
   Diagonal 73's second run, spans 337..588) takes over from the parallel source on
   its own.
4. **Window and taper.** The engine's fork has one cross-section at F: main half +
   corridor half. So over each window the route's ring nodes carry lanes(A)+lanes(B),
   widened on the **corridor's side only**: the node moves half the added width
   toward the corridor, which keeps the race carriageway's own edge at the real
   position. The move is recorded as the node's JOG (`jx/jz`), which the tangent pass
   already subtracts, so node tangents and the AI route-heading table do not kink.
   **The width is ramped, not stepped** (F2b): node width = route lanes + `lanes_b *
   f(i)` lanes, f linear over `TG_RF_TAPER_DEF` = 16 nodes (56 m, 7 m of width, about
   7 degrees) in front of `F-8` and behind `R+2`; the lane COUNT is its rounding.
   Before F2b the lane count stepped one lane per node, a 45 degree edge taper: cars
   leaving the rejoin hit it at 130-190 km/h (5 wall events and two pile-ups at spans
   119..124 behind fork 0, none on that stretch with real forks off).
   `TD5RE_GEO_FORK_TAPER` sets the length, `..._TAPER_SMOOTH=1` a smoothstep shape
   (measured no better over 5 seeds).
5. **Corridor.** Fork kind `TG_FORK_AVENUE` + `TG_Fork.real`. `tg_fork_br_shift` for a
   real fork is `-(w*fm/2 + median(k))`: the main half's edge plus the real median,
   `median(k) = |offset(k)| - half of both carriageways`, pinned to 0 at both mouths
   and rate-limited to `TD5RE_GEO_FORK_SLOPE` (default 0.12 span/span, 6.8 degrees)
   from each end. `TD5_TG_BRANCH_RATE` (0.35, 19 degrees) is the ceiling every fork
   stays under, not a shape: with it the median opened as an S that cars at 200 km/h
   could not follow (fork 2: 3 cars jammed at corridor step 6 for 670 ticks at full
   lock). The slope only ever LOWERS the median, so the corridor is never farther
   from the race road than the map puts it. Everything downstream (strip rows, road
   mesh, gore, kerbed island, branch pavement, carriageway reach, occupancy paint, AI,
   traffic) already reads that function.
6. **No double road.** Over a real fork's main spans `tg_emit_geo_avenue` skips the
   scenery carriageway and island (the fork draws them) and keeps only the far-side
   footway, which carries the real per-side width. In the taper spans the scenery
   road is clipped to start where the widened race road ends.
7. **AI lookahead** (geo tracks only, `td5_ai.c`). `td5_ai_smart_branch` looks 7..15
   spans ahead for a fork: a second or less at the 180 km/h a real straight gives.
   `TD5RE_AI_BRANCH_LOOK_SEC` (default 1.5, 0 = the old window) adds that much
   travel, capped at 40 spans. Gated on a loaded geo route, so synthetic races and
   netplay behave as before.

## Direction of the real way (decision)

Diagonal 73's second carriageway flows **against** the race direction on this route
(measured: `oneway_dir` against the route bearing, `verify/geo_peer_direction.py`),
which is the normal opposite carriageway on the right-hand-traffic side. The fork is
driveable **in race direction**, as asked. Consequences: a car on the corridor
travels against the OSM one-way flow; there is no oncoming traffic simulation
(traffic and AI on a corridor follow the span direction, like every fork), so the real
contra-flow is not represented. If a one-way sign/arrow layer is ever added it must
skip real forks. Noted in the in-game CHANGELOG.

## Suspect-fork check

`tg_validate_geometry_safety` capped a span's carriageway reach at the derived
synthetic bow ceiling (`road half + w*(0.25 + bow + 0.5)`), which a real avenue
legitimately exceeds: **76 "suspect fork spans" on Avenida 13 on master bc143d22**
before any real fork existed, now **0**. The ceiling on a span is now
`max(derived, tg_geo_avenue_reach + 1)`, so an avenue's own measured reach is the
limit there and everything else keeps the derived one: a reach past the real
carriageway still trips it.

## Knobs

`TD5RE_GEO_REAL_FORKS=0` all off (the round 1012 behaviour). `TD5RE_GEO_FORK_AVENUE`,
`..._PARALLEL`, `..._PLAZA` per source (PLAZA only toggles the report, see below).
`TD5RE_GEO_FORK_PAR_MAX_M`, `..._PAR_ANG_DEG`, `..._TAPER`, `..._TAPER_SMOOTH`,
`..._SLOPE`, `TD5RE_GEO_FORK_DIAG=1` (reasons). `TD5RE_GEO_FORKS=0` still pins the
synthetic ladder and so also disables these. Dev only:
`TD5RE_AI_BRANCH_FORCE_P0=0|1` pins slot 0's fork choice for a capture.
`TD5RE_AI_BRANCH_LOOK_SEC` as above.

## Plazas (source 2): measured, not built, and the design that builds them

Not this round (agreed with the orchestrator). `rf_plaza_report` logs the numbers per
ring so the next round starts from data. On Mariano's route (race.log, `[REAL FORK] plaza`):

| | Plaza Miguel de Azcuenaga |
|---|---|
| ring (OSM junction=circular/roundabout, named) | r = 91 m, 182 m across |
| the route runs along it | nodes 260..341 (81 spans), 270 m of arc |
| the other side of the ring | 303 m of arc (87 spans), up to 182 m from the route |
| what the corridor machinery allows | 65 m lateral (`TD5_TG_R8_LAT_MAX`), a rate limit, ground that stops 70 m from the route, corridor step k = main node F+1+k |

So the far arc cannot be a corridor of the existing kind: it is 2.8x further out than
the lateral cap, it has 87 spans where the main side has 81 (a corridor has exactly
R-F-1 spans, each riding one main node), and nothing past 70 m has ground under it.
Round 1013 F1 (sibling branch) separately vetoes facade meshes inside the ring.

### Design: the FREE corridor

A fork corridor that owns its geometry instead of riding main node + lateral shift.
Everything else (span records, jump table, type 8/9/10/11 spans, AI fork choice) stays.

1. **Data.** `TG_FreeCorr { int F, R, len; TG_Node *v; }`: `len+1` nodes of its own
   (x, y, z, tangent, width, lanes; jog 0) in a new `td5_tg_realfork_free.c`. Built
   from the ring's OSM ways ordered from the entry mouth to the exit mouth along the
   far arc, resampled to `TD5_TG_SPAN_LENGTH`, height from the same
   `tg_road_node_fill` chain the main nodes use. `len` is the arc length in spans
   (87), no longer R-F-1.
2. **One accessor.** `tg_fork_corr_frame(fi, k, &x,&y,&z,&tx,&tz,&w)` returns
   `nl->v[F+1+k] + shift*normal` for every existing fork (byte-identical, so the
   synthetic gate stays 00FB76E8) and the free node for a free one. The 14 sites that
   call `tg_fork_br_shift` today switch to it: `td5_trackgen.c` (strip rows x2, corridor
   trees, road mesh, branch pavement, the tunnel/bridge tie: 6), `td5_tg_branch.c`
   (carriageway reach, verge, kerbed island: 3), `td5_tg_bridge.c`,
   `td5_tg_network.c` (x2), `td5_tg_avenue.c`.
3. **AI + span mapping.** `tg_emit_routes` maps a corridor span to main node F+1+ck for
   its heading byte: it takes the free node's tangent instead. The corridor's
   normalised span (`span_norm`) needs `k -> main span` for a corridor longer than the
   main side: nearest main node by arc length, stored once per free fork.
4. **Ground + scenery.** `tg_far_reach()` (30000 = 70 m) bounds the far band; the free
   corridor adds its own ground skirt along its nodes (the plaza interior is a park in
   OSM: AREAS.JSON), and `tg_carriageway_reach` has to answer for main spans near the
   plaza with the distance to the far arc, or the facade/tree emitters stand scenery on
   the road (the 76 "suspect fork" warnings were exactly this question asked of a
   scenery road).
5. **Validation.** Same as an avenue corridor: not in the grid, bend <= 0.045 rad/span
   (a 91 m ring is 0.038 rad/span at 3.5 m spans, so it passes), 24-span tail.

Size: about 900 to 1300 lines. New `td5_tg_realfork_free.c` (ring ordering + resample +
validate, ~350), the accessor and the 14 call-site conversions (~250 touched,
mechanical), ground skirt + carriageway reach (~300), AI/span mapping +
`tg_fork_of_corridor` for unequal lengths (~150), verification harness (~100). Risk is
the strip writer and the byte gate, not the geometry. One dedicated round, with
`verify/geo_realfork_run.ps1` unchanged as the judge (it already bins by the fork
table).

## Verification

`verify/geo_realfork_run.ps1` (AI race with trace, car damage off, one tag per run,
`-Seed`, `-FramedumpSpans`) and `verify/geo_realfork_report.py` (fork entries per fork,
stalls excluding parked rows, contact events and INCIDENTS per segment, binned over
the same spans before and after). The framedump hook reads the ring-normalised span,
so a frame INSIDE a corridor is asked for by its main-span number with
`TD5RE_AI_BRANCH_FORCE_P0=1`.

### Measured on Mariano's route (La Plata, 951 spans, 6 AI cars, no traffic, damage off)

`TD5RE_RACE_SEED` under a trace only varies each car's fork roll (the rest of the race
is deterministic), so "before" is ONE run and "after" is five seeds (11, 22, 33, 44, 55).

| | before (`TD5RE_GEO_REAL_FORKS=0`) | after (5 seeds) |
|---|---|---|
| forks on the route | 0 | 5: Diagonal 73 x3 (F 59, 171, and the parallel-road source's 420), Avenida 13 x2 (757, 820) |
| car-passes that took the corridor (30 per fork) | - | 15, 18, 17, 15, 12 |
| cars finishing | 6/6 | 6/6 in every seed, mean finish tick 3587 vs 3408..3758 |
| stalls (plateau >= 90 ticks, <= 2 spans, before the finish area) | 20, 5363 ticks, longest 1100 | 4..10 per seed, 520..1927 ticks (mean 991), longest 171..607 |
| contact events / incidents (events merged when one car's contacts are <= 90 ticks apart) | 696 / 44 | 303 / 72 |
| `[REAL FORK]` suspect fork spans (geometry-safety) | 76 | 0 |

Before-stalls are mostly the sharp bend at 884..891 (11 of the 20) and the start grid,
the plaza and 597..605, none of them forks. After-stalls: the same pre-existing spots
plus pile-ups 6..12 spans into a corridor (spans 177..183, 428..430, 826..829) in
about half the seeds, and a spin after fork 0's rejoin in one. Every one of those is a
car at 150..190 km/h at full lock with 26000..36000 of rear slip: the geometry is smooth
at those spans (the corridor leaves at 6.8 degrees), the AI is the weak part. Things
that did NOT fix it, measured over the same seeds: a smoothstep taper (mean stalled
ticks 2576), a 28 or 40 node taper, the route-heading byte following the corridor
(trace bit-identical, the AI does not read it there), a 0.06 or 0.03 opening slope
(1008, 798: inside the noise, and 0.03 builds 1.5..2.9 m medians where the map has 3.7..7.5).
What helped: the 16 node linear taper (the stretch behind fork 0's rejoin, spans
119..162, went from 29 events / 5 incidents with two cars stuck 300+ ticks to 0, 0, 80,
5, 1 events over the five seeds; the 80 is one car stuck at spans 137..143) and the
gentler opening (the S at fork 2 that jammed 3 cars for 670 ticks).

### Corridor-mouth spins: measured cause, four fixes tried, none kept (F2b time box)

`verify/geo_fork_mouth.py` parses the strip and prints, per tick, each car's lateral
position, velocity heading error, steering, rear slip and speed through a mouth; the
AI lane brain was dumped per tick as well (temporary instrumentation, not kept).
Seed 55, fork 1 (F=171), a spinner (slot 2) against clean cars (slots 3, 4):

- Every car, spinner or clean, arrives at corridor step 0 with its VELOCITY 13..28
  degrees off the corridor, pointing toward the main road, at lateral +0.5 (left half of
  the 2-lane corridor), and goes from steering +0.1 to -1.0 (full lock) within two
  ticks. Clean cars lose ~40% of their speed in those two ticks (446 -> 253, 351 -> 207),
  rear slip 10000..16000, and recover; the spinner arrived at 613 units/tick, kept
  sliding (rear slip 39000 at step 6) and parked on the right wall at step 8.
- The corridor itself is smooth: its centreline heading is 0.0 degrees for steps 0..7
  and 6.8 degrees only where the median opens (steps 9..), so this is not geometry.
- The AI's lateral target is what flips. On the ring a car that rolled "take" holds the
  take anchor (0.86 of the 4-lane road). In the last three ticks it falls to 0.70, then
  0.30..0.60: (a) `td5_ai_smart_branch` scans from d = 1, so ON the fork span the pull is
  gone (`bpull` 1.00 -> 0.00); (b) the ray avoidance term follows the MAIN ring, where the
  road past F is only the left half, and pulls the target 0.15..0.20 left; (c) the
  `[GEO CORNERS]` wall margin is measured on the look-ahead span (span + 2), which past F
  is the narrow main half (margin 0.30), and clamps the 4-lane target to [0.30, 0.70]
  (the exact 0.699 and 0.300 in the dump). The car then enters the corridor at corridor-
  frame u 0.3..0.45 (its target is 0.62..0.8), leaning left.

Tried, 5 seeds each, mouth-spin stalls (stalls starting F+4..F+14) and mean stalled ticks;
baseline is 11 and 991:

| change | mouth stalls | mean stalled ticks |
|---|---|---|
| keep the pull through the fork span + no leftward ray avoidance while a take is held | 20 | 1454 |
| measure the wall margin on the current span while a pull is held | 24 | 1908 |
| kinematic approach-speed cap into every real split, 400 units/tick at the split | 20 | 1922 |
| same cap at 500 units/tick (cars rarely exceed it) | 11 | 1079 |

Every one that changes what the field does near a mouth makes it worse, and the cap
shows it is not arrival speed alone (a slower, tighter pack jams). So the table above is
NOT a recipe; the next attempt should start from the frame hand-off, where the car's
lateral state in the 4-lane ring frame has to become a corridor-frame state (u 0.70 in
the ring is u 0.40 in the corridor) while three AI terms disagree about which road it is
on, and should add a per-tick lateral-state trace to the harness first.

Unverified by a negative control: the relaxed suspect-fork ceiling. This route has no
far parallel road to trip it (80 m / 60 degrees finds no candidate, 60 m / 25 degrees finds
the same five forks); the ceiling on an avenue span is that avenue's own measured reach.

## Round 1014 A: continuous avenues, median ends, mouths (merged forks)

Mariano's six picks on La Plata (level091, master 22c2bfda), all decoded through
MODELS.DAT (entry, slot) + MESHTAG.BIN (centre, radius, vertex count all matched the
rebuild, so the rebuild IS his build): 2 and 9 `branch-road p0:ROAD` (the scenery
opposite carriageway, not driveable), 3 `other p44:SIDEWALK` (the corridor's branch
slab), 4 and 16 `road p2:GREEN+121` (a median island), 15 `other p44:SIDEWALK` in a
corridor.

### Causes (measured)

1. **Flicker, "one block road, next block avenue" (2, 9, 15).** The avenue's real median
   openings are 2 spans wide (`open` runs `58-59, 114-115, 169-170, 225-226`), so the
   candidate blocks (`F=58 R=115`, `F=114 R=170`, ...) have full-width windows `F-8 .. R+2`
   that overlap across the opening. `rf_select` keeps windows `TG_RF_MIN_GAP` apart, so
   it took every other block, and the blocks in between were left as a scenery
   carriageway that looks like road and has no span. 7 forks, 314 corridor spans, 40%
   of the 784 avenue spans.
2. **Start grid.** `F` was clamped to `GRID_SPAN + 12 = 36`, a value whose window
   (`F - 8 - 16`) always failed "inside the start grid", so the first fork could not
   begin before span 58 and 34 spans of avenue after the grid were scenery (item 2's
   pick sits at span 52..55 in the widening taper, where the scenery quad is a 1.2 m
   sliver beyond the widened race road).
3. **Median (4, 15).** `tg_emit_avenue_divider` only fills kerb to kerb when the gore is
   at most `TD5_TG_R11_MEDIAN_MAX` (6 m). A real median is 3.7..8.7 m, so beyond 6 m it
   fell to the 0.32-scale island capped at 520 units with bare gore floor either side,
   and the planted / barrier / kerbed ladder (`fork_index % 3`) changed the strip's
   look from one avenue to the next.
4. **Pavement at the mouth (3).** (a) `tg_geo_avenue_reach` reported the REAL opposite
   carriageway's far edge over a real fork's corridor spans, up to a median-width (1.6 m
   at the mouth) beyond the corridor's own edge, and the ground skirt starts at
   `reach + 200`: a see-through wedge beside the first corridor spans (the cyan in the
   free-cam frame). (b) The corridor's own branch slab (1081 units, biome width) and the
   ring's far footway (real per-side width) were both laid on the same lateral, 40 units
   apart. (c) `tg_av_emit_far_pavement` dropped the first corridor span: its
   `|edge| < node half width + 50` test reads `3000 < 3050` for the span where the
   corridor's outer edge IS the node's outer edge.
5. **Median opening (16).** At an `open` span the scenery path emitted the opposite
   carriageway and then NOTHING (no island, no footway, no fill), and the skirt starts
   past the far carriageway: a slot to the sky between the two roads. The scenery island
   was an open prism (no end caps), unlike the fork island.

### What changed

| | change | knob (default on, `=0` restores) |
|---|---|---|
| 1 | avenue candidates for EVERY gate pair, weighted by full length (cap 90 removed), so one fork runs through the 2-span openings | `TD5RE_GEO_FORK_MERGE` |
| 2 | F clamp = `GRID + 2 + widen + taper` (50), the first F whose window clears the grid | (same knob) |
| 3 | a real fork's island is always kerb to kerb, planted; `tg_median_at_raw` mirrors it | `TD5RE_GEO_FORK_ISLAND` |
| 4a | avenue reach over a real corridor span = the corridor's own (fork loop answers) | `TD5RE_GEO_FORK_REACH` |
| 4b | no branch slab where the ring's far footway lays the pavement (`tg_realfork_walk_owned`) | (MERGE) |
| 4c | far footway only dropped when its edge is genuinely inside the race road (-1 not +50 in a fork) | (MERGE) |
| 5 | paved flush opening between carriageways; footway continues; scenery island capped at both ends | `TD5RE_GEO_AVENUE_OPENING`, `TD5RE_GEO_AVENUE_CAPS` |

Inside a merged fork the median opening is NOT an opening: the corridor is one carriageway
across the cross street, the island is continuous, the footway is continuous.

### Dev tooling

`TD5RE_FREECAM_TOUR="name:x,y,z,yawdeg,pitchdeg;..."` (td5_camera.c, dev only) puts the
free camera at world poses and dumps a PNG per pose; `TD5RE_FREECAM_TOUR_SPAN=N` starts it
when the player reaches span N and `_FREEZE=1` pauses the sim there. **A fork corridor
only draws while the player is near it**, so a pose far from the car shows void (cyan) where
the corridor is; park the car in the fork first (`TD5RE_AI_BRANCH_FORCE_P0=1` +
`_TOUR_SPAN`). `verify/geo_r1014a_tour.ps1` runs it, `verify/geo_r1014a_poses.py` turns a
pick string into a pose (behind the pick, and a top-down one).

### Measured (La Plata, Mariano's route, 784 avenue spans)

`verify/geo_r1014a_coverage.py` reads MODELS.DAT + MESHTAG.BIN and says what each avenue span
is made of (a `branch-road` page-0 mesh in a RING entry is a scenery carriageway: road
surface, no span record).

| | master 22c2bfda | this branch |
|---|---|---|
| forks / corridor spans | 7 / 314 | 4 / 587 |
| avenue spans with a scenery carriageway ("looks driveable, is not") | 469 (60%) | 196 (25%) |
| avenue spans with neither island nor opening fill | 291 | 61 |
| avenue spans with no far footway | 42 | 2 |
| first fork starts at | 58 | 50 |

Scenery-only that is left, with the reason: 25..50 start grid; 226..253 and 335..364 bends of
0.089 / 0.213 rad/span (cap 0.044, the shifted carriageways fold); 547..586, 699..725 and
1032..1074 the route's own lane count changes inside the window (the fork's lane arithmetic
needs one number). Those stretches keep the kerbed island with closed ends and the paved
openings, and nothing is claimed drivable there.

Synthetic gate (`verify/geo_tags_identity.ps1 -Arm synthetic`, SELECTED.TXT moved aside):
MODELS.DAT 12982584 B `298DB07B141160AAFED83C3941DD1580`, STRIP.DAT 144714 B
`0641EDB7787600D236AE7B51186888DD`, TEXTURES.DAT 1605328 B `F69A8CBB6A3FFCA4757360F5AC39234B`,
identical between master's exe and this branch's. Self-test smoke 13/13.

### AI races: what the long forks cost (3 seeds each way, 6 AI cars, damage off)

`geo_realfork_run.ps1 -Seed N` (11, 22, 33), `geo_realfork_report.py --ring 1261 --finish 1150`.
new_22 was cut by the harness deadline at tick 3613 (the others finish near 4500), so it
understates the new arm.

| | master | branch |
|---|---|---|
| contact incidents inside fork windows + corridors | 151 | 74 |
| wall events inside fork windows + corridors (one stuck car in seed 11 is 395 of the new 569) | 577 | 569 |
| wall events in the stretches BETWEEN forks | 763 | 1282 |
| plateau stalls | 31 | 61 |

Cause, measured: the cars reach span 240 at 630..860 units of speed (`long_speed / 256`)
against 450..560 on master. Master's five mouths between spans 58 and 226 each cost the
pack ~40% of its speed (the open mouth-spin item), so it never got up to speed; with one fork
the cars run 175 spans without a mouth and arrive at the 0.089 rad/span bend at 250..275
(and at 335, 565..610, 880..890) at ~280 km/h. The same bends stall cars on master (seeds
11 and 22: spans 265..267), it is the pack's speed that changed. Not fixed here: it is the
AI's corner-speed model, not the road (`td5_ai_driver.c`, `TD5RE_AI_DRIVER_CORNER_*`; that model was deleted in round Z, 2026-12-02).
`TD5RE_GEO_FORK_MERGE=0` brings master's selection back.

## Round 1015 E: plaza forks (BUILT)

Mariano, round 1015 item 9: "near plaza azcuenaga this road became undriveable (level091 L91
e53 s14 road p0:ROAD pos 248795,-186,-185415), if a road passes through a plaza by default i
should be able to drive to both sides of the plaza". The pick is route node 216, 10.9 m beside
the route: the scenery far carriageway of Diagonal 73 (a `branch-road` page-0 mesh in a ring
entry, no span record) in the 17 spans between the end of avenue fork 0 (R=205) and the ring.
Module `td5_tg_plazafork.c`; the free-geometry corridor this document asked for above.

### Shape

A route that runs along a `junction=circular` ring (named or not) gets ONE fork whose corridor
goes round the far side of the ring:

| rows (corridor step k) | geometry |
|---|---|
| `0..k1` (entry, classic) | the main node's ORIGINAL centre line (node minus its jog) plus the corridor lateral `(la+lb)*lw/2 + median(k)`; the median opens at 0.12 span/span and is held at the real gap the avenue sidecar gives (3.74 m on Diagonal 73), so these rows ARE the far carriageway and the avenue code (island, far footway, scenery skip) treats them as an avenue fork's |
| `k1..len-kx` (free) | a node chain of its own: the ring's far arc, entered along the street's axis and left onto the exit street's axis, Laplacian-rounded (300 passes, 10 m pinned at each end), resampled to equal steps |
| `len-kx..len` (exit, classic) | mirrored: converges on the main half over the rate-limited median |

`k1 = (last straight route node before the bend) - TD5RE_GEO_PLAZA_LEAD_IN (14) - (F+1)`, `kx =
R - (first straight node after the exit bend) - LEAD_OUT (10)`. The corridor leaves the avenue's
line 14 nodes before the bend and rejoins 10 after it, so it takes the junction as a wide
diagonal: tightest corner of the whole chain 24.9 m (13.4 m with lead 4/0 and 100 passes, the
first cut: a car crashed at the exit mouth, seed 33, 245 events), straying at most 4.1 m from the ring way where it follows it
(the lawn starts 9 m from the ring way). The fork has exactly `R-F-1` spans like every other
fork (span records, type 8 / 9 / 1 / 10 / 11, jump table, `lanes(F) = lanes(F+1) + lanes(B0)`);
on the free rows a span is `chain length / free rows` long (3.4 m on Azcuenaga, 0.97x a route
span; the road texture's V runs at that rate, `tg_road_v_scale`).

Everything that needed the corridor's position reads ONE view, `tg_pf_view(fi)`: a node list
whose `v[F+1+k]` is corridor row k, so the emitters that already take `(nl, mb)` take
`(view, mb)` with shift 0 (strip rows, road quad, branch sidewalk). The consumers of the old
lateral were each taught the free geometry in their own place:

| consumer | what changed |
|---|---|
| strip rows, jump table, `LEFT/RIGHT.TRK` heading bytes | rows from the view (`td5_trackgen.c`, `tg_emit_routes`) |
| main half | `tg_fork_main_shift` / `tg_pf_main_wscale`: the route's own `la` lanes at every node width the wedge ramps through |
| ring road between the classic zones | NOT a fork span: `tg_fork_of_main`, `tg_span_in_fork_clear`, `tg_fork_side_at`, the far-band fork gate and the strip's main-half rows stop at the classic zone + wedge, so the plaza arc's lanes, sidewalks, lawn, ribbons and streets are exactly what they were |
| the corridor leaving the road (wedge, `TG_PF_WEDGE` = 7 spans) | a paved quad between the main half's right edge and the corridor's left edge (`tg_pf_emit_wedge`); the classic gore cannot, it is a lateral strip; the skirt starts at the road's own edge there (reach 0), or the crotch of each mouth was a slot to the sky (found on the coverage map) |
| carriageway reach | classic spans only (`tg_pf_reach`); the free rows are 100..180 m out |
| occupancy raster + ground bed | the free rows are painted DRIVABLE and the terrain conformed under them BEFORE the plaza ribbons are laid, so the ribbons (round 1014 B) stop short of the corridor: no second road on the far arc |
| far-band ground | the apron's ring points sample the natural terrain and its planes rose 1..3 m above the corridor (buried road: the car drove UNDER the surface); `tg_emit_far_band` pins ring 2 on the corridor crossing, 300 units under the road |
| avenue scenery (road, island, far footway, reach) | skipped where a corridor row lies within three lanes of it (`tg_pf_scenery_clash`) and over the wedge |
| preview points, geometry-safety ceiling, NETWORK.JSON | the corridor's own rows |

### Window rules (what the selector does)

A plaza candidate is `(F, R)` from the route alone: the straight street before the entry bend
and after the exit bend (heading within 1 degree over 9 nodes), the ring run (route nodes within
12 m of the ring way), and the free chain checked on the RAW route first (street axis meets the
ring, corner >= 8 m, stretch within `TD5RE_GEO_PLAZA_STRETCH_MAX`). Options per ring run: F ten
nodes before the bend, and right after each avenue fork candidate that ends on that street
(`F = R_avenue + 1`); R five nodes after the straight resumes, and right before each avenue
fork candidate that starts on the exit street (`R = F_avenue - 1`). The corridor carries
`min(ring lanes, route lanes)` lanes (the reader gives every plaza-named ring way the 3-lane
plaza floor, the street is 2), which makes lanes(A)+lanes(B) equal to the avenue forks' 2+2,
and that is what lets `rf_compat` allow end-to-end adjacency (full-width nodes of two forks
overlap only when they agree). Without adjacency the usual 6-node gap applies. On La Plata the
selector chose avenue 0 (94..205) + PLAZA AZCUENAGA (206..342) + avenue (343..526): the far
carriageway of Diagonal 73 runs on through both cross streets and round the ring, driveable end
to end. Plaza Dardo Rocha is REFUSED (`[PLAZA FORK] REJECT`, 2.23x to 2.49x): its far arc is
395 m against the route's 142 m, so a corridor with one span per main span has spans 7.8 m long.
It was built once with the limit at 2.3 and the AI batch showed it: seed 22 had 2150 wall events
and 8191 contact-ticks in the plaza window, seed 11 745 contact-ticks (the driver's corner cap
reads the normalised span ring, which is 2.2x too short there). Building it needs a
variable-length corridor (a jump table that maps more than one corridor span per main span) or a
stretch-aware driver, see "What remains".

Reasons are logged per refusal under `TD5RE_GEO_FORK_DIAG=1` (`[PLAZA FORK] REJECT ...`), and
`[PLAZA FORK] summary` names every ring plaza the route runs along and whether it got a fork.

### Knobs

`TD5RE_GEO_FORK_PLAZA=0` restores master (plaza report only). `TD5RE_GEO_PLAZA_STRETCH_MAX`
(1.6) refuses a plaza whose far arc needs spans longer than that many route spans (Azcuenaga
needs 0.97x, Dardo Rocha 2.23x).
`TD5RE_GEO_PLAZA_SMOOTH` (300) Laplacian passes, `TD5RE_GEO_PLAZA_LEAD_IN` (14) /
`TD5RE_GEO_PLAZA_LEAD_OUT` (10) how early the chain leaves / how late it rejoins the avenue's line.
`TD5RE_GEO_PLAZA_DUMP=1` writes `log/pf_chain_<fork>.csv`. Tools: `verify/geo_r1015e_strip.py`
(STRIP.DAT: types, lanes, continuity, clearance), `verify/geo_r1015e_run.ps1` (the 1013 harness
with `|` separated `-Extra` and a window size, for free-cam tours).

### Traps found

* **The scenery stream is not done when the race starts.** The corridor's entries are the LAST
  of the 457 (worker finished in 16.6 s); at the harness's 4x fast-forward the car reaches span
  273 before them, and the untextured fallback ribbon (flat grey, no lane paint) is drawn in
  their place. Free-cam frames of a corridor need `-FastForward 1.0` (this is also the "free-cam
  tour renders the corridor flat grey" of round 1014 A).
* The far-band apron is a 3-quad planar patch per 4 spans whose ring points sample the natural
  terrain: anything 100+ m out on a slope can be under it.
* A coverage map (rasterise MODELS.DAT's quads by kind, magenta = no quad) finds the see-through
  slots a frame misses.

## Round 1015 A: the window fits the room, the median breaks, the finish covers the avenue

Mariano's picks 1, 3, 6, 13, 17, 18 on La Plata (level091). Master e7d89db0, route derived 2026-10-09 21:27
(spans 1310, finish 1206): 3 real forks (F=94 / 343 / 945), census 71 arms accepted, 23 beyond an avenue, 0 corridor
drops. Note: that route's lane profile (3 lanes up to span 38 and 245..311, 2 elsewhere) is what refused the first fork.

**Window fit (`rf_fit_window`).** The full-width window F-8..R+2 and the ramps in front of and behind it used to need
the route's lane count constant over `[F-8-16, R+2+16]`. Now: the fork body F..R+1 keeps the exact count `lanes(A)`; the
approach nodes and the ramps may carry MORE lanes than `lanes(A)` (up to `lanes(A)+lanes(B)`): the node width is
`max(route lanes, lanes(A) + lanes(B) * f)`, so a 3-lane flare is only widened by what is missing (`extra =
want - route lanes`, the node moves half of `extra` toward the corridor). A node with FEWER lanes ends the ramp. Each
ramp is as long as the grid (`GRID+2`), the finish and the lane profile allow, 6 nodes at least (`TG_RF_TAPER_MIN`,
9.5 degrees), 16 at most. The first fork of a run SLIDES its start (up to 24 spans) to the first clean window, because
the road where an avenue begins is usually still turning onto it (Diagonal 73 leaves Calle 40 at spans 35..38).
`TD5RE_GEO_FORK_TAPER_FIT=0` restores the round-1014 rule.

| | master e7d89db0 | now |
|---|---|---|
| Diagonal 73, first run | F=94 R=205 (spans 47..93 scenery only) | F=46 R=209 |
| Diagonal 73, second run | F=343 R=526 | F=328 R=565 |
| Avenida 60 | F=945 R=1063 | F=901 R=1075 |
| Avenida 7 | none (window refused) | F=1130 R=1174 |

Still scenery-only: Diagonal 73 spans 209..236 and 315..327 (bend of 0.18..0.23 rad/span in the window), Avenida 13
(678..708, bend 0.47), Avenida 7 1115..1129 (bend) and 1175..1306 (the finish is at 1206, forks stop 8 spans short).

**Openings.** `AVENUES.JSON open` was measured at a RAW-polyline point within 1.7 m of a street's centre line: for a calle
at 45 degrees the footprint on the median is 3 spans long and the sampled span is a few spans off the written one. The
generator now re-measures at load (`td5_geo_avenues.c av_refine_openings`): conditioned route node + median midline,
nearest non-avenue way within its OWN half carriageway, parallel ways (<25 degrees) excluded. 32 -> 87 open spans over
the five avenues. In a real fork's window an open span gets no island (the neighbours get end caps through
`tg_median_at_raw`) and its gore floor is laid FLUSH with the road page (`tg_emit_gore(..., flush)`). The corridor itself
does not break: it is one span chain, and a car cannot cross the paved gap. `TD5RE_GEO_FORK_OPENING=0`,
`TD5RE_GEO_AVENUE_OPEN_REFINE=0`.

**Start of an avenue.** `av_backfill_starts` walks each avenue's first row back up to 12 spans on the same road graph
(same-name one-way way, anti-parallel, same side, 375 units per span): Avenida 60 now starts at 893 (was 904, the first
route vertex after the plaza), Diagonal 73 at 39 (was 47). `TD5RE_GEO_AVENUE_BACKFILL=0`.

**Holes.** `tg_geo_avenue_reach` took one span of slack ahead of the first row, so the pavement, railing and ground skirt
stood down over a span with no carriageway (`TD5RE_GEO_AVENUE_ENTRY_SLACK=1` restores it), and the skirt's inner edge,
pulled out to clear a carriageway that starts a node later, left an uncovered strip: `tg_emit_ground` now closes it with
a ground quad from the road edge (not on a fork's main spans, whose gore floor is at the same height). A quad with two
coincident corners is dropped by the renderer: the filler is at least 1 unit wide at both ends. A median that tapers to
nothing (under 0.7 m) now gets a flush paved sliver instead of an empty gap (`TD5RE_GEO_AVENUE_WEDGE=0`).

**Finish.** On a divided avenue (Avenida 7, span 1206) the gantry's far leg and the banner go to the far carriageway's
outer edge and a second chequered band is laid on it (`TD5RE_GEO_FINISH_AVENUE=0`).

**Not done.** Item 17 at span 853 (Avenida 13, 836..858): OSM does map the opposite carriageway 10 m away, but the route
drives that stretch AGAINST the way's one-way direction, so the in-direction carriageway is on the LEFT, and left
corridors are parked (`TD5RE_TG_NET_LEFT`). The detector also ends the run at 708 (the gap narrows from 15.6 to 9.7 m,
outside the +-1 lane band).

### Results (round 1015 E, master e7d89db0 route; same 3 seeds 11 / 22 / 33, all-AI field, 640 s)

`verify/geo_r1015e_run.ps1` (the 1013 harness), base = master exe, after = this branch with the
final defaults. Plaza window = ring spans 198..344 plus the corridor.

| | base s11 / s22 / s33 | after s11 / s22 / s33 |
|---|---|---|
| plaza window wall events | 51 / 34 / 78 | 17 / 18 / 12 |
| plaza window incidents | 15 / 14 / 15 | 5 / 6 / 5 |
| plaza corridor events | 5 / 2 / 1 | 16 / 13 / 17 |
| cars on the plaza corridor | 4 / 3 / 1 (of 6) | 4 / 3 / 4 |
| whole-route wall events | 297 / 583 / 280 | 183 / 279 / 654 |
| whole-route incidents | 70 / 74 / 73 | 63 / 65 / 65 |

Stalls inside the plaza window: base had plateaus at spans 226-229 and 243-246 (3 seeds), after has
none. The route total moves with seed chaos at spans 540-585 and 800-815, a pile-up site master
already has (route 529..936 events, base 192 / 501 / 149, after 70 / 179 / 584: 842 against 833
in sum). The corridor itself carries 13-17 events per seed (a 114 m corridor with a 25 m corner):
more than master's 1-5, but they were 245 events in the first cut and 0 stalls at the mouths now.

After merging master (integ-1015, group A's sliding fork windows) the plaza fork still builds:
`[REAL FORK] 1: plaza Azcuenaga F=210 len=116 R=327 lanes 2+2` between avenue forks 0 (46..209) and
2 (328..565), tightest corner 18.9 m, strays 4.2 m, strip check (types, lanes 2+2, continuity 0.00,
span 3.40-3.52 m), geometry-safety clean.

### What remains

* **Plaza Dardo Rocha** (route spans ~1068..1128): the far arc is 395 m against the route's 142 m,
  so a one-span-per-span corridor is 2.2x stretched. Needs a variable-length corridor (the jump
  table maps one main span to several corridor spans, `track_span_normalized` ring tables to give
  the driver the right corner radius) or a corridor-aware corner cap in the driver model.
* Left-hand corridors (a far arc on the engine-left) are unsupported: the walker's sub-lane
  bookkeeping is wrong there. Only plazas whose far arc is on the right are built.
* Squares bounded by streets (Plaza Moreno, ...) are not rings; they are not handled.
* The two mouths are still the spot where fast cars spin (13-17 corridor events per seed).
  Larger radii are the remedy; the driver's corner cap uses sqrt(R / 34000 units).

### Rebased on master 4e97638d (round 1015 A-D + F): check

Merged (not rebased) at `aadb5d13`; code merged without conflicts, group A's sliding windows kept.

* Synthetic gate on the merged build: MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`
  (master's new baseline), STRIP.DAT 144714 B, TEXTURES.DAT 1605328 B.
* La Plata slot 61 census, seed 11: `72 accepted (street 63 avenue 8 continuation 1), 24 street(s)
  start beyond an avenue, corridor 0`, identical to master. `[REAL FORK]`: 5 forks, 730 corridor
  spans = master's 4 forks / 614 spans (F=46, 328, 901, 1130) + the plaza fork F=210 R=327 (116
  spans), nothing dropped; the plaza fork sits end to end between avenue forks 0 (..209) and 2 (328..).
* One AI seed (22), same exe, `TD5RE_GEO_FORK_PLAZA=0` (master behaviour) vs default:

  | | plaza off | plaza on |
  |---|---|---|
  | plaza window (ring 202..329) events / incidents | 39 / 11 | 19 / 6 |
  | plaza corridor events | 2 | 10 |
  | whole route events / incidents | 323 / 70 | 217 / 70 |
  | stall plateaus | 15 (one in the plaza, 227-229) | 12 (none in the plaza) |
  | cars on the plaza corridor | n/a | 3 of 6 |

### Plan: a plaza whose far arc is much longer than the route (Dardo Rocha)

Refused today (`TD5RE_GEO_PLAZA_STRETCH_MAX` 1.6): arc 443..485 m over 51..64 route spans, 2.2x to
2.5x. What the engine allows, from the code:

* The jump table record `[branch_lo, branch_hi, main_target]` (td5_track.c
  `td5_track_branch_corridor_span`) is strictly 1:1: main span m maps to corridor span
  `branch_lo + (m - main_target)`, and the parallel main range is `[main_target, main_target +
  (branch_hi - branch_lo)]`. A corridor therefore has exactly as many spans as the main window it
  bypasses, and a longer arc can only make each span longer. No format change gives N corridor
  spans for M main spans.
* So the stretch can only be cut by making the route window longer, or by making the AI and the
  progress logic aware of it.

Tried first, cheapest: longer leads (`TD5RE_GEO_PLAZA_LEAD_IN/OUT` 40, GenOnly on the same route).
Result: no change. The F option that would give the longest window (F=1031, right after the
Avenida 60 fork) is refused with "the street's axis never meets the ring": the street bends before
the plaza, so there is no straight run to lengthen. The 1068 option stays at 2.4x.

Steps that would work, in order:

1. **Corridor-aware driver tables** (td5_ai_driver.c, deleted in round Z 2026-12-02): the corner cap and the lookahead read
   `track_span_normalized` as an index into a ring point table (`s_pt_count`, main ring only).
   Build entries for corridor spans from the strip rows, take the radius from the corridor's own
   rows, and scale the lookahead in spans by `1/stretch` (a corridor span is 7.8 m, so 8 spans
   look 62 m ahead instead of 28). Without this the cap is sqrt(R / R_ref) with R_ref = 34000 units and reads
   the main ring, so it drives the 14 m corridor corners at 145 km/h (the pile-ups measured at 2.2x).
2. **Progress**: a car on the stretched corridor advances one span per 7.8 m, so it gains span
   count 2.2x faster than on the main road: race position and rubber-banding see the long way as
   the short one. Weight the span count by the stretch, or leave it (taking the long way would
   then look like a shortcut to the position logic: checkpoints are by span index, so a car that
   takes the corridor is not penalised for the extra 300 m).
3. Lift `TD5RE_GEO_PLAZA_STRETCH_MAX` to 2.6 once 1 and 2 pass an AI batch with no more than the
   Azcuenaga window's event rate (17 / 18 / 12 events on seeds 11 / 22 / 33).
4. Verify with `verify/geo_r1015e_run.ps1` + `geo_realfork_report.py --windows`, on seeds 11 / 22 /
   33; the pile-up signature of the stretched build was seed 22: 2150 events, 8191 contact-ticks.

## Round 1016 K: corridor-aware AI, variable-length corridors, Plaza Dardo Rocha

Brief (orchestrator): make forks and lanes much more permissive WITHOUT AI pile-ups. Diagnosis in the
brief: "the AI reads the MAIN road's corner cap and lookahead even while on a corridor". Steps 1 and 2 of 3
here; step 3 (relaxing the bend / lane-change / left-corridor vetoes) is NOT in this round.

Harness: `verify/geo_r1016k_batch.ps1` runs N AI races of La Plata (`la_plata_partido`, slot 61) in
parallel, one directory each (`_r1016k_run1..6` next to the worktree: a copy of `re/assets`, `horns`,
`inputscripts`, `verify/*.ps1`), ~100 s for six seeds (`geo_realfork_run.ps1 -IdleStop 40` ends a run once
the trace has been silent 40 s). Judges: `geo_r1016k_report.py` (one run), `geo_r1016k_cmp.py` (table over
seeds), `geo_r1016k_inc.py` / `_stallmap.py` (where), `_corr.py` / `_geom.py` / `_aim.py` (one car through
a corridor, the strip's bends, where the AI aims), `_progress.py` (race progress on a variable corridor).
**Trap**: an AutoRace session starts a SECOND race when the first ends and `sim_tick` restarts; every judge
reads the first race only (the round-1015 reports mixed the two for the seeds that finish early).

### What was actually wrong (measured on the 1015 master, 3 seeds, 18 cars)

1. **The branch-road ADAPT block undid every brake on a corridor.** `td5_ai_smart_speed` forces any
   coasting/braking car on a span past the ring back to throttle 0xA0 with the brake OFF. The corner cap, the
   wall ray and any governor that ran before it were therefore dead on every corridor.
2. **The SMART corner cap is not a governor.** It scales the THROTTLE COMMAND by 0.45..1 and brakes only below
   0.55; at 700..850 units/tick (190..230 km/h, what a 3.5 m-span avenue gives) that is no brake at all. Every
   car reached Plaza Azcuenaga's corridor at 700..850 and met a 24 m bend 25 spans in: steering at the +-1.0
   lock, rear slip 35000..50000, full lock + throttle against the wall for 100..250 ticks (no recovery on a
   branch: `smart_on_branch` cancels scripts). 0 of 11 plaza passes were clean.
3. **The corner/ray/heading look-ahead walked `span_raw + d`**: off a corridor's last span it runs into an
   UNRELATED corridor, and from the main road it never followed the fork the car had committed to take.
4. **Adjacent forks** (Diagonal 73's corridor ends at R=209, the plaza fork's F is 210): `td5_ai_smart_branch`
   treated the REJOIN span (type 11) as a fork, rolled for it (burning an RNG step) and never saw the real fork
   in time, so the car aimed at main span 213 while the walker put it on the corridor.
5. **Heading rows**: the route-table heading was read at the PARALLEL MAIN span; a corridor that turns away
   from the road (a plaza's far arc) fed `fwd_comp` a heading up to 90 degrees off.
6. Every plaza pass arrived with the velocity 10..20 degrees off the corridor: the two median openings (6.8
   degrees each, pinned at the mouths) make a 13.7 degree kink where one corridor ends and the next begins.
   Geometry, not AI; an AI that brakes for it passes (see "What step 3 should relax first").

### Step 1: the AI follows its PATH (all behind knobs, generated tracks only)

`TD5RE_AI_CORRIDOR=0` restores everything in this list; shipped tracks are untouched by construction
(`s_corr_on` needs a generated slot; 3 shipped tracks traced: driver/motion/track CSVs bit-identical to master).

| piece | change |
|---|---|
| `ai_path_next` / `smart_build_path` | span+1, except a committed fork (type 8, `link_next`) and a corridor end (type 10, `link_next`); circuits wrap at the ring |
| corner eval, ray sensors, heading look-ahead | read the spans the car WILL drive (they used `span_raw + d`) |
| branch scan | walks the path, scans from d = 0 (the pull stays on the fork span), skips the merge span of the travel direction |
| aim point | 6000 units down the path, in METRES not spans (a free corridor's spans can be 2.5x longer), crossing into the corridor with the car |
| lane brain | on a corridor: the road frame, lane count and the geo wall margin of the CORRIDOR span (the margin was skipped on every branch) |
| route heading | the corridor's own table row (`tg_emit_routes` already writes one per corridor span) |
| traffic | its corner eval no longer runs into the next corridor |
| **speed governor** (`TD5RE_AI_CORR_GOV=0` off) | along the path: bend radius over every 2-span window from the span headings, `v_corner = sqrt(a_lat * R)` floored at a yaw-authority minimum, allowed speed now = min over 36 spans of `sqrt(v_corner^2 + 2 a_brake d)`; coast over it, brake 8% over; runs LAST (after the ADAPT block) |

Governor parameters, swept over 6 seeds each (`TD5RE_AI_GOV_LAT` 14 m/s^2, `_BRAKE` 9.8, `_LOOK` 36 spans,
`_FLOOR` 340 units/tick, `TD5RE_AI_CORR_GOV_SCOPE` 1 = the whole route). Measured grip on this route: ~1.9 g in a
26 m bend, braking ~1.2 g (110 tick finish stop). **The floor is the key parameter**: below ~200 units/tick the
car has no yaw authority and stops against the corner's wall (the 90 degree street corners at 680..686 stalled
52 times at floor 220); floor 230 -> 38 stalls, 260 -> 21, 300 -> 8, 340 -> 7, 400 -> 9. A governor limited to
paths that touch a corridor (`SCOPE=0`) leaves the same stall sites on the ring (568..583, 800..815, 1084..1090)
that master already had; the whole-route one removes them.

#### Results (La Plata, all-AI field, 6 cars, damage off, Traffic 0; judge = `geo_r1016k_report.py`)

12 seeds (11 22 33 44 55 66 | 77 88 99 111 122 133, the second six were not used to tune):

| | master cdce612c | this branch |
|---|---|---|
| stall plateaus (>= 90 ticks within 2 spans) / ticks | 126 / 19670 | 10 / 1662 |
| contact events / incidents (merged) | 2907 / 653 | 1180 / 482 |
| corridor passes / clean (no contact event, no stall) | 154 / 25 | 202 / 127 |
| spins (a pass that hit a wall and lost the speed, or reversed) | 19 | 4 |
| mean tick to span 600 / 1100 | 2005 / 3588 | 2164 / 3776 (+8% / +5%) |

The parent's 3 seeds (11 22 33): stalls 32 / 4924 ticks -> 1 / 100, events 697 -> 209, incidents 169 -> 122,
clean 8 of 45 -> 28 of 47, spins 6 -> 0. Per fork on those seeds (passes / clean; master has no Dardo Rocha fork,
its fork 4 is Avenida 7):

| fork | master | this branch |
|---|---|---|
| 0 Diagonal 73 (F=46) | 11 / 4 | 11 / 5 |
| 1 Plaza Azcuenaga (210) | 11 / 0, 3 stalled, 213 events | 6 / 0, 0 stalled, 20 events |
| 2 Diagonal 73 (328) | 11 / 4 | 7 / 7 |
| 3 Avenida 60 (901) | 5 / 0 | 10 / 8 |
| 4 Plaza Dardo Rocha (1031) | (refused) | 6 / 1, 0 stalled, 7 events |
| 5 Avenida 7 (1130) | 7 / 0 (4 spins) | 7 / 7 |

Other tracks: the synthetic auto track (seed 99991, 3 seeds): stalls 89 -> 65, incidents 223 -> 180, clean 9/55
-> 32/56, spins 15 -> 0; shipped tracks Moscow / Edinburgh / Newcastle: AI traces identical. With Traffic 6 (3
seeds): stalls 42 -> 36, incidents 157 -> 133, clean 6/43 -> 26/52. Full selftest 64/0/0 (some runs show a WARN on
a peak-jump threshold in a chaos/cop step with either exe; it is frame-timing noise).

Not forks, now gone with the governor: the stall sites at 568..583, 800..815 and 1084..1090 (bends the cars
crawled through on master). The plaza mouths still scrape (edge contacts, no stalls).

### Step 2: variable-length corridors

A corridor may have N spans beside M main spans. Used by the plaza (free) corridor only: its classic rows
(entry 0..k1, exit) stay one per main node, its free rows are one per `TD5_TG_SPAN_LENGTH` of the arc.

* **Plan** (`td5_tg_plazafork.c`): `nfree2 = round(chain length / 1500)` (12 .. 4x the main nodes), the chain is
  validated again at that row count; `clen = k1 + nfree2 + kx`. `TG_Fork.clen` (== `len` for every other fork).
  `TD5RE_GEO_PLAZA_STRETCH_MAX` now caps the arc / route ratio (default 3.0; Azcuenaga 0.98, Dardo Rocha
  2.21); `TD5RE_GEO_PLAZA_VARLEN=0` + `STRETCH_MAX=1.6` give master's bytes back (hashes checked: STRIP 135144 B
  EBE847F2, MODELS 15700624 B 2D3607EB, TEXTURES 1605328 B 5B4E005A, identical to master's exe).
* **Two views** of a free corridor: `rview[F+1+k]` is corridor ROW k (strip rows, road mesh, routes, preview,
  network paint) and `view[F+1+j]` the corridor beside MAIN node j (throat / wedge / reach / clash code), so the
  1015 code that pairs a main span with the corridor next to it is unchanged. `tg_fork_row_node(fi, k)` = the
  main node a row stands beside (identity for every other fork).
* **Strip**: the corridor spans are appended as before (`cbase .. cbase + clen - 1`), the jump record covers
  all of them, and a TRAILER after the vertex table carries the map: `u32 'CMRP', u32 n, per fork {u32 lo, n, m,
  base, u16 off[n+1]}`, `off[k]` = main offset corridor span k stands beside (`off[n] = m`). Only forks with
  N != M write one, so every other strip is byte-identical (synthetic gate: MODELS 12772392 B E2F1F33C, STRIP
  144714 B, TEXTURES 1605328 B, identical to master's exe).
* **Engine** (`td5_track.c`): `corr_map_*`. `td5_track_branch_to_main_span` (the normalised span), `main_to_branch_span`,
  `count/branch_corridor_span`, `corridor_info` (main range = base .. base + m - 1), `branch_to_junction`,
  `route_junction_path2a_match`, `apply_target_span_remap`, `resolve_actor_segment_boundary` read it.
* **Progress** (decision): the accumulator `span_accum` and the high water the race order sorts by are in
  MAIN-ROAD spans. After every chassis walker step the accumulator is restored to
  `accum + (mainIndex(new) - mainIndex(old))` where `mainIndex(corridor span) = base + off[k]` and a main span is
  itself; the walker's own +-1 is right everywhere else. So lap, finish, checkpoints, race position, the AI's
  rubber band and the minimap read main spans on the corridor (verified: `|span_accum - span_norm| <= 2` on every
  tick of 12 AI races; the 2 is the tick a car is between two spans). A car on the long way is not ahead of the
  car on the short way; it gains main spans as it covers them.
* **Recovery**: `td5_track_get_recovery_pose` stepped back with `from_span % ring`, which on a corridor span is an
  unrelated main span (the breakdown path steps back 30); it now steps back ALONG the corridor and past its start
  onto the main road it left.
* Traffic spawns by main span -> corridor span through the same API (checked: Traffic 6 races spawn on
  the 172-span corridor with `norm`/`acc` right).

Plaza Dardo Rocha is built: F=1031 R=1129, 97 main spans, 172 corridor spans (32 classic rows in, 3 out, free chain
478 m over 137 rows, span pitch 1.00x), tightest corner 26 m; Avenida 60's fork became F=901..1030 (it ended at
1075 before). Azcuenaga was rebuilt through the same path (114 spans beside 116). Frames at spans 1040 / 1060 /
1095 / 1125 checked by eye (entry from Avenida 60, the arc with its kerb and lawn, the merge into Avenida 7 with its rail).

### Per-fork harness verdicts (`verify/geo_fork_validate.ps1`, 3 seeds 11/22/33, 6 AI cars, forks on vs the same seed forks off)

Master (cdce612c) against this branch (aim-continuity fix included). Forks are forced so each has cars on both arms.

| fork | master | this branch | what changed |
|---|---|---|---|
| F=46 Diagonal 73 | WARN (crashes 3 vs 0) | WARN (stalls 2 vs 1, hits 7/1) | one pack, see below |
| F=210 Plaza Azcuenaga | WARN (1 jam, spins 17 vs 12) | PASS (0 stalls, 0 jams, 0 spins) | governor |
| F=328 Diagonal 73 | **FAIL** (hard hits 9 vs 0) | PASS (3 hits, 0 crashes) | governor + aim continuity |
| F=901 Avenida 60 | PASS | PASS | |
| F=1031 Plaza Dardo Rocha | **FAIL** when forced (needs variable length) | PASS (6 hits, 1 crash, 1 stall) | step 2 |
| F=1130 Avenida 7 | WARN (hits 4 vs 0) | PASS (0 hits) | aim continuity |

**Aim continuity** (`ai_corr_aim_rb`): the aim target a few spans ahead can be the 4-lane rejoin span (type 11) or
the fork span (type 8) while the car is still on a 2-lane main half. The route byte is a fraction of the CURRENT
span's width, so the aim jumped sideways by the width difference and the car drifted into the wall at the last main
spans before the plaza rejoin (F=328 raw 325, F=1130 raw 1127: every hard hit was there). The byte is now rescaled
to keep the aim's lateral position when the target span has a different lane count and shares an edge with the
current one. F=328 and F=1130 went WARN/FAIL -> PASS with this alone.

**F=46 stays WARN, not a geometry or aim fault.** Seed 33, corridor 0 k=47..70 (raw 1358..1381): the road is dead
straight, 2 lanes, 3.49 m half-width. Slot 0 runs at 506 units/tick, a lane correction of -0.13 lock starts rear
slip (rear_slip 818 -> 54790), the car slides, drops to ~80 units/tick and blocks the other lane; slot 4 arrives
at 486 and stops behind it (233 ticks), slot 2 joins. Same instability as any 500 units/tick car with a steering
input; the forks-off baseline has the same kind of incident on this stretch (6 hits, 1 stall, 2 spins).
`TD5RE_AI_GOV_VMAX=<units/tick>` (default off) caps the speed on a corridor route: 440 and 480 both turn F=46 PASS but
cost F=328 (window speed 64-70% of the forks-off window) and, at 440, F=210. Not shipped on by default. The
fix belongs to the lane-correction gain at high speed (a speed-scaled steer limit on generated tracks), a
dynamics change that deserves its own round.

### Knobs added

`TD5RE_AI_CORRIDOR=0` (all path-following), `TD5RE_AI_CORR_GOV=0`, `TD5RE_AI_CORR_GOV_SCOPE=0|1`,
`TD5RE_AI_GOV_LAT` (tenths of m/s^2, 140), `_BRAKE` (98), `_LOOK` (36), `_FLOOR` (340 units/tick),
`TD5RE_AI_GOV_VMAX` (units/tick straight-line ceiling on a corridor route, default 0 = off),
`TD5RE_AI_GOV_DIAG=<slot>` (dev: one log line a tick), `TD5RE_GEO_PLAZA_VARLEN=0`.

### What step 3 should relax first (measured, in order of value per risk)

1. **Adjacent forks (R+1 == F)**: Diagonal 73 -> plaza -> Diagonal 73 is three forks back to back and each pins its
   median to 0 at the shared span, so the corridor weaves in and out by 3.7 m with a 6.8 degree kink at each
   throat (13.7 degrees where two meet). With the governor it passes (plaza mouths: edge scrapes, no stalls) but a
   merged corridor with no pin at the shared junction would remove the last mouth incidents (fork 1: 20 events on 6
   passes).
2. **Constant lane count in the window** (Avenida 60 893..950, 893..1030 refused: "the route's own lane count
   changes inside the window"): an AI-side non-issue now (the corridor reads its own lanes); the generator's
   one-number lane arithmetic is the only reason.
3. **Bend cap 0.044 rad/span**: Diagonal 73 209..236 and 315..327, Avenida 13 678..708 are rejected for 0.18..0.35
   rad/span bends. The governor reads the bend of the path now, so the cap can follow geometry (does the shifted
   carriageway fold? an offset of half a lane-pair from a 10 m radius bend is the limit), not a fixed number.
4. **Left corridors**: still parked (walker sub-lane bookkeeping); needs engine work, not AI work. Last.

### How step 4 (perpendicular block loops) and N-way / nested / overlapping corridors plug into this design

Orchestrator constraints, answered against what exists after step 2. Nothing below is built; it says what the
representation already carries and what each wish still needs.

**Representation.** A corridor is a jump-table record `[lo, hi, base]` plus, when N != M, a `CorrMap`
(`off[k]`, `first_k[j]`) read by `corr_map_*`; its geometry is a list of free rows (`rview`); AI, traffic,
minimap and progress reach it only through `td5_track_branch_to_main_span`, `main_to_branch_span`,
`count/branch_corridor_span`, `corridor_info`, `corr_progress_delta` and `ai_path_next`. None of that assumes
one corridor per main span or non-overlapping windows: `count_branch_corridors` already enumerates every record
that covers a main span (the original TD5 tracks use two). No rewrite is needed at this layer.

| wish | what already works | what it still needs (cost) |
|---|---|---|
| (a) mouth at the SIDE of the road, 90 degrees | the free chain is arbitrary geometry; the AI aims 6000 units along the corridor's own rows and the governor reads the corridor's own bends (it already takes the route's 90 degree street corners at the 340 units/tick floor); N may be 3-6x M (the plan caps `nfree2` at 4x the main nodes: raise it; the map arrays hold 4000 spans per corridor) | the planner demands `k1 >= TG_PF_K1MIN` classic rows beside the road before the chain (`k1 = 0` + a chain pinned perpendicular to the road edge is a planner change, ~150 lines); the strip's type-8 span carries the lane the car must be in to take the branch (`sub_lane >= lanes(F+1)`), so the mouth lane has to be part of F's cross-section (a stub lane on the side), not a gap |
| (d) the mouth as a GAP in the main road's wall/kerb | nothing | **engine work, the one hard blocker**: collision walls are the strip rows' own rail vertices, there is no per-span "open edge". A real gap needs a span flag (or a type) that drops one rail's wall in `wall_contact` plus a geometric (not sub-lane) branch decision in the walker. Without it the corridor must start from a widened F row (above) |
| (b) sharp corners in a corridor | governor from the corridor's own heading steps; metre-based aim | a floor below 340 for 90 degree corners at low speed (the street corners already in the route stall below ~220: a floor under 260 is a regression) |
| (c) 3-6x length | `N != M` map, progress in main spans, accumulator compensation | `TD5_TG_MAX_SPANS` 3000 (La Plata uses 2171 with both plazas), 12 forks (`TD5_TG_BRANCH_MAX`), the jump-record block (32 records) |
| N-way (several corridors off one main span) | several records may cover a main span; per-record `CorrMap`; minimap and traffic spawner enumerate all of them | the walker: a type-8 span has ONE `link_next` and decides by `sub_lane >= lanes(F+1)`; a third way needs a second link (a trailer table keyed by span) and a lane BAND per destination (`resolve_neighbor` case 8, ~60 lines); the AI commit is one bit per slot (`g_smart_branch_commit_take`, `td5_ai_smart_branch` pull +-1): make it a way index and the anchor a lane-band centre; traffic's fork choice is a bit too; cross-section lanes(A)+lanes(B)+lanes(C) <= 8 (the rail range) |
| (b) overlapping windows | the engine does not care | the generator: `tg_fork_of_main(si)` returns ONE fork, the main half's shift/width scale (`tg_fork_main_shift`) is one number per span, and `rf_select` forbids overlap. Needs a list of carriageways per node, i.e. the strip's lane arithmetic generalised from 2 parts to k. The biggest generator change |
| nesting / corridor-to-corridor rejoin | `ai_path_next` follows any `link_next`; progress deltas use `corr_progress_index` | `corr_progress_index` returns the span itself for an UNMAPPED corridor (1:1): give every jump record a map entry (or a linear fallback) so a step between two corridors has a main-index on both ends; `corr_progress_delta` only fires when one end is mapped; `branch_to_main_span` maps to the PARENT's main index (a nested corridor's `base` = the parent's index at its mouth) |

Limits to design around, with their cost: the AI branch decision is a per-slot boolean rolled once per fork when
it comes into range (one RNG step, replicated seed): an index costs nothing, a lane-band anchor needs the lane
brain to know the corridor's lane count at the mouth. Race progress is correct for any corridor that maps to main
spans, so a nested or overlapping design only has to say which main span each corridor stands beside. The minimap
draws a corridor per MAIN span (one point per main span, so a 6x corridor is subsampled 6:1: iterate the
corridor's own spans instead, ~30 lines in `td5_hud.c`). Replay and netplay carry spans only (no new state).
Verdict: no rewrite before step 4; the three items that cannot be avoided are the walker's wall-gap/multi-way
junction (engine), the generator's k-carriageway cross-section (for overlap) and the planner's `k1 = 0` entry.

## Round 1017 R: step 3, the vetoes relaxed (each behind a knob, each fork judged by the harness)

Base 91ecc831. La Plata Partido, level091, 6 seeds (11 22 33 44 55 66, 36 car-passes per fork),
`verify/geo_fork_validate.ps1`, baseline = the same seeds forks off. Master config = the four knobs below set to 0.

| step | commit | knob that restores the old rule | what it changed on La Plata |
|---|---|---|---|
| 2 lane-count changes inside a window | dfdd1303 | `TD5RE_GEO_FORK_LANEVAR=0` | nothing in the final set (LANEVAR=0 builds the same 3 forks). The Avenida 60 893..1075 window it was written for is now inside the merged 901..1174 fork |
| 3 bend rule follows the geometry | 8971757e | `TD5RE_GEO_FORK_BEND=0` (+ `_END_SLIDE=0`, `_BEND_MARGIN`, `_BEND_ABS`, `_MOUTH_BEND`) | Avenida 13 707..790 (new, 82 spans, 2+3 lanes) and the merged Dardo Rocha 901..1174 (needs the relaxed mouths). BEND=0 loses both (4 forks, 786 spans) |
| 1 adjacent forks merged | aebe01a9 | `TD5RE_GEO_FORK_MERGE_ADJ=0` | Diagonal 73 + Plaza Azcuenaga + Diagonal 73 (46..209, 210..327, 328..565) becomes ONE fork 46..565, Avenida 60 + Plaza Dardo Rocha + Avenida 7 (901..1030, 1031..1129, 1130..1174) becomes ONE fork 901..1174. No median pin and no weave at the throats |
| verdict table | 945eefc4 | `TD5RE_GEO_FORK_VERDICTS=0`, `TD5RE_GEO_FORK_UNVERIFIED=0` | below |

La Plata Partido: master 6 forks / 782 corridor spans, now 3 forks / 872 corridor spans (merged 46..565 = 518, 707..790 = 82, merged 901..1174 = 272).

### Per-fork harness table, before and after (6 seeds, forks forced so every fork has cars on both arms)

Hit/crash = wall incidents that cost >= 40 % / left <= 15 % of the entry speed. Enter c/m = corridor / main road. Spin counts include pile-up cars.

| fork | config | enter c/m | hit/crash | stall | spin | speed fork / forks-off | BASE hit/crash/stall/spin | verdict |
|---|---|---|---|---|---|---|---|---|
| Diagonal 73 46..209 | master | 18/18 | 15/1 | 2 | 1 | 483 / 494 | 12/0/2/4 | PASS |
| Plaza Azcuenaga 210..327 | master | 18/18 | 10/0 | 1 | 2 | 371 / 369 | 54/14/16/24 | PASS |
| Diagonal 73 328..565 | master | 19/17 | 5/1 | 0 | 0 | 573 / 651 | 0/0/0/0 | PASS |
| **46..565 merged** | now | 18/18 | 16/2 | 3 | 3 | 515 / 512 | 66/14/18/28 | **PASS** |
| Avenida 13 707..790 | now (new) | 18/18 | 8/0 | 0 | 1 | 446 / 543 | 0/0/0/0 | PASS (WARN, 1 stall, in the pieces config: below) |
| Avenida 60 901..1030 | master | 18/18 | 11/1 | 0 | 1 | 491 / 491 | 14/0/0/24 | PASS |
| Plaza Dardo Rocha 1031..1129 | master | 19/17 | 14/2 | 3 | 2 | 400 / 385 | 34/10/12/12 | PASS |
| Avenida 7 1130..1174 | master | 18/13 | 4/0 | 0 | 0 | 440 / 466 | 0/0/0/0 | PASS |
| **901..1174 merged** | now | 18/18 | 12/4 | 5 | 12 | 458 / 447 | 48/10/12/36 | **WARN** (1 jam, seed 22) |
| 901..1174 merged, `-Only 901` | now | 18/18 | 8/0 | 0 | 0 | 486 / 447 | 48/10/12/36 | PASS |

Run sets (gitignored, `verify/out/`): `master6` (master config), `full6` (default build), `pieces6` (`MERGE_ADJ=0`), `m901_6` (`-Only 901`).

The two WARN forks are kept on purpose (`verify/geo_fork_keep.json` holds the full reasons):

* **901..1174 merged**: one jam in 36 passes, seed 22 only, and only in the full set. Two cars spin at the MAIN road's entry
  corner of the plaza (spans 1064..1081, 620-780 u/t) and a third piles into them. The forks-off window has 36 spins / 12
  stalls / 10 crashes there; with the fork it has 12 hits / 4 crashes. Alone, the same fork is clean over the same 6 seeds.
  The corner is the route's own (a 90 degree turn onto the plaza ring), not the corridor's.
* **707..790 Avenida 13**: PASS in the default build, WARN (one stall plus a spin) when the plaza forks are not merged.
  The stall is the F=46 signature: a car at ~590 u/t on a straight 3-lane corridor saturates the steering on a lane
  correction (steer -6700 .. -98304, rear_slip 14000 .. 55000, ticks 2273-2318, seed 55), the other car at the same speed
  survives. It is the lane-correction rear-slip that round 1017 S fixes in `td5_ai*.c`. The fork's own geometry is clean (0 jams, 0 crashes beyond baseline).

### The verdict table (`td5_geo_fork_verdicts.h`, `verify/geo_fork_verdicts_gen.py`)

A committed, generated table of measured verdicts keyed by (place slug, route fingerprint, F, R). The fingerprint is an
FNV-1a over the conditioned route's node x, z and lane count, logged as `[REAL FORK] route fingerprint XXXXXXXX`, so a
record applies only to the exact route it was measured on (a different route finds no record). `tg_realfork_build`
consults it right after `rf_select`:

* a fork listed FAIL / UNTESTED / WARN (not kept) is refused and the selection runs again without it, so a merged fork that
  fails falls back to the pieces it was made of (tested: marking 901..1174 FAIL builds 901..1030, 1031..1129, 1130..1174);
* on a route WITH a record, a relaxed or merged fork the record does not list is refused too; a fork built by the
  round-1016 rules and not listed is kept;
* on a route with NO record nothing is refused unless `TD5RE_GEO_FORK_UNVERIFIED=0` (then no relaxed or merged fork is built);
* `TD5RE_GEO_FORK_VERDICTS=0` ignores the table. The harness sets it to 0 for its fork arm: it MEASURES forks, the table must not hide them.

Refresh: run `pwsh verify/geo_fork_validate.ps1 -Seeds "11,22,33,44,55,66" -Tag t -Verdicts verify/out/t.json` for each configuration, then
`python verify/geo_fork_verdicts_gen.py verify/out/a.json verify/out/b.json ...` (the worst verdict per fork wins; `geo_fork_keep.json` promotes
named WARN forks). La Plata Partido holds 9 records (route 4B56DECB): the six round-1016 pieces PASS, merged 46..565 PASS, 707..790 and 901..1174 WARN kept.

### Coverage (La Plata Partido, ROUTE.JSON finish_span 1206, 104 spans of run-off after it)

| | master | now |
|---|---|---|
| divided-avenue spans (AVENUES.JSON, 805) drivable on both carriageways | 673 = 83.6 % | 673 = 83.6 % |
| ... of the 705 racing ones (before the finish) | 95.5 % | 95.5 % |
| route spans 0..1206 inside a fork window | 794 = 65.8 % | 878 = 72.8 % (+ Avenida 13) |
| forks / corridor spans | 6 / 782 | 3 / 872 |

Avenue coverage did not move because round 1016 already reached every avenue span a gate pair can. The gain is the
Avenida 13 corridor (+84 spans of a road that is not in AVENUES.JSON), two fewer mouths per plaza, and no median pin at the throats.
What stays scenery-only, and why:

* Avenida 7 1175..1206 (32 racing spans) and 1207..1306 (run-off): the avenue's next gates are 1211 and beyond, past the finish
  (`REJECT ... past the finish line`); the slid candidate 1132..~1203 overlaps the merged 901..1174 fork and loses the selection.
  Reaching it needs the merge to take the slid exit fork, or a finish gate at the last allowed R. Not built.
* Avenida 13 807..859 (53 spans): its opposite carriageway is on the +t (LEFT) side. Left corridors, below.
* Diagonal 73 40..46: the avenue's own start (the road is still turning onto it; 47 is the first avenue span).

### Street census (race.log `[NET/GEO] real street census`)

| | arms accepted | start beyond an avenue | dropped "corridor" |
|---|---|---|---|
| master | 71 (street 62) | 22 | 0 |
| now | 73 (street 64) | 26 | 1 |

More streets, not fewer: Avenida 13's corridor brings two far-side streets (739 and 769, left) and the merged forks keep every
far-side street the 1014 fixes recovered. One arm (span 1132, right side) is refused as `corridor`: it sits in the exit WEDGE of the
merged Dardo Rocha fork (the corridor merges back into the road there and `tg_pf_reach` answers 0 over wedge spans on purpose), where the
old Avenida 7 fork starting at 1130 had a normal window. One master street (860, right) was not re-picked: the network's per-span walk shifts
when streets appear at 739/769; no fork drops it (no DROP line).

### Left corridors (step 4): not built, design and the exact change list

Only one place on this route needs them (Avenida 13 807..859, 53 spans of the same avenue). The generator carries `TG_Fork.side` through
every emitter (`tg_fork_main_shift`, `tg_fork_br_shift`, `tg_carriageway_reach`, `tg_side_*`, the corridor sidewalk / verge / flora / gore
emitters with `tg_quads_mirror`, NETWORK.JSON), and the engine mirrors the type-8/11 decision (`fork_left_compute`, `resolve_neighbor`,
`laneassist_step_forward`, `td5_track_laneassist_target`). What is NOT there, and why it stays parked
(`docs/plans/AUTOTRACK_BRANCH_REWORK.md`, open since 2026-09-08): a lane-assisted drive through a LEFT fork ends with the car centred in a MAIN
lane by the walker while it is physically in the gore (the walker's sub-lane bookkeeping for a low-lanes branch). That is an
engine fault nobody has traced yet; it needs the instrumented drive below, reading code does not settle it. Order of work:

1. **Engine (the blocker).** Instrument the walker at a left fork (player span, sub_lane, `li/ri` vertex indices, `td5_track_get_span_lane_world` per tick) on
   a generated track with a left fork, then fix `resolve_neighbor` case 8/11 for `fork_is_left` (suspects: `k_quad_vertex_offsets[8]` and
   `s_edge_mask_first[8]` assume the branch on the high-index side; the post-step `sub_lane -= br_lanes`). Proof = the same drive centred on the corridor lanes.
2. **AI.** `td5_ai*.c` has no left-corridor awareness (`fork_is_left` exists only in `td5_track.c`): the branch commit is one bit per slot and the lane
   anchor is the HIGH band (`sub_lane >= next_lanes`); the lane brain, `ai_corr_aim_rb` and the corridor governor need the LOW band for a left fork.
   Round 1017 S owns `td5_ai*.c` today: do this after it merges.
3. **Real-fork generator** (`td5_tg_realfork.c`): lift the two vetoes (`rf_avenue_try` `off > 0.0`, the parallel scan `s_plat[k] > 0.0`) behind a
   `TD5RE_GEO_FORK_LEFT` knob; one sign per candidate (a window with mixed signs is refused); `RfCand.side`; `tg_realfork_node_adjust` moves the node
   toward +t when left (`s_node_dt` positive); `rf_bend_check` swaps `e_neg`/`e_pos` (the footprint is on the +t side); set `s_forks[].side = +1`
   where the fork is created; the sidecar offset sign already feeds `tg_fork_br_shift`.
4. **Harness.** `geo_fork_validate.py` needs no change (F, R and the verdict are side-blind), but a human drive (lane assist off) must pass first:
   the harness is AI-only and would not see the walker fault.

## Round 1017 S: AI steering stability at speed (F=46 Diagonal 73)

Root cause (traced with `TD5RE_AI_LANE_DIAG` / `TD5RE_PHYS_DIAG`, seed 33, raw span 1352, 506 u/t): inside a fork
corridor the lane brain moves its target by up to 0.12 of the road width per tick. The aim point is a fixed
~5900 units ahead, so that is a heading error of ~3.4 degrees PER TICK whatever the speed. The faithful steering
cascade integrates it with no speed term: -7616 then -15424 cmd in 2 ticks, front demand 3232 against a grip limit
of 1535 (front slip 1697 -> 5861), 17 ticks of saturated understeer, then the rear axle lets go (rear slip 18 ->
54790), yaw 70 degrees off the velocity, speed 506 -> 80, lane blocked. Same mechanism on the forks-off baseline.

Fix (generated tracks only, `s_ylim_on_any`): past `TD5RE_AI_LANE_V0` (default 400) units/tick the corridor lane
rate falls as V0/v, never below the main-road rate. `TD5RE_AI_LANE_V0=0` restores the old behaviour. Shipped
tracks are untouched. Other candidates measured and left OFF by default (knobs kept): absolute steer cap by
K/v^2, yaw-rate limiter `TD5RE_AI_STEER_YAWLIM`, avoidance release `TD5RE_AI_AVOID_RELEASE`, gain schedule
`TD5RE_AI_GAIN_V0`, global speed cap `TD5RE_AI_GOV_VMAX` (rejected in 1016 K). Yaw limiter, avoid release and gain
schedule all raised spins/stalls on 12 seeds.

La Plata partido, forks on, no traffic, `verify/geo_r1017s_eval.py` totals (master -> V0=400):

| seeds | stalls | stall ticks | events | incidents | spins | passes |
|---|---|---|---|---|---|---|
| 12 (11..133) | 33 -> 20 | 6267 -> 3877 | 1916 -> 1508 | 492 -> 489 | 2 -> 4 | 220 -> 226 |
| 24 (101..124) | 76 -> 54 | 14574 -> 9408 | 3579 -> 2725 | 964 -> 931 | 10 -> 13 | 439 -> 436 |

F=46 over the 24 seeds: stalls 6 -> 0, events 171 -> 24 (spins 0 -> 3). Spins are +3 over 24 seeds (Poisson noise at
these counts is about +-3); the big rear-slide census (`verify/geo_r1017s_slides.py`) is unchanged at 88 -> 85, i.e.
the fix is specific to the corridor aim step, not a general cure for high-speed rear slides. V0=150 was worse
(stalls 76 -> 81) and V0=300 was worse than 400 on 12 seeds: the response is not monotonic, so 400 is picked on the
24-seed totals.

Gates: `geo_fork_validate.ps1` 3 seeds 6/6 PASS, 6 seeds 6/6 PASS (master also 6/6 on those seeds, F=46 stalls 2 -> 0,
window speeds within 1%); synthetic auto-track AI race (3 seeds, SELECTED.TXT aside): stalls 6/7/35 -> 0/0/4, events
229/203/10654 -> 58/71/160; synthetic MODELS.DAT 12772392 B E2F1F33C221D61CAB0EFF701484011F0; full selftest 64/0/0
(idle machine); build_all OK, structure lint OK.

### Round 1017 R, re-measured on master 24b01f00 (S's lane-change rate fix merged in)

Same 6 seeds, run sets `masterB` (old rules), `piecesB` (`MERGE_ADJ=0`), `fullB` (default build), `o901B` / `o707B` (`-Only`), `finalB` (`-Only 46,901` = what the table builds).

* Old rules, 6 forks: all PASS (F=46 now PASS, as S reported).
* 46..565 merged: PASS. 901..1174 merged: PASS alone, WARN in the full set (1 jam in 36 passes). The jam moved: it is no longer the
  plaza entry corner but two cars side by side on the corridor at span 1974 (470 u/t, dead straight 2-lane road) that both steer about -9000
  and one saturates (steer -98304, rear_slip 40000). An AI steering transient at speed, not geometry; kept with that reason.
* **707..790 Avenida 13: now DROPPED by default.** The rear-slip fix did not clear it: alone it is WARN with 3 stalls and 3 crashes in 36 passes
  (speed 78 % of forks-off), and WARN in the pieces config; PASS only in the full set. The stalls are cars at ~550 u/t on the straight main half
  (spans 742..762) whose steering runs away after a lane choice at the mouth, so the residual instability at >500 u/t is still in the AI
  (a fix would extend S's `400/v` scaling beyond the lane-change rate to the lane-keeping / avoidance steer). With no clear reason to keep it the table
  refuses it. `TD5RE_GEO_FORK_VERDICTS=0` builds it; re-measure it after the next AI change.
* Default build now: 2 forks, 790 corridor spans (46..565 = 518, 901..1174 = 272). Harness on exactly that set (`finalB`): 46..565 PASS
  (15 hits / 1 crash, 1 stall), 901..1174 PASS (13/0, 5 stalls, 0 jams). Census 72 arms accepted, 23 beyond an avenue, 1 dropped "corridor" (master 71 / 22 / 0).
* Coverage: avenue spans unchanged (673 of 805, 95.5 % of the racing ones); route spans in a window 794 -> 794 (Avenida 13 no longer counted).

### Round 1017 R, visual check of the merged forks (grey corridor, slab on the road, seam)

Chase frames (`verify/geo_r1014b_frames.ps1 -Env "TD5RE_AI_BRANCH_FORCE_MODE=2;TD5RE_TG_DOUBLE_BUILD=0"`) at spans 205-215, 316-338, 558-573, 900-910, 1062-1080, 1124-1134, 1172-1180, branch vs master 24b01f00, every frame looked at.

* **Grey untextured corridor (`rf_visA_span_212/331`): not geometry, a capture artefact.** Those frames came from a run with `STREAMED build` and
  `scenery stream: the PLAYER CAUGHT UP -- ... the road ahead shows the untextured fallback ribbon until the worker gets there` (race.log line 755): the corridor
  entries had not been decorated yet. Same spans with the scenery stream finished (the DOUBLE_BUILD=0 frames above, and any normal race) are textured with lane dashes on both
  builds; MODELS.DAT shows `branch-road` page 0 (road) on every corridor entry, no page 44 / invalid page. The merged, relaxed and end-slid windows emit the same quads as master.
* **Stone slab on the road at spans 316-330 (REAL, mine) and 1124-1132.** The exit wedge of a plaza fork answers `tg_pf_reach` 0 so the ground skirt starts
  at the road edge. In a MERGED fork the exit wedge now sits right beside the avenue part (corridor edge 5-10 m from the road, `WEDGEDIAG`), and the flat ground skirt
  then lay over the corridor lanes (a pavement-textured quad across the corridor at span 322-328, master has the avenue fork there). `tg_pf_reach` now answers the corridor's real reach on a
  wedge span when the corridor edge is within `TD5RE_PF_WEDGE_REACH_MAX` (default 9000 = 21 m) of the road, and 0 beyond it as before (the crotch of a wide mouth stays ground).
  `TD5RE_PF_WEDGE_REACH_MAX=0` restores the old rule. Frames 325 / 328 / 1127 / 1131 show a clean carriageway after the fix.
* **Dark seam strip along the corridor's outer edge (span 329):** a 20 cm brown/olive sliver between the pavement slab and the ground, and the light-blue sky sliver
  beside the sidewalk at 1131. Both are in master 24b01f00 too (same frames, same spans) and exist at every ground/kerb joint of the real-fork corridors:
  pre-existing, not touched here.


## Round 1018 L: fork rework step 4, BLOCK-LOOP forks (turn off into a real side street and rejoin)

Mariano: "allow driving on lanes that are not starting as a divergence of an existing lane, like driving straight into a perpendicular fork".
A block loop leaves the route at a real OSM intersection, follows the real street grid (cross street, parallel street, cross street) and rejoins
the route through a second cross street. Every path rejoins; there are no dead ends. The main road is not touched at all.
Code: `td5_tg_blockloop.c` (generator), `td5_track.c` "SIDE LINKS" (engine), `td5_ai.c` (loop mouth + governor). `TD5RE_GEO_FORK_BLOCKLOOP=0` = master exactly.

### Engine: the open edge and the lateral mouth

* **SLNK trailer** (11 u32 per loop: D, A, c0, cN, a1_lo, a1_hi, a2_lo, a2_hi, side, last departure flush corridor row, first arrival flush row), written before `CMRP`.
  No loops = no bytes, so every other strip is byte-identical (synthetic MODELS.DAT 12772392 B `E2F1F33C...` unchanged).
* **Walker**: `update_position_recursive` asks `sl_try_cross` first. A probe that lies in a loop's departure window (main spans a1_lo..a1_hi) and inside a corridor row quad
  (containment, `SL_TOL` 200 units so a car pressed against the rail in the sliver between the mouth row and the road edge still crosses) is moved into that corridor span; the same
  at the arrival. `td5_track_loop_in_mouth / _mouth_target / _departure / _of_corridor / _count` are the public queries (AI, HUD).
* **Wall**: the infinite half-plane contact of the chassis span's rail is skipped where `sl_open` says the rail is the opening (otherwise a car in the sliver hit the road's own rail).
* **Progress**: corridor spans map to main-road indexes through the existing corridor map (`CMRP`, forced on for loops), so position, lap, finish, checkpoints and the HUD read main spans.
  Recovery steps the car back along the corridor and then onto the main road, as for any corridor. The minimap draws the corridor (visible in the frames).
* **First design, and why it was dropped.** A corridor whose first span stands perpendicular to the road put cars into the wall at 400+ u/t (a car cannot turn 90 degrees inside its width).
  The shipped geometry is a **slip lane**: the corridor runs flush against the road's right edge (its left rail IS the road edge) for 14 spans, then arcs away with R = 22 m
  (10 m and 18 m hit walls on the AI) into the street, and merges the same way at the other end.

### Generator

* Street graph from ROADS.JSON (way vertices closer than 80 units are one node), a BFS finds the node that is "the arm" of each accepted RIGHT arm (outward, away from the road),
  Dijkstra with 25 m clearance from the route, Douglas-Peucker 6 m, fillets (R 22 m, floor 7 m), resample to 1500-unit spans, slip lanes at both ends.
* A candidate is **refused** (`TD5RE_GEO_FORK_DIAG=1` prints why) when: the lane count changes at a mouth, a fork/bridge/tunnel lies in the bypassed stretch, the corridor crosses a drawn street other than the
  ones it takes over (their stubs are not drawn any more) or a carriageway, it runs into water, it is inside the start grid or the finish tail, the road bends beside a slip lane (more than 5 degrees along the flush part),
  the corridor is shorter than 1.4 x or longer than 8 x the bypassed road, or **the route bends more than 20 degrees in the 14 spans before the departure** (see below).
* Emitted as a `TG_FORK_LOOP` fork: F (first departure span, type 8) and R (type 11) patched in place in the ring, the corridor appended (type 9 ... 10) with its own node chain (`tg_fork_rview`),
  jump record and variable-length corridor map. The preview skips loops (they are planned later).
* Plan selection: scored list, windows may not overlap, each street arm is used once, the dev allow/deny filter (`TD5RE_GEO_FORK_ALLOW`) matches by the departure arm's span.
* **Verdict table**: loops consult `td5_geo_fork_verdicts.h` exactly like real forks (a route with a record builds only PASS / KEEP loops; a route without one keeps the UNVERIFIED knob permissive).
  `verify/geo_fork_verdicts_gen.py --merge` adds run-sets to the table without dropping the records that came from run-sets no longer on disk.

### Why the approach window rule exists (measured)

The first La Plata loop was F=690 R=788. Alone (`-Only 710`, 9 seeds) it PASSed. In the full production set (forks 46..565 and 901..1174 present) it WARNed in two seed sets:
3 cars piled up at spans 682-684 for about 300 ticks (`prod6`, `prodB`, slot 0 trapped), 4 stalls vs 0. The route turns 93 degrees at spans 684-689, right before the departure,
and the AI lane-choice window (`look` = 7..15 spans + 1.5 s of travel in `td5_ai_smart_branch`) overlaps that corner: a pack arriving bunched at 370 u/t takes the corner on the branch anchors instead of the racing line.
With `TD5RE_AI_BRANCH_LOOK_SEC` 0 and 0.6 the stall at the corner stayed, and the same full set with `TD5RE_GEO_FORK_BLOCKLOOP=0` has no stall there, so it is the loop that adds the lane-choice
conflict at a 90 degree corner. Real forks never see it (their window must be straight: "bend of 0.228 rad/span in the window (cap 0.044)"). Block loops now refuse a departure with more than
`TD5RE_GEO_BLOCKLOOP_APPROACH_DEG` (20) of route bend in the `TD5RE_GEO_BLOCKLOOP_APPROACH_SPANS` (14) spans before it. That drops 690..788 (recorded WARN in the table) and keeps the next loop on the same streets.

### AI

* `ai_path_next`: inside a loop's departure mouth a committed car turns into the street from the middle of the opening (`td5_track_loop_mouth_target`, `TD5RE_AI_LOOP_JUMP_PCT` 25), not at the type-8 span D itself (that cut the corner upstream).
* `td5_ai_smart_branch`: while the car is in the mouth the fork it is deciding about is still D (virtual d = 0).
* Corridor governor: floor 260 u/t on a loop corridor (`TD5RE_AI_GOV_LOOP_FLOOR`; 340 elsewhere): its corners are real R >= 15 m arcs, not the 4 m kinks the 340 floor protects.

### Scenery (frames checked by hand, below)

* Road quad, kerb and pavement come from the existing plaza / free-corridor path (`tg_fork_rview`). New: the **inner** edge gets a pavement too (`tg_emit_branch_sidewalk_inner`,
  `TD5RE_GEO_BLOCKLOOP_INNER_PAVE`), only where a pavement strip there is clear of the road's carriageway and its own pavement (`tg_bl_inner_ok`), so not along the slip lane.
* The street the loop takes over is not drawn twice: `tg_city_emit_crossstreet`, the pavement arms (`tg_r11_arm_side`) and the network ribbon (`tg_net_emit_entry`) skip a mouth whose edge is `loop`.
  The frontage and the main pavement keep opening at the mouth (the mouth table still holds it). Buildings avoid the corridor because it is built on real ways, which `td5_tg_geo_clear.c` already clears.
* Street height: the heightfield ENVELOPE over half a cell (the ground meshes sit on a lattice) + 60 units, ramped in over 6 spans from each slip lane (`TD5RE_GEO_BLOCKLOOP_LIFT`). Before this, patches of ground covered the asphalt
  (frame `tour_m2_c2208`, gone after the fix).
* HUD: on a loop corridor the street line names the nearest real way under the car (`td5_geo_roads_nearest`), not the main road's name ("ON Calle 12" on the parallel leg, "ON Calle 57" on the arrival cross street).

### Validation (La Plata, `verify/geo_fork_validate.ps1`, 6 AI + the player, forks-on vs forks-off)

| run set | what | loop F..R | passes / took | stalls | jam | spins | wall hits / crashes | speed vs forks-off |
|---|---|---|---|---|---|---|---|---|
| `l739` (loop alone) | 6 seeds | 720..788 | 36 / 18 | 0 | 0 | 0 | 1 / 0 | 0.68 |
| `prod6b`, `prod6c`, `prod6d` (production set: forks 46, 720, 901) | 6 seeds each | 720..788 | 36 / 18 | 0 | 0 | 0 | 1-2 / 0 | 0.69 |
| `prodB2`, `prodB3` (seeds 77, 88, 99, 101, 202, 303) | 6 seeds each | 720..788 | 36 / 18 | 0 | 0 | 0 | 1-3 / 0 | 0.69 |
| `sw_def6` (first loop alone) | 6 seeds | 690..788 | 36 / 18 | 0 | 0 | 0 | 8 / 0 | 0.80 |
| `prod6`, `prodB` (first loop, production set) | 6 seeds each | 690..788 | 36 / 18 | 4 | 1 | 0 | 11 / 1 | 0.77 |

The harness derives the race from the seed only through the fork-choice phase and the AI tier by run index, so 6 seeds are about 3 distinct races, not 6 independent ones.
Production set before / after (same seeds; loop off with `TD5RE_GEO_FORK_BLOCKLOOP=0` vs loop on), forks 46 + 901 + loop:

| seeds | | passes | stalls | events | spins | wall hits | crashes |
|---|---|---|---|---|---|---|---|
| 11..66 | before (`prod6n`) | 72 | 6 | 295 | 5 | 28 | 1 |
| 11..66 | after (`prod6d`) | 108 | 4 (0 in the loop) | 440 (120 in the loop) | 9 | 32 (1 in the loop) | 5 |
| 77..303 | before (`prodBn`) | 72 | 0 | 138 | 3 | 12 | 0 |
| 77..303 | after (`prodB3`) | 108 | 1 | 292 (121 in the loop) | 5 | 20 (3 in the loop) | 1 |

The loop itself adds no stall and 1-3 wall hits. Fork 901 (the existing WARN_KEEP merged Avenida 60 + Plaza Dardo Rocha + Avenida 7) moves between PASS and WARN from one seed set to the other
(`prod6d` WARN with 1 jam, `prodB3` PASS), as it did before this round: the loop changes when the pack gets there, the fork's own rows are unchanged.

Loops found / built / passed on La Plata: 13 right arms, 37 arm pairs tried, 1 candidate (720..788: 139 spans, 484 m over 104 m of road = 4.62x, 4 corners, tightest 19.8 m), 1 built, 1 PASS.
Before the approach rule the finder had 2 candidates (690..788 and 720..788, overlapping windows) and built 690..788, which WARNed in the production set. With every real fork forced on
(`TD5RE_GEO_FORK_VERDICTS=0`) there are 0 candidates: the forks occupy the stretches the finder needs. Rejections among the 37 pairs: 14 "no path over the real grid that stays right of the road",
8 "the road bends beside a slip lane", 4 "a fork, bridge or tunnel in the bypassed stretch", 4 "corridor too short" (1.15x to 1.32x), 3 "past the finish line", 2 "a 93 degree bend within 14 spans of the departure", 2 "0.1 m corner".
Most "no path" pairs are blocks longer than the loop length cap (`TD5RE_GEO_BLOCKLOOP_LMAX_M`, 420 m): arm 710 to arm 841 is a 140 m x 460 m rectangle.

### Frames looked at (free-cam tour `verify/geo_bl_tour.ps1` + `verify/geo_bl_poses.py`, scenery stream finished, `TD5RE_TG_DOUBLE_BUILD=0`)

Departure slip lane (spans 718-740, top and chase views), the first corner, the straight legs of Calle 12 and Calle 57, the arrival arc and merge (spans 766-796), corridor 2175..2313 end to end, for both loops (690..788 and 720..788).
Fixed while looking: ground covering the asphalt in patches (height), a stray pavement band and a second asphalt carriageway across the mouth (the stub of the street the loop took over), pavement on one side only.
The red frame border in the frames is the street speed-limit warning, not a defect.

### What remains

* Left-hand loops and N-way loops (a loop with a branch inside it) are not built: the finder takes RIGHT arms only.
* Coverage on La Plata is one loop: the real forks occupy the rest of the route and the length cap rejects the larger blocks. A finder that trades a real fork for a loop, or fits two loops in one window, is the next step.
* No synthetic facade massing is generated along the loop's own streets (real OSM buildings stand there where they exist).
* The inner pavement test is geometric (clear of the road); it does not know about other drawn streets crossing the corridor (the finder refuses those).

## Round 1019 V: LEFT corridors (real forks) and LEFT block loops

Base master 7a415889. Mariano: "do left-side corridors and loops next". Everything below is behind a knob that restores master
(measured, see Gates); frames and harness tables are from the worktree `fix-1791729327-43525-28539`.

### What was parked, and what turned out to be missing

Round 1017 R parked left corridors for a walker fault nobody had traced ("a lane-assisted drive through a LEFT fork ends with the car
centred in a MAIN lane while physically in the gore"). The earlier rounds' mirror work was already in (`fork_left_compute`, the mirrored type-8/11 decision in
`resolve_neighbor`, `laneassist_*`, `TG_Fork.side` through every emitter), so the first step was to build a left corridor and watch it. The generator vetoes
(`rf_avenue_try off > 0`, the parallel scan `s_plat > 0`) were the only thing keeping the engine from ever seeing a left corridor on a geo route.
With them lifted, the AI drives left corridors with no walker fault. A new dev audit (`TD5RE_WALKER_AUDIT=1`, `td5_track.c`, compiled out of RELEASE) asks every tick
whether the chassis point lies inside a lane quad of the span the walker says the car is on, per span class (main ring / LEFT corridor / right corridor / loop corridor):
over the 6-seed sets below, 2,000+ left-corridor ticks per race with **0 ticks of lane mismatch and 1 tick outside the span** (a wall scrape at a mouth), 0.1 % lost on the main road.
A static pass at load checks every corridor span: lane l's world centre (`td5_track_get_span_lane_world`, what the AI aims at and the HUD reads) lies inside lane l's quad,
and `td5_track_get_recovery_pose(span, 6)` puts the car inside the span it names: 301 left-corridor spans / 602 lane centres and 184 loop spans / 368 centres, 0 failures.
The fault of the 2026-09-08 note was seen on a SYNTHETIC bypass driven by lane assist; it is not reproduced on a real left fork driven by the AI, and a human drive is still the one thing this round could not do (What remains).

### Engine / AI changes (all inert unless a left corridor exists)

* `fork_left_compute` no longer treats a block loop's departure / arrival spans (SLNK D / A) as forks: a LEFT loop's first corridor span lies left of the road, which the
  geometric test reads as "a left fork", and the type-8 lane rule would then have sent every car in the low lanes into the loop.
* SLNK side word (it was always 0): 1 for a left loop. `td5_track_loop_side(D)`, `td5_track_fork_is_left(span)` are the public queries.
* AI (`td5_ai.c`): the committed fork choice anchors at 0.86 (take) / 0.18 (stay) of the road width for a right corridor; a left corridor mirrors it, 0.14 / 0.82
  (`smart_fork_anchor`, `g_smart_branch_left`). `TD5RE_AI_LEFT_ANCHOR=0` keeps the right-hand anchors.
* Traffic (`td5_track.c`): `td5_track_traffic_fork_ahead` / `_next_span` answered "no fork" for a left corridor, so traffic ignored it and a car in the low lanes was
  carried into the corridor by the walker without having decided. They now hand out the mirrored bands (the corridor is the LOW lanes, the main half's lane index drops by the corridor's lanes).
  `TD5RE_TRAFFIC_LEFT_FORK=0` restores the old behaviour. Traffic on (3 seeds): `traffic_fork_choice ... main 10-11, branch 8-9`, left forks PASS.
* Wall rails, the open rail of a loop mouth (`sl_open`), the walker relocation (`sl_try_cross`), lane quads, the corridor map (progress), recovery: geometric or index based and side-blind; verified by the audits above.

### Generator

* **Left real forks** (`td5_tg_realfork.c`, `TD5RE_GEO_FORK_LEFT`, default on): `RfCand.side` (+1 left) from the sign of the avenue's `off` (+t) or of the parallel road's lateral; one side per window
  (a window that changes sides is refused); `tg_realfork_node_adjust` moves the node toward +t; `rf_bend_check` swaps the inner footprint; `tg_fork_place` writes `s_forks[].side`;
  a left avenue fork is no neighbour for a plaza fork (plaza corridors are right-hand); two forks of opposite sides may not share lane ramps (a node takes one side's width).
  `TD5RE_GEO_FORK_LEFT=0` = the round-1018 rule ("on the +t side, left corridors are parked").
* **One-way check** (`rf_left_flow`): a right corridor is the ordinary opposite carriageway and flows AGAINST the race by decision (round 1013). A left corridor exists where the route is drawn
  against its own carriageway's one-way, so the peer beside it flows WITH the race (measured with `verify/geo_peer_direction.py`: on Diagonal 74 the way 12 m to the map's right flows with the route). For every window node the way under the corridor
  centre line (route node + the measured offset, +t) is looked up in ROADS.JSON (nearest segment within 3 m, within 36 degrees of the heading); a left window is refused when more nodes run AGAINST a one-way than WITH it
  (`TD5RE_GEO_FORK_LEFT_CONTRA=1` allows it). Diagonal 74: 229 nodes with / 0 against, Avenida 13: 53 / 0, Avenida 53: all with. Race.log `[REAL FORK] LEFT ...` lines say it.
* A LEFT parallel road whose first span sits on a bend (Avenida 13 807: the route has just turned onto it) slides its start (and end) down the road like an avenue's first gate does
  (`TD5RE_GEO_FORK_LEFT_SLIDE=0` off; left only, so right forks keep their rules). Dev: `TD5RE_GEO_FORK_PRE_DENY="707 855-933"` removes candidates BEFORE the weighted selection (DENY / ALLOW only prune its result).
* A left fork counts as "fresh" for the verdict table: on a route WITH a record it needs a PASS / KEEP entry, like a relaxed or merged fork.
* **Left block loops** (`td5_tg_blockloop.c`, `TD5RE_GEO_BLOCKLOOP_LEFT`, default on): the finder takes the network's LEFT arms too, both arms of a pair on one side; the slip lane runs flush along the LEFT edge
  (`s_sd` is the side being searched, read by `bl_edge_at` / `bl_node_ok` / `bl_slip` / `bl_flush`; the row end toward the road is its right end), the inner pavement is on the corridor's right, `fk->side = +1`, SLNK side = 1.
  Everything else (arc R = 22 m, approach window rule, ratio, cost) is shared. `TD5RE_GEO_BLOCKLOOP_ONLY="L620"` forces a left loop at arm span 620 (`R620` a right one, `620` either).
  Loops follow the real street grid and do NOT look at one-way tags: the existing right loops run 0 with / 1-3 against on this route, and on La Plata's alternating one-way grid every street on the left runs the other way.
  The flow is logged on each candidate (`one-way edges: N with / M against`); `TD5RE_GEO_BLOCKLOOP_LEFT_ONEWAY=1` refuses a left loop that runs against one (that removes all of them here).

### Results

Harness: `verify/geo_fork_validate.ps1` (6 AI + the player, forks-on vs forks-off, forks forced onto both arms), seeds 11 22 33 44 55 66 = 36 car-passes per fork. New options: `-RouteDir <dir>` (race an older `_route/`), `-Traffic N`;
tools: `verify/geo_lf_trace.py` (one car's path through a stretch), `verify/geo_lf_poses.py` (free-cam poses at chosen spans), `verify/shipped_trace.ps1` + `shipped_trace_cmp.py` (shipped-track identity).

Route FD6BE7C7 (Mariano's current route, built 2026-10-11 02:53, finish 1137): **found** 2 left avenues (Diagonal 74 131..360 = 228 spans, Avenida 53 855..933 = 77) and left block loops (9 left arms; candidates 600..719 and,
with Avenida 53 out of the way, 844..921); **built** both avenues and either left loop; **passed** all (6 seeds, forced half-and-half):

| config (run set) | fork / loop | enter c/m | hit/crash | stall | jam | spin | speed fork / forks-off | verdict |
|---|---|---|---|---|---|---|---|---|
| `cur6_f` (`-Only 131`) | LEFT Diagonal 74 131..360 | 18/18 | 6/2 | 0 | 0 | 1 | 529 / 622 | PASS |
| `cur6_e` (`-Only 855`) | LEFT Avenida 53 855..933 | 18/18 | 0/0 | 0 | 0 | 0 | 453 / 558 | PASS |
| `cur6_b` | LEFT loop 600..719 (118 spans) | 18/18 | 2/2 | 0 | 0 | 0 | 442 / 663 | PASS |
| `cur6_d` | LEFT loop 844..921 | 18/18 | 2/0 | 0 | 0 | 0 | 374 / 517 | PASS |
| `cur6_a` | right loop 561..639 (master) | 18/18 | 8/0 | 0 | 0 | 0 | 360 / 457 | PASS |
| `cur6_c` | right loop 922..1009 (master) | 18/18 | 10/0 | 0 | 0 | 0 | 371 / 359 | PASS |

With every car forced into every corridor (`-ForceMode 2`, `cur6_g`) Diagonal 74 and the left loop WARN (D74: 6 stalls, 4 crashes, 10 spins in 36 passes; loop: 14 hits, speed 55 %) while Avenida 53 and the right loop 561 PASS.
Six cars through a two-lane corridor at once is a harder test than the half-and-half the verdicts are measured with (round 1017 R's rule); D74's WARN is the same with the right loop in the set (`cur6_h`), so it is the fork and not the loop.
Not recorded in the table; reported here. The loop's hits cluster at corridor 1690..1697, a real street kink.

Route 4B56DECB (the 10-10 route of rounds 1016-1018, finish 1206): **found** the left Avenida 13 corridor 807..859 (parallel source; 53 nodes with the flow, 0 against); it needed the start slide (the route turns onto the avenue at 804, 0.26 rad/span);
**built** 821..856 (34 spans, only with the right Avenida 13 fork 707..790 pre-denied: both want the same room); **WARN**: 13 hard hits in 36 passes (baseline 2), all at the mouth span 820/821 right after that corner
(the baseline hits there too: a car at 330 u/t cannot take a 13 m radius). Recorded WARN, so the default build does not make it. The default build of this route is unchanged: same forks (46..565 merged, 901..1174 merged, loop 720..788) and the same AI totals to the digit (below).

AI totals, production config (verdict table on, natural fork choice, 12 seeds 11..132, 6 AI, no traffic, `verify/geo_r1017s_eval.py`):

| route | build | stalls | stall ticks | events | incidents | corridor passes | spins |
|---|---|---|---|---|---|---|---|
| FD6BE7C7 | master (right loops 922 + 561) | 45 | 9814 | 1083 | 468 | 81 | 0 |
| FD6BE7C7 | knobs off (`FORK_LEFT=0 BLOCKLOOP_LEFT=0`) | 45 | 9842 | 1083 | 468 | 81 | 0 |
| FD6BE7C7 | now (Diagonal 74 + Avenida 53 + right loop 561) | 75 | 15279 | 1483 | 539 | 126 | 0 |
| 4B56DECB | master | 17 | 2569 | 1099 | 473 | 121 | 5 |
| 4B56DECB | now | 17 | 2569 | 1099 | 473 | 121 | 5 |

The +30 stalls on Mariano's route are not all the fork: 14 are the finish-line bin (span 1140+, cars parking at the line, 15 -> 29), 6 are one start-pack pile-up at span 65..68 (the same hard-tier race counted in four seeds: the AI's corner scan
reads the widened road from span 107 on, a different throttle at tick 363 and a different pack by tick 600: chaos, not geometry, the strip is byte-identical up to span 106), 7 are inside the Diagonal 74 window, 3 near Avenida 53.
Corridor span coverage 86 -> 305. The right loop 922 is displaced by Avenida 53 (they want the same stretch; the avenue is the longer corridor).

### Gates (measured)

* synthetic auto track (slot 60, `SELECTED.TXT` aside): MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP.DAT `0641EDB7787600D236AE7B51186888DD`, TEXTURES.DAT `5B4E005A...`: identical to the master exe.
* knobs off = master on Mariano's current route (`verify/geo_tags_identity.ps1 -Arm geo -Exe ...`): MODELS.DAT 14542580 B `4373116613FB00AC063D7954910F6D4B`, STRIP.DAT 75216 B `93AC520ACA279166D49117C7A3850DEF` for the master exe AND the new exe with
  `TD5RE_GEO_FORK_LEFT=0 TD5RE_GEO_BLOCKLOOP_LEFT=0` (default build: 14347684 B `A2A82C4F...`, STRIP 100990 B). Race level: 12-seed totals identical in every column but stall ticks (+28, the line-crossing tail).
* shipped tracks bit-identical: `verify/shipped_trace.ps1`, 6 AI, 1500 / 2500 ticks, pose + motion + track + driver CSVs, master exe vs new exe: Moscow (0) 54,004 rows, Newcastle (5) and Honolulu (8) 90,004 rows each: 0 differing rows.
* street census (race.log `real street census`): arms accepted 70 -> 72 (street 58 -> 58, avenue 11 -> 13), shared-carriageway departures 13 -> 14. Not degraded.
* verdict table: 6 records for FD6BE7C7 (Diagonal 74 PASS, Avenida 53 WARN_KEEP, loops 561 / 600 / 844 / 922 PASS) and the left Avenida 13 821..856 WARN for 4B56DECB (`verify/geo_fork_verdicts_gen.py --merge` over the forced
  half-and-half run sets AND the production sets; the worst verdict wins, so 901..1174 stays WARN_KEEP as on master). Avenida 53 is PASS alone over 6 seeds and WARN in the production set on the mean-speed rule only (78 % of the forks-off window against the 80 % line;
  0 hits, 0 stalls, 0 jams in any run), kept with that reason in `verify/geo_fork_keep.json`.
* production sets, 6 seeds, verdict table on (`fin_cur`, `fin_old`): FD6BE7C7 Diagonal 74 PASS, right loop 561 PASS, Avenida 53 WARN (speed, kept); 4B56DECB 46..565 PASS, loop 720..788 PASS, 901..1174 WARN (1 jam, kept, as before).
* human slot with lane assist (the scenario of the 2026-09-08 note): `verify/player_laneassist.ps1`, PlayerIsAI=0, AutoThrottle, LaneAssist, no opponents, 3500 ticks: the player passes Diagonal 74 on the main half and drives the left corridor of Avenida 53
  (191 corridor ticks, spans 1486..1562) and the audit counts 1 tick outside the span and 0 lane mismatches on it (main road 6 of 20,809).
* `build_all.bat` (dev + release + structure lint): OK, warnings 84 = baseline, extern 3 = baseline. Full self-test: 64 PASS / 0 WARN / 0 FAIL, exit 0 (234 s).

### Frames looked at (free-cam tours, `verify/geo_bl_tour.ps1 -Width 1280 -Height 720` + `geo_lf_poses.py`, `TD5RE_TG_DOUBLE_BUILD=0`; `TD5RE_FREECAM_TOUR_SPAN` is the car's NORMALISED span, so a corridor pose needs the car parked on the main span beside it)

Diagonal 74 left fork: the mouth (spans 118..146: the corridor peels off to the left of a 4-lane approach; a light-blue ground sliver at the kerb joint, as on every real-fork corridor), mid-corridor 200..320 (two corridor lanes, the main half
and the kerb and pavement on the outer left), the exit 346..366 (the rejoin with a crossing). HUD "ON Diagonal 74" with "SPAN 150 (corridor 1275)", the minimap draws the corridor. Left Avenida 13 821..856 on the old route (6 poses): a 5-6 lane window
with the corridor on the left. Right Diagonal 73 for comparison: the median is flat asphalt on both, i.e. the left corridor is the mirror of the right one. Left loop 600..719: the departure (a slip lane flush with the left edge, then the arc),
the street legs named "Avenida 51" and "Calle 18" on the HUD, a gentle real kink at corridor 1690, the arrival merge; the minimap draws the loop.
Avenida 53 left fork 855..933 (3 tours, 12 poses): the mouth (4+ lane approach, the corridor on the left, a cross street at the foot), mid-corridor chase (two lanes, kerb and pavement left, the main half to the right), the rejoin (a grass wedge in the gore, lanes converging, a cross street to the left).
Left loop 844..921 (not in the default build, 6 poses): "Avenida 51" / "Calle 22" named on the HUD, the minimap draws it, the slip lane and the arrival read correctly; ragged ground triangles show beside the pavement where the loop passes a park and a street stub (the
ground skirt at a junction mouth, cosmetic; the 600..719 loop and the existing right loops are clean there).

### What remains

* A human drive through a left corridor with lane assist OFF (the walker is clean for the AI, for the lane-assisted human slot and in the static audit; nobody has steered one by hand): Diagonal 74 mouth at span 131, the left loop at 600.
* Left Avenida 13 (old route) and the left loops under six cars at once (ForceMode 2) WARN; both are AI behaviour at a corner next to the mouth / a street kink, not geometry.
* N-way loops (a branch inside a loop), nested and overlapping corridors, a left plaza fork (plaza corridors are right-hand), coverage on routes where the finder has no left arm.

## Round 1020 N: overlapping loops (several corridors off one stretch)

Base master 6ab99f28, branch `fix-1791749347-74906-12652`. Mariano: "allow for more than two forks at the same time". Scope that fitted the round: **overlapping windows of
block loops (done, harness PASS)**. Not built: a third way off ONE main span (N-way split), nesting, and a loop beside a real fork (Avenida 53 + the F=922 loop). What the
engine already does and where its limits are is below, so the next round starts from facts.

### What changed

* **Generator** (`td5_tg_blockloop.c`, `TD5RE_GEO_FORK_OVERLAP`, default on, `=0` = the round-1019 rule): two loops whose windows F..R overlap are both kept when their four MOUTH ranges
  (departure and arrival, `a1_lo..a1_hi`, `a2_lo..a2_hi`) are apart: 6 spans on one side (`TD5RE_GEO_FORK_OVERLAP_MOUTH_GAP`), 1 span on opposite sides (`..._GAP_OPP`), and on ONE side the two
  corridors must stay `lb*lane + 2*1300 + 9 m` (`..._CLEAR_M`) apart row against row. Arms are still used once. Every refused candidate logs why (`[BLOCK LOOP] F=.. dropped: ...`), every kept
  overlap logs `OVERLAP kept`. On Mariano's route (FD6BE7C7): right loop 561..639 + LEFT loop 600..719 (previously the second was dropped as a window clash), with Diagonal 74 and Avenida 53 as before.
* **Engine: nothing new was needed for a pair.** The side-link trailer keys one entry per MAIN span (`s_sl_of`), so what must not overlap are the mouths, which the generator guarantees; the jump records,
  corridor maps, progress (`corr_progress_*`), wall gaps and the walker relocation work per loop. The harness rows (progress, finish, `enter c/m/o`) show cars passing through both loops and finishing; the walker audit (`TD5RE_WALKER_AUDIT=1`) was NOT run this round, nor were respawn/recovery, minimap and replay checked on the pair.
* **AI** (`td5_ai.c`): the dev force mode (`TD5RE_AI_BRANCH_FORCE_MODE=1`) now SPREADS across chained forks (`TD5RE_AI_FORCE_SPREAD`, default on): a fork with another fork up to 90 spans before it uses a bit pattern
  that takes 3 of the 6 slots and mixes with the first fork's parity (`slot*3>>1`, `slot*5>>2`), so every (took, took) combination exists. Production fork choice is unchanged (private per-slot RNG per fork).
  **Main-road lane-change rate near a loop mouth** (`TD5RE_AI_MAIN_LANE_V0`, default 450, `0` = master; `TD5RE_AI_MAIN_LANE_PAD` = 14 spans around any mouth): the round-1017 S rule (rate falls as v0/v past v0 units/tick) now also applies
  on the main road within 14 spans of a loop's departure or arrival mouth, floor 0.008 of the width per tick. Reason: with both loops built the cars that stay on the road meet the other loop's merge lane; the original
  overtake logic swaps route table (u 0.63 -> 0.37) at 600+ units/tick, which is 130 units sideways per tick, and the rear lets go (the first left-loop failures: rear slip from span 627 at 625 u/t, a collision at 639, a pile-up at 645..657).
  Applying it to the WHOLE main road is rejected: the forks-off baseline got 28 stalls (D74 window) with it, so it is local to loop mouths (`td5_track_loop_near_mouth`).
* **Rejected, default off** `TD5RE_AI_MERGE_V` (a speed cap through a loop's ARRIVAL mouth on the main road, `td5_track_loop_arrival_dist`): natural-choice totals improve (below) but the forced 12-seed set makes the left loop WARN
  (340: 3 jams, 6 stalls; 420: 1 stall), off = PASS. Left in as a knob.
* **Harness** (`verify/geo_fork_validate.py`): `enter c/m/o` (took this fork / stayed / left the window onto ANOTHER corridor), two forks whose windows really overlap keep their full windows (no midpoint cut), a LOOP is judged to R+14
  (`--loop-tail`, default 14; the aftermath of a merge crash lands after R+2: a car spun at the arrival at 718 stopped at 726-733), `TD5RE_GEO_FORK_ALLOW/DENY` name a loop by its F (the departure mouth's first span, what the log prints) OR the mouth centre
  (`td5_dev_forkfilter_allow2`; before, a list written from the log matched nothing).

### Limits (hard) and cost

* One side-link entry per main span: at most ONE loop mouth per span, 64 loops per track (`SLNK` parse), 12 forks/loops per generator run (`TD5_TG_BRANCH_MAX`), mouths of overlapping loops 6 spans apart on one side, 1 span on opposite sides.
* A type-8 real fork still has ONE `link_next` (one corridor per fork span) and a lane band per destination is not built, so a THIRD way off the same main span (N-way) and a real fork with a loop mouth inside its own window
  (the F=922 loop beside Avenida 53: its mouth 933..951 meets the avenue's ramp, `bl_lanes_uniform` fails and the arms at 931 / 1000 are not in the census with the avenue built) are not possible yet.
* Nesting (a corridor off a corridor) is not built: `corr_progress_index` returns the span itself for an unmapped corridor, so a corridor-to-corridor step has no main index (design in "How step 4 ... plug into this design" above).
* Cost: no new runtime state, no new per-tick work except one `td5_track_loop_near_mouth` scan (<= 64 loops) per AI lane decision on a loop track; generator: a pairwise check of the 4 mouth ranges per candidate pair (+ corridor rows on one side).

### Results (route FD6BE7C7, level091, 6 AI, no traffic, harness `verify/geo_fork_validate.ps1`, forks forced half and half, tail R+14)

12 seeds (11 22 33 44 55 66 77 88 99 110 121 132 = 72 car-passes, run set `n8_nomerge`), final default build:

| fork | enter c/m/o | wall in/body/out | hit/crash | stall | jam | spin | speed fork / forks-off / main | BASE hit/crash/stall/spin | verdict |
|---|---|---|---|---|---|---|---|---|---|
| LEFT Diagonal 74 131..360 | 36/36/0 | 107/3/5 | 14/6 | 0 | 0 | 3 | 517 / 622 / 347 | 0/0/0/0 | PASS |
| right loop 561..639 | 36/15/21 | 119/182/0 | 20/0 | 0 | 0 | 0 | 349 / 475 / 347 | 4/4/8/0 | PASS |
| LEFT loop 600..719 | 21/51/0 | 0/125/0 | 0/0 | 0 | 0 | 0 | 459 / 671 / 347 | 0/0/0/0 | **PASS** |
| LEFT Avenida 53 855..933 | 36/36/0 | 94/0/15 | 0/0 | 0 | 0 | 0 | 448 / 562 / 347 | 0/0/0/0 | WARN (speed 80 %, kept: `geo_fork_keep.json`) |

`o` = 21 cars on the 561 row took the left loop instead (10 of 18 in the 6-seed run). The 6-seed set (`n5_v450loc`, 3 distinct races' worth) agrees: PASS PASS PASS WARN(speed).
How it got there (6 seeds, left loop only): first overlapped build FAIL (6 stalls, 1 jam, 6 spins, speed 55 %: the merge collision at 639 / pile-up 645..657); spread fix WARN (1 stall); with the local lane-rate rule PASS.

AI totals, natural fork choice, 12 seeds, `verify/geo_r1017s_eval.py` (`tot_*` run sets):

| build | stalls | stall ticks | events | incidents | passes | clean | spins |
|---|---|---|---|---|---|---|---|
| master config (`TD5RE_GEO_FORK_OVERLAP=0 TD5RE_AI_MAIN_LANE_V0=0`: D74 + Av53 + right loop 561) | 70 | 14905 | 1482 | 541 | 126 | 74 | 0 |
| now (+ left loop 600, lane rule) | 74 | 15279 | 2273 | 600 | 144 | 77 | 0 |
| now + `TD5RE_AI_MERGE_V=340` (rejected) | 65 | 11181 | 1651 | 607 | 144 | 75 | 0 |

The "now" row has 18 more corridor passes (the left loop) and +791 contact events, 469 of them one car in one seed (s132 slot 2: stopped at the left loop's arrival (spans 726..733) after a car merging out of the corridor at 717 spun
the car behind it at 718, then 1700 ticks there; s33 and s55 have two shorter ones at 760 and 840). That is the open item: the natural-choice races show what the forced harness window (to R+14) does not fully cover, the arrival merge of a corridor that feeds cars in at 140 units/tick among cars at 500.

### Gates (measured, idle machine)

* knob-off identity: `verify/geo_tags_identity.ps1 -Arm geo -Extra @{TD5RE_GEO_FORK_OVERLAP='0'}` on FD6BE7C7: MODELS.DAT 14347684 B `A2A82C4F7D1BAB9CC7F97ECB8714D161` = master. Default build: 14640720 B `2FD0EC16059E34F26B212F8B864E9464` (STRIP 112644 B `B306133376B2D102B055F48683D55AFD`).
* synthetic auto track (slot 60, `SELECTED.TXT` aside): MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP `0641EDB7...`, TEXTURES `5B4E005A...`: identical for the master exe and the new exe.
* shipped tracks, master exe vs new exe (`verify/shipped_trace.ps1`, 6 AI): Moscow (0) 54,004 rows and Honolulu (8) 90,004 rows: 0 differing rows. Newcastle (5): the first pair differed (6,484 of 90,004 rows from tick 2319) but master-vs-master (two runs of the same exe)
  also differs there (27,174 rows) and a second master-vs-new pair is identical (0 of 90,004): that track is not deterministic run to run on this machine, so the first comparison says nothing.
* full self-test `pwsh scripts/selftest.ps1 -Suite full`: 64 PASS / 0 WARN / 0 FAIL, exit 0 (234 s). `build_all.bat`: dev + release + structure lint OK (warnings 84 = baseline, extern 3, game.h includers 23).
* street census: 175 arms considered, 72 accepted (street 58, avenue 13, continuation 1), same as master. Verdict table: records for 561..639 and 600..719 now cite the 12-seed run; Avenida 53 stays WARN_KEEP.

### Frames looked at (`verify/geo_tour.ps1 -Poses`, scenery stream finished)

LEFT loop departure (span 606: the slip lane leaves the left edge in a curve, kerb and pavement between it and the road, a cross street ahead), the loop's street (corridor 1740: two lanes, pavement both sides), the arrival (span 706: the left corridor
running beside the road and merging in). The two "top" poses came out as low oblique views (the pose height is clamped), so the overlap of the four mouths on the road between 600 and 639 was read from the log and the harness rows, not from a plan view.

### What remains

* N-way (a third way off one main span), nesting, and a loop beside a real fork: the plan is the table under "How step 4 ... plug into this design" (second link table keyed by span, lane band per destination, `corr_progress_index` for corridor-to-corridor steps).
* The arrival merge: corridor cars enter at 140 units/tick, main-road cars pass at 500. Natural-choice races still show a jam in 3 of 12 seeds around 726..760 and 840 (left loop arrival, and the Avenida 53 approach already present before this round). A merge lane that accelerates the corridor car,
  or an arrival that is a real give-way for the corridor, would remove it; `TD5RE_AI_MERGE_V` helps natural totals and hurts the forced harness, which is unexplained.
* A human drive through two loops back to back (nobody has steered the pair by hand).

## Round 1021 A: the median on every seed and on the left, a fork from the start, far corridors

Base master 70375f9e, route fingerprint 7820EC8E (La Plata Partido, slot 61 / level091, 771 ring spans, finish 665; Diagonal 73 right fork F=40..253 and left fork F=429..638 on master).
Mariano's picks decoded through MODELS.DAT (entry, slot): centre, radius, vertex and command counts of all five matched the rebuild, so the rebuild is his build.

| pick | decoded | cause (measured) |
|---|---|---|
| 1: e12 s2 `road p0:ROAD` (span ~50) | the fork's GORE floor, laid as ROAD page 70 units below the road, no island in the whole window | **`[R21 ROLL] AVENUES = OFF`** at the default seed 99991 (`k_tgr_w_mostly_on`: 25 % of seeds). With the divider off nothing stood on the gore and R17 paved it as road: a flush strip. No `[R11 MEDIAN]` line existed in the log at all |
| 18: e131 s6 `road p0:ROAD` (span ~525) | the same flush gore on the LEFT fork | same roll, plus: the divider and its placement mirror (`tg_r12_median_gore_w`) read `-(sh + h)` as the gore width, which is NEGATIVE on every span of a left real fork (signed frame), so a "sliver": no island on a left fork, rolls aside |
| 3: e5 s6 `branch-road` (span ~21) | the scenery opposite carriageway of Diagonal 73 (spans 6..40, no span record) | the first fork's earliest F = GRID + 2 + 8 uniform + 6 ramp = 40 |
| 6: e209 s3 / e225 s3 | corridor road meshes (spans ~836 and ~900, normalised ~108 and ~172) | `td5_render_mesh.c` drew a corridor span only within `fwd_window/back_window = 64` spans of the player's normalised span, the main road over `walk_window`, about +-205 spans |

### What changed (all behind knobs, `=0` restores master)

| item | change | knob |
|---|---|---|
| 1, 18 | AVENUES roll held ON on a geo place (the real map decides whether an avenue has a median, never the seed), like the other rows in `k_geo_hold` | `TD5RE_GEO_HOLD_AVENUE` |
| 18 | left real fork: `tg_fork_left_real_median` (real forks with side +1 only): gore width `sh - h` instead of `-(sh + h)` in `tg_r12_median_gore_w`, and the divider (`tg_emit_avenue_divider`) builds its prism in the same signed frame (bl = sh - fs h, gw = fs bl, fill half width `-fs (mi - bl)/2`). Right forks and every synthetic fork evaluate the old expression bit for bit | `TD5RE_GEO_LEFT_MEDIAN` |
| 3 | the fork WINDOW may overlap the start grid, the MOUTH F may not: F >= GRID + 2 (26), ramp nodes down to node 1 (`rf_grid_on`, `rf_node_floor`). Diagonal 73 now forks at F=26 (window nodes 2..271), 434 corridor spans (was 420). The grid cars stand on the avenue's widening, the START gantry (span 24) is in front of the median | `TD5RE_GEO_FORK_GRID` |
| 3 | `td5_track_grid_main_lane` (generated levels only): a grid car's sub-lane is clamped into the MAIN band of a type-8 fork within 40 spans ahead (right corridor: the low lanes, left: the high ones), so the second column is not on the corridor half. Unchanged wherever the road has no more lanes than the main half | `TD5RE_GRID_MAIN_LANE` |
| 6 | corridor spans draw over the main road's own span window (`start_entry*4 - eff_player .. (start_entry+n_entries)*4 - eff_player`) | `TD5RE_CORRIDOR_DRAW_FULL` |
| dev | `TD5RE_FREECAM_TOUR_CULL_BEHIND=N` centres the tour's cull N spans behind the pose (a free camera N spans ahead of the car) | dev only |

### Measured

* **Knob-off identity on his route** (`verify/geo_tags_identity.ps1 -Arm geo`, all five knobs `=0`): MODELS.DAT 8398608 B `8965ACC965B8FEA1FE0C0F85D0D06981`, STRIP 81750 B `2AF7CC7DE36AFA32AAF323A0A995EE5D`, TEXTURES `5B4E005A...` = the master build of this session (the first geo run, before any edit). Default: MODELS.DAT 8629176 B `813ACA26A458A856F048B1B2A7C5A4AD`, STRIP 83340 B `208386E675A5D025BA2ECC8E8ACC6231`.
* **Synthetic** (SELECTED.TXT aside): MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP `0641EDB7...`, TEXTURES `5B4E005A...`: identical to master.
* **Census** (`[NET/GEO] real street census`): 157 arms considered, 52 accepted (street 39, avenue 13) before and after; shared-carriageway departures 14 -> 13 (one now lies under the first window). `[REAL FORK]`: before F=40 len 212 corr 772..983 and F=429 corr 985..1192; after F=26 len 226 corr 772..997 and F=429 corr 999..1206.
* **Islands** (a MODELS.DAT page-2 scan): the fork 0 window had 0 GREEN island meshes and fork 1 had 0; now both windows carry them except on the opening spans (left fork 524..527 and 536..539 are the paved cross-street gaps).
* **Fork harness** (`verify/geo_fork_validate.ps1`, 6 AI, no traffic, seeds 11 22 33 44 55 66, 12 races at 6 jobs):

| config | mode | F=26 / F=40 | F=429 |
|---|---|---|---|
| all knobs off (= master) | forced half and half | PASS, stalls 3, jams 0 | PASS, stalls 1, jams 0 |
| all knobs off | natural choice | PASS, stalls 0 | PASS, stalls 0, jams 0 |
| default (new) | forced half and half | PASS, stalls 6, **jams 2** (seed 33: three main-arm cars pile up at spans 78..90, 600+ ticks) | WARN, stalls 4 vs 2 (seed 22, run inside the 12-race parallel batch: the SAME seed alone has 0 stalls and WARNs only on hits 3 vs 1; `TD5RE_GEO_LEFT_MEDIAN=0` gives the identical single-seed result, so the island is not the cause) |
| default (new) | natural choice | PASS, stalls 1, jams 0 | WARN, **1 car jammed 120 ticks at 638..640** |

  The harness is not deterministic across machine load (seed 22 alone differs from seed 22 inside the batch), so a single event is not attributable to a knob.
* **Arrival merge (round 1020 N)**: that route's loops do not exist on 7820EC8E (0 loop candidates), so the left-loop jam at 726..733 cannot occur. The same mechanism does show at the left fork's rejoin (R=638): seed 22, a main-road car at 636 u/t is hit at span 635 by the corridor car merging at 419 u/t (spin at 632, stopped 638..640 for 120 ticks, no wall contact). 1 car in 36 passes, 0 of 36 with the knobs off in the same harness. NOT fixed here: it needs the merge lane / give-way of the 1020 N notes ("What remains"), and one event is below what the harness can attribute.
* **Frames looked at** (`verify/geo_tour.ps1`, scenery complete): span 44 (raised planted island with kerb, a carriageway each side), span 525 from 6000 back and a 14000-high plan view at 525 (left island, paved flat gap across the cross street, island again), the grid (spans 2, 12, 18 plan, 26: wide avenue under the grid, START gantry, island opening just after it), item 6 (`TD5RE_FREECAM_TOUR_CULL_BEHIND=100`, corridor span 836: master shows void, now the corridor road and its scenery are drawn).
* `build_all.bat` dev + release OK, structure lint OK (extern 3, game.h includers 23, warnings 84 = baseline).

### What remains

* The start of a race on the avenue is AI-validated only (forced 6 seeds: one 3-car pile-up in the main arm at 78..90; natural 6 seeds: clean). Nobody has driven the grid by hand: check the countdown, the first 30 spans, the position after the first corner.
* A merge give-way for corridor cars at a fork's rejoin (see above).
* The scenery avenue's own carriageway before the left fork's mouth (spans 421..429) is still scenery-only (bend 0.267 rad/span refuses the window).

### Round 1021 A, item 10: the void at the tail of fork 0 (spans 256-257)

Group B (`GEO_STREETS_1021B.md`, "Not fixed" item 10) measured one real void on the route, 203 m2 south of spans 256-257, and could not find the cull. Found:

* **It exists only in the single STREAMED build** (what the game runs), not in the `TD5RE_TG_DOUBLE_BUILD=1` build the identity scripts use (their MODELS.DAT has the skirt, and `geo_r1021b_void.py` reports nothing there either, which is why a rebuild through `geo_tags_identity.ps1` cannot see it; `verify/geo_tour.ps1` builds streamed).
* **`geo_r1021b_void.py` counts a cell covered by any triangle, backface or vertical wall included.** `verify/geo_r1021a_voidup.py` (new) counts only UP-FACING triangles: the hole is 157 m2 at (385950, 24443), span 256, with only two vertical triangles over it. The top-down frame shows sky through it.
* **Cull: the on-road guard** (`td5_tg_guard.c`, `[R8 item 7]` UNDER rule). `TD5RE_R8_GUARD_DIAG=256`: entry 64's two skirt meshes (kind skirt, marked @256 and @257) are `REJECT` with intr=1491, dy=[-71,+150.2]: the skirt of the span at the end of the fork window stands 0.2 above the 150 `TD5_TG_GUARD_FLUSH` over a carriageway authority that is wider than the road (`tg_road_half_width` takes the wider end of a span whose width is still ramping down the window tail). Spans 256 and 257 then have NO ground mesh at all (their slots hold only the road), exactly B's observation. race.log: `rejects by kind: skirt 3` streamed vs `1` double build.
* A second, smaller cause: `tg_geo_avenue_slack_ok` gave the avenue's last row one span of slack TRAILING it (e = -1), so span 256, which has no carriageway, pushed its skirt's inner edge out to a far carriageway that is not there.

| change | knob |
|---|---|
| the trailing avenue slack is taken only by a span that is itself in the avenue (mirror of the 1015 A entry rule) | `TD5RE_GEO_AVENUE_EXIT_SLACK=1` restores it |
| on a geo place the UNDER-class limit is 200 instead of 150 (the R8 offenders lie +250..+450 over a road that doubles back) | `TD5RE_GEO_SKIRT_GUARD_TOL=0` restores 150 |

Void (`geo_r1021a_voidup.py`, radius 9000, cell 300, streamed build via `geo_tour.ps1`, all other 1021 A knobs off), spans 240-275: **157.2 m2 at span 256 before; 92.5 m2 with the slack fix alone; 0 with the guard tolerance (alone or with the slack fix)**. The 345 m2 component at span 252 and the 5 m2 / 3 m2 ones at 253 / 258 are unchanged (they are in the up-facing count only, not a skirt). Frame: the hole is grass now (`tour_v10f_p10_top`). Gates: all seven 1021 A knobs `=0` on his route: MODELS.DAT 8398608 B `8965ACC9...` = master; default 8639092 B `3B0E0016BCDDC694BBB843DE29DCD161`, STRIP unchanged `208386E6...`; synthetic `E2F1F33C...` identical.

## Round 1022 N2: a block loop inside a real fork's window (three ways off one stretch)

Base master c520ccc8, branch `fix-1791769708-127517-21604`. Brief: N-way splits, nested corridors, a loop beside a real fork (finishing round 1020 N). **Built: a block loop may share a real fork's window when the two corridors
lie on opposite sides of the road, harness PASS on 5 loops over 3 routes.** Not built: same-span overlapping mouths (engine), nesting, a mouth inside a fork's ramp (measured WARN, below).

### What was missing (measured, not assumed)

* The engine needed nothing for this case. The side-link entry is per MAIN span and the type-8 fork is per span F, so a left loop mouth at spans 166..188 and a right fork at F=147 are different spans of the same window and the walker, the corridor maps (progress, finish, recovery), the wall
  gap, the AI path and the minimap already treat them separately (the AI rolls once per fork when it comes into range: stay / avenue corridor, then stay / loop). The harness column `enter c/m/o` shows the three-way split on one window (Avenida 60 777..942: **14 / 10 / 12**).
* The blocker was the generator: `tg_bl_build` refused a loop whose bypassed stretch F-2..R+2 touched ANY fork-cleared span (`tg_span_in_fork_clear`: a fork's F-6-2 .. R+2), so on every route with a real fork over the stretch the finder had 0 candidates
  ("a fork, bridge or tunnel is in the bypassed stretch": 7 to 12 refusals per route in the search below).

### What changed (generator only; `=0` restores master)

| piece | rule | knob |
|---|---|---|
| a fork on the OTHER side | a loop's stretch may cross a real fork's cleared region when the fork's corridor is on the opposite side (`bl_fork_blocks`: `tg_fork_side_at` against the loop side). The fork builder keeps "main's left edge and branch's right edge on the road's edges" (`tg_fork_main_shift`), so the node's edge on the loop's side IS the main half's outer edge and the slip lane's flush frame (`tg_city_edge_frame`) is already right | `TD5RE_GEO_LOOP_FORK_BESIDE` (default on) |
| mouths inside the window | a mouth (departure or arrival range, plus `TD5RE_GEO_LOOP_FORK_MOUTH_PAD` = 4 spans) must stand on ordinary road, or inside the fork's CORE `F+1+pad .. R-1-pad` (`TD5RE_GEO_LOOP_FORK_CORE_PAD` = 3; plaza forks excluded) | `TD5RE_GEO_LOOP_FORK_NWAY` (default on) |
| same side as the fork's corridor | still refused (the loop's street would cross the corridor). A trial that allowed it with the mouths on ordinary road found no new candidate on 34 routes (the avenue windows are 100..570 spans long, so a same-side loop has no mouth outside them) and was removed | - |
| log | `[BLOCK LOOP] CANDIDATE ... [BESIDE REAL FORK]`; the fork lines now end with `side=L/R` | - |

Dev tooling: `verify/geo_n2_build.ps1` builds a geo route from waypoints in a PRIVATE run dir (never the shared `_route/`, 25-28 s, deterministic: the waypoints of the 10-10 route give fingerprint 4B56DECB and those of the 10-11 19:56 route give 7820EC8E, both reproduced exactly) and keeps its `_route/` and `race.log`;
`verify/geo_n2_search.py <seed> <n> <tag>` builds n perturbed routes and prints forks (kind+side) and loop candidates; `verify/geo_n2_summ.py`. Route FD6BE7C7 (10-11 02:53) could not be rebuilt: its waypoints were never recorded and no copy of its `_route/` exists (not in `_archive/`, not in the harness dirs).
Search of 68 perturbed routes (`s1_*`, `s2_*`, +-0.004 degrees around the two known routes): 36 have loop candidates; of the 48 `s2_*` routes (built by the exe that flags them) 20 admit candidates that exist only through this change, up to 6 on one route.

### Routes used (private run dirs under verify/out/n2_routes, `_route/` kept)

| route | fingerprint | real forks | loops built | loop inside a fork window |
|---|---|---|---|---|
| s2_05 | 135D7887 | AR 26..94, AL 147..295, AL 424..669 | right 166..238 | in AL 147..295 |
| s2_16 | B02D4A27 | plaza 107..712, AR 777..942, AR 1030..1158 | left 802..881, left 1059..1138 | in AR 777..942 and AR 1030..1158 |
| s2_00 | 8A7F6D71 | AL 88..251, 366..532, 658..895, 975..1142, 1199..1275 | right 111..191, right 997..1076 | in AL 88..251 and AL 975..1142 |

(`A` avenue, `L`/`R` corridor side.) Mariano's current route 7820EC8E and the 10-10 route 4B56DECB build the same strip as master with the knobs on (no candidate is admitted: their forks are all right-hand and their loops are not in a window of the opposite side).

### Harness (`verify/geo_fork_validate.ps1 -RouteDir ...`, 6 seeds, 6 AI, no traffic; `enter c/m/o` = took the fork / stayed / left the window onto another corridor)

Forced half and half (`n2h_*`), loop rows and the fork that holds them (the other forks of each route are in the run dirs):

| route | fork | enter c/m/o | hit/crash | stall | jam | spin | speed fork / forks-off | verdict |
|---|---|---|---|---|---|---|---|---|
| s2_05 | Avenida 13 147..295 (holds the loop) | 18/11/7 | 2/0 | 0 | 0 | 0 | 494 / 537 | PASS |
| s2_05 | LOOP 166..238 | 7/11/0 | 1/0 | 0 | 0 | 0 | 410 / 551 | PASS |
| s2_16 | Avenida 60 777..942 (holds the loop) | 14/10/12 | 10/0 | 0 | 0 | 0 | 488 / 559 | PASS |
| s2_16 | LOOP 802..881 | 12/10/0 | 2/0 | 0 | 0 | 0 | 398 / 607 | PASS |
| s2_16 | Avenida 60 1030..1158 (holds the loop) | 17/9/9 | 16/0 | 0 | 0 | 0 | 461 / 618 | WARN: hits 16 vs 0, speed 75 %. The same fork with the knob OFF: 12 hits vs 0, speed 79 %, WARN: pre-existing |
| s2_16 | LOOP 1059..1138 | 9/9/0 | 0/0 | 0 | 0 | 0 | 403 / 663 | PASS |
| s2_00 | Avenida 60 88..251 (holds the loop) | 18/9/9 | 8/3 | 6 | 3 | 3 | 415 / 438 | WARN: 3 jammed cars, stalls 6 vs 4. Knob OFF: stalls 8, jams 3, 17 spins (worse) |
| s2_00 | LOOP 111..191 | 9/9/0 | 1/0 | 0 | 0 | 0 | 407 / 397 | PASS |
| s2_00 | Avenida 44 975..1142 (holds the loop) | 18/6/12 | 3/0 | 0 | 0 | 0 | 507 / 603 | PASS |
| s2_00 | LOOP 997..1076 | 12/6/0 | 2/0 | 0 | 0 | 0 | 370 / 606 | PASS |

Natural fork choice (`n2n_*`, `-ForceMode 0`): all five loops PASS again (s2_05 loop 11/7/0, s2_16 loops 16/4/0 and 9/7/0, s2_00 loops 14/4/0 and 8/10/0) and all of s2_00 PASS. Avenida 60 777..942 PASS with 16/4/16. Two forks that hold a loop WARN:
s2_16 1030..1158 (speed 75 %, the same WARN as with the knob off) and s2_05 Avenida 13 (1 stalled car at spans 282..284 after a spin at 278, 100 ticks; the knob-off run of the same seeds has 0 stalls there and 1 on Diagonal 73 elsewhere: one event, below what the harness can attribute).
The other WARNs on these routes (F=26 Avenida 44, Diagonal 73 424..669, Avenida 13 366..532, Avenida 25 1199..1275) are forks that hold no loop and WARN identically with `TD5RE_GEO_LOOP_FORK_BESIDE=0`.
Walker audit (`TD5RE_WALKER_AUDIT=1`, 3 seeds each of s2_05 and s2_16): lane mismatches 0 on the main road, the left and right corridors and the loops; ticks outside the span 0.1 % on the main road (17,159 ticks / 20 lost), 6 of 2,525 loop ticks, 5 of 7,316 right-corridor ticks.

### Measured limits

* **A mouth inside a fork's ramp (the F=922 case) is WARN.** `TD5RE_GEO_LOOP_FORK_CORE_PAD=-10` lets a mouth start in the widened approach / the rejoin (the uniform-lanes test passes there). On s2_03 it builds a left loop 572..651 four spans before the right fork 576..666: loop WARN (3 stalls, 16 hard hits vs 0, speed 53 %), fork WARN (17 hits vs 0). The AI has 4 spans between two decisions (the loop's D and the fork's F). Default stays 3, the range of the knob is -10..20.
* **Several mouths on the SAME main span are not built.** The engine keeps one side-link entry per main span (`s_sl_of`): a left and a right loop whose mouth ranges overlap would overwrite each other's entry. Cost of lifting it: a second entry array in `sl_*` (~40 lines), a mouth chooser in `td5_ai.c` with a per-slot declined-loop mask (a car inside two mouths decides each loop once; ~50 lines), and `TD5RE_GEO_FORK_OVERLAP_MOUTH_GAP_OPP` below 1. Three ways off one WINDOW (what is built) needs none of it.
* **Nesting (a corridor off a corridor) is not built.** A loop whose host is a fork corridor needs the corridor's edge frame (the avenue forks ride main node + measured lateral, no `rview` rows) and `corr_progress_index` entries for the corridor-to-corridor step; no code was written.
* The verdict table is keyed by route fingerprint: a route with a record builds only PASS / KEEP loops, so on 4B56DECB and FD6BE7C7 the new combinations stay out until the table is regenerated; an unknown route builds them (UNVERIFIED default). No records were added for the three scratch routes.

### Gates (measured)

* knob-off identity on Mariano's current route 7820EC8E (`verify/geo_tags_identity.ps1 -Arm geo`): master exe, new exe default and new exe `TD5RE_GEO_LOOP_FORK_BESIDE=0` all give MODELS.DAT 8122820 B `C0E01FE8D4A6F99F7904F5A1B672F9C8`, STRIP 83340 B `208386E6...`, TEXTURES `FB1941C7...`, the same street census line (157 arms, 52 accepted).
* on a route where the feature acts (s2_05): master = `BESIDE=0` = 10109568 B `B6661FC92A135509DD12803FCE4E5D4C`; default 10247312 B `4C10FDBDD2BBCE67DE16743E51EE9979` (STRIP 92778 -> 101162 B). Street census identical in all three. 4B56DECB (a0): master = default, 15535836 B `D602BB0AC2A950CEA69A98E80C3BC5B6`.
* synthetic auto track (SELECTED.TXT aside): MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP `0641EDB7...`, TEXTURES `5B4E005A...`: identical for the master exe and the new exe.
* shipped tracks, master exe vs new exe, 6 AI, pose + motion + track + driver (`verify/shipped_trace.ps1`, fresh master trace per pair): Moscow (0) 54,004 rows and Honolulu (8) 90,004 rows: 0 differing rows. Newcastle (5): 6,484 of 90,004 rows differ from tick 2319, and master against master (two runs of the same exe) differs in 6,417 rows from the same tick: the track is not deterministic run to run on this machine, so that pair says nothing.
* full self-test: 64 PASS / 0 WARN / 0 FAIL, exit 0 (199 s). The first run had 63 / 1 / 0 (`chaos-coop-4seat` peak jump 8715 > 8000 while a sibling session's game was running; the known frame-timing WARN).
* `build_all.bat`: dev + release + structure lint OK (extern 3, game.h includers 23, warnings 84 = baseline).

### Frames looked at (`verify/geo_tour.ps1`, route s2_05, scenery complete)

Right loop 166..238 inside the left fork Avenida 13 147..295: the approach (median lawn and the corridor on the left, the main half, pavement and frontage on the right), the departure mouth seen from the street side (the slip lane peels off the road's right edge, a pavement strip between, the street arc leaves toward the cross street), the arrival (the loop's street joins from behind a pavement, the cross street at the foot). The loop side is the side away from the avenue's corridor in every pose. The "top" poses of the tour are low oblique views (the pose height is clamped), so the geometry was judged from the chase / street-side poses and the harness.

### What remains

* Same-span overlapping mouths (three ways off one SPAN), nesting, a mouth inside a fork's ramp (needs a decision gap wider than 4 spans or a corridor-aware commit), loops beside a same-side fork (no candidate exists on the routes searched).
* A human drive through a loop that starts inside a fork window (nobody has steered one by hand); the harness is AI only.
## Round 1022 Q: the rejoin give-way (a corridor car merging back onto the road)

Base master c520ccc8, route fingerprint 7820EC8E (La Plata Partido, slot 61: Diagonal 73 right fork F=26 R=253 and left fork F=429 R=638, no block loops). TD5RE-only (AI on generated tracks).

### Cause (measured)

Nothing in the AI knew the other car existed until the contact. The corridor car's look-ahead, car-following and lane brain read the CORRIDOR's spans, the road car's read the ROAD's, and the two paths meet at a type-10 link (`link_next` of the corridor's last span to the road span R). Cars joined at 140..420 units/tick among road cars at 500..640 (the 1020 N / 1021 A evidence), or side by side at 340..400 on the narrow F=26 rejoin, and met in the same lanes. Re-measured on this master with the new analyzer (below), forced half and half, 6 seeds, window R-24..R+14: F=429 one merge crash (corridor car vs road car at span 638, 514 -> -231 u/t, spin at 642, stall 647..649); F=26 stalls and spins at 258..265 right after the rejoin (R+5..R+12), which the harness' own window (R+2) does not cover.

### What changed (all behind knobs, generated tracks only: `s_ylim_on_any`)

`td5_ai.c`, section "[R1022 Q] REJOIN GIVE-WAY", called from `ai_gov_apply` (the governor already runs last, after the branch-road ADAPT block that would undo a brake) as a second cap beside the corner governor:

* Gap acceptance at the rejoin span, by time to R, one rule for both sides. `t_m` = signed distance of a road car to the centre of R (projection on the road direction inside 3 spans, so a car abreast of R or past it goes negative) divided by its speed; `t_c` = path distance of the corridor car to R (sum of span-centre distances along `smart_build_path`, which already follows the type-10 link) divided by its speed (both speeds floored at 100 u/t). The car that reaches R first goes first.
  * **Corridor car** with a road car such that `t_m <= t_c < t_m + gap` (gap 26 ticks): capped to the speed that puts it `gap` behind, `(d_c - hold) / (t_m + gap)`, floor 150 u/t, and it STOPS (cap 1 u/t) at the give-way line `hold` = 3000 units before R. A road car already past R only has to be `clear` = 3500 units on (gap = min(26, 3500 / v)). A road car slower than 150 u/t is an obstacle for car-following, not traffic to give way to.
  * **Road car** with a corridor car such that `t_c < t_s < t_c + gap`: eases off to `d_s / (t_c + gap)`, floor 300 u/t (it keeps the road). A corridor car slower than 150 u/t (waiting at its line) is ignored.
  * Both sides use the same ordering, so only one of the two yields; the yielder's slowing keeps the ordering (no flip-flop).
* Knobs: `TD5RE_AI_MERGE_YIELD=0` (corridor side off), `TD5RE_AI_MERGE_MAIN=0` (road side off); `_GAP` (26 ticks), `_LOOK` (26 spans), `_HOLD` (3000), `_CLEAR` (3500), `_FLOOR` (150), `_FLOOR_MAIN` (300), `_VSTOP` (150); `TD5RE_AI_MERGE_PLATOON=1` (below, default OFF). Log: `rejoin_yield: slot= span= corridor|road v= allow= u/tick for slot N` (every 30th frame) and the `rejoin give-way:` line at race start.
* No lane term: the gap is judged on arrival time alone, whatever lane the road car is in. The brief's "merge lane / taper use" and "main-road cars avoid moving into the merging lane" are NOT built; the road side only eases. A lane test would cut the yields further (side-by-side lanes are what the narrow F=26 rejoin has) and was not tried.
* Loops: `ai_path_next` walks a corridor's type-10 link for block loops too, so the same probe applies; Mariano's current route has 0 loop candidates, so the loop arrival (round 1020 N, spans 726..733 on the old route) is NOT exercised by anything measured here.

### Tooling

* `verify/geo_r1022q_rejoin.py <run-set> [-v] [--forks F,..] [--own-forks]`: the same run-sets as `geo_fork_validate.py`, only the rejoin window R-24..R+14 (main `span_norm`; corridor cars carry the norm of the road beside them). Columns: passes / via corridor, car pairs closer than 1500 units, pairs where one car is (or was < 40 ticks ago) on the corridor and the other on the road ("merge"), IMPACTS (>= 25 % of a car's speed lost inside 8 ticks while a pair is in contact range = hit; left at <= 15 % or reversing = crash; "merge hit" = a hit among the merge pairs), stalls / jams (>= 90 / 300 ticks), spins. `--own-forks` for the synthetic track, whose fork list differs per race seed. The first version graded any 40 % speed loss within 25 ticks as a hit and counted the corner governor's own braking of two cars side by side in the corridor (686 -> 474 in 40 ticks) as a hit: the 8-tick snap is what separates a governor (about 5 units/tick^2) from an impact (15+).
* `verify/geo_tour.ps1 -Picks <file>` now accepts RAW pick lines (`[INF][render] pick: copied level091 L91 e10 s7 branch-road p44:SIDEWALK+121 pos 61420,-574,9475 r1214 v16 c2`, with or without the prefix; named `pk<N>_e<entry>s<slot>`) next to the old `name x y z` form, and throws with the converter's stderr when `geo_r1014a_poses.py` fails (it used to swallow it with `2>$null` and report "no poses"). Tested on `_archive/round1021/picks_from_log.txt`: 21 picks -> 42 poses, 42/42 fully textured in 22 s; a bad `-GeoPlace` now prints the FileNotFoundError.

### Things tried and dropped on the way (each measured)

1. Creep floor all the way to R (cap `dc / (tm + gap)` floored at 150 u/t, no hold line): the F=429 forced set got WORSE (merge pairs 1 -> 5, three merge crashes): the corridor car crawled at 149 u/t into the merge span while a road car passed at 574 u/t. A yield has to be able to stop short of the road.
2. A time gap for a road car that has already passed R: with `gap` = 26 ticks the corridor car waited until the road car was 9 spans past R. Past R the requirement is a distance (`clear`).
3. Platoon coupling (`TD5RE_AI_MERGE_PLATOON=1`: a corridor car close behind a slower corridor car for the same R may not out-run it by more than its spare distance), written for the corridor convoy bumps (3 cars of the forced half and half in a 2-lane corridor, the leader braking from 548 to 250): no gain on the side-by-side pairs that dominate those hits, and worse natural totals (below). Left in as a default-OFF knob.

### Results (La Plata, 6 AI, no traffic, `verify/geo_fork_validate.ps1`, rejoin window R-24..R+14, `geo_r1022q_rejoin.py`)

Baseline = the master exe (`td5re_q_base.exe`, c520ccc8 sources), "default" = this branch. The harness is byte-deterministic for the same exe and seeds up to the finish (the first differing trace row between two runs of the SAME exe is after the finish, tick ~1880+), so repeats give identical tables and more SEEDS is what adds information.

Forced half and half, seeds 11 22 33 44 55 66 (70 passes, 36 via the corridor):

| fork | build | pairs | merge pairs | hit | crash | merge hit | stall | jam | spin | harness verdict |
|---|---|---|---|---|---|---|---|---|---|---|
| F=26 R=253 | master | 7 | 0 | 5 | 2 | 0 | 3 | 1 | 4 | PASS |
| F=26 R=253 | default | 6 | 0 | 3 | 2 | 0 | 3 | 1 | 5 | PASS |
| F=429 R=638 | master | 7 | 1 | 1 | 1 | 1 | 1 | 0 | 1 | WARN (stalls 4 vs 2 at the entry mouth 433..438) |
| F=429 R=638 | default | 6 | 0 | 4 | 0 | 0 | 0 | 0 | 0 | WARN (one car jammed 488..490: corridor BODY, raw 1052..1058) |
| F=429 R=638 | + platoon | 6 | 0 | 5 | 1 | 0 | 0 | 0 | 0 | PASS |

The F=26 stall/jam/spin cluster at 258..263 is the same in all three builds (seed 33, one chain): it begins with a corridor crash at norm 229 (tick 838, slots 3 and 5, 24 spans before R) and a spin at span 256 (R+3) 90 ticks later, exists on master too, and is NOT a give-way event; F=26 does not regress (PASS in every build). **F=429: the rejoin window is clean (no merge pair, no merge hit, no stall) but the forced harness verdict is WARN for a reason that is not the rejoin**: master's WARN is a pile-up at the ENTRY mouth (433..438, slot 0 spins at 431), the default's is a corridor-body car-car hit at spans 1041..1058 (norm 485..490) that master has too (spin at span 1065 tick 1423, hit at 1070 tick 1440, the same two cars), 50 ticks later and without the jam. The forced F=429 verdict flips with early-race timing; the platoon build happens to land on PASS, but the production (natural) numbers do not favour it.

Natural fork choice (production), 30 seeds in two sets (12: 11 22 33 44 55 66 77 88 99 110 121 132, then 18: 143 154 165 ... 330; 338 passes, 189 via the corridor):

| build | pairs | merge pairs | hit | crash | merge hit | stall | jam | spin |
|---|---|---|---|---|---|---|---|---|
| master | 66 | 18 | 33 | 10 | 10 | 11 | 1 | 21 |
| default | 50 | 2 | 26 | 1 | 0 | 0 | 0 | 1 |
| + platoon | 34 | 1 | 18 | 8 | 0 | 3 | 1 | 3 |

Per fork, 30 seeds (master -> default): F=26 pairs 51 -> 35, merge 15 -> 0, crash 9 -> 1, stall 9 -> 0, spin 14 -> 0; F=429 pairs 15 -> 15, merge 3 -> 2, crash 1 -> 0, stall 2 -> 0, spin 7 -> 1. The harness verdict on the natural sets (no forks-off arm, so WARN everywhere): F=429 PASS in both default sets. Platoon's 8 crashes: 3 are one road-road incident at span 260 (R+7) repeated in seeds 33 / 132 / 297, 3 are corridor pairs at R-24 .. R-19, 2 more are road-road after the rejoin; none is a merge pair, but they are 8 against 1 and the knob stays off.

Whole race, natural, 12 seeds (`geo_r1017s_eval.py`): events 441 -> 345, incidents 193 -> 163, passes 79 -> 81 (clean 62 -> 65), stalls 34 -> 37 (22089 -> 22354 ticks: the same stall clusters elsewhere on the route), mean tick to span 600 1987 -> 1986: no pace cost.

Synthetic auto track (slot 60, `SELECTED.TXT` aside, 6 seeds 11..66, all-AI, per-seed fork list, `--own-forks`), rejoin windows of all 18 forks: master pairs 3, hit 1, stall 3 -> default pairs 1, hit 0, stall 0. Whole-race totals on the synthetic track (stalls 66 -> 82, stall ticks 28910 -> 35464, events 9522 -> 8590, incidents 233 -> 231, clean 25 -> 33 of 62 -> 59 passes) are NOT attributable: this track is not repeatable run to run on this machine (the SAME master exe, seed 22, gave 7 stalls / 1206 ticks and 23 stalls / 11838 ticks in two runs).

### Open

* The unexplained forced / natural contradiction of `TD5RE_AI_MERGE_V` (1020 N) was not investigated: this give-way does not cap speed through the arrival mouth, it keeps a time gap, and both modes improve.
* The corridor BODY hit at F=429 spans 1041..1058 (two cars side by side braking for a wall ray at ~540 u/t, then crossing lanes) exists on master too and is what keeps the forced harness verdict at WARN; the entry mouth pile-up at 433..438 likewise. Neither is rejoin work.
* Loops (round 1020 N branch, not merged) are untested with this give-way.

## Round 1023 D: the median opening is driveable (an opening in a real fork's median is road, not a wall)

Mariano, round 1023 item 5: "we need to keep reworking the fork to allow this absence of median `level091 L91 e33 s8 skirt p0:ROAD pos 176300,4268,60270 r1100 v12 c1` to be driveable". Branch `fix-1791788475-4209-19567`, base master 0d834a7d. TD5RE-only.

### The pick, decoded (not guessed)

`verify/r12geom_dumpmodels.py` on the rebuilt `level091` (GENSTAMP `spans=1594 ring=979`, route fingerprint B9839962, the `_route/` the shared place had after 2026-10-12 03:51; the brief's 7820EC8E is the OLDER route, see the end): entry 33 (spans 132..135) slot 8 = 12 vertices, 3 quads, page 0, centre (176300.5, 4268.5, 60270), radius 1100: pos, r, v12 and c1 all equal the pick, so the rebuild is his build. MESHTAG.BIN[33*256+8] = 2 (`road`; the picker's "skirt" is its own label). It is the median floor `tg_emit_gore` lays on the road page (`td5_tg_bridge.c:3648`, called from `td5_trackgen.c:3989` with `rf_open = tg_fork_opening_at(si)`, round 1015 A): a paved flush strip between the main half's right edge and the corridor's left edge, over main spans 132..136 (the refined opening run; the raw sidecar says 133..134), where a real cross street (Calle 40) cuts Diagonal 73. Frames of the same pose: `log/tour_d0_pk1_e33s8.png` (island ends, paved gap, island again) and `log/tour_d0_pk1_e33s8_top.png`.

### Cause (measured)

The strip draws the opening as road but there is **no span under it**. A real fork is two separate span records (the main half F+1..F+len, the corridor `cbase..`), and each has a rail on the median side; the faithful rail resolver (`td5_track_resolve_wall_contacts`, the rail-LUT path forward custom tracks run) tests a wheel probe against the rails of the chassis span only. So the car met a wall at the edge of the paved gap. `verify/geo_gapdrive.ps1` (below) drives the player across it with the engine knob off: **0 of 12 gap runs crossed, 261..303 wall-contact events per run** (the car presses along the rail and is held at 5..20 u/t); frame `verify/out/gd_before_134.png` (car stopped on the paved gap at 5 u/t, steering right).

Two more things stood in the way once the rail was open, both found by driving, not by reading: (a) the position walker has no lateral link between a main span and a corridor span (a plain interior span has no link that can jump), and (b) `geo_rescue_offmap` (the forward-custom off-map backstop) measured the distance to the nearest lane quad RANKED toward the car's own span (the XSPAN window), read the gap as open ground 1174 units from the road, and shoved the car back 1180 units sideways every 20 ticks (`OOB RESCUE probe: ... dist=1174`).

### What changed (knobs default on; `=0` restores master byte for byte)

| piece | change | knob |
|---|---|---|
| generator, `tg_fork_gap_write` (`td5_tg_avenue.c`) | for every real fork, the runs of main spans where `tg_fork_opening_at` holds (at least 4 spans after F and 3 before the fork's end), with the corridor spans standing beside them (`tg_fork_row_node`, so variable-length corridors map right), written as an `MGAP` trailer (`'MGAP', n, n x {main_lo, main_hi, corr_lo, corr_hi, side}`, 20 bytes per run) in front of `SLNK` / `CMRP`. No bytes without a run. Logs the census (`[GAP] real median openings inside real fork windows: N run(s) ...; driveable: M`) and one line for every opening it leaves out | `TD5RE_GEO_FORK_GAP=0` writes no trailer |
| engine, `td5_track.c` "MEDIAN GAPS" (mirror of the block-loop side links) | (1) the walker (`update_position_recursive`) relocates a probe that has left its span and lies inside a lane quad of the partner span (containment, tolerance `SL_TOL` 200, the rule of `sl_try_cross`) and sets `s_sl_jumped` so the branch-commit anti-flicker revert does not undo it; (2) the wall resolver stands the rail down for a probe inside the partner span or inside the paved gap polygon (main facing edge x corridor facing edge, two triangles); (3) `geo_rescue_offmap` does not fire inside a gap polygon. A run is refused when the gap is under 700 units at either end (it would be within `SL_TOL` of both roads and the probe would flap) or when any span of it is a type 8..11 sentinel | `TD5RE_GEO_FORK_GAP_ENGINE=0` parses and ignores the runs (the dev driver still reads them) |
| `td5_trackgen.c` `tg_env_hash` | `TD5RE_GAP_DRIVE*` and `TD5RE_GEO_FORK_GAP_ENGINE` do not enter the level stamp (they act on a built strip only) | |

Left corridors (`side` 1) use the mirrored facing edges; the right and the left corridor were both driven (below).

### Measured

Census on Mariano's current route (B9839962, ring 979, Diagonal 73 + Avenida 13, all right-hand corridors): **14 real median openings (61 spans) lie inside real fork windows, 12 runs (57 spans) are made driveable**; the 2 not linked are main spans 660..661 and 833..834, the last 3 spans before a fork's rejoin (R=662, R=835) where the median is a taper to nothing. On the older route 7820EC8E (ring 771, Diagonal 73 right F=26 and LEFT F=429): 15 runs / 72 spans, 14 written, 12 linked (2 refused as narrower than 700 units: main 30..34 and 634, both at a mouth), 6 of them on the left corridor.

`verify/geo_gapdrive.ps1` (new, dev builds; `td5_track_dev_gap_drive_bits`, `TD5RE_GAP_DRIVE=<run>`): the player (PlayerIsAI=0) is steered by pure pursuit through the real physics, walker and wall resolver, at 110 u/t (28 km/h): the main road's outer lane until 1 span before the run, then the corridor lane. One launch per run.

| route | build | main -> corridor crossed | wall-contact events per run | corridor -> main (next run, `TD5RE_GAP_DRIVE_BACK=1`) |
|---|---|---|---|---|
| B9839962 (right) | engine off (= master physics) | 0 / 12 | 261..303 | - |
| B9839962 (right) | default | **12 / 12** | 1 (11 runs), 0 (1 run) | 5 / 5 pairs, 0 events |
| 7820EC8E (right, run 1) | off / default | 0 / 1 and 1 / 1 | 286 / 1 | - |
| 7820EC8E (LEFT, runs 6..11) | off (runs 6, 11) / default | 0 / 2 and **6 / 6** | 281..311 / 1 | 3 / 3 pairs |

The one event per run is the driver's own timing (it starts to turn one span before the opening and its right wheels touch the island's end kerb before the gap); the gap itself is clear. Frames (opened and read): `verify/out/gd_after_133.png` (car at 38 km/h on the paved gap, HUD span 132, island ahead on the left), `gd_after_137.png` (HUD `SPAN: 136 (corridor 1026) LANE: sub=0`, car on the far carriageway, the island behind it), `gd_before_134.png` (engine off: stopped on the gap, `SPD 5`).

AI (`verify/geo_fork_validate.ps1`, 6 AI, no traffic, forced half and half, seeds 11 22 33 44 55 66, per-fork table):

| route / fork | master exe | engine off | default |
|---|---|---|---|
| B9839962 plaza-merged F=89..662 | wall in/body/out 19/744/20, hit/crash 33/6, stall 17, jam 4, spin 28, **FAIL (spins 28 vs 12)** | identical | identical |
| B9839962 Avenida 13 F=790..835 | 33/0/0, 5/0, stall 0, jam 0, spin 0, PASS | identical | identical |
| 7820EC8E Diagonal 73 R F=26..253 | not run | body 294, stall 6, jam 2 (a car held 859 ticks at spans 85..87), PASS | body **15**, stall 5, jam **0**, PASS |
| 7820EC8E Diagonal 73 L F=429..638 | not run | WARN | identical WARN |

No AI car crosses a gap on the current route (0 crossings in 36 passes); on 7820EC8E one stalled car now crosses it (84 crossing log lines in seed 33) instead of being held against the rail, which is where the 294 -> 15 body wall events and 2 -> 0 jams come from. The F=89 FAIL (and the stalls at spans 80..87 on 7820EC8E) exist on the master exe too and are not touched here.

Gates: `build_all.bat` dev + release OK, structure lint OK (extern 3, game.h includers 23, warnings 84 = baseline), `scripts/selftest.ps1` smoke exit 0. Identity, streamed build via `verify/geo_tour.ps1 -Rebuild` (master exe = the main tree's deployed `td5re.exe`):

| route | master exe | this exe, `TD5RE_GEO_FORK_GAP=0` | this exe, default |
|---|---|---|---|
| B9839962 | MODELS 11619576 B `95fe7f3caa5c2d54c26fdeaeaa0cbefe`, STRIP 108150 B `3371f6a997aeeb322c9de67a52497232`, TEXTURES 1659356 B `a469196742ae4edcc5a2fdd6f2c881d1` | identical | MODELS, TEXTURES identical; STRIP 108398 B `a64150cad28b85f9095180dfd8ecde19` |
| 7820EC8E | MODELS 8107408 B `2cf883038408847d253a2aa1af6b7ab2`, STRIP 83340 B `a7e60188363d85bc0ca7b31f757fff42`, TEXTURES 1655200 B `bf27b2aae0c2b5096690785ba7ec0730` | identical | MODELS, TEXTURES identical; STRIP 83628 B `40c9b2fae3a941be2944996f7b3ced18` |

The default STRIP is the knob-off STRIP plus the trailer (+248 B = 8 + 12 runs x 20 on B9839962, +288 B = 8 + 14 x 20 on 7820EC8E). Synthetic gate (`geo_tags_identity.ps1 -Arm synthetic -NoControl`, SELECTED.TXT aside), master exe and this exe both: MODELS 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP 144714 B `0641EDB7787600D236AE7B51186888DD`, TEXTURES 1605328 B `5B4E005A1E68797D735B282D718032CC`.

### Not fixed / not verified

* **Speed.** Everything above is 28 km/h. A car at race speed cannot turn across a 17 m opening (a ~20 degree diagonal needs ~9 m of run-up per 3.5 m of lateral); it meets the island's end kerb (still solid) exactly as it would in the real street. Not measured at 60+ km/h.
* The AI does not use the gaps (no lane target through them): "AI need not use them". Only its safety was checked (table above).
* Traffic cars follow fixed paths and never meet a gap; not exercised.
* Human-driven only through the dev driver (steering bits through the real input path). Nobody has driven it by hand: `pending_to_test.csv` has the check list.
* The openings at a fork's mouth / tail (4 spans) are left as they were.
* The brief's route fingerprint 7820EC8E is not what the shared `_route/` held when the pick was taken: the pick decodes on B9839962 only. Both routes were measured.

### Tooling

`verify/geo_gapdrive.ps1 -Tag t [-Runs 0,4,11] [-Extra "TD5RE_GAP_DRIVE_BACK=1|TD5RE_GEO_FORK_GAP_ENGINE=0"] [-Width 1280 -Height 720]`: one launch per gap run, reads the runs from `log/race.log` (`median gap: run k main a..b <-> corridor c..d side s`, cached per route in `verify/out/gapruns_<place>_<route md5>.txt`), prints the RESULT line (crossed, first tick on the far side, wall events, peak speed) and writes `verify/out/gapdrive_<tag>/run<k>.log` (one `[GAPDRIVE]` line per tick). Knobs: `TD5RE_GAP_DRIVE_SPEED` (110), `_TURN` (1 span before the run), `_AIM` (3 spans into the corridor run), `_LANE`, `_BACK`, `_STEER_SIGN` (-1: STEER_LEFT turns toward +x, measured). Combine with `TD5RE_FRAMEDUMP_SPANS` + `TD5RE_FRAMEDUMP_SPAN_PATH` + `TD5RE_D3D12_CAPTURE=1` for frames of the crossing. A route to test left corridors: `verify/geo_n2_build.ps1 -Name lb -Pts "-34.921975,-57.966677;-34.920756,-57.942802"` (= 7820EC8E), copy its `_route/` over the place's.

## Round 1029 W: Avenida 13 on route B9839962, one-way and the fork mouth

**One-way.** On B9839962 the route drives Avenida 13 (spans 775..956) WITH its OSM one-way (ways 271163040, 283603022).
Measured two ways: the per-span nearest way under the route (scratch `route_oneway.py`) and
`verify/geo_peer_direction.py ... "Avenida 13"` (the other carriageway is on the MAP's left and flows against the race:
the normal opposite carriageway). So the round-1015 A note (span 853 driven against the one-way) belongs to the older
route, and the LEFT Avenida 13 fork (old route 4B56DECB, 821..856) does not exist here. The route builder ignores
one-way tags on purpose (`td5_geo_route.c`, gr graph load); on B9839962 that leaves Calle 24 (spans 0..79) driven
against its one-way. Not changed.

**Fork mouth.** The Avenida 13 fork that exists (F=790..835, right corridor onto the opposite carriageway) was WARN:
11 hard hits / 6 seeds, all at raw 789..790 on BOTH arms, 0 with forks off. Cause: at raw 787 the steering aim is
span 791 (main) or 1550 (corridor), 2-lane spans past the type-8 span, and `ai_corr_aim_rb` only converts a type 8/11
target. The aim was `rb(791) + bias` with the bias computed against the 4-lane route line (u 0.625 of 6000 = lat -750)
while 791's route line is u 0.375 of 3000 (lat +1875): the aim landed ~2600 units outside the rail and the car was
yanked outward (steer +-50000, 18-20 degrees of slip). `ai_fork_aim_frame` (td5_ai.c) aims at the lane brain's own cu
re-expressed on the target span's rails when the target lies past a type-8 span (or on a corridor) and the lane counts
differ. Knob `TD5RE_AI_FORK_AIM_FRAME=0` = the old aim (measured: identical harness table to the base exe).

| run set (6 seeds) | F=89 plaza: wall in/body/out, hits | F=790 Avenida 13: wall in, hits, speed | verdicts |
|---|---|---|---|
| base exe, seeds 11..66 | 70/77/19, 25 | 38, 11, 371 | PASS / WARN |
| fix, seeds 11..66 | 10/85/15, 32 | 12, 0, 397 | PASS / PASS |
| base exe, seeds 77..132 | 75/76/17, 23 | 49, 12, 355 | PASS / WARN |
| fix, seeds 77..132 | 13/82/15, 28 | 18, 0, 386 | PASS / PASS |

The extra plaza hits sit at raw 407 (type 5), 663 (after the rejoin) and corridor 1298: no type-8 span is near them,
so the new rule cannot act there; they are knock-on (the field arrives in a different order). Forks-off baseline for
the plaza window is 82 hits.

## Round 1029 X: fork engine limits (two mouths on one span, a mouth in a fork's ramp, nesting)

Base integ-1028 bcea1edc. Open item K of round 1022 N2: "the engine keeps ONE side-link per main span, so (1) two mouths on the same main span (left + right, or two loops) cannot exist, (2) nested forks (a corridor off a corridor) are not supported, (3) a mouth inside a fork ramp is rejected (F=922 case WARN: 4 spans between decisions)". **(1) built and default on, (3) built and default on, (2) design only.** TD5RE-only.

### (1) Shared mouths: a left and a right loop off the same corner

What the case is: a cross street meets the route on both sides at one intersection. Each side has its own arm, so the finder already produced a LEFT and a RIGHT loop candidate from the same intersection (`arms 63/65` right F=804 and `arms 64/66` left F=805 on route x1_07), and their mouths cover the same main spans at both ends. `bl_overlap_ok` refused the second (`..._MOUTH_GAP_OPP` = 1: mouths on opposite sides had to be different spans) because `s_sl_of` holds one entry per span: the later loop's parse overwrote the first one's mouth.

| piece | change | where |
|---|---|---|
| engine | a second side-link entry per main span (`s_sl_of2`, `sl_mark`); `sl_targets(span, k, ...)`; the walker's `sl_try_cross` and the wall resolver's `sl_open` try both entries (containment decides which corridor a probe is in; a left and a right corridor never overlap). Two loops whose departure mouths share spans are recorded as MATES (`SideLoop.mate`, log `side link: loops a (D=..) and b (D=..) share departure spans ..`) | `td5_track.c` SIDE LINKS |
| queries | `td5_track_loop_mate_dep`, `td5_track_loop_in_mouth_pref` (the covering mouth, preferring the loop the car took), `td5_track_loop_mouth_target_dep` (one loop's turn-in target), `td5_track_loop_has_shared` | `td5_track.c/.h` |
| generator | on OPPOSITE sides two mouths may share spans when the four in-place spans differ (a loop's F is type 8 with its own `link_next`, its R type 11 with its own `link_prev`: `C->F != O->F`, `C->R != O->R`, `C->F != O->R`, `C->R != O->F`), and a mouth shares with ONE other mouth only (`BlPlan.sh[]`, pending marks applied when the candidate is taken). Log `OVERLAP kept ... SHARED MOUTH`. Same side: unchanged (gap 6) | `td5_tg_blockloop.c` `bl_overlap_ok` |
| AI | the pair is ONE decision: `smart_loop_pair_decide` rolls once on the private branch RNG (one step, like one fork): take or stay by the single-fork rule (threshold 45, tilted by congestion main vs the emptier loop), which loop = the emptier one, a tie split by the same roll. `g_smart_loop_pair_key/_pick` hold it until no fork is in range. The scan then stands on the loop the car takes (a car taking the later D is not re-rolled at the earlier one); `ai_path_next` turns in only into the committed loop; a car that stays holds the middle of the road (anchor 0.5, `g_smart_branch_left = 2`) instead of the single-loop "far side" anchor. Dev force modes split the field three ways (`TD5RE_AI_BRANCH_FORCE_MODE=1`: slot + phase mod 3). Cops on a chase keep their per-fork rule | `td5_ai.c` |
| knob | `TD5RE_GEO_LOOP_SHARED_MOUTH` (default 1). `=0`: generator refuses the overlap, the engine keeps one entry (later overwrites), no mates, no AI pair logic | all three |

Routes: `verify/geo_n2_search.py 1029 24 x1_` (24 perturbed La Plata routes) builds a shared-mouth pair on 4: x1_07 (right 804..878 + left 805..877, both ends shared), x1_08 (59/60), x1_11 (977/978), x1_14 (62/63). Waypoints of x1_07: `-34.92676,-57.97761;-34.92739,-57.95167;-34.92063,-57.93712` (fingerprint 419D697A).

Harness (`verify/geo_fork_validate.ps1 -RouteDir`, 6 seeds, 6 AI, no traffic, forced split, `TD5RE_WALKER_AUDIT=1`):

| route | loop | enter c/m/o | hit/crash | stall | jam | spin | verdict | same route, knob OFF (only one loop built) |
|---|---|---|---|---|---|---|---|---|
| x1_07 | right 804..878 | 12/12/12 | 2/0 | 0 | 0 | 0 | PASS | not built |
| x1_07 | left 805..877 | 12/12/12 | 0/0 | 0 | 0 | 0 | PASS | 18/18/0, 1/0, PASS |
| x1_11 | right 977..1057 | 12/12/12 | 3/0 | 0 | 0 | 0 | PASS | not built |
| x1_11 | left 978..1056 | 12/12/12 | 2/0 | 0 | 0 | 0 | PASS | 18/18/0, 5/1, 1 stall, WARN |
| x1_14 | right 62..141 | 12/12/12 | 0/0 | 0 | 0 | 0 | PASS | not built |
| x1_14 | left 63..142 | 12/12/12 | 2/0 | 0 | 0 | 0 | PASS | 18/18/0, 4/0, PASS |

`12/12/12` = 12 car-passes took this loop, 12 stayed on the road, 12 left the window through the OTHER loop: the three-way split. Every other fork of those routes has the same verdict with the knob on and off (x1_07 F=49 WARN 11 hits and F=142 WARN 1 stall in both; x1_11 F=876 WARN 9 hits in both; x1_14 F=163 WARN 18 hits on / 22 off). Walker audit, x1_07, 6 races: 0 lane mismatches on the main road, corridors and loops; loop ticks outside their span 1..7 of ~3,000 per race (the round-1022 N2 level); static audit 401 loop spans, 0 lane centres or recovery poses outside their span. race.log shows probes crossing into both loops of the pair and back (`side link: span 813 -> 2296` etc.).

Frames (`verify/geo_tour.ps1`, x1_07 route copied over the place's `_route/`, scenery complete, `verify/out/r1029x/frames/`): `tour_x07pair_s812.png` (the departure from behind: the main road straight on, a slip lane peeling off LEFT and another RIGHT at the same spans), `_dep_mouth_l` / `_dep_mouth_r` (each arc into its street), `_s812_top` (the six-lane cross-section at 812: slip lane + road + slip lane), `_s868.png` (the arrival: both loops merging back at the same spans), `_lcorr_in` / `_rcorr_in` (each corridor 7 rows in). The right corridor runs close past a building face at row 7; `tour_x07ralone_rcorr_in.png` (the right loop built ALONE, knob off + `TD5RE_GEO_BLOCKLOOP_ONLY=R824`) shows the same building in the same place, so it is the single loop's scenery, not the pairing (not investigated further).

### (3) A departure mouth in a fork's ramp, decided together with the fork

The round-1022 N2 measurement (s2_03: a left loop 4 spans before a right fork, WARN) came from two decisions a few spans apart. Now:

* **AI** (`td5_track.c` `sl_pair_forks`, after `fork_left_compute`): a loop whose departure mouth has a REAL fork's F (type 8, not a loop, corridor on the other side) within `TD5RE_AI_LOOP_FORK_PAIR` (12) spans is paired with it (`side link: loop i (D=.., mouth ..) paired with the real fork at F=..`), and `smart_loop_pair_decide` makes the stay / loop / fork choice once. A car that stays holds the middle of the fork's MAIN half (anchor 0.25 for a right fork, 0.75 for a left one: the fork's lane rule sends the corridor half into the corridor). `ai_path_next` now lets a real fork's F that stands inside a loop opening route the car into the fork's corridor (before, the mouth branch returned span + 1 first).
* **Generator** (`bl_fork_blocks`, `TD5RE_GEO_LOOP_FORK_RAMP`, default 1): a DEPARTURE mouth may stand in the fork's widened approach (before the core, from F - 6 - 2), only with the pairing and shared mouths on. Arrival mouths and the rejoin ramp keep the core rule (`TD5RE_GEO_LOOP_FORK_CORE_PAD`): not measured.

On the 24 routes the ramp rule adds one loop: x1_04 left 59..137 (D=59, the right avenue Avenida 7's F=61 two spans later). The pairing also catches six existing round-1022 N2 loops whose mouth stands in a fork's core 7..10 spans after F (x1_00, 06, 09, 16, 18, 21).

| run (6 seeds, forced) | loop | fork | other forks |
|---|---|---|---|
| x1_04, ramp loop + pairing | 59..137: 12/12/12, 4/0, PASS | Avenida 7 61..147: 12/12/12, 4/0, PASS | F=426, 876, 982 FAIL |
| x1_04, ramp loop, pairing OFF (`TD5RE_AI_LOOP_FORK_PAIR=0`) | 18/0/18, 2/0, PASS | 18/0/18, 1/0, WARN | the same FAILs |
| x1_04, knob OFF (no ramp loop, = the round-1028 build) | not built | 18/18/0, 9/0, WARN | the same FAILs (pre-existing: Plaza Azcuenaga 876..981 and Diagonal 73 982 jam at spans 979..985 in every arm) |
| x1_09 core loop 98..177 + pairing | 12/11/13, 4/0, 1 stall, WARN | Avenida 60 90..198: 13/11/12, 12/1, WARN | F=540 FAIL (both) |
| x1_09, pairing OFF | 8/10/18, 10/0, WARN | 18/10/8, 23/1, 1 stall, FAIL | |
| x1_06 core loop 990..1069 + pairing | 12/12/0, 1/0, PASS | Avenida 7 980..1090: 12/12/12, 2/0, PASS | F=808 FAIL (both, speed 54 %) |
| x1_06, pairing OFF | 11/7/0, 1/0, PASS | 18/7/11, 6/1, PASS | |

Without the pairing, the forced split at a loop + fork 2 spans apart sends no car straight on (18/0/18): each decision splits the field in two and the second one only sees the cars the first left behind. With it the field splits three ways and both PASS.

### (2) Nesting (a corridor off a corridor): design, not built

Not cheap. What a loop off a fork corridor needs, by layer:

* **Generator (the big part).** Loops are found from the street network's ARMS, and the network (`td5_tg_network.c`, mouth table, census) is built along the ROUTE's nodes only: no arm is ever keyed to a corridor. Nesting needs the arm march run along a corridor's own node chain (`tg_fork_rview` for plaza / loop corridors; avenue forks have NO rview: their corridor rides the main node + `tg_fork_br_shift`, so an edge frame per corridor row must be built first), with its own mouth table keyed by (fork, row), the frontage / pavement / building clears that read the mouth table taught the same key, and `bl_flush` / `bl_slip` taking the corridor's edge. Estimated 300+ lines and a new census.
* **Strip / engine.** The nested loop's D and A are CORRIDOR spans (> ring). The SLNK fields and `s_sl_of` (sized to every span) already allow it, the walker's relocation is span-agnostic. Its jump record's base must be the PARENT's main index at D (`td5_track_branch_to_main_span(D)`), with a CMRP map (loops already force one) so `corr_progress_index` has a main index on both ends of a corridor-to-corridor step; `corr_progress_delta` already fires when either end is mapped. Recovery (`td5_track_get_recovery_pose`) must step back through the parent corridor, not jump to the ring.
* **AI.** `ai_path_next` on a corridor only follows type 10 (`return span + 1` otherwise): a type-8 D on a corridor with a commitment must follow `link_next`; the scan's mouth override is gated `span < ring` and must accept corridor spans; `td5_ai_smart_branch` already finds a type 8 on its path anywhere. ~40 lines.
* **Minimap / HUD.** A nested corridor maps to main spans through its parent, so the per-main-span corridor drawing overlays it on the parent's (acceptable).

Recommendation: do it as its own round, starting with the network march along a plaza corridor (it has an rview), since that is where a real street leaves a corridor on La Plata.

### Gates (measured)

* Mariano's route B9839962 (`verify/geo_tags_identity.ps1 -Arm geo -Seed 2054677019`): base exe (integ-1028), new exe default and new exe `TD5RE_GEO_LOOP_SHARED_MOUTH=0` all MODELS.DAT 12385464 B sha256 `850D39CA91AE2165...` / md5 `E95DD20FE63CFA2F9162F31CD30BEBB6`, STRIP 108398 B sha256 `6F98E92E...` (`verify/geo_level_identity.py`: bytes IDENTICAL). The route has 0 loop candidates, so the knobs cannot act there.
* Pair route x1_07: base exe = new exe knob OFF: MODELS.DAT 18156844 B md5 `69029E8FC8EDDD4AB928C8D7637396B0`, STRIP 156986 B md5 `45EAD5CA5E3DC390E9E47D3AAAC27522`. Default: MODELS 18301604 B md5 `BA983448...`, STRIP 165354 B md5 `71F61A12...` (the second loop).
* Synthetic (SELECTED.TXT aside): MODELS.DAT 12772392 B `E2F1F33C221D61CAB0EFF701484011F0`, STRIP `0641EDB7...`, TEXTURES `5B4E005A...`.
* Shipped tracks, base exe vs new exe (`verify/shipped_trace.ps1`, 6 AI): Moscow (0) and Honolulu (8) 54,004 rows each, 0 differing.

### Tooling

`verify/r1029x_route_search.py <seed> <count> <tag> "<KNOB=v,...>" [NN,...]`: the routes of `geo_n2_search.py` rebuilt with extra generator knobs; prints the summary plus the engine's pair lines. Gotcha found: PowerShell splatting (`python x.py @d`) of a ONE-element result passes the string character by character; never splat a path list into a delete tool.
